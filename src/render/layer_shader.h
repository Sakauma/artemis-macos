#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>
namespace artc {
struct LayerEffect {
    std::string shader, blend="normal", mask;
    bool negative=false;
    // 0 = off, 1 = full luminance; the builtin shader mixes by this weight so
    // E-mote's SetGrayscale can animate the desaturation.
    float grayscale=0.0f;
    uint32_t multiply=0xffffff;
    int intermediate=0;
    // Explicit owner-local extension, only a same-Z tie. Never inferred from
    // authored labels. Ancestor effect groups are indivisible.
    int paint=0;
    // Diagnostic membership flag; it does not select a pairwise comparator.
    bool emote_tree=false;
    // Explicit external scene ID and postorder rank. The child-before-own-art
    // ordering is a provisional compatibility policy, not a proven native rule.
    std::string emote_owner;
    int emote_order=-1;
    // Runtime sampled additive coord[2], ascending inside this owner/effect
    // boundary. This is not global Artemis layer Z and cannot cross owners.
    double emote_z=0;
    // E-mote stencil composite: the alpha of this stage-space mask texture is
    // multiplied into the layer (0 = no mask). Set through
    // Compositor::SetLayerStageMask / RenderStageMask, not through props.
    uint32_t stage_mask=0;
    std::map<std::string,std::string> parameters;
    bool Active() const {
        return !shader.empty() || blend!="normal" || negative || grayscale>0.0f ||
               multiply!=0xffffff || intermediate!=0 || !mask.empty() || stage_mask!=0;
    }
    void Set(const std::map<std::string,std::string>& attrs);
};
struct LayerCoverage {
    // Column-major stage-to-local affine transform. Clip/mask coordinates are
    // local to the effect group, so they follow its parent transforms.
    float inverse[9]={1,0,0,0,1,0,0,0,1};
    bool clip=false;
    float rect[4]={0,0,0,0};
    uint32_t mask=0;
    int mask_width=0,mask_height=0;
    // Stage masks (E-mote stencil composites) store coverage in the alpha
    // channel; file masks carry it in red*alpha.
    bool mask_alpha=false;
    bool Active() const {return clip || mask;}
};
// GLES2 implementation of the native mobile shader ABI. Intermediate surfaces
// use top-down texture coordinates; their RGB is premultiplied until resolved
// to the straight-alpha textureFore expected by game-authored GLSL programs.
class LayerShaders {
public:
    bool Load(const std::string& id,const std::string& source);
    void ReleaseGl();
    uint32_t Begin(size_t depth,int width,int height,uint32_t parent,bool parent_top_down);
    bool End(size_t depth,const LayerEffect& effect,uint32_t parent,bool parent_top_down,
             float opacity,const std::vector<std::pair<std::string,uint32_t>>& textures,const LayerCoverage& coverage={}, int parent_w = 0, int parent_h = 0, int stage_w = 0, int stage_h = 0);
private:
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
    };
    struct Program {
        uint32_t gl = 0;
        std::string source;
        int u_top_down = -1;
        int u_alpha = -1;
        int u_opacity = -1;
        int u_color_multiply = -1;
        int u_negative = -1;
        int u_grayscale = -1;
        int u_flip = -1;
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
        std::vector<UniformInfo> uniforms;
    };
    struct Surface { uint32_t texture=0,fbo=0; };
    struct Group { Surface raw,fore,back,capture;int width=0,height=0; };
    std::map<std::string,Program> programs_;
    std::vector<Group> groups_;
    Program copy_, builtin_, coverage_;
    uint32_t white_=0;
    int max_texture_units_=0;
    std::vector<float> float_scratch_;
    std::vector<int> int_scratch_;
    bool CompileProgram(Program& out,const std::string& source,bool wrap,bool is_builtin=false);
    bool Allocate(Group& group,int width,int height);
    void Quad(const Program& program,const Surface& target,int width,int height,bool top_down);
};
}
