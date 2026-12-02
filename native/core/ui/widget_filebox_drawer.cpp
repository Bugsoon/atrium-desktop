// FileBox geometry, edge-drawer layout, rollup & hover state machine, and game auto-hide.

#include "ui/widget_internal.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "motion.h"
#include "shell/games.h"
#include "ui/widget_stacking.h"

#include <algorithm>
#include <cmath>

namespace atrium {

using namespace widget_detail;

namespace {

bool StepHoverDelay(bool& pending, ULONGLONG& changeAt, ULONGLONG now, UINT delayMs)
{
    if (!pending) {
        pending = true;
        changeAt = now;
        return false;
    }
    if (now >= changeAt && now - changeAt >= delayMs) {
        pending = false;
        return true;
    }
    return false;
}

bool CheckDrawerDesktopExposed(const RECT& openHostRectPx, bool haveCursor, POINT cursor, bool includeCursor, const RECT& monitorRect,
                               const std::vector<HWND>& widgetHwnds)
{
    const POINT boxCenter{(openHostRectPx.left + openHostRectPx.right) / 2, (openHostRectPx.top + openHostRectPx.bottom) / 2};
    std::vector<POINT> pts{boxCenter};
    if (haveCursor && includeCursor)
        pts.push_back(cursor);
    return IsDesktopExposedAtPoints(pts, monitorRect, widgetHwnds);
}

bool ShouldCollapseExpandedDrawer(bool& hover, bool& pendingCollapse, ULONGLONG& hoverChangeAt, bool& invalidateHover, ULONGLONG now, bool desktopExposed,
                                  bool keepOpen, bool busy, bool lockedOpen)
{
    if (!desktopExposed && !lockedOpen) {
        pendingCollapse = false;
        return true;
    }
    if (keepOpen || busy) {
        pendingCollapse = false;
        return false;
    }
    if (hover) {
        hover = false;
        invalidateHover = true;
    }
    return StepHoverDelay(pendingCollapse, hoverChangeAt, now, kBoxHoverCollapseMs);
}

bool ShouldExpandCollapsedDrawer(bool& pendingExpand, ULONGLONG& hoverChangeAt, ULONGLONG now, bool wantOpen, bool immediate)
{
    if (!wantOpen) {
        pendingExpand = false;
        return false;
    }
    if (immediate || StepHoverDelay(pendingExpand, hoverChangeAt, now, kBoxHoverExpandMs)) {
        pendingExpand = false;
        return true;
    }
    return false;
}

} // namespace

void DesktopWidgets::ApplyFileBoxGeometry(Widget& w, bool animating)
{
    if (!w.surface || w.kind != WidgetKind::FileBox)
        return;
    if (IsEdgeDrawer(w)) {
        LayoutEdgeDrawers(animating);
        return;
    }

    const float fullW = WidgetWidth(w.size);
    const float fullH = WidgetHeight(w.size);
    const RECT fullRect = CellRect(w.col, w.row, w.size);
    const float s = Scale();

    if (w.content.collapseMode == BoxCollapseMode::Rollup) {
        const D2D1_SIZE_F vis = ComputeRollupVisibleDip(fullW, fullH, w.content.boxExpandT);
        const RECT to{fullRect.left, fullRect.top, fullRect.right, fullRect.top + int(std::lround(vis.height * s))};
        const float r = std::min(kWidgetRadius, std::min(vis.width, vis.height) * 0.5f);
        w.surface->ReserveResize(D2D1::SizeF(fullW, fullH));
        w.surface->SetGlassless(material_ == WidgetMaterial::Color);
        w.surface->SetRadius(r);
        w.lastCornerRadius = r;
        if (!w.surface->Visible())
            w.surface->Show(to, false, POINT{(to.left + to.right) / 2, (to.top + to.bottom) / 2}, false);
        else
            w.surface->Move(to, true);
        return;
    }

    w.surface->ReserveResize(D2D1::SizeF());
    w.surface->SetGlassless(material_ == WidgetMaterial::Color);
    w.surface->SetRadius(kWidgetRadius);
    w.lastCornerRadius = kWidgetRadius;
    if (!w.surface->Visible())
        w.surface->Show(fullRect, false, POINT{(fullRect.left + fullRect.right) / 2, (fullRect.top + fullRect.bottom) / 2}, false);
    else
        w.surface->Move(fullRect, true);
}

void DesktopWidgets::LayoutEdgeDrawers(bool animate)
{
    if (!enabled_)
        return;

    std::vector<EdgeDrawerSpec> specs;
    std::vector<Widget*> drawers;
    for (const auto& wp : widgets_) {
        Widget& w = *wp;
        if (w.removing || !IsEdgeDrawer(w))
            continue;
        EdgeDrawerSpec s;
        s.id = drawers.size();
        s.edge = w.content.collapseMode;
        s.edgeOrder = w.content.edgeOrder;
        s.edgePosRatio = w.content.edgePosRatio;
        s.panelWidthDip = WidgetWidth(w.size);
        s.panelHeightDip = WidgetHeight(w.size);
        s.expandT = w.content.boxExpandT;
        s.title = w.content.title.empty() ? Tr(L"File Box") : w.content.title;
        specs.push_back(std::move(s));
        drawers.push_back(&w);
    }
    if (drawers.empty())
        return;

    const RECT wa = DrawerWorkArea();
    const float scale = Scale();
    const std::vector<EdgeDrawerLayout> layouts = ResolveEdgeDrawersLayout(specs, wa, scale, drawerAutoAlign_, CurrentBottomDockAvoidance());

    bool anyShown = false;
    for (const EdgeDrawerLayout& layout : layouts) {
        Widget& w = *drawers[layout.id];
        if (!w.surface)
            continue;
        if (w.dragging)
            continue;

        const bool wantVisible = !w.drawerHiddenForGame && (w.content.boxExpandT > 0.001f || w.expandTarget > 0.001f);
        const RECT curRect = w.surface->Rect();
        w.lastTabRectPx = layout.tabRectPx;
        w.lastOpenHostRectPx = layout.openHostRectPx;
        w.lastHostRectPx = layout.hostRectPx;
        w.lastVisibleDip = layout.visibleInHost;
        w.lastCornerRadius = layout.cornerRadiusDip;
        w.lastDrawerOpacity = layout.opacity;

        if (wantVisible) {
            w.drawerHostMode = true;
            w.surface->SetGlassless(material_ == WidgetMaterial::Color);
            ShapeDip sh{layout.visibleInHost, layout.cornerRadiusDip};
            sh.fade = std::clamp(1.f - layout.opacity, 0.f, 1.f);
            if (!w.surface->Visible()) {
                w.surface->SetRadius(layout.cornerRadiusDip);
                w.surface->SetShapes({sh}, animate);
                w.surface->Show(layout.hostRectPx, false,
                                POINT{(layout.tabRectPx.left + layout.tabRectPx.right) / 2, (layout.tabRectPx.top + layout.tabRectPx.bottom) / 2}, false);
                anyShown = true;
            } else {
                bool moved = false;
                w.surface->SetShapes({sh}, animate);
                if (!EqualRect(&curRect, &layout.hostRectPx)) {
                    w.surface->Move(layout.hostRectPx);
                    moved = true;
                }
                if (!moved)
                    w.surface->Invalidate();
            }
        } else {
            w.drawerHostMode = false;
            w.lastDrawerOpacity = 0.f;
            w.hover = false;
            w.surface->SetGlassless(true);
            w.surface->SetShapes({});
            if (w.surface->Visible())
                w.surface->Hide(false);
        }
    }
    if (anyShown)
        Restack();
    EnsureBoxHoverWatch();
}

void DesktopWidgets::CollapseSiblingDrawers(const Widget& active)
{
    if (!IsEdgeDrawer(active))
        return;
    for (auto& w : widgets_) {
        if (w.get() != &active && w->content.collapseMode == active.content.collapseMode && w->expandTarget > 0.f) {
            w->pendingExpand = false;
            w->pendingCollapse = false;
            SetBoxExpand(*w, false);
        }
    }
}

void DesktopWidgets::SetBoxExpand(Widget& w, bool expanded, bool immediate)
{
    if (w.kind != WidgetKind::FileBox)
        return;
    const float target = expanded ? 1.f : 0.f;
    if (immediate) {
        w.expandTarget = target;
        w.expandFrom = target;
        w.content.boxExpandT = target;
        w.expandStartMs = 0.0;
        ApplyFileBoxGeometry(w, false);
        if (w.surface)
            w.surface->Invalidate();
        return;
    }
    if (std::fabs(w.expandTarget - target) < 0.01f && std::fabs(w.content.boxExpandT - target) < 0.01f)
        return;
    w.expandTarget = target;
    w.expandFrom = w.content.boxExpandT;
    w.expandStartMs = ClockMs();
    if (expanded && IsEdgeDrawer(w))
        CollapseSiblingDrawers(w);
    ApplyFileBoxGeometry(w, true);
    SetTimer(host_, kBoxAnimTimer, 15, nullptr);
}

void DesktopWidgets::EnsureBoxHoverWatch()
{
    if (!enabled_ || !host_)
        return;
    bool hasEdge = false;
    bool needFast = false;
    for (const auto& w : widgets_) {
        if (w->removing || w->kind != WidgetKind::FileBox)
            continue;
        if (w->transferring > 0 || w->pendingExpand || w->pendingCollapse || w->expandTarget > 0.01f ||
            (w->content.collapseMode != BoxCollapseMode::None && w->content.boxExpandT > 0.01f)) {
            needFast = true;
            break;
        }
        if (IsEdgeDrawer(*w))
            hasEdge = true;
    }

    if (!needFast && !hasEdge) {
        if (boxHoverIntervalMs_ != 0) {
            KillTimer(host_, kBoxHoverTimer);
            boxHoverIntervalMs_ = 0;
        }
        return;
    }

    // Idle edge drawers stay responsive while avoiding a constant 25 Hz poll until the pointer approaches an edge.
    UINT desiredMs = needFast ? 40 : 120;
    if (!needFast && hasEdge) {
        POINT cursor{};
        if (GetCursorPos(&cursor) != FALSE) {
            constexpr long kNearEdgePx = 32;
            for (const auto& w : widgets_) {
                if (w->removing || !IsEdgeDrawer(*w) || w->drawerHiddenForGame)
                    continue;
                RECT nearRect = w->lastTabRectPx;
                InflateRect(&nearRect, kNearEdgePx, kNearEdgePx);
                if (PtInRect(&nearRect, cursor) != FALSE) {
                    desiredMs = 40;
                    break;
                }
            }
        }
    }
    if (boxHoverIntervalMs_ != desiredMs) {
        SetTimer(host_, kBoxHoverTimer, desiredMs, nullptr);
        boxHoverIntervalMs_ = desiredMs;
    }
}

void DesktopWidgets::TickBoxAnimations()
{
    const double now = ClockMs();
    const ULONGLONG tick = GetTickCount64();
    bool any = false;
    bool needDrawerLayout = false;

    for (auto& w : widgets_) {
        if (w->kind != WidgetKind::FileBox || !w->surface)
            continue;
        if (w->expandStartMs > 0.0) {
            const bool edge = IsEdgeDrawer(*w);
            const double durMs = edge ? (w->expandTarget > 0.5f ? 280.0 : 340.0) : 200.0;
            const float p = std::clamp(float((now - w->expandStartMs) / durMs), 0.f, 1.f);
            const float k = edge ? p : motion::EaseOut(p);
            w->content.boxExpandT = w->expandFrom + (w->expandTarget - w->expandFrom) * k;
            if (p >= 1.f) {
                w->content.boxExpandT = w->expandTarget;
                w->expandStartMs = 0.0;
            } else {
                any = true;
            }
            if (edge) {
                needDrawerLayout = true;
            } else {
                ApplyFileBoxGeometry(*w, w->expandStartMs > 0.0);
                w->surface->Invalidate();
            }
        }
        if (w->content.boxScrollAlpha > 0.f && w->lastScrollAt > 0) {
            const ULONGLONG elapsed = tick - w->lastScrollAt;
            if (elapsed > 600) {
                const float fade = std::clamp(1.f - float(elapsed - 600) / float(kBoxScrollFadeMs), 0.f, 1.f);
                w->content.boxScrollAlpha = fade;
                w->surface->Invalidate();
                if (fade > 0.f)
                    any = true;
            } else {
                any = true;
            }
        }
    }
    if (needDrawerLayout)
        LayoutEdgeDrawers(any);
    if (!any) {
        KillTimer(host_, kBoxAnimTimer);
        EnsureBoxHoverWatch();
    }
}

void DesktopWidgets::TickEdgeDrawerHover(Widget& w, ULONGLONG now, bool haveCursor, POINT cursor, const RECT& wa, const RECT& monitorRect,
                                         const BlockedEdges& blocked, const std::vector<HWND>& widgetHwnds, bool busy)
{
    const bool activeEdge = haveCursor && !blocked.IsBlocked(w.content.collapseMode) && !w.drawerHiddenForGame;
    const bool rawInTrigger = activeEdge && PtInRect(&w.lastTabRectPx, cursor) != FALSE;
    const RECT keepRect = EdgeKeepOpenRect(w.content.collapseMode, w.lastOpenHostRectPx, wa);
    const bool rawInKeepOpen = activeEdge && PtInRect(&keepRect, cursor) != FALSE;
    if (w.expandTarget <= 0.5f && w.content.boxExpandT <= 0.05f && !rawInTrigger && !w.content.boxDragOver) {
        w.pendingExpand = false;
        w.pendingCollapse = false;
        if (w.waitEdgeLeave && !rawInKeepOpen && !busy)
            w.waitEdgeLeave = false;
        return;
    }

    const bool needExposureCheck = w.expandTarget > 0.5f || rawInTrigger || (w.content.boxExpandT > 0.05f && rawInKeepOpen);
    const bool desktopExposed =
        !needExposureCheck || CheckDrawerDesktopExposed(w.lastOpenHostRectPx, haveCursor, cursor, rawInTrigger || rawInKeepOpen, monitorRect, widgetHwnds);
    const bool inTrigger = rawInTrigger && desktopExposed;
    const bool inKeepOpen = rawInKeepOpen && desktopExposed;
    if (w.waitEdgeLeave && !rawInTrigger && !rawInKeepOpen && !busy)
        w.waitEdgeLeave = false;

    if (w.expandTarget > 0.5f) {
        w.pendingExpand = false;
        bool invalidateHover = false;
        const bool lockedOpen = w.down || w.dragging || w.content.boxDragOver || w.transferring > 0;
        const bool collapse = ShouldCollapseExpandedDrawer(w.hover, w.pendingCollapse, w.hoverChangeAt, invalidateHover, now, desktopExposed,
                                                           inKeepOpen || inTrigger, busy, lockedOpen);
        if (invalidateHover && w.surface)
            w.surface->Invalidate();
        if (collapse)
            SetBoxExpand(w, false);
        return;
    }

    w.pendingCollapse = false;
    const bool draggingExternal = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool wantOpen = !w.waitEdgeLeave && !w.drawerHiddenForGame && (inTrigger || (w.content.boxExpandT > 0.05f && inKeepOpen) || w.content.boxDragOver);
    const bool immediate = w.content.boxDragOver || w.content.boxExpandT > 0.05f || (inTrigger && draggingExternal);
    if (ShouldExpandCollapsedDrawer(w.pendingExpand, w.hoverChangeAt, now, wantOpen, immediate))
        SetBoxExpand(w, true);
}

void DesktopWidgets::TickRollupBoxHover(Widget& w, ULONGLONG now, bool haveCursor, POINT cursor, const RECT& monitorRect, const std::vector<HWND>& widgetHwnds,
                                        bool busy)
{
    const RECT contentRect = w.surface ? w.surface->Rect() : RECT{};
    bool inside = haveCursor && PtInRect(&contentRect, cursor) != FALSE;
    if (inside)
        inside = IsDesktopExposedAtPoints({cursor}, monitorRect, widgetHwnds);

    if (w.expandTarget > 0.5f) {
        w.pendingExpand = false;
        if (inside || busy) {
            w.pendingCollapse = false;
            return;
        }
        if (w.hover) {
            w.hover = false;
            if (w.surface)
                w.surface->Invalidate();
        }
        if (StepHoverDelay(w.pendingCollapse, w.hoverChangeAt, now, kBoxHoverCollapseMs))
            SetBoxExpand(w, false);
        return;
    }

    w.pendingCollapse = false;
    if (!inside && !w.content.boxDragOver) {
        w.pendingExpand = false;
        return;
    }
    if (w.content.boxDragOver || StepHoverDelay(w.pendingExpand, w.hoverChangeAt, now, kBoxHoverExpandMs)) {
        w.pendingExpand = false;
        SetBoxExpand(w, true);
    }
}

void DesktopWidgets::TickBoxHoverTimers()
{
    const ULONGLONG now = GetTickCount64();
    POINT cursor{};
    const bool haveCursor = GetCursorPos(&cursor) != FALSE;
    const RECT wa = DrawerWorkArea();
    const BlockedEdges blocked = CurrentBlockedDrawerEdges();
    MONITORINFO mi{sizeof(mi)};
    if (!monitor_ || !GetMonitorInfoW(monitor_, &mi))
        GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);

