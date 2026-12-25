// mac_main.mm — native macOS host for the Artemis Engine compat runtime.
//
// Opens a Cocoa window with an OpenGL 4.1 Core context, boots the pack
// chain (packs -> system.ini -> Lua -> system/first.iet -> native .asb runner),
// schedules interactive rendering via CADisplayLink (macOS 14+, CVDisplayLink /
// NSTimer fallback) paced to 60fps with static-frame redraw gating, and feeds
// keyboard/mouse/gamepad events into the shared normalized input model.

#define GL_SILENCE_DEPRECATION 1
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>

#include "config/ini.h"
#include "core/engine_context.h"
#include "host/mac_dev_script.h"
#include "host/mac_gamepad.h"
#include "host/mac_host_bridge.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include "render/compositor.h"
#include "render/gles2_headers.h"
#include "script/asb_parser.h"
#include "script/lua_engine.h"
#include "util/snapshot_image.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

using namespace artc;
using namespace artc::host;

namespace {

namespace fs = std::filesystem;

struct Engine;

struct MacHostState {
    std::string app_name = "Artemis";
    NSWindow *main_window = nil;
    BOOL dialog_open = NO;
    MacHostOptions opts;
    long long frame_index = 0;
    MacGamepadManager gamepad;
    Engine *engine = nullptr;
};

MacHostState g_host;

NSString *Utf8ToNSString(const std::string &text) {
    NSString *s = [NSString stringWithUTF8String:text.c_str()];
    if (s) return s;
    s = [NSString stringWithCString:text.c_str() encoding:NSISOLatin1StringEncoding];
    return s ?: @"";
}

NSString *AppNameString() {
    return [NSString stringWithUTF8String:g_host.app_name.c_str()] ?: @"Artemis";
}

bool EnvFlagOne(const char *name) {
    const char *v = std::getenv(name);
    return v && *v == '1';
}

void EnsureCocoaAppForModalUI() {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
}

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
    uint64_t drawn_rev = ~0ull;         // redraw gate: last presented layer revision
    bool presented = false;             // this tick actually drew + flushed
    int last_fb_w = 0, last_fb_h = 0;   // drawable size the gate last saw
    bool exit_requested = false;
    int exit_code = 0;
    std::vector<std::string> pending_snapshots;
    std::vector<std::string> pending_window_snapshots;
    std::set<std::string> completed_snapshots;
    long long completed_frame = 0;
    bool acceptance_reported = false;

    float pt_w = 1280, pt_h = 720;
    float fb_w = 1280, fb_h = 720;

    std::mutex mutex;
    std::deque<RawInput> events;

    void FinishAcceptance() {
        if (!g_host.opts.exit_at_frame || acceptance_reported) return;
        acceptance_reported = true;
        size_t unfinished = 0;
        for (const auto &request : g_host.opts.snapshot_requests) {
            if (completed_snapshots.count(request.path)) continue;
            ++unfinished;
            Log(kLogError, "mac host: unfinished snapshot " + request.path + " @" +
                               std::to_string(request.frame));
        }
        if (completed_frame < g_host.opts.exit_at_frame || unfinished) exit_code = 1;
        Log(exit_code ? kLogError : kLogInfo,
            "mac host: acceptance completed_frame=" + std::to_string(completed_frame) +
                " target_frame=" + std::to_string(g_host.opts.exit_at_frame) +
                " unfinished_snapshots=" + std::to_string(unfinished) +
                " exit_code=" + std::to_string(exit_code));
    }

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
        MacHostBridgeCallbacks bridge_cbs;
        bridge_cbs.get_main_window = []() -> NSWindow * { return g_host.main_window; };
        bridge_cbs.get_app_name = []() -> std::string { return g_host.app_name; };
        bridge_cbs.get_metrics = [this]() -> StageViewMetrics {
            return StageViewMetrics{
                static_cast<float>(stage_w),
                static_cast<float>(stage_h),
                pt_w,
                pt_h,
            };
        };
        bridge_cbs.is_fixed_window = []() -> bool {
            return g_host.opts.exit_at_frame > 0 || g_host.opts.no_present;
        };
        bridge_cbs.set_dialog_open = [](bool open) { g_host.dialog_open = open ? YES : NO; };
        InstallMacHostBridge(ctx->lua(), std::move(bridge_cbs));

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

