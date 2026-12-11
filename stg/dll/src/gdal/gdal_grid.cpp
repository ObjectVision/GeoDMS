// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "StoragePCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// GdalGridSM: the GDAL raster storage manager -- reading and writing grid
// data and palettes through GDAL raster bands.

// *****************************************************************************
//
// Implementations of GdalGridSM
//
// *****************************************************************************

#include "gdal_base.h"
#include "gdal_grid.h"

#include "set/VectorFunc.h"  // vector_resize
#include "vt/CheckedCalc.h" // CheckedMul

#include <charconv>
#include "utl/Environment.h"
#include "utl/FileSystem.h" // ConvertDmsFileName, see issue #367

#include <gdal_priv.h>

#include "TicPropDefConst.h"

#include "act/UpdateMark.h"
#include "dbg/debug.h"
#include "dbg/SeverityType.h"
#include "vt/Conversions.h"
#include "geom/PointOrder.h"
#include "vt/Round.h"
#include "xct/DmsException.h"
#include "cpc/EndianConversions.h"

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "AbstrUnit.h"
#include "TreeItemContextHandle.h"
#include "Projection.h"
#include "ViewPortInfoEx.h"

#include "Unit.h"
#include "UnitClass.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "stg/StorageClass.h"

#include <mutex>
#include <optional>
#include <set>
#include <sstream>

// ------------------------------------------------------------------------
// Implementation of the abstact storagemanager interface
// ------------------------------------------------------------------------
GdalGridSM::~GdalGridSM()
{
	CloseStorage();
	dms_assert(m_hDS == nullptr);
}

void GdalGridSM::DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode) const
{
	DBG_START("GdalGridSM", "OpenStorage", true);
	dms_assert(m_hDS == nullptr);
	if (rwMode != dms_rw_mode::read_only && !IsWritableGDAL())
		throwErrorF("gdal.grid", "Cannot use storage manager {} with readonly type {} for writing data"
			, smi.StorageManager()->GetFullName().c_str()
			, smi.StorageManager()->GetClsName().c_str()
		);
	m_hDS = Gdal_DoOpenStorage(smi, rwMode, GDAL_OF_RASTER, false);
	if (!m_CachedBlockSizeX && !m_CachedBlockSizeY) {
		if (auto first_band = m_hDS->GetRasterBand(1)) {
			int x, y;
			first_band->GetBlockSize(&x, &y);
			m_CachedBlockSizeX = x;
			m_CachedBlockSizeY = y;
		}
	}
}

void GdalGridSM::EnsureBlockSizeCached() const
{
	if (m_CachedBlockSizeX || m_CachedBlockSizeY)
		return;
	if (m_hDS) {
		if (auto first_band = m_hDS->GetRasterBand(1)) {
			int x, y;
			first_band->GetBlockSize(&x, &y);
			m_CachedBlockSizeX = x;
			m_CachedBlockSizeY = y;
		}
		return;
	}
	try {
		GDAL_ErrorFrame frame;
		// Convert the internal file:// UNC encoding back to a native path for GDAL. See issue #367.
		GDALDatasetHandle ds(static_cast<GDALDataset*>(GDALOpenEx(ConvertDmsFileName(GetNameStr()).c_str(), GDAL_OF_RASTER, nullptr, nullptr, nullptr)));
		if (ds) {
			if (auto first_band = ds->GetRasterBand(1)) {
				int x, y;
				first_band->GetBlockSize(&x, &y);
				m_CachedBlockSizeX = x;
				m_CachedBlockSizeY = y;
			}
		}
	} catch (...) {}
}

UInt32 GdalGridSM::GetNativeTileSizeX() const
{
	EnsureBlockSizeCached();
	return m_CachedBlockSizeX;
}
UInt32 GdalGridSM::GetNativeTileSizeY() const
{
	EnsureBlockSizeCached();
	return m_CachedBlockSizeY;
}

void GdalGridSM::DoCloseStorage(bool mustCommit) const
{
	DBG_START("GdalGridSM", "DoCloseStorage", true);
	dms_assert(m_hDS);

	m_hDS = nullptr; // calls GDALClose
}

// STG-A17: a raster without a colour table has a null one, which was dereferenced, and a table with more
// entries than the PaletteData domain was written past it. As TiffSM::ReadPalette: the entries the table
// has, clamped to the domain, and 0 for the rest of the domain.
bool GdalGridSM::ReadPalette(AbstrDataObject* ado)
{
	MG_USERCHECK2(this->m_hDS->GetRasterCount() >= 1, "gdal.grid: PaletteData of a dataset without a raster band");
	auto rBand = this->m_hDS->GetRasterBand(1);
	MG_CHECK(rBand);

	SizeT nrElems = ado->GetTiledRangeData()->GetRangeSize();
	const GDALColorTable* ct = rBand->GetColorTable();
	SizeT nrColors = ct ? Min<SizeT>(Max<int>(ct->GetColorEntryCount(), 0), nrElems) : 0;

	SizeT i = 0;
	for (; i != nrColors; ++i)
	{
		const GDALColorEntry* ce = ct->GetColorEntry(int(i));
		ado->SetValueAsUInt32(i, ce ? CombineRGB(ce->c1, ce->c2, ce->c3) : 0);
	}
	for (; i != nrElems; ++i)
		ado->SetValueAsUInt32(i, 0);

	return true;
}

