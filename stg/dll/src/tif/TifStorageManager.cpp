// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "StoragePCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)


// *****************************************************************************
//
// Implementations of TiffSM
//
// *****************************************************************************

#include "TifStorageManager.h"

#include "act/ActorVisitor.h"
#include "act/InterestRetainContext.h"
#include "act/UpdateMark.h"
#include "dbg/debug.h"
#include "dbg/SeverityType.h"
#include "vt/BaseBounds.h"
#include "vt/color.h"
#include "vt/Round.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "ser/BaseStreamBuff.h"  
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/StrFormat.h"
#include "utl/splitPath.h"

#include "AbstrDataItem.h"
#include "CheckedDomain.h"
#include "DataArray.h"
#include "DataItemClass.h"

#include "TreeItemClass.h"
#include "TreeItemContextHandle.h"
#include "TreeItemProps.h"
#include "UnitClass.h"
#include "ViewPortInfoEx.h"
#include "Projection.h"

#include "stg/StorageClass.h"

#include "tif/TifImp.h"

// ------------------------------------------------------------------------
// Implementation of the abstact storagemanager interface
// ------------------------------------------------------------------------

// Constructor for this implementation of the abstact storagemanager interface
TiffSM::TiffSM()
{
	DBG_START("TiffSM", "Create", false);
}

TiffSM::~TiffSM()
{ 
	CloseStorage(); 
}

// Open for read/write
void TiffSM::DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode) const
{
	DBG_START("TiffSM", "OpenStorage", true);

	dms_assert(!IsOpen());
	assert(rwMode != dms_rw_mode::unspecified);

	DBG_TRACE(("storageName =  {}", GetNameStr().c_str()));

	assert(!m_pImp);

	auto imp = std::make_unique<TifImp>();
	if (rwMode > dms_rw_mode::read_only)
	{
		if (!GetGridData(smi.StorageHolder(), false))
			if (!smi.CurrRD() || !GetGridData(smi.CurrRD().get(), false))
				smi.StorageHolder()->throwItemErrorF("TiffSM {} has no GridData sub item of the expected type and domain", GetNameStr().c_str());
		if (!imp->Open(GetNameStr(), TifFileMode::WRITE) )
			throwItemError("Unable to open for Write");
	}
	else
	{
		bool result = imp->Open(GetNameStr(), TifFileMode::READ);
		MG_CHECK(result); // false after TIFF open error
	}
	m_pImp = std::move(imp);
	if (!m_CachedBlockSizeX && !m_CachedBlockSizeY && m_pImp->IsOpen())
	{
		m_CachedBlockSizeX = m_pImp->GetTileWidth();
		m_CachedBlockSizeY = m_pImp->GetTileHeight();
	}
}

void TiffSM::EnsureBlockSizeCached() const
{
	if (m_CachedBlockSizeX || m_CachedBlockSizeY)
		return;
	if (m_pImp && m_pImp->IsOpen())
	{
		m_CachedBlockSizeX = m_pImp->GetTileWidth();
		m_CachedBlockSizeY = m_pImp->GetTileHeight();
		return;
	}
	try {
		TifImp tmp;
		if (tmp.Open(GetNameStr(), TifFileMode::READ))
		{
			m_CachedBlockSizeX = tmp.GetTileWidth();
			m_CachedBlockSizeY = tmp.GetTileHeight();
		}
	} catch (...) {}
}

UInt32 TiffSM::GetNativeTileSizeX() const
{
	EnsureBlockSizeCached();
	return m_CachedBlockSizeX;
}

UInt32 TiffSM::GetNativeTileSizeY() const
{
	EnsureBlockSizeCached();
	return m_CachedBlockSizeY;
}

// Close any open file and forget about it
void TiffSM::DoCloseStorage(bool mustCommit) const
{
	DBG_START("TiffSM", "DoCloseStorage", true);

	dms_assert(IsOpen());
	assert(m_pImp);

	DBG_TRACE(("storageName=  {}", GetNameStr().c_str()));

	m_pImp.reset();
	assert(!m_pImp);
}

