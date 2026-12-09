// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "StoragePCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// AbstrGridStorageManager: functionality shared by the grid storage
// managers -- grid-data domain creation and grid data helpers.

#include "GridStorageManager.h"
#include "LispTreeType.h"
#include "TreeItemProps.h"
#include "AbstrDataItem.h"

#include "act/ActorVisitor.h"
#include "act/MainThread.h"

#include "Unit.h"
#include "Projection.h"

// ------------------------------------------------------------------------
// Implementation of IsGridDomain, HasGridDomain, GetGridDataDomain & GetPaletteData
// ------------------------------------------------------------------------

template <typename Item>
Item* InheritMutability(const TreeItem* storageHolder, const Item* curr)
{
	if (storageHolder->DoesContain(curr))
		return const_cast<Item*>(curr);
	return nullptr;
}

const AbstrUnit* GetGridDataDomainBase(const TreeItem * storageHolder)
{
	if (IsUnit(storageHolder))
	{
		const AbstrUnit* result = AsUnit(storageHolder);
		if (IsGridDomain(result))
			return result;
	}
	return nullptr;
}

const AbstrUnit* GetGridDataDomainRO(const TreeItem * storageHolder)
{
	const AbstrUnit* gdd = GetGridDataDomainBase(storageHolder);
	if (gdd)
		return gdd;

	const AbstrDataItem* gridData = AsDynamicDataItem(const_cast<TreeItem*>(storageHolder)->GetSubTreeItemByID(GRID_DATA_ID));

	if (gridData)
		return CheckedGridDomain(gridData).get();
	gdd = AsDynamicUnit(const_cast<TreeItem*>(storageHolder)->GetSubTreeItemByID(GRID_DOMAIN_ID));
	return gdd;
}

AbstrUnit* GetGridDataDomainRW(TreeItem * storageHolder)
{
	AbstrUnit* gdd = InheritMutability(storageHolder, GetGridDataDomainBase(storageHolder));
	if (gdd)
		return gdd;

	AbstrDataItem* gridData = AsDynamicDataItem(storageHolder->GetSubTreeItemByID(GRID_DATA_ID));
	if (gridData)
		return InheritMutability(storageHolder, CheckedGridDomain(gridData).get());
	gdd = AsDynamicUnit(storageHolder->GetSubTreeItemByID(GRID_DOMAIN_ID));
	if (gdd)
		return gdd;

	if (auto sm = storageHolder->GetStorageManager())
		if (auto nmsm = dynamic_cast<NonmappableStorageManager*>(sm))
			return nmsm->CreateGridDataDomain(storageHolder);
	return nullptr;
}

SharedDataItem GetPaletteData(const TreeItem * storageHolder)
{
	dms_assert(storageHolder);

	return make_shared_tree(AsDynamicDataItem(storageHolder->GetConstSubTreeItemByID(PALETTE_DATA_ID).get()), existing_obj{});
}

// *****************************************************************************
// 
// AbstrGridStorageManager
//
// *****************************************************************************

#include "UnitClass.h"

// The raster unit of this manager, over which the read places the domain of an attribute that reads the raster
// itself (ViewPortInfoProvider). It gets the range and the georeference of the file here, when it is made, and
// not in DoUpdateTree: AbstrStorageManager::UpdateTree does not call DoUpdateTree under SyncMode None, and without
// the georeference the read would take the pixel row and column numbers of the file for world coordinates and read
// every cell of a georeferenced domain as null (#1362). A file that cannot be opened gives no unit,
// as a file that is yet to be written may; an error in its georeference fails the caller.
AbstrUnit* AbstrGridStorageManager::CreateGridDataDomain(const TreeItem* storageHolder)
{
	if (!m_GridDomainUnit)
	{
		SharedMutableUnit gridDomainUnit = Unit<IPoint>::GetStaticClass()->CreateResultUnit(nullptr); // sole-owning parentless unit; keep the std::shared_ptr
		std::optional<StorageReadHandle> storageHandle;
		try {
			storageHandle.emplace(this, storageHolder, gridDomainUnit.get(), StorageAction::read, false);
			ReadUnitRange(*storageHandle->MetaInfo());
		}
		catch (...)
		{
			return nullptr;
		}
		if (IsOpen())
			if (auto uBase = FindProjectionBase(storageHolder, gridDomainUnit.get()))
				ReadGeoReference(gridDomainUnit.get(), uBase.get(), storageHolder);
		m_GridDomainUnit = std::move(gridDomainUnit);
	}
	return m_GridDomainUnit.get();
}