FileResult GdalGridSM::ReadDataItem(StorageMetaInfoPtr smi, AbstrDataObject* borrowedReadResultHolder, tile_id t)
{
	assert(IsOpen());

	AbstrDataItem* adi = smi->CurrWD();

	if (smi->CurrRD()->GetNameID() == PALETTE_DATA_ID) // the configured item names what is read; adi may be a nameless cache item (#587)
		return FileResult::require(ReadPalette(borrowedReadResultHolder), "Error reading PaletetData");

	if (HasGridDomain(adi))
	{
		// Collect zoom info
		const GridStorageMetaInfo* gbr = debug_cast<const GridStorageMetaInfo*>(smi.get());

		auto vpi = gbr->m_VPIP.value().GetViewportInfoEx(t, smi);

		if (vpi.GetCountColor() != -1)
			ReadGridCounts(vpi, borrowedReadResultHolder, t, gbr->m_SqlString, smi);
		else
			ReadGridData  (vpi, borrowedReadResultHolder, t, gbr->m_SqlString, smi);
	}

	return {};
}

// ------------------------------------------------------------------------
// GDalGridImp
// ------------------------------------------------------------------------


GDalGridImp::GDalGridImp(GDALDataset* hDS, const AbstrDataObject* ado, UPoint viewPortSize, SharedStr sqlBandSpecification, StorageMetaInfoPtr smi)
	: m_hDS(hDS)
	, m_RasterBand(GetRasterBand(sqlBandSpecification))
	, m_ValueClassID(ado->GetValueClass()->GetValueClassID())
	, m_ViewPortSize(viewPortSize)
{
	MG_CHECK(m_RasterBand);
	auto rasterDataType = m_RasterBand->GetRasterDataType();
	auto valueClass = ado->GetValueClass();
	auto geoDmsDataType = gdalRasterDataType(valueClass->GetValueClassID(), false);
	if (rasterDataType != geoDmsDataType)
		if (rasterDataType != GDT_Byte || geoDmsDataType != GDT_UInt32 || hDS->GetRasterCount() != 4)
		{
			// Warn once per combination of (filename, rasterDataType, valueClassID) rather than once
			// per tile: a GDalGridImp is constructed for every tile read, and each tile may open a
			// new GDALDataset instance. Those tile reads run on the worker threads, through as many
			// reader clones of a random-access storage, so this cache is reached concurrently and
			// carries its own lock. The unguarded set it replaces was a data race, a find against
			// another thread's insert, which any values type mismatch on a many-tiled grid hits.
			using WarningKey = std::tuple<std::string, GDALDataType, ValueClassID>;
			static std::mutex s_IssuedWarningsMutex;
			static std::set<WarningKey> s_IssuedWarnings;

			auto warningKey = WarningKey(hDS->GetDescription(), rasterDataType, valueClass->GetValueClassID());
			{
				std::lock_guard lock(s_IssuedWarningsMutex);
				if (!s_IssuedWarnings.insert(std::move(warningKey)).second) // the insert says whether this thread is the one that claimed the warning
					return;
			}

			reportF(SeverityTypeID::ST_Warning, "gdal.grid: different value types. Storage contains {} values while GeoDms expects {} values"
				, GDALGetDataTypeName(rasterDataType)
				, valueClass->GetNameID()
			);
		}
}

// A run of decimal digits from a band specification or from file metadata, as T. std::stoi threw
// std::invalid_argument on an empty string and std::out_of_range on a long one, neither naming what was read.
template <typename T>
static T ParseDigits(const std::string& digits, CharPtr what)
{
	T result = 0;
	auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), result);
	if (ec != std::errc() || ptr != digits.data() + digits.size())
		throwErrorF("gdal.grid", "{} '{}' is not a number from 0 to {}", what, digits, MAX_VALUE(T));
	return result;
}

std::vector<int> GDalGridImp::UnpackBandIndicesFromValue(std::string value)
{
	std::string bandIndiceString;
	std::vector<int> bandIndices;
	for (std::string::size_type i = 0; i < value.size(); i++)
	{
		if (std::isdigit(static_cast<unsigned char>(value[i])))
			bandIndiceString+=value[i];
		else
		{
			if (!bandIndiceString.empty())
			{
				bandIndices.push_back(ParseDigits<int>(bandIndiceString, "band index"));
				bandIndiceString.clear();
			}
		}
	}
	// a value that ends in a digit; one that ends otherwise, such as "(1,2)", gave std::stoi("") and threw
	if (!bandIndiceString.empty())
		bandIndices.push_back(ParseDigits<int>(bandIndiceString, "band index"));
	return bandIndices;
}

std::vector<int> GDalGridImp::InterpretSqlBandSpecification(SharedStr sqlBandSpecification)
{
	std::vector<int> bandIndices;
	if (not sqlBandSpecification.empty()) 
	{
		if (std::string(sqlBandSpecification.c_str()).find('=') == std::string::npos)
			return bandIndices;

		std::string value = CPLParseNameValue(sqlBandSpecification.c_str(), nullptr);
		bandIndices = UnpackBandIndicesFromValue(value);
	}
	return bandIndices;
}

