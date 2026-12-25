#include "render/compositor.h"
#include "render/line_break.h"
#include "util/text_metrics.h"
#include "render/layer_kind.h"
#include "pack/pack_manager.h"
#include "pack/pf8_reader.h"
#include "log/logger.h"

// KrKr2-Next: the GLES2 compositor is also used on OpenHarmony (the host
// bridge makes an EGL context current before driving it). ARTC_HAS_GLES is
// set by cpp/artemis/CMakeLists.txt for every platform with a GLES2 sysroot.
#if defined(__ANDROID__) && !defined(ARTC_HAS_GLES) && !defined(ARTC_HEADLESS)
#define ARTC_HAS_GLES 1
#endif

#if defined(ARTC_HAS_GLES)
#include "render/gles2_headers.h"
#include "render/shader_compat.h"
#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(STBI_NO_SIMD) && !defined(STBI_NEON)
#define STBI_NEON
#endif
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"
#include "stb/stb_truetype.h"   // implementations live in glyph_atlas.cpp
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <cstdio>
#include <limits>
#include "util/save_storage.h"

namespace artc {
// Coarse alpha map for [lyprop clickablethreshold]: 32x32 max-alpha samples.
static void BuildAlphaGrid(std::vector<uint8_t> &grid, int &gw, int &gh,
                           const uint8_t *rgba, int w, int h) {
    if (!rgba || w < 1 || h < 1) {
        grid.clear();
        gw = gh = 0;
        return;
    }
    constexpr int kGrid = 32;
    grid.assign(kGrid * kGrid, 0);
    gw = kGrid;
    gh = kGrid;
    for (int gy = 0; gy < kGrid; ++gy) {
        const int sy = std::min(h - 1, (int)((gy + 0.5f) * h / kGrid));
        for (int gx = 0; gx < kGrid; ++gx) {
            const int sx = std::min(w - 1, (int)((gx + 0.5f) * w / kGrid));
            grid[gy * kGrid + gx] = rgba[((size_t)sy * w + sx) * 4 + 3];
        }
    }
}

static void BuildAlphaGrid(Layer &l, const uint8_t *rgba, int w, int h) {
    BuildAlphaGrid(l.alpha_grid, l.alpha_grid_w, l.alpha_grid_h, rgba, w, h);
}

size_t Compositor::ImageCacheTextureCount() const {
    size_t count = 0;
    for (const auto &kv : image_cache_)
        if (kv.second.texture != 0) ++count;
    return count;
}

uint32_t Compositor::GlyphPageTextureHandle(size_t page) const {
    const auto it = glyph_page_textures_.find(page);
    return it == glyph_page_textures_.end() ? 0u : it->second;
}

// Glyph raster supersampling: the stage is authored at 1600x900 but Retina
// backing stores are ~1.8x larger, so text is upscaled and looks soft. With
// ARTC_GLYPH_SCALE=1.8 (or automatically via RenderScale() on Retina displays)
// the glyph atlas rasterizes at that multiple while the layout and drawn quads
// stay in stage units (divide cell metrics by the same factor), so text stays
// crisp without moving a pixel. Layout font-size calibration uses the separate
// ARTC_TEXT_SCALE variable inside SetText().
// Supersampled stage: ARTC_RENDER_SCALE=2 renders the whole scene at twice
// the authored 1600x900 (Retina backing is ~1.8x) so glyphs rasterized at the
// same multiple stay sharp when the window shows the stage scaled down.
// Environment override wins (A/B tests); otherwise follow the display so a
// Retina window supersamples and a small window does not.
float Compositor::GlyphScale() const {
    static const float env_scale = [] {
        const char *env = std::getenv("ARTC_GLYPH_SCALE");
        return (float)(env ? std::atof(env) : 0.0);
    }();
    return env_scale > 0.0f ? std::clamp(env_scale, 1.0f, 3.0f) : RenderScale();
}

float Compositor::RenderScale() const {
    static const float env_scale = [] {
        const char *env = std::getenv("ARTC_RENDER_SCALE");
        return (float)(env ? std::atof(env) : 0.0);
    }();
    const float base = env_scale > 0.0f ? env_scale : display_scale_;
    return std::clamp(base, 1.0f, 2.5f);
}

#if defined(ARTC_HAS_GLES)
namespace {
bool LayerTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_LAYER_TRACE") != nullptr;
    return enabled;
}
bool FrameTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_FRAME_TRACE") != nullptr;
    return enabled;
}
bool EffectTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_EFFECT_TRACE") != nullptr;
    return enabled;
}
bool DrawTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_DRAW_TRACE") != nullptr;
    return enabled;
}
} // namespace
#endif


namespace {
bool InLayerTree(std::string_view root,std::string_view id) {
    return id==root || (id.size()>root.size() && id.substr(0,root.size())==root && id[root.size()]=='.');
}
[[maybe_unused]] bool IsStrictDescendant(std::string_view root,std::string_view id) {
    return id.size()>root.size() && id[root.size()]=='.' && id.compare(0,root.size(),root)==0;
}
bool ValidEmoteRegistration(const Layer& l) {
    return !l.effect.emote_owner.empty() && InLayerTree(l.effect.emote_owner,l.id);
}
}

namespace {

std::string AsciiLowerPath(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Normalize a VFS / shader relative path using `/` separators and reject any
// absolute path or `..` traversal component.
std::string NormalizeSafeRelPath(const std::string &raw) {
    std::string s = raw;
    for (char &c : s) {
        if (c == '\\') c = '/';
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    if (s.empty()) return {};
    // Reject Windows drive prefixes (e.g. C:/...)
    if (s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
        return {};
    }
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t slash = s.find('/', pos);
        const std::string seg =
            s.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
        if (seg == "..") {
            if (parts.empty()) return {};
            parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    if (parts.empty()) return {};
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += '/';
        out += parts[i];
    }
    return out;
}

void SplitRelPath(const std::string &norm, std::string &dir, std::string &base,
                  std::string &stem, std::string &ext_lower) {
    const size_t slash = norm.rfind('/');
    if (slash == std::string::npos) {
        dir.clear();
        base = norm;
    } else {
        dir = norm.substr(0, slash + 1);
        base = norm.substr(slash + 1);
    }
    const size_t dot = base.rfind('.');
    if (dot == std::string::npos || dot == 0) {
        stem = base;
        ext_lower.clear();
    } else {
        stem = base.substr(0, dot);
        ext_lower = AsciiLowerPath(base.substr(dot));
    }
}

bool IsDxbcBytecode(const std::vector<uint8_t> &bytes) {
    return bytes.size() >= 4 &&
           bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'B' && bytes[3] == 'C';
}

bool IsD3d9Bytecode(const std::vector<uint8_t> &bytes) {
    // Compiled D3D9 SM2/3 shader binary token header: minor, major, 0xFF, 0xFF.
    return bytes.size() >= 4 && bytes[2] == 0xFF && bytes[3] == 0xFF;
}

bool ReadOverrideShaderFile(const std::filesystem::path &root,
                            const std::string &rel,
                            std::vector<uint8_t> &out) {
    const std::string safe = NormalizeSafeRelPath(rel);
    if (root.empty() || safe.empty()) return false;
    const std::filesystem::path full = root / std::filesystem::path(safe);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(full, ec)) return false;
    std::ifstream in(full, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz <= 0 || static_cast<uint64_t>(sz) > 4u * 1024u * 1024u) return false;
    out.resize(static_cast<size_t>(sz));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char *>(out.data()), sz)) {
        out.clear();
        return false;
    }
    return true;
}

} // namespace

bool Compositor::LoadShader(const std::string &id, const std::string &file) {
    auto log_once = [&](const std::string &msg) {
        const std::string key = id + "\n" + file + "\n" + msg;
        if (shader_diag_logged_.insert(key).second) {
            Log(kLogWarn, msg);
        }
    };

    const std::string norm = NormalizeSafeRelPath(file);
    std::string dir, base, stem, ext_lower;
    if (!norm.empty()) {
        SplitRelPath(norm, dir, base, stem, ext_lower);
    }

    std::string override_dir_str = shader_override_dir_;
    if (override_dir_str.empty()) {
        if (const char *env = std::getenv("ARTC_SHADER_OVERRIDE_DIR"); env && *env) {
            override_dir_str = env;
        }
    }
    const std::filesystem::path override_root(override_dir_str);

    auto make_include_resolver = [&](const std::string &base_dir) -> LayerShaders::IncludeResolver {
        return [this, override_root, base_dir](const std::string &inc_raw,
                                               std::string &out_src) -> bool {
            std::vector<std::string> tries;
            if (!base_dir.empty()) {
                const std::string joined = NormalizeSafeRelPath(base_dir + inc_raw);
                if (!joined.empty()) tries.push_back(joined);
            }
            const std::string direct = NormalizeSafeRelPath(inc_raw);
            if (!direct.empty() &&
                (tries.empty() || tries.front() != direct)) {
                tries.push_back(direct);
            }
            std::vector<uint8_t> bytes;
            for (const auto &cand : tries) {
                if (!override_root.empty() && ReadOverrideShaderFile(override_root, cand, bytes)) {
                    out_src.assign(bytes.begin(), bytes.end());
                    return true;
                }
                if (packs_ && packs_->Read(cand, bytes)) {
                    out_src.assign(bytes.begin(), bytes.end());
                    return true;
                }
            }
            return false;
        };
    };

    std::string first_error;
    std::string first_error_path;
    bool saw_dxbc = false;
    std::string dxbc_path;
    bool saw_d3d9_bc = false;
    std::string d3d9_bc_path;

    auto try_compile = [&](const std::string &cand_label, const std::string &cand_dir,
                           const std::vector<uint8_t> &bytes, bool is_override) -> bool {
        if (IsDxbcBytecode(bytes)) {
            if (!saw_dxbc) {
                saw_dxbc = true;
                dxbc_path = cand_label;
            }
            return false;
        }
        if (IsD3d9Bytecode(bytes)) {
            if (!saw_d3d9_bc) {
                saw_d3d9_bc = true;
                d3d9_bc_path = cand_label;
            }
            return false;
        }
        std::string err;
        const std::string src(bytes.begin(), bytes.end());
        if (shaders_.Load(id, src, make_include_resolver(cand_dir), &err, cand_dir)) {
            Log(kLogInfo, "lyshader: " + id + (is_override ? " loaded override " : " loaded ") +
                              cand_label);
            ++revision_;
            return true;
        }
        if (first_error.empty()) {
            first_error = err.empty() ? "compile failed" : err;
            first_error_path = cand_label;
        }
        return false;
    };

    // 1) Offline-transpiled sidecar override directory (ARTC_SHADER_OVERRIDE_DIR).
    if (!override_root.empty() && !norm.empty()) {
        const std::string norm_lower = AsciiLowerPath(norm);
        const std::string dir_lower = AsciiLowerPath(dir);
        const std::string stem_lower = AsciiLowerPath(stem);
        std::vector<std::string> ov_candidates;
        auto push_ov = [&](const std::string &p) {
            if (!p.empty() &&
                std::find(ov_candidates.begin(), ov_candidates.end(), p) == ov_candidates.end()) {
                ov_candidates.push_back(p);
            }
        };
        push_ov(norm_lower + ".glsl");
        push_ov(dir_lower + stem_lower + ".glsl");
        push_ov(norm_lower);
        push_ov(dir_lower + stem_lower + ".hlsl");
        push_ov(norm + ".glsl");
        push_ov(dir + stem + ".glsl");
        push_ov(norm);
        push_ov(dir + stem + ".hlsl");

        std::vector<uint8_t> bytes;
        for (const auto &rel : ov_candidates) {
            if (!ReadOverrideShaderFile(override_root, rel, bytes)) continue;
            std::string cdir, cbase, cstem, cext;
            SplitRelPath(rel, cdir, cbase, cstem, cext);
            if (try_compile(rel, cdir, bytes, true)) return true;
        }
    }

    // 2) PackManager smart probing: original path, dx11/ variant, .hlsl/.glsl fallbacks.
    if (packs_) {
        std::vector<std::string> candidates;
        auto push_cand = [&](const std::string &p) {
            if (!p.empty() &&
                std::find(candidates.begin(), candidates.end(), p) == candidates.end()) {
                candidates.push_back(p);
            }
        };

        push_cand(file);
        if (!norm.empty()) {
            push_cand(norm);
            const std::string dir_lower = AsciiLowerPath(dir);
            const bool already_dx11 =
                (dir_lower == "dx11/" ||
                 (dir_lower.size() >= 6 && dir_lower.compare(dir_lower.size() - 6, 6, "/dx11/") == 0));

            if (!already_dx11) {
                push_cand(dir + "dx11/" + base);
                push_cand(dir + "dx11/" + stem + ".hlsl");
                push_cand(dir + "dx11/" + stem + ".glsl");
                if (!dir.empty()) {
                    push_cand("dx11/" + norm);
                }
            }

            push_cand(dir + stem + ".hlsl");
            push_cand(dir + stem + ".glsl");
            push_cand(dir + stem + ".fx");

            if (already_dx11) {
                std::string parent_dir;
                if (dir.size() > 5) {
                    // Strip trailing "dx11/" (5 chars).
                    parent_dir = dir.substr(0, dir.size() - 5);
                }
                push_cand(parent_dir + stem + ".hlsl");
                push_cand(parent_dir + stem + ".glsl");
            }
        }

        std::vector<uint8_t> bytes;
        for (const auto &cand : candidates) {
            bytes.clear();
            if (!packs_->Read(cand, bytes)) continue;
            const std::string cnorm = NormalizeSafeRelPath(cand);
            std::string cdir, cbase, cstem, cext;
            if (!cnorm.empty()) SplitRelPath(cnorm, cdir, cbase, cstem, cext);
            if (try_compile(cand, cdir, bytes, false)) return true;
        }
    }

    if (!first_error.empty()) {
        log_once("lyshader: failed to compile '" + id + "' from '" + first_error_path +
                 "' (requested '" + file + "'): " + first_error);
    } else if (saw_dxbc) {
        log_once("lyshader: '" + id + "' ('" + dxbc_path +
                 "') is precompiled DXBC bytecode with no HLSL/GLSL fallback; run "
                 "tools/artemis-pack-macos.py --transpile-dxbc or set ARTC_SHADER_OVERRIDE_DIR");
    } else if (saw_d3d9_bc) {
        log_once("lyshader: '" + id + "' ('" + d3d9_bc_path +
                 "') is compiled D3D9 shader bytecode with no HLSL/GLSL source fallback");
    } else {
        log_once("lyshader: cannot read '" + id + "' ('" + file +
                 "'): not found in override dir or pack chain (probed original, dx11/, .hlsl/.glsl)");
    }
    return false;
}

bool Compositor::SetLayerEmoteOrder(const std::string& id,const std::string& owner,int order,double effective_z) {
    if(!std::isfinite(effective_z) || (!owner.empty() && !InLayerTree(owner,id)))return false;
    // Owners are disjoint ID subtrees. Reject, rather than silently comparing
    // independent local ranks in a merged scene. Only resident, valid members
    // establish a registration; no separate root survives deletion or rename.
    // The distinct valid owners are cached, so this is O(owners) per call.
    if(!owner.empty())for(const auto other:EmoteOwners()) {
        if(other!=owner && (InLayerTree(other,owner) || InLayerTree(owner,other)))return false;
    }
    if(const uint32_t found=FindLayer(id);found!=kNoLayer) {
        auto& l=layers_[found];
        if(owner.empty()){order=-1;effective_z=0;}
        if(l.effect.emote_owner==owner && l.effect.emote_order==order &&
            l.effect.emote_z==effective_z &&
           (!owner.empty() || (!l.effect.emote_tree && l.effect.paint==0)))return true;
        l.effect.emote_owner=owner;l.effect.emote_order=order;
        InvalidateEmoteOwners();
        l.effect.emote_z=effective_z;
        l.effect.emote_tree=!owner.empty();
        if(owner.empty())l.effect.paint=0;
        ++revision_;return true;
    }
    return false;
}

bool Compositor::RenameLayer(const std::string& id,const std::string& to) {
    if(id.empty() || to.empty() || id==to)return false;
    bool any=false;
    for(const auto& l:layers_)if(InLayerTree(id,l.id)){any=true;break;}
    if(!any)return false;
    auto mapped=[&](const std::string& name) {
        return InLayerTree(id,name)?to+name.substr(id.size()):name;
    };
    auto owner_after=[&](const Layer& l) {
        if(!ValidEmoteRegistration(l))return std::string();
        const auto owner=mapped(l.effect.emote_owner);
        return InLayerTree(owner,mapped(l.id))?owner:std::string();
    };
    // Preflight the complete move: relocating an owner into/over another owner
    // would merge unrelated rank domains. Fail atomically, even if the new
    // owner is equal to an existing one. Plain-layer rename semantics are kept.
    for(size_t i=0;i<layers_.size();++i) {
        const auto a=owner_after(layers_[i]);if(a.empty())continue;
        for(size_t j=0;j<i;++j) {
            if(layers_[i].effect.emote_owner==layers_[j].effect.emote_owner)continue;
            const auto b=owner_after(layers_[j]);
            if(!b.empty() && (InLayerTree(a,b) || InLayerTree(b,a)))return false;
        }
    }
    // Snapshot effective domains before mutating IDs: ordinary attached layers
    // belong by subtree too, even though they have no explicit registration.
    std::vector<std::pair<std::string,std::string>> domains;
    for(const auto& l:layers_)if(ValidEmoteRegistration(l))
        domains.emplace_back(l.effect.emote_owner,owner_after(l));
    auto effective_owner=[&](const std::string& name,bool after)->std::string_view {
        for(const auto& domain:domains) {
            const auto& root=after?domain.second:domain.first;
            if(!root.empty() && InLayerTree(root,name))return root;
        }
        return {};
    };
    InvalidateLayerIndex();
    for(auto& l:layers_) {
        if(!InLayerTree(id,l.id))continue;
        const auto next_id=mapped(l.id);
        const auto before=effective_owner(l.id,false),after=effective_owner(next_id,true);
        const bool same_domain=before.empty()?after.empty():mapped(std::string(before))==after;
        const auto owner=owner_after(l);
        if(!l.effect.emote_owner.empty()) {
            l.effect.emote_owner=owner;
            if(owner.empty()) {
                l.effect.emote_order=-1;l.effect.paint=0;l.effect.emote_tree=false;l.effect.emote_z=0;
            }
        }
        if(!same_domain) {
            l.effect.emote_order=-1;l.effect.paint=0;l.effect.emote_tree=false;l.effect.emote_z=0;
        }
        l.id=next_id;
    }
    for(auto& tw:tweens_)if(InLayerTree(id,tw.id))tw.id=mapped(tw.id);
    ++revision_;return true;
}

// Layer stacking follows HENPRI.exe's CLayerSet key comparator (0x140183aa0 /
// 0x140183b20 / 0x140185a30), where dotted paths split into segments
// (0x140170210) and each segment compares numerically if both sides are signed
// integers (atoi), otherwise in ASCII byte order (std::string::compare).
// Because '-' (0x2D) and '0'..'9' (0x30..0x39) precede 'A'..'Z' / 'a'..'z',
// signed numeric IDs ("-273", "0", "1", "500", "600") sort numerically below
// letter-prefixed overlays ("startmask", "znotify", "zzamask", "zzlogn",
// "zzlogo", "zzzz"). Partitioning segments into three buckets (< '-', signed
// integer, >= '-') preserves that exact ordering on all real IDs while
// guaranteeing a strict total order (transitivity for std::sort) with zero
// heap allocations.
bool ParseSignedSegment(std::string_view s, int64_t *out) {
    if (s.empty()) return false;
    size_t i = 0;
    const bool neg = (s[0] == '-');
    if (neg) {
        if (s.size() == 1) return false;
        i = 1;
    }
    uint64_t mag = 0;
    constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    constexpr uint64_t kMaxNeg = kMaxPos + 1u;
    const uint64_t limit = neg ? kMaxNeg : kMaxPos;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        const uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (mag > (limit - d) / 10u) return false;
        mag = mag * 10u + d;
    }
    if (out) {
        if (neg)
            *out = (mag == kMaxNeg) ? std::numeric_limits<int64_t>::min()
                                    : -static_cast<int64_t>(mag);
        else
            *out = static_cast<int64_t>(mag);
    }
    return true;
}

