// Verifies IconImage shared pixel buffers, AppIconCache FIFO priority & budget eviction, and Launchpad #system expansion.
#include "icon_image.h"
#include "shell/app_icon_cache.h"
#include "shell/shell_icon.h"
#include "ui/launchpad_page_ids.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const char* msg)
{
    if (!ok) {
        std::cerr << "FAIL: " << msg << '\n';
        ++g_failures;
    }
}

atrium::IconImage MakeSolidImage(int side, size_t byteOverride = 0)
{
    const size_t bytes = byteOverride ? byteOverride : size_t(side) * size_t(side) * 4;
    return atrium::IconImage::FromBgra(side, side, std::vector<uint8_t>(bytes, 0x7F));
}

uint8_t PixelAlpha(const atrium::IconImage& img, int x, int y) { return img.Data()[(size_t(y) * size_t(img.width) + size_t(x)) * 4 + 3]; }

bool IsPremultipliedBgra(const atrium::IconImage& img)
{
    const size_t total = size_t(img.width) * size_t(img.height);
    const uint8_t* p = img.Data();
    for (size_t i = 0; i < total; ++i) {
        const uint8_t a = p[i * 4 + 3];
        if (p[i * 4 + 0] > a || p[i * 4 + 1] > a || p[i * 4 + 2] > a)
            return false;
    }
    return true;
}

void CheckSquircleMask()
{
    using namespace atrium;
    constexpr int kSide = 64;

    // 1. Opaque full-bleed square -> masked, rounded corners, preserved center, premultiplied, idempotent.
    std::vector<uint8_t> solid(size_t(kSide) * kSide * 4);
    for (size_t i = 0; i < size_t(kSide) * kSide; ++i) {
        solid[i * 4 + 0] = 100;
        solid[i * 4 + 1] = 150;
        solid[i * 4 + 2] = 200;
        solid[i * 4 + 3] = 255;
    }
    const IconImage fullBleed = IconImage::FromBgra(kSide, kSide, solid);
    Check(IsFullBleedSquareIcon(fullBleed), "#135: opaque square icon detected as full-bleed");
    const IconImage masked = ApplySquircleMaskIfFullBleed(fullBleed);
    Check(PixelAlpha(masked, 0, 0) == 0 && PixelAlpha(masked, kSide - 1, 0) == 0 && PixelAlpha(masked, 0, kSide - 1) == 0 &&
              PixelAlpha(masked, kSide - 1, kSide - 1) == 0,
          "#135: squircle mask rounds all four corners");
    const size_t center = (size_t(kSide / 2) * kSide + size_t(kSide / 2)) * 4;
    Check(masked.Data()[center + 0] == 100 && masked.Data()[center + 1] == 150 && masked.Data()[center + 2] == 200 && masked.Data()[center + 3] == 255,
          "#135: squircle mask preserves center pixel");
    Check(IsPremultipliedBgra(masked), "#135: masked image preserves premultiplied BGRA invariant");
    Check(!IsFullBleedSquareIcon(masked), "#135: masked image is no longer full-bleed");
    const IconImage maskedTwice = ApplySquircleMaskIfFullBleed(masked);
    Check(maskedTwice.Bytes() == masked.Bytes(), "#135: ApplySquircleMaskIfFullBleed is idempotent");

    // 2. Non-square image stays byte-identical.
    const IconImage nonSquare = IconImage::FromBgra(kSide, kSide / 2, std::vector<uint8_t>(size_t(kSide) * (kSide / 2) * 4, 255));
    Check(!IsFullBleedSquareIcon(nonSquare) && ApplySquircleMaskIfFullBleed(nonSquare).Bytes() == nonSquare.Bytes(), "#135: non-square bitmap left untouched");

    // 3. Circular icon stays byte-identical.
    std::vector<uint8_t> circlePx(size_t(kSide) * kSide * 4, 0);
    const float mid = (kSide - 1) * 0.5f;
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            const float dx = float(x) - mid, dy = float(y) - mid;
            if (dx * dx + dy * dy <= 24.f * 24.f) {
                const size_t idx = (size_t(y) * kSide + size_t(x)) * 4;
                circlePx[idx + 0] = circlePx[idx + 1] = circlePx[idx + 2] = circlePx[idx + 3] = 255;
            }
        }
    }
    const IconImage circle = IconImage::FromBgra(kSide, kSide, circlePx);
    Check(!IsFullBleedSquareIcon(circle) && ApplySquircleMaskIfFullBleed(circle).Bytes() == circle.Bytes(), "#135: circular bitmap left untouched");

    // 4. Transparent-border icon stays byte-identical.
    std::vector<uint8_t> borderedPx = solid;
    for (int i = 0; i < kSide; ++i) {
        borderedPx[size_t(i) * 4 + 3] = 0;
        borderedPx[(size_t(kSide - 1) * kSide + size_t(i)) * 4 + 3] = 0;
        borderedPx[(size_t(i) * kSide) * 4 + 3] = 0;
        borderedPx[(size_t(i) * kSide + size_t(kSide - 1)) * 4 + 3] = 0;
    }
    const IconImage bordered = IconImage::FromBgra(kSide, kSide, borderedPx);
    Check(!IsFullBleedSquareIcon(bordered) && ApplySquircleMaskIfFullBleed(bordered).Bytes() == bordered.Bytes(),
          "#135: transparent-border bitmap left untouched");

    // 5. X-shaped icon (opaque corners, transparent mid-edges) stays byte-identical.
    std::vector<uint8_t> xPx(size_t(kSide) * kSide * 4, 0);
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            if (std::abs(x - y) <= 4 || std::abs((kSide - 1 - x) - y) <= 4) {
                const size_t idx = (size_t(y) * kSide + size_t(x)) * 4;
                xPx[idx + 0] = xPx[idx + 1] = xPx[idx + 2] = xPx[idx + 3] = 255;
            }
        }
    }
    const IconImage xShape = IconImage::FromBgra(kSide, kSide, xPx);
    Check(!IsFullBleedSquareIcon(xShape) && ApplySquircleMaskIfFullBleed(xShape).Bytes() == xShape.Bytes(), "#135: X-shaped bitmap left untouched");
}

