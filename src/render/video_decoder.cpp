#include "render/video_decoder.h"
#include "log/logger.h"
#include <algorithm>
#include <cstring>
#include <limits>

#if defined(ARTC_HAS_FFMPEG)
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#include <mutex>
#endif

namespace artc {
#if defined(ARTC_HAS_FFMPEG)
namespace {
bool DecodeError(const char* operation,int code) {
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code,message,sizeof(message));
    Log(kLogError,std::string("video: ")+operation+": "+message+" ("+std::to_string(code)+")");
    return false;
}
struct Track {
    VideoDecoder::Bytes bytes;
    size_t offset = 0;
    AVFormatContext* format = nullptr;
    AVIOContext* io = nullptr;
    AVCodecContext* codec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    int stream = -1;
    bool draining = false, ended = false;
    ~Track() {
        av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&codec);
        avformat_close_input(&format);
        if(io) { av_freep(&io->buffer); av_freep(&io); }
    }
    static int Read(void* opaque, uint8_t* out, int size) {
        auto& t=*static_cast<Track*>(opaque);
        const size_t n=std::min(static_cast<size_t>(size),t.bytes->size()-t.offset);
        if(!n) return AVERROR_EOF;
        std::memcpy(out,t.bytes->data()+t.offset,n); t.offset+=n;
        return static_cast<int>(n);
    }
    static int64_t Seek(void* opaque, int64_t pos, int whence) {
        auto& t=*static_cast<Track*>(opaque);
        if(whence==AVSEEK_SIZE) return t.bytes->size();
        whence &= ~AVSEEK_FORCE;
        const int64_t base=whence==SEEK_SET ? 0 : whence==SEEK_CUR ? t.offset :
                           whence==SEEK_END ? t.bytes->size() : -1;
        if(base<0 || pos < -base || pos>static_cast<int64_t>(t.bytes->size())-base) return AVERROR(EINVAL);
        t.offset=static_cast<size_t>(base+pos); return t.offset;
    }
    bool Open(VideoDecoder::Bytes data, AVMediaType type) {
#if LIBAVFORMAT_VERSION_MAJOR < 58
        static std::once_flag init;
        std::call_once(init,[]{ av_register_all(); });
#endif
        bytes=std::move(data);
        if(!bytes || bytes->empty()) return false;
        auto* buffer=static_cast<uint8_t*>(av_malloc(32768));
        if(!buffer) return false;
        io=avio_alloc_context(buffer,32768,0,this,Read,nullptr,Seek);
        if(!io) { av_free(buffer); return false; }
        format=avformat_alloc_context(); if(!format) return false;
        format->pb=io; format->flags|=AVFMT_FLAG_CUSTOM_IO;
        AVDictionary* options=nullptr;
        // Do not restrict the demuxer set: Artemis titles ship their movies in
        // several containers (HENPRI uses ASF/WMV3 inside movie/*.dat), and a
        // whitelist silently rejected them. Custom AVIO + probing is enough.
        const int opened=avformat_open_input(&format,nullptr,nullptr,&options);
        av_dict_free(&options);
        if(opened<0) return DecodeError("open container",opened);
        const int info=avformat_find_stream_info(format,nullptr);
        if(info<0) return DecodeError("read stream info",info);
        stream=av_find_best_stream(format,type,-1,-1,nullptr,0);
        if(stream<0) return type==AVMEDIA_TYPE_AUDIO && stream==AVERROR_STREAM_NOT_FOUND ? false : DecodeError("find track",stream);
        auto* decoder=avcodec_find_decoder(format->streams[stream]->codecpar->codec_id);
        if(!decoder) return DecodeError("find codec",AVERROR_DECODER_NOT_FOUND);
        codec=avcodec_alloc_context3(decoder);
        if(!codec) return DecodeError("allocate codec",AVERROR(ENOMEM));
        const int parameters=avcodec_parameters_to_context(codec,format->streams[stream]->codecpar);
        if(parameters<0) return DecodeError("copy codec parameters",parameters);
        codec->thread_count=2;
        const int opened_codec=avcodec_open2(codec,decoder,nullptr);
        if(opened_codec<0) return DecodeError("open codec",opened_codec);
        Log(kLogInfo,std::string("video: decoded track ")+decoder->name+" bytes="+std::to_string(bytes->size()));
        frame=av_frame_alloc(); packet=av_packet_alloc();
        return frame && packet;
    }
    bool Next() {
        if(ended) return false;
        for(;;) {
            const int result=avcodec_receive_frame(codec,frame);
            if(result>=0) return true;
            if(result!=AVERROR(EAGAIN)) {
                ended=true;
                return result==AVERROR_EOF ? false : DecodeError("receive frame",result);
            }
            if(draining) { ended=true; return false; }
            int status;
            do {
                av_packet_unref(packet);
                status=av_read_frame(format,packet);
            } while(status>=0 && packet->stream_index!=stream);
            if(status<0) {
                if(status!=AVERROR_EOF) DecodeError("read packet",status);
                draining=true;
                if(avcodec_send_packet(codec,nullptr)<0) { ended=true; return false; }
            } else {
                const int sent=avcodec_send_packet(codec,packet);
                if(sent<0) { ended=true; return DecodeError("send packet",sent); }
            }
        }
    }
    bool Rewind() {
        const int64_t start=format->streams[stream]->start_time;
        if(av_seek_frame(format,stream,start==AV_NOPTS_VALUE ? 0 : start,AVSEEK_FLAG_BACKWARD)<0) return false;
        avcodec_flush_buffers(codec); av_packet_unref(packet); draining=ended=false;
        return true;
    }
    double Duration() const {
        return format && format->duration!=AV_NOPTS_VALUE ? format->duration/1000.0 : 0;
    }
    double Pts() const {
        const int64_t pts=frame->best_effort_timestamp;
        const double start=format->start_time==AV_NOPTS_VALUE ? 0 : format->start_time/1000.0;
        return pts==AV_NOPTS_VALUE ? -1 : pts*av_q2d(format->streams[stream]->time_base)*1000-start;
    }
};

