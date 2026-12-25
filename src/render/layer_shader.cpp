#include "render/layer_shader.h"
#include "render/hlsl_glsl.h"
#include "log/logger.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_set>

#if defined(__ANDROID__) && !defined(ARTC_HAS_GLES) && !defined(ARTC_HEADLESS)
#define ARTC_HAS_GLES 1
#endif

#if defined(ARTC_HAS_GLES)
#include "render/gles2_headers.h"
#include "render/shader_compat.h"
#endif

namespace artc {

void LayerEffect::Set(const std::map<std::string, std::string> &attrs) {
    for (const auto &v : attrs) {
        parameters[v.first] = v.second;
        if (v.first == "shader") shader = v.second;
        else if (v.first == "negative") negative = v.second != "0";
        else if (v.first == "grayscale")
            grayscale = std::clamp(std::strtof(v.second.c_str(), nullptr), 0.0f, 1.0f);
        else if (v.first == "colormultiply")
            multiply = std::strtoul(v.second.c_str(), nullptr, 0) & 0xffffff;
        else if (v.first == "layermode") blend = v.second.empty() ? "normal" : v.second;
        else if (v.first == "intermediate_render") intermediate = std::atoi(v.second.c_str());
        else if (v.first == "intermediate_render_mask") mask = v.second;
    }
}

size_t LayerShaders::SamplerDescHash::operator()(const SamplerDesc &d) const noexcept {
    size_t h = 1469598103934665603ULL;
    auto mix = [&](uint32_t v) {
        h ^= static_cast<size_t>(v);
        h *= 1099511628211ULL;
    };
    mix(static_cast<uint32_t>(d.filter));
    mix(static_cast<uint32_t>(d.min_filter));
    mix(static_cast<uint32_t>(d.mag_filter));
    mix(static_cast<uint32_t>(d.address_u));
    mix(static_cast<uint32_t>(d.address_v));
    mix(d.has_explicit_state ? 1u : 0u);
    for (int i = 0; i < 4; ++i) {
        const float f = (d.border_color[i] == 0.0f) ? 0.0f : d.border_color[i];
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        mix(bits);
    }
    return h;
}

void LayerShaders::SetGlCaps(const GlCaps &caps) {
    caps_ = caps;
    caps_initialized_ = true;
    caps_explicit_ = true;
    if (caps_.max_texture_units > 0) {
        max_texture_units_ = caps_.max_texture_units;
    }
}

void LayerShaders::SetAuxTextureResolver(AuxTextureResolver resolver) {
    aux_texture_resolver_ = std::move(resolver);
}

bool LayerShaders::EffectUsesBack(const LayerEffect &effect) const {
    if (effect.shader.empty()) return false;
    const auto it = programs_.find(effect.shader);
    if (it == programs_.end()) return false;
    return it->second.uses_back;
}

bool LayerShaders::HasBackSurfaceAllocated(size_t depth) const {
    if (depth >= groups_.size()) return false;
    const auto &g = groups_[depth];
    return g.back.fbo != 0 || g.back.texture != 0 || g.capture.texture != 0;
}

namespace {

bool IsIdentCharLocal(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_';
}

// Comment-aware identifier scan (zero std::regex) used as a lightweight
// pre-compile / headless detector for textureBack or GLSL output names.
bool ContainsIdentifierOutsideComments(const std::string &src, const char *ident) {
    const size_t id_len = std::strlen(ident);
    const size_t n = src.size();
    for (size_t i = 0; i < n; ) {
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            continue;
        }
        if (i + id_len <= n && src.compare(i, id_len, ident) == 0) {
            const bool prev_ok = (i == 0) || !IsIdentCharLocal(static_cast<unsigned char>(src[i - 1]));
            const bool next_ok =
                (i + id_len == n) || !IsIdentCharLocal(static_cast<unsigned char>(src[i + id_len]));
            if (prev_ok && next_ok) return true;
        }
        ++i;
    }
    return false;
}

} // namespace

#if defined(ARTC_HAS_GLES)
namespace {

const char *kDefaultVertex = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
uniform float artc_top_down;
varying vec2 resultCoord0;
varying vec2 resultCoord1;
void main() {
    gl_Position=vec4(a_pos.x,mix(-a_pos.y,a_pos.y,artc_top_down),0.0,1.0);
    resultCoord0=a_uv;resultCoord1=a_uv;
})";

const char *kCopyFs = R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D textureFore;
uniform float flip;
void main() {
    vec2 uv=resultCoord1;uv.y=mix(uv.y,1.0-uv.y,flip);
    vec4 c=texture2D(textureFore,uv);
    gl_FragColor=vec4(c.a>0.0?c.rgb/c.a:vec3(0.0),c.a);
})";

const char *kBuiltinFs = R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D textureFore;
uniform vec3 colorMultiply;
uniform float negative;
uniform float grayscale;
void main() {
    vec4 c=texture2D(textureFore,resultCoord1);
    c.rgb=mix(c.rgb,vec3(1.0)-c.rgb,negative);
    c.rgb=mix(c.rgb,vec3(dot(c.rgb,vec3(0.298912,0.586611,0.114478))),grayscale);
    gl_FragColor=vec4(c.rgb*colorMultiply,c.a);
})";

const char *kCoverageFragment = R"(
precision highp float;
varying vec2 resultCoord1;
uniform sampler2D artc_fore;
uniform sampler2D artc_mask;
uniform vec2 artc_stage;
uniform mat3 artc_inverse;
uniform vec4 artc_rect;
uniform vec2 artc_mask_size;
uniform float artc_clip;
uniform float artc_use_mask;
uniform float artc_mask_alpha;
void main() {
    vec2 local=(artc_inverse*vec3(resultCoord1*artc_stage,1.0)).xy;
    float alpha=1.0;
    if(artc_clip>0.5 && (local.x<artc_rect.x || local.y<artc_rect.y ||
       local.x>=artc_rect.x+artc_rect.z || local.y>=artc_rect.y+artc_rect.w))alpha=0.0;
    if(artc_use_mask>0.5) {
        vec2 uv=local/artc_mask_size;
        if(uv.x<0.0 || uv.y<0.0 || uv.x>=1.0 || uv.y>=1.0)alpha=0.0;
        else {vec4 m=texture2D(artc_mask,uv);alpha*=artc_mask_alpha>0.5?m.a:m.r*m.a;}
    }
    gl_FragColor=texture2D(artc_fore,resultCoord1)*alpha;
})";

bool EffectTraceEnabled() {
    static const bool enabled = std::getenv("ARTC_EFFECT_TRACE") != nullptr;
    return enabled;
}

void ParseNumbers(const std::string &s, std::vector<float> &out) {
    out.clear();
    const char *p = s.c_str();
    auto is_sep = [](unsigned char c) { return c == ',' || std::isspace(c); };
    while (*p && is_sep(static_cast<unsigned char>(*p))) ++p;
    while (*p) {
        char *end = nullptr;
        const float f = std::strtof(p, &end);
        if (end == p || !std::isfinite(f) || out.size() >= 256) {
            out.clear();
            return;
        }
        if (*end && !is_sep(static_cast<unsigned char>(*end))) {
            out.clear();
            return;
        }
        out.push_back(f);
        p = end;
        while (*p && is_sep(static_cast<unsigned char>(*p))) ++p;
    }
}

void SetUniform1f(int loc, float value) {
    if (loc >= 0) glUniform1f(loc, value);
}

void SetUniform1i(int loc, int value) {
    if (loc >= 0) glUniform1i(loc, value);
}

int ParseLeadingGlslVersion(const std::string &src) {
    size_t pos = 0;
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        const std::string line =
            src.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i;
        if (i < line.size() && line[i] == '#') {
            ++i;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (line.compare(i, 7, "version") == 0) {
                i += 7;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                int v = 0;
                while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
                    v = v * 10 + (line[i] - '0');
                    ++i;
                }
                return v;
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return 0;
}

// Find insertion point right after any leading `#version` and `#extension`
// directives so injected `#define main artc_game_main` stays valid GLSL.
size_t FindWrapperInsertPos(const std::string &src) {
    size_t pos = 0;
    size_t insert_at = 0;
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        const size_t next_pos = (eol == std::string::npos) ? src.size() : (eol + 1);
        const std::string line = src.substr(pos, next_pos - pos);
        size_t i = 0;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) ++i;
        if (i == line.size()) {
            pos = next_pos;
            continue;
        }
        if (line[i] == '#') {
            ++i;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (line.compare(i, 7, "version") == 0 || line.compare(i, 9, "extension") == 0) {
                insert_at = next_pos;
                pos = next_pos;
                continue;
            }
        }
        break;
    }
    return insert_at;
}

