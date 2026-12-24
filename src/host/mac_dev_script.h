// mac_dev_script.h — CLI argument parsing, scripted dev automation dispatch,
// VSync frame pacing, gamepad key-state reduction, and screenshot path helpers
// for the macOS host (pure C++17 so all logic is unit-testable without Cocoa).
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace artc {

class EngineContext;

namespace host {

constexpr int kKeyTap = 1;
constexpr int kKeyRightClick = 2;
constexpr int kKeyReturn = 13;
constexpr int kKeyShift = 16;
constexpr int kKeyControl = 17;
constexpr int kKeyAlt = 18;
constexpr int kKeyEscape = 27;
constexpr int kKeySpace = 32;
constexpr int kKeyLeft = 37;
constexpr int kKeyUp = 38;
constexpr int kKeyRight = 39;
constexpr int kKeyDown = 40;
constexpr int kKeyAuto = 65;        // VK_A
constexpr int kKeyWheelUp = 136;    // Artemis HUP
constexpr int kKeyWheelDown = 137;  // Artemis HDW

struct ScriptedTap {
    float x = 0, y = 0;
    long long frame = 0;
};

struct ScriptedKey {
    int key = 0;
    long long frame = 0;
};

struct ScriptedHover {
    float x = 0, y = 0;
    long long frame = 0;
};

struct ScriptedFlick {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    long long frame = 0;
};

struct ScriptedLoad {
    std::string file;
    long long frame = 0;
};

struct ScriptedMovie {
    std::string file;
    long long frame = 0;
};

struct ScriptedSnapshot {
    std::string path;
    long long frame = 0;
};

struct MacHostOptions {
    std::string game_path;
    std::string missing_game_dir;
    std::string app_name_arg;
    std::string os = "windows";
    std::string save_dir;
    std::pair<int, int> window_size{0, 0};
    long long exit_at_frame = 0;
    bool fixed_clock = false;
    bool no_present = false;
    bool launched_from_finder = false;
    bool show_help = false;

    std::vector<ScriptedTap> taps;
    std::vector<ScriptedKey> keys;
    std::vector<std::pair<long long, std::string>> saves;
    std::vector<std::pair<long long, std::string>> calls;
    std::vector<ScriptedHover> hovers;
    std::vector<ScriptedFlick> flicks;
    std::vector<ScriptedLoad> loads;
    std::vector<ScriptedMovie> movies;
    std::vector<std::pair<long long, std::string>> layer_dumps;
    std::vector<std::pair<long long, std::string>> ui_dumps;
    std::vector<ScriptedSnapshot> snapshots;
    std::vector<ScriptedSnapshot> window_snapshots;
    std::vector<ScriptedSnapshot> snapshot_requests;

    bool HasScriptedActions() const {
        return !taps.empty() || !keys.empty() || !saves.empty() || !calls.empty() ||
               !hovers.empty() || !flicks.empty() || !loads.empty() || !movies.empty() ||
               !layer_dumps.empty() || !ui_dumps.empty() || !snapshots.empty() ||
               !window_snapshots.empty();
    }

    bool HasAutomationMode() const {
        return exit_at_frame > 0 || fixed_clock || no_present || HasScriptedActions();
    }
};

enum class ParseArgsStatus {
    kOk,
    kHelp,
    kError,
};

struct InteractiveSessionEnv {
    bool noninteractive = false;
    bool ci = false;
    bool launched_from_finder_env = false;
    std::string xpc_service_name;
    bool stdin_is_tty = false;
    bool stderr_is_tty = false;
    bool has_ssh = false;
};

ParseArgsStatus ParseMacHostArgs(int argc, const char *const *argv,
                                 MacHostOptions &out, std::string &error_msg);

InteractiveSessionEnv QueryInteractiveSessionEnv();
bool IsInteractiveGuiSession(const MacHostOptions &opts,
                             const InteractiveSessionEnv &env);

void PrintMacHostUsage(std::FILE *stream);

// Exclusive create-new file writer for dev acceptance snapshots (never truncates).
bool WriteSnapshotFileExclusive(const std::string &path,
                                const std::vector<uint8_t> &png);

// Dispatch any dev scripted actions scheduled for `frame_index` (1-based).
void DispatchScriptedActionsForFrame(long long frame_index,
                                     MacHostOptions &opts,
                                     EngineContext &ctx,
                                     std::vector<std::string> &pending_snapshots,
                                     std::vector<std::string> &pending_window_snapshots);

// Sanitize a display name for use as a folder under ~/Library/Application Support/.
std::string SanitizeAppFolderName(const std::string &app_name);

// Resolve the user screenshot directory: ARTC_SCREENSHOT_DIR env override, else
// ~/Library/Application Support/<AppName>/Screenshots.
std::string ResolveScreenshotDir(const std::string &app_name,
                                 const char *env_override = nullptr,
                                 const char *home_dir = nullptr);

// Resolve the initial application name prior to Engine::Open:
// --app-name > ARTC_APP_NAME > "Artemis".
std::string ResolveInitialAppName(const MacHostOptions &opts,
                                  const char *app_name_env = nullptr);

// Resolve the persisted relocated game directory record path:
// ARTC_GAME_DIR_PREF_PATH env override, else
// ~/Library/Application Support/<SanitizedAppName>/game_dir.txt.
std::string ResolveGameDirPrefPath(const std::string &app_name,
                                   const char *env_override = nullptr,
                                   const char *home_dir = nullptr);

// Read a persisted game directory path from `pref_path`.
bool ReadPersistedGameDir(const std::string &pref_path,
                          std::string &game_path_out);

// Atomically persist `game_path` to `pref_path` via O_EXCL temp file + fsync +
// rename (matching save_storage.cpp conventions).
bool WritePersistedGameDirAtomic(const std::string &pref_path,
                                 const std::string &game_path);

enum class GameLaunchStatus {
    kOpened,
    kCanceled,
    kUsageError,
    kError,
};

struct GameLaunchCallbacks {
    std::function<bool(const std::string &path)> try_open;
    std::function<bool(const std::string &missing_path)> confirm_missing_dir;
    std::function<bool(const std::string &failed_path)> confirm_open_failed;
    std::function<bool(std::string &chosen_path_out,
                       const std::string &prompt_message)>
        prompt_game_path;
};

struct GameLaunchResult {
    GameLaunchStatus status = GameLaunchStatus::kError;
    std::string opened_path;
    bool used_persisted_dir = false;
    bool persisted_new_dir = false;
    std::string error_message;
};

// Pure startup & missing-directory relocation state machine shared between
// mac_main.mm and mac_host_logic_regressions.cpp.
// When `opts.missing_game_dir` is set:
//   1. Reads `pref_path` (game_dir.txt). If the persisted path exists on disk
//      and `try_open` succeeds, opens silently with zero user prompts.
//   2. Otherwise prompts via `confirm_missing_dir` + `prompt_game_path` (and
//      `confirm_open_failed` retry loop if the chosen path fails to open); once
//      `try_open` succeeds, persists the chosen path atomically to `pref_path`.
GameLaunchResult ResolveAndOpenGamePath(const MacHostOptions &opts,
                                        bool interactive,
                                        const std::string &pref_path,
                                        const GameLaunchCallbacks &callbacks);

// Write a PNG into `dir` using a millisecond-precision timestamp and an atomic
// O_EXCL sequence suffix (-01, -02, ...) when multiple captures occur in the
// same millisecond. Returns true and fills `saved_path_out` on success.
bool SaveTimestampedScreenshot(const std::string &dir,
                               const std::string &prefix,
                               const std::vector<uint8_t> &png,
                               std::string &saved_path_out);

// VSync 60fps pacer for CADisplayLink / CVDisplayLink callbacks.
// Locks 1:1 on 60Hz/59.94Hz displays, steps every 2nd VSync on 120Hz ProMotion,
// and averages 60fps smoothly on 144Hz/240Hz displays without spiral-of-death.
class VSyncFramePacer {
public:
    static constexpr double kTargetStepSec = 1.0 / 60.0;

    void Reset();
    bool ShouldStep(double timestamp_sec);

private:
    bool initialized_ = false;
    double last_ts_ = 0.0;
    double accum_ = 0.0;
};

// Pure state-transition reducer for GameController input -> Artemis virtual keys.
// Applies deadzone hysteresis to left stick & triggers, combines overlapping
// sources (D-Pad + left stick -> arrows, R2 + RB -> VK_CONTROL), and releases
// every active key cleanly on window resign-key or controller disconnect.
struct GamepadSnapshot {
    bool button_a = false;       // South (A / Cross) -> VK_RETURN (13)
    bool button_b = false;       // East (B / Circle) -> right-click / back (2)
    bool button_x = false;       // West (X / Square) -> VK_A (65, auto-read)
    bool button_y = false;       // North (Y / Triangle) -> VK_SPACE (32)
    bool button_menu = false;    // Start / Options -> VK_ESCAPE (27)
    bool left_shoulder = false;  // L1 / LB -> Wheel Up (136, Backlog)
    bool right_shoulder = false; // R1 / RB -> VK_CONTROL (17, fast-forward)
    float left_trigger = 0.0f;   // L2 (0..1) -> Wheel Down (137)
    float right_trigger = 0.0f;  // R2 (0..1) -> VK_CONTROL (17, fast-forward)
    bool dpad_left = false;      // -> VK_LEFT (37)
    bool dpad_up = false;        // -> VK_UP (38)
    bool dpad_right = false;     // -> VK_RIGHT (39)
    bool dpad_down = false;      // -> VK_DOWN (40)
    float stick_x = 0.0f;        // Left thumbstick X (-1 left .. +1 right)
    float stick_y = 0.0f;        // Left thumbstick Y (-1 down .. +1 up)
};

class GamepadKeyReducer {
public:
    using EmitFn = std::function<void(int vk, bool down)>;

    static constexpr float kStickPressThreshold = 0.50f;
    static constexpr float kStickReleaseThreshold = 0.30f;
    static constexpr float kTriggerPressThreshold = 0.45f;
    static constexpr float kTriggerReleaseThreshold = 0.25f;

    void Apply(const GamepadSnapshot &snap, const EmitFn &emit);
    void ReleaseAll(const EmitFn &emit);
    bool AnyKeyHeld() const;

private:
    enum Slot {
        kSlotReturn = 0,
        kSlotRightClick,
        kSlotAuto,
        kSlotSpace,
        kSlotEscape,
        kSlotControl,
        kSlotWheelUp,
        kSlotWheelDown,
        kSlotLeft,
        kSlotUp,
        kSlotRight,
        kSlotDown,
        kSlotCount
    };

    static constexpr std::array<int, kSlotCount> kSlotKeys = {
        kKeyReturn,
        kKeyRightClick,
        kKeyAuto,
        kKeySpace,
        kKeyEscape,
        kKeyControl,
        kKeyWheelUp,
        kKeyWheelDown,
        kKeyLeft,
        kKeyUp,
        kKeyRight,
        kKeyDown,
    };

    static bool UpdateAxisHysteresis(float value, bool prev,
                                     float press_thresh, float release_thresh);

    std::array<bool, kSlotCount> held_{};
    bool stick_left_ = false;
    bool stick_right_ = false;
    bool stick_up_ = false;
    bool stick_down_ = false;
    bool l2_held_ = false;
    bool r2_held_ = false;
};

} // namespace host
} // namespace artc
