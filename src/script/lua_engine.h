// lua_engine.h — Lua 5.1 embedding with the `e` bridge table.
//
// Lua host API exposed to game scripts:
//   * `e:tag{ name, key=value, ... }` dispatches an engine tag; the `var` tag
//     stores system values (`system="os"|"screen_width"|"screen_height"`)
//   * `e:var(name)` reads a stored variable
//   * `e:isFileExists(path)` / `e:include(path)` resolve against the pack chain
//   * `e:debug(msg)` emits a debug line
//   * unknown `e.*` calls are logged as UNIMPLEMENTED (M0 discovery mechanism)
//   * globals DEBUG_MODE / DEBUG_LEVEL mirror the ini.DebugMode/ini.DebugLevel
//     settings and are settable from the script via the `debug` tag
#pragma once
#include "config/ini.h"
#include "pack/pack_manager.h"
#include "input/input_state.h"
#include "input/auto_read.h"
#include "script/dialog_request.h"
#include "util/snapshot_image.h"
#include "util/text.h"

#include "lua.hpp"
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct lua_State;

namespace artc {

class Compositor;
class VideoPlayer;
class EmotePlayer;
class Audio;
struct SavedCommand;
class AudioChannels;
class AsbRunner;
struct CheckpointV2;

class LuaEngine {
public:
    // ---- host text input backend ([ime]) ---------------------------------
    // The original field branch creates a real Win32 EDIT child window and
    // lets the system IME own composition/candidates (0x1401909c1); the other
    // branch is an IME overlay it paints itself. A host implements this
    // interface with the platform text control (NSTextField on macOS,
    // InputMethodManager/InputConnection on Android); the engine owns the wait
    // state (4), the rect (ctx+0x98..0xac) and the `varname` writeback.
    struct TextInputRequest {
        bool field = false;         // type == "field"
        float left = 0, top = 0, width = 0, height = 0;  // game/stage coords
        std::string initial;        // `default` (UTF-8)
        std::string varname;        // empty = no writeback target
    };
    struct TextInputState {
        std::string text;           // current control text (realtime)
        std::string composing;      // marked/composition text (overlay branch)
        bool committed = false;     // Enter/confirm
        bool closed = false;        // host session ended by itself
    };
    class TextInputBackend {
    public:
        virtual ~TextInputBackend() = default;
        virtual void Open(const TextInputRequest &request) = 0;
        // Every frame while the session is active: keep the control on the
        // rect (the original pump calls field->slot1 each frame, 0x1400c2995).
        virtual void SetRect(const TextInputRequest &request) = 0;
        virtual TextInputState Poll() = 0;
        virtual void Close() = 0;
    };
    void SetTextInputBackend(TextInputBackend *backend) { text_input_backend_ = backend; }
    bool TextInputActive() const { return text_input_active_; }
    const TextInputRequest &CurrentTextInput() const { return text_input_request_; }

    // `systemIni` supplies screen size / os defaults for the `var` tag.
    // `audio`/`sounds` are non-owning (EngineContext owns them); null means
    // the audio tags no-op (headless/CLI hosts).
    bool Init(PackManager *packs, const Ini &systemIni, const std::string &osName,
              int screenWidth, int screenHeight, Compositor *compositor = nullptr,
              Audio *audio = nullptr, AudioChannels *sounds = nullptr);
    // Load and execute a Lua source from the pack chain (e.g. "system/init.lua").
    bool RunPackScript(const std::string &path, std::string *errorOut);
    // Execute a Lua chunk (used by the iet [lua] blocks).
    bool DoString(const std::string &code, const std::string &chunk);
    // Call a global Lua function, passing the engine bridge table as arg 1
    // (first.iet: [calllua function="system_initlua"] receives the engine).
    bool CallGlobal(const std::string &fn);
    bool CallGlobalInternal(const std::string &fn, bool quiet);
    // Call a global Lua function as fn(e, params) — the framework calllua
    // convention. Used by TagCallLua and by the script runners' native
    // [calllua function=... ...] lines (load_start reads param.file).
    bool CallEvent(const std::string &fn,
                   const std::vector<std::pair<std::string, std::string>> &param,
                   bool quiet);
    // Dispatch an engine tag through the e:tag bridge (iet [tag ...] lines).
    // `apply_filter` is false for engine-internal queued tags (eqwait drains)
    // so the framework's tag filter cannot re-enqueue itself.
    // Run the tag filter (function or per-tag table). Returns 0 allow, 1 block,
    // 2 replace (fills *replacement).
    int FilterTag(const std::string &tag,
                  const std::vector<std::pair<std::string, std::string>> &attrs,
                  std::string *replacement);
    bool DispatchTag(const std::string &tag,
                     const std::vector<std::pair<std::string, std::string>> &attrs,
                     bool apply_filter = true);
    std::string ResolveValue(const std::string& value) const;

    // Macro variable scopes (text .iet KAG-style macros): the script runner
    // seeds a macro's tag attributes as script variables on entry
    // ([終端 time=1000] reads $time inside the macro body) and the outer
    // values are restored when the macro returns. Values are ResolveValue'd
    // up front so an argument may reference an outer variable another
    // argument shadows. Scopes nest with the macro call stack.
    void PushVarScope(const std::vector<std::pair<std::string, std::string>> &attrs);
    void PopVarScope();
    void ClearVarScopes();

    // ---- input & frame hooks (M2.2) ----
    // The engine feeds normalized input (key ids per official key_id spec:
    // 1 = tap, 8 = back, 13 = enter, ...) and drives onEnterFrame each frame.
    void PushKeyDown(int key);          // press (sets down + down edge)
    void PushKeyUp(int key);            // release (clears down, sets up edge)
    void SetMousePoint(float x, float y);
    // [mouse autohide=ms] — hide the cursor after the pointer has been idle
    // for `ms` milliseconds; 0 forces it back (0x1400c9f62 + the main loop
    // check at 0x1400c06f9).
    void UpdateMouseAutohide();
    void SetTouchCount(int count);
    // Run the frame-bound Lua work: the registered onEnterFrame handler
    // (framework "vsync"). Call once per presented frame, then EndFrame.
    bool RunEnterFrame();
    void EndFrame();                    // clear per-frame edges
    // lifecycle audio mute (shell onPause/onResume hooks)
    void PauseAudio();
    void ResumeAudio();
    // Freeze e:now() / timed [wait] so park/resume does not skip the
    // scene. wait_until_ is an absolute steady_clock deadline.
    void PauseClock();
    void ResumeClock();

    // The [jump file=… label=…] tag hands control to the native script runner.
    void SetJumpHandler(std::function<void(const std::string &file,
                                           const std::string &label)> cb) {
        jump_handler_ = std::move(cb);
    }
    // [call …] = [jump] with a return address (estag nesting); the runner
    // resumes from its saved frame when the called script [return]s.
    void SetCallHandler(std::function<void(const std::string &file,
                                           const std::string &label)> cb) {
        call_handler_ = std::move(cb);
    }

