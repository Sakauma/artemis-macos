// hlsl_glsl_regressions.cpp — D3D9 SM2/3 & DX11 SM4/5 HLSL-to-GLSL compiler tests.
// 100% synthetic fixtures only (Zero Game-Asset Policy).

#include "render/hlsl_glsl.h"
#include "render/hlsl_preprocess.h"
#include "render/shader_ir.h"

#include <cmath>
#include <iostream>
#include <string>
#include <unordered_map>

namespace {

int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}
bool Has(const std::string &s, const std::string &needle) {
    return s.find(needle) != std::string::npos;
}

// ---- Existing D3D9 backward-compatibility tests (must stay 100% intact) ----

void TestTranslate() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
sampler2D samplerMask : register(s1);

float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 c = tex2D(samplerFore, uv);
    float3 g = lerp(c.rgb, dot(c.rgb, float3(0.3, 0.6, 0.1)), 0.5);
    return saturate(float4(g, c.a) * colorMultiply);
}
)";
    Check(artc::LooksLikeHlsl(hlsl), "detects HLSL");
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "uniform sampler2D textureFore;"), "register sampler -> uniform + alias");
    Check(!Has(glsl, "register"), "no register left");
    Check(Has(glsl, "void main()"), "ps -> main");
    Check(Has(glsl, "vec2 uv = resultCoord0;"), "TEXCOORD0 bound to resultCoord0");
    Check(Has(glsl, "varying vec2 resultCoord0;"), "varying declared for resultCoord0");
    Check(Has(glsl, "texture2D(textureFore"), "tex2D -> texture2D");
    Check(Has(glsl, "vec4 c"), "float4 -> vec4");
    Check(Has(glsl, "mix(c.rgb"), "lerp -> mix");
    Check(Has(glsl, "vec3(0.3, 0.6, 0.1)"), "float3 -> vec3");
    Check(Has(glsl, "clamp(") && Has(glsl, ", 0.0, 1.0)"), "saturate -> clamp");
    Check(Has(glsl, "gl_FragColor ="), "return -> gl_FragColor");
}

void TestNestedCalls() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 a = tex2D(samplerFore, uv);
    float3 m = lerp(a.rgb, lerp(float3(1.0, 0.0, 0.0), float3(0.0, 1.0, 0.0), uv.x), uv.y);
    float s = saturate(saturate(uv.x) + lerp(0.0, 0.5, uv.y));
    return float4(m * s, a.a);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(!Has(glsl, "lerp("), "nested lerp calls fully translated");
    Check(!Has(glsl, "saturate("), "nested saturate calls fully translated");
    Check(Has(glsl, "mix(a.rgb, mix(vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0), uv.x), uv.y)"),
          "nested lerp produces nested mix");
    Check(Has(glsl, "clamp(clamp(uv.x, 0.0, 1.0) + mix(0.0, 0.5, uv.y), 0.0, 1.0)"),
          "nested saturate+lerp produces nested clamp+mix");
}

void TestHelperFunctionsAndEarlyReturns() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
float gain;
float3 tint(float3 v)
{
    float scale = gain * 0.5;
    if (scale <= 0.0) return v;
    return v * scale;
}
float4 ps(float2 uv : TEXCOORD0) : COLOR
{
    float4 c = tex2D(samplerFore, uv);
    if (c.a < 0.01) return float4(0.0, 0.0, 0.0, 0.0);
    return float4(tint(c.rgb), c.a);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "uniform float gain;"), "true top-level global promoted to uniform");
    Check(!Has(glsl, "uniform float scale"), "helper local variable is not promoted to uniform");
    Check(Has(glsl, "return v;") && Has(glsl, "return v * scale;"),
          "helper function returns are preserved untouched");
    Check(Has(glsl, "{ gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0); return; }"),
          "early return in main writes gl_FragColor and returns");
    Check(Has(glsl, "{ gl_FragColor = vec4(tint(c.rgb), c.a); return; }"),
          "final return in main writes gl_FragColor and returns");
}

void TestVoidPsOutColorEarlyReturn() {
    const std::string hlsl = R"(
sampler2D samplerFore : register(s0);
void ps(float2 uv : TEXCOORD0, out float4 col : COLOR0)
{
    if (uv.x < 0.5) {
        col = float4(1.0, 0.0, 0.0, 1.0);
        return;
    }
    col = tex2D(samplerFore, uv);
}
)";
    const std::string glsl = artc::TranslateHlslToGlsl(hlsl);
    Check(Has(glsl, "{ gl_FragColor = col; return; }"),
          "bare return in void ps flushes out COLOR variable to gl_FragColor");
}

