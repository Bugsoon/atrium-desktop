#include "shell/file_box_fs.h"
#include "ui/desktop_widgets.h"
#include "ui/widget_filebox_layout.h"
#include "ui/widget_stacking.h"

#include <windows.h>

#include <cmath>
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

bool Near(float a, float b, float eps = 0.75f) { return std::fabs(a - b) <= eps; }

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
                     Near(topSlide.visibleInHost.bottom - topSlide.visibleInHost.top, kBoxCapsuleThickness) && topSlide.opacity > 0.35f &&
                     topSlide.opacity < 0.65f && topSlide.hostRectPx.top < topSlide.openHostRectPx.top,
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
    crowded.reserve(6);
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
    return Require(sh0 == sh1 && sh0 == 344 && std::abs(sideCenter - 450) <= 2, "right edge capsules equal-height and vertically centered");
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
    return Require(md.scrollMax > 0.f && Near(sb.right - sb.left, 1.f), "1 DIP scrollbar computed when overflowing");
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

    if (!Require(open.openHostRectPx.bottom == work.bottom - long(kBoxDrawerEdgeOffsetDip) && (open.openHostRectPx.bottom - open.openHostRectPx.top) == 164 &&
                     Near(open.opacity, 1.f),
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
    return Require(centerSnapNoBar.has_value() && *centerSnapNoBar == BoxCollapseMode::EdgeBottom, "bottom center snaps freely when Dock is disabled");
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
        RegionWindowGuard() = default;
        RegionWindowGuard(const RegionWindowGuard&) = delete;
        RegionWindowGuard& operator=(const RegionWindowGuard&) = delete;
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
    return Require(WindowCoversScreenPoint(guard.hwnd, raw, POINT{raw.left + 150, raw.top + 100}), "clearing window region restores full rect coverage");
}

bool TestDesktopSysIconSyncDeferral()
{
    DesktopSysIconSyncGate gate;
    // No async fileop queued: sysicon sync runs immediately (e.g., box with sysicons only or menu toggle).
    if (!Require(gate.ActiveFileOps() == 0 && !gate.PendingSync(), "gate starts idle") ||
        !Require(gate.RequestSync() && !gate.PendingSync(), "idle RequestSync fires immediately")) {
        return false;
    }

    // Queueing ReturnFolder / ReturnAllManaged defers sysicon sync until WM_WIDGET_FILEOP_DONE.
    gate.OnFileOpQueued();
    if (!Require(gate.ActiveFileOps() == 1, "active count increments when fileop queued") ||
        !Require(!gate.RequestSync() && gate.PendingSync(), "RequestSync defers while fileop is active") ||
        !Require(gate.OnFileOpFinished() && gate.ActiveFileOps() == 0 && !gate.PendingSync(),
                 "OnFileOpFinished triggers deferred sysicon sync once active count reaches zero") ||
        !Require(!gate.OnFileOpFinished() && gate.ActiveFileOps() == 0, "extra completion does not underflow or double-sync")) {
        return false;
    }

    // Overlapping fileops (e.g., two boxes returned back-to-back, or RemoveNow inside OnBoxFileOpDone):
    // sysicon sync stays deferred until the LAST active op completes, and coalesces into a single sync.
    gate.OnFileOpQueued();
    gate.OnFileOpQueued();
    if (!Require(!gate.RequestSync() && gate.PendingSync(), "sync deferred while two ops are active") ||
        !Require(!gate.OnFileOpFinished() && gate.ActiveFileOps() == 1 && gate.PendingSync(),
                 "first completion keeps sync deferred while second fileop is still in flight") ||
        !Require(!gate.RequestSync(), "second RequestSync during active op coalesces into pending flag") ||
        !Require(gate.OnFileOpFinished() && gate.ActiveFileOps() == 0 && !gate.PendingSync(),
                 "final completion triggers single coalesced sync")) {
        return false;
    }

    // Fileop without any sysicon change never triggers a spurious sync on completion.
    gate.OnFileOpQueued();
    if (!Require(!gate.OnFileOpFinished() && gate.ActiveFileOps() == 0 && !gate.PendingSync(),
                 "fileop with no pending sysicon sync completes silently")) {
        return false;
    }

    // Reset (on SetEnabled(false)) clears active & pending state cleanly.
    gate.OnFileOpQueued();
    (void)gate.RequestSync();
    gate.Reset();
    return Require(gate.ActiveFileOps() == 0 && !gate.PendingSync() && gate.RequestSync(),
                   "Reset clears active/pending state so subsequent idle syncs run immediately");
}

} // namespace

int main()
{
    const bool ok = TestModeParsers() && TestRollupGeometry() && TestEdgeDrawerAutoAlignAndShrink() && TestSnapDetachAndGrid() && TestDesktopExposureCheck() &&
                    TestBottomEdgeAndDockAvoidance() && TestMultiMonitorAndStageSideAvoidance() && TestWindowRegionCoverage() &&
                    TestDesktopSysIconSyncDeferral();
    return ok ? 0 : 1;
}
