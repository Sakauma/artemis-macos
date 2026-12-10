// engine_context.cpp — see engine_context.h.
#include "core/engine_context.h"

#include "audio/audio.h"
#include "audio/audio_channels.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include "pack/pf8_reader.h"
#include "render/compositor.h"
#include "script/asb_parser.h"
#include "script/iet_interpreter.h"
#include "script/lua_engine.h"
#include "util/encoding.h"

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace fs = std::filesystem;

namespace artc {
namespace {

std::string ToLower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower((unsigned char)c));
    return s;
}

bool EndsWith(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string FileBasename(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string DirBasename(const std::string &dir) {
    std::string trimmed = dir;
    while (trimmed.size() > 1 && (trimmed.back() == '/' || trimmed.back() == '\\'))
        trimmed.pop_back();
    return FileBasename(trimmed);
}

bool IsValidUtf8(const std::string &s) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (static_cast<unsigned char>(s[i + 1]) & 0xC0) != 0x80)
                return false;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
            if (c == 0xE0 && c1 < 0xA0) return false;
            if (c == 0xED && c1 > 0x9F) return false;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 >= n) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80)
                return false;
            if (c == 0xF0 && c1 < 0x90) return false;
            if (c == 0xF4 && c1 > 0x8F) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string DecodeTitleToUtf8(const std::string &raw, const std::string &charset) {
    if (raw.empty()) return {};
    const std::string cs = ToLower(charset);
    std::string converted;
    if (cs == "shift_jis" || cs == "sjis" || cs == "cp932" || cs == "ms932") {
        if (ShiftJisToUtf8(raw, converted)) return converted;
        return IsValidUtf8(raw) ? raw : std::string{};
    }
    if (IsValidUtf8(raw)) return raw;
    if (ShiftJisToUtf8(raw, converted)) return converted;
    return {};
}

// See EngineContext::Current — registry only (hosts publish their instance).
EngineContext *g_current_ctx = nullptr;

} // namespace

EngineContext::EngineContext() = default;
EngineContext::~EngineContext() { Shutdown(); }

// Resolve the primary pack in `data_dir` (or return a direct .pfs path):
//   1. root.pfs (case-insensitive, matching every host's historical resolution)
//   2. <basename_of_dir>.pfs (case-insensitive, e.g. MyGame/MyGame.pfs)
//   3. First .pfs containing system.ini (when multiple packs exist)
//   4. Alphabetically first .pfs
std::string EngineContext::ResolvePack(const std::string &data_dir,
                                       const PackManager::FileProvider *provider) const {
    std::vector<std::string> packs;
    // A direct `.pfs` path is already the chain base.  This check must happen
    // before provider directory enumeration because a DocumentsProvider
    // cannot list a file URI as a directory.
    if (EndsWith(ToLower(data_dir), ".pfs")) {
        return data_dir;
    } else if (provider && provider->list) {
        std::vector<std::string> names;
        if (!provider->list(data_dir, names)) return {};
        for (const auto &name : names) {
            if (EndsWith(ToLower(name), ".pfs")) packs.push_back(data_dir + "/" + name);
        }
    } else {
        std::error_code ec;
        if (!fs::is_directory(data_dir, ec)) return data_dir;
        for (const auto &e : fs::directory_iterator(data_dir, ec)) {
            std::error_code file_ec;
            if (e.is_regular_file(file_ec) &&
                EndsWith(ToLower(e.path().filename().string()), ".pfs"))
                packs.push_back(e.path().string());
        }
    }
    if (packs.empty()) return {};
    if (packs.size() == 1) return packs.front();

    std::sort(packs.begin(), packs.end());

    // 1. root.pfs always wins.
    for (const auto &p : packs) {
        if (ToLower(FileBasename(p)) == "root.pfs") return p;
    }

    // 2. <basename_of_dir>.pfs (case-insensitive) beats unrelated side packs.
    const std::string dir_base = DirBasename(data_dir);
    if (!dir_base.empty() && dir_base != "." && dir_base != ".." && dir_base != "/") {
        const std::string want = ToLower(dir_base) + ".pfs";
        for (const auto &p : packs) {
            if (ToLower(FileBasename(p)) == want) return p;
        }
    }

    // 3. Prefer a pack whose index contains system.ini.
    for (const auto &p : packs) {
        Pf8Reader probe;
        bool opened = false;
        if (provider && provider->openRead) {
            const int fd = provider->openRead(p);
            if (fd >= 0) opened = probe.OpenFd(p, fd);
        } else {
            opened = probe.Open(p);
        }
        Pf8Entry entry;
        if (opened && probe.Find("system.ini", entry)) return p;
    }

    // 4. Deterministic fallback.
    return packs.front();
}

