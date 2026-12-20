// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "TicPCH.h"
#include "LockLevels.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// DataControllers: the calculation cache -- cache entries keyed by their
// LispRef expression, with creation, lookup and interest administration.

#include "DataController.h"

#include "act/TriggerOperator.h"
#include "act/UpdateMark.h"
#include "dbg/SeverityType.h"
#include "ser/AsString.h"
#include "utl/StrFormat.h"

#include "LispRef.h"

#include "AbstrCalculator.h"
#include "AbstrDataItem.h" // for IsDataItem/AsDataItem + GetCurrDomainUnit/GetCurrValuesUnit in KeepResultUnitsAlive
#include "AbstrUnit.h"     // complete AbstrUnit for the unit->TreeItem upcast + IsCacheItem in KeepResultUnitsAlive
#include "ItemLocks.h"
#include "LispTreeType.h"
#include "OperationContext.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>

// *****************************************************************************
//										TLispRefTreeItemMap
// *****************************************************************************


/* Historical design notes (kept for the reasoning; the mechanisms have since changed)
- Explicit supplier items
  Example: a: create and store data in external storage x; b: the result of external processing of x
- Parents
- Compound results
- Unit props
- Lookahead locks
  are future data request counts that start at a DMS_TreeItem_Update (in the pre-update phase) or
  earlier, are placed on a DataController, which passes them on to its args when it is invalid.
  After the arg has been used (after the data of this has been calculated) the count is decremented
  again; at 0 the data is flushed.
  Lookahead locks concern interest in the data, as distinct from managed actors, which concern
  interest in the up-to-dateness of the whole item state (including external storage).
- Read locks / write locks. Must be temporary (thread-local).
- Flush or store.
  Given the high cost of storing, freeing is an option when the request frequency is low or the
  calculation time not too high and the suppliers available.
  This is a difficult trade-off. For now it must be configured per item.
  All virtual items have no storage.
- Invalidation by data change, this->exprchange, supplier->exprchange, etc.
  In idle time do a state check of all up-to-date things and then update all (just) invalidated items.
*/


// *****************************************************************************
// Section:     TreeItemDualRef Implementation
// *****************************************************************************

TreeItemDualRef::TreeItemDualRef()
{}

TreeItemDualRef::~TreeItemDualRef()
{
	Clear();
	dbg_assert(!m_State.Get(DCFD_DataCounted));
}

// Walk a freshly-created cache RESULT subtree and have its cache root keep owning refs to its cache items'
// domain/values units (TreeItem::KeepUnitAlive, through the kind-1 holder), so those units (parentless cache
// results with no other owner once the operator's unit locals drop) stay alive as long as the root does, also
// when a sub-item is all that another DataController holds (#1435). Config units (IsCacheItem()==false) are
// tree-owned and skipped (owning one would re-form the config-root retain cycle); KeepUnitAlive skips the units
// of the root's own subtree, the root included, which the tree owns already.
static void CollectCacheUnitsToKeepAlive(const TreeItem* root, const TreeItem* item, DcRef& dc)
{
	if (IsDataItem(item))
	{
		const AbstrDataItem* adi = AsDataItem(item);
		if (auto du = adi->GetCurrDomainUnit())
			if (const TreeItem* dut = du.get(); dut != root && dut->IsCacheItem())
				dc.keepAlive(du);
		if (auto vu = adi->GetCurrValuesUnit())
			if (const TreeItem* vut = vu.get(); vut != root && vut->IsCacheItem())
				dc.keepAlive(vu);
	}
	for (const TreeItem* sub = item->_GetFirstSubItem(); sub; sub = sub->GetNextItem())
		CollectCacheUnitsToKeepAlive(root, sub, dc);
}

void TreeItemDualRef::KeepResultUnitsAlive(const TreeItem* root)
{
	CollectCacheUnitsToKeepAlive(root, root, m_Data);
}

// Called from FuncDC_CreateResult right after the operator finished building the result subtree: walk the
// (now complete) cache result and have its root own its cache items' domain/value units, which are still
// alive at this point (they are sub-items of the cache root, or held by the operator's args).
void TreeItemDualRef::CaptureResultUnits()
{
	if (m_Data.kind() == 1)
		if (auto root = m_Data.get())
			KeepResultUnitsAlive(root.get());
}

