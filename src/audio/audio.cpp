// Artemis compat audio backend.
//   Android: OpenSL ES double-buffered output for the shared Vorbis stream.
//   Host:   silent stub (links cleanly; `artc drive` stays quiet).
#include "audio/audio.h"
#include "audio/pcm_ring.h"
#include "audio/vorbis_stream.h"
#include <array>
#include <atomic>
#include <memory>
#include <mutex>

#include <chrono>
#include <condition_variable>
#include <map>
#include <algorithm>
#include <thread>
#include <vector>
#include <cmath>
#include <cstdlib>

#include "log/logger.h"
#include "pack/pack_manager.h"

#if defined(ARTC_AUDIO_OPENSL)
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#endif

namespace artc {

// --------------------------------------------------------------------------
// Host stub ----------------------------------------------------------------
// --------------------------------------------------------------------------
#if !defined(ARTC_AUDIO_OPENSL)

struct Audio::Impl { PackManager *packs = nullptr; };

Audio::Audio() : impl_(new Impl) {}
Audio::~Audio() { impl_->packs = nullptr; delete impl_; }
void Audio::Init(PackManager *p) { impl_->packs = p; }
void Audio::Shutdown() {}
bool Audio::Play(const std::string &key, const std::string &file, bool loop, int) {
    Log(kLogInfo, "audio(host): play " + key + " " + file + " loop=" +
                      std::to_string(loop));
    return impl_->packs != nullptr;
}
bool Audio::PlayStream(const std::string&, std::unique_ptr<PcmStream>, int) { return false; }
double Audio::PlaybackMs(const std::string&) const { return -1; }
double Audio::DurationMs(const std::string&) const { return -1; }
void Audio::Stop(const std::string &) {}
void Audio::StopAll() {}
bool Audio::IsPlaying(const std::string &) const { return false; }
void Audio::SetVolume(const std::string &, int) {}
void Audio::SetPan(const std::string &, int) {}
void Audio::PauseAll() {}
void Audio::ResumeAll() {}

#else // __ANDROID__ ---------------------------------------------------------

// Decode-ahead design (T2-3): one feed thread decodes every voice's Vorbis
// stream into its SPSC PcmFeedBuffer; the OpenSL buffer-queue callback only
// drains ring -> buffer (silence on underrun) without ever accessing PcmStream.
// See audio/pcm_ring.h.
struct Audio::Impl {
    PackManager* packs = nullptr;
    SLObjectItf engine_obj = nullptr;
    SLEngineItf engine = nullptr;
    SLObjectItf output_mix = nullptr;
    std::atomic<bool> paused{false};

    // 2048 stereo frames per OpenSL buffer (matches the 4096-sample buffers);
    // the ring holds 8 chunks ≈ 0.37 s at 44.1 kHz, absorbing decode jitter.
    static constexpr size_t kChunkFrames = 2048;
    static constexpr size_t kChunkSamples = kChunkFrames * 2;
    static constexpr size_t kRingFrames = kChunkFrames * 8;

    struct Voice {
        enum class QueueResult { kQueued, kDrained, kError };

        SLObjectItf obj = nullptr;
        SLPlayItf play = nullptr;
        SLAndroidSimpleBufferQueueItf bq = nullptr;
        // Producer-only after PlayStream publishes the voice (FeedLoop thread).
        // Never accessed from the OpenSL callback or DurationMs().
        std::unique_ptr<PcmStream> source;
        int sample_rate = 0;
        uint64_t total_frames = 0;
        std::array<std::array<int16_t, 4096>, 2> buffers{};
        size_t next_buffer = 0;
        std::atomic<int> pan{0};
        std::atomic<bool> stopping{false};
        std::mutex mutex;
        PcmFeedBuffer buffer{kRingFrames};
        // Shared with Impl so the feed thread can report underruns even after
        // this voice is stopped.
        std::atomic<uint64_t> *underruns = nullptr;
        ~Voice() {
            // Destroy waits for any running buffer callback before the
            // compressed data, decoder and queue buffers are released.
            if (obj) (*obj)->Destroy(obj);
        }
        // Producer side: decode until the ring is full or the stream ends.
        // Only the feed thread (or the one-shot prime in PlayStream, before
        // the voice is published) may call this.
        size_t Feed() {
            if (!source) return 0;
            return buffer.Feed(*source, 0, &stopping) * 2;
        }
        // Consumer side (OpenSL callback): pure memory copy + silence padding.
        // Uses acquire-synchronized EOS via PcmFeedBuffer (no cross-thread
        // source->Ended() race and no tail-audio drop race).
        QueueResult Queue() {
            auto& pcm = buffers[next_buffer];
            const size_t frames = pcm.size() / 2;
            const auto drained = buffer.Drain(pcm.data(), frames);
            const size_t got = drained.frames;
            if (got == 0 && drained.drained) {
                // Stream finished and its tail is drained: stop queuing so
                // the queue count reaches zero (IsPlaying -> false).
                return QueueResult::kDrained;
            }
            if (got < frames) {
                std::fill(pcm.begin() + got * 2, pcm.end(), 0);
                if (drained.underrun && underruns) {
                    underruns->fetch_add(1, std::memory_order_relaxed);
                }
            }
            ApplyStereoPan(pcm.data(), frames, pan.load(std::memory_order_relaxed));
            if ((*bq)->Enqueue(bq, pcm.data(), static_cast<SLuint32>(frames * 4)) != SL_RESULT_SUCCESS)
                return QueueResult::kError;
            next_buffer = (next_buffer + 1) % buffers.size();
            return QueueResult::kQueued;
        }
    };

