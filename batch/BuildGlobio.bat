@echo off
setlocal
cd /d "%~dp0.."

REM Unset, Windows PowerShell builds its own module paths. Started from PowerShell 7 it would
REM inherit those of PowerShell 7 and not find Get-FileHash, which tools\deploy-globio-runtime.ps1
REM uses in the build.
set "PSModulePath="

set "CONFIG=%~1"
if not defined CONFIG set "CONFIG=Debug"
if /I not "%CONFIG%"=="Debug" if /I not "%CONFIG%"=="Release" (
    echo Usage: batch\BuildGlobio.bat [Debug^|Release]
    exit /b 2
)

if not defined GLOBIO_ENV_ROOT (
    echo GLOBIO_ENV_ROOT is not set. Point it at the environment locked by vcpkg-globio\environment.yml.
    exit /b 1
)
powershell -NoProfile -ExecutionPolicy Bypass -File tools\verify-vcpkg-manifests.ps1
if errorlevel 1 exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\verify-globio-environment.ps1 -GlobioRoot "%GLOBIO_ENV_ROOT%"
if errorlevel 1 exit /b 1

set "GLOBIO_MSBUILD="
for /f "delims=" %%M in ('powershell -NoProfile -ExecutionPolicy Bypass -File tools\find-globio-msbuild.ps1') do set "GLOBIO_MSBUILD=%%M"
if not defined GLOBIO_MSBUILD exit /b 1

set "PYTHON39_ROOT=%GLOBIO_ENV_ROOT%"
"%GLOBIO_MSBUILD%" all22.sln -t:build -p:Configuration=%CONFIG% -p:Platform=x64 -p:GeoDmsGlobio=true
exit /b %ERRORLEVEL%
