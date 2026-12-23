# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""Runs a child process under a memory limit and a wall-clock limit (#1356).

run_guarded runs one GeoDmsRun to its end; GuardedProcess keeps a worker (worker.py) alive between
requests, which it exchanges with it as lines over the stdin and stdout of the worker. The limits are
those of testcases/case_guard.ps1 and testcases/run_testcases.sh, with the same defaults (8 GB, 300 s;
0 switches a limit off):

- Windows: the child runs in a job object with JOB_OBJECT_LIMIT_PROCESS_MEMORY, so an allocation
  that would take its commit past the limit fails inside the child. It is created suspended and
  resumed only once it is in the job, and the job is closed with KILL_ON_JOB_CLOSE, so the child
  and whatever it started never outlive the call, or, for a worker, the server. The limit is
  reported as 'commit'.
- Linux: there is no limit on the commit of one process, so, as run_testcases.sh does, the
  resident memory of the child (VmHWM in /proc/<pid>/status) is read while it runs and its
  process group is killed when it reaches the limit. The limit is reported as 'memory'. A worker
  gets SIGKILL when the server ends (PR_SET_PDEATHSIG).
- At the wall-clock limit the child (on Windows the job, on Linux its process group) is killed,
  reported as 'time'. For a worker the limit holds for each request, and the memory limit for the
  whole life of the worker: a worker keeps what it calculated.

