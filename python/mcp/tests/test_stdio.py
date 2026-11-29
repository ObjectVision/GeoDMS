# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""Drives the GeoDMS MCP server over stdio, as an MCP client does, without network (#1356).

    python test_stdio.py --geodmsrun <GeoDmsRun> --examples <folder with function.dms> [--installed]

It starts the server (python -m geodms_mcp) with two configuration folders, the examples folder
and a temporary folder with the configurations that this script writes, and an export folder. It
then loads examples/function.dms, lists its tree, computes one item and explains one value, and
checks the guards: a configuration outside the configuration folders is refused; an item whose
supplier writes a storage outside the allowed folders fails with the message of restricted mode,
and so does exec_ec; a write in the export folder succeeds; a call over the memory limit returns
LIMIT(commit) on Windows or LIMIT(memory) on Linux, and one over the time limit LIMIT(time). A
request with a path outside the configuration folders, or with an item path that is not one, is
refused with a message that says why.

With --installed the server comes from the installed wheel; otherwise from python/mcp beside this
script. Exits 0 when every check passes, 1 otherwise.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

from mcp import ClientSession, StdioServerParameters, stdio_client

TOOLS = {'version', 'load_config', 'list_items', 'item_info', 'compute', 'explain_value'}

SUPPLIER_WRITE = '''\
container supplier_write
{{
	unit<uint32> obj : nrofrows = 3
	{{
		attribute<int32> a : [1, 2, 3];
	}}
	container export
	{{
		unit<uint32> tab := obj, StorageName = "{folder}/tab.dbf", StorageType = "gdalwrite.vect"
		{{
			attribute<int32> a := obj/a + obj/a;
		}}
	}}
	attribute<int32> consumer (obj) := export/tab/a + obj/a;
}}
'''

EXEC_EC = '''\
container exec
{
	parameter<uint32> exitcode := exec_ec('no_such_program_i1356');
}
'''

# 400 million float64 values, 3.2 GB: more than the memory limit of 1 GB of the second server
BIG = '''\
container big
{
	unit<uint64> cell := range(uint64, 0u64, 400000000u64);
	attribute<float64> x (cell) := float64(id(cell));
	parameter<float64> total := sum(x);
}
'''

failures: list[str] = []


def check(condition: bool, what: str, detail: object = None) -> None:
    if condition:
        print(f'  ok    {what}')
    else:
        print(f'  FAIL  {what}')
        if detail is not None:
            print('        ' + json.dumps(detail, indent=1, default=str)[:3000].replace('\n', '\n        '))
        failures.append(what)


async def call(session: ClientSession, tool: str, **arguments) -> tuple[dict, bool]:
    started = time.perf_counter()
    result = await session.call_tool(tool, arguments)
    seconds = time.perf_counter() - started
    data = result.structured_content
    if data is None:
        text = ''.join(getattr(c, 'text', '') for c in result.content)
        try:
            data = json.loads(text)
        except json.JSONDecodeError:
            data = {'text': text}
    if isinstance(data, dict) and set(data) == {'result'} and isinstance(data['result'], dict):
        data = data['result']
    print(f'> {tool}({", ".join(f"{k}={v!r}" for k, v in arguments.items())}) in {seconds:.1f} s')
    return data, bool(result.is_error)


def server_parameters(args, roots: list[Path], export: Path, work: Path, extra: list[str]) -> StdioServerParameters:
    server_args = ['-m', 'geodms_mcp', '--geodmsrun', args.geodmsrun, '--export-dir', str(export), '--work-dir', str(work)]
    for root in roots:
        server_args += ['--config-root', str(root)]
    env = dict(os.environ)
    if not args.installed:
        env['PYTHONPATH'] = str(Path(__file__).resolve().parent.parent)
    return StdioServerParameters(command=sys.executable, args=server_args + extra, env=env)