void TestNonHlslUntouched() {
    const std::string glsl100 = "precision highp float;\nvoid main(){gl_FragColor=vec4(1.0);}";
    const std::string glsl410 =
        "#version 410 core\nin vec2 uv;\nlayout(location=0) out vec4 c;\nvoid main(){c=vec4(uv,0.0,1.0);}";
    Check(!artc::LooksLikeHlsl(glsl100), "GLSL 100 not detected as HLSL");
    Check(!artc::LooksLikeHlsl(glsl410), "GLSL 410 not detected as HLSL");
}

// ---- Phase 1 DX11 + Preprocessor + Reflection Tests ----

void TestPreprocessor() {
    // 1. Shift-JIS / CP932 comment safety: 0x94 0x5C ('\' trail byte) at end of // comment
    //    must NOT splice the following real HLSL line!
    std::string sjis_src = "// synthetic SJIS comment \x94\x5C\nfloat x = 1.0;\n/* block \x95\x5C\nline2 */\nfloat y = 2.0;\n";
    std::string stripped = artc::StripHlslComments(sjis_src);
    Check(Has(stripped, "float x = 1.0;"), "SJIS 0x5C trail byte in // comment does not swallow next line");
    Check(Has(stripped, "float y = 2.0;"), "SJIS bytes in /* */ comment stripped safely");
    int nl_in = 0, nl_out = 0;
    for (char c : sjis_src) if (c == '\n') ++nl_in;
    for (char c : stripped) if (c == '\n') ++nl_out;
    Check(nl_in == nl_out, "StripHlslComments preserves exact newline count");

    // 2. #define (object & function-like), #undef, #if/#elif/#else/#endif, defined(), #include
    std::unordered_map<std::string, std::string> vfs;
    vfs["common.hlsli"] = R"(
#define GAIN_MUL(x, g) ((x) * (g))
#define MODE 2
#include "sub/consts.hlsli"
)";
    vfs["sub/consts.hlsli"] = "#define EXTRA_BIAS 0.25\n";

    auto resolver = [&](const std::string &path, std::string &out) -> bool {
        auto it = vfs.find(path);
        if (it == vfs.end()) return false;
        out = it->second;
        return true;
    };

    const std::string src = R"(
#include "common.hlsli"
#define TEMP_FLAG 1
#undef TEMP_FLAG
#if defined(TEMP_FLAG)
float bad_branch = 1.0;
#elif (MODE == 2) && !defined(TEMP_FLAG) && (1 + 2 * 3 == 7)
float good_branch = GAIN_MUL(2.0, EXTRA_BIAS);
#else
float fallback_branch = 0.0;
#endif
)";
    std::string out, err;
    Check(artc::PreprocessHlsl(src, resolver, out, err), "PreprocessHlsl succeeded: " + err);
    Check(!Has(out, "bad_branch"), "undef'd branch skipped");
    Check(!Has(out, "fallback_branch"), "else branch skipped");
    Check(Has(out, "float good_branch = ((2.0) * (0.25));"),
          "function-like macro + nested include expanded: got " + out);

    // 3. Circular include protection
    vfs["a.hlsli"] = "#include \"b.hlsli\"\n";
    vfs["b.hlsli"] = "#include \"a.hlsli\"\n";
    Check(!artc::PreprocessHlsl("#include \"a.hlsli\"\n", resolver, out, err, {}, 6),
          "circular include rejected");
    Check(Has(err, "depth limit") || Has(err, "circular"),
          "circular include produces descriptive error: " + err);

    // 4. Missing include error
    Check(!artc::PreprocessHlsl("#include \"missing.hlsli\"\n", resolver, out, err),
          "missing include rejected");
    Check(Has(err, "missing.hlsli"), "missing include error names file: " + err);
}

