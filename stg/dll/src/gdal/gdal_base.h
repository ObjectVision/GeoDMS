// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__STG_GDAL_BASE_H)
#define __STG_GDAL_BASE_H

#if defined(_MSC_VER)
#define CPL_DLL __declspec(dllimport)
#else
#define CPL_DLL
#endif
#define CPL_INTERNAL

#include "StgBase.h"

#include <optional>

#include "ptr/ObserverPtr.h"
#include "geom/Transform.h"

#include <gdal_priv.h>
#include <ogr_spatialref.h> // SpatialRefTransformation holds two OGRSpatialReference
#include <limits>
#include <format>
struct pj_ctx;

class GDALDataset;
class OGRLayer;

// *****************************************************************************

struct gdalThread
{
	gdalThread();
	~gdalThread();
};

struct gdalComponent
{
	STGDLL_CALL gdalComponent();
	STGDLL_CALL ~gdalComponent();

	static bool isActive();

	STGDLL_CALL static void CreateMetaInfo(TreeItem* container, bool mustCalc);	
};

struct pj_ctx;

struct GDAL_ErrorFrame : gdalThread
{
	STGDLL_CALL GDAL_ErrorFrame();
	STGDLL_CALL ~GDAL_ErrorFrame() noexcept(false);

	void RegisterError(CPLErr eErrClass, int err_no, const char *msg);
	STGDLL_CALL void ThrowUpWhateverCameUp();
	auto ReleaseError()
	{
		auto result = m_eErrClass;
		m_eErrClass = {};
		return result;
	}
	auto GetMsgAndReleaseError()
	{
		m_eErrClass = {};
		return std::move(m_msg);
	}
	bool HasError() const { return m_eErrClass >= CE_Failure; }

	CPLErr m_eErrClass;
	int m_nr_uncaught_exceptions = 0;
	int m_err_no = 0, m_prev_proj_err_no = 0;
	SharedStr m_msg;

	GDAL_ErrorFrame* m_Prev;
	pj_ctx* m_ctx = nullptr;

	pj_ctx* GetProjectionContext();
	int GetProjectionContextErrNo();
	STGDLL_CALL static SharedStr GetProjectionContextErrorString();
};

//STGDLL_CALL void gdalComponent_CreateMetaInfo(TreeItem* container, bool mustCalc);

struct CplString
{
	CplString() : m_Text(nullptr) {}
	STGDLL_CALL ~CplString();

	char* m_Text;
};

using WeakDataItemInterestPtr = InterestPtr<std::weak_ptr<const AbstrDataItem>>;

struct FieldInfo
{
	int         field_index   = -1; // cache for usage in inner-loop
	bool	    isWritten :1  = false;   // don't write DataItems twice
	bool	    isGeometry:1  = false;  // DataItem is geometry field
	bool        doWrite   :1  = false;     // user issued interest for writing this Dataitem
	TokenID     nameID;      // name of DataItem
	TokenID     launderedNameID; // gdal could launder the name of DataItem

	WeakDataItemInterestPtr m_DataHolder; // Ptr to keep data alive until all data for layer items of interest is present.

	// A field takes part in the current write round when it is of interest and its data is at hand. Fields
	// written in an earlier round had their m_DataHolder released and are already present in the layer;
	// fields without interest are not written at all and get no field in the layer either (issue #711).
	bool writeInThisRound() const { return doWrite && m_DataHolder.has_ptr(); }
};

struct gdal_affine_crd_transformation
{
	Float64 x_offset = 0.0;
	Float64 x_scale = 1.0;
	Float64 x_rotation = 0.0;
	Float64 y_offset = 0.0;
	Float64 y_rotation = 0.0;
	Float64 y_scale = 1.0;
};

// REVIEW: TokenT vervangen door TokenID maakt code simpeler en encapsuleert implementatie van Tokens.

class DataItemsWriteStatusInfo
{
	using layer_id = TokenID;
	using field_id = TokenID;

public:
#if defined(MG_DEBUG)
	static UInt32 sd_ObjCounter;
	DataItemsWriteStatusInfo();
#else
	DataItemsWriteStatusInfo() = default;
#endif //defined(MG_DEBUG)
	DataItemsWriteStatusInfo(const DataItemsWriteStatusInfo&) = delete;
	void operator =(const DataItemsWriteStatusInfo&) = delete;
	~DataItemsWriteStatusInfo();

