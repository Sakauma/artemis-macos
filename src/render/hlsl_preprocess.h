// hlsl_preprocess.h — comment stripping and lightweight C preprocessor for HLSL.
//
// Strips // and /* */ comments while preserving newlines (100% Shift-JIS/CP932
// safe: Shift-JIS trail bytes such as 0x5C in comments never splice lines or
// break comment termination). Supports #define (object & function-like macros),
// #undef, #if/#ifdef/#ifndef/#elif/#else/#endif with constant expressions and
// defined(), and #include via a pluggable resolver with circular-include guard.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace artc {

// Resolver for `#include "path"` directives. Should populate `out_source` and
// return true if found, or return false if missing.
using HlslIncludeResolver =
    std::function<bool(const std::string &path, std::string &out_source)>;

// Strip // and /* */ comments from `source` while preserving '\n' count and
// handling Shift-JIS/CP932 byte pairs safely inside comments.
std::string StripHlslComments(const std::string &source);

// Run comment stripping + C preprocessing on `source`.
// Returns true on success and writes preprocessed text into `out_source`.
// On failure (missing include, circular include, bad #if expression,
// unterminated conditional, etc.), returns false with a diagnostic in `out_error`.
bool PreprocessHlsl(
    const std::string &source,
    const HlslIncludeResolver &include_resolver,
    std::string &out_source,
    std::string &out_error,
    const std::vector<std::pair<std::string, std::string>> &predefines = {},
    int max_include_depth = 16);

} // namespace artc
