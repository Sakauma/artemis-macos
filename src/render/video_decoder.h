#pragma once
#include "audio/pcm_stream.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace artc {

class PackManager;

// Independent demux cursors share an immutable or thread-safe positional data
// source. The audio callback never blocks behind video decoding or GL work on
// the engine thread.
class VideoDecoder {
public:
    using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
    class DataSource {
    public:
        virtual ~DataSource() = default;
        virtual uint64_t Size() const = 0;
        // Thread-safe positional read: reads up to `len` bytes at `offset` into
        // `dst`. Returns bytes read, 0 on EOF (or len==0), or <0 on I/O error.
        virtual int64_t ReadAt(uint64_t offset, uint8_t* dst, size_t len) const = 0;
    };
    using Source = std::shared_ptr<const DataSource>;

    struct Frame {
        int width = 0, height = 0;
        double pts_ms = 0, duration_ms = 0;
        std::vector<uint8_t> rgba;
    };
    VideoDecoder();
    ~VideoDecoder();
    bool Open(Bytes bytes, Bytes mask_bytes = {});
    bool Open(Source source, Source mask_source = {});
    bool Next(Frame& frame);
    // Catch-up pipeline: decode the next compressed video frame into the
    // lookahead slot without YUV->RGBA conversion, stage it in O(1) when due,
    // and convert only the final target frame to RGBA once per Update().
    bool Advance(double& pts_ms, double& duration_ms);
    bool StageLookahead();
    bool ConvertStaged(Frame& frame);
    bool Rewind();
    double DurationMs() const;
    std::unique_ptr<PcmStream> OpenAudio(bool loop) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Open a streaming VideoDecoder::Source backed by PackManager::OpenStream
// (positional pread + PF8 XOR phase decryption; zero whole-file allocation).
// Returns nullptr if the entry does not exist or is empty.
VideoDecoder::Source OpenPackVideoSource(const PackManager& packs,
                                         const std::string& name);

} // namespace artc