int CompareSegment(std::string_view sa, std::string_view sb) {
    if (sa == sb) return 0;
    int64_t va = 0, vb = 0;
    const bool na = ParseSignedSegment(sa, &va);
    const bool nb = ParseSignedSegment(sb, &vb);
    auto bucket = [](std::string_view s, bool is_num) -> int {
        if (is_num) return 1;
        if (s.empty() || static_cast<unsigned char>(s[0]) < static_cast<unsigned char>('-'))
            return 0;
        return 2;
    };
    const int ba = bucket(sa, na);
    const int bb = bucket(sb, nb);
    if (ba != bb) return ba < bb ? -1 : 1;
    if (ba == 1 && va != vb) return va < vb ? -1 : 1;
    const size_t n = std::min(sa.size(), sb.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(sa[i]);
        const unsigned char cb = static_cast<unsigned char>(sb[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return sa.size() < sb.size() ? -1 : 1;
}

int IdSegmentCmp(std::string_view a, std::string_view b) {
    while (!a.empty() || !b.empty()) {
        const auto da = a.find('.');
        const auto db = b.find('.');
        const auto sa = da == std::string_view::npos ? a : a.substr(0, da);
        const auto sb = db == std::string_view::npos ? b : b.substr(0, db);
        if (const int c = CompareSegment(sa, sb); c != 0) return c;
        const bool more_a = da != std::string_view::npos;
        const bool more_b = db != std::string_view::npos;
        if (!more_a && !more_b) return 0;
        if (!more_a) return -1;
        if (!more_b) return 1;
        a = a.substr(da + 1);
        b = b.substr(db + 1);
    }
    return 0;
}

int ZCmp(std::string_view a, std::string_view b) {
    return IdSegmentCmp(a, b);
}

// Layer hierarchy depth ("500.d.1.0" → 4 segments). Ties at the same z break
// toward deeper layers: the title background ("500.0") and its buttons
// ("500.d.*") share z=500, and the background must render *below* the buttons
// regardless of insertion order. Behavior observed from the real engine: the
// background is created after the buttons yet never covers them.
int SectionCount(const std::string &id) {
    int n = 1;
    for (const char c : id)
        if (c == '.') ++n;
    return n;
}

int LayerZCmp(const Layer& a, const Layer& b) {
    if (a.message_overlay != b.message_overlay) return a.message_overlay ? 1 : -1;
    return ZCmp(a.id, b.id);
}

namespace {
// Compare virtual ID tokens: a terminal art segment sorts after every child
// token. This is one lexicographic key for ALL owner members, not a conditional
// ancestor reversal (which can form cycles with ordinary attached layers).
int EmoteIdCmp(std::string_view a,std::string_view b) {
    while(!a.empty() && !b.empty()) {
        const auto da=a.find('.'),db=b.find('.');
        const auto ta=a.substr(0,da),tb=b.substr(0,db);
        const bool art_a=da==a.npos && ta=="000000",art_b=db==b.npos && tb=="000000";
        if(art_a!=art_b)return art_a?1:-1;
        if(ta!=tb)return ta<tb?-1:1;
        a=da==a.npos?std::string_view():a.substr(da+1);
        b=db==b.npos?std::string_view():b.substr(db+1);
    }
    return a.empty()?(b.empty()?0:-1):1;
}
}

void Compositor::BuildDrawList(std::vector<const Layer*>& sorted,
                               DrawOrderScratch& scratch) const {
    // Reuse per-slot key storage. All text below is non-owning; sorting compares
    // only immutable lexicographic keys and never constructs strings.
    auto& entries=scratch.entries;
    // Sorted distinct valid owners, cached until a registration changes. The
    // id index resolves owner/ancestor layers in O(1) instead of scanning.
    const auto& owners=EmoteOwners();
    const auto& index=Index();
    if(entries.size()<layers_.size())entries.resize(layers_.size());
    for(size_t i=0;i<layers_.size();++i) {
        const auto& l=layers_[i];auto& e=entries[i];
        e.id=l.id;e.external=l.id;e.overlay=l.message_overlay;e.path.clear();
        std::string_view owner;
        for(const auto root:owners)
            if(InLayerTree(root,l.id) && (owner.empty() || root.size()<owner.size()))owner=root;
        if(owner.empty())continue;
        e.external=owner;
        // The owner has one external overlay policy, even for mixed members.
        e.overlay=false;
        for(uint32_t f=FindLayer(owner);f!=kNoLayer;f=index.next_same[f])e.overlay=layers_[f].message_overlay;
        auto append=[&](const Layer& part) {
            e.path.push_back({part.effect.emote_owner==owner?part.effect.emote_z:0,
                part.effect.paint,part.effect.emote_owner==owner?part.effect.emote_order:-1,part.id});
        };
        // Effect boundaries are ordered outer-to-inner and cannot be crossed by
        // effective Z, explicit paint or same-Z rank. A group's own entry is a
        // prefix of its leaves; local Z never becomes a global layer-ID Z.
        for(size_t dot=owner.size();dot<l.id.size();dot=l.id.find('.',dot+1)) {
            if(dot==std::string::npos)break;
            for(uint32_t f=FindLayer(std::string_view(l.id).substr(0,dot));f!=kNoLayer;f=index.next_same[f])
                if(layers_[f].effect.Active())append(layers_[f]);
        }
        if(l.id!=owner)append(l);
    }
    sorted.clear();sorted.reserve(layers_.size());
    for(const auto& l:layers_)sorted.push_back(&l);
    auto key=[&](const Layer* l)->const DrawOrderEntry& {return entries[size_t(l-layers_.data())];};
    std::sort(sorted.begin(),sorted.end(),[&](const Layer* a,const Layer* b) {
        return DrawOrderLess(key(a),key(b));
    });
}

bool Compositor::DrawOrderLess(const DrawOrderEntry& a,const DrawOrderEntry& b) {
    if(a.overlay!=b.overlay)return !a.overlay;
    if(const int z=ZCmp(a.external,b.external))return z<0;
    const size_t count=std::min(a.path.size(),b.path.size());
    for(size_t i=0;i<count;++i) {
        const auto& pa=a.path[i];const auto& pb=b.path[i];
        if(pa.effective_z!=pb.effective_z)return pa.effective_z<pb.effective_z;
        if(pa.paint!=pb.paint)return pa.paint<pb.paint;
        const int ra=pa.order<0?std::numeric_limits<int>::max():pa.order;
        const int rb=pb.order<0?std::numeric_limits<int>::max():pb.order;
        if(ra!=rb)return ra<rb;
        if(const int id=EmoteIdCmp(pa.id,pb.id))return id<0;
    }
    if(a.path.size()!=b.path.size())return a.path.size()<b.path.size();
    // Numeric id segments compare by value here as well: the framework assigns
    // sibling layers .0/.2/.10/.19/.31 and expects that stacking.
    const int ids=IdSegmentCmp(a.id,b.id);
    if(ids!=0)return ids<0;
    return a.id<b.id;
}

void Compositor::EffectiveRect(const Layer &l, float *ex, float *ey,
                               float *ea, bool *ev) const {
    float w, h;
    EffectiveRect(l, ex, ey, &w, &h, ea, ev);
}

// The reference CDisplayObject::ApplyPropertyToMatrix composes
// T(position) T(anchor) R(clockwise degrees) S(scale) S(reverse) T(-anchor).
// Compose the complete ancestor chain, so rotation and mirroring move face
// parts, glyphs and hit regions together, including nonuniform parent scales.
Compositor::Transform Compositor::ComposeLayer(const Transform& parent, const Layer& n) {
    Transform m=parent;
    const float radians=std::remainder(n.rotate,360.f)*3.14159265358979323846f/180.f;
    float co=std::cos(radians), si=std::sin(radians);
    // Exact quadrants should not produce cracks or fail edge hit tests.
    if (std::abs(co)<1e-7f) co=0;
    if (std::abs(si)<1e-7f) si=0;
    const float sx=n.sx*(n.reverse_x ? -1.f : 1.f);
    const float sy=n.sy*(n.reverse_y ? -1.f : 1.f);
    const float a=n.affine?n.affine_a:co*sx, b=n.affine?n.affine_b:si*sx;
    const float c=n.affine?n.affine_c:-si*sy, d=n.affine?n.affine_d:co*sy;
    const float tx=n.x+n.ax-a*n.ax-c*n.ay;
    const float ty=n.y+n.ay-b*n.ax-d*n.ay;
    const auto origin=m.Point(tx,ty);
    const float ma=m.a*a+m.c*b, mb=m.b*a+m.d*b;
    const float mc=m.a*c+m.c*d, md=m.b*c+m.d*d;
    m.a=ma; m.b=mb; m.c=mc; m.d=md; m.tx=origin.first; m.ty=origin.second;
    m.alpha*=n.alpha; m.visible=m.visible && n.visible;
    return m;
}

// Ancestor chain = the nearest existing dotted-prefix layer of each layer
// (first layer with that id wins), found through the id index. World(i) is the
// composition of the whole chain including layer i, before the content offset;
// inside a TransformCache scope it is memoized per layer.
Compositor::Transform Compositor::WorldTransform(uint32_t index) const {
    const auto& ix=Index();
    const bool cache=world_scope_>0 && world_cache_.size()>=layers_.size();
    uint32_t local[64];
    std::vector<uint32_t> spill;
    size_t depth=0;
    auto push=[&](uint32_t v) {
        if(!spill.empty())spill.push_back(v);
        else if(depth<64)local[depth++]=v;
        else {spill.assign(local,local+64);spill.push_back(v);}
    };
    Transform m;
    for(uint32_t cur=index;cur!=kNoLayer;cur=ix.parent[cur]) {
        if(cache && world_cache_[cur].stamp==world_stamp_) {m=world_cache_[cur].m;break;}
        push(cur);
    }
    const size_t count=spill.empty()?depth:spill.size();
    for(size_t k=count;k-->0;) {
        const uint32_t cur=spill.empty()?local[k]:spill[k];
        m=ComposeLayer(m,layers_[cur]);
        ++counters_.transform_applies;
        if(cache) {world_cache_[cur].m=m;world_cache_[cur].stamp=world_stamp_;}
    }
    return m;
}

Compositor::Transform Compositor::EffectiveTransform(const Layer& l) const {
    const Layer* base=layers_.data();
    const std::less<const Layer*> before;
    Transform m;
    if(!layers_.empty() && !before(&l,base) && before(&l,base+layers_.size())) {
        m=WorldTransform(uint32_t(&l-base));
    } else {
        // Detached probe (copy, or an identity layer standing for an absent id).
        const uint32_t ancestor=NearestAncestor(l.id);
        m=ComposeLayer(ancestor==kNoLayer?Transform():WorldTransform(ancestor),l);
        ++counters_.transform_applies;
    }
    const auto origin=m.Point(l.content_x,l.content_y);
    m.tx=origin.first; m.ty=origin.second;
    return m;
}

Compositor::TransformCache::TransformCache(const Compositor& c) : c_(c) {
    if(c_.world_scope_++!=0)return;
    c_.Index();
    if(c_.world_cache_.size()<c_.layers_.size()) {
        c_.world_cache_.reserve(std::max(c_.layers_.size(),c_.world_cache_.capacity()*2));
        c_.world_cache_.resize(c_.layers_.size());
    }
    if(++c_.world_stamp_==0) {
        for(auto& e:c_.world_cache_)e.stamp=0;
        c_.world_stamp_=1;
    }
}
Compositor::TransformCache::~TransformCache() { --c_.world_scope_; }

const Compositor::LayerIndex& Compositor::Index() const {
    if (!layer_index_.id_valid || layer_index_.size != layers_.size() || layer_index_.data != layers_.data()) {
        RebuildLayerIndex();
    } else if (!layer_index_.parents_valid) {
        RebuildLayerParents();
    }
    return layer_index_;
}

const Compositor::LayerIndex& Compositor::IdIndex() const {
    if (!layer_index_.id_valid || layer_index_.size != layers_.size()) {
        RebuildLayerIndex();
    }
    return layer_index_;
}

uint32_t Compositor::LookupIn(const LayerIndex& ix, const std::vector<Layer>& layers,
                              std::string_view id) {
    uint32_t h=uint32_t(std::hash<std::string_view>()(id))&ix.mask;
    while(const uint32_t slot=ix.slots[h]) {
        if(layers[slot-1].id==id)return slot-1;
        h=(h+1)&ix.mask;
    }
    return kNoLayer;
}

void Compositor::RebuildLayerParents() const {
    ++counters_.index_rebuilds;
    auto& ix=layer_index_;
    const size_t n=layers_.size();
    ix.parent.assign(n,kNoLayer);
    for(uint32_t i=0;i<n;++i) {
        const std::string_view id=layers_[i].id;
        size_t end=id.size();
        for(;;) {
            const size_t dot=id.substr(0,end).rfind('.');
            if(dot==std::string_view::npos)break;
            end=dot;
            if(const uint32_t found=LookupIn(ix,layers_,id.substr(0,dot));found!=kNoLayer){ix.parent[i]=found;break;}
        }
    }
    ix.data=layers_.data();ix.size=n;ix.parents_valid=true;
}

void Compositor::RebuildLayerIndex() const {
    ++counters_.index_rebuilds;
    auto& ix=layer_index_;
    const size_t n=layers_.size();
    size_t capacity=16;
    while(capacity<n*2)capacity<<=1;
    ix.slots.assign(capacity,0);
    ix.mask=uint32_t(capacity-1);
    ix.next_same.assign(n,kNoLayer);
    ix.tail.assign(n,0);
    ix.parent.assign(n,kNoLayer);
    for(uint32_t i=0;i<n;++i) {
        const std::string_view id=layers_[i].id;
        uint32_t h=uint32_t(std::hash<std::string_view>()(id))&ix.mask;
        bool duplicate=false;
        while(const uint32_t slot=ix.slots[h]) {
            const uint32_t first=slot-1;
            if(layers_[first].id==id) {
                ix.next_same[ix.tail[first]]=i;ix.tail[first]=i;duplicate=true;break;
            }
            h=(h+1)&ix.mask;
        }
        if(!duplicate){ix.slots[h]=i+1;ix.tail[i]=i;}
    }
    for(uint32_t i=0;i<n;++i) {
        const std::string_view id=layers_[i].id;
        size_t end=id.size();
        for(;;) {
            const size_t dot=id.substr(0,end).rfind('.');
            if(dot==std::string_view::npos)break;
            end=dot;
            if(const uint32_t found=LookupIn(ix,layers_,id.substr(0,dot));found!=kNoLayer){ix.parent[i]=found;break;}
        }
    }
    ix.data=layers_.data();ix.size=n;ix.id_valid=true;ix.parents_valid=true;ix.owners_valid=false;
}

uint32_t Compositor::PushLayer(Layer&& layer) {
    const uint32_t idx=static_cast<uint32_t>(layers_.size());
    const Layer* old_data=layers_.data();
    layers_.push_back(std::move(layer));
    auto& ix=layer_index_;
    if(layers_.data()!=old_data)ix.owners_valid=false;
    ix.parents_valid=false;
    if(ix.id_valid && ix.size==idx && ix.slots.size()>=layers_.size()*2) {
        ix.next_same.push_back(kNoLayer);
        ix.tail.push_back(idx);
        const std::string_view id=layers_[idx].id;
        uint32_t h=uint32_t(std::hash<std::string_view>()(id))&ix.mask;
        bool duplicate=false;
        while(const uint32_t slot=ix.slots[h]) {
            const uint32_t first=slot-1;
            if(layers_[first].id==id) {
                ix.next_same[ix.tail[first]]=idx;
                ix.tail[first]=idx;
                duplicate=true;
                break;
            }
            h=(h+1)&ix.mask;
        }
        if(!duplicate)ix.slots[h]=idx+1;
        ix.size=layers_.size();
        ix.data=layers_.data();
    } else {
        ix.id_valid=false;
        ix.owners_valid=false;
    }
    return idx;
}

uint32_t Compositor::FindLayer(std::string_view id) const {
    ++counters_.index_lookups;
    return LookupIn(IdIndex(),layers_,id);
}

const Layer* Compositor::FindLayerById(std::string_view id) const {
    const uint32_t found=FindLayer(id);
    return found==kNoLayer?nullptr:&layers_[found];
}

uint32_t Compositor::NearestAncestor(std::string_view id) const {
    const auto& ix=Index();
    size_t end=id.size();
    for(;;) {
        const size_t dot=id.substr(0,end).rfind('.');
        if(dot==std::string_view::npos)return kNoLayer;
        end=dot;
        ++counters_.index_lookups;
        if(const uint32_t found=LookupIn(ix,layers_,id.substr(0,dot));found!=kNoLayer)return found;
    }
}

const std::vector<std::string_view>& Compositor::EmoteOwners() const {
    Index();
    auto& ix=layer_index_;
    if(!ix.owners_valid) {
        ++counters_.owner_rebuilds;
        ix.owners.clear();
        for(const auto& l:layers_)if(ValidEmoteRegistration(l))ix.owners.push_back(l.effect.emote_owner);
        std::sort(ix.owners.begin(),ix.owners.end());
        ix.owners.erase(std::unique(ix.owners.begin(),ix.owners.end()),ix.owners.end());
        ix.owners_valid=true;
    }
    return ix.owners;
}

void Compositor::EffectiveRect(const Layer& l, float* ex, float* ey, float* ew,
                               float* eh, float* ea, bool* ev) const {
    const auto m=EffectiveTransform(l);
    *ea=m.alpha; *ev=m.visible;
    if (m.b==0 && m.c==0) {
        // Preserve the signed dimensions exposed by the scale-only API.
        *ex=m.tx; *ey=m.ty; *ew=m.a*l.w; *eh=m.d*l.h;
        return;
    }
    const auto p0=m.Point(0,0), p1=m.Point(l.w,0);
    const auto p2=m.Point(0,l.h), p3=m.Point(l.w,l.h);
    *ex=std::min({p0.first,p1.first,p2.first,p3.first});
    *ey=std::min({p0.second,p1.second,p2.second,p3.second});
    *ew=std::max({p0.first,p1.first,p2.first,p3.first})-*ex;
    *eh=std::max({p0.second,p1.second,p2.second,p3.second})-*ey;
}

bool Compositor::ContainsPoint(const Layer& l, float x, float y) const {
    const auto m=EffectiveTransform(l);
    const float det=m.a*m.d-m.b*m.c;
    if (!m.visible || !l.texture || !std::isfinite(det) || std::abs(det)<1e-8f) return false;
    x-=m.tx; y-=m.ty;
    const float local_x=(m.d*x-m.c*y)/det, local_y=(m.a*y-m.b*x)/det;
    if (!(local_x>=0 && local_y>=0 && local_x<l.w && local_y<l.h)) return false;
    if (l.clickable_threshold <= 0 || l.alpha_grid.empty() ||
        l.alpha_grid_w < 1 || l.alpha_grid_h < 1 || l.w <= 0 || l.h <= 0)
        return true;
    // [lyprop clickablethreshold] — sample the coarse alpha map at the point,
    // mapped through the current UV crop so a sprite-sheet cell is judged by
    // its own pixels.
    const float u = l.u0 + (local_x / l.w) * (l.u1 - l.u0);
    const float v = l.v0 + (local_y / l.h) * (l.v1 - l.v0);
    const int gx = std::clamp((int)(u * l.alpha_grid_w), 0, l.alpha_grid_w - 1);
    const int gy = std::clamp((int)(v * l.alpha_grid_h), 0, l.alpha_grid_h - 1);
    const int alpha = l.alpha_grid[gy * l.alpha_grid_w + gx];
    return alpha >= l.clickable_threshold;
}

bool Compositor::ParentDelta(const std::string& id, float dx, float dy, float* x, float* y) const {
    // An identity child with this id collects exactly the real layer's ancestors.
    Layer child; child.id=id;
    const auto m=EffectiveTransform(child);
    const float det=m.a*m.d-m.b*m.c;
    if (!std::isfinite(det) || std::abs(det)<1e-8f) return false;
    *x=(m.d*dx-m.c*dy)/det;
    *y=(m.a*dy-m.b*dx)/det;
    return true;
}

bool Compositor::HomeLayerToTextPen(const std::string& text_id,
                                    const std::string& glyph_id) {
    const uint32_t text_idx = FindLayer(text_id);
    if (text_idx == kNoLayer) return false;
    const Layer& text = layers_[text_idx];
    const auto tm = EffectiveTransform(text);
    const auto pen = tm.Point(text.text_pen_x, text.text_pen_y);
    // An identity probe with the glyph's id collects exactly its ancestors,
    // so the stage-space pen converts back into the glyph's parent space.
    Layer probe; probe.id = glyph_id;
    const auto gm = EffectiveTransform(probe);
    const float det = gm.a * gm.d - gm.b * gm.c;
    if (!std::isfinite(det) || std::abs(det) < 1e-8f) return false;
    const float dx = pen.first - gm.tx, dy = pen.second - gm.ty;
    const float lx = (gm.d * dx - gm.c * dy) / det;
    const float ly = (gm.a * dy - gm.b * dx) / det;
    ++revision_;
    if (const uint32_t glyph_idx = FindLayer(glyph_id); glyph_idx != kNoLayer) {
        Layer& l = layers_[glyph_idx];
        l.x = lx; l.y = ly; l.own_pos = true;
        return true;
    }
    // Same fallback as SetProps: a pure group layer may never have been
    // created by lyc — materialize it so children inherit the transform.
    Layer g;
    g.id = glyph_id;
    g.x = lx; g.y = ly; g.own_pos = true;
    PushLayer(std::move(g));
    return true;
}

std::string Compositor::HitLayer(float x, float y) const {
    std::vector<const Layer*> sorted;DrawOrderScratch scratch;
    BuildDrawList(sorted,scratch);
    const TransformCache transforms(*this);
    for(auto it=sorted.rbegin();it!=sorted.rend();++it)
        if(ContainsPoint(**it,x,y))return (*it)->id;
    return {};
}

// [var system="get_layer_info"] — stored (relative) offsets and draggable
// bounds. slider_dragX reads left to derive the percentage, so we return the
// raw stored value, not the cascade-resolved absolute position.
// ---------------------------------------------------------------------------
// KrKr2-Next: tween engine (platform independent)
// ---------------------------------------------------------------------------
namespace {
// Artemis exposes 10 easing families (quad/cubic/quart/quint/expo/circ/sine/
// back/elastic/bounce) in in/out/inout directions, plus linear. Encode a curve
// as 1 + family*3 + direction so parsing and dispatch stay compact.
enum EaseFamily { kFamQuad = 0, kFamCubic, kFamQuart, kFamQuint, kFamExpo,
                  kFamCirc, kFamSine, kFamBack, kFamElastic, kFamBounce, kFamCount };
enum EaseDir { kDirIn = 0, kDirOut, kDirInOut };

int ParseEase(const std::string &name) {
    if (name.empty() || name == "none" || name == "linear") return 0;
    std::string family = name;
    int dir = kDirIn;
    if (name.rfind("easeinout_", 0) == 0) { dir = kDirInOut; family = name.substr(10); }
    else if (name.rfind("easein_", 0) == 0) { dir = kDirIn; family = name.substr(7); }
    else if (name.rfind("easeout_", 0) == 0) { dir = kDirOut; family = name.substr(8); }
    int fam = -1;
    if (family == "quad") fam = kFamQuad;
    else if (family == "cubic") fam = kFamCubic;
    else if (family == "quart") fam = kFamQuart;
    else if (family == "quint") fam = kFamQuint;
    else if (family == "expo" || family == "exponential") fam = kFamExpo;
    else if (family == "circ" || family == "circular") fam = kFamCirc;
    else if (family == "sine" || family == "sin") fam = kFamSine;
    else if (family == "back") fam = kFamBack;
    else if (family == "elastic") fam = kFamElastic;
    else if (family == "bounce") fam = kFamBounce;
    if (fam < 0) return 0; // unknown -> linear
    return 1 + fam * 3 + dir;
}

float OutBounce(float t) {
    const float n1 = 7.5625f, d1 = 2.75f;
    if (t < 1 / d1) return n1 * t * t;
    if (t < 2 / d1) { t -= 1.5f / d1; return n1 * t * t + 0.75f; }
    if (t < 2.5f / d1) { t -= 2.25f / d1; return n1 * t * t + 0.9375f; }
    t -= 2.625f / d1; return n1 * t * t + 0.984375f;
}

float InBounce(float t) { return 1 - OutBounce(1 - t); }

// In-direction curve for one family, in [0,1].
float EaseIn(int fam, float t) {
    const float pi = 3.14159265f;
    switch (fam) {
    case kFamQuad: return t * t;
    case kFamCubic: return t * t * t;
    case kFamQuart: return t * t * t * t;
    case kFamQuint: { const float u = t * t; return u * u * t; }
    case kFamExpo: return t <= 0 ? 0 : std::pow(2.0f, 10 * t - 10);
    case kFamCirc: return 1 - std::sqrt(1 - t * t);
    case kFamSine: return 1 - std::cos(t * pi / 2);
    case kFamBack: { const float c1 = 1.70158f, c3 = c1 + 1; return c3 * t * t * t - c1 * t * t; }
    case kFamElastic: {
        if (t <= 0) return 0;
        if (t >= 1) return 1;
        const float c4 = (2 * pi) / 3;
        return -std::pow(2.0f, 10 * t - 10) * std::sin((t * 10 - 10.75f) * c4);
    }
    case kFamBounce: return InBounce(t);
    default: return t;
    }
}

float ApplyEase(int ease, float t) {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    if (ease <= 0) return t; // linear
    const int fam = (ease - 1) / 3;
    const int dir = (ease - 1) % 3;
    if (dir == kDirIn) return EaseIn(fam, t);
    if (dir == kDirOut) return 1 - EaseIn(fam, 1 - t);
    // inout: back/elastic/bounce use a widened-parameter blend, the rest are
    // the reflected in-curve across the midpoint.
    const float pi = 3.14159265f;
    if (fam == kFamBack) {
        const float c1 = 1.70158f, c2 = c1 * 1.525f;
        return t < 0.5f
                   ? (std::pow(2 * t, 2) * ((c2 + 1) * 2 * t - c2)) / 2
                   : (std::pow(2 * t - 2, 2) * ((c2 + 1) * (2 * t - 2) + c2) + 2) / 2;
    }
    if (fam == kFamElastic) {
        const float c5 = (2 * pi) / 4.5f;
        return t < 0.5f
                   ? -(std::pow(2.0f, 20 * t - 10) * std::sin((20 * t - 11.125f) * c5)) / 2
                   : (std::pow(2.0f, -20 * t + 10) * std::sin((20 * t - 11.125f) * c5)) / 2 + 1;
    }
    if (fam == kFamBounce)
        return t < 0.5f ? (1 - InBounce(1 - 2 * t)) / 2
                        : (1 + OutBounce(2 * t - 1)) / 2;
    return t < 0.5f ? EaseIn(fam, t * 2) / 2
                    : 1 - EaseIn(fam, (1 - t) * 2) / 2;
}

std::string UnquoteNumber(const std::string &s) {
    // Some script serializers add one extra pair of quotes around numeric
    // attributes. Accept that representation without changing ordinary values.
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\'')))
        return s.substr(1, s.size() - 2);
    return s;
}

float ToF(const std::string &s, float def = 0) {
    const std::string value = UnquoteNumber(s);
    try { return value.empty() ? def : std::stof(value); } catch (...) { return def; }
}

int ToI(const std::string &s, int def = 0) {
    const std::string value = UnquoteNumber(s);
    try { return value.empty() ? def : std::stoi(value); } catch (...) { return def; }
}
} // namespace

Compositor::~Compositor() {
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_stop_ = true;
        decode_jobs_.clear();
    }
    decode_cv_.notify_all();
    decode_barrier_cv_.notify_all();
    for (auto &worker : decode_pool_)
        if (worker.joinable()) worker.join();
    decode_pool_.clear();
    ClearFontCache();
}


const Compositor::TextRules &Compositor::RulesFor(const std::string &id) const {
    static const TextRules kEmpty;
    const auto it = text_rules_.find(id);
    return it == text_rules_.end() ? kEmpty : it->second;
}
bool Compositor::IsProhibitHead(uint32_t cp, const TextRules &r) const {
    return r.prohibit_head.empty() ? ProhibitLineStart(cp) : r.prohibit_head.count(cp) != 0;
}
bool Compositor::IsProhibitFoot(uint32_t cp, const TextRules &r) const {
    return r.prohibit_foot.empty() ? ProhibitLineEnd(cp) : r.prohibit_foot.count(cp) != 0;
}
bool Compositor::IsWordpart(uint32_t cp, const TextRules &r) const {
    return r.wordparts.count(cp) != 0;
}

namespace {
std::vector<uint32_t> DecodeUtf8Codepoints(const std::string &s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) { cp = c & 0x07; n = 4; }
        else if (c >= 0xE0) { cp = c & 0x0F; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
        for (size_t k = 1; k < n && i + k < s.size(); ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}
} // namespace

void Compositor::SetProhibitRules(const std::string &id, const std::string &head,
                                  const std::string &foot) {
    TextRules &r = text_rules_[id];
    r.prohibit_head.clear();
    r.prohibit_foot.clear();
    for (uint32_t cp : DecodeUtf8Codepoints(head)) r.prohibit_head.insert(cp);
    for (uint32_t cp : DecodeUtf8Codepoints(foot)) r.prohibit_foot.insert(cp);
}
void Compositor::SetWordparts(const std::string &id, const std::string &parts) {
    TextRules &r = text_rules_[id];
    r.wordparts.clear();
    for (uint32_t cp : DecodeUtf8Codepoints(parts)) r.wordparts.insert(cp);
}
void Compositor::SetIndentRules(const std::string &id, const std::string &pair,
                                int range, bool nest) {
    TextRules &r = text_rules_[id];
    r.indent_pair = pair;
    r.indent_range = range;
    r.indent_nest = nest;
}

void Compositor::SetLayerMesh(const std::string &id, const std::vector<float> &vertices) {
    if (id.empty()) return;
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        if (l.mesh != vertices) { l.mesh = vertices; ++revision_; }
    }
}

bool Compositor::SetLayerAffine(const std::string& id, float a, float b, float c, float d,
                               float tx, float ty) {
    if(!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) ||
       !std::isfinite(d) || !std::isfinite(tx) || !std::isfinite(ty))return false;
    if(const uint32_t found=FindLayer(id);found!=kNoLayer) {
        auto& l=layers_[found];
        if(!l.affine || l.affine_a!=a || l.affine_b!=b || l.affine_c!=c || l.affine_d!=d ||
           l.x!=tx || l.y!=ty || !l.own_pos) {
            l.affine=true;l.affine_a=a;l.affine_b=b;l.affine_c=c;l.affine_d=d;
            l.x=tx;l.y=ty;l.own_pos=true;++revision_;
        }
        return true;
    }
    return false;
}

bool Compositor::ClearLayerAffine(const std::string& id) {
    if(const uint32_t found=FindLayer(id);found!=kNoLayer) {
        auto& l=layers_[found];
        if(l.affine){l.affine=false;++revision_;}
        return true;
    }
    return false;
}

void Compositor::SetLayerStageMask(const std::string &id, uint32_t texture) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        if (l.effect.stage_mask == texture) return;
        l.effect.stage_mask = texture;
        ++revision_;
    }
}

void Compositor::SetLayerPaint(const std::string &id, int paint) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        if (l.effect.paint == paint) return;
        l.effect.paint = paint;
        ++revision_;
    }
}

void Compositor::SetLayerEmoteTree(const std::string &id, bool on) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        if (l.effect.emote_tree == on) return;
        l.effect.emote_tree = on;
        ++revision_;
    }
}

void Compositor::SetVideoSource(const std::string& id, const std::string& file, bool loop) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto& l = layers_[found];
        l.video_file = file; l.video_loop = loop; l.video_companion = false;
        ++revision_;
    }
}

void Compositor::SetVideoCompanion(const std::string& id) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        layers_[found].video_companion = true;
        ++revision_;
    }
}

bool Compositor::SetLayerAnchorCenter(const std::string &id) {
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        l.ax = l.tex_w * 0.5f;
        l.ay = l.tex_h * 0.5f;
        return true;
    }
    return false;
}

void Compositor::DiscardTransitionFrame() {
    trans_active_ = false;
    trans_have_frame_ = false;
    trans_start_ms_ = 0;
    trans_time_ms_ = 0;
    ++revision_;
}

void Compositor::SetProps(const std::string &id,
                          const std::map<std::string, std::string> &attrs) {
    ++revision_;
#if defined(ARTC_HAS_GLES)
    if (auto mask = attrs.find("intermediate_render_mask"); mask != attrs.end())
        LoadMask(mask->second);
#endif
    uint32_t idx = FindLayer(id);
    if (idx == kNoLayer) {
        // lyprop may target a pure group layer never created by lyc — materialize
        // it as a texture-less holder so children inherit its transform.
        Layer g;
        g.id = id;
        g.visible = true;
        g.z = 0;
        idx = PushLayer(std::move(g));
    }
    Layer &l = layers_[idx];
    l.effect.Set(attrs);
    if (attrs.count("rotate") || attrs.count("xscale") || attrs.count("yscale") ||
        attrs.count("zoom") || attrs.count("reversex") || attrs.count("reversey"))
        l.affine = false;
    if (const auto zoom = attrs.find("zoom"); zoom != attrs.end())
        l.sx = l.sy = ToF(zoom->second, 100) / 100.f;
    for (const auto &kv : attrs) {
        if (kv.first == "x" || kv.first == "left") { l.x = ToF(kv.second); l.own_pos = true; }
        else if (kv.first == "y" || kv.first == "top") { l.y = ToF(kv.second); l.own_pos = true; }
        else if (kv.first == "w") { l.w = ToF(kv.second); }
        else if (kv.first == "h") l.h = ToF(kv.second);
        else if (kv.first == "alpha") {
            const float a = ToF(kv.second, 255);
            l.alpha = std::clamp(a / 255.0f, 0.0f, 1.0f);   // script uses 0-255
        }
        else if (kv.first == "rotate") l.rotate = ToF(kv.second);
        else if (kv.first == "reversex") l.reverse_x = ToF(kv.second) != 0;
        else if (kv.first == "reversey") l.reverse_y = ToF(kv.second) != 0;
        else if (kv.first == "anchorx") l.ax = ToF(kv.second);
        else if (kv.first == "xscale") { const float v = ToF(kv.second, 100); l.sx = v / 100.0f; }
        else if (kv.first == "yscale") { const float v = ToF(kv.second, 100); l.sy = v / 100.0f; }
        else if (kv.first == "ownpos") l.own_pos = true;
        else if (kv.first == "anchory") l.ay = ToF(kv.second);
        else if (kv.first == "visible") l.visible = (kv.second != "0");
        else if (kv.first == "z") l.z = ToI(kv.second);
        else if (kv.first == "draggable") l.draggable = (kv.second != "0");
        else if (kv.first == "clickablethreshold") {
            // 0-255 alpha threshold for hit testing (0 = rect only).
            const int t = ToI(kv.second);
            l.clickable_threshold = t < 0 ? 0 : (t > 255 ? 255 : t);
        }
        else if (kv.first == "dragarea") {
            // {left, top, right, bottom} — offsets in stage units
            if (std::sscanf(kv.second.c_str(), "%f,%f,%f,%f",
                            &l.drag_l, &l.drag_t, &l.drag_r, &l.drag_b) == 4) {
                l.has_dragarea = true;
            }
        }
        else if (kv.first == "clip") {
            // "x,y,w,h" — the original splits on commas into exactly four
            // segments and atof's each (0x140114c0f), storing
            // {l, t, w, h, right=l+w-1, bottom=t+h-1} with no positivity
            // or render-mode gate. We keep the normalized-UV form.
            float cx = 0, cy = 0, cw = 0, chh = 0;
            const char *cs = kv.second.c_str();
            char *ce = nullptr;
            bool parsed = true;
            float vals[4];
            for (int k = 0; k < 4; ++k) {
                vals[k] = std::strtof(cs, &ce);
                if (ce == cs) { parsed = false; break; }
                cs = ce;
                if (k < 3) {
                    if (*cs != ',') { parsed = false; break; }
                    ++cs;
                }
            }
            if (parsed && *cs != '\0') parsed = false;
            if (parsed) { cx = vals[0]; cy = vals[1]; cw = vals[2]; chh = vals[3]; }
            if (parsed && cw > 0 && chh > 0) {
                if (l.tex_w > 0 && l.tex_h > 0) {
                    l.pending_clip.clear();
                    l.u0 = (float)cx / l.tex_w;        l.v0 = (float)cy / l.tex_h;
                    l.u1 = (float)(cx + cw) / l.tex_w; l.v1 = (float)(cy + chh) / l.tex_h;
                    l.w = (float)cw;   // clip defines the displayed sub-image size
                    l.h = (float)chh;
                } else {
                    // No image yet (a format whose header we cannot peek):
                    // remember it so the decoded size can apply the crop.
                    l.pending_clip = kv.second;
                }
            }
        }
    }
    l.z = 0;   // leading id number is the authoritative z
}

void Compositor::SetEmoteNodeProps(const std::string &id, bool visible) {
    uint32_t idx = FindLayer(id);
    bool created = false;
    if (idx == kNoLayer) {
        Layer g;
        g.id = id;
        g.visible = visible;
        g.z = 0;
        idx = PushLayer(std::move(g));
        created = true;
    }
    Layer &l = layers_[idx];
    const bool changed = created || l.x != 0.f || l.y != 0.f || !l.own_pos ||
                         l.rotate != 0.f || l.sx != 1.f || l.sy != 1.f ||
                         l.reverse_x || l.reverse_y || l.ax != 0.f || l.ay != 0.f ||
                         l.alpha != 1.f || l.visible != visible || l.affine;
    if (!changed) return;
    l.x = 0.f; l.y = 0.f; l.own_pos = true;
    l.rotate = 0.f; l.sx = 1.f; l.sy = 1.f;
    l.reverse_x = false; l.reverse_y = false;
    l.ax = 0.f; l.ay = 0.f;
    l.alpha = 1.f; l.visible = visible;
    l.affine = false; l.z = 0;
    ++revision_;
}

void Compositor::SetEmoteShapeProps(const std::string &id, float alpha_01, bool visible) {
    const float a = std::clamp(alpha_01, 0.0f, 1.0f);
    uint32_t idx = FindLayer(id);
    bool created = false;
    if (idx == kNoLayer) {
        Layer g;
        g.id = id;
        g.visible = visible;
        g.z = 0;
        idx = PushLayer(std::move(g));
        created = true;
    }
    Layer &l = layers_[idx];
    const bool changed = created || l.alpha != a || l.visible != visible ||
                         l.ax != 0.f || l.ay != 0.f;
    if (!changed) return;
    l.alpha = a; l.visible = visible;
    l.ax = 0.f; l.ay = 0.f;
    l.z = 0;
    ++revision_;
}

void Compositor::SetEmotePartProps(const std::string &id, bool visible, float alpha_01,
                                   float grayscale, const std::string &blend, uint32_t multiply) {
    const float a = std::clamp(alpha_01, 0.0f, 1.0f);
    const float gs = std::clamp(grayscale, 0.0f, 1.0f);
    static const std::string kNormal("normal");
    const std::string &eff_blend = blend.empty() ? kNormal : blend;
    const uint32_t mult = multiply & 0xFFFFFFu;
    uint32_t idx = FindLayer(id);
    bool created = false;
    if (idx == kNoLayer) {
        Layer g;
        g.id = id;
        g.visible = visible;
        g.z = 0;
        idx = PushLayer(std::move(g));
        created = true;
    }
    Layer &l = layers_[idx];
    const bool changed = created || l.visible != visible || l.ax != 0.f || l.ay != 0.f ||
                         l.alpha != a || l.effect.grayscale != gs ||
                         l.effect.blend != eff_blend || l.effect.multiply != mult;
    if (!changed) return;
    l.visible = visible;
    l.ax = 0.f; l.ay = 0.f;
    l.alpha = a;
    l.effect.grayscale = gs;
    l.effect.blend = eff_blend;
    l.effect.multiply = mult;
    l.z = 0;
    ++revision_;
}

void Compositor::SetEmoteContainerProps(const std::string &id, float left, float top,
                                        float rotate, float xscale_pct, float yscale_pct,
                                        float alpha_01, bool visible, bool reverse_x) {
    const float sx = xscale_pct / 100.0f;
    const float sy = yscale_pct / 100.0f;
    const float a = std::clamp(alpha_01, 0.0f, 1.0f);
    uint32_t idx = FindLayer(id);
    bool created = false;
    if (idx == kNoLayer) {
        Layer g;
        g.id = id;
        g.visible = visible;
        g.z = 0;
        idx = PushLayer(std::move(g));
        created = true;
    }
    Layer &l = layers_[idx];
    const bool changed = created || l.x != left || l.y != top || !l.own_pos ||
                         l.rotate != rotate || l.sx != sx || l.sy != sy ||
                         l.alpha != a || l.visible != visible ||
                         l.reverse_x != reverse_x || l.affine;
    if (!changed) return;
    l.x = left; l.y = top; l.own_pos = true;
    l.rotate = rotate; l.sx = sx; l.sy = sy;
    l.alpha = a; l.visible = visible;
    l.reverse_x = reverse_x; l.affine = false;
    l.z = 0;
    ++revision_;
}

