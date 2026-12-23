// mac_host_logic_regressions.cpp — synthetic unit tests for modular macOS host
// helpers (CLI parsing & -psn_* filtering, GameController key-state reducer &
// deadzone hysteresis, 60/120/144Hz VSync frame pacer, and collision-safe
// millisecond screenshot saving). Runs cross-platform with zero Cocoa runtime.

#include "host/mac_dev_script.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void TestCliParsingAndPsnFiltering() {
    using namespace artc::host;

    // 1. Finder -psn_* only (no game path): parses cleanly with launched_from_finder=true.
    {
        const char *argv[] = {"artemis-mac", "-psn_0_1234567"};
        MacHostOptions opts;
        std::string err;
        const auto st = ParseMacHostArgs(2, argv, opts, err);
        Check(st == ParseArgsStatus::kOk, "Finder -psn_* only parses as kOk");
        Check(opts.launched_from_finder, "Finder -psn_* sets launched_from_finder");
        Check(opts.game_path.empty(), "Finder -psn_* leaves game_path empty for NSOpenPanel");
        Check(!opts.HasAutomationMode(), "Finder -psn_* is not automation mode");
    }

    // 2. --help returns kHelp regardless of -psn_*.
    {
        const char *argv[] = {"artemis-mac", "-psn_0_9", "--help"};
        MacHostOptions opts;
        std::string err;
        const auto st = ParseMacHostArgs(3, argv, opts, err);
        Check(st == ParseArgsStatus::kHelp && opts.show_help, "--help returns kHelp");
    }

    // 3. --missing-game-dir + --os windows (delegated by .app launcher).
    {
        const char *argv[] = {"artemis-mac", "--missing-game-dir", "/missing/path", "--os", "windows"};
        MacHostOptions opts;
        std::string err;
        const auto st = ParseMacHostArgs(5, argv, opts, err);
        Check(st == ParseArgsStatus::kOk, "--missing-game-dir parses cleanly");
        Check(opts.game_path.empty() && opts.missing_game_dir == "/missing/path",
              "--missing-game-dir stores missing path");
        Check(opts.os == "windows", "--os preserved alongside --missing-game-dir");
    }

    // 4. Full scripted dev options preserve deterministic automation contract.
    {
        const auto snap = (std::filesystem::temp_directory_path() / "artc_host_logic_nonexistent.png").string();
        std::filesystem::remove(snap);
        const std::string snap_arg = snap + "@10";
        const char *argv[] = {
            "artemis-mac", "/game/dir", "--os", "android", "--window", "1280x720",
            "--frames", "20", "--tap", "100,200@5", "--key", "13@6",
            "--snapshot", snap_arg.c_str()
        };
        MacHostOptions opts;
        std::string err;
        const auto st = ParseMacHostArgs(14, argv, opts, err);
        Check(st == ParseArgsStatus::kOk, "full automation CLI parses cleanly");
        Check(opts.HasAutomationMode(), "automation flags engage HasAutomationMode");
        Check(opts.game_path == "/game/dir" && opts.os == "android", "game path & os");
        Check(opts.window_size == std::make_pair(1280, 720), "--window parsed");
        Check(opts.exit_at_frame == 20, "--frames parsed");
        Check(opts.taps.size() == 1 && opts.taps[0].frame == 5, "--tap parsed");
        Check(opts.keys.size() == 1 && opts.keys[0].key == 13, "--key parsed");
        Check(opts.snapshots.size() == 1 && opts.snapshot_requests.size() == 1, "--snapshot parsed");
    }

    // 5. Invalid options / tap-after-exit-frame rejected cleanly.
    {
        const char *bad1[] = {"artemis-mac", "--bogus-flag"};
        MacHostOptions opts;
        std::string err;
        Check(ParseMacHostArgs(2, bad1, opts, err) == ParseArgsStatus::kError,
              "unknown option returns kError");

        const char *bad2[] = {"artemis-mac", "/game", "--frames", "10", "--tap", "10,10@11"};
        Check(ParseMacHostArgs(6, bad2, opts, err) == ParseArgsStatus::kError,
              "tap after exit frame returns kError");

        const char *bad3[] = {"artemis-mac", "/game", "--window", "100x100"};
        Check(ParseMacHostArgs(4, bad3, opts, err) == ParseArgsStatus::kError,
              "undersized --window returns kError");
    }
}

