// mac_dev_script.cpp — see mac_dev_script.h.
#include "host/mac_dev_script.h"

#include "core/engine_context.h"
#include "log/logger.h"
#include "render/compositor.h"
#include "script/lua_engine.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unistd.h>

namespace artc {
namespace host {

namespace {

namespace fs = std::filesystem;

bool ParseFrame(const std::string &text, long long &frame) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), frame);
    return result.ec == std::errc() && result.ptr == text.data() + text.size() && frame > 0;
}

bool ParseCoordinate(const std::string &text, float &value) {
    char *end = nullptr;
    errno = 0;
    value = std::strtof(text.c_str(), &end);
    return !text.empty() && text.find_first_of(" \t\r\n\f\v") == std::string::npos &&
           end == text.c_str() + text.size() && errno != ERANGE &&
           std::isfinite(value) &&
           static_cast<double>(value) >= std::numeric_limits<int>::min() &&
           static_cast<double>(value) <= std::numeric_limits<int>::max();
}

bool IsKnownOptionWithValue(const std::string &option) {
    return option == "--os" || option == "--app-name" || option == "--save-dir" ||
           option == "--window" || option == "--missing-game-dir" ||
           option == "--tap" || option == "--key" || option == "--load-slot" ||
           option == "--movie" || option == "--dump-layers" || option == "--ui-dump" ||
           option == "--flick" || option == "--hover" || option == "--calllua" ||
           option == "--savetag" || option == "--snapshot" || option == "--snap-window" ||
           option == "--frames" || option == "--exit-at-frame";
}

bool WriteAllToFd(int fd, const std::vector<uint8_t> &data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const int saved = errno;
            ::close(fd);
            errno = saved;
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return ::close(fd) == 0;
}

bool EnvNonEmpty(const char *name) {
    const char *v = std::getenv(name);
    return v && *v != '\0';
}

bool EnvTruthy(const char *name) {
    const char *v = std::getenv(name);
    return v && *v != '\0' && std::strcmp(v, "0") != 0;
}

} // namespace

InteractiveSessionEnv QueryInteractiveSessionEnv() {
    InteractiveSessionEnv env;
    env.noninteractive = EnvTruthy("ARTC_NONINTERACTIVE");
    env.ci = EnvNonEmpty("CI");
    env.launched_from_finder_env = EnvTruthy("ARTC_LAUNCHED_FROM_FINDER");
    if (const char *xpc = std::getenv("XPC_SERVICE_NAME"); xpc && *xpc) {
        env.xpc_service_name = xpc;
    }
    env.stdin_is_tty = ::isatty(STDIN_FILENO) != 0;
    env.stderr_is_tty = ::isatty(STDERR_FILENO) != 0;
    env.has_ssh = EnvNonEmpty("SSH_CONNECTION") || EnvNonEmpty("SSH_TTY");
    return env;
}

bool IsInteractiveGuiSession(const MacHostOptions &opts,
                             const InteractiveSessionEnv &env) {
    if (opts.HasAutomationMode()) return false;
    if (env.noninteractive || env.ci) return false;
    if (opts.launched_from_finder || env.launched_from_finder_env) return true;
    if (env.xpc_service_name.rfind("application.", 0) == 0) return true;
    if (env.stdin_is_tty && env.stderr_is_tty) {
        if (env.has_ssh) return false;
        return true;
    }
    return false;
}

void PrintMacHostUsage(std::FILE *stream) {
    std::fprintf(stream,
                 "usage: artemis-mac [<game-dir|pack.pfs>] [--os windows|android]\n"
                 "  [--app-name name] [--save-dir path] [--window WxH]\n"
                 "  [--frames N | --exit-at-frame N]\n"
                 "  [--tap x,y@frame]... [--key vk@frame]... [--hover x,y@frame]...\n"
                 "  [--flick x1,y1,x2,y2@frame]... [--calllua fn@frame]...\n"
                 "  [--savetag file.dat@frame]...\n"
                 "  [--load-slot file.dat@frame]... [--movie path@frame]...\n"
                 "  [--dump-layers reason@frame]...\n"
                 "  [--snapshot out.png@frame]... [--ui-dump out.tsv@frame]...\n"
                 "When launched interactively on macOS without a game path, opens a file picker.\n"
                 "Frames are positive, 1-based; exit follows snapshots at frame N.\n"
                 "Bounded runs fail if they exit before N or leave requested snapshots unfinished.\n"
                 "Tap coordinates must be finite and within signed int range.\n"
                 "Snapshots must be new files; use a unique private output directory.\n");
}