GDALRasterBand* GDalGridImp::GetRasterBand(SharedStr sqlBandSpecification)
{
	auto bandIndices = InterpretSqlBandSpecification(sqlBandSpecification);
	if (bandIndices.empty())
		return m_hDS->GetRasterBand(1); // default to first band

	// a band the dataset does not have gave a null band and then a failed internal check
	auto nrBands = m_hDS->GetRasterCount();
	if (bandIndices[0] < 1 || bandIndices[0] > nrBands)
		throwErrorF("gdal.grid", "band {} is asked for, but {} has {} band(s), numbered from 1", bandIndices[0], m_hDS->GetDescription(), nrBands);
	return m_hDS->GetRasterBand(bandIndices[0]);
}

std::vector<GDALRasterBand*> GDalGridImp::GetRasterBands(SharedStr sqlBandSpecification)
{
	std::vector<GDALRasterBand*> poBands;
	return poBands;
}


UInt32 GDalGridImp::GetWidth() const { return m_RasterBand->GetXSize(); }
UInt32 GDalGridImp::GetHeight() const { return m_RasterBand->GetYSize(); }
UPoint GDalGridImp::GetTileSize() const {
	int x, y;
	m_RasterBand->GetBlockSize(&x, &y);
	return shp2dms_order(x, y);
}

UInt32 GDalGridImp::GetNrBitsPerPixel() const { return GDALGetDataTypeSize(gdalRasterDataType(m_ValueClassID)); }
SizeT GDalGridImp::GetTileByteWidth() const {
	return (SizeT(GetTileSize().X()) * GetNrBitsPerPixel() + 7) / 8;
}
SizeT GDalGridImp::GetTileByteSize() const {
	return GetTileByteWidth() * GetTileSize().Y();
}

/*template <typename T>
CPLErr ReadMultiBandTileNaive(void* stripBuff, UInt32 tile_x, UInt32 tile_y, UInt32 sx, UInt32 sy, UInt32 nBandCount) const
{
	auto tilewh = GetTileSize();
	auto poBandsData = std::vector<std::vector<T>>();
	for (int i = 0; i < nBandCount; i++) {
		auto tempBand = m_hDS->GetRasterBand(i + 1); // starting at 1
		std::vector<T> tile_i(tilewh.X() * tilewh.Y());
		ReadSingleBandTile<T>(&tile_i[0], tile_x, tile_y, sx, sy, tempBand);
		poBandsData.push_back(std::move(tile_i));
	}

	char* b = (char*)stripBuff; // TODO: improve naive implementation below
	for (int yIndex = 0; yIndex < tilewh.Y(); yIndex++)
	{
		for (int xIndex = 0; xIndex < tilewh.X(); xIndex++)
		{
			for (int bandIndex = 0; bandIndex < nBandCount; bandIndex++)
			{
				std::memcpy(b, &poBandsData[bandIndex][xIndex + yIndex * sx], 1);
				b++;
			}
		}
	}
	return CE_None;
}*/

CPLErr GDalGridImp::ReadSingleBandTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y, UInt32 sx, UInt32 sy, GDALRasterBand* m_RasterBand) const
{
	GDAL_ErrorFrame x;
	auto resultCode = m_RasterBand->RasterIO(GF_Read,
		tile_x, tile_y,
		sx, sy,
		stripBuff,
		sx, sy,
		gdalRasterDataType(m_ValueClassID),
		0,					//nPixelSpace,
		GetTileByteWidth()  //nLineSpace,
	);

	// apply color table
	auto color_table = m_RasterBand->GetColorTable();
	if (!color_table)
		return resultCode;

	auto color_count = color_table->GetColorEntryCount();
	
	// TODO: implement

	return resultCode;
}

CPLErr GDalGridImp::ReadInterleavedMultiBandTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y, UInt32 sx, UInt32 sy, UInt32 nBandCount) const
{
	GDAL_ErrorFrame x;
	auto tilewh = GetTileSize();
	auto resultCode = m_hDS->RasterIO(GF_Read,
		tile_x, tile_y,
		sx, sy,
		stripBuff,
		sx, sy,
		GDT_Byte,			
		nBandCount,
		NULL,						// panBandMap
		nBandCount,					// nPixelSpace,
		SizeT(nBandCount) * tilewh.X(),	// nLineSpace
		1,							// nBandSpace
		NULL						// psExtraArg
	);

	return resultCode;//resultCode;
}

SizeT GDalGridImp::ReadTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y, UInt32 strip_y, SizeT tileByteSize) const
{
	MG_CHECK(tile_x < GetWidth()); UInt32 sx = Min<UInt32>(GetTileSize().X(), GetWidth() - tile_x);
	MG_CHECK(tile_y < GetHeight()); UInt32 sy = Min<UInt32>(GetTileSize().Y(), GetHeight() - tile_y);
	MG_CHECK(GetTileByteSize() <= tileByteSize);

	UPoint tileSize = GetTileSize();
	auto resultCode = CE_None;
	auto nBandCount = m_hDS->GetRasterCount();
	auto bandType = m_RasterBand->GetRasterDataType();

	if (bandType == GDT_Byte && nBandCount == 4 && m_ValueClassID == ValueClassID::VT_UInt32) // interleaved UInt32 four bands of type GDT_Byte
		resultCode = ReadInterleavedMultiBandTile(stripBuff, tile_x, tile_y, sx, sy, nBandCount);
	else // single band
		resultCode = ReadSingleBandTile(stripBuff, tile_x, tile_y, sx, sy, m_RasterBand);

	if (resultCode != CE_None) // used to be an assert, i.e. a silently garbage tile in Release
		throwErrorF("gdal.grid", "reading tile ({}, {}) failed: {}", tile_x, tile_y, CPLGetLastErrorMsg());
	return GetTileByteSize();
}