void Compositor::SetMessageLayered(const std::string& id, bool layered) {
    if (id.empty()) return;
    SetProps(id, {});
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        layers_[found].message_overlay = !layered;
    }
}

void Compositor::SetTextTween(const std::string& id, const std::map<std::string, std::string>& attrs) {
    if (id.empty()) return;
    const auto get = [&](const char* key) { const auto it=attrs.find(key); return it==attrs.end() ? std::string() : it->second; };
    if (get("type") != "in") return;
    SetProps(id, {});
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto& l = layers_[found];
        if (get("mode") == "init") l.text_in.clear();
        else if (get("mode") == "add") {
            const auto param=get("param");
            if (param=="alpha" || param=="left" || param=="top")
                l.text_in.push_back({param, std::max(0.f,ToF(get("delay"))),
                    std::max(0.f,ToF(get("time"))), ToF(get("diff")), ParseEase(get("ease"))});
        }
    }
}

void Compositor::SetGlyphTimes(Layer& l, std::vector<TextGlyph>& glyphs, const std::string& text) {
    const bool append=text.compare(0,l.text.size(),l.text)==0;
    std::map<size_t,double> old_times;
    if(append) for(const auto& g:l.glyphs) old_times[g.order]=g.start_ms;
    double delay=0;
    for(const auto& t:l.text_in) delay=std::max(delay,t.delay_ms);
    const size_t first_new=old_times.empty() ? 0 : old_times.rbegin()->first+1;
    const double next=old_times.empty() ? now_ms_ : std::max(now_ms_,old_times.rbegin()->second+delay);
    for(auto& g:glyphs) {
        const auto old=old_times.find(g.order);
        g.start_ms=old!=old_times.end() ? old->second : next+(g.order-first_new)*delay;
    }
    l.glyphs=std::move(glyphs); l.text=text;
}

double Compositor::TextEnd(const Layer& l) {
    if (l.text_in.empty() || l.glyphs.empty()) return 0;
    double duration=0;
    for(const auto& tw:l.text_in) duration=std::max(duration,tw.time_ms);
    double end=0;
    for(const auto& g:l.glyphs) end=std::max(end,g.start_ms+duration);
    return end;
}

double Compositor::PendingTextMs(double now_ms) const {
    double end=now_ms;
    for(const auto& l:layers_) {
        // TextEnd()==0 for layers without text tweens or glyphs (every E-mote
        // part): skip their ancestor walk. For now_ms<0 a visible layer would
        // still contribute max(now,0), so keep the full path there.
        if(now_ms>=0 && (l.text_in.empty() || l.glyphs.empty()))continue;
        float x,y,a; bool visible;
        EffectiveRect(l,&x,&y,&a,&visible);
        if(visible && a>0) end=std::max(end,TextEnd(l));
    }
    return end-now_ms;
}

bool Compositor::FinishText(double now_ms) {
    bool changed=false;
    for(auto& l:layers_) {
        if(now_ms>=0 && (l.text_in.empty() || l.glyphs.empty()))continue;
        float x,y,a; bool visible;
        EffectiveRect(l,&x,&y,&a,&visible);
        const double remaining=TextEnd(l)-now_ms;
        if (!visible || a<=0 || remaining<=0) continue;
        for(auto& g:l.glyphs) g.start_ms-=remaining;
        changed=true;
    }
    if(changed) ++revision_;
    return changed;
}

bool Compositor::ReadParam(const Layer &l, const std::string &param, float *v) {
    if (param == "alpha") { *v = l.alpha * 255.0f; return true; }
    if (param == "left" || param == "x") { *v = l.x; return true; }
    if (param == "top" || param == "y") { *v = l.y; return true; }
    if (param == "xscale") { *v = l.sx * 100.0f; return true; }
    if (param == "yscale") { *v = l.sy * 100.0f; return true; }
    if (param == "zoom") { *v = l.sx * 100.0f; return true; }
    if (param == "rotate") { *v = l.rotate; return true; }
    if (param == "w") { *v = l.w; return true; }
    if (param == "h") { *v = l.h; return true; }
    return false;
}

bool Compositor::ApplyParam(Layer &l, const std::string &param, float v) {
    if(param=="xscale" || param=="yscale" || param=="zoom" || param=="rotate")l.affine=false;
    if (param == "alpha") { l.alpha = std::clamp(v / 255.0f, 0.0f, 1.0f); return true; }
    if (param == "left" || param == "x") { l.x = v; l.own_pos = true; return true; }
    if (param == "top" || param == "y") { l.y = v; l.own_pos = true; return true; }
    if (param == "xscale") { l.sx = v / 100.0f; return true; }
    if (param == "yscale") { l.sy = v / 100.0f; return true; }
    if (param == "zoom") { l.sx = l.sy = v / 100.0f; return true; }
    if (param == "rotate") { l.rotate = v; return true; }
    if (param == "w") { l.w = v; return true; }
    if (param == "h") { l.h = v; return true; }
    return false;
}

void Compositor::AddTween(const std::string &id,
                          const std::map<std::string, std::string> &attrs, double now_ms) {
    auto get = [&](const char *k) -> std::string {
        const auto it = attrs.find(k);
        return it == attrs.end() ? std::string() : it->second;
    };
    std::string param = get("param");
    // `param` missing: the animated property is whichever known key carries
    // a "from,to" pair (tween{ id, alpha="255,0" } style).
    if (param.empty()) {
        for (const char *k : {"alpha", "left", "top", "x", "y", "xscale", "yscale", "zoom", "rotate", "w", "h"}) {
            if (attrs.count(k)) { param = k; break; }
        }
    }
    if (param.empty()) return;
    Tween tw;
    tw.id = id;
    tw.param = param;
    tw.attrs = attrs;
    tw.time_ms = std::max(0.0f, ToF(get("time"), 0));
    tw.delay_ms = std::max(0.0f, ToF(get("delay"), 0));
    const int loop = static_cast<int>(ToF(get("loop"), 0));
    const int yoyo = static_cast<int>(ToF(get("yoyo"), 0));
    tw.repeat = std::max(-1, loop != 0 ? loop : yoyo);
    tw.yoyo = loop == 0 && yoyo != 0;
    tw.ease = ParseEase(get("ease"));
    tw.start_ms = now_ms;
    // from/to: explicit attrs win; else "<param>=a,b"; else current -> to.
    const std::string from = get("from"), to = get("to");
    const std::string pair = get(param.c_str());
    const size_t comma = pair.find(',');
    if (!to.empty()) tw.to = ToF(to);
    else if (comma != std::string::npos) tw.to = ToF(pair.substr(comma + 1));
    else tw.to = ToF(pair);
    if (!from.empty()) { tw.from = ToF(from); tw.from_current = false; }
    else if (comma != std::string::npos) { tw.from = ToF(pair.substr(0, comma)); tw.from_current = false; }
    // Completion action: `delete` (non-"0" removes the layer), a calllua
    // handler with `function`, or a file/label jump.
    const std::string del = get("delete");
    tw.delete_layer = !del.empty() && del != "0";
    tw.handler = get("handler");
    tw.function = get("function");
    tw.file = get("file");
    tw.label = get("label");
    if (collecting_tweens_) { tween_set_.push_back(tw); return; }
    // The original never cancels a same-attribute tween (its handler has no
    // stop call): scripts delete explicitly before restarting, and a
    // "fade out, wait, fade in" pair relies on both being alive.
    QueueTween(tw, false);
    // The original writes `from` on every frame, including the delay window
    // (0x1400ee5b0), so a delayed fade-in starts from its declared value.
    if (!tw.from_current && tw.delay_ms > 0) {
        if (const uint32_t found = FindLayer(tw.id); found != kNoLayer) {
            ApplyParam(layers_[found], tw.param, tw.from);
            ++revision_;
        }
    }
}

double Compositor::Tween::Duration() const {
    if (time_ms <= 0) return delay_ms;
    return repeat < 0 ? std::numeric_limits<double>::infinity() :
        delay_ms + time_ms * (1.0 + repeat);
}

float Compositor::Tween::FinalValue() const {
    return yoyo && repeat >= 0 && (repeat & 1) ? from : to;
}

void Compositor::QueueTween(Tween tw, bool replace) {
    if (replace) {
        tweens_.erase(std::remove_if(tweens_.begin(), tweens_.end(), [&](const Tween& old) {
            return old.id == tw.id && old.param == tw.param;
        }), tweens_.end());
    }
    if (FindLayer(tw.id) == kNoLayer) {
        Layer g; g.id = tw.id;
        PushLayer(std::move(g));
    }
    // Even zero-duration segments enter the queue, so a later segment can
    // resolve its implicit start from the preceding segment's final value.
    tweens_.push_back(tw);
    ++revision_;
}

std::vector<Compositor::TweenCompletion> Compositor::TakeFinishedTweens() {
    std::vector<TweenCompletion> out;
    out.swap(finished_tweens_);
    return out;
}

void Compositor::BeginTweenSet() {
    if (!collecting_tweens_) { collecting_tweens_ = true; tween_set_.clear(); }
}

void Compositor::EndTweenSet(double now_ms) {
    if (!collecting_tweens_) return;
    collecting_tweens_ = false;
    std::map<std::pair<std::string,std::string>, double> ends;
    for (auto tw : tween_set_) {
        const auto key = std::make_pair(tw.id, tw.param);
        const auto previous = ends.find(key);
        tw.start_ms = previous == ends.end() ? now_ms : previous->second;
        ends[key] = tw.start_ms + tw.Duration();
        QueueTween(tw, previous == ends.end());
    }
    tween_set_.clear();
}

void Compositor::DeleteTweens(const std::string &id) {
    const std::string prefix = id + ".";
    for (auto it = tweens_.begin(); it != tweens_.end();) {
        if (it->id == id || it->id.compare(0, prefix.size(), prefix) == 0) {
            // cancel = jump to the end value (the framework deletes tweens
            // once their visual purpose is served, e.g. reveal done) and run
            // the completion action: the original's cancel path goes through
            // the same vtable slot (+0x18 = 0x1400ee520) that fires +0x78.
            const auto& ix = IdIndex();
            for (uint32_t f = FindLayer(it->id); f != kNoLayer; f = ix.next_same[f])
                ApplyParam(layers_[f], it->param, it->FinalValue());
            if (it->delete_layer || !it->handler.empty() || !it->file.empty() ||
                !it->label.empty()) {
                TweenCompletion done;
                done.id = it->id;
                done.param = it->param;
                done.handler = it->handler;
                done.function = it->function;
                done.file = it->file;
                done.label = it->label;
                done.delete_layer = it->delete_layer;
                done.attrs = it->attrs;
                finished_tweens_.push_back(std::move(done));
            }
            it = tweens_.erase(it);
            ++revision_;
        } else {
            ++it;
        }
    }
}

void Compositor::SetAnimeFrame(const std::string &id, const std::string &mode,
                               const std::string &file, int time_ms, int loop,
                               const std::map<std::string, std::string> &props,
                               double now_ms) {
    if (id.empty()) return;
    ++revision_;
    AnimeState &st = anime_[id];
    if (mode == "init") {
        st = AnimeState();
        st.loop = loop;
        st.frames.push_back({static_cast<double>(time_ms), file, props});
        if (!file.empty()) LoadImage(id, file);
        if (!props.empty()) SetProps(id, props);
        st.active_file = file;
        st.active_index = 0;
    } else if (mode == "add") {
        st.frames.push_back({static_cast<double>(time_ms), file, props});
    } else if (mode == "end") {
        std::stable_sort(st.frames.begin(), st.frames.end(),
                         [](const AnimeFrame &a, const AnimeFrame &b) {
                             return a.time_ms < b.time_ms;
                         });
        st.total_ms = time_ms > 0 ? time_ms
                     : (st.frames.empty() ? 0 : st.frames.back().time_ms);
        st.start_ms = now_ms;
        st.active_index = -1;
        st.active_file.clear();
        bool changed = false;
        AdvanceAnime(now_ms, &changed);
    }
}

void Compositor::AdvanceAnime(double now_ms, bool *changed) {
    std::vector<std::string> gone;
    for (auto &entry : anime_) {
        AnimeState &st = entry.second;
        if (st.frames.empty() || st.total_ms <= 0) continue;
        if (FindLayer(entry.first) == kNoLayer) { gone.push_back(entry.first); continue; }
        const double elapsed = now_ms - st.start_ms;
        double t;
        if (st.loop < 0) {
            t = elapsed > 0 ? std::fmod(elapsed, st.total_ms) : 0;
        } else {
            // The original counts *extra* loops: the counter starts at N and
            // is decremented after each completed play, stopping when it hits
            // zero (0x140154fa2: >0 decrement+restart, ==0 return). N=0 plays
            // once, N=1 plays twice, so total plays = N+1.
            const double rounds = static_cast<double>(st.loop) + 1.0;
            if (elapsed >= st.total_ms * rounds) t = st.total_ms; // hold last
            else t = elapsed > 0 ? std::fmod(elapsed, st.total_ms) : 0;
        }
        int index = 0;
        for (size_t i = 0; i < st.frames.size(); ++i)
            if (st.frames[i].time_ms <= t) index = static_cast<int>(i);
        if (index == st.active_index) continue;
        const AnimeFrame &f = st.frames[index];
        if (!f.file.empty() && f.file != st.active_file) {
            LoadImage(entry.first, f.file);
            st.active_file = f.file;
        }
        if (!f.props.empty()) SetProps(entry.first, f.props);
        st.active_index = index;
        if (changed) *changed = true;
    }
    for (const auto &id : gone) anime_.erase(id);
}

bool Compositor::Update(double now_ms) {
    bool changed = PendingTextMs(now_ms_) > 0;
    now_ms_ = now_ms;
    for (auto it = tweens_.begin(); it != tweens_.end();) {
        Tween &tw = *it;
        const double since = now_ms - tw.start_ms;
        if (since < tw.delay_ms) { ++it; continue; }
        Layer *target = nullptr;
        if (const uint32_t found = FindLayer(tw.id); found != kNoLayer) target = &layers_[found];
        if (!target) { it = tweens_.erase(it); continue; }
        if (!tw.started) {
            tw.started = true;
            if (tw.from_current) {
                float cur = tw.to;
                if (ReadParam(*target, tw.param, &cur)) tw.from = cur;
            }
        }
        const double run = since - tw.delay_ms;
        const bool done = tw.time_ms <= 0 ||
            (tw.repeat >= 0 && run >= tw.time_ms * (1.0 + tw.repeat));
        float v = tw.FinalValue();
        if (!done) {
            const double cycle = std::floor(run / tw.time_ms);
            const float t = static_cast<float>(std::fmod(run, tw.time_ms) / tw.time_ms);
            const bool reverse = tw.yoyo && std::fmod(cycle, 2.0) >= 1.0;
            const float from = reverse ? tw.to : tw.from;
            const float to = reverse ? tw.from : tw.to;
            v = from + (to - from) * ApplyEase(tw.ease, t);
        }
        ApplyParam(*target, tw.param, v);
        changed = true;
        if (done) {
            if (tw.delete_layer || !tw.handler.empty() || !tw.file.empty() ||
                !tw.label.empty()) {
                TweenCompletion done;
                done.id = tw.id;
                done.param = tw.param;
                done.handler = tw.handler;
                done.function = tw.function;
                done.file = tw.file;
                done.label = tw.label;
                done.delete_layer = tw.delete_layer;
                done.attrs = tw.attrs;
                finished_tweens_.push_back(std::move(done));
            }
            it = tweens_.erase(it);
        } else {
            ++it;
        }
    }
    if (trans_active_) {
        if (now_ms - trans_start_ms_ >= trans_time_ms_) trans_active_ = false;
        changed = true;   // the overlay fades every frame (or just went away)
    }
    AdvanceAnime(now_ms, &changed);
    if (changed) ++revision_;
    return changed;
}

double Compositor::PendingAnimationMs(double now_ms) const {
    return PendingAnimationMsImpl(now_ms, false);
}

double Compositor::PendingBlockingAnimationMs(double now_ms) const {
    return PendingAnimationMsImpl(now_ms, true);
}

double Compositor::PendingAnimationMsImpl(double now_ms, bool blocking_only) const {
    double remain = 0;
    for (const Tween &tw : tweens_) {
        const double duration = tw.Duration();
        // A zero-time segment still has a finite delay even with loop=-1.
        // Skip actual endless motion, not every negative repeat declaration.
        if (blocking_only && std::isinf(duration)) continue;
        const double end = tw.start_ms + duration;
        if (end - now_ms > remain) remain = end - now_ms;
    }
    if (trans_active_) {
        const double end = trans_start_ms_ + trans_time_ms_;
        if (end - now_ms > remain) remain = end - now_ms;
    }
    return remain < 0 ? 0 : remain;
}

std::string Compositor::DescribeDrawList(size_t max_layers) const {
    std::vector<const Layer *> sorted;
    DrawOrderScratch scratch;
    BuildDrawList(sorted,scratch);
    std::string out = "layers=" + std::to_string(layers_.size()) +
                      " tweens=" + std::to_string(tweens_.size()) +
                      " trans=" + std::to_string(trans_active_ ? 1 : 0) + " |";
    size_t n = 0;
    const TransformCache transforms(*this);
    for (const Layer *l : sorted) {
        float ex, ey, ew, eh, ea; bool ev;
        EffectiveRect(*l, &ex, &ey, &ew, &eh, &ea, &ev);
        if (!ev || !l->texture) continue;
        if (n++ >= max_layers) { out += " ..."; break; }
        char buf[160];
        std::snprintf(buf, sizeof(buf), " %s[%s](%d,%d %dx%d a=%.2f)", l->id.c_str(),
                      KindName(KindOf(*l)), (int)ex, (int)ey, (int)ew, (int)eh, ea);
        out += buf;
    }
    return out;
}

std::vector<std::string> Compositor::HitLayers(float x, float y) const {
    std::vector<const Layer*> sorted;DrawOrderScratch scratch;
    BuildDrawList(sorted,scratch);
    std::vector<std::string> ids;
    ids.reserve(sorted.size());
    const TransformCache transforms(*this);
    for(auto it=sorted.rbegin();it!=sorted.rend();++it)
        if(ContainsPoint(**it,x,y))ids.push_back((*it)->id);
    return ids;
}

Compositor::LayerInfo Compositor::GetLayerInfo(const std::string &id) const {
    LayerInfo info;
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        const Layer &l = layers_[found];
        info.found = true;
        info.left = l.x;
        info.top = l.y;
        info.width = l.w;
        info.height = l.h;
        info.draggable = l.draggable;
        info.has_dragarea = l.has_dragarea;
        info.drag_l = l.drag_l;
        info.drag_t = l.drag_t;
        info.drag_r = l.drag_r;
        info.drag_b = l.drag_b;
        info.xscale = l.sx * 100.0f;
        info.yscale = l.sy * 100.0f;
        info.rotate = l.rotate;
        info.alpha = l.alpha * 255.0f;
        info.anchorx = l.ax;
        info.anchory = l.ay;
        info.source_file = l.source_file;
    }
    return info;
}

void Compositor::DumpRects() {
    for (const Layer &l : layers_) {
        if (!l.visible || !l.texture) continue;
        if (!dumped_.insert(l.id).second) continue;
        float ex, ey, ea; bool ev;
        EffectiveRect(l, &ex, &ey, &ea, &ev);
        if (!ev) continue;
        Log(kLogInfo, "rect: " + l.id + " x=" + std::to_string(ex) +
                          " y=" + std::to_string(ey) + " w=" + std::to_string(l.w) +
                          " h=" + std::to_string(l.h) + " z=" + std::to_string(l.z) +
                          " a=" + std::to_string(ea));
    }
}

#if defined(ARTC_HAS_GLES)

namespace {
const char *kVs = R"(attribute vec2 a_pos;
attribute vec2 a_uv;
attribute float a_opacity;
uniform vec2 u_screen;
uniform float u_top_down;
varying vec2 v_uv;
varying float v_opacity;
void main() {
    vec2 clip = vec2(a_pos.x / u_screen.x * 2.0 - 1.0,
                     1.0 - a_pos.y / u_screen.y * 2.0);
    clip.y=mix(clip.y,-clip.y,u_top_down);
    gl_Position = vec4(clip, 0.0, 1.0);
    v_uv = a_uv;
    v_opacity = a_opacity;
})";

const char *kFs = R"(precision mediump float;
varying vec2 v_uv;
varying float v_opacity;
uniform sampler2D u_tex;
uniform float u_alpha;
void main() {
    vec4 c = texture2D(u_tex, v_uv);
    gl_FragColor = vec4(c.rgb, c.a * u_alpha * v_opacity);
})";

// KrKr2-Next: [trans] overlay — the previous frame fades out over the new
// layer state. Plain fade uses u_t; rule transitions threshold the rule
// image (dark pixels change first) with a `vague` soft edge.
const char *kTransFs = R"(precision mediump float;
varying vec2 v_uv;
uniform sampler2D u_tex;
uniform sampler2D u_rule;
uniform float u_t;
uniform float u_vague;
uniform int u_use_rule;
void main() {
    vec4 c = texture2D(u_tex, v_uv);
    float a;
    if (u_use_rule == 1) {
        float r = texture2D(u_rule, vec2(v_uv.x, 1.0 - v_uv.y)).r;
        float edge = mix(-u_vague, 1.0 + u_vague, u_t);
        // Linear transition ramp matching HENPRI.exe rule blend (0x1401190ff).
        a = clamp((r - (edge - u_vague)) / max(2.0 * u_vague, 0.0001), 0.0, 1.0);
    } else {
        a = 1.0 - u_t;
    }
    gl_FragColor = vec4(c.rgb, c.a * a);
})";

// GPU YUV420P (+ optional *_m.ogv raw Y-luma alpha mask) fragment shader.
// Compatible with Desktop GL 4.1 Core, GLES3, and GLES2 via ShaderSourceForBackend().
const char *kYuvFs = R"(precision mediump float;
varying vec2 v_uv;
varying float v_opacity;
uniform sampler2D u_tex_y;
uniform sampler2D u_tex_u;
uniform sampler2D u_tex_v;
uniform sampler2D u_tex_mask;
uniform mat3 u_yuv_mat;
uniform vec3 u_yuv_offset;
uniform vec2 u_uv_scale;
uniform float u_alpha;
uniform float u_has_mask;
void main() {
    vec2 cuv = v_uv * u_uv_scale;
    vec3 yuv = vec3(texture2D(u_tex_y, v_uv).r,
                    texture2D(u_tex_u, cuv).r,
                    texture2D(u_tex_v, cuv).r);
    vec3 rgb = clamp(u_yuv_mat * (yuv - u_yuv_offset), 0.0, 1.0);
    float mask_a = mix(1.0, texture2D(u_tex_mask, v_uv).r, u_has_mask);
    gl_FragColor = vec4(rgb, mask_a * u_alpha * v_opacity);
})";

// Artemis layer ids sort by their leading integer ("600.4.0" → 600,
// "1.80.mw" → 1, "-273" → -273); non-numeric ids keep insertion order.
uint32_t CompileShader(uint32_t type, const char *src, const GlCaps &caps) {
    const ShaderStage stage =
        (type == GL_VERTEX_SHADER) ? ShaderStage::Vertex : ShaderStage::Fragment;
    const std::string code = ShaderSourceForBackend(src, caps, stage);
    const char *text = code.c_str();
    uint32_t s = glCreateShader(type);
    glShaderSource(s, 1, &text, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        Log(kLogError, std::string("compositor: shader compile failed: ") + log);
    }
    return s;
}
} // namespace

bool Compositor::InitGl() {
    if (gl_ready_) return true;
    caps_ = GlCaps::Detect();
    {
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        Log(kLogInfo, std::string("compositor: GL=") + (ver ? ver : "unknown") +
                          " core=" + (caps_.is_core_profile ? "1" : "0") +
                          " es3=" + (caps_.is_es3 ? "1" : "0") +
                          " glsl=" + std::to_string(caps_.glsl_version) +
                          " mrt=" + std::to_string(caps_.max_color_attachments) +
                          " units=" + std::to_string(caps_.max_texture_units));
    }
    quad_stream_.Init(caps_);

    prog_.program = glCreateProgram();
    uint32_t vs = CompileShader(GL_VERTEX_SHADER, kVs, caps_);
    uint32_t fs = CompileShader(GL_FRAGMENT_SHADER, kFs, caps_);
    glAttachShader(prog_.program, vs);
    glAttachShader(prog_.program, fs);
    glBindAttribLocation(prog_.program,0,"a_pos");
    glBindAttribLocation(prog_.program,1,"a_uv");
    glBindAttribLocation(prog_.program,2,"a_opacity");
    glLinkProgram(prog_.program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    {
        GLint linked = 0;
        glGetProgramiv(prog_.program, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[1024] = {};
            glGetProgramInfoLog(prog_.program, sizeof(log), nullptr, log);
            Log(kLogError, std::string("compositor: base shader link failed: ") + log);
        }
    }
    prog_.a_pos = glGetAttribLocation(prog_.program, "a_pos");
    prog_.a_uv = glGetAttribLocation(prog_.program, "a_uv");
    prog_.a_opacity = glGetAttribLocation(prog_.program, "a_opacity");
    prog_.u_screen = glGetUniformLocation(prog_.program, "u_screen");
    prog_.u_top_down = glGetUniformLocation(prog_.program,"u_top_down");
    prog_.u_tex = glGetUniformLocation(prog_.program, "u_tex");
    prog_.u_alpha = glGetUniformLocation(prog_.program, "u_alpha");

    tprog_.program = glCreateProgram();
    uint32_t tvs = CompileShader(GL_VERTEX_SHADER, kVs, caps_);
    uint32_t tfs = CompileShader(GL_FRAGMENT_SHADER, kTransFs, caps_);
    glAttachShader(tprog_.program, tvs);
    glAttachShader(tprog_.program, tfs);
    glBindAttribLocation(tprog_.program, 0, "a_pos");
    glBindAttribLocation(tprog_.program, 1, "a_uv");
    glBindAttribLocation(tprog_.program, 2, "a_opacity");
    glLinkProgram(tprog_.program);
    glDeleteShader(tvs);
    glDeleteShader(tfs);
    {
        GLint linked = 0;
        glGetProgramiv(tprog_.program, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[1024] = {};
            glGetProgramInfoLog(tprog_.program, sizeof(log), nullptr, log);
            Log(kLogError, std::string("compositor: transition shader link failed: ") + log);
        }
    }
    tprog_.a_pos = glGetAttribLocation(tprog_.program, "a_pos");
    tprog_.a_uv = glGetAttribLocation(tprog_.program, "a_uv");
    tprog_.u_screen = glGetUniformLocation(tprog_.program, "u_screen");
    tprog_.u_top_down = glGetUniformLocation(tprog_.program, "u_top_down");
    tprog_.u_tex = glGetUniformLocation(tprog_.program, "u_tex");
    tprog_.u_rule = glGetUniformLocation(tprog_.program, "u_rule");
    tprog_.u_t = glGetUniformLocation(tprog_.program, "u_t");
    tprog_.u_vague = glGetUniformLocation(tprog_.program, "u_vague");
    tprog_.u_use_rule = glGetUniformLocation(tprog_.program, "u_use_rule");

    yuv_prog_.program = glCreateProgram();
    uint32_t yvs = CompileShader(GL_VERTEX_SHADER, kVs, caps_);
    uint32_t yfs = CompileShader(GL_FRAGMENT_SHADER, kYuvFs, caps_);
    glAttachShader(yuv_prog_.program, yvs);
    glAttachShader(yuv_prog_.program, yfs);
    glBindAttribLocation(yuv_prog_.program, 0, "a_pos");
    glBindAttribLocation(yuv_prog_.program, 1, "a_uv");
    glBindAttribLocation(yuv_prog_.program, 2, "a_opacity");
    glLinkProgram(yuv_prog_.program);
    glDeleteShader(yvs);
    glDeleteShader(yfs);
    GLint yuv_linked = 0;
    glGetProgramiv(yuv_prog_.program, GL_LINK_STATUS, &yuv_linked);
    if (!yuv_linked) {
        char log[1024] = {};
        glGetProgramInfoLog(yuv_prog_.program, sizeof(log), nullptr, log);
        Log(kLogError, std::string("compositor: YUV shader link failed: ") + log);
        glDeleteProgram(yuv_prog_.program);
        yuv_prog_ = {};
    } else {
        yuv_prog_.a_pos = glGetAttribLocation(yuv_prog_.program, "a_pos");
        yuv_prog_.a_uv = glGetAttribLocation(yuv_prog_.program, "a_uv");
        yuv_prog_.a_opacity = glGetAttribLocation(yuv_prog_.program, "a_opacity");
        yuv_prog_.u_screen = glGetUniformLocation(yuv_prog_.program, "u_screen");
        yuv_prog_.u_top_down = glGetUniformLocation(yuv_prog_.program, "u_top_down");
        yuv_prog_.u_tex_y = glGetUniformLocation(yuv_prog_.program, "u_tex_y");
        yuv_prog_.u_tex_u = glGetUniformLocation(yuv_prog_.program, "u_tex_u");
        yuv_prog_.u_tex_v = glGetUniformLocation(yuv_prog_.program, "u_tex_v");
        yuv_prog_.u_tex_mask = glGetUniformLocation(yuv_prog_.program, "u_tex_mask");
        yuv_prog_.u_yuv_mat = glGetUniformLocation(yuv_prog_.program, "u_yuv_mat");
        yuv_prog_.u_yuv_offset = glGetUniformLocation(yuv_prog_.program, "u_yuv_offset");
        yuv_prog_.u_uv_scale = glGetUniformLocation(yuv_prog_.program, "u_uv_scale");
        yuv_prog_.u_alpha = glGetUniformLocation(yuv_prog_.program, "u_alpha");
        yuv_prog_.u_has_mask = glGetUniformLocation(yuv_prog_.program, "u_has_mask");
    }

    shaders_.SetGlCaps(caps_);
    shaders_.SetAuxTextureResolver([this](const std::string &path) {
        return LoadAuxTexture(path);
    });
    EnsureDecodeMode();
    gl_ready_ = true;
    return true;
}

// Copy the composited stage (the current viewport) into last_frame_tex_ so
// the next [trans] can fade it out. GPU-side copy; nothing is read back.
void Compositor::CaptureFrame() {
    if (!gl_ready_ || !scene_fbo_) return;
    GLint previous_fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, scene_fbo_);
    glActiveTexture(GL_TEXTURE0);
    if (!last_frame_tex_) {
        glGenTextures(1, &last_frame_tex_);
        glBindTexture(GL_TEXTURE_2D, last_frame_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, last_frame_tex_);
    }
    // Capture the full scene FBO dimensions (including Retina supersampling)
    // so transitions never crop/zoom into the bottom-left corner.
    const int cap_w = scene_fbo_w_ > 0 ? scene_fbo_w_ : stage_w_;
    const int cap_h = scene_fbo_h_ > 0 ? scene_fbo_h_ : stage_h_;
    glGetError();   // clear any stale error before the copy
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, cap_w, cap_h, 0);
    trans_have_frame_ = glGetError() == GL_NO_ERROR;
    glBindFramebuffer(GL_FRAMEBUFFER, previous_fbo);
}