FileResult TiffSM::ReadDataItem(StorageMetaInfoPtr smi, AbstrDataObject* borrowedReadResultHolder, tile_id t)
{
	assert(smi);
	assert(borrowedReadResultHolder);

	const TreeItem* storageHolder = smi->StorageHolder();
	AbstrDataItem*  adi = smi->CurrWD();

	assert(storageHolder);
	assert(adi);

	assert(IsOpen());
	assert(m_pImp->IsOpen());

	if (smi->CurrRD()->GetNameID() == PALETTE_DATA_ID) // the configured item names what is read; adi may be a nameless cache item (#587)
		return FileResult::require(ReadPalette(borrowedReadResultHolder), "failed to Read Palette data");

	// Collect zoom info
	const GridStorageMetaInfo* gbr = debug_cast<const GridStorageMetaInfo*>(smi.get());
	auto vpi = gbr->m_VPIP.value().GetViewportInfoEx(t, smi);


	if (vpi.GetCountColor() != -1)
		ReadGridCounts(vpi, adi, borrowedReadResultHolder, t, smi);
	else
		ReadGridData  (vpi, adi, borrowedReadResultHolder, t, smi);
	return {};
}

void TiffSM::ReadGridCounts(const StgViewPortInfo& vpi, AbstrDataItem* adi, AbstrDataObject* ado, tile_id t, StorageMetaInfoPtr smi)
{
	DBG_START("TiffSM", "ReadGridCounts", true);
	assert(m_pImp);
	assert(adi);
	assert(ado);

	Grid::ReadGridCounts(*m_pImp, vpi, ado, t, GetNameStr().c_str());
}

void TiffSM::ReadGridData(const StgViewPortInfo& vpi, AbstrDataItem* adi, AbstrDataObject* ado, tile_id t, StorageMetaInfoPtr smi)
{
	DBG_START("TiffSM", "ReadGridData", false);
	assert(m_pImp);
	assert(adi);
	assert(ado);

	// Check if values match with tiff raster value elements
	auto vc_ado = ado->GetValueClass();
	assert(vc_ado);

	auto vcid_ado = vc_ado->GetValueClassID();

	// STG-A12: the read expands three depths of the file to that of the attribute (TifImp::UnpackCheck and
	// UnpackStrip): an RGB image of 24 bits to a uint32 colour, an image of 4 bits, typically a palette, to uint8,
	// and an 8-bit mask to bool. The comparison of bit sizes below refused all three since #506 (2023-11),
	// and 24 bits had no value type at all.
	UInt32 nrFileBits = m_pImp->GetNrBitsPerPixel();
	bool isExpanded = (nrFileBits == 24 && vcid_ado == ValueClassID::VT_UInt32)
		|| (nrFileBits == 4 && vcid_ado == ValueClassID::VT_UInt8)
		|| (nrFileBits == 8 && vcid_ado == ValueClassID::VT_Bool);
	if (isExpanded)
	{
		Grid::ReadGridData(*m_pImp, vpi, ado, t, GetNameStr().c_str());
		return;
	}

	auto vcid_tiff = m_pImp->GetValueClassFromTiffDataTypeTag(vcid_ado); // the configured type stands in for an absent SampleFormat tag
	auto vc_tiff = ValueClass::FindByValueClassID(vcid_tiff);
	if (!vc_tiff)
		adi->throwItemErrorF("unsupported TIFF pixel type: the SampleFormat and bit depth of the file match no GeoDMS value type");
	// Thrown here, in the read: the exception becomes a Data failure of this item, not a failure of
	// the storage's meta-info, so the rest of the storage stays usable.
	if (vc_ado->GetBitSize() != vc_tiff->GetBitSize())
		adi->throwItemErrorF("Mismatch in number of bits between user specified value type: '{}' and tiff pixel value type: '{}'."
		, AsString(vc_ado->GetNameID())
		, AsString(vc_tiff->GetNameID())
		);

	if (vcid_ado != vcid_tiff)
		if (t == 0 || t == no_tile) // don't repeat this message for each tile
			reportF(MsgCategory::storage_read, SeverityTypeID::ST_Warning, "Mismatch between user specified value type: '{}' and tiff pixel value type: '{}' for item {}."
				, AsString(vc_ado->GetNameID())
				, AsString(vc_tiff->GetNameID())
				, adi->GetFullName()
			);


	Grid::ReadGridData(*m_pImp, vpi, ado, t, GetNameStr().c_str());
}