Int32 GDalGridImp::WriteTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y)
{
	MG_CHECK(tile_x < GetWidth()); UInt32 sx = Min<UInt32>(GetTileSize().X(), GetWidth() - tile_x);
	MG_CHECK(tile_y < GetHeight()); UInt32 sy = Min<UInt32>(GetTileSize().Y(), GetHeight() - tile_y);

	auto tileByteSize = GetTileByteSize();

	GDAL_ErrorFrame x;
	auto resultCode = m_RasterBand->RasterIO(GF_Write,
		tile_x, tile_y,
		sx, sy,
		stripBuff,
		sx, sy,
		gdalRasterDataType(m_ValueClassID),
		0, //nPixelSpace,
		GetTileByteWidth()  //nLineSpace,
	);
	if (resultCode != CE_None)
		throwErrorF("gdal.grid", "writing tile ({}, {}) failed: {}", tile_x, tile_y, CPLGetLastErrorMsg());
	return tileByteSize;
}

void GDalGridImp::UnpackCheck(UInt32 nrDmsBitsPerPixel, UInt32 nrRasterBitsPerPixel, CharPtr functionName, CharPtr direction, CharPtr dataSourceName) const
{
	if (nrRasterBitsPerPixel == nrDmsBitsPerPixel)
		return;
	if (nrDmsBitsPerPixel >= 8)
		return;
	if (nrDmsBitsPerPixel == 1 && nrRasterBitsPerPixel == 8)
		return;
	if (nrDmsBitsPerPixel == 4 && nrRasterBitsPerPixel == 8)
		return;
	throwErrorF(functionName, "TifImp cannot convert {} bits DMS data {} {} bits raster data of {}"
		, nrDmsBitsPerPixel, direction, nrRasterBitsPerPixel
		, dataSourceName
	);
}

template <int N>
void GDalGridImp::UnpackStrip(bit_iterator<N, bit_block_t> pixelData, void* stripBuff, UInt32 nrBitsPerPixel, Int32& currNrProcesedBytes, UInt32 nrBytesPerRow, UInt32 tw, UInt32 th, UInt32 tw_aligned, bit_value<N> defaultColor) const
{
	constexpr bit_block_t bint_mask = ((1 << N) - 1);

	if (nrBitsPerPixel == 8)
	{
		UInt32 nrReadRows = (currNrProcesedBytes + nrBytesPerRow - 1) / nrBytesPerRow;
		char* byteBuff = reinterpret_cast<char*>(stripBuff);
		for (; th; --th, byteBuff += nrBytesPerRow)
		{
			for (UInt32 i = 0; i != tw; ++i)
				if constexpr (N == 1)
					*pixelData++ = (byteBuff[i] != 0); // as bool(uint8) and the tif read: the lowest bit made 2 and 254 false (STG-A12)
				else
					*pixelData++ = byteBuff[i] & bint_mask;
			pixelData += (tw_aligned - tw);
		}

		// the bytes of the read rows in the strip, whose rows hold tw_aligned pixels; counted from the bytes of the
		// file, the caller took the end of the last read row for unread and filled it with the default (STG-A12)
		currNrProcesedBytes = (N * nrReadRows * tw_aligned + 7) / 8;
	}
}

void GDalGridImp::UnpackStrip(UInt32* pixelData, void* stripBuff, UInt32 nrBitsPerPixel, Int32& currNrProcesedBytes, UInt32 nrBytesPerRow, UInt32 tw, UInt32 th, UInt32 tw_aligned, UInt32 defaultColor)  const
{
/*
	if (m_RasterBand->GetRasterDataType() == GDT_UInt32)
	{
		if (defaultColor != UNDEFINED_VALUE(UInt32))
		{
			auto nrValues = currNrProcesedBytes / 4;
			while (nrValues--)
			{
				if (*pixelData == UNDEFINED_VALUE(UInt32))
					*pixelData = defaultColor;
				++pixelData;
			}
		}
	}
*/
}

void GDalGridImp::SetDataMode(UInt32 bitsPerSample, UInt32 samplesPerPixel, bool hasPalette, SAMPLEFORMAT sampleFormat)
{
		MG_CHECK(bitsPerSample * samplesPerPixel == GetNrBitsPerPixel());
}

void GDalGridImp::SetWidth(auto width)
{
	MG_CHECK(width == GetWidth());
}

void GDalGridImp::SetHeight(auto height)
{
	MG_CHECK(height == GetHeight());
}

void GDalGridImp::SetTiled()
{
//		m_hDS->SetMetadataItem()
//		TIFFSetFieldBit(m_TiffHandle, FIELD_TILEDIMENSIONS);
//		TIFFSetField(m_TiffHandle, TIFFTAG_TILEWIDTH, UInt32(256));
//		TIFFSetField(m_TiffHandle, TIFFTAG_TILELENGTH, UInt32(256));
}

