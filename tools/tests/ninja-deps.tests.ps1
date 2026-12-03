$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
. (Join-Path $project 'tools/ninja-deps.ps1')

function Import-TestMsvcEnv {
    $cl = Get-Command cl.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cl -and $cl.Source -match '[\\/]x64[\\/]cl\.exe$') { return }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path -LiteralPath $vswhere) { & $vswhere -latest -products * -property installationPath 2>$null } else { $null }
    $vcvars = if ($vs) { Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat' } else { $null }
    if (-not $vcvars -or -not (Test-Path -LiteralPath $vcvars)) {
        throw 'ninja-deps tests: x64 cl.exe not on PATH and vcvars64.bat not found'
    }
    $envLines = & cmd /c "`"$vcvars`" >nul && set"
    if ($LASTEXITCODE) { throw "vcvars64.bat failed (exit $LASTEXITCODE)" }
    foreach ($line in $envLines) {
        if ($line -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2]) }
    }
}

function Get-RepoShowIncludesGuard {
    $cmake = [IO.File]::ReadAllText((Join-Path $project 'native/CMakeLists.txt'))
    $m = [regex]::Match($cmake, '(?ms)^(if\(MSVC AND CMAKE_GENERATOR MATCHES "\^Ninja"\).*?^endif\(\))')
    if (-not $m.Success) { throw 'Could not locate MSVC Ninja /showIncludes guard block in native/CMakeLists.txt' }
    $m.Groups[1].Value
}

function New-MiniProject([string]$SrcDir, [string]$GuardBlock) {
    $null = New-Item -ItemType Directory -Path $SrcDir -Force
    $utf8 = [Text.UTF8Encoding]::new($false)
    $cmake = @"
cmake_minimum_required(VERSION 3.25)
project(ninja_deps_probe LANGUAGES CXX)
$GuardBlock
add_library(probe_lib STATIC writer.cpp reader.cpp)
add_executable(probe_app main.cpp)
target_link_libraries(probe_app PRIVATE probe_lib)
"@
    [IO.File]::WriteAllText((Join-Path $SrcDir 'CMakeLists.txt'), ($cmake -replace "`r`n", "`n") + "`n", $utf8)
    [IO.File]::WriteAllText((Join-Path $SrcDir 'shared.h'), "#pragma once`n#include <cstddef>`nstruct Shared { int a = 1; };`n", $utf8)
    [IO.File]::WriteAllText((Join-Path $SrcDir 'writer.cpp'), "#include `"shared.h`"`nstd::size_t WriterSize() { return sizeof(Shared); }`n", $utf8)
    [IO.File]::WriteAllText((Join-Path $SrcDir 'reader.cpp'), "#include `"shared.h`"`nstd::size_t ReaderSize() { return sizeof(Shared); }`n", $utf8)
    $mainCpp = @"
#include <cstddef>
std::size_t WriterSize();
std::size_t ReaderSize();
int main() { return WriterSize() == ReaderSize() ? 0 : 1; }
"@
    [IO.File]::WriteAllText((Join-Path $SrcDir 'main.cpp'), ($mainCpp -replace "`r`n", "`n") + "`n", $utf8)
}

function Invoke-Checked([string]$Exe, [string[]]$ToolArgs) {
    $out = & $Exe @ToolArgs 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "$Exe $($ToolArgs -join ' ') failed (exit $LASTEXITCODE):`n$($out -join "`n")"
    }
    $out
}

Import-TestMsvcEnv
$ninja = Find-NinjaExecutable
if (-not $ninja) { throw 'ninja.exe not found' }
$guardBlock = Get-RepoShowIncludesGuard

Initialize-NinjaConsoleInterop
$origIn = [AtriumNinjaConsole]::GetConsoleCP()
$origOut = [AtriumNinjaConsole]::GetConsoleOutputCP()
$hasConsole = $origOut -ne 0

$temporary = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$fixtureRoot = Join-Path $temporary ('Atrium-ninja-deps-tests-' + [guid]::NewGuid().ToString('N'))
$expectedRoot = [IO.Path]::GetFullPath($fixtureRoot)
$null = New-Item -ItemType Directory -Path $fixtureRoot
$cases = 0

try {
    # Case 1: split console codepage (in=936, out=65001) must self-heal in CMake and recompile on header edit.
    if ($hasConsole) {
        $cases++
        $src = Join-Path $fixtureRoot 'split/src'
        $bld = Join-Path $fixtureRoot 'split/bld'
        New-MiniProject $src $guardBlock
        [void][AtriumNinjaConsole]::SetConsoleCP(936)
        [void][AtriumNinjaConsole]::SetConsoleOutputCP(65001)
        $null = Invoke-Checked 'cmake' @('-S', $src, '-B', $bld, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", '-DCMAKE_BUILD_TYPE=Release')
        $null = Invoke-Checked 'cmake' @('--build', $bld)
        Assert-NinjaDepsRecorded -BuildDir $bld -NinjaExe $ninja
        $summary = Get-NinjaDepsSummary -BuildDir $bld -NinjaExe $ninja
        if ($summary.Total -lt 3 -or $summary.Zero -ne 0) {
            throw "Case 1 expected >=3 deps targets with 0 zero-dep targets, got $($summary.Zero)/$($summary.Total)"
        }
        # Header ABI change without touching reader.cpp must rebuild reader.cpp.obj so WriterSize() == ReaderSize().
        Start-Sleep -Milliseconds 1200
        [IO.File]::WriteAllText((Join-Path $src 'shared.h'), "#pragma once`n#include <cstddef>`nstruct Shared { int a = 1; long long b = 2; };`n",
            [Text.UTF8Encoding]::new($false))
        $null = Invoke-Checked 'cmake' @('--build', $bld)
        $null = Invoke-Checked (Join-Path $bld 'probe_app.exe') @()
    }

    # Case 2: uniform CP936 console must remain healthy and not be corrupted by the UTF-8 guard.
    if ($hasConsole) {
        $cases++
        $src = Join-Path $fixtureRoot 'cp936/src'
        $bld = Join-Path $fixtureRoot 'cp936/bld'
        New-MiniProject $src $guardBlock
        [void][AtriumNinjaConsole]::SetConsoleCP(936)
        [void][AtriumNinjaConsole]::SetConsoleOutputCP(936)
        $null = Invoke-Checked 'cmake' @('-S', $src, '-B', $bld, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", '-DCMAKE_BUILD_TYPE=Release')
        $null = Invoke-Checked 'cmake' @('--build', $bld)
        Assert-NinjaDepsRecorded -BuildDir $bld -NinjaExe $ninja
        # Switching console to CP65001 must flag a prefix mismatch on a CP936-configured build dir when prefix is non-ASCII.
        $cp936Prefix = Get-RulesNinjaDepsPrefixBytes -RulesPath (Join-Path $bld 'CMakeFiles\rules.ninja')
        $isAscii = -not (@($cp936Prefix | Where-Object { $_ -ge 128 }).Count)
        [void][AtriumNinjaConsole]::SetConsoleCP(65001)
        [void][AtriumNinjaConsole]::SetConsoleOutputCP(65001)
        if (-not $isAscii) {
            $crossIssue = Get-NinjaBuildDepsIssue -BuildDir $bld -NinjaExe $ninja
            if (-not $crossIssue -or $crossIssue -notmatch 'msvc_deps_prefix') {
                throw "Case 2 expected cross-codepage prefix mismatch detection, got '$crossIssue'"
            }
        }
    }

    # Case 3: Enter-NinjaUtf8Console / Exit-NinjaUtf8Console synchronize to 65001 and restore cleanly.
    $cases++
    if ($hasConsole) {
        [void][AtriumNinjaConsole]::SetConsoleCP(936)
        [void][AtriumNinjaConsole]::SetConsoleOutputCP(936)
    }
    $state = Enter-NinjaUtf8Console
    try {
        if ($hasConsole -and ([AtriumNinjaConsole]::GetConsoleCP() -ne 65001 -or [AtriumNinjaConsole]::GetConsoleOutputCP() -ne 65001)) {
            throw 'Case 3 failed to switch console code pages to 65001'
        }
        $src = Join-Path $fixtureRoot 'utf8/src'
        $bld = Join-Path $fixtureRoot 'utf8/bld'
        New-MiniProject $src $guardBlock
        $null = Invoke-Checked 'cmake' @('-S', $src, '-B', $bld, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", '-DCMAKE_BUILD_TYPE=Release')
        $null = Invoke-Checked 'cmake' @('--build', $bld)
        Assert-NinjaDepsRecorded -BuildDir $bld -NinjaExe $ninja
    } finally {
        Exit-NinjaUtf8Console $state
    }
    if ($hasConsole -and ([AtriumNinjaConsole]::GetConsoleCP() -ne 936 -or [AtriumNinjaConsole]::GetConsoleOutputCP() -ne 936)) {
        throw 'Case 3 failed to restore console code pages after Exit-NinjaUtf8Console'
    }

    # Case 4: mojibake / missing prefix and #deps 0 detection.
    $cases++
    $state4 = Enter-NinjaUtf8Console
    try {
        $src = Join-Path $fixtureRoot 'corrupt/src'
        $bld = Join-Path $fixtureRoot 'corrupt/bld'
        New-MiniProject $src $guardBlock
        $null = Invoke-Checked 'cmake' @('-S', $src, '-B', $bld, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", '-DCMAKE_BUILD_TYPE=Release')
        $rulesPath = Join-Path $bld 'CMakeFiles\rules.ninja'
        $origRules = [IO.File]::ReadAllBytes($rulesPath)

        # Inject mojibake prefix and verify detection before build.
        $mojibake = [Text.Encoding]::UTF8.GetString([byte[]]@(
            0xE5, 0xA8, 0x89, 0xE3, 0x84, 0xA6, 0xE5, 0x89, 0xB0, 0x3A, 0x20,
            0xE9, 0x8D, 0x96, 0xE5, 0x91, 0xAD, 0xE6, 0x83, 0x88, 0xE9, 0x8F, 0x82, 0xE5, 0x9B, 0xA6, 0xE6, 0xAC, 0xA2, 0x3A, 0x20, 0x20
        ))
        $rulesText = [Text.Encoding]::UTF8.GetString($origRules)
        $brokenText = [regex]::Replace($rulesText, '(?m)^msvc_deps_prefix = .*$', "msvc_deps_prefix = $mojibake")
        [IO.File]::WriteAllBytes($rulesPath, [Text.Encoding]::UTF8.GetBytes($brokenText))
        $prefixIssue = Get-NinjaBuildDepsIssue -BuildDir $bld -NinjaExe $ninja
        if (-not $prefixIssue -or $prefixIssue -notmatch 'msvc_deps_prefix') {
            throw "Case 4a expected mojibake prefix issue, got '$prefixIssue'"
        }

        # Build with the broken prefix so Ninja records #deps 0, then restore rules.ninja only: #deps 0 must still fail.
        $null = Invoke-Checked 'cmake' @('--build', $bld)
        [IO.File]::WriteAllBytes($rulesPath, $origRules)
        $zeroIssue = Get-NinjaBuildDepsIssue -BuildDir $bld -NinjaExe $ninja
        if (-not $zeroIssue -or $zeroIssue -notmatch '#deps 0') {
            throw "Case 4b expected #deps 0 detection, got '$zeroIssue'"
        }
        $threw = $false
        try { Assert-NinjaDepsRecorded -BuildDir $bld -NinjaExe $ninja } catch { $threw = $true }
        if (-not $threw) { throw 'Case 4c expected Assert-NinjaDepsRecorded to throw on #deps 0 build dir' }

        # Empty prefix must also be caught.
        $emptyText = [regex]::Replace($rulesText, '(?m)^msvc_deps_prefix = .*$', 'msvc_deps_prefix = ')
        [IO.File]::WriteAllBytes($rulesPath, [Text.Encoding]::UTF8.GetBytes($emptyText))
        $emptyIssue = Get-NinjaBuildDepsIssue -BuildDir $bld -NinjaExe $ninja
        if (-not $emptyIssue -or $emptyIssue -notmatch 'missing msvc_deps_prefix') {
            throw "Case 4d expected missing msvc_deps_prefix detection, got '$emptyIssue'"
        }
    } finally {
        Exit-NinjaUtf8Console $state4
    }

    Write-Host "Ninja MSVC dependency guard regressions passed ($cases cases)."
} finally {
    if ($hasConsole) {
        if ($origIn -ne 0) { [void][AtriumNinjaConsole]::SetConsoleCP($origIn) }
        if ($origOut -ne 0) { [void][AtriumNinjaConsole]::SetConsoleOutputCP($origOut) }
    }
    $resolved = [IO.Path]::GetFullPath($fixtureRoot)
    if ($resolved -ne $expectedRoot -or -not $resolved.StartsWith($temporary, [StringComparison]::OrdinalIgnoreCase) -or
        -not [IO.Path]::GetFileName($resolved).StartsWith('Atrium-ninja-deps-tests-')) {
        throw 'Unexpected test cleanup path'
    }
    Remove-Item -LiteralPath $resolved -Recurse -Force -ErrorAction SilentlyContinue
}
exit 0
