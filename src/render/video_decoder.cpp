#include "render/video_decoder.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>

#if defined(ARTC_HAS_FFMPEG)
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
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
namespace {

class BytesDataSource final : public VideoDecoder::DataSource {
public:
    explicit BytesDataSource(VideoDecoder::Bytes bytes) : bytes_(std::move(bytes)) {}
    uint64_t Size() const override { return bytes_ ? bytes_->size() : 0; }
    int64_t ReadAt(uint64_t offset, uint8_t* dst, size_t len) const override {
        if (len == 0) return 0;
        if (!dst) return -1;
        if (!bytes_ || offset >= bytes_->size()) return 0;
        const size_t avail = bytes_->size() - static_cast<size_t>(offset);
        const size_t n = std::min(len, avail);
        std::memcpy(dst, bytes_->data() + static_cast<size_t>(offset), n);
        return static_cast<int64_t>(n);
    }
private:
    VideoDecoder::Bytes bytes_;
};

class PackStreamDataSource final : public VideoDecoder::DataSource {
public:
    explicit PackStreamDataSource(std::shared_ptr<PackManager::Stream> stream)
        : stream_(std::move(stream)) {}
    uint64_t Size() const override { return stream_ ? stream_->Size() : 0; }
    int64_t ReadAt(uint64_t offset, uint8_t* dst, size_t len) const override {
        return stream_ ? stream_->ReadAt(offset, dst, len) : -1;
    }
private:
    std::shared_ptr<PackManager::Stream> stream_;
};

} // namespace

VideoDecoder::Source OpenPackVideoSource(const PackManager& packs,
                                         const std::string& name) {
    auto stream = packs.OpenStream(name);
    if (!stream || stream->Size() == 0) return {};
    return std::make_shared<PackStreamDataSource>(std::move(stream));
}

#if defined(ARTC_HAS_FFMPEG)
namespace {

constexpr int kAvioBufferSize = 65536;

bool DecodeError(const char* operation, int code) {
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, message, sizeof(message));
    Log(kLogError, std::string("video: ") + operation + ": " + message + " (" +
                       std::to_string(code) + ")");
    return false;
}

inline void CopyAlphaSpan(uint8_t* __restrict dst_rgba,
                          const uint8_t* __restrict src_alpha,
                          size_t pixels) {
    size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    for (; i + 16 <= pixels; i += 16) {
        uint8x16x4_t px = vld4q_u8(dst_rgba + i * 4);
        px.val[3] = vld1q_u8(src_alpha + i);
        vst4q_u8(dst_rgba + i * 4, px);
    }
#endif
    for (; i + 4 <= pixels; i += 4) {
        uint8_t* d = dst_rgba + i * 4;
        d[3] = src_alpha[i];
        d[7] = src_alpha[i + 1];
        d[11] = src_alpha[i + 2];
        d[15] = src_alpha[i + 3];
    }
    for (; i < pixels; ++i) {
        dst_rgba[i * 4 + 3] = src_alpha[i];
    }
}

void CopyAlphaPlane(uint8_t* dst_rgba, const uint8_t* src_alpha,
                    int width, int height, int src_stride) {
    if (width <= 0 || height <= 0) return;
    if (src_stride == width) {
        // Contiguous fast path: single flat pass without per-row address setup.
        CopyAlphaSpan(dst_rgba, src_alpha,
                      static_cast<size_t>(width) * static_cast<size_t>(height));
        return;
    }
    const size_t row_rgba_bytes = static_cast<size_t>(width) * 4u;
    const ptrdiff_t stride = static_cast<ptrdiff_t>(src_stride);
    for (int y = 0; y < height; ++y) {
        CopyAlphaSpan(dst_rgba + static_cast<size_t>(y) * row_rgba_bytes,
                      src_alpha + static_cast<ptrdiff_t>(y) * stride,
                      static_cast<size_t>(width));
    }
}

