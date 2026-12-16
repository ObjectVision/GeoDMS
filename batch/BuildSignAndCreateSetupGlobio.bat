@echo off
setlocal
cls

REM Build, package, sign, install, and test the GLOBIO-compatible G flavour.
REM It uses the normal all22.sln with /p:GeoDmsGlobio=true, which redirects
REM outputs and dependencies to bin_GLOBIO/obj_GLOBIO/vcpkg_installed_GLOBIO.
cd /d "%~dp0.."
set "geodms_rootdir=%CD%"

REM Unset, Windows PowerShell builds its own module paths. Started from PowerShell 7 it would
REM inherit those of PowerShell 7 and not find Get-FileHash, which tools\deploy-globio-runtime.ps1
REM uses in the build and below.
set "PSModulePath="

REM At Normal priority, whatever the console it is started from: see batch\RaisePriorityToNormal.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0RaisePriorityToNormal.ps1"

call "%geodms_rootdir%\GeoDmsVersion.cmd"
if not defined DMS_VERSION_MAJOR goto :version_failed
set "GeoDmsVersion=%DMS_VERSION_MAJOR%.%DMS_VERSION_MINOR%.%DMS_VERSION_PATCH%"
set "GeoDmsFlavor=g"
set "OUTPUT_DIR=%geodms_rootdir%\bin_GLOBIO\Release\x64"
set "INSTALLER=%geodms_rootdir%\distr\GeoDms%GeoDmsVersion%.g-Setup-x64.exe"
set "INSTALL_DIR=%ProgramFiles%\ObjectVision\GeoDms%GeoDmsVersion%.g"