    bool Present() {
        const float s = (fb_w >= 64 && fb_h >= 64 && stage_w > 0 && stage_h > 0)
                            ? std::min(fb_w / stage_w, fb_h / stage_h)
                            : 1.0f;
        static const bool auto_supersample = [] {
            const char *v = std::getenv("ARTC_AUTO_SUPERSAMPLE");
            return !(v && *v == '0');
        }();
        if (auto_supersample &&
            std::abs(std::clamp(s, 1.0f, 2.5f) - ctx->compositor().DisplayScale()) > 0.05f)
            ctx->compositor().SetDisplayScale(std::clamp(s, 1.0f, 2.5f));

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const bool fb0_ready =
            (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        if (fb0_ready) {
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glViewport(0, 0, (GLsizei)fb_w, (GLsizei)fb_h);
            glClearColor(0.f, 0.f, 0.f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
            const int vw = (int)(stage_w * s), vh = (int)(stage_h * s);
            const int vx = ((int)fb_w - vw) / 2, vy = ((int)fb_h - vh) / 2;
            glViewport(vx, vy, vw, vh);
        }
        ctx->compositor().Draw();
        return fb0_ready;
    }

    void Tick(float backing_w, float backing_h, float points_w, float points_h) {
        presented = false;
        const int fbw = (int)backing_w, fbh = (int)backing_h;
        if (fbw != last_fb_w || fbh != last_fb_h) {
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
            ++g_host.frame_index;
            if (g_host.opts.fixed_clock) {
                ctx->lua().SetFixedClock(true);
                ctx->lua().SetFixedTime((double)(g_host.frame_index - 1) * (1000.0 / 60.0));
            }
            DispatchScriptedActionsForFrame(g_host.frame_index, g_host.opts, *ctx,
                                            pending_snapshots, pending_window_snapshots);
        }
        if (ctx && ctx->Started()) {
            ctx->lua().RunEnterFrame();
            DrainQueued();
        }
        Step();
        if (ctx && ctx->Started()) {
            ctx->compositor().Update(ctx->lua().NowMs());
            ctx->compositor().FlushPendingDecodes();
            const double now = ctx->lua().NowMs();
            const bool animating =
                ctx->compositor().PendingAnimationMs(now) > 0 ||
                ctx->compositor().TransitionActive() ||
                ctx->compositor().PendingTextMs(now) > 0;
            static const bool log_render_state = EnvFlagOne("ARTC_LOG_RENDER_STATE");
            static int host_diag = 0;
            if (log_render_state && ++host_diag % 300 == 1) LogRenderState();
            if (drawn_rev != ctx->compositor().Revision() || animating) {
                if (Present()) {
                    presented = true;
                    drawn_rev = ctx->compositor().Revision();
                }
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
                        if (!WriteSnapshotFileExclusive(path, png)) {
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
                img.width = ww;
                img.height = wh;
                img.rgba = std::move(rgba);
                const size_t stride = (size_t)ww * 4u;
                for (int y = 0; y < wh / 2; ++y) {
                    std::swap_ranges(img.rgba.begin() + y * stride,
                                     img.rgba.begin() + (y + 1) * stride,
                                     img.rgba.begin() + (wh - 1 - y) * stride);
                }
                std::vector<uint8_t> png;
                if (img.EncodePng(ww, wh, png)) {
                    for (const auto &path : pending_window_snapshots) {
                        if (WriteSnapshotFileExclusive(path, png))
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
            completed_frame = g_host.frame_index;
            if (g_host.opts.exit_at_frame && g_host.frame_index >= g_host.opts.exit_at_frame)
                exit_requested = true;
        }
    }
};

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
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return (int)c;
    if (c >= '0' && c <= '9') return (int)c;
    switch (c) {
        case ' ': return 32;
        case '\r': return 13;
        case '\t': return 9;
        case 0x1b: return 27;
        case 0x08: return 8;
        case ';': return 186;
        case '=': return 187;
        case ',': return 188;
        case '-': return 189;
        case '.': return 190;
        case '/': return 191;
        case '`': return 192;
        case '[': return 219;
        case '\\': return 220;
        case ']': return 221;
        case '\'': return 222;
        default: return 0;
    }
}

std::string WindowPrefPath() {
    const char *home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/Library/Application Support/" +
           SanitizeAppFolderName(g_host.app_name) + "/window.txt";
}

bool ReadWindowPref(int *w, int *h) {
    std::ifstream in(WindowPrefPath());
    if (!in) return false;
    int a = 0, b = 0;
    char sep = 0;
    if (!(in >> a >> sep >> b) || sep != 'x' || a < 320 || b < 180) return false;
    *w = a;
    *h = b;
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
    if (k > (g > 0 ? g : 1)) k = (g > 0 ? g : 1);
    if (k >= 1) return NSMakeSize(unit_w * k, unit_h * k);
    const double s = std::min(max_w / stage_w, max_h / stage_h);
    return NSMakeSize(std::max(320.0, std::floor(stage_w * s)),
                      std::max(180.0, std::floor(stage_h * s)));
}

void RevealOrOpenDirectoryInFinder(const std::string &dir_path, bool create_if_missing) {
    if (dir_path.empty()) return;
    std::error_code ec;
    const fs::path abs_dir = fs::absolute(fs::path(dir_path), ec).lexically_normal();
    const fs::path target = ec ? fs::path(dir_path) : abs_dir;
    if (create_if_missing) fs::create_directories(target, ec);
    if (!fs::exists(target, ec)) {
        const fs::path parent = target.parent_path();
        if (!parent.empty() && fs::exists(parent, ec)) {
            NSString *ns = [NSString stringWithUTF8String:parent.string().c_str()];
            if (ns) [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:ns]];
        }
        return;
    }
    NSString *ns = [NSString stringWithUTF8String:target.string().c_str()];
    if (ns) [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:ns]];
}

bool SaveFrameSnapshot() {
    if (!g_host.engine || !g_host.engine->ctx) return false;
    if (g_host.main_window && [[g_host.main_window contentView] isKindOfClass:[NSOpenGLView class]]) {
        [[(NSOpenGLView *)[g_host.main_window contentView] openGLContext] makeCurrentContext];
    }
    SnapshotImage image;
    std::vector<uint8_t> png;
    if (!g_host.engine->ctx->compositor().Snapshot(image) ||
        !image.EncodePng(image.width, image.height, png)) {
        return false;
    }

    const std::string primary_dir = ResolveScreenshotDir(g_host.app_name);
    std::string used_dir = primary_dir;
    std::string path;
    if (!SaveTimestampedScreenshot(primary_dir, "artemis", png, path)) {
        used_dir = "/tmp";
        if (!SaveTimestampedScreenshot(used_dir, "artemis", png, path)) {
            return false;
        }
    }
    Log(kLogInfo, "mac host: snapshot saved -> " + path);
    g_host.engine->ctx->compositor().DumpLayers("snapshot-key");

    // Also save the presented framebuffer to aid blit diagnosis.
    const int ww = (int)g_host.engine->fb_w, wh = (int)g_host.engine->fb_h;
    if (ww > 0 && wh > 0) {
        std::vector<uint8_t> rgba((size_t)ww * (size_t)wh * 4u, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, ww, wh, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        const size_t stride = (size_t)ww * 4u;
        for (int y = 0; y < wh / 2; ++y) {
            std::swap_ranges(rgba.begin() + y * stride, rgba.begin() + (y + 1) * stride,
                             rgba.begin() + (wh - 1 - y) * stride);
        }
        SnapshotImage win;
        win.width = ww;
        win.height = wh;
        win.rgba = std::move(rgba);
        std::vector<uint8_t> png2;
        std::string wpath;
        if (win.EncodePng(ww, wh, png2) &&
            SaveTimestampedScreenshot(used_dir, "artemis-window", png2, wpath)) {
            Log(kLogInfo, "mac host: window snapshot saved -> " + wpath);
        }
    }
    return true;
}

} // namespace

// ---- Native Finder Game Directory / .pfs Picker Delegate ----------------
@interface ArctGameOpenPanelDelegate : NSObject <NSOpenSavePanelDelegate>
@end

@implementation ArctGameOpenPanelDelegate
- (BOOL)panel:(id)sender shouldEnableURL:(NSURL *)url {
    (void)sender;
    if (!url) return NO;
    NSNumber *is_pkg = nil;
    if ([url getResourceValue:&is_pkg forKey:NSURLIsPackageKey error:nil] &&
        [is_pkg boolValue]) {
        return NO;
    }
    NSNumber *is_dir = nil;
    if ([url getResourceValue:&is_dir forKey:NSURLIsDirectoryKey error:nil] &&
        [is_dir boolValue]) {
        return YES;
    }
    NSString *ext = [[url pathExtension] lowercaseString];
    return [ext isEqualToString:@"pfs"];
}
@end

static bool PromptUserForGamePath(std::string &chosen_path_out,
                                  const std::string &prompt_message) {
    EnsureCocoaAppForModalUI();
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    ArctGameOpenPanelDelegate *panel_delegate = [[ArctGameOpenPanelDelegate alloc] init];
    [panel setDelegate:panel_delegate];
    [panel setCanChooseDirectories:YES];
    [panel setCanChooseFiles:YES];
    [panel setAllowsMultipleSelection:NO];
    [panel setTitle:@"选择 Artemis 游戏目录或 .pfs 封包"];
    NSString *msg = [NSString stringWithUTF8String:prompt_message.c_str()];
    [panel setMessage:msg ?: @"请选择包含 .pfs 封包或 system.ini 的游戏目录，或直接选择主 .pfs 文件。"];
    [panel setPrompt:@"打开游戏"];
    const NSModalResponse resp = [panel runModal];
    NSURL *chosen_url = (resp == NSModalResponseOK) ? [panel URL] : nil;
    [panel setDelegate:nil];
#if !__has_feature(objc_arc)
    [panel_delegate release];
#endif
    if (chosen_url) {
        NSString *p = [chosen_url path];
        if (p && [p length] > 0) {
            chosen_path_out = [p UTF8String];
            return true;
        }
    }
    return false;
}

static bool PromptMissingGameDirectoryAlert(const std::string &missing_path) {
    EnsureCocoaAppForModalUI();
    NSAlert *alert = [[NSAlert alloc] init];
#if !__has_feature(objc_arc)
    [alert autorelease];
#endif
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = @"找不到游戏数据目录";
    NSString *path_str = Utf8ToNSString(missing_path);
    NSString *info = [NSString
        stringWithFormat:@"未能找到以下游戏路径：\n%@\n\n如果游戏文件夹已移动，请点击“重新定位游戏…”选择新的游戏目录或 .pfs 封包。",
                         path_str];
    alert.informativeText = info ?: @"游戏目录不存在，请重新定位。";
    [alert addButtonWithTitle:@"重新定位游戏…"];
    [alert addButtonWithTitle:@"退出"];
    return [alert runModal] == NSAlertFirstButtonReturn;
}

static bool PromptOpenFailedAlert(const std::string &failed_path) {
    EnsureCocoaAppForModalUI();
    NSAlert *alert = [[NSAlert alloc] init];
#if !__has_feature(objc_arc)
    [alert autorelease];
#endif
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = @"无法打开所选游戏";
    NSString *path_str = Utf8ToNSString(failed_path);
    NSString *info = [NSString
        stringWithFormat:@"无法在以下路径找到有效的 Artemis 封包（.pfs）或 system.ini：\n%@",
                         path_str];
    alert.informativeText = info ?: @"无法加载所选路径。";
    [alert addButtonWithTitle:@"重新选择…"];
    [alert addButtonWithTitle:@"退出"];
    return [alert runModal] == NSAlertFirstButtonReturn;
}

// ---------------------------------------------------------------------------

@class ArctView;

struct CVDisplayLinkState {
#if __has_feature(objc_arc)
    __weak ArctView *view = nil; // weak under ARC: zero retain cycle, auto-zeroed on dealloc
#else
    ArctView *view = nil;        // touched only on main thread while active == true
#endif
    std::atomic<bool> active{false};
    std::atomic<bool> tick_pending{false};
};

@interface ArctView : NSOpenGLView {
@private
    std::atomic<bool> frame_loop_active_;
    CGFloat wheel_accum_;
    int wheel_dir_;
    NSEventModifierFlags mod_flags_;
    NSTimer *timer_;
    id ca_display_link_;
    CVDisplayLinkRef cv_display_link_;
    std::shared_ptr<CVDisplayLinkState> *cv_callback_ctx_;
    VSyncFramePacer pacer_;
}
- (void)releaseModifiers;
- (void)startFrameLoopWithAutomation:(BOOL)automation;
- (void)stopFrameLoop;
- (void)resetFramePacer;
- (void)updateDisplayLinkScreen;
- (void)tickFrame;
- (void)handleCVDisplayLinkTimestamp:(double)ts;
@end

static CVReturn ArctCVDisplayLinkCallback(CVDisplayLinkRef displayLink,
                                          const CVTimeStamp *inNow,
                                          const CVTimeStamp *inOutputTime,
                                          CVOptionFlags flagsIn,
                                          CVOptionFlags *flagsOut,
                                          void *displayLinkContext) {
    (void)displayLink;
    (void)inNow;
    (void)flagsIn;
    (void)flagsOut;
    auto *holder = static_cast<std::shared_ptr<CVDisplayLinkState> *>(displayLinkContext);
    if (!holder || !*holder) return kCVReturnSuccess;
    std::shared_ptr<CVDisplayLinkState> state = *holder;
    if (!state->active.load(std::memory_order_acquire)) return kCVReturnSuccess;
    if (state->tick_pending.exchange(true, std::memory_order_acq_rel))
        return kCVReturnSuccess;
    double ts = CACurrentMediaTime();
    if (inOutputTime && inOutputTime->videoTimeScale > 0) {
        ts = static_cast<double>(inOutputTime->videoTime) /
             static_cast<double>(inOutputTime->videoTimeScale);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        state->tick_pending.store(false, std::memory_order_release);
        ArctView *strong_view = state->view;
        if (!state->active.load(std::memory_order_acquire) || !strong_view) return;
        [strong_view handleCVDisplayLinkTimestamp:ts];
    });
    return kCVReturnSuccess;
}

@implementation ArctView

- (instancetype)initWithFrame:(NSRect)frameRect pixelFormat:(NSOpenGLPixelFormat *)format {
    self = [super initWithFrame:frameRect pixelFormat:format];
    if (self) {
        wheel_accum_ = 0;
        wheel_dir_ = 0;
        mod_flags_ = 0;
        timer_ = nil;
        ca_display_link_ = nil;
        cv_display_link_ = nullptr;
        cv_callback_ctx_ = nullptr;
        frame_loop_active_.store(false);
    }
    return self;
}

- (void)dealloc {
    [self stopFrameLoop];
#if !__has_feature(objc_arc)
    [super dealloc];
#endif
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder { return YES; }

- (void)prepareOpenGL {
    [super prepareOpenGL];
    GLint one = 1;
    [[self openGLContext] setValues:&one
                       forParameter:NSOpenGLContextParameterSwapInterval];
}

- (void)startFrameLoopWithAutomation:(BOOL)automation {
    [self stopFrameLoop];
    pacer_.Reset();
    frame_loop_active_.store(true);

    if (automation) {
        timer_ = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                         target:self
                                       selector:@selector(onTimerTick:)
                                       userInfo:nil
                                        repeats:YES];
#if !__has_feature(objc_arc)
        [timer_ retain];
#endif
        [[NSRunLoop currentRunLoop] addTimer:timer_ forMode:NSRunLoopCommonModes];
        Log(kLogInfo, "mac host: frame scheduler = NSTimer (deterministic automation mode)");
        return;
    }

#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_14_0
    if (@available(macOS 14.0, *)) {
        if ([self respondsToSelector:@selector(displayLinkWithTarget:selector:)]) {
            CADisplayLink *link = [self displayLinkWithTarget:self
                                                     selector:@selector(onCADisplayLink:)];
            if (link) {
                link.preferredFrameRateRange = CAFrameRateRangeMake(60.0f, 60.0f, 60.0f);
                [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
                ca_display_link_ = link;
#if !__has_feature(objc_arc)
                [ca_display_link_ retain];
#endif
                Log(kLogInfo, "mac host: frame scheduler = CADisplayLink (60fps paced)");
                return;
            }
        }
    }
#endif

    if (CVDisplayLinkCreateWithActiveCGDisplays(&cv_display_link_) == kCVReturnSuccess &&
        cv_display_link_) {
        auto state = std::make_shared<CVDisplayLinkState>();
        state->view = self;
        state->active.store(true, std::memory_order_release);
        cv_callback_ctx_ = new std::shared_ptr<CVDisplayLinkState>(std::move(state));
        if (CVDisplayLinkSetOutputCallback(cv_display_link_, ArctCVDisplayLinkCallback,
                                           cv_callback_ctx_) == kCVReturnSuccess) {
            [self updateDisplayLinkScreen];
            if (CVDisplayLinkStart(cv_display_link_) == kCVReturnSuccess) {
                Log(kLogInfo, "mac host: frame scheduler = CVDisplayLink (60fps paced)");
                return;
            }
        }
        (*cv_callback_ctx_)->active.store(false, std::memory_order_release);
        (*cv_callback_ctx_)->view = nil;
        CVDisplayLinkRelease(cv_display_link_);
        cv_display_link_ = nullptr;
        delete cv_callback_ctx_;
        cv_callback_ctx_ = nullptr;
    }

    timer_ = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                     target:self
                                   selector:@selector(onTimerTick:)
                                   userInfo:nil
                                    repeats:YES];
#if !__has_feature(objc_arc)
    [timer_ retain];
#endif
    [[NSRunLoop currentRunLoop] addTimer:timer_ forMode:NSRunLoopCommonModes];
    Log(kLogInfo, "mac host: frame scheduler = NSTimer (fallback)");
}

- (void)stopFrameLoop {
    frame_loop_active_.store(false);
    if (timer_) {
        [timer_ invalidate];
#if !__has_feature(objc_arc)
        [timer_ release];
#endif
        timer_ = nil;
    }
#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_14_0
    if (ca_display_link_) {
        if (@available(macOS 14.0, *)) {
            [(CADisplayLink *)ca_display_link_ invalidate];
        }
#if !__has_feature(objc_arc)
        [ca_display_link_ release];
#endif
        ca_display_link_ = nil;
    }
#endif
    if (cv_callback_ctx_ && *cv_callback_ctx_) {
        // Clear view and active synchronously on main thread before stopping
        // CVDisplayLink so any already-queued main-queue block becomes a no-op.
        (*cv_callback_ctx_)->active.store(false, std::memory_order_release);
        (*cv_callback_ctx_)->view = nil;
    }
    if (cv_display_link_) {
        CVDisplayLinkStop(cv_display_link_);
        CVDisplayLinkRelease(cv_display_link_);
        cv_display_link_ = nullptr;
    }
    if (cv_callback_ctx_) {
        delete cv_callback_ctx_;
        cv_callback_ctx_ = nullptr;
    }
}

- (void)resetFramePacer {
    pacer_.Reset();
}

- (void)updateDisplayLinkScreen {
    if (!cv_display_link_) return;
    NSOpenGLContext *ctx = [self openGLContext];
    NSOpenGLPixelFormat *pf = [self pixelFormat];
    if (ctx && pf) {
        CVDisplayLinkSetCurrentCGDisplayFromOpenGLContext(
            cv_display_link_, [ctx CGLContextObj], [pf CGLPixelFormatObj]);
    }
}

- (void)onTimerTick:(NSTimer *)timer {
    (void)timer;
    [self tickFrame];
}

#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_14_0
- (void)onCADisplayLink:(CADisplayLink *)link API_AVAILABLE(macos(14.0)) {
    if (!frame_loop_active_.load()) return;
    const double ts = link.targetTimestamp > 0.0 ? link.targetTimestamp : CACurrentMediaTime();
    if (!pacer_.ShouldStep(ts)) return;
    [self tickFrame];
}
#endif

- (void)handleCVDisplayLinkTimestamp:(double)ts {
    if (!frame_loop_active_.load(std::memory_order_acquire)) return;
    if (pacer_.ShouldStep(ts)) {
        [self tickFrame];
    }
}

- (void)tickFrame {
    if (!g_host.engine || !frame_loop_active_.load()) return;
    if (g_host.dialog_open) return;
    [[self openGLContext] makeCurrentContext];
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        [[self openGLContext] update];
    }
    const NSRect bounds = [self bounds];
    const NSRect backing = [self convertRectToBacking:bounds];
    static const bool frame_trace = std::getenv("ARTC_FRAME_TRACE") != nullptr;
    const auto tick_start = frame_trace ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
    g_host.engine->Tick((float)backing.size.width, (float)backing.size.height,
                        (float)bounds.size.width, (float)bounds.size.height);
    if (frame_trace) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - tick_start)
                            .count();
        if (ms >= 40) Log(kLogInfo, "slow-tick: " + std::to_string((long long)ms) + " ms");
    }
    // Redraw gate (revision_): flush only when Present() actually rendered.
    if (g_host.engine->Presented() && !g_host.opts.no_present) {
        [[self openGLContext] flushBuffer];
    }
    if (g_host.engine->exit_requested) {
        g_host.engine->FinishAcceptance();
        [self stopFrameLoop];
        if (g_host.opts.exit_at_frame || g_host.engine->exit_code) {
            [NSApp stop:nil];
            [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                location:NSZeroPoint
                                           modifierFlags:0
                                               timestamp:0
                                            windowNumber:0
                                                 context:nil
                                                 subtype:0
                                                   data1:0
                                                   data2:0]
                     atStart:NO];
        } else {
            [NSApp terminate:nil];
        }
    }
}