struct Track {
    VideoDecoder::Source source;
    uint64_t size = 0;
    uint64_t offset = 0;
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
        if (io) {
            av_freep(&io->buffer);
            avio_context_free(&io);
        }
    }
    static int Read(void* opaque, uint8_t* out, int size) {
        auto& t = *static_cast<Track*>(opaque);
        if (size <= 0) return 0;
        if (t.offset >= t.size) return AVERROR_EOF;
        const int64_t n = t.source->ReadAt(t.offset, out, static_cast<size_t>(size));
        if (n < 0 || n > static_cast<int64_t>(size)) return AVERROR(EIO);
        if (n == 0) return AVERROR_EOF;
        t.offset += static_cast<uint64_t>(n);
        return static_cast<int>(n);
    }
    static int64_t Seek(void* opaque, int64_t pos, int whence) {
        auto& t = *static_cast<Track*>(opaque);
        if ((whence & AVSEEK_SIZE) != 0) {
            return t.size <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                       ? static_cast<int64_t>(t.size)
                       : AVERROR(EINVAL);
        }
        whence &= ~AVSEEK_FORCE;
        int64_t base = -1;
        if (whence == SEEK_SET) base = 0;
        else if (whence == SEEK_CUR) base = static_cast<int64_t>(t.offset);
        else if (whence == SEEK_END) base = static_cast<int64_t>(t.size);
        if (base < 0 || pos < -base ||
            pos > static_cast<int64_t>(t.size) - base) return AVERROR(EINVAL);
        t.offset = static_cast<uint64_t>(base + pos);
        return static_cast<int64_t>(t.offset);
    }
    bool Open(VideoDecoder::Source data, AVMediaType type) {
#if LIBAVFORMAT_VERSION_MAJOR < 58
        static std::once_flag init;
        std::call_once(init, [] { av_register_all(); });
#endif
        source = std::move(data);
        size = source ? source->Size() : 0;
        offset = 0;
        if (!source || size == 0 ||
            size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            return false;
        auto* buffer = static_cast<uint8_t*>(av_malloc(kAvioBufferSize));
        if (!buffer) return false;
        io = avio_alloc_context(buffer, kAvioBufferSize, 0, this, Read, nullptr, Seek);
        if (!io) { av_free(buffer); return false; }
        format = avformat_alloc_context();
        if (!format) return false;
        format->pb = io;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        AVDictionary* options = nullptr;
        // Do not restrict the demuxer set: Artemis titles ship their movies in
        // several containers (HENPRI uses ASF/WMV3 inside movie/*.dat), and a
        // whitelist silently rejected them. Custom AVIO + probing is enough.
        const int opened = avformat_open_input(&format, nullptr, nullptr, &options);
        av_dict_free(&options);
        if (opened < 0) return DecodeError("open container", opened);
        const int info = avformat_find_stream_info(format, nullptr);
        if (info < 0) return DecodeError("read stream info", info);
        stream = av_find_best_stream(format, type, -1, -1, nullptr, 0);
        if (stream < 0) {
            return type == AVMEDIA_TYPE_AUDIO && stream == AVERROR_STREAM_NOT_FOUND
                       ? false
                       : DecodeError("find track", stream);
        }
        auto* decoder = avcodec_find_decoder(format->streams[stream]->codecpar->codec_id);
        if (!decoder) return DecodeError("find codec", AVERROR_DECODER_NOT_FOUND);
        codec = avcodec_alloc_context3(decoder);
        if (!codec) return DecodeError("allocate codec", AVERROR(ENOMEM));
        const int parameters =
            avcodec_parameters_to_context(codec, format->streams[stream]->codecpar);
        if (parameters < 0) return DecodeError("copy codec parameters", parameters);
        codec->thread_count = 2;
        const int opened_codec = avcodec_open2(codec, decoder, nullptr);
        if (opened_codec < 0) return DecodeError("open codec", opened_codec);
        Log(kLogInfo, std::string("video: decoded track ") + decoder->name +
                          " bytes=" + std::to_string(size));
        frame = av_frame_alloc();
        packet = av_packet_alloc();
        return frame && packet;
    }
    bool Next() {
        if (ended) return false;
        for (;;) {
            const int result = avcodec_receive_frame(codec, frame);
            if (result >= 0) return true;
            if (result != AVERROR(EAGAIN)) {
                ended = true;
                return result == AVERROR_EOF ? false : DecodeError("receive frame", result);
            }
            if (draining) { ended = true; return false; }
            int status;
            do {
                av_packet_unref(packet);
                status = av_read_frame(format, packet);
            } while (status >= 0 && packet->stream_index != stream);
            if (status < 0) {
                if (status != AVERROR_EOF) DecodeError("read packet", status);
                draining = true;
                if (avcodec_send_packet(codec, nullptr) < 0) { ended = true; return false; }
            } else {
                const int sent = avcodec_send_packet(codec, packet);
                if (sent < 0) { ended = true; return DecodeError("send packet", sent); }
            }
        }
    }
    bool Rewind() {
        const int64_t start = format->streams[stream]->start_time;
        if (av_seek_frame(format, stream, start == AV_NOPTS_VALUE ? 0 : start,
                          AVSEEK_FLAG_BACKWARD) < 0)
            return false;
        avcodec_flush_buffers(codec);
        av_packet_unref(packet);
        draining = ended = false;
        return true;
    }
    double Duration() const {
        return format && format->duration != AV_NOPTS_VALUE ? format->duration / 1000.0 : 0;
    }
    double Pts() const {
        const int64_t pts = frame->best_effort_timestamp;
        const double start =
            format->start_time == AV_NOPTS_VALUE ? 0 : format->start_time / 1000.0;
        return pts == AV_NOPTS_VALUE
                   ? -1
                   : pts * av_q2d(format->streams[stream]->time_base) * 1000 - start;
    }
};

