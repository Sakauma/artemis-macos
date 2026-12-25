#include "render/hlsl_ast.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

namespace artc {
namespace hlsl {
namespace {

std::string ToLower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool IsUnsupportedResourceType(const std::string &name) {
    static const std::unordered_set<std::string> kUnsupported = {
        "RWTexture1D", "RWTexture2D", "RWTexture3D",
        "RWTexture1DArray", "RWTexture2DArray",
        "RWBuffer", "RWStructuredBuffer", "RWByteAddressBuffer",
        "StructuredBuffer", "ByteAddressBuffer",
        "AppendStructuredBuffer", "ConsumeStructuredBuffer",
        "Texture1D", "Texture1DArray", "Texture2DArray",
        "Texture2DMS", "Texture2DMSArray", "Texture3D",
        "TextureCube", "TextureCubeArray", "Buffer",
        "InputPatch", "OutputPatch",
        "TriangleStream", "LineStream", "PointStream",
    };
    return kUnsupported.count(name) > 0;
}

bool IsUnsupportedStageProfile(const std::string &profile) {
    const std::string p = ToLower(profile);
    return p.rfind("gs_", 0) == 0 || p.rfind("cs_", 0) == 0 ||
           p.rfind("hs_", 0) == 0 || p.rfind("ds_", 0) == 0 ||
           p.rfind("ms_", 0) == 0 || p.rfind("as_", 0) == 0 ||
           p.rfind("lib_", 0) == 0;
}

bool IsUnsupportedStageType(const std::string &name) {
    return name == "GeometryShader" || name == "ComputeShader" ||
           name == "HullShader" || name == "DomainShader";
}

bool IsIgnoredStateObjectType(const std::string &name) {
    return name == "RasterizerState" || name == "DepthStencilState";
}

bool ParseBlendFactor(const std::string &raw, BlendFactor &out) {
    std::string s = ToLower(raw);
    // Strip optional D3D11_BLEND_ / D3DBLEND_ prefix.
    if (s.rfind("d3d11_blend_", 0) == 0) s.erase(0, 12);
    else if (s.rfind("d3d10_blend_", 0) == 0) s.erase(0, 12);
    else if (s.rfind("d3dblend_", 0) == 0) s.erase(0, 9);
    // Normalize underscores so SRC_ALPHA and SRCALPHA both match.
    std::string compact;
    for (char c : s) {
        if (c != '_') compact += c;
    }
    if (compact == "zero") { out = BlendFactor::Zero; return true; }
    if (compact == "one") { out = BlendFactor::One; return true; }
    if (compact == "srccolor") { out = BlendFactor::SrcColor; return true; }
    if (compact == "invsrccolor") { out = BlendFactor::InvSrcColor; return true; }
    if (compact == "srcalpha") { out = BlendFactor::SrcAlpha; return true; }
    if (compact == "invsrcalpha") { out = BlendFactor::InvSrcAlpha; return true; }
    if (compact == "destalpha" || compact == "dstalpha") { out = BlendFactor::DestAlpha; return true; }
    if (compact == "invdestalpha" || compact == "invdstalpha") { out = BlendFactor::InvDestAlpha; return true; }
    if (compact == "destcolor" || compact == "dstcolor") { out = BlendFactor::DestColor; return true; }
    if (compact == "invdestcolor" || compact == "invdstcolor") { out = BlendFactor::InvDestColor; return true; }
    return false;
}

bool ParseBlendOp(const std::string &raw, BlendOp &out) {
    std::string s = ToLower(raw);
    if (s.rfind("d3d11_blend_op_", 0) == 0) s.erase(0, 15);
    else if (s.rfind("d3d10_blend_op_", 0) == 0) s.erase(0, 15);
    else if (s.rfind("d3dblendop_", 0) == 0) s.erase(0, 11);
    std::string compact;
    for (char c : s) {
        if (c != '_') compact += c;
    }
    if (compact == "add") { out = BlendOp::Add; return true; }
    if (compact == "subtract") { out = BlendOp::Subtract; return true; }
    if (compact == "revsubtract") { out = BlendOp::RevSubtract; return true; }
    if (compact == "min") { out = BlendOp::Min; return true; }
    if (compact == "max") { out = BlendOp::Max; return true; }
    return false;
}

bool ParseSamplerAddress(const std::string &raw, SamplerAddress &out) {
    std::string s = ToLower(raw);
    if (s.rfind("d3d11_texture_address_", 0) == 0) s.erase(0, 22);
    else if (s.rfind("d3dtaddress_", 0) == 0) s.erase(0, 12);
    if (s == "wrap" || s == "repeat") { out = SamplerAddress::Wrap; return true; }
    if (s == "clamp" || s == "clamp_to_edge") { out = SamplerAddress::Clamp; return true; }
    if (s == "mirror" || s == "mirror_once" || s == "mirroronce") {
        out = SamplerAddress::Mirror;
        return true;
    }
    if (s == "border" || s == "clamp_to_border") { out = SamplerAddress::Border; return true; }
    return false;
}

void ApplyDx11FilterName(const std::string &raw, SamplerDesc &desc) {
    std::string s = ToLower(raw);
    if (s.rfind("d3d11_filter_", 0) == 0) s.erase(0, 13);
    if (s.find("min_point") != std::string::npos) {
        desc.min_filter = SamplerFilter::Point;
    } else if (s.find("min_linear") != std::string::npos) {
        desc.min_filter = SamplerFilter::Linear;
    }
    if (s.find("mag_point") != std::string::npos) {
        desc.mag_filter = SamplerFilter::Point;
    } else if (s.find("mag_linear") != std::string::npos) {
        desc.mag_filter = SamplerFilter::Linear;
    }
    if (s.find("min_mag_point") != std::string::npos ||
        s.find("min_mag_mip_point") != std::string::npos ||
        s == "point" || s == "none") {
        desc.min_filter = SamplerFilter::Point;
        desc.mag_filter = SamplerFilter::Point;
        desc.filter = SamplerFilter::Point;
    } else if (s.find("min_mag_linear") != std::string::npos ||
               s.find("min_mag_mip_linear") != std::string::npos ||
               s == "linear" || s.find("anisotropic") != std::string::npos) {
        desc.min_filter = SamplerFilter::Linear;
        desc.mag_filter = SamplerFilter::Linear;
        desc.filter = SamplerFilter::Linear;
    } else {
        desc.filter = (desc.min_filter == SamplerFilter::Point &&
                       desc.mag_filter == SamplerFilter::Point)
                          ? SamplerFilter::Point
                          : SamplerFilter::Linear;
    }
    desc.has_explicit_state = true;
}

class Parser {
public:
    explicit Parser(const std::vector<Token> &tokens) : toks_(tokens) {}

    bool ParseUnit(TranslationUnit &unit, std::string &out_error) {
        unit_ = &unit;
        while (!AtEnd() && err_.empty()) {
            if (Peek().kind == TokenKind::Pragma) {
                HandlePragma(Advance());
                continue;
            }
            if (Peek().kind == TokenKind::Semi) {
                Advance();
                continue;
            }
            if (!ParseTopLevel()) break;
        }
        if (!err_.empty()) {
            out_error = err_;
            return false;
        }
        return true;
    }

private:
    const std::vector<Token> &toks_;
    size_t pos_ = 0;
    TranslationUnit *unit_ = nullptr;
    std::string err_;
    bool default_row_major_ = false;
    std::unordered_set<std::string> known_structs_;
    std::unordered_map<std::string, Type> typedefs_;
    std::unordered_map<std::string, int> const_ints_;
    std::unordered_map<std::string, PassBlendState> blend_states_;

    const Token &Peek(size_t offset = 0) const {
        if (pos_ + offset >= toks_.size()) return toks_.back();
        return toks_[pos_ + offset];
    }

    const Token &Advance() {
        const Token &t = Peek();
        if (pos_ + 1 < toks_.size()) ++pos_;
        return t;
    }

    bool AtEnd() const { return Peek().kind == TokenKind::Eof; }