// Match the target OS section first (unmodified Windows system.ini defines
// [WINDOWS] 1600x900 alongside [ANDROID] 1280x720), falling back to the
// sibling section when only one is present.
int EngineContext::StageInt(const char *key, int fallback) const {
    const char *primary = (os_id_ == "windows") ? "WINDOWS" : "ANDROID";
    const char *secondary = (os_id_ == "windows") ? "ANDROID" : "WINDOWS";
    int v = ini_.GetInt(primary, key, 0);
    if (v <= 0) v = ini_.GetInt(secondary, key, 0);
    return v > 0 ? v : fallback;
}

std::string EngineContext::StageString(const char *key, const char *fallback) const {
    const char *primary = (os_id_ == "windows") ? "WINDOWS" : "ANDROID";
    const char *secondary = (os_id_ == "windows") ? "ANDROID" : "WINDOWS";
    std::string v = ini_.Get(primary, key);
    if (v.empty()) v = ini_.Get(secondary, key);
    return v.empty() ? std::string(fallback ? fallback : "") : v;
}

bool EngineContext::Open(const std::string &data_dir, const std::string &os_id,
                         const std::vector<uint8_t> &explicit_key) {
    return Open(data_dir, os_id, explicit_key, {});
}

bool EngineContext::Open(const std::string &data_dir, const std::string &os_id,
                         const std::vector<uint8_t> &explicit_key,
                         const std::string &save_dir) {
    return Open(data_dir, os_id, explicit_key, save_dir, {});
}

bool EngineContext::Open(const std::string &data_dir, const std::string &os_id,
                         const std::vector<uint8_t> &explicit_key,
                         const std::string &save_dir,
                         const PackManager::FileProvider &provider) {
    os_id_ = os_id;
    if (packs_) return true;  // keep the current chain until Shutdown()
    const std::string pack = ResolvePack(data_dir, provider.list ? &provider : nullptr);
    packs_ = std::make_unique<PackManager>();
    std::string opened_desc;
    if (!pack.empty()) {
        if (!packs_->OpenChain(pack, explicit_key, provider)) {
            Log(kLogError, "engine: cannot open pack chain: " + pack);
            Shutdown();
            return false;
        }
        opened_desc = pack;
    } else if (packs_->OpenLooseDir(data_dir, provider)) {
        opened_desc = fs::path(packs_->PackPath()).parent_path().string() + " (loose)";
    } else {
        Log(kLogError, "engine: no .pfs pack or loose system.ini at " + data_dir);
        Shutdown();
        return false;
    }
    const fs::path base_dir = fs::path(packs_->PackPath()).parent_path();
    save_dir_ = save_dir.empty() ? base_dir.string() : save_dir;
    // The compositor object belongs to the opened graph; its GL allocation
    // is deferred to Start(true). Window detach/reattach retains this object
    // and the live session; only explicit reset or shutdown releases it.
    if (!compositor_) {
        compositor_ = std::make_unique<Compositor>();
        compositor_->SetPackManager(packs_.get());
    }
    std::vector<uint8_t> ini_bytes;
    if (packs_->Read("system.ini", ini_bytes)) {
        std::string ini_text(ini_bytes.begin(), ini_bytes.end());
        if (ini_text.size() >= 3 &&
            static_cast<unsigned char>(ini_text[0]) == 0xEF &&
            static_cast<unsigned char>(ini_text[1]) == 0xBB &&
            static_cast<unsigned char>(ini_text[2]) == 0xBF) {
            ini_text.erase(0, 3);
        }
        ini_.Parse(ini_text);
    }
    title_ = DecodeTitleToUtf8(StageString("TITLE", ""), StageString("CHARSET", ""));
    if (save_dir.empty()) {
        // Honor system.ini SAVEPATH (HENPRI.exe 0x14009a169) only when the host
        // did not supply an explicit save directory, and reject absolute or
        // parent-traversal values so a pack cannot redirect writes outside the
        // game folder.
        std::string sp = StageString("SAVEPATH", "");
        for (char &c : sp) if (c == '\\') c = '/';
        if (!sp.empty() && sp[0] != '/' && sp.find(':') == std::string::npos &&
            sp.find('\0') == std::string::npos) {
            fs::path rel(sp);
            bool safe = !rel.is_absolute();
            for (const auto &part : rel) {
                if (part == "..") { safe = false; break; }
            }
            if (safe)
                save_dir_ = (base_dir / rel).lexically_normal().string();
        }
    }
    audio_ = audio_factory_ ? audio_factory_() : std::make_unique<Audio>();
    audio_->Init(packs_.get());
    sounds_ = std::make_unique<AudioChannels>(*audio_);
    stage_w_ = std::max(1, StageInt("WIDTH", 1280));
    stage_h_ = std::max(1, StageInt("HEIGHT", 720));
    Log(kLogInfo, "engine: pack=" + opened_desc + " os=" + os_id_ + " stage=" +
                      std::to_string(stage_w_) + "x" + std::to_string(stage_h_));
    return true;
}

