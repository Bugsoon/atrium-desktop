// Pure geometry layout helpers for FileBox rollup headers, screen-edge drawers, adaptive alignment, snap/detach, and icon grids.
#pragma once

#include "bar_edge.h"

#include <windows.h>
#include <d2d1.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

enum class BoxCollapseMode { None, Rollup, EdgeLeft, EdgeRight, EdgeTop };

inline BoxCollapseMode ParseBoxCollapseMode(std::wstring_view s)
{
    if (s == L"rollup")
        return BoxCollapseMode::Rollup;
    if (s == L"edge-left")
        return BoxCollapseMode::EdgeLeft;
    if (s == L"edge-right")
        return BoxCollapseMode::EdgeRight;
    if (s == L"edge-top")
        return BoxCollapseMode::EdgeTop;
    return BoxCollapseMode::None;
}

inline const wchar_t* BoxCollapseModeName(BoxCollapseMode m)
{
    switch (m) {
    case BoxCollapseMode::Rollup: return L"rollup";
    case BoxCollapseMode::EdgeLeft: return L"edge-left";
    case BoxCollapseMode::EdgeRight: return L"edge-right";
    case BoxCollapseMode::EdgeTop: return L"edge-top";
    case BoxCollapseMode::None:
    default: return L"none";
    }
}

inline bool IsEdgeDrawerMode(BoxCollapseMode m)
{
    return m == BoxCollapseMode::EdgeLeft || m == BoxCollapseMode::EdgeRight || m == BoxCollapseMode::EdgeTop;
}

inline bool IsHorizontalEdgeDrawer(BoxCollapseMode m) { return m == BoxCollapseMode::EdgeTop; }

inline bool IsVerticalEdgeDrawer(BoxCollapseMode m) { return m == BoxCollapseMode::EdgeLeft || m == BoxCollapseMode::EdgeRight; }

inline constexpr float kBoxHeaderHeight = 38.f;
inline constexpr float kBoxPadX = 12.f;
inline constexpr float kBoxPadBottom = 10.f;
inline constexpr float kBoxFooterPromptH = 22.f;
inline constexpr float kBoxTileMinW = 64.f;
inline constexpr float kBoxTileGap = 6.f;
inline constexpr float kBoxRowHeight = 76.f;
inline constexpr float kBoxIconDip = 36.f;
inline constexpr float kBoxScrollBarWidth = 1.f;
inline constexpr float kBoxScrollBarInset = 5.f;
inline constexpr float kBoxRadiusDip = 22.f;

inline constexpr float kBoxCapsuleThickness = kBoxHeaderHeight;
inline constexpr float kBoxEdgeTriggerDip = 6.f;
inline constexpr float kBoxEdgeCapsulePhase = 0.45f;
inline constexpr float kBoxCapsuleSlideDip = 26.f;
inline constexpr float kBoxTabShrinkFloor = 96.f;
inline constexpr float kBoxTabSideShrinkFloor = 96.f;
inline constexpr float kBoxTabGapDip = 10.f;
inline constexpr float kBoxEdgeMarginDip = 12.f;
inline constexpr float kBoxDrawerEdgeOffsetDip = 8.f;
inline constexpr float kBoxSnapThresholdDip = 18.f;
inline constexpr float kBoxDetachThresholdDip = 48.f;

inline constexpr UINT kBoxHoverExpandMs = 70;
inline constexpr UINT kBoxHoverCollapseMs = 320;
inline constexpr UINT kBoxScrollFadeMs = 450;

inline D2D1_SIZE_F ComputeRollupVisibleDip(float fullW, float fullH, float expandT)
{
    const float t = std::clamp(expandT, 0.f, 1.f);
    const float headerH = std::min(kBoxHeaderHeight, fullH);
    return D2D1_SIZE_F{fullW, headerH + (fullH - headerH) * t};
}

inline D2D1_RECT_F ComputeRollupRectDip(float fullW, float fullH, float expandT)
{
    const D2D1_SIZE_F sz = ComputeRollupVisibleDip(fullW, fullH, expandT);
    return D2D1_RECT_F{0.f, 0.f, sz.width, sz.height};
}

