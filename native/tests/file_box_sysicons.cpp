#include "shell/file_box_sysicons.h"

#include <objidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>
#include <winrt/base.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace atrium;

namespace {

bool Require(bool condition, const char* message)
{
    if (condition)
        return true;
    std::cerr << "FAIL: " << message << '\n';
    return false;
}

struct CoMemPidl {
    LPITEMIDLIST pidl = nullptr;
    explicit CoMemPidl(LPITEMIDLIST p = nullptr) : pidl(p) {}
    CoMemPidl(const CoMemPidl&) = delete;
    CoMemPidl& operator=(const CoMemPidl&) = delete;
    ~CoMemPidl()
    {
        if (pidl)
            CoTaskMemFree(pidl);
    }
};

struct ShellIdListDataObject : winrt::implements<ShellIdListDataObject, IDataObject> {
    CLIPFORMAT fmt = 0;
    std::vector<uint8_t> bytes;

    ShellIdListDataObject(CLIPFORMAT f, std::vector<uint8_t> buf) : fmt(f), bytes(std::move(buf)) {}

    bool Matches(const FORMATETC* pfe) const { return pfe && fmt != 0 && pfe->cfFormat == fmt && (pfe->tymed & TYMED_HGLOBAL) != 0; }

    HRESULT __stdcall GetData(FORMATETC* pfe, STGMEDIUM* psm) override
    {
        if (!pfe || !psm)
            return E_INVALIDARG;
        *psm = {};
        if (!Matches(pfe))
            return DV_E_FORMATETC;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (!h)
            return E_OUTOFMEMORY;
        void* dst = GlobalLock(h);
        if (!dst) {
            GlobalFree(h);
            return E_OUTOFMEMORY;
        }
        std::memcpy(dst, bytes.data(), bytes.size());
        GlobalUnlock(h);
        psm->tymed = TYMED_HGLOBAL;
        psm->hGlobal = h;
        return S_OK;
    }