- (void)sendPointer:(NSEvent *)event down:(BOOL)down move:(BOOL)move {
    if (!g_host.engine) return;
    const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    g_host.engine->Pointer((float)p.x, (float)p.y, move, down);
}

- (void)mouseDown:(NSEvent *)event { [self sendPointer:event down:YES move:NO]; }
- (void)mouseUp:(NSEvent *)event { [self sendPointer:event down:NO move:NO]; }
- (void)mouseDragged:(NSEvent *)event { [self sendPointer:event down:YES move:YES]; }
- (void)mouseMoved:(NSEvent *)event { [self sendPointer:event down:NO move:YES]; }

- (void)rightMouseDown:(NSEvent *)event { (void)event; if (g_host.engine) g_host.engine->Key(2, true); }
- (void)rightMouseUp:(NSEvent *)event { (void)event; if (g_host.engine) g_host.engine->Key(2, false); }
- (void)otherMouseDown:(NSEvent *)event { (void)event; if (g_host.engine) g_host.engine->Key(4, true); }
- (void)otherMouseUp:(NSEvent *)event { (void)event; if (g_host.engine) g_host.engine->Key(4, false); }

- (void)scrollWheel:(NSEvent *)event {
    if (!g_host.engine) return;
    if (event.momentumPhase != NSEventPhaseNone) return;
    const bool precise = event.hasPreciseScrollingDeltas;
    const CGFloat dy = precise ? event.scrollingDeltaY / 10.0 : event.scrollingDeltaY;
    if (dy == 0) return;
    wheel_accum_ += dy;
    const int dir = wheel_accum_ > 0 ? 1 : -1;
    if (dir != wheel_dir_) { wheel_accum_ = dy; wheel_dir_ = dir; }
    while (std::abs(wheel_accum_) >= 1.0) {
        const int key = wheel_dir_ > 0 ? kKeyWheelUp : kKeyWheelDown;
        g_host.engine->Key(key, true);
        g_host.engine->Key(key, false);
        wheel_accum_ -= wheel_dir_;
    }
}

