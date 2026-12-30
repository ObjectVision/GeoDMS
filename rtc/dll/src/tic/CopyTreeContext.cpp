// Copyright (C) 1998-2025 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "TicPCH.h"
#pragma hdrstop

#include <algorithm>
#include <set>

#include "mci/PropDef.h"
#include "mci/ValueClass.h"

#include "CopyTreeContext.h"
#include "AbstrDataItem.h"
#include "AbstrUnit.h"
#include "UnitClass.h"


//----------------------------------------------------------------------
// struct CopyTreeContext
//----------------------------------------------------------------------

CopyTreeContext::CopyTreeContext(TreeItem* dest, const TreeItem* src, 
	CharPtr name, DataCopyMode dcm, LispPtr argList)
:	m_DstContext  (dest)
,	m_SrcRoot     (src)
,	m_DstRootID   (GetTokenID_mt(name))
,	m_Dcm         (dcm)
,	m_ArgList     (argList)
{
}


TokenID CopyTreeContext::GetAbsOrRelUnitID(const AbstrUnit* sourceUnit, const AbstrDataItem* srcADI, AbstrDataItem* dstADI) const
{
	dms_assert(sourceUnit); // orginialSourceUnit
	auto currUnit = sourceUnit;
	if (!currUnit->IsDefaultUnit())
	{
		if (m_SrcRoot->DoesContain(currUnit))
			return TokenID(srcADI->GetTreeParent()->GetFindableName(currUnit));

		SharedTreeItem backHolder; // owns the current back-ref target while walking
		while (true)
		{
			if (!currUnit->IsCacheItem() && currUnit->GetTreeParent())
				return TokenID( currUnit->GetFullName() );

			backHolder = currUnit->GetBackRef();
			currUnit = AsUnit(backHolder.get());
			if (!currUnit)
			{
				break;
			}
		}
	}
	return sourceUnit->GetUnitClass()->GetValueType()->GetNameID();
}

TokenID CopyTreeContext::GetAbsOrRelNameID(const TreeItem* si, const TreeItem* srcTI, TreeItem* dstTI) const
{
	assert(si);
	assert(m_SrcRoot->DoesContain(srcTI));
	if (m_SrcRoot->DoesContain(si))
		return TokenID(srcTI->GetTreeParent()->GetFindableName(si));

	assert(si);
	SharedTreeItem backHolder; // owns the current back-ref target while walking
	while (si->IsCacheItem())
	{
		backHolder = si->GetBackRef();
		si = backHolder.get();
		if (!si)
			dstTI->throwItemErrorF("Cannot create a findable name");
	}
	SharedStr fullName = si->GetFullName();
	return TokenID(fullName);
}

const TreeItem* CopyTreeContext::FindAnchestor(const TreeItem* src) const
{
	assert(src);
	for (auto cp = m_AnchestorStack.end(); cp != m_AnchestorStack.begin();)
	{
		--cp;
		if (cp->second.get() == src)
			return cp->first.get();
	}
	for (auto cp = m_AnchestorStack.end(); cp != m_AnchestorStack.begin();)
	{
		--cp;
		if (src->DoesContain(cp->second.get()))
			return src;
	}
	return nullptr;
}

/********** StoredProperty management **********/

using RemoveRequestSet = std::set<std::pair<const TreeItem*, AbstrPropDef*> >;
static_ptr<RemoveRequestSet> g_RemoveRequestSet;
std::mutex g_RemoveRequestMutex;

void RemoveStoredPropValues(TreeItem* item)
{
	if (!g_RemoveRequestSet)
		return; // apparently item has no props and all other props have already been destroyed.

	auto lock = std::scoped_lock(g_RemoveRequestMutex);

	RemoveRequestSet::iterator i = g_RemoveRequestSet->lower_bound(RemoveRequestSet::value_type(item, nullptr));
	RemoveRequestSet::iterator e = g_RemoveRequestSet->end();
	while (g_RemoveRequestSet && i != e && i->first == item)
	{
		i->second->RemoveValue(item);
		g_RemoveRequestSet->erase(i++);// i must be incremented before erase which invalidates i
	}
	if (!g_RemoveRequestSet->size())
		g_RemoveRequestSet.reset();
	item->ClearTSF(TSF_HasStoredProps);
}

