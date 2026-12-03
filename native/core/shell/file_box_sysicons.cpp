#include "shell/file_box_sysicons.h"

#include "localization.h"
#include "log.h"
#include "shell/file_box_fs.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"
#include "win32_path.h"

#include <exdisp.h>
#include <objbase.h>
#include <ole2.h>
#include <servprov.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace atrium {

namespace {

constexpr const wchar_t* kHideDesktopIconsSubKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";
constexpr const wchar_t* kControlPanelCategoryClsid = L"{26EE0668-A00A-44D7-9371-BEB064C98683}";
constexpr const wchar_t* kLegacyNetworkClsid = L"{208D2C60-3AEA-1069-A2D7-08002B30309D}";

struct SysIconMeta {
    DesktopSystemIcon icon;
    const wchar_t* id;
    const wchar_t* clsid;
    const wchar_t* fallbackLabel;
};

constexpr SysIconMeta kSysIconMetas[] = {
    {DesktopSystemIcon::ThisPc, L"this-pc", L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", L"This PC"},
    {DesktopSystemIcon::RecycleBin, L"recycle-bin", L"{645FF040-5081-101B-9F08-00AA002F954E}", L"Recycle Bin"},
    {DesktopSystemIcon::ControlPanel, L"control-panel", L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", L"Control Panel"},
    {DesktopSystemIcon::Network, L"network", L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", L"Network"},
    {DesktopSystemIcon::UserFiles, L"user-files", L"{59031A47-3F72-44A7-89C5-5595FE6B30EE}", L"User's Files"},
};

const SysIconMeta& MetaOf(DesktopSystemIcon icon)
{
    for (const SysIconMeta& m : kSysIconMetas) {
        if (m.icon == icon)
            return m;
    }
    return kSysIconMetas[0];
}

struct ScopedCoTaskMem {
    void* ptr = nullptr;
    explicit ScopedCoTaskMem(void* p = nullptr) : ptr(p) {}
    ScopedCoTaskMem(const ScopedCoTaskMem&) = delete;
    ScopedCoTaskMem& operator=(const ScopedCoTaskMem&) = delete;
    ~ScopedCoTaskMem()
    {
        if (ptr)
            CoTaskMemFree(ptr);
    }
};

struct ScopedStgMedium {
    STGMEDIUM sm{};
    bool active = false;
    ScopedStgMedium() = default;
    ScopedStgMedium(const ScopedStgMedium&) = delete;
    ScopedStgMedium& operator=(const ScopedStgMedium&) = delete;
    ~ScopedStgMedium()
    {
        if (active)
            ReleaseStgMedium(&sm);
    }
};

struct ScopedHGlobalLock {
    HGLOBAL hg = nullptr;
    const void* ptr = nullptr;
    explicit ScopedHGlobalLock(HGLOBAL h) : hg(h), ptr(h ? GlobalLock(h) : nullptr) {}
    ScopedHGlobalLock(const ScopedHGlobalLock&) = delete;
    ScopedHGlobalLock& operator=(const ScopedHGlobalLock&) = delete;
    ~ScopedHGlobalLock()
    {
        if (hg && ptr)
            GlobalUnlock(hg);
    }
};

std::wstring NormalizeRegSubKey(std::wstring_view regSubKeyOverride)
{
    return regSubKeyOverride.empty() ? std::wstring(kHideDesktopIconsSubKey) : std::wstring(regSubKeyOverride);
}

bool ReadRegDword(HKEY root, const std::wstring& subKey, const wchar_t* valueName, DWORD& outVal)
{
    DWORD type = 0;
    DWORD data = 0;
    DWORD size = sizeof(data);
    if (RegGetValueW(root, subKey.c_str(), valueName, RRF_RT_REG_DWORD, &type, &data, &size) != ERROR_SUCCESS || size != sizeof(data))
        return false;
    outVal = data;
    return true;
}

bool ValidatePidlBounds(const uint8_t* base, SIZE_T totalBytes, UINT offset)
{
    if (offset >= totalBytes || totalBytes - offset < sizeof(USHORT))
        return false;
    SIZE_T cur = offset;
    for (;;) {
        if (totalBytes - cur < sizeof(USHORT))
            return false;
        USHORT cb = 0;
        std::memcpy(&cb, base + cur, sizeof(cb));
        if (cb == 0)
            return true;
        if (cb < sizeof(USHORT) || cb > totalBytes - cur)
            return false;
        cur += cb;
    }
}

std::wstring_view ExtractGuidFromParsingName(std::wstring_view raw)
{
    std::wstring_view s = raw;
    while (!s.empty() && std::iswspace(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && std::iswspace(s.back()))
        s.remove_suffix(1);
    if (s.starts_with(L"::"))
        s.remove_prefix(2);
    if (s.starts_with(L"shell:::"))
        s.remove_prefix(8);
    if (s.starts_with(L"{")) {
        const size_t close = s.find(L'}');
        if (close != std::wstring_view::npos) {
            std::wstring_view tail = s.substr(close + 1);
            if (tail.empty() || tail == L"\\0" || tail == L"\\")
                return s.substr(0, close + 1);
        }
    }
    return {};
}

bool EqualAsciiIgnoreCase(std::wstring_view a, std::wstring_view b)
{
    return std::ranges::equal(a, b, [](wchar_t x, wchar_t y) { return std::towlower(static_cast<wint_t>(x)) == std::towlower(static_cast<wint_t>(y)); });
}

std::wstring QueryShellDisplayName(const std::wstring& parsingName)
{
    winrt::com_ptr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(parsingName.c_str(), nullptr, IID_PPV_ARGS(item.put()))) || !item)
        return {};
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &raw)) || !raw)
        return {};
    ScopedCoTaskMem mem(raw);
    std::wstring label(raw);
    return label;
}