void TestCBufferStd140Layout() {
    const std::string hlsl = R"(
struct SubLight {
    float3 dir;
    float power;
};

cbuffer SceneParams : register(b0) {
    float4 color      : packoffset(c0);
    float2 scale      : packoffset(c1.xy);
    float  bias       : packoffset(c1.z);
    float  gain       : packoffset(c1.w);
    float4 tint       : packoffset(c3);
};

cbuffer ExtraParams : register(b1) {
    float  gain;
    float  weights[3];
    row_major float3x3 colorMat;
    SubLight light;
    uint   flags;
};

Texture2D textureFore : register(t0);
SamplerState samplerLin : register(s0);

float4 PS(float2 uv : TEXCOORD0) : SV_Target {
    float4 c = textureFore.Sample(samplerLin, uv * scale + bias);
    c.rgb = mul(c.rgb, colorMat) * weights[0] + light.dir * light.power;
    return c * color * gain + tint + float4(float(flags & 1u));
}
)";
    artc::EffectProgramIR ir410;
    std::string err;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::DesktopCore41(), nullptr, ir410, err),
          "CompileHlslEffect GL410 cbuffer succeeded: " + err);
    Check(ir410.source_language == artc::ShaderLanguage::HlslDx11, "detected HlslDx11");
    Check(ir410.passes.size() == 1, "1 pass");
    const auto &p = ir410.passes[0];
    Check(p.uses_ubo, "GL410 uses UBO");
    Check(Has(p.ps_source, "#version 410 core"), "emits #version 410 core");
    Check(!Has(p.ps_source, "binding ="), "GL 4.1 Core must NOT emit layout(binding=N)");
    Check(Has(p.ps_source, "layout(std140) uniform SceneParams"), "emits std140 SceneParams block");
    Check(Has(p.ps_source, "_artc_pad"), "packoffset gap c2 emits explicit std140 padding");
    Check(p.cbuffers.size() == 2, "2 cbuffers reflected");

    if (p.cbuffers.size() == 2) {
        const auto &cb0 = p.cbuffers[0];
        Check(cb0.name == "SceneParams" && cb0.reg_b == 0 && cb0.binding_point == 0, "cb0 identity");
        Check(cb0.byte_size == 64, "cb0 byte_size == 64 (c0..c3)");
        Check(cb0.members.size() == 5, "cb0 has 5 members");
        if (cb0.members.size() == 5) {
            Check(cb0.members[0].name == "color" && cb0.members[0].offset == 0 && cb0.members[0].size == 16,
                  "color at c0 (0, 16)");
            Check(cb0.members[0].qualified_name == "SceneParams.color", "qualified_name SceneParams.color");
            Check(cb0.members[1].name == "scale" && cb0.members[1].offset == 16 && cb0.members[1].size == 8,
                  "scale at c1.xy (16, 8)");
            Check(cb0.members[2].name == "bias" && cb0.members[2].offset == 24 && cb0.members[2].size == 4,
                  "bias at c1.z (24, 4)");
            Check(cb0.members[3].name == "gain" && cb0.members[3].offset == 28 && cb0.members[3].size == 4,
                  "gain at c1.w (28, 4)");
            Check(cb0.members[4].name == "tint" && cb0.members[4].offset == 48 && cb0.members[4].size == 16,
                  "tint at c3 (48, 16)");
        }

        const auto &cb1 = p.cbuffers[1];
        Check(cb1.name == "ExtraParams" && cb1.reg_b == 1 && cb1.binding_point == 1, "cb1 identity");
        // Layout of cb1:
        // gain: offset 0, size 4
        // weights[3]: array align 16, stride 16 -> offset 16, size 48 (ends 64)
        // colorMat (mat3): align 16, matrix_stride 16 -> offset 64, size 48 (ends 112)
        // light (SubLight: vec3 dir @ +0 size 12, float power @ +12 size 4): align 16 -> offset 112, size 16 (ends 128)
        // flags (uint): offset 128, size 4 -> total byte_size = RoundUp(132, 16) = 144
        Check(cb1.byte_size == 144, "cb1 byte_size == 144, got " + std::to_string(cb1.byte_size));
        Check(cb1.members.size() == 6, "cb1 has 6 flattened leaf members");
        if (cb1.members.size() == 6) {
            Check(cb1.members[0].name == "gain" && cb1.members[0].glsl_name == "ExtraParams_gain",
                  "colliding flat uniform name disambiguated");
            Check(cb1.members[1].name == "weights" && cb1.members[1].offset == 16 &&
                      cb1.members[1].array_len == 3 && cb1.members[1].array_stride == 16 &&
                      cb1.members[1].size == 48,
                  "weights[3] std140 layout");
            Check(cb1.members[2].name == "colorMat" && cb1.members[2].offset == 64 &&
                      cb1.members[2].matrix_stride == 16 && cb1.members[2].size == 48 &&
                      cb1.members[2].rows == 3 && cb1.members[2].cols == 3 &&
                      cb1.members[2].row_major == true,
                  "row_major float3x3 std140 layout");
            Check(cb1.members[3].name == "light.dir" && cb1.members[3].offset == 112 &&
                      cb1.members[3].cols == 3,
                  "struct leaf light.dir @ 112");
            Check(cb1.members[4].name == "light.power" && cb1.members[4].offset == 124 &&
                      cb1.members[4].cols == 1,
                  "struct leaf light.power @ 124");
            Check(cb1.members[5].name == "flags" && cb1.members[5].offset == 128 &&
                      cb1.members[5].scalar_type == artc::ScalarType::UInt,
                  "uint flags @ 128");
        }
    }

    // GLES3 target test
    artc::EffectProgramIR ir_es3;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::Gles3(), nullptr, ir_es3, err),
          "CompileHlslEffect GLES3 succeeded: " + err);
    Check(Has(ir_es3.passes[0].ps_source, "#version 300 es"), "GLES3 emits #version 300 es");
    Check(Has(ir_es3.passes[0].ps_source, "layout(std140) uniform SceneParams"), "GLES3 emits std140 UBO");

    // GLES2 flattened fallback test (without bitwise uint op)
    const std::string gles2_hlsl = R"(
