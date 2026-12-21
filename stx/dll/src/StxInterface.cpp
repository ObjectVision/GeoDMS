// Copyright (C) 1998-2023 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "StxPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "StxInterface.h"
#include "TicInterface.h"

#include "act/UpdateMark.h"
#include "dbg/DebugContext.h"
#include "dbg/DmsCatch.h"
#include "geom/PointOrder.h"
#include "vt/iterrangefuncs.h"
#include "ser/FileStreamBuff.h"
#include "utl/Encodes.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/splitPath.h"
#include "utl/StringFunc.h"
#include "Xml/XmlTreeParser.h"

#include "stg/AbstrStorageManager.h"
#include "AbstrCalculator.h"
#include "SessionData.h"
#include "TreeItem.h"
#include "TreeItemProps.h"

#include "ConfigProd.h"
#include "ConfigFileName.h"

namespace {
	StaticLateTokenID s_DesktopRootID_OBSOLETE("DesktopRoot");
	StaticLateTokenID s_DesktopRootID("Desktops");
}

SYNTAX_CALL void DMS_CONV DMS_Stx_Load()
{
	DMS_Tic_Load();
}

// *****************************************************************************
// Function/Procedure:DMS_CreateTreeFromConfiguration
// Description:       parse a config file and built sheet tree.
// Parameters:        
//     CharPtr p_pSourcefile: 
// Returns:           TreeItem*: root of the tree
// *****************************************************************************

static UInt32 s_LoadNumber = 0;

SYNTAX_CALL TreeItem* CreateTreeFromConfiguration(CharPtr sourceFilename)
{
	assert(IsMetaThread());

	SharedMutableTreeItem res; // owns the config root until SessionData::Open takes over
	try {
		CDebugContextHandle debugContext("DMS_CreateTreeFromConfiguration", sourceFilename, false);

		SharedStr sourceFileNameStr(sourceFilename MG_DEBUG_ALLOCATOR_SRC("CreateTreeFromConfiguration"));
		sourceFileNameStr = ConvertDosFileName(sourceFileNameStr);

		// A relative name is relative to the current folder. It is made absolute here, because
		// AppendTreeFromConfiguration puts the load folder in front of the name once more, which for a
		// relative folder part such as sub/cfg.dms would read sub/sub/cfg.dms (#1407).
		// MakeAbsolutePath leaves an absolute name as it is.
		if (!sourceFileNameStr.empty())
		{
			CharPtr name = sourceFileNameStr.c_str();
			while (name[0] == '.' && name[1] == '/')
				name += 2;
			sourceFileNameStr = MakeAbsolutePath(name);
		}

		SharedStr configLoadDir = splitFullPath(sourceFileNameStr.begin());
		CharPtr fileName = sourceFileNameStr.c_str();
		if (configLoadDir.ssize()) fileName += (configLoadDir.ssize() + 1);

		auto currSession = SessionData::Create(configLoadDir.c_str(), getFileNameBase(fileName).c_str());

		ConfigurationFilenameContainer filenameContainer(configLoadDir, ++s_LoadNumber);
		{
			StaticMtIncrementalLock<TreeItem::s_NotifyChangeLockCount> dontNotify;
			StaticStIncrementalLock<TreeItem::s_ConfigReadLockCount  > dontCommit;

			MG_LOCKER_NO_UPDATEMETAINFO

				UpdateMarker::ChangeSourceLock changeAtZeroTime(UpdateMarker::tsBereshit, "CreateTreeFromConfigFile");

#if defined(MG_DEBUG_INTERESTSOURCE)
			DemandManagement::IncInterestDetector incInterestLock("DMS_CreateTreeFromConfiguration()");
#endif // MG_DEBUG_INTERESTSOURCE
			res = AppendTreeFromConfiguration(fileName, nullptr, false);

			// WP4.5: auto-import the standard prelude (typed replacements for retired
			// RewriteExpr.lsp rules) as a hidden endogenous 'prelude' container under the
			// config root. Call-head resolution falls back to it as the implicit
			// outermost namespace (FindPreludeFunction in tic/AbstrCalculator.cpp) -- a
			// root 'using' cannot point at its own descendant (circularity check) -- so
			// user definitions shadow prelude names by the normal nearest-scope rules.
			if (res)
			{
				static TokenID t_Prelude = GetTokenID_mt("prelude"); // _mt: run time, workers may be registering tokens
				SharedStr preludePath = DelimitedConcat(GetExeDir().c_str(), "prelude.dms");
				// raw child scan: the updating GetConstSubTreeItemByID would call
				// UpdateMetaInfo, forbidden inside this MG_LOCKER_NO_UPDATEMETAINFO scope
				bool rootHasPreludeChild = false;
				for (const TreeItem* c = res->_GetFirstSubItem(); c; c = c->GetNextItem())
					if (c->GetNameID() == t_Prelude)
					{
						rootHasPreludeChild = true;
						break;
					}
				if (IsFileOrDirAccessible(preludePath) && !rootHasPreludeChild)
				{
					auto preludeContainer = res->CreateItem(t_Prelude);
					AppendTreeFromConfiguration(preludePath.c_str(), preludeContainer.get(), false);
					preludeContainer->SetIsHidden(true);
					preludeContainer->SetTSF(TSF_IsEndogenous); // never saved back into user configs
				}
			}
		}
		currSession->Open(res.get()); // SessionData::m_ConfigRoot now owns it
		auto fts = UpdateMarker::GetFreshTS(MG_DEBUG_TS_SOURCE_CODE("CreateTreeFromConfiguration"));
		dms_assert(fts > UpdateMarker::tsBereshit);
		return res.get(); // safe: SessionData holds the owning ref after Open
	}
	catch (...)
	{
		if (res)
			res->EnableAutoDelete();
		throw;
	}
	return nullptr;
}


