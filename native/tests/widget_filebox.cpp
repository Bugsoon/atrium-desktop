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

    const AdjacentEdges topLeft = DetectAdjacentEdges(0, 0, 2, 10, BarEdge::Bottom, true);
    const AdjacentEdges middle = DetectAdjacentEdges(3, 1, 2, 10, BarEdge::Bottom, true);
    const AdjacentEdges topRightBlocked = DetectAdjacentEdges(8, 0, 2, 10, BarEdge::Right, true);
    if (!Require(topLeft.top && topLeft.left && !topLeft.right, "top-left corner box detects top and left edges") ||
        !Require(!middle.Any(), "middle box detects no adjacent edge") ||
        !Require(topRightBlocked.top && !topRightBlocked.left && !topRightBlocked.right, "adjacent check skips Atrium bar edge")) {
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

} // namespace

int main()
{
    const bool ok = TestModeParsers() && TestRollupGeometry() && TestEdgeDrawerAutoAlignAndShrink() && TestSnapDetachAndGrid() &&
                    TestFilesystemOperations() && TestFileBoxWatch() && TestDesktopExposureCheck();
    return ok ? 0 : 1;
}
