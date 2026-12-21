# GeoDMS — project instructions for coding agents, and repo notes

## Scratch files go in `scratch/`, never in the repo root

Diagnostic artifacts that must live inside the repo tree — cdb stack dumps, single-test
run logs, instrumentation output, watcher outputs, redirected tool output — go in the
gitignored **`scratch/`** folder at the repo root (create it if absent), NOT loose in the
repo root. Purely session-local temp files should use the session scratchpad directory
outside the repo instead. The repo root once accumulated 51 loose `cdb_*.txt`/`*.out`
diag files; don't let that happen again.

**The typed-HOF regression suite is git-tracked in `testcases/`** (the `fn_test*.dms`
battery + a few `fn_probe_*` probes + `tmpl_regress.dms`, with the `fe_names.txt`/
`impspec.txt` fixtures and `fnrun_itemmap.txt`). Run it via **`testcases/run_testcases.bat`**
(defaults to `bin\Release\x64\GeoDmsRun.exe`; classifies positives=exit-0,
`_neg`/`defcheck`=exit-nonzero with their expected message, exit-3 assert=always-fail). Run
artifacts land in the gitignored `testcases/_out*/`. One-off investigation configs (controls,
repros) still belong in gitignored `scratch/`, not `testcases/`.

**On Linux the same battery runs through `testcases/run_testcases.sh`** (#1384), the bash twin
of `run_testcases.ps1`, by the same rules; `TestLinuxReleaseUnit.sh` and `TestLinuxDebugUnit.sh`
run it before the `tst` unit suite, and so does the Linux setup through them. A case that cannot
run on Linux carries a line `// WINDOWS-ONLY: <reason>` and is skipped there, as `stor_odbc_dbf`
is, which needs an ODBC driver of Microsoft Access. Until then no Linux script ran the battery,
and twelve negatives that failed on Linux with another message than on Windows went unnoticed.

**A negative case states the message it is written to fail with** (#1369), in one or more
lines `// EXPECT-FAILURE: <fragment>` of its `.dms`. Each fragment is literal text, not a
pattern, that must occur in a message of the case's output: a line that starts with `Failure:`,
`Last ErrMsg:` or `[E]`, or a line that continues it, up to the next line that starts with a
timestamp, with `Context:` or with `Update [[`. In the output of a Debug build, where the CRT
copy of each line comes first, the console's copy behind it is read. A negative whose output
lacks one of its fragments fails the run as `WRONG-FAILURE`. Judged on the exit code alone, a negative also
passed when it failed for
another reason than the one it was written for: a misspelled item, a syntax error, an operator
the build under test does not have (on a build of 2026-11-10, from before #1347, the nine `fold`
negatives of #1347 fail because the operators of #1347 do not exist there, and exit 1). Take a
fragment from the first line of the message where it can, and from a later line only for what
only that line says, such as the signatures listed after `Cannot find operator for these
arguments:`; leave out absolute paths, so that it also holds when the battery runs from the
installed copy or another output folder. Each line of a message is cut after 1000 characters
before it is logged (`MAX_MSG_LINE_LENGTH` in `rtc/dll/src/dbg/MsgDispatch.cpp`, which cuts the
lines that `FlushMsg` split the message into), so a fragment that follows an absolute path on its
line must end well before that: under `build\windows-x64-release\bin\examples\testcases\` a path is
39 characters longer than under `testcases\` (`xml_prop_construction_neg`, whose message starts
with the path of an `.xml`, failed in the output folder of the `.m` build for that reason while the
cut was at 256 characters, until #1393).
`testcases/expect_failure_missing.txt` lists the negatives that have no such line, each with the
reason, and they are judged on the exit code only. A negative without a line that is not listed
fails as `NO-EXPECT`, so a new negative comes with its message, and a listed one that has a line
fails as `LISTED-HAS-EXPECT`, so a name leaves the list once its case has a line.

**A case with a line `// RESTRICTED-MODE: <what it tests>` runs in restricted mode** (#1356): both
runners start its GeoDmsRun with `GEODMS_RestrictedMode=1` and with `GEODMS_directories_ExportDir`
on the folder `Export` in the output folder of the round, and no other case gets either variable.
In that mode the engine runs no command line and writes only in its LocalData folder and the export
folder (`rtc/dll/src/utl/RestrictedMode.cpp`; the wiki page `Restricted-mode`). The negatives among
them write in `%LocalDataDir%/..`, which is the output folder of the round (the runners set the
LocalData folder to its `LocalData`), so that without the mode the write succeeds and the negative
fails.

**A case with a line `// REMOVE-FIRST: <file name>` has that file removed before it runs** (#1426),
from `%LocalDataDir%/GeoDmsTestcases`, by both runners; only a file name is taken, no folder. The
output folder of a round is kept for the next one, so a case that reads back a file that the same run
has to write would otherwise pass on the file of an earlier round: `stor_gdalwrite_explicit_suppliers`
passes that way on a build that never writes the file.

**A case with a line `// STACK-HANDOFF: <threshold in KB> <stack size in MB>` runs with the two
hand-off settings** (PLN-A02): both runners start its GeoDmsRun with
`GEODMS_settings_StackHandoffThresholdKB` and `GEODMS_settings_HandoffThreadStackSizeMB` set to those
numbers, and no other case gets either variable. When no more than the threshold is left of the stack,
updating the meta info, taking interest and calculating (`FuncDC::CallCalcResult`) hand their work to a new thread with a stack of the given
size (`doc/development/recursion-refactor-plan.md`). At the defaults, 320 KB and 64 MB, no case of the
battery reaches a hand-off; with `65024 64`, as in `stack_handoff_chain_2000.dms`, a thread hands off
once it has used about 0.5 MB, so a chain of a few thousand steps changes threads many times. A line
without two numbers fails the case as `BAD-STACK-HANDOFF`. GeoDmsRun reports at the end of a run, per
place, how often it handed off and the lowest remaining stack, in lines that start with
`Stack hand-offs in `.

**A case with a line `// RELATIVE-NAME: <what it tests>` is started by a relative name** (#1407): both
runners start its GeoDmsRun from the folder above the suite folder, with the configuration given as
`testcases/<file>.dms` (in the shipped copy, the name of that folder) instead of by its full path.
Every other case gets its full path, which does not catch a regression in how GeoDmsRun reads a
relative name. `run_relative_name.dms` is such a case.

A case whose output has a line with `Caught at Main:` fails as `CAUGHT-AT-MAIN`, a positive as well
as a negative, unless it failed already for another reason. Those words come from GeoDmsRun's
exception translator (`reportMsg` in `run/exe/src/MainRun.cpp`), which writes the error to stderr
only, so the `/L` log of the case lacks it. Until #1384 the Linux engine reported an error caught
inside a nested call of the DMS API that way, which left fifteen negatives with their error on
stderr only; since then no case writes such a line, on either platform.

**Every GeoDmsRun that these runners start is held to two limits** (`testcases/case_guard.ps1`,
dot-sourced by `run_testcases.ps1`, `run_xml_roundtrip.ps1` and `run_roundtrip.ps1`): a Windows
job object caps the process at 8 GB of commit, and it is killed after 300 s of wall clock.
`-MaxCommitGB` and `-TimeoutSec` override them (0 switches one off), on a `.bat` after the exe:
`run_testcases.bat "" -TimeoutSec 900`. A case that reaches either fails as `LIMIT(commit)` or
`LIMIT(time)`, negatives included, and its `.out` ends with a line naming the limit; the
`GUARD per GeoDmsRun:` line above `TOTAL=` gives the round's highest peak commit and longest run
(0.24 GB and 1.6 s on the Release build of 2026-10-02). Before that, a case that ran away took
memory until the allocator failed, which on a shared machine is everybody's commit:
`geo_spatial_index_unit_box.dms` (#1289) grows by gigabytes per second on any build before
`108459dd2`, and the battery is run against such builds when bisecting or testing a kept build
from `%LocalDataDir%\GeoDMS_engine`. On `node64_geoa54` it now ends as `LIMIT(commit)` after about 10 s.
Do not raise a limit to get a case through: a case that needs that much does not belong in this
battery. A `.out` holds GeoDmsRun's stdout and stderr as it wrote them; until 2026-10-02 it was
PowerShell's UTF-16 rendering, with a `NativeCommandError` block around the first stderr line.

**A second battery runs over the same configurations: `testcases/run_xml_roundtrip.bat`** (#1261).
It dumps each one in DMS syntax and in the XML notation, reads the XML back, dumps that in DMS
syntax too, and compares the two DMS dumps: both are the same writer over what should be the
same tree, so a difference is something the XML notation lost. Configurations whose round trip
is known to differ are listed with their reason in `testcases/xml_roundtrip_known_diff.txt`, and a
listed one that starts to match fails the run as well, so the list shrinks deliberately. Three
GeoDmsRun runs per configuration, offline; the four `Test*Unit.bat` launchers that run the
testcases battery (`.m` and `.g`, Release and Debug) call it right after `run_testcases.bat`.
In a Debug build it doubles as the lock-ceiling check of the dump path: a raw property accessor
(`GetRawValue`, `HasNonDefaultValue`, `GetRawValueAsSharedStr`; contract in `mci/PropDef.h`)
runs under the IndexedString ceiling and may read a member only, so one that takes an interest
or prepares stops the dump with exit 3 on every configuration that has such an item. That is
how #1268 was found -- five raw reads that took interest, resolved or created, the first being
`RangeProp<T>`'s inherited `GetRawValue`, which forwarded to a `GetValue` that takes an interest --
and what keeps it fixed: since then a dump resolves the references of its subtree before it
writes (`TreeItem_ResolveUnitRefs`) and its reads read. The Debug launchers were without the
battery until then.

**Do not confuse it with `testcases/run_roundtrip.bat`**, which asks a different question of the
DMS writer: dump a configuration, RELOAD the dump and recompute its item. The XML one never
reloads a `.dms`; it compares two DMS dumps of what should be the same tree, one taken after a
detour through the XML notation. The same four launchers run `run_roundtrip.bat` right after the
XML one (#1368), over the positive configurations, two GeoDmsRun runs each; its output goes to
`testcases/_out_rt/`. Until then nothing ran it, and 44 reloads failed unnoticed: a reload looked
for the fixtures that a case reads through `%currDir%` beside the dump.

**A positive case can state how its dump must read** (#1377), in one or more lines
`// EXPECT-DUMP: <fragment>` of its `.dms`. `run_roundtrip.bat` requires each fragment, as literal
text and compared case-sensitively, in the dump of that case, and fails the case as `WRONG-DUMP`
when one is missing. A reload only shows that the dump means the same as its source; it does not
see a dump that is spelled otherwise, such as `using = "geometries"` written as
`Using = "../geometries"`. Comments do not survive a dump, so a fragment cannot match its own line.

**That battery must stay offline and cheap.** Anything that reaches the network or
processes real source data belongs in **`batch\TestShippedContent.bat`** instead, the
release test for the `.dms` content the installer ships (issue #1031). It runs against
`bin\<Config>\x64\` — the copies NSIS packages, not the source tree beside them — in two
steps: `batch\TestShippedDms.bat`, the offline part, and then
`examples\grid_to_polygon.dms` over the real CBS buurt map. The second step gives GeoDmsRun
an empty temporary `SourceDataDir` through `GEODMS_directories_SourceDataDir`, made under
`%TEMP%` (or under the folder named by the third argument) and removed afterwards, so
`RegioIndelingen.dms` always has to download the geopackage with curl, and no existing
source data is read or touched (#1360). `batch\TestReleaseUnit.bat`,
`batch\TestCMakeReleaseUnit.bat` and `batch\TestGlobioReleaseUnit.bat` call it, so each
Windows flavour walks its own output folder (`bin\`, `build\windows-x64-release\bin\`,
`bin_GLOBIO\`); the `.g` setup script runs the Globio launcher against the installed build
(#1231), and `batch\BuildSignAndCreateSetup.bat` and `batch\BuildSignAndCreateSetupCmake.bat`
run it on their output folder right before NSIS. Its bash twin `batch\TestShippedContent.sh` does the same in WSL, from a copy of
the output folder on the Linux file system, with the temporary folder under `/tmp`.
`batch\BuildSignAndCreateSetupLinux.bat` runs it before `CreateLinuxSetup.sh`, and the
setup stops when WSL has no network or less memory than the minimum the script names.

**Every shipped `.dms` is tested before it is packaged (GeoDMS-Test #24).** The installer
ships three examples and six `library\` files, and the battery's `testcases\shipped_*.dms`
cases include every one of them from `%exeDir%`, so they test the copy in the output
folder, and after installing, the installed copy. `batch\TestShippedDms.bat <output
folder>` (bash twin `TestShippedDms.sh` for the `.l` build) is the gate: it checks that
the shipped copy of the battery has the content of `testcases\`, follows the `#include`
lines from the `shipped_*.dms` cases and fails when a shipped `examples\*.dms` or
`library\**\*.dms` is reached by none of them, or when an include differs in case from the
file it names (Windows finds that file, the Linux setup does not: #1359), then runs the
shipped battery from the output folder. The bash twin runs it from a copy on the Linux file
system when the output folder lies on a Windows drive, where WSL ignores case. All four
`batch\BuildSignAndCreateSetup*.bat` scripts run it right before NSIS or
`CreateLinuxSetup.sh` (the `.m`, `.c` and Linux ones as the first step of
`TestShippedContent.bat` or `TestShippedContent.sh`), and the
`tst` unit suite runs the shipped battery again
from the installed copy (`batch\unit\ShippedContent.bat`), so the post-install gate covers
it too. A new shipped file needs a `shipped_*.dms` case that includes it, or the gate
names it. Because the cases read the output folder, an edit under `library\` or
`testcases\` is green there only after a build has mirrored it; the gate says so.

## A session runs on the user's own machine, in a local working copy, never on a cloud clone

A Claude Code session on this project runs locally, on one of the user's machines, in a working
copy that is already checked out there. Remote Control of such a local session is allowed,
so that it can be driven from another device; it stays a local session in a local working copy.
Do not start a session on a cloud-hosted clone of the repository (Claude Code on the web, a cloud
environment): it has no Windows toolchain, no msbuild, no test data, none of the working copies
beside this one, and no write access to GitHub, so everything it produces ends as a patch that someone has to carry over by
hand. That happened on 2026-09-20: the bounded check deferral of #1259 and the 20.21.1 bump were
written in a cloud session that could neither build, run `full.py`, nor push, and were delivered
as `git am` patches. Every recipe in this file and in `.claude/skills/` assumes the local tree.

## Machines and folders: by role and by placeholder

The repository is public, so it names neither the maintainers' machines nor their local folders.
A recipe names a folder by a placeholder:

| Placeholder | What it is |
|---|---|
| `<repo>` | this working copy; a path inside it is written relative to it (`bin\Release\x64`, `scratch\`) |
| `%TstDir%` | the working copy of ObjectVision/GeoDMS-Test, by default the folder `tst` beside `<repo>`, which is where `batch\run_unit_suite.bat` looks for it |
| `..\GeoDMS.wiki` | the clone of the wiki, beside `<repo>` |
| `%LocalDataDir%`, `%SourceDataDir%` | the GeoDMS folder settings of the machine, `C:\LocalData` and `C:\SourceData` by default |

and a machine by its role:

| Role | What runs there |
|---|---|
| development machine | the builds, the setups and most agent sessions; the user's Visual Studio and several sessions share its working copy and its `bin\` |
| regression machine | a dedicated machine that is otherwise idle, for the full.py regression rounds and the performance measurements |

Which machine has which role, and where its working copies are, is written outside the
repository, in the personal instructions of the agent on each machine (for Claude Code
`~/.claude/CLAUDE.md`). A timing still names the machine it was measured on, by role, because
timings from different machines are never compared with each other (the `geodms-perf` skill).

## No worktrees: never start one, never propose to offload work to one

Edits, builds and tests happen in the main checkout. Do not create a git worktree of this
repository, and do not propose to move work into one either: no suggestion to spin a finding off
into a separate session or background task, which starts that work in a fresh worktree, an
unprovisioned copy without `vcpkg_installed` and away from the `bin\` that the tests and the
user's own workflow run from (the `geodms-build` skill says what a build there costs). When
something outside the current task turns up, a defect, a slowdown, a stale page, offer to file it
as a GitHub issue instead (the `geodms-issues` skill), and file it once the user agrees. When a
session is nevertheless started in a worktree, it carries on in the main checkout.

## Skills: the operational recipes live in `.claude/skills/`

This file holds the policy; the recipes that apply it on this machine are skills, one folder
per topic under `.claude/skills/<name>/SKILL.md`, tracked in git (the rest of `.claude/` is
ignored, except `toetser-project.md`, which lists what a reviewing subagent checks in a report
about work in this repository). Claude Code loads a skill by name when its description matches
the task; any other agent can read them as plain markdown.

**`.agents/skills/` is a byte-identical copy**, for agents that load skills from there. Edit
only `.claude/skills/`, write without naming an agent (as this file does; a real file name such
as `%TstDir%\CLAUDE.md` stays what it is), and refer to a skill's own scripts relative to its
folder, since the same text is read from both places. `batch\SyncSkills.bat` mirrors the copy,
`batch\SyncSkills.bat /check` lists every difference and exits 1; a commit that touches
`.claude/skills/` runs the first and stages `.agents/skills/` with it. The first copy, of
2026-09-27, replaced "Claude" by "Codex" throughout, which pointed its script paths at a
`.Codex\` folder that does not exist and the `tst` and wiki references at `AGENTS.md` files that
are not there: the reason there is one source now.

| Skill | When |
|---|---|
| `geodms-build` | compiling on this shared tree, and which test tier proves what |
| `geodms-debug` | reproducing an issue headlessly, assertions, cdb, driving the GUI, probe configs |
| `geodms-commit` | committing in the engine, the wiki and `tst`: message convention, shared-index discipline, never push |
| `geodms-issues` | text that lands on GitHub issues: debriefs, closing, new issues |
| `geodms-wiki` | documenting a behaviour change on the wiki |
| `geodms-release` | building the setups and publishing a GitHub release |
| `geodms-perf` | a slower regression round or an operator timing: A/B against a kept build, rerunning one full.py experiment, per machine |
| `geodms-dms-style` | writing or reviewing `.dms` code: needed and needless conversions, `union_data` per element, counting per class, keys with `combine_data`, fenced summaries, proving a rewrite on a probe |

When a recipe changes (a script moves, a guard is added, a convention is settled), update the
skill in the same commit; a skill that contradicts the scripts is worse than none.

## Line endings: LF in the repository, CRLF in a Windows working tree

**Since GeoDMS 20.18.0 every text blob is stored with LF.** `.gitattributes` carries
`* text=auto`, so a Windows checkout is handed CRLF and the clean filter normalises back
on commit. `*.bat`, `*.cmd`, `*.sln`, `*.vcxproj`, `*.filters` and `*.pyproj` are pinned to
CRLF on checkout, `*.sh` to LF. **Always stage with plain `git add`**; never with
`-c core.autocrlf=false`, which stores working-copy bytes verbatim and explodes the diff.

What this ended, and why it could never fix itself: the repository used to be split
roughly in half — 696 CRLF blobs against 629 LF — with 45 files carrying both at once.
Git skips normalisation for any file whose index version already contains CR, so every
bare LF written into a CRLF file (which is what a tool that rewrites a file whole emits)
was committed verbatim and stayed. With all blobs on LF that exception no longer fires.
The renormalisation is commit `fd052639` and is listed in `.git-blame-ignore-revs`.

**`git status` misreports line endings; `git diff` does not.** status decides by comparing
stat data, so a file whose bytes on disk are not the checkout form is reported as modified
even when its content hashes identically to the blob. To ask whether there is real
uncommitted work, use `git diff --name-only` (plus `--cached`), not `git status`. When a
tool leaves files stuck in that state, a plain `git add` of those paths settles it: it
stages nothing, because the blobs are identical, but it does record the new stat.
`git update-index --refresh` will not, and `--really-refresh` reports every one of them
as *needs update* and leaves them that way.

A clone made before the renormalisation keeps whatever its files already contained. Repair
it once with **`batch\NormalizeCRLF.bat`** (`/scan` to look first, `/y` to skip the prompt).
The repair is cosmetic — git already normalises those files on `git add` — but it rewrites
files, so whatever depends on them recompiles afterwards.

## Build & setup policy — do NOT improvise

Build ONLY through the committed solution / preset files, using **msbuild** or **CMake**.
Never invent custom build, setup, or bootstrap steps, and never build to "save time" in a
way the solution/presets don't define.

**For testing a new feature, always use msbuild as the preferred build tool** (the `.m`
flavour — see the Windows msbuild rules below). It gives the fastest incremental turnaround
into `bin\Release\x64`.

- **Windows (msbuild):** use the **MSVC 18 (VS18) msbuild**, never the VS2022 one — the repo
  builds with PlatformToolset **v145** and the VS2022 msbuild fails with `MSB8020: build tools
  for v145 cannot be found`. Use:
  `C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe`.
  Build the solution **`all22.sln`**, or run
  `batch\BuildSignAndCreateSetup.bat` (or `Build.bat` at the repo root to do all four
  flavours m/c/g/l in sequence). Do **not** build individual `*.vcxproj` projects standalone
  (e.g. `DmRtc.vcxproj`, `Clc.vcxproj`). A standalone project build makes `$(SolutionDir)`
  resolve to that module's `dll\` folder, which scatters `vcpkg_installed`, `vc_archives`, and
  `vc_downloads` into the module folder (this is what contaminated `rtc\dll`). All vcpkg
  caches must stay at the **repo root**.
- **Windows GLOBIO compatibility (`.g`):** use `batch\BuildGlobio.bat Debug` or
  `batch\BuildGlobio.bat Release`; use `batch\BuildSignAndCreateSetupGlobio.bat`
  for the release setup. These still build `all22.sln`, with the committed
  `GeoDmsGlobio=true` switch. Outputs go to `bin_GLOBIO\<Config>\x64`, objects to
  `obj_GLOBIO`, and non-spatial vcpkg packages to `vcpkg_installed_GLOBIO` from
  `vcpkg-globio\vcpkg.json`. `GLOBIO_ENV_ROOT` must name the exact conda prefix
  locked by `vcpkg-globio\environment.yml`; never point a G build at the regular
  `vcpkg_installed` spatial stack.
- **Windows (CMake):** use the committed presets —
  `cmake --preset windows-x64-release` (or `windows-x64-debug`), then `cmake --build`. Or run
  `batch\BuildSignAndCreateSetupCmake.bat`.
- **Linux (CMake):** use presets `linux-x64-release` / `linux-x64-debug`, or run
  `batch\BuildSignAndCreateSetupLinux.bat`. The preset `linux-x64-ubsan` builds the release
  configuration with gcc's undefined-behaviour checks into a folder of its own (#1385), for
  `batch/TestLinuxUbsan.sh`, which runs the Linux tests on it and lists what the checks report;
  it is never shipped.
- **The per-flavor setup scripts now live in `batch\`.** The repo root holds a single
  `Build.bat` that calls the m/c/g/l `batch\BuildSignAndCreateSetup*.bat` scripts sequentially; the
  unit-test launchers (`Test*Unit.bat`, `RunGUITests.bat`, `run_unit.bat`) also moved to
  `batch\`. Each moved script re-roots to the repo root via `cd /d "%~dp0.."`, so it still
  works whether run from `batch\` or via `Build.bat`. `GeoDmsVersion.cmd` stays at the root.
- **No partial / incremental single-project builds.** Build per the solution or presets only.
- **No improvised setup.** vcpkg is auto-provisioned by `tools/ensure-vcpkg.ps1` (msbuild
  hook) and `tools/vcpkg-toolchain.cmake` (CMake). Never manually `git clone` / bootstrap
  vcpkg or run `vcpkg install` by hand.
- **The vcpkg MSBuild integration is project-local — never run `vcpkg integrate install`.**
  `Directory.Build.props` (props, early) and `Directory.Build.targets` (targets, late) import
  vcpkg's `vcpkg.props`/`vcpkg.targets` from the in-repo `./vcpkg` submodule via `$(VcpkgRoot)`.
  If MSBuild stops seeing vcpkg include/lib paths ("Cannot open `boost/format.hpp`", unresolved
  `boost_locale`, …), do **not** "fix" it with `vcpkg integrate install` — that reintroduces a
  machine-wide dependency that silently breaks when the registered Visual Studio is uninstalled
  (the original failure). Instead check those two imports and that `./vcpkg/vcpkg.exe` is
  bootstrapped. CMake is already self-contained via `tools/vcpkg-toolchain.cmake`.
- **Do not change the toolset/triplet.** Compiler is pinned to MSVC **14.50.35717**
  (`Directory.Build.props` `VCToolsVersion`; triplet `x64-windows-v145`) — 14.51 miscompiles
  geos.

If a build cannot be run exactly as above, **stop and ask** — do not work around it.

### Build and test ONLY through the committed scripts — and never headless

Use `batch\*.bat` for building and testing. They set the environment the steps depend on and run
them in the right order; hand-rolled equivalents skip or misconfigure something. Two failures seen
in practice from invoking the pieces directly instead of the launcher:

- `unit.bat` called on its own tests the WRONG binaries. `generic\SetGeoDMSPlatform.bat` defaults
  `geodms_rootdir` to `C:\dev\GeoDMS` when unset, so every test silently runs a nonexistent exe.
  `batch\TestReleaseUnit.bat` sets it. Check the `Testing <path>` line at the top of the output.
- `batch\TestReleaseUnit.bat` used to exit **0** even when the whole unit portion never ran: with
  `NoDefaultCurrentDirectoryInExePath=1` set, cmd cannot resolve `unit.bat` from the current
  directory, prints `'unit.bat' is not recognized`, and only the testcases battery runs. Every
  `Test*Unit.bat` now goes through `batch\run_unit_suite.bat`, which puts the `tst` batch folder
  on `PATH`, requires a **new** aggregate after the run (exit 1 otherwise) and exits 2 when that
  aggregate lists a failing test, a `FAILED` or a `not OK` line (until 2026-10-03 only `FAILED`
  counted, and a test log's `result: not OK` passed the gate); the `.g`, `.m` and `.c` setup
  scripts gate their install on the same script (#1231; `.m` and `.c` since the audit of
  2026-09-27, BAT-A09). Still clear that variable in the parent process when running the `tst`
  scripts by hand.

**Do not run these scripts headless.** Piping them through `cmd /c ... | Tee-Object` leaves them
without a console: the script's `timeout /T` steps fail with
`ERROR: Input redirection is not supported`, nothing is visible on screen, and GUI tests pop up
with no context around them. Run them in a real console window — see below.

### Running a build or test script with live progress on screen *and* readable by the agent

The `batch\BuildSignAndCreateSetup{,Cmake,Globio,Linux}.bat` scripts (and the `Build.bat` wrapper), and the
`batch\Test*Unit.bat` / `RunGUITests.bat` test launchers, are run by the **user** in their own
interactive PowerShell (so they inherit the user's environment and don't trigger a clean-env
vcpkg re-bootstrap). To let the user watch live progress **and** let the agent read the output,
pipe the script through `Tee-Object`:

```powershell
& cmd /c "batch\BuildSignAndCreateSetupLinux.bat 2>&1" | Tee-Object -FilePath build_linux_<ver>.log
```

- `cmd /c "... 2>&1"` merges **stderr** (where GCC/clang warnings + errors land) into stdout
  *inside cmd*, avoiding Windows PowerShell 5.1 wrapping native stderr lines as
  `NativeCommandError` noise.
- `Tee-Object` shows live output on the user's console and writes a logfile the agent tails
  (`wc -l`, `Read` with offset, `Select-String 'warning:|error:'`).
- Swap the `.bat` name and log name per flavor: `build_{m,c,l}_<ver>.log`. The agent does **not**
  launch these scripts itself — it only reads the teed log. The `.m`/`.c` Windows setups still
  need the user to drive CHOICE prompts + the SafeNet PIN at the console.


## Running the freshly built GeoDmsGuiQt.exe

An incremental build with msbuild drops the GUI at:

```
<repo>\bin\Release\x64\GeoDmsGuiQt.exe
```
and a Debug build at `<repo>\bin\Debug\x64\GeoDmsGuiQt.exe`.

**For grabbing user control, always launch it with a specific config `.dms` file as a command-line argument:**

```powershell
& '<repo>\bin\Release\x64\GeoDmsGuiQt.exe' '<path>\some_config.dms'
```

Why the explicit config matters:

- Launched **without** a config argument, the app comes up with an **empty project** (since the
  #1162 change; the old "Reopen last configuration?" confirmation dialog that used to block
  headless drivers at the splash screen is gone) — so nothing is loaded and the caption carries no
  config name. Passing the config is what makes the run reproducible.
- Passing a config makes it load that file directly and bring up the main window with a
  **recognisable caption** (`<config>.dms (aka ...) in <path> - GeoDms <ver> ...`), which is
  how you confirm you're driving the right instance.

```powershell
Get-Process GeoDmsGuiQt -ErrorAction SilentlyContinue | Stop-Process -Force
& '<repo>\bin\Release\x64\GeoDmsGuiQt.exe' '<path>\some_config.dms'
```

For headless feature verification (capture the exact command an action launches, drive
test-script verbs) use the `/L<logfile> /T<scriptfile> <config>` form instead of clicking.


## Documenting a behaviour change: the wiki

The user-facing documentation is the **GitHub wiki**, checked out beside this repo as
**`..\GeoDMS.wiki`** (`ObjectVision/GeoDMS.wiki.git`; `GeoDMS_Academy.wiki` is a separate
one). It is a normal git clone: edit the `.md` pages, commit locally, **never push** (same rule
as every repo here).

**Always `git pull` the wiki before editing a page.** Other people write to the same `main`
branch from other machines, so an edit made on a stale checkout turns into a merge conflict that
someone has to resolve by hand — including conflict markers landing inside a page. Pull first,
then edit.

**A change that alters observable behaviour is not finished when it builds and the tests pass.**
Semantics that a modeller can notice — a new or changed notation, a property that starts warning
or erroring, a check that now fires where it did not, a rule about what a storage records or what
a reader may declare — belongs on the wiki in the same session, next to the code and the issue
debrief. Verifying a change tells you it works; the wiki is what makes it usable.

Conventions for the pages (the `geodms-wiki` skill has the details):

- **Reference, not a log.** A page describes how GeoDMS works now, in the present tense, as if
  it had always worked that way: no "Since GeoDMS 20.14.0" paragraphs, no account of the old
  behaviour, of what was wrong with it or of how it was found. A change rewrites the paragraph
  it affects. The history belongs in the issue and the release notes.
- **A version only in the `## since version` section** of an operator or property page, which
  names the release in which the operator, or a form of it, first appears. When a change makes
  a configuration fail that used to run, the page states the rule it now breaks and the release
  notes say that the rule is new.
- **Put it on the topic page**, not in a changelog: `IntegrityCheck.md`, `MMD.md`, `XY-order.md`,
  `Indirect-expression.md`, … Link between them with the wiki's own `[[Page-name]]` /
  `[[label|Page-name]]` syntax, and add the reverse link on the pages that should point back.
- **Keep the issue debrief and the wiki distinct**: the issue records what was wrong, how it was
  diagnosed and what was measured; the wiki records how GeoDMS works and what a modeller needs
  to know to use it.

## Plan documents: the status line moves with the status

The design and plan documents in the repository root, `doc/` and `doc/development/` open with a
status line. A commit that lands, finishes, drops or reverts work that such a document plans
changes that line in the same commit: dated, and naming the commit or the phase. The code audit
of 2026-09-27 found seven documents that said "no code changes yet", "uncommitted" or "deferred"
for work that had landed weeks earlier (PLN-A08); a reader picking work from them would have
redone it.

## A check may not make the code an order of complexity slower

A consistency check does not stay in the code when it makes the operation it checks a full order
of complexity worse, also when only a Debug build compiles it (`#if defined(MG_DEBUG)`, `assert`,
`dms_assert`). The usual form is a pass over n elements inside a step that runs n times, which
makes a linear loop quadratic. Such a check is allowed only for a while, when a new function is
being tested, and it comes out once that function is tested. A check that stays costs no more
than the work it checks: O(1) per step, or a single pass at the end, such as once per task group
in its destructor.

A battery of small cases hides that cost until a case with more data comes along. In
`tile_task_group` a Debug-only `CheckThis` added up an array with one entry per task each time a
task was handed out and each time one completed, under the global `s_TileTaskGroupsMutex`, which
made every `parallel_for` quadratic in its number of tasks (#1394). The testcase
`oper_point_in_polygon_edge_index`, with about 130 000 points in two tiles, then took about 230 s
in the Debug battery, 77 % of its limit of 300 s, against about 1 s in the Release battery.

## Build & headless-run gotchas

- **`'pwsh.exe' is not recognized` post-build line is noise.** A post-build event shells out to
  `pwsh.exe` (PowerShell 7), which may be absent (only Windows PowerShell `powershell.exe` is
  installed). When missing you'll see `'pwsh.exe' is not recognized as an internal or external
  command` after `… -> …\Geo.dll`, but msbuild still succeeds and the DLL is already written to
  its `OutDir` (`bin\<Config>\x64`). Treat the line as noise, not a build failure. (Install
  PowerShell 7 to silence it.)

- **`GeoDmsRun.exe` item paths are relative to the desktop root, and the config's top-level
  container *is* that root.** For `container foo { … export { … } }`, compute `/export`, not
  `/foo/export` — the wrapping container's name is not part of the path. A wrong prefix reports
  `the specified item '/foo/export' was not found`.

- **Since #1265 a Debug-build `dms_assert` reports itself and stops, with no dialog.** It writes
  `Assertion failed: <cond>, file …, line …` to stderr and to every open log, then breaks into the
  debugger if one is attached and otherwise exits 3 — in `GeoDmsGuiQt` as well as in `GeoDmsRun`,
  so a headless run of either ends instead of parking on a Retry/Ignore box while it keeps a handle
  on the build's `Dm*.dll` (which silently turns the next link into a skip — see the
  `batch\BuildSignAndCreateSetup.bat` guard). A plain CRT `assert` still dialogs under a debugger.
  To capture the assertion text + stack non-interactively, run under cdb and always kill stray
  `GeoDmsRun`/`cdb` before rebuilding:
  ```powershell
  & 'C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe' -c 'g;kn;q' `
      '<repo>\bin\Debug\x64\GeoDmsRun.exe' /L<logfile> <config>.dms /item/path
  ```