void GdalGridSM::ReadGridData(StgViewPortInfo& vpi, AbstrDataObject* ado, tile_id t, SharedStr sqlBandSpecification, StorageMetaInfoPtr smi)
{
	MG_USERCHECK(m_hDS->GetRasterCount() >=  1 );

	GDalGridImp imp(m_hDS, ado, Size(vpi.GetViewPortExtents()), sqlBandSpecification, smi);
	Grid::ReadGridData(imp, vpi, ado, t, GetNameStr().c_str());
}

void GdalGridSM::ReadGridCounts(StgViewPortInfo& vpi, AbstrDataObject* ado, tile_id t, SharedStr sqlBandSpecification, StorageMetaInfoPtr smi)
{
	MG_USERCHECK(m_hDS->GetRasterCount() >= 1);

	GDalGridImp imp(m_hDS, ado, Size(vpi.GetViewPortExtents()), sqlBandSpecification, smi);
	Grid::ReadGridCounts(imp, vpi, ado, t, GetNameStr().c_str());
}

FileResult GdalGridSM::WriteDataItem(StorageMetaInfoPtr&& smi)
{
	auto adi = smi->CurrRD();

	if (auto r = FileResult::require(HasGridDomain(adi.get()), "HasGridDomain failed"); !r)
		return r;

	auto gridStorageDomain = AsDynamicUnit(smi->StorageHolder());
	if (gridStorageDomain)
		if (auto r = FileResult::require(adi->GetAbstrDomainUnit()->UnifyDomain(gridStorageDomain), "UnifyDomain failed"); !r)
			return r;

	auto storageHolder = smi->StorageHolder();

	StorageWriteHandle storageHandle(this, std::move(smi));
	assert(IsOpen());

	MG_CHECK(m_hDS->GetRasterCount() >= 1);

	auto x = m_hDS->GetRasterXSize();
	auto y = m_hDS->GetRasterYSize();

	GDalGridImp imp(m_hDS, adi->GetCurrRefObj().get(), shp2dms_order(x, y), SharedStr(""), storageHandle.MetaInfo());
	ViewPortInfoProvider vpip(storageHolder, adi.get(), false, true);

	Grid::WriteGridData(imp, vpip.GetViewportInfoEx(no_tile, storageHandle.MetaInfo()), storageHolder, adi.get(), adi->GetCurrRefObj()->GetValuesType(), HasPaletteData(storageHolder), GetNameStr().c_str());
	return {};
}


bool GdalGridSM::ReadUnitRange(const StorageMetaInfo& smi) const
{
	assert(IsOpen());

	int x = m_hDS->GetRasterXSize();
	int y = m_hDS->GetRasterYSize();

	FixedContextHandle exceptionContext("while reading the extents of raster data; consider another values type for this grid-domain such as IPoint");

	// subdivide native file-block dims into internal-tile dims that fit the UInt16 blockSize
	// params (Y < 0x401, X < 0x10000), keeping tiles aligned with file blocks (GridBlockSubdivide).
	smi.CurrWU()->SetRangeAsIPoint(0, 0, y, x
		, GridBlockSubdivide(y, GetNativeTileSizeY(), 0x400)
		, GridBlockSubdivide(x, GetNativeTileSizeX(), 0xFFFF));

	return true;
}

bool GdalGridSM::WriteUnitRange(StorageMetaInfoPtr&& smi)
{
	return smi->CurrRU().get() == smi->StorageHolder();
}

prop_tables GdalGridSM::GetPropTables(const TreeItem* storageHolder, TreeItem* curr) const
{
	prop_tables grid_dataset_properties;

	// Filename
	auto grid_dataset_filename = GetNameStr();
	grid_dataset_properties.push_back({ 0, {GetTokenID_mt("Filename"), grid_dataset_filename} });

	GDAL_ErrorFrame gdal_error_frame;
	// A dataset of its own, as in GdalVectSM::GetPropTables: this runs on the GUI thread and must
	// not open or close the m_hDS a reader of the same storage may be using.
	DetachedGdalMetaInfo smi(storageHolder, curr);
	auto hDS = Gdal_DoOpenStorage(smi, dms_rw_mode::read_only, 0, false);

	// Raster xy size
	auto raster_x_size = hDS->GetRasterXSize();
	auto raster_y_size = hDS->GetRasterYSize();
	grid_dataset_properties.push_back({ 1, {GetTokenID_mt("Size"), AsString(raster_x_size) + "," + AsString(raster_y_size)}});

	auto ds_metainfo_image_structure = hDS->GetMetadata("IMAGE_STRUCTURE");
	if (ds_metainfo_image_structure)
	{
		// Compression
		auto compression_method = SharedStr(CSLFetchNameValue(ds_metainfo_image_structure, "COMPRESSION"));
		grid_dataset_properties.push_back({ 1, {GetTokenID_mt("Compression"), compression_method} });

		// NBits
		auto number_of_bits = SharedStr(CSLFetchNameValue(ds_metainfo_image_structure, "NBITS"));
		if (!number_of_bits.empty())
			grid_dataset_properties.push_back({ 1, {GetTokenID_mt("Bits per pixel"), number_of_bits} });
	}




	// Spatial reference
	auto srs = hDS->GetSpatialRef();
	if (srs)
	{
		char* pszWKT = nullptr;
		srs->exportToPrettyWkt(&pszWKT, false);
		grid_dataset_properties.push_back({ 1, {GetTokenID_mt("Spatial reference"), SharedStr(pszWKT)} });
		CPLFree(pszWKT);
	}

	// Bands
	auto bands = hDS->GetBands();
	grid_dataset_properties.push_back({ 1, {GetTokenID_mt("Number of bands"), AsString(bands.size())} });

	int band_index = 0;
	for (auto band : bands)
	{
		grid_dataset_properties.push_back({ 2, {GetTokenID_mt("Band #"), AsString(band_index++)} });
		auto raster_data_type = GDALGetDataTypeName(band->GetRasterDataType());
		grid_dataset_properties.push_back({ 3, {GetTokenID_mt("Value type"), SharedStr(raster_data_type)} });
	}

	return grid_dataset_properties;
}

