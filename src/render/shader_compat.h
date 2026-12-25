// shader_compat.h — token/lexer-based, scope-aware GLSL compatibility adapter.
//
// Adapts built-in and game-authored GLSL ES 1.00 sources to the active backend
// described by GlCaps without using regular expressions:
//   - Desktop GL 4.1 Core (macOS): upgrades to `#version 410 core` (or active
//     Core GLSL version), rewrites `attribute`/`varying` -> `in`/`out`,
//     `gl_FragColor` -> `layout(location = 0) out vec4 artc_frag_color`,
//     legacy `texture2D`/`texture2DLod`/etc. -> `texture`/`textureLod`, strips
//     `precision` statements and `lowp`/`mediump`/`highp` qualifiers, and
//     broadcasts scalar literals assigned to `vec2`/`vec3`/`vec4` within each
//     lexical scope.
//   - OpenGL ES 3.0 (Android/iOS ES3): upgrades to `#version 300 es`, keeps
//     precision qualifiers (injecting `precision highp float;` in fragment
//     shaders when absent), rewrites `attribute`/`varying`/`gl_FragColor`/
//     legacy texture calls, and performs scope-aware scalar-to-vector broadcast.
//   - OpenGL ES 2.0 (GLES2 fallback): returns source verbatim.
//   - Already-modern sources (`#version 410 core` on Core, `#version 300 es`
//     on ES3) pass through untouched.
#pragma once

#include "render/gl_caps.h"

#include <cctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace artc {

enum class ShaderStage {
    Auto,
    Vertex,
    Fragment,
};

namespace detail {

enum class GlslTokKind {
    Whitespace,
    Newline,
    LineComment,
    BlockComment,
    Preproc,
    Ident,
    Number,
    Punct,
    Other,
};

struct GlslToken {
    GlslTokKind kind = GlslTokKind::Other;
    std::string text;
};

enum class VecKind : int {
    None = 0,
    Vec2 = 2,
    Vec3 = 3,
    Vec4 = 4,
};

inline bool IsIdentStart(unsigned char c) {
    return std::isalpha(c) != 0 || c == '_';
}

inline bool IsIdentChar(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_';
}

inline bool IsTrivia(GlslTokKind k) {
    return k == GlslTokKind::Whitespace || k == GlslTokKind::Newline ||
           k == GlslTokKind::LineComment || k == GlslTokKind::BlockComment ||
           k == GlslTokKind::Preproc;
}

inline std::vector<GlslToken> TokenizeGlsl(const std::string &src) {
    std::vector<GlslToken> out;
    out.reserve(src.size() / 4 + 16);
    const size_t n = src.size();
    size_t i = 0;
    bool at_line_start = true;

    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(src[i]);

        if (c == '\n') {
            out.push_back({GlslTokKind::Newline, "\n"});
            ++i;
            at_line_start = true;
            continue;
        }

        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            const size_t start = i;
            while (i < n) {
                const unsigned char w = static_cast<unsigned char>(src[i]);
                if (w == ' ' || w == '\t' || w == '\r' || w == '\f' || w == '\v') ++i;
                else break;
            }
            out.push_back({GlslTokKind::Whitespace, src.substr(start, i - start)});
            continue;
        }

        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            const size_t start = i;
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            out.push_back({GlslTokKind::LineComment, src.substr(start, i - start)});
            at_line_start = false;
            continue;
        }

        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            const size_t start = i;
            bool had_nl = false;
            i += 2;
            while (i < n) {
                if (src[i] == '\n') had_nl = true;
                if (src[i] == '*' && i + 1 < n && src[i + 1] == '/') {
                    i += 2;
                    break;
                }
                ++i;
            }
            out.push_back({GlslTokKind::BlockComment, src.substr(start, i - start)});
            if (had_nl) at_line_start = false;
            continue;
        }

        if (at_line_start && c == '#') {
            const size_t start = i;
            ++i;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') {
                    i += 2;
                    continue;
                }
                if (src[i] == '\\' && i + 2 < n && src[i + 1] == '\r' && src[i + 2] == '\n') {
                    i += 3;
                    continue;
                }
                if (src[i] == '\n') break;
                ++i;
            }
            out.push_back({GlslTokKind::Preproc, src.substr(start, i - start)});
            at_line_start = false;
            continue;
        }

        at_line_start = false;

        if (IsIdentStart(c)) {
            const size_t start = i;
            ++i;
            while (i < n && IsIdentChar(static_cast<unsigned char>(src[i]))) ++i;
            out.push_back({GlslTokKind::Ident, src.substr(start, i - start)});
            continue;
        }

        if (std::isdigit(c) != 0 ||
            (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])) != 0)) {
            const size_t start = i;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(src[i])) != 0) ++i;
                if (i < n && (src[i] == 'u' || src[i] == 'U')) ++i;
            } else {
                while (i < n && std::isdigit(static_cast<unsigned char>(src[i])) != 0) ++i;
                if (i < n && src[i] == '.') {
                    ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(src[i])) != 0) ++i;
                }
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    size_t j = i + 1;
                    if (j < n && (src[j] == '+' || src[j] == '-')) ++j;
                    if (j < n && std::isdigit(static_cast<unsigned char>(src[j])) != 0) {
                        i = j;
                        while (i < n && std::isdigit(static_cast<unsigned char>(src[i])) != 0) ++i;
                    }
                }
                if (i < n && (src[i] == 'f' || src[i] == 'F' || src[i] == 'u' || src[i] == 'U')) {
                    ++i;
                }
            }
            out.push_back({GlslTokKind::Number, src.substr(start, i - start)});
            continue;
        }

        // Multi-character operators (3-char then 2-char).
        if (i + 2 < n) {
            if ((src[i] == '<' && src[i + 1] == '<' && src[i + 2] == '=') ||
                (src[i] == '>' && src[i + 1] == '>' && src[i + 2] == '=')) {
                out.push_back({GlslTokKind::Punct, src.substr(i, 3)});
                i += 3;
                continue;
            }
        }
        if (i + 1 < n) {
            const char a = src[i], b = src[i + 1];
            const bool two =
                (b == '=' && (a == '=' || a == '!' || a == '<' || a == '>' || a == '+' ||
                              a == '-' || a == '*' || a == '/' || a == '%' || a == '&' ||
                              a == '|' || a == '^')) ||
                (a == '<' && b == '<') || (a == '>' && b == '>') ||
                (a == '&' && b == '&') || (a == '|' && b == '|') ||
                (a == '+' && b == '+') || (a == '-' && b == '-');
            if (two) {
                out.push_back({GlslTokKind::Punct, src.substr(i, 2)});
                i += 2;
                continue;
            }
        }

        if (std::ispunct(c) != 0) {
            out.push_back({GlslTokKind::Punct, std::string(1, src[i])});
            ++i;
            continue;
        }

        out.push_back({GlslTokKind::Other, std::string(1, src[i])});
        ++i;
    }

    return out;
}

