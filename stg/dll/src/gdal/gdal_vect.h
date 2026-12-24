// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

#if !defined(__STG_GDAL_VECT_H)
#define __STG_GDAL_VECT_H

#include "gdal/gdal_base.h"
#include "ptr/Resource.h"

#include <filesystem>
#include <ranges>

class GDALDataset;
class OGRLayer;

struct GdalVectSM;

// ------------------------------------------------------------------------
// installation of gdalVect component
// ------------------------------------------------------------------------

struct gdalVectComponent : gdalComponent
{
	gdalVectComponent();
	~gdalVectComponent();
};

// *****************************************************************************

struct GdalVectlMetaInfo : GdalMetaInfo
{
	GdalVectlMetaInfo(const GdalVectSM*, const TreeItem* storageHolder, const TreeItem* adiParent);

	void OnOpenForRead(StorageReadHandle*) override;
	void OnClose(StorageCloseHandle*) override;

	auto GetGeometryDataItem() const -> const AbstrDataItem*;
	auto GetValueComposition() const -> ValueComposition;

	ObserverPtr<const GdalVectSM> m_GdalVectSM;
	SharedStr                 m_SqlString;
	TokenID                   m_NameID;
};

// *****************************************************************************



// storagemanager for GDal vector data
struct GdalVectSM : NonmappableStorageManager, gdalVectComponent
{
#if defined(MG_DEBUG)
	GdalVectSM();
#endif
	~GdalVectSM() override;
	virtual bool IsWritableGDAL() const { return false;  }
	bool SupportsReadOperator() const override { return true; } // #587: a table is read as storage_read_table(...), its attributes as members of it
	SharedStr DescribeStorageType(const TreeItem* storageHolder) const override { return GdalMetaInfo_DescribeStorageType(storageHolder, NonmappableStorageManager::DescribeStorageType(storageHolder)); }
	LispRef   WrapStorageName(const TreeItem* storageHolder, LispRef nameExpr) const override { return GdalMetaInfo_WrapStorageName(storageHolder, nameExpr); }
	bool      IsOptionItem(const TreeItem* storageHolder, const TreeItem* item) const override { return GdalMetaInfo_IsOptionItem(storageHolder, item); } // #1333

    // Implement AbstrStorageManager interface
	bool DoCheckExistence(const TreeItem* storageHolder, const TreeItem* storageItem) const override;
	void DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode) const override;
	void DoCloseStorage(bool mustCommit) const override;
	void DoUpdateTree(const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const override;
	void OnTerminalDataItem(const AbstrDataItem* adi) const override;

	bool ReadUnitRange(const StorageMetaInfo& smi) const override;
	bool WriteUnitRange(StorageMetaInfoPtr&& smi) override;

	StorageMetaInfoPtr GetMetaInfo(const TreeItem* storageHolder, TreeItem* adi, StorageAction) const override;
	FileResult ReadDataItem(StorageMetaInfoPtr smi, AbstrDataObject* borrowedReadResultHolder, tile_id t) override;
	bool CanReadDataItemsAtOnce() const override { return true; } // #587 S4: the attributes of a layer in one pass over its features
	void ReadDataItemsAtOnce(std::vector<ReadTarget>& targets) override;
	FileResult WriteDataItem(StorageMetaInfoPtr&& smiHolder) override;
	void WriteLayer(TokenID layer_id, const GdalMetaInfo& gmi);
	void PrepareLayerFieldsForWriting(const TreeItem* storageHolder, const TreeItem* layerHolder, TokenID layer_id, const AbstrDataItem* self) const;
	void DoUpdateTable(const TreeItem* storageHolder, AbstrUnit* curr, OGRLayer* layer) const;
	prop_tables GetPropTables(const TreeItem* storageHolder = nullptr, TreeItem* curr = nullptr) const override;
	mutable DataItemsWriteStatusInfo m_DataItemsStatusInfo;
	mutable std::recursive_mutex m_xSectionDataItemsStatusInfo;

private:
	void DoUpdateTableGeometry(const TreeItem* storageHolder, AbstrUnit* layerDomain, OGRLayer* layer) const;
	void CompareConfiguredGeometryWithGdal(AbstrDataItem* geometry, OGRLayer* layer) const;
	auto GetValueComponsitionFromFirstGdalFeature(OGRLayer* layer) const -> ValueComposition;
	auto CreateGeometryDataItemFromGdal(const TreeItem* storageHolder, const OGRSpatialReference* ogrSR_ptr, AbstrUnit* layerDomain, ValueComposition gdal_vc, OGRLayer* layer) const -> AbstrDataItem*;
	void DoUpdateTableAttributes(AbstrUnit* layerDomain, OGRLayer* layer) const;
	void SetCurrFeatureIndex(SizeT firstFeatureIndex) const;
	OGRLayer* Layer(const GdalVectlMetaInfo* br) const;

	bool ReadLayerData(const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t);
	bool ReadGeometry (const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t, SizeT firstIndex, SizeT size);
	bool ReadGeometryZM(const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t, SizeT firstIndex, SizeT size, bool isZ, ValueComposition geometryComposition);
	bool ReadAttrData (const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t, SizeT firstIndex, SizeT size);
	bool WriteGeometryElement(const AbstrDataItem* adi, OGRFeature* feature, tile_id t, SizeT featureIndex);

	mutable GDALDatasetHandle m_hDS;

	OGRLayer*                 m_Layer = nullptr;
	bool                      m_IsOwner = false;

	mutable ResourceHandle  m_ReadBuffer;
	mutable SizeT           m_CurrFeatureIndex = 0;
	mutable SizeT           m_CurrFieldIndex = -1;


	DECL_RTTI(, StorageClass)
	friend GdalVectlMetaInfo;
};

struct GdalWritableVectSM : GdalVectSM
{
	bool IsWritableGDAL() const override { return true; }
	bool IsWriteOnlyStorage() const override { return true; }
	bool SupportsReadOperator() const override { return false; } // #587: nothing is read from a write-only storage
	ActorVisitState VisitWrittenTogether(const TreeItem* storageHolder, const TreeItem* waiter, const TreeItem* item, const ActorVisitor& visitor) const override; // #1427, #1428

	DECL_RTTI(, StorageClass)
};


#endif // __STG_GDAL_VECT_H