    HRESULT __stdcall GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT __stdcall QueryGetData(FORMATETC* pfe) override { return Matches(pfe) ? S_OK : DV_E_FORMATETC; }
    HRESULT __stdcall GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override { return out ? (*out = {}, DATA_S_SAMEFORMATETC) : E_INVALIDARG; }
    HRESULT __stdcall SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT __stdcall EnumFormatEtc(DWORD, IEnumFORMATETC** out) override { return out ? (*out = {}, E_NOTIMPL) : E_INVALIDARG; }
    HRESULT __stdcall DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT __stdcall DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT __stdcall EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
};

bool TestMetadataAndParsing()
{
    const auto& all = AllDesktopSystemIcons();
    if (!Require(all.size() == 5, "five desktop system icons enumerated"))
        return false;

    for (DesktopSystemIcon icon : all) {
        const auto parsed = ParseDesktopSystemIconId(DesktopSystemIconId(icon));
        if (!Require(parsed.has_value() && *parsed == icon, "id round-trip for system icon"))
            return false;
    }
    if (!Require(!ParseDesktopSystemIconId(L"unknown").has_value(), "unknown system icon id rejected"))
        return false;
    if (!Require(ParseDesktopSystemIconToken(L"this-pc") == DesktopSystemIcon::ThisPc &&
                     ParseDesktopSystemIconToken(L"{645ff040-5081-101b-9f08-00aa002f954e}") == DesktopSystemIcon::RecycleBin &&
                     !ParseDesktopSystemIconToken(L"{00000000-0000-0000-0000-000000000000}").has_value(),
                 "ParseDesktopSystemIconToken allowlists only the 5 desktop system icons"))
        return false;
    std::vector<DesktopSystemIcon> canon = {DesktopSystemIcon::UserFiles, DesktopSystemIcon::ThisPc, DesktopSystemIcon::UserFiles,
                                            DesktopSystemIcon::RecycleBin};
    CanonicalizeDesktopSystemIcons(canon);
    if (!Require(canon.size() == 3 && canon[0] == DesktopSystemIcon::ThisPc && canon[1] == DesktopSystemIcon::RecycleBin &&
                     canon[2] == DesktopSystemIcon::UserFiles,
                 "CanonicalizeDesktopSystemIcons sorts and deduplicates"))
        return false;

    const auto p1 = ParseDesktopSystemIconFromParsingName(L"::{20d04fe0-3aea-1069-a2d8-08002b30309d}");
    const auto p2 = ParseDesktopSystemIconFromParsingName(L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}");
    const auto p3 = ParseDesktopSystemIconFromParsingName(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0");
    const auto p4 = ParseDesktopSystemIconFromParsingName(L"::{208D2C60-3AEA-1069-A2D7-08002B30309D}");
    const auto p5 = ParseDesktopSystemIconFromParsingName(L"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}");
    const auto pProfile = ParseDesktopSystemIconFromParsingName(L"C:\\Users\\Alice\\", L"C:\\Users\\Alice");
    const auto pNonDesktopProfile = ParseDesktopSystemIconFromParsingName(L"C:\\Users\\Alice");
    const auto pOther = ParseDesktopSystemIconFromParsingName(L"C:\\Users\\Alice\\Desktop\\Notes.txt", L"C:\\Users\\Alice");

    return Require(p1 == DesktopSystemIcon::ThisPc, "parse lowercase This PC CLSID") &&
           Require(p2 == DesktopSystemIcon::RecycleBin, "parse shell::: Recycle Bin CLSID") &&
           Require(p3 == DesktopSystemIcon::ControlPanel, "parse category Control Panel CLSID with suffix") &&
           Require(p4 == DesktopSystemIcon::Network, "parse legacy Network CLSID") && Require(p5 == DesktopSystemIcon::UserFiles, "parse User's Files CLSID") &&
           Require(pProfile == DesktopSystemIcon::UserFiles, "parse UserProfileDir match when provided") &&
           Require(!pNonDesktopProfile.has_value(), "plain profile folder without override does not match UserFiles") &&
           Require(!pOther.has_value(), "regular desktop file does not match any system icon");
}

bool TestShellIconsAndCidaExtraction()
{
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    for (DesktopSystemIcon icon : AllDesktopSystemIcons()) {
        const std::wstring name = DesktopSystemIconDisplayName(icon);
        IconImage img;
        const bool loaded = LoadDesktopSystemIconImage(icon, 48, img);
        if (!Require(!name.empty(), "DesktopSystemIconDisplayName returns non-empty label") ||
            !Require(loaded && !img.Empty() && img.width == 48 && img.height == 48, "LoadDesktopSystemIconImage loads 48x48 icon")) {
            if (SUCCEEDED(comHr))
                CoUninitialize();
            return false;
        }
    }

    winrt::com_ptr<IShellFolder> desktop;
    const bool gotDesktop = SUCCEEDED(SHGetDesktopFolder(desktop.put())) && desktop;
    if (!Require(gotDesktop, "SHGetDesktopFolder succeeds")) {
        if (SUCCEEDED(comHr))
            CoUninitialize();
        return false;
    }

    const DesktopSystemIcon wanted[] = {DesktopSystemIcon::ThisPc, DesktopSystemIcon::RecycleBin, DesktopSystemIcon::ControlPanel};
    std::vector<std::vector<uint8_t>> childBytes;
    for (DesktopSystemIcon icon : wanted) {
        LPITEMIDLIST pidl = nullptr;
        std::wstring parse = DesktopSystemIconParsingName(icon);
        if (!Require(SUCCEEDED(desktop->ParseDisplayName(nullptr, nullptr, parse.data(), nullptr, &pidl, nullptr)) && pidl != nullptr,
                     "IShellFolder::ParseDisplayName resolves system icon PIDL")) {
            if (SUCCEEDED(comHr))
                CoUninitialize();
            return false;
        }
        CoMemPidl pidlGuard(pidl);
        const UINT sz = ILGetSize(pidl);
        std::vector<uint8_t> copy(sz);
        std::memcpy(copy.data(), pidl, sz);
        childBytes.push_back(std::move(copy));
    }

    const std::vector<uint8_t> emptyParent{0, 0};
    const UINT headerBytes = sizeof(UINT) * (2 + UINT(childBytes.size()));
    std::vector<uint8_t> cidaBuf(headerBytes, 0);
    std::vector<UINT> offsets(1 + childBytes.size(), 0);

    offsets[0] = UINT(cidaBuf.size());
    cidaBuf.insert(cidaBuf.end(), emptyParent.begin(), emptyParent.end());
    for (size_t i = 0; i < childBytes.size(); ++i) {
        offsets[1 + i] = UINT(cidaBuf.size());
        cidaBuf.insert(cidaBuf.end(), childBytes[i].begin(), childBytes[i].end());
    }
    const UINT cidl = UINT(childBytes.size());
    std::memcpy(cidaBuf.data(), &cidl, sizeof(cidl));
    std::memcpy(cidaBuf.data() + sizeof(UINT), offsets.data(), offsets.size() * sizeof(UINT));

    const auto fmt = CLIPFORMAT(RegisterClipboardFormatW(L"Shell IDList Array"));
    auto dataObj = winrt::make<ShellIdListDataObject>(fmt, std::move(cidaBuf));
    const std::vector<DesktopSystemIcon> extracted = ExtractDesktopSystemIconsFromDataObject(dataObj.get());

    const bool ok = Require(extracted.size() == 3 && extracted[0] == DesktopSystemIcon::ThisPc && extracted[1] == DesktopSystemIcon::RecycleBin &&
                                extracted[2] == DesktopSystemIcon::ControlPanel,
                            "ExtractDesktopSystemIconsFromDataObject extracts virtual desktop items from CIDA");

    if (SUCCEEDED(comHr))
        CoUninitialize();
    return ok;
}

bool TestIsolatedRegistryVisibility()
{
    const std::wstring testSubKey =
        L"Software\\AtriumTest\\HideDesktopIcons-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    struct ScopedRegCleanup {
        std::wstring key;
        explicit ScopedRegCleanup(std::wstring k) : key(std::move(k)) {}
        ScopedRegCleanup(const ScopedRegCleanup&) = delete;
        ScopedRegCleanup& operator=(const ScopedRegCleanup&) = delete;
        ~ScopedRegCleanup() { RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()); }
    } cleanup(testSubKey);

