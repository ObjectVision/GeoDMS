// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "RtcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#if defined(WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#endif

#include "LockLevels.h"
#include "Parallel.h"

#include "act/MainThread.h"
#include "act/TriggerOperator.h"
#include "dbg/Diagnostics.h"
#include "dbg/DmsCatch.h"
#include "utl/Environment.h"
#include "utl/scoped_exit.h"

namespace { // local defs

	THREAD_LOCAL dms_thread_id sThreadID  = 0;
	dms_thread_id sMainThreadID = 0;
	dms_thread_id sMetaThreadID = 0;
	std::atomic<dms_thread_id> sLastThreadID = 0;

} // end anonymous namespace

dms_thread_id GetThreadID()
{
	if (!sThreadID)
		sThreadID = ++sLastThreadID;
	return sThreadID;
}

#if defined(WIN32)

static HANDLE sPriorityThread = 0;

void SetPriority()  noexcept
{
	HANDLE currThread = GetCurrentThread();
	SetThreadPriority(currThread, THREAD_PRIORITY_ABOVE_NORMAL);
	if (sPriorityThread)
		SetThreadPriority(sPriorityThread, THREAD_PRIORITY_NORMAL);
	sPriorityThread = currThread;
}

bool IsElevatedThread()
{
	return GetThreadPriority(GetCurrentThread()) >= THREAD_PRIORITY_ABOVE_NORMAL;
}

#else //defined(WIN32)

void SetPriority() noexcept
{
	struct sched_param param;
	param.sched_priority = sched_get_priority_min(SCHED_RR) + 1;
	pthread_setschedparam(pthread_self(), SCHED_RR, &param);
}

bool IsElevatedThread()
{
	struct sched_param param;
	int policy;
	pthread_getschedparam(pthread_self(), &policy, &param);
	return param.sched_priority > sched_get_priority_min(policy);
}

#endif //defined(WIN32)

static UInt32 sMainThreadHnd = 0;

void SetMainThreadID()  noexcept
{
	assert(sMainThreadID == sThreadID); // must be set from this thread or not set/called at all.
	sMainThreadID = GetThreadID();
	sMetaThreadID = GetThreadID();
	assert(sMainThreadID == 1);
#if defined(WIN32)
	sMainThreadHnd = GetCurrentThreadId();
#else
	sMainThreadHnd = static_cast<UInt32>(getpid());
#endif
	assert(sMainThreadHnd);

	SetPriority();
}

void SetMetaThreadID() noexcept
{
	sMetaThreadID = GetThreadID();
	SetPriority();
}

void RunMetaWorkOnNewThread(const std::function<void()>& work)
{
	assert(IsMetaThread());
	auto takeMetaThreadBack = make_scoped_exit([]() { SetMetaThreadID(); });
	RunOnNewThreadWithStack(GetHandoffThreadStackSize(), [&work]()
		{
			SetMetaThreadID();
			assert(IsMetaThread());
			work();
		}
	);
}

bool IsMainThread() noexcept
{
	assert(sMainThreadID); // must be set prior.
	return GetThreadID() == sMainThreadID;
}

bool IsMetaThread() noexcept
{
	assert(sMetaThreadID); // must be set prior.
	return GetThreadID() == sMetaThreadID;
}

bool NoOtherThreadsStarted()
{
	return IsMainThread() && (sThreadID == 1);
}

std::atomic<bool> s_MainThreadOperProcessRequestPending = false;

#if !defined(WIN32)
static std::function<void()> s_requestMainThreadCallback;

void SetRequestMainThreadOperProcessingCallback(std::function<void()> callback)
{
	s_requestMainThreadCallback = std::move(callback);
}
#endif

static thread_local UInt32 s_MainThreadOperProcessingRequestLockCounter = 0;
static thread_local bool   s_MainThreadOperProcessingRequested = false;

RequestMainThreadOperProcessingBlocker::RequestMainThreadOperProcessingBlocker()
{
	if (!s_MainThreadOperProcessingRequestLockCounter++)
	{
		assert(!s_MainThreadOperProcessingRequested);
	}
}
RequestMainThreadOperProcessingBlocker::RequestMainThreadOperProcessingBlocker(const RequestMainThreadOperProcessingBlocker&)
{
	assert(s_MainThreadOperProcessingRequestLockCounter);
	s_MainThreadOperProcessingRequestLockCounter++;
}