    // e:enqueueTag / eqtag — queued tags the engine runs at the next wait
    // point (the framework queues its startup jump this way).
    bool EnqueueTag(const std::string &name,
                    const std::vector<std::pair<std::string, std::string>> &attrs);
    // Pop one queued tag. Returns false when the queue is empty.
    bool PopQueuedTag(std::string *name,
                      std::vector<std::pair<std::string, std::string>> *attrs);
    bool HasQueuedTag() const { return !tag_queue_.empty(); }
    // Peek the name of the next queued tag ("" when empty) — lets the host
    // step loop pick up eqwait's pending "wait" at a command boundary.
    std::string QueuedTagName() const {
        return tag_queue_.empty() ? std::string() : tag_queue_.front().first;
    }
    // Explicit files are context-independent; bare labels still need the
    // host to preserve the parked caller before resolving them.
    bool QueuedTagHasExplicitFile() const {
        if (tag_queue_.empty()) return false;
        for (const auto& attr : tag_queue_.front().second)
            if (attr.first == "file" && !attr.second.empty()) return true;
        return false;
    }
    // Layer-event registration. The framework emits two kinds of lyevent
    // tags for the same (id, type): handler registrations (they name a
    // callback via function=/click=/over=/out=) and mode toggles from
    // btnstat (mode=enable/disable, no callback). A mode toggle must never
    // drop the handler registered earlier, and a mode-only registration
    // must never fire by itself.
    struct LyeventEntry {
        std::vector<std::pair<std::string, std::string>> attrs;
        bool has_handler = false;
        bool enabled = true;       // latest mode tag (init/enable → true)
        uint64_t mode_seq = 0;     // registration order of that mode tag
        // Registration tag name: "lyevent" for the modern API, or
        // "setonclick"/"setonrollover"/… for the legacy seton* API. The
        // original dispatcher (0x1400c6640) hands exactly this name to the
        // Lua event filter (it reads it from the stored slot, +8).
        std::string tag_name = "lyevent";
    };
    void StoreLyevent(const std::string &id,
                      const std::vector<std::pair<std::string, std::string>> &attrs,
                      const char *forced_type = nullptr,
                      const char *tag_name = nullptr,
                      bool force_handler = false) {
        std::string ty = forced_type ? forced_type : "click";
        bool handler = false;
        const std::string *mode = nullptr;
        for (const auto &kv : attrs) {
            if (kv.first == "type") { if (!forced_type) ty = kv.second; }
            else if (kv.first == "mode") mode = &kv.second;
            else if (kv.first == "function" || kv.first == "click" ||
                     kv.first == "over" || kv.first == "out" ||
                     kv.first == "handler")
                handler = true;
        }
        auto &e = lyevents_[id][ty];
        const bool modern = !tag_name || std::string(tag_name) == "lyevent";
        if (handler || force_handler || !e.has_handler) {
            // A modern lyevent re-registration (e.g. the save grid's
            // mode=enable/disable pass in system/ui/save.lua) repeats the
            // handler attrs but omits identity attrs such as `key`/`name`.
            // The original stores one tag record per (id,type); replacing it
            // wholesale loses the key and btn_clickex can no longer move
            // btn.cursor, so clicks on the slot do nothing. Merge modern
            // re-registrations, keeping old attrs the new tag does not name.
            if (modern && e.has_handler && !e.attrs.empty()) {
                std::vector<std::pair<std::string, std::string>> merged = e.attrs;
                for (const auto &kv : attrs) {
                    bool replaced = false;
                    for (auto &old : merged)
                        if (old.first == kv.first) { old.second = kv.second; replaced = true; break; }
                    if (!replaced) merged.push_back(kv);
                }
                e.attrs = std::move(merged);
            } else {
                e.attrs = attrs;
            }
        }
        e.has_handler = e.has_handler || handler || force_handler;
        e.tag_name = tag_name && *tag_name ? tag_name : "lyevent";
        if (mode) {
            e.enabled = *mode != "disable";
            e.mode_seq = ++lyevent_seq_;
        }
    }

    // A [stop]/[return] arriving as a tag (e.g. estag_call's final stop)
    // halts the native runner through this hook. The tag name ("stop" or
    // "return") is passed so the host can distinguish the real engine's
    // "stop → 停机等待 eqtag 排水" (pause, don't pop while a wait is queued)
    // from a [return] (always pops the frame).
    void SetCaptionHandler(std::function<void(const std::string &)> cb) {
        caption_handler_ = std::move(cb);
    }
    void SetCursorHandler(std::function<void(bool hidden)> cb) {
        cursor_handler_ = std::move(cb);
    }
    void SetStopHandler(std::function<void(const std::string &tag)> cb) {
        stop_handler_ = std::move(cb);
    }
    // [callnative module=… method=… param=… result=…] — modular per-DLL
    // registry (case-insensitive normalized basename; optional `.dll` suffix
    // tolerated on lookup). Hosts register built-in desktop bridges such as
    // iarsys64.dll via RegisterNativeModule / RegisterBuiltinIarsysModule.
    // SetNativeCallHandler remains as a catch-all fallback for legacy callers;
    // when neither matches, TagCallNative warns once per unknown DLL and
    // stores "".
    using NativeModuleHandler = std::function<std::string(
        const std::string &method, const std::string &param)>;
    void RegisterNativeModule(const std::string &dll_name,
                              NativeModuleHandler handler);
    void UnregisterNativeModule(const std::string &dll_name);
    bool HasNativeModule(const std::string &dll_name) const;

    using NativeCallHandler = std::function<std::string(
        const std::string &module, const std::string &method, const std::string &param)>;
    void SetNativeCallHandler(NativeCallHandler cb) {
        native_call_handler_ = std::move(cb);
    }
    // [openbrowser url=…] — the original hands the URL to the Windows shell.
    // A host that can open links installs an opener here; without one the tag
    // logs and drops the request (the framework's external auth / tweet /
    // custom link buttons are the only users).
    void SetBrowserHandler(std::function<void(const std::string &url)> cb) {
        browser_handler_ = std::move(cb);
    }
    // [exec command=fullscreen|minimize|…] — window commands are the host's
    // business: the original toggles the window (0x1400c29e0) or minimizes it
    // (ShowWindow SW_MINIMIZE/SW_RESTORE). A host without a window leaves the
    // handler unset and the command is logged and dropped.
    void SetWindowCommandHandler(std::function<void(const std::string &cmd)> cb) {
        window_command_handler_ = std::move(cb);
    }
    // [autosave allow=0|1|2] state: the original stores a three-valued mode
    // (HENPRI.exe handler 0x1400ca2d0 compares the single byte against
    // '0'/'1'/'2' and writes 0/1/2 into the engine context; any other value
    // leaves it unchanged).
    int autosave_state() const { return autosave_state_; }
    // Read-only view of a message slot's current font attributes. [font]
    // pushes the previous map and [/font] pops it, so this is what a pop
    // restores; null when the slot has no style of its own.
    const std::map<std::string, std::string> *font_attrs(const std::string &slot) const {
        const auto it = font_of_.find(slot);
        return it == font_of_.end() ? nullptr : &it->second;
    }

