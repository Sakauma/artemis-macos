// mac_gamepad.h — native macOS GameController.framework hot-plug manager.
#pragma once

#include <functional>
#include <memory>

namespace artc {
namespace host {

class MacGamepadManager {
public:
    using KeyEmitFn = std::function<void(int vk, bool down)>;
    using IsActiveFn = std::function<bool()>;

    MacGamepadManager();
    ~MacGamepadManager();
    MacGamepadManager(const MacGamepadManager &) = delete;
    MacGamepadManager &operator=(const MacGamepadManager &) = delete;

    // Begin listening for GCController connect/disconnect notifications and
    // attach to any already-connected gamepads.
    void Start(KeyEmitFn emit_key, IsActiveFn is_active);

    // Release all currently held gamepad keys (e.g. on windowDidResignKey).
    void ReleaseAll();

    // Detach observers and release held keys.
    void Stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace host
} // namespace artc
