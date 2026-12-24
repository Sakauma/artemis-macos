// glyph_atlas_regressions.cpp — persistent glyph raster cache behavior,
// bit-exact disk outline equivalence, and safe single-page LRU eviction.
//
// Uses the synthetic rectangle-glyph font fixture (tests/data/rectangle.ttf,
// see generate_font.py) plus an in-memory 100% synthetic TrueType font with
// diagonal, curved (quadratic Bezier), disconnected, thin, and empty glyphs
// so 8-bit antialiased grayscale dilation is exhaustively verified.
// No commercial font data.

#include "render/glyph_atlas.h"
#include "stb/stb_truetype.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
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

// ---- Minimal 100% synthetic TrueType builder for rich antialiased glyphs ----
void AppendU16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}
void AppendI16(std::vector<uint8_t> &buf, int16_t v) {
    AppendU16(buf, static_cast<uint16_t>(v));
}
void AppendU32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xff));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    buf.push_back(static_cast<uint8_t>(v & 0xff));
}

struct TtfPoint {
    int16_t x;
    int16_t y;
    bool on_curve;
};

std::vector<uint8_t> EncodeSimpleGlyph(
    const std::vector<std::vector<TtfPoint>> &contours) {
    if (contours.empty()) return {};
    int16_t x_min = 32767, y_min = 32767, x_max = -32768, y_max = -32768;
    std::vector<TtfPoint> pts;
    std::vector<uint16_t> end_pts;
    for (const auto &c : contours) {
        for (const auto &p : c) {
            x_min = std::min(x_min, p.x);
            y_min = std::min(y_min, p.y);
            x_max = std::max(x_max, p.x);
            y_max = std::max(y_max, p.y);
            pts.push_back(p);
        }
        end_pts.push_back(static_cast<uint16_t>(pts.size() - 1));
    }
    std::vector<uint8_t> out;
    AppendI16(out, static_cast<int16_t>(contours.size()));
    AppendI16(out, x_min);
    AppendI16(out, y_min);
    AppendI16(out, x_max);
    AppendI16(out, y_max);
    for (uint16_t ep : end_pts) AppendU16(out, ep);
    AppendU16(out, 0); // instructionLength = 0
    // Flags: bit 0 = on_curve; use 16-bit deltas (bits 1,2,4,5 all 0).
    for (const auto &p : pts)
        out.push_back(p.on_curve ? uint8_t{1} : uint8_t{0});
    int16_t prev_x = 0;
    for (const auto &p : pts) {
        AppendI16(out, static_cast<int16_t>(p.x - prev_x));
        prev_x = p.x;
    }
    int16_t prev_y = 0;
    for (const auto &p : pts) {
        AppendI16(out, static_cast<int16_t>(p.y - prev_y));
        prev_y = p.y;
    }
    while (out.size() % 4 != 0) out.push_back(0);
    return out;
}

