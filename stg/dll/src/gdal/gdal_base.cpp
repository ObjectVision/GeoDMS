// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "StoragePCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// GDAL bindings: driver and dataset handling, spatial-reference and
// projection helpers (incl. GetUnitSizeInMeters), error frames and the
// gdal/proj version components.

#include <boost/config/helper_macros.hpp> // BOOST_STRINGIZE (needed by MSVC and GCC; boost/format no longer provides it transitively)

#include <cstdlib> // std::atexit (gdalFinalCleanup fallback)
#include <numbers>

// *****************************************************************************
// Implementations of GdalVectSM
// *****************************************************************************

#include "gdal_base.h"
#include "gdal_vect.h"
#include "ProjectionUnits.h" // the STGDLL_CALL declarations of GetBaseProjectionUnitFromValuesUnit / GetUnitSizeInMeters defined below

#include <gdal.h>
#include <proj.h>
#include <ogr_api.h>
#include <ogrsf_frmts.h>
#ifndef _WIN32
#include <xtiffio.h>   // XTIFFInitialize -- ensures libgeotiff in DmStg.so is initialized
#endif

#ifndef _WIN32
// On some Linux distributions (e.g. Ubuntu 24.04 with GDAL 3.8.4), OGR Parquet/Arrow
// drivers are compiled as plugins and RegisterOGRParquet/RegisterOGRArrow are absent
// from libgdal.so. Define weak no-op stubs so linking succeeds; if the plugin is
// loaded at runtime, the real functions take precedence.
[[gnu::weak]] void RegisterOGRParquet() {}
[[gnu::weak]] void RegisterOGRArrow() {}
#endif

#include "dbg/DmsCatch.h"
#include "xct/DmsException.h" // HoldSiblingInterest catches DmsException per sibling
#include "geom/PointOrder.h"
#include "vt/StringArray.h"
#include "mci/ValueClass.h"
#include "mci/ValueClassID.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/StrFormat.h"
#include "utl/splitPath.h"

#include "LockLevels.h"

#include "AbstrDataItem.h"
#include "DataArray.h"
#include "DataItemClass.h"
#include "DataLocks.h"
#include "LispTreeType.h"
#include "TreeItemUtils.h"
#include "Unit.h"
#include "UnitClass.h"

#include <filesystem>
#include "Projection.h"

// forward declarations
void TryRegisterRasterDriverFromKnownDriverShortName(std::string_view known_driver_short_name);
void GDALRegisterTrustedDriverFromKnownDriverShortName(std::string_view known_driver_short_name);


// ------------------------------------------------------------------------
// Implementation of the abstact storagemanager interface
// ------------------------------------------------------------------------
#include "dbg/SeverityType.h"

SeverityTypeID gdalSeverity(CPLErr st)
{
	switch (st) {
	case CE_None:    return SeverityTypeID::ST_Nothing;
	case CE_Debug:   return SeverityTypeID::ST_MinorTrace;
	case CE_Warning: return SeverityTypeID::ST_Warning;
	case CE_Failure: return SeverityTypeID::ST_Error;
	case CE_Fatal:   return SeverityTypeID::ST_FatalError;
	default: throwIllegalAbstract(MG_POS, "gdalSeverity");
	}
}

CharPtr gdal2CharPtr(CPLErr st)
{
	switch (st) {
	case CE_Debug:   return "Debug";
	case CE_Warning: return "Warning";
	case CE_Failure: return "Failure";
	case CE_Fatal:   return "Fatal";
	default: throwIllegalAbstract(MG_POS, "gdalSeverity");
	}
}


// *****************************************************************************

namespace gdalComponentImpl
{
	UInt32          s_ComponentCount = 0;
	bool            s_FinalCleanupDone = false;
	bool            s_AllDriversRegistered = false; // guarded by gdalSection; see GDALRegisterAllDriversOnce
	CPLErrorHandler s_OldErrorHandler = nullptr;

	THREAD_LOCAL UInt32 s_TlsCount = 0;

	leveled_critical_section gdalSection(item_level_type(0), ord_level_type::GDALComponent, "gdalComponent");

	std::map<SharedStr, SharedStr>* s_HookedFilesPtr = nullptr;

	CharPtr HookFilesToExeFolder(CharPtr fileName, CharPtr subFolder)
	{
		DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
		leveled_critical_section::scoped_lock lock(gdalSection);

		dms_assert(s_HookedFilesPtr != nullptr);
		SharedStr& fullFileName = (*s_HookedFilesPtr)[SharedStr(fileName)];
		if (fullFileName.empty())
		{
			fullFileName = ConvertDmsFileNameAlways(DelimitedConcat(GetExeDir().c_str(), DelimitedConcat(subFolder, fileName).c_str()));

			MG_DEBUGCODE(
				reportF_without_cancellation_check(MsgCategory::other, SeverityTypeID::ST_MajorTrace, "Hook to GDAL file: {}", fullFileName.c_str());

			)
				if (!IsFileOrDirAccessible(fullFileName))
					reportF_without_cancellation_check(MsgCategory::other, SeverityTypeID::ST_Warning, "Hook to unknown GDAL file: {}", fullFileName.c_str());
		}
		return fullFileName.c_str();
	}
	CharPtr HookFilesToExeFolder1(CharPtr pszBasename) {
		return HookFilesToExeFolder(pszBasename, "gdaldata");
	}

	CharPtr HookFilesToExeFolder2(CharPtr pszClass, CharPtr pszBasename) {
		return HookFilesToExeFolder(pszBasename, "gdaldata");
	}

	CharPtr proj_HookFilesToExeFolder(pj_ctx*, CharPtr pszBasename, void* user_data)
	{
		return HookFilesToExeFolder(pszBasename, "proj4data");
	}


	THREAD_LOCAL GDAL_ErrorFrame* s_ErrorFramePtr = nullptr;

	void ErrorHandlerImpl(CPLErr eErrClass, int err_no, const char* msg)
	{
		if (eErrClass >= CE_Failure)
			throwErrorF("gdal", "error({}): {}", err_no, msg);
	}

	void CPL_STDCALL ErrorHandler(CPLErr eErrClass, int err_no, const char* msg)
	{
		//		AbstrContextHandle* ach = AbstrContextHandle::GetLast();
		SeverityTypeID st = gdalSeverity(eErrClass);
		MakeMin(st, SeverityTypeID::ST_Warning); // downplay gdal errors for now.

		reportF(st, "gdal {}({}): {} "
			, gdal2CharPtr(eErrClass)
			, err_no
			, msg
		);

		if (s_ErrorFramePtr)
			s_ErrorFramePtr->RegisterError(CPLErr(eErrClass), err_no, msg);
	}

}	// namespace gdalComponentImpl

int safe_proj_context_errno()
{
	pj_ctx* ctx = gdalComponentImpl::s_ErrorFramePtr ? gdalComponentImpl::s_ErrorFramePtr->m_ctx : nullptr;
	DMS_SE_CALLBACK_BEGIN

		auto result = proj_context_errno(ctx);
		return result;

	DMS_SE_CALLBACK_END
}

GDAL_ErrorFrame::GDAL_ErrorFrame()
	: m_eErrClass(CPLErr(CE_None))
	, m_Prev(gdalComponentImpl::s_ErrorFramePtr)
	, m_prev_proj_err_no(safe_proj_context_errno())
{
	m_nr_uncaught_exceptions = std::uncaught_exceptions();
	gdalComponentImpl::s_ErrorFramePtr = this;
}

void GDAL_ErrorFrame::ThrowUpWhateverCameUp()
{
	if (HasError())
	{
		auto errClass = ReleaseError();
		gdalComponentImpl::ErrorHandlerImpl(CPLErr(errClass), m_err_no, m_msg.c_str());
	}
	auto projErrNo = GetProjectionContextErrNo();
	if (!projErrNo)
		return;
	if (m_prev_proj_err_no == projErrNo)
		return;
	m_prev_proj_err_no = projErrNo; // avoid repeated calling from the nearing destructor.
	auto pjCtx = GetProjectionContext();
	auto projErrStr = SharedStr(proj_context_errno_string(pjCtx, projErrNo));
	throwErrorF("proj", "error({}): {}", projErrNo, projErrStr.c_str());
}

GDAL_ErrorFrame::~GDAL_ErrorFrame()  noexcept(false)
{
	gdalComponentImpl::s_ErrorFramePtr = m_Prev;

	assert(m_nr_uncaught_exceptions <= std::uncaught_exceptions());
	if (m_nr_uncaught_exceptions == std::uncaught_exceptions())
		ThrowUpWhateverCameUp();
}

GDAL_TransactionFrame::GDAL_TransactionFrame(GDALDataset* dsh, GDAL_ErrorFrame& errorFrame)
	: m_hDS(dsh)
{
	// force: a driver without transactions of its own, such as OpenFileGDB, emulates one by backing up
	// the files the transaction changes, at its first write
	auto err = m_hDS->StartTransaction(true);
	if (err == OGRERR_UNSUPPORTED_OPERATION)
		return;
	errorFrame.ThrowUpWhateverCameUp();
	if (err != OGRERR_NONE)
		throwErrorF("gdalwrite.vect", "starting a transaction failed with OGR error {}", int(err));
	m_Started = true;
}

void GDAL_TransactionFrame::Commit(GDAL_ErrorFrame& errorFrame)
{
	if (!m_Started)
		return;
	m_Started = false;
	auto err = m_hDS->CommitTransaction();
	errorFrame.ThrowUpWhateverCameUp();
	if (err != OGRERR_NONE)
		throwErrorF("gdalwrite.vect", "committing the transaction failed with OGR error {}", int(err));
}

GDAL_TransactionFrame::~GDAL_TransactionFrame()
{
	if (m_Started) // left by an exception before Commit
		m_hDS->RollbackTransaction();
}

void GDAL_ErrorFrame::RegisterError(CPLErr eErrClass, int err_no, const char* msg)
{
	if (eErrClass > m_eErrClass)
	{
		m_eErrClass = eErrClass;
		m_err_no = err_no;
		m_msg = msg;
	}
	auto projErrStr = GetProjectionContextErrorString();
	if (projErrStr.empty())
		return;

	m_msg += mySSPrintF("\n{}", projErrStr.c_str());
}

pj_ctx* GDAL_ErrorFrame::GetProjectionContext()
{

	return m_ctx;
}

int GDAL_ErrorFrame::GetProjectionContextErrNo()
{
	auto pjCtx = GetProjectionContext();
	return proj_context_errno(pjCtx);
}

SharedStr GDAL_ErrorFrame::GetProjectionContextErrorString()
{
	auto pjCtx = (gdalComponentImpl::s_ErrorFramePtr) ? gdalComponentImpl::s_ErrorFramePtr->GetProjectionContext() : nullptr;
	auto pjErrno = proj_context_errno(pjCtx);
	if (!pjErrno)
		return {};

	return mySSPrintF("Proj({}): {}"
		, pjErrno
		, proj_context_errno_string(pjCtx, pjErrno)
	);
}

