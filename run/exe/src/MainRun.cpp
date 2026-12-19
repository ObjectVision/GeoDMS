// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

// GeoDmsRun: the command-line runner -- loads a configuration and updates
// the requested items, with logging and test-script support.

//#include "ShvDllInterface.h"
#include "ClcInterface.h"
#include "GeoInterface.h"
#include "TicInterface.h"
#include "StxInterface.h"
#include "RtcInterface.h"
#include "StgBase.h"

#include "dbg/debug.h"
#include "dbg/DebugLog.h"
#include "dbg/DmsCatch.h"
#include "ptr/AutoDeletePtr.h"
#include "utl/Encodes.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/Registry.h"
#include "utl/scoped_exit.h"
#include "utl/splitPath.h"
#include "utl/RestrictedMode.h"
#include "act/MainThread.h" // SetMainThreadID
#include "xct/DmsException.h"

#include "AbstrDataItem.h"
#include "AbstrDataObject.h"
#include "AbstrUnit.h"
#include "DataLocks.h"
#include "Explain.h"
#include "OperationContext.h"
#include "ser/MoreStreamBuff.h"
#include "xml/XMLOut.h"

#include <iostream>
#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

// #1303: while main2 runs, the log lines are delivered by a thread of Rtc (DBG_SetMsgDeliveryOffMainThread),
// so std::cout and std::cerr have two writers: that thread, in logMsg, and the main thread, with the
// lines of this file. Each writes its lines whole under this section, so that a log line cannot land
// inside another line. It is held to compose and write a line, never across a computation.
static std::mutex s_ConsoleSection;

#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#include <cstdlib>
#include <cstdio>

// Headless-run assertion handling. By default a failed Debug assert (or abort()) pops a modal
// Retry/Ignore/"abort() has been called" dialog, which silently stalls any automated/headless run
// (unit suite, /T script driver) forever. This hook routes the CRT assert/error text to stderr (where
// the run log captures it via 2>&1) and terminates the process, so the driver continues with the next
// test and the failure is visible in the log instead of blocking on a dialog. Installed ONLY when no
// debugger is attached -- when running under cdb/VS, IsDebuggerPresent() is true and we keep the normal
// break-into-debugger behaviour so the assertion's stack can be inspected.
static int DmsHeadlessCrtReportHook(int reportType, char* message, int* returnValue)
{
	if (returnValue)
		*returnValue = 0;
	if (reportType == _CRT_WARN)
		return FALSE; // continue default processing (RtcStreamLock routes _CRT_WARN to stderr when headless); warnings don't dialog
	if (message)
		std::fputs(message, stderr);
	std::fflush(stderr);
	std::fflush(stdout);
	DMS_Terminate(); // the static destruction that ExitProcess still runs skips its leak reports and checks (#1439)
	_exit(3); // 3 == abort-like; ends THIS process so an automated driver proceeds to the next test
	return TRUE; // unreached
}

static void InstallHeadlessAssertHandlerIfNoDebugger()
{
	if (IsDebuggerPresent())
		return; // keep modal break-into-debugger when a debugger is attached
	_CrtSetReportHook(DmsHeadlessCrtReportHook);
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT); // no abort() message box / Watson
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // no critical-error / GPF dialogs
}
#endif

// ============== Main

enum class itemCmd { commit, statistics, histogram, valueinfo };

// Headless counterpart of the GUI's Value Info page (#612): render the same explanation for one
// element of a data item, so that what that page says about a value -- in particular why it has no
// value -- can be inspected, logged and diffed without starting the GUI.
static void DumpValueInfo(std::ostream& out, const TreeItem* item, SizeT index)
{
	const AbstrDataItem* studyObject = AsDynamicDataItem(item);
	if (!studyObject)
	{
		std::lock_guard lock(s_ConsoleSection);
		out << "@valueinfo: " << item->GetFullName().c_str() << " is not a data item" << std::endl;
		return;
	}

	auto context = Explain::CreateContext();

	// AttrValueToXML returns not-done only when the suspend trigger interrupted it; the GUI and the
	// Python bindings then render the page again. Here main1 holds a SuspendTrigger::FencedBlocker
	// for the whole run, so the trigger never fires and the page completes in one call, waiting for
	// its suppliers (#1411).
	VectorOutStreamBuff outStreamBuff;
	bool done;
	{
		OutStream_HTM xmlOut(&outStreamBuff, "html", nullptr); // closes its elements when it goes
		done = Explain::AttrValueToXML(context.get(), studyObject, &xmlOut, index, "", true);
	}
	MG_CHECK(done);
	ProcessMainThreadOpers();

	std::lock_guard lock(s_ConsoleSection);
	out << outStreamBuff.AsString().c_str() << std::endl;
}

