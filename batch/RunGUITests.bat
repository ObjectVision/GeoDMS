@echo off
setlocal

REM This script now lives in <repo-root>\batch; geodms_rootdir is the repo root (parent
REM of this script's dir), used below to locate build\windows-x64-{debug,release}\bin.
cd /d "%~dp0.."
set "geodms_rootdir=%cd%"
REM TstDir: the GeoDMS-Test checkout. Set it to use another one; by default the tst folder
REM beside this repository, which is where run_unit_suite.bat looks as well.
if not defined TstDir for %%I in ("%geodms_rootdir%\..\tst") do set "TstDir=%%~fI"
REM LocalDataDir: read the GeoDMS "Local Machine" setting from the registry (the same
REM value GeoDmsGuiQt/GeoDmsRun use), so test results land where the exe reads/writes.
REM Fall back to the GeoDMS default C:\LocalData if the key is unset.
set "LocalDataDir="
for /f "tokens=2,*" %%a in ('reg query "HKCU\Software\ObjectVision\%COMPUTERNAME%\GeoDMS" /v LocalDataDir 2^>nul ^| find "LocalDataDir"') do set "LocalDataDir=%%b"
if not defined LocalDataDir set "LocalDataDir=C:\LocalData"
set ResultDir=%LocalDataDir%\GeoDMSTestResults
set ResultFileName=%ResultDir%\unit\gui_test_run.txt

set version=%1
if "%version%"=="" set version=CD64

if "%version%"=="CD64" set GeoDmsPath=%geodms_rootdir%\build\windows-x64-debug\bin
if "%version%"=="CR64" set GeoDmsPath=%geodms_rootdir%\build\windows-x64-release\bin

set GeoDmsQtCmdBase="%GeoDmsPath%\GeoDmsGuiQt.exe"
set GeoDmsRunCmdBase="%GeoDmsPath%\GeoDmsRun.exe"

if not exist "%ResultDir%\unit\gui" mkdir "%ResultDir%\unit\gui"
del "%ResultFileName%" 2>nul
echo GUI Test Run for %version% > "%ResultFileName%"

echo ===============================================
echo Running DPGeneral_missing_file_error (GUI part)
echo ===============================================
set ResultFolder=%LocalDataDir%\GeoDMSTestResults\Unit\GUI
if not exist "%ResultFolder%" mkdir "%ResultFolder%"
del "%ResultFolder%\DPGeneral_missing_file_error.tmp" 2>nul

set command=%GeoDmsQtCmdBase% /T%TstDir%\dmsscript\DPGeneral_missing_file_error.dmsscript /S1 /S2 /S3 %TstDir%\Unit\GUI\cfg\DPGeneral_missing_file_error.dms test_log
echo Command: %command%
%command%
REM Since #1239 the GUI exits 1 when its /T script reports an error; such a run did not do what the
REM comparison below assumes, so it fails the case whatever the comparison says.
set "GUI_RC=%ERRORLEVEL%"
echo GUI exit code: %GUI_RC%

echo ===============================================
echo Running DPGeneral_missing_file_error (compare)
echo ===============================================
set cmd2=%GeoDmsRunCmdBase% /S1 /S2 /S3 "%TstDir%\Unit\GUI\cfg\DPGeneral_missing_file_error.dms" test_log
echo Command: %cmd2%
%cmd2%
set "RUN_RC=%ERRORLEVEL%"
if not "%GUI_RC%"=="0" set "RUN_RC=1"
if %RUN_RC% EQU 0 (
    echo PASS: DPGeneral_missing_file_error
    echo PASS: DPGeneral_missing_file_error >> "%ResultFileName%"
    if exist "%ResultDir%\unit\gui\DPGeneral_MF_error.txt" (
        FOR /F "usebackq tokens=* delims=" %%x in ("%ResultDir%\unit\gui\DPGeneral_MF_error.txt") DO echo %%x
    )
) else (
    echo FAIL: DPGeneral_missing_file_error, GUI exit %GUI_RC%
    echo FAIL: DPGeneral_missing_file_error, GUI exit %GUI_RC% >> "%ResultFileName%"
)

echo.
echo ===============================================
echo Running DPGeneral_explicit_supplier_error (GUI)
echo ===============================================
del "%ResultFolder%\DPGeneral_explicit_supplier_error.tmp" 2>nul

REM Only the config and the item: a path after them was taken by the GUI as a further item to activate.
set command=%GeoDmsQtCmdBase% /T%TstDir%\dmsscript\DPGeneral_explicit_supplier_error.dmsscript /S1 /S2 /S3 %TstDir%\Unit\GUI\cfg\DPGeneral_explicit_supplier_error.dms test_log
echo Command: %command%
%command%
set "GUI_RC=%ERRORLEVEL%"
echo GUI exit code: %GUI_RC%

echo ===============================================
echo Running DPGeneral_explicit_supplier_error (compare)
echo ===============================================
set cmd2=%GeoDmsRunCmdBase% /S1 /S2 /S3 "%TstDir%\Unit\GUI\cfg\DPGeneral_explicit_supplier_error.dms" test_log
echo Command: %cmd2%
%cmd2%
set "RUN_RC=%ERRORLEVEL%"
if not "%GUI_RC%"=="0" set "RUN_RC=1"
if %RUN_RC% EQU 0 (
    echo PASS: DPGeneral_explicit_supplier_error
    echo PASS: DPGeneral_explicit_supplier_error >> "%ResultFileName%"
    if exist "%ResultDir%\unit\gui\DPGeneral_ES_error.txt" (
        FOR /F "usebackq tokens=* delims=" %%x in ("%ResultDir%\unit\gui\DPGeneral_ES_error.txt") DO echo %%x
    )
) else (
    echo FAIL: DPGeneral_explicit_supplier_error, GUI exit %GUI_RC%
    echo FAIL: DPGeneral_explicit_supplier_error, GUI exit %GUI_RC% >> "%ResultFileName%"
)

echo.
echo === Done ===
type "%ResultFileName%"
endlocal
