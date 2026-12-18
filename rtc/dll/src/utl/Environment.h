// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  Process/session environment: the global main-window handle, waiting and
 *  yielding, stack-space measurement, child-process launching, message-pump
 *  queries, platform identification (PlatformInfo) and UTF-8/wide-char
 *  conversion. The former registry, file-system, OS-error and time-format
 *  clusters moved to utl/Registry.h, utl/FileSystem.h, utl/PlatformError.h
 *  and utl/TimeFmt.h (header-hygiene-2026-08.md §5A); include those
 *  directly where used.
 */

#if !defined(__UTL_ENVIRONMENT_H)
#define __UTL_ENVIRONMENT_H

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

#include "cpc/Types.h"
#include "ptr/SharedStr.h"

//  -----------------------------------------------------------------------

extern "C" RTC_CALL void* SetGlobalMainWindowHandle(void* hWindow); // Delphi code also calls this
extern "C" RTC_CALL void* GetGlobalMainWindowHandle(); // Delphi code could also call this

//  -----------------------------------------------------------------------

using start_process_result_t = std::pair<HANDLE, HANDLE>;

RTC_CALL void   Wait(UInt32 nrMillisecs);
SizeT  RemainingStackSpace();

// The stack that the meta work gets (PLN-A03). Iterated calculations nest their expressions
// thousands of levels deep (doc/development/recursion-refactor-plan.md), so the executables
// reserve this much for their main thread: /STACK on Windows (DmsDef.props, the CMakeLists of
// run/exe and qtgui/exe), RaiseMainThreadStackLimit on Linux. A thread that takes the meta work
// over gets the same, on every platform and in every host, the Python module included.
constexpr SizeT META_THREAD_STACK_SIZE = SizeT(64) << 20;

// TreeItem::UpdateMetaInfo and TreeItem::SuspendibleUpdate hand their work to a new thread with a
// stack of META_THREAD_STACK_SIZE when no more than this is left on the current one.
constexpr SizeT META_THREAD_HANDOFF_REMAINING_STACK = SizeT(320) << 10;

// Runs work on a new thread whose stack is stackSize bytes, and waits for it. An exception that
// leaves work is rethrown on the calling thread.
RTC_CALL void RunOnNewThreadWithStack(SizeT stackSize, const std::function<void()>& work);

// On Linux the main thread grows its stack up to the soft RLIMIT_STACK, 8 MB by default, and glibc
// takes the default stack of every other thread from that limit as well; the size that
// `ld -z stack-size` writes into PT_GNU_STACK does not enter into either (glibc reads only the flags
// of that header). This raises the soft limit to META_THREAD_STACK_SIZE where the hard limit allows,
// the counterpart of /STACK on Windows, for the main thread only: glibc read the limit for other
// threads before main() started. A child process inherits the raised limit. Call it first in
// main(), before anything measures the stack. On Windows it does nothing.
RTC_CALL void RaiseMainThreadStackLimit();

start_process_result_t StartChildProcess(CharPtr moduleName, Char* cmdLine = nullptr);

// Runs a child process and waits for it; returns its exit code (exec_ec). The child runs in
// currentDir, which must be an existing folder; an empty or null currentDir keeps the current
// folder. The current folder of this process does not change (#1361).
RTC_CALL DWORD  ExecuteChildProcess(CharPtr moduleName, Char* cmdLine, CharPtr currentDir);

extern "C" {

RTC_CALL bool   DMS_CONV HasWaitingMessages();
RTC_CALL void   DMS_CONV DMS_Appl_SetFont();

}	// extern "C"

namespace PlatformInfo
{
	SharedStr GetVersionStr();
	SharedStr GetUserNameA();
	SharedStr GetComputerNameA();
	bool      GetEnv(CharPtr varName, SharedStr& result);
	bool      GetEnvString(CharPtr section, CharPtr key, SharedStr& result);
	SharedStr GetProgramFiles32();
};

RTC_CALL extern std::atomic<UInt32> g_DispatchLockCount;

RTC_CALL std::unique_ptr<wchar_t[]> Utf8_2_wchar(CharPtr utf8str, int strLen = -1);
RTC_CALL std::unique_ptr<wchar_t[]> Utf8_2_wchar(WeakStr utf8str);
auto wchar_2_Utf8Str(const wchar_t* wCharStr, int strLen = -1) -> SharedStr;

#endif // __UTL_ENVIRONMENT_H
