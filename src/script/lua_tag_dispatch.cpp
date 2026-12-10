// lua_tag_dispatch.cpp — e:tag{...} entry point and name→handler tables.
//
// l_tag is a thin two-stage dispatcher:
//   1. raw handlers read attrs straight off the Lua table and mostly early-
//      return (TagFontHeightRaw deliberately falls through so the common
//      path still runs — the `font` tag records its height first, then the
//      full handler sees the attr map);
//   2. after the shared attr map `m` is built (values ResolveValue'd, see
//      TraceAndCollectAttrs), an exact-name table routes to the domain
//      handler, and the generic seton*/delon* prefix registry catches the
//      handler kinds without dedicated state.
// Handler return values mirror the original if-chain fall-through: false =
// a gate (compositor_ / sounds_ / …) was not met, so nothing happened and
// the tag ends as a no-op — exactly what the old chain did by skipping the
// block.
#include "script/lua_engine.h"
#include "log/logger.h"
#include <cstdlib>
#include <map>
#include <string>

namespace artc {

namespace {
bool TagTraceVerbose() {
    static const bool on = std::getenv("ARTC_TAG_TRACE") != nullptr;
    return on;
}
} // namespace

// Common path: single-pass attr collection (only string keys are tag
// attributes; array key 1 = tag name). lua_tostring would convert a NUMBER key
// in place and corrupt lua_next iteration, so guard by key type. Verbose
// per-call attribute summaries are opt-in via ARTC_TAG_TRACE; unregistered tag
// names are traced once each at the end of l_tag so seen_tags_ stays bounded.
LuaEngine::TagAttrs LuaEngine::TraceAndCollectAttrs(lua_State *L,
                                                     const std::string &tagname) {
    if (kLogDebug >= kMinLogLevel) Log(kLogDebug, "tag: " + tagname);
    const bool verbose = TagTraceVerbose();
    std::string summary;
    bool first = true;
    if (verbose) summary = tagname;

    TagAttrs m;
    lua_pushnil(L);
    while (lua_next(L, 2) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING) {
            const char *k = lua_tostring(L, -2);
            const char *v = lua_tostring(L, -1); // numbers: value slot, safe
            if (k && v) {
                if (verbose) {
                    summary += first ? " {" : ", ";
                    first = false;
                    summary += std::string(k) + "=" + v;
                }
                m[k] = ResolveValue(v);
            }
        }
        lua_pop(L, 1);
    }
    if (verbose) {
        if (!first) summary += "}";
        Log(kLogInfo, "tag[trace]: " + summary);
    }
    return m;
}

const std::unordered_map<std::string, LuaEngine::TagRawHandler> &
LuaEngine::RawTagTable() {
    static const std::unordered_map<std::string, LuaEngine::TagRawHandler> k = {
        {"var", &LuaEngine::TagVarRaw},
        // Records the message-layer height, then falls through (return false)
        // so the full TagFont handler still sees the attr map.
        {"font", &LuaEngine::TagFontHeightRaw},
        {"prohibit", &LuaEngine::TagProhibitRaw},
        {"wordparts", &LuaEngine::TagWordpartsRaw},
        {"indent", &LuaEngine::TagIndentRaw},
        {"lyrename", &LuaEngine::TagLyrenameRaw},
        {"allsoundstop", &LuaEngine::TagAllSoundStopRaw},
        {"debug", &LuaEngine::TagDebugRaw},
    };
    return k;
}

