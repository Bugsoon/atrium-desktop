# Removes this distribution only. Personal settings and widget layouts are retained.
param(
    [switch]$Confirmed,
    [switch]$Quiet,
    [string]$LegacyManifestPath = '',
    [string]$SystemStatePath = '',
    [string]$HideDesktopIconsRegPath = ''
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
if (-not ('AtriumUninstallNative' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class AtriumUninstallNative
{
    private delegate bool EnumWindowsProc(IntPtr hwnd, IntPtr lparam);
    private static readonly Guid FolderIdDesktop = new Guid("B4BFCC3A-DB2C-424C-B029-7FE99A87C641");
    [DllImport("user32.dll")] private static extern bool EnumWindows(EnumWindowsProc proc, IntPtr lparam);
    [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint processId);
    [DllImport("user32.dll")] private static extern bool PostMessage(IntPtr hwnd, uint msg, UIntPtr wparam, IntPtr lparam);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")] private static extern IntPtr SendMessageTimeout(
        IntPtr hwnd, uint msg, UIntPtr wparam, IntPtr lparam, uint flags, uint timeout, out UIntPtr result);
    [DllImport("shell32.dll")] private static extern int SHGetKnownFolderIDList(ref Guid rfid, uint flags, IntPtr token, out IntPtr pidl);
    [DllImport("shell32.dll")] private static extern void SHChangeNotify(int eventId, uint flags, IntPtr item1, IntPtr item2);
    [DllImport("ole32.dll")] private static extern void CoTaskMemFree(IntPtr pv);

    public static void PostCloseForUninstall(int pid)
    {
        var handles = new List<IntPtr>();
        EnumWindows((hwnd, _) =>
        {
            uint owner = 0;
            GetWindowThreadProcessId(hwnd, out owner);
            if (owner == (uint)pid) handles.Add(hwnd);
            return true;
        }, IntPtr.Zero);
        foreach (IntPtr hwnd in handles)
            PostMessage(hwnd, 0x8000 + 32, UIntPtr.Zero, IntPtr.Zero);
    }

    public static void RefreshDesktopShellView()
    {
        IntPtr pidl = IntPtr.Zero;
        Guid desktopId = FolderIdDesktop;
        if (SHGetKnownFolderIDList(ref desktopId, 0, IntPtr.Zero, out pidl) == 0 && pidl != IntPtr.Zero)
        {
            try { SHChangeNotify(0x00001000, 0x2000, pidl, IntPtr.Zero); }
            finally { CoTaskMemFree(pidl); }
        }
        IntPtr defView = IntPtr.Zero;
        IntPtr progman = FindWindowEx(IntPtr.Zero, IntPtr.Zero, "Progman", null);
        if (progman != IntPtr.Zero) defView = FindWindowEx(progman, IntPtr.Zero, "SHELLDLL_DefView", null);
        for (IntPtr worker = IntPtr.Zero; defView == IntPtr.Zero && (worker = FindWindowEx(IntPtr.Zero, worker, "WorkerW", null)) != IntPtr.Zero;)
            defView = FindWindowEx(worker, IntPtr.Zero, "SHELLDLL_DefView", null);
        if (defView != IntPtr.Zero)
        {
            UIntPtr unused;
            SendMessageTimeout(defView, 0x0111, (UIntPtr)0x7103, IntPtr.Zero, 0x0002, 500, out unused);
        }
    }
}
'@
}

function Get-StringSha256Prefix([string]$Text) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
        return ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace('-', '').Substring(0, 16)
    } finally { $sha.Dispose() }
}

function Get-FileSha256([string]$Path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
        $stream = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
        try { return ([BitConverter]::ToString($sha.ComputeHash($stream))).Replace('-', '').ToLowerInvariant() }
        finally { $stream.Dispose() }
    } finally { $sha.Dispose() }
}

