// Copyright (C) 1998-2026 Object Vision B.V. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif


#ifndef __DBG_INTERFACE_H
#define __DBG_INTERFACE_H

#include "RtcBase.h"

class CDebugContext;
class CDebugLog;

using CoalesceHeapFuncType = bool (*)(std::size_t, CharPtr);
enum class MsgCategory : UInt8;


struct MsgData;

//----------------------------------------------------------------------
// class  : ContextNotification
//----------------------------------------------------------------------

// #1227: invoked (via ProgressMsg) while the caller HOLDS sc_NotifyTargetCount, which is INNER
// to the token registry -- so the callback may not even read a token (a TokenStr, GetName, or
// GetFullName is already outer). Copy the CharPtr out and post; take nothing but the levels
// inner to NotifyTargetCount (ObjectRegister, DebugOutStream, OperationQueue).
typedef void (DMS_CONV *TContextNotification DMS_CALLEE_ENTERS(ord_level_type::IndexedString, dms_shared_v))(ClientHandle clientHandle, CharPtr description);

void ProgressMsg(CharPtr msg);

// The following typedef defines the type MsgCallbackFunc
// which is a pointer to a procedure type that takes 
//		st: an integer representing a severity,
//		msg: a PChar representing a DMS generated message
//		clientHandle: a client suppplied DWord to identify a client object that handles the message

// #1227: deliberately UNCONSTRAINED -- MsgDispatch moves the flush pipeline out of the
// DebugOutStream lock before invoking these (meta thread, or the delivery thread of
// DBG_SetMsgDeliveryOffMainThread; re-entrance blocked per sink), so a callback may take what it
// needs; a false ceiling here would be worse than none.
using MsgCallbackFunc = void (DMS_CONV *)(ClientHandle clientHandle, const MsgData* data, bool moreToCome);
// #1227: a cancellation probe called from compute loops that may hold tile and shadow locks. It
// may THROW the host's cancel (building that DmsException reads names, registry-shared) but must
// take nothing outer than the token registry.
using TASyncContinueCheck = void (DMS_CONV * DMS_CALLEE_ENTERS(ord_level_type::IndexedString, dms_shared_v))();

void MustCoalesceHeap(SizeT size);

RTC_CALL auto SetASyncContinueCheck(TASyncContinueCheck asyncContinueCheckFunc) -> TASyncContinueCheck;
RTC_CALL void ASyncContinueCheck();