class MovieAudio final : public PcmStream {
public:
    Track track;
    SwrContext* swr = nullptr;
    std::vector<int16_t> pcm;
    size_t pos = 0;
    bool loop = false, ended = false, flushed = false;
    ~MovieAudio() override { swr_free(&swr); }
    bool Open(VideoDecoder::Source data, bool repeat) {
        loop = repeat;
        if (!track.Open(std::move(data), AVMEDIA_TYPE_AUDIO)) return false;
        if (track.codec->sample_rate <= 0) return false;
#if LIBAVUTIL_VERSION_MAJOR >= 57
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, 48000,
                                &track.codec->ch_layout, track.codec->sample_fmt,
                                track.codec->sample_rate, 0, nullptr) < 0)
            return false;
#else
        const int64_t layout =
            track.codec->channel_layout
                ? track.codec->channel_layout
                : av_get_default_channel_layout(track.codec->channels);
        swr = swr_alloc_set_opts(nullptr, AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, 48000,
                                 layout, track.codec->sample_fmt,
                                 track.codec->sample_rate, 0, nullptr);
#endif
        if (!swr || swr_init(swr) < 0) return false;
        pcm.reserve(8192);
        return true;
    }
    size_t ReadStereo(int16_t* output, size_t frames) override {
        size_t written = 0;
        bool rewound = false;
        while (written < frames && !ended) {
            if (pos < pcm.size()) {
                const size_t count = std::min(frames - written, (pcm.size() - pos) / 2);
                std::copy_n(pcm.data() + pos, count * 2, output + written * 2);
                pos += count * 2;
                written += count;
                rewound = false;
                continue;
            }
            const bool got = track.Next();
            if (!got && flushed) {
                if (!loop || rewound || !track.Rewind()) { ended = true; break; }
                swr_close(swr);
                if (swr_init(swr) < 0) { ended = true; break; }
                rewound = true;
                flushed = false;
                continue;
            }
            const int samples = got ? track.frame->nb_samples : 0;
            const int capacity = static_cast<int>(av_rescale_rnd(
                                     swr_get_delay(swr, track.codec->sample_rate) + samples,
                                     48000, track.codec->sample_rate, AV_ROUND_UP)) + 32;
            if (capacity <= 0) { pcm.clear(); pos = 0; ended = true; break; }
            pcm.resize(static_cast<size_t>(capacity) * 2);
            pos = 0;
            uint8_t* destination = reinterpret_cast<uint8_t*>(pcm.data());
            const int count = swr_convert(
                swr, &destination, capacity,
                got ? const_cast<const uint8_t**>(track.frame->extended_data) : nullptr,
                samples);
            if (count < 0) { pcm.clear(); pos = 0; ended = true; break; }
            pcm.resize(static_cast<size_t>(count) * 2);
            if (!got) flushed = true;
        }
        return written;
    }
    int SampleRate() const override { return 48000; }
    uint64_t FrameCount() const override {
        return static_cast<uint64_t>(std::max(0.0, track.Duration()) * 48);
    }
    bool Ended() const override { return ended && pos >= pcm.size(); }
};
} // namespace