void TreeItemDualRef::Set(const TreeItem* ti, bool isNew)
{
	assert(ti);
	if (m_Data.get().get() != ti)
	{
		assert(IsMetaThread());
		assert(!m_State.Get(DCF_IsOld|DCF_IsTmp));

		if (isNew)
		{
			if (ti) const_cast<TreeItem*>(ti)->SetIsCacheItem();
			assert(!m_State.Get(DCF_IsOld));
		}
		else
			m_State.Set(DCF_IsOld);


		// Ownership policy (doc/development/std-ptr-migration-plan.md §4, DcRef arms):
		//  - isNew                 -> arm 1 std::shared_ptr<TreeItem>       (DualRef is the primary owner)
		//  - isOld borrowing CACHE -> arm 2 std::shared_ptr<const TreeItem> (co-own; transient cache result)
		//  - isOld borrowing CONFIG-> arm 3 std::weak_ptr<const TreeItem>   (tree owns it; owning here = the
		//    config-root retain cycle / teardown leak -- so keep it NON-owning and .lock()-checked)
		auto setArm = [&]() // std co-ownership via shared_from_this/weak_from_this (ti is a make_shared'd TreeItem)
		{
			if (isNew)
			{
				DcRef::NewResult nr;
				nr.m_Root = std::static_pointer_cast<TreeItem>(const_cast<TreeItem*>(ti)->shared_from_this()); // the cache root result
				m_Data.m_Holder = std::move(nr);
				// The cache result's domain/values units are kept alive by the cache root (#1435): each UnitCreator
				// site calls resultHolder.KeepAlive(v) on the unit it makes (else it is ownerless -- stored only
				// weakly as m_DomainUnit/m_ValuesUnit), and FuncDC_CreateResult calls CaptureResultUnits() for the rest.
				// (Non-FuncDC NumbDC/StringDC param results have void/default units owned statically by the unit class.)
			}
			else if (ti->IsCacheItem())
			{
				DcRef::OldCacheSubItem o;
				const TreeItem* root = ti;
				while (auto p = root->GetTreeParent()) root = p.get(); // walk up to the cache root
				o.m_Root = root->shared_from_this();
				o.m_SubItem = ti;
				m_Data.m_Holder = std::move(o);
			}
			else
				m_Data.m_Holder = std::weak_ptr<const TreeItem>(ti->weak_from_this());
		};

		if (auto x = GetInterestPtrOrNull())
		{
			if (m_Data)
				dispose_garbage(DecDataInterestCount());
			m_Data.clear();

			try {
				// StopInterest cannot be asynchronysly be called now as x also holds interest
				setArm();
				IncDataInterestCount();
				assert(GetInterestCount());
			}
			catch (...)
			{
				m_Data.clear();
				throw;
			}
		}
		else
		{
			// IncInterest can only be called in MetaThread no interest can be gained or lost as it is already zero
			setArm();
			assert(!GetInterestCount());
		}
	}
	assert(!ti || GetOld() == ti);
}

void TreeItemDualRef::SetNew(TreeItem* newTI)
{
	Set(newTI, true);
}

void TreeItemDualRef::SetOld(const TreeItem* oldTI)
{
	Set(oldTI, false);
}

void TreeItemDualRef::SetTmp(TreeItem* res)
{
	assert(res);
	if (!m_Data)
	{
		assert(!m_State.Get(DCF_IsOld|DCF_IsTmp));
		m_Data.m_Holder = std::weak_ptr<TreeItem>(res->weak_from_this()); // tmp: non-owning borrow (doc §4 arm 4); the calling site keeps res alive
		m_State.Set(DCF_IsTmp);
	}
	assert(GetNew() == res);
}