struct netCDFSubdatasetInfo
{
	UInt32 nx = 0;
	UInt32 ny = 0;
	UInt32 nz = 0;
	ValueClassID vc = ValueClassID::VT_Unknown;
};

std::string GetNetCDFItemName(std::string rawItemName)
{
	return rawItemName.substr(rawItemName.find_last_of(":") + 1);
}

SizeT stripDimFromStr(std::string subDatasetItem, int dim)
{
	std::string word = "";
	int cur_dim = 0;
	auto value = std::string(CPLParseNameValue(subDatasetItem.c_str(), nullptr));
	for (auto it = value.cbegin(); it != value.cend(); ++it) {
		if (*it >= '0' && *it <= '9') // to confirm it's a digit 
			word += *it;
		else
		{
			if (cur_dim == dim && not word.empty())
				return ParseDigits<SizeT>(word, "dimension size");

			if (not word.empty())
			cur_dim++;
			word = "";
		}
	}
	throwErrorF("GDAL", "Unable to find size indication for dimension {} in dimension string '{}' in identification '{}'", dim, value, subDatasetItem);
}

netCDFSubdatasetInfo GetNetCDFSubdatasetInfo(std::string subDatasetItem)
{
	netCDFSubdatasetInfo netcdf_info;
	netcdf_info.nx = stripDimFromStr(subDatasetItem, 2);
	netcdf_info.ny = stripDimFromStr(subDatasetItem, 1);
	netcdf_info.nz = stripDimFromStr(subDatasetItem, 0);

	return netcdf_info;
}

