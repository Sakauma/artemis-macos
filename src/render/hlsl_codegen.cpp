#include "render/hlsl_ast.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace artc {
namespace hlsl {
namespace {

std::string ToLower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string ToUpper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

uint32_t RoundUp(uint32_t v, uint32_t align) {
    if (align <= 1) return v;
    return ((v + align - 1) / align) * align;
}

// Sanitize HLSL identifiers that are reserved keywords in GLSL 410 Core / 300 es
// (e.g. `input`, `output`, `sample`, `filter`, `half`, `fixed`, `common`).
std::string SanitizeGlslIdent(const std::string &name) {
    static const std::unordered_set<std::string> kReserved = {
        "input", "output", "sample", "filter", "active", "common", "partition",
        "asm", "class", "union", "enum", "typedef", "template", "this",
        "resource", "goto", "inline", "noinline", "public", "extern",
        "external", "interface", "long", "short", "half", "fixed", "unsigned",
        "superp", "sizeof", "cast", "namespace", "using", "subroutine",
        "patch", "coherent", "restrict", "readonly", "writeonly", "shared",
        "buffer", "hvec2", "hvec3", "hvec4", "fvec2", "fvec3", "fvec4",
    };
    if (kReserved.count(name) > 0) {
        return "hlsl_" + name;
    }
    return name;
}

ScalarType BaseToScalarType(BaseType b) {
    switch (b) {
    case BaseType::Int: return ScalarType::Int;
    case BaseType::UInt: return ScalarType::UInt;
    case BaseType::Bool: return ScalarType::Bool;
    default: return ScalarType::Float;
    }
}

bool IsSwizzleIdent(const std::string &s) {
    if (s.empty() || s.size() > 4) return false;
    bool xyzw = true, rgba = true;
    for (char c : s) {
        if (c != 'x' && c != 'y' && c != 'z' && c != 'w') xyzw = false;
        if (c != 'r' && c != 'g' && c != 'b' && c != 'a') rgba = false;
    }
    return xyzw || rgba;
}

// Parse `: packoffset(cN[.xyzw])` into byte offset. Returns false if invalid.
bool ParsePackOffsetBytes(const std::string &po, uint32_t &out_bytes) {
    if (po.empty() || (po[0] != 'c' && po[0] != 'C')) return false;
    const size_t dot = po.find('.');
    const std::string reg_str = po.substr(1, dot == std::string::npos ? std::string::npos : dot - 1);
    if (reg_str.empty()) return false;
    const uint32_t reg = static_cast<uint32_t>(std::strtoul(reg_str.c_str(), nullptr, 10));
    uint32_t comp = 0;
    if (dot != std::string::npos && dot + 1 < po.size()) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(po[dot + 1])));
        if (ch == 'x' || ch == 'r') comp = 0;
        else if (ch == 'y' || ch == 'g') comp = 4;
        else if (ch == 'z' || ch == 'b') comp = 8;
        else if (ch == 'w' || ch == 'a') comp = 12;
        else return false;
    }
    out_bytes = reg * 16 + comp;
    return true;
}

int ParseRegisterNumber(const std::string &reg, char expected_prefix) {
    if (reg.size() < 2) return -1;
    const char p = static_cast<char>(std::tolower(static_cast<unsigned char>(reg[0])));
    if (p != expected_prefix) return -1;
    return std::atoi(reg.c_str() + 1);
}

// Operator precedence table for minimal-parenthesis expression formatting.
int BinaryPrecedence(const std::string &op) {
    if (op == "||") return 2;
    if (op == "&&") return 3;
    if (op == "|") return 4;
    if (op == "^") return 5;
    if (op == "&") return 6;
    if (op == "==" || op == "!=") return 7;
    if (op == "<" || op == "<=" || op == ">" || op == ">=") return 8;
    if (op == "<<" || op == ">>") return 9;
    if (op == "+" || op == "-") return 10;
    if (op == "*" || op == "/" || op == "%") return 11;
    return 1;
}

// Parse semantic into base name and index: "TEXCOORD2" -> ("TEXCOORD", 2), "COLOR" -> ("COLOR", 0).
void SplitSemantic(const std::string &raw, std::string &base_upper, int &index) {
    base_upper = ToUpper(raw);
    index = 0;
    size_t i = base_upper.size();
    while (i > 0 && std::isdigit(static_cast<unsigned char>(base_upper[i - 1]))) --i;
    if (i < base_upper.size()) {
        index = std::atoi(base_upper.c_str() + i);
        base_upper.resize(i);
    }
}

struct Symbol {
    enum class Kind : uint8_t {
        Local,
        Param,
        GlobalUniform,
        GlobalConst,
        GlobalStatic,
        CBufferMember,
        Texture,
        Sampler,
    };
    std::string name;
    std::string glsl_name;
    Type type;
    Kind kind = Kind::Local;
    std::string semantic;
};

struct TextureInfo {
    std::string name;
    Type type;
    int reg_t = -1;
    TextureRole role = TextureRole::Custom;
};

struct SamplerInfo {
    std::string name;
    bool is_d3d9 = false;
    int reg_s = -1;
    SamplerDesc desc;
    std::string bound_texture;
};

struct GlobalVarInfo {
    const VarDecl *decl = nullptr;
    size_t var_index = 0;
};

struct LaidOutCBuffer {
    CBufferBinding binding;
    // Ordered list of GLSL declarations to emit inside layout(std140) uniform { ... }.
    std::vector<std::string> glsl_fields;
    // Member flat names for GLES2 (!has_ubo) mode.
    struct FlatDecl {
        Type type;
        std::string hlsl_name;
        std::string glsl_name;
        bool is_array = false;
        int array_len = 0;
    };
    std::vector<FlatDecl> flat_decls;
};

// Map D3D9 Artemis sampler aliases (`samplerFore` -> `textureFore`, etc.).
std::string MapD3d9SamplerToTextureName(const std::string &sname,
                                        const std::unordered_map<std::string, TextureInfo> &textures) {
    if (textures.count(sname) > 0) return sname;
    static const char *const kSlots[] = {"Fore", "Back", "Mask", "User"};
    for (const char *slot : kSlots) {
        if (sname == std::string("sampler") + slot) {
            return std::string("texture") + slot;
        }
    }
    return sname;
}

TextureRole InferTextureRole(const std::string &name, int reg_t, bool has_explicit_fore) {
    const std::string low = ToLower(name);
    if (low == "texturefore" || low == "samplerfore" || low == "texfore" || low == "foretexture") {
        return TextureRole::Fore;
    }
    if (low == "textureback" || low == "samplerback" || low == "texback" || low == "backtexture") {
        return TextureRole::Back;
    }
    if (low == "texturemask" || low == "samplermask" || low == "texmask" || low == "masktexture") {
        return TextureRole::Mask;
    }
    if (low == "textureuser" || low == "sampleruser" || low == "texuser" || low == "usertexture") {
        return TextureRole::User;
    }
    if (reg_t == 0 && !has_explicit_fore) {
        return TextureRole::Fore;
    }
    return TextureRole::Custom;
}

// Collect function names called inside an AST subtree (for per-pass reachability).
void CollectCalledNamesExpr(const Expr *e, std::unordered_set<std::string> &out) {
    if (!e) return;
    if (e->kind == Expr::Kind::Call && e->lhs && e->lhs->kind == Expr::Kind::Ident) {
        out.insert(e->lhs->text);
    }
    CollectCalledNamesExpr(e->lhs.get(), out);
    CollectCalledNamesExpr(e->rhs.get(), out);
    CollectCalledNamesExpr(e->cond.get(), out);
    for (const auto &a : e->args) CollectCalledNamesExpr(a.get(), out);
}

void CollectCalledNamesStmt(const Stmt *s, std::unordered_set<std::string> &out) {
    if (!s) return;
    switch (s->kind) {
    case Stmt::Kind::Block:
        for (const auto &sub : s->stmts) CollectCalledNamesStmt(sub.get(), out);
        break;
    case Stmt::Kind::VarDecl:
        for (const auto &v : s->var_decl.vars) CollectCalledNamesExpr(v.init.get(), out);
        break;
    case Stmt::Kind::Expr:
    case Stmt::Kind::Return:
        CollectCalledNamesExpr(s->expr.get(), out);
        break;
    case Stmt::Kind::If:
        CollectCalledNamesExpr(s->expr.get(), out);
        CollectCalledNamesStmt(s->then_branch.get(), out);
        CollectCalledNamesStmt(s->else_branch.get(), out);
        break;
    case Stmt::Kind::For:
        CollectCalledNamesStmt(s->for_init.get(), out);
        CollectCalledNamesExpr(s->expr.get(), out);
        CollectCalledNamesExpr(s->for_step.get(), out);
        CollectCalledNamesStmt(s->then_branch.get(), out);
        break;
    case Stmt::Kind::While:
    case Stmt::Kind::DoWhile:
        CollectCalledNamesExpr(s->expr.get(), out);
        CollectCalledNamesStmt(s->then_branch.get(), out);
        break;
    case Stmt::Kind::Switch:
        CollectCalledNamesExpr(s->expr.get(), out);
        for (const auto &c : s->cases) {
            CollectCalledNamesExpr(c.value.get(), out);
            for (const auto &sub : c.stmts) CollectCalledNamesStmt(sub.get(), out);
        }
        break;
    default:
        break;
    }
}

class GlslCompiler {
public:
    GlslCompiler(const TranslationUnit &unit, const CodegenTarget &target)
        : unit_(unit), target_(target) {}

    bool Compile(EffectProgramIR &out_ir, std::string &out_error) {
        out_ir = EffectProgramIR{};
        out_ir.source_language =
            unit_.has_dx11_features ? ShaderLanguage::HlslDx11 : ShaderLanguage::HlslD3d9;

        IndexUnit();
        if (!err_.empty()) {
            out_error = err_;
            return false;
        }

        // Determine passes to compile.
        struct PlannedPass {
            std::string pass_name;
            std::string vs_entry;
            std::string ps_entry;
            bool vs_is_custom = false;
            PassBlendState blend;
        };
        std::vector<PlannedPass> planned;

        if (!techniques_.empty()) {
            // Prefer technique11/technique10 if present, otherwise first technique.
            const TechniqueDecl *chosen = techniques_[0];
            for (const auto *t : techniques_) {
                if (t->is_dx11) { chosen = t; break; }
            }
            out_ir.technique_name = chosen->name;
            for (const auto &p : chosen->passes) {
                PlannedPass pp;
                pp.pass_name = p.name;
                pp.ps_entry = p.ps_entry;
                pp.vs_entry = p.vs_entry;
                pp.blend = p.blend;
                // Only treat VS as custom when the pass explicitly compiles a VS
                // defined in this file (and not in legacy D3D9 TranslateHlslToGlsl mode).
                if (!target_.legacy_translate_mode && !pp.vs_entry.empty() &&
                    functions_.count(pp.vs_entry) > 0) {
                    const std::string low_prof = ToLower(p.vs_profile);
                    const bool is_dx11_vs = (chosen->is_dx11 || low_prof.rfind("vs_4", 0) == 0 ||
                                             low_prof.rfind("vs_5", 0) == 0);
                    if (is_dx11_vs || !IsTrivialD3d9Vs(functions_.at(pp.vs_entry))) {
                        pp.vs_is_custom = true;
                    }
                }
                if (pp.ps_entry.empty()) {
                    pp.ps_entry = DiscoverDefaultPsEntry();
                }
                planned.push_back(std::move(pp));
            }
        }

        if (planned.empty()) {
            PlannedPass pp;
            pp.pass_name = "Pass0";
            pp.ps_entry = DiscoverDefaultPsEntry();
            if (pp.ps_entry.empty()) {
                out_error = "HLSL compile error: no pixel shader entry point found";
                return false;
            }
            // If standalone DX11 shader defines a custom VS feeding extra varyings
            // beyond TEXCOORD0/TEXCOORD1, link it automatically.
            if (!target_.legacy_translate_mode) {
                const std::string vs_candidate = DiscoverDefaultVsEntry(pp.ps_entry);
                if (!vs_candidate.empty() && PsNeedsCustomVs(*functions_.at(pp.ps_entry))) {
                    pp.vs_entry = vs_candidate;
                    pp.vs_is_custom = true;
                }
            }
            planned.push_back(std::move(pp));
        }

        // Compile each pass.
        for (const auto &pp : planned) {
            if (functions_.count(pp.ps_entry) == 0) {
                out_error = "HLSL compile error: pixel shader entry point '" + pp.ps_entry +
                            "' not found";
                return false;
            }
            EffectPassIR pass_ir;
            pass_ir.pass_name = pp.pass_name;
            pass_ir.ps_entry = pp.ps_entry;
            pass_ir.vs_entry = pp.vs_is_custom ? pp.vs_entry : std::string();
            pass_ir.vs_is_custom = pp.vs_is_custom;
            pass_ir.blend = pp.blend;
            pass_ir.uses_ubo = target_.has_ubo && !cbuffers_.empty();
            pass_ir.target_glsl_version = EffectiveGlslVersion();

            if (!CompilePass(pp.vs_is_custom ? functions_.at(pp.vs_entry) : nullptr,
                             functions_.at(pp.ps_entry), pass_ir)) {
                out_error = err_;
                return false;
            }
            if (pass_ir.uses_back) out_ir.uses_back = true;
            if (pass_ir.uses_sv_position) out_ir.uses_sv_position = true;
            if (pass_ir.num_mrt > out_ir.max_mrt) out_ir.max_mrt = pass_ir.num_mrt;
            out_ir.passes.push_back(std::move(pass_ir));
        }
        return true;
    }

private:
    const TranslationUnit &unit_;
    const CodegenTarget &target_;
    std::string err_;

    // Indexed declarations across translation unit.
    std::vector<const StructDecl *> struct_order_;
    std::unordered_map<std::string, const StructDecl *> structs_;
    std::vector<LaidOutCBuffer> cbuffers_;
    std::unordered_map<std::string, std::string> cbuffer_member_flat_name_;
    std::unordered_map<std::string, Type> cbuffer_member_type_;
    std::unordered_map<std::string, TextureInfo> textures_;
    std::vector<std::string> texture_order_;
    std::unordered_map<std::string, SamplerInfo> samplers_;
    std::vector<std::string> sampler_order_;
    std::vector<GlobalVarInfo> global_vars_;
    std::unordered_map<std::string, const FunctionDecl *> functions_;
    std::vector<const FunctionDecl *> func_order_;
    std::vector<const TechniqueDecl *> techniques_;

    // Per-stage compilation state.
    bool modern_glsl_ = false;
    bool in_vertex_stage_ = false;
    bool in_entry_func_ = false;
    bool entry_returns_void_ = false;
    Type entry_return_type_;
    std::string entry_return_semantic_;
    std::vector<std::pair<std::string, int>> entry_out_color_params_; // (var_name, target_idx)
    struct VsOutParam {
        std::string glsl_name;
        Type type;
        std::string semantic;
    };
    std::vector<VsOutParam> vs_out_params_;
    std::vector<std::unordered_map<std::string, Symbol>> scopes_;

    // Tracked resources used by the current pass.
    std::vector<TextureBinding> pass_textures_;
    std::unordered_map<std::string, size_t> pass_tex_key_to_idx_; // "tex\0sampler" -> idx
    std::unordered_map<std::string, size_t> pass_tex_first_idx_;  // "tex" -> first idx
    bool pass_uses_back_ = false;
    bool pass_uses_sv_pos_ = false;
    int pass_num_mrt_ = 1;
    std::unordered_map<std::string, Type> ps_in_varyings_;   // varying_name -> glsl type
    std::vector<std::string> ps_in_varying_order_;
    std::unordered_map<std::string, Type> vs_out_varyings_;  // varying_name -> glsl type
    std::vector<std::string> vs_out_varying_order_;
    bool needs_row_helper_[5] = {false, false, false, false, false};
    bool needs_mat_from_rows_[5] = {false, false, false, false, false};
    std::vector<std::string> gles2_array_inits_;

    int EffectiveGlslVersion() const {
        if (target_.is_core_profile) {
            return target_.glsl_version >= 150 ? target_.glsl_version : 410;
        }
        if (target_.is_es3) return 300;
        return 100;
    }

    void Error(int line, const std::string &msg) {
        if (err_.empty()) {
            err_ = "HLSL compile error (line " + std::to_string(line) + "): " + msg;
        }
    }