bool HideDesktopSysIconBatch(const std::vector<DesktopSystemIcon>& toHide, std::vector<DesktopSystemIcon>& ownedHidden, const DesktopSysIconOps& ops,
                             const std::function<bool(const std::vector<DesktopSystemIcon>&)>& saveOwned, bool& pendingRollbackSave)
{
    std::vector<DesktopSystemIcon> intended = ownedHidden;
    intended.insert(intended.end(), toHide.begin(), toHide.end());
    CanonicalizeDesktopSystemIcons(intended);
    if (!saveOwned(intended)) {
        Log(L"chrome: could not save recovery record; desktop system icons left visible");
        return false;
    }
    bool changed = false;
    for (DesktopSystemIcon icon : toHide) {
        if (ops.setHidden(icon, true)) {
            ownedHidden.push_back(icon);
            changed = true;
            Log(L"chrome: desktop system icon hidden (%s)", DesktopSystemIconId(icon));
        } else {
            Log(L"chrome: could not hide desktop system icon (%s)", DesktopSystemIconId(icon));
        }
    }
    CanonicalizeDesktopSystemIcons(ownedHidden);
    pendingRollbackSave = (ownedHidden != intended);
    return changed;
}

bool RestoreDesktopSysIconBatch(const std::vector<DesktopSystemIcon>& toRestore, std::vector<DesktopSystemIcon>& ownedHidden, const DesktopSysIconOps& ops,
                                const std::function<bool(const std::vector<DesktopSystemIcon>&)>& saveOwned)
{
    bool changed = false;
    for (DesktopSystemIcon icon : toRestore) {
        if (ops.setHidden(icon, false)) {
            std::erase(ownedHidden, icon);
            changed = true;
            Log(L"chrome: desktop system icon restored (%s)", DesktopSystemIconId(icon));
        } else {
            Log(L"chrome: could not restore desktop system icon (%s)", DesktopSystemIconId(icon));
        }
    }
    CanonicalizeDesktopSystemIcons(ownedHidden);
    if (!saveOwned(ownedHidden))
        Log(L"chrome: could not update recovery record after restoring desktop system icons");
    return changed;
}

} // namespace

const std::vector<DesktopSystemIcon>& AllDesktopSystemIcons()
{
    static const std::vector<DesktopSystemIcon> kAll = {
        DesktopSystemIcon::ThisPc, DesktopSystemIcon::RecycleBin, DesktopSystemIcon::ControlPanel, DesktopSystemIcon::Network, DesktopSystemIcon::UserFiles,
    };
    return kAll;
}

const wchar_t* DesktopSystemIconId(DesktopSystemIcon icon) { return MetaOf(icon).id; }