	int  getNumberOfLayers();
	bool fieldIsWritten(TokenID layerID, TokenID  fieldID);
	bool hasGeometry(TokenID layerID);
	void setFieldIsWritten(TokenID layerID, TokenID  fieldID, bool isWritten);
	void setIsGeometry(TokenID layerID, TokenID  geometryFieldID, bool isGeometry);
	void setInterest(TokenID layerID, TokenID  fieldID, bool hasInterest);
	void SetInterestForDataHolder(TokenID layerID, TokenID fieldID, const AbstrDataItem*);
	void SetLaunderedName(TokenID layerID, TokenID fieldID, TokenID launderedNameID);
	void HoldSiblingInterest(const TreeItem* storageHolder, TokenID layerID);
	void ReleaseSiblingInterest(TokenID layerID);
	void ReleaseAllLayerInterestPtrs(TokenID layerID);
	void RefreshInterest(const TreeItem* storageHolder);
	bool DatasetIsReadyForWriting();
	bool LayerIsReadyForWriting(TokenID layerID);
	bool LayerHasFieldsToWrite(TokenID layerID);
	bool LayerGeometryIsWritten(TokenID layerID);
	bool LayerHasBeenWritten(TokenID layerID);
	auto GetExampleAdiFromLayerID(TokenID layerID) -> SharedDataItem;

	std::map<layer_id, std::map<field_id, FieldInfo>> m_LayerAndFieldIDMapping;
	std::map<layer_id, SharedDataItemInterestPtr> m_orphan_geometry_items;

	// per layer being written, the weak interest held in its columns so the layer goes into the
	// file complete (issue #711); taken by HoldSiblingInterest when the first column commits and
	// released by ReleaseSiblingInterest before the columns that are not at hand are produced, or by
	// ReleaseAllLayerInterestPtrs when the layer has been written.
	std::map<layer_id, std::vector<WeakDataItemInterestPtr>> m_SiblingInterest;
	bool m_continueWrite = false;
	bool m_initialized = false;
};

// *****************************************************************************

GDALDataType gdalRasterDataType(ValueClassID tid, bool write = false);

// *****************************************************************************

// Proj specific tests
STGDLL_CALL bool AuthorityCodeIsValidCrs(std::string_view wkt);

auto DmsType2OGRFieldType(ValueClassID id) -> OGRFieldType; // TODO move OGR helper funcs to gdal_vect.cpp
auto DmsType2OGRSubFieldType(ValueClassID id) -> OGRFieldSubType;
auto DmsType2OGRGeometryType(ValueComposition vc) -> OGRwkbGeometryType;
bool CheckVCAndVCIForGeometry(ValueComposition vc, ValueClassID vci); // defined in gdal_vect.cpp
auto GetWktProjectionFromValuesUnit(const AbstrDataItem* adi) -> SharedStr;
const TreeItem* GetLayerHolderFromDataItem(const TreeItem* storageHolder, const TreeItem* subItem);
auto GetOptionArray(const TreeItem* optionsItem) -> CPLStringList;
void SetFeatureDefnForOGRLayerFromLayerHolder(const TreeItem* subItem, OGRLayer* layerHandle);
auto GetGeometryItemFromLayerHolder(const TreeItem* subItem) -> const TreeItem*;
auto GetGeometryTypeFromLayerHolder(const TreeItem* subItem) -> OGRwkbGeometryType;
auto GetAsWkt(const OGRSpatialReference* sr) -> SharedStr;
auto GetOGRSpatialReferenceFromDataItems(const TreeItem* storageHolder) -> std::optional<OGRSpatialReference>;
void CheckSpatialReference(std::optional<OGRSpatialReference>& ogrSR, const TreeItem* treeitem, const AbstrUnit* mutBase);
STGDLL_CALL void ValidateSpatialReferenceFromWkt(OGRSpatialReference* ogrSR, CharPtr wkt_prj_str);
bool DriverSupportsUpdate(std::string_view dataset_file_name, const CPLStringList driver_array);

// *****************************************************************************
//	GDAL for the other engine libraries
//
// The conversions between spatial references in DmClc and the latitude correction in DmGeo reach
// GDAL only through the class and functions below. DmStg holds the only GDAL of the engine: on
// Linux it is linked statically into DmStg alone, with its symbols hidden there, so that a GDAL
// that another package already loaded into the process cannot take the engine's calls (#1381). A
// call from DmClc or DmGeo straight into GDAL would leave that library with a symbol that nothing
// provides.
// *****************************************************************************

// The source and destination spatial reference of a conversion, and GDAL's transformation between them.
struct SpatialRefTransformation : gdalComponent
{
	STGDLL_CALL SpatialRefTransformation();
	STGDLL_CALL ~SpatialRefTransformation();
	SpatialRefTransformation(const SpatialRefTransformation&) = delete;
	void operator =(const SpatialRefTransformation&) = delete;

	// read a spatial reference as OGRSpatialReference::SetFromUserInput reads it
	STGDLL_CALL OGRErr SetSrcFromUserInput(CharPtr userInput);
	STGDLL_CALL OGRErr SetDstFromUserInput(CharPtr userInput);

