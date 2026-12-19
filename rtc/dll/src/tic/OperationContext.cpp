// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////
//
// Overview
// --------
// This file implements the core scheduling and execution machinery for
// OperationContext and tile_task_group processing. It orchestrates:
//  - A cooperative task-stealing scheduler for both OperationContext tasks and
//    fine-grained tile tasks (tile_task_group).
//  - Phase-based activation: operations are grouped by 'phase_number' and only
//    operations in the current active phase are allowed to run.
//  - Supplier/waiter dependency management: operations wait for their suppliers
//    to complete (or fail) before activation.
//  - Low-RAM heuristics: limits parallel activations when RAM is low.
//  - Integration with a global task_group for background execution,
//    while allowing inline execution on join.
//  - Robust, lock-disciplined state transitions with extensive debug checks.
//
// Threading model
// ---------------
// - cs_ThreadMessing protects all shared scheduling state: queues, phase maps,
//   counters, and OperationContext life-cycle changes.
// - s_TileTaskGroupsMutex protects the global list of tile_task_group instances.
// - task_group from PPL executes background functors.
//
// OperationContext life-cycle
// ---------------------------
// States (task_status):
//   none -> waiting_for_suppliers (if suppliers exist) -> scheduled -> activated -> running -> [done|exception|cancelled]
// - Schedule* methods enqueue contexts and manage supplier connections.
// - collectOperationContexts scans scheduled queues (by phase), activates contexts,
//   and transfers them to the "radio actives" queue for potential inline/parallel run.
// - TryRunningTaskInline tries to acquire a unique run license and inlines execution.
// - Join waits for completion; on non-main threads it steals work; on main thread it
//   pumps UI-related work and respects suspend triggers.
// - OnEnd/separateResources finalize state, detach waiters/suppliers, and free resources.
//	
// tile_task_group (implementation moved to ParallelTiles.cpp, 2026-08)
// ---------------
// Manages a pool of tile tasks with ticketing (commissioned slots) and cooperatively
// executes them via the same task_group. It supports:
// - Work stealing by threads via TakeOneTileTask.
// - Exception propagation and early decommissioning.
// - Controlled thread commissioning based on available vCPUs.
//
// Important invariants and practices
// ----------------------------------
// - All modifications to scheduling state happen under cs_ThreadMessing.
// - All modifications to tile_task_group registry happen under s_TileTaskGroupsMutex.
// - Notifications (cv_TaskCompleted) are signaled while holding cs_ThreadMessing to
//   avoid missed wakeups.
// - No lock order inversions: keep lock ordering consistent and avoid acquiring
//   cs_ThreadMessing from tile_task_group paths and vice versa where possible.
// - Exceptions from tasks are caught and transformed into state transitions.
//
// Debug support
// -------------
// - MG_TRACE_OPERATIONCONTEXTS provides extensive consistency checks and tracing.
// - sd_RunningOC/s_NrActivatedOrRunningOperations are kept in sync via asserts.
//
//

#include "TicPCH.h"
#include "act/UpdateMark.h" // UpdateMarker

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "OperationContext.h"
#include "utl/Registry.h" // resource_scheduling, RTC_GetRegDWord
#include "utl/MgFormat.h"

#include <deque>

#include "Parallel.h"
#include "DbgInterface.h" // DBG_ReportBoundaryException
#include "dbg/Diagnostics.h"
#include "dbg/Timer.h"
#include "dbg/DmsCatch.h"
#include "dbg/SeverityType.h"
#include "ser/AsString.h"
#include "utl/MemGuard.h"
#include "utl/StrFormat.h"
#include "utl/scoped_exit.h"
#include "utl/IncrementalLock.h"
#include "xct/DmsException.h"

#include "LockLevels.h"
#include "LispTreeType.h"

#include "DataLocks.h"
#include "SessionData.h"
#include "Operator.h"
#include "MoreDataControllers.h"
#include "PerfMeasurement.h"
#include "stg/AbstrStorageManager.h" // #933: NonmappableStorageManager + m_CriticalSection
void NotifyCurrentTargetCount();

// implemented in ParallelTiles.cpp (tile_task_group split, 2026-08)
void StealTasks();
extern bool s_OcTaskGroupIsCanceling;


#if defined(MG_DEBUG)
const bool MG_DEBUG_FUNCCONTEXT = false;
#endif

#if defined(MG_DEBUG)
const bool MG_DEBUGCONNECTIONS = false;
#else
const bool MG_DEBUGCONNECTIONS = false;
#endif //defined(MG_DEBUG)



// *****************************************************************************
// Section:     OperatorContextHandle
// *****************************************************************************
//
// Lightweight ContextHandle for debugging/describing the running operator and
// its arguments during scheduling/execution.
//
// *****************************************************************************

struct OperatorContextHandle : ContextHandle
{
	OperatorContextHandle(bool mustCalc, const FuncDC* funcDC)
		: m_MustCalc(mustCalc), m_FuncDC(funcDC)
	{}

protected:
void GenerateDescription() override;

private:
	bool              m_MustCalc;
	const FuncDC*     m_FuncDC;
};

/********** Implementation **********/

void OperatorContextHandle::GenerateDescription()
{
	UInt32 c = 0;
	auto operID= m_FuncDC->m_OperatorGroup->GetNameID();

	SharedStr msg = mySSPrintF("while operator {} is {}\n",
		operID,
		(m_MustCalc
			? "calculating data"
			: "creating a result item"));

	for (auto argi = m_FuncDC->GetArgList(); argi; argi = argi->m_Next.get())
	{
		auto arg = argi->m_DC->GetCurr(); // owning snapshot: the result arm can be weak
		msg += mySSPrintF(
			"arg{}: {} of type {}\n",
			++c,
			arg ? arg->GetName() : SharedStr("<nullptr>"),
			arg ? arg->GetClsName().c_str() : "<nullptr>"
		);
	}

	SetText(msg);
}


// *****************************************************************************
// Section:     OperatorContextQueue
// *****************************************************************************
//
// Central scheduling structures and synchronization for OperationContext.
// - s_ScheduledContextsMap: per-phase queues of weak_ptrs ready to be activated.
// - s_RadioActives: "radio-active" queue of contexts that have been activated and
//   are candidates for inline execution or stealing.
// - s_NrActivatedOrRunningOperations: per-phase counters (activated+running).
// - s_CurrActivePhaseNumber: currently focus phase; only this phase is activated.
//
// *****************************************************************************

leveled_std_section cs_ThreadMessing(item_level_type(0), ord_level_type::ThreadMessing, "LockedThreadMessing");
std::condition_variable cv_TaskCompleted;

phase_number s_CurrBlockedPhaseNumber = 0;
const TreeItem* s_CurrBlockedPhaseItem = nullptr;
const TreeItem* s_CurrPhaseContainer = nullptr;

using context_array = std::vector<OperationContextWPtr>;
using contexts_within_one_phase = std::deque<OperationContextWPtr>;
using RunningOperationsCounter = UInt32;

// protected by exclusive lock on cs_ThreadMessing
static std::map<phase_number, contexts_within_one_phase> s_ScheduledContextsMap;
static contexts_within_one_phase s_RadioActives; // contexts that were collected for running, some of them may be already running, made for work stealing and prioritizing in case the GUI thread calls Join on a specific context.
static std::map<phase_number, RunningOperationsCounter> s_NrActivatedOrRunningOperations; 
static phase_number s_CurrActivePhaseNumber = 0;
static UInt32 s_CurrFinishedCount = 0;

// A first-in first-out chain of contexts through their m_NextFollowUp, protected by cs_ThreadMessing. Adding and
// taking only move shared_ptrs into empty ones, so neither allocates nor destroys a context: separateResources
// adds to it under the lock inside the noexcept onEnd (#1418). The chains are globals, which no unwinding
// destroys; tg_maintainer empties them.
struct follow_up_chain
{
	OperationContextSPtr m_Head;
	OperationContext*    m_Tail = nullptr;

	bool empty() const noexcept { return !m_Head; }
	OperationContext* front() const noexcept { return m_Head.get(); }

	void push_back(OperationContextSPtr oc) noexcept
	{
		assert(oc && !oc->m_NextFollowUp);
		auto raw = oc.get();
		if (m_Tail)
			m_Tail->m_NextFollowUp = std::move(oc);
		else
			m_Head = std::move(oc);
		m_Tail = raw;
	}
	OperationContextSPtr pop_front() noexcept
	{
		auto oc = std::move(m_Head);
		if (oc)
		{
			m_Head = std::move(oc->m_NextFollowUp);
			if (!m_Head)
				m_Tail = nullptr;
		}
		return oc;
	}
};

static follow_up_chain s_WaitersToSchedule; // waiters whose last supplier is done; collectOperationContexts queues them
static follow_up_chain s_ReleasedContexts;  // what ProcessReleasedContexts handles after the lock
static void ProcessReleasedContexts() noexcept;

static std::atomic<UInt32> s_NrWaitingJoins = 0;
UInt32 GetCurrFinishedCount()
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_critical_section::scoped_lock lockToAvoidHasMainThreadTasksToBeMissed(cs_ThreadMessing);
	return s_CurrFinishedCount;
}
// *****************************************************************************
// Section:     extra debug stuff
// *****************************************************************************
//
// Debug-only bookkeeping to assert consistency of running counts and
// to report leaked OperationContext instances.
//
// *****************************************************************************

#if defined(MG_DEBUG)

static UInt32 sd_runOperationContextsRecursionCount = 0;
static std::set<const OperationContext*> sd_ManagedContexts;

#endif

#if defined(MG_DEBUG)
#define MG_TRACE_OPERATIONCONTEXTS
#endif

// Live OperationContext count. Not tracing: Join()'s supplier-chain walk uses it as the recursion
// bound that turns a supplier cycle into an "Invalid Recursion" error instead of an endless walk.
static std::atomic<UInt32> s_OcCount = 0;

#if defined(MG_TRACE_OPERATIONCONTEXTS)

leveled_critical_section cs_OcAdm(item_level_type(0), ord_level_type::OperationContext, "OperationContextSet");

static std::set<OperationContext*> sd_OC;
static std::map<OperationContext*, phase_number> sd_RunningOC;

SizeT getNumberOfActivatedOrRunningOperations()
{
	SizeT numberOfRunningOCs = 0;
	for (const auto& levelNumberPair : s_NrActivatedOrRunningOperations)
		numberOfRunningOCs += levelNumberPair.second;
	MG_CHECK(numberOfRunningOCs == sd_RunningOC.size());

	return numberOfRunningOCs;
}

SizeT GetNumberOfActivatedOrRunningOperations()
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_critical_section::scoped_lock lockToAvoidHasMainThreadTasksToBeMissed(cs_ThreadMessing);

	return getNumberOfActivatedOrRunningOperations();
}

// Verify that administrative counters agree.
void CheckNumberOfRunningOCConsistency()
{
	MG_CHECK(!cs_ThreadMessing.try_lock());
	AllocationsAllowed recounting; // a Debug diagnostic, also called from releaseRunCount in separateResources
		
	SizeT numberOfRunningOCs = getNumberOfActivatedOrRunningOperations();

	std::map<phase_number, RunningOperationsCounter> recount;
	for (const auto& runningPair : sd_RunningOC)
	{
		MG_CHECK(runningPair.first->m_PhaseNumber == runningPair.second);
		++recount[runningPair.second];
	}
	for (const auto& recountPair : recount)
	{
		MG_CHECK(s_NrActivatedOrRunningOperations[recountPair.first] == recountPair.second);
	}
}

// Debug reporting helper.
void reportOC(CharPtr source, OperationContext* ocPtr)
{
	auto item = ocPtr->GetResult();
	reportF_without_cancellation_check(MsgCategory::other, SeverityTypeID::ST_MajorTrace, "OperationContext {} {}: {}"
		, source
		, int(ocPtr->GetStatus())
		, item ? item->GetFullName().c_str() : ""
	);
}
auto reportRemaingOcOnExit = make_scoped_exit([]()
	{
		for (auto ocPtr : sd_OC)
			reportOC("Leaked", ocPtr);
	});

#endif

// Notify waiting threads that a task completed or state changed.
void wakeUpJoiners()
{
	assert(!cs_ThreadMessing.try_lock());
	cv_TaskCompleted.notify_all();
	WakeUpMainThreadWaiter();
}

void WakeUpJoiners()
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_critical_section::scoped_lock lockToAvoidHasMainThreadTasksToBeMissed(cs_ThreadMessing);

	wakeUpJoiners();
}

// *****************************************************************************
// *****************************************************************************
// Section: tg_maintainer
// 
// Purpose:
//  - Initialize the portable_task_group with vCPU based concurrency.
//  - Maintain the global task group used by OperationContext and tile tasks.
// 
// *****************************************************************************

TIC_CALL tg_maintainer::tg_maintainer()
{
	InitPortableTaskGroup(GetNrVCPUs());
}

TIC_CALL tg_maintainer::~tg_maintainer()
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	s_OcTaskGroupIsCanceling = true;
	{
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);

		dbg_assert(sd_runOperationContextsRecursionCount == 0);

		s_ScheduledContextsMap.clear();
		s_RadioActives.clear();

		assert(s_ScheduledContextsMap.empty());
		assert(s_RadioActives.empty());

		// the waiters that were still to be queued are only let go of, after the lock
		while (auto waiter = s_WaitersToSchedule.pop_front())
		{
			waiter->m_FollowUp = OperationContext::follow_up::release;
			s_ReleasedContexts.push_back(std::move(waiter));
		}
	}
	ProcessReleasedContexts();

	GetPortableTaskGroup().cancel();
	GetPortableTaskGroup().wait();

#if defined(MG_TRACE_OPERATIONCONTEXTS)
	assert(sd_RunningOC.empty() || g_IsTerminating);
#endif

	DestroyPortableTaskGroup();
}

// *****************************************************************************
// Section: PhaseNumbers
// *****************************************************************************
//
// Provide increasing unique phase identifiers for scheduling phases.
//
// *****************************************************************************

auto GetNextPhaseNumber() -> phase_number
{
	static std::atomic<phase_number> s_SchedulingFenceNumber = 1;
	return ++s_SchedulingFenceNumber;
}

// *****************************************************************************
// Section: helper functions
// *****************************************************************************
//
// Utilities for weak_ptr comparison, queue lookup, supplier checks etc.
//
// *****************************************************************************

// Find the position of 'self' in its phase queue. Requires cs_ThreadMessing.
SizeT getScheduledContextsPos(OperationContextSPtr self)
{
	assert(!cs_ThreadMessing.try_lock());
	auto& queue = s_ScheduledContextsMap[self->m_PhaseNumber];
	auto pos = queue.begin(), end = queue.end();
	for (; pos != end; ++pos)
		if (pos->lock() == self)
			return pos - queue.begin();
	return UNDEFINED_VALUE(SizeT);
}

bool hasSuppliers(OperationContextSPtr waiter)
{
	return waiter && waiter->m_Suppliers.size();
}

bool equal(OperationContextWPtr a, OperationContextWPtr b)
{
	if (a.owner_before(b) || b.owner_before(a))
		return false;

#if defined(MG_DEBUG)
	auto sa = a.lock();
	auto sb = b.lock();
	assert(!sa && !sb || sa.get() == sb.get());
#endif
	return true;
}

template <typename Set, typename Elem>
bool contains(const Set& set, const Elem& elem)
{
	return set.find(elem) != set.end();
}

bool isSupplier(OperationContext* waiter, OperationContextSPtr supplier)
{
	return waiter && contains(waiter->m_Suppliers, supplier);
}

#if defined(MG_DEBUG)

// Debug printing helpers for OperationContext pointers.
std::string AsText(OperationContext* ptr)
{
	assert(ptr);

	auto funcDC = ptr->GetFuncDC();
	return mgFormat2string("status={:x} {}", (int)ptr->getStatus(), funcDC ? funcDC->md_sKeyExpr.c_str(): "(leeg)");
}

template <typename T>
std::string AsText(std::shared_ptr<T> xPtr)
{
	auto uc = xPtr.use_count();
	return mgFormat2string("share_ptr {} {:x} {}", xPtr.get(), uc, AsText(xPtr.get()));
}

template <typename T>
std::string AsText(std::weak_ptr<T> xPtr)
{
	auto xShr = xPtr.lock();
	if (xShr)
		return AsText(xShr);
	auto uc = xPtr.use_count();
	return mgFormat2string("expired weakPtr with uc={}", uc);
}

#endif

// Connect 'waiter' to a 'supplier' OperationContext to receive completion/fail events.
void connect(OperationContext* waiter, OperationContextSPtr supplier)
{
	DBG_START("OperationContextPtr", "connect", MG_DEBUGCONNECTIONS);
	DBG_TRACE(("waiter   = {}", AsText(waiter)));
	DBG_TRACE(("supplier = {}", AsText(supplier)));

	assert(!cs_ThreadMessing.try_lock());
	if (isSupplier(waiter, supplier))
		return;

	// room in both release bins for what separateResources puts there for this relation (#1418)
	waiter->reserveReleaseRoomForSupplier();
	supplier->reserveReleaseRoomForWaiter();

	waiter->m_Suppliers.insert(supplier);
	supplier->m_Waiters.insert(waiter->weak_from_this());
}

// Enqueue a runnable context into its phase queue and record scheduling state.
void scheduleRunnableTask(OperationContext* self)
{
	assert(!cs_ThreadMessing.try_lock());
	assert(self->m_Status < task_status::scheduled || self->m_Status == task_status::activated);

	// next StartOperationContexts() must not start scheduling tasks with phase numbers higher than this task.
	auto fn = self->m_PhaseNumber;
	MakeMin<phase_number>(s_CurrActivePhaseNumber, fn);
	assert(s_CurrBlockedPhaseNumber == 0 || s_CurrBlockedPhaseNumber >= s_CurrActivePhaseNumber);

	s_ScheduledContextsMap[fn].emplace_back(self->weak_from_this());
	self->releaseRunCount(task_status::scheduled);
	assert(self->m_Status == task_status::scheduled);
	assert(!self->m_FuncDC || self->GetOperator()->CanRunParallel());
	assert(IsDefined(getScheduledContextsPos(self->shared_from_this()))); // always true for scheduled tasks outzide cs_ThreadMessing
}

// *****************************************************************************
// Section: disconnect suppliers
// *****************************************************************************
//
// Helper transitions for finalization: detach from suppliers and notify waiters.
// Ensures consistent state transitions and triggers follow-up scheduling.
//
// *****************************************************************************