// Builds a valid TTF in memory with 6 glyphs:
//   0: .notdef (rectangle)
//   1 ('D'): 45-degree diamond (slanted antialiased edges)
//   2 ('O'): quadratic-Bezier circular ring with inner hole (curved AA + concavity)
//   3 ('C'): two vertically separated shapes (empty middle rows for bbox/row pruning)
//   4 ('I'): thin slanted 1-2px stroke (narrow width edge case)
//   5 (' '): empty space glyph
std::vector<uint8_t> BuildSyntheticAntialiasedTtf() {
    std::vector<std::vector<uint8_t>> glyphs;
    // 0: .notdef
    glyphs.push_back(EncodeSimpleGlyph({
        {{50, 0, true}, {550, 0, true}, {550, 700, true}, {50, 700, true}},
    }));
    // 1: 'D' — diamond
    glyphs.push_back(EncodeSimpleGlyph({
        {{350, 20, true}, {680, 360, true}, {350, 700, true}, {20, 360, true}},
    }));
    // 2: 'O' — quadratic-Bezier outer circle + counter-wound inner hole
    glyphs.push_back(EncodeSimpleGlyph({
        // Outer loop (clockwise in TrueType y-up coordinates)
        {{350, 720, true}, {700, 720, false}, {700, 370, true}, {700, 20, false},
         {350, 20, true},  {0, 20, false},    {0, 370, true},   {0, 720, false}},
        // Inner hole (counter-clockwise)
        {{350, 560, true}, {160, 560, false}, {160, 370, true}, {160, 180, false},
         {350, 180, true}, {540, 180, false}, {540, 370, true}, {540, 560, false}},
    }));
    // 3: 'C' — two disconnected islands with a wide empty band in the middle
    glyphs.push_back(EncodeSimpleGlyph({
        {{220, 580, true}, {480, 580, true}, {410, 740, true}, {290, 740, true}},
        {{60, 10, true}, {640, 80, true}, {380, 240, true}},
    }));
    // 4: 'I' — very thin slanted bar (exercises narrow non-zero spans)
    glyphs.push_back(EncodeSimpleGlyph({
        {{280, 0, true}, {325, 0, true}, {395, 720, true}, {350, 720, true}},
    }));
    // 5: ' ' — empty glyph
    glyphs.push_back({});

    const uint16_t num_glyphs = static_cast<uint16_t>(glyphs.size());

    // glyf + loca (format 1 = 32-bit offsets)
    std::vector<uint8_t> glyf, loca;
    for (const auto &g : glyphs) {
        AppendU32(loca, static_cast<uint32_t>(glyf.size()));
        glyf.insert(glyf.end(), g.begin(), g.end());
    }
    AppendU32(loca, static_cast<uint32_t>(glyf.size()));

    // head (54 bytes)
    std::vector<uint8_t> head(54, 0);
    auto set_u16 = [](std::vector<uint8_t> &v, size_t off, uint16_t val) {
        v[off] = static_cast<uint8_t>((val >> 8) & 0xff);
        v[off + 1] = static_cast<uint8_t>(val & 0xff);
    };
    auto set_u32 = [](std::vector<uint8_t> &v, size_t off, uint32_t val) {
        v[off] = static_cast<uint8_t>((val >> 24) & 0xff);
        v[off + 1] = static_cast<uint8_t>((val >> 16) & 0xff);
        v[off + 2] = static_cast<uint8_t>((val >> 8) & 0xff);
        v[off + 3] = static_cast<uint8_t>(val & 0xff);
    };
    set_u32(head, 0, 0x00010000);   // version
    set_u32(head, 12, 0x5F0F3CF5);  // magicNumber
    set_u16(head, 18, 1000);        // unitsPerEm
    set_u16(head, 40, 750);         // xMax
    set_u16(head, 42, 750);         // yMax
    set_u16(head, 50, 1);           // indexToLocFormat = 1 (long 32-bit loca)

    // hhea (36 bytes)
    std::vector<uint8_t> hhea(36, 0);
    set_u32(hhea, 0, 0x00010000);
    set_u16(hhea, 4, 800);                             // ascent
    set_u16(hhea, 6, static_cast<uint16_t>(-200));     // descent
    set_u16(hhea, 34, num_glyphs);                     // numberOfHMetrics

    // maxp (6 bytes minimal v0.5 or 32 bytes v1.0)
    std::vector<uint8_t> maxp(32, 0);
    set_u32(maxp, 0, 0x00010000);
    set_u16(maxp, 4, num_glyphs);

    // hmtx (4 bytes per glyph: advanceWidth, lsb)
    std::vector<uint8_t> hmtx;
    for (uint16_t i = 0; i < num_glyphs; ++i) {
        AppendU16(hmtx, 750);
        AppendI16(hmtx, 0);
    }

    // cmap: format 4 subtable (platform 3, encoding 1) mapping:
    //   ' ' (32) -> 5, 'C' (67) -> 3, 'D' (68) -> 1, 'I' (73) -> 4, 'O' (79) -> 2
    struct MapSeg { uint16_t cp; uint16_t gid; };
    const std::vector<MapSeg> segs = {
        {32, 5}, {67, 3}, {68, 1}, {73, 4}, {79, 2}, {0xFFFF, 0},
    };
    const uint16_t seg_count = static_cast<uint16_t>(segs.size());
    std::vector<uint8_t> sub;
    AppendU16(sub, 4);                                       // format 4
    AppendU16(sub, static_cast<uint16_t>(16 + seg_count * 8)); // length
    AppendU16(sub, 0);                                       // language
    AppendU16(sub, static_cast<uint16_t>(seg_count * 2));    // segCountX2
    AppendU16(sub, 8);                                       // searchRange
    AppendU16(sub, 2);                                       // entrySelector
    AppendU16(sub, static_cast<uint16_t>(seg_count * 2 - 8)); // rangeShift
    for (const auto &s : segs) AppendU16(sub, s.cp);         // endCode
    AppendU16(sub, 0);                                       // reservedPad
    for (const auto &s : segs) AppendU16(sub, s.cp);         // startCode
    for (const auto &s : segs) {                             // idDelta
        const int16_t delta =
            s.cp == 0xFFFF ? 1 : static_cast<int16_t>(s.gid - s.cp);
        AppendI16(sub, delta);
    }
    for (size_t i = 0; i < segs.size(); ++i) AppendU16(sub, 0); // idRangeOffset

    std::vector<uint8_t> cmap;
    AppendU16(cmap, 0); // version
    AppendU16(cmap, 1); // numTables
    AppendU16(cmap, 3); // platformID = Windows
    AppendU16(cmap, 1); // encodingID = Unicode BMP
    AppendU32(cmap, 12); // offset to subtable
    cmap.insert(cmap.end(), sub.begin(), sub.end());

    // Assemble SFNT container with sorted table directory.
    struct Table { const char *tag; std::vector<uint8_t> data; };
    std::vector<Table> tables = {
        {"cmap", std::move(cmap)}, {"glyf", std::move(glyf)},
        {"head", std::move(head)}, {"hhea", std::move(hhea)},
        {"hmtx", std::move(hmtx)}, {"loca", std::move(loca)},
        {"maxp", std::move(maxp)},
    };
    const uint16_t n_tables = static_cast<uint16_t>(tables.size());
    std::vector<uint8_t> ttf;
    AppendU32(ttf, 0x00010000); // sfntVersion
    AppendU16(ttf, n_tables);
    AppendU16(ttf, 64); // searchRange
    AppendU16(ttf, 2);  // entrySelector
    AppendU16(ttf, static_cast<uint16_t>(n_tables * 16 - 64));

    uint32_t offset = 12 + n_tables * 16;
    for (const auto &t : tables) {
        for (int i = 0; i < 4; ++i) ttf.push_back(static_cast<uint8_t>(t.tag[i]));
        AppendU32(ttf, 0); // checksum (not verified by stbtt)
        AppendU32(ttf, offset);
        AppendU32(ttf, static_cast<uint32_t>(t.data.size()));
        offset += static_cast<uint32_t>((t.data.size() + 3u) & ~3u);
    }
    for (const auto &t : tables) {
        ttf.insert(ttf.end(), t.data.begin(), t.data.end());
        while (ttf.size() % 4 != 0) ttf.push_back(0);
    }
    return ttf;
}