bool EngineContext::Start(bool with_compositor) {
    if (!packs_) {
        Log(kLogError, "engine: Start() before Open()");
        return false;
    }
    if (with_compositor) {
        if (!compositor_) {
            compositor_ = std::make_unique<Compositor>();
            compositor_->SetPackManager(packs_.get());
        }
        compositor_->ReleaseGl();  // previous context (if any) is gone
        compositor_->Init(stage_w_, stage_h_);
    }

    lua_ = std::make_unique<LuaEngine>();
    lua_->SetSaveDir(save_dir_);
    if (!lua_->Init(packs_.get(), ini_, os_id_, stage_w_, stage_h_,
                    compositor_.get(), audio_.get(), sounds_.get())) {
        Log(kLogError, "engine: lua init failed");
        lua_.reset();
        return false;
    }
    return true;
}

bool EngineContext::BootFramework(bool drain_boot_queue) {
    if (!lua_) {
        Log(kLogError, "engine: BootFramework() before Start()");
        return false;
    }
    runner_ = std::make_unique<AsbRunner>();
    runner_->SetPackSource(packs_.get());
    runner_->SetLuaEngine(lua_.get());

    // Install the transfer handlers before the boot script runs: boot-chain
    // scripts queue their own jumps through eqtag (brand_logo queues the logo
    // sequence), and IetRunner drains that queue at each line so the logos run
    // before the title label instead of behind the already-drawn title.
    lua_->SetScriptRunner(runner_.get());
    AsbRunner *boot_runner = runner_.get();
    lua_->SetJumpHandler([boot_runner](const std::string &file, const std::string &label) {
        boot_runner->Jump(file, label);
    });
    lua_->SetCallHandler([boot_runner](const std::string &file, const std::string &label) {
        boot_runner->Call(file, label);
    });
    lua_->SetStopHandler([boot_runner](const std::string &tag) {
        if (tag == "stop") { boot_runner->Halt(); return; }
        if (!boot_runner->Return()) boot_runner->Halt();
    });

    std::string boot_script = StageString("BOOT", "system/first.iet");
    for (char &c : boot_script) if (c == '\\') c = '/';
    while (!boot_script.empty() && boot_script.front() == '/') boot_script.erase(boot_script.begin());
    if (boot_script.empty()) boot_script = "system/first.iet";

    IetRunner iet(packs_.get(), lua_.get());
    if (!iet.Run(boot_script)) {
        Log(kLogError, "engine: " + boot_script + " missing; boot aborted");
        return false;
    }
    // Park the script runner on the boot script so bare-label tags queued by
    // the boot chain resolve in the boot script (see AsbRunner::LoadBootAnchor). A
    // queued transfer may already have loaded another script — keep that one.
    if (!runner_->Loaded()) runner_->LoadBootAnchor(boot_script);
    // CLI harness order: drain the boot jumps before the frame-loop handlers
    // exist (the estag03 "call" is user-triggered and is not queued here).
    if (drain_boot_queue) {
        while (lua_->HasQueuedTag()) {
            std::string name;
            std::vector<std::pair<std::string, std::string>> attrs;
            if (!lua_->PopQueuedTag(&name, &attrs)) break;
            if (name == "jump") {
                std::string file, label;
                for (const auto &kv : attrs) {
                    if (kv.first == "file") file = kv.second;
                    else if (kv.first == "label") label = kv.second;
                }
                Log(kLogInfo, "boot queued [" + name + "] file=" + file +
                                  " label=" + label);
                runner_->Jump(file, label);
            } else {
                lua_->DispatchTag(name, attrs, false);
            }
        }
    }

    Log(kLogInfo, "engine: boot sequence finished");
    return true;
}

bool EngineContext::Boot(const std::string &data_dir, const std::string &os_id,
                         const std::vector<uint8_t> &explicit_key) {
    return Open(data_dir, os_id, explicit_key) && Start() && BootFramework();
}

void EngineContext::ResetSession() {
    runner_.reset();
    lua_.reset();
}

void EngineContext::Shutdown() {
    if (Current() == this) SetCurrent(nullptr);
    ResetSession();
    if (compositor_) {
        compositor_->Shutdown();
        compositor_.reset();
    }
    sounds_.reset();
    if (audio_) {
        audio_->Shutdown();
        audio_.reset();
    }
    packs_.reset();
    ini_ = Ini{};
    save_dir_.clear();
    title_.clear();
    os_id_ = "windows";
    stage_w_ = 1280;
    stage_h_ = 720;
}

// Registry only (not ownership): hosts that boot an engine publish it here so
// JNI shims can reach it. Cleared by Shutdown().
EngineContext *EngineContext::Current() { return g_current_ctx; }

void EngineContext::SetCurrent(EngineContext *ctx) { g_current_ctx = ctx; }

} // namespace artc