void gdalCleanup()
{
	//	SetCSVFilenameHook(nullptr);
	if (gdalComponentImpl::s_HookedFilesPtr != nullptr) {
		delete gdalComponentImpl::s_HookedFilesPtr;
		gdalComponentImpl::s_HookedFilesPtr = nullptr;
	}

	if (gdalComponentImpl::s_OldErrorHandler) {
		CPLSetErrorHandler(gdalComponentImpl::s_OldErrorHandler);
		gdalComponentImpl::s_OldErrorHandler = nullptr;
	}

	GDALDestroyDriverManager();
	OGRCleanupAll();
	//proj_cleanup();
	OSRCleanup();
	//	CPLCleanupTLS();

	gdalComponentImpl::s_AllDriversRegistered = false; // the driver manager just went away; a later GDALAllRegister must run again
}

void gdalFinalCleanup()
{
	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
	leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);
	if (gdalComponentImpl::s_FinalCleanupDone)
		return;
	gdalComponentImpl::s_FinalCleanupDone = true;

	if (!gdalComponentImpl::s_ComponentCount)
		return;

	// On Windows, gdald.dll is detached before Stg.dll.  Waiting for Stg's
	// atexit table therefore lets GDALDestroy run first from gdald!DllMain,
	// where destruction of the curl VSI handlers creates a fresh CPL TLS map
	// too late for the Debug CRT.  Executables call this while both DLLs and
	// all worker-thread teardown are still alive; the atexit hook remains an
	// idempotent fallback for other hosts.
	gdalCleanup();
	GDALDestroy();
}

bool AuthorityCodeIsValidCrs(std::string_view wkt)
{
	auto srs = OGRSpatialReference();
	srs.SetFromUserInput(wkt.data());

	auto is_geographic = srs.IsGeographic();
	auto is_derived_geographic = srs.IsDerivedGeographic();
	auto is_projected = srs.IsProjected();
	auto is_local = srs.IsLocal();
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 4, 0)
	auto is_dynamic = srs.IsDynamic();
#else
	constexpr bool is_dynamic = false; // dynamic CRS API was added in GDAL 3.4
#endif
	auto is_geocentric = srs.IsGeocentric();
	auto is_vertical = srs.IsVertical();
	auto is_compound = srs.IsCompound();
	return is_geographic || is_derived_geographic || is_projected || is_local || is_dynamic || is_geocentric || is_vertical || is_compound;
}

void ValidateSpatialReferenceFromWkt(OGRSpatialReference* ogrSR, CharPtr wkt_prj_str)
{
	assert(ogrSR);
	ogrSR->Validate();
	CplString pszEsriwkt;
	ogrSR->exportToWkt(&pszEsriwkt.m_Text);
	if (std::strlen(wkt_prj_str) > 20 && strcmp(pszEsriwkt.m_Text, wkt_prj_str)) // TODO: replace hardcoded 20 characters to get past strings that are ie. EPSG:XXXX
		reportF(SeverityTypeID::ST_MinorTrace, "PROJ reinterpreted user input wkt projection definition: {}", wkt_prj_str);
}

// *****************************************************************************
//	GDAL for the other engine libraries (see gdal_base.h)
// *****************************************************************************

SpatialRefTransformation::SpatialRefTransformation()
{}

SpatialRefTransformation::~SpatialRefTransformation()
{
	if (m_Transformer)
		OGRCoordinateTransformation::DestroyCT(m_Transformer);
}

OGRErr SpatialRefTransformation::SetSrcFromUserInput(CharPtr userInput)
{
	return m_Src.SetFromUserInput(userInput);
}

OGRErr SpatialRefTransformation::SetDstFromUserInput(CharPtr userInput)
{
	return m_Dst.SetFromUserInput(userInput);
}

void SpatialRefTransformation::CreateTransformer()
{
	assert(!m_Transformer);
	OGRCoordinateTransformationOptions options;
	CPLSetConfigOption("OGR_CT_OP_SELECTION", "BEST_ACCURACY");
	m_Transformer = OGRCreateCoordinateTransformation(&m_Src, &m_Dst, options);
}

bool SpatialRefTransformation::Transform(SizeT n, Float64* x, Float64* y, int* successFlags)
{
	assert(m_Transformer);
	return m_Transformer->Transform(n, x, y, nullptr, successFlags);
}

bool SpatialRefTransformation::SrcAndDstHaveSameGeogCS() const
{
	return m_Src.IsSameGeogCS(&m_Dst);
}

bool ProjectionIsColFirst(const OGRSpatialReference& srs)
{
	OGRAxisOrientation PROJCS_peOrientation;
	OGRAxisOrientation GEOGCS_peOrientation;
	srs.GetAxis("PROJCS", 0, &PROJCS_peOrientation);
	srs.GetAxis("GEOGCS", 0, &GEOGCS_peOrientation);
	bool projection_is_col_first = PROJCS_peOrientation == OGRAxisOrientation::OAO_East || GEOGCS_peOrientation == OGRAxisOrientation::OAO_East || PROJCS_peOrientation == OGRAxisOrientation::OAO_West || GEOGCS_peOrientation == OGRAxisOrientation::OAO_West;
	return projection_is_col_first;
}

SharedStr SpatialRefAsProj4(const OGRSpatialReference& srs)
{
	CplString buffer; // frees m_Text with CPLFree
	if (srs.exportToProj4(&buffer.m_Text) != OGRERR_NONE || !buffer.m_Text)
		return {};
	return SharedStr(buffer.m_Text);
}

GeographicSpatialRef ReadGeographicSpatialRef(CharPtr userInput)
{
	GeographicSpatialRef result;
	OGRSpatialReference sr;
	result.readResult = sr.SetFromUserInput(userInput);
	if (result.readResult != OGRERR_NONE)
		return result;
	result.isGeographic = sr.IsGeographic();
	if (result.isGeographic)
		result.proj4 = SpatialRefAsProj4(sr);
	return result;
}

void GDALDatasetHandle::UpdateBaseProjection(const TreeItem* treeitem, const AbstrUnit* uBase) const
{
	assert(uBase);
	assert(dsh_);

	auto ogrSR_ptr = dsh_->GetSpatialRef();
	if (!ogrSR_ptr)
		ogrSR_ptr = dsh_->GetGCPSpatialRef();

	if (uBase->GetDescr().empty() && ogrSR_ptr)
	{
		CharPtr projName = nullptr;
		if (ogrSR_ptr)
			projName = ogrSR_ptr->GetName();
		if (projName == nullptr)
			projName = dsh_->GetProjectionRef();

	}

	std::optional<OGRSpatialReference> ogrSR;
	if (ogrSR_ptr)
		ogrSR = *ogrSR_ptr; // make a copy if necessary as UpdateBaseProjection may return another one that must be destructed
	CheckSpatialReference(ogrSR, treeitem, uBase); // update based on this external ogrSR, but use base's Format-specified EPGS when available
}

SharedStr GetAsWkt(const OGRSpatialReference* sr)
{
	assert(sr);
	CplString pszEsriwkt;
	auto err = sr->exportToWkt(&pszEsriwkt.m_Text);

	if (err != OGRERR_NONE)
		return {};
	return SharedStr(pszEsriwkt.m_Text);
}

auto GetSpatialReferenceFromUserInput(SharedStr wktPrjStr) -> std::pair<OGRSpatialReference, OGRErr>
{
	assert(!wktPrjStr.empty());

	gdalComponent lock_use_gdal;

	GDAL_ErrorFrame	error_frame;

	OGRSpatialReference	src;
	OGRErr err = src.SetFromUserInput(wktPrjStr.c_str());

	error_frame.ReleaseError();

	return { src, err };
}

auto GetUnitlabeledScalePair(TokenID wktPrjToken) -> UnitLabelScalePair
{
	if (!wktPrjToken)
		return {};

	auto wktPrjStr = AsString(wktPrjToken);
	auto srOrErr = GetSpatialReferenceFromUserInput(wktPrjStr);
	if (srOrErr.second != OGRERR_NONE)
		return {};

	auto sr = srOrErr.first;
	CharPtr metricUnitStr;

	auto unitScale = sr.GetLinearUnits(&metricUnitStr);
	MG_CHECK(metricUnitStr != nullptr);
	if (strcmp(metricUnitStr, "unknown") == 0)
	{
		unitScale = sr.GetAngularUnits(&metricUnitStr);
	}
	return { GetTokenID_mt(metricUnitStr), unitScale };
}

extern TIC_CALL GetUnitlabeledScalePairFuncType s_GetUnitlabeledScalePairFunc;

struct SetUnitlabeledScalePairFuncType
{
	SetUnitlabeledScalePairFuncType()
	{
		s_GetUnitlabeledScalePairFunc = GetUnitlabeledScalePair;
	}
	~SetUnitlabeledScalePairFuncType()
	{
		s_GetUnitlabeledScalePairFunc = nullptr;
	}
};

static SetUnitlabeledScalePairFuncType s_SetUnitlabeledScalePairFunc;


SharedStr GetWkt(const OGRSpatialReference* sr)
{
	assert(sr);

	GDAL_ErrorFrame	error_frame;

	auto wktPrjStr = GetAsWkt(sr);

	error_frame.ReleaseError();

	return wktPrjStr;
}

SharedStr GetWktProjectionFromBaseProjectionUnit(const AbstrUnit* base)
{
	gdalComponent lock_use_gdal;

	auto srStr = SharedStr(base->GetSpatialReference());

	if (srStr.empty())
		return {};

	auto srOrErr = GetSpatialReferenceFromUserInput(srStr);

	if (srOrErr.second != OGRERR_NONE)
		return {};

	return GetWkt(&srOrErr.first);
}

auto GetBaseProjectionUnitFromValuesUnit(const AbstrDataItem* adi) -> const AbstrUnit*
{
	const AbstrUnit* valuesUnit = adi->GetAbstrValuesUnit();
	auto curr_proj = valuesUnit->GetProjection();
	if (!curr_proj)
		return valuesUnit;
	auto result = curr_proj->GetCompositeBase();
	assert(result);
	return result;
}

SharedStr GetWktProjectionFromValuesUnit(const AbstrDataItem* adi)
{
	auto baseProjectionUnit = GetBaseProjectionUnitFromValuesUnit(adi);
	return GetWktProjectionFromBaseProjectionUnit(baseProjectionUnit);
}

auto GetProjAuthorityCodeFromCompoundCS(const OGRSpatialReference* srs) -> std::pair<const char*, const char*>
{
	auto* proj_cs_node = srs->GetAttrNode("PROJCS");
	if (!proj_cs_node)
		return {};
	
	auto* auth_node = proj_cs_node->GetNode("AUTHORITY");
	if (!auth_node)
		return {};

	if (!(auth_node->GetChildCount()==2))
		return {};

	auto authority_node = auth_node->GetChild(0);
	auto code_node = auth_node->GetChild(1);

	return { authority_node->GetValue(), code_node->GetValue()};
}

