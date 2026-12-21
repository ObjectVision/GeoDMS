# Run the typed higher-order-function testcase suite through GeoDmsRun and classify
# each case as pass/fail.
#
#   Positives (no '_neg' part in the name) must exit 0.
#   Negatives ('_neg' as a part of the name,
#   followed by digits, '_' or the end, or
#   the 'defcheck' definition-check case)  must exit nonzero (they assert a rejection),
#                                          with the message they expect (below).
#   So oper_negate_unsigned is a positive, and fn_test_p2_neg1 and oper_modus_range_neg_part_set
#   are negatives.
#   Exit code 3 (a Debug assertion)        is ALWAYS a failure.
#
# A negative case states the message it is written to fail with, in one or more lines of its .dms
# that consist of a comment of the form
#     // EXPECT-FAILURE: <fragment>
# Each fragment must occur, as literal text (not a pattern) and in the same case, in a message of
# the case's output: a line that starts with 'Failure:', 'Last ErrMsg:' or '[E]', or one of the
# lines that continue it, up to the next line that starts with a timestamp ('['), with 'Context:'
# or with 'Update [[', or that starts another message. In the output of a Debug build, where the
# CRT copy of each line comes first, the console's copy behind it is read (ConvertFrom-DebugLine
# below). A fragment cannot span lines, and one line need not hold them all. Take a fragment from
# the first line of the message where it can; use a later line only for what only that line says,
# such as the list of signatures that follows
# 'Cannot find operator for these arguments:', or the item that a storage error names. A
# negative case whose fragments are all found passes as ok(neg); one that fails without one of them
# fails the run as WRONG-FAILURE, as it failed for a reason other than the one it was written for:
# a misspelled item, a syntax error in the configuration, an operator that the build under test
# does not have (#1369).
#
# expect_failure_missing.txt lists the negative cases that have no such line yet, each with the
# reason. A listed case is still judged on its exit code only, ok(neg,unchecked). A negative case
# that has no EXPECT-FAILURE line and is not listed fails the run as NO-EXPECT, so a new negative
# case comes with its expected message; a listed case that has one fails as LISTED-HAS-EXPECT, and
# a listed name that is no negative case as LISTED-UNKNOWN, so that the list only shrinks. An empty
# fragment, or an EXPECT-FAILURE line in a positive case, fails as BAD-EXPECT.
#
# GeoDmsRun reports an error that left one of its own calls of the DMS API through its exception
# translator, reportMsg in run/exe/src/MainRun.cpp, which writes it to stderr behind 'Caught at Main:'
# and not to the /L log of the case. A case whose output has such a line fails as CAUGHT-AT-MAIN,
# a positive as well as a negative, when it would otherwise pass. Until #1384 that was how the Linux
# engine reported an error caught inside a nested call, so this keeps that fixed; no case of the
# battery writes such a line on either platform.
#
# Per-config item overrides live in fnrun_itemmap.txt (one 'file.dms /item/path' per
# line); the default item is /checks (each positive config carries a /checks container
# whose IntegrityChecks fail the run if a computed value is wrong). Everything after the
# file name is passed to GeoDmsRun as it stands, so a line can name a command as well:
# 'file.dms @statistics /item' (#1270 asserts the exit code of such a request).
#
# Configs run SORTED BY FILE NAME, one GeoDmsRun invocation each. Cases are otherwise
# independent, but a round trip over a storage cannot be: the reading domain unit takes
# its size from the file while its meta info is determined, which is before any supplier
# of it can be updated, so the write cannot be ordered before the read inside one config.
# Such a pair is split over two configs whose names order them -- see
# stor_shp_ringclose_1_write.dms / stor_shp_ringclose_2_read.dms. Do not rename one half
# without the other.
#
# The cases' %LocalDataDir%, where those round trips keep their files (GeoDmsTestcases), is
# <OutDir>\LocalData, so that batteries run with different OutDirs at the same time neither read
# nor overwrite each other's files.
#
# A case with a line '// REMOVE-FIRST: <file name>' in its .dms has that file removed from
# <OutDir>\LocalData\GeoDmsTestcases before it runs, so that a file of an earlier round cannot make it
# pass without doing what it tests (#1426). Only a file name is taken, no folder.
#
# A case with a line '// NEEDS-FILE: <file name>' in its .dms runs only when that file is next to the
# exe, and is reported as skipped otherwise. It is for a case that needs a part one flavor does not
# ship, such as parquet.dll for the GDAL Parquet driver, which the GLOBIO build lacks. Only a file
# name is taken, no folder.
#
# A case with a line '// RESTRICTED-MODE: <what it shows>' in its .dms runs in restricted mode
# (#1356): with GEODMS_RestrictedMode=1 and GEODMS_directories_ExportDir=<OutDir>\Export, so that it
# may write only in <OutDir>\LocalData and in that export folder, and runs no command line. Every
# other case runs without either variable, whatever the caller's environment holds.
#
# A case with a line '// STACK-HANDOFF: <threshold in KB> <stack size in MB>' in its .dms runs with
# GEODMS_settings_StackHandoffThresholdKB and GEODMS_settings_HandoffThreadStackSizeMB set to those
# two numbers (PLN-A02), so that it reaches the hand-off to a new thread without a chain long enough
# to fill a stack of 64 MB. Every other case runs without either variable. A line of that kind
# without two numbers fails the case as BAD-STACK-HANDOFF.
#
# A case with a line '// RELATIVE-NAME: <what it shows>' in its .dms is started from the folder
# above the suite folder, with the configuration given by the relative name
# '<suite folder>/<file>.dms' instead of by its full path (#1407). Every other case gets its full path.
#
# Each case runs under the limits of case_guard.ps1: at most -MaxCommitGB of commit (default 8)
# and -TimeoutSec of wall clock (default 300); 0 switches a limit off. A case that reaches one is
# a failure, LIMIT(commit) or LIMIT(time), whatever its exit code and whether or not it is a
# negative: a runaway on an older exe (bisecting, a kept build) then ends at the limit instead of
# taking the machine's memory. A case's .out file holds its stdout and stderr as GeoDmsRun wrote
# them, plus a closing line naming the limit when one stopped it.
#
# Usage: run_testcases.ps1 -Exe <path\to\GeoDmsRun.exe> [-OutDir <logfolder>] [-MaxCommitGB <GB>] [-TimeoutSec <s>]
# Exit code: 0 if every case matched its expected outcome, 1 otherwise.
param(
    [Parameter(Mandatory)][string]$Exe,
    [string]$OutDir,
    [double]$MaxCommitGB = 8,
    [double]$TimeoutSec = 300
)
$here = $PSScriptRoot
if (-not $here) { $here = Split-Path -Parent $MyInvocation.MyCommand.Definition }
. (Join-Path $here 'case_guard.ps1')
if (-not $OutDir) { $OutDir = Join-Path $here '_out' }
$Exe = (Resolve-Path $Exe).Path
try { New-Item -ItemType Directory -Force $OutDir -ErrorAction Stop | Out-Null }
catch {
    # installed under Program Files: the suite dir is not writable - log to TEMP
    $OutDir = Join-Path $env:TEMP 'GeoDmsTestcases_out'
    New-Item -ItemType Directory -Force $OutDir | Out-Null
    "NOTE: logs go to $OutDir (suite folder not writable)"
}
$OutDir = (Resolve-Path $OutDir).Path