// Wrap a fragment shader's `main()` so the final pass clamps NaN/out-of-range
// values, multiplies group `artc_opacity` exactly once, and premultiplies RGB.
bool WrapFinalFragment(std::string &fragment, bool is_modern) {
    const size_t insert_at = FindWrapperInsertPos(fragment);
    if (is_modern) {
        std::string out_var;
        if (ContainsIdentifierOutsideComments(fragment, "artc_frag_color")) {
            out_var = "artc_frag_color";
        } else if (ContainsIdentifierOutsideComments(fragment, "gl_FragColor")) {
            out_var = "gl_FragColor";
        } else {
            // Externally transpiled GLSL 410/300 es shader with custom output var:
            // leave unwrapped rather than referencing an undeclared output name.
            return true;
        }
        if (insert_at > 0 && insert_at == fragment.size() && fragment.back() != '\n') {
            fragment.push_back('\n');
        }
        fragment.insert(insert_at, "#define main artc_game_main\n");
        fragment += "\n#undef main\nuniform float artc_opacity;\nvoid main(){\n"
                    "    artc_game_main();\n"
                    "    if(!(" + out_var + ".a>0.0)){" + out_var + "=vec4(0.0);}\n"
                    "    else{" + out_var + "=vec4(" + out_var + ".r>=0.0?min(" + out_var +
                    ".r,1.0):0.0," + out_var + ".g>=0.0?min(" + out_var + ".g,1.0):0.0," +
                    out_var + ".b>=0.0?min(" + out_var + ".b,1.0):0.0,min(" + out_var +
                    ".a,1.0));" + out_var + ".a*=artc_opacity;" + out_var + ".rgb*=" + out_var +
                    ".a;}\n}\n";
        return true;
    }

    if (fragment.rfind("#version", 0) == 0 && fragment.find('\n') == std::string::npos) {
        return false;
    }
    fragment.insert(insert_at, "#define main artc_game_main\n");
    fragment += "\n#undef main\nuniform lowp float artc_opacity;\n"
                "void main(){artc_game_main();"
                "if(!(gl_FragColor.a>0.0)){gl_FragColor=vec4(0.0);}"
                "else{gl_FragColor=vec4(gl_FragColor.r>=0.0?min(gl_FragColor.r,1.0):0.0,"
                "gl_FragColor.g>=0.0?min(gl_FragColor.g,1.0):0.0,"
                "gl_FragColor.b>=0.0?min(gl_FragColor.b,1.0):0.0,min(gl_FragColor.a,1.0));"
                "gl_FragColor.a*=artc_opacity;gl_FragColor.rgb*=gl_FragColor.a;}}\n";
    return true;
}

GLenum ToGlBlendFactor(BlendFactor f) {
    switch (f) {
    case BlendFactor::Zero: return GL_ZERO;
    case BlendFactor::One: return GL_ONE;
    case BlendFactor::SrcColor: return GL_SRC_COLOR;
    case BlendFactor::InvSrcColor: return GL_ONE_MINUS_SRC_COLOR;
    case BlendFactor::SrcAlpha: return GL_SRC_ALPHA;
    case BlendFactor::InvSrcAlpha: return GL_ONE_MINUS_SRC_ALPHA;
    case BlendFactor::DestAlpha: return GL_DST_ALPHA;
    case BlendFactor::InvDestAlpha: return GL_ONE_MINUS_DST_ALPHA;
    case BlendFactor::DestColor: return GL_DST_COLOR;
    case BlendFactor::InvDestColor: return GL_ONE_MINUS_DST_COLOR;
    }
    return GL_ONE;
}

GLenum ToGlBlendOp(BlendOp op) {
    switch (op) {
    case BlendOp::Add: return GL_FUNC_ADD;
    case BlendOp::Subtract: return GL_FUNC_SUBTRACT;
    case BlendOp::RevSubtract: return GL_FUNC_REVERSE_SUBTRACT;
#if ARTC_GL_HAS_CORE_FUNCS
    case BlendOp::Min: return GL_MIN;
    case BlendOp::Max: return GL_MAX;
#else
    case BlendOp::Min:
    case BlendOp::Max:
        return GL_FUNC_ADD;
#endif
    }
    return GL_FUNC_ADD;
}

void ApplyEffectBlend(const std::string &blend) {
    glEnable(GL_BLEND);
    if (blend == "add") {
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
    } else if (blend == "screen") {
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else if (blend == "multiply") {
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    } else if (blend == "subtract") {
        // E-mote native reverse-subtract: dst - premultiplied src.
        glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
    } else {
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
}

void ApplyPassBlendState(const PassBlendState &bs) {
    if (!bs.alpha_blend_enable) {
        glDisable(GL_BLEND);
        return;
    }
    glEnable(GL_BLEND);
    glBlendEquationSeparate(ToGlBlendOp(bs.blend_op), ToGlBlendOp(bs.blend_op_alpha));
    glBlendFuncSeparate(ToGlBlendFactor(bs.src_blend), ToGlBlendFactor(bs.dest_blend),
                        ToGlBlendFactor(bs.src_blend_alpha), ToGlBlendFactor(bs.dest_blend_alpha));
}

#if ARTC_GL_HAS_CORE_FUNCS
void WriteStd140Scalar(uint8_t *dst, ScalarType st, float val) {
    switch (st) {
    case ScalarType::Float: {
        std::memcpy(dst, &val, sizeof(float));
        break;
    }
    case ScalarType::Int: {
        const int32_t v = static_cast<int32_t>(
            std::clamp(static_cast<double>(val),
                       static_cast<double>(std::numeric_limits<int32_t>::min()),
                       static_cast<double>(std::numeric_limits<int32_t>::max())));
        std::memcpy(dst, &v, sizeof(int32_t));
        break;
    }
    case ScalarType::UInt: {
        const uint32_t v = static_cast<uint32_t>(
            std::clamp(static_cast<double>(val), 0.0,
                       static_cast<double>(std::numeric_limits<uint32_t>::max())));
        std::memcpy(dst, &v, sizeof(uint32_t));
        break;
    }
    case ScalarType::Bool: {
        const uint32_t v = (val != 0.0f) ? 1u : 0u;
        std::memcpy(dst, &v, sizeof(uint32_t));
        break;
    }
    }
}
#endif

} // namespace

void LayerShaders::EnsureCaps() {
    if (!caps_initialized_) {
        caps_ = GlCaps::Detect();
        caps_initialized_ = true;
    }
    if (max_texture_units_ <= 0) {
        GLint max_units = 0;
        glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_units);
        if (glGetError() == GL_NO_ERROR && max_units > 0) {
            max_texture_units_ = max_units;
        } else {
            max_texture_units_ = std::max(8, caps_.max_texture_units);
        }
    }
}