ParseArgsStatus ParseMacHostArgs(int argc, const char *const *argv,
                                 MacHostOptions &out, std::string &error_msg) {
    out = MacHostOptions{};
    error_msg.clear();

    if (const char *v = std::getenv("ARTC_FIXED_CLOCK"); v && *v == '1') {
        out.fixed_clock = true;
    }
    if (std::getenv("ARTC_NO_PRESENT") != nullptr) {
        out.no_present = true;
    }

    // Filter macOS Finder's -psn_* process serial number arguments first.
    std::vector<std::string> args;
    args.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i) {
        const char *raw = argv[i] ? argv[i] : "";
        if (std::strncmp(raw, "-psn_", 5) == 0) {
            out.launched_from_finder = true;
            continue;
        }
        args.emplace_back(raw);
    }

    auto fail = [&](const std::string &msg) {
        error_msg = msg;
        return ParseArgsStatus::kError;
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &tok = args[i];
        if (tok == "--help" || tok == "-h") {
            out.show_help = true;
            return ParseArgsStatus::kHelp;
        }
        if (tok.rfind("--", 0) != 0) {
            if (!out.game_path.empty()) {
                return fail("unexpected extra positional argument: " + tok);
            }
            out.game_path = tok;
            continue;
        }
        if (!IsKnownOptionWithValue(tok)) {
            return fail("unknown option: " + tok);
        }
        if (i + 1 >= args.size() || args[i + 1].empty() ||
            args[i + 1].rfind("--", 0) == 0) {
            return fail("missing value for " + tok);
        }
        const std::string &value = args[++i];
        if (tok == "--window") {
            const auto x = value.find('x');
            int w = 0, h = 0;
            const auto pw = x == std::string::npos
                                ? std::from_chars(value.data(), value.data() + value.size(), w)
                                : std::from_chars(value.data(), value.data() + x, w);
            const auto ph = x == std::string::npos
                                ? std::from_chars(value.data(), value.data() + value.size(), h)
                                : std::from_chars(value.data() + x + 1,
                                                  value.data() + value.size(), h);
            if (x == std::string::npos || pw.ec != std::errc() || ph.ec != std::errc() ||
                pw.ptr != value.data() + x || ph.ptr != value.data() + value.size() ||
                w < 320 || h < 180) {
                return fail("invalid --window: " + value + " (expected WxH, e.g. 1280x720)");
            }
            out.window_size = {w, h};
        } else if (tok == "--os") {
            if (value != "windows" && value != "android") {
                return fail("invalid --os: " + value);
            }
            out.os = value;
        } else if (tok == "--app-name") {
            out.app_name_arg = value;
        } else if (tok == "--missing-game-dir") {
            out.missing_game_dir = value;
        } else if (tok == "--save-dir") {
            if (!out.save_dir.empty()) {
                return fail("--save-dir may only be specified once");
            }
            out.save_dir = value;
        } else if (tok == "--frames" || tok == "--exit-at-frame") {
            if (out.exit_at_frame || !ParseFrame(value, out.exit_at_frame)) {
                return fail("specify one positive integer frame limit");
            }
        } else if (tok == "--tap") {
            float x = 0, y = 0;
            long long frame = 0;
            const auto comma = value.find(','), at = value.rfind('@');
            if (comma == std::string::npos || at == std::string::npos || comma >= at ||
                !ParseCoordinate(value.substr(0, comma), x) ||
                !ParseCoordinate(value.substr(comma + 1, at - comma - 1), y) ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --tap: " + value);
            }
            out.taps.push_back({x, y, frame});
        } else if (tok == "--key") {
            long long frame = 0;
            int key = 0;
            const auto at = value.rfind('@');
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --key: " + value);
            }
            const std::string id = value.substr(0, at);
            const auto parsed = std::from_chars(id.data(), id.data() + id.size(), key);
            if (parsed.ec != std::errc() || parsed.ptr != id.data() + id.size() || key <= 0) {
                return fail("invalid --key: " + value);
            }
            out.keys.push_back({key, frame});
        } else if (tok == "--load-slot") {
            long long frame = 0;
            const auto at = value.rfind('@');
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --load-slot: " + value);
            }
            const std::string slot = value.substr(0, at);
            if (slot.find('/') != std::string::npos || slot.find('\\') != std::string::npos) {
                return fail("--load-slot takes a save-dir-relative file: " + value);
            }
            out.loads.push_back({slot, frame});
        } else if (tok == "--dump-layers") {
            long long frame = 0;
            const auto at = value.rfind('@');
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --dump-layers: " + value);
            }
            out.layer_dumps.emplace_back(frame, value.substr(0, at));
        } else if (tok == "--movie") {
            long long frame = 0;
            const auto at = value.rfind('@');
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --movie: " + value);
            }
            out.movies.push_back({value.substr(0, at), frame});
        } else if (tok == "--snap-window") {
            const auto at = value.rfind('@');
            long long frame = 0;
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --snap-window: " + value);
            }
            out.window_snapshots.push_back({value.substr(0, at), frame});
        } else if (tok == "--savetag") {
            const auto at = value.rfind('@');
            long long frame = 0;
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --savetag: " + value);
            }
            out.saves.emplace_back(frame, value.substr(0, at));
        } else if (tok == "--calllua") {
            const auto at = value.rfind('@');
            long long frame = 0;
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --calllua: " + value);
            }
            out.calls.emplace_back(frame, value.substr(0, at));
        } else if (tok == "--hover") {
            ScriptedHover hover;
            char tail = 0;
            if (std::sscanf(value.c_str(), "%f,%f@%lld%c", &hover.x, &hover.y,
                            &hover.frame, &tail) != 3) {
                return fail("invalid --hover: " + value);
            }
            out.hovers.push_back(hover);
        } else if (tok == "--flick") {
            ScriptedFlick flick;
            char tail = 0;
            if (std::sscanf(value.c_str(), "%f,%f,%f,%f@%lld%c", &flick.x1, &flick.y1,
                            &flick.x2, &flick.y2, &flick.frame, &tail) != 5) {
                return fail("invalid --flick: " + value);
            }
            out.flicks.push_back(flick);
        } else if (tok == "--ui-dump") {
            const auto at = value.rfind('@');
            long long frame = 0;
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --ui-dump: " + value);
            }
            out.ui_dumps.emplace_back(frame, value.substr(0, at));
        } else if (tok == "--snapshot") {
            long long frame = 0;
            const auto at = value.rfind('@');
            if (at == std::string::npos || at == 0 ||
                !ParseFrame(value.substr(at + 1), frame)) {
                return fail("invalid --snapshot: " + value);
            }
            const std::string path = value.substr(0, at);
            std::error_code ec;
            const auto absolute = fs::absolute(path, ec).lexically_normal();
            if (ec) return fail("invalid snapshot path: " + path);
            const auto status = fs::symlink_status(absolute, ec);
            if (fs::exists(status) || (ec && ec != std::errc::no_such_file_or_directory)) {
                return fail("snapshot path exists or is inaccessible: " + path);
            }
            for (const auto &snapshot : out.snapshots) {
                if (snapshot.path == absolute.string()) {
                    return fail("duplicate snapshot path: " + path);
                }
            }
            out.snapshots.push_back({absolute.string(), frame});
            out.snapshot_requests.push_back(out.snapshots.back());
        }
    }

    for (const auto &tap : out.taps) {
        if (out.exit_at_frame && tap.frame > out.exit_at_frame) {
            return fail("tap is after exit frame");
        }
    }
    for (const auto &snapshot : out.snapshots) {
        if (out.exit_at_frame && snapshot.frame > out.exit_at_frame) {
            return fail("snapshot is after exit frame");
        }
    }
    return ParseArgsStatus::kOk;
}