// Property description for Tif
void GdalGridSM::DoUpdateTree(const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const
{
	if (dynamic_cast<const GdalWritableGridSM*>(this))
		return;

	AbstrGridStorageManager::DoUpdateTree(storageHolder, curr, sm);

	if (sm == SyncMode::None)
		return;
	assert(storageHolder);
	if (storageHolder != curr)
		return;
	if (curr->IsStorable() && curr->HasConfiguredCalcRule()) // #587
		return;

	UpdateMarker::ChangeSourceLock changeStamp( storageHolder, "DoUpdateTree");
	curr->SetFreeDataState(true);

	AbstrUnit* gridDataDomain = GetGridDataDomainRW(curr);
	if (!gridDataDomain)
		return;

	// An attribute that reads the raster itself has the raster unit of this storage manager as its grid domain,
	// which got its range and its georeference when CreateGridDataDomain made it, in every SyncMode (#1362), and
	// gets no GridData (#1354). A configured grid domain, the storage holder itself or its GridDomain, gets them here.
	if (gridDataDomain == m_GridDomainUnit.get())
		return;

	// A read-only gdal.grid whose domain and values unit are fully configured must not fail
	// metadata determination merely because its backing file cannot be opened yet - e.g. a
	// write-back base-data product that has not been generated. The open below only serves to
	// read band-type and projection from the file; when the source is absent/unreadable there is
	// nothing to read and the configured metadata suffices. Defer the physical open to data-read
	// time instead of failing the whole subtree (and its not-yet-run producer) at browse time.
	// mustRememberFailure=false so a failed open rethrows plainly (no MetaInfo failure stamped on
	// the holder); we then swallow it and return. Mirrors OpenForWrite()'s DoesExist() branch and
	// TiffSM::DoUpdateTree's graceful return on a missing source.
	std::optional<StorageReadHandle> storageHandle;
	try {
		storageHandle.emplace(const_cast<GdalGridSM*>(this), storageHolder, curr, StorageAction::updatetree, false);
	}
	catch (...) {
		return;
	}

	// Construct GridData if unavailable, but only over a grid domain that the configuration holds: the storage
	// holder itself as a grid unit, or its GridDomain sub-unit. An attribute that reads the raster is the grid
	// data itself, as with tif; for it GetGridDataDomainRW gives the storage manager's own unit for the file's
	// raster. That unit is not in the tree and its key carries no range, while the read of a GridData takes its
	// domain from that key; such a GridData fails with "cannot create a DataArray for an unspecified domain" (#1354).
	if (storageHolder->DoesContain(gridDataDomain) && !GetGridData(curr))
	{
		const AbstrUnit* vu = nullptr;
		try {
			GDAL_ErrorFrame frame;
			auto number_of_bands = m_hDS->GetRasterCount();
			auto first_band = m_hDS->GetRasterBand(1);
			if (!first_band)
				return;
			auto first_band_datatype = first_band->GetRasterDataType();
			if (number_of_bands==4 && first_band_datatype ==GDT_Byte)
			{
				vu = Unit<UInt32>::GetStaticClass()->CreateDefault(); // interleaved reading
			}
			else
			{
				switch (first_band_datatype) // TODO: Take sql band specification into account
				{
				case GDT_Byte: vu = Unit<UInt8>::GetStaticClass()->CreateDefault(); break;
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 7, 0)
				case GDT_Int8: vu = Unit<Int8>::GetStaticClass()->CreateDefault(); break;
#endif
				case GDT_UInt16: vu = Unit<UInt16>::GetStaticClass()->CreateDefault(); break;
				case GDT_Int16: vu = Unit<Int16>::GetStaticClass()->CreateDefault(); break;
				case GDT_UInt32: vu = Unit<UInt32>::GetStaticClass()->CreateDefault(); break;
				case GDT_Int32: vu = Unit<Int32>::GetStaticClass()->CreateDefault(); break;
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 5, 0)
				case GDT_UInt64: vu = Unit<UInt64>::GetStaticClass()->CreateDefault(); break;
				case GDT_Int64: vu = Unit<Int64>::GetStaticClass()->CreateDefault(); break;
#endif
				case GDT_Float32: vu = Unit<Float32>::GetStaticClass()->CreateDefault(); break;
				case GDT_Float64: vu = Unit<Float64>::GetStaticClass()->CreateDefault(); break;
				default: throwErrorF("gdal.grid", "Cannot convert raster GDALDataType {} to GeoDMS values unit.", first_band_datatype); return;
				}
			}
			auto gdal_vc = ValueComposition::Single;

			auto gridData = CreateDataItem(curr, GRID_DATA_ID, gridDataDomain, vu, gdal_vc);

			frame.ThrowUpWhateverCameUp();
		}
		catch (...)
		{
			gridDataDomain->CatchFail(FailType::MetaInfo);
		}
	}

	// Get or create projection base
	auto uBase = FindProjectionBase(storageHolder, gridDataDomain);
	if (!uBase)
		uBase = FindProjectionBase(curr, gridDataDomain);

	if (!uBase && storageHolder==curr)
	{
		try 
		{
			GDAL_ErrorFrame frame;
			
			const OGRSpatialReference* spatial_ref = m_hDS->GetSpatialRef();
			if (!spatial_ref)
				spatial_ref = m_hDS->GetGCPSpatialRef();

			if (spatial_ref)
			{
				CplString psz_wkt;
				auto result = spatial_ref->exportToWkt(&psz_wkt.m_Text);

				if (result == OGRERR_NONE)
				{
					// TODO: implement 
					/*uBase = Unit<UInt32>::GetStaticClass()->CreateUnit(curr, GetTokenID_st(SR_NAME));

					auto spatial_ref_src = SharedStr(psz_wkt.m_Text);
					auto spatialref_item = uBase->GetCurrRefItem();
					const_cast<TreeItem*>(spatialref_item)->SetExpr(spatial_ref_src);
					curr->SetDescr(spatialref_item->GetFullName());*/
				}
			}
		}
		catch (...)
		{
			gridDataDomain->CatchFail(FailType::MetaInfo);
		}
	}

	// Get pixel to world coordinates transformation
	if (uBase && IsOpen())
	{
		try {
			ReadGeoReference(gridDataDomain, uBase.get(), curr);
		}
		catch (...)
		{
			gridDataDomain->CatchFail(FailType::MetaInfo);
		}
	}
}

void GdalGridSM::ReadGeoReference(AbstrUnit* gridDomain, const AbstrUnit* uBase, const TreeItem* storageHolder) const
{
	assert(IsOpen());
	if (!m_hDS->GetRasterCount())
		return;

	GDAL_ErrorFrame frame;
	gdal_transform gdalTr;

	// Pixel- to world coordinates transformation
	m_hDS->GetGeoTransform(gdalTr);
	gridDomain->SetProjection(new UnitProjection(uBase, GetTransformation(gdalTr)));
	m_hDS.UpdateBaseProjection(storageHolder, uBase);

	frame.ThrowUpWhateverCameUp();
}

// *****************************************************************************

// A tile or legend image that the WMTS / WMS layers downloaded; its header is not trusted. Tiles are 256 or
// 512 pixels on a side; a header that declares more than this, or nothing, is corrupt or made up, and its
// buffer of width x height bytes per band is not allocated.
static constexpr int MAX_SIMPLE_GRID_SIDE = 4096;

void ReadBand(GDALRasterBand* m_RasterBand, GDAL_SimpleReader::band_data& buffer)
{
	auto width = m_RasterBand->GetXSize();
	auto height = m_RasterBand->GetYSize();
	MG_USERCHECK2(width > 0 && height > 0 && width <= MAX_SIMPLE_GRID_SIDE && height <= MAX_SIMPLE_GRID_SIDE
		, "a downloaded map tile declares a size of zero or above 4096 x 4096 pixels; it is corrupt: delete it so that it is downloaded again");

	vector_resize(buffer, CheckedMul<SizeT>(width, height, false));

	GDAL_ErrorFrame x;
	auto resultCode = m_RasterBand->RasterIO(GF_Read,
		0, 0, // roi offset
		width, height, // roi size
		&buffer[0],
		width, height, // buffer size
		gdalRasterDataType(ValueClassID::VT_UInt8),
		0, //nPixelSpace,
		0 //nLineSpace
	);
	if (resultCode != CE_None)
		throwErrorF("gdal.grid", "reading a band failed: {}", CPLGetLastErrorMsg());
}