async def main_checks(args, examples: Path, configs: Path, export: Path, work: Path, outside: Path) -> None:
    async with stdio_client(server_parameters(args, [examples, configs], export, work, [])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            names = {t.name for t in (await session.list_tools()).tools}
            check(TOOLS <= names, 'the server offers the six tools', sorted(names))

            data, error = await call(session, 'version')
            check(not error and data.get('geodms_version'), 'version names the GeoDMS version', data)

            function_dms = str(examples / 'function.dms')
            data, error = await call(session, 'load_config', config=function_dms)
            check(not error and data.get('ok') is True, 'load_config loads examples/function.dms', data)

            data, error = await call(session, 'list_items', config=function_dms, item='/', depth=1)
            paths = {i.get('path') for i in data.get('items', [])} if not error else set()
            check({'/Road', '/congestion', '/morning'} <= paths, 'list_items lists the tree of function.dms', data)

            data, error = await call(session, 'list_items', config=function_dms, item='/Road', depth=1)
            flow = next((i for i in data.get('items', []) if i.get('path') == '/Road/flow'), None) if not error else None
            check(flow is not None and flow.get('value_type') == 'float64' and flow.get('domain_unit') == '/Road',
                  'list_items describes /Road/flow', data)

            data, error = await call(session, 'item_info', config=function_dms, item='/congestion')
            check(not error and data.get('ok') and 'morning/result' in (data.get('item') or {}).get('expr', ''),
                  'item_info gives the expression of /congestion', data)

            data, error = await call(session, 'item_info', config=function_dms, item='/')
            check(not error and data.get('ok') and not data.get('errors') and (data.get('item') or {}).get('kind') == 'container'
                  and '@sourcedescr:' not in data.get('source_description', ''),
                  'item_info describes the root without errors', data)

            data, error = await call(session, 'compute', config=function_dms, item='/congestion')
            stats = data.get('results', [{}])[0].get('statistics', {}) if not error and data.get('results') else {}
            check(data.get('ok') is True and stats, 'compute gives the statistics of /congestion', data)
            check(any(k.lower().startswith('sum') and v.startswith('3') for k, v in stats.items()),
                  'the sum of /congestion is 3', stats)

            data, error = await call(session, 'explain_value', config=function_dms, item='/evening', index=1)
            check(not error and data.get('ok') and data.get('explanation'), 'explain_value explains /evening[1]', data)

            data, error = await call(session, 'load_config', config=str(outside / 'elsewhere.dms'))
            check(error and 'not under a configuration folder' in data.get('text', ''),
                  'a configuration outside the configuration folders is refused, with the reason', data)

            data, error = await call(session, 'compute', config=function_dms, item='/Road/../..')
            check(error and 'is not an item path' in data.get('text', ''), 'an item path with .. is refused', data)

            data, error = await call(session, 'compute', config=str(configs / 'supplier_write_outside.dms'), item='/consumer')
            check(data.get('ok') is False and any('Restricted mode' in e for e in data.get('errors', [])),
                  'a supplier that would write outside the allowed folders fails consumer', data)
            check(not (outside / 'tab.dbf').exists(), 'nothing was written outside the allowed folders')

            data, error = await call(session, 'compute', config=str(configs / 'exec.dms'), item='/exitcode')
            check(data.get('ok') is False and any('Restricted mode' in e and 'exec_ec' in e for e in data.get('errors', [])),
                  'exec_ec fails with the message of restricted mode', data)

            data, error = await call(session, 'compute', config=str(configs / 'supplier_write_export.dms'), item='/consumer')
            check(data.get('ok') is True, 'a supplier that writes in the export folder works', data)
            check((export / 'tab.dbf').exists(), 'the export folder holds the written file')

    async with stdio_client(server_parameters(args, [configs], export, work,
                                              ['--max-commit-gb', '1', '--timeout-sec', '60'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            data, error = await call(session, 'compute', config=str(configs / 'big.dms'), item='/total')
            expected = 'LIMIT(commit)' if sys.platform == 'win32' else 'LIMIT(memory)'
            check(data.get('result') == expected, f'a call over the memory limit returns {expected}', data)

    # 10 ms: less than GeoDmsRun needs to start, so that every machine reaches the limit
    async with stdio_client(server_parameters(args, [examples], export, work,
                                              ['--max-commit-gb', '0', '--timeout-sec', '0.01'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            data, error = await call(session, 'compute', config=str(examples / 'function.dms'), item='/congestion')
            check(data.get('result') == 'LIMIT(time)', 'a call over the time limit returns LIMIT(time)', data)


def main() -> int:
    p = argparse.ArgumentParser(description='Drives the GeoDMS MCP server over stdio (#1356).')
    p.add_argument('--geodmsrun', required=True)
    p.add_argument('--examples', required=True, help='the folder that holds function.dms')
    p.add_argument('--installed', action='store_true', help='test the installed geodms_mcp, not the source tree')
    args = p.parse_args()

    examples = Path(args.examples).resolve()
    root = Path(tempfile.mkdtemp(prefix='geodms_mcp_test_'))
    try:
        configs, export, work, outside = (root / n for n in ('configs', 'export', 'work', 'outside'))
        for folder in (configs, export, work, outside):
            folder.mkdir()
        (configs / 'supplier_write_outside.dms').write_text(SUPPLIER_WRITE.format(folder=outside.as_posix()), encoding='utf-8')
        (configs / 'supplier_write_export.dms').write_text(SUPPLIER_WRITE.format(folder=export.as_posix()), encoding='utf-8')
        (configs / 'exec.dms').write_text(EXEC_EC, encoding='utf-8')
        (configs / 'big.dms').write_text(BIG, encoding='utf-8')
        (outside / 'elsewhere.dms').write_text('container elsewhere { parameter<int32> x := 1; }\n', encoding='utf-8')
        asyncio.run(main_checks(args, examples, configs, export, work, outside))
    finally:
        shutil.rmtree(root, ignore_errors=True)

    if failures:
        print(f'*** {len(failures)} MCP check(s) failed: {"; ".join(failures)} ***')
        return 1
    print('=== all MCP checks passed ===')
    return 0


if __name__ == '__main__':
    sys.exit(main())
