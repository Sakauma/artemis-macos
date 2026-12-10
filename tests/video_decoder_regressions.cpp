#include "audio/audio.h"
#include "audio/pcm_ring.h"
#include "render/compositor.h"
#include "render/video_decoder.h"
#include "render/video_player.h"
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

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
} // namespace

int main(int argc,char** argv) {
    Check(argc==2,"provide a synthetic movie");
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
    std::cout<<"video and synchronized PCM decoder regressions passed\n";
}
