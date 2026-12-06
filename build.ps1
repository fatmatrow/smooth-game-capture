# SPDX-License-Identifier: GPL-2.0-or-later
<#
  Builds the Smooth Game Capture OBS plugin.

    .\build.ps1             build only
    .\build.ps1 -Install    build, then copy into %ProgramData%\obs-studio\plugins
    .\build.ps1 -Test       also build and run the headless tests (blend with window and
                            display capture, audio sync, variable refresh, uncapped game)
    .\build.ps1 -Test -Package
                            test, then write the release zips and SHA256SUMS.txt to release\

  Needs Visual Studio 2022 Build Tools (C++ workload + Windows SDK) and an
  installed OBS Studio. libobs headers come from the OBS source zip in deps\,
  and obs.lib is generated from the installed obs.dll.
#>
param(
    [switch]$Install,
    [switch]$Test,
    [switch]$Package,
    [string]$ObsDir = "C:\Program Files\obs-studio",
    [string]$ObsVersion = "33.0.2",
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "RelWithDebInfo"
)

# Native tools write warnings to stderr; failures are caught via $LASTEXITCODE instead.
$ErrorActionPreference = "Continue"
$root = $PSScriptRoot
$deps = Join-Path $root "deps"
$pluginName = "smooth-game-capture"

# --- MSVC environment ---------------------------------------------------------
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio C++ build tools not found." }
$env:PATH = "$(Split-Path $vswhere);$env:PATH"   # vcvars looks for vswhere on PATH
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] }
}

# --- libobs headers -------------------------------------------------------------
$obsSrc = Join-Path $deps "obs-studio-$ObsVersion"
if (-not (Test-Path "$obsSrc\libobs\obs-module.h")) {
    New-Item -ItemType Directory -Force $deps | Out-Null
    $zipPath = Join-Path $deps "obs-studio-$ObsVersion.zip"
    if (-not (Test-Path $zipPath)) {
        Write-Host "Downloading OBS $ObsVersion source..."
        curl.exe -sSL -o $zipPath "https://github.com/obsproject/obs-studio/archive/refs/tags/$ObsVersion.zip"
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
    try {
        foreach ($e in $zip.Entries) {
            if ($e.FullName -like "obs-studio-$ObsVersion/libobs/*" -and $e.Name) {
                $dest = Join-Path $deps $e.FullName
                New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, $dest, $true)
            }
        }
    } finally { $zip.Dispose() }
}

# --- obs.lib from the installed obs.dll ----------------------------------------
$obsDll = Join-Path $ObsDir "bin\64bit\obs.dll"
$libDir = Join-Path $deps "obs-lib"
$obsLib = Join-Path $libDir "obs.lib"
if (-not (Test-Path $obsLib) -or (Get-Item $obsDll).LastWriteTime -gt (Get-Item $obsLib).LastWriteTime) {
    Write-Host "Generating obs.lib from $obsDll..."
    New-Item -ItemType Directory -Force $libDir | Out-Null
    $names = dumpbin /nologo /exports $obsDll | ForEach-Object {
        if ($_ -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]{8}\s+(\S+)') { $matches[1] }
    }
    if ($names.Count -lt 500) { throw "Only found $($names.Count) exports in obs.dll; something is wrong." }
    @("LIBRARY obs", "EXPORTS") + $names | Set-Content -Encoding ascii (Join-Path $libDir "obs.def")
    lib /nologo /def:"$libDir\obs.def" /out:$obsLib /machine:x64 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "lib.exe failed" }
}

# --- configure + build ------------------------------------------------------------
$build = Join-Path $root "build"
if ($build.Length -gt 100) {
    # MSVC cannot write .pdb files past MAX_PATH; build deep folders somewhere short.
    $build = Join-Path $env:TEMP "$pluginName-build"
}
$tests = if ($Test) { "ON" } else { "OFF" }
cmake -S $root -B $build -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DOBS_VERSION=$ObsVersion" "-DSGC_BUILD_TESTS=$tests"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
cmake --build $build
if ($LASTEXITCODE -ne 0) { throw "Build failed" }

$dll = Join-Path $build "$pluginName.dll"
Write-Host "Built $dll"

# --- headless end-to-end tests -------------------------------------------------
# 1. blend: captures a moving bar, checks every game frame is blended in and the
#    motion is even, and saves one output frame to test-output.bmp. Once with
#    window capture, once with the whole display (cropped to the test window).
# 2. audio sync: captures a window that flashes and beeps (needs an audio output
#    device), turns audio sync on halfway and checks how far the audio moved.
#    OBS's fixed audio buffering is used so its timestamps are always honoured.
# 3. variable refresh: captures a window with uneven 6-14 ms frame times and
#    checks the output against the plugin's method applied to the frames WGC
#    delivered. Then again with a game wandering between 80 and 120 fps.
if ($Test) {
    $bmp = Join-Path $root "test-output.bmp"
    $harness = Join-Path $build "sgc-harness.exe"
    $window = Join-Path $build "sgc-test-window.exe"
    $data = Join-Path $root "data"
    Push-Location (Join-Path $ObsDir "bin\64bit")   # libobs loads its renderer and data relative to here
    try {
        Write-Host "--- blend test (window capture)"
        & $harness $dll $data $window $bmp
        $blendExit = $LASTEXITCODE
        Write-Host "--- blend test (display capture)"
        & $harness $dll $data $window (Join-Path $env:TEMP "sgc-display-test.bmp") --seconds 10 --capture display
        $displayExit = $LASTEXITCODE
        Write-Host "--- audio sync test"
        & $harness $dll $data $window $bmp --seconds 16 --av toggle --buffering 100
        $syncExit = $LASTEXITCODE
        Write-Host "--- variable refresh (VRR) test"
        & $harness $dll $data $window $bmp --seconds 14 --vrr on
        $vrrExit = $LASTEXITCODE
        Write-Host "--- uncapped game test (80-120 fps, VRR)"
        & $harness $dll $data $window $bmp --seconds 14 --vrr on --fps 80-120
        $uncappedExit = $LASTEXITCODE
    } finally { Pop-Location }
    if ($blendExit -ne 0) { throw "Blend test (window capture) failed ($blendExit)" }
    if ($displayExit -ne 0) { throw "Blend test (display capture) failed ($displayExit)" }
    if ($syncExit -ne 0) { throw "Audio sync test failed ($syncExit)" }
    if ($vrrExit -ne 0) { throw "VRR test failed ($vrrExit)" }
    if ($uncappedExit -ne 0) { throw "Uncapped game test failed ($uncappedExit)" }
}

