#include "vsport/win32_input.hpp"
#include "vsport/pad_mapping.hpp"

#ifdef _WIN32

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <Xinput.h>
#include <dinput.h>
#ifdef VSPORT_WIN_SDL_INPUT
#include <SDL3/SDL.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <set>
#include <vector>

namespace vsport {

namespace {

constexpr ULONGLONG PROBE_INTERVAL_MS = 2000; // Re-scan for newly plugged controllers

std::string narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// XInput pads also show up in DirectInput. Their raw-input device paths contain "IG_";
// collect their VID/PID pairs (as DirectInput's guidProduct.Data1 = MAKELONG(VID, PID)) so the
// DirectInput backend can skip them and a pad is never read twice.
std::set<DWORD> collect_xinput_vid_pids() {
    std::set<DWORD> ids;
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) {
        return ids;
    }
    std::vector<RAWINPUTDEVICELIST> list(count);
    if (GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
        return ids;
    }
    for (UINT i = 0; i < count; ++i) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        wchar_t name[512]{};
        UINT len = static_cast<UINT>(std::size(name));
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, name, &len) == static_cast<UINT>(-1)) continue;
        if (!std::wcsstr(name, L"IG_")) continue;
        const wchar_t* v = std::wcsstr(name, L"VID_");
        const wchar_t* p = std::wcsstr(name, L"PID_");
        if (!v || !p) continue;
        const DWORD vid = static_cast<DWORD>(std::wcstoul(v + 4, nullptr, 16));
        const DWORD pid = static_cast<DWORD>(std::wcstoul(p + 4, nullptr, 16));
        ids.insert(static_cast<DWORD>(MAKELONG(vid, pid)));
    }
    return ids;
}

} // namespace

struct Win32GamepadInput::Impl {
    HWND hwnd = nullptr;

#ifdef VSPORT_WIN_SDL_INPUT
    // SDL3: every controller SDL knows (Xbox, DualShock 4, DualSense, Switch Pro, 8BitDo...), with
    // vibration on each. When SDL cannot start, the XInput / DirectInput code below is used.
    bool sdl = false;
    std::vector<SDL_Gamepad*> pads;
    ULONGLONG rumble_sent = 0; // SDL vibration stops by itself after the time it is given: renewed