class MovieAudio final : public PcmStream {
public:
    Track track;
    SwrContext* swr=nullptr;
    std::vector<int16_t> pcm;
    size_t pos=0;
    bool loop=false, ended=false, flushed=false;
    ~MovieAudio() override { swr_free(&swr); }
    bool Open(VideoDecoder::Bytes data, bool repeat) {
        loop=repeat;
        if(!track.Open(std::move(data),AVMEDIA_TYPE_AUDIO)) return false;
        if(track.codec->sample_rate<=0) return false;
#if LIBAVUTIL_VERSION_MAJOR >= 57
        AVChannelLayout stereo=AV_CHANNEL_LAYOUT_STEREO;
        if(swr_alloc_set_opts2(&swr,&stereo,AV_SAMPLE_FMT_S16,48000,&track.codec->ch_layout,
            track.codec->sample_fmt,track.codec->sample_rate,0,nullptr)<0) return false;
#else
        const int64_t layout=track.codec->channel_layout ? track.codec->channel_layout :
            av_get_default_channel_layout(track.codec->channels);
        swr=swr_alloc_set_opts(nullptr,AV_CH_LAYOUT_STEREO,AV_SAMPLE_FMT_S16,48000,
            layout,track.codec->sample_fmt,track.codec->sample_rate,0,nullptr);
#endif
        if(!swr || swr_init(swr)<0) return false;
        pcm.reserve(8192);
        return true;
    }
    size_t ReadStereo(int16_t* output, size_t frames) override {
        size_t written=0;
        bool rewound=false;
        while(written<frames && !ended) {
            if(pos<pcm.size()) {
                const size_t count=std::min(frames-written,(pcm.size()-pos)/2);
                std::copy_n(pcm.data()+pos,count*2,output+written*2);
                pos+=count*2; written+=count; rewound=false; continue;
            }
            const bool got=track.Next();
            if(!got && flushed) {
                if(!loop || rewound || !track.Rewind()) { ended=true; break; }
                swr_close(swr); if(swr_init(swr)<0) { ended=true; break; }
                rewound=true; flushed=false; continue;
            }
            const int samples=got ? track.frame->nb_samples : 0;
            const int capacity=static_cast<int>(av_rescale_rnd(swr_get_delay(swr,track.codec->sample_rate)+samples,
                48000,track.codec->sample_rate,AV_ROUND_UP))+32;
            if(capacity<=0) { pcm.clear(); pos=0; ended=true; break; }
            pcm.resize(static_cast<size_t>(capacity)*2); pos=0;
            uint8_t* destination=reinterpret_cast<uint8_t*>(pcm.data());
            const int count=swr_convert(swr,&destination,capacity,
                got ? const_cast<const uint8_t**>(track.frame->extended_data) : nullptr,samples);
            if(count<0) { pcm.clear(); pos=0; ended=true; break; }
            pcm.resize(static_cast<size_t>(count)*2);
            if(!got) flushed=true;
        }
        return written;
    }
    int SampleRate() const override { return 48000; }
    uint64_t FrameCount() const override { return static_cast<uint64_t>(std::max(0.0,track.Duration())*48); }
    bool Ended() const override { return ended && pos>=pcm.size(); }
};
} // namespace