const std::unordered_map<std::string, LuaEngine::TagHandler> &
LuaEngine::TagTable() {
    static const std::unordered_map<std::string, LuaEngine::TagHandler> k = {
        // input / auto-mode
        {"automode", &LuaEngine::TagAutoMode},
        {"exec", &LuaEngine::TagExecAutoMode},
        {"setonautomodein", &LuaEngine::TagAutoModeEvent},
        {"setonautomodeout", &LuaEngine::TagAutoModeEvent},
        {"delonautomodein", &LuaEngine::TagAutoModeEvent},
        {"delonautomodeout", &LuaEngine::TagAutoModeEvent},
        {"keyconfig", &LuaEngine::TagKeyConfig},
        // Click-wait gate ("@" is the pre-@ spelling). "rp" is deliberately
        // NOT here: the official tag docs define it as a scenario page split
        // (message layer) and the framework dispatches it through e:tag
        // during normal page display — treating it as a wait deadlocks the
        // runner at every paragraph.
        {"@", &LuaEngine::TagClickWait},
        {"p", &LuaEngine::TagClickWait},
        {"clickwait", &LuaEngine::TagClickWait},
        {"calllua", &LuaEngine::TagCallLua},
        {"setonpush", &LuaEngine::TagSetOnPush},
        {"delonpush", &LuaEngine::TagSetOnPush},
        {"setonsoundfinish", &LuaEngine::TagSoundFinish},
        {"delonsoundfinish", &LuaEngine::TagSoundFinish},
        // navigation / wait / system save
        {"video", &LuaEngine::TagVideo},
        {"wait", &LuaEngine::TagWait},
        {"stop", &LuaEngine::TagStopReturn},
        {"return", &LuaEngine::TagStopReturn},
        {"jump", &LuaEngine::TagJump},
        {"call", &LuaEngine::TagCall},
        {"reset", &LuaEngine::TagReset},
        {"exit", &LuaEngine::TagExit},
        {"save", &LuaEngine::TagSave},
        {"load", &LuaEngine::TagLoad},
        {"takess", &LuaEngine::TagTakeSs},
        {"savess", &LuaEngine::TagSaveSs},
        {"wt", &LuaEngine::TagWt},
        // audio: one handler computes the shared channel/time/gain params.
        // sfadein/sfadeout/sefadein/sefadeout are the same handler functions
        // in the original registry (ENGINE-REVERSE.md §1.5), so they fold into
        // splay/sstop/seplay/sestop inside TagAudio.
        {"splay", &LuaEngine::TagAudio},        {"sfadein", &LuaEngine::TagAudio},
        {"sfadeout", &LuaEngine::TagAudio},     {"sefadein", &LuaEngine::TagAudio},
        {"sefadeout", &LuaEngine::TagAudio},    {"sxfade", &LuaEngine::TagAudio},
        {"sstop", &LuaEngine::TagAudio},         {"sfade", &LuaEngine::TagAudio},
        {"span", &LuaEngine::TagAudio},          {"seplay", &LuaEngine::TagAudio},
        {"voplay", &LuaEngine::TagAudio},        {"vbplay", &LuaEngine::TagAudio},
        {"bplay", &LuaEngine::TagAudio},         {"s2play", &LuaEngine::TagAudio},
        {"sestop", &LuaEngine::TagAudio},        {"sefade", &LuaEngine::TagAudio},
        {"sepan", &LuaEngine::TagAudio},
        // layers / transitions
        {"lyshader", &LuaEngine::TagLyShader},
        {"lyevent", &LuaEngine::TagLyEvent},
        {"lyc", &LuaEngine::TagLyCreate},
        {"lyprop", &LuaEngine::TagLyProp},
        {"tweenset", &LuaEngine::TagTweenSet},
        {"/tweenset", &LuaEngine::TagTweenSetEnd},
        {"lytween", &LuaEngine::TagLyTween},
        {"lytweendel", &LuaEngine::TagLyTweenDel},
        {"lydel", &LuaEngine::TagLyDel},
        // animedel is registered to lydel's handler in the original table.
        {"animedel", &LuaEngine::TagLyDel},
        {"flip", &LuaEngine::TagFlip},
        {"trans", &LuaEngine::TagTrans},
        {"lyedit", &LuaEngine::TagLyEdit},
        {"anime", &LuaEngine::TagAnime},
        {"uitrans", &LuaEngine::TagUiTrans},
        {"lydrag", &LuaEngine::TagLyDrag},
        {"hide", &LuaEngine::TagHide},
        // Recognized engine-informational / config tags: the framework owns
        // their UI, so store nothing and let the script continue instead of
        // dispatching them as unknown.
        {"scein", &LuaEngine::TagNoOp},          {"sceout", &LuaEngine::TagNoOp},
        {"backlog", &LuaEngine::TagBacklog},      {"alreadyread", &LuaEngine::TagNoOp},
        {"backloglayer", &LuaEngine::TagBacklogLayer},
        {"writebacklog", &LuaEngine::TagWriteBacklog}, {"rclick", &LuaEngine::TagNoOp},
        {"sysshow", &LuaEngine::TagNoOp},         {"syshide", &LuaEngine::TagNoOp},
        {"loadmask", &LuaEngine::TagNoOp},        {"alldelete", &LuaEngine::TagNoOp},
        {"repeatedly", &LuaEngine::TagNoOp},      {"autoskip_disable", &LuaEngine::TagNoOp},
        {"macroadd", &LuaEngine::TagNoOp},        {"macrodel", &LuaEngine::TagNoOp},
        {"loading", &LuaEngine::TagNoOp},         {"saving", &LuaEngine::TagNoOp},
        // Host-bridge / dynamic-dispatch tags. ENGINE-REVERSE.md §5 ranks
        // these four as the only entries of the unimplemented list that this
        // title's scripts actually name (callnative 15 call sites, autosave 3,
        // openbrowser 3, tag 1); the remaining 17 are never called at all.
        {"callnative", &LuaEngine::TagCallNative},
        {"openbrowser", &LuaEngine::TagOpenBrowser},
        {"autosave", &LuaEngine::TagAutoSave},
        {"tag", &LuaEngine::TagTag},
        // Semantics recovered from the registry handlers (ENGINE-REVERSE §1.5.1):
        // lua/statusbar/vibrate/purchase/trophy share one handler that is a bare
        // `ret 0` in this build, so a no-op is exactly the original behaviour;
        // uidel only removes a slider widget (we have none).
        {"debugprint", &LuaEngine::TagDebugPrint},
        {"debugreload", &LuaEngine::TagDebugReload},
        {"httpget", &LuaEngine::TagHttp},
        {"httppost", &LuaEngine::TagHttp},
        {"lua", &LuaEngine::TagNoOp}, {"statusbar", &LuaEngine::TagNoOp},
        {"vibrate", &LuaEngine::TagNoOp}, {"purchase", &LuaEngine::TagNoOp},
        {"trophy", &LuaEngine::TagNoOp}, {"uidel", &LuaEngine::TagUiDel},
        {"slider", &LuaEngine::TagSlider},
        {"ime", &LuaEngine::TagIme},
        {"avoid", &LuaEngine::TagAvoid},
        {"lysave", &LuaEngine::TagLySave},
        {"/voice", &LuaEngine::TagNoOp},
        {"skip", &LuaEngine::TagSkip},
        {"voice", &LuaEngine::TagVoice},
        {"unison", &LuaEngine::TagUnison},
        // message-layer text pipeline
        {"caption", &LuaEngine::TagCaption},
        {"mouse", &LuaEngine::TagMouse},
        {"fontdefault", &LuaEngine::TagFontDefault},
        {"fontinit", &LuaEngine::TagFontInit},
        {"/font", &LuaEngine::TagFontClose},
        {"font_close", &LuaEngine::TagFontClose},
        {"glyph", &LuaEngine::TagGlyph},
        {"chgmsg", &LuaEngine::TagChgMsg},
        {"scetween", &LuaEngine::TagScetween},
        {"/chgmsg", &LuaEngine::TagChgMsgEnd},
        {"rp", &LuaEngine::TagRp},
        {"ruby", &LuaEngine::TagRuby},
        {"/ruby", &LuaEngine::TagRubyEnd},
        {"print", &LuaEngine::TagPrint},
        {"rt", &LuaEngine::TagRt},
        {"link", &LuaEngine::TagLink},
        {"/link", &LuaEngine::TagLinkEnd},
        {"linkdisable", &LuaEngine::TagLinkDisable},
        {"linkenable", &LuaEngine::TagLinkEnable},
        // linkreset shares linkenable's handler in the original table.
        {"linkreset", &LuaEngine::TagLinkEnable},
        {"dialog", &LuaEngine::TagDialog},
        // Note: "font" is here too — the raw stage only records the height
        // and falls through, the common path then runs the full handler.
        {"font", &LuaEngine::TagFont},
    };
    return k;
}