// The item that an item argument of the command line names, or null. With null, whyNot is empty when
// the argument is an item path that names no item, and says otherwise why it is no item path.
// An empty argument and '/' would name the root, which is not taken as an item: either comes from a
// script that went wrong, such as an unset variable in "%item%", or the first character of a list of
// one line that came back as a string (#1326), and an empty argument used to compute the whole
// configuration. CheckTreeItemPath throws for an invalid path; that exception used to leave
// main2_without_SE, and the run ended with exit code 2 and a message that said only "Unknown ExceptionCode".
static const TreeItem* FindItemArg(const TreeItem* cfg, CharPtr itemPath, std::string& whyNot)
{
	whyNot.clear();
	if (!*itemPath || (itemPath[0] == '/' && !itemPath[1]))
	{
		whyNot = "it names the root of the configuration, not an item in it; name the items below it";
		return nullptr;
	}
	try
	{
		CheckTreeItemPath(itemPath);
	}
	catch (...)
	{
		whyNot = catchException(false)->Why().c_str();
		if (isalpha(static_cast<unsigned char>(itemPath[0])) && itemPath[1] == ':')
			whyNot += "; a Windows path in place of an item path is what Git Bash makes of an argument that starts with '/', which MSYS_NO_PATHCONV=1 prevents";
		return nullptr;
	}
	return DMS_TreeItem_GetItem(cfg, itemPath);
}

// Headless counterpart of the GUI's Source Description page (#975): report which storages an item
// is read from or written to, without starting the GUI. All four modes of that page are reported in
// one go, so a single invocation can be logged and diffed. This is meta-level only: unlike the item
// arguments, the item named here is described, not updated.
static void DumpSourceDescr(std::ostream& out, const TreeItem* cfg, CharPtr itemPath)
{
	std::string whyNot;
	const TreeItem* item = FindItemArg(cfg, itemPath, whyNot);
	if (!item)
	{
		std::lock_guard lock(s_ConsoleSection);
		if (whyNot.empty())
			out << "@sourcedescr: item " << itemPath << " not found" << std::endl;
		else
			out << "@sourcedescr: item path '" << itemPath << "' is not valid: " << whyNot << std::endl;
		return;
	}

	static const std::pair<SourceDescrMode, CharPtr> modes[] = {
		{ SourceDescrMode::Configured, "Configured Source Descriptions" },
		{ SourceDescrMode::ReadOnly,   "Read Only Storage Managers"     },
		{ SourceDescrMode::WriteOnly,  "Non-Read Only Storage Managers" },
		{ SourceDescrMode::All,        "Utilized Storage Managers"      },
	};

	SharedStr descrs[std::size(modes)];
	for (SizeT i = 0; i != std::size(modes); ++i)
		descrs[i] = TreeItem_GetSourceDescr(item, modes[i].first, true);

	std::lock_guard lock(s_ConsoleSection);
	out << "@sourcedescr " << item->GetFullName().c_str() << std::endl;
	for (SizeT i = 0; i != std::size(modes); ++i)
		out << modes[i].second << ":" << descrs[i].c_str() << std::endl;
}

using itemCmdPair = std::pair<itemCmd, SharedTreeItemInterestPtr>;

