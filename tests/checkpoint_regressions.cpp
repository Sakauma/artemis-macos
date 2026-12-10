// checkpoint_regressions.cpp — ARCV v2 container and validation.
#include "save/checkpoint.h"

#include <zlib.h>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {
int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) { ++g_failures; std::cerr << "FAIL: " << what << "\n"; }
}
} // namespace

int main() {
    artc::CheckpointV2 input;
    input.variables["lua.scr"] = std::string("a\0b", 3);
    input.flow.current_file = "scenario/main.iet";
    input.flow.pc = 7;
    input.flow.loaded = true;
    input.flow.frames.push_back({"system/ui.iet", 3, false, true,
                                 {true, true, false, true, false, false,
                                  "bgm", "", 125, 40}});
    input.flow.global_labels["game_start"] = "scenario/main.iet";
    input.scopes.push_back({{"time", {true, "1000"}}, {"name", {false, ""}}});
    input.scene.push_back({"lyc", {{"id", "bg"}, {"file", "image/bg"}}});
    input.scene.push_back({"print", {{"data", "restored"}}});
    input.backlog.layer_id = "blog";
    input.backlog.write = false;
    input.backlog.include_font = true;
    input.backlog.allow = true;
    {
        artc::CheckpointBacklogPage page;
        page.rect[0] = 1.5f; page.rect[1] = 2.5f; page.rect[2] = 300.0f; page.rect[3] = 40.0f;
        page.annotation = std::string("ann\0x", 5);
        page.text = "page text";
        page.offset = 12.5f;
        page.font["size"] = "20";
        page.font["face"] = "font.ttf";
        input.backlog.pages.push_back(std::move(page));
    }

    artc::CheckpointV2 output;
    std::vector<uint8_t> bytes;
    std::string error;
    Check(artc::EncodeCheckpointV2(input, bytes, error), error);
    Check(artc::DecodeCheckpointV2(bytes, output, error), error);
    Check(output.variables == input.variables, "binary variable round trip");
    Check(output.flow == input.flow, "runner flow round trip");
    Check(output.scopes == input.scopes, "macro scope round trip");
    Check(output.scene.size() == 2 && output.scene[1].attrs.at("data") == "restored",
          "scene command round trip");
    Check(output.backlog == input.backlog, "backlog model round trip");

    auto rejected = [&](const std::vector<uint8_t>& candidate, const char *name) {
        artc::CheckpointV2 decoded;
        std::string reason;
        Check(!artc::DecodeCheckpointV2(candidate, decoded, reason),
              std::string("reject ") + name);
    };
    auto bad_magic = bytes;
    bad_magic[0] = 'X';
    rejected(bad_magic, "magic");
    auto bad_version = bytes;
    bad_version[4] = 1;
    rejected(bad_version, "version");
    auto bad_crc = bytes;
    bad_crc.back() ^= 1;
    rejected(bad_crc, "CRC");
    rejected(std::vector<uint8_t>(bytes.begin(), bytes.end() - 1), "truncation");
    auto trailing = bytes;
    trailing.push_back(0);
    rejected(trailing, "trailing bytes");

    artc::CheckpointV2 invalid = input;
    invalid.flow.pc = std::numeric_limits<size_t>::max();
    Check(!artc::EncodeCheckpointV2(invalid, bytes, error), "invalid current PC");
    invalid = input;
    invalid.flow.frames[0].wait.remaining_ms = std::numeric_limits<uint64_t>::max();
    Check(!artc::EncodeCheckpointV2(invalid, bytes, error), "invalid remaining wait");
    invalid = input;
    invalid.scene[0].attrs["left"] = "nan";
    Check(!artc::EncodeCheckpointV2(invalid, bytes, error), "non-finite scene geometry");
    invalid = input;
    invalid = input;
    invalid.backlog.pages[0].offset = std::numeric_limits<float>::infinity();
    Check(!artc::EncodeCheckpointV2(invalid, bytes, error), "non-finite backlog offset");
    invalid.scene[0].attrs["file"] = std::string(16 * 1024 * 1024 + 1, 'x');
    Check(!artc::EncodeCheckpointV2(invalid, bytes, error), "oversized string");

    // Guard finite double -> float narrowing overflow in backlog rect & offset:
    // Re-encode a valid checkpoint, patch double bits to 1e300 / -1e300 with valid
    // CRC32, and verify DecodeCheckpointV2 rejects it instead of yielding +/-inf.
    {
        auto patch_double_and_crc = [](std::vector<uint8_t> buf, double from_val, double to_val) {
            uint64_t from_bits = 0, to_bits = 0;
            std::memcpy(&from_bits, &from_val, 8);
            std::memcpy(&to_bits, &to_val, 8);
            uint8_t needle[8]{}, repl[8]{};
            for (int i = 0; i < 8; ++i) {
                needle[i] = static_cast<uint8_t>(from_bits >> (i * 8));
                repl[i] = static_cast<uint8_t>(to_bits >> (i * 8));
            }
            bool patched = false;
            for (size_t i = 0; i + 8 <= buf.size() - 4; ++i) {
                if (std::memcmp(buf.data() + i, needle, 8) == 0) {
                    std::memcpy(buf.data() + i, repl, 8);
                    patched = true;
                    break;
                }
            }
            Check(patched, "located target double in checkpoint payload");
            const uint32_t crc = crc32(0, buf.data(), static_cast<uInt>(buf.size() - 4));
            for (int i = 0; i < 4; ++i) buf[buf.size() - 4 + i] = static_cast<uint8_t>(crc >> (i * 8));
            return buf;
        };

        std::vector<uint8_t> valid_bytes;
        Check(artc::EncodeCheckpointV2(input, valid_bytes, error), "re-encode valid checkpoint");
        // Patch rect[0] (1.5) -> +1e300 and -1e300
        rejected(patch_double_and_crc(valid_bytes, 1.5, 1e300), "backlog rect +1e300 float overflow");
        rejected(patch_double_and_crc(valid_bytes, 1.5, -1e300), "backlog rect -1e300 float overflow");
        // Patch page.offset (12.5) -> +1e300 and -1e300
        rejected(patch_double_and_crc(valid_bytes, 12.5, 1e300), "backlog offset +1e300 float overflow");
        rejected(patch_double_and_crc(valid_bytes, 12.5, -1e300), "backlog offset -1e300 float overflow");

        // Also reject malformed backlog page count claiming 65536 pages in tiny buffer
        std::vector<uint8_t> oom_cp = {'A', 'R', 'C', 'V', 2, 0, 0, 0};
        auto put32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) oom_cp.push_back(static_cast<uint8_t>(v >> (i * 8)));
        };
        auto put_sec = [&](const std::vector<uint8_t>& s) {
            put32(static_cast<uint32_t>(s.size()));
            oom_cp.insert(oom_cp.end(), s.begin(), s.end());
        };
        put_sec({0, 0, 0, 0}); // variables (0)
        // minimal valid flow section
        std::vector<uint8_t> min_flow;
        auto pf = [&](uint32_t v) { for (int i = 0; i < 4; ++i) min_flow.push_back(uint8_t(v >> (i * 8))); };
        pf(0); pf(0); pf(0); // current_file="", pc=0
        min_flow.insert(min_flow.end(), {0, 0, 0}); // flags
        min_flow.insert(min_flow.end(), {0, 0, 0, 0, 0, 0}); // wait flags
        pf(0); pf(0); pf(0); pf(0); pf(0); pf(0); // wait strings, rem_ms=0, auto_elapsed=0.0
        pf(0); pf(0); // global_labels=0, frames=0
        put_sec(min_flow);
        put_sec({0, 0, 0, 0}); // scopes (0)
        put_sec({0, 0, 0, 0}); // scene (0)
        put_sec({0, 0, 0, 0}); // audio (0)
        // backlog with layer_id="", 3 bools=0, page_count=65536, 0 bytes remaining
        std::vector<uint8_t> bad_bl{0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0}; // count = 65536 (0x00010000)
        put_sec(bad_bl);
        put32(crc32(0, oom_cp.data(), static_cast<uInt>(oom_cp.size())));
        rejected(oom_cp, "backlog page count OOM");
    }

    if (g_failures == 0) std::cout << "checkpoint_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