bool TiffSM::ReadPalette(AbstrDataObject* ado)
{
	DBG_START("TiffSM", "ReadPalette", true);
	assert(m_pImp);
	assert(ado);
	
	auto nrElems = ado->GetTiledRangeData()->GetRangeSize();
	auto nrColors = (m_pImp->HasColorTable())
		?	Min<SizeT>(m_pImp->GetClrImportant(), nrElems)
		:	0;

	SizeT i;
	for (i=0; i!=nrColors; ++i)
		ado->SetValueAsUInt32(i, m_pImp->GetColor( i ) );

	assert(i <= nrElems);
	// Beyond Eof?
	for (; i != nrElems; ++i)
		ado->SetValueAsUInt32(i, 0 ); 

	return true;
}

FileResult TiffSM::WriteDataItem(StorageMetaInfoPtr&& smiHolder)
{
	auto smi = smiHolder.get();
	auto storageHolder = smi->StorageHolder();
	SharedDataItem pd = GetPaletteData(storageHolder);

	InterestRetainContextBase irc;

	auto current_writable_dataitem = smi->CurrWD();
	auto number_of_dims = current_writable_dataitem->GetAbstrDomainUnit()->GetValueType()->GetNrDims();
	if (pd == nullptr && number_of_dims != 2)
	{
		current_writable_dataitem->throwItemError("Domain should be 2-dimensional.");
		return {};
	}

	if (number_of_dims != 2)
		return {};

	// before the tif and its .tfw are made
	CheckRasterHasCells(current_writable_dataitem, current_writable_dataitem->GetAbstrDomainUnit(), GetNameStr().c_str());

	if (pd)
	{
		pd->UpdateMetaInfo();
		ValueClassID streamTypeID = GetStreamType(pd.get())->GetValueClassID();
		// the bits per pixel of the grid about to be written, from its own value type: the file is not
		// open yet, and asking m_pImp for them dereferenced its null handle
		if (streamTypeID == ValueClassID::VT_UInt32 || (streamTypeID == ValueClassID::VT_Int32
			&& pd->GetNameID() == PALETTE_DATA_ID
			&& GetStreamType(current_writable_dataitem)->GetBitSize() <= MAX_BITS_PAL
			))
		{
			// refused here, before the file is made, instead of in WritePalette after the grid was written (#1422)
			MG_USERCHECK2(GetStreamType(current_writable_dataitem)->GetBitSize() <= MAX_BITS_PAL, "TIFF palette: the file has more bits per pixel than a palette supports");
			irc.Add(pd.get());
			pd->PrepareDataUsage(DrlType::CertainOrThrow);
		}
		else
			pd = nullptr;
	}

	StorageWriteHandle storageHandle(this, std::move(smiHolder));
	{
		dms_assert(m_pImp);

		dms_assert(smi->CurrRI()->GetInterestCount()); // Precondition that 
		const AbstrDataItem* adi = smi->CurrRD().get();
		const ValueClass* streamType = GetStreamType(adi);
		ViewPortInfoProvider vpip(smi->StorageHolder(), adi, false, true);
		WriteGridData(*m_pImp.get(), vpip.GetViewportInfoEx(no_tile, storageHandle.MetaInfo()), storageHolder, adi, streamType, pd != nullptr); // Byte stream, full image; a ColorMap only when pd is written
	}

	if (pd)
		if (auto nmsm = dynamic_cast<NonmappableStorageManager*>(storageHolder->GetStorageManager()))
		{
			auto paletteWriteMetaInfo = nmsm->GetMetaInfo(storageHolder, const_cast<AbstrDataItem*>(pd.get()), StorageAction::write);
			WritePalette(*m_pImp.get(), storageHolder, pd.get()); // Long stream, palette colors
		}

	return {};
}