void SpatialReferencesAreCompatibile(const TreeItem* treeitem, const OGRSpatialReference* fromGDAL, const OGRSpatialReference* fromConfig)
{
	assert(fromGDAL);
	assert(fromConfig);

	if (fromGDAL->IsSame(fromConfig))
		return;

	auto gdal_name = fromGDAL->GetAuthorityName(NULL);
	auto gdal_code = fromGDAL->GetAuthorityCode(NULL);
	auto config_name = fromConfig->GetAuthorityName(NULL);
	auto config_code = fromConfig->GetAuthorityCode(NULL);

	if (!gdal_name || !gdal_code || !config_name || !config_code) // ignore comparison for missing authority and code on either side
		return;

	// AUTHORITY:CODE comparison
	if (std::strcmp(gdal_name, config_name)==0 && std::strcmp(gdal_code, config_code)==0)
		return;

	// Compound srs compatibility check fromGDAL
	auto from_gdal_is_compound = fromGDAL->IsCompound();
	if (from_gdal_is_compound)
	{
		auto proj_authority_code_pair = GetProjAuthorityCodeFromCompoundCS(fromGDAL);
		if (std::strcmp(proj_authority_code_pair.first, config_name) == 0 && std::strcmp(proj_authority_code_pair.second, config_code) == 0) //proj_authority_code == authority_and_code_from_value_unit)
			return;
	}

	// Compound srs compatibility check fromConfig
	auto from_config_is_compound = fromConfig->IsCompound();
	if (from_config_is_compound)
	{
		auto proj_authority_code_pair = GetProjAuthorityCodeFromCompoundCS(fromConfig);
		if (std::strcmp(proj_authority_code_pair.first, gdal_name) == 0 && std::strcmp(proj_authority_code_pair.second, gdal_code)==0) // proj_authority_code == authority_and_code_from_gdal)
			return;
	}

	SharedStr projection_mismatch_error_message = mySSPrintF(
		"GDAL: item [[{}]] spatial reference ({}:{}) differs from the spatial reference ({}:{}) obtained from the dataset"
		, treeitem->GetFullName().c_str()
		, gdal_name, gdal_code
		, config_name, config_code);

	treeitem->Fail(projection_mismatch_error_message, FailType::MetaInfo);
}

auto ConvertProjectionStrToAuthorityIdentifierAndCode(const std::string projection) -> SharedStr
{
	return {};
}

void CheckSpatialReference(std::optional<OGRSpatialReference>& ogrSR, const TreeItem* treeitem, const AbstrUnit* uBase)
{
	if (!ogrSR) // dataset spatial reference does not exist, no check possible.
		return;

	assert(IsMetaThread());
	assert(uBase);
	auto projection = uBase->GetProjectionStr(FormattingFlags::None);
	SharedStr wktPrjStr(uBase->GetSpatialReference());

	if (wktPrjStr.empty())
		return;

	auto spOrErr = GetSpatialReferenceFromUserInput(wktPrjStr);
	if (spOrErr.second != OGRERR_NONE)
	{
		auto fullName = SharedStr(uBase->GetFullName());
		reportF(SeverityTypeID::ST_Warning, "BaseProjection unit {} has projection with error {}", fullName, spOrErr.second);
	}
	if (ogrSR)
	{
		ValidateSpatialReferenceFromWkt(&spOrErr.first, wktPrjStr.c_str());
		SpatialReferencesAreCompatibile(treeitem, &*ogrSR, &spOrErr.first);
	}
	else
		ogrSR = spOrErr.first;
}


#include "proj.h"

void proj_setup(const char* const* projFolderPtr)
{
	DMS_SE_CALLBACK_BEGIN

		OSRSetPROJSearchPaths(projFolderPtr);

	DMS_SE_CALLBACK_END // will throw a DmsException in case a SE was raised, such as "cannot load dll"
}

gdalThread::gdalThread()
{
	if (!gdalComponentImpl::s_TlsCount)
	{

		CPLPushFileFinder(gdalComponentImpl::HookFilesToExeFolder2); // can throw SE
		//			proj_context_set_file_finder(nullptr, gdalComponentImpl::proj_HookFilesToExeFolder, nullptr);

		static auto projFolder = DelimitedConcat(GetExeDir(), "proj4data");
		CharPtr projFolderPtr[] = { projFolder.c_str(), nullptr };
		proj_setup(projFolderPtr);
	}
	++gdalComponentImpl::s_TlsCount;
}

gdalThread::~gdalThread()
{
	if (!--gdalComponentImpl::s_TlsCount)
	{
		//	proj_context_set_file_finder(nullptr, nullptr, nullptr);
		//		OSRCleanup();
		CPLCleanupTLS();
		CPLPopFileFinder();
	}
}

// Limit of GDAL's block cache when GDAL_CACHEMAX is not set; GDAL reads a value below 100000 as MB.
constexpr CharPtr DEFAULT_GDAL_CACHEMAX_MB = "256";

void initializeGDAL()
{
	DMS_SE_CALLBACK_BEGIN

		// Disable code-execution side channels in GDAL. Must happen before any
		// driver registration or dataset open so it covers every subsequent
		// call.
		// GDAL_VRT_ENABLE_PYTHON: when not "NO", <PixelFunctionType python> in
		//   a .vrt file invokes an arbitrary Python expression.
		// GDAL_PAM_ENABLED: when not "NO", a sibling .aux.xml file silently
		//   overrides geotransform/SRS/nodata of a benign raster.
		CPLSetConfigOption("GDAL_VRT_ENABLE_PYTHON", "NO");
		CPLSetConfigOption("GDAL_PAM_ENABLED",       "NO");

		// GDAL's block cache keeps each raster block it reads as a separate heap allocation and
		// discards none while it is below its limit, which GDAL sets at 5% of physical memory.
		// Closing a dataset then frees its blocks one by one, which took minutes on the Windows
		// process heap (#1414). With this limit GDAL reuses the memory of discarded blocks.
		// GDAL_CACHEMAX, as configuration option or environment variable, overrides it.
		if (!CPLGetConfigOption("GDAL_CACHEMAX", nullptr))
			CPLSetConfigOption("GDAL_CACHEMAX", DEFAULT_GDAL_CACHEMAX_MB);

		gdalComponentImpl::s_OldErrorHandler = CPLSetErrorHandler(gdalComponentImpl::ErrorHandler); // can throw

	DMS_SE_CALLBACK_END
}

gdalComponent::gdalComponent()
{
	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
	leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);

	// TODO: test, experimental
	//CPLSetConfigOption("OGR_SQLITE_CACHE", "512");
	//CPLSetConfigOption("OGR_SQLITE_SYNCHRONOUS", "OFF");

	if (!gdalComponentImpl::s_ComponentCount)
	{
		assert(gdalComponentImpl::s_OldErrorHandler == nullptr);
		assert(gdalComponentImpl::s_HookedFilesPtr == nullptr);
		initializeGDAL();
		// Cleanup ONCE at process exit. Per-component cleanup is disabled (see ~gdalComponent: cleanup
		// followed by re-initialization crashed, issue 169); final cleanup cannot be followed by a
		// re-init, so it is safe AND releases the driver manager / CPL state before the Debug CRT
		// leak dump (which otherwise reports thousands of GDAL-internal blocks in every gdal test).
		// GDALDestroy is GDAL's sanctioned final teardown (driver manager + OGR + CPL TLS + master
		// mutex; the unix build runs it as a library destructor, the Windows DLL never does) -- the
		// piecemeal gdalCleanup calls alone leave (and even re-create) CPL mutex/TLS registry blocks.
		// This 0->1 branch runs at most once per process: s_ComponentCount never decrements.
#if defined(_WIN32)
		// WINDOWS ONLY. The executable normally invokes this callback explicitly before DLL
		// detach; keep it registered here as an idempotent fallback for other Stg hosts.
		std::atexit(gdalFinalCleanup);
#else
		// On unix GDAL is linked INTO DmStg.so and its own __attribute__((destructor)) already
		// runs GDALDestroy in _dl_fini, AFTER all C++ static destructors -- the only safe moment.
		// An additional std::atexit here is registered at first GDAL use, i.e. BEFORE the
		// destructors of GDAL's lazily-created singletons (VSI file manager, CPL mutex/TLS,
		// VSICurl caches) in the single process-wide reverse-registration __cxa_atexit list;
		// it then tears down the driver manager over already-destroyed state -> glibc
		// "malloc_consolidate(): unaligned fastbin chunk detected" abort at exit (SIGABRT,
		// rc=134) in every gdalwrite test (t050/t060/t405.1/t410/t720) on the .l flavor.
#endif
		try {

			gdalComponentImpl::s_HookedFilesPtr = new std::map<SharedStr, SharedStr>; // can throw

#ifndef _WIN32
			// Ensure libgeotiff is initialised before any GTIF* functions are called.
			// DmStg.so holds the engine's only GDAL, libtiff and libgeotiff, all hidden
			// (#1381); calling XTIFFInitialize here guarantees that the GeoTIFF tag
			// extender is registered with that libtiff even if GDALRegister_GTiff has
			// not been called yet in this process context.
			XTIFFInitialize();
#endif

			// Set the Proj context on the GDAL/OGR library
			CPLSetThreadLocalConfigOption("OGR_ENABLE_PARTIAL_REPROJECTION", "YES");
			CPLSetThreadLocalConfigOption("OGR_ENABLE_PARTIAL_REPROJECTION_THREADS", "YES");
			CPLSetThreadLocalConfigOption("PROJ_THREAD_SAFE", "YES");

			//			SetCSVFilenameHook(gdalComponentImpl::HookFilesToExeFolder1);
			//			proj_context_set_file_finder(nullptr, gdalComponentImpl::proj_HookFilesToExeFolder, nullptr);

						// Note: moved registering of drivers to Gdal_DoOpenStorage
						//GDALAllRegister(); // can throw
						//OGRRegisterAll(); // can throw

			TryRegisterRasterDriverFromKnownDriverShortName("JPEG");
			TryRegisterRasterDriverFromKnownDriverShortName("PNG");
			TryRegisterRasterDriverFromKnownDriverShortName("GTiff");
			TryRegisterRasterDriverFromKnownDriverShortName("BMP");
		}
		catch (...)
		{
			gdalCleanup();
			throw;
		}
	}
	++gdalComponentImpl::s_ComponentCount;
}

// "was initialised at least once": s_ComponentCount never decrements (the release path returns early).
bool gdalComponent::isActive()
{
	return gdalComponentImpl::s_ComponentCount > 0;
}

gdalComponent::~gdalComponent()
{
	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
	leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);
	// no per-component cleanup: cleanup + later re-init crashed (issue 169); gdalFinalCleanup runs
	// once at process shutdown, and s_ComponentCount never decrements, so isActive() means
	// "GDAL was initialised". The decrement-and-cleanup that used to follow here was dead code.
}

// Register every GDAL driver, at most once per process and never from two threads at the same time.
//
// GDALAllRegister() is NOT thread-safe (issue #1234). It calls GDALDriverManager::AutoLoadDrivers()
// and ::ReorderDrivers(), and both touch the driver manager's m_osDriversIniPath / m_oSetPluginFileNames
// members outside GDAL's own hDMMutex: AutoLoadDrivers takes no lock at all, and ReorderDrivers reads
// AND assigns m_osDriversIniPath before it takes the mutex. Two threads in there concurrently free and
// re-read the same std::string buffer, which is heap corruption: the process dies with 0xC0000374
// ("Free Heap block ... modified ... after it was freed") or 0xC0000005 on a 0xFEEEFEEE pointer,
// with no [E] line in the log and part of the output already written.
//
// Every other registration path in this file already serializes on gdalSection; this call site did not.
// It is reached for any file whose extension is not in FileExtensionToKnownGDALDriverShortName -- e.g.
// the .txt/.asc ASCII grids of #1234 -- and Gdal_DoOpenStorage runs once per tile read, on the tile
// worker threads, so a single item with many tiles is already enough to have several threads inside it.
//
// Once is also what keeps this affordable: AutoLoadDrivers re-scans the plugin directories and
// ReorderDrivers re-reads drivers.ini on every call, so serializing an unconditional GDALAllRegister
// would put that scan on the critical path of every tile open.
void GDALRegisterAllDriversOnce()
{
	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
	leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);

	if (gdalComponentImpl::s_AllDriversRegistered)
		return;

	GDALAllRegister(); // can throw; leave the flag clear so a later attempt retries
	gdalComponentImpl::s_AllDriversRegistered = true;
}