RequestMainThreadOperProcessingBlocker::~RequestMainThreadOperProcessingBlocker()
{
	assert(s_MainThreadOperProcessingRequestLockCounter);
	if (--s_MainThreadOperProcessingRequestLockCounter)
		return;

	if (s_MainThreadOperProcessingRequested)
	{
		RequestMainThreadOperProcessing();
		s_MainThreadOperProcessingRequested = false;
	}
}

RTC_CALL void RequestMainThreadOperProcessing()
{
	if (s_MainThreadOperProcessingRequestLockCounter)
	{
		s_MainThreadOperProcessingRequested = true;
		return; // come back later when the last RequestMainThreadOperProcessingBlocker is being  destructed.
	}

	if (s_MainThreadOperProcessRequestPending.exchange(true)) // a request was alredy posted?
	{
		static std::time_t lastPostTime = 0;
		auto currTime = std::time(nullptr);
		if (lastPostTime + 5 > currTime)
			return;
		lastPostTime = currTime; // only post again every 5 second
	}
	#if defined(WIN32)
		if (sMainThreadHnd)  // not yet initialized.
			PostThreadMessage(sMainThreadHnd, UM_PROCESS_MAINTHREAD_OPERS, 0, 0); // only effective when MainThread has MessageQueue, ie in GeoDmsGui, and not in GeoDmsRun or python process
	#else
		if (s_requestMainThreadCallback)
			s_requestMainThreadCallback();
	#endif
}

RTC_CALL void ConfirmMainThreadOperProcessing()
{
	assert(IsMainThread());
	assert(!SuspendTrigger::DidSuspend());

	s_MainThreadOperProcessRequestPending = false;

	assert(!SuspendTrigger::DidSuspend());

}

bool IsMainThreadOperProcessingRequestPending()
{
	return s_MainThreadOperProcessRequestPending;
}

//----------------------------------------------------------------------
// section : responsive waiting for task-state notifications (#1156)
//----------------------------------------------------------------------

#if defined(WIN32)
// Auto-reset event paired with the task-completion condition variables
// (cv_TaskCompleted, m_TileTasksDone, cv_lockrelease). The main thread is the
// only MsgWaitForMultipleObjectsEx waiter, so a single auto-reset event
// suffices; a SetEvent while it is not waiting stays latched and merely makes
// the next wait return once, after which the caller's predicate loop re-waits.
static HANDLE s_MainThreadWakeUpEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif

void WakeUpMainThreadWaiter() noexcept
{
#if defined(WIN32)
	if (s_MainThreadWakeUpEvent)
		SetEvent(s_MainThreadWakeUpEvent);
#endif
}

void WaitForTaskNotification(std::condition_variable& cv, std::unique_lock<std::mutex>& lock)
{
#if defined(WIN32)
	if (IsMainThread() && IsMultiThreaded0() && s_MainThreadWakeUpEvent)
	{
		// A std::condition_variable wait is invisible to user32: 5s of it and the
		// hang detector ghosts our windows, rerouting all further input to the
		// ghost HWND and thereby starving HasWaitingMessages() (#1156). Blocking
		// in MsgWaitForMultipleObjectsEx instead puts the thread in the official
		// waiting-for-input state (documented as exempt from the not-responding
		// verdict) and additionally wakes on any newly arriving message WITHOUT
		// delivering it, so no window procedure can run here; the caller's loop
		// then reaches its MustSuspend() check, and delivery happens in the event
		// loop after unwinding. Deliberately no MWMO_INPUTAVAILABLE: messages
		// already observed by a GetQueueStatus poll would otherwise end every
		// wait immediately, turning non-suspendible waits (e.g. under a
		// SilentBlocker in tile_task_group::Join) into a busy spin.
		lock.unlock();
		MsgWaitForMultipleObjectsEx(1, &s_MainThreadWakeUpEvent, 500, QS_ALLINPUT, 0);
		lock.lock();
		return;
	}
#endif
	cv.wait_for(lock, std::chrono::milliseconds(500));
}

