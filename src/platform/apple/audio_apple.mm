// audio_apple.mm — Apple (iOS / macOS) AudioUnit backend for the Artemis
// compat engine.
//
// Decode-ahead architecture (RT-safe, mirroring Android OpenSL):
//   - A dedicated background feed thread decodes Vorbis and FFmpeg movie audio
//     into each voice's lock-free SPSC PcmFeedBuffer. When no live voice needs
//     decoding (idle or paused), the feed thread sleeps indefinitely on its
//     condition variable (zero idle wakeups).
//   - The CoreAudio real-time render callback (OnRender) ONLY pulls pre-decoded
//     stereo PCM from PcmFeedBuffer, pads silence on EOF/underrun, and applies
//     pan and linear gain. It NEVER locks a mutex, NEVER calls getenv/stdio,
//     NEVER allocates on the heap, and NEVER touches PcmStream.
//   - macOS uses kAudioUnitSubType_DefaultOutput so plugging/unplugging
//     headphones or switching Bluetooth/AirPods migrates active playback
//     seamlessly without hardcoding an AudioDeviceID or touching the microphone;
//     iOS uses kAudioUnitSubType_RemoteIO.
//   - Retired voices are silenced immediately via an atomic flag and disposed
//     asynchronously on a releaser thread without ever calling AudioOutputUnitStop
//     while holding the voice-map mutex.
//
// PlaybackMs follows the OHAudio presentation-clock contract: the render
// callback advances the presentation sample count while rendering, and the
// unit keeps rendering silence after the stream ends so the clock advances
// past the submitted frame count. A voice created while paused is never
// started and reports no presentation clock (-1).
#include "audio/audio.h"
#include "audio/pcm_ring.h"
#include "audio/vorbis_stream.h"

#import <TargetConditionals.h>
#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#if TARGET_OS_IOS
#import <AVFoundation/AVFoundation.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>

#include "log/logger.h"
#include "pack/pack_manager.h"

namespace artc {

namespace {

// 16384 requested frames -> PcmRing allocates 65536 samples (32767 stereo frames,
// ~682 ms at 48 kHz / ~743 ms at 44.1 kHz, 128 KiB per active voice). This absorbs
// Vorbis/FFmpeg decode jitter and Bluetooth output buffers while letting the feed
// thread sleep up to 80 ms between refills.
constexpr size_t kRingFrames = 16384;
// Prime 4096 frames (~85 ms at 48 kHz) synchronously before starting the unit so
// short SFX finish decoding up front and long streams start without underruns.
constexpr size_t kPrimeFrames = 4096;

// Cache environment probe flag once off the real-time thread.
bool AudioProbeEnabled() {
    static const bool enabled = (std::getenv("ARTC_AUDIO_PROBE") != nullptr);
    return enabled;
}

struct Voice {
    AudioUnit unit = nullptr;
    std::mutex unit_mutex;           // control-plane ONLY (never OnRender or FeedLoop)
    bool unit_running = false;       // protected by unit_mutex

    // Owned exclusively by the producer (PlayStream prime, then FeedLoop).
    // Never accessed by OnRender.
    std::unique_ptr<PcmStream> source;
    PcmFeedBuffer buffer{kRingFrames};

    uint64_t total_frames = 0;
    int sample_rate = 0;
    std::string key;

    // Presentation clock state touched only on the single CoreAudio render
    // thread for this AudioUnit.
    int64_t last_sample_time = 0;
    int64_t render_clock_frames = 0;
    size_t prev_render_frames = 0;
    bool has_sample_time = false;