CplString::~CplString()
{
	if (m_Text)
		CPLFree(m_Text);
}

typedef DataArray<SharedStr> StringDataItem;
typedef DataArray<Bool> BoolDataItem;

void gdalRaster_CreateMetaInfo(TreeItem* container, bool mustCalc)
{
	AbstrUnit* auTableGroups = Unit<UInt32>::GetStaticClass()->CreateUnit(container, GetTokenID_mt("gdal_grid")).get(); // item owned by parent; raw stays valid
	AbstrDataItem* adiShortName = CreateDataItem(auTableGroups, GetTokenID_mt("ShortName"), auTableGroups, Unit<SharedStr>::GetStaticClass()->CreateDefault()).get(); // owned by auTableGroups (parent)
	AbstrDataItem* adiLongName = CreateDataItem(auTableGroups, GetTokenID_mt("LongName"), auTableGroups, Unit<SharedStr>::GetStaticClass()->CreateDefault()).get();
	AbstrDataItem* adiHelpUrl = CreateDataItem(auTableGroups, GetTokenID_mt("HelpUrl"), auTableGroups, Unit<SharedStr>::GetStaticClass()->CreateDefault()).get();
	AbstrDataItem* adiOptions = CreateDataItem(auTableGroups, GetTokenID_mt("CreationOptionList"), auTableGroups, Unit<SharedStr>::GetStaticClass()->CreateDefault()).get();

	if (mustCalc)
	{
		gdalComponent lockGDALRegister;
		SizeT nrDrivers = GDALGetDriverCount();
		auTableGroups->SetCount(nrDrivers);

		DataWriteLock res1Lock(adiShortName, dms_rw_mode::write_only_mustzero);
		DataWriteLock res2Lock(adiLongName, dms_rw_mode::write_only_mustzero);
		DataWriteLock res3Lock(adiHelpUrl, dms_rw_mode::write_only_mustzero);
		DataWriteLock res4Lock(adiOptions, dms_rw_mode::write_only_mustzero);

		auto shortNameData = mutable_array_cast<SharedStr>(res1Lock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto longNameData  = mutable_array_cast<SharedStr>(res2Lock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto helpUrlData   = mutable_array_cast<SharedStr>(res3Lock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto optionsData   = mutable_array_cast<SharedStr>(res4Lock)->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);

		for (SizeT i = 0; i != nrDrivers; ++i)
		{
			GDALDriverH drH = GDALGetDriver(i);

			Assign(shortNameData[i], GDALGetDriverShortName(drH));
			Assign(longNameData[i], GDALGetDriverLongName(drH));
			Assign(helpUrlData[i], GDALGetDriverHelpTopic(drH));
			Assign(optionsData[i], GDALGetDriverCreationOptionList(drH));
		}

		res1Lock.Commit();
		res2Lock.Commit();
		res3Lock.Commit();
		res4Lock.Commit();
	}
}

void gdalVector_CreateMetaInfo(TreeItem* container, bool mustCalc)
{
	AbstrUnit* auTableGroups = Unit<UInt32>::GetStaticClass()->CreateUnit(container, GetTokenID_mt("gdal_vect")).get(); // item owned by parent; raw stays valid
	AbstrDataItem* adiShortName = CreateDataItem(auTableGroups, GetTokenID_mt("Name"), auTableGroups, Unit<SharedStr>::GetStaticClass()->CreateDefault()).get(); // owned by auTableGroups (parent)
	AbstrDataItem* adiCanCreate = CreateDataItem(auTableGroups, GetTokenID_mt("CanCreate"), auTableGroups, Unit<Bool     >::GetStaticClass()->CreateDefault()).get();
	AbstrDataItem* adiCanDelete = CreateDataItem(auTableGroups, GetTokenID_mt("CanDelete"), auTableGroups, Unit<Bool     >::GetStaticClass()->CreateDefault()).get();

	if (mustCalc)
	{
		gdalVectComponent lockOGRRegister;
		SizeT nrDrivers = OGRGetDriverCount();
		auTableGroups->SetCount(nrDrivers);
		DataWriteLock res1Lock(adiShortName, dms_rw_mode::write_only_mustzero);
		DataWriteLock res2Lock(adiCanCreate, dms_rw_mode::write_only_mustzero);
		DataWriteLock res3Lock(adiCanDelete, dms_rw_mode::write_only_mustzero);

		auto diShortName = mutable_array_cast<SharedStr>(res1Lock);
		auto diCanCreate = mutable_array_cast<Bool>(res2Lock);
		auto diCanDelete = mutable_array_cast<Bool>(res3Lock);

		auto shortNameData = diShortName->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto canCreateData = diCanCreate->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);
		auto canDeleteData = diCanDelete->GetDataWrite(no_tile, dms_rw_mode::write_only_mustzero);

		for (SizeT i = 0; i != nrDrivers; ++i)
		{
			OGRSFDriverH drH = OGRGetDriver(i);

			Assign(shortNameData[i], OGR_Dr_GetName(drH));
			canCreateData[i] = OGR_Dr_TestCapability(drH, ODrCCreateDataSource);
			canDeleteData[i] = OGR_Dr_TestCapability(drH, ODrCDeleteDataSource);
		}

		res1Lock.Commit();
		res2Lock.Commit();
		res3Lock.Commit();
	}
}

void gdalComponent::CreateMetaInfo(TreeItem* container, bool mustCalc)
{
	gdalComponent xxx;
	GDALRegisterAllDriversOnce(); // cannot open file based on trusted drivers

	gdalRaster_CreateMetaInfo(container, mustCalc);
	gdalVector_CreateMetaInfo(container, mustCalc);
}

// ****************************  Version info

SharedStr GDALDriverDescr(GDALDriverH h)
{
	auto shortName = GDALGetDriverShortName(h);
	auto longName = GDALGetDriverLongName(h);
	if (!longName || !*longName || (strcmp(shortName, longName) == 0))
		return SharedStr(shortName);
	return mySSPrintF("{}: {}", shortName, longName);
}

#include "VersionComponent.h"
struct gdalVersionComponent : AbstrVersionComponent
{
	void Visit(ClientHandle clientHandle, VersionComponentCallbackFunc callBack, UInt32 componentLevel) const override
	{
		callBack(clientHandle, componentLevel, GDALVersionInfo("--version"));
#if defined(MG_DEBUG)
		++componentLevel;
		gdalComponent lockGDALRegister;
		int dc = GDALGetDriverCount();
		for (int i = 0; i != dc; ++i)
			callBack(clientHandle, componentLevel,
				GDALDriverDescr(GDALGetDriver(i)).c_str()
			);
#endif
	}
};

gdalVersionComponent s_gdalComponent;

#define PROJ_VERSION_STRING "Proj " BOOST_STRINGIZE(PROJ_VERSION_MAJOR) "." BOOST_STRINGIZE(PROJ_VERSION_MINOR) "." BOOST_STRINGIZE(PROJ_VERSION_PATCH)
VersionComponent s_ProjComponent(PROJ_VERSION_STRING);

// *****************************************************************************

GDALDataType gdalRasterDataType(ValueClassID tid, bool write)
{
	switch (tid) {
	case ValueClassID::VT_Bool:	   return write ? GDT_Unknown : GDT_Byte;
	case ValueClassID::VT_UInt2:   return write ? GDT_Unknown : GDT_Byte;
	case ValueClassID::VT_UInt4:   return write ? GDT_Unknown : GDT_Byte;

	case ValueClassID::VT_UInt8:   return GDT_Byte;
	case ValueClassID::VT_UInt16:  return GDT_UInt16;
	case ValueClassID::VT_UInt32:  return GDT_UInt32;
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 5, 0)
	case ValueClassID::VT_UInt64:  return GDT_UInt64;
#endif

#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 7, 0)
	case ValueClassID::VT_Int8:   return GDT_Int8;
#endif
	case ValueClassID::VT_Int16:   return GDT_Int16;
	case ValueClassID::VT_Int32:   return GDT_Int32;
#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 5, 0)
	case ValueClassID::VT_Int64:   return GDT_Int64;
#endif

	case ValueClassID::VT_Float32: return GDT_Float32;
	case ValueClassID::VT_Float64: return GDT_Float64;

	case ValueClassID::VT_SPoint:  return GDT_CInt16;   // Complex Int16
	case ValueClassID::VT_IPoint:  return GDT_CInt32;   // Complex Int32
	case ValueClassID::VT_FPoint:  return GDT_CFloat32; // Complex Float32
	case ValueClassID::VT_DPoint:  return GDT_CFloat64; // Complex Float64
	}
	return GDT_Unknown;
}

auto GetListOfDriverFileExts(GDALDriver* driver) -> std::vector<std::string>
{
	std::vector<std::string> driver_exts;
	CPLStringList driver_cpl_exts(CSLTokenizeString(driver->GetMetadataItem(GDAL_DMD_EXTENSIONS)));
	auto ext_count = CSLCount(driver_cpl_exts);

	for (SizeT i = 0; i != SizeT(ext_count); i++) // loop over extensions of driver i
		driver_exts.push_back(CSLGetField(driver_cpl_exts, i));

	return driver_exts;
}

auto GetListOfRegsiteredGDALDriverShortNames(std::vector<GDALDriver*>& registered_drivers) -> std::vector<std::string>
{
	std::vector<std::string> registered_drivers_shortnames;
	for (auto driver : registered_drivers)
		registered_drivers_shortnames.push_back(GDALGetDriverShortName(driver));

	return registered_drivers_shortnames;
}

auto GetListOfRegisteredGDALDrivers() -> std::vector<GDALDriver*>
{
	std::vector<GDALDriver*> registered_drivers;
	auto driver_manager = GetGDALDriverManager();
	auto driver_count = driver_manager->GetDriverCount();

	for (int i = 0; i != driver_count; i++)
		registered_drivers.push_back(driver_manager->GetDriver(i));

	return registered_drivers;
}

/* REMOVE
auto FileExtensionToRegisteredGDALDriverShortName(std::string_view ext) -> CharPtr
{
	CharPtr result = nullptr;
	auto registered_drivers = GetListOfRegisteredGDALDrivers();
	for (auto driver : registered_drivers)
	{
		auto driver_exts = GetListOfDriverFileExts(driver);
		for (auto driver_ext : driver_exts)
		{
			if (driver_ext == ext)
				result = GDALGetDriverShortName(driver); // found
		}
	}

	return result;
}
*/

int DataItemsWriteStatusInfo::getNumberOfLayers()
{
	return m_LayerAndFieldIDMapping.size();
}

bool DataItemsWriteStatusInfo::fieldIsWritten(TokenID layerID, TokenID fieldID)
{
	return m_LayerAndFieldIDMapping[layerID][fieldID].isWritten;
}

bool DataItemsWriteStatusInfo::hasGeometry(TokenID layerID)
{
	for (auto& field : m_LayerAndFieldIDMapping[layerID])
		if (field.second.isGeometry)
			return true;
		
	return false;
}

