#include "render/hlsl_preprocess.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <unordered_map>

namespace artc {
namespace {

bool IsShiftJisLead(unsigned char c) {
    return (c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC);
}

bool IsIdentStart(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_';
}

bool IsIdentChar(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return IsIdentStart(c) || (u >= '0' && u <= '9');
}

std::string Trim(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string NormalizeNewlines(const std::string &src) {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r') {
            if (i + 1 < src.size() && src[i + 1] == '\n') ++i;
            out += '\n';
        } else {
            out += src[i];
        }
    }
    return out;
}

std::string DirName(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return {};
    return path.substr(0, slash + 1);
}

struct MacroDef {
    bool is_function = false;
    std::vector<std::string> params;
    std::string body;
};

using MacroTable = std::unordered_map<std::string, MacroDef>;

// Expand macros in `text`, avoiding infinite recursion via `active` set.
std::string ExpandMacros(const std::string &text, const MacroTable &macros,
                         std::set<std::string> &active, int depth);

// Substitute formal parameters inside a function-like macro body.
std::string SubstituteMacroBody(const MacroDef &def,
                                const std::vector<std::string> &raw_args,
                                const std::vector<std::string> &expanded_args) {
    std::unordered_map<std::string, size_t> param_index;
    for (size_t i = 0; i < def.params.size(); ++i) {
        param_index[def.params[i]] = i;
    }

    // Tokenize body lightly so `#param`, `a ## b`, and identifier params work.
    struct Tok {
        bool is_ident = false;
        bool is_space = false;
        std::string text;
    };
    std::vector<Tok> toks;
    const std::string &b = def.body;
    size_t i = 0;
    while (i < b.size()) {
        if (std::isspace(static_cast<unsigned char>(b[i]))) {
            size_t j = i;
            while (j < b.size() && std::isspace(static_cast<unsigned char>(b[j]))) ++j;
            toks.push_back({false, true, b.substr(i, j - i)});
            i = j;
        } else if (b[i] == '"' || b[i] == '\'') {
            const char q = b[i];
            size_t j = i + 1;
            while (j < b.size() && b[j] != q) {
                if (b[j] == '\\' && j + 1 < b.size()) ++j;
                ++j;
            }
            if (j < b.size()) ++j;
            toks.push_back({false, false, b.substr(i, j - i)});
            i = j;
        } else if (IsIdentStart(b[i])) {
            size_t j = i + 1;
            while (j < b.size() && IsIdentChar(b[j])) ++j;
            toks.push_back({true, false, b.substr(i, j - i)});
            i = j;
        } else if (b[i] == '#' && i + 1 < b.size() && b[i + 1] == '#') {
            toks.push_back({false, false, "##"});
            i += 2;
        } else {
            toks.push_back({false, false, std::string(1, b[i])});
            ++i;
        }
    }

    auto next_non_space = [&](size_t idx) -> size_t {
        while (idx < toks.size() && toks[idx].is_space) ++idx;
        return idx;
    };

    std::string out;
    for (size_t t = 0; t < toks.size(); ++t) {
        if (toks[t].text == "#") {
            const size_t nxt = next_non_space(t + 1);
            if (nxt < toks.size() && toks[nxt].is_ident) {
                auto it = param_index.find(toks[nxt].text);
                if (it != param_index.end()) {
                    const std::string &raw =
                        it->second < raw_args.size() ? raw_args[it->second] : std::string();
                    out += '"';
                    for (char c : raw) {
                        if (c == '\\' || c == '"') out += '\\';
                        out += c;
                    }
                    out += '"';
                    t = nxt;
                    continue;
                }
            }
            out += '#';
            continue;
        }

        // Check if followed by `##` (token pasting uses raw argument text).
        const size_t maybe_paste = next_non_space(t + 1);
        const bool lhs_of_paste =
            !toks[t].is_space && maybe_paste < toks.size() && toks[maybe_paste].text == "##";
        if (toks[t].text == "##") {
            // Remove trailing spaces before paste.
            while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) {
                out.pop_back();
            }
            const size_t rhs = next_non_space(t + 1);
            if (rhs < toks.size()) {
                if (toks[rhs].is_ident) {
                    auto it = param_index.find(toks[rhs].text);
                    if (it != param_index.end()) {
                        out += (it->second < raw_args.size() ? Trim(raw_args[it->second]) : std::string());
                    } else {
                        out += toks[rhs].text;
                    }
                } else {
                    out += toks[rhs].text;
                }
                t = rhs;
            }
            continue;
        }

        if (toks[t].is_ident) {
            auto it = param_index.find(toks[t].text);
            if (it != param_index.end()) {
                if (lhs_of_paste) {
                    out += (it->second < raw_args.size() ? Trim(raw_args[it->second]) : std::string());
                } else {
                    out += (it->second < expanded_args.size() ? expanded_args[it->second] : std::string());
                }
                continue;
            }
        }
        out += toks[t].text;
    }
    return out;
}

