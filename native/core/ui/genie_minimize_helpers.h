// Internal Win32, bounds, and D2D software-fallback helpers for GenieMinimize.
#pragma once

#include "render/genie_mesh.h"
#include "ui/surface.h"
#include "ui/window_snapshot.h"

#include <dwmapi.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

namespace atrium::genie_detail {

inline constexpr int kBoundsPadPx = 8;

inline bool QueryTransitionsDisabled(HWND h, BOOL& disabled)
{
    disabled = FALSE;
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled)));
}

inline void SetTransitionsDisabled(HWND h, bool disabled)
{
    const BOOL off = disabled ? TRUE : FALSE;
    DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
}

inline bool IsWindowCloaked(HWND h)
{
    BOOL cloaked = FALSE;
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != FALSE;
}

inline bool SameProcessKey(const WindowSnapshotKey& a, const WindowSnapshotKey& b)
{
    return a.pid == b.pid && a.creationTime.dwLowDateTime == b.creationTime.dwLowDateTime && a.creationTime.dwHighDateTime == b.creationTime.dwHighDateTime;
}

inline RECT Frame(HWND h)
{
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(h, &r);
    return r;
}

inline RECT MonitorRect(const RECT& r)
{
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

template<class FlightRange> RECT CollectFlightBounds(const FlightRange& flights, const RECT& fallback)
{
    std::vector<RECT> rects;
    rects.reserve(flights.size() * 2);
    for (const auto& g : flights) {
        rects.push_back(g.from);
        rects.push_back(g.to);
    }
    if (rects.empty()) {
        if (IsRectEmpty(&fallback))
            return {};
        const RECT tight = ComputeTightFlightBounds(std::span<const RECT>(&fallback, 1), MonitorRect(fallback), kBoundsPadPx);
        return IsRectEmpty(&tight) ? MonitorRect(fallback) : tight;
    }
    RECT clampBounds{};
    for (const RECT& r : rects) {
        const RECT m = MonitorRect(r);
        if (IsRectEmpty(&clampBounds))
            clampBounds = m;
        else
            UnionRect(&clampBounds, &clampBounds, &m);
    }
    const RECT tight = ComputeTightFlightBounds(rects, clampBounds, kBoundsPadPx);
    return IsRectEmpty(&tight) ? MonitorRect(rects.front()) : tight;
}

// The large picture at the window's monitor resolution (1:1 for a 4K window), never below the old 1600 px.
inline int LargePictureMax(HWND h)
{
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
        return 1600;
    const LONG side = std::max(mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
    return std::clamp(int(side), 1600, 3840);
}

inline bool SameSize(const RECT& a, const RECT& b)
{
    return std::abs((a.right - a.left) - (b.right - b.left)) <= 2 && std::abs((a.bottom - a.top) - (b.bottom - b.top)) <= 2;
}

// A window covering its whole monitor (fullscreen video, presentations): no layer is laid over it ahead of time.
inline bool CoversMonitor(const RECT& frame)
{
    const RECT m = MonitorRect(frame);
    return frame.left <= m.left && frame.top <= m.top && frame.right >= m.right && frame.bottom >= m.bottom;
}

inline bool Minimizable(HWND h)
{
    const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    return h && IsWindowVisible(h) && !IsIconic(h) && (style & WS_MINIMIZEBOX) && (style & WS_CAPTION) == WS_CAPTION && !GetWindow(h, GW_OWNER);
}

inline void PaintGenieSoftwareFlight(Canvas& c, const RECT& origin, const std::wstring& key, const WindowPicture& pic, const RECT& from, const RECT& to,
                                     float t, float alpha, int rows)
{
    const float opacity = (1 - GenieSmoothStep(0.86f, 1.f, t)) * alpha;
    if (opacity <= 0.002f)
        return;
    GenieMeshInput in;
    in.fromRect = from;
    in.toRect = to;
    const detail::GenieRowSlices s = detail::ComputeGenieRows(in, t, rows);
    if (!s.valid)
        return;
    const float pw = float(pic.width), ph = float(pic.height), pad = float(kPicturePad), invS = 1.f / c.scale;
    const float ox = float(s.vertical ? origin.left : origin.top), oy = float(s.vertical ? origin.top : origin.left);
    const float hair = 0.5f * c.scale;
    for (int i = 0; i < rows; ++i) {
        const auto rowIdx = static_cast<size_t>(i);
        const float p0 = s.a[rowIdx], p1 = s.a[rowIdx + 1] + hair;
        if (p1 - p0 < 0.55f * c.scale)
            continue;
        const float lo0 = (s.lo[rowIdx] - ox) * invS, hi0 = (s.hi[rowIdx] - ox) * invS;
        const float lo1 = (s.lo[rowIdx + 1] - ox) * invS, hi1 = (s.hi[rowIdx + 1] - ox) * invS;
        const float y0 = (s.sign * p0 - oy) * invS, y1 = (s.sign * p1 - oy) * invS;
        const float v0 = float(i) / rows, v1 = float(i + 1) / rows;
        const float s0 = s.sign > 0 ? v0 : 1 - v1, s1 = s.sign > 0 ? v1 : 1 - v0;
        std::array<D2D1_POINT_2F, 4> quad{};
        D2D1_RECT_F src{};
        if (s.vertical) {
            quad = s.sign > 0 ? std::array{D2D1::Point2F(lo0, y0), D2D1::Point2F(hi0, y0), D2D1::Point2F(hi1, y1), D2D1::Point2F(lo1, y1)} :
                                std::array{D2D1::Point2F(lo1, y1), D2D1::Point2F(hi1, y1), D2D1::Point2F(hi0, y0), D2D1::Point2F(lo0, y0)};
            src = D2D1::RectF(pad, pad + s0 * ph, pad + pw, pad + s1 * ph);
        } else {
            quad = s.sign > 0 ? std::array{D2D1::Point2F(y0, lo0), D2D1::Point2F(y1, lo1), D2D1::Point2F(y1, hi1), D2D1::Point2F(y0, hi0)} :
                                std::array{D2D1::Point2F(y1, lo1), D2D1::Point2F(y0, lo0), D2D1::Point2F(y0, hi0), D2D1::Point2F(y1, hi1)};
            src = D2D1::RectF(pad + s0 * pw, pad, pad + s1 * pw, pad + ph);
        }
        c.ImageQuad(key, pic.image, src, quad, opacity);
    }
}

} // namespace atrium::genie_detail
