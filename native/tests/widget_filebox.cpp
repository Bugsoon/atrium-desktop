#include "shell/file_box_fs.h"
#include "ui/widget_filebox_layout.h"
#include "ui/widget_stacking.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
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

bool Near(float a, float b, float eps = 0.75f) { return std::fabs(a - b) <= eps; }

struct TempDirGuard {
    std::filesystem::path root;
    explicit TempDirGuard(const std::wstring& prefix)
    {
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        const DWORD pid = GetCurrentProcessId();
        const ULONGLONG tick = GetTickCount64();
        root = base / (prefix + L"_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick));
        std::filesystem::create_directories(root, ec);
    }
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    ~TempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

void WriteSampleFile(const std::filesystem::path& p, const std::string& bytes)
{
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
}

bool TestModeParsers()
{
    return Require(ParseBoxCollapseMode(L"none") == BoxCollapseMode::None, "parse none") &&
           Require(ParseBoxCollapseMode(L"rollup") == BoxCollapseMode::Rollup, "parse rollup") &&
           Require(ParseBoxCollapseMode(L"edge-left") == BoxCollapseMode::EdgeLeft, "parse edge-left") &&
           Require(ParseBoxCollapseMode(L"edge-right") == BoxCollapseMode::EdgeRight, "parse edge-right") &&
           Require(ParseBoxCollapseMode(L"edge-top") == BoxCollapseMode::EdgeTop, "parse edge-top") &&
           Require(ParseBoxCollapseMode(L"unknown") == BoxCollapseMode::None, "parse unknown fallback") &&
           Require(std::wstring(BoxCollapseModeName(BoxCollapseMode::EdgeTop)) == L"edge-top", "name edge-top") &&
           Require(!IsEdgeDrawerMode(BoxCollapseMode::Rollup), "rollup is not edge drawer") &&
           Require(IsEdgeDrawerMode(BoxCollapseMode::EdgeLeft), "edge-left is edge drawer") &&
           Require(ParseBoxSortMode(L"modified") == BoxSortMode::Modified, "parse sort modified") &&
           Require(ParseBoxSortMode(L"kind") == BoxSortMode::Kind, "parse sort kind") &&
           Require(std::wstring(BoxSortModeName(BoxSortMode::Name)) == L"name", "sort name string");
}

bool TestRollupGeometry()
{
    const D2D1_SIZE_F collapsed = ComputeRollupVisibleDip(344.f, 164.f, 0.f);
    const D2D1_SIZE_F mid = ComputeRollupVisibleDip(344.f, 164.f, 0.5f);
    const D2D1_SIZE_F expanded = ComputeRollupVisibleDip(344.f, 164.f, 1.f);
    return Require(Near(collapsed.width, 344.f) && Near(collapsed.height, kBoxHeaderHeight), "rollup collapsed height matches header") &&
           Require(Near(mid.height, (kBoxHeaderHeight + 164.f) * 0.5f), "rollup half interpolation") &&
           Require(Near(expanded.height, 164.f), "rollup expanded matches full height");
}

bool TestEdgeDrawerAutoAlignAndShrink()
{
    const RECT work{0, 0, 1280, 900};
    if (!Require(Near(kBoxCapsuleThickness, kBoxHeaderHeight) && Near(kBoxEdgeTriggerDip, 6.f) && Near(kBoxEdgeCapsulePhase, 0.45f) &&
                     Near(kBoxDrawerEdgeOffsetDip, 8.f),
                 "big capsule and trigger constants match specification")) {
        return false;
    }

    auto singleTop = [&](float expandT) {
        return ResolveEdgeDrawersLayout({{0, BoxCollapseMode::EdgeTop, 0, 0.5f, 344.f, 164.f, expandT, L"Apps"}}, work, 1.f, true)[0];
    };
    const EdgeDrawerLayout topOpen = singleTop(1.f);
    const EdgeDrawerLayout topCap = singleTop(kBoxEdgeCapsulePhase);
    const EdgeDrawerLayout topSlide = singleTop(kBoxEdgeCapsulePhase * 0.5f);
    const EdgeDrawerLayout topHidden = singleTop(0.f);
    if (!Require(Near(topOpen.visibleInHost.right - topOpen.visibleInHost.left, 344.f) &&
                     Near(topOpen.visibleInHost.bottom - topOpen.visibleInHost.top, 164.f) && Near(topOpen.opacity, 1.f) &&
                     EqualRect(&topOpen.hostRectPx, &topOpen.openHostRectPx),
                 "expandT=1 shows full panel unslid")) {
        return false;
    }
    if (!Require(Near(topCap.visibleInHost.right - topCap.visibleInHost.left, 344.f) &&
                     Near(topCap.visibleInHost.bottom - topCap.visibleInHost.top, kBoxCapsuleThickness) && Near(topCap.cornerRadiusDip, 19.f) &&
                     Near(topCap.opacity, 1.f),
                 "stage 1 collapses into full-width big liquid-glass capsule")) {
        return false;
    }
    if (!Require(Near(topSlide.visibleInHost.right - topSlide.visibleInHost.left, 344.f) &&
                     Near(topSlide.visibleInHost.bottom - topSlide.visibleInHost.top, kBoxCapsuleThickness) &&
                     topSlide.opacity > 0.35f && topSlide.opacity < 0.65f && topSlide.hostRectPx.top < topSlide.openHostRectPx.top,
                 "stage 2 slides big capsule toward top edge while fading")) {
        return false;
    }
    if (!Require(Near(topHidden.opacity, 0.f) && (topHidden.tabRectPx.bottom - topHidden.tabRectPx.top) == long(kBoxEdgeTriggerDip) &&
                     topHidden.tabRectPx.top == work.top && (topHidden.tabRectPx.right - topHidden.tabRectPx.left) == 344,
                 "hidden stage retains flush 6 DIP edge trigger strip matching capsule width")) {
        return false;
    }

    const RECT keepTop = EdgeKeepOpenRect(BoxCollapseMode::EdgeTop, topOpen.openHostRectPx, work);
    if (!Require(keepTop.top == work.top && keepTop.bottom == topOpen.openHostRectPx.bottom && keepTop.left == topOpen.openHostRectPx.left &&
                     keepTop.right == topOpen.openHostRectPx.right,
                 "EdgeKeepOpenRect bridges 8 DIP gap between screen edge and open panel")) {
        return false;
    }

    const EdgeDrawerLayout leftCap =
        ResolveEdgeDrawersLayout({{1, BoxCollapseMode::EdgeLeft, 0, 0.5f, 344.f, 164.f, kBoxEdgeCapsulePhase, L"Left"}}, work, 1.f, true)[0];
    const EdgeDrawerLayout leftSlide =
        ResolveEdgeDrawersLayout({{1, BoxCollapseMode::EdgeLeft, 0, 0.5f, 344.f, 164.f, kBoxEdgeCapsulePhase * 0.5f, L"Left"}}, work, 1.f, true)[0];
    if (!Require(Near(leftCap.visibleInHost.right - leftCap.visibleInHost.left, kBoxCapsuleThickness) &&
                     Near(leftCap.visibleInHost.bottom - leftCap.visibleInHost.top, 164.f) && Near(leftCap.cornerRadiusDip, 19.f) &&
                     leftSlide.hostRectPx.left < leftSlide.openHostRectPx.left,
                 "left edge box folds to vertical big capsule then slides outward")) {
        return false;
    }

    std::vector<EdgeDrawerSpec> specs;
    specs.push_back({0, BoxCollapseMode::EdgeTop, 0, 0.2f, 344.f, 164.f, 0.f, L"A"});
    specs.push_back({1, BoxCollapseMode::EdgeTop, 1, 0.9f, 344.f, 164.f, 0.f, L"Project Assets Folder"});
    specs.push_back({2, BoxCollapseMode::EdgeTop, 2, 0.5f, 164.f, 164.f, 0.f, L"Apps"});

    const auto aligned = ResolveEdgeDrawersLayout(specs, work, 1.f, true);
    if (!Require(aligned.size() == 3, "three aligned top drawers"))
        return false;

    const long w0 = aligned[0].tabRectPx.right - aligned[0].tabRectPx.left;
    const long w1 = aligned[1].tabRectPx.right - aligned[1].tabRectPx.left;
    const long w2 = aligned[2].tabRectPx.right - aligned[2].tabRectPx.left;
    if (!Require(w0 == w1 && w1 == w2 && w0 == 344, "autoAlign enforces equal full capsule width across group"))
        return false;

    const long g01 = aligned[1].tabRectPx.left - aligned[0].tabRectPx.right;
    const long g12 = aligned[2].tabRectPx.left - aligned[1].tabRectPx.right;
    if (!Require(std::abs(g01 - long(kBoxTabGapDip)) <= 1 && std::abs(g12 - long(kBoxTabGapDip)) <= 1, "10 DIP spacing between capsules"))
        return false;

    const long centerGroup = (aligned.front().tabRectPx.left + aligned.back().tabRectPx.right) / 2;
    if (!Require(std::abs(centerGroup - 640) <= 2, "aligned top drawer group is horizontally centered"))
        return false;

    std::vector<EdgeDrawerSpec> crowded;
    for (size_t i = 0; i < 6; ++i)
        crowded.push_back({i, BoxCollapseMode::EdgeTop, int(i), 0.5f, 344.f, 164.f, 0.f, L"Box"});
    const auto shrunk = ResolveEdgeDrawersLayout(crowded, work, 1.f, true);
    const long sw0 = shrunk[0].tabRectPx.right - shrunk[0].tabRectPx.left;
    const long sw5 = shrunk[5].tabRectPx.right - shrunk[5].tabRectPx.left;
    if (!Require(sw0 == sw5 && sw0 >= long(kBoxTabShrinkFloor) && sw0 < 344, "crowded group shrinks uniformly above floor"))
        return false;
    if (!Require(shrunk.front().tabRectPx.left >= work.left && shrunk.back().tabRectPx.right <= work.right, "crowded group fits inside work area"))
        return false;

    const auto manual = ResolveEdgeDrawersLayout(specs, work, 1.f, false);
    const long mw1 = manual[1].tabRectPx.right - manual[1].tabRectPx.left;
    const long mw2 = manual[2].tabRectPx.right - manual[2].tabRectPx.left;
    if (!Require(mw1 > mw2, "manual mode keeps distinct per-box capsule widths"))
        return false;

    std::vector<EdgeDrawerSpec> sides;
    sides.push_back({10, BoxCollapseMode::EdgeRight, 0, 0.1f, 344.f, 164.f, 1.f, L"Docs"});
    sides.push_back({11, BoxCollapseMode::EdgeRight, 1, 0.8f, 344.f, 344.f, 0.f, L"Tools"});
    const auto sideLayout = ResolveEdgeDrawersLayout(sides, work, 1.f, true);
    if (!Require(sideLayout.size() == 2, "two right edge drawers"))
        return false;
    const long sh0 = sideLayout[0].tabRectPx.bottom - sideLayout[0].tabRectPx.top;
    const long sh1 = sideLayout[1].tabRectPx.bottom - sideLayout[1].tabRectPx.top;
    const long sideCenter = (sideLayout[0].tabRectPx.top + sideLayout[1].tabRectPx.bottom) / 2;
    if (!Require(sh0 == sh1 && sh0 == 344 && std::abs(sideCenter - 450) <= 2, "right edge capsules equal-height and vertically centered"))
        return false;

    return true;
}

bool TestSnapDetachAndGrid()
{
    const RECT work{0, 0, 1920, 1032};
    const RECT normalBox{300, 300, 644, 464};
    if (!Require(!DetectEdgeSnap(POINT{350, 320}, normalBox, work, 1.f, BarEdge::Bottom, true).has_value(), "center drag does not snap"))
        return false;

    const RECT topDrag{300, 10, 644, 174};
    const auto snapTop = DetectEdgeSnap(POINT{400, 12}, topDrag, work, 1.f, BarEdge::Bottom, true);
    if (!Require(snapTop.has_value() && *snapTop == BoxCollapseMode::EdgeTop, "near top edge snaps to EdgeTop"))
        return false;

    const auto blockedLeft = DetectEdgeSnap(POINT{6, 300}, RECT{4, 300, 348, 464}, work, 1.f, BarEdge::Left, true);
    if (!Require(!blockedLeft.has_value(), "snap skips barEdge when Atrium bar occupies Left"))
        return false;

    if (!Require(!ShouldDetachFromEdge(BoxCollapseMode::EdgeTop, POINT{500, 30}, work, 1.f), "30px top pull stays attached") ||
        !Require(ShouldDetachFromEdge(BoxCollapseMode::EdgeTop, POINT{500, 56}, work, 1.f), "56px top pull detaches")) {
        return false;
    }

    const AdjacentEdges topLeft = DetectAdjacentEdges(0, 0, 2, 1, 10, 6, BarEdge::Bottom, true, false);
    const AdjacentEdges middle = DetectAdjacentEdges(3, 1, 2, 1, 10, 6, BarEdge::Bottom, true, true);
    const AdjacentEdges topRightBlocked = DetectAdjacentEdges(8, 0, 2, 1, 10, 6, BarEdge::Right, true, true);
    const AdjacentEdges bottomCorner = DetectAdjacentEdges(0, 5, 2, 1, 10, 6, BarEdge::Bottom, true, true);
    if (!Require(topLeft.top && topLeft.left && !topLeft.right && !topLeft.bottom, "top-left corner box detects top and left edges") ||
        !Require(!middle.Any(), "middle box detects no adjacent edge") ||
        !Require(topRightBlocked.top && !topRightBlocked.left && !topRightBlocked.right, "adjacent check skips Atrium bar edge") ||
        !Require(bottomCorner.bottom && bottomCorner.left, "bottom-row corner detects bottom and left edges when allowed")) {
        return false;
    }

    const FileBoxGridMetrics sm = ComputeFileBoxGrid(164.f, 164.f, 6, true, false);
    const FileBoxGridMetrics md = ComputeFileBoxGrid(344.f, 164.f, 12, true, false);
    if (!Require(sm.columns == 2 && md.columns == 4, "small has 2 cols, medium has 4 cols"))
        return false;
    const D2D1_RECT_F sb = FileBoxScrollBarRect(md, 344.f, 0.f);
    if (!Require(md.scrollMax > 0.f && Near(sb.right - sb.left, 1.f), "1 DIP scrollbar computed when overflowing"))
        return false;

    return true;
}

bool TestFilesystemOperations()
{
    TempDirGuard tmp(L"atrium_filebox_fs_test");
    if (!Require(SanitizeBoxFolderName(L"CON") == L"CON Box", "reserved CON name guarded") ||
        !Require(SanitizeBoxFolderName(L"Work: 2026/Q4?") == L"Work_ 2026_Q4_", "illegal chars sanitized") ||
        !Require(SanitizeBoxFolderName(L"   ") == L"File Box", "empty name falls back to File Box")) {
        return false;
    }

    const std::wstring boxesRoot = (tmp.root / L"Boxes").wstring();
    const std::wstring boxA = EnsureManagedBoxDir(L"Work", boxesRoot);
    const std::wstring boxA2 = EnsureManagedBoxDir(L"Work", boxesRoot);
    if (!Require(!boxA.empty() && !boxA2.empty() && !IsSamePath(boxA, boxA2) && boxA2.find(L"Work (2)") != std::wstring::npos,
                 "duplicate box titles receive unique suffix folders")) {
        return false;
    }

    const std::wstring srcDir = (tmp.root / L"Desktop").wstring();
    EnsureDirectoryTree(srcDir);
    EnsureDirectoryTree((tmp.root / L"Desktop\\SubFolder").wstring());
    WriteSampleFile(std::filesystem::path(srcDir) / L"App.url", "[InternetShortcut]\r\nURL=https://example.com\r\n");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Photo.png", "pngdata");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Report10.txt", "ten");
    WriteSampleFile(std::filesystem::path(srcDir) / L"Report2.txt", "two");
    WriteSampleFile(std::filesystem::path(srcDir) / L"desktop.ini", "system");
    SetFileAttributesW((std::filesystem::path(srcDir) / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    const auto desktopItems = EnumerateBoxFolder(srcDir, BoxSortMode::Name);
    if (!Require(desktopItems.size() == 5, "desktop enumeration skips hidden desktop.ini and yields 5 items"))
        return false;
    if (!Require(desktopItems[0].isDir && desktopItems[0].displayName == L"SubFolder", "folder sorts first in Name sort") ||
        !Require(desktopItems[1].displayName == L"App" && desktopItems[1].isShortcut, "shortcut strips .url display name") ||
        !Require(desktopItems[2].displayName == L"Photo.png", "Photo follows App") ||
        !Require(desktopItems[3].displayName == L"Report2.txt" && desktopItems[4].displayName == L"Report10.txt",
                 "natural sort orders Report2 before Report10")) {
        return false;
    }

    const std::wstring subBoxDir = (std::filesystem::path(srcDir) / L"ExistingBox").wstring();
    EnsureDirectoryTree(subBoxDir);

    const auto kindSorted = EnumerateBoxFolder(srcDir, BoxSortMode::Kind);
    if (!Require(kindSorted.size() == 6 && kindSorted[0].isDir && kindSorted[1].isDir, "Kind sort groups directories first"))
        return false;

    const std::wstring copySrc = (std::filesystem::path(srcDir) / L"Report2.txt").wstring();
    const BoxTransferResult copy1 = TransferFilesToFolder({copySrc}, boxA, true);
    const BoxTransferResult copy2 = TransferFilesToFolder({copySrc}, boxA, true);
    if (!Require(copy1.succeeded == 1 && copy2.succeeded == 1, "copy into box succeeds twice") ||
        !Require(std::filesystem::exists(copy1.destPaths[0]) && std::filesystem::exists(copy2.destPaths[0]), "both copied files exist") ||
        !Require(copy2.destPaths[0].find(L"Report2 (2).txt") != std::wstring::npos, "conflict copy auto-renames without overwriting")) {
        return false;
    }

    const BoxTransferResult selfGuard = TransferFilesToFolder({srcDir}, subBoxDir, false);
    if (!Require(selfGuard.succeeded == 0 && selfGuard.failed == 1, "moving ancestor folder into its descendant is rejected"))
        return false;

    const std::wstring moveSrc = (std::filesystem::path(srcDir) / L"Report10.txt").wstring();
    const BoxTransferResult moveRes = TransferFilesToFolder({moveSrc}, boxA2, false);
    if (!Require(moveRes.succeeded == 1 && !std::filesystem::exists(moveSrc) && std::filesystem::exists(moveRes.destPaths[0]),
                 "move transfers file into box and removes source")) {
        return false;
    }

    const std::wstring fakeDesktop = (tmp.root / L"ReturnTarget").wstring();
    EnsureDirectoryTree(fakeDesktop);
    const BoxTransferResult retRes = ReturnFolderFilesToDesktop(boxA2, fakeDesktop, true);
    if (!Require(retRes.succeeded == 1 && !std::filesystem::exists(boxA2) && std::filesystem::exists(std::filesystem::path(fakeDesktop) / L"Report10.txt"),
                 "ReturnFolderFilesToDesktop moves items back and removes empty box directory")) {
        return false;
    }

    const std::filesystem::path nestedDirSrc = std::filesystem::path(srcDir) / L"NestedTree";
    EnsureDirectoryTree((nestedDirSrc / L"Sub").wstring());
    WriteSampleFile(nestedDirSrc / L"Sub\\Leaf.txt", "leafdata");
    const std::wstring dirDestParent = (tmp.root / L"DirDest").wstring();
    EnsureDirectoryTree(dirDestParent);
    const BoxTransferResult dirMove = TransferFilesToFolder({nestedDirSrc.wstring()}, dirDestParent, false);
    if (!Require(dirMove.succeeded == 1 && !std::filesystem::exists(nestedDirSrc) &&
                     std::filesystem::exists(std::filesystem::path(dirDestParent) / L"NestedTree\\Sub\\Leaf.txt"),
                 "same-volume directory move relocates tree and preserves nested files")) {
        return false;
    }

    const std::filesystem::path cancelSrc = std::filesystem::path(srcDir) / L"CancelCheck.txt";
    WriteSampleFile(cancelSrc, "keep");
    const std::filesystem::path cancelDestDir = tmp.root / L"CancelDest";
    EnsureDirectoryTree(cancelDestDir.wstring());
    std::atomic<bool> cancel{true};
    const BoxTransferResult cancelRes = TransferFilesToFolder({cancelSrc.wstring()}, cancelDestDir.wstring(), true, &cancel);
    if (!Require(cancelRes.succeeded == 0 && std::filesystem::exists(cancelSrc) && !std::filesystem::exists(cancelDestDir / L"CancelCheck.txt"),
                 "pre-cancelled transfer aborts without copying source")) {
        return false;
    }

    if (!Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\Documents") == L"C:\\Users\\Alice\\Documents\\Atrium Boxes",
                 "same-volume Desktop keeps managed boxes under Documents") ||
        !Require(ResolveManagedBoxesRoot(L"D:\\Desktop", L"C:\\Users\\Alice\\Documents") == L"D:\\Atrium Boxes",
                 "cross-volume Desktop places managed boxes on Desktop drive") ||
        !Require(ResolveManagedBoxesRoot(L"D:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\Documents") == L"D:\\Users\\Alice\\Atrium Boxes",
                 "cross-volume Desktop under user dir places Atrium Boxes alongside Desktop")) {
        return false;
    }

    const std::filesystem::path batchSrcA = std::filesystem::path(srcDir) / L"BatchA.txt";
    const std::filesystem::path batchSrcB = std::filesystem::path(srcDir) / L"BatchB.txt";
    WriteSampleFile(batchSrcA, "alpha");
    WriteSampleFile(batchSrcB, "beta");
    const std::filesystem::path batchDest = tmp.root / L"BatchDest";
    EnsureDirectoryTree(batchDest.wstring());
    const BoxTransferResult batchCopy = TransferFilesToFolder({batchSrcA.wstring(), batchSrcB.wstring()}, batchDest.wstring(), true);
    if (!Require(batchCopy.succeeded == 2 && batchCopy.failed == 0 && batchCopy.destPaths.size() == 2 &&
                     std::filesystem::exists(batchDest / L"BatchA.txt") && std::filesystem::exists(batchDest / L"BatchB.txt"),
                 "batched multi-file copy transfers all items cleanly")) {
        return false;
    }

    const std::filesystem::path mixedFile = std::filesystem::path(srcDir) / L"MixedLeaf.txt";
    const std::filesystem::path mixedDir = std::filesystem::path(srcDir) / L"MixedFolder";
    WriteSampleFile(mixedFile, "mixedfile");
    EnsureDirectoryTree((mixedDir / L"Inner").wstring());
    WriteSampleFile(mixedDir / L"Inner\\Item.txt", "nesteditem");
    const std::filesystem::path mixedDest = tmp.root / L"MixedDest";
    EnsureDirectoryTree(mixedDest.wstring());
    const BoxTransferResult mixedMove = TransferFilesToFolder({mixedFile.wstring(), mixedDir.wstring()}, mixedDest.wstring(), false);
    if (!Require(mixedMove.succeeded == 2 && mixedMove.failed == 0 && !std::filesystem::exists(mixedFile) && !std::filesystem::exists(mixedDir) &&
                     std::filesystem::exists(mixedDest / L"MixedLeaf.txt") &&
                     std::filesystem::exists(mixedDest / L"MixedFolder\\Inner\\Item.txt"),
                 "mixed batch move removes both file and directory sources and preserves nested contents")) {
        return false;
    }

    return true;
}

bool TestFileBoxWatch()
{
    TempDirGuard tmp(L"atrium_filebox_watch_test");
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<int> hits{0};

    FileBoxWatch watch;
    if (!Require(watch.Start(tmp.root.wstring(),
                             [&]() {
                                 hits.fetch_add(1);
                                 std::lock_guard lock(mu);
                                 cv.notify_all();
                             }),
                 "FileBoxWatch starts on temp directory")) {
        return false;
    }

    WriteSampleFile(tmp.root / L"hello.txt", "world");
    {
        std::unique_lock lock(mu);
        cv.wait_for(lock, std::chrono::milliseconds(3000), [&]() { return hits.load() > 0; });
    }
    if (!Require(hits.load() > 0, "FileBoxWatch observes newly created file"))
        return false;

    watch.Stop();
    return Require(!watch.Active(), "FileBoxWatch stops cleanly");
}

bool TestDesktopExposureCheck()
{
    const RECT mon{0, 0, 1920, 1080};
    auto mkWin = [&](std::wstring cls, RECT r, bool hasCaption = true) {
        StackWindow w;
        w.cls = std::move(cls);
        w.rect = r;
        w.visible = true;
        w.hasCaption = hasCaption;
        return w;
    };
    const StackWindow progman = mkWin(L"Progman", mon, false);
    const StackWindow maxApp = mkWin(L"Chrome_WidgetWin_1", mon, true);
    const POINT topCenter{960, 4};

    if (!Require(IsDesktopExposedAt({progman}, topCenter, mon), "bare desktop is exposed"))
        return false;
    if (!Require(!IsDesktopExposedAt({maxApp, progman}, topCenter, mon), "maximized app blocks edge hover"))
        return false;

    StackWindow showDesktop = mkWin(L"WorkerW", mon, false);
    showDesktop.hasDefView = true;
    if (!Require(IsDesktopExposedAt({showDesktop, maxApp}, topCenter, mon), "Win+D desktop host above app exposes edge hover"))
        return false;

    StackWindow minimized = maxApp;
    minimized.iconic = true;
    StackWindow cloaked = maxApp;
    cloaked.cloaked = true;
    if (!Require(IsDesktopExposedAt({minimized, cloaked, progman}, topCenter, mon), "minimized and cloaked windows do not block"))
        return false;

    StackWindow dragGhost = mkWin(L"SysDragImage", mon, false);
    dragGhost.clickThrough = true;
    if (!Require(IsDesktopExposedAt({dragGhost, progman}, topCenter, mon), "click-through drag image does not block"))
        return false;

    StackWindow topmostApp = mkWin(L"Chrome_WidgetWin_1", mon, true);
    topmostApp.topmost = true;
    if (!Require(!IsDesktopExposedAt({topmostApp, progman}, topCenter, mon), "always-on-top app blocks edge hover"))
        return false;

    const StackWindow leftHalf = mkWin(L"Notepad", RECT{0, 0, 960, 1080}, true);
    if (!Require(!IsDesktopExposedAt({leftHalf, progman}, POINT{200, 4}, mon) && IsDesktopExposedAt({leftHalf, progman}, POINT{1400, 4}, mon),
                 "half-screen app blocks only its covered region")) {
        return false;
    }

    StackWindow widgetWin = mkWin(L"AtriumSurface", mon, false);
    widgetWin.ours = true;
    widgetWin.widget = true;
    StackWindow barWin = mkWin(L"AtriumBar", RECT{0, 0, 1920, 48}, false);
    barWin.ours = true;
    if (!Require(IsDesktopExposedAt({widgetWin, progman}, topCenter, mon) && !IsDesktopExposedAt({barWin, progman}, topCenter, mon),
                 "widget window does not self-block while Atrium bar/menu does")) {
        return false;
    }

    const StackWindow game = mkWin(L"UnrealWindow", mon, false);
    return Require(!IsDesktopExposedAt({game, progman}, topCenter, mon), "borderless fullscreen app blocks edge hover");
}

bool TestStashAndRestoreDesktop()
{
    if (IsSafeFileNameSegment(L"") || IsSafeFileNameSegment(L".") || IsSafeFileNameSegment(L"..") || IsSafeFileNameSegment(L"a\\b") ||
        IsSafeFileNameSegment(L"a/b") || IsSafeFileNameSegment(L"C:x") || !IsSafeFileNameSegment(L"笔记.txt")) {
        return Require(false, "IsSafeFileNameSegment validates segments properly");
    }

    TempDirGuard tmp(L"atrium_filebox_stash_test");
    const std::filesystem::path desktop = tmp.root / L"Desktop";
    const std::filesystem::path box1 = tmp.root / L"Boxes\\Box1";
    const std::filesystem::path box2 = tmp.root / L"Boxes\\Box2";
    EnsureDirectoryTree(desktop.wstring());
    EnsureDirectoryTree(box1.wstring());
    EnsureDirectoryTree(box2.wstring());

    WriteSampleFile(desktop / L"README.md", "existing desktop");
    WriteSampleFile(box1 / L"README.md", "from box 1");
    EnsureDirectoryTree((box1 / L"Docs").wstring());
    WriteSampleFile(box1 / L"Docs\\Plan.txt", "plan");
    WriteSampleFile(box2 / L"README.md", "from box 2");
    WriteSampleFile(box2 / L"DeletedWhileClosed.txt", "transient");

    const BoxStashResult stash1 = StashFolderFilesToDesktop(box1.wstring(), desktop.wstring());
    const BoxStashResult stash2 = StashFolderFilesToDesktop(box2.wstring(), desktop.wstring());
    if (!Require(stash1.moved == 2 && stash1.skipped == 0 && stash2.moved == 2 && stash2.skipped == 0,
                 "stashing both boxes moves all items to desktop") ||
        !Require(std::filesystem::exists(desktop / L"README (2).md") && std::filesystem::exists(desktop / L"README (3).md") &&
                     std::filesystem::exists(desktop / L"Docs\\Plan.txt") && std::filesystem::exists(box1) && std::filesystem::exists(box2) &&
                     EnumerateBoxFolder(box1.wstring(), BoxSortMode::Name).empty() &&
                     EnumerateBoxFolder(box2.wstring(), BoxSortMode::Name).empty(),
                 "stashed conflicts auto-rename and keep empty box folders") ||
        !Require(std::filesystem::exists(desktop / L"README.md"), "existing desktop README.md remains untouched")) {
        return false;
    }

    std::error_code ec;
    std::filesystem::remove(desktop / L"DeletedWhileClosed.txt", ec);

    const BoxRestoreResult restore1 = RestoreBoxFilesFromDesktop(box1.wstring(), stash1.items, desktop.wstring());
    const BoxRestoreResult restore2 = RestoreBoxFilesFromDesktop(box2.wstring(), stash2.items, desktop.wstring());
    if (!Require(restore1.succeeded == 2 && restore1.failed == 0 && restore1.remainingItems.empty() && restore2.succeeded == 1 &&
                     restore2.failed == 0 && restore2.remainingItems.empty(),
                 "restore moves surviving stashed items back and skips deleted ones") ||
        !Require(std::filesystem::exists(box1 / L"README.md") && std::filesystem::exists(box1 / L"Docs\\Plan.txt") &&
                     std::filesystem::exists(box2 / L"README.md") && !std::filesystem::exists(desktop / L"README (2).md") &&
                     !std::filesystem::exists(desktop / L"README (3).md"),
                 "restored files regain original box names cleanly")) {
        return false;
    }

    std::ifstream checkDesktop(desktop / L"README.md", std::ios::binary);
    std::ifstream checkBox1(box1 / L"README.md", std::ios::binary);
    std::ifstream checkBox2(box2 / L"README.md", std::ios::binary);
    std::string dBytes, b1Bytes, b2Bytes;
    std::getline(checkDesktop, dBytes);
    std::getline(checkBox1, b1Bytes);
    std::getline(checkBox2, b2Bytes);
    return Require(dBytes == "existing desktop" && b1Bytes == "from box 1" && b2Bytes == "from box 2",
                   "existing desktop and per-box contents stay isolated across stash/restore");
}

bool TestBottomEdgeAndDockAvoidance()
{
    if (!Require(ParseBoxCollapseMode(L"edge-bottom") == BoxCollapseMode::EdgeBottom, "parse edge-bottom") ||
        !Require(std::wstring(BoxCollapseModeName(BoxCollapseMode::EdgeBottom)) == L"edge-bottom", "name edge-bottom") ||
        !Require(IsEdgeDrawerMode(BoxCollapseMode::EdgeBottom) && IsHorizontalEdgeDrawer(BoxCollapseMode::EdgeBottom) &&
                     !IsVerticalEdgeDrawer(BoxCollapseMode::EdgeBottom),
                 "edge-bottom classifies as horizontal edge drawer")) {
        return false;
    }

    const RECT work{0, 0, 1280, 900};
    auto singleBottom = [&](float expandT) {
        return ResolveEdgeDrawersLayout({{0, BoxCollapseMode::EdgeBottom, 0, 0.5f, 344.f, 164.f, expandT, L"Bottom"}}, work, 1.f, true)[0];
    };
    const EdgeDrawerLayout open = singleBottom(1.f);
    const EdgeDrawerLayout cap = singleBottom(kBoxEdgeCapsulePhase);
    const EdgeDrawerLayout slide = singleBottom(kBoxEdgeCapsulePhase * 0.5f);
    const EdgeDrawerLayout hidden = singleBottom(0.f);

    if (!Require(open.openHostRectPx.bottom == work.bottom - long(kBoxDrawerEdgeOffsetDip) &&
                     (open.openHostRectPx.bottom - open.openHostRectPx.top) == 164 && Near(open.opacity, 1.f),
                 "edge-bottom anchors open panel upward from bottom edge") ||
        !Require(Near(cap.visibleInHost.bottom - cap.visibleInHost.top, kBoxCapsuleThickness) && Near(cap.visibleInHost.bottom, 164.f) &&
                     Near(cap.cornerRadiusDip, 19.f),
                 "edge-bottom collapses to bottom-anchored capsule before hiding") ||
        !Require(slide.hostRectPx.top > slide.openHostRectPx.top && slide.opacity > 0.35f && slide.opacity < 0.65f,
                 "edge-bottom stage 2 slides capsule downward while fading") ||
        !Require(hidden.tabRectPx.bottom == work.bottom && (hidden.tabRectPx.bottom - hidden.tabRectPx.top) == long(kBoxEdgeTriggerDip),
                 "edge-bottom keeps flush 6 DIP bottom trigger strip")) {
        return false;
    }

    const RECT keepBottom = EdgeKeepOpenRect(BoxCollapseMode::EdgeBottom, open.openHostRectPx, work);
    if (!Require(keepBottom.bottom == work.bottom && keepBottom.top == open.openHostRectPx.top, "EdgeKeepOpenRect bridges gap down to bottom") ||
        !Require(!ShouldDetachFromEdge(BoxCollapseMode::EdgeBottom, POINT{500, 870}, work, 1.f) &&
                     ShouldDetachFromEdge(BoxCollapseMode::EdgeBottom, POINT{500, 830}, work, 1.f),
                 "edge-bottom detaches cleanly past 48 DIP upward pull")) {
        return false;
    }

    const BottomDockAvoidance wideDock{true, RECT{120, 830, 1160, 900}, 1040};
    if (!Require(!CanDockAtBottomEdge(work, 1.f, wideDock), "wide base Dock disables bottom-edge docking") ||
        !Require(!DetectEdgeSnap(POINT{60, 895}, RECT{40, 730, 384, 894}, work, 1.f, BarEdge::Bottom, true, wideDock).has_value(),
                 "snap refuses bottom edge when base Dock leaves insufficient room")) {
        return false;
    }

    const RECT fullWork{0, 0, 1920, 1080};
    const BottomDockAvoidance modDock{true, RECT{660, 1010, 1260, 1080}, 480};
    if (!Require(CanDockAtBottomEdge(fullWork, 1.f, modDock), "moderate base Dock leaves room on sides for bottom edge") ||
        !Require(!DetectEdgeSnap(POINT{960, 1075}, RECT{780, 910, 1124, 1074}, fullWork, 1.f, BarEdge::Bottom, true, modDock).has_value(),
                 "cursor over bottom Dock does not snap to bottom edge")) {
        return false;
    }
    const auto leftSnap = DetectEdgeSnap(POINT{200, 1075}, RECT{40, 910, 384, 1074}, fullWork, 1.f, BarEdge::Bottom, true, modDock);
    if (!Require(leftSnap.has_value() && *leftSnap == BoxCollapseMode::EdgeBottom, "cursor on clear bottom-left span snaps to EdgeBottom"))
        return false;

    const auto splitBottom = ResolveEdgeDrawersLayout(
        {
            {1, BoxCollapseMode::EdgeBottom, 0, 0.15f, 344.f, 164.f, 1.f, L"LeftSide"},
            {2, BoxCollapseMode::EdgeBottom, 1, 0.85f, 344.f, 164.f, 1.f, L"RightSide"},
        },
        fullWork, 1.f, true, modDock);
    if (!Require(splitBottom.size() == 2 && splitBottom[0].tabRectPx.right < modDock.barRectPx.left &&
                     splitBottom[0].openHostRectPx.right < modDock.barRectPx.left && splitBottom[1].tabRectPx.left > modDock.barRectPx.right &&
                     splitBottom[1].openHostRectPx.left > modDock.barRectPx.right,
                 "bottom drawers split cleanly around live bottom Dock rect")) {
        return false;
    }

    const auto centerSnapNoBar = DetectEdgeSnap(POINT{960, 1075}, RECT{780, 910, 1124, 1074}, fullWork, 1.f, BarEdge::Bottom, false);
    return Require(centerSnapNoBar.has_value() && *centerSnapNoBar == BoxCollapseMode::EdgeBottom,
                   "bottom center snaps freely when Dock is disabled");
}

bool TestFlatPoolAndSafeDirCleanup()
{
    TempDirGuard tmp(L"atrium_flat_pool_test");
    const std::filesystem::path emptyDir = tmp.root / L"EmptyBox";
    const std::filesystem::path metaOnlyDir = tmp.root / L"MetaOnlyBox";
    const std::filesystem::path guardedDir = tmp.root / L"GuardedBox";
    EnsureDirectoryTree(emptyDir.wstring());
    EnsureDirectoryTree(metaOnlyDir.wstring());
    EnsureDirectoryTree(guardedDir.wstring());
    WriteSampleFile(metaOnlyDir / L"desktop.ini", "ini");
    SetFileAttributesW((metaOnlyDir / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    WriteSampleFile(metaOnlyDir / L"Thumbs.db", "thumbs");
    WriteSampleFile(guardedDir / L"hidden_user.txt", "keepme");
    SetFileAttributesW((guardedDir / L"hidden_user.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);

    if (!Require(RemoveEmptyBoxDirectory(emptyDir.wstring()) && !std::filesystem::exists(emptyDir), "RemoveEmptyBoxDirectory deletes empty dir") ||
        !Require(RemoveEmptyBoxDirectory(metaOnlyDir.wstring()) && !std::filesystem::exists(metaOnlyDir),
                 "RemoveEmptyBoxDirectory removes shell metadata-only dir") ||
        !Require(!RemoveEmptyBoxDirectory(guardedDir.wstring()) && std::filesystem::exists(guardedDir / L"hidden_user.txt"),
                 "RemoveEmptyBoxDirectory preserves dir with hidden user file")) {
        return false;
    }

    const std::filesystem::path desktop = tmp.root / L"Desktop";
    const std::filesystem::path pool = tmp.root / L"Atrium Boxes";
    EnsureDirectoryTree(desktop.wstring());
    EnsureDirectoryTree(pool.wstring());
    WriteSampleFile(pool / L"box1.txt", "one");
    WriteSampleFile(pool / L"box2.txt", "two");
    WriteSampleFile(pool / L"desktop.ini", "ini");
    SetFileAttributesW((pool / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    FileBoxWatch watch;
    if (!Require(watch.Start(pool.wstring(), []() {}), "FileBoxWatch attaches to shared flat pool"))
        return false;

    const BoxTransferResult ret1 = ReturnNamedFilesToDesktop(pool.wstring(), {L"box1.txt"}, desktop.wstring(), false);
    if (!Require(ret1.succeeded == 1 && std::filesystem::exists(desktop / L"box1.txt") && std::filesystem::exists(pool / L"box2.txt") &&
                     std::filesystem::exists(pool),
                 "removing first managed box returns only its items and keeps pool for remaining boxes")) {
        return false;
    }

    watch.Stop();
    const BoxTransferResult ret2 = ReturnNamedFilesToDesktop(pool.wstring(), {L"box2.txt"}, desktop.wstring(), true);
    if (!Require(ret2.succeeded == 1 && std::filesystem::exists(desktop / L"box2.txt") && !std::filesystem::exists(pool),
                 "stopping watch before removing last box deletes empty shared pool directory cleanly")) {
        return false;
    }

    EnsureDirectoryTree(pool.wstring());
    WriteSampleFile(desktop / L"Shared.txt", "desktopcopy");
    WriteSampleFile(pool / L"Shared.txt", "inboxa");
    WriteSampleFile(pool / L"KeepInB.txt", "inboxb");
    const BoxStashResult stashA = StashNamedFilesToDesktop(pool.wstring(), {L"Shared.txt"}, desktop.wstring());
    if (!Require(stashA.moved == 1 && std::filesystem::exists(desktop / L"Shared (2).txt") && std::filesystem::exists(pool / L"KeepInB.txt"),
                 "StashNamedFilesToDesktop moves only owned item and auto-renames desktop conflict")) {
        return false;
    }
    const BoxRestoreResult restoreA = RestoreBoxFilesFromDesktop(pool.wstring(), stashA.items, desktop.wstring());
    return Require(restoreA.succeeded == 1 && restoreA.remainingItems.empty() && std::filesystem::exists(pool / L"Shared.txt") &&
                       !std::filesystem::exists(desktop / L"Shared (2).txt") && std::filesystem::exists(desktop / L"Shared.txt"),
                   "RestoreBoxFilesFromDesktop restores box file without clobbering desktop file");
}

bool TestLockedFilesAtomicCrossMoveAndCaseConflict()
{
    TempDirGuard tmp(L"atrium_filebox_safety_test");
    const std::filesystem::path srcDir = tmp.root / L"Src";
    const std::filesystem::path dstDir = tmp.root / L"Dst";
    EnsureDirectoryTree(srcDir.wstring());
    EnsureDirectoryTree(dstDir.wstring());

    // 1. Case-insensitive duplicate naming (Report.pdf vs report.pdf).
    WriteSampleFile(dstDir / L"Report.pdf", "existing-upper");
    WriteSampleFile(srcDir / L"report.pdf", "incoming-lower");
    const BoxTransferResult caseMove = TransferFilesToFolder({(srcDir / L"report.pdf").wstring()}, dstDir.wstring(), false);
    if (!Require(caseMove.succeeded == 1 && caseMove.failed == 0 && std::filesystem::exists(dstDir / L"Report.pdf") &&
                     std::filesystem::exists(dstDir / L"report (2).pdf"),
                 "case-insensitive collision generates numbered filename without overwriting")) {
        return false;
    }

    // 2. Locked file stays untouched while unlocked sibling in same batch still succeeds.
    const std::filesystem::path lockedFile = srcDir / L"Locked.docx";
    const std::filesystem::path freeFile = srcDir / L"Free.txt";
    WriteSampleFile(lockedFile, "locked-content");
    WriteSampleFile(freeFile, "free-content");
    HANDLE lockHandle = CreateFileW(lockedFile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!Require(lockHandle != INVALID_HANDLE_VALUE, "acquire exclusive handle on test file"))
        return false;

    const BoxTransferResult mixedRes = TransferFilesToFolder({lockedFile.wstring(), freeFile.wstring()}, dstDir.wstring(), false);
    CloseHandle(lockHandle);
    if (!Require(mixedRes.succeeded == 1 && mixedRes.failed == 1 && mixedRes.lockedFailed == 1 && mixedRes.destPaths.size() == 1 &&
                     std::filesystem::exists(lockedFile) && !std::filesystem::exists(dstDir / L"Locked.docx") && !std::filesystem::exists(freeFile) &&
                     std::filesystem::exists(dstDir / L"Free.txt"),
                 "locked file fails safely without losing sibling transfer tracking")) {
        return false;
    }

    // 3. SafeAtomicCrossVolumeMoveFile moves cleanly, refuses overwrite, and leaves no .atrium-tmp files.
    const std::filesystem::path atomicSrc = srcDir / L"Atomic.bin";
    const std::filesystem::path atomicDst = dstDir / L"Atomic.bin";
    WriteSampleFile(atomicSrc, "atomic-payload-12345");
    DWORD err = ERROR_SUCCESS;
    if (!Require(SafeAtomicCrossVolumeMoveFile(atomicSrc.wstring(), atomicDst.wstring(), nullptr, &err) && err == ERROR_SUCCESS &&
                     !std::filesystem::exists(atomicSrc) && std::filesystem::exists(atomicDst),
                 "SafeAtomicCrossVolumeMoveFile copies via temp, verifies, renames, and deletes source")) {
        return false;
    }
    WriteSampleFile(atomicSrc, "second-payload");
    if (!Require(!SafeAtomicCrossVolumeMoveFile(atomicSrc.wstring(), atomicDst.wstring(), nullptr, &err) && err == ERROR_ALREADY_EXISTS &&
                     std::filesystem::exists(atomicSrc),
                 "SafeAtomicCrossVolumeMoveFile refuses to overwrite existing destination")) {
        return false;
    }

    // 3b. Read-only file crosses SafeAtomicCrossVolumeMoveFile cleanly, preserves FILE_ATTRIBUTE_READONLY, and leaves no temp files.
    const std::filesystem::path roSrc = srcDir / L"ReadOnly.txt";
    const std::filesystem::path roDst = dstDir / L"ReadOnly.txt";
    WriteSampleFile(roSrc, "readonly-payload");
    SetFileAttributesW(roSrc.c_str(), FILE_ATTRIBUTE_READONLY);
    if (!Require(SafeAtomicCrossVolumeMoveFile(roSrc.wstring(), roDst.wstring(), nullptr, &err) && err == ERROR_SUCCESS &&
                     !std::filesystem::exists(roSrc) && std::filesystem::exists(roDst) &&
                     (GetFileAttributesW(roDst.c_str()) & FILE_ATTRIBUTE_READONLY) != 0,
                 "SafeAtomicCrossVolumeMoveFile moves read-only file and preserves read-only attribute")) {
        SetFileAttributesW(roSrc.c_str(), FILE_ATTRIBUTE_NORMAL);
        SetFileAttributesW(roDst.c_str(), FILE_ATTRIBUTE_NORMAL);
        return false;
    }
    SetFileAttributesW(roDst.c_str(), FILE_ATTRIBUTE_NORMAL);

    for (const auto& entry : std::filesystem::directory_iterator(dstDir)) {
        if (!Require(!entry.path().filename().wstring().starts_with(L".atrium-tmp-"), "no stray .atrium-tmp files left behind"))
            return false;
    }

    // 3c. Hidden user files in a managed box are still returned/stashed to Desktop (never stranded).
    const std::filesystem::path hidBox = tmp.root / L"HiddenBox";
    const std::filesystem::path hidDesk = tmp.root / L"HiddenDesk";
    EnsureDirectoryTree(hidBox.wstring());
    EnsureDirectoryTree(hidDesk.wstring());
    WriteSampleFile(hidBox / L"secret.env", "token=1");
    SetFileAttributesW((hidBox / L"secret.env").c_str(), FILE_ATTRIBUTE_HIDDEN);
    WriteSampleFile(hidBox / L"desktop.ini", "meta");
    SetFileAttributesW((hidBox / L"desktop.ini").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    const BoxTransferResult hidRet = ReturnFolderFilesToDesktop(hidBox.wstring(), hidDesk.wstring(), true);
    if (!Require(hidRet.succeeded == 1 && hidRet.failed == 0 && std::filesystem::exists(hidDesk / L"secret.env") &&
                     !std::filesystem::exists(hidDesk / L"desktop.ini") && !std::filesystem::exists(hidBox),
                 "ReturnFolderFilesToDesktop returns hidden user files while skipping desktop.ini and removing empty box dir")) {
        return false;
    }

    // 3d. OneDrive sync-domain alignment keeps Atrium Boxes inside the same sync domain as Desktop.
    const std::vector<std::wstring> syncRoots = {L"C:\\Users\\Alice\\OneDrive"};
    if (!Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\OneDrive\\Desktop", L"C:\\Users\\Alice\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\OneDrive\\Atrium Boxes",
                 "OneDrive Desktop with local Documents keeps Atrium Boxes inside OneDrive") ||
        !Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\Desktop", L"C:\\Users\\Alice\\OneDrive\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\Atrium Boxes",
                 "local Desktop with OneDrive Documents keeps Atrium Boxes local alongside Desktop") ||
        !Require(ResolveManagedBoxesRoot(L"C:\\Users\\Alice\\OneDrive\\Desktop", L"C:\\Users\\Alice\\OneDrive\\Documents", syncRoots) ==
                     L"C:\\Users\\Alice\\OneDrive\\Documents\\Atrium Boxes",
                 "Desktop and Documents both inside OneDrive keep Atrium Boxes under OneDrive Documents")) {
        return false;
    }

    // 4. RestoreBoxFilesFromDesktop retains failed locked items in remainingItems.
    const std::filesystem::path stashDesk = tmp.root / L"StashDesk";
    const std::filesystem::path stashBox = tmp.root / L"StashBox";
    EnsureDirectoryTree(stashDesk.wstring());
    EnsureDirectoryTree(stashBox.wstring());
    const std::filesystem::path busyDesktopFile = stashDesk / L"Busy.txt";
    WriteSampleFile(busyDesktopFile, "busy");
    HANDLE busyHandle = CreateFileW(busyDesktopFile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!Require(busyHandle != INVALID_HANDLE_VALUE, "lock stashed desktop file for restore check"))
        return false;
    const BoxRestoreResult failedRestore =
        RestoreBoxFilesFromDesktop(stashBox.wstring(), {StashedBoxItem{L"Busy.txt", L"Busy.txt"}}, stashDesk.wstring());
    CloseHandle(busyHandle);
    return Require(failedRestore.succeeded == 0 && failedRestore.failed == 1 && failedRestore.remainingItems.size() == 1 &&
                       failedRestore.remainingItems[0].desktopName == L"Busy.txt",
                   "RestoreBoxFilesFromDesktop keeps locked items in remainingItems for retry");
}

bool TestMultiMonitorAndStageSideAvoidance()
{
    const RECT primary{0, 0, 1920, 1080};
    const RECT rightMonitor{1920, 0, 3840, 1080};
    const RECT topMonitor{0, -1080, 1920, 0};

    const BlockedEdges primaryBlocked = DetectInteriorMonitorEdges(primary, {primary, rightMonitor, topMonitor});
    if (!Require(!primaryBlocked.left && primaryBlocked.right && primaryBlocked.top && !primaryBlocked.bottom,
                 "DetectInteriorMonitorEdges marks shared right and top monitor edges")) {
        return false;
    }

    BlockedEdges stageLeftBlocked;
    stageLeftBlocked.left = true;
    const auto blockedLeftSnap = DetectEdgeSnap(POINT{4, 400}, RECT{0, 300, 344, 464}, primary, 1.f, BarEdge::Bottom, true, {}, stageLeftBlocked);
    const AdjacentEdges blockedLeftAdj = DetectAdjacentEdges(0, 1, 2, 1, 10, 6, BarEdge::Bottom, true, true, stageLeftBlocked);
    return Require(!blockedLeftSnap.has_value(), "DetectEdgeSnap skips edge blocked by Stage Manager or adjacent monitor") &&
           Require(!blockedLeftAdj.left, "DetectAdjacentEdges disables menu option for blocked edge");
}

bool TestWindowRegionCoverage()
{
    struct RegionWindowGuard {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        const wchar_t* cls = L"AtriumTestRegionWin";
        bool registered = false;
        HWND hwnd = nullptr;
        ~RegionWindowGuard()
        {
            if (hwnd)
                DestroyWindow(hwnd);
            if (registered)
                UnregisterClassW(cls, inst);
        }
    } guard;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = guard.inst;
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = guard.cls;
    guard.registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    if (!Require(guard.registered, "register temp window class for region test"))
        return false;

    guard.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, guard.cls, L"", WS_POPUP, 200, 900, 1520, 180, nullptr, nullptr, guard.inst, nullptr);
    RECT raw{};
    if (!Require(guard.hwnd != nullptr && GetWindowRect(guard.hwnd, &raw) != FALSE, "create temp popup window and read raw rect"))
        return false;

    if (!Require(WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 760, raw.top + 100}) &&
                     WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 100, raw.top + 100}) &&
                     !WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left - 10, raw.top + 100}),
                 "window without region covers entire raw rect")) {
        return false;
    }

