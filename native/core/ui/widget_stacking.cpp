#include "ui/widget_stacking.h"

#include <dwmapi.h>

#include <algorithm>
#include <cstddef>

namespace atrium {

namespace {

constexpr UINT kFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
constexpr UINT kHelperFlags = kFlags | SWP_NOSENDCHANGING;

struct ScopedRgn {
    HRGN h = nullptr;
    explicit ScopedRgn(HRGN r = nullptr) : h(r) {}
    ScopedRgn(const ScopedRgn&) = delete;
    ScopedRgn& operator=(const ScopedRgn&) = delete;
    ~ScopedRgn()
    {
        if (h)
            DeleteObject(h);
    }
};

bool PointInWindowRegion(HRGN rgn, int rgnKind, const RECT& rawRect, POINT pt)
{
    if (rgnKind == NULLREGION)
        return false;
    if (rgnKind == SIMPLEREGION || rgnKind == COMPLEXREGION)
        return PtInRegion(rgn, pt.x - rawRect.left, pt.y - rawRect.top) != FALSE;
    return true;
}

bool RectsIntersect(const RECT& a, const RECT& b, LONG& ow, LONG& oh)
{
    ow = std::min(a.right, b.right) - std::max(a.left, b.left);
    oh = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
    return ow > 0 && oh > 0;
}

bool IsRealDesktopHost(const StackWindow& w, const RECT& monitorRect)
{
    LONG ow = 0, oh = 0;
    return w.visible && !w.cloaked && !w.topmost && (w.cls == L"Progman" || (w.cls == L"WorkerW" && w.hasDefView)) &&
           RectsIntersect(w.rect, monitorRect, ow, oh);
}

bool IsShellSurface(const std::wstring& cls) { return cls == L"Progman" || cls == L"WorkerW" || cls == L"Shell_TrayWnd" || cls == L"Shell_SecondaryTrayWnd"; }

bool IsTopmostAnchor(const StackWindow& w) { return w.visible && !w.cloaked && w.topmost && !w.widget && w.cls != L"Progman" && w.cls != L"WorkerW"; }

bool IsAppOnMonitor(const StackWindow& w, const RECT& monitorRect)
{
    if (!w.visible || w.cloaked || w.iconic || w.topmost || w.toolwindow || w.owned || w.clickThrough || w.ours || w.widget)
        return false;
    if (w.cls == L"Progman" || w.cls == L"WorkerW" || w.cls == L"Shell_TrayWnd" || w.cls == L"Shell_SecondaryTrayWnd" || w.cls == L"Windows.UI.Core.CoreWindow")
        return false;
    LONG ow = 0, oh = 0;
    return RectsIntersect(w.rect, monitorRect, ow, oh) && (w.hasCaption || (ow >= 64 && oh >= 64) || w.hasTitle || w.appWindow);
}

bool IsWindowBlockingDesktopAt(const StackWindow& w, POINT pt, const RECT& monitorRect)
{
    if (!w.visible || w.cloaked || w.iconic || w.clickThrough || w.widget || PtInRect(&w.rect, pt) == FALSE)
        return false;
    if (w.cls == L"Progman" || w.cls == L"WorkerW" || w.cls == L"Shell_TrayWnd" || w.cls == L"Shell_SecondaryTrayWnd" || w.cls == L"SysDragImage" ||
        w.cls == L"DragImage")
        return false;
    if (w.ours)
        return true;
    if (w.toolwindow && !w.appWindow && !w.hasCaption)
        return false;
    LONG ow = 0, oh = 0;
    return RectsIntersect(w.rect, monitorRect, ow, oh) && (w.hasCaption || w.appWindow || w.hasTitle || (ow >= 64 && oh >= 64));
}

void AnalyzeHostsAndAnchors(const std::vector<StackWindow>& windows, const RECT& monitorRect, HWND fgRoot, WidgetStackPlan& plan, size_t& desktopIdx,
                            size_t& sentinelIdx, bool& fgIsHost)
{
    size_t defViewIdx = windows.size(), fallbackIdx = windows.size();
    for (size_t i = 0; i < windows.size(); ++i) {
        const StackWindow& w = windows[i];
        if (sentinelIdx == windows.size() && w.sentinel)
            sentinelIdx = i;
        if (IsTopmostAnchor(w))
            plan.topmostAnchors.push_back(w.hwnd);
        if (!IsRealDesktopHost(w, monitorRect))
            continue;
        if (fgRoot && w.hwnd == fgRoot)
            fgIsHost = true;
        if (w.hasDefView && defViewIdx == windows.size())
            defViewIdx = i;
        else if (fallbackIdx == windows.size())
            fallbackIdx = i;
    }
    desktopIdx = defViewIdx < windows.size() ? defViewIdx : fallbackIdx;
    if (desktopIdx < windows.size()) {
        plan.desktopHost = windows[desktopIdx].hwnd;
        plan.desktopClass = windows[desktopIdx].cls;
    }
    std::ranges::reverse(plan.topmostAnchors);
}

struct AppScanResult {
    HWND lowestAbove = nullptr, lowestOverall = nullptr;
    std::wstring lowestAboveClass, lowestOverallClass;
    size_t lowestOverallIdx = 0;
    bool fgIsAppOnMonitor = false;
};

AppScanResult ScanAppsAndDesktopAnchor(const std::vector<StackWindow>& windows, const RECT& monitorRect, HWND fgRoot, size_t desktopIdx)
{
    AppScanResult res;
    res.lowestOverallIdx = windows.size();
    for (size_t i = 0; i < windows.size(); ++i) {
        const StackWindow& w = windows[i];
        if (!IsAppOnMonitor(w, monitorRect))
            continue;
        if (i < desktopIdx) {
            res.lowestAbove = w.hwnd;
            res.lowestAboveClass = w.cls;
        }
        res.lowestOverall = w.hwnd;
        res.lowestOverallClass = w.cls;
        res.lowestOverallIdx = i;
        if (fgRoot && w.hwnd == fgRoot)
            res.fgIsAppOnMonitor = true;
    }
    return res;
}

HWND ResolveTopmostFloorAfter(const std::vector<HWND>& anchors, HWND topmostFloorHwnd)
{
    for (HWND anchor : anchors) {
        if (!topmostFloorHwnd) {
            if (IsWindow(anchor))
                return anchor;
            continue;
        }
        if (!(GetWindowLongPtrW(topmostFloorHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
            SetWindowPos(topmostFloorHwnd, HWND_TOPMOST, 0, 0, 0, 0, kHelperFlags);
        if (SetWindowPos(topmostFloorHwnd, anchor, 0, 0, 0, 0, kHelperFlags) && (GetWindowLongPtrW(topmostFloorHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
            return anchor;
    }
    return nullptr;
}

void ApplyTopmostFloor(const std::vector<HWND>& widgetHwnds, const WidgetStackPlan& plan, HWND topmostFloorHwnd, DWORD& swpErr)
{
    if (widgetHwnds.empty())
        return;
    HWND resolvedAfter = ResolveTopmostFloorAfter(plan.topmostAnchors, topmostFloorHwnd);
    if (resolvedAfter) {
        for (HWND hw : widgetHwnds) {
            bool ok = SetWindowPos(hw, resolvedAfter, 0, 0, 0, 0, kFlags) != FALSE;
            if (ok && !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
                SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, kFlags);
                ok = SetWindowPos(hw, resolvedAfter, 0, 0, 0, 0, kFlags) != FALSE;
            }
            if (ok)
                resolvedAfter = hw;
            else
                swpErr = GetLastError();
        }
        return;
    }
    HWND after = HWND_TOPMOST;
    for (HWND hw : widgetHwnds) {
        if (!SetWindowPos(hw, after, 0, 0, 0, 0, kFlags))
            swpErr = GetLastError();
        after = hw;
    }
}

void PlaceNonTopmostWidget(HWND hw, HWND& after, const WidgetStackPlan& plan, DWORD& swpErr)
{
    if (after == HWND_TOP) {
        const bool isTopmost = (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        const bool placed = SetWindowPos(hw, isTopmost ? HWND_NOTOPMOST : HWND_TOP, 0, 0, 0, 0, kFlags) != FALSE;
        if (placed && !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
            after = hw;
            return;
        }
        DWORD err = placed ? 0 : GetLastError();
        if (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST) {
            const bool cleared = SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0, kFlags) != FALSE;
            if (cleared && !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
                after = hw;
                return;
            }
            if (!cleared)
                err = GetLastError();
        }
        swpErr = err;
        return;
    }
    const bool placed = SetWindowPos(hw, after, 0, 0, 0, 0, kFlags) != FALSE;
    if (placed && !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        after = hw;
        return;
    }
    const DWORD err = placed ? 0 : GetLastError();
    if (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)
        SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0, kFlags);
    // A window of a higher integrity level refuses to be the anchor (UIPI): the next one up above the desktop.
    if (auto it = std::ranges::find(plan.aboveDesktop, after); it != plan.aboveDesktop.end())
        for (++it; it != plan.aboveDesktop.end(); ++it)
            if (SetWindowPos(hw, *it, 0, 0, 0, 0, kFlags) && !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
                after = hw;
                return;
            }
    if (plan.lowestApp && after != plan.lowestApp && SetWindowPos(hw, plan.lowestApp, 0, 0, 0, 0, kFlags) &&
        !(GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        after = hw;
        return;
    }
    if (!plan.desktopRaised && after != HWND_BOTTOM && SetWindowPos(hw, HWND_BOTTOM, 0, 0, 0, 0, kFlags) && err == ERROR_ACCESS_DENIED) {
        after = hw;
        return;
    }
    swpErr = err;
}

void ApplyNonTopmostOrder(const std::vector<HWND>& widgetHwnds, const WidgetStackPlan& plan, HWND topmostFloorHwnd, DWORD& swpErr)
{
    if (topmostFloorHwnd && (GetWindowLongPtrW(topmostFloorHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
        SetWindowPos(topmostFloorHwnd, HWND_BOTTOM, 0, 0, 0, 0, kHelperFlags);
    HWND after = plan.after;
    for (HWND hw : widgetHwnds)
        PlaceNonTopmostWidget(hw, after, plan, swpErr);
}

bool HasUndecidedPointInRect(const std::vector<POINT>& points, const std::vector<bool>& decided, const RECT& rect)
{
    for (size_t i = 0; i < points.size(); ++i) {
        if (!decided[i] && PtInRect(&rect, points[i]) != FALSE)
            return true;
    }
    return false;
}

bool HasUndecidedPointInRgn(const std::vector<POINT>& points, const std::vector<bool>& decided, const RECT& raw, HRGN rgn, int rgnKind)
{
    for (size_t i = 0; i < points.size(); ++i) {
        if (!decided[i] && PtInRect(&raw, points[i]) != FALSE && PointInWindowRegion(rgn, rgnKind, raw, points[i]))
            return true;
    }
    return false;
}

StackWindow BuildExposeStackWindow(HWND h, const RECT& raw, DWORD ownPid, const std::vector<HWND>& widgetHwnds)
{
    StackWindow sw;
    sw.hwnd = h;
    sw.cls = WindowClassOf(h);
    sw.visible = true;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &sw.rect, sizeof(sw.rect))) || IsRectEmpty(&sw.rect))
        sw.rect = raw;

    const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE), ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    wchar_t title[2] = {};
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    sw.topmost = (ex & WS_EX_TOPMOST) != 0;
    sw.toolwindow = (ex & WS_EX_TOOLWINDOW) != 0;
    sw.appWindow = (ex & WS_EX_APPWINDOW) != 0;
    sw.owned = GetWindow(h, GW_OWNER) != nullptr && !sw.appWindow;
    sw.clickThrough = (ex & (WS_EX_TRANSPARENT | WS_EX_LAYERED)) == (WS_EX_TRANSPARENT | WS_EX_LAYERED);
    sw.hasCaption = (style & WS_CAPTION) != 0;
    sw.hasTitle = InternalGetWindowText(h, title, 2) > 0;
    sw.hasDefView = sw.cls == L"WorkerW" && FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
    sw.ours = pid == ownPid;
    sw.widget = std::ranges::find(widgetHwnds, h) != widgetHwnds.end();
    return sw;
}

} // namespace

WidgetStackPlan ComputeWidgetStackPlan(const std::vector<StackWindow>& windows, const RECT& monitorRect, HWND fgRoot, bool fgIsOurs, bool wasShowDesktop)
{
    WidgetStackPlan plan;
    size_t desktopIdx = windows.size(), sentinelIdx = windows.size();
    bool fgIsHost = false;
    AnalyzeHostsAndAnchors(windows, monitorRect, fgRoot, plan, desktopIdx, sentinelIdx, fgIsHost);
    const AppScanResult scan = ScanAppsAndDesktopAnchor(windows, monitorRect, fgRoot, desktopIdx);
    plan.lowestApp = scan.lowestAbove ? scan.lowestAbove : scan.lowestOverall;
    plan.lowestClass = scan.lowestAbove ? scan.lowestAboveClass : scan.lowestOverallClass;

    const bool hasSentinel = sentinelIdx < windows.size();
    const bool raisedBySentinel = plan.desktopHost && hasSentinel && desktopIdx < sentinelIdx;
    const bool raisedByApp =
        plan.desktopHost && !hasSentinel && scan.lowestOverall && desktopIdx < scan.lowestOverallIdx && (fgIsHost || (wasShowDesktop && fgIsOurs));
    plan.desktopRaised = raisedBySentinel || raisedByApp;
    // The foreground is an app (any monitor, even one still minimized or restoring): no Show desktop,
    // so the widgets never go into the topmost band over it.
    size_t fgIdx = windows.size();
    for (size_t i = 0; fgRoot && i < windows.size(); ++i)
        if (windows[i].hwnd == fgRoot)
            fgIdx = i;
    const bool fgIsApp = fgIdx < windows.size() && !fgIsHost && !fgIsOurs && !windows[fgIdx].ours && !IsShellSurface(windows[fgIdx].cls);
    plan.showDesktop = plan.desktopRaised && !scan.lowestAbove && !scan.fgIsAppOnMonitor && !fgIsApp;
    plan.topmostFloor = plan.showDesktop;

    // Directly above the desktop host: whatever can be seen is above it, so no window is ever covered,
    // whichever windows count as apps (#145, a window minimized or restoring).
    for (size_t i = desktopIdx < windows.size() ? desktopIdx : 0; i-- > 0;) {
        const StackWindow& w = windows[i];
        if (w.widget || w.sentinel || w.cls == L"AtriumWidgetsLayerHelper")
            continue;
        if (w.topmost) // the topmost band begins: nothing non-topmost above
            break;
        plan.aboveDesktop.push_back(w.hwnd);
    }

    // Leaving Show desktop: the raised desktop drops below the app any moment, so the lowest app window.
    const bool leavingShowDesktop = plan.desktopRaised && scan.fgIsAppOnMonitor && fgIdx > desktopIdx && scan.lowestOverall;
    if (plan.topmostFloor)
        plan.after = HWND_TOP;
    else if (plan.desktopHost && !leavingShowDesktop)
        plan.after = plan.aboveDesktop.empty() ? HWND_TOP : plan.aboveDesktop.front();
    else if (scan.lowestOverall)
        plan.after = scan.lowestOverall;
    else
        plan.after = HWND_BOTTOM;
    return plan;
}

bool IsDesktopExposedAt(const std::vector<StackWindow>& windows, POINT pt, const RECT& monitorRect)
{
    for (const StackWindow& w : windows) {
        if (IsRealDesktopHost(w, monitorRect) && PtInRect(&w.rect, pt) != FALSE)
            return true;
        if (IsWindowBlockingDesktopAt(w, pt, monitorRect))
            return false;
    }
    return true;
}

bool WindowCoversScreenPoint(HWND hwnd, const RECT& rawRect, POINT pt)
{
    if (!hwnd || PtInRect(&rawRect, pt) == FALSE)
        return false;
    ScopedRgn rgn(CreateRectRgn(0, 0, 0, 0));
    if (!rgn.h)
        return true;
    return PointInWindowRegion(rgn.h, GetWindowRgn(hwnd, rgn.h), rawRect, pt);
}

bool IsDesktopExposedAtPoints(const std::vector<POINT>& points, const RECT& monitorRect, const std::vector<HWND>& widgetHwnds)
{
    if (points.empty())
        return true;
    std::vector<bool> decided(points.size(), false);
    size_t remaining = points.size();
    const DWORD ownPid = GetCurrentProcessId();
    ScopedRgn winRgn(CreateRectRgn(0, 0, 0, 0));

    for (HWND h = GetTopWindow(nullptr); h && remaining > 0; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h))
            continue;
        RECT raw{};
        if (!GetWindowRect(h, &raw) || !HasUndecidedPointInRect(points, decided, raw))
            continue;

        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked != FALSE)
            continue;

        const int rgnKind = winRgn.h ? GetWindowRgn(h, winRgn.h) : ERROR;
        if (rgnKind == NULLREGION)
            continue;
        const bool hasCustomRgn = rgnKind == SIMPLEREGION || rgnKind == COMPLEXREGION;
        if (hasCustomRgn && !HasUndecidedPointInRgn(points, decided, raw, winRgn.h, rgnKind))
            continue;

        const StackWindow sw = BuildExposeStackWindow(h, raw, ownPid, widgetHwnds);
        for (size_t i = 0; i < points.size(); ++i) {
            if (decided[i] || (hasCustomRgn && !PointInWindowRegion(winRgn.h, rgnKind, raw, points[i])))
                continue;
            if (IsRealDesktopHost(sw, monitorRect) && PtInRect(&sw.rect, points[i]) != FALSE) {
                decided[i] = true;
                --remaining;
            } else if (IsWindowBlockingDesktopAt(sw, points[i], monitorRect)) {
                return false;
            }
        }
    }
    return true;
}

std::wstring WindowClassOf(HWND h)
{
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    return cls;
}

std::vector<StackWindow> CollectStackSnapshot(const std::vector<HWND>& widgetHwnds, HWND sentinelHwnd)
{
    const DWORD ownPid = GetCurrentProcessId();
    std::vector<StackWindow> windows;
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
        StackWindow sw;
        sw.hwnd = h;
        sw.cls = WindowClassOf(h);
        sw.visible = IsWindowVisible(h) != FALSE;
        sw.sentinel = sentinelHwnd && h == sentinelHwnd;
        // Hidden windows too: a widget placed below a topmost one would become topmost.
        sw.topmost = (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (sw.visible) {
            BOOL cloaked = FALSE;
            DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE), ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            wchar_t title[2] = {};
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            sw.cloaked = cloaked != FALSE;
            sw.iconic = IsIconic(h) != FALSE;
            sw.topmost = (ex & WS_EX_TOPMOST) != 0;
            sw.toolwindow = (ex & WS_EX_TOOLWINDOW) != 0;
            sw.appWindow = (ex & WS_EX_APPWINDOW) != 0;
            sw.owned = GetWindow(h, GW_OWNER) != nullptr && !sw.appWindow;
            sw.clickThrough = (ex & (WS_EX_TRANSPARENT | WS_EX_LAYERED)) == (WS_EX_TRANSPARENT | WS_EX_LAYERED);
            sw.hasCaption = (style & WS_CAPTION) != 0;
            sw.hasTitle = InternalGetWindowText(h, title, 2) > 0;
            sw.hasDefView = (sw.cls == L"Progman" || sw.cls == L"WorkerW") && FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
            sw.ours = pid == ownPid;
            sw.widget = std::ranges::find(widgetHwnds, h) != widgetHwnds.end();
            GetWindowRect(h, &sw.rect);
        }
        windows.push_back(std::move(sw));
    }
    return windows;
}

void ApplyWidgetZOrder(const std::vector<HWND>& widgetHwnds, const WidgetStackPlan& plan, HWND topmostFloorHwnd, DWORD& swpErr, bool* restoredVisibility)
{
    bool restored = false;
    for (HWND hw : widgetHwnds) {
        if (IsIconic(hw)) {
            ShowWindow(hw, SW_SHOWNOACTIVATE);
            restored = true;
        }
    }
    if (plan.topmostFloor)
        ApplyTopmostFloor(widgetHwnds, plan, topmostFloorHwnd, swpErr);
    else
        ApplyNonTopmostOrder(widgetHwnds, plan, topmostFloorHwnd, swpErr);
    for (HWND hw : widgetHwnds) {
        if (!IsWindowVisible(hw)) {
            SetWindowPos(hw, nullptr, 0, 0, 0, 0, kFlags | SWP_NOZORDER | SWP_SHOWWINDOW);
            restored = true;
        }
    }
    if (restoredVisibility)
        *restoredVisibility = restored;
}

} // namespace atrium
