// text_rules_regressions.cpp — CJK line-break predicate classes.

#include "render/line_break.h"
#include "util/text.h"
#include "util/text_metrics.h"

#include <iostream>
#include <string>

namespace {
int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) { ++g_failures; std::cerr << "FAIL: " << what << "\n"; }
}
} // namespace

int main() {
    // Text size conversion: the tag size is a GDI character height (em), while
    // this rasteriser maps it onto the face's ascender-to-descender span.
    // The title's CJK face is 1448 units tall on a 1000-unit em, so size=44
    // renders an em of ~30.39 px at the default factor; the ratio needed to
    // match GDI semantics is 1.448.
    const double em = artc::EmPixelsForSize(44.0, 1.0, 1448, 1000);
    Check(em > 30.3 && em < 30.5, "size=44 renders an em of ~30.4 px");
    const double gain = artc::EmToSpanRatio(1448, 1000);
    Check(gain > 1.44 && gain < 1.46, "the span is ~1.448 em for this face");
    Check(artc::EmPixelsForSize(44.0, gain, 1448, 1000) > 43.9 &&
          artc::EmPixelsForSize(44.0, gain, 1448, 1000) < 44.1,
          "the em gain reproduces the tag size exactly");
    Check(artc::EmPixelsForSize(44.0, 1.0, 0, 1000) == 0.0,
          "degenerate metrics yield no scale");

    // Cannot start a line.
    Check(artc::ProhibitLineStart(U'」'), "closing bracket prohibits line start");
    Check(artc::ProhibitLineStart(U'。'), "full stop prohibits line start");
    Check(!artc::ProhibitLineStart(U'あ'), "kana allows line start");
    // Cannot end a line.
    Check(artc::ProhibitLineEnd(U'「'), "opening bracket prohibits line end");
    Check(!artc::ProhibitLineEnd(U'あ'), "kana allows line end");
    // Hanging punctuation.
    Check(artc::HangPunctuation(U'、') && artc::HangPunctuation(U'。'), "hanging punctuation");
    Check(!artc::HangPunctuation(U'！'), "fullwidth bang is not hanging");

    // Truncated/malformed UTF-8 must never throw std::out_of_range in Utf8Substr.
    const std::string truncated = "\xE3\x81"; // 2 bytes of a 3-byte UTF-8 char
    Check(artc::Utf8Length(truncated) == 1, "Utf8Length handles truncated trailing sequence");
    Check(artc::Utf8Substr(truncated, 1, 1).empty(),
          "Utf8Substr past truncated UTF-8 returns empty without throwing");
    Check(artc::Utf8Substr(truncated, 0, 1) == truncated,
          "Utf8Substr on truncated UTF-8 returns available bytes");
    const std::string mixed = "a\xF0\x9F"; // ASCII + truncated 4-byte sequence
    Check(artc::Utf8Substr(mixed, 2, 5).empty(),
          "Utf8Substr past mixed truncated UTF-8 returns empty without throwing");
    Check(artc::Utf8Substr("あいう", 1, 2) == "いう",
          "Utf8Substr extracts valid multi-byte slice");
    if (g_failures == 0) std::cout << "text_rules_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