    std::vector<HWND> widgetHwnds;
    widgetHwnds.reserve(widgets_.size());
    for (const auto& wd : widgets_) {
        if (wd->surface && wd->surface->Hwnd())
            widgetHwnds.push_back(wd->surface->Hwnd());
    }

    for (auto& w : widgets_) {
        if (w->removing || w->kind != WidgetKind::FileBox || w->content.collapseMode == BoxCollapseMode::None) {
            if (!w->removing && w->kind == WidgetKind::FileBox) {
                w->pendingExpand = false;
                w->pendingCollapse = false;
            }
            continue;
        }
        const bool busy = w->down || w->dragging || w->content.editing || w->content.boxDragOver || w->transferring > 0 || (menu && menu->Visible());
        if (IsEdgeDrawer(*w))
            TickEdgeDrawerHover(*w, now, haveCursor, cursor, wa, mi.rcMonitor, blocked, widgetHwnds, busy);
        else
            TickRollupBoxHover(*w, now, haveCursor, cursor, mi.rcMonitor, widgetHwnds, busy);
    }
    EnsureBoxHoverWatch();
}

void DesktopWidgets::UpdateDrawerGameVisibility()
{
    const bool gameInFront = monitor_ && GameInFront(monitor_);
    bool changed = false;
    for (auto& w : widgets_) {
        if (!IsEdgeDrawer(*w))
            continue;
        if (w->drawerHiddenForGame != gameInFront) {
            w->drawerHiddenForGame = gameInFront;
            changed = true;
        }
    }
    if (changed)
        LayoutEdgeDrawers(false);
}