- (void)menuSnapshot:(id)sender {
    (void)sender;
    if (!SaveFrameSnapshot()) Log(kLogError, "mac host: menu snapshot failed");
}

- (void)keyDown:(NSEvent *)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) return;
    if (event.keyCode == 103) { [self.window toggleFullScreen:nil]; return; }
    static const bool f12_snapshot = EnvFlagOne("ARTC_F12_SNAPSHOT");
    if (f12_snapshot && event.keyCode == 111) {
        if (!SaveFrameSnapshot()) Log(kLogError, "mac host: F12 snapshot failed");
        return;
    }
    const int key = KeyCodeForEvent(event);
    if (key > 0 && g_host.engine) g_host.engine->Key(key, true);
}

- (void)keyUp:(NSEvent *)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) return;
    const int key = KeyCodeForEvent(event);
    if (key > 0 && g_host.engine) g_host.engine->Key(key, false);
}

- (void)flagsChanged:(NSEvent *)event {
    if (!g_host.engine) return;
    constexpr NSEventModifierFlags kTrackedMask =
        NSEventModifierFlagShift | NSEventModifierFlagControl | NSEventModifierFlagOption;
    const NSEventModifierFlags raw = [event modifierFlags];
    const NSEventModifierFlags effective =
        (raw & NSEventModifierFlagCommand) ? 0 : (raw & kTrackedMask);
    static const struct { NSEventModifierFlags mask; int vk; } kMods[] = {
        {NSEventModifierFlagShift, kKeyShift},
        {NSEventModifierFlagControl, kKeyControl},
        {NSEventModifierFlagOption, kKeyAlt},
    };
    for (const auto &m : kMods) {
        const bool was = (mod_flags_ & m.mask) != 0;
        const bool now = (effective & m.mask) != 0;
        if (was != now) g_host.engine->Key(m.vk, now);
    }
    mod_flags_ = effective;
}

