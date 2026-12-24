// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "StoragePCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// GdalVectSM: the GDAL vector storage manager -- reading and writing OGR
// layers, features and attribute fields.

#include "gdal_base.h"
#include "ProjectionUnits.h" // GetBaseProjectionUnitFromValuesUnit
#include "gdal_vect.h"

#include "ogrsf_frmts.h"
#include "ogr_api.h"

#include "dbg/debug.h"
#include "dbg/SeverityType.h"
#include "vt/Conversions.h"
#include "vt/ConvertFunctor.h"
#include "geom/PointOrder.h"
#include "geom/RingIterator.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "mci/ValueComposition.h"
#include "mem/FixedAlloc.h"
#include "ser/FormattedStream.h"
#include "utl/StrFormat.h"
#include "utl/Encodes.h"
#include "xct/DmsException.h"

#include "ParallelTiles.h"
#include "RtcTypeLists.h"
#include "UnitProcessor.h"

#include "AbstrDataItem.h"
#include "AbstrUnit.h"
#include "DataArray.h"
#include "DataLocks.h"       // DataWriteLock: ReadDataItemsAtOnce (#587 S4)
#include "ItemLocks.h"       // IsDataReady: PrepareLayerFieldsForWriting (#1427)
#include "NameSet.h"
#include "PropFuncs.h"
#include "LispTreeType.h"
#include "TreeItemContextHandle.h"
#include "TreeItemProps.h"
#include "UnitClass.h"
#include "utl/Instantiate.h" // INSTANTIATE_NUM_ORG: the writers of ReadDataItemsAtOnce
#include "act/ActorVisitor.h" // #1426: the ExplicitSuppliers of a column that is written with its layer

#include <algorithm>
#include <functional>
#include <map>
#include <set>

#include "Projection.h"

#include "stg/StorageClass.h"

namespace gdalVectImpl {
	UInt32 s_ComponentCount = 0;

	// *****************************************************************************
	//
	// FeaturePtr
	//
	// *****************************************************************************

	struct FeaturePtr : ptr_base<OGRFeature, geodms::rtc::noncopyable>
	{
		FeaturePtr(OGRFeature* geo)
			: ptr_base(geo)
		{}

		~FeaturePtr()
		{
			if (has_ptr())
				OGRFeature::DestroyFeature(get_ptr());
		}
	};

	// *****************************************************************************
	//
	// helper funcs
	//
	// *****************************************************************************

	ValueClassID OGR2ValueType(OGRFieldType attrType, OGRFieldSubType subType)
	{
		switch (subType) {
			case OFSTBoolean:
				return ValueClassID::VT_Bool;
			case OFSTInt16:
				return ValueClassID::VT_UInt16;
			case OFSTFloat32:
				return ValueClassID::VT_Float32;
		}

		switch (attrType) {
		case OFTInteger:
			return ValueClassID::VT_Int32;
		case OFTInteger64:
			return ValueClassID::VT_Int64;
		case OFTReal:
			return ValueClassID::VT_Float64;
		case OFTString:
		case OFTStringList:
		case OFTWideString:     // Depreciated
		case OFTWideStringList: // Depreciated
			return ValueClassID::VT_SharedStr;
		case OFTIntegerList:
		case OFTRealList:
		case OFTBinary:
		case OFTDate:
		case OFTTime:
		case OFTDateTime:
		default:
			return ValueClassID::VT_Unknown;
		}
	}

	const ValueClass* OGR2ValueClass(OGRFieldType attrType, OGRFieldSubType subType)
	{
		ValueClassID vcid = OGR2ValueType(attrType, subType);
		if (vcid == ValueClassID::VT_Unknown)
			vcid = ValueClassID::VT_SharedStr;
		return ValueClass::FindByValueClassID(vcid);
	}

	ValueComposition OGR2ValueComposition(OGRwkbGeometryType geoType)
	{
		switch (geoType) {
		case wkbPoint:           
		case wkbPointM:
		case wkbPointZM:
		case wkbPoint25D:

			return ValueComposition::Single;

		case wkbMultiPoint:
		case wkbMultiPointM:
		case wkbMultiPointZM:
		case wkbMultiPoint25D:

			return ValueComposition::MultiPoint;

		case wkbCircularString:
		case wkbCompoundCurve:
		case wkbLineString:
		case wkbMultiLineString: 

		case wkbCircularStringM:
		case wkbCompoundCurveM:
		case wkbLineStringM:
		case wkbMultiLineStringM:

		case wkbCircularStringZM:
		case wkbCompoundCurveZM:
		case wkbLineStringZM:
		case wkbMultiLineStringZM:

		case wkbLineString25D:
		case wkbMultiLineString25D:

			return ValueComposition::Sequence;

		case wkbPolygon:
		case wkbMultiPolygon:
		case wkbCurvePolygon:

		case wkbPolygonM:
		case wkbMultiPolygonM:
		case wkbCurvePolygonM:

		case wkbPolygonZM:
		case wkbMultiPolygonZM:
		case wkbCurvePolygonZM:

		case wkbPolygon25D:
		case wkbMultiPolygon25D:

			return ValueComposition::Polygon;
		}
		return ValueComposition::Unknown;
	}

}	// namespace gdal2VectImpl

// ------------------------------------------------------------------------
// installation of gdalVect component
// ------------------------------------------------------------------------

gdalVectComponent::gdalVectComponent()
{

	++gdalVectImpl::s_ComponentCount;
}

gdalVectComponent::~gdalVectComponent()
{
	--gdalVectImpl::s_ComponentCount;
}

bool IsValidGeometry(const TreeItem* geometry_item, bool isReadonly)
{
	if (!IsDataItem(geometry_item))
		return false;
	if (AsDataItem(geometry_item)->GetAbstrValuesUnit()->GetValueType()->GetNrDims() != 2)
		return false;
	if (geometry_item->IsDisabledStorage())
		return false;
	if (geometry_item->HasConfiguredCalcRule() && isReadonly) // #587: the read the engine installs is not a rule
		return false;
	return true;
}

auto GetGeometry(const TreeItem* storageHolder, AbstrUnit* layerDomain, bool isReadonly) -> AbstrDataItem*
{
	auto geometry_item = layerDomain->GetSubTreeItemByID(token::geometry);
	if (geometry_item && !IsValidGeometry(geometry_item, isReadonly))
		geometry_item = nullptr;

	if (!geometry_item)
		for (geometry_item = layerDomain->_GetFirstSubItem(); geometry_item; geometry_item = geometry_item->GetNextItem())
			if (IsValidGeometry(geometry_item, isReadonly))
				break;

	return AsDynamicDataItem(geometry_item);
}

auto GetGeometry(const TreeItem* storageHolder, const AbstrUnit* layerDomain) -> const AbstrDataItem*
{
	if (!layerDomain)
		return nullptr;

	auto geometry_item = layerDomain->GetCurrSubTreeItemByID(token::geometry);
	if (geometry_item && !IsValidGeometry(geometry_item.get(), true))
		geometry_item = nullptr;

	if (!geometry_item)
		for (geometry_item = make_shared_tree(layerDomain->_GetFirstSubItem(), existing_obj{}); geometry_item; geometry_item = make_shared_tree(geometry_item->GetNextItem(), existing_obj{}))
			if (IsValidGeometry(geometry_item.get(), true))
				break;

	return AsDynamicDataItem(geometry_item.get());
}

// *****************************************************************************
//
// Implementations of GdaVectlMetaInfo
//
// *****************************************************************************

GdalVectlMetaInfo::GdalVectlMetaInfo(const GdalVectSM* gdv, const TreeItem* storageHolder, const TreeItem* adi)
	:	GdalMetaInfo(storageHolder, adi)
	,	m_GdalVectSM(gdv)
{
	assert(storageHolder->DoesContain(adi)); // PRECONDITION

	const TreeItem* adiParent = adi;
	while (true) {
		if (sqlStringPropDefPtr->HasNonDefaultValue(adiParent))
		{
			m_SqlString = TreeItemPropertyValue(adiParent, sqlStringPropDefPtr);
			return;
		}
		if (adiParent == storageHolder)
		{
			assert(m_NameID == TokenID());
			break;
		}
		adiParent = adiParent->GetTreeParent().get();
		assert(adiParent != nullptr); // follows from PRECONDITION
	}

	adiParent = adi;
	while (true) {
		if (IsUnit(adiParent))
		{
			m_NameID = adiParent->GetNameID();
			return;
		}
		if (adiParent == storageHolder)
		{
			assert(m_NameID == TokenID());
			break;
		}
		adiParent = adiParent->GetTreeParent().get();
		assert(adiParent != nullptr); // follows from PRECONDITION
	}
	adiParent = adi;
	while (true) {
		if (!IsDataItem(adiParent))
		{
			m_NameID = adiParent->GetNameID();
			return;
		}

		if (adiParent == storageHolder)
		{
			assert(m_NameID == TokenID());
			break;
		}
		adiParent = adi->GetTreeParent().get();
		assert(adiParent != nullptr); // follows from PRECONDITION
	}
}

void GdalVectlMetaInfo::OnOpenForRead(StorageReadHandle* self)
{
	GDAL_ErrorFrame gdal_error_frame;

	GdalVectSM* gdv = debug_cast<GdalVectSM*>(self->StorageManager());

	assert(gdv);
	assert(gdv->m_hDS);

	SizeT layerCount = 1;
	if (!m_SqlString.empty())
	{
		gdv->m_Layer =
			gdv->m_hDS->ExecuteSQL(
				m_SqlString.c_str(),
				nullptr, // 	OGRGeometry * 	poSpatialFilter
				nullptr  //     const char * 	pszDialect
			);

		if (gdal_error_frame.HasError())
		{
			throwErrorF("gdal.vect", "cannot find layer with name {}, invalid sql string {},\n{}"
			,	m_NameID
			,	m_SqlString.c_str()
			,	gdal_error_frame.GetMsgAndReleaseError().c_str()
			);
		}
		gdv->m_IsOwner = true;
	}
	else
	{
		layerCount = gdv->m_hDS->GetLayerCount();

		gdv->m_Layer =
			(layerCount == 1)
			? gdv->m_hDS->GetLayer(0)
			: gdv->m_hDS->GetLayerByName(SharedStr(m_NameID).c_str()); // materialized (#1233 P2): no registry usage across the GDAL call

		if (gdv->m_Layer)
			gdv->m_Layer->SetNextByIndex(0);
		
		if (!gdv->m_Layer)
		{
			auto is_container = !IsDataItem(CurrRI()) && !IsUnit(CurrRI());
			if (!is_container)
				throwErrorF("gdal.vect", "cannot find layer with name {} in dataset.\n", m_NameID);
		}

		gdv->m_IsOwner = false;
	}
}

void GdalVectlMetaInfo::OnClose(StorageCloseHandle* self)
{
	GdalVectSM* gdv = debug_cast<GdalVectSM*>(self->StorageManager());

	assert(gdv);
	assert(gdv->m_hDS);

	if (gdv->m_Layer && gdv->m_IsOwner)
		gdv->m_hDS->ReleaseResultSet(gdv->m_Layer);
	gdv->m_Layer = nullptr;
	gdv->m_IsOwner = false;
	gdv->m_CurrFeatureIndex = 0;
	gdv->m_CurrFieldIndex = -1;
	// the geometry buffer of the last tile read; kept, it lived as long as the storage manager, a second copy of a
	// whole column for an untiled domain, and made the next unrelated read reserve that size up front (STG-A25)
	gdv->m_ReadBuffer.reset();
}

auto GdalVectlMetaInfo::GetGeometryDataItem() const -> const AbstrDataItem*
{
	auto sh = StorageHolder();
	if (!sh)
		return nullptr;
	return GetGeometry(sh, CurrRD()->GetAbstrDomainUnit());
}

auto GdalVectlMetaInfo::GetValueComposition() const -> ValueComposition
{
	auto geometryItem = GetGeometryDataItem();
	if (!geometryItem)
		return ValueComposition::Single;
	return geometryItem->GetValueComposition();
}


// *****************************************************************************
//
// Implementations of GdalVectSM
//
// *****************************************************************************

#if defined(MG_DEBUG)

GdalVectSM::GdalVectSM()
{
	assert(m_hDS == nullptr);
}
#endif

GdalVectSM::~GdalVectSM()
{
//	CloseStorage();
	assert(m_hDS == nullptr);
}

void GdalVectSM::DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode) const
{
	DBG_START("GdalVectSM", "OpenStorage", false);
	assert(!m_CriticalSection.try_acquire()); // must already be locked by caller
	assert(m_hDS == nullptr);

	if (rwMode != dms_rw_mode::read_only && !IsWritableGDAL())
		throwErrorF("gdal.vect", "Cannot use storage manager {} with readonly type {} for writing data"
			,	smi.StorageManager()->GetFullName().c_str()
			,	smi.StorageManager()->GetClsName().c_str()
			);

	m_hDS = Gdal_DoOpenStorage(smi, rwMode, GDAL_OF_VECTOR, m_DataItemsStatusInfo.m_continueWrite);
}

void GdalVectSM::DoCloseStorage(bool mustCommit) const
{
	DBG_START("GdalVectSM", "DoCloseStorage", false);
	assert(!m_CriticalSection.try_acquire()); // must already be locked by caller
	assert(m_hDS);

	m_hDS = nullptr; // calls GDALClose through GDALDatasetHandle::deleter
}

// getLinearGeometry returns a NEW geometry, which the caller owns. The readers used to call
// geo->getLinearGeometry()->toPolygon() and so on inline, leaking one linearised copy per curved
// feature (CurvePolygon, MultiSurface, CircularString, CompoundCurve: common in GML sources). A
// temporary of this type owns it until the end of the full expression it appears in.
struct LinearGeometry
{
	explicit LinearGeometry(const OGRGeometry* geo) : m_Geometry(geo->getLinearGeometry()) {}
	OGRGeometry* operator->() const { return m_Geometry.get(); }

	std::unique_ptr<OGRGeometry> m_Geometry;
};

template <typename PolygonType>
void AddPoint(typename DataArray<PolygonType>::reference dataElemRef, OGRPoint* point)
{
	dataElemRef.push_back(shp2dms_order(point->getX(), point->getY()) MG_DEBUG_ALLOCATOR_SRC("AddPoint"));
}

template <typename SeqType>
void AddPointZM(typename DataArray<SeqType>::reference dataElemRef, OGRPoint* point, bool isZ)
{
	dataElemRef.push_back(isZ ? point->getZ() : point->getM() MG_DEBUG_ALLOCATOR_SRC("AddPointZM"));
}

template <typename PolygonType>
void AddLinePoint(typename DataArray<PolygonType>::reference dataElemRef, OGRLineString* lineString, SizeT p)
{
	dataElemRef.push_back(shp2dms_order(lineString->getX(p), lineString->getY(p)) MG_DEBUG_ALLOCATOR_SRC("AddLinePoint"));
}

template <typename SeqType>
void AddLinePointZM(typename DataArray<SeqType>::reference dataElemRef, OGRLineString* lineString, SizeT p, bool isZ)
{
	dataElemRef.push_back(isZ ? lineString->getZ(p) : lineString->getM(p) MG_DEBUG_ALLOCATOR_SRC("AddLinePointZM"));
}

template <typename PolygonType>
void AddSeparator(typename DataArray<PolygonType>::reference dataElemRef)
{
	dataElemRef.emplace_back(MG_DEBUG_ALLOCATOR_FIRST("AddSeparator") UNDEFINED_VALUE(field_of_t<PolygonType>));
}

template <typename PolygonType>
void AddLineString(typename DataArray<PolygonType>::reference dataElemRef, OGRLineString* lineString)
{
	SizeT numPoints = lineString->getNumPoints();
	for (SizeT p = 0; p!= numPoints; ++p)
		AddLinePoint<PolygonType>(dataElemRef, lineString, p);
}

template <typename SeqType>
void AddLineStringZM(typename DataArray<SeqType>::reference dataElemRef, OGRLineString* lineString, bool isZ)
{
	SizeT numPoints = lineString->getNumPoints();
	for (SizeT p = 0; p != numPoints; ++p)
		AddLinePointZM<SeqType>(dataElemRef, lineString, p, isZ);
}

// Closes a ring that a file gives without its last point, as the shp reader does, and returns its number of points:
// 0 for a ring that is absent or empty, which then adds nothing. An open ring failed the whole read (STG-A27).
SizeT CloseRing(OGRLinearRing* ring)
{
	if (!ring || !ring->getNumPoints())
		return 0;

	// compared here, since closeRings also adds a point when only the z of the two ends differs
	auto last = ring->getNumPoints() - 1;
	if (ring->getX(0) != ring->getX(last) || ring->getY(0) != ring->getY(last))
		ring->closeRings();
	return ring->getNumPoints();
}

template <typename PolygonType>
void AddLinearRing(typename DataArray<PolygonType>::reference dataElemRef, OGRLinearRing* ring, bool isExterior)
{
	SizeT numPoints = CloseRing(ring);
	if (!numPoints)
		return;

	if (!(ring->isClockwise()))
		isExterior = !isExterior;
	for (SizeT p = 0; p != numPoints; ++p)
		AddLinePoint<PolygonType>(dataElemRef, ring, isExterior ? p : (numPoints - p - 1));
}

template <typename SeqType>
void AddLinearRingZM(typename DataArray<SeqType>::reference dataElemRef, OGRLinearRing* ring, bool isExterior, bool isZ)
{
	SizeT numPoints = CloseRing(ring);
	if (!numPoints)
		return;

	if (!(ring->isClockwise()))
		isExterior = !isExterior;
	for (SizeT p = 0; p != numPoints; ++p)
		AddLinePointZM<SeqType>(dataElemRef, ring, isExterior ? p : (numPoints - p - 1), isZ);
}

template <typename PolygonType>
void AddLinearRing(typename DataArray<PolygonType>::reference dataElemRef, OGRLineString* lineString)
{
	if (!lineString)
		return;

	SizeT numPoints = lineString->getNumPoints();
	if (!numPoints)
		return;

	for (SizeT p = 0; p != numPoints; ++p)
		AddLinePoint<PolygonType>(dataElemRef, lineString, p);

	while (--numPoints)
		AddLinePoint<PolygonType>(dataElemRef, lineString, numPoints);
}

template <typename SeqType>
void AddLinearRingZM(typename DataArray<SeqType>::reference dataElemRef, OGRLineString* lineString, bool isZ)
{
	if (!lineString)
		return;

	SizeT numPoints = lineString->getNumPoints();
	if (!numPoints)
		return;

	for (SizeT p = 0; p != numPoints; ++p)
		AddLinePointZM<SeqType>(dataElemRef, lineString, p, isZ);

	while (--numPoints)
		AddLinePointZM<SeqType>(dataElemRef, lineString, numPoints, isZ);
}

template <typename PolygonType>
void AddLineBegin(typename DataArray<PolygonType>::reference dataElemRef, OGRLineString* lineString)
{
	if (lineString && lineString->getNumPoints()) // an empty ring added nothing to come back to
		AddLinePoint<PolygonType>(dataElemRef, lineString, 0);
}