void TiffSM::WriteGridData(TifImp& imp, const StgViewPortInfo& vpi, const TreeItem* storageHolder, const AbstrDataItem* adi, const ValueClass* streamType, bool hasPalette)
{
	DBG_START("TiffSM", "WriteGridData", true);

	auto r = WriteGeoRefFile(adi, replaceFileExtension(GetNameStr().c_str(), "tfw"));
	if (!r)
		r.Throw("WriteGeoRefFile");

	Grid::WriteGridData(imp, vpi, storageHolder, adi, streamType, hasPalette, GetNameStr().c_str());
}

void TiffSM::WritePalette(TifImp& imp, const TreeItem* storageHolder, const AbstrDataItem* adi)
{
	DBG_START("TiffSM", "WritePalette", true);

	dms_assert(adi);

	MG_USERCHECK2(imp.GetNrBitsPerPixel() <= MAX_BITS_PAL, "TIFF palette: the file has more bits per pixel than a palette supports");
	if (! imp.IsPalettedImage())
		adi->throwItemError("Tiff file was not opened as PalettedImage");

	PreparedDataReadLock lock(adi, "@TiffSM::WritePalette");

	auto dataHandle = adi->GetRefObj()->GetDataReadBegin();
	const UInt32* data = reinterpret_cast<const UInt32*> (dataHandle.get_ptr());
	SizeT         size = adi->GetAbstrDomainUnit()->GetCount();

	UInt32 nrColorsRepr   = (1 << imp.GetNrBitsPerPixel());
	UInt32 nrColorsDomain = adi->GetAbstrDomainUnit()->GetCount();

	if (nrColorsDomain > MAX_COLORS_PAL)
		adi->throwItemError("Cannot write palette to TIFF, too many colors");
	MakeMin(nrColorsDomain, nrColorsRepr);

	UInt16 red[MAX_COLORS_PAL], green[MAX_COLORS_PAL], blue[MAX_COLORS_PAL];

	UInt32 i;
	for (i = 0; i != nrColorsDomain; ++i, ++data)
	{
		red  [i] = GetRed  (*data)*257;
		green[i] = GetGreen(*data)*257;
		blue [i] = GetBlue (*data)*257;
	}

	MG_CHECK(i <= nrColorsRepr);
	MG_CHECK(nrColorsRepr <= CI_NRCOLORS);
	MakeMin(nrColorsRepr, CI_NRCOLORS-1);
	if (i < nrColorsRepr)
		for (; i != nrColorsRepr; ++i)
		{
			DmsColor clr = STG_Bmp_GetDefaultColor(i);
			red  [i] = GetRed  (clr)*257;
			green[i] = GetGreen(clr)*257;
			blue [i] = GetBlue (clr)*257;
		}

	MG_CHECK(i <= MAX_COLORS_PAL); // the arrays above are MAX_COLORS_PAL wide
	for (; i != MAX_COLORS_PAL; ++i)
	{
		red  [i] = 0; 
		green[i] = 0;
		blue [i] = 0;
	}

	if (!imp.SetColorMap(red, green, blue))
		adi->throwItemError("Cannot write palette to TIFF, SetColorMap failed");
}


bool TiffSM::ReadUnitRange(const StorageMetaInfo& smi) const
{
	dms_assert(IsOpen());

	dms_assert(IsOpen());
	MG_CHECK(m_pImp->IsOpen());

	UpdateMarker::ChangeSourceLock changeStamp( smi.CurrWU(), "ReadUnitRange");
	if (smi.CurrWU()->GetNrDimensions() == 2)
		// subdivide native file-block dims into internal-tile dims that fit the UInt16 blockSize
		// params (Y < 0x401, X < 0x10000), keeping tiles aligned with file blocks (GridBlockSubdivide).
		smi.CurrWU()->SetRangeAsIPoint(0, 0, m_pImp->GetHeight(), m_pImp->GetWidth()
			, GridBlockSubdivide(m_pImp->GetHeight(), GetNativeTileSizeY(), 0x400)
			, GridBlockSubdivide(m_pImp->GetWidth(),  GetNativeTileSizeX(), 0xFFFF));
	else
	{
		if (!m_pImp->HasColorTable())
			return false; // cannot return Range of ValuesUnit if Tiff has no palette (assumed when more bits per pixel)
		smi.CurrWU()->SetRangeAsUInt64(0, m_pImp->GetClrImportant());
	}
	return true;
}

