// shader_ir.h — backend-agnostic shader/effect intermediate representation.
//
// Captures compiled stage sources alongside reflection metadata (constant
// buffer std140 layout, texture/sampler bindings, sampler states, pass blend
// states, and runtime capability flags). Intentionally free of OpenGL/GLES/
// Metal headers and handles so future backends (e.g. MSL) can share this IR.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace artc {

enum class IrShaderStage : uint8_t {
    Vertex = 0,
    Fragment = 1,
};

enum class ShaderLanguage : uint8_t {
    Glsl = 0,
    HlslD3d9 = 1,
    HlslDx11 = 2,
};

enum class SamplerFilter : uint8_t {
    Point = 0,
    Linear = 1,
};

enum class SamplerAddress : uint8_t {
    Wrap = 0,
    Clamp = 1,
    Mirror = 2,
    Border = 3,
};

struct SamplerDesc {
    SamplerFilter filter = SamplerFilter::Linear;
    SamplerFilter min_filter = SamplerFilter::Linear;
    SamplerFilter mag_filter = SamplerFilter::Linear;
    SamplerAddress address_u = SamplerAddress::Clamp;
    SamplerAddress address_v = SamplerAddress::Clamp;
    float border_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool has_explicit_state = false;

    bool operator==(const SamplerDesc &o) const {
        return filter == o.filter &&
               min_filter == o.min_filter &&
               mag_filter == o.mag_filter &&
               address_u == o.address_u &&
               address_v == o.address_v &&
               border_color[0] == o.border_color[0] &&
               border_color[1] == o.border_color[1] &&
               border_color[2] == o.border_color[2] &&
               border_color[3] == o.border_color[3] &&
               has_explicit_state == o.has_explicit_state;
    }
    bool operator!=(const SamplerDesc &o) const { return !(*this == o); }
};

enum class ScalarType : uint8_t {
    Float = 0,
    Int = 1,
    UInt = 2,
    Bool = 3,
};

struct CBufferMember {
    std::string name;           // HLSL member name (e.g. "gain", "light.pos")
    std::string qualified_name; // "CbName.member" (e.g. "Params.gain")
    std::string glsl_name;      // Uniform name in flattened (!has_ubo) mode
    uint32_t offset = 0;        // std140 byte offset inside the constant buffer
    uint32_t size = 0;          // std140 byte size
    uint32_t matrix_stride = 0; // std140 column stride in bytes (16 for matrices, 0 otherwise)
    uint32_t array_stride = 0;  // std140 array element stride in bytes (0 if array_len <= 1)
    uint32_t array_len = 1;     // 1 for non-array, N for [N]
    ScalarType scalar_type = ScalarType::Float;
    uint8_t rows = 1;           // 1 for scalar/vector; R for floatRxC matrix
    uint8_t cols = 1;           // 1 for scalar; N for vecN; C for floatRxC matrix
    bool row_major = false;     // true when declared with HLSL row_major qualifier

    bool IsMatrix() const { return rows > 1 && cols > 1; }
    bool IsVector() const { return rows == 1 && cols > 1; }
    bool IsScalar() const { return rows == 1 && cols == 1; }
};

struct CBufferBinding {
    std::string name;           // HLSL cbuffer/tbuffer name
    std::string block_name;     // Backend uniform block name (for glGetUniformBlockIndex)
    int reg_b = -1;             // Explicit : register(bN), or -1 if unspecified
    uint32_t binding_point = 0; // Assigned UBO binding index for glUniformBlockBinding / glBindBufferBase
    uint32_t byte_size = 0;     // Total std140 size in bytes (multiple of 16)
    std::vector<CBufferMember> members;
};

enum class TextureRole : uint8_t {
    Fore = 0,
    Back = 1,
    Mask = 2,
    User = 3,
    Custom = 4,
};

struct TextureBinding {
    std::string name;         // HLSL texture name (e.g. "textureFore", "noiseTex")
    std::string glsl_name;    // Backend sampler uniform name (== name, or disambiguated per sampler)
    int reg_t = -1;           // Explicit : register(tN), or -1 if unspecified
    std::string sampler_name; // Paired HLSL SamplerState/sampler name (empty if Load-only/implicit)
    int reg_s = -1;           // Explicit : register(sN), or -1 if unspecified
    SamplerDesc sampler_desc;
    TextureRole role = TextureRole::Custom;
    ScalarType sample_type = ScalarType::Float; // Float / Int / UInt for Texture2D<T>
};

enum class BlendFactor : uint8_t {
    Zero = 0,
    One = 1,
    SrcColor = 2,
    InvSrcColor = 3,
    SrcAlpha = 4,
    InvSrcAlpha = 5,
    DestAlpha = 6,
    InvDestAlpha = 7,
    DestColor = 8,
    InvDestColor = 9,
};

enum class BlendOp : uint8_t {
    Add = 0,
    Subtract = 1,
    RevSubtract = 2,
    Min = 3,
    Max = 4,
};

struct PassBlendState {
    bool override_blend = false;     // true when pass explicitly configured blend state
    bool alpha_blend_enable = false;
    BlendFactor src_blend = BlendFactor::One;
    BlendFactor dest_blend = BlendFactor::InvSrcAlpha;
    BlendOp blend_op = BlendOp::Add;
    BlendFactor src_blend_alpha = BlendFactor::One;
    BlendFactor dest_blend_alpha = BlendFactor::InvSrcAlpha;
    BlendOp blend_op_alpha = BlendOp::Add;
};

struct ShaderProgramIR {
    std::string vs_entry;
    std::string ps_entry;
    std::string vs_source;           // Empty when !vs_is_custom
    std::string ps_source;
    bool vs_is_custom = false;
    std::vector<CBufferBinding> cbuffers;
    std::vector<TextureBinding> textures;
    bool uses_back = false;          // True only when pass actually references a Back-role texture
    bool uses_sv_position = false;   // True when PS reads SV_Position (expects artc_sv_pos_scale)
    int num_mrt = 1;                 // Number of color outputs (1..4)
    bool uses_ubo = false;           // True when cbuffers emitted as std140 UBO blocks
    int target_glsl_version = 100;   // 100 (GLES2), 300 (GLES3), or 410 (Desktop Core)
};

struct EffectPassIR : ShaderProgramIR {
    std::string pass_name;
    PassBlendState blend;
};

struct EffectProgramIR {
    ShaderLanguage source_language = ShaderLanguage::Glsl;
    std::string technique_name;
    std::vector<EffectPassIR> passes;
    bool uses_back = false;          // Aggregate: true if any pass has uses_back
    bool uses_sv_position = false;   // Aggregate: true if any pass has uses_sv_position
    int max_mrt = 1;                 // Maximum num_mrt across passes
};

} // namespace artc