cbuffer A : register(b0) { float x; };
cbuffer B : register(b1) { float x; float4 tint; };
Texture2D textureFore : register(t0);
SamplerState s0 : register(s0);
float4 PS(float2 uv : TEXCOORD0) : SV_Target {
    return textureFore.Sample(s0, uv) * x + tint;
}
)";
    artc::EffectProgramIR ir_es2;
    Check(artc::CompileHlslEffect(gles2_hlsl, artc::GlCaps::Gles2(), nullptr, ir_es2, err),
          "CompileHlslEffect GLES2 flattened succeeded: " + err);
    Check(!ir_es2.passes[0].uses_ubo, "GLES2 uses_ubo == false");
    Check(!Has(ir_es2.passes[0].ps_source, "layout(std140)"), "GLES2 has no UBO block");
    Check(Has(ir_es2.passes[0].ps_source, "uniform float x;"), "GLES2 flattens A.x");
    Check(Has(ir_es2.passes[0].ps_source, "uniform float B_x;"), "GLES2 disambiguates B.x -> B_x");
    Check(Has(ir_es2.passes[0].ps_source, "uniform vec4 tint;"), "GLES2 flattens B.tint");
}

void TestTexture2DAndSamplerState() {
    const std::string hlsl = R"(
Texture2D textureFore : register(t0);
Texture2D<float> maskTex : register(t1);
Texture2D<uint4> idTex : register(t2);
Texture2D textureBack : register(t3); // declared but UNUSED!

SamplerState sampPointWrap : register(s0) {
    Filter = MIN_MAG_MIP_POINT;
    AddressU = WRAP;
    AddressV = WRAP;
};

SamplerState sampLinearBorder : register(s1) {
    Filter = MIN_MAG_MIP_LINEAR;
    AddressU = BORDER;
    AddressV = MIRROR;
    BorderColor = float4(1.0, 0.5, 0.25, 1.0);
};

float4 PS(float2 uv : TEXCOORD0) : SV_Target {
    uint w, h, levels;
    textureFore.GetDimensions(w, h);
    textureFore.GetDimensions(0, w, h, levels);

    float4 p0 = textureFore.Sample(sampPointWrap, uv);
    float4 p1 = textureFore.Sample(sampLinearBorder, uv, int2(1, -1));
    float4 p2 = textureFore.SampleLevel(sampLinearBorder, uv, 0.0);
    float4 p3 = textureFore.SampleBias(sampLinearBorder, uv, -0.5);
    float4 p4 = textureFore.SampleGrad(sampLinearBorder, uv, ddx(uv), ddy(uv));
    float4 p5 = textureFore.Load(int3(int(uv.x * float(w)), int(uv.y * float(h)), 0));
    float m = maskTex.Sample(sampLinearBorder, uv);
    uint4 id = idTex.Load(int3(0, 0, 0));
    return (p0 + p1 + p2 + p3 + p4 + p5) * m + float4(id) * 0.001;
}
)";
    artc::EffectProgramIR ir;
    std::string err;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::DesktopCore41(), nullptr, ir, err),
          "CompileHlslEffect Texture2D methods succeeded: " + err);
    const auto &p = ir.passes[0];
    Check(!p.uses_back && !ir.uses_back, "unused textureBack keeps uses_back == false");
    Check(Has(p.ps_source, "textureSize(textureFore, 0)"), "GetDimensions -> textureSize");
    Check(Has(p.ps_source, "texture(textureFore, uv)"), "Sample -> texture");
    Check(Has(p.ps_source, "textureOffset(textureFore__sampLinearBorder, uv, ivec2(1, -1))"),
          "distinct sampler splits uniform & emits textureOffset");
    Check(Has(p.ps_source, "textureLod(textureFore__sampLinearBorder, uv, 0.0)"),
          "SampleLevel -> textureLod");
    Check(Has(p.ps_source, "texture(textureFore__sampLinearBorder, uv, -0.5)"),
          "SampleBias -> texture with bias");
    Check(Has(p.ps_source, "textureGrad(textureFore__sampLinearBorder, uv, dFdx(uv), dFdy(uv))"),
          "SampleGrad -> textureGrad with dFdx/dFdy");
    Check(Has(p.ps_source, "texelFetch(textureFore, ivec2("), "Load -> texelFetch");
    Check(Has(p.ps_source, "texture(maskTex, uv).x"), "Texture2D<float>.Sample swizzles .x");
    Check(Has(p.ps_source, "uniform usampler2D idTex;"), "Texture2D<uint4> emits usampler2D");

    // Verify SamplerState extraction across split bindings
    bool found_point_wrap = false;
    bool found_linear_border = false;
    bool found_uint_tex = false;
    for (const auto &tb : p.textures) {
        if (tb.name == "textureFore" && tb.sampler_name == "sampPointWrap") {
            found_point_wrap = (tb.role == artc::TextureRole::Fore &&
                                tb.sampler_desc.filter == artc::SamplerFilter::Point &&
                                tb.sampler_desc.address_u == artc::SamplerAddress::Wrap &&
                                tb.sampler_desc.address_v == artc::SamplerAddress::Wrap &&
                                tb.sampler_desc.has_explicit_state);
        }
        if (tb.name == "textureFore" && tb.sampler_name == "sampLinearBorder") {
            found_linear_border =
                (tb.glsl_name == "textureFore__sampLinearBorder" &&
                 tb.sampler_desc.filter == artc::SamplerFilter::Linear &&
                 tb.sampler_desc.address_u == artc::SamplerAddress::Border &&
                 tb.sampler_desc.address_v == artc::SamplerAddress::Mirror &&
                 std::fabs(tb.sampler_desc.border_color[0] - 1.0f) < 1e-4f &&
                 std::fabs(tb.sampler_desc.border_color[1] - 0.5f) < 1e-4f &&
                 std::fabs(tb.sampler_desc.border_color[2] - 0.25f) < 1e-4f &&
                 std::fabs(tb.sampler_desc.border_color[3] - 1.0f) < 1e-4f);
        }
        if (tb.name == "idTex") {
            found_uint_tex = (tb.sample_type == artc::ScalarType::UInt &&
                              tb.role == artc::TextureRole::Custom && tb.reg_t == 2);
        }
    }
    Check(found_point_wrap, "extracted POINT+WRAP SamplerDesc on textureFore");
    Check(found_linear_border, "extracted LINEAR+BORDER+MIRROR+BorderColor on split textureFore");
    Check(found_uint_tex, "extracted UInt TextureBinding for idTex");

    // Verify Load on GLES2 (!has_texel_fetch) returns clean diagnostic error
    const std::string load_only = R"(