    std::atomic<uint64_t> submitted_frames{0};
    std::atomic<int64_t> presented_frames{0};
    std::atomic<uint64_t> render_calls{0};
    std::atomic<uint64_t> underruns{0};
    std::atomic<bool> finished{false};
    std::atomic<bool> started{false};
    std::atomic<bool> stopping{false};
    std::atomic<bool> want_paused{false};
    std::atomic<int> in_render{0};
    std::atomic<int> vol1000{1000};
    std::atomic<int> pan1000{0};
};

float VolumeToGain(int vol1000) {
    if (vol1000 <= 0) return 0.0f;
    if (vol1000 >= 1000) return 1.0f;
    return static_cast<float>(vol1000) / 1000.0f;
}

// Real-time render callback: lock-free, allocation-free, syscall-free.
// Pulls pre-decoded stereo PCM from the SPSC PcmFeedBuffer, pads the tail
// with silence, and applies constant-power pan and linear volume.
OSStatus OnRender(void *inRefCon, AudioUnitRenderActionFlags *,
                  const AudioTimeStamp *inTimeStamp, UInt32, UInt32,
                  AudioBufferList *ioData) {
    auto *v = static_cast<Voice *>(inRefCon);
    if (!v || !ioData || ioData->mNumberBuffers < 1) return noErr;
    AudioBuffer &buf = ioData->mBuffers[0];
    if (!buf.mData || buf.mDataByteSize == 0) return noErr;

    struct RenderScope {
        std::atomic<int> &counter;
        explicit RenderScope(std::atomic<int> &c) : counter(c) {
            counter.fetch_add(1, std::memory_order_acq_rel);
        }
        ~RenderScope() { counter.fetch_sub(1, std::memory_order_release); }
    } scope(v->in_render);

    if (v->stopping.load(std::memory_order_acquire)) {
        std::memset(buf.mData, 0, buf.mDataByteSize);
        return noErr;
    }

    v->render_calls.fetch_add(1, std::memory_order_relaxed);
    auto *out = static_cast<int16_t *>(buf.mData);
    const size_t frames = buf.mDataByteSize / (sizeof(int16_t) * 2);

    // Advance monotonic presentation clock. Clamp discontinuities so a device
    // switch (headphones/AirPods) or PauseAll/ResumeAll restart never moves
    // PlaybackMs backwards or jumps forward by the paused wall-clock duration.
    if (inTimeStamp && (inTimeStamp->mFlags & kAudioTimeStampSampleTimeValid)) {
        const int64_t sample_time = static_cast<int64_t>(inTimeStamp->mSampleTime);
        if (!v->has_sample_time) {
            v->has_sample_time = true;
            v->last_sample_time = sample_time;
            v->render_clock_frames = 0;
        } else {
            const int64_t delta = sample_time - v->last_sample_time;
            const int64_t max_delta = static_cast<int64_t>(
                std::max<size_t>(4096, std::max(v->prev_render_frames, frames) * 4));
            if (delta > 0 && delta <= max_delta) {
                v->render_clock_frames += delta;
            } else {
                v->render_clock_frames += static_cast<int64_t>(v->prev_render_frames);
            }
            v->last_sample_time = sample_time;
        }
    } else if (v->prev_render_frames > 0) {
        v->render_clock_frames += static_cast<int64_t>(v->prev_render_frames);
    }
    v->prev_render_frames = frames;
    v->presented_frames.store(v->render_clock_frames, std::memory_order_relaxed);

    const auto drained = v->buffer.Drain(out, frames);
    const size_t written = drained.frames;
    if (drained.underrun) {
        v->underruns.fetch_add(1, std::memory_order_relaxed);
    }
    if (written > 0) {
        v->submitted_frames.fetch_add(written, std::memory_order_relaxed);
    }
    const size_t bytes = written * sizeof(int16_t) * 2;
    if (bytes < buf.mDataByteSize) {
        std::memset(static_cast<uint8_t *>(buf.mData) + bytes, 0,
                    buf.mDataByteSize - bytes);
    }
    if (written > 0) {
        ApplyStereoPan(out, written, v->pan1000.load(std::memory_order_relaxed));
        const float gain = VolumeToGain(v->vol1000.load(std::memory_order_relaxed));
        if (gain < 1.0f) {
            for (size_t i = 0; i < written * 2; ++i) {
                out[i] = static_cast<int16_t>(std::lround(static_cast<float>(out[i]) * gain));
            }
        }
    }
    // Publish finished AFTER updating submitted_frames so IsPlaying() sees the
    // final submitted count once finished becomes true.
    if (drained.drained) {
        v->finished.store(true, std::memory_order_release);
    }
    return noErr;
}

// One output unit per voice in the stream's own sample rate (the output unit
// converts to the hardware route). iOS uses AURemoteIO; macOS uses
// DefaultOutput so live voices follow system output device changes
// (headphones, Bluetooth/AirPods) without touching the microphone.
AudioUnit CreateVoiceUnit(int sample_rate, Voice *voice) {
    if (sample_rate <= 0) return nullptr;
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Output;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
#if TARGET_OS_IOS
    desc.componentSubType = kAudioUnitSubType_RemoteIO;
#else
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
#endif
    AudioComponent component = AudioComponentFindNext(nullptr, &desc);
    if (!component) {
        Log(kLogError, "audio: no output AudioUnit component found");
        return nullptr;
    }
    AudioUnit unit = nullptr;
    if (AudioComponentInstanceNew(component, &unit) != noErr || !unit) return nullptr;

    // Client format: interleaved stereo signed 16-bit (PcmStream contract).
    AudioStreamBasicDescription fmt{};
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    fmt.mSampleRate = static_cast<Float64>(sample_rate);
    fmt.mChannelsPerFrame = 2;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = fmt.mBytesPerPacket = sizeof(int16_t) * 2;
    fmt.mBitsPerChannel = 16;
    AURenderCallbackStruct cb{};
    cb.inputProc = OnRender;
    cb.inputProcRefCon = voice;
    if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                             kAudioUnitScope_Input, 0, &fmt, sizeof(fmt)) != noErr ||
        AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                             kAudioUnitScope_Input, 0, &cb, sizeof(cb)) != noErr ||
        AudioUnitInitialize(unit) != noErr) {
        AudioComponentInstanceDispose(unit);
        return nullptr;
    }
    return unit;
}