// ---- Verbatim original nested-loop reference implementation ----
struct ReferenceCell {
    int cw = 0, ch = 0, xoff = 0, yoff = 0;
    std::vector<uint8_t> pixels;
};

ReferenceCell ReferenceRasterizeCell(const stbtt_fontinfo *info,
                                     const artc::GlyphAtlas::Key &key) {
    ReferenceCell out;
    int gw = 0, gh = 0;
    uint8_t *bmp = stbtt_GetGlyphBitmap(info, key.scale, key.scale, key.glyph,
                                        &gw, &gh, &out.xoff, &out.yoff);
    const int shadow_pad = key.shadow > 0 ? key.shadow : 0;
    const int cw = gw + 2 * key.outline + shadow_pad;
    const int ch = gh + 2 * key.outline + shadow_pad;
    out.cw = cw;
    out.ch = ch;
    std::vector<uint8_t> cov(static_cast<size_t>(cw) * ch, 0);
    out.pixels.assign(cov.size() * 4, 0);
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
                    out.pixels[off * 4 + c] = out_a > 0
                        ? static_cast<uint8_t>(std::lround((own * alpha + over) / out_a))
                        : 0;
                }
                alpha = out_a;
            } else {
                for (int c = 0; c < 3; ++c) {
                    const int shift = (2 - c) * 8;
                    out.pixels[off * 4 + c] = static_cast<uint8_t>(
                        (((key.color >> shift) & 255) * fill +
                         ((key.outline_color >> shift) & 255) * edge) /
                        alpha);
                }
            }
            out.pixels[off * 4 + 3] = static_cast<uint8_t>(std::lround(alpha * 255));
        }
    return out;
}