void TreeItemDualRef::Clear()
{
	auto curr = m_Data.get(); // locks the weak arms; null if already expired
	if (curr)
	{
		if (!m_State.Get(DCF_IsTmp))
		{
			if (GetInterestCount())
				dispose_garbage(DecDataInterestCount());
			if (!m_State.Get(DCF_IsOld))
				const_cast<TreeItem*>(curr.get())->EnableAutoDelete();
		}
	}
	m_Data.clear();       // release the variant arm (owning arms may destroy the result here)
	m_State.Clear(DCF_IsOld|DCF_IsTmp);
}

void TreeItemDualRef::DoInvalidate() const
{
	const_cast<TreeItemDualRef*>(this)->Clear();
	dms_assert(!m_Data); // dropped by Clear!
	Actor::DoInvalidate();
}

bool TreeItemDualRef::DoFail(ErrMsgPtr msg, FailType ft) const
{
	if (!Actor::DoFail(msg, ft))
		return false;
	if (IsNew())
		GetNew()->DoFailCaller(msg, ft);
	return true;
}


void TreeItemDualRef::IncDataInterestCount() const
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	assert(IsMetaThread());
	assert(m_Data);
	dbg_assert(!m_State.Get(DCFD_DataCounted));
	if (auto curr = m_Data.get()) // weak arms can have expired; skipped Inc is balanced by the skipped Dec on the same dead item
		curr->IncInterestCount();
	MG_DEBUGCODE( m_State.Set(DCFD_DataCounted));
}

garbage_can TreeItemDualRef::DecDataInterestCount() const
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	dbg_assert( m_State.Get(DCFD_DataCounted));
	garbage_can result;
	if (auto curr = m_Data.get())
		result = curr->DecInterestCount();
	MG_DEBUGCODE( m_State.Clear(DCFD_DataCounted));

	return result;
}

void TreeItemDualRef::StartInterest() const
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	dms_assert(!GetInterestCount());
	Actor::StartInterest();

	if (m_Data && !IsTmp())
	try {
		IncDataInterestCount();
	}
	catch (...)
	{
		Actor::StopInterest();
		throw;
	}
}

garbage_can TreeItemDualRef::StopInterest() const noexcept
{
	DMS_ENTERS_ITEM(ord_level_type::ItemRegister, dms_exclusive_v);
	garbage_can garbage;
	if (m_Data && !IsTmp())
		garbage |= DecDataInterestCount();
	garbage |= Actor::StopInterest();
	return garbage;
}

// *****************************************************************************

static thread_local const TreeItemDualRef* s_CurrTreeItemDualRef = nullptr;

TreeItemDualRefContextHandle::TreeItemDualRefContextHandle(const TreeItemDualRef * currRef)
	: ObjectContextHandle(currRef)
	, m_PrevRef(s_CurrTreeItemDualRef)
{
	s_CurrTreeItemDualRef = currRef;
}

TreeItemDualRefContextHandle::~TreeItemDualRefContextHandle()
{
	s_CurrTreeItemDualRef = m_PrevRef;
}

bool TreeItemDualRefContextHandle::HasBackRef()
{
	return s_CurrTreeItemDualRef && s_CurrTreeItemDualRef->HasBackRef();
}

auto TreeItemDualRefContextHandle::GetBackRefStr() ->SharedStr
{
	assert(s_CurrTreeItemDualRef);
	return s_CurrTreeItemDualRef->GetBackRefStr();
}


bool TreeItemDualRefContextHandle::HasItemName()
{
	return s_CurrTreeItemDualRef && s_CurrTreeItemDualRef->HasItemName();
}

auto TreeItemDualRefContextHandle::GetItemNameStr() ->SharedStr
{
	assert(s_CurrTreeItemDualRef);
	return s_CurrTreeItemDualRef->GetItemNameStr();
}

void TreeItemDualRefContextHandle::GenerateDescription()
{
	if (HasItemName())
		SetText(mySSPrintF("while processing result for {}", GetItemNameStr().c_str()));
}

/********** DataControllerContextHandle **********/

void DataControllerContextHandle::GenerateDescription()
{
	SetText(
		mySSPrintF("Called from the DataController for (in sLisp): {}",
			AsString(m_DC->GetLispRef()).c_str()
		)
	);
}
// *****************************************************************************
// Section:     DataController Factory
// *****************************************************************************