std::string ExpandMacros(const std::string &text, const MacroTable &macros,
                         std::set<std::string> &active, int depth) {
    if (macros.empty() || depth > 32) return text;
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        // Preserve string/char literals untouched.
        if (text[i] == '"' || text[i] == '\'') {
            const char q = text[i];
            size_t j = i + 1;
            while (j < text.size() && text[j] != q) {
                if (text[j] == '\\' && j + 1 < text.size()) ++j;
                ++j;
            }
            if (j < text.size()) ++j;
            out.append(text, i, j - i);
            i = j;
            continue;
        }
        if (IsIdentStart(text[i])) {
            size_t j = i + 1;
            while (j < text.size() && IsIdentChar(text[j])) ++j;
            const std::string ident = text.substr(i, j - i);
            auto it = macros.find(ident);
            if (it != macros.end() && active.find(ident) == active.end()) {
                const MacroDef &def = it->second;
                if (!def.is_function) {
                    active.insert(ident);
                    out += ExpandMacros(def.body, macros, active, depth + 1);
                    active.erase(ident);
                    i = j;
                    continue;
                }
                // Function-like macro: requires '(' following optional whitespace.
                size_t k = j;
                while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) ++k;
                if (k < text.size() && text[k] == '(') {
                    // Parse balanced argument list.
                    std::vector<std::string> raw_args;
                    int paren = 1;
                    size_t arg_start = k + 1;
                    size_t p = k + 1;
                    bool closed = false;
                    while (p < text.size()) {
                        if (text[p] == '"' || text[p] == '\'') {
                            const char q = text[p++];
                            while (p < text.size() && text[p] != q) {
                                if (text[p] == '\\' && p + 1 < text.size()) ++p;
                                ++p;
                            }
                            if (p < text.size()) ++p;
                            continue;
                        }
                        if (text[p] == '(') {
                            ++paren;
                        } else if (text[p] == ')') {
                            --paren;
                            if (paren == 0) {
                                const std::string arg = text.substr(arg_start, p - arg_start);
                                if (!(def.params.empty() && raw_args.empty() && Trim(arg).empty())) {
                                    raw_args.push_back(Trim(arg));
                                }
                                closed = true;
                                ++p;
                                break;
                            }
                        } else if (text[p] == ',' && paren == 1) {
                            raw_args.push_back(Trim(text.substr(arg_start, p - arg_start)));
                            arg_start = p + 1;
                        }
                        ++p;
                    }
                    if (closed) {
                        std::vector<std::string> expanded_args;
                        expanded_args.reserve(raw_args.size());
                        for (const auto &a : raw_args) {
                            expanded_args.push_back(ExpandMacros(a, macros, active, depth + 1));
                        }
                        const std::string sub = SubstituteMacroBody(def, raw_args, expanded_args);
                        active.insert(ident);
                        out += ExpandMacros(sub, macros, active, depth + 1);
                        active.erase(ident);
                        i = p;
                        continue;
                    }
                }
            }
            out += ident;
            i = j;
            continue;
        }
        out += text[i++];
    }
    return out;
}