SYNTAX_CALL TreeItem* DMS_CONV DMS_CreateTreeFromConfiguration(CharPtr sourceFilename)
{
	DMS_CALL_BEGIN
		return CreateTreeFromConfiguration(sourceFilename);
	DMS_CALL_END
	return nullptr;
}

SYNTAX_CALL TreeItem* DMS_CONV DMS_CreateTreeFromString(CharPtr configString)
{
	DMS_CALL_BEGIN

		TreeItem* res = nullptr;
		CDebugContextHandle debugContext("DMS_CreateTreeFromString", configString, false);

		SessionData::Create(GetCurrentDir().c_str(), "" );
		ConfigurationFilenameContainer filenameContainer(SharedStr(), ++s_LoadNumber);
		{
			StaticMtIncrementalLock<TreeItem::s_NotifyChangeLockCount> dontNotify;
			StaticStIncrementalLock<TreeItem::s_ConfigReadLockCount  > dontCommit;

			MG_LOCKER_NO_UPDATEMETAINFO

			UpdateMarker::ChangeSourceLock changeAtZeroTime(UpdateMarker::tsBereshit, "CreateTreeFromString");
#if defined(MG_DEBUG_INTERESTSOURCE)
			DemandManagement::IncInterestDetector incInterestLock("DMS_CreateTreeFromString()");
#endif // MG_DEBUG_INTERESTSOURCE

			ConfigProd cp(nullptr, false);
			res = cp.ParseString(configString);
		}
		SessionData::Curr()->Open(res);

		return res;

	DMS_CALL_END
	return 0;
}


// *****************************************************************************
// Function/Procedure:AppendTreeFromConfiguration
// Description:       parse a config file and build tree.
// Returns:           TreeItem*: root of the tree
// *****************************************************************************

bool TryAppendTreeFromConfiguration(CharPtr dektopRootFolderName, CharPtr desktopRootFile, TreeItem* context)
{
	SharedStr desktopRootFileNameStr = 
		DelimitedConcat(
			dektopRootFolderName
		,	desktopRootFile
		);

	if (!IsFileOrDirAccessible(desktopRootFileNameStr))
		return false;
	AppendTreeFromConfiguration(desktopRootFile, context, false);
	return true;
}
#include "stg/MemoryMappedDataStorageManager.h"

TreeItem* AppendTreeFromDictionary(CharPtr sourceFileName, TreeItem* context /*can be NULL*/)
{
	auto configLoadDir = splitFullPath(sourceFileName);
	try {
		ConfigurationFilenameContainer filenameContainer(configLoadDir, ++s_LoadNumber);
		context = AppendTreeFromConfiguration(sourceFileName, context, true).get(); // appended under context, which owns it
	}
	catch (...)
	{
		context->CatchFail(FailType::MetaInfo);
	}
	return context;
}

struct InitAppendFuncPtr
{
	InitAppendFuncPtr()
	{
		s_AppendTreeFromConfigurationPtr = AppendTreeFromDictionary;
	}
	~InitAppendFuncPtr()
	{
		s_AppendTreeFromConfigurationPtr = nullptr; // bye bye
	}
};

static InitAppendFuncPtr s_SetCallbackfunc;