void DataItemsWriteStatusInfo::setFieldIsWritten(TokenID layerID, TokenID fieldID, bool isWritten)
{
	m_LayerAndFieldIDMapping[layerID][fieldID].isWritten = isWritten;
}

void DataItemsWriteStatusInfo::setIsGeometry(TokenID layerID, TokenID geometryFieldID, bool isGeometry)
{
	m_LayerAndFieldIDMapping[layerID][geometryFieldID].isGeometry = isGeometry;
}

void DataItemsWriteStatusInfo::setInterest(TokenID layerID, TokenID fieldID, bool hasInterest)
{
	m_LayerAndFieldIDMapping[layerID][fieldID].doWrite = hasInterest;
}

void DataItemsWriteStatusInfo::SetInterestForDataHolder(TokenID layerID, TokenID fieldID, const AbstrDataItem* adi)
{
	auto& layerAndFieldInfo = m_LayerAndFieldIDMapping[layerID][fieldID];
	layerAndFieldInfo.m_DataHolder = adi;
	layerAndFieldInfo.nameID = fieldID;
	layerAndFieldInfo.doWrite = true;
	if (adi)
		adi->m_StatusFlags.Set(DSF_CachedByStorageManager);
}

void DataItemsWriteStatusInfo::ReleaseAllLayerInterestPtrs(TokenID layerID)
{
	for (auto& fieldInfo : m_LayerAndFieldIDMapping[layerID])
	{
		if (fieldInfo.second.writeInThisRound()) // only the fields that just went into the layer are now in the layer
			fieldInfo.second.isWritten = true;
		fieldInfo.second.m_DataHolder = {};
	}
	m_SiblingInterest.erase(layerID); // the layer is written; its columns are no longer kept on its behalf
}

// A vector layer is written as a whole: one pass over its features, with all its columns. A column
// nobody asked for would end up as a <null> column in the file (issue #711), so when the first column
// of a layer commits, take interest in the other storable columns of that layer: RefreshInterest then
// counts them in and PrepareLayerFieldsForWriting produces them before the layer is written.
//
// The interest is taken HERE, at write time on the meta thread, and deliberately NOT in the storage
// manager's StartInterest hook as 20.17.0 did. That hook runs inside the interest-propagation episode
// of the column being demanded, and pulling in a sibling from there re-enters the interest machinery:
// when columns of one layer supply each other, starting the sibling's interest reaches back into the
// column that is still midway its own interest change, which fails with "Cannot start ChangeInterest
// while doing ChangeInterest" (issue #1229). At commit time no interest change is in flight: everything
// a sibling's supplier chain can reach either already has interest or is free to start it.
//
// The holders are weak -- the columns are owned by the tree, and an owning ptr from the write
// administration back into the storage holder would be a cycle. They decide which columns go into the
// layer; they are not what keeps the columns until the layer is written. PrepareLayerFieldsForWriting
// drops them (ReleaseSiblingInterest) before it decides which columns to produce, and each column is
// then kept by its data holder; ReleaseAllLayerInterestPtrs drops what is left once the layer has been
// written.
void DataItemsWriteStatusInfo::HoldSiblingInterest(const TreeItem* storageHolder, TokenID layerID)
{
	assert(IsMetaThread()); // interest may only be initiated from the meta thread; commits run there

	if (m_SiblingInterest.contains(layerID))
		return; // already holding the columns of this layer

	auto& siblingInterest = m_SiblingInterest[layerID];
	auto writableHolder = storageHolder->GetStorageManager()->GetWritableHolder(storageHolder); // #1446: ask the file system once, not per column
	for (auto sub_item = storageHolder->WalkConstSubTree(nullptr); sub_item; sub_item = storageHolder->WalkConstSubTree(sub_item))
	{
		if (not (IsDataItem(sub_item) and sub_item->IsStorableIn(writableHolder)))
			continue;

		auto layer_holder = GetLayerHolderFromDataItem(storageHolder, sub_item);
		if (not layer_holder or layer_holder->GetNameID() != layerID)
			continue;

		// A column that cannot be produced takes no part in the write (see RefreshInterest), so it is
		// not kept for it either; its failure stays recorded on the item itself.
		if (sub_item->WasFailed())
			continue;
		if (fieldIsWritten(layerID, sub_item->GetNameID()))
			continue; // already in the layer from an earlier write round

		try {
			siblingInterest.emplace_back(AsDataItem(sub_item)); // starts the interest of that column
		}
		catch (const DmsException&) {} // it cannot be produced: it takes no part, as above
	}
}

// Drops the interest that HoldSiblingInterest took in the columns of a layer, and keeps the entry, so
// that a later commit of a column of the same layer does not take it again before the layer is written.
// What interest a column has left after this is that of others, who bring it to the layer by its own
// commit (see PrepareLayerFieldsForWriting).
void DataItemsWriteStatusInfo::ReleaseSiblingInterest(TokenID layerID)
{
	assert(IsMetaThread());

	auto pos = m_SiblingInterest.find(layerID);
	if (pos == m_SiblingInterest.end())
		return;
	auto released = std::move(pos->second); // destructed at the end of this function, outside the map
	pos->second.clear();
}

void DataItemsWriteStatusInfo::SetLaunderedName(TokenID layerID, TokenID fieldID, TokenID launderedNameID)
{
	m_LayerAndFieldIDMapping[layerID][fieldID].launderedNameID = launderedNameID;
}

void DataItemsWriteStatusInfo::RefreshInterest(const TreeItem* storageHolder)
{
	auto writableHolder = storageHolder->GetStorageManager()->GetWritableHolder(storageHolder); // #1446: this walk runs once per column of a layer
	for (auto sub_item = storageHolder->WalkConstSubTree(nullptr); sub_item; sub_item = storageHolder->WalkConstSubTree(sub_item))
	{
		if (not (IsDataItem(sub_item) and sub_item->IsStorableIn(writableHolder)))
			continue;

		auto unit_item = GetLayerHolderFromDataItem(storageHolder, sub_item);

		auto layer_id = unit_item->GetNameID();
		auto field_id = sub_item->GetNameID();
		// A column that cannot be produced must not block the rest of its layer: it takes no part in the
		// write and thus gets no field either (issue #711).
		bool sub_item_has_interest = sub_item->GetInterestCount() and not sub_item->WasFailed();
		setInterest(layer_id, field_id, sub_item_has_interest);
	}
}

#if defined(MG_DEBUG)
UInt32 DataItemsWriteStatusInfo::sd_ObjCounter = 0;

DataItemsWriteStatusInfo::DataItemsWriteStatusInfo()
{
	++sd_ObjCounter;
}

#endif //defined(MG_DEBUG)

DataItemsWriteStatusInfo::~DataItemsWriteStatusInfo()
{
	for (auto& layerID : m_LayerAndFieldIDMapping)
		ReleaseAllLayerInterestPtrs(layerID.first);
#if defined(MG_DEBUG)
	--sd_ObjCounter;
#endif
}

bool DataItemsWriteStatusInfo::LayerIsReadyForWriting(TokenID layerID)
{
	for (auto& writableField : m_LayerAndFieldIDMapping[layerID])
	{
		if (not writableField.second.doWrite)
			continue;

		if (writableField.second.isWritten) // already in the layer; its data was released right after that write
			continue;

		if (not writableField.second.m_DataHolder) // field is not on the writables list.
			return false;
	}
	return true;
}

bool DataItemsWriteStatusInfo::LayerHasFieldsToWrite(TokenID layerID)
{
	for (auto& writableField : m_LayerAndFieldIDMapping[layerID])
		if (writableField.second.writeInThisRound())
			return true;
	return false;
}

bool DataItemsWriteStatusInfo::LayerGeometryIsWritten(TokenID layerID)
{
	for (auto& writableField : m_LayerAndFieldIDMapping[layerID])
		if (writableField.second.isGeometry and (writableField.second.writeInThisRound() or writableField.second.isWritten))
			return true;
	return false;
}

bool DataItemsWriteStatusInfo::DatasetIsReadyForWriting()
{
	for (auto& layer : m_LayerAndFieldIDMapping)
	{
		if (!LayerIsReadyForWriting(layer.first))
			return false;
	}
	return true;
}

bool DataItemsWriteStatusInfo::LayerHasBeenWritten(TokenID layerID)
{
	for (auto& fieldInfo : m_LayerAndFieldIDMapping[layerID])
	{
		if (!fieldInfo.second.isWritten)
			return false;
	}
	return true;
}

auto DataItemsWriteStatusInfo::GetExampleAdiFromLayerID(TokenID layerID) -> SharedDataItem
{
	for (auto& fieldInfo : m_LayerAndFieldIDMapping[layerID])
	{
		std::weak_ptr<const AbstrDataItem> dh_w = fieldInfo.second.m_DataHolder;
		if (auto dh = dh_w.lock())
			return dh;
	}

	return {};
}

CPLStringList GetOptionArray(const TreeItem* optionsItem)
{
	CPLStringList result;
	if (optionsItem)
	{
		MG_CHECK(IsDataItem(optionsItem));
		MG_CHECK(AsDataItem(optionsItem)->GetAbstrValuesUnit()->GetValueType()->GetValueClassID() == ValueClassID::VT_String);

		DataReadLock lock(AsDataItem(optionsItem));
		auto data = const_array_cast<SharedStr>(optionsItem)->GetLockedDataRead();
		std::vector<char> zeroTerminatedCurrOption;
		for (const auto& value : data)
		{
			zeroTerminatedCurrOption.clear();
			zeroTerminatedCurrOption.reserve(value.size() + 1);
			zeroTerminatedCurrOption.insert(zeroTerminatedCurrOption.end(), value.begin(), value.end());
			zeroTerminatedCurrOption.emplace_back(0x00);
			result.AddString(begin_ptr(zeroTerminatedCurrOption));
		}
	}
	return result;
}

GDAL_ConfigurationOptionsFrame::GDAL_ConfigurationOptionsFrame(const CPLStringList& pszConfigurationOptionsArray)
{
	m_DefaultConfigurationOptions = CPLGetThreadLocalConfigOptions();
	CPLSetThreadLocalConfigOptions(pszConfigurationOptionsArray);
}

GDAL_ConfigurationOptionsFrame::~GDAL_ConfigurationOptionsFrame()
{
	CPLSetThreadLocalConfigOptions(m_DefaultConfigurationOptions);
}

auto GetUnitSizeInMetersFromAngularProjection(std::pair<CharPtr, Float64>& angular_unit) -> Float64
{
	if (stricmp(angular_unit.first, "degree")==0)
	{
		if (angular_unit.second > 0.017 && angular_unit.second < 0.018)
			// wierdly, the size of degree is given in radians an not the number of degrees per unit, which should be 1.0 in case of normal lat-long
			angular_unit.first = "radian";
		else
			return angular_unit.second *= (40000.0 / 360.0) * 1000.0;
	}
	if (stricmp(angular_unit.first, "radian")==0) {
		return angular_unit.second *= (40000.0 / (2.0 * std::numbers::pi_v<Float64>)) * 1000.0;
	}
	throwErrorF("GetUnitSizeInMetersFromAngularProjection", "unknown OGRSpatialReference unitName: '{}'", angular_unit.first);
}

