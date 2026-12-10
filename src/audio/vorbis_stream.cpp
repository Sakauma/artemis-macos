#include "audio/vorbis_stream.h"
#include "log/logger.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>

#define STB_VORBIS_NO_STDIO 1
#include "../../third_party/stb_vorbis/stb_vorbis.c"

namespace artc {
namespace {

bool ParseLoopTag(const char* comment, const char* key, uint64_t& value) {
    if (!comment || !key) return false;
    const size_t key_len = std::strlen(key);
    for (size_t i = 0; i < key_len; ++i) {
        const unsigned char c = static_cast<unsigned char>(comment[i]);
        if (c == '\0' || std::toupper(c) != static_cast<unsigned char>(key[i]))
            return false;
    }
    if (comment[key_len] != '=') return false;
    const char* p = comment + key_len + 1;
    if (*p == '\0') return false;
    uint64_t parsed = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(*p - '0');
        if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    value = parsed;
    return true;
}

} // namespace

struct VorbisStream::Impl {
    struct Segment {
        std::vector<uint8_t> bytes;
        stb_vorbis* decoder = nullptr;
        int rate = 0;
        uint64_t frames = 0;
        bool has_loop_start = false;
        bool has_loop_length = false;
        bool has_loop_end = false;
        uint64_t loop_start = 0;
        uint64_t loop_length = 0;
        uint64_t loop_end = 0;
        ~Segment() { if (decoder) stb_vorbis_close(decoder); }
        bool Open(const Reader& read, std::string file, std::string* resolved = nullptr) {
            if (!read(file, bytes)) {
                const auto slash = file.find_last_of("/\\");
                const auto dot = file.find_last_of('.');
                if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) return false;
                file += ".ogg";
                bytes.clear();
                if (!read(file, bytes)) return false;
            }
            if (bytes.empty() || bytes.size() > INT_MAX) return false;
            int error = 0;
            decoder = stb_vorbis_open_memory(bytes.data(), static_cast<int>(bytes.size()), &error, nullptr);
            if (!decoder) return false;
            const auto info = stb_vorbis_get_info(decoder);
            rate = info.sample_rate;
            frames = stb_vorbis_stream_length_in_samples(decoder);
            const auto comment = stb_vorbis_get_comment(decoder);
            for (int i = 0; i < comment.comment_list_length; ++i) {
                if (!comment.comment_list || !comment.comment_list[i]) continue;
                uint64_t v = 0;
                if (ParseLoopTag(comment.comment_list[i], "LOOPSTART", v)) {
                    has_loop_start = true;
                    loop_start = v;
                } else if (ParseLoopTag(comment.comment_list[i], "LOOPLENGTH", v)) {
                    has_loop_length = true;
                    loop_length = v;
                } else if (ParseLoopTag(comment.comment_list[i], "LOOPEND", v)) {
                    has_loop_end = true;
                    loop_end = v;
                }
            }
            if (resolved) *resolved = file;
            return rate > 0 && info.channels >= 1 && info.channels <= 2 && frames > 0;
        }
    };
    std::unique_ptr<Segment> first, repeat;
    Segment* current = nullptr;
    uint64_t cursor = 0;
    uint64_t loop_start = 0;
    uint64_t loop_end = 0;
    bool has_loop_points = false;
    bool loop = false, ended = true;
};

VorbisStream::VorbisStream() : impl_(new Impl) {}
VorbisStream::~VorbisStream() = default;