template <typename SeqType>
void AddLineBeginZM(typename DataArray<SeqType>::reference dataElemRef, OGRLineString* lineString, bool isZ)
{
	if (lineString && lineString->getNumPoints())
		AddLinePointZM<SeqType>(dataElemRef, lineString, 0, isZ);
}

template <typename PolygonType>
void AddPolygon(typename DataArray<PolygonType>::reference dataElemRef, OGRPolygon* geoPoly)
{
	AddLinearRing<PolygonType>(dataElemRef, geoPoly->getExteriorRing(), true);

	SizeT numInteriorRings=geoPoly->getNumInteriorRings();
	if (numInteriorRings)
	{
		for (SizeT i=0; i!= numInteriorRings; ++i)
			AddLinearRing<PolygonType>(dataElemRef, geoPoly->getInteriorRing(i), false);
		--numInteriorRings;
		while (numInteriorRings--)
			AddLineBegin<PolygonType>(dataElemRef, geoPoly->getInteriorRing(numInteriorRings));
		AddLineBegin<PolygonType>(dataElemRef, geoPoly->getExteriorRing());
	}
}

template <typename SeqType>
void AddPolygonZM(typename DataArray<SeqType>::reference dataElemRef, OGRPolygon* geoPoly, bool isZ)
{
	AddLinearRingZM<SeqType>(dataElemRef, geoPoly->getExteriorRing(), true, isZ);

	SizeT numInteriorRings = geoPoly->getNumInteriorRings();
	if (numInteriorRings)
	{
		for (SizeT i = 0; i != numInteriorRings; ++i)
			AddLinearRingZM<SeqType>(dataElemRef, geoPoly->getInteriorRing(i), false, isZ);
		--numInteriorRings;
		while (numInteriorRings--)
			AddLineBeginZM<SeqType>(dataElemRef, geoPoly->getInteriorRing(numInteriorRings), isZ);
		AddLineBeginZM<SeqType>(dataElemRef, geoPoly->getExteriorRing(), isZ);
	}
}

template <typename PolygonType>
void AddPolygon(typename DataArray<PolygonType>::reference dataElemRef, OGRLineString* geoLineString)
{
	AddLinearRing<PolygonType>(dataElemRef, geoLineString);
}

template <typename SeqType>
void AddPolygonZM(typename DataArray<SeqType>::reference dataElemRef, OGRLineString* geoLineString, bool isZ)
{
	AddLinearRingZM<SeqType>(dataElemRef, geoLineString, isZ);
}

template <typename PolygonType>
void AddMultiPoint(typename DataArray<PolygonType>::reference dataElemRef, OGRMultiPoint* geoMultiPoint)
{
	SizeT numPoints = geoMultiPoint->getNumGeometries();
	for (SizeT p = 0; p != numPoints; ++p)
		AddPoint<PolygonType>(dataElemRef, debug_cast<OGRPoint*>(geoMultiPoint->getGeometryRef(p)));
}

// Adds the vertices of any geometry to a MultiPoint element, as they are stored: a ring gives its
// closing vertex too. Curves and curved surfaces are linearised first. Returns false for a type
// that has no representation as a set of points.
template <typename PolygonType>
bool AddVertices(typename DataArray<PolygonType>::reference dataElemRef, OGRGeometry* geo)
{
	switch (wkbFlatten(geo->getGeometryType()))
	{
		case wkbPoint:
			if (!geo->IsEmpty())
				AddPoint<PolygonType>(dataElemRef, geo->toPoint());
			return true;

		case wkbLineString:
			AddLineString<PolygonType>(dataElemRef, geo->toLineString());
			return true;

		case wkbPolygon:
			for (OGRLinearRing* ring : *geo->toPolygon())
				AddLineString<PolygonType>(dataElemRef, ring);
			return true;

		case wkbMultiPoint:
		case wkbMultiLineString:
		case wkbMultiPolygon:
		case wkbGeometryCollection:
			for (OGRGeometry* part : *geo->toGeometryCollection())
				if (!AddVertices<PolygonType>(dataElemRef, part))
					return false;
			return true;

		case wkbCircularString:
		case wkbCompoundCurve:
		case wkbCurvePolygon:
		case wkbMultiCurve:
		case wkbMultiSurface:
		{
			std::unique_ptr<OGRGeometry> linear(geo->getLinearGeometry()); // a new geometry, owned here
			return linear && AddVertices<PolygonType>(dataElemRef, linear.get());
		}

		default:
			return false;
	}
}

template <typename SeqType>
void AddMultiPointZM(typename DataArray<SeqType>::reference dataElemRef, OGRMultiPoint* geoMultiPoint, bool isZ)
{
	SizeT numPoints = geoMultiPoint->getNumGeometries();
	for (SizeT p = 0; p != numPoints; ++p)
		AddPointZM<SeqType>(dataElemRef, debug_cast<OGRPoint*>(geoMultiPoint->getGeometryRef(p)), isZ);
}

template <typename PolygonType>
void AddMultiPolygon(typename DataArray<PolygonType>::reference dataElemRef, OGRMultiPolygon* geoMultiPolygon)
{
	SizeT numPolygons = geoMultiPolygon->getNumGeometries();
	if (!numPolygons)
		return;
	for (SizeT i=0; i!=numPolygons; ++i)
		AddPolygon<PolygonType>(dataElemRef, debug_cast<OGRPolygon*>(geoMultiPolygon->getGeometryRef(i)));
	--numPolygons;
	while (numPolygons--)
		AddLineBegin<PolygonType>(dataElemRef, debug_cast<OGRPolygon*>(geoMultiPolygon->getGeometryRef(numPolygons))->getExteriorRing());
}

template <typename SeqType>
void AddMultiPolygonZM(typename DataArray<SeqType>::reference dataElemRef, OGRMultiPolygon* geoMultiPolygon, bool isZ)
{
	SizeT numPolygons = geoMultiPolygon->getNumGeometries();
	if (!numPolygons)
		return;
	for (SizeT i = 0; i != numPolygons; ++i)
		AddPolygonZM<SeqType>(dataElemRef, debug_cast<OGRPolygon*>(geoMultiPolygon->getGeometryRef(i)), isZ);
	--numPolygons;
	while (numPolygons--)
		AddLineBeginZM<SeqType>(dataElemRef, debug_cast<OGRPolygon*>(geoMultiPolygon->getGeometryRef(numPolygons))->getExteriorRing(), isZ);
}

template <typename PolygonType>
void AddMultiPolygon(typename DataArray<PolygonType>::reference dataElemRef, OGRMultiLineString* geoMultiLineString)
{
	SizeT numLineStrings = geoMultiLineString->getNumGeometries();
	if (!numLineStrings)
		return;

	for (SizeT i = 0; i != numLineStrings; ++i)
		AddPolygon<PolygonType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(i)));
	--numLineStrings;
	while (numLineStrings--)
		AddLineBegin<PolygonType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(numLineStrings)));
}

template <typename SeqType>
void AddMultiPolygonZM(typename DataArray<SeqType>::reference dataElemRef, OGRMultiLineString* geoMultiLineString, bool isZ)
{
	SizeT numLineStrings = geoMultiLineString->getNumGeometries();
	if (!numLineStrings)
		return;

	for (SizeT i = 0; i != numLineStrings; ++i)
		AddPolygonZM<SeqType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(i)), isZ);
	--numLineStrings;
	while (numLineStrings--)
		AddLineBeginZM<SeqType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(numLineStrings)), isZ);
}

template <typename PolygonType>
void AddMultiLineString(typename DataArray<PolygonType>::reference dataElemRef, OGRMultiLineString* geoMultiLineString)
{
	SizeT numLineStrings = geoMultiLineString->getNumGeometries();
	for (SizeT i=0; i!=numLineStrings; ++i)
	{
		if (i)
			AddSeparator<PolygonType>(dataElemRef);
		AddLineString<PolygonType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(i)));
	}
}

template <typename SeqType>
void AddMultiLineStringZM(typename DataArray<SeqType>::reference dataElemRef, OGRMultiLineString* geoMultiLineString, bool isZ)
{
	SizeT numLineStrings = geoMultiLineString->getNumGeometries();
	for (SizeT i = 0; i != numLineStrings; ++i)
	{
		if (i)
			AddSeparator<SeqType>(dataElemRef);
		AddLineStringZM<SeqType>(dataElemRef, debug_cast<OGRLineString*>(geoMultiLineString->getGeometryRef(i)), isZ);
	}
}

// The layers of a random-layer-read dataset (OSM, GMLAS and NGW) yield their features through the cursor of the dataset.
// The result of an SqlString is not one of its layers, so that cursor never yields a feature of it: it is read as the
// layer of any other dataset (STG-A26).
bool IsReadInterleaved(OGRLayer* layer, GDALDataset* hDS)
{
	if (!hDS->TestCapability(ODsCRandomLayerRead))
		return false;
	for (int i = 0, n = hDS->GetLayerCount(); i != n; ++i)
		if (hDS->GetLayer(i) == layer)
			return true;
	return false;
}

OGRFeature* GetNextFeatureInterleaved(OGRLayer* layer, ObserverPtr<GDALDataset> hDS)
{
	OGRFeature* nextFeature;
	OGRLayer* poFeatureLayer;
	while (true)
	{
		nextFeature = hDS->GetNextFeature(&poFeatureLayer, nullptr, nullptr, nullptr);
		if (nextFeature == nullptr)
			break;

		if (layer->GetName() != poFeatureLayer->GetName())
		{
			OGRFeature::DestroyFeature(nextFeature);
			continue;
		}

		break;
	}

	return nextFeature;
}

template <typename PointType>
void ReadPointData(typename sequence_traits<PointType>::seq_t data, OGRLayer* layer, SizeT firstIndex, SizeT size, GDALDataset* hDS)
{
	assert(layer);

	DBG_START("ReadPointData", typeid(PointType).name(), true);

	SizeT numPoints = 0;

	assert(data.size() == size);
	
	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading Point Feature {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, hDS); // once per read, not per feature (STG-A30)
	for (; i!=size; ++i)
	{
		typename DataArray<PointType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
		if (feat)
			if (OGRGeometry* geo = feat->GetGeometryRef())
				if (OGRPoint* point = dynamic_cast<OGRPoint*>(geo))
				{
					dataElemRef.X() = point->getX();
					dataElemRef.Y() = point->getY();
					continue;
				}
		Assign( dataElemRef, Undefined() );
	}
}

template <typename T>
void ReadPointZM(typename sequence_traits<T>::seq_t data, OGRLayer* layer, SizeT firstIndex, SizeT size, GDALDataset* hDS, bool isZ)
{
	assert(layer);

	DBG_START("ReadPointZM", typeid(T).name(), false);

	SizeT numPoints = 0;

	assert(data.size() == size);

	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i, isZ]() -> SharedStr { return mySSPrintF("Reading {} coordinate of Point Feature {}", isZ ? "Z" : "M", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, hDS); // once per read, not per feature (STG-A30)
	for (; i != size; ++i)
	{
		typename DataArray<T>::reference dataElemRef = data[i];
		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat->GetGeometryRef() : nullptr;
		if (geo)
		{
			OGRPoint* point = dynamic_cast<OGRPoint*>(geo);
			MG_CHECK(point);

			dataElemRef = isZ ? point->getZ() : point->getM();
		}
		else
			Assign(dataElemRef, Undefined());
	}
}

// The read buffer is kept between the chunks (tiles) of a read. reset frees its data, so each chunk starts with the
// previous chunk's data size reserved: a chunk like the one before then does not grow its data from nothing again,
// reallocating and copying it on the way.
template <typename Buffer>
Buffer& ResetReadBuffer(ResourceHandle& readBuffer, SizeT nrElems MG_DEBUG_ALLOCATOR_SRC_ARG)
{
	Buffer& data = MakeAs<Buffer>(readBuffer);
	data.reset(nrElems, data.actual_data_size() MG_DEBUG_ALLOCATOR_SRC_PARAM);
	return data;
}

template <typename PolygonType>
void ReadPolyData(typename sequence_traits<PolygonType>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* m_hDS)
{
	assert(layer);

	DBG_START("ReadPolyData", typeid(PolygonType).name(), true);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	using dataBufType = typename sequence_traits<PolygonType>::container_type;
	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect: ReadPolyData"));

	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("reading Points of Feature {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, m_hDS); // once per read, not per feature (STG-A30)
	for (; i!=size; ++i)
	{
		typename DataArray<PolygonType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, m_hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat ->GetGeometryRef() : nullptr;

		if (!geo) {
			Assign( dataElemRef, Undefined() );
			continue;
		}

		auto geometry_type = geo->getGeometryType();

		switch (geometry_type) {

		case OGRwkbGeometryType::wkbPoint: 
		case OGRwkbGeometryType::wkbPoint25D:
		case OGRwkbGeometryType::wkbPointM:
		case OGRwkbGeometryType::wkbPointZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Point and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute without ValueComposition to read separate points."
				, i + firstIndex
			);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiPoint: 
		case OGRwkbGeometryType::wkbMultiPoint25D:
		case OGRwkbGeometryType::wkbMultiPointM:
		case OGRwkbGeometryType::wkbMultiPointZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiPoint and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read MultiPoints."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbLineString: 
		case OGRwkbGeometryType::wkbLineString25D:
		case OGRwkbGeometryType::wkbLineStringM:
		case OGRwkbGeometryType::wkbLineStringZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Linestring and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read Linestrings."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCircularString: 
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CircularString and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCompoundCurve:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CompoundCurve and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbPolygon: 
		case OGRwkbGeometryType::wkbPolygon25D:
		case OGRwkbGeometryType::wkbPolygonM:
		case OGRwkbGeometryType::wkbPolygonZM:
			AddPolygon<PolygonType>(dataElemRef, geo->toPolygon()); break;

		case OGRwkbGeometryType::wkbCurvePolygon: 
		case OGRwkbGeometryType::wkbCurvePolygonM:
		case OGRwkbGeometryType::wkbCurvePolygonZM:
			AddPolygon<PolygonType>(dataElemRef, LinearGeometry(geo)->toPolygon()); break;

		case OGRwkbGeometryType::wkbMultiPolygon: 
		case OGRwkbGeometryType::wkbMultiPolygon25D:
		case OGRwkbGeometryType::wkbMultiPolygonM:
		case OGRwkbGeometryType::wkbMultiPolygonZM:
			AddMultiPolygon<PolygonType>(dataElemRef, geo->toMultiPolygon()); break;

		case OGRwkbGeometryType::wkbMultiLineString: 
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiLineString and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiSurface:
			AddMultiPolygon<PolygonType>(dataElemRef, LinearGeometry(geo)->toMultiPolygon()); break;

		default: 
			reportF(SeverityTypeID::ST_Warning, "Feature {} has type {}, which cannot be represented as GeoDMS Polygon.\n"
				"Hint: Configure a geometry attribute with ValueType=string and no ValueComposition to read the features as WKTs."
				, i + firstIndex, OGRGeometryTypeToName(geometry_type));
			Assign(dataElemRef, Undefined()); 
			break;
		}

		assert(data.data_size() == data.actual_data_size()); // no fragmentation
	}

	assert(data.data_size() == data.actual_data_size()); // no fragmentation

	Assign(dataArray, data);

	assert(dataArray.get_sa().data_size()== data.actual_data_size());
}

template <typename PolygonType>
void ReadMultiPointData(typename sequence_traits<PolygonType>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* m_hDS)
{
	assert(layer);

	DBG_START("ReadPolyData", typeid(PolygonType).name(), true);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	using dataBufType = typename sequence_traits<PolygonType>::container_type;
	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect: ReadPolyData"));

	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("reading Points of Feature {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, m_hDS); // once per read, not per feature (STG-A30)
	for (; i != size; ++i)
	{
		typename DataArray<PolygonType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, m_hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat->GetGeometryRef() : nullptr;

		if (!geo) {
			Assign(dataElemRef, Undefined());
			continue;
		}

		// Every geometry type used to be handed to toMultiPoint(), a static down-cast without a check:
		// on a layer that also holds lines or polygons (GeoJSON, a CSV with a WKT column, a generic
		// PostGIS geometry column) a line or polygon was read as if it were a multipoint, coordinates
		// as a count and a pointer. Each type now gives its own vertices.
		if (!AddVertices<PolygonType>(dataElemRef, geo))
		{
			reportF(SeverityTypeID::ST_Warning, "Feature {} has type {}, which cannot be represented as GeoDMS MultiPoint.\n"
				"Hint: Configure a geometry attribute with ValueType=string and no ValueComposition to read the features as WKTs."
				, i + firstIndex, OGRGeometryTypeToName(geo->getGeometryType()));
			Assign(dataElemRef, Undefined());
		}

		assert(data.data_size() == data.actual_data_size()); // no fragmentation
	}

	assert(data.data_size() == data.actual_data_size()); // no fragmentation

	Assign(dataArray, data);

	assert(dataArray.get_sa().data_size() == data.actual_data_size());
}

template <typename SeqType>
void ReadPolyZM(typename sequence_traits<SeqType>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* m_hDS, bool isZ)
{
	assert(layer);

	DBG_START("ReadPolyZM", typeid(SeqType).name(), true);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	using dataBufType = typename sequence_traits<SeqType>::container_type;
	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect: ReadPolyData"));

	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i, isZ]() -> SharedStr { return mySSPrintF("reading {} coordinates of Feature {}", isZ ? "Z": "M", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, m_hDS); // once per read, not per feature (STG-A30)
	for (; i != size; ++i)
	{
		typename DataArray<SeqType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, m_hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat->GetGeometryRef() : nullptr;

		if (!geo) {
			Assign(dataElemRef, Undefined());
			continue;
		}

		auto geometry_type = geo->getGeometryType();

		switch (geometry_type) {

		case OGRwkbGeometryType::wkbPoint:
		case OGRwkbGeometryType::wkbPoint25D:
		case OGRwkbGeometryType::wkbPointM:
		case OGRwkbGeometryType::wkbPointZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Point and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute without ValueComposition to read separate points."
				, i + firstIndex
			);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiPoint:
		case OGRwkbGeometryType::wkbMultiPoint25D:
		case OGRwkbGeometryType::wkbMultiPointM:
		case OGRwkbGeometryType::wkbMultiPointZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiPoint and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read MultiPoints."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbLineString:
		case OGRwkbGeometryType::wkbLineString25D:
		case OGRwkbGeometryType::wkbLineStringM:
		case OGRwkbGeometryType::wkbLineStringZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Linestring and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read Linestrings."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCircularString:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CircularString and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCompoundCurve:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CompoundCurve and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbPolygon:
		case OGRwkbGeometryType::wkbPolygon25D:
		case OGRwkbGeometryType::wkbPolygonM:
		case OGRwkbGeometryType::wkbPolygonZM:
			AddPolygonZM<SeqType>(dataElemRef, geo->toPolygon(), isZ); break;

		case OGRwkbGeometryType::wkbCurvePolygon:
		case OGRwkbGeometryType::wkbCurvePolygonM:
		case OGRwkbGeometryType::wkbCurvePolygonZM:
			AddPolygonZM<SeqType>(dataElemRef, LinearGeometry(geo)->toPolygon(), isZ); break;

		case OGRwkbGeometryType::wkbMultiPolygon:
		case OGRwkbGeometryType::wkbMultiPolygon25D:
		case OGRwkbGeometryType::wkbMultiPolygonM:
		case OGRwkbGeometryType::wkbMultiPolygonZM:
			AddMultiPolygonZM<SeqType>(dataElemRef, geo->toMultiPolygon(), isZ); break;

		case OGRwkbGeometryType::wkbMultiLineString:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiLineString and skipped as only Surfaces, aka (Multi)Polygons, are read.\n"
				"Hint: Configure another attribute with ValueComposition=sequence to read it as Linestring."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiSurface:
			AddMultiPolygonZM<SeqType>(dataElemRef, LinearGeometry(geo)->toMultiPolygon(), isZ); break;

		default:
			reportF(SeverityTypeID::ST_Warning, "Feature {} has type {}, which cannot be represented as GeoDMS Polygon.\n"
				"Hint: Configure a geometry attribute with ValueType=string and no ValueComposition to read the features as WKTs."
				, i + firstIndex, OGRGeometryTypeToName(geometry_type));
			Assign(dataElemRef, Undefined());
			break;
		}

		assert(data.data_size() == data.actual_data_size()); // no fragmentation
	}

	assert(data.data_size() == data.actual_data_size()); // no fragmentation

	Assign(dataArray, data);

	assert(dataArray.get_sa().data_size() == data.actual_data_size());
}

