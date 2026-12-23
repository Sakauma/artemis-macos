// mac_gamepad.mm — native GameController.framework integration for macOS host.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>

#include "host/mac_gamepad.h"
#include "host/mac_dev_script.h"
#include "log/logger.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace artc {
namespace host {

struct MacGamepadManager::Impl {
    KeyEmitFn emit_key;
    IsActiveFn is_active;
    GamepadKeyReducer reducer;
    id connect_observer = nil;
    id disconnect_observer = nil;
    bool started = false;

    static GamepadSnapshot SampleAllControllers() {
        GamepadSnapshot agg;
        NSArray<GCController *> *controllers = [GCController controllers];
        for (GCController *ctrl in controllers) {
            if (GCExtendedGamepad *gp = ctrl.extendedGamepad) {
                agg.button_a = agg.button_a || gp.buttonA.pressed;
                agg.button_b = agg.button_b || gp.buttonB.pressed;
                agg.button_x = agg.button_x || gp.buttonX.pressed;
                agg.button_y = agg.button_y || gp.buttonY.pressed;
                agg.button_menu = agg.button_menu || gp.buttonMenu.pressed;
                agg.left_shoulder = agg.left_shoulder || gp.leftShoulder.pressed;
                agg.right_shoulder = agg.right_shoulder || gp.rightShoulder.pressed;
                agg.left_trigger = std::max(agg.left_trigger, gp.leftTrigger.value);
                agg.right_trigger = std::max(agg.right_trigger, gp.rightTrigger.value);
                agg.dpad_left = agg.dpad_left || gp.dpad.left.pressed;
                agg.dpad_up = agg.dpad_up || gp.dpad.up.pressed;
                agg.dpad_right = agg.dpad_right || gp.dpad.right.pressed;
                agg.dpad_down = agg.dpad_down || gp.dpad.down.pressed;
                const float sx = gp.leftThumbstick.xAxis.value;
                const float sy = gp.leftThumbstick.yAxis.value;
                if (std::fabs(sx) > std::fabs(agg.stick_x)) agg.stick_x = sx;
                if (std::fabs(sy) > std::fabs(agg.stick_y)) agg.stick_y = sy;
            } else if (GCMicroGamepad *mg = ctrl.microGamepad) {
                agg.button_a = agg.button_a || mg.buttonA.pressed;
                agg.button_x = agg.button_x || mg.buttonX.pressed;
                agg.button_menu = agg.button_menu || mg.buttonMenu.pressed;
                agg.dpad_left = agg.dpad_left || mg.dpad.left.pressed;
                agg.dpad_up = agg.dpad_up || mg.dpad.up.pressed;
                agg.dpad_right = agg.dpad_right || mg.dpad.right.pressed;
                agg.dpad_down = agg.dpad_down || mg.dpad.down.pressed;
            }
        }
        return agg;
    }

    void Reconcile() {
        if (!started) return;
        if (is_active && !is_active()) {
            reducer.ReleaseAll(emit_key);
            return;
        }
        reducer.Apply(SampleAllControllers(), emit_key);
    }

    void AttachController(GCController *ctrl) {
        if (!ctrl) return;
        ctrl.handlerQueue = dispatch_get_main_queue();
        Impl *self = this;
        if (GCExtendedGamepad *gp = ctrl.extendedGamepad) {
            gp.valueChangedHandler = ^(GCExtendedGamepad *gamepad, GCControllerElement *element) {
                (void)gamepad;
                (void)element;
                self->Reconcile();
            };
        } else if (GCMicroGamepad *mg = ctrl.microGamepad) {
            mg.valueChangedHandler = ^(GCMicroGamepad *gamepad, GCControllerElement *element) {
                (void)gamepad;
                (void)element;
                self->Reconcile();
            };
        }
        NSString *vendor = ctrl.vendorName ?: @"Gamepad";
        artc::Log(kLogInfo, std::string("mac host: gamepad connected -> ") +
                                [vendor UTF8String]);
    }

    void DetachController(GCController *ctrl) {
        if (!ctrl) return;
        if (GCExtendedGamepad *gp = ctrl.extendedGamepad) gp.valueChangedHandler = nil;
        if (GCMicroGamepad *mg = ctrl.microGamepad) mg.valueChangedHandler = nil;
        NSString *vendor = ctrl.vendorName ?: @"Gamepad";
        artc::Log(kLogInfo, std::string("mac host: gamepad disconnected -> ") +
                                [vendor UTF8String]);
    }
};

MacGamepadManager::MacGamepadManager() : impl_(std::make_unique<Impl>()) {}
MacGamepadManager::~MacGamepadManager() { Stop(); }

void MacGamepadManager::Start(KeyEmitFn emit_key, IsActiveFn is_active) {
    Stop();
    impl_->emit_key = std::move(emit_key);
    impl_->is_active = std::move(is_active);
    impl_->started = true;

    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    Impl *raw = impl_.get();
    impl_->connect_observer = [nc
        addObserverForName:GCControllerDidConnectNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    if (!raw->started) return;
                    GCController *ctrl = note.object;
                    raw->AttachController(ctrl);
                    raw->Reconcile();
                }];
    impl_->disconnect_observer = [nc
        addObserverForName:GCControllerDidDisconnectNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    if (!raw->started) return;
                    GCController *ctrl = note.object;
                    raw->DetachController(ctrl);
                    raw->Reconcile();
                }];
#if !__has_feature(objc_arc)
    [impl_->connect_observer retain];
    [impl_->disconnect_observer retain];
#endif

    for (GCController *ctrl in [GCController controllers]) {
        impl_->AttachController(ctrl);
    }
}

void MacGamepadManager::ReleaseAll() {
    if (!impl_) return;
    impl_->reducer.ReleaseAll(impl_->emit_key);
}

void MacGamepadManager::Stop() {
    if (!impl_ || !impl_->started) return;
    impl_->started = false;
    impl_->reducer.ReleaseAll(impl_->emit_key);

    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (impl_->connect_observer) {
        [nc removeObserver:impl_->connect_observer];
#if !__has_feature(objc_arc)
        [impl_->connect_observer release];
#endif
        impl_->connect_observer = nil;
    }
    if (impl_->disconnect_observer) {
        [nc removeObserver:impl_->disconnect_observer];
#if !__has_feature(objc_arc)
        [impl_->disconnect_observer release];
#endif
        impl_->disconnect_observer = nil;
    }
    for (GCController *ctrl in [GCController controllers]) {
        if (GCExtendedGamepad *gp = ctrl.extendedGamepad) gp.valueChangedHandler = nil;
        if (GCMicroGamepad *mg = ctrl.microGamepad) mg.valueChangedHandler = nil;
    }
    impl_->emit_key = {};
    impl_->is_active = {};
}

} // namespace host
} // namespace artc
