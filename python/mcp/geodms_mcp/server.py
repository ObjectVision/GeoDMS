# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""The GeoDMS MCP server (#1356): GeoDMS as typed tools for an MCP client, over stdio.

The server holds no engine. Each tool call runs one GeoDmsRun in a child process, which loads the
configuration again, and returns what that run reported. Every child runs

- in the restricted mode of the engine (GEODMS_RestrictedMode=1): it runs no command line, so no
  exec_ec, and it writes only in a LocalData folder of its own and in the export folder named at
  start-up, also when the write is the storage of an item that another item depends on;
- with a LocalData folder of its own, made for the call and removed after it, set through
  GEODMS_directories_LocalDataDir, with %localDataProjDir% inside it whatever the config.ini of a
  configuration says;
- under a memory limit and a wall-clock limit (runner.py), with the defaults of
  testcases/case_guard.ps1: 8 GB and 300 s. A call that reaches one returns LIMIT(commit),
  LIMIT(memory) on Linux, or LIMIT(time).

Only configurations under the folders named with --config-root can be loaded.
"""

from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

from mcp.server.mcpserver.exceptions import ToolError

from . import __version__, parse
from .runner import run_guarded

DEFAULT_MAX_COMMIT_GB = 8.0   # the defaults of testcases/case_guard.ps1
DEFAULT_TIMEOUT_SEC = 300.0
MAX_ITEMS = 2000              # items that list_items returns at most
MAX_TEXT = 100_000            # characters of a text that a tool returns at most

_ITEM_PATH = re.compile(r'^/$|^/?\w+(?:/\w+)*$')

INSTRUCTIONS = """\
GeoDMS calculates models that are written as configuration files (.dms). Item paths are written
from the top container of the configuration, which is not part of the path: in
'container example { unit<uint32> Road { attribute<float64> flow; } }' the attribute is /Road/flow,
and the whole tree is /. Start with load_config, then list_items to see the tree, item_info for the
expression and storage of one item, compute for its statistics and explain_value for how one value
came about. Every call runs GeoDMS anew in restricted mode: it runs no command line and writes only
in a folder of its own and in the export folder, so an item that would write a storage elsewhere,
itself or through an item it depends on, fails with a message that says so. A call that reaches the
memory or time limit returns LIMIT(commit), LIMIT(memory) or LIMIT(time)."""


class Settings:
    def __init__(self, geodmsrun: str, config_roots: list[Path], export_dir: Path | None, work_dir: Path,
                 max_commit_gb: float, timeout_sec: float, keep_work: bool):
        self.geodmsrun = geodmsrun
        self.config_roots = config_roots
        self.export_dir = export_dir
        self.work_dir = work_dir
        self.max_commit_gb = max_commit_gb
        self.timeout_sec = timeout_sec
        self.keep_work = keep_work


def _is_within(path: Path, folder: Path) -> bool:
    try:
        path.relative_to(folder)
        return True
    except ValueError:
        return False


def resolve_config(settings: Settings, config: str) -> Path:
    """The configuration file that config names, if it lies under a configuration root."""
    path = Path(config)
    if not path.is_absolute():
        path = settings.config_roots[0] / path
    path = path.resolve()
    if path.suffix.lower() != '.dms':
        raise ToolError(f"'{config}' is not a .dms file")
    if not any(_is_within(path, root) for root in settings.config_roots):
        roots = ', '.join(str(r) for r in settings.config_roots)
        raise ToolError(f"'{path}' is not under a configuration folder of this server ({roots})")
    if not path.is_file():
        raise ToolError(f"'{path}' does not exist")
    return path


def check_item(item: str) -> str:
    if not _ITEM_PATH.match(item):
        raise ToolError(f"'{item}' is not an item path such as /Road/flow")
    return item


def child_environment(settings: Settings, local_data: Path) -> dict[str, str]:
    forced = {
        'GEODMS_RestrictedMode': '1',
        'GEODMS_directories_LocalDataDir': local_data.as_posix(),
        'GEODMS_directories_localDataProjDir': '%LocalDataDir%/%projName%',
    }
    if settings.export_dir:
        forced['GEODMS_directories_ExportDir'] = settings.export_dir.as_posix()
    drop = {k.upper() for k in forced} | {'GEODMS_DIRECTORIES_EXPORTDIR'}
    env = {k: v for k, v in os.environ.items() if k.upper() not in drop}  # Windows compares names without case
    env.update(forced)
    return env


def run_child(settings: Settings, config: Path | None, verb_args: list[str]) -> tuple[dict, str]:
    """Runs GeoDmsRun once; returns the common part of a tool result and the output of the run."""
    settings.work_dir.mkdir(parents=True, exist_ok=True)
    child = Path(tempfile.mkdtemp(prefix='child_', dir=settings.work_dir))
    try:
        local_data = child / 'LocalData'
        local_data.mkdir()
        args = [settings.geodmsrun]
        if config is not None:
            args += [f'/L{child / "run.log"}', str(config)] + verb_args
        result = run_guarded(args, child_environment(settings, local_data), str(child), str(child / 'output.txt'),
                             settings.max_commit_gb, settings.timeout_sec)
        common: dict = {'exit_code': result.exit_code, 'seconds': round(result.seconds, 2)}
        if result.limit:
            common['result'] = ', '.join(f'LIMIT({limit})' for limit in result.limit.split(','))
            common['limit_note'] = result.note
        common.update(parse.messages(result.output))
        return common, result.output
    finally:
        if not settings.keep_work:
            shutil.rmtree(child, ignore_errors=True)


def _clip(text: str) -> str:
    return text if len(text) <= MAX_TEXT else text[:MAX_TEXT] + f'\n... ({len(text) - MAX_TEXT} more characters left out)'


def _ok(common: dict) -> bool:
    return common['exit_code'] == 0 and 'result' not in common


def make_server(settings: Settings):
    from mcp.server.mcpserver import MCPServer

    server = MCPServer(name='geodms', title='GeoDMS', version=__version__, instructions=INSTRUCTIONS)

    @server.tool()
    def version() -> dict:
        """The GeoDMS version that this server runs, and the folders and limits that every call gets."""
        common, output = run_child(settings, None, [])
        number, description = parse.version(output)
        return {
            'geodms_version': number,
            'geodms_build': description,
            'server_version': __version__,
            'geodmsrun': settings.geodmsrun,
            'restricted_mode': True,
            'config_roots': [str(r) for r in settings.config_roots],
            'export_dir': str(settings.export_dir) if settings.export_dir else None,
            'max_commit_gb': settings.max_commit_gb,
            'timeout_sec': settings.timeout_sec,
        }

    @server.tool()
    def load_config(config: str) -> dict:
        """Load a configuration (.dms) and report the errors and warnings of loading it.

        config: the path of the .dms file, absolute or relative to the first configuration folder."""
        path = resolve_config(settings, config)
        common, output = run_child(settings, path, ['@list', '0', '/'])  # GeoDmsRun wants something to do
        root = next(iter(parse.json_lines(output)), None)
        return {'config': str(path), 'ok': _ok(common) and not common['errors'] and bool(root) and 'fail' not in root,
                **common, 'root': root}

    @server.tool()
    def list_items(config: str, item: str = '/', depth: int = 1) -> dict:
        """The tree below an item: per item its path, kind, value type, domain unit, values unit,
        expression and the reason it failed, if it did.

        item: the path of the item, from the top container ('/' for the whole tree).
        depth: 0 for the item alone, 1 for it and its sub-items, and so on."""
        path = resolve_config(settings, config)
        depth = max(0, min(int(depth), 64))
        common, output = run_child(settings, path, ['@list', str(depth), check_item(item)])
        items = parse.json_lines(output)
        result = {'config': str(path), 'item': item, 'depth': depth, 'ok': _ok(common), **common,
                  'items': items[:MAX_ITEMS]}
        if len(items) > MAX_ITEMS:
            result['truncated'] = f'{len(items) - MAX_ITEMS} more items left out; ask for a smaller depth or a deeper item'
        return result

    @server.tool()
    def item_info(config: str, item: str) -> dict:
        """What one item is: its kind, value type, units, expression and failure reason, and the
        description of the storages and items its value comes from (@sourcedescr)."""
        path = resolve_config(settings, config)
        item = check_item(item)
        # the root of a configuration has no source of its own, and GeoDmsRun refuses '/' as an item argument
        verbs = ['@list', '0', item] + ([] if item == '/' else ['@sourcedescr', item])
        common, output = run_child(settings, path, verbs)
        listed = parse.json_lines(output)
        description = '\n'.join(line for line in parse.plain_text(output).split('\n')
                                if not (line.startswith('{') and line.endswith('}')))
        return {'config': str(path), 'ok': _ok(common), **common,
                'item': listed[0] if listed else None, 'source_description': _clip(description)}

    @server.tool()
    def compute(config: str, item: str) -> dict:
        """Calculate an item and return its statistics: count, minimum, maximum, sum, average,
        variance, number of nulls and the like (@statistics)."""
        path = resolve_config(settings, config)
        common, output = run_child(settings, path, ['@statistics', check_item(item)])
        return {'config': str(path), 'ok': _ok(common) and not common['errors'], **common,
                'results': parse.statistics(output)}

    @server.tool()
    def explain_value(config: str, item: str, index: int) -> dict:
        """Explain how one value of an item came about: its expression, the items it refers to and
        their values for that row (the Value Info page, @valueinfo).

        index: the row, counted from 0; 0 for a parameter."""
        path = resolve_config(settings, config)
        index = int(index)
        if index < 0:
            raise ToolError('index counts from 0')
        common, output = run_child(settings, path, ['@valueinfo', str(index), check_item(item)])
        pages = parse.value_info(output)
        return {'config': str(path), 'ok': _ok(common) and bool(pages), **common,
                'explanation': _clip('\n\n'.join(pages))}

    return server


def find_geodmsrun() -> str | None:
    exe = 'GeoDmsRun.exe' if sys.platform == 'win32' else 'GeoDmsRun'
    found = shutil.which(exe)
    if found:
        return found
    version = __version__.split('+')[0]
    if sys.platform == 'win32':
        patterns = [os.path.join(os.environ.get('ProgramFiles', r'C:\Program Files'), 'ObjectVision', f'GeoDms{version}*', exe)]
    else:
        patterns = [f'/opt/ObjectVision/GeoDms{version}*/{exe}', f'/opt/ObjectVision/GeoDms{version}*/bin/{exe}']
    for pattern in patterns:
        hits = sorted(glob.glob(pattern), key=lambda h: (f'GeoDms{version}.m' not in h, h))  # the msbuild flavour first
        if hits:
            return hits[0]
    return None


def parse_args(argv: list[str] | None = None) -> Settings:
    p = argparse.ArgumentParser(prog='geodms-mcp', description='The GeoDMS MCP server, over stdio (#1356).')
    p.add_argument('--config-root', action='append', required=True, metavar='FOLDER',
                   help='a folder whose configurations (.dms) may be loaded; may be given more than once')
    p.add_argument('--export-dir', metavar='FOLDER',
                   help='the folder that a configuration may write in, besides the LocalData folder of each call')
    p.add_argument('--geodmsrun', metavar='EXE',
                   help='the GeoDmsRun to run; by default the one on PATH, or the installed GeoDMS of the version of this server')
    p.add_argument('--work-dir', metavar='FOLDER',
                   help='where the LocalData folder of each call is made (default: geodms_mcp in the temporary folder)')
    p.add_argument('--max-commit-gb', type=float, default=DEFAULT_MAX_COMMIT_GB,
                   help='memory limit of each call in GB, commit on Windows, resident memory on Linux; 0 switches it off (default 8)')
    p.add_argument('--timeout-sec', type=float, default=DEFAULT_TIMEOUT_SEC,
                   help='wall-clock limit of each call in seconds; 0 switches it off (default 300)')
    p.add_argument('--keep-work', action='store_true',
                   help='keep the folder of each call, with its log, instead of removing it afterwards')
    a = p.parse_args(argv)

    geodmsrun = a.geodmsrun or find_geodmsrun()
    if not geodmsrun or not os.path.isfile(geodmsrun):
        p.error(f'GeoDmsRun not found{": " + geodmsrun if geodmsrun else ""}; name it with --geodmsrun')
    roots = []
    for root in a.config_root:
        r = Path(root).resolve()
        if not r.is_dir():
            p.error(f'--config-root {root} is not a folder')
        roots.append(r)
    export_dir = None
    if a.export_dir:
        export_dir = Path(a.export_dir).resolve()
        export_dir.mkdir(parents=True, exist_ok=True)
    work_dir = Path(a.work_dir).resolve() if a.work_dir else Path(tempfile.gettempdir()) / 'geodms_mcp'
    return Settings(os.path.abspath(geodmsrun), roots, export_dir, work_dir, a.max_commit_gb, a.timeout_sec, a.keep_work)


def main(argv: list[str] | None = None) -> None:
    settings = parse_args(argv)
    make_server(settings).run('stdio')
