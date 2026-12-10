#include "audio/pcm_ring.h"
#include "audio/vorbis_stream.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

static void Check(bool ok, const char* message) {
    if (!ok) { std::cerr << message << '\n'; std::exit(1); }
}

namespace {

uint32_t OggCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
        }
    }
    return crc;
}

// Replace the Vorbis comment packet in Page 1 of a standard Ogg Vorbis stream
// so we can test LOOPSTART/LOOPLENGTH/LOOPEND tags deterministically in memory.
std::vector<uint8_t> WithVorbisComments(const std::vector<uint8_t>& ogg,
                                        const std::vector<std::string>& comments) {
    Check(ogg.size() > 60 && std::memcmp(ogg.data(), "OggS", 4) == 0, "valid ogg page 0");
    const size_t p0_nseg = ogg[26];
    size_t p0_body = 0;
    for (size_t i = 0; i < p0_nseg; ++i) p0_body += ogg[27 + i];
    const size_t p1 = 27 + p0_nseg + p0_body;
    Check(p1 + 27 < ogg.size() && std::memcmp(ogg.data() + p1, "OggS", 4) == 0,
          "valid ogg page 1");
    const size_t p1_nseg = ogg[p1 + 26];
    Check(p1_nseg >= 2 && ogg[p1 + 27] < 255, "comment packet fits in one segment");
    const size_t old_comment_len = ogg[p1 + 27];
    const size_t p1_body = p1 + 27 + p1_nseg;
    Check(p1_body + old_comment_len <= ogg.size() &&
          std::memcmp(ogg.data() + p1_body, "\x03vorbis", 7) == 0,
          "page 1 starts with vorbis comment header");

    std::vector<uint8_t> packet = {'\x03', 'v', 'o', 'r', 'b', 'i', 's'};
    auto put32 = [&](uint32_t v) {
        packet.push_back(static_cast<uint8_t>(v & 0xff));
        packet.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
        packet.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
        packet.push_back(static_cast<uint8_t>((v >> 24) & 0xff));
    };
    const std::string vendor = "artc-test";
    put32(static_cast<uint32_t>(vendor.size()));
    packet.insert(packet.end(), vendor.begin(), vendor.end());
    put32(static_cast<uint32_t>(comments.size()));
    for (const auto& c : comments) {
        put32(static_cast<uint32_t>(c.size()));
        packet.insert(packet.end(), c.begin(), c.end());
    }
    packet.push_back(1);  // framing bit
    Check(packet.size() < 255, "synthetic comment packet fits in 1 Ogg segment");

    size_t rest_p1_body = 0;
    for (size_t i = 1; i < p1_nseg; ++i) rest_p1_body += ogg[p1 + 27 + i];
    const size_t p2 = p1_body + old_comment_len + rest_p1_body;

    std::vector<uint8_t> out;
    out.insert(out.end(), ogg.begin(), ogg.begin() + p1);
    const size_t out_p1 = out.size();
    out.insert(out.end(), ogg.begin() + p1, ogg.begin() + p1_body);
    out[out_p1 + 27] = static_cast<uint8_t>(packet.size());
    out.insert(out.end(), packet.begin(), packet.end());
    out.insert(out.end(), ogg.begin() + p1_body + old_comment_len, ogg.begin() + p2);

    out[out_p1 + 22] = out[out_p1 + 23] = out[out_p1 + 24] = out[out_p1 + 25] = 0;
    const uint32_t crc = OggCrc32(out.data() + out_p1, out.size() - out_p1);
    out[out_p1 + 22] = static_cast<uint8_t>(crc & 0xff);
    out[out_p1 + 23] = static_cast<uint8_t>((crc >> 8) & 0xff);
    out[out_p1 + 24] = static_cast<uint8_t>((crc >> 16) & 0xff);
    out[out_p1 + 25] = static_cast<uint8_t>((crc >> 24) & 0xff);

    out.insert(out.end(), ogg.begin() + p2, ogg.end());
    return out;
}

// Synthetic stream that tracks sample sequence and enforces single-thread
// producer ownership (catching any consumer-thread read of Ended()).
class PatternStream : public artc::PcmStream {
public:
    PatternStream(uint64_t total_frames, bool yield_at_end = false)
        : total_(total_frames), yield_at_end_(yield_at_end) {}