// Note that a waiter whose last supplier is done must be queued: collectOperationContexts does that in its
// next pass, where a refused allocation is an ordinary failure, instead of here under the noexcept onEnd (#1418).
static void noteWaiterToSchedule(OperationContext* waiter) noexcept
{
	assert(!cs_ThreadMessing.try_lock());
	if (waiter->m_FollowUp != OperationContext::follow_up::none)
	{
		// a failed supplier ends it, which outranks queueing it; a context released after the lock was queued already
		assert(waiter->m_FollowUp == OperationContext::follow_up::end_after_supplier_failed);
		return;
	}
	waiter->m_FollowUp = OperationContext::follow_up::schedule;
	s_WaitersToSchedule.push_back(waiter->shared_from_this());
}

// Note that a waiter must end because its supplier failed, with the failure of supplResult, or was cancelled
// when supplResult is null. ProcessReleasedContexts ends it after the lock; the first failure noted wins.
static void noteWaiterToEnd(OperationContext* waiter, SharedTreeItem supplResult) noexcept
{
	assert(!cs_ThreadMessing.try_lock());
	switch (waiter->m_FollowUp)
	{
	case OperationContext::follow_up::none:
		break;
	case OperationContext::follow_up::end_after_supplier_failed:
		return;
	case OperationContext::follow_up::schedule:
		assert(false); // a waiter to schedule has no supplier left to fail
		return;
	case OperationContext::follow_up::release: // already in the chain of released contexts
		waiter->m_FollowUp = OperationContext::follow_up::end_after_supplier_failed;
		waiter->m_FailedSupplierResult = std::move(supplResult);
		return;
	}
	waiter->m_FollowUp = OperationContext::follow_up::end_after_supplier_failed;
	waiter->m_FailedSupplierResult = std::move(supplResult);
	s_ReleasedContexts.push_back(waiter->shared_from_this());
}

// Keep a context alive until after the lock, where ProcessReleasedContexts lets go of it and empties its release
// bin if it reached a final state; a context that is in a chain already is kept alive by that chain.
static void noteReleasedContext(const OperationContextSPtr& oc) noexcept
{
	assert(!cs_ThreadMessing.try_lock());
	if (oc->m_FollowUp != OperationContext::follow_up::none)
		return;
	oc->m_FollowUp = OperationContext::follow_up::release;
	s_ReleasedContexts.push_back(oc);
}

// Disconnect specific supplier and handle state transitions based on supplier status.
void OperationContext::disconnect_supplier(OperationContext* supplier, garbage_can& garbage)
{
	DBG_START("OperationContextPtr", "disconnect_supplier", MG_DEBUGCONNECTIONS);

	assert(!cs_ThreadMessing.try_lock());

	OperationContextWPtr wptr_supplier = supplier->weak_from_this();
	auto status = getStatus();
	assert(status != task_status::running);
	assert(status != task_status::activated);
	assert(status != task_status::scheduled);
	if (status > task_status::running)
	{
		assert(status != task_status::done); 
		assert(m_Suppliers.empty());
	}
	assert(!supplier->m_FuncDC || !supplier->m_FuncDC->m_OperContext);

	if (OperationContextSPtr sptr_supplier = wptr_supplier.lock())
	{
		m_Suppliers.erase(sptr_supplier);
		garbage |= std::move(sptr_supplier);
	}

#if defined(MG_DEBUG)
	for (const auto& s : m_Suppliers)
	{
		assert(s.get() != supplier);
	}
#endif

	auto supplierStatus = supplier->getStatus();
	switch (supplierStatus)
	{
	case task_status::done:
		assert(supplier->m_Result);
		assert(IsDataReady(supplier->m_Result->GetCurrUltimateItem().get()) || m_Status >= task_status::running);
		if (!m_Suppliers.empty())
			break;

		if (m_Status == task_status::waiting_for_suppliers)
			noteWaiterToSchedule(this);
		break;

	case task_status::exception:
	{
		SharedTreeItem supplResult = supplier->GetResult();
		if (supplResult)
			noteWaiterToEnd(this, std::move(supplResult));
		break;
	}
	case task_status::cancelled:
		noteWaiterToEnd(this, {});
		break;

	default:
		assert(supplierStatus != task_status::running);
		assert(supplierStatus != task_status::suspended);
		assert(supplierStatus != task_status::scheduled);
		assert(supplierStatus != task_status::waiting_for_suppliers);
		assert(supplierStatus != task_status::none);
	}
}

// Disconnect all waiters and suppliers; to be called under cs_ThreadMessing.
void OperationContext::disconnect_waiters(garbage_can& garbage)
{
	DBG_START("OperationContextPtr", "disconnect_waiters", MG_DEBUGCONNECTIONS);
	DBG_TRACE(("this = {}", AsText(this)))

	assert(cs_ThreadMessing.IsHeldByAnyThread());

#if defined(MG_DEBUG)
	assert( sd_ManagedContexts.find(this) != sd_ManagedContexts.end() || !m_FuncDC);
	sd_ManagedContexts.erase(this);
#endif

	assert(!cs_ThreadMessing.try_lock());

	// by node, because moving a std::set allocates in MSVC; the room was made in connect (#1418)
	while (!m_Suppliers.empty())
		garbage |= m_Suppliers.extract(m_Suppliers.begin());

	// in place, for the same reason; disconnect_supplier changes the waiter, not this set
	for (const auto& waiterWPtr: m_Waiters)
		if (auto waiterSPtr = waiterWPtr.lock())
		{
			waiterSPtr->disconnect_supplier(this, garbage);
			garbage |= std::move(waiterSPtr);
		}
	m_Waiters.clear();
}

// Room in m_ReleaseBin for the holders that every context has, made when it is constructed (#1418).
void OperationContext::reserveReleaseRoomForHolders()
{
	m_ReleaseBin.reserve<decltype(m_TaskFunc)>(1);
	m_ReleaseBin.reserve<decltype(m_ResKeeper)>(1);
	m_ReleaseBin.reserve<decltype(m_ResultInterest)>(1);
	m_ReleaseBin.reserve<decltype(m_WriteLock)>(1);
	m_ReleaseBin.reserve<decltype(m_KeptArgInterests)>(1);
	m_ReleaseBin.reserve<decltype(m_KeptArgItems)>(1);
	m_ReleaseBin.reserve<decltype(m_KeptResultUnits)>(1);
	m_ReleaseBin.reserve<decltype(m_KeptArgUnits)>(1);
	m_ReleaseBin.reserve<OperationContextSPtr>(1); // what FuncDC::resetOperContextImpl hands back
	Actor::ReserveStopSupplInterestRoom(m_ReleaseBin);
}

// Room in m_ReleaseBin for a supplier of this context, which separateResources releases by node.
void OperationContext::reserveReleaseRoomForSupplier()
{
	m_ReleaseBin.reserve<SupplierSet::node_type>(1);
}

// Room in m_ReleaseBin for a waiter of this context: the waiter itself, and the reference to this context
// that the waiter's set of suppliers held.
void OperationContext::reserveReleaseRoomForWaiter()
{
	m_ReleaseBin.reserve<OperationContextSPtr>(2);
}

/// <summary>
///  collectOperations that must be set to GetOperGroup() outside the cs_ThreadMessing lock by the caller
/// </summary>
/// <returns>
/// the collected operations, and whether the scheduler must run again because a cancelled context ended; what the pass may hold last is in the chain of released contexts.
/// </returns>
//
// The low-RAM brake asks the OS for the machine's free RAM (GlobalMemoryStatusEx, a parse of /proc/meminfo on Linux)
// under cs_ThreadMessing, in nearly every activation pass: every Join iteration and every context end. The answer is
// kept for 20 ms, as LedgerObservedCommitBytes keeps its observation for 100 ms; the statics are guarded by
// cs_ThreadMessing, under which the brake runs (TIC-A13).
static bool  sd_IsLowOnFreeRAM = false;
static Int64 sd_IsLowOnFreeRAMNs = 0;

static bool IsLowOnFreeRAMRateLimited()
{
	assert(!cs_ThreadMessing.try_lock());
	auto nowNs = std::chrono::steady_clock::now().time_since_epoch().count();
	if (!sd_IsLowOnFreeRAMNs || nowNs - sd_IsLowOnFreeRAMNs > 20'000'000)
	{
		sd_IsLowOnFreeRAMNs = nowNs;
		sd_IsLowOnFreeRAM = IsLowOnFreeRAM();
	}
	return sd_IsLowOnFreeRAM;
}

// Collect and activate OperationContexts in the current phase until RAM pressure
// or queue exhaustion. Returns the list of activated contexts (as weak_ptrs). What this pass may hold
// last goes to the chain of released contexts, so an unwind out of it destroys nothing under the lock (#1418).
//
auto collectOperationContexts() -> std::tuple<context_array, bool>
{
	assert(!cs_ThreadMessing.try_lock());

#if defined(MG_DEBUG)
	assert(!sd_runOperationContextsRecursionCount);
	DynamicIncrementalLock s_ActivationGuard(sd_runOperationContextsRecursionCount);
#endif

	context_array results;
	bool mustStartAgain = false; // a cancelled context has ended, after which the scheduler runs again

	// Queue the waiters whose last supplier is done. scheduleRunnableTask allocates; a refusal leaves the
	// waiter at the front of the chain for the next pass, and a waiter only leaves the chain once it is queued.
	while (auto waiter = s_WaitersToSchedule.front())
	{
		assert(waiter->m_FollowUp == OperationContext::follow_up::schedule);
		if (waiter->getStatus() == task_status::waiting_for_suppliers && waiter->m_Suppliers.empty())
			scheduleRunnableTask(waiter);
		auto waiterSPtr = s_WaitersToSchedule.pop_front();
		waiterSPtr->m_FollowUp = OperationContext::follow_up::release; // the chain may be its last owner: let go after the lock
		s_ReleasedContexts.push_back(std::move(waiterSPtr));
	}

	while (!s_ScheduledContextsMap.empty())
	{
		auto nextPhaseNumber = s_ScheduledContextsMap.begin()->first;

		assert(s_CurrBlockedPhaseNumber == 0 || s_CurrBlockedPhaseNumber >= s_CurrActivePhaseNumber);

		// Advance to next phase only when all lower-phase tasks are done.
		if (nextPhaseNumber > s_CurrActivePhaseNumber)
		{
			while (!s_NrActivatedOrRunningOperations.empty())
			{
				auto firstIter = s_NrActivatedOrRunningOperations.begin();
				if (firstIter->second == 0)
				{
					s_NrActivatedOrRunningOperations.erase(firstIter);
					continue;
				}
				if (firstIter->first < nextPhaseNumber)
					goto exit; // try again later, when all operations of the current phase have completed
				break;
			}
			s_CurrActivePhaseNumber = nextPhaseNumber;
			assert(s_CurrBlockedPhaseNumber == 0 || s_CurrBlockedPhaseNumber >= s_CurrActivePhaseNumber); // else we would not be allowd to enter this level as currBlockedPhaseNumber is in the MainStack being executed.
			NotifyCurrentTargetCount();
		}

		auto& scheduledContexts = s_ScheduledContextsMap.begin()->second;

		auto currContext = scheduledContexts.begin();

		bool isLowOnFreeRamTested = false;
		bool isCancelling = false;

		for (; currContext != scheduledContexts.end(); ++currContext)
		{
			// Low-RAM brake: while the machine's RAM use is above MemoryFlushThreshold, this phase gets no
			// more activated or running contexts than there are threads waiting in a Join (or counted as
			// such), and always one: only an ending context or a next call here looks at this queue
			// again, so a consumer that schedules without joining, and does not count itself, would
			// otherwise find its work parked with nothing running.
			if (!isLowOnFreeRamTested && s_NrActivatedOrRunningOperations[nextPhaseNumber] >= Max<UInt32>(s_NrWaitingJoins, 1))
			{
				if (IsLowOnFreeRAMRateLimited())
					break;
				isLowOnFreeRamTested = true;
			}
			auto operContext = currContext->lock();
			if (!operContext)
				continue;

			noteReleasedContext(operContext); // this pass may drop its last owner: let go of it after the lock
			assert(operContext->m_Status >= task_status::scheduled);
			assert(s_CurrBlockedPhaseNumber == 0 || s_CurrBlockedPhaseNumber >= s_CurrActivePhaseNumber);
			assert(operContext->m_PhaseNumber == s_CurrActivePhaseNumber);
			if (operContext->m_Status < task_status::activated)
			{
				assert(operContext->m_TaskFunc);
				if (isCancelling || SessionData::IsCurrCancelling())
				{
					isCancelling = true;
					// its holders stay in its release bin, which the chain of released contexts empties after the lock
					mustStartAgain |= operContext->separateResourcesInPlace(task_status::cancelled);
					continue;
				}

				assert(operContext->m_Status < task_status::activated);
				assert(operContext->m_TaskFunc);

				// activate and collect task; the allocation comes first, so a refused one leaves the context scheduled
				results.emplace_back(operContext);
				if (!operContext->collectTaskImpl())
					results.pop_back();
				assert(s_NrActivatedOrRunningOperations[nextPhaseNumber] >= 0);
			}
		}
		// Drop processed scheduled contexts.

#if defined(MG_DEBUG)
		if (!isCancelling)
			for (auto contextPtr = scheduledContexts.begin(); contextPtr != currContext; ++contextPtr)
				if (auto activatedContext = contextPtr->lock())
				{
					assert(activatedContext->m_Status != task_status::scheduled);
				}

#endif

		scheduledContexts.erase(scheduledContexts.begin(), currContext);
		if (!scheduledContexts.empty())
			break;

		s_ScheduledContextsMap.erase(s_ScheduledContextsMap.begin());

	}
exit:
	return { std::move(results), mustStartAgain };
}

// After cs_ThreadMessing: end the waiters whose supplier failed, empty the release bin of a context that reached
// its final state in place, and let go of the contexts that the chain kept alive. This is ordinary code, not a
// destructor, so it does not run while the stack unwinds (#1418). A refused allocation while ending a waiter puts
// it back in the chain for the next pass, as StartOperationContextsAfterEnd leaves the queue. An OnEnd or a destructor
// here starts the scheduler again; on this thread that pass leaves the chain to the loop below.
static void ProcessReleasedContexts() noexcept
{
	static thread_local bool s_IsProcessing = false;
	if (s_IsProcessing)
		return;
	s_IsProcessing = true;

	while (true)
	{
		OperationContextSPtr oc;
		OperationContext::follow_up whatToDo = OperationContext::follow_up::none;
		SharedTreeItem supplResult;
		garbage_can releaseBin;
		try {
			leveled_std_section::scoped_lock lock(cs_ThreadMessing);
			oc = s_ReleasedContexts.pop_front();
			if (!oc)
				break;
			whatToDo = oc->m_FollowUp;
			oc->m_FollowUp = OperationContext::follow_up::none;
			supplResult = std::move(oc->m_FailedSupplierResult);
			if (oc->getStatus() >= task_status::cancelled)
				releaseBin = std::move(oc->m_ReleaseBin); // its room is no longer needed once it ended
		}
		catch (...)
		{
			DBG_ReportBoundaryException("ProcessReleasedContexts: taking the next context");
			break;
		}
		dispose_garbage(std::move(releaseBin)); // see OnEnd

		if (whatToDo == OperationContext::follow_up::end_after_supplier_failed)
		{
			try {
				if (supplResult)
				{
					oc->GetResult()->Fail(supplResult.get());
					oc->OnEnd(task_status::exception);
				}
				else
					oc->OnEnd(task_status::cancelled);
			}
			catch (...)
			{
				DBG_ReportBoundaryException("ProcessReleasedContexts: ending a waiter whose supplier failed");
				try {
					leveled_std_section::scoped_lock lock(cs_ThreadMessing);
					if (oc->m_FollowUp == OperationContext::follow_up::none)
					{
						oc->m_FollowUp = whatToDo;
						oc->m_FailedSupplierResult = std::move(supplResult);
						s_ReleasedContexts.push_back(std::move(oc)); // at the back: the others are not held up by it
					}
				}
				catch (...) {}
				break;
			}
		}
		oc.reset(); // may be the last owner: ~OperationContext ends it and starts the scheduler, which leaves the chain to this loop
	}
	s_IsProcessing = false;
}

// Collect activated contexts (under lock) and return by value.
auto CollectOperationContextsImpl() -> context_array
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	context_array activatedOperationContextArray;
	bool mustStartAgain = false;
	{
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);
		std::tie(activatedOperationContextArray, mustStartAgain) = collectOperationContexts();
	}
	ProcessReleasedContexts();
	if (mustStartAgain)
		StartOperationContexts(); // after the lock and the garbage, as for every other end of a context (#1418)
	return activatedOperationContextArray;
}

// Schedule execution of contexts via the task_group.
void StartCollectedOperationContexts(context_array collectedActivatedContexts)
{
	for (auto activatedContextWPtr : collectedActivatedContexts)
		if (auto activatedContext = activatedContextWPtr.lock())
		{
			auto selfCaller = [activatedContextWPtr]()
				{
					if (auto self = activatedContextWPtr.lock())
						self->TryRunningTaskInline();
				};

			// One bounded pool on every platform: the non-MSVC branch used to detach a fresh
			// std::thread per activated context, so nothing capped concurrency there.
			GetPortableTaskGroup().run(selfCaller);
		}
}

// Entry point to advance scheduling and run newly activated contexts.
void StartOperationContexts()
{
	// through CollectOperationContextsImpl
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	auto collectedActivatedContexts = CollectOperationContextsImpl();
	StartCollectedOperationContexts(std::move(collectedActivatedContexts));
}

// Run the scheduler after a context has ended and its garbage is gone, from callers that must not throw:
// a refused allocation in it leaves the queue to the next end of a context or Join (#1418).
static void StartOperationContextsAfterEnd() noexcept
{
	// through StartOperationContexts
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	try {
		StartOperationContexts();
	}
	catch (...)
	{
		DBG_ReportBoundaryException("StartOperationContexts after the end of an OperationContext");
	}
}

// #1255: the same, on behalf of a consumer that waits for a scheduled result without joining it.
// Above MemoryFlushThreshold collectOperationContexts lets one activation per waiting Join through
// (s_NrWaitingJoins); the detached thread that used to wait for a view's data was such a joiner,
// and the GUI-thread poll that replaced it is counted here in the same way, for the duration of one
// activation pass.
void StartOperationContextsAsWaiter()
{
	// through CollectOperationContextsImpl
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	context_array collectedActivatedContexts;
	{
		StaticMtIncrementalLock<s_NrWaitingJoins> countAsOneWaitingJoin;
		collectedActivatedContexts = CollectOperationContextsImpl();
	}
	StartCollectedOperationContexts(std::move(collectedActivatedContexts));
}