template <typename PolygonType>
void ReadLinestringData(typename sequence_traits<PolygonType>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* m_hDS)
{
	assert(layer);

	DBG_START("ReadLinestringData", typeid(PolygonType).name(), true);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	using dataBufType = typename sequence_traits<PolygonType>::container_type;

	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect: ReadLinestringData"));

	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("reading Points of Feature {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, m_hDS); // once per read, not per feature (STG-A30)
	for (; i != size; ++i)
	{
		typename DataArray<PolygonType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, m_hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat->GetGeometryRef() : nullptr;

		if (!geo) {
			Assign(dataElemRef, Undefined());
			continue;
		}

		auto geometry_type = geo->getGeometryType();

		switch (geometry_type) {

		case OGRwkbGeometryType::wkbPoint:
			AddPoint<PolygonType>(dataElemRef, geo->toPoint()); break;

		case OGRwkbGeometryType::wkbMultiPoint:
			AddMultiPoint<PolygonType>(dataElemRef, geo->toMultiPoint()); break;

		case OGRwkbGeometryType::wkbLineString:
		case OGRwkbGeometryType::wkbLineString25D:
		case OGRwkbGeometryType::wkbLineStringZM:
		case OGRwkbGeometryType::wkbLineStringM:
			AddLineString<PolygonType>(dataElemRef, geo->toLineString()); break;

		case OGRwkbGeometryType::wkbCircularString:
		case OGRwkbGeometryType::wkbCircularStringM:
		case OGRwkbGeometryType::wkbCircularStringZM:
			AddLineString<PolygonType>(dataElemRef, LinearGeometry(geo)->toLineString()); break;

		case OGRwkbGeometryType::wkbCompoundCurve:
		case OGRwkbGeometryType::wkbCompoundCurveM:
		case OGRwkbGeometryType::wkbCompoundCurveZM:
			AddLineString<PolygonType>(dataElemRef, LinearGeometry(geo)->toLineString()); break;

		case OGRwkbGeometryType::wkbPolygon:
		case OGRwkbGeometryType::wkbPolygonM:
		case OGRwkbGeometryType::wkbPolygonZM:
		case OGRwkbGeometryType::wkbPolygon25D:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Polygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCurvePolygon:
		case OGRwkbGeometryType::wkbCurvePolygonM:
		case OGRwkbGeometryType::wkbCurvePolygonZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CurvePolygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it as Polygon."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiPolygon:
		case OGRwkbGeometryType::wkbMultiPolygon25D:
		case OGRwkbGeometryType::wkbMultiPolygonM:
		case OGRwkbGeometryType::wkbMultiPolygonZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiPolygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiLineString:
		case OGRwkbGeometryType::wkbMultiLineString25D:
		case OGRwkbGeometryType::wkbMultiLineStringM:
		case OGRwkbGeometryType::wkbMultiLineStringZM:
			AddMultiLineString<PolygonType>(dataElemRef, geo->toMultiLineString()); break;

		case OGRwkbGeometryType::wkbMultiSurface:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiSurface and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it as MultiPolygon."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		default:
			reportF(SeverityTypeID::ST_Warning, "Feature {} has type {}, which cannot be represented as GeoDMS Point Sequence.\n"
				"Hint: Configure a geometry attribute with ValueType=string and no ValueComposition to read the features as WKTs."
				, i + firstIndex, OGRGeometryTypeToName(geometry_type));
			Assign(dataElemRef, Undefined());
			break;
		}

		assert(data.data_size() == data.actual_data_size()); // no fragmentation
	}

	assert(data.data_size() == data.actual_data_size()); // no fragmentation

	Assign(dataArray, data);

	dms_assert(dataArray.get_sa().data_size() == data.actual_data_size());
}

template <typename SeqType>
void ReadLinestringZM(typename sequence_traits<SeqType>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* m_hDS, bool isZ)
{
	assert(layer);

	DBG_START("ReadLinestringData", typeid(SeqType).name(), false);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	using dataBufType = typename sequence_traits<SeqType>::container_type;

	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect: ReadLinestringData"));

	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i, isZ]() -> SharedStr { return mySSPrintF("reading {} coordinates of Feature {}", isZ ? "Z": "M", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, m_hDS); // once per read, not per feature (STG-A30)
	for (; i != size; ++i)
	{
		typename DataArray<SeqType>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, m_hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat->GetGeometryRef() : nullptr;

		if (!geo) {
			Assign(dataElemRef, Undefined());
			continue;
		}

		auto geometry_type = geo->getGeometryType();

		switch (geometry_type) {

		case OGRwkbGeometryType::wkbPoint:
			AddPointZM<SeqType>(dataElemRef, geo->toPoint(), isZ); break;

		case OGRwkbGeometryType::wkbMultiPoint:
			AddMultiPointZM<SeqType>(dataElemRef, geo->toMultiPoint(), isZ); break;

		case OGRwkbGeometryType::wkbLineString:
		case OGRwkbGeometryType::wkbLineString25D:
		case OGRwkbGeometryType::wkbLineStringZM:
		case OGRwkbGeometryType::wkbLineStringM:
			AddLineStringZM<SeqType>(dataElemRef, geo->toLineString(), isZ); break;

		case OGRwkbGeometryType::wkbCircularString:
		case OGRwkbGeometryType::wkbCircularStringM:
		case OGRwkbGeometryType::wkbCircularStringZM:
			AddLineStringZM<SeqType>(dataElemRef, LinearGeometry(geo)->toLineString(), isZ); break;

		case OGRwkbGeometryType::wkbCompoundCurve:
		case OGRwkbGeometryType::wkbCompoundCurveM:
		case OGRwkbGeometryType::wkbCompoundCurveZM:
			AddLineStringZM<SeqType>(dataElemRef, LinearGeometry(geo)->toLineString(), isZ); break;

		case OGRwkbGeometryType::wkbPolygon:
		case OGRwkbGeometryType::wkbPolygonM:
		case OGRwkbGeometryType::wkbPolygonZM:
		case OGRwkbGeometryType::wkbPolygon25D:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a Polygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbCurvePolygon:
		case OGRwkbGeometryType::wkbCurvePolygonM:
		case OGRwkbGeometryType::wkbCurvePolygonZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a CurvePolygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it as Polygon."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiPolygon:
		case OGRwkbGeometryType::wkbMultiPolygon25D:
		case OGRwkbGeometryType::wkbMultiPolygonM:
		case OGRwkbGeometryType::wkbMultiPolygonZM:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiPolygon and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		case OGRwkbGeometryType::wkbMultiLineString:
		case OGRwkbGeometryType::wkbMultiLineString25D:
		case OGRwkbGeometryType::wkbMultiLineStringM:
		case OGRwkbGeometryType::wkbMultiLineStringZM:
			AddMultiLineStringZM<SeqType>(dataElemRef, geo->toMultiLineString(), isZ); break;

		case OGRwkbGeometryType::wkbMultiSurface:
			reportF(SeverityTypeID::ST_Warning, "Feature {} is a MultiSurface and skipped as only Curves, aka (Multi)Linestrings, and (sequences of) Points are read.\n"
				"Hint: Configure another attribute with ValueComposition=polygon to read it as MultiPolygon."
				, i + firstIndex);
			Assign(dataElemRef, Undefined());
			break;

		default:
			reportF(SeverityTypeID::ST_Warning, "Feature {} has type {}, which cannot be represented as GeoDMS Point Sequence.\n"
				"Hint: Configure a geometry attribute with ValueType=string and no ValueComposition to read the features as WKTs."
				, i + firstIndex, OGRGeometryTypeToName(geometry_type));
			Assign(dataElemRef, Undefined());
			break;
		}

		assert(data.data_size() == data.actual_data_size()); // no fragmentation
	}

	assert(data.data_size() == data.actual_data_size()); // no fragmentation

	Assign(dataArray, data);

	assert(dataArray.get_sa().data_size() == data.actual_data_size());
}

void ReadStringData(sequence_traits<SharedStr>::seq_t dataArray, OGRLayer* layer, SizeT firstIndex, SizeT size, ResourceHandle& readBuffer, GDALDataset* hDS)
{
	assert(layer);

	DBG_START("ReadStringData", "", true);

	DBG_TRACE(("firstIndex {}, size {}", firstIndex, size));

	SizeT numChars = 0;
	typedef sequence_traits<SharedStr>::container_type dataBufType;
	dataBufType& data = ResetReadBuffer<dataBufType>(readBuffer, size MG_DEBUG_ALLOCATOR_SRC("gdal_vect"));

	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading String Element {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, hDS); // once per read, not per feature (STG-A30)
	for (i=0; i!=size; ++i)
	{
		DataArray<SharedStr>::reference dataElemRef = data[i];

		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
		OGRGeometry* geo = feat ? feat ->GetGeometryRef() : nullptr;
		if (geo)
		{
			CplString result;
			geo->exportToWkt(&result.m_Text);
			if (result.m_Text)
			{
				dataElemRef.assign(result.m_Text, result.m_Text +strlen(result.m_Text) MG_DEBUG_ALLOCATOR_SRC("gdal.vect.ReadStringData"));
			}
		}
		else
			Assign( dataElemRef, Undefined() );
	}
	assert(data.data_size() == data.actual_data_size()); // no holes

	Assign(dataArray, data);

	assert(dataArray.get_sa().data_size() == data.actual_data_size());
}

SizeT LayerFieldEnable(OGRLayer* layer, CharPtrRange itemName, const Actor* context)
{
	assert(layer);
	SizeT fieldID ;

	ObserverPtr<OGRFeatureDefn> featureDefn = layer->GetLayerDefn();
	if (context) // attribute, not geometry
	{
		if (!itemName.empty())
		{
			fieldID = 0;
			while (fieldID < SizeT(featureDefn->GetFieldCount()))
			{
				CharPtr columnName = featureDefn->GetFieldDefn(fieldID)->GetNameRef();
				SizeT columnNameLen = StrLen(columnName);
				auto columnNameAsItemName = as_item_name(columnName, columnName + columnNameLen);
				if (!stricmp(itemName.first, columnNameAsItemName.c_str())) //layerNameSet.FieldNameToMappedName(featureDefn->GetFieldDefn(fieldID)->GetNameRef()).c_str()))
					goto found;
				fieldID++;
			}
		}
	}
	fieldID = -1;
found:

	featureDefn->SetGeometryIgnored(fieldID != SizeT(-1));
	for (SizeT i = 0, numFields = featureDefn->GetFieldCount(); i!=numFields; ++i)
	{
		ObserverPtr<OGRFieldDefn> fieldDefn = featureDefn->GetFieldDefn(i);
		fieldDefn->SetIgnored(fieldID != i);
	}
	return fieldID;
}

bool GdalVectSM::ReadGeometryZM(const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t, SizeT firstIndex, SizeT size, bool isZ, ValueComposition geometryComposition)
{
	assert(br);
	OGRLayer* layer = m_Layer;
	if (!t)
		LayerFieldEnable(layer, CharPtrRange(""), nullptr); // only set once

	const ValueClass* vc = ado->GetValuesType();
	auto vcId = vc->GetValueClassID();
	if (IsPolygonType(vcId))
	{
		auto vComposition = br->CurrWD()->GetValueComposition();
		if (vComposition == ValueComposition::Sequence) // not a polygon, but a (multi) linestring or multipoint
			reinterpret_cast<UInt8&>(vcId) -= static_cast<UInt8>(ValueClassID::NrPointTypes); // xPolygon -> xArc
	}
	switch (vcId)
	{
	case ValueClassID::VT_UInt32:
		ReadPointZM<UInt32>(mutable_array_cast<UInt32>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_Int32:
		ReadPointZM<Int32>(mutable_array_cast<Int32>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_UInt16:
		ReadPointZM<UInt16>(mutable_array_cast<UInt16>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_Int16:
		ReadPointZM<Int16>(mutable_array_cast<Int16>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_Float64:
		ReadPointZM<Float64>(mutable_array_cast<Float64>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_Float32:
		ReadPointZM<Float32>(mutable_array_cast<Float32>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS, isZ);
		break;

	case ValueClassID::VT_Float64Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<Float64Seq>(mutable_array_cast<Float64Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<Float64Seq>(mutable_array_cast<Float64Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;
	case ValueClassID::VT_Float32Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<Float32Seq>(mutable_array_cast<Float32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<Float32Seq>(mutable_array_cast<Float32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;
	case ValueClassID::VT_Int32Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<Int32Seq>(mutable_array_cast<Int32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<Int32Seq>(mutable_array_cast<Int32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;
	case ValueClassID::VT_UInt32Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<UInt32Seq>(mutable_array_cast<UInt32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<UInt32Seq>(mutable_array_cast<UInt32Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;
	case ValueClassID::VT_Int16Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<Int16Seq>(mutable_array_cast<Int16Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<Int16Seq>(mutable_array_cast<Int16Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;
	case ValueClassID::VT_UInt16Seq:
		if (geometryComposition == ValueComposition::Polygon)
			ReadPolyZM<UInt16Seq>(mutable_array_cast<UInt16Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		else
			ReadLinestringZM<UInt16Seq>(mutable_array_cast<UInt16Seq>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS, isZ);
		break;

	default:
		ado->throwItemErrorF(
			"GdalVectSM::ReadGeometryZM not implemented for DataItems with ValuesUnitType: {}",
			vc->GetNameID()
		);
	}

	m_CurrFeatureIndex += size;

	return true;
}

bool GdalVectSM::ReadGeometry(const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t, SizeT firstIndex, SizeT size)
{
	assert(br);
	assert(br->CurrWD());

	OGRLayer* layer = m_Layer;
	if (!t)
		LayerFieldEnable(layer, CharPtrRange(""), nullptr); // only set once

	const ValueClass* vc = ado->GetValuesType();
	auto vcId = vc->GetValueClassID();
	if (IsPolygonType(vcId))
	{
		auto vComposition = br->CurrWD()->GetValueComposition();
		if (vComposition == ValueComposition::Sequence) // not a polygon, but a (multi) linestring
			reinterpret_cast<UInt8&>(vcId) -= static_cast<UInt8>(ValueClassID::NrPointTypes); // xPolygon -> xArc
		if (vComposition == ValueComposition::MultiPoint) // not a polygon, but a multipoint
			reinterpret_cast<UInt8&>(vcId) += static_cast<UInt8>(ValueClassID::NrPointTypes); // xPolygon -> xMultiPoint
	}
	switch (vcId)
	{
		case ValueClassID::VT_DArc:     ReadLinestringData<DPolygon>(mutable_array_cast<DPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_DPolygon: ReadPolyData      <DPolygon>(mutable_array_cast<DPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_DMultiPoint: ReadMultiPointData      <DPolygon>(mutable_array_cast<DPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_FArc:     ReadLinestringData<FPolygon>(mutable_array_cast<FPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_FPolygon: ReadPolyData      <FPolygon>(mutable_array_cast<FPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_FMultiPoint: ReadMultiPointData      <FPolygon>(mutable_array_cast<FPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;

		case ValueClassID::VT_IArc:     ReadLinestringData<IPolygon>(mutable_array_cast<IPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_IPolygon: ReadPolyData      <IPolygon>(mutable_array_cast<IPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_IMultiPoint: ReadMultiPointData      <IPolygon>(mutable_array_cast<IPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_UArc:     ReadLinestringData<UPolygon>(mutable_array_cast<UPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_UPolygon: ReadPolyData      <UPolygon>(mutable_array_cast<UPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_UMultiPoint: ReadMultiPointData      <UPolygon>(mutable_array_cast<UPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_WArc:     ReadLinestringData<WPolygon>(mutable_array_cast<WPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_WPolygon: ReadPolyData      <WPolygon>(mutable_array_cast<WPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_WMultiPoint: ReadMultiPointData      <WPolygon>(mutable_array_cast<WPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_SArc:     ReadLinestringData<SPolygon>(mutable_array_cast<SPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_SPolygon: ReadPolyData      <SPolygon>(mutable_array_cast<SPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
		case ValueClassID::VT_SMultiPoint: ReadMultiPointData      <SPolygon>(mutable_array_cast<SPolygon>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;

		case ValueClassID::VT_DPoint: ReadPointData<DPoint>(mutable_array_cast<DPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;
		case ValueClassID::VT_FPoint: ReadPointData<FPoint>(mutable_array_cast<FPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;
		case ValueClassID::VT_IPoint: ReadPointData<IPoint>(mutable_array_cast<IPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;
		case ValueClassID::VT_UPoint: ReadPointData<UPoint>(mutable_array_cast<UPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;
		case ValueClassID::VT_SPoint: ReadPointData<SPoint>(mutable_array_cast<SPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;
		case ValueClassID::VT_WPoint: ReadPointData<WPoint>(mutable_array_cast<WPoint>(ado)->GetWritableTile(t), layer, firstIndex, size, m_hDS); break;

		case ValueClassID::VT_SharedStr: ReadStringData(mutable_array_cast<SharedStr>(ado)->GetWritableTile(t), layer, firstIndex, size, m_ReadBuffer, m_hDS); break;
	default:
			ado->throwItemErrorF(
				"GdalVectSM::ReadDataItem not implemented for DataItems with ValuesUnitType: {}", 
				vc->GetNameID()
			);
	}

	m_CurrFeatureIndex += size;

	return true;
}

void ReadStrAttrData(OGRLayer* layer, SizeT currFieldIndex, sequence_traits<SharedStr>::seq_t data, SizeT firstIndex, SizeT size, GDALDataset* hDS)
{
	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading String Field {}", i + firstIndex); }
	);

	bool interleaved = IsReadInterleaved(layer, hDS); // once per read, not per feature (STG-A30)
	for (; i!=size; ++i)
	{
		if (!(i & 0x0fff)) // every 4096 rows; 0xf000 checked 4096 rows in a row of every 65536 (STG-A30)
			ASyncContinueCheck();

		DataArray<SharedStr>::reference dataElemRef = data[i];
		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
		if (!feat)
		{
			Assign(dataElemRef, Undefined());
			continue;
		}

		bool feature_field_is_null = feat->IsFieldNull(currFieldIndex);
		bool feature_field_is_set = feat->IsFieldSet(currFieldIndex);

		if (feat && !feature_field_is_null && feature_field_is_set)
		{
			CharPtr fieldAsString;
			fieldAsString = feat->GetFieldAsString(currFieldIndex);
			dataElemRef.assign(fieldAsString, fieldAsString + StrLen(fieldAsString) MG_DEBUG_ALLOCATOR_SRC("gdal.vect.ReadStrAttrData"));
		}
		else
			Assign( dataElemRef, Undefined() );
	}
}

bool GDALFieldHasGenuineIntegerValue(const gdalVectImpl::FeaturePtr &feat, SizeT currFieldIndex, GIntBig field_as_int)
{
	if (!feat)
		return false;
	if (!feat->IsFieldSetAndNotNull(currFieldIndex))
		return false;

	if (field_as_int == 0)
		if (std::strcmp(feat->GetFieldAsString(currFieldIndex), "0") != 0)
			return false;

	return true;
}

bool GDALFieldHasGenuineDoubleValue(const gdalVectImpl::FeaturePtr& feat, SizeT currFieldIndex, Float64 field_as_double)
{
	if (!feat)
		return false;
	if (!feat->IsFieldSetAndNotNull(currFieldIndex))
		return false;
	if (field_as_double != 0)
		return true;
	auto fieldAsCharPtr = feat->GetFieldAsString(currFieldIndex); // OGR owns it: a per-feature scratch buffer, valid until the next GetFieldAsString on this feature; consumed right below
	if (!fieldAsCharPtr || !*fieldAsCharPtr)
		return false;
	Float64 fieldAsFloat64 = 0;
	AssignValueFromCharPtr(fieldAsFloat64, fieldAsCharPtr);
	if (fieldAsFloat64 == 0)
	{
		dms_assert(IsDefined(fieldAsFloat64));
		return true;
	}
	return false;
}

template <typename T>
void ReadInt32AttrData(OGRLayer* layer, SizeT currFieldIndex, typename sequence_traits<T>::seq_t data, SizeT firstIndex, SizeT size, GDALDataset* hDS)
{
	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading Int32 Field {}", i + firstIndex); }
	);

	if (IsReadInterleaved(layer, hDS))
		for (; i != size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];

			gdalVectImpl::FeaturePtr feat =  GetNextFeatureInterleaved(layer, hDS);
			if (!feat) // the layer yielded fewer features than its count: undefined, as ReadStrAttrData does
			{
				Assign(dataElemRef, Undefined());
				continue;
			}

			auto field_as_int = feat->GetFieldAsInteger(currFieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, currFieldIndex, field_as_int))
				dataElemRef = field_as_int;
			else
				Assign(dataElemRef, Undefined()); // throw error if value ie 1.23254
		}
	else
		for (; i!=size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];

			gdalVectImpl::FeaturePtr feat = layer->GetNextFeature();
			if (!feat)
			{
				Assign(dataElemRef, Undefined());
				continue;
			}

			auto field_as_int = feat->GetFieldAsInteger(currFieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, currFieldIndex, field_as_int))
				dataElemRef = field_as_int;
			else
				Assign( dataElemRef, Undefined() ); // throw error if value ie 1.23254
		}
}

template <typename T>
void ReadInt64AttrData(OGRLayer* layer, SizeT currFieldIndex, typename sequence_traits<T>::seq_t data, SizeT firstIndex, SizeT size, GDALDataset* hDS)
{
	SizeT i = 0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading Int64 Field {}", i + firstIndex); }
	);

	if (IsReadInterleaved(layer, hDS)) {
		for (; i != size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];

			gdalVectImpl::FeaturePtr feat = GetNextFeatureInterleaved(layer, hDS);
			if (!feat)
			{
				Assign(dataElemRef, Undefined());
				continue;
			}

			auto field_as_int = feat->GetFieldAsInteger64(currFieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, currFieldIndex, field_as_int))
				dataElemRef = field_as_int;
			else
				Assign(dataElemRef, Undefined());
		}
	} else {
		for (; i != size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];
			gdalVectImpl::FeaturePtr feat = layer->GetNextFeature();
			if (!feat)
			{
				Assign(dataElemRef, Undefined());
				continue;
			}

			auto field_as_int = feat->GetFieldAsInteger64(currFieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, currFieldIndex, field_as_int))
				dataElemRef = field_as_int;
			else
				Assign(dataElemRef, Undefined());
		}
	}
}

template <typename T>
void ReadDoubleAttrData(OGRLayer* layer, SizeT currFieldIndex, typename sequence_traits<T>::seq_t data, SizeT firstIndex, SizeT size, GDALDataset* hDS)
{
	SizeT i=0;
	auto lch = MakeLCH(
		[firstIndex, &i]() -> SharedStr { return mySSPrintF("Reading Float64 Field {}", i + firstIndex); }
	);

	if (IsReadInterleaved(layer, hDS)) {
		for (; i != size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];

			gdalVectImpl::FeaturePtr feat = GetNextFeatureInterleaved(layer, hDS);
			if (!feat)
			{
				Assign(dataElemRef, Undefined());
				continue;
			}
			auto field_as_double = feat->GetFieldAsDouble(currFieldIndex);
			if (GDALFieldHasGenuineDoubleValue(feat, currFieldIndex, field_as_double))
				dataElemRef = field_as_double;
			else
				Assign(dataElemRef, Undefined());
		}
	} else {
		for (; i != size; ++i)
		{
			typename DataArray<T>::reference dataElemRef = data[i];

			gdalVectImpl::FeaturePtr feat = layer->GetNextFeature();
			if (!feat)
			{
				Assign(dataElemRef, Undefined());
				continue;
			}
			auto field_as_double = feat->GetFieldAsDouble(currFieldIndex);
			if (GDALFieldHasGenuineDoubleValue(feat, currFieldIndex, field_as_double))
				dataElemRef = field_as_double;
			else
				Assign(dataElemRef, Undefined());
		}
	}
}

OGRLayer* GdalVectSM::Layer(const GdalVectlMetaInfo* br) const
{
	assert(br);
	assert(m_hDS);

	if (!m_Layer)
		throwErrorF("gdal.vect","cannot open layer {}{}", br->m_NameID, (m_hDS->GetLayerCount() == 1) ? "" : ", multiple layers available");
	return m_Layer;
}

// *****************************************************************************
// #587 S4: several attributes of one layer in one pass over its features
// *****************************************************************************

namespace {

	using feature_ptr = gdalVectImpl::FeaturePtr;

	// the field of a configured attribute: its item name against the field names as item names, the
	// match LayerFieldEnable makes
	SizeT FindLayerField(OGRFeatureDefn* featureDefn, const SharedStr& itemName)
	{
		for (SizeT fieldID = 0, n = featureDefn->GetFieldCount(); fieldID != n; ++fieldID)
		{
			CharPtr columnName = featureDefn->GetFieldDefn(fieldID)->GetNameRef();
			auto columnNameAsItemName = as_item_name(columnName, columnName + StrLen(columnName));
			if (!stricmp(itemName.c_str(), columnNameAsItemName.c_str()))
				return fieldID;
		}
		return SizeT(-1);
	}

	// what one feature contributes to one attribute: the element assignments of ReadInt32AttrData,
	// ReadInt64AttrData, ReadDoubleAttrData and ReadStrAttrData, each without its own loop
	template <typename T>
	void AssignIntegerField(typename DataArray<T>::reference ref, const feature_ptr& feat, SizeT fieldIndex, bool wide)
	{
		if (!feat) // the layer yielded fewer features than its count: undefined, as the single-attribute readers do
		{
			Assign(ref, Undefined());
			return;
		}
		if (wide)
		{
			auto v = feat->GetFieldAsInteger64(fieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, fieldIndex, v))
				ref = v;
			else
				Assign(ref, Undefined());
		}
		else
		{
			auto v = feat->GetFieldAsInteger(fieldIndex);
			if (GDALFieldHasGenuineIntegerValue(feat, fieldIndex, v))
				ref = v;
			else
				Assign(ref, Undefined());
		}
	}

	template <typename T>
	void AssignDoubleField(typename DataArray<T>::reference ref, const feature_ptr& feat, SizeT fieldIndex)
	{
		if (!feat)
		{
			Assign(ref, Undefined());
			return;
		}
		auto v = feat->GetFieldAsDouble(fieldIndex);
		if (GDALFieldHasGenuineDoubleValue(feat, fieldIndex, v))
			ref = v;
		else
			Assign(ref, Undefined());
	}

	void AssignStringField(DataArray<SharedStr>::reference ref, const feature_ptr& feat, SizeT fieldIndex)
	{
		if (feat && !feat->IsFieldNull(fieldIndex) && feat->IsFieldSet(fieldIndex))
		{
			CharPtr fieldAsString = feat->GetFieldAsString(fieldIndex);
			ref.assign(fieldAsString, fieldAsString + StrLen(fieldAsString) MG_DEBUG_ALLOCATOR_SRC("gdal.vect.ReadDataItemsAtOnce"));
		}
		else
			Assign(ref, Undefined());
	}

	enum class field_kind { integer32, integer64, floating };
	using field_writer = std::function<void(const feature_ptr&, SizeT)>;

	template <typename T>
	field_writer MakeNumericWriter(AbstrDataObject* ado, tile_id t, SizeT fieldIndex, field_kind kind)
	{
		auto tile = mutable_array_cast<T>(ado)->GetWritableTile(t, dms_rw_mode::write_only_all); // the writer holds the tile it writes into, not only a view of it
		switch (kind)
		{
		case field_kind::integer32: return [tile, fieldIndex](const feature_ptr& f, SizeT i) mutable { AssignIntegerField<T>(tile[i], f, fieldIndex, false); };
		case field_kind::integer64: return [tile, fieldIndex](const feature_ptr& f, SizeT i) mutable { AssignIntegerField<T>(tile[i], f, fieldIndex, true ); };
		default:                    return [tile, fieldIndex](const feature_ptr& f, SizeT i) mutable { AssignDoubleField <T>(tile[i], f, fieldIndex); };
		}
	}

	// The combinations MakeFieldWriter admits, tested per column before the table is read, so that a column
	// of another type fails as its own attribute: thrown from inside the tile loop, the conflict failed every
	// member of the table that was not done yet, the other columns and the geometry included.
	bool FieldGoesInto(ValueClassID fieldType, ValueClassID targetType)
	{
		switch (fieldType)
		{
		case ValueClassID::VT_Unknown:
		case ValueClassID::VT_SharedStr:
			if (targetType == ValueClassID::VT_SharedStr)
				return true;
			break;
		case ValueClassID::VT_Int64:
		case ValueClassID::VT_Bool:
		case ValueClassID::VT_UInt16:
		case ValueClassID::VT_Int16:
		case ValueClassID::VT_Int32:
			break;
		case ValueClassID::VT_Float32:
		case ValueClassID::VT_Float64:
			switch (targetType)
			{
			case ValueClassID::VT_Bool: case ValueClassID::VT_UInt2: case ValueClassID::VT_UInt4: case ValueClassID::VT_Int64: case ValueClassID::VT_UInt64:
				return false;
			default:
				break;
			}
			break;
		default:
			return false;
		}
		switch (targetType)
		{
#define INSTANTIATE(T) case ValueClassID::VT_##T: return true;
			INSTANTIATE_NUM_ORG
			INSTANTIATE_UINTS_NEW
			INSTANTIATE_BOOL
#undef INSTANTIATE
		default:
			return false;
		}
	}

	SharedStr ValueClassName(ValueClassID id)
	{
		auto vc = ValueClass::FindByValueClassID(id);
		return vc ? vc->GetName() : SharedStr("unknown");
	}

	// the matrix of ReadAttrData: the field's OGR type says how a feature's value is taken, the target's
	// value type where it goes; the same combinations are admitted, see FieldGoesInto
	field_writer MakeFieldWriter(AbstrDataObject* ado, tile_id t, SizeT fieldIndex, ValueClassID fieldType, ValueClassID targetType)
	{
		field_kind kind = field_kind::integer64;
		switch (fieldType)
		{
		case ValueClassID::VT_Unknown:
		case ValueClassID::VT_SharedStr:
			if (targetType == ValueClassID::VT_SharedStr)
			{
				auto tile = mutable_array_cast<SharedStr>(ado)->GetWritableTile(t, dms_rw_mode::write_only_all); // as in MakeNumericWriter
				return [tile, fieldIndex](const feature_ptr& f, SizeT i) mutable { AssignStringField(tile[i], f, fieldIndex); };
			}
			kind = (targetType == ValueClassID::VT_Float32 || targetType == ValueClassID::VT_Float64) ? field_kind::floating : field_kind::integer64;
			break;
		case ValueClassID::VT_Int64:
			kind = field_kind::integer64;
			break;
		case ValueClassID::VT_Bool:
		case ValueClassID::VT_UInt16:
		case ValueClassID::VT_Int16:
		case ValueClassID::VT_Int32:
			kind = field_kind::integer32;
			break;
		case ValueClassID::VT_Float32:
		case ValueClassID::VT_Float64:
			kind = field_kind::floating;
			switch (targetType)
			{
			case ValueClassID::VT_Bool: case ValueClassID::VT_UInt2: case ValueClassID::VT_UInt4: case ValueClassID::VT_Int64: case ValueClassID::VT_UInt64:
				goto typeConflict; // as ReadAttrData: a floating field does not go into these
			default:
				break;
			}
			break;
		default:
			goto typeConflict;
		}
		switch (targetType)
		{
#define INSTANTIATE(T) case ValueClassID::VT_##T: return MakeNumericWriter<T>(ado, t, fieldIndex, kind);
			INSTANTIATE_NUM_ORG
			INSTANTIATE_UINTS_NEW // uint4, uint2: from integer and string fields, as ReadAttrData admits
			INSTANTIATE_BOOL      // bool, the OGR boolean subtype
#undef INSTANTIATE
		default:
			break;
		}
	typeConflict:
		throwErrorF("gdal.vect", "Cannot read attribute data of type {} into attribute of type {}", ValueClassName(fieldType), ValueClassName(targetType));
	}

} // anonymous namespace

void GdalVectSM::ReadDataItemsAtOnce(std::vector<ReadTarget>& targets)
{
	assert(IsOpen());
	OGRLayer* layer = m_Layer;
	MG_CHECK(layer);
	OGRFeatureDefn* featureDefn = layer->GetLayerDefn();
	MG_CHECK(featureDefn);

	struct column
	{
		ReadTarget*  m_Target;
		SizeT        m_FieldIndex;
		ValueClassID m_FieldType, m_TargetType;
		std::unique_ptr<DataWriteLock> m_Lock;
	};
	std::vector<column> columns;
	for (auto& target : targets)
	{
		auto br = debug_cast<const GdalVectlMetaInfo*>(target.m_MetaInfo.get());
		auto cfg = br->CurrRD(); // the configured attribute: its name and values type name the column
		MG_CHECK(cfg);
		auto nameID = cfg->GetNameID();
		if (nameID == token::geometry || nameID == token::geometry_z || nameID == token::geometry_m || cfg->GetAbstrValuesUnit()->GetValueType()->GetNrDims() == 2)
			continue; // a geometry has a pass of its own (ReadGeometry); left not done
		auto fieldIndex = FindLayerField(featureDefn, cfg->GetName());
		if (fieldIndex == SizeT(-1))
		{
			target.m_Item->Fail(mySSPrintF("No column '{}' available in datasource", br->m_RelativeName).c_str(), FailType::Data);
			target.m_Done = true;
			continue;
		}
		auto fieldDefn = featureDefn->GetFieldDefn(fieldIndex);
		auto fieldType = fieldDefn ? gdalVectImpl::OGR2ValueType(fieldDefn->GetType(), fieldDefn->GetSubType()) : ValueClassID::VT_Unknown;
		auto targetType = target.m_Item->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		if (!FieldGoesInto(fieldType, targetType))
		{
			target.m_Item->Fail(mySSPrintF("Cannot read attribute data of type {} into attribute of type {}"
				, ValueClassName(fieldType), ValueClassName(targetType)).c_str(), FailType::Data);
			target.m_Done = true;
			continue;
		}
		columns.push_back(column{ &target, fieldIndex, fieldType, targetType, nullptr });
	}
	if (columns.empty())
		return;

	// exactly these fields, no geometry
	featureDefn->SetGeometryIgnored(true);
	for (SizeT i = 0, n = featureDefn->GetFieldCount(); i != n; ++i)
	{
		bool wanted = std::any_of(columns.begin(), columns.end(), [i](const column& c) { return c.m_FieldIndex == i; });
		featureDefn->GetFieldDefn(i)->SetIgnored(!wanted);
	}
	m_CurrFieldIndex = SizeT(-1); // a single-attribute read that follows selects its field anew

	for (auto& c : columns)
		c.m_Lock = std::make_unique<DataWriteLock>(c.m_Target->m_Item, dms_rw_mode::write_only_mustzero);

	auto trd = columns.front().m_Lock->get_ptr()->GetTiledRangeData();
	MG_CHECK(trd);
	GDALDataset* hDS = m_hDS;
	bool interleaved = IsReadInterleaved(layer, hDS);
	// A pass starts at the first feature. GetNextFeatureInterleaved advances the dataset-level cursor
	// of a random-layer-read dataset (OSM), which the layer's ResetReading leaves where it is;
	// the geometry pass that follows this one under the same handle starts from that cursor.
	layer->ResetReading();
	if (interleaved)
		hDS->ResetReading();
	m_CurrFeatureIndex = 0;
	for (tile_id t = 0, tn = trd->GetNrTiles(); t != tn; ++t)
	{
		SizeT firstIndex = trd->GetFirstRowIndex(t);
		SizeT size = trd->GetTileSize(t);
		if (!size)
			continue;
		SetCurrFeatureIndex(firstIndex);

		std::vector<field_writer> writers;
		writers.reserve(columns.size());
		for (auto& c : columns)
			writers.push_back(MakeFieldWriter(c.m_Lock->get_ptr(), t, c.m_FieldIndex, c.m_FieldType, c.m_TargetType));

		for (SizeT i = 0; i != size; ++i)
		{
			if (!(i & 0xfff))
				ASyncContinueCheck();
			feature_ptr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
			for (auto& w : writers)
				w(feat, i);
		}
		m_CurrFeatureIndex += size;
	}
	for (auto& c : columns)
	{
		c.m_Lock->Commit();
		c.m_Target->m_Done = true;
	}
	// The geometry pass that follows under the same handle reads the features again. A driver may
	// compose its statement at ResetReading from the ignore flags of that moment (geopackage does),
	// so every column is enabled again before the cursors are reset; the pass ignores what it does
	// not need, as a read of its own does after opening the dataset.
	featureDefn->SetGeometryIgnored(false);
	for (SizeT i = 0, n = featureDefn->GetFieldCount(); i != n; ++i)
		featureDefn->GetFieldDefn(i)->SetIgnored(false);
	layer->ResetReading();
	if (interleaved)
		hDS->ResetReading();
	m_CurrFeatureIndex = 0;
}


bool GdalVectSM::ReadAttrData(const GdalVectlMetaInfo* br, AbstrDataObject * ado, tile_id t, SizeT firstIndex, SizeT size)
{
	OGRLayer* layer = Layer(br);
	if (layer && t==0 && firstIndex == 0 && size)
		layer->ResetReading();
	// TODO G8: REMOVE following if, as it should have been set by the GdalVectlMetaInfo provider
	if (m_CurrFieldIndex==SizeT(-1)) {
		// TODO: Lock.
		auto adi = br->CurrRD(); // the configured attribute names the column; the data target is a cache item
		m_CurrFieldIndex = LayerFieldEnable(layer, adi->GetName().c_str(), adi.get()); // only set once
		if (m_CurrFieldIndex == SizeT(-1))
			throwErrorF("GdalVectSM::ReadAttrData", "No column '{}' available in datasource", br->m_RelativeName);
	}
	assert(m_CurrFieldIndex != SizeT(-1));

	OGRFeatureDefn* layerDefn = layer->GetLayerDefn();
	MG_CHECK(layerDefn);
	OGRFieldDefn* fieldDefn = layerDefn->GetFieldDefn(m_CurrFieldIndex);
	
	ValueClassID ft = fieldDefn ? gdalVectImpl::OGR2ValueType(fieldDefn->GetType(), fieldDefn->GetSubType()) : ValueClassID::VT_Unknown;
	ValueClassID at = ado->GetValuesType()->GetValueClassID();

	switch (ft)
	{
		case ValueClassID::VT_Unknown:
		case ValueClassID::VT_SharedStr: switch (at) {
			case ValueClassID::VT_SharedStr: ::ReadStrAttrData            (layer, m_CurrFieldIndex, mutable_array_cast<SharedStr>(ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Bool:      ::ReadInt64AttrData<Bool>    (layer, m_CurrFieldIndex, mutable_array_cast<Bool>     (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt2:     ::ReadInt64AttrData<UInt2>   (layer, m_CurrFieldIndex, mutable_array_cast<UInt2>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt4:     ::ReadInt64AttrData<UInt4>   (layer, m_CurrFieldIndex, mutable_array_cast<UInt4>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int64:     ::ReadInt64AttrData< Int64>  (layer, m_CurrFieldIndex, mutable_array_cast<Int64>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt64:    ::ReadInt64AttrData<UInt64>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt64>   (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int32:     ::ReadInt64AttrData< Int32>  (layer, m_CurrFieldIndex, mutable_array_cast<Int32>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt32:    ::ReadInt64AttrData<UInt32>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt32>   (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int16:     ::ReadInt64AttrData< Int16>  (layer, m_CurrFieldIndex, mutable_array_cast<Int16>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt16:    ::ReadInt64AttrData<UInt16>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt16>   (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int8:      ::ReadInt64AttrData< Int8 >  (layer, m_CurrFieldIndex, mutable_array_cast<Int8>     (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt8:     ::ReadInt64AttrData<UInt8 >  (layer, m_CurrFieldIndex, mutable_array_cast<UInt8>    (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float32:   ::ReadDoubleAttrData<Float32>(layer, m_CurrFieldIndex, mutable_array_cast<Float32>  (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float64:   ::ReadDoubleAttrData<Float64>(layer, m_CurrFieldIndex, mutable_array_cast<Float64>  (ado)->GetWritableTile(t, dms_rw_mode::write_only_all), firstIndex, size, m_hDS); goto ready;
			default: goto typeConflict;
		}

		// gdal subtypes
		case ValueClassID::VT_Int64: switch (at) {
			case ValueClassID::VT_Bool:    ::ReadInt64AttrData<Bool>   (layer, m_CurrFieldIndex, mutable_array_cast<Bool> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt2:   ::ReadInt64AttrData<UInt2>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt2> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt4:   ::ReadInt64AttrData<UInt4>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt4> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int64:   ::ReadInt64AttrData< Int64> (layer, m_CurrFieldIndex, mutable_array_cast<Int64> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt64:  ::ReadInt64AttrData<UInt64> (layer, m_CurrFieldIndex, mutable_array_cast<UInt64>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int32:   ::ReadInt64AttrData< Int32> (layer, m_CurrFieldIndex, mutable_array_cast<Int32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt32:  ::ReadInt64AttrData<UInt32> (layer, m_CurrFieldIndex, mutable_array_cast<UInt32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int16:   ::ReadInt64AttrData< Int16> (layer, m_CurrFieldIndex, mutable_array_cast<Int16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt16:  ::ReadInt64AttrData<UInt16> (layer, m_CurrFieldIndex, mutable_array_cast<UInt16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int8:    ::ReadInt64AttrData< Int8 > (layer, m_CurrFieldIndex, mutable_array_cast<Int8> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt8:   ::ReadInt64AttrData<UInt8 > (layer, m_CurrFieldIndex, mutable_array_cast<UInt8> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float32: ::ReadInt64AttrData<Float32>(layer, m_CurrFieldIndex, mutable_array_cast<Float32>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float64: ::ReadInt64AttrData<Float64>(layer, m_CurrFieldIndex, mutable_array_cast<Float64>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			default: goto typeConflict;
		}
		case ValueClassID::VT_Bool:
		case ValueClassID::VT_UInt16:
		case ValueClassID::VT_Int16:
		case ValueClassID::VT_Int32: switch (at) {
			case ValueClassID::VT_Bool:    ::ReadInt32AttrData<Bool >  (layer, m_CurrFieldIndex, mutable_array_cast<Bool> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt2:   ::ReadInt32AttrData<UInt2>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt2> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt4:   ::ReadInt32AttrData<UInt4>  (layer, m_CurrFieldIndex, mutable_array_cast<UInt4> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int64:   ::ReadInt32AttrData< Int64> (layer, m_CurrFieldIndex, mutable_array_cast<Int64> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt64:  ::ReadInt32AttrData<UInt64> (layer, m_CurrFieldIndex, mutable_array_cast<UInt64>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int32:   ::ReadInt32AttrData< Int32> (layer, m_CurrFieldIndex, mutable_array_cast< Int32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt32:  ::ReadInt32AttrData<UInt32> (layer, m_CurrFieldIndex, mutable_array_cast<UInt32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int16:   ::ReadInt32AttrData< Int16> (layer, m_CurrFieldIndex, mutable_array_cast< Int16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt16:  ::ReadInt32AttrData<UInt16> (layer, m_CurrFieldIndex, mutable_array_cast<UInt16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int8:    ::ReadInt32AttrData< Int8 > (layer, m_CurrFieldIndex, mutable_array_cast< Int8 > (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt8:   ::ReadInt32AttrData<UInt8 > (layer, m_CurrFieldIndex, mutable_array_cast<UInt8 > (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float32: ::ReadInt32AttrData<Float32>(layer, m_CurrFieldIndex, mutable_array_cast<Float32>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float64: ::ReadInt32AttrData<Float64>(layer, m_CurrFieldIndex, mutable_array_cast<Float64>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			default: goto typeConflict;
		}

		case ValueClassID::VT_Float32:
		case ValueClassID::VT_Float64: switch (at) {
			case ValueClassID::VT_Int32:   ::ReadDoubleAttrData< Int32> (layer, m_CurrFieldIndex, mutable_array_cast< Int32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt32:  ::ReadDoubleAttrData<UInt32> (layer, m_CurrFieldIndex, mutable_array_cast<UInt32> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int16:   ::ReadDoubleAttrData< Int16> (layer, m_CurrFieldIndex, mutable_array_cast< Int16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt16:  ::ReadDoubleAttrData<UInt16> (layer, m_CurrFieldIndex, mutable_array_cast<UInt16> (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Int8:    ::ReadDoubleAttrData< Int8 > (layer, m_CurrFieldIndex, mutable_array_cast< Int8 > (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_UInt8:   ::ReadDoubleAttrData<UInt8 > (layer, m_CurrFieldIndex, mutable_array_cast<UInt8 > (ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float32: ::ReadDoubleAttrData<Float32>(layer, m_CurrFieldIndex, mutable_array_cast<Float32>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			case ValueClassID::VT_Float64: ::ReadDoubleAttrData<Float64>(layer, m_CurrFieldIndex, mutable_array_cast<Float64>(ado)->GetWritableTile(t).get_view(), firstIndex, size, m_hDS); goto ready;
			default: goto typeConflict;
		}
		default: goto typeConflict;
	}
ready:
	m_CurrFeatureIndex += size;
	return true;
typeConflict:
	throwErrorF("gdal.vect", "Cannot read attribute data of type {} into attribute of type {}", ValueClassName(ft), ValueClassName(at));
}

void GdalVectSM::SetCurrFeatureIndex(SizeT firstFeatureIndex) const
{
	assert(IsDefined(firstFeatureIndex));
	auto layer = m_Layer;
	assert(layer);

	GDAL_ErrorFrame gdal_error_frame;
	GDALDataset* hDS = m_hDS;
	bool interleaved = IsReadInterleaved(layer, hDS);
	if (firstFeatureIndex < m_CurrFeatureIndex)
	{
		// The index follows the cursor: left at its higher value, it made every later tile seek again, and a skip
		// forward from it end at the wrong feature (STG-A26).
		if (interleaved) // SetNextByIndex leaves the cursor of the dataset where it is
		{
			layer->ResetReading();
			hDS->ResetReading();
			m_CurrFeatureIndex = 0;
		}
		else
		{
			layer->SetNextByIndex(firstFeatureIndex);
			m_CurrFeatureIndex = firstFeatureIndex;
		}
	}
	while (m_CurrFeatureIndex < firstFeatureIndex)
	{
		gdalVectImpl::FeaturePtr feat = interleaved ? GetNextFeatureInterleaved(layer, hDS) : layer->GetNextFeature();
		++m_CurrFeatureIndex;
	}
}

bool GdalVectSM::ReadLayerData(const GdalVectlMetaInfo* br, AbstrDataObject* ado, tile_id t)
{
	auto trd = ado->GetTiledRangeData();
	SizeT firstIndex = trd->GetFirstRowIndex(t);
	auto size      = trd->GetTileSize(t);
	if (size)
		SetCurrFeatureIndex(firstIndex);

	auto adi = br->CurrRD();
	if (adi->GetNameID() == token::geometry || adi->GetAbstrValuesUnit()->GetValueType()->GetNrDims() == 2)
		return ReadGeometry(br, ado, t, firstIndex, size);
	if (adi->GetNameID() == token::geometry_z)
		return ReadGeometryZM(br, ado, t, firstIndex, size, true, br->GetValueComposition());
	if (adi->GetNameID() == token::geometry_m)
		return ReadGeometryZM(br, ado, t, firstIndex, size, false, br->GetValueComposition());
	return ReadAttrData(br, ado, t, firstIndex, size);
}

StorageMetaInfoPtr GdalVectSM::GetMetaInfo(const TreeItem* storageHolder, TreeItem* adi, StorageAction sa) const
{
	return std::make_unique<GdalVectlMetaInfo>(this, storageHolder, adi);
}

FileResult GdalVectSM::ReadDataItem(StorageMetaInfoPtr smi, AbstrDataObject* borrowedReadResultHolder, tile_id t)
{
	dms_assert(IsOpen());

	return FileResult::require(ReadLayerData(debug_cast<const GdalVectlMetaInfo*>(smi.get()), borrowedReadResultHolder, t), "faied to read layer data");
}

OGRLayer* GetLayerFromDataItem(GDALDatasetHandle& m_hDS, SharedStr layername)
{
	SizeT layerCount = m_hDS->GetLayerCount();
	OGRLayer* layer =
		(layerCount == 1)
		? m_hDS->GetLayer(0)
		: m_hDS->GetLayerByName(layername.c_str());

	return layer;
}

SizeT ReadUnitRangeInterleaved(OGRLayer* layer, GDALDataset* m_hDS)
{
	SizeT count = 0;
	OGRLayer* poFeatureLayer = nullptr;

	while (true)
	{
		gdalVectImpl::FeaturePtr poFeature = m_hDS->GetNextFeature(&poFeatureLayer, nullptr, nullptr, nullptr);
		if (poFeature == nullptr)
			break;

		if (layer->GetName() != poFeatureLayer->GetName())
			continue;

		count++;
	}

	m_hDS->ResetReading(); // Reset read cursor

	return count;
}

bool GdalVectSM::WriteUnitRange(StorageMetaInfoPtr&& smi)
{
	DBG_START("gdal.vect", "WriteUnitRange", false);
	return true;
}

template<typename PointType>
void SetPointGeometryForFeature(OGRFeature * feature, PointType p, ValueComposition vc)
{
	dms_assert(vc == ValueComposition::Single);
	OGRPoint pt;
	pt.setX(p.X());
	pt.setY(p.Y());
	feature->SetGeometry(&pt); // TODO: makes a copy, switch to SetGeometryDirectly
}

template<typename SequenceType>
void SetArcGeometryForFeature(OGRFeature* feature, SequenceType b, ValueComposition vc)
{
	dms_assert(vc == ValueComposition::Sequence);
	auto OGRLine = (OGRLineString*)OGRGeometryFactory::createGeometry(wkbLineString);

	typedef typename sequence_traits<SequenceType>::container_type SequenceArray;
//	typename DataArrayBase<SequenceType>::const_reference sequence = b;

	for (auto&& p : b) {
		OGRPoint pt(p.X(), p.Y());
		OGRLine->addPoint(&pt);
	}
	feature->SetGeometryDirectly(OGRLine); // takes ownership: SetGeometry copied it, and the factory line leaked
}

template<typename SequenceType>
void SetMultiPointGeometryForFeature(OGRFeature* feature, SequenceType b, ValueComposition vc)
{
	dms_assert(vc == ValueComposition::MultiPoint);
	auto ogrMultiPoint = std::make_unique<OGRMultiPoint>();
	for (auto&& p : b)
		ogrMultiPoint->addGeometryDirectly(new OGRPoint(p.X(), p.Y()));
	feature->SetGeometryDirectly(ogrMultiPoint.release());
}

template<typename PointType>
void SetPolygonGeometryForFeature(OGRFeature* feature, SA_ConstReference<PointType> pointSequence)
{
	using PolygonType  = typename sequence_traits<PointType  >::container_type;
	using PolygonArray = typename sequence_traits<PolygonType>::container_type;

	auto ri = SA_ConstRingIterator<PointType>(pointSequence, 0);
	auto re = SA_ConstRingIterator<PointType>(pointSequence, -1);

	std::unique_ptr<OGRPolygon> ogrPoly;
	std::unique_ptr<OGRMultiPolygon> ogrMultiPoly;
	bool currOuterIsClockwise = false;

	for (; ri != re; ++ri)
	{
		auto ogrRing = std::unique_ptr<OGRLinearRing>(debug_cast<OGRLinearRing*>(OGRGeometryFactory::createGeometry(wkbLinearRing)));

		for (const auto& p : *ri) { // points; outer-rings clock-wise, inner rings in reverse order
			OGRPoint pt;
			pt.setX(p.X());
			pt.setY(p.Y());
			ogrRing->addPoint(&pt);
		}
		// A GeoDMS polygon value need not repeat a ring's first point at the end; every format that
		// takes a polygon requires it, and GDAL does not add it for us -- an ESRI Shapefile written
		// from such a value is refused by gdal.vect on the way back in with "Non closed ring
		// detected" / "Check Failed Error: ring->getY(0) == ring->getY(numPoints-1)". Close before
		// isClockwise() below, which reads the last point as the repeat of the first and would
		// otherwise judge the winding of this ring without its final vertex.
		ogrRing->closeRings();

		// initialize a (new) polygon if this ring is an outer ring
		if (!ogrPoly || (currOuterIsClockwise == (ogrRing->isClockwise() != 0)) )
		{
			if (ogrPoly)
			{
				if (!ogrMultiPoly)
					ogrMultiPoly.reset( debug_cast<OGRMultiPolygon*>(OGRGeometryFactory::createGeometry(wkbMultiPolygon)) );
				ogrMultiPoly->addGeometryDirectly(ogrPoly.release());
			}
			else 
				currOuterIsClockwise = (ogrRing->isClockwise() != 0);
			ogrPoly.reset( debug_cast<OGRPolygon*>(OGRGeometryFactory::createGeometry(wkbPolygon)) );
		}

		ogrPoly->addRingDirectly(ogrRing.release());
	}
	// The ...Directly calls take ownership of what they are given. This used to pass released
	// pointers to addRing, addGeometry and SetGeometry, which copy their argument: every ring and
	// polygon of an exported layer leaked, about the size of the whole geometry column.
	if (ogrMultiPoly)
	{
		ogrMultiPoly->addGeometryDirectly(ogrPoly.release());
		feature->SetGeometryDirectly(ogrMultiPoly.release());
	}
	else
		feature->SetGeometryDirectly(ogrPoly.release());
}

bool GdalVectSM::WriteGeometryElement(const AbstrDataItem* adi, OGRFeature* feature, tile_id t, SizeT tileFeatureIndex)
{
	const AbstrDataObject* ado = adi->GetRefObj().get();
	auto				   avu = adi->GetAbstrValuesUnit();

	GDAL_ErrorFrame frame;

	visit<typelists::seq_points>(avu,
		[this, ado, adi, feature, tileFeatureIndex, t, &frame] <typename value_type> (const Unit<value_type>*) 
		{
			auto vc = adi->GetValueComposition();
			switch (vc) {
				case ValueComposition::Single: {
					auto darray = const_array_cast<value_type>(adi)->GetDataRead(t); // GetDataRead(t) can also accept tile t
					auto b = darray.begin(), e = darray.end();
					MG_CHECK(tileFeatureIndex < SizeT(e - b));

					SetPointGeometryForFeature(feature, *(b+tileFeatureIndex), vc);

					break;
				}
				case ValueComposition::Sequence:
				{
					using sequence_type = typename sequence_traits<value_type>::container_type;

					auto darray = debug_valcast<const DataArray<sequence_type>*>(ado)->GetDataRead(t);
					auto b = darray.begin(), e = darray.end();
					MG_CHECK(tileFeatureIndex < SizeT(e - b));

					SetArcGeometryForFeature(feature, b[tileFeatureIndex], vc);

					break;
				}
				case ValueComposition::MultiPoint:
				{
					using sequence_type = typename sequence_traits<value_type>::container_type;

					auto darray = debug_valcast<const DataArray<sequence_type>*>(ado)->GetDataRead(t);
					auto b = darray.begin(), e = darray.end();
					MG_CHECK(tileFeatureIndex < SizeT(e - b));

					SetMultiPointGeometryForFeature(feature, b[tileFeatureIndex], vc);

					break;
				}
				case ValueComposition::Polygon: {
					using PolygonType = typename sequence_traits<value_type  >::container_type;
//					typedef typename sequence_traits<PolygonType>::container_type PolygonArray;
					
					auto polyData = debug_valcast<const DataArray<PolygonType>*>(ado)->GetDataRead(t);

					SetPolygonGeometryForFeature(feature, polyData[tileFeatureIndex]);
				}
				break;
			}
		}
	);

	return true;
}

void SetField(OGRFeature* feature, int i, Int32 b)
{
	if (IsDefined(b))
		feature->SetField(i, b);
}

void SetField(OGRFeature* feature, int i, Int64 b)
{
	if (IsDefined(b))
		feature->SetField(i, static_cast<GIntBig>(b));
}

void SetField(OGRFeature* feature, int i, Float64 b)
{
	if (IsDefined(b))
		feature->SetField(i, b);
}

void SetField(OGRFeature* feature, int i, Float32 b)
{
	if (IsDefined(b))
		feature->SetField(i, static_cast<double>(b));
}

void SetField(OGRFeature* feature, int i, SA_ConstReference<char> b)
{
	if (IsDefined(b))
		feature->SetField(i, b.size(), b.begin());
}

template<bit_size_t N, typename Block>
void SetField(OGRFeature* feature, int i, bit_reference<N, Block> b)
{
	// bit_values are always defined
	feature->SetField(i, b.value());
}

void SetField(OGRFeature* feature, int i, UInt8 b)
{
	if (IsDefined(b))
		feature->SetField(i, ThrowingConvert<Int32>(b));
}

void SetField(OGRFeature* feature, int i, UInt16 b)
{
	if (IsDefined(b))
		feature->SetField(i, ThrowingConvert<Int32>(b));
}

void SetField(OGRFeature* feature, int i, UInt32 b)
{
	if (IsDefined(b))
		feature->SetField(i, static_cast<GIntBig>(b));
}

void SetField(OGRFeature* feature, int i, UInt64 b)
{
	if (IsDefined(b))
		feature->SetField(i, static_cast<GIntBig>(ThrowingConvert<Int64>(b)));
}



// STG-A16: the value of one field for the features of one tile. Made once per tile and field: it holds the
// tile's data, so writing a feature's value is a SetField, where the feature loop locked the item, opened
// an error frame, dispatched on the value type and looked the tile up again for every feature and field.
struct AbstrFieldTileWriter
{
	virtual ~AbstrFieldTileWriter() = default;
	virtual void Write(OGRFeature* feature, SizeT tileFeatureIndex) const = 0;
};

template <typename field_type>
struct FieldTileWriter : AbstrFieldTileWriter
{
	FieldTileWriter(typename DataArray<field_type>::locked_cseq_t&& tileData, int fieldIndex)
		: m_TileData(std::move(tileData)), m_FieldIndex(fieldIndex)
	{}
	void Write(OGRFeature* feature, SizeT tileFeatureIndex) const override
	{
		SetField(feature, m_FieldIndex, *(m_TileData.begin() + tileFeatureIndex));
	}
	typename DataArray<field_type>::locked_cseq_t m_TileData;
	int m_FieldIndex;
};

std::unique_ptr<AbstrFieldTileWriter> MakeFieldTileWriter(const AbstrDataItem* adi, int field_index, tile_id t, SizeT nrFeaturesInTile)
{
	using field_types = tl::type_list<Float32, Float64, Bool, UInt2, UInt4, Int8, UInt8, Int16, UInt16, Int32, UInt32, Int64, UInt64, SharedStr>;

	std::unique_ptr<AbstrFieldTileWriter> result;
	visit<field_types>(adi->GetAbstrValuesUnit(),
		[adi, field_index, t, nrFeaturesInTile, &result] <typename field_type> (const Unit<field_type>*)
		{
			auto darray = const_array_cast<field_type>(adi)->GetDataRead(t);
			MG_CHECK(nrFeaturesInTile <= SizeT(darray.end() - darray.begin()));
			result = std::make_unique<FieldTileWriter<field_type>>(std::move(darray), field_index);
		}
	);
	MG_CHECK(result);
	return result;
}

std::vector<DataReadLock> ReadableDataHandles(TokenID layer_id, DataItemsWriteStatusInfo& dataItemsStatusInfo)
{
	std::vector<DataReadLock> dataReadLocks;

	for (auto& writableField : dataItemsStatusInfo.m_LayerAndFieldIDMapping[layer_id])
	{
		if (not writableField.second.writeInThisRound())
			continue;

		std::weak_ptr<const AbstrDataItem> adi_w = writableField.second.m_DataHolder;
		auto adi_n = adi_w.lock();
		if (!adi_n)
			throwTaskCanceled();
		dataReadLocks.emplace_back(adi_n.get());
	}
	return dataReadLocks;
}

std::vector<TileCRef> ReadableTileHandles(const std::vector<DataReadLock>& drl, tile_id t)
{
	std::vector<TileCRef> tileReadLocks;
	tileReadLocks.reserve(drl.size());

	for (const auto& writableField : drl)
	{
		tileReadLocks.emplace_back(writableField->GetReadableTileLock(t));
	}
	return tileReadLocks;
}

SizeT ReadUnitRange(OGRLayer* layer, GDALDataset* m_hDS)
{
	if (!layer)
		return false;

	GDAL_ErrorFrame gdal_error_frame;

	SizeT count = layer->GetFeatureCount();

	const bool bRandomLayerReading = IsReadInterleaved(layer, m_hDS);

	if (count == SizeT(-1)) // the driver refused to count, even when forced
	{
		if (bRandomLayerReading)
			count = ReadUnitRangeInterleaved(layer, m_hDS);
		else
		{
			// count by iteration; SizeT(-1) used to become the domain count
			layer->ResetReading();
			count = 0;
			while (gdalVectImpl::FeaturePtr feat = layer->GetNextFeature())
				++count;
			layer->ResetReading();
		}
		gdal_error_frame.ThrowUpWhateverCameUp();
	}

	return count;
}

OGRFieldType DmsType2OGRFieldType(ValueClassID id)
{
	switch (id) {
	case ValueClassID::VT_Int32:
		return OFTInteger;
	case ValueClassID::VT_Bool:
		return OFTInteger;
	case ValueClassID::VT_UInt2:
		return OFTInteger;
	case ValueClassID::VT_UInt4:
		return OFTInteger;
	case ValueClassID::VT_UInt8:
		return OFTInteger;
	case ValueClassID::VT_Int8:
		return OFTInteger;
	case ValueClassID::VT_UInt16:
		return OFTInteger;
	case ValueClassID::VT_Int16:
		return OFTInteger;
	case ValueClassID::VT_UInt32:
		return OFTInteger64; // OGR has no unsigned type, and an Integer holds no value from 2^31 on (STG-A29)
	case ValueClassID::VT_Int64:
		return OFTInteger64;
	case ValueClassID::VT_UInt64:
		return OFTInteger64;
	case ValueClassID::VT_Float32:
		return OFTReal;
	case ValueClassID::VT_Float64:
		return OFTReal;
	case ValueClassID::VT_SharedStr:
		return OFTString;
	default:
		return OGRFieldType::OFTMaxType;
	}
}

OGRFieldSubType DmsType2OGRSubFieldType(ValueClassID id)
{
	switch (id) {
	case ValueClassID::VT_Bool:
		return OFSTBoolean;
	case ValueClassID::VT_UInt16:
		return OFSTInt16;
	case ValueClassID::VT_Int16:
		return OFSTInt16;
	case ValueClassID::VT_Float32:
		return OFSTFloat32;
	default:
		return OFSTNone;
	}
}

OGRwkbGeometryType DmsType2OGRGeometryType(ValueComposition vc)
{
	switch (vc) {
	case ValueComposition::Single:
		return wkbPoint;
	case ValueComposition::Sequence:
		return wkbLineString;
	case ValueComposition::Polygon:
		return wkbMultiPolygon;
	case ValueComposition::MultiPoint:
		return wkbMultiPoint;
	}
	return wkbUnknown;
}

bool CheckVCAndVCIForGeometry(ValueComposition vc, ValueClassID vci)
{
	if (vc <= ValueComposition::MultiPoint && (vci >= ValueClassID::VT_SPoint && vci < ValueClassID::VT_FirstAfterPolygon))
		return true;
	return false;
}

// Create the fields that the current write round needs and that the layer doesn't have yet. Attributes
// without interest get no field: creating one would only fill the layer with a <null> column (issue #711).
// Attributes demanded later are added by a later call, hence the skipping of fields already present.
void SetFeatureDefnForOGRLayerFromLayerHolder(const TreeItem* subItem, OGRLayer* layerHandle, TokenID layerID, DataItemsWriteStatusInfo& disi)
{
	GDAL_ErrorFrame error_frame;
	int geometryFieldCount = 0;
	auto& fieldIDMapping = disi.m_LayerAndFieldIDMapping[layerID];
	for (auto fieldCandidate = subItem; fieldCandidate; fieldCandidate = subItem->WalkConstSubTree(fieldCandidate))
	{
		if (not (IsDataItem(fieldCandidate) and fieldCandidate->IsStorable()))
			continue;
			
		auto subDI = AsDataItem(fieldCandidate);
		auto vci = subDI->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		auto vc = subDI->GetValueComposition();
		
		if (subItem->GetNameID() == token::geometry || CheckVCAndVCIForGeometry(vc, vci))
		{
			if (geometryFieldCount++)
				throwErrorF("gdalwrite.vect", "error, multiple geometry fields are unsupported in GeoDMS.");
		}
		else
		{
			TokenID         fieldNameID = fieldCandidate->GetNameID();
			int             bApproxOK   = TRUE;

			auto fieldInfoPtr = fieldIDMapping.find(fieldNameID);
			if (fieldInfoPtr == fieldIDMapping.end() || not fieldInfoPtr->second.writeInThisRound())
				continue; // no data for this attribute now, thus no field for it either

			// a previous write round can already have created the field for this attribute.
			// Materialized rather than a TokenStr: everything below this point can tokenize (#1227).
			auto currFieldName = (fieldInfoPtr->second.launderedNameID.empty() ? fieldNameID : fieldInfoPtr->second.launderedNameID).AsSharedStr();
			bool layerHasFieldAlready = (layerHandle->GetLayerDefn()->GetFieldIndex(currFieldName.c_str()) >= 0);
			if (layerHasFieldAlready)
				continue;

			// drivers such as CSV can only define their fields before the first feature is written
			if (not layerHandle->TestCapability(OLCCreateField))
				throwErrorF("gdalwrite.vect", "cannot add field {} to the already written layer {}; this driver requires all attributes to be written at once, thus they must be of interest at the same time."
					, fieldNameID.AsStdString(), layerID.AsStdString());

			OGRFieldType    type    = DmsType2OGRFieldType(vci);
			OGRFieldSubType subtype = DmsType2OGRSubFieldType(vci);
			{
				// Materialized: CreateField and the error frame below can tokenize, and a live
				// TokenStr here would make GetTokenID_mt wait for this thread's own usage (#1227).
				auto fieldName = fieldNameID.AsSharedStr();
				OGRFieldDefn    fieldDefn(fieldName.c_str(), type);     error_frame.ThrowUpWhateverCameUp();
				fieldDefn.SetSubType(subtype);                 error_frame.ThrowUpWhateverCameUp();
				OGRErr createFieldErr = layerHandle->CreateField(&fieldDefn, bApproxOK); error_frame.ThrowUpWhateverCameUp();
				if (createFieldErr != OGRERR_NONE) // a failure the driver did not report through CPLError
					throwErrorF("gdalwrite.vect", "cannot add field {} to layer {}: OGR error {}", fieldName, layerID.AsStdString(), int(createFieldErr));
			}
			// check for laundered fieldname
			gdalVectImpl::FeaturePtr feat = OGRFeature::CreateFeature(layerHandle->GetLayerDefn());
			MG_CHECK(!!feat && feat->GetFieldCount() > 0); // CreateField succeeded, so the field just added is the last one

			auto currentFieldNameID = GetTokenID_mt(feat->GetFieldDefnRef(feat->GetFieldCount() - 1)->GetNameRef());
			if (fieldNameID != currentFieldNameID) // fieldname is laundered
				disi.SetLaunderedName(layerID, fieldNameID, currentFieldNameID);
		}
	}
}

bool equalCZString(CharPtr a, CharPtr b)
{
	return strcmp(a, b) == 0;
}

bool DataSourceHasNamelessLayer(SharedStr datasourceName)
{
	auto extension = CPLGetExtension(datasourceName.c_str());
	if (equalCZString(extension, "shp") || equalCZString(extension, "dbf") || equalCZString(extension, "csv"))
		return true;
	return false;
}

void InitializeLayerGeometryAndFields(const TreeItem* unit_item, TokenID layerID, const AbstrUnit* layer_domain, DataItemsWriteStatusInfo& disi)
{
	SharedStr field_name = {};
	for (auto sub_item = unit_item->WalkConstSubTree(nullptr); sub_item; sub_item = unit_item->WalkConstSubTree(sub_item))
	{
		if (not (IsDataItem(sub_item) and sub_item->IsStorable()))
			continue;

		auto adi = AsDataItem(sub_item);
		auto fieldID = sub_item->GetNameID();

		TreeItemContextHandle tich(adi, "InitializeLayer");

		if (layer_domain)
			adi->GetAbstrDomainUnit()->UnifyDomain(layer_domain, "Domain of attribute", "layerDomain", UnifyMode::UM_Throw); // Check that domain of subItem is DomainUnifyable with layerItem

		auto vci = adi->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		auto vc = adi->GetValueComposition();

		disi.setFieldIsWritten(layerID, fieldID, false);
		if (CheckVCAndVCIForGeometry(vc, vci)) // geometry
			disi.setIsGeometry(layerID, fieldID, true);
	}

	bool found_geometry_dataitem_in_subtree = disi.hasGeometry(layerID); // geometry is found, do nothing
	if (found_geometry_dataitem_in_subtree)
		return;

	// Add orphan geometry if available
	auto geometry_item = GetGeometryItemFromLayerHolder(unit_item);
	bool driver_has_geometry_write_capability = true;
	if (!found_geometry_dataitem_in_subtree && geometry_item)
	{
		geometry_item->UpdateMetaInfo();
		//disi.SetInterestForDataHolder(GetTokenID_mt(layer_name.c_str()), GetTokenID_mt(geometry_item->GetName().c_str()), AsDataItem(geometry_item)); // write once all dataitems are ready
		assert(IsDataItem(geometry_item));
		disi.m_orphan_geometry_items[layerID] = AsDataItem(geometry_item);
		geometry_item->PrepareData();
	}	
}

/*void InitializeLayerFields(const TreeItem* unit_item, TokenID layerID, const AbstrUnit* layer_domain, DataItemsWriteStatusInfo& disi)
{
	for (auto sub_item = unit_item->WalkConstSubTree(nullptr); sub_item; sub_item = unit_item->WalkConstSubTree(sub_item))
	{
		if (not (IsDataItem(sub_item) and sub_item->IsStorable()))
			continue;

		auto adi = AsDataItem(sub_item);
		auto fieldID = sub_item->GetNameID();

		if (layer_domain)
			adi->GetAbstrDomainUnit()->UnifyDomain(layer_domain, "Domain of attribute", "layerDomain", UnifyMode::UM_Throw); // Check that domain of subItem is DomainUnifyable with layerItem

		auto vci = adi->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		auto vc = adi->GetValueComposition();

		if (!CheckVCAndVCIForGeometry(vc, vci)) // field
			disi.setFieldIsWritten(layerID, fieldID, false);
	}
}*/

auto InitializeLayer(const TreeItem* storage_holder, const TreeItem* unit_item, GDALDatasetHandle& result, TokenID layerID, CPLStringList& layerOptionArray, DataItemsWriteStatusInfo& disi) -> OGRLayer*
{
	GDAL_ErrorFrame error_frame;
	OGRwkbGeometryType eGType = GetGeometryTypeFromLayerHolder(unit_item);
	auto ogrSR = GetOGRSpatialReferenceFromDataItems(storage_holder);

	// check if driver supports geometry fields
	auto driver_metadata = GDALGetMetadata(result.dsh_->GetDriver(), nullptr);
	//if (!CSLFetchBoolean(driver_metadata, ODsCCreateGeomFieldAfterCreateLayer, false)) // TODO: use ODsCCreateGeomFieldAfterCreateLayer
	//	eGType = wkbNone; // this driver does not support writing geometry fields

	error_frame.ThrowUpWhateverCameUp();
	OGRLayer* layer_handle = result.dsh_->CreateLayer(SharedStr(layerID).c_str(), ogrSR ? &ogrSR.value() : nullptr, eGType, layerOptionArray); // layer owned by GDALDataset
	error_frame.ThrowUpWhateverCameUp();
	if (layer_handle) 
		SetFeatureDefnForOGRLayerFromLayerHolder(unit_item, layer_handle, layerID, disi);

	return layer_handle;
}

void PrepareDataItemsForWriting(const StorageMetaInfo& smi, DataItemsWriteStatusInfo& disi)
{
	assert(IsMetaThread());

	const TreeItem* storage_holder = smi.StorageHolder();

	GDAL_ErrorFrame error_frame;
	GDAL_ConfigurationOptionsFrame config_frame(GetOptionArray(dynamic_cast<const GdalMetaInfo&>(smi).m_ConfigurationOptions));

	for (auto sub_item = storage_holder->WalkConstSubTree(nullptr); sub_item; sub_item = storage_holder->WalkConstSubTree(sub_item))
	{
		if (not sub_item->IsStorable())
			continue;
		if (not IsDataItem(sub_item))
			continue;

		auto adi = AsDataItem(sub_item);

		auto layer_container = GetLayerHolderFromDataItem(storage_holder, sub_item);//sub_item->GetTreeParent();
		auto layer_domain = adi->GetAbstrDomainUnit();
		auto layerID = layer_container->GetNameID();// GetTokenID_mt(layer_name.begin(), layer_name.send());
//			unit_item->GetName().c_str();

		if (disi.m_LayerAndFieldIDMapping.contains(layerID)) // layer already initialized
			continue;

		InitializeLayerGeometryAndFields(layer_container, layerID, layer_domain, disi);
		//InitializeLayerGeometry(layer_container, layerID, layer_domain, disi);
		//InitializeLayerFields(layer_container, layerID, layer_domain, disi);
	}
}

void GdalVectSM::WriteLayer(TokenID layer_id, const GdalMetaInfo& gmi)
{
	GDAL_ConfigurationOptionsFrame config_frame(GetOptionArray(gmi.m_ConfigurationOptions));
	auto layer_option_array = GetOptionArray(gmi.m_LayerCreationOptions);
	GDAL_ErrorFrame gdal_error_frame;
	SharedStr data_source_name = gmi.StorageManager()->GetNameStr();
	const TreeItem* storage_holder = gmi.StorageHolder();

	auto adi = m_DataItemsStatusInfo.GetExampleAdiFromLayerID(layer_id);
	MG_CHECK(adi);  // should be guaranteed by an earlier call to DoWriteDataItem
	auto adu = adi->GetAbstrDomainUnit();

	auto unit_item = GetLayerHolderFromDataItem(storage_holder, adi.get());
	assert(unit_item);

	auto dataReadLocks = ReadableDataHandles(layer_id, m_DataItemsStatusInfo);
	auto layer_handle = this->m_hDS->GetLayerByName(layer_id.AsStdString().c_str()); gdal_error_frame.ThrowUpWhateverCameUp();
	if (not layer_handle && DataSourceHasNamelessLayer(data_source_name)) // Some drivers such as ESRI Shapefile use files as layers in contrast to GeoPackage that store the layer names internally.
		layer_handle = this->m_hDS->GetLayer(0);

	if (not layer_handle)
		layer_handle = InitializeLayer(storage_holder, unit_item, this->m_hDS, layer_id, layer_option_array, m_DataItemsStatusInfo);

	if (not layer_handle)
		throwErrorF("gdal.vect", "cannot find layer: {} in GDALDataset for writing.", layer_id.AsStdString());

	// create the fields of this write round that the layer doesn't have yet: geojson leaves them
	// uninitialized at layer creation and a later round can add an attribute to an existing layer.
	SetFeatureDefnForOGRLayerFromLayerHolder(unit_item, layer_handle, layer_id, m_DataItemsStatusInfo);

	auto numExistingFeatures = ::ReadUnitRange(layer_handle, this->m_hDS);
	layer_handle->ResetReading(); // the loop below walks the layer from its first feature onwards

	// A committing column pulls in the other columns of its layer (see HoldSiblingInterest), so the
	// geometry normally comes along; say so when it does not, as the written features then have no shape.
	if (not numExistingFeatures and m_DataItemsStatusInfo.hasGeometry(layer_id) and not m_DataItemsStatusInfo.LayerGeometryIsWritten(layer_id))
		reportF(MsgCategory::storage_write, SeverityTypeID::ST_Warning, "gdalwrite.vect, layer {} is written without its geometry, so its features have no shape."
			, layer_id.AsStdString());

	// one transaction for the layer: OpenFileGDB emulates one by backing up the layer's files, which
	// a transaction per tile did for every tile
	GDAL_TransactionFrame transaction_frame(this->m_hDS, gdal_error_frame);
	SizeT featureIndex = 0, tileFeatureIndex = 0;
	for (tile_id t = 0, te = adu->GetNrTiles(); t != te; ++t)
	{
		if (t + 1 == te)
			reportF(MsgCategory::storage_write, SeverityTypeID::ST_MajorTrace, "gdalwrite.vect, written {} tiles of layer {}",
				adu->GetNrTiles(), layer_id.AsStdString());

		auto tileReadLocks = ReadableTileHandles(dataReadLocks, t);

		SizeT numExistingFeaturesInTile = adu->GetTileSize(t);
		tileFeatureIndex = 0;

		auto& fieldIDMapping = m_DataItemsStatusInfo.m_LayerAndFieldIDMapping[layer_id]; // log(#layers) loopup outside row-loop
		// Preparation of writableFields to reduce inner-loop work
		{
			gdalVectImpl::FeaturePtr protoFeature = OGRFeature::CreateFeature(layer_handle->GetLayerDefn()); gdal_error_frame.ThrowUpWhateverCameUp();
			for (auto& writableField : fieldIDMapping)
			{
				if (not writableField.second.writeInThisRound())
					continue;

				if (not writableField.second.isGeometry)
				{
					if (not writableField.second.launderedNameID.empty())
					{
						writableField.second.nameID = writableField.second.launderedNameID;
					}

					auto fieldname_n = writableField.second.nameID;
					writableField.second.field_index = protoFeature->GetFieldIndex(SharedStr(fieldname_n).c_str()); // materialized (#1233 P2)
					if (writableField.second.field_index < 0) // OGR would reject the -1 with an "Invalid index" that names nothing
						throwErrorF("gdalwrite.vect", "field {} not found in the layer definition", SharedStr(fieldname_n));
				}
			}
			// destroy protoFeature
		}

		// STG-A16: per tile, the items of this round are locked once and each field gets its writer
		std::vector<std::shared_ptr<const AbstrDataItem>> geometryItems;
		std::vector<std::unique_ptr<AbstrFieldTileWriter>> fieldWriters;
		for (auto& writableField : fieldIDMapping)
		{
			if (not writableField.second.writeInThisRound())
				continue;

			std::weak_ptr<const AbstrDataItem> adi_w = writableField.second.m_DataHolder;
			auto adi_n = adi_w.lock();
			if (!adi_n)
				throwTaskCanceled();
			if (writableField.second.isGeometry)
				geometryItems.emplace_back(std::move(adi_n));
			else
				fieldWriters.emplace_back(MakeFieldTileWriter(adi_n.get(), writableField.second.field_index, t, numExistingFeaturesInTile));
		}

		for (; tileFeatureIndex < numExistingFeaturesInTile; ++tileFeatureIndex, ++featureIndex)
		{
			bool updateExistingFeature = featureIndex < numExistingFeatures;
			OGRFeature* nextFeature = updateExistingFeature ? layer_handle->GetNextFeature() : nullptr; gdal_error_frame.ThrowUpWhateverCameUp();
			if (!nextFeature) // no (further) feature to update: append one
			{
				updateExistingFeature = false;
				nextFeature = OGRFeature::CreateFeature(layer_handle->GetLayerDefn()); gdal_error_frame.ThrowUpWhateverCameUp();
			}
			gdalVectImpl::FeaturePtr curFeature = nextFeature;

			// write explicitly configured fields
			for (const auto& geometryItem : geometryItems)
				WriteGeometryElement(geometryItem.get(), curFeature, t, tileFeatureIndex);
			for (const auto& fieldWriter : fieldWriters)
				fieldWriter->Write(curFeature, tileFeatureIndex);

			// write implicit orphan geometry, if available
			if (!m_DataItemsStatusInfo.hasGeometry(layer_id))
			{
				auto orphan_geometry_adi = m_DataItemsStatusInfo.m_orphan_geometry_items[layer_id];
				if (orphan_geometry_adi)
					WriteGeometryElement(orphan_geometry_adi, curFeature, t, tileFeatureIndex);
			}

			OGRErr writeErr = updateExistingFeature ? layer_handle->SetFeature(curFeature) : layer_handle->CreateFeature(curFeature);
			gdal_error_frame.ThrowUpWhateverCameUp();
			if (writeErr != OGRERR_NONE) // a failure the driver did not report through CPLError: the row would be silently missing
				throwErrorF("gdalwrite.vect", "{} of feature {} failed with OGR error {}", updateExistingFeature ? "SetFeature" : "CreateFeature", featureIndex, int(writeErr));
		}
	}
	transaction_frame.Commit(gdal_error_frame);
	m_DataItemsStatusInfo.ReleaseAllLayerInterestPtrs(layer_id);


	//Spatial index explicitly for shapefile 
	if (CPLFetchBool(layer_option_array, "SPATIAL_INDEX", false) && std::string(this->m_hDS->GetDriverName()).compare("ESRI Shapefile") == 0) // spatial index file
	{
		if (DataSourceHasNamelessLayer(data_source_name))
			this->m_hDS->ExecuteSQL(std::format("CREATE SPATIAL INDEX ON {}", CPLGetBasename(data_source_name.c_str())).c_str(), NULL, NULL);
		else
			this->m_hDS->ExecuteSQL(std::format("CREATE SPATIAL INDEX ON {}", CPLGetBasename(layer_id.AsSharedStr().c_str())).c_str(), NULL, NULL);
	}

	m_DataItemsStatusInfo.m_continueWrite = true;
}

namespace {

	bool IsDoneOrPassor(const Actor* a)
	{
		return a->IsPassor() || a->m_State.GetProgress() >= ProgressState::Committed;
	}

	// #1426: the calculation machinery that produces a missing column (PreparedDataReadLock) does not
	// update ExplicitSuppliers; only the actor path does (Actor::UpdateSuppliers, SupplierVisitFlag::Update).
	// An item that waits through them for an export or a command, such as the read-back of a file
	// that another gdalwrite.vect container writes, would then be read before that file exists, and the
	// column that uses it would be left out of the layer. So before a column is produced, the
	// ExplicitSuppliers in its supplier closure are updated through the actor path, except those whose
	// update would re-enter an item that is in the middle of an update on this call stack (#1229).
	struct ExplicitSupplierUpdater
	{
		// Would the actor update of x reach an item in a transient state, which is the column being
		// written or an item whose update led here? Then Actor::Update would re-enter that item.
		bool ReachesBusyItem(const Actor* x)
		{
			if (x->m_State.IsInTrans())
				return true;
			if (IsDoneOrPassor(x))
				return false;
			auto pos = m_ReachesBusy.find(x);
			if (pos != m_ReachesBusy.end())
			{
				if (pos->second != Reach::Visiting)
					return pos->second == Reach::Busy;
				++m_VisitingHits; // a cycle back to an item still being visited: its answer is not known yet
				return false;
			}
			m_ReachesBusy.emplace(x, Reach::Visiting);
			auto visitingHitsBefore = m_VisitingHits;
			bool reachesBusy = VisitSupplBoolImpl(x, SupplierVisitFlag::Update,
				[this](const Actor* supplier) { return !ReachesBusyItem(supplier); }
			) == AVS_SuspendedOrFailed;
			if (reachesBusy)
				m_ReachesBusy[x] = Reach::Busy; // reaching a busy item through one path settles it
			else if (m_VisitingHits == visitingHitsBefore)
				m_ReachesBusy[x] = Reach::Clear;
			else
				m_ReachesBusy.erase(x); // the answer depended on an item still being visited: ask again when needed
			return reachesBusy;
		}

		// Update the ExplicitSuppliers in the supplier closure of x. The walk stops at items that are
		// updated already, whose ExplicitSuppliers were taken care of then, and at items in the middle of an update.
		void UpdateExplicitSuppliersOf(const Actor* x)
		{
			if (x->m_State.IsInTrans() || IsDoneOrPassor(x))
				return;
			if (!m_Walked.insert(x).second)
				return;
			VisitSupplProcImpl(x, SupplierVisitFlag::ExplicitSuppliers, // the configured suppliers and, of a container, its sub-items
				[this](const Actor* supplier)
				{
					if (IsDoneOrPassor(supplier) || ReachesBusyItem(supplier))
						return; // a cycle through an item on this call stack: the column is produced without it, as before
					try {
						supplier->CertainUpdate("gdalwrite.vect, the ExplicitSuppliers of a column that is written with its layer");
					}
					catch (const DmsException&) {
						// the failure stays recorded on the supplier, and producing the column reports what it causes
					}
				}
			);
			VisitSupplProcImpl(x, SupplierVisitFlag::Update & ~SupplierVisitFlag::ExplicitSuppliers,
				[this](const Actor* supplier) { UpdateExplicitSuppliersOf(supplier); }
			);
		}

		enum class Reach { Visiting, Clear, Busy };
		std::map<const Actor*, Reach> m_ReachesBusy;
		UInt32 m_VisitingHits = 0;
		std::set<const Actor*> m_Walked;
	};

} // anonymous namespace

// Produce the columns of a layer that nobody but this write wants and that are not at hand yet, so that
// the layer can be written complete.
//
// A column whose data is not ready and that someone else also wants (for instance GeoDmsRun, which holds
// every item of a container it was asked for and updates them one after the other) is left to its own
// commit, and the layer goes into the file when the last of those columns arrives; data that is ready
// costs nothing to take along. Producing such a column here, inside the commit of the first column,
// would prepare its whole supplier closure in one go with a lock that does not suspend
// (PreparedDataReadLock), where its own update goes step by step and needs far less memory (#1427).
// The interest that HoldSiblingInterest took in all columns is dropped first, so that what remains is
// that of others.
//
// The data is produced through the calculation machinery (PreparedDataReadLock), NOT with
// Actor::Update. This runs inside the commit of the column being written -- and, when that column is
// a supplier of the item being demanded, inside the commit of that item too -- and a sibling's own
// commit path then re-enters an item that is still midway its commit higher on this call stack:
// "Cannot start ValidationAndCommit while doing ValidationAndCommit" (issue #1229). The DATA of
// everything a calculation can reach is at hand or computable, so producing it stays clear of the
// actor transient states; the produced data is registered here and goes into the file when the
// layer is written, so the sibling's own commit has nothing left to store (see the fieldIsWritten
// guard in WriteDataItem). What a calculation cannot do is honour ExplicitSuppliers; those are
// updated through the actor path first (ExplicitSupplierUpdater, #1426).
void GdalVectSM::PrepareLayerFieldsForWriting(const TreeItem* storageHolder, const TreeItem* layerHolder, TokenID layer_id, const AbstrDataItem* self) const
{
	assert(IsMetaThread());

	ExplicitSupplierUpdater explicitSuppliers; // one walk for all columns: their supplier closures overlap
	auto& fieldIDMapping = m_DataItemsStatusInfo.m_LayerAndFieldIDMapping[layer_id];
	auto isWrittenOrAtHand = [&fieldIDMapping](TokenID fieldID)
	{
		auto fieldInfoPtr = fieldIDMapping.find(fieldID);
		return fieldInfoPtr != fieldIDMapping.end() and (fieldInfoPtr->second.isWritten or fieldInfoPtr->second.m_DataHolder.has_ptr());
	};
	std::vector<const AbstrDataItem*> columnsToProduce; // owned by the tree, which does not change during a write
	auto writableHolder = GetWritableHolder(storageHolder); // #1446: this walk runs once per column of a layer
	for (auto column = layerHolder->WalkConstSubTree(nullptr); column; column = layerHolder->WalkConstSubTree(column))
	{
		if (column == self)
			continue;
		if (not (IsDataItem(column) and column->IsStorableIn(writableHolder)))
			continue;
		if (not column->GetInterestCount())
			continue; // nobody asked for this column, thus no field for it either
		if (isWrittenOrAtHand(column->GetNameID()))
			continue; // already written, or its data is at hand

		columnsToProduce.push_back(AsDataItem(column));
	}
	m_DataItemsStatusInfo.ReleaseSiblingInterest(layer_id);

	for (auto columnDataItem : columnsToProduce)
	{
		auto fieldID = columnDataItem->GetNameID();
		if (isWrittenOrAtHand(fieldID))
			continue; // produced along with an earlier column
		if (columnDataItem->GetInterestCount() && !IsDataReady(columnDataItem->GetCurrUltimateItem().get()))
			continue; // someone else wants it, and its own commit brings it to the layer

		WeakDataItemInterestPtr producing; // interest in this column alone, while it is produced
		try {
			producing = columnDataItem;
		}
		catch (const DmsException&) {
			m_DataItemsStatusInfo.setInterest(layer_id, fieldID, false); // it cannot be produced: it takes no part
			continue;
		}
		try {
			explicitSuppliers.UpdateExplicitSuppliersOf(columnDataItem);
		}
		catch (const DmsException&) {
			// the walk failed, for instance on a cycle through the export meta info of an item (ExportInfo):
			// the column is produced as before, and producing it reports what it cannot do
		}
		if (isWrittenOrAtHand(fieldID))
			continue; // an ExplicitSupplier brought it about
		try {
			PreparedDataReadLock produce(columnDataItem, "gdalwrite.vect, writing the columns of a layer together");
			m_DataItemsStatusInfo.SetInterestForDataHolder(layer_id, fieldID, columnDataItem); // keeps the produced data alive until the layer is written
		}
		catch (const DmsException&) {
			// A column that cannot be produced takes no part in the write and gets no field (see
			// RefreshInterest); its failure stays recorded on the column itself.
			m_DataItemsStatusInfo.setInterest(layer_id, fieldID, false);
		}
	}
}

// #1427: the other columns of the layer of item, the ones HoldSiblingInterest takes part in the write. A
// column that has failed takes no part in the write (see RefreshInterest), so it is not visited: an item
// that waits for the layer does not fail on it, as the write itself does not.
// #1428: a column of the same layer that names item waits for none of them. It is written in the same
// write, so the file cannot be ready before it, and waiting for the other columns would make it wait
// for itself, or for a column calculated from it. Its ExplicitSuppliers then only order the calculation.
ActorVisitState GdalWritableVectSM::VisitWrittenTogether(const TreeItem* storageHolder, const TreeItem* waiter, const TreeItem* item, const ActorVisitor& visitor) const
{
	if (not IsDataItem(item))
		return AVS_Ready;
	auto writableHolder = GetWritableHolder(storageHolder); // #1446: a fence around a layer comes here for each of its columns
	if (not item->IsStorableIn(writableHolder))
		return AVS_Ready;
	auto layerHolder = GetLayerHolderFromDataItem(storageHolder, item);
	if (not layerHolder)
		return AVS_Ready;
	auto layerID = layerHolder->GetNameID();
	if (waiter and IsDataItem(waiter) and waiter->IsStorableIn(writableHolder) and storageHolder->DoesContain(waiter))
	{
		auto waiterLayerHolder = GetLayerHolderFromDataItem(storageHolder, waiter);
		if (waiterLayerHolder == layerHolder)
			return AVS_Ready;
	}
	for (auto column = storageHolder->WalkConstSubTree(nullptr); column; column = storageHolder->WalkConstSubTree(column))
	{
		if (column == item or not (IsDataItem(column) and column->IsStorableIn(writableHolder)) or column->WasFailed())
			continue;
		auto columnLayerHolder = GetLayerHolderFromDataItem(storageHolder, column);
		if (not columnLayerHolder or columnLayerHolder->GetNameID() != layerID)
			continue;
		if (visitor.Visit(column) == AVS_SuspendedOrFailed)
			return AVS_SuspendedOrFailed;
	}
	return AVS_Ready;
}

FileResult GdalVectSM::WriteDataItem(StorageMetaInfoPtr&& smiHolder)
{
	DBG_START("gdalwrite.vect", "WriteDataItem", false);

	auto exclusiveAcccess = std::scoped_lock(m_xSectionDataItemsStatusInfo);

	auto        smi = smiHolder.get();
	const auto& gmi = dynamic_cast<const GdalMetaInfo&>(*smi);
	auto driver_array = GetOptionArray(gmi.m_DriverItem);
	SharedStr data_source_name = smi->StorageManager()->GetNameStr();

	const TreeItem* storage_holder = smi->StorageHolder();
	auto adi = smi->CurrRD();

	if (not adi->IsStorable())
		return {};

	const AbstrDataObject* ado = adi->GetRefObj().get();
	auto				   adu = adi->GetAbstrDomainUnit();
	auto				   avu = adi->GetAbstrValuesUnit();
	const ValueClass* vc = ado->GetValuesType();
	ValueClassID           vcID = vc->GetValueClassID();

	auto unit_item = GetLayerHolderFromDataItem(storage_holder, adi.get());
	auto layer_id = unit_item->GetNameID();
	auto fieldID = adi->GetNameID();


	if (not m_DataItemsStatusInfo.m_initialized) { // first time writing
		PrepareDataItemsForWriting(*smi, m_DataItemsStatusInfo);
		m_DataItemsStatusInfo.m_initialized = true;
	}

	if (m_DataItemsStatusInfo.fieldIsWritten(layer_id, fieldID))
		return {}; // this column already went into the file when a sibling's commit wrote its layer (#1229)

	m_DataItemsStatusInfo.HoldSiblingInterest(storage_holder, layer_id); // a layer is written complete (#711); see there
	m_DataItemsStatusInfo.RefreshInterest(storage_holder); // user may have set other iterests at this point.
	m_DataItemsStatusInfo.SetInterestForDataHolder(layer_id, fieldID, adi.get()); // write once all dataitems are ready

	if (not m_DataItemsStatusInfo.LayerIsReadyForWriting(layer_id))
	{
		// Produce the other columns of this layer that nobody else brings (see PrepareLayerFieldsForWriting);
		// the layer goes into the file in one pass and a column that is not produced would be a <null> column
		// (issue #711). Producing a column registers its data holder; a commit of an already-produced column
		// that arrives later leaves through the fieldIsWritten guard above. When other columns are left to
		// their own commits, the layer is written when the last of them arrives.
		PrepareLayerFieldsForWriting(storage_holder, unit_item, layer_id, adi.get());

		if (not m_DataItemsStatusInfo.LayerIsReadyForWriting(layer_id))
			return {};
	}

	if (not m_DataItemsStatusInfo.LayerHasFieldsToWrite(layer_id))
		return {}; // producing those columns already wrote this layer

	bool dataset_is_ready_for_writing = m_DataItemsStatusInfo.DatasetIsReadyForWriting();
	bool driver_supports_update = DriverSupportsUpdate(data_source_name.begin(), driver_array);
	if (not driver_supports_update)
	{
		if (not dataset_is_ready_for_writing)
			return {};

		// such a driver recreates the dataset on each write-open, so a second round would drop what the
		// first one wrote; the dataset was written in full when all data of interest was at hand.
		if (m_DataItemsStatusInfo.m_continueWrite)
			return {};
	}

	StorageWriteHandle storageHandle(this, std::move(smiHolder)); // open dataset

	if (driver_supports_update) // write layers incrementally
		WriteLayer(layer_id, gmi);
	else { // write whole dataset in one go
		for (auto& layer : m_DataItemsStatusInfo.m_LayerAndFieldIDMapping)
			if (m_DataItemsStatusInfo.LayerHasFieldsToWrite(layer.first))
				WriteLayer(layer.first, gmi);
	}

	return {};
}

bool GdalVectSM::ReadUnitRange(const StorageMetaInfo& smi) const
{
	dms_assert(IsOpen());
	auto au = smi.CurrWU();
	auto count = ::ReadUnitRange(m_Layer, m_hDS);
	au->SetCount(count);
	return true;
}

bool GdalVectSM::DoCheckExistence(const TreeItem* storageHolder, const TreeItem* storageItem) const
{
	return true;
/*	TODO: factor out DoOpenStorage and DoCloseStorage stuff to a RAII handle and use it to check for existence and report to stream reason for non existence 
	if (GetName() && !stricmpn(GetName(), "PG:", 3))
		return true;
	return base_type::DoCheckExistence(storageHolder);
*/
}


bool IsVatDomain(const AbstrUnit* au)
{
	return au->CanBeDomain() && au->GetNrDimensions() == 1;
}

#include "DataItemClass.h"
#include "Unit.h"
#include "mci/ValueWrap.h"

void GdalVectSM::CompareConfiguredGeometryWithGdal(AbstrDataItem* geometry, OGRLayer* layer) const {
	auto layer_geometry_type = layer->GetGeomType();
	ValueComposition gdal_vc = gdalVectImpl::OGR2ValueComposition(layer_geometry_type);
	
	if (gdal_vc == ValueComposition::Unknown) {
		return;
	}

	auto gvu = geometry->GetAbstrValuesUnit();
	if (not gvu)
		return;

	if (gvu->GetValueType()->GetValueClassID() == ValueClassID::VT_String)
		return;

	ValueComposition configured_vc = geometry->GetValueComposition();
	if (configured_vc == gdal_vc)
		return;

	auto fail_reason = mySSPrintF("Value composition is \"{}\", which is incompatible with GDAL's geometry type \"{}\""
		, AsString(GetValueCompositionID(configured_vc))
		, OGRGeometryTypeToName(layer_geometry_type)
	);
	geometry->Fail(fail_reason, FailType::MetaInfo);
}

auto GdalVectSM::GetValueComponsitionFromFirstGdalFeature(OGRLayer* layer) const -> ValueComposition {
	// Interpret the geometry type from the first feature that has a geometry: an empty WKT or a GeoJSON
	// "geometry": null has none, and GetGeometryRef() then returns null, which was dereferenced here.
	// The features are owned by the caller of GetNextFeature, so each one is freed (they leaked). The
	// search stops after a bounded number of features, so a large layer without any geometry is not
	// read entirely while its meta info is determined; its geometry stays of unknown composition.
	constexpr int maxFeaturesToProbe = 1000;
	ValueComposition gdal_vc = ValueComposition::Unknown;
	for (int i = 0; i != maxFeaturesToProbe; ++i)
	{
		gdalVectImpl::FeaturePtr feature = layer->GetNextFeature();
		if (!feature)
			break;
		if (auto geometry_ref = feature->GetGeometryRef())
		{
			gdal_vc = gdalVectImpl::OGR2ValueComposition(geometry_ref->getGeometryType());
			break;
		}
	}
	layer->ResetReading();

	return gdal_vc;
}

auto GdalVectSM::CreateGeometryDataItemFromGdal(const TreeItem* storageHolder, const OGRSpatialReference* ogrSR_ptr, AbstrUnit* layerDomain, ValueComposition gdal_vc, OGRLayer* layer) const -> AbstrDataItem* {
	if (gdal_vc == ValueComposition::Unknown)
		gdal_vc = GetValueComponsitionFromFirstGdalFeature(layer);

	// create default value unit from gdal_vc
	SharedUnit vu;
	if (gdal_vc == ValueComposition::Unknown)
		vu = make_shared_tree(Unit<SharedStr>::GetStaticClass()->CreateDefault(), existing_obj{});
	else
		vu = FindProjectionRef(storageHolder, layerDomain);

	if (ogrSR_ptr) { // spatial reference available, add it to layerDomain anyway in order to store wkt, and possibly compare to SR of Found Projection (DialogData ref)
		SharedStr wkt = GetAsWkt(ogrSR_ptr);
		if (!wkt.empty())
		{
			auto vu_tmp = Unit<DPoint>::GetStaticClass()->CreateUnit(layerDomain, token::spatial_reference);
			vu_tmp->SetSpatialReference(GetTokenID_mt(wkt));
			vu_tmp->DisableStorage(true); // used to avoid reentrance on DoUpdateTree
			if (!vu)
				vu = vu_tmp; // shares ownership; unit also parented to layerDomain
		}
	}
	else if (!vu) // default value
		vu = make_shared_tree(Unit<DPoint>::GetStaticClass()->CreateDefault(), existing_obj{});

	// create missing geometry treeitem
	if (gdal_vc == ValueComposition::Unknown)
		gdal_vc = ValueComposition::String; // == ValueComposition::Single

	auto geometry = CreateDataItem(
		layerDomain, token::geometry,
		layerDomain, vu.get(), gdal_vc
	);

	return geometry.get(); // owned by layerDomain (parent)
}

void GdalVectSM::DoUpdateTableGeometry(const TreeItem* storageHolder, AbstrUnit* layerDomain, OGRLayer* layer) const 
{
	auto layer_geometry_type = layer->GetGeomType();
	if (layer_geometry_type == OGRwkbGeometryType::wkbNone)
		return;

	ValueComposition gdal_vc = gdalVectImpl::OGR2ValueComposition(layer_geometry_type);

	auto geometry = GetGeometry(storageHolder, layerDomain, IsReadOnly());

	const OGRSpatialReference* ogrSR_ptr = layer->GetSpatialRef();

	if (geometry) {
		CompareConfiguredGeometryWithGdal(geometry, layer);
	}
	else {
		geometry = CreateGeometryDataItemFromGdal(storageHolder, ogrSR_ptr, layerDomain, gdal_vc, layer);
	}
	// check spatial reference
	auto gvu = GetBaseProjectionUnitFromValuesUnit(geometry);
	std::optional<OGRSpatialReference> ogrSR;
	if (ogrSR_ptr)
		ogrSR = *ogrSR_ptr;
	CheckSpatialReference(ogrSR, geometry, const_cast<AbstrUnit*>(gvu));

	// add geometry_z attribute if available
	if (layer_geometry_type == wkbPointM || layer_geometry_type == wkbPointZM)
	{
		auto geometry_m_vt = gvu->GetValueType()->GetScalarClass();
		CreateTreeItemColumnInfo(layerDomain, token::geometry_m.AsSharedStr().c_str(), layerDomain, geometry_m_vt);
	}
	if (layer_geometry_type == wkbPoint25D || layer_geometry_type == wkbPointZM)
	{
		auto geometry_z_vt = gvu->GetValueType()->GetScalarClass();
		CreateTreeItemColumnInfo(layerDomain, token::geometry_z.AsSharedStr().c_str(), layerDomain, geometry_z_vt);
	}
	if  (	layer_geometry_type == wkbMultiPolygonM || layer_geometry_type == wkbMultiPolygonZM || layer_geometry_type == wkbPolygonM || layer_geometry_type == wkbPolygonZM || layer_geometry_type == wkbCurvePolygonM || layer_geometry_type == wkbCurvePolygonZM
		||	layer_geometry_type == wkbCircularStringM || layer_geometry_type == wkbCircularStringZM || layer_geometry_type == wkbCompoundCurveM || layer_geometry_type == wkbCompoundCurveZM
		||	layer_geometry_type == wkbMultiLineStringM || layer_geometry_type == wkbMultiLineStringZM || layer_geometry_type == wkbLineStringM || layer_geometry_type == wkbLineStringZM)
	{
		auto geometry_m_vt = gvu->GetValueType()->GetScalarClass();
		bool isPolygon = layer_geometry_type == wkbMultiPolygonM || layer_geometry_type == wkbMultiPolygonZM || layer_geometry_type == wkbPolygonM || layer_geometry_type == wkbPolygonZM || layer_geometry_type == wkbCurvePolygonM || layer_geometry_type == wkbCurvePolygonZM;
		CreateTreeItemColumnInfo(layerDomain, token::geometry_m.AsSharedStr().c_str(), layerDomain, geometry_m_vt, isPolygon ? ValueComposition::Polygon : ValueComposition::Sequence);
	}
	if  (	layer_geometry_type == wkbMultiPolygon25D || layer_geometry_type == wkbMultiPolygonZM || layer_geometry_type == wkbPolygon25D || layer_geometry_type == wkbPolygonZM || layer_geometry_type == wkbCurvePolygonZM
		|| layer_geometry_type == wkbCircularStringZM || layer_geometry_type == wkbCompoundCurveZM
		|| layer_geometry_type == wkbMultiLineString25D || layer_geometry_type == wkbMultiLineStringZM || layer_geometry_type == wkbLineString25D || layer_geometry_type == wkbLineStringZM)
	{
		auto geometry_z_vt = gvu->GetValueType()->GetScalarClass();
		bool isPolygon = layer_geometry_type == wkbMultiPolygon25D || layer_geometry_type == wkbMultiPolygonZM || layer_geometry_type == wkbPolygon25D || layer_geometry_type == wkbPolygonZM || layer_geometry_type == wkbCurvePolygonZM;
		CreateTreeItemColumnInfo(layerDomain, token::geometry_z.AsSharedStr().c_str(), layerDomain, geometry_z_vt, isPolygon ? ValueComposition::Polygon : ValueComposition::Sequence);
	}
	return;
}

void GdalVectSM::DoUpdateTableAttributes(AbstrUnit* layerDomain, OGRLayer* layer) const {
	ObserverPtr<OGRFeatureDefn> featureDefn = layer->GetLayerDefn();
	for (SizeT i = 0, numFields = featureDefn->GetFieldCount(); i != numFields; ++i)
	{
		ObserverPtr<OGRFieldDefn> fieldDefn = featureDefn->GetFieldDefn(i);
		auto subType = fieldDefn->GetSubType();
		auto raw_item_name = fieldDefn->GetNameRef();
		SharedStr itemName = as_item_name(raw_item_name, raw_item_name + StrLen(raw_item_name));
		TreeItem* tiColumn = layerDomain->GetItem(itemName.c_str());

		auto valueType = gdalVectImpl::OGR2ValueClass(fieldDefn->GetType(), fieldDefn->GetSubType());
		auto explicitlyConfiguredItem = layerDomain->GetItem(itemName);
		if (explicitlyConfiguredItem && TreeItemIsColumn(explicitlyConfiguredItem)) // csv type ambiguity
			valueType = AsDataItem(explicitlyConfiguredItem)->GetAbstrValuesUnit()->GetValueType();

		CreateTreeItemColumnInfo(layerDomain, itemName.c_str(), layerDomain, valueType);
	}
	return;
}

void GdalVectSM::DoUpdateTable(const TreeItem* storageHolder, AbstrUnit* layerDomain, OGRLayer* layer) const
{
	assert(layer);
	GDAL_ErrorFrame gdal_error_frame;
	bool create_vu_from_datasource = false;

	DoUpdateTableGeometry(storageHolder, layerDomain, layer);
	DoUpdateTableAttributes(layerDomain, layer);
	return;
}

void GdalVectSM::OnTerminalDataItem(const AbstrDataItem* adi) const
{
	auto exclusiveAcccess = std::scoped_lock(m_xSectionDataItemsStatusInfo);

	for (auto& fieldIDMapping : m_DataItemsStatusInfo.m_LayerAndFieldIDMapping)
	{
		for (auto& writableField : fieldIDMapping.second)
			if (writableField.second.m_DataHolder == adi)
				writableField.second.m_DataHolder = nullptr;
	}
}

void GdalVectSM::DoUpdateTree(const TreeItem* storageHolder, TreeItem* curr, SyncMode sm) const
{
	if (dynamic_cast<const GdalWritableVectSM*>(this))
		return;

	if (curr->IsDisabledStorage())
		return;

	NonmappableStorageManager::DoUpdateTree(storageHolder, curr, sm);

	dms_assert(storageHolder);

	if (IsUnit(curr))
	{
		if (curr->HasConfiguredCalcRule()) // #587: not the read the engine installs after this UpdateTree
		{
			if (!IsReadOnly())
				return;
			if (curr != storageHolder)
				return;
			SharedStr currFullName = curr->GetFullName();
			reportF(SeverityTypeID::ST_Warning, "'{}' has a calculation rule and has a configured data source. If related attributes should be read from '{}', consider reading it as a separate table and use rjoin on a primary-key to obtain the read attribute values."
				, currFullName.c_str()
				, GetNameStr().c_str()
			);
		}

		// Get Table Attr info (= fields of its features)
		StorageReadHandle storageHandle(const_cast<GdalVectSM*>(this), storageHolder, curr, StorageAction::updatetree);
		if (m_hDS)
		{
			auto layer = m_Layer;
			if (layer)
				DoUpdateTable(storageHolder, AsUnit(curr), layer);
		}
		return;
	}

	if (curr->HasConfiguredCalcRule()) // #587
		return;

	if (curr != storageHolder || sm != SyncMode::AllTables)
		return;

	GDAL_ErrorFrame gdal_error_frame;

	// Get AllTables info (= set of layers)
	StorageReadHandle storageHandle(const_cast<GdalVectSM*>(this), storageHolder, curr, StorageAction::read);

	SizeT layerCount = m_hDS->GetLayerCount(); // GDAL
	for (SizeT i = 0; i != layerCount; ++i)
	{
		ObserverPtr<OGRLayer> layer = m_hDS->GetLayer(i); // GDAL
		auto temp_layer_name = SharedStr(layer->GetName());
		TokenID layerID = GetTokenID_mt(as_item_name(temp_layer_name.begin(), temp_layer_name.end())); // GDAL
		if (!curr->GetSubTreeItemByID(layerID))
		{
			Unit<UInt32>::GetStaticClass()->CreateUnit(curr, layerID);
		}
	}
}

prop_tables GdalVectSM::GetPropTables(const TreeItem* storageHolder, TreeItem* curr) const
{
	prop_tables vector_dataset_properties;

	// Filename
	auto grid_dataset_filename = GetNameStr();
	vector_dataset_properties.push_back({ 0, {GetTokenID_mt("Filename"), grid_dataset_filename} });

	GDAL_ErrorFrame gdal_error_frame;
	// A dataset of its own. This runs on the GUI thread, and it used to open and close the manager's
	// m_hDS without the storage lock, closing the dataset under a reader of the same storage; it also
	// opened the file a second time for nothing and never freed the WKT.
	DetachedGdalMetaInfo smi(storageHolder, curr);
	auto hDS = Gdal_DoOpenStorage(smi, dms_rw_mode::read_only, 0, false);

	// Spatial reference
	auto srs = hDS->GetSpatialRef();
	if (srs)
	{
		char* pszWKT = nullptr;
		srs->exportToPrettyWkt(&pszWKT, false);
		vector_dataset_properties.push_back({ 1, {GetTokenID_mt("Spatial reference"), SharedStr(pszWKT)} });
		CPLFree(pszWKT);
	}

	// Layers
	auto layers = hDS->GetLayers();
	vector_dataset_properties.push_back({ 1, {GetTokenID_mt("Number of layers"), AsString(layers.size())} });
	for (auto layer : layers)
	{
		vector_dataset_properties.push_back({ 2, {GetTokenID_mt("Layer"), SharedStr(layer->GetName())}});
		auto layer_definition = layer->GetLayerDefn();

		// geometry field
		auto geometry_field = layer_definition->GetGeomFieldDefn(0);
		if (!geometry_field)
			continue;
		auto geometry_type = geometry_field->GetType();
		vector_dataset_properties.push_back({ 3, {GetTokenID_mt("Geometry"), SharedStr(OGRGeometryTypeToName(geometry_type)) }});

		auto field_count = layer_definition->GetFieldCount();
		// fields
		for (int i=0; i<field_count; i++)
		{
			auto field = layer_definition->GetFieldDefn(i);
			auto field_name = field->GetNameRef();
			vector_dataset_properties.push_back({ 3, {GetTokenID_mt(field_name), SharedStr(field->GetFieldTypeName(field->GetType()) + SharedStr(", ") + SharedStr(field->GetFieldSubTypeName(field->GetSubType())))} });
		}
	}

	return vector_dataset_properties;
}

// Register
IMPL_DYNC_STORAGECLASS(GdalVectSM, "gdal.vect")
IMPL_DYNC_STORAGECLASS(GdalWritableVectSM, "gdalwrite.vect")

// type aliasses
namespace {
	StorageClass fgdbStorageManagers(CreateFunc<GdalVectSM>, GetTokenID_st("fgdb"));
}