    // ---- Indexing & std140 layout ----

    std::string GlslTypeName(const Type &t) const {
        if (t.base == BaseType::Void) return "void";
        if (t.base == BaseType::Struct) return t.struct_name;
        if (t.base == BaseType::Texture2D) {
            if (modern_glsl_) {
                if (t.sample_base == BaseType::UInt) return "usampler2D";
                if (t.sample_base == BaseType::Int) return "isampler2D";
            }
            return "sampler2D";
        }
        if (t.base == BaseType::Sampler || t.base == BaseType::SamplerState) {
            return "sampler2D";
        }
        BaseType b = t.base;
        // GLES2 GLSL 100 has no uint/uvecN; degrade cleanly to int/ivecN.
        if (!modern_glsl_ && b == BaseType::UInt) b = BaseType::Int;

        if (t.rows > 1 && t.cols > 1) {
            // Approach A: HLSL floatRxC (R rows, C cols) -> GLSL matCxR (C cols, R rows).
            if (t.rows == t.cols) {
                return "mat" + std::to_string(t.cols);
            }
            if (!modern_glsl_) {
                return "mat" + std::to_string(std::max(t.rows, t.cols));
            }
            return "mat" + std::to_string(t.cols) + "x" + std::to_string(t.rows);
        }
        if (t.cols > 1) {
            const char *prefix = "";
            if (b == BaseType::Int) prefix = "i";
            else if (b == BaseType::UInt) prefix = "u";
            else if (b == BaseType::Bool) prefix = "b";
            return std::string(prefix) + "vec" + std::to_string(t.cols);
        }
        switch (b) {
        case BaseType::Bool: return "bool";
        case BaseType::Int: return "int";
        case BaseType::UInt: return "uint";
        default: return "float";
        }
    }

    // Compute std140 alignment, size, matrix_stride, and array_stride for a Type.
    void ComputeStd140Layout(const Type &t, uint32_t &out_align, uint32_t &out_size,
                             uint32_t &out_mat_stride, uint32_t &out_arr_stride) const {
        out_mat_stride = 0;
        out_arr_stride = 0;
        uint32_t elem_align = 4;
        uint32_t elem_size = 4;

        if (t.base == BaseType::Struct) {
            auto it = structs_.find(t.struct_name);
            if (it != structs_.end()) {
                uint32_t cur = 0;
                uint32_t max_a = 16;
                for (const auto &f : it->second->fields) {
                    Type ft = f.type;
                    if (f.is_array) {
                        ft.is_array = true;
                        ft.array_len = static_cast<uint32_t>(std::max(1, f.array_len));
                    }
                    uint32_t fa = 4, fs = 4, fms = 0, fas = 0;
                    ComputeStd140Layout(ft, fa, fs, fms, fas);
                    max_a = std::max(max_a, fa);
                    cur = RoundUp(cur, fa) + fs;
                }
                elem_align = RoundUp(max_a, 16);
                elem_size = RoundUp(cur, elem_align);
            } else {
                elem_align = 16;
                elem_size = 16;
            }
        } else if (t.rows > 1 && t.cols > 1) {
            // Native GLSL column-major matrix: C columns, each vec4-aligned (16 bytes).
            elem_align = 16;
            out_mat_stride = 16;
            elem_size = static_cast<uint32_t>(t.cols) * 16u;
        } else if (t.cols == 4) {
            elem_align = 16;
            elem_size = 16;
        } else if (t.cols == 3) {
            elem_align = 16;
            elem_size = 12;
        } else if (t.cols == 2) {
            elem_align = 8;
            elem_size = 8;
        } else {
            elem_align = 4;
            elem_size = 4;
        }

        if (t.is_array) {
            const uint32_t len = std::max<uint32_t>(1, t.array_len);
            out_arr_stride = RoundUp(elem_size, 16);
            out_align = RoundUp(elem_align, 16);
            out_size = len * out_arr_stride;
        } else {
            out_align = elem_align;
            out_size = elem_size;
        }
    }

    // Flatten a cbuffer member (including structs and struct arrays) into CBufferMember leaves.
    void AppendCBufferMembers(const std::string &cb_name, const std::string &member_name,
                              const std::string &flat_name, const Type &t, uint32_t base_offset,
                              std::vector<CBufferMember> &out_members) const {
        if (t.base == BaseType::Struct) {
            auto it = structs_.find(t.struct_name);
            if (it == structs_.end()) return;
            uint32_t elem_a = 16, elem_s = 16, elem_ms = 0, elem_as = 0;
            Type single = t;
            single.is_array = false;
            single.array_len = 0;
            ComputeStd140Layout(single, elem_a, elem_s, elem_ms, elem_as);
            const uint32_t stride = RoundUp(elem_s, 16);
            const uint32_t count = t.is_array ? std::max<uint32_t>(1, t.array_len) : 1u;

            for (uint32_t idx = 0; idx < count; ++idx) {
                const std::string prefix = t.is_array
                                               ? (member_name + "[" + std::to_string(idx) + "]")
                                               : member_name;
                const std::string flat_prefix = t.is_array
                                                    ? (flat_name + "[" + std::to_string(idx) + "]")
                                                    : flat_name;
                uint32_t cur = base_offset + idx * stride;
                for (const auto &f : it->second->fields) {
                    Type ft = f.type;
                    if (f.is_array) {
                        ft.is_array = true;
                        ft.array_len = static_cast<uint32_t>(std::max(1, f.array_len));
                    }
                    uint32_t fa = 4, fs = 4, fms = 0, fas = 0;
                    ComputeStd140Layout(ft, fa, fs, fms, fas);
                    cur = RoundUp(cur, fa);
                    AppendCBufferMembers(cb_name, prefix + "." + f.name,
                                         flat_prefix + "." + f.name, ft, cur, out_members);
                    cur += fs;
                }
            }
            return;
        }

        uint32_t align = 4, size = 4, mat_stride = 0, arr_stride = 0;
        ComputeStd140Layout(t, align, size, mat_stride, arr_stride);

        CBufferMember m;
        m.name = member_name;
        m.qualified_name = cb_name + "." + member_name;
        m.glsl_name = flat_name;
        m.offset = base_offset;
        m.size = size;
        m.matrix_stride = mat_stride;
        m.array_stride = t.is_array ? arr_stride : 0u;
        m.array_len = t.is_array ? std::max<uint32_t>(1, t.array_len) : 1u;
        m.scalar_type = BaseToScalarType(t.base);
        m.rows = t.rows;
        m.cols = t.cols;
        m.row_major = t.row_major;
        out_members.push_back(std::move(m));
    }

    void LayoutCBuffer(const CBufferDecl &cb, uint32_t binding_point,
                       std::unordered_set<std::string> &used_flat_names,
                       const std::unordered_set<std::string> &reserved_names) {
        LaidOutCBuffer out;
        out.binding.name = cb.name;
        out.binding.reg_b = cb.reg_b;
        out.binding.binding_point = binding_point;

        // Avoid GLSL block name collisions with structs/functions/variables.
        std::string bname = cb.name;
        if (bname.empty() || bname[0] == '$' || reserved_names.count(bname) > 0) {
            std::string clean = cb.name;
            for (char &c : clean) {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') c = '_';
            }
            bname = "artc_cb_" + clean;
        }
        out.binding.block_name = bname;

        struct Item {
            Type type;
            std::string name;
            bool is_array = false;
            int array_len = 0;
            bool has_packoffset = false;
            uint32_t packoffset_bytes = 0;
            size_t order = 0;
        };
        std::vector<Item> items;
        size_t ord = 0;
        for (const auto &vd : cb.members) {
            for (const auto &d : vd.vars) {
                Item it;
                it.type = vd.type;
                if (d.is_array) {
                    it.is_array = true;
                    it.array_len = std::max(1, d.array_len);
                    it.type.is_array = true;
                    it.type.array_len = static_cast<uint32_t>(it.array_len);
                }
                it.name = d.name;
                it.order = ord++;
                if (!d.packoffset.empty()) {
                    uint32_t po = 0;
                    if (!ParsePackOffsetBytes(d.packoffset, po)) {
                        Error(d.line, "invalid packoffset '" + d.packoffset + "' on " + d.name);
                        return;
                    }
                    it.has_packoffset = true;
                    it.packoffset_bytes = po;
                }
                items.push_back(std::move(it));
            }
        }

        // If any member uses packoffset, sort explicit packoffset items by byte offset
        // while preserving sequential placement for unannotated trailing items.
        bool any_po = false;
        for (const auto &it : items) {
            if (it.has_packoffset) { any_po = true; break; }
        }
        if (any_po) {
            // Assign tentative offsets in declaration order, then sort by offset.
            uint32_t cursor = 0;
            for (auto &it : items) {
                uint32_t a = 4, s = 4, ms = 0, as = 0;
                ComputeStd140Layout(it.type, a, s, ms, as);
                if (!it.has_packoffset) {
                    it.packoffset_bytes = RoundUp(cursor, a);
                    it.has_packoffset = true;
                }
                cursor = it.packoffset_bytes + s;
            }
            std::stable_sort(items.begin(), items.end(), [](const Item &x, const Item &y) {
                if (x.packoffset_bytes != y.packoffset_bytes) {
                    return x.packoffset_bytes < y.packoffset_bytes;
                }
                return x.order < y.order;
            });
        }

        uint32_t gl_cursor = 0;
        int pad_id = 0;
        for (const auto &it : items) {
            uint32_t align = 4, size = 4, mat_stride = 0, arr_stride = 0;
            ComputeStd140Layout(it.type, align, size, mat_stride, arr_stride);

            const uint32_t natural = RoundUp(gl_cursor, align);
            uint32_t desired = natural;
            if (it.has_packoffset && it.packoffset_bytes > natural) {
                desired = RoundUp(it.packoffset_bytes, align);
            }

            // Emit explicit std140 padding fields ONLY when packoffset skips past
            // the natural std140 offset, keeping GPU offsets byte-exact.
            if (desired > natural) {
                while (gl_cursor < desired) {
                    const uint32_t rem = desired - gl_cursor;
                    if ((gl_cursor % 16) == 0 && rem >= 16) {
                        out.glsl_fields.push_back("vec4 _artc_pad" + std::to_string(pad_id++) + ";");
                        gl_cursor += 16;
                    } else {
                        out.glsl_fields.push_back("float _artc_pad" + std::to_string(pad_id++) + ";");
                        gl_cursor += 4;
                    }
                }
            }
            const uint32_t actual_offset = desired;

            const std::string safe_member = SanitizeGlslIdent(it.name);
            // Disambiguate flat uniform name if colliding across cbuffers.
            std::string flat_name = safe_member;
            if (used_flat_names.count(flat_name) > 0) {
                flat_name = SanitizeGlslIdent(cb.name + "_" + it.name);
            }
            used_flat_names.insert(flat_name);
            cbuffer_member_flat_name_[it.name] = flat_name;
            cbuffer_member_type_[it.name] = it.type;

            // GLSL field declaration inside UBO (always native column-major matN).
            Type emit_ty = it.type;
            emit_ty.is_array = false;
            std::string decl = GlslTypeName(emit_ty) + " " + safe_member;
            if (it.is_array) decl += "[" + std::to_string(it.array_len) + "]";
            decl += ";";
            out.glsl_fields.push_back(std::move(decl));
            out.flat_decls.push_back({it.type, it.name, flat_name, it.is_array, it.array_len});

            AppendCBufferMembers(cb.name, it.name, flat_name, it.type, actual_offset,
                                 out.binding.members);
            gl_cursor = actual_offset + size;
        }

        out.binding.byte_size = RoundUp(gl_cursor, 16);
        cbuffers_.push_back(std::move(out));
    }

    void IndexUnit() {
        modern_glsl_ = target_.is_core_profile || target_.is_es3 || target_.glsl_version >= 300;

        // First collect structs, functions, global names, textures, samplers, techniques.
        std::unordered_set<std::string> reserved_block_names;
        bool has_explicit_fore = false;

        for (const auto &d : unit_.decls) {
            if (d.kind == TopLevelDecl::Kind::Struct) {
                struct_order_.push_back(&d.struct_decl);
                structs_[d.struct_decl.name] = &d.struct_decl;
                reserved_block_names.insert(d.struct_decl.name);
            } else if (d.kind == TopLevelDecl::Kind::Function) {
                if (d.func_decl.has_body || functions_.count(d.func_decl.name) == 0) {
                    functions_[d.func_decl.name] = &d.func_decl;
                }
                if (d.func_decl.has_body) func_order_.push_back(&d.func_decl);
                reserved_block_names.insert(d.func_decl.name);
            } else if (d.kind == TopLevelDecl::Kind::Technique) {
                techniques_.push_back(&d.tech_decl);
            } else if (d.kind == TopLevelDecl::Kind::GlobalVar) {
                const auto &vd = d.var_decl;
                for (size_t i = 0; i < vd.vars.size(); ++i) {
                    const auto &v = vd.vars[i];
                    reserved_block_names.insert(v.name);
                    if (vd.type.IsTexture()) {
                        const std::string low = ToLower(v.name);
                        if (low == "texturefore" || low == "texfore" || low == "foretexture") {
                            has_explicit_fore = true;
                        }
                    }
                }
            }
        }

        // Index textures, samplers, and remaining globals.
        for (const auto &d : unit_.decls) {
            if (d.kind != TopLevelDecl::Kind::GlobalVar) continue;
            const auto &vd = d.var_decl;
            for (size_t i = 0; i < vd.vars.size(); ++i) {
                const auto &v = vd.vars[i];
                if (vd.type.IsTexture()) {
                    TextureInfo ti;
                    ti.name = v.name;
                    ti.type = vd.type;
                    ti.reg_t = ParseRegisterNumber(v.reg_slot, 't');
                    ti.role = InferTextureRole(ti.name, ti.reg_t, has_explicit_fore);
                    textures_[ti.name] = ti;
                    texture_order_.push_back(ti.name);
                } else if (vd.type.IsSampler()) {
                    SamplerInfo si;
                    si.name = v.name;
                    si.is_d3d9 = (vd.type.base == BaseType::Sampler);
                    si.reg_s = ParseRegisterNumber(v.reg_slot, 's');
                    si.desc = vd.sampler_desc;
                    si.bound_texture = vd.bound_texture_name;
                    samplers_[si.name] = si;
                    sampler_order_.push_back(si.name);
                    if (si.is_d3d9) {
                        const std::string tname = !si.bound_texture.empty()
                                                      ? si.bound_texture
                                                      : MapD3d9SamplerToTextureName(si.name, textures_);
                        if (textures_.count(tname) == 0) {
                            TextureInfo ti;
                            ti.name = tname;
                            ti.type.base = BaseType::Texture2D;
                            ti.reg_t = si.reg_s;
                            ti.role = InferTextureRole(tname, ti.reg_t, has_explicit_fore);
                            textures_[ti.name] = ti;
                            texture_order_.push_back(ti.name);
                        }
                    }
                } else {
                    global_vars_.push_back({&vd, i});
                }
            }
        }

        // Layout cbuffers in declaration order, assigning unique UBO binding points.
        std::unordered_set<uint32_t> used_bindings;
        std::unordered_set<std::string> used_flat_names;
        for (const auto &d : unit_.decls) {
            if (d.kind != TopLevelDecl::Kind::CBuffer) continue;
            uint32_t bp = 0;
            if (d.cbuffer_decl.reg_b >= 0 &&
                used_bindings.count(static_cast<uint32_t>(d.cbuffer_decl.reg_b)) == 0) {
                bp = static_cast<uint32_t>(d.cbuffer_decl.reg_b);
            } else {
                while (used_bindings.count(bp) > 0) ++bp;
            }
            used_bindings.insert(bp);
            LayoutCBuffer(d.cbuffer_decl, bp, used_flat_names, reserved_block_names);
            if (!err_.empty()) return;
        }
    }

    bool StructHasSemanticPrefix(const std::string &struct_name, const char *prefix) const {
        auto it = structs_.find(struct_name);
        if (it == structs_.end()) return false;
        for (const auto &f : it->second->fields) {
            std::string sb;
            int idx = 0;
            SplitSemantic(f.semantic, sb, idx);
            if (sb == prefix) return true;
        }
        return false;
    }