// reporter for the '@checkfunctions' verb: one line per audited function definition
static void DMS_CONV ReportFunctionDefinitionCheck(ClientHandle /*clientHandle*/, const TreeItem* funcItem, bool ok, CharPtr message)
{
	if (ok)
		reportF(SeverityTypeID::ST_MajorTrace, "function definition OK: {}", funcItem->GetFullName().c_str());
	else
		reportF(SeverityTypeID::ST_Error, "function definition FAILED: {}: {}", funcItem->GetFullName().c_str(), message);
}

// The one place that describes the command line, printed both when nothing is given and when an
// option is rejected. Keep it in step with interpret_command_line_parameters in the GUI and with
// RTC_ParseRegStatusFlag, which owns the status-flag letters; the wiki page carries the full table.
static void ReportUsage(std::ostream& out)
{
	out << "GeoDmsRun of " << DMS_GetVersion() << "\n\n" // #1356: the MCP server reads the version here
		<< "To (re)calculate a resulting item use:\n\n"
		<< "   GeoDmsRun.exe [/L<LogFile>] [/S<X> /C<X> ...] <ConfigFile.dms> [<Item>|@<command> ...]\n\n"
		<< "  /L<LogFile>   write a log file; must be the first argument\n"
		<< "  /S<X>, /C<X>  set resp. clear status flag <X>; before the configuration file name.\n"
		<< "                /S1 /S2 /S3 set the multi-threading levels, /SP logs performance,\n"
		<< "                /SW shows deprecated-token warnings\n"
		<< "  <Item>        tree item to update; results are committed to the storages configured\n"
		<< "                for it. Naming a container updates its whole subtree\n"
		<< "  @<command>    action for the items that follow: @commit (the default), @statistics,\n"
		<< "                @valueinfo <row>, @sourcedescr <item>, @list <depth> <item>,\n"
		<< "                @checkfunctions, @dumpconfig <file>, @file <file>\n\n"
		<< "With GEODMS_RestrictedMode=1 in its environment, a run executes no command line and writes\n"
		<< "only in its LocalData folder and in the folder of GEODMS_directories_ExportDir.\n\n"
		<< "for the complete list of options and status flags, see\n"
		<< "https://github.com/ObjectVision/GeoDMS/wiki/Command-line-options\n\n";
}

// Reports a failed item and returns whether it failed, so that the caller raises the exit code.
// The log line says that the level goes up, stderr carries the reason for a caller that reads
// neither the log nor the data output.
static bool ReportIfFailed(const TreeItem* item)
{
	if (!item->IsFailed())
		return false;
	auto fr = item->GetFailReason();
	if (fr)
	{
		reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 due to failure: {}", fr->GetAsText().c_str()); ProcessMainThreadOpers();
		std::lock_guard lock(s_ConsoleSection);
		std::cerr << std::endl << "Failure: " << fr->GetAsText() << std::endl;
	}
	return true;
}

// #1356: @list <depth> <item> lists the item and the items below it, down to <depth> levels, one line
// of JSON per item, for a client that reads the tree without the GUI, such as the MCP server in
// python/mcp. Meta-level, like @sourcedescr: the meta info of each item is updated, which is what
// tells its domain unit and values unit, but no data is calculated and no storage is written. An
// item whose meta info fails is listed with the reason. '/' names the root, which lists the whole tree.
static void AppendJsonString(std::string& out, CharPtr s)
{
	out += '"';
	for (; *s; ++s)
	{
		auto c = static_cast<unsigned char>(*s);
		switch (c)
		{
		case '"':  out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20)
			{
				static const char hex[] = "0123456789abcdef";
				out += "\\u00"; out += hex[c >> 4]; out += hex[c & 0xF];
			}
			else
				out += char(c); // UTF-8 passes as it is
		}
	}
	out += '"';
}

static void AppendJsonField(std::string& line, CharPtr key, const SharedStr& value)
{
	if (value.empty())
		return;
	line += ",\""; line += key; line += "\":";
	AppendJsonString(line, value.c_str());
}

static SharedStr ListUnitName(const AbstrUnit* unit)
{
	if (!unit)
		return {};
	if (unit->IsDefaultUnit())
		return SharedStr(unit->GetValueType()->GetNameID());
	return unit->GetFullName();
}

