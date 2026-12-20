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
RTC_CALL SizeT RemainingStackSpace(); // exported for the guard of the parser (stx, SpiritTools.h)

// The stack of the main thread of GeoDmsRun and GeoDmsGuiQt (PLN-A03). Iterated calculations nest
// their expressions thousands of levels deep (doc/development/recursion-refactor-plan.md), so the
// executables reserve this much for their main thread: /STACK on Windows (DmsDef.props, the
// CMakeLists of run/exe and qtgui/exe), RaiseMainThreadStackLimit on Linux. A thread that takes the
// meta work over gets the setting HandoffThreadStackSizeMB, whose default is the same 64 MB.
constexpr SizeT META_THREAD_STACK_SIZE = SizeT(64) << 20;

// The places that ask whether the stack is nearly used up and then hand their work to a new thread
// (PLN-A02). GeoDmsRun reports per place, at the end of a run, how often it handed off and the lowest
// remaining stack it measured (ReportStackHandoffStatistics). CallCalcResult is the calculation of a
// chain: FuncDC::CallCalcResult asks its arguments for their results on the same stack, and passes
// none of the other three when their meta info is current.
enum class stack_check_site : UInt8 { UpdateMetaInfo, SuspendibleUpdate, IncInterestCount, CallCalcResult, count };

// Bounds of the two hand-off settings, StackHandoffThresholdKB (default 320) and
// HandoffThreadStackSizeMB (default 64); their defaults are in s_RegDWordAttrs (utl/Environment.cpp).
// A value outside its bounds is clamped to it, once, with a warning.
// - The threshold must leave room to start a thread and to run the hand-off itself, and stays above
//   STACK_GUARD_PARSER_REMAINING, the guard of the parser, so that a parse that starts just above
//   the threshold can still nest.
// - The stack of a hand-off thread must exceed the threshold by HANDOFF_THREAD_MIN_USABLE_STACK, or
//   every new thread would hand off again at once, without end; a threshold too close to the stack
//   size is lowered to keep that margin.
// - The upper bound of the stack size is what _beginthreadex takes (an unsigned of bytes); a size
//   the operating system refuses below it makes the hand-off fail with an error, not a crash.
constexpr UInt32 STACK_HANDOFF_THRESHOLD_MIN_KB   = 128;
constexpr UInt32 HANDOFF_THREAD_STACK_SIZE_MIN_MB = 1;
constexpr UInt32 HANDOFF_THREAD_STACK_SIZE_MAX_MB = 4095;
constexpr SizeT  HANDOFF_THREAD_MIN_USABLE_STACK  = SizeT(256) << 10;

// The parser (stx) fails a parse with "nesting too deep" when no more than this is left where its
// grammar nests. Well below STACK_HANDOFF_THRESHOLD_MIN_KB: a calculation rule can be parsed with
// just over the hand-off threshold left, deep in a chain, and should still nest some 50 calls there;
// and large enough to throw and report the parse error, which on Windows runs the catch handlers on
// top of the deepest frame.
constexpr SizeT  STACK_GUARD_PARSER_REMAINING = SizeT(64) << 10;

// The hand-off threshold in bytes and the stack size of a hand-off thread in bytes, read once from
// the settings (with GEODMS_settings_<name> overriding the registry), clamped, and then cached.
RTC_CALL SizeT GetStackHandoffThreshold();
RTC_CALL SizeT GetHandoffThreadStackSize();

// Measures the remaining stack at site and records the lowest; returns true, and counts a hand-off,
// when no more than GetStackHandoffThreshold() is left.
RTC_CALL bool StackHandoffDue(stack_check_site site);

// Reports per place how often it handed off and the lowest remaining stack, as ST_MajorTrace lines
// that start with "Stack hand-offs in "; GeoDmsRun calls it at the end of a run.
RTC_CALL void ReportStackHandoffStatistics();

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