struct VideoDecoder::Impl {
    Track video;
    Track mask;
    AVFrame* staged = nullptr;
    AVFrame* staged_mask = nullptr;
    SwsContext* sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = -1;
    int sws_cs = -1, sws_range = -1;
    SwsContext* mask_sws = nullptr;
    int mask_sws_src_w = 0, mask_sws_src_h = 0, mask_sws_src_fmt = -1;
    int mask_sws_dst_w = 0, mask_sws_dst_h = 0;
    std::vector<uint8_t> mask_gray;
    double last_pts = 0, frame_ms = 40;
    double lookahead_pts = 0, lookahead_dur = 0;
    double staged_pts = 0, staged_dur = 0;
    bool has_mask = false, mask_eof = false;
    bool has_lookahead = false, has_staged = false;
    bool has_lookahead_mask = false, has_staged_mask = false;
    ~Impl() {
        av_frame_free(&staged);
        av_frame_free(&staged_mask);
        sws_freeContext(sws);
        sws_freeContext(mask_sws);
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
    static VideoDecoder::YuvColorSpace DetectColorSpace(const AVFrame* frame,
                                                        const AVCodecContext* codec) {
        AVColorSpace cs = frame ? frame->colorspace : AVCOL_SPC_UNSPECIFIED;
        if (cs == AVCOL_SPC_UNSPECIFIED && codec) cs = codec->colorspace;
        if (cs == AVCOL_SPC_BT709) return VideoDecoder::YuvColorSpace::Bt709;
        return VideoDecoder::YuvColorSpace::Bt601;
    }
    static VideoDecoder::YuvColorRange DetectColorRange(const AVFrame* frame,
                                                        const AVCodecContext* codec) {
        if (!frame) return VideoDecoder::YuvColorRange::Limited;
        if (frame->format == AV_PIX_FMT_YUVJ420P ||
            frame->format == AV_PIX_FMT_YUVJ422P ||
            frame->format == AV_PIX_FMT_YUVJ444P ||
            frame->color_range == AVCOL_RANGE_JPEG) {
            return VideoDecoder::YuvColorRange::Full;
        }
        if (frame->color_range == AVCOL_RANGE_UNSPECIFIED && codec &&
            codec->color_range == AVCOL_RANGE_JPEG) {
            return VideoDecoder::YuvColorRange::Full;
        }
        return VideoDecoder::YuvColorRange::Limited;
    }
    bool ConvertFrame(const AVFrame* src, const AVFrame* mask_src,
                      double pts_ms, double dur_ms, VideoDecoder::Frame& out) {
        if (!src) return false;
        const int w = src->width, h = src->height;
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
            Log(kLogError, "video: invalid frame dimensions " + std::to_string(w) + "x" +
                               std::to_string(h));
            return false;
        }
        const int cs = static_cast<int>(DetectColorSpace(src, video.codec));
        const int range = static_cast<int>(DetectColorRange(src, video.codec));
        if (!sws || sws_w != w || sws_h != h || sws_fmt != src->format ||
            sws_cs != cs || sws_range != range) {
            sws = sws_getCachedContext(sws, w, h, static_cast<AVPixelFormat>(src->format),
                                       w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR,
                                       nullptr, nullptr, nullptr);
            if (!sws) {
                Log(kLogError, "video: cannot convert pixel format " +
                                   std::to_string(src->format) + " to RGBA");
                return false;
            }
            const bool need_cs_override =
                (src->format == AV_PIX_FMT_YUV420P &&
                 (cs == static_cast<int>(VideoDecoder::YuvColorSpace::Bt709) ||
                  range == static_cast<int>(VideoDecoder::YuvColorRange::Full))) ||
                (src->format == AV_PIX_FMT_YUVJ420P &&
                 (cs == static_cast<int>(VideoDecoder::YuvColorSpace::Bt709) ||
                  range == static_cast<int>(VideoDecoder::YuvColorRange::Limited)));
            if (need_cs_override) {
                int* inv_tbl = nullptr;
                int* tbl = nullptr;
                int old_src_range = 0, old_dst_range = 0;
                int brightness = 0, contrast = 1 << 16, saturation = 1 << 16;
                if (sws_getColorspaceDetails(sws, &inv_tbl, &old_src_range, &tbl,
                                             &old_dst_range, &brightness, &contrast,
                                             &saturation) >= 0) {
                    const int* src_coeffs = sws_getCoefficients(
                        cs == static_cast<int>(VideoDecoder::YuvColorSpace::Bt709)
                            ? SWS_CS_ITU709
                            : SWS_CS_ITU601);
                    const int src_range =
                        (range == static_cast<int>(VideoDecoder::YuvColorRange::Full)) ? 1 : 0;
                    sws_setColorspaceDetails(sws, src_coeffs, src_range, tbl, old_dst_range,
                                             brightness, contrast, saturation);
                }
            }
            sws_w = w;
            sws_h = h;
            sws_fmt = src->format;
            sws_cs = cs;
            sws_range = range;
        }
        const size_t needed_rgba = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        out.width = w;
        out.height = h;
        if (out.rgba.size() != needed_rgba) out.rgba.resize(needed_rgba);
        uint8_t* pixels[4] = {out.rgba.data(), nullptr, nullptr, nullptr};
        int stride[4] = {w * 4, 0, 0, 0};
        const int rows = sws_scale(sws, src->data, src->linesize, 0, h, pixels, stride);
        if (rows <= 0) return DecodeError("convert frame", rows);
        if (mask_src && mask_src->data[0]) {
            if (mask_src->width == w && mask_src->height == h &&
                HasDirectLumaPlane(mask_src->format)) {
                // Copy raw Y-luma byte directly into alpha, matching HENPRI.exe
                // CTheora alpha-masked video compositing (0x14001666c..0x140016899).
                CopyAlphaPlane(out.rgba.data(), mask_src->data[0], w, h,
                               mask_src->linesize[0]);
            } else if (mask_src->width > 0 && mask_src->height > 0) {
                if (!mask_sws || mask_sws_src_w != mask_src->width ||
                    mask_sws_src_h != mask_src->height ||
                    mask_sws_src_fmt != mask_src->format ||
                    mask_sws_dst_w != w || mask_sws_dst_h != h) {
                    mask_sws = sws_getCachedContext(
                        mask_sws, mask_src->width, mask_src->height,
                        static_cast<AVPixelFormat>(mask_src->format),
                        w, h, AV_PIX_FMT_GRAY8, SWS_BILINEAR,
                        nullptr, nullptr, nullptr);
                    mask_sws_src_w = mask_src->width;
                    mask_sws_src_h = mask_src->height;
                    mask_sws_src_fmt = mask_src->format;
                    mask_sws_dst_w = w;
                    mask_sws_dst_h = h;
                }
                if (mask_sws) {
                    const size_t needed_gray =
                        static_cast<size_t>(w) * static_cast<size_t>(h);
                    if (mask_gray.size() != needed_gray) mask_gray.resize(needed_gray);
                    uint8_t* dst[4] = {mask_gray.data(), nullptr, nullptr, nullptr};
                    int mstride[4] = {w, 0, 0, 0};
                    if (sws_scale(mask_sws, mask_src->data, mask_src->linesize,
                                  0, mask_src->height, dst, mstride) > 0) {
                        CopyAlphaPlane(out.rgba.data(), mask_gray.data(), w, h, w);
                    }
                }
            }
        }
        out.pts_ms = pts_ms;
        out.duration_ms = dur_ms;
        return true;
    }
};

