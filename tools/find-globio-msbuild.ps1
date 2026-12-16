<#
.SYNOPSIS
    Prints the path of the MSBuild.exe that builds the GLOBIO flavour (.g).

.DESCRIPTION
    The G build compiles with the MSVC toolset that Directory.Build.props names in
    VCToolsVersion when GeoDmsGlobio is true. Any Visual Studio installation that has that
    toolset can build it: Visual Studio 2022, or Visual Studio 2026 with the component
    Microsoft.VisualStudio.Component.VC.14.36.17.6.x86.x64. Of those, the oldest
    installation is taken, so that installing a newer Visual Studio beside it does not
    change which MSBuild builds the G flavour.

    Used by batch\BuildGlobio.bat and batch\BuildSignAndCreateSetupGlobio.bat. Exits 1, with
    a message on stderr, when no installation has the toolset.
#>
$ErrorActionPreference = 'Stop'
$props = Join-Path (Split-Path -Parent $PSScriptRoot) 'Directory.Build.props'
$match = Select-String -LiteralPath $props -Pattern "<VCToolsVersion Condition=""'\`$\(GeoDmsGlobio\)' == 'true'"">([0-9.]+)<"
if (-not $match) {
    [Console]::Error.WriteLine("find-globio-msbuild: no VCToolsVersion for GeoDmsGlobio in $props.")
    exit 1
}
$toolset = $match.Matches[0].Groups[1].Value

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) {
    [Console]::Error.WriteLine("find-globio-msbuild: $vswhere not found; is Visual Studio installed?")
    exit 1
}
$installs = & $vswhere -all -products * -requires Microsoft.Component.MSBuild -format json | ConvertFrom-Json
foreach ($vs in ($installs | Sort-Object { [version]$_.installationVersion })) {
    $msbuild = Join-Path $vs.installationPath 'MSBuild\Current\Bin\amd64\MSBuild.exe'
    if ((Test-Path -LiteralPath (Join-Path $vs.installationPath "VC\Tools\MSVC\$toolset")) -and (Test-Path -LiteralPath $msbuild)) {
        Write-Output $msbuild
        exit 0
    }
}
[Console]::Error.WriteLine("find-globio-msbuild: no Visual Studio installation has MSVC $toolset. Install the component Microsoft.VisualStudio.Component.VC.14.36.17.6.x86.x64.")
exit 1