//----------------------------------------------------------------------
// section : Operation Queues
//----------------------------------------------------------------------

std::mutex s_MainQueueSection;

bool operation_queue::Post(operation_type&& func)
{
	auto lock = std::scoped_lock(s_MainQueueSection);
	bool result = m_Operations.empty();
	m_Operations.emplace_back(std::move(func));
	return result;
}

void operation_queue::Send(operation_type&& func)
{
	if (IsMetaThread())
		func();
	else
		PostMainThreadOper(std::move(func));
}

void operation_queue::Process()
{
	assert(IsMetaThread());
	assert(!SuspendTrigger::DidSuspend());

	decltype(m_Operations) operQueue;
	{
		auto lock = std::scoped_lock(s_MainQueueSection);
		operQueue = std::move(m_Operations);
		assert(m_Operations.empty());
	}

	SuspendTrigger::SilentBlocker blockSuspensions("operation_queue::Process");

#if defined(MG_DEBUG_LOCKLEVEL)
	// The ceiling of the opers is deliberately unconstrained (see PostMainThreadOper in
	// MainThread.h); that is only sound while every pump site holds no GLOBAL leveled section.
	// Enforce it here, once, rather than annotating every posted lambda with a ceiling that would
	// be false (#1227). A per-item lock held here is by design -- the meta thread pumps from
	// inside PrepareDataUsage -- and is outer to everything an oper takes, except another per-item
	// lock at an equal or higher item level, which the checker refuses by itself (#1233).
	dms_assert(CurrentThreadHoldsNoGlobalLevelLock());
#endif

	for (auto& oper : operQueue)
	{
		try {
			assert(!SuspendTrigger::DidSuspend());
			oper();
		}
		catch (...)
		{
			catchAndReportException();
		}
	}
}

bool operation_queue::Empty() const
{ 
	assert(!s_MainQueueSection.try_lock());
	return m_Operations.empty(); 
}

bool operation_queue::SynchonizedEmpty() const
{
	auto lock = std::scoped_lock(s_MainQueueSection);
	return Empty();
}

bool suspendible_task_queue::Post(phase_number fn, suspendible_task_type&& task)
{
	auto lock = std::scoped_lock(s_MainQueueSection);
	bool result = m_OperationMap.empty();
	m_OperationMap[fn].emplace_back(std::move(task));
	return result;
}

void suspendible_task_queue::Process()
{
	assert(IsMetaThread());
	while (!SuspendTrigger::MustSuspend())
	{
		suspendible_task_type currTask; // Current task being processed
		phase_number fn;
		{
			auto lockForPoppingTask = std::scoped_lock(s_MainQueueSection);
			if (Empty())
				return;

			auto taskMapFrontIter = m_OperationMap.begin();
			fn = taskMapFrontIter->first;
			assert(!taskMapFrontIter->second.empty());
			currTask = std::move(taskMapFrontIter->second.front());
			taskMapFrontIter->second.pop_front();
			if (taskMapFrontIter->second.empty())
				m_OperationMap.erase(taskMapFrontIter);
		}

		assert(!SuspendTrigger::DidSuspend());
		try {
			bool suspended = !currTask(false);
			assert(suspended == SuspendTrigger::DidSuspend());
			if (suspended)
			{
				// If the task was not completed, move it back to the frony of the queue for its fence number
				auto lockForReinsertingTask = std::scoped_lock(s_MainQueueSection);

				m_OperationMap[fn].emplace_front(std::move(currTask));
				return;
			}
		}
		catch (...)
		{
			catchAndReportException();
			currTask(true); // let this task bell 
		}
		assert(!SuspendTrigger::DidSuspend());
	}
}

void suspendible_task_queue::CancelTasks()
{
	assert(IsMetaThread());
	assert(!SuspendTrigger::DidSuspend());

	decltype(m_OperationMap) localTaskArrayMap;
	{
		auto lock = std::scoped_lock(s_MainQueueSection);
		localTaskArrayMap = std::move(m_OperationMap);
		assert(m_OperationMap.empty());
	}

	for (auto& taskArray : localTaskArrayMap)
		for (auto& task : taskArray.second)
		{
			try {
				assert(!SuspendTrigger::DidSuspend());
				task(true);
			}
			catch (...)
			{}
		}
}