Texture2D tex : register(t0);
float4 PS(float2 uv : TEXCOORD0) : SV_Target { return tex.Load(int3(0, 0, 0)); }
)";
    artc::EffectProgramIR ir_gles2;
    Check(!artc::CompileHlslEffect(load_only, artc::GlCaps::Gles2(), nullptr, ir_gles2, err),
          "Load on GLES2 fails cleanly");
    Check(Has(err, "texelFetch"), "GLES2 Load error mentions texelFetch: " + err);
}

void TestStructsSemanticsAndMrt() {
    const std::string hlsl = R"(
struct PS_INPUT {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

struct PS_OUTPUT {
    float4 primary   : SV_Target0;
    float4 secondary : SV_Target1;
};

Texture2D gTex : register(t0);
SamplerState gSamp : register(s0);

PS_OUTPUT PS(PS_INPUT input, bool front : SV_IsFrontFace) {
    PS_OUTPUT output = (PS_OUTPUT)0;
    float4 sample = gTex.Sample(gSamp, input.uv);
    float checker = fmod(floor(input.pos.x) + floor(input.pos.y), 2.0);
    output.primary = front ? sample : float4(checker, 0.0, 0.0, 1.0);
    output.secondary = float4(1.0 - sample.rgb, sample.a);
    return output;
}
)";
    artc::EffectProgramIR ir;
    std::string err;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::DesktopCore41(), nullptr, ir, err),
          "CompileHlslEffect structs+SV_Position+MRT succeeded: " + err);
    const auto &p = ir.passes[0];
    Check(p.uses_sv_position && ir.uses_sv_position, "SV_Position flag set");
    Check(p.num_mrt == 2 && ir.max_mrt == 2, "MRT num_mrt == 2");
    Check(Has(p.ps_source, "uniform vec4 artc_sv_pos_scale;"), "SV_Position injects artc_sv_pos_scale");
    Check(Has(p.ps_source, "gl_FragCoord.xy * artc_sv_pos_scale.xy + artc_sv_pos_scale.zw"),
          "SV_Position calibrated from gl_FragCoord");
    Check(Has(p.ps_source, "layout(location = 0) out vec4 artc_frag_color;"), "MRT out 0");
    Check(Has(p.ps_source, "layout(location = 1) out vec4 artc_frag_color1;"), "MRT out 1");
    Check(Has(p.ps_source, "gl_FrontFacing"), "SV_IsFrontFace -> gl_FrontFacing");
    Check(Has(p.ps_source, "hlsl_input") && Has(p.ps_source, "hlsl_output") &&
              Has(p.ps_source, "hlsl_sample"),
          "GLSL reserved words (input/output/sample) sanitized");
    Check(p.textures.size() == 1 && p.textures[0].role == artc::TextureRole::Fore,
          "unbound register(t0) inferred as Fore role");
}