SharedMutableTreeItem AppendTreeFromConfiguration(CharPtr sourceFileName, TreeItem* context /*can be NULL*/, bool rootIsFirstItem)
{
	SharedMutableTreeItem result; // owns the (root) item past the parser's local cp/xmlParse lifetime

	MG_PRECONDITION(sourceFileName);
	CDebugContextHandle debugContext("AppendTreeFromConfiguration", sourceFileName, false);

	SharedStr sourceFileNameStr(sourceFileName MG_DEBUG_ALLOCATOR_SRC("AppendTreeFromConfiguration"));
	sourceFileNameStr = ConvertDosFileName(sourceFileNameStr);

 	SharedStr sourcePathNameStr = AbstrStorageManager::Expand(
		ConfigurationFilenameLock::GetConfigDir().c_str(),
		sourceFileNameStr.c_str()
	);

	sourcePathNameStr = AbstrStorageManager::GetFullStorageName(
		ConfigurationFilenameLock::GetCurrentDirNameFromConfigLoadDir(),
		sourcePathNameStr.c_str()
	);

	CharPtr sourcePathName = sourcePathNameStr.c_str();
	SharedStr relPath = getFileNameBase(sourcePathName);

	ConfigurationFilenameLock reserveThisName(sourcePathNameStr, relPath);
	SharedStr sourcePathNameStrFromCurrent = DelimitedConcat(ConfigurationFilenameContainer::GetConfigLoadDirFromCurrentDir().c_str(), sourcePathName);
	if (!IsFileOrDirAccessible(sourcePathNameStrFromCurrent))
		throwErrorF("File Open", "Cannot open configuration file '{}'.{}{}\nCWD: {}{}"
			, sourcePathName
			// name the file that was looked for as well when it differs, so that a wrong folder shows (#1407)
			, strcmp(sourcePathName, sourcePathNameStrFromCurrent.c_str()) ? "\nLooked for: " : ""
			, strcmp(sourcePathName, sourcePathNameStrFromCurrent.c_str()) ? sourcePathNameStrFromCurrent.c_str() : ""
			, GetCurrentDir().c_str()
			, context ? "\nNote that #include statements are relative to the subdir that accompanies the referent" : "");

	// read last changed time in the context of an open file to prevent getting the wrong info.
	reserveThisName.GetFileRef()->m_ReadFdt = GetFileOrDirDateTime(sourcePathNameStrFromCurrent);

	// read the actual file contents
	if (!stricmp(getFileNameExtension(sourcePathName), "xml"))
	{
		FileInpStreamBuff streamBuff(sourcePathNameStrFromCurrent, true);
		XmlTreeParser xmlParse(&streamBuff);
		result =  xmlParse.ReadTree(context, rootIsFirstItem);
	}
	else
	{
		ConfigProd cp(context, rootIsFirstItem);
		result = make_shared_tree(cp.ParseFile(sourcePathNameStrFromCurrent.c_str()), existing_obj{});

	}

	if (!result)
		return {};

	configStorePropDefPtr->SetValue(result.get(), GetTokenID_mt(sourceFileName));
	if (context == nullptr) // did we process the root?
	{
		// Append DesktopRoot
		if (!result->GetSubTreeItemByID(s_DesktopRootID))
		if (!result->GetSubTreeItemByID(s_DesktopRootID_OBSOLETE))
		{
			SharedStr desktopRootFolderNameStr = 
				DelimitedConcat(
					ConfigurationFilenameContainer::GetConfigLoadDirFromCurrentDir().c_str()
				,	ConfigurationFilenameLock::GetCurrentDirNameFromConfigLoadDir()
				);

			if (TryAppendTreeFromConfiguration( desktopRootFolderNameStr.c_str(),  "Desktops.dms", result.get()))
				TryAppendTreeFromConfiguration( desktopRootFolderNameStr.c_str(),  "DesktopTemplates.dms", result.get());
			else
				TryAppendTreeFromConfiguration( desktopRootFolderNameStr.c_str(),  "DesktopRoot.dms", result.get());
		}
	}

	return result;
}

// *****************************************************************************
// ProcessADMS en ProcessPostData
// *****************************************************************************

#include "dbg/debug.h"
#include "mci/AbstrValue.h"

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "DataLocks.h"
#include "TreeItemContextHandle.h"

#include "act/TriggerOperator.h"

#include <vector>