bool WriteSnapshotFileExclusive(const std::string &path,
                                const std::vector<uint8_t> &png) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    if (!WriteAllToFd(fd, png)) {
        const int saved = errno;
        ::unlink(path.c_str());
        errno = saved;
        return false;
    }
    return true;
}

void DispatchScriptedActionsForFrame(long long frame_index,
                                     MacHostOptions &opts,
                                     EngineContext &ctx,
                                     std::vector<std::string> &pending_snapshots,
                                     std::vector<std::string> &pending_window_snapshots) {
    for (auto it = opts.taps.begin(); it != opts.taps.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted tap " + std::to_string(int(it->x)) + "," +
                              std::to_string(int(it->y)) + " @" + std::to_string(frame_index));
            ctx.lua().SetMousePoint(1, 1);
            ctx.lua().SetMousePoint(it->x, it->y);
            ctx.lua().PushKeyDown(kKeyTap);
            ctx.lua().BeginDrag(it->x, it->y);
            ctx.lua().PushKeyUp(kKeyTap);
            ctx.lua().EndDrag();
            ctx.lua().SetTouchCount(0);
            ctx.lua().ClickAt(it->x, it->y);
            it = opts.taps.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.saves.begin(); it != opts.saves.end();) {
        if (it->first == frame_index) {
            Log(kLogInfo, "mac host: savetag " + it->second + " @" + std::to_string(frame_index));
            ctx.lua().DispatchTag("save", {{"file", it->second}}, false);
            it = opts.saves.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.calls.begin(); it != opts.calls.end();) {
        if (it->first == frame_index) {
            Log(kLogInfo, "mac host: calllua " + it->second + " @" + std::to_string(frame_index));
            ctx.lua().CallEvent(it->second, {}, false);
            it = opts.calls.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.hovers.begin(); it != opts.hovers.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted hover " + std::to_string(int(it->x)) + "," +
                              std::to_string(int(it->y)) + " @" + std::to_string(frame_index));
            ctx.lua().SetMousePoint(it->x, it->y);
            it = opts.hovers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.flicks.begin(); it != opts.flicks.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted flick " + std::to_string(int(it->x1)) + "," +
                              std::to_string(int(it->y1)) + " -> " +
                              std::to_string(int(it->x2)) + "," +
                              std::to_string(int(it->y2)) + " @" + std::to_string(frame_index));
            ctx.lua().SetMousePoint(it->x1, it->y1);
            ctx.lua().PushKeyDown(kKeyTap);
            ctx.lua().BeginDrag(it->x1, it->y1);
            ctx.lua().SetMousePoint(it->x2, it->y2);
            ctx.lua().DragMove(it->x2, it->y2);
            ctx.lua().PushKeyUp(kKeyTap);
            ctx.lua().EndDrag();
            ctx.lua().SetTouchCount(0);
            it = opts.flicks.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.layer_dumps.begin(); it != opts.layer_dumps.end();) {
        if (it->first == frame_index) {
            ctx.compositor().DumpLayers(it->second.c_str());
            it = opts.layer_dumps.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.ui_dumps.begin(); it != opts.ui_dumps.end();) {
        if (it->first == frame_index) {
            const bool ok = ctx.lua().DumpUiClickables(it->second);
            Log(ok ? kLogInfo : kLogError,
                std::string("mac host: ui-dump ") + (ok ? "-> " : "failed: ") + it->second);
            it = opts.ui_dumps.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.movies.begin(); it != opts.movies.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted movie " + it->file + " @" +
                              std::to_string(frame_index));
            ctx.lua().DispatchTag("video", {{"file", it->file}, {"skip", "2"}}, false);
            it = opts.movies.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.keys.begin(); it != opts.keys.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted key " + std::to_string(it->key) + " @" +
                              std::to_string(frame_index));
            ctx.lua().PushKeyDown(it->key);
            ctx.lua().PushKeyUp(it->key);
            it = opts.keys.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.loads.begin(); it != opts.loads.end();) {
        if (it->frame == frame_index) {
            Log(kLogInfo, "mac host: scripted load-slot " + it->file + " @" +
                              std::to_string(frame_index));
            ctx.lua().DispatchTag("load", {{"file", it->file}}, false);
            it = opts.loads.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.window_snapshots.begin(); it != opts.window_snapshots.end();) {
        if (it->frame == frame_index) {
            pending_window_snapshots.push_back(it->path);
            it = opts.window_snapshots.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = opts.snapshots.begin(); it != opts.snapshots.end();) {
        if (it->frame == frame_index) {
            pending_snapshots.push_back(it->path);
            it = opts.snapshots.erase(it);
        } else {
            ++it;
        }
    }
}

std::string SanitizeAppFolderName(const std::string &app_name) {
    std::string folder = app_name;
    for (char &c : folder) {
        if (c == '/' || c == '\\' || c == ':' || c == '\0') c = '_';
    }
    while (!folder.empty() && (folder.front() == ' ' || folder.front() == '.'))
        folder.erase(folder.begin());
    while (!folder.empty() && (folder.back() == ' ' || folder.back() == '.'))
        folder.pop_back();
    if (folder.empty() || folder == "." || folder == "..") return "Artemis";
    return folder;
}

std::string ResolveScreenshotDir(const std::string &app_name,
                                 const char *env_override,
                                 const char *home_dir) {
    const char *override_val =
        env_override ? env_override : std::getenv("ARTC_SCREENSHOT_DIR");
    if (override_val && *override_val) {
        return std::string(override_val);
    }
    const char *home = home_dir ? home_dir : std::getenv("HOME");
    const std::string base = (home && *home) ? std::string(home) : std::string("/tmp");
    return base + "/Library/Application Support/" + SanitizeAppFolderName(app_name) +
           "/Screenshots";
}

std::string ResolveInitialAppName(const MacHostOptions &opts,
                                  const char *app_name_env) {
    if (!opts.app_name_arg.empty()) {
        return opts.app_name_arg;
    }
    const char *env_val =
        app_name_env ? app_name_env : std::getenv("ARTC_APP_NAME");
    if (env_val && *env_val) {
        return std::string(env_val);
    }
    return "Artemis";
}

std::string ResolveGameDirPrefPath(const std::string &app_name,
                                   const char *env_override,
                                   const char *home_dir) {
    const char *override_val =
        env_override ? env_override : std::getenv("ARTC_GAME_DIR_PREF_PATH");
    if (override_val && *override_val) {
        return std::string(override_val);
    }
    const char *home = home_dir ? home_dir : std::getenv("HOME");
    const std::string base = (home && *home) ? std::string(home) : std::string("/tmp");
    return base + "/Library/Application Support/" + SanitizeAppFolderName(app_name) +
           "/game_dir.txt";
}

bool ReadPersistedGameDir(const std::string &pref_path,
                          std::string &game_path_out) {
    game_path_out.clear();
    if (pref_path.empty()) return false;
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(pref_path), ec) || ec) return false;
    const auto sz = fs::file_size(fs::path(pref_path), ec);
    if (ec || sz == 0 || sz > 65536) return false;

    std::ifstream in(pref_path, std::ios::binary);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line.find('\0') != std::string::npos) return false;
    game_path_out = std::move(line);
    return true;
}

