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
closes one. A result held with hold_result, a sort of 10 million values, is read by compute and
get_values, and an item is calculated from it, in a fraction of the time that holding it took; after
set_expr of a supplier it is stale and the next read calculates it again; release_handle releases it
and hands the memory that GeoDMS freed back to the operating system.
set_expr into an expression with an unknown name changes it and fails. A call over the memory limit
returns LIMIT(commit) on Windows, after which the worker goes on with its held result, but refuses a
calculation that needs memory until load_config loads the configuration afresh; or GeoDMS ended at
the limit, or hung until the time limit ended it, at that call or at the next one that needs memory,
and the worker was replaced as when it is killed. Each of these happens, so the test accepts each.
On Linux such a call returns LIMIT(memory), and a call over the time limit LIMIT(time), after which
the server has loaded the configuration again, made the added items and the changed expressions
again, also one that fails, and held the held result again, not calculated and with why it was lost. A request with a path outside the configuration folders,
an item path that is not one, a name that is not one or a storage outside the export folder is
refused with a message that says why.

Before that, on Windows, it checks the memory limit of a worker without GeoDMS: a small Python worker takes memory
page by page until its peak is exactly at the limit, after which a request that needs none is not reported as one
that reached the limit (#1451).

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
         'add_item', 'set_expr', 'hold_result', 'list_handles', 'release_handle'}

# a sort of 10 million values, which GeoDMS calculates again for every call that reads it unless it is held
HELD = '''\
container held
{
	unit<uint32> cell := range(uint32, 0u, 10000000u);
	attribute<float64> r (cell) := rnd_uniform(1u, cell, range(float64, 0.0, 1.0));
	attribute<float64> sorted (cell) := sort(r);
	attribute<float64> after_sort (cell) := sorted * 2.0;
	parameter<float64> total := sum(after_sort);
}
'''

# a worker without GeoDMS: at the request fill it commits memory in ever smaller blocks, down to one page of 4 KB,
# until even that is refused, so that its peak commit is exactly at the limit, and then frees it
FILL_WORKER = '''\
import ctypes, sys
kernel32 = ctypes.WinDLL('kernel32')
kernel32.VirtualAlloc.restype = ctypes.c_void_p
kernel32.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32]
kernel32.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32]
blocks = [None] * 100000
for line in sys.stdin:
    if line.strip() == 'quit':
        break
    n = 0
    if line.strip() == 'fill':
        for size in (1 << 20, 1 << 16, 1 << 12):
            while block := kernel32.VirtualAlloc(None, size, 0x3000, 4):  # MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE
                blocks[n] = block
                n += 1
        for i in range(n):
            kernel32.VirtualFree(blocks[i], 0, 0x8000)  # MEM_RELEASE
    print(n, flush=True)
'''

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