    // Absent values: Windows defaults Recycle Bin to visible and the other 4 to hidden.
    if (!Require(IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::RecycleBin, testSubKey), "absent Recycle Bin defaults visible") ||
        !Require(!IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ThisPc, testSubKey), "absent This PC defaults hidden") ||
        !Require(!IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::UserFiles, testSubKey), "absent User's Files defaults hidden"))
        return false;

    // Seed isolated key: 4 visible (0), User's Files pre-hidden (1).
    for (DesktopSystemIcon icon : {DesktopSystemIcon::ThisPc, DesktopSystemIcon::RecycleBin, DesktopSystemIcon::ControlPanel, DesktopSystemIcon::Network}) {
        if (!Require(SetDesktopSystemIconHidden(icon, false, testSubKey), "seed visible icon in isolated key"))
            return false;
    }
    if (!Require(SetDesktopSystemIconHidden(DesktopSystemIcon::UserFiles, true, testSubKey), "seed pre-hidden UserFiles in isolated key"))
        return false;

    // Hiding only This PC leaves every other icon untouched.
    if (!Require(SetDesktopSystemIconHidden(DesktopSystemIcon::ThisPc, true, testSubKey), "hide only This PC in isolated key"))
        return false;
    return Require(!IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ThisPc, testSubKey), "This PC is hidden") &&
           Require(IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::RecycleBin, testSubKey), "Recycle Bin stays visible") &&
           Require(IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ControlPanel, testSubKey), "Control Panel stays visible") &&
           Require(IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::Network, testSubKey), "Network stays visible") &&
           Require(!IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::UserFiles, testSubKey), "User's Files stays pre-hidden");
}