    bool IsPixelEntryCandidate(const FunctionDecl &fn) const {
        if (!fn.has_body) return false;
        std::string rb;
        int ridx = 0;
        SplitSemantic(fn.return_semantic, rb, ridx);
        if (rb == "SV_TARGET" || rb == "COLOR") return true;
        if (fn.return_type.base == BaseType::Struct &&
            (StructHasSemanticPrefix(fn.return_type.struct_name, "SV_TARGET") ||
             StructHasSemanticPrefix(fn.return_type.struct_name, "COLOR"))) {
            return true;
        }
        for (const auto &p : fn.params) {
            if (p.is_out || p.is_inout) {
                std::string pb;
                int pidx = 0;
                SplitSemantic(p.semantic, pb, pidx);
                if (pb == "SV_TARGET" || pb == "COLOR") return true;
            }
        }
        return false;
    }

    std::string DiscoverDefaultPsEntry() const {
        // 1. Prefer semantic-annotated pixel shaders named ps / PS / PSMain / ps_main / main.
        static const char *const kPreferred[] = {"ps", "PS", "PSMain", "ps_main", "psMain", "main"};
        for (const char *name : kPreferred) {
            auto it = functions_.find(name);
            if (it != functions_.end() && it->second->has_body &&
                IsPixelEntryCandidate(*it->second)) {
                return name;
            }
        }
        // 2. Any semantic-annotated pixel entry function.
        for (const auto *fn : func_order_) {
            if (IsPixelEntryCandidate(*fn)) return fn->name;
        }
        // 3. Fallback: function named ps / PSMain / main even without explicit semantic.
        for (const char *name : kPreferred) {
            auto it = functions_.find(name);
            if (it != functions_.end() && it->second->has_body) return name;
        }
        return {};
    }

    std::string DiscoverDefaultVsEntry(const std::string &ps_entry) const {
        for (const auto *fn : func_order_) {
            if (fn->name == ps_entry) continue;
            std::string rb;
            int ridx = 0;
            SplitSemantic(fn->return_semantic, rb, ridx);
            if (rb == "SV_POSITION" || rb == "POSITION") return fn->name;
            if (fn->return_type.base == BaseType::Struct &&
                (StructHasSemanticPrefix(fn->return_type.struct_name, "SV_POSITION") ||
                 StructHasSemanticPrefix(fn->return_type.struct_name, "POSITION"))) {
                return fn->name;
            }
        }
        return {};
    }

    bool PsNeedsCustomVs(const FunctionDecl &ps_fn) const {
        auto check_sem = [](const std::string &sem) {
            std::string b;
            int idx = 0;
            SplitSemantic(sem, b, idx);
            if (b == "TEXCOORD" && idx >= 2) return true;
            if (b == "COLOR") return true;
            return false;
        };
        for (const auto &p : ps_fn.params) {
            if (p.is_out) continue;
            if (check_sem(p.semantic)) return true;
            if (p.type.base == BaseType::Struct) {
                auto it = structs_.find(p.type.struct_name);
                if (it != structs_.end()) {
                    for (const auto &f : it->second->fields) {
                        if (check_sem(f.semantic)) return true;
                    }
                }
            }
        }
        return false;
    }

    bool IsTrivialD3d9Vs(const FunctionDecl *vs_fn) const {
        if (!vs_fn) return true;
        // D3D9 template VS named "vs" that doesn't define custom TEXCOORD2+ outputs.
        if (ToLower(vs_fn->name) == "vs" && !unit_.has_dx11_features) return true;
        return false;
    }

    // ---- Scoped symbol table ----

    void PushScope() { scopes_.emplace_back(); }
    void PopScope() { if (scopes_.size() > 1) scopes_.pop_back(); }

    void DefineSymbol(const Symbol &sym) {
        scopes_.back()[sym.name] = sym;
    }