bool suspendible_task_queue::Empty() const 
{ 
	assert(!s_MainQueueSection.try_lock());
	return m_OperationMap.empty();
}

operation_queue s_OperQueue;
suspendible_task_queue s_TaskQueue;


// Set by DMS_Rtc_Terminate(), i.e. by the executable when the run is over and nothing will drain
// these queues again. A post after that point cannot be delivered, and once this library's own
// static destructors have run it is worse than undeliverable: s_OperQueue is a namespace-scope
// static, so Post() would then emplace_back() into a destroyed std::vector and its growth path
// would free the already-freed buffer a second time -- the heap corruption behind the intermittent
// "corrupted size vs. prev_size in fastbins" abort at GeoDmsGuiQt teardown. Dropping the post is
// what its delivery would have been worth anyway.
// Atomic because the posting side runs on worker threads: by the time DMS_Rtc_Terminate() sets
// this the tg_maintainer scope has ended and the pool is joined, but a plain bool written on one
// thread and read on another is a data race whether or not any thread is left to lose it.
static std::atomic<bool> s_MainThreadQueuesClosed = false;

void CloseMainThreadQueues()
{
	s_MainThreadQueuesClosed.store(true, std::memory_order_relaxed);
}

void PostMainThreadOper(operation_type&& func)
{
	if (s_MainThreadQueuesClosed.load(std::memory_order_relaxed))
		return;
	if (s_OperQueue.Post(std::move(func)))
		RequestMainThreadOperProcessing();
}

void SendMainThreadOper(operation_type&& func)
{
	s_OperQueue.Send(std::move(func));
}

void PostMainThreadTask(phase_number fn, suspendible_task_type&& func)
{
	if (s_MainThreadQueuesClosed.load(std::memory_order_relaxed))
		return;
	if (s_TaskQueue.Post(fn, std::move(func)))
		RequestMainThreadOperProcessing();
}

static UInt32 s_ProcessMainThreadOperLevel = 0;

bool IsProcessingMainThreadOpers()
{
	assert(IsMetaThread());
	return s_ProcessMainThreadOperLevel != 0;
}

MainThreadBlocker::MainThreadBlocker()
{
	++s_ProcessMainThreadOperLevel;
}

MainThreadBlocker::~MainThreadBlocker()
{
	--s_ProcessMainThreadOperLevel;
}

void ProcessMainThreadOpers()
{
	assert(IsMetaThread());
	assert(!SuspendTrigger::DidSuspend());

	if (!s_ProcessMainThreadOperLevel)
	{

		StaticStIncrementalLock<s_ProcessMainThreadOperLevel> avoidReenty;

		assert(!SuspendTrigger::DidSuspend());
		s_OperQueue.Process();
	}
	assert(!SuspendTrigger::DidSuspend());
}

void ProcessSuspendibleTasks()
{
	assert(!SuspendTrigger::DidSuspend());
	s_TaskQueue.Process();
}

void ProcessMainThreadOpersAndTasks()
{
	ProcessMainThreadOpers();
	ProcessSuspendibleTasks();
}

void CancelMainThreadTasks()
{
	assert(IsMetaThread());

	s_TaskQueue.CancelTasks();
}

bool HasMainThreadTasks()
{
	auto lock = std::scoped_lock(s_MainQueueSection);

	if (!s_TaskQueue.Empty())
		return true;
	if (s_ProcessMainThreadOperLevel)
		return false;
	if (!s_OperQueue.Empty())
		return true;
	return false;
}

UInt32 GetNrVCPUs()
{
	auto nrVCPUs = std::thread::hardware_concurrency();
	if (nrVCPUs < 1)
		return 1;
	return nrVCPUs;
}

RTC_CALL UInt32 MaxConcurrentTreads()
{
	if (!IsMultiThreaded1())
		return 1;
	return GetNrVCPUs();
}

// make it constant to avoid rounding off errors to depend on architecture or settings.
RTC_CALL UInt32 MaxAllowedConcurrentTreads()
{
	return 32;
}