struct ScopedEnvVar {
    const wchar_t* name;
    explicit ScopedEnvVar(const wchar_t* n, const wchar_t* val) : name(n) { SetEnvironmentVariableW(name, val); }
    ~ScopedEnvVar() { SetEnvironmentVariableW(name, nullptr); }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

struct ScopedCom {
    bool owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    ScopedCom() = default;
    ScopedCom(const ScopedCom&) = delete;
    ScopedCom& operator=(const ScopedCom&) = delete;
    ~ScopedCom()
    {
        if (owned)
            CoUninitialize();
    }
};

struct ScopedTempFile {
    std::wstring path;
    explicit ScopedTempFile(std::wstring p = {}) : path(std::move(p)) {}
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
    ~ScopedTempFile()
    {
        if (!path.empty())
            DeleteFileW(path.c_str());
    }
};

bool EndsWithInsensitive(const std::wstring& s, const wchar_t* suffix)
{
    const size_t suffixLen = wcslen(suffix);
    return s.size() >= suffixLen && _wcsicmp(s.c_str() + s.size() - suffixLen, suffix) == 0;
}

bool WriteTempShortcut(const std::wstring& lnkPath, const wchar_t* targetPath, const wchar_t* iconPath, int iconIndex)
{
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || !link)
        return false;
    bool ok = true;
    if (targetPath && *targetPath)
        ok = SUCCEEDED(link->SetPath(targetPath));
    if (ok && iconPath && *iconPath)
        ok = SUCCEEDED(link->SetIconLocation(iconPath, iconIndex));
    IPersistFile* file = nullptr;
    if (ok && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && file) {
        ok = SUCCEEDED(file->Save(lnkPath.c_str(), TRUE));
        file->Release();
    } else {
        ok = false;
    }
    link->Release();
    return ok;
}

void CheckExpandEnvPath()
{
    using namespace atrium;
    Check(ExpandEnvPath(L"").empty(), "ExpandEnvPath handles empty path");
    const std::wstring plain = L"C:\\Program Files\\Atrium\\app.exe";
    Check(ExpandEnvPath(plain) == plain, "ExpandEnvPath returns path without '%' unchanged");

    const std::wstring explorer = ExpandEnvPath(L"%SystemRoot%\\explorer.exe");
    Check(explorer.find(L'%') == std::wstring::npos && EndsWithInsensitive(explorer, L"\\explorer.exe") && HasEmbeddedExeIcon(explorer),
          "ExpandEnvPath expands %SystemRoot%\\explorer.exe");

    const std::wstring unset = L"%ATRIUM_UNSET_ENV_VAR_XYZ_987%\\app.exe";
    Check(ExpandEnvPath(unset) == unset, "ExpandEnvPath leaves unset env placeholder intact");

    const std::wstring longVal(900, L'A');
    ScopedEnvVar env(L"ATRIUM_TEST_LONG_ENV", longVal.c_str());
    const std::wstring expandedLong = ExpandEnvPath(L"%ATRIUM_TEST_LONG_ENV%\\sub\\app.exe");
    Check(expandedLong == longVal + L"\\sub\\app.exe", "ExpandEnvPath dynamically expands strings longer than MAX_PATH * 2");
}