void TestTechnique11MultiPass() {
    const std::string hlsl = R"(
cbuffer BlurCB : register(b0) {
    float2 texelSize;
};

Texture2D textureFore : register(t0);
Texture2D textureBack : register(t1);
SamplerState sampLin : register(s0) {
    Filter = MIN_MAG_MIP_LINEAR;
    AddressU = CLAMP;
    AddressV = CLAMP;
};

struct VS_IN {
    float4 pos : POSITION;
    float2 uv  : TEXCOORD0;
};
struct VS_OUT {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float2 uvAlt : TEXCOORD2;
};

static const float kWeights[3] = { 0.25, 0.5, 0.25 };

VS_OUT VS_Blur(VS_IN i) {
    VS_OUT o;
    o.pos = i.pos;
    o.uv = i.uv;
    o.uvAlt = i.uv * 0.5;
    return o;
}

float4 PS_Horiz(VS_OUT i) : SV_Target {
    float4 sum = float4(0);
    [unroll]
    for (int k = -1; k <= 1; ++k) {
        sum += textureFore.Sample(sampLin, i.uv + float2(k * texelSize.x, 0.0)) * kWeights[k + 1];
    }
    return sum;
}

float4 PS_Vert(VS_OUT i) : SV_Target {
    float4 sum = float4(0);
    for (int k = -1; k <= 1; ++k) {
        sum += textureFore.Sample(sampLin, i.uv + float2(0.0, k * texelSize.y)) * kWeights[k + 1];
    }
    float4 bg = textureBack.Sample(sampLin, i.uvAlt);
    return lerp(bg, sum, sum.a);
}

technique11 TwoPassBlur {
    pass Horiz {
        SetVertexShader(CompileShader(vs_4_0, VS_Blur()));
        SetGeometryShader(NULL);
        SetPixelShader(CompileShader(ps_4_0, PS_Horiz()));
    }
    pass Vert {
        SetVertexShader(CompileShader(vs_4_0, VS_Blur()));
        SetGeometryShader(NULL);
        SetPixelShader(CompileShader(ps_4_0, PS_Vert()));
        AlphaBlendEnable = true;
        SrcBlend = SRC_ALPHA;
        DestBlend = INV_SRC_ALPHA;
        BlendOp = ADD;
    }
}
)";
    artc::EffectProgramIR ir;
    std::string err;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::DesktopCore41(), nullptr, ir, err),
          "CompileHlslEffect technique11 2-pass succeeded: " + err);
    Check(ir.technique_name == "TwoPassBlur", "technique name parsed");
    Check(ir.passes.size() == 2, "2 passes compiled");
    Check(ir.uses_back == true, "aggregate uses_back true (from pass 1)");

    if (ir.passes.size() == 2) {
        const auto &p0 = ir.passes[0];
        const auto &p1 = ir.passes[1];
        Check(p0.pass_name == "Horiz" && p0.ps_entry == "PS_Horiz" && p0.vs_entry == "VS_Blur",
              "pass 0 names");
        Check(p0.vs_is_custom && Has(p0.vs_source, "artc_top_down") &&
                  Has(p0.vs_source, "out vec2 resultCoord2;"),
              "pass 0 custom VS emits artc_top_down and custom TEXCOORD2 varying");
        Check(!p0.uses_back, "pass 0 does NOT reference textureBack -> uses_back == false");
        Check(!p0.blend.override_blend, "pass 0 has no blend override");
        Check(Has(p0.ps_source, "const float kWeights[3] = float[3](0.25, 0.5, 0.25);"),
              "static const array initializer translated");

        Check(p1.pass_name == "Vert" && p1.ps_entry == "PS_Vert", "pass 1 names");
        Check(p1.uses_back, "pass 1 references textureBack -> uses_back == true");
        Check(p1.blend.override_blend && p1.blend.alpha_blend_enable &&
                  p1.blend.src_blend == artc::BlendFactor::SrcAlpha &&
                  p1.blend.dest_blend == artc::BlendFactor::InvSrcAlpha &&
                  p1.blend.blend_op == artc::BlendOp::Add,
              "pass 1 blend state extracted");
    }
}

