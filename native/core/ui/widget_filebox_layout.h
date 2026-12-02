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

enum class BoxCollapseMode { None, Rollup, EdgeLeft, EdgeRight, EdgeTop, EdgeBottom };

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
    if (s == L"edge-bottom")
        return BoxCollapseMode::EdgeBottom;
    return BoxCollapseMode::None;
}

inline const wchar_t* BoxCollapseModeName(BoxCollapseMode m)
{
    switch (m) {
    case BoxCollapseMode::Rollup: return L"rollup";
    case BoxCollapseMode::EdgeLeft: return L"edge-left";
    case BoxCollapseMode::EdgeRight: return L"edge-right";
    case BoxCollapseMode::EdgeTop: return L"edge-top";
    case BoxCollapseMode::EdgeBottom: return L"edge-bottom";
    case BoxCollapseMode::None:
    default: return L"none";
    }
}

inline bool IsEdgeDrawerMode(BoxCollapseMode m)
{
    return m == BoxCollapseMode::EdgeLeft || m == BoxCollapseMode::EdgeRight || m == BoxCollapseMode::EdgeTop || m == BoxCollapseMode::EdgeBottom;
}

inline bool IsHorizontalEdgeDrawer(BoxCollapseMode m) { return m == BoxCollapseMode::EdgeTop || m == BoxCollapseMode::EdgeBottom; }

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
inline constexpr float kBoxDockClearanceDip = 12.f;
inline constexpr float kBoxBottomMinSideDip = 164.f;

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

struct BottomDockAvoidance {
    bool hasBottomBar = false;
    RECT barRectPx{};
    int baseBarWidthPx = 0;
};

struct BottomFreeSpans {
    bool allowed = true;
    bool split = false;
    float leftStart = 0.f;
    float leftEnd = 0.f;
    float rightStart = 0.f;
    float rightEnd = 0.f;
};

inline BottomFreeSpans ComputeBottomFreeSpans(RECT workPx, float scale, const BottomDockAvoidance& dock)
{
    BottomFreeSpans out;
    const float s = scale > 0.f ? scale : 1.f;
    const float workL = float(workPx.left) / s;
    const float workR = float(workPx.right) / s;
    const float spanStart = workL + kBoxEdgeMarginDip;
    const float spanEnd = std::max(spanStart, workR - kBoxEdgeMarginDip);
    if (!dock.hasBottomBar) {
        out.allowed = true;
        out.split = false;
        out.leftStart = spanStart;
        out.leftEnd = spanEnd;
        return out;
    }

    const float workCenterX = (workL + workR) * 0.5f;
    const float baseW = float(std::max(0, dock.baseBarWidthPx)) / s;
    const float baseLeftRoom = std::max(0.f, (workCenterX - baseW * 0.5f - kBoxDockClearanceDip) - spanStart);
    const float baseRightRoom = std::max(0.f, spanEnd - (workCenterX + baseW * 0.5f + kBoxDockClearanceDip));
    out.allowed = std::max(baseLeftRoom, baseRightRoom) >= kBoxBottomMinSideDip;

    const float actualL = (dock.barRectPx.right > dock.barRectPx.left) ? float(dock.barRectPx.left) / s : (workCenterX - baseW * 0.5f);
    const float actualR = (dock.barRectPx.right > dock.barRectPx.left) ? float(dock.barRectPx.right) / s : (workCenterX + baseW * 0.5f);
    out.split = true;
    out.leftStart = spanStart;
    out.leftEnd = std::max(spanStart, actualL - kBoxDockClearanceDip);
    out.rightStart = std::min(spanEnd, actualR + kBoxDockClearanceDip);
    out.rightEnd = spanEnd;
    return out;
}

inline bool CanDockAtBottomEdge(RECT workPx, float scale, const BottomDockAvoidance& dock)
{
    return ComputeBottomFreeSpans(workPx, scale, dock).allowed;
}