    bool Check(TokenKind k) const { return Peek().kind == k; }

    bool CheckIdent(const char *s) const {
        return Peek().kind == TokenKind::Ident && Peek().text == s;
    }

    bool Match(TokenKind k) {
        if (Check(k)) { Advance(); return true; }
        return false;
    }

    bool Expect(TokenKind k, const char *what) {
        if (Check(k)) { Advance(); return true; }
        Error(Peek().line, std::string("expected ") + what + ", got '" + Peek().text + "'");
        return false;
    }

    void Error(int line, const std::string &msg) {
        if (err_.empty()) {
            err_ = "HLSL parse error (line " + std::to_string(line) + "): " + msg;
        }
    }

    void HandlePragma(const Token &tok) {
        const std::string low = ToLower(tok.text);
        if (low.find("pack_matrix") != std::string::npos) {
            if (low.find("row_major") != std::string::npos) {
                default_row_major_ = true;
                unit_->default_row_major = true;
            } else if (low.find("column_major") != std::string::npos) {
                default_row_major_ = false;
                unit_->default_row_major = false;
            }
        }
    }

    // Parse and validate HLSL [attr(...)] brackets. Reject unsupported stage
    // attributes ([numthreads], [maxvertexcount], [domain], etc.).
    bool SkipAttributes() {
        while (Check(TokenKind::LBracket) && err_.empty()) {
            const int line = Peek().line;
            Advance(); // '['
            if (Check(TokenKind::Ident)) {
                const std::string attr = ToLower(Peek().text);
                if (attr == "numthreads") {
                    Error(line, "unsupported compute shader attribute '[numthreads]'");
                    return false;
                }
                if (attr == "maxvertexcount") {
                    Error(line, "unsupported geometry shader attribute '[maxvertexcount]'");
                    return false;
                }
                if (attr == "domain" || attr == "partitioning" ||
                    attr == "outputtopology" || attr == "patchconstantfunc" ||
                    attr == "outputcontrolpoints") {
                    Error(line, "unsupported tessellation shader attribute '[" + Peek().text + "]'");
                    return false;
                }
            }
            int depth = 1;
            while (!AtEnd() && depth > 0) {
                if (Check(TokenKind::LBracket)) ++depth;
                else if (Check(TokenKind::RBracket)) --depth;
                Advance();
            }
        }
        return err_.empty();
    }

    // Skip optional FX annotations `< string UIWidget = "..."; >`.
    void SkipAnnotation() {
        if (!Check(TokenKind::Less)) return;
        int depth = 0;
        while (!AtEnd()) {
            if (Check(TokenKind::Less)) ++depth;
            else if (Check(TokenKind::Greater)) {
                --depth;
                Advance();
                if (depth <= 0) break;
                continue;
            }
            Advance();
        }
    }

    bool IsTypeStart(size_t offset = 0) const {
        const Token &t = Peek(offset);
        if (t.kind != TokenKind::Ident) return false;
        const std::string &s = t.text;
        if (s == "snorm" || s == "unorm" || s == "vector" || s == "struct") return true;
        if (known_structs_.count(s) > 0) return true;
        if (typedefs_.count(s) > 0) return true;
        if (IsUnsupportedResourceType(s) || IsUnsupportedStageType(s)) return true;
        Type dummy;
        return ParseBuiltinTypeName(s, dummy);
    }

    bool IsDeclQualifier(const std::string &s) const {
        return s == "static" || s == "const" || s == "uniform" || s == "extern" ||
               s == "volatile" || s == "precise" || s == "shared" ||
               s == "row_major" || s == "column_major" ||
               s == "nointerpolation" || s == "linear" || s == "centroid" ||
               s == "noperspective" || s == "sample" || s == "groupshared" ||
               s == "globallycoherent";
    }

    bool IsParamQualifier(const std::string &s) const {
        return IsDeclQualifier(s) || s == "in" || s == "out" || s == "inout" ||
               s == "point" || s == "line" || s == "triangle" ||
               s == "lineadj" || s == "triangleadj";
    }

    bool ParseType(Type &out_type) {
        out_type = Type{};
        // Optional snorm/unorm modifier.
        while (CheckIdent("snorm") || CheckIdent("unorm")) {
            Advance();
        }
        if (CheckIdent("struct")) {
            Advance();
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected struct name");
                return false;
            }
            out_type.base = BaseType::Struct;
            out_type.struct_name = Advance().text;
            return true;
        }
        if (!Check(TokenKind::Ident)) {
            Error(Peek().line, "expected type name, got '" + Peek().text + "'");
            return false;
        }
        const Token tok = Advance();
        if (IsUnsupportedResourceType(tok.text)) {
            Error(tok.line, "unsupported DX11 resource '" + tok.text +
                                "': only 2D textures, SamplerState, and cbuffer/tbuffer are supported");
            return false;
        }
        if (IsUnsupportedStageType(tok.text)) {
            Error(tok.line, "unsupported shader stage object '" + tok.text + "'");
            return false;
        }

        // vector<T, N>
        if (tok.text == "vector" && Match(TokenKind::Less)) {
            Type elem;
            if (!ParseType(elem)) return false;
            Expect(TokenKind::Comma, "','");
            int n = 4;
            if (Check(TokenKind::IntLit)) {
                n = std::atoi(Advance().text.c_str());
            }
            Expect(TokenKind::Greater, "'>'");
            out_type = (n <= 1) ? Type::MakeScalar(elem.base)
                                : Type::MakeVec(elem.base, static_cast<uint8_t>(std::clamp(n, 2, 4)));
            return err_.empty();
        }
        // matrix<T, R, C>
        if (tok.text == "matrix" && Check(TokenKind::Less)) {
            Advance();
            Type elem;
            if (!ParseType(elem)) return false;
            Expect(TokenKind::Comma, "','");
            int r = 4, c = 4;
            if (Check(TokenKind::IntLit)) r = std::atoi(Advance().text.c_str());
            Expect(TokenKind::Comma, "','");
            if (Check(TokenKind::IntLit)) c = std::atoi(Advance().text.c_str());
            Expect(TokenKind::Greater, "'>'");
            out_type = Type::MakeMat(static_cast<uint8_t>(std::clamp(r, 2, 4)),
                                     static_cast<uint8_t>(std::clamp(c, 2, 4)));
            return err_.empty();
        }

        auto td_it = typedefs_.find(tok.text);
        if (td_it != typedefs_.end()) {
            out_type = td_it->second;
            return true;
        }

        if (known_structs_.count(tok.text) > 0) {
            out_type.base = BaseType::Struct;
            out_type.struct_name = tok.text;
            return true;
        }

        if (!ParseBuiltinTypeName(tok.text, out_type)) {
            Error(tok.line, "unknown type '" + tok.text + "'");
            return false;
        }

        if (tok.text == "Texture2D" || tok.text == "SamplerState" ||
            tok.text == "SamplerComparisonState") {
            unit_->has_dx11_features = true;
        }

        // Optional Texture2D<T> template argument.
        if (out_type.base == BaseType::Texture2D && Check(TokenKind::Less)) {
            unit_->has_dx11_features = true;
            Advance(); // '<'
            Type elem;
            if (!ParseType(elem)) return false;
            Expect(TokenKind::Greater, "'>'");
            out_type.sample_base = elem.base;
            out_type.sample_cols = elem.cols;
        }
        return err_.empty();
    }