void CheckVirtualShellTarget()
{
    using namespace atrium;
    Check(IsVirtualShellTarget(L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"), "IsVirtualShellTarget detects shell:AppsFolder prefix");
    Check(IsVirtualShellTarget(L"SHELL:RecycleBinFolder"), "IsVirtualShellTarget is case-insensitive for SHELL:");
    Check(IsVirtualShellTarget(L"Shell:Desktop"), "IsVirtualShellTarget is case-insensitive for Shell:");
    Check(IsVirtualShellTarget(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"), "IsVirtualShellTarget detects ::{ prefix");

    Check(!IsVirtualShellTarget(L""), "IsVirtualShellTarget rejects empty string");
    Check(!IsVirtualShellTarget(L"C:\\Windows\\explorer.exe"), "IsVirtualShellTarget rejects drive path");
    Check(!IsVirtualShellTarget(L"C:\\shell:AppsFolder\\app.exe"), "IsVirtualShellTarget requires prefix position");
    Check(!IsVirtualShellTarget(L"shell"), "IsVirtualShellTarget rejects bare 'shell' without colon");
    Check(!IsVirtualShellTarget(L"::"), "IsVirtualShellTarget rejects bare '::' without '{'");
}

void CheckShellLinkAndPinUsability()
{
    using namespace atrium;
    Check(!PinPathHasUsableIcon(L""), "PinPathHasUsableIcon rejects empty path");
    Check(!PinPathHasUsableIcon(L"C:\\NonExistent\\missing_binary_12345.exe"), "PinPathHasUsableIcon rejects missing .exe");
    Check(PinPathHasUsableIcon(L"%SystemRoot%\\explorer.exe"), "PinPathHasUsableIcon accepts explorer.exe");
    Check(PinPathHasUsableIcon(L"shell:AppsFolder\\SomeApp!App"), "PinPathHasUsableIcon allows virtual shell target");
    Check(!PinPathHasUsableIcon(L"C:\\NonExistent\\missing_shortcut_12345.lnk"), "PinPathHasUsableIcon rejects missing .lnk");

    const ShellLinkInfo nonLink = ReadShellLinkInfo(L"C:\\Windows\\explorer.exe");
    Check(!nonLink.loaded && nonLink.targetPath.empty() && nonLink.iconLocation.empty(), "ReadShellLinkInfo rejects non-.lnk path");

    Check(!HasUsablePinLinkIcon(ShellLinkInfo{}), "HasUsablePinLinkIcon rejects unloaded link");
    Check(!HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"", 0, true}),
          "HasUsablePinLinkIcon rejects iconless .exe target without custom iconLocation");
    Check(!HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"C:\\NonExistent\\missing.dll", -1, true}),
          "HasUsablePinLinkIcon rejects .dll iconLocation without embedded icons");
    Check(HasUsablePinLinkIcon(ShellLinkInfo{L"C:\\NonExistent\\missing.exe", L"C:\\Icons\\custom.ico", 0, true}),
          "HasUsablePinLinkIcon accepts non-PE custom iconLocation");
    Check(HasUsablePinLinkIcon(ShellLinkInfo{L"", L"", 0, true}), "HasUsablePinLinkIcon allows loaded virtual link");

    ScopedCom com;
    const ShellLinkInfo missingLink = ReadShellLinkInfo(L"C:\\NonExistent\\missing_shortcut_12345.lnk");
    Check(!missingLink.loaded, "ReadShellLinkInfo returns loaded=false for missing .lnk");

    wchar_t tempDir[MAX_PATH]{};
    const DWORD dirLen = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
    if (dirLen > 0 && dirLen < ARRAYSIZE(tempDir)) {
        const std::wstring base = std::wstring(tempDir) + L"atrium_icon_test_" + std::to_wstring(GetCurrentProcessId());
        ScopedTempFile lnkWithTarget{base + L"_target.lnk"};
        if (WriteTempShortcut(lnkWithTarget.path, L"%SystemRoot%\\explorer.exe", L"%SystemRoot%\\System32\\imageres.dll", -109)) {
            const ShellLinkInfo info = ReadShellLinkInfo(lnkWithTarget.path);
            Check(info.loaded, "ReadShellLinkInfo loads created .lnk");
            Check(info.targetPath.find(L'%') == std::wstring::npos && EndsWithInsensitive(info.targetPath, L"\\explorer.exe"),
                  "ReadShellLinkInfo expands targetPath");
            Check(info.iconLocation.find(L'%') == std::wstring::npos && EndsWithInsensitive(info.iconLocation, L"\\imageres.dll"),
                  "ReadShellLinkInfo expands iconLocation");
            Check(info.iconIndex == -109, "ReadShellLinkInfo preserves negative iconIndex");
            Check(AppExecutable(lnkWithTarget.path) == info.targetPath, "AppExecutable matches ReadShellLinkInfo.targetPath");
            Check(HasUsablePinLinkIcon(info) && PinPathHasUsableIcon(lnkWithTarget.path), "PinPathHasUsableIcon accepts valid .lnk");
        }

        ScopedTempFile lnkIconOnly{base + L"_icononly.lnk"};
        if (WriteTempShortcut(lnkIconOnly.path, nullptr, L"%SystemRoot%\\System32\\imageres.dll", -109)) {
            const ShellLinkInfo info = ReadShellLinkInfo(lnkIconOnly.path);
            Check(info.loaded && info.targetPath.empty() && EndsWithInsensitive(info.iconLocation, L"\\imageres.dll") && info.iconIndex == -109,
                  "ReadShellLinkInfo preserves custom iconLocation when targetPath is empty");
            Check(HasUsablePinLinkIcon(info) && PinPathHasUsableIcon(lnkIconOnly.path),
                  "PinPathHasUsableIcon accepts .lnk with custom iconLocation even without targetPath");
        }
    }
}

} // namespace

