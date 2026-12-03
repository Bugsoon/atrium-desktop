// FileBox pointer interactions, scroll wheel, click dispatch, and drag snap/detach.

#include "ui/widget_internal.h"

#include "shell/file_box_sysicons.h"
#include "shell/shell_launch.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace atrium {

using namespace widget_detail;

namespace {

void LaunchBoxVisualItem(const BoxVisualItem& it)
{
    if (it.isSystemIcon) {
        LaunchDesktopSystemIcon(it.systemIcon);
        return;
    }
    LaunchRequest req;
    req.target = it.fullPath;
    req.verb = L"open";
    req.kind = it.isDir ? LaunchTargetKind::Folder : it.isShortcut ? LaunchTargetKind::Shortcut : LaunchTargetKind::Document;
    req.privilege = LaunchPrivilege::ShellDefault;
    ShellLaunchAsync(std::move(req));
}

float AdjustRatioForBottomDock(BoxCollapseMode mode, float ratio, POINT cursor, const RECT& wa, const BottomDockAvoidance& dock)
{
    if (mode != BoxCollapseMode::EdgeBottom || !dock.hasBottomBar)
        return ratio;
    const long dockCenter = (dock.barRectPx.right > dock.barRectPx.left) ? (dock.barRectPx.left + dock.barRectPx.right) / 2 : (wa.left + wa.right) / 2;
    return (cursor.x < dockCenter) ? std::min(ratio, 0.49f) : std::max(ratio, 0.51f);
}

} // namespace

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
    const FileBoxGridMetrics m =
        ComputeFileBoxGrid(WidgetWidth(w.size), WidgetHeight(w.size), w.content.boxItems.size(), !IsEdgeDrawer(w), w.content.boxDragOver);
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
        if (h.id == L"caret" || p.x < h.rect.left || p.x >= h.rect.right || p.y < h.rect.top || p.y >= h.rect.bottom)
            continue;
        if (h.id == L"box:pin") {
            EndEdit(w);
            SetBoxCollapseMode(w, w.content.collapseMode == BoxCollapseMode::None ? BoxCollapseMode::Rollup : BoxCollapseMode::None);
            return true;
        }
        if (h.id == L"box:menu") {
            POINT screen{};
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
            if (idx < w.content.boxItems.size())
                LaunchBoxVisualItem(w.content.boxItems[idx]);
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

void DesktopWidgets::ReorderEdgeDrawers(Widget& w, float ratio)
{
    std::vector<Widget*> sameEdge;
    for (auto& other : widgets_) {
        if (other->kind == WidgetKind::FileBox && other->content.collapseMode == w.content.collapseMode)
            sameEdge.push_back(other.get());
    }
    std::ranges::sort(sameEdge, [&](const Widget* a, const Widget* b) {
        const float ra = (a == &w) ? ratio : a->content.edgePosRatio;
        const float rb = (b == &w) ? ratio : b->content.edgePosRatio;
        if (std::fabs(ra - rb) > 0.001f)
            return ra < rb;
        return a->content.edgeOrder < b->content.edgeOrder;
    });
    for (int i = 0; i < int(sameEdge.size()); ++i)
        sameEdge[size_t(i)]->content.edgeOrder = i;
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

        const float ratio = AdjustRatioForBottomDock(w.content.collapseMode, EdgeCursorRatio(w.content.collapseMode, cursor, wa), cursor, wa, dock);
        w.content.edgePosRatio = ratio;
        if (drawerAutoAlign_)
            ReorderEdgeDrawers(w, ratio);
        LayoutEdgeDrawers(true);
        Save();
        return true;
    }

    const std::optional<BoxCollapseMode> snap = DetectEdgeSnap(cursor, w.surface->Rect(), wa, s, barEdge_, barVisible_, dock, CurrentBlockedDrawerEdges());
    if (snap.has_value()) {
        const float ratio = AdjustRatioForBottomDock(*snap, EdgeCursorRatio(*snap, cursor, wa), cursor, wa, dock);
        SetBoxCollapseMode(w, *snap, ratio);
        return true;
    }
    return false;
}

} // namespace atrium