// Expand `defined(X)` and `defined X` before macro expansion in #if / #elif.
std::string ResolveDefinedOps(const std::string &expr, const MacroTable &macros,
                              std::string &err) {
    std::string out;
    size_t i = 0;
    while (i < expr.size()) {
        if (IsIdentStart(expr[i])) {
            size_t j = i + 1;
            while (j < expr.size() && IsIdentChar(expr[j])) ++j;
            const std::string word = expr.substr(i, j - i);
            if (word == "defined") {
                size_t k = j;
                while (k < expr.size() && std::isspace(static_cast<unsigned char>(expr[k]))) ++k;
                bool has_paren = false;
                if (k < expr.size() && expr[k] == '(') {
                    has_paren = true;
                    ++k;
                    while (k < expr.size() && std::isspace(static_cast<unsigned char>(expr[k]))) ++k;
                }
                if (k >= expr.size() || !IsIdentStart(expr[k])) {
                    err = "expected identifier after defined";
                    return {};
                }
                size_t id_end = k + 1;
                while (id_end < expr.size() && IsIdentChar(expr[id_end])) ++id_end;
                const std::string name = expr.substr(k, id_end - k);
                k = id_end;
                if (has_paren) {
                    while (k < expr.size() && std::isspace(static_cast<unsigned char>(expr[k]))) ++k;
                    if (k >= expr.size() || expr[k] != ')') {
                        err = "missing ')' after defined(" + name;
                        return {};
                    }
                    ++k;
                }
                out += (macros.find(name) != macros.end() ? "1" : "0");
                i = k;
                continue;
            }
            out += word;
            i = j;
            continue;
        }
        out += expr[i++];
    }
    return out;
}

// Recursive-descent constant integer expression evaluator for #if / #elif.
class ConstExprEval {
public:
    explicit ConstExprEval(const std::string &s) : s_(s) {}

    bool Eval(int64_t &result, std::string &err) {
        pos_ = 0;
        err_.clear();
        result = ParseTernary();
        SkipWs();
        if (err_.empty() && pos_ < s_.size()) {
            err_ = "unexpected token '" + s_.substr(pos_, std::min<size_t>(16, s_.size() - pos_)) +
                   "' in #if expression";
        }
        if (!err_.empty()) {
            err = err_;
            return false;
        }
        return true;
    }

private:
    const std::string &s_;
    size_t pos_ = 0;
    std::string err_;

    void SkipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool Match(const char *op) {
        SkipWs();
        const size_t n = std::char_traits<char>::length(op);
        if (pos_ + n > s_.size() || s_.compare(pos_, n, op) != 0) return false;
        // Avoid matching single '|' against '||' or '=' against '==', etc.
        if (n == 1 && pos_ + 1 < s_.size()) {
            const char c = op[0];
            const char nxt = s_[pos_ + 1];
            if ((c == '|' && nxt == '|') || (c == '&' && nxt == '&') ||
                (c == '<' && (nxt == '=' || nxt == '<')) ||
                (c == '>' && (nxt == '=' || nxt == '>')) ||
                (c == '!' && nxt == '=')) {
                return false;
            }
        }
        pos_ += n;
        return true;
    }

    int64_t ParseTernary() {
        const int64_t cond = ParseLogOr();
        if (Match("?")) {
            const int64_t tval = ParseTernary();
            if (!Match(":")) {
                if (err_.empty()) err_ = "expected ':' in ternary #if expression";
                return 0;
            }
            const int64_t fval = ParseTernary();
            return cond ? tval : fval;
        }
        return cond;
    }

    int64_t ParseLogOr() {
        int64_t v = ParseLogAnd();
        while (Match("||")) {
            const int64_t r = ParseLogAnd();
            v = (v || r) ? 1 : 0;
        }
        return v;
    }

    int64_t ParseLogAnd() {
        int64_t v = ParseBitOr();
        while (Match("&&")) {
            const int64_t r = ParseBitOr();
            v = (v && r) ? 1 : 0;
        }
        return v;
    }

    int64_t ParseBitOr() {
        int64_t v = ParseBitXor();
        while (Match("|")) v |= ParseBitXor();
        return v;
    }

    int64_t ParseBitXor() {
        int64_t v = ParseBitAnd();
        while (Match("^")) v ^= ParseBitAnd();
        return v;
    }

    int64_t ParseBitAnd() {
        int64_t v = ParseEq();
        while (Match("&")) v &= ParseEq();
        return v;
    }

    int64_t ParseEq() {
        int64_t v = ParseRel();
        for (;;) {
            if (Match("==")) v = (v == ParseRel()) ? 1 : 0;
            else if (Match("!=")) v = (v != ParseRel()) ? 1 : 0;
            else break;
        }
        return v;
    }