    // Evaluate a simple constant integer expression (for array dimensions).
    bool EvalConstInt(const Expr *e, int &out) const {
        if (!e) return false;
        switch (e->kind) {
        case Expr::Kind::IntLit:
            out = static_cast<int>(std::strtoll(e->text.c_str(), nullptr, 0));
            return true;
        case Expr::Kind::Ident: {
            auto it = const_ints_.find(e->text);
            if (it != const_ints_.end()) { out = it->second; return true; }
            return false;
        }
        case Expr::Kind::Unary: {
            int v = 0;
            if (!EvalConstInt(e->lhs.get(), v)) return false;
            if (e->text == "-") { out = -v; return true; }
            if (e->text == "+") { out = v; return true; }
            if (e->text == "~") { out = ~v; return true; }
            return false;
        }
        case Expr::Kind::Binary: {
            int l = 0, r = 0;
            if (!EvalConstInt(e->lhs.get(), l) || !EvalConstInt(e->rhs.get(), r)) return false;
            if (e->text == "+") { out = l + r; return true; }
            if (e->text == "-") { out = l - r; return true; }
            if (e->text == "*") { out = l * r; return true; }
            if (e->text == "/" && r != 0) { out = l / r; return true; }
            if (e->text == "%" && r != 0) { out = l % r; return true; }
            if (e->text == "<<") { out = l << r; return true; }
            if (e->text == ">>") { out = l >> r; return true; }
            return false;
        }
        default:
            return false;
        }
    }

    // Parse optional `: SEMANTIC` / `: register(...)` / `: packoffset(...)` clauses.
    bool ParsePostDeclaratorClauses(std::string &semantic, std::string &reg_slot,
                                    std::string &packoffset) {
        while (Match(TokenKind::Colon) && err_.empty()) {
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected semantic, register, or packoffset after ':'");
                return false;
            }
            const std::string tag = Advance().text;
            const std::string low = ToLower(tag);
            if (low == "register") {
                if (!Expect(TokenKind::LParen, "'('")) return false;
                // Handle optional D3D9 profile prefix `register(ps, s0)` or SM5.1 `register(t0, space0)`.
                std::string first_arg;
                if (Check(TokenKind::Ident)) first_arg = Advance().text;
                if (Match(TokenKind::Comma)) {
                    std::string second_arg;
                    if (Check(TokenKind::Ident)) second_arg = Advance().text;
                    const std::string low_second = ToLower(second_arg);
                    if (low_second.rfind("space", 0) == 0) {
                        reg_slot = first_arg;
                    } else {
                        reg_slot = second_arg;
                    }
                } else {
                    reg_slot = first_arg;
                }
                while (!AtEnd() && !Check(TokenKind::RParen)) Advance();
                Expect(TokenKind::RParen, "')'");
            } else if (low == "packoffset") {
                unit_->has_dx11_features = true;
                if (!Expect(TokenKind::LParen, "'('")) return false;
                std::string po;
                if (Check(TokenKind::Ident)) po += Advance().text;
                if (Match(TokenKind::Dot)) {
                    po += '.';
                    if (Check(TokenKind::Ident)) po += Advance().text;
                }
                packoffset = po;
                Expect(TokenKind::RParen, "')'");
            } else {
                semantic = tag;
                const std::string up_sem = ToLower(semantic);
                if (up_sem == "sv_position" || up_sem.rfind("sv_target", 0) == 0 ||
                    up_sem == "sv_isfrontface") {
                    unit_->has_dx11_features = true;
                }
            }
        }
        return err_.empty();
    }

    // Parse `{ Filter = ...; AddressU = ...; BorderColor = ...; Texture = <tex>; }`
    bool ParseSamplerStateBlock(SamplerDesc &desc, std::string &bound_tex) {
        if (!Expect(TokenKind::LBrace, "'{'")) return false;
        desc.has_explicit_state = true;
        while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
            if (Match(TokenKind::Semi)) continue;
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected sampler state property name");
                return false;
            }
            const std::string key = ToLower(Advance().text);
            // Optional array index like BorderColor[0]
            if (Match(TokenKind::LBracket)) {
                while (!AtEnd() && !Check(TokenKind::RBracket)) Advance();
                Expect(TokenKind::RBracket, "']'");
            }
            if (!Expect(TokenKind::Assign, "'='")) return false;

            if (key == "texture") {
                // Texture = <textureFore>; or Texture = (textureFore); or Texture = textureFore;
                if (Match(TokenKind::Less)) {
                    if (Check(TokenKind::Ident)) bound_tex = Advance().text;
                    Expect(TokenKind::Greater, "'>'");
                } else if (Match(TokenKind::LParen)) {
                    if (Check(TokenKind::Ident)) bound_tex = Advance().text;
                    Expect(TokenKind::RParen, "')'");
                } else if (Check(TokenKind::Ident)) {
                    bound_tex = Advance().text;
                }
                Match(TokenKind::Semi);
                continue;
            }

            if (key == "filter") {
                if (Check(TokenKind::Ident)) {
                    ApplyDx11FilterName(Advance().text, desc);
                }
                Match(TokenKind::Semi);
                continue;
            }
            if (key == "minfilter") {
                if (Check(TokenKind::Ident)) {
                    const std::string v = ToLower(Advance().text);
                    desc.min_filter = (v == "point" || v == "none") ? SamplerFilter::Point : SamplerFilter::Linear;
                    desc.filter = (desc.min_filter == SamplerFilter::Point &&
                                   desc.mag_filter == SamplerFilter::Point)
                                      ? SamplerFilter::Point
                                      : SamplerFilter::Linear;
                }
                Match(TokenKind::Semi);
                continue;
            }
            if (key == "magfilter") {
                if (Check(TokenKind::Ident)) {
                    const std::string v = ToLower(Advance().text);
                    desc.mag_filter = (v == "point" || v == "none") ? SamplerFilter::Point : SamplerFilter::Linear;
                    desc.filter = (desc.min_filter == SamplerFilter::Point &&
                                   desc.mag_filter == SamplerFilter::Point)
                                      ? SamplerFilter::Point
                                      : SamplerFilter::Linear;
                }
                Match(TokenKind::Semi);
                continue;
            }
            if (key == "addressu") {
                if (Check(TokenKind::Ident)) ParseSamplerAddress(Advance().text, desc.address_u);
                Match(TokenKind::Semi);
                continue;
            }
            if (key == "addressv") {
                if (Check(TokenKind::Ident)) ParseSamplerAddress(Advance().text, desc.address_v);
                Match(TokenKind::Semi);
                continue;
            }
            if (key == "bordercolor") {
                auto parse_float_val = [&]() -> float {
                    float sign = 1.0f;
                    if (Match(TokenKind::Minus)) sign = -1.0f;
                    else Match(TokenKind::Plus);
                    if (Check(TokenKind::FloatLit) || Check(TokenKind::IntLit)) {
                        return sign * std::strtof(Advance().text.c_str(), nullptr);
                    }
                    return 0.0f;
                };
                if ((CheckIdent("float4") || CheckIdent("vec4")) && Peek(1).kind == TokenKind::LParen) {
                    Advance(); // float4
                    Advance(); // '('
                    float vals[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    int count = 0;
                    while (!AtEnd() && !Check(TokenKind::RParen) && count < 4) {
                        vals[count++] = parse_float_val();
                        if (!Match(TokenKind::Comma)) break;
                    }
                    if (count == 1) {
                        for (int c = 0; c < 4; ++c) desc.border_color[c] = vals[0];
                    } else {
                        for (int c = 0; c < 4; ++c) desc.border_color[c] = vals[c];
                    }
                    Expect(TokenKind::RParen, "')'");
                } else if (Match(TokenKind::LBrace)) {
                    for (int c = 0; c < 4 && !Check(TokenKind::RBrace); ++c) {
                        desc.border_color[c] = parse_float_val();
                        Match(TokenKind::Comma);
                    }
                    Expect(TokenKind::RBrace, "'}'");
                } else if (Check(TokenKind::IntLit)) {
                    // D3D9 0xAARRGGBB hex color
                    const uint32_t argb = static_cast<uint32_t>(
                        std::strtoull(Advance().text.c_str(), nullptr, 0));
                    desc.border_color[0] = ((argb >> 16) & 0xFF) / 255.0f;
                    desc.border_color[1] = ((argb >> 8) & 0xFF) / 255.0f;
                    desc.border_color[2] = (argb & 0xFF) / 255.0f;
                    desc.border_color[3] = ((argb >> 24) & 0xFF) / 255.0f;
                } else {
                    while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
                }
                Match(TokenKind::Semi);
                continue;
            }

            // Skip any other sampler state field (MipFilter, MaxAnisotropy, etc.)
            while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
            Match(TokenKind::Semi);
        }
        return Expect(TokenKind::RBrace, "'}'");
    }

