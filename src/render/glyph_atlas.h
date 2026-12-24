// glyph_atlas.h — persistent glyph raster cache (GL-free).
//
// SetText's per-glyph rasterization (stbtt coverage → color/outline
// composite) is deterministic in (glyph index, pixel scale, outline width,
// fill color, outline color), so cells are rasterized once and packed into
// fixed-size atlas pages that survive SetText calls. Repeat text — typewriter
// re-sets, message page flips, repeated UI strings — then costs no
// stbtt rasterization, no CPU compositing and (see the compositor) no GPU
// upload at all.
//
// The GL side stays in the compositor: it uploads page pixels (incrementally
// via dirty sub-rects when a page's generation advanced, or full-page when a
// cold page was recycled) and binds per-page textures at draw. Keeping this
// unit GL-free lets the cache be regression-tested without a context.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

struct stbtt_fontinfo;

namespace artc {

class GlyphAtlas {
public:
    // ~170 cells per 1024^2 page at typical Retina 64x80 glyph boxes; 16 lazily
    // allocated pages hold ~2700 cached glyph variants before LRU recycling
    // starts while keeping memory bounded on mobile and desktop alike.
    static constexpr size_t kMaxPages = 16;
    static constexpr size_t kMaxSupportedPages = 64;

    struct Key {
        int glyph = 0;             // font glyph index (font changes invalidate)
        // Which loaded face produced this glyph. Several faces are live at
        // once (the save UI alternates a Latin face and a CJK face per slot),
        // and dropping the atlas on every face switch left already-drawn text
        // pointing at deleted pages — visibly wrong characters on screen.
        uint32_t face = 0;
        float scale = 0;           // stbtt pixel scale (main or ruby)
        int outline = 0;           // outline radius in pixels
        uint32_t color = 0;        // fill 0xRRGGBB
        uint32_t outline_color = 0;
        // Drop shadow: offset in pixels down-right, 0 = none. Part of the key
        // because the cell is rasterised differently (extra padding plus the
        // shadow layer) — sharing a cell across settings would show the wrong
        // shadow, exactly like sharing one across faces showed the wrong glyphs.
        int shadow = 0;
        uint32_t shadow_color = 0;
        bool operator<(const Key &o) const {
            if (glyph != o.glyph) return glyph < o.glyph;
            if (face != o.face) return face < o.face;
            if (scale != o.scale) return scale < o.scale;
            if (outline != o.outline) return outline < o.outline;
            if (color != o.color) return color < o.color;
            if (outline_color != o.outline_color) return outline_color < o.outline_color;
            if (shadow != o.shadow) return shadow < o.shadow;
            return shadow_color < o.shadow_color;
        }
    };
    struct Entry {
        size_t page = 0;           // index into Pages()
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
        int w = 0, h = 0;          // cell size incl. outline padding
        int xoff = 0, yoff = 0;    // stbtt glyph offset within the cell
    };
    struct DirtyRect {
        int x = 0, y = 0, w = 0, h = 0;
        bool Empty() const { return w <= 0 || h <= 0; }
    };
    struct Page {
        static constexpr int kWidth = 1024, kHeight = 1024;
        std::vector<uint8_t> pixels;   // kWidth*kHeight*4 RGBA, CPU copy
        uint64_t generation = 0;       // bumped on every placement / recycle
        uint64_t last_used = 0;        // monotonic LRU touch counter
        int cursor_x = 1, cursor_y = 1, row_h = 0;
        int dirty_x0 = kWidth, dirty_y0 = kHeight, dirty_x1 = 0, dirty_y1 = 0;
        DirtyRect Dirty() const {
            if (dirty_x1 <= dirty_x0 || dirty_y1 <= dirty_y0) return {};
            return {dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0};
        }
    };

    explicit GlyphAtlas(size_t max_pages = kMaxPages);

    static constexpr uint64_t PageBit(size_t page) {
        return page < kMaxSupportedPages ? (uint64_t{1} << page) : 0;
    }

    // Returns the cell for the key, rasterizing + packing on a miss.
    // nullptr only when the cell cannot fit a page at all (the legacy
    // degenerate-width failure).
    //
    // `pinned_pages_mask` is a bitmask (via PageBit(page)) of pages currently
    // referenced by active layers or earlier glyphs in the current SetText
    // call. When all pages are full, the coldest LRU unpinned page is evicted
    // and recycled in-place (its old cache entries are purged, its pixel buffer
    // and shelf are reset, its dirty rect covers the full page, and its
    // generation increments — WasReset() remains false). Only when EVERY page
    // is pinned does Lookup fall back to a full cache reset (WasReset() == true).
    const Entry *Lookup(const stbtt_fontinfo *info, const Key &key,
                        uint64_t pinned_pages_mask = 0);

    // Mark a page recently used without performing a cache lookup.
    void TouchPage(size_t page);

    const std::vector<Page> &Pages() const { return pages_; }
    size_t MaxPages() const { return max_pages_; }
    void ClearDirty(size_t page);
    // True when the last Lookup fell back to a full cache reset (all pages
    // were pinned). Entry copies held before it (layer glyphs, uploaded
    // textures) are stale: callers must drop them and re-resolve.
    bool WasReset() const { return reset_; }
    void ClearReset() { reset_ = false; }
    // Font change / GL loss: drop entries and pages completely.
    void Invalidate();

    size_t Hits() const { return hits_; }
    size_t Misses() const { return misses_; }
    size_t PageEvictions() const { return page_evictions_; }
    size_t FullResets() const { return full_resets_; }
    size_t EntryCount() const { return cache_.size(); }

private:
    void NewPage();
    void RecyclePage(size_t victim);
    void ComputeDiskBorder(int gw, int gh, int outline);

    size_t max_pages_ = kMaxPages;
    size_t active_page_ = 0;
    uint64_t use_clock_ = 0;

    std::map<Key, Entry> cache_;
    std::vector<Page> pages_;
    size_t hits_ = 0, misses_ = 0;
    size_t page_evictions_ = 0, full_resets_ = 0;
    bool reset_ = false;

    // Reusable per-instance rasterization/dilation scratch buffers (zero
    // per-miss temporary heap allocations once warmed).
    std::vector<uint8_t> cov_scratch_;
    std::vector<uint8_t> border_scratch_;
    std::vector<uint8_t> h_scratch_;
    std::vector<int> rx_scratch_;
};

} // namespace artc