void LayerShaders::EnsureWhiteTexture() {
    if (white_) return;
    const uint8_t rgba[4] = {255, 255, 255, 255};
    glGenTextures(1, &white_);
    glBindTexture(GL_TEXTURE_2D, white_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

bool LayerShaders::EnsureGlHelpers() {
    EnsureCaps();
    if (!quad_stream_.Ready() && !quad_stream_.Init(caps_)) return false;
    if (!copy_.gl && !CompilePass(copy_, kDefaultVertex, kCopyFs, false, false, false, nullptr, nullptr)) {
        return false;
    }
    if (!builtin_.gl &&
        !CompilePass(builtin_, kDefaultVertex, kBuiltinFs, true, true, false, nullptr, nullptr)) {
        return false;
    }
    return true;
}

bool LayerShaders::CompilePass(CompiledPass &out, const std::string &vs_src,
                               const std::string &ps_src, bool wrap, bool is_builtin,
                               bool is_modern_ps, const EffectPassIR *pass_ir,
                               std::string *out_error) {
    EnsureCaps();
    std::string fragment = ps_src;
    const int src_ver = ParseLeadingGlslVersion(fragment);
    const bool modern = is_modern_ps || src_ver >= 300 ||
                        (pass_ir && pass_ir->target_glsl_version >= 300);

    if (wrap) {
        if (!WrapFinalFragment(fragment, modern)) {
            if (out_error) *out_error = "invalid #version header in fragment shader";
            return false;
        }
    }

    auto compile_stage = [&](GLenum type, const std::string &code, ShaderStage stage) -> GLuint {
        const std::string adapted = ShaderSourceForBackend(code, caps_, stage);
        const GLuint id = glCreateShader(type);
        const char *s = adapted.c_str();
        glShaderSource(id, 1, &s, nullptr);
        glCompileShader(id);
        GLint ok = 0;
        glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = {};
            glGetShaderInfoLog(id, sizeof(log), nullptr, log);
            const std::string msg =
                std::string(type == GL_VERTEX_SHADER ? "layer VS compile: " : "layer FS compile: ") +
                log;
            Log(kLogError, msg);
            if (out_error) *out_error = msg;
            glDeleteShader(id);
            return 0;
        }
        return id;
    };

    const GLuint vs = compile_stage(GL_VERTEX_SHADER, vs_src, ShaderStage::Vertex);
    const GLuint fs = compile_stage(GL_FRAGMENT_SHADER, fragment, ShaderStage::Fragment);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }

    const GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_uv");
    glBindAttribLocation(p, 2, "a_color");
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        const std::string msg = std::string("layer shader link: ") + log;
        Log(kLogError, msg);
        if (out_error) *out_error = msg;
        glDeleteProgram(p);
        return false;
    }

    out = CompiledPass{};
    out.gl = p;
    if (pass_ir) {
        out.vs_is_custom = pass_ir->vs_is_custom;
        out.uses_ubo = pass_ir->uses_ubo && caps_.has_ubo;
        out.uses_sv_position = pass_ir->uses_sv_position;
        out.num_mrt = std::max(1, pass_ir->num_mrt);
        out.blend = pass_ir->blend;
    }

    out.u_top_down = glGetUniformLocation(p, "artc_top_down");
    out.u_alpha = glGetUniformLocation(p, "alpha");
    out.u_opacity = glGetUniformLocation(p, "artc_opacity");
    out.u_color_multiply = glGetUniformLocation(p, "colorMultiply");
    out.u_negative = glGetUniformLocation(p, "negative");
    out.u_grayscale = glGetUniformLocation(p, "grayscale");
    out.u_flip = glGetUniformLocation(p, "flip");
    out.u_sv_pos_scale = glGetUniformLocation(p, "artc_sv_pos_scale");
    out.u_time = glGetUniformLocation(p, "time");
    out.u_resolution = glGetUniformLocation(p, "resolution");
    out.u_screen_size = glGetUniformLocation(p, "screenSize");
    out.u_tex_size = glGetUniformLocation(p, "texSize");
    out.u_texture_fore = glGetUniformLocation(p, "textureFore");
    out.u_artc_fore = glGetUniformLocation(p, "artc_fore");
    out.u_artc_mask = glGetUniformLocation(p, "artc_mask");
    out.u_artc_stage = glGetUniformLocation(p, "artc_stage");
    out.u_artc_inverse = glGetUniformLocation(p, "artc_inverse");
    out.u_artc_rect = glGetUniformLocation(p, "artc_rect");
    out.u_artc_mask_size = glGetUniformLocation(p, "artc_mask_size");
    out.u_artc_clip = glGetUniformLocation(p, "artc_clip");
    out.u_artc_use_mask = glGetUniformLocation(p, "artc_use_mask");
    out.u_artc_mask_alpha = glGetUniformLocation(p, "artc_mask_alpha");

    std::unordered_set<std::string> ir_handled_uniforms;

    if (pass_ir) {
        out.cbuffers.reserve(pass_ir->cbuffers.size());
        for (const auto &cb : pass_ir->cbuffers) {
            CompiledCBuffer ccb;
            ccb.binding = cb;
            if (out.uses_ubo) {
#if ARTC_GL_HAS_CORE_FUNCS
                const std::string &bname = cb.block_name.empty() ? cb.name : cb.block_name;
                const GLuint idx = glGetUniformBlockIndex(p, bname.c_str());
                ccb.block_index = idx;
                if (idx != GL_INVALID_INDEX) {
                    glUniformBlockBinding(p, idx, cb.binding_point);
                }
#endif
            } else {
                ccb.flat_locations.reserve(cb.members.size());
                for (const auto &m : cb.members) {
                    const std::string &uname = m.glsl_name.empty() ? m.name : m.glsl_name;
                    ccb.flat_locations.push_back(glGetUniformLocation(p, uname.c_str()));
                    ir_handled_uniforms.insert(uname);
                }
            }
            out.cbuffers.push_back(std::move(ccb));
        }

        out.ir_textures.reserve(pass_ir->textures.size());
        for (const auto &tb : pass_ir->textures) {
            const std::string &uname = tb.glsl_name.empty() ? tb.name : tb.glsl_name;
            CompiledTexture ct;
            ct.binding = tb;
            ct.location = glGetUniformLocation(p, uname.c_str());
            ir_handled_uniforms.insert(uname);
            out.ir_textures.push_back(std::move(ct));
        }
    }

    // Reflect remaining active loose uniforms (legacy GLSL 100, D3D9, or
    // non-cbuffer uniforms in DX11 shaders). UBO members return location -1
    // in glGetUniformLocation and are skipped automatically.
    if (wrap || pass_ir) {
        GLint count = 0;
        glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &count);
        out.uniforms.reserve(static_cast<size_t>(std::max(0, count)));
        for (int i = 0; i < count; ++i) {
            char name[256] = {};
            GLint length = 0;
            GLenum type = 0;
            glGetActiveUniform(p, i, sizeof(name), nullptr, &length, &type, name);
            std::string key = name;
            const auto bracket = key.find('[');
            if (bracket != std::string::npos) key.resize(bracket);
            const GLint location = glGetUniformLocation(p, name);
            if (location < 0) continue;
            if (ir_handled_uniforms.count(key) != 0) continue;

            const bool is_sampler = (type == GL_SAMPLER_2D
#if ARTC_GL_HAS_CORE_FUNCS
                                     || type == GL_INT_SAMPLER_2D || type == GL_UNSIGNED_INT_SAMPLER_2D
#endif
            );
            if (!is_sampler &&
                (key == "artc_top_down" || key == "artc_opacity" || key == "artc_sv_pos_scale" ||
                 key == "alpha" || key == "colorMultiply" ||
                 (is_builtin && (key == "negative" || key == "grayscale")))) {
                continue;
            }

            UniformInfo info;
            info.key = std::move(key);
            info.location = location;
            info.length = length;
            info.type = type;
            info.is_sampler = is_sampler;
            info.is_fore = (info.key == "textureFore");
            info.is_back = (info.key == "textureBack");
            info.is_mask = (info.key == "textureMask");
            if (info.is_sampler && length > 1 && !info.is_fore && !info.is_back) {
                info.array_keys.reserve(static_cast<size_t>(length));
                for (int n = 0; n < length; ++n) {
                    info.array_keys.push_back(info.key + "[" + std::to_string(n) + "]");
                }
            }
            if (type == GL_FLOAT_VEC2 || type == GL_INT_VEC2 || type == GL_BOOL_VEC2) info.width = 2;
            else if (type == GL_FLOAT_VEC3 || type == GL_INT_VEC3 || type == GL_BOOL_VEC3) info.width = 3;
            else if (type == GL_FLOAT_VEC4 || type == GL_INT_VEC4 || type == GL_BOOL_VEC4) info.width = 4;
            else if (type == GL_FLOAT_MAT2) info.width = 4;
            else if (type == GL_FLOAT_MAT3) info.width = 9;
            else if (type == GL_FLOAT_MAT4) info.width = 16;
            info.is_bool = (type == GL_BOOL || type == GL_BOOL_VEC2 ||
                            type == GL_BOOL_VEC3 || type == GL_BOOL_VEC4);
            info.is_int = (info.is_bool || type == GL_INT || type == GL_INT_VEC2 ||
                           type == GL_INT_VEC3 || type == GL_INT_VEC4);
            out.uniforms.push_back(std::move(info));
        }
    }
    return true;
}

void LayerShaders::DestroyEntryGl(ProgramEntry &entry) {
    for (auto &pass : entry.passes) {
        if (pass.gl) glDeleteProgram(pass.gl);
        pass.gl = 0;
    }
    entry.passes.clear();
    entry.gl_ready = false;
}

