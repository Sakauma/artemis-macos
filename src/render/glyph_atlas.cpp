#include "render/glyph_atlas.h"
// Single TU instantiating the stb_truetype implementation: glyph_atlas is
// compiled for every target (the cache itself is GL-free and regression-
// tested without a context), so the rasterizer follows it here.
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb/stb_truetype.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace artc {

namespace {

// Exact lookup table for `byte / 255.f` so compositing math is bit-exact
// against the reference float division while avoiding repeated divisions.
const std::array<float, 256> kByteToFloat = [] {
    std::array<float, 256> lut{};
    for (int i = 0; i < 256; ++i)
        lut[static_cast<size_t>(i)] = static_cast<float>(i) / 255.f;
    return lut;
}();

bool TryFitCell(const GlyphAtlas::Page &page, int cw, int ch, int *out_x,
                int *out_y, bool *out_wrapped) {
    int cx = page.cursor_x;
    int cy = page.cursor_y;
    bool wrapped = false;
    if (cx + cw + 1 > GlyphAtlas::Page::kWidth) {
        cx = 1;
        cy += page.row_h + 2;
        wrapped = true;
    }
    if (cy + ch + 1 > GlyphAtlas::Page::kHeight) return false;
    *out_x = cx;
    *out_y = cy;
    *out_wrapped = wrapped;
    return true;
}

} // namespace

GlyphAtlas::GlyphAtlas(size_t max_pages)
    : max_pages_(std::clamp<size_t>(max_pages, 1, kMaxSupportedPages)) {
    pages_.reserve(max_pages_);
}

void GlyphAtlas::Invalidate() {
    cache_.clear();
    pages_.clear();
    active_page_ = 0;
}

void GlyphAtlas::ClearDirty(size_t page) {
    if (page >= pages_.size()) return;
    auto &p = pages_[page];
    p.dirty_x0 = Page::kWidth;
    p.dirty_y0 = Page::kHeight;
    p.dirty_x1 = 0;
    p.dirty_y1 = 0;
}

void GlyphAtlas::TouchPage(size_t page) {
    if (page < pages_.size())
        pages_[page].last_used = ++use_clock_;
}

void GlyphAtlas::NewPage() {
    pages_.emplace_back();
    pages_.back().pixels.assign(
        static_cast<size_t>(Page::kWidth) * Page::kHeight * 4, 0);
}

void GlyphAtlas::RecyclePage(size_t victim) {
    for (auto it = cache_.begin(); it != cache_.end();) {
        if (it->second.page == victim)
            it = cache_.erase(it);
        else
            ++it;
    }
    Page &p = pages_[victim];
    std::memset(p.pixels.data(), 0, p.pixels.size());
    p.cursor_x = 1;
    p.cursor_y = 1;
    p.row_h = 0;
    // Mark the entire page dirty so the GL uploader clears stale pixels via
    // its zero-copy full-width glTexSubImage2D path without recreating the
    // texture object or disturbing other pages.
    p.dirty_x0 = 0;
    p.dirty_y0 = 0;
    p.dirty_x1 = Page::kWidth;
    p.dirty_y1 = Page::kHeight;
    active_page_ = victim;
    ++page_evictions_;
}

// Bit-exact 8-bit antialiased grayscale disk dilation:
//   border[y, x] = max_{ox^2 + oy^2 <= R^2} cov[y + oy, x + ox]
// where cov holds the raw (gw x gh) glyph bitmap positioned at (R, R) inside
// the (bw x bh) = (gw + 2R) x (gh + 2R) output grid.
//
// For each non-empty glyph row, we compute 1D horizontal maxes H(x; r) for
// r = 0..R via exact radius chaining:
//   H(x; 1) = max(H(x-1; 0), H(x; 0), H(x+1; 0))
//   H(x; r) = max(H(x-1; r-1), H(x+1; r-1))   for r >= 2
// then scatter H(x; rx(|oy|)) symmetrically into output rows (ry - d) and
// (ry + d) using exact integer half-chords rx(d) = max{rx : rx^2 + d^2 <= R^2}.
// All inner loops are branchless, L1-resident, and auto-vectorizable while
// producing byte-for-byte identical results to the reference nested loops.
void GlyphAtlas::ComputeDiskBorder(int gw, int gh, int R) {
    const int bw = gw + 2 * R;
    const int bh = gh + 2 * R;
    border_scratch_.assign(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0);

    rx_scratch_.resize(static_cast<size_t>(R) + 1);
    int rad_limit = R;
    const int r2 = R * R;
    for (int d = 0; d <= R; ++d) {
        while (rad_limit > 0 && rad_limit * rad_limit + d * d > r2) --rad_limit;
        rx_scratch_[static_cast<size_t>(d)] = rad_limit;
    }

    const size_t h_stride = static_cast<size_t>(bw) + 2;
    const size_t h_total = (static_cast<size_t>(R) + 1) * h_stride;
    if (h_scratch_.size() < h_total) h_scratch_.resize(h_total, 0);
    auto h_row = [&](int r) -> uint8_t * {
        return h_scratch_.data() + static_cast<size_t>(r) * h_stride;
    };

    for (int gy = 0; gy < gh; ++gy) {
        const uint8_t *cov_row = cov_scratch_.data() + static_cast<size_t>(gy) * gw;
        int nz_gx0 = 0;
        while (nz_gx0 < gw && cov_row[nz_gx0] == 0) ++nz_gx0;
        if (nz_gx0 == gw) continue; // skip completely transparent rows
        int nz_gx1 = gw - 1;
        while (nz_gx1 > nz_gx0 && cov_row[nz_gx1] == 0) --nz_gx1;

        const int nz_min = R + nz_gx0;
        const int nz_max = R + nz_gx1;
        const int span_lo = nz_min - R; // == nz_gx0 >= 0
        const int span_hi = nz_max + R; // == nz_gx1 + 2*R <= bw - 1

        // h_row(r) is 1-indexed so index (x + 1) corresponds to border column x,
        // with guard zeros at [span_lo] and [span_hi + 2].
        uint8_t *h0 = h_row(0);
        std::memset(h0 + span_lo, 0, static_cast<size_t>(R) + 1);
        std::memcpy(h0 + nz_min + 1, cov_row + nz_gx0,
                    static_cast<size_t>(nz_gx1 - nz_gx0) + 1);
        std::memset(h0 + nz_max + 2, 0, static_cast<size_t>(R) + 1);

        // r = 1: 3-tap horizontal max
        {
            uint8_t *h1 = h_row(1);
            h1[span_lo] = 0;
            h1[span_hi + 2] = 0;
            for (int i = span_lo + 1; i <= span_hi + 1; ++i)
                h1[i] = std::max(h0[i - 1], std::max(h0[i], h0[i + 1]));
        }
        // r = 2..R: 2-tap overlap chaining covers [x-r, x+r] exactly
        for (int r = 2; r <= R; ++r) {
            const uint8_t *prev = h_row(r - 1);
            uint8_t *cur = h_row(r);
            cur[span_lo] = 0;
            cur[span_hi + 2] = 0;
            for (int i = span_lo + 1; i <= span_hi + 1; ++i)
                cur[i] = std::max(prev[i - 1], prev[i + 1]);
        }

        const int ry = R + gy;
        // oy = 0 (rx = R)
        {
            const uint8_t *src = h_row(R) + 1;
            uint8_t *dst = border_scratch_.data() + static_cast<size_t>(ry) * bw;
            for (int x = span_lo; x <= span_hi; ++x)
                dst[x] = std::max(dst[x], src[x]);
        }
        // oy = -d and +d share the exact same half-chord rx(d)
        for (int d = 1; d <= R; ++d) {
            const int rad = rx_scratch_[static_cast<size_t>(d)];
            const int x0 = nz_min - rad;
            const int x1 = nz_max + rad;
            const uint8_t *src = h_row(rad) + 1;
            uint8_t *dst_up =
                border_scratch_.data() + static_cast<size_t>(ry - d) * bw;
            uint8_t *dst_dn =
                border_scratch_.data() + static_cast<size_t>(ry + d) * bw;
            for (int x = x0; x <= x1; ++x) {
                const uint8_t v = src[x];
                dst_up[x] = std::max(dst_up[x], v);
                dst_dn[x] = std::max(dst_dn[x], v);
            }
        }
    }
}

const GlyphAtlas::Entry *GlyphAtlas::Lookup(const stbtt_fontinfo *info,
                                             const Key &key,
                                             uint64_t pinned_pages_mask) {
    const auto cached = cache_.find(key);
    if (cached != cache_.end()) {
        ++hits_;
        const size_t page_idx = cached->second.page;
        if (page_idx < pages_.size())
            pages_[page_idx].last_used = ++use_clock_;
        return &cached->second;
    }
    ++misses_;

    // Query glyph bitmap bounds first (no heap allocation) so oversized cells
    // fail early and empty glyphs skip rasterization completely.
    int gw = 0, gh = 0, xoff = 0, yoff = 0;
    if (info && std::isfinite(key.scale) && key.scale > 0.0f) {
        int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
        stbtt_GetGlyphBitmapBox(info, key.glyph, key.scale, key.scale,
                                &ix0, &iy0, &ix1, &iy1);
        gw = ix1 - ix0;
        gh = iy1 - iy0;
        xoff = ix0;
        yoff = iy0;
    }
    if (gw < 0 || gh < 0) return nullptr;

    // A shadow adds padding down-right; the glyph itself stays at (outline,
    // outline), so with shadow == 0 the cell is byte-identical to before.
    const int outline = key.outline > 0 ? key.outline : 0;
    const int shadow_pad = key.shadow > 0 ? key.shadow : 0;
    const int cw = gw + 2 * outline + shadow_pad;
    const int ch = gh + 2 * outline + shadow_pad;
    if (cw + 2 > Page::kWidth || ch + 2 > Page::kHeight)
        return nullptr; // legacy degenerate-width failure

    // ---- pack into active_page_ → new page → coldest unpinned LRU page →
    // full reset fallback when every page is pinned ----
    if (pages_.empty()) {
        NewPage();
        active_page_ = 0;
    }
    int px = 1, py = 1;
    bool wrapped = false;
    if (!TryFitCell(pages_[active_page_], cw, ch, &px, &py, &wrapped)) {
        if (pages_.size() < max_pages_) {
            NewPage();
            active_page_ = pages_.size() - 1;
            px = 1;
            py = 1;
            wrapped = false;
        } else {
            size_t victim = pages_.size();
            uint64_t oldest_use = std::numeric_limits<uint64_t>::max();
            for (size_t i = 0; i < pages_.size(); ++i) {
                if ((pinned_pages_mask & PageBit(i)) != 0) continue;
                if (victim == pages_.size() || pages_[i].last_used < oldest_use) {
                    victim = i;
                    oldest_use = pages_[i].last_used;
                }
            }
            if (victim < pages_.size()) {
                RecyclePage(victim);
            } else {
                // All pages are pinned by active layers/current SetText: fall
                // back to the existing full-reset contract.
                Invalidate();
                reset_ = true;
                ++full_resets_;
                NewPage();
                active_page_ = 0;
            }
            px = 1;
            py = 1;
            wrapped = false;
        }
    }

    Page &page = pages_[active_page_];
    if (wrapped) {
        page.cursor_x = 1;
        page.cursor_y = py;
        page.row_h = 0;
    }

    // ---- rasterize + bit-exact composite directly into the zeroed page slot ----
    if (gw > 0 && gh > 0) {
        cov_scratch_.assign(static_cast<size_t>(gw) * static_cast<size_t>(gh), 0);
        stbtt_MakeGlyphBitmap(info, cov_scratch_.data(), gw, gh, gw,
                              key.scale, key.scale, key.glyph);

        const int bw = gw + 2 * outline;
        const int bh = gh + 2 * outline;
        if (outline > 0)
            ComputeDiskBorder(gw, gh, outline);

        const uint8_t solid_fill[4] = {
            static_cast<uint8_t>((key.color >> 16) & 255),
            static_cast<uint8_t>((key.color >> 8) & 255),
            static_cast<uint8_t>(key.color & 255),
            255,
        };
        const uint8_t solid_out[4] = {
            static_cast<uint8_t>((key.outline_color >> 16) & 255),
            static_cast<uint8_t>((key.outline_color >> 8) & 255),
            static_cast<uint8_t>(key.outline_color & 255),
            255,
        };
        const float fill_rgb[3] = {
            static_cast<float>(solid_fill[0]),
            static_cast<float>(solid_fill[1]),
            static_cast<float>(solid_fill[2]),
        };
        const float out_rgb[3] = {
            static_cast<float>(solid_out[0]),
            static_cast<float>(solid_out[1]),
            static_cast<float>(solid_out[2]),
        };

        if (shadow_pad > 0) {
            const float sh_rgb[3] = {
                static_cast<float>((key.shadow_color >> 16) & 255),
                static_cast<float>((key.shadow_color >> 8) & 255),
                static_cast<float>(key.shadow_color & 255),
            };
            for (int y = 0; y < ch; ++y) {
                const uint8_t *cov_row =
                    (y >= outline && y < outline + gh)
                        ? (cov_scratch_.data() + static_cast<size_t>(y - outline) * gw)
                        : nullptr;
                const uint8_t *border_row =
                    (outline > 0 && y < bh)
                        ? (border_scratch_.data() + static_cast<size_t>(y) * bw)
                        : nullptr;
                const uint8_t *sh_row =
                    (y >= outline + shadow_pad && y < outline + shadow_pad + gh)
                        ? (cov_scratch_.data() +
                           static_cast<size_t>(y - outline - shadow_pad) * gw)
                        : nullptr;
                if (!cov_row && !border_row && !sh_row) continue;

                uint8_t *dst_row =
                    page.pixels.data() +
                    (static_cast<size_t>(py + y) * Page::kWidth + px) * 4;
                for (int x = 0; x < cw; ++x) {
                    const uint8_t cov_b =
                        (cov_row && x >= outline && x < outline + gw)
                            ? cov_row[x - outline]
                            : 0;
                    const uint8_t border_b =
                        (border_row && x < bw) ? border_row[x] : 0;
                    const uint8_t sh_b =
                        (sh_row && x >= outline + shadow_pad &&
                         x < outline + shadow_pad + gw)
                            ? sh_row[x - outline - shadow_pad]
                            : 0;
                    if ((cov_b | border_b | sh_b) == 0) continue;

                    uint8_t *dst = dst_row + static_cast<size_t>(x) * 4;
                    if (cov_b == 255) {
                        std::memcpy(dst, solid_fill, 4);
                        continue;
                    }
                    if (cov_b == 0 && border_b == 255) {
                        std::memcpy(dst, solid_out, 4);
                        continue;
                    }

                    const float fill = kByteToFloat[cov_b];
                    const float edge = kByteToFloat[border_b] * (1.0f - fill);
                    float alpha = fill + edge;
                    if (sh_b > 0) {
                        const float sh = kByteToFloat[sh_b];
                        const float out_a = alpha + sh * (1.0f - alpha);
                        for (int c = 0; c < 3; ++c) {
                            const float own =
                                alpha > 0
                                    ? (fill_rgb[c] * fill + out_rgb[c] * edge) / alpha
                                    : 0.0f;
                            const float over = sh_rgb[c] * sh * (1.0f - alpha);
                            dst[c] = out_a > 0
                                         ? static_cast<uint8_t>(
                                               std::lround((own * alpha + over) / out_a))
                                         : 0;
                        }
                        alpha = out_a;
                    } else {
                        for (int c = 0; c < 3; ++c) {
                            dst[c] = static_cast<uint8_t>(
                                (fill_rgb[c] * fill + out_rgb[c] * edge) / alpha);
                        }
                    }
                    dst[3] = static_cast<uint8_t>(std::lround(alpha * 255));
                }
            }
        } else {
            for (int y = 0; y < ch; ++y) {
                const uint8_t *cov_row =
                    (y >= outline && y < outline + gh)
                        ? (cov_scratch_.data() + static_cast<size_t>(y - outline) * gw)
                        : nullptr;
                const uint8_t *border_row =
                    (outline > 0 && y < bh)
                        ? (border_scratch_.data() + static_cast<size_t>(y) * bw)
                        : nullptr;
                if (!cov_row && !border_row) continue;

                uint8_t *dst_row =
                    page.pixels.data() +
                    (static_cast<size_t>(py + y) * Page::kWidth + px) * 4;
                for (int x = 0; x < cw; ++x) {
                    const uint8_t cov_b =
                        (cov_row && x >= outline && x < outline + gw)
                            ? cov_row[x - outline]
                            : 0;
                    const uint8_t border_b =
                        (border_row && x < bw) ? border_row[x] : 0;
                    if ((cov_b | border_b) == 0) continue;

                    uint8_t *dst = dst_row + static_cast<size_t>(x) * 4;
                    if (cov_b == 255) {
                        std::memcpy(dst, solid_fill, 4);
                        continue;
                    }
                    if (cov_b == 0 && border_b == 255) {
                        std::memcpy(dst, solid_out, 4);
                        continue;
                    }

                    const float fill = kByteToFloat[cov_b];
                    const float edge = kByteToFloat[border_b] * (1.0f - fill);
                    const float alpha = fill + edge;
                    for (int c = 0; c < 3; ++c) {
                        dst[c] = static_cast<uint8_t>(
                            (fill_rgb[c] * fill + out_rgb[c] * edge) / alpha);
                    }
                    dst[3] = static_cast<uint8_t>(std::lround(alpha * 255));
                }
            }
        }
    }

    page.cursor_x = px + cw + 2;
    page.row_h = std::max(page.row_h, ch);
    page.dirty_x0 = std::min(page.dirty_x0, px);
    page.dirty_y0 = std::min(page.dirty_y0, py);
    page.dirty_x1 = std::max(page.dirty_x1, px + cw);
    page.dirty_y1 = std::max(page.dirty_y1, py + ch);
    ++page.generation;
    page.last_used = ++use_clock_;

    Entry e;
    e.page = active_page_;
    e.u0 = float(px) / Page::kWidth;
    e.u1 = float(px + cw) / Page::kWidth;
    e.v0 = float(py) / Page::kHeight;
    e.v1 = float(py + ch) / Page::kHeight;
    e.w = cw;
    e.h = ch;
    e.xoff = xoff;
    e.yoff = yoff;
    return &cache_.emplace(key, e).first->second;
}

} // namespace artc