    int64_t ParseRel() {
        int64_t v = ParseShift();
        for (;;) {
            if (Match("<=")) v = (v <= ParseShift()) ? 1 : 0;
            else if (Match(">=")) v = (v >= ParseShift()) ? 1 : 0;
            else if (Match("<")) v = (v < ParseShift()) ? 1 : 0;
            else if (Match(">")) v = (v > ParseShift()) ? 1 : 0;
            else break;
        }
        return v;
    }

    int64_t ParseShift() {
        int64_t v = ParseAdd();
        for (;;) {
            if (Match("<<")) {
                const int64_t r = ParseAdd();
                v = (r >= 0 && r < 63) ? static_cast<int64_t>(static_cast<uint64_t>(v) << r) : 0;
            } else if (Match(">>")) {
                const int64_t r = ParseAdd();
                v = (r >= 0 && r < 63) ? (v >> r) : 0;
            } else {
                break;
            }
        }
        return v;
    }

    int64_t ParseAdd() {
        int64_t v = ParseMul();
        for (;;) {
            if (Match("+")) v += ParseMul();
            else if (Match("-")) v -= ParseMul();
            else break;
        }
        return v;
    }

    int64_t ParseMul() {
        int64_t v = ParseUnary();
        for (;;) {
            if (Match("*")) {
                v *= ParseUnary();
            } else if (Match("/")) {
                const int64_t r = ParseUnary();
                if (r == 0) {
                    if (err_.empty()) err_ = "division by zero in #if expression";
                    return 0;
                }
                v /= r;
            } else if (Match("%")) {
                const int64_t r = ParseUnary();
                if (r == 0) {
                    if (err_.empty()) err_ = "modulo by zero in #if expression";
                    return 0;
                }
                v %= r;
            } else {
                break;
            }
        }
        return v;
    }

    int64_t ParseUnary() {
        SkipWs();
        if (Match("!")) return !ParseUnary() ? 1 : 0;
        if (Match("~")) return ~ParseUnary();
        if (Match("+")) return ParseUnary();
        if (Match("-")) return -ParseUnary();
        return ParsePrimary();
    }

    int64_t ParsePrimary() {
        SkipWs();
        if (pos_ >= s_.size()) {
            if (err_.empty()) err_ = "unexpected end of #if expression";
            return 0;
        }
        if (s_[pos_] == '(') {
            ++pos_;
            const int64_t v = ParseTernary();
            if (!Match(")")) {
                if (err_.empty()) err_ = "missing ')' in #if expression";
            }
            return v;
        }
        if (std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            const char *start = s_.c_str() + pos_;
            char *end = nullptr;
            const unsigned long long v = std::strtoull(start, &end, 0);
            pos_ = static_cast<size_t>(end - s_.c_str());
            // Skip integer suffixes (u, U, l, L).
            while (pos_ < s_.size() &&
                   (s_[pos_] == 'u' || s_[pos_] == 'U' || s_[pos_] == 'l' || s_[pos_] == 'L')) {
                ++pos_;
            }
            return static_cast<int64_t>(v);
        }
        if (IsIdentStart(s_[pos_])) {
            size_t j = pos_ + 1;
            while (j < s_.size() && IsIdentChar(s_[j])) ++j;
            const std::string ident = s_.substr(pos_, j - pos_);
            pos_ = j;
            if (ident == "true") return 1;
            if (ident == "false") return 0;
            // Standard C preprocessor: undefined identifiers evaluate to 0.
            return 0;
        }
        if (err_.empty()) {
            err_ = std::string("unexpected character '") + s_[pos_] + "' in #if expression";
        }
        return 0;
    }
};

struct CondFrame {
    bool parent_active = true;
    bool branch_active = true;
    bool any_taken = false;
    bool seen_else = false;
    int line = 0;
};

struct PreprocessorState {
    MacroTable macros;
    const HlslIncludeResolver *resolver = nullptr;
    int max_depth = 16;

    bool EvalCondition(const std::string &raw_expr, bool &result, std::string &err) {
        std::string resolved = ResolveDefinedOps(raw_expr, macros, err);
        if (!err.empty()) return false;
        std::set<std::string> active;
        std::string expanded = ExpandMacros(resolved, macros, active, 0);
        int64_t val = 0;
        ConstExprEval eval(expanded);
        if (!eval.Eval(val, err)) return false;
        result = (val != 0);
        return true;
    }

