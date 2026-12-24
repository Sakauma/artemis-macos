#include "render/video_player.h"
#include "render/compositor.h"
#include "audio/audio.h"
#include <algorithm>

namespace artc {
VideoPlayer::VideoPlayer(Compositor& compositor, Audio& audio) : compositor_(compositor),audio_(audio) {}
VideoPlayer::~VideoPlayer() { Stop(); }

bool VideoPlayer::Start(VideoDecoder::Bytes bytes, const std::string& layer, bool loop,
                        bool fullscreen, int volume, double now_ms,
                        VideoDecoder::Bytes mask_bytes) {
    Stop();
    if(!decoder_.Open(std::move(bytes),std::move(mask_bytes))) return false;
    return StartOpened(layer, loop, fullscreen, volume, now_ms);
}

bool VideoPlayer::Start(VideoDecoder::Source source, const std::string& layer, bool loop,
                        bool fullscreen, int volume, double now_ms,
                        VideoDecoder::Source mask_source) {
    Stop();
    if(!decoder_.Open(std::move(source),std::move(mask_source))) return false;
    return StartOpened(layer, loop, fullscreen, volume, now_ms);
}

bool VideoPlayer::StartOpened(const std::string& layer, bool loop, bool fullscreen,
                              int volume, double now_ms) {
    if(!decoder_.Advance(next_pts_ms_,next_duration_ms_)) return false;
    const double first_end=next_pts_ms_+next_duration_ms_;
    if(!decoder_.StageLookahead()) return false;
    VideoDecoder::Yuv420pFrameView yuv;
    const bool use_yuv=compositor_.SupportsYuvUpload() && decoder_.ExportStagedYuv420p(yuv);
    if(!use_yuv && !decoder_.ConvertStaged(frame_)) return false;
    layer_=layer; audio_key_="movie:"+layer;
    loop_=loop; fullscreen_=fullscreen; started_ms_=now_ms; cycle_ms_=elapsed_ms_=0;
    presented_w_=presented_h_=presented_stage_w_=presented_stage_h_=0;
    active_=true;
    end_ms_=std::max(decoder_.DurationMs(),first_end);
    if(fullscreen_) {
        const uint8_t black[]={0,0,0,255};
        compositor_.SetPixels(layer_+".0",black,1,1);
        compositor_.SetProps(layer_+".0",{{"w",std::to_string(compositor_.StageWidth())},
                                        {"h",std::to_string(compositor_.StageHeight())}});
    }
    const std::string id=fullscreen_ ? layer_+".1" : layer_;
    if(use_yuv && compositor_.SetYuvPixels(id,yuv)) {
        ApplyFullscreenLayout(id,yuv.width,yuv.height);
    } else {
        if(use_yuv && !decoder_.ConvertStaged(frame_)) {
            Stop();
            return false;
        }
        compositor_.SetPixels(id,frame_.rgba.data(),frame_.width,frame_.height);
        ApplyFullscreenLayout(id,frame_.width,frame_.height);
    }
    // Advance to the next frame's compressed lookahead (no RGBA conversion yet)
    // so Update() does not re-upload frame 0 on its first tick.
    next_valid_=decoder_.Advance(next_pts_ms_,next_duration_ms_);
    if(auto pcm=decoder_.OpenAudio(loop)) audio_.PlayStream(audio_key_,std::move(pcm),volume);
    return true;
}

void VideoPlayer::ApplyFullscreenLayout(const std::string& id, int frame_w, int frame_h) {
    if(!fullscreen_ || frame_w<=0 || frame_h<=0) return;
    const int stage_w=compositor_.StageWidth();
    const int stage_h=compositor_.StageHeight();
    if(frame_w!=presented_w_ || frame_h!=presented_h_ ||
       stage_w!=presented_stage_w_ || stage_h!=presented_stage_h_) {
        const float scale=std::min(float(stage_w)/frame_w,
                                   float(stage_h)/frame_h);
        const float w=frame_w*scale,h=frame_h*scale;
        compositor_.SetProps(id,{{"w",std::to_string(w)},{"h",std::to_string(h)},
            {"left",std::to_string((stage_w-w)/2)},
            {"top",std::to_string((stage_h-h)/2)}});
        presented_w_=frame_w; presented_h_=frame_h;
        presented_stage_w_=stage_w; presented_stage_h_=stage_h;
    }
}

bool VideoPlayer::PresentStaged() {
    const std::string id=fullscreen_ ? layer_+".1" : layer_;
    VideoDecoder::Yuv420pFrameView yuv;
    if(compositor_.SupportsYuvUpload() && decoder_.ExportStagedYuv420p(yuv) &&
       compositor_.SetYuvPixels(id,yuv)) {
        ApplyFullscreenLayout(id,yuv.width,yuv.height);
        return true;
    }
    if(!decoder_.ConvertStaged(frame_)) return false;
    compositor_.SetPixels(id,frame_.rgba.data(),frame_.width,frame_.height);
    ApplyFullscreenLayout(id,frame_.width,frame_.height);
    return true;
}

void VideoPlayer::Update(double now_ms) {
    if(!active_) return;
    // OHAudio/OpenSL/Apple report consumed frames, not PCM queued ahead. Silent
    // hosts and video-only clips use the same paused clock as script waits.
    const bool audio_playing=audio_.IsPlaying(audio_key_);
    const double audio_ms=audio_playing ? audio_.PlaybackMs(audio_key_) : -1;
    // Preserve the last audio position when the track drains or its clock
    // becomes unavailable. Some backends retain a stopped position forever;
    // the remaining video must continue on the engine's paused clock.
    const double elapsed=elapsed_ms_=std::max(elapsed_ms_,
        audio_ms>=0 ? audio_ms : now_ms-started_ms_);
    if(audio_ms>=0) started_ms_=now_ms-elapsed;
    bool have_target=false;
    int decoded=0;
    while(next_valid_ && next_pts_ms_+cycle_ms_<=elapsed && decoded++<8) {
        end_ms_=std::max(end_ms_,cycle_ms_+next_pts_ms_+next_duration_ms_);
        // Stage the due frame in O(1) without converting or uploading
        // intermediate skipped frames; only the final target frame is
        // exported/converted and uploaded to GPU after catch-up completes.
        if(decoder_.StageLookahead()) have_target=true;
        next_valid_=decoder_.Advance(next_pts_ms_,next_duration_ms_);
    }
    if(!next_valid_ && elapsed>=end_ms_) {
        if(loop_ && decoder_.Rewind() && decoder_.Advance(next_pts_ms_,next_duration_ms_)) {
            cycle_ms_=end_ms_;
            end_ms_=cycle_ms_+std::max(decoder_.DurationMs(),next_pts_ms_+next_duration_ms_);
            if(next_pts_ms_+cycle_ms_<=elapsed) {
                if(decoder_.StageLookahead()) have_target=true;
                next_valid_=decoder_.Advance(next_pts_ms_,next_duration_ms_);
            } else {
                have_target=false;
                next_valid_=true;
            }
        } else if(!audio_playing) {
            Stop();
            return;
        }
    }
    if(have_target) {
        PresentStaged();
    }
}

void VideoPlayer::Stop() {
    if(!active_) return;
    active_=false;
    audio_.Stop(audio_key_);
    compositor_.DeleteLayer(layer_);
}
} // namespace artc