struct MockDesktopSysIconEnv {
    std::map<DesktopSystemIcon, bool> visible = {
        {DesktopSystemIcon::ThisPc, true},  {DesktopSystemIcon::RecycleBin, true}, {DesktopSystemIcon::ControlPanel, true},
        {DesktopSystemIcon::Network, true}, {DesktopSystemIcon::UserFiles, false},
    };
    std::vector<DesktopSystemIcon> owned;
    std::vector<DesktopSystemIcon> persisted;
    std::vector<std::string> log;
    int refreshCalls = 0;
    bool saveOk = true;
    bool hideOk = true;
    bool restoreOk = true;

    DesktopSysIconOps Ops()
    {
        return DesktopSysIconOps{
            .isVisibleOnDesktop = [this](DesktopSystemIcon icon) { return visible[icon]; },
            .setHidden =
                [this](DesktopSystemIcon icon, bool hidden) {
                    log.push_back(std::string(hidden ? "hide:" : "show:") + std::to_string(static_cast<int>(icon)));
                    if ((hidden && !hideOk) || (!hidden && !restoreOk))
                        return false;
                    visible[icon] = !hidden;
                    return true;
                },
            .refreshDesktop = [this] { ++refreshCalls; },
        };
    }

    bool Sync(const std::vector<DesktopSystemIcon>& desired)
    {
        return ApplyDesktopSysIconsSync(desired, owned, Ops(), [this](const std::vector<DesktopSystemIcon>& next) {
            log.emplace_back("save:" + std::to_string(next.size()));
            if (!saveOk)
                return false;
            persisted = next;
            return true;
        });
    }
};

bool TestSyncPerIconAndRefcounting()
{
    MockDesktopSysIconEnv env;

    // 1. Hide only This PC: save happens BEFORE registry write; other icons untouched.
    const bool hidThisPc = env.Sync({DesktopSystemIcon::ThisPc});
    const bool hideOrderOk = env.log.size() == 2 && env.log[0] == "save:1" && env.log[1] == "hide:0";
    const bool othersUntouched = !env.visible[DesktopSystemIcon::ThisPc] && env.visible[DesktopSystemIcon::RecycleBin] &&
                                 env.visible[DesktopSystemIcon::ControlPanel] && env.visible[DesktopSystemIcon::Network] &&
                                 !env.visible[DesktopSystemIcon::UserFiles];
    if (!Require(hidThisPc && hideOrderOk && env.refreshCalls == 1 && othersUntouched, "sync persists before hiding only This PC") ||
        !Require(env.owned.size() == 1 && env.owned[0] == DesktopSystemIcon::ThisPc && env.persisted == env.owned, "owned/persisted track only This PC"))
        return false;

    // 2. Adding pre-hidden UserFiles must NOT record it, touch registry, or refresh desktop.
    env.log.clear();
    if (!Require(!env.Sync({DesktopSystemIcon::ThisPc, DesktopSystemIcon::UserFiles}) && env.log.empty() && env.refreshCalls == 1 && env.owned.size() == 1 &&
                     !env.visible[DesktopSystemIcon::UserFiles],
                 "adding pre-hidden UserFiles is a no-op"))
        return false;

    // 3. Multi-box refcount: still referenced by another box -> no registry write.
    env.log.clear();
    if (!Require(!env.Sync({DesktopSystemIcon::ThisPc}) && env.log.empty() && !env.visible[DesktopSystemIcon::ThisPc] && env.refreshCalls == 1,
                 "still referenced by another box stays hidden"))
        return false;

    // 4. Removing last box (or clean exit): restores This PC to visible, leaves UserFiles hidden.
    env.log.clear();
    const bool restored = env.Sync({});
    return Require(restored && env.visible[DesktopSystemIcon::ThisPc] && !env.visible[DesktopSystemIcon::UserFiles],
                   "empty desired restores Atrium-hidden This PC and keeps UserFiles hidden") &&
           Require(env.owned.empty() && env.persisted.empty() && env.refreshCalls == 2, "owned/persisted cleared and desktop refreshed once");
}