bool WritePersistedGameDirAtomic(const std::string &pref_path,
                                 const std::string &game_path) {
    if (pref_path.empty() || game_path.empty()) return false;
    if (game_path.find('\n') != std::string::npos ||
        game_path.find('\r') != std::string::npos ||
        game_path.find('\0') != std::string::npos) {
        return false;
    }

    const fs::path target(pref_path);
    const fs::path parent = target.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) return false;
    }

    static std::atomic<uint64_t> serial{0};
    const std::string tmp =
        pref_path + ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
        "." + std::to_string(++serial);

    const int fd = ::open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) return false;

    const std::string payload = game_path + "\n";
    size_t done = 0;
    while (done < payload.size()) {
        const ssize_t n =
            ::write(fd, payload.data() + done, payload.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }

    bool ok = (done == payload.size()) && (::fsync(fd) == 0);
    if (::close(fd) != 0) ok = false;
    if (ok) ok = (std::rename(tmp.c_str(), pref_path.c_str()) == 0);
    if (!ok) ::unlink(tmp.c_str());
    return ok;
}

GameLaunchResult ResolveAndOpenGamePath(const MacHostOptions &opts,
                                        bool interactive,
                                        const std::string &pref_path,
                                        const GameLaunchCallbacks &callbacks) {
    GameLaunchResult result;
    if (!callbacks.try_open) {
        result.status = GameLaunchStatus::kError;
        result.error_message = "internal error: missing try_open callback";
        return result;
    }

    std::string candidate = opts.game_path;
    bool needs_persist = false;

    // 1. Missing game directory delegated by .app launcher: consult game_dir.txt
    //    first so relocated games launch silently without re-prompting.
    if (candidate.empty() && !opts.missing_game_dir.empty()) {
        std::string persisted;
        if (ReadPersistedGameDir(pref_path, persisted)) {
            std::error_code ec;
            const bool exists = fs::exists(fs::path(persisted), ec) && !ec;
            if (exists && callbacks.try_open(persisted)) {
                Log(kLogInfo, "mac host: using persisted relocated game dir: " + persisted);
                result.status = GameLaunchStatus::kOpened;
                result.opened_path = persisted;
                result.used_persisted_dir = true;
                return result;
            }
            Log(kLogWarn,
                "mac host: persisted game dir is invalid or failed to open (" +
                    persisted + "); falling back to relocation prompt");
        }

        needs_persist = true;
        if (!interactive) {
            result.status = GameLaunchStatus::kError;
            result.error_message = "game directory not found: " + opts.missing_game_dir;
            return result;
        }
        if (!callbacks.confirm_missing_dir ||
            !callbacks.confirm_missing_dir(opts.missing_game_dir)) {
            result.status = GameLaunchStatus::kError;
            return result;
        }
        if (!callbacks.prompt_game_path ||
            !callbacks.prompt_game_path(
                candidate,
                "请选择新的游戏目录（包含 .pfs 或 system.ini）或主 .pfs 文件：")) {
            result.status = GameLaunchStatus::kCanceled;
            return result;
        }
    }

    // 2. Finder / interactive no-arg launch opens a native file picker.
    if (candidate.empty()) {
        if (!interactive) {
            result.status = GameLaunchStatus::kUsageError;
            return result;
        }
        if (!callbacks.prompt_game_path ||
            !callbacks.prompt_game_path(
                candidate,
                "请选择包含 .pfs 封包或 system.ini 的游戏目录，或直接选择主 .pfs 文件。")) {
            result.status = GameLaunchStatus::kCanceled;
            return result;
        }
    }

    // 3. Open loop with interactive retry on failure.
    for (;;) {
        if (callbacks.try_open(candidate)) {
            result.status = GameLaunchStatus::kOpened;
            result.opened_path = candidate;
            if (needs_persist && !pref_path.empty()) {
                if (WritePersistedGameDirAtomic(pref_path, candidate)) {
                    result.persisted_new_dir = true;
                    Log(kLogInfo, "mac host: persisted relocated game dir -> " + pref_path);
                } else {
                    Log(kLogWarn, "mac host: failed to persist relocated game dir to " + pref_path);
                }
            }
            return result;
        }
        if (!interactive) {
            result.status = GameLaunchStatus::kError;
            return result;
        }
        if (!callbacks.confirm_open_failed ||
            !callbacks.confirm_open_failed(candidate) ||
            !callbacks.prompt_game_path ||
            !callbacks.prompt_game_path(
                candidate,
                "请重新选择包含 .pfs 封包或 system.ini 的游戏目录，或直接选择主 .pfs 文件。")) {
            result.status = GameLaunchStatus::kError;
            return result;
        }
    }
}

