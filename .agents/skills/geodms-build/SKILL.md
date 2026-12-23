---
name: geodms-build
description: Compiling GeoDMS on this shared working tree and running the per-change tests. Covers the one allowed incremental build (VS18 msbuild on all22.sln), what to check before starting because other sessions and Visual Studio use the same tree and the same bin folder, how to prove a build really ran, the test tiers from a headless probe up to the release suites, and what must never be done (single-project builds, edits to props files, improvised scripts). Use whenever an edit needs compiling or verifying, or when asked to build or to run tests.
---

# Building and testing on the shared tree

AGENTS.md holds the policy: build only through the committed solution or presets, never a
single project, never an improvised script. This skill is the operational side of that policy
on the development machine, where `<repo>` (AGENTS.md, Machines and folders) is one tree used at
the same time by the user in Visual Studio and by other agent sessions, all writing to the same
`bin\<Config>\x64`.

## Build in the main checkout `<repo>`, NEVER inside a worktree

A session may be started in a git worktree, a checkout of its own (Claude Code puts them under
`.claude\worktrees\<name>\`; other agents elsewhere). **Never build or
test there.** A worktree gets the tracked files only: no `vcpkg_installed`, and the `vcpkg`
submodule directory is empty. `tools\ensure-vcpkg.ps1` would take that as an unprovisioned tree
and bootstrap vcpkg plus every port from scratch — hours of compiling and gigabytes, into a
throwaway folder, while the real tree sits provisioned next door. There is also no second
`bin\<Config>\x64` worth having: the `Test*.bat` scripts, the GUI and the user's own workflow all
run out of the main checkout's.

So when the edits are in a worktree and they need compiling, do not build; carry them into
the main checkout first (`git diff > patch` + `git apply`, or merge the branch), after checking
the tree is quiet as below. Say so rather than building where you stand.

## Before you build: ask, then check that the tree is quiet

**Ask the user before a build, a debug session or a test run.** The process list only shows
what is running now; it does not show that another session is between two steps of a longer
piece of processing work, that a `tst` round is about to be started, or that the user is
about to hit F5 in Visual Studio, and a build that relinks `bin\Release\x64` under such work,
or a test run that keeps the DLLs busy while it wants to link, spoils that work without
telling anybody. So say what you intend to run and why, and wait for the go-ahead. That
holds for the first build of a session, for every build after a change to another module's
header, for `cdb` sessions, for the `testcases` battery and for anything in `batch\`; a
single headless probe on binaries that are already current is the one thing that needs no
separate ask. A go-ahead covers the round it was given for, not the rest of the session.

There is no lock. A second build interleaves writes into the same output folder, and a
running `GeoDmsRun` or `GeoDmsGuiQt` from `bin\Release\x64` holds a `Dm*.dll`, which turns
somebody's link step into a silent skip. Neither side gets an error that says so. So, right
before every build:

```powershell
Get-Process msbuild,cmake,cl,link,devenv,GeoDmsRun,GeoDmsGuiQt,cdb -ErrorAction SilentlyContinue |
  Select-Object Id,ProcessName,StartTime,Path
git diff --name-only
```

- Files in that diff you did not touch belong to someone else's work in progress. Their
  mtimes tell you whether that work is minutes or hours old.
- `MSBuild.exe /nodemode:1` processes with no children and no CPU are idle leftovers and may
  be killed (`taskkill /F /IM MSBuild.exe`); an msbuild without `/nodemode:` is a live build.
  `batch\BuildSignAndCreateSetup.bat` has the exact discrimination in a comment. A
  `cmake.exe` has no such idle mode: any running one is a build, and the guard of
  `batch\BuildSignAndCreateSetupCmake.bat` counts it so.
- A `GeoDmsGuiQt` from `bin\Release\x64` that is not yours: read its command line
  (`Get-CimInstance Win32_Process -Filter "Name='GeoDmsGuiQt.exe'"`), the config or log path
  names the issue it belongs to, and ask before killing it.
- If a build or a test is in flight, wait or ask. Never start a second one, whatever the
  configuration or flavour: the `DmClc`/`DmGeo` template units alone can exhaust RAM, and a
  test that reads DLLs while a link rewrites them produces garbage that looks like a
  regression in your own change (measured 2026-08-22: 209 of 209 testcases failing with exit
  0xC0000003 during someone else's link).
- If the user mentions running a setup script, finish or stop every build of yours first.

Build when the work needs it and you have checked this. Do not build speculatively, and do not
report results gathered while another build was running; rerun once the tree is quiet.

## The one incremental build

```powershell
Set-Location <repo>
$msbuild = "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe"
& $msbuild <repo>\all22.sln -p:Configuration=Release -p:Platform=x64 -nologo -m -nr:false -v:minimal `
  > <repo>\scratch\build_<topic>.log 2>&1
```

- VS18 (`\18\`) only. The VS2022 msbuild on this machine fails with MSB8020 on toolset v145.
- `-nr:false` always: without it the worker nodes stay resident for fifteen minutes and trip
  the setup script's concurrent-build guard hours later.
- Absolute paths for the solution and the log. The Bash and PowerShell tools share one
  working directory, and a `cd` in one silently moves the other; a redirect into a folder
  that does not exist kills the pipeline while the background task still reports exit 0.
- Long builds go in the background; a clean incremental build is a few minutes, a header
  change under `rtc` is much longer.
- `-p:Configuration=Debug` for the Debug build; same rules. GLOBIO uses
  `batch\BuildGlobio.bat Release` (its own `bin_GLOBIO`).
- Noise to ignore in the output: `MSB4011 GetGlobalProperties.task` import warnings,
  `'pwsh.exe' is not recognized` after a DLL is written, the `dxcompiler.dll`/`dxil.dll`
  windeployqt lines. A Debug build's QtDeploy step also fails now and then with `Cannot remove
  existing file ...\msvcp140_1d.dll: The process cannot access the file because it is being
  used by another process` and msbuild exits 1 (13 of the 20 Debug build logs in `scratch\` up
  to 2026-09-03); the exe was linked before that step, so check its mtime and carry on. The
  holder was not identified.

Prove the build ran before believing it: compare the mtime of `bin\Release\x64\GeoDmsRun.exe`
(and of the DLL your edit lives in) with the launch time. msbuild exits 0 on an up-to-date
no-op, and a background task exits 0 when its redirect failed. The setup script applies the
same staleness guard to itself.

After the build, hand the machine back clean: `taskkill /F /IM MSBuild.exe` for idle nodes,
and no `GeoDmsRun`, `cdb` or `WerFault` of yours parked on a dialog (see geodms-debug).

## Never

- `msbuild <module>\<proj>.vcxproj`, with or without `-p:SolutionDir`. It makes
  `$(SolutionDir)` the module's `dll\` folder and scatters `vcpkg_installed`, `vc_archives`
  and `vc_downloads` there (this is what contaminated `rtc\dll` twice).
- `ninja <target>`, `cmake --build --target <x>`: same rule for the CMake side.
- Editing `Directory.Build.props`, `DmsDef.props`, any `*.props`, `*.targets` or `.vcxproj`
  for build routing. A timestamp bump there invalidates the up-to-date check of every
  project and the user's next F5 rebuilds everything.
- `vcpkg integrate install`, a manual `vcpkg install`, a hand-cloned vcpkg. Provisioning is
  `tools\ensure-vcpkg.ps1` and `tools\vcpkg-toolchain.cmake`.
- Using `batch\BuildSignAndCreateSetup*.bat` as a dev build. Those are the release scripts;
  see geodms-release.
- Building or testing from a worktree checkout (`.claude\worktrees\<name>\` or any other), whatever the tool. See the
  top of this skill: an unprovisioned tree makes vcpkg rebuild the world into a throwaway
  folder. Move the change to the main checkout and build there.

If the build cannot be run exactly this way, stop and ask.

## The other flavours

- CMake Windows: `cmake --preset windows-x64-release` (or `-debug`), then `cmake --build`
  with no target, the way `batch\BuildSignAndCreateSetupCmake.bat` does it. The preset sets
  the toolchain, `tools/vcpkg-toolchain.cmake` over the in-repo `vcpkg`; never override
  `CMAKE_TOOLCHAIN_FILE` with the vcpkg that comes with Visual Studio, a different tool with
  another ABI, which makes the shared `vcpkg_installed` rebuild every time an `.m` and a `.c`
  build alternate. The configure step of the script adds
  `-DVCPKG_INSTALLED_DIR=<repo root>/vcpkg_installed` (the folder the msbuild build fills,
  triplet `x64-windows-v145`) and `-DCMAKE_PREFIX_PATH=C:/Qt/6.11.1/msvc2022_64`. The script
  runs the cmake that vcpkg pins (`vcpkg\vcpkg.exe fetch cmake` prints its path) and falls
  back to the one in Visual Studio only when that fails: the cmake version is an ABI input
  of every vcpkg port, and on 2026-08-09 a Visual Studio update that replaced its cmake broke
  every configure of an existing build folder. The output goes to
  `build\windows-x64-<config>\bin`, which the `TestCMake*Unit.bat` launchers test, so a `.c`
  build leaves `bin\Release\x64` alone. The setup script only configures when
  `CMakeCache.txt` is absent; a `CMakeLists.txt` edit forces the reconfigure.
- Linux: from WSL, `cd` to `<repo>` under `/mnt/c/`, presets `linux-x64-release` / `-debug`, same
  tree, no separate checkout. A file that WSL claims is missing over 9p may exist; verify
  from the Windows side before concluding anything. The preset `linux-x64-ubsan` is the
  release build with gcc's undefined-behaviour checks (`-fsanitize=undefined -g` on the
  engine's own code, without the `vptr` check, which does not link with hidden visibility;
  #1385), in `build/linux-x64-ubsan` with a `vcpkg_installed` of its own that the binary
  cache fills; it is never shipped. `batch/TestLinuxUbsan.sh` runs the Linux tests on it
  (below). No script builds the preset `linux-x64-debug`; `TestLinuxDebugUnit.sh` tests it with
  the steps of `TestLinuxReleaseUnit.sh` (#1388). Measured on this machine on 2026-11-25, from
  `/mnt/c`: configuring its folder again, last configured in August, took 8.4 min; compiling and
  linking everything 24 min, of which 11.7 min for the link of `libDmClc.so` (2.8 GB) by GNU ld,
  a link that ninja repeats after a change in `DmRtc`, so a change in one source file of `DmRtc`
  and one of `DmShv` took 19 min; and `TestLinuxDebugUnit.sh` 10 to 11 min, of which 8 min for
  the battery.
- GLOBIO compatibility (`.g`): `batch\BuildGlobio.bat Release` (or `Debug`), never an msbuild
  line of your own. It builds the same `all22.sln` with `-p:GeoDmsGlobio=true`, which
  `Directory.Build.props` turns into toolset v143 with MSVC 14.36.32532, the vc14 runtime
  that the GLOBIO conda environment pins; that is why the script calls the VS2022 msbuild,
  the one exception to the VS18 rule above. `GLOBIO_ENV_ROOT` must name the exact conda
  prefix locked by `vcpkg-globio\environment.yml` (the script refuses to start without it,
  and first checks the vcpkg manifests and that environment). Outputs go to
  `bin_GLOBIO\<Config>\x64`, objects to `obj_GLOBIO`, non-spatial packages to
  `vcpkg_installed_GLOBIO`, so a `.g` build does not overwrite `bin\Release\x64`; it does
  share the sources, the machine's RAM and, with a running `.m` build, the CPU. Never point
  it at the regular `vcpkg_installed` spatial stack. Tier 2 for it is
  `batch\TestGlobioReleaseUnit.bat` / `TestGlobioDebugUnit.bat`; the setup is
  `batch\BuildSignAndCreateSetupGlobio.bat` (geodms-release).
- One build at a time across all of these.

## Which test proves what

| Tier | What | Cost | Proves |
|---|---|---|---|
| S | `batch\run_source_checks.bat` | ~40 s, no build | the syntactic checks over the source: lock ceilings (`DMS_ENTERS`), token-registry lifetimes across sinks, ptr discipline, the MCP Registry entry (`python\mcp\server.json`) against the version and the README, and one argument per placeholder in every format call with a literal format |
| 0 | a headless `GeoDmsRun` probe with `@statistics` or an IntegrityCheck (geodms-debug) | seconds | the one thing you changed, on the data |
| 1 | `testcases\run_testcases.bat`; on Linux its twin `testcases/run_testcases.sh` | minutes, offline | the typed-function battery, ~600 configs, positives exit 0, `_neg` exit nonzero with the message of their `// EXPECT-FAILURE:` lines, exit 3 and a guard limit always fail |
| 2 | `batch\TestReleaseUnit.bat` / `TestDebugUnit.bat` (`.m`), `TestCMakeReleaseUnit.bat` / `TestCMakeDebugUnit.bat` (`.c`), `TestGlobioReleaseUnit.bat` / `TestGlobioDebugUnit.bat` (`.g`), `TestLinuxReleaseUnit.sh` / `TestLinuxDebugUnit.sh` (`.l`) | 5 to 15 min | the `tst` unit suite, plus tier 1 and (`.m`, `.g`) the XML and DMS round trips over its configurations (the DMS one also requires the `// EXPECT-DUMP:` fragments of a case in its dump), plus (Release) the shipped-content test |
| 3 | `python full.py -version <installed>` in `%TstDir%\batch` | hours | the project regressions; the only thing that trips threading, stack-pressure and meta-thread bugs |

Rules per tier:

- Tier S reads the sources only, so it needs no ask and no quiet tree: run it from a normal
  tool call after any edit to a lock, a `DMS_ENTERS`, a format call or an ownership edge, and
  before you commit. Every `Test*Unit.bat` launcher runs it first, and the four setup scripts
  run it before they wipe or build anything, so a red check stops a release. Until 2026-10-06
  only `analyze.bat` ran these checks and nothing ran `analyze.bat`: the first run found a
  ceiling that the #1284 commit of that day had declared over a whole function. A finding
  of `check-lock-ceilings.ps1` that the code does not have (it ties a declaration to the whole
  body that contains it) is answered by making the code say what it means, such as a small
  function for the section the declaration covers, not by switching the check off.
- Tier 1 runs from a normal tool call, after the ask above. Its logs land in `testcases\_out\`; per-case item
  overrides live in `testcases\fnrun_itemmap.txt`, default item `/checks`. Every case is held to 8 GB
  of commit and 300 s (`testcases\case_guard.ps1`; `-MaxCommitGB`, `-TimeoutSec`) and fails as
  `LIMIT(...)` when it reaches either, so running it against an older or kept build (bisecting) cannot
  take the machine's memory. A negative case passes only when it fails with its expected message:
  every fragment of its `// EXPECT-FAILURE:` lines must occur in a message of its `.out`, a
  `Failure:`, `Last ErrMsg:` or `[E]` line or a line that continues it, or it fails as
  `WRONG-FAILURE` (#1369). A new negative needs such a
  line, or it fails as `NO-EXPECT`; `testcases\expect_failure_missing.txt` lists any that have
  none, with the reason (AGENTS.md has the rules). On an older build a `WRONG-FAILURE` is often
  only a message that changed since; read the `.out` before calling it a regression. A case
  whose `.out` has `Caught at Main:` fails as `CAUGHT-AT-MAIN`: GeoDmsRun wrote an error to
  stderr that the `/L` log of the case lacks (#1384).
  On Linux, `bash testcases/run_testcases.sh [GeoDmsRun]` applies the same rules (#1384), with
  its logs in `testcases/_out_linux/`, or `testcases/_out_<preset>/` when `TestLinux*Unit.sh`
  runs it; a case with a line `// WINDOWS-ONLY: <reason>` is skipped there, and its memory
  limit is on resident memory, which it reads while the case runs, because Linux has no commit
  limit per process. Run from `/mnt/c` it does not see a wrong-case include (#1359).
- On the build of the preset `linux-x64-ubsan`, `bash batch/TestLinuxUbsan.sh [report folder]`
  runs the Linux tests (#1385): `TestLinuxReleaseUnit.sh linux-x64-ubsan` (the battery and
  the unit suite), `batch/TestShippedContent.sh`, `python/tst/UnitTests.py` and
  `python/tst/LinuxGdalCompatibility.py` in its five orders. A report of gcc's checks does not
  fail a test, so read `<report folder>/summary.txt` (default `~/geodms_ubsan`, never
  `/tmp`, which WSL empties when it stops): each reported place in the code once, with the
  tests and cases that reached it and its stack. Exit 0 is no failure and no report, 2 is
  reports only, 1 is a failed test. Run it in a visible console, as tier 2. Measured on this
  machine on 2026-11-23, from `/mnt/c`: configuring a new `build/linux-x64-ubsan` took
  18 min, most of it the vcpkg ports from the binary cache; compiling and linking everything,
  as after a change in a header under `rtc`, 31 to 33 min, against 13 for the release build,
  and a change in the CMake options adds a configure, 5.5 min for the release build; the output folder is
  4.6 GB, against 0.4 GB; and the tests took 60 to 62 min, of which 47 to 53 for the battery,
  which took 6.5 min on the release build in a round where the two ran one after the other.
  That build has 182 `-Wmaybe-uninitialized` warnings where the release build has none; they
  are compiler warnings, presumably for the code that the checks add, and no reports of
  undefined behaviour.
- Tier 2 must run in a visible console, never piped headless: the suite ends by launching
  Notepad++ on the result file and pausing, which hangs without a console. Register an
  interactive scheduled task (`schtasks /Create ... /IT` then `/Run`) and read the results
  from disk. Every launcher goes through `batch\run_unit_suite.bat`, which puts the `tst`
  batch folder on `PATH` (so `NoDefaultCurrentDirectoryInExePath` no longer skips the nested
  `unit.bat` call), exits 1 when no new aggregate appeared and 2 when the new aggregate lists
  a failing test, a line with `FAILED` or `not OK` in it; the launcher prints which of the
  two it was and exits 1 for either. The verdict is the aggregate
  `%LocalDataDir%\GeoDMSTestResults\unit\v<selector>.<flavour>_<stamp>.txt` (`vR64.off_`,
  `vGR64.g_`, `v20.19.1.g_`): it lists only failures, plus two `python ... OK` lines and one
  `shipped examples\testcases battery OK` line (the battery run from the build under test).
  A configuration's own test log words a failure as `... result: not OK`, and until
  2026-10-03 tst's `Instance.bat` copied that line into the aggregate without a `FAILED`
  line, which the gate then keyed on alone: the D64 round of 2026-10-03 07:30, four
  operator groups failing, exited 0, as did nine earlier aggregates since June. Both sides
  are fixed (the runner adds `FAILED`, the gate takes `not OK` too), but read the lines,
  not the exit code or the file size, before calling a round green. A per-test `.txt` under
  `unit\` is that test's log: empty is a pass, any text is a failure.
  `TestReleaseUnit.bat`, `TestCMakeReleaseUnit.bat` and `TestGlobioReleaseUnit.bat`
  also run `batch\TestShippedContent.bat`: first `TestShippedDms.bat`, the offline gate
  over every shipped `.dms` (the same one the setup scripts run before NSIS), then
  `grid_to_polygon.dms` over real data, which it downloads into an empty temporary
  `SourceDataDir` and rasterises (#1360); `[W] GEOS repairs an invalid polygon` lines there
  are expected, any `[E]` is not. The `.m` and `.c` setups run it on their output folder before NSIS. Its
  bash twin `batch\TestShippedContent.sh` is what the Linux setup runs before packaging, from
  a copy of the output folder on the Linux file system; it needs the
  network and the memory it names at its top, and fails without either. Both may be run by
  hand against an existing output folder; the third argument names the folder in which the
  temporary `SourceDataDir` is made (`%TEMP%`, `/tmp` by default). On the development machine on
  2026-11-17 the grid_to_polygon step, download included, took 12 s on Windows and 18 to 19 s
  in WSL, with a peak of about 12 GB on both. The `shipped_*.dms` cases read
  `library\` and `examples\` from the output folder, so an edit there is green only after
  a build has mirrored it. `TestGlobioReleaseUnit.bat 20.19.1`
  tests the installed `GeoDms20.19.1.g` instead of `bin_GLOBIO\Release\x64`; that is how the
  `.g` setup script calls it and how a released `.g` is re-tested without a rebuild.
- Tier 3 only with the user's explicit consent for that run. Use the Python 3.13 under the
  user's profile, launch from a scheduled task so the run survives this session and the
  agent app's self-update, never set `PYTHONUTF8`, quote `set "VAR=value"` in cmd
  one-liners, and resume an aborted round with a bare `-version` (a `-tests` argument wipes
  the caches). `%TstDir%\CLAUDE.md` has the rest.
- Why only tier 3 finds a thread, stack or meta-thread bug: the configurations of the lower
  tiers are small, with shallow supplier chains. `TreeItem::UpdateMetaInfo` and
  `TreeItem::SuspendibleUpdate` (`rtc/dll/src/tic/TreeItemMetaInfo.cpp`) move their work to a
  new thread with a 64 MB stack (`RunOnNewThreadWithStack`), which takes over the meta-thread
  role, only when less than 320 KB (327680 bytes) of the stack is left, and no case in `testcases\` or the unit
  suite is built to get that deep. So code on that path asserts `IsMetaThread()`, never
  `IsMainThread()`, which holds on the literal main thread only. #1102, such an assertion
  firing 152 times on a worker thread in t720 (the 2BURP project), was found by a full.py
  round; 0165494c9 then replaced `IsMainThread()` by `IsMetaThread()` throughout the
  meta-info, commit and scheduling code. Outside `shv\` and `qtgui\`, whose work runs on the
  GUI thread, and the implementation in `rtc/dll/src/act/MainThread.cpp`, no `IsMainThread()`
  call is left.
- Anything that reaches the network or real source data belongs in `TestShippedContent.bat`,
  not in `testcases\`.

Report what ran and what it showed, including a failing count, in the commit body and the
issue debrief (geodms-commit, geodms-issues).
