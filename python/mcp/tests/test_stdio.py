# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""Drives the GeoDMS MCP server over stdio, as an MCP client does, without network (#1356).

    python test_stdio.py --geodmsrun <GeoDmsRun> --examples <folder with function.dms> [--installed]

It starts the server (python -m geodms_mcp) with two configuration folders, the examples folder
and a temporary folder with the configurations that this script writes, and an export folder. It
then loads examples/function.dms, lists its tree, computes one item and explains one value. In the
same loaded configuration it adds a parameter and an attribute, computes them, reads their values,
changes an expression and computes again, adds a table with a storage in the export folder and
writes it, and checks that none of that loaded the configuration again. It checks the guards: a configuration outside the configuration folders is refused; an item
whose supplier writes a storage outside the allowed folders fails with the message of restricted
mode, and so does exec_ec, also in an added item; a write in the export folder succeeds; a load
beyond the number of configurations that the server keeps loaded is refused until close_config
closes one. A call over the memory limit returns LIMIT(commit) on Windows or LIMIT(memory) on Linux,
after which the server has loaded the configuration again and made the added items again; a call
over the time limit returns LIMIT(time). A request with a path outside the configuration folders,
an item path that is not one, a name that is not one or a storage outside the export folder is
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

TOOLS = {'version', 'load_config', 'close_config', 'list_items', 'item_info', 'compute', 'get_values', 'explain_value',
         'add_item', 'set_expr'}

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