#include "MoreDataControllers.h"
#include "LispList.h"

namespace {

	DataControllerRef CreateDC(LispPtr keyExpr)
	{

#if defined(MG_DEBUG_LISP_TREE)
		reportD(SeverityTypeID::ST_MinorTrace, "===CreateDC===");
		reportD(SeverityTypeID::ST_MinorTrace, AsString(keyExpr).c_str());
		dms_assert(IsExpr(keyExpr));
#endif
		assert(!keyExpr.EndP());
		MG_CHECK(!keyExpr.EndP());

		if (keyExpr.IsList())
		{
			LispPtr head = keyExpr.Left();

			assert(head.IsSymb());

			if (head.GetSymbID() == token::sourceDescr)
			{
				head = keyExpr.Right().Left();
#if defined(MG_DEBUG_LISP_TREE)
				reportF(SeverityTypeID::ST_MinorTrace, "head={}", AsString(head).c_str());
#endif
				assert(head.IsSymb());

				// Is it obvious that keyExpr describes the item that will be found as head.GetSymbID() ? 
				// Yes it is: only expressions that have been generated from the current config get evaluated.
				// The sourceDescr head is passive: it identifies an item without describing a calculation.
				// It once also matched entries in the CalcCache, which was retired with the 8.0 series;
				// within a session it still keys the SymbDC.
				return MakeSharedForNewlyCreatedObject(new SymbDC(keyExpr, head.GetSymbID()));
			}
			const AbstrOperGroup* og = AbstrOperGroup::FindName(head->GetSymbID());
			assert(og->MustCacheResult());
			return MakeSharedForNewlyCreatedObject(new FuncDC(keyExpr, og));
		}
		else if (keyExpr.IsSymb())
			return MakeSharedForNewlyCreatedObject(new SymbDC(keyExpr, keyExpr.GetSymbID()));
		else if (keyExpr.IsStrn())
			return MakeSharedForNewlyCreatedObject(new StringDC(keyExpr));
		else if (keyExpr.IsNumb())
		{
			assert(keyExpr.IsNumb());
			return MakeSharedForNewlyCreatedObject(new NumbDC(keyExpr));
		}
		else
		{
			assert(keyExpr.IsUI64());
			return MakeSharedForNewlyCreatedObject(new UI64DC(keyExpr));
		}
	}
}	// anonymous namespace

// *****************************************************************************
// auxiliary contructs
// *****************************************************************************

/********** DataControllerMap **********/

using DataControllerMap = std::map<DataController::DataControllerKey, const DataController*>;

static DataControllerMap s_DcMap;
static std::mutex sd_DataControllerMapCriticalSection;
static std::condition_variable sd_DataControllerMapCriticalSectionWasRevisited;

// *****************************************************************************
// Section:     DataController Implementation
// *****************************************************************************

DataController::DataController(LispPtr keyExpr)
	:	m_Key(keyExpr)
#if defined(MG_DEBUG_DCDATA)
	,	md_sKeyExpr(AsFLispSharedStr(keyExpr, FormattingFlags::ThousandSeparator))
#endif
{}

// The key this thread is destroying, if any (#1233 P4). A lookup that finds an expired weak entry
// waits for the destructor below to erase it; if that lookup is reached from within the very
// destruction it is waiting for, the thread waits for its own stack to unwind. The map is keyed
// per thread and nested destructions are possible, so this is a small stack rather than one slot.
THREAD_LOCAL std::vector<const DataController::DataControllerKey*> td_KeysBeingDestructed;

struct DestructionScope
{
	DestructionScope(const DataController::DataControllerKey& key) { td_KeysBeingDestructed.push_back(&key); }
	~DestructionScope() { td_KeysBeingDestructed.pop_back(); }
};

static bool IsBeingDestructedByThisThread(const DataController::DataControllerKey& key)
{
	for (auto keyPtr : td_KeysBeingDestructed)
		if (*keyPtr == key)
			return true;
	return false;
}

