[CmdletBinding()]
param(
    [string]$NdkRoot = '',
    [string]$Python = 'python'
)

$ErrorActionPreference = 'Stop'
$projectDirectory = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'find-ndk.ps1')
$NdkRoot = Find-AndroidNdk -RequestedRoot $NdkRoot
$source = Get-Content -LiteralPath (Join-Path $projectDirectory 'CMakeLists.txt') -Raw
$version = [regex]::Match($source, 'OUTPUT_NAME\s+"so2_cheat_v(\d+)"')
if (-not $version.Success) { throw 'The DLL version was not found in CMakeLists.txt.' }
$binaryName = 'libso2_combined_v' + $version.Groups[1].Value + '_arm64.so'

& (Join-Path $projectDirectory 'guest/build_root_agent.ps1') -NdkRoot $NdkRoot
& (Join-Path $projectDirectory 'guest/build_remote_injector.ps1') -NdkRoot $NdkRoot
& (Join-Path $projectDirectory 'guest/combined/build.ps1') `
    -NdkRoot $NdkRoot -Python $Python -BinaryName $binaryName

Write-Host "Guest build complete: guest/combined/out/$binaryName and guest/out-root"
