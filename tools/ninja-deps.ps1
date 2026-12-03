# Shared Ninja + MSVC /showIncludes dependency guard dot-sourced by build.ps1 and lint-tidy.ps1.

function Initialize-NinjaConsoleInterop {
    if (-not ('AtriumNinjaConsole' -as [type])) {
        Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
public static class AtriumNinjaConsole {
    [DllImport("kernel32.dll")] public static extern uint GetConsoleCP();
    [DllImport("kernel32.dll")] public static extern uint GetConsoleOutputCP();
    [DllImport("kernel32.dll")] public static extern bool SetConsoleCP(uint wCodePageID);
    [DllImport("kernel32.dll")] public static extern bool SetConsoleOutputCP(uint wCodePageID);
}
'@
    }
}

function Enter-NinjaUtf8Console {
    Initialize-NinjaConsoleInterop
    $prevIn = [AtriumNinjaConsole]::GetConsoleCP()
    $prevOut = [AtriumNinjaConsole]::GetConsoleOutputCP()
    $changed = $false
    if ($prevOut -ne 0) {
        if ($prevIn -ne 65001) { [void][AtriumNinjaConsole]::SetConsoleCP(65001); $changed = $true }
        if ($prevOut -ne 65001) { [void][AtriumNinjaConsole]::SetConsoleOutputCP(65001); $changed = $true }
    }
    [pscustomobject]@{ InputCp = $prevIn; OutputCp = $prevOut; Changed = $changed }
}

function Exit-NinjaUtf8Console($State) {
    if (-not $State -or -not $State.Changed) { return }
    if ($State.InputCp -ne 0) { [void][AtriumNinjaConsole]::SetConsoleCP([uint32]$State.InputCp) }
    if ($State.OutputCp -ne 0) { [void][AtriumNinjaConsole]::SetConsoleOutputCP([uint32]$State.OutputCp) }
}

function Find-NinjaExecutable {
    $cmd = Get-Command ninja.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path -LiteralPath $vswhere) { & $vswhere -latest -products * -property installationPath 2>$null } else { $null }
    if ($vs) {
        $cand = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
        if (Test-Path -LiteralPath $cand -PathType Leaf) { return $cand }
    }
    $null
}

function Compare-ByteArrays([byte[]]$A, [byte[]]$B) {
    if ($null -eq $A -or $null -eq $B -or $A.Length -ne $B.Length) { return $false }
    for ($i = 0; $i -lt $A.Length; $i++) {
        if ($A[$i] -ne $B[$i]) { return $false }
    }
    $true
}

function Get-RulesNinjaDepsPrefixBytes([string]$RulesPath) {
    if (-not (Test-Path -LiteralPath $RulesPath -PathType Leaf)) { return $null }
    $raw = [IO.File]::ReadAllBytes($RulesPath)
    $key = [Text.Encoding]::ASCII.GetBytes('msvc_deps_prefix = ')
    $pos = 0
    while ($pos -lt $raw.Length) {
        $nl = [Array]::IndexOf($raw, [byte]10, $pos)
        $lineEnd = if ($nl -ge 0) { $nl } else { $raw.Length }
        $trimEnd = if ($lineEnd -gt $pos -and $raw[$lineEnd - 1] -eq 13) { $lineEnd - 1 } else { $lineEnd }
        $lineLen = $trimEnd - $pos
        if ($lineLen -ge $key.Length) {
            $match = $true
            for ($j = 0; $j -lt $key.Length; $j++) {
                if ($raw[$pos + $j] -ne $key[$j]) { $match = $false; break }
            }
            if ($match) {
                $valLen = $lineLen - $key.Length
                $out = [byte[]]::new($valLen)
                if ($valLen -gt 0) { [Array]::Copy($raw, $pos + $key.Length, $out, 0, $valLen) }
                return ,$out
            }
        }
        $pos = if ($nl -ge 0) { $nl + 1 } else { $raw.Length }
    }
    $null
}