# a sort of 50 million values that takes longer than the time limit of 2 s, beside two small items
TIME = '''\
container time
{
	unit<uint32> obj : nrofrows = 3
	{
		attribute<float64> a : [1.0, 2.0, 3.0];
	}
	parameter<float64> total_a := sum(obj/a);
	attribute<float64> broken (obj) := obj/a * 2.0;
	unit<uint32> cell := range(uint32, 0u, 50000000u);
	attribute<float64> r (cell) := rnd_uniform(1u, cell, range(float64, 0.0, 1.0));
	parameter<float64> total := sum(sort(r));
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


def handle_states(data: dict) -> dict:
    """The state of each held result, as the session record of a call gives it."""
    return {h.get('handle'): h.get('state') for h in (data.get('session') or {}).get('handles', [])}


async def held_checks(session: ClientSession, held_dms: str) -> None:
    """A held intermediate result is read, and calculated from, without calculating it again; it goes stale
    when a supplier changes; a release ends it. The seconds are those that the server measured per call."""
    data, error = await call(session, 'get_values', config=held_dms, item='/sorted', count=1)
    unheld = data.get('seconds', 0)
    check(not error and data.get('ok') and data.get('size') == 10000000, 'get_values reads /sorted without a handle', data)
    data, error = await call(session, 'get_values', config=held_dms, item='/sorted', count=100)
    check(not error and data.get('ok') and len(data.get('values', [])) == 100 and data.get('seconds', 99) < 3 * max(unheld, 0.1),
          f'get_values of 100 values sorts once, as for one value ({data.get("seconds")} s against {unheld} s)', data)

    data, error = await call(session, 'hold_result', config=held_dms, item='/sorted')
    handle = (data.get('handle') or {})
    hold_seconds = data.get('seconds', 0)
    check(not error and data.get('ok') and handle.get('handle') == 'h1' and handle.get('state') == 'current'
          and handle.get('elements') == 10000000 and handle.get('value_type') == 'float64',
          'hold_result calculates /sorted and holds it as h1', data)
    check(handle_states(data) == {'h1': 'current'} and (data.get('session') or {}).get('memory_gb', 0) > 0,
          'the session record lists h1 and what the worker has in memory', data.get('session'))

    data, error = await call(session, 'compute', config=held_dms, item='/sorted')
    check(not error and data.get('ok') and data.get('held') == [{'handle': 'h1', 'state': 'current', 'recalculated': False}]
          and data.get('seconds', 99) < hold_seconds / 4,
          f'compute reads the held /sorted without sorting again ({data.get("seconds")} s against {hold_seconds} s to hold it)', data)
    data, error = await call(session, 'compute', config=held_dms, item='/total')
    check(not error and data.get('ok') and 'held' not in data and data.get('seconds', 99) < hold_seconds / 4,
          f'/total, calculated from the held /sorted, does not sort again ({data.get("seconds")} s)', data)
    data, error = await call(session, 'get_values', config=held_dms, item='/sorted', start=7, count=1)
    before = data.get('values')
    check(not error and data.get('ok') and data.get('seconds', 99) < hold_seconds / 4, 'get_values reads the held /sorted', data)

    data, error = await call(session, 'hold_result', config=held_dms, item='/after_sort')
    check(not error and data.get('ok') and (data.get('handle') or {}).get('handle') == 'h2', 'a second result is held as h2', data)
    data, error = await call(session, 'list_handles', config=held_dms)
    check(not error and [h.get('handle') for h in data.get('handles', [])] == ['h1', 'h2']
          and all(h.get('state') == 'current' for h in data['handles']), 'list_handles lists h1 and h2, both current', data)

    data, error = await call(session, 'set_expr', config=held_dms, item='/r', expr='rnd_uniform(2u, cell, range(float64, 0.0, 1.0))')
    check(not error and data.get('ok') and handle_states(data) == {'h1': 'stale', 'h2': 'stale'},
          'after set_expr of /r, a supplier of both, h1 and h2 are stale', data)
    data, error = await call(session, 'get_values', config=held_dms, item='/sorted', start=7, count=1)
    check(not error and data.get('ok') and data.get('held') == [{'handle': 'h1', 'state': 'stale', 'recalculated': True}]
          and data.get('values') != before and handle_states(data).get('h1') == 'current',
          'the next read calculates the stale h1 again, with other values, and it is current again', data)
    memory_before = (data.get('session') or {}).get('memory_gb', 0)

    data, error = await call(session, 'release_handle', config=held_dms, handle='h1')
    check(not error and data.get('ok') and (data.get('released') or {}).get('item') == '/sorted' and handle_states(data) == {'h2': 'stale'},
          'release_handle releases h1', data)
    freed = data.get('freed_bytes')
    memory_after = (data.get('session') or {}).get('memory_gb', 0)
    check(isinstance(freed, int) and freed > 0 and memory_after <= memory_before - freed / 2 ** 30 / 2,
          f'release_handle hands the memory that GeoDMS freed and keeps for reuse back to the operating system '
          f'({freed} bytes), and the memory of the worker falls with it ({memory_before} GB to {memory_after} GB)', data)
    data, error = await call(session, 'release_handle', config=held_dms, handle='h1')
    check(not error and data.get('ok') is False and any('no held result h1' in e for e in data.get('errors', [])),
          'releasing h1 again is refused', data)
    data, error = await call(session, 'release_handle', config=held_dms, handle='sorted')
    check(error and 'is not the name of a held result' in data.get('text', ''), 'a handle name that is not one is refused', data)
    data, error = await call(session, 'hold_result', config=held_dms, item='/')
    check(not error and data.get('ok') is False and any('container' in e for e in data.get('errors', [])),
          'hold_result of a container is refused', data)
    data, error = await call(session, 'hold_result', config=held_dms, item='/cell')
    check(not error and data.get('ok') and (data.get('handle') or {}).get('state') == 'current',
          'hold_result of a unit calculates it and holds it as h3', data)

    data, error = await call(session, 'set_expr', config=held_dms, item='/after_sort', expr='sorted * no_such_item')
    check(not error and data.get('ok') is False and data.get('changed') is True
          and (data.get('item') or {}).get('expr') == 'sorted * no_such_item'
          and any('no_such_item' in e for e in data.get('errors', [])),
          'set_expr into an expression with an unknown name changes it (changed: true), and fails with the name', data)
    data, error = await call(session, 'list_handles', config=held_dms)
    h2 = next((h for h in data.get('handles', []) if h.get('handle') == 'h2'), {}) if not error else {}
    check(h2.get('state') == 'failed' and 'no_such_item' in h2.get('fail', ''),
          'list_handles gives the held /after_sort as failed, with the reason', data)
    check(worker(data)[1] == 1, 'all of it in one worker, which loaded held.dms once', data.get('session'))


async def refused_checks(session: ClientSession, config: str, data: dict, pid: int | None) -> None:
    """On Windows the memory limit refuses the allocation inside the worker, which goes on with its held result h1 of
    /total_a; GeoDMS then refuses every large allocation in it, until load_config loads the configuration afresh."""
    check(data.get('result') == 'LIMIT(commit)' and data.get('ok') is False
          and any('memory allocation failed' in e for e in data.get('errors', [])),
          'a call over the memory limit returns LIMIT(commit), with the failed allocation', data)
    check(worker(data)[0] == pid and handle_states(data) == {'h1': 'current'}
          and 'allocations_refused' in (data.get('session') or {}) and 'goes on' in data.get('session_note', '')
          and 'handed back' in data.get('session_note', ''),
          'the worker goes on, h1 stays current, the session record says that allocations are refused, and the '
          'server handed back the freed memory', data)
    data, error = await call(session, 'compute', config=config, item='/total_a')
    check(not error and data.get('ok') and statistic(data, 'sum') == 12
          and data.get('held') == [{'handle': 'h1', 'state': 'current', 'recalculated': False}],
          'the held /total_a is read as it is: 12', data)
    data, error = await call(session, 'compute', config=config, item='/x')
    if worker(data)[0] == pid:
        check(not error and data.get('ok') is False and any('memory allocation failed' in e for e in data.get('errors', [])),
              'a calculation that needs memory now fails in the same worker', data)
    else:  # the worker is still at its limit, and GeoDMS ended there this time, or hung until the time limit
        print('  (the next calculation ended the worker: ' + data.get('limit_note', '') + ')')
        check(not error and data.get('result') in ('LIMIT(commit)', 'LIMIT(time)') and handle_states(data) == {'h1': 'not calculated'},
              'a calculation that needs memory ended the worker, and the server holds h1 again in a new one', data)
    data, error = await call(session, 'load_config', config=config)
    check(not error and data.get('ok') and worker(data)[0] != pid and 'allocations_refused' not in (data.get('session') or {})
          and handle_states(data) == {}, 'load_config loads the configuration afresh in a new worker, without h1', data)


async def lost_checks(session: ClientSession, config: str, data: dict, pid: int | None, limit: str, changes: str,
                      held_item: str, held_sum: float) -> None:
    """A limit at which the worker is killed: the new worker made the changes again and holds h1 again, not
    calculated, with why its result was lost, until a read calculates it again."""
    check(data.get('result') == limit, f'a call over the limit returns {limit}', data)
    check(changes in data.get('session_note', '') and 'holds the 1 held results again under the same names' in data.get('session_note', ''),
          f'after the limit the server loaded the configuration again, {changes} and held h1 again', data)
    handles = (data.get('session') or {}).get('handles', [])
    check(handle_states(data) == {'h1': 'not calculated'} and limit in (handles[0].get('lost', '') if handles else ''),
          f'h1 is held again, not calculated, and says it was lost at {limit}', data.get('session'))
    data, error = await call(session, 'compute', config=config, item=held_item)
    check(not error and data.get('ok') and statistic(data, 'sum') == held_sum
          and data.get('held') == [{'handle': 'h1', 'state': 'not calculated', 'recalculated': True}],
          f'{held_item} still works after the limit: {held_sum:g}, calculated again for h1', data)
    new_pid, loads = worker(data)
    handles = (data.get('session') or {}).get('handles', [])
    check(new_pid != pid and loads == 2 and handles and 'lost' not in handles[0],
          'in a new worker, which loaded the configuration for the second time; h1 no longer says lost', data.get('session'))
    data, error = await call(session, 'release_handle', config=config, handle='h1')
    check(not error and data.get('ok') and handle_states(data) == {}, 'h1 is released in the new worker', data)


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
            check(TOOLS <= names, f'the server offers the {len(TOOLS)} tools', sorted(names))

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

            await call(session, 'close_config', config=str(configs / 'supplier_write_export.dms'))
            held_dms = str(configs / 'held.dms')
            await held_checks(session, held_dms)
            data, error = await call(session, 'close_config', config=held_dms)
            check(not error and data.get('closed') is True and all(s.get('config') != held_dms for s in data.get('sessions', [])),
                  'close_config closes held.dms with h2 still held', data)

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
            data, error = await call(session, 'hold_result', config=replay_dms, item='/total_a')
            check(not error and data.get('ok') and handle_states(data) == {'h1': 'current'}, 'hold_result holds /total_a as h1', data)
            data, error = await call(session, 'compute', config=replay_dms, item='/total_x')
            if sys.platform != 'win32':
                await lost_checks(session, replay_dms, data, pid, 'LIMIT(memory)', 'made the 5 changes again', '/total_a', 12)
            elif worker(data)[0] == pid:
                print('  (the worker went on after the refused allocation)')
                await refused_checks(session, replay_dms, data, pid)
            elif data.get('result') == 'LIMIT(time)':  # GeoDMS hung at the limit, until the time limit ended it
                print('  (the worker hung at the limit: ' + data.get('limit_note', '') + ')')
                await lost_checks(session, replay_dms, data, pid, 'LIMIT(time)', 'made the 5 changes again', '/total_a', 12)
            else:  # the worker ended at the limit (#1418)
                print('  (the worker ended at the limit: ' + data.get('limit_note', '') + ')')
                await lost_checks(session, replay_dms, data, pid, 'LIMIT(commit)', 'made the 5 changes again', '/total_a', 12)

    # 2 s: less than the sort of 50 million values in time_dms takes (5.2 s on the machine where this test was
    # written), and more than a new worker needs to start and load replay.dms again
    async with stdio_client(server_parameters(args, [configs], export, work,
                                              ['--max-commit-gb', '4', '--timeout-sec', '2'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            time_dms = str(configs / 'time.dms')
            data, error = await call(session, 'load_config', config=time_dms)
            pid, _ = worker(data)
            check(not error and data.get('ok'), 'load_config loads time.dms under a time limit of 2 s', data)
            data, error = await call(session, 'hold_result', config=time_dms, item='/total_a')
            check(not error and data.get('ok') and handle_states(data) == {'h1': 'current'}, 'hold_result holds /total_a as h1', data)
            data, error = await call(session, 'set_expr', config=time_dms, item='/broken', expr='obj/a * no_such_item')
            check(not error and data.get('ok') is False and data.get('changed') is True,
                  'set_expr gives /broken an expression with an unknown name: changed, and failing', data)
            data, error = await call(session, 'compute', config=time_dms, item='/total')
            await lost_checks(session, time_dms, data, pid, 'LIMIT(time)', 'made the 1 changes again', '/total_a', 6)
            data, error = await call(session, 'item_info', config=time_dms, item='/broken')
            check(not error and (data.get('item') or {}).get('expr') == 'obj/a * no_such_item'
                  and 'no_such_item' in (data.get('item') or {}).get('fail', ''),
                  'the new worker made the set_expr of /broken again, with which /broken fails as before', data)

    # 10 ms: less than a worker needs to start, so that every machine reaches the limit
    async with stdio_client(server_parameters(args, [examples], export, work,
                                              ['--max-commit-gb', '0', '--timeout-sec', '0.01'])) as (read, write):
        async with ClientSession(read, write) as session:
            await session.initialize()
            data, error = await call(session, 'compute', config=str(examples / 'function.dms'), item='/congestion')
            check(data.get('result') == 'LIMIT(time)', 'a call over the time limit returns LIMIT(time)', data)


def peak_checks(root: Path, installed: bool) -> None:
    """The memory limit of a worker whose peak commit is exactly at it (#1451), which GeoDMS reaches only now and then."""
    if not installed:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from geodms_mcp.runner import GuardedProcess
    script = root / 'fill_worker.py'
    script.write_text(FILL_WORKER, encoding='utf-8')
    worker = GuardedProcess([sys.executable, '-I', str(script)], dict(os.environ), str(root), str(root / 'fill_worker.log'), 0.25)
    try:
        for request, limit, what in (
                ('idle', '', 'a request before the memory limit is reached reports no limit'),
                ('fill', 'commit', 'a request that is refused memory reports the limit commit'),
                ('idle', '', 'with the peak at the limit, a request that needs no memory reports no limit'),
                ('idle', '', 'and neither does the next one')):
            reply = worker.exchange(request, 60)
            check(reply.line is not None and reply.limit == limit, what, {'line': reply.line, 'limit': reply.limit, 'note': reply.note})
            if request == 'fill':
                check(worker.peak_bytes == worker.max_bytes, 'the peak commit of the worker is exactly at the limit',
                      {'peak': worker.peak_bytes, 'limit': worker.max_bytes})
    finally:
        worker.close('quit', 5)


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
        (configs / 'time.dms').write_text(TIME, encoding='utf-8')
        (configs / 'held.dms').write_text(HELD, encoding='utf-8')
        (outside / 'elsewhere.dms').write_text('container elsewhere { parameter<int32> x := 1; }\n', encoding='utf-8')
        if sys.platform == 'win32':
            peak_checks(root, args.installed)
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