// Property description for Tif
void TiffSM::DoUpdateTree(const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const
{
	AbstrGridStorageManager::DoUpdateTree(storageHolder, curr, sm);
	if (sm == SyncMode::None)
		return;
	dms_assert(storageHolder);
	if (storageHolder != curr)
		return;
	auto curr_is_storable = curr->IsStorable();
	auto curr_has_calculator = curr->HasConfiguredCalcRule(); // #587: the read the engine installs is not a rule
	if (curr_is_storable && curr_has_calculator)
		return;
	const AbstrDataItem* configGridData = GetGridData(storageHolder).get();
	if (configGridData && configGridData->HasConfiguredCalcRule())
		return;

	UpdateMarker::ChangeSourceLock changeStamp( storageHolder, "DoUpdateTree");
	curr->SetFreeDataState(true);

	SharedStr projectionFileName = replaceFileExtension(GetNameStr().c_str(), "tfw");
	bool tfw_file_exists = IsFileOrDirAccessible(projectionFileName);

	// GridData item && GridPalette item
	const AbstrDataItem* gridData  = GetGridData(storageHolder, tfw_file_exists).get();
	const AbstrDataItem* paletteData = GetPaletteData(storageHolder).get();

	MG_CHECK( !gridData || !paletteData || gridData->GetAbstrValuesUnit()->UnifyDomain(paletteData->GetAbstrDomainUnit()) );
	
	if (gridData && gridData->HasConfiguredCalcRule()) // #587
		return;

	// An attribute that reads the raster itself has the raster unit of this storage manager as its grid domain,
	// which got its range and its georeference when CreateGridDataDomain made it, in every SyncMode (#1362). A
	// configured grid domain, the storage holder itself or its GridDomain, gets its georeference here. Asked for
	// before the storage is locked below, since CreateGridDataDomain opens the storage itself.
	AbstrUnit* gridDataDomainRW = GetGridDataDomainRW(curr);

	auto smi = this->GetMetaInfo(storageHolder, curr, StorageAction::read);
	if(!smi)
		return;

	auto sch = StorageCloseHandle(const_cast<TiffSM*>(this), std::move(smi));

	this->OpenForRead(*sch.MetaInfo());
	if (!this->m_pImp)
		return;

	if (!gridDataDomainRW || gridDataDomainRW == m_GridDomainUnit.get())
		return;
	auto uBase = FindProjectionBase(storageHolder, gridDataDomainRW);
	if (!uBase)
		return;
	ReadGeoReference(gridDataDomainRW, uBase.get(), storageHolder);
}

void TiffSM::ReadGeoReference(AbstrUnit* gridDomain, const AbstrUnit* uBase, const TreeItem* storageHolder) const
{
	assert(m_pImp);

	// Obtain pixel to world transformation obtained form GeoTiff tags
	auto pixel_to_world_transform = m_pImp->GetImageToWorldTransform();
	if (!pixel_to_world_transform.empty())
	{
		// The ModelTransformationTag can rotate; the projection built below is axis-aligned and took only
		// the scale and the origin, so a rotated GeoTIFF got a wrong georeference on its grid domain without
		// a word. gdal.grid builds the full affine transformation. Reading only the values stays possible.
		if (pixel_to_world_transform[1] != 0.0 || pixel_to_world_transform[2] != 0.0)
			throwErrorF("tif", "{} has a rotated georeference, which the tif storage manager cannot give its grid domain; read it with gdal.grid"
				, GetNameStr());
		uBase->UpdateMetaInfo();
		DPoint factor = rowcol2dms_order<Float64>(pixel_to_world_transform[3], pixel_to_world_transform[0]);
		DPoint offset = rowcol2dms_order<Float64>(pixel_to_world_transform[5], pixel_to_world_transform[4]);
		gridDomain->SetProjection(new UnitProjection(AsUnit(uBase->GetCurrUltimateItem()).get(), offset, factor));
		return;
	}

	// Final straw, get pixel to world transformation from .tfw file
	ReadGeoRefFile(replaceFileExtension(GetNameStr().c_str(), "tfw"), gridDomain, uBase);
}

// Register
IMPL_DYNC_STORAGECLASS(TiffSM, "tif")
