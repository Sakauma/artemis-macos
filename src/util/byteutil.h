// byteutil.h — small shared byte helpers (hex key parsing, hexdump)
#pragma once
#include <cstdint>
#include <cctype>
#include <string>
#include <vector>

namespace artc {

// Parse "b3 28 3a ..." / "b3283a..." hex into bytes. Returns false on bad input.
inline bool ParseHexKey(const std::string &hex, std::vector<uint8_t> &out) {
    std::string clean;
    clean.reserve(hex.size());
    for (char c : hex) {
        if (c == ' ' || c == '\t' || c == ':' || c == '-') continue;
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        clean.push_back(c);
    }
    if (clean.empty() || clean.size() % 2) return false;
    out.clear();
    out.reserve(clean.size() / 2);
    auto nib = [](char c) -> int {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return (c >= '0' && c <= '9') ? c - '0' : c - 'a' + 10;
    };
    for (size_t i = 0; i < clean.size(); i += 2)
        out.push_back(static_cast<uint8_t>(nib(clean[i]) * 16 + nib(clean[i + 1])));
    return true;
}

inline std::string ToHex(const uint8_t *data, size_t len) {
    static const char *d = "0123456789abcdef";
    std::string s;
    s.reserve(len * 3);
    for (size_t i = 0; i < len; ++i) {
        if (i) s += ' ';
        s += d[data[i] >> 4];
        s += d[data[i] & 0xF];
    }
    return s;
}

inline bool IsValidUtf8(const std::string &s) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c1 & 0xC0) != 0x80) return false;
            i += 2;
        } else if (c == 0xE0) {
            if (i + 2 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            if (c1 < 0xA0 || c1 > 0xBF || (c2 & 0xC0) != 0x80) return false;
            i += 3;
        } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
            if (i + 2 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
            i += 3;
        } else if (c == 0xED) {
            if (i + 2 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            if (c1 < 0x80 || c1 > 0x9F || (c2 & 0xC0) != 0x80) return false;
            i += 3;
        } else if (c == 0xF0) {
            if (i + 3 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if (c1 < 0x90 || c1 > 0xBF || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80)
                return false;
            i += 4;
        } else if (c >= 0xF1 && c <= 0xF3) {
            if (i + 3 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80)
                return false;
            i += 4;
        } else if (c == 0xF4) {
            if (i + 3 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if (c1 < 0x80 || c1 > 0x8F || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80)
                return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

inline bool IsCp932LeadByte(unsigned char b) {
    return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC);
}

inline bool IsCp932TrailByte(unsigned char b) {
    return (b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFC);
}

inline std::string NormalizePackNameCp932(const std::string &name) {
    std::string s = name;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if (IsCp932LeadByte(b) && i + 1 < s.size() &&
            IsCp932TrailByte(static_cast<unsigned char>(s[i + 1]))) {
            ++i; // preserve double-byte CP932 trail bytes (e.g. 0x5C in ソ/表)
            continue;
        }
        if (s[i] == '\\') s[i] = '/';
    }
    return s;
}

inline std::string NormalizeLookupKeyCp932(const std::string &name) {
    std::string s = name;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if (IsCp932LeadByte(b) && i + 1 < s.size() &&
            IsCp932TrailByte(static_cast<unsigned char>(s[i + 1]))) {
            ++i; // preserve double-byte CP932 trail bytes (0x5C, 0x41..0x5A)
            continue;
        }
        if (s[i] == '\\') s[i] = '/';
        else if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
    }
    return s;
}

// Stable map for path separators used inside pack names ('\\' on Windows packs).
// Valid UTF-8 never uses < 0x80 as a continuation byte, so UTF-8 paths are
// normalized byte-wise while CP932 paths skip double-byte trail bytes.
inline std::string NormalizePackName(const std::string &name) {
    if (!IsValidUtf8(name)) return NormalizePackNameCp932(name);
    std::string s = name;
    for (char &c : s)
        if (c == '\\') c = '/';
    return s;
}

// Lookup key for pack entries: separator-normalized and ASCII-lowercased.
// The original engine treats entry names case-insensitively (first match wins).
inline std::string NormalizeLookupKey(const std::string &name) {
    if (!IsValidUtf8(name)) return NormalizeLookupKeyCp932(name);
    std::string s = name;
    for (char &c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

} // namespace artc
