// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "ShvDllPCH.h"
#include "act/UpdateMark.h" // UpdateMarker

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// Assorted shv helpers (see ShvUtils.h): values-unit and classification
// lookups, ViewData properties, status text and selection utilities.

#include <format>
#include "ShvUtils.h"

#include "dbg/debug.h"
#include "dbg/DebugContext.h"
#include "vt/BaseBounds.h"
#include "vt/Conversions.h"
#include "vt/Pair.h"
#include "mci/Class.h"
#include "mci/CompositeCast.h"
#include "mci/ValueClass.h"
#include "mci/ValueWrap.h"
#include "utl/Environment.h"
#include "utl/PlatformError.h"
#include "utl/IncrementalLock.h"
#include "utl/StrFormat.h"
#include "utl/splitPath.h"

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "AbstrUnit.h"
#include "DataArray.h"
#include "DataArrayValue.h"
#include "DataItemClass.h"
#include "DataLocks.h"
#include "Projection.h"
#include "PropFuncs.h"
#include "SessionData.h"
#include "TicInterface.h"
#include "TreeItemClass.h"
#include "Unit.h"
#include "UnitClass.h"
#include "UnitProcessor.h"

#include "StgBase.h"

#include "CalcClassBreaks.h"
#include "ValuesTable.h"

#include "GeoTypes.h"

#include "Aspect.h"

#include "DataView.h"
#include "DcHandle.h"
#include "GraphicObject.h"
#include "LayerClass.h"
#include "Theme.h"

#ifdef _WIN32
#include "shellscalingapi.h"
#endif


// DialogData references, the value of a parameter under a context item (LoadValue)
// and ChangePoint. Split from ShvUtils.cpp (2026-08).


//----------------------------------------------------------------------
// section : TreeItem Properties
//----------------------------------------------------------------------

const TreeItem* GetNextDialogDataRef(const TreeItem* item, CharPtr& i, CharPtr e)
{
	CharPtr orgI = i;
	CharPtr newI = std::find(i, e, ';');
	i = newI;
	if (newI != e) ++i;
	return item->ResolveItemPath( CharPtrRange(orgI, newI) ).get();
}

const TreeItem* GetDialogDataRef(const TreeItem* item)
{
	dms_assert(item);

	SharedStr dd = TreeItem_GetDialogData(item);
	if (dd.empty())
		return nullptr;
	CharPtr i = dd.begin();
	const TreeItem* result = GetNextDialogDataRef(item, i, dd.send() );
	if (!result)
		item->throwItemErrorF("Cannot find DialogData reference '{}'", dd.c_str());
	return result;
}

//----------------------------------------------------------------------
// section : Values under a context item
//----------------------------------------------------------------------

template <typename T>
T LoadValue(const TreeItem* context, TokenID nameID, typename param_type<T>::type defaultValue)
{
	if (context)
	{
		const TreeItem* refItem = FindTreeItemByID(context, nameID);
		if (IsDataItem(refItem))
		{
			refItem->UpdateMetaInfo();
			const AbstrDataItem* refAdi = AsDataItem(refItem);
			if (refAdi->GetDynamicObjClass()->GetValuesType() == ValueWrap<T>::GetStaticClass())
			{
				InterestRetainContextBase keepInterest;
				keepInterest.Add(refAdi);

				return refAdi->LockAndGetValue<T>(0);
			}
		}
	}
	return defaultValue;
}

template DPoint  LoadValue<DPoint >(const TreeItem* context, TokenID nameID, const DPoint& defaultValue);
template IPoint  LoadValue<IPoint >(const TreeItem* context, TokenID nameID, const IPoint  defaultValue);
template Float64 LoadValue<Float64>(const TreeItem* context, TokenID nameID, const Float64 defaultValue);
template UInt32  LoadValue<UInt32 >(const TreeItem* context, TokenID nameID, const UInt32  defaultValue);

void ChangePoint(AbstrDataItem* pointItem, const CrdPoint& point, bool isNew)
{
	if (!pointItem)
		return;

	dms_assert(pointItem->GetAbstrDomainUnit()->GetCount() == 1);

	StaticMtIncrementalLock<TreeItem::s_NotifyChangeLockCount> dontNotify;

	pointItem->UpdateMetaInfo();

	if (!isNew && pointItem->HasDataObj())
	{
		auto ado = pointItem->GetDataObj();
		if (ado->GetValueAsDPoint(0) == point)
			return;
	}
	DataWriteLock dataHolder(pointItem);
	MG_CHECK(dataHolder->GetTiledRangeData()->GetRangeSize() == 1);
	dms_assert(pointItem->m_DataLockCount < 0);

	dataHolder->SetValueAsDPoint(0, point);
	dataHolder.Commit();
}