void RemoveStoredPropValues(TreeItem* item, cpy_mode minCpyMode)
{
	if (!g_RemoveRequestSet)
		return; // apparently item has no props and all other props have already been destroyed.

	auto lock = std::scoped_lock(g_RemoveRequestMutex);

	bool remainingProps = false;
	RemoveRequestSet::iterator i = g_RemoveRequestSet->lower_bound(RemoveRequestSet::value_type(item, nullptr));
	RemoveRequestSet::iterator e = g_RemoveRequestSet->end();

	while (g_RemoveRequestSet && i != e && i->first == item)
	{
		AbstrPropDef* propDef = i->second;
		if (propDef->GetCpyMode() >= minCpyMode)
		{
			propDef->RemoveValue(item);
			g_RemoveRequestSet->erase(i++); // i must be incremented before erase which invalidates i
		}
		else
		{
			remainingProps = true;
			++i;
		}
	}

	if (!g_RemoveRequestSet->size())
		g_RemoveRequestSet.reset();
	if(!remainingProps)
		item->ClearTSF(TSF_HasStoredProps);
}

void TreeItem::AddPropAssoc(AbstrPropDef* propDef) const
{
	assert(IsMetaThread());

	assert(!g_RemoveRequestMutex.try_lock()); // must have been locked already

	if (!g_RemoveRequestSet) 
		g_RemoveRequestSet.assign( new RemoveRequestSet );
	g_RemoveRequestSet->insert(RemoveRequestSet::value_type(this, propDef));
	SetTSF(TSF_HasStoredProps);
}

void TreeItem::SubPropAssoc(AbstrPropDef* propDef) const
{
	assert(!g_RemoveRequestMutex.try_lock()); // must have been locked already

	assert(g_RemoveRequestSet);
	RemoveRequestSet::iterator
		it = g_RemoveRequestSet->find(RemoveRequestSet::value_type(this, propDef)),
		e  = g_RemoveRequestSet->end();

	if (it == e)
		return;

	RemoveRequestSet::iterator
		itCopy = it;

	if (it == g_RemoveRequestSet->begin() || (--itCopy)->first != this)
	{
		itCopy = it;
		++itCopy;
		if (itCopy == e || itCopy->first != this)
		{
			ClearTSF(TSF_HasStoredProps); // no other RemoveRequests exists for this except it, which will be erased
		}
	}
	g_RemoveRequestSet->erase(it);
	if (!g_RemoveRequestSet->size())
		g_RemoveRequestSet.reset();
}

//----------------------------------------------------------------------
// struct CopyPropsContext
//----------------------------------------------------------------------

CopyPropsContext::CopyPropsContext(TreeItem*  dst, const TreeItem* src, 
		cpy_mode minCpyMode, bool doClearDest
	)
:	m_Src(src), m_Dst(dst)
,	m_MinCpyMode(minCpyMode)
,	m_DoClearDest(doClearDest)
{
	dms_assert(m_Src && m_Dst && m_Src != m_Dst);
	dms_assert(minCpyMode > cpy_mode::none);
}

CopyPropsContext::~CopyPropsContext()
{}

inline bool CopyPropsContext::MustCopy(AbstrPropDef* propDef)
{
	bool result = propDef->HasNonDefaultValue(m_Src);
	if (result == m_DoClearDest)
		return result;
	
	return propDef->HasNonDefaultValue(m_Src) == m_DoClearDest;
}

