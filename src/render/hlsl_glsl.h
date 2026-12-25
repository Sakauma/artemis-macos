// hlsl_glsl.h — D3D9 SM2/3 & DX11 SM4/5 HLSL-to-GLSL compiler frontend.
//
// Translates Artemis runtime-effect HLSL (both legacy D3D9 SM2/3 and modern
// DX11 SM4/5 with cbuffer, Texture2D, SamplerState, structs, SV_Position,
// SV_Target0..3, technique11 multi-pass) into backend-agnostic EffectProgramIR
// with target-matched GLSL 410 core, GLSL 300 es, or GLSL 100 stage sources.
//
// Preserves 100% backward compatibility for LooksLikeHlsl() and
// TranslateHlslToGlsl().
#pragma once

#include "render/gl_caps.h"
#include "render/hlsl_preprocess.h"
#include "render/shader_ir.h"

#include <string>

namespace artc {

// Lexer-based heuristic detecting D3D9 or DX11 HLSL source (zero std::regex).
bool LooksLikeHlsl(const std::string &source);

// Backward-compatible single-pass D3D9/HLSL -> GLSL ES 1.00 fragment shader
// translation with `void main()` writing `gl_FragColor`.
std::string TranslateHlslToGlsl(const std::string &source);

// Full D3D9 SM2/3 + DX11 SM4/5 HLSL effect compiler:
//   1. Runs StripHlslComments + PreprocessHlsl (macros, #if, #include)
//   2. Lexes & parses into an AST with structured unsupported-stage/resource errors
//   3. Performs scoped symbol resolution, type inference, std140 cbuffer layout,
//      and target-aware GLSL code generation driven by `target_caps`
// Returns true on success and populates `out_ir`; on error returns false with a
// clear diagnostic in `out_error`.
bool CompileHlslEffect(const std::string &source,
                       const GlCaps &target_caps,
                       const HlslIncludeResolver &include_resolver,
                       EffectProgramIR &out_ir,
                       std::string &out_error);

} // namespace artc