	STGDLL_CALL void CreateTransformer();

	// transform n points in place, as OGRCoordinateTransformation::Transform does without z;
	// false when the transformation failed as a whole
	STGDLL_CALL bool Transform(SizeT n, Float64* x, Float64* y, int* successFlags);

	// do m_Src and m_Dst have the same geographic coordinate system, so that a conversion between them changes no datum?
	STGDLL_CALL bool SrcAndDstHaveSameGeogCS() const;

	OGRSpatialReference          m_Src, m_Dst;
	OGRCoordinateTransformation* m_Transformer = nullptr;
};

// does the first axis of srs, of its PROJCS or else of its GEOGCS, point east or west?
STGDLL_CALL bool ProjectionIsColFirst(const OGRSpatialReference& srs);

// the PROJ.4 form of srs, or an empty string when GDAL cannot express srs in that form
STGDLL_CALL SharedStr SpatialRefAsProj4(const OGRSpatialReference& srs);

// What DmGeo's latitude correction needs to know of the spatial reference that userInput describes,
// read as OGRSpatialReference::SetFromUserInput reads it. GDAL's errors and warnings go to the
// GDAL_ErrorFrame of the caller.
struct GeographicSpatialRef
{
	OGRErr    readResult   = OGRERR_NONE; // of SetFromUserInput; the other members are only filled in when it succeeded
	bool      isGeographic = false;
	SharedStr proj4;                      // the PROJ.4 form, only of a geographic one; empty when GDAL cannot express it that way
};
STGDLL_CALL GeographicSpatialRef ReadGeographicSpatialRef(CharPtr userInput);

struct GDALDatasetHandle
{
	GDALDatasetHandle(GDALDataset* ptr = nullptr) : dsh_(ptr) {}
	GDALDatasetHandle(GDALDatasetHandle&&) = default;
	GDALDatasetHandle(const GDALDatasetHandle&) = delete;

	GDALDatasetHandle& operator =(GDALDatasetHandle&& rhs) = default;
	void operator =(const GDALDatasetHandle& rhs) = delete;

	operator GDALDataset* () { return dsh_.get(); }
	GDALDataset* operator ->() { return dsh_.get(); }

	struct deleter {
		void operator ()(GDALDataset* dsh) {
			gdalThread cleanupProjAfterItDidItsPjThings; // see https://github.com/ObjectVision/GeoDMS/issues/11
			GDAL_ErrorFrame catchAllIssues;
			GDALClose(GDALDataset::ToHandle(dsh)); 
			catchAllIssues.ReleaseError();
		};
	};

	void UpdateBaseProjection(const TreeItem* treeitem, const AbstrUnit* uBase) const;

	std::unique_ptr < GDALDataset, deleter > dsh_;
};

// The features written between construction and Commit are kept together or not at all: the destructor
// rolls back what was not committed, so an exception while writing does not leave half a layer. A
// driver without transactions (ESRI Shapefile, CSV) writes directly, as it did.
struct GDAL_TransactionFrame
{
	GDAL_TransactionFrame(GDALDataset* dsh, GDAL_ErrorFrame& errorFrame);
	GDAL_TransactionFrame(const GDAL_TransactionFrame&) = delete;
	GDAL_TransactionFrame& operator =(const GDAL_TransactionFrame&) = delete;
	~GDAL_TransactionFrame();

	void Commit(GDAL_ErrorFrame& errorFrame);

private:
	GDALDataset* m_hDS;
	bool m_Started = false;
};

class GDAL_ConfigurationOptionsFrame
{
public:
	GDAL_ConfigurationOptionsFrame(const CPLStringList& pszConfigurationOptionsArray);
	~GDAL_ConfigurationOptionsFrame();
private:
	CPLStringList m_DefaultConfigurationOptions;
};

// *****************************************************************************
GDALDatasetHandle Gdal_DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode, UInt32 gdalOpenFlags, bool continueWrite);

// The meta info of a dataset opened with Gdal_DoOpenStorage beside the one the storage manager reads
// through, for the GUI's dataset information page (GetPropTables). Destroying a StorageMetaInfo
// closes its storage manager, which closes the shared dataset without the storage lock, possibly
// under a running reader; this one lets go of the manager first.
struct DetachedGdalMetaInfo : GdalMetaInfo
{
	using GdalMetaInfo::GdalMetaInfo;
	~DetachedGdalMetaInfo() override { m_StorageManager.reset(); }
};


using gdal_transform = double[6];

CrdTransformation GetTransformation(gdal_transform gdalTr);

#endif // __STG_GDAL_BASE_H