inline bool IsActiveOrRunning(task_status s) { return s >= task_status::activated && s <= task_status::running; }

// Admission ledger, defined below getUniqueLicenseToRun; all three require cs_ThreadMessing.
static bool AdmitOrRequeue(OperationContext* self);
static void MemoryLedger_Charge(OperationContext* self);
void MemoryLedger_Release(OperationContext* self);

// Transition a context to 'activated' and bump counters. Requires cs_ThreadMessing.
void OperationContex_setActivated(OperationContext* self)
{
	assert(self);

	assert(!cs_ThreadMessing.try_lock());
	assert(!IsActiveOrRunning(self->getStatus()));
	assert(self->m_Suppliers.empty());

#if defined(MG_TRACE_OPERATIONCONTEXTS)
	CheckNumberOfRunningOCConsistency();
#endif

	auto& nrActivatedOrRunning = s_NrActivatedOrRunningOperations[self->m_PhaseNumber]; // may allocate: before the status changes
	self->m_Status = task_status::activated;
	++nrActivatedOrRunning;

	assert(IsActiveOrRunning(self->m_Status));


	assert(s_NrActivatedOrRunningOperations[self->m_PhaseNumber] > 0);

#if defined(MG_TRACE_OPERATIONCONTEXTS)

	auto nrRunningOCs = sd_RunningOC.size();
	MG_CHECK(sd_RunningOC.find(self) == sd_RunningOC.end());
	sd_RunningOC[self] = self->m_PhaseNumber;
	MG_CHECK(sd_RunningOC.size() == nrRunningOCs + 1);

	CheckNumberOfRunningOCConsistency();

#endif
}

// *****************************************************************************
// Section:     OperatorContext
// *****************************************************************************
//
// Implements OperationContext scheduling, execution, dependency management, and
// resource cleanup. See top-of-file overview for the life-cycle.
//
// *****************************************************************************

/// <summary>
///		This constructor is used to create a new OperationContext with a given FuncDC.
/// </summary>
/// <param name="self"></param>
/// 
/// Call ScheduleCalcResult() to start the calculation.
/// todo: integreate ScheduleCalcResult into the constructor.

// Admin counter increment for constructed OperationContext.
void OperationContext_AddOcCount(OperationContext* self)
{
	s_OcCount.fetch_add(1, std::memory_order_relaxed);

#if defined(MG_TRACE_OPERATIONCONTEXTS)

	leveled_critical_section::scoped_lock lock(cs_OcAdm);
	sd_OC.insert(self);

#endif

}

// Construct for a FuncDC-backed operation (operator execution).
OperationContext::OperationContext(const FuncDC* self)
	: m_FuncDC(self)
	, m_CanRunParallel(self->GetOperator()->CanRunParallel())
	, m_PhaseNumber(self->GetPhaseNumber())
{
	assert(m_PhaseNumber);

	m_Result = self->GetCurr();
	m_ResultInterest = m_Result;
	reserveReleaseRoomForHolders();

	OperationContext_AddOcCount(this);
}

// #933: release a storage critical section acquired at the gate but not adopted by a read payload
// (e.g. the payload threw before adopting, or the task was cancelled). No-op on the normal path.
void OperationContext::releaseStorageLockIfHeld() noexcept
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	if (m_StorageLockHeld)
	{
		m_StorageLockHeld = false;
		m_RequiredStorageManager->m_CriticalSection.release();
		try { WakeUpJoiners(); } catch (...) {} // let a sibling gated on this same manager retry promptly
	}
}

// Destructor enforces finalization and ensures no active/running states linger.
OperationContext::~OperationContext()
{
	// through OnEnd
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	DBG_START("OperationContext", "DTor", MG_DEBUG_FUNCCONTEXT);
	DBG_TRACE(("FuncDC: {}", m_FuncDC ? m_FuncDC->md_sKeyExpr.c_str() : "(leeg)"));

	assert(!m_FuncDC || !m_FuncDC->m_OperContext);


	assert(m_Status != task_status::running);
	releaseStorageLockIfHeld(); // #933 backstop
	OnEnd(task_status::cancelled);

	assert(m_Status != task_status::scheduled); // cancel, exception or done caught.
	assert(m_Status == task_status::exception || m_Status == task_status::cancelled || m_Status == task_status::done || m_Status == task_status::none); // cancel, exception or done caught.

	assert(!IsActiveOrRunning(m_Status));

	s_OcCount.fetch_sub(1, std::memory_order_relaxed);

	#if defined(MG_TRACE_OPERATIONCONTEXTS)

	leveled_critical_section::scoped_lock lock(cs_OcAdm);
	sd_OC.erase(this);

	#endif

}

// Connect argument suppliers under lock; returns true if any connections were made.
bool OperationContext_ConnectArgs(OperationContext* oc, const FutureSuppliers& allArgInterest)
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_std_section::scoped_lock lock(cs_ThreadMessing);

	return oc->connectArgs(allArgInterest);
}

// Schedule a single OperationContext (recursively pre-schedules suppliers if needed).
void OperationContext_scheduleThis(OperationContext* self)
{
	assert(!cs_ThreadMessing.try_lock());

	assert(self);
	assert(!self->m_FuncDC || self->GetOperator()->CanRunParallel());

	if (self->getStatus() != task_status::none)
		return;

	if (self->m_Suppliers.empty())
	{
		scheduleRunnableTask(self);
		assert(self->getStatus() == task_status::scheduled);
	}
	else
	{
		for (const auto& s : self->m_Suppliers)
		{
			auto supplier = s.get();
			assert(supplier);
			if (supplier->m_FuncDC && !supplier->GetOperator()->CanRunParallel())
			{
				assert(supplier->m_Status == task_status::done);
			}
			else
				OperationContext_scheduleThis(supplier);
		}
		self->m_Status = task_status::waiting_for_suppliers;
		assert(!(self->m_Suppliers.empty()));
	}
}

// Thread-safe wrapper to schedule this context.
task_status OperationContext_ScheduleThis(OperationContext* self, bool runDirect, explain_context_ptr_t context)
{
	assert(self);
	// m_CanRunParallel, not GetOperator(): Join comes here for a supplier that a worker may be ending,
	// which resets m_FuncDC between a test of it and the reads in GetOperator() (#1429)
	if (self->m_FuncDC && !self->m_CanRunParallel)
		runDirect = true;

	if (runDirect)
	{
		// Inline path: ensure suppliers are resolved or suspended.
		if (self->GetStatus() < task_status::scheduled)
		{
			auto supplStatus = self->JoinSupplOrSuspendTrigger();
			assert(supplStatus > task_status::running);
			if (supplStatus == task_status::suspended)
				return task_status::suspended;
			assert(self->m_Suppliers.empty() || context);
			if (supplStatus != task_status::done)
			{
				assert(supplStatus == task_status::suspended || supplStatus == self->GetStatus());
				return supplStatus;
			}
		}
		bool canRun = false;
		{
			if (SuspendTrigger::DidSuspend())
				return task_status::suspended;

			leveled_std_section::scoped_lock lock(cs_ThreadMessing);

			if (self->m_Status < task_status::activated)
				OperationContex_setActivated(self);
			canRun = self->getUniqueLicenseToRun(true);
			assert(!SuspendTrigger::DidSuspend());
		}
		if (canRun)
			self->Run_with_cleanup(context);
	}
	else
	{
		// Async path: enqueue for activation.
		assert(!context);

		assert(!self->m_FuncDC || self->m_CanRunParallel);
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);

		OperationContext_scheduleThis(self);
	}
	return self->GetStatus();
}

// Core scheduling entry: sets up phase/result/write lock, connects suppliers,
// and either runs inline or enqueues for async execution.
task_status OperationContext::Schedule(TreeItem* item, const FutureSuppliers& allArgInterest, bool runDirect, explain_context_ptr_t context)
{
	// takes the result's write lock and connects supplier interest: per-item at the outermost
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	assert(IsMetaThread());
	assert(!m_FuncDC || GetOperator()->CanRunParallel() || runDirect);

	assert(UpdateMarker::IsInActiveState());
	assert(m_Status == task_status::none || context);

	assert(IsMetaThread());
	assert(m_Status == task_status::none || context);
	assert(m_TaskFunc);
	assert(runDirect || !context); // runDirect must be set when a result collecting context is given.
	if (item)
	{
		auto itemFN = item->GetPhaseNumber();
		MakeMax(m_PhaseNumber, itemFN);
		item->m_PhaseNumber = m_PhaseNumber; // set the phase number of the item to the phase number of this operation context

	}

	assert(m_PhaseNumber);


	if (item)
		m_Result = make_shared_tree(item, existing_obj{});
	else
		m_Result = m_FuncDC->GetCurr();
	m_ResultInterest = m_Result;
	MG_CHECK(m_Result); // a null result (expired weak DcRef arm) must fail the schedule, not crash a worker later
	assert(m_Result->HasInterest());

	if (!runDirect && !IsMultiThreaded2())
		runDirect = true;

	assert(!runDirect || IsMetaThread());
	assert(m_Status == task_status::none || context);

	m_ActiveTimestamp = UpdateMarker::GetActiveTS(MG_DEBUG_TS_SOURCE_CODE("Obtaining active frame for produce item task"));

	if (item)
		m_WriteLock = ItemWriteLock(item, weak_from_this()); // sets item->m_Producer to this; no future access right yet

	bool connectedArgs = (!allArgInterest.empty()) && OperationContext_ConnectArgs(this, allArgInterest);

	// Retain the arg suppliers for this OC's whole lifetime (df732ab7, for the item writer that
	// #1248 removed; ScheduleCalcResult passes its arg interests through here too, so this now
	// covers every task).
	// connectArgs only wires waiter/supplier OC edges; it does not keep the suppliers of-interest or
	// their data resident. Without this, a supplier whose OC finishes before this (waiting) OC runs
	// could have its (cache / FreeData) data freed in the gap, tripping disconnect_supplier's
	// IsDataReady assert. Keep the DC futures of-interest, and -- per the read path needing the item
	// itself, not just its DC -- also hold an interest on each supplier's result item to keep its data
	// ready. Released in ~OperationContext, after this OC has fully ended and disconnected.
	if (!allArgInterest.empty())
	{
		m_KeptArgInterests = allArgInterest; // copy bumps DC interest; balanced on ~OperationContext
		for (const auto& fut : allArgInterest)
		{
			if (!fut)
				continue;
			auto argUnits = fut->GetOwnedSnapshot(); // co-own the cache root of each arg's kind-1 or kind-2 result, which owns its units (see m_KeptArgUnits)
			m_KeptArgUnits.insert(m_KeptArgUnits.end(), std::make_move_iterator(argUnits.begin()), std::make_move_iterator(argUnits.end()));
			auto supplierItem = fut->GetCurr();
			if (supplierItem)
				if (auto supplierRangeItem = supplierItem->GetCurrRangeItem())
					if (auto itemInterest = supplierRangeItem->GetInterestPtrOrNull())
						m_KeptArgItems.emplace_back(std::move(itemInterest));
		}
	}

	return OperationContext_ScheduleThis(this, runDirect, context);
}

// *****************************************************************************
// Section: CancelableFrame
// *****************************************************************************
//
// Thread-local guard that marks the current OperationContext as "active" for
// cancellation propagation and context-sensitive operations.
//
// *****************************************************************************

THREAD_LOCAL OperationContext* sl_CurrOperationContext = nullptr;

CancelableFrame::CancelableFrame(OperationContext* self)
: m_Prev(sl_CurrOperationContext)
{
	sl_CurrOperationContext = self;
}

CancelableFrame::~CancelableFrame()
{
	sl_CurrOperationContext = m_Prev;
}

OperationContext* CancelableFrame::CurrActive()
{
	return sl_CurrOperationContext;
}

// *****************************************************************************
// Section: per-operation allocation accounting (user design 2026-08-02)
// *****************************************************************************
//
// Each object store handed out by the free-stack allocator remembers the OperationContext that was
// the allocating thread's CancelableFrame::CurrActive(). That is what makes a LIVE and a PEAK figure
// possible at all: at deallocation the allocating frame is long gone, and the freeing thread is
// routinely working for a different operation, so a counter alone could only ever produce a gross
// total. Keying on the frame rather than on the thread is also what groups a tile_task_group's work
// correctly -- DoWork() installs the frame of the OWNING context on every worker.
//
// Defined here rather than in FixedAlloc.cpp because that TU cannot include OperationContext.h (no
// tic prerequisites; the ItemLocks/AbstrCalculator chain does not resolve there). FixedAlloc calls
// these two by declaration -- same DLL, no function pointer, no installer.
//
// Weak ownership: a context that dies while its memory is still out simply stops being charged,
// rather than being kept alive by the allocator.

// The block -> owner register itself lives in FixedAlloc.cpp, owned by ElemAllocComponent, so its
// lifetime brackets all allocation by construction (RtcComponents.h: derive from the component you
// depend on and ordering is guaranteed). These three are what that register needs from tic, kept as
// type-erased shared_ptr<void> so the allocator never needs the OperationContext definition.

#if defined(MG_CACHE_COLLECTDATA)

RTC_CALL auto CurrentOperationRef() -> std::shared_ptr<void>
{
	auto oc = CancelableFrame::CurrActive();
	return oc ? oc->shared_from_this() : std::shared_ptr<OperationContext>();
}

RTC_CALL void ChargeOperationAlloc(void* ocPtr, SizeT bytes)
{
	auto oc = static_cast<OperationContext*>(ocPtr);
	oc->m_ActualAllocBytes.fetch_add(bytes, std::memory_order_relaxed);
	auto live = oc->m_LiveAllocBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
	// CAS max, never load/store: a plain compare-then-store lets a thread computing a LOWER value
	// win the race and move the peak backwards, which is exactly how PeakLiveLarge came to read
	// 27.6 GB against a 176 GB reality (§8.1.12).
	auto prev = oc->m_PeakAllocBytes.load(std::memory_order_relaxed);
	while (live > prev
		&& !oc->m_PeakAllocBytes.compare_exchange_weak(prev, live, std::memory_order_relaxed))
		;
}

RTC_CALL void ChargeOperationFree(void* ocPtr, SizeT bytes)
{
	// Actual and Peak stay cumulative; only Live comes back down.
	static_cast<OperationContext*>(ocPtr)->m_LiveAllocBytes.fetch_sub(bytes, std::memory_order_relaxed);
}

#endif //defined(MG_CACHE_COLLECTDATA)

bool CancelableFrame::CurrActiveCanceled()
{
	auto ca = CurrActive();
	return ca && ca->IsCanceled();
}

void CancelableFrame::CurrActiveCancelIfNoInterestOrForced(bool forceCancel)
{
	if (CurrActive())
	{
		// through CancelIfNoInterestOrForced; declared inside the check: with no active frame this is called under cs_ThreadMessing and takes nothing
		DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
		CurrActive()->CancelIfNoInterestOrForced(forceCancel);
	}
}

// Simple thread-safe getter for status.
task_status OperationContext::GetStatus() const
{ 
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_std_section::scoped_lock lock(cs_ThreadMessing);
	return m_Status;
}

// Try to collect task payload and transition to 'activated'.
// Adds to s_RadioActives for potential inline/stealing.
// This runs under cs_ThreadMessing, so it lets go of nothing that could be a last owner: dropping an interest can
// run StopInterest, which takes per-item ItemRegister locks (the Debug lock-level checker refused that, csv_with_euro
// and Write_tiff_pal, 2026-09-05), and a context that dies ends its waiters. A keeper of the result from an earlier
// activation is kept rather than replaced, and the one allocation comes before the status changes, so a refused
// allocation leaves the context as it was and its unwind lets go of nothing here (#1418).
bool OperationContext::collectTaskImpl()
{
	assert(!cs_ThreadMessing.try_lock());
	assert(GetResult());
	assert(s_NrActivatedOrRunningOperations[m_PhaseNumber] >= 0);
	assert(m_Status < task_status::activated);
	assert(m_TaskFunc);

	if (m_FuncDC && !GetOperator()->CanRunParallel())
		return false;

	assert(!IsActiveOrRunning(m_Status));

	// Only the stealing paths (FindAndLicenceOnePriorityTasks) pop from s_RadioActives, and a context the pool
	// runs through selfCaller never passes them, so its entry stayed, pinning the context's allocation, and
	// when it belonged to a blocked phase and stood at the front, the phase fence stopped all stealing behind
	// it although it could no longer run. Trim the front here: an entry that
	// expired or is no longer 'activated' can not be licensed anyway (getUniqueLicenseToRun); a context put
	// back to 'scheduled' is pushed again when it is collected again. An entry that may hold the last owner
	// goes to the chain of released contexts, which lets go of it after the lock.
	while (!s_RadioActives.empty())
	{
		auto frontSPtr = s_RadioActives.front().lock();
		if (frontSPtr && frontSPtr->getStatus() == task_status::activated)
			break;
		if (frontSPtr)
			noteReleasedContext(frontSPtr);
		s_RadioActives.pop_front();
	}

	s_RadioActives.emplace_back(weak_from_this());
	if (!m_ResKeeper)
	{
		m_ResKeeper = GetResult()->GetInterestPtrOrNull(); // std-based: the result is a (make_shared'd) TreeItem; an intrusive Actor interest ptr here would double-manage it
		if (!m_ResKeeper)
		{
			s_RadioActives.pop_back();
			return false;
		}
	}
	OperationContex_setActivated(this);
	return true;
}

// Try to run inline: first drain tile work, then acquire license and run.
bool OperationContext::TryRunningTaskInline()
{
	// runs the task inline
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	assert(m_Suppliers.empty());

	// Everything up to Run_with_cleanup runs OUTSIDE the payload's CancelableFrame -- Run_with_catch
	// installs that only once it starts the payload -- yet it can throw task_canceled: that is what
	// getUniqueLicenseToRun does by design once the task group is cancelling, and StealTasks can
	// surface the cancellation of a stolen task. Before #1191 such a throw ran straight out of the
	// task_group worker and terminated the process.
	try {
		StealTasks();

		// Re-estimate before licensing, because the admission gate inside it cannot use the
		// schedule-time estimate: at queue time neither the result domain's count nor its tiling exists,
		// so that estimate is the blind ASSUMED_SIZE one (§8.1 finding 1) and charging it under-books by
		// orders of magnitude -- measured 4 MB against a real 200 MB. Here the suppliers are done (an OC
		// only becomes runnable once they are), so the domain is resolved and the numbers are exact.
		// Deliberately OUTSIDE cs_ThreadMessing: this walks unit meta-info and must not run under the
		// single global scheduling mutex.
		RefreshEstimateForAdmission();

		if (!GetUniqueLicenseToRun())
			return false;
	}
	catch (...)
	{
		// This OC is still 'activated', so s_NrActivatedOrRunningOperations[m_PhaseNumber] is counted up
		// and nothing is left that would count it down -- the phase would never drain. OnEnd puts the OC
		// in a terminal state, releasing that count along with its suppliers and waiters; it is noexcept
		// and idempotent (onEnd returns immediately once the status is already terminal).
		//
		// Both live callers handle the false return: the task_group's selfCaller ignores it, and Join
		// tests `if (TryRunningTaskInline()) return GetStatus();` -- falling through is correct there,
		// and its `while (GetStatus() <= task_status::running)` loop now ends at once, cancelled being
		// above running. Returning false without OnEnd would instead spin that loop forever.
		DBG_ReportBoundaryException("TryRunningTaskInline");
		OnEnd(task_status::cancelled);
		return false;
	}

	Run_with_cleanup({});
	return true;
}