bool Compositor::LoadImageMasked(const std::string &id, const std::string &file,
                                 const std::string &mask_file) {
    ++revision_;
    if (!gl_ready_ || !packs_) return false;
    auto read_image = [&](const std::string &name, std::vector<uint8_t> &out) {
        static const char *exts[] = {"", ".png", ".jpg", ".jpeg"};
        for (const char *e : exts) {
            if (packs_->Read(name + e, out) ||
                ReadSaveFile(SavePath(save_directory_, name + e), out))
                return true;
        }
        return false;
    };
    std::vector<uint8_t> base_bytes, mask_bytes;
    if (!read_image(file, base_bytes)) {
        Log(kLogWarn, "lyc: image not found: " + file);
        return false;
    }
    if (!read_image(mask_file, mask_bytes)) {
        // The original reports "file not found or unsupported" and does not
        // create the layer when the mask cannot be loaded.
        Log(kLogError, "lyc: mask not found: " + mask_file);
        return false;
    }
    int bw = 0, bh = 0, bc = 0, mw = 0, mh = 0, mc = 0;
    uint8_t *base = stbi_load_from_memory(base_bytes.data(), (int)base_bytes.size(),
                                          &bw, &bh, &bc, 4);
    uint8_t *mask = stbi_load_from_memory(mask_bytes.data(), (int)mask_bytes.size(),
                                          &mw, &mh, &mc, 4);
    if (!base || !mask || mw < 1 || mh < 1) {
        if (base) stbi_image_free(base);
        if (mask) stbi_image_free(mask);
        Log(kLogError, "lyc: cannot decode mask for: " + file);
        return false;
    }
    for (int y = 0; y < bh; ++y) {
        const int my = std::min(mh - 1, (int)((int64_t)y * mh / bh));
        for (int x = 0; x < bw; ++x) {
            const int mx = std::min(mw - 1, (int)((int64_t)x * mw / bw));
            uint8_t &a = base[((size_t)y * bw + x) * 4 + 3];
            a = (uint8_t)((a * mask[((size_t)my * mw + mx) * 4 + 3]) / 255);
        }
    }
    stbi_image_free(mask);
    const uint32_t tex = CreateTexture(base, bw, bh);
    // Replace or create, mirroring the inline LoadImage path.
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        ReleaseLayerTexture(l);
        l.texture = tex;
        l.tex_w = bw; l.tex_h = bh;
        l.content_x = l.content_y = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        l.source_file = file;
        l.w = (float)bw; l.h = (float)bh;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        BuildAlphaGrid(l, base, bw, bh);
        stbi_image_free(base);
        return true;
    }
    Layer l;
    l.id = id;
    l.source_file = file;
    l.texture = tex;
    l.tex_w = bw; l.tex_h = bh;
    l.w = (float)bw; l.h = (float)bh;
    l.z = 0;
    BuildAlphaGrid(l, base, bw, bh);
    stbi_image_free(base);
    PushLayer(std::move(l));
    return true;
}

bool Compositor::BeginTransition(double now_ms, int time_ms, const std::vector<uint8_t> &rule,
                                 int rule_w, int rule_h, int vague) {
    // Window back buffers are undefined after eglSwapBuffers. The retained
    // scene remains valid on Android and pbuffer hosts alike.
    CaptureFrame();
    if (!gl_ready_ || time_ms <= 0 || !trans_have_frame_) return false;
    if (trans_rule_tex_) { glDeleteTextures(1, &trans_rule_tex_); trans_rule_tex_ = 0; }
    if (!rule.empty() && rule_w > 0 && rule_h > 0 &&
        rule.size() >= static_cast<size_t>(rule_w) * rule_h) {
        // expand 8-bit rule to RGBA (GLES2 has no single-channel float path
        // worth the trouble; LUMINANCE would also work)
        std::vector<uint8_t> rgba(static_cast<size_t>(rule_w) * rule_h * 4);
        for (size_t i = 0; i < static_cast<size_t>(rule_w) * rule_h; ++i) {
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = rule[i];
            rgba[i * 4 + 3] = 255;
        }
        trans_rule_tex_ = CreateTexture(rgba.data(), rule_w, rule_h);
    }
    trans_vague_ = vague < 0 ? 0 : (vague > 255 ? 1.0f : vague / 255.0f);
    trans_start_ms_ = now_ms;
    trans_time_ms_ = time_ms;
    trans_active_ = true;
    ++revision_;
    return true;
}

void Compositor::DrawTransitionOverlay() {
    if (!trans_active_ || !last_frame_tex_) return;
    float t = trans_time_ms_ > 0 ? static_cast<float>((now_ms_ - trans_start_ms_) / trans_time_ms_) : 1.0f;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    glUseProgram(tprog_.program);
    glUniform2f(tprog_.u_screen, (float)stage_w_, (float)stage_h_);
    if (tprog_.u_top_down >= 0) glUniform1f(tprog_.u_top_down, 0.0f);
    glUniform1i(tprog_.u_tex, 0);
    glUniform1i(tprog_.u_rule, 1);
    glUniform1f(tprog_.u_t, t);
    glUniform1f(tprog_.u_vague, trans_vague_ > 0.002f ? trans_vague_ : 0.002f);
    glUniform1i(tprog_.u_use_rule, trans_rule_tex_ ? 1 : 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, trans_rule_tex_ ? trans_rule_tex_ : last_frame_tex_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, last_frame_tex_);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    // Captured frame rows are bottom-up: sample v=1 at the stage top.
    const float W = (float)stage_w_, H = (float)stage_h_;
    float verts[16] = {
        0, 0, 0, 1,   W, 0, 1, 1,
        0, H, 0, 0,   W, H, 1, 0,
    };
    if (tprog_.a_pos >= 0 && tprog_.a_uv >= 0) {
        quad_stream_.DrawQuad(verts, tprog_.a_pos, tprog_.a_uv);
    }
    glDisable(GL_BLEND);
    glUseProgram(prog_.program);
}

uint32_t Compositor::CreateTexture(const uint8_t *pixels, int w, int h) {
    uint32_t tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

// Glyph cache GL side. A page uploads once on first use and thereafter uploads
// only the dirty bounding sub-rectangle of newly placed glyphs; repeat text
// (typewriter re-sets, page flips, repeated UI strings) costs no upload.
uint32_t Compositor::GlyphPageTexture(size_t page) {
    const auto &pages = glyph_atlas_.Pages();
    if (page >= pages.size()) return 0;
    const auto &p = pages[page];
    uint32_t &tex = glyph_page_textures_[page];
    uint64_t &uploaded = glyph_page_uploaded_[page];
    if (tex && uploaded == p.generation) return tex;
    if (!tex) {
        glActiveTexture(GL_TEXTURE0);
        tex = CreateTexture(p.pixels.data(), GlyphAtlas::Page::kWidth,
                            GlyphAtlas::Page::kHeight);
        glyph_atlas_.ClearDirty(page);
        ++glyph_page_uploads_;
    } else {
        const auto dirty = p.Dirty();
        if (!dirty.Empty()) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            const uint8_t *upload_ptr = nullptr;
            if (dirty.x == 0 && dirty.w == GlyphAtlas::Page::kWidth) {
                upload_ptr = p.pixels.data() +
                             static_cast<size_t>(dirty.y) * GlyphAtlas::Page::kWidth * 4u;
            } else {
                const size_t row_bytes = static_cast<size_t>(dirty.w) * 4u;
                glyph_upload_scratch_.resize(row_bytes * static_cast<size_t>(dirty.h));
                for (int row = 0; row < dirty.h; ++row) {
                    const size_t src_off =
                        (static_cast<size_t>(dirty.y + row) * GlyphAtlas::Page::kWidth +
                         static_cast<size_t>(dirty.x)) * 4u;
                    std::copy_n(p.pixels.data() + src_off, row_bytes,
                                glyph_upload_scratch_.data() + static_cast<size_t>(row) * row_bytes);
                }
                upload_ptr = glyph_upload_scratch_.data();
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, dirty.x, dirty.y, dirty.w, dirty.h,
                            GL_RGBA, GL_UNSIGNED_BYTE, upload_ptr);
            glyph_atlas_.ClearDirty(page);
            ++glyph_page_uploads_;
        }
    }
    uploaded = p.generation;
    return tex;
}

void Compositor::DropGlyphGl() {
    for (auto &kv : glyph_page_textures_)
        if (kv.second) glDeleteTextures(1, &kv.second);
    glyph_page_textures_.clear();
    glyph_page_uploaded_.clear();
    glyph_atlas_.Invalidate();
}

// Read only the image dimensions (PNG/JPEG/BMP headers). The async path needs
// the real size immediately: scripts position a layer right after lyc using
// get_layer_info, and a 0x0 placeholder made them centre it wrongly (the layer
// stayed misaligned after the texture arrived).
static bool PeekImageSize(const std::vector<uint8_t> &bytes, int *w, int *h) {
    if (bytes.size() < 32) return false;
    const uint8_t *p = bytes.data();
    // PNG: 8-byte signature, then IHDR with big-endian width/height.
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
        const uint32_t iw = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
        const uint32_t ih = ((uint32_t)p[20] << 24) | ((uint32_t)p[21] << 16) | ((uint32_t)p[22] << 8) | p[23];
        if (iw && ih && iw < 65536 && ih < 65536) { *w = (int)iw; *h = (int)ih; return true; }
        return false;
    }
    // TGA: 18-byte header, little-endian width/height at 12/14.
    if (bytes.size() >= 18) {
        const int id_len = p[0];
        const int cmap = p[1];
        const int type = p[2];
        const int tw = (int)((uint32_t)p[12] | ((uint32_t)p[13] << 8));
        const int th = (int)((uint32_t)p[14] | ((uint32_t)p[15] << 8));
        const size_t header = 18u + (size_t)id_len + (cmap ? (size_t)(p[5] | (p[6] << 8)) * ((p[7] + 7) / 8) : 0);
        if ((type == 2 || type == 3) && tw > 0 && th > 0 && header < bytes.size()) {
            *w = tw; *h = th;
            return true;
        }
    }
    // BMP: BITMAPINFOHEADER (or v4/v5) at offset 14.
    if (p[0] == 'B' && p[1] == 'M' && bytes.size() >= 26) {
        const int32_t bw = (int32_t)((uint32_t)p[18] | ((uint32_t)p[19] << 8) | ((uint32_t)p[20] << 16) | ((uint32_t)p[21] << 24));
        const int32_t bh = (int32_t)((uint32_t)p[22] | ((uint32_t)p[23] << 8) | ((uint32_t)p[24] << 16) | ((uint32_t)p[25] << 24));
        if (bw > 0 && bh != 0) { *w = bw; *h = bh < 0 ? -bh : bh; return true; }
        return false;
    }
    // JPEG: walk the segments to the first SOFn frame header.
    if (p[0] == 0xFF && p[1] == 0xD8) {
        size_t i = 2;
        while (i + 9 < bytes.size()) {
            if (p[i] != 0xFF) { ++i; continue; }
            const uint8_t marker = p[i + 1];
            if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) { i += 2; continue; }
            const size_t len = ((size_t)p[i + 2] << 8) | p[i + 3];
            if (len < 2) return false;
            if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                const int ih = ((int)p[i + 5] << 8) | p[i + 6];
                const int iw = ((int)p[i + 7] << 8) | p[i + 8];
                if (iw > 0 && ih > 0) { *w = iw; *h = ih; return true; }
                return false;
            }
            i += 2 + len;
        }
    }
    return false;
}

void Compositor::EnsureDecodeMode() {
    if (decode_mode_ready_) return;
    const char *async_v = std::getenv("ARTC_ASYNC_DECODE");
    async_decode_ = async_v && *async_v == '1';   // superseded by parallel path; A/B only
    const char *par_v = std::getenv("ARTC_PARALLEL_DECODE");
    parallel_decode_ = !async_decode_ && !(par_v && *par_v == '0');
    decode_mode_ready_ = true;
}

void Compositor::EnsureDecodePool() {
    if (!decode_pool_.empty()) return;
    int workers = 4;
    if (const char *v = std::getenv("ARTC_DECODE_THREADS")) {
        const int parsed = std::atoi(v);
        if (parsed >= 1 && parsed <= 32) workers = parsed;
    }
    decode_pool_.reserve((size_t)workers);
    for (int i = 0; i < workers; ++i)
        decode_pool_.emplace_back([this] { DecodeWorkerLoop(); });
}

// One decode worker: pull a job, decode off the GL thread, hand the RGBA back.
// stb_image keeps no mutable global state (nothing here calls
// stbi_set_flip_vertically_on_load), so several workers may decode at once.
void Compositor::DecodeWorkerLoop() {
    for (;;) {
        DecodeJob job;
        {
            std::unique_lock<std::mutex> lock(decode_mutex_);
            decode_cv_.wait(lock, [this] { return decode_stop_ || !decode_jobs_.empty(); });
            if (decode_stop_ && decode_jobs_.empty()) return;
            job = std::move(decode_jobs_.front());
            decode_jobs_.pop_front();
        }
        const auto started = std::chrono::steady_clock::now();
        int w = 0, h = 0, channels = 0;
        uint8_t *pixels = stbi_load_from_memory(job.bytes.data(), (int)job.bytes.size(),
                                                &w, &h, &channels, 4);
        job.bytes.clear();
        job.bytes.shrink_to_fit();
        if (FrameTraceEnabled()) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started).count();
            if (ms >= 8)
                Log(kLogInfo, "slow-decode: " + std::to_string((long long)ms) + " ms " +
                                  std::to_string(w) + "x" + std::to_string(h) + " " + job.file);
        }
        if (!pixels) {
            Log(kLogWarn, "lyc: decode failed: " + job.file);
            std::lock_guard<std::mutex> lock(decode_mutex_);
            decode_inflight_.erase(job.key);
            decode_waiters_.erase(job.key);
            --decode_outstanding_;
        } else {
            // Copy decoded RGBA pixels and free stb buffer OUTSIDE decode_mutex_
            // so sibling workers and the main thread are not stalled during multi-MB copies.
            DecodedImage done;
            done.id = std::move(job.id);
            done.key = std::move(job.key);
            done.file = std::move(job.file);
            done.seq = job.seq;
            done.w = w;
            done.h = h;
            done.rgba.assign(pixels, pixels + (size_t)w * (size_t)h * 4u);
            stbi_image_free(pixels);
            {
                std::lock_guard<std::mutex> lock(decode_mutex_);
                decode_done_.push_back(std::move(done));
                --decode_outstanding_;
            }
        }
        decode_barrier_cv_.notify_all();
    }
}

void Compositor::RetainSharedTexture(uint32_t tex) {
    if (!tex) return;
    ++shared_tex_refs_[tex];
}

void Compositor::ReleaseSharedTexture(uint32_t tex) {
    if (!tex) return;
    auto it = shared_tex_refs_.find(tex);
    if (it == shared_tex_refs_.end()) {
        // Private (non-shared) texture.
        glDeleteTextures(1, &tex);
        return;
    }
    if (it->second > 1) {
        --it->second;
        return;
    }
    shared_tex_refs_.erase(it);
    glDeleteTextures(1, &tex);
}

bool Compositor::IsSharedTexture(uint32_t tex) const {
    return tex != 0 && shared_tex_refs_.find(tex) != shared_tex_refs_.end();
}

void Compositor::ReleaseLayerYuv(Layer &l) {
    if (l.yuv_rgba_fbo) { glDeleteFramebuffers(1, &l.yuv_rgba_fbo); l.yuv_rgba_fbo = 0; }
    if (l.yuv_rgba_tex) { glDeleteTextures(1, &l.yuv_rgba_tex); l.yuv_rgba_tex = 0; }
    if (l.yuv_tex_y) { glDeleteTextures(1, &l.yuv_tex_y); l.yuv_tex_y = 0; }
    if (l.yuv_tex_u) { glDeleteTextures(1, &l.yuv_tex_u); l.yuv_tex_u = 0; }
    if (l.yuv_tex_v) { glDeleteTextures(1, &l.yuv_tex_v); l.yuv_tex_v = 0; }
    if (l.yuv_tex_mask) { glDeleteTextures(1, &l.yuv_tex_mask); l.yuv_tex_mask = 0; }
    l.yuv_y_w = l.yuv_y_h = 0;
    l.yuv_u_w = l.yuv_u_h = 0;
    l.yuv_v_w = l.yuv_v_h = 0;
    l.yuv_mask_w = l.yuv_mask_h = 0;
    l.yuv_rgba_w = l.yuv_rgba_h = 0;
    l.yuv_has_mask = false;
    l.yuv_rgba_dirty = false;
    if (l.yuv_active) {
        l.yuv_active = false;
        l.texture = 0;
    }
}

void Compositor::ReleaseLayerTexture(Layer &l) {
    if (l.yuv_active) {
        ReleaseLayerYuv(l);
        return;
    }
    if (l.texture) {
        const uint32_t tex = l.texture;
        l.texture = 0;
        ReleaseSharedTexture(tex);
    }
}

void Compositor::EvictImageCacheToBudget(size_t reserve_gpu_bytes) {
    while (image_cache_gpu_bytes_ + reserve_gpu_bytes > image_cache_budget_bytes_ &&
           !image_cache_.empty()) {
        auto oldest = image_cache_.begin();
        for (auto it = image_cache_.begin(); it != image_cache_.end(); ++it)
            if (it->second.stamp < oldest->second.stamp) oldest = it;
        if (LayerTraceEnabled())
            Log(kLogInfo, "layer-trace: cache-evict " + oldest->first + " " +
                              std::to_string(oldest->second.gpu_bytes / 1024) + "K gpu_total=" +
                              std::to_string(image_cache_gpu_bytes_ / (1024 * 1024)) + "M");
        const uint32_t evicted_tex = oldest->second.texture;
        image_cache_gpu_bytes_ -= oldest->second.gpu_bytes;
        image_cache_bytes_ -= oldest->second.alpha_grid.size();
        image_cache_.erase(oldest);
        ReleaseSharedTexture(evicted_tex);
    }
}

void Compositor::ClearImageCacheGl() {
    for (auto &kv : image_cache_) {
        if (kv.second.texture) ReleaseSharedTexture(kv.second.texture);
    }
    image_cache_.clear();
    image_cache_bytes_ = 0;
    image_cache_gpu_bytes_ = 0;
    image_cache_tick_ = 0;
    // Safety sweep: any remaining tracked shared texture (should already be
    // empty once layers_ and image_cache_ are cleared) is freed cleanly.
    for (auto &kv : shared_tex_refs_) {
        uint32_t tex = kv.first;
        if (tex) glDeleteTextures(1, &tex);
    }
    shared_tex_refs_.clear();
}

void Compositor::SetImageCacheBudgetBytes(size_t budget_bytes) {
    image_cache_budget_bytes_ = budget_bytes;
    EvictImageCacheToBudget(0);
}

// Upload decoded RGBA once to a ref-counted GPU texture, build its compact
// 32x32 AlphaGrid (1 KB), and cache it in image_cache_ if within the GPU
// budget. Returns the texture with +1 caller reference so it cannot be
// evicted before the caller attaches it to waiting/target layers; the caller
// MUST invoke ReleaseSharedTexture(tex) after attaching.
uint32_t Compositor::UploadAndCacheTexture(const std::string &key, const uint8_t *pixels,
                                           int w, int h, std::vector<uint8_t> *out_alpha_grid,
                                           int *out_ag_w, int *out_ag_h) {
    if (!pixels || w <= 0 || h <= 0) return 0;
    const uint32_t tex = CreateTexture(pixels, w, h);
    if (!tex) return 0;
    RetainSharedTexture(tex); // caller's temporary reference

    std::vector<uint8_t> ag;
    int ag_w = 0, ag_h = 0;
    BuildAlphaGrid(ag, ag_w, ag_h, pixels, w, h);

    const size_t gpu_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (!key.empty() && gpu_bytes > 0 && gpu_bytes <= image_cache_budget_bytes_) {
        if (auto existing = image_cache_.find(key); existing != image_cache_.end()) {
            const uint32_t old_tex = existing->second.texture;
            image_cache_gpu_bytes_ -= existing->second.gpu_bytes;
            image_cache_bytes_ -= existing->second.alpha_grid.size();
            image_cache_.erase(existing);
            ReleaseSharedTexture(old_tex);
        }
        EvictImageCacheToBudget(gpu_bytes);
        CachedImage slot;
        slot.texture = tex;
        slot.w = w;
        slot.h = h;
        slot.gpu_bytes = gpu_bytes;
        slot.alpha_grid = ag;
        slot.alpha_grid_w = ag_w;
        slot.alpha_grid_h = ag_h;
        slot.stamp = ++image_cache_tick_;
        RetainSharedTexture(tex); // cache's reference
        image_cache_gpu_bytes_ += slot.gpu_bytes;
        image_cache_bytes_ += slot.alpha_grid.size();
        image_cache_.emplace(key, std::move(slot));
        if (LayerTraceEnabled())
            Log(kLogInfo, "layer-trace: cache-in " + key + " " + std::to_string(gpu_bytes / 1024) +
                              "K gpu_total=" + std::to_string(image_cache_gpu_bytes_ / (1024 * 1024)) + "M");
    }

    if (out_alpha_grid) *out_alpha_grid = std::move(ag);
    if (out_ag_w) *out_ag_w = ag_w;
    if (out_ag_h) *out_ag_h = ag_h;
    return tex;
}

// Attach an already-uploaded shared GPU texture + AlphaGrid to an existing
// layer. Geometry was already published when lyc was issued (header peek) and
// a lyprop may have re-cropped it since, so only the surface facts change here.
bool Compositor::AttachSharedDecoded(const std::string &id, const std::string &file, int w, int h,
                                     uint32_t shared_tex, const std::vector<uint8_t> &alpha_grid,
                                     int ag_w, int ag_h) {
    if (!shared_tex) return false;
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        // Retain before releasing so self-reattach never hits refcount 0.
        RetainSharedTexture(shared_tex);
        ReleaseLayerTexture(l);
        l.texture = shared_tex;
        l.tex_w = w; l.tex_h = h;
        // A placeholder created before the decode only knows the size if the
        // header was peekable (PNG/BMP/JPEG). For other formats (TGA, WebP…)
        // the layer waited with w/h 0, and a zero-size quad draws nothing, so
        // adopt the decoded size now — unless the script set one explicitly.
        if (l.w <= 0) l.w = (float)w;
        if (l.h <= 0) l.h = (float)h;
        l.alpha_grid = alpha_grid;
        l.alpha_grid_w = ag_w;
        l.alpha_grid_h = ag_h;
        l.source_file = file;
        draw_textures_rev_ = ~0ull;
        if (!l.pending_clip.empty()) {
            const std::string clip = std::move(l.pending_clip);
            l.pending_clip.clear();
            SetProps(id, {{"clip", clip}});
        }
        return true;
    }
    // The layer is gone: a lyc followed by a lydel in the same frame tears the
    // scene down before Draw(), and the inline path leaves nothing behind
    // either. Re-creating it here would resurrect the previous scene's layers.
    return false;
}

bool Compositor::ApplyDecodedImage(DecodedImage &done, bool superseded) {
    std::vector<DecodeWait> waiters;
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_inflight_.erase(done.key);
        auto it = decode_waiters_.find(done.key);
        if (it != decode_waiters_.end()) {
            waiters.swap(it->second);
            decode_waiters_.erase(it);
        }
    }
    if (done.w <= 0 || done.h <= 0) {
        done.rgba.clear();
        done.rgba.shrink_to_fit();
        return false;
    }
    const size_t rgba_bytes = static_cast<size_t>(done.w) * static_cast<size_t>(done.h) * 4u;
    if (done.rgba.size() < rgba_bytes) {
        done.rgba.clear();
        done.rgba.shrink_to_fit();
        return false;
    }

    // Check whether any active consumer or the cache wants this surface.
    bool any_live_waiter = false;
    for (const auto &w : waiters) {
        if (w.id == done.id && w.seq == done.seq) continue;
        const auto want = layer_decode_seq_.find(w.id);
        if (want == layer_decode_seq_.end() || want->second == w.seq) {
            any_live_waiter = true;
            break;
        }
    }
    const bool will_cache = !done.key.empty() && rgba_bytes <= image_cache_budget_bytes_;
    if (superseded && !any_live_waiter && !will_cache) {
        done.rgba.clear();
        done.rgba.shrink_to_fit();
        return false;
    }

    std::vector<uint8_t> alpha_grid;
    int ag_w = 0, ag_h = 0;
    const uint32_t shared_tex = UploadAndCacheTexture(
        done.key, done.rgba.data(), done.w, done.h, &alpha_grid, &ag_w, &ag_h);
    done.rgba.clear();
    done.rgba.shrink_to_fit();   // a 1600x900 frame is 5.8 MB; drop it now
    if (!shared_tex) return false;

    for (const auto &w : waiters) {
        if (w.id == done.id && w.seq == done.seq) continue;
        const auto want = layer_decode_seq_.find(w.id);
        if (want == layer_decode_seq_.end() || want->second == w.seq)
            AttachSharedDecoded(w.id, done.file, done.w, done.h, shared_tex,
                                alpha_grid, ag_w, ag_h);
    }

    bool attached = false;
    if (!superseded) {
        attached = AttachSharedDecoded(done.id, done.file, done.w, done.h, shared_tex,
                                       alpha_grid, ag_w, ag_h);
    }
    ReleaseSharedTexture(shared_tex);
    return attached;
}

// Async mode only (ARTC_ASYNC_DECODE=1): take whatever the workers finished and
// attach it, without waiting.
void Compositor::DrainDecodedImages() {
    if (!async_decode_) return;
    std::vector<DecodedImage> finished;
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        if (decode_done_.empty()) return;
        finished.swap(decode_done_);
    }
    for (auto &done : finished) {
        const auto want = layer_decode_seq_.find(done.id);
        const bool superseded = want != layer_decode_seq_.end() && want->second != done.seq;
        if (!superseded) pending_decodes_.erase(done.id);
        if (ApplyDecodedImage(done, superseded) && !superseded) ++revision_;
    }
}

// Frame barrier for the parallel path: wait for every job of this frame, then
// upload in submission order — the inline path decoded (and attached) them in
// that order, so the last lyc of a layer still has to win here.
void Compositor::WaitForDecodeBatch() {
    std::vector<DecodedImage> batch;
    const auto started = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(decode_mutex_);
        decode_barrier_cv_.wait(lock, [this] { return decode_outstanding_ == 0; });
        batch.swap(decode_done_);
    }
    if (batch.empty()) return;
    std::sort(batch.begin(), batch.end(),
              [](const DecodedImage &a, const DecodedImage &b) { return a.seq < b.seq; });
    int applied = 0;
    for (auto &done : batch) {
        const auto want = layer_decode_seq_.find(done.id);
        const bool superseded = want != layer_decode_seq_.end() && want->second != done.seq;
        if (LayerTraceEnabled())
            Log(kLogInfo, "layer-trace: decode-done " + done.id + " " + std::to_string(done.w) +
                              "x" + std::to_string(done.h) + " seq=" + std::to_string(done.seq) + " " + done.file +
                              (superseded ? " (superseded)" : ""));
        if (ApplyDecodedImage(done, superseded) && !superseded) ++applied;
    }
    if (FrameTraceEnabled() && batch.size() > 1) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started).count();
        Log(kLogInfo, "decode-batch: jobs=" + std::to_string(batch.size()) + " applied=" +
                          std::to_string(applied) + " wait=" + std::to_string((long long)ms) +
                          " ms");
    }
}

