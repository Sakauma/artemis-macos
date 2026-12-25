// hlsl_ast.h — lexer tokens, type representation, AST nodes, and internal
// compiler frontend entry points for the zero-regex D3D9+DX11 HLSL compiler.
#pragma once

#include "render/shader_ir.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace artc {
namespace hlsl {

// ---- Lexer tokens ----

enum class TokenKind : uint8_t {
    Eof = 0,
    Ident,
    IntLit,
    FloatLit,
    StringLit,
    Pragma,
    // Delimiters
    LParen,    // (
    RParen,    // )
    LBrace,    // {
    RBrace,    // }
    LBracket,  // [
    RBracket,  // ]
    Semi,      // ;
    Comma,     // ,
    Dot,       // .
    Colon,     // :
    Question,  // ?
    // Operators
    Assign,    // =
    PlusAssign,
    MinusAssign,
    StarAssign,
    SlashAssign,
    PercentAssign,
    AmpAssign,
    PipeAssign,
    CaretAssign,
    LShiftAssign,
    RShiftAssign,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    PlusPlus,
    MinusMinus,
    Bang,
    Tilde,
    Amp,
    Pipe,
    Caret,
    AmpAmp,
    PipePipe,
    EqEq,
    BangEq,
    Less,
    LessEq,
    Greater,
    GreaterEq,
    LShift,
    RShift,
};

struct Token {
    TokenKind kind = TokenKind::Eof;
    std::string text;
    int line = 1;
    int col = 1;
    bool is_unsigned = false; // for IntLit with u/U suffix
};

// Lex preprocessed HLSL source into a token stream (zero std::regex).
bool LexHlsl(const std::string &source, std::vector<Token> &out_tokens, std::string &out_error);

// ---- Type representation ----

enum class BaseType : uint8_t {
    Unknown = 0,
    Void,
    Bool,
    Int,
    UInt,
    Float,
    Struct,
    Texture2D,
    Sampler,      // D3D9 sampler / sampler2D
    SamplerState, // DX11 SamplerState / SamplerComparisonState
};

struct Type {
    BaseType base = BaseType::Unknown;
    uint8_t rows = 1; // 1 for scalar/vector; 2..4 for matrix
    uint8_t cols = 1; // 1 for scalar; 2..4 for vector/matrix
    std::string struct_name;
    // Element type for Texture2D<T> (defaults to float4).
    BaseType sample_base = BaseType::Float;
    uint8_t sample_cols = 4;
    bool is_array = false;
    uint32_t array_len = 0; // 0 when unsized or non-array
    bool row_major = false;
    bool is_const = false;

    bool IsScalar() const {
        return !is_array && rows == 1 && cols == 1 &&
               (base == BaseType::Bool || base == BaseType::Int ||
                base == BaseType::UInt || base == BaseType::Float);
    }
    bool IsVector() const {
        return !is_array && rows == 1 && cols > 1 &&
               (base == BaseType::Bool || base == BaseType::Int ||
                base == BaseType::UInt || base == BaseType::Float);
    }
    bool IsMatrix() const {
        return !is_array && rows > 1 && cols > 1 && base == BaseType::Float;
    }
    bool IsNumeric() const {
        return base == BaseType::Int || base == BaseType::UInt || base == BaseType::Float;
    }
    bool IsIntegral() const {
        return base == BaseType::Int || base == BaseType::UInt;
    }
    bool IsTexture() const { return base == BaseType::Texture2D; }
    bool IsSampler() const {
        return base == BaseType::Sampler || base == BaseType::SamplerState;
    }

    static Type MakeScalar(BaseType b) {
        Type t;
        t.base = b;
        return t;
    }
    static Type MakeVec(BaseType b, uint8_t n) {
        Type t;
        t.base = b;
        t.rows = 1;
        t.cols = n;
        return t;
    }
    static Type MakeMat(uint8_t r, uint8_t c) {
        Type t;
        t.base = BaseType::Float;
        t.rows = r;
        t.cols = c;
        return t;
    }
};

// Parse built-in HLSL type keyword (float4, half3x3, uint2, Texture2D, etc.).
// Returns false if `name` is not a built-in type keyword.
bool ParseBuiltinTypeName(const std::string &name, Type &out_type);

// ---- AST Expressions ----

struct Expr {
    enum class Kind : uint8_t {
        IntLit,
        FloatLit,
        BoolLit,
        Ident,
        Unary,
        PostfixUnary,
        Binary,
        Ternary,
        Assign,
        Call,
        MethodCall,
        Cast,
        Constructor,
        Member,
        Index,
        InitList,
        Comma,
    };