struct SimpleGridDriverNames : CPLStringList
{
	SimpleGridDriverNames()
	{
		AddString("JPEG");
		AddString("PNG");
		AddString("GTiff");
		AddString("BMP");
	}
};

const SimpleGridDriverNames& GetSimpleGridDataDriverNames()
{
	static SimpleGridDriverNames result;
	return result;
}

WPoint GDAL_SimpleReader::ReadGridData(CharPtr fileName, buffer_type& buffer)
{
	GDAL_ErrorFrame frame;
	GDALDatasetHandle dsHnd = GDALDataset::FromHandle(GDALOpenEx(fileName, GA_ReadOnly, GetSimpleGridDataDriverNames(), nullptr, nullptr));
	if (!dsHnd)
	{
		reportD(SeverityTypeID::ST_Warning, "Failed to open wmts tile, likely due to a corrupted download, delete the file for redownload.");
		return WPoint();
	}

	auto number_of_raster_bands = dsHnd->GetRasterCount();

	auto rBand = dsHnd->GetRasterBand(1);

	MG_CHECK(rBand); 
	ReadBand(rBand, buffer.redBand);

	auto size = buffer.redBand.size();
	vector_resize(buffer.combinedBands, size);
	if (number_of_raster_bands > 2) // Red Green Blue, at least.
	{
		auto gBand = dsHnd->GetRasterBand(2);
		auto bBand = dsHnd->GetRasterBand(3);
		
		ReadBand(gBand, buffer.greenBand);
		ReadBand(bBand, buffer.blueBand);

		MakeMin(size, buffer.greenBand.size());
		MakeMin(size, buffer.blueBand.size());

		SizeT i = 0;
		if (number_of_raster_bands > 3) // also a transparency band ?
		{
			auto tBand = dsHnd->GetRasterBand(4);
			ReadBand(tBand, buffer.transBand);
			auto alphaSize = Min<SizeT>(size, buffer.transBand.size());
			for (i = 0; i != alphaSize; ++i)
			{
				UInt8 opacity = buffer.transBand[i];
				if (opacity == 255)
					buffer.combinedBands[i] = (buffer.redBand[i] << 16) | (buffer.greenBand[i] << 8) | buffer.blueBand[i];
				else
				{
					if (!opacity)
						buffer.combinedBands[i] = 0xFFFFFF;
					else
					{
						UInt8 transValue = 255 - opacity;
						buffer.combinedBands[i] =
							((((opacity * buffer.redBand[i]) / 255) << 16) |
								(((opacity * buffer.greenBand[i]) / 255) << 8) |
								(((opacity * buffer.blueBand[i]) / 255)))
							+ transValue * 0x010101;
					}
				}
			}
		}
		// finish with non-alpha combination
		for (; i != size; ++i)
			buffer.combinedBands[i] = (buffer.redBand[i] << 16) | (buffer.greenBand[i] << 8) | buffer.blueBand[i];
	}
	else // single band
	{
		const GDALColorTable* color_table = rBand->GetColorTable();
		if (color_table && color_table->GetPaletteInterpretation() == GPI_RGB)
		{
			// STG-A18: GetColorEntry is null for an index beyond the table, and a downloaded tile may use one;
			// it was dereferenced. The band is read as bytes, so a lookup of 256 colours, taken from the table
			// once, covers every pixel; an index the table lacks is transparent white, as an opacity of 0 is
			// in the four-band case above.
			UInt32 lookup[256];
			for (int k = 0; k != 256; ++k)
			{
				const GDALColorEntry* ce = (k < color_table->GetColorEntryCount()) ? color_table->GetColorEntry(k) : nullptr;
				lookup[k] = ce
					? (UInt32(UInt8(ce->c4)) << 24) | (UInt32(UInt8(ce->c1)) << 16) | (UInt32(UInt8(ce->c2)) << 8) | UInt32(UInt8(ce->c3))
					: 0x00FFFFFF;
			}
			for (SizeT i = 0; i != size; ++i)
				buffer.combinedBands[i] = lookup[buffer.redBand[i]];
		}
		else // grayscale
		{
			for (SizeT i = 0; i != size; ++i)
				buffer.combinedBands[i] = buffer.redBand[i] * 0x010101;
		}
	}

	auto width = rBand->GetXSize();
	auto height = rBand->GetYSize();
	return shp2dms_order(width, height);
}


// Register
IMPL_DYNC_STORAGECLASS(GdalGridSM, "gdal.grid")
IMPL_DYNC_STORAGECLASS(GdalWritableGridSM, "gdalwrite.grid")

// type aliasses
namespace {
	StorageClass ilwisStorageManagers(CreateFunc<GdalGridSM>, GetTokenID_st("ilwis"));
}