    void BindProducerThread(std::thread::id tid) {
        producer_tid_ = tid;
        check_tid_ = true;
    }

    size_t ReadStereo(int16_t* out, size_t frames) override {
        if (check_tid_) Check(std::this_thread::get_id() == producer_tid_,
                              "ReadStereo must run only on producer thread");
        const size_t n = static_cast<size_t>(std::min<uint64_t>(frames, total_ - pos_));
        for (size_t i = 0; i < n; ++i) {
            const uint64_t idx = pos_ + i;
            out[i * 2] = static_cast<int16_t>((idx * 7 + 1) & 0x7fff);
            out[i * 2 + 1] = static_cast<int16_t>((idx * 13 + 3) & 0x7fff);
        }
        pos_ += n;
        if (pos_ >= total_) {
            ended_ = true;
            // Deliberately widen the window between Ended() becoming true and
            // PcmFeedBuffer committing the final chunk into PcmRing.
            if (yield_at_end_) std::this_thread::yield();
        }
        return n;
    }

    int SampleRate() const override { return 44100; }
    uint64_t FrameCount() const override { return total_; }
    bool Ended() const override {
        if (check_tid_) Check(std::this_thread::get_id() == producer_tid_,
                              "Ended() must never be accessed from consumer thread");
        return ended_;
    }

private:
    uint64_t total_ = 0;
    uint64_t pos_ = 0;
    bool ended_ = false;
    bool yield_at_end_ = false;
    bool check_tid_ = false;
    std::thread::id producer_tid_{};
};

} // namespace