std::vector<uint8_t> ExtractCellPixels(const artc::GlyphAtlas &atlas,
                                       const artc::GlyphAtlas::Entry &e) {
    const auto &page = atlas.Pages()[e.page];
    const int px = static_cast<int>(std::lround(e.u0 * artc::GlyphAtlas::Page::kWidth));
    const int py = static_cast<int>(std::lround(e.v0 * artc::GlyphAtlas::Page::kHeight));
    std::vector<uint8_t> out(static_cast<size_t>(e.w) * static_cast<size_t>(e.h) * 4, 0);
    for (int y = 0; y < e.h; ++y) {
        const size_t src_off =
            (static_cast<size_t>(py + y) * artc::GlyphAtlas::Page::kWidth + px) * 4;
        std::memcpy(out.data() + static_cast<size_t>(y) * e.w * 4,
                    page.pixels.data() + src_off,
                    static_cast<size_t>(e.w) * 4);
    }
    return out;
}

void RunBitExactTests(const stbtt_fontinfo *rect_info, int rect_a, int rect_sp) {
    const std::vector<uint8_t> synth_ttf = BuildSyntheticAntialiasedTtf();
    stbtt_fontinfo synth_info;
    const int synth_off = stbtt_GetFontOffsetForIndex(synth_ttf.data(), 0);
    Check(synth_off >= 0 && stbtt_InitFont(&synth_info, synth_ttf.data(), synth_off),
          "init synthetic antialiased TTF");
    if (synth_off < 0 || !stbtt_InitFont(&synth_info, synth_ttf.data(), synth_off))
        return;

    const int g_diamond = stbtt_FindGlyphIndex(&synth_info, 'D');
    const int g_ring = stbtt_FindGlyphIndex(&synth_info, 'O');
    const int g_islands = stbtt_FindGlyphIndex(&synth_info, 'C');
    const int g_thin = stbtt_FindGlyphIndex(&synth_info, 'I');
    const int g_space = stbtt_FindGlyphIndex(&synth_info, ' ');
    Check(g_diamond > 0 && g_ring > 0 && g_islands > 0 && g_thin > 0 && g_space > 0,
          "synthetic TTF glyph lookup");

    // Prove our synthetic font exercises rich 0..255 antialiased grayscale coverage.
    {
        std::set<uint8_t> mid_cov;
        const float sc = stbtt_ScaleForMappingEmToPixels(&synth_info, 48.0f);
        for (int g : {g_diamond, g_ring, g_islands, g_thin}) {
            int gw = 0, gh = 0, xo = 0, yo = 0;
            uint8_t *bmp = stbtt_GetGlyphBitmap(&synth_info, sc, sc, g, &gw, &gh, &xo, &yo);
            for (int i = 0; i < gw * gh; ++i)
                if (bmp && bmp[i] > 0 && bmp[i] < 255) mid_cov.insert(bmp[i]);
            stbtt_FreeBitmap(bmp, nullptr);
        }
        Check(mid_cov.size() >= 50,
              "synthetic TTF produces >= 50 distinct intermediate grayscale values (0<cov<255)");
    }

    struct ColorCombo {
        uint32_t fill, outline, shadow;
    };
    const std::array<ColorCombo, 4> colors = {{
        {0xffffff, 0x000000, 0x000000},
        {0x7b53c9, 0xd4a11e, 0x193755},
        {0x010203, 0xfefdfc, 0x808080},
        {0xff3366, 0x22cc88, 0x1144ee},
    }};
    const std::array<float, 5> sizes = {{16.0f, 23.7f, 32.0f, 41.3f, 56.0f}};
    const std::array<int, 8> outlines = {{0, 1, 2, 3, 4, 5, 6, 9}};
    const std::array<int, 5> shadows = {{0, 1, 2, 3, 4}};

    artc::GlyphAtlas atlas;
    size_t cells_checked = 0;
    size_t byte_mismatches = 0;

    auto verify_case = [&](const stbtt_fontinfo *fi, uint32_t face, int glyph,
                           float px_size, int outline, int shadow,
                           const ColorCombo &cc) {
        const float sc = stbtt_ScaleForMappingEmToPixels(fi, px_size);
        const artc::GlyphAtlas::Key key{
            glyph, face, sc, outline, cc.fill, cc.outline, shadow, cc.shadow};
        const ReferenceCell ref = ReferenceRasterizeCell(fi, key);
        const artc::GlyphAtlas::Entry *e = atlas.Lookup(fi, key);
        if (!e) {
            ++byte_mismatches;
            return;
        }
        if (e->w != ref.cw || e->h != ref.ch || e->xoff != ref.xoff ||
            e->yoff != ref.yoff) {
            ++byte_mismatches;
            return;
        }
        const auto got = ExtractCellPixels(atlas, *e);
        if (got != ref.pixels) {
            ++byte_mismatches;
            if (byte_mismatches == 1) {
                for (size_t i = 0; i < ref.pixels.size(); ++i) {
                    if (got[i] != ref.pixels[i]) {
                        std::cerr << "First mismatch at face=" << face
                                  << " glyph=" << glyph << " size=" << px_size
                                  << " outline=" << outline << " shadow=" << shadow
                                  << " px_byte=" << i
                                  << " got=" << int(got[i])
                                  << " ref=" << int(ref.pixels[i]) << "\n";
                        break;
                    }
                }
            }
        }
        ++cells_checked;
    };

    // Full cross-product across outline = 0..6 (+9) and shadow = 0..4 on rich
    // antialiased glyphs + rectangle.ttf + empty space glyph.
    for (int outline : outlines) {
        for (int shadow : shadows) {
            const auto &cc = colors[static_cast<size_t>((outline + shadow) % colors.size())];
            const float sz = sizes[static_cast<size_t>((outline * 3 + shadow) % sizes.size())];
            verify_case(&synth_info, 10, g_diamond, sz, outline, shadow, cc);
            verify_case(&synth_info, 10, g_ring, sz, outline, shadow, cc);
            verify_case(&synth_info, 10, g_islands, sz, outline, shadow, cc);
            verify_case(&synth_info, 10, g_thin, sz, outline, shadow, cc);
            verify_case(&synth_info, 10, g_space, sz, outline, shadow, cc);
            verify_case(rect_info, 11, rect_a, sz, outline, shadow, cc);
            verify_case(rect_info, 11, rect_sp, sz, outline, shadow, cc);
        }
    }
    // Also sweep all color combinations & all sizes on curved ring at outline=3,4 shadow=0,2
    // (including alternating large -> small -> large sizes to verify scratch reuse has zero carryover).
    for (float sz : {64.0f, 14.5f, 52.0f, 19.25f, 37.5f}) {
        for (const auto &cc : colors) {
            verify_case(&synth_info, 12, g_ring, sz, 4, 2, cc);
            verify_case(&synth_info, 12, g_diamond, sz, 3, 0, cc);
        }
    }

    Check(cells_checked >= 300, "bit-exact suite tested >= 300 glyph cells");
    Check(byte_mismatches == 0,
          "optimized disk dilation + compositing is 100% byte-for-byte identical to reference");
}