struct EdgeDrawerSpec {
    size_t id = 0;
    BoxCollapseMode edge = BoxCollapseMode::EdgeTop;
    int edgeOrder = 0;
    float edgePosRatio = 0.5f;
    float panelWidthDip = 344.f;
    float panelHeightDip = 164.f;
    float expandT = 0.f;
    std::wstring title;
};

struct EdgeDrawerLayout {
    size_t id = 0;
    BoxCollapseMode edge = BoxCollapseMode::EdgeTop;
    RECT tabRectPx{};      // flush kBoxEdgeTriggerDip invisible edge summon strip spanning the aligned capsule slot
    RECT openHostRectPx{}; // unslid panel host rect in screen px, stable throughout animation
    RECT hostRectPx{};     // animated panel host rect in screen px (slides outward during stage 2 fade-out)
    D2D1_RECT_F tabInHost{};     // Big Capsule rect inside openHostRectPx
    D2D1_RECT_F visibleInHost{}; // animated visible rect inside hostRectPx
    float cornerRadiusDip = kBoxRadiusDip;
    float opacity = 1.f;
    float assignedCenterRatio = 0.5f;
};

namespace detail {

inline float LerpF(float a, float b, float t) { return a + (b - a) * t; }

inline D2D1_RECT_F LerpRectF(D2D1_RECT_F a, D2D1_RECT_F b, float t)
{
    return D2D1_RECT_F{
        LerpF(a.left, b.left, t),
        LerpF(a.top, b.top, t),
        LerpF(a.right, b.right, t),
        LerpF(a.bottom, b.bottom, t),
    };
}

inline RECT DipRectToPx(float leftDip, float topDip, float rightDip, float bottomDip, float scale)
{
    return RECT{
        int(std::lround(leftDip * scale)),
        int(std::lround(topDip * scale)),
        int(std::lround(rightDip * scale)),
        int(std::lround(bottomDip * scale)),
    };
}

inline std::vector<float> ComputeAlignedSlotLengths(const std::vector<float>& preferred, float minFloor, float availSpan, float gap)
{
    const size_t n = preferred.size();
    std::vector<float> out(n, 0.f);
    if (n == 0)
        return out;
    float uniformLen = 0.f;
    for (float p : preferred)
        uniformLen = std::max(uniformLen, p);

    const float totalGap = float(n - 1) * gap;
    const float totalNeed = float(n) * uniformLen + totalGap;
    if (totalNeed > availSpan) {
        const float fitted = (availSpan - totalGap) / float(n);
        if (fitted >= minFloor)
            uniformLen = fitted;
        else if (fitted > 32.f)
            uniformLen = std::min(minFloor, fitted);
        else
            uniformLen = 32.f;
    }
    std::fill(out.begin(), out.end(), uniformLen);
    return out;
}

} // namespace detail

