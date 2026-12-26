param(
    [string]$NdkRoot = '',
    [string]$Python = 'python',
    [switch]$NoSerializerObservers,
    [switch]$EnableSkinChanger,
    [switch]$EnableAntiAim,
    [ValidatePattern('^[A-Za-z0-9_.-]+\.so$')]
    [string]$BinaryName = 'libso2_combined_arm64.so'
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../scripts/find-ndk.ps1')
$NdkRoot = Find-AndroidNdk -RequestedRoot $NdkRoot
$toolBin = Join-Path $NdkRoot 'toolchains/llvm/prebuilt/windows-x86_64/bin'
$clang = Join-Path $toolBin 'clang.exe'
$readelf = Join-Path $toolBin 'llvm-readelf.exe'
if (-not (Test-Path -LiteralPath $clang) -or -not (Test-Path -LiteralPath $readelf)) {
    throw "NDK clang/readelf not found at $toolBin"
}
$root = Split-Path -Parent $PSScriptRoot
$output = Join-Path $PSScriptRoot 'out'
New-Item -ItemType Directory -Force -Path $output | Out-Null
$binary = Join-Path $output $BinaryName
$featureFlags = @()
if ($NoSerializerObservers) { $featureFlags += '-DSO2_DISABLE_COMMAND_OBSERVERS=1' }
if (-not $EnableSkinChanger) { $featureFlags += '-DSO2_DISABLE_SKIN_CHANGER=1' }
if (-not $EnableAntiAim) { $featureFlags += '-DSO2_DISABLE_ANTI_AIM=1' }
& $clang --target=aarch64-linux-android28 -DSO2_COMBINED_HELPER @featureFlags -std=c11 -O2 -g `
    -fPIC -shared -fvisibility=hidden -mno-outline-atomics -Wall -Wextra -Werror `
    -Wformat=2 '-Wl,-z,relro,-z,now' '-Wl,-z,noseparate-code' `
    '-Wl,--no-undefined' '-Wl,--pack-dyn-relocs=none' `
    (Join-Path $root 'silent/silent_arm64.c') `
    (Join-Path $root 'silent/silent_core.c') `
    (Join-Path $root 'anti_aim/anti_aim_core.c') `
    (Join-Path $root 'anti_aim/anti_aim_runtime.c') `
    (Join-Path $root 'assets/asset_arm64.c') `
    (Join-Path $root 'assets/bundle_runtime.c') `
    (Join-Path $root 'assets/model_runtime.c') `
    (Join-Path $root 'assets/fog_runtime.c') `
    (Join-Path $root 'assets/sky_runtime.c') `
    (Join-Path $root 'feedback/feedback_runtime.c') `
    (Join-Path $root 'visibility/visibility_runtime.c') `
    (Join-Path $root 'anti_wall/anti_wall_runtime.c') `
    (Join-Path $root 'damage/damage_runtime.c') `
    (Join-Path $root 'common/readable_maps.c') `
    (Join-Path $root 'skin/skin_runtime.c') `
    (Join-Path $root 'knife/knife_runtime.c') `
    (Join-Path $root 'world/world_runtime.c') `
    (Join-Path $root 'grenade/grenade_runtime.c') `
    (Join-Path $root 'chams/chams_runtime.c') `
    -ldl -llog -lm -o $binary
if ($LASTEXITCODE -ne 0) { throw "Combined ARM64 helper build failed ($LASTEXITCODE)" }
& $readelf -h -d --dyn-syms $binary | Out-Null
if ($LASTEXITCODE -ne 0) { throw "ELF verification failed ($LASTEXITCODE)" }
$verifyFlags = @()
if ($NoSerializerObservers) { $verifyFlags += '--no-serializer-observers' }
& $Python -B (Join-Path $PSScriptRoot 'verify.py') $binary @verifyFlags
if ($LASTEXITCODE -ne 0) { throw "Combined symbol verification failed ($LASTEXITCODE)" }
if (Get-Command Get-FileHash -ErrorAction SilentlyContinue) {
    Get-FileHash -LiteralPath $binary -Algorithm SHA256
} else {
    $stream = [System.IO.File]::OpenRead($binary)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hash = [System.BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '').ToLowerInvariant()
        [pscustomobject]@{ Algorithm = 'SHA256'; Hash = $hash; Path = $binary }
    } finally {
        $sha.Dispose()
        $stream.Dispose()
    }
}
