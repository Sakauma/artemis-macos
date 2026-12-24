#include "render/block_decode.h"
#include "render/bc7decomp.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(__APPLE__) && !defined(ARTC_BLOCK_DECODE_FORCE_STD_THREAD)
#include <dispatch/dispatch.h>
#endif

namespace artc {

namespace {

constexpr uint64_t kNoErrorBlock = std::numeric_limits<uint64_t>::max();

// Shared BC1 colour expansion: 565 endpoints plus the 2-bit index table.
// `punch` selects the c0<=c1 3-colour + transparent mode (DXT1 only).
// DXT3 (BC2) and DXT5 (BC3) carry independent alpha blocks and ALWAYS use
// 4-colour interpolation regardless of whether c0 <= c1.
void Bc1Colors(const uint8_t *block, bool punch, uint8_t colors[4][4]) {
    const uint16_t c0 = uint16_t(block[0] | (block[1] << 8));
    const uint16_t c1 = uint16_t(block[2] | (block[3] << 8));
    const auto rgb = [](uint16_t c, uint8_t *o) {
        o[0] = uint8_t(((c >> 11) & 0x1F) * 255 / 31);
        o[1] = uint8_t(((c >> 5) & 0x3F) * 255 / 63);
        o[2] = uint8_t((c & 0x1F) * 255 / 31);
    };
    rgb(c0, colors[0]);
    rgb(c1, colors[1]);
    colors[0][3] = colors[1][3] = 255;
    if (!punch || c0 > c1) {
        for (int k = 0; k < 3; ++k) {
            colors[2][k] = uint8_t((2 * colors[0][k] + colors[1][k]) / 3);
            colors[3][k] = uint8_t((colors[0][k] + 2 * colors[1][k]) / 3);
        }
        colors[2][3] = colors[3][3] = 255;
    } else {
        for (int k = 0; k < 3; ++k) {
            colors[2][k] = uint8_t((colors[0][k] + colors[1][k]) / 2);
            colors[3][k] = 0;
        }
        colors[2][3] = 255;
        colors[3][3] = 0;  // punch-through black
    }
}

bool PrepareBlockDecode(const std::vector<uint8_t> &src, int width, int height,
                        uint64_t block_bytes, const char *trunc_msg,
                        std::vector<uint8_t> &out, int &bw, int &bh) {
    if (width <= 0 || height <= 0) {
        out.clear();
        bw = 0;
        bh = 0;
        return false;
    }
    bw = (width + 3) / 4;
    bh = (height + 3) / 4;
    const uint64_t total_blocks = static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
    const uint64_t required_bytes = total_blocks * block_bytes;
    if (static_cast<uint64_t>(src.size()) < required_bytes)
        throw std::runtime_error(trunc_msg);
    const uint64_t out_bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4u;
    if (out_bytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        throw std::runtime_error("decoded image size overflow");
    out.resize(static_cast<size_t>(out_bytes));
    return true;
}

size_t ComputeParallelPlan(int bw, int bh, bool allow_parallel, size_t &num_workers) {
    num_workers = 1;
    if (!allow_parallel || bh < 2) return 1;
    const uint64_t total_blocks = static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
    if (total_blocks < kBlockDecodeParallelThreshold) return 1;
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    if (hw <= 1) return 1;
    constexpr uint64_t kMinBlocksPerSlice = 64;
    const size_t max_by_work = static_cast<size_t>(
        std::max<uint64_t>(1, total_blocks / kMinBlocksPerSlice));
    const size_t workers = std::min<size_t>(
        {static_cast<size_t>(hw), static_cast<size_t>(bh), max_by_work});
    if (workers <= 1) return 1;
    num_workers = workers;
    // Multiple slices per worker let faster cores (e.g. Apple Silicon P-cores)
    // dynamically balance against slower cores without excessive dispatch cost.
    return std::min<size_t>({static_cast<size_t>(bh), workers * 4, max_by_work});
}

// Dispatches contiguous block-row slices [by_begin, by_end) across worker
// threads (GCD on Apple, bounded std::thread pool elsewhere). Any unexpected
// exception thrown inside a slice is captured per slice and deterministically
// rethrown on the calling thread in ascending scanline slice order.
template <typename SliceFn>
void RunBlockRowSlices(int bh, size_t num_slices, size_t num_workers, SliceFn &&fn) {
    if (num_slices <= 1) {
        fn(0, bh, 0);
        return;
    }

    std::vector<std::exception_ptr> slice_exceptions(num_slices);
    auto run_slice = [&](size_t slice_idx) {
        const int by_begin =
            static_cast<int>((static_cast<uint64_t>(slice_idx) * static_cast<uint64_t>(bh)) /
                             num_slices);
        const int by_end =
            static_cast<int>((static_cast<uint64_t>(slice_idx + 1) * static_cast<uint64_t>(bh)) /
                             num_slices);
        try {
            fn(by_begin, by_end, slice_idx);
        } catch (...) {
            slice_exceptions[slice_idx] = std::current_exception();
        }
    };

#if defined(__APPLE__) && !defined(ARTC_BLOCK_DECODE_FORCE_STD_THREAD)
    (void)num_workers;
    struct DispatchCtx {
        decltype(run_slice) *runner;
    };
    DispatchCtx ctx{&run_slice};
#if defined(DISPATCH_APPLY_AUTO)
    dispatch_queue_t queue = DISPATCH_APPLY_AUTO;
#else
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
#endif
    dispatch_apply_f(num_slices, queue, &ctx, [](void *raw, size_t slice_idx) {
        (*static_cast<DispatchCtx *>(raw)->runner)(slice_idx);
    });
#else
    std::atomic<size_t> next_slice{0};
    auto worker_loop = [&]() {
        while (true) {
            const size_t slice_idx = next_slice.fetch_add(1, std::memory_order_relaxed);
            if (slice_idx >= num_slices) break;
            run_slice(slice_idx);
        }
    };
    std::vector<std::thread> threads;
    threads.reserve(num_workers > 1 ? num_workers - 1 : 0);
    for (size_t t = 1; t < num_workers; ++t) {
        try {
            threads.emplace_back(worker_loop);
        } catch (...) {
            // Gracefully degrade to fewer workers; remaining slices are still
            // drained by already-spawned workers and the calling thread.
            break;
        }
    }
    worker_loop();
    for (auto &th : threads) {
        if (th.joinable()) th.join();
    }
#endif

    for (size_t s = 0; s < num_slices; ++s) {
        if (slice_exceptions[s]) std::rethrow_exception(slice_exceptions[s]);
    }
}

void DecodeDxt5Rows(const uint8_t *src_data, int width, int height, int bw,
                    int by_begin, int by_end, uint8_t *out_data) {
    for (int by = by_begin; by < by_end; ++by) {
        const int max_y = std::min(4, height - by * 4);
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t *block =
                src_data + (static_cast<size_t>(by) * static_cast<size_t>(bw) +
                            static_cast<size_t>(bx)) * 16;
            const uint8_t a0 = block[0], a1 = block[1];
            uint8_t alpha[8];
            alpha[0] = a0;
            alpha[1] = a1;
            if (a0 > a1) {
                for (int i = 0; i < 6; ++i)
                    alpha[2 + i] = static_cast<uint8_t>(((6 - i) * a0 + (1 + i) * a1) / 7);
            } else {
                for (int i = 0; i < 4; ++i)
                    alpha[2 + i] = static_cast<uint8_t>(((4 - i) * a0 + (1 + i) * a1) / 5);
                alpha[6] = 0;
                alpha[7] = 255;
            }
            uint64_t a_bits = 0;
            for (int i = 0; i < 6; ++i) a_bits |= uint64_t(block[2 + i]) << (8 * i);
            uint8_t pal[4][4];
            Bc1Colors(block + 8, false, pal);
            uint32_t c_bits = 0;
            for (int i = 0; i < 4; ++i) c_bits |= uint32_t(block[12 + i]) << (8 * i);
            const int max_x = std::min(4, width - bx * 4);
            for (int y = 0; y < max_y; ++y) {
                uint8_t *dst =
                    out_data + (static_cast<size_t>(by * 4 + y) * static_cast<size_t>(width) +
                                static_cast<size_t>(bx) * 4) * 4;
                for (int x = 0; x < max_x; ++x) {
                    const int idx = y * 4 + x;
                    const int ci = (c_bits >> (2 * idx)) & 3;
                    const int ai = (a_bits >> (3 * idx)) & 7;
                    dst[0] = pal[ci][0];
                    dst[1] = pal[ci][1];
                    dst[2] = pal[ci][2];
                    dst[3] = alpha[ai];
                    dst += 4;
                }
            }
        }
    }
}

void DecodeDxt1Rows(const uint8_t *src_data, int width, int height, int bw,
                    int by_begin, int by_end, uint8_t *out_data) {
    for (int by = by_begin; by < by_end; ++by) {
        const int max_y = std::min(4, height - by * 4);
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t *block =
                src_data + (static_cast<size_t>(by) * static_cast<size_t>(bw) +
                            static_cast<size_t>(bx)) * 8;
            uint8_t colors[4][4];
            Bc1Colors(block, true, colors);
            const uint32_t bits = uint32_t(block[4]) | (uint32_t(block[5]) << 8) |
                                  (uint32_t(block[6]) << 16) | (uint32_t(block[7]) << 24);
            const int max_x = std::min(4, width - bx * 4);
            for (int py = 0; py < max_y; ++py) {
                uint8_t *dst =
                    out_data + (static_cast<size_t>(by * 4 + py) * static_cast<size_t>(width) +
                                static_cast<size_t>(bx) * 4) * 4;
                for (int px = 0; px < max_x; ++px) {
                    const int index = (bits >> (2 * (py * 4 + px))) & 3;
                    std::copy_n(colors[index], 4, dst);
                    dst += 4;
                }
            }
        }
    }
}

void DecodeDxt3Rows(const uint8_t *src_data, int width, int height, int bw,
                    int by_begin, int by_end, uint8_t *out_data) {
    for (int by = by_begin; by < by_end; ++by) {
        const int max_y = std::min(4, height - by * 4);
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t *block =
                src_data + (static_cast<size_t>(by) * static_cast<size_t>(bw) +
                            static_cast<size_t>(bx)) * 16;
            uint64_t alpha = 0;
            for (int i = 0; i < 8; ++i) alpha |= uint64_t(block[i]) << (8 * i);
            uint8_t colors[4][4];
            Bc1Colors(block + 8, false, colors);
            const uint32_t bits = uint32_t(block[12]) | (uint32_t(block[13]) << 8) |
                                  (uint32_t(block[14]) << 16) | (uint32_t(block[15]) << 24);
            const int max_x = std::min(4, width - bx * 4);
            for (int py = 0; py < max_y; ++py) {
                uint8_t *o =
                    out_data + (static_cast<size_t>(by * 4 + py) * static_cast<size_t>(width) +
                                static_cast<size_t>(bx) * 4) * 4;
                for (int px = 0; px < max_x; ++px) {
                    const int index = (bits >> (2 * (py * 4 + px))) & 3;
                    std::copy_n(colors[index], 3, o);
                    o[3] = uint8_t(((alpha >> (4 * (py * 4 + px))) & 0xF) * 17);
                    o += 4;
                }
            }
        }
    }
}

