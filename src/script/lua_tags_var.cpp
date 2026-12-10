// lua_tags_var.cpp — `var` and `debug` tag handlers.
//
// The `var` tag is the engine's variable system: direct assignment
// (name+data), the system= helper family (random / substr / explode /
// base64 / date / layer info / …) and the sysvals passthrough. `debug`
// mirrors the ini DEBUG_MODE / DEBUG_LEVEL globals.
#include "script/lua_engine.h"
#include "script/asb_parser.h"
#include "render/compositor.h"
#include "log/logger.h"
#include "util/save_storage.h"
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <ctime>
#include <string>
#include <zlib.h>

namespace artc {

// {"var", name="t.os", system="os"} → store the engine system value
bool LuaEngine::TagVarRaw(lua_State *L) {
    lua_getfield(L, 2, "name");
    const char *name = lua_tostring(L, -1);
    // {"var", name=…, data=pluto串} — fsave_pluto bank. The [save] tag
    // persists these; on reboot LoadSystemData re-injects them so the
    // framework's fload_pluto→e:var can restore sys/conf/gscr.
    lua_getfield(L, 2, "data");
    size_t data_size=0;
    const char *data = lua_tolstring(L, -1, &data_size);
    if (name && data) {
        vars_[name] = ResolveValue(std::string(data,data_size));
        lua_pop(L, 2);
        return true;
    }
    lua_pop(L, 1);   // nil data
    lua_getfield(L, 2, "system");
    const char *sys = lua_tostring(L, -1);
    if (name && sys) {
        auto field = [&](const char *k) -> std::string {
            lua_getfield(L, 2, k);
            const char *s = lua_tostring(L, -1);
            std::string r = s ? s : "";
            lua_pop(L, 1);
            return r;
        };
        auto rfield = [&](const char *k) -> std::string {
            return ResolveValue(field(k));
        };
        const std::string S(sys);
        if (S == "delete") {
            if (std::string(name).empty()) vars_.clear();
            else vars_.erase(name);
        } else if (S == "var_exist") {
            const std::string target = field("target");
            const bool exists = vars_.count(target) || sysvals_.count(target);
            vars_[name] = exists ? "1" : "0";
        } else if (S == "random") {
            const std::string min_s = rfield("min");
            const std::string max_s = rfield("max");
            const int64_t mn = min_s.empty() ? 0 : std::strtoll(min_s.c_str(), nullptr, 0);
            const int64_t mx = max_s.empty() ? INT64_MAX : std::strtoll(max_s.c_str(), nullptr, 0);
            int64_t v = mn;
            if (mx > mn) {
                const uint64_t diff = static_cast<uint64_t>(mx) - static_cast<uint64_t>(mn);
                const uint64_t r = static_cast<uint64_t>(std::rand());
                const uint64_t offset = (diff == UINT64_MAX) ? r : (r % (diff + 1u));
                v = static_cast<int64_t>(static_cast<uint64_t>(mn) + offset);
            }
            vars_[name] = std::to_string(v);
        } else if (S == "length") {
            const std::string src = rfield("source");
            vars_[name] = std::to_string(field("mode") == "1"
                                                   ? Utf8Length(src)
                                                   : static_cast<int>(src.size()));
        } else if (S == "find") {
            const std::string src = rfield("source");
            const std::string needle = rfield("string");
            const size_t pos = src.find(needle);
            vars_[name] = std::to_string(pos == std::string::npos ? -1
                                                                   : static_cast<long long>(pos));
        } else if (S == "substr") {
            const std::string src = rfield("source");
            const long long pos = std::strtoll(rfield("position").c_str(), nullptr, 0);
            const std::string len_s = rfield("length");
            const long long len = len_s.empty() ? static_cast<long long>(src.size())
                                                : std::strtoll(len_s.c_str(), nullptr, 0);
            if (field("mode") == "1") {
                vars_[name] = Utf8Substr(src, pos < 0 ? 0 : static_cast<size_t>(pos),
                                               len < 0 ? 0 : static_cast<size_t>(len));
            } else {
                const size_t start = pos < 0 ? 0 : std::min<size_t>(pos, src.size());
                const size_t end = std::min<size_t>(start + (len < 0 ? 0 : len), src.size());
                vars_[name] = src.substr(start, end - start);
            }
        } else if (S == "explode") {
            const auto parts = SplitEscaped(rfield("source"), field("delimiter"), field("escape"));
            for (size_t i = 0; i < parts.size(); ++i)
                vars_[std::string(name) + "." + std::to_string(i)] = parts[i];
            vars_[std::string(name) + ".size"] = std::to_string(parts.size());
        } else if (S == "unixtime") {
            vars_[name] = std::to_string(static_cast<long long>(std::time(nullptr)));
        } else if (S == "base64_encode") {
            vars_[name] = Base64Encode(rfield("source"));
        } else if (S == "url_encode") {
            vars_[name] = UrlEncode(rfield("source"));
        } else if (S == "url_decode") {
            vars_[name] = UrlDecode(rfield("source"));
        } else if (S == "fullscreen" || S == "minimize") {
            // Real window state, not a constant: func.lua's fullscreen_on/off
            // otherwise toggles unconditionally (0x1400e7a1c / 0x1400e7ab4).
            const std::string state = window_state_handler_ ? window_state_handler_(S) : "0";
            vars_[name] = state == "1" ? "1" : "0";
        } else if (S == "screen_width") {
            vars_[name] = sysvals_.count("screen_width")
                                ? sysvals_["screen_width"] : "1280";
        } else if (S == "screen_height") {
            vars_[name] = sysvals_.count("screen_height")
                                ? sysvals_["screen_height"] : "720";
        } else if (S == "file_exist" || S == "file_exists") {
            const std::string file = rfield("file");
            bool exists = false;
            if (file.size() >= 4) {
                std::string low = file;
                for (char &c : low) c = static_cast<char>(std::tolower((unsigned char)c));
                exists = low.compare(low.size() - 4, 4, ".exe") == 0;
            }
            if (!exists && packs_) exists = packs_->Exists(file);
            const std::string save = field("save");
            if (!exists && !save.empty() && save != "0") {
                const auto path = SavePath(save_dir_, file);
                std::error_code error;
                exists = !path.empty() && std::filesystem::is_regular_file(path, error);
            }
            vars_[name] = exists ? "1" : "0";
        } else if (S == "date") {
            // Save metadata reads six dotted calendar fields, not a Unix
            // timestamp or the literal string "date". Use local wall time
            // independently of the pausable monotonic animation clock.
            const std::time_t now=std::time(nullptr);std::tm date{};
            const bool valid=localtime_r(&now,&date)!=nullptr;
            if(valid) {
                const std::string prefix=std::string(name)+".";
                for(const auto& field:std::vector<std::pair<std::string,int>>{
                    {"year",date.tm_year+1900},{"month",date.tm_mon+1},{"day",date.tm_mday},
                    {"hour",date.tm_hour},{"minute",date.tm_min},{"second",date.tm_sec}})
                    vars_[prefix+field.first]=std::to_string(field.second);
            } else Log(kLogError,"date: local wall clock conversion failed");
        } else if (std::string(sys) == "get_message_tags") {
            // Message-layer tag records: the framework reads entries that start
            // with "font," and parses key,value pairs (message.lua:640). We
            // expose the layer's active font attributes in that shape.
            lua_getfield(L, 2, "id");
            const char *lid_c = lua_tostring(L, -1);
            const std::string layer = (lid_c && *lid_c) ? std::string(lid_c) : msg_layer_;
            lua_pop(L, 1);
            std::string entry;
            const auto fit = font_of_.find(layer);
            if (fit != font_of_.end() && !fit->second.empty()) {
                static const char *kOrder[] = {"face", "size", "color", "shadow",
                                               "shadowcolor", "outline",
                                               "outlinecolor", "bold", "italic",
                                               "spacebottom", "spacetop",
                                               "spacemiddle", "kerning"};
                entry = "font";
                bool has_spacebottom = false;
                for (const char *k : kOrder) {
                    const auto v = fit->second.find(k);
                    if (v != fit->second.end()) {
                        entry += std::string(",") + k + "," + v->second;
                        if (std::string(k) == "spacebottom") has_spacebottom = true;
                    }
                }
                if (entry != "font" && !has_spacebottom)
                    entry += ",spacebottom,0";
            }
            const std::string base(name);
            if (entry.empty() || entry == "font") {
                vars_[base + ".0"] = "0";
            } else {
                vars_[base + ".0"] = entry;
                vars_[base + ".1"] = "0";
            }
        } else if (std::string(sys) == "get_font") {
            // HENPRI.exe 0x1400e9b97: system font enumeration terminates with
            // "<name>.<n> = 0". Packaged titles use bundled PFS fonts, so
            // clear stale entries and emit the 0 sentinel cleanly.
            const std::string base(name);
            const std::string prefix = base + ".";
            for (auto it = vars_.begin(); it != vars_.end();) {
                if (it->first.compare(0, prefix.size(), prefix) == 0)
                    it = vars_.erase(it);
                else
                    ++it;
            }
            vars_[base + ".0"] = "0";
        } else if (std::string(sys) == "get_message_layer_width") {
            // Message-layer rendered width (the widest line of its text
            // surface). line.lua/sm.lua lay stamps out with w,h.
            int width = 0;
            if (compositor_ && !msg_layer_.empty())
                width = static_cast<int>(compositor_->GetLayerInfo(msg_layer_).width);
            vars_[name] = std::to_string(width);
        } else if (std::string(sys) == "get_message_layer_height") {
            // Rendered text height of the active message layer (HENPRI.exe
            // 0x1400e7bf8 calls CMessageLayer::vtable[+0x148], symmetric with
            // get_message_layer_width). Fall back to msg_layer_height_ only
            // when headless without a compositor.
            int height = 0;
            if (compositor_ && !msg_layer_.empty())
                height = static_cast<int>(compositor_->GetLayerInfo(msg_layer_).height);
            else if (!compositor_)
                height = msg_layer_height_;
            vars_[name] = std::to_string(height);
        } else if (std::string(sys) == "get_exe_parameter") {
            // HENPRI.exe 0x1400e9a28: command-line parameter passed to the exe.
            vars_[name] = "";
        } else if (std::string(sys) == "file_crc") {
            // HENPRI.exe 0x1400e9717: 8-char lowercase hex CRC32 of a pack file.
            const std::string file = field("file");
            std::vector<uint8_t> bytes;
            if (packs_ && !file.empty() && packs_->Read(ResolvePackPath(file), bytes)) {
                uLong c = ::crc32(0L, Z_NULL, 0);
                size_t off = 0;
                while (off < bytes.size()) {
                    const uInt chunk = static_cast<uInt>(
                        std::min<size_t>(bytes.size() - off, 0x40000000u));
                    c = ::crc32(c, bytes.data() + off, chunk);
                    off += chunk;
                }
                char hex[16];
                std::snprintf(hex, sizeof(hex), "%08x", static_cast<unsigned>(c & 0xffffffffu));
                vars_[name] = hex;
            } else {
                vars_[name] = "";
            }
        } else if (std::string(sys) == "get_layer_info") {
            // slider_dragX reads the pinned layer's stored left to derive
            // the drag percentage — return the raw stored offsets.
            lua_getfield(L, 2, "id");
            const char *lid_c = lua_tostring(L, -1);
            const bool has_lid = lid_c != nullptr;
            const std::string lid = has_lid ? std::string(lid_c) : std::string();
            lua_pop(L, 1);
            if (has_lid && compositor_) {
                const auto info = compositor_->GetLayerInfo(lid);
                const std::string nm(name);
                if (info.found) {
                    // The framework reads <name>.left/.top/.width/.height
                    // (e.g. getTabletPos: e:var("t.ly.left")). Store the
                    // bare name too for older callers.
                    vars_[nm] = std::to_string((int)info.left);
                    vars_[nm + ".left"] = std::to_string((int)info.left);
                    vars_[nm + ".top"] = std::to_string((int)info.top);
                    vars_[nm + ".width"] = std::to_string((int)info.width);
                    vars_[nm + ".height"] = std::to_string((int)info.height);
                    if (lid.find("zmask") != std::string::npos ||
                        lid.find(".mw.tb") != std::string::npos)
                        Log(kLogInfo, "layer_info: " + lid + " left=" +
                                          std::to_string((int)info.left) + " width=" +
                                          std::to_string((int)info.width));
                }
                // Transform fields are always refreshed. A missing layer gets
                // neutral defaults instead of retaining the previous query.
                vars_[nm + ".xscale"] = std::to_string(static_cast<int>(std::lround(info.xscale)));
                vars_[nm + ".yscale"] = std::to_string(static_cast<int>(std::lround(info.yscale)));
                vars_[nm + ".rotate"] = std::to_string(static_cast<int>(std::lround(info.rotate)));
                vars_[nm + ".alpha"] = std::to_string(static_cast<int>(std::lround(info.alpha)));
                if (field("style") == "map") {
                    // style='map' also exposes a real dotted Lua table for
                    // scripts that read t.ly.xscale directly, rather than
                    // querying the string-backed e:var('t.ly.xscale') key.
                    lua_pushvalue(L, LUA_GLOBALSINDEX);
                    bool valid = true;
                    size_t start = 0;
                    while (valid) {
                        const size_t dot = nm.find('.', start);
                        const std::string part = nm.substr(start, dot - start);
                        if (part.empty()) {
                            valid = false;
                            break;
                        }
                        lua_getfield(L, -1, part.c_str());
                        if (!lua_istable(L, -1)) {
                            lua_pop(L, 1);
                            lua_newtable(L);
                            lua_pushvalue(L, -1);
                            lua_setfield(L, -3, part.c_str());
                        }
                        if (dot == std::string::npos) break;
                        start = dot + 1;
                    }
                    if (valid) {
                        auto number = [&](const char *key, float value) {
                            lua_pushnumber(L, value);
                            lua_setfield(L, -2, key);
                        };
                        if (info.found) {
                            number("left", info.left);
                            number("top", info.top);
                            number("width", info.width);
                            number("height", info.height);
                        }
                        number("xscale", info.xscale);
                        number("yscale", info.yscale);
                        number("rotate", info.rotate);
                        number("alpha", info.alpha);
                    }
                    lua_pop(L, 1);
                }
            }
        } else {
            // Unknown system command: the original jumps to the end and
            // writes nothing (0x1400e9b75); a known sysval is passed through.
            const auto it = sysvals_.find(sys);
            if (it != sysvals_.end()) vars_[name] = it->second;
        }
    }
    lua_pop(L, 2);
    return true;
}

// [debugprint level= data=] — the original formats "%s(%d): %s" (script file,
// level, data) into the debug console (0x1400c8c50). Our log is the console
// equivalent; the level maps to the log severity.
bool LuaEngine::TagDebugPrint(const std::string &tag, TagAttrs &m) {
    // The original writes "%s(%d): %s" to the engine log (0x1400c8d7f):
    // current script name, the tag object's +0x58 line (0x1400c8d77) and
    // `data`; `level` only selects the log severity (0x1400c8d0d).
    const std::string data = m.count("data") ? m["data"] : "";
    const int level = m.count("level") ? std::atoi(m["level"].c_str()) : 0;
    const std::string file = script_runner_ ? script_runner_->CurrentFile() : std::string();
    Log(level >= 2 ? kLogError : kLogInfo,
        file + "(" + std::to_string(last_tag_line_) + "): " + data);
    return true;
}

// [debugreload dialog=] — discard every loaded script and reload the current
// one (0x1400c8dc0: clear the script container ctx+0xaf8, re-run the loader on
// ctx+0xb70, then MessageBoxA unless dialog="0"). A host message box has no
// portable equivalent, so the dialog arm writes the same notice to the log.
bool LuaEngine::TagDebugReload(const std::string &tag, TagAttrs &m) {
    if (!script_runner_) {
        Log(kLogInfo, "debugreload: no script runner");
        return true;
    }
    std::string error;
    if (!script_runner_->ReloadCurrent(&error)) {
        Log(kLogError, "debugreload: " + error);
        return true;
    }
    const auto dlg = m.find("dialog");
    if (dlg == m.end() || dlg->second != "0")
        Log(kLogInfo, "debugreload: loaded scripts discarded; current script reloaded");
    return true;
}

bool LuaEngine::TagDebugRaw(lua_State *L) {
    lua_getfield(L, 2, "mode");
    lua_getfield(L, 2, "level");
    debug_mode_ = static_cast<int>(lua_tointeger(L, -2));
    debug_level_ = static_cast<int>(lua_tointeger(L, -1));
    lua_pushinteger(L, debug_mode_);
    lua_setglobal(L, "DEBUG_MODE");
    lua_pushinteger(L, debug_level_);
    lua_setglobal(L, "DEBUG_LEVEL");
    lua_pop(L, 2);
    Log(kLogInfo, "debug tag: mode=" + std::to_string(debug_mode_) +
                      " level=" + std::to_string(debug_level_));
    return true;
}

} // namespace artc