function Normalize-ManifestRelPath([string]$Rel, [string]$RootDir) {
    if ([string]::IsNullOrWhiteSpace($Rel) -or [IO.Path]::IsPathRooted($Rel) -or
        $Rel.StartsWith('\') -or $Rel.StartsWith('/') -or $Rel.EndsWith('\') -or $Rel.EndsWith('/')) {
        throw "安装包清单路径无效：$Rel"
    }
    $norm = $Rel.Replace('/', '\')
    if ($norm.Split('\') | Where-Object { $_ -eq '' -or $_ -eq '.' -or $_ -eq '..' }) {
        throw "安装包清单路径越界：$Rel"
    }
    $fullRoot = $RootDir.TrimEnd('\') + '\'
    $full = [IO.Path]::GetFullPath((Join-Path $RootDir $norm))
    if (!$full.StartsWith($fullRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "安装包清单路径越界：$Rel"
    }
    return $norm
}

function Add-ExpectedHash($Map, [string]$Rel, [string]$Sha) {
    if ($Sha -cnotmatch '^[0-9a-f]{64}$') { throw "安装包清单摘要格式无效：$Rel" }
    if (!$Map.ContainsKey($Rel)) {
        $Map[$Rel] = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::Ordinal)
    }
    [void]$Map[$Rel].Add($Sha)
}

function Read-PackageManifest([string]$RootDir, [string]$Label) {
    $manifestPath = Join-Path $RootDir 'package-manifest.json'
    if (!(Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw "${Label}缺少 package-manifest.json。"
    }
    try {
        $manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw "${Label}的 package-manifest.json 已损坏：$($_.Exception.Message)"
    }
    if ($null -eq $manifest -or (($manifest.schema -isnot [int]) -and ($manifest.schema -isnot [long])) -or
        $manifest.schema -ne 1 -or [string]::IsNullOrWhiteSpace([string]$manifest.version)) {
        throw "${Label}的 package-manifest.json 格式或 schema 不受支持。"
    }
    $entries = @($manifest.files)
    if ($entries.Count -eq 0) { throw "${Label}的 package-manifest.json 文件列表为空。" }
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $entries) {
        $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
        if ($map.ContainsKey($norm)) { throw "${Label}的 package-manifest.json 包含重复路径：$norm" }
        Add-ExpectedHash $map $norm ([string]$entry.sha256)
    }
    return $map
}

function Read-LegacyHashCatalog([string]$CatalogPath, [string]$RootDir) {
    try {
        $catalog = Get-Content -LiteralPath $CatalogPath -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw "已知旧版清单已损坏：$($_.Exception.Message)"
    }
    if ($null -eq $catalog -or (($catalog.schema -isnot [int]) -and ($catalog.schema -isnot [long])) -or
        $catalog.schema -ne 1 -or $null -eq $catalog.releases) {
        throw '已知旧版清单格式或 schema 不受支持。'
    }
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    foreach ($release in @($catalog.releases)) {
        if ($null -eq $release -or $null -eq $release.files) { continue }
        foreach ($entry in @($release.files)) {
            $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
            Add-ExpectedHash $map $norm ([string]$entry.sha256)
        }
    }
    return $map
}

function Resolve-LegacyHashCatalog([string]$ExplicitPath, [string[]]$DefaultCandidates, [string]$RootDir) {
    if (![string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (!(Test-Path -LiteralPath $ExplicitPath -PathType Leaf)) {
            throw "找不到指定的旧版清单：$ExplicitPath"
        }
        return Read-LegacyHashCatalog $ExplicitPath $RootDir
    }
    foreach ($candidate in $DefaultCandidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            return Read-LegacyHashCatalog $candidate $RootDir
        }
    }
    return New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
}

function Get-PackageFileOwnership([string]$Rel, [string]$FullPath, $ExpectedHashes) {
    if ($null -eq $ExpectedHashes -or !$ExpectedHashes.ContainsKey($Rel)) { return 'Unowned' }
    $actualSha = Get-FileSha256 $FullPath
    if ($ExpectedHashes[$Rel].Contains($actualSha)) { return 'Owned' }
    return 'Modified'
}

function Remove-PackageFile([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { return }
    try {
        Remove-Item -LiteralPath $Path -Force
    } catch [UnauthorizedAccessException] {
        $attrs = [IO.File]::GetAttributes($Path)
        if ($attrs -band [IO.FileAttributes]::ReadOnly) {
            [IO.File]::SetAttributes($Path, ($attrs -band (-bnot [IO.FileAttributes]::ReadOnly)))
        }
        Remove-Item -LiteralPath $Path -Force
    }
}

function Get-MatchingSyncRoot([string]$Path, [string[]]$Roots) {
    if ([string]::IsNullOrWhiteSpace($Path)) { return '' }
    $normPath = $Path.TrimEnd('\')
    $best = ''
    foreach ($root in $Roots) {
        if ([string]::IsNullOrWhiteSpace($root)) { continue }
        $normRoot = $root.TrimEnd('\')
        $isMatch = $normPath.Equals($normRoot, [StringComparison]::OrdinalIgnoreCase) -or
            $normPath.StartsWith($normRoot + '\', [StringComparison]::OrdinalIgnoreCase)
        if ($isMatch -and $normRoot.Length -gt $best.Length) { $best = $normRoot.ToLowerInvariant() }
    }
    return $best
}

function Get-AtriumBoxesDir {
    $desktop = [Environment]::GetFolderPath('Desktop')
    $docs = [Environment]::GetFolderPath('MyDocuments')
    $syncRoots = @($env:OneDrive, $env:OneDriveConsumer, $env:OneDriveCommercial) | Where-Object { ![string]::IsNullOrWhiteSpace($_) }
    if (![string]::IsNullOrWhiteSpace($desktop) -and $desktop.Length -ge 2 -and $desktop[1] -eq ':') {
        $sameDrive = ![string]::IsNullOrWhiteSpace($docs) -and $docs.Length -ge 2 -and $docs[1] -eq ':' -and
            ([char]::ToUpperInvariant($desktop[0]) -eq [char]::ToUpperInvariant($docs[0]))
        $sameSync = (Get-MatchingSyncRoot $desktop $syncRoots) -eq (Get-MatchingSyncRoot $docs $syncRoots)
        if (!$sameDrive -or !$sameSync) {
            $parent = [IO.Path]::GetDirectoryName($desktop.TrimEnd('\'))
            if (![string]::IsNullOrWhiteSpace($parent)) { return (Join-Path $parent 'Atrium Boxes') }
        }
    }
    if (![string]::IsNullOrWhiteSpace($docs)) { return (Join-Path $docs 'Atrium Boxes') }
    return ''
}

function Get-UniqueDesktopTarget([string]$DesktopDir, [string]$ItemName) {
    $candidate = Join-Path $DesktopDir $ItemName
    if (!(Test-Path -LiteralPath $candidate)) { return $candidate }
    $dot = $ItemName.LastIndexOf('.')
    $hasExt = $dot -gt 0 -and ($dot + 1) -lt $ItemName.Length
    $stem = if ($hasExt) { $ItemName.Substring(0, $dot) } else { $ItemName }
    $ext = if ($hasExt) { $ItemName.Substring($dot) } else { '' }
    for ($i = 2; $i -lt 10000; $i++) {
        $next = Join-Path $DesktopDir "$stem ($i)$ext"
        if (!(Test-Path -LiteralPath $next)) { return $next }
    }
    $suffix = [Guid]::NewGuid().ToString('N').Substring(0, 8)
    $fallback = Join-Path $DesktopDir "$stem ($suffix)$ext"
    if (Test-Path -LiteralPath $fallback) { return '' }
    return $fallback
}

function Test-IsReparsePoint([IO.FileSystemInfo]$Item) {
    return ($Item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0
}

function Test-IsBoxMetadataFile([IO.FileSystemInfo]$Item) {
    if ($Item.PSIsContainer) { return $false }
    return $Item.Name -ieq 'desktop.ini' -or $Item.Name -ieq 'thumbs.db' -or
        $Item.Name.StartsWith('.atrium-tmp-', [StringComparison]::OrdinalIgnoreCase)
}

function Get-ManagedUserFileCount([string]$RootDir) {
    if ([string]::IsNullOrWhiteSpace($RootDir) -or !(Test-Path -LiteralPath $RootDir -PathType Container)) { return 0 }
    $rootItem = Get-Item -LiteralPath $RootDir -Force -ErrorAction SilentlyContinue
    if ($null -eq $rootItem -or (Test-IsReparsePoint $rootItem)) { return 0 }
    $count = 0
    $queue = New-Object 'System.Collections.Generic.Queue[string]'
    $queue.Enqueue($RootDir)
    while ($queue.Count -gt 0) {
        $cur = $queue.Dequeue()
        foreach ($item in @(Get-ChildItem -LiteralPath $cur -Force -ErrorAction SilentlyContinue)) {
            if ($item.PSIsContainer) {
                if (Test-IsReparsePoint $item) {
                    $count++
                } else {
                    $queue.Enqueue($item.FullName)
                }
            } elseif (!(Test-IsBoxMetadataFile $item)) {
                $count++
            }
        }
    }
    return $count
}

function Remove-EmptyBoxDirSafe([string]$DirPath) {
    if ([string]::IsNullOrWhiteSpace($DirPath) -or !(Test-Path -LiteralPath $DirPath -PathType Container)) { return }
    $dirInfo = Get-Item -LiteralPath $DirPath -Force -ErrorAction SilentlyContinue
    if ($null -eq $dirInfo -or (Test-IsReparsePoint $dirInfo)) { return }
    $metaFiles = New-Object 'System.Collections.Generic.List[string]'
    foreach ($child in @(Get-ChildItem -LiteralPath $DirPath -Force -ErrorAction SilentlyContinue)) {
        $isMeta = !$child.PSIsContainer -and ($child.Name -ieq 'desktop.ini' -or $child.Name -ieq 'thumbs.db')
        if (!$isMeta) { return }
        $metaFiles.Add($child.FullName)
    }
    foreach ($meta in $metaFiles) {
        try {
            [IO.File]::SetAttributes($meta, [IO.FileAttributes]::Normal)
            [IO.File]::Delete($meta)
        } catch { return }
    }
    try { [IO.Directory]::Delete($DirPath, $false) } catch { }
}

function Restore-AtriumBoxesToDesktop([string]$BoxesRoot) {
    $desktop = [Environment]::GetFolderPath('Desktop')
    if ([string]::IsNullOrWhiteSpace($desktop) -or !(Test-Path -LiteralPath $BoxesRoot -PathType Container)) { return }
    $rootInfo = Get-Item -LiteralPath $BoxesRoot -Force -ErrorAction SilentlyContinue
    if ($null -eq $rootInfo -or (Test-IsReparsePoint $rootInfo)) { return }
    foreach ($entry in @(Get-ChildItem -LiteralPath $BoxesRoot -Force)) {
        if ($entry.PSIsContainer -and !(Test-IsReparsePoint $entry)) {
            foreach ($child in @(Get-ChildItem -LiteralPath $entry.FullName -Force)) {
                if (Test-IsBoxMetadataFile $child) { continue }
                $dest = Get-UniqueDesktopTarget $desktop $child.Name
                if ([string]::IsNullOrWhiteSpace($dest)) { continue }
                try { Move-Item -LiteralPath $child.FullName -Destination $dest -ErrorAction Stop } catch { }
            }
            Remove-EmptyBoxDirSafe $entry.FullName
        } else {
            if (Test-IsBoxMetadataFile $entry) { continue }
            $dest = Get-UniqueDesktopTarget $desktop $entry.Name
            if ([string]::IsNullOrWhiteSpace($dest)) { continue }
            try { Move-Item -LiteralPath $entry.FullName -Destination $dest -ErrorAction Stop } catch { }
        }
    }
    Remove-EmptyBoxDirSafe $BoxesRoot
}

function Restore-HiddenDesktopSysIcons([string]$StatePath, [string]$RegPath, [bool]$RefreshDesktop) {
    if ([string]::IsNullOrWhiteSpace($StatePath) -or !(Test-Path -LiteralPath $StatePath -PathType Leaf)) { return }
    try {
        $raw = Get-Content -LiteralPath $StatePath -Raw -Encoding UTF8
        if ([string]::IsNullOrWhiteSpace($raw)) { return }
        $state = $raw | ConvertFrom-Json
    } catch { return }
    if ($null -eq $state -or $null -eq $state.PSObject.Properties['hiddenDesktopSysIcons']) { return }
    $recorded = @($state.hiddenDesktopSysIcons)
    if ($recorded.Count -eq 0) { return }
    $allowlist = @{
        'this-pc'                                = '{20D04FE0-3AEA-1069-A2D8-08002B30309D}'
        '{20d04fe0-3aea-1069-a2d8-08002b30309d}' = '{20D04FE0-3AEA-1069-A2D8-08002B30309D}'
        'recycle-bin'                            = '{645FF040-5081-101B-9F08-00AA002F954E}'
        '{645ff040-5081-101b-9f08-00aa002f954e}' = '{645FF040-5081-101B-9F08-00AA002F954E}'
        'control-panel'                          = '{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}'
        '{5399e694-6ce5-4d6c-8fce-1d8870fdcba0}' = '{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}'
        'network'                                = '{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}'
        '{f02c1a0d-be21-4350-88b0-7367fc96ef3c}' = '{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}'
        'user-files'                             = '{59031A47-3F72-44A7-89C5-5595FE6B30EE}'
        '{59031a47-3f72-44a7-89c5-5595fe6b30ee}' = '{59031A47-3F72-44A7-89C5-5595FE6B30EE}'
    }
    $restored = 0
    $remaining = New-Object 'System.Collections.Generic.List[string]'
    $seenClsids = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $recorded) {
        if ($null -eq $entry) { continue }
        $key = ([string]$entry).Trim().ToLowerInvariant()
        if (!$allowlist.ContainsKey($key)) { continue }
        $clsid = $allowlist[$key]
        if (!$seenClsids.Add($clsid)) { continue }
        try {
            if (!(Test-Path -LiteralPath $RegPath)) { New-Item -Path $RegPath -Force | Out-Null }
            Set-ItemProperty -LiteralPath $RegPath -Name $clsid -Value 0 -Type DWord -Force
            $restored++
        } catch {
            $remaining.Add([string]$entry)
        }
    }
    $hasOther = ($state.taskbarHidden -eq $true) -or ($state.autoHide -eq $true) -or ($state.quiet -eq $true) -or ($state.autoPlayBanner -eq $true)
    if (!$hasOther -and $remaining.Count -eq 0) {
        try { Remove-Item -LiteralPath $StatePath -Force -ErrorAction SilentlyContinue } catch { }
    } else {
        $out = [ordered]@{
            taskbarHidden = [bool]$state.taskbarHidden
            autoHide      = [bool]$state.autoHide
            quiet         = [bool]$state.quiet
        }
        if ($state.quiet -eq $true -and ![string]::IsNullOrWhiteSpace([string]$state.quietRestore)) {
            $out['quietRestore'] = [string]$state.quietRestore
        }
        if ($state.autoPlayBanner -eq $true) { $out['autoPlayBanner'] = $true }
        if ($remaining.Count -gt 0) { $out['hiddenDesktopSysIcons'] = @($remaining) }
        try {
            $json = ($out | ConvertTo-Json -Compress -Depth 4)
            [IO.File]::WriteAllText($StatePath, $json, (New-Object Text.UTF8Encoding($false)))
        } catch { }
    }
    if ($restored -gt 0 -and $RefreshDesktop) {
        try { [AtriumUninstallNative]::RefreshDesktopShellView() } catch { }
    }
}

$installMutex = $null
$installMutexAcquired = $false
$failed = $false
try {
    $installRoot = [IO.Path]::GetFullPath($PSScriptRoot).TrimEnd('\')
    $coreExe = Join-Path $installRoot 'Atrium.exe'
    $settingsExe = Join-Path $installRoot 'Settings\Atrium.Settings.exe'
    $manifestPath = Join-Path $installRoot 'package-manifest.json'
    if (!$installRoot -or $installRoot -eq [IO.Path]::GetPathRoot($installRoot).TrimEnd('\')) {
        throw '请从 Atrium 安装目录运行卸载程序。'
    }
    $hasBothExes = (Test-Path -LiteralPath $coreExe -PathType Leaf) -and (Test-Path -LiteralPath $settingsExe -PathType Leaf)
    $hasManifest = Test-Path -LiteralPath $manifestPath -PathType Leaf

    if (!$Confirmed) {
        if (!$hasBothExes -and !$hasManifest) {
            throw '请从 Atrium 安装目录运行卸载程序。'
        }
        $answer = [Windows.Forms.MessageBox]::Show(
            '卸载 Atrium？个人设置和桌面小组件布局将会保留。',
            'Atrium', 'YesNo', 'Question', 'Button2')
        if ($answer -ne [Windows.Forms.DialogResult]::Yes) { exit 0 }
    }

    $installHash = Get-StringSha256Prefix ($installRoot.ToUpperInvariant())
    $installMutex = New-Object System.Threading.Mutex($false, "Local\Atrium.Update.Install.$installHash")
    try {
        $installMutexAcquired = $installMutex.WaitOne(0)
    } catch [System.Threading.AbandonedMutexException] {
        $installMutexAcquired = $true
    }
    if (!$installMutexAcquired) { throw '当前安装目录正在执行更新或卸载，请等待其完成后重试。' }

    $hasBothExes = (Test-Path -LiteralPath $coreExe -PathType Leaf) -and (Test-Path -LiteralPath $settingsExe -PathType Leaf)
    $hasManifest = Test-Path -LiteralPath $manifestPath -PathType Leaf
    if (!$hasBothExes -and !$hasManifest) {
        throw '请从 Atrium 安装目录运行卸载程序。'
    }

    # Resolve and verify ownership by path + SHA-256 before stopping running apps or deleting files.
    $filesToDelete = New-Object 'System.Collections.Generic.List[string]'
    $seenFiles = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    if ($hasManifest) {
        $ownedHashes = Read-PackageManifest $installRoot '当前安装目录'
        if (!$hasBothExes -and (!$ownedHashes.ContainsKey('Atrium.exe') -or !$ownedHashes.ContainsKey('Settings\Atrium.Settings.exe'))) {
            throw '请从 Atrium 安装目录运行卸载程序。'
        }
    } else {
        $catalogCandidates = @((Join-Path $installRoot 'Settings\legacy-manifests.json'), (Join-Path $PSScriptRoot 'legacy-manifests.json'))
        $ownedHashes = Resolve-LegacyHashCatalog $LegacyManifestPath $catalogCandidates $installRoot
    }
    $regularFiles = New-Object 'System.Collections.Generic.List[string]'
    $deferredOwned = New-Object 'System.Collections.Generic.List[string]'
    $selfUninstall = $null
    $verifiedOwnedCount = 0
    foreach ($file in @(Get-ChildItem -LiteralPath $installRoot -Recurse -File -Force)) {
        $rel = $file.FullName.Substring($installRoot.Length + 1).Replace('/', '\')
        if ($rel -ieq 'package-manifest.json' -or $rel -ieq 'development.txt') { continue }
        $ownership = Get-PackageFileOwnership $rel $file.FullName $ownedHashes
        if ($ownership -eq 'Owned') {
            $verifiedOwnedCount++
            if ($rel -ieq 'Uninstall.ps1') {
                $selfUninstall = $file.FullName
            } elseif ($rel -ieq 'Settings\legacy-manifests.json' -or $rel -ieq 'legacy-manifests.json') {
                if ($seenFiles.Add($file.FullName)) { $deferredOwned.Add($file.FullName) }
            } else {
                if ($seenFiles.Add($file.FullName)) { $regularFiles.Add($file.FullName) }
            }
        }
    }
    if ($verifiedOwnedCount -eq 0) {
        $reason = if ($hasManifest) {
            'package-manifest.json 中没有任何未修改的官方文件与当前目录匹配，已取消卸载并保留全部文件。'
        } else {
            '缺少 package-manifest.json 且未匹配到已知旧版安装包文件，已取消卸载并保留全部文件。'
        }
        throw $reason
    }
    foreach ($full in @($regularFiles | Sort-Object)) { $filesToDelete.Add($full) }
    foreach ($full in @($deferredOwned | Sort-Object)) { $filesToDelete.Add($full) }
    if ($hasManifest) {
        foreach ($extra in @('development.txt', 'package-manifest.json')) {
            $norm = Normalize-ManifestRelPath $extra $installRoot
            $full = Join-Path $installRoot $norm
            if ((Test-Path -LiteralPath $full -PathType Leaf) -and $seenFiles.Add($full)) {
                $filesToDelete.Add($full)
            }
        }
    }
    if ($selfUninstall -and $seenFiles.Add($selfUninstall)) { $filesToDelete.Add($selfUninstall) }

    $settings = @(Get-Process -Name 'Atrium.Settings' -ErrorAction SilentlyContinue | Where-Object {
        try { $_.Path -and [string]::Equals($_.Path, $settingsExe, [StringComparison]::OrdinalIgnoreCase) } catch { $false }
    })
    foreach ($process in $settings) {
        try {
            if ($Confirmed) {
                [AtriumUninstallNative]::PostCloseForUninstall($process.Id)
                if (!$process.WaitForExit(1000)) {
                    [void]$process.CloseMainWindow()
                    if (!$process.WaitForExit(9000)) { throw '请关闭 Atrium 设置中心后重试。' }
                }
            } else {
                [void]$process.CloseMainWindow()
                if (!$process.WaitForExit(10000)) { throw '请关闭 Atrium 设置中心后重试。' }
            }
        } finally { $process.Dispose() }
    }
    if (Test-Path -LiteralPath $coreExe -PathType Leaf) {
        $quit = Start-Process -FilePath $coreExe -ArgumentList '--exit' -WindowStyle Hidden -PassThru
        try {
            if (!$quit.WaitForExit(15000) -or $quit.ExitCode -ne 0) { throw 'Atrium 未能退出，请关闭后重试。' }
        } finally { $quit.Dispose() }
    }

    # Restore any desktop system icons Atrium hid if a prior crash left system.json behind.
    $effectiveStatePath = if ([string]::IsNullOrWhiteSpace($SystemStatePath)) {
        Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'Atrium\system.json'
    } else { $SystemStatePath }
    $useRealReg = [string]::IsNullOrWhiteSpace($HideDesktopIconsRegPath)
    $effectiveRegPath = if ($useRealReg) {
        'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\HideDesktopIcons\NewStartPanel'
    } else { $HideDesktopIconsRegPath }
    Restore-HiddenDesktopSysIcons $effectiveStatePath $effectiveRegPath $useRealReg

    # Guard user files in Atrium Boxes (e.g. if a previous crash skipped exit restore): never silently delete them.
    $boxesRoot = Get-AtriumBoxesDir
    if ($boxesRoot -and (Test-Path -LiteralPath $boxesRoot -PathType Container)) {
        $managedFileCount = Get-ManagedUserFileCount $boxesRoot
        if ($managedFileCount -gt 0) {
            if ($Quiet) {
                Write-Output "保留托管收纳目录中的 $managedFileCount 个文件：$boxesRoot"
            } else {
                $boxAnswer = [Windows.Forms.MessageBox]::Show(
                    "检测到托管收纳目录中仍有 $managedFileCount 个文件：`n$boxesRoot`n`n点击 [是] 将这些文件安全还原回桌面并继续卸载；点击 [否] 保留该目录并继续卸载；点击 [取消] 中止卸载。",
                    'Atrium', 'YesNoCancel', 'Warning', 'Button1')
                if ($boxAnswer -eq [Windows.Forms.DialogResult]::Cancel) { exit 0 }
                if ($boxAnswer -eq [Windows.Forms.DialogResult]::Yes) {
                    Restore-AtriumBoxesToDesktop $boxesRoot
                }
            }
        }
    }

    $shell = New-Object -ComObject WScript.Shell
    $programs = [Environment]::GetFolderPath('Programs')
    foreach ($name in @('Atrium.lnk', 'Atrium.Core.lnk')) {
        $shortcut = Join-Path $programs $name
        if (Test-Path -LiteralPath $shortcut) {
            $target = $shell.CreateShortcut($shortcut).TargetPath
            if ($target -eq $coreExe -or $target -eq (Join-Path $installRoot 'Atrium.Core.exe')) {
                Remove-Item -LiteralPath $shortcut -Force
            }
        }
    }
    $taskName = 'Atrium Startup-' + [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $task = Get-ScheduledTask -TaskPath '\' -TaskName $taskName -ErrorAction SilentlyContinue
    if ($task -and $task.Actions[0].Execute.Trim('"') -eq $coreExe) {
        Unregister-ScheduledTask -TaskPath '\' -TaskName $taskName -Confirm:$false
    }
    $runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
    $startup = (Get-ItemProperty -LiteralPath $runKey -Name Atrium -ErrorAction SilentlyContinue).Atrium
    if ($startup -eq ('"' + $coreExe + '"') -or $startup -eq ('"' + (Join-Path $installRoot 'Atrium.Core.exe') + '"')) {
        Remove-ItemProperty -LiteralPath $runKey -Name Atrium
    }

    foreach ($file in $filesToDelete) {
        Remove-PackageFile $file
    }
    foreach ($dir in @(Get-ChildItem -LiteralPath $installRoot -Recurse -Directory -Force |
        Sort-Object { $_.FullName.Length } -Descending)) {
        if (!(Get-ChildItem -LiteralPath $dir.FullName -Force | Select-Object -First 1)) {
            try { [IO.Directory]::Delete($dir.FullName, $false) } catch { }
        }
    }
    $appKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Atrium'
    if ((Get-ItemProperty -LiteralPath $appKey -ErrorAction SilentlyContinue).InstallLocation -eq $installRoot) {
        Remove-Item -LiteralPath $appKey -Recurse -Force
    }
    # Leave any files the user added to the application folder.
    # An app some process started there may still be in it: the empty folder then stays.
    if (!(Get-ChildItem -LiteralPath $installRoot -Force | Select-Object -First 1)) {
        try { Remove-Item -LiteralPath $installRoot } catch { }
    }
}
catch {
    $failed = $true
    if ($Quiet) {
        [Console]::Error.WriteLine($_.Exception.Message)
    } else {
        [void][Windows.Forms.MessageBox]::Show($_.Exception.Message, 'Atrium', 'OK', 'Error')
    }
}
finally {
    if ($installMutexAcquired) { try { $installMutex.ReleaseMutex() } catch { } }
    if ($installMutex) { $installMutex.Dispose() }
}
if ($failed) { exit 1 }
