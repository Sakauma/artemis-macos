// native_modules.h — modular [callnative] DLL registry helpers and built-in
// iarsys64.dll desktop window-toolkit adapter.
#pragma once

#include "script/lua_engine.h"

#include <functional>
#include <string>

namespace artc {

// Normalize a [callnative module=…] name to its lowercase ASCII basename
// (strips directory prefixes such as "dll/" or "C:\\...\\" and surrounding
// whitespace).
std::string NormalizeNativeModuleName(const std::string &dll_name);

// Host-supplied window operations consumed by the built-in iarsys64.dll
// module handler (system/image/boot.lua window size/position presets).
struct IarsysWindowHooks {
    struct Rect {
        int left = 0;
        int top = 0;
        int width = 0;
        int height = 0;
    };

    std::function<bool(int &width, int &height)> get_desktop_size;
    std::function<bool(Rect &rect)> get_window_position;
    std::function<bool(int width, int height)> set_window_size;
    std::function<bool(int x, int y, int width, int height)> set_window_position;
    std::function<std::string()> get_exec_name;
};

// Build a [callnative] handler implementing the supported iarsys64.dll methods
// (GetDllVersion, GetExecName, GetDesktopSize, GetWindowPosition,
// SetWindowSize, SetWindowPosition).
LuaEngine::NativeModuleHandler MakeIarsysModuleHandler(IarsysWindowHooks hooks);

// Register the built-in iarsys desktop module on `lua` under its standard
// Windows DLL names (iarsys64.dll, iarsys32.dll, iarsys.dll).
void RegisterBuiltinIarsysModule(LuaEngine &lua, IarsysWindowHooks hooks);

} // namespace artc