bool Compositor::LoadImage(const std::string &id, const std::string &file) {
    ++revision_;
    if (LayerTraceEnabled()) Log(kLogInfo, "layer-trace: lyc " + id + " file=" + file);
    if (!gl_ready_ || !packs_) return false;
    // Scripts usually omit extensions (:bg/black); the real engine matches
    // packed assets by trying the common image extensions.
    static const char *kExtensions[] = {"", ".png", ".jpg", ".jpeg"};
    std::vector<uint8_t> bytes;
    std::string resolved;
    // A layer that re-loads the same image (the E-mote character does this for
    // every part on every expression change) used to copy the file out of the
    // pack before looking in the decoded cache. Resolve the name against the
    // cache first so a repeat costs a texture upload and nothing else.
    bool from_cache = false;
    for (const char *ext : kExtensions) {
        const std::string candidate = file + ext;
        if (image_cache_.find(candidate) != image_cache_.end()) {
            resolved = candidate;
            from_cache = true;
            break;
        }
    }
    if (!from_cache) {
        for (const char *ext : kExtensions) {
            resolved = file + ext;
            if (packs_->Read(resolved, bytes) || ReadSaveFile(SavePath(save_directory_,resolved),bytes)) break;
        }
        if (bytes.empty()) {
            Log(kLogWarn, "lyc: image not found: " + file);
            return false;
        }
    }
    int w, h, channels;
    const auto decode_start = std::chrono::steady_clock::now();
    const std::string cache_key = resolved.empty() ? file : resolved;
    // Every lyc takes a fresh sequence number, not just the ones that go to the
    // decode pool. A synchronous resolution (cache hit, inline decode) must make
    // an older in-flight request for the same layer stale — otherwise its
    // completion lands at Draw() and overwrites the newer texture, which leaves
    // the layer with the new image's geometry but the previous image's pixels
    // (the emote character re-loads its parts every frame, so this showed up as
    // a permanently misaligned face).
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        seq = ++decode_seq_;
        layer_decode_seq_[id] = seq;
    }
    const auto cached = image_cache_.find(cache_key);
    if (cached != image_cache_.end() && cached->second.texture != 0) {
        cached->second.stamp = ++image_cache_tick_;
        const uint32_t tex = cached->second.texture;
        if (const uint32_t found = FindLayer(id); found != kNoLayer) {
            auto &l = layers_[found];
            RetainSharedTexture(tex);
            ReleaseLayerTexture(l);
            l.texture = tex; l.tex_w = cached->second.w; l.tex_h = cached->second.h;
            l.content_x = l.content_y = 0; l.glyphs.clear(); l.text.clear();
            l.pending_clip.clear();
            l.source_file = file;
            l.w = (float)cached->second.w; l.h = (float)cached->second.h;
            l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
            l.alpha_grid = cached->second.alpha_grid;
            l.alpha_grid_w = cached->second.alpha_grid_w;
            l.alpha_grid_h = cached->second.alpha_grid_h;
            if (LayerTraceEnabled())
                Log(kLogInfo, "layer-trace: cache-hit " + id + " " + std::to_string(cached->second.w) +
                                  "x" + std::to_string(cached->second.h) + " " + cache_key);
            Log(kLogDebug, "lyc: cached " + cache_key);
            return true;
        }
        RetainSharedTexture(tex);
        Layer nc; nc.id = id; nc.source_file = file; nc.texture = tex;
        nc.tex_w = cached->second.w; nc.tex_h = cached->second.h;
        nc.w = (float)cached->second.w; nc.h = (float)cached->second.h;
        nc.alpha_grid = cached->second.alpha_grid;
        nc.alpha_grid_w = cached->second.alpha_grid_w;
        nc.alpha_grid_h = cached->second.alpha_grid_h;
        PushLayer(std::move(nc));
        if (LayerTraceEnabled())
            Log(kLogInfo, "layer-trace: cache-hit-new " + id + " " + std::to_string(cached->second.w) +
                              "x" + std::to_string(cached->second.h) + " " + cache_key);
        Log(kLogDebug, "lyc: cached new " + cache_key);
        return true;
    }
    // Large images decode off-thread (ARTC_ASYNC_DECODE=1): the layer appears
    // one or two frames later instead of stalling the frame for 20-30 ms.
    EnsureDecodeMode();
    if (async_decode_ && bytes.size() > 120000) {
        EnsureDecodePool();
        {
            std::lock_guard<std::mutex> lock(decode_mutex_);
            DecodeJob job;
            job.id = id; job.key = cache_key; job.file = file;
            job.seq = ++decode_seq_;
            layer_decode_seq_[id] = job.seq;
            PendingDecode pending;
            pending.seq = job.seq;
            pending.frames_left = 5;
            pending.key = cache_key;
            pending.file = file;
            pending.bytes = bytes;
            pending_decodes_[id] = std::move(pending);
            job.bytes = bytes;
            ++decode_outstanding_;
            decode_jobs_.push_back(std::move(job));
        }
        decode_cv_.notify_one();
        // Placeholder layer: the texture arrives in DrainDecodedImages(). Keep
        // the REAL pixel size (peeked from the header) because scripts position
        // the layer right after lyc from get_layer_info; 0x0 made them anchor
        // wrongly and the layer stayed misaligned once the texture arrived.
        int peek_w = 0, peek_h = 0;
        const bool have_size = PeekImageSize(bytes, &peek_w, &peek_h);
        if (const uint32_t found = FindLayer(id); found != kNoLayer) {
            auto &l = layers_[found];
            ReleaseLayerTexture(l);
            l.alpha_grid.clear();
            l.alpha_grid_w = l.alpha_grid_h = 0;
            l.tex_w = have_size ? peek_w : 0;
            l.tex_h = have_size ? peek_h : 0;
            l.w = (float)l.tex_w;
            l.h = (float)l.tex_h;
            l.source_file = file;
            l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
            l.glyphs.clear(); l.text.clear();
            l.pending_clip.clear();
        } else {
            Layer nc; nc.id = id; nc.source_file = file;
            if (have_size) {
                nc.tex_w = peek_w; nc.tex_h = peek_h;
                nc.w = (float)peek_w; nc.h = (float)peek_h;
            }
            PushLayer(std::move(nc));
        }
        Log(kLogDebug, "lyc: async decode queued " + cache_key);
        return true;
    }
    if (parallel_decode_) {
        // Parallel synchronous decode: queue the job and record the size the
        // image really has (peeked from the header) so a script that reads
        // get_layer_info right after lyc sees the same numbers the inline path
        // produced. Draw() waits for the batch before it renders, so the frame
        // is pixel-identical — only the wall time is parallel.
        EnsureDecodePool();
        int peek_w = 0, peek_h = 0;
        const bool have_size = PeekImageSize(bytes, &peek_w, &peek_h);
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(decode_mutex_);
            if (decode_inflight_.count(cache_key)) {
                // The identical bytes are already being decoded: ride on that
                // result instead of paying for a second decode.
                decode_waiters_[cache_key].push_back(DecodeWait{id, seq});
            } else {
                DecodeJob job;
                job.id = id; job.key = cache_key; job.file = file;
                job.seq = seq;
                job.bytes = std::move(bytes);
                decode_inflight_[cache_key] = job.seq;
                ++decode_outstanding_;
                decode_jobs_.push_back(std::move(job));
                queued = true;
            }
        }
        if (queued) decode_cv_.notify_one();
        if (LayerTraceEnabled())
            Log(kLogInfo, std::string("layer-trace: ") + (queued ? "queued " : "join ") + id +
                              " seq=" + std::to_string(seq) +
                              " peek=" + (have_size ? std::to_string(peek_w) + "x" + std::to_string(peek_h)
                                                   : std::string("FAIL")) + " " + file);
        // Keep the layer usable for the rest of the tick: the previous texture
        // (if any) stays bound and is replaced by WaitForDecodeBatch() at Draw.
        // Everything the inline path did to the layer right after decoding is
        // done here instead, so a tag sequence that follows the lyc in this
        // same frame (lyprop clip, print, ...) sees the same starting state.
        if (const uint32_t found = FindLayer(id); found != kNoLayer) {
            auto &l = layers_[found];
            l.source_file = file;
            l.content_x = l.content_y = 0;
            l.glyphs.clear(); l.text.clear();
            l.pending_clip.clear();
            if (have_size) {
                l.tex_w = peek_w; l.tex_h = peek_h;
                l.w = (float)peek_w; l.h = (float)peek_h;
            }
            l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        } else {
            Layer nc;
            nc.id = id; nc.source_file = file;
            if (have_size) {
                nc.tex_w = peek_w; nc.tex_h = peek_h;
                nc.w = (float)peek_w; nc.h = (float)peek_h;
            }
            PushLayer(std::move(nc));
        }
        Log(kLogDebug, "lyc: parallel decode queued " + cache_key);
        return true;
    }
    uint8_t *pixels = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &channels, 4);
    if (FrameTraceEnabled()) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - decode_start).count();
        if (ms >= 8) Log(kLogInfo, "slow-decode: " + std::to_string((long long)ms) + " ms " +
                                 std::to_string(w) + "x" + std::to_string(h) + " " + file);
    }
    if (!pixels) {
        Log(kLogWarn, "lyc: decode failed: " + file);
        return false;
    }
    std::vector<uint8_t> alpha_grid;
    int ag_w = 0, ag_h = 0;
    const uint32_t tex = UploadAndCacheTexture(cache_key, pixels, w, h, &alpha_grid, &ag_w, &ag_h);
    stbi_image_free(pixels);
    if (!tex) {
        Log(kLogWarn, "lyc: texture upload failed: " + file);
        return false;
    }
    if (LayerTraceEnabled())
        Log(kLogInfo, "layer-trace: applied " + id + " " + std::to_string(w) + "x" +
                          std::to_string(h) + " " + file);

    // replace or create layer
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        RetainSharedTexture(tex);
        ReleaseLayerTexture(l);
        l.texture = tex;
        l.tex_w = w; l.tex_h = h;
        l.content_x = l.content_y = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        l.source_file = file;
        // A replacement is a new image surface. Face differences often
        // have different bounding boxes; retaining the previous surface's
        // size stretches the new eyes/mouth away from their scripted origin.
        // Keep the layer transform, but reset image-local geometry. A lyprop
        // following lyc can apply a new sprite-sheet crop/display size.
        l.w = (float)w; l.h = (float)h;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        l.alpha_grid = std::move(alpha_grid);
        l.alpha_grid_w = ag_w;
        l.alpha_grid_h = ag_h;
        ReleaseSharedTexture(tex);
        Log(kLogDebug, "lyc: replaced " + id);
        return true;
    }
    RetainSharedTexture(tex);
    Layer l;
    l.id = id;
    l.source_file = file;
    l.texture = tex;
    l.tex_w = w; l.tex_h = h;
    l.w = (float)w; l.h = (float)h;
    l.z = 0;
    l.alpha_grid = std::move(alpha_grid);
    l.alpha_grid_w = ag_w;
    l.alpha_grid_h = ag_h;
    PushLayer(std::move(l));
    ReleaseSharedTexture(tex);
    Log(kLogDebug, "lyc: added " + id + " " + std::to_string(w) + "x" + std::to_string(h));
    return true;
}

void Compositor::LoadMask(const std::string& file) {
    if(file.empty() || masks_.count(file) || !gl_ready_ || !packs_)return;
    auto& mask=masks_[file];std::vector<uint8_t> bytes;
    for(const char* ext:{"",".png",".jpg",".jpeg"})if(packs_->Read(file+ext,bytes))break;
    int w=0,h=0,channels=0;
    if(bytes.empty() || bytes.size()>64*1024*1024 ||
       !stbi_info_from_memory(bytes.data(),int(bytes.size()),&w,&h,&channels) ||
       w<1 || h<1 || w>8192 || h>8192 || uint64_t(w)*h>16777216) {
        Log(kLogWarn,"intermediate mask unavailable: "+file);return;
    }
    auto* pixels=stbi_load_from_memory(bytes.data(),int(bytes.size()),&w,&h,&channels,4);
    if(!pixels){Log(kLogWarn,"intermediate mask decode failed: "+file);return;}
    mask={CreateTexture(pixels,w,h),w,h};stbi_image_free(pixels);
}

uint32_t Compositor::LoadAuxTexture(const std::string &file) {
    if (file.empty() || !gl_ready_ || !packs_) return 0;
    if (const auto it = aux_textures_.find(file); it != aux_textures_.end()) {
        return it->second;
    }
    uint32_t &slot = aux_textures_[file];
    slot = 0;
    std::vector<uint8_t> bytes;
    for (const char *ext : {"", ".png", ".jpg", ".jpeg", ".tga"}) {
        if (packs_->Read(file + ext, bytes)) break;
    }
    int w = 0, h = 0, channels = 0;
    if (bytes.empty() || bytes.size() > 64u * 1024u * 1024u ||
        !stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels) ||
        w < 1 || h < 1 || w > 8192 || h > 8192 || static_cast<uint64_t>(w) * h > 16777216u) {
        return 0;
    }
    uint8_t *pixels =
        stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (!pixels) {
        Log(kLogWarn, "shader aux texture decode failed: " + file);
        return 0;
    }
    slot = CreateTexture(pixels, w, h);
    stbi_image_free(pixels);
    return slot;
}

void Compositor::ReleaseAuxTexturesGl() {
    for (const auto &kv : aux_textures_) {
        if (kv.second) glDeleteTextures(1, &kv.second);
    }
    aux_textures_.clear();
}

void Compositor::ClearFontCache() {
    for (auto &kv : font_cache_) {
        delete static_cast<stbtt_fontinfo *>(kv.second.info);
        kv.second.info = nullptr;
    }
    font_cache_.clear();
    font_info_ = nullptr;
    font_path_.clear();
    font_ready_ = false;
}

const Compositor::CachedFont *Compositor::LoadFontCached(const std::string &file) {
    if (file.empty() || !gl_ready_ || !packs_) return nullptr;
    if (auto it = font_cache_.find(file); it != font_cache_.end()) return &it->second;
    std::vector<uint8_t> data;
    if (!packs_->Read(file, data)) {
        Log(kLogWarn, "font not found in packs: " + file);
        return nullptr;
    }
    auto [it, inserted] = font_cache_.emplace(file, CachedFont{});
    CachedFont &entry = it->second;
    entry.data = std::move(data);
    auto *info = new stbtt_fontinfo;
    const int offset = stbtt_GetFontOffsetForIndex(entry.data.data(), 0);
    if (offset < 0 || !stbtt_InitFont(info, entry.data.data(), offset)) {
        Log(kLogError, "font init failed: " + file);
        delete info;
        font_cache_.erase(it);
        return nullptr;
    }
    entry.info = info;
    entry.generation = next_font_generation_++;
    Log(kLogInfo, "font loaded: " + file + " (" + std::to_string(entry.data.size()) + " B)");
    return &entry;
}

bool Compositor::LoadFont(const std::string &file) {
    if (!gl_ready_ || !packs_) return false;
    if (font_ready_ && file == font_path_) return true;
    const CachedFont *cached = LoadFontCached(file);
    if (!cached) return false;
    font_path_ = file;
    font_info_ = cached->info;
    // Keep previously rasterised cells alive: each cached face retains a
    // stable generation id so switching faces reuses both the parsed face
    // and its cached atlas cells without re-reading the PFS archive.
    font_generation_ = cached->generation;
    font_ready_ = true;
    return true;
}

bool Compositor::SetPixels(const std::string& id, const uint8_t* rgba, int width, int height) {
    if(!rgba || width<=0 || height<=0 || width>8192 || height>8192) return false;
    // Video frames and emote composites write pixels directly: they are newer
    // than any lyc already in flight, which must not land on top of them.
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        layer_decode_seq_[id] = ++decode_seq_;
    }
    SetProps(id,{});
    if(const uint32_t found=FindLayer(id);found!=kNoLayer) {
        auto& l=layers_[found];
        const bool had_tex = (l.texture != 0);
        const int prev_w = l.tex_w, prev_h = l.tex_h;
        if(!had_tex || l.w==prev_w) l.w=width;
        if(!had_tex || l.h==prev_h) l.h=height;
        // Never mutate a shared cached texture or a YUV plane texture in place.
        if(!l.yuv_active && l.texture && !IsSharedTexture(l.texture) &&
           l.tex_w==width && l.tex_h==height) {
            glBindTexture(GL_TEXTURE_2D,l.texture);
            glTexSubImage2D(GL_TEXTURE_2D,0,0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
        } else {
            ReleaseLayerTexture(l);
            l.texture=CreateTexture(rgba,width,height);
        }
        l.tex_w=width; l.tex_h=height;
        l.source_file.clear();
        l.alpha_grid.clear(); l.alpha_grid_w=l.alpha_grid_h=0;
        l.glyphs.clear(); l.text.clear(); l.content_x=l.content_y=0;
        l.u0=l.v0=0; l.u1=l.v1=1;
        return l.texture!=0;
    }
    return false;
}

bool Compositor::SupportsYuvUpload() const {
    return gl_ready_ && yuv_prog_.program != 0;
}

bool Compositor::UploadLuminancePlane(uint32_t &tex, int &cur_w, int &cur_h,
                                      const uint8_t *data, int w, int h, int stride) {
    if (!data || w <= 0 || h <= 0 || stride < w) return false;
    const uint8_t *upload_ptr = data;
    const GLint internal_fmt = caps_.UsesRedSingleChannel() ? GL_R8 : GL_LUMINANCE;
    const GLenum upload_fmt = caps_.UsesRedSingleChannel() ? GL_RED : GL_LUMINANCE;
#if defined(ARTC_USE_DESKTOP_GL)
    const bool has_unpack_row_length = true;
#else
    const bool has_unpack_row_length = caps_.is_es3;
#endif
    if (has_unpack_row_length) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, stride == w ? 0 : stride);
    } else if (stride != w) {
        const size_t needed = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (yuv_upload_scratch_.size() < needed) yuv_upload_scratch_.resize(needed);
        for (int row = 0; row < h; ++row) {
            std::memcpy(yuv_upload_scratch_.data() + static_cast<size_t>(row) * static_cast<size_t>(w),
                        data + static_cast<size_t>(row) * static_cast<size_t>(stride),
                        static_cast<size_t>(w));
        }
        upload_ptr = yuv_upload_scratch_.data();
    }
    if (!tex) {
        glGenTextures(1, &tex);
        if (!tex) return false;
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0,
                     upload_fmt, GL_UNSIGNED_BYTE, upload_ptr);
        cur_w = w;
        cur_h = h;
    } else if (cur_w != w || cur_h != h) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0,
                     upload_fmt, GL_UNSIGNED_BYTE, upload_ptr);
        cur_w = w;
        cur_h = h;
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h,
                        upload_fmt, GL_UNSIGNED_BYTE, upload_ptr);
    }
    return true;
}

bool Compositor::SetYuvPixels(const std::string& id, const VideoDecoder::Yuv420pFrameView& frame) {
    if (!SupportsYuvUpload()) return false;
    if (frame.width <= 0 || frame.height <= 0 || frame.width > 8192 || frame.height > 8192)
        return false;
    const int cw = frame.chroma_width > 0 ? frame.chroma_width : ((frame.width + 1) >> 1);
    const int ch = frame.chroma_height > 0 ? frame.chroma_height : ((frame.height + 1) >> 1);
    if (!frame.y || !frame.u || !frame.v ||
        frame.y_stride < frame.width || frame.u_stride < cw || frame.v_stride < cw)
        return false;
    if (frame.has_mask) {
        if (!frame.mask_y || frame.mask_width <= 0 || frame.mask_height <= 0 ||
            frame.mask_width > 8192 || frame.mask_height > 8192 ||
            frame.mask_stride < frame.mask_width)
            return false;
    }
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        layer_decode_seq_[id] = ++decode_seq_;
    }
    SetProps(id, {});
    const uint32_t found = FindLayer(id);
    if (found == kNoLayer) return false;
    auto &l = layers_[found];
    const bool had_tex = (l.texture != 0);
    const int prev_w = l.tex_w, prev_h = l.tex_h;
    if (!l.yuv_active && l.texture) {
        ReleaseLayerTexture(l);
    }

    GLint prev_align = 4;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
#if defined(ARTC_USE_DESKTOP_GL)
    const bool has_unpack_row_length = true;
#else
    const bool has_unpack_row_length = caps_.is_es3;
#endif
    GLint prev_row_len = 0;
    if (has_unpack_row_length) {
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prev_row_len);
    }
    glActiveTexture(GL_TEXTURE0);

    bool ok = UploadLuminancePlane(l.yuv_tex_y, l.yuv_y_w, l.yuv_y_h,
                                   frame.y, frame.width, frame.height, frame.y_stride) &&
              UploadLuminancePlane(l.yuv_tex_u, l.yuv_u_w, l.yuv_u_h,
                                   frame.u, cw, ch, frame.u_stride) &&
              UploadLuminancePlane(l.yuv_tex_v, l.yuv_v_w, l.yuv_v_h,
                                   frame.v, cw, ch, frame.v_stride);
    if (ok && frame.has_mask) {
        ok = UploadLuminancePlane(l.yuv_tex_mask, l.yuv_mask_w, l.yuv_mask_h,
                                  frame.mask_y, frame.mask_width, frame.mask_height,
                                  frame.mask_stride);
    } else if (!frame.has_mask && l.yuv_tex_mask) {
        glDeleteTextures(1, &l.yuv_tex_mask);
        l.yuv_tex_mask = 0;
        l.yuv_mask_w = l.yuv_mask_h = 0;
    }

    if (has_unpack_row_length) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, prev_row_len);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);

    if (!ok) {
        ReleaseLayerYuv(l);
        return false;
    }

    if (!had_tex || l.w == prev_w) l.w = static_cast<float>(frame.width);
    if (!had_tex || l.h == prev_h) l.h = static_cast<float>(frame.height);
    l.yuv_active = true;
    l.texture = l.yuv_tex_y;
    l.yuv_has_mask = frame.has_mask;
    l.yuv_rgba_dirty = true;
    l.yuv_color_space = frame.color_space;
    l.yuv_color_range = frame.color_range;
    l.tex_w = frame.width;
    l.tex_h = frame.height;
    l.source_file.clear();
    l.alpha_grid.clear(); l.alpha_grid_w = l.alpha_grid_h = 0;
    l.glyphs.clear(); l.text.clear(); l.content_x = l.content_y = 0;
    l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
    draw_textures_rev_ = ~0ull;
    return true;
}

bool Compositor::RenderYuvLayerToFbo(const Layer &l, uint32_t target_fbo) const {
    if (!l.yuv_active || !yuv_prog_.program || !l.yuv_tex_y || !l.yuv_tex_u || !l.yuv_tex_v ||
        l.tex_w < 1 || l.tex_h < 1 || uint64_t(l.tex_w) * uint64_t(l.tex_h) > 16777216u)
        return false;
    glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
    glViewport(0, 0, l.tex_w, l.tex_h);
    glDisable(GL_BLEND);
    BindYuvDrawState(l, 1.0f, true);
    glUniform2f(yuv_prog_.u_screen, static_cast<float>(l.tex_w), static_cast<float>(l.tex_h));
    const float fw = static_cast<float>(l.tex_w);
    const float fh = static_cast<float>(l.tex_h);
    const float verts[16] = {
        0, 0, 0, 0,   fw, 0, 1, 0,
        0, fh, 0, 1,  fw, fh, 1, 1,
    };
    quad_stream_.DrawQuad(verts, yuv_prog_.a_pos, yuv_prog_.a_uv, yuv_prog_.a_opacity);
    return true;
}

uint32_t Compositor::ResolveYuvLayerRgba(Layer &l) {
    if (!l.yuv_active || !yuv_prog_.program || !l.yuv_tex_y || !l.yuv_tex_u || !l.yuv_tex_v ||
        l.tex_w < 1 || l.tex_h < 1 || uint64_t(l.tex_w) * uint64_t(l.tex_h) > 16777216u)
        return 0;
    if (l.yuv_rgba_tex && l.yuv_rgba_fbo && !l.yuv_rgba_dirty &&
        l.yuv_rgba_w == l.tex_w && l.yuv_rgba_h == l.tex_h)
        return l.yuv_rgba_tex;

    GLint prev_fbo = 0, prev_vp[4] = {0, 0, 0, 0}, prev_prog = 0, prev_active = GL_TEXTURE0;
    const GLboolean was_blend = glIsEnabled(GL_BLEND);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);

    if (!l.yuv_rgba_tex) {
        glGenTextures(1, &l.yuv_rgba_tex);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, l.yuv_rgba_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    if (l.yuv_rgba_w != l.tex_w || l.yuv_rgba_h != l.tex_h) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, l.yuv_rgba_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, l.tex_w, l.tex_h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        l.yuv_rgba_w = l.tex_w;
        l.yuv_rgba_h = l.tex_h;
    }
    if (!l.yuv_rgba_fbo) {
        glGenFramebuffers(1, &l.yuv_rgba_fbo);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, l.yuv_rgba_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, l.yuv_rgba_tex, 0);
    bool ok = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) &&
              RenderYuvLayerToFbo(l, l.yuv_rgba_fbo);

    glBindFramebuffer(GL_FRAMEBUFFER, prev_fbo);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glUseProgram(static_cast<GLuint>(prev_prog));
    if (was_blend) {
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }
    glActiveTexture(static_cast<GLenum>(prev_active));

    if (!ok) {
        if (l.yuv_rgba_fbo) { glDeleteFramebuffers(1, &l.yuv_rgba_fbo); l.yuv_rgba_fbo = 0; }
        if (l.yuv_rgba_tex) { glDeleteTextures(1, &l.yuv_rgba_tex); l.yuv_rgba_tex = 0; }
        l.yuv_rgba_w = l.yuv_rgba_h = 0;
        return 0;
    }
    l.yuv_rgba_dirty = false;
    return l.yuv_rgba_tex;
}

void Compositor::BindYuvDrawState(const Layer &l, float alpha, bool top_down) const {
    glUseProgram(yuv_prog_.program);
    glUniform1f(yuv_prog_.u_top_down, top_down ? 1.0f : 0.0f);
    glUniform2f(yuv_prog_.u_screen, static_cast<float>(stage_w_), static_cast<float>(stage_h_));
    glUniform1f(yuv_prog_.u_alpha, alpha);
    glUniform1f(yuv_prog_.u_has_mask, (l.yuv_has_mask && l.yuv_tex_mask) ? 1.0f : 0.0f);

    const float uv_sx = (l.yuv_u_w > 0 && l.tex_w > 0)
                            ? static_cast<float>(l.tex_w) / static_cast<float>(l.yuv_u_w * 2)
                            : 1.0f;
    const float uv_sy = (l.yuv_u_h > 0 && l.tex_h > 0)
                            ? static_cast<float>(l.tex_h) / static_cast<float>(l.yuv_u_h * 2)
                            : 1.0f;
    glUniform2f(yuv_prog_.u_uv_scale, uv_sx, uv_sy);

    const bool full = (l.yuv_color_range == VideoDecoder::YuvColorRange::Full);
    const bool bt709 = (l.yuv_color_space == VideoDecoder::YuvColorSpace::Bt709);
    const float y_off = full ? 0.0f : (16.0f / 255.0f);
    const float c_off = 128.0f / 255.0f;
    glUniform3f(yuv_prog_.u_yuv_offset, y_off, c_off, c_off);

    const float ys = full ? 1.0f : (255.0f / 219.0f);
    const float cs = full ? 1.0f : (255.0f / 224.0f);
    const float rv = (bt709 ? 1.5748f : 1.4020f) * cs;
    const float gu = (bt709 ? -0.18732427f : -0.34413629f) * cs;
    const float gv = (bt709 ? -0.46812427f : -0.71413629f) * cs;
    const float bu = (bt709 ? 1.8556f : 1.7720f) * cs;
    const float mat[9] = {
        ys, ys, ys,
        0.0f, gu, bu,
        rv, gv, 0.0f,
    };
    glUniformMatrix3fv(yuv_prog_.u_yuv_mat, 1, GL_FALSE, mat);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, l.yuv_tex_y);
    glUniform1i(yuv_prog_.u_tex_y, 0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, l.yuv_tex_u);
    glUniform1i(yuv_prog_.u_tex_u, 1);

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, l.yuv_tex_v);
    glUniform1i(yuv_prog_.u_tex_v, 2);

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, (l.yuv_has_mask && l.yuv_tex_mask) ? l.yuv_tex_mask : l.yuv_tex_y);
    glUniform1i(yuv_prog_.u_tex_mask, 3);

    glActiveTexture(GL_TEXTURE0);
}

bool Compositor::SetText(const std::string &id, const std::string &text,
                         float size, uint32_t color, float wrapWidth,
                         const std::map<std::string, std::string>& style,
                         const std::vector<TextRuby>& ruby) {
    return SetText(id, text, size, color, wrapWidth, style, ruby, {});
}

