[CmdletBinding()]
param(
    [switch]$Guest,
    [string]$NdkRoot = '',
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo', 'MinSizeRel')]
    [string]$Configuration = 'Release',
    [string]$BuildDirectory = 'build',
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Max(1, [Math]::Min(4, [Environment]::ProcessorCount))
)

$ErrorActionPreference = 'Stop'
$projectDirectory = Split-Path -Parent $PSScriptRoot

if (-not (Test-Path -LiteralPath (Join-Path $projectDirectory 'CMakeLists.txt') -PathType Leaf)) {
    throw "CMakeLists.txt was not found in $projectDirectory"
}

function Find-VisualStudio {
    $programDirectories = @($env:ProgramFiles, ${env:ProgramFiles(x86)}) |
        Where-Object { $_ } | Select-Object -Unique

    foreach ($programDirectory in $programDirectories) {
        $vswhere = Join-Path $programDirectory 'Microsoft Visual Studio/Installer/vswhere.exe'
        if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) { continue }

        $records = & $vswhere -latest -prerelease -products '*' `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json -utf8
        if ($LASTEXITCODE -eq 0 -and $records) {
            $installation = @($records | ConvertFrom-Json) | Select-Object -First 1
            if ($installation -and $installation.installationPath) {
                return [pscustomobject]@{
                    Path = [string]$installation.installationPath
                    Major = ([version]$installation.installationVersion).Major
                }
            }
        }
    }

    # Standard installation directories also work when vswhere is unavailable.
    $versions = @(
        @{ Folder = '18'; Major = 18 },
        @{ Folder = '2026'; Major = 18 },
        @{ Folder = '2022'; Major = 17 },
        @{ Folder = '2019'; Major = 16 }
    )
    foreach ($version in $versions) {
        foreach ($programDirectory in $programDirectories) {
            $versionDirectory = Join-Path $programDirectory "Microsoft Visual Studio/$($version.Folder)"
            if (-not (Test-Path -LiteralPath $versionDirectory -PathType Container)) { continue }
            foreach ($edition in Get-ChildItem -LiteralPath $versionDirectory -Directory) {
                $vcvars = Join-Path $edition.FullName 'VC/Auxiliary/Build/vcvars64.bat'
                if (Test-Path -LiteralPath $vcvars -PathType Leaf) {
                    return [pscustomobject]@{ Path = $edition.FullName; Major = $version.Major }
                }
            }
        }
    }
    throw 'Visual Studio with the Desktop development with C++ workload was not found.'
}

$visualStudio = Find-VisualStudio
$generator = switch ($visualStudio.Major) {
    18 { 'Visual Studio 18 2026' }
    17 { 'Visual Studio 17 2022' }
    16 { 'Visual Studio 16 2019' }
    default { throw "Unsupported Visual Studio major version: $($visualStudio.Major)" }
}

$cmakeCommand = Get-Command cmake.exe -CommandType Application -ErrorAction SilentlyContinue |
    Select-Object -First 1
$cmake = if ($cmakeCommand) { $cmakeCommand.Source } else {
    Join-Path $visualStudio.Path 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
}
if (-not (Test-Path -LiteralPath $cmake -PathType Leaf)) {
    throw 'CMake was not found. Add cmake.exe to PATH or install the Visual Studio CMake tools.'
}

$buildPath = if ([IO.Path]::IsPathRooted($BuildDirectory)) {
    [IO.Path]::GetFullPath($BuildDirectory)
} else {
    [IO.Path]::GetFullPath((Join-Path $projectDirectory $BuildDirectory))
}
Write-Host "Configure: $generator, x64, $Configuration"
& $cmake -S $projectDirectory -B $buildPath -G $generator -A x64 `
    "-DCMAKE_GENERATOR_INSTANCE=$($visualStudio.Path)"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)." }

& $cmake --build $buildPath --config $Configuration --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)." }

if ($Guest) {
    & (Join-Path $PSScriptRoot 'build-guest.ps1') -NdkRoot $NdkRoot
}

Write-Host "Build complete: $(Join-Path $buildPath $Configuration)"