void TestInteractiveGuiSessionDetection() {
    using namespace artc::host;

    // 1. Finder -psn_* missing-game-dir handoff via Contents/MacOS/run:
    //    run strips -psn_* and exports ARTC_LAUNCHED_FROM_FINDER=1 with no XPC/TTY.
    {
        const char *argv[] = {"artemis-mac", "--missing-game-dir", "/missing/game",
                              "--os", "windows"};
        MacHostOptions opts;
        std::string err;
        Check(ParseMacHostArgs(5, argv, opts, err) == ParseArgsStatus::kOk,
              "handoff argv parses cleanly");
        Check(!opts.launched_from_finder,
              "stripped -psn_* leaves opts.launched_from_finder false");

        InteractiveSessionEnv env;
        env.launched_from_finder_env = true;
        Check(IsInteractiveGuiSession(opts, env),
              "ARTC_LAUNCHED_FROM_FINDER=1 enables interactive GUI session without XPC/TTY");

        // ARTC_NONINTERACTIVE, CI, and automation flags must still override Finder handoff.
        InteractiveSessionEnv env_nonint = env;
        env_nonint.noninteractive = true;
        Check(!IsInteractiveGuiSession(opts, env_nonint),
              "ARTC_NONINTERACTIVE overrides ARTC_LAUNCHED_FROM_FINDER");

        InteractiveSessionEnv env_ci = env;
        env_ci.ci = true;
        Check(!IsInteractiveGuiSession(opts, env_ci),
              "CI overrides ARTC_LAUNCHED_FROM_FINDER");

        MacHostOptions auto_opts = opts;
        auto_opts.exit_at_frame = 5;
        Check(!IsInteractiveGuiSession(auto_opts, env),
              "automation --frames overrides ARTC_LAUNCHED_FROM_FINDER");

        MacHostOptions fixed_opts = opts;
        fixed_opts.fixed_clock = true;
        Check(!IsInteractiveGuiSession(fixed_opts, env),
              "ARTC_FIXED_CLOCK overrides ARTC_LAUNCHED_FROM_FINDER");
    }

    // 2. Direct -psn_* invocation, LaunchServices XPC, local TTY, and non-interactive paths.
    {
        MacHostOptions opts;
        InteractiveSessionEnv bare_env;
        Check(!IsInteractiveGuiSession(opts, bare_env),
              "bare non-TTY non-Finder session is non-interactive");

        MacHostOptions psn_opts;
        psn_opts.launched_from_finder = true;
        Check(IsInteractiveGuiSession(psn_opts, bare_env),
              "direct -psn_* enables interactive GUI session");

        InteractiveSessionEnv xpc_env;
        xpc_env.xpc_service_name = "application.local.artemis.demo.1234";
        Check(IsInteractiveGuiSession(opts, xpc_env),
              "XPC_SERVICE_NAME=application.* enables interactive GUI session");

        InteractiveSessionEnv xpc_zero;
        xpc_zero.xpc_service_name = "0";
        Check(!IsInteractiveGuiSession(opts, xpc_zero),
              "XPC_SERVICE_NAME=0 without TTY is non-interactive");

        InteractiveSessionEnv tty_env = xpc_zero;
        tty_env.stdin_is_tty = true;
        tty_env.stderr_is_tty = true;
        Check(IsInteractiveGuiSession(opts, tty_env),
              "local TTY without SSH is interactive");

        InteractiveSessionEnv ssh_env = tty_env;
        ssh_env.has_ssh = true;
        Check(!IsInteractiveGuiSession(opts, ssh_env),
              "SSH TTY is non-interactive");
    }

    // 3. QueryInteractiveSessionEnv honors ARTC_LAUNCHED_FROM_FINDER=1 vs 0/unset.
    {
        const char *prev = std::getenv("ARTC_LAUNCHED_FROM_FINDER");
        std::string saved = prev ? std::string(prev) : std::string();
        const bool had_prev = prev != nullptr;

        ::setenv("ARTC_LAUNCHED_FROM_FINDER", "1", 1);
        Check(QueryInteractiveSessionEnv().launched_from_finder_env,
              "QueryInteractiveSessionEnv detects ARTC_LAUNCHED_FROM_FINDER=1");

        ::setenv("ARTC_LAUNCHED_FROM_FINDER", "0", 1);
        Check(!QueryInteractiveSessionEnv().launched_from_finder_env,
              "QueryInteractiveSessionEnv treats ARTC_LAUNCHED_FROM_FINDER=0 as false");

        ::unsetenv("ARTC_LAUNCHED_FROM_FINDER");
        Check(!QueryInteractiveSessionEnv().launched_from_finder_env,
              "QueryInteractiveSessionEnv treats unset ARTC_LAUNCHED_FROM_FINDER as false");

        if (had_prev) {
            ::setenv("ARTC_LAUNCHED_FROM_FINDER", saved.c_str(), 1);
        }
    }
}