void CheckUnplatedAssetPick()
{
    using atrium::PickUnplatedAsset;
    const std::vector<std::wstring> names = {
        L"StoreLogo.scale-100.png",
        L"Square44x44Logo.scale-200.png",
        L"Square44x44Logo.targetsize-16.png",
        L"Square44x44Logo.targetsize-64.png",
        L"Square44x44Logo.targetsize-16_altform-unplated.png",
        L"Square44x44Logo.targetsize-64_altform-unplated.png",
        L"Square44x44Logo.targetsize-256_altform-unplated.png",
        L"Square44x44Logo.targetsize-48_altform-lightunplated.png",
        L"Square44x44Logo.targetsize-96_altform-unplated_contrast-black.png",
    };
    Check(PickUnplatedAsset(names, L"Square44x44Logo", 48) == 5, "unplated: smallest unplated asset covering the size");
    Check(PickUnplatedAsset(names, L"Square44x44Logo", 16) == 4, "unplated: exact size");
    Check(PickUnplatedAsset(names, L"Square44x44Logo", 512) == 6, "unplated: largest when none covers the size");
    Check(PickUnplatedAsset({L"Square44x44Logo.targetsize-48_altform-lightunplated.png"}, L"Square44x44Logo", 32) == 0,
          "unplated: lightunplated when it is the only transparent one");
    Check(PickUnplatedAsset({L"Square44x44Logo.targetsize-64.png", L"Square44x44Logo.scale-200.png"}, L"Square44x44Logo", 32) == -1,
          "unplated: plated assets never qualify");
    Check(PickUnplatedAsset({L"SmallTile.targetsize-64_altform-unplated.png"}, L"Square44x44Logo", 32) == -1, "unplated: another logo's asset");
}