static CharPtr ListKind(const TreeItem* item)
{
	if (item->IsFunctionItem())
		return "function";
	if (item->IsTemplate())
		return "template";
	if (IsDataItem(item))
		return AsDataItem(item)->HasVoidDomainAsWritten() ? "parameter" : "attribute";
	if (IsUnit(item))
		return "unit";
	return "container";
}

static std::string ListLine(const TreeItem* root, const TreeItem* item)
{
	SharedStr valueType, domainUnit, valuesUnit, expr, fail;
	try
	{
		if (!item->IsFunctionItem() && !item->IsTemplate() && !item->InTemplate()) // a body is not instantiated
		{
			if (IsDataItem(item))
			{
				auto adi = AsDataItem(item);
				if (auto avu = adi->GetAbstrValuesUnit())
				{
					valueType = SharedStr(avu->GetValueType()->GetNameID());
					valuesUnit = ListUnitName(avu);
				}
				domainUnit = ListUnitName(adi->GetAbstrDomainUnit());
			}
			else if (IsUnit(item))
				valueType = SharedStr(AsUnit(item)->GetValueType()->GetNameID());
		}
		expr = item->GetExpr();
	}
	catch (...)
	{
		fail = catchException(false)->GetAsText();
	}
	if (fail.empty() && item->IsFailed())
		if (auto fr = item->GetFailReason())
			fail = fr->GetAsText();

	std::string line = "{\"path\":";
	AppendJsonString(line, item == root ? "/" : item->GetFullName().c_str());
	line += ",\"kind\":\""; line += ListKind(item); line += '"';
	AppendJsonField(line, "value_type", valueType);
	AppendJsonField(line, "domain_unit", domainUnit);
	AppendJsonField(line, "values_unit", valuesUnit);
	AppendJsonField(line, "expr", expr);
	AppendJsonField(line, "fail", fail);
	line += '}';
	return line;
}

static void ListItems(std::ostream& out, const TreeItem* root, const TreeItem* item, UInt32 depth)
{
	std::string line = ListLine(root, item);
	ProcessMainThreadOpers();
	{
		std::lock_guard lock(s_ConsoleSection);
		out << line << std::endl;
	}
	if (!depth || item->IsFailed())
		return;
	for (auto sub = item->GetFirstSubItem(); sub; sub = sub->GetNextItem())
		ListItems(out, root, sub, depth - 1);
}

// Lists what @list <depth> <item> names; returns false, after saying why, when itemPath names no item.
static bool ListItemArg(std::ostream& out, const TreeItem* cfg, CharPtr itemPath, UInt32 depth)
{
	const TreeItem* item = nullptr;
	SharedStr whyNot;
	if (itemPath[0] == '/' && !itemPath[1])
		item = cfg;
	else
	{
		try
		{
			CheckTreeItemPath(itemPath);
			item = DMS_TreeItem_GetItem(cfg, itemPath);
			if (!item)
				whyNot = SharedStr("there is no such item");
		}
		catch (...)
		{
			whyNot = catchException(false)->Why();
		}
	}
	if (!item)
	{
		reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 because @list cannot list '{}': {}", itemPath, whyNot.c_str());
		std::lock_guard lock(s_ConsoleSection);
		std::cerr << std::endl << "@list: '" << itemPath << "' names no item: " << whyNot.c_str() << std::endl;
		return false;
	}
	ListItems(out, cfg, item, depth);
	return true;
}