bool Compositor::SetText(const std::string &id, const std::string &text,
                         float size, uint32_t color, float wrapWidth,
                         const std::map<std::string, std::string>& style,
                         const std::vector<TextRuby>& ruby,
                         const std::vector<TextSpan>& spans) {
    ++revision_;
    if (text.empty()) {
        const auto &ix = IdIndex();
        for (uint32_t f = FindLayer(id); f != kNoLayer; f = ix.next_same[f]) {
            auto &l = layers_[f];
            l.glyphs.clear(); l.text.clear();
            l.text_size = 0; l.text_color = 0; l.text_wrap_width = 0;
            l.text_style.clear(); l.text_ruby.clear();
            l.text_pen_x = l.text_pen_y = 0;
            ReleaseLayerTexture(l);
            l.alpha_grid.clear(); l.alpha_grid_w = l.alpha_grid_h = 0;
            l.tex_w = l.tex_h = 0;
            l.w = l.h = 0;
        }
        return true;
    }
    if (!font_ready_) return false;
    const auto save_style = [&](Layer& layer) {
        layer.text_size = size;
        layer.text_color = color;
        layer.text_wrap_width = wrapWidth;
        layer.text_style = style;
        layer.text_ruby = ruby;
    };
    struct FaceMetrics {
        stbtt_fontinfo *info = nullptr;
        uint32_t generation = 0;
        int font_height = 0;
        int ascent = 0, descent = 0, linegap = 0;
        bool ok = false;
    };
    const auto resolve_face = [](stbtt_fontinfo *fi, uint32_t gen) -> FaceMetrics {
        FaceMetrics fm;
        if (!fi) return fm;
        // [font size] requests the ascender-to-descender pixel height, not
        // pixels per em. Some fonts leave hhea metrics empty and provide their
        // height in OS/2; resolve a positive height before dividing.
        int ha = 0, hd = 0;
        stbtt_GetFontVMetrics(fi, &ha, &hd, nullptr);
        int fh = ha - hd;
        if (fh <= 0 && stbtt_GetFontVMetricsOS2(fi, &ha, &hd, nullptr))
            fh = ha - hd;
        if (fh <= 0) return fm;
        // CJK fonts often keep a much taller hhea clipping box than their
        // typographic em box. Prefer OS/2 metrics for baseline when present.
        int asc = 0, desc = 0, lg = 0;
        stbtt_GetFontVMetrics(fi, &asc, &desc, &lg);
        stbtt_GetFontVMetricsOS2(fi, &asc, &desc, &lg);
        fm.info = fi;
        fm.generation = gen;
        fm.font_height = fh;
        fm.ascent = asc;
        fm.descent = desc;
        fm.linegap = lg;
        fm.ok = true;
        return fm;
    };
    const FaceMetrics base_face = resolve_face(
        static_cast<stbtt_fontinfo *>(font_info_), font_generation_);
    if (!base_face.ok) return false;
    auto *info = base_face.info;
    const auto number = [&](const char* name, float fallback) {
        const auto it = style.find(name);
        return it == style.end() ? fallback : std::atof(it->second.c_str());
    };
    size = std::clamp(size, 1.0f, 256.0f);
    // GDI (the original engine maps `size` onto lfHeight, a character height)
    // and this rasteriser disagree about what "size" means by the ratio between
    // a font's ascender-to-descender span and its em. ARTC_TEXT_SCALE lets the
    // two be matched against the PC build without a rebuild; 1.0 keeps the
    // current layout. (Retina glyph supersampling uses ARTC_GLYPH_SCALE.)
    static const float text_scale = [] {
        const char *v = std::getenv("ARTC_TEXT_SCALE");
        const float parsed = v ? std::atof(v) : 0.0f;
        return (parsed > 0.2f && parsed < 5.0f) ? parsed : 1.0f;
    }();
    const auto height_scale = [](const FaceMetrics &fm, float pixels) {
        return pixels * text_scale / static_cast<float>(fm.font_height);
    };
    const int units_per_em = static_cast<int>(std::lround(1.0 / stbtt_ScaleForMappingEmToPixels(info, 1.0f)));
    const float scale = height_scale(base_face, size);
    if (!std::isfinite(scale) || scale <= 0) return false;
    const int outline = std::clamp(static_cast<int>(number("outline", 0)), 0, 8);
    const int ruby_outline = std::clamp(
        static_cast<int>(number("rubyoutline", static_cast<float>(outline))), 0, 8);
    const float tracking = number("kerning", 0);
    const float ruby_tracking = number("rubykerning", 0);
    const int shadow = std::clamp(static_cast<int>(number("shadow", 0)), 0, 256);
    const auto alignment = style.find("align");
    const std::string align = alignment == style.end() ? "left" : alignment->second;
    const auto stroke = style.find("outlinecolor");
    const uint32_t outline_color = stroke == style.end() ? 0 :
        static_cast<uint32_t>(strtoul(stroke->second.c_str(), nullptr, 16));
    // Text shadow defaults ON to match the Windows engine (HENPRI shadow=1
    // dialogue/menu text); ARTC_TEXT_SHADOW=0 opts out for A/B diagnostics.
    static const bool text_shadow = [] {
        const char *v = std::getenv("ARTC_TEXT_SHADOW");
        return !(v && *v == '0');
    }();
    const auto stroke_shadow = style.find("shadowcolor");
    const uint32_t shadow_color = !text_shadow ? 0 :
        (stroke_shadow == style.end() ? 0u :
         static_cast<uint32_t>(strtoul(stroke_shadow->second.c_str(), nullptr, 16)));
    const int shadow_px = text_shadow ? shadow : 0;

    if (LayerTraceEnabled())
        Log(kLogInfo, "text-metrics: size=" + std::to_string((int)size) +
                          " font_height=" + std::to_string(base_face.font_height) +
                          " scale_h=" + std::to_string(scale) +
                          " scale_em=" + std::to_string(stbtt_ScaleForMappingEmToPixels(info, 1.0f)) +
                          " em_px=" + std::to_string(EmPixelsForSize(size, text_scale, base_face.font_height, units_per_em)) +
                          " em_gain=" + std::to_string(EmToSpanRatio(base_face.font_height, units_per_em)) +
                          " linegap=" + std::to_string(base_face.linegap) +
                          " shadow=" + std::to_string(shadow) +
                          " shadow_color=" + std::to_string(shadow_color));

    // UTF-8 → codepoints → glyphs, then two-pass word layout:
    //   pass 1 measures every glyph's advance;
    //   pass 2 places them into lines, wrapping whenever pen_x would exceed
    //   wrapWidth (>0). Line width = max over the line; total height = #lines.
    const auto decode_with_offsets = [](const std::string& s,
                                        std::vector<size_t> *offsets) {
        std::vector<uint32_t> cps;
        cps.reserve(s.size());
        if (offsets) { offsets->clear(); offsets->reserve(s.size() + 1); }
        for (size_t i = 0; i < s.size();) {
            if (offsets) offsets->push_back(i);
            const unsigned char c = s[i];
            uint32_t cp = c; int len = 1;
            if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) { cp = c & 0x1F; len = 2; cp = (cp << 6) | (s[i + 1] & 0x3F); }
            else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) { cp = c & 0x0F; len = 3; cp = (cp << 6) | (s[i + 1] & 0x3F); cp = (cp << 6) | (s[i + 2] & 0x3F); }
            else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) { cp = c & 0x07; len = 4; cp = (cp << 6) | (s[i + 1] & 0x3F); cp = (cp << 6) | (s[i + 2] & 0x3F); cp = (cp << 6) | (s[i + 3] & 0x3F); }
            i += len; cps.push_back(cp);
        }
        if (offsets) offsets->push_back(s.size());
        return cps;
    };
    std::vector<size_t> byte_offsets;
    auto cps = decode_with_offsets(text, &byte_offsets);
    const size_t base_count = cps.size();
    if (base_count == 0) return false;

    struct GlyphStyle {
        FaceMetrics face;
        float px_size = 0;
        float scale = 0;
        uint32_t color = 0xFFFFFF;
        int outline = 0;
        uint32_t outline_color = 0;
        int shadow_layout = 0;
        int shadow_px = 0;
        uint32_t shadow_color = 0;
        float kerning = 0;
        bool is_ruby = false;
    };
    const GlyphStyle base_style{
        base_face, size, scale, color, outline, outline_color,
        shadow, shadow_px, shadow_color, tracking, false
    };
    std::vector<GlyphStyle> gstyles(base_count, base_style);
    if (!spans.empty()) {
        std::unordered_map<std::string, FaceMetrics> span_faces;
        for (const auto &sp : spans) {
            if (sp.length == 0 || sp.start >= text.size()) continue;
            const size_t end_byte = std::min(text.size(), sp.start + sp.length);
            FaceMetrics sp_face;
            if (!sp.face.empty()) {
                auto it = span_faces.find(sp.face);
                if (it == span_faces.end()) {
                    const CachedFont *cf = LoadFontCached(sp.face);
                    FaceMetrics resolved = cf ? resolve_face(
                        static_cast<stbtt_fontinfo *>(cf->info), cf->generation) : FaceMetrics{};
                    it = span_faces.emplace(sp.face, resolved).first;
                }
                sp_face = it->second;
            }
            const size_t k0 = static_cast<size_t>(
                std::lower_bound(byte_offsets.begin(), byte_offsets.end(), sp.start) -
                byte_offsets.begin());
            for (size_t k = k0; k < base_count && byte_offsets[k] < end_byte; ++k) {
                auto &gs = gstyles[k];
                if (sp_face.ok) {
                    gs.face = sp_face;
                    gs.scale = height_scale(gs.face, gs.px_size);
                }
                if (sp.size > 0) {
                    gs.px_size = std::clamp(sp.size, 1.0f, 256.0f);
                    gs.scale = height_scale(gs.face, gs.px_size);
                }
                if (sp.has_color) gs.color = sp.color;
                if (sp.outline >= 0) gs.outline = std::clamp(sp.outline, 0, 8);
                if (sp.has_outline_color) gs.outline_color = sp.outline_color;
                if (sp.shadow >= 0) {
                    gs.shadow_layout = std::clamp(sp.shadow, 0, 256);
                    gs.shadow_px = text_shadow ? gs.shadow_layout : 0;
                }
                if (sp.has_shadow_color) gs.shadow_color = text_shadow ? sp.shadow_color : 0u;
                if (sp.has_kerning) gs.kerning = sp.kerning;
            }
        }
    }

    float max_size = size;
    float max_sascent = base_face.ascent * scale;
    int max_outline = outline;
    int max_shadow = shadow;
    for (size_t k = 0; k < base_count; ++k) {
        const auto &gs = gstyles[k];
        if (!std::isfinite(gs.scale) || gs.scale <= 0) return false;
        max_size = std::max(max_size, gs.px_size);
        max_sascent = std::max(max_sascent, gs.face.ascent * gs.scale);
        max_outline = std::max(max_outline, gs.outline);
        max_shadow = std::max(max_shadow, gs.shadow_layout);
    }

    // spacemiddle separates the reserved ruby row from the main glyph row.
    // It is often negative; omitting rubysize makes adjacent lines overlap.
    const float ruby_row = std::max(0.0, number("rubysize", ruby.empty() ? 0 : size/2));
    const float row_top = number("spacetop", 0) + ruby_row + number("spacemiddle", 0);
    const int baseline = static_cast<int>(std::ceil(max_sascent + row_top)) + max_outline;
    // A character's layout cell retains the requested height even when
    // OS/2 typographic metrics are shorter than the CELL sizing metrics.
    // Effect padding is part of that cell, as it is for horizontal advance.
    // Negative spacebottom tightens inter-line spacing (matching HENPRI.exe
    // and font_style_regressions) while `bottom` below preserves at least one
    // full cell_h so single-line slots with negative spacebottom never clip.
    const float cell_h = max_size + 2 * max_outline + max_shadow + row_top;
    const float advance_h = std::max(1.0f, cell_h + (float)number("spacebottom", 0));

    // Layout uses the character surface width, including effect padding.
    // Keep the verified pixel-height raster scale; tracking is in stage pixels.
    const auto character_advance = [](const GlyphStyle &gs, int glyph) {
        int advance = 0, bearing = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetGlyphHMetrics(gs.face.info, glyph, &advance, &bearing);
        stbtt_GetGlyphBitmapBox(gs.face.info, glyph, gs.scale, gs.scale, &x0, &y0, &x1, &y1);
        const int natural = std::max(static_cast<int>(std::lround(advance * gs.scale)),
                                     std::max(0, x0) + x1 - x0);
        return static_cast<int>(std::lround(natural + 2 * gs.outline + gs.shadow_layout + gs.kerning));
    };

    std::vector<int> glyphs;
    std::vector<int> advances;
    glyphs.reserve(base_count); advances.reserve(base_count);
    for (size_t k = 0; k < base_count; ++k) {
        const int gi = stbtt_FindGlyphIndex(gstyles[k].face.info, static_cast<int>(cps[k]));
        glyphs.push_back(gi);
        advances.push_back(character_advance(gstyles[k], gi));
    }
    struct RubyGroup { size_t first, last, glyph_first, glyph_last; int base_width, width; };
    std::vector<RubyGroup> ruby_groups;
    FaceMetrics ruby_face = base_face;
    if (!ruby.empty()) {
        auto try_ruby_face = [&](const char *key, bool require_path) {
            const auto it = style.find(key);
            if (it == style.end() || it->second.empty()) return false;
            if (require_path && it->second.find('.') == std::string::npos &&
                it->second.find('/') == std::string::npos) return false;
            const CachedFont *cf = LoadFontCached(it->second);
            if (!cf) return false;
            FaceMetrics fm = resolve_face(static_cast<stbtt_fontinfo *>(cf->info), cf->generation);
            if (!fm.ok) return false;
            ruby_face = fm;
            return true;
        };
        if (!try_ruby_face("rubyface", false)) try_ruby_face("ruby", true);
    }
    const float ruby_size=std::clamp(number("rubysize",size/2),1.0,256.0);
    const float ruby_scale=height_scale(ruby_face, ruby_size);
    if (!std::isfinite(ruby_scale) || ruby_scale <= 0) return false;
    const GlyphStyle ruby_style{
        ruby_face, ruby_size, ruby_scale, color, ruby_outline, outline_color,
        shadow, shadow_px, shadow_color, ruby_tracking, true
    };
    for(const auto& r:ruby) {
        if(r.start>text.size() || r.length>text.size()-r.start || r.text.empty()) continue;
        const size_t first = static_cast<size_t>(
            std::lower_bound(byte_offsets.begin(), byte_offsets.end(), r.start) -
            byte_offsets.begin());
        const size_t last = static_cast<size_t>(
            std::lower_bound(byte_offsets.begin(), byte_offsets.end(), r.start + r.length) -
            byte_offsets.begin());
        if(first>=last || last>base_count) continue;
        if(!ruby_groups.empty() && first<ruby_groups.back().last) continue;
        if(std::find(cps.begin()+first,cps.begin()+last,'\n')!=cps.begin()+last) continue;
        int base_width=0, ruby_width=0;
        for(size_t k=first;k<last;++k) base_width+=advances[k];
        const size_t glyph_first=glyphs.size();
        for(uint32_t cp:decode_with_offsets(r.text, nullptr)) {
            int gi=stbtt_FindGlyphIndex(ruby_face.info,static_cast<int>(cp));
            cps.push_back(cp); glyphs.push_back(gi);
            gstyles.push_back(ruby_style);
            advances.push_back(character_advance(ruby_style, gi));
            ruby_width+=advances.back();
        }
        const int width=std::max(base_width,ruby_width);
        // Ruby and its base occupy one unbreakable block. A longer reading
        // reserves room in the line, so it cannot collide with adjacent text.
        ruby_groups.push_back({first,last,glyph_first,glyphs.size(),base_width,width});
    }

    // layout: (line, pen_x_in_line)
    std::vector<int> lx(glyphs.size()), ly(glyphs.size());
    std::vector<int> line_w(1, 0);
    struct Unit { size_t first,last; int width; const RubyGroup* ruby; };
    std::vector<Unit> units;
    for(size_t k=0;k<base_count;) {
        if(cps[k]=='\r') { lx[k++]=-1;continue; }
        const RubyGroup* group=nullptr;
        for(const auto& r:ruby_groups) if(r.first==k) {group=&r;break;}
        const size_t end=group ? group->last : k+1;
        units.push_back({k,end,group ? group->width : advances[k],group});k=end;
    }
    const bool prohibit=number("prohibit",0)!=0, hung=number("hung",0)!=0;
    // [indent] hanging indent: an opening pair character shifts following
    // (wrapped or explicit) lines to its right edge until the matching close.
    // Per-layer text rules: this slot's own prohibit/wordparts/indent state.
    const TextRules &rules = RulesFor(id);
    const std::vector<uint32_t> indent_pairs=DecodeUtf8Codepoints(rules.indent_pair);
    auto indent_open=[&](uint32_t cp,uint32_t* close)->bool {
        if(indent_pairs.size()<2)return false;
        for(size_t i=0;i+1<indent_pairs.size();i+=2)
            if(indent_pairs[i]==cp){*close=indent_pairs[i+1];return true;}
        return false;
    };
    int pen = 0, line = 0, indent_x = 0;
    int chars_in_line = 0;
    std::vector<std::pair<uint32_t,int>> indent_stack; // {expected close, prior indent}
    for(size_t u=0;u<units.size();) {
        const size_t k=units[u].first;
        if(cps[k]=='\n') {lx[k]=-1;pen=indent_x;++line;line_w.push_back(0);chars_in_line=0;++u;continue;}
        size_t end=u+1;int width=units[u].width;
        // Keep an opening bracket with its following text, and a closing
        // mark with the preceding text. Ruby remains one indivisible unit.
        while(prohibit && end<units.size() && cps[units[end].first]!='\n' &&
              (IsProhibitFoot(cps[units[end-1].last-1], rules) ||
               (IsWordpart(cps[units[end-1].last-1], rules) && IsWordpart(cps[units[end].first], rules)) ||
               (IsProhibitHead(cps[units[end].first], rules) && !(hung && HangPunctuation(cps[units[end].first]))))) {
            width+=units[end].width;++end;
        }
        if(pen>0 && wrapWidth>0 && pen+width>wrapWidth && !(hung && HangPunctuation(cps[k]))) {
            pen=indent_x;++line;line_w.push_back(0);chars_in_line=0;
        }
        for(;u<end;++u) {
            const auto& unit=units[u];
            if(const auto* group=unit.ruby) {
              int base_pen=pen+(group->width-group->base_width)/2;
              for(size_t j=group->first;j<group->last;++j) {
                  lx[j]=base_pen; ly[j]=line; base_pen+=advances[j];
              }
              int reading_width=0;
              for(size_t j=group->glyph_first;j<group->glyph_last;++j) reading_width+=advances[j];
              int ruby_pen=pen+(group->width-reading_width)/2;
              for(size_t j=group->glyph_first;j<group->glyph_last;++j) {
                  lx[j]=ruby_pen; ly[j]=line; ruby_pen+=advances[j];
              }
              chars_in_line+=static_cast<int>(group->last-group->first);
            } else {
              lx[unit.first]=pen;ly[unit.first]=line;
              const uint32_t base_cp=cps[unit.first];
              uint32_t close=0;
              if(indent_open(base_cp,&close)) {
                  const bool within=rules.indent_range<0 || chars_in_line<rules.indent_range;
                  if(within && (indent_stack.empty() || rules.indent_nest)) {
                      indent_stack.push_back({close,indent_x});
                      indent_x=pen+advances[unit.first];
                  }
              } else if(!indent_stack.empty() && indent_stack.back().first==base_cp) {
                  indent_x=indent_stack.back().second;
                  indent_stack.pop_back();
              }
              ++chars_in_line;
            }
            pen+=unit.width;line_w[line]=std::max(line_w[line],pen);
        }
    }
    const int n_lines = static_cast<int>(line_w.size());
    int tex_w = 0;
    for (int w : line_w) tex_w = w > tex_w ? w : tex_w;
    if (wrapWidth > 0) tex_w = std::max(tex_w, static_cast<int>(std::ceil(wrapWidth)));
    tex_w += max_outline * 2;
    if (tex_w <= 0 || tex_w > 4096) {
        Log(kLogWarn, "SetText: degenerate width " + std::to_string(tex_w));
        return false;
    }
    const int line_h = std::max(1, static_cast<int>(std::ceil(advance_h)));
    int bottom = std::max(line_h * n_lines,
                          static_cast<int>(std::ceil(cell_h)) + line_h * (n_lines - 1)) +
                 max_outline * 2;
    for (size_t k = 0; k < glyphs.size(); ++k) {
        if (lx[k] < 0) continue;
        int x0, y0, x1, y1;
        const auto &gs = gstyles[k];
        stbtt_GetGlyphBitmapBox(gs.face.info, glyphs[k], gs.scale, gs.scale, &x0, &y0, &x1, &y1);
        bottom = std::max(bottom, baseline + ly[k] * line_h + y1 + gs.outline + gs.shadow_px);
    }
    const int tex_h = bottom;
    if (tex_h <= 0 || tex_h > 4096) return false;

    // [glyph homing=1] — where the next character would go: the end of the
    // final line, including that line's alignment shift (matching the glyph
    // placement below). A trailing newline parks the pen on the fresh line.
    const int end_free = tex_w - 2 * max_outline - line_w[line];
    const float pen_x = static_cast<float>(pen) +
        (align == "center" ? end_free / 2.0f
                           : (align == "right" ? static_cast<float>(end_free) : 0.0f));
    const float pen_y = static_cast<float>(line * line_h);

    // Each glyph occupies its own padded atlas cell. Overlapping outlines
    // and kerning must not reveal neighbouring letters during a character
    // tween. The complete line layout stays fixed throughout the animation.
    // Cells come from the persistent glyph cache: repeat text skips stbtt
    // rasterization, CPU compositing and the GPU upload entirely.
    std::vector<TextGlyph> positioned;
    std::vector<const GlyphAtlas::Entry *> cells;
    const float rs = GlyphScale();
    const float inv = 1.0f / rs;
    const float ruby_baseline = max_outline + number("spacetop", 0) + ruby_face.ascent * ruby_scale;
    const uint32_t target_idx = FindLayer(id);
    for (int attempt = 0;; ++attempt) {
        bool evicted = false;
        positioned.clear();
        cells.clear();
        // Protect every atlas page referenced by other live layers (and every
        // page placed so far in this SetText call) so single-page LRU evicts
        // only cold unpinned pages without flickering or corrupting live text.
        uint64_t pinned_pages = 0;
        for (size_t li = 0; li < layers_.size(); ++li) {
            if (li == target_idx) continue;
            for (const auto &lg : layers_[li].glyphs) {
                const uint64_t bit = GlyphAtlas::PageBit(lg.page);
                if ((pinned_pages & bit) == 0) {
                    pinned_pages |= bit;
                    glyph_atlas_.TouchPage(lg.page);
                }
            }
        }
        for (size_t k = 0; k < glyphs.size(); ++k) {
            if (lx[k] < 0) continue;
            const auto &gs = gstyles[k];
            const int outline_rs = (int)std::lround((double)gs.outline * (double)rs);
            const int shadow_rs = (int)std::lround((double)gs.shadow_px * (double)rs);
            const auto *cell = glyph_atlas_.Lookup(
                gs.face.info, {glyphs[k], gs.face.generation, gs.scale * rs,
                               outline_rs, gs.color, gs.outline_color,
                               shadow_rs, gs.shadow_color},
                pinned_pages);
            if (!cell) {
                if (target_idx != kNoLayer && target_idx < layers_.size()) {
                    const auto &pages = glyph_atlas_.Pages();
                    bool stale = false;
                    for (const auto &lg : layers_[target_idx].glyphs) {
                        const auto up = glyph_page_uploaded_.find(lg.page);
                        if (lg.page >= pages.size() || up == glyph_page_uploaded_.end() ||
                            up->second != pages[lg.page].generation) {
                            stale = true;
                            break;
                        }
                    }
                    if (stale) {
                        layers_[target_idx].glyphs.clear();
                        layers_[target_idx].text.clear();
                    }
                }
                return false; // degenerate cell (legacy failure)
            }
            if (glyph_atlas_.WasReset()) { evicted = true; break; }
            pinned_pages |= GlyphAtlas::PageBit(cell->page);
            const int free_width=tex_w-2*max_outline-line_w[ly[k]];
            const int shift=align=="center" ? free_width/2 : (align=="right" ? free_width : 0);
            TextGlyph g;
            g.order=k;
            for(const auto& r:ruby_groups) if(k>=r.glyph_first && k<r.glyph_last) g.order=r.first;
            const float glyph_baseline = gs.is_ruby ? ruby_baseline : static_cast<float>(baseline);
            g.x=lx[k]+cell->xoff*inv+(max_outline-outline_rs*inv)+shift;
            g.y=glyph_baseline+ly[k]*line_h+cell->yoff*inv-outline_rs*inv;
            g.w=cell->w*inv; g.h=cell->h*inv;
            g.u0=cell->u0; g.v0=cell->v0; g.u1=cell->u1; g.v1=cell->v1;
            g.page=cell->page;
            positioned.push_back(g);
            cells.push_back(cell);
        }
        if (!evicted) break;
        // Watermark eviction: cells placed earlier in this pass and the other
        // layers' glyphs reference evicted pages — drop them and retry on the
        // fresh cache. A single text exceeding the page budget alone fails.
        // Always consume the one-shot notification, including that failure,
        // so later unrelated text is not rejected by the same eviction.
        if (attempt >= 1) {
            glyph_atlas_.ClearReset();
            return false;
        }
        for (auto &l : layers_) { l.glyphs.clear(); l.text.clear(); }
        DropGlyphGl();
        glyph_atlas_.ClearReset();
    }
    // Ensure every referenced page has an up-to-date GPU texture.
    for (size_t i = 0; i < positioned.size(); ++i)
        positioned[i].tex = GlyphPageTexture(cells[i]->page);

    // upsert layer; message-layer default position = bottom-left. Text
    // layers reference the shared atlas pages, not a per-SetText texture.
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        ReleaseLayerTexture(l);
        l.alpha_grid.clear(); l.alpha_grid_w = l.alpha_grid_h = 0;
        l.tex_w = tex_w; l.tex_h = tex_h;
        SetGlyphTimes(l, positioned, text);
        // The placeholder layer may carry a degenerate (0-sized) rect
        // from its ghost creation — the new raster defines the display
        // size, otherwise the quad collapses and nothing is drawn.
        l.w = (float)tex_w;
        l.h = (float)tex_h;
        l.content_x = number("left", 0);
        l.content_y = number("top", 0);
        l.text_pen_x = pen_x;
        l.text_pen_y = pen_y;
        save_style(l);
        Log(kLogInfo, "SetText: replaced " + id + " " +
                          std::to_string(tex_w) + "x" + std::to_string(tex_h) +
                          " (glyphs " + std::to_string(l.glyphs.size()) + ")");
        return true;
    }
    Layer l;
    l.id = id;
    l.texture = 0;
    l.tex_w = tex_w; l.tex_h = tex_h;
    SetGlyphTimes(l, positioned, text);
    l.w = (float)tex_w; l.h = (float)tex_h;
    l.content_x = number("left", 0);
    l.content_y = number("top", 0);
    l.text_pen_x = pen_x;
    l.text_pen_y = pen_y;
    save_style(l);
    l.z = 100; // above scene layers
    PushLayer(std::move(l));
    Log(kLogInfo, "SetText: " + id + " " + std::to_string(tex_w) + "x" +
                      std::to_string(tex_h) + " '" + text.substr(0, 24) + "'");
    return true;
}

void Compositor::DeleteLayer(const std::string &id) {
    ++revision_;
    // group delete: an id names the whole subtree (artemis groups layers as
    // "500.d.1.0", "500.z.*", ...; scripts delete the parent "500" only).
    const std::string prefix = id + ".";
    // Text rules belong to the layer object: drop them with it (a recreated
    // slot starts from defaults, like the original's lydel+lyc pair).
    for (auto it = text_rules_.begin(); it != text_rules_.end();) {
        if (it->first == id || it->first.compare(0, prefix.size(), prefix) == 0)
            it = text_rules_.erase(it);
        else
            ++it;
    }
    for (auto it = layers_.begin(); it != layers_.end();) {
        if (it->id == id ||
            it->id.compare(0, prefix.size(), prefix) == 0) {
            ReleaseLayerTexture(*it);
            InvalidateLayerIndex();
            it = layers_.erase(it);
        } else {
            ++it;
        }
    }
}

// Drop decodes that belong to the scene being torn down and wait for the ones
// already running: a texture decoded for the old scene must never be attached
// to a layer of the next one (checkpoint restore rebuilds the whole layer list).
void Compositor::DiscardPendingDecodes() {
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_outstanding_ -= (int)decode_jobs_.size();
        decode_jobs_.clear();
        decode_done_.clear();
        decode_inflight_.clear();
        decode_waiters_.clear();
        pending_decodes_.clear();
    }
    if (decode_pool_.empty()) return;
    decode_cv_.notify_all();   // wake workers so they see the empty queue
    std::unique_lock<std::mutex> lock(decode_mutex_);
    decode_barrier_cv_.wait(lock, [this] { return decode_outstanding_ <= 0; });
    decode_outstanding_ = 0;
    decode_done_.clear();
}

void Compositor::ResetScene() {
    DiscardPendingDecodes();
    for (auto &mask : masks_)
        if (mask.second.texture) glDeleteTextures(1, &mask.second.texture);
    masks_.clear();
    ReleaseAuxTexturesGl();
    for (auto &l : layers_) {
        ReleaseLayerTexture(l);
    }
    InvalidateLayerIndex();
    layers_.clear();
    tweens_.clear();
    finished_tweens_.clear();
    tween_set_.clear();
    collecting_tweens_ = false;
    anime_.clear();
    text_rules_.clear();
    if (trans_rule_tex_) { glDeleteTextures(1, &trans_rule_tex_); trans_rule_tex_ = 0; }
    ReleaseStageMaskGl();
    trans_active_ = false;
    trans_start_ms_ = 0;
    trans_time_ms_ = 0;
    draw_textures_rev_ = ~0ull;
    ++revision_;
}

void Compositor::ReleaseGl() {
    DiscardPendingDecodes();
    decode_mode_ready_ = false;
    shaders_.ReleaseGl();
    shader_diag_logged_.clear();
    for(auto& mask:masks_)if(mask.second.texture)glDeleteTextures(1,&mask.second.texture);
    masks_.clear();
    ReleaseAuxTexturesGl();
    DropGlyphGl();
    ++revision_;
    for (auto &l : layers_) {
        ReleaseLayerTexture(l);
    }
    InvalidateLayerIndex();
    layers_.clear();
    ClearImageCacheGl();
    tweens_.clear();
    finished_tweens_.clear();
    tween_set_.clear(); collecting_tweens_ = false;
    anime_.clear();
    text_rules_.clear();
    if (trans_rule_tex_) { glDeleteTextures(1, &trans_rule_tex_); trans_rule_tex_ = 0; }
    if (last_frame_tex_) { glDeleteTextures(1, &last_frame_tex_); last_frame_tex_ = 0; }
    if (scene_fbo_) { glDeleteFramebuffers(1, &scene_fbo_); scene_fbo_ = 0; }
    if (scene_tex_) { glDeleteTextures(1, &scene_tex_); scene_tex_ = 0; }
    scene_fbo_w_ = 0; scene_fbo_h_ = 0;
    ReleaseStageMaskGl();
    if (prog_.program) { glDeleteProgram(prog_.program); prog_.program = 0; }
    if (tprog_.program) { glDeleteProgram(tprog_.program); tprog_.program = 0; }
    if (yuv_prog_.program) { glDeleteProgram(yuv_prog_.program); yuv_prog_ = {}; }
    quad_stream_.ReleaseGl();
    caps_ = GlCaps{};
    trans_active_ = false;
    trans_have_frame_ = false;
    draw_textures_rev_ = ~0ull;
    gl_ready_ = false;
}

void Compositor::Shutdown() {
    // Join the decode workers before teardown: a joinable std::thread would
    // terminate the process on destruction.
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_stop_ = true;
        decode_outstanding_ -= (int)decode_jobs_.size();
        decode_jobs_.clear();
    }
    decode_cv_.notify_all();
    for (auto &worker : decode_pool_)
        if (worker.joinable()) worker.join();
    decode_pool_.clear();
    {
        std::lock_guard<std::mutex> lock(decode_mutex_);
        decode_stop_ = false;
        decode_outstanding_ = 0;
        decode_done_.clear();
        decode_inflight_.clear();
        decode_waiters_.clear();
        pending_decodes_.clear();
    }
    decode_barrier_cv_.notify_all();
    ReleaseGl();
    ClearFontCache();
    present_cb_ = nullptr;
}

bool Compositor::Snapshot(SnapshotImage& output) const {
    if(!gl_ready_ || !scene_fbo_ || stage_w_<1 || stage_h_<1)return false;
    // The scene FBO may be supersampled (ARTC_RENDER_SCALE); capture its actual size.
    const int snap_w = scene_fbo_w_ > 0 ? scene_fbo_w_ : std::max(1, (int)std::lround(stage_w_ * RenderScale()));
    const int snap_h = scene_fbo_h_ > 0 ? scene_fbo_h_ : std::max(1, (int)std::lround(stage_h_ * RenderScale()));
    if (uint64_t(snap_w) * snap_h > 16777216) return false;
    SnapshotImage image;image.width=snap_w;image.height=snap_h;image.rgba.resize(size_t(snap_w)*snap_h*4);
    GLint framebuffer=0,alignment=0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING,&framebuffer);glGetIntegerv(GL_PACK_ALIGNMENT,&alignment);
    glBindFramebuffer(GL_FRAMEBUFFER,scene_fbo_);glPixelStorei(GL_PACK_ALIGNMENT,1);
    while(glGetError()!=GL_NO_ERROR) {}
    glReadPixels(0,0,snap_w,snap_h,GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data());
    const auto error=glGetError();glPixelStorei(GL_PACK_ALIGNMENT,alignment);glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
    if(error!=GL_NO_ERROR)return false;
    const size_t stride=size_t(snap_w)*4;
    for(int y=0;y<snap_h/2;++y)
        std::swap_ranges(image.rgba.begin()+y*stride,image.rgba.begin()+(y+1)*stride,image.rgba.begin()+(snap_h-1-y)*stride);
    output=std::move(image);return true;
}