VideoDecoder::VideoDecoder() : impl_(new Impl) {}
VideoDecoder::~VideoDecoder() = default;

bool VideoDecoder::Open(Bytes bytes, Bytes mask_bytes) {
    Source src = (bytes && !bytes->empty())
                     ? std::make_shared<BytesDataSource>(std::move(bytes))
                     : Source{};
    Source mask_src = (mask_bytes && !mask_bytes->empty())
                          ? std::make_shared<BytesDataSource>(std::move(mask_bytes))
                          : Source{};
    return Open(std::move(src), std::move(mask_src));
}

bool VideoDecoder::Open(Source source, Source mask_source) {
    impl_ = std::make_unique<Impl>();
    if (!impl_->video.Open(std::move(source), AVMEDIA_TYPE_VIDEO)) return false;
    impl_->staged = av_frame_alloc();
    if (!impl_->staged) return false;
    if (mask_source && mask_source->Size() > 0) {
        if (impl_->mask.Open(std::move(mask_source), AVMEDIA_TYPE_VIDEO)) {
            impl_->staged_mask = av_frame_alloc();
            if (impl_->staged_mask) impl_->has_mask = true;
        } else {
            Log(kLogWarn, "video: ignoring unreadable alpha mask track");
        }
    }
    const auto rate = av_guess_frame_rate(
        impl_->video.format, impl_->video.format->streams[impl_->video.stream], nullptr);
    if (rate.num > 0 && rate.den > 0) impl_->frame_ms = 1000.0 * rate.den / rate.num;
    return true;
}