- (void)releaseModifiers {
    if (!g_host.engine || !mod_flags_) return;
    if (mod_flags_ & NSEventModifierFlagShift) g_host.engine->Key(kKeyShift, false);
    if (mod_flags_ & NSEventModifierFlagControl) g_host.engine->Key(kKeyControl, false);
    if (mod_flags_ & NSEventModifierFlagOption) g_host.engine->Key(kKeyAlt, false);
    mod_flags_ = 0;
}

@end

// ---------------------------------------------------------------------------

@interface ArctAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation ArctAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    if (g_host.engine && g_host.opts.exit_at_frame) {
        g_host.engine->FinishAcceptance();
        [app stop:nil];
        [app postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                          location:NSZeroPoint
                                     modifierFlags:0
                                         timestamp:0
                                      windowNumber:0
                                           context:nil
                                           subtype:0
                                             data1:0
                                             data2:0]
               atStart:NO];
        return NSTerminateCancel;
    }
    return NSTerminateNow;
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    if (g_host.main_window && [[g_host.main_window contentView] isKindOfClass:[ArctView class]]) {
        [(ArctView *)[g_host.main_window contentView] stopFrameLoop];
    }
    g_host.gamepad.Stop();
}

- (void)menuSnapshot:(id)sender {
    (void)sender;
    if (!SaveFrameSnapshot()) Log(kLogError, "mac host: menu snapshot failed");
}

