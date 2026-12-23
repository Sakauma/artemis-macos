// lua_tags_nav.cpp — script-flow control, system save and host bridge.
//
// jump/call/stop/return drive the native runner through the host hooks;
// reset/exit terminate the flow; wait/wt gate the runner on time, input,
// animation or a specific voice; save/load/takess/savess persist and
// restore the engine state. The tail of the file holds the only tags of the
// engine's unimplemented list that this title's scripts name: the native
// bridge stub, external-browser handoff, the autosave flag and the dynamic
// [tag data="name,k,v,…"] dispatcher.
#include "script/lua_engine.h"
#include "script/native_modules.h"
#include "render/compositor.h"
#include "render/video_player.h"
#include "audio/audio_channels.h"
#include "util/save_storage.h"
#include "log/logger.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace artc {

bool LuaEngine::TagVideo(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    // The id attribute decides the branch: present = a video layer, absent =
    // the full-screen movie (0x1400e46b9). `loop` is "present and not the
    // one-byte string '0'" (0x1400e4e02) — not just "1".
    const bool fullscreen = m.find("id") == m.end();
    const std::string id = fullscreen ? "2147483647.artc_movie" : m["id"];
    // Full-screen playback is skipped entirely while the engine is skipping
    // (0x1400e46c2): a fast-forward must not block on a movie.
    if (fullscreen && EngineSkipping()) return true;
    auto loop_of = [&](const char *name) {
        const auto it = m.find(name);
        if (it == m.end() || it->second.empty()) return false;
        return !(it->second.size() == 1 && it->second[0] == '0');
    };
    const bool loop = loop_of("loop");
    if (m["file"].empty()) { videos_.erase(id); return true; }
    VideoDecoder::Source source;
    std::string file = ResolvePackPath(m["file"]);
    auto open_video = [&](const std::string &path, VideoDecoder::Source &out) {
        out = packs_ ? OpenPackVideoSource(*packs_, path) : VideoDecoder::Source{};
        return out && out->Size() > 0;
    };
    if (!open_video(file, source)) {
        // A layer video probes file -> file.mja -> file.ogv (0x1400e4a47/
        // 0x1400e4b24/0x1400e4c1c); the full-screen movie manager resolves
        // its own extensions.
        bool found = false;
        if (!fullscreen) {
            for (const char *ext : {".mja", ".ogv"}) {
                const std::string candidate = file + ext;
                if (open_video(candidate, source)) {
                    file = candidate;
                    Log(kLogInfo, "video: probed " + file);
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            Log(kLogError, "video: file not found: " + file);
            return true;
        }
    }
    // CTheora (HENPRI.exe 0x140015dae) automatically pairs layer videos with a
    // `<stem>_m.<ext>` luma-alpha companion (e.g. snow03.ogv + snow03_m.ogv).
    VideoDecoder::Source mask_source;
    if (!fullscreen) {
        const size_t slash = file.find_last_of("/\\");
        const size_t dot = file.find_last_of('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            const std::string mask_file = file.substr(0, dot) + "_m" + file.substr(dot);
            VideoDecoder::Source candidate;
            if (open_video(mask_file, candidate)) {
                mask_source = std::move(candidate);
                Log(kLogInfo, "video: alpha mask " + mask_file);
            }
        }
    }
    videos_.erase(id);
    // A same-id layer is deleted first, then registered fresh (0x1400e5338):
    // otherwise alpha/visible/clip from the previous video survive.
    if (!fullscreen) compositor_->DeleteLayerExact(id);
    if (!audio_) {
        Log(kLogError, "video: no audio backend available: " + file);
        return true;
    }
    auto player = std::make_unique<VideoPlayer>(*compositor_, *audio_);
    int gain = 1000;
    if (const auto volume = vars_.find("s.videovol"); volume != vars_.end()) {
        gain = std::atoi(volume->second.c_str());
    } else if (const auto sv = sysvals_.find("videovol"); sv != sysvals_.end()) {
        gain = std::atoi(sv->second.c_str());
    }
    gain = std::clamp(gain, 0, 1000);
    if (!player->Start(std::move(source), id, loop, fullscreen, gain, NowMs(),
                       std::move(mask_source))) {
        Log(kLogError, "video: decoder failed: " + file);
        return true;
    }
    videos_[id] = std::move(player);
    if (fullscreen) {
        compositor_->SetVideoSource(id + ".1", file, loop);
        compositor_->SetVideoCompanion(id + ".0");
    } else {
        compositor_->SetVideoSource(id, file, loop);
    }
    if (fullscreen) {
        video_wait_ = id;
        // skip defaults to 1: any input can end an un-annotated movie
        // (0x1400e470f, 0x1400e4954).
        video_skip_ = m.count("skip") ? std::atoi(m["skip"].c_str()) : 1;
        wait_accept_input_ = (video_skip_ != 0);
        SetWaiting(true);
    }
    Log(kLogInfo, "video: playing " + file + (fullscreen ? " fullscreen" : " layer=" + id));
    return true;
}

// Official wait semantics (spec/tag/script/wait.md): suspend the script
// until a user input (input=1/2) and/or the time (ms) elapses. `scenario`
// and trans_flag wait for active animation. The story page's separate click
// barrier is established by the `@` tag.
bool LuaEngine::TagWait(const std::string &tag, TagAttrs &m) {
    static const bool wait_trace = std::getenv("ARTC_WAIT_TRACE") != nullptr;
    if (wait_trace) {
        std::string d;
        for (const auto &kv : m) d += kv.first + "=" + kv.second + " ";
        Log(kLogInfo, "wait-trace: in [" + tag + "] {" + d + "} wait=" + std::to_string(IsWaiting()));
    }
    // `input=2` means "skip-mode only": the framework itself suppresses waits
    // while its skip flag is set (func.lua wait()), so reaching here with the
    // engine skip switch on means fast-forward — the wait does nothing
    // (0x1400cc0b1). Only `input=1` is click-skippable; 2/0/absent are not
    // (0x1400cc57c: the tail passes 1 only for "1", otherwise 4).
    const std::string in = m["input"];
    if (in == "2" && EngineSkipping()) return true;
    const bool click_skip = in == "1";
    // [wait video=…] — higher priority than scenario/time: hold until that
    // movie instance ends (0x1400cc358). A name with no live instance
    // completes at once, like the original's instance lookup.
    const auto video_it = m.find("video");
    if (video_it != m.end() && !video_it->second.empty()) {
        if (videos_.count(video_it->second)) {
            video_wait_ = video_it->second;
            video_skip_ = click_skip ? 1 : 0;
            wait_accept_input_ = click_skip;
            SetWaiting(true);
        }
        return true;
    }
    const std::string sc = m["scenario"];
    const bool after_trans = transition_wait_;
    if (!sc.empty() || after_trans) {
        // KrKr2-Next: tweens/transitions now run for real — hold the
        // runner for their remaining time (a tap still skips it).
        transition_wait_ = false;
        // A wait that follows [trans] is the kernel's wt: it holds the
        // script for the TRANSITION's remaining time, not for every
        // pending tween. Slow decorative tweens started under the trans
        // (e.g. a 150s background pan at a route intro) are meant to keep
        // running beneath the dialogue — waiting on max pending animation
        // serialized the whole intro behind the pan and locked input.
        double pending = 0;
        if (compositor_) {
            if (after_trans)
                pending = compositor_->TransitionRemainingMs(NowMs());
            else
                pending = std::max(
                    compositor_->PendingBlockingAnimationMs(NowMs()),
                    compositor_->PendingTextMs(NowMs()));
        }
        // [trans input=0] makes the transition unskippable; a wait that
        // names input=0 is unskippable too. Either way the flag is consumed.
        const bool input_ok = !transition_input_block_ && click_skip;
        transition_input_block_ = false;
        if (pending > 1)
            SetTimedWait(static_cast<int>(std::min(pending, 2147483647.0)), input_ok);
        return true;
    }
    int time = 0;
    const auto it = m.find("time");
    if (it != m.end()) time = std::atoi(it->second.c_str());
    const auto i0 = m.find("0");
    if (time == 0 && i0 != m.end()) time = std::atoi(i0->second.c_str());
    // KrKr2-Next: se=N waits for that voice to end (input may still skip).
    const std::string se = m["se"];
    if (!se.empty()) {
        if (sounds_ && sounds_->IsPlaying(se)) {
            wait_se_key_ = se;
            se_wait_ = true;
            SetWaiting(true);
            wait_accept_input_ = click_skip;
            if (time > 0) SetTimedWait(time, wait_accept_input_);
        } else if (time > 0) {
            SetTimedWait(time);
        }
        return true;
    }
    if (time > 0) {
        SetTimedWait(time, click_skip);
    } else {
        // `input` permits skipping an existing wait; it does not create
        // a click barrier. Framework wt() emits {wait,input=1}, sometimes
        // twice after a transition. The second must complete immediately
        // when there is no animation left. `@` establishes a click wait.
        const double pending = compositor_
            ? compositor_->PendingBlockingAnimationMs(NowMs()) : 0;
        // Wait for the pending animation, but let a click skip it (stock
        // Artemis behaviour). `wt0` is the framework's "hold until the tween
        // finishes" marker — the brand-logo intro depends on it — while
        // accept_input=false made every long tween look like a freeze.
        if (pending > 1)
            SetTimedWait(static_cast<int>(std::min(pending, 2147483647.0)), in != "0");
    }
    return true;
}

// A [stop]/[return] arriving as a tag (e.g. estag_call's final stop) halts
// the native runner through the host hook. The tag name ("stop" or
// "return") is passed so the host can distinguish the real engine's
// "stop → 停机等待 eqtag 排水" (pause, don't pop while a wait is queued)
// from a [return] (always pops the frame).
bool LuaEngine::TagStopReturn(const std::string &tag, TagAttrs &m) {
    if (tag == "stop" && auto_stop_stop_) SetAutoMode(false);
    // Engine-level autosave: [autosave allow=2] makes a [stop] write the
    // engine snapshot to autosave.dat (0x1400c7b97-0x1400c7bbc). Our snapshot
    // is the ARCV checkpoint (scene/flow/audio), not the original BOWS VM blob;
    // the destination file name matches.
    if (tag == "stop" && autosave_state_ == 2 && !save_dir_.empty() && !saving_) {
        if (SaveSnapshot("autosave.dat"))
            Log(kLogInfo, "stop: engine autosave written");
        else
            Log(kLogWarn, "stop: engine autosave failed");
    }
    if (!stop_handler_) return false;
    stop_handler_(tag);
    return true;
}

// estag chains are driven by `call system/script.asb label=estagNN` tags
// (estag("...") → e:tag{"call", ...}); nesting chains use the runner
// call-stack (estag_call chains start inside each other — e.g. uitrans
// starts its own mid-way).
bool LuaEngine::TagJump(const std::string &tag, TagAttrs &m) {
    if (!jump_handler_ || m["file"].empty()) return false;
    jump_handler_(ResolvePackPath(m["file"]), m["label"]);
    return true;
}

bool LuaEngine::TagCall(const std::string &tag, TagAttrs &m) {
    if (!call_handler_ || m["file"].empty()) return false;
    call_handler_(ResolvePackPath(m["file"]), m["label"]);
    return true;
}

// reset = engine reboot (official spec: 重启引擎). The language-selection
// flow ends with estag{uitrans, syssave, reset}: after the player picks a
// language the engine restarts so the boot chain re-runs with the new
// config. syssave() only *queues* the [save] tag (eqtag) — a reboot would
// drop that queue, so flush the variable bank to disk first.
bool LuaEngine::TagReset(const std::string &tag, TagAttrs &m) {
    SaveSystemData();
    RequestReset();
    return true;
}

// [exit] — title exit dialog YES → sv.go_exit → ui.asb *go_exit → engine
// terminates the process (host loop + Android activity finish).
bool LuaEngine::TagExit(const std::string &tag, TagAttrs &m) {
    RequestExit();
    return true;
}

// [save] — the framework's syssave() ends with eqtag{"save"}: persist the
// script variable bank (fsave_pluto values) to disk so a [reset] reboot
// can restore them (language config, system data, …).
bool LuaEngine::TagSave(const std::string &tag, TagAttrs &m) {
    if(m.count("file") && !m.at("file").empty())SaveSnapshot(m.at("file"));
    else SaveSystemData();
    return true;
}

bool LuaEngine::TagLoad(const std::string &tag, TagAttrs &m) {
    if (m.count("file")) {
        if (LoadSnapshot(m.at("file"))) return true;
        // Load failed: when `type` is present the original hands the same
        // attrs to the trans handler (0x1400ca732 → 0x1400e10c0), i.e. it
        // still runs the requested transition instead of doing nothing.
        if (m.count("type")) {
            TagTrans("trans", m);
            return true;
        }
        return true;
    }
    return true;
}

bool LuaEngine::TagTakeSs(const std::string &tag, TagAttrs &m) {
    save_image_={};
    if(!compositor_ || !compositor_->Snapshot(save_image_))
        Log(kLogWarn,"takess: no retained scene to capture");
    return true;
}

bool LuaEngine::TagSaveSs(const std::string &tag, TagAttrs &m) {
    auto file=m["file"];
    if(file.empty()) {Log(kLogError,"savess: missing file");return true;}
    // ".png" is appended only when the name has no extension at all
    // (0x1400e205d): "thumb" -> "thumb.png", "thumb.jpg" stays as given.
    const auto slash = file.find_last_of("/\\");
    const auto dot = file.find_last_of('.');
    const bool has_extension = dot != std::string::npos &&
                               (slash == std::string::npos || dot > slash);
    if (!has_extension) file += ".png";
    // The original reads the size with atoi (0x1400e1da7/0x1400e1e5b):
    // "256.5" means 256, and only <= 0 is rejected.
    auto dimension=[&](const char* name,int fallback) {
        auto p=m.find(name);if(p==m.end())return fallback;
        if(p->second.empty()) return fallback;
        const int n=std::atoi(p->second.c_str());
        return n>0 && n<=8192 ? n : 0;
    };
    // Missing width/height fall back to the engine window/stage size (the
    // original reads the window object's +0x108/+0x10c), not to the raw
    // captured pixels: with ARTC_RENDER_SCALE>1 the capture is supersampled
    // but the save thumbnail keeps the game/window dimensions.
    const int default_w = compositor_ ? compositor_->StageWidth() : save_image_.width;
    const int default_h = compositor_ ? compositor_->StageHeight() : save_image_.height;
    const int width=dimension("width",default_w),height=dimension("height",default_h);
    const auto path=SavePath(save_dir_,file);std::vector<uint8_t> png;
    if(path.empty() || !save_image_.EncodePng(width,height,png) || !WriteSaveFile(path,png))
        Log(kLogError,"savess: cannot save scene thumbnail "+file);
    else Log(kLogInfo,"savess: wrote "+file+" "+std::to_string(width)+"x"+std::to_string(height));
    return true;
}

// [wt] waits for running tweens/transitions.
bool LuaEngine::TagWt(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    const double pending = compositor_->PendingBlockingAnimationMs(NowMs());
    if (pending > 1) SetTimedWait(static_cast<int>(std::min(pending, 2147483647.0)));
    return true;
}

// Recognized engine-informational / config tags: the framework owns their
// UI, so store nothing and let the script continue instead of dispatching
// them as unknown.
bool LuaEngine::TagNoOp(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    return true;
}

// ---- host bridge / dynamic dispatch -------------------------------------
//
// These four are the only members of ENGINE-REVERSE.md §4.1's "still
// unimplemented" list that the scripts of this title actually name: the full
// 1.4k-file script corpus has 15 `callnative`, 3 `autosave`, 3 `openbrowser`
// and 1 `tag` call site (the other 17 tags: zero, including the fade
// variants, avoid, slider and uidel). See ENGINE-REVERSE.md §5.

// [callnative module=… method=… param=… result=…] — the original loads a
// Windows DLL (this title ships iarsys64.dll for its window toolkit and DRM
// API) and calls one exported method, storing the answer in the script
// variable named by `result`. A portable host has no such bridge, so the tag
// answers what the original answers when the module cannot be loaded: an
// empty string. system/image/boot.lua branches on `ver == ""` and already
// takes that path today (an unset `t.tmp` reads as "" through l_var), so this
// handler makes the behaviour explicit and observable instead of incidental.
namespace {

// Canonical registry key for [callnative]: lowercase basename with optional
// trailing ".dll" stripped so Register/Unregister/Find/warning-dedup treat
// "iarsys64.dll", "IARSYS64", and "dll\\iarsys64.dll" identically.
std::string CanonicalNativeModuleKey(const std::string &dll_name) {
    std::string key = NormalizeNativeModuleName(dll_name);
    if (key.size() > 4 && key.compare(key.size() - 4, 4, ".dll") == 0)
        key.erase(key.size() - 4);
    return key;
}

} // namespace

void LuaEngine::RegisterNativeModule(const std::string &dll_name,
                                     NativeModuleHandler handler) {
    const std::string key = CanonicalNativeModuleKey(dll_name);
    if (key.empty()) return;
    if (!handler) {
        native_modules_.erase(key);
        return;
    }
    native_modules_[key] = std::move(handler);
}

void LuaEngine::UnregisterNativeModule(const std::string &dll_name) {
    const std::string key = CanonicalNativeModuleKey(dll_name);
    if (key.empty()) return;
    native_modules_.erase(key);
}

const LuaEngine::NativeModuleHandler *
LuaEngine::FindNativeModule(const std::string &dll_name) const {
    const std::string key = CanonicalNativeModuleKey(dll_name);
    if (key.empty()) return nullptr;
    const auto it = native_modules_.find(key);
    return it != native_modules_.end() ? &it->second : nullptr;
}

bool LuaEngine::HasNativeModule(const std::string &dll_name) const {
    return FindNativeModule(dll_name) != nullptr;
}

bool LuaEngine::TagCallNative(const std::string &tag, TagAttrs &m) {
    const std::string module = m["module"], method = m["method"];
    const std::string param = m["param"];
    const std::string result = m["result"];
    if (const NativeModuleHandler *handler = FindNativeModule(module)) {
        const std::string answer = (*handler)(method, param);
        if (!result.empty()) vars_[result] = answer;
        return true;
    }
    if (native_call_handler_) {
        const std::string answer = native_call_handler_(module, method, param);
        if (!result.empty()) vars_[result] = answer;
        return true;
    }
    if (!result.empty()) vars_[result] = "";
    const std::string norm = CanonicalNativeModuleKey(module);
    const std::string warn_key = norm.empty() ? ("!" + method) : norm;
    if (callnative_seen_.insert(warn_key).second) {
        Log(kLogWarn, "callnative: unknown native module '" + module +
                          "' (first method: '" + method + "') -> \"\"");
    }
    return true;
}

// [openbrowser url=…] — the original asks the OS to open the URL (the
// framework uses it for the DMM auth page, the tweet button and a configured
// keyconfig link). The engine never navigates itself: a host that can open
// links installs SetBrowserHandler; otherwise the request is dropped.
bool LuaEngine::TagOpenBrowser(const std::string &tag, TagAttrs &m) {
    const auto it = m.find("url");
    if (it == m.end() || it->second.empty()) return false;
    if (browser_handler_) {
        browser_handler_(it->second);
        return true;
    }
    Log(kLogInfo, "openbrowser: no host browser hook, ignoring " + it->second);
    return true;
}

// [autosave allow=0/1] — switches the engine-native autosave. In the original
// that autosave is a VM-level snapshot written to savedata/autosave.dat; no
// script in this title ever reads that file, because the game's own autosave
// is framework-level (system/adv/fsave.lua sv.autosave → ordinary save slots
// through the [save] tag). The flag is tracked here so the state is not lost
// and the tag stops being an unknown no-op; producing the snapshot file
// itself waits for a VM-state writer, which is still out of scope
// (ENGINE-REVERSE.md §4.3).
bool LuaEngine::TagAutoSave(const std::string &tag, TagAttrs &m) {
    const auto it = m.find("allow");
    if (it == m.end()) return true;
    // Binary evidence (HENPRI.exe 0x1400ca2d0): the handler takes allow's
    // single byte and stores mode 0/1/2 into the engine context - it is a
    // three-valued switch, not a boolean. Any other value leaves it unchanged.
    const std::string &v = it->second;
    int mode = -1;
    if (v == "0") mode = 0;
    else if (v == "1") mode = 1;
    else if (v == "2") mode = 2;
    if (mode < 0 || mode == autosave_state_) return true;
    autosave_state_ = mode;
    Log(kLogInfo, std::string("autosave: engine-native autosave allow=") + v +
                      " (framework-owned in this title)");
    return true;
}

// [skip allow=..] / [skip unread=..] — the engine's skip switch. The original
// handler (HENPRI.exe 0x1400d4700) stores allow in ctx+0x48 (default on) and
// unread in ctx+0x35b0, and allow=0 additionally forces the command/control
// skip flags off, publishing s.status.commandskip / s.status.controlskip.
// It does not advance anything itself: the message loop polls IsSkipping().
bool LuaEngine::TagSkip(const std::string &tag, TagAttrs &m) {
    const auto off = [](const std::string &v) { return v.size() == 1 && v[0] == '0'; };
    if (m.count("allow")) skip_allowed_ = !off(m.at("allow"));
    if (m.count("unread")) skip_unread_ = !off(m.at("unread"));
    // [skip allow=1] only permits skipping; it does NOT engage command skip.
    // Only [skip allow=0] forces command skip and control skip off and fires
    // their *out events if they were active (HENPRI.exe 0x1400d4700).
    if (m.count("allow") && !skip_allowed_) {
        skip_mode_ = false;
        SetCommandSkip(false);
        if (control_skip_) {
            control_skip_ = false;
            sysvals_["status.controlskip"] = "0";
            const auto it = named_events_.find("oncontrolskipout");
            const std::vector<std::pair<std::string, std::string>> attrs =
                it == named_events_.end()
                    ? std::vector<std::pair<std::string, std::string>>{}
                    : it->second;
            FireTagEvent("setoncontrolskipout", attrs);
        }
    }
    return true;
}

// [voice …] plays like [seplay] and additionally records the tag for a later
// replay; [/voice] only closes that record (HENPRI.exe 0x1400e4520 calls the
// seplay handler first, 0x1400e45a0 is the record-only path). The record
// table has no reader we could identify, so only the audible half is
// implemented here and the replay half is deliberately absent.
bool LuaEngine::TagVoice(const std::string &tag, TagAttrs &m) {
    return TagAudio("seplay", m);
}

// [unison pass=.. id=.. appname=.. server=.. file=..] — the original syncs a
// file with a server: `?mode=info` / `?mode=down` GETs plus a multipart POST
// upload over a raw socket (handler 0x1400ca760 → 0x1401435c0). There is no
// network stack in this engine and the script contract is the s.result
// variable, so report failure and never open a socket.
bool LuaEngine::TagUnison(const std::string &tag, TagAttrs &m) {
    const std::string key = m["server"] + "|" + m["file"];
    if (unison_seen_.insert(key).second)
        Log(kLogInfo, "unison: no network on this host, refusing " + key);
    sysvals_["result"] = "";
    return true;
}

// [tag data="name,key,value,…"] — the engine's dynamic dispatch: the string
// describes another tag. system/ui.asb *calltag uses it ([tag
// data="$t.tagtext"]), which is how the framework's string-configured buttons
// invoke a tag. Values are positional pairs; a name with no pairs is a bare
// call. Dispatch goes through the same e:tag bridge as a script-level call
// (filter included) so framework-registered handlers behave identically.
bool LuaEngine::TagTag(const std::string &tag, TagAttrs &m) {
    const auto it = m.find("data");
    if (it == m.end() || it->second.empty()) return false;
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= it->second.size()) {
        const size_t end = it->second.find(',', start);
        parts.push_back(it->second.substr(
            start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (parts.empty() || parts[0].empty()) return false;
    // A dynamic call may reach [tag] again; four levels is far beyond the
    // framework's usage and stops a malformed string from recursing forever.
    if (dynamic_tag_depth_ >= 4) {
        Log(kLogWarn, "tag: dynamic tag nesting too deep, ignoring " + parts[0]);
        return true;
    }
    std::vector<std::pair<std::string, std::string>> attrs;
    for (size_t i = 1; i + 1 < parts.size(); i += 2)
        attrs.emplace_back(parts[i], parts[i + 1]);
    ++dynamic_tag_depth_;
    const bool ok = DispatchTag(parts[0], attrs, true);
    --dynamic_tag_depth_;
    return ok;
}

} // namespace artc