auto GetUnitSizeInMetersFromLinearProjection(std::pair<CharPtr, Float64>& linear_unit) -> Float64
{
	if (!strcmp(linear_unit.first, "km"))
		return linear_unit.second *= 1000.0;
	if (!strcmp(linear_unit.first, "m") || strcmp(linear_unit.first, "meter")==0 || strcmp(linear_unit.first, "metre")==0)
		return linear_unit.second;
	throwErrorF("GetUnitSizeInMetersFromLinearProjection", "unknown OGRSpatialReference unitName: '{}'", linear_unit.first);
}

auto GetUnitSizeInMeters(const OGRSpatialReference* sr) -> Float64
{
	std::pair<CharPtr, Float64> linear_unit;
	std::pair<CharPtr, Float64> angular_unit;
	linear_unit.second = sr->GetLinearUnits(&linear_unit.first);
	angular_unit.second = sr->GetAngularUnits(&angular_unit.first);

	if (!strcmp(linear_unit.first, "unknown"))
		return GetUnitSizeInMetersFromAngularProjection(angular_unit);
	else
		return GetUnitSizeInMetersFromLinearProjection(linear_unit);
}

auto GetUnitSizeInMeters(const AbstrUnit* projectionBaseUnit) -> Float64
{
	assert(projectionBaseUnit);
	auto projStr = SharedStr(projectionBaseUnit->GetSpatialReference());
	if (projStr.empty())
		return 1.0;
	auto spOrErr = GetSpatialReferenceFromUserInput(projStr);
	if (spOrErr.second != OGRERR_NONE)
		return 1.0;
	auto result = GetUnitSizeInMeters(&spOrErr.first);
	return result;
}

auto GetAffineTransformationFromDataItem(const TreeItem* storageHolder) -> gdal_affine_crd_transformation
{
	gdal_affine_crd_transformation gdal_affine_transformation;

	if (!IsDataItem(storageHolder))
		return {};

	auto grid_adi = AsDataItem(storageHolder);
	auto affine_transformation = GetAffineTransformationFromGridDataItem(grid_adi, false);
	// Factor and Offset describe an axis-separable transformation only, and assert that in a Debug
	// build alone: a rotated grid was written with the defaults of those members in Release.
	if (!affine_transformation.IsAxisSeparable())
		throwErrorF("GDAL", "writing {}: a rotated or sheared grid georeference cannot be written yet", grid_adi->GetFullName().c_str());

	gdal_affine_transformation.x_offset = affine_transformation.Offset().X();
	gdal_affine_transformation.y_offset = affine_transformation.Offset().Y();
	gdal_affine_transformation.x_scale = affine_transformation.Factor().X();
	gdal_affine_transformation.y_scale = affine_transformation.Factor().Y();

	return gdal_affine_transformation;
}

auto GetOGRSpatialReferenceFromDataItems(const TreeItem* storageHolder) -> std::optional<OGRSpatialReference>
{
	if (IsDataItem(storageHolder))
	{
		auto adi = AsDataItem(storageHolder);
		auto wktString = GetWktProjectionFromValuesUnit(adi);

		if (wktString.empty())
		{
			// Ask the domain for its spatial reference directly. This used to take the
			// projection base's NAME-OR-METRIC and hand that to OGR's SetFromUserInput,
			// which only worked because a CRS unit's metric happened to BE its spatial
			// reference -- and it handed OGR a string containing a raw 0xFF byte whenever a
			// background layer was declared too. GetSpatialReference now walks delegation
			// and the projection chain itself (AbstrUnit::GetCrs), so it answers for a
			// chained gridset domain as well.
			// See doc/development/crs-metric-decoupling.md.
			const AbstrUnit* colDomain = adi->GetAbstrDomainUnit();
			auto srToken = colDomain->GetSpatialReference();
			if (srToken)
				wktString = SharedStr(srToken);
		}

		if (!wktString.empty())
		{
			auto srOrErr = GetSpatialReferenceFromUserInput(wktString);
			if (srOrErr.second == OGRERR_NONE)
				return srOrErr.first;
		}
	}

	for (auto subItem = storageHolder->WalkConstSubTree(nullptr); subItem; subItem = storageHolder->WalkConstSubTree(subItem))
	{
		if (not (IsDataItem(subItem) and subItem->IsStorable()))
			continue;

		auto subDI = AsDataItem(subItem);

		auto wktString = GetWktProjectionFromValuesUnit(subDI);

		if (wktString.empty())
			continue;
		auto srOrErr = GetSpatialReferenceFromUserInput(wktString);
		if (srOrErr.second == OGRERR_NONE)
			return srOrErr.first;
	}
	return {};
}

// The layer's geometry, found the way the rest of the write path finds it: by value composition.
// GeometrySubItem, and therefore GetMappingItem, look up the name 'geometry', but what makes a column
// the geometry is its composition (#1232). This is the rule that InitializeLayerFieldsMapping and
// SetFeatureDefnForOGRLayerFromLayerHolder already apply to the very same subtree.
static auto FindGeometryItemByValueComposition(const TreeItem* layerHolder) -> const TreeItem*
{
	if (!layerHolder)
		return nullptr;

	for (auto subItem = layerHolder->WalkConstSubTree(nullptr); subItem; subItem = layerHolder->WalkConstSubTree(subItem))
	{
		if (not (IsDataItem(subItem) and subItem->IsStorable()))
			continue;

		auto adi = AsDataItem(subItem);
		if (CheckVCAndVCIForGeometry(adi->GetValueComposition(), adi->GetAbstrValuesUnit()->GetValueType()->GetValueClassID()))
			return subItem;
	}
	return nullptr;
}

auto GetGeometryItemFromLayerHolder(const TreeItem* subItem) -> const TreeItem*
{
	// get mapping item from unit subitem
	const TreeItem* mapping_item = GetMappingItem(subItem);

	if (!mapping_item)
	{
		if (IsUnit(subItem))
		{
			auto adu = AsUnit(subItem);
			if (adu)
				mapping_item = GetMappingItem(adu);
		}
		else if (IsDataItem(subItem))
		{
			auto adi = AsDataItem(subItem);
			if (adi)
			{
				auto adu = adi->GetAbstrDomainUnit();
				mapping_item = GetMappingItem(adu);
			}
		}
	}
	if (mapping_item)
		if (auto geometry_item = GeometrySubItem(mapping_item))
			return geometry_item;

	// no subitem called 'geometry'; the geometry can still be there under another name (#1232)
	return FindGeometryItemByValueComposition(IsDataItem(subItem) ? AsDataItem(subItem)->GetAbstrDomainUnit() : subItem);
}

auto GetGeometryTypeFromLayerHolder(const TreeItem* subItem) -> OGRwkbGeometryType
{
	auto geot = OGRwkbGeometryType::wkbNone;

	// get geometry item
	auto geometry_item = GetGeometryItemFromLayerHolder(subItem);

	if (geometry_item)
	{
		auto adi = AsDataItem(geometry_item);
		auto vc = adi->GetValueComposition();
		auto vci = adi->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		geot = DmsType2OGRGeometryType(vc);
	}

	return geot;
}

const TreeItem* GetLayerHolderFromDataItem(const TreeItem* storageHolder, const TreeItem* subItem)
{
	MG_CHECK(storageHolder && subItem); // PRECONDITION
	assert(storageHolder->DoesContain(subItem)); // PRECONDITION

	const TreeItem* unitItem = subItem;
	while (unitItem && unitItem != storageHolder && not IsUnit(unitItem))
	{
		unitItem = unitItem->GetTreeParent().get();

		if (unitItem->GetCurrSourceItem() == unitItem->GetTreeParent().get()) // case of nested unit.
		{
			if (unitItem == storageHolder)
				break;
			unitItem = unitItem->GetTreeParent().get();
		}
	}
	assert(!unitItem || storageHolder->DoesContain(unitItem)); // INVARIANT ?
	if (!unitItem || !IsUnit(unitItem))
	{
		unitItem = subItem;
		if (subItem != storageHolder)
			unitItem = subItem->GetTreeParent().get();
	}
	assert(unitItem && storageHolder->DoesContain(unitItem)); // POSTCONDITION ?
	return unitItem;
}

#include <boost/algorithm/string.hpp>

auto FileExtensionToKnownGDALDriverShortName(std::string_view ext) -> const char*
{
	if (ext.size() == 3) // reduce the number of actually evaluated iffs.
	{
		if (boost::iequals(ext, "shp") || boost::iequals(ext, "dbf") || boost::iequals(ext, "shx"))
			return "ESRI Shapefile";

		else if (boost::iequals(ext, "csv"))
			return "CSV";

		else if (boost::iequals(ext, "gml") || boost::iequals(ext, "xml"))
			return "GML";

		else if (boost::iequals(ext, "gdb"))
			return "OpenFileGDB";

		else if (boost::iequals(ext, "tif"))
			return "GTiff";

		else if (boost::iequals(ext, "hdf") || boost::iequals(ext, "he2") || boost::iequals(ext, "he5"))
			return "HDF5";

		else if (boost::iequals(ext, "png"))
			return "PNG";

		else if (boost::iequals(ext, "jpg") || boost::iequals(ext, "jfi") || boost::iequals(ext, "jif"))
			return "JPEG";

		else if (boost::iequals(ext, "bmp"))
			return "BMP";
	}
	else
	{
		if (boost::iequals(ext, "gpkg"))
			return "GPKG";

		else if (boost::iequals(ext, "parquet")) // issue #1142: (Geo)Parquet write/read
			return "Parquet";

		else if (boost::iequals(ext, "arrow") || boost::iequals(ext, "feather")) // issue #1142: Arrow IPC / Feather
			return "Arrow";

		else if (boost::iequals(ext, "json") || boost::iequals(ext, "geojson"))
			return "GeoJSON";

		else if (boost::iequals(ext, "tiff"))
			return "GTiff";

		else if (boost::iequals(ext, "nc"))
			return "netCDF";

		else if (boost::iequals(ext, "h4") || boost::iequals(ext, "hdf4") || boost::iequals(ext, "h5") || boost::iequals(ext, "hdf5"))
			return "HDF5";

		else if (boost::iequals(ext, "png"))
			return "PNG";

		else if (boost::iequals(ext, "jpeg") || boost::iequals(ext, "jfif"))
			return "JPEG";

	}
	return {};
}

void TryRegisterVectorDriverFromKnownDriverShortName(std::string_view known_driver_shortname)
{
	assert(!gdalComponentImpl::gdalSection.try_lock()); // caller must already have locked this

	if (known_driver_shortname == "ESRI Shapefile")
		RegisterOGRShape();

	else if (known_driver_shortname == "GPKG")
		RegisterOGRGeoPackage();

#if GDAL_VERSION_NUM >= GDAL_COMPUTE_VERSION(3, 5, 0)
	else if (known_driver_shortname == "Parquet")
		RegisterOGRParquet();

	else if (known_driver_shortname == "Arrow")
		RegisterOGRArrow();
#endif

	else if (known_driver_shortname == "CSV")
		RegisterOGRCSV();

	else if (known_driver_shortname == "GML")
		RegisterOGRGML();
	
	else if (known_driver_shortname == "OSM")
		RegisterOGROSM();

	else if (known_driver_shortname == "MVT")
		RegisterOGRMVT();

	else if (known_driver_shortname == "OpenFileGDB")
		RegisterOGROpenFileGDB();

	else if (known_driver_shortname == "GeoJSON")
	{
		RegisterOGRGeoJSON();
		RegisterOGRGeoJSONSeq();
		RegisterOGRESRIJSON();
		RegisterOGRTopoJSON();
	}
}

