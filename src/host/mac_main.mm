// mac_main.mm — native macOS host for the compat engine.
//
// Opens a Cocoa window with a legacy (OpenGL 2.1) context, boots the pack
// chain exactly like the Android host (packs -> system.ini -> Lua ->
// system/first.iet -> native .asb runner) and drives the per-frame loop on an
// NSTimer. Mouse/keyboard events feed the same normalized input model as the
// Android JNI host, so the button/lyevent flow behaves identically.
//
//   artemis-mac <game-dir|pack.pfs> [--os windows|android]
//
// The compositor is compiled with ARTC_HAS_GLES for this target; the GLES2
// calls are mapped onto desktop GL by render/gles2_headers.h and the GLSL ES
// sources are adapted by render/shader_compat.h.

#define GL_SILENCE_DEPRECATION 1
#import <Cocoa/Cocoa.h>

#include "config/ini.h"
#include "core/engine_context.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include "render/compositor.h"
#include "render/gles2_headers.h"
#include "script/asb_parser.h"
#include "script/dialog_request.h"
#include "script/iet_interpreter.h"
#include "script/lua_engine.h"
#include "util/snapshot_image.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <memory>
#include <limits>
#include <chrono>
#include <mutex>
#include <numeric>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

using namespace artc;

// [ime] host text input: installed once per session by Engine::Boot; the
// implementation lives after the host helpers because it needs the Engine
// metrics (stage size, view size) and the window.
void InstallMacTextInput(artc::LuaEngine &lua);

// HTTP transport shared by [httpget]/[httppost]: the session carries the
// redirect policy delegate (the original never follows a GET redirect and
// follows exactly one POST hop).
NSURLSession *HttpSession(void);
void HttpForgetTask(NSURLSessionTask *task);

namespace {

namespace fs = std::filesystem;

constexpr int kKeyTap = 1;
// Mouse wheel / trackpad scroll was not delivered at all before, so the wheel
// did nothing. The framework's own wheel id (the game filters key 137 out of
// "advance the text") is not bound to an action by this title's script, but
// PgUp/PgDn are — the backlog opens on PgUp — so the wheel drives those.
// The engine is a library, so the host must not hardcode a title: the name is
// taken from --app-name, else ARTC_APP_NAME, else system.ini TITLE, else the
// game directory's basename, else "Artemis". [caption] overrides the window
// title at runtime.
std::string g_app_name = "Artemis";
static NSString *AppNameString() {
    return [NSString stringWithUTF8String:g_app_name.c_str()] ?: @"Artemis";
}

// Set by the [caption] tag; the original titles the window with the game name
// and version.
NSWindow *g_main_window = nil;
bool g_cursor_hidden = false;
constexpr int kKeyWheelUp = 136;    // Artemis HUP (mouse wheel up)
constexpr int kKeyWheelDown = 137;  // Artemis HDW (mouse wheel down)

// Dev-only scripted taps: `artemis-mac <game> --tap x,y@frame ...` injects a
// stage-space click at the given 60 fps frame, mirroring `artc drive --tap`
// so save/load flows can be reproduced locally without a device.
struct ScriptedTap {
    float x = 0, y = 0;
    long long frame = 0;
};
std::vector<ScriptedTap> g_scripted_taps;
// Dev-only scripted keys: `--key VK@frame` presses and releases one Artemis
// key id at the given frame, so the save/load and quit flows can be replayed
// without a physical keyboard.
struct ScriptedKey {
    int key = 0;
    long long frame = 0;
};
std::vector<ScriptedKey> g_scripted_keys;
// Dev-only save tag: `--savetag file.dat@frame` dispatches the engine [save]
// tag directly, bypassing the UI (the framework's onSave=store is registered
// at boot). Used to audit save/reload independently of menu availability.
std::vector<std::pair<long long, std::string>> g_scripted_saves;
// Dev-only Lua call: `--calllua fn@frame` invokes a global Lua function with no
// arguments (framework entry points such as adv_save/mwdock_show) so UI screens
// that need a hover/flick gesture can be reached by the audit driver.
std::vector<std::pair<long long, std::string>> g_scripted_calls;
// Dev-only hover: `--hover x,y@frame` moves the pointer without pressing, so
// rollover-only UI (the message-window menu dock) can be opened in a script.
struct ScriptedHover {
    float x = 0, y = 0;
    long long frame = 0;
};
std::vector<ScriptedHover> g_scripted_hovers;
// Dev-only scripted flick: `--flick x1,y1,x2,y2@frame` presses at the first
// point, moves to the second and releases two frames later — the framework's
// left/up flick gestures (adv_lflick/adv_upflick) need a drag, not a click.
struct ScriptedFlick {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    long long frame = 0;
};
std::vector<ScriptedFlick> g_scripted_flicks;
// Dev-only scripted slot load: `--load-slot file.dat@frame` dispatches the
// game's own [load] tag at that frame, so checkpoint restore can be replayed
// without walking the save UI.
struct ScriptedLoad {
    std::string file;
    long long frame = 0;
};
std::vector<ScriptedLoad> g_scripted_loads;
// Dev-only movie playback: `--movie movie/xxx.dat@frame` plays a full-screen
// video through the normal video tag so the decoder path can be exercised
// without a scenario trigger.
struct ScriptedMovie {
    std::string file;
    long long frame = 0;
};
std::vector<ScriptedMovie> g_scripted_movies;
// Dev-only layer dump: `--dump-layers@frame` prints the compositor layer table
// (geometry/visibility/source) so a rendering defect can be diagnosed without
// a debugger.
std::vector<std::pair<long long, std::string>> g_layer_dumps;
// Dev-only UI audit: `--ui-dump out.tsv@frame` writes every enabled visible
// click registration (rect + would-be hit layer) at that frame. The Python
// sweep driver uses it to enumerate buttons without hard-coding ids.
std::vector<std::pair<long long, std::string>> g_ui_dumps;
std::pair<int, int> g_window_size{0, 0};  // --window WxH
long long g_frame_index = 0;
// Dev-only deterministic clock (ARTC_FIXED_CLOCK=1): game time follows the tick
// counter instead of the wall clock, so two runs of the same scripted session
// land on the same visual state at the same frame. Without it a headless A/B
// comparison is dominated by wall-clock noise (two runs of the *same* binary
// already differ by millions of pixels at a given frame).
bool g_fixed_clock = [] {
    const char *v = std::getenv("ARTC_FIXED_CLOCK");
    return v && *v == '1';
}();
// Dev-only frame snapshot: --snapshot <out.png>@<frame> writes the composited
// stage at that frame (full resolution ground truth for local repro).
struct ScriptedSnapshot {
    std::string path;
    long long frame = 0;
};
std::vector<ScriptedSnapshot> g_snapshot_list;
// Dev-only captures of the WINDOW framebuffer (what the display shows), so the
// final blit can be verified headlessly (--snap-window out.png@frame).
std::vector<ScriptedSnapshot> g_window_snapshots;
std::vector<ScriptedSnapshot> g_snapshot_requests;
long long g_exit_at_frame = 0;  // zero retains the interactive host contract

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

// Snapshot files are diagnostic artifacts, not saves. Never truncate an older
// capture (including when another process wins a race after argument parsing).
bool WriteSnapshot(const std::string &path, const std::vector<uint8_t> &png) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < png.size()) {
        const ssize_t n = ::write(fd, png.data() + offset, png.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { const int saved = errno; ::close(fd); errno = saved; return false; }
        offset += static_cast<size_t>(n);
    }
    return ::close(fd) == 0;
}

// Set while a native [dialog] input box is up so the frame timer does not
// re-enter the engine from inside the nested modal run loop.
BOOL g_dialog_open = NO;


struct Engine {
    struct RawInput {
        bool is_key = false;
        bool is_move = false;
        int key = 0;
        bool down = false;
        float x = 0, y = 0; // view point coordinates (top-left origin)
    };

    std::unique_ptr<artc::EngineContext> ctx;
    int stage_w = 1280, stage_h = 720;
    bool booted = false;
    uint64_t drawn_rev = ~0ull;   // redraw gate: last presented layer revision
    bool presented = false;        // this tick actually drew + flushed
    int last_fb_w = 0, last_fb_h = 0;  // drawable size the gate last saw
    bool exit_requested = false;
    int exit_code = 0;
    std::vector<std::string> pending_snapshots;
    std::vector<std::string> pending_window_snapshots;
    std::set<std::string> completed_snapshots;
    long long completed_frame = 0;
    bool acceptance_reported = false;

    void FinishAcceptance() {
        if (!g_exit_at_frame || acceptance_reported) return;
        acceptance_reported = true;
        size_t unfinished = 0;
        for (const auto &request : g_snapshot_requests) {
            if (completed_snapshots.count(request.path)) continue;
            ++unfinished;
            Log(kLogError, "mac host: unfinished snapshot " + request.path + " @" +
                           std::to_string(request.frame));
        }
        if (completed_frame < g_exit_at_frame || unfinished) exit_code = 1;
        Log(exit_code ? kLogError : kLogInfo,
            "mac host: acceptance completed_frame=" + std::to_string(completed_frame) +
            " target_frame=" + std::to_string(g_exit_at_frame) +
            " unfinished_snapshots=" + std::to_string(unfinished) +
            " exit_code=" + std::to_string(exit_code));
    }

    // view metrics: points for input mapping, backing pixels for glViewport
    float pt_w = 1280, pt_h = 720;
    float fb_w = 1280, fb_h = 720;

    std::mutex mutex;
    std::deque<RawInput> events;

    bool Open(const std::string &game_path, const std::string &os,
              const std::string &save_dir) {
        ctx = std::make_unique<artc::EngineContext>();
        if (!ctx->Open(game_path, os, {}, save_dir)) {
            ctx.reset();
            return false;
        }
        stage_w = ctx->stageW();
        stage_h = ctx->stageH();
        artc::Log(kLogInfo, "mac host: stage=" + std::to_string(stage_w) + "x" +
                                std::to_string(stage_h));
        return true;
    }