inline std::vector<EdgeDrawerLayout> ResolveEdgeDrawersLayout(const std::vector<EdgeDrawerSpec>& specs, RECT workPx, float scale, bool autoAlign)
{
    std::vector<EdgeDrawerLayout> results;
    if (specs.empty() || scale <= 0.f)
        return results;

    const float workL = float(workPx.left) / scale;
    const float workT = float(workPx.top) / scale;
    const float workR = float(workPx.right) / scale;
    const float workB = float(workPx.bottom) / scale;
    const float workW = std::max(100.f, workR - workL);
    const float workH = std::max(100.f, workB - workT);

    for (BoxCollapseMode edge : {BoxCollapseMode::EdgeTop, BoxCollapseMode::EdgeLeft, BoxCollapseMode::EdgeRight}) {
        std::vector<const EdgeDrawerSpec*> group;
        for (const auto& s : specs) {
            if (s.edge == edge)
                group.push_back(&s);
        }
        if (group.empty())
            continue;

        std::sort(group.begin(), group.end(), [](const EdgeDrawerSpec* a, const EdgeDrawerSpec* b) {
            if (a->edgeOrder != b->edgeOrder)
                return a->edgeOrder < b->edgeOrder;
            return a->id < b->id;
        });

        const bool horiz = IsHorizontalEdgeDrawer(edge);
        const float spanStart = (horiz ? workL : workT) + kBoxEdgeMarginDip;
        const float spanEnd = (horiz ? workR : workB) - kBoxEdgeMarginDip;
        const float availSpan = std::max(60.f, spanEnd - spanStart);

        std::vector<float> prefLens;
        prefLens.reserve(group.size());
        for (const auto* s : group) {
            const float rawPref = horiz ? s->panelWidthDip : s->panelHeightDip;
            prefLens.push_back(std::clamp(rawPref, 64.f, availSpan));
        }

        std::vector<float> slotLens = autoAlign ? detail::ComputeAlignedSlotLengths(prefLens, horiz ? kBoxTabShrinkFloor : kBoxTabSideShrinkFloor,
                                                                                  availSpan, kBoxTabGapDip)
                                                : prefLens;

        float cursorAlong = spanStart;
        if (autoAlign) {
            float totalLen = float(group.size() - 1) * kBoxTabGapDip;
            for (float l : slotLens)
                totalLen += l;
            cursorAlong = spanStart + std::max(0.f, (availSpan - totalLen) * 0.5f);
        }

        for (size_t i = 0; i < group.size(); ++i) {
            const EdgeDrawerSpec& s = *group[i];
            const float slotLen = slotLens[i];
            const float t = std::clamp(s.expandT, 0.f, 1.f);
            const float panelW = std::min(s.panelWidthDip, std::max(164.f, workW - 2.f * kBoxEdgeMarginDip));
            const float panelH = std::min(s.panelHeightDip, std::max(164.f, workH - 2.f * kBoxEdgeMarginDip));
            const float hostW = horiz ? std::max(panelW, slotLen) : panelW;
            const float hostH = horiz ? panelH : std::max(panelH, slotLen);

            float tabAlongStart = 0.f;
            if (autoAlign) {
                tabAlongStart = cursorAlong;
                cursorAlong += slotLen + kBoxTabGapDip;
            } else {
                const float usable = std::max(1.f, availSpan - slotLen);
                tabAlongStart = spanStart + std::clamp(s.edgePosRatio, 0.f, 1.f) * usable;
            }
            const float tabCenterAlong = tabAlongStart + slotLen * 0.5f;

            D2D1_RECT_F triggerWorld{};
            D2D1_RECT_F openHostWorld{};
            D2D1_RECT_F panelInHost{};
            D2D1_RECT_F capsuleInHost{};
            if (edge == BoxCollapseMode::EdgeTop) {
                const float hostMin = workL + kBoxEdgeMarginDip;
                const float hostMax = std::max(hostMin, workR - kBoxEdgeMarginDip - hostW);
                const float hostL = std::clamp(tabCenterAlong - hostW * 0.5f, hostMin, hostMax);
                const float hostT = workT + kBoxDrawerEdgeOffsetDip;
                openHostWorld = D2D1_RECT_F{hostL, hostT, hostL + hostW, hostT + hostH};
                const float trigL = std::clamp(tabAlongStart, hostL, std::max(hostL, hostL + hostW - slotLen));
                triggerWorld = D2D1_RECT_F{trigL, workT, trigL + slotLen, workT + kBoxEdgeTriggerDip};
                const float panelL = (hostW - panelW) * 0.5f;
                panelInHost = D2D1_RECT_F{panelL, 0.f, panelL + panelW, panelH};
                const float capL = trigL - hostL;
                capsuleInHost = D2D1_RECT_F{capL, 0.f, capL + slotLen, kBoxCapsuleThickness};
            } else if (edge == BoxCollapseMode::EdgeLeft) {
                const float hostMin = workT + kBoxEdgeMarginDip;
                const float hostMax = std::max(hostMin, workB - kBoxEdgeMarginDip - hostH);
                const float hostT = std::clamp(tabCenterAlong - hostH * 0.5f, hostMin, hostMax);
                const float hostL = workL + kBoxDrawerEdgeOffsetDip;
                openHostWorld = D2D1_RECT_F{hostL, hostT, hostL + hostW, hostT + hostH};
                const float trigT = std::clamp(tabAlongStart, hostT, std::max(hostT, hostT + hostH - slotLen));
                triggerWorld = D2D1_RECT_F{workL, trigT, workL + kBoxEdgeTriggerDip, trigT + slotLen};
                const float panelT = (hostH - panelH) * 0.5f;
                panelInHost = D2D1_RECT_F{0.f, panelT, panelW, panelT + panelH};
                const float capT = trigT - hostT;
                capsuleInHost = D2D1_RECT_F{0.f, capT, kBoxCapsuleThickness, capT + slotLen};
            } else {
                const float hostMin = workT + kBoxEdgeMarginDip;
                const float hostMax = std::max(hostMin, workB - kBoxEdgeMarginDip - hostH);
                const float hostT = std::clamp(tabCenterAlong - hostH * 0.5f, hostMin, hostMax);
                const float hostR = workR - kBoxDrawerEdgeOffsetDip;
                const float hostL = hostR - hostW;
                openHostWorld = D2D1_RECT_F{hostL, hostT, hostR, hostT + hostH};
                const float trigT = std::clamp(tabAlongStart, hostT, std::max(hostT, hostT + hostH - slotLen));
                triggerWorld = D2D1_RECT_F{workR - kBoxEdgeTriggerDip, trigT, workR, trigT + slotLen};
                const float panelT = (hostH - panelH) * 0.5f;
                panelInHost = D2D1_RECT_F{hostW - panelW, panelT, hostW, panelT + panelH};
                const float capT = trigT - hostT;
                capsuleInHost = D2D1_RECT_F{hostW - kBoxCapsuleThickness, capT, hostW, capT + slotLen};
            }

            auto smooth = [](float x) {
                x = std::clamp(x, 0.f, 1.f);
                return x * x * (3.f - 2.f * x);
            };
            D2D1_RECT_F visibleInHost{};
            float opacity = 1.f;
            float slideDip = 0.f;
            float cornerRadius = kBoxCapsuleThickness * 0.5f;
            if (t >= kBoxEdgeCapsulePhase) {
                const float u = smooth((t - kBoxEdgeCapsulePhase) / (1.f - kBoxEdgeCapsulePhase));
                visibleInHost = detail::LerpRectF(capsuleInHost, panelInHost, u);
                cornerRadius = detail::LerpF(kBoxCapsuleThickness * 0.5f, kBoxRadiusDip, u);
            } else {
                const float v = smooth(t / kBoxEdgeCapsulePhase);
                visibleInHost = capsuleInHost;
                opacity = v;
                slideDip = (1.f - v) * kBoxCapsuleSlideDip;
            }
            const float visW = visibleInHost.right - visibleInHost.left;
            const float visH = visibleInHost.bottom - visibleInHost.top;

            D2D1_RECT_F hostWorld = openHostWorld;
            if (edge == BoxCollapseMode::EdgeTop) {
                hostWorld.top -= slideDip;
                hostWorld.bottom -= slideDip;
            } else if (edge == BoxCollapseMode::EdgeLeft) {
                hostWorld.left -= slideDip;
                hostWorld.right -= slideDip;
            } else {
                hostWorld.left += slideDip;
                hostWorld.right += slideDip;
            }

            EdgeDrawerLayout out;
            out.id = s.id;
            out.edge = edge;
            out.tabRectPx = detail::DipRectToPx(triggerWorld.left, triggerWorld.top, triggerWorld.right, triggerWorld.bottom, scale);
            out.openHostRectPx = detail::DipRectToPx(openHostWorld.left, openHostWorld.top, openHostWorld.right, openHostWorld.bottom, scale);
            out.hostRectPx = detail::DipRectToPx(hostWorld.left, hostWorld.top, hostWorld.right, hostWorld.bottom, scale);
            out.tabInHost = capsuleInHost;
            out.visibleInHost = visibleInHost;
            out.cornerRadiusDip = std::min(cornerRadius, std::min(visW, visH) * 0.5f);
            out.opacity = opacity;
            out.assignedCenterRatio = std::clamp((tabCenterAlong - spanStart) / availSpan, 0.f, 1.f);
            results.push_back(out);
        }
    }

    return results;
}