bool LayerShaders::CompileEntryGl(ProgramEntry &entry, std::string *out_error) {
    EnsureCaps();
    DestroyEntryGl(entry);

    if (entry.has_ir) {
        if (entry.compiled_glsl_version != 0 &&
            entry.compiled_glsl_version != caps_.glsl_version) {
            const std::string &src_for_ir =
                entry.preprocessed_source.empty() ? entry.source : entry.preprocessed_source;
            EffectProgramIR rebuilt;
            std::string ir_err;
            if (CompileHlslEffect(src_for_ir, caps_, {}, rebuilt, ir_err)) {
                entry.ir = std::move(rebuilt);
            }
        }
        if (entry.ir.passes.empty()) {
            if (out_error) *out_error = "shader IR contains no passes";
            return false;
        }
        const size_t n = entry.ir.passes.size();
        entry.passes.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const auto &pir = entry.ir.passes[i];
            const bool is_final = (i + 1 == n);
            const std::string &vs =
                (pir.vs_is_custom && !pir.vs_source.empty()) ? pir.vs_source : std::string(kDefaultVertex);
            const bool is_modern = pir.target_glsl_version >= 300;
            if (!CompilePass(entry.passes[i], vs, pir.ps_source, is_final, false, is_modern,
                             &pir, out_error)) {
                DestroyEntryGl(entry);
                return false;
            }
        }
        entry.uses_back = entry.ir.uses_back;
        entry.gl_ready = true;
        entry.compiled_glsl_version = caps_.glsl_version;
        return true;
    }

    // Raw GLSL single-pass path.
    const bool is_modern = ParseLeadingGlslVersion(entry.source) >= 300;
    CompiledPass pass;
    if (!CompilePass(pass, kDefaultVertex, entry.source, true, false, is_modern, nullptr, out_error)) {
        return false;
    }
    bool uses_back = false;
    for (const auto &u : pass.uniforms) {
        if (u.is_sampler && u.is_back) {
            uses_back = true;
            break;
        }
    }
    entry.uses_back = uses_back;
    entry.passes.push_back(std::move(pass));
    entry.gl_ready = true;
    entry.compiled_glsl_version = caps_.glsl_version;
    return true;
}

bool LayerShaders::Load(const std::string &id, const std::string &source) {
    return Load(id, source, IncludeResolver{}, nullptr, {});
}

bool LayerShaders::Load(const std::string &id, const std::string &source,
                        const IncludeResolver &include_resolver,
                        std::string *out_error,
                        const std::string &base_dir) {
    if (id.empty() || source.empty() || source.size() > 1024u * 1024u) {
        if (out_error) *out_error = "empty or oversized shader source";
        return false;
    }
    EnsureCaps();
    ProgramEntry next;
    next.source = source;
    next.base_dir = base_dir;

    bool use_hlsl = LooksLikeHlsl(source);
    if (!use_hlsl && source.find("#include") != std::string::npos) {
        std::string expanded;
        std::string pp_err;
        if (PreprocessHlsl(source, include_resolver, expanded, pp_err)) {
            if (LooksLikeHlsl(expanded)) {
                use_hlsl = true;
                next.preprocessed_source = std::move(expanded);
            }
        }
    }

    if (use_hlsl) {
        if (include_resolver && next.preprocessed_source.empty() &&
            source.find("#include") != std::string::npos) {
            std::string expanded;
            std::string pp_err;
            if (PreprocessHlsl(source, include_resolver, expanded, pp_err)) {
                next.preprocessed_source = std::move(expanded);
            }
        }
        std::string compile_err;
        if (!CompileHlslEffect(source, caps_, include_resolver, next.ir, compile_err)) {
            Log(kLogError, "layer HLSL compile (" + id + "): " + compile_err);
            if (out_error) *out_error = compile_err;
            return false;
        }
        next.has_ir = true;
        next.uses_back = next.ir.uses_back;
        next.compiled_glsl_version = caps_.glsl_version;
    }

    if (!CompileEntryGl(next, out_error)) {
        return false;
    }

    auto &old = programs_[id];
    DestroyEntryGl(old);
    old = std::move(next);
    return true;
}

void LayerShaders::ReleaseGroupMrt(Group &g) {
    if (!g.mrt_raw_textures.empty()) {
        glDeleteTextures(static_cast<GLsizei>(g.mrt_raw_textures.size()), g.mrt_raw_textures.data());
        g.mrt_raw_textures.clear();
    }
    if (!g.mrt_fore_textures.empty()) {
        glDeleteTextures(static_cast<GLsizei>(g.mrt_fore_textures.size()), g.mrt_fore_textures.data());
        g.mrt_fore_textures.clear();
    }
}

void LayerShaders::ReleaseGl() {
    for (auto &kv : programs_) {
        DestroyEntryGl(kv.second);
    }
    for (auto &g : groups_) {
        ReleaseGroupMrt(g);
        for (auto *s : {&g.raw, &g.fore, &g.back, &g.capture}) {
            if (s->fbo) glDeleteFramebuffers(1, &s->fbo);
            if (s->texture) glDeleteTextures(1, &s->texture);
        }
    }
    groups_.clear();

    if (copy_.gl) glDeleteProgram(copy_.gl);
    if (builtin_.gl) glDeleteProgram(builtin_.gl);
    if (coverage_.gl) glDeleteProgram(coverage_.gl);
    if (white_) glDeleteTextures(1, &white_);

#if ARTC_GL_HAS_CORE_FUNCS
    for (const auto &kv : sampler_pool_) {
        if (kv.second) glDeleteSamplers(1, &kv.second);
    }
    if (!ubo_pool_.empty()) {
        glDeleteBuffers(static_cast<GLsizei>(ubo_pool_.size()), ubo_pool_.data());
    }
#endif
    sampler_pool_.clear();
    ubo_pool_.clear();
    quad_stream_.ReleaseGl();

    copy_ = {};
    builtin_ = {};
    coverage_ = {};
    white_ = 0;
    max_texture_units_ = 0;
    if (!caps_explicit_) {
        caps_initialized_ = false;
    }
}

bool LayerShaders::AllocateCore(Group &g, int w, int h) {
    if (g.width == w && g.height == h && g.raw.fbo && g.fore.fbo) return true;
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > 16u * 1024u * 1024u) {
        return false;
    }
    ReleaseGroupMrt(g);
    for (auto *s : {&g.raw, &g.fore}) {
        if (!s->texture) glGenTextures(1, &s->texture);
        if (!s->fbo) glGenFramebuffers(1, &s->fbo);
        glBindTexture(GL_TEXTURE_2D, s->texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->texture, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    }
    g.width = w;
    g.height = h;
    return true;
}

bool LayerShaders::AllocateBack(Group &g, int w, int h) {
    if (g.back_width == w && g.back_height == h && g.back.fbo && g.capture.texture) return true;
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > 16u * 1024u * 1024u) {
        return false;
    }
    if (!g.capture.texture) glGenTextures(1, &g.capture.texture);
    glBindTexture(GL_TEXTURE_2D, g.capture.texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    if (!g.back.texture) glGenTextures(1, &g.back.texture);
    if (!g.back.fbo) glGenFramebuffers(1, &g.back.fbo);
    glBindTexture(GL_TEXTURE_2D, g.back.texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, g.back.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.back.texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;

    g.back_width = w;
    g.back_height = h;
    ++stats_.back_allocations;
    return true;
}

int LayerShaders::EnsureMrtAttachments(Group &g, bool target_is_raw, int requested_mrt) {
#if ARTC_GL_HAS_CORE_FUNCS
    if (!caps_.has_mrt || requested_mrt <= 1) return 1;
    const int count = std::min({requested_mrt, caps_.max_color_attachments, 4});
    if (count <= 1) return 1;
    auto &extra = target_is_raw ? g.mrt_raw_textures : g.mrt_fore_textures;
    const Surface &surf = target_is_raw ? g.raw : g.fore;
    const size_t needed = static_cast<size_t>(count - 1);
    if (extra.size() < needed) {
        const size_t prev = extra.size();
        extra.resize(needed, 0);
        glGenTextures(static_cast<GLsizei>(needed - prev), extra.data() + prev);
        glBindFramebuffer(GL_FRAMEBUFFER, surf.fbo);
        for (size_t i = prev; i < needed; ++i) {
            glBindTexture(GL_TEXTURE_2D, extra[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g.width, g.height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glFramebufferTexture2D(GL_FRAMEBUFFER,
                                   static_cast<GLenum>(GL_COLOR_ATTACHMENT1 + i),
                                   GL_TEXTURE_2D, extra[i], 0);
        }
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            return 1;
        }
    }
    return count;
#else
    (void)g;
    (void)target_is_raw;
    (void)requested_mrt;
    return 1;
#endif
}

uint32_t LayerShaders::GetOrCreateSampler(const SamplerDesc &desc) {
#if ARTC_GL_HAS_CORE_FUNCS
    if (!caps_.has_sampler_objects) return 0;
    const auto it = sampler_pool_.find(desc);
    if (it != sampler_pool_.end()) return it->second;
    GLuint s = 0;
    glGenSamplers(1, &s);
    if (!s) return 0;
    auto to_gl_filter = [](SamplerFilter f) -> GLint {
        return f == SamplerFilter::Point ? GL_NEAREST : GL_LINEAR;
    };
    auto to_gl_wrap = [&](SamplerAddress a) -> GLint {
        switch (a) {
        case SamplerAddress::Wrap: return GL_REPEAT;
        case SamplerAddress::Clamp: return GL_CLAMP_TO_EDGE;
        case SamplerAddress::Mirror: return GL_MIRRORED_REPEAT;
        case SamplerAddress::Border:
            return caps_.is_core_profile ? GL_CLAMP_TO_BORDER : GL_CLAMP_TO_EDGE;
        }
        return GL_CLAMP_TO_EDGE;
    };
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, to_gl_filter(desc.min_filter));
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, to_gl_filter(desc.mag_filter));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, to_gl_wrap(desc.address_u));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, to_gl_wrap(desc.address_v));
    if (caps_.is_core_profile &&
        (desc.address_u == SamplerAddress::Border || desc.address_v == SamplerAddress::Border)) {
        glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR, desc.border_color);
    }
    sampler_pool_.emplace(desc, s);
    return s;