bool SaveTimestampedScreenshot(const std::string &dir,
                               const std::string &prefix,
                               const std::vector<uint8_t> &png,
                               std::string &saved_path_out) {
    saved_path_out.clear();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return false;

    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()) %
                    1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
    localtime_r(&tt, &tm_local);

    char stamp[64];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d",
                  tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                  tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec,
                  static_cast<int>(ms.count() < 0 ? 0 : ms.count()));

    const fs::path base_dir(dir);
    for (int seq = 0; seq < 1000; ++seq) {
        char suffix[16]{};
        if (seq > 0) std::snprintf(suffix, sizeof(suffix), "-%02d", seq);
        const fs::path cand = base_dir / (prefix + "-" + stamp + suffix + ".png");
        const int fd = ::open(cand.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return false;
        }
        if (!WriteAllToFd(fd, png)) {
            ::unlink(cand.c_str());
            return false;
        }
        saved_path_out = cand.string();
        return true;
    }
    return false;
}

void VSyncFramePacer::Reset() {
    initialized_ = false;
    last_ts_ = 0.0;
    accum_ = 0.0;
}

bool VSyncFramePacer::ShouldStep(double timestamp_sec) {
    if (!initialized_) {
        initialized_ = true;
        last_ts_ = timestamp_sec;
        accum_ = 0.0;
        return true;
    }
    const double dt = timestamp_sec - last_ts_;
    last_ts_ = timestamp_sec;
    if (dt <= 0.0 || dt > 0.25) {
        accum_ = 0.0;
        return true;
    }
    // 60Hz (59.94Hz / 60Hz with jitter) or slower/hitched intervals: step 1:1
    // with zero debt carry-over to avoid spiral-of-death.
    if (dt >= 0.0145) {
        accum_ = 0.0;
        return true;
    }
    // High-refresh displays (72/75/80/90/100/120/144/240Hz): accumulate
    // intervals and step smoothly at 60fps while preserving fractional carry.
    accum_ += dt;
    constexpr double kStepThreshold = kTargetStepSec - 0.0012;
    if (accum_ >= kStepThreshold) {
        accum_ = std::max(0.0, accum_ - kTargetStepSec);
        if (accum_ >= kTargetStepSec) accum_ = 0.0;
        return true;
    }
    return false;
}