void DecodeDxt5Impl(const std::vector<uint8_t> &src, int width, int height,
                    std::vector<uint8_t> &out, bool allow_parallel) {
    int bw = 0, bh = 0;
    if (!PrepareBlockDecode(src, width, height, 16, "truncated DXT5 block", out, bw, bh))
        return;
    size_t num_workers = 1;
    const size_t num_slices = ComputeParallelPlan(bw, bh, allow_parallel, num_workers);
    const uint8_t *src_data = src.data();
    uint8_t *out_data = out.data();
    RunBlockRowSlices(bh, num_slices, num_workers,
                      [=](int by_begin, int by_end, size_t) {
                          DecodeDxt5Rows(src_data, width, height, bw, by_begin, by_end, out_data);
                      });
}

void DecodeDxt1Impl(const std::vector<uint8_t> &src, int width, int height,
                    std::vector<uint8_t> &out, bool allow_parallel) {
    int bw = 0, bh = 0;
    if (!PrepareBlockDecode(src, width, height, 8, "truncated DXT1 block", out, bw, bh))
        return;
    size_t num_workers = 1;
    const size_t num_slices = ComputeParallelPlan(bw, bh, allow_parallel, num_workers);
    const uint8_t *src_data = src.data();
    uint8_t *out_data = out.data();
    RunBlockRowSlices(bh, num_slices, num_workers,
                      [=](int by_begin, int by_end, size_t) {
                          DecodeDxt1Rows(src_data, width, height, bw, by_begin, by_end, out_data);
                      });
}