inline RECT EdgeKeepOpenRect(BoxCollapseMode edge, RECT openHostPx, RECT workPx)
{
    switch (edge) {
    case BoxCollapseMode::EdgeTop: return RECT{openHostPx.left, std::min(workPx.top, openHostPx.top), openHostPx.right, openHostPx.bottom};
    case BoxCollapseMode::EdgeLeft: return RECT{std::min(workPx.left, openHostPx.left), openHostPx.top, openHostPx.right, openHostPx.bottom};
    case BoxCollapseMode::EdgeRight: return RECT{openHostPx.left, openHostPx.top, std::max(workPx.right, openHostPx.right), openHostPx.bottom};
    default: return openHostPx;
    }
}

inline std::optional<BoxCollapseMode> DetectEdgeSnap(POINT cursorPx, RECT draggedPx, RECT workPx, float scale, BarEdge barEdge, bool hasBar)
{
    const long thresh = long(std::lround(kBoxSnapThresholdDip * scale));
    const bool skipLeft = hasBar && barEdge == BarEdge::Left;
    const bool skipRight = hasBar && barEdge == BarEdge::Right;
    const bool skipTop = hasBar && barEdge == BarEdge::Top;

    if (!skipLeft && (cursorPx.x <= workPx.left + thresh || draggedPx.left <= workPx.left + thresh))
        return BoxCollapseMode::EdgeLeft;
    if (!skipRight && (cursorPx.x >= workPx.right - thresh || draggedPx.right >= workPx.right - thresh))
        return BoxCollapseMode::EdgeRight;
    if (!skipTop && (cursorPx.y <= workPx.top + thresh || draggedPx.top <= workPx.top + thresh))
        return BoxCollapseMode::EdgeTop;
    return std::nullopt;
}