# --- install ----------------------------------------------------------------------
if ($Install) {
    $dest = Join-Path $env:ProgramData "obs-studio\plugins\$pluginName"
    New-Item -ItemType Directory -Force "$dest\bin\64bit", "$dest\data" | Out-Null
    Copy-Item $dll "$dest\bin\64bit\" -Force
    $pdb = Join-Path $build "$pluginName.pdb"
    if (Test-Path $pdb) { Copy-Item $pdb "$dest\bin\64bit\" -Force }
    Copy-Item (Join-Path $root "data\*") "$dest\data\" -Recurse -Force
    Write-Host "Installed to $dest (restart OBS to load it)"
}

# --- release packages -------------------------------------------------------------
# release\<name>-<version>-windows-x64.zip  extract into %ProgramData%\obs-studio\plugins
# release\<name>-<version>-pdb.zip          debug symbols (RelWithDebInfo only)
# release\<name>-<version>-source.zip       source code
# release\SHA256SUMS.txt
if ($Package) {
    if ($Config -eq "Debug") { throw "Package a RelWithDebInfo or Release build, not Debug." }
    if (-not $Test) { Write-Warning "Packaging without -Test: these release files have not been tested." }
    $cmakeLists = Get-Content -Raw (Join-Path $root "CMakeLists.txt")
    if ($cmakeLists -notmatch "project\(\s*$pluginName\s+VERSION\s+(\d+\.\d+\.\d+)") {
        throw "Could not read the version from CMakeLists.txt"
    }
    $version = $matches[1]
    $release = Join-Path $root "release"
    New-Item -ItemType Directory -Force $release | Out-Null
    Get-ChildItem $release -File | Where-Object { $_.Name -like "$pluginName-$version-*" -or $_.Name -eq "SHA256SUMS.txt" } |
        Remove-Item -Force

    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    function New-Entry([string]$path, [string]$entry) { [pscustomobject]@{ Path = $path; Entry = $entry } }
    # every file under $dir, named $prefix + its path relative to $dir
    function Get-TreeEntries([string]$dir, [string]$prefix) {
        $base = (Resolve-Path $dir).Path.TrimEnd('\') + '\'
        Get-ChildItem $dir -Recurse -File | Sort-Object FullName |
            ForEach-Object { New-Entry $_.FullName ($prefix + $_.FullName.Substring($base.Length).Replace('\', '/')) }
    }
    # Compress-Archive in Windows PowerShell 5.1 writes backslashes into entry names; build zips directly.
    function New-ReleaseZip([string]$path, [object[]]$files) {
        $zip = [System.IO.Compression.ZipFile]::Open($path, [System.IO.Compression.ZipArchiveMode]::Create)
        try {
            foreach ($f in $files) {
                [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                    $zip, $f.Path, $f.Entry, [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
            }
        } finally { $zip.Dispose() }
        Write-Host "Wrote $path ($($files.Count) files)"
        $path
    }

    $zips = @()
    $p = "$pluginName/"
    $pluginFiles = @(New-Entry $dll "${p}bin/64bit/$pluginName.dll") +
        @(Get-TreeEntries (Join-Path $root "data") "${p}data/") +
        @((New-Entry (Join-Path $root "LICENSE") "${p}LICENSE"), (New-Entry (Join-Path $root "README.md") "${p}README.md"))
    $zips += New-ReleaseZip (Join-Path $release "$pluginName-$version-windows-x64.zip") $pluginFiles

    $pdb = Join-Path $build "$pluginName.pdb"
    if (Test-Path $pdb) {
        $zips += New-ReleaseZip (Join-Path $release "$pluginName-$version-pdb.zip") @(New-Entry $pdb "$pluginName.pdb")
    } else { Write-Warning "No $pluginName.pdb (build with -Config RelWithDebInfo for symbols); skipping the pdb zip." }

    $s = "$pluginName-$version/"
    $sourceFiles = @()
    foreach ($d in "cmake", "data", "src", "tests") { $sourceFiles += @(Get-TreeEntries (Join-Path $root $d) "$s$d/") }
    foreach ($f in ".gitignore", "build.ps1", "CHANGELOG.md", "CMakeLists.txt", "LICENSE", "README.md") {
        $sourceFiles += New-Entry (Join-Path $root $f) "$s$f"
    }
    $zips += New-ReleaseZip (Join-Path $release "$pluginName-$version-source.zip") $sourceFiles

    $sums = $zips | ForEach-Object { "$((Get-FileHash $_ -Algorithm SHA256).Hash.ToLower())  $(Split-Path $_ -Leaf)" }
    [System.IO.File]::WriteAllText((Join-Path $release "SHA256SUMS.txt"), (($sums -join "`n") + "`n"))
    Write-Host "Wrote $(Join-Path $release 'SHA256SUMS.txt')"
}