BlockedEdges DesktopWidgets::CurrentBlockedDrawerEdges() const
{
    MONITORINFO mi{sizeof(mi)};
    HMONITOR mon = monitor_;
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        GetMonitorInfoW(mon, &mi);
    }

    std::vector<RECT> allMonitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR, HDC, LPRECT rc, LPARAM lp) -> BOOL {
            if (rc)
                reinterpret_cast<std::vector<RECT>*>(lp)->push_back(*rc);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&allMonitors));

    BlockedEdges blocked = DetectInteriorMonitorEdges(mi.rcMonitor, allMonitors);
    if (stageSide_ < 0)
        blocked.left = true;
    else if (stageSide_ > 0)
        blocked.right = true;
    return blocked;
}

void DesktopWidgets::RestoreConflictingEdgeDrawers()
{
    if (!enabled_)
        return;
    const BlockedEdges blocked = CurrentBlockedDrawerEdges();
    std::vector<Widget*> conflicted;
    for (auto& w : widgets_) {
        if (!w->removing && IsEdgeDrawer(*w) && blocked.IsBlocked(w->content.collapseMode))
            conflicted.push_back(w.get());
    }
    for (Widget* w : conflicted)
        SetBoxCollapseMode(*w, BoxCollapseMode::Rollup);
}