std::optional<DesktopSystemIcon> ParseDesktopSystemIconId(std::wstring_view id)
{
    for (const SysIconMeta& m : kSysIconMetas) {
        if (EqualAsciiIgnoreCase(id, m.id))
            return m.icon;
    }
    return std::nullopt;
}

std::optional<DesktopSystemIcon> ParseDesktopSystemIconToken(std::wstring_view token)
{
    if (const auto byId = ParseDesktopSystemIconId(token))
        return byId;
    return ParseDesktopSystemIconFromParsingName(token);
}

void CanonicalizeDesktopSystemIcons(std::vector<DesktopSystemIcon>& icons)
{
    std::ranges::sort(icons, [](DesktopSystemIcon a, DesktopSystemIcon b) { return static_cast<int>(a) < static_cast<int>(b); });
    const auto dup = std::ranges::unique(icons);
    icons.erase(dup.begin(), dup.end());
}

const wchar_t* DesktopSystemIconClsid(DesktopSystemIcon icon) { return MetaOf(icon).clsid; }

std::wstring DesktopSystemIconParsingName(DesktopSystemIcon icon) { return std::wstring(L"::") + MetaOf(icon).clsid; }

std::wstring DesktopSystemIconShellUri(DesktopSystemIcon icon)
{
    const wchar_t* clsid = (icon == DesktopSystemIcon::ControlPanel) ? kControlPanelCategoryClsid : MetaOf(icon).clsid;
    return std::wstring(L"shell:::") + clsid;
}

std::optional<DesktopSystemIcon> ParseDesktopSystemIconFromParsingName(std::wstring_view parsingName, std::wstring_view userProfileDir)
{
    const std::wstring_view guid = ExtractGuidFromParsingName(parsingName);
    if (!guid.empty()) {
        for (const SysIconMeta& m : kSysIconMetas) {
            if (EqualAsciiIgnoreCase(guid, m.clsid))
                return m.icon;
        }
        if (EqualAsciiIgnoreCase(guid, kControlPanelCategoryClsid))
            return DesktopSystemIcon::ControlPanel;
        if (EqualAsciiIgnoreCase(guid, kLegacyNetworkClsid))
            return DesktopSystemIcon::Network;
    }
    if (!userProfileDir.empty() && IsSamePath(parsingName, userProfileDir))
        return DesktopSystemIcon::UserFiles;
    return std::nullopt;
}

std::wstring UserProfileDir()
{
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw)
        return {};
    ScopedCoTaskMem mem(raw);
    return NormalizeBoxFolderPath(raw);
}

std::wstring DesktopSystemIconDisplayName(DesktopSystemIcon icon)
{
    std::wstring label = QueryShellDisplayName(DesktopSystemIconParsingName(icon));
    if (label.empty() && icon == DesktopSystemIcon::ControlPanel)
        label = QueryShellDisplayName(std::wstring(L"::") + kControlPanelCategoryClsid);
    if (!label.empty())
        return label;
    return Tr(MetaOf(icon).fallbackLabel);
}

bool LoadDesktopSystemIconImage(DesktopSystemIcon icon, int sizePx, IconImage& out)
{
    if (LoadShellImage(DesktopSystemIconParsingName(icon), sizePx, out, false) && !out.Empty())
        return true;
    if (icon == DesktopSystemIcon::ControlPanel)
        return LoadShellImage(std::wstring(L"::") + kControlPanelCategoryClsid, sizePx, out, false) && !out.Empty();
    return false;
}

uint64_t RecycleBinIconStamp()
{
    SHQUERYRBINFO rb{sizeof(rb)};
    if (FAILED(SHQueryRecycleBinW(nullptr, &rb)))
        return 0ULL;
    return rb.i64NumItems > 0 ? 1ULL : 0ULL;
}

bool IsRecycleBinEmpty() { return RecycleBinIconStamp() == 0ULL; }

void NotifyDesktopIconsUpdated()
{
    PIDLIST_ABSOLUTE desktopPidl = nullptr;
    if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &desktopPidl)) && desktopPidl) {
        ScopedCoTaskMem mem(desktopPidl);
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, desktopPidl, nullptr);
    }
}