int main2_without_SE(int argc, char** argv)
{
	ParseRegStatusFlags(argc, argv);

	auto localDataDir = GetLocalDataDir();
	{
		std::lock_guard lock(s_ConsoleSection);
		std::cout << std::endl << "LocalDataDir:" << localDataDir << std::endl;
	}

	// Unknown-option guard: on Windows '/x' is the option-prefix convention,
	// on Linux it's '-x'. Anything that survives the known-option parsing
	// above (/L, /S<X>, /C<X>) and still looks like an option must be a typo
	// or unsupported -- fail loudly rather than treating it as a cfg name.
	if (argc >= 1)
	{
#ifdef _WIN32
		bool isUnknownOpt = (argv[0][0] == '/');
#else
		bool isUnknownOpt = (argv[0][0] == '-' && argv[0][1] != '\0');
#endif
		if (isUnknownOpt)
		{
			std::lock_guard lock(s_ConsoleSection);
			std::cerr << std::endl
				<< "Unknown command-line option " << argv[0]
				<< ", or an option given out of turn." << std::endl << std::endl;
			ReportUsage(std::cerr);
			return 2;
		}
	}

	if (argc <= 1)
	{
		std::lock_guard lock(s_ConsoleSection);
		ReportUsage(std::cerr);
		return 2;
	}

	int result = 0;

	{
		std::lock_guard lock(s_ConsoleSection);
		std::cout << std::endl << "Read configuration file " << argv[0] << std::endl;
	}
	AutoDeletePtr<TreeItem> cfg = DMS_CreateTreeFromConfiguration( argv[0] );
	if (!cfg)
	{
		CharPtr lastErrMsg = DMS_GetLastErrorMsg();
		std::lock_guard lock(s_ConsoleSection);
		std::cerr << "Failure to read configuration file " << argv[0] << std::endl;
		std::cerr << "Last ErrMsg: " << lastErrMsg << std::endl;
		return 2;
	}

	--argc; ++argv;
	std::vector<itemCmdPair> items;


	auto currCmd = itemCmd::commit;
	std::string fileName;
	SizeT valueInfoIndex = 0;
	// find all specified items
	for (; argc; --argc, ++argv) {
		if ((*argv)[0] == '@')
		{
			CharPtr cmd = (*argv) + 1;
			if (!stricmp(cmd, "statistics"))
				currCmd = itemCmd::statistics;
			if (!stricmp(cmd, "commit"))
				currCmd = itemCmd::commit;
			if (!stricmp(cmd, "histogram"))
				currCmd = itemCmd::histogram;
			if (!stricmp(cmd, "list"))
			{
				// #1356: @list <depth> <item>: takes the item as its argument and lists it immediately,
				// as @sourcedescr describes its item, so that the item is described, not updated
				if (argc > 2)
				{
					UInt32 depth = Convert<UInt32>(std::string_view(argv[1]));
					CharPtr itemPath = argv[2];
					argc -= 2, argv += 2;
					if (!ListItemArg(std::cout, cfg, itemPath, depth))
						result = 1;
					ProcessMainThreadOpers();
				}
			}
			if (!stricmp(cmd, "valueinfo"))
			{
				// @valueinfo <row>: the following items are reported as the Value Info page for that
				// row, instead of merely being committed.
				currCmd = itemCmd::valueinfo;
				if (argc > 1)
				{
					--argc, ++argv;
					valueInfoIndex = Convert<SizeT>(std::string_view(*argv));
				}
			}
			if (!stricmp(cmd, "checkfunctions"))
			{
				// opt-in typed-HOF audit: type-check EVERY function definition in the
				// config (including never-referenced ones, which the ordinary
				// application-triggered checker never reaches). Reports per function and
				// raises the error level if any definition fails.
				{
					std::lock_guard lock(s_ConsoleSection);
					std::cout << std::endl << "Checking all function definitions..." << std::endl;
				}
				UInt32 nrFailed = CheckAllFunctionDefinitions(cfg, &ReportFunctionDefinitionCheck, nullptr);
				ProcessMainThreadOpers();
				{
					std::lock_guard lock(s_ConsoleSection);
					std::cout << std::endl << "Function definition check complete: " << nrFailed << " failed." << std::endl;
				}
				if (nrFailed)
				{
					reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 because {} function definition(s) failed the type check.", nrFailed);
					result = 1;
				}
			}
			if (!stricmp(cmd, "dumpconfig"))
			{
				// headless config-source dump: write the loaded configuration back out in
				// DMS syntax (the same serialization the GUI 'Configuration' detail page
				// shows). Handy for inspecting how items -- functions in particular -- are
				// represented, and for round-trip checks.  Usage: @dumpconfig <out.dms>
				if (argc > 1)
				{
					--argc, ++argv;
					{
						std::lock_guard lock(s_ConsoleSection);
						std::cout << std::endl << "Dumping configuration to " << *argv << std::endl;
					}
					RestrictedMode_CallerChosenPath callerChosen; // #1356: the command line names this file, not the configuration
					if (!DMS_TreeItem_Dump(cfg, *argv))
					{
						reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 because the configuration dump to '{}' failed.", *argv);
						result = 1;
					}
					ProcessMainThreadOpers();
				}
			}
			if (!stricmp(cmd, "sourcedescr"))
			{
				// headless Source Description report for one item.  Usage: @sourcedescr <item-path>
				if (argc > 1)
				{
					--argc, ++argv;
					DumpSourceDescr(std::cout, cfg, *argv);
					ProcessMainThreadOpers();
				}
			}
			if (!stricmp(cmd, "file"))
			{
				if (argc > 1)
				{
					--argc, ++argv;
					fileName = *argv;
				}
			}
		}
		else
		{
			reportF(SeverityTypeID::ST_MajorTrace, "Item {}", *argv);
			std::string whyNot;
			const TreeItem* item = FindItemArg(cfg, *argv, whyNot);
			if (!item && whyNot.empty())
			{
				reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 because the specified item '{}' was not found.", *argv);
				{
					std::lock_guard lock(s_ConsoleSection);
					std::cerr << std::endl << "Item " << *argv << " not found" << std::endl;
				}
				result = 1;
			}
			else if (!item)
			{
				reportF(SeverityTypeID::ST_Error, "ErrorLevel up to 1 because the specified item path '{}' is not valid: {}", *argv, whyNot.c_str());
				{
					std::lock_guard lock(s_ConsoleSection);
					std::cerr << std::endl << "Item path '" << *argv << "' is not valid: " << whyNot << std::endl;
				}
				result = 1;
			}
			ProcessMainThreadOpers();

			for (const TreeItem* walker = item; walker; walker = item->WalkConstSubTree(walker))
				items.push_back(itemCmdPair(currCmd, make_shared_tree(walker, existing_obj{})));
		}
	}
	std::ostream* dataOut = &std::cout;
	std::ofstream outstream;
	if (!fileName.empty())
	{
#if defined(_MSC_VER)
		// fileName is UTF-8 (CLI arg). MSVC's std::ofstream(const std::string&)
		// interprets the path as the active code page; for non-ASCII paths
		// this fails or opens the wrong file. Use the wchar_t* overload,
		// transcoding via Utf8_2_wchar (same fix family as #1101).
		auto wideName = Utf8_2_wchar(fileName.c_str());
		outstream = std::ofstream(wideName.get());
#else
		outstream = std::ofstream(fileName);
#endif
		// RUN-A12: a file that could not be opened (a missing folder, a read-only share) discarded every
		// @statistics and @valueinfo result silently, and the run exited 0
		if (!outstream)
		{
			std::lock_guard lock(s_ConsoleSection);
			std::cerr << std::endl << "@file " << fileName << " cannot be opened for writing" << std::endl;
			return 1;
		}
		dataOut = &outstream;
	}

	// execute all specified items
	//
	// #1259: the interest moves OUT of the vector, so that it is released when this iteration ends
	// rather than when the process does. Interest on an item keeps its whole source closure
	// resident: an attribute holds its domain unit (AbstrDataItem::StartInterest), a unit holds its
	// mc_RefItem, and where that domain resolves into a per-fileset cache tree -- the parse_xml
	// result of the BAG import -- the tree is PartOfInterest through its ancestor and no part of it
	// can be cleaned. A command line naming N items therefore used to hold N such closures at once,
	// however unrelated the items. Measured on a synthetic BAG set of 10 filesets (1.7 GB of XML):
	// the ten stores in one process peak at 2423 MB, one fileset per process at 374 MB each.
	for (auto& itemPair: items)
	{
		auto item = std::move(itemPair.second); // released at the end of this iteration
		MG_CHECK(itemPair.second.is_null());
		assert(item);
		SharedStr itemSourceName = item->GetSourceName();
		CDebugContextHandle ch("Updating", itemSourceName.c_str(), true);
		{
			std::lock_guard lock(s_ConsoleSection);
			std::cout << std::endl << "Update " << itemSourceName.c_str() << std::endl;
		}

		DMS_TreeItem_Update(item);
		if (ReportIfFailed(item))
		{
			result = 1;
			continue; // skip this item
		}

		switch (itemPair.first)
		{
		case itemCmd::statistics:
		{
			CharPtr statistics = DMS_NumericDataItem_GetStatistics(item, nullptr); // computes the item
			std::lock_guard lock(s_ConsoleSection);
			(*dataOut) << statistics << std::endl;
			break;
		}
		case itemCmd::histogram:
		{
			std::lock_guard lock(s_ConsoleSection);
			(*dataOut) << "@histogram is Not Yet Implemented" << std::endl;
			break;
		}
		case itemCmd::valueinfo:
			DumpValueInfo(*dataOut, item, valueInfoIndex);
			break;
		}

		// #1270: the update above commits a stored item, but computes nothing for one without a
		// storage; a @statistics or @valueinfo request computes its item inside the command just
		// run, and a failure there used to land in the output text only, with exit code 0. The
		// item is looked at once more, so that such a failure raises the exit code like a failed
		// commit does.
		if (ReportIfFailed(item))
			result = 1;
	}
	if (outstream.is_open())
	{
		outstream.close(); // flushes
		if (!outstream) // RUN-A12: a write or the flush failed, on a full disk or a lost share
		{
			std::lock_guard lock(s_ConsoleSection);
			std::cerr << std::endl << "@file " << fileName << ": writing failed; the output is incomplete" << std::endl;
			result = 1;
		}
	}
	return result;
}

