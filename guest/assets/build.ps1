param([string]$NdkRoot = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../scripts/find-ndk.ps1')
$NdkRoot = Find-AndroidNdk -RequestedRoot $NdkRoot
$compiler = Join-Path $NdkRoot 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$output = Join-Path $PSScriptRoot 'out'
New-Item -ItemType Directory -Force -Path $output | Out-Null
$binary = Join-Path $output 'libso2_assets_arm64.so'
& $compiler --target=aarch64-linux-android28 -std=c11 -O2 -g -fPIC -shared -fvisibility=hidden `
    -mno-outline-atomics -Wall -Wextra -Werror -Wformat=2 '-Wl,-z,relro,-z,now' `
    '-Wl,--no-undefined' '-Wl,--pack-dyn-relocs=none' `
    (Join-Path $PSScriptRoot 'asset_arm64.c') (Join-Path $PSScriptRoot 'bundle_runtime.c') `
    (Join-Path $PSScriptRoot 'model_runtime.c') (Join-Path $PSScriptRoot 'fog_runtime.c') `
    (Join-Path $PSScriptRoot 'sky_runtime.c') `
    (Join-Path $PSScriptRoot '../feedback/feedback_runtime.c') `
    (Join-Path $PSScriptRoot '../visibility/visibility_runtime.c') `
    (Join-Path $PSScriptRoot '../damage/damage_runtime.c') `
    (Join-Path $PSScriptRoot '../common/readable_maps.c') `
    (Join-Path $PSScriptRoot '../skin/skin_runtime.c') `
    -ldl -llog -lm -o $binary
if ($LASTEXITCODE -ne 0) { throw "Asset helper build failed: $LASTEXITCODE" }
Get-FileHash -LiteralPath $binary -Algorithm SHA256