if not defined GLOBIO_ENV_ROOT (
    echo *** ABORT: GLOBIO_ENV_ROOT is not set. Point it at the environment created from vcpkg-globio\environment.yml. ***
    goto :build_failed
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\verify-vcpkg-manifests.ps1"
if errorlevel 1 goto :build_failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\verify-globio-environment.ps1" -GlobioRoot "%GLOBIO_ENV_ROOT%"
if errorlevel 1 goto :build_failed
set "GLOBIO_MSBUILD="
for /f "delims=" %%M in ('powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\find-globio-msbuild.ps1"') do set "GLOBIO_MSBUILD=%%M"
if not defined GLOBIO_MSBUILD goto :build_failed

REM The G binding must compile and test against this environment's CPython 3.9,
REM not an unrelated system PYTHON39_ROOT.
set "PYTHON39_ROOT=%GLOBIO_ENV_ROOT%"
set "VCPKG_BINARY_SOURCES=clear;files,%geodms_rootdir%\vc_archives,readwrite"
set "VCPKG_DOWNLOADS=%geodms_rootdir%\vc_downloads"

cd ..
if not exist tst md tst
cd tst
git pull
if errorlevel 1 goto :build_failed
cd /d "%geodms_rootdir%"

for /f "delims=" %%T in ('powershell -NoProfile -Command "[DateTime]::Now.AddSeconds(-5).ToString('o')"') do set "BUILD_GATE_TIME=%%T"

powershell -NoProfile -Command "$b=(Resolve-Path -LiteralPath '%OUTPUT_DIR%' -EA SilentlyContinue); $hit=0; if($b){$p=($b.Path.TrimEnd('\')+'\').ToLower(); foreach($pr in (Get-Process GeoDmsRun,GeoDmsGuiQt -EA SilentlyContinue)){if($pr.Path -and $pr.Path.ToLower().StartsWith($p)){$hit=1}}}; exit $hit"
if errorlevel 1 (
    echo *** ABORT: GeoDmsRun/GeoDmsGuiQt is running from %OUTPUT_DIR%. Close it first. ***
    goto :build_failed
)

powershell -NoProfile -Command "$ps=@(Get-Process MSBuild -EA SilentlyContinue); if($ps.Count -eq 0){exit 0}; $c=@(Get-CimInstance Win32_Process -Filter (($ps.Id|%%{'ProcessId='+$_}) -join ' OR ') -EA SilentlyContinue); if(@($c|?{$_.CommandLine -notmatch '[-/]nodemode:'}).Count){exit 1}; exit 0"
if errorlevel 1 (
    echo *** WARNING: another MSBuild driver is running; concurrent builds can tear the G output. ***
    choice /M "Continue only if it targets another repository"
    if errorlevel 2 goto :build_failed
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\vcpkg-drift-check.ps1" -Triplet x64-windows-v143 -ManifestRoot "%geodms_rootdir%\vcpkg-globio" -InstallRoot "%geodms_rootdir%\vcpkg_installed_GLOBIO"
if errorlevel 1 if not errorlevel 2 (
    choice /C YN /T 30 /D Y /M "Continue with the G build"
    if errorlevel 2 goto :build_failed
)

REM The syntactic checks over the source tree (lock ceilings, token-registry lifetimes, ptr
REM discipline, format arguments): about forty seconds, before anything is wiped or built, so that
REM a failure leaves the previous build in place. batch\run_source_checks.bat says what each checks.
call "%~dp0run_source_checks.bat"
if errorlevel 1 goto :source_checks_failed

REM After the drift check, so that answering N there leaves the previous build in place (BAT-A34).
if exist "%OUTPUT_DIR%" rmdir /s /q "%OUTPUT_DIR%"

powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\patch-qtdeploy-targets.ps1"

:retry_build
"%GLOBIO_MSBUILD%" all22.sln -t:build -p:Configuration=Release -p:Platform=x64 -p:GeoDmsGlobio=true
if errorlevel 1 (
    choice /M "G build failed. Retry"
    if not errorlevel 2 goto :retry_build
    goto :build_failed
)

powershell -NoProfile -Command "if((Get-Item '%OUTPUT_DIR%\GeoDmsRun.exe').LastWriteTime -ge [DateTime]'%BUILD_GATE_TIME%'){exit 0}else{exit 1}"
if errorlevel 1 (
    echo *** ABORT: GeoDmsRun.exe was not freshly rebuilt. ***
    goto :build_failed
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\deploy-globio-runtime.ps1" -OutputDir "%OUTPUT_DIR%" -GlobioRoot "%GLOBIO_ENV_ROOT%"
if errorlevel 1 goto :build_failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\verify-python-binding.ps1" -OutputDir "%OUTPUT_DIR%" -VersionsFile "%geodms_rootdir%\python\PythonVersionsGlobio.txt"
if errorlevel 1 goto :build_failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\test-python-bindings.ps1" -OutputDir "%OUTPUT_DIR%" -VersionsFile "%geodms_rootdir%\python\PythonVersionsGlobio.txt"
if errorlevel 1 goto :build_failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\test-globio-coexistence.ps1" -OutputDir "%OUTPUT_DIR%" -GlobioRoot "%GLOBIO_ENV_ROOT%"
if errorlevel 1 goto :build_failed

REM The .dms content this build ships, tested from bin_GLOBIO before NSIS packages it
REM (GeoDMS-Test #24): every shipped examples\ and library\ file must be reached from a case
REM of the shipped examples\testcases battery, that copy must be the current one, and the
REM battery runs from the output folder. Offline, about a minute. The post-install launcher
REM below runs the same battery again from the installed copy, plus grid_to_polygon over the
REM real buurt map on the GLOBIO GDAL stack.
call "%~dp0TestShippedDms.bat" "%OUTPUT_DIR%"
if errorlevel 1 goto :shipped_failed

REM The PyPI wheel of the GLOBIO flavour (#1355): the distribution geodms-globio, for the CPython
REM of python\PythonVersionsGlobio.txt, made from %OUTPUT_DIR% into distr\ with copies of the conda
REM DLLs under names of their own, checked with twine, and installed in a fresh venv on the Python
REM of GLOBIO_ENV_ROOT, where python\tst\UnitTests.py --installed and GlobioCompatibility.py
REM --installed must pass in both import orders. It goes into the GitHub release with the setups,
REM and .github\workflows\pypi-upload.yml uploads it to PyPI when a full release is published.
powershell -NoProfile -ExecutionPolicy Bypass -File "%geodms_rootdir%\tools\make-and-test-wheels.ps1" -Flavour g -OutputDir "%OUTPUT_DIR%" -Dist "%geodms_rootdir%\distr" -Version %GeoDmsVersion% -GlobioRoot "%GLOBIO_ENV_ROOT%"
if errorlevel 1 goto :wheels_failed

REM The GPL of GeoDMS and the licence texts of the libraries this setup bundles (#1371), as in
REM BuildSignAndCreateSetup.bat. Here tools\setup_licences.py also maps the DLLs of the conda
REM environment of GLOBIO_ENV_ROOT, by content, to their package; the texts of the packages without
REM one of their own are kept in vcpkg-globio\licenses. It writes them with their table to
REM %OUTPUT_DIR%\licenses and stops on a binary without a known licence.
py -3 "%geodms_rootdir%\tools\setup_licences.py" stage --flavour g
if errorlevel 1 goto :licences_failed

if not exist distr md distr
cd nsi
"C:\Program Files (x86)\NSIS\makensis.exe" DmsSetupScriptX64-globio.nsi
if errorlevel 1 (
    cd ..
    goto :build_failed
)
cd ..
if not exist "%INSTALLER%" goto :setup_missing

REM No question before signing: the token asks for its PIN itself, and through Tee-Object the text
REM of a CHOICE prompt does not show, as choice writes it without a line end, so the run seemed to hang.
set "SIGNTOOL=C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\signtool.exe"
"%SIGNTOOL%" sign /debug /a /n "Object Vision" /fd SHA256 /tr http://timestamp.globalsign.com/tsa/r45standard /td SHA256 "%INSTALLER%"
if errorlevel 1 goto :build_failed

call "%~dp0UninstallGeoDms.bat" "%INSTALL_DIR%"
"%INSTALLER%" /S
if errorlevel 1 goto :unit_failed

REM The installed binaries against licenses\README.txt, in both directions, and the licence texts
REM it names (#1371).
py -3 "%geodms_rootdir%\tools\setup_licences.py" check --install "%INSTALL_DIR%"
if errorlevel 1 goto :installed_licences_failed

REM Post-install tests through the shared launcher (issue #1231), against the INSTALLED
REM GeoDms<ver>.g, i.e. what the setup just put on disk: the tst unit suite via
REM run_unit_suite.bat (which proves a NEW aggregate appeared and gates on a FAILED line
REM in it, where the old inline grep graded whatever the newest file happened to be), the
REM typed-HOF testcases battery, and TestShippedContent.bat. The launcher leaves echo on.
call "%~dp0TestGlobioReleaseUnit.bat" %GeoDmsVersion%
@echo off
if errorlevel 1 goto :unit_failed

echo === DONE: GeoDms%GeoDmsVersion%.g built, signed, installed, and tested ===
endlocal
exit /b 0

:installed_licences_failed
echo *** The installed binaries do not match licenses\README.txt; removing the installed build and setup. ***
goto :remove_install

:unit_failed
echo *** G post-install tests failed - unit suite, testcases battery or shipped content, see above; removing the installed build and setup. ***
:remove_install
call "%~dp0UninstallGeoDms.bat" "%INSTALL_DIR%"
if exist "%INSTALLER%" del /q "%INSTALLER%"
del /q "%geodms_rootdir%\distr\geodms_globio-%GeoDmsVersion%-*.whl" 2>nul
echo Removed the wheel distr\geodms_globio-%GeoDmsVersion%-*.whl
endlocal
exit /b 1

:wheels_failed
echo *** Wheel FAILED before packaging - NSIS, signing, install and unit tests skipped; see the output of tools\make-and-test-wheels.ps1 above ***
endlocal
exit /b 1

:shipped_failed
echo *** Shipped .dms content FAILED before packaging - see the table above and scratch\shipped_dms\ ***
endlocal
exit /b 1

:licences_failed
echo *** Licence texts FAILED before packaging - see the output of tools\setup_licences.py above ***
endlocal
exit /b 1

:version_failed
echo *** ABORT: GeoDmsVersion.cmd did not provide a version. ***
goto :build_failed

:setup_missing
echo *** ABORT: NSIS produced no %INSTALLER%. ***

:source_checks_failed
echo *** Source checks FAILED - nothing was wiped or built; the report above names each site ***
endlocal
exit /b 1

:build_failed
echo *** G build failed; packaging/install tests did not complete. ***
endlocal
exit /b 1