    bool ProcessUnit(const std::string &raw_source, const std::string &unit_name,
                     int depth, std::string &out, std::string &out_error) {
        if (depth > max_depth) {
            out_error = unit_name + ": #include depth limit (" + std::to_string(max_depth) +
                        ") exceeded (possible circular include)";
            return false;
        }

        const std::string stripped = StripHlslComments(raw_source);
        // Split into logical lines, joining backslash-newline continuations for
        // directives while tracking original 1-based line numbers.
        struct LineInfo {
            std::string text;
            int line_no = 1;
            int extra_newlines = 0;
        };
        std::vector<LineInfo> lines;
        {
            size_t pos = 0;
            int line_no = 1;
            while (pos <= stripped.size()) {
                const size_t eol = stripped.find('\n', pos);
                std::string line = stripped.substr(
                    pos, eol == std::string::npos ? std::string::npos : eol - pos);
                int start_line = line_no;
                lines.push_back({std::move(line), start_line, 0});
                if (eol == std::string::npos) break;
                pos = eol + 1;
                ++line_no;
            }
            // Merge trailing '\' continuation lines properly.
            std::vector<LineInfo> merged;
            merged.reserve(lines.size());
            for (size_t idx = 0; idx < lines.size(); ++idx) {
                LineInfo cur = std::move(lines[idx]);
                while (!cur.text.empty() && cur.text.back() == '\\' && idx + 1 < lines.size()) {
                    cur.text.pop_back();
                    ++idx;
                    cur.text += lines[idx].text;
                    ++cur.extra_newlines;
                }
                merged.push_back(std::move(cur));
            }
            lines = std::move(merged);
        }

        std::vector<CondFrame> stack;
        auto is_active = [&]() {
            return stack.empty() || (stack.back().parent_active && stack.back().branch_active);
        };

        for (size_t li = 0; li < lines.size(); ++li) {
            const auto &ln = lines[li];
            const bool is_last = (li + 1 == lines.size());
            const size_t first = ln.text.find_first_not_of(" \t");
            if (first != std::string::npos && ln.text[first] == '#') {
                size_t p = first + 1;
                while (p < ln.text.size() && (ln.text[p] == ' ' || ln.text[p] == '\t')) ++p;
                size_t d_end = p;
                while (d_end < ln.text.size() && IsIdentChar(ln.text[d_end])) ++d_end;
                const std::string directive = ln.text.substr(p, d_end - p);
                const std::string rest = ln.text.substr(d_end);

                auto emit_blank_lines = [&]() {
                    for (int k = 0; k < ln.extra_newlines; ++k) out += '\n';
                    if (!is_last) out += '\n';
                };

                if (directive == "ifdef" || directive == "ifndef") {
                    const std::string name = Trim(rest);
                    if (name.empty() || !IsIdentStart(name[0])) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": expected macro name after #" + directive;
                        return false;
                    }
                    const bool parent = is_active();
                    const bool defined = macros.find(name) != macros.end();
                    const bool take = parent && (directive == "ifdef" ? defined : !defined);
                    stack.push_back({parent, take, take, false, ln.line_no});
                    emit_blank_lines();
                    continue;
                }

                if (directive == "if") {
                    const bool parent = is_active();
                    bool take = false;
                    if (parent) {
                        std::string err;
                        if (!EvalCondition(rest, take, err)) {
                            out_error = unit_name + ":" + std::to_string(ln.line_no) + ": " + err;
                            return false;
                        }
                    }
                    stack.push_back({parent, take, take, false, ln.line_no});
                    emit_blank_lines();
                    continue;
                }

                if (directive == "elif") {
                    if (stack.empty() || stack.back().seen_else) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": unexpected #elif";
                        return false;
                    }
                    auto &top = stack.back();
                    if (!top.parent_active || top.any_taken) {
                        top.branch_active = false;
                    } else {
                        bool take = false;
                        std::string err;
                        if (!EvalCondition(rest, take, err)) {
                            out_error = unit_name + ":" + std::to_string(ln.line_no) + ": " + err;
                            return false;
                        }
                        top.branch_active = take;
                        if (take) top.any_taken = true;
                    }
                    emit_blank_lines();
                    continue;
                }

                if (directive == "else") {
                    if (stack.empty() || stack.back().seen_else) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": unexpected #else";
                        return false;
                    }
                    auto &top = stack.back();
                    top.seen_else = true;
                    top.branch_active = top.parent_active && !top.any_taken;
                    if (top.branch_active) top.any_taken = true;
                    emit_blank_lines();
                    continue;
                }