// e:tag{ "tagname", key=value, ... } — M0: log + implement `var` and `debug`.
int LuaEngine::l_tag(lua_State *L) {
    LuaEngine *self = Self(L);
    if (!self || !lua_istable(L, 2)) return 0;

    // element 1 of the array part is the tag name
    lua_rawgeti(L, 2, 1);
    const char *tag = lua_tostring(L, -1);
    std::string tagname = tag ? tag : "";
    lua_pop(L, 1);

    // Only walk the Lua call stack when [debugprint] or trace mode needs the
    // caller's line number (0x1400c8d77).
    if (tagname == "debugprint" || TagTraceVerbose()) {
        lua_Debug ar;
        if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "l", &ar) && ar.currentline > 0)
            self->last_tag_line_ = ar.currentline;
    }

    // Stage 1: raw-table handlers (attrs read straight off the Lua table).
    const auto raw = RawTagTable().find(tagname);
    if (raw != RawTagTable().end() && (self->*(raw->second))(L)) return 0;

    // Stage 2: common path (attr map), exact-name table, then the generic
    // seton*/delon* prefix registry. Any built-in handler match stops dispatch
    // here so a gated built-in (e.g. headless [print] returning false) never
    // falls through to Stage 3 Lua globals like _G.print.
    TagAttrs m = self->TraceAndCollectAttrs(L, tagname);
    const auto it = TagTable().find(tagname);
    if (it != TagTable().end()) {
        (void)(self->*(it->second))(tagname, m);
        return 0;
    }
    if (self->TagGenericSetOn(tagname, m)) return 0;

    // Stage 3: original-engine semantics — a tag matched by neither the
    // framework filter (tags.*) nor the native table is invoked as a Lua
    // global of the same name, fn(e, attrs). The framework relies on this
    // for handlers it defines as plain globals (e.g. yesno, whose tags.yesno
    // registration is commented out because the fallback makes it
    // redundant). Only engages when the global is a function.
    lua_getglobal(L, tagname.c_str());
    if (lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        const std::vector<std::pair<std::string, std::string>> attrs(m.begin(), m.end());
        self->CallEvent(tagname, attrs, false);
        return 0;
    }
    lua_pop(L, 1);

    // Unregistered tag: emit a bounded first-occurrence trace by tag name.
    if (!TagTraceVerbose() && self->seen_tags_.insert(tagname).second)
        Log(kLogInfo, "tag[trace]: " + tagname);
    return 0;
}

} // namespace artc