    std::mutex voices_mutex;
    std::map<std::string, std::shared_ptr<Voice>> voices;
    std::atomic<uint64_t> underruns{0};   // cumulative, for the feed log
    std::thread feed;
    std::atomic<bool> feed_running{false};
    std::mutex feed_mutex;
    std::condition_variable feed_cv;
    bool feed_wake = false;

    void WakeFeed() {
        {
            std::lock_guard<std::mutex> lk(feed_mutex);
            feed_wake = true;
        }
        feed_cv.notify_all();
    }

    std::shared_ptr<Voice> FindVoice(const std::string& key) {
        std::lock_guard<std::mutex> lk(voices_mutex);
        const auto it = voices.find(key);
        return it == voices.end() ? nullptr : it->second;
    }

    void FeedLoop() {
        uint64_t last_log = 0;
        while (feed_running.load(std::memory_order_acquire)) {
            std::vector<std::shared_ptr<Voice>> snapshot;
            {
                std::lock_guard<std::mutex> lk(voices_mutex);
                snapshot.reserve(voices.size());
                for (const auto& kv : voices) snapshot.push_back(kv.second);
            }
            bool produced = false;
            bool any_live = false;
            if (!paused.load(std::memory_order_acquire)) {
                for (const auto& v : snapshot) {
                    if (!v || v->stopping.load(std::memory_order_acquire) ||
                        v->buffer.StreamEnded()) {
                        continue;
                    }
                    if (v->Feed()) produced = true;
                    if (!v->stopping.load(std::memory_order_acquire) &&
                        !v->buffer.StreamEnded()) {
                        any_live = true;
                    }
                }
            }
            snapshot.clear();
            if (!produced) {
                std::unique_lock<std::mutex> lk(feed_mutex);
                if (!feed_running.load(std::memory_order_acquire)) break;
                if (feed_wake) {
                    feed_wake = false;
                } else if (!any_live || paused.load(std::memory_order_acquire)) {
                    feed_cv.wait(lk, [this] {
                        return !feed_running.load(std::memory_order_acquire) || feed_wake;
                    });
                    feed_wake = false;
                } else {
                    feed_cv.wait_for(lk, std::chrono::milliseconds(5), [this] {
                        return !feed_running.load(std::memory_order_acquire) || feed_wake;
                    });
                    feed_wake = false;
                }
            }
            // Underrun report (callback pulled silence): 5s cadence keeps it
            // off the hot path while still surfacing real playback hiccups.
            const uint64_t now = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            if (now - last_log >= 5000) {
                last_log = now;
                const uint64_t total = underruns.load(std::memory_order_relaxed);
                if (total) Log(kLogWarn, "audio: underruns=" + std::to_string(total));
            }
        }
    }
};

Audio::Audio() : impl_(new Impl) {}
Audio::~Audio() { Shutdown(); delete impl_; }

static void voice_callback(SLAndroidSimpleBufferQueueItf, void* ctx) {
    auto* v = static_cast<Audio::Impl::Voice*>(ctx);
    std::lock_guard<std::mutex> lock(v->mutex);
    v->Queue();
}

static int volume_to_mb(int vol1000) {
    if (vol1000 <= 0) return SL_MILLIBEL_MIN;
    return static_cast<int>(2000.0 * std::log10(std::min(vol1000, 1000) / 1000.0));
}

void Audio::Init(PackManager* packs) {
    impl_->packs = packs;
    if (impl_->engine) return;
    if (slCreateEngine(&impl_->engine_obj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    if ((*impl_->engine_obj)->Realize(impl_->engine_obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) return;
    if ((*impl_->engine_obj)->GetInterface(impl_->engine_obj, SL_IID_ENGINE, &impl_->engine) != SL_RESULT_SUCCESS) return;
    if ((*impl_->engine)->CreateOutputMix(impl_->engine, &impl_->output_mix, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) return;
    if ((*impl_->output_mix)->Realize(impl_->output_mix, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) return;
    // Decode-ahead thread: all decoding leaves the callback thread.
    impl_->feed_running.store(true, std::memory_order_release);
    impl_->feed = std::thread([this] { impl_->FeedLoop(); });
    Log(kLogInfo, "audio: OpenSL ES ready (decode-ahead feed thread)");
}

void Audio::Shutdown() {
    if (impl_->feed_running.exchange(false, std::memory_order_acq_rel)) {
        impl_->WakeFeed();
        if (impl_->feed.joinable()) impl_->feed.join();
    }
    StopAll();
    if (impl_->output_mix) { (*impl_->output_mix)->Destroy(impl_->output_mix); impl_->output_mix = nullptr; }
    if (impl_->engine_obj) { (*impl_->engine_obj)->Destroy(impl_->engine_obj); impl_->engine_obj = nullptr; }
    impl_->engine = nullptr;
    impl_->packs = nullptr;
}

bool Audio::Play(const std::string& key, const std::string& file, bool loop, int vol) {
    if (!impl_->engine || !impl_->output_mix || !impl_->packs) return false;
    auto source=std::make_unique<VorbisStream>();
    if (!source->Open([this](const std::string& name, std::vector<uint8_t>& bytes) {
            return impl_->packs->Read(name, bytes);
        }, file, loop)) return false;
    return PlayStream(key,std::move(source),vol);
}

bool Audio::PlayStream(const std::string& key, std::unique_ptr<PcmStream> pcm, int vol) {
    if (!impl_->engine || !impl_->output_mix || !pcm) return false;
    const int sample_rate = pcm->SampleRate();
    if (sample_rate <= 0) return false;
    auto v = std::make_shared<Impl::Voice>();
    v->sample_rate = sample_rate;
    v->total_frames = pcm->FrameCount();
    v->source = std::move(pcm);
    SLDataLocator_AndroidSimpleBufferQueue loc = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2};
    SLDataFormat_PCM format = {SL_DATAFORMAT_PCM, 2, static_cast<SLuint32>(sample_rate) * 1000,
        SL_PCMSAMPLEFORMAT_FIXED_16, SL_PCMSAMPLEFORMAT_FIXED_16,
        SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT, SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource source = {&loc, &format};
    SLDataLocator_OutputMix output = {SL_DATALOCATOR_OUTPUTMIX, impl_->output_mix};
    SLDataSink sink = {&output, nullptr};
    const SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_VOLUME};
    const SLboolean required[] = {SL_BOOLEAN_TRUE, SL_BOOLEAN_TRUE};
    if ((*impl_->engine)->CreateAudioPlayer(impl_->engine, &v->obj, &source, &sink, 2, ids, required) != SL_RESULT_SUCCESS)
        return false;
    if ((*v->obj)->Realize(v->obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS ||
        (*v->obj)->GetInterface(v->obj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &v->bq) != SL_RESULT_SUCCESS ||
        (*v->obj)->GetInterface(v->obj, SL_IID_PLAY, &v->play) != SL_RESULT_SUCCESS) return false;
    // Prime the ring before the voice is published: the voice is invisible to
    // the feed thread and no callback is registered yet, so this is a
    // race-free single-producer fill (no startup underrun).
    v->underruns = &impl_->underruns;
    v->Feed();
    (*v->bq)->RegisterCallback(v->bq, voice_callback, v.get());
    // Short SFX (<= 2048 frames, ~46 ms) fit entirely in the first buffer, so
    // the second Queue() legitimately sees empty ring + stream_ended (kDrained)
    // and must succeed rather than dropping the sound.
    if (v->Queue() != Impl::Voice::QueueResult::kQueued) return false;
    if (v->Queue() == Impl::Voice::QueueResult::kError) return false;
    SLVolumeItf gain = nullptr;
    if ((*v->obj)->GetInterface(v->obj, SL_IID_VOLUME, &gain) == SL_RESULT_SUCCESS)
        (*gain)->SetVolumeLevel(gain, volume_to_mb(vol));
    std::shared_ptr<Impl::Voice> replaced;
    {
        std::lock_guard<std::mutex> lk(impl_->voices_mutex);
        if (!impl_->paused.load(std::memory_order_acquire) &&
            (*v->play)->SetPlayState(v->play, SL_PLAYSTATE_PLAYING) != SL_RESULT_SUCCESS)
            return false;
        auto it = impl_->voices.find(key);
        if (it != impl_->voices.end()) {
            replaced = std::move(it->second);
            if (replaced) replaced->stopping.store(true, std::memory_order_release);
        }
        impl_->voices[key] = v;
    }
    replaced.reset();  // destroy any replaced OpenSL player outside voices_mutex
    impl_->WakeFeed();
    Log(kLogInfo, "audio: play stream " + key);
    return true;
}

double Audio::PlaybackMs(const std::string& key) const {
    const auto v = const_cast<Impl*>(impl_)->FindVoice(key);
    if (!v) return -1;
    SLmillisecond ms=0;
    return (*v->play)->GetPosition(v->play,&ms)==SL_RESULT_SUCCESS ? ms : -1;
}

double Audio::DurationMs(const std::string& key) const {
    const auto v = const_cast<Impl*>(impl_)->FindVoice(key);
    if (!v || v->sample_rate <= 0 || v->total_frames == 0) return -1;
    return 1000.0 * static_cast<double>(v->total_frames) / static_cast<double>(v->sample_rate);
}

void Audio::Stop(const std::string& key) {
    std::shared_ptr<Impl::Voice> doomed;
    {
        std::lock_guard<std::mutex> lk(impl_->voices_mutex);
        auto it = impl_->voices.find(key);
        if (it != impl_->voices.end()) {
            doomed = std::move(it->second);
            if (doomed) doomed->stopping.store(true, std::memory_order_release);
            impl_->voices.erase(it);
        }
    }
    doomed.reset();
    impl_->WakeFeed();
}
void Audio::StopAll() {
    std::vector<std::shared_ptr<Impl::Voice>> doomed;
    {
        std::lock_guard<std::mutex> lk(impl_->voices_mutex);
        doomed.reserve(impl_->voices.size());
        for (auto& kv : impl_->voices) {
            if (kv.second) {
                kv.second->stopping.store(true, std::memory_order_release);
                doomed.push_back(std::move(kv.second));
            }
        }
        impl_->voices.clear();
    }
    doomed.clear();
    impl_->WakeFeed();
}

bool Audio::IsPlaying(const std::string& key) const {
    const auto v = const_cast<Impl*>(impl_)->FindVoice(key);
    if (!v) return false;
    std::lock_guard<std::mutex> lock(v->mutex);
    SLAndroidSimpleBufferQueueState state{};
    if ((*v->bq)->GetState(v->bq, &state) != SL_RESULT_SUCCESS) return true;
    return state.count > 0;
}

void Audio::SetVolume(const std::string& key, int vol) {
    const auto v = impl_->FindVoice(key);
    if (!v) return;
    SLVolumeItf gain = nullptr;
    auto obj = v->obj;
    if ((*obj)->GetInterface(obj, SL_IID_VOLUME, &gain) == SL_RESULT_SUCCESS && gain)
        (*gain)->SetVolumeLevel(gain, volume_to_mb(vol));
}

void Audio::SetPan(const std::string& key, int pan) {
    const auto v = impl_->FindVoice(key);
    if (v) v->pan.store(std::clamp(pan, -1000, 1000));
}

void Audio::PauseAll() {
    std::vector<std::shared_ptr<Impl::Voice>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->voices_mutex);
        impl_->paused.store(true, std::memory_order_release);
        for (const auto& kv : impl_->voices) snapshot.push_back(kv.second);
    }
    for (const auto& v : snapshot)
        (*v->play)->SetPlayState(v->play, SL_PLAYSTATE_PAUSED);
}
void Audio::ResumeAll() {
    std::vector<std::shared_ptr<Impl::Voice>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->voices_mutex);
        impl_->paused.store(false, std::memory_order_release);
        for (const auto& kv : impl_->voices) snapshot.push_back(kv.second);
    }
    for (const auto& v : snapshot)
        (*v->play)->SetPlayState(v->play, SL_PLAYSTATE_PLAYING);
    impl_->WakeFeed();
}

#endif // __ANDROID__
} // namespace artc