# a small configuration in which the client adds items, one of which needs more than the memory limit of 1 GB
REPLAY = '''\
container replay
{
	unit<uint32> obj : nrofrows = 3
	{
		attribute<float64> a : [1.0, 2.0, 3.0];
	}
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


def statistic(data: dict, name: str) -> float | None:
    """The statistic whose name starts with name, of the first result of a compute call, as a number; the
    statistics are text as on the Statistics page, with a thousand separator: '1,500'."""
    results = data.get('results') or [{}]
    text = next((v for k, v in results[0].get('statistics', {}).items() if k.lower().startswith(name)), '')
    try:
        return float(text.replace(',', ''))
    except ValueError:
        return None


def worker(data: dict) -> tuple[int | None, int | None]:
    session = data.get('session') or {}
    return session.get('worker_pid'), session.get('loads')


def server_parameters(args, roots: list[Path], export: Path, work: Path, extra: list[str]) -> StdioServerParameters:
    server_args = ['-m', 'geodms_mcp', '--geodmsrun', args.geodmsrun, '--export-dir', str(export), '--work-dir', str(work)]
    for root in roots:
        server_args += ['--config-root', str(root)]
    env = dict(os.environ)
    if not args.installed:
        env['PYTHONPATH'] = str(Path(__file__).resolve().parent.parent)
    return StdioServerParameters(command=sys.executable, args=server_args + extra, env=env)


async def phase1_checks(session: ClientSession, function_dms: str) -> None:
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
    check(not error and data.get('ok') is True and data.get('results'), 'compute gives the statistics of /congestion', data)
    check(statistic(data, 'sum') == 3, 'the sum of /congestion is 3', data)

    data, error = await call(session, 'explain_value', config=function_dms, item='/evening', index=1)
    check(not error and data.get('ok') and data.get('explanation'), 'explain_value explains /evening[1]', data)


async def phase2_checks(session: ClientSession, function_dms: str, pid: int | None, export: Path) -> None:
    """Items added to the loaded function.dms, computed, read and changed, all in the worker with pid."""
    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='total_flow', kind='parameter',
                             value_type='float64', expr='sum(Road/flow)')
    check(not error and data.get('ok') and (data.get('item') or {}).get('path') == '/total_flow'
          and data['item'].get('kind') == 'parameter', 'add_item adds the parameter /total_flow', data)

    data, error = await call(session, 'add_item', config=function_dms, parent='/Road', name='doubled', kind='attribute',
                             value_type='float64', domain='/Road', expr='flow * 2.0')
    check(not error and data.get('ok') and (data.get('item') or {}).get('domain_unit') == '/Road',
          'add_item adds the attribute /Road/doubled', data)

    data, error = await call(session, 'compute', config=function_dms, item='/total_flow')
    check(not error and data.get('ok') and statistic(data, 'sum') == 750, 'the added /total_flow is 750', data)

    data, error = await call(session, 'get_values', config=function_dms, item='/Road/doubled')
    check(not error and data.get('ok') and data.get('values') == ['200', '400', '100', '800'] and data.get('size') == 4,
          'get_values reads the four values of /Road/doubled', data)

    data, error = await call(session, 'get_values', config=function_dms, item='/Road/doubled', start=2, count=1)
    check(not error and data.get('values') == ['100'], 'get_values reads one value from row 2 on', data)

    data, error = await call(session, 'set_expr', config=function_dms, item='/total_flow', expr='sum(Road/doubled)')
    check(not error and data.get('ok') and (data.get('item') or {}).get('expr') == 'sum(Road/doubled)',
          'set_expr changes the expression of /total_flow', data)

    data, error = await call(session, 'compute', config=function_dms, item='/total_flow')
    check(not error and data.get('ok') and statistic(data, 'sum') == 1500,
          'after set_expr /total_flow is calculated again: 1500', data)

    data, error = await call(session, 'list_items', config=function_dms, item='/Road', depth=1)
    paths = {i.get('path') for i in data.get('items', [])} if not error else set()
    check('/Road/doubled' in paths, 'list_items lists the added /Road/doubled', data)

    data, error = await call(session, 'item_info', config=function_dms, item='/total_flow')
    check(not error and data.get('ok') and (data.get('item') or {}).get('expr') == 'sum(Road/doubled)',
          'item_info gives the changed expression of /total_flow', data)

    data, error = await call(session, 'explain_value', config=function_dms, item='/Road/doubled', index=3)
    check(not error and data.get('ok') and 'flow' in data.get('explanation', ''), 'explain_value explains /Road/doubled[3]', data)

    # an export: a table in the export folder, whose column is written when it is calculated
    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='road_export', kind='unit',
                             value_type='uint32', expr='Road', storage='roads.dbf', storage_type='gdalwrite.vect')
    check(not error and data.get('ok'), 'add_item adds a unit with a storage in the export folder', data)
    data, error = await call(session, 'add_item', config=function_dms, parent='/road_export', name='flow_x2',
                             kind='attribute', value_type='float64', domain='/road_export', expr='Road/doubled')
    check(not error and data.get('ok'), 'add_item adds a column to it', data)
    data, error = await call(session, 'compute', config=function_dms, item='/road_export/flow_x2')
    check(not error and data.get('ok') and statistic(data, 'sum') == 1500, 'the column is calculated', data)
    check((export / 'roads.dbf').exists(), 'calculating the column writes roads.dbf in the export folder')

    check(worker(data) == (pid, 1), 'all of it ran in the worker that loaded function.dms, which loaded it once', data.get('session'))

    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='escape', kind='unit',
                             value_type='uint32', expr='Road', storage='../escape.dbf', storage_type='gdalwrite.vect')
    check(error and 'is not a file name in the export folder' in data.get('text', ''),
          'add_item refuses a storage outside the export folder', data)

    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='total_flow', kind='parameter',
                             value_type='float64', expr='1.0')
    check(not error and data.get('ok') is False and any('already' in e for e in data.get('errors', [])),
          'add_item refuses a name that the parent has already', data)

    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='no name', kind='parameter',
                             value_type='float64')
    check(error and 'is not an item name' in data.get('text', ''), 'add_item refuses a name that is not one', data)

    data, error = await call(session, 'add_item', config=function_dms, parent='/', name='run', kind='parameter',
                             value_type='uint32', expr="exec_ec('no_such_program_i1356')")
    check(not error and data.get('ok'), 'add_item adds a parameter that calls exec_ec', data)
    data, error = await call(session, 'compute', config=function_dms, item='/run')
    check(data.get('ok') is False and any('Restricted mode' in e and 'exec_ec' in e for e in data.get('errors', [])),
          'the added exec_ec fails with the message of restricted mode', data)

    check(worker(data) == (pid, 1), 'the refusals did not load function.dms again', data.get('session'))


async def main_checks(args, examples: Path, configs: Path, export: Path, work: Path, outside: Path) -> None:
    async with stdio_client(server_parameters(args, [examples, configs], export, work, ['--max-sessions', '2'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            names = {t.name for t in (await session.list_tools()).tools}
            check(TOOLS <= names, 'the server offers the ten tools', sorted(names))

            data, error = await call(session, 'version')
            check(not error and data.get('geodms_version') and data.get('max_sessions') == 2,
                  'version names the GeoDMS version and the number of sessions', data)

            function_dms = str(examples / 'function.dms')
            data, error = await call(session, 'load_config', config=function_dms)
            check(not error and data.get('ok') is True, 'load_config loads examples/function.dms', data)
            pid, loads = worker(data)
            check(pid and loads == 1, 'function.dms is loaded once, in a worker', data.get('session'))

            await phase1_checks(session, function_dms)
            await phase2_checks(session, function_dms, pid, export)

            data, error = await call(session, 'load_config', config=str(outside / 'elsewhere.dms'))
            check(error and 'not under a configuration folder' in data.get('text', ''),
                  'a configuration outside the configuration folders is refused, with the reason', data)

            data, error = await call(session, 'compute', config=function_dms, item='/Road/../..')
            check(error and 'is not an item path' in data.get('text', ''), 'an item path with .. is refused', data)

            outside_dms = str(configs / 'supplier_write_outside.dms')
            data, error = await call(session, 'compute', config=outside_dms, item='/consumer')
            check(data.get('ok') is False and any('Restricted mode' in e for e in data.get('errors', [])),
                  'a supplier that would write outside the allowed folders fails consumer', data)
            check('loaded it first' in data.get('session_note', ''), 'a call on a configuration that is not loaded loads it', data)
            check(not (outside / 'tab.dbf').exists(), 'nothing was written outside the allowed folders')

            exec_dms = str(configs / 'exec.dms')
            data, error = await call(session, 'compute', config=exec_dms, item='/exitcode')
            check(error and 'at most 2 configurations' in data.get('text', '') and 'close_config' in data.get('text', ''),
                  'a third configuration is refused while two are loaded, with the way out', data)

            data, error = await call(session, 'close_config', config=outside_dms)
            check(not error and data.get('closed') is True and len(data.get('sessions', [])) == 1,
                  'close_config closes a configuration', data)

            data, error = await call(session, 'compute', config=exec_dms, item='/exitcode')
            check(data.get('ok') is False and any('Restricted mode' in e and 'exec_ec' in e for e in data.get('errors', [])),
                  'exec_ec fails with the message of restricted mode', data)
            await call(session, 'close_config', config=exec_dms)

            data, error = await call(session, 'compute', config=str(configs / 'supplier_write_export.dms'), item='/consumer')
            check(data.get('ok') is True, 'a supplier that writes in the export folder works', data)
            check((export / 'tab.dbf').exists(), 'the export folder holds the written file')

            data, error = await call(session, 'load_config', config=function_dms)
            check(not error and data.get('ok') and worker(data)[0] != pid, 'load_config loads function.dms afresh', data)
            data, error = await call(session, 'compute', config=function_dms, item='/total_flow')
            check(data.get('ok') is False, 'loaded afresh, function.dms has no /total_flow', data)

    async with stdio_client(server_parameters(args, [configs], export, work,
                                              ['--max-commit-gb', '1', '--timeout-sec', '60'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            replay_dms = str(configs / 'replay.dms')
            data, error = await call(session, 'load_config', config=replay_dms)
            pid, _ = worker(data)
            check(not error and data.get('ok'), 'load_config loads replay.dms under a memory limit of 1 GB', data)
            for parent, name, kind, value_type, domain, expr in (
                    ('/', 'total_a', 'parameter', 'float64', '', 'sum(obj/a)'),
                    ('/', 'cell', 'unit', 'uint64', '', 'range(uint64, 0u64, 400000000u64)'),  # 400 million rows
                    ('/', 'x', 'attribute', 'float64', '/cell', 'float64(id(cell))'),        # 3.2 GB
                    ('/', 'total_x', 'parameter', 'float64', '', 'sum(x)')):
                data, error = await call(session, 'add_item', config=replay_dms, parent=parent, name=name, kind=kind,
                                         value_type=value_type, domain=domain, expr=expr)
                check(not error and data.get('ok'), f'add_item adds /{name} to replay.dms', data)
            data, error = await call(session, 'set_expr', config=replay_dms, item='/total_a', expr='sum(obj/a) * 2.0')
            check(not error and data.get('ok'), 'set_expr changes the expression of /total_a', data)
            data, error = await call(session, 'compute', config=replay_dms, item='/total_x')
            expected = 'LIMIT(commit)' if sys.platform == 'win32' else 'LIMIT(memory)'
            check(data.get('result') == expected, f'a call over the memory limit returns {expected}', data)
            check('made the 5 changes again' in data.get('session_note', ''),
                  'after the limit the server loaded replay.dms again and made the five changes again', data)
            data, error = await call(session, 'compute', config=replay_dms, item='/total_a')
            check(not error and data.get('ok') and statistic(data, 'sum') == 2 * (1 + 2 + 3),
                  'the added /total_a, with its changed expression, still works after the limit: 12', data)
            new_pid, loads = worker(data)
            check(new_pid != pid and loads == 2, 'in a new worker, which loaded replay.dms for the second time', data.get('session'))

    # 10 ms: less than a worker needs to start, so that every machine reaches the limit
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
        (configs / 'replay.dms').write_text(REPLAY, encoding='utf-8')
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