void RunSinglePageLruTests(const stbtt_fontinfo *info, int glyph_a) {
    // Use large cells (~240x280) so ~12 cells fill one 1024x1024 page quickly.
    const float big_scale = stbtt_ScaleForMappingEmToPixels(info, 380.0f);
    uint32_t next_color = 1;
    auto make_key = [&](uint32_t color_id) -> artc::GlyphAtlas::Key {
        return {glyph_a, /*face*/0, big_scale, /*outline*/2, color_id, 0x102030, 0, 0};
    };

    // ---- Test A: deterministic 4-page LRU eviction, pinning, touch, and full-reset fallback ----
    {
        artc::GlyphAtlas atlas(/*max_pages=*/4);
        Check(atlas.MaxPages() == 4, "custom max_pages respected");

        std::map<size_t, std::vector<artc::GlyphAtlas::Key>> page_keys;
        // Fill pages 0, 1, 2, 3 completely (stop right before page 3 overflows).
        while (atlas.Pages().size() < 4) {
            const auto k = make_key(next_color++);
            const auto *e = atlas.Lookup(info, k);
            Check(e != nullptr, "fill pages 0..3 placement succeeds");
            if (!e) return;
            page_keys[e->page].push_back(k);
        }
        // Keep adding cells to page 3 until one more cell would overflow page 3.
        // We detect how many cells fit per page from page 0's count.
        const size_t cells_per_page = page_keys[0].size();
        Check(cells_per_page >= 4 && cells_per_page <= 25,
              "predictable cell count per page for LRU test");
        while (page_keys[3].size() < cells_per_page) {
            const auto k = make_key(next_color++);
            const auto *e = atlas.Lookup(info, k);
            Check(e != nullptr && e->page == 3, "finish filling page 3");
            if (!e) return;
            page_keys[e->page].push_back(k);
        }
        Check(atlas.Pages().size() == 4, "all 4 pages populated");
        Check(!atlas.WasReset(), "initial fill triggers no reset");
        Check(atlas.PageEvictions() == 0, "initial fill triggers no page eviction");

        // Snapshot pixels & generations before eviction.
        const std::vector<uint8_t> snap_p0 = atlas.Pages()[0].pixels;
        const std::vector<uint8_t> snap_p2 = atlas.Pages()[2].pixels;
        const std::vector<uint8_t> snap_p3 = atlas.Pages()[3].pixels;
        const uint64_t gen_p0 = atlas.Pages()[0].generation;
        const uint64_t gen_p1 = atlas.Pages()[1].generation;
        const uint64_t gen_p2 = atlas.Pages()[2].generation;
        const uint64_t gen_p3 = atlas.Pages()[3].generation;
        for (size_t p = 0; p < 4; ++p) atlas.ClearDirty(p);

        // Pages' last_used order is p0 < p1 < p2 < p3.
        // Pin page 0 -> page 1 MUST be evicted (coldest unpinned)!
        const uint64_t pin0 = artc::GlyphAtlas::PageBit(0);
        const auto evict_key1 = make_key(next_color++);
        const auto *e_ev1 = atlas.Lookup(info, evict_key1, pin0);
        Check(e_ev1 != nullptr, "eviction placement succeeds");
        Check(!atlas.WasReset(), "single-page eviction keeps WasReset() == false");
        Check(atlas.PageEvictions() == 1, "PageEvictions incremented to 1");
        Check(atlas.FullResets() == 0, "FullResets remains 0");
        Check(e_ev1 && e_ev1->page == 1, "coldest unpinned page (page 1) is victim");
        Check(atlas.Pages()[1].generation > gen_p1, "victim page generation incremented");
        {
            const auto dirty1 = atlas.Pages()[1].Dirty();
            Check(dirty1.x == 0 && dirty1.y == 0 &&
                      dirty1.w == artc::GlyphAtlas::Page::kWidth &&
                      dirty1.h == artc::GlyphAtlas::Page::kHeight,
                  "recycled victim page marks full page dirty for GPU clear+upload");
        }
        // Pinned page 0 and other live pages 2, 3 must be 100% intact.
        Check(atlas.Pages()[0].pixels == snap_p0 && atlas.Pages()[0].generation == gen_p0,
              "pinned page 0 pixels and generation untouched");
        Check(atlas.Pages()[2].pixels == snap_p2 && atlas.Pages()[2].generation == gen_p2,
              "uninvolved page 2 pixels and generation untouched");
        Check(atlas.Pages()[3].pixels == snap_p3 && atlas.Pages()[3].generation == gen_p3,
              "uninvolved page 3 pixels and generation untouched");

        // All old entries on pages 0, 2, 3 must still be cache hits!
        const size_t misses_before_check = atlas.Misses();
        for (size_t p : {size_t{0}, size_t{2}, size_t{3}}) {
            for (const auto &k : page_keys[p]) {
                const auto *hit = atlas.Lookup(info, k, pin0);
                Check(hit != nullptr && hit->page == p, "intact page entry remains a cache hit");
            }
        }
        Check(atlas.Misses() == misses_before_check,
              "zero misses when re-querying surviving pages 0, 2, 3");

        // Next cells must pack cleanly into active victim page 1 (NOT evict page 2!).
        atlas.ClearDirty(1);
        std::vector<artc::GlyphAtlas::Key> new_p1_keys = {evict_key1};
        for (size_t i = 1; i < cells_per_page; ++i) {
            const auto k = make_key(next_color++);
            const auto *e = atlas.Lookup(info, k, pin0);
            Check(e != nullptr && e->page == 1,
                  "subsequent misses pack cleanly into recycled page 1");
            new_p1_keys.push_back(k);
        }
        Check(atlas.PageEvictions() == 1, "filling recycled page 1 causes no extra evictions");

        // Verify old victim keys from page 1 were actually purged (not stale hits):
        // Touch page 2 (so among unpinned {2, 3}, page 3 is now OLDER than page 2!).
        // Wait: above we looked up 0, then 2, then 3 in order, so p3 > p2 right now!
        // Let's explicitly hit page 2 so last_used(p2) > last_used(p3).
        const auto *hit_p2 = atlas.Lookup(info, page_keys[2][0], pin0);
        Check(hit_p2 != nullptr && hit_p2->page == 2, "touch page 2 via cache hit");
        Check(atlas.Pages()[2].last_used > atlas.Pages()[3].last_used,
              "cache hit advances page 2 last_used past page 3");

        // Pin pages 0 and 1, look up one of page 1's purged old keys -> must miss
        // AND evict page 3 (coldest unpinned since page 2 was just touched)!
        const uint64_t pin01 = artc::GlyphAtlas::PageBit(0) | artc::GlyphAtlas::PageBit(1);
        const size_t misses_before_purged = atlas.Misses();
        const uint64_t gen_p3_before = atlas.Pages()[3].generation;
        const auto *re_placed = atlas.Lookup(info, page_keys[1][0], pin01);
        Check(atlas.Misses() == misses_before_purged + 1,
              "evicted page 1's old key was purged and causes a cache miss");
        Check(re_placed != nullptr && re_placed->page == 3,
              "LRU selects colder unpinned page 3 over recently-hit page 2");
        Check(atlas.Pages()[3].generation > gen_p3_before,
              "page 3 generation incremented on recycle");
        Check(!atlas.WasReset(), "second single-page eviction keeps WasReset() == false");
        Check(atlas.PageEvictions() == 2, "PageEvictions incremented to 2");

        // Fill page 3, then pin ALL 4 pages and trigger the extreme fallback reset.
        for (size_t i = 1; i < cells_per_page; ++i) {
            const auto *e = atlas.Lookup(info, make_key(next_color++), pin01);
            Check(e != nullptr && e->page == 3, "fill recycled page 3");
        }
        const uint64_t pin_all = artc::GlyphAtlas::PageBit(0) |
                                 artc::GlyphAtlas::PageBit(1) |
                                 artc::GlyphAtlas::PageBit(2) |
                                 artc::GlyphAtlas::PageBit(3);
        const auto *after_reset = atlas.Lookup(info, make_key(next_color++), pin_all);
        Check(after_reset != nullptr && after_reset->page == 0,
              "all-pinned fallback resets and places on fresh page 0");
        Check(atlas.WasReset(), "all-pinned fallback sets WasReset() == true");
        Check(atlas.FullResets() == 1, "FullResets incremented to 1");
        Check(atlas.Pages().size() == 1, "all-pinned fallback drops back to 1 page");
        atlas.ClearReset();
        Check(!atlas.WasReset(), "ClearReset clears WasReset()");
    }

    // ---- Test B: Default kMaxPages stress test (> kMaxPages worth of glyphs) ----
    {
        artc::GlyphAtlas atlas;
        Check(atlas.MaxPages() == artc::GlyphAtlas::kMaxPages, "default max pages == kMaxPages");
        Check(artc::GlyphAtlas::kMaxPages >= 8, "kMaxPages increased beyond legacy 6");

        std::vector<artc::GlyphAtlas::Key> p0_keys, p5_keys;
        std::vector<uint8_t> snap_p0, snap_p5;
        uint64_t gen_p0 = 0, gen_p5 = 0;
        bool captured_p0 = false, captured_p5 = false;

        // Pin page 0 and page 5 once they exist; write enough distinct cells to
        // span kMaxPages + 6 full pages.
        uint64_t pinned = 0;
        size_t cells_per_page = 0;
        size_t total_placed = 0;
        while (true) {
            const auto k = make_key(next_color++);
            const auto *e = atlas.Lookup(info, k, pinned);
            Check(e != nullptr, "default-atlas stress placement succeeds");
            if (!e) return;
            ++total_placed;
            if (e->page == 0) p0_keys.push_back(k);
            if (e->page == 5) p5_keys.push_back(k);

            if (!captured_p0 && atlas.Pages().size() > 1) {
                captured_p0 = true;
                cells_per_page = p0_keys.size();
                snap_p0 = atlas.Pages()[0].pixels;
                gen_p0 = atlas.Pages()[0].generation;
                pinned |= artc::GlyphAtlas::PageBit(0);
            }
            if (!captured_p5 && atlas.Pages().size() > 6) {
                captured_p5 = true;
                snap_p5 = atlas.Pages()[5].pixels;
                gen_p5 = atlas.Pages()[5].generation;
                pinned |= artc::GlyphAtlas::PageBit(5);
            }
            if (captured_p0 && total_placed >= (artc::GlyphAtlas::kMaxPages + 6) * cells_per_page)
                break;
        }

        Check(atlas.Pages().size() == artc::GlyphAtlas::kMaxPages,
              "page count stays capped at kMaxPages");
        Check(!atlas.WasReset(), "stress churn with pinned pages never triggers full reset");
        Check(atlas.FullResets() == 0, "stress churn has zero full resets");
        Check(atlas.PageEvictions() >= 6, "stress churn performs >= 6 single-page evictions");
        Check(captured_p0 && atlas.Pages()[0].pixels == snap_p0 &&
                  atlas.Pages()[0].generation == gen_p0,
              "pinned page 0 remains 100% intact across multi-page churn");
        Check(captured_p5 && atlas.Pages()[5].pixels == snap_p5 &&
                  atlas.Pages()[5].generation == gen_p5,
              "pinned page 5 remains 100% intact across multi-page churn");

        const size_t misses_before = atlas.Misses();
        for (const auto &k : p0_keys) {
            const auto *e = atlas.Lookup(info, k, pinned);
            Check(e != nullptr && e->page == 0, "pinned page 0 entry hits");
        }
        for (const auto &k : p5_keys) {
            const auto *e = atlas.Lookup(info, k, pinned);
            Check(e != nullptr && e->page == 5, "pinned page 5 entry hits");
        }
        Check(atlas.Misses() == misses_before,
              "all pinned entries resolve with zero misses after multi-page churn");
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
    const int glyph_sp = stbtt_FindGlyphIndex(&info, ' ');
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

    // ---- Bit-Exact fast disk outline equivalence tests ----
    RunBitExactTests(&info, glyph_a, glyph_sp);

    // ---- Multi-page safe single-page LRU eviction stress tests ----
    RunSinglePageLruTests(&info, glyph_a);

    if (g_failures == 0) std::cout << "glyph_atlas_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
