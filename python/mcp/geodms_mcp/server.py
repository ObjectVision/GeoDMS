# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""The GeoDMS MCP server (#1356): GeoDMS as typed tools for an MCP client, over stdio.

The server keeps each configuration that a client loads loaded, in a worker process of its own
(worker.py, session.py), so that the client can list, add, change and compute items in it from call
to call. The worker imports the geodms module of the same GeoDMS installation as the GeoDmsRun that the
server found. Every worker runs

- in the restricted mode of the engine (GEODMS_RestrictedMode=1): it runs no command line, so no
  exec_ec, and it writes only in a LocalData folder of its own and in the export folder named at
  start-up, also when the write is the storage of an item that another item depends on;
- with a LocalData folder of its own, made for the worker and removed after it, set through
  GEODMS_directories_LocalDataDir, with %localDataProjDir% inside it whatever the config.ini of a
  configuration says;
- under a memory limit for the whole worker and a wall-clock limit for each call (runner.py), with the
  defaults of testcases/case_guard.ps1: 8 GB and 300 s. A call that reaches one returns LIMIT(commit),
  LIMIT(memory) on Linux, or LIMIT(time). At LIMIT(commit) the worker goes on, with its held results,
  but stays at its limit, and GeoDMS refuses every large allocation in it from then on (the server
  then has GeoDMS hand the memory that it keeps for reuse back to the operating system); or GeoDMS
  crashes; or it hangs until the time limit ends it, unless GeoDMS crashes first. At the other two the
  worker is killed. After a kill, or when GeoDMS crashed, the server starts a new worker, loads the
  configuration again, makes the changes
  of the client again and holds the held results again, each with why its result was lost.

A client can hold a result (hold_result), which the worker then keeps calculated for the calls that
follow, until it releases it (release_handle); GeoDMS itself is sure to keep a result only while a call
reads it.

Only configurations under the folders named with --config-root can be loaded, and at most
--max-sessions of them at a time. The version tool still runs GeoDmsRun, once.
"""

from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import sys
import tempfile
import threading
from pathlib import Path
from typing import Literal

from mcp.server.mcpserver.exceptions import ToolError

from . import __version__, parse
from .runner import run_guarded
from .session import Session, SessionClosed
from .worker import module_file_name

DEFAULT_MAX_COMMIT_GB = 8.0   # the defaults of testcases/case_guard.ps1
DEFAULT_TIMEOUT_SEC = 300.0
DEFAULT_MAX_SESSIONS = 2      # configurations loaded at a time, each in a worker of its own under the memory limit
MAX_ITEMS = 2000              # items that list_items returns at most
MAX_TEXT = 100_000            # characters of a text that a tool returns at most
MAX_EXPR = 10_000             # characters of an expression that add_item and set_expr accept
MAX_DEPTH = 64                # levels below an item that list_items walks at most
DEFAULT_VALUES = 100          # values that get_values returns when count is not given

_ITEM_PATH = re.compile(r'^/$|^/?\w+(?:/\w+)*$')
_NAME = re.compile(r'^[^\W\d]\w*$')
_VALUE_TYPE = re.compile(r'^\w*$')
_STORAGE = re.compile(r'^[\w\-. ]+(?:/[\w\-. ]+)*$')  # a file name in the export folder, without % placeholders
_STORAGE_TYPE = re.compile(r'^[\w.]*$')
_HANDLE = re.compile(r'^h\d+$')  # the names that a session gives its held results

Kind = Literal['container', 'unit', 'attribute', 'parameter']
Composition = Literal['', 'single', 'polygon', 'sequence', 'multipoint']

INSTRUCTIONS = """\
GeoDMS calculates models that are written as configuration files (.dms). Item paths are written
from the top container of the configuration, which is not part of the path: in
'container example { unit<uint32> Road { attribute<float64> flow; } }' the attribute is /Road/flow,
and the whole tree is /. load_config loads a configuration, and the server keeps it loaded, so that
later calls on it do not load it again: list_items shows the tree, item_info the expression and
storage of one item, compute calculates an item and gives its statistics, get_values its values and
explain_value how one value came about. add_item adds a container, unit, attribute or parameter to
the loaded tree, with an expression that is read relative to the container it is added to, and
optionally with a storage, a file in the export folder that the item is written to when it is
calculated; set_expr changes the expression of an item. GeoDMS takes any expression that it is given,
also one that it cannot read or that does not fit the item: set_expr then says changed: true with
ok: false and the reason, and the item fails, and so does every item calculated from it, until set_expr
gives it an expression that works. Such changes hold until the configuration is loaded again or closed
with close_config; they are not written to the .dms file. A call on a configuration that is not loaded
loads it first.