#else
    (void)desc;
    return 0;
#endif
}

uint32_t LayerShaders::ResolveTextureRef(
    const std::string &ref,
    const std::vector<std::pair<std::string, uint32_t>> &textures) const {
    if (ref.empty()) return 0;
    // Small table (one entry per textured layer): linear scan keeps the draw
    // path allocation-free (T2-2) and reuses Compositor's YUV420P RGBA resolve.
    for (const auto &entry : textures) {
        if (entry.first == ref) return entry.second;
    }
    if (aux_texture_resolver_) {
        return aux_texture_resolver_(ref);
    }
    return 0;
}

void LayerShaders::ResolveMemberNumbers(const CBufferMember &m, const LayerEffect &effect,
                                        int stage_w, int stage_h, int tex_w, int tex_h,
                                        float time_sec, std::vector<float> &out) const {
    out.clear();
    auto it = m.qualified_name.empty() ? effect.parameters.end()
                                       : effect.parameters.find(m.qualified_name);
    if (it == effect.parameters.end()) {
        it = effect.parameters.find(m.name);
    }
    if (it != effect.parameters.end()) {
        ParseNumbers(it->second, out);
        return;
    }

    // Built-in parameter injection when not overridden by effect.parameters.
    if (m.name == "alpha") {
        out.push_back(1.0f);
    } else if (m.name == "colorMultiply") {
        out.push_back(((effect.multiply >> 16) & 255) / 255.0f);
        out.push_back(((effect.multiply >> 8) & 255) / 255.0f);
        out.push_back((effect.multiply & 255) / 255.0f);
        out.push_back(1.0f);
    } else if (m.name == "time") {
        out.push_back(time_sec);
    } else if (m.name == "resolution" || m.name == "screenSize") {
        const float sw = static_cast<float>(std::max(1, stage_w));
        const float sh = static_cast<float>(std::max(1, stage_h));
        out.push_back(sw);
        out.push_back(sh);
        out.push_back(1.0f / sw);
        out.push_back(1.0f / sh);
    } else if (m.name == "texSize") {
        const float tw = static_cast<float>(std::max(1, tex_w));
        const float th = static_cast<float>(std::max(1, tex_h));
        out.push_back(tw);
        out.push_back(th);
        out.push_back(1.0f / tw);
        out.push_back(1.0f / th);
    }
}

void LayerShaders::UploadPassCBuffers(const CompiledPass &pass, const LayerEffect &effect,
                                      int stage_w, int stage_h, int tex_w, int tex_h,
                                      float time_sec) {
    if (pass.cbuffers.empty()) return;

    if (pass.uses_ubo) {
#if ARTC_GL_HAS_CORE_FUNCS
        size_t ubo_slot = 0;
        for (const auto &ccb : pass.cbuffers) {
            if (ccb.block_index == GL_INVALID_INDEX || ccb.binding.byte_size == 0) continue;
            ubo_scratch_.assign(ccb.binding.byte_size, 0u);

            for (const auto &m : ccb.binding.members) {
                ResolveMemberNumbers(m, effect, stage_w, stage_h, tex_w, tex_h, time_sec,
                                     float_scratch_);
                const uint32_t arr_len = std::max<uint32_t>(1u, m.array_len);
                const uint32_t arr_stride = m.array_stride > 0 ? m.array_stride : 16u;

                if (m.IsMatrix()) {
                    const uint32_t rows = m.rows;
                    const uint32_t cols = m.cols;
                    const uint32_t col_stride = m.matrix_stride > 0 ? m.matrix_stride : 16u;
                    const uint32_t elems_per_mat = rows * cols;
                    for (uint32_t a = 0; a < arr_len; ++a) {
                        const uint32_t elem_off = m.offset + (arr_len > 1 ? a * arr_stride : 0u);
                        const size_t base_idx = static_cast<size_t>(a) * elems_per_mat;
                        // Mathematical row-major input M[r][c] -> GLSL column-major std140 cols.
                        for (uint32_t c = 0; c < cols; ++c) {
                            const uint32_t col_off = elem_off + c * col_stride;
                            for (uint32_t r = 0; r < rows; ++r) {
                                const size_t src_idx = base_idx + r * cols + c;
                                const float v = (src_idx < float_scratch_.size()) ? float_scratch_[src_idx] : 0.0f;
                                const uint32_t dst_off = col_off + r * 4u;
                                if (dst_off + 4u <= ubo_scratch_.size()) {
                                    WriteStd140Scalar(&ubo_scratch_[dst_off], ScalarType::Float, v);
                                }
                            }
                        }
                    }
                } else {
                    const uint32_t comps = std::max<uint32_t>(1u, m.cols);
                    for (uint32_t a = 0; a < arr_len; ++a) {
                        const uint32_t elem_off = m.offset + (arr_len > 1 ? a * arr_stride : 0u);
                        for (uint32_t c = 0; c < comps; ++c) {
                            const size_t src_idx = static_cast<size_t>(a) * comps + c;
                            const float v = (src_idx < float_scratch_.size()) ? float_scratch_[src_idx] : 0.0f;
                            const uint32_t dst_off = elem_off + c * 4u;
                            if (dst_off + 4u <= ubo_scratch_.size()) {
                                WriteStd140Scalar(&ubo_scratch_[dst_off], m.scalar_type, v);
                            }
                        }
                    }
                }
            }

            if (ubo_slot >= ubo_pool_.size()) {
                const size_t prev = ubo_pool_.size();
                ubo_pool_.resize(ubo_slot + 1, 0);
                glGenBuffers(static_cast<GLsizei>(ubo_pool_.size() - prev), ubo_pool_.data() + prev);
            }
            const GLuint ubo = ubo_pool_[ubo_slot++];
            if (!ubo) continue;
            glBindBuffer(GL_UNIFORM_BUFFER, ubo);
            glBufferData(GL_UNIFORM_BUFFER, static_cast<GLsizeiptr>(ubo_scratch_.size()),
                         ubo_scratch_.data(), GL_STREAM_DRAW);
            glBindBufferBase(GL_UNIFORM_BUFFER, ccb.binding.binding_point, ubo);
        }
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        return;
#endif
    }

    // GLES2 / non-UBO flattened uniform fallback.
    for (const auto &ccb : pass.cbuffers) {
        const size_t count = std::min(ccb.binding.members.size(), ccb.flat_locations.size());
        for (size_t i = 0; i < count; ++i) {
            const int loc = ccb.flat_locations[i];
            if (loc < 0) continue;
            const auto &m = ccb.binding.members[i];
            ResolveMemberNumbers(m, effect, stage_w, stage_h, tex_w, tex_h, time_sec,
                                 float_scratch_);
            const GLsizei arr_len = static_cast<GLsizei>(std::max<uint32_t>(1u, m.array_len));
            if (m.IsMatrix()) {
                const uint32_t rows = m.rows;
                const uint32_t cols = m.cols;
                const size_t total = static_cast<size_t>(arr_len) * rows * cols;
                float_scratch_.resize(total, 0.0f);
                // Transpose mathematical row-major M[r][c] into GLSL column-major
                // buffer so GLES2 glUniformMatrix*fv(..., GL_FALSE, ...) matches UBOs.
                mat_scratch_.assign(total, 0.0f);
                for (GLsizei a = 0; a < arr_len; ++a) {
                    const size_t base = static_cast<size_t>(a) * rows * cols;
                    for (uint32_t c = 0; c < cols; ++c) {
                        for (uint32_t r = 0; r < rows; ++r) {
                            mat_scratch_[base + c * rows + r] = float_scratch_[base + r * cols + c];
                        }
                    }
                }
                if (rows == 2 && cols == 2) {
                    glUniformMatrix2fv(loc, arr_len, GL_FALSE, mat_scratch_.data());
                } else if (rows == 3 && cols == 3) {
                    glUniformMatrix3fv(loc, arr_len, GL_FALSE, mat_scratch_.data());
                } else if (rows == 4 && cols == 4) {
                    glUniformMatrix4fv(loc, arr_len, GL_FALSE, mat_scratch_.data());
                }
            } else {
                const uint32_t comps = std::max<uint32_t>(1u, m.cols);
                float_scratch_.resize(static_cast<size_t>(arr_len) * comps, 0.0f);
                if (m.scalar_type == ScalarType::Float) {
                    if (comps == 1) glUniform1fv(loc, arr_len, float_scratch_.data());
                    else if (comps == 2) glUniform2fv(loc, arr_len, float_scratch_.data());
                    else if (comps == 3) glUniform3fv(loc, arr_len, float_scratch_.data());
                    else glUniform4fv(loc, arr_len, float_scratch_.data());
                } else {
                    int_scratch_.clear();
                    int_scratch_.reserve(float_scratch_.size());
                    for (float x : float_scratch_) {
                        if (m.scalar_type == ScalarType::Bool) {
                            int_scratch_.push_back(x != 0.0f ? 1 : 0);
                        } else {
                            int_scratch_.push_back(static_cast<GLint>(std::clamp(
                                static_cast<double>(x),
                                static_cast<double>(std::numeric_limits<GLint>::min()),
                                static_cast<double>(std::numeric_limits<GLint>::max()))));
                        }
                    }
                    if (comps == 1) glUniform1iv(loc, arr_len, int_scratch_.data());
                    else if (comps == 2) glUniform2iv(loc, arr_len, int_scratch_.data());
                    else if (comps == 3) glUniform3iv(loc, arr_len, int_scratch_.data());
                    else glUniform4iv(loc, arr_len, int_scratch_.data());
                }
            }
        }
    }
}