int main2(int argc, char** argv)
{
	DMS_SE_CALLBACK_BEGIN

		auto result = main2_without_SE(argc, argv);
		// PLN-A02: "Stack hand-offs in <place>: ..." per place of the check, while the /L log is open
		ReportStackHandoffStatistics();
		ProcessMainThreadOpers();
		return result;

	DMS_SE_CALLBACK_END // throws
}

// #1303: the main thread delivers the log lines only when it processes its operations, which it does
// while it waits for other threads; with /C1 /C2 /C3, or in any long task it runs itself, the log
// and the console stayed silent until the task ended (81 minutes in the case of BAG-Tools#7). So
// while main2 runs a thread of Rtc delivers them, to logMsg and to the /L log, whose receivers were
// both registered before it starts and are both released after it stops.
int main2_delivering_msgs_off_main_thread(int argc, char** argv)
{
	DBG_SetMsgDeliveryOffMainThread(true);
	auto deliverOnMainThreadAgain = make_scoped_exit([] { DBG_SetMsgDeliveryOffMainThread(false); });

	return main2(argc, argv);
}

int s_argcOrg = 0;
char** s_argvOrg = nullptr;


void logCommandLine(const char* msg)
{
	if (!s_argcOrg)
		return;
	assert(s_argvOrg);
	char** argv = s_argvOrg;


	reportD(SeverityTypeID::ST_MajorTrace, msg);
	for (auto argc = 0; argc != s_argcOrg; ++argc, ++argv)
		reportF(SeverityTypeID::ST_MajorTrace, "{}:{}", argc, *argv);
	 
	ProcessMainThreadOpers(); // flush
}