GeoDMS is sure to keep a calculated result only while something holds it, unless the configuration sets
KeepData on the item, so a result of more than a few values is usually calculated again by every call that
reads it, also as the input of another item. hold_result
calculates an item and holds its result under a name such as h1, until release_handle releases it or
the configuration is closed: compute, get_values and explain_value of that item, and of every item
calculated from it, then use it instead of calculating it again. Hold an intermediate result that
later calls build on. A held result is 'current' as long as nothing it depends on changed; after
set_expr changed the expression of the item or of an item it depends on, it is 'stale', and the next
call that reads it calculates it again, so a read of a held result gives the values of the
configuration as it is now. list_handles lists the held results and their state; the session record of every call lists
them as well, with what the configuration has in memory against its memory limit, which the held
results count against. That memory also counts what GeoDMS freed and keeps for its next calculations:
it keeps freed pieces of 8 KB to 1 MB, such as the tiles of a result, and hands part of them back
only on Windows, once the process has allocated 8 GB in pieces of 4 KB or more and the RAM use of
the computer passes its MemoryFlushThreshold, so memory_gb need not fall when a result is released.

GeoDMS runs in restricted mode: it runs no command line and writes only in a folder of its own and
in the export folder, so an item that would write a storage elsewhere, itself or through an item it
depends on, fails with a message that says so. A loaded configuration has a memory limit and each
call a time limit. A call that reaches the memory limit on Windows returns LIMIT(commit) and fails.
Then the configuration stays loaded with its held results, which stay readable; or GeoDMS crashes;
or it hangs until the time limit ends it, which returns LIMIT(time), unless GeoDMS crashes first.
When the configuration stays loaded, its worker stays at its limit: GeoDMS
refuses every large allocation in it, so a calculation that needs memory fails with "memory
allocation failed", or ends or hangs the worker as above, though much more rarely, because the
server has GeoDMS hand the memory that it keeps for reuse back right after the refusal. The session
record says so under allocations_refused until load_config loads the configuration afresh. A call that reaches the time
limit returns LIMIT(time), and one that reaches the memory limit on Linux LIMIT(memory); GeoDMS
cannot be stopped in the middle of a calculation, so the server then ends it, loads the configuration
again and makes the same changes again, so that added items remain, and holds the same items again
under the same names. Their
results were lost: each held result says why under 'lost' until a call calculates it again. The same
happens when GeoDMS ends or hangs at LIMIT(commit)."""


class Settings:
    def __init__(self, geodmsrun: str, geodms_dir: Path, config_roots: list[Path], export_dir: Path | None,
                 work_dir: Path, max_commit_gb: float, timeout_sec: float, max_sessions: int, keep_work: bool):
        self.geodmsrun = geodmsrun
        self.geodms_dir = geodms_dir
        self.config_roots = config_roots
        self.export_dir = export_dir
        self.work_dir = work_dir
        self.max_commit_gb = max_commit_gb
        self.timeout_sec = timeout_sec
        self.max_sessions = max_sessions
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


def check_item(item: str, what: str = 'an item path') -> str:
    if not _ITEM_PATH.match(item):
        raise ToolError(f"'{item}' is not {what} such as /Road/flow")
    return item


def check_name(name: str) -> str:
    if not _NAME.match(name):
        raise ToolError(f"'{name}' is not an item name: a letter or _ followed by letters, digits or _")
    return name


def check_value_type(value_type: str) -> str:
    if not _VALUE_TYPE.match(value_type):
        raise ToolError(f"'{value_type}' is not a value type such as float64, uint32 or dpoint")
    return value_type


def check_storage(settings: Settings, storage: str, storage_type: str) -> tuple[str, str]:
    """The absolute path of storage in the export folder, and storage_type; storage is a file name there."""
    if not _STORAGE_TYPE.match(storage_type):
        raise ToolError(f"'{storage_type}' is not a storage type such as gdalwrite.vect or gdalwrite.grid")
    if not storage:
        if storage_type:
            raise ToolError('storage_type needs a storage, the file name in the export folder')
        return '', ''
    if settings.export_dir is None:
        raise ToolError('this server has no export folder (--export-dir), so an added item cannot have a storage')
    parts = storage.replace('\\', '/').split('/')
    if not _STORAGE.match('/'.join(parts)) or any(part in ('.', '..') for part in parts):
        raise ToolError(f"'{storage}' is not a file name in the export folder, such as roads.dbf or results/roads.dbf")
    path = (settings.export_dir / Path(*parts)).resolve()
    if not _is_within(path, settings.export_dir):
        raise ToolError(f"'{storage}' does not lie in the export folder {settings.export_dir}")
    return path.as_posix(), storage_type


def check_expr(expr: str) -> str:
    if len(expr) > MAX_EXPR:
        raise ToolError(f'the expression has {len(expr)} characters; this server accepts at most {MAX_EXPR}')
    return expr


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


def run_child(settings: Settings, args: list[str]) -> tuple[dict, str]:
    """Runs GeoDmsRun once, with args after the exe; returns the common part of a tool result and the output."""
    settings.work_dir.mkdir(parents=True, exist_ok=True)
    child = Path(tempfile.mkdtemp(prefix='child_', dir=settings.work_dir))
    try:
        local_data = child / 'LocalData'
        local_data.mkdir()
        result = run_guarded([settings.geodmsrun] + args, child_environment(settings, local_data), str(child),
                             str(child / 'output.txt'), settings.max_commit_gb, settings.timeout_sec)
        common: dict = {'seconds': round(result.seconds, 2)}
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


class Sessions:
    """The configurations that this server has loaded, each in a Session of its own, by their resolved path."""

    def __init__(self, settings: Settings):
        self.settings = settings
        self.lock = threading.Lock()
        self.sessions: dict[Path, Session] = {}

    def _environment(self, local_data: Path) -> dict[str, str]:
        return child_environment(self.settings, local_data)

    def describe(self) -> list[dict]:
        with self.lock:
            return [{'config': str(path), **session.info()} for path, session in self.sessions.items()]

    def load(self, path: Path) -> tuple[Session, dict]:
        """A new session for path, which replaces the one that path had; refused when that would make more
        sessions than the server allows."""
        s = self.settings
        with self.lock:
            old = self.sessions.pop(path, None)
            if len(self.sessions) >= s.max_sessions:
                if old is not None:
                    self.sessions[path] = old
                names = ', '.join(str(p) for p in self.sessions)
                raise ToolError(f'this server keeps at most {s.max_sessions} configurations loaded, and has {names} loaded; '
                                f'close_config closes one of them')
            session = Session(path, s.geodms_dir, s.work_dir, self._environment, s.max_commit_gb, s.timeout_sec, s.keep_work)
            self.sessions[path] = session
        if old is not None:
            old.close()
        result = session.open()
        if session.closed:
            self.drop(path, session)
        return session, result

    def get(self, path: Path) -> tuple[Session, dict | None]:
        """The session of path, and the result of loading it when this call had to load it first."""
        with self.lock:
            session = self.sessions.get(path)
            if session is not None and not session.closed:
                return session, None
        return self.load(path)

    def drop(self, path: Path, session: Session) -> None:
        with self.lock:
            if self.sessions.get(path) is session:
                del self.sessions[path]

    def close(self, path: Path) -> bool:
        with self.lock:
            session = self.sessions.pop(path, None)
        if session is None:
            return False
        session.close()
        return True

    def close_all(self) -> None:
        with self.lock:
            sessions = list(self.sessions.values())
            self.sessions.clear()
        for session in sessions:
            session.close()

    def call(self, path: Path, op: str, **args) -> dict:
        for _ in range(2):  # a second time only when another call closed the session in between
            session, opened = self.get(path)
            if opened is not None and not opened['ok']:
                return {**opened, 'session_note': 'the configuration was not loaded, and loading it for this call failed'}
            try:
                result = session.call(op, **args)
            except SessionClosed:
                continue
            if session.closed:
                self.drop(path, session)
            if opened is not None:
                note = 'the configuration was not loaded, so this call loaded it first'
                result['session_note'] = note + ('; ' + result['session_note'] if 'session_note' in result else '')
                result['load_warnings'] = opened['warnings']
            return result
        raise ToolError(f'the session of {path} was closed twice while this call waited for it; try again')


def make_server(settings: Settings, sessions: Sessions):
    from mcp.server.mcpserver import MCPServer

    server = MCPServer(name='geodms', title='GeoDMS', version=__version__, instructions=INSTRUCTIONS)

    def run(config: str, op: str, **args) -> dict:
        path = resolve_config(settings, config)
        return {'config': str(path), **sessions.call(path, op, **args)}

    @server.tool()
    def version() -> dict:
        """The GeoDMS version that this server runs, the folders and limits that every configuration
        gets, and the configurations that it has loaded."""
        common, output = run_child(settings, [])
        number, description = parse.version(output)
        return {
            'geodms_version': number,
            'geodms_build': description,
            'server_version': __version__,
            'geodmsrun': settings.geodmsrun,
            'geodms_module': str(settings.geodms_dir / module_file_name()),
            'restricted_mode': True,
            'config_roots': [str(r) for r in settings.config_roots],
            'export_dir': str(settings.export_dir) if settings.export_dir else None,
            'max_commit_gb': settings.max_commit_gb,
            'timeout_sec': settings.timeout_sec,
            'max_sessions': settings.max_sessions,
            'sessions': sessions.describe(),
        }

    @server.tool()
    def load_config(config: str) -> dict:
        """Load a configuration (.dms) and keep it loaded for the calls that follow; report the errors
        and warnings of loading it. Loading a configuration that is loaded already loads it afresh,
        without the items that add_item added and the expressions that set_expr changed.

        config: the path of the .dms file, absolute or relative to the first configuration folder."""
        path = resolve_config(settings, config)
        session, result = sessions.load(path)
        root = result.get('root')
        result['ok'] = result['ok'] and not result['errors'] and bool(root) and 'fail' not in root
        return {'config': str(path), **result}

    @server.tool()
    def close_config(config: str) -> dict:
        """Close a loaded configuration: its worker ends, and with it what was calculated, the held
        results and the items that add_item added."""
        path = resolve_config(settings, config)
        closed = sessions.close(path)
        return {'config': str(path), 'closed': closed, 'sessions': sessions.describe()}

    @server.tool()
    def list_items(config: str, item: str = '/', depth: int = 1) -> dict:
        """The tree below an item: per item its path, kind, value type, domain unit, values unit,
        expression and the reason it failed, if it did.

        item: the path of the item, from the top container ('/' for the whole tree).
        depth: 0 for the item alone, 1 for it and its sub-items, and so on."""
        depth = max(0, min(int(depth), MAX_DEPTH))
        result = run(config, 'list', item=check_item(item), depth=depth, max_items=MAX_ITEMS)
        if result.pop('truncated', False):
            result['truncated'] = f'more than {MAX_ITEMS} items; ask for a smaller depth or a deeper item'
        return {**result, 'depth': depth}

    @server.tool()
    def item_info(config: str, item: str) -> dict:
        """What one item is: its kind, value type, units, expression and failure reason, the
        properties that are set on it, such as its description and storage, and the description of
        the storages and items its value comes from (@sourcedescr)."""
        result = run(config, 'info', item=check_item(item))
        if 'source_description' in result:
            result['source_description'] = _clip(result['source_description'])
        return result

    @server.tool()
    def compute(config: str, item: str) -> dict:
        """Calculate an item and return its statistics: count, minimum, maximum, sum, average,
        variance, number of nulls and the like (@statistics). A container or unit is only updated.
        A held result of the item, or of an item it is calculated from, is used as it is while it
        is current; 'held' says per handle of the item whether it had to be calculated again."""
        return run(config, 'compute', item=check_item(item))

    @server.tool()
    def get_values(config: str, item: str, start: int = 0, count: int = DEFAULT_VALUES) -> dict:
        """Calculate an attribute or parameter and return its values as text, from row start on,
        using a held result as compute does.

        start: the first row, counted from 0.
        count: how many values, at most 1000."""
        return run(config, 'values', item=check_item(item), start=max(0, int(start)), count=max(0, int(count)))

    @server.tool()
    def explain_value(config: str, item: str, index: int) -> dict:
        """Explain how one value of an item came about: its expression, the items it refers to and
        their values for that row (the Value Info page, @valueinfo), using a held result as
        compute does.

        index: the row, counted from 0; 0 for a parameter."""
        index = int(index)
        if index < 0:
            raise ToolError('index counts from 0')
        result = run(config, 'explain', item=check_item(item), index=index)
        if 'explanation' in result:
            result['explanation'] = _clip(result['explanation'])
        return result

    @server.tool()
    def add_item(config: str, parent: str, name: str, kind: Kind, value_type: str = '', domain: str = '',
                 values_unit: str = '', composition: Composition = '', expr: str = '', storage: str = '',
                 storage_type: str = '') -> dict:
        """Add an item to the loaded configuration, as if it were written in the .dms file, and return
        its record. The item holds until the configuration is loaded again or closed. With a storage,
        calculating the item writes it to that file in the export folder.

        parent: the container or unit to add it to ('/' for the top container).
        name: the name of the new item.
        kind: container, unit, attribute (values per element of a domain) or parameter (one value).
        value_type: the value type of a unit, attribute or parameter, such as uint32, float64 or dpoint.
        domain: for an attribute, the path of the unit whose elements it has values for.
        values_unit: instead of value_type, the path of a unit for the values of an attribute or parameter.
        composition: for an attribute, polygon, sequence or multipoint when each value is a list of points.
        expr: the expression, read relative to parent, such as sum(Road/flow); for a unit for instance
        range(uint32, 0, 10).
        storage: a file name in the export folder, such as roads.dbf, that the item is written to when it
        is calculated, as StorageName in a .dms file; for a table, give it to the unit, whose attributes
        become its columns.
        storage_type: as StorageType in a .dms file, such as gdalwrite.vect for a table or gdalwrite.grid
        for a raster; empty lets GeoDMS choose by the extension of the file."""
        check_item(parent, 'a parent path')
        if domain:
            check_item(domain, 'a domain path')
        if values_unit:
            check_item(values_unit, 'a values unit path')
        storage, storage_type = check_storage(settings, storage, storage_type)
        return run(config, 'add', parent=parent, name=check_name(name), kind=kind, value_type=check_value_type(value_type),
                   domain=domain, values_unit=values_unit, composition=composition, expr=check_expr(expr),
                   storage=storage, storage_type=storage_type)

    @server.tool()
    def set_expr(config: str, item: str, expr: str) -> dict:
        """Change the expression of an item of the loaded configuration, and return its record. What
        depends on the item is calculated again when it is asked for. The change holds until the
        configuration is loaded again or closed. GeoDMS takes any expression, also one with an
        unknown name, a syntax error, another value type or another domain than the item has:
        changed: true then comes with ok: false and the reason, and the item fails, and every item
        calculated from it, until another set_expr. An error without changed means that nothing
        changed. One exception: GeoDMS does not see a cycle through an item that a handle holds;
        set_expr then returns ok, and every read of the item ends the worker, also the new one,
        until release_handle of that handle and one more read, or load_config.

        expr: the new expression, read relative to the container of the item."""
        return run(config, 'set_expr', item=check_item(item), expr=check_expr(expr))

    @server.tool()
    def hold_result(config: str, item: str) -> dict:
        """Calculate an attribute, parameter or unit and hold its result in the loaded
        configuration, under the name that 'handle' gives, such as h1, until release_handle
        releases it or the configuration is closed. Calls that read the item, or calculate an
        item from it, use the held result instead of calculating it again, as long as nothing it
        depends on changed. The held result counts against the memory limit of the
        configuration. An item can be held more than once; each handle is released on its own.

        item: the path of the item, such as /Road/flow."""
        return run(config, 'hold', item=check_item(item))

    @server.tool()
    def list_handles(config: str) -> dict:
        """The held results of a loaded configuration: per handle its name, item and state, and for
        a current result of an attribute or parameter its number of elements and value type.
        current: calculated, and valid for the configuration as it is now. stale: something it
        depends on changed after it was calculated; the next call that reads it calculates it
        again. not calculated: held again after a limit ended its worker, or never read since; the
        next call that reads it calculates it. failed: its calculation failed, for the reason in
        'fail'. After a limit ended its worker, 'lost' says why the result is gone, until a call
        calculates it again."""
        return run(config, 'handles')

    @server.tool()
    def release_handle(config: str, handle: str) -> dict:
        """Release a held result, after which GeoDMS may free it.

        handle: the name that hold_result gave, such as h1."""
        if not _HANDLE.match(handle):
            raise ToolError(f"'{handle}' is not the name of a held result, such as h1")
        return run(config, 'release', id=handle)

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


def find_geodms_dir(geodmsrun: str) -> Path | None:
    """The folder with the geodms module for this Python: that of GeoDmsRun, or the one above it."""
    folder = Path(geodmsrun).resolve().parent
    for candidate in (folder, folder.parent):
        if (candidate / module_file_name()).is_file():
            return candidate
    return None


def parse_args(argv: list[str] | None = None) -> Settings:
    p = argparse.ArgumentParser(prog='geodms-mcp', description='The GeoDMS MCP server, over stdio (#1356).')
    p.add_argument('--config-root', action='append', required=True, metavar='FOLDER',
                   help='a folder whose configurations (.dms) may be loaded; may be given more than once')
    p.add_argument('--export-dir', metavar='FOLDER',
                   help='the folder that a configuration may write in, besides the LocalData folder of its worker')
    p.add_argument('--geodmsrun', metavar='EXE',
                   help='the GeoDmsRun of the GeoDMS to run; by default the one on PATH, or the installed GeoDMS of the '
                        'version of this server. The geodms module for this Python is taken from its folder')
    p.add_argument('--work-dir', metavar='FOLDER',
                   help='where the LocalData folder of each worker is made (default: geodms_mcp in the temporary folder)')
    p.add_argument('--max-commit-gb', type=float, default=DEFAULT_MAX_COMMIT_GB,
                   help='memory limit of each loaded configuration in GB, commit on Windows, resident memory on Linux; '
                        '0 switches it off (default 8)')
    p.add_argument('--timeout-sec', type=float, default=DEFAULT_TIMEOUT_SEC,
                   help='wall-clock limit of each call in seconds; 0 switches it off (default 300)')
    p.add_argument('--max-sessions', type=int, default=DEFAULT_MAX_SESSIONS,
                   help=f'configurations that may be loaded at a time (default {DEFAULT_MAX_SESSIONS})')
    p.add_argument('--keep-work', action='store_true',
                   help='keep the folder of each worker, with its log, instead of removing it afterwards')
    a = p.parse_args(argv)

    geodmsrun = a.geodmsrun or find_geodmsrun()
    if not geodmsrun or not os.path.isfile(geodmsrun):
        p.error(f'GeoDmsRun not found{": " + geodmsrun if geodmsrun else ""}; name it with --geodmsrun')
    geodms_dir = find_geodms_dir(geodmsrun)
    if geodms_dir is None:
        p.error(f'the folder of {geodmsrun} has no {module_file_name()}, the geodms module for Python '
                f'{sys.version_info.major}.{sys.version_info.minor}; run the server with a Python of a version that '
                f'this GeoDMS has the module for')
    if a.max_sessions < 1:
        p.error('--max-sessions must be at least 1')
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
    return Settings(os.path.abspath(geodmsrun), geodms_dir, roots, export_dir, work_dir, a.max_commit_gb, a.timeout_sec,
                    a.max_sessions, a.keep_work)


def main(argv: list[str] | None = None) -> None:
    settings = parse_args(argv)
    sessions = Sessions(settings)
    try:
        make_server(settings, sessions).run('stdio')
    finally:
        sessions.close_all()
