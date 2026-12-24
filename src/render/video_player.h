#pragma once
#include "render/video_decoder.h"
#include <string>

namespace artc {
class Audio;
class Compositor;
class VideoPlayer {
public:
    VideoPlayer(Compositor& compositor, Audio& audio);
    ~VideoPlayer();
    bool Start(VideoDecoder::Bytes bytes, const std::string& layer, bool loop,
               bool fullscreen, int volume, double now_ms,
               VideoDecoder::Bytes mask_bytes = {});
    bool Start(VideoDecoder::Source source, const std::string& layer, bool loop,
               bool fullscreen, int volume, double now_ms,
               VideoDecoder::Source mask_source = {});
    void Update(double now_ms);
    void Stop();
    bool Active() const { return active_; }
    bool Fullscreen() const { return fullscreen_; }
private:
    bool StartOpened(const std::string& layer, bool loop, bool fullscreen,
                     int volume, double now_ms);
    bool PresentStaged();
    void ApplyFullscreenLayout(const std::string& id, int frame_w, int frame_h);
    Compositor& compositor_;
    Audio& audio_;
    VideoDecoder decoder_;
    VideoDecoder::Frame frame_;
    std::string layer_, audio_key_;
    double started_ms_=0, cycle_ms_=0, end_ms_=0, elapsed_ms_=0;
    double next_pts_ms_=0, next_duration_ms_=0;
    int presented_w_=0, presented_h_=0, presented_stage_w_=0, presented_stage_h_=0;
    bool active_=false, loop_=false, fullscreen_=false, next_valid_=false;
};
} // namespace artc