void TestMulIntrinsicsBitwiseAndScopes() {
    const std::string hlsl = R"(
cbuffer MatCB : register(b0) {
    float4x4 matA;
    float4x4 matB;
    uint maskBits;
};

Texture2D tex : register(t0);
SamplerState samp : register(s0);

float gain;

float HelperScope(float x) {
    float gain = x * 2.0; // shadows global uniform `gain`
    {
        float3 gain = float3(1.0); // inner block shadows with different type!
        x += gain.x;
    }
    return gain + x;
}

float4 CustomPS(float2 uv : TEXCOORD0) : SV_Target {
    float4 c = tex.Sample(samp, uv);
    clip(c.a - 0.1);
    clip(c.rgb - float3(0.01));

    // Inline row-major HLSL matrix constructor -> transposed to GLSL column-major mat4
    float4x4 swapGB = float4x4(
        1, 0, 0, 0,
        0, 0, 1, 0,
        0, 1, 0, 0,
        0, 0, 0, 1
    );

    float4 v1 = mul(c, matA);
    float4 v2 = mul(matA, c);
    float4x4 mProd = mul(matA, matB);
    float4x4 mComp = matA * matB;
    float d = mul(c.rgb, v1.rgb);
    float4 sMul = mul(0.5, v2);
    float4 vSwap = mul(swapGB, sMul);
    float elem = mProd[1][2] + mComp[0].x;

    float sVal, cVal;
    sincos(uv.x, sVal, cVal);
    float m = mad(rcp(rsqrt(abs(d) + 1.0)), frac(uv.x), log10(2.0));
    float r = trunc(m) + round(m) + fwidth(uv.x) + atan2(uv.y, uv.x);
    bool bad = isnan(r) || isinf(r);

    uint bits = (asuint(r) >> 8) & 0xFF;
    bits = (bits ^ maskBits) | (bits << 1);
    float reinterp = asfloat(asint(float(bits)));

    float3 swiz = elem.xxx;
    return bad ? float4(0) : float4(vSwap.rgb + swiz * 0.0 + HelperScope(sVal + cVal + reinterp) * 0.0, 1.0);
}
)";
    artc::EffectProgramIR ir;
    std::string err;
    Check(artc::CompileHlslEffect(hlsl, artc::GlCaps::DesktopCore41(), nullptr, ir, err),
          "CompileHlslEffect mul+intrinsics+bitwise+scopes succeeded: " + err);
    const std::string &ps = ir.passes[0].ps_source;
    Check(Has(ps, "if ((c.a - 0.1) < 0.0) discard;"), "scalar clip()");
    Check(Has(ps, "if (any(lessThan(c.rgb - vec3(0.01), vec3(0.0)))) discard;"), "vector clip()");
    Check(Has(ps, "(c * matA)"), "mul(vec, mat)");
    Check(Has(ps, "(matA * c)"), "mul(mat, vec)");
    Check(Has(ps, "(matA * matB)"), "mul(mat, mat)");
    Check(Has(ps, "matrixCompMult(matA, matB)"), "mat * mat -> matrixCompMult");
    Check(Has(ps, "dot(c.rgb, v1.rgb)"), "mul(vec, vec) -> dot");
    Check(Has(ps, "(0.5 * v2)"), "mul(scalar, vec)");
    Check(Has(ps, "mProd[2][1]"), "HLSL M[row][col] -> GLSL M[col][row]");
    Check(Has(ps, "artc_mat4_row(mComp, 0)"), "HLSL M[row] -> artc_mat4_row");
    Check(Has(ps, "{ sVal = sin(uv.x); cVal = cos(uv.x); }"), "sincos()");
    Check(Has(ps, "inversesqrt("), "rsqrt -> inversesqrt");
    Check(Has(ps, "fract("), "frac -> fract");
    Check(Has(ps, "fwidth("), "fwidth");
    Check(Has(ps, "atan(uv.y, uv.x)"), "atan2 -> atan");
    Check(Has(ps, "trunc(") && Has(ps, "round("), "trunc & round");
    Check(Has(ps, "isnan(") && Has(ps, "isinf("), "isnan & isinf");
    Check(Has(ps, "floatBitsToUint(") && Has(ps, "intBitsToFloat(") && Has(ps, "floatBitsToInt("),
          "asuint/asint/asfloat bit casts");
    Check(Has(ps, ">> 8u") && Has(ps, "& 0xFFu") && Has(ps, "<< 1u"),
          "uint bitwise ops coerce int literals to uint");
    Check(Has(ps, "vec3(elem)"), "scalar swizzle elem.xxx -> vec3(elem)");
    Check(Has(ps, "vec4(0.0)"), "single-scalar broadcast float4(0) -> vec4(0.0)");
    Check(Has(ps, "uniform float gain;"), "global gain is uniform");
    Check(Has(ps, "float gain = x * 2.0;") && Has(ps, "vec3 gain = vec3(1.0);"),
          "local scope shadowing preserves types without uniform promotion");
}

