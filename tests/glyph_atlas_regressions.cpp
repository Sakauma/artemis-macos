// glyph_atlas_regressions.cpp — persistent glyph raster cache behavior.
//
// Uses the synthetic rectangle-glyph font fixture (tests/data/rectangle.ttf,
// see generate_font.py): 'A' is a solid 600×700 box, so coverage and pixel
// placement are exactly predictable. No commercial font data.

#include "render/glyph_atlas.h"
#include "stb/stb_truetype.h"

#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifndef ARTC_TEST_DATA
#define ARTC_TEST_DATA "data"
#endif

namespace {
int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}
} // namespace

int main() {
    std::ifstream file(std::string(ARTC_TEST_DATA) + "/rectangle.ttf",
                       std::ios::binary);
    Check(bool(file), "open synthetic font");
    if (!file) return 1;
    std::vector<unsigned char> font{std::istreambuf_iterator<char>(file), {}};

    stbtt_fontinfo info;
    const int offset = stbtt_GetFontOffsetForIndex(font.data(), 0);
    Check(offset >= 0, "font offset");
    if (offset < 0 || !stbtt_InitFont(&info, font.data(), offset)) {
        std::cerr << "FAIL: stbtt_InitFont\n";
        return 1;
    }
    const int glyph_a = stbtt_FindGlyphIndex(&info, 'A');
    Check(glyph_a > 0, "glyph index for 'A'");

    // Key.scale is the stbtt font-unit → pixel scale (what SetText gets from
    // stbtt_ScaleForMappingEmToPixels), not the point size.
    const float s32 = stbtt_ScaleForMappingEmToPixels(&info, 32.0f);
    const float s48 = stbtt_ScaleForMappingEmToPixels(&info, 48.0f);

    artc::GlyphAtlas atlas;

    // ---- miss then hit: the same key resolves the same entry, no re-raster ----
    const size_t m0 = atlas.Misses(), h0 = atlas.Hits();
    const artc::GlyphAtlas::Entry *e1 =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0});
    Check(e1 != nullptr, "first lookup places a cell");
    if (!e1) return 1;
    Check(atlas.Misses() == m0 + 1, "first lookup is a miss");
    const artc::GlyphAtlas::Entry *e1b =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0});
    Check(e1b == e1, "repeat lookup returns the same entry");
    Check(atlas.Hits() == h0 + 1, "repeat lookup is a hit");
    Check(atlas.Misses() == m0 + 1, "repeat lookup adds no miss");
    Check(e1->w > 0 && e1->h > 0, "'A' cell has extent");

    // ---- the cell actually contains coverage: solid rectangle → an opaque
    // pixel near the cell interior ----
    {
        const auto &page = atlas.Pages()[e1->page];
        const int px = static_cast<int>(e1->u0 * artc::GlyphAtlas::Page::kWidth);
        const int py = static_cast<int>(e1->v0 * artc::GlyphAtlas::Page::kHeight);
        size_t opaque = 0;
        for (int y = 0; y < e1->h; ++y)
            for (int x = 0; x < e1->w; ++x) {
                const size_t off =
                    (static_cast<size_t>(py + y) * artc::GlyphAtlas::Page::kWidth +
                     px + x) * 4;
                if (page.pixels[off + 3] > 250) ++opaque;
            }
        Check(opaque > 0, "cell pixels carry coverage");
    }

    // ---- style variations are distinct cache keys ----
    const artc::GlyphAtlas::Entry *outline =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/2, 0xffffff, 0x000000});
    Check(outline != nullptr && outline != e1, "outline variant is a new cell");
    Check(outline->w == e1->w + 4 && outline->h == e1->h + 4,
          "outline padding widens the cell");
    const artc::GlyphAtlas::Entry *bigger =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s48, /*outline*/0, 0xffffff, 0});
    Check(bigger != e1 && bigger->w > e1->w, "scale variant is a new, larger cell");
    const artc::GlyphAtlas::Entry *recolor =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xff0000, 0});
    Check(recolor != e1, "color variant is a new cell");

    // ---- cells on the same page do not overlap ----
    auto disjoint = [](const artc::GlyphAtlas::Entry *a,
                      const artc::GlyphAtlas::Entry *b) {
        return a->u1 <= b->u0 || b->u1 <= a->u0 || a->v1 <= b->v0 ||
               b->v1 <= a->v0;
    };
    Check(disjoint(e1, outline) && disjoint(e1, recolor) && disjoint(outline, recolor),
          "packed cells are pairwise disjoint");

    // ---- page generation advances on placement only ----
    const uint64_t gen = atlas.Pages()[e1->page].generation;
    atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0}); // hit
    Check(atlas.Pages()[e1->page].generation == gen, "hit does not touch the page");
    atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/1, 0xffffff, 0}); // new placement
    Check(atlas.Pages()[e1->page].generation == gen + 1,
          "placement bumps the page generation");

    // ---- invalidate drops everything; the next lookup re-rasterizes ----
    atlas.Invalidate();
    Check(atlas.Pages().empty(), "invalidate clears pages");
    Check(atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0}) != nullptr,
          "lookup after invalidate re-places");
    Check(atlas.Misses() == m0 + 6, "post-invalidate lookup is a miss");
    Check(!atlas.WasReset(), "manual invalidate is not an eviction");

    // ---- face isolation: two live faces must not share a cell ----
    // Regression for the save UI, which alternates a Latin and a CJK face per
    // slot: keying only by glyph index served the previous face's pixels and
    // the already-drawn text turned into different characters on screen.
    const artc::GlyphAtlas::Entry *f0 =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0});
    const artc::GlyphAtlas::Entry *f1 =
        atlas.Lookup(&info, {glyph_a, /*face*/1, s32, /*outline*/0, 0xffffff, 0});
    Check(f0 != nullptr && f1 != nullptr, "both faces resolve a cell");
    Check(f0 != f1, "a different face gets its own cell");
    // Distinct cells: the entry only carries UVs, so their atlas position is
    // what has to differ (identical glyphs have identical sizes/offsets).
    Check(f0 && f1 && !(f0->u0 == f1->u0 && f0->v0 == f1->v0),
          "cells of different faces sit at different atlas positions");
    Check(atlas.Lookup(&info, {glyph_a, /*face*/1, s32, /*outline*/0, 0xffffff, 0}) == f1,
          "the same face key is stable");
    Check(atlas.Lookup(&info, {glyph_a, /*face*/0, s32, /*outline*/0, 0xffffff, 0}) == f0,
          "switching back reuses the original face cell");

    // ---- shadow is part of the key and enlarges the cell ----
    // The cell carries an extra layer plus down-right padding, so a shadowed
    // key must not be served the flat cell (that would silently drop the
    // shadow), and the padding must actually be reserved.
    const artc::GlyphAtlas::Entry *flat =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 2, 0xffffff, 0x000000, /*shadow*/0, 0});
    const artc::GlyphAtlas::Entry *drop =
        atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 2, 0xffffff, 0x000000, /*shadow*/2, 0x000000});
    Check(flat != nullptr && drop != nullptr, "both shadow settings rasterise");
    Check(flat != drop, "a shadowed key gets its own cell");
    Check(flat && drop && drop->w == flat->w + 2 && drop->h == flat->h + 2,
          "the shadow reserves its offset in the cell");

    // ---- dirty sub-rect tracking for incremental glTexSubImage2D ----
    {
        atlas.Invalidate();
        const artc::GlyphAtlas::Entry *d1 =
            atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 0, 0xffffff, 0});
        Check(d1 != nullptr, "dirty-rect first placement");
        if (d1) {
            const auto r1 = atlas.Pages()[d1->page].Dirty();
            Check(!r1.Empty() && r1.w == d1->w && r1.h == d1->h,
                  "first placement marks exact cell sub-rect dirty");
            atlas.ClearDirty(d1->page);
            Check(atlas.Pages()[d1->page].Dirty().Empty(),
                  "ClearDirty resets the page dirty rect");
            // Cache hit must not re-dirty the page.
            atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 0, 0xffffff, 0});
            Check(atlas.Pages()[d1->page].Dirty().Empty(),
                  "cache hit leaves dirty rect empty");
            // Two new misses produce the union bounding box.
            const artc::GlyphAtlas::Entry *d2 =
                atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 0, 0xff0000, 0});
            const artc::GlyphAtlas::Entry *d3 =
                atlas.Lookup(&info, {glyph_a, /*face*/0, s32, 0, 0x00ff00, 0});
            Check(d2 != nullptr && d3 != nullptr, "two additional misses placed");
            if (d2 && d3 && d2->page == d3->page) {
                const auto r23 = atlas.Pages()[d2->page].Dirty();
                Check(!r23.Empty() && r23.w >= d2->w + d3->w && r23.h >= std::max(d2->h, d3->h),
                      "multiple misses expand the dirty sub-rect to their union");
            }
        }
    }

    if (g_failures == 0) std::cout << "glyph_atlas_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