inline size_t NextCodeTok(const std::vector<GlslToken> &toks, size_t idx) {
    while (idx < toks.size() && IsTrivia(toks[idx].kind)) ++idx;
    return idx;
}

inline size_t PrevCodeTok(const std::vector<GlslToken> &toks, size_t idx) {
    while (idx > 0) {
        --idx;
        if (!IsTrivia(toks[idx].kind)) return idx;
    }
    return toks.size();
}

inline bool ParseDirectiveName(const std::string &line, std::string &name, size_t &after_name) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != '#') return false;
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t start = i;
    while (i < line.size() && IsIdentChar(static_cast<unsigned char>(line[i]))) ++i;
    if (i == start) return false;
    name = line.substr(start, i - start);
    after_name = i;
    return true;
}

inline bool ParseVersionDirective(const std::string &line, int &ver_out, std::string &profile_out) {
    std::string dir;
    size_t i = 0;
    if (!ParseDirectiveName(line, dir, i) || dir != "version") return false;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || !std::isdigit(static_cast<unsigned char>(line[i]))) return false;
    int ver = 0;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
        ver = ver * 10 + (line[i] - '0');
        ++i;
    }
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t pstart = i;
    while (i < line.size() && IsIdentChar(static_cast<unsigned char>(line[i]))) ++i;
    ver_out = ver;
    profile_out = line.substr(pstart, i - pstart);
    return true;
}

inline const char *LegacyTextureReplacement(const std::string &ident) {
    if (ident == "texture2D") return "texture";
    if (ident == "texture2DProj") return "textureProj";
    if (ident == "texture2DLod" || ident == "texture2DLodEXT") return "textureLod";
    if (ident == "texture2DProjLod" || ident == "texture2DProjLodEXT") return "textureProjLod";
    if (ident == "texture2DGradEXT") return "textureGrad";
    if (ident == "textureCube") return "texture";
    if (ident == "textureCubeLod" || ident == "textureCubeLodEXT") return "textureLod";
    return nullptr;
}

inline bool IsPrecisionQualifier(const std::string &s) {
    return s == "lowp" || s == "mediump" || s == "highp";
}

inline bool IsDeclQualifier(const std::string &s) {
    return s == "const" || s == "in" || s == "out" || s == "inout" ||
           s == "uniform" || s == "attribute" || s == "varying" ||
           s == "lowp" || s == "mediump" || s == "highp" ||
           s == "flat" || s == "smooth" || s == "noperspective" ||
           s == "centroid" || s == "invariant" || s == "patch" ||
           s == "sample" || s == "coherent" || s == "volatile" ||
           s == "restrict" || s == "readonly" || s == "writeonly" ||
           s == "buffer" || s == "shared";
}