inline std::vector<EdgeDrawerLayout> ResolveEdgeDrawersLayout(const std::vector<EdgeDrawerSpec>& specs, RECT workPx, float scale, bool autoAlign,
                                                              const BottomDockAvoidance& dock = {})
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
    const BottomFreeSpans bottomSpans = ComputeBottomFreeSpans(workPx, scale, dock);

    auto smooth = [](float x) {
        x = std::clamp(x, 0.f, 1.f);
        return x * x * (3.f - 2.f * x);
    };

    for (BoxCollapseMode edge : {BoxCollapseMode::EdgeTop, BoxCollapseMode::EdgeBottom, BoxCollapseMode::EdgeLeft, BoxCollapseMode::EdgeRight}) {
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
        auto layoutSegment = [&](const std::vector<const EdgeDrawerSpec*>& segGroup, float segStart, float segEnd, bool splitLeft, bool splitRight,
                                 bool mapHalfRatio) {
            if (segGroup.empty())
                return;
            const float availSpan = std::max(60.f, segEnd - segStart);
            std::vector<float> prefLens;
            prefLens.reserve(segGroup.size());
            for (const auto* s : segGroup) {
                const float rawPref = horiz ? s->panelWidthDip : s->panelHeightDip;
                prefLens.push_back(std::clamp(rawPref, 64.f, availSpan));
            }

            std::vector<float> slotLens = autoAlign
                                              ? detail::ComputeAlignedSlotLengths(prefLens, horiz ? kBoxTabShrinkFloor : kBoxTabSideShrinkFloor,
                                                                                  availSpan, kBoxTabGapDip)
                                              : prefLens;

            float cursorAlong = segStart;
            if (autoAlign) {
                float totalLen = float(segGroup.size() - 1) * kBoxTabGapDip;
                for (float l : slotLens)
                    totalLen += l;
                cursorAlong = segStart + std::max(0.f, (availSpan - totalLen) * 0.5f);
            }

            for (size_t i = 0; i < segGroup.size(); ++i) {
                const EdgeDrawerSpec& s = *segGroup[i];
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
                    float localRatio = std::clamp(s.edgePosRatio, 0.f, 1.f);
                    if (mapHalfRatio)
                        localRatio = splitLeft ? std::clamp(localRatio * 2.f, 0.f, 1.f) : std::clamp((localRatio - 0.5f) * 2.f, 0.f, 1.f);
                    const float usable = std::max(1.f, availSpan - slotLen);
                    tabAlongStart = segStart + localRatio * usable;
                }
                const float tabCenterAlong = tabAlongStart + slotLen * 0.5f;

                D2D1_RECT_F triggerWorld{};
                D2D1_RECT_F openHostWorld{};
                D2D1_RECT_F panelInHost{};
                D2D1_RECT_F capsuleInHost{};
                if (edge == BoxCollapseMode::EdgeTop || edge == BoxCollapseMode::EdgeBottom) {
                    float hostMin = workL + kBoxEdgeMarginDip;
                    float hostMax = std::max(hostMin, workR - kBoxEdgeMarginDip - hostW);
                    if (splitLeft && hostW <= (segEnd - hostMin))
                        hostMax = std::max(hostMin, segEnd - hostW);
                    else if (splitRight && hostW <= (hostMax + hostW - segStart))
                        hostMin = std::min(hostMax, segStart);
                    const float hostL = std::clamp(tabCenterAlong - hostW * 0.5f, hostMin, hostMax);
                    const float trigL = std::clamp(tabAlongStart, hostL, std::max(hostL, hostL + hostW - slotLen));
                    const float panelL = (hostW - panelW) * 0.5f;
                    const float capL = trigL - hostL;
                    panelInHost = D2D1_RECT_F{panelL, 0.f, panelL + panelW, panelH};
                    if (edge == BoxCollapseMode::EdgeTop) {
                        const float hostT = workT + kBoxDrawerEdgeOffsetDip;
                        openHostWorld = D2D1_RECT_F{hostL, hostT, hostL + hostW, hostT + hostH};
                        triggerWorld = D2D1_RECT_F{trigL, workT, trigL + slotLen, workT + kBoxEdgeTriggerDip};
                        capsuleInHost = D2D1_RECT_F{capL, 0.f, capL + slotLen, kBoxCapsuleThickness};
                    } else {
                        const float hostB = workB - kBoxDrawerEdgeOffsetDip;
                        openHostWorld = D2D1_RECT_F{hostL, hostB - hostH, hostL + hostW, hostB};
                        triggerWorld = D2D1_RECT_F{trigL, workB - kBoxEdgeTriggerDip, trigL + slotLen, workB};
                        capsuleInHost = D2D1_RECT_F{capL, hostH - kBoxCapsuleThickness, capL + slotLen, hostH};
                    }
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
                } else if (edge == BoxCollapseMode::EdgeBottom) {
                    hostWorld.top += slideDip;
                    hostWorld.bottom += slideDip;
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
                const float globalSpan = std::max(1.f, workR - workL - 2.f * kBoxEdgeMarginDip);
                out.assignedCenterRatio = std::clamp((tabCenterAlong - (workL + kBoxEdgeMarginDip)) / globalSpan, 0.f, 1.f);
                if (!horiz) {
                    const float vSpan = std::max(1.f, workB - workT - 2.f * kBoxEdgeMarginDip);
                    out.assignedCenterRatio = std::clamp((tabCenterAlong - (workT + kBoxEdgeMarginDip)) / vSpan, 0.f, 1.f);
                }
                results.push_back(out);
            }
        };

        if (edge == BoxCollapseMode::EdgeBottom && bottomSpans.split) {
            const float leftLen = std::max(0.f, bottomSpans.leftEnd - bottomSpans.leftStart);
            const float rightLen = std::max(0.f, bottomSpans.rightEnd - bottomSpans.rightStart);
            const bool useLeft = leftLen >= kBoxTabShrinkFloor;
            const bool useRight = rightLen >= kBoxTabShrinkFloor;
            std::vector<const EdgeDrawerSpec*> leftGroup, rightGroup;
            for (const EdgeDrawerSpec* s : group) {
                const bool goLeft = (useLeft && useRight) ? (s->edgePosRatio < 0.5f) : (useLeft ? true : (useRight ? false : (leftLen >= rightLen)));
                if (goLeft)
                    leftGroup.push_back(s);
                else
                    rightGroup.push_back(s);
            }
            layoutSegment(leftGroup, bottomSpans.leftStart, bottomSpans.leftEnd, true, false, useLeft && useRight);
            layoutSegment(rightGroup, bottomSpans.rightStart, bottomSpans.rightEnd, false, true, useLeft && useRight);
        } else {
            const float segStart = (horiz ? workL : workT) + kBoxEdgeMarginDip;
            const float segEnd = (horiz ? workR : workB) - kBoxEdgeMarginDip;
            layoutSegment(group, segStart, segEnd, false, false, false);
        }
    }

    return results;
}

