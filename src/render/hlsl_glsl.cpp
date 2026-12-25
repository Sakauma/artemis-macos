#include "render/hlsl_glsl.h"

#include "render/hlsl_ast.h"

#include <string>
#include <vector>

namespace artc {
namespace {

hlsl::CodegenTarget MakeCodegenTarget(const GlCaps &caps, bool legacy_mode) {
    hlsl::CodegenTarget t;
    t.is_core_profile = caps.is_core_profile;
    t.is_es3 = caps.is_es3;
    t.has_ubo = caps.has_ubo;
    t.has_mrt = caps.has_mrt;
    t.has_texture_lod_fs = caps.has_texture_lod_fs;
    t.has_texel_fetch = caps.has_texel_fetch;
    t.glsl_version = caps.glsl_version;
    t.legacy_translate_mode = legacy_mode;
    return t;
}

} // namespace

bool LooksLikeHlsl(const std::string &source) {
    if (source.empty()) return false;
    // Strip comments first so Shift-JIS comments or commented-out keywords do not
    // cause false positives or confuse the lexer.
    const std::string stripped = StripHlslComments(source);
    std::vector<hlsl::Token> tokens;
    std::string lex_err;
    if (!hlsl::LexHlsl(stripped, tokens, lex_err)) {
        // Fallback token scan without regex if stray non-ASCII appeared outside comments.
        return stripped.find("register(") != std::string::npos ||
               stripped.find("cbuffer") != std::string::npos ||
               stripped.find("Texture2D") != std::string::npos ||
               stripped.find("SamplerState") != std::string::npos ||
               stripped.find("sampler_state") != std::string::npos ||
               stripped.find("technique") != std::string::npos ||
               stripped.find("tex2D") != std::string::npos ||
               stripped.find("SV_Position") != std::string::npos ||
               stripped.find("SV_Target") != std::string::npos;
    }

    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto &tok = tokens[i];
        if (tok.kind != hlsl::TokenKind::Ident) continue;
        const std::string &w = tok.text;

        // Unmistakable D3D9 / DX11 HLSL keywords and resource types.
        if (w == "cbuffer" || w == "tbuffer" || w == "Texture2D" ||
            w == "SamplerState" || w == "SamplerComparisonState" ||
            w == "sampler_state" || w == "technique" || w == "technique10" ||
            w == "technique11" || w == "tex2D" || w == "tex2Dlod" ||
            w == "tex2Dbias" || w == "tex2Dgrad" || w == "tex2Dproj" ||
            w == "packoffset" || w == "SV_Position" || w == "SV_POSITION" ||
            w == "SV_Target" || w == "SV_TARGET" || w == "SV_Target0" ||
            w == "SV_TARGET0" || w == "SV_Target1" || w == "SV_TARGET1" ||
            w == "SV_IsFrontFace" || w == "CompileShader" ||
            w == "RWStructuredBuffer" || w == "RWTexture2D" ||
            w == "StructuredBuffer" || w == "GeometryShader" ||
            w == "ComputeShader" || w == "HullShader" || w == "DomainShader" ||
            w == "ps_2_0" || w == "ps_3_0" || w == "ps_4_0" || w == "ps_5_0" ||
            w == "vs_2_0" || w == "vs_3_0" || w == "vs_4_0" || w == "vs_5_0" ||
            w == "gs_4_0" || w == "gs_5_0" || w == "cs_4_0" || w == "cs_5_0" ||
            w == "hs_5_0" || w == "ds_5_0") {
            return true;
        }

        // `: register(...)`
        if (w == "register" && i + 1 < tokens.size() &&
            tokens[i + 1].kind == hlsl::TokenKind::LParen) {
            return true;
        }

        // `.Sample(`, `.SampleLevel(`, `.SampleBias(`, `.SampleGrad(`, `.Load(`, `.GetDimensions(`
        if ((w == "Sample" || w == "SampleLevel" || w == "SampleBias" ||
             w == "SampleGrad" || w == "Load" || w == "GetDimensions") &&
            i > 0 && tokens[i - 1].kind == hlsl::TokenKind::Dot &&
            i + 1 < tokens.size() && tokens[i + 1].kind == hlsl::TokenKind::LParen) {
            return true;
        }

        // HLSL-only scalar/vector/matrix type followed by `ps(` or semantic.
        if ((w == "float4" || w == "half4" || w == "fixed4" || w == "void") &&
            i + 2 < tokens.size() &&
            tokens[i + 1].kind == hlsl::TokenKind::Ident &&
            (tokens[i + 1].text == "ps" || tokens[i + 1].text == "PS" ||
             tokens[i + 1].text == "PSMain") &&
            tokens[i + 2].kind == hlsl::TokenKind::LParen) {
            if (w != "void") return true;
            // For `void ps(...)`, check if parameter list contains a semantic (`:`).
            int depth = 0;
            for (size_t j = i + 2; j < tokens.size(); ++j) {
                if (tokens[j].kind == hlsl::TokenKind::LParen) ++depth;
                else if (tokens[j].kind == hlsl::TokenKind::RParen) {
                    if (--depth == 0) break;
                } else if (tokens[j].kind == hlsl::TokenKind::Colon) {
                    return true;
                }
            }
        }

        // Explicit HLSL semantic on a parameter or return value (`: TEXCOORD0`, `: COLOR0`).
        if ((w == "TEXCOORD0" || w == "TEXCOORD1" || w == "COLOR0" || w == "COLOR") &&
            i > 0 && tokens[i - 1].kind == hlsl::TokenKind::Colon) {
            return true;
        }
    }
    return false;
}

bool CompileHlslEffect(const std::string &source,
                       const GlCaps &target_caps,
                       const HlslIncludeResolver &include_resolver,
                       EffectProgramIR &out_ir,
                       std::string &out_error) {
    out_ir = EffectProgramIR{};
    out_error.clear();

    std::string preprocessed;
    if (!PreprocessHlsl(source, include_resolver, preprocessed, out_error)) {
        return false;
    }

    std::vector<hlsl::Token> tokens;
    if (!hlsl::LexHlsl(preprocessed, tokens, out_error)) {
        return false;
    }

    hlsl::TranslationUnit unit;
    if (!hlsl::ParseHlsl(tokens, unit, out_error)) {
        return false;
    }

    const hlsl::CodegenTarget target = MakeCodegenTarget(target_caps, /*legacy_mode=*/false);
    return hlsl::EmitGlslEffect(unit, target, out_ir, out_error);
}

std::string TranslateHlslToGlsl(const std::string &source) {
    std::string preprocessed;
    std::string err;
    if (!PreprocessHlsl(source, nullptr, preprocessed, err)) {
        return StripHlslComments(source);
    }

    std::vector<hlsl::Token> tokens;
    if (!hlsl::LexHlsl(preprocessed, tokens, err)) {
        return preprocessed;
    }

    hlsl::TranslationUnit unit;
    if (!hlsl::ParseHlsl(tokens, unit, err)) {
        return preprocessed;
    }

    EffectProgramIR ir;
    const hlsl::CodegenTarget target = MakeCodegenTarget(GlCaps::Gles2(), /*legacy_mode=*/true);
    if (!hlsl::EmitGlslEffect(unit, target, ir, err) || ir.passes.empty()) {
        return preprocessed;
    }
    return ir.passes[0].ps_source;
}

} // namespace artc