void CopyPropsContext::Apply()
{
	if (m_DoClearDest && m_Dst->GetTSF(TSF_HasStoredProps))
		RemoveStoredPropValues(m_Dst, m_MinCpyMode); // oops; only those to copy
	if (m_Src->GetTSF(TSF_HasStoredProps))
	{
		RemoveRequestSet::iterator iSrc = g_RemoveRequestSet->lower_bound(RemoveRequestSet::value_type(m_Src, nullptr));
		RemoveRequestSet::iterator e = g_RemoveRequestSet->end();

		if (!m_DoClearDest && m_Dst->GetTSF(TSF_HasStoredProps))
		{
			dms_assert(!m_DoClearDest); // stored props of m_Dst are already removed
			RemoveRequestSet::iterator iDst = g_RemoveRequestSet->lower_bound(RemoveRequestSet::value_type(m_Dst, nullptr));

			dms_assert(iDst != e && iDst->first == m_Dst); // else TSF_HasStoredProps wouldn't have been set
			while (iSrc != e && iSrc->first == m_Src)
			{
				AbstrPropDef* propDef = iSrc->second;
				if (propDef->GetCpyMode() >= m_MinCpyMode)
				{
					while (iDst != e && iDst->first == m_Dst && iDst->second < propDef)
						++iDst;
					if (iDst == e || iDst->first != m_Dst)
						break; // now also copy the rest
					if (iDst->second > propDef) // do not copy when dest still has (non default) prop values
						propDef->CopyValue(m_Src, m_Dst);
				}
				++iSrc;
			}
		}
		while (iSrc != e && iSrc->first == m_Src)
		{
			AbstrPropDef* propDef = iSrc->second;
			if (propDef->GetCpyMode() >= m_MinCpyMode)
				propDef->CopyValue(m_Src, m_Dst);
			++iSrc;
		}
	}

	CopyExternalProps(m_Src->GetDynamicClass());
}

void CopyPropsContext::CopyExternalProps(const Class* cls)
{
	assert(cls);

	// skip propless classes
	AbstrPropDef* propDef;
	while (true)
	{
		propDef = cls->GetLastCopyablePropDef();
		if (propDef)
			break;
		cls = cls->GetBaseClass();
		if (!cls)
			return;
	}

	// process propDefs of all baseClasses first
	const Class* base = cls->GetBaseClass();
	if (base)
		CopyExternalProps(base);

	// dump props of cls
	while (propDef) 
	{
		if (propDef->GetCpyMode() >= m_MinCpyMode && MustCopy(propDef) )
		{
			assert(propDef->GetSetMode() > set_mode::construction); // set mode obligated or optional, not construction or none
			propDef->CopyValue(m_Src, m_Dst);
		}
		propDef = propDef->GetPrevCopyablePropDef();
	}
}


//----------------------------------------------------------------------
// struct CopyPropsContext
//----------------------------------------------------------------------
#include "AbstrCalculator.h"
#include "SupplCache.h"
#include "TreeItemProps.h"
#include "act/ActorVisitor.h"


auto TreeItem_GetIndirectProps(const TreeItem* item) -> std::vector<IndirectProp>
{
	assert(IsMetaThread());
	std::vector<IndirectProp> result;

	auto addIfIndirect = [item, &result](const AbstrPropDef* propDef)
		{
			if (!propDef->AddImplicitSuppl())
				return;
			SharedStr value = propDef->GetValueAsSharedStr(item);
			if (AbstrCalculator::MustEvaluate(value.c_str()))
				result.push_back(IndirectProp{ propDef, value });
		};

	if (item->GetTSF(TSF_HasStoredProps))
	{
		RemoveRequestSet::iterator iSrc = g_RemoveRequestSet->lower_bound(RemoveRequestSet::value_type(item, nullptr));
		RemoveRequestSet::iterator e = g_RemoveRequestSet->end();

		for (; iSrc != e && iSrc->first == item; ++iSrc)
			addIfIndirect(iSrc->second);
	}
	if (item->HasSupplCache()) // #1458: ExplicitSuppliers is kept there and not as a stored property
		addIfIndirect(explicitSupplPropDefPtr);

	// g_RemoveRequestSet is in the order of the addresses of the properties, which differs per build
	if (result.size() > 1)
		std::sort(result.begin(), result.end()
		,	[](const IndirectProp& lhs, const IndirectProp& rhs) { return stricmp(lhs.propDef->GetName().c_str(), rhs.propDef->GetName().c_str()) < 0; }
		);
	return result;
}

ActorVisitState VisitImplSupplFromIndirectProps(SupplierVisitFlag svf, const ActorVisitor& visitor, const TreeItem* curr)
{
	if (AbstrCalculator::VisitImplSuppl(svf, visitor, curr, curr->GetExpr(), CalcRole::Other) == AVS_SuspendedOrFailed)
		return AVS_SuspendedOrFailed;

	for (const auto& indirectProp : TreeItem_GetIndirectProps(curr))
		if (AbstrCalculator::VisitImplSuppl(svf, visitor, curr, indirectProp.value, CalcRole::Other) == AVS_SuspendedOrFailed)
			return AVS_SuspendedOrFailed;
	return AVS_Ready;
}