inline bool IsBuiltinType(const std::string &s, VecKind &vk) {
    if (s == "vec2") { vk = VecKind::Vec2; return true; }
    if (s == "vec3") { vk = VecKind::Vec3; return true; }
    if (s == "vec4") { vk = VecKind::Vec4; return true; }
    vk = VecKind::None;
    if (s == "void" || s == "bool" || s == "int" || s == "uint" ||
        s == "float" || s == "double" ||
        s == "bvec2" || s == "bvec3" || s == "bvec4" ||
        s == "ivec2" || s == "ivec3" || s == "ivec4" ||
        s == "uvec2" || s == "uvec3" || s == "uvec4" ||
        s == "dvec2" || s == "dvec3" || s == "dvec4" ||
        s == "mat2" || s == "mat3" || s == "mat4" ||
        s == "mat2x2" || s == "mat2x3" || s == "mat2x4" ||
        s == "mat3x2" || s == "mat3x3" || s == "mat3x4" ||
        s == "mat4x2" || s == "mat4x3" || s == "mat4x4" ||
        s == "sampler2D" || s == "samplerCube" || s == "sampler3D" ||
        s == "sampler2DShadow" || s == "samplerCubeShadow" ||
        s == "sampler2DArray" || s == "sampler2DArrayShadow" ||
        s == "isampler2D" || s == "isampler3D" || s == "isamplerCube" ||
        s == "isampler2DArray" || s == "usampler2D" || s == "usampler3D" ||
        s == "usamplerCube" || s == "usampler2DArray") {
        return true;
    }
    return false;
}

inline bool IsTypeName(const std::string &s,
                       const std::unordered_set<std::string> &struct_types,
                       VecKind &vk) {
    if (IsBuiltinType(s, vk)) return true;
    if (struct_types.count(s) != 0) {
        vk = VecKind::None;
        return true;
    }
    return false;
}

inline bool IsControlKeyword(const std::string &s) {
    return s == "if" || s == "else" || s == "for" || s == "while" || s == "do" ||
           s == "switch" || s == "case" || s == "default" || s == "return" ||
           s == "break" || s == "continue" || s == "discard" || s == "struct" ||
           s == "precision";
}

inline std::string RewriteDefineBody(const std::string &line,
                                     bool modern_glsl,
                                     bool strip_precision,
                                     bool is_fragment,
                                     bool &uses_frag_color) {
    std::string dir;
    size_t i = 0;
    if (!ParseDirectiveName(line, dir, i) || dir != "define") return line;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || !IsIdentStart(static_cast<unsigned char>(line[i]))) return line;
    while (i < line.size() && IsIdentChar(static_cast<unsigned char>(line[i]))) ++i;
    // Function-like macro parameter list immediately follows the name with no space.
    if (i < line.size() && line[i] == '(') {
        int depth = 1;
        ++i;
        while (i < line.size() && depth > 0) {
            if (line[i] == '(') ++depth;
            else if (line[i] == ')') --depth;
            ++i;
        }
    }
    if (i >= line.size()) return line;

    const std::string prefix = line.substr(0, i);
    const std::string body = line.substr(i);
    const auto btoks = TokenizeGlsl(body);
    std::string out = prefix;
    out.reserve(line.size() + 16);

    for (size_t k = 0; k < btoks.size(); ++k) {
        const auto &t = btoks[k];
        if (t.kind == GlslTokKind::Ident) {
            if (strip_precision && IsPrecisionQualifier(t.text)) {
                if (k + 1 < btoks.size() && btoks[k + 1].kind == GlslTokKind::Whitespace) {
                    ++k;
                }
                continue;
            }
            if (modern_glsl) {
                if (is_fragment && t.text == "gl_FragColor") {
                    uses_frag_color = true;
                    out += "artc_frag_color";
                    continue;
                }
                if (const char *rep = LegacyTextureReplacement(t.text)) {
                    const size_t prev = PrevCodeTok(btoks, k);
                    const size_t next = NextCodeTok(btoks, k + 1);
                    const bool is_member = (prev < btoks.size() && btoks[prev].text == ".");
                    const bool is_call = (next < btoks.size() && btoks[next].text == "(");
                    if (!is_member && is_call) {
                        out += rep;
                        continue;
                    }
                }
            }
        }
        out += t.text;
    }
    return out;
}

inline bool ShouldCommentOutLegacyExtension(const std::string &line) {
    std::string dir;
    size_t i = 0;
    if (!ParseDirectiveName(line, dir, i) || dir != "extension") return false;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t start = i;
    while (i < line.size() && IsIdentChar(static_cast<unsigned char>(line[i]))) ++i;
    const std::string ext = line.substr(start, i - start);
    return ext == "GL_EXT_shader_texture_lod" || ext == "GL_OES_standard_derivatives";
}

