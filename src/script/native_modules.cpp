// native_modules.cpp — see native_modules.h.
#include "script/native_modules.h"

#include <cctype>
#include <cstdio>
#include <memory>
#include <utility>

namespace artc {

std::string NormalizeNativeModuleName(const std::string &dll_name) {
    size_t begin = 0;
    size_t end = dll_name.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(dll_name[begin])))
        ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(dll_name[end - 1])))
        --end;

    std::string trimmed = dll_name.substr(begin, end - begin);
    const size_t slash = trimmed.find_last_of("/\\");
    if (slash != std::string::npos)
        trimmed.erase(0, slash + 1);
    for (char &c : trimmed)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return trimmed;
}

LuaEngine::NativeModuleHandler MakeIarsysModuleHandler(IarsysWindowHooks hooks) {
    auto shared_hooks = std::make_shared<IarsysWindowHooks>(std::move(hooks));
    return [shared_hooks](const std::string &method,
                          const std::string &param) -> std::string {
        if (method == "GetDllVersion") return "Ver.22.2.1623";
        if (method == "GetExecName")
            return shared_hooks->get_exec_name ? shared_hooks->get_exec_name() : std::string();
        if (method == "GetDesktopSize") {
            if (!shared_hooks->get_desktop_size) return "";
            int w = 0, h = 0;
            if (!shared_hooks->get_desktop_size(w, h)) return "";
            return "0,0," + std::to_string(w) + "," + std::to_string(h);
        }
        if (method == "GetWindowPosition") {
            if (!shared_hooks->get_window_position) return "";
            IarsysWindowHooks::Rect r;
            if (!shared_hooks->get_window_position(r)) return "";
            return std::to_string(r.left) + "," + std::to_string(r.top) + "," +
                   std::to_string(r.width) + "," + std::to_string(r.height);
        }
        if (method == "SetWindowSize") {
            if (!shared_hooks->set_window_size) return "";
            int w = 0, h = 0;
            if (std::sscanf(param.c_str(), "%d%*1[xX]%d", &w, &h) != 2) return "";
            return shared_hooks->set_window_size(w, h) ? "1" : "";
        }
        if (method == "SetWindowPosition") {
            if (!shared_hooks->set_window_position) return "";
            int x = 0, y = 0, w = 0, h = 0;
            if (std::sscanf(param.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h) != 4) return "";
            return shared_hooks->set_window_position(x, y, w, h) ? "1" : "";
        }
        return "";
    };
}

void RegisterBuiltinIarsysModule(LuaEngine &lua, IarsysWindowHooks hooks) {
    auto handler = MakeIarsysModuleHandler(std::move(hooks));
    lua.RegisterNativeModule("iarsys64.dll", handler);
    lua.RegisterNativeModule("iarsys32.dll", handler);
    lua.RegisterNativeModule("iarsys.dll", std::move(handler));
}

} // namespace artc
