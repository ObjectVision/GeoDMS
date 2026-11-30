# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""A configuration that the GeoDMS MCP server keeps loaded (#1356).

A Session holds one worker (worker.py) that loaded one configuration, and the list of what the client did
to it that a new worker has to do again: the items it added, the expressions it changed and the results
it holds. Each request is one exchange with the worker under the wall-clock limit; the worker as a whole
is under the memory limit, so the results that a session holds count against it. The session names each
held result (h1, h2, ...), and the client releases it by that name.

A held result stays held as long as its worker lives. A worker that reaches the memory limit on Windows
can live on: the allocation was refused inside it (runner.py), and the engine keeps the held results,
but refuses every large allocation from then on (s_BlockNewAllocations in the engine), so the session
reports that with every call until the client loads the configuration again; right after the refusal it
has the engine hand the memory that it keeps for reuse back to the operating system, which in a probe kept
the worker alive at the next calculation far more often (_free_after_refusal). Or the worker ends, mostly
with a stack overflow; or the engine hangs until the wall-clock limit ends it, unless it crashes first. Each happens, at the call
that reaches the limit or at a later one.

When the worker is killed at a limit (the wall-clock limit, or the memory limit on Linux), or ends
without an answer, the session starts a new worker, loads the configuration again and makes the same
changes again, in the same order, so that the client keeps its items: every expression that the engine
took, also one with which the item fails. It holds the same items again under the same names, without
calculating them, and each says why its result was lost ('lost') until a call calculates it again. The
result of that request says so. When the new worker does not get that far within the limits, the
session is closed and the result says that load_config starts a new one.
"""

from __future__ import annotations

import json
import shutil
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Callable

from .parse import MAX_MESSAGES
from .runner import Exchange, GuardedProcess

CHANGES = ('add', 'set_expr')  # the operations that change the loaded tree, and that a new worker makes again
REPLAYED = CHANGES + ('hold',)  # what a new worker does again, in the order in which the client did it
QUIT_GRACE_SEC = 10.0          # how long a worker gets to end when the session asks it to
QUIT = json.dumps({'op': 'quit'})
GB = 1024 ** 3
TOOLS = {'compute': 'compute', 'values': 'get_values', 'explain': 'explain_value', 'hold': 'hold_result',
         'add': 'add_item', 'set_expr': 'set_expr', 'list': 'list_items', 'info': 'item_info'}  # what the client called
REFUSED = ('A calculation that needs memory now fails with "memory allocation failed", also after release_handle, '
           'or ends or hangs the worker; the held results stay readable. load_config loads the configuration in a new worker, without the held '
           'results, the added items and the changed expressions of this one.')


class SessionClosed(Exception):
    pass


def split_messages(reply: dict) -> tuple[list[str], list[str]]:
    """The errors and the warnings of a reply of the worker: the error of the reply first, then what the engine
    reported, each once; a message that an earlier error already contains is left out."""
    errors: list[str] = []
    warnings: list[str] = []
    if not reply.get('ok', False) and reply.get('error'):
        errors.append(reply['error'])
    for severity, text in reply.get('messages', []):
        target = errors if severity in ('E', 'F', 'D') else warnings
        if text and not any(text in earlier for earlier in target):
            target.append(text)
    return errors[:MAX_MESSAGES], warnings[:MAX_MESSAGES]


def took(op: str, reply: dict) -> bool:
    """Whether the worker made the change of the request, so that a new worker has to make it again: a
    successful one, or a set_expr whose expression the engine took although the item fails with it."""
    if reply.get('ok'):
        return True
    return op == 'set_expr' and bool((reply.get('result') or {}).get('changed'))


def describe_request(op: str, args: dict) -> str:
    what = TOOLS.get(op, op)
    return f"{what} of {args['item']}" if args.get('item') else what


def describe(change: dict) -> str:
    if change['op'] == 'add':
        return f"add_item {change['name']} in {change['parent']}"
    if change['op'] == 'hold':
        return f"hold_result {change['id']} of {change['item']}"
    return f"set_expr of {change['item']}"


class Session:
    def __init__(self, config: Path, geodms_dir: Path, work_dir: Path, environment: Callable[[Path], dict],
                 max_memory_gb: float, timeout_sec: float, keep_work: bool):
        self.config = config
        self.geodms_dir = geodms_dir
        self.environment = environment
        self.max_memory_gb = max_memory_gb
        self.timeout_sec = timeout_sec
        self.keep_work = keep_work
        work_dir.mkdir(parents=True, exist_ok=True)
        self.folder = Path(tempfile.mkdtemp(prefix='session_', dir=work_dir))
        self.changes: list[dict] = []  # the requests that a new worker makes again (REPLAYED), in their order
        self.process: GuardedProcess | None = None
        self.worker_folder: Path | None = None
        self.workers = 0  # workers that this session started
        self.loads = 0    # times that this session loaded the configuration
        self.holds = 0    # results that this session held, for the name of the next one
        self.handles: list[dict] = []  # the held results and their state, as the last reply of the worker gave them
        self.memory_bytes = 0          # what the worker had in memory after its last reply
        self.refused = ''              # since when the engine of this worker refuses large allocations, if it does
        self.closed = False
        self.lock = threading.Lock()

    def info(self) -> dict:
        alive = self.process is not None and self.process.alive()
        info = {'loads': self.loads, 'changes': sum(c['op'] in CHANGES for c in self.changes),
                'handles': self.handles if alive else [], 'worker_pid': self.process.pid if alive else None,
                'memory_gb': round(self.memory_bytes / GB, 3) if alive else 0, 'max_memory_gb': self.max_memory_gb,
                'closed': self.closed}
        if alive and self.refused:
            info['allocations_refused'] = self.refused
        return info

    def _free_after_refusal(self, refused: Exchange) -> tuple[bool, str, str]:
        """Hands the freed memory that the engine keeps for reuse back to the operating system, right after the
        memory limit refused an allocation in a worker that went on. In a probe of 76 such workers, the next
        calculation that needed memory crashed or hung 10 of the 36 without it; of the 40 with it, 1 ended right
        after the refusal, before that calculation, and none at it (#1356). Returns whether the worker lives on,
        what happened, for the note of the call, and the limit note of the call."""
        ex, reply = self._send({'op': 'free'}, self.timeout_sec)
        if reply is None or not self.process.alive():
            ended = f'LIMIT({ex.limit}): {ex.note}' if ex.limit else ex.note
            limit_note = f'{refused.note}; but then, while the server handed back freed memory: {ended}'
            return False, self._restart(f'LIMIT({refused.limit}): {limit_note}'), limit_note
        self._note_reply(reply)
        if not reply.get('ok'):
            return True, f'Handing back the freed memory failed: {reply.get("error")}', refused.note
        return True, (f'The server handed back {reply["result"]["freed_bytes"] / GB:.2f} GB of freed memory to the '
                      f'operating system, which makes it less likely that the next calculation ends the worker.'), refused.note

    def _note_reply(self, reply: dict | None) -> None:
        if reply:
            self.handles = reply.get('handles', self.handles)
            self.memory_bytes = reply.get('memory_bytes', self.memory_bytes)

    # ----------------------------------------------------------------------------- the worker

    def _send(self, request: dict | None, timeout_sec: float) -> tuple[Exchange, dict | None]:
        ex = self.process.exchange(None if request is None else json.dumps(request, ensure_ascii=True), timeout_sec)
        if ex.line is None:
            return ex, None
        try:
            return ex, json.loads(ex.line)
        except json.JSONDecodeError:
            return ex, {'ok': False, 'error': f'the worker answered with a line that is no JSON: {ex.line[:500]}'}

    def _stop_worker(self) -> None:
        if self.process is not None:
            self.process.close(QUIT, QUIT_GRACE_SEC)
            self.process = None
        if self.worker_folder is not None and not self.keep_work:
            shutil.rmtree(self.worker_folder, ignore_errors=True)
        self.worker_folder = None

    def _start_worker(self) -> tuple[Exchange, dict | None]:
        """Starts a worker and loads the configuration in it, together under the wall-clock limit; returns the
        last exchange and its reply, which is that of the load when the worker started."""
        self._stop_worker()
        self.workers += 1
        self.worker_folder = self.folder / f'worker_{self.workers}'
        local_data = self.worker_folder / 'LocalData'
        local_data.mkdir(parents=True)
        log = self.worker_folder / 'worker.log'
        args = [sys.executable, '-m', 'geodms_mcp.worker', '--geodms-dir', str(self.geodms_dir), '--log', str(log)]
        self.process = GuardedProcess(args, self.environment(local_data), str(self.worker_folder), str(log), self.max_memory_gb)
        started = time.monotonic()
        ex, ready = self._send(None, self.timeout_sec)
        if ready is None:
            return ex, None
        if not ready.get('ready'):
            return ex, {'ok': False, 'error': f"the worker did not start: {ready.get('error', ready)}"}
        remaining = self.timeout_sec - (time.monotonic() - started) if self.timeout_sec > 0 else 0
        if self.timeout_sec > 0 and remaining <= 0:
            self.process.kill()
            return Exchange(None, ex.seconds, 'time', f'wall-clock limit of {self.timeout_sec:g} s reached while the worker started, worker killed'), None
        ex, reply = self._send({'op': 'load', 'config': str(self.config)}, remaining)
        if reply is not None and reply.get('ok'):
            self.loads += 1
        self.handles = []
        self.refused = ''
        self._note_reply(reply)
        return ex, reply

    def _restart(self, why: str) -> str:
        """A new worker with the configuration loaded again and the changes made again; returns what happened,
        for the result. Closes the session when that does not succeed within the limits."""
        ex, reply = self._start_worker()
        if reply is None or not reply.get('ok') or ex.limit:
            reason = f'LIMIT({ex.limit})' if ex.limit else (reply or {}).get('error') or ex.note
            self._close()
            return f'{why}; a new worker could not load the configuration again ({reason}), so the session is closed: load_config starts a new one'
        self._note_reply(reply)
        for change in self.changes:
            if change['op'] == 'hold':  # what made the worker reach a limit is not calculated again unasked
                change = {**change, 'calculate': False, 'lost': why}
            ex, reply = self._send(change, self.timeout_sec)
            if reply is None or not took(change['op'], reply) or ex.limit:
                reason = f'LIMIT({ex.limit})' if ex.limit else (reply or {}).get('error') or ex.note
                self._close()
                return (f'{why}; a new worker loaded the configuration again, but the change {describe(change)} could not be '
                        f'made again ({reason}), so the session is closed: load_config starts a new one')
            self._note_reply(reply)
        nr_changes = sum(c['op'] in CHANGES for c in self.changes)
        nr_holds = len(self.changes) - nr_changes
        changes = f'made the {nr_changes} changes again' if nr_changes else 'had no changes to make again'
        holds = (f'; it holds the {nr_holds} held results again under the same names, but their results were lost '
                 f'with the old worker and are not calculated: the next call that reads one calculates it again') if nr_holds else ''
        return (f'{why}; a new worker loaded the configuration again and {changes}, in the same order{holds}; '
                f'what was calculated before is calculated again when it is asked for')

    @staticmethod
    def _result(ex: Exchange, reply: dict | None) -> dict:
        result: dict = {}
        if ex.limit:
            result['result'] = f'LIMIT({ex.limit})'
            result['limit_note'] = ex.note
        errors, warnings = split_messages(reply or {})
        if reply is None and not ex.limit:
            errors.insert(0, ex.note)  # the worker ended without an answer
        result['errors'] = errors
        result['warnings'] = warnings
        result['ok'] = bool(reply and reply.get('ok')) and not ex.limit
        result.update((reply or {}).get('result') or {})
        return result

    # ----------------------------------------------------------------------------- what the server calls

    def open(self) -> dict:
        """Starts the worker and loads the configuration; closes the session when that fails."""
        with self.lock:
            started = time.monotonic()
            ex, reply = self._start_worker()
            result = self._result(ex, reply)
            if not result['ok']:
                self._close()
            result['seconds'] = round(time.monotonic() - started, 2)
            result['session'] = self.info()
            return result

    def call(self, op: str, **args) -> dict:
        with self.lock:
            if self.closed:
                raise SessionClosed(f'the session of {self.config} is closed')
            started = time.monotonic()
            note = ''
            if self.process is None or not self.process.alive():
                note = self._restart('the worker of this session had ended')
                if self.closed:
                    return {'errors': [note], 'warnings': [], 'ok': False, 'session_note': note,
                            'seconds': round(time.monotonic() - started, 2), 'session': self.info()}
            request = {'op': op, **args}
            if op == 'hold':
                request['id'] = f'h{self.holds + 1}'
            elif op == 'release':  # first, so that a new worker does not hold it again, also when this one ends now
                self.changes = [c for c in self.changes if not (c['op'] == 'hold' and c['id'] == args.get('id'))]
            ex, reply = self._send(request, self.timeout_sec)
            result = self._result(ex, reply)
            if reply is None or not self.process.alive():
                why = f'LIMIT({ex.limit}): {ex.note}' if ex.limit else ex.note
                note = self._restart(why)
            else:
                self._note_reply(reply)
                if op in REPLAYED and took(op, reply):
                    self.changes.append(request)
                    if op == 'hold':
                        self.holds += 1
                if ex.limit:  # the memory limit on Windows: refused inside the worker, which goes on
                    self.refused = self.refused or (
                        f'{describe_request(op, args)} reached the memory limit at {time.strftime("%H:%M:%S")}; '
                        f'from then on GeoDMS refuses every large allocation in this worker. {REFUSED}')
                    went_on, freed, result['limit_note'] = self._free_after_refusal(ex)
                    note = (f'the memory limit refused an allocation of this call, so it failed; the worker goes on with '
                            f'its held results. {REFUSED} {freed}' if went_on else
                            f'the memory limit refused an allocation of this call, so it failed; {freed}')
            if note:
                result['session_note'] = note
            result['seconds'] = round(time.monotonic() - started, 2)
            result['session'] = self.info()
            return result

    def _close(self) -> None:
        self.closed = True
        self._stop_worker()
        if not self.keep_work:
            shutil.rmtree(self.folder, ignore_errors=True)

    def close(self) -> None:
        with self.lock:
            if not self.closed:
                self._close()