    bool sdl_start() {
        // Read the controllers whatever window is in front, as XInput did (and the game window
        // is not SDL's); no SDL video: the Win32 window and Direct3D stay as they are
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_GAMEPAD)) {
            if (log) {
                char line[192];
                std::snprintf(line, sizeof(line), "SDL controllers could not start (%s): XInput / DirectInput", SDL_GetError());
                log(line);
            }
            return false;
        }
        sdl = true;
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; ++i) sdl_add(ids[i]);
            SDL_free(ids);
        }
        return true;
    }
    void sdl_add(SDL_JoystickID id) {
        for (SDL_Gamepad* g : pads) if (SDL_GetGamepadID(g) == id) return;
        if (SDL_Gamepad* g = SDL_OpenGamepad(id)) {
            pads.push_back(g);
            const char* name = SDL_GetGamepadName(g);
            char line[256];
            std::snprintf(line, sizeof(line), "Controller connected: %s (%s, vibration %s)", name ? name : "?",
                          SDL_GetGamepadStringForType(SDL_GetGamepadType(g)) ? SDL_GetGamepadStringForType(SDL_GetGamepadType(g)) : "unknown",
                          SDL_GetBooleanProperty(SDL_GetGamepadProperties(g), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false) ? "yes" : "no");
            std::printf("[vs_host] %s\n", line);
            std::fflush(stdout);
            if (log) log(line);
            rumble_sent = 0; // The new one gets the current vibration too
        }
    }
    void sdl_remove(SDL_JoystickID id) {
        for (auto it = pads.begin(); it != pads.end(); ++it) {
            if (SDL_GetGamepadID(*it) != id) continue;
            SDL_CloseGamepad(*it);
            pads.erase(it);
            if (log) log("Controller removed");
            return;
        }
    }
    void sdl_stop() {
        if (!sdl) return;
        for (SDL_Gamepad* g : pads) {
            SDL_RumbleGamepad(g, 0, 0, 0);
            SDL_CloseGamepad(g);
        }
        pads.clear();
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        sdl = false;
    }
    // Active-high PS1 bits by position (bottom face button = Cross), as XInput gave them
    u16 sdl_poll() {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) sdl_add(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) sdl_remove(e.gdevice.which);
        }
        u16 p = 0;
        for (SDL_Gamepad* g : pads) {
            const auto b = [g](SDL_GamepadButton x) { return SDL_GetGamepadButton(g, x); };
            if (b(SDL_GAMEPAD_BUTTON_DPAD_UP)) p |= pad::UP;
            if (b(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) p |= pad::DOWN;
            if (b(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) p |= pad::LEFT;
            if (b(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) p |= pad::RIGHT;
            if (b(SDL_GAMEPAD_BUTTON_START)) p |= pad::START;
            if (b(SDL_GAMEPAD_BUTTON_BACK)) p |= pad::SELECT;
            if (b(SDL_GAMEPAD_BUTTON_LEFT_STICK)) p |= pad::L3;
            if (b(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) p |= pad::R3;
            if (b(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) p |= pad::L1;
            if (b(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) p |= pad::R1;
            if (b(SDL_GAMEPAD_BUTTON_SOUTH)) p |= pad::CROSS;
            if (b(SDL_GAMEPAD_BUTTON_EAST)) p |= pad::CIRCLE;
            if (b(SDL_GAMEPAD_BUTTON_WEST)) p |= pad::SQUARE;
            if (b(SDL_GAMEPAD_BUTTON_NORTH)) p |= pad::TRIANGLE;
            if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000) p |= pad::L2;
            if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000) p |= pad::R2;
            const int x = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
            if (y < -pad::XINPUT_STICK_DEADZONE) p |= pad::UP; // SDL: +y is down
            if (y > pad::XINPUT_STICK_DEADZONE) p |= pad::DOWN;
            if (x < -pad::XINPUT_STICK_DEADZONE) p |= pad::LEFT;
            if (x > pad::XINPUT_STICK_DEADZONE) p |= pad::RIGHT;
            take_right(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0f, SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f);
            take_left(static_cast<float>(x) / 32767.0f, static_cast<float>(y) / 32767.0f);
        }
        return p;
    }
    // Motors as the XInput code drove them: large = heavy low-frequency motor, small = light one
    void sdl_rumble(WORD low, WORD high, bool changed) {
        const ULONGLONG now = GetTickCount64();
        if (!changed && (low == 0 && high == 0 ? true : now - rumble_sent < 2000)) return;
        rumble_sent = now;
        for (SDL_Gamepad* g : pads) SDL_RumbleGamepad(g, low, high, (low || high) ? 5000 : 0);
    }
#endif

    // XInput
    std::array<bool, XUSER_MAX_COUNT> xi_connected{};
    std::array<ULONGLONG, XUSER_MAX_COUNT> xi_next_probe{};
    WORD rumble_left = 0, rumble_right = 0; // Last vibration sent
    u32 rumble_strength = 100;              // Percent

    // Right stick of the last poll, [-1, 1], +y down; the most pushed controller wins
    float rx = 0.0f, ry = 0.0f;
    void take_right(float x, float y) {
        if (x * x + y * y > rx * rx + ry * ry) { rx = x; ry = y; }
    }
    float lx = 0.0f, ly = 0.0f; // Left stick, +y down (analog walking)
    void take_left(float x, float y) {
        if (x * x + y * y > lx * lx + ly * ly) { lx = x; ly = y; }
    }

    // DirectInput (first non-XInput game controller)
    IDirectInput8W* di = nullptr;
    IDirectInputDevice8W* di_dev = nullptr;
    std::string di_name;
    ULONGLONG di_next_probe = 0;
    // Right stick: Z / Rz (DualShock 4, DualSense) or Rx / Ry (Switch Pro Controller and others).
    // An axis counts only if it rested at the center on the first read: on the DualShock 4 Rx / Ry
    // are the triggers (resting at one end), which must never turn the camera.
    bool di_first_read = true;
    bool di_axis_ok[4] = {}; // Z, Rz, Rx, Ry
    bool di_nintendo = false; // Nintendo controller (only noted in the log for now)
    void (*log)(const char*) = nullptr;

    struct EnumCtx {
        std::set<DWORD> xinput_ids;
        bool found = false;
        GUID guid{};
        GUID product{};
        std::wstring name;
    };

    static BOOL CALLBACK enum_cb(LPCDIDEVICEINSTANCEW inst, LPVOID user) {
        auto* ctx = static_cast<EnumCtx*>(user);
        if (ctx->xinput_ids.contains(inst->guidProduct.Data1)) {
            return DIENUM_CONTINUE; // Handled by XInput
        }
        ctx->found = true;
        ctx->guid    = inst->guidInstance;
        ctx->product = inst->guidProduct;
        ctx->name    = inst->tszProductName;
        return DIENUM_STOP;
    }

    void release_dinput_device() {
        if (di_dev) {
            di_dev->Unacquire();
            di_dev->Release();
            di_dev = nullptr;
            std::printf("[vs_host] Gamepad removed: DirectInput (%s)\n", di_name.c_str());
            std::fflush(stdout);
        }
    }

    void try_open_dinput_device() {
        EnumCtx ctx{};
        ctx.xinput_ids = collect_xinput_vid_pids();
        if (FAILED(di->EnumDevices(DI8DEVCLASS_GAMECTRL, &Impl::enum_cb, &ctx, DIEDFL_ATTACHEDONLY)) || !ctx.found) {
            return;
        }
        IDirectInputDevice8W* dev = nullptr;
        if (FAILED(di->CreateDevice(ctx.guid, &dev, nullptr))) return;
        if (FAILED(dev->SetDataFormat(&c_dfDIJoystick2)) ||
            FAILED(dev->SetCooperativeLevel(hwnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE))) {
            dev->Release();
            return;
        }
        // Normalize every axis to [-1000, 1000]
        DIPROPRANGE range{};
        range.diph.dwSize       = sizeof(DIPROPRANGE);
        range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        range.diph.dwHow        = DIPH_DEVICE;
        range.lMin              = -1000;
        range.lMax              = 1000;
        dev->SetProperty(DIPROP_RANGE, &range.diph);
        dev->Acquire();

        di_dev  = dev;
        di_first_read = true;
        for (bool& ok : di_axis_ok) ok = false;
        di_name = narrow(ctx.name.c_str());
        di_nintendo = LOWORD(ctx.product.Data1) == 0x057Eu; // Nintendo vendor id
        // Which axes the controller has (written to the log to help with new controllers)
        std::string axes;
        const struct { DWORD ofs; const char* name; } AXES[] = {
            {DIJOFS_X, "X"}, {DIJOFS_Y, "Y"}, {DIJOFS_Z, "Z"}, {DIJOFS_RX, "Rx"}, {DIJOFS_RY, "Ry"}, {DIJOFS_RZ, "Rz"}};
        for (const auto& a : AXES) {
            DIDEVICEOBJECTINSTANCEW oi{};
            oi.dwSize = sizeof(oi);
            if (SUCCEEDED(dev->GetObjectInfo(&oi, a.ofs, DIPH_BYOFFSET))) axes += std::string(axes.empty() ? "" : " ") + a.name;
        }
        char line[512];
        std::snprintf(line, sizeof(line), "Controller connected: DirectInput (%s), VID %04X PID %04X, axes: %s%s",
                      di_name.c_str(), LOWORD(ctx.product.Data1), HIWORD(ctx.product.Data1), axes.c_str(),
                      di_nintendo ? " (Nintendo)" : "");
        std::printf("[vs_host] %s\n", line);
        std::fflush(stdout);
        if (log) log(line);
    }

    u16 poll_dinput(ULONGLONG now) {
        if (!di) return 0;
        if (!di_dev) {
            if (now >= di_next_probe) {
                di_next_probe = now + PROBE_INTERVAL_MS;
                try_open_dinput_device();
            }
            if (!di_dev) return 0;
        }

        di_dev->Poll();
        DIJOYSTATE2 js{};
        HRESULT hr = di_dev->GetDeviceState(sizeof(js), &js);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
            di_dev->Acquire();
            hr = di_dev->GetDeviceState(sizeof(js), &js);
        }
        if (FAILED(hr)) {
            release_dinput_device(); // Unplugged: rescan later
            di_next_probe = now + PROBE_INTERVAL_MS;
            return 0;
        }
        const float v[4] = {js.lZ / 1000.0f, js.lRz / 1000.0f, js.lRx / 1000.0f, js.lRy / 1000.0f};
        if (di_first_read) {
            di_first_read = false;
            for (int i = 0; i < 4; ++i) di_axis_ok[i] = v[i] > -0.2f && v[i] < 0.2f;
        }
        const auto axis = [&](int i) { return di_axis_ok[i] ? v[i] : 0.0f; };
        take_right(axis(0), axis(1)); // Z / Rz
        take_right(axis(2), axis(3)); // Rx / Ry
        take_left(js.lX / 1000.0f, js.lY / 1000.0f);
        return pad::map_dinput(static_cast<u32>(js.rgdwPOV[0]), js.lX, js.lY,
                               js.rgbButtons, sizeof(js.rgbButtons));
    }

    u16 poll_xinput(ULONGLONG now) {
        u16 pressed = 0;
        for (DWORD slot = 0; slot < XUSER_MAX_COUNT; ++slot) {
            // XInputGetState on an empty slot is slow; only re-probe empty slots periodically
            if (!xi_connected[slot] && now < xi_next_probe[slot]) continue;

            XINPUT_STATE st{};
            if (XInputGetState(slot, &st) == ERROR_SUCCESS) {
                if (!xi_connected[slot]) {
                    xi_connected[slot] = true;
                    std::printf("[vs_host] Gamepad connected: XInput #%lu\n", slot + 1);
                    std::fflush(stdout);
                    if (log) {
                        char line[64];
                        std::snprintf(line, sizeof(line), "Controller connected: XInput #%lu", slot + 1);
                        log(line);
                    }
                }
                const XINPUT_GAMEPAD& g = st.Gamepad;
                pressed |= pad::map_xinput(g.wButtons, g.bLeftTrigger, g.bRightTrigger, g.sThumbLX, g.sThumbLY);
                take_right(static_cast<float>(g.sThumbRX) / 32767.0f, -static_cast<float>(g.sThumbRY) / 32767.0f); // XInput: +Y up
                take_left(static_cast<float>(g.sThumbLX) / 32767.0f, -static_cast<float>(g.sThumbLY) / 32767.0f);
            } else {
                if (xi_connected[slot]) {
                    xi_connected[slot] = false;
                    std::printf("[vs_host] Gamepad removed: XInput #%lu\n", slot + 1);
                    std::fflush(stdout);
                }
                xi_next_probe[slot] = now + PROBE_INTERVAL_MS;
            }
        }
        return pressed;
    }
};

Win32GamepadInput::Win32GamepadInput() : impl_(std::make_unique<Impl>()) {}

Win32GamepadInput::~Win32GamepadInput() {
    shutdown();
}

bool Win32GamepadInput::initialize(void* hwnd) {
    impl_->hwnd = static_cast<HWND>(hwnd);
#ifdef VSPORT_WIN_SDL_INPUT
    if (impl_->sdl_start()) return true;
#endif
    const HRESULT hr = DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W,
                                          reinterpret_cast<void**>(&impl_->di), nullptr);
    if (FAILED(hr)) {
        impl_->di = nullptr; // XInput still works
    }
    return true;
}