void DesktopWidgets::SetBoxCollapseMode(Widget& w, BoxCollapseMode mode, float initialEdgeRatio)
{
    if (w.kind != WidgetKind::FileBox || w.content.collapseMode == mode)
        return;
    const bool wasEdge = IsEdgeDrawer(w);
    const bool willEdge = IsEdgeDrawerMode(mode);
    EndEdit(w);
    w.content.collapseMode = mode;

    if (!wasEdge && willEdge) {
        int nextOrder = 0;
        for (const auto& other : widgets_) {
            if (other.get() != &w && other->kind == WidgetKind::FileBox && other->content.collapseMode == mode)
                nextOrder = std::max(nextOrder, other->content.edgeOrder + 1);
        }
        w.content.edgeOrder = nextOrder;
        w.content.edgePosRatio = initialEdgeRatio >= 0.f ? std::clamp(initialEdgeRatio, 0.f, 1.f) : 0.5f;
        w.waitEdgeLeave = true;
        w.pendingExpand = false;
        w.pendingCollapse = false;
        w.expandTarget = 1.f;
        w.content.boxExpandT = 1.f;
        w.lastDrawerOpacity = 1.f;
    } else if (wasEdge && !willEdge) {
        int c = 0, r = 0;
        if (FreeCellNear(float(w.col), float(w.row), w.size, &w, c, r)) {
            w.col = c;
            w.row = r;
        }
        w.waitEdgeLeave = false;
        w.expandTarget = 1.f;
        w.content.boxExpandT = 1.f;
        w.lastDrawerOpacity = 1.f;
    } else if (!willEdge) {
        w.waitEdgeLeave = false;
        w.expandTarget = 1.f;
        w.content.boxExpandT = 1.f;
    }

    if (wasEdge != willEdge)
        RebuildWidgetSurface(w);

    if (willEdge) {
        LayoutEdgeDrawers(false);
        SetBoxExpand(w, false);
    } else {
        ApplyFileBoxGeometry(w, false);
        EnsureBoxHoverWatch();
    }

    if (wasEdge && !willEdge)
        LayoutEdgeDrawers(false);

    Restack();
    Save();
}