    // Queue a completed tap. RunEnterFrame applies the script's input
    // overrides before hit-testing/dispatching it.
    void ClickAt(float x, float y);
    // Draggable-layer state machine (framework slider pins). The host frame
    // loop feeds: BeginDrag on key-1 down when the hit layer is draggable,
    // DragMove on every ACTION_MOVE pointer update, EndDrag on key-1 up.
    void BeginDrag(float x, float y);
    void DragMove(float x, float y);
    void EndDrag();
    // Host cancellation needs a current context: dragout can mutate layers.
    // Clear moved state too, so a later ordinary tap cannot inherit it.
    void CancelDrag();
    // true while the pointer is down and a draggable layer was grabbed — the
    // following up must not fall through to ClickAt (button activation).
    bool DragActive() const { return !drag_id_.empty(); }
    // True once the pointer actually moved during the grab. A zero-move grab is
    // a click on a draggable layer and must still dispatch a click.
    bool DragMoved() const { return drag_moved_; }

    // Locate the lyevent attr table for (layer, event type), walking up the
    // id hierarchy. With out==null only reports existence.
    bool FindLayerEvent(const std::string &id, const std::string &type,
                        std::vector<std::pair<std::string, std::string>> *out) const;
    // Same, plus the registration tag name for the Lua event filter.
    bool FindLayerEvent(const std::string &id, const std::string &type,
                        std::vector<std::pair<std::string, std::string>> *out,
                        std::string *tag_name) const;

    // Click-wait gating: wait tags pause the native runner until a tap.
    void SetWaiting(bool w);
    // Fire onClickWaitIn/Out on wait-state transitions. Guarded by
    // click_wait_announced_ so only actual transitions announce.
    void AnnounceWaitState(bool in_wait);
    void SetTimedWait(int ms, bool accept_input = false);
    bool IsWaiting();
    // Raw boundary query for the runner; unlike IsWaiting it does not expire
    // waits or suppress them while a debug replay is active.
    bool HasWaitState() const { return waiting_; }
    void NotifyScriptStop() { if (auto_stop_stop_) SetAutoMode(false); }
    void NotifyDebugSkipOut();
    // A layer/key handler executes above the interrupted script. Suspend its
    // wait without emitting a click-wait exit; restore it when the handler returns.
    struct WaitState {
        bool waiting, timed, accept_input, announced, sound, transition;
        std::string sound_key, video_key;
        std::chrono::steady_clock::time_point deadline;
        double auto_elapsed;
    };
    WaitState SuspendWait();
    void RestoreWait(const WaitState& state);
    void SetScriptRunner(AsbRunner* runner) { script_runner_ = runner; }
    // Drain the framework's eqtag queue (queued e:tag actions) until empty or
    // until a wait begins. The boot chain queues its logo-sequence jump this
    // way and expects it to run at the line that queued it.
    // Returns true when a queued transfer (jump/call) was dispatched — the
    // caller's linear interpreter must then stop: the script runner owns the
    // flow from that point.
    bool DrainQueuedTags();

    // [reset] tag = engine reboot (language-select flow hands off this way).
    // The host loop polls this once per frame and re-runs the boot chain.
    void RequestReset() { reset_requested_ = true; }
    bool ConsumeResetRequest() {
        const bool r = reset_requested_;
        reset_requested_ = false;
        return r;
    }
    // [exit] tag = the framework's go_exit (title exit → dialog YES). The
    // host loop terminates the app once this is observed.
    void RequestExit() { exit_requested_ = true; }
    bool ConsumeExitRequest() {
        const bool r = exit_requested_;
        exit_requested_ = false;
        return r;
    }

    // System save (engine-side "save" tag, framework syssave→eqtag{"save"}):
    // persist the script-visible variables (set via e:tag{"var", name, data})
    // so a [reset] reboot can restore sys/conf/gscr. The host loop provides
    // the game directory (pack location) through SetSaveDir.
    void SetSaveDir(const std::string &dir);
    const std::string &SaveDir() const { return save_dir_; }
    // Persist / restore the script variable bank (fsave_pluto values) around
    // the [save] tag / a [reset] reboot.
    bool SaveSystemData();
    bool SaveSnapshot(const std::string& file);
    // Shared ARCV-v2 restore path used by the ARCV container and by the
    // sidecar of a native BOWS slot. Validation happens before any mutation.
    bool RestoreCheckpointV2(const CheckpointV2&, const std::string& file,
                             const std::string& onload_fn);
    // Record what is audible right now as checkpoint commands, and replay
    // them on load (the original keeps the same tag tables in its save
    // object; a load must restore BGM/SE, not just the scene).
    void CaptureAudioCheckpoint(std::vector<SavedCommand> &out) const;
    void LoadSystemData();
    bool LoadSnapshot(const std::string& file);