// Retire path: runs on the releaser thread (never holding the voice-map mutex).
void DestroyVoice(std::shared_ptr<Voice> &v) {
    if (!v) return;
    v->stopping.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(v->unit_mutex);
        if (v->unit) {
            AudioOutputUnitStop(v->unit);
            AudioUnitUninitialize(v->unit);
            AudioComponentInstanceDispose(v->unit);
            v->unit = nullptr;
            v->unit_running = false;
        }
    }
    // Defensive barrier: guarantee no in-flight OnRender outlives Voice.
    while (v->in_render.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    v.reset();
}

} // namespace

struct Audio::Impl {
    PackManager *packs = nullptr;
    const bool probe = AudioProbeEnabled();
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Voice>> voices;
    bool paused = false;

    // Background decode-ahead thread (keeps Vorbis/FFmpeg off CoreAudio RT).
    std::mutex feed_mutex;
    std::condition_variable feed_cv;
    bool feed_closing = false;
    bool feed_wake = false;
    std::thread feeder;

    // Asynchronous AudioUnit disposal thread (keeps Stop/Dispose off engine thread).
    std::mutex retire_mutex;
    std::condition_variable retire_ready;
    std::deque<std::shared_ptr<Voice>> retired;
    bool retire_closing = false;
    std::thread releaser;

    Impl()
        : feeder([this] { FeedLoop(); }),
          releaser([this] {
              pthread_setname_np("artc-audio-retire");
              for (;;) {
                  std::shared_ptr<Voice> voice;
                  {
                      std::unique_lock<std::mutex> lock(retire_mutex);
                      retire_ready.wait(lock, [this] {
                          return retire_closing || !retired.empty();
                      });
                      if (retired.empty()) return;
                      voice = std::move(retired.front());
                      retired.pop_front();
                  }
                  DestroyVoice(voice);
              }
          }) {}

    ~Impl() {
        // Join feeder before releaser so no Feed() holds a Voice while
        // the backend is tearing down.
        {
            std::lock_guard<std::mutex> lock(feed_mutex);
            feed_closing = true;
        }
        feed_cv.notify_all();
        if (feeder.joinable()) feeder.join();

        {
            std::lock_guard<std::mutex> lock(retire_mutex);
            retire_closing = true;
        }
        retire_ready.notify_all();
        if (releaser.joinable()) releaser.join();
    }

    void WakeFeed() {
        {
            std::lock_guard<std::mutex> lock(feed_mutex);
            feed_wake = true;
        }
        feed_cv.notify_one();
    }

