// block_decode_regressions.cpp — DXT1/DXT3/DXT5/BC7 atlas decoding (serial & parallel).

#include "render/block_decode.h"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) { ++g_failures; std::cerr << "FAIL: " << what << "\n"; }
}
void Put16(std::vector<uint8_t> &b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }

uint32_t NextRand(uint32_t &state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

std::vector<uint8_t> SyntheticRawBlocks(int width, int height, size_t block_bytes, uint32_t seed) {
    const size_t bw = static_cast<size_t>((width + 3) / 4);
    const size_t bh = static_cast<size_t>((height + 3) / 4);
    std::vector<uint8_t> buf(bw * bh * block_bytes);
    for (size_t i = 0; i < buf.size(); ++i)
        buf[i] = static_cast<uint8_t>(NextRand(seed) & 0xFFu);
    return buf;
}

// Synthetic valid BC7 buffer cycling across all 8 BC7 modes (0..7) so every
// unpacker path (modes 0/2, 1/3/7, 4/5, 6) is covered with 100% synthetic data.
std::vector<uint8_t> SyntheticBc7Blocks(int width, int height, uint32_t seed) {
    const size_t bw = static_cast<size_t>((width + 3) / 4);
    const size_t bh = static_cast<size_t>((height + 3) / 4);
    const size_t total = bw * bh;
    std::vector<uint8_t> buf(total * 16);
    for (size_t blk = 0; blk < total; ++blk) {
        uint8_t *p = buf.data() + blk * 16;
        const uint32_t mode = static_cast<uint32_t>(blk & 7u);
        const uint8_t hi_rand = static_cast<uint8_t>(NextRand(seed) & 0xFFu);
        // Set lowest set bit to `mode`, randomize higher bits so mode selection
        // exercises all 8 BC7 modes while guaranteeing a valid mode header.
        const uint8_t mode_bit = static_cast<uint8_t>(1u << mode);
        const uint8_t upper_mask = static_cast<uint8_t>(~((mode_bit << 1) - 1u));
        p[0] = static_cast<uint8_t>(mode_bit | (hi_rand & upper_mask));
        for (size_t k = 1; k < 16; ++k)
            p[k] = static_cast<uint8_t>(NextRand(seed) & 0xFFu);
    }
    return buf;
}

// A 4x4 solid red block: RGB565 0xF800 twice, all color indices 0, alpha 255.
std::vector<uint8_t> RedDxt5Block() {
    std::vector<uint8_t> b;
    b.push_back(255); b.push_back(0);      // a0 > a1, alpha index 0 -> 255
    for (int i = 0; i < 6; ++i) b.push_back(0);
    Put16(b, 0xF800); Put16(b, 0xF800);    // c0 == c1 (4-color mode not used)
    for (int i = 0; i < 4; ++i) b.push_back(0);
    return b;
}

void TestDxt5SolidRed() {
    const auto block = RedDxt5Block();
    std::vector<uint8_t> out;
    artc::DecodeDxt5Blocks(block, 4, 4, out);
    Check(out.size() == 4 * 4 * 4, "dxt5 output size");
    bool all_red = true;
    for (size_t i = 0; i < out.size(); i += 4)
        if (out[i] != 255 || out[i + 1] != 0 || out[i + 2] != 0 || out[i + 3] != 255)
            all_red = false;
    Check(all_red, "dxt5 solid red block decodes to opaque red");
}

void TestDxt5PartialSize() {
    // One 4x4 block, but the image is 4x3: the fourth row is not written.
    const auto block = RedDxt5Block();
    std::vector<uint8_t> out;
    artc::DecodeDxt5Blocks(block, 4, 3, out);
    Check(out.size() == 4 * 3 * 4, "dxt5 partial output size");
    Check(out[0] == 255 && out[3] == 255, "dxt5 partial first pixel");
}

void TestDxt5Truncated() {
    std::vector<uint8_t> out;
    bool threw = false;
    try { artc::DecodeDxt5Blocks(std::vector<uint8_t>(8, 0), 4, 4, out); }
    catch (const std::exception &) { threw = true; }
    Check(threw, "dxt5 truncated block throws");
}

void TestDxt5FourColorWhenC0LeC1() {
    // BC3 (DXT5) color block MUST unconditionally use 4-color interpolation
    // even when c0 <= c1 (unlike BC1 1-bit alpha mode where index 3 is black).
    {
        std::vector<uint8_t> b;
        b.push_back(255); b.push_back(255); // opaque alpha
        for (int i = 0; i < 6; ++i) b.push_back(0);
        Put16(b, 0x0000); Put16(b, 0xFFFF); // c0 < c1 (black -> white)
        // Row 0 pixels 0..3 use indices 0, 1, 2, 3 -> byte = 0 | (1<<2) | (2<<4) | (3<<6) = 0xE4
        b.push_back(0xE4); b.push_back(0xE4); b.push_back(0xE4); b.push_back(0xE4);
        std::vector<uint8_t> out;
        artc::DecodeDxt5Blocks(b, 4, 4, out);
        Check(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 255, "dxt5 c0<c1 index 0 is c0");
        Check(out[4] == 255 && out[5] == 255 && out[6] == 255 && out[7] == 255, "dxt5 c0<c1 index 1 is c1");
        Check(out[8] == 85 && out[9] == 85 && out[10] == 85 && out[11] == 255, "dxt5 c0<c1 index 2 is 1/3 white");
        Check(out[12] == 170 && out[13] == 170 && out[14] == 170 && out[15] == 255,
              "dxt5 c0<c1 index 3 is 2/3 white (not black)");
    }
    {
        std::vector<uint8_t> b;
        b.push_back(255); b.push_back(255);
        for (int i = 0; i < 6; ++i) b.push_back(0);
        Put16(b, 0xF800); Put16(b, 0xF800); // c0 == c1 (red)
        // All pixels use index 3 (0xFF)
        for (int i = 0; i < 4; ++i) b.push_back(0xFF);
        std::vector<uint8_t> out;
        artc::DecodeDxt5Blocks(b, 4, 4, out);
        Check(out[0] == 255 && out[1] == 0 && out[2] == 0 && out[3] == 255,
              "dxt5 c0==c1 index 3 interpolates to red (not black)");
    }
}

void TestBc7Truncated() {
    std::vector<uint8_t> out;
    bool threw = false;
    try { artc::DecodeBc7Blocks(std::vector<uint8_t>(8, 0), 4, 4, out); }
    catch (const std::exception &) { threw = true; }
    Check(threw, "bc7 truncated block throws");
}

void TestParallelMatchesSerialBitExact() {
    // Cover below-threshold, exact-threshold (64x64 = 256 blocks),
    // non-multiple-of-4 edge dimensions, extreme aspect ratios, and large maps.
    const std::vector<std::pair<int, int>> sizes = {
        {1, 1},
        {3, 5},
        {60, 60},     // 225 blocks (below threshold)
        {64, 64},     // 256 blocks (exact threshold)
        {130, 130},   // 33x33 = 1089 blocks (non-multiple-of-4 both axes)
        {257, 67},    // 65x17 = 1105 blocks (non-multiple-of-4 asymmetric)
        {65, 259},    // 17x65 = 1105 blocks (tall asymmetric)
        {1, 1028},    // 1x257 = 257 blocks (narrow tall, adjacent scanlines share cache line)
        {1028, 5},    // 257x2 = 514 blocks (wide, 2 block rows)
        {1028, 3},    // 257x1 = 257 blocks (single block row)
        {512, 512},   // 128x128 = 16384 blocks (large atlas)
    };

    uint32_t seed = 0xC0FFEE17u;
    for (const auto &sz : sizes) {
        const int w = sz.first;
        const int h = sz.second;
        const std::string dim = std::to_string(w) + "x" + std::to_string(h);
        const size_t expected_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;

        // Pre-fill parallel output with sentinel bytes to catch any unwritten pixel.
        auto verify_pair = [&](const std::string &fmt,
                               const std::vector<uint8_t> &src,
                               void (*serial_fn)(const std::vector<uint8_t> &, int, int, std::vector<uint8_t> &),
                               void (*parallel_fn)(const std::vector<uint8_t> &, int, int, std::vector<uint8_t> &)) {
            std::vector<uint8_t> serial_out;
            std::vector<uint8_t> parallel_out(expected_bytes + 37, 0xA5);
            serial_fn(src, w, h, serial_out);
            parallel_fn(src, w, h, parallel_out);
            Check(serial_out.size() == expected_bytes, fmt + " " + dim + " serial size");
            Check(parallel_out.size() == expected_bytes, fmt + " " + dim + " parallel size");
            Check(parallel_out == serial_out, fmt + " " + dim + " parallel bit-exact with serial");
        };

        verify_pair("BC7", SyntheticBc7Blocks(w, h, seed += 101u),
                    artc::DecodeBc7BlocksSerial, artc::DecodeBc7Blocks);
        verify_pair("DXT5", SyntheticRawBlocks(w, h, 16, seed += 101u),
                    artc::DecodeDxt5BlocksSerial, artc::DecodeDxt5Blocks);
        verify_pair("DXT3", SyntheticRawBlocks(w, h, 16, seed += 101u),
                    artc::DecodeDxt3BlocksSerial, artc::DecodeDxt3Blocks);
        verify_pair("DXT1", SyntheticRawBlocks(w, h, 8, seed += 101u),
                    artc::DecodeDxt1BlocksSerial, artc::DecodeDxt1Blocks);
    }

    // Zero-dimension safety (must clear output and not throw).
    for (const auto &sz : std::vector<std::pair<int, int>>{{0, 0}, {0, 16}, {16, 0}}) {
        const int w = sz.first;
        const int h = sz.second;
        std::vector<uint8_t> out(16, 0xFF);
        artc::DecodeBc7Blocks({}, w, h, out);
        Check(out.empty(), "bc7 zero-dim clears output");
        out.assign(16, 0xFF);
        artc::DecodeDxt5Blocks({}, w, h, out);
        Check(out.empty(), "dxt5 zero-dim clears output");
        out.assign(16, 0xFF);
        artc::DecodeDxt3Blocks({}, w, h, out);
        Check(out.empty(), "dxt3 zero-dim clears output");
        out.assign(16, 0xFF);
        artc::DecodeDxt1Blocks({}, w, h, out);
        Check(out.empty(), "dxt1 zero-dim clears output");
    }
}

void TestDeterministicExceptionPropagation() {
    auto capture_error = [](auto &&fn) -> std::string {
        try {
            fn();
            return "";
        } catch (const std::runtime_error &e) {
            return e.what();
        }
    };

    // 1. Truncated large inputs across all 4 formats: exact same runtime_error.
    {
        const int w = 130, h = 130;
        const size_t blocks = static_cast<size_t>((w + 3) / 4) * static_cast<size_t>((h + 3) / 4);
        std::vector<uint8_t> out_s, out_p;

        const std::vector<uint8_t> trunc16(blocks * 16 - 1, 0x01);
        const std::vector<uint8_t> trunc8(blocks * 8 - 1, 0x01);

        const std::string bc7_s = capture_error([&] { artc::DecodeBc7BlocksSerial(trunc16, w, h, out_s); });
        const std::string bc7_p = capture_error([&] { artc::DecodeBc7Blocks(trunc16, w, h, out_p); });
        Check(bc7_s == "truncated BC7 block" && bc7_p == bc7_s, "bc7 large truncated matches serial");

        const std::string d5_s = capture_error([&] { artc::DecodeDxt5BlocksSerial(trunc16, w, h, out_s); });
        const std::string d5_p = capture_error([&] { artc::DecodeDxt5Blocks(trunc16, w, h, out_p); });
        Check(d5_s == "truncated DXT5 block" && d5_p == d5_s, "dxt5 large truncated matches serial");

        const std::string d3_s = capture_error([&] { artc::DecodeDxt3BlocksSerial(trunc16, w, h, out_s); });
        const std::string d3_p = capture_error([&] { artc::DecodeDxt3Blocks(trunc16, w, h, out_p); });
        Check(d3_s == "truncated DXT3 block" && d3_p == d3_s, "dxt3 large truncated matches serial");

        const std::string d1_s = capture_error([&] { artc::DecodeDxt1BlocksSerial(trunc8, w, h, out_s); });
        const std::string d1_p = capture_error([&] { artc::DecodeDxt1Blocks(trunc8, w, h, out_p); });
        Check(d1_s == "truncated DXT1 block" && d1_p == d1_s, "dxt1 large truncated matches serial");
    }

    // 2. Corrupted BC7 blocks (mode byte == 0x00) at first, middle, last, and
    // multiple simultaneous slice positions on large parallel textures.
    const std::vector<std::pair<int, int>> dims = {{130, 130}, {257, 67}, {256, 256}};
    for (const auto &sz : dims) {
        const int w = sz.first;
        const int h = sz.second;
        const size_t bw = static_cast<size_t>((w + 3) / 4);
        const size_t bh = static_cast<size_t>((h + 3) / 4);
        const size_t total = bw * bh;
        const std::vector<std::vector<size_t>> corrupt_sets = {
            {0},                              // very first block
            {total / 2},                      // middle slice
            {total - 1},                      // very last block
            {1, total / 3, (2 * total) / 3, total - 1}, // multiple slices failing concurrently
        };
        for (size_t case_idx = 0; case_idx < corrupt_sets.size(); ++case_idx) {
            auto src = SyntheticBc7Blocks(w, h, 0x5151u + static_cast<uint32_t>(case_idx));
            for (size_t blk : corrupt_sets[case_idx]) src[blk * 16] = 0x00;

            std::vector<uint8_t> out_s, out_p;
            const std::string err_s = capture_error([&] { artc::DecodeBc7BlocksSerial(src, w, h, out_s); });
            const std::string err_p = capture_error([&] { artc::DecodeBc7Blocks(src, w, h, out_p); });
            Check(err_s == "invalid BC7 block" && err_p == err_s,
                  "bc7 corrupted block deterministic throw (" + std::to_string(w) + "x" +
                      std::to_string(h) + " case " + std::to_string(case_idx) + ")");
        }
    }
}

void TestConcurrentDecodeCalls() {
    // Exercise simultaneous calls from multiple host threads (TSan verification).
    const int w = 130, h = 130;
    const auto bc7_src = SyntheticBc7Blocks(w, h, 0x9911u);
    const auto dxt5_src = SyntheticRawBlocks(w, h, 16, 0x9922u);
    std::vector<uint8_t> bc7_ref, dxt5_ref;
    artc::DecodeBc7BlocksSerial(bc7_src, w, h, bc7_ref);
    artc::DecodeDxt5BlocksSerial(dxt5_src, w, h, dxt5_ref);

    constexpr int kThreads = 4;
    std::vector<int> ok(kThreads, 0);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            bool local_ok = true;
            std::vector<uint8_t> out;
            for (int iter = 0; iter < 4; ++iter) {
                if ((t + iter) % 2 == 0) {
                    artc::DecodeBc7Blocks(bc7_src, w, h, out);
                    if (out != bc7_ref) local_ok = false;
                } else {
                    artc::DecodeDxt5Blocks(dxt5_src, w, h, out);
                    if (out != dxt5_ref) local_ok = false;
                }
            }
            ok[static_cast<size_t>(t)] = local_ok ? 1 : 0;
        });
    }
    for (auto &th : workers) th.join();
    for (int t = 0; t < kThreads; ++t)
        Check(ok[static_cast<size_t>(t)] == 1, "concurrent parallel decode thread " + std::to_string(t));
}

} // namespace

int main() {
    TestDxt5SolidRed();
    TestDxt5PartialSize();
    TestDxt5Truncated();
    TestDxt5FourColorWhenC0LeC1();
    TestBc7Truncated();
    TestParallelMatchesSerialBitExact();
    TestDeterministicExceptionPropagation();
    TestConcurrentDecodeCalls();
    if (g_failures == 0) std::cout << "block_decode_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
