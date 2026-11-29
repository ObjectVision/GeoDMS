// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#include "RtcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif

// Restricted mode (#1356); what it is and where it is checked is in utl/RestrictedMode.h.

#include "utl/RestrictedMode.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/StrFormat.h"
#include "xct/DmsException.h"

#include <cwchar>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace {
	namespace fs = std::filesystem;

	CharPtr RESTRICTED_MODE_VAR = "GEODMS_RestrictedMode";

	bool IsSwitchedOn(const SharedStr& value)
	{
		CharPtr v = value.c_str();
		while (*v == ' ')
			++v;
		if (!*v)
			return false;
		for (CharPtr off : { "0", "false", "no", "off" })
			if (!stricmp(v, off))
				return false;
		return true;
	}

	struct RestrictedModeState
	{
		bool      isOn = false;
		SharedStr exportDir;
	};

	// read once, at the first question, and kept for the life of the process
	const RestrictedModeState& State()
	{
		static const RestrictedModeState s_State = []()
			{
				RestrictedModeState state;
				SharedStr value;
				state.isOn = PlatformInfo::GetEnv(RESTRICTED_MODE_VAR, value) && IsSwitchedOn(value);
				SharedStr exportDir;
				if (state.isOn && PlatformInfo::GetEnvString("directories", "ExportDir", exportDir) && !exportDir.empty())
					state.exportDir = ConvertDosFileName(exportDir);
				return state;
			}();
		return s_State;
	}

	thread_local UInt32 t_CallerChosenPathCount = 0;

	fs::path AsPath(CharPtr utf8)
	{
		return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8)));
	}

	// absolute, with '.' and '..' removed, and with the links in the part that exists resolved
	fs::path Normalised(CharPtr utf8)
	{
		std::error_code ec;
		fs::path path = AsPath(utf8);
		fs::path absolute = fs::absolute(path, ec);
		if (ec)
			absolute = path;
		fs::path canonical = fs::weakly_canonical(absolute, ec);
		if (ec)
			canonical = absolute;
		return canonical.lexically_normal();
	}

	bool SameComponent(const fs::path& a, const fs::path& b)
	{
#if defined(_WIN32)
		return _wcsicmp(a.c_str(), b.c_str()) == 0;
#else
		return a.native() == b.native();
#endif
	}

	bool IsWithin(const fs::path& target, const fs::path& folder)
	{
		auto t = target.begin();
		for (const auto& part : folder)
		{
			if (part.empty()) // what a separator at the end leaves
				continue;
			if (t == target.end() || !SameComponent(*t, part))
				return false;
			++t;
		}
		return true;
	}

	bool IsInAllowedFolder(WeakStr fileOrDirName)
	{
		if (fileOrDirName.empty())
			return false;
		fs::path target = Normalised(ConvertDosFileName(fileOrDirName).c_str());
		if (IsWithin(target, Normalised(GetLocalDataDir().c_str())))
			return true;
		const auto& exportDir = State().exportDir;
		return !exportDir.empty() && IsWithin(target, Normalised(exportDir.c_str()));
	}
}

bool IsRestrictedMode()
{
	return State().isOn;
}

SharedStr RestrictedMode_GetExportDir()
{
	return State().exportDir;
}

SharedStr RestrictedMode_WhyNotWritable(WeakStr fileOrDirName)
{
	if (!IsRestrictedMode() || t_CallerChosenPathCount)
		return {};
	if (IsInAllowedFolder(fileOrDirName))
		return {};
	const auto& exportDir = State().exportDir;
	if (exportDir.empty())
		return mySSPrintF("In restricted mode, set by the environment variable {} of this process, a configuration writes only in the LocalData folder '{}'; no export folder was named (GEODMS_directories_ExportDir)."
		,	RESTRICTED_MODE_VAR, GetLocalDataDir());
	return mySSPrintF("In restricted mode, set by the environment variable {} of this process, a configuration writes only in the LocalData folder '{}' and in the export folder '{}'."
	,	RESTRICTED_MODE_VAR, GetLocalDataDir(), exportDir);
}

void RestrictedMode_CheckWrite(WeakStr fileOrDirName, CharPtr what)
{
	auto whyNot = RestrictedMode_WhyNotWritable(fileOrDirName);
	if (!whyNot.empty())
		DmsException::throwMsgF("Restricted mode: GeoDMS may not {} '{}'.\n{}", what, fileOrDirName, whyNot);
}

void RestrictedMode_CheckExec(CharPtr moduleName, CharPtr cmdLine)
{
	if (!IsRestrictedMode())
		return;
	DmsException::throwMsgF("Restricted mode: exec_ec and the other operators that run a command line are switched off, so '{}{}{}' was not run.\n"
		"Restricted mode was set by the environment variable {} of this process."
	,	moduleName ? moduleName : "", (moduleName && cmdLine && *cmdLine) ? " " : "", cmdLine ? cmdLine : ""
	,	RESTRICTED_MODE_VAR);
}

RestrictedMode_CallerChosenPath::RestrictedMode_CallerChosenPath()
{
	++t_CallerChosenPathCount;
}

RestrictedMode_CallerChosenPath::~RestrictedMode_CallerChosenPath()
{
	--t_CallerChosenPathCount;
}