    // Must be called WITHOUT holding `mutex` so AudioUnit teardown never
    // blocks or deadlocks control-plane queries or other voices.
    void EnqueueRetire(std::shared_ptr<Voice> voice) {
        if (!voice) return;
        voice->stopping.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(retire_mutex);
            retired.push_back(std::move(voice));
        }
        retire_ready.notify_one();
    }

    void EnqueueRetireBatch(std::vector<std::shared_ptr<Voice>> &batch) {
        if (batch.empty()) return;
        for (auto &v : batch) {
            if (v) v->stopping.store(true, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(retire_mutex);
            for (auto &v : batch) {
                if (v) retired.push_back(std::move(v));
            }
        }
        batch.clear();
        retire_ready.notify_one();
    }

    void FeedLoop() {
        pthread_setname_np("artc-audio-feed");
        uint64_t last_log_ms = 0;
        uint64_t reported_underruns = 0;
        for (;;) {
            std::vector<std::shared_ptr<Voice>> snapshot;
            bool is_paused = false;
            {
                std::lock_guard<std::mutex> lk(mutex);
                is_paused = paused;
                snapshot.reserve(voices.size());
                for (const auto &kv : voices) {
                    if (kv.second) snapshot.push_back(kv.second);
                }
            }

            bool any_needs_feed = false;
            int sleep_ms = 80;
            uint64_t total_underruns = 0;
            if (!is_paused) {
                for (const auto &v : snapshot) {
                    total_underruns += v->underruns.load(std::memory_order_relaxed);
                    if (v->stopping.load(std::memory_order_acquire) ||
                        v->buffer.StreamEnded() || !v->source) {
                        continue;
                    }
                    v->buffer.Feed(*v->source, 0, &v->stopping);
                    if (!v->stopping.load(std::memory_order_acquire) &&
                        !v->buffer.StreamEnded()) {
                        any_needs_feed = true;
                        const size_t avail_frames = v->buffer.AvailableFrames();
                        const int sr = v->sample_rate > 0 ? v->sample_rate : 48000;
                        const int avail_ms = static_cast<int>(
                            (avail_frames * 1000) / static_cast<size_t>(sr));
                        const int target_ms = std::clamp(avail_ms / 3, 5, 80);
                        sleep_ms = std::min(sleep_ms, target_ms);
                    }
                }
            }

            if (any_needs_feed || probe) {
                const uint64_t now_ms = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                if (now_ms - last_log_ms >= 5000) {
                    last_log_ms = now_ms;
                    if (total_underruns > reported_underruns) {
                        reported_underruns = total_underruns;
                        Log(kLogWarn, "audio: Apple underruns=" +
                                          std::to_string(total_underruns));
                    }
                    if (probe && !snapshot.empty()) {
                        for (const auto &v : snapshot) {
                            std::fprintf(stderr,
                                         "[probe] key=%s calls=%llu submitted=%llu "
                                         "presented=%lld underruns=%llu\n",
                                         v->key.c_str(),
                                         (unsigned long long)v->render_calls.load(std::memory_order_relaxed),
                                         (unsigned long long)v->submitted_frames.load(std::memory_order_relaxed),
                                         (long long)v->presented_frames.load(std::memory_order_relaxed),
                                         (unsigned long long)v->underruns.load(std::memory_order_relaxed));
                        }
                        std::fflush(stderr);
                    }
                }
            }

            // Release snapshot before sleeping so retired voices drop promptly.
            snapshot.clear();

            std::unique_lock<std::mutex> lk(feed_mutex);
            if (feed_closing) return;
            if (feed_wake) {
                feed_wake = false;
                continue;
            }
            if (!any_needs_feed || is_paused) {
                // Idle / paused / all streams decoded: zero timer wakeups.
                feed_cv.wait(lk, [this] { return feed_closing || feed_wake; });
                feed_wake = false;
            } else {
                feed_cv.wait_for(lk, std::chrono::milliseconds(sleep_ms),
                                 [this] { return feed_closing || feed_wake; });
                feed_wake = false;
            }
        }
    }
};

Audio::Audio() : impl_(new Impl) {}
Audio::~Audio() { Shutdown(); delete impl_; }

void Audio::Init(PackManager *packs) {
    impl_->packs = packs;
#if TARGET_OS_IOS
    // Best effort: a session failure is logged, never silently swallowed by a
    // backend abort. Hosts that need stricter routing own the session before
    // opening the engine; the units below still render on the default route.
    @autoreleasepool {
        NSError *err = nil;
        AVAudioSession *session = [AVAudioSession sharedInstance];
        if (![session setCategory:AVAudioSessionCategoryPlayback
                             mode:AVAudioSessionModeDefault
                            options:0
                            error:&err] || err) {
            Log(kLogWarn, std::string("audio: AVAudioSession setCategory failed: ") +
                              (err ? err.localizedDescription.UTF8String : "unknown"));
        }
        err = nil;
        if (![session setActive:YES error:&err] || err) {
            Log(kLogWarn, std::string("audio: AVAudioSession setActive failed: ") +
                              (err ? err.localizedDescription.UTF8String : "unknown"));
        }
    }
#endif
    Log(kLogInfo, "audio: Apple AudioUnit backend ready (decode-ahead feed thread)");
}

void Audio::Shutdown() {
    StopAll();
    impl_->packs = nullptr;
}