//  --CLASSES------------------------------------------------------------------
namespace Grid {

	TileCount::TileCount(Int32 start, UInt32 diff, UInt32 tileSize)
	{
		// nr of strips needed
		UInt32 shift = 0;
		if (start < 0)
		{
			shift = 1 + ((-start) / tileSize);
			start += shift * tileSize;
		}
		dms_assert(start >= 0);
		UInt32 end = start + diff - 1;

		t_min = start / tileSize - shift;
		UInt32 t_max = end / tileSize - shift;
		t_cnt = t_max - t_min + 1;
		mod_begin = start% tileSize;
		mod_end = end  % tileSize;
	}

} //namespace Grid

// *****************************************************************************
// 
// scoped GridStorageMetaInfo
//
// *****************************************************************************

GridStorageMetaInfo::GridStorageMetaInfo(const TreeItem* storageHolder, TreeItem* focusItem, StorageAction sa)
	: GdalMetaInfo(storageHolder, focusItem)
{
	dms_assert(IsMetaThread());

	const AbstrDataItem* adi = AsDynamicDataItem(focusItem);
	if (!adi || !GridDomain(adi) || (sa != StorageAction::read))
		return;

	if (sqlStringPropDefPtr->HasNonDefaultValue(focusItem))
		m_SqlString = TreeItemPropertyValue(focusItem, sqlStringPropDefPtr);

	m_VPIP.emplace(storageHolder, adi, true, true);
}

StorageMetaInfoPtr AbstrGridStorageManager::GetMetaInfo(const TreeItem* storageHolder, TreeItem* curr, StorageAction sa) const
{
	return std::make_unique<GridStorageMetaInfo>(storageHolder, curr, sa);
}

// #587: the grid data is not a member of its domain's read: its meta info (GridStorageMetaInfo, the
// viewport) needs the domain's range, which that read produces. As a read of its own it has the domain
// as an argument, calculated before it.
ReadCallSpec AbstrGridStorageManager::DescribeReadCall(const TreeItem* storageHolder, const TreeItem* item) const
{
	if (IsUnit(item))
		return DescribeTableRead(storageHolder, AsUnit(item), false);
	if (!IsDataItem(item))
		return {};
	auto adi = AsDataItem(item);
	auto result = DescribeAttrRead(storageHolder, adi);

	// Grid data over another domain than the storage's grid domain (ReadData (m5grid) under a tif
	// unit): that grid domain decides which cells the viewport maps, so its key is an argument of
	// the read, calculated before it and part of its identity. The item-writer read had it as a
	// supplier through VisitSuppliers; a read without it hits ViewPortInfoEx with a range-less unit.
	auto gridDomain = GetGridDataDomainRO(storageHolder);
	if (result.operName == token::storage_read_attr && gridDomain && gridDomain != adi->GetAbstrDomainUnit() && HasGridDomain(adi))
	{
		gridDomain->UpdateMetaInfo();
		result.args = StorageRead_AppendArg(result.args, gridDomain->GetCheckedKeyExpr());
	}
	return result;
}

// Whether a and b are the same coordinate unit. The base unit of a projection is mostly a cache unit that represents a
// configured unit, the result of its key: the projection of a TiledUnit of a grid domain has such a unit for that grid
// domain. UnifyDomain compares a cache unit with a configured unit and only looks up the representation of its right
// side, which a read on a worker thread may do.
static bool IsSameCoordinateUnit(const AbstrUnit* a, const AbstrUnit* b)
{
	if (a == b)
		return true;
	if (!a || !b)
		return false;
	if (a->GetCurrUltimateItem() == b->GetCurrUltimateItem())
		return true;
	if (!a->IsCacheItem())
		std::swap(a, b);
	if (!a->IsCacheItem())
		return false;
	return a->UnifyDomain(b);
}