# GeoDMS takes the environment variable GEODMS_directories_LocalDataDir before the LocalDataDir setting.
$localDataDir = Join-Path $OutDir 'LocalData'
New-Item -ItemType Directory -Force $localDataDir | Out-Null
$prevLocalDataDir = $env:GEODMS_directories_LocalDataDir
$env:GEODMS_directories_LocalDataDir = $localDataDir -replace '\\', '/'

# the export folder of the cases that run in restricted mode; no other case gets restricted mode
$exportDir = Join-Path $OutDir 'Export'
New-Item -ItemType Directory -Force $exportDir | Out-Null
$prevRestrictedMode = $env:GEODMS_RestrictedMode
$prevExportDir = $env:GEODMS_directories_ExportDir
Remove-Item Env:GEODMS_RestrictedMode, Env:GEODMS_directories_ExportDir -ErrorAction SilentlyContinue
# the hand-off settings of the cases with a STACK-HANDOFF line; no other case gets them
$prevHandoffThreshold = $env:GEODMS_settings_StackHandoffThresholdKB
$prevHandoffStackSize = $env:GEODMS_settings_HandoffThreadStackSizeMB
Remove-Item Env:GEODMS_settings_StackHandoffThresholdKB, Env:GEODMS_settings_HandoffThreadStackSizeMB -ErrorAction SilentlyContinue

$map = @{}
$mapFile = Join-Path $here 'fnrun_itemmap.txt'
if (Test-Path $mapFile) {
    foreach ($line in Get-Content $mapFile) {
        $p = ($line.Trim()) -split '\s+'
        if ($p.Count -ge 2) { $map[$p[0]] = @($p[1..($p.Count-1)]) }
    }
}

