#include "render/hlsl_ast.h"

#include <cctype>

namespace artc {
namespace hlsl {
namespace {

bool IsIdentStart(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_';
}

bool IsIdentChar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return IsIdentStart(c) || (u >= '0' && u <= '9');
}

bool IsHexDigit(char c) {
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}

} // namespace

bool ParseBuiltinTypeName(const std::string &name, Type &out_type) {
    out_type = Type{};
    if (name == "void") {
        out_type.base = BaseType::Void;
        return true;
    }
    if (name == "bool") {
        out_type = Type::MakeScalar(BaseType::Bool);
        return true;
    }
    if (name == "int" || name == "min16int" || name == "min12int") {
        out_type = Type::MakeScalar(BaseType::Int);
        return true;
    }
    if (name == "uint" || name == "dword" || name == "min16uint") {
        out_type = Type::MakeScalar(BaseType::UInt);
        return true;
    }
    if (name == "float" || name == "half" || name == "fixed" ||
        name == "double" || name == "min16float" || name == "min10float") {
        out_type = Type::MakeScalar(BaseType::Float);
        return true;
    }
    if (name == "matrix") {
        out_type = Type::MakeMat(4, 4);
        return true;
    }
    if (name == "Texture2D" || name == "texture" || name == "texture2D" || name == "Texture") {
        out_type.base = BaseType::Texture2D;
        return true;
    }
    if (name == "sampler" || name == "sampler2D" || name == "sampler1D" ||
        name == "sampler3D" || name == "samplerCUBE" || name == "sampler_state") {
        out_type.base = BaseType::Sampler;
        return true;
    }
    if (name == "SamplerState" || name == "SamplerComparisonState") {
        out_type.base = BaseType::SamplerState;
        return true;
    }

    // Vector and matrix shorthands: <scalar><N> or <scalar><R>x<C>
    auto parse_prefix = [&](const char *prefix, size_t plen, BaseType bt) -> bool {
        if (name.size() <= plen || name.compare(0, plen, prefix) != 0) return false;
        const size_t rem = name.size() - plen;
        if (rem == 1 && name[plen] >= '1' && name[plen] <= '4') {
            const uint8_t n = static_cast<uint8_t>(name[plen] - '0');
            out_type = (n == 1) ? Type::MakeScalar(bt) : Type::MakeVec(bt, n);
            return true;
        }
        if (rem == 3 && name[plen] >= '1' && name[plen] <= '4' &&
            name[plen + 1] == 'x' && name[plen + 2] >= '1' && name[plen + 2] <= '4') {
            const uint8_t r = static_cast<uint8_t>(name[plen] - '0');
            const uint8_t c = static_cast<uint8_t>(name[plen + 2] - '0');
            if (r == 1 && c == 1) out_type = Type::MakeScalar(bt);
            else if (r == 1) out_type = Type::MakeVec(bt, c);
            else if (c == 1) out_type = Type::MakeVec(bt, r);
            else {
                out_type.base = (bt == BaseType::Float) ? BaseType::Float : bt;
                out_type.rows = r;
                out_type.cols = c;
            }
            return true;
        }
        return false;
    };

    if (parse_prefix("float", 5, BaseType::Float)) return true;
    if (parse_prefix("half", 4, BaseType::Float)) return true;
    if (parse_prefix("fixed", 5, BaseType::Float)) return true;
    if (parse_prefix("double", 6, BaseType::Float)) return true;
    if (parse_prefix("min16float", 10, BaseType::Float)) return true;
    if (parse_prefix("min10float", 10, BaseType::Float)) return true;
    if (parse_prefix("int", 3, BaseType::Int)) return true;
    if (parse_prefix("min16int", 8, BaseType::Int)) return true;
    if (parse_prefix("min12int", 8, BaseType::Int)) return true;
    if (parse_prefix("uint", 4, BaseType::UInt)) return true;
    if (parse_prefix("min16uint", 9, BaseType::UInt)) return true;
    if (parse_prefix("bool", 4, BaseType::Bool)) return true;

    return false;
}

bool LexHlsl(const std::string &source, std::vector<Token> &out_tokens, std::string &out_error) {
    out_tokens.clear();
    out_error.clear();

    size_t i = 0;
    int line = 1;
    int col = 1;
    const size_t n = source.size();

    auto advance = [&]() -> char {
        const char c = source[i++];
        if (c == '\n') {
            ++line;
            col = 1;
        } else {
            ++col;
        }
        return c;
    };

    while (i < n) {
        const char c = source[i];

        // Whitespace
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {
            advance();
            continue;
        }

        // Preserve remaining preprocessor lines (e.g. #pragma pack_matrix(...))
        if (c == '#') {
            const int start_line = line;
            const int start_col = col;
            size_t start = i;
            while (i < n && source[i] != '\n') advance();
            out_tokens.push_back({TokenKind::Pragma, source.substr(start, i - start),
                                  start_line, start_col, false});
            continue;
        }

        const int start_line = line;
        const int start_col = col;

        // String literal
        if (c == '"') {
            advance();
            std::string val;
            bool closed = false;
            while (i < n) {
                if (source[i] == '\\' && i + 1 < n) {
                    advance();
                    val += advance();
                    continue;
                }
                if (source[i] == '"') {
                    advance();
                    closed = true;
                    break;
                }
                if (source[i] == '\n') break;
                val += advance();
            }
            if (!closed) {
                out_error = "line " + std::to_string(start_line) + ": unterminated string literal";
                return false;
            }
            out_tokens.push_back({TokenKind::StringLit, std::move(val), start_line, start_col, false});
            continue;
        }

        // Identifier / keyword
        if (IsIdentStart(c)) {
            const size_t start = i;
            while (i < n && IsIdentChar(source[i])) advance();
            out_tokens.push_back({TokenKind::Ident, source.substr(start, i - start),
                                  start_line, start_col, false});
            continue;
        }

        // Numeric literal (int, hex, float, scientific notation, .5f)
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(source[i + 1])))) {
            const size_t start = i;
            bool is_float = false;
            bool is_unsigned = false;

            if (c == '0' && i + 1 < n && (source[i + 1] == 'x' || source[i + 1] == 'X')) {
                advance();
                advance();
                while (i < n && IsHexDigit(source[i])) advance();
                while (i < n && (source[i] == 'u' || source[i] == 'U' ||
                                 source[i] == 'l' || source[i] == 'L')) {
                    if (source[i] == 'u' || source[i] == 'U') is_unsigned = true;
                    advance();
                }
                out_tokens.push_back({TokenKind::IntLit, source.substr(start, i - start),
                                      start_line, start_col, is_unsigned});
                continue;
            }

            while (i < n && std::isdigit(static_cast<unsigned char>(source[i]))) advance();
            if (i < n && source[i] == '.') {
                is_float = true;
                advance();
                while (i < n && std::isdigit(static_cast<unsigned char>(source[i]))) advance();
            }
            if (i < n && (source[i] == 'e' || source[i] == 'E')) {
                is_float = true;
                advance();
                if (i < n && (source[i] == '+' || source[i] == '-')) advance();
                while (i < n && std::isdigit(static_cast<unsigned char>(source[i]))) advance();
            }
            if (i < n && (source[i] == 'f' || source[i] == 'F' ||
                          source[i] == 'h' || source[i] == 'H')) {
                is_float = true;
                advance();
            } else if (!is_float) {
                while (i < n && (source[i] == 'u' || source[i] == 'U' ||
                                 source[i] == 'l' || source[i] == 'L')) {
                    if (source[i] == 'u' || source[i] == 'U') is_unsigned = true;
                    advance();
                }
            } else if (i < n && (source[i] == 'l' || source[i] == 'L')) {
                advance();
            }

            std::string num = source.substr(start, i - start);
            // Strip HLSL float suffixes (f/F/h/H/l/L) so emitted GLSL is clean.
            if (is_float) {
                while (!num.empty() &&
                       (num.back() == 'f' || num.back() == 'F' ||
                        num.back() == 'h' || num.back() == 'H' ||
                        num.back() == 'l' || num.back() == 'L')) {
                    num.pop_back();
                }
                if (num.find('.') == std::string::npos &&
                    num.find('e') == std::string::npos &&
                    num.find('E') == std::string::npos) {
                    num += ".0";
                } else if (!num.empty() && num.back() == '.') {
                    num += '0';
                } else if (!num.empty() && num.front() == '.') {
                    num = "0" + num;
                }
            } else {
                // Strip l/L suffixes (GLSL does not use L; keep u if unsigned).
                while (!num.empty() &&
                       (num.back() == 'l' || num.back() == 'L' ||
                        num.back() == 'u' || num.back() == 'U')) {
                    num.pop_back();
                }
            }
            out_tokens.push_back({is_float ? TokenKind::FloatLit : TokenKind::IntLit,
                                  std::move(num), start_line, start_col, is_unsigned});
            continue;
        }

        // 3-char operators: <<= >>=
        if (i + 2 < n) {
            if (source[i] == '<' && source[i + 1] == '<' && source[i + 2] == '=') {
                advance(); advance(); advance();
                out_tokens.push_back({TokenKind::LShiftAssign, "<<=", start_line, start_col, false});
                continue;
            }
            if (source[i] == '>' && source[i + 1] == '>' && source[i + 2] == '=') {
                advance(); advance(); advance();
                out_tokens.push_back({TokenKind::RShiftAssign, ">>=", start_line, start_col, false});
                continue;
            }
        }

        // 2-char operators
        if (i + 1 < n) {
            const char c2 = source[i + 1];
            TokenKind k2 = TokenKind::Eof;
            if (c == '+' && c2 == '+') k2 = TokenKind::PlusPlus;
            else if (c == '-' && c2 == '-') k2 = TokenKind::MinusMinus;
            else if (c == '+' && c2 == '=') k2 = TokenKind::PlusAssign;
            else if (c == '-' && c2 == '=') k2 = TokenKind::MinusAssign;
            else if (c == '*' && c2 == '=') k2 = TokenKind::StarAssign;
            else if (c == '/' && c2 == '=') k2 = TokenKind::SlashAssign;
            else if (c == '%' && c2 == '=') k2 = TokenKind::PercentAssign;
            else if (c == '&' && c2 == '=') k2 = TokenKind::AmpAssign;
            else if (c == '|' && c2 == '=') k2 = TokenKind::PipeAssign;
            else if (c == '^' && c2 == '=') k2 = TokenKind::CaretAssign;
            else if (c == '&' && c2 == '&') k2 = TokenKind::AmpAmp;
            else if (c == '|' && c2 == '|') k2 = TokenKind::PipePipe;
            else if (c == '=' && c2 == '=') k2 = TokenKind::EqEq;
            else if (c == '!' && c2 == '=') k2 = TokenKind::BangEq;
            else if (c == '<' && c2 == '=') k2 = TokenKind::LessEq;
            else if (c == '>' && c2 == '=') k2 = TokenKind::GreaterEq;
            else if (c == '<' && c2 == '<') k2 = TokenKind::LShift;
            else if (c == '>' && c2 == '>') k2 = TokenKind::RShift;

            if (k2 != TokenKind::Eof) {
                std::string t;
                t += advance();
                t += advance();
                out_tokens.push_back({k2, std::move(t), start_line, start_col, false});
                continue;
            }
        }

        // 1-char tokens
        TokenKind k1 = TokenKind::Eof;
        switch (c) {
        case '(': k1 = TokenKind::LParen; break;
        case ')': k1 = TokenKind::RParen; break;
        case '{': k1 = TokenKind::LBrace; break;
        case '}': k1 = TokenKind::RBrace; break;
        case '[': k1 = TokenKind::LBracket; break;
        case ']': k1 = TokenKind::RBracket; break;
        case ';': k1 = TokenKind::Semi; break;
        case ',': k1 = TokenKind::Comma; break;
        case '.': k1 = TokenKind::Dot; break;
        case ':': k1 = TokenKind::Colon; break;
        case '?': k1 = TokenKind::Question; break;
        case '=': k1 = TokenKind::Assign; break;
        case '+': k1 = TokenKind::Plus; break;
        case '-': k1 = TokenKind::Minus; break;
        case '*': k1 = TokenKind::Star; break;
        case '/': k1 = TokenKind::Slash; break;
        case '%': k1 = TokenKind::Percent; break;
        case '!': k1 = TokenKind::Bang; break;
        case '~': k1 = TokenKind::Tilde; break;
        case '&': k1 = TokenKind::Amp; break;
        case '|': k1 = TokenKind::Pipe; break;
        case '^': k1 = TokenKind::Caret; break;
        case '<': k1 = TokenKind::Less; break;
        case '>': k1 = TokenKind::Greater; break;
        default: break;
        }
        if (k1 != TokenKind::Eof) {
            std::string t(1, advance());
            out_tokens.push_back({k1, std::move(t), start_line, start_col, false});
            continue;
        }

        // Non-ASCII stray bytes or unexpected character
        out_error = "line " + std::to_string(start_line) + ":" + std::to_string(start_col) +
                    ": unexpected character in HLSL source";
        return false;
    }

    out_tokens.push_back({TokenKind::Eof, "", line, col, false});
    return true;
}

} // namespace hlsl
} // namespace artc