int main() {
    std::map<std::string, std::vector<uint8_t>> files;
    for (const std::string name : {"tone_a.ogg", "tone_b.ogg"}) {
        std::ifstream f(std::string(ARTC_TEST_DATA) + "/" + name, std::ios::binary);
        Check(bool(f), "open synthetic test tone");
        files[name] = {std::istreambuf_iterator<char>(f), {}};
    }
    auto read = [&](const std::string& name, std::vector<uint8_t>& bytes) {
        const auto f = files.find(name);
        if (f == files.end()) return false;
        bytes = f->second;
        return true;
    };
    auto decode = [&](const std::string& name) {
        artc::VorbisStream s;
        auto single = [&](const std::string& n, std::vector<uint8_t>& bytes) {
            return n == name && read(n, bytes);
        };
        Check(s.Open(single, name, false), "open non-looping tone");
        Check(s.SampleRate() == 44100 && !s.HasLoopSegment(), "source format and no-loop semantics");
        std::vector<int16_t> pcm(s.FrameCount() * 2);
        Check(s.ReadStereo(pcm.data(), pcm.size() / 2) == pcm.size() / 2, "decode exact stream length");
        Check(s.Ended() && s.ReadStereo(pcm.data(), 1) == 0, "finish on exact buffer boundary");
        for (size_t i=0; i<pcm.size(); i+=2) Check(pcm[i]==pcm[i+1], "mono expands to stereo");
        return pcm;
    };
    const auto intro = decode("tone_a.ogg"), repeat = decode("tone_b.ogg");
    std::vector<int16_t> expected = intro;
    for (int i=0;i<3;++i) expected.insert(expected.end(), repeat.begin(), repeat.end());
    artc::VorbisStream stream;
    Check(stream.Open(read, "tone_a.ogg", true) && stream.HasLoopSegment(), "discover intro companion");
    std::vector<int16_t> actual(expected.size());
    for (size_t i=0;i<actual.size()/2;) {
        const size_t count=std::min(size_t(513), actual.size()/2-i);
        Check(stream.ReadStereo(actual.data()+i*2, count)==count, "fill a block across segment boundaries");
        i+=count;
    }
    Check(actual == expected && !stream.Ended(), "intro plays once, loop repeats without gaps or duplicate samples");
    Check(stream.Open(read,"tone_a.ogg",false), "open two-segment non-looping source");
    actual.resize(intro.size()+repeat.size());
    Check(stream.FrameCount()*2==actual.size() &&
          stream.ReadStereo(actual.data(),actual.size()/2)==actual.size()/2 && stream.Ended(),
          "loop=0 plays both intro and body exactly once");
    Check(std::equal(actual.begin(),actual.end(),expected.begin()),"non-looping segment PCM");
    Check(stream.Open(read,"tone_a",true) && stream.HasLoopSegment(),
          "extensionless audio resolves the Vorbis file and its intro companion");
    actual.resize(expected.size());
    Check(stream.ReadStereo(actual.data(),actual.size()/2)==actual.size()/2 && actual==expected,
          "extensionless playback preserves the exact intro and loop PCM");
    files["exact"] = files.at("tone_a.ogg");
    files["exact.ogg"] = files.at("tone_b.ogg");
    Check(stream.Open(read,"exact",false), "an exact extensionless resource takes precedence");
    actual.resize(intro.size());
    Check(stream.ReadStereo(actual.data(),actual.size()/2)==actual.size()/2 && actual==intro,
          "extension inference does not replace an existing resource");
    files.erase("tone_b.ogg");
    Check(stream.Open(read, "tone_a.ogg", true) && !stream.HasLoopSegment(), "missing companion falls back to full-file loop");
    actual.resize(intro.size()*2);
    Check(stream.ReadStereo(actual.data(), actual.size()/2)==actual.size()/2, "whole-file loop fills output");
    Check(std::equal(intro.begin(), intro.end(), actual.begin()) &&
          std::equal(intro.begin(), intro.end(), actual.begin()+intro.size()), "fallback repeats exact PCM");

    // ---- Ogg Vorbis LOOPSTART / LOOPLENGTH comment tags --------------------
    {
        const size_t total_frames = intro.size() / 2;
        const size_t loop_start = total_frames / 4;
        const size_t loop_len = total_frames / 2;
        const size_t loop_end = loop_start + loop_len;
        files["tagged.ogg"] = WithVorbisComments(
            files.at("tone_a.ogg"),
            {"LOOPSTART=" + std::to_string(loop_start),
             "LOOPLENGTH=" + std::to_string(loop_len)});
        artc::VorbisStream tagged;
        Check(tagged.Open(read, "tagged.ogg", true) && !tagged.HasLoopSegment(),
              "open single-file ogg with LOOPSTART/LOOPLENGTH tags");
        std::vector<int16_t> expect_loop(intro.begin(), intro.begin() + loop_end * 2);
        for (int r = 0; r < 2; ++r) {
            expect_loop.insert(expect_loop.end(),
                               intro.begin() + loop_start * 2,
                               intro.begin() + loop_end * 2);
        }
        std::vector<int16_t> got_loop(expect_loop.size());
        for (size_t i = 0; i < got_loop.size() / 2;) {
            const size_t chunk = std::min<size_t>(331, got_loop.size() / 2 - i);
            Check(tagged.ReadStereo(got_loop.data() + i * 2, chunk) == chunk,
                  "read across LOOPSTART/LOOPLENGTH boundary");
            i += chunk;
        }
        Check(!tagged.Ended() && got_loop == expect_loop,
              "LOOPSTART/LOOPLENGTH loops sample-accurately without gaps or drift");
        // Non-looping playback plays the full file to EOF without truncating at loop_end.
        Check(tagged.Open(read, "tagged.ogg", false), "open tagged ogg non-looping");
        std::vector<int16_t> full_once(intro.size());
        Check(tagged.ReadStereo(full_once.data(), full_once.size() / 2) == full_once.size() / 2 &&
              tagged.Ended() && full_once == intro,
              "loop=0 plays full stream ignoring LOOPSTART/LOOPLENGTH");
    }

    files["broken.ogg"] = {1,2,3};
    Check(!stream.Open(read,"broken.ogg",true), "invalid stream rejected");

    // ---- DirectSound balance pan (HENPRI.exe 0x140162e00 parity) -----------
    int16_t pan[] = {10000, 10000};
    artc::ApplyStereoPan(pan, 1, -1000);
    Check(pan[0] == 10000 && pan[1] == 0, "left pan");
    pan[0] = pan[1] = 10000;
    artc::ApplyStereoPan(pan, 1, 1000);
    Check(pan[0] == 0 && pan[1] == 10000, "right pan");
    pan[0] = pan[1] = 10000;
    artc::ApplyStereoPan(pan, 1, 0);
    Check(pan[0] == 10000 && pan[1] == 10000, "center pan preserves unity gain (0 dB)");
    pan[0] = pan[1] = 10000;
    artc::ApplyStereoPan(pan, 1, -500);
    Check(pan[0] == 10000 && pan[1] == 5000, "half-left pan attenuates right only");
    pan[0] = pan[1] = 10000;
    artc::ApplyStereoPan(pan, 1, 500);
    Check(pan[0] == 5000 && pan[1] == 10000, "half-right pan attenuates left only");

    // ---- PcmRing (T2-3 decode-ahead buffer) --------------------------------
    // Water-level accounting, wrap-around, truncation at both ends, and a
    // producer/consumer thread hammering the SPSC contract.
    {
        artc::PcmRing ring(64);              // pow2 buffer, one slot kept free
        const size_t cap = ring.Capacity();
        Check(cap >= 64 && ring.Available() == 0 && ring.Space() == cap,
              "ring starts empty with full space");
        int16_t src[512];
        for (size_t i = 0; i < 512; ++i) src[i] = (int16_t)(i & 0x7fff);
        Check(ring.Write(src, cap + 16) == cap, "write truncates at capacity");
        Check(ring.Available() == cap && ring.Space() == 0, "water level after fill");
        int16_t dst[512] = {0};
        Check(ring.Read(dst, cap + 16) == cap, "read drains what was stored");
        Check(dst[0] == 0 && dst[cap - 1] == (int16_t)((cap - 1) & 0x7fff),
              "FIFO order preserved");
        Check(ring.Read(dst, 1) == 0, "empty read returns zero");
        // wrap: leave half the ring populated, drain most of it, then write a
        // block that rolls the producer cursor past the buffer end.
        const size_t half = cap / 2;
        Check(ring.Write(src, half) == half, "write before wrap");
        Check(ring.Read(dst, half - 10) == half - 10 && dst[0] == 0, "partial drain");
        Check(ring.Write(src, cap) == cap - 10, "write wraps and truncates at free space");
        Check(ring.Read(dst, cap) == cap, "read wraps across the buffer end");
        Check(dst[0] == (int16_t)((half - 10) & 0x7fff) &&
              dst[9] == (int16_t)((half - 1) & 0x7fff) &&
              dst[10] == 0 && dst[cap - 1] == (int16_t)((cap - 11) & 0x7fff),
              "wrapped data order preserved");

        artc::PcmRing spsc(1024);
        std::atomic<bool> done{false};
        std::atomic<uint64_t> written{0}, read_count{0};
        int16_t first_bad = 0;
        std::thread producer([&] {
            int16_t buf[128];
            for (uint64_t n = 0; n < 20000;) {
                const size_t take = (size_t)std::min<uint64_t>(128, 20000 - n);
                for (size_t i = 0; i < take; ++i) buf[i] = (int16_t)((n + i) & 0x7fff);
                const size_t put = spsc.Write(buf, take);
                n += put;
                written.fetch_add(put);
            }
        });
        std::thread consumer([&] {
            int16_t buf[97];   // deliberately not a divisor of the write size
            uint64_t expect = 0;
            while (read_count.load() < 20000) {
                const size_t got = spsc.Read(buf, 97);
                for (size_t i = 0; i < got; ++i) {
                    if (buf[i] != (int16_t)((expect + i) & 0x7fff)) first_bad = buf[i];
                }
                expect += got;
                read_count.fetch_add(got);
            }
        });
        producer.join();
        consumer.join();
        done = true;
        Check(written.load() == 20000 && read_count.load() == 20000 && first_bad == 0,
              "SPSC producer/consumer preserves every sample in order");
    }

    // ---- PcmFeedBuffer: short SFX <= 2048 frames (OpenSL 2-buffer prime) ---
    {
        for (const uint64_t sfx_frames : {uint64_t(1), uint64_t(64), uint64_t(1024),
                                          uint64_t(2048), uint64_t(2049), uint64_t(4096)}) {
            PatternStream src(sfx_frames);
            artc::PcmFeedBuffer pump(artc::PcmFeedBuffer::kChunkFrames * 8);
            const size_t primed = pump.Feed(src);
            Check(primed == sfx_frames && pump.StreamEnded(),
                  "short SFX primes completely into ring");

            // Simulate OpenSL PlayStream's two startup Queue() calls of 2048 frames.
            std::vector<int16_t> buf(2048 * 2, 0);
            const auto q1 = pump.Drain(buf.data(), 2048);
            Check(q1.frames == std::min<uint64_t>(sfx_frames, 2048) && !q1.underrun,
                  "first startup buffer receives short SFX frames");
            for (size_t i = 0; i < q1.frames; ++i) {
                Check(buf[i * 2] == static_cast<int16_t>((i * 7 + 1) & 0x7fff) &&
                      buf[i * 2 + 1] == static_cast<int16_t>((i * 13 + 3) & 0x7fff),
                      "short SFX first buffer sample integrity");
            }
            const auto q2 = pump.Drain(buf.data(), 2048);
            if (sfx_frames <= 2048) {
                // Short SFX fits in 1 buffer: second startup Queue() must observe
                // drained (0 frames, no underrun, not an error).
                Check(q2.frames == 0 && q2.drained && !q2.underrun,
                      "short SFX <= 2048 frames cleanly reports drained on 2nd queue");
            } else {
                Check(q2.frames == sfx_frames - 2048 && q2.drained && !q2.underrun,
                      "SFX > 2048 frames fills second startup buffer and drains");
            }
        }
        // Empty 0-frame stream reports drained with 0 frames on first Drain().
        PatternStream empty(0);
        artc::PcmFeedBuffer pump(2048);
        Check(pump.Feed(empty) == 0 && pump.StreamEnded(), "empty stream ends cleanly");
        int16_t scratch[128];
        const auto res = pump.Drain(scratch, 64);
        Check(res.frames == 0 && res.drained && !res.underrun, "empty stream drains immediately");
    }

    // ---- PcmFeedBuffer: ended-tail race & zero cross-thread Ended() stress --
    {
        for (int iter = 0; iter < 300; ++iter) {
            const uint64_t total_frames = static_cast<uint64_t>(1 + ((iter * 37) % 3500));
            PatternStream src(total_frames, /*yield_at_end=*/true);
            artc::PcmFeedBuffer pump(512);  // small ring forces multiple producer/consumer handoffs
            std::atomic<bool> start{false};
            std::vector<int16_t> collected;
            collected.reserve(static_cast<size_t>(total_frames) * 2);

            std::thread producer([&] {
                src.BindProducerThread(std::this_thread::get_id());
                while (!start.load(std::memory_order_acquire)) {}
                while (!pump.StreamEnded()) {
                    if (pump.Feed(src) == 0) std::this_thread::yield();
                }
            });
            std::thread consumer([&] {
                start.store(true, std::memory_order_release);
                int16_t chunk[257 * 2];  // odd frame chunk size
                for (;;) {
                    const auto res = pump.Drain(chunk, 257);
                    collected.insert(collected.end(), chunk, chunk + res.frames * 2);
                    if (res.drained) break;
                    if (res.frames == 0) std::this_thread::yield();
                }
            });
            producer.join();
            consumer.join();

            Check(collected.size() == total_frames * 2,
                  "ended-tail race must never drop tail frames");
            for (uint64_t i = 0; i < total_frames; ++i) {
                Check(collected[i * 2] == static_cast<int16_t>((i * 7 + 1) & 0x7fff) &&
                      collected[i * 2 + 1] == static_cast<int16_t>((i * 13 + 3) & 0x7fff),
                      "ended-tail race sample integrity");
            }
        }
    }

    // ---- PcmFeedBuffer: underrun vs EOS distinction ------------------------
    {
        PatternStream src(600);
        artc::PcmFeedBuffer pump(1024);
        Check(pump.Feed(src, 200) == 200 && !pump.StreamEnded(), "partial prime");
        int16_t buf[512 * 2];
        const auto r1 = pump.Drain(buf, 512);
        Check(r1.frames == 200 && !r1.drained && r1.underrun,
              "short read before EOS reports underrun, not drained");
        Check(pump.Feed(src) == 400 && pump.StreamEnded(), "finish remaining stream");
        const auto r2 = pump.Drain(buf, 512);
        Check(r2.frames == 400 && r2.drained && !r2.underrun,
              "final drain delivers tail after underrun recovery");
    }

    std::cout << "Vorbis segment, pan, and lock-free ring regressions passed\n";
}