// Acquire the unique run license under scheduling constraints (phase fences).
// If 'runDirect' is false and the phase is not active, reschedule back.
bool  OperationContext::getUniqueLicenseToRun(bool runDirect)
{
	assert(!cs_ThreadMessing.try_lock());
	auto status = getStatus();

	if (status == task_status::scheduled) // maybe it was placed back from active to scheduled because earlier phases became in focus again.
		return false;

	if (status >= task_status::running)
		return false;

	assert(status == task_status::activated);

	assert(s_CurrBlockedPhaseNumber == 0 || s_CurrBlockedPhaseNumber >= s_CurrActivePhaseNumber);
	if (!runDirect)
		if (m_PhaseNumber > s_CurrActivePhaseNumber)
		{
			scheduleRunnableTask(this); // place it back 
			return false;
		}

	CancelIfOutOfInterest(m_Result.get());
	if (s_OcTaskGroupIsCanceling)
		throw task_canceled{};

	// #933: don't let a worker OS-block on the storage manager's critical section.
	// cs_ThreadMessing is held here, so this MUST be a non-blocking try_acquire. On contention,
	// put the task back as 'scheduled' (keeping our phase open) and free the worker to steal other
	// tile tasks / run other OCs. The holder's completion notify and the Join/DoWorkWhileWaiting
	// poll loop re-drive us; the lock is handed to the read payload via adopt_storage_lock.
	// Skipped on runDirect (inline / single-threaded): no worker pool to starve there.
	if (!runDirect && m_RequiredStorageManager && !m_StorageLockHeld)
	{
		if (!m_RequiredStorageManager->m_CriticalSection.try_acquire())
		{
			scheduleRunnableTask(this);
			return false;
		}
		m_StorageLockHeld = true;
	}

	// §5.1 admission: refuse to start work whose predicted footprint does not fit the remaining
	// budget, using the same put-it-back-and-free-the-worker mechanism as the storage gate above.
	// Never on runDirect: the inline paths are today's correctness paths, and a meta thread that
	// withheld its own work would deadlock rather than throttle.
	if (!runDirect && !AdmitOrRequeue(this))
		return false;

	m_Status = task_status::running;
	MemoryLedger_Charge(this);
	return true;
}

// *****************************************************************************
// Section:     memory ledger and admission (§5.1 of doc/development/schedule-with-lookahead.md)
// *****************************************************************************
//
// Books what running operations were predicted to occupy, and refuses to start one more when the
// booked total would exceed the budget. Off by default (ResourceAwareScheduling / /SQ, /Sq).
//
// Charge policy is deliberately CONSERVATIVE. The streaming residency estimate is measured to be
// ~13x optimistic (§4.4), so booking it would let a chain through that then overruns. Until that
// discrepancy is explained, streaming and deferred are both charged their full result volume;
// only 'spilled' is charged its in-flight mappings, because there the data provably lives in a
// cache file rather than in RAM. Over-charging can only make the gate refuse work it could have
// run -- a slowdown -- whereas under-charging is what causes the paging collapse this exists to
// prevent.
//
// Everything below runs under cs_ThreadMessing, which the caller already holds.

static SizeT sd_LedgerCommittedBytes = 0;
static UInt32 sd_LedgerRunningOps = 0;

// Retained results: booked at completion, released when the data object goes. Atomic rather than
// cs_ThreadMessing-guarded because the release side runs inside ClearDataObject, under whatever
// locks its caller holds -- reaching for the global scheduling mutex there would invert lock order.
static std::atomic<SizeT> sd_LedgerRetainedBytes = 0;

// Retained-booking instrumentation. The question these answer: is the retained total wrong because
// bookings LEAK (retains >> releases), or because each booking is too BIG? Measured on t641 the
// total plateaus rather than climbs, which points at magnitude -- but the ledger has now been wrong
// twice from inference, so this counts instead of reasoning.
//
// BookedSum vs ActualSum is the direct test of the cost model: 'booked' is the schedule-time
// estimate separateResources hands over, 'actual' is what the SAME item's now-ready domain says it
// really holds. They diverge exactly when the estimate was taken before the domain count was known,
// which is the normal case -- AbstrUnit::EstimateCount falls back to ASSUMED_SIZE (1e6 elements)
// whenever !IsDataReady, so a result of 100 elements books as if it held 1e6.
static std::atomic<UInt64> sd_LedgerRetainCount = 0, sd_LedgerReleaseCount = 0;
static std::atomic<SizeT> sd_LedgerBookedSum = 0, sd_LedgerActualSum = 0;
static std::atomic<UInt64> sd_LedgerMeasuredCount = 0;

// Where the memory the ledger does NOT book actually lives. Measured on t641: the ledger reads
// 2.1-2.5 GB while the process holds 126-189 GB, a ~75x UNDER-count, so the interesting quantity is
// no longer what is booked but what is skipped. Every completed result is tallied here by the
// regime of the object it actually produced, booked or not, so one line says which regime owns the
// gap -- instead of another round of inference. Indexed by the materialization enum.
constexpr size_t NR_REGIMES = 5; // meta, eager, deferred, streaming, spilled
static std::atomic<UInt64> sd_LedgerRegimeCount[NR_REGIMES] = {};
static std::atomic<SizeT> sd_LedgerRegimeBytes[NR_REGIMES] = {};

static void TallyRegime(materialization regime, SizeT estimatedBytes)
{
	auto i = size_t(regime);
	if (i >= NR_REGIMES)
		return;
	sd_LedgerRegimeCount[i].fetch_add(1, std::memory_order_relaxed);
	sd_LedgerRegimeBytes[i].fetch_add(estimatedBytes, std::memory_order_relaxed);
}

// The claim: the first task refused for budget becomes the claimant, and while it waits the drain
// policy (user ruling 2026-07-30) admits only operations that do NOT add retained memory -- ready
// leaves of other branches must not consume the budget it is waiting for; compressors (C := A + B
// with A and B unneeded afterwards, size-reducing aggregations) keep flowing because they are what
// drains toward admitting it. The refusal is lifted when nothing else runs, or when a whole queue
// cycle produced no drain activity (nothing released, no compressor admitted): the generation
// counter below records drain activity, and an unchanged generation since the claimant's previous
// refusal means waiting longer cannot drain anything.
// Ledger diagnostics are their own switch: they must NOT require PerformanceLogging, whose
// per-operator line would run into the millions on a full-model run and bury these. And they use
// the without_cancellation_check reporters because everything here runs under cs_ThreadMessing --
// reportF's ASyncContinueCheck can throw task_canceled, which must not escape while that is held.
inline bool IsLedgerLogging() { return GetResourceScheduling() != resource_scheduling::off; }

RTC_CALL auto GetMemoryStatus() -> SharedStr; // FixedAlloc.cpp: process commit vs peak, for the sample line
SizeT GetLiveLargeAllocBytes();      // FixedAlloc.cpp: measured live bytes in large allocations
SizeT GetFreeStackLiveBytes();       // FixedAlloc.cpp: the same population as the allocator counts it
SizeT GetFreeStackDeadBytes();       // FixedAlloc.cpp: freed but still committed, i.e. reclaimable on demand
void SetFreeStackDrainageMode(bool); // FixedAlloc.cpp: while on, each allocation decommits one cold freed store (§8.1.24)

static OperationContext* sd_LedgerClaimant = nullptr;       // under cs_ThreadMessing
static SizeT sd_LedgerClaimBytes = 0;                       // its charge, for the log
static bool  sd_LedgerCommitPressure = false;               // under cs_ThreadMessing; refreshed ~1/s
static Int64 sd_LedgerPressureCheckNs = 0;

SizeT GetProcessCommitBytes(); // FixedAlloc.cpp: PagefileUsage, the §8.1.23 pressure gauge
static SizeT LedgerBudgetBytes();       // defined below, beside the charge policy

// Drainage (§8.1.24, trigger widened §8.1.30) follows BOTH pressure signals: a pending claim,
// or standing process commit above the budget. Enforce only -- shadow observes without
// changing memory behaviour. All callers hold cs_ThreadMessing.
static void UpdateFreeStackDrainageMode()
{
	// Claimant window ONLY (drain-F, the measured operating point): §8.1.30 tried coupling
	// standing commit pressure in and measured it a net loss on this workload (peak unchanged,
	// wall +20 % from re-draining the churn). The pressure signal itself stays observable below;
	// re-coupling it needs a coldness discriminator first.
	SetFreeStackDrainageMode(GetResourceScheduling() == resource_scheduling::enforce
		&& sd_LedgerClaimant != nullptr);
}

// §8.1.30: the commit-vs-budget pressure signal -- one GetProcessMemoryInfo per second, not
// per admission. It is what lets the drain reach the claim-free end phase (§8.1.26/27's ~89 G
// residual) and what arms the phase-hygiene deferral of ready next-phase roots.
static bool UpdateLedgerCommitPressure()
{
	auto nowNs = std::chrono::steady_clock::now().time_since_epoch().count();
	if (nowNs - sd_LedgerPressureCheckNs > 1'000'000'000)
	{
		sd_LedgerPressureCheckNs = nowNs;
		bool pressure = GetProcessCommitBytes() > LedgerBudgetBytes();
		if (pressure != sd_LedgerCommitPressure)
		{
			sd_LedgerCommitPressure = pressure;
			UpdateFreeStackDrainageMode();
			if (IsLedgerLogging())
				reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MinorTrace
					, "ledger commit pressure {}: {}"
					, pressure ? "ON" : "off", GetMemoryStatus());
		}
	}
	return sd_LedgerCommitPressure;
}

static SizeT LedgerChargeOf(const PerformanceEstimationData& e); // defined below, beside the charge policy

// The ledger's own sum counts only what the DMS allocator hands out. Memory a third-party library
// takes straight from malloc is invisible to it -- and on a geometry workload that is most of the
// footprint. Measured on t301 (§8.1.34): the ledger read 706 MB while the process held 18 037 MB,
// because bp::connectivity_extraction's sweep structures and the std::vector<std::set<int>> graph
// inside polygon_connectivity are std::allocator, not AllocateFromStock. A 20 GB budget against a
// 20.2 GB peak therefore produced ZERO refusals: the gate cannot refuse what it cannot see.
//
// So the gate tests the process's REAL commit as well as its own books, and uses whichever is
// larger. The ledger view keeps its role -- it carries the lookahead for work that is running but
// has not allocated yet, which a pure observation cannot have -- so the running-op charges are
// added on top of the observation. That double-counts the part of a running charge already
// allocated; it is the deliberate direction of error, per the charge policy above (over-charging
// costs a slower run, under-charging costs the paging collapse this exists to prevent).
//
// Rate-limited: AdmitOrRequeue runs per licensing attempt -- 173 178 of them on t641 -- and
// GetProcessCommitBytes is a syscall. 100 ms is short against the seconds in which this workload
// moves gigabytes.
//
// Note the self-correcting interaction with drainage: process commit includes the free-store's
// freed-but-not-yet-decommitted pool, so a large dead pool reads as pressure here -- which is
// exactly the condition UpdateFreeStackDrainageMode turns drainage ON for (§8.1.24). The pool is
// handed back, the observation falls, and the gate reopens. A run cannot get stuck on it either:
// the idle and no-drain-available lifts release the frontier whatever the observation says.
static SizeT sd_LedgerObservedCommit = 0;
static Int64 sd_LedgerObservedCommitNs = 0;

static SizeT LedgerObservedCommitBytes()
{
	auto nowNs = std::chrono::steady_clock::now().time_since_epoch().count();
	if (!sd_LedgerObservedCommitNs || nowNs - sd_LedgerObservedCommitNs > 100'000'000)
	{
		sd_LedgerObservedCommitNs = nowNs;
		// Net out the free store's freed-but-still-committed pool. That memory is held by nothing:
		// drainage gives it back to the OS precisely when the gate is short of budget (§8.1.24), so
		// counting it as occupancy would defer work for memory available for the asking -- and it is
		// not a rounding term, measured at 53-112 GB on t641 (§8.1.23). What remains is what the
		// process actually occupies, which is the quantity a budget should be compared against.
		auto commit = GetProcessCommitBytes();
		auto reclaimable = GetFreeStackDeadBytes();
		sd_LedgerObservedCommit = (commit > reclaimable) ? commit - reclaimable : 0;
	}
	return sd_LedgerObservedCommit;
}

// What the admission gate weighs against the budget: the ledger's books, or the observed process
// commit plus the in-flight charges the observation cannot yet contain. Both callers -- the gate
// and its log line -- must agree, so it lives in one place.
static SizeT LedgerEffectiveCommittedBytes()
{
	auto ledgerView = sd_LedgerCommittedBytes + sd_LedgerRetainedBytes.load(std::memory_order_relaxed);
	return Max<SizeT>(ledgerView, LedgerObservedCommitBytes() + sd_LedgerCommittedBytes);
}

static UInt64 sd_LedgerClaimSeenAdmitGeneration = 0;        // admit generation at its previous refusal
// Two generations, for two different questions. Releases gate RETRIES: a parked task's budget
// situation only improves when memory comes free, so it is re-tested on a release (or on idleness).
// Admissions arm lift (b): a full queue cycle without any admission means no compressor could run,
// so waiting cannot drain. Atomic because ReleaseRetained runs lock-free under callers' locks.
static std::atomic<UInt64> sd_LedgerAdmitGeneration = 0;    // bumped on every admission
static std::atomic<UInt64> sd_LedgerReleaseGeneration = 0;  // bumped on every release/unbook

// Periodic ledger-vs-reality sample. Without it a multi-hour run cannot answer the question it is
// run to answer: does the ledger's view track the process's actual memory? Driven off the ledger's
// own events rather than a timer thread, rate-limited to once per 30 s.
static Timer sd_LedgerSampleTimer;
static UInt32 sd_LedgerAdmittedTotal = 0, sd_LedgerParkedTotal = 0;
static SizeT LedgerBudgetBytes(); // defined below, beside the charge policy

static void MemoryLedger_ReportSample(CharPtr event);

// noexcept: MemoryLedger_Release calls this on the cleanup path of the noexcept onEnd, where a throw is
// std::terminate, and the sample reads the registry (LedgerBudgetBytes) and the OS (TotalAllowedPhysicalMemory,
// GetMemoryStatus), which throw when their query fails. A sample that fails is skipped (RTC-12, TIC-10, A7).
static void MemoryLedger_ConsiderSample(CharPtr event) noexcept
{
	try {
		if (!IsLedgerLogging() || !sd_LedgerSampleTimer.PassedSecs_impl(30))
			return;
		MemoryLedger_ReportSample(event);
	}
	catch (...) {}
}

static void MemoryLedger_ReportSample(CharPtr event)
{
	auto retains = sd_LedgerRetainCount.load(std::memory_order_relaxed);
	auto releases = sd_LedgerReleaseCount.load(std::memory_order_relaxed);
	auto booked = sd_LedgerBookedSum.load(std::memory_order_relaxed);
	auto actual = sd_LedgerActualSum.load(std::memory_order_relaxed);
	auto measured = sd_LedgerMeasuredCount.load(std::memory_order_relaxed);
	reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MajorTrace
		, "ledger @{}: running {} op(s) {} B + retained {} B = {} B of {} B budget; live-alloc req {} B / fs {} B; {} admitted, {} parked so far; claimant {}; process {}"
		, event, sd_LedgerRunningOps, sd_LedgerCommittedBytes
		, sd_LedgerRetainedBytes.load(std::memory_order_relaxed)
		, sd_LedgerCommittedBytes + sd_LedgerRetainedBytes.load(std::memory_order_relaxed)
		, LedgerBudgetBytes()
		// Two independent measurements of the SAME population, sampled at the same instant: bytes
		// requested through AllocateFromStock, and bytes the free-stack allocators report handed out
		// (size-class rounded, so fs >= req and fs < 2*req is the healthy relation). A ratio far
		// from that localises a counting defect rather than leaving two peaks to be compared.
		, GetLiveLargeAllocBytes(), GetFreeStackLiveBytes()
		, sd_LedgerAdmittedTotal, sd_LedgerParkedTotal
		, sd_LedgerClaimant ? SharedStr("yes") : SharedStr("none")
		, GetMemoryStatus()
	);
	// Which of the two bases the gate is actually on, and by how far they disagree. Its own line
	// because the sample line above already runs against the 256-char log truncation, and because
	// this single ratio is what says whether the ledger can see this workload's memory at all:
	// t301 read 706 MB against an 18 037 MB process before §8.1.34.
	reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MajorTrace
		, "ledger basis: books {} B vs occupied {} B (commit less {} B reclaimable, +{} B in flight) -> gate weighs {} B of {} B"
		, sd_LedgerCommittedBytes + sd_LedgerRetainedBytes.load(std::memory_order_relaxed)
		, LedgerObservedCommitBytes(), GetFreeStackDeadBytes(), sd_LedgerCommittedBytes
		, LedgerEffectiveCommittedBytes(), LedgerBudgetBytes()
	);
	// Separate line: leak (retains vs releases) and magnitude (booked vs measured) are the two
	// candidate causes, and one line answering both is what tells them apart at a glance.
	reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MajorTrace
		, "ledger bookings: {} retained, {} released, {} live; over {} compared: booked {} B vs cardinality-route {} B (ratio {})"
		, retains, releases, (retains > releases ? retains - releases : 0), measured, booked, actual
		, actual ? double(booked) / double(actual) : 0.0
	);
	// Which regime owns the memory the ledger does not book. Estimated volume per regime over all
	// completed results, so 'streaming' and 'meta' totals show what the current booking rules skip.
	reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MajorTrace
		, "ledger regimes: meta {}x/{} B, eager {}x/{} B, deferred {}x/{} B, streaming {}x/{} B, spilled {}x/{} B"
		, sd_LedgerRegimeCount[0].load(std::memory_order_relaxed), sd_LedgerRegimeBytes[0].load(std::memory_order_relaxed)
		, sd_LedgerRegimeCount[1].load(std::memory_order_relaxed), sd_LedgerRegimeBytes[1].load(std::memory_order_relaxed)
		, sd_LedgerRegimeCount[2].load(std::memory_order_relaxed), sd_LedgerRegimeBytes[2].load(std::memory_order_relaxed)
		, sd_LedgerRegimeCount[3].load(std::memory_order_relaxed), sd_LedgerRegimeBytes[3].load(std::memory_order_relaxed)
		, sd_LedgerRegimeCount[4].load(std::memory_order_relaxed), sd_LedgerRegimeBytes[4].load(std::memory_order_relaxed)
	);
}

