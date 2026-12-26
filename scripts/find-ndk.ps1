function Find-AndroidNdk {
    param([string]$RequestedRoot)

    if ($RequestedRoot) {
        $candidate = [IO.Path]::GetFullPath($RequestedRoot)
        if (-not (Test-Path -LiteralPath (Join-Path $candidate 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'))) {
            throw "Android NDK clang was not found in $candidate"
        }
        return $candidate
    }

    $candidates = @($env:ANDROID_NDK_HOME, $env:ANDROID_NDK_ROOT)
    if ($env:LOCALAPPDATA) {
        $installed = Join-Path $env:LOCALAPPDATA 'Android/Sdk/ndk'
        if (Test-Path -LiteralPath $installed) {
            $candidates += Get-ChildItem -LiteralPath $installed -Directory |
                Sort-Object Name -Descending | Select-Object -ExpandProperty FullName
        }
    }
    if ($env:USERPROFILE) {
        $candidates += Join-Path $env:USERPROFILE 'Downloads/android-ndk-r27c'
    }
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath (Join-Path $candidate 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'))) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }
    throw 'Android NDK was not found. Pass -NdkRoot or set ANDROID_NDK_HOME.'
}
