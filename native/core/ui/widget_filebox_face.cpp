// FileBox widget face painting: desktop/rollup header, icon grid, 1 DIP scrollbar, drag-over prompt, and edge drawer tabs.

#include "ui/widget_faces_internal.h"
#include "ui/widget_internal.h"

#include "localization.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace atrium {

namespace {

std::wstring BoxTitleOrFallback(const WidgetContent& content) { return content.title.empty() ? Tr(L"File Box") : content.title; }

void PaintBoxHeader(Canvas& c, const WidgetContent& content, const WidgetPal& p, const FileBoxGridMetrics& m, std::vector<WidgetHit>& hits)
{
    const std::wstring shown = BoxTitleOrFallback(content);
    if (content.editing) {
        const D2D1_RECT_F editBox = D2D1::RectF(m.titleRect.left, m.titleRect.top + 6.f, m.titleRect.right, m.titleRect.bottom);
        c.Fill(D2D1::RectF(editBox.left, editBox.bottom - 3.f, editBox.right, editBox.bottom - 1.5f), 0.75f, p.blue);
        c.Text(content.title, editBox, 13.f, p.text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 0, true);
        const D2D1_RECT_F caret = c.Caret(content.title, editBox, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, content.caret);
        if (content.caretOn)
            c.Fill(caret, 0.75f, p.blue);
        hits.push_back({caret, L"caret"});
        hits.push_back({m.titleRect, L"box:title"});
    } else {
        const float tw = c.TextWidth(shown, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        const float textRight = std::min(m.titleRect.right, m.titleRect.left + tw + 4.f);
        c.Text(shown, D2D1::RectF(m.titleRect.left, m.titleRect.top, textRight, m.titleRect.bottom), 13.f, p.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (!content.boxMissing && m.titleRect.right - textRight >= 24.f) {
            const std::wstring countStr = std::to_wstring(content.boxItems.size());
            c.Text(countStr, D2D1::RectF(textRight + 2.f, m.titleRect.top + 1.f, m.titleRect.right, m.titleRect.bottom), 11.f, p.faint,
                   DWRITE_FONT_WEIGHT_SEMI_BOLD);
        }
        hits.push_back({m.titleRect, L"box:title"});
    }

    if (!IsEdgeDrawerMode(content.collapseMode)) {
        const bool pinned = content.collapseMode == BoxCollapseMode::None;
        if (pinned)
            c.Fill(D2D1::RectF(m.pinRect.left + 1.f, m.pinRect.top + 1.f, m.pinRect.right - 1.f, m.pinRect.bottom - 1.f), 6.f, p.face);
        c.Glyph(pinned ? L"\uE718" : L"\uE840", m.pinRect, 11.5f, pinned ? p.blue : p.sub);
        hits.push_back({m.pinRect, L"box:pin"});
    }

    c.Glyph(L"\uE712", m.menuRect, 12.f, p.sub);
    hits.push_back({m.menuRect, L"box:menu"});
}

void PaintFileBoxMissing(Canvas& c, const WidgetPal& p, const FileBoxGridMetrics& m, float viewMidY)
{
    c.Glyph(L"\uE7BA", D2D1::RectF(m.contentRect.left, viewMidY - 34.f, m.contentRect.right, viewMidY - 6.f), 22.f, p.orange);
    c.Text(Tr(L"Folder not found"), D2D1::RectF(m.contentRect.left, viewMidY - 4.f, m.contentRect.right, viewMidY + 14.f), 12.f, p.text,
           DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    c.Text(Tr(L"Right-click to choose a folder"), D2D1::RectF(m.contentRect.left, viewMidY + 14.f, m.contentRect.right, viewMidY + 32.f), 10.5f, p.sub,
           DWRITE_FONT_WEIGHT_NORMAL, 1);
}

void PaintFileBoxEmpty(Canvas& c, const WidgetContent& content, const WidgetPal& p, const FileBoxGridMetrics& m, float viewMidY)
{
    const float contentH = m.contentRect.bottom - m.contentRect.top;
    const bool showHint = content.managed && contentH >= 88.f;
    const float yShift = showHint ? -12.f : 0.f;
    c.Glyph(L"\uE8B7", D2D1::RectF(m.contentRect.left, viewMidY - 28.f + yShift, m.contentRect.right, viewMidY + yShift), 22.f, p.sub);
    c.Text(Tr(L"Drop files here"), D2D1::RectF(m.contentRect.left, viewMidY + 2.f + yShift, m.contentRect.right, viewMidY + 22.f + yShift), 11.5f, p.sub,
           DWRITE_FONT_WEIGHT_NORMAL, 1);
    if (showHint) {
        c.Text(Tr(L"Stored in Atrium Boxes; returns to Desktop on exit or removal"),
               D2D1::RectF(m.contentRect.left + 4.f, viewMidY + 22.f + yShift, m.contentRect.right - 4.f, m.contentRect.bottom - 2.f), 9.5f, p.faint,
               DWRITE_FONT_WEIGHT_NORMAL, 1, true);
    }
}

void PaintFileBoxItems(Canvas& c, const WidgetContent& content, const WidgetPal& p, const FileBoxGridMetrics& m, float bodyAlpha, std::vector<WidgetHit>& hits)
{
    const float scroll = std::clamp(content.scroll, 0.f, m.scrollMax);
    for (size_t i = 0; i < content.boxItems.size(); ++i) {
        const D2D1_RECT_F r = FileBoxItemRect(m, i, scroll);
        if (r.bottom <= m.contentRect.top || r.top >= m.contentRect.bottom)
            continue;
        if (int(i) == content.boxHoverItem)
            c.Fill(D2D1::RectF(r.left + 2.f, r.top + 2.f, r.right - 2.f, r.bottom - 2.f), 10.f, p.face);

        const BoxVisualItem& it = content.boxItems[i];
        const float iconX = (r.left + r.right - kBoxIconDip) * 0.5f;
        const float iconY = r.top + 6.f;
        const D2D1_RECT_F iconRect = D2D1::RectF(iconX, iconY, iconX + kBoxIconDip, iconY + kBoxIconDip);
        if (it.icon && !it.icon->Empty())
            c.Image(it.iconKey, *it.icon, iconRect);
        else
            c.Glyph(it.isDir ? L"\uE8B7" : L"\uE8A5", iconRect, 24.f, it.isDir ? p.blue : p.sub);

        const D2D1_RECT_F textRect = D2D1::RectF(r.left + 3.f, iconY + kBoxIconDip + 3.f, r.right - 3.f, r.bottom - 2.f);
        c.Text(it.displayName, textRect, 11.f, p.text, DWRITE_FONT_WEIGHT_NORMAL, 1, true);

        if (bodyAlpha > 0.7f) {
            const D2D1_RECT_F clipped{
                std::max(r.left, m.contentRect.left),
                std::max(r.top, m.contentRect.top),
                std::min(r.right, m.contentRect.right),
                std::min(r.bottom, m.contentRect.bottom),
            };
            if (clipped.right > clipped.left && clipped.bottom > clipped.top)
                hits.push_back({clipped, L"file:" + std::to_wstring(i)});
        }
    }
}

void PaintVerticalDrawerContent(Canvas& c, WidgetSize size, WidgetMaterial material, const WidgetContent& content, const WidgetWorld& world, float visW,
                                float visH, std::vector<WidgetHit>& hits)
{
    const float faceAlpha = std::clamp((visW - 56.f) / 64.f, 0.f, 1.f);
    const float fullW = WidgetWidth(size);
    const float slideDx = (content.collapseMode == BoxCollapseMode::EdgeLeft) ? (visW - fullW) : 0.f;
    if (faceAlpha > 0.01f) {
        c.BeginGroup(faceAlpha, 1.f, 0.f, 0.f, slideDx, 0.f);
        PaintFileBoxSized(c, size, material, content, world, fullW, visH, hits);
        c.EndGroup();
        if (faceAlpha < 0.8f) {
            hits.clear();
        } else if (slideDx != 0.f) {
            for (WidgetHit& h : hits) {
                h.rect.left += slideDx;
                h.rect.right += slideDx;
            }
        }
    } else {
        hits.clear();
        if (material == WidgetMaterial::Color)
            c.Fill(D2D1::RectF(0, 0, visW, visH), 0, D2D1::ColorF(0xFFFFFF, 1.f));
        else if (material == WidgetMaterial::Dusk)
            c.Fill(D2D1::RectF(0, 0, visW, visH), 0, D2D1::ColorF(0x000000, 0.22f));
    }
    if (faceAlpha < 0.99f) {
        const float barW = 4.f;
        const float barH = std::min(44.f, std::max(16.f, visH * 0.28f));
        const float bx = (visW - barW) * 0.5f;
        const float by = (visH - barH) * 0.5f;
        const D2D1_COLOR_F pillColor =
            material == WidgetMaterial::Color ? D2D1::ColorF(0x1D1D1F, (1.f - faceAlpha) * 0.42f) : WidgetAlpha(c.theme.subtext, (1.f - faceAlpha) * 0.42f);
        c.Fill(D2D1::RectF(bx, by, bx + barW, by + barH), 2.f, pillColor);
    }
}

} // namespace

void PaintFileBoxFace(Canvas& c, WidgetSize size, const WidgetContent& content, const WidgetPal& p, float fw, float fh, std::vector<WidgetHit>& hits)
{
    (void)size;
    const bool showPin = !IsEdgeDrawerMode(content.collapseMode);
    const FileBoxGridMetrics m = ComputeFileBoxGrid(fw, fh, content.boxItems.size(), showPin, content.boxDragOver);

    PaintBoxHeader(c, content, p, m, hits);

    const float bodyAlpha = std::clamp((fh - kBoxHeaderHeight - 6.f) / 42.f, 0.f, 1.f);
    if (bodyAlpha > 0.01f) {
        c.BeginGroup(bodyAlpha, 1.f, 0.f, 0.f);
        c.Line(kBoxPadX, m.headerRect.bottom, fw - kBoxPadX, m.headerRect.bottom, WidgetAlpha(p.text, 0.10f), 1.f);
        c.Clip(m.contentRect);

        const float viewMidY = (m.contentRect.top + m.contentRect.bottom) * 0.5f;
        if (content.boxMissing)
            PaintFileBoxMissing(c, p, m, viewMidY);
        else if (content.boxLoaded && content.boxItems.empty())
            PaintFileBoxEmpty(c, content, p, m, viewMidY);
        else
            PaintFileBoxItems(c, content, p, m, bodyAlpha, hits);
        c.Unclip();

        if (m.scrollMax > 0.5f && content.boxScrollAlpha > 0.01f) {
            const D2D1_RECT_F sb = FileBoxScrollBarRect(m, fw, std::clamp(content.scroll, 0.f, m.scrollMax));
            c.Fill(sb, 0.5f, WidgetAlpha(p.sub, content.boxScrollAlpha));
        }
        c.EndGroup();
    }

    if (content.boxDragOver) {
        const float outerRadius = std::min(kBoxRadiusDip, std::min(fw, fh) * 0.5f);
        c.Stroke(D2D1::RectF(1.f, 1.f, std::max(2.f, fw - 1.f), std::max(2.f, fh - 1.f)), std::max(1.f, outerRadius - 1.f), p.blue, 2.f);
        if (fh > kBoxHeaderHeight + 30.f) {
            const D2D1_RECT_F bar = D2D1::RectF(kBoxPadX, fh - kBoxFooterPromptH - 2.f, fw - kBoxPadX, fh - 4.f);
            c.Fill(bar, 7.f, WidgetAlpha(p.blue, 0.16f));
            c.Text(content.boxDragCopy ? Tr(L"Drop to copy here") : Tr(L"Drop to move here"), bar, 11.f, p.blue, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
        }
    }
}

void DesktopWidgets::PaintEdgeDrawer(Widget& w, Canvas& c, D2D1_RECT_F bounds)
{
    if (!w.drawerHostMode || w.lastDrawerOpacity <= 0.01f) {
        w.hits.clear();
        return;
    }
    const D2D1_RECT_F vis = (w.lastVisibleDip.right > w.lastVisibleDip.left && w.lastVisibleDip.bottom > w.lastVisibleDip.top) ? w.lastVisibleDip : bounds;
    const float visW = vis.right - vis.left, visH = vis.bottom - vis.top;
    const float radius = std::min(w.lastCornerRadius, std::min(visW, visH) * 0.5f);
    c.Clip(vis);
    c.BeginGroup(std::clamp(w.lastDrawerOpacity, 0.f, 1.f), 1.f, 0.f, 0.f, vis.left, vis.top);
    if (c.panel && material_ != WidgetMaterial::Color)
        c.Fill(D2D1::RectF(0, 0, visW, visH), 0, c.theme.panel);
    GetLocalTime(&world_.now);
    if (IsVerticalEdgeDrawer(w.content.collapseMode))
        PaintVerticalDrawerContent(c, w.size, material_, w.content, world_, visW, visH, w.hits);
    else
        PaintFileBoxSized(c, w.size, material_, w.content, world_, visW, visH, w.hits);
    c.EndGroup();
    for (WidgetHit& h : w.hits) {
        h.rect.left += vis.left;
        h.rect.right += vis.left;
        h.rect.top += vis.top;
        h.rect.bottom += vis.top;
    }
    c.Unclip();
    c.MaskRounded(vis, radius);
    if (material_ == WidgetMaterial::Color && w.lastDrawerOpacity > 0.15f)
        PaintShadow(c, vis, radius);
    if (w.content.editing)
        PlaceImeWindow(w);
}

} // namespace atrium