bool IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon icon, std::wstring_view regSubKeyOverride)
{
    const std::wstring subKey = NormalizeRegSubKey(regSubKeyOverride);
    const wchar_t* clsid = DesktopSystemIconClsid(icon);
    DWORD val = 0;
    if (ReadRegDword(HKEY_CURRENT_USER, subKey, clsid, val))
        return val == 0;
    if (regSubKeyOverride.empty() && ReadRegDword(HKEY_LOCAL_MACHINE, subKey, clsid, val))
        return val == 0;
    // Windows enables Recycle Bin by default when no HideDesktopIcons value exists.
    return icon == DesktopSystemIcon::RecycleBin;
}

bool SetDesktopSystemIconHidden(DesktopSystemIcon icon, bool hidden, std::wstring_view regSubKeyOverride)
{
    const std::wstring subKey = NormalizeRegSubKey(regSubKeyOverride);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    const DWORD val = hidden ? 1UL : 0UL;
    const LSTATUS st = RegSetValueExW(key, DesktopSystemIconClsid(icon), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

void RefreshDesktopShellView()
{
    NotifyDesktopIconsUpdated();
    const HWND shellWnd = GetShellWindow();
    if (!shellWnd || !ShellResponsive(shellWnd, 300, false))
        return;

    winrt::com_ptr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(shellWindows.put()))) || !shellWindows)
        return;
    VARIANT empty{};
    VariantInit(&empty);
    long hwndOut = 0;
    winrt::com_ptr<IDispatch> desktopDisp;
    if (shellWindows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwndOut, SWFO_NEEDDISPATCH, desktopDisp.put()) != S_OK || !desktopDisp)
        return;
    auto provider = desktopDisp.try_as<IServiceProvider>();
    if (!provider)
        return;
    winrt::com_ptr<IShellBrowser> browser;
    if (FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.put()))) || !browser)
        return;
    winrt::com_ptr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(view.put())) || !view)
        return;
    view->Refresh();
}

DesktopSysIconOps LiveDesktopSysIconOps(std::wstring_view regSubKeyOverride)
{
    const std::wstring overrideCopy(regSubKeyOverride);
    return DesktopSysIconOps{
        .isVisibleOnDesktop = [overrideCopy](DesktopSystemIcon icon) { return IsDesktopSystemIconVisibleOnDesktop(icon, overrideCopy); },
        .setHidden = [overrideCopy](DesktopSystemIcon icon, bool hidden) { return SetDesktopSystemIconHidden(icon, hidden, overrideCopy); },
        .refreshDesktop = overrideCopy.empty() ? std::function<void()>(RefreshDesktopShellView) : std::function<void()>{},
    };
}

bool ApplyDesktopSysIconsSync(const std::vector<DesktopSystemIcon>& desired, std::vector<DesktopSystemIcon>& ownedHidden, const DesktopSysIconOps& ops,
                              const std::function<bool(const std::vector<DesktopSystemIcon>&)>& saveOwned)
{
    if (!ops.isVisibleOnDesktop || !ops.setHidden || !saveOwned)
        return false;

    std::vector<DesktopSystemIcon> wanted = desired;
    CanonicalizeDesktopSystemIcons(wanted);
    CanonicalizeDesktopSystemIcons(ownedHidden);

    std::vector<DesktopSystemIcon> toHide;
    for (DesktopSystemIcon icon : wanted) {
        if (std::ranges::find(ownedHidden, icon) != ownedHidden.end())
            continue;
        if (ops.isVisibleOnDesktop(icon))
            toHide.push_back(icon);
    }

    std::vector<DesktopSystemIcon> toRestore;
    for (DesktopSystemIcon icon : ownedHidden) {
        if (std::ranges::find(wanted, icon) == wanted.end())
            toRestore.push_back(icon);
    }

    if (toHide.empty() && toRestore.empty())
        return false;

    bool anyDesktopChanged = false;
    bool pendingRollbackSave = false;
    if (!toHide.empty())
        anyDesktopChanged = HideDesktopSysIconBatch(toHide, ownedHidden, ops, saveOwned, pendingRollbackSave) || anyDesktopChanged;

    if (!toRestore.empty()) {
        anyDesktopChanged = RestoreDesktopSysIconBatch(toRestore, ownedHidden, ops, saveOwned) || anyDesktopChanged;
    } else if (pendingRollbackSave && !saveOwned(ownedHidden)) {
        Log(L"chrome: could not update recovery record after desktop system icon hide failure");
    }

    if (anyDesktopChanged && ops.refreshDesktop)
        ops.refreshDesktop();
    return anyDesktopChanged;
}