# The negative cases without an EXPECT-FAILURE line, with the reason.
$uncheckedName = 'expect_failure_missing.txt'
$unchecked = @{}
$uncheckedFile = Join-Path $here $uncheckedName
if (Test-Path $uncheckedFile) {
    foreach ($line in Get-Content $uncheckedFile) {
        $t = $line.Trim()
        if (-not $t -or $t.StartsWith('#')) { continue }
        $p = $t -split '\s+', 2
        $unchecked[$p[0]] = if ($p.Count -gt 1) { $p[1] } else { '(no reason given)' }
    }
}
$expectPattern = '^\s*//\s*EXPECT-FAILURE:(.*)$'        # a line of a case's .dms, in this case
$restrictedPattern = '^\s*//\s*RESTRICTED-MODE:'         # a line of a case's .dms that runs it in restricted mode
$removeFirstPattern = '^\s*//\s*REMOVE-FIRST:(.*)$'      # a line of a case's .dms that names a file to remove before it runs
$needsFilePattern = '^\s*//\s*NEEDS-FILE:(.*)$'          # a line of a case's .dms that names a file the exe folder must hold
$stackHandoffPattern = '^\s*//\s*STACK-HANDOFF:(.*)$'    # a line of a case's .dms that sets the two hand-off settings
$relativeNamePattern = '^\s*//\s*RELATIVE-NAME:'          # a line of a case's .dms that starts it by a relative name
$stackHandoffValues = '^\s*(\d+)\s+(\d+)\s*$'            # what must follow it: the threshold in KB and the stack size in MB
$errorPattern  = '^(Failure:|Last ErrMsg:|\[E\])'       # a line of its output that starts a message
$msgEndPattern = '^(\[|\s*Context:|Update \[\[)'         # a line that ends the lines continuing a message
$caughtMarker  = 'Caught at Main:'                       # what GeoDmsRun's exception translator writes before an error
$utf8 = New-Object System.Text.UTF8Encoding $false

# A Debug build also writes each line of a message to the CRT output, and in the .out that copy comes
# first, on the same line as the console's copy: '[other]Error: <text>[E][<time>][1][other]<text>' for
# the first line of a message, 'Error: <text>   <text>' for a line that continues one. The console's
# copy is the line that a Release build writes, so that is the line the patterns above are applied to.
$consolePrefixPattern = '\[[^\]]\]\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\]\[\d+\]\['
$crtPrefixPattern     = '^(\[[a-z]+\])?[A-Za-z]+: '
function ConvertFrom-DebugLine([string]$line) {
    $m = [regex]::Match($line, $consolePrefixPattern)
    if ($m.Success -and $m.Index -gt 0) { return $line.Substring($m.Index) }
    $c = [regex]::Match($line, $crtPrefixPattern)
    if ($c.Success) {
        $rest = $line.Substring($c.Length)
        if ($rest.Length -ge 3 -and (($rest.Length - 3) % 2) -eq 0) {
            $k = ($rest.Length - 3) / 2
            if ($rest.Substring($k, 3) -ceq '   ' -and $rest.Substring(0, $k) -ceq $rest.Substring($k + 3)) { return '   ' + $rest.Substring($k + 3) }
        }
    }
    return $line
}