void DecodeDxt3Impl(const std::vector<uint8_t> &src, int width, int height,
                    std::vector<uint8_t> &out, bool allow_parallel) {
    int bw = 0, bh = 0;
    if (!PrepareBlockDecode(src, width, height, 16, "truncated DXT3 block", out, bw, bh))
        return;
    size_t num_workers = 1;
    const size_t num_slices = ComputeParallelPlan(bw, bh, allow_parallel, num_workers);
    const uint8_t *src_data = src.data();
    uint8_t *out_data = out.data();
    RunBlockRowSlices(bh, num_slices, num_workers,
                      [=](int by_begin, int by_end, size_t) {
                          DecodeDxt3Rows(src_data, width, height, bw, by_begin, by_end, out_data);
                      });
}

void DecodeBc7Impl(const std::vector<uint8_t> &src, int width, int height,
                   std::vector<uint8_t> &out, bool allow_parallel) {
    int bw = 0, bh = 0;
    if (!PrepareBlockDecode(src, width, height, 16, "truncated BC7 block", out, bw, bh))
        return;
    size_t num_workers = 1;
    const size_t num_slices = ComputeParallelPlan(bw, bh, allow_parallel, num_workers);
    const uint8_t *src_data = src.data();
    uint8_t *out_data = out.data();

    std::atomic<uint64_t> first_error_block{kNoErrorBlock};
    std::vector<uint64_t> slice_error_block(num_slices, kNoErrorBlock);

    RunBlockRowSlices(bh, num_slices, num_workers,
                      [&](int by_begin, int by_end, size_t slice_idx) {
                          for (int by = by_begin; by < by_end; ++by) {
                              const uint64_t row_first =
                                  static_cast<uint64_t>(by) * static_cast<uint64_t>(bw);
                              if (first_error_block.load(std::memory_order_relaxed) < row_first)
                                  return;
                              const int max_y = std::min(4, height - by * 4);
                              for (int bx = 0; bx < bw; ++bx) {
                                  const uint64_t block_idx =
                                      row_first + static_cast<uint64_t>(bx);
                                  bc7decomp::color_rgba px[16];
                                  if (!bc7decomp::unpack_bc7(
                                          src_data + static_cast<size_t>(block_idx) * 16, px)) {
                                      slice_error_block[slice_idx] = block_idx;
                                      uint64_t cur =
                                          first_error_block.load(std::memory_order_relaxed);
                                      while (block_idx < cur &&
                                             !first_error_block.compare_exchange_weak(
                                                 cur, block_idx, std::memory_order_relaxed)) {
                                      }
                                      return;
                                  }
                                  const int max_x = std::min(4, width - bx * 4);
                                  for (int y = 0; y < max_y; ++y) {
                                      uint8_t *dst =
                                          out_data +
                                          (static_cast<size_t>(by * 4 + y) *
                                               static_cast<size_t>(width) +
                                           static_cast<size_t>(bx) * 4) *
                                              4;
                                      for (int x = 0; x < max_x; ++x) {
                                          const auto &c = px[y * 4 + x];
                                          dst[0] = c.r;
                                          dst[1] = c.g;
                                          dst[2] = c.b;
                                          dst[3] = c.a;
                                          dst += 4;
                                      }
                                  }
                              }
                          }
                      });

    // Deterministic scanline-order error reporting: slices cover ascending
    // row ranges, so the first slice with a recorded error holds the earliest
    // failing block in scanline order.
    for (size_t s = 0; s < num_slices; ++s) {
        if (slice_error_block[s] != kNoErrorBlock)
            throw std::runtime_error("invalid BC7 block");
    }
}

} // namespace

void DecodeDxt5Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out) {
    DecodeDxt5Impl(src, width, height, out, true);
}

void DecodeDxt1Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out) {
    DecodeDxt1Impl(src, width, height, out, true);
}

void DecodeDxt3Blocks(const std::vector<uint8_t> &src, int width, int height,
                      std::vector<uint8_t> &out) {
    DecodeDxt3Impl(src, width, height, out, true);
}

void DecodeBc7Blocks(const std::vector<uint8_t> &src, int width, int height,
                     std::vector<uint8_t> &out) {
    DecodeBc7Impl(src, width, height, out, true);
}

void DecodeDxt5BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out) {
    DecodeDxt5Impl(src, width, height, out, false);
}

void DecodeDxt1BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out) {
    DecodeDxt1Impl(src, width, height, out, false);
}

void DecodeDxt3BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                            std::vector<uint8_t> &out) {
    DecodeDxt3Impl(src, width, height, out, false);
}

void DecodeBc7BlocksSerial(const std::vector<uint8_t> &src, int width, int height,
                           std::vector<uint8_t> &out) {
    DecodeBc7Impl(src, width, height, out, false);
}

} // namespace artc