bool Compositor::SnapshotLayer(const std::string &id, SnapshotImage &output) const {
#if defined(ARTC_HAS_GLES) && !defined(ARTC_USE_DESKTOP_GL)
    (void)id;
    (void)output;
    return false;   // GLES2 has no glGetTexImage
#else
    if (!gl_ready_) return false;
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        const auto &l = layers_[found];
        if (!l.texture || l.tex_w < 1 || l.tex_h < 1) return false;
        if (l.yuv_active) {
            if (!yuv_prog_.program || !l.yuv_tex_y || !l.yuv_tex_u || !l.yuv_tex_v ||
                uint64_t(l.tex_w) * uint64_t(l.tex_h) > 16777216u)
                return false;
            GLint prev_fbo = 0, prev_vp[4] = {0, 0, 0, 0}, prev_align = 4, prev_prog = 0;
            const GLboolean was_blend = glIsEnabled(GL_BLEND);
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
            glGetIntegerv(GL_VIEWPORT, prev_vp);
            glGetIntegerv(GL_PACK_ALIGNMENT, &prev_align);
            glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
            GLuint tmp_tex = 0, tmp_fbo = 0;
            glGenTextures(1, &tmp_tex);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tmp_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, l.tex_w, l.tex_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glGenFramebuffers(1, &tmp_fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, tmp_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, tmp_tex, 0);
            bool ok = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) &&
                      RenderYuvLayerToFbo(l, tmp_fbo);
            SnapshotImage img;
            if (ok) {
                img.width = l.tex_w;
                img.height = l.tex_h;
                img.rgba.resize(static_cast<size_t>(l.tex_w) * static_cast<size_t>(l.tex_h) * 4u);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glGetError();
                glReadPixels(0, 0, l.tex_w, l.tex_h, GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
                ok = (glGetError() == GL_NO_ERROR);
            }
            glPixelStorei(GL_PACK_ALIGNMENT, prev_align);
            glBindFramebuffer(GL_FRAMEBUFFER, prev_fbo);
            glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
            glUseProgram(static_cast<GLuint>(prev_prog));
            if (was_blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
            glActiveTexture(GL_TEXTURE0);
            if (tmp_fbo) glDeleteFramebuffers(1, &tmp_fbo);
            if (tmp_tex) glDeleteTextures(1, &tmp_tex);
            if (!ok) return false;
            output = std::move(img);
            return true;
        }
        SnapshotImage img;
        img.width = l.tex_w;
        img.height = l.tex_h;
        img.rgba.assign((size_t)l.tex_w * (size_t)l.tex_h * 4u, 0);
        GLint previous = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glBindTexture(GL_TEXTURE_2D, l.texture);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
        const auto error = glGetError();
        glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
        if (error != GL_NO_ERROR) return false;
        output = std::move(img);
        return true;
    }
    return false;
#endif
}

void Compositor::DumpLayers(const char* reason) const {
    Log(kLogInfo, std::string("dump-layers: ") + (reason ? reason : "") +
                      " count=" + std::to_string(layers_.size()));
    for (const auto& l : layers_) {
        Log(kLogInfo, "dump-layers: id=" + l.id + " xy=" + std::to_string(l.x) + "," +
                          std::to_string(l.y) + " wh=" + std::to_string(l.w) + "x" +
                          std::to_string(l.h) + " tex=" + std::to_string(l.tex_w) + "x" +
                          std::to_string(l.tex_h) + " a=" + std::to_string(l.alpha) +
                          " vis=" + (l.visible ? "1" : "0") +
                          " sx=" + std::to_string(l.sx) + " sy=" + std::to_string(l.sy) +
                          " own=" + (l.own_pos ? "1" : "0") +
                          " clip=" + std::to_string(l.u0) + "," + std::to_string(l.v0) + "-" +
                          std::to_string(l.u1) + "," + std::to_string(l.v1) +
                          " glyphs=" + std::to_string(l.glyphs.size()) +
                          " src=" + l.source_file + " content=" +
                          std::to_string(l.content_x) + "," + std::to_string(l.content_y));
    }
}

void Compositor::FlushPendingDecodes() {
    if (!gl_ready_ || !parallel_decode_) return;
    WaitForDecodeBatch();
}

bool Compositor::RenderSceneFbo() {
    if (!gl_ready_ || stage_w_ < 1 || stage_h_ < 1) return false;
    // Parallel decode is still synchronous for the game: upload this frame's
    // images before anything is rendered, so the frame shows the new scene and
    // never a placeholder or the previous character sheet.
    if (parallel_decode_) WaitForDecodeBatch();
    DrainDecodedImages();
    // Fallback: a request that has not completed within a few frames is decoded
    // now (this frame pays for it) so the layer shows the right image.
    if (async_decode_ && !pending_decodes_.empty()) {
        for (auto it = pending_decodes_.begin(); it != pending_decodes_.end();) {
            if (--it->second.frames_left > 0) { ++it; continue; }
            DecodedImage done;
            done.id = it->first; done.key = it->second.key; done.file = it->second.file;
            done.seq = it->second.seq;
            int w = 0, h = 0, channels = 0;
            if (uint8_t *px = stbi_load_from_memory(it->second.bytes.data(),
                                                    (int)it->second.bytes.size(), &w, &h, &channels, 4)) {
                done.w = w; done.h = h;
                done.rgba.assign(px, px + (size_t)w * h * 4);
                stbi_image_free(px);
                Log(kLogDebug, "lyc: async fallback decode " + it->second.file);
                std::vector<DecodedImage> one;
                one.push_back(std::move(done));
                {
                    std::lock_guard<std::mutex> lock(decode_mutex_);
                    decode_done_.push_back(std::move(one.front()));
                }
            }
            it = pending_decodes_.erase(it);
        }
        // Upload whatever the fallback produced in this same frame.
        DrainDecodedImages();
    }

    GLint target = 0, viewport[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &target);
    glGetIntegerv(GL_VIEWPORT, viewport);
    const int fbo_w = std::max(1, (int)std::lround(stage_w_ * RenderScale()));
    const int fbo_h = std::max(1, (int)std::lround(stage_h_ * RenderScale()));
    if (scene_fbo_ && (scene_fbo_w_ != fbo_w || scene_fbo_h_ != fbo_h)) {
        glDeleteFramebuffers(1, &scene_fbo_); scene_fbo_ = 0;
        if (scene_tex_) { glDeleteTextures(1, &scene_tex_); scene_tex_ = 0; }
    }
    if (!scene_fbo_) {
        glGenTextures(1, &scene_tex_);
        glBindTexture(GL_TEXTURE_2D, scene_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fbo_w, fbo_h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &scene_fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, scene_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scene_tex_, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            Log(kLogError, "compositor: scene framebuffer incomplete");
            glDeleteFramebuffers(1, &scene_fbo_); scene_fbo_ = 0;
            glDeleteTextures(1, &scene_tex_); scene_tex_ = 0;
            glBindFramebuffer(GL_FRAMEBUFFER, target);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            return false;
        }
        scene_fbo_w_ = fbo_w; scene_fbo_h_ = fbo_h;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, scene_fbo_);
    glViewport(0, 0, fbo_w, fbo_h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    // Immutable owner/group keys define a total order; reused scratch keeps
    // sorting allocation-free after warmup (T2-2).
    std::vector<const Layer *> &sorted = draw_sorted_;
    BuildDrawList(sorted,draw_order_scratch_);

    glUseProgram(prog_.program);
    glUniform2f(prog_.u_screen, (float)stage_w_, (float)stage_h_);
    glUniform1i(prog_.u_tex, 0);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    auto draw_leaf=[&](const Layer* l,const Transform& transform,float inherited,bool top_down) {
        const float ea=transform.alpha/inherited;
        if (!transform.visible || ea<=0) return;
        if (!l->texture && l->glyphs.empty()) return; // placeholder: nothing to draw
        if (l->yuv_active && l->glyphs.empty()) {
            if (!yuv_prog_.program || !l->yuv_tex_y || !l->yuv_tex_u || !l->yuv_tex_v) return;
            BindYuvDrawState(*l, ea, top_down);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            if (!l->mesh.empty() && l->mesh.size() % 4 == 0) {
                std::vector<float> &vertices = draw_mesh_vertices_;
                vertices.clear();
                vertices.reserve(l->mesh.size() / 4 * 5);
                for (size_t i = 0; i + 3 < l->mesh.size(); i += 4) {
                    const auto p = transform.Point(l->mesh[i], l->mesh[i + 1]);
                    vertices.insert(vertices.end(),
                                    {p.first, p.second, l->mesh[i + 2], l->mesh[i + 3], 1.0f});
                }
                if (!vertices.empty()) {
                    quad_stream_.DrawPosUvOpacity(GL_TRIANGLES, vertices.data(),
                                                  vertices.size() / 5,
                                                  yuv_prog_.a_pos, yuv_prog_.a_uv,
                                                  yuv_prog_.a_opacity);
                }
                return;
            }
            const auto p0 = transform.Point(0, 0), p1 = transform.Point(l->w, 0);
            const auto p2 = transform.Point(0, l->h), p3 = transform.Point(l->w, l->h);
            float verts[16] = {
                p0.first, p0.second, l->u0, l->v0, p1.first, p1.second, l->u1, l->v0,
                p2.first, p2.second, l->u0, l->v1, p3.first, p3.second, l->u1, l->v1,
            };
            quad_stream_.DrawQuad(verts, yuv_prog_.a_pos, yuv_prog_.a_uv, yuv_prog_.a_opacity);
            return;
        }
        glUseProgram(prog_.program);
        glUniform1f(prog_.u_top_down,top_down?1:0);
        glUniform2f(prog_.u_screen,float(stage_w_),float(stage_h_));
        glUniform1i(prog_.u_tex,0);glActiveTexture(GL_TEXTURE0);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
        glBindTexture(GL_TEXTURE_2D, l->texture);
        if (!l->glyphs.empty()) {
            // Glyph cells reference shared atlas pages (persistent cache);
            // group the quads per page texture and draw one batch each.
            // Scratch runs are reused across frames (capacity kept).
            size_t used_runs = 0;
            auto run_for = [&](uint32_t tex) -> std::vector<float> & {
                for (size_t i = 0; i < used_runs; ++i)
                    if (draw_glyph_runs_[i].first == tex)
                        return draw_glyph_runs_[i].second;
                if (used_runs == draw_glyph_runs_.size())
                    draw_glyph_runs_.emplace_back(tex, std::vector<float>());
                else
                    draw_glyph_runs_[used_runs].first = tex;
                std::vector<float> &v = draw_glyph_runs_[used_runs].second;
                v.clear();
                ++used_runs;
                return v;
            };
            for (const auto& g:l->glyphs) {
                float gx=g.x, gy=g.y, alpha=1;
                for (const auto& tw:l->text_in) {
                    const double elapsed=now_ms_-g.start_ms;
                    const float t=elapsed<0 ? 0 : (tw.time_ms<=0 ? 1 : std::min(1.0,elapsed/tw.time_ms));
                    const float diff=tw.diff*(1-ApplyEase(tw.ease,t));
                    if (tw.param=="alpha") alpha=std::clamp(1+diff/255.f,0.f,1.f);
                    else if(tw.param=="left") gx+=diff;
                    else if(tw.param=="top") gy+=diff;
                }
                if (alpha<=0 || g.w<=0 || g.h<=0) continue;
                const auto p0=transform.Point(gx,gy), p1=transform.Point(gx+g.w,gy);
                const auto p2=transform.Point(gx,gy+g.h), p3=transform.Point(gx+g.w,gy+g.h);
                auto& vertices=run_for(g.tex);
                vertices.insert(vertices.end(),{p0.first,p0.second,g.u0,g.v0,alpha,
                    p1.first,p1.second,g.u1,g.v0,alpha, p2.first,p2.second,g.u0,g.v1,alpha,
                    p2.first,p2.second,g.u0,g.v1,alpha, p1.first,p1.second,g.u1,g.v0,alpha,
                    p3.first,p3.second,g.u1,g.v1,alpha});
            }
            for (size_t ri = 0; ri < used_runs; ++ri) {
                const auto& kv = draw_glyph_runs_[ri];
                if (kv.second.empty()) continue;
                glBindTexture(GL_TEXTURE_2D, kv.first);
                glUniform1f(prog_.u_alpha,ea);
                quad_stream_.DrawPosUvOpacity(GL_TRIANGLES, kv.second.data(),
                                              kv.second.size() / 5,
                                              prog_.a_pos, prog_.a_uv, prog_.a_opacity);
            }
            return;
        }
        if (!l->mesh.empty() && l->mesh.size() % 4 == 0) {
            // Warped triangle list (E-mote mesh): transform every vertex and
            // draw with per-vertex uv. Scratch buffer is a member (T2-2).
            std::vector<float> &vertices = draw_mesh_vertices_;
            vertices.clear();
            vertices.reserve(l->mesh.size() / 4 * 5);
            for (size_t i = 0; i + 3 < l->mesh.size(); i += 4) {
                const auto p = transform.Point(l->mesh[i], l->mesh[i + 1]);
                vertices.insert(vertices.end(),
                                {p.first, p.second, l->mesh[i + 2], l->mesh[i + 3], 1.0f});
            }
            if (!vertices.empty()) {
                glUniform1f(prog_.u_alpha, ea);
                quad_stream_.DrawPosUvOpacity(GL_TRIANGLES, vertices.data(),
                                              vertices.size() / 5,
                                              prog_.a_pos, prog_.a_uv, prog_.a_opacity);
            }
            return;
        }
        glUniform1f(prog_.u_alpha, ea);
        const auto p0=transform.Point(0,0), p1=transform.Point(l->w,0);
        const auto p2=transform.Point(0,l->h), p3=transform.Point(l->w,l->h);
        // interleaved: x, y, u, v per vertex (triangle strip)
        float verts[16] = {
            p0.first,p0.second,l->u0,l->v0, p1.first,p1.second,l->u1,l->v0,
            p2.first,p2.second,l->u0,l->v1, p3.first,p3.second,l->u1,l->v1,
        };
        quad_stream_.DrawQuad(verts, prog_.a_pos, prog_.a_uv, prog_.a_opacity);
    };
    // Texture table for effect bindings: rebuilt only when a mutation bumped
    // the revision (or when a custom shader cross-samples a dirty YUV layer);
    // the vector keeps its capacity so steady state is allocation-free (T2-2).
    auto is_yuv_referenced_by_custom_shader = [&](const std::string &target_id) {
        for (const auto &el : layers_) {
            if (el.effect.shader.empty() || el.effect.parameters.empty()) continue;
            for (const auto &kv : el.effect.parameters) {
                if (kv.first == "shader" || kv.first == "layermode" ||
                    kv.first == "intermediate_render" ||
                    kv.first == "intermediate_render_mask")
                    continue;
                if (kv.second == target_id) return true;
            }
        }
        return false;
    };
    if (draw_textures_rev_ == revision_) {
        for (const auto &l : layers_) {
            if (l.yuv_active && (l.yuv_rgba_dirty || !l.yuv_rgba_tex) &&
                is_yuv_referenced_by_custom_shader(l.id)) {
                draw_textures_rev_ = ~0ull;
                break;
            }
        }
    }
    if (draw_textures_rev_ != revision_) {
        draw_textures_.clear();
        for (auto &l : layers_) {
            if (!l.texture) continue;
            uint32_t bound_tex = l.texture;
            if (l.yuv_active && is_yuv_referenced_by_custom_shader(l.id)) {
                if (const uint32_t resolved = ResolveYuvLayerRgba(l))
                    bound_tex = resolved;
            }
            draw_textures_.emplace_back(l.id, bound_tex);
        }
        draw_textures_rev_ = revision_;
    }
    const std::vector<std::pair<std::string, uint32_t>> &textures = draw_textures_;
    std::function<void(size_t,size_t,size_t,uint32_t,int,int,bool,float)> draw_range;
    draw_range=[&](size_t first,size_t last,size_t depth,uint32_t target,int target_w,int target_h,bool top_down,float inherited) {
        for(size_t i=first;i<last;) {
            const auto* l=sorted[i];
            if (LayerTraceEnabled() && l->id.find("bg.10.0") != std::string::npos)
                Log(kLogInfo, "layer-trace: draw " + l->id + " xy=" + std::to_string(l->x) + "," +
                                  std::to_string(l->y) + " wh=" + std::to_string(l->w) + "x" +
                                  std::to_string(l->h) + " tex=" + std::to_string(l->tex_w) + "x" +
                                  std::to_string(l->tex_h) + " alpha=" + std::to_string(l->alpha) +
                                  " uv=" + std::to_string(l->u0) + "," + std::to_string(l->v0) + "-" +
                                  std::to_string(l->u1) + "," + std::to_string(l->v1));
            const auto transform=EffectiveTransform(*l);
            if(!transform.visible || transform.alpha<=0){++i;continue;}
            size_t next=i+1;
            static const bool skip_effects = [] {
                const char *v = std::getenv("ARTC_NO_EFFECTS");
                return v && *v == '1';
            }();
            if(l->effect.Active() && !skip_effects) {
                while(next<last && IsStrictDescendant(l->id,sorted[next]->id))++next;
                // Effect targets follow the enclosing FBO's actual dimensions
                // (including depth >= 1 nested effect groups under supersampling).
                const int parent_w = target_w;
                const int parent_h = target_h;
                const auto intermediate =
                    shaders_.Begin(depth, parent_w, parent_h, target, top_down, l->effect);
                if(intermediate) {
                    if (EffectTraceEnabled()) {
                        GLint vp[4] = {0,0,0,0}; glGetIntegerv(GL_VIEWPORT, vp);
                        Log(kLogInfo, "effect-trace: after-begin depth=" + std::to_string(depth) +
                                          " target=" + std::to_string(intermediate) + " vp=" +
                                          std::to_string(vp[2]) + "x" + std::to_string(vp[3]) +
                                          " parent=" + std::to_string(parent_w) + "x" + std::to_string(parent_h));
                    }
                    draw_leaf(l,transform,transform.alpha,true);
                    draw_range(i+1,next,depth+1,intermediate,parent_w,parent_h,true,transform.alpha);
                    LayerCoverage coverage;
                    const float det=transform.a*transform.d-transform.b*transform.c;
                    if(std::isfinite(det) && std::abs(det)>1e-8f) {
                        const float inverse[]={transform.d/det,-transform.b/det,0,-transform.c/det,transform.a/det,0,
                            (transform.c*transform.ty-transform.d*transform.tx)/det,
                            (transform.b*transform.tx-transform.a*transform.ty)/det,1};
                        std::copy_n(inverse,9,coverage.inverse);
                        if(l->effect.intermediate!=0)if(auto clip=l->effect.parameters.find("clip");clip!=l->effect.parameters.end()) {
                            auto* r=coverage.rect;
                            coverage.clip=std::sscanf(clip->second.c_str(),"%f,%f,%f,%f",r,r+1,r+2,r+3)==4 &&
                                std::all_of(r,r+4,[](float v){return std::isfinite(v);}) && r[2]>=0 && r[3]>=0;
                        }
                        if(auto mask=masks_.find(l->effect.mask);mask!=masks_.end()) {
                            coverage.mask=mask->second.texture;coverage.mask_width=mask->second.width;coverage.mask_height=mask->second.height;
                        }
                        // E-mote stencil composite: the stage mask is sampled
                        // in stage space (identity inverse), independent of the
                        // layer's own transform.
                        if(l->effect.stage_mask) {
                            coverage.mask=l->effect.stage_mask;
                            coverage.mask_width=stage_w_;coverage.mask_height=stage_h_;
                            coverage.mask_alpha=true;
                            const float identity[]={1,0,0,0,1,0,0,0,1};
                            std::copy_n(identity,9,coverage.inverse);
                            coverage.clip=false;
                        }
                    }
                    glBindFramebuffer(GL_FRAMEBUFFER, target);
                    glViewport(0, 0, parent_w, parent_h);
                    shaders_.End(depth, l->effect, target, top_down, transform.alpha / inherited,
                                 textures, coverage, parent_w, parent_h, stage_w_, stage_h_,
                                 static_cast<float>(now_ms_ * 0.001));
                    i=next;continue;
                }
            }
            draw_leaf(l,transform,inherited,top_down);++i;
        }
    };
    {
        if (DrawTraceEnabled()) {
            GLint vp[4];
            glGetIntegerv(GL_VIEWPORT, vp);
            Log(kLogInfo, "draw-trace: viewport=" + std::to_string(vp[0]) + "," +
                              std::to_string(vp[1]) + " " + std::to_string(vp[2]) + "x" +
                              std::to_string(vp[3]) + " fbo=" + std::to_string(fbo_w) + "x" +
                              std::to_string(fbo_h));
        }
        // The layer table is read-only for the whole pass: memoize ancestors.
        const TransformCache transforms(*this);
        draw_range(0,sorted.size(),0,scene_fbo_,fbo_w,fbo_h,false,1);
    }
    // Device-side draw ground truth: every 300 frames dump what actually
    // rendered (drawn/total + first samples with effective rects) so layout
    // bugs are observable from logcat alone.
    static int diag_frames = 0;
    if (++diag_frames % 300 == 1) {
        int drawn = 0, ghost = 0;
        std::string sample;
        for (const Layer *l : sorted) {
            float dx, dy, da; bool dv;
            EffectiveRect(*l, &dx, &dy, &da, &dv);
            if (!dv) continue;
            if (!l->texture && l->glyphs.empty()) { ++ghost; continue; }
            ++drawn;
            if (drawn <= 16)
                sample += " " + l->id + "(" + std::to_string((int)dx) + "," +
                          std::to_string((int)dy) + " " +
                          std::to_string((int)l->w) + "x" +
                          std::to_string((int)l->h) + " z" +
                          std::to_string(l->z) + ")";
        }
        Log(kLogInfo, "draw[" + std::to_string(diag_frames) + "]: drawn=" +
                          std::to_string(drawn) + " ghost=" +
                          std::to_string(ghost) + "/" +
                          std::to_string(sorted.size()) + sample);
    }
    glDisable(GL_BLEND);
    // Fade the previous scene out on top of the new state. The "from"
    // texture is captured once in BeginTransition (pbuffer still holds
    // the last Present). Copying the full stage every Draw was a GPU
    // sync we do not need for idle frames.
    DrawTransitionOverlay();
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    return true;
}

void Compositor::CommitScene() {
    trans_active_ = false;
    trans_start_ms_ = 0;
    trans_time_ms_ = 0;
    RenderSceneFbo();
}

void Compositor::Draw() {
    if (!RenderSceneFbo()) return;
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        // Target framebuffer (e.g. an unattached macOS NSOpenGLView default FBO
        // during cold-start) is not complete yet; scene_fbo_ is already up to
        // date, so skip the screen blit cleanly to avoid GL_INVALID_FRAMEBUFFER_OPERATION.
        return;
    }
    glDisable(GL_BLEND);
    glUseProgram(prog_.program);
    glUniform2f(prog_.u_screen, (float)stage_w_, (float)stage_h_);
    glUniform1i(prog_.u_tex, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, scene_tex_);
    glUniform1f(prog_.u_top_down, 0);
    glUniform1f(prog_.u_alpha, 1);
    const float w = float(stage_w_), h = float(stage_h_);
    const float screen[16] = {0,0,0,1, w,0,1,1, 0,h,0,0, w,h,1,0};
    quad_stream_.DrawQuad(screen, prog_.a_pos, prog_.a_uv, prog_.a_opacity);
    // [flip]: the composed frame is now the presentation candidate
    if (present_cb_) present_cb_();
}

void Compositor::Init(int stage_w, int stage_h) {
    stage_w_ = stage_w;
    stage_h_ = stage_h;
    InitGl();
}

void Compositor::ReleaseStageMaskGl() {
    for (auto &entry : stage_masks_) {
        if (entry.second.fbo) glDeleteFramebuffers(1, &entry.second.fbo);
        if (entry.second.texture) glDeleteTextures(1, &entry.second.texture);
    }
    stage_masks_.clear();
}

// E-mote stencil composite: draw the named mask layers' alpha into the
// stage-sized texture for `key`. Mask sources are ordinary part layers (their
// texture and effective transform are already in the compositor), so this is a
// second pass over them; the result is sampled in stage space by masked
// layers. Distinct keys keep distinct masks alive until the next render.
uint32_t Compositor::RenderStageMask(int key, const std::vector<std::string> &ids) {
    return RenderStageMask("#" + std::to_string(key), ids);
}

void Compositor::ReleaseStageMask(const std::string &key) {
    if (!gl_ready_) return;
    auto it = stage_masks_.find(key);
    if (it == stage_masks_.end()) return;
    if (it->second.fbo) glDeleteFramebuffers(1, &it->second.fbo);
    if (it->second.texture) glDeleteTextures(1, &it->second.texture);
    stage_masks_.erase(it);
}

void Compositor::ReleaseStageMasks(const std::string &prefix) {
    if (!gl_ready_) return;
    for (auto it = stage_masks_.begin(); it != stage_masks_.end();) {
        if (it->first.compare(0, prefix.size(), prefix) != 0) { ++it; continue; }
        if (it->second.fbo) glDeleteFramebuffers(1, &it->second.fbo);
        if (it->second.texture) glDeleteTextures(1, &it->second.texture);
        it = stage_masks_.erase(it);
    }
}

uint32_t Compositor::RenderStageMask(const std::string &key, const std::vector<std::string> &ids) {
    if (!gl_ready_ || ids.empty()) return 0;
    StageMaskTarget &target = stage_masks_[key];
    if (!target.fbo) {
        glGenTextures(1, &target.texture);
        glBindTexture(GL_TEXTURE_2D, target.texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, stage_w_, stage_h_, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &target.fbo);
    }
    GLint previous = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
    // Stage-mask rendering happens outside Compositor::Draw (from
    // EmoteScene::Render, in the frame loop before compositing), and the
    // surface viewport is owned by the Renderer — only set on Init/SetStage/
    // Resize. Leaving it at the stage size here would make the next Draw latch
    // and restore it, presenting the stage 1:1 at the origin instead of the
    // centred letterbox. Save/restore it like the framebuffer binding.
    GLint previous_viewport[4];
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           target.texture, 0);
    glViewport(0, 0, stage_w_, stage_h_);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog_.program);
    glUniform2f(prog_.u_screen, float(stage_w_), float(stage_h_));
    // Coverage samples top-down stage UVs, just like effect intermediates:
    // stage y=0 must occupy texture v=0 (the FBO's lower row).
    glUniform1f(prog_.u_top_down, 1);
    glUniform1i(prog_.u_tex, 0);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_BLEND);
    // Premultiplied over-compositing accumulates overlapping mask shapes into
    // one coverage (the reference host draws every mask command).
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    bool any = false;
    for (const auto &id : ids) {
        const uint32_t found = FindLayer(id);
        const Layer *layer = found == kNoLayer ? nullptr : &layers_[found];
        if (!layer || !layer->texture) continue;
        const auto transform = EffectiveTransform(*layer);
        if (!transform.visible || transform.alpha <= 0) continue;
        const bool use_yuv = layer->yuv_active && yuv_prog_.program &&
                             layer->yuv_tex_y && layer->yuv_tex_u && layer->yuv_tex_v;
        const int a_pos = use_yuv ? yuv_prog_.a_pos : prog_.a_pos;
        const int a_uv = use_yuv ? yuv_prog_.a_uv : prog_.a_uv;
        const int a_opacity = use_yuv ? yuv_prog_.a_opacity : prog_.a_opacity;
        if (use_yuv) {
            BindYuvDrawState(*layer, 1.0f, true);
        } else {
            glUseProgram(prog_.program);
            glUniform2f(prog_.u_screen, float(stage_w_), float(stage_h_));
            glUniform1f(prog_.u_top_down, 1);
            glUniform1i(prog_.u_tex, 0);
            glActiveTexture(GL_TEXTURE0);
            glUniform1f(prog_.u_alpha, 1);
            glBindTexture(GL_TEXTURE_2D, layer->texture);
        }
        if (!layer->mesh.empty() && layer->mesh.size() % 4 == 0) {
            // Match the leaf pass's warped xyuv triangle list, including its
            // explicit UVs (not the quad UV bounds). Render raw source alpha:
            // evaluating source effects here could sample this very target.
            const size_t count = layer->mesh.size() / 4;
            if (count > size_t(std::numeric_limits<GLsizei>::max()) ||
                !std::all_of(layer->mesh.begin(), layer->mesh.end(),
                             [](float v) { return std::isfinite(v); })) continue;
            auto &vertices = draw_mesh_vertices_;
            vertices.clear();
            vertices.reserve(layer->mesh.size());
            for (size_t i = 0; i < layer->mesh.size(); i += 4) {
                const auto p = transform.Point(layer->mesh[i], layer->mesh[i + 1]);
                if (!std::isfinite(p.first) || !std::isfinite(p.second)) {
                    vertices.clear();
                    break;
                }
                vertices.insert(vertices.end(),
                                {p.first, p.second, layer->mesh[i + 2], layer->mesh[i + 3]});
            }
            if (vertices.empty()) continue;
            quad_stream_.DrawPosUv(GL_TRIANGLES, vertices.data(), count, a_pos, a_uv, a_opacity);
            any = true;
            continue;
        }
        const auto p0 = transform.Point(0, 0), p1 = transform.Point(layer->w, 0);
        const auto p2 = transform.Point(0, layer->h), p3 = transform.Point(layer->w, layer->h);
        float verts[16] = {
            p0.first, p0.second, layer->u0, layer->v0,
            p1.first, p1.second, layer->u1, layer->v0,
            p2.first, p2.second, layer->u0, layer->v1,
            p3.first, p3.second, layer->u1, layer->v1,
        };
        quad_stream_.DrawQuad(verts, a_pos, a_uv, a_opacity);
        any = true;
    }
    glDisable(GL_BLEND);
    glBindFramebuffer(GL_FRAMEBUFFER, previous);
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2],
               previous_viewport[3]);
    return any ? target.texture : 0;
}

bool Compositor::LoadSolidImage(const std::string &id, int w, int h, uint32_t argb) {
    ++revision_;
    if (w < 1 || h < 1) return false;
    uint32_t tex = 0;
    if (gl_ready_) {
        std::vector<uint8_t> px(size_t(w) * size_t(h) * 4);
        const uint8_t a = (argb >> 24) & 0xFF, r = (argb >> 16) & 0xFF,
                      g = (argb >> 8) & 0xFF, b = argb & 0xFF;
        for (size_t i = 0; i < px.size(); i += 4) {
            px[i] = r; px[i + 1] = g; px[i + 2] = b; px[i + 3] = a;
        }
        tex = CreateTexture(px.data(), w, h);
    }
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        ReleaseLayerTexture(l);
        l.texture = tex;
        l.tex_w = w; l.tex_h = h;
        l.content_x = l.content_y = 0;
        l.w = (float)w; l.h = (float)h;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        l.source_file.clear();
        l.alpha_grid.clear(); l.alpha_grid_w = l.alpha_grid_h = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        return true;
    }
    Layer nc;
    nc.id = id;
    nc.texture = tex;
    nc.tex_w = w; nc.tex_h = h;
    nc.w = (float)w; nc.h = (float)h;
    PushLayer(std::move(nc));
    return true;
}

void Compositor::DeleteLayerExact(const std::string &id) {
    text_rules_.erase(id);
    for (auto it = layers_.begin(); it != layers_.end(); ++it) {
        if (it->id != id) continue;
        ReleaseLayerTexture(*it);
        InvalidateLayerIndex();
        layers_.erase(it);
        ++revision_;
        return;
    }
}

#else // host stubs — no GL; keep layer math (rects / z / hit-test) functional
      // so `artc drive` can trace and click real UI without a GPU.

#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(STBI_NO_SIMD) && !defined(STBI_NEON)
#define STBI_NEON
#endif
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"

void Compositor::SetImageCacheBudgetBytes(size_t budget_bytes) {
    image_cache_budget_bytes_ = budget_bytes;
}
bool Compositor::SupportsYuvUpload() const { return false; }
bool Compositor::SetYuvPixels(const std::string&, const VideoDecoder::Yuv420pFrameView&) {
    return false;
}