bool Audio::Play(const std::string &key, const std::string &file, bool loop, int vol) {
    auto source = std::make_unique<VorbisStream>();
    if (!impl_->packs || !source->Open(
            [this](const std::string &name, std::vector<uint8_t> &bytes) {
                return impl_->packs->Read(name, bytes);
            }, file, loop)) {
        Log(kLogWarn, "audio: cannot open Vorbis stream: " + file);
        return false;
    }
    return PlayStream(key, std::move(source), vol);
}

bool Audio::PlayStream(const std::string &key, std::unique_ptr<PcmStream> source, int vol) {
    if (!source) return false;
    const int sample_rate = source->SampleRate();
    if (sample_rate <= 0) return false;

    auto voice = std::make_shared<Voice>();
    voice->source = std::move(source);
    voice->total_frames = voice->source->FrameCount();
    voice->key = key;
    voice->sample_rate = sample_rate;
    voice->vol1000.store(std::clamp(vol, 0, 1000), std::memory_order_relaxed);

    // Prime the SPSC buffer before the voice is visible to the feed thread or
    // AudioUnit callback: race-free single-producer fill avoids startup
    // underruns and completes short SFX before the first render callback.
    voice->buffer.Feed(*voice->source, kPrimeFrames);

    voice->unit = CreateVoiceUnit(sample_rate, voice.get());
    if (!voice->unit) {
        Log(kLogError, "audio: AudioUnit create failed: " + key);
        return false;
    }

    const uint64_t voice_frames = voice->total_frames;
    std::shared_ptr<Voice> old_voice;
    bool start_paused = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        auto it = impl_->voices.find(key);
        if (it != impl_->voices.end()) {
            old_voice = std::move(it->second);
            if (old_voice) old_voice->stopping.store(true, std::memory_order_release);
            impl_->voices.erase(it);
        }
        start_paused = impl_->paused;
        voice->want_paused.store(start_paused, std::memory_order_release);
        impl_->voices[key] = voice;
    }

    // Retire any replaced voice outside impl_->mutex.
    if (old_voice) impl_->EnqueueRetire(std::move(old_voice));

    // Start the AudioUnit outside impl_->mutex, serialized with PauseAll /
    // ResumeAll / DestroyVoice via voice->unit_mutex.
    OSStatus start_status = noErr;
    bool failed_start = false;
    {
        std::lock_guard<std::mutex> ulk(voice->unit_mutex);
        if (voice->unit && !voice->stopping.load(std::memory_order_acquire) &&
            !voice->want_paused.load(std::memory_order_acquire) &&
            !voice->unit_running) {
            start_status = AudioOutputUnitStart(voice->unit);
            if (impl_->probe) {
                UInt32 running = 0;
                UInt32 rsz = sizeof(running);
                const OSStatus q = AudioUnitGetProperty(
                    voice->unit, kAudioOutputUnitProperty_IsRunning,
                    kAudioUnitScope_Global, 0, &running, &rsz);
                AudioStreamBasicDescription got{};
                UInt32 gsz = sizeof(got);
                const OSStatus fq = AudioUnitGetProperty(
                    voice->unit, kAudioUnitProperty_StreamFormat,
                    kAudioUnitScope_Input, 0, &got, &gsz);
                std::fprintf(stderr,
                             "[probe] post-start %s status=%d runningQuery=%d running=%u "
                             "fmtQuery=%d rate=%.0f ch=%u frames=%u bits=%u\n",
                             key.c_str(), (int)start_status, (int)q, (unsigned)running,
                             (int)fq, (double)got.mSampleRate,
                             (unsigned)got.mChannelsPerFrame,
                             (unsigned)got.mFramesPerPacket,
                             (unsigned)got.mBitsPerChannel);
                std::fflush(stderr);
            }
            if (start_status == noErr) {
                voice->unit_running = true;
                voice->started.store(true, std::memory_order_release);
            } else {
                failed_start = true;
            }
        }
    }

    if (failed_start) {
        Log(kLogError, "audio: AudioUnit start failed: " + key +
                           " status=" + std::to_string(static_cast<int>(start_status)));
        {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            auto it = impl_->voices.find(key);
            if (it != impl_->voices.end() && it->second == voice) {
                impl_->voices.erase(it);
            }
        }
        impl_->EnqueueRetire(std::move(voice));
        return false;
    }

    if (!start_paused && !voice->buffer.StreamEnded()) {
        impl_->WakeFeed();
    }

    Log(kLogInfo, "audio: play " + key + " [2ch " + std::to_string(sample_rate) + "Hz " +
                      std::to_string(voice_frames) + " frames] vol=" +
                      std::to_string(vol));
    return true;
}