struct VideoDecoder::Impl {
    Track video;
    Track mask;
    AVFrame* staged=nullptr;
    AVFrame* staged_mask=nullptr;
    SwsContext* sws=nullptr;
    SwsContext* mask_sws=nullptr;
    std::vector<uint8_t> mask_gray;
    double last_pts=0, frame_ms=40;
    double lookahead_pts=0, lookahead_dur=0;
    double staged_pts=0, staged_dur=0;
    bool has_mask=false, mask_eof=false;
    bool has_lookahead=false, has_staged=false;
    bool has_lookahead_mask=false, has_staged_mask=false;
    ~Impl() {
        av_frame_free(&staged); av_frame_free(&staged_mask);
        sws_freeContext(sws); sws_freeContext(mask_sws);
    }
    static bool HasDirectLumaPlane(int fmt) {
        switch (static_cast<AVPixelFormat>(fmt)) {
            case AV_PIX_FMT_YUV420P:
            case AV_PIX_FMT_YUVJ420P:
            case AV_PIX_FMT_YUV422P:
            case AV_PIX_FMT_YUVJ422P:
            case AV_PIX_FMT_YUV444P:
            case AV_PIX_FMT_YUVJ444P:
            case AV_PIX_FMT_GRAY8:
            case AV_PIX_FMT_NV12:
            case AV_PIX_FMT_NV21:
                return true;
            default:
                return false;
        }
    }
    bool ConvertFrame(const AVFrame* src, const AVFrame* mask_src,
                      double pts_ms, double dur_ms, VideoDecoder::Frame& out) {
        if(!src) return false;
        const int w=src->width,h=src->height;
        if(w<=0 || h<=0 || w>8192 || h>8192) {
            Log(kLogError,"video: invalid frame dimensions "+std::to_string(w)+"x"+std::to_string(h));
            return false;
        }
        sws=sws_getCachedContext(sws,w,h,static_cast<AVPixelFormat>(src->format),
            w,h,AV_PIX_FMT_RGBA,SWS_BILINEAR,nullptr,nullptr,nullptr);
        if(!sws) {
            Log(kLogError,"video: cannot convert pixel format "+std::to_string(src->format)+" to RGBA");
            return false;
        }
        out.width=w; out.height=h; out.rgba.resize(static_cast<size_t>(w)*h*4);
        uint8_t* pixels[4]={out.rgba.data(),nullptr,nullptr,nullptr}; int stride[4]={w*4,0,0,0};
        const int rows=sws_scale(sws,src->data,src->linesize,0,h,pixels,stride);
        if(rows<=0) return DecodeError("convert frame",rows);
        if(mask_src && mask_src->data[0]) {
            if(mask_src->width==w && mask_src->height==h && HasDirectLumaPlane(mask_src->format)) {
                // Copy raw Y-luma byte directly into alpha, matching HENPRI.exe
                // CTheora alpha-masked video compositing (0x14001666c..0x140016899).
                for(int y=0;y<h;++y) {
                    const uint8_t* y_row=mask_src->data[0]+y*mask_src->linesize[0];
                    uint8_t* dst_row=out.rgba.data()+static_cast<size_t>(y)*w*4;
                    for(int x=0;x<w;++x) dst_row[x*4+3]=y_row[x];
                }
            } else if(mask_src->width>0 && mask_src->height>0) {
                mask_sws=sws_getCachedContext(mask_sws,mask_src->width,mask_src->height,
                    static_cast<AVPixelFormat>(mask_src->format),
                    w,h,AV_PIX_FMT_GRAY8,SWS_BILINEAR,nullptr,nullptr,nullptr);
                if(mask_sws) {
                    mask_gray.resize(static_cast<size_t>(w)*h);
                    uint8_t* dst[4]={mask_gray.data(),nullptr,nullptr,nullptr}; int mstride[4]={w,0,0,0};
                    if(sws_scale(mask_sws,mask_src->data,mask_src->linesize,0,mask_src->height,dst,mstride)>0) {
                        for(size_t i=0;i<mask_gray.size();++i) out.rgba[i*4+3]=mask_gray[i];
                    }
                }
            }
        }
        out.pts_ms=pts_ms; out.duration_ms=dur_ms;
        return true;
    }
};
VideoDecoder::VideoDecoder() : impl_(new Impl) {}
VideoDecoder::~VideoDecoder() = default;
bool VideoDecoder::Open(Bytes bytes, Bytes mask_bytes) {
    impl_=std::make_unique<Impl>();
    if(!impl_->video.Open(std::move(bytes),AVMEDIA_TYPE_VIDEO)) return false;
    impl_->staged=av_frame_alloc();
    if(!impl_->staged) return false;
    if(mask_bytes && !mask_bytes->empty()) {
        if(impl_->mask.Open(std::move(mask_bytes),AVMEDIA_TYPE_VIDEO)) {
            impl_->staged_mask=av_frame_alloc();
            if(impl_->staged_mask) impl_->has_mask=true;
        } else {
            Log(kLogWarn,"video: ignoring unreadable alpha mask track");
        }
    }
    const auto rate=av_guess_frame_rate(impl_->video.format,impl_->video.format->streams[impl_->video.stream],nullptr);
    if(rate.num>0 && rate.den>0) impl_->frame_ms=1000.0*rate.den/rate.num;
    return true;
}
bool VideoDecoder::Advance(double& pts_ms, double& duration_ms) {
    auto& v=impl_->video;
    if(!v.Next()) {
        impl_->has_lookahead=false;
        impl_->has_lookahead_mask=false;
        return false;
    }
    if(impl_->has_mask && !impl_->mask_eof) {
        if(impl_->mask.Next()) {
            impl_->has_lookahead_mask=true;
        } else {
            impl_->mask_eof=true;
            impl_->has_lookahead_mask=false;
        }
    }
    const double pts=v.Pts();
    impl_->lookahead_pts=pts<0 ? impl_->last_pts : pts;
    impl_->lookahead_dur=impl_->frame_ms;
    impl_->last_pts=impl_->lookahead_pts+impl_->lookahead_dur;
    impl_->has_lookahead=true;
    pts_ms=impl_->lookahead_pts; duration_ms=impl_->lookahead_dur;
    return true;
}
bool VideoDecoder::StageLookahead() {
    if(!impl_->has_lookahead || !impl_->staged) return false;
    std::swap(impl_->video.frame,impl_->staged);
    impl_->staged_pts=impl_->lookahead_pts;
    impl_->staged_dur=impl_->lookahead_dur;
    impl_->has_staged=true;
    impl_->has_lookahead=false;
    if(impl_->has_lookahead_mask && impl_->staged_mask) {
        std::swap(impl_->mask.frame,impl_->staged_mask);
        impl_->has_staged_mask=true;
        impl_->has_lookahead_mask=false;
    }
    return true;
}
bool VideoDecoder::ConvertStaged(Frame& out) {
    if(!impl_->has_staged || !impl_->staged) return false;
    const AVFrame* mask_frame=impl_->has_staged_mask ? impl_->staged_mask : nullptr;
    return impl_->ConvertFrame(impl_->staged,mask_frame,impl_->staged_pts,impl_->staged_dur,out);
}
bool VideoDecoder::Next(Frame& out) {
    double pts=0,dur=0;
    if(!Advance(pts,dur)) return false;
    const AVFrame* mask_frame=impl_->has_lookahead_mask ? impl_->mask.frame : nullptr;
    return impl_->ConvertFrame(impl_->video.frame,mask_frame,pts,dur,out);
}
bool VideoDecoder::Rewind() {
    impl_->last_pts=0;
    impl_->has_lookahead=false;
    impl_->has_staged=false;
    impl_->has_lookahead_mask=false;
    impl_->has_staged_mask=false;
    impl_->mask_eof=false;
    if(impl_->staged) av_frame_unref(impl_->staged);
    if(impl_->staged_mask) av_frame_unref(impl_->staged_mask);
    if(impl_->has_mask && !impl_->mask.Rewind()) impl_->mask_eof=true;
    return impl_->video.Rewind();
}
double VideoDecoder::DurationMs() const { return impl_->video.Duration(); }
std::unique_ptr<PcmStream> VideoDecoder::OpenAudio(bool loop) const {
    auto audio=std::make_unique<MovieAudio>();
    return audio->Open(impl_->video.bytes,loop) ? std::move(audio) : nullptr;
}
#else
struct VideoDecoder::Impl {};
VideoDecoder::VideoDecoder() : impl_(new Impl) {}
VideoDecoder::~VideoDecoder() = default;
bool VideoDecoder::Open(Bytes, Bytes) { return false; }
bool VideoDecoder::Next(Frame&) { return false; }
bool VideoDecoder::Advance(double&, double&) { return false; }
bool VideoDecoder::StageLookahead() { return false; }
bool VideoDecoder::ConvertStaged(Frame&) { return false; }
bool VideoDecoder::Rewind() { return false; }
double VideoDecoder::DurationMs() const { return 0; }
std::unique_ptr<PcmStream> VideoDecoder::OpenAudio(bool) const { return {}; }
#endif
} // namespace artc