DataController::~DataController()
{
	dms_assert(GetInterestCount() == 0);
	dms_assert(!IsNew() || m_Data.get()->GetInterestCount() == 0 || (m_Data.use_count() > 1)); // std owner-count replaces intrusive GetRefCount

	DestructionScope markThisKey(m_Key);

	std::lock_guard dcLock(sd_DataControllerMapCriticalSection);

	s_DcMap.erase(m_Key);

	sd_DataControllerMapCriticalSectionWasRevisited.notify_all();
}

DataControllerRef
GetDataControllerImpl(LispPtr keyExpr, bool mayCreate)
{
	MG_CHECK(IsMetaThread() || !mayCreate);

	if (keyExpr.EndP())
		return {};

	{
		auto dcLock = std::unique_lock(sd_DataControllerMapCriticalSection);

		while (true) {
			auto dcPtrLoc = s_DcMap.lower_bound(keyExpr);
			if (dcPtrLoc == s_DcMap.end() || dcPtrLoc->first != keyExpr)
				break;
			auto result = MakeSharedFromWeakPtrInsideSync(dcPtrLoc->second);;
			if (result)
				return result;
			if (!mayCreate)
				return {};

			// #1233 (P4): the entry is expired, so we wait for ~DataController to erase it. That
			// only terminates while the destructor is on ANOTHER stack. Reached from within that
			// same destruction -- which is what the cache-unit teardown hang fixed by the DcRef
			// KeepAlive change was -- this waits for our own stack to unwind, and the untimed wait
			// made it a silent park. Say so instead.
			if (IsBeingDestructedByThisThread(keyExpr))
				throwErrorF("DataController", "invalid recursion: the DataController for {} is being"
					" destructed by this thread, so waiting for it to leave the map would wait for"
					" this call to return"
				,	AsFLispSharedStr(keyExpr, FormattingFlags::None)
				);

			// Timed, and it says what it is waiting for: a notify that is somehow missed, or a
			// destructor that never runs, now surfaces as a slow report rather than a 0% CPU hang.
			if (sd_DataControllerMapCriticalSectionWasRevisited.wait_for(dcLock, std::chrono::seconds(30))
				== std::cv_status::timeout)
				reportF(MsgCategory::other, SeverityTypeID::ST_Warning
				,	"waiting for the expired DataController for {} to be removed from the map"
				,	AsFLispSharedStr(keyExpr, FormattingFlags::None)
				);
		}
		if (!mayCreate)
			return {};
	}
	// Only the meta thread creates, and keyExpr cannot be self-referential, so no other entry for keyExpr
	// can appear before the insert below. Other entries can go: ~DataController erases its own from any
	// thread. That is why the insert takes no hint from the lower_bound above, which may by then point
	// at an erased neighbour.
#if defined(MG_DEBUG_LISP_TREE)
	reportD(SeverityTypeID::ST_MinorTrace, "===GetDataController===");
	reportD(SeverityTypeID::ST_MinorTrace, AsString(keyExpr).c_str());
#endif
	assert(!keyExpr.EndP()); // entry condition
	assert(mayCreate);
	assert(IsMetaThread());

	auto dcRef = CreateDC(keyExpr);
	assert(dcRef->GetLispRef() == keyExpr);

	std::lock_guard scopedcLock(sd_DataControllerMapCriticalSection);
	s_DcMap.insert(DataControllerMap::value_type(keyExpr, dcRef.get()));
	return dcRef;
}

DataControllerRef GetOrCreateDataController(LispPtr keyExpr)
{
	return GetDataControllerImpl(keyExpr, true);
}

DataControllerRef GetExistingDataController(LispPtr keyExpr)
{
	return GetDataControllerImpl(keyExpr, false);
}

/********** KeptData (#1364) **********/

struct KeptData
{
	std::vector<FutureData>            m_Holds;   // the interest that is kept
	std::vector<const DataController*> m_Pending; // the DataControllers whose request releases m_Holds, while it is not released; guarded by KeptDataRegistry::section
	~KeptData();
};

