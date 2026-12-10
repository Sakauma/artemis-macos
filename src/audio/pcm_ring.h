// pcm_ring.h — lock-free SPSC ring and decode-ahead buffer of interleaved
// stereo int16 samples.
//
// Decoupling step (T2-3): real-time audio callbacks (OpenSL ES buffer-queue,
// Apple CoreAudio AudioUnit render) have hard real-time constraints, so they
// must never lock a mutex, allocate memory, or run Vorbis/FFmpeg decoding
// inline. A background feed thread decodes ahead into PcmFeedBuffer; the
// callback only copies samples out (and pads silence on underrun).
//
// One producer (the feed thread, or a one-shot prime before the voice becomes
// visible to it) and one consumer (the audio callback). Capacity is rounded up
// to a power of two; one slot is kept free so full/empty are distinguishable.
#pragma once
#include "audio/pcm_stream.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace artc {

class PcmRing {
public:
    explicit PcmRing(size_t capacity_samples)
        : buf_(RoundPow2(capacity_samples + 1)) {}

    // Producer: writes up to `samples`, returning how many were stored
    // (truncated at the free space).
    size_t Write(const int16_t *src, size_t samples) {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        const size_t free_slots = buf_.size() - 1 - Count(head, tail);
        const size_t n = samples < free_slots ? samples : free_slots;
        if (n == 0) return 0;
        const size_t start = head & mask();
        const size_t first = std::min(n, buf_.size() - start);
        std::memcpy(buf_.data() + start, src, first * sizeof(int16_t));
        if (n > first) {
            std::memcpy(buf_.data(), src + first, (n - first) * sizeof(int16_t));
        }
        head_.store(head + n, std::memory_order_release);
        return n;
    }

    // Consumer: reads up to `samples`, returning how many were available.
    size_t Read(int16_t *dst, size_t samples) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t head = head_.load(std::memory_order_acquire);
        const size_t avail = Count(head, tail);
        const size_t n = samples < avail ? samples : avail;
        if (n == 0) return 0;
        const size_t start = tail & mask();
        const size_t first = std::min(n, buf_.size() - start);
        std::memcpy(dst, buf_.data() + start, first * sizeof(int16_t));
        if (n > first) {
            std::memcpy(dst + first, buf_.data(), (n - first) * sizeof(int16_t));
        }
        tail_.store(tail + n, std::memory_order_release);
        return n;
    }

    size_t Available() const {
        return Count(head_.load(std::memory_order_acquire),
                     tail_.load(std::memory_order_acquire));
    }
    size_t Space() const { return buf_.size() - 1 - Available(); }
    size_t Capacity() const { return buf_.size() - 1; }

private:
    static size_t RoundPow2(size_t v) {
        size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }
    size_t mask() const { return buf_.size() - 1; }
    size_t Count(size_t head, size_t tail) const { return (head - tail) & mask(); }

    std::vector<int16_t> buf_;
    std::atomic<size_t> head_{0};   // producer cursor
    std::atomic<size_t> tail_{0};   // consumer cursor
};

// Lock-free SPSC decode-ahead buffer pairing a PcmRing with acquire/release
// end-of-stream synchronization.
//
// Ordering invariant (prevents both data races on PcmStream::Ended() and the
// tail-audio drop race):
//   Producer: ReadStereo() -> ring_.Write() (release) -> stream_ended_(release)
//   Consumer: ring_.Read() (acquire) -> if short and stream_ended_(acquire),
//             perform a second ring_.Read() to drain every tail sample written
//             before EOS, and report drained only when ring_.Available() == 0.
//
// The consumer never accesses PcmStream, never acquires a lock, and never
// allocates memory.
class PcmFeedBuffer {
public:
    static constexpr size_t kChunkFrames = 2048;
    static constexpr size_t kChunkSamples = kChunkFrames * 2;

    struct DrainResult {
        size_t frames = 0;      // stereo frames copied into dst
        bool drained = false;   // stream reached EOS and ring is completely empty
        bool underrun = false;  // fewer frames than requested while stream is still live
    };

    explicit PcmFeedBuffer(size_t capacity_frames)
        : ring_(capacity_frames * 2) {}

    // Producer thread only (or one-shot prime before voice publication).
    // Decodes up to `max_frames` stereo frames (0 = fill ring up to free space)
    // from `source`, returning the stereo frame count written.
    size_t Feed(PcmStream &source, size_t max_frames = 0,
                const std::atomic<bool> *cancel = nullptr) {
        if (stream_ended_.load(std::memory_order_relaxed)) return 0;
        const size_t cap_frames = ring_.Capacity() / 2;
        const size_t min_chunk =
            std::min(kChunkFrames, std::max<size_t>(1, cap_frames / 4));
        int16_t scratch[kChunkSamples];
        size_t total_frames = 0;
        while (!cancel || !cancel->load(std::memory_order_acquire)) {
            const size_t space_frames = ring_.Space() / 2;
            if (space_frames == 0) break;
            if (source.Ended()) {
                stream_ended_.store(true, std::memory_order_release);
                break;
            }
            if (max_frames > 0 && total_frames >= max_frames) break;
            if (max_frames == 0 && space_frames < min_chunk) break;
            size_t want = std::min(space_frames, kChunkFrames);
            if (max_frames > 0) {
                want = std::min(want, max_frames - total_frames);
            }
            const size_t got = source.ReadStereo(scratch, want);
            if (got > 0) {
                const size_t wrote = ring_.Write(scratch, got * 2) / 2;
                total_frames += wrote;
            }
            if (source.Ended() || got == 0) {
                // Every frame produced up to EOF is already committed to ring_
                // (since got <= want <= space_frames); publish EOS strictly after.
                stream_ended_.store(true, std::memory_order_release);
                break;
            }
        }
        return total_frames;
    }

    // Consumer thread only (RT-safe: lock-free, allocation-free, no PcmStream access).
    DrainResult Drain(int16_t *dst, size_t frames) {
        DrainResult res{};
        res.frames = ring_.Read(dst, frames * 2) / 2;
        if (res.frames < frames) {
            if (stream_ended_.load(std::memory_order_acquire)) {
                res.frames += ring_.Read(dst + res.frames * 2,
                                         (frames - res.frames) * 2) / 2;
                res.drained = (ring_.Available() == 0);
            } else {
                res.underrun = true;
            }
        } else if (stream_ended_.load(std::memory_order_acquire) &&
                   ring_.Available() == 0) {
            res.drained = true;
        }
        return res;
    }

    bool StreamEnded() const {
        return stream_ended_.load(std::memory_order_acquire);
    }
    size_t AvailableFrames() const { return ring_.Available() / 2; }
    size_t SpaceFrames() const { return ring_.Space() / 2; }
    size_t CapacityFrames() const { return ring_.Capacity() / 2; }

private:
    PcmRing ring_;
    std::atomic<bool> stream_ended_{false};
};

} // namespace artc
