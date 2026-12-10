#include "audio/audio.h"
#include "audio/audio_channels.h"
#include "config/ini.h"
#include "script/lua_engine.h"
#include <iostream>
#include <map>
#include <memory>
#include <string>

namespace {
class ObservedAudio : public artc::Audio {
public:
    explicit ObservedAudio(int &destroyed) : destroyed_(destroyed) {}
    ~ObservedAudio() override { ++destroyed_; }
private:
    int &destroyed_;
};

class RecordingAudio : public artc::Audio {
public:
    bool Play(const std::string &key, const std::string &, bool, int) override {
        active_[key] = true;
        return true;
    }
    double DurationMs(const std::string &key) const override {
        return active_.count(key) ? 5000.0 : -1.0;
    }
    bool IsPlaying(const std::string &key) const override {
        auto it = active_.find(key);
        return it != active_.end() && it->second;
    }
    void Stop(const std::string &key) override { active_.erase(key); }
    int active_count() const { return static_cast<int>(active_.size()); }
private:
    std::map<std::string, bool> active_;
};
}

int main() {
    int destroyed = 0;
    {
        auto audio = std::make_unique<ObservedAudio>(destroyed);
        artc::AudioChannels sounds(*audio);
        // Multiple sessions borrow the same backend. Closing a session must
        // neither delete it nor leave the next session with dangling pointers.
        for (int i = 0; i < 3; ++i) {
            artc::LuaEngine lua;
            if (!lua.Init(nullptr, artc::Ini{}, "android", 1280, 720,
                          nullptr, audio.get(), &sounds)) return 1;
            lua.PauseAudio();
            lua.ResumeAudio();
        }
        if (destroyed != 0) return 2;
        sounds.Reset();
        audio->StopAll();
    }
    if (destroyed != 1) return 3;
    // The existing headless API permits omitting audio entirely.
    artc::LuaEngine silent;
    if (!silent.Init(nullptr, artc::Ini{}, "android", 1280, 720)) return 4;
    silent.PauseAudio();
    silent.ResumeAudio();

    // [allsoundstop] must reset AudioChannels in lockstep with Audio::StopAll()
    // so snapshots and deterministic-clock IsPlaying() do not retain ghost tracks.
    {
        RecordingAudio rec;
        artc::AudioChannels sounds(rec);
        sounds.SetDeterministicClock(true);
        artc::LuaEngine lua;
        if (!lua.Init(nullptr, artc::Ini{}, "android", 1280, 720,
                      nullptr, &rec, &sounds)) return 5;
        if (!sounds.Play("bgm", "bgm_test.ogg", true, 1000, 0, 100.0)) return 6;
        if (!sounds.Play("0", "se_test.ogg", false, 800, 0, 100.0)) return 7;
        if (!sounds.IsPlaying("bgm") || !sounds.IsPlaying("0")) return 8;
        if (sounds.Snapshot().size() != 2) return 9;
        if (!lua.DoString("e:tag{'allsoundstop'}", "allsoundstop")) return 10;
        if (!sounds.Snapshot().empty()) {
            std::cerr << "allsoundstop left stale AudioChannels snapshot\n";
            return 11;
        }
        if (sounds.IsPlaying("bgm") || sounds.IsPlaying("0")) {
            std::cerr << "allsoundstop left AudioChannels reporting IsPlaying\n";
            return 12;
        }
    }

    std::cout << "audio ownership regressions passed\n";
}