bool AbstrGridStorageManager::DoCheckFactorSimilarity(StorageMetaInfoPtr smi) const
{
	const GridStorageMetaInfo* gbr = debug_cast<const GridStorageMetaInfo*>(smi.get());
	bool result = true;
	if (!gbr)
		return false;

	auto vpi = gbr->m_VPIP.value().GetViewportInfoEx(no_tile, smi);
	auto grid_projection = gbr->m_VPIP->m_GridDomain->GetCurrProjection();
	auto curr_projection = gbr->m_VPIP->m_CurrDomain->GetCurrProjection();

	// The read places the domain on the grid of the storage through both georeferences, and takes the row and column
	// numbers of a side without one for world coordinates. With a georeference on one side only, that mostly puts the
	// domain beside the grid, so that every cell reads as null; the warning says why (#1362). A grid unit that gets no
	// georeference from its file because of SyncMode None is such a side. Without one on either side the read goes
	// cell for cell, by row and column, as meant, and so it does when the georeference of one side is a projection
	// onto the other side itself, as a TiledUnit of the grid domain has. The message context names the item that is
	// read, and MsgDispatch cuts each line of a message after 1000 characters (MAX_MSG_LINE_LENGTH); the text is
	// short and names the two sides first, so that they come before any cut.
	if (!grid_projection != !curr_projection
		&& !IsSameCoordinateUnit(GetCurrWorldCrdUnitFromGeoUnit(gbr->m_VPIP->m_GridDomain.get_ptr()), GetCurrWorldCrdUnitFromGeoUnit(gbr->m_VPIP->m_CurrDomain.get_ptr())))
	{
		auto domainName = SharedStr(gbr->m_VPIP->m_CurrDomain->GetFullName());
		const AbstrUnit* gridDomain = gbr->m_VPIP->m_GridDomain.get_ptr();
		auto gridName = gridDomain->GetTreeParent() ? mySSPrintF(" {}", gridDomain->GetFullName().c_str()) : SharedStr();
		if (curr_projection)
			reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning,
				"Domain {} has a georeference and the grid{} of {} has none; the read takes the row and column numbers of that grid for world coordinates"
				, domainName.c_str()
				, gridName.c_str()
				, GetNameStr().c_str()
			);
		else
			reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning,
				"The grid{} of {} has a georeference and domain {} has none; the read takes the row and column numbers of the domain for world coordinates"
				, gridName.c_str()
				, GetNameStr().c_str()
				, domainName.c_str()
			);
		return false;
	}

	if (!grid_projection) // no projection, assume similar factor
		return true;
	if (!curr_projection) // no projection, assume similar factor
		return true;

	// actual factor comparison
	auto grid_factor = grid_projection->Factor();
	auto curr_factor = curr_projection->Factor();
	if (grid_factor != curr_factor)
	{
		reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning, "Factor difference encountered between item {}: [{},{}] and storage {}: [{},{}]",
			GetSourceName().c_str()
			, curr_factor.X()
			, curr_factor.Y()
			, GetNameStr().c_str()
			, grid_factor.X()
			, grid_factor.Y()
		);
		result = false;
	}

	return result;
}

