// FileBox geometry, edge-drawer layout, rollup & hover state machine, game auto-hide, drag-snap, and interactions.

#include "ui/widget_internal.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "motion.h"
#include "shell/file_box_sysicons.h"
#include "shell/games.h"
#include "shell/shell_launch.h"
#include "ui/widget_stacking.h"

#include <algorithm>
#include <cmath>

namespace atrium {

using namespace widget_detail;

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
    for (size_t i = 0; i < widgets_.size(); ++i) {
        Widget& w = *widgets_[i];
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
    for (const EdgeDrawerLayout& L : layouts) {
        Widget& w = *drawers[L.id];
        if (!w.surface)
            continue;
        if (w.dragging)
            continue;

        const bool wantVisible = !w.drawerHiddenForGame && (w.content.boxExpandT > 0.001f || w.expandTarget > 0.001f);
        const RECT curRect = w.surface->Rect();
        w.lastTabRectPx = L.tabRectPx;
        w.lastOpenHostRectPx = L.openHostRectPx;
        w.lastHostRectPx = L.hostRectPx;
        w.lastVisibleDip = L.visibleInHost;
        w.lastCornerRadius = L.cornerRadiusDip;
        w.lastDrawerOpacity = L.opacity;

        if (wantVisible) {
            w.drawerHostMode = true;
            w.surface->SetGlassless(material_ == WidgetMaterial::Color);
            ShapeDip sh{L.visibleInHost, L.cornerRadiusDip};
            sh.fade = std::clamp(1.f - L.opacity, 0.f, 1.f);
            if (!w.surface->Visible()) {
                w.surface->SetRadius(L.cornerRadiusDip);
                w.surface->SetShapes({sh}, animate);
                w.surface->Show(L.hostRectPx, false, POINT{(L.tabRectPx.left + L.tabRectPx.right) / 2, (L.tabRectPx.top + L.tabRectPx.bottom) / 2}, false);
                anyShown = true;
            } else {
                bool moved = false;
                w.surface->SetShapes({sh}, animate);
                if (!EqualRect(&curRect, &L.hostRectPx)) {
                    w.surface->Move(L.hostRectPx);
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
    auto ensureWidgetHwnds = [&] {
        if (!widgetHwnds.empty())
            return;
        widgetHwnds.reserve(widgets_.size());
        for (const auto& wd : widgets_)
            if (wd->surface && wd->surface->Hwnd())
                widgetHwnds.push_back(wd->surface->Hwnd());
    };

    for (auto& w : widgets_) {
        if (w->removing || w->kind != WidgetKind::FileBox || w->content.collapseMode == BoxCollapseMode::None) {
            if (!w->removing && w->kind == WidgetKind::FileBox) {
                w->pendingExpand = false;
                w->pendingCollapse = false;
            }
            continue;
        }
        const bool busy = w->down || w->dragging || w->content.editing || w->content.boxDragOver || w->transferring > 0 || (menu && menu->Visible());

        if (IsEdgeDrawer(*w)) {
            const bool edgeBlocked = blocked.IsBlocked(w->content.collapseMode);
            const bool rawInTrigger = haveCursor && !edgeBlocked && !w->drawerHiddenForGame && PtInRect(&w->lastTabRectPx, cursor) != FALSE;
            const RECT keepRect = EdgeKeepOpenRect(w->content.collapseMode, w->lastOpenHostRectPx, wa);
            const bool rawInKeepOpen = haveCursor && !edgeBlocked && !w->drawerHiddenForGame && PtInRect(&keepRect, cursor) != FALSE;
            if (w->expandTarget <= 0.5f && w->content.boxExpandT <= 0.05f && !rawInTrigger && !w->content.boxDragOver) {
                w->pendingExpand = false;
                w->pendingCollapse = false;
                if (w->waitEdgeLeave && !rawInKeepOpen && !busy)
                    w->waitEdgeLeave = false;
                continue;
            }
            const POINT boxCenter{(w->lastOpenHostRectPx.left + w->lastOpenHostRectPx.right) / 2,
                                  (w->lastOpenHostRectPx.top + w->lastOpenHostRectPx.bottom) / 2};
            bool desktopExposed = true;
            if (w->expandTarget > 0.5f || rawInTrigger || (w->content.boxExpandT > 0.05f && rawInKeepOpen)) {
                ensureWidgetHwnds();
                std::vector<POINT> pts{boxCenter};
                if (haveCursor && (rawInTrigger || rawInKeepOpen))
                    pts.push_back(cursor);
                desktopExposed = IsDesktopExposedAtPoints(pts, mi.rcMonitor, widgetHwnds);
            }
            const bool inTrigger = rawInTrigger && desktopExposed;
            const bool inKeepOpen = rawInKeepOpen && desktopExposed;
            if (w->waitEdgeLeave && !rawInTrigger && !rawInKeepOpen && !busy)
                w->waitEdgeLeave = false;

            if (w->expandTarget > 0.5f) {
                w->pendingExpand = false;
                if (!desktopExposed && !w->down && !w->dragging && !w->content.boxDragOver && w->transferring == 0) {
                    w->pendingCollapse = false;
                    SetBoxExpand(*w, false);
                } else if (inKeepOpen || inTrigger || busy) {
                    w->pendingCollapse = false;
                } else {
                    if (w->hover) {
                        w->hover = false;
                        if (w->surface)
                            w->surface->Invalidate();
                    }
                    if (!w->pendingCollapse) {
                        w->pendingCollapse = true;
                        w->hoverChangeAt = now;
                    } else if (now >= w->hoverChangeAt && now - w->hoverChangeAt >= kBoxHoverCollapseMs) {
                        w->pendingCollapse = false;
                        SetBoxExpand(*w, false);
                    }
                }
            } else {
                w->pendingCollapse = false;
                const bool draggingExternal = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                const bool wantOpen =
                    !w->waitEdgeLeave && !w->drawerHiddenForGame && (inTrigger || (w->content.boxExpandT > 0.05f && inKeepOpen) || w->content.boxDragOver);
                if (wantOpen) {
                    if (w->content.boxDragOver || w->content.boxExpandT > 0.05f || (inTrigger && draggingExternal)) {
                        w->pendingExpand = false;
                        SetBoxExpand(*w, true);
                    } else if (!w->pendingExpand) {
                        w->pendingExpand = true;
                        w->hoverChangeAt = now;
                    } else if (now >= w->hoverChangeAt && now - w->hoverChangeAt >= kBoxHoverExpandMs) {
                        w->pendingExpand = false;
                        SetBoxExpand(*w, true);
                    }
                } else {
                    w->pendingExpand = false;
                }
            }
            continue;
        }

        const RECT contentRect = w->surface ? w->surface->Rect() : RECT{};
        bool inside = haveCursor && PtInRect(&contentRect, cursor) != FALSE;
        if (inside) {
            ensureWidgetHwnds();
            inside = IsDesktopExposedAtPoints({cursor}, mi.rcMonitor, widgetHwnds);
        }
        if (w->expandTarget > 0.5f) {
            w->pendingExpand = false;
            if (inside || busy) {
                w->pendingCollapse = false;
            } else {
                if (w->hover) {
                    w->hover = false;
                    if (w->surface)
                        w->surface->Invalidate();
                }
                if (!w->pendingCollapse) {
                    w->pendingCollapse = true;
                    w->hoverChangeAt = now;
                } else if (now >= w->hoverChangeAt && now - w->hoverChangeAt >= kBoxHoverCollapseMs) {
                    w->pendingCollapse = false;
                    SetBoxExpand(*w, false);
                }
            }
        } else {
            w->pendingCollapse = false;
            if (inside || w->content.boxDragOver) {
                if (w->content.boxDragOver) {
                    w->pendingExpand = false;
                    SetBoxExpand(*w, true);
                } else if (!w->pendingExpand) {
                    w->pendingExpand = true;
                    w->hoverChangeAt = now;
                } else if (now >= w->hoverChangeAt && now - w->hoverChangeAt >= kBoxHoverExpandMs) {
                    w->pendingExpand = false;
                    SetBoxExpand(*w, true);
                }
            } else {
                w->pendingExpand = false;
            }
        }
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

bool DesktopWidgets::HandleFileBoxMouseMove(Widget& w, POINT screen)
{
    if (w.kind != WidgetKind::FileBox)
        return false;

    const bool inside = w.surface && [&] {
        if (IsEdgeDrawer(w)) {
            const RECT keepRect = EdgeKeepOpenRect(w.content.collapseMode, w.lastOpenHostRectPx, DrawerWorkArea());
            return PtInRect(&keepRect, screen) != FALSE || PtInRect(&w.lastTabRectPx, screen) != FALSE;
        }
        const RECT r = w.surface->Rect();
        return PtInRect(&r, screen) != FALSE;
    }();

    if (!inside) {
        if (w.content.boxHoverItem != -1) {
            w.content.boxHoverItem = -1;
            if (w.surface)
                w.surface->Invalidate();
        }
        return true;
    }

    w.pendingCollapse = false;
    if (w.content.collapseMode != BoxCollapseMode::None && w.expandTarget < 0.5f && !w.pendingExpand && !w.down && !w.waitEdgeLeave) {
        w.pendingExpand = true;
        w.hoverChangeAt = GetTickCount64();
        EnsureBoxHoverWatch();
    }

    if (w.down || w.dragging || !w.surface)
        return true;

    const POINT client = w.surface->ScreenToContent(screen);
    const float s = w.surface->Scale();
    const D2D1_POINT_2F p{float(client.x) / s, float(client.y) / s};
    int nextHover = -1;
    for (const WidgetHit& h : w.hits) {
        if (h.id.starts_with(L"file:") && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom) {
            nextHover = _wtoi(h.id.c_str() + 5);
            break;
        }
    }
    if (nextHover != w.content.boxHoverItem) {
        w.content.boxHoverItem = nextHover;
        w.surface->Invalidate();
    }
    return true;
}

bool DesktopWidgets::HandleFileBoxMouseLeave(Widget& w)
{
    if (w.kind != WidgetKind::FileBox)
        return false;
    w.pendingExpand = false;
    if (w.content.boxHoverItem != -1) {
        w.content.boxHoverItem = -1;
        if (w.surface)
            w.surface->Invalidate();
    }
    if (w.content.collapseMode != BoxCollapseMode::None && !w.down && !w.dragging && !w.content.editing) {
        w.pendingCollapse = true;
        w.hoverChangeAt = GetTickCount64();
        EnsureBoxHoverWatch();
    }
    return true;
}

bool DesktopWidgets::HandleFileBoxWheel(Widget& w, WPARAM wp)
{
    if (w.kind != WidgetKind::FileBox || !w.surface)
        return false;
    const FileBoxGridMetrics m = ComputeFileBoxGrid(WidgetWidth(w.size), WidgetHeight(w.size), w.content.boxItems.size(),
                                                      !IsEdgeDrawer(w), w.content.boxDragOver);
    if (m.scrollMax <= 0.5f)
        return true;
    const float step = float(GET_WHEEL_DELTA_WPARAM(wp)) / float(WHEEL_DELTA) * (kBoxRowHeight * 0.75f);
    w.content.scroll = std::clamp(w.content.scroll - step, 0.f, m.scrollMax);
    w.content.boxScrollAlpha = 0.75f;
    w.lastScrollAt = GetTickCount64();
    SetTimer(host_, kBoxAnimTimer, 15, nullptr);
    w.surface->Invalidate();
    return true;
}

bool DesktopWidgets::HandleFileBoxClick(Widget& w, POINT content)
{
    if (w.kind != WidgetKind::FileBox || !w.surface)
        return false;
    if (IsEdgeDrawer(w) && !w.drawerHostMode) {
        SetBoxExpand(w, true);
        return true;
    }
    const float s = w.surface->Scale();
    const D2D1_POINT_2F p{float(content.x) / s, float(content.y) / s};
    for (const WidgetHit& h : w.hits) {
        if (h.id == L"caret")
            continue;
        if (p.x < h.rect.left || p.x >= h.rect.right || p.y < h.rect.top || p.y >= h.rect.bottom)
            continue;
        if (h.id == L"box:pin") {
            EndEdit(w);
            SetBoxCollapseMode(w, w.content.collapseMode == BoxCollapseMode::None ? BoxCollapseMode::Rollup : BoxCollapseMode::None);
            return true;
        }
        if (h.id == L"box:menu") {
            POINT screen;
            GetCursorPos(&screen);
            ShowFileBoxMenu(w, screen);
            return true;
        }
        if (h.id == L"box:title") {
            if (w.content.editing)
                return true;
            EndEdit(w);
            if (w.content.collapseMode == BoxCollapseMode::Rollup && w.expandTarget < 0.5f)
                SetBoxExpand(w, true);
            return true;
        }
        if (h.id.starts_with(L"file:")) {
            EndEdit(w);
            const size_t idx = size_t(_wtoi(h.id.c_str() + 5));
            if (idx < w.content.boxItems.size()) {
                const BoxVisualItem& it = w.content.boxItems[idx];
                if (it.isSystemIcon) {
                    LaunchDesktopSystemIcon(it.systemIcon);
                } else {
                    LaunchRequest req;
                    req.target = it.fullPath;
                    req.verb = L"open";
                    req.kind = it.isDir ? LaunchTargetKind::Folder : it.isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Document;
                    req.privilege = LaunchPrivilege::ShellDefault;
                    ShellLaunchAsync(std::move(req));
                }
            }
            return true;
        }
    }
    EndEdit(w);
    return true;
}

bool DesktopWidgets::HandleFileBoxDblClick(Widget& w, POINT content)
{
    if (w.kind != WidgetKind::FileBox || !w.surface)
        return false;
    const float s = w.surface->Scale();
    const D2D1_POINT_2F p{float(content.x) / s, float(content.y) / s};
    for (const WidgetHit& h : w.hits) {
        if (h.id == L"box:title" && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom) {
            StartEdit(w, -2);
            return true;
        }
    }
    return false;
}

bool DesktopWidgets::HandleFileBoxFinishDrag(Widget& w)
{
    if (w.kind != WidgetKind::FileBox || !w.surface)
        return false;
    POINT cursor{};
    GetCursorPos(&cursor);
    const RECT wa = DrawerWorkArea();
    const BottomDockAvoidance dock = CurrentBottomDockAvoidance();
    const float s = Scale();

    auto adjustRatioForBottomDock = [&](BoxCollapseMode mode, float ratio) {
        if (mode != BoxCollapseMode::EdgeBottom || !dock.hasBottomBar)
            return ratio;
        const long dockCenter =
            (dock.barRectPx.right > dock.barRectPx.left) ? (dock.barRectPx.left + dock.barRectPx.right) / 2 : (wa.left + wa.right) / 2;
        return (cursor.x < dockCenter) ? std::min(ratio, 0.49f) : std::max(ratio, 0.51f);
    };

    if (IsEdgeDrawer(w)) {
        if (ShouldDetachFromEdge(w.content.collapseMode, cursor, wa, s)) {
            const RECT gridWa = WorkArea();
            const float col = (float(cursor.x - gridWa.left) / s - kMargin) / (kWidgetCell + kWidgetGap);
            const float row = (float(cursor.y - gridWa.top) / s - kMargin) / (kWidgetCell + kWidgetGap);
            int c = 0, r = 0;
            if (FreeCellNear(col, row, w.size, &w, c, r)) {
                w.col = c;
                w.row = r;
            }
            SetBoxCollapseMode(w, BoxCollapseMode::Rollup);
            return true;
        }

        const float ratio = adjustRatioForBottomDock(w.content.collapseMode, EdgeCursorRatio(w.content.collapseMode, cursor, wa));
        w.content.edgePosRatio = ratio;

        if (drawerAutoAlign_) {
            std::vector<Widget*> sameEdge;
            for (auto& other : widgets_) {
                if (other->kind == WidgetKind::FileBox && other->content.collapseMode == w.content.collapseMode)
                    sameEdge.push_back(other.get());
            }
            std::sort(sameEdge.begin(), sameEdge.end(), [&](const Widget* a, const Widget* b) {
                const float ra = (a == &w) ? ratio : a->content.edgePosRatio;
                const float rb = (b == &w) ? ratio : b->content.edgePosRatio;
                if (std::fabs(ra - rb) > 0.001f)
                    return ra < rb;
                return a->content.edgeOrder < b->content.edgeOrder;
            });
            for (int i = 0; i < int(sameEdge.size()); ++i)
                sameEdge[size_t(i)]->content.edgeOrder = i;
        }
        LayoutEdgeDrawers(true);
        Save();
        return true;
    }

    const std::optional<BoxCollapseMode> snap =
        DetectEdgeSnap(cursor, w.surface->Rect(), wa, s, barEdge_, barVisible_, dock, CurrentBlockedDrawerEdges());
    if (snap.has_value()) {
        const float ratio = adjustRatioForBottomDock(*snap, EdgeCursorRatio(*snap, cursor, wa));
        SetBoxCollapseMode(w, *snap, ratio);
        return true;
    }
    return false;
}

} // namespace atrium