struct AdjacentEdges {
    bool left = false;
    bool right = false;
    bool top = false;
    bool Any() const { return left || right || top; }
};

inline AdjacentEdges DetectAdjacentEdges(int visualCol, int row, int widgetCols, int gridCols, BarEdge barEdge, bool hasBar)
{
    AdjacentEdges e;
    e.left = visualCol <= 0 && !(hasBar && barEdge == BarEdge::Left);
    e.right = (visualCol + widgetCols >= gridCols) && !(hasBar && barEdge == BarEdge::Right);
    e.top = row <= 0 && !(hasBar && barEdge == BarEdge::Top);
    return e;
}

inline bool ShouldDetachFromEdge(BoxCollapseMode edge, POINT cursorPx, RECT workPx, float scale)
{
    const long thresh = long(std::lround(kBoxDetachThresholdDip * scale));
    switch (edge) {
    case BoxCollapseMode::EdgeLeft: return cursorPx.x > workPx.left + thresh;
    case BoxCollapseMode::EdgeRight: return cursorPx.x < workPx.right - thresh;
    case BoxCollapseMode::EdgeTop: return cursorPx.y > workPx.top + thresh;
    default: return false;
    }
}

inline float EdgeCursorRatio(BoxCollapseMode edge, POINT cursorPx, RECT workPx)
{
    if (IsHorizontalEdgeDrawer(edge)) {
        const float span = float(std::max<long>(1, workPx.right - workPx.left));
        return std::clamp(float(cursorPx.x - workPx.left) / span, 0.f, 1.f);
    }
    const float span = float(std::max<long>(1, workPx.bottom - workPx.top));
    return std::clamp(float(cursorPx.y - workPx.top) / span, 0.f, 1.f);
}