    bool ParseBlendStateObject() {
        Advance(); // 'BlendState'
        std::string name;
        if (Check(TokenKind::Ident)) name = Advance().text;
        PassBlendState st;
        st.override_blend = true;
        if (Match(TokenKind::LBrace)) {
            while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
                if (Match(TokenKind::Semi)) continue;
                if (!Check(TokenKind::Ident)) { Advance(); continue; }
                const std::string key = ToLower(Advance().text);
                if (Match(TokenKind::LBracket)) {
                    while (!AtEnd() && !Check(TokenKind::RBracket)) Advance();
                    Expect(TokenKind::RBracket, "']'");
                }
                if (!Match(TokenKind::Assign)) {
                    while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
                    Match(TokenKind::Semi);
                    continue;
                }
                std::string val;
                if (Check(TokenKind::Ident) || Check(TokenKind::IntLit)) val = Advance().text;
                const std::string low_val = ToLower(val);
                if (key == "blendenable" || key == "alphablendenable") {
                    st.alpha_blend_enable = (low_val == "true" || low_val == "1");
                } else if (key == "srcblend") {
                    ParseBlendFactor(val, st.src_blend);
                } else if (key == "destblend") {
                    ParseBlendFactor(val, st.dest_blend);
                } else if (key == "blendop") {
                    ParseBlendOp(val, st.blend_op);
                } else if (key == "srcblendalpha") {
                    ParseBlendFactor(val, st.src_blend_alpha);
                } else if (key == "destblendalpha") {
                    ParseBlendFactor(val, st.dest_blend_alpha);
                } else if (key == "blendopalpha") {
                    ParseBlendOp(val, st.blend_op_alpha);
                }
                while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
                Match(TokenKind::Semi);
            }
            Expect(TokenKind::RBrace, "'}'");
        }
        Match(TokenKind::Semi);
        if (!name.empty()) blend_states_[name] = st;
        return err_.empty();
    }

    bool ParseStruct() {
        const int line = Peek().line;
        Advance(); // 'struct'
        if (!Check(TokenKind::Ident)) {
            Error(Peek().line, "expected struct name");
            return false;
        }
        StructDecl sd;
        sd.line = line;
        sd.name = Advance().text;
        known_structs_.insert(sd.name);
        if (!Expect(TokenKind::LBrace, "'{'")) return false;
        while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
            if (Match(TokenKind::Semi)) continue;
            bool row_maj = false, col_maj = false;
            while (Check(TokenKind::Ident) && IsDeclQualifier(Peek().text)) {
                const std::string q = Advance().text;
                if (q == "row_major") row_maj = true;
                else if (q == "column_major") col_maj = true;
            }
            Type ftype;
            if (!ParseType(ftype)) return false;
            if (row_maj) ftype.row_major = true;
            else if (col_maj) ftype.row_major = false;
            else ftype.row_major = default_row_major_;

            do {
                if (!Check(TokenKind::Ident)) {
                    Error(Peek().line, "expected field name in struct " + sd.name);
                    return false;
                }
                StructField f;
                f.line = Peek().line;
                f.type = ftype;
                f.name = Advance().text;
                f.has_row_major_qual = row_maj;
                f.has_col_major_qual = col_maj;
                if (Match(TokenKind::LBracket)) {
                    f.is_array = true;
                    f.type.is_array = true;
                    if (!Check(TokenKind::RBracket)) {
                        auto sz = ParseExpr();
                        int len = 0;
                        if (EvalConstInt(sz.get(), len) && len > 0) {
                            f.array_len = len;
                            f.type.array_len = static_cast<uint32_t>(len);
                        }
                    }
                    Expect(TokenKind::RBracket, "']'");
                }
                std::string dummy_reg, dummy_po;
                if (!ParsePostDeclaratorClauses(f.semantic, dummy_reg, dummy_po)) return false;
                sd.fields.push_back(std::move(f));
            } while (Match(TokenKind::Comma));
            Expect(TokenKind::Semi, "';'");
        }
        if (!Expect(TokenKind::RBrace, "'}'")) return false;

        TopLevelDecl td;
        td.kind = TopLevelDecl::Kind::Struct;
        td.struct_decl = std::move(sd);
        const std::string sname = td.struct_decl.name;
        unit_->decls.push_back(std::move(td));

        // Handle optional trailing global variable `struct Foo { ... } g_foo;`
        if (Check(TokenKind::Ident)) {
            VarDecl vd;
            vd.line = Peek().line;
            vd.type.base = BaseType::Struct;
            vd.type.struct_name = sname;
            if (!ParseVarDeclarators(vd, /*allow_sampler_block=*/false)) return false;
            Expect(TokenKind::Semi, "';'");
            TopLevelDecl gtd;
            gtd.kind = TopLevelDecl::Kind::GlobalVar;
            gtd.var_decl = std::move(vd);
            unit_->decls.push_back(std::move(gtd));
        } else {
            Match(TokenKind::Semi);
        }
        return err_.empty();
    }

    bool ParseCBuffer() {
        const int line = Peek().line;
        const bool is_tb = CheckIdent("tbuffer");
        Advance(); // cbuffer / tbuffer
        unit_->has_dx11_features = true;

        CBufferDecl cb;
        cb.line = line;
        cb.is_tbuffer = is_tb;
        if (Check(TokenKind::Ident)) {
            cb.name = Advance().text;
        } else {
            cb.name = "$Globals";
        }
        std::string sem, reg, po;
        if (!ParsePostDeclaratorClauses(sem, reg, po)) return false;
        if (!reg.empty() && (reg[0] == 'b' || reg[0] == 'B' || reg[0] == 't' || reg[0] == 'T')) {
            cb.reg_b = std::atoi(reg.c_str() + 1);
        }
        if (!Expect(TokenKind::LBrace, "'{'")) return false;
        while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
            if (Match(TokenKind::Semi)) continue;
            VarDecl member;
            if (!ParseVarDecl(member, /*is_local=*/false, /*allow_sampler_block=*/false)) {
                return false;
            }
            cb.members.push_back(std::move(member));
        }
        if (!Expect(TokenKind::RBrace, "'}'")) return false;
        Match(TokenKind::Semi); // optional in HLSL

        TopLevelDecl td;
        td.kind = TopLevelDecl::Kind::CBuffer;
        td.cbuffer_decl = std::move(cb);
        unit_->decls.push_back(std::move(td));
        return err_.empty();
    }

    // Parse `CompileShader(profile, entry())` or `compile profile entry()`
    bool ParseShaderCompileRef(std::string &out_profile, std::string &out_entry, int line) {
        if (CheckIdent("NULL") || (Check(TokenKind::IntLit) && Peek().text == "0")) {
            Advance();
            out_profile.clear();
            out_entry.clear();
            return true;
        }
        if (CheckIdent("CompileShader")) {
            Advance();
            if (!Expect(TokenKind::LParen, "'('")) return false;
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected shader profile in CompileShader(...)");
                return false;
            }
            out_profile = Advance().text;
            if (IsUnsupportedStageProfile(out_profile)) {
                Error(line, "unsupported shader profile '" + out_profile + "'");
                return false;
            }
            if (!Expect(TokenKind::Comma, "','")) return false;
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected entry function name in CompileShader(...)");
                return false;
            }
            out_entry = Advance().text;
            // Optional `()` argument list on entry function.
            if (Match(TokenKind::LParen)) {
                int depth = 1;
                while (!AtEnd() && depth > 0) {
                    if (Check(TokenKind::LParen)) ++depth;
                    else if (Check(TokenKind::RParen)) --depth;
                    Advance();
                }
            }
            return Expect(TokenKind::RParen, "')'");
        }
        if (CheckIdent("compile")) {
            Advance();
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected shader profile after 'compile'");
                return false;
            }
            out_profile = Advance().text;
            if (IsUnsupportedStageProfile(out_profile)) {
                Error(line, "unsupported shader profile '" + out_profile + "'");
                return false;
            }
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected entry function name after profile");
                return false;
            }
            out_entry = Advance().text;
            if (Match(TokenKind::LParen)) {
                int depth = 1;
                while (!AtEnd() && depth > 0) {
                    if (Check(TokenKind::LParen)) ++depth;
                    else if (Check(TokenKind::RParen)) --depth;
                    Advance();
                }
            }
            return true;
        }
        // Reference to a precompiled shader variable (e.g. `SetGeometryShader(myGS)`).
        if (Check(TokenKind::Ident)) {
            out_entry = Advance().text;
            return true;
        }
        return true;
    }

    bool ParseTechnique() {
        const int line = Peek().line;
        const std::string kw = Advance().text; // technique / technique10 / technique11
        TechniqueDecl tech;
        tech.line = line;
        tech.is_dx11 = (kw == "technique10" || kw == "technique11");
        if (tech.is_dx11) unit_->has_dx11_features = true;

        if (Check(TokenKind::Ident)) tech.name = Advance().text;
        SkipAnnotation();
        if (!Expect(TokenKind::LBrace, "'{'")) return false;

        while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
            if (Match(TokenKind::Semi)) continue;
            if (CheckIdent("pass")) {
                const int pass_line = Peek().line;
                Advance();
                PassDecl pass;
                pass.line = pass_line;
                if (Check(TokenKind::Ident)) pass.name = Advance().text;
                SkipAnnotation();
                if (!Expect(TokenKind::LBrace, "'{'")) return false;
                while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
                    if (Match(TokenKind::Semi)) continue;
                    if (!Check(TokenKind::Ident)) { Advance(); continue; }
                    const int stmt_line = Peek().line;
                    const std::string key = Advance().text;
                    const std::string low_key = ToLower(key);

                    // DX11 FX11 function-call state setters: SetVertexShader(...), SetPixelShader(...), etc.
                    if (Match(TokenKind::LParen)) {
                        if (low_key == "setvertexshader") {
                            if (!ParseShaderCompileRef(pass.vs_profile, pass.vs_entry, stmt_line))
                                return false;
                            Expect(TokenKind::RParen, "')'");
                        } else if (low_key == "setpixelshader") {
                            if (!ParseShaderCompileRef(pass.ps_profile, pass.ps_entry, stmt_line))
                                return false;
                            Expect(TokenKind::RParen, "')'");
                        } else if (low_key == "setgeometryshader" ||
                                   low_key == "setcomputeshader" ||
                                   low_key == "sethullshader" ||
                                   low_key == "setdomainshader") {
                            // NULL or 0 disables the stage (standard FX11 idiom).
                            if (CheckIdent("NULL") ||
                                (Check(TokenKind::IntLit) && Peek().text == "0")) {
                                Advance();
                                Expect(TokenKind::RParen, "')'");
                            } else {
                                Error(stmt_line, "unsupported shader stage '" + key + "'");
                                return false;
                            }
                        } else if (low_key == "setblendstate") {
                            if (Check(TokenKind::Ident)) {
                                const std::string bname = Advance().text;
                                auto it = blend_states_.find(bname);
                                if (it != blend_states_.end()) {
                                    pass.blend = it->second;
                                }
                            }
                            int depth = 1;
                            while (!AtEnd() && depth > 0) {
                                if (Check(TokenKind::LParen)) ++depth;
                                else if (Check(TokenKind::RParen)) --depth;
                                Advance();
                            }
                        } else {
                            // SetRasterizerState / SetDepthStencilState / etc.
                            int depth = 1;
                            while (!AtEnd() && depth > 0) {
                                if (Check(TokenKind::LParen)) ++depth;
                                else if (Check(TokenKind::RParen)) --depth;
                                Advance();
                            }
                        }
                        Match(TokenKind::Semi);
                        continue;
                    }

                    // D3D9 FX assignment syntax: VertexShader = compile vs_3_0 vs();
                    if (Match(TokenKind::LBracket)) {
                        while (!AtEnd() && !Check(TokenKind::RBracket)) Advance();
                        Expect(TokenKind::RBracket, "']'");
                    }
                    if (!Match(TokenKind::Assign)) {
                        while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
                        Match(TokenKind::Semi);
                        continue;
                    }

                    if (low_key == "vertexshader") {
                        if (!ParseShaderCompileRef(pass.vs_profile, pass.vs_entry, stmt_line))
                            return false;
                    } else if (low_key == "pixelshader") {
                        if (!ParseShaderCompileRef(pass.ps_profile, pass.ps_entry, stmt_line))
                            return false;
                    } else if (low_key == "geometryshader" || low_key == "computeshader" ||
                               low_key == "hullshader" || low_key == "domainshader") {
                        if (CheckIdent("NULL") ||
                            (Check(TokenKind::IntLit) && Peek().text == "0")) {
                            Advance();
                        } else {
                            Error(stmt_line, "unsupported shader stage '" + key + "'");
                            return false;
                        }
                    } else if (low_key == "alphablendenable" || low_key == "blendenable") {
                        const std::string v = ToLower(Advance().text);
                        pass.blend.override_blend = true;
                        pass.blend.alpha_blend_enable = (v == "true" || v == "1");
                    } else if (low_key == "srcblend") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendFactor(Advance().text, pass.blend.src_blend);
                    } else if (low_key == "destblend") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendFactor(Advance().text, pass.blend.dest_blend);
                    } else if (low_key == "blendop") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendOp(Advance().text, pass.blend.blend_op);
                    } else if (low_key == "srcblendalpha") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendFactor(Advance().text, pass.blend.src_blend_alpha);
                    } else if (low_key == "destblendalpha") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendFactor(Advance().text, pass.blend.dest_blend_alpha);
                    } else if (low_key == "blendopalpha") {
                        pass.blend.override_blend = true;
                        if (Check(TokenKind::Ident)) ParseBlendOp(Advance().text, pass.blend.blend_op_alpha);
                    } else {
                        while (!AtEnd() && !Check(TokenKind::Semi) && !Check(TokenKind::RBrace)) Advance();
                    }
                    Match(TokenKind::Semi);
                }
                if (!Expect(TokenKind::RBrace, "'}'")) return false;
                Match(TokenKind::Semi);
                tech.passes.push_back(std::move(pass));
            } else {
                Advance();
            }
        }
        if (!Expect(TokenKind::RBrace, "'}'")) return false;
        Match(TokenKind::Semi);

        TopLevelDecl td;
        td.kind = TopLevelDecl::Kind::Technique;
        td.tech_decl = std::move(tech);
        unit_->decls.push_back(std::move(td));
        return err_.empty();
    }

    bool ParseVarDeclarators(VarDecl &vd, bool allow_sampler_block) {
        do {
            if (!Check(TokenKind::Ident)) {
                Error(Peek().line, "expected variable name");
                return false;
            }
            VarDeclarator d;
            d.line = Peek().line;
            d.name = Advance().text;

            if (Match(TokenKind::LBracket)) {
                d.is_array = true;
                if (!Check(TokenKind::RBracket)) {
                    d.array_size_expr = ParseExpr();
                    int len = 0;
                    if (EvalConstInt(d.array_size_expr.get(), len) && len > 0) {
                        d.array_len = len;
                    }
                }
                Expect(TokenKind::RBracket, "']'");
            }

            if (!ParsePostDeclaratorClauses(d.semantic, d.reg_slot, d.packoffset)) return false;
            SkipAnnotation();

            // DX11 `SamplerState s : register(s0) { Filter = ...; };`
            if (allow_sampler_block && vd.type.IsSampler() && Check(TokenKind::LBrace)) {
                vd.has_sampler_block = true;
                if (!ParseSamplerStateBlock(vd.sampler_desc, vd.bound_texture_name)) return false;
                // Optional trailing register after block.
                if (Check(TokenKind::Colon)) {
                    if (!ParsePostDeclaratorClauses(d.semantic, d.reg_slot, d.packoffset)) return false;
                }
                vd.vars.push_back(std::move(d));
                break;
            }

            if (Match(TokenKind::Assign)) {
                // D3D9 `sampler s = sampler_state { ... };`
                if (allow_sampler_block && vd.type.IsSampler() && CheckIdent("sampler_state")) {
                    Advance();
                    vd.has_sampler_block = true;
                    if (!ParseSamplerStateBlock(vd.sampler_desc, vd.bound_texture_name)) return false;
                    vd.vars.push_back(std::move(d));
                    break;
                }
                d.init = ParseAssignExpr();
                if (!err_.empty()) return false;
                if (d.is_array && d.array_len == 0 && d.init &&
                    d.init->kind == Expr::Kind::InitList) {
                    d.array_len = static_cast<int>(d.init->args.size());
                }
                // Record integer compile-time constants for subsequent array sizes.
                if (vd.is_const && !d.is_array && vd.type.IsIntegral() && d.init) {
                    int cv = 0;
                    if (EvalConstInt(d.init.get(), cv)) {
                        const_ints_[d.name] = cv;
                    }
                }
            }
            vd.vars.push_back(std::move(d));
        } while (Match(TokenKind::Comma) && err_.empty());
        return err_.empty();
    }

    bool ParseVarDecl(VarDecl &vd, bool is_local, bool allow_sampler_block) {
        (void)is_local;
        vd = VarDecl{};
        vd.line = Peek().line;
        while (Check(TokenKind::Ident) && IsDeclQualifier(Peek().text)) {
            const Token q = Advance();
            if (q.text == "groupshared") {
                Error(q.line, "unsupported compute shader qualifier 'groupshared'");
                return false;
            }
            if (q.text == "static") vd.is_static = true;
            else if (q.text == "const") vd.is_const = true;
            else if (q.text == "uniform") vd.is_uniform = true;
            else if (q.text == "row_major") vd.has_row_major_qual = true;
            else if (q.text == "column_major") vd.has_col_major_qual = true;
        }
        if (!ParseType(vd.type)) return false;
        vd.type.is_const = vd.is_const;
        if (vd.has_row_major_qual) vd.type.row_major = true;
        else if (vd.has_col_major_qual) vd.type.row_major = false;
        else vd.type.row_major = default_row_major_;

        if (!ParseVarDeclarators(vd, allow_sampler_block)) return false;
        return Expect(TokenKind::Semi, "';'");
    }

    bool ParseTopLevel() {
        if (!SkipAttributes()) return false;
        if (AtEnd()) return true;

        if (CheckIdent("typedef")) {
            Advance();
            Type t;
            if (!ParseType(t)) return false;
            if (Check(TokenKind::Ident)) {
                const std::string alias = Advance().text;
                typedefs_[alias] = t;
            }
            return Expect(TokenKind::Semi, "';'");
        }
        if (CheckIdent("struct")) return ParseStruct();
        if (CheckIdent("cbuffer") || CheckIdent("tbuffer")) return ParseCBuffer();
        if (CheckIdent("technique") || CheckIdent("technique10") || CheckIdent("technique11")) {
            return ParseTechnique();
        }
        if (CheckIdent("BlendState")) return ParseBlendStateObject();
        if (Check(TokenKind::Ident) && IsIgnoredStateObjectType(Peek().text)) {
            Advance();
            if (Check(TokenKind::Ident)) Advance();
            if (Match(TokenKind::LBrace)) {
                int depth = 1;
                while (!AtEnd() && depth > 0) {
                    if (Check(TokenKind::LBrace)) ++depth;
                    else if (Check(TokenKind::RBrace)) --depth;
                    Advance();
                }
            }
            Match(TokenKind::Semi);
            return true;
        }

        // Parse qualifiers + type + identifier, then disambiguate Function vs GlobalVar.
        const int line = Peek().line;
        bool is_static = false, is_const = false, is_uniform = false;
        bool row_maj = false, col_maj = false;
        while (Check(TokenKind::Ident) && IsDeclQualifier(Peek().text)) {
            const Token q = Advance();
            if (q.text == "groupshared") {
                Error(q.line, "unsupported compute shader qualifier 'groupshared'");
                return false;
            }
            if (q.text == "static") is_static = true;
            else if (q.text == "const") is_const = true;
            else if (q.text == "uniform") is_uniform = true;
            else if (q.text == "row_major") row_maj = true;
            else if (q.text == "column_major") col_maj = true;
        }
        Type ty;
        if (!ParseType(ty)) return false;
        ty.is_const = is_const;
        if (row_maj) ty.row_major = true;
        else if (col_maj) ty.row_major = false;
        else ty.row_major = default_row_major_;

        if (!Check(TokenKind::Ident)) {
            Error(Peek().line, "expected declaration identifier, got '" + Peek().text + "'");
            return false;
        }

        // Lookahead for '(' -> Function declaration / definition!
        if (Peek(1).kind == TokenKind::LParen) {
            FunctionDecl fn;
            fn.line = line;
            fn.return_type = ty;
            fn.name = Advance().text;
            Advance(); // '('
            if (!Check(TokenKind::RParen)) {
                do {
                    ParamDecl p;
                    p.line = Peek().line;
                    bool p_row = false, p_col = false;
                    while (Check(TokenKind::Ident) && IsParamQualifier(Peek().text)) {
                        const Token q = Advance();
                        if (q.text == "point" || q.text == "line" || q.text == "triangle" ||
                            q.text == "lineadj" || q.text == "triangleadj") {
                            Error(q.line, "unsupported geometry shader primitive modifier '" + q.text + "'");
                            return false;
                        }
                        if (q.text == "in") p.is_in = true;
                        else if (q.text == "out") p.is_out = true;
                        else if (q.text == "inout") p.is_inout = true;
                        else if (q.text == "uniform") p.is_uniform = true;
                        else if (q.text == "const") p.is_const = true;
                        else if (q.text == "row_major") p_row = true;
                        else if (q.text == "column_major") p_col = true;
                    }
                    // Handle `in out` two-word HLSL modifier.
                    if (p.is_in && p.is_out) {
                        p.is_inout = true;
                        p.is_in = false;
                        p.is_out = false;
                    }
                    if (!ParseType(p.type)) return false;
                    p.type.is_const = p.is_const;
                    if (p_row) p.type.row_major = true;
                    else if (p_col) p.type.row_major = false;
                    else p.type.row_major = default_row_major_;

                    if (Check(TokenKind::Ident)) {
                        p.name = Advance().text;
                    }
                    if (Match(TokenKind::LBracket)) {
                        p.is_array = true;
                        p.type.is_array = true;
                        if (!Check(TokenKind::RBracket)) {
                            auto sz = ParseExpr();
                            int len = 0;
                            if (EvalConstInt(sz.get(), len) && len > 0) {
                                p.array_len = len;
                                p.type.array_len = static_cast<uint32_t>(len);
                            }
                        }
                        Expect(TokenKind::RBracket, "']'");
                    }
                    std::string dummy_reg, dummy_po;
                    if (!ParsePostDeclaratorClauses(p.semantic, dummy_reg, dummy_po)) return false;
                    if (Match(TokenKind::Assign)) {
                        p.default_init = ParseAssignExpr();
                    }
                    fn.params.push_back(std::move(p));
                } while (Match(TokenKind::Comma) && err_.empty());
            }
            if (!Expect(TokenKind::RParen, "')'")) return false;
            std::string dummy_reg, dummy_po;
            if (!ParsePostDeclaratorClauses(fn.return_semantic, dummy_reg, dummy_po)) return false;

            if (Match(TokenKind::Semi)) {
                fn.has_body = false;
            } else {
                fn.has_body = true;
                fn.body = ParseBlock();
                if (!err_.empty()) return false;
            }
            TopLevelDecl td;
            td.kind = TopLevelDecl::Kind::Function;
            td.func_decl = std::move(fn);
            unit_->decls.push_back(std::move(td));
            return true;
        }

        // Global variable declaration
        VarDecl vd;
        vd.line = line;
        vd.type = ty;
        vd.is_static = is_static;
        vd.is_const = is_const;
        vd.is_uniform = is_uniform;
        vd.has_row_major_qual = row_maj;
        vd.has_col_major_qual = col_maj;
        if (!ParseVarDeclarators(vd, /*allow_sampler_block=*/true)) return false;
        if (!Expect(TokenKind::Semi, "';'")) return false;

        TopLevelDecl td;
        td.kind = TopLevelDecl::Kind::GlobalVar;
        td.var_decl = std::move(vd);
        unit_->decls.push_back(std::move(td));
        return true;
    }

    // ---- Statements ----

    std::unique_ptr<Stmt> ParseBlock() {
        auto blk = std::make_unique<Stmt>();
        blk->kind = Stmt::Kind::Block;
        blk->line = Peek().line;
        if (!Expect(TokenKind::LBrace, "'{'")) return blk;
        while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
            auto s = ParseStmt();
            if (s) blk->stmts.push_back(std::move(s));
        }
        Expect(TokenKind::RBrace, "'}'");
        return blk;
    }

    // Lookahead to distinguish a local variable declaration from an expression.
    bool LooksLikeLocalVarDecl() const {
        size_t off = 0;
        while (Peek(off).kind == TokenKind::Ident && IsDeclQualifier(Peek(off).text)) {
            ++off;
        }
        if (off > 0) return true;
        if (!IsTypeStart(off)) return false;
        // Handle `Type` vs `Type(...)` constructor expression:
        // After the type name (and optional `<...>`), a var decl MUST have an Ident!
        ++off;
        if (Peek(off).kind == TokenKind::Less) {
            int depth = 1;
            ++off;
            while (Peek(off).kind != TokenKind::Eof && depth > 0) {
                if (Peek(off).kind == TokenKind::Less) ++depth;
                else if (Peek(off).kind == TokenKind::Greater) --depth;
                ++off;
            }
        }
        return Peek(off).kind == TokenKind::Ident;
    }

    std::unique_ptr<Stmt> ParseStmt() {
        if (!SkipAttributes()) return nullptr;
        if (AtEnd()) return nullptr;

        if (Check(TokenKind::LBrace)) return ParseBlock();
        if (Check(TokenKind::Semi)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Empty;
            s->line = Advance().line;
            return s;
        }
        if (CheckIdent("if")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::If;
            s->line = Advance().line;
            Expect(TokenKind::LParen, "'('");
            s->expr = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            s->then_branch = ParseStmt();
            if (CheckIdent("else")) {
                Advance();
                s->else_branch = ParseStmt();
            }
            return s;
        }
        if (CheckIdent("for")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::For;
            s->line = Advance().line;
            Expect(TokenKind::LParen, "'('");
            if (!Check(TokenKind::Semi)) {
                if (LooksLikeLocalVarDecl()) {
                    auto init = std::make_unique<Stmt>();
                    init->kind = Stmt::Kind::VarDecl;
                    init->line = Peek().line;
                    ParseVarDecl(init->var_decl, /*is_local=*/true, /*allow_sampler_block=*/false);
                    s->for_init = std::move(init);
                } else {
                    auto init = std::make_unique<Stmt>();
                    init->kind = Stmt::Kind::Expr;
                    init->line = Peek().line;
                    init->expr = ParseExpr();
                    Expect(TokenKind::Semi, "';'");
                    s->for_init = std::move(init);
                }
            } else {
                Advance(); // ';'
            }
            if (!Check(TokenKind::Semi)) s->expr = ParseExpr();
            Expect(TokenKind::Semi, "';'");
            if (!Check(TokenKind::RParen)) s->for_step = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            s->then_branch = ParseStmt();
            return s;
        }
        if (CheckIdent("while")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::While;
            s->line = Advance().line;
            Expect(TokenKind::LParen, "'('");
            s->expr = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            s->then_branch = ParseStmt();
            return s;
        }
        if (CheckIdent("do")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::DoWhile;
            s->line = Advance().line;
            s->then_branch = ParseStmt();
            if (!CheckIdent("while")) {
                Error(Peek().line, "expected 'while' after 'do' body");
                return s;
            }
            Advance();
            Expect(TokenKind::LParen, "'('");
            s->expr = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            Expect(TokenKind::Semi, "';'");
            return s;
        }
        if (CheckIdent("switch")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Switch;
            s->line = Advance().line;
            Expect(TokenKind::LParen, "'('");
            s->expr = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            Expect(TokenKind::LBrace, "'{'");
            while (!AtEnd() && !Check(TokenKind::RBrace) && err_.empty()) {
                Stmt::SwitchCase sc;
                if (CheckIdent("case")) {
                    Advance();
                    sc.value = ParseExpr();
                    Expect(TokenKind::Colon, "':'");
                } else if (CheckIdent("default")) {
                    Advance();
                    sc.is_default = true;
                    Expect(TokenKind::Colon, "':'");
                } else {
                    Error(Peek().line, "expected 'case' or 'default' in switch");
                    break;
                }
                while (!AtEnd() && !Check(TokenKind::RBrace) &&
                       !CheckIdent("case") && !CheckIdent("default") && err_.empty()) {
                    sc.stmts.push_back(ParseStmt());
                }
                s->cases.push_back(std::move(sc));
            }
            Expect(TokenKind::RBrace, "'}'");
            return s;
        }
        if (CheckIdent("return")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Return;
            s->line = Advance().line;
            if (!Check(TokenKind::Semi)) s->expr = ParseExpr();
            Expect(TokenKind::Semi, "';'");
            return s;
        }
        if (CheckIdent("break")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Break;
            s->line = Advance().line;
            Expect(TokenKind::Semi, "';'");
            return s;
        }
        if (CheckIdent("continue")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Continue;
            s->line = Advance().line;
            Expect(TokenKind::Semi, "';'");
            return s;
        }
        if (CheckIdent("discard")) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::Discard;
            s->line = Advance().line;
            Expect(TokenKind::Semi, "';'");
            return s;
        }

        if (LooksLikeLocalVarDecl()) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::VarDecl;
            s->line = Peek().line;
            ParseVarDecl(s->var_decl, /*is_local=*/true, /*allow_sampler_block=*/false);
            return s;
        }

        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Kind::Expr;
        s->line = Peek().line;
        s->expr = ParseExpr();
        Expect(TokenKind::Semi, "';'");
        return s;
    }

    // ---- Expressions ----

    std::unique_ptr<Expr> ParseExpr() {
        auto left = ParseAssignExpr();
        while (Match(TokenKind::Comma) && err_.empty()) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Comma;
            e->line = left ? left->line : Peek().line;
            e->lhs = std::move(left);
            e->rhs = ParseAssignExpr();
            left = std::move(e);
        }
        return left;
    }

    bool IsAssignOp(TokenKind k) const {
        switch (k) {
        case TokenKind::Assign:
        case TokenKind::PlusAssign:
        case TokenKind::MinusAssign:
        case TokenKind::StarAssign:
        case TokenKind::SlashAssign:
        case TokenKind::PercentAssign:
        case TokenKind::AmpAssign:
        case TokenKind::PipeAssign:
        case TokenKind::CaretAssign:
        case TokenKind::LShiftAssign:
        case TokenKind::RShiftAssign:
            return true;
        default:
            return false;
        }
    }

    std::unique_ptr<Expr> ParseAssignExpr() {
        if (Check(TokenKind::LBrace)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::InitList;
            e->line = Advance().line;
            if (!Check(TokenKind::RBrace)) {
                do {
                    if (Check(TokenKind::RBrace)) break; // trailing comma
                    e->args.push_back(ParseAssignExpr());
                } while (Match(TokenKind::Comma) && err_.empty());
            }
            Expect(TokenKind::RBrace, "'}'");
            return e;
        }
        auto left = ParseTernary();
        if (IsAssignOp(Peek().kind)) {
            const Token op = Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Assign;
            e->line = op.line;
            e->text = op.text;
            e->lhs = std::move(left);
            e->rhs = ParseAssignExpr();
            return e;
        }
        return left;
    }

    std::unique_ptr<Expr> ParseTernary() {
        auto cond = ParseLogOr();
        if (Match(TokenKind::Question)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Ternary;
            e->line = cond ? cond->line : Peek().line;
            e->cond = std::move(cond);
            e->lhs = ParseExpr();
            Expect(TokenKind::Colon, "':'");
            e->rhs = ParseAssignExpr();
            return e;
        }
        return cond;
    }

    std::unique_ptr<Expr> MakeBinary(Token op, std::unique_ptr<Expr> l, std::unique_ptr<Expr> r) {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Kind::Binary;
        e->line = op.line;
        e->text = std::move(op.text);
        e->lhs = std::move(l);
        e->rhs = std::move(r);
        return e;
    }

    std::unique_ptr<Expr> ParseLogOr() {
        auto l = ParseLogAnd();
        while (Check(TokenKind::PipePipe)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseLogAnd());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseLogAnd() {
        auto l = ParseBitOr();
        while (Check(TokenKind::AmpAmp)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseBitOr());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseBitOr() {
        auto l = ParseBitXor();
        while (Check(TokenKind::Pipe)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseBitXor());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseBitXor() {
        auto l = ParseBitAnd();
        while (Check(TokenKind::Caret)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseBitAnd());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseBitAnd() {
        auto l = ParseEq();
        while (Check(TokenKind::Amp)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseEq());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseEq() {
        auto l = ParseRel();
        while (Check(TokenKind::EqEq) || Check(TokenKind::BangEq)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseRel());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseRel() {
        auto l = ParseShift();
        while (Check(TokenKind::Less) || Check(TokenKind::LessEq) ||
               Check(TokenKind::Greater) || Check(TokenKind::GreaterEq)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseShift());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseShift() {
        auto l = ParseAdd();
        while (Check(TokenKind::LShift) || Check(TokenKind::RShift)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseAdd());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseAdd() {
        auto l = ParseMul();
        while (Check(TokenKind::Plus) || Check(TokenKind::Minus)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseMul());
        }
        return l;
    }

    std::unique_ptr<Expr> ParseMul() {
        auto l = ParseUnary();
        while (Check(TokenKind::Star) || Check(TokenKind::Slash) || Check(TokenKind::Percent)) {
            Token op = Advance();
            l = MakeBinary(std::move(op), std::move(l), ParseUnary());
        }
        return l;
    }

    // Check if current '(' starts a C-style HLSL cast `(Type)expr`.
    bool LooksLikeCast() const {
        if (!Check(TokenKind::LParen)) return false;
        if (!IsTypeStart(1)) return false;
        size_t off = 2;
        if (Peek(1).text == "struct" && Peek(2).kind == TokenKind::Ident) off = 3;
        return Peek(off).kind == TokenKind::RParen;
    }

    std::unique_ptr<Expr> ParseUnary() {
        if (LooksLikeCast()) {
            const int line = Advance().line; // '('
            Type ct;
            if (!ParseType(ct)) return nullptr;
            Expect(TokenKind::RParen, "')'");
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Cast;
            e->line = line;
            e->cast_type = std::move(ct);
            e->lhs = ParseUnary();
            return e;
        }
        if (Check(TokenKind::Plus) || Check(TokenKind::Minus) ||
            Check(TokenKind::Bang) || Check(TokenKind::Tilde) ||
            Check(TokenKind::PlusPlus) || Check(TokenKind::MinusMinus)) {
            Token op = Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Unary;
            e->line = op.line;
            e->text = std::move(op.text);
            e->lhs = ParseUnary();
            return e;
        }
        return ParsePostfix();
    }

    std::unique_ptr<Expr> ParsePostfix() {
        auto base = ParsePrimary();
        while (!AtEnd() && err_.empty()) {
            if (Match(TokenKind::LParen)) {
                auto call = std::make_unique<Expr>();
                call->kind = Expr::Kind::Call;
                call->line = base ? base->line : Peek().line;
                call->lhs = std::move(base);
                if (!Check(TokenKind::RParen)) {
                    do {
                        call->args.push_back(ParseAssignExpr());
                    } while (Match(TokenKind::Comma) && err_.empty());
                }
                Expect(TokenKind::RParen, "')'");
                base = std::move(call);
            } else if (Match(TokenKind::Dot)) {
                if (!Check(TokenKind::Ident)) {
                    Error(Peek().line, "expected member name after '.'");
                    return base;
                }
                const Token mem = Advance();
                if (Match(TokenKind::LParen)) {
                    auto mc = std::make_unique<Expr>();
                    mc->kind = Expr::Kind::MethodCall;
                    mc->line = mem.line;
                    mc->text = mem.text;
                    mc->lhs = std::move(base);
                    if (!Check(TokenKind::RParen)) {
                        do {
                            mc->args.push_back(ParseAssignExpr());
                        } while (Match(TokenKind::Comma) && err_.empty());
                    }
                    Expect(TokenKind::RParen, "')'");
                    base = std::move(mc);
                } else {
                    auto m = std::make_unique<Expr>();
                    m->kind = Expr::Kind::Member;
                    m->line = mem.line;
                    m->text = mem.text;
                    m->lhs = std::move(base);
                    base = std::move(m);
                }
            } else if (Match(TokenKind::LBracket)) {
                auto idx = std::make_unique<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->line = base ? base->line : Peek().line;
                idx->lhs = std::move(base);
                idx->rhs = ParseExpr();
                Expect(TokenKind::RBracket, "']'");
                base = std::move(idx);
            } else if (Check(TokenKind::PlusPlus) || Check(TokenKind::MinusMinus)) {
                Token op = Advance();
                auto p = std::make_unique<Expr>();
                p->kind = Expr::Kind::PostfixUnary;
                p->line = op.line;
                p->text = std::move(op.text);
                p->lhs = std::move(base);
                base = std::move(p);
            } else {
                break;
            }
        }
        return base;
    }

    std::unique_ptr<Expr> ParsePrimary() {
        const Token &t = Peek();
        if (t.kind == TokenKind::IntLit) {
            Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::IntLit;
            e->line = t.line;
            e->text = t.text;
            e->is_unsigned = t.is_unsigned;
            return e;
        }
        if (t.kind == TokenKind::FloatLit) {
            Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::FloatLit;
            e->line = t.line;
            e->text = t.text;
            return e;
        }
        if (CheckIdent("true") || CheckIdent("false")) {
            const Token b = Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::BoolLit;
            e->line = b.line;
            e->text = b.text;
            e->bool_val = (b.text == "true");
            return e;
        }
        if (Match(TokenKind::LParen)) {
            auto e = ParseExpr();
            Expect(TokenKind::RParen, "')'");
            return e;
        }
        // Built-in type constructor `float4(...)`, `int3(...)`, `float4x4(...)`
        if (t.kind == TokenKind::Ident && Peek(1).kind == TokenKind::LParen) {
            Type ctor_type;
            if (ParseBuiltinTypeName(t.text, ctor_type) && ctor_type.base != BaseType::Void) {
                Advance(); // type name
                Advance(); // '('
                auto e = std::make_unique<Expr>();
                e->kind = Expr::Kind::Constructor;
                e->line = t.line;
                e->cast_type = std::move(ctor_type);
                if (!Check(TokenKind::RParen)) {
                    do {
                        e->args.push_back(ParseAssignExpr());
                    } while (Match(TokenKind::Comma) && err_.empty());
                }
                Expect(TokenKind::RParen, "')'");
                return e;
            }
        }
        if (t.kind == TokenKind::Ident) {
            Advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Ident;
            e->line = t.line;
            e->text = t.text;
            return e;
        }
        Error(t.line, "unexpected token '" + t.text + "' in expression");
        Advance();
        return nullptr;
    }
};

} // namespace

bool ParseHlsl(const std::vector<Token> &tokens, TranslationUnit &out_unit,
               std::string &out_error) {
    out_unit = TranslationUnit{};
    out_error.clear();
    Parser parser(tokens);
    return parser.ParseUnit(out_unit, out_error);
}

} // namespace hlsl
} // namespace artc
