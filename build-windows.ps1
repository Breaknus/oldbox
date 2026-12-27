param(
    [ValidateSet("windows-vs2026", "windows-vs2022")]
    [string]$Preset = "windows-vs2026",
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release"
)

$ErrorActionPreference = "Stop"

function Find-VsToolchain {
    # Use the CMake that ships with Visual Studio 2026, exactly like the
    # Developer PowerShell / "Open Folder" integration does.  Returns the VS
    # install path (may be empty) and the cmake.exe to drive (falls back to
    # whatever "cmake" is on PATH).
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        return [pscustomobject]@{ Install = ""; CMake = "cmake" }
    }
    $install = & $vswhere -latest -version "[18.0,19.0)" `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath | Select-Object -First 1
    if (-not $install) {
        return [pscustomobject]@{ Install = ""; CMake = "cmake" }
    }
    $cmake = Join-Path $install "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if (-not (Test-Path $cmake)) { $cmake = "cmake" }
    return [pscustomobject]@{ Install = $install; CMake = $cmake }
}

function Get-LatestSubdir($path) {
    # Highest-versioned subdirectory name, or "" when the path does not exist.
    if (-not (Test-Path $path)) { return "" }
    return Get-ChildItem -Path $path -Directory |
        Sort-Object Name |
        Select-Object -Last 1 -ExpandProperty Name
}

$vs = Find-VsToolchain
$install = $vs.Install
$cmake = $vs.CMake
$config = $Configuration.ToLowerInvariant()

$ctest = Join-Path (Split-Path $cmake) "ctest.exe"
if (-not (Test-Path $ctest)) { $ctest = "ctest" }

$verLines = & $cmake --version
if ($LASTEXITCODE -ne 0) { throw "CMake not found" }
Write-Host "Using CMake: $cmake"
$verLines
$cmakeVer = ($verLines | Select-Object -First 1) -split "\s+" | Select-Object -Index 2

# Fingerprint the toolchain this configure will use (VS install, MSVC
# toolset, Windows SDK, CMake version).  A Visual Studio update retires the
# old MSVC/SDK versions, and a build tree configured with them then fails
# with confusing MSBuild errors (MSB8020, MSB8036).  When the fingerprint
# differs from the last configure, reconfigure with --fresh instead of
# trusting the stale cache.
$msvcToolset = if ($install) { Get-LatestSubdir (Join-Path $install "VC\Tools\MSVC") } else { "" }
$winSdk = Get-LatestSubdir (Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\Include")
$vsEnv = "$install;$msvcToolset;$winSdk;$cmakeVer"

$bindir = Join-Path "build" ($Preset -replace "^windows-", "")
$envFile = Join-Path $bindir ".oldbox-vsenv.txt"
$needFresh = $false
$oldEnv = $null
if (Test-Path $envFile) {
    $oldEnv = Get-Content $envFile | Select-Object -First 1
    if ($oldEnv -and ($oldEnv.Trim() -ne $vsEnv)) { $needFresh = $true }
} elseif (Test-Path (Join-Path $bindir "CMakeCache.txt")) {
    $needFresh = $true
}

Write-Host "[1/3] Configure: $Preset"
if ($needFresh) {
    Write-Host "Visual Studio toolchain changed since the last configure:"
    Write-Host "  was: $oldEnv"
    Write-Host "  now: $vsEnv"
    Write-Host "Discarding the stale configuration in $bindir with --fresh..."
    & $cmake --fresh --preset $Preset
    if ($LASTEXITCODE -ne 0) {
        Write-Host "--fresh is not supported by this CMake, retrying a plain configure..."
        & $cmake --preset $Preset
        if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
    }
} else {
    & $cmake --preset $Preset
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
}
New-Item -ItemType Directory -Force -Path $bindir | Out-Null
Set-Content -Path $envFile -Value $vsEnv

Write-Host "[2/3] Build: $Preset-$config"
& $cmake --build --preset "$Preset-$config"
if ($LASTEXITCODE -ne 0) { throw "CMake build failed" }

Write-Host "[3/3] Test"
& $cmake --build --preset "$Preset-$config" --target oldbox_tests
if ($LASTEXITCODE -ne 0) { throw "Test build failed" }
& $ctest --preset "$Preset-$config" --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "CTest failed" }

$exeDir = Join-Path (Join-Path (Join-Path (Get-Location) "build") ($Preset -replace "windows-", "")) $Configuration
Write-Host "Build finished. Executables: $exeDir"