void DMS_CONV logMsg(ClientHandle clientHandle, const MsgData* msgData, bool moreToCome)
{
	assert(msgData);
	assert(clientHandle == nullptr);

	std::lock_guard lock(s_ConsoleSection);

	if (!msgData->m_IsFollowup)
	{
		std::cout 
			<< "[" << SeverityAsChar(msgData->m_SeverityType) 
			<< "][" << AsString(msgData->m_DateTime) 
			<< "][" << msgData->m_ThreadID << "]";
		auto msgCat = msgData->m_MsgCategory;
		std::cout << AsString(msgCat);
	}
	else
		std::cout << "   ";
	std::cout << msgData->m_Txt << std::endl;

}

int main1(int argc, char** argv)
{
	SetMainThreadID(); // identify the main thread (formerly done via DMS_Appl_SetExeDir)

	SuspendTrigger::FencedBlocker lockSuspend("@DmsRun main");
	--argc; ++argv;
	CharPtr firstParam = argv[0];
	if ((argc > 0) && firstParam[0] == '/' && firstParam[1] == 'L')
	{
		SharedStr dmsLogFileName = ConvertDosFileName(SharedStr(firstParam + 2));

		CDebugLog log(MakeAbsolutePath(dmsLogFileName.c_str()), true);
		SetCachedStatusFlag(RSF_TraceLogFile);
		return main2_delivering_msgs_off_main_thread(argc - 1, argv + 1);
	}
	return main2_delivering_msgs_off_main_thread(argc, argv);
}

