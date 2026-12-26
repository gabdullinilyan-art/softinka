param(
    [string]$NdkRoot = ''
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../scripts/find-ndk.ps1')
$NdkRoot = Find-AndroidNdk -RequestedRoot $NdkRoot
$toolBin = Join-Path $NdkRoot 'toolchains\llvm\prebuilt\windows-x86_64\bin'
$clang = Join-Path $toolBin 'clang.exe'
$readelf = Join-Path $toolBin 'llvm-readelf.exe'
$outputDirectory = Join-Path $PSScriptRoot 'out-root'
New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null
$outputBinary = Join-Path $outputDirectory 'agent'
& $clang --target=x86_64-linux-android28 -std=c11 -D_GNU_SOURCE -O2 -fPIE -pie `
    -Wall -Wextra -Werror '-Wl,--pack-dyn-relocs=none' `
    (Join-Path $PSScriptRoot 'agent.c') -o $outputBinary
if ($LASTEXITCODE -ne 0) { throw "Guest agent build failed ($LASTEXITCODE)" }
& $readelf -h $outputBinary
if ($LASTEXITCODE -ne 0) { throw 'ELF verification failed' }
Write-Output "Built $outputBinary"
