# Checks python/mcp/server.json, the entry of the GeoDMS MCP server in the MCP Registry (#1356),
# against the two files it has to agree with:
#
# 1. its version, and the version of its PyPI package, is the one of rtc/dll/src/RtcVersionNumbers.h;
# 2. python/mcp/README.md, which becomes the description on PyPI, has the line
#    <!-- mcp-name: <name> --> with the name of server.json. The registry reads that line on PyPI to
#    see that the package belongs to the entry, and compares it case-sensitively. A file on PyPI can
#    never be replaced, so a wrong line costs a release.
#
# Exit code: 1 if one of them differs; 0 otherwise.

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$server = Get-Content -LiteralPath (Join-Path $root 'python\mcp\server.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$readme = Get-Content -LiteralPath (Join-Path $root 'python\mcp\README.md') -Raw -Encoding UTF8
$header = Get-Content -LiteralPath (Join-Path $root 'rtc\dll\src\RtcVersionNumbers.h') -Raw

$version = ('MAJOR', 'MINOR', 'PATCH' | ForEach-Object {
    if ($header -notmatch "#define DMS_VERSION_$_\s+(\d+)") { throw "RtcVersionNumbers.h has no DMS_VERSION_$_" }
    $Matches[1]
}) -join '.'

$fail = 0
$found = @($server.version) + @($server.packages | ForEach-Object { $_.version })
if (@($found | Where-Object { $_ -cne $version }).Count) {
    Write-Host "FAIL: python\mcp\server.json has version $($found -join ' and '), RtcVersionNumbers.h has $version" -ForegroundColor Red
    $fail = 1
}
$line = "<!-- mcp-name: $($server.name) -->"
if (-not $readme.Contains($line)) {
    Write-Host "FAIL: python\mcp\README.md lacks the line $line" -ForegroundColor Red
    $fail = 1
}
if (-not $fail) { Write-Host "OK: $($server.name) $version" }
exit $fail