void LayerShaders::UnbindPassSamplers() {
#if ARTC_GL_HAS_CORE_FUNCS
    if (caps_.has_sampler_objects) {
        for (int unit : bound_sampler_units_) {
            glBindSampler(static_cast<GLuint>(unit), 0);
        }
    }
#endif
    bound_sampler_units_.clear();
    glActiveTexture(GL_TEXTURE0);
}

void LayerShaders::Quad(const CompiledPass &p, uint32_t target_fbo, int w, int h, bool top_down,
                        int stage_w, int stage_h) {
    glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
    glViewport(0, 0, w, h);
    glUseProgram(p.gl);
    SetUniform1f(p.u_top_down, top_down ? 1.0f : 0.0f);
    if (p.u_sv_pos_scale >= 0) {
        const float sw = static_cast<float>(stage_w > 0 ? stage_w : w);
        const float sh = static_cast<float>(stage_h > 0 ? stage_h : h);
        const float sx = sw / static_cast<float>(std::max(1, w));
        const float sy = sh / static_cast<float>(std::max(1, h));
        if (top_down) {
            glUniform4f(p.u_sv_pos_scale, sx, sy, 0.0f, 0.0f);
        } else {
            glUniform4f(p.u_sv_pos_scale, sx, -sy, 0.0f, sh);
        }
    }
    // Always pass attrib locations 0/1 matching glBindAttribLocation("a_pos"/"a_uv")
    // so shaders that do not consume a_uv still issue the fullscreen draw cleanly.
    quad_stream_.DrawFullscreenQuad(0, 1, -1);
}

uint32_t LayerShaders::Begin(size_t depth, int w, int h, uint32_t parent, bool top_down) {
    return Begin(depth, w, h, parent, top_down, true);
}

uint32_t LayerShaders::Begin(size_t depth, int w, int h, uint32_t parent, bool top_down,
                             const LayerEffect &effect) {
    return Begin(depth, w, h, parent, top_down, EffectUsesBack(effect));
}

uint32_t LayerShaders::Begin(size_t depth, int w, int h, uint32_t parent, bool top_down,
                             bool needs_back) {
    ++stats_.begin_calls;
    if (EffectTraceEnabled()) {
        GLint vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_VIEWPORT, vp);
        Log(kLogInfo, "effect-trace: begin depth=" + std::to_string(depth) + " size=" +
                          std::to_string(w) + "x" + std::to_string(h) + " parent=" +
                          std::to_string(parent) + " needs_back=" + (needs_back ? "1" : "0") +
                          " vp=" + std::to_string(vp[2]) + "x" + std::to_string(vp[3]));
    }
    if (depth >= 32) return 0;
    if (groups_.size() <= depth) groups_.resize(depth + 1);
    auto &g = groups_[depth];
    if (!EnsureGlHelpers() || !AllocateCore(g, w, h)) {
        glBindFramebuffer(GL_FRAMEBUFFER, parent);
        return 0;
    }

    if (needs_back) {
        if (!AllocateBack(g, w, h)) {
            glBindFramebuffer(GL_FRAMEBUFFER, parent);
            return 0;
        }
        glActiveTexture(GL_TEXTURE0);
        glBindFramebuffer(GL_FRAMEBUFFER, parent);
        glBindTexture(GL_TEXTURE_2D, g.capture.texture);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
        glDisable(GL_BLEND);
        glUseProgram(copy_.gl);
        SetUniform1i(copy_.u_texture_fore, 0);
        SetUniform1f(copy_.u_flip, top_down ? 0.0f : 1.0f);
        Quad(copy_, g.back.fbo, w, h, true);
        g.back_captured = true;
        ++stats_.back_captures;
    } else {
        g.back_captured = false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, g.raw.fbo);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    return g.raw.fbo;
}

