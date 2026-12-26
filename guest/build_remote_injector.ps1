param(
    [string]$NdkRoot = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../scripts/find-ndk.ps1')
$NdkRoot = Find-AndroidNdk -RequestedRoot $NdkRoot
$toolBin = Join-Path $NdkRoot 'toolchains\llvm\prebuilt\windows-x86_64\bin'
$clang = Join-Path $toolBin 'clang.exe'
$readelf = Join-Path $toolBin 'llvm-readelf.exe'
if (-not (Test-Path -LiteralPath $clang) -or -not (Test-Path -LiteralPath $readelf)) {
    throw "NDK clang/readelf not found at $toolBin"
}
$outputDirectory = Join-Path $PSScriptRoot 'out-root'
New-Item -ItemType Directory -Force -Path $outputDirectory | Out-Null
$output = Join-Path $outputDirectory 'remote_injector'
& $clang --target=x86_64-linux-android28 -std=c11 -D_GNU_SOURCE -O2 -fPIE -pie `
    -Wall -Wextra -Werror '-Wl,--pack-dyn-relocs=none' `
    (Join-Path $PSScriptRoot 'remote_inject.c') `
    (Join-Path $PSScriptRoot 'manualmap\elf_map.c') -ldl -o $output
if ($LASTEXITCODE -ne 0) { throw "Remote injector build failed ($LASTEXITCODE)" }
& $readelf -h $output
if ($LASTEXITCODE -ne 0) { throw 'ELF verification failed' }
& python (Join-Path $PSScriptRoot 'verify_remote_inject.py') $output
if ($LASTEXITCODE -ne 0) { throw 'Static injector verification failed' }
Write-Output "Built $output"

$manualOutput = Join-Path $outputDirectory 'remote_injector_manual'
& $clang --target=x86_64-linux-android28 -std=c11 -D_GNU_SOURCE -DSO2_MANUAL_ONLY `
    -O2 -fPIE -pie -ffunction-sections -fdata-sections -Wall -Wextra -Werror `
    -Wno-unused-function -Wno-unused-variable '-Wl,--gc-sections' `
    '-Wl,--pack-dyn-relocs=none' `
    (Join-Path $PSScriptRoot 'remote_inject.c') `
    (Join-Path $PSScriptRoot 'manualmap\elf_map.c') -o $manualOutput
if ($LASTEXITCODE -ne 0) { throw "Manual-only injector build failed ($LASTEXITCODE)" }
& python (Join-Path $PSScriptRoot 'verify_remote_inject.py') --manual-only $manualOutput
if ($LASTEXITCODE -ne 0) { throw 'Manual-only injector verification failed' }
Write-Output "Built $manualOutput"