    const Symbol *LookupSymbol(const std::string &name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) return &f->second;
        }
        return nullptr;
    }

    void PopulateGlobalScope() {
        scopes_.clear();
        PushScope();
        for (const auto &cb : cbuffers_) {
            for (const auto &fd : cb.flat_decls) {
                Symbol s;
                s.name = fd.hlsl_name;
                s.glsl_name = target_.has_ubo ? SanitizeGlslIdent(fd.hlsl_name) : fd.glsl_name;
                s.type = fd.type;
                s.kind = Symbol::Kind::CBufferMember;
                DefineSymbol(s);
            }
        }
        for (const auto &kv : textures_) {
            Symbol s;
            s.name = kv.second.name;
            s.glsl_name = kv.second.name;
            s.type = kv.second.type;
            s.kind = Symbol::Kind::Texture;
            DefineSymbol(s);
        }
        for (const auto &kv : samplers_) {
            Symbol s;
            s.name = kv.second.name;
            s.glsl_name = kv.second.name;
            s.type.base = kv.second.is_d3d9 ? BaseType::Sampler : BaseType::SamplerState;
            s.kind = Symbol::Kind::Sampler;
            DefineSymbol(s);
        }
        for (const auto &gv : global_vars_) {
            const auto &v = gv.decl->vars[gv.var_index];
            Symbol s;
            s.name = v.name;
            s.glsl_name = SanitizeGlslIdent(v.name);
            s.type = gv.decl->type;
            if (v.is_array) {
                s.type.is_array = true;
                s.type.array_len = static_cast<uint32_t>(std::max(1, v.array_len));
            }
            if (gv.decl->is_const) s.kind = Symbol::Kind::GlobalConst;
            else if (gv.decl->is_static) s.kind = Symbol::Kind::GlobalStatic;
            else s.kind = Symbol::Kind::GlobalUniform;
            DefineSymbol(s);
        }
    }

    // ---- Texture / Sampler usage tracking per pass ----

    std::string UseTextureAndSampler(const std::string &raw_tex_name,
                                     const std::string &raw_sampler_name) {
        std::string tex_name = raw_tex_name;
        std::string sampler_name = raw_sampler_name;
        SamplerDesc sdesc;
        int reg_s = -1;

        // D3D9: raw_tex_name may actually be a D3D9 sampler (`samplerFore`).
        auto sit_as_tex = samplers_.find(raw_tex_name);
        if (sit_as_tex != samplers_.end() && sit_as_tex->second.is_d3d9 && sampler_name.empty()) {
            sampler_name = sit_as_tex->second.name;
            sdesc = sit_as_tex->second.desc;
            reg_s = sit_as_tex->second.reg_s;
            tex_name = !sit_as_tex->second.bound_texture.empty()
                           ? sit_as_tex->second.bound_texture
                           : MapD3d9SamplerToTextureName(sampler_name, textures_);
        } else if (!sampler_name.empty()) {
            auto sit = samplers_.find(sampler_name);
            if (sit != samplers_.end()) {
                sdesc = sit->second.desc;
                reg_s = sit->second.reg_s;
            }
        }

        // Look up or synthesize TextureInfo.
        TextureInfo ti;
        auto tit = textures_.find(tex_name);
        if (tit != textures_.end()) {
            ti = tit->second;
        } else {
            ti.name = tex_name;
            ti.type.base = BaseType::Texture2D;
            ti.role = InferTextureRole(tex_name, -1, false);
        }
        if (ti.role == TextureRole::Back) {
            pass_uses_back_ = true;
        }

        // Exact (tex, sampler) already bound?
        const std::string pair_key = tex_name + '\0' + sampler_name;
        auto pk_it = pass_tex_key_to_idx_.find(pair_key);
        if (pk_it != pass_tex_key_to_idx_.end()) {
            return pass_textures_[pk_it->second].glsl_name;
        }

        // Already bound for this texture?
        auto first_it = pass_tex_first_idx_.find(tex_name);
        if (first_it != pass_tex_first_idx_.end()) {
            auto &existing = pass_textures_[first_it->second];
            // Load-only call reuses existing texture binding without creating a split.
            if (sampler_name.empty()) {
                return existing.glsl_name;
            }
            // Upgrade an earlier Load-only binding to carry this sampler state.
            if (existing.sampler_name.empty()) {
                existing.sampler_name = sampler_name;
                existing.reg_s = reg_s;
                existing.sampler_desc = sdesc;
                pass_tex_key_to_idx_[pair_key] = first_it->second;
                return existing.glsl_name;
            }
            // Identical sampler state? Reuse the same binding!
            if (existing.sampler_desc == sdesc) {
                pass_tex_key_to_idx_[pair_key] = first_it->second;
                return existing.glsl_name;
            }
            // Distinct sampler state on the SAME Texture2D: split into a second uniform.
            TextureBinding tb;
            tb.name = tex_name;
            tb.glsl_name = SanitizeGlslIdent(tex_name + "__" + sampler_name);
            tb.reg_t = ti.reg_t;
            tb.sampler_name = sampler_name;
            tb.reg_s = reg_s;
            tb.sampler_desc = sdesc;
            tb.role = ti.role;
            tb.sample_type = BaseToScalarType(ti.type.sample_base);
            const size_t new_idx = pass_textures_.size();
            pass_textures_.push_back(std::move(tb));
            pass_tex_key_to_idx_[pair_key] = new_idx;
            return pass_textures_[new_idx].glsl_name;
        }

        // Brand-new texture binding.
        TextureBinding tb;
        tb.name = tex_name;
        tb.glsl_name = SanitizeGlslIdent(tex_name);
        tb.reg_t = ti.reg_t;
        tb.sampler_name = sampler_name;
        tb.reg_s = reg_s;
        tb.sampler_desc = sdesc;
        tb.role = ti.role;
        tb.sample_type = BaseToScalarType(ti.type.sample_base);
        const size_t idx = pass_textures_.size();
        pass_textures_.push_back(std::move(tb));
        pass_tex_first_idx_[tex_name] = idx;
        pass_tex_key_to_idx_[pair_key] = idx;
        return pass_textures_[idx].glsl_name;
    }

    // ---- Varying helpers ----

    std::string RegisterPsVarying(const std::string &vname, const Type &t) {
        if (ps_in_varyings_.count(vname) == 0) {
            ps_in_varyings_[vname] = t;
            ps_in_varying_order_.push_back(vname);
        }
        return vname;
    }

    std::string RegisterVsVarying(const std::string &vname, const Type &t) {
        if (vs_out_varyings_.count(vname) == 0) {
            vs_out_varyings_[vname] = t;
            vs_out_varying_order_.push_back(vname);
        }
        return vname;
    }

    // Adapt a value expression of type `src_t` to match target type `dst_t`.
    std::string CoerceExpr(const std::string &code, const Type &src_t, const Type &dst_t) const {
        if (dst_t.base == BaseType::Unknown || src_t.base == BaseType::Unknown) return code;
        if (dst_t.base == BaseType::Struct || src_t.base == BaseType::Struct) return code;
        if (dst_t.IsMatrix() && src_t.IsMatrix()) {
            if (dst_t.rows == src_t.rows && dst_t.cols == src_t.cols) return code;
            return GlslTypeName(dst_t) + "(" + code + ")";
        }
        if (dst_t.IsVector()) {
            if (src_t.IsScalar()) {
                std::string inner = code;
                if (dst_t.base == BaseType::Float && src_t.IsIntegral()) {
                    inner = CoerceExpr(code, src_t, Type::MakeScalar(BaseType::Float));
                } else if (dst_t.base == BaseType::UInt && src_t.base != BaseType::UInt) {
                    inner = CoerceExpr(code, src_t, Type::MakeScalar(BaseType::UInt));
                } else if (dst_t.base == BaseType::Int && src_t.base != BaseType::Int) {
                    inner = CoerceExpr(code, src_t, Type::MakeScalar(BaseType::Int));
                }
                return GlslTypeName(dst_t) + "(" + inner + ")";
            }
            if (src_t.IsVector()) {
                if (src_t.base == dst_t.base && src_t.cols == dst_t.cols) return code;
                if (src_t.cols == dst_t.cols) {
                    return GlslTypeName(dst_t) + "(" + code + ")";
                }
                if (src_t.cols > dst_t.cols) {
                    static const char *const kSwiz[] = {"", ".x", ".xy", ".xyz", ".xyzw"};
                    std::string trunc = "(" + code + ")" + kSwiz[dst_t.cols];
                    return (src_t.base == dst_t.base) ? trunc : (GlslTypeName(dst_t) + "(" + trunc + ")");
                }
            }
            return code;
        }
        if (dst_t.IsScalar() && src_t.IsScalar()) {
            if (dst_t.base == src_t.base) return code;
            if (dst_t.base == BaseType::Float && src_t.IsIntegral()) {
                // Cleanly convert bare integer literal `0` -> `0.0` instead of `float(0)`.
                bool all_digits = !code.empty();
                size_t k = (code[0] == '-' || code[0] == '+') ? 1 : 0;
                if (k >= code.size()) all_digits = false;
                for (; k < code.size(); ++k) {
                    if (!std::isdigit(static_cast<unsigned char>(code[k]))) { all_digits = false; break; }
                }
                if (all_digits) return code + ".0";
                return "float(" + code + ")";
            }
            if (dst_t.base == BaseType::UInt && src_t.base == BaseType::Int) {
                if (!modern_glsl_) return code;
                bool is_uint_lit = !code.empty() && std::isdigit(static_cast<unsigned char>(code[0]));
                if (is_uint_lit && code.back() != 'u' && code.back() != 'U') {
                    bool ok = true;
                    for (size_t k = 0; k < code.size(); ++k) {
                        const char ch = code[k];
                        if (!(std::isxdigit(static_cast<unsigned char>(ch)) ||
                              (k == 1 && (ch == 'x' || ch == 'X')))) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) return code + "u";
                }
                return "uint(" + code + ")";
            }
            if (dst_t.base == BaseType::Bool) {
                if (src_t.base == BaseType::Float) return "((" + code + ") != 0.0)";
                if (src_t.base == BaseType::UInt && modern_glsl_) return "((" + code + ") != 0u)";
                return "((" + code + ") != 0)";
            }
            return GlslTypeName(dst_t) + "(" + code + ")";
        }
        return code;
    }

    std::string DefaultZeroValue(const Type &t) const {
        if (t.base == BaseType::Struct) {
            auto it = structs_.find(t.struct_name);
            if (it == structs_.end()) return t.struct_name + "()";
            std::string out = t.struct_name + "(";
            for (size_t i = 0; i < it->second->fields.size(); ++i) {
                if (i > 0) out += ", ";
                out += DefaultZeroValue(it->second->fields[i].type);
            }
            out += ")";
            return out;
        }
        if (t.IsMatrix()) return GlslTypeName(t) + "(0.0)";
        if (t.IsVector()) {
            if (t.base == BaseType::Float) return GlslTypeName(t) + "(0.0)";
            if (t.base == BaseType::UInt && modern_glsl_) return GlslTypeName(t) + "(0u)";
            if (t.base == BaseType::Bool) return GlslTypeName(t) + "(false)";
            return GlslTypeName(t) + "(0)";
        }
        if (t.base == BaseType::Float) return "0.0";
        if (t.base == BaseType::UInt && modern_glsl_) return "0u";
        if (t.base == BaseType::Bool) return "false";
        return "0";
    }

    // ---- Expression Emission & Type Inference ----

    struct EmitResult {
        std::string code;
        Type type;
    };

    std::string SwizzleForCols(const std::string &expr, uint8_t cols) const {
        if (cols == 1) return expr + ".x";
        if (cols == 2) return expr + ".xy";
        if (cols == 3) return expr + ".xyz";
        return expr;
    }

    Type CommonScalarType(BaseType a, BaseType b) const {
        if (a == BaseType::Float || b == BaseType::Float) return Type::MakeScalar(BaseType::Float);
        if (a == BaseType::UInt || b == BaseType::UInt) return Type::MakeScalar(BaseType::UInt);
        if (a == BaseType::Int || b == BaseType::Int) return Type::MakeScalar(BaseType::Int);
        if (a == BaseType::Bool || b == BaseType::Bool) return Type::MakeScalar(BaseType::Bool);
        return Type{};
    }

    EmitResult EmitExpr(const Expr *e, int parent_prec = 0) {
        if (!e) return {"", Type{}};

        switch (e->kind) {
        case Expr::Kind::IntLit: {
            if (e->is_unsigned && modern_glsl_) {
                return {e->text + "u", Type::MakeScalar(BaseType::UInt)};
            }
            return {e->text, Type::MakeScalar(BaseType::Int)};
        }
        case Expr::Kind::FloatLit:
            return {e->text, Type::MakeScalar(BaseType::Float)};
        case Expr::Kind::BoolLit:
            return {e->bool_val ? "true" : "false", Type::MakeScalar(BaseType::Bool)};
        case Expr::Kind::Ident: {
            if (const Symbol *sym = LookupSymbol(e->text)) {
                return {sym->glsl_name, sym->type};
            }
            // Known Artemis built-in globals that legacy D3D9 shaders may use undeclared.
            if (e->text == "colorMultiply") return {e->text, Type::MakeVec(BaseType::Float, 3)};
            if (e->text == "alpha") return {e->text, Type::MakeScalar(BaseType::Float)};
            return {e->text, Type{}};
        }
        case Expr::Kind::Unary: {
            auto sub = EmitExpr(e->lhs.get(), 13);
            std::string code = e->text + sub.code;
            if (e->text == "!") {
                if (sub.type.IsScalar() && sub.type.base != BaseType::Bool) {
                    code = "!(" + CoerceExpr(sub.code, sub.type, Type::MakeScalar(BaseType::Bool)) + ")";
                }
                Type rt = sub.type.IsVector() ? Type::MakeVec(BaseType::Bool, sub.type.cols)
                                              : Type::MakeScalar(BaseType::Bool);
                if (sub.type.IsVector()) code = "not(" + sub.code + ")";
                return {code, rt};
            }
            if (e->text == "~" && !modern_glsl_) {
                Error(e->line, "bitwise operator '~' requires OpenGL 4.1 Core or GLES 3.0+");
                return {"0", Type::MakeScalar(BaseType::Int)};
            }
            return {code, sub.type};
        }
        case Expr::Kind::PostfixUnary: {
            auto sub = EmitExpr(e->lhs.get(), 14);
            return {sub.code + e->text, sub.type};
        }
        case Expr::Kind::Cast: {
            // Struct zero-cast idiom `(MyStruct)0`
            if (e->cast_type.base == BaseType::Struct && e->lhs &&
                e->lhs->kind == Expr::Kind::IntLit && e->lhs->text == "0") {
                return {DefaultZeroValue(e->cast_type), e->cast_type};
            }
            auto sub = EmitExpr(e->lhs.get(), 0);
            if (e->cast_type.IsMatrix() && sub.type.IsScalar()) {
                return {GlslTypeName(e->cast_type) + "(" +
                            CoerceExpr(sub.code, sub.type, Type::MakeScalar(BaseType::Float)) + ")",
                        e->cast_type};
            }
            return {GlslTypeName(e->cast_type) + "(" + sub.code + ")", e->cast_type};
        }
        case Expr::Kind::Constructor: {
            return EmitConstructor(e);
        }
        case Expr::Kind::Member: {
            auto obj = EmitExpr(e->lhs.get(), 14);
            if (obj.type.base == BaseType::Struct) {
                const std::string safe_field = SanitizeGlslIdent(e->text);
                auto it = structs_.find(obj.type.struct_name);
                if (it != structs_.end()) {
                    for (const auto &f : it->second->fields) {
                        if (f.name == e->text) {
                            Type ft = f.type;
                            if (f.is_array) {
                                ft.is_array = true;
                                ft.array_len = static_cast<uint32_t>(std::max(1, f.array_len));
                            }
                            return {obj.code + "." + safe_field, ft};
                        }
                    }
                }
                return {obj.code + "." + safe_field, Type{}};
            }
            if (IsSwizzleIdent(e->text)) {
                const uint8_t swiz_len = static_cast<uint8_t>(e->text.size());
                // HLSL allows scalar swizzles like `x.xxx`; GLSL rejects them!
                if (obj.type.IsScalar()) {
                    if (swiz_len == 1) return {obj.code, obj.type};
                    Type vt = Type::MakeVec(obj.type.base, swiz_len);
                    return {GlslTypeName(vt) + "(" + obj.code + ")", vt};
                }
                BaseType bt = (obj.type.base == BaseType::Unknown) ? BaseType::Float : obj.type.base;
                Type rt = (swiz_len == 1) ? Type::MakeScalar(bt) : Type::MakeVec(bt, swiz_len);
                return {obj.code + "." + e->text, rt};
            }
            return {obj.code + "." + e->text, Type{}};
        }
        case Expr::Kind::Index: {
            // Handle HLSL matrix double-indexing `M[row][col]` -> GLSL `M[col][row]`.
            if (e->lhs && e->lhs->kind == Expr::Kind::Index) {
                auto base = EmitExpr(e->lhs->lhs.get(), 14);
                if (base.type.IsMatrix()) {
                    auto row_idx = EmitExpr(e->lhs->rhs.get(), 0);
                    auto col_idx = EmitExpr(e->rhs.get(), 0);
                    return {base.code + "[" + col_idx.code + "][" + row_idx.code + "]",
                            Type::MakeScalar(base.type.base)};
                }
            }
            auto base = EmitExpr(e->lhs.get(), 14);
            auto idx = EmitExpr(e->rhs.get(), 0);
            if (base.type.is_array) {
                Type elem = base.type;
                elem.is_array = false;
                elem.array_len = 0;
                return {base.code + "[" + idx.code + "]", elem};
            }
            if (base.type.IsMatrix()) {
                // Single-index on HLSL matrix M[row] extracts row vector (GLSL M[i] is col i!).
                if (base.type.rows == base.type.cols && base.type.rows >= 2 && base.type.rows <= 4) {
                    needs_row_helper_[base.type.rows] = true;
                    return {"artc_mat" + std::to_string(base.type.rows) + "_row(" +
                                base.code + ", " + CoerceExpr(idx.code, idx.type, Type::MakeScalar(BaseType::Int)) + ")",
                            Type::MakeVec(BaseType::Float, base.type.cols)};
                }
                return {base.code + "[" + idx.code + "]", Type::MakeVec(BaseType::Float, base.type.cols)};
            }
            if (base.type.IsVector()) {
                return {base.code + "[" + idx.code + "]", Type::MakeScalar(base.type.base)};
            }
            return {base.code + "[" + idx.code + "]", Type{}};
        }
        case Expr::Kind::Binary: {
            return EmitBinary(e, parent_prec);
        }
        case Expr::Kind::Ternary: {
            auto c = EmitExpr(e->cond.get(), 1);
            auto t = EmitExpr(e->lhs.get(), 1);
            auto f = EmitExpr(e->rhs.get(), 1);
            Type res_t = t.type;
            if (f.type.IsVector() && t.type.IsScalar()) res_t = f.type;
            else if (t.type.IsScalar() && f.type.IsScalar()) {
                res_t = CommonScalarType(t.type.base, f.type.base);
            }
            std::string tc = CoerceExpr(t.code, t.type, res_t);
            std::string fc = CoerceExpr(f.code, f.type, res_t);
            // Vector ternary in HLSL: `bvec3 ? vec3 : vec3` -> `mix(f, t, c)`.
            if (c.type.IsVector() && c.type.base == BaseType::Bool && modern_glsl_) {
                return {"mix(" + fc + ", " + tc + ", " + c.code + ")", res_t};
            }
            std::string cc = (c.type.IsScalar() && c.type.base != BaseType::Bool)
                                 ? CoerceExpr(c.code, c.type, Type::MakeScalar(BaseType::Bool))
                                 : c.code;
            std::string out = cc + " ? " + tc + " : " + fc;
            if (parent_prec > 1) out = "(" + out + ")";
            return {out, res_t};
        }
        case Expr::Kind::Assign: {
            auto l = EmitExpr(e->lhs.get(), 0);
            auto r = EmitExpr(e->rhs.get(), 0);
            std::string rhs_code = r.code;
            if (e->text == "=" && l.type.base != BaseType::Unknown &&
                r.type.base != BaseType::Unknown) {
                rhs_code = CoerceExpr(r.code, r.type, l.type);
            } else if ((e->text == "+=" || e->text == "-=" || e->text == "*=" || e->text == "/=") &&
                       l.type.base == BaseType::Float && r.type.IsIntegral() && r.type.IsScalar()) {
                rhs_code = CoerceExpr(r.code, r.type, Type::MakeScalar(BaseType::Float));
            } else if ((e->text == "&=" || e->text == "|=" || e->text == "^=" ||
                        e->text == "<<=" || e->text == ">>=") &&
                       !modern_glsl_) {
                Error(e->line, "bitwise compound assignment '" + e->text +
                                   "' requires OpenGL 4.1 Core or GLES 3.0+");
                return {"", l.type};
            }
            std::string out = l.code + " " + e->text + " " + rhs_code;
            if (parent_prec > 0) out = "(" + out + ")";
            return {out, l.type};
        }
        case Expr::Kind::Comma: {
            auto l = EmitExpr(e->lhs.get(), 0);
            auto r = EmitExpr(e->rhs.get(), 0);
            std::string out = l.code + ", " + r.code;
            if (parent_prec > 0) out = "(" + out + ")";
            return {out, r.type};
        }
        case Expr::Kind::Call: {
            return EmitCall(e, parent_prec);
        }
        case Expr::Kind::MethodCall: {
            return EmitMethodCall(e);
        }
        case Expr::Kind::InitList: {
            // Normally handled by variable initializer; fallback emits comma list.
            std::string out;
            for (size_t i = 0; i < e->args.size(); ++i) {
                if (i > 0) out += ", ";
                out += EmitExpr(e->args[i].get(), 0).code;
            }
            return {out, Type{}};
        }
        }
        return {"", Type{}};
    }

    EmitResult EmitConstructor(const Expr *e) {
        const Type &ct = e->cast_type;
        std::vector<EmitResult> args;
        args.reserve(e->args.size());
        for (const auto &a : e->args) args.push_back(EmitExpr(a.get(), 0));

        // Single-scalar broadcast constructor: float4(0) -> vec4(0.0), int3(1) -> ivec3(1)
        if (args.size() == 1 && args[0].type.IsScalar() && (ct.IsVector() || ct.IsMatrix() || ct.IsScalar())) {
            const std::string val = CoerceExpr(args[0].code, args[0].type, Type::MakeScalar(ct.base));
            if (ct.IsScalar()) return {val, ct};
            return {GlslTypeName(ct) + "(" + val + ")", ct};
        }

        // Inline HLSL matrix constructors take ROW-MAJOR elements -> transpose to column-major GLSL matN!
        if (ct.IsMatrix()) {
            const uint8_t R = ct.rows;
            const uint8_t C = ct.cols;
            if (args.size() == static_cast<size_t>(R) * static_cast<size_t>(C)) {
                // Transpose R x C row-major scalar list to C x R column-major GLSL mat constructor.
                std::string out = GlslTypeName(ct) + "(";
                bool first = true;
                for (uint8_t col = 0; col < C; ++col) {
                    for (uint8_t row = 0; row < R; ++row) {
                        if (!first) out += ", ";
                        first = false;
                        const auto &a = args[static_cast<size_t>(row) * C + col];
                        out += CoerceExpr(a.code, a.type, Type::MakeScalar(BaseType::Float));
                    }
                }
                out += ")";
                return {out, ct};
            }
            // Matrix constructed from R row vectors `float4x4(r0, r1, r2, r3)`:
            if (args.size() == R && R == C && R >= 2 && R <= 4) {
                std::string arg_list;
                for (size_t i = 0; i < args.size(); ++i) {
                    if (i > 0) arg_list += ", ";
                    arg_list += CoerceExpr(args[i].code, args[i].type, Type::MakeVec(BaseType::Float, C));
                }
                if (modern_glsl_) {
                    return {"transpose(" + GlslTypeName(ct) + "(" + arg_list + "))", ct};
                }
                needs_mat_from_rows_[R] = true;
                return {"artc_mat" + std::to_string(R) + "_from_rows(" + arg_list + ")", ct};
            }
        }

        // General vector/scalar constructor
        std::string out = GlslTypeName(ct) + "(";
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) out += ", ";
            if (ct.IsVector() && args[i].type.IsScalar() && ct.base != args[i].type.base) {
                out += CoerceExpr(args[i].code, args[i].type, Type::MakeScalar(ct.base));
            } else {
                out += args[i].code;
            }
        }
        out += ")";
        return {out, ct};
    }

    EmitResult EmitBinary(const Expr *e, int parent_prec) {
        const std::string &op = e->text;
        const int prec = BinaryPrecedence(op);

        // Bitwise operators require modern GLSL (410 core / 300 es).
        const bool is_bitwise = (op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>");
        if (is_bitwise && !modern_glsl_) {
            Error(e->line, "bitwise operator '" + op + "' requires OpenGL 4.1 Core or GLES 3.0+");
            return {"0", Type::MakeScalar(BaseType::Int)};
        }

        auto l = EmitExpr(e->lhs.get(), prec);
        // Right operand needs higher prec for non-associative ops (-, /, %, <<, >>, relational).
        const bool right_strict = (op == "-" || op == "/" || op == "%" ||
                                   op == "<<" || op == ">>" ||
                                   op == "<" || op == "<=" || op == ">" || op == ">=");
        auto r = EmitExpr(e->rhs.get(), right_strict ? (prec + 1) : prec);

        // HLSL `%` on floats -> GLSL `mod(a, b)`.
        if (op == "%" && (l.type.base == BaseType::Float || r.type.base == BaseType::Float)) {
            Type rt = l.type.IsVector() ? l.type : (r.type.IsVector() ? r.type : Type::MakeScalar(BaseType::Float));
            rt.base = BaseType::Float;
            return {"mod(" + CoerceExpr(l.code, l.type, rt) + ", " +
                        CoerceExpr(r.code, r.type, rt) + ")",
                    rt};
        }

        // HLSL `mat * mat` (operator `*`, NOT `mul`) is component-wise -> `matrixCompMult`.
        if (op == "*" && l.type.IsMatrix() && r.type.IsMatrix()) {
            return {"matrixCompMult(" + l.code + ", " + r.code + ")", l.type};
        }

        // Vector relational comparisons in HLSL return bvecN -> GLSL lessThan/equal/etc.
        const bool is_rel = (op == "<" || op == "<=" || op == ">" || op == ">=" ||
                             op == "==" || op == "!=");
        if (is_rel && (l.type.IsVector() || r.type.IsVector())) {
            const uint8_t n = l.type.IsVector() ? l.type.cols : r.type.cols;
            const Type cs = CommonScalarType(l.type.base, r.type.base);
            const Type vt = Type::MakeVec(cs.base == BaseType::Unknown ? BaseType::Float : cs.base, n);
            const char *fn = "equal";
            if (op == "<") fn = "lessThan";
            else if (op == "<=") fn = "lessThanEqual";
            else if (op == ">") fn = "greaterThan";
            else if (op == ">=") fn = "greaterThanEqual";
            else if (op == "!=") fn = "notEqual";
            return {std::string(fn) + "(" + CoerceExpr(l.code, l.type, vt) + ", " +
                        CoerceExpr(r.code, r.type, vt) + ")",
                    Type::MakeVec(BaseType::Bool, n)};
        }

        // Logical && / ||
        if (op == "&&" || op == "||") {
            std::string lc = (l.type.IsScalar() && l.type.base != BaseType::Bool)
                                 ? CoerceExpr(l.code, l.type, Type::MakeScalar(BaseType::Bool))
                                 : l.code;
            std::string rc = (r.type.IsScalar() && r.type.base != BaseType::Bool)
                                 ? CoerceExpr(r.code, r.type, Type::MakeScalar(BaseType::Bool))
                                 : r.code;
            std::string out = lc + " " + op + " " + rc;
            if (parent_prec > prec) out = "(" + out + ")";
            return {out, Type::MakeScalar(BaseType::Bool)};
        }

        // Numeric type promotion (keep Apple GL 4.1 Core & GLES 3.0 happy on int/uint/float mixes).
        std::string lc = l.code;
        std::string rc = r.code;
        Type res_t;

        if (is_rel) {
            if (l.type.base != r.type.base && l.type.IsNumeric() && r.type.IsNumeric()) {
                const Type cs = CommonScalarType(l.type.base, r.type.base);
                lc = CoerceExpr(l.code, l.type, cs);
                rc = CoerceExpr(r.code, r.type, cs);
            }
            res_t = Type::MakeScalar(BaseType::Bool);
        } else if (op == "<<" || op == ">>") {
            res_t = l.type;
            if (l.type.base == BaseType::UInt && r.type.base == BaseType::Int && modern_glsl_) {
                rc = CoerceExpr(r.code, r.type, r.type.IsVector() ? Type::MakeVec(BaseType::UInt, r.type.cols)
                                                                  : Type::MakeScalar(BaseType::UInt));
            }
        } else {
            // Arithmetic or bitwise &, |, ^
            if (l.type.IsMatrix()) res_t = l.type;
            else if (r.type.IsMatrix()) res_t = r.type;
            else {
                const Type cs = CommonScalarType(l.type.base, r.type.base);
                const BaseType base = (cs.base == BaseType::Unknown)
                                          ? (l.type.base != BaseType::Unknown ? l.type.base : r.type.base)
                                          : cs.base;
                const uint8_t cols = std::max(l.type.cols, r.type.cols);
                res_t = (cols > 1) ? Type::MakeVec(base, cols) : Type::MakeScalar(base);

                // Coerce mismatched numeric scalar types (int + float -> float, int & uint -> uint).
                if (l.type.IsNumeric() && r.type.IsNumeric() && l.type.base != r.type.base) {
                    const Type lt = l.type.IsVector() ? Type::MakeVec(base, l.type.cols)
                                                      : Type::MakeScalar(base);
                    const Type rt = r.type.IsVector() ? Type::MakeVec(base, r.type.cols)
                                                      : Type::MakeScalar(base);
                    lc = CoerceExpr(l.code, l.type, lt);
                    rc = CoerceExpr(r.code, r.type, rt);
                }
            }
        }

        std::string out = lc + " " + op + " " + rc;
        if (parent_prec > prec) out = "(" + out + ")";
        return {out, res_t};
    }

    EmitResult EmitCall(const Expr *e, int parent_prec) {
        const std::string name = (e->lhs && e->lhs->kind == Expr::Kind::Ident) ? e->lhs->text : "";

        // ---- Special D3D9 texture sampling calls ----
        if (name == "tex2D" && e->args.size() >= 2) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const Symbol *psym = LookupSymbol(sname);
            const std::string gtex = (psym && psym->kind == Symbol::Kind::Param)
                                         ? psym->glsl_name
                                         : UseTextureAndSampler(sname, "");
            auto uv = EmitExpr(e->args[1].get(), 0);
            const char *fn = modern_glsl_ ? "texture" : "texture2D";
            if (e->args.size() >= 4 && modern_glsl_) {
                auto ddx = EmitExpr(e->args[2].get(), 0);
                auto ddy = EmitExpr(e->args[3].get(), 0);
                return {"textureGrad(" + gtex + ", " + uv.code + ", " + ddx.code + ", " + ddy.code + ")",
                        Type::MakeVec(BaseType::Float, 4)};
            }
            return {std::string(fn) + "(" + gtex + ", " + uv.code + ")",
                    Type::MakeVec(BaseType::Float, 4)};
        }
        if (name == "tex2Dlod" && e->args.size() >= 2) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(sname, "");
            auto uv4 = EmitExpr(e->args[1].get(), 14);
            if (modern_glsl_) {
                return {"textureLod(" + gtex + ", " + uv4.code + ".xy, " + uv4.code + ".w)",
                        Type::MakeVec(BaseType::Float, 4)};
            }
            return {"texture2D(" + gtex + ", " + uv4.code + ".xy)",
                    Type::MakeVec(BaseType::Float, 4)};
        }
        if (name == "tex2Dbias" && e->args.size() >= 2) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(sname, "");
            auto uv4 = EmitExpr(e->args[1].get(), 14);
            const char *fn = modern_glsl_ ? "texture" : "texture2D";
            return {std::string(fn) + "(" + gtex + ", " + uv4.code + ".xy, " + uv4.code + ".w)",
                    Type::MakeVec(BaseType::Float, 4)};
        }
        if (name == "tex2Dgrad" && e->args.size() >= 4) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(sname, "");
            auto uv = EmitExpr(e->args[1].get(), 0);
            auto ddx = EmitExpr(e->args[2].get(), 0);
            auto ddy = EmitExpr(e->args[3].get(), 0);
            if (modern_glsl_) {
                return {"textureGrad(" + gtex + ", " + uv.code + ", " + ddx.code + ", " + ddy.code + ")",
                        Type::MakeVec(BaseType::Float, 4)};
            }
            return {"texture2D(" + gtex + ", " + uv.code + ")", Type::MakeVec(BaseType::Float, 4)};
        }
        if (name == "tex2Dproj" && e->args.size() >= 2) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(sname, "");
            auto uv4 = EmitExpr(e->args[1].get(), 0);
            const char *fn = modern_glsl_ ? "textureProj" : "texture2DProj";
            return {std::string(fn) + "(" + gtex + ", " + uv4.code + ")",
                    Type::MakeVec(BaseType::Float, 4)};
        }

        // Evaluate arguments once for remaining calls.
        std::vector<EmitResult> args;
        args.reserve(e->args.size());
        for (const auto &a : e->args) args.push_back(EmitExpr(a.get(), 0));

        // ---- Type-aware mul(a, b) ----
        if (name == "mul" && args.size() == 2) {
            const Type &ta = args[0].type;
            const Type &tb = args[1].type;
            // mul(vec, vec) -> dot(a, b)
            if (ta.IsVector() && tb.IsVector()) {
                return {"dot(" + args[0].code + ", " + args[1].code + ")",
                        Type::MakeScalar(BaseType::Float)};
            }
            auto wrap_mul_operand = [](const Expr *arg_ast, const std::string &code) -> std::string {
                if (arg_ast && (arg_ast->kind == Expr::Kind::Binary ||
                                arg_ast->kind == Expr::Kind::Ternary ||
                                arg_ast->kind == Expr::Kind::Assign ||
                                arg_ast->kind == Expr::Kind::Comma)) {
                    return "(" + code + ")";
                }
                return code;
            };
            const std::string ac = wrap_mul_operand(e->args[0].get(), args[0].code);
            const std::string bc = wrap_mul_operand(e->args[1].get(), args[1].code);
            Type rt;
            if (ta.IsVector() && tb.IsMatrix()) {
                // Approach A: mul(v, M) -> (v * M), returning vec<M.cols>
                rt = Type::MakeVec(BaseType::Float, tb.cols);
            } else if (ta.IsMatrix() && tb.IsVector()) {
                // Approach A: mul(M, v) -> (M * v), returning vec<M.rows>
                rt = Type::MakeVec(BaseType::Float, ta.rows);
            } else if (ta.IsMatrix() && tb.IsMatrix()) {
                // Approach A: mul(A, B) -> (A * B), returning float<A.rows>x<B.cols>
                rt = Type::MakeMat(ta.rows, tb.cols);
            } else if (ta.IsScalar()) {
                rt = tb;
            } else if (tb.IsScalar()) {
                rt = ta;
            } else {
                rt = ta;
            }
            (void)parent_prec;
            return {"(" + ac + " * " + bc + ")", rt};
        }

        // ---- Intrinsics ----
        if (name == "saturate" && args.size() == 1) {
            return {"clamp(" + args[0].code + ", 0.0, 1.0)", args[0].type};
        }
        if (name == "lerp" && args.size() == 3) {
            Type vt = args[0].type;
            if (args[1].type.IsVector() && vt.IsScalar()) vt = args[1].type;
            if (args[2].type.IsVector() && vt.IsScalar()) vt = args[2].type;
            std::string a0 = args[0].code;
            std::string a1 = args[1].code;
            std::string a2 = args[2].code;
            if (vt.IsVector()) {
                if (args[0].type.IsScalar()) a0 = CoerceExpr(a0, args[0].type, vt);
                if (args[1].type.IsScalar()) a1 = CoerceExpr(a1, args[1].type, vt);
            }
            return {"mix(" + a0 + ", " + a1 + ", " + a2 + ")", vt};
        }
        if (name == "frac" && args.size() == 1) {
            return {"fract(" + args[0].code + ")", args[0].type};
        }
        if (name == "fmod" && args.size() == 2) {
            return {"mod(" + args[0].code + ", " + args[1].code + ")", args[0].type};
        }
        if (name == "atan2" && args.size() == 2) {
            return {"atan(" + args[0].code + ", " + args[1].code + ")", args[0].type};
        }
        if ((name == "ddx" || name == "ddx_coarse" || name == "ddx_fine") && args.size() == 1) {
            return {"dFdx(" + args[0].code + ")", args[0].type};
        }
        if ((name == "ddy" || name == "ddy_coarse" || name == "ddy_fine") && args.size() == 1) {
            return {"dFdy(" + args[0].code + ")", args[0].type};
        }
        if (name == "fwidth" && args.size() == 1) {
            return {"fwidth(" + args[0].code + ")", args[0].type};
        }
        if (name == "rsqrt" && args.size() == 1) {
            return {"inversesqrt(" + args[0].code + ")", args[0].type};
        }
        if (name == "rcp" && args.size() == 1) {
            const std::string one = args[0].type.IsVector()
                                        ? (GlslTypeName(args[0].type) + "(1.0)")
                                        : "1.0";
            return {"(" + one + " / (" + args[0].code + "))", args[0].type};
        }
        if (name == "mad" && args.size() == 3) {
            return {"((" + args[0].code + ") * (" + args[1].code + ") + (" + args[2].code + "))",
                    args[0].type.IsVector() ? args[0].type : args[2].type};
        }
        if (name == "log10" && args.size() == 1) {
            return {"(log(" + args[0].code + ") * 0.4342944819032518)", args[0].type};
        }
        if (name == "trunc" && args.size() == 1) {
            if (modern_glsl_) return {"trunc(" + args[0].code + ")", args[0].type};
            return {"(sign(" + args[0].code + ") * floor(abs(" + args[0].code + ")))", args[0].type};
        }
        if (name == "round" && args.size() == 1) {
            if (modern_glsl_) return {"round(" + args[0].code + ")", args[0].type};
            return {"floor((" + args[0].code + ") + 0.5)", args[0].type};
        }
        if (name == "isnan" && args.size() == 1) {
            Type bt = args[0].type.IsVector() ? Type::MakeVec(BaseType::Bool, args[0].type.cols)
                                              : Type::MakeScalar(BaseType::Bool);
            if (modern_glsl_) return {"isnan(" + args[0].code + ")", bt};
            return {"((" + args[0].code + ") != (" + args[0].code + "))", bt};
        }
        if (name == "isinf" && args.size() == 1) {
            Type bt = args[0].type.IsVector() ? Type::MakeVec(BaseType::Bool, args[0].type.cols)
                                              : Type::MakeScalar(BaseType::Bool);
            if (modern_glsl_) return {"isinf(" + args[0].code + ")", bt};
            return {"(abs(" + args[0].code + ") > 3.4028234e38)", bt};
        }
        if (name == "asfloat" && args.size() == 1) {
            Type rt = args[0].type.IsVector() ? Type::MakeVec(BaseType::Float, args[0].type.cols)
                                              : Type::MakeScalar(BaseType::Float);
            if (!modern_glsl_) {
                Error(e->line, "asfloat() requires OpenGL 4.1 Core or GLES 3.0+");
                return {"0.0", rt};
            }
            if (args[0].type.base == BaseType::Int) return {"intBitsToFloat(" + args[0].code + ")", rt};
            if (args[0].type.base == BaseType::UInt) return {"uintBitsToFloat(" + args[0].code + ")", rt};
            return {args[0].code, rt};
        }
        if (name == "asuint" && args.size() == 1) {
            Type rt = args[0].type.IsVector() ? Type::MakeVec(BaseType::UInt, args[0].type.cols)
                                              : Type::MakeScalar(BaseType::UInt);
            if (!modern_glsl_) {
                Error(e->line, "asuint() requires OpenGL 4.1 Core or GLES 3.0+");
                return {"0", rt};
            }
            if (args[0].type.base == BaseType::Float) return {"floatBitsToUint(" + args[0].code + ")", rt};
            if (args[0].type.base == BaseType::Int) return {GlslTypeName(rt) + "(" + args[0].code + ")", rt};
            return {args[0].code, rt};
        }
        if (name == "asint" && args.size() == 1) {
            Type rt = args[0].type.IsVector() ? Type::MakeVec(BaseType::Int, args[0].type.cols)
                                              : Type::MakeScalar(BaseType::Int);
            if (!modern_glsl_) {
                Error(e->line, "asint() requires OpenGL 4.1 Core or GLES 3.0+");
                return {"0", rt};
            }
            if (args[0].type.base == BaseType::Float) return {"floatBitsToInt(" + args[0].code + ")", rt};
            if (args[0].type.base == BaseType::UInt) return {GlslTypeName(rt) + "(" + args[0].code + ")", rt};
            return {args[0].code, rt};
        }
        if (name == "ldexp" && args.size() == 2) {
            return {"((" + args[0].code + ") * exp2(" + args[1].code + "))", args[0].type};
        }
        if (name == "lit" && args.size() == 3) {
            return {"vec4(1.0, max(" + args[0].code + ", 0.0), ((" + args[0].code +
                        " > 0.0 && " + args[1].code + " > 0.0) ? pow(" + args[1].code + ", " +
                        args[2].code + ") : 0.0), 1.0)",
                    Type::MakeVec(BaseType::Float, 4)};
        }

        // GLSL strict math intrinsic argument promotion (pow(vecN, scalar),
        // step(vecN, scalar), clamp(vecN, int, int), smoothstep(int, int, float), etc.).
        if (name == "pow" && args.size() == 2) {
            Type vt = args[0].type;
            if (args[1].type.IsVector() && vt.IsScalar()) vt = args[1].type;
            vt.base = BaseType::Float;
            return {"pow(" + CoerceExpr(args[0].code, args[0].type, vt) + ", " +
                        CoerceExpr(args[1].code, args[1].type, vt) + ")",
                    vt};
        }
        if (name == "step" && args.size() == 2) {
            Type vt = args[1].type;
            if (args[0].type.IsVector() && vt.IsScalar()) vt = args[0].type;
            vt.base = BaseType::Float;
            std::string a0 = args[0].type.IsScalar()
                                 ? CoerceExpr(args[0].code, args[0].type, Type::MakeScalar(BaseType::Float))
                                 : CoerceExpr(args[0].code, args[0].type, vt);
            std::string a1 = CoerceExpr(args[1].code, args[1].type, vt);
            return {"step(" + a0 + ", " + a1 + ")", vt};
        }
        if (name == "smoothstep" && args.size() == 3) {
            Type vt = args[2].type;
            vt.base = BaseType::Float;
            const bool edge_vec = args[0].type.IsVector() || args[1].type.IsVector();
            Type et = edge_vec ? vt : Type::MakeScalar(BaseType::Float);
            return {"smoothstep(" + CoerceExpr(args[0].code, args[0].type, et) + ", " +
                        CoerceExpr(args[1].code, args[1].type, et) + ", " +
                        CoerceExpr(args[2].code, args[2].type, vt) + ")",
                    vt};
        }
        if (name == "clamp" && args.size() == 3) {
            const BaseType bt = CommonScalarType(
                                    CommonScalarType(args[0].type.base, args[1].type.base).base,
                                    args[2].type.base)
                                    .base;
            Type vt = args[0].type;
            if (bt != BaseType::Unknown) vt.base = bt;
            const bool bounds_vec = args[1].type.IsVector() || args[2].type.IsVector();
            Type bty = bounds_vec ? vt : Type::MakeScalar(vt.base);
            return {"clamp(" + CoerceExpr(args[0].code, args[0].type, vt) + ", " +
                        CoerceExpr(args[1].code, args[1].type, bty) + ", " +
                        CoerceExpr(args[2].code, args[2].type, bty) + ")",
                    vt};
        }
        if ((name == "min" || name == "max") && args.size() == 2) {
            const BaseType bt = CommonScalarType(args[0].type.base, args[1].type.base).base;
            Type vt = args[0].type.IsVector() ? args[0].type : args[1].type;
            if (bt != BaseType::Unknown) vt.base = bt;
            std::string a0 = args[0].code;
            std::string a1 = args[1].code;
            if (args[0].type.IsScalar() && vt.IsVector()) a0 = CoerceExpr(a0, args[0].type, vt);
            else if (args[0].type.base != vt.base) a0 = CoerceExpr(a0, args[0].type, vt);
            if (args[1].type.IsScalar() && vt.IsVector()) a1 = CoerceExpr(a1, args[1].type, Type::MakeScalar(vt.base));
            else if (args[1].type.base != vt.base) a1 = CoerceExpr(a1, args[1].type, vt);
            return {name + "(" + a0 + ", " + a1 + ")", vt};
        }

        // Standard math intrinsics whose names match GLSL directly.
        Type ret_t;
        if (name == "dot" || name == "length" || name == "distance" || name == "determinant") {
            ret_t = Type::MakeScalar(BaseType::Float);
        } else if (name == "any" || name == "all") {
            ret_t = Type::MakeScalar(BaseType::Bool);
        } else if (name == "cross") {
            ret_t = Type::MakeVec(BaseType::Float, 3);
        } else if (name == "transpose" && !args.empty() && args[0].type.IsMatrix()) {
            ret_t = Type::MakeMat(args[0].type.cols, args[0].type.rows);
        } else if (functions_.count(name) > 0) {
            ret_t = functions_.at(name)->return_type;
        } else if (structs_.count(name) > 0) {
            ret_t.base = BaseType::Struct;
            ret_t.struct_name = name;
        } else if (!args.empty()) {
            ret_t = args[0].type;
        }

        // Build call argument string (coercing user-defined function args when helpful).
        const FunctionDecl *callee_fn =
            (functions_.count(name) > 0) ? functions_.at(name) : nullptr;
        const std::string emit_callee = callee_fn ? SanitizeGlslIdent(name) : name;
        std::string out = emit_callee + "(";
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) out += ", ";
            if (callee_fn && i < callee_fn->params.size() &&
                !callee_fn->params[i].is_out && !callee_fn->params[i].is_inout) {
                out += CoerceExpr(args[i].code, args[i].type, callee_fn->params[i].type);
            } else {
                out += args[i].code;
            }
        }
        out += ")";
        return {out, ret_t};
    }

    // DX11 Texture2D methods: Sample, SampleLevel, SampleBias, SampleGrad, Load
    // (GetDimensions is emitted as a statement in EmitStmt).
    EmitResult EmitMethodCall(const Expr *e) {
        const std::string obj_name = (e->lhs && e->lhs->kind == Expr::Kind::Ident) ? e->lhs->text : "";
        const std::string &method = e->text;
        const Symbol *sym = LookupSymbol(obj_name);
        if (!sym || !sym->type.IsTexture()) {
            Error(e->line, "unsupported method call '." + method + "()' on '" + obj_name + "'");
            return {"vec4(0.0)", Type::MakeVec(BaseType::Float, 4)};
        }

        const Type &tex_ty = sym->type;
        const Type ret_ty = (tex_ty.sample_cols == 1)
                                ? Type::MakeScalar(tex_ty.sample_base)
                                : Type::MakeVec(tex_ty.sample_base, tex_ty.sample_cols);

        if (method == "Sample" && e->args.size() >= 2) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(obj_name, sname);
            auto uv = EmitExpr(e->args[1].get(), 0);
            if (e->args.size() >= 3) {
                auto off = EmitExpr(e->args[2].get(), 0);
                if (modern_glsl_) {
                    return {SwizzleForCols("textureOffset(" + gtex + ", " + uv.code + ", " +
                                               CoerceExpr(off.code, off.type, Type::MakeVec(BaseType::Int, 2)) + ")",
                                           tex_ty.sample_cols),
                            ret_ty};
                }
                return {SwizzleForCols("texture2D(" + gtex + ", " + uv.code + ")", tex_ty.sample_cols),
                        ret_ty};
            }
            const char *fn = modern_glsl_ ? "texture" : "texture2D";
            return {SwizzleForCols(std::string(fn) + "(" + gtex + ", " + uv.code + ")",
                                   tex_ty.sample_cols),
                    ret_ty};
        }

        if (method == "SampleLevel" && e->args.size() >= 3) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(obj_name, sname);
            auto uv = EmitExpr(e->args[1].get(), 0);
            auto lod = EmitExpr(e->args[2].get(), 0);
            const std::string lod_f = CoerceExpr(lod.code, lod.type, Type::MakeScalar(BaseType::Float));
            if (modern_glsl_) {
                if (e->args.size() >= 4) {
                    auto off = EmitExpr(e->args[3].get(), 0);
                    return {SwizzleForCols("textureLodOffset(" + gtex + ", " + uv.code + ", " +
                                               lod_f + ", " +
                                               CoerceExpr(off.code, off.type, Type::MakeVec(BaseType::Int, 2)) + ")",
                                           tex_ty.sample_cols),
                            ret_ty};
                }
                return {SwizzleForCols("textureLod(" + gtex + ", " + uv.code + ", " + lod_f + ")",
                                       tex_ty.sample_cols),
                        ret_ty};
            }
            if (target_.has_texture_lod_fs) {
                return {SwizzleForCols("texture2DLod(" + gtex + ", " + uv.code + ", " + lod_f + ")",
                                       tex_ty.sample_cols),
                        ret_ty};
            }
            return {SwizzleForCols("texture2D(" + gtex + ", " + uv.code + ")", tex_ty.sample_cols),
                    ret_ty};
        }

        if (method == "SampleBias" && e->args.size() >= 3) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(obj_name, sname);
            auto uv = EmitExpr(e->args[1].get(), 0);
            auto bias = EmitExpr(e->args[2].get(), 0);
            const std::string bias_f = CoerceExpr(bias.code, bias.type, Type::MakeScalar(BaseType::Float));
            if (modern_glsl_) {
                if (e->args.size() >= 4) {
                    auto off = EmitExpr(e->args[3].get(), 0);
                    return {SwizzleForCols("textureOffset(" + gtex + ", " + uv.code + ", " +
                                               CoerceExpr(off.code, off.type, Type::MakeVec(BaseType::Int, 2)) +
                                               ", " + bias_f + ")",
                                           tex_ty.sample_cols),
                            ret_ty};
                }
                return {SwizzleForCols("texture(" + gtex + ", " + uv.code + ", " + bias_f + ")",
                                       tex_ty.sample_cols),
                        ret_ty};
            }
            return {SwizzleForCols("texture2D(" + gtex + ", " + uv.code + ", " + bias_f + ")",
                                   tex_ty.sample_cols),
                    ret_ty};
        }

        if (method == "SampleGrad" && e->args.size() >= 4) {
            const std::string sname = (e->args[0]->kind == Expr::Kind::Ident) ? e->args[0]->text : "";
            const std::string gtex = UseTextureAndSampler(obj_name, sname);
            auto uv = EmitExpr(e->args[1].get(), 0);
            auto ddx = EmitExpr(e->args[2].get(), 0);
            auto ddy = EmitExpr(e->args[3].get(), 0);
            if (modern_glsl_) {
                if (e->args.size() >= 5) {
                    auto off = EmitExpr(e->args[4].get(), 0);
                    return {SwizzleForCols("textureGradOffset(" + gtex + ", " + uv.code + ", " +
                                               ddx.code + ", " + ddy.code + ", " +
                                               CoerceExpr(off.code, off.type, Type::MakeVec(BaseType::Int, 2)) + ")",
                                           tex_ty.sample_cols),
                            ret_ty};
                }
                return {SwizzleForCols("textureGrad(" + gtex + ", " + uv.code + ", " +
                                           ddx.code + ", " + ddy.code + ")",
                                       tex_ty.sample_cols),
                        ret_ty};
            }
            return {SwizzleForCols("texture2D(" + gtex + ", " + uv.code + ")", tex_ty.sample_cols),
                    ret_ty};
        }

        if (method == "Load" && !e->args.empty()) {
            if (!target_.has_texel_fetch) {
                Error(e->line, "Texture2D.Load requires texelFetch (OpenGL 4.1 Core or GLES 3.0+)");
                return {"vec4(0.0)", ret_ty};
            }
            const std::string gtex = UseTextureAndSampler(obj_name, "");
            std::string xy_expr, mip_expr;
            const Expr *loc = e->args[0].get();
            // Cleanly unpack literal `int3(x, y, mip)` constructor into `ivec2(x, y), mip`.
            if (loc->kind == Expr::Kind::Constructor && loc->args.size() == 3) {
                auto ax = EmitExpr(loc->args[0].get(), 0);
                auto ay = EmitExpr(loc->args[1].get(), 0);
                auto am = EmitExpr(loc->args[2].get(), 0);
                xy_expr = "ivec2(" + CoerceExpr(ax.code, ax.type, Type::MakeScalar(BaseType::Int)) +
                          ", " + CoerceExpr(ay.code, ay.type, Type::MakeScalar(BaseType::Int)) + ")";
                mip_expr = CoerceExpr(am.code, am.type, Type::MakeScalar(BaseType::Int));
            } else {
                auto le = EmitExpr(loc, 14);
                const std::string iv3 = CoerceExpr(le.code, le.type, Type::MakeVec(BaseType::Int, 3));
                xy_expr = "(" + iv3 + ").xy";
                mip_expr = "(" + iv3 + ").z";
            }
            if (e->args.size() >= 2) {
                auto off = EmitExpr(e->args[1].get(), 0);
                return {SwizzleForCols("texelFetchOffset(" + gtex + ", " + xy_expr + ", " + mip_expr +
                                           ", " + CoerceExpr(off.code, off.type, Type::MakeVec(BaseType::Int, 2)) + ")",
                                       tex_ty.sample_cols),
                        ret_ty};
            }
            return {SwizzleForCols("texelFetch(" + gtex + ", " + xy_expr + ", " + mip_expr + ")",
                                   tex_ty.sample_cols),
                    ret_ty};
        }

        Error(e->line, "unsupported Texture2D method '." + method + "()'");
        return {"vec4(0.0)", ret_ty};
    }

    // ---- Statement Emission ----

    void EmitIndent(std::ostringstream &os, int indent) const {
        for (int i = 0; i < indent; ++i) os << "    ";
    }

    std::string EmitVarInitExpr(const Type &decl_type, const VarDeclarator &d) {
        if (!d.init) return {};
        if (d.init->kind == Expr::Kind::InitList) {
            if (d.is_array) {
                Type elem_ty = decl_type;
                elem_ty.is_array = false;
                elem_ty.array_len = 0;
                const int len = std::max(d.array_len, static_cast<int>(d.init->args.size()));
                std::string out = GlslTypeName(elem_ty) + "[" + std::to_string(len) + "](";
                for (size_t i = 0; i < d.init->args.size(); ++i) {
                    if (i > 0) out += ", ";
                    auto a = EmitExpr(d.init->args[i].get(), 0);
                    out += CoerceExpr(a.code, a.type, elem_ty);
                }
                out += ")";
                return out;
            }
            if (decl_type.base == BaseType::Struct) {
                auto it = structs_.find(decl_type.struct_name);
                std::string out = decl_type.struct_name + "(";
                for (size_t i = 0; i < d.init->args.size(); ++i) {
                    if (i > 0) out += ", ";
                    auto a = EmitExpr(d.init->args[i].get(), 0);
                    if (it != structs_.end() && i < it->second->fields.size()) {
                        out += CoerceExpr(a.code, a.type, it->second->fields[i].type);
                    } else {
                        out += a.code;
                    }
                }
                out += ")";
                return out;
            }
        }
        auto r = EmitExpr(d.init.get(), 0);
        return CoerceExpr(r.code, r.type, decl_type);
    }

    void EmitEntryReturnFlush(std::ostringstream &os, const Expr *ret_expr, bool append_return) {
        if (in_vertex_stage_) {
            if (!entry_returns_void_ && ret_expr) {
                auto rv = EmitExpr(ret_expr, 0);
                if (entry_return_type_.base == BaseType::Struct) {
                    os << "{ " << entry_return_type_.struct_name << " _artc_vout = " << rv.code << "; ";
                    auto it = structs_.find(entry_return_type_.struct_name);
                    if (it != structs_.end()) {
                        for (const auto &f : it->second->fields) {
                            EmitVsOutputWrite(os, "_artc_vout." + SanitizeGlslIdent(f.name),
                                              f.type, f.semantic);
                        }
                    }
                    if (append_return) os << "return; ";
                    os << "}";
                    return;
                }
                os << "{ ";
                EmitVsOutputWrite(os, rv.code, entry_return_type_, entry_return_semantic_);
                if (append_return) os << "return; ";
                os << "}";
                return;
            }
            // void VS with out parameters
            os << "{ ";
            for (const auto &op : vs_out_params_) {
                EmitVsOutputWrite(os, op.glsl_name, op.type, op.semantic);
            }
            if (append_return) os << "return; ";
            os << "}";
            return;
        }

        // Pixel shader entry return
        const std::string out0 = modern_glsl_ ? "artc_frag_color" : "gl_FragColor";
        if (!entry_returns_void_ && ret_expr) {
            auto rv = EmitExpr(ret_expr, 0);
            if (entry_return_type_.base == BaseType::Struct) {
                os << "{ " << entry_return_type_.struct_name << " _artc_pout = " << rv.code << "; ";
                auto it = structs_.find(entry_return_type_.struct_name);
                if (it != structs_.end()) {
                    for (const auto &f : it->second->fields) {
                        std::string sb;
                        int idx = 0;
                        SplitSemantic(f.semantic, sb, idx);
                        if (sb == "SV_TARGET" || sb == "COLOR") {
                            const std::string val = CoerceExpr(
                                "_artc_pout." + SanitizeGlslIdent(f.name), f.type,
                                Type::MakeVec(BaseType::Float, 4));
                            if (idx == 0) {
                                os << out0 << " = " << val << "; ";
                            } else if (modern_glsl_ && target_.has_mrt && idx < 4) {
                                os << "artc_frag_color" << idx << " = " << val << "; ";
                            }
                        }
                    }
                }
                if (append_return) os << "return; ";
                os << "}";
                return;
            }
            const std::string val = CoerceExpr(rv.code, rv.type, Type::MakeVec(BaseType::Float, 4));
            os << "{ " << out0 << " = " << val << ";";
            if (append_return) os << " return;";
            os << " }";
            return;
        }

        // void PS with out COLOR/SV_Target parameter(s)
        if (!entry_out_color_params_.empty()) {
            os << "{ ";
            for (const auto &oc : entry_out_color_params_) {
                if (oc.second == 0) {
                    os << out0 << " = " << oc.first << ";";
                } else if (modern_glsl_ && target_.has_mrt && oc.second < 4) {
                    os << " artc_frag_color" << oc.second << " = " << oc.first << ";";
                }
            }
            if (append_return) os << " return;";
            os << " }";
            return;
        }
        if (append_return) os << "return;";
    }

    void EmitVsOutputWrite(std::ostringstream &os, const std::string &val,
                           const Type &t, const std::string &sem) {
        std::string sb;
        int idx = 0;
        SplitSemantic(sem, sb, idx);
        if (sb == "SV_POSITION" || sb == "POSITION") {
            os << "gl_Position = " << CoerceExpr(val, t, Type::MakeVec(BaseType::Float, 4))
               << "; gl_Position.y = mix(-gl_Position.y, gl_Position.y, artc_top_down); ";
        } else if (sb == "TEXCOORD") {
            const std::string vname = "resultCoord" + std::to_string(idx);
            const Type out_t = (idx <= 1 && t.IsVector() && t.cols == 2) ? t : t;
            RegisterVsVarying(vname, out_t);
            os << vname << " = " << val << "; ";
        } else if (sb == "COLOR") {
            const std::string vname = "artc_v_color" + std::to_string(idx);
            RegisterVsVarying(vname, t);
            os << vname << " = " << val << "; ";
        }
    }

    void EmitLocalVarDecl(const VarDecl &vd, std::ostringstream &os, int indent, bool emit_semi) {
        for (size_t i = 0; i < vd.vars.size(); ++i) {
            const auto &d = vd.vars[i];
            const std::string safe_name = SanitizeGlslIdent(d.name);
            Type sym_ty = vd.type;
            if (d.is_array) {
                sym_ty.is_array = true;
                sym_ty.array_len = static_cast<uint32_t>(std::max(1, d.array_len));
            }
            if (i > 0) EmitIndent(os, indent);

            // GLSL 100 local array initializer fallback: emit element assignments.
            if (!modern_glsl_ && d.is_array && d.init && d.init->kind == Expr::Kind::InitList) {
                Type elem_ty = vd.type;
                elem_ty.is_array = false;
                const int len = std::max(d.array_len, static_cast<int>(d.init->args.size()));
                os << GlslTypeName(elem_ty) << " " << safe_name << "[" << len << "];";
                for (size_t k = 0; k < d.init->args.size(); ++k) {
                    auto a = EmitExpr(d.init->args[k].get(), 0);
                    os << " " << safe_name << "[" << k << "] = " << CoerceExpr(a.code, a.type, elem_ty) << ";";
                }
                if (emit_semi) os << "\n";
                Symbol sym;
                sym.name = d.name;
                sym.glsl_name = safe_name;
                sym.type = sym_ty;
                sym.kind = Symbol::Kind::Local;
                DefineSymbol(sym);
                continue;
            }

            if (vd.is_const) os << "const ";
            Type base_ty = vd.type;
            base_ty.is_array = false;
            os << GlslTypeName(base_ty) << " " << safe_name;
            if (d.is_array) {
                const int len = std::max(1, d.array_len);
                os << "[" << len << "]";
            }
            if (d.init) {
                os << " = " << EmitVarInitExpr(sym_ty, d);
            }
            if (emit_semi) os << ";\n";

            Symbol sym;
            sym.name = d.name;
            sym.glsl_name = safe_name;
            sym.type = sym_ty;
            sym.kind = Symbol::Kind::Local;
            DefineSymbol(sym);
        }
    }

    // Handle special statement-form calls: `clip(x)`, `sincos(x, s, c)`, `tex.GetDimensions(...)`.
    bool TryEmitSpecialCallStmt(const Expr *e, std::ostringstream &os, int indent) {
        if (!e) return false;
        if (e->kind == Expr::Kind::Call && e->lhs && e->lhs->kind == Expr::Kind::Ident) {
            const std::string &fn = e->lhs->text;
            if (fn == "clip" && e->args.size() == 1) {
                auto x = EmitExpr(e->args[0].get(), 0);
                EmitIndent(os, indent);
                if (x.type.IsVector()) {
                    os << "if (any(lessThan(" << x.code << ", " << GlslTypeName(x.type)
                       << "(0.0)))) discard;\n";
                } else {
                    os << "if ((" << x.code << ") < 0.0) discard;\n";
                }
                return true;
            }
            if (fn == "sincos" && e->args.size() == 3) {
                auto x = EmitExpr(e->args[0].get(), 0);
                auto s = EmitExpr(e->args[1].get(), 0);
                auto c = EmitExpr(e->args[2].get(), 0);
                EmitIndent(os, indent);
                os << "{ " << s.code << " = sin(" << x.code << "); "
                   << c.code << " = cos(" << x.code << "); }\n";
                return true;
            }
        }
        if (e->kind == Expr::Kind::MethodCall && e->text == "GetDimensions" &&
            e->lhs && e->lhs->kind == Expr::Kind::Ident) {
            if (!target_.has_texel_fetch) {
                Error(e->line, "Texture2D.GetDimensions requires textureSize (OpenGL 4.1 Core or GLES 3.0+)");
                return true;
            }
            const std::string gtex = UseTextureAndSampler(e->lhs->text, "");
            const Type int_t = Type::MakeScalar(BaseType::Int);
            if (e->args.size() == 2) {
                auto w = EmitExpr(e->args[0].get(), 0);
                auto h = EmitExpr(e->args[1].get(), 0);
                EmitIndent(os, indent);
                os << "{ ivec2 _artc_dim = textureSize(" << gtex << ", 0); "
                   << w.code << " = " << CoerceExpr("_artc_dim.x", int_t, w.type) << "; "
                   << h.code << " = " << CoerceExpr("_artc_dim.y", int_t, h.type) << "; }\n";
                return true;
            }
            if (e->args.size() == 4) {
                auto mip = EmitExpr(e->args[0].get(), 0);
                auto w = EmitExpr(e->args[1].get(), 0);
                auto h = EmitExpr(e->args[2].get(), 0);
                auto lvls = EmitExpr(e->args[3].get(), 0);
                EmitIndent(os, indent);
                os << "{ ivec2 _artc_dim = textureSize(" << gtex << ", "
                   << CoerceExpr(mip.code, mip.type, int_t) << "); "
                   << w.code << " = " << CoerceExpr("_artc_dim.x", int_t, w.type) << "; "
                   << h.code << " = " << CoerceExpr("_artc_dim.y", int_t, h.type) << "; "
                   << lvls.code << " = " << CoerceExpr("1", int_t, lvls.type) << "; }\n";
                return true;
            }
        }
        return false;
    }

    void EmitStmt(const Stmt *s, std::ostringstream &os, int indent) {
        if (!s || !err_.empty()) return;

        switch (s->kind) {
        case Stmt::Kind::Empty:
            EmitIndent(os, indent);
            os << ";\n";
            break;
        case Stmt::Kind::Block:
            EmitIndent(os, indent);
            os << "{\n";
            PushScope();
            for (const auto &sub : s->stmts) EmitStmt(sub.get(), os, indent + 1);
            PopScope();
            EmitIndent(os, indent);
            os << "}\n";
            break;
        case Stmt::Kind::VarDecl:
            EmitIndent(os, indent);
            EmitLocalVarDecl(s->var_decl, os, indent, true);
            break;
        case Stmt::Kind::Expr:
            if (TryEmitSpecialCallStmt(s->expr.get(), os, indent)) break;
            EmitIndent(os, indent);
            os << EmitExpr(s->expr.get(), 0).code << ";\n";
            break;
        case Stmt::Kind::If: {
            auto c = EmitExpr(s->expr.get(), 0);
            const std::string cc = (c.type.IsScalar() && c.type.base != BaseType::Bool)
                                       ? CoerceExpr(c.code, c.type, Type::MakeScalar(BaseType::Bool))
                                       : c.code;
            EmitIndent(os, indent);
            os << "if (" << cc << ") ";
            if (s->then_branch && s->then_branch->kind == Stmt::Kind::Block) {
                os << "{\n";
                PushScope();
                for (const auto &sub : s->then_branch->stmts) EmitStmt(sub.get(), os, indent + 1);
                PopScope();
                EmitIndent(os, indent);
                os << "}";
            } else {
                os << "\n";
                EmitStmt(s->then_branch.get(), os, indent + 1);
            }
            if (s->else_branch) {
                if (s->then_branch && s->then_branch->kind == Stmt::Kind::Block) os << " else ";
                else { EmitIndent(os, indent); os << "else "; }
                if (s->else_branch->kind == Stmt::Kind::Block) {
                    os << "{\n";
                    PushScope();
                    for (const auto &sub : s->else_branch->stmts) EmitStmt(sub.get(), os, indent + 1);
                    PopScope();
                    EmitIndent(os, indent);
                    os << "}\n";
                } else if (s->else_branch->kind == Stmt::Kind::If) {
                    os << "\n";
                    EmitStmt(s->else_branch.get(), os, indent);
                } else {
                    os << "\n";
                    EmitStmt(s->else_branch.get(), os, indent + 1);
                }
            } else if (s->then_branch && s->then_branch->kind == Stmt::Kind::Block) {
                os << "\n";
            }
            break;
        }
        case Stmt::Kind::For: {
            EmitIndent(os, indent);
            os << "for (";
            PushScope();
            if (s->for_init) {
                if (s->for_init->kind == Stmt::Kind::VarDecl) {
                    EmitLocalVarDecl(s->for_init->var_decl, os, 0, false);
                } else if (s->for_init->kind == Stmt::Kind::Expr) {
                    os << EmitExpr(s->for_init->expr.get(), 0).code;
                }
            }
            os << "; ";
            if (s->expr) {
                auto c = EmitExpr(s->expr.get(), 0);
                os << ((c.type.IsScalar() && c.type.base != BaseType::Bool)
                           ? CoerceExpr(c.code, c.type, Type::MakeScalar(BaseType::Bool))
                           : c.code);
            }
            os << "; ";
            if (s->for_step) os << EmitExpr(s->for_step.get(), 0).code;
            os << ") ";
            if (s->then_branch && s->then_branch->kind == Stmt::Kind::Block) {
                os << "{\n";
                for (const auto &sub : s->then_branch->stmts) EmitStmt(sub.get(), os, indent + 1);
                EmitIndent(os, indent);
                os << "}\n";
            } else {
                os << "\n";
                EmitStmt(s->then_branch.get(), os, indent + 1);
            }
            PopScope();
            break;
        }
        case Stmt::Kind::While: {
            auto c = EmitExpr(s->expr.get(), 0);
            const std::string cc = (c.type.IsScalar() && c.type.base != BaseType::Bool)
                                       ? CoerceExpr(c.code, c.type, Type::MakeScalar(BaseType::Bool))
                                       : c.code;
            EmitIndent(os, indent);
            os << "while (" << cc << ")\n";
            EmitStmt(s->then_branch.get(), os, indent + 1);
            break;
        }
        case Stmt::Kind::DoWhile: {
            EmitIndent(os, indent);
            os << "do\n";
            EmitStmt(s->then_branch.get(), os, indent + 1);
            auto c = EmitExpr(s->expr.get(), 0);
            const std::string cc = (c.type.IsScalar() && c.type.base != BaseType::Bool)
                                       ? CoerceExpr(c.code, c.type, Type::MakeScalar(BaseType::Bool))
                                       : c.code;
            EmitIndent(os, indent);
            os << "while (" << cc << ");\n";
            break;
        }
        case Stmt::Kind::Switch: {
            auto c = EmitExpr(s->expr.get(), 0);
            EmitIndent(os, indent);
            os << "switch (" << c.code << ") {\n";
            for (const auto &sc : s->cases) {
                EmitIndent(os, indent);
                if (sc.is_default) os << "default:\n";
                else os << "case " << EmitExpr(sc.value.get(), 0).code << ":\n";
                for (const auto &sub : sc.stmts) EmitStmt(sub.get(), os, indent + 1);
            }
            EmitIndent(os, indent);
            os << "}\n";
            break;
        }
        case Stmt::Kind::Return:
            EmitIndent(os, indent);
            if (in_entry_func_) {
                EmitEntryReturnFlush(os, s->expr.get(), true);
                os << "\n";
            } else if (s->expr) {
                auto rv = EmitExpr(s->expr.get(), 0);
                os << "return " << CoerceExpr(rv.code, rv.type, current_fn_ret_type_) << ";\n";
            } else {
                os << "return;\n";
            }
            break;
        case Stmt::Kind::Break:
            EmitIndent(os, indent);
            os << "break;\n";
            break;
        case Stmt::Kind::Continue:
            EmitIndent(os, indent);
            os << "continue;\n";
            break;
        case Stmt::Kind::Discard:
            EmitIndent(os, indent);
            os << "discard;\n";
            break;
        }
    }

    Type current_fn_ret_type_;

    // ---- Stage & Pass Emission ----

    std::unordered_set<std::string> ComputeReachableHelpers(const std::string &entry_name) const {
        std::unordered_set<std::string> visited;
        std::vector<std::string> worklist = {entry_name};
        while (!worklist.empty()) {
            const std::string cur = worklist.back();
            worklist.pop_back();
            if (!visited.insert(cur).second) continue;
            auto it = functions_.find(cur);
            if (it == functions_.end() || !it->second->body) continue;
            std::unordered_set<std::string> calls;
            CollectCalledNamesStmt(it->second->body.get(), calls);
            for (const auto &c : calls) {
                if (functions_.count(c) > 0 && visited.count(c) == 0) {
                    worklist.push_back(c);
                }
            }
        }
        visited.erase(entry_name);
        return visited;
    }

    void EmitHelperSignature(const FunctionDecl &fn, std::ostringstream &os) const {
        os << GlslTypeName(fn.return_type) << " " << SanitizeGlslIdent(fn.name) << "(";
        for (size_t i = 0; i < fn.params.size(); ++i) {
            const auto &p = fn.params[i];
            if (i > 0) os << ", ";
            if (p.is_inout) os << "inout ";
            else if (p.is_out) os << "out ";
            else if (p.is_const) os << "const ";
            Type pbase = p.type;
            pbase.is_array = false;
            os << GlslTypeName(pbase) << " " << SanitizeGlslIdent(p.name);
            if (p.is_array) os << "[" << std::max(1, p.array_len) << "]";
        }
        os << ")";
    }

    void EmitHelperFunction(const FunctionDecl &fn, std::ostringstream &os) {
        in_entry_func_ = false;
        current_fn_ret_type_ = fn.return_type;
        EmitHelperSignature(fn, os);
        PushScope();
        for (const auto &p : fn.params) {
            Symbol sym;
            sym.name = p.name;
            sym.glsl_name = SanitizeGlslIdent(p.name);
            sym.type = p.type;
            sym.kind = Symbol::Kind::Param;
            DefineSymbol(sym);
        }
        os << " {\n";
        if (fn.body && fn.body->kind == Stmt::Kind::Block) {
            for (const auto &sub : fn.body->stmts) EmitStmt(sub.get(), os, 1);
        }
        PopScope();
        os << "}\n\n";
    }

    // Generate initialization expression for a PS input parameter or struct field by semantic.
    std::string PsInputInitForSemantic(const Type &t, const std::string &sem) {
        std::string sb;
        int idx = 0;
        SplitSemantic(sem, sb, idx);

        if (sb == "SV_POSITION" || sb == "VPOS" || sb == "POSITION") {
            pass_uses_sv_pos_ = true;
            const std::string full =
                "vec4(gl_FragCoord.xy * artc_sv_pos_scale.xy + artc_sv_pos_scale.zw, gl_FragCoord.z, gl_FragCoord.w)";
            return CoerceExpr(full, Type::MakeVec(BaseType::Float, 4), t);
        }
        if (sb == "TEXCOORD") {
            const std::string vname = "resultCoord" + std::to_string(idx);
            // If custom VS already registered this varying with a specific type, match it!
            Type vty = Type::MakeVec(BaseType::Float, 2);
            auto vit = vs_out_varyings_.find(vname);
            if (vit != vs_out_varyings_.end()) {
                vty = vit->second;
            } else if (idx >= 2 && t.IsVector()) {
                vty = t;
            }
            RegisterPsVarying(vname, vty);
            if (t.IsVector() && t.cols > vty.cols) {
                if (t.cols == 4 && vty.cols == 2) return "vec4(" + vname + ", 0.0, 1.0)";
                if (t.cols == 3 && vty.cols == 2) return "vec3(" + vname + ", 0.0)";
            }
            return CoerceExpr(vname, vty, t);
        }
        if (sb == "COLOR") {
            const std::string vname = "artc_v_color" + std::to_string(idx);
            if (vs_out_varyings_.count(vname) > 0) {
                RegisterPsVarying(vname, vs_out_varyings_.at(vname));
                return CoerceExpr(vname, vs_out_varyings_.at(vname), t);
            }
            return (idx == 0) ? CoerceExpr("vec4(1.0)", Type::MakeVec(BaseType::Float, 4), t)
                              : DefaultZeroValue(t);
        }
        if (sb == "SV_ISFRONTFACE" || sb == "VFACE") {
            if (t.base == BaseType::Bool) return "gl_FrontFacing";
            return "(gl_FrontFacing ? 1.0 : -1.0)";
        }
        return DefaultZeroValue(t);
    }

    // Generate initialization expression for a custom VS input parameter or struct field.
    std::string VsInputInitForSemantic(const Type &t, const std::string &sem) {
        std::string sb;
        int idx = 0;
        SplitSemantic(sem, sb, idx);
        if (sb == "POSITION" || sb == "SV_POSITION") {
            if (t.IsVector() && t.cols == 2) return "a_pos";
            if (t.IsVector() && t.cols == 3) return "vec3(a_pos, 0.0)";
            return "vec4(a_pos, 0.0, 1.0)";
        }
        if (sb == "TEXCOORD") {
            if (t.IsVector() && t.cols == 4) return "vec4(a_uv, 0.0, 1.0)";
            if (t.IsVector() && t.cols == 3) return "vec3(a_uv, 0.0)";
            return CoerceExpr("a_uv", Type::MakeVec(BaseType::Float, 2), t);
        }
        if (sb == "COLOR") {
            return CoerceExpr("vec4(1.0)", Type::MakeVec(BaseType::Float, 4), t);
        }
        return DefaultZeroValue(t);
    }

    void EmitMatrixHelpers(std::ostringstream &os) const {
        for (int n = 2; n <= 4; ++n) {
            if (needs_row_helper_[n]) {
                os << "vec" << n << " artc_mat" << n << "_row(mat" << n << " m, int r) {\n";
                os << "    return vec" << n << "(";
                for (int c = 0; c < n; ++c) {
                    if (c > 0) os << ", ";
                    os << "m[" << c << "][r]";
                }
                os << ");\n}\n";
            }
            if (needs_mat_from_rows_[n]) {
                os << "mat" << n << " artc_mat" << n << "_from_rows(";
                for (int r = 0; r < n; ++r) {
                    if (r > 0) os << ", ";
                    os << "vec" << n << " r" << r;
                }
                os << ") {\n    return mat" << n << "(";
                bool first = true;
                for (int c = 0; c < n; ++c) {
                    for (int r = 0; r < n; ++r) {
                        if (!first) os << ", ";
                        first = false;
                        os << "r" << r << "[" << c << "]";
                    }
                }
                os << ");\n}\n";
            }
        }
    }

    void EmitGlobalDeclsSection(std::ostringstream &os, bool is_vertex,
                                const std::vector<TextureBinding> &stage_textures) {
        // 1. Structs
        for (const auto *sd : struct_order_) {
            os << "struct " << sd->name << " {\n";
            for (const auto &f : sd->fields) {
                Type fb = f.type;
                fb.is_array = false;
                os << "    " << GlslTypeName(fb) << " " << SanitizeGlslIdent(f.name);
                if (f.is_array) os << "[" << std::max(1, f.array_len) << "]";
                os << ";\n";
            }
            os << "};\n\n";
        }

        // 2. Constant buffers (UBO layout(std140) when has_ubo, else flattened uniforms)
        if (target_.has_ubo) {
            for (const auto &cb : cbuffers_) {
                if (cb.glsl_fields.empty()) continue;
                os << "layout(std140) uniform " << cb.binding.block_name << " {\n";
                for (const auto &fld : cb.glsl_fields) {
                    os << "    " << fld << "\n";
                }
                os << "};\n\n";
            }
        } else {
            for (const auto &cb : cbuffers_) {
                for (const auto &fd : cb.flat_decls) {
                    Type tb = fd.type;
                    tb.is_array = false;
                    os << "uniform " << GlslTypeName(tb) << " " << fd.glsl_name;
                    if (fd.is_array) os << "[" << std::max(1, fd.array_len) << "]";
                    os << ";\n";
                }
            }
            if (!cbuffers_.empty()) os << "\n";
        }

        // 3. Global variables (uniforms, static consts, static vars)
        gles2_array_inits_.clear();
        for (const auto &gv : global_vars_) {
            const auto &vd = *gv.decl;
            const auto &d = vd.vars[gv.var_index];
            const std::string safe_gname = SanitizeGlslIdent(d.name);
            Type base_ty = vd.type;
            base_ty.is_array = false;
            Type full_ty = vd.type;
            if (d.is_array) {
                full_ty.is_array = true;
                full_ty.array_len = static_cast<uint32_t>(std::max(1, d.array_len));
            }
            if (vd.is_const) {
                if (!modern_glsl_ && d.is_array && d.init && d.init->kind == Expr::Kind::InitList) {
                    const int len = std::max(d.array_len, static_cast<int>(d.init->args.size()));
                    os << GlslTypeName(base_ty) << " " << safe_gname << "[" << len << "];\n";
                    for (size_t k = 0; k < d.init->args.size(); ++k) {
                        auto a = EmitExpr(d.init->args[k].get(), 0);
                        gles2_array_inits_.push_back(
                            safe_gname + "[" + std::to_string(k) + "] = " +
                            CoerceExpr(a.code, a.type, base_ty) + ";");
                    }
                } else {
                    os << "const " << GlslTypeName(base_ty) << " " << safe_gname;
                    if (d.is_array) os << "[" << std::max(1, d.array_len) << "]";
                    if (d.init) os << " = " << EmitVarInitExpr(full_ty, d);
                    os << ";\n";
                }
            } else if (vd.is_static) {
                os << GlslTypeName(base_ty) << " " << safe_gname;
                if (d.is_array) os << "[" << std::max(1, d.array_len) << "]";
                if (d.init && (!d.is_array || modern_glsl_)) {
                    os << " = " << EmitVarInitExpr(full_ty, d);
                }
                os << ";\n";
            } else {
                // Top-level effect uniform (never emit initializer on uniform for ES/Core portability).
                os << "uniform " << GlslTypeName(base_ty) << " " << safe_gname;
                if (d.is_array) os << "[" << std::max(1, d.array_len) << "]";
                os << ";\n";
            }
        }

        // 4. Samplers / textures
        std::unordered_set<std::string> emitted_samplers;
        for (const auto &tb : stage_textures) {
            if (!emitted_samplers.insert(tb.glsl_name).second) continue;
            Type st;
            st.base = BaseType::Texture2D;
            if (tb.sample_type == ScalarType::UInt) st.sample_base = BaseType::UInt;
            else if (tb.sample_type == ScalarType::Int) st.sample_base = BaseType::Int;
            else st.sample_base = BaseType::Float;
            os << "uniform " << GlslTypeName(st) << " " << tb.glsl_name << ";\n";
        }
        // Legacy TranslateHlslToGlsl compatibility: keep declared D3D9 samplers visible too.
        if (target_.legacy_translate_mode && !is_vertex) {
            for (const auto &tname : texture_order_) {
                if (emitted_samplers.insert(tname).second) {
                    os << "uniform sampler2D " << tname << ";\n";
                }
            }
        }
    }

    bool CompileStage(const FunctionDecl &entry, bool is_vertex, std::string &out_glsl) {
        in_vertex_stage_ = is_vertex;
        for (int i = 0; i < 5; ++i) {
            needs_row_helper_[i] = false;
            needs_mat_from_rows_[i] = false;
        }
        PopulateGlobalScope();

        const auto reachable = ComputeReachableHelpers(entry.name);

        // Emit helpers and main body into a temporary stream first so we discover
        // all referenced textures, varyings, SV_Position, MRT outputs, and helpers!
        std::ostringstream proto_os;
        std::ostringstream body_os;
        for (const auto *fn : func_order_) {
            if (reachable.count(fn->name) > 0) {
                EmitHelperSignature(*fn, proto_os);
                proto_os << ";\n";
            }
        }
        for (const auto *fn : func_order_) {
            if (reachable.count(fn->name) > 0) {
                EmitHelperFunction(*fn, body_os);
                if (!err_.empty()) return false;
            }
        }

        // Setup entry point metadata
        in_entry_func_ = true;
        entry_returns_void_ = (entry.return_type.base == BaseType::Void);
        entry_return_type_ = entry.return_type;
        entry_return_semantic_ = entry.return_semantic;
        current_fn_ret_type_ = entry.return_type;
        entry_out_color_params_.clear();
        vs_out_params_.clear();

        if (!is_vertex) {
            // Determine num_mrt from return type/semantic or out params.
            int max_target = 0;
            if (!entry_returns_void_) {
                if (entry.return_type.base == BaseType::Struct) {
                    auto it = structs_.find(entry.return_type.struct_name);
                    if (it != structs_.end()) {
                        for (const auto &f : it->second->fields) {
                            std::string sb;
                            int idx = 0;
                            SplitSemantic(f.semantic, sb, idx);
                            if (sb == "SV_TARGET" || sb == "COLOR") {
                                if (idx >= 4) {
                                    Error(f.line, "unsupported MRT target index SV_Target" +
                                                      std::to_string(idx) + " (maximum 4 targets)");
                                    return false;
                                }
                                max_target = std::max(max_target, idx);
                            }
                        }
                    }
                } else {
                    std::string sb;
                    int idx = 0;
                    SplitSemantic(entry.return_semantic, sb, idx);
                    if ((sb == "SV_TARGET" || sb == "COLOR") && idx >= 4) {
                        Error(entry.line, "unsupported MRT target index SV_Target" +
                                              std::to_string(idx) + " (maximum 4 targets)");
                        return false;
                    }
                    if (sb == "SV_TARGET" || sb == "COLOR") max_target = std::max(max_target, idx);
                }
            }
            for (const auto &p : entry.params) {
                if (p.is_out || p.is_inout) {
                    std::string sb;
                    int idx = 0;
                    SplitSemantic(p.semantic, sb, idx);
                    if (sb == "SV_TARGET" || sb == "COLOR") {
                        if (idx >= 4) {
                            Error(p.line, "unsupported MRT target index SV_Target" +
                                              std::to_string(idx) + " (maximum 4 targets)");
                            return false;
                        }
                        max_target = std::max(max_target, idx);
                        entry_out_color_params_.push_back({SanitizeGlslIdent(p.name), idx});
                    }
                }
            }
            pass_num_mrt_ = std::max(1, max_target + 1);
            if (!modern_glsl_ || !target_.has_mrt) {
                pass_num_mrt_ = 1;
            }
        }

        // Emit main() prologue + body
        std::ostringstream main_os;
        main_os << "void main() {\n";
        PushScope();

        for (const auto &p : entry.params) {
            if (p.name.empty()) continue;
            const std::string safe_pname = SanitizeGlslIdent(p.name);
            Symbol sym;
            sym.name = p.name;
            sym.glsl_name = safe_pname;
            sym.type = p.type;
            sym.kind = Symbol::Kind::Param;
            sym.semantic = p.semantic;
            DefineSymbol(sym);

            if (p.is_out || p.is_inout) {
                main_os << "    " << GlslTypeName(p.type) << " " << safe_pname << " = "
                        << DefaultZeroValue(p.type) << ";\n";
                if (is_vertex) vs_out_params_.push_back({safe_pname, p.type, p.semantic});
                continue;
            }

            if (p.type.base == BaseType::Struct) {
                main_os << "    " << p.type.struct_name << " " << safe_pname << ";\n";
                auto it = structs_.find(p.type.struct_name);
                if (it != structs_.end()) {
                    for (const auto &f : it->second->fields) {
                        const std::string init = is_vertex
                                                     ? VsInputInitForSemantic(f.type, f.semantic)
                                                     : PsInputInitForSemantic(f.type, f.semantic);
                        main_os << "    " << safe_pname << "." << SanitizeGlslIdent(f.name)
                                << " = " << init << ";\n";
                    }
                }
            } else {
                const std::string init = is_vertex
                                             ? VsInputInitForSemantic(p.type, p.semantic)
                                             : PsInputInitForSemantic(p.type, p.semantic);
                main_os << "    " << GlslTypeName(p.type) << " " << safe_pname << " = " << init << ";\n";
            }
        }

        if (entry.body && entry.body->kind == Stmt::Kind::Block) {
            for (const auto &sub : entry.body->stmts) {
                EmitStmt(sub.get(), main_os, 1);
                if (!err_.empty()) return false;
            }
        }

        // Flush void entry point outputs on fall-through
        if (entry_returns_void_) {
            if (is_vertex && !vs_out_params_.empty()) {
                main_os << "    ";
                EmitEntryReturnFlush(main_os, nullptr, false);
                main_os << "\n";
            } else if (!is_vertex && !entry_out_color_params_.empty()) {
                const std::string out0 = modern_glsl_ ? "artc_frag_color" : "gl_FragColor";
                for (const auto &oc : entry_out_color_params_) {
                    if (oc.second == 0) {
                        main_os << "    " << out0 << " = " << oc.first << ";\n";
                    } else if (modern_glsl_ && target_.has_mrt && oc.second < 4) {
                        main_os << "    artc_frag_color" << oc.second << " = " << oc.first << ";\n";
                    }
                }
            }
        }

        PopScope();
        main_os << "}\n";

        // Assemble final GLSL header + declarations + helpers + main.
        std::ostringstream final_os;
        if (target_.is_core_profile) {
            final_os << "#version " << EffectiveGlslVersion() << " core\n";
        } else if (target_.is_es3) {
            final_os << "#version 300 es\nprecision highp float;\nprecision highp int;\n";
        } else if (!target_.legacy_translate_mode) {
            final_os << "precision highp float;\n";
        }

        // Stage inputs / outputs
        if (is_vertex) {
            if (modern_glsl_) {
                final_os << "layout(location = 0) in vec2 a_pos;\n";
                final_os << "layout(location = 1) in vec2 a_uv;\n";
                final_os << "uniform float artc_top_down;\n";
                for (const auto &vn : vs_out_varying_order_) {
                    final_os << "out " << GlslTypeName(vs_out_varyings_.at(vn)) << " " << vn << ";\n";
                }
            } else {
                final_os << "attribute vec2 a_pos;\n";
                final_os << "attribute vec2 a_uv;\n";
                final_os << "uniform float artc_top_down;\n";
                for (const auto &vn : vs_out_varying_order_) {
                    final_os << "varying " << GlslTypeName(vs_out_varyings_.at(vn)) << " " << vn << ";\n";
                }
            }
        } else {
            for (const auto &vn : ps_in_varying_order_) {
                if (modern_glsl_) {
                    final_os << "in " << GlslTypeName(ps_in_varyings_.at(vn)) << " " << vn << ";\n";
                } else {
                    final_os << "varying " << GlslTypeName(ps_in_varyings_.at(vn)) << " " << vn << ";\n";
                }
            }
            if (pass_uses_sv_pos_) {
                final_os << "uniform vec4 artc_sv_pos_scale;\n";
            }
            if (modern_glsl_) {
                final_os << "layout(location = 0) out vec4 artc_frag_color;\n";
                for (int i = 1; i < pass_num_mrt_; ++i) {
                    final_os << "layout(location = " << i << ") out vec4 artc_frag_color" << i << ";\n";
                }
            }
        }

        EmitGlobalDeclsSection(final_os, is_vertex, pass_textures_);
        EmitMatrixHelpers(final_os);
        const std::string protos = proto_os.str();
        if (!protos.empty()) final_os << protos << "\n";
        final_os << body_os.str();

        // Inject GLES2 global array initializers at top of main() if needed.
        std::string main_str = main_os.str();
        if (!gles2_array_inits_.empty()) {
            const size_t brace = main_str.find("{\n");
            if (brace != std::string::npos) {
                std::string init_block;
                for (const auto &stmt : gles2_array_inits_) init_block += "    " + stmt + "\n";
                main_str.insert(brace + 2, init_block);
            }
        }
        final_os << main_str;
        out_glsl = final_os.str();
        return err_.empty();
    }

    bool CompilePass(const FunctionDecl *vs_fn, const FunctionDecl *ps_fn, EffectPassIR &pass_ir) {
        pass_textures_.clear();
        pass_tex_key_to_idx_.clear();
        pass_tex_first_idx_.clear();
        pass_uses_back_ = false;
        pass_uses_sv_pos_ = false;
        pass_num_mrt_ = 1;
        ps_in_varyings_.clear();
        ps_in_varying_order_.clear();
        vs_out_varyings_.clear();
        vs_out_varying_order_.clear();

        if (vs_fn) {
            if (!CompileStage(*vs_fn, /*is_vertex=*/true, pass_ir.vs_source)) return false;
        }
        if (!CompileStage(*ps_fn, /*is_vertex=*/false, pass_ir.ps_source)) return false;

        // If custom VS missed a standard resultCoord0/resultCoord1 varying that PS reads,
        // inject pass-through assignment into VS so GL program linking never fails.
        if (vs_fn) {
            for (const auto &vn : ps_in_varying_order_) {
                if ((vn == "resultCoord0" || vn == "resultCoord1") &&
                    vs_out_varyings_.count(vn) == 0) {
                    const std::string decl = (modern_glsl_ ? "out vec2 " : "varying vec2 ") + vn + ";\n";
                    const size_t main_at = pass_ir.vs_source.find("void main()");
                    if (main_at != std::string::npos) {
                        pass_ir.vs_source.insert(main_at, decl);
                        const size_t open = pass_ir.vs_source.find("{\n", main_at);
                        if (open != std::string::npos) {
                            pass_ir.vs_source.insert(open + 2, "    " + vn + " = a_uv;\n");
                        }
                    }
                }
            }
        }

        for (const auto &cb : cbuffers_) {
            pass_ir.cbuffers.push_back(cb.binding);
        }
        pass_ir.textures = std::move(pass_textures_);
        pass_ir.uses_back = pass_uses_back_;
        pass_ir.uses_sv_position = pass_uses_sv_pos_;
        pass_ir.num_mrt = pass_num_mrt_;
        return true;
    }
};

} // namespace

bool EmitGlslEffect(const TranslationUnit &unit, const CodegenTarget &target,
                    EffectProgramIR &out_ir, std::string &out_error) {
    GlslCompiler compiler(unit, target);
    return compiler.Compile(out_ir, out_error);
}

} // namespace hlsl
} // namespace artc