- (void)menuOpenSaveFolder:(id)sender {
    (void)sender;
    if (!g_host.engine || !g_host.engine->ctx) return;
    const std::string dir = g_host.engine->ctx->saveDir();
    if (!dir.empty()) RevealOrOpenDirectoryInFinder(dir, true);
}

- (void)menuOpenScreenshotFolder:(id)sender {
    (void)sender;
    RevealOrOpenDirectoryInFinder(ResolveScreenshotDir(g_host.app_name), true);
}

- (void)windowDidEndLiveResize:(NSNotification *)notification {
    NSWindow *w = [notification object];
    if (!w) return;
    const NSSize content = [[w contentView] frame].size;
    WriteWindowPref((int)std::lround(content.width), (int)std::lround(content.height));
    Log(kLogInfo, "mac host: window size " + std::to_string((long long)content.width) + "x" +
                      std::to_string((long long)content.height) + " remembered");
}

- (void)windowDidChangeScreen:(NSNotification *)notification {
    (void)notification;
    if (g_host.main_window && [[g_host.main_window contentView] isKindOfClass:[ArctView class]]) {
        ArctView *view = (ArctView *)[g_host.main_window contentView];
        [view resetFramePacer];
        [view updateDisplayLinkScreen];
    }
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    if (g_host.engine && g_host.engine->ctx && g_host.engine->ctx->has_lua() &&
        g_host.engine->ctx->lua().NotifyWindowButton(0))
        return NO;
    return YES;
}