bool VorbisStream::Open(const Reader& read, const std::string& file, bool loop) {
    auto next = std::make_unique<Impl>();
    next->first = std::make_unique<Impl::Segment>();
    std::string resolved;
    if (!next->first->Open(read, file, &resolved)) return false;
    next->loop = loop;
    next->ended = false;
    next->current = next->first.get();
    const auto dot = resolved.find_last_of('.');
    if (dot != std::string::npos && dot >= 2 && resolved.compare(dot - 2, 2, "_a") == 0) {
        std::string companion = resolved;
        companion[dot - 1] = 'b';
        auto repeat = std::make_unique<Impl::Segment>();
        if (repeat->Open(read, companion) && repeat->rate == next->first->rate) {
            next->repeat = std::move(repeat);
            Log(kLogInfo, "audio: intro/loop " + file + " -> " + companion);
        }
    }
    if (!next->repeat && next->first->has_loop_start &&
        next->first->loop_start < next->first->frames &&
        next->first->loop_start <= UINT_MAX) {
        const uint64_t ls = next->first->loop_start;
        uint64_t le = next->first->frames;
        if (next->first->has_loop_length && next->first->loop_length > 0) {
            le = next->first->loop_length > next->first->frames - ls
                     ? next->first->frames
                     : ls + next->first->loop_length;
        } else if (next->first->has_loop_end && next->first->loop_end > ls) {
            le = std::min(next->first->frames, next->first->loop_end);
        }
        if (le > ls) {
            next->has_loop_points = true;
            next->loop_start = ls;
            next->loop_end = le;
        }
    }
    impl_ = std::move(next);
    return true;
}

size_t VorbisStream::ReadStereo(int16_t* output, size_t frames) {
    auto& s = *impl_;
    size_t written = 0;
    while (written < frames && !s.ended && s.current) {
        const bool use_loop_points = s.loop && !s.repeat && s.has_loop_points;
        const uint64_t limit = use_loop_points ? s.loop_end : s.current->frames;
        size_t max_frames = frames - written;
        if (use_loop_points) {
            if (s.cursor >= limit) {
                const bool ok = s.loop_start == 0
                    ? stb_vorbis_seek_start(s.current->decoder) != 0
                    : stb_vorbis_seek(s.current->decoder, static_cast<unsigned int>(s.loop_start)) != 0;
                if (!ok) { s.ended = true; break; }
                s.cursor = s.loop_start;
                continue;
            }
            max_frames = std::min(max_frames, static_cast<size_t>(limit - s.cursor));
        }
        const int request = static_cast<int>(std::min(max_frames, size_t(INT_MAX / 2)));
        const int got = stb_vorbis_get_samples_short_interleaved(
            s.current->decoder, 2, output + written * 2, request * 2);
        written += got;
        s.cursor += got;
        if (got == 0 || s.cursor >= limit) {
            if (use_loop_points) {
                if (got == 0 && s.cursor == s.loop_start) { s.ended = true; break; }
                const bool ok = s.loop_start == 0
                    ? stb_vorbis_seek_start(s.current->decoder) != 0
                    : stb_vorbis_seek(s.current->decoder, static_cast<unsigned int>(s.loop_start)) != 0;
                if (!ok) { s.ended = true; break; }
                s.cursor = s.loop_start;
                continue;
            }
            const bool next_segment = s.repeat && s.current == s.first.get();
            if ((!s.loop && !next_segment) || (got == 0 && s.cursor == 0)) {
                s.ended = true;
                break;
            }
            s.current = s.repeat ? s.repeat.get() : s.first.get();
            s.cursor = 0;
            if (!stb_vorbis_seek_start(s.current->decoder)) { s.ended = true; break; }
        }
    }
    return written;
}

int VorbisStream::SampleRate() const { return impl_->first ? impl_->first->rate : 0; }
uint64_t VorbisStream::FrameCount() const {
    return (impl_->first ? impl_->first->frames : 0) + (impl_->repeat ? impl_->repeat->frames : 0);
}
bool VorbisStream::Ended() const { return impl_->ended; }
bool VorbisStream::HasLoopSegment() const { return bool(impl_->repeat); }

void ApplyStereoPan(int16_t* samples, size_t frames, int pan1000) {
    const int pan = std::clamp(pan1000, -1000, 1000);
    if (pan == 0) return;
    if (pan > 0) {
        const double left = static_cast<double>(1000 - pan) / 1000.0;
        for (size_t i = 0; i < frames; ++i) {
            samples[i * 2] = static_cast<int16_t>(std::lround(samples[i * 2] * left));
        }
    } else {
        const double right = static_cast<double>(1000 + pan) / 1000.0;
        for (size_t i = 0; i < frames; ++i) {
            samples[i * 2 + 1] = static_cast<int16_t>(std::lround(samples[i * 2 + 1] * right));
        }
    }
}
} // namespace artc