A worker is killed at a limit only where nothing else stops it: at the wall-clock limit, since the
engine cannot be interrupted from outside, and at the memory limit on Linux, where nothing refuses
the allocation. On Windows the job refuses it; the engine reports the calculation as failed, keeps
the results that were held, and refuses every large allocation after it, and the worker goes on.
In rare cases it ends instead, as a killed worker would (#1418).
"""

from __future__ import annotations

import os
import queue
import subprocess
import sys
import threading
import time
from dataclasses import dataclass

GB = 1024 ** 3
POLL_SEC = 0.2  # how often the Linux guard reads the memory of the child, and a worker request looks at the clock


@dataclass
class RunResult:
    exit_code: int
    output: str          # stdout and stderr of the child, as it wrote them
    seconds: float
    limit: str = ''      # '', 'commit', 'memory' or 'time'
    note: str = ''       # what the limit was and what the child reached
    peak_bytes: int = 0  # peak commit (Windows) or peak resident memory (Linux) of the child


def _gb(n: float) -> str:
    return f'{n / GB:.2f}'.rstrip('0').rstrip('.')


def run_guarded(args: list[str], env: dict[str, str], cwd: str, output_file: str,
                max_memory_gb: float, timeout_sec: float) -> RunResult:
    if sys.platform == 'win32':
        return _run_windows(args, env, cwd, output_file, max_memory_gb, timeout_sec)
    return _run_posix(args, env, cwd, output_file, max_memory_gb, timeout_sec)


def _read_output(output_file: str) -> str:
    with open(output_file, 'rb') as f:
        return f.read().decode('utf-8', errors='replace')


# ---------------------------------------------------------------------------------------------
# Windows: a job object
# ---------------------------------------------------------------------------------------------

if sys.platform == 'win32':
    import ctypes
    from ctypes import wintypes

    _kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    _ntdll = ctypes.WinDLL('ntdll')

    class _IO_COUNTERS(ctypes.Structure):
        _fields_ = [(n, ctypes.c_ulonglong) for n in (
            'ReadOperationCount', 'WriteOperationCount', 'OtherOperationCount',
            'ReadTransferCount', 'WriteTransferCount', 'OtherTransferCount')]

    class _BASIC_LIMIT(ctypes.Structure):
        _fields_ = [
            ('PerProcessUserTimeLimit', ctypes.c_longlong),
            ('PerJobUserTimeLimit', ctypes.c_longlong),
            ('LimitFlags', wintypes.DWORD),
            ('MinimumWorkingSetSize', ctypes.c_size_t),
            ('MaximumWorkingSetSize', ctypes.c_size_t),
            ('ActiveProcessLimit', wintypes.DWORD),
            ('Affinity', ctypes.c_size_t),
            ('PriorityClass', wintypes.DWORD),
            ('SchedulingClass', wintypes.DWORD),
        ]

    class _EXTENDED_LIMIT(ctypes.Structure):
        _fields_ = [
            ('BasicLimitInformation', _BASIC_LIMIT),
            ('IoInfo', _IO_COUNTERS),
            ('ProcessMemoryLimit', ctypes.c_size_t),
            ('JobMemoryLimit', ctypes.c_size_t),
            ('PeakProcessMemoryUsed', ctypes.c_size_t),
            ('PeakJobMemoryUsed', ctypes.c_size_t),
        ]

    class _ASSOCIATE_COMPLETION_PORT(ctypes.Structure):
        _fields_ = [('CompletionKey', ctypes.c_void_p), ('CompletionPort', wintypes.HANDLE)]

    _JobObjectAssociateCompletionPortInformation = 7
    _JobObjectExtendedLimitInformation = 9
    _JOB_OBJECT_LIMIT_PROCESS_MEMORY = 0x100
    _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000
    _JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO = 4
    _JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT = 9
    _CREATE_SUSPENDED = 0x4
    _CREATE_NO_WINDOW = 0x08000000
    _INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
    _TIMEOUT_EXIT_CODE = 0xFFFFFFFE

    _kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    _kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    _kernel32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    _kernel32.QueryInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
    _kernel32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    _kernel32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _kernel32.CreateIoCompletionPort.restype = wintypes.HANDLE
    _kernel32.CreateIoCompletionPort.argtypes = [wintypes.HANDLE, wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
    _kernel32.GetQueuedCompletionStatus.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD),
                                                    ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p), wintypes.DWORD]
    _kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    _ntdll.NtResumeProcess.argtypes = [wintypes.HANDLE]

    def _check(ok: bool, what: str) -> None:
        if not ok:
            raise ctypes.WinError(ctypes.get_last_error(), what)

    def _new_job(max_bytes: int):
        """A job object that kills its processes when it is closed, with the memory limit, and the completion
        port on which it reports a process that runs into that limit."""
        job = _kernel32.CreateJobObjectW(None, None)
        _check(bool(job), 'CreateJobObjectW')
        try:
            limits = _EXTENDED_LIMIT()
            limits.BasicLimitInformation.LimitFlags = _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if max_bytes:
                limits.BasicLimitInformation.LimitFlags |= _JOB_OBJECT_LIMIT_PROCESS_MEMORY
                limits.ProcessMemoryLimit = max_bytes
            _check(_kernel32.SetInformationJobObject(job, _JobObjectExtendedLimitInformation,
                                                     ctypes.byref(limits), ctypes.sizeof(limits)), 'SetInformationJobObject')
            port = _kernel32.CreateIoCompletionPort(_INVALID_HANDLE_VALUE, None, None, 1)
            _check(bool(port), 'CreateIoCompletionPort')
            association = _ASSOCIATE_COMPLETION_PORT(job, port)
            if not _kernel32.SetInformationJobObject(job, _JobObjectAssociateCompletionPortInformation,
                                                     ctypes.byref(association), ctypes.sizeof(association)):
                error = ctypes.get_last_error()
                _kernel32.CloseHandle(port)
                raise ctypes.WinError(error, 'SetInformationJobObject')
            return job, port
        except BaseException:
            _kernel32.CloseHandle(job)
            raise

    def _start_in_job(job, args, **popen_args) -> subprocess.Popen:
        """Starts the child suspended, puts it in the job, and only then lets it run."""
        proc = subprocess.Popen(args, creationflags=_CREATE_SUSPENDED | _CREATE_NO_WINDOW, **popen_args)
        handle = int(proc._handle)  # the process handle that subprocess keeps
        if not _kernel32.AssignProcessToJobObject(job, handle):
            error = ctypes.get_last_error()
            proc.kill()
            proc.wait()
            raise ctypes.WinError(error, f'cannot put {os.path.basename(args[0])} in a job object')
        _ntdll.NtResumeProcess(handle)
        return proc

    def _memory_limit_reached(job, port, max_bytes: int, wait_ms: int, until_exit: bool, seen_peak: int = 0) -> tuple[bool, int]:
        """Whether the job reported that a process ran into its memory limit, and the peak commit of its
        process. The peak never goes down, so it counts only when it reached the limit since seen_peak, the
        peak at the previous call; otherwise every later request to a worker whose peak is at the limit
        would be reported as one that reached it (#1451). Windows sends the message once per process, so a
        later refusal in the same worker is not reported here; the calculation still fails with the error of
        GeoDMS. With until_exit the port is read up to ACTIVE_PROCESS_ZERO, which comes last when the process
        has ended; otherwise only what is queued now."""
        hit = False
        message, key, overlapped = wintypes.DWORD(), ctypes.c_void_p(), ctypes.c_void_p()
        while _kernel32.GetQueuedCompletionStatus(port, ctypes.byref(message), ctypes.byref(key), ctypes.byref(overlapped), wait_ms):
            if message.value == _JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT:
                hit = True
            if until_exit and message.value == _JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO:
                break
        used = _EXTENDED_LIMIT()
        peak = 0
        if _kernel32.QueryInformationJobObject(job, _JobObjectExtendedLimitInformation, ctypes.byref(used), ctypes.sizeof(used), None):
            peak = used.PeakProcessMemoryUsed
        if max_bytes and peak >= max_bytes and seen_peak < max_bytes:  # delivery of job messages is not guaranteed
            hit = True
        return hit, peak

    def _run_windows(args, env, cwd, output_file, max_memory_gb, timeout_sec) -> RunResult:
        max_bytes = int(max_memory_gb * GB) if max_memory_gb > 0 else 0
        job, port = _new_job(max_bytes)
        try:
            started = time.monotonic()
            with open(output_file, 'wb') as out:
                proc = _start_in_job(job, args, env=env, cwd=cwd, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)

            timed_out = False
            try:
                proc.wait(timeout=timeout_sec if timeout_sec > 0 else None)
            except subprocess.TimeoutExpired:
                timed_out = True
                _kernel32.TerminateJobObject(job, _TIMEOUT_EXIT_CODE)
                proc.wait()
            seconds = time.monotonic() - started

            # the memory limit message was queued before the exit; ACTIVE_PROCESS_ZERO comes last
            hit_commit, peak = _memory_limit_reached(job, port, max_bytes, 1000, True)

            result = RunResult(exit_code=proc.returncode, output=_read_output(output_file), seconds=seconds, peak_bytes=peak)
            notes = []
            if hit_commit:
                result.limit = 'commit'
                notes.append(f'commit limit of {_gb(max_bytes)} GB per process reached (peak commit {_gb(peak)} GB)')
            if timed_out:
                result.limit = (result.limit + ',' if result.limit else '') + 'time'
                notes.append(f'wall-clock limit of {timeout_sec:g} s reached, process killed')
            if notes:
                result.note = '; '.join(notes) + f'; exit {proc.returncode} after {seconds:.1f} s'
            return result
        finally:
            _kernel32.CloseHandle(port)
            _kernel32.CloseHandle(job)  # KILL_ON_JOB_CLOSE: nothing the child started survives this


# ---------------------------------------------------------------------------------------------
# Linux: the resident memory of the child, read while it runs
# ---------------------------------------------------------------------------------------------

def _peak_resident_kb(pid: int) -> tuple[int, bool]:
    """VmHWM of the process in kB, and whether it still runs."""
    try:
        with open(f'/proc/{pid}/status') as f:
            state, peak = '', 0
            for line in f:
                key, _, value = line.partition(':')
                if key == 'State':
                    state = value.split()[0] if value.split() else ''
                elif key == 'VmHWM':
                    peak = int(value.split()[0])
            return peak, state not in ('', 'Z')
    except (FileNotFoundError, ProcessLookupError, ValueError):
        return 0, False


def _run_posix(args, env, cwd, output_file, max_memory_gb, timeout_sec) -> RunResult:
    import signal
    max_kb = int(max_memory_gb * 1024 * 1024) if max_memory_gb > 0 else 0
    started = time.monotonic()
    with open(output_file, 'wb') as out:
        proc = subprocess.Popen(args, env=env, cwd=cwd, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                start_new_session=True)
    limit, peak_kb = '', 0
    while proc.poll() is None:
        kb, running = _peak_resident_kb(proc.pid)
        peak_kb = max(peak_kb, kb)
        if max_kb and peak_kb >= max_kb:
            limit = 'memory'
        elif timeout_sec > 0 and time.monotonic() - started >= timeout_sec:
            limit = 'time'
        if limit:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            break
        time.sleep(POLL_SEC)
    proc.wait()
    seconds = time.monotonic() - started
    result = RunResult(exit_code=proc.returncode, output=_read_output(output_file), seconds=seconds, peak_bytes=peak_kb * 1024)
    if limit == 'memory':
        result.limit = 'memory'
        result.note = f'memory limit of {max_memory_gb:g} GB per process reached (peak resident {_gb(peak_kb * 1024)} GB), process killed'
    elif limit == 'time':
        result.limit = 'time'
        result.note = f'wall-clock limit of {timeout_sec:g} s reached, process killed'
    if limit:
        result.note += f'; exit {proc.returncode} after {seconds:.1f} s'
    return result


# ---------------------------------------------------------------------------------------------
# A worker that lives from request to request
# ---------------------------------------------------------------------------------------------

@dataclass
class Exchange:
    line: str | None     # the line that the worker wrote back; None when it wrote none
    seconds: float
    limit: str = ''      # '', 'commit', 'memory' or 'time'
    note: str = ''       # what the limit was and what the worker reached, or how it ended


def _die_with_parent() -> None:
    """In the child, before it runs the worker: SIGKILL when the server ends (prctl PR_SET_PDEATHSIG)."""
    try:
        import ctypes
        import signal
        ctypes.CDLL(None).prctl(1, signal.SIGKILL)
    except Exception:
        pass


class GuardedProcess:
    """A worker under the memory limit that lives from request to request, each request under the wall-clock
    limit. At the wall-clock limit the worker is killed, since the engine cannot be interrupted from outside,
    and so it is at the memory limit on Linux, which nothing there refuses. On Windows the job refuses the
    allocation, and the worker answers and goes on: the exchange reports the limit, but the worker lives;
    in rare cases the engine ends at the limit instead (#1418)."""

    def __init__(self, args: list[str], env: dict[str, str], cwd: str, log_file: str, max_memory_gb: float):
        self.max_memory_gb = max_memory_gb
        self.max_bytes = int(max_memory_gb * GB) if max_memory_gb > 0 else 0
        self.peak_bytes = 0
        self._lines: queue.Queue = queue.Queue()
        self._job = self._port = None
        with open(log_file, 'ab') as log:
            popen_args = dict(env=env, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
            if sys.platform == 'win32':
                self._job, self._port = _new_job(self.max_bytes)
                try:
                    self.proc = _start_in_job(self._job, args, **popen_args)
                except BaseException:
                    self._close_handles()
                    raise
            else:
                self.proc = subprocess.Popen(args, start_new_session=True, preexec_fn=_die_with_parent, **popen_args)
        threading.Thread(target=self._read, name=f'worker {self.proc.pid}', daemon=True).start()

    @property
    def pid(self) -> int:
        return self.proc.pid

    def alive(self) -> bool:
        return self.proc.poll() is None

    def _read(self) -> None:
        try:
            for raw in self.proc.stdout:
                self._lines.put(raw.decode('utf-8', errors='replace'))
        except (OSError, ValueError):  # the pipe was closed by close()
            pass
        self._lines.put(None)

    def _memory_note(self, then: str) -> str:
        """then: 'killed', 'goes on', or how the worker ended by itself."""
        what = 'commit' if sys.platform == 'win32' else 'resident memory'
        then = {'killed': 'worker killed', 'goes on': 'the allocation was refused, and the worker goes on'}.get(then, f'the worker {then}')
        return f'memory limit of {self.max_memory_gb:g} GB per worker reached (peak {what} {_gb(self.peak_bytes)} GB), {then}'

    def _over_memory(self) -> bool:
        if not self.max_bytes:
            return False
        if sys.platform == 'win32':
            hit, self.peak_bytes = _memory_limit_reached(self._job, self._port, self.max_bytes, 0, False, self.peak_bytes)
            return hit
        kb, _ = _peak_resident_kb(self.proc.pid)
        self.peak_bytes = max(self.peak_bytes, kb * 1024)
        return self.peak_bytes >= self.max_bytes

    def exchange(self, line: str | None, timeout_sec: float) -> Exchange:
        """Sends line, or nothing for None, and waits for the line that the worker writes back."""
        started = time.monotonic()
        limit_name = 'commit' if sys.platform == 'win32' else 'memory'
        if line is not None:
            try:
                self.proc.stdin.write((line + '\n').encode('utf-8'))
                self.proc.stdin.flush()
            except OSError:
                pass  # the worker has ended; its end of the output pipe tells the reader so
        while True:
            try:
                answer = self._lines.get(timeout=POLL_SEC)
            except queue.Empty:
                elapsed = time.monotonic() - started
                if sys.platform != 'win32' and self._over_memory():  # on Windows the job refuses the allocation itself
                    self.kill()
                    return Exchange(None, elapsed, limit_name, self._memory_note('killed'))
                if timeout_sec > 0 and elapsed >= timeout_sec:
                    self.kill()
                    return Exchange(None, elapsed, 'time', f'wall-clock limit of {timeout_sec:g} s reached, worker killed')
                continue
            seconds = time.monotonic() - started
            if self._over_memory():
                if sys.platform == 'win32':
                    if answer is not None:  # refused inside the worker, which answered
                        return Exchange(answer.rstrip('\r\n'), seconds, limit_name, self._memory_note('goes on'))
                    # the engine ended at the limit (#1418)
                    self.proc.wait()
                    return Exchange(None, seconds, limit_name, self._memory_note(f'ended with exit code {self.proc.returncode}'))
                self.kill()
                return Exchange(answer, seconds, limit_name, self._memory_note('killed'))
            if answer is None:
                self.proc.wait()
                return Exchange(None, seconds, '', f'the worker ended with exit code {self.proc.returncode}')
            return Exchange(answer.rstrip('\r\n'), seconds)

    def kill(self) -> None:
        if sys.platform == 'win32':
            _kernel32.TerminateJobObject(self._job, _TIMEOUT_EXIT_CODE)
        else:
            import signal
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        self.proc.wait()

    def close(self, quit_line: str, grace_sec: float) -> None:
        """Asks the worker to end, and kills it when it has not after grace_sec."""
        try:
            if self.alive():
                try:
                    self.proc.stdin.write((quit_line + '\n').encode('utf-8'))
                    self.proc.stdin.flush()
                except OSError:
                    pass
                try:
                    self.proc.wait(timeout=grace_sec)
                except subprocess.TimeoutExpired:
                    self.kill()
        finally:
            for pipe in (self.proc.stdin, self.proc.stdout):
                try:
                    pipe.close()
                except OSError:
                    pass
            self._close_handles()

    def _close_handles(self) -> None:
        if self._port:
            _kernel32.CloseHandle(self._port)
            self._port = None
        if self._job:
            _kernel32.CloseHandle(self._job)  # KILL_ON_JOB_CLOSE
            self._job = None