    lua_State *state() const { return L_; }
    // Host hook for the native [dialog] input box (name entry). When unset the
    // request is logged and treated as cancelled.
    void SetDialogHandler(std::function<bool(DialogRequest &)> cb) {
        dialog_handler_ = std::move(cb);
    }
    // E-mote proxies resolve their layer through the live registry so a
    // stale handle (after lydel or a same-id replace) fails soft instead
    // of dangling.
    EmotePlayer *FindEmote(const std::string &id);
    // Identity belongs to the registry entry, not to its reusable layer id.
    std::weak_ptr<const void> EmoteLifetime(const std::string &id) const;
    // E-mote hit test (`contains`/`hitTest`): resolves the layer and runs the
    // shape query against the live compositor transforms.
    bool EmoteHitTest(const std::string &id, const std::string &label, double x, double y);
    // KrKr2-Next: engine clock in ms (same base as e:now()).
    double NowMs() const;
    // KrKr2-Next: fire due setonsoundfinish callbacks (called per frame).
    void PollSoundFinish();
    // Explicit sstop/sestop does not run the registered finish callback in the
    // original (Stop never invokes CSoundPlayer+0x50); drop its registration.
    void CancelSoundFinish(const std::string &channel);

private:
    static int l_tag(lua_State *L);
    // ---- e:tag dispatch (l_tag) ----
    // Handlers are extracted per domain (lua_tags_*.cpp); l_tag itself is a
    // thin dispatcher (lua_tag_dispatch.cpp). Exact-name handlers run after
    // the shared attr map `m` (values ResolveValue'd) is built; raw handlers
    // read attrs straight off the Lua table before `m` exists. A handler
    // returning false mirrors the original if-chain fall-through: a gate
    // (compositor_ / sounds_ / …) was not met, nothing happened and the tag
    // ends as a no-op.
    using TagAttrs = std::map<std::string, std::string>;
    using TagHandler = bool (LuaEngine::*)(const std::string &tag, TagAttrs &m);
    using TagRawHandler = bool (LuaEngine::*)(lua_State *L);
    // Common path: debug log + first-occurrence trace + attr map build.
    TagAttrs TraceAndCollectAttrs(lua_State *L, const std::string &tagname);
    static const std::unordered_map<std::string, TagRawHandler> &RawTagTable();
    static const std::unordered_map<std::string, TagHandler> &TagTable();
    // var / debug (lua_tags_var.cpp)
    bool TagVarRaw(lua_State *L);
    bool TagDebugRaw(lua_State *L);
    // [debugprint level= data=] — debug-channel log line (0x1400c8c50).
    bool TagDebugPrint(const std::string &tag, TagAttrs &m);
    // [debugreload dialog=] — discard the loaded scripts and reload the
    // current one (0x1400c8dc0); a non-"0" dialog only logs here (no MessageBox).
    bool TagDebugReload(const std::string &tag, TagAttrs &m);
    // [httpget]/[httppost] — one handler, method by tag name (0x1400ea700).
    bool TagHttp(const std::string &tag, TagAttrs &m);
    // input / auto-mode / event registries (lua_tags_input.cpp)
    bool TagAutoMode(const std::string &tag, TagAttrs &m);
    bool TagExecAutoMode(const std::string &tag, TagAttrs &m);
    bool TagAutoModeEvent(const std::string &tag, TagAttrs &m);
    bool TagKeyConfig(const std::string &tag, TagAttrs &m);
    // [caption data=..] sets the window title; [mouse left/top/hide] moves or
    // hides the pointer. Both are engine tags of the original (see
    // ENGINE-REVERSE.md) and the story script uses them.
    bool TagCaption(const std::string &tag, TagAttrs &m);
    bool TagMouse(const std::string &tag, TagAttrs &m);
    bool TagClickWait(const std::string &tag, TagAttrs &m);
    bool TagCallLua(const std::string &tag, TagAttrs &m);
    bool TagSetOnPush(const std::string &tag, TagAttrs &m);
    bool TagSoundFinish(const std::string &tag, TagAttrs &m);
    bool TagGenericSetOn(const std::string &tag, TagAttrs &m);
    // navigation / wait / system save (lua_tags_nav.cpp)
    bool TagWait(const std::string &tag, TagAttrs &m);
    bool TagStopReturn(const std::string &tag, TagAttrs &m);
    bool TagJump(const std::string &tag, TagAttrs &m);
    bool TagCall(const std::string &tag, TagAttrs &m);
    bool TagReset(const std::string &tag, TagAttrs &m);
    bool TagExit(const std::string &tag, TagAttrs &m);
    bool TagSave(const std::string &tag, TagAttrs &m);
    bool TagLoad(const std::string &tag, TagAttrs &m);
    bool TagTakeSs(const std::string &tag, TagAttrs &m);
    bool TagSaveSs(const std::string &tag, TagAttrs &m);
    bool TagWt(const std::string &tag, TagAttrs &m);
    bool TagNoOp(const std::string &tag, TagAttrs &m);
    // host bridge / dynamic dispatch (lua_tags_nav.cpp)
    bool TagCallNative(const std::string &tag, TagAttrs &m);
    bool TagOpenBrowser(const std::string &tag, TagAttrs &m);
    bool TagAutoSave(const std::string &tag, TagAttrs &m);
    bool TagTag(const std::string &tag, TagAttrs &m);
    bool TagSkip(const std::string &tag, TagAttrs &m);
    bool TagVoice(const std::string &tag, TagAttrs &m);
    bool TagUnison(const std::string &tag, TagAttrs &m);
    // audio (lua_tags_audio.cpp)
    bool TagAudio(const std::string &tag, TagAttrs &m);
    // [slider] — engine-composed track + knob layers (HENPRI.exe 0x1400caa40);
    // [uidel] removes a registered UI element by id.
    bool TagSlider(const std::string &tag, TagAttrs &m);
    // [lysave] — dump a layer's surface as PNG into the save directory.
    bool TagLySave(const std::string &tag, TagAttrs &m);
    bool TagUiDel(const std::string &tag, TagAttrs &m);
    // [avoid] stores the parameters; the engine shows the overlay while the
    // app is inactive (HENPRI.exe 0x1400ca1c0 + setAvoid 0x1400b7f50).
    bool TagAvoid(const std::string &tag, TagAttrs &m);
    // Output volume factor for a script channel: s.bgmvol for the BGM slot,
    // s.sevol x s.segain.<id> for SE channels (HENPRI.exe 0x1400ae870).
    float AudioScaleFor(const std::string &channel) const;
    bool TagAllSoundStopRaw(lua_State *L);
    // layers / transitions / video (lua_tags_layer.cpp)
    bool TagLyrenameRaw(lua_State *L);
    bool TagVideo(const std::string &tag, TagAttrs &m);
    bool TagLyShader(const std::string &tag, TagAttrs &m);
    bool TagLyEvent(const std::string &tag, TagAttrs &m);
    bool TagLyCreate(const std::string &tag, TagAttrs &m);
    bool TagLyProp(const std::string &tag, TagAttrs &m);
    bool TagTweenSet(const std::string &tag, TagAttrs &m);
    bool TagTweenSetEnd(const std::string &tag, TagAttrs &m);
    bool TagLyTween(const std::string &tag, TagAttrs &m);
    bool TagLyTweenDel(const std::string &tag, TagAttrs &m);
    bool TagLyDel(const std::string &tag, TagAttrs &m);
    bool TagFlip(const std::string &tag, TagAttrs &m);
    bool TagTrans(const std::string &tag, TagAttrs &m);
    bool TagLyEdit(const std::string &tag, TagAttrs &m);
    bool TagAnime(const std::string &tag, TagAttrs &m);
    bool TagUiTrans(const std::string &tag, TagAttrs &m);
    bool TagLyDrag(const std::string &tag, TagAttrs &m);
    bool TagHide(const std::string &tag, TagAttrs &m);
    // message-layer text pipeline (lua_tags_text.cpp)
    bool TagFontHeightRaw(lua_State *L);
    bool TagProhibitRaw(lua_State *L);
    bool TagWordpartsRaw(lua_State *L);
    bool TagIndentRaw(lua_State *L);
    bool TagFont(const std::string &tag, TagAttrs &m);
    bool TagFontDefault(const std::string &tag, TagAttrs &m);
    bool TagFontInit(const std::string &tag, TagAttrs &m);
    bool TagFontClose(const std::string &tag, TagAttrs &m);
    bool TagGlyph(const std::string &tag, TagAttrs &m);
    bool TagChgMsg(const std::string &tag, TagAttrs &m);
    bool TagScetween(const std::string &tag, TagAttrs &m);
    bool TagChgMsgEnd(const std::string &tag, TagAttrs &m);
    bool TagRp(const std::string &tag, TagAttrs &m);
    // [backloglayer] 0x1400d21b0 — engine-side backlog model configuration and
    // queries; [writebacklog] 0x1400d30a0 shares the `write` field.
    bool TagBacklogLayer(const std::string &tag, TagAttrs &m);
    bool TagWriteBacklog(const std::string &tag, TagAttrs &m);
    // [ime type=field] 0x1400d3a30: opens a host text-input session, parks the
    // interpreter at wait state 4 and writes the variable named by `varname`.
    bool TagIme(const std::string &tag, TagAttrs &m);
    // [backlog] 0x1400d4c00: viewer configuration (allow / includefont /
    // messagelayer / clear); `clear` here is not gated by the displayed page.
    bool TagBacklog(const std::string &tag, TagAttrs &m);
    bool TagRuby(const std::string &tag, TagAttrs &m);
    bool TagRubyEnd(const std::string &tag, TagAttrs &m);
    bool TagPrint(const std::string &tag, TagAttrs &m);
    bool TagRt(const std::string &tag, TagAttrs &m);
    bool TagLink(const std::string &tag, TagAttrs &m);
    bool TagLinkEnd(const std::string &tag, TagAttrs &m);
    bool TagLinkDisable(const std::string &tag, TagAttrs &m);
    bool TagLinkEnable(const std::string &tag, TagAttrs &m);
    bool TagDialog(const std::string &tag, TagAttrs &m);
    static int l_var(lua_State *L);
    static int l_isFileExists(lua_State *L);
    static int l_loadPngComments(lua_State *L);   // KrKr2-Next addition
    static int l_convertEncoding(lua_State *L);
    static int l_include(lua_State *L);
    static int l_file(lua_State *L);
    static int l_setMagicPath(lua_State *L);
    static int l_isDown(lua_State *L);
    static int l_isPush(lua_State *L);
    static int l_isDecide(lua_State *L);
    static int l_isDownEdge(lua_State *L);
    static int l_isUpEdge(lua_State *L);
    static int l_getMousePoint(lua_State *L);
    static int l_getTouchCount(lua_State *L);
    static int l_setEventHandler(lua_State *L);
    static int l_setEventFilter(lua_State *L);
    static int l_setTagFilter(lua_State *L);
    // Runs the framework's Lua event filter for one event. Returns the
    // original dispatcher's code: 0 = dispatch the registered handler,
    // 1 = "pretend dispatched" (skip the handler, report the event handled),
    // 2 = "pretend failed" (skip the handler, let the caller's default
    // handling continue). No filter, a non-numeric return, or a Lua error all
    // count as 0 — the original logs the error and still dispatches
    // (0x1400c66cf-0x1400c6702).
    int FilterEvent(const std::string& kind,
                    const std::vector<std::pair<std::string, std::string>>& attrs);
    int event_filter_ref_ = -2; // LUA_NOREF
    int tag_filter_ref_ = -2;   // LUA_NOREF
    static int l_overrideKey(lua_State *L);
    void DispatchFrameInput();
    void DispatchClick(float x, float y, bool allow_fallback);
    void AdvanceByInput();
    // Drain completed [httpget]/[httppost] responses and the cancel flag.
    void DrainHttp();
    void SetAutoMode(bool enabled);
    void FireNamedEvent(const std::string &key);
    // Runs one registered seton* event exactly like the original dispatcher
    // 0x1400c6640 does after the filter: `function` → calllua callback,
    // otherwise `file`/`label` → jump (handler="jump") or call. Returns true
    // when the event named a handler (so trigger sites can report "consumed").
    bool DispatchSetonAttrs(
        const std::vector<std::pair<std::string, std::string>> &attrs);
    // Engine → script events go through the framework's event filter first
    // (kind = the seton* tag name), then the registered handler.
    void FireTagEvent(
        const char *kind,
        const std::vector<std::pair<std::string, std::string>> &attrs);
    // Command-skip state: publishes s.status.commandskip and fires
    // [setoncommandskipin]/[deloncommandskipin] on an actual transition.
    void SetCommandSkip(bool on);
    // Control skip ([keyconfig role=14] keys, held): publishes
    // s.status.controlskip and fires setoncontrolskipin/out; while active the
    // engine counts as skipping for video/sound/wait gates.
    void PollControlSkip();
    bool EngineSkipping() const {
        return control_skip_ || (skip_allowed_ && skip_mode_);
    }
    void UpdateVideos();
    void UpdateEmotes();
    // e:createEmoteLayer{...} / e:getEmoteLayer(id) / e:getEmoteVersion()
    static int l_createEmoteLayer(lua_State *L);
    static int l_getEmoteLayer(lua_State *L);
    static int l_getEmoteVersion(lua_State *L);
    static int l_enqueueTag(lua_State *L);
    static int l_random(lua_State *L);
    static int l_getScriptStack(lua_State *L);
    static int l_getScriptWaitReason(lua_State *L);
    static int l_getScriptStatus(lua_State *L);
    static int l_setScriptStatus(lua_State *L);
    static int l_getScriptSize(lua_State *L);
    static int l_getFrameNumber(lua_State *L);
    static int l_getTouchPoint(lua_State *L);
    static int l_setFlickSensitivity(lua_State *L);
    static int l_getScriptBlock(lua_State *L);
    static int l_lyevent(lua_State *L);
    bool PushGlobalFn(const std::string &fn, bool quiet);
    // Press dispatch → registered setonpush handler. `repeat_face` selects
    // the keyrepeat table (ctx+0x38a0, Push edge) instead of the default one
    // (ctx+0x3890, Decide). Returns true only when the filter answered code 1,
    // the original's "consumed" result that stops this frame's input dispatch.
    bool FireOnPush(int key, bool repeat_face);
    static int l_debug(lua_State *L);
    static int l_debugSkip(lua_State *L);
    static int l_now(lua_State *L);
    static int l_noop(lua_State *L);
    static int l_index(lua_State *L);         // __index → logging stub closure
    static int l_stub(lua_State *L);          // fallback for unimplemented e.*
    static int l_allkeyoff(lua_State *L);