bool TestSyncFailureHandlingAndUndo()
{
    MockDesktopSysIconEnv env;

    // 1. Save failure refuses to hide anything.
    env.saveOk = false;
    if (!Require(!env.Sync({DesktopSystemIcon::RecycleBin}) && env.visible[DesktopSystemIcon::RecycleBin] && env.owned.empty() && env.refreshCalls == 0,
                 "save failure aborts hide"))
        return false;

    // 2. Hide write failure rolls back recovery claim in system.json.
    env.saveOk = true;
    env.hideOk = false;
    if (!Require(!env.Sync({DesktopSystemIcon::RecycleBin}) && env.owned.empty() && env.persisted.empty() && env.visible[DesktopSystemIcon::RecycleBin],
                 "failed hide rolled back from persisted recovery record"))
        return false;

    // 3. Restore failure keeps icon in owned/persisted for retry, then succeeds on retry.
    env.hideOk = true;
    if (!Require(env.Sync({DesktopSystemIcon::ControlPanel}), "hide Control Panel"))
        return false;
    env.restoreOk = false;
    if (!Require(!env.Sync({}) && env.owned.size() == 1 && env.owned[0] == DesktopSystemIcon::ControlPanel && env.persisted == env.owned &&
                     !env.visible[DesktopSystemIcon::ControlPanel],
                 "failed restore keeps recovery record for retry"))
        return false;
    env.restoreOk = true;
    if (!Require(env.Sync({}) && env.owned.empty() && env.persisted.empty() && env.visible[DesktopSystemIcon::ControlPanel],
                 "retry restore restores Control Panel and clears record"))
        return false;

    // 4. ApplyDesktopSysIconsUndo restores recorded icons with one refresh and retains failures.
    env.visible[DesktopSystemIcon::ThisPc] = false;
    env.visible[DesktopSystemIcon::Network] = false;
    const int beforeUndoRefresh = env.refreshCalls;
    DesktopSysIconOps partialUndoOps{
        .isVisibleOnDesktop = [&env](DesktopSystemIcon icon) { return env.visible[icon]; },
        .setHidden =
            [&env](DesktopSystemIcon icon, bool hidden) {
                if (icon == DesktopSystemIcon::Network)
                    return false;
                env.visible[icon] = !hidden;
                return true;
            },
        .refreshDesktop = [&env] { ++env.refreshCalls; },
    };
    const auto rem = ApplyDesktopSysIconsUndo({DesktopSystemIcon::Network, DesktopSystemIcon::ThisPc, DesktopSystemIcon::ThisPc}, partialUndoOps);
    return Require(rem.size() == 1 && rem[0] == DesktopSystemIcon::Network, "undo retains only failed icon") &&
           Require(env.visible[DesktopSystemIcon::ThisPc] && !env.visible[DesktopSystemIcon::Network], "undo restored This PC only") &&
           Require(env.refreshCalls == beforeUndoRefresh + 1, "undo refreshes desktop once");
}

} // namespace

int main()
{
    const bool ok = TestMetadataAndParsing() && TestShellIconsAndCidaExtraction() && TestIsolatedRegistryVisibility() && TestSyncPerIconAndRefcounting() &&
                    TestSyncFailureHandlingAndUndo();
    return ok ? 0 : 1;
}