$results = @()
$negSeen = @{}
try {
    foreach ($cfg in Get-ChildItem (Join-Path $here '*.dms') | Sort-Object Name) {
        $name = $cfg.Name
        $stem = [IO.Path]::GetFileNameWithoutExtension($name)
        # typed: a one-element array leaves an if-expression as a bare string, which @-splats per character
        [string[]]$itemArgs = if ($map.ContainsKey($name)) { $map[$name] } else { '/checks' }
        $item = $itemArgs -join ' '
        $log  = Join-Path $OutDir "$stem.log"
        $out  = Join-Path $OutDir "$stem.out"
        $expects = @()
        $restricted = $false
        $relativeName = $false
        $stackHandoff = $null    # the two numbers of a STACK-HANDOFF line
        $badStackHandoff = $null # the text of a STACK-HANDOFF line without them
        $missingFiles = @()
        foreach ($l in [IO.File]::ReadAllLines($cfg.FullName, $utf8)) {
            if ($l -cmatch $expectPattern) { $expects += $Matches[1].Trim() }
            elseif ($l -cmatch $restrictedPattern) { $restricted = $true }
            elseif ($l -cmatch $relativeNamePattern) { $relativeName = $true }
            elseif ($l -cmatch $stackHandoffPattern) {
                $v = $Matches[1]
                if ($v -cmatch $stackHandoffValues) { $stackHandoff = @($Matches[1], $Matches[2]) } else { $badStackHandoff = $v.Trim() }
            }
            elseif ($l -cmatch $needsFilePattern) {
                $f = $Matches[1].Trim()
                if (-not $f -or $f -match '[\\/]|\.\.' -or -not (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $Exe) $f))) { $missingFiles += $f }
            }
            elseif ($l -cmatch $removeFirstPattern) {
                # a file of an earlier round that would let the case pass without doing what it tests (#1426)
                $f = $Matches[1].Trim()
                if ($f -and $f -notmatch '[\\/]|\.\.') { Remove-Item -LiteralPath (Join-Path $localDataDir "GeoDmsTestcases\$f") -ErrorAction SilentlyContinue }
            }
        }
        if ($missingFiles.Count) {
            $results += [pscustomobject]@{ config = $stem; verdict = 'skipped'; exit = ''; item = $item; detail = "no $($missingFiles -join ', ') next to the exe" }
            continue
        }
        if ($null -ne $badStackHandoff) {
            $results += [pscustomobject]@{ config = $stem; verdict = 'BAD-STACK-HANDOFF'; exit = ''; item = $item; detail = "STACK-HANDOFF needs a threshold in KB and a stack size in MB, not '$badStackHandoff'" }
            continue
        }
        if ($restricted) {
            $env:GEODMS_RestrictedMode = '1'
            $env:GEODMS_directories_ExportDir = $exportDir -replace '\\', '/'
        }
        if ($stackHandoff) {
            $env:GEODMS_settings_StackHandoffThresholdKB = $stackHandoff[0]
            $env:GEODMS_settings_HandoffThreadStackSizeMB = $stackHandoff[1]
        }
        $cfgArg = $cfg.FullName
        if ($relativeName) {
            Push-Location (Split-Path -Parent $here)
            $cfgArg = "$(Split-Path -Leaf $here)/$name"
        }
        try { $r = Invoke-GuardedRun $Exe (@("/L$log", $cfgArg) + $itemArgs) $out $MaxCommitGB $TimeoutSec $stem }
        finally {
            if ($relativeName) { Pop-Location }
            Remove-Item Env:GEODMS_RestrictedMode, Env:GEODMS_directories_ExportDir, Env:GEODMS_settings_StackHandoffThresholdKB, Env:GEODMS_settings_HandoffThreadStackSizeMB -ErrorAction SilentlyContinue }
        $code = $r.ExitCode
        $isNeg = ($stem -match '_neg\d*(_|$)') -or ($stem -eq 'fn_test_defcheck')
        if ($isNeg) { $negSeen[$stem] = $true }
        if ($r.Limit) { "LIMIT: ${stem}: $($r.Note)" } # straight away, so that a run which seemed to stall says why
        $detail = ''
        if ($r.Limit)                               { $verdict = "LIMIT($($r.Limit))" }
        elseif ($code -eq 3)                        { $verdict = 'ASSERT' }
        elseif ($isNeg -ne ($code -ne 0))           { $verdict = 'UNEXPECTED' }
        elseif (-not $isNeg) {
            if ($expects.Count)                     { $verdict = 'BAD-EXPECT'; $detail = 'a positive case with an EXPECT-FAILURE line' }
            else                                    { $verdict = 'ok' }
        }
        elseif ($expects -contains '')              { $verdict = 'BAD-EXPECT'; $detail = 'an EXPECT-FAILURE line without a fragment' }
        elseif ($unchecked.ContainsKey($stem)) {
            if ($expects.Count)                     { $verdict = 'LISTED-HAS-EXPECT'; $detail = "listed in $uncheckedName" }
            else                                    { $verdict = 'ok(neg,unchecked)' }
        }
        elseif (-not $expects.Count)                { $verdict = 'NO-EXPECT' }
        else {
            # the lines of every message: its first line, and the lines that continue it
            $errorLines = New-Object System.Collections.Generic.List[string]
            $inMessage = $false
            foreach ($raw in [IO.File]::ReadAllLines($out, $utf8)) {
                $l = ConvertFrom-DebugLine $raw
                if ($l -cmatch $errorPattern) { $errorLines.Add($l); $inMessage = $true; continue }
                if ($inMessage -and ($l -cmatch $msgEndPattern)) { $inMessage = $false }
                if ($inMessage) { $errorLines.Add($l) }
            }
            $missing = @()
            foreach ($f in $expects) {
                $found = $false
                foreach ($l in $errorLines) { if ($l.Contains($f)) { $found = $true; break } }
                if (-not $found) { $missing += $f }
            }
            if ($missing.Count) {
                $verdict = 'WRONG-FAILURE'
                $first = if ($errorLines.Count) { $errorLines[0] } else { '(none)' }
                if ($first.Length -gt 200) { $first = $first.Substring(0, 200) + '...' }
                $detail = "not found: '$($missing[0])'; first error line: $first"
            }
            else { $verdict = 'ok(neg)' }
        }
        if ($verdict -in 'ok', 'ok(neg)', 'ok(neg,unchecked)') {
            foreach ($l in [IO.File]::ReadAllLines($out, $utf8)) {
                $at = $l.IndexOf($caughtMarker, [StringComparison]::Ordinal)
                if ($at -lt 0) { continue }
                $msg = $l.Substring($at + $caughtMarker.Length).Trim()
                if ($msg.Length -gt 200) { $msg = $msg.Substring(0, 200) + '...' }
                $verdict = 'CAUGHT-AT-MAIN'
                $detail = "stderr has '$caughtMarker $msg'"
                break
            }
        }
        $results +=[pscustomobject]@{ config = $stem; verdict = $verdict; exit = $code; item = $item; detail = $detail }
    }
}
finally {
    $env:GEODMS_directories_LocalDataDir = $prevLocalDataDir # leave the caller's session as it was
    $env:GEODMS_RestrictedMode = $prevRestrictedMode
    $env:GEODMS_directories_ExportDir = $prevExportDir
    $env:GEODMS_settings_StackHandoffThresholdKB = $prevHandoffThreshold
    $env:GEODMS_settings_HandoffThreadStackSizeMB = $prevHandoffStackSize
}
foreach ($stem in $unchecked.Keys | Sort-Object) {
    if (-not $negSeen.ContainsKey($stem)) {
        $results += [pscustomobject]@{ config = $stem; verdict = 'LISTED-UNKNOWN'; exit = ''; item = ''; detail = "listed in $uncheckedName, but no negative case has this name" }
    }
}
$results | Format-Table config, verdict, exit, item -AutoSize | Out-String -Width 120
# @(): a single [pscustomobject] has no .Count in Windows PowerShell 5.1, so one bad case printed 'BAD='
$bad = @($results | Where-Object { $_.verdict -notin 'ok', 'ok(neg)', 'ok(neg,unchecked)', 'skipped' })
$skipped = @($results | Where-Object verdict -eq 'skipped')
if ($skipped.Count) { "SKIPPED=$($skipped.Count): $(($skipped | ForEach-Object { "$($_.config) ($($_.detail))" }) -join '; ')" }
Get-GuardSummary $MaxCommitGB $TimeoutSec
$negs = @($results | Where-Object { $negSeen.ContainsKey($_.config) })
"NEGATIVES=$($negs.Count): $(@($negs | Where-Object verdict -eq 'ok(neg)').Count) failed with their EXPECT-FAILURE message," +
" $(@($negs | Where-Object verdict -eq 'ok(neg,unchecked)').Count) listed in $uncheckedName and judged on the exit code only"
"TOTAL=$($results.Count) BAD=$($bad.Count)"
if ($bad.Count) {
    "FAILED CASES:"
    $bad | Format-Table config, verdict, exit, item -AutoSize | Out-String -Width 120
    foreach ($b in $bad | Where-Object detail) { "$($b.verdict) $($b.config): $($b.detail)" }
    $seen = @($bad | ForEach-Object verdict)
    if ($seen -contains 'WRONG-FAILURE')     { "A WRONG-FAILURE failed, but not with the message that its EXPECT-FAILURE lines expect: compare them with <config>.out in $OutDir." }
    if ($seen -contains 'NO-EXPECT')         { "A NO-EXPECT is a negative case without an EXPECT-FAILURE line: add one with a fragment of the message it is written to fail with." }
    if ($seen -contains 'LISTED-HAS-EXPECT') { "A LISTED-HAS-EXPECT has an EXPECT-FAILURE line and is still listed in ${uncheckedName}: remove its line there." }
    if ($seen -contains 'LISTED-UNKNOWN')    { "A LISTED-UNKNOWN is a name in $uncheckedName that is no negative case (any more): remove its line there." }
    if ($seen -contains 'CAUGHT-AT-MAIN')    { "A CAUGHT-AT-MAIN reported an error through GeoDmsRun's exception translator, which writes it to stderr behind '$caughtMarker' and not to the /L log: find the API call that let it through (#1384)." }
    exit 1
}
"ALL TESTCASES PASSED"
exit 0