std::vector<DesktopSystemIcon> ApplyDesktopSysIconsUndo(const std::vector<DesktopSystemIcon>& recorded, const DesktopSysIconOps& ops)
{
    std::vector<DesktopSystemIcon> icons = recorded;
    CanonicalizeDesktopSystemIcons(icons);
    if (icons.empty())
        return {};
    if (!ops.setHidden)
        return icons;

    std::vector<DesktopSystemIcon> remaining;
    bool anyRestored = false;
    for (DesktopSystemIcon icon : icons) {
        if (ops.setHidden(icon, false)) {
            anyRestored = true;
            Log(L"chrome: desktop system icon restored (%s)", DesktopSystemIconId(icon));
        } else {
            remaining.push_back(icon);
            Log(L"chrome: could not restore desktop system icon (%s)", DesktopSystemIconId(icon));
        }
    }
    if (anyRestored && ops.refreshDesktop)
        ops.refreshDesktop();
    return remaining;
}

std::vector<DesktopSystemIcon> ExtractDesktopSystemIconsFromDataObject(IDataObject* data)
{
    std::vector<DesktopSystemIcon> result;
    if (!data)
        return result;
    static const auto kShellIdListFmt = CLIPFORMAT(RegisterClipboardFormatW(L"Shell IDList Array"));
    if (kShellIdListFmt == 0)
        return result;

    FORMATETC fe{kShellIdListFmt, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (data->QueryGetData(&fe) != S_OK)
        return result;
    ScopedStgMedium medium;
    if (FAILED(data->GetData(&fe, &medium.sm)))
        return result;
    medium.active = true;
    if (medium.sm.tymed != TYMED_HGLOBAL || !medium.sm.hGlobal)
        return result;

    const SIZE_T totalBytes = GlobalSize(medium.sm.hGlobal);
    const ScopedHGlobalLock lock(medium.sm.hGlobal);
    if (!lock.ptr || totalBytes < sizeof(CIDA))
        return result;
    const auto* base = static_cast<const uint8_t*>(lock.ptr);
    const auto* cida = static_cast<const CIDA*>(lock.ptr);
    if (cida->cidl == 0 || cida->cidl > 256 || totalBytes < sizeof(UINT) * (2 + size_t(cida->cidl)))
        return result;
    if (!ValidatePidlBounds(base, totalBytes, cida->aoffset[0]))
        return result;
    const auto* parentPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);
    const bool parentIsDesktop = ILIsEmpty(parentPidl) != FALSE;
    const std::wstring profileDir = parentIsDesktop ? UserProfileDir() : std::wstring{};

    for (UINT i = 0; i < cida->cidl; ++i) {
        const UINT childOffset = cida->aoffset[1 + i];
        if (!ValidatePidlBounds(base, totalBytes, childOffset))
            continue;
        const auto* childPidl = reinterpret_cast<PCUIDLIST_RELATIVE>(base + childOffset);
        PIDLIST_ABSOLUTE fullPidl = ILCombine(parentPidl, childPidl);
        if (!fullPidl)
            continue;
        ScopedCoTaskMem pidlGuard(fullPidl);

        winrt::com_ptr<IShellItem> item;
        if (FAILED(SHCreateItemFromIDList(fullPidl, IID_PPV_ARGS(item.put()))) || !item)
            continue;
        PWSTR rawParsing = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &rawParsing)) || !rawParsing)
            continue;
        ScopedCoTaskMem nameGuard(rawParsing);
        if (const auto parsed = ParseDesktopSystemIconFromParsingName(rawParsing, profileDir)) {
            if (std::ranges::find(result, *parsed) == result.end())
                result.push_back(*parsed);
        }
    }
    return result;
}

void LaunchDesktopSystemIcon(DesktopSystemIcon icon)
{
    LaunchRequest req;
    req.target = L"explorer.exe";
    req.parameters = DesktopSystemIconShellUri(icon);
    req.verb = L"open";
    req.kind = LaunchTargetKind::Executable;
    req.privilege = LaunchPrivilege::ShellDefault;
    ShellLaunchAsync(std::move(req));
}

} // namespace atrium