int main()
{
    using namespace atrium;

    // 1. IconImage shared read-only pixels & FitToSquare zero-copy fast path.
    const IconImage orig = MakeSolidImage(64);
    IconImage copy;
    copy = orig;
    const IconImage fitSame = FitToSquare(orig, 64);
    Check(!orig.Empty() && orig.ByteSize() == 64 * 64 * 4, "IconImage reports exact byte size");
    Check(copy.Data() == orig.Data() && fitSame.Data() == orig.Data(), "IconImage copy and same-size FitToSquare share buffer");

    // 2. Priority lanes: FIFO within tier, Visible > Ahead > Prefetch, and rapid SetAhead replacement.
    AppIconCache cache;
    cache.QueueIcon({L"pf1", 64}, IconJobTier::Prefetch, 100);
    cache.QueueIcon({L"pf2", 64}, IconJobTier::Prefetch, 100);
    cache.SetAhead({L"stale1", L"stale2"}, 64, 100);
    // Flip page before stale1/stale2 ran: replace with adj1/adj2 and promote pf2 to Visible.
    cache.SetAhead({L"adj1", L"adj2"}, 64, 101);
    cache.QueueIcon({L"pf2", 64}, IconJobTier::Visible, 101);

    IconKey popped;
    std::vector<std::wstring> order;
    while (cache.PopNextJob(popped)) {
        order.push_back(popped.first);
        cache.activeJob.reset();
    }
    const std::vector<std::wstring> expectedOrder = {L"pf2", L"adj1", L"adj2", L"pf1"};
    Check(order == expectedOrder, "queue must decode Visible first, fresh Ahead next, FIFO Prefetch last, dropping stale Ahead");

    // 3. Incremental cacheBytes accounting, SetVisible no-op short circuit, stale sweep, and 512 / 16 MiB eviction.
    cache = {};
    for (int i = 0; i < 600; ++i) {
        const std::wstring id = L"app" + std::to_wstring(i);
        cache.liveIds.insert(id);
        cache.InsertIcon({id, 64}, MakeSolidImage(40, 40 * 1024));
    }
    Check(cache.cacheBytes == 600ULL * 40ULL * 1024ULL, "cacheBytes tracks inserts accurately");

    // Replace one icon with double size.
    cache.InsertIcon({L"app0", 64}, MakeSolidImage(40, 80 * 1024));
    Check(cache.cacheBytes == 599ULL * 40ULL * 1024ULL + 80ULL * 1024ULL, "cacheBytes tracks replacement size delta");

    Check(cache.SetVisible(0, {{L"app0", 64}, {L"app1", 64}}), "first SetVisible returns changed");
    Check(!cache.SetVisible(0, {{L"app1", 64}, {L"app0", 64}}), "unchanged visible set short-circuits");
    cache.SetAhead({L"app2"}, 64, 200);

    cache.Prune(true, true, [](const std::wstring&) { return false; });
    Check(cache.icons.size() <= kIconCacheMaxCount && cache.cacheBytes <= kIconCacheMaxBytes, "Prune enforces 16 MiB and 512-entry limits");
    Check(cache.icons.contains({L"app0", 64}) && cache.icons.contains({L"app1", 64}) && cache.icons.contains({L"app2", 64}),
          "visible and narrowed ahead icons stay protected across eviction");
    Check(!cache.icons.contains({L"app3", 64}), "oldest unprotected prewarmed entry is evicted");

    // Verify stale sweep updates cacheBytes accurately.
    const size_t beforeSweep = cache.cacheBytes;
    cache.liveIds.erase(L"app599");
    const bool had599 = cache.icons.contains({L"app599", 64});
    cache.Prune(true, true, [](const std::wstring&) { return false; });
    if (had599)
        Check(cache.cacheBytes == beforeSweep - 40ULL * 1024ULL && !cache.icons.contains({L"app599", 64}),
              "stale sweep removes unreferenced icon and subtracts its bytes");

    // 4. Launchpad #system folder expansion.
    std::vector<CatalogApp> shown = {{L"A", L"a"}, {L"System", L"#system"}, {L"B", L"b"}};
    std::vector<CatalogApp> sys;
    sys.reserve(12);
    for (int i = 0; i < 12; ++i)
        sys.push_back({L"Sys" + std::to_wstring(i), L"sys" + std::to_wstring(i)});
    const std::vector<std::wstring> pageIds = ExpandLaunchpadPageIds(shown, sys, 0, 10, L"#system");
    Check(pageIds.size() == 11 && pageIds[0] == L"a" && pageIds[1] == L"sys0" && pageIds[9] == L"sys8" && pageIds[10] == L"b",
          "ExpandLaunchpadPageIds expands #system into its first 9 apps");

    CheckSquircleMask();
    CheckExpandEnvPath();
    CheckVirtualShellTarget();
    CheckShellLinkAndPinUsability();
    CheckUnplatedAssetPick();

    return g_failures ? 1 : 0;
}