bool AbstrGridStorageManager::DoCheck50PercentExtentOverlap(StorageMetaInfoPtr smi) const
{
	const GridStorageMetaInfo* gbr = debug_cast<const GridStorageMetaInfo*>(smi.get());
	bool result = true;

	if (!gbr)
		return true;

	auto vpi = gbr->m_VPIP.value().GetViewportInfoEx(no_tile, smi);
	auto grid_projection = gbr->m_VPIP->m_GridDomain->GetCurrProjection();
	auto curr_projection = gbr->m_VPIP->m_CurrDomain->GetCurrProjection();
	// With a projection on one side only, the two extents have no common coordinates to compare.
	if (!grid_projection != !curr_projection)
		return true;

	auto grid_extent = vpi.GetGridExtents();
	auto curr_extent = vpi.GetViewPortExtents();
	auto grid_extent_in_world_coordinates = DRect(DPoint(grid_extent.first), DPoint(grid_extent.second));
	auto curr_extent_in_world_coordinates = DRect(DPoint(curr_extent.first), DPoint(curr_extent.second));

	// Without a projection on either side, the raster is read by row and column number of the file, so the
	// extents are compared as they are; a domain that does not start at row 0 then gets the warning as well (#1423).
	if (grid_projection)
	{
		auto grid_factor = grid_projection->Factor();
		auto grid_offset = grid_projection->Offset();
		grid_extent_in_world_coordinates = DRect(DPoint(grid_extent.first) * grid_factor + grid_offset, DPoint(grid_extent.second) * grid_factor + grid_offset);

		auto curr_factor = curr_projection->Factor();
		auto curr_offset = curr_projection->Offset();
		curr_extent_in_world_coordinates = DRect(DPoint(curr_extent.first) * curr_factor + curr_offset, DPoint(curr_extent.second) * curr_factor + curr_offset);
	}

	// actual extent check
	auto intersect = grid_extent_in_world_coordinates & curr_extent_in_world_coordinates;
	if (intersect.empty())
	{
		reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning, "Extent of domain of item {} and storage {} don't overlap",
			GetSourceName().c_str()
			, GetNameStr().c_str()
		);
		return false;
	}

	auto read_area         = Area(curr_extent_in_world_coordinates);
	auto intersection_area = Area(intersect);
	
	auto intersection_faction = intersection_area / read_area;
	if (intersection_faction < 0.5)
	{
		reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning, "Extent of domain of item {} and storage {} overlap for only {} percent",
			GetSourceName().c_str()
			, GetNameStr().c_str()
			, intersection_faction * 100
		);
		result = false;
	}

	return result;
}


// ------------------------------------------------------------------------
// Implementation of IsGridDomain, HasGridDomain, GetGridDataDomain & GetPaletteData
// ------------------------------------------------------------------------

#define GRID_DATA		"GridData"
#define GRID_DOMAIN 	"GridDomain"
#define PALETTE_DATA	"PaletteData"

StaticLateTokenID GRID_DATA_ID(GRID_DATA);
StaticLateTokenID GRID_DOMAIN_ID(GRID_DOMAIN);
StaticLateTokenID PALETTE_DATA_ID(PALETTE_DATA);

// IsGridDomain moved to rtc/tic/TreeItemUtils (issue #319): the tree view classifies items by
// what they are, and 'is this a grid domain?' is the same question there as it is here.

bool HasGridDomain(const AbstrDataItem* adi)
{
	dms_assert(adi);
	return IsGridDomain( adi->GetAbstrDomainUnit() );
}

SharedDataItem GetGridData(const TreeItem* storageHolder) // Look up the 'GridData' item
{
	dms_assert(storageHolder);

	auto pData = AsDynamicDataItem(storageHolder->GetConstSubTreeItemByID(GRID_DATA_ID));
	if (pData && !GridDomain(pData.get()))
		return {};

	return pData;
}

SharedDataItem GetGridData(const TreeItem* storageHolder, bool projectionSpecsAvailable)
{
	auto pData = GetGridData(storageHolder);

	// try storageHolder
	if (!pData)
	{
		if (!projectionSpecsAvailable || storageHolder->IsStorable() )
		{
			pData = make_shared_tree(AsDynamicDataItem(storageHolder), existing_obj{});
			if (pData && !GridDomain(pData.get()))
				pData = nullptr;
		}
	}
	return pData;
}

SharedUnit GridDomain(const AbstrDataItem* adi)
{
	assert(adi);
	auto gridDomain = adi->GetAbstrDomainUnit();
	assert(gridDomain);
	if (!IsGridDomain(gridDomain))
		return {};
	return make_shared_tree(gridDomain, existing_obj{});
}

SharedUnit CheckedGridDomain(const AbstrDataItem* adi)
{
	assert(adi); // PRECONDITION
	auto gridDomain = GridDomain(adi);
	if (!gridDomain)
		adi->throwItemErrorF(
			"ViewPortInfo expected a GridDataItem but the domain of this DataItem is {}"
		,	adi->GetAbstrDomainUnit()->GetSourceName().c_str()
		);
	return gridDomain;
}