    Kind kind = Kind::IntLit;
    int line = 1;
    std::string text;      // literal text, ident name, op, member/method name
    bool bool_val = false;
    bool is_unsigned = false;
    Type cast_type;        // for Cast / Constructor
    std::unique_ptr<Expr> lhs;
    std::unique_ptr<Expr> rhs;
    std::unique_ptr<Expr> cond; // for Ternary
    std::vector<std::unique_ptr<Expr>> args; // Call, MethodCall, Constructor, InitList
};

// ---- AST Statements ----

struct VarDeclarator {
    std::string name;
    bool is_array = false;
    std::unique_ptr<Expr> array_size_expr;
    int array_len = 0; // resolved constant length if known
    std::string semantic;
    std::string reg_slot;   // e.g. "b0", "t0", "s0", "c0"
    std::string packoffset; // e.g. "c1.z"
    std::unique_ptr<Expr> init;
    int line = 1;
};

struct VarDecl {
    Type type;
    bool is_static = false;
    bool is_const = false;
    bool is_uniform = false;
    bool is_groupshared = false;
    bool has_row_major_qual = false;
    bool has_col_major_qual = false;
    std::vector<VarDeclarator> vars;
    // Inline sampler_state / SamplerState { ... } block entries.
    bool has_sampler_block = false;
    SamplerDesc sampler_desc;
    std::string bound_texture_name; // D3D9 `Texture = <texName>;`
    int line = 1;
};

struct Stmt {
    enum class Kind : uint8_t {
        Block,
        VarDecl,
        Expr,
        If,
        For,
        While,
        DoWhile,
        Switch,
        Return,
        Break,
        Continue,
        Discard,
        Empty,
    };

    struct SwitchCase {
        bool is_default = false;
        std::unique_ptr<Expr> value;
        std::vector<std::unique_ptr<Stmt>> stmts;
    };

    Kind kind = Kind::Empty;
    int line = 1;
    std::vector<std::unique_ptr<Stmt>> stmts; // Block
    VarDecl var_decl;                         // VarDecl
    std::unique_ptr<Expr> expr;               // Expr, If cond, While/DoWhile/For cond, Return, Switch
    std::unique_ptr<Stmt> then_branch;        // If, For body, While/DoWhile body
    std::unique_ptr<Stmt> else_branch;        // If else
    std::unique_ptr<Stmt> for_init;           // For init (VarDecl or Expr)
    std::unique_ptr<Expr> for_step;           // For step
    std::vector<SwitchCase> cases;            // Switch
};

// ---- Top-level Declarations ----

struct StructField {
    Type type;
    std::string name;
    bool is_array = false;
    int array_len = 0;
    std::string semantic;
    bool has_row_major_qual = false;
    bool has_col_major_qual = false;
    int line = 1;
};

struct StructDecl {
    std::string name;
    std::vector<StructField> fields;
    int line = 1;
};

struct CBufferDecl {
    std::string name;
    bool is_tbuffer = false;
    int reg_b = -1;
    std::vector<VarDecl> members;
    int line = 1;
};

struct ParamDecl {
    Type type;
    std::string name;
    bool is_in = false;
    bool is_out = false;
    bool is_inout = false;
    bool is_uniform = false;
    bool is_const = false;
    bool is_array = false;
    int array_len = 0;
    std::string semantic;
    std::unique_ptr<Expr> default_init;
    int line = 1;
};

struct FunctionDecl {
    Type return_type;
    std::string name;
    std::vector<ParamDecl> params;
    std::string return_semantic;
    bool has_body = false;
    std::unique_ptr<Stmt> body;
    int line = 1;
};

struct PassDecl {
    std::string name;
    std::string vs_profile;
    std::string vs_entry;
    std::string ps_profile;
    std::string ps_entry;
    PassBlendState blend;
    int line = 1;
};

struct TechniqueDecl {
    std::string name;
    bool is_dx11 = false; // technique10 / technique11
    std::vector<PassDecl> passes;
    int line = 1;
};

struct TopLevelDecl {
    enum class Kind : uint8_t {
        Struct,
        CBuffer,
        GlobalVar,
        Function,
        Technique,
    };
    Kind kind = Kind::GlobalVar;
    StructDecl struct_decl;
    CBufferDecl cbuffer_decl;
    VarDecl var_decl;
    FunctionDecl func_decl;
    TechniqueDecl tech_decl;
};

struct TranslationUnit {
    bool default_row_major = false;
    bool has_dx11_features = false;
    std::vector<TopLevelDecl> decls;
};

// Parse token stream into an AST. Returns false with structured diagnostic on
// syntax error or unsupported DX11 stage/resource (GS/CS/HS/DS/RWBuffer/etc.).
bool ParseHlsl(const std::vector<Token> &tokens, TranslationUnit &out_unit,
               std::string &out_error);

// ---- Codegen Target & Entry ----

struct CodegenTarget {
    bool is_core_profile = false;
    bool is_es3 = false;
    bool has_ubo = false;
    bool has_mrt = false;
    bool has_texture_lod_fs = false;
    bool has_texel_fetch = false;
    int glsl_version = 100; // 100, 300, or 410
    bool legacy_translate_mode = false; // for backward-compatible TranslateHlslToGlsl()
};

// Compile parsed HLSL AST into backend-agnostic EffectProgramIR (with GLSL stage sources).
bool EmitGlslEffect(const TranslationUnit &unit, const CodegenTarget &target,
                    EffectProgramIR &out_ir, std::string &out_error);

} // namespace hlsl
} // namespace artc