void DesktopWidgets::SetDrawerAutoAlign(bool on)
{
    if (drawerAutoAlign_ == on)
        return;
    drawerAutoAlign_ = on;
    LayoutEdgeDrawers(true);
    Save();
}

bool DesktopWidgets::AddFileBox(WidgetSize size, const std::wstring& title, const std::wstring& folder, bool managed, BoxCollapseMode mode)
{
    if (!WidgetSupports(WidgetKind::FileBox, size))
        size = WidgetSize::Medium;
    const std::wstring chosenTitle = title.empty() ? Tr(L"File Box") : title;
    std::wstring resolvedFolder = folder;
    if (resolvedFolder.empty() && managed)
        resolvedFolder = EnsureManagedBoxDir(chosenTitle);

    int c = 0, r = 0;
    if (!IsEdgeDrawerMode(mode) && !FreeCellNear(0, 0, size, nullptr, c, r)) {
        Log(L"widgets: no room for file box");
        return false;
    }

    Widget& w = Create(WidgetKind::FileBox, size, c, r);
    w.content.title = chosenTitle;
    w.content.folder = resolvedFolder;
    w.content.managed = managed;
    w.content.collapseMode = mode;
    if (IsEdgeDrawerMode(mode)) {
        int nextOrder = 0;
        for (const auto& other : widgets_) {
            if (other.get() != &w && other->kind == WidgetKind::FileBox && other->content.collapseMode == mode)
                nextOrder = std::max(nextOrder, other->content.edgeOrder + 1);
        }
        w.content.edgeOrder = nextOrder;
    }
    if (enabled_) {
        Build();
        if (w.kind == WidgetKind::FileBox && w.surface)
            InitFileBox(w, !IsEdgeDrawerMode(mode));
        if (IsEdgeDrawer(w))
            LayoutEdgeDrawers(false);
        else {
            ApplyFileBoxGeometry(w, false);
            if (mode == BoxCollapseMode::Rollup) {
                w.pendingCollapse = true;
                w.hoverChangeAt = GetTickCount64() + 900;
            }
            EnsureBoxHoverWatch();
        }
        Restack();
    }
    Save();
    return true;
}

} // namespace atrium