function Get-ClShowIncludesPrefixBytes([string]$ClExe = '') {
    if (-not $ClExe) {
        $cmd = Get-Command cl.exe -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $cmd) { return $null }
        $ClExe = $cmd.Source
    }
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ('atrium-showinc-' + [Guid]::NewGuid().ToString('N'))
    $null = New-Item -ItemType Directory -Path $tmp
    try {
        [IO.File]::WriteAllText((Join-Path $tmp 'probe.h'), "`n", [Text.UTF8Encoding]::new($false))
        [IO.File]::WriteAllText((Join-Path $tmp 'probe.c'), "#include `"probe.h`"`n", [Text.UTF8Encoding]::new($false))
        $psi = [Diagnostics.ProcessStartInfo]::new($ClExe, '/nologo /showIncludes /c probe.c')
        $psi.WorkingDirectory = $tmp
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $proc = [Diagnostics.Process]::Start($psi)
        try {
            $errTask = $proc.StandardError.ReadToEndAsync()
            $ms = [IO.MemoryStream]::new()
            try {
                $proc.StandardOutput.BaseStream.CopyTo($ms)
                $proc.WaitForExit()
                $null = $errTask.GetAwaiter().GetResult()
                if ($proc.ExitCode -ne 0) { return $null }
                $raw = $ms.ToArray()
            } finally {
                $ms.Dispose()
            }
        } finally {
            $proc.Dispose()
        }
        $needle = [Text.Encoding]::ASCII.GetBytes('probe.h')
        $pos = 0
        while ($pos -lt $raw.Length) {
            $nl = [Array]::IndexOf($raw, [byte]10, $pos)
            $lineEnd = if ($nl -ge 0) { $nl } else { $raw.Length }
            $trimEnd = if ($lineEnd -gt $pos -and $raw[$lineEnd - 1] -eq 13) { $lineEnd - 1 } else { $lineEnd }
            $lineLen = $trimEnd - $pos
            if ($lineLen -ge $needle.Length) {
                $hasProbe = $false
                for ($i = $pos; $i -le $trimEnd - $needle.Length; $i++) {
                    $eq = $true
                    for ($k = 0; $k -lt $needle.Length; $k++) {
                        $b = $raw[$i + $k]
                        $n = $needle[$k]
                        if ($b -ne $n -and ($b -bor 0x20) -ne $n) { $eq = $false; break }
                    }
                    if ($eq) { $hasProbe = $true; break }
                }
                if ($hasProbe) {
                    for ($i = $pos; $i + 2 -lt $trimEnd; $i++) {
                        $c = $raw[$i]
                        $isAlpha = ($c -ge 65 -and $c -le 90) -or ($c -ge 97 -and $c -le 122)
                        if ($isAlpha -and $raw[$i + 1] -eq 58 -and $raw[$i + 2] -eq 92) {
                            $pLen = $i - $pos
                            $out = [byte[]]::new($pLen)
                            if ($pLen -gt 0) { [Array]::Copy($raw, $pos, $out, 0, $pLen) }
                            return ,$out
                        }
                    }
                }
            }
            $pos = if ($nl -ge 0) { $nl + 1 } else { $raw.Length }
        }
        $null
    } finally {
        Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Get-BuildNinjaCppSources([string]$BuildDir) {
    $map = @{}
    $buildNinja = Join-Path $BuildDir 'build.ninja'
    if (-not (Test-Path -LiteralPath $buildNinja -PathType Leaf)) { return $map }
    foreach ($line in [IO.File]::ReadLines($buildNinja)) {
        if ($line -match '^build\s+((?:[^:\s]|\$.)+\.cpp\.obj)\s*:\s+\S+\s+((?:[^|\s]|\$.)+)') {
            $obj = ($Matches[1] -replace '\$:', ':' -replace '\$ ', ' ' -replace '\$\$', '$').Replace('\', '/') -replace '^\./', ''
            $src = ($Matches[2] -replace '\$:', ':' -replace '\$ ', ' ' -replace '\$\$', '$')
            if (-not [IO.Path]::IsPathRooted($src)) { $src = Join-Path $BuildDir $src }
            $map[$obj.ToLowerInvariant()] = [IO.Path]::GetFullPath($src)
        }
    }
    $map
}

function Test-CppIncludesLocalHeader([string]$SourcePath) {
    if (-not $SourcePath -or -not (Test-Path -LiteralPath $SourcePath -PathType Leaf)) { return $false }
    [IO.File]::ReadAllText($SourcePath) -match '(?m)^\s*#\s*include\s*"'
}

function Get-NinjaDepsSummary([string]$BuildDir, [string]$NinjaExe) {
    if (-not $NinjaExe -or -not (Test-Path -LiteralPath (Join-Path $BuildDir '.ninja_deps') -PathType Leaf)) {
        return $null
    }
    $lines = & $NinjaExe -C $BuildDir -t deps 2>$null
    if ($LASTEXITCODE -ne 0) { return $null }
    $srcMap = Get-BuildNinjaCppSources $BuildDir
    $total = 0
    $expectedWithDeps = 0
    $zeros = [System.Collections.Generic.List[string]]::new()
    foreach ($line in @($lines)) {
        if ($line -match '^(\S.*?\.cpp\.obj):\s+#deps\s+(\d+)\b') {
            $obj = $Matches[1]
            $count = [int]$Matches[2]
            $total++
            $key = ($obj.Replace('\', '/') -replace '^\./', '').ToLowerInvariant()
            $src = $srcMap[$key]
            $needsDeps = if ($src) { Test-CppIncludesLocalHeader $src } else { $true }
            if ($needsDeps) {
                $expectedWithDeps++
                if ($count -eq 0) { $zeros.Add($obj) }
            }
        }
    }
    [pscustomobject]@{ Total = $total; ExpectedWithDeps = $expectedWithDeps; Zero = $zeros.Count; ZeroTargets = @($zeros) }
}

function Get-NinjaBuildDepsIssue([string]$BuildDir, [string]$NinjaExe = '', [string]$ClExe = '') {
    if (-not (Test-Path -LiteralPath $BuildDir -PathType Container)) { return $null }
    if (-not $NinjaExe) { $NinjaExe = Find-NinjaExecutable }
    $rulesPath = Join-Path $BuildDir 'CMakeFiles\rules.ninja'
    if (Test-Path -LiteralPath $rulesPath -PathType Leaf) {
        $expected = Get-ClShowIncludesPrefixBytes -ClExe $ClExe
        if ($null -ne $expected -and $expected.Length -gt 0) {
            $actual = Get-RulesNinjaDepsPrefixBytes -RulesPath $rulesPath
            if ($null -eq $actual -or $actual.Length -eq 0) {
                return 'missing msvc_deps_prefix in CMakeFiles/rules.ninja'
            }
            if (-not (Compare-ByteArrays $actual $expected)) {
                return 'msvc_deps_prefix in CMakeFiles/rules.ninja does not match cl.exe /showIncludes output'
            }
        }
    }
    $summary = Get-NinjaDepsSummary -BuildDir $BuildDir -NinjaExe $NinjaExe
    if ($summary -and $summary.ExpectedWithDeps -gt 0 -and $summary.Zero -gt 0) {
        return "$($summary.Zero)/$($summary.ExpectedWithDeps) compiled .cpp.obj targets with local headers have #deps 0"
    }
    $null
}

function Assert-NinjaDepsRecorded([string]$BuildDir, [string]$NinjaExe = '', [string]$ClExe = '') {
    if (-not $NinjaExe) { $NinjaExe = Find-NinjaExecutable }
    $issue = Get-NinjaBuildDepsIssue -BuildDir $BuildDir -NinjaExe $NinjaExe -ClExe $ClExe
    if ($issue) {
        throw "Ninja MSVC header dependency check failed in '$BuildDir': $issue"
    }
    $summary = Get-NinjaDepsSummary -BuildDir $BuildDir -NinjaExe $NinjaExe
    if ($NinjaExe -and (-not $summary -or $summary.ExpectedWithDeps -eq 0)) {
        throw "Ninja MSVC header dependency check failed in '$BuildDir': no compiled .cpp.obj dependency records found"
    }
}