bool VideoDecoder::Advance(double& pts_ms, double& duration_ms) {
    auto& v = impl_->video;
    if (!v.Next()) {
        impl_->has_lookahead = false;
        impl_->has_lookahead_mask = false;
        return false;
    }
    if (impl_->has_mask && !impl_->mask_eof) {
        if (impl_->mask.Next()) {
            impl_->has_lookahead_mask = true;
        } else {
            impl_->mask_eof = true;
            impl_->has_lookahead_mask = false;
        }
    }
    const double pts = v.Pts();
    impl_->lookahead_pts = pts < 0 ? impl_->last_pts : pts;
    impl_->lookahead_dur = impl_->frame_ms;
    impl_->last_pts = impl_->lookahead_pts + impl_->lookahead_dur;
    impl_->has_lookahead = true;
    pts_ms = impl_->lookahead_pts;
    duration_ms = impl_->lookahead_dur;
    return true;
}

bool VideoDecoder::StageLookahead() {
    if (!impl_->has_lookahead || !impl_->staged) return false;
    std::swap(impl_->video.frame, impl_->staged);
    impl_->staged_pts = impl_->lookahead_pts;
    impl_->staged_dur = impl_->lookahead_dur;
    impl_->has_staged = true;
    impl_->has_lookahead = false;
    if (impl_->has_lookahead_mask && impl_->staged_mask) {
        std::swap(impl_->mask.frame, impl_->staged_mask);
        impl_->has_staged_mask = true;
        impl_->has_lookahead_mask = false;
    }
    return true;
}

bool VideoDecoder::ConvertStaged(Frame& out) {
    if (!impl_->has_staged || !impl_->staged) return false;
    const AVFrame* mask_frame = impl_->has_staged_mask ? impl_->staged_mask : nullptr;
    return impl_->ConvertFrame(impl_->staged, mask_frame, impl_->staged_pts,
                               impl_->staged_dur, out);
}