bool LayerShaders::End(size_t depth, const LayerEffect &effect, uint32_t parent, bool top_down,
                       float opacity,
                       const std::vector<std::pair<std::string, uint32_t>> &textures,
                       const LayerCoverage &coverage, int parent_w, int parent_h,
                       int stage_w, int stage_h, float time_sec) {
    if (depth >= groups_.size() || !groups_[depth].raw.fbo) return false;
    if (!EnsureGlHelpers()) {
        glBindFramebuffer(GL_FRAMEBUFFER, parent);
        return false;
    }
    auto &g = groups_[depth];
    const int out_w = parent_w > 0 ? parent_w : g.width;
    const int out_h = parent_h > 0 ? parent_h : g.height;
    const int eff_stage_w = stage_w > 0 ? stage_w : g.width;
    const int eff_stage_h = stage_h > 0 ? stage_h : g.height;

    // Resolve g.raw (premultiplied) into g.fore (straight alpha) at g's dimensions.
    glDisable(GL_BLEND);
    glUseProgram(copy_.gl);
    SetUniform1i(copy_.u_texture_fore, 0);
    SetUniform1f(copy_.u_flip, 0.0f);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g.raw.texture);
    Quad(copy_, g.fore.fbo, g.width, g.height, true);

    EnsureWhiteTexture();

    ProgramEntry *entry = nullptr;
    if (!effect.shader.empty()) {
        const auto it = programs_.find(effect.shader);
        if (it != programs_.end()) {
            if (!it->second.gl_ready || it->second.compiled_glsl_version != caps_.glsl_version) {
                CompileEntryGl(it->second, nullptr);
            }
            if (it->second.gl_ready && !it->second.passes.empty()) {
                entry = &it->second;
            }
        }
    }

    const size_t pass_count = entry ? entry->passes.size() : 1u;
    uint32_t ping_src_tex = g.fore.texture;
    bool ping_src_is_fore = true;

    for (size_t pi = 0; pi < pass_count; ++pi) {
        const bool is_final = (pi + 1 == pass_count);
        const CompiledPass &pass = entry ? entry->passes[pi] : builtin_;
        const bool is_builtin_pass = (!entry);

#if ARTC_GL_HAS_CORE_FUNCS
        // Ensure any extra MRT color attachments exist BEFORE binding pass textures,
        // because creating/attaching textures mutates GL_TEXTURE_2D on the active unit.
        const int active_mrt =
            ((!is_final || coverage.Active()) && pass.num_mrt > 1 && caps_.has_mrt)
                ? EnsureMrtAttachments(g, ping_src_is_fore, pass.num_mrt)
                : 1;
#endif

        glUseProgram(pass.gl);
        bound_sampler_units_.clear();

        // 1) Upload DX11 cbuffer UBOs (or GLES2 flattened uniforms).
        UploadPassCBuffers(pass, effect, eff_stage_w, eff_stage_h, g.width, g.height, time_sec);

        // 2) Bind IR textures & independent SamplerState objects.
        int unit = 0;
        for (const auto &ct : pass.ir_textures) {
            if (ct.location < 0) continue;
            if (unit >= max_texture_units_) {
                UnbindPassSamplers();
                glBindFramebuffer(GL_FRAMEBUFFER, parent);
                glViewport(0, 0, out_w, out_h);
                Log(kLogError, "layer shader exceeds texture unit limit");
                return false;
            }
            uint32_t tex = white_;
            const auto &tb = ct.binding;
            switch (tb.role) {
            case TextureRole::Fore: {
                if (tb.name != "textureFore") {
                    if (auto it = effect.parameters.find(tb.name); it != effect.parameters.end()) {
                        if (const uint32_t custom = ResolveTextureRef(it->second, textures)) {
                            tex = custom;
                            break;
                        }
                    }
                }
                tex = ping_src_tex;
                break;
            }
            case TextureRole::Back: {
                tex = g.back_captured ? g.back.texture : white_;
                break;
            }
            case TextureRole::Mask: {
                uint32_t resolved = 0;
                if (auto it = effect.parameters.find(tb.name); it != effect.parameters.end()) {
                    resolved = ResolveTextureRef(it->second, textures);
                }
                if (!resolved && tb.name != "textureMask") {
                    if (auto it = effect.parameters.find("textureMask"); it != effect.parameters.end()) {
                        resolved = ResolveTextureRef(it->second, textures);
                    }
                }
                if (!resolved && coverage.mask) resolved = coverage.mask;
                if (!resolved && !effect.mask.empty() && aux_texture_resolver_) {
                    resolved = aux_texture_resolver_(effect.mask);
                }
                tex = resolved ? resolved : white_;
                break;
            }
            case TextureRole::User:
            case TextureRole::Custom: {
                uint32_t resolved = 0;
                if (auto it = effect.parameters.find(tb.name); it != effect.parameters.end()) {
                    resolved = ResolveTextureRef(it->second, textures);
                }
                if (!resolved && tb.glsl_name != tb.name) {
                    if (auto it = effect.parameters.find(tb.glsl_name); it != effect.parameters.end()) {
                        resolved = ResolveTextureRef(it->second, textures);
                    }
                }
                tex = resolved ? resolved : white_;
                break;
            }
            }

            glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + unit));
            glBindTexture(GL_TEXTURE_2D, tex);
#if ARTC_GL_HAS_CORE_FUNCS
            if (caps_.has_sampler_objects) {
                if (tb.sampler_desc.has_explicit_state) {
                    const uint32_t sampler_obj = GetOrCreateSampler(tb.sampler_desc);
                    if (sampler_obj) {
                        glBindSampler(static_cast<GLuint>(unit), sampler_obj);
                        bound_sampler_units_.push_back(unit);
                    }
                } else {
                    glBindSampler(static_cast<GLuint>(unit), 0);
                }
            }
#endif
            glUniform1i(ct.location, unit++);
        }

        // 3) Bind legacy / loose non-cbuffer uniforms and samplers.
        for (const auto &u : pass.uniforms) {
            if (u.is_sampler) {
                if (u.length > max_texture_units_ - unit) {
                    UnbindPassSamplers();
                    glBindFramebuffer(GL_FRAMEBUFFER, parent);
                    glViewport(0, 0, out_w, out_h);
                    Log(kLogError, "layer shader exceeds texture unit limit");
                    return false;
                }
                int_scratch_.clear();
                for (int n = 0; n < u.length; ++n) {
                    uint32_t texture = white_;
                    if (u.is_fore) {
                        texture = ping_src_tex;
                    } else if (u.is_back) {
                        texture = g.back_captured ? g.back.texture : white_;
                    } else {
                        auto binding = effect.parameters.find(
                            u.length > 1 ? u.array_keys[static_cast<size_t>(n)] : u.key);
                        if (binding == effect.parameters.end() && n == 0) {
                            binding = effect.parameters.find(u.key);
                        }
                        if (binding != effect.parameters.end()) {
                            if (const uint32_t resolved = ResolveTextureRef(binding->second, textures)) {
                                texture = resolved;
                            }
                        } else if (u.is_mask) {
                            if (coverage.mask) texture = coverage.mask;
                            else if (!effect.mask.empty() && aux_texture_resolver_) {
                                if (const uint32_t resolved = aux_texture_resolver_(effect.mask)) {
                                    texture = resolved;
                                }
                            }
                        }
                    }
                    glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + unit));
                    glBindTexture(GL_TEXTURE_2D, texture);
#if ARTC_GL_HAS_CORE_FUNCS
                    if (caps_.has_sampler_objects) {
                        glBindSampler(static_cast<GLuint>(unit), 0);
                    }
#endif
                    int_scratch_.push_back(unit++);
                }
                glUniform1iv(u.location, u.length, int_scratch_.data());
                continue;
            }

            float_scratch_.clear();
            if (auto it = effect.parameters.find(u.key); it != effect.parameters.end()) {
                ParseNumbers(it->second, float_scratch_);
            } else if (u.key == "time") {
                float_scratch_.push_back(time_sec);
            } else if (u.key == "resolution" || u.key == "screenSize") {
                float_scratch_.push_back(static_cast<float>(eff_stage_w));
                float_scratch_.push_back(static_cast<float>(eff_stage_h));
            } else if (u.key == "texSize") {
                float_scratch_.push_back(static_cast<float>(g.width));
                float_scratch_.push_back(static_cast<float>(g.height));
            }
            // Zero-pad so uniform state never leaks from another layer.
            float_scratch_.resize(static_cast<size_t>(u.length) * static_cast<size_t>(u.width), 0.0f);
            if (u.is_int) {
                int_scratch_.clear();
                int_scratch_.reserve(float_scratch_.size());
                for (float x : float_scratch_) {
                    int_scratch_.push_back(
                        u.is_bool ? (x != 0.0f ? 1 : 0)
                                  : static_cast<GLint>(std::clamp(
                                        static_cast<double>(x),
                                        static_cast<double>(std::numeric_limits<GLint>::min()),
                                        static_cast<double>(std::numeric_limits<GLint>::max()))));
                }
                if (u.width == 1) glUniform1iv(u.location, u.length, int_scratch_.data());
                else if (u.width == 2) glUniform2iv(u.location, u.length, int_scratch_.data());
                else if (u.width == 3) glUniform3iv(u.location, u.length, int_scratch_.data());
                else glUniform4iv(u.location, u.length, int_scratch_.data());
            } else {
                switch (u.type) {
                case GL_FLOAT: glUniform1fv(u.location, u.length, float_scratch_.data()); break;
                case GL_FLOAT_VEC2: glUniform2fv(u.location, u.length, float_scratch_.data()); break;
                case GL_FLOAT_VEC3: glUniform3fv(u.location, u.length, float_scratch_.data()); break;
                case GL_FLOAT_VEC4: glUniform4fv(u.location, u.length, float_scratch_.data()); break;
                case GL_FLOAT_MAT2: glUniformMatrix2fv(u.location, u.length, GL_FALSE, float_scratch_.data()); break;
                case GL_FLOAT_MAT3: glUniformMatrix3fv(u.location, u.length, GL_FALSE, float_scratch_.data()); break;
                case GL_FLOAT_MAT4: glUniformMatrix4fv(u.location, u.length, GL_FALSE, float_scratch_.data()); break;
                default: break;
                }
            }
        }

        // 4) Standard built-in loose uniforms.
        SetUniform1f(pass.u_alpha, 1.0f);
        if (is_final) {
            SetUniform1f(pass.u_opacity, std::clamp(opacity, 0.0f, 1.0f));
        }
        if (pass.u_color_multiply >= 0) {
            glUniform3f(pass.u_color_multiply, ((effect.multiply >> 16) & 255) / 255.0f,
                        ((effect.multiply >> 8) & 255) / 255.0f, (effect.multiply & 255) / 255.0f);
        }
        if (is_builtin_pass) {
            SetUniform1f(pass.u_negative, effect.negative ? 1.0f : 0.0f);
            SetUniform1f(pass.u_grayscale, effect.grayscale);
        }

        // 5) Draw this pass into ping-pong FBO (intermediate or pre-coverage) or parent.
        if (!is_final || coverage.Active()) {
            const bool target_is_raw = ping_src_is_fore;
            const Surface &dst = target_is_raw ? g.raw : g.fore;
#if ARTC_GL_HAS_CORE_FUNCS
            if (active_mrt > 1) {
                glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
                static constexpr GLenum kMrtBufs[4] = {
                    GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1,
                    GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
                glDrawBuffers(active_mrt, kMrtBufs);
            }
#endif
            if (!is_final && pass.blend.override_blend) {
                ApplyPassBlendState(pass.blend);
            } else {
                glDisable(GL_BLEND);
            }
            Quad(pass, dst.fbo, g.width, g.height, true, eff_stage_w, eff_stage_h);
#if ARTC_GL_HAS_CORE_FUNCS
            if (active_mrt > 1) {
                const GLenum att0 = GL_COLOR_ATTACHMENT0;
                glDrawBuffers(1, &att0);
            }
#endif
            UnbindPassSamplers();
            glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);

            if (!is_final) {
                ping_src_tex = dst.texture;
                ping_src_is_fore = !ping_src_is_fore;
                continue;
            }

            // Final pass with coverage: dst now holds the premultiplied result;
            // run coverage_ from dst.texture into parent with target blend mode.
            if (!coverage_.gl &&
                !CompilePass(coverage_, kDefaultVertex, kCoverageFragment, false, false, false,
                             nullptr, nullptr)) {
                glBindFramebuffer(GL_FRAMEBUFFER, parent);
                return false;
            }
            glUseProgram(coverage_.gl);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, dst.texture);
            SetUniform1i(coverage_.u_artc_fore, 0);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, coverage.mask ? coverage.mask : white_);
            SetUniform1i(coverage_.u_artc_mask, 1);
            if (coverage_.u_artc_stage >= 0) {
                glUniform2f(coverage_.u_artc_stage, static_cast<float>(eff_stage_w),
                            static_cast<float>(eff_stage_h));
            }
            if (coverage_.u_artc_inverse >= 0) {
                glUniformMatrix3fv(coverage_.u_artc_inverse, 1, GL_FALSE, coverage.inverse);
            }
            if (coverage_.u_artc_rect >= 0) {
                glUniform4fv(coverage_.u_artc_rect, 1, coverage.rect);
            }
            if (coverage_.u_artc_mask_size >= 0) {
                glUniform2f(coverage_.u_artc_mask_size,
                            static_cast<float>(std::max(1, coverage.mask_width)),
                            static_cast<float>(std::max(1, coverage.mask_height)));
            }
            SetUniform1f(coverage_.u_artc_clip, coverage.clip ? 1.0f : 0.0f);
            SetUniform1f(coverage_.u_artc_use_mask, coverage.mask != 0 ? 1.0f : 0.0f);
            SetUniform1f(coverage_.u_artc_mask_alpha, coverage.mask_alpha ? 1.0f : 0.0f);

            if (pass.blend.override_blend && effect.blend == "normal") {
                ApplyPassBlendState(pass.blend);
            } else {
                ApplyEffectBlend(effect.blend);
            }
            Quad(coverage_, parent, out_w, out_h, top_down, eff_stage_w, eff_stage_h);
            glActiveTexture(GL_TEXTURE0);
            glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
            return true;
        }

        // Final pass without coverage: composite directly into parent at out_w x out_h.
        if (pass.blend.override_blend && effect.blend == "normal") {
            ApplyPassBlendState(pass.blend);
        } else {
            ApplyEffectBlend(effect.blend);
        }
        Quad(pass, parent, out_w, out_h, top_down, eff_stage_w, eff_stage_h);
        UnbindPassSamplers();
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    }

    return true;
}