namespace {
	// which KeptData waits for a request for the data of a DataController. A DataController is in it
	// only while it is pending for a KeptData that is alive, which holds interest in it, so the
	// pointers stay valid. Allocated once and never destroyed, so that a calculator destroyed during
	// static destruction can still unregister (a static destructor may release, never work)
	struct KeptDataRegistry
	{
		std::mutex section;
		std::multimap<const DataController*, KeptData*> waiting;
		std::atomic<SizeT> nrWaiting = 0; // waiting.size(), read without the lock by ReleaseKeptDataOnAsk
	};
	KeptDataRegistry& GetKeptDataRegistry()
	{
		static auto* registry = new KeptDataRegistry;
		return *registry;
	}

	// removes every entry of kept from the registry; called with its section locked
	void UnregisterKeptData(KeptDataRegistry& reg, KeptData* kept)
	{
		for (auto dc : kept->m_Pending)
		{
			auto range = reg.waiting.equal_range(dc);
			for (auto i = range.first; i != range.second; )
				if (i->second == kept)
					i = reg.waiting.erase(i);
				else
					++i;
		}
		kept->m_Pending.clear();
		reg.nrWaiting = reg.waiting.size();
	}

	// the CallCalcResult calls on the stack of this thread, and the interest that their requests
	// released, which is dropped when the outermost one ends
	thread_local UInt32 t_KeptDataRequestDepth = 0;
	thread_local std::vector<FutureData> t_KeptDataReleasedAtEnd;
}

KeptData::~KeptData()
{
	auto& reg = GetKeptDataRegistry();
	std::lock_guard lock(reg.section);
	UnregisterKeptData(reg, this);
	// m_Holds is released after this body, outside the lock
}

KeptDataRequestScope::KeptDataRequestScope() noexcept
{
	++t_KeptDataRequestDepth;
}

KeptDataRequestScope::~KeptDataRequestScope()
{
	assert(t_KeptDataRequestDepth);
	if (--t_KeptDataRequestDepth)
		return;
	if (t_KeptDataReleasedAtEnd.empty())
		return;
	auto released = std::move(t_KeptDataReleasedAtEnd); // dropping the interest may start a new request, which then finds an empty list
	t_KeptDataReleasedAtEnd.clear();
}

void KeptDataRequestState::MoveFromThisThread() noexcept
{
	depth = std::exchange(t_KeptDataRequestDepth, 0);
	released = std::move(t_KeptDataReleasedAtEnd);
	t_KeptDataReleasedAtEnd.clear();
}

void KeptDataRequestState::MoveToThisThread() noexcept
{
	assert(!t_KeptDataRequestDepth && t_KeptDataReleasedAtEnd.empty());
	t_KeptDataRequestDepth = std::exchange(depth, 0);
	t_KeptDataReleasedAtEnd = std::move(released);
	released.clear();
}

void ReleaseAllKeptData() noexcept
{
	auto& reg = GetKeptDataRegistry();
	std::vector<FutureData> released; // destroyed after the lock is released
	{
		std::lock_guard lock(reg.section);
		for (auto& entry : reg.waiting)
		{
			KeptData* kept = entry.second;
			std::move(kept->m_Holds.begin(), kept->m_Holds.end(), std::back_inserter(released));
			kept->m_Holds.clear();
			kept->m_Pending.clear();
		}
		reg.waiting.clear();
		reg.nrWaiting = 0;
	}
}

auto KeepDataUntilAsked(std::vector<FutureData> holds, std::vector<const DataController*> releasedWhenAsked) -> std::shared_ptr<KeptData>
{
	std::sort(releasedWhenAsked.begin(), releasedWhenAsked.end());
	releasedWhenAsked.erase(std::unique(releasedWhenAsked.begin(), releasedWhenAsked.end()), releasedWhenAsked.end());
	std::erase(releasedWhenAsked, nullptr);
	if (releasedWhenAsked.empty() || holds.empty())
		return {};

	auto result = std::make_shared<KeptData>();
	result->m_Holds = std::move(holds);
	auto& reg = GetKeptDataRegistry();
	std::lock_guard lock(reg.section);
	result->m_Pending = std::move(releasedWhenAsked);
	for (auto dc : result->m_Pending)
		reg.waiting.emplace(dc, result.get());
	reg.nrWaiting = reg.waiting.size();
	return result;
}

