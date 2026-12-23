// host_bridge_regressions.cpp — the four unimplemented engine tags that this
// title's scripts actually name.
//
// ENGINE-REVERSE.md §5 counts call sites across the whole script corpus:
// callnative 15, autosave 3, openbrowser 3, tag 1, and zero for the other 17
// entries of the old "unimplemented" list. These tests pin the semantics of
// the four handlers:
//   * callnative answers "" (the original's "module cannot be loaded" answer)
//     and writes it into the variable named by `result`;
//   * openbrowser hands the URL to the host hook and drops it without one;
//   * autosave tracks allow=0/1 without writing a snapshot;
//   * tag dispatches the tag described by its data string.
// Fixtures are synthetic: a generated pf8 pack with a system.ini only.

#include "audio/audio.h"
#include "audio/audio_channels.h"
#include "config/ini.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include "pack/sha1.h"
#include "render/compositor.h"
#include "save/native_save.h"
#include "script/asb_parser.h"
#include "script/lua_engine.h"
#include "script/native_modules.h"
#include "util/save_storage.h"
#include <zlib.h>

#include <chrono>
#include <thread>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void Put32(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

struct FileSpec { std::string name; std::string data; };

std::vector<uint8_t> BuildPack(const std::vector<FileSpec> &files) {
    std::vector<uint8_t> records;
    for (const auto &f : files) {
        Put32(records, (uint32_t)f.name.size());
        records.insert(records.end(), f.name.begin(), f.name.end());
        Put32(records, 0);
        Put32(records, 0);
        Put32(records, (uint32_t)f.data.size());
    }
    const uint32_t index_size = (uint32_t)records.size() + 4;
    const uint32_t data_start = 7 + index_size;
    std::vector<uint8_t> data;
    size_t record_pos = 0;
    for (const auto &f : files) {
        const uint32_t off = data_start + (uint32_t)data.size();
        const size_t field = record_pos + 4 + f.name.size() + 4;
        records[field + 0] = off & 0xFF;
        records[field + 1] = (off >> 8) & 0xFF;
        records[field + 2] = (off >> 16) & 0xFF;
        records[field + 3] = (off >> 24) & 0xFF;
        data.insert(data.end(), f.data.begin(), f.data.end());
        record_pos += 4 + f.name.size() + 12;
    }
    std::vector<uint8_t> hashed;
    Put32(hashed, (uint32_t)files.size());
    hashed.insert(hashed.end(), records.begin(), records.end());
    std::vector<uint8_t> key(20);
    artc::Sha1(hashed.data(), hashed.size(), key.data());
    size_t offset = 0;
    for (const auto &f : files) {
        for (size_t i = 0; i < f.data.size(); ++i)
            data[offset + i] ^= key[i % key.size()];
        offset += f.data.size();
    }
    std::vector<uint8_t> out;
    out.push_back('p'); out.push_back('f'); out.push_back('8');
    Put32(out, index_size);
    Put32(out, (uint32_t)files.size());
    out.insert(out.end(), records.begin(), records.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

// Minimal Audio backend: enough for AudioChannels to track what is playing.
class SilentAudio : public artc::Audio {
public:
    bool Play(const std::string &key, const std::string &file, bool loop, int gain) override {
        playing_[key] = true;
        last_gain = gain;
        last_loop = loop;
        played_files.push_back(file);
        return true;
    }
    void Stop(const std::string &key) override { playing_.erase(key); }
    bool IsPlaying(const std::string &key) const override {
        const auto it = playing_.find(key);
        return it != playing_.end() && it->second;
    }
    void SetVolume(const std::string &, int gain) override { last_gain = gain; }
    void SetPan(const std::string &, int pan) override { last_pan = pan; }
    int last_gain = -1;   // last gain handed to the backend
    bool last_loop = false;   // loop flag handed to the backend
    int last_pan = 0;         // last pan handed to the backend
    std::vector<std::string> played_files;   // every file the backend was asked for

private:
    std::map<std::string, bool> playing_;
};

// Scriptable text-input backend for the [ime] contract tests.
class FakeTextInput : public artc::LuaEngine::TextInputBackend {
public:
    void Open(const artc::LuaEngine::TextInputRequest &r) override {
        request = r; ++opens; text = r.initial; committed = false; closed = false;
    }
    void SetRect(const artc::LuaEngine::TextInputRequest &r) override {
        request = r; ++rect_calls;
    }
    artc::LuaEngine::TextInputState Poll() override {
        artc::LuaEngine::TextInputState st;
        st.text = text; st.committed = committed; st.closed = closed;
        return st;
    }
    void Close() override { ++closes; }
    artc::LuaEngine::TextInputRequest request;
    std::string text;
    bool committed = false, closed = false;
    int opens = 0, closes = 0, rect_calls = 0;
};

} // namespace

std::vector<uint8_t> MakeTga(int w, int h) {
    std::vector<uint8_t> t(18 + (size_t)w * h * 4, 0);
    t[2] = 2;                       // uncompressed true-colour
    t[12] = (uint8_t)(w & 0xFF); t[13] = (uint8_t)(w >> 8);
    t[14] = (uint8_t)(h & 0xFF); t[15] = (uint8_t)(h >> 8);
    t[16] = 32; t[17] = 0x28;       // 32bpp, top-left origin
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        t[18 + i * 4 + 0] = 0x40;   // B
        t[18 + i * 4 + 1] = 0x80;   // G
        t[18 + i * 4 + 2] = 0xC0;   // R
        t[18 + i * 4 + 3] = 0xFF;   // A
    }
    return t;
}

