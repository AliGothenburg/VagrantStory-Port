#pragma once

#include "vsport/pad_mapping.hpp"
#include "vsport/types.hpp"

#include <memory>
#include <string>

namespace vsport {

// Host gamepad input for vs_host: SDL3 (every controller it knows, with vibration: Xbox,
// DualShock 4, DualSense, Switch Pro...) when built with VSPORT_WIN_SDL_INPUT; otherwise, or when
// SDL cannot start, XInput (up to 4) plus a DirectInput fallback for other HID gamepads.
// Controllers can be plugged in or removed at any time.
class Win32GamepadInput {
public:
    Win32GamepadInput();
    ~Win32GamepadInput();
    Win32GamepadInput(const Win32GamepadInput&) = delete;
    Win32GamepadInput& operator=(const Win32GamepadInput&) = delete;

    // hwnd: the host window (DirectInput cooperative level). Returns false only if neither
    // backend could start; keyboard input keeps working either way.
    bool initialize(void* hwnd);
    void shutdown();

    // Polls every connected controller and returns the merged state as ACTIVE-HIGH PS1 bits
    // (see vsport/pad_mapping.hpp). Prints a line when a controller connects or disconnects.
    // Buttons are returned after this remap (default: Xbox/PlayStation layout by position)
    [[nodiscard]] u16 poll();
    void set_button_map(const pad::ButtonMap& map) noexcept { map_ = map; }
    // Right stick from the last poll(), raw [-1, 1] with +y down (the most pushed controller)
    void right_stick(float& x, float& y) const noexcept;
    // Left stick from the last poll(), raw [-1, 1] with +y down (analog walking)
    void left_stick(float& x, float& y) const noexcept;
    // Lines about connected controllers (name, ids, axes) also go here, e.g. to the game log
    void set_log(void (*fn)(const char*)) noexcept;

    // Vibration of the connected XInput controllers: PS1 small motor (on/off) and large motor
    // (0..255). Only sends to the controllers when the values change.
    void set_rumble(bool small_motor, u8 large_motor);
    void set_rumble_strength(int percent) noexcept; // Scales both motors (100 = as the game asks)

private:
    pad::ButtonMap map_ = pad::default_button_map();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vsport
