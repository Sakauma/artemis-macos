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

void TestPersistedRelocatedGameDirectory() {
    using namespace artc::host;
    namespace fs = std::filesystem;

    // 1. Path resolution defaults & ARTC_GAME_DIR_PREF_PATH env override.
    {
        MacHostOptions opts;
        Check(ResolveInitialAppName(opts, "") == "Artemis",
              "ResolveInitialAppName falls back to Artemis");
        Check(ResolveInitialAppName(opts, "Env Title") == "Env Title",
              "ResolveInitialAppName honors ARTC_APP_NAME");
        opts.app_name_arg = "Arg/Title:1";
        Check(ResolveInitialAppName(opts, "Env Title") == "Arg/Title:1",
              "ResolveInitialAppName prioritizes --app-name over ARTC_APP_NAME");

        const std::string def_pref =
            ResolveGameDirPrefPath("My/Novel:Title", "", "/Users/tester");
        Check(def_pref ==
                  "/Users/tester/Library/Application Support/My_Novel_Title/game_dir.txt",
              "ResolveGameDirPrefPath uses ~/Library/Application Support/<SanitizedAppName>/game_dir.txt");

        const std::string ovr_pref =
            ResolveGameDirPrefPath("My Novel", "/tmp/custom_game_dir.txt", "/Users/tester");
        Check(ovr_pref == "/tmp/custom_game_dir.txt",
              "ResolveGameDirPrefPath honors explicit override");

        // Verify live process env var ARTC_GAME_DIR_PREF_PATH override.
        const char *prev = std::getenv("ARTC_GAME_DIR_PREF_PATH");
        std::string saved = prev ? std::string(prev) : std::string();
        const bool had_prev = prev != nullptr;
        ::setenv("ARTC_GAME_DIR_PREF_PATH", "/tmp/env_override_game_dir.txt", 1);
        Check(ResolveGameDirPrefPath("My Novel") == "/tmp/env_override_game_dir.txt",
              "ResolveGameDirPrefPath honors ARTC_GAME_DIR_PREF_PATH env var");
        if (had_prev) {
            ::setenv("ARTC_GAME_DIR_PREF_PATH", saved.c_str(), 1);
        } else {
            ::unsetenv("ARTC_GAME_DIR_PREF_PATH");
        }
    }

    const fs::path tmp_root = fs::temp_directory_path() / "artc_relocated_game_dir_test";
    fs::remove_all(tmp_root);
    fs::create_directories(tmp_root);

    const fs::path pref_dir = tmp_root / "AppSupport" / "SynthNovel";
    const fs::path pref_file = pref_dir / "game_dir.txt";
    const fs::path game_v1 = tmp_root / "Relocated Game 1";
    const fs::path game_v2 = tmp_root / "Relocated Game 2 (UTF8 テスト)";
    const fs::path empty_invalid_dir = tmp_root / "NotAGameDir";
    fs::create_directories(game_v1);
    fs::create_directories(game_v2);
    fs::create_directories(empty_invalid_dir);

    auto count_tmp_leftovers = [&]() -> int {
        int count = 0;
        if (!fs::exists(pref_dir)) return 0;
        for (const auto &entry : fs::directory_iterator(pref_dir)) {
            const std::string name = entry.path().filename().string();
            if (name.find(".tmp.") != std::string::npos) ++count;
        }
        return count;
    };

    // 2. First relocation: --missing-game-dir with no game_dir.txt prompts user,
    //    retries once if first selection fails open, then atomically writes game_dir.txt.
    {
        MacHostOptions opts;
        opts.missing_game_dir = (tmp_root / "OldMissingPath").string();

        int alert_count = 0;
        int open_fail_alert_count = 0;
        int picker_count = 0;
        std::vector<std::string> tried_opens;

        GameLaunchCallbacks cbs;
        cbs.confirm_missing_dir = [&](const std::string &missing) {
            ++alert_count;
            Check(missing == opts.missing_game_dir,
                  "first relocation alert receives missing_game_dir");
            return true;
        };
        cbs.confirm_open_failed = [&](const std::string &failed) {
            ++open_fail_alert_count;
            Check(failed == empty_invalid_dir.string(),
                  "open-failed alert receives invalid selection");
            return true;
        };
        cbs.prompt_game_path = [&](std::string &out, const std::string &) {
            ++picker_count;
            out = (picker_count == 1) ? empty_invalid_dir.string() : game_v1.string();
            return true;
        };
        cbs.try_open = [&](const std::string &path) {
            tried_opens.push_back(path);
            return path == game_v1.string();
        };

        const GameLaunchResult res =
            ResolveAndOpenGamePath(opts, /*interactive=*/true, pref_file.string(), cbs);
        Check(res.status == GameLaunchStatus::kOpened, "first relocation opens game");
        Check(res.opened_path == game_v1.string(), "first relocation returns chosen path");
        Check(!res.used_persisted_dir, "first relocation did not use persisted dir");
        Check(res.persisted_new_dir, "first relocation persisted new dir");
        Check(alert_count == 1, "first relocation showed missing-dir alert once");
        Check(open_fail_alert_count == 1, "first relocation showed open-failed alert once");
        Check(picker_count == 2, "first relocation prompted picker twice (retry after invalid dir)");
        Check(tried_opens.size() == 2, "try_open attempted invalid dir then valid dir");

        std::string persisted;
        Check(ReadPersistedGameDir(pref_file.string(), persisted),
              "game_dir.txt readable after atomic write");
        Check(persisted == game_v1.string(), "game_dir.txt contains relocated path");
        Check(count_tmp_leftovers() == 0, "atomic write leaves zero .tmp.* leftovers");
    }

    // 3. Second launch with same --missing-game-dir: reads game_dir.txt and silently
    //    launches with ZERO alerts and ZERO picker prompts!
    {
        MacHostOptions opts;
        opts.missing_game_dir = (tmp_root / "OldMissingPath").string();

        int alert_count = 0;
        int picker_count = 0;
        std::vector<std::string> tried_opens;

        GameLaunchCallbacks cbs;
        cbs.confirm_missing_dir = [&](const std::string &) {
            ++alert_count;
            return true;
        };
        cbs.confirm_open_failed = [&](const std::string &) {
            ++alert_count;
            return true;
        };
        cbs.prompt_game_path = [&](std::string &, const std::string &) {
            ++picker_count;
            return true;
        };
        cbs.try_open = [&](const std::string &path) {
            tried_opens.push_back(path);
            return path == game_v1.string();
        };

        const GameLaunchResult res =
            ResolveAndOpenGamePath(opts, /*interactive=*/true, pref_file.string(), cbs);
        Check(res.status == GameLaunchStatus::kOpened, "second launch opens silently");
        Check(res.opened_path == game_v1.string(), "second launch opens persisted path");
        Check(res.used_persisted_dir, "second launch reports used_persisted_dir=true");
        Check(!res.persisted_new_dir, "second launch does not rewrite unchanged pref");
        Check(alert_count == 0, "second launch shows ZERO alerts");
        Check(picker_count == 0, "second launch shows ZERO NSOpenPanel prompts");
        Check(tried_opens.size() == 1 && tried_opens[0] == game_v1.string(),
              "second launch calls try_open once with persisted path");
    }

    // 4. Persisted path deleted on disk: skips try_open on deleted path, falls back
    //    to alert + picker, and atomically updates game_dir.txt to game_v2.
    {
        fs::remove_all(game_v1);
        MacHostOptions opts;
        opts.missing_game_dir = (tmp_root / "OldMissingPath").string();

        int alert_count = 0;
        int picker_count = 0;
        std::vector<std::string> tried_opens;

        GameLaunchCallbacks cbs;
        cbs.confirm_missing_dir = [&](const std::string &) {
            ++alert_count;
            return true;
        };
        cbs.prompt_game_path = [&](std::string &out, const std::string &) {
            ++picker_count;
            out = game_v2.string();
            return true;
        };
        cbs.try_open = [&](const std::string &path) {
            tried_opens.push_back(path);
            return path == game_v2.string();
        };

        const GameLaunchResult res =
            ResolveAndOpenGamePath(opts, /*interactive=*/true, pref_file.string(), cbs);
        Check(res.status == GameLaunchStatus::kOpened, "deleted persisted path recovers via prompt");
        Check(res.opened_path == game_v2.string(), "deleted persisted path opens game_v2");
        Check(!res.used_persisted_dir && res.persisted_new_dir,
              "deleted persisted path writes updated game_dir.txt");
        Check(alert_count == 1 && picker_count == 1,
              "deleted persisted path prompts once");
        Check(tried_opens.size() == 1 && tried_opens[0] == game_v2.string(),
              "try_open skipped nonexistent deleted persisted path");

        std::string persisted;
        Check(ReadPersistedGameDir(pref_file.string(), persisted) &&
                  persisted == game_v2.string(),
              "game_dir.txt atomically updated to UTF-8 game_v2 path");
        Check(count_tmp_leftovers() == 0, "atomic update leaves zero .tmp.* leftovers");
    }

    // 5. Persisted path exists on disk, but Engine::Open fails on it (e.g. folder emptied):
    //    falls back to alert + picker and updates game_dir.txt upon valid selection.
    {
        Check(WritePersistedGameDirAtomic(pref_file.string(), empty_invalid_dir.string()),
              "seed game_dir.txt with existing non-game folder");

        MacHostOptions opts;
        opts.missing_game_dir = (tmp_root / "OldMissingPath").string();

        int alert_count = 0;
        int picker_count = 0;
        std::vector<std::string> tried_opens;

        GameLaunchCallbacks cbs;
        cbs.confirm_missing_dir = [&](const std::string &) {
            ++alert_count;
            return true;
        };
        cbs.prompt_game_path = [&](std::string &out, const std::string &) {
            ++picker_count;
            out = game_v2.string();
            return true;
        };
        cbs.try_open = [&](const std::string &path) {
            tried_opens.push_back(path);
            return path == game_v2.string();
        };

        const GameLaunchResult res =
            ResolveAndOpenGamePath(opts, /*interactive=*/true, pref_file.string(), cbs);
        Check(res.status == GameLaunchStatus::kOpened, "failed-open persisted path recovers via prompt");
        Check(res.opened_path == game_v2.string() && res.persisted_new_dir,
              "failed-open persisted path updates game_dir.txt");
        Check(alert_count == 1 && picker_count == 1,
              "failed-open persisted path prompts alert + picker");
        Check(tried_opens.size() == 2 && tried_opens[0] == empty_invalid_dir.string() &&
                  tried_opens[1] == game_v2.string(),
              "try_open attempted persisted existing path first, then newly selected path");

        std::string persisted;
        Check(ReadPersistedGameDir(pref_file.string(), persisted) &&
                  persisted == game_v2.string(),
              "game_dir.txt updated back to game_v2");
    }

    // 6. Cancel / Quit during relocation does NOT overwrite existing game_dir.txt, and
    //    non-interactive --missing-game-dir without valid record returns kError.
    {
        MacHostOptions opts;
        opts.missing_game_dir = (tmp_root / "OldMissingPath").string();
        const fs::path no_pref = tmp_root / "AppSupport" / "NoRecord" / "game_dir.txt";

        GameLaunchCallbacks cancel_cbs;
        cancel_cbs.confirm_missing_dir = [](const std::string &) { return true; };
        cancel_cbs.prompt_game_path = [](std::string &, const std::string &) { return false; };
        cancel_cbs.try_open = [](const std::string &) { return true; };

        const GameLaunchResult cancel_res =
            ResolveAndOpenGamePath(opts, /*interactive=*/true, no_pref.string(), cancel_cbs);
        Check(cancel_res.status == GameLaunchStatus::kCanceled,
              "canceling NSOpenPanel returns kCanceled");
        Check(!fs::exists(no_pref), "canceled relocation does not create game_dir.txt");

        const GameLaunchResult nonint_res =
            ResolveAndOpenGamePath(opts, /*interactive=*/false, no_pref.string(), cancel_cbs);
        Check(nonint_res.status == GameLaunchStatus::kError,
              "non-interactive missing dir without valid record returns kError");

        // Reject newline/NUL injection in WritePersistedGameDirAtomic without corrupting file.
        Check(!WritePersistedGameDirAtomic(pref_file.string(), "/bad\npath"),
              "WritePersistedGameDirAtomic rejects embedded newline");
        std::string still_valid;
        Check(ReadPersistedGameDir(pref_file.string(), still_valid) &&
                  still_valid == game_v2.string(),
              "rejected write preserves previous game_dir.txt intact");
    }

    fs::remove_all(tmp_root);
}

} // namespace

int main() {
    TestCliParsingAndPsnFiltering();
    TestInteractiveGuiSessionDetection();
    TestGamepadReducerAndHysteresis();
    TestVSyncFramePacer();
    TestScreenshotPathsAndCollisionSafety();
    TestPersistedRelocatedGameDirectory();
    if (g_failures == 0) std::cout << "mac_host_logic_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