void TryRegisterRasterDriverFromKnownDriverShortName(std::string_view known_driver_short_name)
{
	assert(!gdalComponentImpl::gdalSection.try_lock()); // caller must have locked this

	if (known_driver_short_name == "GTiff")
		GDALRegister_GTiff();

	if (known_driver_short_name == "COG")
		GDALRegister_COG();

	else if (known_driver_short_name == "netCDF")
		GDALRegister_netCDF();

	else if (known_driver_short_name == "HDF5")
	{
		GDALRegister_BAG();
		GDALRegister_HDF5();
		GDALRegister_HDF5Image();
	}
	else if (known_driver_short_name == "PNG")
		GDALRegister_PNG();

	else if (known_driver_short_name == "JPEG")
		GDALRegister_JPEG();

	else if (known_driver_short_name == "BMP")
		GDALRegister_BMP();

	else if (known_driver_short_name == "MBTiles")
		GDALRegister_MBTiles();
}

void gdalRegisterTrustedDriverFromKnownDriverShortName(std::string_view known_driver_short_name)
{
	TryRegisterVectorDriverFromKnownDriverShortName(known_driver_short_name);
	TryRegisterRasterDriverFromKnownDriverShortName(known_driver_short_name);
}

void GDALRegisterTrustedDriverFromKnownDriverShortName(std::string_view known_driver_short_name)
{
	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);
	if (known_driver_short_name.empty())
		return;

	leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);

	gdalRegisterTrustedDriverFromKnownDriverShortName(known_driver_short_name);
}

void GDALRegisterTrustedDriverFromFileExtension(std::string_view ext)
{
	auto known_driver_shortName = FileExtensionToKnownGDALDriverShortName(ext);
	if (!known_driver_shortName || !*known_driver_shortName)
		return;

	GDALRegisterTrustedDriverFromKnownDriverShortName(known_driver_shortName);
}

bool Gdal_DetermineIfDriverHasVectorOrRasterCapability(UInt32 gdalOpenFlags, GDALDriver* driver)
{
	if (gdalOpenFlags & GDAL_OF_RASTER)
	{
		if (GDALGetMetadataItem(driver, GDAL_DCAP_RASTER, nullptr) == nullptr) // this driver does not support raster
			return false;
	}
	else if (gdalOpenFlags & GDAL_OF_VECTOR)
	{
		if (GDALGetMetadataItem(driver, GDAL_DCAP_VECTOR, nullptr) == nullptr) // this driver does not support vector
			return false;
	}
	return true;
}

bool dmsAndDriverTypeAreCompatible(std::string_view target_type, std::string_view supported_types_sequence)
{
	return supported_types_sequence.contains(target_type);
}

bool Gdal_DriverSupportsDmsValueType(UInt32 gdalOpenFlags, ValueClassID dms_value_class_id, ValueComposition dms_value_composition, GDALDriver* driver)
{
	if (gdalOpenFlags & GDAL_OF_RASTER)
	{
		auto raster_driver_supported_value_types = std::string(driver->GetMetadataItem(GDAL_DMD_CREATIONDATATYPES));
		auto target_gdal_raster_type = gdalRasterDataType(dms_value_class_id, true);
		return dmsAndDriverTypeAreCompatible(GDALGetDataTypeName(target_gdal_raster_type), raster_driver_supported_value_types);
	}
	else if (gdalOpenFlags & GDAL_OF_VECTOR)
	{
		// A layer's geometry is not a field: the driver writes it as coordinates through its geometry
		// writer, so the driver's creation field types say nothing about whether it can be written.
		// Recognize the geometry by its value composition, which is what decides it everywhere else in
		// gdal_vect.cpp, and not by the column being named 'geometry' (#1232). A shapefile stores
		// coordinates as doubles whether the values type is fpoint or dpoint, and neither of those is
		// an OGR field type at all.
		if (CheckVCAndVCIForGeometry(dms_value_composition, dms_value_class_id))
			return true;

		auto driver_creation_field_data_types =  driver->GetMetadataItem(GDAL_DMD_CREATIONFIELDDATATYPES);
		if (!driver_creation_field_data_types)
			return false;

		auto vector_driver_supported_field_data_types = std::string(driver_creation_field_data_types);
		auto vector_driver_supported_field_data_subtypes = driver->GetMetadataItem(GDAL_DMD_CREATIONFIELDDATASUBTYPES) ? std::string(driver->GetMetadataItem(GDAL_DMD_CREATIONFIELDDATASUBTYPES)) : ""; //DmsType2OGRSubFieldType(dms_value_class_id);
		auto target_gdal_vector_type = DmsType2OGRFieldType(dms_value_class_id);
		auto target_gdal_vector_subtype = DmsType2OGRSubFieldType(dms_value_class_id);
		return dmsAndDriverTypeAreCompatible(OGR_GetFieldSubTypeName(target_gdal_vector_subtype), vector_driver_supported_field_data_subtypes) || dmsAndDriverTypeAreCompatible(OGR_GetFieldTypeName(target_gdal_vector_type), vector_driver_supported_field_data_types);
	}

	return true;
}

auto GetDriverShortNameFromDataSourceNameOrDriverArray(std::string_view data_source_name, const CPLStringList &driver_array) -> const char*
{
	auto ext = CPLGetExtension(data_source_name.data());
	auto driver_short_name = FileExtensionToKnownGDALDriverShortName(ext);
	GDALRegisterTrustedDriverFromFileExtension(ext);
	if (!driver_short_name || !*driver_short_name)
		driver_short_name = driver_array.size() ? driver_array[0] : ""; // secondary option, get from driverArray

	return driver_short_name;
}

bool DriverSupportsUpdate(std::string_view dataset_file_name, const CPLStringList driver_array)
{
	auto driver_short_name = GetDriverShortNameFromDataSourceNameOrDriverArray(dataset_file_name, driver_array);
	if (std::strcmp(driver_short_name, "MVT")==0)
		return false;

	// GML cannot be opened for update: Gdal_DoOpenStorage recreates a GML dataset on
	// every write-open, so incremental per-field writes would each start from an empty
	// file and only the last written field would survive.
	if (std::strcmp(driver_short_name, "GML") == 0)
		return false;

	return true;
}

