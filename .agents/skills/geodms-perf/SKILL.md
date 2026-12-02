---
name: geodms-perf
description: Investigating GeoDMS performance, on a single operator or on the full.py regression round. How to compare rounds per experiment (wall time and peak commit), how to rerun one full.py experiment or chain on any engine build without full.py, why a slower round is first checked by an interleaved A/B against a kept build before anything is bisected, keeping engine copies in %LocalDataDir%\GeoDMS_engine, measuring an operator change on a probe, which machine a figure comes from (the development machine and the regression machine differ and are never compared with each other), and where findings are recorded. Use when a regression round looks slower, when asked to measure or bisect a performance change, or before writing a timing into a commit, issue or release note.
---

# Investigating GeoDMS performance

Policy for builds and test runs is in geodms-build (ask first, check that the tree is quiet); this
skill is the measuring on top of it. The scripts are in `scripts/` beside this file; run them with a
Python 3.13 that has the harness's packages, since `run_exp.py` unpickles full.py's experiment files and
their class imports psutil and bokeh. Which Python that is on the machine at hand, and where it is, is
in the personal instructions of the agent on that machine (AGENTS.md, Machines and folders).

The scripts find this machine's folders in `scripts/machine_paths.py`, the way full.py finds them:

- The GeoDMS-Test working copy is `%TstDir%`, by default the folder `tst` beside the repository. Where
  the working copy is elsewhere, `set TstDir=<its folder>` first.
- full.py's result folders are in `%ResultsBaseDir%`, else in the `ResultsBaseDir` of
  `<TstDir>\batch\local_settings.json`, the file full.py itself reads, else in full.py's own default
  `C:\LocalData\GeoDMS_Test_Results`.
- The rest, the engine folder, results folder and local data that a round used, `run_exp.py` reads from
  the experiment's own environment (`GeoDmsPath`, `results_folder`, `GEODMS_DIRECTORIES_LOCALDATADIR`), so
  it redirects a `.m` round (`bin\Release\x64`), a `.c` round (`build\windows-x64-release\bin`) or one of an
  installed version alike.

## Every figure carries its machine

The regression rounds run on more than one machine, and the machines do not give comparable times:

| Machine | Memory | Role |
|---|---|---|
| development machine | 127 GB, 32 logical processors | builds run here, and other sessions share it |
| regression machine | 64 GB, Ryzen 9 5900X, 24 logical processors | dedicated, otherwise idle |

A model that commits more than the RAM (t641 commits up to 190 GB) pages on both, but differently, and
an effect seen on one has been absent on the other (`doc/performance-test.md`, 20.22.0 reading: the
t641.1 loss on the regression machine did not show on the development machine). So:

- Write the machine with every figure, by its role: in a table heading, a commit body, an issue, a
  release note ("on the development machine"). Which role the machine at hand has is in the personal
  instructions of the agent on it; `hostname` gives the name they use for it.
- Compare times only within one machine. A ratio across machines says nothing about the engine.
- A result folder of full.py does not record its machine in its name for the local rounds
  (`20_22_1_m`); the report and `doc/performance-test.md` do. Check before comparing two folders.

## Is it the engine? Interleaved A/B first

A slower full.py round is a hypothesis, not a regression. On 2026-09-28 a "t810 regression" was
bisected for hours and turned out to be machine drift (load from other sessions in the morning); on
2026-10-01 t020 took 6.4 min in a round against 3.1 min for 20.22.0, and an A/B of the same two builds
gave 219 to 226 s against 220 to 228 s. The round had run next to a disk scan of the agent's own. The
same 20.22.0 binary took 28.7 min for t641_1 in its round of 27-09 and 34.7 min in an A/B of 01-10: on
the development machine the spread between days is about 20 % for a model that commits more than the
RAM, more than any engine change of that release (`doc/performance-test.md`, the results of the
development machine, 20.22.1).

So before any bisect:

1. Keep the builds to compare as copies: `robocopy bin\Release\x64 %LocalDataDir%\GeoDMS_engine\<name> /E /XF *.pdb *.lib *.exp`.
   Name them after the commit (`head_d46a6e199`, `bisect_1ec17232f`). A copy outside `bin\` also keeps a
   long run from holding the DLLs that the next build wants to link.
2. Run the experiment on both, interleaved (A, B, A, B), with nothing else heavy on the machine:
   `run_exp.py` below. One pair is enough to see a factor; three are needed to quote a range.
3. Only when B is slower than A in every pair, bisect between them, again with kept copies, and refute
   by reading the diff before trusting a candidate that merely fits. A bisect checks out older commits,
   and with them older versions of these scripts, so run the scripts of main from a folder outside the
   working copy (`git archive --format=zip -o <folder>\scripts.zip origin/main:.claude/skills/geodms-perf/scripts`),
   with `PERF_OUT` and `TstDir` set; without `PERF_OUT`, `run_exp.py` stops there.

## Comparing rounds: durations.py

```
python scripts\durations.py 20_20_0_m 20_22_0_m 20_22_1_m
```

Wall time per experiment log (first to last timestamp) and the `Highest CommitCharge` of the process,
side by side, with totals. A folder name is looked up in the results base and then in its parent, which
is where the development machine keeps a round that was moved aside (`%LocalDataDir%\GeoDMS-Test\_aside_<label>_<date>`,
passed as `_aside_<label>_<date>`); an absolute path is taken as it is. Read the outliers against
`doc/performance-test.md` first: some are known, such as t405 at 5 to 6 min under the 20.20.0 deferral of commits (which cost 70 to 80 GB and was
removed in 20.22.0, #1259) against 13 to 16 min since, or a 0.2 min t720 in 20.22.0, which was a run
that failed early (#1285), not a fast one.

## Rerunning one experiment: run_exp.py

```
python scripts\run_exp.py [--dry-run] <label> <tag> <engine dir> <experiment> [<experiment> ...]
python scripts\run_exp.py 20_22_1_m t2000_A %LocalDataDir%/GeoDMS_engine/bisect_1ec17232f t2000_hestia_hWP_asl_statistics
python scripts\run_exp.py 20_22_1_m t641_B %LocalDataDir%/GeoDMS_engine/head_d46a6e199 t641_1_RSopen_MakeBaseData t641_2_RSopen_Allocatie "t641_2_RSopen_Allocatie@/t641_2_RSopen_Indicator_results/result_json"
python scripts\run_exp.py 20_22_1_m t101_A %LocalDataDir%/GeoDMS_engine/<regression machine>_1ec17232f "t101_network_od_pc4_dense@@statistics /netwerk/WegenMetLokaties/PC4/nr_orgNode"
```

It reads the experiment from `<label>`'s `.bin` files, so the command line and environment are exactly
what full.py used, and redirects the log, the local data (`fp_<tag>` beside the round's own, so
`%LocalDataDir%\runs\fp_<tag>`) and the results (`PERF_OUT`, default
`scratch\perf_runs\<tag>` in the working copy the script is in) per tag, so runs on different builds do not share
data. It prints `rc` and seconds per experiment and the metrics of every `*.result.json`, which is how a
changed result is told from a slower one; a metric that holds counts instead of a value (`n_total`,
`n_diff`: t101, t200, t300, ...) is printed whole. `--dry-run` loads the experiments and prints the
environment entries it changed, the folders it would delete and the command it would start, and touches
nothing; use it before a long chain on a machine where the scripts have not run yet. Traps it handles,
each of which cost a failed run:

- The configurations read their results folder from `<tmpFileDir>\results_folder.txt`, which full.py
  writes before a round, without a newline; without it the run stops at once with a StrStorageManager error.
- full.py's command is `"<dir>"/GeoDmsRun.exe ...`; through `cmd /c` that does not start. The script
  quotes the whole path and starts the process without a shell.
- Indicator steps (`t641_1_2_...`, `t641_2_RSopen_indicator`, `t405_*_2_...`) have no `.bin`; write them as
  `<experiment>@<items>`, the experiment whose environment they share with their own items.
- A bare item computes nothing (geodms-debug); `<items>` may start with a verb, as in
  `<experiment>@@statistics <item>`. The log is named after the first item that is not a verb, with its
  slashes as underscores (`t101_network_od_pc4_dense_netwerk_WegenMetLokaties_PC4_nr_orgNode.txt`).
- A round run before full.py gave each round its own local data (`<LocalDataDir>\runs\<label>`) is
  refused, since its data would be shared with every other run. Take the `.bin` of a round run since; the
  experiments are the same.
- A chain must run in order on one tag: t641_2 reads the base data t641_1 wrote under the same local data folder.
- Delete `%LocalDataDir%\runs\fp_<tag>` afterwards; a t641 chain leaves tens of GB.

Durations from the same scheduled round are comparable; durations of `run_exp.py` against a full.py
round are not quite (full.py samples the process with its profiler and runs experiments back to back).

## Per item: itemtimes.py

```
python scripts\itemtimes.py <log A> <log B> [n]
```

Lists the `} Updating::[[item]] (x secs)` lines of two logs by difference. Only items named on the
command line are logged that way, so to split an experiment, run it again with `run_exp.py` and the
sub-items as `@` items (`t020_polygons@/Ops/ManySmall/geos/ok /Ops/ManySmall/bg/ok ...`).

## A full.py round that measures the build you think it does

- full.py caches results per version label: a local build under an existing label reuses the cached
  `.bin` files ("reused and not recalculated"). Move `<label>` out of the results base and
  `%LocalDataDir%\runs\<label>` aside (`_aside_<label>_<date>`, never delete what another session may want
  to compare) and check that the new log has 0 such lines.
- Start it from an interactive scheduled task, so that it survives the agent app updating itself.
- Note in the result what else ran on the machine; a build, a battery or a disk scan of your own during
  the round invalidates its times, not its results.

## Measuring an operator change

For a change to one operator (the step 5 groups of `doc/code-audit-2026-09-27.md` are the worked
examples): a probe in `scratch\` at a size where the item takes well over 0.5 s, the inputs computed
beforehand in a warm-up item that has an IntegrityCheck, `@statistics` on the checks so the values can be
diffed exactly, three runs per build, interleaved against a kept copy of the parent build. Quote ranges,
not means, with the machine; state that the results are equal; record a change that measured no gain or
a loss in the audit finding instead of committing it.

## A hot loop whose speed depends on where its code lies

How fast a short inner loop runs can depend on where its code lies relative to the 64-byte blocks in
which an x86-64 processor fetches and decodes code. In #1399 the Float32 loop of `proximity`, 28 bytes
long, took 4.68 s on the probe when it started at 0 mod 64 and 6.97 s when it started at 48 mod 64 and so
ran across a block boundary, with the same source (development machine, 2026-11-30). A change anywhere else in the same
DLL moves the loop, so an operator can get tens of percent slower or faster between two builds without a
change to its own code. Suspect this when an interleaved A/B holds up and the operator's source did not
change between the two builds (`git diff <a> <b> -- <its files>` is empty).

Where a loop lies:

- `python -I scripts\find_bytes.py <dll> "<hex bytes>"` prints the section, RVA, virtual address and RVA
  mod 64 of every match of a byte pattern in the code sections, with `??` for a byte that may vary. Take the
  pattern from the first instructions of the loop; the docstring has the one of the Float32 proximity loop,
  which was found at 48 in the `Geo.dll` of 20.30.0.m and 20.30.0.g.
- `dumpbin /headers <dll>` lists the sections, and `dumpbin /disasm:nobytes /range:<va>,<va + n> <dll>`
  shows the code (dumpbin is in `VC\Tools\MSVC\14.50.35717\bin\Hostx64\x64` of Visual Studio 18). The
  loop starts at the target of its backward jump and ends with that jump.
- In the `DmGeo.dll` of 20.30.0.c neither that pattern nor any short loop with a `maxss` and a `mulss` in
  it was found, so where the loop lies in the CMake build is not known.

Pinning the place, so that only the loop's own function decides it:

- MSVC: put the loop in a function of its own with `__declspec(noinline) __declspec(code_seg(".name"))`,
  one function per section. Every section of a PE image starts on a page boundary, so the function starts
  there. With two functions in one section only the first is aligned, and their order is unspecified (it
  changed under LTCG). A section name in an image has at most 8 characters. Write the loop itself as a
  `__forceinline` template that the wrapper calls, so that it is compiled into the wrapper and lands in its
  section.
- gcc and clang: `[[gnu::noinline, gnu::aligned(64)]]` on the function aligns it within `.text`. Checked
  with a standalone g++ 13.3 test only, not in the Linux build of GeoDMS, and not with clang.
- The worked example is `POTENTIAL_HOT_LOOP` and `ProximityOfCell` in `geo/dll/src/Potential.cpp`, with the
  loop at 0 mod 64 in `.prox32`. The macro is local to that file; when a second loop needs it, move it to a
  shared header under `rtc` instead of copying it.
- Every call of the function costs a call that the inlined loop did not, so draw the boundary around a
  loop that does enough work per call (`ProximityOfCell` is called once per output cell and runs over the
  whole kernel, up to 201 x 201 cells).

What does not work with MSVC 14.50.35717:

- `[[msvc::align_function(64)]]`, which is undocumented, aligns the function within `.text` only without
  `/GL`. Under `/GL` and `/LTCG`, which the Release build uses (`DmsRelease.props`), the linker ignores it
  with warning C4736, whose text says that `/Gy` was not specified although the compile had `/Gy`.
- `__declspec(align(64))` and `alignas(64)` on a function give error C2024, `__declspec(align_function(64))`
  gives C2485, and `__declspec(dllexport)` does not change the alignment.
- `/SECTION:.name,ER,ALIGN=64` is refused for a DLL (LNK1137, with LNK4108); `ALIGN=4096` is accepted and
  changes nothing.

Measure the result as any operator change, with the interleaved probe, against the parent build and,
where one is kept, against a build with the loop at a bad place, and compare the statistics of every run.

## Where findings go

- `doc/performance-test.md`: the rounds, per machine under `## Results (<machine>), <version>`, and what
  explained an outlier. This is the memory of what is known to be slow and why.
- The commit body and the release note: the measurement of one change, with machine and range.
- The audit document: a change that was measured and not done.
- Keep this skill for the method; when a recipe or trap changes, update it in the same commit.
