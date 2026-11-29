#include "shell/file_box_sysicons.h"

#include <objidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>
#include <winrt/base.h>

#include <cstdint>
#include <cstring>
#include <iostream>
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

struct TempRegKeyGuard {
    std::wstring subKey;
    explicit TempRegKeyGuard(const std::wstring& prefix)
        : subKey(prefix + L"_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()))
    {
    }
    TempRegKeyGuard(const TempRegKeyGuard&) = delete;
    TempRegKeyGuard& operator=(const TempRegKeyGuard&) = delete;
    ~TempRegKeyGuard() { RegDeleteTreeW(HKEY_CURRENT_USER, subKey.c_str()); }
};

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

    bool Matches(const FORMATETC* pfe) const
    {
        return pfe && fmt != 0 && pfe->cfFormat == fmt && (pfe->tymed & TYMED_HGLOBAL) != 0;
    }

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
           Require(p4 == DesktopSystemIcon::Network, "parse legacy Network CLSID") &&
           Require(p5 == DesktopSystemIcon::UserFiles, "parse User's Files CLSID") &&
           Require(pProfile == DesktopSystemIcon::UserFiles, "parse UserProfileDir match when provided") &&
           Require(!pNonDesktopProfile.has_value(), "plain profile folder without override does not match UserFiles") &&
           Require(!pOther.has_value(), "regular desktop file does not match any system icon");
}

bool TestRegistryVisibilityToggle()
{
    TempRegKeyGuard reg(L"Software\\AtriumTest\\HideDesktopIcons");
    if (!Require(IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::RecycleBin, reg.subKey), "RecycleBin visible by default when unset") ||
        !Require(!IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ThisPc, reg.subKey), "ThisPc hidden by default when unset")) {
        return false;
    }

    if (!Require(SetDesktopSystemIconHidden(DesktopSystemIcon::ThisPc, false, reg.subKey) &&
                     IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ThisPc, reg.subKey),
                 "SetDesktopSystemIconHidden(false) shows icon") ||
        !Require(SetDesktopSystemIconHidden(DesktopSystemIcon::ThisPc, true, reg.subKey) &&
                     !IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::ThisPc, reg.subKey),
                 "SetDesktopSystemIconHidden(true) hides icon") ||
        !Require(SetDesktopSystemIconHidden(DesktopSystemIcon::RecycleBin, true, reg.subKey) &&
                     !IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::RecycleBin, reg.subKey) &&
                     SetDesktopSystemIconHidden(DesktopSystemIcon::RecycleBin, false, reg.subKey) &&
                     IsDesktopSystemIconVisibleOnDesktop(DesktopSystemIcon::RecycleBin, reg.subKey),
                 "RecycleBin visibility toggles cleanly in registry")) {
        return false;
    }
    return true;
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

    const CLIPFORMAT fmt = CLIPFORMAT(RegisterClipboardFormatW(L"Shell IDList Array"));
    auto dataObj = winrt::make<ShellIdListDataObject>(fmt, std::move(cidaBuf));
    const std::vector<DesktopSystemIcon> extracted = ExtractDesktopSystemIconsFromDataObject(dataObj.get());

    const bool ok = Require(extracted.size() == 3 && extracted[0] == DesktopSystemIcon::ThisPc && extracted[1] == DesktopSystemIcon::RecycleBin &&
                                extracted[2] == DesktopSystemIcon::ControlPanel,
                            "ExtractDesktopSystemIconsFromDataObject extracts virtual desktop items from CIDA");

    if (SUCCEEDED(comHr))
        CoUninitialize();
    return ok;
}

} // namespace

int main()
{
    const bool ok = TestMetadataAndParsing() && TestRegistryVisibilityToggle() && TestShellIconsAndCidaExtraction();
    return ok ? 0 : 1;
}