void ReleaseKeptDataOnAsk(const DataController* dc)
{
	auto& reg = GetKeptDataRegistry();
	if (!reg.nrWaiting.load(std::memory_order_relaxed))
		return; // the usual case: nothing is kept

	std::vector<FutureData> released; // dropped after the lock is released: dropping interest frees data and may destroy DataControllers
	{
		std::lock_guard lock(reg.section);
		auto range = reg.waiting.equal_range(dc);
		if (range.first == range.second)
			return;
		std::vector<KeptData*> keepers;
		for (auto i = range.first; i != range.second; ++i)
			keepers.push_back(i->second);
		for (auto kept : keepers)
		{
			UnregisterKeptData(reg, kept);
			std::move(kept->m_Holds.begin(), kept->m_Holds.end(), std::back_inserter(released));
			kept->m_Holds.clear();
		}
	}
	// a calculation of the same request may still have to take interest in what is released here,
	// such as the state before the final one, which the sub-item of a unit state is calculated from
	// after the unit itself was asked for; so a request keeps it until its outermost CallCalcResult ends
	if (t_KeptDataRequestDepth)
		std::move(released.begin(), released.end(), std::back_inserter(t_KeptDataReleasedAtEnd));
}

#include "DataLocks.h"

auto DataController::CallCalcResult(std::shared_ptr<Explain::Context> context) const -> FutureData
{
	KeptDataRequestScope keptDataRequest; // #1364: kept data that this request releases is let go when the outermost request ends
	FutureData resultHolder(DataControllerRef(this));
	assert(GetInterestCount());
	assert(!SuspendTrigger::DidSuspend());

	MakeResult();
	assert(!SuspendTrigger::DidSuspend());

	auto resultItem = this->GetCurr(); // owning snapshot: keeps the item and its mc_DC alive through the nested call
	if (resultItem && resultItem->mc_DC)
	{
		resultHolder = resultItem->mc_DC->CallCalcResult(context);
		assert(!SuspendTrigger::DidSuspend());

	}

	assert(resultHolder);
	if (resultHolder)
		ReleaseKeptDataOnAsk(this); // #1364
	return resultHolder;
}

auto DataController::CalcResultWithValuesUnits() const -> FutureData // TODO G8: fold into CalcResult; 3 callers (MetaFuncApply, MoreDataControllers, shv/Theme)
{
	dms_assert(IsMetaThread());

	if (WasFailed(FailType::Data))
		return nullptr;

	auto result = CallCalcResult();
	if (!result)
	{
		dms_assert(WasFailed(FailType::Data) || SuspendTrigger::DidSuspend());
		return nullptr;
	}
	assert(!WasFailed(FailType::MetaInfo));
	return result;
}

FutureData DataController::CalcCertainResult()  const
{
	SuspendTrigger::SilentBlocker lock("DataController::CalcCertainResult()");
	return CallCalcResult();
}

SharedStr DataController::GetSourceName() const
{
	auto keyStr = AsFLispSharedStr(m_Key, FormattingFlags::None);
	return mySSPrintF("{}: {}"
		,	keyStr.c_str()
		,	GetClsName().c_str()
	);
}

const Class* DataController::GetResultCls () const
{
	SuspendTrigger::FencedBlocker block("DataController::GetResultCls()");

	auto result = MakeResult();
	if (WasFailed(FailType::MetaInfo))
		ThrowFail();
	dms_assert(result);
	return result->GetDynamicObjClass();
}

ActorVisitState DataController::DoUpdate()
{
	return AVS_Ready;
}

bool DataController::IsCalculating() const
{
	auto curr = GetCurr();
	if (!curr)
		return false;
	auto rangeItem = curr->GetCurrRangeItem();
	return rangeItem && ::IsCalculating(rangeItem.get());
}

void DataController::DoInvalidate () const
{
	TreeItemDualRef::DoInvalidate();

	dms_assert(DoesHaveSupplInterest() || !GetInterestCount());
}

#include "mci/Class.h"

IMPL_RTTI_CLASS(DataController);