int main_with_catch(int argc, char** argv)
{
	DMS_CALL_BEGIN

		return main1(argc, argv);

	DMS_CALL_END
	return 2;
}

void printCommandLine()
{
	if (!s_argcOrg)
		return;
	assert(s_argvOrg);

	int argc = s_argcOrg;
	char** argv = s_argvOrg;

	std::cerr << std::endl << "CommandLine> ";
	while (argc--)
		std::cerr << *argv++ << " ";
	std::cerr << std::endl;
}

int main_with_error_report(int argc, char** argv)
{
	logCommandLine("GeoDmsRun.exe STARTED with the folling chopped CommandLine");
	auto result = main_with_catch(argc, argv);
	if (result != 0)
	{
		reportF(SeverityTypeID::ST_FatalError, "GeoDmsRun failed with code {}", result);
		assert(s_argvOrg);
		printCommandLine();
	}
	else
		reportF(SeverityTypeID::ST_MajorTrace, "GeoDmsRun completed successfully.");
	logCommandLine("GeoDmsRun.exe STOPPED with the folling chopped CommandLine");

	return result;
}


void DMS_CONV reportMsg(CharPtr msg)
{
	std::lock_guard lock(s_ConsoleSection);
	std::cerr << std::endl << "\nCaught at Main:" << msg << std::endl;
}

int main(int argc, char** argv)
{
	RaiseMainThreadStackLimit(); // PLN-A03: on Linux the counterpart of /STACK, before anything measures the stack

#if defined(_MSC_VER) && defined(_DEBUG)
	if (auto breakAllocStr = std::getenv("DMS_CRT_BREAK_ALLOC")) // diag aid: break on CRT allocation #N (leak hunting under cdb)
		_CrtSetBreakAlloc(std::atol(breakAllocStr));
#endif
#ifdef _WIN32
	// Lock the DLL search path before any LoadLibrary call (GDAL drivers) so
	// a planted DLL in CWD or PATH cannot hijack the process.
	::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	::SetDllDirectoryW(L"");
#endif

#if defined(_MSC_VER) && defined(_DEBUG)
	InstallHeadlessAssertHandlerIfNoDebugger(); // don't stall automated runs on a modal assert/abort() dialog
#endif

	s_argcOrg = argc;
	s_argvOrg = argv;

	DMS_Geo_Load();
	DMS_Clc_Load();

	DMS_SetGlobalCppExceptionTranslator(reportMsg);

	DMS_RegisterMsgCallback(logMsg, nullptr);
	auto exitGuard = make_scoped_exit([]
		{
			ReportFixedAllocFinalSummary();
			DMS_ReleaseMsgCallback(logMsg, nullptr);
		}
	);

	int result;
	{
		tg_maintainer manageOperationContextTasks;
		result = main_with_error_report(argc, argv);
	}
	DMS_Stg_Terminate();
	DMS_Rtc_Terminate();

	// 4) when you’re done, detach so the default scheduler resumes
//	concurrency::CurrentScheduler::Detach();

	return result;
}