inline ShaderStage InferStage(const std::vector<GlslToken> &toks) {
    for (const auto &t : toks) {
        if (t.kind == GlslTokKind::Ident) {
            if (t.text == "gl_Position" || t.text == "attribute" || t.text == "gl_VertexID") {
                return ShaderStage::Vertex;
            }
        }
    }
    return ShaderStage::Fragment;
}

inline size_t SkipBalanced(const std::vector<GlslToken> &toks, size_t open_idx,
                           const char *open_s, const char *close_s) {
    int depth = 1;
    size_t i = open_idx + 1;
    while (i < toks.size() && depth > 0) {
        if (!IsTrivia(toks[i].kind)) {
            if (toks[i].text == open_s) ++depth;
            else if (toks[i].text == close_s) --depth;
        }
        ++i;
    }
    return i; // one past matching close (or toks.size())
}

// Check whether tokens starting at `rhs_start` form a bare scalar numeric
// literal `[+-]? Number` terminated immediately by `;`, `,`, or `)`.
inline bool MatchBareScalarLiteral(const std::vector<GlslToken> &toks, size_t rhs_start,
                                   size_t &lit_first, size_t &lit_last) {
    size_t cur = NextCodeTok(toks, rhs_start);
    if (cur >= toks.size()) return false;
    size_t first = cur;
    if (toks[cur].kind == GlslTokKind::Punct &&
        (toks[cur].text == "-" || toks[cur].text == "+")) {
        cur = NextCodeTok(toks, cur + 1);
        if (cur >= toks.size()) return false;
    }
    if (toks[cur].kind != GlslTokKind::Number) return false;
    const size_t after = NextCodeTok(toks, cur + 1);
    if (after >= toks.size()) return false;
    if (toks[after].kind == GlslTokKind::Punct &&
        (toks[after].text == ";" || toks[after].text == "," || toks[after].text == ")")) {
        lit_first = first;
        lit_last = cur;
        return true;
    }
    return false;
}

inline VecKind LookupScope(const std::vector<std::unordered_map<std::string, VecKind>> &scopes,
                           const std::string &name) {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        const auto found = it->find(name);
        if (found != it->end()) return found->second;
    }
    return VecKind::None;
}

inline std::string TargetVersionLine(const GlCaps &caps) {
    if (caps.is_core_profile) {
        const int v = caps.glsl_version >= 150 ? caps.glsl_version : 410;
        return "#version " + std::to_string(v) + " core";
    }
    if (caps.is_es3) {
        return "#version 300 es";
    }
    return "#version 120";
}

} // namespace detail