// What a COMPLETED result actually occupies, for the retained booking.
//
// Measured on t405: booking the estimate produced single bookings of ~40 TB. The estimate is not
// diverging from the completed truth (booked == actual, factor 1 over 19 313 bookings) -- both are
// EstimateDataBytes(item, count), and the count itself is out of range: Unit<V>::GetCount() is
// Cardinality(GetRange()), which for a geometric domain is width x height, so a grid or point
// domain with a large range yields an element count no result ever materializes. Two paths then
// turn that into a "whole array resident" booking: EstimatePerformance swallows a throwing
// GetNrTiles() and leaves nrChores 0, which PredictMaterialization reads as nrTiles <= 1 -> eager,
// and eager sets residentMemory = resultingMemory.
//
// So: take the count from the OBJECT rather than from the unit, and bound what remains.
//
// GetNrFeaturesNow() is GetTiledRangeData()->GetElemCount(): the element count the produced object
// actually spans, summed over its tiled range. That is the honest figure, and unlike the unit's
// Cardinality(GetRange()) it cannot describe a region the object does not cover.
//
// NOT GetNrBytesNow(), which would be the obvious "just measure it": it calls GetTile() per tile,
// and HeapTileArray::GetTile does InitTile(..., true) -- it ALLOCATES a tile that is not present.
// Turning a measurement into an allocation is bad anywhere; doing it here, on a cleanup path that
// runs while cs_ThreadMessing is held, is a deadlock and memory-spike risk for a diagnostic number.
//
// The remaining bound is a correctness guard, not a tuning constant: a booking claiming more memory
// than physically exists is wrong whatever produced it, and nothing can occupy more than that.
// TotalAllowedPhysicalMemory throws when the OS query fails (GlobalMemoryStatusEx); the two noexcept
// helpers below would turn that into std::terminate. No cap in that case.
static SizeT TotalAllowedPhysicalMemoryOrNoCap() noexcept
{
	try { return TotalAllowedPhysicalMemory(); }
	catch (...) { return SizeT(-1); }
}

static SizeT RetainedBytesOf(const AbstrDataItem* item, const AbstrDataObject* obj
	, const PerformanceEstimationData& est) noexcept
{
	auto cap = TotalAllowedPhysicalMemoryOrNoCap();
	if (obj)
		try {
			if (auto n = obj->GetNrFeaturesNow())
				if (auto bytes = EstimateDataBytes(item, n); bytes && bytes <= cap)
					return bytes;
		}
		catch (...) {}
	return Min<SizeT>(est.residentMemory, cap);
}

// A spilled result's resident volume: one tile's worth per live mapping, bounded like every other
// booking. choreMemory is the estimator's per-tile figure (EstimateDataBytes over the max tile
// size), which is what a mapped tile costs.
static SizeT SpilledResidentBytes(const PerformanceEstimationData& est, tile_id nrResidentTiles) noexcept
{
	auto cap = TotalAllowedPhysicalMemoryOrNoCap();
	auto perTile = est.choreMemory ? est.choreMemory : est.residentMemory;
	if (!perTile || !nrResidentTiles)
		return 0;
	// Saturating: nrResidentTiles is bounded by the tile count, but perTile comes from an estimate.
	if (perTile > cap / nrResidentTiles)
		return cap;
	return Min<SizeT>(perTile * nrResidentTiles, cap);
}

// What the item REALLY holds, now that it is complete: its domain is ready by definition here, so
// GetCount() is the true element count rather than the pre-calculation guess. Returns 0 when that
// cannot be established, which the caller reads as "no measurement", not as "holds nothing".
// Diagnostic only -- this is the quantity whose absurdity the outlier line reports.
static SizeT MeasuredRetainedBytes(const AbstrDataItem* item) noexcept
{
	try {
		auto domain = item->GetAbstrDomainUnit();
		if (!domain || !IsDataReady(domain))
			return 0;
		return EstimateDataBytes(item, domain->GetCount());
	}
	catch (...) { return 0; }
}

void MemoryLedger_Retain(const AbstrDataItem* item, const AbstrDataObject* obj, SizeT bytes)
{
	if (!item || !obj || !bytes || GetResourceScheduling() == resource_scheduling::off)
		return;
	MemoryLedger_ReleaseRetained(obj); // a re-booked object replaces its own earlier entry

	// What the OLD rule would have booked: EstimateDataBytes over the unit's range cardinality. Kept
	// as the comparison term so the sample line shows how far the cardinality route is off from what
	// is now booked -- with the fix in, a ratio below 1 is the bound doing its job, not a new bug.
	auto raw = MeasuredRetainedBytes(item);
	if (raw)
	{
		sd_LedgerBookedSum.fetch_add(bytes, std::memory_order_relaxed);
		sd_LedgerActualSum.fetch_add(raw, std::memory_order_relaxed);
		sd_LedgerMeasuredCount.fetch_add(1, std::memory_order_relaxed);
	}

	// Name the offenders. Tested on the RAW cardinality figure, not on the booked one, so it keeps
	// reporting them after RetainedBytesOf has bounded them -- the point is to see WHICH domains
	// produce an impossible element count, not merely that the bound engaged.
	if (raw > TotalAllowedPhysicalMemoryOrNoCap() && IsLedgerLogging()) // OrNoCap: it ran outside the try below, on the noexcept path of onEnd (A7)
	{
		static std::atomic<UInt32> sd_OutlierReports = 0;
		if (sd_OutlierReports.fetch_add(1, std::memory_order_relaxed) < 20)
			try {
				auto domain = item->GetAbstrDomainUnit();
				reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MajorTrace
					, "ledger OUTLIER: {} would book {} B, booked {} B; domain {} count {} tiles {}"
					, item->GetSourceName(), raw, bytes
					, domain ? domain->GetFullName() : SharedStr("(none)")
					, domain ? domain->GetCount() : 0
					, domain ? domain->GetNrTiles() : 0);
			}
			catch (...) {}
	}

	sd_LedgerRetainCount.fetch_add(1, std::memory_order_relaxed);
	obj->m_LedgerRetainedBytes = bytes;
	sd_LedgerRetainedBytes.fetch_add(bytes, std::memory_order_relaxed);
}

void MemoryLedger_ReleaseRetained(const AbstrDataObject* obj) noexcept
{
	if (!obj || !obj->m_LedgerRetainedBytes)
		return;
	auto bytes = obj->m_LedgerRetainedBytes;
	obj->m_LedgerRetainedBytes = 0;
	sd_LedgerReleaseCount.fetch_add(1, std::memory_order_relaxed);
	// Clamp rather than assert: the booking is advisory and a lost race must not fire an assert in
	// a noexcept teardown path.
	auto prev = sd_LedgerRetainedBytes.load(std::memory_order_relaxed);
	while (!sd_LedgerRetainedBytes.compare_exchange_weak(prev, prev > bytes ? prev - bytes : 0
		, std::memory_order_relaxed))
		;
	sd_LedgerReleaseGeneration.fetch_add(1, std::memory_order_relaxed); // memory came free: parked tasks may retry
}

// What a running instance of this operation should be booked for.
static SizeT LedgerChargeOf(const PerformanceEstimationData& e)
{
	// Plus what this operation will materialize of its own arguments: an aggregation's real footprint
	// is its INPUT, not the scalar it produces, and charging only the result under-books it by orders
	// of magnitude (t405: mean 707x, min_index 79x, rlookup p90 147,483x -- §8.1.16).
	auto resident = e.argMaterializationMemory
		+ ((e.regime == materialization::spilled) ? e.residentMemory : e.resultingMemory);
	// Same bound as the retained side, for the same reason: these figures derive from a domain
	// cardinality that can be out of range (Cardinality(GetRange()) of a wide geometric domain), and
	// an operation charged more than the machine physically has would be refused forever -- which is
	// precisely the degenerate mode the t641 enforce run hit. Bounding cannot mask a real overrun:
	// nothing can actually occupy more than this.
	return Min<SizeT>(resident + e.workingMemorySize, TotalAllowedPhysicalMemory());
}

// The budget: SchedulerBudgetMB when set (/SB<MB>), else the same knobs that already claim to
// throttle activation -- the (optionally clamped) physical memory times the flush threshold.
// The explicit override exists because clamping MemoryRAM_MAX_GB to force refusals would also trip
// the pre-existing IsLowOnFreeRAM activation brake, confounding what this gate does.
static SizeT LedgerBudgetBytes()
{
	DMS_ENTERS(ord_level_type::RegisterAccess, dms_exclusive_v);
	if (auto budgetMB = RTC_GetRegDWord(RegDWordEnum::SchedulerBudgetMB))
		return SizeT(budgetMB) << 20;

	auto load = RTC_GetRegDWord(RegDWordEnum::MemoryFlushThreshold);
	if (!load || load > 100)
		load = 80;
	return SizeT((Float64(TotalAllowedPhysicalMemory()) * Float64(load)) / 100.0);
}

// Decide whether to let self start. Returns false only when the caller must put it back.
static bool AdmitOrRequeue(OperationContext* self)
{
	auto mode = GetResourceScheduling();
	if (mode == resource_scheduling::off)
		return true;
	if (!self->m_Estimate)
		return true; // nothing predicted (estimates are only taken when measuring): never withhold

	// Retry discipline (user ruling 2026-07-30): a parked task's budget situation only improves
	// when memory comes free, so re-test it only after a release -- or when nothing else runs,
	// because a release may have been missed while this thread Joins a stalled operation, and
	// idleness must always allow a retest. Silent: the stall was logged when the task parked.
	auto releaseGen = sd_LedgerReleaseGeneration.load(std::memory_order_relaxed);
	if (mode == resource_scheduling::enforce && self->m_LedgerParkedReleaseGen
		&& self->m_LedgerParkedReleaseGen == releaseGen + 1 && sd_LedgerRunningOps > 0)
	{
		scheduleRunnableTask(self);
		return false;
	}

	const auto& est = *self->m_Estimate;
	auto charge = LedgerChargeOf(est);
	auto budget = LedgerBudgetBytes();
	// Real process commit, not just the ledger's books -- see LedgerEffectiveCommittedBytes. This is
	// what makes /SB<MB> and the derived budget mean what they say on a workload whose footprint is
	// mostly outside the DMS allocator.
	auto committed = LedgerEffectiveCommittedBytes();

	// A compressor does not add retained memory once complete: its resident result weighs no more
	// than the inputs it is the last consumer of, which its completion releases. Transient working
	// memory is not growth -- it is gone when the op ends.
	bool isCompressor = (est.reclaimableInputMemory >= est.residentMemory);
	bool isClaimant = (sd_LedgerClaimant == self);
	auto admitGen = sd_LedgerAdmitGeneration.load(std::memory_order_relaxed);
	bool wasParked = self->m_LedgerParkedReleaseGen != 0;

	bool fits = (committed + charge <= budget);
	bool lifted = false;

	// Lift (a): nothing else runs -- the head of the queue must run whatever it costs. While a
	// claim is pending this arm serves the CLAIMANT: growers are deferred below and re-queue
	// behind it, so the lift reaches the task that was refused first.
	if (!fits && sd_LedgerRunningOps == 0 && (isClaimant || !sd_LedgerClaimant))
		fits = lifted = true;

	// Lift (b): no memory-decreasing operation is available. Refused tasks re-queue at the BACK,
	// so by the time the claimant is re-tested every other runnable candidate had its licensing
	// attempt in between; an unchanged ADMIT generation since its previous refusal means that
	// whole cycle admitted no compressor -- the available operations cannot drain, so waiting
	// longer is pointless even while other work still runs.
	if (!fits && isClaimant && admitGen == sd_LedgerClaimSeenAdmitGeneration)
		fits = lifted = true;

	// Drain policy: work that ADDS retained memory is deferred even when it fits, while either
	// a refused claimant waits -- ready leaves of other branches must not consume the budget it
	// is waiting for -- or the PROCESS commit stands above the budget (§8.1.30 phase hygiene:
	// under standing pressure, ready roots of LATER phases must not inflate the current crest;
	// measured on t641_2, 19.5 G of next-year suitability ran a whole phase early). Compressors
	// keep flowing: they are what drains toward relief. Pressure alone defers only while
	// something else runs: with an idle worker pool the frontier must proceed whatever it
	// costs, or an all-grower runnable set would deadlock -- the claimant path has its own
	// idle lift (a) for the same reason.
	UpdateLedgerCommitPressure(); // observability only: logs pressure flips; §8.1.30 measured
	                              // the pressure couplings (defer + drain) a net loss -- reverted
	                              // to the claimant window (drain-F) pending a coldness-aware design
	if (fits && !lifted && sd_LedgerClaimant && !isClaimant && !isCompressor)
	{
		if (!wasParked && IsLedgerLogging()) // stall logged once per task
			reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MinorTrace
				, "admission {}: {} would add {} B retained while {}"
				, (mode == resource_scheduling::enforce ? "deferred" : "would defer")
				, self->m_Result ? self->m_Result->GetSourceName() : SharedStr("?")
				, est.residentMemory - est.reclaimableInputMemory
				, sd_LedgerClaimant
					? mySSPrintF("{} waits for {} B"
						, sd_LedgerClaimant->m_Result ? sd_LedgerClaimant->m_Result->GetSourceName() : SharedStr("?")
						, sd_LedgerClaimBytes)
					: mySSPrintF("process commit exceeds the {} B budget", budget));
		if (mode == resource_scheduling::enforce)
		{
			self->m_LedgerParkedReleaseGen = releaseGen + 1;
			++self->m_LedgerParkCount;
			++sd_LedgerParkedTotal;
			scheduleRunnableTask(self);
			return false;
		}
	}

	if (fits)
	{
		if (isClaimant)
		{
			sd_LedgerClaimant = nullptr;
			sd_LedgerClaimBytes = 0;
			UpdateFreeStackDrainageMode(); // claim resolved; drainage persists only under standing commit pressure
		}
		if (wasParked && IsLedgerLogging()) // resume logged once per task, lifts included
			reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MinorTrace
				, "admission resumed{}: {} after {} park(s); needs {} B, committed {} B of {} B"
				, (lifted ? (sd_LedgerRunningOps == 0 ? " (lifted: idle)" : " (lifted: no drain available)") : "")
				, self->m_Result ? self->m_Result->GetSourceName() : SharedStr("?")
				, self->m_LedgerParkCount, charge, committed, budget);
		self->m_LedgerParkedReleaseGen = 0;
		self->m_LedgerParkCount = 0;
		return true;
	}

	// Refusal. The first task refused for budget becomes the claimant; its stamp of the current
	// admit generation is what arms lift (b) for the next cycle.
	if (!sd_LedgerClaimant)
	{
		sd_LedgerClaimant = self;
		sd_LedgerClaimBytes = charge;
		// While the claim pends, the allocator gives cold freed stores back to the OS (§8.1.24):
		// the same pressure signal that defers growers also shrinks the committed dead pool.
		UpdateFreeStackDrainageMode(); // enforce-only inside; shadow keeps observing
	}
	if (sd_LedgerClaimant == self)
		sd_LedgerClaimSeenAdmitGeneration = admitGen;

	if (!wasParked && IsLedgerLogging()) // stall logged once per task
		reportF_without_cancellation_check(MsgCategory::performance, SeverityTypeID::ST_MinorTrace
			, "admission {}{}: {} needs {} B, committed {} B of {} B over {} running op(s)"
			, (mode == resource_scheduling::enforce ? "refused" : "would refuse")
			, (sd_LedgerClaimant == self ? " (claimant)" : "")
			, self->m_Result ? self->m_Result->GetSourceName() : SharedStr("?")
			, charge, committed, budget, sd_LedgerRunningOps);

	if (mode == resource_scheduling::shadow)
		return true; // decide and report, but let it run: this is the measuring mode

	self->m_LedgerParkedReleaseGen = releaseGen + 1;
	++self->m_LedgerParkCount;
	++sd_LedgerParkedTotal;
	scheduleRunnableTask(self); // enforce: back to the queue, worker freed (the #933 pattern)
	return false;
}

// Book the charge for the duration of the run; released by MemoryLedger_Release at OnEnd.
static void MemoryLedger_Charge(OperationContext* self)
{
	if (GetResourceScheduling() == resource_scheduling::off || !self->m_Estimate)
		return;
	assert(!self->m_LedgerBooked);
	self->m_LedgerCharge = LedgerChargeOf(*self->m_Estimate);
	self->m_LedgerBooked = true;
	sd_LedgerCommittedBytes += self->m_LedgerCharge;
	++sd_LedgerRunningOps;
	sd_LedgerAdmitGeneration.fetch_add(1, std::memory_order_relaxed); // during a claim only compressors (and the claimant) get here
	++sd_LedgerAdmittedTotal;
	MemoryLedger_ConsiderSample("admit");
}

void MemoryLedger_Release(OperationContext* self)
{
	// A claimant that ends without ever having been admitted (cancelled, failed) must free the
	// claim, or the drain policy would defer growers for a task that no longer exists.
	if (sd_LedgerClaimant == self)
	{
		sd_LedgerClaimant = nullptr;
		sd_LedgerClaimBytes = 0;
		UpdateFreeStackDrainageMode();
	}

	if (!self->m_LedgerBooked)
		return;
	assert(sd_LedgerCommittedBytes >= self->m_LedgerCharge);
	assert(sd_LedgerRunningOps > 0);
	sd_LedgerCommittedBytes -= self->m_LedgerCharge;
	self->m_LedgerCharge = 0;
	self->m_LedgerBooked = false;
	--sd_LedgerRunningOps;
	sd_LedgerReleaseGeneration.fetch_add(1, std::memory_order_relaxed); // the running charge came free
	MemoryLedger_ConsiderSample("release");
}

