// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "RtcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

// Small satellites of the Actor update mechanism, merged (2026-08):
// garbage_can, ActorEnums (flag_set accessors), Waiter, ActorSet.

// ==== garbage_can ====

#include "act/garbage_can.h"
#include <utility>

void garbage_can::clear() noexcept {
    // in the order in which the types were first added; a destructor may not add to the can it is in
    for (auto& bin : bins) {
        if (bin.destroy) {
            bin.destroy(reinterpret_cast<std::byte*>(bin.storage.data()), bin.count);
        }
        bin.count = 0;
    }
    bins.clear();
}

void garbage_can::merge_from(garbage_can&& other)
{
    for (auto& other_bin : other.bins) {
        if (!other_bin.count)
            continue; // only reserved room, which stays with other and goes when other.bins is cleared
        auto bin = find_bin(*other_bin.type);
        if (!bin) {
            bins.emplace_back(std::move(other_bin));
            continue;
        }
        if (!bin->count && bin->storage.capacity() < other_bin.storage.size()) {
            other_bin.reserved += bin->reserved;
            *bin = std::move(other_bin);
            continue;
        }

        assert(bin->stride == other_bin.stride);

        bin->ensure_capacity(bin->count + other_bin.count + bin->reserved);

        std::byte* src = reinterpret_cast<std::byte*>(other_bin.storage.data());
        std::byte* dst = reinterpret_cast<std::byte*>(bin->storage.data()) + bin->count * bin->stride;

        // by move constructor, not memmove: see garbage_can::TypeBin::relocate
        assert(bin->relocate);
        bin->relocate(src, dst, other_bin.count);

        bin->count += other_bin.count;
        other_bin.count = 0;
    }

    other.bins.clear();
}

// ==== dispose_garbage ====

// The worklist of the outermost dispose_garbage on this thread, and what waits for it to be empty.
static thread_local std::vector<garbage_can>* td_DisposalWorklist = nullptr;
static thread_local void (*td_AfterDisposal)() noexcept = nullptr;

void dispose_garbage(garbage_can&& can) noexcept
{
    if (can.empty())
        return;

    if (td_DisposalWorklist)
    {
        try {
            td_DisposalWorklist->emplace_back(std::move(can)); // leaves can as it was when it throws
            return;
        }
        catch (...) {}
        can.clear(); // no room on the worklist: in place, nested as before
        return;
    }

    std::vector<garbage_can> worklist;
    td_DisposalWorklist = &worklist;
    can.clear();
    while (!worklist.empty())
    {
        // out of the worklist before it is emptied: its destructors add to the worklist, which may move it
        garbage_can next = std::move(worklist.back());
        worklist.pop_back();
        next.clear();
    }
    td_DisposalWorklist = nullptr;

    // outside the disposal: what func disposes of has an outermost dispose_garbage of its own
    while (auto func = std::exchange(td_AfterDisposal, nullptr))
        func();
}

void after_disposal(void (*func)() noexcept) noexcept
{
    assert(func);
    if (td_DisposalWorklist && (!td_AfterDisposal || td_AfterDisposal == func))
    {
        td_AfterDisposal = func;
        return;
    }
    func();
}



// ==== ActorEnums ====

#include "act/ActorEnums.h"

//----------------------------------------------------------------------
// struct flag_set
//----------------------------------------------------------------------

UInt32 flag_set::GetBits(UInt32 sf) const
{
	return m_DW & sf;
}

void flag_set::Set(UInt32 sf)
{
	m_DW |= sf;
}

void flag_set::SetBits(UInt32 sf, UInt32 values)
{
	assert(!(values & ~sf));

	UInt32 oldDW = m_DW;
	while (!m_DW.compare_exchange_weak(oldDW, (oldDW & ~sf) | values))
	{}
}

void flag_set::Clear(UInt32 sf) 
{
	m_DW &= ~sf;
}

void flag_set::Toggle (UInt32 sf) 
{ 
	m_DW ^= sf;
}

RTC_CALL CharPtr FailStateName(FailType fs)
{
	switch (fs)
	{
	case FailType::None: return "None";
	case FailType::Determine: return "DetermineState Failed";
	case FailType::MetaInfo: return "MetaInfo Failed";
	case FailType::Data: return "Primary Data Derivation Failed";
	case FailType::Validate: return "Validation (Integrity Check) Failed";
	case FailType::Committed: return "Committing Data (writing to storage) Failed";
	}
	return "unrecognized";
}



// ==== Waiter ====

#include "act/Waiter.h"

#include <set>
#include <tuple>

#include <assert.h>
#include "act/MainThread.h"

using callback_record = std::tuple< wating_event_callback, wating_event_callback, void* >;

static std::atomic<UInt32> s_WaiterCount = 0;
static std::set<callback_record> s_WaitingCallbacks;