struct FileBoxGridMetrics {
    D2D1_RECT_F headerRect{};
    D2D1_RECT_F titleRect{};
    D2D1_RECT_F pinRect{};
    D2D1_RECT_F menuRect{};
    D2D1_RECT_F contentRect{};
    int columns = 2;
    int rows = 0;
    float cellW = kBoxTileMinW;
    float cellH = kBoxRowHeight;
    float scrollMax = 0.f;
};

inline FileBoxGridMetrics ComputeFileBoxGrid(float width, float height, size_t itemCount, bool showPin, bool showDropPrompt)
{
    FileBoxGridMetrics m;
    const float headerH = std::min(kBoxHeaderHeight, height);
    m.headerRect = D2D1_RECT_F{0.f, 0.f, width, headerH};
    const float btnRight = width - 10.f;
    m.menuRect = D2D1_RECT_F{btnRight - 22.f, 7.f, btnRight, headerH - 7.f};
    if (showPin)
        m.pinRect = D2D1_RECT_F{m.menuRect.left - 24.f, 7.f, m.menuRect.left - 2.f, headerH - 7.f};
    else
        m.pinRect = D2D1_RECT_F{m.menuRect.left, 7.f, m.menuRect.left, 7.f};
    const float titleRight = (showPin ? m.pinRect.left : m.menuRect.left) - 4.f;
    m.titleRect = D2D1_RECT_F{14.f, 4.f, std::max(34.f, titleRight), headerH - 2.f};

    const float bottomPad = showDropPrompt ? kBoxFooterPromptH : kBoxPadBottom;
    m.contentRect = D2D1_RECT_F{kBoxPadX, headerH + 2.f, std::max(kBoxPadX + 10.f, width - kBoxPadX),
                                std::max(headerH + 10.f, height - bottomPad)};
    const float gridW = m.contentRect.right - m.contentRect.left;
    const float gridH = m.contentRect.bottom - m.contentRect.top;
    m.columns = std::max(1, int(std::floor((gridW + kBoxTileGap) / (kBoxTileMinW + kBoxTileGap))));
    m.cellW = (gridW - float(m.columns - 1) * kBoxTileGap) / float(m.columns);
    m.cellH = kBoxRowHeight;
    m.rows = itemCount == 0 ? 0 : int((itemCount + size_t(m.columns) - 1) / size_t(m.columns));
    m.scrollMax = std::max(0.f, float(m.rows) * m.cellH - gridH);
    return m;
}

inline D2D1_RECT_F FileBoxItemRect(const FileBoxGridMetrics& m, size_t index, float scroll)
{
    const int col = int(index % size_t(m.columns));
    const int row = int(index / size_t(m.columns));
    const float x = m.contentRect.left + float(col) * (m.cellW + kBoxTileGap);
    const float y = m.contentRect.top + float(row) * m.cellH - scroll;
    return D2D1_RECT_F{x, y, x + m.cellW, y + m.cellH};
}

inline D2D1_RECT_F FileBoxScrollBarRect(const FileBoxGridMetrics& m, float width, float scroll)
{
    if (m.scrollMax <= 0.5f)
        return D2D1_RECT_F{};
    const float trackTop = m.contentRect.top + 2.f;
    const float trackBottom = m.contentRect.bottom - 2.f;
    const float trackH = std::max(12.f, trackBottom - trackTop);
    const float totalH = float(m.rows) * m.cellH;
    const float viewH = m.contentRect.bottom - m.contentRect.top;
    const float thumbH = std::max(16.f, trackH * (viewH / std::max(viewH, totalH)));
    const float frac = std::clamp(scroll / m.scrollMax, 0.f, 1.f);
    const float thumbTop = trackTop + frac * (trackH - thumbH);
    return D2D1_RECT_F{width - kBoxScrollBarInset - kBoxScrollBarWidth, thumbTop, width - kBoxScrollBarInset, thumbTop + thumbH};
}

} // namespace atrium