bool VideoDecoder::ExportStagedYuv420p(Yuv420pFrameView& view) const {
    view = {};
    if (!impl_->has_staged || !impl_->staged) return false;
    const AVFrame* src = impl_->staged;
    if (src->format != AV_PIX_FMT_YUV420P && src->format != AV_PIX_FMT_YUVJ420P) return false;
    const int w = src->width, h = src->height;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    const int cw = (w + 1) >> 1;
    const int ch = (h + 1) >> 1;
    if (!src->data[0] || !src->data[1] || !src->data[2]) return false;
    if (src->linesize[0] < w || src->linesize[1] < cw || src->linesize[2] < cw) return false;

    view.width = w;
    view.height = h;
    view.chroma_width = cw;
    view.chroma_height = ch;
    view.y = src->data[0];
    view.u = src->data[1];
    view.v = src->data[2];
    view.y_stride = src->linesize[0];
    view.u_stride = src->linesize[1];
    view.v_stride = src->linesize[2];
    view.color_space = Impl::DetectColorSpace(src, impl_->video.codec);
    view.color_range = Impl::DetectColorRange(src, impl_->video.codec);
    view.pts_ms = impl_->staged_pts;
    view.duration_ms = impl_->staged_dur;

    if (impl_->has_staged_mask && impl_->staged_mask) {
        const AVFrame* m = impl_->staged_mask;
        if (!m->data[0] || m->width <= 0 || m->height <= 0 || m->width > 8192 || m->height > 8192 ||
            !Impl::HasDirectLumaPlane(m->format) || m->linesize[0] < m->width) {
            view = {};
            return false;
        }
        view.has_mask = true;
        view.mask_y = m->data[0];
        view.mask_width = m->width;
        view.mask_height = m->height;
        view.mask_stride = m->linesize[0];
        view.mask_range = Impl::DetectColorRange(m, impl_->mask.codec);
    }
    return true;
}

bool VideoDecoder::Next(Frame& out) {
    double pts = 0, dur = 0;
    if (!Advance(pts, dur)) return false;
    const AVFrame* mask_frame = impl_->has_lookahead_mask ? impl_->mask.frame : nullptr;
    return impl_->ConvertFrame(impl_->video.frame, mask_frame, pts, dur, out);
}

bool VideoDecoder::Rewind() {
    impl_->last_pts = 0;
    impl_->has_lookahead = false;
    impl_->has_staged = false;
    impl_->has_lookahead_mask = false;
    impl_->has_staged_mask = false;
    impl_->mask_eof = false;
    if (impl_->staged) av_frame_unref(impl_->staged);
    if (impl_->staged_mask) av_frame_unref(impl_->staged_mask);
    if (impl_->has_mask && !impl_->mask.Rewind()) impl_->mask_eof = true;
    return impl_->video.Rewind();
}

double VideoDecoder::DurationMs() const { return impl_->video.Duration(); }

std::unique_ptr<PcmStream> VideoDecoder::OpenAudio(bool loop) const {
    auto audio = std::make_unique<MovieAudio>();
    return audio->Open(impl_->video.source, loop) ? std::move(audio) : nullptr;
}
#else
struct VideoDecoder::Impl {};
VideoDecoder::VideoDecoder() : impl_(new Impl) {}
VideoDecoder::~VideoDecoder() = default;
bool VideoDecoder::Open(Bytes, Bytes) { return false; }
bool VideoDecoder::Open(Source, Source) { return false; }
bool VideoDecoder::Next(Frame&) { return false; }
bool VideoDecoder::Advance(double&, double&) { return false; }
bool VideoDecoder::StageLookahead() { return false; }
bool VideoDecoder::ConvertStaged(Frame&) { return false; }
bool VideoDecoder::ExportStagedYuv420p(Yuv420pFrameView& view) const {
    view = {};
    return false;
}
bool VideoDecoder::Rewind() { return false; }
double VideoDecoder::DurationMs() const { return 0; }
std::unique_ptr<PcmStream> VideoDecoder::OpenAudio(bool) const { return {}; }
#endif
} // namespace artc