int main() {
    const fs::path dir = fs::temp_directory_path() /
                         ("artc_host_bridge_" +
                          std::to_string(std::chrono::steady_clock::now()
                                             .time_since_epoch().count()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string pack_path = (dir / "root.pfs").string();
    {
        const auto track_tga = MakeTga(64, 8);
        const auto knob_tga = MakeTga(8, 8);
        std::vector<uint8_t> bytes = BuildPack({
            {"system.ini", "[WINDOWS]\nWIDTH=1280\nHEIGHT=720\n"},
            {"track.tga", std::string(track_tga.begin(), track_tga.end())},
            {"knob.tga", std::string(knob_tga.begin(), knob_tga.end())},
            // [debugreload] hot reload: one load-time Lua chunk bumps a global.
            {"reload.iet", "*start\n[lua]\nreload_count = (reload_count or 0) + 1\n"
                           "[/lua]\n[stop]\n"},
            // [calllua] native lines run through the framework tag filter
            // before the runner executes them (0x1400c5e75).
            {"filter.iet", "*start\n[calllua function=\"nativeFn\"]\n"
                           "[calllua function=\"nativeFn\"]\n[stop]\n"},
        });
        std::ofstream out(pack_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  (std::streamsize)bytes.size());
    }

    artc::PackManager packs;
    Check(packs.OpenChain(pack_path, {}), "open synthetic pack");
    artc::Ini ini;
    std::vector<uint8_t> ini_bytes;
    if (packs.Read("system.ini", ini_bytes))
        ini.Parse(std::string(ini_bytes.begin(), ini_bytes.end()));

    SilentAudio audio_out;
    artc::LuaEngine lua;
    Check(lua.Init(&packs, ini, "windows", 1280, 720), "lua init");

    // ---- callnative: the "no native module" answer, stored in `result` ----
    {
        Check(lua.DispatchTag("callnative",
                              {{"module", "iarsys64.dll"},
                               {"method", "GetDllVersion"},
                               {"result", "t.tmp"}},
                              false),
              "callnative dispatches");
        Check(lua.DoString("assert(e:var('t.tmp') == '', "
                           "'callnative result is ' .. tostring(e:var('t.tmp')))",
                           "check-callnative"),
              "callnative stores an empty result in the named variable");
        // No `result` attribute (the DLL-less boots call it this way too) must
        // not touch any variable or crash.
        Check(lua.DispatchTag("callnative",
                              {{"module", "iarsys64.dll"}, {"method", "initialize"},
                               {"param", "path=/tmp/"}},
                              false),
              "callnative without result dispatches");
        // Repeated calls stay quiet in the log: one notice per module!method.
        Check(lua.DispatchTag("callnative",
                              {{"module", "iarsys64.dll"},
                               {"method", "GetDllVersion"},
                               {"result", "t.tmp"}},
                              false),
              "callnative is idempotent");
    }

    // ---- openbrowser: host hook receives the URL, otherwise it is dropped --
    {
        std::string opened;
        lua.SetBrowserHandler([&opened](const std::string &url) { opened = url; });
        Check(lua.DispatchTag("openbrowser", {{"url", "https://example.com/a?b=1"}},
                              false),
              "openbrowser dispatches");
        Check(opened == "https://example.com/a?b=1",
              "openbrowser hands the URL to the host hook");
        opened.clear();
        Check(lua.DispatchTag("openbrowser", {{"url", ""}}, false),
              "openbrowser with an empty url still dispatches");
        Check(opened.empty(), "openbrowser ignores an empty url");
        lua.SetBrowserHandler(nullptr);
        Check(lua.DispatchTag("openbrowser", {{"url", "https://example.com/b"}},
                              false),
              "openbrowser without a host hook dispatches");
    }

    // ---- autosave: three-valued allow (binary evidence), no snapshot file --
    // HENPRI.exe 0x1400ca2d0 compares allow's single byte against '0'/'1'/'2'
    // and stores 0/1/2 in the engine context; anything else leaves it alone.
    {
        Check(lua.autosave_state() == 0, "autosave starts at mode 0");
        Check(lua.DispatchTag("autosave", {{"allow", "1"}}, false),
              "autosave allow=1 dispatches");
        Check(lua.autosave_state() == 1, "autosave allow=1 selects mode 1");
        Check(lua.DispatchTag("autosave", {{"allow", "2"}}, false),
              "autosave allow=2 dispatches");
        Check(lua.autosave_state() == 2, "autosave allow=2 selects mode 2");
        Check(lua.DispatchTag("autosave", {{"allow", "0"}}, false),
              "autosave allow=0 dispatches");
        Check(lua.autosave_state() == 0, "autosave allow=0 returns to mode 0");
        Check(lua.DispatchTag("autosave", {{"allow", "7"}}, false),
              "autosave with an unknown allow dispatches");
        Check(lua.autosave_state() == 0, "autosave ignores an unknown allow");
        Check(lua.DispatchTag("autosave", {}, false), "autosave without allow");
        Check(lua.autosave_state() == 0, "autosave without allow keeps the state");
    }

    // ---- /font pops the style [font] pushed (registry 0x1400cd850) --------
    // The framework wraps temporary spans in font … /font (message.lua does it
    // for the read-name colour). Without the pop the colour leaks into the
    // next name on the same slot.
    {
        artc::Compositor compositor;
        artc::LuaEngine text_lua;
        Check(text_lua.Init(&packs, ini, "windows", 1280, 720, &compositor),
              "lua init with a compositor");
        Check(text_lua.DispatchTag("chgmsg", {{"id", "name"}}, false),
              "chgmsg selects the name slot");
        Check(text_lua.DispatchTag("font", {{"color", "FF0000"}}, false),
              "font sets a colour");
        const auto *a = text_lua.font_attrs("name");
        Check(a && a->count("color") && a->at("color") == "FF0000",
              "font stores the colour on the slot");
        Check(text_lua.DispatchTag("/font", {}, false), "/font dispatches");
        const auto *b = text_lua.font_attrs("name");
        Check(!b || !b->count("color"), "/font pops the colour");
        // stack=0 means "do not push": the frame from the previous font tag is
        // still the top, so the pop restores the state before that tag (no
        // colour) instead of the intermediate green.
        Check(text_lua.DispatchTag("font", {{"color", "00FF00"}}, false),
              "font sets a second colour");
        Check(text_lua.DispatchTag("font", {{"color", "0000FF"}, {"stack", "0"}},
                                   false),
              "font with stack=0 does not push");
        Check(text_lua.DispatchTag("/font", {}, false), "/font pops");
        const auto *c = text_lua.font_attrs("name");
        Check(!c || !c->count("color"),
              "stack=0 leaves the earlier frame as the pop target");
    }

    // ---- skip: engine-level switch, no advancing --------------------------
    {
        Check(lua.DispatchTag("skip", {{"allow", "0"}}, false), "skip allow=0");
        Check(lua.DoString("assert(e:var('s.status.commandskip') == '0', "
                           "'commandskip=' .. tostring(e:var('s.status.commandskip')))",
                           "check-commandskip"),
              "skip allow=0 forces commandskip off");
        Check(lua.DispatchTag("skip", {{"allow", "1"}}, false), "skip allow=1");
        Check(lua.DispatchTag("skip", {{"unread", "1"}}, false), "skip unread=1");
    }

    // ---- exec command=skip: the framework's other skip switch ------------
    // system/script.asb / mainloop.lua write exec{command="skip", mode=0/1}
    // to start and stop engine skipping; a missing mode toggles (0x1400d55b8).
    {
        Check(lua.DispatchTag("exec", {{"command", "skip"}, {"mode", "0"}}, false),
              "exec skip mode=0");
        Check(lua.DoString("assert(e:var('s.status.commandskip') == '0', 'cs=' .. "
                           "tostring(e:var('s.status.commandskip')))",
                           "check-exec-skip-off"),
              "exec skip mode=0 clears commandskip");
        Check(lua.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false),
              "exec skip mode=1");
        Check(lua.DoString("assert(e:var('s.status.commandskip') == '1', 'cs=' .. "
                           "tostring(e:var('s.status.commandskip')))",
                           "check-exec-skip-on"),
              "exec skip mode=1 sets commandskip");
        Check(lua.DispatchTag("exec", {{"command", "skip"}}, false),
              "exec skip without mode toggles");
        Check(lua.DoString("assert(e:var('s.status.commandskip') == '0', 'cs=' .. "
                           "tostring(e:var('s.status.commandskip')))",
                           "check-exec-skip-toggle"),
              "exec skip without mode toggled the state off");
        // Window commands stay with the host: the tag falls through to the
        // Lua-global fallback (no function) and changes no skip state.
        Check(lua.DispatchTag("exec", {{"command", "fullscreen"}}, false),
              "exec fullscreen dispatches without a handler");
        Check(lua.DoString("assert(e:var('s.status.commandskip') == '0', 'cs=' .. "
                           "tostring(e:var('s.status.commandskip')))",
                           "check-exec-fullscreen"),
              "exec fullscreen does not touch the skip state");
    }

    // ---- voice / /voice: seplay plus an (unused) replay record ------------
    {
        artc::AudioChannels sounds2(audio_out);
        artc::LuaEngine voice_lua;
        Check(voice_lua.Init(&packs, ini, "windows", 1280, 720, nullptr,
                             &audio_out, &sounds2),
              "lua init for voice");
        Check(voice_lua.DispatchTag("voice", {{"id", "3"}, {"file", ":se/v.ogg"},
                                              {"time", "0"}}, false),
              "voice dispatches");
        Check(sounds2.IsPlaying("3"), "voice plays the SE like seplay");
        Check(voice_lua.DispatchTag("/voice", {}, false), "/voice is inert");
        Check(sounds2.IsPlaying("3"), "/voice does not stop the voice");
    }

    // ---- unison: network refused, script contract answered ---------------
    {
        Check(lua.DispatchTag("unison", {{"server", "example.com"},
                                         {"file", "save.dat"}}, false),
              "unison dispatches");
        Check(lua.DoString("assert(e:var('s.result') == '', "
                           "'s.result=' .. tostring(e:var('s.result')))",
                           "check-unison"),
              "unison answers an empty result without a network");
    }

    // ---- lytween completion: delete / calllua handler --------------------
    // HENPRI.exe 0x1400dd02c–0x1400dd14a: a tween may carry `delete` (remove
    // the layer when it ends) or handler=calllua+function. We used to drop
    // both, so `delete` temporary layers stayed in the scene.
    {
        artc::Compositor comp;
        artc::LuaEngine tw;
        Check(tw.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for tween");
        Check(tw.DispatchTag("lyc", {{"id", "tmp"}, {"width", "4"},
                                     {"height", "4"}, {"color", "ff000000"}},
                             false),
              "lyc creates the temp layer");
        Check(tw.DispatchTag("lytween", {{"id", "tmp"}, {"param", "alpha"},
                                         {"from", "255"}, {"to", "0"},
                                         {"time", "0"}, {"delete", "1"}},
                             false),
              "lytween with delete dispatches");
        comp.Update(1000.0);
        tw.RunEnterFrame();
        Check(!comp.GetLayerInfo("tmp").found, "delete=1 removed the layer");
        // handler=calllua must reach the Lua function with the tween's attrs.
        Check(tw.DoString("tweenDone = nil; tweenExtra = nil\n"
                          "function onTweenDone(e, p) tweenDone = p.id; "
                          "tweenExtra = p.c end",
                          "define-tween-handler"),
              "define the completion handler");
        Check(tw.DispatchTag("lyc", {{"id", "tmp2"}, {"width", "4"},
                                     {"height", "4"}, {"color", "ff000000"}},
                             false),
              "lyc creates the second layer");
        Check(tw.DispatchTag("lytween", {{"id", "tmp2"}, {"param", "alpha"},
                                         {"from", "255"}, {"to", "0"},
                                         {"time", "0"}, {"handler", "calllua"},
                                         {"function", "onTweenDone"}, {"c", "17"}},
                             false),
              "lytween with a handler dispatches");
        comp.Update(2000.0);
        tw.RunEnterFrame();
        Check(tw.DoString("assert(tweenDone == 'tmp2', 'done=' .. tostring(tweenDone))",
                          "check-tween-handler"),
              "the completion handler ran with the tween's id");
        Check(tw.DoString("assert(tweenExtra == '17', 'c=' .. tostring(tweenExtra))",
                          "check-tween-extra"),
              "the completion event carries the whole tag table");
        // lytweendel cancels through the same path that fires the completion.
        Check(tw.DoString("tweenDone = nil", "reset-tween-handler"), "reset marker");
        Check(tw.DispatchTag("lyc", {{"id", "tmp3"}, {"width", "4"},
                                     {"height", "4"}, {"color", "ff000000"}},
                             false),
              "lyc creates the third layer");
        Check(tw.DispatchTag("lytween", {{"id", "tmp3"}, {"param", "alpha"},
                                         {"from", "255"}, {"to", "0"},
                                         {"time", "5000"}, {"handler", "calllua"},
                                         {"function", "onTweenDone"}},
                             false),
              "long tween with a handler");
        Check(tw.DispatchTag("lytweendel", {{"id", "tmp3"}}, false),
              "lytweendel cancels the tween");
        tw.RunEnterFrame();
        Check(tw.DoString("assert(tweenDone == 'tmp3', 'done=' .. tostring(tweenDone))",
                          "check-cancel-handler"),
              "lytweendel fired the completion handler");
        Check(comp.GetLayerInfo("tmp3").found, "cancel without delete kept the layer");
    }


    // ---- chgmsg: stack=0 does not push; /chgmsg on an empty stack is inert
    // HENPRI.exe 0x1400d1b62: only a single-byte "0" suppresses the push;
    // 0x1400d1ffd: an empty stack is a logged no-op, not a reset to "".
    {
        artc::Compositor comp;
        artc::LuaEngine msg;
        Check(msg.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for chgmsg");
        Check(msg.DispatchTag("chgmsg", {{"id", "A"}}, false), "chgmsg A");
        Check(msg.DispatchTag("chgmsg", {{"id", "B"}}, false), "chgmsg B");
        Check(msg.DispatchTag("chgmsg", {{"id", "C"}, {"stack", "0"}}, false),
              "chgmsg C stack=0");
        Check(msg.DoString("assert(e:var('s.current_message_layer') == 'C', 'l=' .. "
                           "tostring(e:var('s.current_message_layer')))",
                           "check-layer-c"),
              "stack=0 still selects the new layer");
        Check(msg.DispatchTag("/chgmsg", {}, false), "/chgmsg");
        Check(msg.DoString("assert(e:var('s.current_message_layer') == 'A', 'l=' .. "
                           "tostring(e:var('s.current_message_layer')))",
                           "check-layer-a"),
              "/chgmsg popped B's frame, not C's (C never pushed)");
        Check(msg.DispatchTag("/chgmsg", {}, false), "/chgmsg again");
        Check(msg.DispatchTag("/chgmsg", {}, false), "/chgmsg on an empty stack");
        Check(msg.DoString("assert(e:var('s.current_message_layer') == '', 'l=' .. "
                           "tostring(e:var('s.current_message_layer')))",
                           "check-layer-root"),
              "the empty-stack /chgmsg kept the current layer");
    }

    // ---- audio loop semantics: present and not the one-byte "0" ---------
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine au;
        Check(au.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for audio loop");
        Check(au.DispatchTag("splay", {{"file", ":bgm/x.ogg"}, {"loop", "2"}}, false),
              "splay loop=2");
        Check(out.last_loop, "a multi-byte loop value loops");
        Check(au.DispatchTag("splay", {{"file", ":bgm/y.ogg"}, {"loop", "0"}}, false),
              "splay loop=0");
        Check(!out.last_loop, "the one-byte value 0 does not loop");
        Check(au.DispatchTag("seplay", {{"id", "7"}, {"file", ":se/z.ogg"}}, false),
              "seplay without loop");
        Check(!out.last_loop, "SE defaults to one-shot");
    }

    // ---- control skip: role-14 keys held ------------------------------
    // keyconfig role=14 names the ctrl-skip keys; while one is held the engine
    // publishes s.status.controlskip and fires setoncontrolskipin/out (the
    // framework's event filter turns that into flg.skip).
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine cs;
        Check(cs.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for control skip");
        Check(cs.DoString("ctrlEvents = {};\n"
                          "function onCtrlIn(e, p) ctrlEvents[#ctrlEvents+1] = 'in' end\n"
                          "function onCtrlOut(e, p) ctrlEvents[#ctrlEvents+1] = 'out' end",
                          "ctrl-handlers"), "define ctrl-skip handlers");
        Check(cs.DispatchTag("setoncontrolskipin", {{"handler", "calllua"},
                                                    {"function", "onCtrlIn"}}, false),
              "register controlskipin");
        Check(cs.DispatchTag("setoncontrolskipout", {{"handler", "calllua"},
                                                     {"function", "onCtrlOut"}}, false),
              "register controlskipout");
        Check(cs.DispatchTag("keyconfig", {{"role", "14"}, {"keys", "17"}}, false),
              "bind the ctrl key");
        cs.PushKeyDown(17);
        cs.RunEnterFrame();
        Check(cs.DoString("assert(#ctrlEvents == 1 and ctrlEvents[1] == 'in', "
                          "'n=' .. #ctrlEvents)", "ctrl-in"), "holding the key enters control skip");
        Check(cs.DoString("assert(e:var('s.status.controlskip') == '1', "
                          "'v=' .. tostring(e:var('s.status.controlskip')))", "ctrl-var"),
              "s.status.controlskip is published");
        // While control-skipping, a skippable SE is dropped.
        Check(cs.DispatchTag("seplay", {{"id", "11"}, {"file", ":se/x.ogg"},
                                        {"skippable", "1"}, {"time", "0"}}, false),
              "skippable SE while ctrl-skipping");
        Check(!snd.IsPlaying("11"), "control skip drops skippable SE");
        cs.PushKeyUp(17);
        cs.RunEnterFrame();
        Check(cs.DoString("assert(#ctrlEvents == 2 and ctrlEvents[2] == 'out', "
                          "'n=' .. #ctrlEvents)", "ctrl-out"), "releasing the key leaves control skip");
        Check(cs.DoString("assert(e:var('s.status.controlskip') == '0', 'v=' .. "
                          "tostring(e:var('s.status.controlskip')))", "ctrl-var-off"),
              "s.status.controlskip clears");
        // A keyconfig without role is a no-op (the original reports an error).
        Check(cs.DispatchTag("keyconfig", {{"keys", "1"}}, false), "keyconfig without role");
        Check(cs.DispatchTag("keyconfig", {{"role", "14"}, {"keys", "17"}}, false),
              "the role-14 binding survived the bad tag");
        cs.PushKeyDown(17);
        cs.RunEnterFrame();
        Check(cs.DoString("assert(#ctrlEvents == 3)", "ctrl-survived"),
              "a keyconfig without role does not clear the binding");
        cs.PushKeyUp(17);
        cs.RunEnterFrame();
    }

    // ---- debugprint: the debug channel is a log line --------------------
    {
        artc::LuaEngine dbg;
        Check(dbg.Init(&packs, ini, "windows", 1280, 720), "lua init for debugprint");
        Check(dbg.DispatchTag("debugprint", {{"level", "2"}, {"data", "hello"}}, false),
              "debugprint dispatches");
        Check(dbg.DispatchTag("debugprint", {}, false), "debugprint without attributes");
    }

    // ---- debugreload: discard loaded scripts and re-read the current one ---
    // 0x1400c8dc0 clears the loaded-script container, re-runs the loader on
    // the current script (load-time Lua chunks included) and would show a
    // message box unless dialog="0". The cursor keeps its instruction index.
    {
        artc::LuaEngine dr;
        Check(dr.Init(&packs, ini, "windows", 1280, 720), "lua init for debugreload");
        artc::AsbRunner runner;
        runner.SetPackSource(&packs);
        runner.SetLuaEngine(&dr);
        dr.SetScriptRunner(&runner);
        Check(runner.Jump("reload.iet", "start"), "load the hot-reload script");
        Check(dr.DoString("assert(reload_count == 1, 'n=' .. tostring(reload_count))",
                          "reload-first-load"), "the load-time chunk ran once");
        const size_t before = runner.CurrentIndex();
        Check(dr.DispatchTag("debugreload", {}, false), "debugreload dispatches");
        Check(runner.Loaded(), "the current script is still loaded after the reload");
        Check(runner.CurrentIndex() == before, "the cursor keeps its instruction index");
        Check(dr.DoString("assert(reload_count == 2, 'n=' .. tostring(reload_count))",
                          "reload-again"), "the reload re-ran the load-time Lua chunk");
        Check(dr.DispatchTag("debugreload", {{"dialog", "0"}}, false),
              "debugreload with dialog=0");
        Check(dr.DoString("assert(reload_count == 3)", "reload-silent"),
              "dialog=0 still reloads, only the notice is suppressed");
    }

    // ---- calllua: native runner lines answer the framework tag filter ----
    // The interpreter filters every tag before the registry/macro dispatch
    // (0x1400c5e75), including the native calllua fast path.
    {
        artc::LuaEngine cf;
        Check(cf.Init(&packs, ini, "windows", 1280, 720), "lua init for calllua filter");
        artc::AsbRunner cr;
        cr.SetPackSource(&packs);
        cr.SetLuaEngine(&cf);
        cf.SetScriptRunner(&cr);
        Check(cf.DoString("nativeCalls=0; filterHits=0; filterName='';"
                          "function nativeFn(e,p) nativeCalls=nativeCalls+1 end;"
                          "e:setTagFilter({calllua=function(e,p) "
                          "filterHits=filterHits+1; filterName=tostring(p['function']); "
                          "return filterHits==1 and 1 or 0 end})",
                          "calllua-filter-setup"), "install the calllua tag filter");
        Check(cr.Jump("filter.iet", "start"), "load the calllua filter script");
        // The cursor starts on the *start label; the label line is consumed
        // without a filter pass, like any other label.
        Check(cr.ExecuteLine(cf), "execute the start label");
        Check(cr.ExecuteLine(cf), "execute the first calllua line");
        Check(cf.DoString("assert(filterHits==1 and filterName=='nativeFn' and "
                          "nativeCalls==0, 'h='..filterHits..' n='..nativeCalls)",
                          "calllua-filtered"),
              "the tag filter sees and consumes the native calllua line");
        Check(cr.ExecuteLine(cf), "execute the second calllua line");
        Check(cf.DoString("assert(filterHits==2 and nativeCalls==1, "
                          "'h='..filterHits..' n='..nativeCalls)", "calllua-passed"),
              "a non-consuming filter lets the native calllua run");
    }

    // ---- [stop] with [autosave allow=2] writes the engine autosave ---------
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::Compositor comp;
        const fs::path root = fs::temp_directory_path() /
                              ("artc_stop_autosave_" + std::to_string(
                                   std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
        artc::LuaEngine au;
        Check(au.Init(&packs, ini, "windows", 1280, 720, &comp, &out, &snd),
              "lua init for stop autosave");
        au.SetSaveDir(root.string());
        Check(au.DoString("function onSaveH(e, p) return true end;"
                          "e:setEventHandler{onSave='onSaveH'}", "stop-autosave-handler"),
              "register the save handler");
        int stops = 0;
        au.SetStopHandler([&stops](const std::string &) { ++stops; });
        Check(au.DispatchTag("autosave", {{"allow", "2"}}, false), "autosave allow=2");
        Check(au.DispatchTag("stop", {}, false), "stop dispatches");
        Check(stops == 1, "the host stop handler still runs");
        const auto path = artc::SavePath(root.string(), "autosave.dat");
        Check(!path.empty() && fs::exists(path), "stop writes autosave.dat");
        fs::remove_all(root);
    }

    // ---- backloglayer: engine paged backlog model -----------------------
    // [rp] finalizes the message page into ctx+0xc0 (0x1400ccd40 →
    // 0x14011e3c0); [backloglayer] configures/queries it; writebacklog mode
    // and backloglayer write/includefont share ctx+0x37f0/+0x37f1.
    {
        artc::Compositor comp;
        comp.Init(1280, 720);
        artc::LuaEngine bl;
        Check(bl.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for backlog");
        Check(bl.DoString("e:tag{'fontdefault', face='f.ttf', size='20'};"
                          "e:tag{'chgmsg', id='msg'}; e:tag{'print', data='HELLO'};"
                          "e:tag{'rp'}", "backlog-first-page"), "record a page at rp");
        Check(bl.BacklogPageCount() == 1, "rp records one backlog page");
        Check(bl.BacklogPageText(0) == "HELLO", "the page keeps the printed text");
        Check(bl.BacklogPageFont(0) && !bl.BacklogPageFont(0)->empty(),
              "includefont defaults on and copies the slot font attrs");
        Check(bl.BacklogLayerId() == "backlog", "the default backlog layer is 'backlog'");
        Check(bl.DispatchTag("backloglayer", {{"get_page_size", "1"}}, false),
              "query the page size");
        Check(bl.DoString("assert(e:var('get_page_size') == '1', 'v=' .. "
                          "tostring(e:var('get_page_size')))", "backlog-size"),
              "get_page_size publishes the page count");
        Check(bl.DispatchTag("backloglayer", {{"get_displayed_page_min", "1"},
                                              {"get_displayed_page_max", "1"},
                                              {"get_scroll_max", "1"}}, false),
              "query the view state");
        Check(bl.DoString("assert(e:var('get_displayed_page_min') == '-1' and "
                          "e:var('get_displayed_page_max') == '-1' and "
                          "e:var('get_scroll_max') == '0')", "backlog-view-default"),
              "an unbound model reports the original -1/-1/0 view state");
        Check(bl.DispatchTag("backloglayer", {{"page", "0"},
                                              {"get_page_annotation", "1"},
                                              {"get_page_offset", "1"}}, false),
              "page sub-commands");
        Check(bl.DoString("assert(e:var('get_page_annotation') == '' and "
                          "e:var('get_page_offset') == '0')", "backlog-page-fields"),
              "a fresh page has an empty annotation and a zero offset");
        Check(bl.DispatchTag("backloglayer", {{"page", "99"}, {"get_page_annotation", "1"},
                                              {"get_page_offset", "1"}}, false),
              "an out-of-range page is a no-op");
        Check(bl.DispatchTag("backloglayer", {{"set_margin_top", "12.5"},
                                              {"set_margin_middle", "3.25"},
                                              {"set_margin_bottom", "-1"}}, false),
              "set the three margins");
        Check(bl.BacklogMargin(0) == 12.5f && bl.BacklogMargin(1) == 3.25f &&
              bl.BacklogMargin(2) == -1.0f, "margins are float (strtod) values");
        Check(bl.DispatchTag("backloglayer", {{"id", "blog"}}, false), "set the layer id");
        Check(bl.BacklogLayerId() == "blog", "id selects the bound backlog layer");
        // write=0 (or writebacklog mode=0) stops page recording.
        Check(bl.DispatchTag("writebacklog", {{"mode", "0"}}, false), "disable writes");
        size_t before = bl.BacklogPageCount();
        Check(bl.DoString("e:tag{'chgmsg', id='msg'}; e:tag{'print', data='NO'};"
                          "e:tag{'rp'}", "backlog-no-write"), "print while writes are off");
        Check(bl.BacklogPageCount() == before, "write=0 does not record pages");
        Check(bl.DispatchTag("writebacklog", {{"mode", "1"}}, false), "re-enable writes");
        Check(bl.DoString("e:tag{'chgmsg', id='msg'}; e:tag{'print', data='YES'};"
                          "e:tag{'rp'}", "backlog-write"), "print while writes are on");
        Check(bl.BacklogPageCount() == before + 1, "write=1 records the page");
        // includefont=0 stops carrying the font map.
        Check(bl.DispatchTag("backloglayer", {{"includefont", "0"}}, false),
              "disable font capture");
        Check(bl.DoString("e:tag{'chgmsg', id='msg'}; e:tag{'print', data='NF'};"
                          "e:tag{'rp'}", "backlog-no-font"), "print without font capture");
        Check(bl.BacklogPageFont(bl.BacklogPageCount() - 1) &&
              bl.BacklogPageFont(bl.BacklogPageCount() - 1)->empty(),
              "includefont=0 leaves the page font map empty");
        // bind resets the view window; a host/viewer can publish a state that
        // the queries then return.
        Check(bl.DispatchTag("backloglayer", {{"bind", "1"}}, false), "bind the model");
        Check(bl.BacklogBound(), "the model reports bound");
        Check(bl.DispatchTag("backloglayer", {{"get_displayed_page_min", "1"},
                                              {"get_scroll_max", "1"}}, false),
              "query after bind");
        Check(bl.DoString("assert(e:var('get_displayed_page_min') == '-1' and "
                          "e:var('get_scroll_max') == '0')", "backlog-bind-reset"),
              "bind resets the displayed window to -1 and scroll to 0");
        bl.SetBacklogViewState(0, 4, 240);
        Check(bl.DispatchTag("backloglayer", {{"get_displayed_page_min", "1"},
                                              {"get_displayed_page_max", "1"},
                                              {"get_scroll_max", "1"}}, false),
              "query the viewer state");
        Check(bl.DoString("assert(e:var('get_displayed_page_min') == '0' and "
                          "e:var('get_displayed_page_max') == '4' and "
                          "e:var('get_scroll_max') == '240')", "backlog-viewer"),
              "the viewer state is published by the queries");
        // clear only runs while no page is displayed (displayed min == -1).
        Check(bl.DispatchTag("backloglayer", {{"bind", "1"}, {"clear", "1"}}, false),
              "bind then clear");
        Check(bl.BacklogPageCount() == 0, "clear drops the pages while nothing is displayed");
        Check(bl.DoString("e:tag{'chgmsg', id='msg'}; e:tag{'print', data='KEEP'};"
                          "e:tag{'rp'}", "backlog-keep"), "record another page");
        bl.SetBacklogViewState(0, 0, 0);
        Check(bl.DispatchTag("backloglayer", {{"clear", "1"}}, false),
              "clear with a displayed page");
        Check(bl.BacklogPageCount() == 1,
              "clear is ignored while the viewer displays a page");
        Check(bl.DispatchTag("backloglayer", {{"bind", "0"}}, false), "unbind the model");
        Check(!bl.BacklogBound(), "the model reports unbound");

        // rp backlog= overrides the global write once; the annotation comes
        // from the system variable s.backlog.annotation (0x1400cce74).
        Check(bl.DispatchTag("backloglayer", {{"write", "1"}, {"includefont", "1"}},
                             false), "restore write/font capture");
        const size_t base = bl.BacklogPageCount();
        Check(bl.DoString("e:tag{'var', name='s.backlog.annotation', data='ann0'};"
                          "e:tag{'chgmsg', id='msg'}; e:tag{'print', data='OFF'};"
                          "e:tag{'rp', backlog='0'}", "backlog-rp-off"),
              "record a page with rp backlog=0");
        Check(bl.BacklogPageCount() == base, "rp backlog=0 skips the page");
        Check(bl.DoString("e:tag{'chgmsg', id='msg'}; e:tag{'print', data='ON'};"
                          "e:tag{'rp', backlog='1'}", "backlog-rp-on"),
              "record a page with rp backlog=1");
        Check(bl.BacklogPageCount() == base + 1, "rp backlog=1 records the page");
        Check(bl.BacklogPageAnnotation(base) == "ann0",
              "the page annotation comes from s.backlog.annotation");

        // The page ring keeps a stable maximum of 101 pages (0x14011e50d):
        // before each append, more than 100 pages evicts the oldest.
        Check(bl.DispatchTag("backloglayer", {{"bind", "0"}, {"clear", "1"}}, false),
              "clear before the ring test");
        Check(bl.BacklogPageCount() == 0, "the ring test starts empty");
        Check(bl.DoString("for i=1,102 do e:tag{'chgmsg', id='msg'};"
                          "e:tag{'print', data='P'..i}; e:tag{'rp'} end",
                          "backlog-ring"), "record 102 pages");
        Check(bl.BacklogPageCount() == 101, "the page ring stops at 101 pages");
        Check(bl.BacklogPageText(0) == "P2" && bl.BacklogPageText(100) == "P102",
              "the oldest page is evicted first");
    }

    // ---- backloglayer: bind with no pages, [backlog] config, viewer ------
    {
        artc::LuaEngine bl2;
        bl2.Init(&packs, ini, "windows", 1280, 720);
        Check(bl2.DispatchTag("backloglayer", {{"bind", "1"}}, false),
              "bind on an empty model");
        Check(!bl2.BacklogBound(), "bind with no pages is a no-op");
        // [backlog] configures the viewer (0x1400d4c00): allow/ctx+0x37f2,
        // includefont/ctx+0x37f1, messagelayer/ctx+0x37d0, and clear without
        // the displayed-page gate.
        Check(bl2.DispatchTag("backlog", {{"allow", "1"}, {"includefont", "0"},
                                          {"messagelayer", "blog2"}}, false),
              "configure the viewer");
        Check(bl2.BacklogAllow() && !bl2.BacklogIncludeFont() &&
              bl2.BacklogLayerId() == "blog2", "the backlog config is applied");
        bl2.SetBacklogViewState(0, 0, 5);
        Check(bl2.BacklogDisplayedMin() == 0, "seed a displayed page");
        Check(bl2.DispatchTag("backlog", {{"clear", "1"}}, false), "backlog clear");
        Check(bl2.BacklogPageCount() == 0,
              "backlog clear ignores the displayed-page gate");

        // Viewer transitions: open on the last page, Navigate reports the
        // boundary (true = the caller closes the viewer), close resets.
        artc::Compositor viewer_comp;
        viewer_comp.Init(1280, 720);
        artc::LuaEngine bv;
        bv.Init(&packs, ini, "windows", 1280, 720, &viewer_comp);
        Check(bv.DoString("for i=1,3 do e:tag{'chgmsg', id='msg'};"
                          "e:tag{'print', data='V'..i}; e:tag{'rp'} end",
                          "backlog-viewer-pages"), "record three pages");
        Check(bv.DispatchTag("lyc", {{"id", "blog2"}, {"width", "200"},
                                      {"height", "120"}, {"color", "202020"}}, false),
              "create the engine viewer layer");
        Check(bv.OpenBacklogViewer(), "open the viewer");
        Check(bv.BacklogViewerOpen() && bv.BacklogDisplayedMin() == 2,
              "the viewer opens on the last page");
        Check(bv.BacklogDisplayedMax() == 2,
              "opening the viewer displays exactly the current page");
        Check(bv.BacklogPageAt(2) && bv.BacklogPageAt(2)->has_renderable,
              "the current page is rendered into the bound layer");
        Check(bv.BacklogNavigate(false, true),
              "navigating next at the last page is a boundary");
        Check(!bv.BacklogViewerOpen(), "a boundary closes the viewer");
        Check(bv.OpenBacklogViewer() && bv.BacklogDisplayedMin() == 2, "reopen the viewer");
        Check(!bv.BacklogNavigate(true, false) && bv.BacklogDisplayedMin() == 1,
              "navigate back moves the cursor");
        Check(bv.BacklogDisplayedMax() == 1, "navigating moves the displayed range too");
        Check(!bv.BacklogNavigate(true, false) && bv.BacklogDisplayedMin() == 0,
              "navigate back to the first page");
        Check(bv.BacklogNavigate(true, false),
              "navigating back at the first page is a boundary");
        Check(!bv.BacklogViewerOpen(), "the first-page boundary also closes the viewer");
        Check(!bv.BacklogPageAt(0) || !bv.BacklogPageAt(0)->has_renderable,
              "closing the viewer releases the rendered page");
        Check(bv.OpenBacklogViewer(), "reopen for the next-page walk");
        Check(!bv.BacklogNavigate(true, false) && bv.BacklogDisplayedMin() == 1,
              "step back for the next-page walk");
        Check(!bv.BacklogNavigate(false, true) && bv.BacklogDisplayedMin() == 2,
              "navigate next reaches the last page");
        bv.CloseBacklogViewer();
        Check(!bv.BacklogViewerOpen() && bv.BacklogDisplayedMin() == -1,
              "closing the viewer resets the displayed window");
    }

    // ---- ime: host text-input session, state 4 and varname writeback -----
    // Handler 0x1400d3a30: type=="field" creates the host text control, parks
    // the interpreter (state 4), writes `varname` on every change and finishes
    // only on Enter after the 1 s open guard (0x1401908ac).
    {
        artc::LuaEngine ti;
        Check(ti.Init(&packs, ini, "windows", 1280, 720), "lua init for ime");
        ti.SetFixedClock(true);
        ti.SetFixedTime(0);
        FakeTextInput fake;
        ti.SetTextInputBackend(&fake);
        Check(ti.DoString("e:tag{'var', name='t.name', data='PRE'}", "ime-seed"),
              "seed the target variable");
        Check(ti.DispatchTag("ime", {{"type", "field"}, {"left", "10"}, {"top", "20"},
                                     {"width", "100"}, {"height", "30"},
                                     {"default", "ab"}, {"varname", "t.name"}}, false),
              "dispatch ime field");
        Check(ti.TextInputActive() && ti.IsWaiting(), "ime parks the interpreter");
        Check(fake.opens == 1 && fake.request.field, "the host opens a field session");
        Check(fake.request.left == 10 && fake.request.top == 20 &&
              fake.request.width == 100 && fake.request.height == 30,
              "the rect reaches the host in game coordinates");
        Check(fake.request.initial == "ab" && fake.request.varname == "t.name",
              "default and varname reach the host");
        Check(ti.DoString("assert(e:var('t.name') == 'PRE')", "ime-no-initial-write"),
              "opening the session does not write the default to the variable");
        fake.text = "abc";
        ti.RunEnterFrame();
        Check(ti.DoString("assert(e:var('t.name') == 'abc', 'v=' .. "
                          "tostring(e:var('t.name')))", "ime-realtime"),
              "typing writes the variable in realtime");
        Check(ti.IsWaiting() && ti.TextInputActive(), "typing does not finish state 4");
        fake.committed = true;
        ti.RunEnterFrame();
        Check(ti.IsWaiting() && ti.TextInputActive(),
              "Enter inside the 1 s open guard does not commit");
        ti.SetFixedTime(1001);
        ti.RunEnterFrame();
        Check(!ti.IsWaiting() && !ti.TextInputActive(), "commit restores the interpreter");
        Check(ti.DoString("assert(e:var('t.name') == 'abc')", "ime-commit-text"),
              "the committed text is written");
        Check(fake.closes == 1, "the host session is closed on finish");
        // Non-field type takes the overlay branch; a second [ime] replaces the
        // previous session (release first, keep the wait).
        FakeTextInput overlay;
        ti.SetTextInputBackend(&overlay);
        ti.DispatchTag("ime", {{"type", "foo"}, {"default", "d"},
                               {"varname", "t.name"}}, false);
        Check(overlay.opens == 1 && !overlay.request.field,
              "a non-field type opens the overlay branch");
        ti.DispatchTag("ime", {{"type", "field"}, {"left", "1"}, {"top", "2"},
                               {"width", "3"}, {"height", "4"},
                               {"varname", "t.name"}}, false);
        Check(overlay.closes == 1, "a second ime closes the previous session first");
        Check(ti.TextInputActive() && ti.IsWaiting(), "replacement keeps the wait");
        overlay.text = "z";
        overlay.committed = true;
        ti.SetFixedTime(3000);
        ti.RunEnterFrame();
        Check(!ti.IsWaiting(), "the replacement session commits");
        Check(ti.DoString("assert(e:var('t.name') == 'z')", "ime-replace-text"),
              "the replacement writes its own text");
    }
    // Without a host backend the engine completes with the declared default
    // instead of parking the script forever.
    {
        artc::LuaEngine nb;
        Check(nb.Init(&packs, ini, "windows", 1280, 720), "lua init for ime stub");
        Check(nb.DispatchTag("ime", {{"default", "d"}, {"varname", "t.x"}}, false),
              "ime without a backend");
        Check(!nb.IsWaiting(), "the headless fallback does not hang");
        Check(nb.DoString("assert(e:var('t.x') == 'd')", "ime-stub-default"),
              "the fallback writes the default");
    }

    // ---- hide: enter the hidden state, leave it on the hide key ----------
    // Original state 5 has no timed transition: hidein fires on entry, then the
    // mode waits for input command 4 before restoring the layers and firing
    // hideout (0x1400c10c6 / 0x1400c1b73 / 0x1400c646f).
    {
        artc::Compositor hc;
        hc.Init(1280, 720);
        artc::LuaEngine he;
        Check(he.Init(&packs, ini, "windows", 1280, 720, &hc), "lua init for hide");
        Check(he.DoString("e:tag{'lyc', id='hide.1', width='32', height='32',"
                          " color='ff0000'};"
                          "hideIn=0; hideOut=0;"
                          "function onHideIn(e,p) hideIn=hideIn+1 end;"
                          "function onHideOut(e,p) hideOut=hideOut+1 end;"
                          "e:tag{'setonhidein', handler='calllua', ['function']='onHideIn'};"
                          "e:tag{'setonhideout', handler='calllua', ['function']='onHideOut'}",
                          "hide-setup"), "define hide handlers");
        Check(he.DispatchTag("hide", {{"allow", "0"}, {"window", "hide.1"}}, false),
              "enter the hidden state");
        Check(he.Hidden(), "the engine reports hidden");
        Check(he.DoString("assert(hideIn==1 and hideOut==0, 'i='..hideIn..' o='..hideOut)",
                          "hide-in"), "entering the hide state fires hidein once");
        Check(hc.DescribeDrawList(16).find("hide.1") == std::string::npos,
              "the window layers are not drawn while hidden");
        Check(he.NotifyHideToggle(), "the hide key leaves the hidden state");
        Check(!he.Hidden(), "the engine reports visible again");
        Check(he.DoString("assert(hideIn==1 and hideOut==1, 'i='..hideIn..' o='..hideOut)",
                          "hide-out"), "the hide key fires hideout once");
        Check(hc.DescribeDrawList(16).find("hide.1") != std::string::npos,
              "the window layers are drawn again");
        Check(!he.NotifyHideToggle(), "a second hide-key event is a no-op");
        Check(he.DoString("assert(hideIn==1 and hideOut==1)", "hide-idempotent"),
              "no duplicate hide events");
    }

    // ---- generic seton events the engine has no built-in trigger for -----
    // backlogin/out and dirchg are raised through NotifySetonEvent; the
    // registration + filter + dispatch path is the same as every other event.
    {
        artc::LuaEngine ev;
        Check(ev.Init(&packs, ini, "windows", 1280, 720), "lua init for seton notify");
        Check(ev.DoString("setonHits = {};\n"
                          "function onBacklogIn(e, p) setonHits[#setonHits+1] = 'in' end\n"
                          "function onDirChg(e, p) setonHits[#setonHits+1] = 'dir' end",
                          "seton-handlers"), "define the seton handlers");
        Check(ev.DispatchTag("setonbacklogin", {{"handler", "calllua"},
                                                {"function", "onBacklogIn"}}, false),
              "register setonbacklogin");
        Check(ev.DispatchTag("setondirchg", {{"handler", "calllua"},
                                             {"function", "onDirChg"}}, false),
              "register setondirchg");
        Check(ev.NotifySetonEvent("setonbacklogin"), "raise setonbacklogin");
        Check(ev.NotifySetonEvent("setondirchg"), "raise setondirchg");
        Check(ev.DoString("assert(#setonHits == 2 and setonHits[1] == 'in' and "
                          "setonHits[2] == 'dir', 'n=' .. #setonHits)", "seton-notify-check"),
              "the registered events run through the notify hook");
        Check(!ev.NotifySetonEvent("setonbacklogout"), "an unregistered event is not raised");
        Check(ev.DispatchTag("exec", {{"command", "backlog"}}, false), "exec backlog");
        Check(ev.DoString("assert(#setonHits == 3 and setonHits[3] == 'in', "
                          "'n=' .. #setonHits)", "exec-backlog-in"),
              "exec backlog raises setonbacklogin");
    }

    // ---- httpget/httppost: async request, wait state, named results ------
    // 0x1400ea700 only starts the request and parks the interpreter; the
    // result goes to varname_code/varname_data, one request at a time. A
    // second tag is dropped but still clears s.http.cancel first (the handler
    // clears the flag before request() checks the in-flight slot).
    {
        artc::LuaEngine h;
        Check(h.Init(&packs, ini, "windows", 1280, 720), "lua init for http");
        int calls = 0;
        bool saw_post = false, saw_header = false, saw_field = false;
        uint64_t last_id = 0;
        std::vector<std::string> last_field_names;
        h.SetHttpHandler([&](uint64_t id, const artc::LuaEngine::HttpRequest &req,
                             std::function<void(artc::LuaEngine::HttpResult)> done) {
            ++calls;
            last_id = id;
            saw_post = req.post;
            for (const auto &kv : req.headers)
                if (kv.first == "X-Test" && kv.second == "1") saw_header = true;
            last_field_names.clear();
            for (const auto &kv : req.fields) {
                last_field_names.push_back(kv.first);
                if (kv.first == "k" && kv.second == "v") saw_field = true;
            }
            artc::LuaEngine::HttpResult r;
            r.code = 200;
            r.data = "body";
            done(r);
        });
        Check(h.DispatchTag("httpget", {{"url", "http://example/x"},
                                        {"header_key0", "X-Test"}, {"header_value0", "1"},
                                        {"varname_code", "t.code"},
                                        {"varname_data", "t.data"}}, false),
              "httpget dispatches");
        Check(h.IsWaiting(), "an in-flight request suspends the script");
        h.RunEnterFrame();
        Check(!h.IsWaiting(), "the completed request resumes the script");
        Check(calls == 1 && last_id != 0 && !saw_post && saw_header,
              "the host saw the GET with its header and an id");
        Check(h.DoString("assert(e:var('t.code') == '200' and e:var('t.data') == 'body', "
                         "'c=' .. tostring(e:var('t.code')))", "http-vars"),
              "results are written to the named variables");
        // POST urlencoded: raw key=value pairs, no URL encoding.
        Check(h.DispatchTag("httppost", {{"url", "http://example/y"},
                                         {"key0", "k"}, {"value0", "v"},
                                         {"varname_code", "t.pcode"}}, false),
              "httppost dispatches");
        h.RunEnterFrame();
        Check(saw_post && saw_field, "the host saw the POST form field");
        Check(h.DoString("assert(e:var('t.pcode') == '200', 'c=' .. tostring(e:var('t.pcode')))",
                          "http-post-code"), "the POST result is written");
        // A header key without its value ends the header loop silently; the
        // request is still sent (0x14010e6f5).
        const int before = calls;
        Check(h.DispatchTag("httpget", {{"url", "http://example/z"},
                                        {"header_key0", "X-Bad"},
                                        {"varname_code", "t.zcode"}}, false),
              "malformed header still handled");
        Check(calls == before + 1 && h.IsWaiting(), "a malformed header still sends");
        h.RunEnterFrame();
        Check(!h.IsWaiting(), "the malformed-header request completes");
        // A field name with neither value nor file is a script-level error,
        // but the request is still sent without that field (0x14010f446).
        const int before2 = calls;
        Check(h.DispatchTag("httppost", {{"url", "http://example/w"},
                                         {"key0", "only-name"},
                                         {"varname_code", "t.wcode"}}, false),
              "nameless field still handled");
        Check(calls == before2 + 1 && h.IsWaiting(), "a value-less field still sends");
        Check(last_field_names.empty(), "the value-less field is not sent");
        h.RunEnterFrame();
        // POST with a file: multipart drops every urlencoded field
        // (0x14010f516 → 0x14010f698 never reads the urlencoded table).
        size_t file_count = 0, field_count = 0;
        h.SetHttpHandler([&](uint64_t, const artc::LuaEngine::HttpRequest &req,
                             std::function<void(artc::LuaEngine::HttpResult)> done) {
            ++calls;
            file_count = req.files.size();
            field_count = req.fields.size();
            artc::LuaEngine::HttpResult r;
            r.code = 200;
            done(r);
        });
        Check(h.DispatchTag("httppost", {{"url", "http://example/f"},
                                         {"key0", "a"}, {"value0", "b"},
                                         {"key1", "up"}, {"file1", "/tmp/x.bin"}}, false),
              "multipart request dispatches");
        h.RunEnterFrame();
        Check(file_count == 1 && field_count == 0,
              "with a file the urlencoded fields are dropped");
        // Cancel: the engine releases the host request and writes no result.
        artc::LuaEngine hc;
        Check(hc.Init(&packs, ini, "windows", 1280, 720), "lua init for http cancel");
        int cancel_calls = 0;
        uint64_t cancel_id = 0;
        hc.SetHttpHandler([&](uint64_t, const artc::LuaEngine::HttpRequest &,
                              std::function<void(artc::LuaEngine::HttpResult)>) {
            ++cancel_calls;   // never completes
        });
        hc.SetHttpCancelHandler([&](uint64_t id) { cancel_id = id; });
        Check(hc.DispatchTag("httpget", {{"url", "http://example/slow"},
                                         {"varname_code", "t.code"}}, false),
              "slow httpget dispatches");
        Check(hc.DoString("e:tag{'var', name='s.http.cancel', data='1'}", "http-cancel-flag"),
              "set s.http.cancel");
        hc.RunEnterFrame();
        Check(!hc.IsWaiting(), "the cancel flag releases the wait");
        Check(cancel_id != 0, "the host request is cancelled");
        Check(hc.DoString("assert(e:var('t.code') == '', 'c=' .. tostring(e:var('t.code')))",
                          "http-cancel-no-result"), "a cancelled request writes no result");
        // A second request while one is in flight is dropped, but the handler
        // already cleared s.http.cancel (0x1400ea770 runs before request()).
        artc::LuaEngine h2;
        Check(h2.Init(&packs, ini, "windows", 1280, 720), "lua init for http in-flight");
        int inflight_calls = 0;
        h2.SetHttpHandler([&](uint64_t, const artc::LuaEngine::HttpRequest &,
                              std::function<void(artc::LuaEngine::HttpResult)>) {
            ++inflight_calls;   // never completes
        });
        Check(h2.DispatchTag("httpget", {{"url", "http://example/a"}}, false), "first request");
        Check(h2.DoString("e:tag{'var', name='s.http.cancel', data='1'}", "inflight-cancel-1"),
              "set the cancel flag while in flight");
        Check(h2.DispatchTag("httpget", {{"url", "http://example/b"}}, false), "second request");
        Check(inflight_calls == 1, "only one request may be in flight");
        Check(h2.DoString("assert(e:var('s.http.cancel') == '0', 'v=' .. "
                          "tostring(e:var('s.http.cancel')))", "inflight-clear"),
              "a dropped second request still clears s.http.cancel");
        // Missing url: the original reports the DNS/bad-url error (-1) and
        // never calls the host.
        artc::LuaEngine hm;
        Check(hm.Init(&packs, ini, "windows", 1280, 720), "lua init for http missing url");
        int missing_calls = 0;
        hm.SetHttpHandler([&](uint64_t, const artc::LuaEngine::HttpRequest &,
                              std::function<void(artc::LuaEngine::HttpResult)>) {
            ++missing_calls;
        });
        Check(hm.DispatchTag("httpget", {{"varname_code", "t.bad"},
                                         {"varname_data", "t.badmsg"}}, false),
              "httpget without url dispatches");
        hm.RunEnterFrame();
        Check(missing_calls == 0, "a missing url never reaches the host");
        Check(hm.DoString("assert(e:var('t.bad') == '-1' and "
                          "string.find(e:var('t.badmsg'), 'ドメイン', 1, true), "
                          "'c=' .. tostring(e:var('t.bad')))", "http-missing-url"),
              "a missing url reports -1 with the domain error text");
        // No host transport: same DNS failure as a disconnected machine.
        artc::LuaEngine hn;
        Check(hn.Init(&packs, ini, "windows", 1280, 720), "lua init for http without host");
        Check(hn.DispatchTag("httpget", {{"url", "http://example/n"},
                                         {"varname_code", "t.code"},
                                         {"varname_data", "t.data"}}, false),
              "httpget without a host dispatches");
        hn.RunEnterFrame();
        Check(!hn.IsWaiting(), "the fallback failure releases the wait");
        Check(hn.DoString("assert(e:var('t.code') == '-1' and "
                          "string.find(e:var('t.data'), 'ドメイン', 1, true), "
                          "'c=' .. tostring(e:var('t.code')))", "http-nohost"),
              "without a host the original -1 failure is reported");
    }

    // ---- os.execute() is the "shell exists" probe -----------------------
    {
        artc::LuaEngine se;
        Check(se.Init(&packs, ini, "windows", 1280, 720), "lua init for os probe");
        Check(se.DoString("assert(os and type(os.execute) == 'function' and os.execute() == 1, "
                          "'os=' .. tostring(os) .. ' exec=' .. tostring(os and os.execute))",
                          "os-probe"),
              "os.execute() answers the bare probe with 1");
        Check(se.DoString("local ok, err = os.execute('echo hi'); "
                          "assert(ok == nil and type(err) == 'string', 'ok=' .. tostring(ok))",
                          "os-block"),
              "os.execute(cmd) stays disabled");
    }

    // ---- var: window state queries and unknown systems -----------------
    {
        artc::LuaEngine vr;
        Check(vr.Init(&packs, ini, "windows", 1280, 720), "lua init for var");
        vr.SetWindowStateHandler([](const std::string &what) -> std::string {
            return what == "fullscreen" ? "1" : "0";
        });
        Check(vr.DoString("e:tag{'var', name='t.fs', system='fullscreen'};"
                          "e:tag{'var', name='t.mn', system='minimize'}",
                          "window-state-vars"), "query the window state");
        Check(vr.DoString("assert(e:var('t.fs') == '1' and e:var('t.mn') == '0', "
                          "'fs=' .. tostring(e:var('t.fs')))", "window-state-check"),
              "fullscreen/minimize report the host state");
        Check(vr.DoString("e:tag{'var', name='t.keep', data='K'};"
                          "e:tag{'var', name='t.keep', system='nosuchsystem'}",
                          "unknown-system"), "run an unknown system command");
        Check(vr.DoString("assert(e:var('t.keep') == 'K', 'v=' .. tostring(e:var('t.keep')))",
                          "unknown-system-check"),
              "an unknown system command leaves the variable alone");
    }

    // ---- mouse autohide: idle timeout hides, activity shows ------------
    {
        artc::LuaEngine mo;
        Check(mo.Init(&packs, ini, "windows", 1280, 720), "lua init for mouse");
        std::vector<bool> hid;
        mo.SetCursorHandler([&hid](bool h) { hid.push_back(h); });
        Check(mo.DispatchTag("mouse", {{"autohide", "60"}}, false), "mouse autohide=60");
        mo.RunEnterFrame();
        Check(hid.empty(), "the cursor stays visible before the timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(90));
        mo.RunEnterFrame();
        Check(hid.size() == 1 && hid[0], "the cursor hides after the idle timeout");
        mo.SetMousePoint(10, 10);
        Check(hid.size() == 2 && !hid[1], "pointer activity brings the cursor back");
        Check(mo.DispatchTag("mouse", {{"hide", "1"}}, false), "mouse hide");
        Check(hid.size() == 3 && hid[2], "hide=1 hides the cursor");
        Check(mo.DispatchTag("mouse", {{"autohide", "0"}}, false), "mouse autohide=0");
        Check(hid.size() == 4 && !hid[3], "autohide=0 forces the cursor back");
    }

    // ---- play tags carry pan (splay/sxfade/seplay) ----------------------
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine au;
        Check(au.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for play pan");
        Check(au.DispatchTag("splay", {{"file", ":bgm/p.ogg"}, {"pan", "300"}}, false),
              "splay with pan");
        Check(out.last_pan == 300, "the play branch applies pan (got " +
                                       std::to_string(out.last_pan) + ")");
        Check(au.DispatchTag("seplay", {{"id", "4"}, {"file", ":se/q.ogg"},
                                        {"pan", "-250"}}, false),
              "seplay with pan");
        Check(out.last_pan == -250, "SE play applies pan");
    }

    // ---- command-skip: status variable and setoncommandskipin/out -------
    // The original publishes s.status.commandskip and fires the registered
    // events on a real transition (the framework's UI listens for them).
    {
        artc::LuaEngine sk;
        Check(sk.Init(&packs, ini, "windows", 1280, 720), "lua init for skip events");
        Check(sk.DoString("skipEvents = {}; ctrlEvents = {};\n"
                          "function onSkipIn(e, p) skipEvents[#skipEvents+1] = 'in' end\n"
                          "function onSkipOut(e, p) skipEvents[#skipEvents+1] = 'out' end\n"
                          "function onCtrlIn(e, p) ctrlEvents[#ctrlEvents+1] = 'in' end\n"
                          "function onCtrlOut(e, p) ctrlEvents[#ctrlEvents+1] = 'out' end",
                          "skip-handlers"), "define the skip handlers");
        Check(sk.DispatchTag("setoncommandskipin", {{"handler", "calllua"},
                                                    {"function", "onSkipIn"}}, false),
              "register commandskipin");
        Check(sk.DispatchTag("setoncommandskipout", {{"handler", "calllua"},
                                                     {"function", "onSkipOut"}}, false),
              "register commandskipout");
        Check(sk.DispatchTag("setoncontrolskipin", {{"handler", "calllua"},
                                                    {"function", "onCtrlIn"}}, false),
              "register controlskipin");
        Check(sk.DispatchTag("setoncontrolskipout", {{"handler", "calllua"},
                                                     {"function", "onCtrlOut"}}, false),
              "register controlskipout");
        Check(sk.DispatchTag("keyconfig", {{"role", "14"}, {"keys", "17"}}, false),
              "bind Ctrl (17) to control-skip role 14");
        // [skip allow=1] only permits skipping; it must NOT engage command skip!
        Check(sk.DispatchTag("skip", {{"allow", "1"}}, false), "skip allow=1");
        Check(sk.DoString("assert(#skipEvents == 0 and e:var('s.status.commandskip') == '0', "
                          "'n=' .. #skipEvents .. ' v=' .. tostring(e:var('s.status.commandskip')))",
                          "check-allow-does-not-engage"),
              "skip allow=1 does not engage command skip or fire commandskipin");
        Check(sk.DispatchTag("wait", {{"time", "500"}, {"input", "2"}}, false) && sk.IsWaiting(),
              "skip allow=1 leaves input=2 waits active (not skipping)");
        sk.SetWaiting(false);
        // [exec command=skip mode=1] engages command skip when allowed.
        Check(sk.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false),
              "exec skip on");
        Check(sk.DoString("assert(#skipEvents == 1 and skipEvents[1] == 'in', "
                          "'n=' .. #skipEvents)", "check-skip-in"),
              "commandskipin fires when exec command=skip starts skipping");
        Check(sk.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false),
              "exec skip on again");
        Check(sk.DoString("assert(#skipEvents == 1, 'n=' .. #skipEvents)", "check-skip-dup"),
              "a redundant mode=1 does not refire");
        Check(sk.DoString("assert(e:var('s.status.commandskip') == '1', 'v=' .. "
                          "tostring(e:var('s.status.commandskip')))", "skip-var"),
              "s.status.commandskip is published");
        // Omitted mode toggles command skip off and back on without changing allow.
        Check(sk.DispatchTag("exec", {{"command", "skip"}}, false), "exec skip toggle off");
        Check(sk.DoString("assert(#skipEvents == 2 and skipEvents[2] == 'out' and "
                          "e:var('s.status.commandskip') == '0')", "check-toggle-off"),
              "exec skip without mode toggles commandskip off");
        Check(sk.DispatchTag("exec", {{"command", "skip"}}, false), "exec skip toggle on");
        Check(sk.DoString("assert(#skipEvents == 3 and skipEvents[3] == 'in')", "check-toggle-on"),
              "exec skip without mode toggles commandskip back on");
        // Engage control skip too, then [skip allow=0] must force BOTH off.
        sk.PushKeyDown(17);
        sk.RunEnterFrame();
        Check(sk.DoString("assert(#ctrlEvents == 1 and ctrlEvents[1] == 'in' and "
                          "e:var('s.status.controlskip') == '1')", "check-ctrl-in"),
              "holding Ctrl engages controlskip while allowed");
        Check(sk.DispatchTag("skip", {{"allow", "0"}}, false), "skip allow=0");
        Check(sk.DoString("assert(#skipEvents == 4 and skipEvents[4] == 'out' and "
                          "e:var('s.status.commandskip') == '0' and "
                          "#ctrlEvents == 2 and ctrlEvents[2] == 'out' and "
                          "e:var('s.status.controlskip') == '0')", "check-allow-0-forces-both-off"),
              "skip allow=0 forces both commandskip and controlskip off");
        Check(sk.DispatchTag("wait", {{"time", "500"}, {"input", "2"}}, false) && sk.IsWaiting(),
              "skip allow=0 disables skipping so input=2 waits hold");
        sk.SetWaiting(false);
        // While allow=0, [exec command=skip mode=1] must remain blocked.
        Check(sk.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false),
              "exec skip while allow=0");
        Check(sk.DoString("assert(#skipEvents == 4 and e:var('s.status.commandskip') == '0')",
                          "check-exec-blocked"),
              "exec skip mode=1 is blocked while skip allow=0");
        sk.PushKeyUp(17);
        sk.RunEnterFrame();
    }

    // ---- windowbutton events: per-button/default slots and filter codes ---
    // The original registers one [setonwindowbutton] event per `button` (a
    // registration without `button` takes the default slot), publishes
    // s.status.windowbutton only when a handler exists, and consumes the
    // button only when the Lua event filter answers code 1 — a handler that
    // merely runs leaves the default close/minimize/restore to the host.
    {
        artc::LuaEngine wb;
        Check(wb.Init(&packs, ini, "windows", 1280, 720), "lua init for windowbutton");
        Check(wb.DoString("windowButtons = {};\n"
                          "function onWindowButton(e, p)\n"
                          "  windowButtons[#windowButtons+1] = tostring(p.button)\n"
                          "end", "windowbutton-handler"), "define the windowbutton handler");
        Check(wb.DispatchTag("setonwindowbutton", {{"button", "0"}, {"handler", "calllua"},
                                                   {"function", "onWindowButton"}}, false),
              "register the close button");
        Check(!wb.NotifyWindowButton(0),
              "a handler that runs does not consume the button");
        Check(wb.DoString("assert(#windowButtons == 1 and windowButtons[1] == '0', "
                          "'n=' .. #windowButtons)", "check-close"),
              "the close handler runs and the host default action stays");
        Check(!wb.NotifyWindowButton(1), "an unregistered button is not consumed");
        Check(wb.DoString("assert(#windowButtons == 1)", "check-unregistered"),
              "an unregistered button runs no handler");
        // A registration without `button` is the original's default slot and
        // catches every button without an explicit entry (0x1400c278b).
        Check(wb.DispatchTag("setonwindowbutton", {{"handler", "calllua"},
                                                   {"function", "onAnyButton"}}, false),
              "register the default slot");
        Check(wb.DoString("function onAnyButton(e, p) windowButtons[#windowButtons+1] = "
                          "'any:' .. tostring(p.button) end", "any-handler"),
              "define the default-slot handler");
        Check(!wb.NotifyWindowButton(1), "the default slot does not consume either");
        Check(wb.DoString("assert(windowButtons[2] == 'any:nil', 'v=' .. "
                          "tostring(windowButtons[2]))", "check-default-slot"),
              "the default slot runs for a button with no explicit entry");
        // Filter code 1 ("pretend dispatched") is the only way to consume it.
        Check(wb.DoString("e:setEventFilter(function(e, nm, p) "
                          "if nm == 'setonwindowbutton' then return 1 end return 0 end)",
                          "windowbutton-filter"), "install a consuming filter");
        Check(wb.NotifyWindowButton(0), "filter code 1 consumes the close button");
        Check(wb.DoString("assert(#windowButtons == 2)", "filter-consumed"),
              "a consumed button runs no handler");
        Check(wb.DoString("e:setEventFilter(nil)", "clear-windowbutton-filter"),
              "clear the filter");
        Check(wb.DispatchTag("delonwindowbutton", {{"button", "0"}}, false), "unregister close");
        Check(wb.DispatchTag("delonwindowbutton", {}, false), "unregister the default slot");
        Check(!wb.NotifyWindowButton(0), "the close event is free again");
    }

    // ---- event filter codes: 1 consumes, 2 continues with the default ----
    // The dispatcher's code semantics (0x1400c66c4-0x1400c66ca): 0 runs the
    // handler, 1 reports the event handled without running it, 2 reports it
    // unhandled so the caller's default processing still happens.
    {
        artc::Compositor comp;
        comp.Init(1280, 720);
        comp.SetProps("70.1", {{"w", "100"}, {"h", "100"}, {"left", "0"}, {"top", "0"}});
        const_cast<artc::Layer &>(comp.Layers().front()).texture = 1;
        artc::LuaEngine ev;
        Check(ev.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for filter codes");
        Check(ev.DoString("fired=0; function onFilterClick(e,p) fired=fired+1 end;"
                          "e:tag{'lyevent', id='70.1', type='click', handler='calllua',"
                          "['function']='onFilterClick'}", "filter-click-setup"),
              "register the filtered click");
        ev.SetWaiting(true);
        Check(ev.DoString("e:setEventFilter(function(e,nm,p) return 1 end)",
                          "filter-code-1"), "install a code-1 filter");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(ev.IsWaiting(), "filter code 1 consumes the click");
        Check(ev.DoString("assert(fired==0)", "code1-no-handler"),
              "filter code 1 skips the registered handler");
        Check(ev.DoString("e:setEventFilter(function(e,nm,p) return 2 end)",
                          "filter-code-2"), "install a code-2 filter");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(!ev.IsWaiting(), "filter code 2 continues with the default handling");
        Check(ev.DoString("assert(fired==0)", "code2-no-handler"),
              "filter code 2 skips the registered handler");
        Check(ev.DoString("e:setEventFilter(nil)", "filter-code-clear"), "clear the filter");
    }

    // ---- click penetration: a click reaches the layer underneath --------
    // A click registration with a non-zero penetration byte lets the click
    // continue to the next layer with a click event (0x1400df4db); the first
    // layer keeps the framework's cursor routing.
    {
        artc::Compositor pc;
        pc.Init(1280, 720);
        pc.SetProps("pen.a", {{"left", "0"}, {"top", "0"}, {"w", "100"}, {"h", "100"}});
        pc.SetProps("pen.b", {{"left", "0"}, {"top", "0"}, {"w", "100"}, {"h", "100"}});
        for (const auto &layer : pc.Layers())
            const_cast<artc::Layer &>(layer).texture = 1;
        const auto hits = pc.HitLayers(10, 10);
        Check(hits.size() >= 2, "both stacked layers are hit");
        const std::string top = hits[0], bottom = hits[1];
        artc::LuaEngine pe;
        Check(pe.Init(&packs, ini, "windows", 1280, 720, &pc), "lua init for penetration");
        Check(pe.DoString("pa=0; pb=0; function penA() pa=pa+1 end;"
                          "function penB() pb=pb+1 end", "pen-handlers"),
              "define penetration handlers");
        Check(pe.DispatchTag("lyevent", {{"id", top}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "penA"}}, false),
              "register the top click");
        Check(pe.DispatchTag("lyevent", {{"id", bottom}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "penB"}}, false),
              "register the bottom click");
        pe.ClickAt(10, 10);
        pe.RunEnterFrame();
        Check(pe.DoString("assert(pa==1 and pb==0, 'a='..pa..' b='..pb)", "pen-off"),
              "without penetration only the top layer fires");
        Check(pe.DispatchTag("lyevent", {{"id", top}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "penA"},
                                         {"penetration", "1"}}, false),
              "make the top registration penetrate");
        pe.ClickAt(10, 10);
        pe.RunEnterFrame();
        Check(pe.DoString("assert(pa==2 and pb==1, 'a='..pa..' b='..pb)", "pen-on"),
              "penetration bubbles the click to the layer underneath");
        Check(pe.DispatchTag("lyevent", {{"id", top}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "penA"},
                                         {"penetration", "0"}}, false),
              "disable penetration with a single 0");
        pe.ClickAt(10, 10);
        pe.RunEnterFrame();
        Check(pe.DoString("assert(pa==3 and pb==1, 'a='..pa..' b='..pb)", "pen-single-zero"),
              "the one-byte value 0 means no penetration");
    }

    // ---- lyevent re-registration keeps identity attrs (save/load grid) --
    // system/ui/save.lua re-registers the slot click with mode=enable and the
    // handler attrs but no `key`; the original keeps the key in the event
    // record, so btn_clickex can move btn.cursor and btn_click acts. Replacing
    // the attrs wholesale left btn.cursor nil and made load slots dead.
    {
        artc::Compositor rc;
        rc.Init(1280, 720);
        artc::LuaEngine re;
        Check(re.Init(&packs, ini, "windows", 1280, 720, &rc), "lua init for rekey");
        Check(re.DoString("e:tag{'lyc', id='rekey', width='32', height='32',"
                          " color='ff0000'};"
                          "seenKey=nil; clickRan=0;"
                          "function rekeyEx(e,p) seenKey=p.key end;"
                          "function rekeyClick(e,p) clickRan=clickRan+1 end",
                          "rekey-handlers"), "define rekey handlers");
        Check(re.DispatchTag("lyevent", {{"id", "rekey"}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "rekeyEx"},
                                         {"click", "rekeyClick"},
                                         {"key", "bt_save01"},
                                         {"mode", "init"}}, false),
              "register the slot click with a key");
        Check(re.DispatchTag("lyevent", {{"id", "rekey"}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "rekeyEx"},
                                         {"click", "rekeyClick"},
                                         {"mode", "enable"}}, false),
              "re-register it for mode=enable without the key");
        re.ClickAt(5, 5);
        re.RunEnterFrame();
        Check(re.DoString("assert(seenKey=='bt_save01' and clickRan==1, "
                          "'k='..tostring(seenKey)..' n='..clickRan)", "rekey-kept"),
              "the re-registration keeps the key and still fires the click");
        // Mode-only updates must still gate the (kept) handler.
        Check(re.DispatchTag("lyevent", {{"id", "rekey"}, {"type", "click"},
                                         {"mode", "disable"}}, false),
              "disable the slot");
        re.ClickAt(5, 5);
        re.RunEnterFrame();
        Check(re.DoString("assert(clickRan==1, 'n='..clickRan)", "rekey-disabled"),
              "a disabled slot does not fire");
        Check(re.DispatchTag("lyevent", {{"id", "rekey"}, {"type", "click"},
                                         {"mode", "enable"}}, false),
              "re-enable the slot");
        re.ClickAt(5, 5);
        re.RunEnterFrame();
        Check(re.DoString("assert(clickRan==2 and seenKey=='bt_save01', "
                          "'k='..tostring(seenKey)..' n='..clickRan)", "rekey-enabled"),
              "re-enabling keeps the key and fires again");
    }

    // ---- DumpUiClickables: TSV geometry + key for the audit driver ------
    {
        artc::Compositor dc;
        dc.Init(1280, 720);
        artc::LuaEngine de;
        Check(de.Init(&packs, ini, "windows", 1280, 720, &dc), "lua init for ui dump");
        Check(de.DoString("e:tag{'lyc', id='dump.bt', width='64', height='32',"
                          " color='00ff00'}", "ui-dump-layer"), "create the dump layer");
        Check(de.DispatchTag("lyevent", {{"id", "dump.bt"}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "btn_clickex"},
                                         {"click", "btn_click"},
                                         {"key", "bt_dump"},
                                         {"name", "dump"},
                                         {"mode", "init"}}, false),
              "register the dump click");
        const auto path = std::filesystem::temp_directory_path() /
                          ("artc-ui-dump-" + std::to_string(
                              std::chrono::steady_clock::now().time_since_epoch().count()) + ".tsv");
        Check(de.DumpUiClickables(path.string()), "dump clickables");
        std::ifstream in(path);
        std::string body((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        in.close();
        std::filesystem::remove(path);
        Check(body.find("dump.bt\t") != std::string::npos &&
              body.find("bt_dump") != std::string::npos &&
              body.find("dump\t") != std::string::npos,
              "the dump carries id/key/name for the clickable layer");
    }

    // ---- drag: transparent drag surface fallback + filtered dragin ------
    // The backlog's full-screen 500.0.drag sits below its text, so the exact
    // hit is a text layer; BeginDrag must fall back to the topmost layer with
    // a drag event. If the framework's event filter consumes dragin, the drag
    // must not start (moving the transparent surface would shift the UI).
    {
        artc::Compositor dc;
        dc.Init(800, 600);
        artc::LuaEngine de;
        Check(de.Init(&packs, ini, "windows", 800, 600, &dc), "lua init for drag surface");
        Check(de.DoString(
                  "dragIn=0; dragMoves=0; dragOut=0;"
                  "function dragInFn() dragIn=dragIn+1 end;"
                  "function dragMoveFn() dragMoves=dragMoves+1 end;"
                  "function dragOutFn() dragOut=dragOut+1 end;"
                  "e:tag{'lyc', id='drag.base', width='200', height='200', color='00000000'};"
                  "e:tag{'lyprop', id='drag.base', left='0', top='0',"
                  " draggable='1', dragarea='0,0,800,600'};"
                  "e:tag{'lyc', id='drag.top', width='200', height='200', color='ff0000'};"
                  "e:tag{'lyprop', id='drag.top', left='0', top='0'};"
                  "e:tag{'lyevent', id='drag.base', type='dragin', handler='calllua',"
                  " ['function']='dragInFn'};"
                  "e:tag{'lyevent', id='drag.base', type='drag', handler='calllua',"
                  " ['function']='dragMoveFn'};"
                  "e:tag{'lyevent', id='drag.base', type='dragout', handler='calllua',"
                  " ['function']='dragOutFn'}", "drag-setup"),
              "create the transparent drag surface");
        de.BeginDrag(50, 50);
        de.DragMove(150, 120);
        de.EndDrag();
        Check(de.DoString("assert(dragIn==1 and dragMoves==1 and dragOut==1,"
                          " 'i='..dragIn..' m='..dragMoves..' o='..dragOut)", "drag-run"),
              "a press over the text child starts the underlying drag surface");
        Check(dc.GetLayerInfo("drag.base").left == 100 &&
              dc.GetLayerInfo("drag.base").top == 70,
              "the fallback drag moves the surface by the pointer delta");

        artc::Compositor dc2;
        dc2.Init(800, 600);
        artc::LuaEngine de2;
        Check(de2.Init(&packs, ini, "windows", 800, 600, &dc2), "lua init for filtered drag");
        Check(de2.DoString(
                  "fDragIn=0;"
                  "function fIn() fDragIn=fDragIn+1 end;"
                  "e:setEventFilter(function(nm,p) return 1 end);"
                  "e:tag{'lyc', id='drag.base', width='200', height='200', color='00000000'};"
                  "e:tag{'lyprop', id='drag.base', left='0', top='0',"
                  " draggable='1', dragarea='0,0,800,600'};"
                  "e:tag{'lyc', id='drag.top', width='200', height='200', color='ff0000'};"
                  "e:tag{'lyevent', id='drag.base', type='dragin', handler='calllua',"
                  " ['function']='fIn'}", "filtered-drag-setup"),
              "create the filtered drag surface");
        de2.BeginDrag(50, 50);
        de2.DragMove(150, 120);
        de2.EndDrag();
        Check(de2.DoString("assert(fDragIn==0)", "filtered-drag"),
              "a filtered dragin does not fire");
        Check(dc2.GetLayerInfo("drag.base").left == 0,
              "a filtered drag must not move the transparent surface");
    }

    // ---- setonclick and lyevent write the same ILayer event slot ---------
    // 0x1400df54a → ILayer::SetEvent 0x1400a4a50, the same slots [lyevent]
    // uses; the newest registration wins and the Lua filter receives the
    // registration name ("setonclick" vs "lyevent").
    {
        artc::Compositor comp;
        comp.Init(1280, 720);
        comp.SetProps("70.2", {{"w", "100"}, {"h", "100"}, {"left", "0"}, {"top", "0"}});
        const_cast<artc::Layer &>(comp.Layers().front()).texture = 1;
        artc::LuaEngine ev;
        Check(ev.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for seton slots");
        Check(ev.DoString("seen=''; setonHits=0; lyHits=0;"
                          "function onSetonClick(e,p) setonHits=setonHits+1 end;"
                          "function onLyClick(e,p) lyHits=lyHits+1 end;"
                          "e:setEventFilter(function(e,nm,p) seen=nm return 0 end)",
                          "seton-slot-setup"), "define slot handlers and a name filter");
        Check(ev.DispatchTag("setonclick", {{"id", "70.2"}, {"handler", "calllua"},
                                            {"function", "onSetonClick"}}, false),
              "register setonclick");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(ev.DoString("assert(setonHits==1 and lyHits==0 and seen=='setonclick', "
                          "'s='..setonHits..' l='..lyHits..' seen='..seen)", "setonclick-fires"),
              "setonclick fires from the shared click slot and the filter sees its name");
        Check(ev.DispatchTag("lyevent", {{"id", "70.2"}, {"type", "click"},
                                         {"handler", "calllua"},
                                         {"function", "onLyClick"}}, false),
              "register lyevent over the same layer");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(ev.DoString("assert(setonHits==1 and lyHits==1 and seen=='lyevent', "
                          "'s='..setonHits..' l='..lyHits..' seen='..seen)", "lyevent-wins"),
              "lyevent replaces the setonclick slot and the filter sees lyevent");
        Check(ev.DispatchTag("delonclick", {{"id", "70.2"}}, false), "delonclick clears the slot");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(ev.DoString("assert(setonHits==1 and lyHits==1)", "delon-clears"),
              "delonclick removes the shared click slot");
        Check(ev.DispatchTag("setonclick", {{"id", "no-such-layer"},
                                            {"function", "onSetonClick"}}, false),
              "an unknown layer id is accepted as a no-op");
        ev.ClickAt(10, 10);
        ev.RunEnterFrame();
        Check(ev.DoString("assert(setonHits==1)", "unknown-layer-no-op"),
              "an unknown layer id registers nothing");
    }

    // ---- setonpush: only filter code 1 stops the rest of the frame's keys --
    // A handler that runs reports "unhandled" (dispatcher returns 1), so the
    // remaining pressed keys are still dispatched; a code-1 filter consumes
    // the key and breaks the loop (0x1400c0d11 / 0x1400c0dbe).
    {
        artc::LuaEngine pk;
        Check(pk.Init(&packs, ini, "windows", 1280, 720), "lua init for push keys");
        Check(pk.DoString("pa=0; pb=0; function pushA() pa=pa+1 end;"
                          "function pushB() pb=pb+1 end", "push-handlers"),
              "define the push handlers");
        Check(pk.DispatchTag("setonpush", {{"key", "5"}, {"function", "pushA"}}, false),
              "register key 5");
        Check(pk.DispatchTag("setonpush", {{"key", "6"}, {"function", "pushB"}}, false),
              "register key 6");
        pk.PushKeyDown(5);
        pk.PushKeyDown(6);
        pk.RunEnterFrame();
        Check(pk.DoString("assert(pa==1 and pb==1, 'a='..pa..' b='..pb)", "push-both"),
              "a running handler leaves the frame's other keys alone");
        pk.EndFrame();
        pk.PushKeyUp(5);
        pk.PushKeyUp(6);
        pk.RunEnterFrame();
        pk.EndFrame();
        Check(pk.DoString("pa=0; pb=0; e:setEventFilter(function(e,nm,p) "
                          "if nm=='setonpush' then return 1 end return 0 end)",
                          "push-filter"), "install a consuming push filter");
        pk.PushKeyDown(5);
        pk.PushKeyDown(6);
        pk.RunEnterFrame();
        Check(pk.DoString("assert(pa==0 and pb==0, 'a='..pa..' b='..pb)", "push-consumed"),
              "filter code 1 skips the handler and stops the frame's key dispatch");
    }

    // ---- setonpush auto-repeat: repeat face fires on held-key pulses ------
    // Windows sends repeated WM_KEYDOWNs while a key is held; the host now
    // forwards them. The default face ignores a repeat (Decide is a down
    // edge), the keyrepeat face fires once per pulse (input table vtable+0x18).
    {
        artc::LuaEngine rp;
        Check(rp.Init(&packs, ini, "windows", 1280, 720), "lua init for push repeat");
        Check(rp.DoString("da=0; ra=0; function defA() da=da+1 end;"
                          "function repA() ra=ra+1 end", "repeat-handlers"),
              "define repeat handlers");
        Check(rp.DispatchTag("setonpush", {{"key", "7"}, {"function", "defA"}}, false),
              "register the default face");
        Check(rp.DispatchTag("setonpush", {{"key", "8"}, {"keyrepeat", "1"},
                                           {"function", "repA"}}, false),
              "register the keyrepeat face");
        rp.PushKeyDown(7);
        rp.PushKeyDown(8);
        rp.RunEnterFrame();
        rp.EndFrame();
        Check(rp.DoString("assert(da==1 and ra==1, 'd='..da..' r='..ra)", "repeat-press"),
              "the first press fires both faces once");
        // Held-key pulses arrive without a key-up, exactly like the OS repeat.
        rp.PushKeyDown(7);
        rp.PushKeyDown(8);
        rp.RunEnterFrame();
        rp.EndFrame();
        Check(rp.DoString("assert(da==1 and ra==2, 'd='..da..' r='..ra)", "repeat-held"),
              "a repeat pulse fires only the keyrepeat face");
        rp.PushKeyUp(7);
        rp.PushKeyUp(8);
        rp.RunEnterFrame();
        rp.EndFrame();
    }

    // ---- setoncontrolskipin: filter gets the registered attrs, code 1 wins -
    // keyevent.lua:21-22 returns 1 for both control-skip names, so the
    // registered label="last" handler must never run (init.lua:346-347).
    {
        artc::LuaEngine fc;
        Check(fc.Init(&packs, ini, "windows", 1280, 720), "lua init for controlskip filter");
        Check(fc.DoString("ctrlSeen=''; ctrlHits=0;"
                          "function onCtrlFilter(e,p) ctrlHits=ctrlHits+1 end;"
                          "e:setEventFilter(function(e,nm,p) "
                          "if nm=='setoncontrolskipin' then ctrlSeen=tostring(p.label) return 1 end "
                          "return 0 end);"
                          "e:tag{'keyconfig', role='14', keys='17'};"
                          "e:tag{'setoncontrolskipin', label='last', handler='calllua',"
                          "['function']='onCtrlFilter'}", "ctrl-filter-setup"),
              "register the filtered control-skip event");
        fc.PushKeyDown(17);
        fc.RunEnterFrame();
        Check(fc.DoString("assert(ctrlSeen=='last', 'seen='..ctrlSeen)", "ctrl-filter-attrs"),
              "the filter receives the registered attrs, not a synthetic key");
        Check(fc.DoString("assert(ctrlHits==0, 'n='..ctrlHits)", "ctrl-filter-code1"),
              "filter code 1 keeps the registered handler from running");
        fc.PushKeyUp(17);
        fc.RunEnterFrame();
        fc.EndFrame();
    }

    // ---- caption: no data clears the window title ------------------------
    {
        artc::LuaEngine cap;
        Check(cap.Init(&packs, ini, "windows", 1280, 720), "lua init for caption");
        std::string title = "(unset)";
        cap.SetCaptionHandler([&title](const std::string &t) { title = t; });
        Check(cap.DispatchTag("caption", {{"data", "HENPRI"}}, false), "caption with data");
        Check(title == "HENPRI", "the caption is set");
        Check(cap.DispatchTag("caption", {}, false), "caption without data");
        Check(title.empty(), "a caption without data clears the title");
    }

    // ---- avoid: parameters stored; the overlay follows activity ----------
    // 0x1400ca1c0 only stores file/windowbutton; setAvoid loads the image into
    // a top-most layer and publishes s.status.avoid.
    {
        artc::Compositor comp;
        artc::LuaEngine av;
        Check(av.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for avoid");
        Check(av.DispatchTag("avoid", {{"file", "track.tga"}, {"windowbutton", "2"}}, false),
              "avoid with a file");
        // An empty file keeps the old name; windowbutton always rewrites (so a
        // bare [avoid] resets the policy to 0).
        Check(av.DispatchTag("avoid", {{"file", ""}}, false), "avoid with an empty file");
        Check(av.DispatchTag("avoid", {{"file", "track.tga"}, {"windowbutton", "0"}}, false),
              "avoid with swallow policy");
        Check(!av.AvoidActive(), "avoid starts inactive");
        av.SetAvoid(true);
        Check(av.AvoidActive(), "avoid turns on");
        Check(comp.GetLayerInfo("9990.avoid").found, "the overlay layer exists while avoiding");
        Check(av.DoString("assert(e:var('s.status.avoid') == '1', "
                          "'v=' .. tostring(e:var('s.status.avoid')))", "avoid-var-on"),
              "s.status.avoid is published");
        av.SetAvoid(false);
        Check(!av.AvoidActive(), "avoid turns off");
        Check(!comp.GetLayerInfo("9990.avoid").found, "the overlay layer is removed");
        Check(av.DoString("assert(e:var('s.status.avoid') == '0', "
                          "'v=' .. tostring(e:var('s.status.avoid')))", "avoid-var-off"),
              "s.status.avoid clears");
        // Without [avoid] the activation hook must not do anything.
        artc::Compositor comp2;
        artc::LuaEngine av2;
        Check(av2.Init(&packs, ini, "windows", 1280, 720, &comp2), "lua init for avoid-less");
        av2.SetAvoid(true);
        Check(!av2.AvoidActive() && !comp2.GetLayerInfo("9990.avoid").found,
              "no [avoid] file means the hook is a no-op");
    }

    // ---- slider: engine-composed track + knob with onslide(int) ----------
    // HENPRI.exe 0x1400caa40: two layers, orientation from width|height, the
    // initial knob position from var_name, and every drag reports an int.
    {
        artc::Compositor comp;
        artc::LuaEngine sl;
        Check(sl.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for slider");
        Check(sl.DoString("sliderValues = {}\n"
                          "function onSlide(v) sliderValues[#sliderValues+1] = v end",
                          "slider-handler"), "define the slider handler");
        Check(sl.DispatchTag("var", {{"name", "t.sliderval"}, {"data", "25"}}, false),
              "set the slider variable");
        Check(sl.DispatchTag("slider", {{"id", "sl"}, {"x", "0"}, {"y", "0"},
                                        {"width", "64"}, {"var_min", "0"},
                                        {"var_max", "100"}, {"var_name", "t.sliderval"},
                                        {"background_path", "track.tga"},
                                        {"controller_path", "knob.tga"},
                                        {"onslide", "onSlide"}}, false),
              "create a horizontal slider");
        const auto knob = comp.GetLayerInfo("sl.knob");
        Check(knob.found && knob.left > 13.5f && knob.left < 14.5f,
              "the knob starts at 25% of the track (got " +
                  std::to_string(knob.left) + ")");
        // A click on the track jumps the knob and reports the value.
        sl.ClickAt(56, 4);
        sl.RunEnterFrame();
        Check(sl.DoString("assert(#sliderValues == 1 and sliderValues[1] == 100, "
                          "'v=' .. tostring(sliderValues[1]))", "slider-click"),
              "clicking the track end reports the maximum");
        // Dragging reports intermediate values.
        sl.BeginDrag(0, 4);
        sl.DragMove(28, 4);
        sl.EndDrag();
        Check(sl.DoString("assert(#sliderValues == 3 and sliderValues[2] == 0 and "
                          "sliderValues[3] == 50, 'n=' .. #sliderValues .. "
                          "' last=' .. tostring(sliderValues[#sliderValues]))",
                          "slider-drag"),
              "pressing at the start reports 0, dragging to the middle 50");
        const auto moved = comp.GetLayerInfo("sl.knob");
        Check(moved.left > 27.5f && moved.left < 28.5f, "the knob follows the drag");
        // uidel removes the widget and its layers.
        Check(sl.DispatchTag("uidel", {{"id", "sl"}}, false), "uidel the slider");
        Check(!comp.GetLayerInfo("sl").found && !comp.GetLayerInfo("sl.knob").found,
              "uidel removes both slider layers");
    }

    // ---- save/load restores the audible state ----------------------------
    // The original records the playing tags in its save object and replays
    // them on load (0x140121330); the framework intentionally does not stop
    // sound on load and never re-issues these tags itself.
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::Compositor comp;
        const fs::path root = fs::temp_directory_path() /
                              ("artc_audio_ckpt_" + std::to_string(
                                   std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root);
        artc::LuaEngine au;
        Check(au.Init(&packs, ini, "windows", 1280, 720, &comp, &out, &snd),
              "lua init for audio checkpoint");
        au.SetSaveDir(root.string());
        Check(au.DoString("function onSaveH(e, p) return true end\n"
                          "function onLoadH(e, p) end\n"
                          "e:setEventHandler{onSave='onSaveH', onLoad='onLoadH'}",
                          "audio-ckpt-handlers"),
              "register save/load handlers");
        Check(au.DispatchTag("splay", {{"file", ":bgm/a.ogg"}, {"gain", "700"},
                                       {"time", "0"}}, false),
              "play BGM a");
        Check(au.DispatchTag("seplay", {{"id", "3"}, {"file", ":se/b.ogg"},
                                        {"gain", "800"}, {"time", "0"}}, false),
              "play SE 3 b");
        Check(au.SaveSnapshot("save9999.dat"), "save with audio state");
        Check(au.DispatchTag("sstop", {{"time", "0"}}, false), "stop BGM");
        Check(au.DispatchTag("seplay", {{"id", "3"}, {"file", ":se/c.ogg"},
                                        {"gain", "100"}, {"time", "0"}}, false),
              "play a different SE");
        out.played_files.clear();
        Check(au.LoadSnapshot("save9999.dat"), "load with audio state");
        Check(snd.IsPlaying("bgm"), "BGM is playing after the load");
        Check(snd.IsPlaying("3"), "SE 3 is playing after the load");
        bool bgm_a = false, se_b = false;
        for (const auto &f : out.played_files) {
            if (f.find("a.ogg") != std::string::npos) bgm_a = true;
            if (f.find("b.ogg") != std::string::npos) se_b = true;
        }
        Check(bgm_a && se_b, "the loaded audio replays the saved files");
        fs::remove_all(root);
    }

    // ---- fade without gain targets 0; seplay skippable=1 skips -----------
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine au;
        Check(au.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for fade/skippable");
        Check(au.DispatchTag("splay", {{"file", ":bgm/x.ogg"}, {"gain", "1000"},
                                       {"time", "0"}}, false),
              "play BGM at full volume");
        au.RunEnterFrame();
        Check(out.last_gain == 1000, "BGM starts at the requested gain");
        Check(au.DispatchTag("sfade", {{"time", "0"}}, false), "sfade without gain");
        au.RunEnterFrame();
        Check(out.last_gain == 0, "a fade without gain targets silence (got " +
                                      std::to_string(out.last_gain) + ")");
        // seplay skippable=1 is dropped while fast-forwarding, kept otherwise.
        Check(au.DispatchTag("seplay", {{"id", "8"}, {"file", ":se/x.ogg"},
                                        {"skippable", "1"}, {"time", "0"}}, false),
              "skippable SE while not skipping");
        Check(snd.IsPlaying("8"), "not skipping: the skippable SE plays");
        Check(au.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false), "engage skip");
        Check(au.DispatchTag("seplay", {{"id", "9"}, {"file", ":se/y.ogg"},
                                        {"skippable", "1"}, {"time", "0"}}, false),
              "skippable SE while skipping");
        Check(!snd.IsPlaying("9"), "skipping: the skippable SE is dropped");
        Check(au.DispatchTag("seplay", {{"id", "10"}, {"file", ":se/z.ogg"},
                                        {"time", "0"}}, false),
              "non-skippable SE while skipping");
        Check(snd.IsPlaying("10"), "a plain SE still plays while skipping");
        Check(au.DispatchTag("exec", {{"command", "skip"}, {"mode", "0"}}, false), "disengage skip");
    }

    // ---- exec window commands go to the host ---------------------------
    {
        artc::LuaEngine win;
        Check(win.Init(&packs, ini, "windows", 1280, 720), "lua init for window commands");
        std::vector<std::string> cmds;
        win.SetWindowCommandHandler([&cmds](const std::string &c) { cmds.push_back(c); });
        Check(win.DispatchTag("exec", {{"command", "fullscreen"}}, false), "exec fullscreen");
        Check(win.DispatchTag("exec", {{"command", "minimize"}}, false), "exec minimize");
        Check(cmds.size() == 2 && cmds[0] == "fullscreen" && cmds[1] == "minimize",
              "window commands reach the host handler");
        Check(win.DispatchTag("exec", {{"command", "automode"}, {"mode", "0"}}, false),
              "automode still handled in-engine");
        Check(cmds.size() == 2, "automode is not a window command");
    }

    // ---- setonsoundfinish: full tag table, armed only for live channels --
    // The original attaches the whole tag table to the sound source
    // (0x1400df0c0 / 0x1400ae4b0) and ignores an id that never existed; the
    // old polling fired on the next frame for any unknown id and dropped the
    // extra attributes (se.lua's voice chain reads p.fl / p.md / p.ct).
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine sf;
        Check(sf.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for sound finish");
        Check(sf.DoString("soundDone = {};\n"
                          "function onSoundDone(e, p)\n"
                          "  soundDone[#soundDone+1] = tostring(p.id)..':'..tostring(p.fl)\n"
                          "end", "sound-finish-handler"),
              "define the sound-finish handler");
        Check(sf.DispatchTag("setonsoundfinish", {{"id", "9"}, {"handler", "calllua"},
                                                  {"function", "onSoundDone"}}, false),
              "arm an unknown id");
        sf.RunEnterFrame();
        Check(sf.DoString("assert(#soundDone == 0, 'n=' .. #soundDone)", "check-unknown"),
              "an id that never played does not fire");
        Check(sf.DispatchTag("seplay", {{"id", "5"}, {"file", ":se/x.ogg"},
                                        {"time", "0"}}, false),
              "play SE 5");
        Check(sf.DispatchTag("setonsoundfinish", {{"id", "5"}, {"handler", "calllua"},
                                                  {"function", "onSoundDone"},
                                                  {"fl", "voice"}}, false),
              "arm SE 5 with extra attributes");
        sf.RunEnterFrame();
        Check(sf.DoString("assert(#soundDone == 0, 'n=' .. #soundDone)", "check-still"),
              "a playing channel does not fire");
        // A natural end (backend EOF) fires; an explicit stop must not.
        snd.FinishChannel("5");
        sf.RunEnterFrame();
        Check(sf.DoString("assert(#soundDone == 1 and soundDone[1] == '5:voice', "
                          "'d=' .. tostring(soundDone[1]))", "check-fired"),
              "the event carries the whole tag table");
        // delonsoundfinish removes the armed event.
        Check(sf.DispatchTag("seplay", {{"id", "6"}, {"file", ":se/y.ogg"},
                                        {"time", "0"}}, false),
              "play SE 6");
        Check(sf.DispatchTag("setonsoundfinish", {{"id", "6"}, {"handler", "calllua"},
                                                  {"function", "onSoundDone"}}, false),
              "arm SE 6");
        Check(sf.DispatchTag("delonsoundfinish", {{"id", "6"}}, false), "disarm SE 6");
        snd.FinishChannel("6");
        sf.RunEnterFrame();
        Check(sf.DoString("assert(#soundDone == 1, 'n=' .. #soundDone)", "check-disarm"),
              "delonsoundfinish cancels the event");
        // An explicit sestop never runs the finish callback (the original's
        // Stop does not invoke CSoundPlayer+0x50).
        Check(sf.DispatchTag("seplay", {{"id", "7"}, {"file", ":se/z.ogg"},
                                        {"time", "0"}}, false), "play SE 7");
        Check(sf.DispatchTag("setonsoundfinish", {{"id", "7"}, {"handler", "calllua"},
                                                  {"function", "onSoundDone"}}, false),
              "arm SE 7");
        sf.RunEnterFrame();
        Check(sf.DispatchTag("sestop", {{"id", "7"}, {"time", "0"}}, false), "stop SE 7");
        sf.RunEnterFrame();
        Check(sf.DoString("assert(#soundDone == 1, 'n=' .. #soundDone)", "check-stop"),
              "an explicit stop does not fire setonsoundfinish");
    }

    // ---- wait: video= completes immediately when no movie is live, and
    // input=2 is "skip-mode only" (not click-skippable, no-op while skipping)
    // ----------------------------------------------------------------------
    {
        artc::Compositor comp;
        artc::LuaEngine w;
        Check(w.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for wait");
        Check(w.DispatchTag("wait", {{"video", "missingmovie"}}, false),
              "wait video=missing dispatches");
        Check(!w.IsWaiting(), "a movie that is not live does not hold the wait");
        Check(w.DispatchTag("wait", {{"time", "120"}, {"input", "2"}}, false),
              "wait input=2 dispatches");
        Check(w.IsWaiting(), "input=2 waits while skip is off");
        w.ClickAt(10, 10);
        w.RunEnterFrame();
        Check(w.IsWaiting(), "input=2 is not click-skippable");
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
        w.RunEnterFrame();
        Check(!w.IsWaiting(), "the timed wait expires");
        // While the engine skip switch is on, an input=2 wait is a no-op
        // (fast-forward does not stop at the movie wait).
        Check(w.DispatchTag("exec", {{"command", "skip"}, {"mode", "1"}}, false), "enable skip");
        Check(w.DispatchTag("wait", {{"time", "1000"}, {"input", "2"}}, false),
              "wait input=2 while skipping dispatches");
        Check(!w.IsWaiting(), "input=2 is a no-op while skipping");
        Check(w.DispatchTag("exec", {{"command", "skip"}, {"mode", "0"}}, false), "disable skip");
    }

    // ---- volume factors: s.sevol x s.segain.<id> / s.bgmvol --------------
    // The original multiplies every voice by its manager's master volume and,
    // for SE channels, by s.segain.<id> (HENPRI.exe 0x1400ae870). This title's
    // config sliders write those variables; without them the sliders did
    // nothing and SE played at 1/0.95 too loud.
    {
        SilentAudio out;
        artc::AudioChannels snd(out);
        artc::LuaEngine vol;
        Check(vol.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &snd),
              "lua init for volume");
        Check(vol.DoString("e:tag{'var', name='s.sevol', data='400'};"
                           "e:tag{'var', name='s.segain.7', data='500'}",
                           "set-volumes"),
              "set the SE master and channel factors");
        Check(vol.DispatchTag("seplay", {{"id", "7"}, {"file", ":se/x.ogg"},
                                         {"gain", "1000"}, {"time", "0"}}, false),
              "seplay with volume factors");
        vol.RunEnterFrame();
        Check(out.last_gain == 200, "SE gain is gain x sevol x segain (got " +
                                        std::to_string(out.last_gain) + ")");
        Check(vol.DoString("e:tag{'var', name='s.sevol', data='800'}", "raise-sevol"),
              "raise the SE master at runtime");
        vol.RunEnterFrame();
        Check(out.last_gain == 400, "a master change re-scales the playing voice (got " +
                                        std::to_string(out.last_gain) + ")");
        Check(vol.DoString("e:tag{'var', name='s.bgmvol', data='600'}", "set-bgmvol"),
              "set the BGM master");
        Check(vol.DispatchTag("splay", {{"file", ":bgm/x.ogg"}, {"gain", "1000"},
                                        {"time", "0"}}, false),
              "splay with the BGM master");
        vol.RunEnterFrame();
        Check(out.last_gain == 600, "BGM gain is gain x bgmvol (got " +
                                        std::to_string(out.last_gain) + ")");
    }

    // ---- trans: type=0 cuts immediately, input=0 makes the wait unskippable
    // HENPRI.exe 0x1400e10c0: type=0 discards the retained frame and the
    // script does not wait; type=1/2 keep it and the following [wait] holds
    // for the transition; input=0 means a tap cannot skip it.
    {
        artc::Compositor comp;
        artc::LuaEngine tr;
        Check(tr.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for trans");
        Check(tr.DispatchTag("trans", {{"type", "0"}, {"time", "100"}}, false),
              "trans type=0 dispatches");
        Check(tr.DispatchTag("wait", {{"scenario", "1"}}, false), "wait after type=0");
        Check(!tr.IsWaiting(), "type=0 leaves no transition for the wait to hold");
        Check(tr.DispatchTag("trans", {{"type", "1"}, {"time", "100"}}, false),
              "trans type=1 dispatches");
        Check(tr.DispatchTag("wait", {{"scenario", "1"}, {"input", "1"}}, false),
              "wait after type=1");
        Check(tr.IsWaiting(), "type=1 holds the wait for the transition");
        tr.ClickAt(10, 10);
        tr.RunEnterFrame();
        Check(!tr.IsWaiting(), "a tap skips a plain transition");
        Check(tr.DispatchTag("trans", {{"type", "1"}, {"time", "100"},
                                       {"input", "0"}}, false),
              "trans with input=0 dispatches");
        Check(tr.DispatchTag("wait", {{"scenario", "1"}}, false), "wait after input=0");
        tr.ClickAt(10, 10);
        tr.RunEnterFrame();
        Check(tr.IsWaiting(), "input=0 blocks the tap skip");
    }

    // ---- lyc: colour-only layers, centre anchor, rebuild resets ----------
    // ENGINE-REVERSE.md §1.5.3 (lyc): a missing image falls back to
    // width+height+color, the new layer is anchored at its bitmap centre and
    // a same-id layer is deleted first (lydel) so a rebuild starts clean.
    {
        artc::Compositor comp;
        artc::LuaEngine ly;
        Check(ly.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for lyc");
        Check(ly.DispatchTag("lyc", {{"id", "bar"}, {"width", "640"},
                                     {"height", "80"}, {"color", "00000000"}},
                             false),
              "lyc colour-only dispatches");
        const auto info = comp.GetLayerInfo("bar");
        Check(info.found, "lyc created the colour layer");
        Check(info.width == 640 && info.height == 80, "lyc used width/height");
        Check(info.anchorx == 320 && info.anchory == 40,
              "lyc anchors at the bitmap centre");
        Check(ly.DispatchTag("lyprop", {{"id", "bar"}, {"alpha", "0"}}, false),
              "lyprop alpha on the colour layer");
        Check(comp.GetLayerInfo("bar").alpha < 1.0f, "alpha was applied");
        Check(ly.DispatchTag("lyc", {{"id", "bar"}, {"width", "10"},
                                     {"height", "10"}, {"color", "ffffff"}},
                             false),
              "lyc rebuilds the same id");
        const auto rebuilt = comp.GetLayerInfo("bar");
        Check(rebuilt.width == 10 && rebuilt.height == 10, "rebuild resized");
        Check(rebuilt.alpha > 254.0f, "rebuild reset the properties");
        Check(rebuilt.anchorx == 5 && rebuilt.anchory == 5,
              "rebuild re-centres the anchor");
        // Incomplete colour layer: no image, no usable size -> no layer, and
        // the script keeps running (the original only reports).
        Check(ly.DispatchTag("lyc", {{"id", "bad"}, {"width", "0"}}, false),
              "lyc without file or size does not crash");
        Check(!comp.GetLayerInfo("bad").found, "lyc left no layer behind");
    }

    // ---- stubs that are stubs in the original too ------------------------
    for (const char *stub : {"lua", "statusbar", "vibrate", "purchase", "trophy",
                             "uidel"}) {
        Check(lua.DispatchTag(stub, {}, false), std::string(stub) + " dispatches");
    }

    // ---- audio fade aliases (same handlers in the original registry) ------
    // HENPRI.exe registers sfadein/sfadeout/sefadein/sefadeout to the very
    // same functions as splay/sstop/seplay/sestop, so the aliases must behave
    // identically instead of falling through as unknown tags.
    {
        artc::AudioChannels sounds(audio_out);
        artc::LuaEngine audio_lua;
        Check(audio_lua.Init(&packs, ini, "windows", 1280, 720, nullptr,
                             &audio_out, &sounds),
              "lua init with audio");
        auto play = [&](const char *tag, std::vector<std::pair<std::string, std::string>> attrs) {
            return audio_lua.DispatchTag(tag, attrs, false);
        };
        Check(play("sfadein", {{"file", ":bgm/test.ogg"}, {"gain", "500"}, {"time", "0"}}),
              "sfadein dispatches");
        Check(sounds.IsPlaying("bgm"), "sfadein starts the BGM channel like splay");
        Check(play("sfadeout", {{"time", "0"}}), "sfadeout dispatches");
        Check(!sounds.IsPlaying("bgm"), "sfadeout stops the BGM channel like sstop");
        Check(play("sefadein", {{"id", "1"}, {"file", ":se/test.ogg"}, {"time", "0"}}),
              "sefadein dispatches");
        Check(sounds.IsPlaying("1"), "sefadein starts the SE channel like seplay");
        Check(play("sefadeout", {{"id", "1"}, {"time", "0"}}), "sefadeout dispatches");
        Check(!sounds.IsPlaying("1"), "sefadeout stops the SE channel like sestop");
    }

    // ---- tag: dynamic dispatch of the described tag -----------------------
    {
        std::string caption;
        lua.SetCaptionHandler([&caption](const std::string &t) { caption = t; });
        Check(lua.DispatchTag("tag", {{"data", "caption,data,HENPRI"}}, false),
              "[tag] dispatches the described tag");
        Check(caption == "HENPRI", "[tag] reached the caption handler");
        // No data: nothing to dispatch, and the call must not hang or crash.
        Check(lua.DispatchTag("tag", {}, false), "[tag] without data is inert");
        // Self-reference terminates: [tag data="tag"] has no data left.
        Check(lua.DispatchTag("tag", {{"data", "tag"}}, false),
              "[tag] self reference terminates");
        // Unknown inner tag: dispatched through the bridge, nothing happens.
        Check(lua.DispatchTag("tag", {{"data", "noSuchEngineTag,a,1"}}, false),
              "[tag] unknown inner tag is inert");
        caption.clear();
        Check(lua.DispatchTag("tag", {{"data", "caption,data,"}}, false),
              "[tag] empty value pair dispatches");
        Check(caption.empty(), "[tag] empty value clears the caption");
    }

    // ---- Async HTTP mailbox UAF & cancel on LuaEngine destruction ---------
    {
        std::function<void(artc::LuaEngine::HttpResult)> captured_done;
        uint64_t started_id = 0, cancelled_id = 0;
        {
            artc::LuaEngine http_eng;
            Check(http_eng.Init(&packs, ini, "windows", 1280, 720), "lua init for http uaf");
            http_eng.SetHttpHandler([&](uint64_t id, const artc::LuaEngine::HttpRequest &,
                                        std::function<void(artc::LuaEngine::HttpResult)> done) {
                started_id = id;
                captured_done = std::move(done);
            });
            http_eng.SetHttpCancelHandler([&](uint64_t id) { cancelled_id = id; });
            Check(http_eng.DispatchTag("httpget", {{"url", "https://example.invalid/x"},
                                                   {"data", "t.res"}, {"code", "t.code"}}, false),
                  "httpget starts async request");
            Check(started_id != 0 && static_cast<bool>(captured_done),
                  "http callback captured");
        }
        Check(cancelled_id == started_id, "~LuaEngine cancels inflight HTTP task");
        // Invoking the host completion callback after LuaEngine destruction must be a safe no-op.
        artc::LuaEngine::HttpResult resp;
        resp.code = 200;
        resp.data = "late-response";
        captured_done(std::move(resp));
    }

    // ---- Dangling AudioChannels scale provider cleared on ~LuaEngine ------
    {
        SilentAudio out;
        artc::AudioChannels sounds(out);
        {
            artc::LuaEngine temp;
            Check(temp.Init(&packs, ini, "windows", 1280, 720, nullptr, &out, &sounds),
                  "lua init for audio scale cleanup");
            Check(temp.DispatchTag("splay", {{"file", ":bgm/x.ogg"}, {"gain", "800"},
                                             {"time", "0"}}, false),
                  "play BGM before LuaEngine destruction");
        }
        // ~LuaEngine cleared SetScaleProvider({}); updating AudioChannels must not UAF.
        sounds.Update(1000.0);
        sounds.Update(2000.0);
    }

    // ---- Non-string Lua errors (error({})) across error handlers ----------
    {
        artc::LuaEngine err_eng;
        Check(err_eng.Init(&packs, ini, "windows", 1280, 720), "lua init for non-string errors");
        Check(!err_eng.DoString("error({})", "table-error"), "DoString catches table error");
        Check(err_eng.DoString("function bad_cb() error({code=42}) end\n"
                               "function bad_flt() error(123) end\n"
                               "e:setEventFilter(function() error({}) end)\n"
                               "e:setTagFilter(function() error({}) end)", "define-bad-cbs"),
              "define callbacks throwing table errors");
        Check(!err_eng.CallGlobal("bad_cb"), "CallGlobal handles table error safely");
        Check(!err_eng.CallEvent("bad_cb", {{"k", "v"}}, false), "CallEvent handles table error safely");
        Check(err_eng.DispatchTag("caption", {{"data", "ok"}}, true),
              "DispatchTag survives tag filter throwing table error");
        err_eng.ClickAt(5, 5);
        err_eng.RunEnterFrame();
    }

    // ---- Unskippable IME wait resists ClickAt / Enter key -----------------
    {
        FakeTextInput fake;
        artc::LuaEngine ime_eng;
        Check(ime_eng.Init(&packs, ini, "windows", 1280, 720), "lua init for unskippable ime");
        ime_eng.SetFixedClock(true);
        ime_eng.SetFixedTime(0);
        ime_eng.SetTextInputBackend(&fake);
        Check(ime_eng.DispatchTag("ime", {{"type", "field"}, {"varname", "t.in"},
                                          {"left", "0"}, {"top", "0"},
                                          {"width", "100"}, {"height", "30"}}, false),
              "open ime field");
        Check(ime_eng.IsWaiting() && ime_eng.TextInputActive(), "ime entered wait");
        ime_eng.ClickAt(20, 20);
        ime_eng.PushKeyDown(13);
        ime_eng.RunEnterFrame();
        ime_eng.PushKeyUp(13);
        ime_eng.RunEnterFrame();
        Check(ime_eng.IsWaiting() && ime_eng.TextInputActive(),
              "ClickAt and Enter cannot bypass unskippable IME wait");
        fake.text = "done";
        fake.committed = true;
        ime_eng.SetFixedTime(1100);
        ime_eng.RunEnterFrame();
        Check(!ime_eng.IsWaiting() && !ime_eng.TextInputActive(),
              "IME closes only on host commit");
    }

    // ---- TagRandom INT64_MAX/INT64_MIN unsigned range (no UB overflow) ----
    {
        artc::LuaEngine rnd;
        Check(rnd.Init(&packs, ini, "windows", 1280, 720), "lua init for random");
        Check(rnd.DoString("e:tag{'var', name='t.r1', system='random', min='0'}\n"
                           "e:tag{'var', name='t.r2', system='random', min='-9223372036854775808', max='9223372036854775807'}\n"
                           "e:tag{'var', name='t.r3', system='random', min='7', max='7'}\n"
                           "assert(e:var('t.r1') ~= '' and e:var('t.r2') ~= '' and e:var('t.r3') == '7')",
                           "random-bounds"),
              "TagRandom handles full int64 range without signed overflow");
    }

    // ---- Stage 2 built-ins & TagGenericSetOn must not fall through to _G --
    {
        artc::LuaEngine disp;
        Check(disp.Init(&packs, ini, "windows", 1280, 720), "lua init for tag dispatch");
        Check(disp.DoString("g_print_called = 0; g_hidein_called = 0\n"
                            "function print(...) g_print_called = g_print_called + 1 end\n"
                            "function setonhidein(...) g_hidein_called = g_hidein_called + 1 end\n"
                            "e:tag{'print', data='headless'}\n"
                            "e:tag{'setonhidein', handler='calllua', ['function']='noop'}\n"
                            "assert(g_print_called == 0, 'print=' .. g_print_called)\n"
                            "assert(g_hidein_called == 0, 'hidein=' .. g_hidein_called)",
                            "no-stage3-fallthrough"),
              "matched built-in tags and seton* do not fall through to Lua globals");
    }

    // ---- Popped Lua strings & reentrant callback container safety ---------
    {
        artc::Compositor comp;
        artc::LuaEngine safe;
        Check(safe.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for reentrancy");
        comp.SetProps("btn.1", {{"x", "0"}, {"y", "0"}, {"w", "100"}, {"h", "100"}});
        for (auto &l : const_cast<std::vector<artc::Layer> &>(comp.Layers()))
            if (l.id == "btn.1") l.texture = 1;
        Check(safe.DoString(R"(
            -- Numeric keys/values in lyevent, enqueueTag, setMagicPath exercise
            -- lua_tostring conversions before lua_pop.
            e:lyevent{id=101, type='click', [1]='ignored', extra=42}
            e:enqueueTag{'caption', data=999, [2]='x'}
            e:setMagicPath{['bg']='image/bg', [3]=123}
            reent = 0
            function on_over(e, p)
                reent = reent + 1
                e:tag{'lydel', id='btn.1'}
            end
            function on_auto(e, p)
                reent = reent + 1
                e:tag{'delonautomodein'}
                e:tag{'setonautomodein', handler='calllua', ['function']='on_auto', extra='x'}
            end
            function on_hide(e, p)
                reent = reent + 1
                e:tag{'delonhidein'}
            end
            function on_wb(e, p)
                reent = reent + 1
                e:tag{'delonwindowbutton', button='0'}
            end
            e:tag{'lyevent', id='btn.1', type='rollover', handler='calllua', ['function']='on_over'}
            e:tag{'setonautomodein', handler='calllua', ['function']='on_auto'}
            e:tag{'setonhidein', handler='calllua', ['function']='on_hide'}
            e:tag{'setonwindowbutton', button='0', handler='calllua', ['function']='on_wb'}
        )", "reentrancy-setup"), "setup reentrant callbacks");
        safe.SetMousePoint(50, 50);
        safe.DispatchTag("exec", {{"command", "automode"}, {"mode", "1"}}, false);
        safe.DispatchTag("hide", {{"mode", "1"}}, false);
        safe.NotifyWindowButton(0);
        Check(safe.DoString("assert(reent == 4, 'reent=' .. reent)", "reent-count"),
              "reentrant mutation of named_events_/hover/window_button_events_ is safe");
    }

    // ---- Null guards: TagVideo without audio_ & l_include without packs ---
    {
        artc::Compositor comp;
        artc::LuaEngine null_eng;
        Check(null_eng.Init(nullptr, ini, "windows", 1280, 720, &comp, nullptr, nullptr),
              "lua init without packs or audio");
        Check(null_eng.DispatchTag("video", {{"id", "v"}, {"file", "movie.ogv"}}, false),
              "TagVideo without packs/audio does not crash");
        Check(null_eng.DoString("e:include('missing.lua')", "include-no-packs"),
              "e:include without PackManager does not crash");
    }

    // ---- SaveSystemData / SaveSnapshot variable bank scoping --------------
    {
        const fs::path bank_dir = dir / "var-banks";
        fs::create_directories(bank_dir);
        artc::LuaEngine bank;
        bank.SetSaveDir(bank_dir.string());
        Check(bank.Init(&packs, ini, "windows", 1280, 720), "lua init for var bank scoping");
        Check(bank.DoString("function onSave(e,p) end\n"
                            "e:setEventHandler{onSave='onSave'}\n"
                            "e:tag{'var', name='g.flag', data='1'}\n"
                            "e:tag{'var', name='s.bgmvol', data='750'}\n"
                            "e:tag{'var', name='t.temp', data='tmp'}\n"
                            "e:tag{'var', name='scr_local', data='slot_val'}",
                            "seed-var-banks"),
              "populate g.*, s.*, t.*, and scenario variables");
        Check(bank.SaveSystemData(), "SaveSystemData succeeds");
        {
            std::vector<uint8_t> sys_bytes;
            artc::VariableBank sys_vars;
            Check(artc::ReadSaveFile((bank_dir / "system.dat").string(), sys_bytes) &&
                  artc::DecodeVariableBank(sys_bytes, false, sys_vars),
                  "decode system.dat");
            Check(sys_vars.count("g.flag") == 1 &&
                  sys_vars.count("s.bgmvol") == 1 &&
                  sys_vars.count("t.temp") == 0 &&
                  sys_vars.count("scr_local") == 0,
                  "SaveSystemData saves only g.* and s.* variables");
        }
        Check(bank.SaveSnapshot("slot01.dat"), "SaveSnapshot succeeds");
        {
            std::vector<uint8_t> slot_bytes;
            artc::NativeSave slot_native;
            std::string serr;
            Check(artc::ReadSaveFile((bank_dir / "slot01.dat").string(), slot_bytes) &&
                  artc::DecodeNativeSave(slot_bytes, slot_native, serr),
                  "decode slot01.dat");
            Check(slot_native.variables.count("scr_local") == 1 &&
                  slot_native.variables.count("g.flag") == 0 &&
                  slot_native.variables.count("s.bgmvol") == 0 &&
                  slot_native.variables.count("t.temp") == 0,
                  "SaveSnapshot native BOWS bank excludes g.*, s.*, and t.* variables");
        }
    }

    // ---- Windows RE parity: get_message_layer_height, get_message_tags,
    // get_font, get_exe_parameter, file_crc, convertEncoding,
    // getScriptStack().reservedCommands, s.videovol, SetNativeCallHandler ---
    {
        artc::Compositor comp;
        artc::AsbRunner runner;
        artc::LuaEngine par;
        Check(par.Init(&packs, ini, "windows", 1280, 720, &comp), "lua init for RE parity");
        par.SetScriptRunner(&runner);
        runner.SetPackSource(&packs);
        runner.SetLuaEngine(&par);
        // s.videovol / s.bgmvol / s.sevol seeded to 1000
        Check(par.DoString("assert(e:var('s.videovol') == '1000' and "
                           "e:var('s.bgmvol') == '1000' and e:var('s.sevol') == '1000')",
                           "check-vol-defaults"),
              "s.videovol/s.bgmvol/s.sevol seeded to 1000");
        // get_message_layer_height returns rendered height (not font box height)
        Check(par.DoString("e:tag{'chgmsg', id='adv'}\n"
                           "e:tag{'font', face='f.ttf', size='24', height='300', spacebottom='-8'}\n"
                           "e:tag{'print', data='Hello'}\n"
                           "e:tag{'var', name='t.mh', system='get_message_layer_height'}\n"
                           "e:tag{'var', name='t.mt', system='get_message_tags', id='adv', allfont='1'}\n"
                           "e:tag{'var', name='t.ft.0', data='stale'}\n"
                           "e:tag{'var', name='t.ft', system='get_font', monospace='1'}\n"
                           "e:tag{'var', name='t.ep', system='get_exe_parameter'}\n"
                           "e:tag{'var', name='t.crc', system='file_crc', file='system.ini'}\n"
                           "e:tag{'/chgmsg'}",
                           "parity-vars"),
              "dispatch RE parity var queries");
        const int rendered_h = static_cast<int>(comp.GetLayerInfo("adv").height);
        Check(rendered_h > 0 && rendered_h != 300,
              "rendered height differs from font box height");
        Check(par.DoString("assert(tonumber(e:var('t.mh')) == " + std::to_string(rendered_h) +
                           ", 'mh=' .. tostring(e:var('t.mh')))", "check-mh"),
              "get_message_layer_height returns rendered text height");
        Check(par.DoString("local t0 = e:var('t.mt.0'); local t1 = e:var('t.mt.1')\n"
                           "assert(t0:find('spacebottom,-8', 1, true) and t1 == '0', 't0=' .. t0 .. ' t1=' .. t1)\n"
                           "assert(e:var('t.ft.0') == '0')\n"
                           "assert(e:var('t.ep') == '')", "check-tags-font-exe"),
              "get_message_tags includes spacebottom + sentinel, get_font emits 0, get_exe_parameter emits ''");
        std::vector<uint8_t> ini_raw;
        Check(packs.Read("system.ini", ini_raw), "read system.ini for crc check");
        const uLong expect_crc = ::crc32(0L, ini_raw.data(), static_cast<uInt>(ini_raw.size()));
        char crc_hex[16];
        std::snprintf(crc_hex, sizeof(crc_hex), "%08x", static_cast<unsigned>(expect_crc & 0xffffffffu));
        Check(par.DoString(std::string("assert(e:var('t.crc') == '") + crc_hex + "')", "check-crc"),
              "file_crc computes exact lowercase 8-char hex CRC32");
        // e:convertEncoding UTF-8 <-> Shift-JIS/CP932 round-trip (including 0x5C trail-byte chars)
        Check(par.DoString("local src = 'テスト表ソ'\n"
                           "local sj = e:convertEncoding{from='utf8', to='sjis', source=src}\n"
                           "assert(type(sj) == 'string' and #sj == 10 and sj ~= src)\n"
                           "local back = e:convertEncoding{from='sjis', to='utf8', source=sj}\n"
                           "assert(back == src, 'roundtrip mismatch')", "check-convert-encoding"),
              "e:convertEncoding round-trips UTF-8 <-> SJIS/CP932");
        // e:getScriptStack() exposes .reservedCommands from tag_queue_
        runner.LoadBootAnchor("system.ini");
        Check(par.DoString("e:enqueueTag{'calllua', handler='calllua', ['function']='resume_fn'}\n"
                           "local ss = e:getScriptStack()\n"
                           "assert(#ss >= 1)\n"
                           "local rc = ss[#ss].reservedCommands\n"
                           "assert(type(rc) == 'table' and #rc >= 1)\n"
                           "assert(rc[#rc][1] == 'calllua' and rc[#rc].parameter.handler == 'calllua' and rc[#rc].parameter['function'] == 'resume_fn')",
                           "check-reserved-commands"),
              "getScriptStack exposes reservedCommands with parameter table");
        // SetNativeCallHandler bridges [callnative] when installed
        par.SetNativeCallHandler([](const std::string &mod, const std::string &method,
                                    const std::string &param) -> std::string {
            return mod + ":" + method + ":" + param;
        });
        Check(par.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                             {"method", "GetDllVersion"},
                                             {"param", "p"},
                                             {"result", "t.nv"}}, false),
              "callnative with host handler");
        Check(par.DoString("assert(e:var('t.nv') == 'iarsys64.dll:GetDllVersion:p')", "check-nv"),
              "SetNativeCallHandler writes result variable");

        // --- Modular [callnative] registry & built-in iarsys64.dll module ---
        Check(artc::NormalizeNativeModuleName("  C:\\Game\\DLL\\IARSYS64.DLL ") == "iarsys64.dll",
              "NormalizeNativeModuleName strips whitespace, Windows path, and lowercases");
        Check(artc::NormalizeNativeModuleName("plugins/CustomMod.dll") == "custommod.dll",
              "NormalizeNativeModuleName strips POSIX path and lowercases");

        artc::LuaEngine reg_lua;
        Check(reg_lua.Init(&packs, ini, "windows", 1280, 720), "init lua for native registry");
        int last_w = 0, last_h = 0, last_x = 0, last_y = 0;
        artc::IarsysWindowHooks hooks;
        hooks.get_desktop_size = [](int &w, int &h) { w = 1920; h = 1080; return true; };
        hooks.get_window_position = [](artc::IarsysWindowHooks::Rect &r) {
            r = {10, 20, 1280, 720};
            return true;
        };
        hooks.set_window_size = [&](int w, int h) { last_w = w; last_h = h; return true; };
        hooks.set_window_position = [&](int x, int y, int w, int h) {
            last_x = x; last_y = y; last_w = w; last_h = h; return true;
        };
        hooks.get_exec_name = []() { return std::string("Sample.exe"); };
        artc::RegisterBuiltinIarsysModule(reg_lua, hooks);
        Check(reg_lua.HasNativeModule("IARSYS64.DLL"), "HasNativeModule matches case-insensitively");
        Check(reg_lua.HasNativeModule("iarsys64"), "HasNativeModule matches without .dll suffix");
        Check(reg_lua.HasNativeModule("dll/iarsys32.dll"), "HasNativeModule matches path-prefixed alias");

        // Case-insensitive + path-prefixed + suffix-less lookups on built-in iarsys64.dll
        for (const char *mod_name : {"iarsys64.dll", "IARSYS64.DLL", "dll\\Iarsys64.dll", "iarsys64", "iarsys32.dll", "iarsys.dll"}) {
            Check(reg_lua.DispatchTag("callnative", {{"module", mod_name},
                                                     {"method", "GetDllVersion"},
                                                     {"result", "t.ver"}}, false),
                  "iarsys GetDllVersion dispatch");
            Check(reg_lua.DoString("assert(e:var('t.ver') == 'Ver.22.2.1623')", "check-iarsys-ver"),
                  std::string("iarsys GetDllVersion matches for ") + mod_name);
        }
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "GetExecName"},
                                                 {"result", "t.exe"}}, false),
              "iarsys GetExecName dispatch");
        Check(reg_lua.DoString("assert(e:var('t.exe') == 'Sample.exe')", "check-iarsys-exe"),
              "iarsys GetExecName returns hook string");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "GetDesktopSize"},
                                                 {"result", "t.desk"}}, false),
              "iarsys GetDesktopSize dispatch");
        Check(reg_lua.DoString("assert(e:var('t.desk') == '0,0,1920,1080')", "check-iarsys-desk"),
              "iarsys GetDesktopSize formats 0,0,W,H");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "GetWindowPosition"},
                                                 {"result", "t.pos"}}, false),
              "iarsys GetWindowPosition dispatch");
        Check(reg_lua.DoString("assert(e:var('t.pos') == '10,20,1280,720')", "check-iarsys-pos"),
              "iarsys GetWindowPosition formats L,T,W,H");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "SetWindowSize"},
                                                 {"param", "1600X900"},
                                                 {"result", "t.sws"}}, false),
              "iarsys SetWindowSize dispatch");
        Check(last_w == 1600 && last_h == 900 &&
                  reg_lua.DoString("assert(e:var('t.sws') == '1')", "check-iarsys-sws"),
              "iarsys SetWindowSize parses WxH and returns 1");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "SetWindowSize"},
                                                 {"param", "not-a-size"},
                                                 {"result", "t.sws_bad"}}, false),
              "iarsys malformed SetWindowSize dispatch");
        Check(reg_lua.DoString("assert(e:var('t.sws_bad') == '')", "check-iarsys-sws-bad"),
              "iarsys malformed SetWindowSize returns empty string");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "SetWindowPosition"},
                                                 {"param", "50,60,1024,576"},
                                                 {"result", "t.swp"}}, false),
              "iarsys SetWindowPosition dispatch");
        Check(last_x == 50 && last_y == 60 && last_w == 1024 && last_h == 576 &&
                  reg_lua.DoString("assert(e:var('t.swp') == '1')", "check-iarsys-swp"),
              "iarsys SetWindowPosition parses X,Y,W,H and returns 1");
        Check(reg_lua.DispatchTag("callnative", {{"module", "iarsys64.dll"},
                                                 {"method", "UnknownMethod"},
                                                 {"result", "t.unkm"}}, false),
              "iarsys unknown method dispatch");
        Check(reg_lua.DoString("assert(e:var('t.unkm') == '')", "check-iarsys-unkm"),
              "iarsys unknown method returns empty string");

        // Custom module registration coexists with iarsys64.dll and takes
        // precedence over legacy SetNativeCallHandler fallback.
        reg_lua.RegisterNativeModule("CustomPlugin.DLL",
            [](const std::string &method, const std::string &param) -> std::string {
                return method + "=" + param;
            });
        Check(reg_lua.DispatchTag("callnative", {{"module", "customplugin.dll"},
                                                 {"method", "Ping"},
                                                 {"param", "42"},
                                                 {"result", "t.plug"}}, false),
              "custom native module dispatch");
        Check(reg_lua.DoString("assert(e:var('t.plug') == 'Ping=42')", "check-custom-plug"),
              "custom native module returns expected value");
        reg_lua.UnregisterNativeModule("CUSTOMPLUGIN");
        Check(!reg_lua.HasNativeModule("customplugin.dll") &&
                  !reg_lua.HasNativeModule("customplugin"),
              "UnregisterNativeModule removes module regardless of .dll suffix");

        // Re-registering without .dll overrides an existing .dll registration cleanly.
        reg_lua.RegisterNativeModule("OverrideMod.dll",
            [](const std::string &, const std::string &) { return std::string("v1"); });
        reg_lua.RegisterNativeModule("overridemod",
            [](const std::string &, const std::string &) { return std::string("v2"); });
        Check(reg_lua.DispatchTag("callnative", {{"module", "OVERRIDEMOD.DLL"},
                                                 {"method", "M"},
                                                 {"result", "t.ovr"}}, false),
              "overridden module dispatches");
        Check(reg_lua.DoString("assert(e:var('t.ovr') == 'v2')", "check-override-mod"),
              "re-registering without .dll replaces prior .dll handler");
        reg_lua.RegisterNativeModule("overridemod.dll", nullptr);
        Check(!reg_lua.HasNativeModule("overridemod"),
              "RegisterNativeModule(nullptr) unregisters across .dll suffix variants");

        // Unknown DLL emits exactly ONE kLogWarn diagnostic per normalized DLL name
        // (including with/without .dll suffix).
        int warn_count = 0;
        std::string last_warn;
        artc::SetLogSink([&](int level, const std::string &msg) {
            if (level == artc::kLogWarn &&
                (msg.find("unknown_drm") != std::string::npos ||
                 msg.find("UNKNOWN_DRM") != std::string::npos)) {
                ++warn_count;
                last_warn = msg;
            }
        });
        Check(reg_lua.DispatchTag("callnative", {{"module", "unknown_drm.dll"},
                                                 {"method", "Init"},
                                                 {"result", "t.drm1"}}, false),
              "unknown DLL first call");
        Check(reg_lua.DispatchTag("callnative", {{"module", "UNKNOWN_DRM.DLL"},
                                                 {"method", "Verify"},
                                                 {"result", "t.drm2"}}, false),
              "unknown DLL second call (uppercase, different method)");
        Check(reg_lua.DispatchTag("callnative", {{"module", "sub/unknown_drm.dll"},
                                                 {"method", "Init"},
                                                 {"result", "t.drm3"}}, false),
              "unknown DLL third call (path-prefixed)");
        Check(reg_lua.DispatchTag("callnative", {{"module", "unknown_drm"},
                                                 {"method", "Check"},
                                                 {"result", "t.drm4"}}, false),
              "unknown DLL fourth call (suffix-less)");
        artc::SetLogSink({});
        Check(warn_count == 1,
              "unknown DLL emits exactly one diagnostic warning across repeated/case/suffix-varied calls");
        Check(reg_lua.DoString("assert(e:var('t.drm1') == '' and e:var('t.drm2') == '' and "
                               "e:var('t.drm3') == '' and e:var('t.drm4') == '')",
                               "check-unknown-drm-empty"),
              "unknown DLL calls all return empty string");
    }

    fs::remove_all(dir);
    if (g_failures) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "host_bridge_regressions: all checks passed\n";
    return 0;
}