constexpr std::array<int, GamepadKeyReducer::kSlotCount> GamepadKeyReducer::kSlotKeys;

bool GamepadKeyReducer::UpdateAxisHysteresis(float value, bool prev,
                                             float press_thresh,
                                             float release_thresh) {
    if (prev) return value > release_thresh;
    return value >= press_thresh;
}

void GamepadKeyReducer::Apply(const GamepadSnapshot &snap, const EmitFn &emit) {
    stick_left_ = UpdateAxisHysteresis(-snap.stick_x, stick_left_,
                                       kStickPressThreshold, kStickReleaseThreshold);
    stick_right_ = UpdateAxisHysteresis(snap.stick_x, stick_right_,
                                        kStickPressThreshold, kStickReleaseThreshold);
    stick_up_ = UpdateAxisHysteresis(snap.stick_y, stick_up_,
                                     kStickPressThreshold, kStickReleaseThreshold);
    stick_down_ = UpdateAxisHysteresis(-snap.stick_y, stick_down_,
                                       kStickPressThreshold, kStickReleaseThreshold);
    l2_held_ = UpdateAxisHysteresis(snap.left_trigger, l2_held_,
                                    kTriggerPressThreshold, kTriggerReleaseThreshold);
    r2_held_ = UpdateAxisHysteresis(snap.right_trigger, r2_held_,
                                    kTriggerPressThreshold, kTriggerReleaseThreshold);

    std::array<bool, kSlotCount> desired{};
    desired[kSlotReturn] = snap.button_a;
    desired[kSlotRightClick] = snap.button_b;
    desired[kSlotAuto] = snap.button_x;
    desired[kSlotSpace] = snap.button_y;
    desired[kSlotEscape] = snap.button_menu;
    desired[kSlotControl] = snap.right_shoulder || r2_held_;
    desired[kSlotWheelUp] = snap.left_shoulder;
    desired[kSlotWheelDown] = l2_held_;
    desired[kSlotLeft] = snap.dpad_left || stick_left_;
    desired[kSlotUp] = snap.dpad_up || stick_up_;
    desired[kSlotRight] = snap.dpad_right || stick_right_;
    desired[kSlotDown] = snap.dpad_down || stick_down_;

    for (size_t i = 0; i < kSlotCount; ++i) {
        if (desired[i] != held_[i]) {
            held_[i] = desired[i];
            if (emit) emit(kSlotKeys[i], desired[i]);
        }
    }
}

void GamepadKeyReducer::ReleaseAll(const EmitFn &emit) {
    for (size_t i = 0; i < kSlotCount; ++i) {
        if (held_[i]) {
            held_[i] = false;
            if (emit) emit(kSlotKeys[i], false);
        }
    }
    stick_left_ = stick_right_ = stick_up_ = stick_down_ = false;
    l2_held_ = r2_held_ = false;
}

bool GamepadKeyReducer::AnyKeyHeld() const {
    for (bool v : held_) {
        if (v) return true;
    }
    return false;
}

} // namespace host
} // namespace artc