void TestGamepadReducerAndHysteresis() {
    using namespace artc::host;
    GamepadKeyReducer reducer;
    std::vector<std::pair<int, bool>> events;
    auto emit = [&](int vk, bool down) { events.emplace_back(vk, down); };

    // South (A) -> 13, East (B) -> 2, L1 -> 136, North (Y) -> 32, West (X) -> 65, Menu -> 27.
    GamepadSnapshot snap;
    snap.button_a = true;
    snap.button_b = true;
    snap.button_x = true;
    snap.button_y = true;
    snap.button_menu = true;
    snap.left_shoulder = true;
    reducer.Apply(snap, emit);
    Check(events.size() == 6, "6 button presses emitted once");
    Check(reducer.AnyKeyHeld(), "AnyKeyHeld reports true");

    // Repeated identical snapshot emits zero duplicate events.
    events.clear();
    reducer.Apply(snap, emit);
    Check(events.empty(), "steady snapshot emits zero duplicate events");

    // R2 and RB both map to VK_CONTROL (17) without premature release when one stays held.
    snap = GamepadSnapshot{};
    reducer.ReleaseAll(emit);
    events.clear();

    snap.right_trigger = 0.44f; // below press threshold 0.45
    reducer.Apply(snap, emit);
    Check(events.empty(), "R2 below 0.45 deadzone does not trigger fast-forward");

    snap.right_trigger = 0.60f;
    reducer.Apply(snap, emit);
    Check(events.size() == 1 && events[0] == std::make_pair(kKeyControl, true),
          "R2 >= 0.45 presses VK_CONTROL (17)");

    events.clear();
    snap.right_shoulder = true; // RB pressed while R2 already held
    reducer.Apply(snap, emit);
    Check(events.empty(), "pressing RB while R2 held does not emit duplicate VK_CONTROL down");

    snap.right_trigger = 0.0f; // R2 released while RB still held
    reducer.Apply(snap, emit);
    Check(events.empty(), "releasing R2 while RB held keeps VK_CONTROL active");

    snap.right_shoulder = false; // both released
    reducer.Apply(snap, emit);
    Check(events.size() == 1 && events[0] == std::make_pair(kKeyControl, false),
          "releasing both R2 and RB stops fast-forward (VK_CONTROL up)");

    // Left stick deadzone hysteresis (press >= 0.50, stay held > 0.30, release <= 0.30).
    events.clear();
    snap = GamepadSnapshot{};
    snap.stick_x = -0.49f;
    reducer.Apply(snap, emit);
    Check(events.empty(), "left stick -0.49 ignored inside deadzone");

    snap.stick_x = -0.55f;
    reducer.Apply(snap, emit);
    Check(events.size() == 1 && events[0] == std::make_pair(kKeyLeft, true),
          "left stick -0.55 engages VK_LEFT (37)");

    events.clear();
    snap.stick_x = -0.35f; // inside hysteresis band (> 0.30) -> stays held
    reducer.Apply(snap, emit);
    Check(events.empty(), "left stick -0.35 remains latched by hysteresis");

    snap.stick_x = -0.25f; // below release threshold 0.30 -> releases
    reducer.Apply(snap, emit);
    Check(events.size() == 1 && events[0] == std::make_pair(kKeyLeft, false),
          "left stick -0.25 releases VK_LEFT (37)");

    // D-Pad + stick OR-combine on Up/Down/Right, and ReleaseAll clears everything
    // (simulating windowDidResignKey).
    events.clear();
    snap = GamepadSnapshot{};
    snap.dpad_up = true;
    snap.stick_y = -0.80f; // down
    snap.right_trigger = 0.90f;
    reducer.Apply(snap, emit);
    Check(events.size() == 3, "D-Pad up + stick down + R2 emit 3 key-downs");

    events.clear();
    reducer.ReleaseAll(emit);
    Check(events.size() == 3 && !reducer.AnyKeyHeld(),
          "ReleaseAll releases all held gamepad keys and fast-forward on resign-key");
    for (const auto &ev : events) {
        Check(!ev.second, "ReleaseAll emits only key-up events");
    }
}

