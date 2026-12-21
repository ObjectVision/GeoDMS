# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""The worker of the GeoDMS MCP server (#1356): a process that keeps one configuration loaded.

    python -m geodms_mcp.worker --geodms-dir <folder of the geodms module> --log <file>

The server starts one worker per configuration that a client loads (session.py), in restricted mode,
with a LocalData folder of its own and under the memory limit, as it started a GeoDmsRun per call
before. The worker imports the geodms module of the GeoDMS installation whose GeoDmsRun the server
found, so that both run the same engine.

It reads one request per line from stdin, a JSON object with 'op' and the arguments of that operation,
and writes one reply per line, a JSON object with 'ok' and either 'result' or 'error', with the
warnings and errors that the engine reported during the request ('messages', from
geodms.take_messages()), the state of the held results ('handles') and what the worker has in memory
('memory_bytes'). Its first line says that it is ready, with the GeoDMS version, or why it could not
start. Everything else that the engine or Python writes to the standard output or error of the process
goes to the file named by --log, so that the replies are the only lines that the server reads.

The engine is sure to keep a calculated result only while something has an interest in its item, and frees
one of more than 128 bytes when the last interest goes, so that a request that reads it usually calculates
it again; now and then the result outlives the request.
A held result, a DataHandle of the geodms module, keeps that interest from hold to release: requests that
read the item, or calculate something from it, use it, until something it depends on changes. Freed
memory the engine keeps in part for its next calculations (pieces of 8 KB to 1 MB), so memory_bytes need
not fall when a result is freed; a release hands that memory back to the operating system right after it
lets go of the result, so that memory_bytes falls with it. When an allocation is refused at the memory limit of the job on
Windows, the engine fails that calculation, keeps the held results and refuses every large allocation
after it, and the worker goes on; in rare cases the process ends instead (#1418).

The operations:

    load      config                          loads the configuration, once per worker
    list      item, depth                     the records of the items below item, as GeoDmsRun's @list
    info      item                            the record of one item, its description, properties and storages
    compute   item                            calculates the item; the statistics of a data item
    values    item, start, count              the values of a data item as text
    explain   item, index                     the Value Info page of one value, as text
    add       parent, name, kind, value_type, domain, values_unit, composition, expr, storage, storage_type
                                              adds an item to the loaded tree with the builders of geodms,
                                              with the storage that it is written to when it is calculated
    set_expr  item, expr                      changes the expression of an item; ok false with changed true
                                              when the item fails with the expression that the engine took
    hold      item, id, calculate, lost       calculates the item and keeps its result under the name id;
                                              with calculate false it is kept from its next calculation on,
                                              and lost says why an earlier worker lost it
    handles                                   the records of the held results
    release   id                              releases a held result, then does what free does; how many bytes
    free                                      hands the freed memory that the engine keeps for its next
                                              calculations back to the operating system; how many bytes
    quit                                      ends the worker
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import sys
import sysconfig
import traceback

from . import parse

MAX_VALUES = 1000         # values that one values request returns at most
PROPERTIES = ('Descr', 'Label', 'StorageName', 'StorageType', 'StorageReadOnly', 'SyncMode', 'IntegrityCheck',
              'SpatialReference', 'Format', 'url')  # what info reports of an item, when it is set
SOURCE_DESCR_MODES = (('configured', 'Configured Source Descriptions'), ('read_only', 'Read Only Storage Managers'),
                      ('write_only', 'Non-Read Only Storage Managers'), ('all', 'Utilized Storage Managers'))
COMPOSITIONS = {'': 'Single', 'single': 'Single', 'polygon': 'Polygon', 'sequence': 'Sequence', 'multipoint': 'MultiPoint'}


class RequestError(Exception):
    """A request that cannot be done as asked, reported to the client as it is."""


class Failed(RequestError):
    """A request that did what it asked, but whose item fails afterwards: the reply has ok false, the reason as its
    error, and the result as well, such as a set_expr whose expression the engine took (changed: true)."""

    def __init__(self, message: str, result: dict):
        super().__init__(message)
        self.result = result


def memory_bytes() -> int:
    """What this worker has in memory now, as the memory limit of the server counts it: its commit (private bytes)
    on Windows, its resident memory on Linux; 0 when that cannot be read."""
    try:
        if sys.platform == 'win32':
            import ctypes
            from ctypes import wintypes

            class Counters(ctypes.Structure):  # PROCESS_MEMORY_COUNTERS_EX
                _fields_ = [('cb', wintypes.DWORD), ('PageFaultCount', wintypes.DWORD)] + \
                           [(n, ctypes.c_size_t) for n in ('PeakWorkingSetSize', 'WorkingSetSize', 'QuotaPeakPagedPoolUsage',
                                                           'QuotaPagedPoolUsage', 'QuotaPeakNonPagedPoolUsage',
                                                           'QuotaNonPagedPoolUsage', 'PagefileUsage', 'PeakPagefileUsage',
                                                           'PrivateUsage')]

            kernel32, psapi = ctypes.WinDLL('kernel32'), ctypes.WinDLL('psapi')
            kernel32.GetCurrentProcess.restype = wintypes.HANDLE
            psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
            counters = Counters()
            counters.cb = ctypes.sizeof(Counters)
            if psapi.GetProcessMemoryInfo(kernel32.GetCurrentProcess(), ctypes.byref(counters), counters.cb):
                return counters.PrivateUsage
            return 0
        with open('/proc/self/status') as f:
            for line in f:
                if line.startswith('VmRSS:'):
                    return int(line.split()[1]) * 1024
    except (OSError, ValueError, AttributeError):
        pass
    return 0


def module_file_name() -> str:
    """The file name of the geodms extension for this interpreter, such as geodms.cp313-win_amd64.pyd."""
    return 'geodms' + sysconfig.get_config_var('EXT_SUFFIX')


def import_geodms(folder: str):
    """The geodms module of the GeoDMS installation in folder, imported as a setup is used (Python-bindings on
    the wiki): the folder on sys.path, and at the front of PATH, where the engine finds GDAL."""
    if not os.path.isfile(os.path.join(folder, module_file_name())):
        present = sorted(os.path.basename(f) for f in glob.glob(os.path.join(folder, 'geodms.*')) if f.endswith(('.pyd', '.so')))
        raise RequestError(f'{folder} has no {module_file_name()}, the geodms module for Python '
                           f'{sys.version_info.major}.{sys.version_info.minor}; it has {", ".join(present) or "no geodms module"}. '
                           f'Run the server with a Python of a version that the installation has the module for.')
    sys.path.insert(0, folder)
    if hasattr(os, 'add_dll_directory'):
        os.add_dll_directory(folder)
    os.environ['PATH'] = folder + os.pathsep + os.environ.get('PATH', '')
    import geodms
    # get_values and hold_result hold the item they read (#1356); a module from before hold() would let the
    # worker start and then fail in the middle of a call.
    if not hasattr(geodms.DataItem, 'hold'):
        raise RequestError(f'the geodms module in {folder} ({geodms.version()}) has no hold(), which this server '
                           f'needs; run it with a GeoDMS of its own version')
    return geodms


class Worker:
    def __init__(self, geodms):
        self.geodms = geodms
        self.engine = geodms.Engine()
        self.config = None
        self.root = None
        self.loads = 0
        self.handles: dict = {}  # the held results by the name that the server gave them, DataHandles of geodms
        self.lost: dict = {}     # per held result that an earlier worker lost: why, until it is calculated again

    # ----------------------------------------------------------------------------- helpers

    def find(self, path: str, what: str = 'item'):
        if self.root is None:
            raise RequestError('no configuration is loaded')
        if path in ('', '/'):
            return self.root
        item = self.root.find(path)
        if item.is_null():
            raise RequestError(f"there is no {what} {path} in the configuration")
        return item

    def data_item(self, path: str):
        item = self.find(path)
        if not item.isDataItem():
            raise RequestError(f'{path} is a {item.kind()}, not an attribute or a parameter')
        return item.asDataItem()

    def unit(self, path: str, what: str):
        item = self.find(path, what)
        if not item.isUnitItem():
            raise RequestError(f'{path} is a {item.kind()}, not a unit, so it cannot be the {what}')
        return item.asUnitItem().asConst()

    @staticmethod
    def unit_name(unit) -> str:
        """As @list names a unit: by its path, or by its value type for a default unit."""
        if unit.is_null():
            return ''
        return unit.full_name() or unit.value_type()

    def record(self, item) -> dict:
        """The record of an item, with the fields of GeoDmsRun's @list (ListLine in run/exe/src/MainRun.cpp)."""
        is_root = item.full_name() == self.root.full_name()
        record = {'path': '/' if is_root else item.full_name(), 'kind': item.kind()}
        fail = ''
        try:
            if record['kind'] not in ('function', 'template') and not item.in_template():  # a body is not instantiated
                if item.isDataItem():
                    data = item.asDataItem()
                    values = data.values_unit()
                    if not values.is_null():
                        record['value_type'] = values.value_type()
                        record['values_unit'] = self.unit_name(values)
                    record['domain_unit'] = self.unit_name(data.domain_unit())
                elif item.isUnitItem():
                    record['value_type'] = item.asUnitItem().value_type()
            expr = item.expr()
            if expr:
                record['expr'] = expr
        except RuntimeError as e:
            fail = str(e)
        if not fail:
            fail = item.fail_reason()
        if fail:
            record['fail'] = fail
        return record

    def with_lost(self, record: dict) -> dict:
        """Adds why an earlier worker lost the result, for as long as it is not calculated again: also when it is
        stale, because a change that the new worker made again after the hold made it so."""
        name = record['handle']
        if name in self.lost:
            if record['state'] in ('not calculated', 'stale'):
                record['lost'] = self.lost[name]
            else:
                del self.lost[name]
        return record

    def handle_record(self, name: str) -> dict:
        """The record of a held result: its name, item and state, and for a current one of a data item its
        number of elements and value type."""
        h = self.handles[name]
        record = {'handle': name, 'item': h.full_name()}
        try:
            record['state'] = h.state()
            if record['state'] == 'current':
                item = h.item()
                if item.isDataItem():
                    data = item.asDataItem()
                    record['elements'] = data.size()
                    record['value_type'] = data.values_unit().value_type()
            elif record['state'] == 'failed':
                record['fail'] = h.item().fail_reason()
        except RuntimeError as e:
            record.setdefault('state', 'failed')
            record['fail'] = str(e)
        return self.with_lost(record)

    def handle_state(self, name: str) -> dict:
        h = self.handles[name]
        try:
            state = h.state()
        except RuntimeError:
            state = 'failed'
        return self.with_lost({'handle': name, 'item': h.full_name(), 'state': state})

    def held(self, it) -> list[dict]:
        """What a read of it uses: the handles that hold it, each made current first. A handle whose result was
        current is read as it is; one that went stale is calculated again, as the read would have done."""
        name = it.full_name()
        notes = []
        for handle_name, h in self.handles.items():
            if h.is_held() and h.full_name() == name:
                before = h.state()
                notes.append({'handle': handle_name, 'state': before, 'recalculated': h.refresh()})
        return notes

    # ----------------------------------------------------------------------------- operations

    def op_load(self, config: str) -> dict:
        if self.config is not None:
            raise RequestError('this worker has a configuration loaded already')
        self.config = self.engine.load_config(config)
        self.root = self.config.root()
        self.loads += 1
        self.root.update_metainfo()
        return {'root': self.record(self.root)}

    def op_list(self, item: str, depth: int, max_items: int) -> dict:
        items: list[dict] = []
        truncated = False

        def walk(it, d):
            nonlocal truncated
            if len(items) == max_items:
                truncated = True
                return
            rec = self.record(it)
            items.append(rec)
            if d and 'fail' not in rec:
                for sub in it.sub_items():
                    walk(sub, d - 1)

        walk(self.find(item), depth)
        return {'items': items, 'truncated': truncated}

    def op_info(self, item: str) -> dict:
        it = self.find(item)
        properties = {}
        for name in PROPERTIES:
            try:
                value = it.get_property(name)
            except KeyError:
                continue
            if value:
                properties[name] = value
        lines = [f'@sourcedescr {it.full_name()}'] if it is not self.root else []
        if it is not self.root:  # as in phase 1, the root of a configuration has no source of its own
            for mode, title in SOURCE_DESCR_MODES:
                lines.append(f'{title}:{it.source_descr(mode)}')
        return {'item': self.record(it), 'properties': properties, 'source_description': '\n'.join(lines)}

    @staticmethod
    def with_held(result: dict, held: list[dict]) -> dict:
        if held:
            result['held'] = held
        return result

    def op_compute(self, item: str) -> dict:
        it = self.find(item)
        held = self.held(it)
        if not it.isDataItem():
            ok = it.update()
            return self.with_held({'item': self.record(it), 'updated': ok, 'results': []}, held)
        statistics = it.asDataItem().statistics()  # raises, with the reason, when the item fails
        if statistics.get('Count', '0') != '0' and '#Values' not in statistics:
            # an error while the values are read, such as an allocation that the memory limit refused, stops the
            # statistics page after the rows it wrote, without failing the item; the error is among the messages
            raise RequestError(f'the statistics of {item} stopped before its values were read; the errors say why')
        return self.with_held({'results': [{'item': it.full_name(), 'statistics': statistics}]}, held)

    def op_values(self, item: str, start: int, count: int) -> dict:
        data = self.data_item(item)
        held = self.held(data)
        # each value is read by a call of its own, which holds the item only for itself; without one interest for
        # the whole request, a result that the engine does not keep would be calculated again for every value.
        # hold() calculates the item and raises when that fails, but does not evaluate the integrity checks, nor
        # does it always mark the item failed; update() does both, and since #1408 calculates the item as well,
        # so it comes after hold(), which keeps the result that update() would otherwise calculate a second time
        try:
            handle = data.hold()
        except RuntimeError:
            if not data.update():
                raise RequestError(f'{item} failed: {data.fail_reason()}') from None
            raise
        with handle:
            if not data.update():
                raise RequestError(f'{item} failed: {data.fail_reason()}')
            size = data.size()
            start = max(0, min(start, size))
            end = min(size, start + max(0, min(count, MAX_VALUES)))
            values = [data.get_value_as_str(i) for i in range(start, end)]
        return self.with_held({'item': item, 'size': size, 'start': start, 'values': values}, held)

    def op_explain(self, item: str, index: int) -> dict:
        data = self.data_item(item)
        held = self.held(data)
        page = data.value_info(index)
        pages = parse.value_info(page)
        return self.with_held({'explanation': pages[0] if pages else parse.html_to_text(page)}, held)

    def op_hold(self, item: str, id: str, calculate: bool = True, lost: str = '') -> dict:
        if id in self.handles:
            raise RequestError(f'this worker has a held result {id} already')
        it = self.find(item)
        self.handles[id] = it.hold(calculate)  # raises, with the reason, for a container or an item that fails
        if lost:
            self.lost[id] = lost
        return {'handle': self.handle_record(id)}

    def op_handles(self) -> dict:
        return {'handles': [self.handle_record(name) for name in self.handles]}

    def op_release(self, id: str) -> dict:
        h = self.handles.pop(id, None)
        if h is None:
            raise RequestError(f'there is no held result {id}; list_handles lists them')
        self.lost.pop(id, None)
        h.release()
        # A client releases a result to make room. The engine keeps the memory it freed for its next
        # calculations, also that of the released result, so the worker hands it back to the operating system
        # here, and the next calculation takes it from the operating system again (#1356).
        result = {'released': {'handle': id, 'item': h.full_name()}}
        if hasattr(self.geodms, 'release_free_memory'):  # since GeoDMS 20.31.0
            result['freed_bytes'] = self.geodms.release_free_memory()
        return result

    def op_free(self) -> dict:
        if not hasattr(self.geodms, 'release_free_memory'):
            raise RequestError(f'the geodms module ({self.geodms.version()}) has no release_free_memory()')
        return {'freed_bytes': self.geodms.release_free_memory()}

    def op_add(self, parent: str, name: str, kind: str, value_type: str = '', domain: str = '', values_unit: str = '',
               composition: str = '', expr: str = '', storage: str = '', storage_type: str = '') -> dict:
        container = self.find(parent, 'parent')
        if container.isDataItem():
            raise RequestError(f'{parent} is a {container.kind()}; items are added to a container or a unit')
        if any(sub.name().lower() == name.lower() for sub in container.sub_items()):
            raise RequestError(f"{parent} has an item {name} already; set_expr changes the expression of an item")
        if composition.lower() not in COMPOSITIONS:
            raise RequestError(f"composition '{composition}' is none of single, polygon, sequence and multipoint")
        vc = getattr(self.geodms.ValueComposition, COMPOSITIONS[composition.lower()])

        def values() -> object:
            if values_unit:
                return self.unit(values_unit, 'values unit')
            if not value_type:
                raise RequestError(f'a {kind} needs a value_type, such as float64, or a values_unit')
            return self.engine.default_unit(value_type)

        if kind == 'container':
            item = container.add_container(name)
        elif kind == 'unit':
            if not value_type:
                raise RequestError('a unit needs a value_type, such as uint32 for a domain or float64 for a quantity')
            item = container.create_unit(name, value_type)
        elif kind == 'parameter':
            item = container.add_data_item(name, self.engine.void_unit(), values(), vc)
        elif kind == 'attribute':
            if not domain:
                raise RequestError('an attribute needs a domain, the path of the unit whose elements it has values for')
            item = container.add_data_item(name, self.unit(domain, 'domain'), values(), vc)
        else:
            raise RequestError(f"kind '{kind}' is none of container, unit, attribute and parameter")
        if expr:
            item.set_expr(expr)
        added = self.find(item.full_name())
        if storage:  # the server gives the path in the export folder; restricted mode refuses any other
            added.set_storage_manager(storage, storage_type, False)
        added.update_metainfo()
        return {'item': self.record(added)}

    def op_set_expr(self, item: str, expr: str) -> dict:
        """The engine takes any expression that it is given, also one that it cannot read or that does not fit
        the item; the item then fails, and so does every item calculated from it, until another set_expr. So
        changed says that the expression is the item's now, and ok that the item works with it."""
        it = self.find(item)
        if it is self.root:
            raise RequestError('the root of a configuration has no expression to change')
        try:
            it.set_expr(expr)
        except RuntimeError:
            # for an item that something holds, the engine reads the expression at once and raises for one that
            # fails, after it took it; whether it did, the expression of the item says
            if it.expr() != expr:
                raise  # it did not: nothing changed
        try:
            it.update_metainfo()
        except RuntimeError:
            pass  # the reason is the failure of the item, which its record gives
        result = {'changed': True, 'item': self.record(it)}
        if 'fail' in result['item']:
            raise Failed(result['item']['fail'], result)
        return result

    # ----------------------------------------------------------------------------- the loop

    def handle(self, request: dict) -> dict:
        self.geodms.take_messages()  # what came before belongs to no request
        try:
            op = request.pop('op')
            handler = getattr(self, f'op_{op}', None)
            if handler is None:
                raise RequestError(f"unknown operation '{op}'")
            reply = {'ok': True, 'result': handler(**request)}
        except Failed as e:
            reply = {'ok': False, 'error': str(e), 'result': e.result}
        except (RequestError, RuntimeError, KeyError, IndexError, TypeError, ValueError) as e:
            reply = {'ok': False, 'error': str(e) or type(e).__name__}
        reply['handles'] = [self.handle_state(name) for name in self.handles]
        reply['messages'] = [list(m) for m in self.geodms.take_messages()]
        reply['loads'] = self.loads
        reply['memory_bytes'] = memory_bytes()
        return reply


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog='geodms_mcp.worker')
    p.add_argument('--geodms-dir', required=True)
    p.add_argument('--log', required=True)
    a = p.parse_args(argv)

    # the replies go over the original stdout; what anything else writes there goes to the log
    replies = os.fdopen(os.dup(1), 'w', encoding='utf-8', newline='\n')
    log = open(a.log, 'ab', buffering=0)
    os.dup2(log.fileno(), 1)
    os.dup2(log.fileno(), 2)
    sys.stdout = open(1, 'w', encoding='utf-8', errors='replace', closefd=False, buffering=1)
    sys.stderr = open(2, 'w', encoding='utf-8', errors='replace', closefd=False, buffering=1)
    sys.stdin.reconfigure(encoding='utf-8')

    def reply(obj: dict) -> None:
        replies.write(json.dumps(obj, ensure_ascii=True) + '\n')
        replies.flush()

    try:
        geodms = import_geodms(a.geodms_dir)
        worker = Worker(geodms)
    except Exception as e:  # anything that keeps the worker from starting is reported, not raised
        traceback.print_exc()
        reply({'ready': False, 'error': f'{type(e).__name__}: {e}', 'pid': os.getpid()})
        return 1
    reply({'ready': True, 'geodms_version': geodms.version(), 'pid': os.getpid()})

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            request = json.loads(line)
        except json.JSONDecodeError as e:
            reply({'ok': False, 'error': f'not a JSON request: {e}', 'messages': [], 'loads': worker.loads})
            continue
        if request.get('op') == 'quit':
            break
        try:
            reply(worker.handle(request))
        except Exception as e:  # a defect of the worker itself: reported, and logged with its trace
            traceback.print_exc()
            reply({'ok': False, 'error': f'internal error of the worker: {type(e).__name__}: {e}', 'messages': [],
                   'loads': worker.loads})
    if worker.config is not None:
        worker.config.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