inline RECT EdgeKeepOpenRect(BoxCollapseMode edge, RECT openHostPx, RECT workPx)
{
    switch (edge) {
    case BoxCollapseMode::EdgeTop: return RECT{openHostPx.left, std::min(workPx.top, openHostPx.top), openHostPx.right, openHostPx.bottom};
    case BoxCollapseMode::EdgeBottom: return RECT{openHostPx.left, openHostPx.top, openHostPx.right, std::max(workPx.bottom, openHostPx.bottom)};
    case BoxCollapseMode::EdgeLeft: return RECT{std::min(workPx.left, openHostPx.left), openHostPx.top, openHostPx.right, openHostPx.bottom};
    case BoxCollapseMode::EdgeRight: return RECT{openHostPx.left, openHostPx.top, std::max(workPx.right, openHostPx.right), openHostPx.bottom};
    default: return openHostPx;
    }
}

struct BlockedEdges {
    bool left = false;
    bool right = false;
    bool top = false;
    bool bottom = false;
    bool IsBlocked(BoxCollapseMode edge) const
    {
        switch (edge) {
        case BoxCollapseMode::EdgeLeft: return left;
        case BoxCollapseMode::EdgeRight: return right;
        case BoxCollapseMode::EdgeTop: return top;
        case BoxCollapseMode::EdgeBottom: return bottom;
        default: return false;
        }
    }
};

inline BlockedEdges DetectInteriorMonitorEdges(RECT monitorPx, const std::vector<RECT>& allMonitors)
{
    BlockedEdges b;
    for (const RECT& other : allMonitors) {
        if (EqualRect(&other, &monitorPx))
            continue;
        const bool yOverlap = std::min(monitorPx.bottom, other.bottom) > std::max(monitorPx.top, other.top);
        const bool xOverlap = std::min(monitorPx.right, other.right) > std::max(monitorPx.left, other.left);
        if (yOverlap) {
            if (std::abs(other.right - monitorPx.left) <= 2)
                b.left = true;
            if (std::abs(other.left - monitorPx.right) <= 2)
                b.right = true;
        }
        if (xOverlap) {
            if (std::abs(other.bottom - monitorPx.top) <= 2)
                b.top = true;
            if (std::abs(other.top - monitorPx.bottom) <= 2)
                b.bottom = true;
        }
    }
    return b;
}

