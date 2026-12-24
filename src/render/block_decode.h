// block_decode.h — BC-family texture decoding for E-mote atlases.
//
// DXT1/DXT3/DXT5 (BC1/BC2/BC3) are decoded here; BC7/BPTC uses the vendored
// bc7decomp. All decoders return RGBA8, tightly packed, row-major, trimmed to
// width*height. Large textures (>= kBlockDecodeParallelThreshold blocks and
// >= 2 block rows) automatically parallelize across block rows with bit-exact
// output and deterministic scanline-order error reporting.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace artc {

// Minimum total 4x4 block count before decoding fans out across worker slices
// (requires at least 2 block rows).
constexpr size_t kBlockDecodeParallelThreshold = 256;

// `src` must hold ceil(w/4)*ceil(h/4)*16 bytes.
void DecodeDxt5Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out);
// BC1/BC2; DXT1 `src` holds 8 bytes per 4x4 block (1-bit-alpha mode included).
void DecodeDxt1Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out);
void DecodeDxt3Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out);
void DecodeBc7Blocks(const std::vector<uint8_t> &src, int width, int height,
                     std::vector<uint8_t> &out);

// Single-threaded reference entry points (guaranteed serial execution). Output
// RGBA bytes and thrown std::runtime_error messages are bit-exact with the
// default entry points above.
void DecodeDxt5BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out);
void DecodeDxt1BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out);
void DecodeDxt3BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out);
void DecodeBc7BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                           std::vector<uint8_t> &out);

} // namespace artc
