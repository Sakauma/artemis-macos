// mac_host_bridge.h — Cocoa host bridges for LuaEngine: HTTP, [ime], [dialog],
// [caption], [cursor], [openbrowser], [exec] window commands, and modular
// [callnative] iarsys64.dll desktop window hooks.
#pragma once

#include <functional>
#include <string>

#ifdef __OBJC__
@class NSWindow;
#else
class NSWindow;
#endif

namespace artc {

class LuaEngine;

namespace host {

struct StageViewMetrics {
    float stage_w = 1280.0f;
    float stage_h = 720.0f;
    float pt_w = 1280.0f;
    float pt_h = 720.0f;
};

struct MacHostBridgeCallbacks {
    std::function<NSWindow *()> get_main_window;
    std::function<std::string()> get_app_name;
    std::function<StageViewMetrics()> get_metrics;
    std::function<bool()> is_fixed_window;
    std::function<void(bool)> set_dialog_open;
};

void InstallMacHostBridge(LuaEngine &lua, MacHostBridgeCallbacks callbacks);
void ShutdownMacHostBridge();

} // namespace host
} // namespace artc