                if (directive == "endif") {
                    if (stack.empty()) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": unmatched #endif";
                        return false;
                    }
                    stack.pop_back();
                    emit_blank_lines();
                    continue;
                }

                if (!is_active()) {
                    emit_blank_lines();
                    continue;
                }

                if (directive == "define") {
                    size_t q = 0;
                    while (q < rest.size() && (rest[q] == ' ' || rest[q] == '\t')) ++q;
                    if (q >= rest.size() || !IsIdentStart(rest[q])) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": expected macro name in #define";
                        return false;
                    }
                    size_t name_end = q + 1;
                    while (name_end < rest.size() && IsIdentChar(rest[name_end])) ++name_end;
                    const std::string name = rest.substr(q, name_end - q);
                    MacroDef def;
                    // Function-like macro ONLY if '(' immediately follows macro name (no space).
                    if (name_end < rest.size() && rest[name_end] == '(') {
                        def.is_function = true;
                        const size_t close = rest.find(')', name_end + 1);
                        if (close == std::string::npos) {
                            out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                        ": unterminated parameter list in #define " + name;
                            return false;
                        }
                        const std::string plist = rest.substr(name_end + 1, close - name_end - 1);
                        size_t ps = 0;
                        while (ps < plist.size()) {
                            const size_t comma = plist.find(',', ps);
                            const std::string param = Trim(plist.substr(
                                ps, comma == std::string::npos ? std::string::npos : comma - ps));
                            if (!param.empty()) def.params.push_back(param);
                            if (comma == std::string::npos) break;
                            ps = comma + 1;
                        }
                        def.body = Trim(rest.substr(close + 1));
                    } else {
                        def.body = Trim(rest.substr(name_end));
                    }
                    macros[name] = std::move(def);
                    emit_blank_lines();
                    continue;
                }

                if (directive == "undef") {
                    const std::string name = Trim(rest);
                    if (!name.empty()) macros.erase(name);
                    emit_blank_lines();
                    continue;
                }

                if (directive == "include") {
                    const std::string arg = Trim(rest);
                    std::string inc_path;
                    if (arg.size() >= 2 &&
                        ((arg.front() == '"' && arg.back() == '"') ||
                         (arg.front() == '<' && arg.back() == '>'))) {
                        inc_path = arg.substr(1, arg.size() - 2);
                    } else {
                        // Allow macro-expanded include path.
                        std::set<std::string> act;
                        const std::string exp = Trim(ExpandMacros(arg, macros, act, 0));
                        if (exp.size() >= 2 &&
                            ((exp.front() == '"' && exp.back() == '"') ||
                             (exp.front() == '<' && exp.back() == '>'))) {
                            inc_path = exp.substr(1, exp.size() - 2);
                        }
                    }
                    if (inc_path.empty()) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": malformed #include directive";
                        return false;
                    }
                    if (!resolver || !(*resolver)) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": #include \"" + inc_path + "\" has no include resolver";
                        return false;
                    }
                    std::string inc_src;
                    std::string resolved_name = inc_path;
                    bool found = false;
                    const std::string parent_dir = DirName(unit_name);
                    if (!parent_dir.empty() && inc_path.find(':') == std::string::npos &&
                        inc_path[0] != '/') {
                        const std::string rel = parent_dir + inc_path;
                        if ((*resolver)(rel, inc_src)) {
                            found = true;
                            resolved_name = rel;
                        }
                    }
                    if (!found) {
                        found = (*resolver)(inc_path, inc_src);
                    }
                    if (!found) {
                        out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                    ": failed to resolve #include \"" + inc_path + "\"";
                        return false;
                    }
                    std::string inc_out;
                    if (!ProcessUnit(inc_src, resolved_name, depth + 1, inc_out, out_error)) {
                        return false;
                    }
                    out += inc_out;
                    if (!inc_out.empty() && inc_out.back() != '\n') out += '\n';
                    for (int k = 0; k < ln.extra_newlines; ++k) out += '\n';
                    continue;
                }

                if (directive == "pragma") {
                    // Preserve #pragma directives (e.g. #pragma pack_matrix(...))
                    // for the parser to inspect.
                    out += ln.text;
                    emit_blank_lines();
                    continue;
                }

                if (directive == "error") {
                    out_error = unit_name + ":" + std::to_string(ln.line_no) +
                                ": #error " + Trim(rest);
                    return false;
                }

                // Unknown directives (#line, #version, #extension, etc.):
                // preserve #version/#extension for GLSL passthrough, drop #line.
                if (directive == "version" || directive == "extension") {
                    out += ln.text;
                }
                emit_blank_lines();
                continue;
            }

            if (is_active()) {
                std::set<std::string> active;
                out += ExpandMacros(ln.text, macros, active, 0);
            }
            for (int k = 0; k < ln.extra_newlines; ++k) out += '\n';
            if (!is_last) out += '\n';
        }

        if (!stack.empty()) {
            out_error = unit_name + ":" + std::to_string(stack.back().line) +
                        ": unterminated #if/#ifdef/#ifndef directive";
            return false;
        }
        return true;
    }
};

} // namespace