    static LuaEngine *Self(lua_State *L);

    // Magic path registry (e:setMagicPath{"bg", "background"}): a pack path
    // starting with ":word/rest" resolves to "<registered>/rest" (official
    // spec: magic word runs from ':' to the next slash, only at path start).
    std::string ResolvePackPath(const std::string &path) const;

    PackManager *packs_ = nullptr;
    Compositor *compositor_ = nullptr;
    lua_State *L_ = nullptr;
    std::map<std::string, std::string> vars_;    // script-visible variables
    // Macro scope save slots: per scope, name → (existed, previous value).
    std::vector<std::vector<std::pair<std::string, std::pair<bool, std::string>>>>
        var_scopes_;
    std::map<std::string, std::string> sysvals_; // engine system values (os, screen_width, ...)
    std::map<std::string, std::string> magic_paths_;
    std::map<std::string, std::string> event_handlers_; // onEnterFrame -> Lua fn name
    int enterframe_failures_ = 0;                       // error-log rate limiting
    std::map<std::string, std::map<std::string, LyeventEntry>>
        lyevents_;            // layer id → event type (click/drag/...) → entry
    uint64_t lyevent_seq_ = 0; // mode-tag ordering for enable/disable resolution
    // setonpush/delonpush registry (framework key→handler). The original has
    // two per-key tables: ctx+0x3890 (no keyrepeat, queried through
    // vtable+0x38) and ctx+0x38a0 (keyrepeat, vtable+0x18). The same key can
    // live in both; delonpush clears both (0x1400e07e5-0x1400e0837).
    std::map<int, std::vector<std::pair<std::string, std::string>>> onpush_;
    std::map<int, std::vector<std::pair<std::string, std::string>>> onpush_repeat_;
    // active draggable drag (slider pin). drag_id_ is the layer being moved;
    // drag_origin_ = pointer stage pos at press; drag_off_ = layer's stored
    // left/top offset at press (dragarea-relative).
    std::string drag_id_;
    bool drag_moved_ = false;
    std::string hover_id_;
    // Every rollover layer the pointer is on, front-to-back. The dock area
    // registers penetration=1, so its judge layer and the bar layer both get
    // rollover events; hover_id_ keeps the topmost for click pressed-phase.
    std::vector<std::string> hover_layers_;   // topmost rollover-owning layer under the pointer
    void HoverMove(float x, float y);
    float drag_origin_x_ = 0, drag_origin_y_ = 0;
    float drag_off_x_ = 0, drag_off_y_ = 0;
    bool waiting_ = false;                              // click-wait gating
    bool timed_wait_ = false;
    bool wait_accept_input_ = true;
    bool click_wait_announced_ = false;
    // Tracks whether a text tween is pending while a click wait stays
    // announced: keyClickStart samples a non-empty getScriptWaitReason()
    // (flg.waitflag) when the wait begins mid-print, and the tween finishing
    // is not a wait transition, so nothing would re-announce — menu buttons
    // would stay blocked for the whole wait. IsWaiting() keeps this sampled
    // and re-announces OUT+IN when the tween drains.
    bool wait_reason_pending_ = false;
    // True while an onClickWaitIn/Out handler runs (AnnounceWaitState): the
    // wait flags are mid-transition, so the lazy poll inside
    // l_getScriptWaitReason must not re-enter IsWaiting()/SetWaiting().
    bool announcing_ = false;
    bool auto_allowed_ = true, auto_enabled_ = false;
    bool auto_stop_click_ = true, auto_stop_stop_ = true;
    std::vector<std::string> auto_sync_se_;
    AutoReadTimer auto_timer_;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> auto_events_;
    // Generic setonX/delonX registry for handler kinds without dedicated state
    // (backlog/commandskip/controlskip/dirchg/hide/windowbutton ...).
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> named_events_;
    // Message text restored from the checkpoint. The load UI/onLoad clears
    // it after RestoreScene, so replay font+print for a few frames while the
    // layer is still empty.
    std::vector<SavedCommand> text_replay_;
    int text_replay_frames_ = 0;
    bool hidden_ = false;   // [hide] state (fires onhidein/onhideout)
    // Original state 5: the hide mode waits for input command 4 (0x1400b58b0)
    // and only then restores the mode and fires setonhideout (0x1400c6391).
    // The port keeps the hidden-layer list so a host "hide key" event can
    // perform the same transition through NotifyHideToggle().
    bool hide_waiting_ = false;
    bool hide_allowed_ = true;   // ctx+0x37b8 ([hide allow])