    bool Boot() {
        if (!ctx || !ctx->Start()) return false;

        // Native [dialog] host box: message-only alert, yes/no confirm, or
        // text input depending on the tag attributes set by the framework.
        ctx->lua().SetCaptionHandler([](const std::string &text) {
            artc::Log(artc::kLogInfo, std::string("mac host: caption -> ") + text +
                                          (g_main_window ? " (window ok)" : " (no window!)"));
            @autoreleasepool {
                if (!g_main_window) return;
                NSString *title = [NSString stringWithUTF8String:text.c_str()];
                [g_main_window setTitle:title ?: AppNameString()];
            }
        });
        // [var system=fullscreen|minimize] — report the real window state so
        // func.lua's fullscreen_on/off only toggles when it actually differs.
        ctx->lua().SetWindowStateHandler([](const std::string &what) -> std::string {
            if (!g_main_window) return "0";
            bool on = false;
            if (what == "fullscreen")
                on = ([g_main_window styleMask] & NSWindowStyleMaskFullScreen) != 0;
            else if (what == "minimize")
                on = [g_main_window isMiniaturized];
            return on ? "1" : "0";
        });
        ctx->lua().SetCursorHandler([](bool hidden) {
            if (hidden == g_cursor_hidden) return;
            g_cursor_hidden = hidden;
            if (hidden) [NSCursor hide];
            else [NSCursor unhide];
        });
        // [httpget]/[httppost] — the engine parks the script until the request
        // finishes; the host performs it with NSURLSession. The original speaks
        // plain HTTP without TLS, has no timeout, never follows a redirect on
        // GET (one hop on POST) and sends form bytes unencoded; NSURLSession is
        // a superset, so the redirect/timeout differences are documented rather
        // than emulated. Cancellation releases the in-flight task.
        static NSMutableDictionary *g_http_tasks = nil;
        if (!g_http_tasks) g_http_tasks = [[NSMutableDictionary alloc] init];
        ctx->lua().SetHttpHandler([](uint64_t id, const artc::LuaEngine::HttpRequest &req,
                                     std::function<void(artc::LuaEngine::HttpResult)> done) {
            @autoreleasepool {
                NSString *url_text = [NSString stringWithUTF8String:req.url.c_str()];
                NSURL *url = url_text ? [NSURL URLWithString:url_text] : nil;
                auto fail = [&done](int code, const std::string &message) {
                    artc::LuaEngine::HttpResult r;
                    r.code = code;
                    r.data = message;
                    done(r);
                };
                NSString *scheme = [[url scheme] lowercaseString];
                if (!url || !url.host.length ||
                    !([scheme isEqualToString:@"http"] ||
                      [scheme isEqualToString:@"https"])) {
                    artc::Log(artc::kLogWarn, "mac host: http refused non-http(s) url");
                    fail(-1, "ドメインが見つからないか、不正なURLです (0,0)");
                    return;
                }
                NSMutableURLRequest *rq = [NSMutableURLRequest requestWithURL:url];
                rq.HTTPMethod = req.post ? @"POST" : @"GET";
                // The original has no timeout (sock+0x34 is only cleared).
                rq.timeoutInterval = 86400.0 * 7.0;
                for (const auto &h : req.headers) {
                    NSString *hk = [NSString stringWithUTF8String:h.first.c_str()];
                    NSString *hv = [NSString stringWithUTF8String:h.second.c_str()];
                    if (hk && hv) [rq setValue:hv forHTTPHeaderField:hk];
                }
                if (req.post) {
                    // Original bytes: key=value joined by '&', no URL encoding.
                    NSMutableData *body = [NSMutableData data];
                    if (req.files.empty()) {
                        for (const auto &f : req.fields) {
                            if (body.length)
                                [body appendData:[@"&" dataUsingEncoding:NSUTF8StringEncoding]];
                            [body appendData:[NSData dataWithBytes:f.first.data()
                                                             length:f.first.size()]];
                            [body appendData:[@"=" dataUsingEncoding:NSUTF8StringEncoding]];
                            [body appendData:[NSData dataWithBytes:f.second.data()
                                                             length:f.second.size()]];
                        }
                        rq.HTTPBody = body;
                        [rq setValue:@"application/x-www-form-urlencoded"
                            forHTTPHeaderField:@"Content-Type"];
                    } else {
                        NSString *boundary = [NSString stringWithFormat:@"--%u", arc4random()];
                        for (const auto &f : req.files) {
                            NSString *path = [NSString stringWithUTF8String:f.second.c_str()];
                            NSData *file = path ? [NSData dataWithContentsOfFile:path] : nil;
                            if (!file) {
                                // The original reports the missing file and
                                // keeps building/sending the request.
                                artc::Log(artc::kLogError,
                                          "mac host: http file not found: " + f.second);
                                continue;
                            }
                            NSString *name = [path lastPathComponent];
                            [body appendData:[[NSString stringWithFormat:
                                @"--%@\r\nContent-Disposition: form-data; name=\"%@\"; filename=\"%@\"\r\n"
                                 "Content-Type: application/octet-stream\r\n\r\n",
                                boundary, [NSString stringWithUTF8String:f.first.c_str()], name]
                                dataUsingEncoding:NSUTF8StringEncoding]];
                            [body appendData:file];
                            [body appendData:[@"\r\n" dataUsingEncoding:NSUTF8StringEncoding]];
                        }
                        [body appendData:[[NSString stringWithFormat:@"--%@--\r\n", boundary]
                            dataUsingEncoding:NSUTF8StringEncoding]];
                        rq.HTTPBody = body;
                        [rq setValue:[NSString stringWithFormat:
                                          @"multipart/form-data; boundary=%@", boundary]
                            forHTTPHeaderField:@"Content-Type"];
                    }
                }
                __block NSURLSessionDataTask *task_ref = nil;
                NSURLSessionDataTask *task = [HttpSession()
                    dataTaskWithRequest:rq
                      completionHandler:^(NSData *data, NSURLResponse *resp, NSError *error) {
                          artc::LuaEngine::HttpResult out;
                          HttpForgetTask(task_ref);
                          @synchronized(g_http_tasks) {
                              [g_http_tasks removeObjectForKey:@(id)];
                          }
                          if (error || !resp) {
                              const bool lookup =
                                  error && [error.domain isEqualToString:NSURLErrorDomain] &&
                                  (error.code == NSURLErrorCannotFindHost ||
                                   error.code == NSURLErrorDNSLookupFailed ||
                                   error.code == NSURLErrorBadURL ||
                                   error.code == NSURLErrorUnsupportedURL);
                              out.code = lookup ? -1 : -2;
                              out.data = lookup
                                  ? "ドメインが見つからないか、不正なURLです (0,0)"
                                  : "サーバとの通信に失敗しました (0,0)";
                          } else if (![resp isKindOfClass:[NSHTTPURLResponse class]]) {
                              out.code = -3;
                              out.data = "サーバとの通信に失敗しました (0,0)";
                          } else {
                              out.code = (int)[(NSHTTPURLResponse *)resp statusCode];
                              if (data && data.length)
                                  out.data.assign((const char *)data.bytes, (size_t)data.length);
                          }
                          done(out);
                      }];
                task_ref = task;
                @synchronized(g_http_tasks) { g_http_tasks[@(id)] = task; }
                [task resume];
            }
        });
        ctx->lua().SetHttpCancelHandler([](uint64_t id) {
            NSURLSessionDataTask *task = nil;
            @synchronized(g_http_tasks) {
                task = [g_http_tasks objectForKey:@(id)];
                [g_http_tasks removeObjectForKey:@(id)];
            }
            if (task) {
                HttpForgetTask(task);
                [task cancel];
            }
        });
        // [callnative] — bridge iarsys64.dll desktop window-size/position
        // queries (system/image/boot.lua) onto NSWindow so Config window-size
        // presets resize the macOS window. Headless acceptance/benchmark runs
        // keep their fixed geometry.
        ctx->lua().SetNativeCallHandler([](const std::string &module,
                                           const std::string &method,
                                           const std::string &param) -> std::string {
            std::string mod = module;
            for (char &c : mod) c = (char)std::tolower((unsigned char)c);
            if (mod.find("iarsys") == std::string::npos) return "";
            if (method == "GetDllVersion") return "Ver.22.2.1623";
            if (method == "GetExecName") return "";
            auto visible_frame = []() -> NSRect {
                NSScreen *screen = (g_main_window && g_main_window.screen)
                                       ? g_main_window.screen
                                       : [NSScreen mainScreen];
                return screen ? [screen visibleFrame] : NSMakeRect(0, 0, 1280, 720);
            };
            auto primary_height = []() -> CGFloat {
                NSArray<NSScreen *> *screens = [NSScreen screens];
                if (screens && [screens count] > 0) return [screens objectAtIndex:0].frame.size.height;
                NSScreen *main = [NSScreen mainScreen];
                return main ? main.frame.size.height : 720.0;
            };
            if (method == "GetDesktopSize") {
                const NSRect vis = visible_frame();
                return "0,0," + std::to_string((int)std::lround(vis.size.width)) + "," +
                       std::to_string((int)std::lround(vis.size.height));
            }
            if (method == "GetWindowPosition") {
                if (!g_main_window) return "";
                const NSRect c = [g_main_window contentRectForFrameRect:[g_main_window frame]];
                const CGFloat sh = primary_height();
                const int left = (int)std::lround(c.origin.x);
                const int top = (int)std::lround(sh - (c.origin.y + c.size.height));
                const int w = (int)std::lround(c.size.width);
                const int h = (int)std::lround(c.size.height);
                return std::to_string(left) + "," + std::to_string(top) + "," +
                       std::to_string(w) + "," + std::to_string(h);
            }
            static const bool no_present = std::getenv("ARTC_NO_PRESENT") != nullptr;
            if (method == "SetWindowSize" || method == "SetWindowPosition") {
                if (!g_main_window || g_exit_at_frame > 0 || no_present) return "1";
                if (([g_main_window styleMask] & NSWindowStyleMaskFullScreen) != 0) return "1";
                const NSRect vis = visible_frame();
                int x = 0, y = 0, w = 0, h = 0;
                bool has_pos = false;
                if (method == "SetWindowSize") {
                    if (std::sscanf(param.c_str(), "%d%*1[xX]%d", &w, &h) != 2) return "";
                } else {
                    if (std::sscanf(param.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h) != 4) return "";
                    has_pos = true;
                }
                const int max_w = std::max(320, (int)std::lround(vis.size.width));
                const int max_h = std::max(180, (int)std::lround(vis.size.height));
                w = std::clamp(w, 320, max_w);
                h = std::clamp(h, 180, max_h);
                const NSRect cur_frame = [g_main_window frame];
                const NSRect cur_content = [g_main_window contentRectForFrameRect:cur_frame];
                NSRect target_content;
                if (has_pos) {
                    const CGFloat sh = primary_height();
                    target_content = NSMakeRect(x, sh - (y + h), w, h);
                } else {
                    // Keep the window's top-left corner anchored while resizing.
                    const CGFloat top_edge = cur_content.origin.y + cur_content.size.height;
                    target_content = NSMakeRect(cur_content.origin.x, top_edge - h, w, h);
                }
                NSRect frame = [g_main_window frameRectForContentRect:target_content];
                if (frame.origin.x < vis.origin.x) frame.origin.x = vis.origin.x;
                if (frame.origin.x + frame.size.width > vis.origin.x + vis.size.width)
                    frame.origin.x = std::max(vis.origin.x, vis.origin.x + vis.size.width - frame.size.width);
                if (frame.origin.y < vis.origin.y) frame.origin.y = vis.origin.y;
                if (frame.origin.y + frame.size.height > vis.origin.y + vis.size.height)
                    frame.origin.y = std::max(vis.origin.y, vis.origin.y + vis.size.height - frame.size.height);
                [g_main_window setFrame:frame display:YES];
                return "1";
            }
            return "";
        });
        // [exec command=fullscreen|minimize] — window commands. The original
        // toggles fullscreen and minimizes/restores the window; on macOS those
        // are NSWindow operations on the main thread.
        ctx->lua().SetWindowCommandHandler([](const std::string &cmd) {
            artc::Log(artc::kLogInfo, std::string("mac host: window command -> ") + cmd);
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!g_main_window) return;
                if (cmd == "fullscreen") {
                    [g_main_window toggleFullScreen:nil];
                } else if (cmd == "minimize") {
                    if ([g_main_window isMiniaturized]) [g_main_window deminiaturize:nil];
                    else [g_main_window miniaturize:nil];
                }
            });
        });
        // [openbrowser] — the original hands the URL to the Windows shell. The
        // framework only produces http(s) links (auth page, tweet button,
        // configured link button), so anything else is refused rather than
        // handed to the system opener.
        ctx->lua().SetBrowserHandler([](const std::string &url) {
            artc::Log(artc::kLogInfo, std::string("mac host: openbrowser -> ") + url);
            @autoreleasepool {
                NSString *s = [NSString stringWithUTF8String:url.c_str()];
                NSURL *u = s ? [NSURL URLWithString:s] : nil;
                NSString *scheme = [[u scheme] lowercaseString];
                if (!u || !([scheme isEqualToString:@"http"] ||
                            [scheme isEqualToString:@"https"])) {
                    artc::Log(artc::kLogWarn,
                              "mac host: openbrowser refused non-http(s) url");
                    return;
                }
                [[NSWorkspace sharedWorkspace] openURL:u];
            }
        });
        ctx->lua().SetDialogHandler([](artc::DialogRequest &req) -> bool {
            g_dialog_open = YES;
            bool accepted = false;
            @autoreleasepool {
                NSAlert *alert = [[NSAlert alloc] init];
#if !__has_feature(objc_arc)
                [alert autorelease];
#endif
                NSString *title = [NSString
                    stringWithUTF8String:req.title.empty() ? "Notice" : req.title.c_str()];
                alert.messageText = title ?: @"Notice";
                if (!req.message.empty()) {
                    NSString *info = [NSString stringWithUTF8String:req.message.c_str()];
                    alert.informativeText = info ?: @"";
                }
                if (req.has_input) {
                    [alert addButtonWithTitle:@"OK"];
                    [alert addButtonWithTitle:@"Cancel"];
                    NSTextField *field = [[NSTextField alloc]
                        initWithFrame:NSMakeRect(0, 0, 280, 24)];
#if !__has_feature(objc_arc)
                    [field autorelease];
#endif
                    [alert setAccessoryView:field];
                    [alert.window setInitialFirstResponder:field];
                    const NSModalResponse r = [alert runModal];
                    if (r == NSAlertFirstButtonReturn) {
                        accepted = true;
                        std::string s = field.stringValue ? [field.stringValue UTF8String] : "";
                        if (req.textfieldsize > 0 && s.size() > (size_t)req.textfieldsize)
                            s.resize(req.textfieldsize);
                        req.text = s;
                    }
                } else if (req.has_result) {
                    [alert addButtonWithTitle:@"OK"];
                    [alert addButtonWithTitle:@"Cancel"];
                    accepted = ([alert runModal] == NSAlertFirstButtonReturn);
                } else {
                    [alert addButtonWithTitle:@"OK"];
                    [alert runModal];
                    accepted = true;  // message-only: dismissed
                }
            }
            req.accepted = accepted;
            g_dialog_open = NO;
            return accepted;
        });
        InstallMacTextInput(ctx->lua());
        if (!ctx->BootFramework()) return false;
        booted = true;
        return true;
    }

    void Enqueue(const RawInput &ev) {
        std::lock_guard<std::mutex> lk(mutex);
        events.push_back(ev);
        if (events.size() > 512) events.pop_front();
    }

    void Pointer(float x, float y, bool move, bool down) {
        RawInput ev;
        ev.x = x;
        ev.y = y;
        ev.is_move = move;
        ev.down = down;
        ev.key = kKeyTap;
        Enqueue(ev);
    }

    void Key(int key, bool down) {
        RawInput ev;
        ev.is_key = true;
        ev.key = key;
        ev.down = down;
        Enqueue(ev);
    }

    void MapPoint(float px, float py, float *sx, float *sy) const {
        const float s = std::min(pt_w / stage_w, pt_h / stage_h);
        const float vw = stage_w * s, vh = stage_h * s;
        const float vx = (pt_w - vw) * 0.5f, vy = (pt_h - vh) * 0.5f;
        *sx = (px - vx) / vw * stage_w;
        *sy = (py - vy) / vh * stage_h;
    }

    void DrainInput() {
        std::deque<RawInput> batch;
        {
            std::lock_guard<std::mutex> lk(mutex);
            batch.swap(events);
        }
        if (!ctx || !ctx->Started()) return;
        artc::LuaEngine *lua = &ctx->lua();
        int touch = 0;
        bool tapped = false;
        float tap_x = 0, tap_y = 0;
        for (const auto &ev : batch) {
            if (ev.is_key) {
                if (ev.down) lua->PushKeyDown(ev.key);
                else lua->PushKeyUp(ev.key);
                continue;
            }
            float sx = 0, sy = 0;
            MapPoint(ev.x, ev.y, &sx, &sy);
            if (ev.is_move) {
                lua->SetMousePoint(sx, sy);
                lua->DragMove(sx, sy);
                continue;
            }
            lua->SetMousePoint(sx, sy);
            if (ev.down) {
                lua->PushKeyDown(kKeyTap);
                touch = 1;
                lua->BeginDrag(sx, sy);
            } else {
                lua->PushKeyUp(kKeyTap);
                touch = 0;
                const bool dragging = lua->DragMoved();
                lua->EndDrag();
                if (!dragging) { tapped = true; tap_x = sx; tap_y = sy; }
            }
            lua->SetTouchCount(touch);
        }
        if (tapped && lua) lua->ClickAt(tap_x, tap_y);
    }

    void DrainQueued() {
        if (!ctx || !ctx->Started()) return;
        artc::LuaEngine &lua = ctx->lua();
        artc::AsbRunner &runner = ctx->runner();
        while (!lua.IsWaiting() && lua.HasQueuedTag()) {
            std::string name;
            std::vector<std::pair<std::string, std::string>> attrs;
            if (!lua.PopQueuedTag(&name, &attrs)) break;
            if (name == "jump" || name == "call") {
                std::string file, label;
                for (const auto &kv : attrs) {
                    if (kv.first == "file") file = kv.second;
                    else if (kv.first == "label") label = kv.second;
                }
                if (name == "call") runner.Call(file, label);
                else runner.Jump(file, label);
            } else {
                lua.DispatchTag(name, attrs, false);
            }
        }
    }

    void Step() {
        if (!ctx || !ctx->Started()) return;
        artc::LuaEngine &lua = ctx->lua();
        artc::AsbRunner &runner = ctx->runner();
        if (runner.Loaded() && !runner.Halted() && !lua.IsWaiting()) {
            // Match the original main loop (0x1400c083c): keep executing
            // instructions until one parks the interpreter on a wait state
            // (or the script halts). The old four-lines-per-frame budget was a
            // port artifact and is gone; the safety cap only guards against a
            // script that never waits (which would also hang the original).
            uint64_t steps = 0;
            while (runner.Loaded() && !runner.Halted() && !lua.IsWaiting()) {
                runner.ExecuteLine(lua);
                DrainQueued();
                if (++steps >= 100000) {
                    artc::Log(artc::kLogError,
                              "mac host: runner executed 100000 lines without a wait; "
                              "stopping this frame (script likely has no wait state)");
                    break;
                }
            }
        } else if (!lua.IsWaiting() && lua.HasQueuedTag()) {
            DrainQueued();
        }
    }

    bool Presented() const { return presented; }

    void LogRenderState() {
        if (!ctx) return;
        GLint vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_VIEWPORT, vp);
        auto &comp = ctx->compositor();
        Log(kLogInfo, "render-state: fb=" + std::to_string((int)fb_w) + "x" +
                          std::to_string((int)fb_h) + " stage=" + std::to_string(stage_w) + "x" +
                          std::to_string(stage_h) + " scale=" + std::to_string(comp.DisplayScale()) +
                          " renderScale=" + std::to_string(comp.RenderScale()) +
                          " blitViewport=" + std::to_string(vp[0]) + "," + std::to_string(vp[1]) +
                          " " + std::to_string(vp[2]) + "x" + std::to_string(vp[3]));
    }

    void Present() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glViewport(0, 0, (GLsizei)fb_w, (GLsizei)fb_h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        // Supersample only when the drawable has more pixels than the stage
        // (Retina); a small window renders at 1x and stays cheap. Ignore
        // degenerate sizes and hysteresis-coarse changes so a transient size
        // report cannot rebuild the scene FBO back and forth (that shows up as
        // the picture zooming in and out).
        const float s = (fb_w >= 64 && fb_h >= 64 && stage_w > 0 && stage_h > 0)
                            ? std::min(fb_w / stage_w, fb_h / stage_h)
                            : 1.0f;
        // Supersample automatically on HiDPI/Retina displays so text and art
        // stay crisp; set ARTC_AUTO_SUPERSAMPLE=0 to opt out, or
        // ARTC_RENDER_SCALE=1.8 to force a fixed multiple.
        static const bool auto_supersample = [] {
            const char *v = std::getenv("ARTC_AUTO_SUPERSAMPLE");
            return !(v && *v == '0');
        }();
        if (auto_supersample &&
            std::abs(std::clamp(s, 1.0f, 2.5f) - ctx->compositor().DisplayScale()) > 0.05f)
            ctx->compositor().SetDisplayScale(std::clamp(s, 1.0f, 2.5f));
        const int vw = (int)(stage_w * s), vh = (int)(stage_h * s);
        const int vx = ((int)fb_w - vw) / 2, vy = ((int)fb_h - vh) / 2;
        glViewport(vx, vy, vw, vh);
        ctx->compositor().Draw();
    }

    void Tick(float backing_w, float backing_h, float points_w, float points_h) {
        presented = false;
        const int fbw = (int)backing_w, fbh = (int)backing_h;
        if (fbw != last_fb_w || fbh != last_fb_h) {  // drawable resized: redraw
            drawn_rev = ~0ull;
            last_fb_w = fbw;
            last_fb_h = fbh;
        }
        fb_w = backing_w;
        fb_h = backing_h;
        pt_w = points_w;
        pt_h = points_h;

        if (ctx && ctx->Started() && ctx->lua().ConsumeResetRequest()) {
            artc::Log(kLogInfo, "mac host: reset requested; re-running boot chain");
            ctx->ResetSession();
            booted = false;
            drawn_rev = ~0ull;
        }
        if (ctx && ctx->Started() && ctx->lua().ConsumeExitRequest()) {
            artc::Log(kLogInfo, "mac host: exit requested");
            exit_requested = true;
            return;
        }
        if (!booted && !Boot()) {
            exit_code = 1;
            exit_requested = true;
            return;
        }
        DrainInput();
        if (ctx && ctx->Started()) {
            ++g_frame_index;
            if (g_fixed_clock) {
                ctx->lua().SetFixedClock(true);
                ctx->lua().SetFixedTime((double)(g_frame_index - 1) * (1000.0 / 60.0));
            }
            // Dev-only scripted taps (--tap x,y@frame): stage pixels, one-shot.
            for (auto it = g_scripted_taps.begin(); it != g_scripted_taps.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted tap " + std::to_string(int(it->x)) + "," +
                                      std::to_string(int(it->y)) + " @" + std::to_string(g_frame_index));
                    // Mirror a real tap: move + press + release, then ClickAt.
                    // Nudge the pointer first so the hover/rollover pass always
                    // runs (HoverMove only reacts to position changes).
                    ctx->lua().SetMousePoint(1, 1);
                    ctx->lua().SetMousePoint(it->x, it->y);
                    ctx->lua().PushKeyDown(kKeyTap);
                    ctx->lua().BeginDrag(it->x, it->y);
                    ctx->lua().PushKeyUp(kKeyTap);
                    ctx->lua().EndDrag();
                    ctx->lua().SetTouchCount(0);
                    ctx->lua().ClickAt(it->x, it->y);
                    it = g_scripted_taps.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only save tags (--savetag file@frame).
            for (auto it = g_scripted_saves.begin(); it != g_scripted_saves.end();) {
                if (it->first == g_frame_index) {
                    Log(kLogInfo, "mac host: savetag " + it->second + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().DispatchTag("save", {{"file", it->second}}, false);
                    it = g_scripted_saves.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only Lua calls (--calllua fn@frame).
            for (auto it = g_scripted_calls.begin(); it != g_scripted_calls.end();) {
                if (it->first == g_frame_index) {
                    Log(kLogInfo, "mac host: calllua " + it->second + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().CallEvent(it->second, {}, false);
                    it = g_scripted_calls.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only scripted hovers (--hover x,y@frame).
            for (auto it = g_scripted_hovers.begin(); it != g_scripted_hovers.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted hover " + std::to_string(int(it->x)) +
                                      "," + std::to_string(int(it->y)) + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().SetMousePoint(it->x, it->y);
                    it = g_scripted_hovers.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only scripted flicks (--flick x1,y1,x2,y2@frame).
            for (auto it = g_scripted_flicks.begin(); it != g_scripted_flicks.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted flick " + std::to_string(int(it->x1)) + "," +
                                      std::to_string(int(it->y1)) + " -> " +
                                      std::to_string(int(it->x2)) + "," +
                                      std::to_string(int(it->y2)) + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().SetMousePoint(it->x1, it->y1);
                    ctx->lua().PushKeyDown(kKeyTap);
                    ctx->lua().BeginDrag(it->x1, it->y1);
                    ctx->lua().SetMousePoint(it->x2, it->y2);
                    ctx->lua().DragMove(it->x2, it->y2);
                    ctx->lua().PushKeyUp(kKeyTap);
                    ctx->lua().EndDrag();
                    ctx->lua().SetTouchCount(0);
                    it = g_scripted_flicks.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only layer dumps (--dump-layers reason@frame).
            for (auto it = g_layer_dumps.begin(); it != g_layer_dumps.end();) {
                if (it->first == g_frame_index) {
                    if (ctx && ctx->Started())
                        ctx->compositor().DumpLayers(it->second.c_str());
                    it = g_layer_dumps.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only UI clickable dump (--ui-dump out.tsv@frame).
            for (auto it = g_ui_dumps.begin(); it != g_ui_dumps.end();) {
                if (it->first == g_frame_index) {
                    if (ctx && ctx->Started()) {
                        const bool ok = ctx->lua().DumpUiClickables(it->second);
                        Log(ok ? kLogInfo : kLogError,
                            std::string("mac host: ui-dump ") + (ok ? "-> " : "failed: ") +
                                it->second);
                    }
                    it = g_ui_dumps.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only movie playback (--movie file@frame): full-screen video.
            for (auto it = g_scripted_movies.begin(); it != g_scripted_movies.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted movie " + it->file + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().DispatchTag("video", {{"file", it->file}, {"skip", "2"}}, false);
                    it = g_scripted_movies.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only scripted keys (--key VK@frame): press + release, one-shot.
            for (auto it = g_scripted_keys.begin(); it != g_scripted_keys.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted key " + std::to_string(it->key) + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().PushKeyDown(it->key);
                    ctx->lua().PushKeyUp(it->key);
                    it = g_scripted_keys.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only scripted slot load (--load-slot file@frame).
            for (auto it = g_scripted_loads.begin(); it != g_scripted_loads.end();) {
                if (it->frame == g_frame_index) {
                    Log(kLogInfo, "mac host: scripted load-slot " + it->file + " @" +
                                      std::to_string(g_frame_index));
                    ctx->lua().DispatchTag("load", {{"file", it->file}}, false);
                    it = g_scripted_loads.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = g_window_snapshots.begin(); it != g_window_snapshots.end();) {
                if (it->frame == g_frame_index) {
                    pending_window_snapshots.push_back(it->path);
                    it = g_window_snapshots.erase(it);
                } else {
                    ++it;
                }
            }
            // Dev-only full-resolution frame snapshots (--snapshot out.png@frame).
            for (auto it = g_snapshot_list.begin(); it != g_snapshot_list.end();) {
                if (it->frame == g_frame_index) {
                    pending_snapshots.push_back(it->path);
                    it = g_snapshot_list.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (ctx && ctx->Started()) {
            ctx->lua().RunEnterFrame();
            DrainQueued();
        }
        Step();
        if (ctx && ctx->Started()) {
            ctx->compositor().Update(ctx->lua().NowMs());
            // Decodes finish on the pool; upload them here, before the redraw
            // decision, so a tick that does not redraw still drains them.
            ctx->compositor().FlushPendingDecodes();
            // Redraw gate (T2-2): a fully static scene skips clear+draw.
            const double now = ctx->lua().NowMs();
            const bool animating =
                ctx->compositor().PendingAnimationMs(now) > 0 ||
                ctx->compositor().TransitionActive() ||
                ctx->compositor().PendingTextMs(now) > 0;
            static const bool log_render_state = [] {
                const char *v = std::getenv("ARTC_LOG_RENDER_STATE");
                return v && *v == '1';
            }();
            static int host_diag = 0;
            if (log_render_state && ++host_diag % 300 == 1) LogRenderState();
            if (drawn_rev != ctx->compositor().Revision() || animating) {
                Present();
                presented = true;
                drawn_rev = ctx->compositor().Revision();
            }
            if (!pending_snapshots.empty()) {
                SnapshotImage image;
                std::vector<uint8_t> png;
                if (!ctx->compositor().Snapshot(image) ||
                    !image.EncodePng(image.width, image.height, png)) {
                    Log(kLogError, "mac host: snapshot capture/encode failed");
                    exit_code = 1;
                    exit_requested = true;
                } else {
                    for (const auto &path : pending_snapshots) {
                        if (!WriteSnapshot(path, png)) {
                            Log(kLogError, "mac host: snapshot write failed: " + path +
                                           ": " + std::strerror(errno));
                            exit_code = 1;
                            exit_requested = true;
                        } else {
                            completed_snapshots.insert(path);
                            Log(kLogInfo, "mac host: snapshot -> " + path);
                        }
                    }
                }
                pending_snapshots.clear();
            }
            if (!pending_window_snapshots.empty()) {
                const int ww = (int)fb_w, wh = (int)fb_h;
                std::vector<uint8_t> rgba((size_t)ww * (size_t)wh * 4u, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, ww, wh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                SnapshotImage img;
                img.width = ww; img.height = wh; img.rgba = std::move(rgba);
                const size_t stride = (size_t)ww * 4u;
                for (int y = 0; y < wh / 2; ++y)
                    std::swap_ranges(img.rgba.begin() + y * stride,
                                     img.rgba.begin() + (y + 1) * stride,
                                     img.rgba.begin() + (wh - 1 - y) * stride);
                std::vector<uint8_t> png;
                if (img.EncodePng(ww, wh, png)) {
                    for (const auto &path : pending_window_snapshots) {
                        if (WriteSnapshot(path, png))
                            Log(kLogInfo, "mac host: window snapshot -> " + path);
                        else
                            Log(kLogError, "mac host: window snapshot write failed: " + path);
                    }
                } else {
                    Log(kLogError, "mac host: window snapshot encode failed");
                }
                pending_window_snapshots.clear();
            }
            ctx->lua().EndFrame();
            completed_frame = g_frame_index;
            if (g_exit_at_frame && g_frame_index >= g_exit_at_frame)
                exit_requested = true;  // capture and EndFrame happen before exit
        }
    }
};

Engine *g_engine = nullptr;

// Artemis key ids are Windows virtual-key codes (apart from the gamepad range
// >= 256). The game's own `setonpush` log line is the ground truth: ESC=27,
// Enter=13, Space=32, Backspace=8, F1..F12=112..123, arrows=37..40, and
// right/middle mouse are 2 and 4.
int KeyCodeForEvent(NSEvent *event) {
    switch (event.keyCode) {
        case 53: return 27;   // Escape
        case 51: return 8;    // Backspace
        case 117: return 46;  // Forward delete
        case 36:              // Return
        case 76: return 13;   // keypad Enter
        case 48: return 9;    // Tab
        case 49: return 32;   // Space
        case 123: return 37;  // left
        case 124: return 39;  // right
        case 125: return 40;  // down
        case 126: return 38;  // up
        case 115: return 36;  // Home
        case 119: return 35;  // End
        case 116: return 33;  // Page up
        case 121: return 34;  // Page down
        case 122: return 112; // F1
        case 120: return 113; // F2
        case 99: return 114;  // F3
        case 118: return 115; // F4
        case 96: return 116;  // F5
        case 97: return 117;  // F6
        case 98: return 118;  // F7
        case 100: return 119; // F8
        case 101: return 120; // F9
        case 109: return 121; // F10
        case 103: return 122; // F11
        case 111: return 123; // F12
        default: break;
    }
    NSString *chars = [event charactersIgnoringModifiers];
    if ([chars length] != 1) return 0;
    const unichar c = [chars characterAtIndex:0];
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 'A');  // VK_A..VK_Z
    if (c >= 'A' && c <= 'Z') return (int)c;
    if (c >= '0' && c <= '9') return (int)c;                 // VK_0..VK_9
    switch (c) {
        case ' ': return 32;
        case '\r': return 13;
        case '\t': return 9;
        case 0x1b: return 27;
        case 0x08: return 8;
        case ';': return 186;  // VK_OEM_1
        case '=': return 187;  // VK_OEM_PLUS
        case ',': return 188;  // VK_OEM_COMMA
        case '-': return 189;  // VK_OEM_MINUS
        case '.': return 190;  // VK_OEM_PERIOD
        case '/': return 191;  // VK_OEM_2
        case '`': return 192;  // VK_OEM_3
        case '[': return 219;  // VK_OEM_4
        case '\\': return 220; // VK_OEM_5
        case ']': return 221;  // VK_OEM_6
        case '\'': return 222; // VK_OEM_7
        default: return 0;
    }
}

// The window is created at the stage size, but AppKit constrains an oversized
// frame to the screen's visible area on show. A clamped frame no longer matches
// the stage aspect, so the SIDECUT viewport in Present() letterboxes the scene
// with black bars. Pick the largest stage-aspect content size that actually
// fits instead: the integer scale keeps the aspect exact and the margin keeps
// the window clear of the menu bar.
// Last window content size, remembered across launches (the game's stage is
// fixed; only the window size changes).
std::string WindowPrefPath() {
    const char *home = std::getenv("HOME");
    std::string folder = g_app_name;
    for (char &c : folder) {
        if (c == '/' || c == '\\' || c == ':' || c == '\0') c = '_';
    }
    if (folder.empty() || folder == "." || folder == "..") folder = "Artemis";
    return std::string(home ? home : ".") +
           "/Library/Application Support/" + folder + "/window.txt";
}

bool ReadWindowPref(int *w, int *h) {
    std::ifstream in(WindowPrefPath());
    if (!in) return false;
    int a = 0, b = 0;
    char sep = 0;
    if (!(in >> a >> sep >> b) || sep != 'x' || a < 320 || b < 180) return false;
    *w = a; *h = b;
    return true;
}

void WriteWindowPref(int w, int h) {
    const std::string path = WindowPrefPath();
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (out) out << w << "x" << h << "\n";
}

NSSize FitStageToScreen(int stage_w, int stage_h) {
    NSScreen *screen = [NSScreen mainScreen];
    const NSRect visible = screen ? [screen visibleFrame] : NSMakeRect(0, 0, 1920, 1080);
    const double margin = 16.0;
    const double max_w = std::max(320.0, visible.size.width - margin);
    const double max_h = std::max(180.0, visible.size.height - margin);
    const int g = std::gcd(stage_w, stage_h);
    const int unit_w = g > 0 ? stage_w / g : stage_w;
    const int unit_h = g > 0 ? stage_h / g : stage_h;
    int k = (int)std::min(max_w / unit_w, max_h / unit_h);
    if (k > (g > 0 ? g : 1)) k = (g > 0 ? g : 1);  // never upscale past 1:1
    if (k >= 1) return NSMakeSize(unit_w * k, unit_h * k);
    // Stage larger than the screen: fall back to a fractional downscale.
    const double s = std::min(max_w / stage_w, max_h / stage_h);
    return NSMakeSize(std::max(320.0, std::floor(stage_w * s)),
                      std::max(180.0, std::floor(stage_h * s)));
}

} // namespace

// ---- HTTP transport: shared session + redirect policy ------------------
@interface ArctHttpRedirect : NSObject <NSURLSessionTaskDelegate>
@end

static NSURLSession *g_http_session = nil;
static ArctHttpRedirect *g_http_redirect = nil;
static NSMutableDictionary *g_http_hops = nil;

NSURLSession *HttpSession(void) {
    if (!g_http_session) {
        g_http_hops = [[NSMutableDictionary alloc] init];
        g_http_redirect = [[ArctHttpRedirect alloc] init];
        NSURLSessionConfiguration *cfg =
            [NSURLSessionConfiguration defaultSessionConfiguration];
        // The original has no timeout (sock+0x34 is only cleared); the host
        // keeps an effectively infinite one.
        cfg.timeoutIntervalForRequest = 86400.0 * 7.0;
        cfg.timeoutIntervalForResource = 86400.0 * 7.0;
        g_http_session = [NSURLSession sessionWithConfiguration:cfg
                                                       delegate:g_http_redirect
                                                  delegateQueue:nil];
    }
    return g_http_session;
}

void HttpForgetTask(NSURLSessionTask *task) {
    if (!task || !g_http_hops) return;
    @synchronized(g_http_hops) {
        [g_http_hops removeObjectForKey:@(task.taskIdentifier)];
    }
}

@implementation ArctHttpRedirect
- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *_Nullable))completionHandler {
    (void)session;
    (void)response;
    NSString *method = task.originalRequest.HTTPMethod ?: @"GET";
    BOOL follow = NO;
    @synchronized(g_http_hops) {
        NSNumber *hops = g_http_hops[@(task.taskIdentifier)];
        const NSInteger count = hops ? [hops integerValue] : 0;
        // GET: gate +0x110 = 1, never follow (0x140171177). POST: follows one
        // hop and re-issues it as GET (0x140170d4a / 0x1401716ee-0x140171c30).
        // Never follow redirects to non-http(s) schemes (e.g. file://).
        NSString *scheme = [[request.URL scheme] lowercaseString];
        const BOOL allowed_scheme = request.URL.host.length > 0 &&
            ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]);
        if (allowed_scheme && [method isEqualToString:@"POST"] && count < 1) {
            g_http_hops[@(task.taskIdentifier)] = @(count + 1);
            follow = YES;
        }
    }
    completionHandler(follow ? request : nil);
}
@end

// ---- [ime] host text input backend -------------------------------------
// The original field branch is a real Win32 EDIT child window
// (0x1401909c1): the system IME owns composition/candidates and the engine
// only reads/writes its text. macOS equivalent: a small floating panel with
// an NSTextField placed over the game at the tag's rect, kept key while the
// session runs. The non-field branch reuses the same control; system
// composition/candidates replace the original's self-painted overlay.
@interface ArctTextInputWindow : NSPanel
@end
@implementation ArctTextInputWindow
- (BOOL)canBecomeKeyWindow { return YES; }
@end

class MacTextInputBackend;

@interface ArctTextInputTarget : NSObject <NSTextFieldDelegate>
- (void)commitAction:(id)sender;
@end

static MacTextInputBackend *g_text_input_backend = nullptr;

class MacTextInputBackend : public artc::LuaEngine::TextInputBackend {
public:
    void Open(const artc::LuaEngine::TextInputRequest &request) override {
        @autoreleasepool {
            EnsureWindow();
            committed_ = false;
            closed_ = false;
            [field_ setStringValue:Ns(request.initial)];
            if (g_main_window) [g_main_window makeKeyAndOrderFront:nil];
            [window_ makeKeyAndOrderFront:nil];
            [window_ makeFirstResponder:field_];
            [field_ selectText:nil];
            SetRect(request);
        }
    }
    void SetRect(const artc::LuaEngine::TextInputRequest &request) override {
        if (!window_) return;
        @autoreleasepool {
            NSRect r = ScreenRect(request);
            [window_ setFrame:r display:YES];
            [field_ setFrame:NSInsetRect([[window_ contentView] bounds], 3, 3)];
        }
    }
    artc::LuaEngine::TextInputState Poll() override {
        artc::LuaEngine::TextInputState state;
        if (!field_) {
            state.closed = true;
            return state;
        }
        @autoreleasepool {
            NSString *text = [field_ stringValue];
            state.text = text ? [text UTF8String] : std::string();
            state.committed = committed_;
            state.closed = closed_;
            committed_ = false;
        }
        return state;
    }
    void Close() override {
        @autoreleasepool {
            if (window_) [window_ orderOut:nil];
            if (g_main_window) {
                NSView *view = [g_main_window contentView];
                [g_main_window makeKeyAndOrderFront:nil];
                if (view) [g_main_window makeFirstResponder:view];
            }
            committed_ = false;
        }
    }
    void MarkCommitted() { committed_ = true; }

private:
    static NSString *Ns(const std::string &text) {
        NSString *s = [NSString stringWithUTF8String:text.c_str()];
        return s ?: @"";
    }
    // Game/stage rect -> view points (letterboxed, top-left origin because
    // ArctView is flipped) -> window rect -> screen rect.
    NSRect ScreenRect(const artc::LuaEngine::TextInputRequest &request) const {
        float stage_w = 1280, stage_h = 720, pt_w = 1280, pt_h = 720;
        if (g_engine) {
            stage_w = (float)g_engine->stage_w;
            stage_h = (float)g_engine->stage_h;
            pt_w = g_engine->pt_w > 0 ? g_engine->pt_w : stage_w;
            pt_h = g_engine->pt_h > 0 ? g_engine->pt_h : stage_h;
        }
        const float scale = std::min(pt_w / stage_w, pt_h / stage_h);
        const float vw = stage_w * scale, vh = stage_h * scale;
        const float ox = (pt_w - vw) * 0.5f, oy = (pt_h - vh) * 0.5f;
        float w = std::max(60.0f, request.width * scale);
        float h = std::max(26.0f, request.height * scale);
        float x = ox + request.left * scale;
        float y = oy + request.top * scale;
        if (pt_w > 0) {
            if (x + w > pt_w) x = std::max(0.0f, pt_w - w);
            if (x < 0) { x = 0; w = std::min(w, pt_w); }
        }
        if (pt_h > 0) {
            if (y + h > pt_h) y = std::max(0.0f, pt_h - h);
            if (y < 0) { y = 0; h = std::min(h, pt_h); }
        }
        NSRect view_rect = NSMakeRect(x, y, w, h);
        NSWindow *window = g_main_window;
        NSView *view = window ? [window contentView] : nil;
        if (!window || !view) return view_rect;
        NSRect window_rect = [view convertRect:view_rect toView:nil];
        return [window convertRectToScreen:window_rect];
    }
    void EnsureWindow() {
        if (window_) return;
        @autoreleasepool {
            window_ = [[ArctTextInputWindow alloc]
                initWithContentRect:NSMakeRect(0, 0, 240, 26)
                          styleMask:NSWindowStyleMaskBorderless
                            backing:NSBackingStoreBuffered
                              defer:NO];
            [window_ setLevel:NSFloatingWindowLevel];
            [window_ setReleasedWhenClosed:NO];
            [window_ setOpaque:YES];
            [window_ setBackgroundColor:[NSColor colorWithCalibratedWhite:0.1 alpha:0.96]];
            [window_ setHasShadow:YES];
            field_ = [[NSTextField alloc] initWithFrame:NSInsetRect(
                [[window_ contentView] bounds], 3, 3)];
            [field_ setFont:[NSFont systemFontOfSize:16]];
            [field_ setBezeled:YES];
            [field_ setDrawsBackground:YES];
            [field_ setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
            target_ = [[ArctTextInputTarget alloc] init];
            [field_ setDelegate:target_];
            [field_ setTarget:target_];
            [field_ setAction:@selector(commitAction:)];
            [[window_ contentView] addSubview:field_];
            g_text_input_backend = this;
        }
    }
    ArctTextInputWindow *window_ = nil;
    NSTextField *field_ = nil;
    ArctTextInputTarget *target_ = nil;
    bool committed_ = false;
    bool closed_ = false;
};

@implementation ArctTextInputTarget
- (void)commitAction:(id)sender {
    (void)sender;
    if (g_text_input_backend) g_text_input_backend->MarkCommitted();
}
- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView
    doCommandBySelector:(SEL)selector {
    (void)control;
    (void)textView;
    if (selector == @selector(insertNewline:) ||
        selector == @selector(insertNewlineIgnoringFieldEditor:)) {
        if (g_text_input_backend) g_text_input_backend->MarkCommitted();
        return YES;
    }
    // The original has no cancel path: Escape must not end the session.
    if (selector == @selector(cancelOperation:)) return YES;
    return NO;
}
@end

void InstallMacTextInput(artc::LuaEngine &lua) {
    static MacTextInputBackend backend;
    lua.SetTextInputBackend(&backend);
}


// ---------------------------------------------------------------------------

@interface ArctView : NSOpenGLView {
    CGFloat wheel_accum_;
    int wheel_dir_;
    NSEventModifierFlags mod_flags_;
}
- (void)releaseModifiers;
@end

@implementation ArctView

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder { return YES; }

- (void)prepareOpenGL {
    [super prepareOpenGL];
    GLint one = 1;
    [[self openGLContext] setValues:&one
                       forParameter:NSOpenGLContextParameterSwapInterval];
}

- (void)tick:(NSTimer *)timer {
    if (!g_engine) return;
    if (g_dialog_open) return;  // modal input box owns the run loop
    [[self openGLContext] makeCurrentContext];
    const NSRect bounds = [self bounds];
    const NSRect backing = [self convertRectToBacking:bounds];
    static const bool frame_trace = std::getenv("ARTC_FRAME_TRACE") != nullptr;
    const auto tick_start = frame_trace ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
    g_engine->Tick((float)backing.size.width, (float)backing.size.height,
                   (float)bounds.size.width, (float)bounds.size.height);
    if (frame_trace) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - tick_start).count();
        if (ms >= 40) Log(kLogInfo, "slow-tick: " + std::to_string((long long)ms) + " ms");
    }
    // Flush only when the frame was redrawn. Swapping a buffer we did not draw
    // alternates between two different frames — visible flicker, especially on
    // text and hover highlights (the redraw gate skips most static frames).
    // Dev-only headless acceptance: skip the window swap so a background or
    // occluded window cannot throttle the fixed-clock run to the display's
    // vsync/App-Nap rate. Snapshots read the compositor FBO, so pixels are
    // unchanged; only the presentation of the window is skipped.
    static const bool skip_present = std::getenv("ARTC_NO_PRESENT") != nullptr;
    if (g_engine->Presented() && !skip_present) [[self openGLContext] flushBuffer];
    if (g_engine->exit_requested) {
        g_engine->FinishAcceptance();
        if (g_exit_at_frame || g_engine->exit_code) {
            [timer invalidate];
            [NSApp stop:nil];
            // stop: can wait for the next event before run returns. Wake it
            // even when a scripted run has no mouse/keyboard traffic.
            [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
                context:nil subtype:0 data1:0 data2:0] atStart:NO];
        } else [NSApp terminate:nil];
    }
}

- (void)sendPointer:(NSEvent *)event down:(BOOL)down move:(BOOL)move {
    if (!g_engine) return;
    const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    g_engine->Pointer((float)p.x, (float)p.y, move, down);
}

- (void)mouseDown:(NSEvent *)event { [self sendPointer:event down:YES move:NO]; }
- (void)mouseUp:(NSEvent *)event { [self sendPointer:event down:NO move:NO]; }
- (void)mouseDragged:(NSEvent *)event { [self sendPointer:event down:YES move:YES]; }
- (void)mouseMoved:(NSEvent *)event { [self sendPointer:event down:NO move:YES]; }

// Right button = the framework's "back/return" key (id 2, MWOFF/RCLICK),
// which returns from the settings/manual/backlog/save screens.
- (void)rightMouseDown:(NSEvent *)event { if (g_engine) g_engine->Key(2, true); }
- (void)rightMouseUp:(NSEvent *)event { if (g_engine) g_engine->Key(2, false); }
// Middle button = key 4.
- (void)otherMouseDown:(NSEvent *)event { if (g_engine) g_engine->Key(4, true); }
- (void)otherMouseUp:(NSEvent *)event { if (g_engine) g_engine->Key(4, false); }

// Mouse wheel / trackpad scroll. A wheel notch is one key press; a trackpad
// sends many small deltas, so accumulate until a full notch (one line) is
// reached. Momentum phases are ignored: the backlog would fly by.
- (void)scrollWheel:(NSEvent *)event {
    if (!g_engine) return;
    if (event.momentumPhase != NSEventPhaseNone) return;
    const bool precise = event.hasPreciseScrollingDeltas;
    const CGFloat dy = precise ? event.scrollingDeltaY / 10.0 : event.scrollingDeltaY;
    if (dy == 0) return;
    wheel_accum_ += dy;
    const int dir = wheel_accum_ > 0 ? 1 : -1;
    if (dir != wheel_dir_) { wheel_accum_ = dy; wheel_dir_ = dir; }
    while (std::abs(wheel_accum_) >= 1.0) {
        const int key = wheel_dir_ > 0 ? kKeyWheelUp : kKeyWheelDown;
        g_engine->Key(key, true);
        g_engine->Key(key, false);
        wheel_accum_ -= wheel_dir_;
    }
}

// Save the current frame plus the layer table (menu Cmd+Shift+S and the F12
// key both call this; F12 is often a media key on Mac laptops, so the menu
// item is the reliable trigger).
static bool SaveFrameSnapshot() {
    if (!g_engine || !g_engine->ctx) return false;
    SnapshotImage image;
    std::vector<uint8_t> png;
    if (!g_engine->ctx->compositor().Snapshot(image) ||
        !image.EncodePng(image.width, image.height, png))
        return false;
    const std::string path =
        "/tmp/artemis-snap-" + std::to_string((long long)time(nullptr)) + ".png";
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
    Log(kLogInfo, "mac host: snapshot saved -> " + path);
    g_engine->ctx->compositor().DumpLayers("snapshot-key");
    // Also save what the display actually shows (the presented framebuffer):
    // a defect in the final blit is invisible in the scene capture.
    {
        GLint vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_VIEWPORT, vp);
        const int ww = (int)g_engine->fb_w, wh = (int)g_engine->fb_h;
        if (ww > 0 && wh > 0) {
            std::vector<uint8_t> rgba((size_t)ww * (size_t)wh * 4u, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, ww, wh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            const size_t stride = (size_t)ww * 4u;
            for (int y = 0; y < wh / 2; ++y)
                std::swap_ranges(rgba.begin() + y * stride, rgba.begin() + (y + 1) * stride,
                                 rgba.begin() + (wh - 1 - y) * stride);
            SnapshotImage win;
            win.width = ww; win.height = wh; win.rgba = std::move(rgba);
            std::vector<uint8_t> png2;
            if (win.EncodePng(ww, wh, png2)) {
                const std::string wpath =
                    "/tmp/artemis-window-" + std::to_string((long long)time(nullptr)) + ".png";
                if (FILE *f2 = std::fopen(wpath.c_str(), "wb")) {
                    std::fwrite(png2.data(), 1, png2.size(), f2);
                    std::fclose(f2);
                    Log(kLogInfo, "mac host: window snapshot saved -> " + wpath);
                }
            }
        }
    }
    return true;
}

// Menu action lands on the view (first responder) before the app delegate.
- (void)menuSnapshot:(id)sender {
    if (!SaveFrameSnapshot()) Log(kLogError, "mac host: menu snapshot failed");
}

- (void)keyDown:(NSEvent *)event {
    // Cmd chords belong to the menu bar (Cmd+Q, Ctrl+Cmd+F).
    if (event.modifierFlags & NSEventModifierFlagCommand) return;
    // Auto-repeat is forwarded, not dropped: the original receives Windows
    // key-repeat WM_KEYDOWNs, and the engine's keyrepeat face (setonpush
    // keyrepeat=…, input table vtable+0x18) dispatches on them while the
    // default face ignores them (Decide is a down-edge). Dropping repeats made
    // held keys fire once instead of repeating.
    // F11 toggles full screen (the framework does not bind VK_F11, F12 is its
    // own minimize key), so a galgame-style full-screen toggle is free here.
    if (event.keyCode == 103) { [self.window toggleFullScreen:nil]; return; }
    // F12 is HENPRI's MINIMIZE key (VK 123); forward it to the game by default
    // and use Cmd+Shift+S for snapshots (opt in to F12 snapshot via
    // ARTC_F12_SNAPSHOT=1).
    static const bool f12_snapshot = [] {
        const char *v = std::getenv("ARTC_F12_SNAPSHOT");
        return v && *v == '1';
    }();
    if (f12_snapshot && event.keyCode == 111) {
        if (!SaveFrameSnapshot()) Log(kLogError, "mac host: F12 snapshot failed");
        return;
    }
    const int key = KeyCodeForEvent(event);
    if (key > 0 && g_engine) g_engine->Key(key, true);
}
- (void)keyUp:(NSEvent *)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) return;
    const int key = KeyCodeForEvent(event);
    if (key > 0 && g_engine) g_engine->Key(key, false);
}

// Forward Shift/Ctrl/Alt modifier transitions to Windows VK codes (16/17/18)
// so holding Ctrl activates role-14 control-skip just like Windows. Suppress
// while Cmd is held so macOS menu shortcuts (Ctrl+Cmd+F, Cmd+Shift+S) do not
// trigger in-game fast-forward.
- (void)flagsChanged:(NSEvent *)event {
    if (!g_engine) return;
    constexpr NSEventModifierFlags kTrackedMask =
        NSEventModifierFlagShift | NSEventModifierFlagControl | NSEventModifierFlagOption;
    const NSEventModifierFlags raw = [event modifierFlags];
    const NSEventModifierFlags effective =
        (raw & NSEventModifierFlagCommand) ? 0 : (raw & kTrackedMask);
    static const struct { NSEventModifierFlags mask; int vk; } kMods[] = {
        {NSEventModifierFlagShift, 16},   // VK_SHIFT
        {NSEventModifierFlagControl, 17}, // VK_CONTROL
        {NSEventModifierFlagOption, 18},  // VK_MENU (Alt)
    };
    for (const auto &m : kMods) {
        const bool was = (mod_flags_ & m.mask) != 0;
        const bool now = (effective & m.mask) != 0;
        if (was != now) g_engine->Key(m.vk, now);
    }
    mod_flags_ = effective;
}

- (void)releaseModifiers {
    if (!g_engine || !mod_flags_) return;
    if (mod_flags_ & NSEventModifierFlagShift) g_engine->Key(16, false);
    if (mod_flags_ & NSEventModifierFlagControl) g_engine->Key(17, false);
    if (mod_flags_ & NSEventModifierFlagOption) g_engine->Key(18, false);
    mod_flags_ = 0;
}

@end

// ---------------------------------------------------------------------------

@interface ArctAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation ArctAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    if (g_engine && g_exit_at_frame) {
        g_engine->FinishAcceptance();
        [app stop:nil];
        [app postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
            location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
            context:nil subtype:0 data1:0 data2:0] atStart:NO];
        return NSTerminateCancel;  // bounded runs return their acceptance code from main
    }
    return NSTerminateNow;
}
- (void)menuSnapshot:(id)sender {
    if (!SaveFrameSnapshot()) Log(kLogError, "mac host: menu snapshot failed");
}

- (void)windowDidEndLiveResize:(NSNotification *)notification {
    NSWindow *w = [notification object];
    if (!w) return;
    const NSSize content = [[w contentView] frame].size;
    WriteWindowPref((int)std::lround(content.width), (int)std::lround(content.height));
    Log(kLogInfo, "mac host: window size " + std::to_string((long long)content.width) + "x" +
                      std::to_string((long long)content.height) + " remembered");
}
// Window-button events: the original routes the close button (0), maximize/
// restore (1) and minimize (2) through [setonwindowbutton] handlers, which is
// how the framework saves the window size / exits cleanly or blocks closing
// during a movie. A handler that consumes the event keeps the window open.
- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (g_engine && g_engine->ctx && g_engine->ctx->has_lua() &&
        g_engine->ctx->lua().NotifyWindowButton(0))
        return NO;
    return YES;
}
- (void)windowDidMiniaturize:(NSNotification *)notification {
    if (g_engine && g_engine->ctx && g_engine->ctx->has_lua())
        g_engine->ctx->lua().NotifyWindowButton(2);
}
- (void)windowDidDeminiaturize:(NSNotification *)notification {
    if (g_engine && g_engine->ctx && g_engine->ctx->has_lua())
        g_engine->ctx->lua().NotifyWindowButton(1);
}
// [avoid] — the original shows the avoid overlay and pauses sound/video while
// the app is inactive (setAvoid 0x1400b7f50). The engine handles the overlay
// and the s.status.avoid variable; a title that never sends [avoid] has an
// empty file and these calls are no-ops.
- (void)windowDidResignKey:(NSNotification *)notification {
    if (g_main_window && [[g_main_window contentView] isKindOfClass:[ArctView class]])
        [(ArctView *)[g_main_window contentView] releaseModifiers];
    if (g_engine && g_engine->ctx && g_engine->ctx->has_lua())
        g_engine->ctx->lua().SetAvoid(true);
}
- (void)windowDidBecomeKey:(NSNotification *)notification {
    if (g_engine && g_engine->ctx && g_engine->ctx->has_lua())
        g_engine->ctx->lua().SetAvoid(false);
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2 || std::strcmp(argv[1], "--help") == 0) {
            std::fprintf(stderr,
                         "usage: artemis-mac <game-dir|pack.pfs> [--os windows|android]\n"
                         "  [--app-name name] [--save-dir path] [--window WxH]\n"
                         "  [--frames N | --exit-at-frame N]\n"
                         "  [--tap x,y@frame]... [--key vk@frame]... [--hover x,y@frame]...\n"
                         "  [--flick x1,y1,x2,y2@frame]... [--calllua fn@frame]...\n"
                         "  [--savetag file.dat@frame]...\n"
                         "  [--load-slot file.dat@frame]... [--movie path@frame]...\n"
                         "  [--dump-layers reason@frame]...\n"
                         "  [--snapshot out.png@frame]... [--ui-dump out.tsv@frame]...\n"
                         "Frames are positive, 1-based; exit follows snapshots at frame N.\n"
                         "Bounded runs fail if they exit before N or leave requested snapshots unfinished.\n"
                         "Tap coordinates must be finite and within signed int range.\n"
                         "Snapshots must be new files; use a unique private output directory.\n");
            return argc < 2 ? 2 : 0;
        }
        std::string game_path = argv[1];
        std::string app_name_arg;
        std::string os = "windows";
        std::string save_dir;
        auto bad = [](const std::string &message) {
            std::fprintf(stderr, "artemis-mac: %s\n", message.c_str());
            return 2;
        };
        if (game_path.rfind("--", 0) == 0) return bad("expected game path, got option: " + game_path);
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if (option != "--os" && option != "--app-name" && option != "--save-dir" &&
                option != "--window" && option != "--tap" &&
                option != "--key" && option != "--load-slot" && option != "--movie" &&
                option != "--dump-layers" && option != "--ui-dump" &&
                option != "--flick" && option != "--hover" && option != "--calllua" &&
                option != "--savetag" &&
                option != "--snapshot" &&
                option != "--snap-window" &&
                option != "--frames" &&
                option != "--exit-at-frame")
                return bad("unknown option: " + option);
            if (i + 1 >= argc || !*argv[i + 1] || std::strncmp(argv[i + 1], "--", 2) == 0)
                return bad("missing value for " + option);
            const std::string value = argv[++i];
            if (option == "--window") {
                const auto x = value.find('x');
                int w = 0, h = 0;
                const auto pw = x == std::string::npos ? std::from_chars(value.data(), value.data() + value.size(), w)
                                                      : std::from_chars(value.data(), value.data() + x, w);
                const auto ph = x == std::string::npos ? std::from_chars(value.data(), value.data() + value.size(), h)
                                                      : std::from_chars(value.data() + x + 1, value.data() + value.size(), h);
                if (x == std::string::npos || pw.ec != std::errc() || ph.ec != std::errc() || w < 320 || h < 180)
                    return bad("invalid --window: " + value + " (expected WxH, e.g. 1280x720)");
                g_window_size = {w, h};
            } else if (option == "--os") {
                if (value != "windows" && value != "android") return bad("invalid --os: " + value);
                os = value;
            } else if (option == "--app-name") {
                app_name_arg = value;
            } else if (option == "--save-dir") {
                if (!save_dir.empty()) return bad("--save-dir may only be specified once");
                save_dir = value;
            } else if (option == "--frames" || option == "--exit-at-frame") {
                if (g_exit_at_frame || !ParseFrame(value, g_exit_at_frame))
                    return bad("specify one positive integer frame limit");
            } else if (option == "--tap") {
                float x = 0, y = 0;
                long long frame = 0;
                const auto comma = value.find(','), at = value.rfind('@');
                if (comma == std::string::npos || at == std::string::npos || comma >= at ||
                    !ParseCoordinate(value.substr(0, comma), x) ||
                    !ParseCoordinate(value.substr(comma + 1, at - comma - 1), y) ||
                    !ParseFrame(value.substr(at + 1), frame)) return bad("invalid --tap: " + value);
                g_scripted_taps.push_back({x, y, frame});
            } else if (option == "--key") {
                long long frame = 0;
                int key = 0;
                const auto at = value.rfind('@');
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --key: " + value);
                const std::string id = value.substr(0, at);
                const auto parsed = std::from_chars(id.data(), id.data() + id.size(), key);
                if (parsed.ec != std::errc() || parsed.ptr != id.data() + id.size() || key <= 0)
                    return bad("invalid --key: " + value);
                g_scripted_keys.push_back({key, frame});
            } else if (option == "--load-slot") {
                long long frame = 0;
                const auto at = value.rfind('@');
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --load-slot: " + value);
                const std::string slot = value.substr(0, at);
                if (slot.find('/') != std::string::npos || slot.find('\\') != std::string::npos)
                    return bad("--load-slot takes a save-dir-relative file: " + value);
                g_scripted_loads.push_back({slot, frame});
            } else if (option == "--dump-layers") {
                long long frame = 0;
                const auto at = value.rfind('@');
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --dump-layers: " + value);
                g_layer_dumps.emplace_back(frame, value.substr(0, at));
            } else if (option == "--movie") {
                long long frame = 0;
                const auto at = value.rfind('@');
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --movie: " + value);
                g_scripted_movies.push_back({value.substr(0, at), frame});
            } else if (option == "--snap-window") {
                const auto at = value.rfind('@');
                long long frame = 0;
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --snap-window: " + value);
                g_window_snapshots.push_back({value.substr(0, at), frame});
            } else if (option == "--savetag") {
                const auto at = value.rfind('@');
                long long frame = 0;
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --savetag: " + value);
                g_scripted_saves.push_back({frame, value.substr(0, at)});
            } else if (option == "--calllua") {
                const auto at = value.rfind('@');
                long long frame = 0;
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --calllua: " + value);
                g_scripted_calls.push_back({frame, value.substr(0, at)});
            } else if (option == "--hover") {
                ScriptedHover hover;
                char tail = 0;
                if (std::sscanf(value.c_str(), "%f,%f@%lld%c", &hover.x, &hover.y,
                                &hover.frame, &tail) != 3)
                    return bad("invalid --hover: " + value);
                g_scripted_hovers.push_back(hover);
            } else if (option == "--flick") {
                ScriptedFlick flick;
                char tail = 0;
                if (std::sscanf(value.c_str(), "%f,%f,%f,%f@%lld%c", &flick.x1, &flick.y1,
                                &flick.x2, &flick.y2, &flick.frame, &tail) != 5)
                    return bad("invalid --flick: " + value);
                g_scripted_flicks.push_back(flick);
            } else if (option == "--ui-dump") {
                const auto at = value.rfind('@');
                long long frame = 0;
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --ui-dump: " + value);
                g_ui_dumps.push_back({frame, value.substr(0, at)});
            } else if (option == "--snapshot") {
                long long frame = 0;
                const auto at = value.rfind('@');
                if (at == std::string::npos || at == 0 || !ParseFrame(value.substr(at + 1), frame))
                    return bad("invalid --snapshot: " + value);
                const std::string path = value.substr(0, at);
                std::error_code ec;
                const auto absolute = fs::absolute(path, ec).lexically_normal();
                if (ec) return bad("invalid snapshot path: " + path);
                const auto status = fs::symlink_status(absolute, ec);
                if (fs::exists(status) || (ec && ec != std::errc::no_such_file_or_directory))
                    return bad("snapshot path exists or is inaccessible: " + path);
                for (const auto &snapshot : g_snapshot_list)
                    if (snapshot.path == absolute.string()) return bad("duplicate snapshot path: " + path);
                g_snapshot_list.push_back({absolute.string(), frame});
                g_snapshot_requests.push_back(g_snapshot_list.back());
            }
        }
        for (const auto &tap : g_scripted_taps)
            if (g_exit_at_frame && tap.frame > g_exit_at_frame) return bad("tap is after exit frame");
        for (const auto &snapshot : g_snapshot_list)
            if (g_exit_at_frame && snapshot.frame > g_exit_at_frame) return bad("snapshot is after exit frame");

        // Match the original Windows layout: saves, system.dat and saveg.dat
        // live in <game>/savedata. Only used when the caller passed no
        // --save-dir, and only when that directory exists.
        if (save_dir.empty()) {
            std::error_code ec;
            std::error_code kind;
            const auto game_dir = fs::is_directory(fs::path(game_path), kind)
                ? fs::path(game_path) : fs::path(game_path).parent_path();
            const auto candidate = game_dir / "savedata";
            if (fs::is_directory(candidate, ec)) save_dir = candidate.string();
        }
        auto engine = std::make_unique<Engine>();
        if (!engine->Open(game_path, os, save_dir)) {
            engine->exit_code = 1;
            engine->FinishAcceptance();
            return 1;
        }
        g_engine = engine.get();

        // Window/menu titles and window-size preference folder follow the title
        // being run: --app-name > ARTC_APP_NAME > system.ini TITLE > dir name.
        if (!app_name_arg.empty()) {
            g_app_name = app_name_arg;
        } else if (const char *app = std::getenv("ARTC_APP_NAME"); app && *app) {
            g_app_name = app;
        } else if (!engine->ctx->title().empty()) {
            g_app_name = engine->ctx->title();
        } else {
            const fs::path gp(game_path);
            std::string base = gp.filename().string();
            if (base.empty()) base = gp.parent_path().filename().string();
            if (base.size() > 4) {
                std::string ext = base.substr(base.size() - 4);
                for (char &c : ext) c = (char)std::tolower((unsigned char)c);
                if (ext == ".pfs") base.resize(base.size() - 4);
            }
            if (!base.empty() && base != "." && base != "/") g_app_name = base;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        // Minimal menu bar: without one the app has no Cmd+Q and no full
        // screen shortcut, and the game's own exit tag is the only way out.
        {
            NSMenu *menubar = [[NSMenu alloc] init];
            NSMenuItem *app_item = [[NSMenuItem alloc] init];
            [menubar addItem:app_item];
            NSMenu *app_menu = [[NSMenu alloc] initWithTitle:AppNameString()];
            [app_menu addItemWithTitle:[@"Quit " stringByAppendingString:AppNameString()]
                                action:@selector(terminate:)
                         keyEquivalent:@"q"];
            [app_item setSubmenu:app_menu];
            NSMenuItem *view_item = [[NSMenuItem alloc] init];
            [menubar addItem:view_item];
            NSMenu *view_menu = [[NSMenu alloc] initWithTitle:@"View"];
            NSMenuItem *shot = [view_menu addItemWithTitle:@"保存当前画面（⌘⇧S）"
                                                    action:@selector(menuSnapshot:)
                                             keyEquivalent:@"s"];
            [shot setKeyEquivalentModifierMask:(NSEventModifierFlagCommand |
                                                NSEventModifierFlagShift)];
            NSMenuItem *full = [view_menu addItemWithTitle:@"Enter Full Screen"
                                                   action:@selector(toggleFullScreen:)
                                            keyEquivalent:@"f"];
            [full setKeyEquivalentModifierMask:(NSEventModifierFlagControl |
                                                NSEventModifierFlagCommand)];
            [view_item setSubmenu:view_menu];
            [NSApp setMainMenu:menubar];
        }
        ArctAppDelegate *delegate = [[ArctAppDelegate alloc] init];
        [NSApp setDelegate:delegate];

        NSSize content = FitStageToScreen(engine->stage_w, engine->stage_h);
        {
            int want_w = 0, want_h = 0;
            const bool asked = g_window_size.first > 0;
            if (asked ? (want_w = g_window_size.first, want_h = g_window_size.second, true)
                      : ReadWindowPref(&want_w, &want_h)) {
                // Keep the stage aspect and fit the screen: the game's layout is
                // authored for stage_w x stage_h, the window only scales it.
                const double aspect = (double)engine->stage_w / engine->stage_h;
                NSScreen *screen = [NSScreen mainScreen];
                const NSRect vis = screen ? [screen visibleFrame] : NSMakeRect(0, 0, 1920, 1080);
                const double max_w = vis.size.width - 16, max_h = vis.size.height - 16;
                double w = (double)want_w, h = w / aspect;
                if (h > (double)want_h) { h = (double)want_h; w = h * aspect; }
                if (w > max_w) { w = max_w; h = w / aspect; }
                if (h > max_h) { h = max_h; w = h * aspect; }
                content = NSMakeSize(std::max(320.0, std::floor(w)),
                                     std::max(180.0, std::floor(h)));
            }
        }
        const auto ini_flag = [&](const char *key, int fallback) {
            const auto &ini = engine->ctx->ini();
            const char *primary = (os == "windows") ? "WINDOWS" : "ANDROID";
            const char *secondary = (os == "windows") ? "ANDROID" : "WINDOWS";
            const std::string v = !ini.Get(primary, key).empty()
                                      ? ini.Get(primary, key)
                                      : ini.Get(secondary, key);
            return v.empty() ? fallback : std::atoi(v.c_str());
        };
        const bool resizable = ini_flag("RESIZABLE", 1) != 0;
        const bool fixed_aspect = ini_flag("FIXED_ASPECT_RATIO", 1) != 0;
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable;
        if (resizable) style |= NSWindowStyleMaskResizable;
        const NSRect frame = NSMakeRect(0, 0, content.width, content.height);
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:frame
                      styleMask:style
                        backing:NSBackingStoreBuffered
                          defer:NO];
        [window setTitle:AppNameString()];
        g_main_window = window;
        [window setDelegate:delegate];
        // Honor system.ini FIXED_ASPECT_RATIO (default 1) so live resizing
        // keeps the stage aspect without black bars unless disabled by config.
        if (fixed_aspect)
            [window setContentAspectRatio:NSMakeSize(engine->stage_w, engine->stage_h)];
        [window setContentMinSize:NSMakeSize(
            320.0, std::max(180.0, 320.0 * engine->stage_h / engine->stage_w))];

        NSOpenGLPixelFormatAttribute attrs[] = {
            NSOpenGLPFADoubleBuffer,
            NSOpenGLPFAAccelerated,
            NSOpenGLPFAColorSize, 24,
            NSOpenGLPFAAlphaSize, 8,
            NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersionLegacy,
            0};
        NSOpenGLPixelFormat *pixel_format =
            [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
        ArctView *view = [[ArctView alloc] initWithFrame:frame pixelFormat:pixel_format];
        [window setContentView:view];
        [window makeFirstResponder:view];
        [window center];
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [window setAcceptsMouseMovedEvents:YES];

        NSTimer *timer = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                                 target:view
                                               selector:@selector(tick:)
                                               userInfo:nil
                                                repeats:YES];
        [[NSRunLoop currentRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
        [NSApp run];
        [timer invalidate];
        [[view openGLContext] makeCurrentContext];
        engine->FinishAcceptance();
        const int exit_code = engine->exit_code;
        g_engine = nullptr;
        engine.reset();
        return exit_code;
    }
    return 0;
}
