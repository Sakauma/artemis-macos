#include "audio/audio.h"
#include "audio/pcm_ring.h"
#include "pack/pack_manager.h"
#include "pack/sha1.h"
#include "render/compositor.h"
#include "render/video_decoder.h"
#include "render/video_player.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <vector>

static void Check(bool value, const char* message) {
    if(!value) { std::cerr<<message<<'\n'; std::exit(1); }
}

namespace {
class SilentMockAudio : public artc::Audio {
public:
    bool PlayStream(const std::string&, std::unique_ptr<artc::PcmStream>, int) override {
        return false;
    }
    bool IsPlaying(const std::string&) const override { return false; }
    double PlaybackMs(const std::string&) const override { return -1.0; }
};

void Put32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

struct PackEntrySpec {
    std::string name;
    std::vector<uint8_t> data;
};

std::vector<uint8_t> BuildSyntheticPf8(const std::vector<PackEntrySpec>& files) {
    std::vector<uint8_t> records;
    for (const auto& f : files) {
        Put32(records, static_cast<uint32_t>(f.name.size()));
        records.insert(records.end(), f.name.begin(), f.name.end());
        Put32(records, 0);
        Put32(records, 0);
        Put32(records, static_cast<uint32_t>(f.data.size()));
    }
    const uint32_t index_size = static_cast<uint32_t>(records.size() + 4);
    const uint32_t data_start = 7 + index_size;
    std::vector<uint8_t> data;
    size_t rpos = 0;
    for (const auto& f : files) {
        const uint32_t off = data_start + static_cast<uint32_t>(data.size());
        const size_t field = rpos + 4 + f.name.size() + 4;
        records[field + 0] = static_cast<uint8_t>(off & 0xFF);
        records[field + 1] = static_cast<uint8_t>((off >> 8) & 0xFF);
        records[field + 2] = static_cast<uint8_t>((off >> 16) & 0xFF);
        records[field + 3] = static_cast<uint8_t>((off >> 24) & 0xFF);
        data.insert(data.end(), f.data.begin(), f.data.end());
        rpos += 4 + f.name.size() + 12;
    }
    std::vector<uint8_t> hashed;
    Put32(hashed, static_cast<uint32_t>(files.size()));
    hashed.insert(hashed.end(), records.begin(), records.end());
    std::vector<uint8_t> key(20);
    artc::Sha1(hashed.data(), hashed.size(), key.data());
    size_t pos = 0;
    for (const auto& f : files) {
        for (size_t i = 0; i < f.data.size(); ++i) data[pos + i] ^= key[i % key.size()];
        pos += f.data.size();
    }
    std::vector<uint8_t> out = {'p', 'f', '8'};
    Put32(out, index_size);
    out.insert(out.end(), hashed.begin(), hashed.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

class CountingDataSource final : public artc::VideoDecoder::DataSource {
public:
    explicit CountingDataSource(artc::VideoDecoder::Source inner) : inner_(std::move(inner)) {}
    uint64_t Size() const override { return inner_->Size(); }
    int64_t ReadAt(uint64_t offset, uint8_t* dst, size_t len) const override {
        read_calls.fetch_add(1, std::memory_order_relaxed);
        size_t prev = max_read_len.load(std::memory_order_relaxed);
        while (len > prev && !max_read_len.compare_exchange_weak(prev, len)) {}
        return inner_->ReadAt(offset, dst, len);
    }
    mutable std::atomic<size_t> read_calls{0};
    mutable std::atomic<size_t> max_read_len{0};
private:
    artc::VideoDecoder::Source inner_;
};
} // namespace

int main(int argc,char** argv) {
    Check(argc>=2,"provide a synthetic movie");
    std::ifstream file(argv[1],std::ios::binary);
    auto bytes=std::make_shared<std::vector<uint8_t>>(std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>());
    artc::VideoDecoder video;
    Check(video.Open(bytes),"open movie from memory");
    artc::VideoDecoder::Frame frame;
    int frames=0; double last=-1;
    while(video.Next(frame)) {
        Check(frame.width==32 && frame.height==32 && frame.rgba.size()==4096,"decoded frame dimensions");
        Check(frame.pts_ms>=last,"presentation timestamps are ordered"); last=frame.pts_ms;
        Check(frame.rgba[0]>220 && frame.rgba[1]<30 && frame.rgba[2]<30 && frame.rgba[3]==255,
              "decoded red opaque frame pixels");
        ++frames;
    }
    Check(frames==5 && last>=399 && last<=401,"decode all frames including delayed codec output");
    Check(video.Rewind() && video.Next(frame) && std::abs(frame.pts_ms)<1,"rewind resets the video cursor");

    // Companion alpha mask video (*_m.ogv): raw Y-luma plane fills alpha channel.
    // Pure red in BT.601 YUV420P has luma Y ≈ 81 (far from 255), confirming the
    // mask's Y-luma plane replaces opaque alpha both in Next() and catch-up.
    {
        artc::VideoDecoder masked;
        Check(masked.Open(bytes, bytes), "open video with companion alpha mask");
        artc::VideoDecoder::Frame mf;
        Check(masked.Next(mf), "decode masked frame 0 via Next()");
        Check(mf.rgba[0] > 220 && mf.rgba[3] > 30 && mf.rgba[3] < 140,
              "alpha mask copies raw Y-luma plane into output alpha");
        Check(masked.Rewind(), "rewind masked video and mask track together");
        double pts = 0, dur = 0;
        Check(masked.Advance(pts, dur) && masked.StageLookahead(), "stage masked frame 0");
        Check(masked.Advance(pts, dur) && masked.StageLookahead(), "catch-up skips frame 0 RGBA");
        Check(masked.ConvertStaged(mf), "convert staged masked frame 1");
        Check(std::abs(mf.pts_ms - 100.0) < 2.0 && mf.rgba[3] > 30 && mf.rgba[3] < 140,
              "staged catch-up preserves synchronized alpha mask");
    }

    // VideoPlayer catch-up single-upload regression: skipping multiple frames
    // must upload only the final target frame (1 Compositor::SetPixels bump),
    // and Update() at t=0 must not redundantly re-upload frame 0.
    {
        artc::Compositor comp;
        comp.Init(64, 64);
        SilentMockAudio silent_audio;
        artc::VideoPlayer player(comp, silent_audio);

        // Pre-create layer so each SetPixels bumps Revision() by exactly 1.
        comp.SetProps("vid", {});
        const uint64_t rev_before_start = comp.Revision();
        Check(player.Start(bytes, "vid", false, false, 1000, 1000.0),
              "start non-fullscreen video player");
        const uint64_t rev_after_start = comp.Revision();
        Check(rev_after_start == rev_before_start + 1,
              "Start() uploads frame 0 exactly once");

        player.Update(1000.0);
        Check(comp.Revision() == rev_after_start,
              "Update() at t=0 does not re-upload frame 0");

        // Jump 350 ms forward across 3 due frames (pts 100, 200, 300 ms).
        player.Update(1350.0);
        Check(comp.Revision() == rev_after_start + 1,
              "multi-frame catch-up uploads only the final target frame once");
        Check(player.Active(), "movie stays active before end_ms");

        // Jump past end of 500 ms movie: stops cleanly without a wasted upload.
        player.Update(1600.0);
        Check(!player.Active(), "movie stops cleanly past end_ms");

        // Fullscreen catch-up also performs a single upload without re-issuing SetProps.
        Check(player.Start(bytes, "fs", false, true, 1000, 2000.0, bytes),
              "start fullscreen masked video player");
        const uint64_t rev_fs_start = comp.Revision();
        player.Update(2350.0);
        Check(comp.Revision() == rev_fs_start + 1,
              "fullscreen multi-frame catch-up performs a single upload");
        player.Stop();
    }

    auto audio=video.OpenAudio(false);
    Check(bool(audio) && audio->SampleRate()==48000,"decode movie audio as stereo PCM");
    int16_t pcm[1024]; size_t total=0; int peak=0;
    for(int n=0;n<200 && !audio->Ended();++n) {
        const size_t read=audio->ReadStereo(pcm,512); total+=read;
        for(size_t i=0;i<read*2;++i) peak=std::max(peak,std::abs(int(pcm[i])));
    }
    Check(audio->Ended() && total>=23000 && total<26000 && peak>1000,"audio drains its resampler and decoder tail");

    // Movie audio pumped off-RT via PcmFeedBuffer matches direct decode frame-for-frame.
    {
        auto stream_audio = video.OpenAudio(false);
        Check(bool(stream_audio), "open second movie audio cursor");
        artc::PcmFeedBuffer pump(4096);
        std::atomic<size_t> drained_frames{0};
        std::thread producer([&] {
            while (!pump.StreamEnded()) {
                if (pump.Feed(*stream_audio) == 0) std::this_thread::yield();
            }
        });
        std::thread consumer([&] {
            int16_t out[512 * 2];
            for (;;) {
                const auto res = pump.Drain(out, 512);
                drained_frames.fetch_add(res.frames, std::memory_order_relaxed);
                if (res.drained) break;
                if (res.frames == 0) std::this_thread::yield();
            }
        });
        producer.join();
        consumer.join();
        Check(drained_frames.load() == total,
              "movie audio streamed via lock-free PcmFeedBuffer loses zero frames");
    }

    auto loop=video.OpenAudio(true);
    size_t repeated=0;
    for(int n=0;n<110;++n) repeated+=loop->ReadStereo(pcm,512);
    Check(repeated==110*512 && !loop->Ended(),"loop audio keeps filling output across the end");
    auto broken=std::make_shared<std::vector<uint8_t>>(40,0);
    artc::VideoDecoder invalid;
    Check(!invalid.Open(broken),"reject malformed movie data");

    // ---- Streaming PackManager AVIO regression (PF8 encrypted + patch + loose + mask) ----
    {
        const auto dir = std::filesystem::temp_directory_path() / "artc_video_stream_test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir / "movie");
        auto write_bin = [](const std::filesystem::path& p, const std::vector<uint8_t>& data) {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        };
        const std::vector<uint8_t> junk(64, 0xAB);
        // Base PF8 has real movie + companion mask + corrupted override targets.
        write_bin(dir / "root.pfs",
                  BuildSyntheticPf8({{"movie\\op.mp4", *bytes},
                                     {"movie\\op_m.mp4", *bytes},
                                     {"movie\\patched.mp4", junk},
                                     {"movie\\loose.mp4", junk}}));
        // Patch .010 fixes patched.mp4; loose.mp4 still broken in patch.
        write_bin(dir / "root.pfs.010",
                  BuildSyntheticPf8({{"movie\\patched.mp4", *bytes},
                                     {"movie\\loose.mp4", junk}}));
        // Loose file on disk overrides both packs for loose.mp4.
        write_bin(dir / "movie" / "loose.mp4", *bytes);

        artc::PackManager packs;
        Check(packs.OpenChain((dir / "root.pfs").string(), {}),
              "open PF8 pack chain for streaming video");

        // Reference masked frames from memory overload.
        artc::VideoDecoder ref_masked;
        Check(ref_masked.Open(bytes, bytes), "reference memory masked decode");
        std::vector<artc::VideoDecoder::Frame> ref_frames;
        for (artc::VideoDecoder::Frame f; ref_masked.Next(f);) ref_frames.push_back(f);
        Check(ref_frames.size() == 5, "reference memory masked decoded 5 frames");

        // Streamed PF8 encrypted movie + companion mask must match memory decode bit-for-bit.
        auto pf8_src = artc::OpenPackVideoSource(packs, "movie/op.mp4");
        auto pf8_mask = artc::OpenPackVideoSource(packs, "movie/op_m.mp4");
        Check(pf8_src && pf8_mask, "open PF8 streaming video + mask sources");
        auto counted_src = std::make_shared<CountingDataSource>(pf8_src);
        artc::VideoDecoder streamed;
        Check(streamed.Open(counted_src, pf8_mask), "open VideoDecoder from PF8 stream + mask");
        Check(counted_src->read_calls.load() > 0 && counted_src->max_read_len.load() <= 65536,
              "streaming AVIO reads bounded chunks without whole-file allocation");

        // Decode audio concurrently with video frames off the same PF8 stream.
        auto streamed_audio = streamed.OpenAudio(false);
        Check(bool(streamed_audio), "open concurrent streaming audio cursor on PF8");
        std::atomic<size_t> streamed_audio_frames{0};
        std::thread audio_worker([&] {
            int16_t buf[1024];
            size_t sum = 0;
            for (int n = 0; n < 200 && !streamed_audio->Ended(); ++n) {
                sum += streamed_audio->ReadStereo(buf, 512);
            }
            streamed_audio_frames.store(sum, std::memory_order_relaxed);
        });

        size_t idx = 0;
        for (artc::VideoDecoder::Frame sf; streamed.Next(sf); ++idx) {
            Check(idx < ref_frames.size(), "streamed frame count does not exceed reference");
            Check(sf.width == ref_frames[idx].width && sf.height == ref_frames[idx].height &&
                      sf.rgba == ref_frames[idx].rgba,
                  "streamed PF8 masked frame matches in-memory RGBA bit-for-bit");
        }
        audio_worker.join();
        Check(idx == ref_frames.size(), "streamed PF8 decoded all 5 frames");
        Check(streamed_audio_frames.load() == total,
              "concurrent streamed PF8 audio matches reference PCM frame count");
        Check(streamed.Rewind(), "streamed PF8 rewind succeeds");
        artc::VideoDecoder::Frame rw;
        Check(streamed.Next(rw) && rw.rgba == ref_frames[0].rgba,
              "streamed PF8 frame 0 after rewind matches reference bit-for-bit");

        // Verify patch pack override and loose file override both stream cleanly.
        artc::VideoDecoder from_patch, from_loose;
        Check(from_patch.Open(artc::OpenPackVideoSource(packs, "movie/patched.mp4")),
              "streaming video honors PF8 patch override");
        Check(from_loose.Open(artc::OpenPackVideoSource(packs, "movie/loose.mp4")),
              "streaming video honors loose file override");
        artc::VideoDecoder::Frame pf, lf;
        Check(from_patch.Next(pf) && from_loose.Next(lf) && pf.rgba == lf.rgba,
              "patch-overridden and loose-overridden streamed frames match");

        // VideoPlayer streaming Start(Source, ..., mask_source) + catch-up + loop.
        artc::Compositor comp;
        comp.Init(64, 64);
        SilentMockAudio silent_audio;
        artc::VideoPlayer player(comp, silent_audio);
        Check(player.Start(pf8_src, "streamed_vid", true, false, 1000, 1000.0, pf8_mask),
              "VideoPlayer starts from streaming PF8 source + mask");
        player.Update(1350.0);
        Check(player.Active(), "looping streaming VideoPlayer remains active during catch-up");
        player.Update(1650.0);
        Check(player.Active(), "looping streaming VideoPlayer rewinds across end_ms");
        player.Stop();
        Check(!player.Active(), "streaming VideoPlayer stops cleanly");

        std::filesystem::remove_all(dir);
    }

    // ---- Non-16-multiple odd-width masked video (NEON + scalar tail verification) ----
    if (argc >= 3) {
        std::ifstream odd_file(argv[2], std::ios::binary);
        auto odd_bytes = std::make_shared<std::vector<uint8_t>>(
            std::istreambuf_iterator<char>(odd_file), std::istreambuf_iterator<char>());
        artc::VideoDecoder odd_plain, odd_masked;
        Check(odd_plain.Open(odd_bytes), "open odd-width synthetic video");
        Check(odd_masked.Open(odd_bytes, odd_bytes), "open odd-width video with self alpha mask");
        artc::VideoDecoder::Frame fp, fm;
        Check(odd_plain.Next(fp) && odd_masked.Next(fm), "decode odd-width frames");
        Check(fp.width == 26 && fp.height == 18 && fm.width == 26 && fm.height == 18,
              "odd-width frame dimensions 26x18 (16 + 4 + 4 + 2 tail)");
        bool rgb_same = true;
        bool alpha_varied = false;
        uint8_t first_a = fm.rgba[3];
        for (size_t px = 0; px < static_cast<size_t>(fp.width * fp.height); ++px) {
            if (fp.rgba[px * 4 + 0] != fm.rgba[px * 4 + 0] ||
                fp.rgba[px * 4 + 1] != fm.rgba[px * 4 + 1] ||
                fp.rgba[px * 4 + 2] != fm.rgba[px * 4 + 2]) {
                rgb_same = false;
            }
            if (fm.rgba[px * 4 + 3] != first_a) alpha_varied = true;
        }
        Check(rgb_same, "fast alpha plane copy preserves RGB channels identically on odd widths");
        Check(alpha_varied, "fast alpha plane copy populates per-pixel luma alpha on test pattern");
        // Verify trailing tail columns (x=24, x=25) received non-255 luma rather than stale alpha.
        bool tail_written = false;
        for (int y = 0; y < fm.height; ++y) {
            const size_t idx24 = (static_cast<size_t>(y) * 26 + 24) * 4 + 3;
            const size_t idx25 = (static_cast<size_t>(y) * 26 + 25) * 4 + 3;
            if (fm.rgba[idx24] != 255 || fm.rgba[idx25] != 255) tail_written = true;
        }
        Check(tail_written, "odd-width trailing tail pixels receive mask luma alpha");
    }

    std::cout<<"video and synchronized PCM decoder regressions passed\n";
}