void Win32GamepadInput::shutdown() {
    if (!impl_) return;
    set_rumble(false, 0); // Never leave a controller vibrating
#ifdef VSPORT_WIN_SDL_INPUT
    impl_->sdl_stop();
#endif
    if (impl_->di_dev) {
        impl_->di_dev->Unacquire();
        impl_->di_dev->Release();
        impl_->di_dev = nullptr;
    }
    if (impl_->di) {
        impl_->di->Release();
        impl_->di = nullptr;
    }
}

u16 Win32GamepadInput::poll() {
    const ULONGLONG now = GetTickCount64();
    impl_->rx = impl_->ry = 0.0f;
    impl_->lx = impl_->ly = 0.0f;
#ifdef VSPORT_WIN_SDL_INPUT
    if (impl_->sdl) return pad::apply_button_map(impl_->sdl_poll(), map_);
#endif
    return pad::apply_button_map(static_cast<u16>(impl_->poll_xinput(now) | impl_->poll_dinput(now)), map_);
}

void Win32GamepadInput::right_stick(float& x, float& y) const noexcept {
    x = impl_->rx;
    y = impl_->ry;
}

void Win32GamepadInput::left_stick(float& x, float& y) const noexcept {
    x = impl_->lx;
    y = impl_->ly;
}