bool Compositor::InitGl() { return false; }
// A non-zero fake handle keeps Layer::texture a valid "has pixels" flag for
// HitLayer/DumpRects; no GL object is created on the host.
constexpr uint32_t kHostTexture = 0xFFFFFFFFu;

bool Compositor::LoadImageMasked(const std::string &id, const std::string &file,
                                 const std::string &mask_file) {
    ++revision_;
    if (!packs_) return false;
    static const char *exts[] = {"", ".png", ".jpg", ".jpeg"};
    std::vector<uint8_t> base_bytes, mask_bytes;
    auto read_image = [&](const std::string &name, std::vector<uint8_t> &out) {
        for (const char *e : exts)
            if (packs_->Read(name + e, out) ||
                ReadSaveFile(SavePath(save_directory_, name + e), out))
                return true;
        return false;
    };
    if (!read_image(file, base_bytes)) {
        Log(kLogWarn, "lyc: image not found: " + file);
        return false;
    }
    if (!read_image(mask_file, mask_bytes)) {
        Log(kLogError, "lyc: mask not found: " + mask_file);
        return false;
    }
    int bw = 0, bh = 0, bc = 0, mw = 0, mh = 0, mc = 0;
    uint8_t *base = stbi_load_from_memory(base_bytes.data(), (int)base_bytes.size(),
                                          &bw, &bh, &bc, 4);
    uint8_t *mask = stbi_load_from_memory(mask_bytes.data(), (int)mask_bytes.size(),
                                          &mw, &mh, &mc, 4);
    if (!base || !mask || mw < 1 || mh < 1) {
        if (base) stbi_image_free(base);
        if (mask) stbi_image_free(mask);
        Log(kLogError, "lyc: cannot decode mask for: " + file);
        return false;
    }
    for (int y = 0; y < bh; ++y) {
        const int my = std::min(mh - 1, (int)((int64_t)y * mh / bh));
        for (int x = 0; x < bw; ++x) {
            const int mx = std::min(mw - 1, (int)((int64_t)x * mw / bw));
            uint8_t &a = base[((size_t)y * bw + x) * 4 + 3];
            a = (uint8_t)((a * mask[((size_t)my * mw + mx) * 4 + 3]) / 255);
        }
    }
    stbi_image_free(mask);
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        l.texture = kHostTexture;
        l.tex_w = bw; l.tex_h = bh;
        l.content_x = l.content_y = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        l.w = (float)bw; l.h = (float)bh;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        l.source_file = file;
        BuildAlphaGrid(l, base, bw, bh);
        stbi_image_free(base);
        return true;
    }
    Layer l;
    l.id = id;
    l.texture = kHostTexture;
    l.tex_w = bw; l.tex_h = bh;
    l.w = (float)bw; l.h = (float)bh;
    l.source_file = file;
    BuildAlphaGrid(l, base, bw, bh);
    stbi_image_free(base);
    PushLayer(std::move(l));
    return true;
}

bool Compositor::LoadSolidImage(const std::string &id, int w, int h, uint32_t) {
    if (w < 1 || h < 1) return false;
    ++revision_;
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        l.yuv_active = false;
        l.texture = kHostTexture;
        l.tex_w = w; l.tex_h = h;
        l.content_x = l.content_y = 0;
        l.w = (float)w; l.h = (float)h;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        l.source_file.clear();
        l.alpha_grid.clear(); l.alpha_grid_w = l.alpha_grid_h = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        return true;
    }
    Layer nc;
    nc.id = id;
    nc.texture = kHostTexture;
    nc.tex_w = w; nc.tex_h = h;
    nc.w = (float)w; nc.h = (float)h;
    PushLayer(std::move(nc));
    return true;
}

void Compositor::DeleteLayerExact(const std::string &id) {
    text_rules_.erase(id);
    for (auto it = layers_.begin(); it != layers_.end(); ++it) {
        if (it->id != id) continue;
        InvalidateLayerIndex();
        layers_.erase(it);
        ++revision_;
        return;
    }
}

bool Compositor::SetPixels(const std::string& id, const uint8_t* rgba, int width, int height) {
    if(!rgba || width<=0 || height<=0 || width>8192 || height>8192) return false;
    SetProps(id,{});
    if(const uint32_t found=FindLayer(id);found!=kNoLayer) {
        auto& l=layers_[found];
        if(!l.texture || l.w==l.tex_w) l.w=width;
        if(!l.texture || l.h==l.tex_h) l.h=height;
        l.yuv_active=false;
        l.texture=kHostTexture; l.tex_w=width; l.tex_h=height;
        l.source_file.clear();
        l.alpha_grid.clear(); l.alpha_grid_w=l.alpha_grid_h=0;
        l.glyphs.clear(); l.text.clear(); l.content_x=l.content_y=0;
        l.u0=l.v0=0; l.u1=l.v1=1;
        return true;
    }
    return false;
}
uint32_t Compositor::CreateTexture(const uint8_t *, int, int) { return 0; }
bool Compositor::LoadImage(const std::string &id, const std::string &file) {
    ++revision_;
    if (!packs_) return false;
    static const char *kExtensions[] = {"", ".png", ".jpg", ".jpeg"};
    std::vector<uint8_t> bytes;
    std::string resolved;
    for (const char *ext : kExtensions) {
        resolved = file + ext;
        if (packs_->Read(resolved, bytes) ||
            ReadSaveFile(SavePath(save_directory_, resolved), bytes))
            break;
    }
    if (bytes.empty()) {
        Log(kLogWarn, "lyc: image not found: " + file);
        return false;
    }
    int w = 0, h = 0, channels = 0;
    uint8_t *pixels = stbi_load_from_memory(bytes.data(), (int)bytes.size(),
                                            &w, &h, &channels, 4);
    if (!pixels) {
        Log(kLogWarn, "lyc: decode failed: " + file);
        return false;
    }
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        l.source_file = file;
        l.texture = kHostTexture;
        l.tex_w = w; l.tex_h = h;
        l.content_x = l.content_y = 0;
        l.glyphs.clear(); l.text.clear();
        l.pending_clip.clear();
        l.w = (float)w; l.h = (float)h;
        l.u0 = l.v0 = 0; l.u1 = l.v1 = 1;
        BuildAlphaGrid(l, pixels, w, h);
        stbi_image_free(pixels);
        return true;
    }
    Layer l;
    l.id = id;
    l.source_file = file;
    l.texture = kHostTexture;
    l.tex_w = w; l.tex_h = h;
    l.w = (float)w; l.h = (float)h;
    l.z = 0;
    BuildAlphaGrid(l, pixels, w, h);
    stbi_image_free(pixels);
    PushLayer(std::move(l));
    return true;
}
void Compositor::DeleteLayer(const std::string &id) {
    ++revision_;
    // group delete: an id names the whole subtree (artemis groups layers as
    // "500.d.1.0", "500.z.*", ...; scripts delete the parent "500" only).
    const std::string prefix = id + ".";
    for (auto it = text_rules_.begin(); it != text_rules_.end();) {
        if (it->first == id || it->first.compare(0, prefix.size(), prefix) == 0)
            it = text_rules_.erase(it);
        else
            ++it;
    }
    for (auto it = layers_.begin(); it != layers_.end();) {
        if (it->id == id ||
            it->id.compare(0, prefix.size(), prefix) == 0) {
            InvalidateLayerIndex();
            it = layers_.erase(it);
        } else {
            ++it;
        }
    }
}
void Compositor::ClearFontCache() {
    font_cache_.clear();
    font_info_ = nullptr;
    font_path_.clear();
    font_ready_ = false;
}
const Compositor::CachedFont *Compositor::LoadFontCached(const std::string &file) {
    if (file.empty()) return nullptr;
    if (auto it = font_cache_.find(file); it != font_cache_.end()) return &it->second;
    CachedFont entry;
    entry.generation = next_font_generation_++;
    return &font_cache_.emplace(file, std::move(entry)).first->second;
}
bool Compositor::LoadFont(const std::string &file) {
    Log(kLogInfo, "font (host, no raster): " + file);
    if (const CachedFont *cf = LoadFontCached(file))
        font_generation_ = cf->generation;
    font_path_ = file;
    font_ready_ = true;
    return true;
}
bool Compositor::SetText(const std::string &id, const std::string &text,
                         float size, uint32_t color, float wrapWidth,
                         const std::map<std::string, std::string>& style,
                         const std::vector<TextRuby>& ruby) {
    return SetText(id, text, size, color, wrapWidth, style, ruby, {});
}
bool Compositor::SetText(const std::string &id, const std::string &text,
                         float size, uint32_t color, float wrapWidth,
                         const std::map<std::string, std::string>& style,
                         const std::vector<TextRuby>& ruby,
                         const std::vector<TextSpan>& spans) {
    (void)spans;
    ++revision_;
    if (text.empty()) {
        const auto &ix = IdIndex();
        for (uint32_t f = FindLayer(id); f != kNoLayer; f = ix.next_same[f]) {
            auto &l = layers_[f];
            l.glyphs.clear(); l.text.clear();
            l.text_size = 0; l.text_color = 0; l.text_wrap_width = 0;
            l.text_style.clear(); l.text_ruby.clear();
            l.text_pen_x = l.text_pen_y = 0;
            l.texture = 0;
            l.tex_w = l.tex_h = 0;
            l.w = l.h = 0;
        }
        return true;
    }
    size = std::clamp(size, 1.0f, 256.0f);
    const auto number = [&](const char* name, float fallback) {
        const auto it = style.find(name);
        return it == style.end() ? fallback : static_cast<float>(std::atof(it->second.c_str()));
    };
    const auto save_style = [&](Layer& layer) {
        layer.text = text;
        layer.text_size = size;
        layer.text_color = color;
        layer.text_wrap_width = wrapWidth;
        layer.text_style = style;
        layer.text_ruby = ruby;
    };
    // fake-texture message layer: width ~ proportional to glyph count
    const int tw = std::max(1, static_cast<int>(size * text.size()));
    const int th = std::max(1, static_cast<int>(size * 1.5f));
    if (const uint32_t found = FindLayer(id); found != kNoLayer) {
        auto &l = layers_[found];
        l.texture = kHostTexture;
        l.tex_w = tw; l.tex_h = th;
        l.w = (float)tw; l.h = (float)th;
        l.content_x = number("left", 0);
        l.content_y = number("top", 0);
        l.text_pen_x = (float)tw; l.text_pen_y = 0;
        save_style(l);
        Log(kLogInfo, "SetText: replaced " + id + " " + std::to_string(tw) + "x" +
                          std::to_string(th) + " '" + text.substr(0, 24) + "'");
        return true;
    }
    Layer l;
    l.id = id;
    l.texture = kHostTexture;
    l.tex_w = tw; l.tex_h = th;
    l.w = (float)tw; l.h = (float)th;
    l.content_x = number("left", 0);
    l.content_y = number("top", 0);
    l.text_pen_x = (float)tw; l.text_pen_y = 0;
    save_style(l);
    l.x = 40.0f;
    l.y = (float)stage_h_ - (float)th - 60.0f;
    l.z = 100;
    PushLayer(std::move(l));
    Log(kLogInfo, "SetText: " + id + " " + std::to_string(tw) + "x" +
                      std::to_string(th) + " '" + text.substr(0, 24) + "'");
    return true;
}
void Compositor::Shutdown() { InvalidateLayerIndex(); layers_.clear(); ClearFontCache(); present_cb_ = nullptr; }
void Compositor::ResetScene() {
    ++revision_;
    InvalidateLayerIndex();
    layers_.clear();
    tweens_.clear();
    finished_tweens_.clear();
    tween_set_.clear();
    collecting_tweens_ = false;
    anime_.clear();
    text_rules_.clear();
    trans_active_ = false;
    trans_start_ms_ = 0;
    trans_time_ms_ = 0;
}
void Compositor::ReleaseGl() { ResetScene(); shader_diag_logged_.clear(); gl_ready_ = false; }
uint32_t Compositor::LoadAuxTexture(const std::string &) { return 0; }
void Compositor::ReleaseAuxTexturesGl() { aux_textures_.clear(); }
bool Compositor::RenderSceneFbo() { return false; }
void Compositor::CommitScene() { trans_active_ = false; trans_start_ms_ = 0; trans_time_ms_ = 0; }
uint32_t Compositor::RenderStageMask(const std::string &, const std::vector<std::string> &) { return 0; }
uint32_t Compositor::RenderStageMask(int, const std::vector<std::string> &) { return 0; }
void Compositor::ReleaseStageMask(const std::string &) {}
void Compositor::ReleaseStageMasks(const std::string &) {}
void Compositor::CaptureFrame() {}
bool Compositor::Snapshot(SnapshotImage&) const {return false;}
bool Compositor::SnapshotLayer(const std::string&, SnapshotImage&) const {return false;}
void Compositor::DrawTransitionOverlay() {}
bool Compositor::BeginTransition(double now_ms, int time_ms, const std::vector<uint8_t> &,
                                 int, int, int) {
    if (time_ms <= 0) return false;
    trans_start_ms_ = now_ms; trans_time_ms_ = time_ms; trans_active_ = true; ++revision_;
    return true;
}
void Compositor::Draw() {}
void Compositor::FlushPendingDecodes() {}
void Compositor::DumpLayers(const char*) const {}
void Compositor::Init(int stage_w, int stage_h) {
    stage_w_ = stage_w;
    stage_h_ = stage_h;
}

#endif

namespace {
bool CheckpointError(std::string& error, const std::string& message) {
    error = message;
    return false;
}

std::string CheckpointFloat(float value) {
    return std::to_string(value);
}

bool CheckpointNumber(const std::string& value) {
    if (value.empty()) return false;
    char *end = nullptr;
    const double number = std::strtod(value.c_str(), &end);
    return end == value.c_str() + value.size() && std::isfinite(number);
}

bool CheckpointResource(PackManager* packs, const std::string& save_directory,
                        const std::string& file) {
    if (file.empty() || !packs) return false;
    for (const char* ext : {"", ".png", ".jpg", ".jpeg"}) {
        const std::string candidate = file + ext;
        std::vector<uint8_t> bytes;
        if (packs->Read(candidate, bytes) || ReadSaveFile(SavePath(save_directory, candidate), bytes)) {
            return !bytes.empty();
        }
    }
    return false;
}

bool CheckpointInteger(const std::string& value, int minimum, int maximum) {
    if (!CheckpointNumber(value)) return false;
    const double number = std::strtod(value.c_str(), nullptr);
    return number == std::floor(number) && number >= minimum && number <= maximum;
}

bool CheckpointBool(const std::string& value) {
    return value == "0" || value == "1";
}

bool CheckpointFloat32(const std::string& value) {
    if (!CheckpointNumber(value)) return false;
    try {
        return std::isfinite(std::stof(value));
    } catch (const std::exception&) {
        return false;
    }
}

bool CheckpointUint32(const std::string& value) {
    if (!CheckpointNumber(value)) return false;
    const double number = std::strtod(value.c_str(), nullptr);
    return number >= 0 && number <= UINT32_MAX && std::floor(number) == number;
}

bool CheckpointAttrs(const SavedCommand& command, std::string& error) {
    for (const auto& attr : command.attrs) {
        if ((attr.first == "left" || attr.first == "top" || attr.first == "w" ||
             attr.first == "h" || attr.first == "width" || attr.first == "height" ||
             attr.first == "alpha" || attr.first == "size" || attr.first == "color" ||
             attr.first == "xscale" || attr.first == "yscale" || attr.first == "zoom" ||
             attr.first == "rotate" || attr.first == "anchorx" || attr.first == "anchory" ||
             attr.first == "from" || attr.first == "to" || attr.first == "time" ||
             attr.first == "delay" || attr.first == "ease" || attr.first == "repeat" ||
             attr.first == "yoyo" || attr.first == "elapsed" || attr.first == "started" ||
             attr.first == "from_current" || attr.first == "loop" || attr.first == "z") &&
            !CheckpointNumber(attr.second)) {
            return CheckpointError(error, "invalid numeric scene attribute: " + attr.first);
        }
        if ((attr.first == "left" || attr.first == "top" || attr.first == "w" ||
             attr.first == "h" || attr.first == "width" || attr.first == "height" ||
             attr.first == "size" || attr.first == "xscale" || attr.first == "yscale" ||
             attr.first == "rotate" || attr.first == "anchorx" || attr.first == "anchory" ||
             attr.first == "from" || attr.first == "to") &&
            !CheckpointFloat32(attr.second)) {
            return CheckpointError(error, "scene float is out of range: " + attr.first);
        }
        if (attr.first == "color" && !CheckpointUint32(attr.second)) {
            return CheckpointError(error, "scene color is out of range");
        }
    }
    return true;
}
} // namespace

bool Compositor::CaptureScene(std::vector<SavedCommand>& output, std::string& error) const {
    error.clear();
    if (collecting_tweens_) {
        return CheckpointError(error, "uncommitted tween set is unsupported");
    }
    std::vector<SavedCommand> next;
    for (const auto& layer : layers_) {
        if (!layer.mesh.empty() || layer.effect.stage_mask != 0 ||
            layer.effect.emote_tree || !layer.effect.emote_owner.empty()) {
            return CheckpointError(error, "mesh or E-mote scene state is unsupported");
        }
        if (layer.video_companion) continue;  // full-screen video layout helper
        if (!layer.video_file.empty() && layer.source_file.empty() && layer.text.empty()) {
            // Decoded [video] layers have no file-backed image of their own:
            // re-issue the tag so the restored scene restarts the clip.
            next.push_back({"video", {{"id", layer.id},
                                      {"file", layer.video_file},
                                      {"loop", layer.video_loop ? "1" : "0"}}});
        } else if (layer.texture && layer.source_file.empty() && layer.text.empty()) {
            return CheckpointError(error, "pixel-only scene layer is unsupported: id=" + layer.id +
                                          " tex=" + std::to_string(layer.tex_w) + "x" +
                                          std::to_string(layer.tex_h));
        }
        if (!layer.source_file.empty()) {
            next.push_back({"lyc", {{"id", layer.id}, {"file", layer.source_file}}});
        }

        SavedCommand props{"lyprop", layer.effect.parameters};
        auto& attrs = props.attrs;
        attrs["id"] = layer.id;
        attrs["left"] = CheckpointFloat(layer.x);
        attrs["top"] = CheckpointFloat(layer.y);
        attrs["w"] = CheckpointFloat(layer.w);
        attrs["h"] = CheckpointFloat(layer.h);
        attrs["alpha"] = std::to_string(static_cast<int>(std::lround(layer.alpha * 255)));
        attrs["visible"] = layer.visible ? "1" : "0";
        attrs["z"] = std::to_string(layer.z);
        attrs["anchorx"] = CheckpointFloat(layer.ax);
        attrs["anchory"] = CheckpointFloat(layer.ay);
        attrs["xscale"] = CheckpointFloat(layer.sx * 100);
        attrs["yscale"] = CheckpointFloat(layer.sy * 100);
        attrs["rotate"] = CheckpointFloat(layer.rotate);
        attrs["reversex"] = layer.reverse_x ? "1" : "0";
        attrs["reversey"] = layer.reverse_y ? "1" : "0";
        if (layer.affine) {
            return CheckpointError(error, "custom affine scene state is unsupported");
        }
        if (layer.draggable) attrs["draggable"] = "1";
        if (layer.has_dragarea) {
            attrs["dragarea"] = CheckpointFloat(layer.drag_l) + "," + CheckpointFloat(layer.drag_t) +
                                "," + CheckpointFloat(layer.drag_r) + "," + CheckpointFloat(layer.drag_b);
        }
        if (layer.tex_w > 0 && layer.tex_h > 0 &&
            (layer.u0 != 0 || layer.v0 != 0 || layer.u1 != 1 || layer.v1 != 1)) {
            attrs["clip"] = std::to_string(static_cast<int>(std::lround(layer.u0 * layer.tex_w))) + "," +
                            std::to_string(static_cast<int>(std::lround(layer.v0 * layer.tex_h))) + "," +
                            std::to_string(static_cast<int>(std::lround((layer.u1-layer.u0) * layer.tex_w))) + "," +
                            std::to_string(static_cast<int>(std::lround((layer.v1-layer.v0) * layer.tex_h)));
        }
        next.push_back(std::move(props));
        if (layer.message_overlay) next.push_back({"chgmsg", {{"id", layer.id}, {"layered", "0"}}});
        if (!layer.text.empty()) {
            if (font_path_.empty()) return CheckpointError(error, "text layer has no font source");
            SavedCommand font{"font", layer.text_style};
            font.attrs["id"] = layer.id;
            font.attrs["face"] = font_path_;
            font.attrs["size"] = CheckpointFloat(layer.text_size);
            font.attrs["color"] = std::to_string(layer.text_color);
            next.push_back(std::move(font));
            next.push_back({"print", {{"id", layer.id}, {"data", layer.text},
                                      {"width", CheckpointFloat(layer.text_wrap_width)}}});
        }
    }
    for (const auto& tw : tweens_) {
        // A pending tween whose clock never resolved (infinite delay, inf
        // start) cannot be replayed faithfully; writing it would also poison
        // the checkpoint with a non-finite attribute.
        const double elapsed = now_ms_ - tw.start_ms;
        if (!std::isfinite(elapsed) || !std::isfinite(tw.from) || !std::isfinite(tw.to) ||
            !std::isfinite(tw.time_ms) || !std::isfinite(tw.delay_ms)) {
            Log(kLogWarn, "checkpoint: skipping tween with non-finite timing: " + tw.id);
            continue;
        }
        next.push_back({"lytween", {
            {"id", tw.id}, {"param", tw.param},
            {"from", CheckpointFloat(tw.from)}, {"to", CheckpointFloat(tw.to)},
            {"time", std::to_string(tw.time_ms)}, {"delay", std::to_string(tw.delay_ms)},
            {"ease", std::to_string(tw.ease)}, {"repeat", std::to_string(tw.repeat)},
            {"yoyo", tw.yoyo ? "1" : "0"},
            {"elapsed", std::to_string(elapsed)},
            {"started", tw.started ? "1" : "0"},
            {"from_current", tw.from_current ? "1" : "0"}
        }});
    }
    for (const auto& entry : anime_) {
        const auto& id = entry.first;
        const auto& state = entry.second;
        for (size_t i = 0; i < state.frames.size(); ++i) {
            SavedCommand command{"anime", state.frames[i].props};
            auto& attrs = command.attrs;
            attrs["mode"] = i == 0 ? "init" : "add";
            attrs["id"] = id;
            attrs["file"] = state.frames[i].file;
            attrs["time"] = std::to_string(state.frames[i].time_ms);
            next.push_back(std::move(command));
        }
        next.push_back({"anime", {{"mode", "end"}, {"id", id}, {"file", ""},
            {"time", std::to_string(state.total_ms)}, {"loop", std::to_string(state.loop)},
            {"elapsed", std::to_string(now_ms_ - state.start_ms)}}});
    }
    output = std::move(next);
    return true;
}

bool Compositor::ValidateScene(const std::vector<SavedCommand>& scene, std::string& error) const {
    error.clear();
    std::map<std::string, std::pair<bool, bool>> anime_states;
    std::string text_font_id;
    for (const auto& command : scene) {
        if (!CheckpointAttrs(command, error)) return false;
        const auto id = command.attrs.find("id");
        if (id == command.attrs.end() || id->second.empty()) {
            return CheckpointError(error, "scene command has no layer id");
        }
        if (command.name == "lyc") {
            const auto file = command.attrs.find("file");
            if (file == command.attrs.end() ||
                !CheckpointResource(packs_, save_directory_, file->second)) {
                return CheckpointError(error, "scene image is missing");
            }
        } else if (command.name == "video") {
            const auto file = command.attrs.find("file");
            if (file == command.attrs.end() || file->second.empty() ||
                !CheckpointResource(packs_, save_directory_, file->second) ||
                command.attrs.count("loop") == 0 ||
                !CheckpointBool(command.attrs.at("loop"))) {
                return CheckpointError(error, "invalid video scene command");
            }
        } else if (command.name == "font") {
            const auto face = command.attrs.find("face");
            if (face == command.attrs.end() || command.attrs.count("size") == 0 ||
                command.attrs.count("color") == 0 ||
                !CheckpointResource(packs_, save_directory_, face->second)) {
                return CheckpointError(error, "scene font is incomplete or missing");
            }
            text_font_id = id->second;
        } else if (command.name == "print") {
            if (command.attrs.count("data") == 0 || command.attrs.count("width") == 0 ||
                text_font_id != id->second) {
                return CheckpointError(error, "invalid scene text command or missing font");
            }
        } else if (command.name == "lyprop") {
            const auto mask = command.attrs.find("intermediate_render_mask");
            if (mask != command.attrs.end() && !mask->second.empty() &&
                !CheckpointResource(packs_, save_directory_, mask->second)) {
                return CheckpointError(error, "scene mask is missing");
            }
        } else if (command.name == "lyevent") {
            if (command.attrs.count("type") == 0) {
                return CheckpointError(error, "scene event has no type");
            }
        } else if (command.name == "lytween") {
            static constexpr const char* required[] = {
                "param","from","to","time","delay","ease","repeat","yoyo",
                "elapsed","started","from_current"
            };
            for (const char* key : required) if (!command.attrs.count(key)) {
                return CheckpointError(error, "incomplete tween command");
            }
            Layer probe;
            float current = 0;
            if (!ReadParam(probe, command.attrs.at("param"), &current) ||
                std::strtod(command.attrs.at("time").c_str(), nullptr) < 0 ||
                std::strtod(command.attrs.at("delay").c_str(), nullptr) < 0 ||
                !CheckpointInteger(command.attrs.at("ease"), 0, 30) ||
                !CheckpointInteger(command.attrs.at("repeat"), -1, INT32_MAX) ||
                !CheckpointBool(command.attrs.at("yoyo")) ||
                !CheckpointBool(command.attrs.at("started")) ||
                !CheckpointBool(command.attrs.at("from_current"))) {
                return CheckpointError(error, "invalid tween command");
            }
        } else if (command.name == "anime") {
            const auto mode = command.attrs.find("mode");
            if (mode == command.attrs.end() ||
                (mode->second != "init" && mode->second != "add" && mode->second != "end") ||
                !command.attrs.count("time") ||
                !CheckpointInteger(command.attrs.at("time"), 0, INT32_MAX)) {
                return CheckpointError(error, "invalid anime command");
            }
            auto& state = anime_states[id->second];
            if ((mode->second == "init" && state.first) ||
                (mode->second == "add" && (!state.first || state.second)) ||
                (mode->second == "end" && (!state.first || state.second))) {
                return CheckpointError(error, "invalid anime sequence");
            }
            if (mode->second == "init") state.first = true;
            if (mode->second == "end") {
                state.second = true;
                if (!command.attrs.count("loop") || !command.attrs.count("elapsed") ||
                    !CheckpointInteger(command.attrs.at("loop"), -1, INT32_MAX)) {
                    return CheckpointError(error, "invalid anime timing");
                }
            }
            const auto file = command.attrs.find("file");
            if (file != command.attrs.end() && !file->second.empty() &&
                !CheckpointResource(packs_, save_directory_, file->second)) {
                return CheckpointError(error, "anime frame is missing");
            }
        } else if (command.name == "chgmsg") {
            if (command.attrs.count("layered") == 0) {
                return CheckpointError(error, "scene message command has no layered mode");
            }
        } else {
            return CheckpointError(error, "unsupported scene command: " + command.name);
        }
    }
    for (const auto& entry : anime_states) if (!entry.second.second) {
        return CheckpointError(error, "anime sequence has no end");
    }
    return true;
}

bool Compositor::RestoreScene(const std::vector<SavedCommand>& scene, std::string& error) {
    if (!ValidateScene(scene, error)) return false;
    if (gl_ready_) {
        ResetScene();
    } else {
        const int width = stage_w_, height = stage_h_;
        ReleaseGl();
        Init(width, height);
    }
    std::map<std::string, std::string> text_style;
    for (const auto& command : scene) {
        const std::string& id = command.attrs.at("id");
        if (command.name == "lyc") {
            if (!LoadImage(id, command.attrs.at("file"))) {
                return CheckpointError(error, "failed to restore scene image");
            }
        } else if (command.name == "video") {
            SetProps(id, {});
            SetVideoSource(id, command.attrs.at("file"), command.attrs.at("loop") == "1");
        } else if (command.name == "lyprop") {
            SetProps(id, command.attrs);
        } else if (command.name == "chgmsg") {
            SetMessageLayered(id, command.attrs.at("layered") != "0");
        } else if (command.name == "font") {
            if (!LoadFont(command.attrs.at("face"))) {
                return CheckpointError(error, "failed to restore scene font");
            }
            text_style = command.attrs;
        } else if (command.name == "print") {
            const float size = std::stof(text_style.at("size"));
            const uint32_t color = static_cast<uint32_t>(std::stod(text_style.at("color")));
            const float wrap = std::stof(command.attrs.at("width"));
            if (!SetText(id, command.attrs.at("data"), size, color, wrap, text_style)) {
                return CheckpointError(error, "failed to restore scene text");
            }
        }
    }
    for (const auto& command : scene) {
        const auto& attrs = command.attrs;
        const auto& id = attrs.at("id");
        if (command.name == "lytween") {
            Tween tw;
            tw.id = id;
            tw.param = attrs.at("param");
            tw.from = std::stof(attrs.at("from"));
            tw.to = std::stof(attrs.at("to"));
            tw.time_ms = std::stod(attrs.at("time"));
            tw.delay_ms = std::stod(attrs.at("delay"));
            tw.ease = std::stoi(attrs.at("ease"));
            tw.repeat = std::stoi(attrs.at("repeat"));
            tw.yoyo = attrs.at("yoyo") == "1";
            tw.start_ms = now_ms_ - std::stod(attrs.at("elapsed"));
            tw.started = attrs.at("started") == "1";
            tw.from_current = attrs.at("from_current") == "1";
            tweens_.push_back(std::move(tw));
        } else if (command.name == "anime") {
            const auto file = attrs.find("file");
            const std::string source = file == attrs.end() ? std::string() : file->second;
            const auto& mode = attrs.at("mode");
            if (mode == "end") anime_[id].loop = std::stoi(attrs.at("loop"));
            const double start = mode == "end"
                ? now_ms_ - std::stod(attrs.at("elapsed")) : now_ms_;
            SetAnimeFrame(id, mode, source, std::stoi(attrs.at("time")),
                          mode == "end" ? std::stoi(attrs.at("loop")) : 0,
                          attrs, start);
        }
    }
    AdvanceAnime(now_ms_, nullptr);
    InvalidateLayerIndex();
    ++revision_;
    return true;
}

} // namespace artc