double Audio::PlaybackMs(const std::string &key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->voices.find(key);
    if (it == impl_->voices.end() || !it->second) return -1;
    const Voice &v = *it->second;
    if (!v.started.load(std::memory_order_acquire)) return -1;  // never rendered
    return 1000.0 * static_cast<double>(v.presented_frames.load(std::memory_order_relaxed)) /
           static_cast<double>(v.sample_rate);
}

double Audio::DurationMs(const std::string &key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->voices.find(key);
    if (it == impl_->voices.end() || !it->second) return -1;
    const Voice &v = *it->second;
    if (v.sample_rate <= 0 || v.total_frames == 0) return -1;
    return 1000.0 * static_cast<double>(v.total_frames) /
           static_cast<double>(v.sample_rate);
}

void Audio::Stop(const std::string &key) {
    std::shared_ptr<Voice> doomed;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        auto it = impl_->voices.find(key);
        if (it == impl_->voices.end()) return;
        doomed = std::move(it->second);
        if (doomed) doomed->stopping.store(true, std::memory_order_release);
        impl_->voices.erase(it);
    }
    impl_->EnqueueRetire(std::move(doomed));
}

bool Audio::IsPlaying(const std::string &key) const {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    auto it = impl_->voices.find(key);
    if (it == impl_->voices.end() || !it->second) return false;
    const Voice &v = *it->second;
    if (!v.finished.load(std::memory_order_acquire)) return true;
    // The callback queues PCM ahead of the speaker: keep reporting playing
    // until the rendered sample time passes the submitted frame count.
    return v.presented_frames.load(std::memory_order_relaxed) <
           static_cast<int64_t>(v.submitted_frames.load(std::memory_order_relaxed));
}

void Audio::StopAll() {
    std::vector<std::shared_ptr<Voice>> doomed;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        doomed.reserve(impl_->voices.size());
        for (auto &kv : impl_->voices) {
            if (kv.second) {
                kv.second->stopping.store(true, std::memory_order_release);
                doomed.push_back(std::move(kv.second));
            }
        }
        impl_->voices.clear();
    }
    impl_->EnqueueRetireBatch(doomed);
}

void Audio::SetVolume(const std::string &key, int vol) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    auto it = impl_->voices.find(key);
    if (it == impl_->voices.end() || !it->second) return;
    it->second->vol1000.store(std::clamp(vol, 0, 1000), std::memory_order_relaxed);
}

void Audio::SetPan(const std::string &key, int pan) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    const auto it = impl_->voices.find(key);
    if (it != impl_->voices.end() && it->second) {
        it->second->pan1000.store(std::clamp(pan, -1000, 1000), std::memory_order_relaxed);
    }
}

void Audio::PauseAll() {
    std::vector<std::shared_ptr<Voice>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        impl_->paused = true;
        snapshot.reserve(impl_->voices.size());
        for (auto &kv : impl_->voices) {
            if (kv.second) {
                kv.second->want_paused.store(true, std::memory_order_release);
                snapshot.push_back(kv.second);
            }
        }
    }
    for (auto &v : snapshot) {
        std::lock_guard<std::mutex> ulk(v->unit_mutex);
        if (v->unit && !v->stopping.load(std::memory_order_acquire) &&
            v->want_paused.load(std::memory_order_acquire) && v->unit_running) {
            AudioOutputUnitStop(v->unit);
            v->unit_running = false;
        }
    }
}

void Audio::ResumeAll() {
    std::vector<std::shared_ptr<Voice>> snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        impl_->paused = false;
        snapshot.reserve(impl_->voices.size());
        for (auto &kv : impl_->voices) {
            if (kv.second) {
                kv.second->want_paused.store(false, std::memory_order_release);
                snapshot.push_back(kv.second);
            }
        }
    }
    for (auto &v : snapshot) {
        std::lock_guard<std::mutex> ulk(v->unit_mutex);
        if (v->unit && !v->stopping.load(std::memory_order_acquire) &&
            !v->want_paused.load(std::memory_order_acquire) && !v->unit_running) {
            // Starting an unstarted unit also launches voices created while
            // paused (OHAudio parity).
            if (AudioOutputUnitStart(v->unit) == noErr) {
                v->unit_running = true;
                v->started.store(true, std::memory_order_release);
            }
        }
    }
    impl_->WakeFeed();
}

} // namespace artc