void TestUnsupportedStageAndResourceErrors() {
    auto expect_fail = [](const std::string &src, const std::string &label,
                          const std::string &expected_substr) {
        artc::EffectProgramIR ir;
        std::string err;
        const bool ok = artc::CompileHlslEffect(src, artc::GlCaps::DesktopCore41(), nullptr, ir, err);
        Check(!ok, label + " must fail cleanly");
        Check(Has(err, expected_substr),
              label + " error mentions '" + expected_substr + "', got: " + err);
    };

    expect_fail(R"(
RWStructuredBuffer<float4> outBuf : register(u0);
float4 PS(float2 uv : TEXCOORD0) : SV_Target { return float4(1); }
)",
                "RWStructuredBuffer", "RWStructuredBuffer");

    expect_fail(R"(
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {}
)",
                "ComputeShader numthreads", "numthreads");

    expect_fail(R"(
groupshared float tile[64];
float4 PS(float2 uv : TEXCOORD0) : SV_Target { return float4(1); }
)",
                "groupshared", "groupshared");

    expect_fail(R"(
float4 PS(float2 uv : TEXCOORD0) : SV_Target { return float4(1); }
technique11 T {
    pass P0 {
        SetGeometryShader(CompileShader(gs_4_0, GS()));
        SetPixelShader(CompileShader(ps_4_0, PS()));
    }
}
)",
                "GeometryShader stage", "SetGeometryShader");

    expect_fail(R"(
[domain("tri")]
float4 DS() : SV_Position { return float4(0); }
)",
                "Hull/Domain tessellation", "domain");

    expect_fail(R"(
struct BadMRT { float4 a : SV_Target0; float4 b : SV_Target4; };
BadMRT PS(float2 uv : TEXCOORD0) { BadMRT o = (BadMRT)0; return o; }
)",
                "SV_Target4 overflow", "SV_Target4");
}

} // namespace

int main() {
    TestTranslate();
    TestNestedCalls();
    TestHelperFunctionsAndEarlyReturns();
    TestVoidPsOutColorEarlyReturn();
    TestNonHlslUntouched();

    TestPreprocessor();
    TestCBufferStd140Layout();
    TestTexture2DAndSamplerState();
    TestStructsSemanticsAndMrt();
    TestTechnique11MultiPass();
    TestMulIntrinsicsBitwiseAndScopes();
    TestUnsupportedStageAndResourceErrors();

    if (g_failures == 0) std::cout << "hlsl_glsl_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
