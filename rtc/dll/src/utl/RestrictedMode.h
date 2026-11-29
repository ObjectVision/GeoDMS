// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  Restricted mode (#1356): a process in which a configuration can run no command line and can
 *  write only in two folders, the LocalData folder of the process (GetLocalDataDir) and an export
 *  folder. It is meant for a process that runs a configuration on behalf of someone who may not
 *  run commands on the machine, such as the GeoDMS MCP server (python/mcp), which switches it on
 *  in every GeoDmsRun it starts.
 *
 *  Whoever starts the process switches it on, through its environment, and nothing else can:
 *    GEODMS_RestrictedMode=1               switches it on (any value but 0, false, no or off);
 *    GEODMS_directories_ExportDir=<folder> names the export folder; without it, only the
 *                                          LocalData folder can be written.
 *  The registry and the configuration cannot switch it on or off, and the state is read once,
 *  at the first question, and kept for the life of the process.
 *
 *  Under it:
 *    - ExecuteChildProcess refuses, so exec_ec and the other operators that run a command line fail;
 *    - a storage is written only when its name lies in one of the two folders (OpenForWrite, and
 *      TreeItem::CommitDataChanges before the item is calculated);
 *    - GetWritePermission, which the engine asks before it writes a file of its own, and the
 *      operator makeDir refuse a path outside them.
 *  A path is compared after it is made absolute and normalised, with the links in the part that
 *  exists resolved (std::filesystem::weakly_canonical), so '..' and a junction cannot lead out of
 *  a folder; on Windows the comparison ignores case.
 */

#if !defined(__UTL_RESTRICTEDMODE_H)
#define __UTL_RESTRICTEDMODE_H

#include "RtcBase.h"
#include "ptr/SharedStr.h"

RTC_CALL bool      IsRestrictedMode();
RTC_CALL SharedStr RestrictedMode_GetExportDir(); // as given, with forward slashes; empty when no export folder was named

// Empty when the process is not in restricted mode or fileOrDirName lies in an allowed folder;
// otherwise a sentence that says which folders may be written, to append to a message.
RTC_CALL SharedStr RestrictedMode_WhyNotWritable(WeakStr fileOrDirName);

// Throw, in restricted mode, when fileOrDirName lies outside the allowed folders; what says what
// the engine was about to do, as in "write the file" or "make the folder".
RTC_CALL void RestrictedMode_CheckWrite(WeakStr fileOrDirName, CharPtr what);

// Throw, in restricted mode, for any command line.
RTC_CALL void RestrictedMode_CheckExec(CharPtr moduleName, CharPtr cmdLine);

// A file that whoever started the process names, such as GeoDmsRun's /L log, is written where
// they chose; restricted mode is about what a configuration writes. While an object of this
// type lives, the write checks on its thread pass.
struct RestrictedMode_CallerChosenPath
{
	RTC_CALL  RestrictedMode_CallerChosenPath();
	RTC_CALL ~RestrictedMode_CallerChosenPath();
	RestrictedMode_CallerChosenPath(const RestrictedMode_CallerChosenPath&) = delete;
	void operator =(const RestrictedMode_CallerChosenPath&) = delete;
};

#endif // __UTL_RESTRICTEDMODE_H
