#pragma once
#include "render/gl_caps.h"
#include "render/quad_vertex_stream.h"
#include "render/shader_ir.h"
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace artc {

struct LayerEffect {
    std::string shader, blend = "normal", mask;
    bool negative = false;
    // 0 = off, 1 = full luminance; the builtin shader mixes by this weight so
    // E-mote's SetGrayscale can animate the desaturation.
    float grayscale = 0.0f;
    uint32_t multiply = 0xffffff;
    int intermediate = 0;
    // Explicit owner-local extension, only a same-Z tie. Never inferred from
    // authored labels. Ancestor effect groups are indivisible.
    int paint = 0;
    // Diagnostic membership flag; it does not select a pairwise comparator.
    bool emote_tree = false;
    // Explicit external scene ID and postorder rank. The child-before-own-art
    // ordering is a provisional compatibility policy, not a proven native rule.
    std::string emote_owner;
    int emote_order = -1;
    // Runtime sampled additive coord[2], ascending inside this owner/effect
    // boundary. This is not global Artemis layer Z and cannot cross owners.
    double emote_z = 0;
    // E-mote stencil composite: the alpha of this stage-space mask texture is
    // multiplied into the layer (0 = no mask). Set through
    // Compositor::SetLayerStageMask / RenderStageMask, not through props.
    uint32_t stage_mask = 0;
    std::map<std::string, std::string> parameters;
    bool Active() const {
        return !shader.empty() || blend != "normal" || negative || grayscale > 0.0f ||
               multiply != 0xffffff || intermediate != 0 || !mask.empty() || stage_mask != 0;
    }
    void Set(const std::map<std::string, std::string> &attrs);
};

struct LayerCoverage {
    // Column-major stage-to-local affine transform. Clip/mask coordinates are
    // local to the effect group, so they follow its parent transforms.
    float inverse[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool clip = false;
    float rect[4] = {0, 0, 0, 0};
    uint32_t mask = 0;
    int mask_width = 0, mask_height = 0;
    // Stage masks (E-mote stencil composites) store coverage in the alpha
    // channel; file masks carry it in red*alpha.
    bool mask_alpha = false;
    bool Active() const { return clip || mask; }
};

// Runtime layer-effect driver supporting GLSL ES 1.00/3.00, Desktop GL 4.1 Core,
// D3D9 HLSL, and DX11 SM4/5 HLSL EffectProgramIR (UBOs / GLES2 flattened uniforms,
// independent SamplerState object pooling, SV_Position top-left stage coordinate
// calibration, lazy textureBack capture, multi-pass ping-pong, custom VS, MRT).
class LayerShaders {
public:
    using IncludeResolver =
        std::function<bool(const std::string &path, std::string &out_source)>;
    using AuxTextureResolver = std::function<uint32_t(const std::string &path)>;

    struct BackCaptureStats {
        uint64_t begin_calls = 0;
        uint64_t back_captures = 0;
        uint64_t back_allocations = 0;
    };

    void SetGlCaps(const GlCaps &caps);
    const GlCaps &Caps() const { return caps_; }
    void SetAuxTextureResolver(AuxTextureResolver resolver);

    bool Load(const std::string &id, const std::string &source);
    bool Load(const std::string &id, const std::string &source,
              const IncludeResolver &include_resolver,
              std::string *out_error = nullptr,
              const std::string &base_dir = {});
    void ReleaseGl();

    // True only when the active effect's shader actually samples textureBack.
    bool EffectUsesBack(const LayerEffect &effect) const;
    // Query whether depth's lazy back/capture FBOs have been allocated.
    bool HasBackSurfaceAllocated(size_t depth) const;
    const BackCaptureStats &Stats() const { return stats_; }
    void ResetStats() { stats_ = {}; }

    // Legacy 5-arg Begin defaults needs_back=true for backward compatibility.
    uint32_t Begin(size_t depth, int width, int height, uint32_t parent, bool parent_top_down);
    uint32_t Begin(size_t depth, int width, int height, uint32_t parent, bool parent_top_down,
                   bool needs_back);
    uint32_t Begin(size_t depth, int width, int height, uint32_t parent, bool parent_top_down,
                   const LayerEffect &effect);

    bool End(size_t depth, const LayerEffect &effect, uint32_t parent, bool parent_top_down,
             float opacity, const std::vector<std::pair<std::string, uint32_t>> &textures,
             const LayerCoverage &coverage = {},
             int parent_w = 0, int parent_h = 0, int stage_w = 0, int stage_h = 0,
             float time_sec = 0.0f);

private:
    struct SamplerDescHash {
        size_t operator()(const SamplerDesc &d) const noexcept;
    };

    struct UniformInfo {
        std::string key;
        std::vector<std::string> array_keys;
        int location = -1;
        int length = 0;
        uint32_t type = 0;
        int width = 1;
        bool is_sampler = false;
        bool is_int = false;
        bool is_bool = false;
        bool is_fore = false;
        bool is_back = false;
        bool is_mask = false;
    };

    struct CompiledCBuffer {
        CBufferBinding binding;
        uint32_t block_index = 0xFFFFFFFFu;
        std::vector<int> flat_locations;
    };

    struct CompiledTexture {
        TextureBinding binding;
        int location = -1;
    };

    struct CompiledPass {
        uint32_t gl = 0;
        bool vs_is_custom = false;
        bool uses_ubo = false;
        bool uses_sv_position = false;
        int num_mrt = 1;
        PassBlendState blend;
        int u_top_down = -1;
        int u_alpha = -1;
        int u_opacity = -1;
        int u_color_multiply = -1;
        int u_negative = -1;
        int u_grayscale = -1;
        int u_flip = -1;
        int u_sv_pos_scale = -1;
        int u_time = -1;
        int u_resolution = -1;
        int u_screen_size = -1;
        int u_tex_size = -1;
        int u_texture_fore = -1;
        int u_artc_fore = -1;
        int u_artc_mask = -1;
        int u_artc_stage = -1;
        int u_artc_inverse = -1;
        int u_artc_rect = -1;
        int u_artc_mask_size = -1;
        int u_artc_clip = -1;
        int u_artc_use_mask = -1;
        int u_artc_mask_alpha = -1;
        std::vector<CompiledCBuffer> cbuffers;
        std::vector<CompiledTexture> ir_textures;
        std::vector<UniformInfo> uniforms;
    };

    struct ProgramEntry {
        std::string source;
        std::string preprocessed_source;
        std::string base_dir;
        EffectProgramIR ir;
        bool has_ir = false;
        bool uses_back = false;
        bool gl_ready = false;
        int compiled_glsl_version = 0;
        std::vector<CompiledPass> passes;
    };

    struct Surface {
        uint32_t texture = 0;
        uint32_t fbo = 0;
    };

    struct Group {
        Surface raw;
        Surface fore;
        Surface back;
        Surface capture;
        std::vector<uint32_t> mrt_raw_textures;
        std::vector<uint32_t> mrt_fore_textures;
        int width = 0, height = 0;
        int back_width = 0, back_height = 0;
        bool back_captured = false;
    };

    GlCaps caps_{};
    bool caps_initialized_ = false;
    bool caps_explicit_ = false;
    QuadVertexStream quad_stream_;
    AuxTextureResolver aux_texture_resolver_;

    std::map<std::string, ProgramEntry> programs_;
    std::vector<Group> groups_;
    CompiledPass copy_{}, builtin_{}, coverage_{};
    uint32_t white_ = 0;
    int max_texture_units_ = 0;
    std::unordered_map<SamplerDesc, uint32_t, SamplerDescHash> sampler_pool_;
    std::vector<uint32_t> ubo_pool_;
    BackCaptureStats stats_{};

    // Reusable draw-path scratch buffers (allocation-free in steady state).
    std::vector<float> float_scratch_;
    std::vector<float> mat_scratch_;
    std::vector<int> int_scratch_;
    std::vector<uint8_t> ubo_scratch_;
    std::vector<int> bound_sampler_units_;

    void EnsureCaps();
    void EnsureWhiteTexture();
    bool EnsureGlHelpers();
    bool CompilePass(CompiledPass &out, const std::string &vs_src, const std::string &ps_src,
                     bool wrap, bool is_builtin, bool is_modern_ps,
                     const EffectPassIR *pass_ir, std::string *out_error);
    bool CompileEntryGl(ProgramEntry &entry, std::string *out_error);
    void DestroyEntryGl(ProgramEntry &entry);
    bool AllocateCore(Group &group, int width, int height);
    bool AllocateBack(Group &group, int width, int height);
    int EnsureMrtAttachments(Group &group, bool target_is_raw, int requested_mrt);
    void ReleaseGroupMrt(Group &group);
    uint32_t GetOrCreateSampler(const SamplerDesc &desc);
    uint32_t ResolveTextureRef(const std::string &ref,
                               const std::vector<std::pair<std::string, uint32_t>> &textures) const;
    void ResolveMemberNumbers(const CBufferMember &m, const LayerEffect &effect,
                              int stage_w, int stage_h, int tex_w, int tex_h,
                              float time_sec, std::vector<float> &out) const;
    void UploadPassCBuffers(const CompiledPass &pass, const LayerEffect &effect,
                            int stage_w, int stage_h, int tex_w, int tex_h,
                            float time_sec);
    void UnbindPassSamplers();
    void Quad(const CompiledPass &pass, uint32_t target_fbo, int width, int height,
              bool top_down, int stage_w = 0, int stage_h = 0);
};

} // namespace artc