inline std::optional<BoxCollapseMode> DetectEdgeSnap(POINT cursorPx, RECT draggedPx, RECT workPx, float scale, BarEdge barEdge, bool hasBar,
                                                     const BottomDockAvoidance& dock = {}, const BlockedEdges& blocked = {})
{
    const long thresh = long(std::lround(kBoxSnapThresholdDip * scale));
    const bool skipLeft = blocked.left || (hasBar && barEdge == BarEdge::Left);
    const bool skipRight = blocked.right || (hasBar && barEdge == BarEdge::Right);
    const bool skipTop = blocked.top || (hasBar && barEdge == BarEdge::Top);

    if (!skipLeft && (cursorPx.x <= workPx.left + thresh || draggedPx.left <= workPx.left + thresh))
        return BoxCollapseMode::EdgeLeft;
    if (!skipRight && (cursorPx.x >= workPx.right - thresh || draggedPx.right >= workPx.right - thresh))
        return BoxCollapseMode::EdgeRight;
    if (!skipTop && (cursorPx.y <= workPx.top + thresh || draggedPx.top <= workPx.top + thresh))
        return BoxCollapseMode::EdgeTop;

    const bool nearBottom = !blocked.bottom && (cursorPx.y >= workPx.bottom - thresh || draggedPx.bottom >= workPx.bottom - thresh);
    if (nearBottom) {
        if (dock.hasBottomBar) {
            const BottomFreeSpans spans = ComputeBottomFreeSpans(workPx, scale, dock);
            if (spans.allowed) {
                const float curDipX = float(cursorPx.x) / (scale > 0.f ? scale : 1.f);
                const bool onLeftSpan = (spans.leftEnd - spans.leftStart) >= kBoxTabShrinkFloor && curDipX <= spans.leftEnd;
                const bool onRightSpan = (spans.rightEnd - spans.rightStart) >= kBoxTabShrinkFloor && curDipX >= spans.rightStart;
                if (onLeftSpan || onRightSpan)
                    return BoxCollapseMode::EdgeBottom;
            }
        } else if (!(hasBar && barEdge == BarEdge::Bottom)) {
            return BoxCollapseMode::EdgeBottom;
        }
    }
    return std::nullopt;
}

struct AdjacentEdges {
    bool left = false;
    bool right = false;
    bool top = false;
    bool bottom = false;
    bool Any() const { return left || right || top || bottom; }
};

inline AdjacentEdges DetectAdjacentEdges(int visualCol, int row, int widgetCols, int widgetRows, int gridCols, int gridRows, BarEdge barEdge, bool hasBar,
                                         bool bottomAllowed = true, const BlockedEdges& blocked = {})
{
    AdjacentEdges e;
    e.left = visualCol <= 0 && !blocked.left && !(hasBar && barEdge == BarEdge::Left);
    e.right = (visualCol + widgetCols >= gridCols) && !blocked.right && !(hasBar && barEdge == BarEdge::Right);
    e.top = row <= 0 && !blocked.top && !(hasBar && barEdge == BarEdge::Top);
    e.bottom = (row + widgetRows >= gridRows) && !blocked.bottom && bottomAllowed;
    return e;
}

inline bool ShouldDetachFromEdge(BoxCollapseMode edge, POINT cursorPx, RECT workPx, float scale)
{
    const long thresh = long(std::lround(kBoxDetachThresholdDip * scale));
    switch (edge) {
    case BoxCollapseMode::EdgeLeft: return cursorPx.x > workPx.left + thresh;
    case BoxCollapseMode::EdgeRight: return cursorPx.x < workPx.right - thresh;
    case BoxCollapseMode::EdgeTop: return cursorPx.y > workPx.top + thresh;
    case BoxCollapseMode::EdgeBottom: return cursorPx.y < workPx.bottom - thresh;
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