inline std::string ShaderSourceForBackend(const std::string &source,
                                          const GlCaps &caps,
                                          ShaderStage stage = ShaderStage::Auto) {
    // GLES 2.0 / GLSL 100 fallback: preserve shader source verbatim.
    if (!caps.is_core_profile && !caps.is_es3 && caps.glsl_version == 100) {
        return source;
    }

    auto toks = detail::TokenizeGlsl(source);

    // Inspect any existing #version directive for fast pass-through of shaders
    // already authored/compiled for the active modern target.
    size_t version_idx = toks.size();
    int src_version = 0;
    std::string src_profile;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i].kind == detail::GlslTokKind::Preproc) {
            int v = 0;
            std::string prof;
            if (detail::ParseVersionDirective(toks[i].text, v, prof)) {
                version_idx = i;
                src_version = v;
                src_profile = prof;
                break;
            }
        }
    }

    if (version_idx < toks.size()) {
        if (caps.is_core_profile && src_version >= 150 && src_profile != "es") {
            return source;
        }
        if (caps.is_es3 && src_version >= 300 && src_profile == "es") {
            return source;
        }
    }

    const ShaderStage effective_stage =
        (stage == ShaderStage::Auto) ? detail::InferStage(toks) : stage;
    const bool is_vertex = (effective_stage == ShaderStage::Vertex);
    const bool is_fragment = !is_vertex;
    const bool modern_glsl = caps.UsesModernGlsl();
    const bool strip_precision = !caps.is_es3;

    // Track per-token text overrides and scalar-broadcast prefix/suffix wraps.
    std::vector<std::string> emitted(toks.size());
    for (size_t i = 0; i < toks.size(); ++i) emitted[i] = toks[i].text;
    std::vector<std::string> wrap_prefix(toks.size());
    std::vector<std::string> wrap_suffix(toks.size());

    bool uses_frag_color = false;
    bool has_float_precision = false;
    bool declares_artc_frag_color = false;
    size_t last_header_ext_idx = toks.size();

    // ---- Pass 1: Preprocessor, precision, storage qualifiers, gl_FragColor, legacy textures ----
    int brace_depth = 0;
    bool in_header_exts = true;
    for (size_t i = 0; i < toks.size(); ++i) {
        const auto &t = toks[i];

        if (t.kind == detail::GlslTokKind::Preproc) {
            if (i == version_idx) {
                emitted[i] = detail::TargetVersionLine(caps);
                continue;
            }
            std::string dir;
            size_t after_dir = 0;
            if (detail::ParseDirectiveName(t.text, dir, after_dir)) {
                if (dir == "extension") {
                    if (in_header_exts) last_header_ext_idx = i;
                    if (modern_glsl && detail::ShouldCommentOutLegacyExtension(t.text)) {
                        emitted[i] = "// " + t.text;
                    }
                    continue;
                }
                if (dir == "define") {
                    in_header_exts = false;
                    emitted[i] = detail::RewriteDefineBody(
                        t.text, modern_glsl, strip_precision, is_fragment, uses_frag_color);
                    continue;
                }
            }
            in_header_exts = false;
            continue;
        }

        if (detail::IsTrivia(t.kind)) continue;
        in_header_exts = false;

        if (t.kind == detail::GlslTokKind::Punct) {
            if (t.text == "{") ++brace_depth;
            else if (t.text == "}" && brace_depth > 0) --brace_depth;
            continue;
        }

        if (t.kind != detail::GlslTokKind::Ident) continue;

        // `precision <qual> <type>;`
        if (t.text == "precision") {
            const size_t q = detail::NextCodeTok(toks, i + 1);
            const size_t ty = (q < toks.size()) ? detail::NextCodeTok(toks, q + 1) : toks.size();
            const size_t semi = (ty < toks.size()) ? detail::NextCodeTok(toks, ty + 1) : toks.size();
            if (q < toks.size() && ty < toks.size() && semi < toks.size() &&
                detail::IsPrecisionQualifier(toks[q].text) && toks[semi].text == ";") {
                if (toks[ty].text == "float") has_float_precision = true;
                if (strip_precision) {
                    for (size_t k = i; k <= semi; ++k) emitted[k].clear();
                    i = semi;
                }
                continue;
            }
        }

        // Precision qualifiers on declarations/types.
        if (strip_precision && detail::IsPrecisionQualifier(t.text)) {
            emitted[i].clear();
            if (i + 1 < toks.size() && toks[i + 1].kind == detail::GlslTokKind::Whitespace) {
                emitted[i + 1].clear();
            }
            continue;
        }

        if (t.text == "artc_frag_color") {
            declares_artc_frag_color = true;
        }

        if (!modern_glsl) continue;

        // Storage qualifiers at file scope.
        if (brace_depth == 0) {
            if (t.text == "attribute" && is_vertex) {
                emitted[i] = "in";
                continue;
            }
            if (t.text == "varying") {
                emitted[i] = is_vertex ? "out" : "in";
                continue;
            }
        }

        if (is_fragment && t.text == "gl_FragColor") {
            uses_frag_color = true;
            emitted[i] = "artc_frag_color";
            continue;
        }

        if (const char *rep = detail::LegacyTextureReplacement(t.text)) {
            const size_t prev = detail::PrevCodeTok(toks, i);
            const size_t next = detail::NextCodeTok(toks, i + 1);
            const bool is_member = (prev < toks.size() && toks[prev].text == ".");
            const bool is_call = (next < toks.size() && toks[next].text == "(");
            if (!is_member && is_call) {
                emitted[i] = rep;
                continue;
            }
        }
    }

    // ---- Pass 2: Lexical scope tracking & scalar-to-vector assignment broadcast ----
    enum class BraceCtx { Block, Struct, InterfaceBlock };
    std::vector<std::unordered_map<std::string, detail::VecKind>> scopes(1);
    scopes[0]["gl_FragColor"] = detail::VecKind::Vec4;
    scopes[0]["gl_Position"] = detail::VecKind::Vec4;
    std::unordered_set<std::string> struct_types;
    std::vector<BraceCtx> brace_stack;
    std::unordered_map<std::string, detail::VecKind> pending_scope;
    bool has_pending_scope = false;
    BraceCtx next_brace_ctx = BraceCtx::Block;
    std::vector<size_t> single_stmt_scope_depths;
    bool stmt_start = true;
    int paren_depth = 0;

    auto wrap_vec = [&](size_t first, size_t last, detail::VecKind vk) {
        if (vk == detail::VecKind::None) return;
        wrap_prefix[first] += "vec" + std::to_string(static_cast<int>(vk)) + "(";
        wrap_suffix[last] += ")";
    };

    auto in_struct_body = [&]() -> bool {
        return !brace_stack.empty() && brace_stack.back() == BraceCtx::Struct;
    };

    auto parse_decl_at = [&](size_t start_idx, bool in_for_init, size_t &end_idx) -> bool {
        size_t cur = start_idx;
        bool saw_block_qual = false;
        while (cur < toks.size()) {
            if (toks[cur].kind == detail::GlslTokKind::Ident && toks[cur].text == "layout") {
                const size_t lp = detail::NextCodeTok(toks, cur + 1);
                if (lp < toks.size() && toks[lp].text == "(") {
                    cur = detail::NextCodeTok(toks, detail::SkipBalanced(toks, lp, "(", ")"));
                    continue;
                }
            }
            if (toks[cur].kind == detail::GlslTokKind::Ident &&
                detail::IsDeclQualifier(toks[cur].text)) {
                if (toks[cur].text == "uniform" || toks[cur].text == "in" ||
                    toks[cur].text == "out" || toks[cur].text == "buffer") {
                    saw_block_qual = true;
                }
                cur = detail::NextCodeTok(toks, cur + 1);
                continue;
            }
            break;
        }
        if (cur >= toks.size() || toks[cur].kind != detail::GlslTokKind::Ident) return false;

        // `struct Name { ... }`
        if (toks[cur].text == "struct") {
            size_t next = detail::NextCodeTok(toks, cur + 1);
            if (next < toks.size() && toks[next].kind == detail::GlslTokKind::Ident) {
                struct_types.insert(toks[next].text);
                next = detail::NextCodeTok(toks, next + 1);
            }
            if (next < toks.size() && toks[next].text == "{") {
                next_brace_ctx = BraceCtx::Struct;
                end_idx = next - 1; // let outer loop process `{`
                return true;
            }
            return false;
        }

        // Interface / uniform block: `uniform BlockName { ... } [inst];`
        if (saw_block_qual) {
            const size_t after = detail::NextCodeTok(toks, cur + 1);
            if (after < toks.size() && toks[after].text == "{") {
                const size_t after_close =
                    detail::NextCodeTok(toks, detail::SkipBalanced(toks, after, "{", "}"));
                const bool has_instance =
                    (after_close < toks.size() &&
                     toks[after_close].kind == detail::GlslTokKind::Ident);
                next_brace_ctx = has_instance ? BraceCtx::Struct : BraceCtx::InterfaceBlock;
                end_idx = after - 1;
                return true;
            }
        }

        detail::VecKind base_vk = detail::VecKind::None;
        if (!detail::IsTypeName(toks[cur].text, struct_types, base_vk)) return false;

        const size_t name_idx = detail::NextCodeTok(toks, cur + 1);
        if (name_idx >= toks.size() || toks[name_idx].kind != detail::GlslTokKind::Ident ||
            detail::IsControlKeyword(toks[name_idx].text)) {
            return false;
        }

        const size_t after_name = detail::NextCodeTok(toks, name_idx + 1);
        // Function declaration or definition: `Type funcName(params) { ... }` or `;`
        if (!in_for_init && after_name < toks.size() && toks[after_name].text == "(") {
            const size_t after_params =
                detail::SkipBalanced(toks, after_name, "(", ")");
            const size_t body_tok = detail::NextCodeTok(toks, after_params);
            if (body_tok < toks.size() && toks[body_tok].text == "{") {
                // Parse parameters into pending_scope.
                pending_scope.clear();
                size_t p = detail::NextCodeTok(toks, after_name + 1);
                while (p < after_params - 1) {
                    while (p < after_params - 1 && toks[p].kind == detail::GlslTokKind::Ident &&
                           detail::IsDeclQualifier(toks[p].text)) {
                        p = detail::NextCodeTok(toks, p + 1);
                    }
                    detail::VecKind pvk = detail::VecKind::None;
                    if (p < after_params - 1 && toks[p].kind == detail::GlslTokKind::Ident &&
                        detail::IsTypeName(toks[p].text, struct_types, pvk)) {
                        const size_t pn = detail::NextCodeTok(toks, p + 1);
                        if (pn < after_params - 1 && toks[pn].kind == detail::GlslTokKind::Ident) {
                            const size_t pa = detail::NextCodeTok(toks, pn + 1);
                            const bool is_arr = (pa < after_params - 1 && toks[pa].text == "[");
                            pending_scope[toks[pn].text] = is_arr ? detail::VecKind::None : pvk;
                        }
                    }
                    // Advance to next `,` at param-list depth.
                    int pd = 0;
                    while (p < after_params - 1) {
                        if (!detail::IsTrivia(toks[p].kind)) {
                            if (toks[p].text == "(" || toks[p].text == "[") ++pd;
                            else if (toks[p].text == ")" || toks[p].text == "]") --pd;
                            else if (toks[p].text == "," && pd == 0) {
                                p = detail::NextCodeTok(toks, p + 1);
                                break;
                            }
                        }
                        ++p;
                    }
                }
                has_pending_scope = true;
                next_brace_ctx = BraceCtx::Block;
            }
            end_idx = after_params - 1;
            return true;
        }

        // Variable declaration list: `Type a [= init], b[N] [= init];`
        size_t d = name_idx;
        while (d < toks.size()) {
            if (toks[d].kind != detail::GlslTokKind::Ident) break;
            const std::string &var_name = toks[d].text;
            size_t nxt = detail::NextCodeTok(toks, d + 1);
            bool is_array = false;
            while (nxt < toks.size() && toks[nxt].text == "[") {
                is_array = true;
                nxt = detail::NextCodeTok(toks, detail::SkipBalanced(toks, nxt, "[", "]"));
            }
            const detail::VecKind var_vk = is_array ? detail::VecKind::None : base_vk;
            if (!in_struct_body()) {
                scopes.back()[var_name] = var_vk;
            }
            if (nxt < toks.size() && toks[nxt].text == "=") {
                size_t lit_first = 0, lit_last = 0;
                if (var_vk != detail::VecKind::None &&
                    detail::MatchBareScalarLiteral(toks, nxt + 1, lit_first, lit_last)) {
                    wrap_vec(lit_first, lit_last, var_vk);
                }
                // Advance to top-level `,` or `;` of this declarator.
                int depth = 0;
                size_t s = nxt + 1;
                while (s < toks.size()) {
                    if (!detail::IsTrivia(toks[s].kind)) {
                        const auto &tx = toks[s].text;
                        if (tx == "(" || tx == "[" || tx == "{") ++depth;
                        else if (tx == ")" || tx == "]" || tx == "}") {
                            if (depth == 0) break;
                            --depth;
                        } else if ((tx == "," || tx == ";") && depth == 0) {
                            break;
                        }
                    }
                    ++s;
                }
                nxt = s;
            }
            if (nxt < toks.size() && toks[nxt].text == ",") {
                d = detail::NextCodeTok(toks, nxt + 1);
                continue;
            }
            end_idx = (nxt < toks.size() && toks[nxt].text == ";") ? nxt : (nxt > 0 ? nxt - 1 : nxt);
            return true;
        }
        return false;
    };

    for (size_t i = 0; i < toks.size(); ++i) {
        const auto &t = toks[i];
        if (detail::IsTrivia(t.kind)) continue;

        if (t.kind == detail::GlslTokKind::Punct) {
            if (t.text == "{") {
                brace_stack.push_back(next_brace_ctx);
                if (next_brace_ctx == BraceCtx::Block) {
                    if (has_pending_scope) {
                        scopes.push_back(std::move(pending_scope));
                        pending_scope.clear();
                        has_pending_scope = false;
                    } else {
                        scopes.emplace_back();
                    }
                }
                next_brace_ctx = BraceCtx::Block;
                stmt_start = true;
                continue;
            }
            if (t.text == "}") {
                BraceCtx closed = BraceCtx::Block;
                if (!brace_stack.empty()) {
                    closed = brace_stack.back();
                    brace_stack.pop_back();
                    if (closed == BraceCtx::Block && scopes.size() > 1) {
                        scopes.pop_back();
                    }
                }
                // Register trailing instance name after `struct S { ... } inst;`
                // or `uniform Block { ... } inst;`.
                if (closed == BraceCtx::Struct) {
                    const size_t inst = detail::NextCodeTok(toks, i + 1);
                    if (inst < toks.size() && toks[inst].kind == detail::GlslTokKind::Ident &&
                        !in_struct_body()) {
                        scopes.back()[toks[inst].text] = detail::VecKind::None;
                    }
                }
                while (!single_stmt_scope_depths.empty() &&
                       brace_stack.size() == single_stmt_scope_depths.back()) {
                    if (scopes.size() > 1) scopes.pop_back();
                    single_stmt_scope_depths.pop_back();
                }
                stmt_start = true;
                continue;
            }
            if (t.text == "(") {
                ++paren_depth;
                stmt_start = false;
                continue;
            }
            if (t.text == ")") {
                if (paren_depth > 0) --paren_depth;
                stmt_start = false;
                continue;
            }
            if (t.text == ";") {
                if (paren_depth == 0) {
                    while (!single_stmt_scope_depths.empty() &&
                           brace_stack.size() == single_stmt_scope_depths.back()) {
                        if (scopes.size() > 1) scopes.pop_back();
                        single_stmt_scope_depths.pop_back();
                    }
                    stmt_start = true;
                }
                continue;
            }
            if (t.text == ":") {
                stmt_start = true;
                continue;
            }
            stmt_start = false;
            continue;
        }

        if (t.kind != detail::GlslTokKind::Ident) {
            stmt_start = false;
            continue;
        }

        // `for (init; cond; step)` — scope any init declaration to the loop body.
        if (t.text == "for") {
            const size_t lp = detail::NextCodeTok(toks, i + 1);
            if (lp < toks.size() && toks[lp].text == "(") {
                const size_t after_for_hdr = detail::SkipBalanced(toks, lp, "(", ")");
                const size_t body = detail::NextCodeTok(toks, after_for_hdr);
                scopes.emplace_back();
                size_t init_first = detail::NextCodeTok(toks, lp + 1);
                size_t init_end = init_first;
                if (init_first < after_for_hdr && parse_decl_at(init_first, true, init_end)) {
                    // Check for scalar-to-vector assignments in cond/step too (rare).
                }
                auto for_vars = std::move(scopes.back());
                scopes.pop_back();
                if (!for_vars.empty()) {
                    if (body < toks.size() && toks[body].text == "{") {
                        pending_scope = std::move(for_vars);
                        has_pending_scope = true;
                        next_brace_ctx = BraceCtx::Block;
                    } else {
                        scopes.push_back(std::move(for_vars));
                        single_stmt_scope_depths.push_back(brace_stack.size());
                    }
                }
                i = after_for_hdr - 1;
                stmt_start = true;
                continue;
            }
        }

        if (t.text == "if" || t.text == "while" || t.text == "switch") {
            const size_t lp = detail::NextCodeTok(toks, i + 1);
            if (lp < toks.size() && toks[lp].text == "(") {
                i = detail::SkipBalanced(toks, lp, "(", ")") - 1;
                stmt_start = true;
                continue;
            }
        }

        if (t.text == "else" || t.text == "do") {
            stmt_start = true;
            continue;
        }

        // Try variable / function / struct / interface-block declaration at statement start.
        if (stmt_start && paren_depth == 0) {
            size_t decl_end = i;
            if (parse_decl_at(i, false, decl_end)) {
                i = decl_end;
                stmt_start = (i < toks.size() && toks[i].text == ";");
                continue;
            }
        }

        // Assignment expression: `<ident> = <bare scalar>;`
        if (!in_struct_body()) {
            const size_t prev = detail::PrevCodeTok(toks, i);
            const size_t next = detail::NextCodeTok(toks, i + 1);
            const bool is_member = (prev < toks.size() && toks[prev].text == ".");
            if (!is_member && next < toks.size() &&
                toks[next].kind == detail::GlslTokKind::Punct && toks[next].text == "=") {
                const detail::VecKind vk = detail::LookupScope(scopes, t.text);
                if (vk != detail::VecKind::None) {
                    size_t lit_first = 0, lit_last = 0;
                    if (detail::MatchBareScalarLiteral(toks, next + 1, lit_first, lit_last)) {
                        wrap_vec(lit_first, lit_last, vk);
                    }
                }
            }
        }

        stmt_start = false;
    }

    // ---- Pass 3: Assemble output with #version + fragment preamble ----
    std::string preamble;
    if (caps.is_es3 && is_fragment && !has_float_precision) {
        preamble += "precision highp float;\n";
    }
    if (modern_glsl && is_fragment && uses_frag_color && !declares_artc_frag_color) {
        if (caps.glsl_version >= 300) {
            preamble += "layout(location = 0) out vec4 artc_frag_color;\n";
        } else {
            preamble += "out vec4 artc_frag_color;\n";
        }
    }

    // Determine where to emit the injected preamble:
    // - After the last top-level `#extension` directive if one exists,
    // - Otherwise right after `#version` (or at top after synthesized `#version`).
    size_t preamble_after_idx = toks.size();
    if (last_header_ext_idx < toks.size()) {
        preamble_after_idx = last_header_ext_idx;
    } else if (version_idx < toks.size()) {
        preamble_after_idx = version_idx;
    }

    std::string out;
    out.reserve(source.size() + preamble.size() + 64);
    const bool need_synth_version = (version_idx == toks.size()) && modern_glsl;
    if (need_synth_version) {
        out += detail::TargetVersionLine(caps);
        out += '\n';
    }
    bool preamble_emitted = preamble.empty();
    if (!preamble_emitted && preamble_after_idx == toks.size()) {
        out += preamble;
        preamble_emitted = true;
    }

    for (size_t i = 0; i < toks.size(); ++i) {
        if (!wrap_prefix[i].empty()) out += wrap_prefix[i];
        out += emitted[i];
        if (!wrap_suffix[i].empty()) out += wrap_suffix[i];

        if (!preamble_emitted && i == preamble_after_idx) {
            // Ensure the preamble starts on its own line.
            if (i + 1 < toks.size() && toks[i + 1].kind == detail::GlslTokKind::Newline) {
                ++i;
                out += emitted[i];
            } else {
                out += '\n';
            }
            out += preamble;
            preamble_emitted = true;
        }
    }

    return out;
}

// Backward-compatible 1-argument entry point used by existing callers/tests.
inline std::string ShaderSourceForBackend(const std::string &source) {
#if defined(ARTC_USE_DESKTOP_GL)
    return ShaderSourceForBackend(source, GlCaps::DefaultForBuild(), ShaderStage::Auto);
#else
    return source;
#endif
}

} // namespace artc