extern "C" {

RTC_CALL void       DMS_CONV DMS_SetContextNotification(TContextNotification cnFunc, ClientHandle clientHandle);


RTC_CALL void       DMS_CONV DMS_RegisterMsgCallback(MsgCallbackFunc fcb, ClientHandle clientHandle);
RTC_CALL void       DMS_CONV DMS_ReleaseMsgCallback(MsgCallbackFunc fcb, ClientHandle clientHandle);

RTC_CALL CDebugLog* DMS_CONV DBG_DebugLog_Open(CharPtr fileName);
RTC_CALL void       DMS_CONV DBG_DebugLog_Close(CDebugLog*);


RTC_CALL void       DMS_CONV DBG_DebugReport();

// #1303: a message is queued where it is produced and delivered to the receivers registered above
// by the main thread, when it processes its operations; a main thread that computes for an hour
// delivers nothing for an hour. With true, a thread of its own delivers them instead, every 200 ms,
// holding no lock while the receivers run, and pushes the session logs to disk after each round
// that wrote into them (see DBG_FlushLogs); false stops it and returns the delivery to the main
// thread, with nothing lost or reordered. Call both from the main thread. While it runs, no
// receiver may be registered or released, and no CDebugLog closed: switch on after the last
// registration and off before the first release. The receivers then run on that thread, so this
// is for a process whose receivers need no particular thread: GeoDmsRun sets it, the GUI does not.
RTC_CALL void       DMS_CONV DBG_SetMsgDeliveryOffMainThread(bool offMainThread);

// Push every open session log to disk. A log line only reaches the file when the ofstream buffer
// happens to fill or when ~CDebugLog closes it, so any exit that skips destructors -- above all a
// fail-fast -- loses the tail, which is exactly the part that says why the run ended (#1191).
RTC_CALL void       DMS_CONV DBG_FlushLogs();

// Write one line to stderr and to every open session log, without a timestamp and without going
// through the message dispatch and its lock: the route of the fatal handlers, for the handler of a
// fatal structured exception in DmsException.cpp (#1241). Follow it with DBG_FlushLogs when the
// process is about to end without running destructors.
RTC_CALL void       DMS_CONV DBG_WriteFatalLine(CharPtr line);

// Write the log messages that still wait in the delivery queue by the same route as DBG_WriteFatalLine,
// for a process that is about to stop: the delivery thread empties that queue only every 200 ms, so
// without this a log misses what happened just before the stop (#1429). Skipped, with a line that says
// so, when the queue is locked, as it is when the calling thread stopped while it was reporting.
RTC_CALL void       DMS_CONV DBG_WriteQueuedMsgsAsFatalLines();

// Install the fatal-path diagnostics: a std::terminate handler (and, on MSVC, a purecall handler)
// that name the in-flight exception and the thread's context chain, flush the logs, and then end the
// process deliberately instead of letting it die at ucrtbase!abort with a bare 0xC0000409.
//
// MUST be called on every thread that can throw: MSVC keeps the terminate handler PER THREAD, so an
// install on the main thread alone leaves worker threads with the default handler (verified). The
// portable_task_group workers call this themselves; RtcStreamLock covers the main thread.
//
// On Windows it also commits the first THREAD_STACK_COMMIT_SIZE bytes of the calling thread's stack.
// Windows commits a stack page by page as the thread first reaches it, and under the commit limit of
// a job object that commit can be refused, which Windows reports as a stack overflow (0xC00000FD).
// A thread that has its allocation refused at that limit then dies in the throw of the
// MemoryAllocFailure itself: dispatching the exception and unwinding to its handler take the stack
// beyond what the thread had used before, a dozen KB down in a fresh tile worker (#1412).
RTC_CALL void       DMS_CONV DBG_InstallFatalHandlers();

// How much of its stack a thread commits when it starts, so that throwing and unwinding an exception
// needs no new commit: room for the dispatch of an exception and the unwinding to its handler below
// the depth at which a thread usually throws. It is charged to the commit of the process once per
// thread (8 MB for a pool of 32 workers), and must stay well below the stack size that a thread
// reserves (1 MB by default).
constexpr unsigned THREAD_STACK_COMMIT_SIZE = 256 * 1024;

// Report an exception that reached a boundary which must not throw: a noexcept function, a thread
// function, a destructor. Call ONLY from inside a catch handler -- it re-raises with a bare `throw;`
// to classify what it is holding. task_canceled is logged as a trace (it is the designed outcome of
// abandoning work at teardown), anything else as an error. Never throws itself. See #1191.
RTC_CALL void       DMS_CONV DBG_ReportBoundaryException(CharPtr where);

RTC_CALL void       DMS_CONV DMS_SetCoalesceHeapFunc(CoalesceHeapFuncType coalesceHeapFunc);
RTC_CALL bool       DMS_CONV DMS_CoalesceHeap(std::size_t requiredSize);

}

// not called from outside

void MsgDispatch(SeverityTypeID st, MsgCategory msgCat, CharPtr msg);

RTC_CALL void DBG_TraceStr(CharPtr msg);

RTC_CALL bool DMS_Test(CharPtr name, CharPtr condStr, bool cond);

// A region in which the calling thread must not allocate, such as the release of an OperationContext's
// holders under cs_ThreadMessing, where a refused allocation ends the process (#1418). In a Debug build
// on Windows (MG_CRTLOG), an allocation that the thread makes inside such a region is reported on stderr
// and stops the process with exit code 3, as a failed dms_assert does, so that the Debug test runs find
// every one of them; elsewhere a region costs nothing. AllocationsAllowed lifts it for a known allocation
// that the region leaves in, which a comment at that place explains.
#if defined(MG_CRTLOG)
RTC_CALL bool DBG_SetNoAllocationRegion(bool isInRegion) noexcept; // returns whether the thread was in one
#endif

template <bool InRegion>
struct NoAllocationScope
{
#if defined(MG_CRTLOG)
	NoAllocationScope() noexcept : m_WasInRegion(DBG_SetNoAllocationRegion(InRegion)) {}
	~NoAllocationScope() { DBG_SetNoAllocationRegion(m_WasInRegion); }
private:
	bool m_WasInRegion;
public:
#else
	NoAllocationScope() noexcept {}
#endif
	NoAllocationScope(const NoAllocationScope&) = delete;
	NoAllocationScope& operator=(const NoAllocationScope&) = delete;
};
using NoAllocationRegion = NoAllocationScope<true>;
using AllocationsAllowed = NoAllocationScope<false>;

#endif  // __DBG_INTERFACE_H
