#include "render/glyph_atlas.h"
// Single TU instantiating the stb_truetype implementation: glyph_atlas is
// compiled for every target (the cache itself is GL-free and regression-
// tested without a context), so the rasterizer follows it here.
#define STB_TRUETYPE_IMPLEMENTATION
#include "render/stb_truetype.h"

#include <algorithm>
#include <cmath>

namespace artc {

void GlyphAtlas::Invalidate() {
    cache_.clear();
    pages_.clear();
}

void GlyphAtlas::ClearDirty(size_t page) {
    if (page >= pages_.size()) return;
    auto &p = pages_[page];
    p.dirty_x0 = Page::kWidth;
    p.dirty_y0 = Page::kHeight;
    p.dirty_x1 = 0;
    p.dirty_y1 = 0;
}

void GlyphAtlas::NewPage() {
    pages_.emplace_back();
    pages_.back().pixels.assign(
        static_cast<size_t>(Page::kWidth) * Page::kHeight * 4, 0);
}

const GlyphAtlas::Entry *GlyphAtlas::Lookup(const stbtt_fontinfo *info,
                                             const Key &key) {
    const auto cached = cache_.find(key);
    if (cached != cache_.end()) {
        ++hits_;
        return &cached->second;
    }
    ++misses_;

    // ---- rasterize + composite (behavior-identical to the former per-SetText
    // cell build; each glyph occupies its own padded cell so overlapping
    // outlines and kerning never reveal neighbouring letters) ----
    int gw = 0, gh = 0, xoff = 0, yoff = 0;
    uint8_t *bmp = stbtt_GetGlyphBitmap(info, key.scale, key.scale, key.glyph,
                                        &gw, &gh, &xoff, &yoff);
    // A shadow adds padding down-right; the glyph itself stays at (outline,
    // outline), so with shadow == 0 the cell is byte-identical to before.
    const int shadow_pad = key.shadow > 0 ? key.shadow : 0;
    const int cw = gw + 2 * key.outline + shadow_pad;
    const int ch = gh + 2 * key.outline + shadow_pad;
    if (cw + 2 > Page::kWidth || ch + 2 > Page::kHeight) {
        stbtt_FreeBitmap(bmp, nullptr);
        return nullptr; // legacy degenerate-width failure
    }
    std::vector<uint8_t> cov(static_cast<size_t>(cw) * ch, 0),
        pixels(cov.size() * 4, 0);
    if (bmp)
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x)
                cov[static_cast<size_t>(y + key.outline) * cw + x + key.outline] =
                    bmp[y * gw + x];
    stbtt_FreeBitmap(bmp, nullptr);
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            const size_t off = static_cast<size_t>(y) * cw + x;
            const float fill = cov[off] / 255.f;
            uint8_t border = 0;
            if (key.outline)
                for (int oy = -key.outline; oy <= key.outline; ++oy)
                    for (int ox = -key.outline; ox <= key.outline; ++ox) {
                        const int xx = x + ox, yy = y + oy;
                        if (xx >= 0 && xx < cw && yy >= 0 && yy < ch &&
                            ox * ox + oy * oy <= key.outline * key.outline)
                            border = std::max(border,
                                              cov[static_cast<size_t>(yy) * cw + xx]);
                    }
            const float edge = border / 255.f * (1 - fill);
            float alpha = fill + edge;
            // Shadow sits *under* the glyph: composite the existing fill/outline
            // result over the shifted coverage.
            float sh = 0;
            if (shadow_pad > 0) {
                const int sx = x - shadow_pad, sy = y - shadow_pad;
                if (sx >= 0 && sx < cw && sy >= 0 && sy < ch)
                    sh = cov[static_cast<size_t>(sy) * cw + sx] / 255.f;
            }
            if (alpha <= 0 && sh <= 0) continue;
            if (sh > 0) {
                const float out_a = alpha + sh * (1 - alpha);
                for (int c = 0; c < 3; ++c) {
                    const int shift = (2 - c) * 8;
                    const float own = alpha > 0
                        ? (((key.color >> shift) & 255) * fill +
                           ((key.outline_color >> shift) & 255) * edge) / alpha
                        : 0.0f;
                    const float over = ((key.shadow_color >> shift) & 255) * sh * (1 - alpha);
                    pixels[off * 4 + c] = out_a > 0
                        ? static_cast<uint8_t>(std::lround((own * alpha + over) / out_a))
                        : 0;
                }
                alpha = out_a;
            } else {
                for (int c = 0; c < 3; ++c) {
                    const int shift = (2 - c) * 8;
                    pixels[off * 4 + c] = static_cast<uint8_t>(
                        (((key.color >> shift) & 255) * fill +
                         ((key.outline_color >> shift) & 255) * edge) /
                        alpha);
                }
            }
            pixels[off * 4 + 3] = static_cast<uint8_t>(std::lround(alpha * 255));
        }

    // ---- pack into the last page (row wrap → next page → watermark eviction)
    if (pages_.empty()) NewPage();
    if (pages_.back().cursor_x + cw + 1 > Page::kWidth) { // wrap to a new row
        pages_.back().cursor_x = 1;
        pages_.back().cursor_y += pages_.back().row_h + 2;
        pages_.back().row_h = 0;
    }
    if (pages_.back().cursor_y + ch + 1 > Page::kHeight) { // page full
        if (pages_.size() >= kMaxPages) {
            Invalidate(); // watermark: drop everything, rebuild from here
            reset_ = true;
            NewPage();
        } else {
            NewPage();
        }
    }
    Page &page = pages_.back();
    const int x = page.cursor_x, y = page.cursor_y;
    for (int row = 0; row < ch; ++row)
        std::copy_n(pixels.data() + static_cast<size_t>(row) * cw * 4,
                    static_cast<size_t>(cw) * 4,
                    page.pixels.data() +
                        (static_cast<size_t>(y + row) * Page::kWidth + x) * 4);
    page.cursor_x = x + cw + 2;
    page.row_h = std::max(page.row_h, ch);
    page.dirty_x0 = std::min(page.dirty_x0, x);
    page.dirty_y0 = std::min(page.dirty_y0, y);
    page.dirty_x1 = std::max(page.dirty_x1, x + cw);
    page.dirty_y1 = std::max(page.dirty_y1, y + ch);
    ++page.generation;

    Entry e;
    e.page = pages_.size() - 1;
    e.u0 = float(x) / Page::kWidth;
    e.u1 = float(x + cw) / Page::kWidth;
    e.v0 = float(y) / Page::kHeight;
    e.v1 = float(y + ch) / Page::kHeight;
    e.w = cw;
    e.h = ch;
    e.xoff = xoff;
    e.yoff = yoff;
    return &cache_.emplace(key, e).first->second;
}

} // namespace artc
