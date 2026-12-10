// lua_tags_audio.cpp — BGM / SE / voice playback tags.
//
// BGM uses one logical channel; SE/voice use numbered channels. The engine
// owns fades and crossfades; backends only output individual tracks.
// The 13 playback/stop/fade/pan names share one handler because their
// parameters (channel routing, time, gain) are computed from the same
// attribute set.
#include "script/lua_engine.h"
#include "audio/audio.h"
#include "audio/audio_channels.h"
#include "log/logger.h"
#include <algorithm>
#include <cstdlib>
#include <string>

namespace artc {

bool LuaEngine::TagAudio(const std::string &tag, TagAttrs &m) {
    if (!sounds_) return false;
    // Binary evidence (HENPRI.exe tag registry, ENGINE-REVERSE.md §1.5):
    // sfadein/sfadeout/sefadein/sefadeout are registered to the *same*
    // handler functions as splay/sstop/seplay/sestop, so they are the same
    // operation under two names - fold them before the name-driven dispatch.
    std::string op = tag;
    if (op == "sfadein") op = "splay";
    else if (op == "sfadeout") op = "sstop";
    else if (op == "sefadein") op = "seplay";
    else if (op == "sefadeout") op = "sestop";
    const bool bgm = op == "splay" || op == "sxfade" ||
                     op == "sstop" || op == "sfade" || op == "span";
    const bool play = op == "splay" || op == "sxfade" ||
                      op == "seplay" || op == "voplay" ||
                      op == "vbplay" || op == "bplay" || op == "s2play";
    const std::string channel = bgm ? "bgm" : (m.count("id") ? m.at("id") : "0");
    const int time = m.count("time") ? std::max(0, std::atoi(m.at("time").c_str())) : 0;
    const bool fade = op == "sfade" || op == "sefade";
    // Play/stop default the gain to full; a fade without `gain` targets 0 in
    // the original (it get's the attribute unconditionally -> atoi("") == 0),
    // i.e. "fade to silence", the opposite of our old 1000 default (0x1400e2fbf).
    const int gain = m.count("gain") ? std::atoi(m.at("gain").c_str()) :
                     (m.count("volume") ? std::atoi(m.at("volume").c_str()) :
                                          (fade ? 0 : 1000));
    const double now = NowMs();
    if (play) {
        // [seplay skippable=1] — a fast-forward skips it entirely rather than
        // firing every voice's sound effect (0x1400e35ba).
        if (op == "seplay" && EngineSkipping()) {
            const auto sk = m.find("skippable");
            if (sk != m.end() && sk->second != "0") return true;
        }
        if (m.count("file") && !m.at("file").empty()) {
            // loop is "present and not the one-byte string '0'"
            // (0x1400e241f): "2", "true" or any multi-byte value loop.
            const bool loop = m.count("loop")
                                  ? !(m.at("loop").size() == 1 && m.at("loop")[0] == '0')
                                  : bgm;
            sounds_->Play(channel, ResolvePackPath(m.at("file")),
                           loop, gain, time, now, op == "sxfade");
            // A play tag may carry `pan` as well (0x1400e26a7 / 0x1400e3861):
            // the original sets it right after the volume.
            const auto pan = m.find("pan");
            if (pan != m.end() && !pan->second.empty())
                sounds_->Pan(channel, std::atoi(pan->second.c_str()), 0, now);
        }
        return true;
    }
    if (op == "sstop" || op == "sestop") {
        sounds_->Stop(channel, time, now);
        // The original's natural-end callback is invoked by CSoundPlayer::Update
        // only; an explicit Stop never runs it (the callback stays in +0x50 but
        // the voice is dead), so a pending setonsoundfinish must be dropped.
        CancelSoundFinish(channel);
        return true;
    }
    if (op == "sfade" || op == "sefade") {
        sounds_->Fade(channel, gain, time, now);
        return true;
    }
    if (op == "span" || op == "sepan") {
        sounds_->Pan(channel, std::atoi(m["pan"].c_str()), time, now);
        return true;
    }
    return true;
}

bool LuaEngine::TagAllSoundStopRaw(lua_State *L) {
    (void)L;
    if (audio_) audio_->StopAll();
    if (sounds_) sounds_->Reset();
    onsoundfinish_.clear();
    soundfinish_seen_.clear();
    return true;
}

} // namespace artc