    std::vector<std::string> hide_window_layers_;
    // KrKr2-Next: [wait se=N] — released when voice N stops (or by input).
    bool se_wait_ = false;
    std::string wait_se_key_;
    // KrKr2-Next: setonsoundfinish {id, function} — fired once the voice ends.
    // [setonsoundfinish] — the whole tag table is the event (the original
    // packs attrs into an event object), keyed by SE id or the BGM slot
    // (kSoundFinishBgm). A channel must exist before it can be armed.
    // [slider] widgets: the original keeps them in the engine's UI element
    // table ([ctx+0x20]+0xb0) and updates them from the input manager.
    struct SliderState {
        std::string id, knob_id, var_name, onslide;
        bool vertical = false;
        float track_left = 0, track_top = 0, track_w = 0, track_h = 0;
        int min_v = 0, max_v = 100, value = 0;
    };
    std::map<std::string, SliderState> sliders_;
    std::string slider_drag_;   // slider id being dragged
    int mouse_autohide_ms_ = 0;      // 0 = off
    double mouse_last_active_ms_ = 0;
    bool mouse_cursor_autohidden_ = false;
    std::string avoid_file_;
    int avoid_windowbutton_ = 0;   // 0=swallow, 1=pass, 2=close avoid then pass
    bool avoid_on_ = false;
    void PositionSliderKnob(SliderState &st);
    void SliderDragTo(const std::string &id, float x, float y);
    bool SliderHit(float x, float y, std::string *id) const;
    bool CallIntFunction(const std::string &fn, int value, bool quiet);
public:
    // HTTP transport for [httpget]/[httppost]: the host performs the request
    // asynchronously and calls back with the status code and body.
    struct HttpRequest {
        bool post = false;
        std::string url;
        std::vector<std::pair<std::string, std::string>> headers;
        std::vector<std::pair<std::string, std::string>> fields;   // key<N>/value<N>
        std::vector<std::pair<std::string, std::string>> files;    // file<N> (name → path)
        std::string code_var, data_var;
    };
    struct HttpResult {
        int code = -2;
        std::string data;
    };
    struct HttpPending { uint64_t id = 0; HttpResult result; };
    void SetHttpHandler(
        std::function<void(uint64_t id, const HttpRequest &,
                           std::function<void(HttpResult)>)> handler) {
        http_handler_ = std::move(handler);
    }
    // Cancel one in-flight host request (the engine's s.http.cancel path).
    void SetHttpCancelHandler(std::function<void(uint64_t id)> handler) {
        http_cancel_handler_ = std::move(handler);
    }

private:
    std::map<std::string, std::map<std::string, std::string>> onsoundfinish_;
    // Shared mailbox so async host HTTP completions never touch a destroyed
    // LuaEngine (the destructor flips `cancelled` under the mutex).
    struct HttpMailbox {
        std::mutex mutex;
        std::vector<HttpPending> ready;
        bool cancelled = false;
    };
    // One in-flight request (the original actor has a single socket slot).
    std::function<void(uint64_t, const HttpRequest &,
                       std::function<void(HttpResult)>)> http_handler_;
    std::function<void(uint64_t)> http_cancel_handler_;
    std::shared_ptr<HttpMailbox> http_mailbox_ = std::make_shared<HttpMailbox>();
    uint64_t http_serial_ = 0, http_inflight_ = 0;
    std::string http_code_var_, http_data_var_;   // result variable names
    std::map<int, std::vector<std::pair<std::string, std::string>>>
        windowbutton_events_;
    // [setonwindowbutton] without `button` goes to the original's default slot
    // (ctx+0x3c80) and handles every button the per-button map has no entry
    // for (0x1400c278b-0x1400c27a4).
    std::vector<std::pair<std::string, std::string>> windowbutton_default_;
    bool windowbutton_has_default_ = false;
    std::set<std::string> soundfinish_seen_;   // channel observed playing
    // [setonvideofinish id=…] — the original attaches the event to the layer's
    // video sub-object (vtable+0x28); we keep it per video instance id and fire
    // it when that instance reaches EOF (the original trigger site was not
    // located, see notes/audit-seton.md §4.15).
    std::map<std::string, std::vector<std::pair<std::string, std::string>>>
        videofinish_events_;