// Bring m_Estimate up to date for the admission gate, from a runnable OC whose suppliers are done.
// No lock held here; a failure to estimate leaves whatever we had (never blocks the operation).
static const ArgRefs* GetTaskArgRefs(const task_func_type& taskFunc); // defined after OC_CalcResultFunc

void OperationContext::RefreshEstimateForAdmission()
{
	if (GetResourceScheduling() == resource_scheduling::off)
		return;
	// Compute once per OC: after it became runnable the estimate does not change, and no freshness
	// flag is needed -- the confidence field already encodes it. A schedule-time estimate on an
	// unresolved domain is 'assumed'/'bounded'; a successful runnable-time estimate is
	// 'derived'/'declared' and is final. (reclaimableInputMemory is thereby frozen even though arg
	// interest counts can still drop; retries happen on release events, and a stale classification
	// only costs drain efficiency -- a grower kept waiting one cycle longer -- never progress.)
	//
	// Two threads can be here for the same OC at once: the pool worker that
	// StartCollectedOperationContexts handed it to, and a waiter that runs an activated OC inline
	// (WaitForResult -> TryRunningTaskInline). The walk below is read-only and may run twice; the
	// unique_ptr assignment may not, and even a bare read of m_Estimate while the other thread
	// assigns it is a race. So both the decision and the assignment go through cs_ThreadMessing,
	// which every other reader already holds (AdmitOrRequeue, MemoryLedger_Charge, OnEnd), and stop
	// once the OC is licensed: from then on the running thread reads its estimate without a lock
	// (RunOperator's report). Measured on ObjectVision/BAG-Tools#2: five of five resource-aware runs
	// (/SQ and /Sq alike) of a 40-fileset parse_xml died within seconds, with 0xC0000374 or an access
	// violation in ~OperationContext freeing m_Estimate, on 20.19.3.m and on the dev tree.
	//
	// The arguments are the ones this context runs with, copied from its own task function under
	// the lock. They used to be fetched with FuncDC::GetArgs, which runs on the meta thread only
	// (it asserts so, and it may MakeResult and DetermineState the argument DCs and even calculate a
	// calc_always argument): on a pool worker, where this mostly runs, a Debug build stopped at the
	// first context and a Release build raced the meta thread.
	ArgRefs args;
	{
		DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);
		if (m_Status != task_status::activated)
			return;
		if (m_Estimate && m_Estimate->confidence <= estimate_confidence::declared)
			return;
		auto taskArgs = GetTaskArgRefs(m_TaskFunc);
		if (!taskArgs)
			return;
		args = *taskArgs;
	}
	// Every OperationContext is made for a FuncDC (#1248), but the lock is free since the test above,
	// so the context can have ended, or its FuncDC can be in its destructor (#1437): then there is
	// nothing to estimate.
	auto funcDC = GetFuncDC();
	if (!funcDC || !funcDC->m_Operator)
		return;
	TreeItemDualRef& resultHolder = *const_cast<FuncDC*>(funcDC.get_nonnull());
	if (!resultHolder)
		return;
	auto fresh = EstimateOperPerformance(funcDC->m_Operator, resultHolder, args);
	if (fresh.confidence > estimate_confidence::declared) // only replace with something trustworthy
		return;

	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_std_section::scoped_lock lock(cs_ThreadMessing);
	if (m_Status != task_status::activated)
		return;
	if (m_Estimate && m_Estimate->confidence <= estimate_confidence::declared)
		return; // the other thread got here first
	m_Estimate = std::make_unique<PerformanceEstimationData>(fresh);
}

// Thread-safe wrapper for licensing.
bool OperationContext::GetUniqueLicenseToRun()
{
	DMS_ENTERS(ord_level_type::ThreadMessing, dms_exclusive_v);
	leveled_std_section::scoped_lock lock(cs_ThreadMessing);
	return getUniqueLicenseToRun(false);
}

// Transition to 'exception' final state (no-throw wrapper).
void OperationContext::OnException() noexcept
{
	// through OnEnd
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	OnEnd(task_status::exception);
}

// Internal helper for OnEnd paths; returns garbage_can for deferred destruction.
separated_resources OperationContext::onEnd(task_status status) noexcept
{
	if (m_Status >= task_status::cancelled)
	{
		assert(m_Suppliers.empty());
		return {};
	}

	assert(status != task_status::exception || m_Result->WasFailed(FailType::Data));

	return separateResources(status);
}

// Finalization entry (thread-safe).
void OperationContext::OnEnd(task_status status) noexcept
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	assert(status >= task_status::cancelled);

	separated_resources separated;
	{
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);
		separated = onEnd(status);
		assert(getStatus() >= task_status::cancelled);
	}
	// After the lock (#1233). The release bin holds the supplier contexts of this one, and a context whose
	// last owner goes calls OnEnd from its destructor, so along a chain of contexts the emptying of one bin
	// nested in the next; a bin emptied while this thread disposes of garbage waits on its worklist (PLN-A02).
	dispose_garbage(std::move(separated.garbage));
	if (separated.wasSeparated)
		after_disposal(StartOperationContextsAfterEnd); // after the garbage (#1418), the bins on the worklist included
}

// Decrease activated/running count and set 'status'. Requires cs_ThreadMessing.
void OperationContext::releaseRunCount(task_status status)
{
	assert(!IsActiveOrRunning(status));

	assert(cs_ThreadMessing.IsHeldByAnyThread());

	assert(m_Status <= task_status::running);
	if (IsActiveOrRunning(m_Status))
	{
		assert(s_NrActivatedOrRunningOperations[m_PhaseNumber] > 0);

#if defined(MG_TRACE_OPERATIONCONTEXTS)
		CheckNumberOfRunningOCConsistency();
		assert(s_NrActivatedOrRunningOperations[m_PhaseNumber] > 0);
#endif
		auto nrRunning = --s_NrActivatedOrRunningOperations[m_PhaseNumber];

#if defined(MG_TRACE_OPERATIONCONTEXTS)

		auto nrRunningOCs = sd_RunningOC.size();
		MG_CHECK(!(sd_RunningOC.find(this) == sd_RunningOC.end()));
		MG_CHECK(sd_RunningOC[this] == this->m_PhaseNumber);
		sd_RunningOC.erase(this);
		MG_CHECK(nrRunningOCs == sd_RunningOC.size() + 1);

		CheckNumberOfRunningOCConsistency();

#endif

		if (!nrRunning && m_PhaseNumber == s_CurrActivePhaseNumber)
			wakeUpJoiners();
	}
	if (status > task_status::running)
		s_CurrFinishedCount++;
	assert(s_NrActivatedOrRunningOperations[m_PhaseNumber] >= 0);
	m_Status = status;
	assert(!IsActiveOrRunning(m_Status));

}

// Core resource separation on final states: drop suppliers, task payload,
// locks, and FuncDC references. The caller destroys the garbage after cs_ThreadMessing and then schedules
// more contexts. Everything but the retained booking runs without allocating: it is called under
// cs_ThreadMessing, from the noexcept onEnd among others, and a refused allocation ended the process or left
// the context half ended (#1418). The holders therefore go into m_ReleaseBin, whose room was made beforehand.
separated_resources OperationContext::separateResources(task_status status)
{
	if (!separateResourcesInPlace(status))
		return {};
	return { std::move(m_ReleaseBin), true };
}

bool OperationContext::separateResourcesInPlace(task_status status)
{
	assert(cs_ThreadMessing.IsHeldByAnyThread());

	assert(status >= task_status::cancelled); // new status must be a final status
	if (m_Status >= task_status::cancelled) // don't change an already established final status
		return false;

	{
		NoAllocationRegion noAllocation;
		releaseRunCount(status);
		assert(getStatus() == status);
	}

	// Hand the running booking over to the retained one: a completed result keeps occupying memory
	// until its consumers let go, which is what the peak is actually made of.
	//
	// The amount booked is decided by the REGIME OF THE PRODUCED OBJECT, not by the estimate's
	// conservative charge. Those two answer different questions and must not share a number: the
	// running charge is deliberately pessimistic (§5.1 charges streaming and deferred their full
	// result volume, because under-charging is what causes a paging collapse), whereas a booking
	// that outlives the operation has to describe what is ACTUALLY still occupied. Booking the
	// pessimistic figure here made the retained total the running sum of every intermediate volume
	// the model ever produced: measured on t405 in shadow mode it read 276 GB at t=31 s and 816 GB
	// at the end, against a process holding a flat ~29 GB -- a ~30x over-count that would have put
	// enforce mode permanently over any budget and left it running on the lift arms alone.
	//
	// Only a result that holds heap data after its operation ends is booked:
	//   eager     - the array is materialized and held: book it.
	//   deferred  - FutureTileFunctor keeps strong tile records, so computed tiles stay: book it.
	//   streaming - LazyTileFunctor holds weak refs; a released tile is recomputed, not retained.
	//   spilled   - the data lives in the cache file; RAM holds live mappings, which belong to
	//               whoever maps them, not to this completed operation.
	//   meta      - no data at all.
	// How MUCH is then decided by RetainedBytesOf, which takes the element count from the produced
	// OBJECT (GetNrFeaturesNow, a pure read of its tiled range) instead of from the unit's
	// Cardinality(GetRange()), and bounds the result by installed RAM.
	// GetCurrDataObj() (a bare m_DataObject read) rather than GetCurrRefObj(): we want THIS item's
	// object, and the latter walks to the ultimate item behind an MG_CHECK that can throw -- which
	// must not happen on a cleanup path that runs while cs_ThreadMessing is held.
	// separateResources runs inside the noexcept onEnd: a throw from the booking, which reads the OS and the
	// registry, ended the process with std::terminate and skipped the release below (RTC-12, TIC-10, A7)
	try {
		if (status == task_status::done && m_LedgerBooked && m_Estimate)
			if (auto resultItem = GetResult(); resultItem && IsDataItem(resultItem.get()))
			{
				// Book against the ULTIMATE item, not the referring one. A data object is routinely shared
				// by several items -- PhaseContainer::CalcResult assigns
				// `resItem->m_DataObject = srcUltItem->m_DataObject` outright, and reference items
				// (a := b) resolve through the same chain -- so booking per referring item counts the
				// same bytes once per referrer. Keying on the ultimate item collapses those to one
				// booking, and because MemoryLedger_Retain releases any previous booking on its key
				// first, a second referrer completing simply re-books the same entry instead of adding.
				// GetCurrUltimateItem() is noexcept and non-updating, so it is safe on this cleanup path
				// (unlike GetCurrRefObj(), whose MG_CHECK can throw while cs_ThreadMessing is held).
				auto adi = AsDataItem(resultItem.get());
				auto ult = adi->GetCurrUltimateItem();
				auto owner = (ult && IsDataItem(ult.get())) ? AsDataItem(ult.get()) : adi;

				auto dataObj = owner->GetCurrDataObj();
				auto regime = dataObj ? dataObj->GetMaterialization() : materialization::meta;

				// Tally EVERY completed result, booked or not: the skipped ones are the open question.
				TallyRegime(regime, m_Estimate->resultingMemory);

				if (regime == materialization::eager || regime == materialization::deferred)
					MemoryLedger_Retain(owner, dataObj.get(), RetainedBytesOf(owner, dataObj.get(), *m_Estimate));
				else if (regime == materialization::spilled)
					// Not zero, as it was: a spilled result's data is in a cache file, but the tiles in
					// use are mapped into RAM and those pages are as real as heap. Charge one tile's
					// volume per live mapping. This is a snapshot at completion -- mappings come and go
					// afterwards -- so it under-states a result that gets mapped more heavily later; it
					// is still strictly better than the 0 that made spilled results invisible.
					if (auto resident = dataObj->GetNrResidentTilesNow())
						MemoryLedger_Retain(owner, dataObj.get(), SpilledResidentBytes(*m_Estimate, resident));
			}
	}
	catch (...)
	{
		DBG_ReportBoundaryException("OperationContext::separateResources: retained booking");
	}

	MemoryLedger_Release(this); // the running charge is done; the retained one lives on the item; its sample report catches a refusal

	NoAllocationRegion noAllocation;
	garbage_can& releaseBin = m_ReleaseBin;
	if (!m_Suppliers.empty())
	{
		assert(status != task_status::done);
		for (const auto& supplier : m_Suppliers)
			supplier->m_Waiters.erase(this->weak_from_this()); // was m_Waiters: this context stayed a waiter of its suppliers, pinning its block and receiving their later failure

		while (!m_Suppliers.empty())
			releaseBin |= m_Suppliers.extract(m_Suppliers.begin()); // by node: moving a std::set allocates in MSVC
		assert(getStatus() != task_status::waiting_for_suppliers);
	}
	if (m_TaskFunc) 
	{
		// when done, safe_run would already have destroyed m_TaskFunc in order to remove shared ownership of suppliers before notifying waiters
		assert(status == task_status::exception || status == task_status::cancelled);
		releaseBin |= std::move(m_TaskFunc); // may contain argInterests that may release a lot upon destruction.
	}
	assert(!m_TaskFunc);
	auto resultItem = GetResult();

	if (m_ResKeeper)
		releaseBin |= std::move(m_ResKeeper); // may release interest of FuncDC, probably not a big thing, but it may release ownership of this, which therefore should have been called by a shared_ptr copy.
	assert(!m_ResKeeper);

	assert(!m_WriteLock || status == task_status::cancelled || status == task_status::exception); // all other routes go through Run_with_cleanup, which alwayws release the writeLock on completion
	releaseBin |= std::move(m_WriteLock); // #1233 P13: released with the other holders, after the section -- its owning item pointer may be a cache item's last owner

	// release the kept supplier/result holders at the final state (not at ~OperationContext): work has
	// ended, so nothing may be retained past this point, and the deferred releaseBin keeps last-owner
	// TreeItem destruction on the controlled release path outside cs_ThreadMessing.
	releaseBin |= std::move(m_ResultInterest); // m_Result keeps owning the item for GetResult()
	releaseBin |= std::move(m_KeptArgInterests);
	releaseBin |= std::move(m_KeptArgItems);
	releaseBin |= std::move(m_KeptResultUnits);
	releaseBin |= std::move(m_KeptArgUnits);

	if (m_FuncDC)
		m_FuncDC->resetOperContextImplAndStopSupplInterest(releaseBin);

	assert(!m_FuncDC);

	disconnect_waiters(releaseBin);
	return true;
}

// Attempt cancellation if no interest remains (or forced). Returns true if cancelled.
bool OperationContext::CancelIfNoInterestOrForced(bool forced)
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	if (!forced)
	{
		if (!m_Result || m_Result->GetInterestCount())
			return false;
	}

	separated_resources separated;
	{
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);
		separated = separateResources(task_status::cancelled);
	}
	dispose_garbage(std::move(separated.garbage)); // after the lock; see OnEnd
	if (separated.wasSeparated)
		after_disposal(StartOperationContextsAfterEnd);
	return true;
}

// Handle a failure coming from item; transition this context to 'exception' if needed.
bool OperationContext::HandleFail(const TreeItem* item)
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	// note that all statusses of cancelled and higher: exception or done, are final, i.e. never change again once it is set.
	auto transientStatus = getStatus();
	if (transientStatus == task_status::exception)
		return true;
	if (transientStatus >= task_status::cancelled)
		return false;

	// null item = mid-destruction result/range item: the operation cannot proceed; fall through to the
	// exception transition below (a bare 'return true' would leave the status unchanged and the caller's
	// empty return would look like success).
	if (item && !item->WasFailed(FailType::Data)) // this precheck filters out most calls without needing a lock on cs_ThreadMessing
		return false;

	RequestMainThreadOperProcessingBlocker letTheNotificationsComeAfter;

	garbage_can failWaste;
	separated_resources separated;
	{
		leveled_std_section::scoped_lock lock(cs_ThreadMessing);

		auto recheckedStatus = getStatus();
		if (recheckedStatus == task_status::exception)
			return true;
		if (recheckedStatus >= task_status::cancelled) // ignore this Fail if Context is already canceled or done.
			return false;

		{
			// #1233 P14: DoFail would release the result's supplier interest here, under cs_ThreadMessing;
			// collect it into failWaste instead, which is emptied after the section. A refused allocation
			// here still leaves this context unended, for OnException to end.
			SupplInterestWasteCollector collectWaste(failWaste);
			if (item)
				m_Result->Fail(item);
			else
				m_Result->Fail(SharedStr("supplier or result item no longer exists"), FailType::Data);
		}
		assert(m_Result->WasFailed(FailType::Data));
		separated = separateResources(task_status::exception);
		assert(!m_ResKeeper);
	}
	dispose_garbage(std::move(separated.garbage)); // after the lock; see OnEnd
	dispose_garbage(std::move(failWaste));
	if (separated.wasSeparated)
		after_disposal(StartOperationContextsAfterEnd);
	return true;
}

// Try to set a read lock for a supplier 'si'. On failure, returns the reason why the dependent
// operation must not run (#1152); cancellation propagates as task_canceled.
auto OperationContext::SetReadLock(std::vector<ItemReadLock>& locks, const TreeItem* si) -> std::expected<void, ErrMsgPtr>
{
	assert(m_PhaseNumber >= si->GetCurrPhaseNumber());

	assert(si);
	assert(si->HasInterest());

	if (!IsCalculatingOrReady(si) && !si->WasFailed())
		// #1152: was assert(IsCalculatingOrReady(si)); enforce it: an ItemReadLock on a not-ready,
		// not-failed item cannot wait for anything and has no failure to rethrow.
		return std::unexpected(std::make_shared<ErrMsg>(mySSPrintF(
			"{} is neither calculating nor ready nor failed; no read lock can be set on it"
			, si->GetFullName())));

	try {
		locks.emplace_back(si);
	}
	catch (const task_canceled&)
	{
		CancelIfNoInterestOrForced(true);
		throw;
	}
	catch (...)
	{
		HandleFail(si); // copies a real failure of si to m_Result; no-op if si isn't failed
		return std::unexpected(catchException(true));
	}
	return {};
}