void TestVSyncFramePacer() {
    using namespace artc::host;

    // 1. 60Hz display: 1:1 lock (60 steps in 60 callbacks).
    {
        VSyncFramePacer pacer;
        int steps = 0;
        for (int i = 0; i < 60; ++i) {
            if (pacer.ShouldStep(i * (1.0 / 60.0))) ++steps;
        }
        Check(steps == 60, "60Hz display locks 1:1 (60/60 steps)");
    }

    // 2. 59.94Hz display: 1:1 lock (60 steps in 60 callbacks).
    {
        VSyncFramePacer pacer;
        int steps = 0;
        for (int i = 0; i < 60; ++i) {
            if (pacer.ShouldStep(i * (1.0 / 59.94))) ++steps;
        }
        Check(steps == 60, "59.94Hz display locks 1:1 (60/60 steps)");
    }

    // 3. 120Hz ProMotion display: steps every 2nd VSync (60 steps in 120 callbacks).
    {
        VSyncFramePacer pacer;
        int steps = 0;
        for (int i = 0; i < 120; ++i) {
            if (pacer.ShouldStep(i * (1.0 / 120.0))) ++steps;
        }
        Check(steps == 60, "120Hz ProMotion display paces steadily to 60fps (60/120 steps)");
    }

    // 4. High-refresh monitors (72/75/80/90/100/144/240Hz) all pace smoothly to 60fps.
    for (int hz : {72, 75, 80, 90, 100, 144, 240}) {
        VSyncFramePacer pacer;
        int steps = 0;
        for (int i = 0; i < hz * 2; ++i) {
            if (pacer.ShouldStep(i * (1.0 / hz))) ++steps;
        }
        const double fps = steps / 2.0;
        Check(fps >= 59.0 && fps <= 61.0,
              std::to_string(hz) + "Hz display paces to ~60fps (got " + std::to_string(fps) + ")");
    }

    // 5. Large sleep/wake timestamp jump triggers a single clean step, no spiral.
    {
        VSyncFramePacer pacer;
        Check(pacer.ShouldStep(1.0), "first callback steps");
        Check(pacer.ShouldStep(10.0), "post-sleep jump steps cleanly");
        Check(!pacer.ShouldStep(10.0 + 1.0 / 120.0), "120Hz cadence resumes cleanly after jump");
        Check(pacer.ShouldStep(10.0 + 2.0 / 120.0), "next 120Hz half-frame steps cleanly");
    }
}

void TestScreenshotPathsAndCollisionSafety() {
    using namespace artc::host;

    Check(SanitizeAppFolderName("My/Game:Name\\1") == "My_Game_Name_1",
          "SanitizeAppFolderName strips path separators");
    Check(SanitizeAppFolderName("...") == "Artemis",
          "SanitizeAppFolderName falls back to Artemis for dot-only names");

    const std::string def_dir = ResolveScreenshotDir("Test Novel", "", "/Users/tester");
    Check(def_dir == "/Users/tester/Library/Application Support/Test Novel/Screenshots",
          "ResolveScreenshotDir defaults to ~/Library/Application Support/<AppName>/Screenshots");

    const std::string ovr_dir = ResolveScreenshotDir("Test Novel", "/custom/shots", "/Users/tester");
    Check(ovr_dir == "/custom/shots",
          "ResolveScreenshotDir honors explicit ARTC_SCREENSHOT_DIR override");

    const auto tmp = std::filesystem::temp_directory_path() / "artc_shots_collision_test";
    std::filesystem::remove_all(tmp);

    // Burst 10 screenshots back-to-back within the same millisecond: zero overwrites!
    const std::vector<uint8_t> fake_png = {0x89, 'P', 'N', 'G', 0, 1, 2, 3};
    std::set<std::string> created;
    for (int i = 0; i < 10; ++i) {
        std::string saved;
        Check(SaveTimestampedScreenshot(tmp.string(), "artemis", fake_png, saved),
              "SaveTimestampedScreenshot succeeds in burst");
        Check(!saved.empty() && created.insert(saved).second,
              "SaveTimestampedScreenshot produces unique collision-free filenames");
        Check(std::filesystem::is_regular_file(saved), "saved screenshot file exists on disk");
    }
    Check(created.size() == 10, "all 10 burst screenshots preserved without overwriting");
    std::filesystem::remove_all(tmp);
}

} // namespace

int main() {
    TestCliParsingAndPsnFiltering();
    TestInteractiveGuiSessionDetection();
    TestGamepadReducerAndHysteresis();
    TestVSyncFramePacer();
    TestScreenshotPathsAndCollisionSafety();
    if (g_failures == 0) std::cout << "mac_host_logic_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