    // A [trans] tag began a transition; its following wait gates on animation.
    bool transition_wait_ = false;
    // audio backend (splay/seplay/voplay) — non-owning (EngineContext owns)
    Audio *audio_ = nullptr;
    AudioChannels *sounds_ = nullptr;
    std::map<std::string, std::unique_ptr<VideoPlayer>> videos_;
    // E-mote layers by id (e:createEmoteLayer); ticked every frame, never
    // auto-expired (the model's base motion keeps them animating).
    struct EmoteInstance {
        std::unique_ptr<EmotePlayer> player;
        std::shared_ptr<const void> lifetime;
        EmotePlayer *get() const { return player.get(); }
        EmotePlayer *operator->() const { return player.get(); }
    };
    // Erasing/clearing an entry expires every proxy for that instance. The
    // token owns no player/engine and there is no retained per-id history.
    std::map<std::string, EmoteInstance> emotes_;
    std::string video_wait_;
    int video_skip_ = 0;
    // message pipeline: chgmsg-selected layer + accumulated print text
    std::string msg_layer_;
    std::vector<std::string> msg_layer_stack_;
    int anon_msg_layer_ = 0;   // [chgmsg] without id: deterministic layer names
    struct MessageTextSpan {
        size_t start = 0, length = 0;
        std::string face;
        float size = 0;
        bool has_color = false;
        uint32_t color = 0xFFFFFF;
        int outline = -1;
        bool has_outline_color = false;
        uint32_t outline_color = 0;
        int shadow = -1;
        bool has_shadow_color = false;
        uint32_t shadow_color = 0;
        bool has_kerning = false;
        float kerning = 0;