std::string StripHlslComments(const std::string &source) {
    const std::string norm = NormalizeNewlines(source);
    std::string out;
    out.reserve(norm.size());
    size_t i = 0;
    while (i < norm.size()) {
        // Keep string literals intact so "http://..." is not stripped.
        if (norm[i] == '"') {
            out += norm[i++];
            while (i < norm.size()) {
                const unsigned char u = static_cast<unsigned char>(norm[i]);
                if (IsShiftJisLead(u) && i + 1 < norm.size() && norm[i + 1] != '\n') {
                    out += norm[i++];
                    out += norm[i++];
                    continue;
                }
                if (norm[i] == '\\' && i + 1 < norm.size()) {
                    out += norm[i++];
                    out += norm[i++];
                    continue;
                }
                const char c = norm[i++];
                out += c;
                if (c == '"' || c == '\n') break;
            }
            continue;
        }
        // Single-line // comment (Shift-JIS safe: never line-splice on CP932 0x5C).
        if (norm[i] == '/' && i + 1 < norm.size() && norm[i + 1] == '/') {
            i += 2;
            while (i < norm.size() && norm[i] != '\n') {
                const unsigned char u = static_cast<unsigned char>(norm[i]);
                if (IsShiftJisLead(u) && i + 1 < norm.size() && norm[i + 1] != '\n') {
                    i += 2;
                } else {
                    ++i;
                }
            }
            // Leave the '\n' for the main loop to emit.
            continue;
        }
        // Multi-line /* ... */ comment (preserve newlines, Shift-JIS safe).
        if (norm[i] == '/' && i + 1 < norm.size() && norm[i + 1] == '*') {
            i += 2;
            out += ' '; // Prevent accidentally pasting adjacent tokens: a/*c*/b -> a b
            while (i < norm.size()) {
                if (norm[i] == '*' && i + 1 < norm.size() && norm[i + 1] == '/') {
                    i += 2;
                    break;
                }
                if (norm[i] == '\n') {
                    out += '\n';
                    ++i;
                    continue;
                }
                const unsigned char u = static_cast<unsigned char>(norm[i]);
                if (IsShiftJisLead(u) && i + 1 < norm.size() && norm[i + 1] != '\n') {
                    i += 2;
                } else {
                    ++i;
                }
            }
            continue;
        }
        out += norm[i++];
    }
    return out;
}

bool PreprocessHlsl(
    const std::string &source,
    const HlslIncludeResolver &include_resolver,
    std::string &out_source,
    std::string &out_error,
    const std::vector<std::pair<std::string, std::string>> &predefines,
    int max_include_depth) {
    out_source.clear();
    out_error.clear();

    PreprocessorState state;
    state.resolver = &include_resolver;
    state.max_depth = std::max(1, max_include_depth);
    for (const auto &kv : predefines) {
        MacroDef def;
        def.body = kv.second;
        state.macros[kv.first] = std::move(def);
    }

    return state.ProcessUnit(source, "<shader>", 0, out_source, out_error);
}

} // namespace artc
