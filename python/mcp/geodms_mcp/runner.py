# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""Runs one GeoDmsRun in a child process under a memory limit and a wall-clock limit (#1356).

The limits are those of testcases/case_guard.ps1 and testcases/run_testcases.sh, with the same
defaults (8 GB, 300 s; 0 switches a limit off):

- Windows: the child runs in a job object with JOB_OBJECT_LIMIT_PROCESS_MEMORY, so an allocation
  that would take its commit past the limit fails inside the child. It is created suspended and
  resumed only once it is in the job, and the job is closed with KILL_ON_JOB_CLOSE, so the child
  and whatever it started never outlive the call. The limit is reported as 'commit'.
- Linux: there is no limit on the commit of one process, so, as run_testcases.sh does, the
  resident memory of the child (VmHWM in /proc/<pid>/status) is read while it runs and its
  process group is killed when it reaches the limit. The limit is reported as 'memory'.
- At the wall-clock limit the child (on Windows the job, on Linux its process group) is killed,
  reported as 'time'.
"""

from __future__ import annotations

import os
import subprocess
import sys
import time
from dataclasses import dataclass

GB = 1024 ** 3
POLL_SEC = 0.2  # how often the Linux guard reads the memory of the child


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

    def _run_windows(args, env, cwd, output_file, max_memory_gb, timeout_sec) -> RunResult:
        max_bytes = int(max_memory_gb * GB) if max_memory_gb > 0 else 0
        job = _kernel32.CreateJobObjectW(None, None)
        _check(bool(job), 'CreateJobObjectW')
        port = None
        try:
            limits = _EXTENDED_LIMIT()
            limits.BasicLimitInformation.LimitFlags = _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if max_bytes:
                limits.BasicLimitInformation.LimitFlags |= _JOB_OBJECT_LIMIT_PROCESS_MEMORY
                limits.ProcessMemoryLimit = max_bytes
            _check(_kernel32.SetInformationJobObject(job, _JobObjectExtendedLimitInformation,
                                                     ctypes.byref(limits), ctypes.sizeof(limits)), 'SetInformationJobObject')
            # the job reports a process that runs into its memory limit on this port
            port = _kernel32.CreateIoCompletionPort(_INVALID_HANDLE_VALUE, None, None, 1)
            _check(bool(port), 'CreateIoCompletionPort')
            association = _ASSOCIATE_COMPLETION_PORT(job, port)
            _check(_kernel32.SetInformationJobObject(job, _JobObjectAssociateCompletionPortInformation,
                                                     ctypes.byref(association), ctypes.sizeof(association)), 'SetInformationJobObject')

            started = time.monotonic()
            with open(output_file, 'wb') as out:
                proc = subprocess.Popen(args, env=env, cwd=cwd, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                        creationflags=_CREATE_SUSPENDED | _CREATE_NO_WINDOW)
            handle = int(proc._handle)  # the process handle that subprocess keeps
            if not _kernel32.AssignProcessToJobObject(job, handle):
                error = ctypes.get_last_error()
                proc.kill()
                proc.wait()
                raise ctypes.WinError(error, 'cannot put GeoDmsRun in a job object')
            _ntdll.NtResumeProcess(handle)

            timed_out = False
            try:
                proc.wait(timeout=timeout_sec if timeout_sec > 0 else None)
            except subprocess.TimeoutExpired:
                timed_out = True
                _kernel32.TerminateJobObject(job, _TIMEOUT_EXIT_CODE)
                proc.wait()
            seconds = time.monotonic() - started

            # the memory limit message was queued before the exit; ACTIVE_PROCESS_ZERO comes last
            hit_commit = False
            message, key, overlapped = wintypes.DWORD(), ctypes.c_void_p(), ctypes.c_void_p()
            while _kernel32.GetQueuedCompletionStatus(port, ctypes.byref(message), ctypes.byref(key), ctypes.byref(overlapped), 1000):
                if message.value == _JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT:
                    hit_commit = True
                if message.value == _JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO:
                    break
            used = _EXTENDED_LIMIT()
            peak = 0
            if _kernel32.QueryInformationJobObject(job, _JobObjectExtendedLimitInformation, ctypes.byref(used), ctypes.sizeof(used), None):
                peak = used.PeakProcessMemoryUsed
            if max_bytes and peak >= max_bytes:  # delivery of job messages is not guaranteed
                hit_commit = True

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
            if port:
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