SharedStr ProcessADMS(const TreeItem* context, CharPtr url)
{
	SharedStr localUrl = SharedStr(url);
	auto cmfh = std::make_shared<ConstMappedFileHandle>(localUrl, true, false);
	auto fileView = ConstFileViewHandle(cmfh, 0, -1, -1);
	fileView.MapView();

	CharPtr fileCurr = fileView.DataBegin(), fileEnd = fileView.DataEnd();

	// Appending to a SharedStr copies all of it, so the page is built in a buffer that grows and is copied once.
	std::vector<char> page;
	page.reserve(fileEnd - fileCurr);
	while (true) {
		CharPtr markerPos = Search(CharPtrRange(fileCurr, fileEnd), "<%"); // TODO: Parse Expr instead of Search
		page.insert(page.end(), fileCurr, markerPos);
		if (markerPos == fileEnd)
			return SharedStr(CharPtrRange(page.data(), page.data() + page.size()));
		markerPos += 2;
		fileCurr = Search(CharPtrRange(markerPos, fileEnd), "%>");
		if (fileCurr == fileEnd)
			throwErrorD("DMS_ProcessADMS", "unbalanced script markers");

		SharedStr evalRes = AbstrCalculator::EvaluateExpr(const_cast<TreeItem*>(context), CharPtrRange(markerPos, fileCurr), CalcRole::Other, 1);
		if (!evalRes.IsDefined())
			evalRes = UNDEFINED_VALUE_STRING;
		auto evalText = evalRes.AsRange();
		page.insert(page.end(), evalText.begin(), evalText.end());

		fileCurr += 2;
	}
	return {};
}

IStringHandle DMS_ProcessADMS(const TreeItem* context, CharPtr url)
{
	DMS_CALL_BEGIN

		SuspendTrigger::FencedBlocker blockSuspendCheck("DMS_ProcessADMS");  // DEBUG, HELPS?
		StaticMtIncrementalLock<TreeItem::s_NotifyChangeLockCount> dontNotify;

		auto result = ProcessADMS(context, url);
		return IString::Create(result.c_str());

	DMS_CALL_END
	return nullptr;
}

void ProcessNameValue(TreeItem* context, WeakStr name, WeakStr value)
{
	DBG_START(name.c_str(), value.c_str(), true);

	SharedStr decodedName = UrlDecode(name);
	TreeItem* ti = context->GetItem(name);
	if (!ti)
	{
		DBG_TRACE(("Item not found"))
		return;
	}
	AbstrDataItem* adi = AsDataItem(ti);
	if (!adi || !adi->HasVoidDomainGuarantee())
		ti->throwItemError("Can only set values to parameters");

	SharedStr decodedValue = UrlDecode(value);
	DataWriteLock dwl(adi, dms_rw_mode::write_only_mustzero);

	auto av = dwl->CreateAbstrValue();

	av->AssignFromCharPtrs(decodedValue.begin(), decodedValue.send());
	dwl->SetAbstrValue(0, *av);
	dwl.Commit();
}

bool DMS_ProcessPostData(TreeItem* context, CharPtr postData, UInt32 dataSize)
{
	DMS_CALL_BEGIN

		DBG_START("DMS_ProcessPostData", postData, true);
		TreeItemContextHandle checkPtr(context, "DMS_ProcessPostData");

		assert( (StrLen(postData) + 1) == dataSize );
#if defined(_MSC_VER)
		if (_strnicmp(postData, "DMSPOST=",8))
#else
		if (strncasecmp(postData, "DMSPOST=",8))
#endif
			return false;

		MemoInpStreamBuff inpBuff(postData, postData+dataSize);
		FormattedInpStream inpStream(&inpBuff);
		while (!inpBuff.AtEnd())
		{
			CharPtr firstNameChar = postData + inpBuff.CurrPos()-1;
			while (!inpBuff .AtEnd() && inpStream.NextChar() != '=')
				inpStream.ReadChar();
			SharedStr name(CharPtrRange(firstNameChar, postData + inpBuff.CurrPos()-1));
			if (inpBuff.AtEnd())
				context->throwItemError("Unexpected token:"+name);

			inpStream >> "=";

			CharPtr firstValueChar = postData + inpBuff.CurrPos()-1;
			while (!inpBuff.AtEnd() && inpStream.NextChar() != '&')
				inpStream.ReadChar();
			SharedStr value(CharPtrRange(firstValueChar, postData + inpBuff.CurrPos()-1));

			ProcessNameValue(context, name, value);

			if (!inpBuff.AtEnd())
				inpStream >> "&";
		}
		return true;

	DMS_CALL_END
	return false;
}