- (void)windowWillClose:(NSNotification *)notification {
    NSWindow *w = [notification object];
    if (w && w == g_host.main_window) {
        if ([[w contentView] isKindOfClass:[ArctView class]]) {
            [(ArctView *)[w contentView] stopFrameLoop];
        }
        g_host.gamepad.ReleaseAll();
        g_host.main_window = nil;
    }
}

- (void)windowDidMiniaturize:(NSNotification *)notification {
    (void)notification;
    if (g_host.engine && g_host.engine->ctx && g_host.engine->ctx->has_lua())
        g_host.engine->ctx->lua().NotifyWindowButton(2);
}

- (void)windowDidDeminiaturize:(NSNotification *)notification {
    (void)notification;
    if (g_host.engine && g_host.engine->ctx && g_host.engine->ctx->has_lua())
        g_host.engine->ctx->lua().NotifyWindowButton(1);
}

- (void)windowDidResignKey:(NSNotification *)notification {
    (void)notification;
    if (g_host.main_window && [[g_host.main_window contentView] isKindOfClass:[ArctView class]])
        [(ArctView *)[g_host.main_window contentView] releaseModifiers];
    g_host.gamepad.ReleaseAll();
    if (g_host.engine && g_host.engine->ctx && g_host.engine->ctx->has_lua())
        g_host.engine->ctx->lua().SetAvoid(true);
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
    (void)notification;
    if (g_host.engine && g_host.engine->ctx && g_host.engine->ctx->has_lua())
        g_host.engine->ctx->lua().SetAvoid(false);
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app {
    (void)app;
    return YES;
}
@end

static void BuildMainMenuBar() {
    NSMenu *menubar = [[NSMenu alloc] init];

    // App menu
    NSMenuItem *app_item = [[NSMenuItem alloc] init];
    [menubar addItem:app_item];
    NSMenu *app_menu = [[NSMenu alloc] initWithTitle:AppNameString()];
    NSMenuItem *hide_item =
        [app_menu addItemWithTitle:[@"Hide " stringByAppendingString:AppNameString()]
                            action:@selector(hide:)
                     keyEquivalent:@"h"];
    [hide_item setTarget:NSApp];
    NSMenuItem *hide_others = [app_menu addItemWithTitle:@"Hide Others"
                                                  action:@selector(hideOtherApplications:)
                                           keyEquivalent:@"h"];
    [hide_others setKeyEquivalentModifierMask:(NSEventModifierFlagOption |
                                               NSEventModifierFlagCommand)];
    [hide_others setTarget:NSApp];
    NSMenuItem *show_all = [app_menu addItemWithTitle:@"Show All"
                                               action:@selector(unhideAllApplications:)
                                        keyEquivalent:@""];
    [show_all setTarget:NSApp];
    [app_menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *quit_item =
        [app_menu addItemWithTitle:[@"Quit " stringByAppendingString:AppNameString()]
                            action:@selector(terminate:)
                     keyEquivalent:@"q"];
    [quit_item setTarget:NSApp];
    [app_item setSubmenu:app_menu];

    // View menu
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

    // Window menu
    NSMenuItem *window_item = [[NSMenuItem alloc] init];
    [menubar addItem:window_item];
    NSMenu *window_menu = [[NSMenu alloc] initWithTitle:@"Window"];
    [window_menu addItemWithTitle:@"Minimize"
                           action:@selector(performMiniaturize:)
                    keyEquivalent:@"m"];
    [window_menu addItemWithTitle:@"Zoom"
                           action:@selector(performZoom:)
                    keyEquivalent:@""];
    [window_menu addItem:[NSMenuItem separatorItem]];
    [window_menu addItemWithTitle:@"在 Finder 中打开存档目录"
                           action:@selector(menuOpenSaveFolder:)
                    keyEquivalent:@""];
    [window_menu addItemWithTitle:@"在 Finder 中打开截图目录"
                           action:@selector(menuOpenScreenshotFolder:)
                    keyEquivalent:@""];
    [window_item setSubmenu:window_menu];

    [NSApp setMainMenu:menubar];
    [NSApp setWindowsMenu:window_menu];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        std::string parse_err;
        const ParseArgsStatus parse_status =
            ParseMacHostArgs(argc, argv, g_host.opts, parse_err);
        if (parse_status == ParseArgsStatus::kHelp) {
            PrintMacHostUsage(stderr);
            return 0;
        }
        if (parse_status == ParseArgsStatus::kError) {
            std::fprintf(stderr, "artemis-mac: %s\n", parse_err.c_str());
            return 2;
        }

        const bool interactive =
            IsInteractiveGuiSession(g_host.opts, QueryInteractiveSessionEnv());
        const std::string initial_app_name = ResolveInitialAppName(g_host.opts);
        const std::string game_dir_pref_path = ResolveGameDirPrefPath(initial_app_name);

        auto engine = std::make_unique<Engine>();
        GameLaunchCallbacks launch_cbs;
        launch_cbs.try_open = [&](const std::string &path) -> bool {
            std::string resolved_save_dir = g_host.opts.save_dir;
            if (resolved_save_dir.empty()) {
                std::error_code ec;
                std::error_code kind;
                const auto game_dir = fs::is_directory(fs::path(path), kind)
                                          ? fs::path(path)
                                          : fs::path(path).parent_path();
                const auto candidate = game_dir / "savedata";
                if (fs::is_directory(candidate, ec)) resolved_save_dir = candidate.string();
            }
            return engine->Open(path, g_host.opts.os, resolved_save_dir);
        };
        launch_cbs.confirm_missing_dir = [](const std::string &missing_path) -> bool {
            return PromptMissingGameDirectoryAlert(missing_path);
        };
        launch_cbs.confirm_open_failed = [](const std::string &failed_path) -> bool {
            return PromptOpenFailedAlert(failed_path);
        };
        launch_cbs.prompt_game_path = [](std::string &chosen_out,
                                         const std::string &prompt_msg) -> bool {
            return PromptUserForGamePath(chosen_out, prompt_msg);
        };

        const GameLaunchResult launch_result = ResolveAndOpenGamePath(
            g_host.opts, interactive, game_dir_pref_path, launch_cbs);
        if (launch_result.status == GameLaunchStatus::kUsageError) {
            PrintMacHostUsage(stderr);
            return 2;
        }
        if (launch_result.status == GameLaunchStatus::kCanceled) {
            Log(kLogInfo, "mac host: game selection canceled");
            return 0;
        }
        if (launch_result.status != GameLaunchStatus::kOpened) {
            if (!launch_result.error_message.empty()) {
                std::fprintf(stderr, "artemis-mac: %s\n", launch_result.error_message.c_str());
            }
            if (!interactive) {
                engine->exit_code = 1;
                engine->FinishAcceptance();
            }
            return 1;
        }
        g_host.opts.game_path = launch_result.opened_path;
        g_host.engine = engine.get();

        // Window/menu titles and preference folders follow:
        // --app-name > ARTC_APP_NAME > system.ini TITLE > dir/pack name.
        if (!g_host.opts.app_name_arg.empty()) {
            g_host.app_name = g_host.opts.app_name_arg;
        } else if (const char *app = std::getenv("ARTC_APP_NAME"); app && *app) {
            g_host.app_name = app;
        } else if (!engine->ctx->title().empty()) {
            g_host.app_name = engine->ctx->title();
        } else {
            const fs::path gp(g_host.opts.game_path);
            std::string base = gp.filename().string();
            if (base.empty()) base = gp.parent_path().filename().string();
            if (base.size() > 4) {
                std::string ext = base.substr(base.size() - 4);
                for (char &c : ext) c = (char)std::tolower((unsigned char)c);
                if (ext == ".pfs") base.resize(base.size() - 4);
            }
            if (!base.empty() && base != "." && base != "/") g_host.app_name = base;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        BuildMainMenuBar();
        ArctAppDelegate *delegate = [[ArctAppDelegate alloc] init];
        [NSApp setDelegate:delegate];

        NSSize content = FitStageToScreen(engine->stage_w, engine->stage_h);
        {
            int want_w = 0, want_h = 0;
            const bool asked = g_host.opts.window_size.first > 0;
            if (asked ? (want_w = g_host.opts.window_size.first,
                         want_h = g_host.opts.window_size.second, true)
                      : ReadWindowPref(&want_w, &want_h)) {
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
            const char *primary = (g_host.opts.os == "windows") ? "WINDOWS" : "ANDROID";
            const char *secondary = (g_host.opts.os == "windows") ? "ANDROID" : "WINDOWS";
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
        NSWindow *window = [[NSWindow alloc] initWithContentRect:frame
                                                       styleMask:style
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        [window setReleasedWhenClosed:NO];
        [window setTitle:AppNameString()];
        g_host.main_window = window;
        [window setDelegate:delegate];
        if (fixed_aspect)
            [window setContentAspectRatio:NSMakeSize(engine->stage_w, engine->stage_h)];
        [window setContentMinSize:NSMakeSize(
            320.0, std::max(180.0, 320.0 * engine->stage_h / engine->stage_w))];

        NSOpenGLPixelFormatAttribute attrs[] = {
            NSOpenGLPFADoubleBuffer,
            NSOpenGLPFAAccelerated,
            NSOpenGLPFAColorSize, 24,
            NSOpenGLPFAAlphaSize, 8,
            NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core,
            0};
        NSOpenGLPixelFormat *pixel_format =
            [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
        if (!pixel_format) {
            Log(kLogError, "mac host: failed to create OpenGL 4.1 Core pixel format");
            g_host.engine = nullptr;
            g_host.main_window = nil;
            return 1;
        }
        ArctView *view = [[ArctView alloc] initWithFrame:frame pixelFormat:pixel_format];
        [window setContentView:view];
        [window makeFirstResponder:view];
        [window center];
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [window setAcceptsMouseMovedEvents:YES];

        if (!g_host.opts.HasAutomationMode()) {
            g_host.gamepad.Start(
                [](int vk, bool down) {
                    if (g_host.engine) g_host.engine->Key(vk, down);
                },
                []() -> bool {
                    return g_host.main_window != nil && [g_host.main_window isKeyWindow] &&
                           !g_host.dialog_open;
                });
        }

        [view startFrameLoopWithAutomation:(g_host.opts.HasAutomationMode() ? YES : NO)];
        [NSApp run];
        [view stopFrameLoop];
        g_host.gamepad.Stop();
        ShutdownMacHostBridge();
        [[view openGLContext] makeCurrentContext];
        engine->FinishAcceptance();
        const int exit_code = engine->exit_code;
        g_host.engine = nullptr;
        g_host.main_window = nil;
        engine.reset();
        return exit_code;
    }
    return 0;
}