void Win32GamepadInput::set_log(void (*fn)(const char*)) noexcept { impl_->log = fn; }

void Win32GamepadInput::set_rumble(bool small_motor, u8 large_motor) {
    if (!impl_) return;
    // XInput: left = heavy low-frequency motor (PS1 large), right = light high-frequency (PS1 small),
    // both scaled by the strength setting
    const u32 k = impl_->rumble_strength;
    const WORD left = static_cast<WORD>(large_motor * 257u * k / 100u), right = small_motor ? static_cast<WORD>(40000u * k / 100u) : WORD{0};
#ifdef VSPORT_WIN_SDL_INPUT
    if (impl_->sdl) {
        const bool changed = left != impl_->rumble_left || right != impl_->rumble_right;
        impl_->rumble_left  = left;
        impl_->rumble_right = right;
        impl_->sdl_rumble(left, right, changed);
        return;
    }
#endif
    if (left == impl_->rumble_left && right == impl_->rumble_right) return;
    impl_->rumble_left  = left;
    impl_->rumble_right = right;
    XINPUT_VIBRATION v{left, right};
    for (DWORD slot = 0; slot < XUSER_MAX_COUNT; ++slot) {
        if (impl_->xi_connected[slot]) XInputSetState(slot, &v);
    }
}

void Win32GamepadInput::set_rumble_strength(int percent) noexcept {
    if (impl_) impl_->rumble_strength = static_cast<u32>(std::clamp(percent, 0, 100));
}

} // namespace vsport

#else // !_WIN32

namespace vsport {
struct Win32GamepadInput::Impl {};
Win32GamepadInput::Win32GamepadInput() : impl_(std::make_unique<Impl>()) {}
Win32GamepadInput::~Win32GamepadInput() = default;
bool Win32GamepadInput::initialize(void*) { return false; }
void Win32GamepadInput::shutdown() {}
u16 Win32GamepadInput::poll() { return 0; }
void Win32GamepadInput::right_stick(float& x, float& y) const noexcept { x = y = 0.0f; }
void Win32GamepadInput::left_stick(float& x, float& y) const noexcept { x = y = 0.0f; }
void Win32GamepadInput::set_log(void (*)(const char*)) noexcept {}
void Win32GamepadInput::set_rumble(bool, u8) {}
void Win32GamepadInput::set_rumble_strength(int) noexcept {}
} // namespace vsport

#endif
