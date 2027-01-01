# Builds rdWallpapers-Setup-<version>.exe in installer\Output.
# 1. rdwallpapers.exe, Release, static C runtime, in build\release
# 2. rdwallpapers-ui.exe, Release (Tauri, no bundle)
# 3. Inno Setup 6
# Nothing is installed or run; the setup file is only built.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

$cmakeCmd = Get-Command cmake -ErrorAction SilentlyContinue
$cmakeCandidates = @(
    if ($cmakeCmd) { $cmakeCmd.Source }
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    'C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    'C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
)
$cmake = $cmakeCandidates | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (!$cmake) { throw 'CMake not found on PATH or in standard Visual Studio 2022 locations' }
if (!$iscc) { throw 'Inno Setup 6 (ISCC.exe) not found' }

$vcpkgPrefix = Join-Path $root 'vcpkg_installed\x64-windows'
if (!(Test-Path $vcpkgPrefix)) { throw "vcpkg dependencies not found at $vcpkgPrefix. Run vcpkg install first." }
if (!(Test-Path (Join-Path $root 'ui\node_modules'))) { throw 'ui\node_modules not found. Run npm install in ui\ first.' }

$release = Join-Path $root 'build\release'
if (!(Test-Path (Join-Path $release 'CMakeCache.txt'))) {
    & $cmake -S (Join-Path $root 'daemon') -B $release -G 'Visual Studio 17 2022' -A x64 `
        "-DCMAKE_PREFIX_PATH=$vcpkgPrefix" -DRDWALLPAPERS_BUILD_TESTS=OFF
    if ($LASTEXITCODE) { throw "CMake configure failed ($LASTEXITCODE)" }
}
& $cmake --build $release --config Release --target rdwallpapers
if ($LASTEXITCODE) { throw "rdwallpapers build failed ($LASTEXITCODE)" }

# Rust puts the full path of every source file in the program, which includes the Windows user name.
# These settings replace the ones in ui\src-tauri\.cargo\config.toml, so +crt-static is repeated.
$cargoHome = if ($env:CARGO_HOME) { $env:CARGO_HOME } else { Join-Path $env:USERPROFILE '.cargo' }
$rustupHome = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { Join-Path $env:USERPROFILE '.rustup' }
$oldFlags = $env:CARGO_ENCODED_RUSTFLAGS
$env:CARGO_ENCODED_RUSTFLAGS = @(
    '-C', 'target-feature=+crt-static',
    "--remap-path-prefix=$cargoHome=cargo", "--remap-path-prefix=$rustupHome=rustup", "--remap-path-prefix=$root=rdwallpapers"
) -join [char]0x1f
Push-Location (Join-Path $root 'ui')
try {
    npx tauri build --no-bundle
    if ($LASTEXITCODE) { throw "rdwallpapers-ui build failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
    $env:CARGO_ENCODED_RUSTFLAGS = $oldFlags
}

# Nothing that names this PC's user or folders may be shipped.
foreach ($program in @((Join-Path $release 'Release\rdwallpapers.exe'), (Join-Path $root 'ui\src-tauri\target\release\rdwallpapers-ui.exe'))) {
    $bytes = [IO.File]::ReadAllBytes($program)
    foreach ($text in @([Text.Encoding]::ASCII.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))) {
        foreach ($private in @($env:USERPROFILE, $root)) {
            if ($text.IndexOf($private, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw "$program contains the path $private" }
        }
    }
}

& $iscc (Join-Path $PSScriptRoot 'rdwallpapers.iss')
if ($LASTEXITCODE) { throw "Inno Setup failed ($LASTEXITCODE)" }
Get-ChildItem (Join-Path $PSScriptRoot 'Output') -Filter 'rdWallpapers-Setup-*.exe' | Select-Object Name, Length, LastWriteTime
