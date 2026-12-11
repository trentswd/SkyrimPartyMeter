[CmdletBinding()]
param(
    [string]$DependencyPrefix,
    [string]$BuildDirectory
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
if (!$DependencyPrefix) { $DependencyPrefix = Join-Path $projectRoot 'vcpkg_installed/x64-windows-static-md' }
if (!$BuildDirectory) { $BuildDirectory = Join-Path $projectRoot 'build' }
$prefix = (Resolve-Path -LiteralPath $DependencyPrefix).Path
$options = @('-S', $projectRoot, '-B', $BuildDirectory, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release', "-DCMAKE_PREFIX_PATH=$prefix")
$zlib = Join-Path $prefix 'lib/zs.lib'
if (Test-Path -LiteralPath $zlib) { $options += "-DZLIB_LIBRARY_RELEASE=$zlib" }

& cmake @options
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& cmake --build $BuildDirectory --target SkyrimPartyMeter
exit $LASTEXITCODE