//----------------------------------------------------------------------
// config section
//----------------------------------------------------------------------

static bool g_BusyMode;

bool IsBusy()
{
	return g_BusyMode;
}

void SetBusy(bool v)
{
	g_BusyMode = v;
}

void Waiter::start(AbstrMsgGenerator* ach)
{
	assert(IsMetaThread());
	if (m_is_counted)
		return;
	m_is_counted = true;
	m_ContextGenerator = ach;

	if (s_WaiterCount++)
		return;

	SetBusy(true);
	for (const auto& we : s_WaitingCallbacks)
		if (std::get<0>(we))
			std::get<0>(we)(std::get<2>(we), m_ContextGenerator);

}

void Waiter::end()
{
	assert(IsMetaThread());
	if (!m_is_counted)
		return;
	m_is_counted = false;

	if (--s_WaiterCount)
		return;

	for (const auto& we : s_WaitingCallbacks)
	{
		auto onEndWaitingFunc = std::get<1>(we);
		if (!onEndWaitingFunc)
			continue;
		auto clientHandle = std::get<2>(we);
		onEndWaitingFunc(clientHandle, m_ContextGenerator);
	}
	SetBusy(false);
}

bool Waiter::IsWaiting()
{
	return s_WaiterCount;
}


void register_overlapping_periods_callback(wating_event_callback starting, wating_event_callback ending, void* clientHandle)
{
	assert(IsMetaThread());
	s_WaitingCallbacks.insert(callback_record( starting, ending, clientHandle ));
}

void unregister_overlapping_periods_callback(wating_event_callback starting, wating_event_callback ending, void* clientHandle)
{
	assert(IsMetaThread());
	s_WaitingCallbacks.erase(callback_record(starting, ending, clientHandle));
}



// ==== ActorSet ====

#include "act/ActorSet.h"

#if defined(MG_DEBUG_UPDATESOURCE)

#include "act/Actor.h"
#include "act/ActorVisitor.h"
#include "act/UpdateMark.h"
#include "dbg/SeverityType.h"
#include "set/VectorFunc.h"

#include <algorithm>

// *****************************************************************************
// Section:     ActorSet helper funcs for SupplInclusionTester
// *****************************************************************************

class ActorSetType : public std::set<const Actor*>  {};

static void storeAllSuppliers(const Actor* self, SupplierVisitFlags svf, ActorSetType& itemSet)
{
	VisitSupplProcImpl(self, svf, 
		[&] (const Actor* supplier)
		{
			if (supplier->IsPassor())
				return;
			ActorSetType::iterator i = itemSet.lower_bound(supplier);
			if (i == itemSet.end() || (*i) != supplier)
			{
				dms_assert(supplier->m_LastGetStateTS >= UpdateMarker::LastTS() );
				itemSet.insert(i, supplier);
				storeAllSuppliers(supplier, svf, itemSet);
			}
		}
	);
}

static void GetCompleteSupplierSet(const Actor* self, SupplierVisitFlags svf, ActorVectorType& buffer)
{
	ActorSetType supplSet;
	dms_assert(self->m_LastGetStateTS >= UpdateMarker::LastTS() );
	supplSet.insert(self);
	storeAllSuppliers(self, svf, supplSet);
	set2vector(supplSet, buffer);
}

// *****************************************************************************
// Section:     MG_DEBUG_UPDATESOURCE
// *****************************************************************************

static SupplInclusionTester* s_Active = 0;

SupplInclusionTester::SupplInclusionTester(const Actor* actor): m_Prev(s_Active)
{
	GetCompleteSupplierSet(actor, *this);
	if (s_Active)
	{
		// report suppliers that were not included in s_Active
		ActorVectorType::const_iterator
			f1 = s_Active->begin(), f2 = begin(),
			l1 = s_Active->end  (), l2 = end();
		while (true)
		{
			if (f2 == l2)
				break;
			if (f1==l1 || *f2 < *f1)
			{
				reportD(ST_MajorTrace, "Intransitive supplier: ", (*f2)->GetSourceName().c_str());
				MG_CHECK2(false, "intransitive supplier order: a visited supplier is not in the active set (reported above)");
				++f2;
			}
			else if (*f1< *f2)
				++f1;
			else
			{	// advance both
				++f1;
				++f2;
			}
		}
		dms_assert(std::includes(s_Active->begin(), s_Active->end(), begin(), end()) );
	}
	s_Active = this;
}

SupplInclusionTester::~SupplInclusionTester()
{
	s_Active = m_Prev;
}

bool SupplInclusionTester::ActiveDoesContain(const Actor* actor)
{
	return !s_Active 
		|| std::binary_search(s_Active->begin(), s_Active->end(), actor);
}

#endif // defined(MG_DEBUG_UPDATESOURCE)