// Acquire read locks for all suppliers declared in allInterests.
// #1152: returns the (possibly empty) locks on success, or the reason why the dependent
// operation must not run; an empty lock set is a valid success value, not a failure signal.
auto OperationContext::SetReadLocks(const FutureSuppliers& allInterests) -> std::expected<std::vector<ItemReadLock>, ErrMsgPtr>
{
	std::vector<ItemReadLock> locks; locks.reserve(allInterests.size());

	for (const DataController* futureSupplier : allInterests)
	{
		assert(futureSupplier);
		if (!futureSupplier)
			continue;

		auto supplierCurr = futureSupplier->GetCurr(); // can be reference to default unit
		assert(supplierCurr);
		if (!supplierCurr)
			throwTaskCanceled(); // supplier's result died between scheduling and execution; ending this task by cancellation, not by failing the DC
		auto supplierRangeItem = supplierCurr->GetCurrRangeItem();
		if (HandleFail(supplierRangeItem.get()))
		{
			if (supplierRangeItem->WasFailed())
				return std::unexpected(supplierRangeItem->GetFailReason());
			return std::unexpected(std::make_shared<ErrMsg>("the operation was already marked as failed or cancelled"));
		}

		auto lockResult = SetReadLock(locks, supplierRangeItem.get());
		if (!lockResult)
			return std::unexpected(std::move(lockResult).error());
	}
	return locks;
}

// Connect to all argument suppliers by establishing waiter/supplier links.
bool OperationContext::connectArgs(const FutureSuppliers& allArgInterests)
{
	assert(cs_ThreadMessing.IsHeldByAnyThread());

	DBG_START("OperationContext", "connectArgs", MG_DEBUG_FUNCCONTEXT);
	DBG_TRACE(("FuncDC: {}", m_FuncDC ? m_FuncDC->md_sKeyExpr : SharedStr()));

	bool connected = false;
	for (const auto& supplierInterest: allArgInterests)
	{
		if (!supplierInterest)
			continue;
		auto funcSupplier = dynamic_cast<const FuncDC*>(supplierInterest.get_ptr());
		std::shared_ptr<OperationContext> supplOperationContext;
		if (funcSupplier)
			supplOperationContext = funcSupplier->GetOperContext();
		else
		{
			auto supplierCurr = supplierInterest->GetCurr();
			if (!supplierCurr)
				throwTaskCanceled(); // dead supplier: skipping would drop the waiter ordering and let this OC run before/without it
			auto supplierRangeItem = supplierCurr->GetCurrRangeItem();
			if (!supplierRangeItem)
				throwTaskCanceled();
			supplOperationContext = GetOperationContext(supplierRangeItem.get());
		}

		if (!supplOperationContext)
			continue;

		auto status = supplOperationContext->getStatus();
		if (status < task_status::cancelled)
		{
			assert(supplOperationContext->m_PhaseNumber <= m_PhaseNumber);
			connect(this, supplOperationContext);
			connected = true;
			dbg_assert(m_Suppliers.size());
		}
	}

#if defined(MG_DEBUG)
	if(sd_ManagedContexts.find(this) == sd_ManagedContexts.end())
		sd_ManagedContexts.insert(this);
#endif

	return connected;
}

// *****************************************************************************
// Section: ScheduleCalcResult
// *****************************************************************************
//
// Schedule operator result calculation:
//  - Gather suppliers from args and m_FuncDC->m_OtherSuppliers.
//  - Manage suppl interest and read locks.
//  - Prepare a payload functor (OC_CalcResultFunc) that runs the operator
//    with strong exception and failure handling.
//  - Either inline execute or enqueue depending on parallel capability.
//
// *****************************************************************************

// Payload functor that runs on OperationContext::Run_* path.
struct OC_CalcResultFunc {
	mutable ArgRefs argRefs;
	mutable FutureSuppliers allInterests;

	void operator () (OperationContext* self, explain_context_ptr_t context) const
	{
		assert(self);
		auto funcDC = self->GetFuncDC();

		if (!funcDC)
			return;

		assert(funcDC->DoesHaveSupplInterest() || !funcDC->GetInterestCount() || context);

		assert(self->m_Status == task_status::running);
		assert(!SuspendTrigger::DidSuspend());

		// Keep the supplier args alive (owning, but WITHOUT adding interest) across RunOperator, so the
		// post-run failureProcessor() below is safe even though argRefs is moved into RunOperator and cleared.
		// TreeItem args are now Actors (std-owned via SharedTreeItem); DataController args stay intrusive
		// (DataControllerRef). Copying the InterestPtr arm would re-add interest, so hold the owners directly.
		using StatusOwner = std::variant<DataControllerRef, SharedTreeItem>;
		std::vector<StatusOwner> statusActors; statusActors.reserve(argRefs.size());
		for (const auto& argRef : argRefs)
			if (argRef.index() == 0)
				statusActors.emplace_back(std::in_place_type<DataControllerRef>, std::get<0>(argRef)); // intrusive owning copy (refcount, not interest)
			else
				statusActors.emplace_back(std::in_place_type<SharedTreeItem>, std::get<1>(argRef));     // std owning copy
		auto statusActorOf = [](const StatusOwner& so) -> const Actor*
			{
				return so.index() == 0 ? static_cast<const Actor*>(std::get<0>(so).get_ptr())
				                       : static_cast<const Actor*>(std::get<1>(so).get());
			};

		// Validate status/failure on supplier actors before and after running.
		auto failureProcessor = [&]() -> bool
			{
				// forward FR_Validate and FR_Committed failures
				for (const auto& statusActorOwner : statusActors)
				{
					const Actor* statusActor = statusActorOf(statusActorOwner);
					if (statusActor && statusActor->WasFailed())
						funcDC->Fail(statusActor);

					if (funcDC->WasFailed(FailType::Data))
						return true;
				}
				return false;
			};

		if (!failureProcessor())
		{
			// #1152: a SharedTreeItem-armed argument gets no read lock and no supplier join (only
			// FutureData args are collected into allInterests), so enforce here that any such argument
			// whose policy requires calculated data is calculating-or-ready (or failed) before the
			// operator runs; a violation would otherwise surface as a crash inside the operator
			// (e.g. on a null GetTiledRangeData()).
			if (!funcDC->m_OperatorGroup->HasDynamicArgPolicies())
			{
				arg_index argNr = 0;
				for (const auto& argRef : argRefs)
				{
					if (argRef.index() == 1 && funcDC->MustCalcArg(argNr, true, nullptr))
						if (const auto& argItem = std::get<SharedTreeItem>(argRef))
							if (auto argRangeItem = argItem->GetCurrRangeItem(); argRangeItem && !argRangeItem->WasFailed() && !IsCalculatingOrReady(argRangeItem.get()))
							{
								funcDC->Fail(mySSPrintF("argument {} of operator {}: {} is neither calculating nor ready nor failed"
									, argNr + 1, funcDC->m_OperatorGroup->GetNameID(), argRangeItem->GetFullName()), FailType::Data);
								return;
							}
					++argNr;
				}
			}

			// Acquire read locks for suppliers and stop suppl interest on the FuncDC.
			auto readLocks = self->SetReadLocks(allInterests);
			allInterests.clear();
			if (!readLocks)
			{
				// #1152: fail only the DC (TreeItemDualRef::DoFail forwards to its own cache result
				// when it has one); never the supplier item.
				funcDC->DoFailCaller(readLocks.error(), FailType::Data);
				return;
			}

			funcDC->StopSupplInterest();
			self->RunOperator(std::move(argRefs), std::move(*readLocks), context); // RunImpl() may destroy this and make m_FuncDC inaccessible // CONTEXT
			argRefs.clear();

			failureProcessor();
		}
		assert(!self->m_FuncDC || IsDataCurrCompletedAsIs(self->m_Result->GetCurrUltimateItem().get()) || self->GetResult()->WasFailed(FailType::Data) || s_OcTaskGroupIsCanceling);
	}
};

// The arguments a scheduled context will run with, while its task function still holds them (until
// the run takes it, under cs_ThreadMessing). Null for any other task function.
static const ArgRefs* GetTaskArgRefs(const task_func_type& taskFunc)
{
	assert(cs_ThreadMessing.IsHeldByAnyThread());
	auto calcResultFunc = taskFunc.target<OC_CalcResultFunc>();
	return calcResultFunc ? &calcResultFunc->argRefs : nullptr;
}

// High-level scheduling for CalcResult with arguments and optional context.
bool OperationContext::ScheduleCalcResult(ArgRefs&& argRefs, explain_context_ptr_t context)
{
	// through StartSupplInterest
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	auto funcDC = GetFuncDC();
	assert(funcDC);
	assert(GetOperator());
	assert(!SuspendTrigger::DidSuspend());

	DBG_START("OperationContext", "ScheduleCalcResult", MG_DEBUG_FUNCCONTEXT);
	DBG_TRACE(("FuncDC: {}", funcDC->md_sKeyExpr));


	OperatorContextHandle operContext(true, funcDC.get());

	TreeItemDualRef& resultHolder = *const_cast<FuncDC*>(funcDC.get_nonnull());
	assert(resultHolder);

	MG_DEBUGCODE(const TreeItem * oldItem = resultHolder.GetOld());
	MG_DEBUGCODE(auto oper = GetOperator());
	dbg_assert(oldItem);

	assert(resultHolder.IsTmp() || resultHolder->GetInterestCount());
	assert(resultHolder.GetInterestCount());
	dbg_assert(!resultHolder.IsTmp()); // DEBUG 19/03/2020

	bool doASync = GetOperator()->CanRunParallel() && resultHolder.DoesHaveSupplInterest() && !context;

	MG_CHECK(m_Result);
	m_KeptResultUnits = resultHolder.GetOwnedSnapshot();

	if (m_Result->WasFailed(FailType::Data))
	{
		OnException();
		return false;
	}

	assert(IsMetaThread());
	if (!resultHolder.DoesHaveSupplInterest())
	{
		assert(!doASync);
		Actor::UpdateLock lock(&resultHolder, actor_flag_set::AF_ChangingInterest); // DEBUG, 19-03-2020
		resultHolder.StartSupplInterest();
	}

	FutureSuppliers allArgInterests;

	allArgInterests.reserve(argRefs.size() + (funcDC ? funcDC->m_OtherSuppliers.size() : 0)); // TODO G8: count better
	for (const auto& argRef : argRefs)
		if (argRef.index() == 0)
		{
			allArgInterests.emplace_back(std::get<FutureData>(argRef));
			assert(allArgInterests.back());
		}
	if (funcDC)
		for (const auto& dcPtr : funcDC->m_OtherSuppliers)
		{
			auto otherSupplier = dcPtr->CallCalcResult();
			if (!otherSupplier)
			{
				if (dcPtr->WasFailed(FailType::Data))
				{
					resultHolder.Fail(dcPtr.get());
					break;
				}
				assert(SuspendTrigger::DidSuspend());
				break;
			}
			allArgInterests.emplace_back(otherSupplier);
		}

	task_status resultStatus = m_Status;
	if (!resultHolder.WasFailed(FailType::Data) && !SuspendTrigger::DidSuspend())
	{
		assert(funcDC);

		// Predict the cost here, where a scheduler would have to: on the meta thread, with the
		// result skeleton built and the arguments known, but before anything has been calculated.
		if (IsPerformanceLogging())
			m_Estimate = std::make_unique<PerformanceEstimationData>(EstimateOperPerformance(GetOperator(), resultHolder, argRefs));

		// #587: a storage read serialises on its manager's critical section; the operator names it
		// here, after PreCalcUpdate resolved it, so that getUniqueLicenseToRun gates this task the
		// way it gated the item-writer read (#933) and no worker blocks on the section.
		m_RequiredStorageManager = GetOperator()->GetRequiredStorageManager(resultHolder, argRefs);

		auto func = OC_CalcResultFunc{ std::move(argRefs), allArgInterests }; // TOD: move in, but keep view of ArgInterests array

		m_TaskFunc = std::move(func);
		resultStatus = Schedule(funcDC && funcDC->IsNew() ? funcDC->GetNew() : nullptr
			, allArgInterests
			, !doASync
			, context
		);

		assert(!argRefs.size()); // moved in ?

		assert(!SuspendTrigger::DidSuspend() || !doASync || !IsMultiThreaded2());

		dbg_assert(!resultHolder || resultHolder->GetDynamicObjClass()->IsDerivedFrom(oper->GetResultClass()));
		MG_DEBUGCODE(assert(resultHolder.GetOld() == oldItem));

		if (auto rhCurr = resultHolder.GetCurr(); rhCurr && rhCurr->WasFailed())
			resultHolder.Fail(rhCurr.get());
	}
	if (resultHolder.WasFailed(FailType::Data))
	{
		if (auto rhCurr = resultHolder.GetCurr())
			m_Result->Fail(rhCurr.get());
		else
			m_Result->Fail(&resultHolder); // result item gone (expired arm): propagate the holder's own failure
		assert(m_Status >= task_status::running);
		OnException();
		resultStatus = task_status::exception;
	}
	else if (SuspendTrigger::DidSuspend())
		return false;

	assert(resultStatus != task_status::suspended);

	return resultStatus != task_status::exception;
}

// What a Join asserts of a result item: ready, unless nobody wants it any more. The exemption is tested
// before the question, because CheckDataReady itself asserts that its item has interest ("or else result
// would be volatile"), and it is tested on the item that is asked, the ultimate one, which need not be the
// result whose interest the callers exempt as well.
[[maybe_unused]] static bool IsDataReadyOrWithoutInterest(const TreeItem* item)
{
	assert(item);
	return !item->GetInterestCount() || CheckDataReady(item);
}

// Enforce supplier completion or return early on suspension; used by inline path.
task_status OperationContext::JoinSupplOrSuspendTrigger()
{
	// a production wait (#1233 P2); cs_ThreadMessing (75) is taken inside
	DMS_ENTERS_ITEM(ord_level_type::ItemProductionWait, dms_exclusive_v);
	assert(!SuspendTrigger::DidSuspend());

	SupplierSet suppliers;
	{
		leveled_std_section::unique_lock lock(cs_ThreadMessing);
		suppliers = m_Suppliers;
		for (auto& oc : suppliers)
		{
			OperationContext_scheduleThis(oc.get());
			assert(oc->getStatus() >= task_status::waiting_for_suppliers);
		}
	}
	if (!suppliers.empty())
		StartOperationContexts();

	for (auto& oc: suppliers)
	{
		assert(oc);
		assert(oc->GetStatus() >= task_status::waiting_for_suppliers);

		const TreeItem* supplResult = oc->GetResult().get();
		assert(supplResult); 
		if (SuspendTrigger::DidSuspend())
			return task_status::suspended;

		task_status ocStatus = oc->Join();
		assert(ocStatus > task_status::running);
		assert(m_Status == task_status::exception || supplResult->WasFailed(FailType::Data) || !supplResult->GetInterestCount() || SuspendTrigger::DidSuspend() || IsDataReadyOrWithoutInterest(supplResult->GetCurrUltimateItem().get()));
		switch (ocStatus)
		{
		case task_status::done:
			continue;
		case task_status::suspended:
			return task_status::suspended;
		case task_status::exception:
			HandleFail(oc->GetResult().get());
			break;
		case task_status::cancelled:
			assert(m_Status == task_status::cancelled); // MUST HAVE BEEN ALL RESET AS ATOMIC OPERATION
			break;
		}
		return m_Status;
	}
	return task_status::done;
}

// Query MustCalcArg passthrough.
bool OperationContext::MustCalcArg(arg_index i, CharPtr firstArgValue) const
{
	auto funcDC = GetFuncDC();
	assert(funcDC);
	return funcDC->MustCalcArg(i, true, firstArgValue);
}

// Take and clear m_TaskFunc under lock to avoid races.
auto OperationContext_TakeTaskFunc(OperationContext* self)
{
	leveled_std_section::unique_lock lock(cs_ThreadMessing);
	auto taskFunc = std::move(self->m_TaskFunc);
	assert(!self->m_TaskFunc);
	return taskFunc;
}

// Execute payload with cancellation and exception swallowing, then release write lock.
// This part must not throw; Run_with_cleanup will handle final state.
void OperationContext::Run_with_catch(explain_context_ptr_t context) noexcept
{
	try {
		CancelableFrame frame(this);

		assert(m_Status == task_status::running);

		UpdateMarker::ChangeSourceLock tsLock(m_ActiveTimestamp, "safe_run");

		assert(m_TaskFunc);
		auto taskFunc = OperationContext_TakeTaskFunc(this);
		if (taskFunc)
			taskFunc(this, context); // run the payload functor, set by ScheduleItemWriter
		auto resultItem = GetResult();
		assert(resultItem);
		assert(!m_FuncDC || IsDataCurrCompletedAsIs(resultItem->GetCurrUltimateItem().get()) || resultItem->WasFailed(FailType::Data) || s_OcTaskGroupIsCanceling);
		if (!resultItem->Was(ProgressState::Validated))
			resultItem->SetProgress(ProgressState::Validated);
	}
	catch (const task_canceled&)
	{
		assert(getStatus() == task_status::cancelled); // clean-up was done ?
	}
	catch (...) {
		GetResult()->CatchFail(FailType::Data);
	}

	// The tail below runs on the cancelled and failed paths too, and it touches the result item, which a
	// concurrent teardown may already have taken apart. It sits AFTER the catch blocks above, so before
	// #1191 a throw here did not fail the OC -- it broke this function's noexcept promise and killed the
	// process. Guard it so the promise is true by construction. The braces matter: they put the release
	// of localWriteLock (whose whole purpose is to run before OnEnd, so Waiters can start) inside the try.
	try {
		releaseStorageLockIfHeld(); // #933: no-op on the normal path (payload adopted & released it)

		ItemWriteLock localWriteLock;
		leveled_std_section::unique_lock lock(cs_ThreadMessing);

		assert(!m_FuncDC || IsDataCurrCompletedAsIs(m_Result->GetCurrUltimateItem().get()) || s_OcTaskGroupIsCanceling || GetResult()->WasFailed(FailType::Data) || (getStatus() == task_status::cancelled));

		localWriteLock = std::move(m_WriteLock);
		assert(!m_WriteLock);
		assert(!localWriteLock || localWriteLock.GetItem() == GetResult().get());
		// writeLock release here before OnEnd allows Waiters to start
	}
	catch (...)
	{
		DBG_ReportBoundaryException("OperationContext::Run_with_catch cleanup");
	}
}

