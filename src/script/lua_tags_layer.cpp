// lua_tags_layer.cpp — layer lifecycle, transforms, tweens, transitions.
//
// lyc/lyprop/lydel/lyedit drive layer state through the compositor;
// lytween/tweenset/anime animate it; trans/uitrans crossfade between
// retained frames; lyevent registers click/rollover handlers; lyshader
// loads the per-layer GLSL. lydel additionally drops the dependent state
// (videos / E-mote players / message pages / event registrations of the
// deleted subtree).
#include "script/lua_engine.h"
#include "util/save_storage.h"
#include "render/compositor.h"
#include "render/emote_player.h"
#include "render/video_player.h"
#include "render/stb_image.h"
#include "log/logger.h"
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace artc {

bool LuaEngine::TagLyrenameRaw(lua_State *L) {
    lua_getfield(L, 2, "id");
    const char *id = lua_tostring(L, -1);
    lua_getfield(L, 2, "to");
    const char *to = lua_tostring(L, -1);
    if (id && to && compositor_) compositor_->RenameLayer(id, to);
    lua_pop(L, 2);
    return true;
}

bool LuaEngine::TagLyShader(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    if(m.count("id") && m.count("file"))
        compositor_->LoadShader(m.at("id"),ResolvePackPath(m.at("file")));
    return true;
}

bool LuaEngine::TagLyEvent(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    // Every registration takes effect: the original re-applies the event on
    // each tag (0x1400d973d / 0x1400d968b), and the framework relies on it for
    // btnstat-style repeats — a later mode=enable/disable for the same
    // (id, type) must replace the previous state. StoreLyevent keeps the
    // handler while letting the newest mode tag gate it.
    StoreLyevent(m["id"], {m.begin(), m.end()});
    return true;
}

namespace {
// [lyc color=…] — strtoul base 16; exactly six hex digits (or "0x" + six)
// means an opaque RGB colour, otherwise the value is 0xAARRGGBB
// (HENPRI.exe 0x1400d5bfb decides that before 0x1400d5c1e's 0xff000000).
uint32_t ParseLayerColor(const std::string &s) {
    const bool prefixed = s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    const size_t digits = s.size() - (prefixed ? 2 : 0);
    const uint32_t c = static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
    return digits == 6 ? (c | 0xFF000000u) : c;
}
} // namespace

// [lyc] — create a layer. The original tries `file` through the resource
// manager first; when that fails it needs width+height+color and builds a
// solid bitmap (0x1400d5962 / 0x1400d59b2–0x1400d5d40). Either way the new
// layer is anchored at the centre of its bitmap (0x1400d601e) and a same-id
// layer is deleted first via lydel (0x1400d608b).
bool LuaEngine::TagLyCreate(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    const std::string id = m["id"];
    compositor_->DeleteLayerExact(id);
    const auto file = m.find("file");
    if (file != m.end() && !file->second.empty()) {
        if (packs_) {
            compositor_->SetPackManager(packs_);
            const auto mask = m.find("mask");
            if (mask != m.end() && !mask->second.empty())
                compositor_->LoadImageMasked(id, ResolvePackPath(file->second),
                                             ResolvePackPath(mask->second));
            else
                compositor_->LoadImage(id, ResolvePackPath(file->second));
        }
        compositor_->SetLayerAnchorCenter(id);
        return true;
    }
    const auto width = m.find("width");
    const auto height = m.find("height");
    const auto color = m.find("color");
    const int w = width == m.end() ? 0 : std::atoi(width->second.c_str());
    const int h = height == m.end() ? 0 : std::atoi(height->second.c_str());
    if (w < 1 || h < 1 || color == m.end() || color->second.empty()) {
        // The original reports "指定されたファイルは見つからないか、非対応形式です。"
        // and continues; the script expects no layer.
        Log(kLogWarn, "lyc: no image file and no usable width/height/color: " + id);
        return false;
    }
    compositor_->LoadSolidImage(id, w, h, ParseLayerColor(color->second));
    compositor_->SetLayerAnchorCenter(id);
    return true;
}

bool LuaEngine::TagLyProp(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    if(m.count("intermediate_render_mask"))
        m["intermediate_render_mask"]=ResolvePackPath(m["intermediate_render_mask"]);
    compositor_->SetProps(m["id"], m);
    return true;
}

bool LuaEngine::TagTweenSet(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    compositor_->BeginTweenSet();
    return true;
}

bool LuaEngine::TagTweenSetEnd(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    compositor_->EndTweenSet(NowMs());
    return true;
}

// lytween — timed layer-property animation.
bool LuaEngine::TagLyTween(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    // KrKr2-Next: real tween (see Compositor::AddTween).
    compositor_->AddTween(m["id"], m, NowMs());
    return true;
}

bool LuaEngine::TagLyTweenDel(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    compositor_->DeleteTweens(m["id"]);
    return true;
}

bool LuaEngine::TagLyDel(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    compositor_->DeleteLayer(m["id"]);
    // Drop click handlers of the deleted subtree (like the title
    // button group "500"): otherwise stale buttons registered via
    // lyevent keep receiving hit-test hits inside the story.
    const std::string lid = m["id"];
    const std::string pre = lid + ".";
    // A recreated layer is a fresh object: its first [chgmsg] selection must
    // reset the font state again.
    for (auto it = font_slots_seen_.begin(); it != font_slots_seen_.end();) {
        if (*it == lid || it->compare(0, pre.size(), pre) == 0)
            it = font_slots_seen_.erase(it);
        else
            ++it;
    }
    for(auto it=videos_.begin();it!=videos_.end();) {
        if(it->first==lid || it->first.compare(0,pre.size(),pre)==0) it=videos_.erase(it);
        else ++it;
    }
    // E-mote players own their scene subtree; dropping the registry
    // entry alone would let the next frame re-create its layers under
    // a deleted parent.
    for(auto it=emotes_.begin();it!=emotes_.end();) {
        if(it->first==lid || it->first.compare(0,pre.size(),pre)==0) {
            it->second->RemoveLayers(*compositor_,it->first);
            it=emotes_.erase(it);
        } else ++it;
    }
    for (auto it = msg_text_.begin(); it != msg_text_.end();) {
        if (it->first == lid || it->first.compare(0, pre.size(), pre) == 0)
            it = msg_text_.erase(it);
        else ++it;
    }
    for (auto it = lyevents_.begin(); it != lyevents_.end();) {
        if (it->first == lid ||
            it->first.compare(0, pre.size(), pre) == 0)
            it = lyevents_.erase(it);
        else
            ++it;
    }
    return true;
}

bool LuaEngine::TagFlip(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    compositor_->Draw();
    return true;
}

// [trans] — retain the previous scene and start its transition. The handler
// (HENPRI.exe 0x1400e10c0) reads type/time/rule/vague/input:
//   type=0  immediate switch, the retained frame is discarded (0x1400e1184)
//   type=1  plain fade of the previous frame (default when no rule)
//   type=2  rule wipe; the rule image must be grayscale (0x1400e169b)
// `input` decides whether the transition may be skipped by a tap: "0" means
// no (state 4), absent/other means yes (state 2). The following [wait] is the
// consumer, so the flag is handed to it.
bool LuaEngine::TagTrans(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    int time = 0;
    if (m.count("time")) time = std::atoi(m["time"].c_str());
    const auto type_it = m.find("type");
    const int type = type_it != m.end() ? std::atoi(type_it->second.c_str()) : -1;
    const auto input_it = m.find("input");
    transition_input_block_ = input_it != m.end() && input_it->second == "0";
    if (type == 0) {
        // Immediate cut: commit current layers to the retained scene FBO
        // (HENPRI.exe 0x1400e119e -> CStage::Flip 0x14014e380), drop any
        // running crossfade, and do not wait.
        compositor_->DiscardTransitionFrame();
        compositor_->CommitScene();
        transition_wait_ = false;
        return true;
    }
    transition_wait_ = true;
    if (time <= 0) {
        // Zero-duration fade commits immediately (HENPRI.exe 0x1400b7660 ->
        // CStage::Flip 0x14014e380) so a subsequent [trans time>0] in the same
        // tick captures this committed state instead of the pre-edit frame.
        compositor_->DiscardTransitionFrame();
        compositor_->CommitScene();
        return true;
    }
    // type=1 is a plain fade even when a rule is named; type=2 (or no type and
    // a rule present) is the rule wipe.
    const bool want_rule = type == 2 || (type < 0 && m.count("rule") && !m.at("rule").empty());
    std::vector<uint8_t> rule;
    int rw = 0, rh = 0;
    const auto rit = m.find("rule");
    if (want_rule && rit != m.end() && !rit->second.empty() && packs_) {
        std::vector<uint8_t> png;
        std::string path = ResolvePackPath(rit->second);
        if (!packs_->Read(path, png)) packs_->Read(path + ".png", png);
        if (!png.empty()) {
            int ch = 0;
            // Decode as RGBA first: the original rejects a rule that is not
            // grayscale (0x1400e169b) instead of silently converting it.
            uint8_t *px = stbi_load_from_memory(png.data(), (int)png.size(), &rw, &rh, &ch, 4);
            bool gray = px != nullptr;
            for (size_t k = 0; px && gray && k < static_cast<size_t>(rw) * rh; ++k)
                if (px[k * 4] != px[k * 4 + 1] || px[k * 4] != px[k * 4 + 2]) gray = false;
            if (px && !gray) {
                Log(kLogError, "trans: rule is not grayscale: " + rit->second);
                stbi_image_free(px);
                px = nullptr;
                rw = rh = 0;
            }
            if (px) {
                rule.resize(static_cast<size_t>(rw) * rh);
                for (size_t k = 0; k < rule.size(); ++k) rule[k] = px[k * 4];
                stbi_image_free(px);
            } else {
                rw = rh = 0;
            }
        }
    }
    int vague = 0;
    if (m.count("vague")) vague = std::atoi(m["vague"].c_str());
    compositor_->BeginTransition(NowMs(), time, rule, rw, rh, vague);
    return true;
}

bool LuaEngine::TagLyEdit(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    // Replace a layer's image and/or restate its transform/alpha.
    if (m.count("file")) compositor_->LoadImage(m["id"], ResolvePackPath(m["file"]));
    std::map<std::string, std::string> props;
    for (const char *k : {"left", "top", "alpha", "clip", "xscale", "yscale"})
        if (m.count(k)) props[k] = m[k];
    if (!props.empty()) compositor_->SetProps(m["id"], props);
    return true;
}

bool LuaEngine::TagAnime(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    const std::string id = m.count("id") ? m["id"] : "";
    const std::string mode = m.count("mode") ? m["mode"] : "init";
    const std::string file = m.count("file") ? ResolvePackPath(m["file"]) : "";
    const int time = std::atoi((m.count("time") ? m["time"]
                               : (m.count("0") ? m["0"] : "0")).c_str());
    const int loop = m.count("loop") ? std::atoi(m["loop"].c_str()) : -1;
    std::map<std::string, std::string> props;
    for (const char *k : {"left", "top", "alpha", "clip", "anchorx", "anchory",
                          "xscale", "yscale"})
        if (m.count(k)) props[k] = m[k];
    compositor_->SetAnimeFrame(id, mode, file, time, loop, props, NowMs());
    return true;
}


// [avoid] — the handler only stores its two parameters (0x1400ca1c0): `file`
// is the overlay image shown while the engine is "avoiding" (app inactive) and
// `windowbutton` is the policy for window-button events (0 = swallow,
// 1 = pass, 2 = close avoid then continue). setAvoid (0x1400b7f50) loads the
// image into a dedicated stage slot, toggles the s.status.avoid system
// variable and pauses the sound/video managers.
bool LuaEngine::TagAvoid(const std::string &tag, TagAttrs &m) {
    // An empty file does not replace the stored one (0x1400ca229 only copies a
    // different, non-empty name); windowbutton is *always* read, and a missing
    // attribute means 0 (operator[] + atoi, 0x1400ca295).
    const auto file = m.find("file");
    if (file != m.end() && !file->second.empty()) avoid_file_ = file->second;
    avoid_windowbutton_ = std::atoi(m.count("windowbutton") ? m["windowbutton"].c_str() : "0");
    return true;
}

void LuaEngine::SetAvoid(bool on) {
    if (on == avoid_on_) return;
    if (on && avoid_file_.empty()) return;   // the original cannot open an empty name
    avoid_on_ = on;
    sysvals_["status.avoid"] = on ? "1" : "0";
    if (!compositor_) return;
    // A dedicated, top-most layer: our z comes from the id's leading number.
    const std::string layer = "9990.avoid";
    if (on) {
        compositor_->SetPackManager(packs_);
        compositor_->LoadImage(layer, ResolvePackPath(avoid_file_));
        compositor_->SetProps(layer, {{"left", "0"}, {"top", "0"}});
        Log(kLogInfo, "avoid: on (" + avoid_file_ + ")");
    } else {
        compositor_->DeleteLayerExact(layer);
        Log(kLogInfo, "avoid: off");
    }
}

// [slider] — an engine-composed widget: a background (track) layer and a
// controller (knob) layer, positioned from the current value of `var_name`.
// The handler (0x1400caa40) reads x/y/width|height/background_path/
// controller_path/var_min/var_max/var_name/onslide/id; `width` selects a
// horizontal slider, `height` a vertical one, and a missing orientation (or
// id) is a script error. Coordinates are parent-layer local in the original;
// our top-level UI layers live in stage space, which is the same thing there.
bool LuaEngine::TagSlider(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    const std::string id = m["id"];
    const bool has_width = m.count("width") && !m["width"].empty();
    const bool has_height = m.count("height") && !m["height"].empty();
    if (id.empty() || (!has_width && !has_height)) {
        Log(kLogError, "slider: parameters missing or invalid (id/width|height)");
        return true;
    }
    SliderState st;
    st.id = id;
    st.vertical = !has_width && has_height;
    st.var_name = m.count("var_name") ? m["var_name"] : "";
    st.onslide = m.count("onslide") ? m["onslide"] : "";
    st.min_v = m.count("var_min") ? std::atoi(m["var_min"].c_str()) : 0;
    st.max_v = m.count("var_max") ? std::atoi(m["var_max"].c_str()) : 0;
    if (st.max_v == st.min_v) st.max_v = st.min_v + 1;
    int now = 0;
    if (!st.var_name.empty()) {
        const auto it = vars_.find(st.var_name);
        if (it != vars_.end()) {
            now = std::atoi(it->second.c_str());
        } else if (st.var_name.rfind("s.", 0) == 0) {
            const auto s = sysvals_.find(st.var_name.substr(2));
            if (s != sysvals_.end()) now = std::atoi(s->second.c_str());
        }
    }
    const int lo = std::min(st.min_v, st.max_v), hi = std::max(st.min_v, st.max_v);
    st.value = std::clamp(now, lo, hi);
    const float x = m.count("x") ? std::strtof(m["x"].c_str(), nullptr) : 0.0f;
    const float y = m.count("y") ? std::strtof(m["y"].c_str(), nullptr) : 0.0f;
    compositor_->SetPackManager(packs_);
    const auto bg = m.find("background_path");
    if (bg != m.end() && !bg->second.empty())
        compositor_->LoadImage(id, ResolvePackPath(bg->second));
    compositor_->SetProps(id, {{"left", std::to_string(x)}, {"top", std::to_string(y)}});
    st.knob_id = id + ".knob";
    const auto ctl = m.find("controller_path");
    if (ctl != m.end() && !ctl->second.empty())
        compositor_->LoadImage(st.knob_id, ResolvePackPath(ctl->second));
    const auto track = compositor_->GetLayerInfo(id);
    st.track_left = track.left;
    st.track_top = track.top;
    st.track_w = track.width;
    st.track_h = track.height;
    sliders_[id] = st;
    PositionSliderKnob(sliders_[id]);
    return true;
}

void LuaEngine::PositionSliderKnob(SliderState &st) {
    if (!compositor_) return;
    const auto knob = compositor_->GetLayerInfo(st.knob_id);
    const float len = st.vertical ? st.track_h : st.track_w;
    const float knob_len = st.vertical ? knob.height : knob.width;
    const float span = std::max(0.0f, len - knob_len);
    const float range = float(st.max_v - st.min_v);
    const float ratio = range == 0 ? 0.0f
        : std::clamp((float(st.value) - float(st.min_v)) / range, 0.0f, 1.0f);
    if (st.vertical)
        compositor_->SetProps(st.knob_id, {{"left", std::to_string(st.track_left)},
                                           {"top", std::to_string(st.track_top + ratio * span)}});
    else
        compositor_->SetProps(st.knob_id, {{"left", std::to_string(st.track_left + ratio * span)},
                                           {"top", std::to_string(st.track_top)}});
}

void LuaEngine::SliderDragTo(const std::string &id, float x, float y) {
    if (!compositor_) return;
    const auto it = sliders_.find(id);
    if (it == sliders_.end()) return;
    auto &st = it->second;
    const auto knob = compositor_->GetLayerInfo(st.knob_id);
    const float len = st.vertical ? st.track_h : st.track_w;
    const float knob_len = st.vertical ? knob.height : knob.width;
    const float span = std::max(1.0f, len - knob_len);
    float ratio = st.vertical ? (y - st.track_top) / span : (x - st.track_left) / span;
    ratio = std::clamp(ratio, 0.0f, 1.0f);
    const int lo = std::min(st.min_v, st.max_v), hi = std::max(st.min_v, st.max_v);
    int value = st.min_v + (int)std::lround(ratio * (st.max_v - st.min_v));
    value = std::clamp(value, lo, hi);
    if (value == st.value) { PositionSliderKnob(st); return; }
    st.value = value;
    PositionSliderKnob(st);
    // The widget does not write the variable: the script's onslide(int) does.
    const std::string onslide = st.onslide;
    if (!onslide.empty()) CallIntFunction(onslide, value, true);
}

bool LuaEngine::SliderHit(float x, float y, std::string *id) const {
    for (const auto &kv : sliders_) {
        const auto &st = kv.second;
        if (x >= st.track_left && y >= st.track_top &&
            x < st.track_left + st.track_w && y < st.track_top + st.track_h) {
            if (id) *id = kv.first;
            return true;
        }
    }
    return false;
}

// [lysave] — the handler (0x1400da290) dumps the surface of layer `id` as PNG
// into the save directory: `file` names it, and a missing name falls back to
// the layer's own resource name. Failures only log (the script continues):
// 「指定されたレイヤーが見つかりません。」/「このレイヤーにはサーフェイスがありません。」.
bool LuaEngine::TagLySave(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return true;
    const std::string id = m.count("id") ? m["id"] : "";
    if (id.empty()) { Log(kLogError, "lysave: layer not found"); return true; }
    SnapshotImage image;
    if (!compositor_->SnapshotLayer(id, image)) {
        Log(kLogError, "lysave: layer not found or has no surface: " + id);
        return true;
    }
    std::string file = m.count("file") ? m["file"] : "";
    if (file.empty()) file = compositor_->GetLayerInfo(id).source_file;
    if (file.empty()) { Log(kLogError, "lysave: no file name for " + id); return true; }
    if (file.size() < 4 || file.substr(file.size() - 4) != ".png") file += ".png";
    std::vector<uint8_t> png;
    const auto path = SavePath(save_dir_, file);
    if (path.empty() || !image.EncodePng(image.width, image.height, png) ||
        !WriteSaveFile(path, png))
        Log(kLogError, "lysave: cannot write " + file);
    else
        Log(kLogInfo, "lysave: wrote " + file + " " + std::to_string(image.width) + "x" +
                          std::to_string(image.height));
    return true;
}

bool LuaEngine::TagUiDel(const std::string &tag, TagAttrs &m) {
    const std::string id = m.count("id") ? m["id"] : "";
    if (id.empty()) return true;
    const auto it = sliders_.find(id);
    if (it != sliders_.end()) {
        if (compositor_) {
            compositor_->DeleteLayerExact(it->second.knob_id);
            compositor_->DeleteLayerExact(it->second.id);
        }
        sliders_.erase(it);
    }
    return true;
}

bool LuaEngine::TagUiTrans(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    const std::string t = m.count("time") ? m["time"] : (m.count("0") ? m["0"] : "500");
    const int time = std::atoi(t.c_str());
    transition_wait_ = true;
    if (time > 0) {
        compositor_->BeginTransition(NowMs(), time, {}, 0, 0, 0);
    } else {
        compositor_->DiscardTransitionFrame();
        compositor_->CommitScene();
    }
    return true;
}

bool LuaEngine::TagLyDrag(const std::string &tag, TagAttrs &m) {
    if (!compositor_ || !m.count("id")) return false;
    compositor_->SetProps(m["id"], {{"draggable", "1"}});
    return true;
}

bool LuaEngine::TagHide(const std::string &tag, TagAttrs &m) {
    if (!compositor_) return false;
    // `allow` is the permission byte (ctx+0x37b8, single "0" = false); it
    // gates the system-command path, not this tag. The `hide` tag itself sets
    // the pending flag, so the next main-loop pass enters state 5 regardless
    // (0x1400c107c-0x1400c10c6).
    const bool allow = !m.count("allow") || m["allow"] != "0";
    hide_allowed_ = allow;
    // window= is the comma-separated list hidden while the hide mode is on.
    hide_window_layers_.clear();
    if (m.count("window")) {
        const std::string &list = m.at("window");
        auto trim = [](std::string v) {
            size_t a = 0, b = v.size();
            while (a < b && std::isspace(static_cast<unsigned char>(v[a]))) ++a;
            while (b > a && std::isspace(static_cast<unsigned char>(v[b - 1]))) --b;
            return v.substr(a, b - a);
        };
        size_t s = 0;
        while (s <= list.size()) {
            size_t e = list.find(',', s);
            std::string id = trim(list.substr(s, e == std::string::npos ? std::string::npos : e - s));
            if (!id.empty()) hide_window_layers_.push_back(id);
            if (e == std::string::npos) break;
            s = e + 1;
        }
    }
    if (hidden_) return true;
    // Enter the hide mode: hide the window layers, fire hidein and wait for
    // the hide key (state 5). There is no timed transition.
    for (const auto &id : hide_window_layers_)
        compositor_->SetProps(id, {{"visible", "0"}});
    hidden_ = true;
    hide_waiting_ = true;
    const auto it = named_events_.find("onhidein");
    const std::vector<std::pair<std::string, std::string>> attrs =
        it == named_events_.end()
            ? std::vector<std::pair<std::string, std::string>>{}
            : it->second;
    FireTagEvent("setonhidein", attrs);
    return true;
}

// Original state-5 exit: restore the hidden layers, leave the mode and fire
// setonhideout (0x1400c6390/0x1400c646f). Hosts call this for their hide key.
bool LuaEngine::NotifyHideToggle() {
    if (!hidden_) return false;
    for (const auto &id : hide_window_layers_)
        if (compositor_) compositor_->SetProps(id, {{"visible", "1"}});
    hide_window_layers_.clear();
    hidden_ = false;
    hide_waiting_ = false;
    const auto it = named_events_.find("onhideout");
    const std::vector<std::pair<std::string, std::string>> attrs =
        it == named_events_.end()
            ? std::vector<std::pair<std::string, std::string>>{}
            : it->second;
    FireTagEvent("setonhideout", attrs);
    return true;
}

} // namespace artc