    HRGN pill = CreateRectRgn(560, 40, 960, 160);
    if (!Require(pill != nullptr, "create center pill HRGN"))
        return false;
    if (SetWindowRgn(guard.hwnd, pill, FALSE) == 0) {
        DeleteObject(pill);
        return Require(false, "SetWindowRgn center pill succeeds");
    }
    if (!Require(WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 760, raw.top + 100}) &&
                     !WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 150, raw.top + 100}) &&
                     !WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 1350, raw.top + 100}) &&
                     !WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 760, raw.top + 10}) &&
                     !WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 760, raw.top + 170}),
                 "clipped window region covers center pill only and excludes transparent side wings")) {
        return false;
    }

    HRGN emptyRgn = CreateRectRgn(0, 0, 0, 0);
    if (!Require(emptyRgn != nullptr, "create empty HRGN"))
        return false;
    if (SetWindowRgn(guard.hwnd, emptyRgn, FALSE) == 0) {
        DeleteObject(emptyRgn);
        return Require(false, "SetWindowRgn empty region succeeds");
    }
    if (!Require(!WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 760, raw.top + 100}), "empty window region covers no points"))
        return false;

    SetWindowRgn(guard.hwnd, nullptr, FALSE);
    return Require(WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 150, raw.top + 100}),
                   "clearing window region restores full rect coverage");
}

} // namespace

int main()
{
    const bool ok = TestModeParsers() && TestRollupGeometry() && TestEdgeDrawerAutoAlignAndShrink() && TestSnapDetachAndGrid() &&
                    TestFilesystemOperations() && TestFileBoxWatch() && TestDesktopExposureCheck() && TestStashAndRestoreDesktop() &&
                    TestBottomEdgeAndDockAvoidance() && TestFlatPoolAndSafeDirCleanup() && TestLockedFilesAtomicCrossMoveAndCaseConflict() &&
                    TestMultiMonitorAndStageSideAvoidance() && TestWindowRegionCoverage();
    return ok ? 0 : 1;
}