// Wrapper that runs payload and transitions to final states accordingly.
void OperationContext::Run_with_cleanup(explain_context_ptr_t context) noexcept
{
	// runs the operation and finishes it: per-item at the outermost
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	assert(!SuspendTrigger::DidSuspend());

	try {
		Run_with_catch(context);
		assert(!m_TaskFunc);

		if (GetResult()->WasFailed(FailType::Data))
			OnException(); // clean-up
		else
		{
			assert(!SuspendTrigger::DidSuspend());

			OnEnd(task_status::done); // just set status to done and clean-up
		}

		// check that clean-up was done. This includes releasing the RunCount
		assert(!m_WriteLock);
	}
	catch (...)
	{
		// What the three callers (the task_group's selfCaller, Join, StealOneTask) rely on is that this
		// returns with the OC in a terminal state. Before #1191 an escape here delivered neither: it did
		// not fail the OC and it did not return -- it terminated the process. Finalize as cancelled so
		// the phase count, the suppliers and the waiters are released, and Join's
		// `while (GetStatus() <= task_status::running)` loop ends instead of spinning.
		//
		// The trailing assert(!m_WriteLock) above stays on the normal path only: a cancelled OC is
		// allowed to still hold its write lock here (see the same condition asserted in separateResources).
		DBG_ReportBoundaryException("OperationContext::Run_with_cleanup");
		OnEnd(task_status::cancelled);
	}
}

// *****************************************************************************
// Section:     StealOneTask
// *****************************************************************************
//
// Work stealing for OperationContexts and tile tasks:
//  - First try to steal a tile task.
//  - Then try to pick an activated OperationContext from s_RadioActives and
//    acquire the unique run license.
//  - Run inline if successful.
//
// *****************************************************************************

// Find and license a single activated OperationContext to run inline.
auto FindAndLicenceOnePriorityTasks() -> OperationContextSPtr
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	std::vector<OperationContextSPtr> garbage;

	leveled_std_section::unique_lock lock(cs_ThreadMessing);

	while (!s_RadioActives.empty()) {
		auto oc = s_RadioActives.front(); 

		auto ocSPtr = oc.lock();
		if (!ocSPtr) // expired?
		{
			s_RadioActives.pop_front();
			continue;
		}

		if (s_CurrBlockedPhaseNumber && ocSPtr->m_PhaseNumber >= s_CurrBlockedPhaseNumber) // phase fence?
			return {};

		// take from the list
		s_RadioActives.pop_front();

		// try to grab the license--only one thread ever wins per OC
		if (ocSPtr->getUniqueLicenseToRun(false))
			return ocSPtr; // got it
		// otherwise, someone else is already running it; try the next one
		garbage.emplace_back(std::move(ocSPtr)); // maybe we-re the last owner and we dón't wat to destry here 
		assert(!ocSPtr);
	}
	return {};
}


// Try to steal and execute any single unit of work; returns true if did work.
bool StealOneTask()
{
	// through FindAndLicenceOnePriorityTasks and the task it runs
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	StealTasks();

	auto ocSPtr = FindAndLicenceOnePriorityTasks();
	if (!ocSPtr)
		return false; // no work to do

	ocSPtr->Run_with_cleanup({});
	return true;
}

/// <summary>
///		Wait for the task to finish.
/// </summary>
/// <param name="self">The task to wait for</param>
/// <returns>task_status of OperationContext, which is always above task_status::running, or task_status::suspended</returns>
/// 
/// \exception task_canceled
/// 
/// Join waits for the task to finish. 
/// If it is activated, it will run the task inline.
/// If it is not yet activated, it will run other tasks until it is activated.
/// If the current thread is the GUI thread, it will pop up active suppliers that are not yet running and try to run them inline.
/// If it is already running, it will wait for the task to finish, while stealing other tasks if this is not the GUI thread.
//
// Core wait function with cooperative progress (stealing and pumping).
task_status OperationContext::Join()
{
	// a production wait (#1233 P2): refused if the caller holds any global section or a TokenStr; pumps under a per-item ceiling by design
	DMS_ENTERS_ITEM(ord_level_type::ItemProductionWait, dms_exclusive_v);
	if (!IsMetaThread())
		StealTasks();

	if (!m_ActiveJoinMsgWritten)
	{
		if (auto ca = CancelableFrame::CurrActive())
		{
			if (IsActiveOrRunning(ca->getStatus()))
			{
				m_ActiveJoinMsgWritten = true;
				reportF(MsgCategory::other, SeverityTypeID::ST_MinorTrace, "OperationContext({})::Join called from Active Context {}"
					, GetResult()->GetFullName()
					, ca->GetResult()->GetFullName()
				);
			}
		}
	}
	if (IsMetaThread() && s_CurrBlockedPhaseNumber && s_CurrBlockedPhaseNumber <= m_PhaseNumber)
		throwErrorF("PhaseContainer", "Invalid Recursion, OperationContext({})::Join called from updating {} for {}"
		,	GetResult()->GetFullName()
		,	s_CurrBlockedPhaseItem->GetFullName()
		,	s_CurrPhaseContainer->GetFullName()
		);
	
	OperationContext_ScheduleThis(this, false, nullptr);


	std::weak_ptr<OperationContext> firstSupplier;

	while (GetStatus() <= task_status::running)
	{
		if (auto fs = firstSupplier.lock())
		{
			fs->Join();
			firstSupplier = {};
		}

		if (IsMetaThread() && !SuspendTrigger::BlockerBase::IsBlocked())
		{
			if (SuspendTrigger::DidSuspend())
				return task_status::suspended;
		}
		else
			if (GetStatus() == task_status::activated)
				if (TryRunningTaskInline())
					return GetStatus();

		if (IsMetaThread())
		{
			SuspendTrigger::MarkProgress();
			ProcessMainThreadOpers();
			if (SuspendTrigger::DidSuspend())
				return task_status::suspended;
		}
		StaticMtIncrementalLock<s_NrWaitingJoins> increaseTheNumberOfWaitingJoinsToAvoidWaitingForNothing;

		auto currentFinishCount = GetCurrFinishedCount();
		StartOperationContexts(); // OPTIMIZE, CONSISTENCY: Some tasks finished without calling this. Find out why and avoid wasting idle thread time; maybe all threads are waiting in a Join without new and current tasks being activated
		if (!IsMetaThread())
		{
			while (StealOneTask())
			{
				StartOperationContexts(); // OPTIMIZE, CONSISTENCY: Some tasks finished without calling this. Find out why and avoid wasting idle thread time; maybe all threads are waiting in a Join without new and current tasks being activated
				if (GetStatus() > task_status::running)
					goto exit;
			}
		}


		leveled_std_section::unique_lock lock(cs_ThreadMessing);
		if (m_Status > task_status::running)
			break;
		if (m_Status == task_status::activated)
			continue; // try to run it inline in the next iteration
		if (currentFinishCount != s_CurrFinishedCount)
			continue;
		if (m_Status == task_status::scheduled)
		{
			assert(m_Suppliers.empty()); // scheduled since the last call of RunOperations or not activated because of the low-RAM brake

			// Still scheduled after the StartOperationContexts above, so nothing is going to activate it:
			// the low-RAM brake parked it, or collectOperationContexts dropped it from its queue while its
			// result had no interest (collectTaskImpl refuses such a context and the pass erases it all
			// the same). The brake counts the context this thread is running, which waits here for this
			// one, so it held back exactly the context that would let it go on; the thread then polled
			// until the machine's RAM use dropped, which may never happen while this process holds the
			// memory. Activate it for this thread, which runs it inline in the next iteration: that adds
			// no concurrency, since the thread was going to wait anyway. A thread runs tasks inline in
			// this loop when IsBlocked(), the condition of the inline run at its top: every worker, and
			// the meta thread under a SuspendTrigger blocker, as when an IntegrityCheck or a read lock
			// waits for data. GeoDmsRun 20.27.0 hung there on the meta thread while this was for workers
			// only (#1329). Only within the phase being activated, as collectOperationContexts would do.
			if (SuspendTrigger::BlockerBase::IsBlocked() && m_PhaseNumber == s_CurrActivePhaseNumber && collectTaskImpl())
				continue;
		}
		// without suppliers, a waiter is waiting for the next pass of the scheduler to queue it (noteWaiterToSchedule)
		if (m_Status == task_status::waiting_for_suppliers && !m_Suppliers.empty())
		{
			UInt32 recursionCount = 0;
			// find first context without suppliers and wait for that one
			firstSupplier = this->weak_from_this();
			while (auto fs = firstSupplier.lock())
			{
				if (fs->m_Suppliers.empty())
					break;

				if (recursionCount++ > s_OcCount.load(std::memory_order_relaxed))
					throwErrorF("OperationContext", "Invalid Recursion detected on OperationContext({})::Join"
						, GetResult()->GetFullName()
					);

				firstSupplier = *(fs->m_Suppliers.begin());
			}
		}

		if (IsMetaThread())
		{
			if (SuspendTrigger::MustSuspend())
				return task_status::suspended;
			if (HasMainThreadTasks())
				continue; // do that first 
		}

		// or wait for conditioin that was certainly not met just after setting the thread messing lock
		WaitForTaskNotification(cv_TaskCompleted, lock.m_BaseLock);
	}
exit:
	auto status = GetStatus();
	assert(status > task_status::running);
	dbg_assert((m_Result->m_ItemLockCount < 0) || status == task_status::cancelled || status == task_status::exception || !m_Result->GetInterestCount() || !m_FuncDC || IsDataReadyOrWithoutInterest(m_Result->GetCurrUltimateItem().get()));
	return status;
}

// *****************************************************************************
// Section:     DoWorkWhileWaiting
// *****************************************************************************
//
// Cooperative waiting helper to make progress while waiting for a fence status.
// Pumps main-thread tasks, steals background work, and honors suspend triggers.
//
// *****************************************************************************

void DoWorkWhileWaiting()
{
	// a production wait (#1233 P2): pumps and steals tasks
	DMS_ENTERS_ITEM(ord_level_type::ItemProductionWait, dms_exclusive_v);
	if (!IsMetaThread())
		StealTasks();

	if (IsMetaThread())
	{
		ProcessMainThreadOpers();
		ProcessSuspendibleTasks();
		SuspendTrigger::MarkProgress();
	}

	auto currentFinishCount = GetCurrFinishedCount();

	StartOperationContexts();
	if (!IsMetaThread())
	{
		if (StealOneTask())
			return; // let caller reconsider after one tasks has been done as no explicit termination condition variable is provided
	}

	leveled_std_section::unique_lock lock(cs_ThreadMessing);

	if (currentFinishCount != s_CurrFinishedCount)
		return;

	if (IsMetaThread())
	{
		if (HasMainThreadTasks())
			return;

		if (SuspendTrigger::MustSuspend())
			return;
	}

	// wait for conditioin that was certainly not met just after setting the thread messing lock
	WaitForTaskNotification(cv_TaskCompleted, lock.m_BaseLock);
}

// *****************************************************************************
// Section:     DoWorkWhileWaitingFor
// *****************************************************************************
//
// Cooperative waiting helper to make progress while waiting for a fence status.
// Pumps main-thread tasks, steals background work, and honors suspend triggers.
//
// *****************************************************************************

void DoWorkWhileWaitingFor(std::atomic<task_status>* fenceStatus)
{
	// a production wait (#1233 P2)
	DMS_ENTERS_ITEM(ord_level_type::ItemProductionWait, dms_exclusive_v);
	assert(fenceStatus);

	if (!IsMetaThread())
		StealTasks();

	while (IsActiveOrRunning(*fenceStatus))
	{
		if (IsMetaThread())
		{
			ProcessMainThreadOpers();
			ProcessSuspendibleTasks();
			SuspendTrigger::MarkProgress();
		}

		auto currentFinishCount = GetCurrFinishedCount();

		StartOperationContexts();
		if (!IsMetaThread())
			while (IsActiveOrRunning(*fenceStatus))
			{
				if (!StealOneTask())
					break;
			}

		leveled_std_section::unique_lock lock(cs_ThreadMessing);
		if (*fenceStatus > task_status::running)
			break;

		if (currentFinishCount != s_CurrFinishedCount)
			continue;

		if (IsMetaThread() && HasMainThreadTasks())
			continue;

		if (SuspendTrigger::MustSuspend())
			return;

		// wait for conditioin that was certainly not met just after setting the thread messing lock
		WaitForTaskNotification(cv_TaskCompleted, lock.m_BaseLock);
	}
}

// *****************************************************************************
// Section:     RunOperator
// *****************************************************************************
//
// Execute the operator payload with argRefs and readLocks, converting exceptions
// into failures and managing interest/cancellation semantics.
//
// *****************************************************************************

void OperationContext::RunOperator(ArgRefs argRefs, std::vector<ItemReadLock> readLocks, explain_context_ptr_t context)
{
	SharedPtr<const FuncDC> funcDC = GetFuncDC();
	if (!funcDC || funcDC->WasFailed(FailType::Data))
		return;

	if (m_Result->WasFailed(FailType::Data))
	{
		funcDC->Fail(m_Result.get());
		return;
	}
	TreeItemDualRef& resultHolder = *const_cast<FuncDC*>(funcDC.get_nonnull());
	assert(resultHolder);
	bool actualResult = false;
	if (!CancelIfNoInterestOrForced(false))
	{
		bool newResult = false;
		if (funcDC->WasFailed(FailType::MetaInfo))
			return;

		// #1202: OUTSIDE the try. This handle is what tells the reporting code which item this
		// thread is computing, and the catch below is where the failure is reported. Declared
		// inside the try, it was destroyed by the unwinding before the handler ran, so every
		// error raised in an operator on a worker thread -- which carries no other reporting
		// context -- was logged without naming an item.
		TreeItemDualRefContextHandle reportProgressAndErr(&resultHolder);

		try {

			ASyncContinueCheck();

			auto op = funcDC->m_Operator;
			MG_CHECK(op);

			bool measure = IsPerformanceLogging();

			// Re-estimate here, where the suppliers are done and the result's domain -- its count
			// AND its tiling, hence its materialization regime -- is finally knowable. This is the
			// point an admission gate acts at, so it is the estimate worth judging.
			auto runEstimate = measure ? EstimateOperPerformance(op, resultHolder, argRefs) : PerformanceEstimationData();

			PerfTimer timer(measure);

			actualResult = op->CalcResult(resultHolder, argRefs, std::move(readLocks), context.get()); // ============== payload

			if (measure)
			{
				auto elapsedMSec = timer.ElapsedMSec();
				// hold the result and its ultimate item across the report: the result arm can be weak
				auto curr = resultHolder.GetCurr();
				auto ult = curr ? curr->GetCurrUltimateItem() : SharedTreeItem();
				const TreeItem* resultItem = ult.get();
				// op->GetGroup(), NOT GetOperGroup(): CalcResult may complete the operation and clear
				// m_FuncDC (see ScheduleCalcResult's "RunImpl() may destroy this" note), and
				// GetOperGroup() derefs that member -- which turned a SUCCESSFUL calculation into a
				// "m_Ptr != nullptr" item failure on t641, cascading into hundreds of failed items and
				// a teardown drain deadlock (SS8.1.18). `op` is a local; operators are registered
				// statically and immortal.
				ReportOperPerformance(op->GetGroup()->GetNameStr(), resultItem
					, m_Estimate ? *m_Estimate : PerformanceEstimationData()
					, runEstimate
					, elapsedMSec
					, ResolvedNrElements(resultItem)
#if defined(MG_CACHE_COLLECTDATA)
					, m_ActualAllocBytes.load(std::memory_order_relaxed)
					, m_PeakAllocBytes.load(std::memory_order_relaxed)
#endif // else: the gross=/peak= figures default to 0 and the report omits them
					);
			}

			assert(resultHolder || IsCanceled());
			assert(actualResult || SuspendTrigger::DidSuspend());
#if defined(MG_DEBUG)
			{
				// one owning snapshot of the ultimate result for the three reads below
				auto curr = resultHolder.GetCurr();
				auto ult = curr ? curr->GetCurrUltimateItem() : SharedTreeItem();
				assert(!IsDataItem(ult.get()) || AsDataItem(ult.get())->m_DataObject
					|| !actualResult
					|| CheckCalculatingOrReady(ult.get())
					|| resultHolder->WasFailed(FailType::Data)
				);
			}
#endif
			for (const auto& argRef : argRefs)
			{
				auto item = GetItem(argRef);
				if (item && item->WasFailed(FailType::Committed))
					resultHolder.Fail(item);
			}
		}
		catch (const task_canceled&)
		{
			OnEnd(task_status::cancelled);
			assert(m_Status == task_status::cancelled || m_Status == task_status::exception);
		}
		catch (...)
		{
			resultHolder.CatchFail(FailType::Data); // Now done by TreeItemDualRef::DoFail
			auto errPtr = resultHolder.GetFailReason();
			// through the funcDC this function holds, not m_FuncDC: a tile worker's CancelIfOutOfInterest or the
			// completion can reset m_FuncDC between a test of it and GetOperGroup()'s second read, the race the
			// measure branch above was fixed for (t641)
			if (funcDC->m_OperatorGroup)
				errPtr->TellExtraF("in function {}", funcDC->m_OperatorGroup->GetName());
			if (resultHolder.HasItemName())
				errPtr->TellExtraF("while calculating {}", resultHolder.GetItemNameStr()); // #795: also for an intermediate result
			HandleFail(resultHolder.GetOld()); // raw borrow of the current result item (implicit DualRef->TreeItem* conversion was removed)
		}
		assert(!resultHolder.IsNew() || resultHolder->m_LastChangeTS == resultHolder.m_LastChangeTS); // further changes in the resulting data must have caused resultHolder to invalidate, as IsNew results are passive
		if (actualResult)
		{
#if defined(MG_DEBUG)
			const TreeItem* ri = resultHolder.IsOld() ? resultHolder->GetCurrUltimateItem().get() : resultHolder.GetNew();
			assert(ri);
			assert(ri->GetIsInstantiated() || CheckCalculatingOrReady(ri) || resultHolder->WasFailed(FailType::Data));

			assert(!resultHolder.IsNew() || resultHolder->m_LastChangeTS == resultHolder.m_LastChangeTS); // further changes in the resulting data must have caused resultHolder to invalidate, as IsNew results are passive
#endif
		}
	}
}
// The context does not own its FuncDC. ~FuncDC clears m_FuncDC through CancelOperContext and
// resetOperContextImpl, under cs_ThreadMessing, but only after StopSupplInterest, which runs without
// that lock. In between, the count of the FuncDC is already 0 while m_FuncDC still points at it.
// no_zombies takes a reference only while the count is above 0 and gives an empty pointer otherwise,
// as after the reset; the plain conversion of the raw pointer took one with AdoptRef, which made this
// context an owner of a FuncDC that was being destroyed (#1437). Holding cs_ThreadMessing keeps the
// memory valid for that test: it is freed only after the reset, which needs the same lock.
auto OperationContext::GetFuncDC() const -> SharedPtr<const FuncDC>
{
	leveled_critical_section::scoped_lock octmLock(cs_ThreadMessing);
	return SharedPtr<const FuncDC>(m_FuncDC.get(), no_zombies{});
}