GDALDatasetHandle Gdal_DoOpenStorage(const StorageMetaInfo& smi, dms_rw_mode rwMode, UInt32 gdalOpenFlags, bool continueWrite)
{
	assert(rwMode != dms_rw_mode::unspecified);
	if (rwMode == dms_rw_mode::read_write)
		rwMode = dms_rw_mode::write_only_all;

	const TreeItem* storageHolder = smi.StorageHolder();

	// GDAL's C API expects native paths (e.g. \\server\share on Windows), not the internal
	// file:// UNC encoding that ConvertDosFileName produces; convert back at the GDAL boundary. See issue #367.
	SharedStr data_source_name = ConvertDmsFileName(smi.StorageManager()->GetNameStr());

	const auto& gmi = dynamic_cast<const GdalMetaInfo&>(smi);

	// The option arrays come from configuration items: GetOptionArray reads them through a
	// DataReadLock, which takes interest at the per-item ItemRegister level. That must happen BEFORE
	// the GDALComponent section below, whose ordinal is higher (lock ceilings, doc/deadlocks.md);
	// read under it, the Debug checker refused every GDAL vector open (2026-09-05).
	auto option_array = GetOptionArray(gmi.m_OptionsItem);
	auto driver_array = GetOptionArray(gmi.m_DriverItem);
	auto configuration_option_array = GetOptionArray(gmi.m_ConfigurationOptions);

	if (!gmi.m_Options.empty())
		option_array.AddString(gmi.m_Options.c_str());

	if (!gmi.m_Driver.empty())
		driver_array.AddString(gmi.m_Driver.c_str());

	DMS_ENTERS(ord_level_type::GDALComponent, dms_exclusive_v);

	int nXSize = 0, nYSize = 0, nBands = 0;
	GDALDataType eType = GDT_Unknown;

	GDAL_ErrorFrame gdal_error_frame; // catches errors and properly throws
	GDAL_ConfigurationOptionsFrame config_frame(configuration_option_array);

	// #1328: when a geometry column carries the geoarrow.wkb extension type but not the Parquet
	// GEOMETRY logical type, as pyarrow and geopandas write it, the Parquet driver of GDAL 3.12 reads
	// every geometry of the layer on open to determine the layer's geometry type, and ignores the
	// geometry_types of the GeoParquet metadata. GeoDMS opens a dataset once per phase of a read, so
	// the scan would double the read time of such a file. GeoDMS can do without the layer type: CreateGeometryDataItemFromGdal takes the type of an undeclared geometry
	// from the first feature when GDAL reports it as unknown. A read-only vector open therefore
	// switches the scan off by default. Only the Parquet driver reads this option, so it is not tied
	// to the driver, which GDAL may also pick itself (a directory of parquet files, another
	// extension). The check runs inside config_frame, which also undoes the setting, so a value from
	// GDAL_ConfigurationOptions, a GDAL config option or the environment wins.
	constexpr CharPtr parquetComputeGeometryTypeOption = "OGR_PARQUET_COMPUTE_GEOMETRY_TYPE";
	if (rwMode == dms_rw_mode::read_only && !(gdalOpenFlags & GDAL_OF_RASTER) && !CPLGetConfigOption(parquetComputeGeometryTypeOption, nullptr))
		CPLSetThreadLocalConfigOption(parquetComputeGeometryTypeOption, "NO");

	auto valuesTypeID = ValueClassID::VT_Unknown;
	auto value_composition = ValueComposition::Unknown;
	if (IsDataItem(smi.CurrRI()))
	{
		valuesTypeID = smi.CurrRD()->GetAbstrValuesUnit()->GetValueType()->GetValueClassID();
		value_composition = smi.CurrRD()->GetValueComposition();
	}

	if (rwMode != dms_rw_mode::read_only && (gdalOpenFlags & GDAL_OF_RASTER) && IsDataItem(smi.CurrRI())) // not a container without a domain
	{
		auto domainUnit = AsDynamicUnit(smi.StorageHolder());
		if (domainUnit == nullptr)
		{
			auto gridData = AsDynamicDataItem(smi.CurrRD());
			if (gridData)
				domainUnit = gridData->GetAbstrDomainUnit();
		}
		if (!domainUnit || !domainUnit->UnifyDomain(smi.CurrRD()->GetAbstrDomainUnit()))
			throwErrorF("GDAL", "Cannot determine domain {}", data_source_name.c_str());

		if (domainUnit->GetNrDimensions() == 2)
		{
			CheckRasterHasCells(smi.CurrRI().get(), domainUnit, data_source_name.c_str());
			auto range = domainUnit->GetRangeAsIRect();
			auto size = Size(range);
			nXSize = size.Col();
			nYSize = size.Row();
			nBands = 1;

			eType = gdalRasterDataType(valuesTypeID);
			option_array.AddString("COMPRESS=LZW");
			option_array.AddString("BIGTIFF=IF_SAFER");
			option_array.AddString("TFW=YES");
			option_array.AddString("TILED=YES");
			option_array.AddString("BLOCKXSIZE=256");
			option_array.AddString("BLOCKYSIZE=256");
		}
	}

	auto ext = CPLGetExtension(data_source_name.c_str());
	if (!driver_array.empty()) // user specified list of drivers
	{
		auto n = driver_array.size();
		for (auto i = 0; i != n; ++i)
		{
			auto driver_short_name = driver_array[i];
			if (!driver_short_name || !*driver_short_name)
				throwErrorF("GDAL", "cannot register user specified gdal driver from GDAL_Driver array: {}", driver_array[i]);
			GDALRegisterTrustedDriverFromKnownDriverShortName(driver_short_name);
		}

	}
	else // try to register driver based on file extension and known file formats
	{
		GDALRegisterTrustedDriverFromFileExtension(ext);
		auto driver_short_name = FileExtensionToKnownGDALDriverShortName(ext);
		if (driver_short_name && *driver_short_name)
			driver_array.AddString(driver_short_name);
		else
			GDALRegisterAllDriversOnce(); // cannot open file based on trusted drivers; #1234: never bare GDALAllRegister on a worker thread
	}

	if (rwMode == dms_rw_mode::read_only)
	{
		// #1140: GeoDMS may write a private "<stem>.xml" metadata sidecar next to
		// an exported raster. That name collides with GDAL's ESRI-metadata
		// convention (GTiffDataset::LookForProjectionFromXML reads
		// CPLResetExtension(file,"xml")), so on open GDAL feeds the sidecar to its
		// restricted mini-XML parser (CPLParseXMLString). That parser only accepts
		// ASCII in element/attribute names and crashes ("Didn't find expected '='
		// for value of attribute") on the non-ASCII item names GeoDMS permits
		// (e.g. a Greek "<..._β_Size>") -- even though the sidecar is well-formed
		// UTF-8 XML and GDAL's parser is the non-conforming party.
		//
		// Enumerating each driver's required companion files would be brittle
		// (.shx/.dbf for .shp, world files .tfw/.bpw/..., .ovr, ...). Instead
		// reproduce GDAL's own directory scan and hand it that list with only the
		// one poison sidecar removed, so every legitimate companion stays visible.
		// papszSiblingFiles == nullptr means "GDAL, scan the directory yourself";
		// a non-null list is used verbatim, so omitting a file hides it.
		CPLStringList siblingFiles;
		CSLConstList siblingFilesArg = nullptr; // default: let GDAL scan (prior behavior)
#if defined(_MSC_VER)
		bool isRegularFile = std::filesystem::is_regular_file(std::filesystem::path(Utf8_2_wchar(data_source_name.c_str()).get()));
#else
		bool isRegularFile = std::filesystem::is_regular_file(std::filesystem::path(data_source_name.c_str()));
#endif
		if (isRegularFile) // a plain on-disk file; skip db/subdataset/vsi specs where readdir is meaningless
		{
			SharedStr dirName = SharedStr(CPLGetPath(data_source_name.c_str()));
			int readdirLimit = atoi(CPLGetConfigOption("GDAL_READDIR_LIMIT_ON_OPEN", "1000")); // match GDAL's own scan cap
			char** dirEntries = VSIReadDirEx(dirName.empty() ? "." : dirName.c_str(), readdirLimit);
			if (dirEntries)
			{
				SharedStr dsnXml = SharedStr(CPLResetExtension(data_source_name.c_str(), "xml")); // GDAL's sidecar candidate, written by GeoDMS and to be ignored on open as GDAL expects it to be ASCII-only and thus chokes on non-ASCII names.
				CharPtr dsnSidecar = CPLGetFilename(dsnXml.c_str()); // points into dsnXml; compared case-insensitively below
				for (char** it = dirEntries; *it; ++it)
					if (!EQUAL(*it, dsnSidecar)) // EQUAL: case-insensitive, also covers .XML / .Xml
						siblingFiles.AddString(*it);
				CSLDestroy(dirEntries);
				siblingFilesArg = siblingFiles.List(); // non-null: the dir always contains at least the file itself
			}
		}

		GDALDatasetHandle result = GDALDataset::FromHandle(
			GDALOpenEx(data_source_name.c_str()
				, GA_ReadOnly | gdalOpenFlags | GDAL_OF_VERBOSE_ERROR // rwMode == read_only here (see guard above)
				, driver_array
				, option_array
				, siblingFilesArg // #1140: GDAL's own dir listing minus our colliding "<stem>.xml" sidecar
			)
		);

		if (gdal_error_frame.HasError())
		{
			throwErrorF("GDAL", "cannot open dataset {} \n\t{}"
				, data_source_name.c_str()
				, gdal_error_frame.GetMsgAndReleaseError().c_str()
			);
		}
		if (result == nullptr)
			throwErrorF("GDAL", "Failed to open {} for reading", data_source_name.c_str());
		return result;
	}

	if (rwMode <= dms_rw_mode::read_write || rwMode == dms_rw_mode::unspecified)
		throwErrorF("GDAL", "Unsupported rwMode {} for {}", int(rwMode), data_source_name.c_str());

	auto path = SharedStr(CPLGetPath(data_source_name.c_str())); // some GDAL drivers cannot create when there is no folder present (ie GPKG)
	// path is UTF-8; std::filesystem::* (const char*) on MSVC interprets it as
	// the active code page. Build a wchar_t-typed path so non-ASCII directories
	// work. See #1101 for the same UTF-8/ANSI antipattern.
#if defined(_MSC_VER)
	auto fsPath = std::filesystem::path(Utf8_2_wchar(path.c_str()).get());
#else
	auto fsPath = std::filesystem::path(path.c_str());
#endif
	if (!std::filesystem::is_directory(fsPath) && !std::filesystem::create_directories(fsPath))
		throwErrorF("GDAL", "Unable to create directories: {}", path);

	auto driver_short_name = GetDriverShortNameFromDataSourceNameOrDriverArray(data_source_name.c_str(), driver_array);
	GDALRegisterTrustedDriverFromKnownDriverShortName(driver_short_name);
	GDALDriver* driver = nullptr;
	{
		leveled_critical_section::scoped_lock lock(gdalComponentImpl::gdalSection);
		driver = GetGDALDriverManager()->GetDriverByName(driver_short_name);
	}
	if (!driver)
		throwErrorF("GDAL", "Cannot find driver for {}", data_source_name);

	GDALDatasetHandle result = nullptr;

	if (!continueWrite || std::string_view(driver_short_name) == "GML" || (gdalOpenFlags & GDAL_OF_RASTER))
	{
#if defined(_MSC_VER)
		bool dataSourceExists = std::filesystem::exists(Utf8_2_wchar(data_source_name.c_str()).get());
#else
		bool dataSourceExists = std::filesystem::exists(data_source_name.c_str());
#endif
		// check for values unit support in driver, before an existing file is deleted (#1421); a vector geometry
		// passes by its value composition, whatever its name, and a raster named geometry is checked as any raster
		if (!Gdal_DriverSupportsDmsValueType(gdalOpenFlags, valuesTypeID, value_composition, driver))
		{
			SharedStr dms_value_type_token_str(smi.CurrRD()->GetAbstrValuesUnit()->GetValueType()->GetNameID()); // materialized (#1233 P2)
			if ((gdalOpenFlags & GDAL_OF_RASTER) && (valuesTypeID == ValueClassID::VT_Bool || valuesTypeID == ValueClassID::VT_UInt2 || valuesTypeID == ValueClassID::VT_UInt4))
				throwErrorF("GDAL", "driver {} does not support writing of values type {}; StorageType = \"tif\" writes grids of this type", driver_short_name, dms_value_type_token_str.c_str());
			throwErrorF("GDAL", "driver {} does not support writing of values type {}", driver_short_name, dms_value_type_token_str.c_str());
		}

		if (dataSourceExists)
			driver->Delete(data_source_name.c_str());
		gdal_error_frame.GetMsgAndReleaseError(); // start empty, release error in case of nonexistence.

		result = driver->Create(data_source_name.c_str(), nXSize, nYSize, nBands, eType, option_array);

		if (result && (gdalOpenFlags & GDAL_OF_RASTER)) // set projection if available
		{
			// spatial reference system
			auto spatial_reference_system = GetOGRSpatialReferenceFromDataItems(storageHolder);
			if (spatial_reference_system)
			{
				char* pszSRS_WKT = NULL;
				spatial_reference_system->exportToWkt(&pszSRS_WKT);
				result->SetProjection(pszSRS_WKT);
			}

			// affine transformation
			auto affine_transformation = GetAffineTransformationFromDataItem(storageHolder);
			result->SetGeoTransform(&affine_transformation.x_offset);
		}

		if (!result && !Gdal_DetermineIfDriverHasVectorOrRasterCapability(gdalOpenFlags, driver))
		{
			if (gdal_error_frame.HasError())
			{
				gdal_error_frame.GetMsgAndReleaseError();
			}

			if (gdalOpenFlags & GDAL_OF_VECTOR)
				throwErrorF("GDAL", "driver {} does not have vector capabilities did you use gdalwrite.vect instead of gdalwrite.grid?", driver_short_name);
			else
				throwErrorF("GDAL", "driver {} does not have raster capabilities did you use gdalwrite.grid instead of gdalwrite.vect?", driver_short_name);

		}

	}
	else
	{
		result = reinterpret_cast<GDALDataset*>(GDALOpenEx(data_source_name.c_str(), GDAL_OF_UPDATE | GDAL_OF_VERBOSE_ERROR | GDAL_OF_SHARED, driver_array, nullptr, nullptr));
	}

	if (gdal_error_frame.HasError())
	{
		throwErrorF("GDAL", "cannot open dataset {}\n {}"
			, data_source_name.c_str()
			, gdal_error_frame.GetMsgAndReleaseError().c_str()
		);
	}
	if (result == nullptr)
		throwErrorF("GDAL", "Failed to open {} for writing", data_source_name.c_str());

	return result;
}

// *****************************************************************************

CrdTransformation GetTransformation(gdal_transform gdalTr)
{
	//	Xp = padfTransform[0] + P*padfTransform[1] + L*padfTransform[2];   (P = col, L = row)
	//	Yp = padfTransform[3] + P*padfTransform[4] + L*padfTransform[5];

	if (gdalTr[2] == 0 && gdalTr[4] == 0)
		// axis-aligned georeference (the common case): build the historical level-c transform, byte-identical.
		return CrdTransformation(
			shp2dms_order(gdalTr[0], gdalTr[3]),
			shp2dms_order(gdalTr[1], gdalTr[5])
		);

	// rotated georeference: full 2x3 affine (level d), [a b c; d e f] with out.first = a*in.first +
	// b*in.second + c and out.second = d*in.first + e*in.second + f. Which of P (col) and L (row) is
	// in.first follows the point order of the build, as shp2dms_order does in the branch above. The
	// row/col matrix used to be applied in the default col/row build too, which transposed every
	// rotated georeference and did not even reduce to the axis-aligned branch at zero rotation.
#if defined(DMS_POINT_ROWCOL)
	// in.first = L (row), in.second = P (col); out.first = Yworld, out.second = Xworld
	return CrdTransformation::Affine2x3({ gdalTr[5], gdalTr[4], gdalTr[3],  gdalTr[2], gdalTr[1], gdalTr[0] });
#else
	// in.first = P (col), in.second = L (row); out.first = Xworld, out.second = Yworld
	return CrdTransformation::Affine2x3({ gdalTr[1], gdalTr[2], gdalTr[0],  gdalTr[4], gdalTr[5], gdalTr[3] });
#endif
}