#else

void LayerShaders::EnsureCaps() {
    if (!caps_initialized_) {
        caps_ = GlCaps::Gles2();
        caps_initialized_ = true;
    }
}
void LayerShaders::EnsureWhiteTexture() {}
bool LayerShaders::EnsureGlHelpers() { return false; }
bool LayerShaders::CompilePass(CompiledPass &, const std::string &, const std::string &,
                               bool, bool, bool, const EffectPassIR *, std::string *) {
    return false;
}
bool LayerShaders::CompileEntryGl(ProgramEntry &, std::string *) { return false; }
void LayerShaders::DestroyEntryGl(ProgramEntry &entry) {
    entry.passes.clear();
    entry.gl_ready = false;
}
bool LayerShaders::AllocateCore(Group &, int, int) { return false; }
bool LayerShaders::AllocateBack(Group &, int, int) { return false; }
int LayerShaders::EnsureMrtAttachments(Group &, bool, int) { return 1; }
void LayerShaders::ReleaseGroupMrt(Group &) {}
uint32_t LayerShaders::GetOrCreateSampler(const SamplerDesc &) { return 0; }
uint32_t LayerShaders::ResolveTextureRef(
    const std::string &, const std::vector<std::pair<std::string, uint32_t>> &) const {
    return 0;
}
void LayerShaders::ResolveMemberNumbers(const CBufferMember &, const LayerEffect &, int, int,
                                        int, int, float, std::vector<float> &out) const {
    out.clear();
}
void LayerShaders::UploadPassCBuffers(const CompiledPass &, const LayerEffect &, int, int,
                                      int, int, float) {}
void LayerShaders::UnbindPassSamplers() {}
void LayerShaders::Quad(const CompiledPass &, uint32_t, int, int, bool, int, int) {}

bool LayerShaders::Load(const std::string &id, const std::string &source) {
    return Load(id, source, IncludeResolver{}, nullptr, {});
}

bool LayerShaders::Load(const std::string &id, const std::string &source,
                        const IncludeResolver &include_resolver, std::string *out_error,
                        const std::string &base_dir) {
    if (id.empty() || source.empty() || source.size() > 1024u * 1024u) {
        if (out_error) *out_error = "empty or oversized shader source";
        return false;
    }
    EnsureCaps();
    ProgramEntry p;
    p.source = source;
    p.base_dir = base_dir;
    bool use_hlsl = LooksLikeHlsl(source);
    if (!use_hlsl && source.find("#include") != std::string::npos) {
        std::string expanded, pp_err;
        if (PreprocessHlsl(source, include_resolver, expanded, pp_err) && LooksLikeHlsl(expanded)) {
            use_hlsl = true;
            p.preprocessed_source = std::move(expanded);
        }
    }
    if (use_hlsl) {
        std::string err;
        if (!CompileHlslEffect(source, caps_, include_resolver, p.ir, err)) {
            if (out_error) *out_error = err;
            return false;
        }
        p.has_ir = true;
        p.uses_back = p.ir.uses_back;
    } else {
        p.uses_back = ContainsIdentifierOutsideComments(source, "textureBack");
    }
    programs_[id] = std::move(p);
    return true;
}

void LayerShaders::ReleaseGl() {
    for (auto &kv : programs_) DestroyEntryGl(kv.second);
    groups_.clear();
    white_ = 0;
    max_texture_units_ = 0;
}

uint32_t LayerShaders::Begin(size_t, int, int, uint32_t, bool) { return 0; }
uint32_t LayerShaders::Begin(size_t, int, int, uint32_t, bool, bool) { return 0; }
uint32_t LayerShaders::Begin(size_t, int, int, uint32_t, bool, const LayerEffect &) { return 0; }

bool LayerShaders::End(size_t, const LayerEffect &, uint32_t, bool, float,
                       const std::vector<std::pair<std::string, uint32_t>> &,
                       const LayerCoverage &, int, int, int, int, float) {
    return false;
}

#endif

} // namespace artc