        bool SameStyle(const MessageTextSpan &o) const {
            return face == o.face && size == o.size &&
                   has_color == o.has_color && color == o.color &&
                   outline == o.outline &&
                   has_outline_color == o.has_outline_color &&
                   outline_color == o.outline_color &&
                   shadow == o.shadow &&
                   has_shadow_color == o.has_shadow_color &&
                   shadow_color == o.shadow_color &&
                   has_kerning == o.has_kerning && kerning == o.kerning;
        }
    };
    struct MessagePage {
        std::string text;
        std::vector<TextRuby> ruby;
        std::vector<MessageTextSpan> spans;
        bool ruby_active = false;
        size_t ruby_start = 0;
        std::string ruby_text;
    };
    std::map<std::string, MessagePage> msg_text_;
    // One engine backlog page. The original appends one page per message-page
    // boundary from [rp] (0x1400ccd40 → 0x14011e3c0), gated by `write` and
    // carrying the slot's font attributes when `includefont` is on.
    struct BacklogPage {
        float rect[4] = {0, 0, 0, 0};   // CPage +0x08..0x14 (saved fields 0-3)
        std::string annotation;         // +0x28 (saved field 4)
        float offset = 0;               // +0x58 (get_page_offset, truncated)
        bool has_renderable = false;    // ≈ CPage +0x48 non-null
        std::string text;               // port extension (the engine page has no text)
        std::string layer;              // port extension
        std::map<std::string, std::string> font;   // when includefont=1
    };
    // [backloglayer] model state (original: ctx+0xc0, created with the
    // context).
    std::vector<BacklogPage> backlog_pages_;
    std::string backlog_layer_id_ = "backlog";   // ctx+0x37d0
    bool backlog_write_ = true;                  // ctx+0x37f0
    bool backlog_include_font_ = true;           // ctx+0x37f1
    bool backlog_bound_ = false;
    bool backlog_allow_ = false;                 // ctx+0x37f2 ([backlog allow])
    int backlog_displayed_min_ = -1;             // ctx+0xc0 +0x3a4
    int backlog_displayed_max_ = -1;             // +0x3a8
    float backlog_scroll_ = 0;                   // +0x3ac is a float
    float backlog_margin_[3] = {0, 0, 0};        // +0x398/+0x39c/+0x3a0
    void AppendBacklogPage(const TagAttrs &rp_attrs);  // rp page boundary
    void ResetBacklogView();                     // model 0x14011f400
    // Draw the current page into the bound layer (the original's CBackLog is
    // itself an ILayer that paints its CPage text objects; this port maps a
    // page to the layer's text surface).
    void RenderBacklogPage();
    static bool BacklogFlag(const std::string &value);  // != single "0"
    // [ime] session state: one at a time (a second [ime] replaces the first,
    // 0x1400d3dc8-0x1400d3ddb). state 4's entry backs the previous interpreter
    // state up in ctx+0xc74; our SetWaiting covers the observable contract.
    void PollTextInput();
    void FinishTextInput(bool commit, const std::string &text);
    TextInputBackend *text_input_backend_ = nullptr;
    bool text_input_active_ = false;
    bool text_input_finished_ = false;
    double text_input_opened_ms_ = 0;
    bool text_input_saved_accept_ = true;
    TextInputRequest text_input_request_;
    std::string text_input_written_;
    // `font` tag state: face load-once + per-layer text-area rects.
    // Official semantics: a `font` tag restyles the layer selected by the
    // LAST chgmsg (font_of_), so each message slot keeps its own rect.
    bool font_loaded_ = false;
    std::map<std::string, std::map<std::string, std::string>> font_of_;
    // [chgmsg] first selection of a layer resets its font state to the
    // fontdefault values (0x1400d1eb9): the layer's font stack starts
    // empty, so a recreated layer is reset again (TagLyDel clears it).
    std::set<std::string> font_slots_seen_;
    // [font size=66] style overrides are for the line being printed: the
    // framework re-selects the slot with chgmsg for every message, so the
    // override is dropped (back to the size the full font tag declared) when
    // that slot is selected again. Without this a shouted line left the text
    // doubled in size for the rest of the scene.
    std::map<std::string, std::string> font_base_size_;   // slot -> declared size
    std::map<std::string, bool> font_size_transient_;      // slot -> override active
    // [font …] pushes the slot's current style and [/font] pops it: the
    // original keeps a font stack (HENPRI.exe 0x1400cd360 pushes unless
    // stack=0, 0x1400cd850 pops), which is how a temporary `color=` span
    // ends. The frame carries the size bookkeeping so a pop restores the
    // sentence behaviour too.
    struct FontFrame {
        std::map<std::string, std::string> attrs;
        std::string base_size;
        bool has_base = false;
        bool transient = false;
    };
    std::map<std::string, std::vector<FontFrame>> font_stack_;  // slot -> frames
    std::map<std::string, std::string> font_main_;   // widest visible area
    std::map<std::string, std::string> font_name_;   // small visible area
    std::map<std::string, std::string> font_defaults_; // [fontdefault]
    // [glyph] — one record per message layer (the original keys a map by the
    // current message-layer id, 0x1400d3281): the layer to park/follow, its
    // scripted left/top, an optional "rp" replacement layer and homing.
    struct GlyphState {
        std::string layer, rplayer;
        int left = 0, top = 0;
        bool has_left = false, has_top = false;
        bool has_layer = false;
        bool active = false;
        bool homing = false;
    };
    std::map<std::string, GlyphState> glyphs_;
    // Re-home the message layer's glyph (homing) or apply its left/top.
    void SyncGlyph(const std::string &text_id);
    bool link_active_ = false, link_enabled_ = true;   // [link]/[linkdisable]
    std::string link_file_, link_label_;
    std::chrono::steady_clock::time_point wait_until_;
    std::set<std::string> seen_tags_;                   // first-occurrence tag trace
    int msg_layer_height_ = 50;                     // font tag height → get_message_layer_height
    std::function<void(const std::string &)> caption_handler_;
    std::function<void(bool)> cursor_handler_;
    std::function<void(const std::string &, const std::string &)> jump_handler_;
    std::function<void(const std::string &, const std::string &)> call_handler_;
    std::function<void(const std::string &)> stop_handler_;
    std::function<void(const std::string &)> browser_handler_;  // [openbrowser]
    std::function<void(const std::string &)> window_command_handler_;
    std::function<std::string(const std::string &)> window_state_handler_;
    const NativeModuleHandler *FindNativeModule(const std::string &dll_name) const;
    std::map<std::string, NativeModuleHandler> native_modules_;
    NativeCallHandler native_call_handler_;
    std::set<std::string> callnative_seen_;   // unknown DLLs already warned
    int autosave_state_ = 0;                  // [autosave allow=0|1|2]
    bool skip_allowed_ = true;                // [skip allow=0|1] (default on)
    bool skip_mode_ = false;                  // command skip engaged
                                              // ([exec command=skip mode=1])
    bool control_skip_ = false;               // role-14 keys held (ctrlskip)
    bool skip_unread_ = false;                // [skip unread=1]
    bool transition_input_block_ = false;      // [trans input=0]: the next wait
                                               // cannot be skipped by a tap
    std::set<std::string> unison_seen_;       // server|file already reported
    int dynamic_tag_depth_ = 0;               // [tag data=…] recursion guard
    AsbRunner* script_runner_ = nullptr; // host owns the runner
    std::deque<std::pair<std::string,
                         std::vector<std::pair<std::string, std::string>>>> tag_queue_;
    bool reset_requested_ = false;
    bool exit_requested_ = false;
    bool saving_ = false;
    std::string save_dir_;   // game directory for system.dat / saves
    std::function<bool(DialogRequest &)> dialog_handler_;
    SnapshotImage save_image_;
    InputState input_;
    bool pending_click_ = false;
    bool advanced_this_frame_ = false;
    float click_x_ = 0, click_y_ = 0;
    std::map<int,std::set<int>> key_roles_;
    float mouse_x_ = 0, mouse_y_ = 0;
    int touch_count_ = 0;
    int debug_mode_ = 0;
    int debug_level_ = 0;
    // Lua source line of the Lua-side e:tag call, the closest analogue of the
    // tag object's +0x58 line the original debugprint prints (0x1400c8d77).
    int last_tag_line_ = 0;
    int script_status_ = 1;      // e:getScriptStatus / setScriptStatus
    uint64_t frame_number_ = 0;  // e:getFrameNumber, bumped each frame
    float flick_sensitivity_ = 0.f;
    std::chrono::steady_clock::time_point init_time_;
    std::chrono::steady_clock::time_point clock_pause_at_{};
    bool clock_paused_ = false;
    std::chrono::steady_clock::time_point ClockNow() const;
    // Deterministic clock for headless A/B verification (ARTC_FIXED_CLOCK=1):
    // game time follows the tick counter instead of the wall clock, so two runs
    // of the same scripted session reach the same visual state at the same
    // frame. Debug only — a normal session never turns it on.
    bool fixed_clock_ = false;
    double fixed_ms_ = 0;

public:
    // Out-of-line so the unique_ptr<VideoPlayer/EmotePlayer> members keep
    // incomplete-type forward declarations in consumer TUs (libc++'s map
    // default-ctor instantiates ~__tree, which needs complete types).
    LuaEngine();
    ~LuaEngine(); // closes the lua_State
    void SetFixedClock(bool on) { fixed_clock_ = on; }
    void SetFixedTime(double ms) { fixed_ms_ = ms; }
    // [avoid]: the host calls this when the app becomes inactive/active; a
    // title that never sends [avoid] has no overlay file and this is a no-op.
    void SetAvoid(bool on);
    // [var system=fullscreen|minimize] asks the host for the real window state
    // ("1"/"0"); without a handler the engine reports "0".
    void SetWindowStateHandler(std::function<std::string(const std::string &)> cb) {
        window_state_handler_ = std::move(cb);
    }
    bool AvoidActive() const { return avoid_on_; }
    bool Hidden() const { return hidden_; }
    // The original state-5 input command 4 (hide/menu key): restores the hidden
    // layers, leaves the hide mode and fires setonhideout. Returns false when
    // nothing was hidden.
    bool NotifyHideToggle();
    // Dev/diagnostic: dump every enabled, visible click registration with its
    // effective stage rect and the layer the center actually hits. One TSV line
    // per registration, used by tools/ui_click_sweep.py.
    bool DumpUiClickables(const std::string &path) const;
    // [backloglayer] engine model view for hosts/tests: page count, the
    // displayed-page window and the scroll limit the engine viewer would own.
    size_t BacklogPageCount() const { return backlog_pages_.size(); }
    bool BacklogBound() const { return backlog_bound_; }
    std::string BacklogPageText(size_t i) const {
        return i < backlog_pages_.size() ? backlog_pages_[i].text : std::string();
    }
    std::string BacklogPageAnnotation(size_t i) const {
        return i < backlog_pages_.size() ? backlog_pages_[i].annotation : std::string();
    }
    const std::map<std::string, std::string> *BacklogPageFont(size_t i) const {
        return i < backlog_pages_.size() ? &backlog_pages_[i].font : nullptr;
    }
    float BacklogMargin(int slot) const {
        return slot >= 0 && slot < 3 ? backlog_margin_[slot] : 0.0f;
    }
    const std::string &BacklogLayerId() const { return backlog_layer_id_; }
    bool BacklogWrite() const { return backlog_write_; }
    bool BacklogIncludeFont() const { return backlog_include_font_; }
    bool BacklogAllow() const { return backlog_allow_; }
    int BacklogDisplayedMin() const { return backlog_displayed_min_; }
    int BacklogDisplayedMax() const { return backlog_displayed_max_; }
    float BacklogScroll() const { return backlog_scroll_; }
    void SetBacklogViewState(int displayed_min, int displayed_max, int scroll_max) {
        backlog_displayed_min_ = displayed_min;
        backlog_displayed_max_ = displayed_max;
        backlog_scroll_ = static_cast<float>(scroll_max);
    }
    // Engine-viewer equivalents (the original viewer lives in C++ and opens on
    // input command 5 / mode 6; this port exposes the same model transitions so
    // a host or the framework can drive them).
    bool OpenBacklogViewer();      // SetView 0x14011f210: display the last page
    void CloseBacklogViewer();     // model reset 0x14011f400
    bool BacklogNavigate(bool back, bool next);  // 0x14011f550: true = boundary
    bool BacklogViewerOpen() const { return backlog_bound_; }
    const BacklogPage *BacklogPageAt(size_t i) const {
        return i < backlog_pages_.size() ? &backlog_pages_[i] : nullptr;
    }
    // Window-button events (close=0, maximize/restore=1, minimize=2): fires the
    // [setonwindowbutton button=N] handler, applies the [avoid] windowbutton
    // policy and publishes s.status.windowbutton. Returns true when a handler
    // consumed the event (the host must not perform its default action).
    bool NotifyWindowButton(int button);
    // Fire one [seton…] event by its registered tag name (e.g. "setonbacklogin").
    // The engine raises the events it has state for; this hook lets a host or a
    // framework integration raise the rest (backlog open/close, directory
    // change) through the same filter + dispatch path.
    bool NotifySetonEvent(const std::string &tag_name);
};

} // namespace artc
