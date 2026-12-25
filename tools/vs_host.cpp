#include "vsport/analog_walk.hpp"
#include "vsport/cdrom_iso.hpp"
#include "vsport/cheats.hpp"
#include "vsport/free_camera.hpp"
#include "vsport/i18n.hpp"
#include "vsport/instant_text.hpp"
#include "vsport/pad_mapping.hpp"
#include "vsport/psx_exe.hpp"
#include "vsport/runtime.hpp"
#include "launcher_win32.hpp"
#include "sampler_win32.hpp"
#ifdef _WIN32
#include "vsport/d3d11_renderer.hpp"
#include "vsport/win32_audio.hpp"
#include "vsport/win32_input.hpp"
#include "vsport/d3d11_hr_backend.hpp"
#endif
#include "achievements.hpp"
#include "rc_consoles.h"
#include "rc_hash.h"

#ifdef VSPORT_HAS_AOT_MODULES
#include "vs_aot_registry.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h> // CommandLineToArgvW
#include <mmsystem.h> // timeBeginPeriod / timeEndPeriod (winmm)

// Laptops with two graphics cards: ask the NVIDIA / AMD drivers for the dedicated one
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement                = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

using namespace vsport;

namespace {

// Renders an interactive 3D Rood Inverse / Crystal octahedron frame using REAL PS1 GTE (RTPS + NCLIP + AVSZ3)
// and DMA6 OTC + DMA2 Linked-List GPU packets inside PSX RAM!
void step_hardware_self_demo(PsxRuntime& rt, float angle_rad) {
    auto& gte = rt.gte();

    // Configure GPU display 320x240 & drawing clip area
    rt.write32(0x1F801814u, 0x08000001u); // GP1 Display Mode 320x240
    rt.write32(0x1F801814u, 0x05000000u); // GP1 Display Start (0,0)
    rt.write32(0x1F801810u, 0xE3000000u); // GP0 Clip Top-Left (0,0)
    rt.write32(0x1F801810u, 0xE403BD3Fu); // GP0 Clip Bottom-Right (319, 239)
    rt.write32(0x1F801810u, 0xE5000000u); // GP0 Offset (0,0)

    // Fast-fill background dark gothic burgundy/slate (Vagrant Story atmosphere)
    rt.write32(0x1F801810u, 0x021A1014u);
    rt.write32(0x1F801810u, 0x00000000u);
    rt.write32(0x1F801810u, 0x00F00140u); // 320x240

    // Clear 256-entry Ordering Table in PSX RAM at 0x80100000..0x801003FC via DMA6 (OTC)!
    constexpr u32 OT_BASE   = 0x00100000u;
    constexpr u32 OT_LENGTH = 256;
    rt.write32(0x1F8010E0u, OT_BASE + (OT_LENGTH - 1) * 4u); // D6_MADR = end of OT
    rt.write32(0x1F8010E4u, OT_LENGTH);                      // D6_BCR  = 256 entries
    rt.write32(0x1F8010E8u, 0x11000002u);                    // D6_CHCR = start OTC

    // Configure GTE Screen Offset (160.0, 120.0 in 16.16 fixed point) and Projection H = 220
    gte.write_ctrl(24, 160u << 16); // OFX
    gte.write_ctrl(25, 120u << 16); // OFY
    gte.write_ctrl(26, 220u);       // H
    gte.write_ctrl(29, 1365u);      // ZSF3 = 4096 / 3
    gte.write_ctrl(5, 0u);          // TRX = 0
    gte.write_ctrl(6, 0u);          // TRY = 0
    gte.write_ctrl(7, 320u);        // TRZ = 320 units away

    // Build Y*X rotation matrix in 4.12 fixed-point (4096 = 1.0)
    const float cy = std::cos(angle_rad), sy = std::sin(angle_rad);
    const float cx = std::cos(angle_rad * 0.6f), sx = std::sin(angle_rad * 0.6f);
    const auto fp12 = [](float v) -> u16 {
        return static_cast<u16>(static_cast<s16>(std::lround(v * 4096.0f)));
    };

    const u16 r11 = fp12(cy),       r12 = fp12(sy * sx), r13 = fp12(sy * cx);
    const u16 r21 = fp12(0.0f),     r22 = fp12(cx),      r23 = fp12(-sx);
    const u16 r31 = fp12(-sy),      r32 = fp12(cy * sx), r33 = fp12(cy * cx);

    gte.write_ctrl(0, static_cast<u32>(r11) | (static_cast<u32>(r12) << 16));
    gte.write_ctrl(1, static_cast<u32>(r13) | (static_cast<u32>(r21) << 16));
    gte.write_ctrl(2, static_cast<u32>(r22) | (static_cast<u32>(r23) << 16));
    gte.write_ctrl(3, static_cast<u32>(r31) | (static_cast<u32>(r32) << 16));
    gte.write_ctrl(4, r33);

    struct Vec3s { s16 x, y, z; };
    constexpr Vec3s VERTS[6] = {
        {   0, -95,   0}, // Top spire
        {   0,  95,   0}, // Bottom spire
        { -65,   0, -65},
        {  65,   0, -65},
        {  65,   0,  65},
        { -65,   0,  65}
    };
    struct Tri { int a, b, c; u32 col0, col1, col2; };
    constexpr Tri FACES[8] = {
        {0, 3, 2, 0x305090E0u, 0x00284080u, 0x003860A8u},
        {0, 4, 3, 0x3060B0F5u, 0x00305898u, 0x00284080u},
        {0, 5, 4, 0x305090E0u, 0x00203068u, 0x00305898u},
        {0, 2, 5, 0x304075C0u, 0x003860A8u, 0x00203068u},
        {1, 2, 3, 0x30253568u, 0x003860A8u, 0x00284080u},
        {1, 3, 4, 0x30304885u, 0x00284080u, 0x00305898u},
        {1, 4, 5, 0x30253568u, 0x00305898u, 0x00203068u},
        {1, 5, 2, 0x301C2850u, 0x00203068u, 0x003860A8u}
    };

    u32 pkt_cursor = 0x00110000u; // Packet buffer in PSX RAM
    for (const auto& f : FACES) {
        const auto pack_xy = [](const Vec3s& v) -> u32 {
            return static_cast<u32>(static_cast<u16>(v.x)) |
                   (static_cast<u32>(static_cast<u16>(v.y)) << 16);
        };
        gte.write_data(0, pack_xy(VERTS[f.a])); gte.write_data(1, static_cast<u16>(VERTS[f.a].z));
        gte.write_data(2, pack_xy(VERTS[f.b])); gte.write_data(3, static_cast<u16>(VERTS[f.b].z));
        gte.write_data(4, pack_xy(VERTS[f.c])); gte.write_data(5, static_cast<u16>(VERTS[f.c].z));

        // Execute GTE RTPT (0x4A280030: sf=1, RTPT=0x30) + NCLIP (0x4A000006) + AVSZ3 (0x4A00002D)
        gte.execute(0x4A280030u);
        gte.execute(0x4A000006u);
        const s32 mac0 = static_cast<s32>(gte.read_data(24));
        if (mac0 <= 0) continue; // Backface culled by GTE NCLIP!

        gte.execute(0x4A00002Du);
        const u32 otz = std::min<u32>(OT_LENGTH - 1u, gte.read_data(7) >> 2);

        // Build 6-word GP0 Gouraud Triangle (0x30) packet and link into Ordering Table
        const u32 ot_entry_addr = OT_BASE + otz * 4u;
        const u32 prev_link     = rt.read32(ot_entry_addr) & 0x00FFFFFFu;

        rt.write32(pkt_cursor + 0,  (6u << 24) | prev_link);
        rt.write32(pkt_cursor + 4,  f.col0);
        rt.write32(pkt_cursor + 8,  gte.read_data(12)); // SXY0
        rt.write32(pkt_cursor + 12, f.col1);
        rt.write32(pkt_cursor + 16, gte.read_data(13)); // SXY1
        rt.write32(pkt_cursor + 20, f.col2);
        rt.write32(pkt_cursor + 24, gte.read_data(14)); // SXY2

        rt.write32(ot_entry_addr, pkt_cursor & 0x00FFFFFFu);
        pkt_cursor += 28u;
    }

    // Kick DMA2 GPU Linked-List transfer starting from back of OT (OT_BASE + (OT_LENGTH - 1)*4)!
    rt.write32(0x1F8010A0u, OT_BASE + (OT_LENGTH - 1) * 4u);
    rt.write32(0x1F8010A4u, 0);
    rt.write32(0x1F8010A8u, 0x01000401u); // SyncMode=2 (Linked-List), FromRAM=1, Start=1
}

#ifndef _WIN32
void host_log(const char*, ...) {} // Linux: vs_host is headless only (the game is sdl_host.cpp)
#endif

#ifdef _WIN32
// Start / shutdown steps of the windowed game, written to VagrantStory.log next to the exe, so a
// start or exit that hangs (no console in the GUI build) shows where it stopped
FILE* g_host_log = nullptr;
ULONGLONG g_host_log_t0 = 0;

void host_log(const char* fmt, ...) {
    if (!g_host_log) return;
    std::fprintf(g_host_log, "[%8.2f s] ", static_cast<double>(GetTickCount64() - g_host_log_t0) / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_host_log, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_host_log);
    std::fflush(g_host_log);
}

// Once quitting has been asked for, a process that has not ended within 8 s (a hang somewhere in
// shutdown) ends itself, so no windowless game process stays behind (it would also lock the exe)
void start_exit_watchdog() {
    static bool started = false;
    if (started) return;
    started = true;
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        Sleep(8000);
        host_log("Shutdown did not finish in 8 seconds, ending the process");
        TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    }, nullptr, 0, nullptr));
}

// LiveSplit auto splitters (tools/livesplit/VagrantStoryPort.asl) find this block by scanning the
// exe for its magic text, then read the PS1 RAM through `ram`. Layout is fixed (version 1):
//   +0 "VSPORT-LSPLIT-1\0"  +16 u64 RAM address  +24 u32 RAM size  +28 u32 version  +32 disc id
struct LiveSplitInfo {
    char magic[16];
    u64 ram;
    u32 ram_size;
    u32 version;
    char disc[16];
};
extern "C" volatile LiveSplitInfo g_livesplit;
volatile LiveSplitInfo g_livesplit = {"VSPORT-LSPLIT-1", 0, 0, 1, ""};

// Refresh rate of the screen the window is on (60 when it cannot be read)
u32 monitor_hz(HWND hwnd) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return 60u;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency <= 1u) return 60u;
    return dm.dmDisplayFrequency;
}

// The game's own play time (in-game time, as in the save files): bytes frames, seconds, minutes,
// hours. Found through the main program's function that counts it up every vblank:
//   lui a1,hi; addiu a0,a1,lo; lb v0,3(a0); lbu a2,3(a0); slti v0,v0,100 ... slti v1,v1,FPS
// (EU 0x800615EC with 50 frames a second, US 0x80061074 with 60).
struct PlayTimeClock {
    u32 addr = 0, fps = 0;
    bool find(std::span<const u8> ram) {
        const auto word = [&](std::size_t at) {
            u32 w = 0;
            std::memcpy(&w, ram.data() + at, 4);
            return w;
        };
        for (std::size_t p = 0x40000u; p + 0x34u <= 0x48000u && p + 0x34u <= ram.size(); p += 4u) {
            if (word(p) != 0x80820003u || word(p + 4u) != 0x90860003u || word(p + 8u) != 0x28420064u) continue;
            const u32 lui = word(p - 8u), addiu = word(p - 4u), lim = word(p + 0x30u);
            if ((lui >> 16) != 0x3C05u || (addiu >> 16) != 0x24A4u || (lim >> 16) != 0x2863u) continue;
            addr = ((lui & 0xFFFFu) << 16) + static_cast<u32>(static_cast<s32>(static_cast<s16>(addiu & 0xFFFFu)));
            fps  = lim & 0xFFFFu;
            return fps > 0u;
        }
        return false;
    }
    std::wstring text(PsxRuntime& rt) {
        const auto ram = rt.ram_span();
        if (addr == 0 && !find(ram)) return L"-:--:--.-"; // Main program not loaded yet
        const std::size_t at = addr & 0x1FFFFFu;
        if (ram.size() < at + 4u) return L"";
        const u32 frames = std::min<u32>(ram[at], fps - 1u), sec = ram[at + 1u], min = ram[at + 2u], hours = ram[at + 3u];
        wchar_t buf[48];
        std::swprintf(buf, 48, L"%u:%02u:%02u.%u", hours, min, sec, frames * 10u / fps);
        return buf;
    }
};

// Save state pictures: a small 32-bit BMP next to each state file (0xFFRRGGBB pixels, top-down)
bool write_thumb_bmp(const std::filesystem::path& path, const std::vector<u32>& px, u32 w, u32 h) {
    if (px.size() != static_cast<std::size_t>(w) * h || w == 0 || h == 0) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = static_cast<LONG>(w);
    ih.biHeight = -static_cast<LONG>(h);
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    fh.bfType = 0x4D42; // "BM"
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(px.size() * 4u);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    out.write(reinterpret_cast<const char*>(px.data()), static_cast<std::streamsize>(px.size() * 4u));
    return static_cast<bool>(out);
}
bool read_thumb_bmp(const std::filesystem::path& path, std::vector<u32>& px, u32& w, u32& h) {
    std::ifstream in(path, std::ios::binary);
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    if (!in.read(reinterpret_cast<char*>(&fh), sizeof(fh)) || !in.read(reinterpret_cast<char*>(&ih), sizeof(ih))) return false;
    if (fh.bfType != 0x4D42 || ih.biBitCount != 32 || ih.biHeight >= 0 || ih.biWidth <= 0 || ih.biWidth > 1024 || -ih.biHeight > 1024) return false;
    w = static_cast<u32>(ih.biWidth);
    h = static_cast<u32>(-ih.biHeight);
    px.assign(static_cast<std::size_t>(w) * h, 0u);
    in.seekg(fh.bfOffBits);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size() * 4u)));
}

struct Win32HostState {
    PsxRuntime* rt          = nullptr;
    CpuContext* ctx         = nullptr;
    D3D11Renderer* d3d      = nullptr;
    Win32AudioOut* audio    = nullptr;
    bool self_demo          = false;
    bool show_full_vram     = false;
    bool show_stats         = false; // F9: speed line in the top right corner
    bool show_timer         = false; // The game's play time under it (speedruns, in-game menu)
    bool photo_toggle       = false; // P / menu: photo mode on or off at the next stop of the main loop
    bool no_notices         = false; // --no-notices (picture tests)
    bool menu_open          = false; // F1 / L3+R3: in-game menu (the game waits while it is open)
    bool mouse_look         = false; // Right mouse button held: the mouse turns the free camera
    long mouse_dx = 0, mouse_dy = 0; // Mouse movement since the last frame took it (raw input counts)
    bool screenshot_requested = false; // F12: save the picture as PNG in the screenshots folder
    std::vector<WPARAM> menu_keys;   // Keys pressed while the menu is open, for the menu
    bool widescreen         = false; // Widen the 3D view to the picture aspect (GTE hack)
    int aspect              = 0;     // Index into launcher::ASPECT_VALUES
    float demo_angle        = 0.0f;

    // Picture width / height: the chosen preset, or the window itself in "fill" mode
    float picture_aspect(HWND hwnd) const {
        const float a = launcher::ASPECT_VALUES[std::clamp(aspect, 0, launcher::ASPECT_COUNT - 1)];
        if (a > 0.0f) return a;
        RECT cr{};
        GetClientRect(hwnd, &cr);
        return cr.bottom > 0 ? static_cast<float>(cr.right) / static_cast<float>(cr.bottom) : 4.0f / 3.0f;
    }
    // Windowed mode: make the client area exactly the picture's shape (keeps its height), so no
    // black bars appear around the picture
    void fit_window_to_aspect(HWND hwnd) const {
        const float a = launcher::ASPECT_VALUES[std::clamp(aspect, 0, launcher::ASPECT_COUNT - 1)];
        if (fullscreen || a <= 0.0f || IsZoomed(hwnd) || IsIconic(hwnd)) return;
        RECT cr{};
        GetClientRect(hwnd, &cr);
        RECT wr{0, 0, static_cast<LONG>(static_cast<float>(cr.bottom) * a + 0.5f), cr.bottom};
        AdjustWindowRect(&wr, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)), FALSE);
        SetWindowPos(hwnd, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    // Hor+ widening: shrink GTE X so a wider picture shows more of the scene instead of stretching it
    void apply_gte_widening(HWND hwnd) const {
        const float k = widescreen ? std::clamp((4.0f / 3.0f) / picture_aspect(hwnd), 0.25f, 1.0f) : 1.0f;
        if (rt && rt->gte().widescreen_scale() != k) rt->gte().set_widescreen_scale(k);
        if (rt && rt->gpu().hud_squash() != k) rt->gpu().set_hud_squash(k); // HUD keeps its shape
    }
    bool fullscreen         = false;
    bool hidden             = false; // --hidden test window: never shown, not even in fullscreen

    // Save states (F5 save, F7 load, F6 next slot, hold F8 rewind): requests set here are carried
    // out by the main loop once run() has returned (see PsxRuntime::request_break)
    enum StateOp { OP_NONE, OP_SAVE, OP_LOAD };
    StateOp state_op        = OP_NONE;
    int state_slot          = 1;     // 1..5
    std::string notice;              // Short message shown in the window title
    ULONGLONG notice_until  = 0;

    // Shown in the window title and over the picture (so it is also seen in fullscreen)
    void show_notice(HWND hwnd, const std::string& text, ULONGLONG duration_ms = 2500) {
        if (no_notices) return; // Picture tests: notices last by the clock, not by vblanks
        notice       = text;
        notice_until = GetTickCount64() + duration_ms;
        update_window_title(hwnd);
        if (d3d && d3d->is_initialized()) {
            std::wstring w(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0)), L'\0');
            if (!w.empty()) {
                MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), static_cast<int>(w.size()));
                w.pop_back(); // Terminating zero
            }
            d3d->set_overlay_text(w);
        }
    }
    // F6: the chosen slot with the picture saved with it and when it was saved
    std::filesystem::path state_dir;
    void show_slot(HWND hwnd) {
        const auto vss = state_dir / ("VagrantStory_durum" + std::to_string(state_slot) + ".vss");
        std::string line2 = txt("empty", "boş");
        std::error_code ec;
        const auto when = std::filesystem::last_write_time(vss, ec);
        if (!ec) {
            const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(when);
            const std::time_t t = std::chrono::system_clock::to_time_t(sys);
            std::tm tmv{};
            localtime_s(&tmv, &t);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%d.%m.%Y %H:%M", &tmv);
            line2 = buf;
        }
        show_notice(hwnd, txt("State slot ", "Durum yuvası ") + std::to_string(state_slot) + "\n" + line2);
        std::vector<u32> px;
        u32 w = 0, h = 0;
        if (!ec && d3d && d3d->is_initialized() && read_thumb_bmp(std::filesystem::path(vss).replace_extension(".bmp"), px, w, h)) {
            const std::string text = notice;
            std::wstring wt(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0)), L'\0');
            if (!wt.empty()) { MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wt.data(), static_cast<int>(wt.size())); wt.pop_back(); }
            d3d->set_overlay_picture(wt, px, w, h);
        }
    }
    WINDOWPLACEMENT windowed_placement{sizeof(WINDOWPLACEMENT)};

    // Borderless fullscreen on the window's current monitor (F11 / Alt+Enter)
    void toggle_fullscreen(HWND hwnd) {
        if (!fullscreen) {
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (!GetWindowPlacement(hwnd, &windowed_placement) ||
                !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
                return;
            }
            SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | (hidden ? 0 : WS_VISIBLE)); // Test window stays hidden
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            if (!hidden) ShowCursor(FALSE);
            fullscreen = true;
        } else {
            SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | (hidden ? 0 : WS_VISIBLE));
            SetWindowPlacement(hwnd, &windowed_placement);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            if (!hidden) ShowCursor(TRUE);
            fullscreen = false;
        }
    }

    void update_window_title(HWND hwnd) const {
        char title[256]{};
        const char* backend = (d3d && d3d->is_initialized()) ? d3d->shader_mode_name() : txt("GDI software", "GDI Yazılım");
        const char* sound   = (audio && audio->is_open()) ? (audio->is_muted() ? txt("Muted", "Sessiz") : "44.1kHz ADPCM")
                                                          : txt("Off", "Kapalı");
        if (!notice.empty() && GetTickCount64() < notice_until) {
            std::string t = "Vagrant Story - " + notice; // UTF-8 (achievement names, Turkish letters)
            for (std::size_t p = t.find('\n'); p != std::string::npos; p = t.find('\n', p)) t.replace(p, 1, " - "); // One line in the title
            std::wstring w(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, t.c_str(), -1, nullptr, 0)), L'\0');
            if (!w.empty()) MultiByteToWideChar(CP_UTF8, 0, t.c_str(), -1, w.data(), static_cast<int>(w.size()));
            SetWindowTextW(hwnd, w.c_str());
            return;
        }
        std::snprintf(title, sizeof(title),
                      txt("Vagrant Story Native Port [%s | %s%s | Sound: %s] - F11: Fullscreen | F3: Aspect | Shift+F3: Widen 3D | F4: Shader | M: Mute | Tab: Fast",
                          "Vagrant Story Native Port [%s | %s%s | Ses: %s] - F11: Tam ekran | F3: Oran | Shift+F3: 3D genişlet | F4: Shader | M: Ses | Tab: Hızlı"),
                      backend, launcher::aspect_name(aspect), widescreen ? txt(" wide 3D", " geniş 3D") : "", sound);
        // UTF-8 (Turkish letters)
        std::wstring w(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, title, -1, nullptr, 0)), L'\0');
        if (!w.empty()) MultiByteToWideChar(CP_UTF8, 0, title, -1, w.data(), static_cast<int>(w.size()));
        SetWindowTextW(hwnd, w.c_str());
    }
};

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* st = reinterpret_cast<Win32HostState*>(GetWindowLongPtrA(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_SIZE:
            if (st && st->d3d && st->d3d->is_initialized() && wparam != SIZE_MINIMIZED) {
                st->d3d->resize(LOWORD(lparam), HIWORD(lparam));
            }
            break;
        case WM_SIZING: {
            // Dragging a window edge keeps the chosen aspect ratio (not in "fill" mode)
            const float a = st ? launcher::ASPECT_VALUES[std::clamp(st->aspect, 0, launcher::ASPECT_COUNT - 1)] : 0.0f;
            if (a <= 0.0f) break;
            auto* r = reinterpret_cast<RECT*>(lparam);
            RECT frame{0, 0, 0, 0};
            AdjustWindowRect(&frame, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)), FALSE);
            const int fw = frame.right - frame.left, fh = frame.bottom - frame.top;
            const int cw = (r->right - r->left) - fw, ch = (r->bottom - r->top) - fh;
            if (wparam == WMSZ_LEFT || wparam == WMSZ_RIGHT) {
                r->bottom = r->top + static_cast<LONG>(static_cast<float>(cw) / a + 0.5f) + fh; // Width drives
            } else {
                const LONG w = static_cast<LONG>(static_cast<float>(ch) * a + 0.5f) + fw;         // Height drives
                if (wparam == WMSZ_TOPLEFT || wparam == WMSZ_BOTTOMLEFT) r->left = r->right - w;
                else r->right = r->left + w;
            }
            return TRUE;
        }
        case WM_RBUTTONDOWN:
            // Right mouse button held: the mouse turns the free camera (as the right stick). The
            // cursor is hidden and kept in the window meanwhile; the movement comes as raw input.
            if (st && !st->hidden && !st->menu_open && !st->mouse_look) {
                st->mouse_look = true;
                st->mouse_dx = st->mouse_dy = 0;
                SetCapture(hwnd);
                RECT r{};
                GetClientRect(hwnd, &r);
                MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
                ClipCursor(&r);
                ShowCursor(FALSE);
            }
            return 0;
        case WM_RBUTTONUP:
        case WM_CAPTURECHANGED:
        case WM_KILLFOCUS:
            if (st && st->mouse_look) {
                st->mouse_look = false;
                if (msg != WM_CAPTURECHANGED) ReleaseCapture();
                ClipCursor(nullptr);
                ShowCursor(TRUE);
            }
            if (msg == WM_RBUTTONUP) return 0;
            break;
        case WM_INPUT:
            if (st && st->mouse_look) {
                RAWINPUT ri{};
                UINT size = sizeof(ri);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
                    ri.header.dwType == RIM_TYPEMOUSE && (ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    st->mouse_dx += ri.data.mouse.lLastX;
                    st->mouse_dy += ri.data.mouse.lLastY;
                }
            }
            break;
        case WM_SYSKEYDOWN:
            // Alt+Enter: toggle fullscreen (bit 29 = Alt held)
            if (st && wparam == VK_RETURN && (lparam & (1 << 29)) != 0) {
                st->toggle_fullscreen(hwnd);
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (st && st->menu_open) { // The in-game menu takes every key while it is open
                st->menu_keys.push_back(wparam);
                return 0;
            }
            if (st && wparam == VK_F1) {
                st->menu_open = true;
                return 0;
            }
            if (wparam == VK_ESCAPE) {
                if (st && st->fullscreen) {
                    st->toggle_fullscreen(hwnd); // Leave fullscreen first so the dialog is visible
                }
                const int answer = MessageBoxW(hwnd,
                    txt(L"Quit the game?\n\nProgress you have not saved in the game will be lost.",
                        L"Oyundan çıkmak istiyor musunuz?\n\nOyunda kaydetmediğiniz ilerleme kaybolur."),
                    L"Vagrant Story", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
                if (answer == IDYES) {
                    host_log("Esc: quit confirmed");
                    PostQuitMessage(0);
                }
                return 0;
            }
            if (st && wparam == VK_F11) {
                st->toggle_fullscreen(hwnd);
            } else if (st && wparam == VK_F2) {
                st->show_full_vram = !st->show_full_vram;
            } else if (st && wparam == VK_F3) {
                if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
                    st->widescreen = !st->widescreen;            // Shift+F3: widen 3D on/off
                } else {
                    st->aspect = (st->aspect + 1) % launcher::ASPECT_COUNT; // F3: next aspect ratio
                    st->widescreen = st->aspect != 0; // A wider ratio widens the view (not a stretched 4:3)
                }
                st->fit_window_to_aspect(hwnd);
                st->apply_gte_widening(hwnd);
                st->update_window_title(hwnd);
            } else if (st && wparam == VK_F4) {
                if (st->d3d && st->d3d->is_initialized()) {
                    st->d3d->cycle_shader_mode();
                    st->update_window_title(hwnd);
                }
            } else if (st && wparam == 'M') {
                if (st->audio) {
                    st->audio->toggle_mute();
                    st->update_window_title(hwnd);
                }
            } else if (st && wparam == VK_F5) {
                st->state_op = Win32HostState::OP_SAVE;
                st->rt->request_break();
            } else if (st && wparam == VK_F7) {
                st->state_op = Win32HostState::OP_LOAD;
                st->rt->request_break();
            } else if (st && wparam == VK_F6) {
                st->state_slot = st->state_slot % 5 + 1;
                st->show_slot(hwnd);
            } else if (st && wparam == 'P') {
                st->photo_toggle = true; // Photo mode on / off (the main loop does it)
                st->rt->request_break();
            } else if (st && wparam == VK_F9) {
                st->show_stats = !st->show_stats; // The frame loop sets the box text
            } else if (st && wparam == VK_F12) {
                if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
                    st->rt->gpu().dump_ppm("vram_snapshot.ppm", true); // Developers: the whole VRAM
                    std::cout << "[vs_host] VRAM picture saved: vram_snapshot.ppm\n";
                } else {
                    st->screenshot_requested = true; // Taken at the next picture (see the main loop)
                }
            }
            break;
        case WM_CLOSE:
            host_log("Window closing (WM_CLOSE)");
            break; // DefWindowProc destroys the window
        case WM_DESTROY:
            host_log("Window destroyed, quit requested");
            start_exit_watchdog();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}
#endif

} // namespace

namespace vsport { void dump_halt_trace(); }
using vsport::dump_halt_trace;

int main(int argc, char** argv) {
#if defined(_WIN32) && defined(VSPORT_GUI_SUBSYSTEM)
    // VagrantStory.exe is a GUI-subsystem build (no console window on double-click). When it is
    // started from a terminal, write the log there instead.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
#endif
#ifdef _WIN32
    // Crisp settings window and exact pixel sizes on high-DPI displays (no bitmap stretching)
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
    std::filesystem::path disc_path;
    std::filesystem::path sbi_path;
    std::filesystem::path memcard_path;
    std::filesystem::path dump_ppm_path;
    std::filesystem::path dump_disp_path;
    std::filesystem::path dump_wav_path;
    std::filesystem::path dump_ram_path;
    bool headless   = false;
    bool self_demo  = false;
    bool use_aot    = true;
    bool auto_start = false;
    bool sw_present = false;
    bool test_d3d11 = false;
    float widen_aspect = 0.0f; // --widen A (0 = off)
    int rim_mode = -1;         // --rim N (-1 = from settings / default)
    bool perf = false;         // --perf
    std::filesystem::path frame_times_path; // --frame-times FILE: when each vblank was shown (pacing diagnostics)
    int gpu_hr = -1;           // --gpu-hr (1) / --cpu-hr (0); -1 = from settings (window) or CPU (headless)
    std::filesystem::path cheats_path; // --cheats FILE
    std::filesystem::path save_state_path, load_state_path; // --save-state FILE N / --load-state FILE
    u32 save_state_vblank = 0, until_vblank = 0, break_every = 0;
    int overclock = -1;       // --overclock PERCENT (-1 = from settings / 100)
    int rumble_flag = -1;      // --rumble 0/1: DualShock + vibration (-1 = from settings; headless default off)
    std::string adapter_name;  // --adapter NAME: graphics card (empty = settings / automatic)
    bool have_adapter = false;
    bool hidden_window = false; // --hidden
    int aspect_flag = -1;       // --aspect N: picture aspect index (4 = 16:9, 5 = 21:9, 6 = 32:9, 7 = fill), -1 = from settings
    int widescreen_flag = -1;   // --widescreen 0/1: widen the 3D view (Shift+F3), -1 = from settings
    bool no_throttle = false;   // --no-throttle
    std::string window_dump_path; // --window-dump FILE N
    u32 window_dump_frame = 0;
    int pgxp_mode = -1;       // --pgxp N (-1 = from settings / default 2)
    std::filesystem::path series_dir; // --dump-series DIR N
    u32 series_every = 0;
    u32 series_from  = 0;
    u64 max_cycles  = 2'000'000ull;
    u32 internal_scale = 0; // --scale N (0 = from settings / native)
    std::filesystem::path texdump_dir, texpack_dir; // --texdump DIR / --texpack DIR
    int interp_flag = -1;                           // --interp 0/1: frame interpolation (-1 = from settings)
    bool show_fps_flag = false;                     // --show-fps: speed line (as F9)
    bool show_timer_flag = false;                   // --show-timer: the game's play time
    int cutscene_speed_flag = 0;                    // --cutscene-speed 1-3 (0 = from settings)
    u32 photo_at_vb = 0;                            // --photo N: photo mode on at vblank N (test)
    bool no_notices_flag = false;                   // --no-notices: no notices on the picture (picture tests)
    bool gpu_thread_flag = false;                   // --gpu-thread: drawing on a second thread (test)
    bool analog_walk_flag = false;                 // --analog-walk: left stick walks at any angle
    int presents_flag = 0;                         // --presents N: pictures per game frame 1-4 (0 = from the screen)
    int show_slot_flag = 0;                         // --show-slot N: the F6 slot notice at start (diagnostics)
    bool instant_text_flag = false;                 // --instant-text: dialogue text at once
    u32 show_menu_flag = 0;                         // --show-menu N: open the in-game menu at vblank N (test)
    std::filesystem::path screenshot_dir;           // --screenshot DIR N: F12 picture into DIR at vblank N (test)
    u32 screenshot_at_vb = 0;
    bool hide_2d_flag = false;                      // --hide-2d: no 2D layer in the upscaled picture
#ifdef _WIN32
    std::vector<WPARAM> menu_test_keys;             // --menu-keys: keys fed to the menu (test)
#endif
    u32 simulate_lost_vb = 0;                       // --simulate-device-lost N: act as if the device was lost at vblank N
    int color_filter_flag = -1;                     // --color-filter 0..3 (-1 = from settings)
    int runahead_flag = -1;                         // --runahead N: vblanks run ahead (-1 = from settings)
    int pal60_flag = -1;                            // --pal60 0/1: PAL disc at 60 Hz (-1 = from settings)
    std::filesystem::path interp_dump_dir;          // --dump-interp DIR FROM: pictures around vblank FROM (headless)
    u32 interp_dump_from = 0;
    int reverb_flag = -1;   // --reverb 0/1 (-1 = from settings / on)
    bool cubic_flag = false; // --cubic
    bool depth_flag = false;
    int texture_filter = -1; // --texfilter (1) / --texfilter-sharp (2); -1 = from settings / off
    // Scripted headless input: --press BUTTON@VBLANK[:FRAMES][,...] (e.g. START@560,CROSS@900:4)
    // RS_LEFT / RS_RIGHT / RS_UP / RS_DOWN push the right stick fully (camera tests)
    struct ScriptedPress { u16 bits; u32 at_vblank; u32 frames; float sx = 0.0f, sy = 0.0f, lx = 0.0f, ly = 0.0f; };
    std::vector<ScriptedPress> presses;
    const auto parse_presses = [&](const std::string& spec) -> bool {
        struct Name { const char* n; u16 bit; };
        constexpr Name NAMES[] = {
            {"SELECT", pad::SELECT}, {"START", pad::START}, {"UP", pad::UP}, {"RIGHT", pad::RIGHT},
            {"DOWN", pad::DOWN}, {"LEFT", pad::LEFT}, {"L2", pad::L2}, {"R2", pad::R2},
            {"L1", pad::L1}, {"R1", pad::R1}, {"TRIANGLE", pad::TRIANGLE}, {"CIRCLE", pad::CIRCLE},
            {"CROSS", pad::CROSS}, {"SQUARE", pad::SQUARE},
        };
        struct Stick { const char* n; float x, y; };
        constexpr Stick STICKS[] = {{"RS_LEFT", -1.0f, 0.0f}, {"RS_RIGHT", 1.0f, 0.0f}, {"RS_UP", 0.0f, -1.0f}, {"RS_DOWN", 0.0f, 1.0f}};
        std::size_t pos = 0;
        while (pos < spec.size()) {
            const std::size_t end  = std::min(spec.find(',', pos), spec.size());
            const std::string item = spec.substr(pos, end - pos);
            const std::size_t at   = item.find('@');
            if (at == std::string::npos) return false;
            const std::string name = item.substr(0, at);
            u16 bit = 0;
            for (const auto& n : NAMES) {
                if (name == n.n) bit = n.bit;
            }
            const Stick* stick = nullptr;
            for (const auto& s : STICKS) {
                if (name == s.n) stick = &s;
            }
            float lx = 0.0f, ly = 0.0f; // LS<degrees>: left stick fully pushed that way (clockwise from up), with the D-pad it presses
            if (bit == 0 && stick == nullptr && name.size() > 2 && name.compare(0, 2, "LS") == 0) {
                const double deg = std::atof(name.c_str() + 2) * 3.14159265358979323846 / 180.0;
                lx = static_cast<float>(std::sin(deg));
                ly = static_cast<float>(-std::cos(deg));
                if (ly < -0.49f) bit |= pad::UP;
                if (ly > 0.49f) bit |= pad::DOWN;
                if (lx > 0.49f) bit |= pad::RIGHT;
                if (lx < -0.49f) bit |= pad::LEFT;
            }
            if (bit == 0 && stick == nullptr) return false;
            char* rest = nullptr;
            const u32 vb = static_cast<u32>(std::strtoul(item.c_str() + at + 1, &rest, 10));
            const u32 frames = (rest && *rest == ':') ? static_cast<u32>(std::strtoul(rest + 1, nullptr, 10)) : 8u;
            presses.push_back({bit, vb, frames, stick ? stick->x : 0.0f, stick ? stick->y : 0.0f, lx, ly});
            pos = end + 1;
        }
        return true;
    };

    // Paths come from the Unicode command line: argv only holds the system code page's letters
    const auto path_arg = [&](int i, std::size_t skip) {
#ifdef _WIN32
        int n = 0;
        if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n)) {
            const std::filesystem::path p = (n == argc) ? std::filesystem::path(std::wstring(w[i]).substr(skip))
                                                        : std::filesystem::path(argv[i] + skip);
            LocalFree(w);
            return p;
        }
#endif
        return std::filesystem::path(argv[i] + skip);
    };
    bool play_flag = false; // --play: start at once with the saved settings (launchers, shortcuts)
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if ((arg == "--disc" || arg == "-d") && i + 1 < argc) {
            disc_path = path_arg(++i, 0);
        } else if (arg.rfind("--disc=", 0) == 0) {
            disc_path = path_arg(i, 7);
        } else if (arg == "--sbi" && i + 1 < argc) {
            sbi_path = path_arg(++i, 0);
        } else if (arg.rfind("--sbi=", 0) == 0) {
            sbi_path = path_arg(i, 6);
        } else if (arg == "--play") {
            play_flag = true;
        } else if (arg == "--memcard" && i + 1 < argc) {
            memcard_path = argv[++i];
        } else if (arg == "--scale" && i + 1 < argc) {
            internal_scale = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--texfilter") {
            texture_filter = 1;
        } else if (arg == "--ra-hash" && i + 1 < argc) {
            // Diagnostics: the RetroAchievements hash of a disc image (no login needed)
            char hash[33] = {};
            rc_hash_init_default_cdreader();
            const int ok = rc_hash_generate_from_file(hash, RC_CONSOLE_PLAYSTATION, argv[++i]);
            std::printf("[vs_host] RetroAchievements hash: %s\n", ok ? hash : "(could not be computed)");
            return ok ? 0 : 1;
        } else if (arg == "--pal60" && i + 1 < argc) {
            pal60_flag = std::atoi(argv[++i]) != 0 ? 1 : 0;
        } else if (arg == "--runahead" && i + 1 < argc) {
            runahead_flag = std::clamp(std::atoi(argv[++i]), 0, 3);
        } else if (arg == "--show-fps") {
            show_fps_flag = true;
        } else if (arg == "--show-timer") {
            show_timer_flag = true;
        } else if (arg == "--analog-walk") {
            analog_walk_flag = true;
        } else if (arg == "--presents" && i + 1 < argc) {
            presents_flag = std::clamp(std::atoi(argv[++i]), 1, 4);
        } else if (arg == "--no-notices") {
            no_notices_flag = true;
        } else if (arg == "--photo" && i + 1 < argc) {
            photo_at_vb = static_cast<u32>(std::atoi(argv[++i]));
        } else if (arg == "--cutscene-speed" && i + 1 < argc) {
            cutscene_speed_flag = std::clamp(std::atoi(argv[++i]), 1, 3);
        } else if (arg == "--simulate-device-lost" && i + 1 < argc) {
            simulate_lost_vb = static_cast<u32>(std::atoi(argv[++i]));
        } else if (arg == "--show-menu" && i + 1 < argc) {
            show_menu_flag = static_cast<u32>(std::atoi(argv[++i])); // Test: open the menu at vblank N
#ifdef _WIN32
        } else if (arg == "--menu-keys" && i + 1 < argc) {
            // Test: keys for the menu, e.g. DOWN,DOWN,RIGHT,ENTER
            std::string list = argv[++i];
            std::size_t p = 0;
            while (p <= list.size()) {
                const std::size_t c = list.find(',', p);
                const std::string k = list.substr(p, c == std::string::npos ? std::string::npos : c - p);
                if (k == "UP") menu_test_keys.push_back(VK_UP);
                else if (k == "DOWN") menu_test_keys.push_back(VK_DOWN);
                else if (k == "LEFT") menu_test_keys.push_back(VK_LEFT);
                else if (k == "RIGHT") menu_test_keys.push_back(VK_RIGHT);
                else if (k == "ENTER") menu_test_keys.push_back(VK_RETURN);
                if (c == std::string::npos) break;
                p = c + 1;
            }
#endif
        } else if (arg == "--screenshot" && i + 2 < argc) {
            screenshot_dir = argv[++i]; // Test: an F12 screenshot into DIR at vblank N
            screenshot_at_vb = static_cast<u32>(std::atoi(argv[++i]));
        } else if (arg == "--hide-2d") {
            hide_2d_flag = true;
        } else if (arg == "--instant-text") {
            instant_text_flag = true;
        } else if (arg == "--show-slot" && i + 1 < argc) {
            show_slot_flag = std::clamp(std::atoi(argv[++i]), 1, 5);
        } else if (arg == "--color-filter" && i + 1 < argc) {
            color_filter_flag = std::clamp(std::atoi(argv[++i]), 0, COLOR_FILTER_COUNT - 1);
        } else if (arg == "--interp" && i + 1 < argc) {
            interp_flag = std::atoi(argv[++i]) != 0 ? 1 : 0;
        } else if (arg == "--dump-interp" && i + 1 < argc) {
            interp_dump_dir = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') interp_dump_from = static_cast<u32>(std::atoi(argv[++i]));
            std::error_code ec;
            std::filesystem::create_directories(interp_dump_dir, ec);
        } else if (arg == "--texdump" && i + 1 < argc) {
            texdump_dir = argv[++i];
        } else if (arg == "--texpack" && i + 1 < argc) {
            texpack_dir = argv[++i];
        } else if (arg == "--reverb" && i + 1 < argc) {
            reverb_flag = std::atoi(argv[++i]) != 0 ? 1 : 0;
        } else if (arg == "--cubic") {
            cubic_flag = true;
        } else if (arg == "--depth") {
            depth_flag = true; // Experimental depth buffer (see PsxGpu::set_depth_buffer)
        } else if (arg == "--texfilter-sharp") {
            texture_filter = 2;
        } else if (arg == "--hidden") {
            hidden_window = true; // Tests: invisible window, no real input
        } else if (arg == "--aspect" && i + 1 < argc) {
            aspect_flag = std::atoi(argv[++i]);
        } else if (arg == "--widescreen" && i + 1 < argc) {
            widescreen_flag = std::atoi(argv[++i]) != 0 ? 1 : 0;
        } else if (arg == "--no-throttle") {
            no_throttle = true;   // Tests: run as fast as possible instead of real time
        } else if (arg == "--window-dump" && i + 2 < argc) {
            window_dump_path  = argv[++i]; // Tests: save the window picture at frame N, then quit
            window_dump_frame = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--gpu-hr") {
            gpu_hr = 1; // Draw the upscaled picture on the graphics card (Direct3D 11)
        } else if (arg == "--adapter" && i + 1 < argc) {
            adapter_name = argv[++i]; // Graphics card by name ("" = automatic, the most powerful)
            have_adapter = true;
        } else if (arg == "--settings-dump" && i + 1 < argc) {
            // Diagnostics: save each page of the settings window (opened off-screen) as BMP, then quit
            std::filesystem::path dir = argv[++i];
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            launcher::dump_settings_window(launcher::load_settings(launcher::settings_path()), dir);
            return 0;
        } else if (arg == "--save-state" && i + 2 < argc) {
            save_state_path   = argv[++i]; // Headless: save the machine state at VBlank N
            save_state_vblank = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--cheats" && i + 1 < argc) {
            cheats_path = argv[++i]; // Cheat code file (see vsport/cheats.hpp)
        } else if (arg == "--load-state" && i + 1 < argc) {
            load_state_path = argv[++i];   // Headless: start from a saved state
        } else if (arg == "--until-vblank" && i + 1 < argc) {
            until_vblank = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10)); // Headless: stop at VBlank N
        } else if (arg == "--break-every" && i + 1 < argc) {
            break_every = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));  // Diagnostics
        } else if (arg == "--overclock" && i + 1 < argc) {
            overclock = std::atoi(argv[++i]);
        } else if (arg == "--rumble" && i + 1 < argc) {
            rumble_flag = std::atoi(argv[++i]) != 0 ? 1 : 0;
        } else if (arg == "--cpu-hr") {
            gpu_hr = 0; // Draw the upscaled picture on the processor (software)
        } else if (arg == "--frame-times" && i + 1 < argc) {
            frame_times_path = path_arg(++i, 0);
        } else if (arg == "--perf") {
            perf = true; // Headless: print speed every 250 frames
        } else if (arg == "--pgxp" && i + 1 < argc) {
            // Vertex precision in the upscaled picture: 0 = off, 1 = no wobble, 2 = + perspective textures
            pgxp_mode = std::clamp(std::atoi(argv[++i]), 0, 2);
        } else if (arg == "--rim" && i + 1 < argc) {
            // Character rim light: 0 = soft, 1 = sharp, 2 = off
            rim_mode = std::clamp(std::atoi(argv[++i]), 0, 2);
        } else if (arg == "--widen" && i + 1 < argc) {
            // Headless diagnostics: widen the 3D view to this aspect ratio (e.g. 1.7778 for 16:9)
            const float a = std::strtof(argv[++i], nullptr);
            if (a > 0.0f) widen_aspect = a;
        } else if (arg == "--gpu-thread") {
            gpu_thread_flag = true; // Test: drawing on a second thread (native 1x only, as on the Switch)
        } else if (arg == "--headless") {
            headless = true;
        } else if (arg == "--self-demo") {
            self_demo = true;
        } else if (arg == "--no-aot") {
            use_aot = false;
        } else if (arg == "--auto-start") {
            auto_start = true;
        } else if (arg == "--software-present") {
            sw_present = true;
        } else if (arg == "--test-d3d11") {
            test_d3d11 = true;
        } else if (arg == "--cycles" && i + 1 < argc) {
            max_cycles = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--dump-vram" && i + 1 < argc) {
            dump_ppm_path = argv[++i];
        } else if (arg == "--dump-display" && i + 1 < argc) {
            dump_disp_path = argv[++i];
        } else if (arg == "--dump-series" && i + 2 < argc) {
            series_dir   = argv[++i];
            series_every = static_cast<u32>(std::max(1, std::atoi(argv[++i])));
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                series_from = static_cast<u32>(std::atoi(argv[++i])); // Optional first frame
            }
            std::error_code ec;
            std::filesystem::create_directories(series_dir, ec);
        } else if (arg == "--dump-wav" && i + 1 < argc) {
            dump_wav_path = argv[++i];
        } else if (arg == "--dump-ram" && i + 1 < argc) {
            dump_ram_path = argv[++i];
        } else if (arg == "--press" && i + 1 < argc) {
            if (!parse_presses(argv[++i])) {
                std::cerr << "[ERROR] --press format: BUTTON@VBLANK[:FRAMES][,...] (e.g. START@560,CROSS@900:4)\n";
                return 1;
            }
        }
    }

#ifdef _WIN32
    if (test_d3d11) {
        WNDCLASSA twc{};
        twc.lpfnWndProc   = DefWindowProcA;
        twc.hInstance     = GetModuleHandleA(nullptr);
        twc.lpszClassName = "VsPortD3D11SmokeWnd";
        RegisterClassA(&twc);
        HWND thwnd = CreateWindowExA(0, twc.lpszClassName, "D3D11Test", WS_OVERLAPPEDWINDOW,
                                     0, 0, 640, 480, nullptr, nullptr, twc.hInstance, nullptr);
        PsxRuntime trt;
        step_hardware_self_demo(trt, 0.4f);
        D3D11Renderer td3d;
        std::string terr;
        if (!td3d.initialize(thwnd, 640, 480, &terr)) {
            std::cerr << "[FAIL] D3D11 smoke test failed: " << terr << "\n";
            DestroyWindow(thwnd);
            return 1;
        }
        for (int m = 0; m < 3; ++m) {
            td3d.present_vram(trt.gpu(), false, m == 1 ? 16.0f / 9.0f : (m == 2 ? 0.0f : 4.0f / 3.0f), false);
            td3d.cycle_shader_mode();
        }
        std::printf("[PASS] D3D11 + HLSL Shader Model 4.0 verified. GPU: %s\n", td3d.adapter_name().c_str());
        td3d.shutdown();
        DestroyWindow(thwnd);
        return 0;
    }
#endif

    // Errors go to the log and, in windowed mode, to a message box (no console on double-click)
    const auto fail = [&](const std::string& msg) {
        std::cerr << "[ERROR] " << msg << "\n";
#ifdef _WIN32
        if (!headless) {
            launcher::show_message(msg + txt("\n\nTo open the settings window, hold Shift while starting the game.",
                                                  "\n\nAyarlar penceresini açmak için oyunu Shift tuşuna basılı tutarak başlatın."), true);
        }
#endif
        return 1;
    };

    // Settings from VagrantStory.ini, used when the game is started without --disc (double-click) or with --play
    launcher::GameSettings settings;
    bool use_settings = false;

#ifdef _WIN32
    if (!headless) {
        // Windowed game: log start / shutdown steps to VagrantStory.log next to the exe
        g_host_log_t0 = GetTickCount64();
        _wfopen_s(&g_host_log, (launcher::settings_path().parent_path() / L"VagrantStory.log").c_str(), L"w");
        SYSTEMTIME now{};
        GetLocalTime(&now);
        host_log("Started %04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    }
#endif

    if ((disc_path.empty() || play_flag) && !self_demo) {
#ifdef _WIN32
        if (!headless) {
            settings = launcher::load_settings(launcher::settings_path());
            launcher::use_disc(settings, disc_path, sbi_path);
            std::error_code ec;
            const bool disc_ok = !settings.disc.empty() && std::filesystem::exists(settings.disc, ec);
            const bool shift   = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if ((settings.show_launcher && !play_flag) || shift || !disc_ok) {
                host_log("Opening the settings window");
                if (!launcher::run_settings_window(settings)) {
                    host_log("Settings window closed, game not started");
                    return 0; // Player closed the settings window
                }
                host_log("Settings window: Play");
            }
            disc_path    = settings.disc;
            sbi_path     = settings.sbi;
            use_settings = true;
        }
#endif
        if (disc_path.empty()) {
            std::cout << "Usage:\n"
                      << "  vs_host --disc <VagrantStory.cue|.bin|.iso> [--sbi subchannel.sbi] [--headless] [--no-aot] [--cycles N] [--dump-vram vram.ppm]\n"
                      << "  vs_host --self-demo [--headless] [--dump-vram demo.ppm]\n"
                      << "  vs_host            (settings window; choices are saved to VagrantStory.ini)\n"
                      << "  vs_host --play [--disc=FILE] [--sbi=FILE]   (saved settings, no settings window)\n";
            return 1;
        }
    }

    PsxRuntime rt(PSX_RAM_SIZE_2MB);
    CpuContext ctx{};
    DiscImage disc;
    if (widen_aspect > 0.0f) rt.gte().set_widescreen_scale(std::min(1.0f, (4.0f / 3.0f) / widen_aspect));
    if (internal_scale == 0) {
        internal_scale = use_settings ? static_cast<u32>(settings.internal_scale) : 1u;
    }
    rt.gpu().set_internal_scale(internal_scale);
    rt.set_pal60(pal60_flag >= 0 ? pal60_flag == 1 : (use_settings && settings.pal60));
    if (gpu_thread_flag) rt.set_gpu_thread(true);
    rt.set_cpu_overclock(static_cast<u32>(overclock >= 0 ? overclock : (use_settings ? settings.cpu_overclock : 100)));
    // Cheat codes: --cheats FILE (on), or the file next to the exe, applied while switched on in the
    // settings; it is read either way, so the in-game menu can list and switch them
    CheatList cheats;
    bool cheats_on = !cheats_path.empty();
#ifdef _WIN32
    if (cheats_path.empty() && use_settings) {
        cheats_path = launcher::cheats_path();
        cheats_on   = settings.cheats;
    }
#endif
    if (!cheats_path.empty() && std::filesystem::exists(cheats_path)) {
        std::ifstream in(cheats_path, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::string> problems;
        cheats.parse(text, &problems);
        std::printf("[vs_host] Cheat codes: %zu on (%zu defined)\n", cheats.enabled_count(), cheats.cheats().size());
        for (const std::string& p : problems) std::printf("[vs_host] Cheat file, %s\n", p.c_str());
#ifdef _WIN32
        host_log("Cheat codes: %zu on, %zu defined, %zu bad lines", cheats.enabled_count(), cheats.cheats().size(), problems.size());
#endif
    }
    // Controller type: DualShock (vibration) unless switched off
    const bool rumble_on = rumble_flag >= 0 ? rumble_flag == 1 : (use_settings ? settings.rumble : false);
    rt.set_pad_dualshock(rumble_on);
    const bool free_cam_on = use_settings ? settings.free_camera : true;
    InstantText instant_text;
    AnalogWalk analog_walk;
    bool analog_walk_on = analog_walk_flag || (use_settings && settings.analog_walk); // Left stick at any angle
    bool instant_text_on = instant_text_flag || (use_settings && settings.instant_text);
    FreeCamera free_cam;
#ifdef _WIN32
    host_log("Free camera: %s", free_cam_on ? "on (right stick, J/L/I/K)" : "off");
#endif
    bool cam_log_pushed = false; // Game log of right-stick pushes (see the vblank callback)
    FreeCamera::Status cam_log_status = FreeCamera::Status::Idle;
    int cam_log_lines = 0;
#ifdef _WIN32
    // Graphics card: --adapter, else the settings, else automatic (the most powerful one)
    set_preferred_adapter(have_adapter ? adapter_name : (use_settings ? settings.gpu : std::string()));
#else
    (void)have_adapter; (void)sw_present; (void)hidden_window; (void)no_throttle;
#endif
    // Upscaled picture on the graphics card; on any failure the processor (software) keeps drawing
    const auto use_gpu_hr = [&rt](void* device) {
#ifndef _WIN32
        (void)device;
        std::printf("[vs_host] No graphics card renderer on this system, using the processor\n");
        (void)rt;
        return;
#else
        std::string err;
        auto b = make_d3d11_hr_backend(device, &err);
        if (b) {
            rt.gpu().set_hr_backend(std::move(b));
            if (rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view()) {
                std::printf("[vs_host] Upscaled picture drawn on the graphics card (Direct3D 11)\n");
                return;
            }
            err = "could not create the target texture";
            rt.gpu().set_hr_backend(make_software_hr_backend());
        }
        std::printf("[vs_host] Graphics card renderer failed to start (%s), using the processor\n", err.c_str());
#endif
    };
    if (gpu_hr == 1 && headless && internal_scale > 1u) {
        use_gpu_hr(nullptr); // Headless: an own Direct3D 11 device
    }
    if (texture_filter < 0) texture_filter = use_settings ? settings.texture_filter : 0;
    rt.gpu().set_texture_filtering(texture_filter != 0);
    rt.gpu().set_texture_filter_sharp(texture_filter == 2);
    rt.gpu().set_depth_buffer(depth_flag);
    rt.spu().set_reverb_enabled(reverb_flag >= 0 ? reverb_flag == 1 : (use_settings ? settings.reverb : true));
    rt.spu().set_cubic_interpolation(cubic_flag || (use_settings && settings.audio_cubic));
    TextureReplacer texrep;
    if (texpack_dir.empty() && use_settings && settings.texture_pack) texpack_dir = launcher::texture_pack_dir();
    if (texdump_dir.empty() && use_settings && settings.texture_dump) texdump_dir = launcher::texture_pack_dir() / "_dokum";
    if (!texpack_dir.empty()) {
        const std::size_t n = texrep.scan(texpack_dir);
        std::printf("[vs_host] Texture pack: %zu replacement textures (%s)\n", n, path_text(texpack_dir).c_str());
        if (n) host_log("Texture pack: %zu replacement textures", n);
    }
    if (!texdump_dir.empty()) texrep.set_dump_dir(texdump_dir);
    if (texrep.active()) rt.gpu().set_texture_replacer(&texrep);
    rt.gpu().set_frame_interpolation(interp_flag >= 0 ? interp_flag == 1 : (use_settings && settings.frame_interp));
    if (pgxp_mode < 0) pgxp_mode = use_settings ? settings.pgxp : 2;
    rt.pgxp().set_enabled(pgxp_mode > 0 && rt.gpu().internal_scale() > 1u);
    rt.gpu().set_perspective_textures(pgxp_mode >= 2);
    if (rim_mode >= 0) {
        rt.gpu().set_rim_light(static_cast<PsxGpu::RimLight>(rim_mode));
    } else if (use_settings) {
        rt.gpu().set_rim_light(static_cast<PsxGpu::RimLight>(std::clamp(settings.rim_light, 0, 2)));
    }

#ifdef VSPORT_HAS_AOT_MODULES
    if (use_aot && !self_demo) {
        const std::size_t aot_cnt = register_all_generated_modules(rt);
        std::printf("[vs_host] Native C++20 AOT active: %zu compiled functions registered.\n", aot_cnt);
        std::fflush(stdout);
    }
#else
    (void)use_aot;
#endif

    if (!disc_path.empty()) {
        std::string err;
        if (!disc.open(disc_path, &err)) {
            return fail(txt("Could not open the disc: ", "Disk açılamadı: ") + err);
        }
        if (!sbi_path.empty() && !disc.load_sbi(sbi_path, &err)) {
            return fail(err);
        }
        if (disc.subq_override_count() > 0) {
            std::printf("[vs_host] Subchannel data loaded: %s (%zu sectors)\n",
                        path_text(disc.sbi_path()).c_str(), disc.subq_override_count());
        } else if (disc.volume_id() == "SLES-02754") {
            std::printf("[vs_host] WARNING: this PAL disc is LibCrypt protected; without the disc's .sbi subchannel file\n"
                        "          the game stays on 'NOW LOADING' after New Game. Put the .sbi next to the .cue\n"
                        "          with the same name, or pass it with --sbi <file>.\n");
        }
        std::fflush(stdout);
        rt.attach_disc(&disc);
#ifdef _WIN32
        // LiveSplit: where the PS1 RAM is and which disc runs (see g_livesplit)
        g_livesplit.ram      = reinterpret_cast<u64>(rt.ram_span().data());
        g_livesplit.ram_size = static_cast<u32>(rt.ram_span().size());
        std::snprintf(const_cast<char*>(g_livesplit.disc), sizeof(g_livesplit.disc), "%s", disc.volume_id().c_str());
#endif

        // Memory card 1: --memcard, else the settings / default saves\VagrantStory_kart1.mcr
        if (memcard_path.empty()) {
            memcard_path = (use_settings && !settings.memcard.empty()) ? settings.memcard
                                                                       : launcher::default_memcard_path();
        }
        if (rt.attach_memory_card(0, memcard_path, &err)) {
            std::printf("[vs_host] Memory card 1: %s (%u blocks used)\n", path_text(memcard_path).c_str(),
                        rt.memory_card(0).used_blocks());
        } else {
            std::fprintf(stderr, "[WARNING] Could not open the memory card, saving will not work: %s\n", err.c_str());
#ifdef _WIN32
            if (!headless) launcher::show_message(txt("Could not open the memory card; saving in the game will not work:\n",
                                                     "Hafıza kartı açılamadı, oyunda kayıt yapılamayacak:\n") + err, true);
#endif
        }

        const auto cnf = disc.parse_system_cnf();
        if (!cnf.has_value()) {
            return fail(txt("SYSTEM.CNF not found on the disc; this does not look like a PlayStation game disc.",
                               "Diskte SYSTEM.CNF bulunamadı; bu bir PlayStation oyun diski değil gibi görünüyor."));
        }

        const auto exe_bytes = disc.extract_file(cnf->boot_path);
        PsxExeImage exe{};
        if (!parse_psx_exe(exe_bytes, exe, &err)) {
            return fail(txt("Could not read the PS-X EXE: ", "PS-X EXE okunamadı: ") + err);
        }

        rt.load_exe(exe, ctx);
        std::printf("[vs_host] Loaded: %s (Entry PC=0x%08X, GP=0x%08X, SP=0x%08X)\n",
                    cnf->boot_path.c_str(), ctx.pc, ctx.get_reg(reg::GP), ctx.get_reg(reg::SP));
        std::fflush(stdout);
    }

    if (headless) {
        if (self_demo) {
            step_hardware_self_demo(rt, 0.55f);
        } else {
            bool save_pending = false;
            if (!load_state_path.empty()) {
                std::ifstream in(load_state_path, std::ios::binary);
                std::vector<u8> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const bool ok = rt.load_state(std::move(data), ctx);
                std::printf("[vs_host] State load: %s (vblank %u)\n", ok ? "ok" : "FAILED", rt.vblank_count());
            }
            // --dump-wav in headless mode records the whole run (the SPU itself keeps only ~60 ms)
            std::vector<s16> wav_all;
            const bool record_wav = !dump_wav_path.empty();
            {
                rt.set_vblank_callback([&rt, &ctx, &presses, auto_start, &series_dir, series_every, series_from, perf, rumble_flag, &cheats,
                                        save_state_vblank, until_vblank, break_every, &save_pending, record_wav, &wav_all,
                                        &interp_dump_dir, interp_dump_from]() {
                    const u32 vb = rt.vblank_count();
                    if (!interp_dump_dir.empty() && vb >= interp_dump_from && vb < interp_dump_from + 40u) {
                        // Diagnostics: what would be presented at each vblank (m = main, i = in-between)
                        char name[32];
                        rt.gpu().flush_hr();
                        if (rt.gpu().showing_interpolated()) {
                            std::snprintf(name, sizeof(name), "v%06u_i.ppm", vb);
                            rt.gpu().dump_interpolated_ppm(interp_dump_dir / name);
                        } else {
                            std::snprintf(name, sizeof(name), "v%06u_m.ppm", vb);
                            rt.gpu().dump_ppm(interp_dump_dir / name, false);
                        }
                    }
                    if (record_wav) {
                        std::vector<s16> chunk;
                        rt.spu().pop_samples(chunk, 1u << 20);
                        wav_all.insert(wav_all.end(), chunk.begin(), chunk.end());
                    }
                    if (save_state_vblank != 0 && vb == save_state_vblank) {
                        save_pending = true;
                        rt.request_break();
                    }
                    if (break_every != 0 && vb % break_every == 0) rt.request_break(); // Diagnostics: unwind often
                    if (until_vblank != 0 && vb >= until_vblank) ctx.halted = true;
                    if (perf && vb % 250u == 0) {
                        // Diagnostics: emulation speed over the last 250 frames (5 s of PAL game time)
                        static auto last = std::chrono::steady_clock::now();
                        const auto now = std::chrono::steady_clock::now();
                        const double sec = std::chrono::duration<double>(now - last).count();
                        last = now;
                        std::printf("[perf] vblank %u: %.0f fps (%.2fx real time) | GPU primitives: %llu\n", vb, 250.0 / sec,
                                    (250.0 / sec) / (rt.video_60hz() ? 60.0 : 50.0), static_cast<unsigned long long>(rt.gpu().primitives_drawn()));
                        std::fflush(stdout);
                    }
                    if (series_every > 0 && vb >= series_from && vb % series_every == 0) {
                        // Diagnostics: displayed picture every N frames (upscaled when --scale > 1)
                        char name[32];
                        std::snprintf(name, sizeof(name), "f%06u.ppm", vb);
                        rt.gpu().dump_ppm(series_dir / name, false);
                    }
                    u16 pressed = 0;
                    if (auto_start && vb >= 350u && (vb % 60u) >= 10u && (vb % 60u) <= 18u) {
                        pressed |= pad::START;
                    }
                    for (const auto& p : presses) {
                        if (vb >= p.at_vblank && vb < p.at_vblank + p.frames) pressed |= p.bits;
                    }
                    rt.set_pad_buttons(static_cast<u16>(~pressed));
                    cheats.apply(rt);
                    if (rumble_flag == 1) { // Diagnostics: print vibration changes
                        static int last = -1;
                        const int now_v = (rt.pad_motor_small() ? 256 : 0) | rt.pad_motor_large();
                        if (now_v != last) {
                            std::printf("[rumble] vblank %u: small=%d large=%u\n", vb, rt.pad_motor_small() ? 1 : 0, rt.pad_motor_large());
                            last = now_v;
                        }
                    }
                });
            }
            u64 executed = 0;
#ifdef VSPORT_PROFILE
            const auto prof_t0 = std::chrono::steady_clock::now();
            const u32 prof_vb0 = rt.vblank_count();
            struct ProfPrint {
                PsxRuntime& rt; std::chrono::steady_clock::time_point t0; u32 vb0;
                ~ProfPrint() {
                    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    const u32 vbs = std::max(1u, rt.vblank_count() - vb0);
                    const auto& g = rt.gpu().prof_;
                    static const char* names[8] = {"polygons", "lines", "rectangles", "fills", "VRAM copies", "upload words", "upload tracking", "other"};
                    std::printf("[profile] %u vblanks in %.0f ms (%.3f ms each); per vblank: GPU DMA %.3f ms, SPU %.3f ms\n", vbs, ms, ms / vbs,
                                rt.profile().gpu_ns / 1e6 / vbs, rt.profile().spu_ns / 1e6 / vbs);
                    std::printf("[profile]   hardware ticks %.3f ms per vblank (%.0f ticks)\n", rt.profile().tick_ns / 1e6 / vbs, rt.profile().ticks / static_cast<double>(vbs));
                    std::printf("[profile]   triangle pixels %.0f, rows %.0f per vblank\n", g.tri_pixels / static_cast<double>(vbs), g.tri_rows / static_cast<double>(vbs));
                    for (int i = 0; i < 8; ++i)
                        std::printf("[profile]   %-16s %8.3f ms per vblank (%llu commands)\n", names[i], g.ns[i] / 1e6 / vbs, static_cast<unsigned long long>(g.count[i]));
                }
            } prof_print{rt, prof_t0, prof_vb0};
#ifdef _WIN32
            SamplingProfiler sampler; // Where the time goes, by function (printed at the end)
#endif
#endif
            while (!ctx.halted && executed < max_cycles) {
                executed += rt.run(ctx, max_cycles - executed);
                if (save_pending) {
                    save_pending = false;
                    const std::vector<u8> st = rt.save_state(ctx);
                    std::ofstream out(save_state_path, std::ios::binary);
                    out.write(reinterpret_cast<const char*>(st.data()), static_cast<std::streamsize>(st.size()));
                    std::printf("[vs_host] State saved: vblank %u, %zu bytes\n", rt.vblank_count(), st.size());
                }
            }
            std::printf("[vs_host] Cycles: %llu | Last PC: 0x%08X | VBlank: %u | CD sector: %u (last LBA: 0x%X) | GPU primitives: %llu (%s %ux%u) | MDEC MB: %llu | SPU RAM: %llu B (KON: %llu, XA: %llu, audio: %llu frames) | AOT calls: %llu\n",
                        static_cast<unsigned long long>(executed),
                        ctx.pc,
                        rt.vblank_count(),
                        rt.cdrom().sectors_read(),
                        rt.cdrom().last_read_lba(),
                        static_cast<unsigned long long>(rt.gpu().primitives_drawn()),
                        rt.gpu().is_24bit_display() ? "24-bit" : "15-bit",
                        rt.gpu().display_width(),
                        rt.gpu().display_height(),
                        static_cast<unsigned long long>(rt.mdec().macroblocks_decoded()),
                        static_cast<unsigned long long>(rt.spu().bytes_uploaded()),
                        static_cast<unsigned long long>(rt.spu().key_on_count()),
                        static_cast<unsigned long long>(rt.spu().xa_sectors_decoded()),
                        static_cast<unsigned long long>(rt.spu().frames_rendered()),
                        static_cast<unsigned long long>(rt.aot_dispatch_count()));
            if (ctx.halted) {
                std::printf("[vs_host] CPU halted. PC=0x%08X\n", ctx.pc);
                for (u32 r = 1; r < 32; ++r) std::printf("r%u=%08X%s", r, ctx.get_reg(r), (r % 8 == 0) ? "\n" : " ");
                std::printf("\n");
                dump_halt_trace();
                for (u32 a = 0x801FFE60u; a < 0x801FFFF0u; a += 16u)
                    std::printf("[stack] %08X: %08X %08X %08X %08X\n", a, rt.read32(a), rt.read32(a + 4), rt.read32(a + 8), rt.read32(a + 12));
            }
            if (!rt.tty_output().empty()) {
                std::printf("--- BIOS TTY output ---\n%s\n", rt.tty_output().c_str());
            }
            if (!rt.cdrom().debug_log().empty()) {
                std::printf("--- CD-ROM command log ---\n%s", rt.cdrom().debug_log().c_str());
            }
            if (rt.gpu().frame_interpolation()) {
                std::printf("[vs_host] In-between frames: %llu shown, %llu skipped\n", static_cast<unsigned long long>(rt.gpu().interp_shown()),
                            static_cast<unsigned long long>(rt.gpu().interp_skipped()));
            }
            if (texrep.active()) {
                std::printf("[vs_host] Texture replacement: %llu textured primitives, %llu inside one upload (%.1f%%), %llu lookups, %llu hits, %llu dumps, %zu tracked uploads\n",
                            static_cast<unsigned long long>(rt.gpu().repl_considered()), static_cast<unsigned long long>(rt.gpu().repl_in_upload()),
                            rt.gpu().repl_considered() ? 100.0 * static_cast<double>(rt.gpu().repl_in_upload()) / static_cast<double>(rt.gpu().repl_considered()) : 0.0,
                            static_cast<unsigned long long>(texrep.stats.lookups), static_cast<unsigned long long>(texrep.stats.hits),
                            static_cast<unsigned long long>(texrep.stats.dumped), rt.gpu().upload_count());
            }
            if (record_wav) {
                std::vector<s16> chunk;
                rt.spu().pop_samples(chunk, 1u << 20);
                wav_all.insert(wav_all.end(), chunk.begin(), chunk.end());
                std::ofstream out(dump_wav_path, std::ios::binary);
                const u32 bytes = static_cast<u32>(wav_all.size() * sizeof(s16));
                const u32 hdr[] = {0x46464952u, 36u + bytes, 0x45564157u, 0x20746D66u, 16u, 0x00020001u, 44100u, 44100u * 4u, 0x00100004u,
                                   0x61746164u, bytes};
                out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
                out.write(reinterpret_cast<const char*>(wav_all.data()), static_cast<std::streamsize>(bytes));
                std::printf("[vs_host] Sound of the whole run (%.1f s) written as WAV: %s\n", wav_all.size() / 2.0 / 44100.0,
                            path_text(dump_wav_path).c_str());
                dump_wav_path.clear();
            }
        }

        rt.gpu().flush_hr();
        if (!dump_ppm_path.empty()) {
            rt.gpu().dump_ppm(dump_ppm_path, !self_demo);
            std::printf("[vs_host] VRAM picture written: %s\n", path_text(dump_ppm_path).c_str());
        }
        if (!dump_disp_path.empty()) {
            rt.gpu().dump_ppm(dump_disp_path, false);
            std::printf("[vs_host] Display picture written: %s\n", path_text(dump_disp_path).c_str());
        }
        if (!dump_ram_path.empty()) {
            const auto ram = rt.ram_span();
            std::ofstream out(dump_ram_path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(ram.data()), static_cast<std::streamsize>(ram.size()));
            std::printf("[vs_host] PS1 RAM (%zu B) written: %s\n", ram.size(), path_text(dump_ram_path).c_str());
        }
        if (!dump_wav_path.empty()) {
            rt.spu().dump_wav(dump_wav_path);
            std::printf("[vs_host] SPU 44.1 kHz stereo WAV written: %s\n", path_text(dump_wav_path).c_str());
        }
        return 0;
    }

#ifdef _WIN32
    D3D11Renderer d3d;
    Win32AudioOut audio;
    Win32HostState host_state{&rt, &ctx, &d3d, &audio, self_demo};

    WNDCLASSA wc{};
    wc.lpfnWndProc   = HostWndProc;
    wc.hInstance     = GetModuleHandleA(nullptr);
    wc.lpszClassName = "VagrantStoryNativePortWnd";
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    // Window client size: height from the settings (720 by default), width from the aspect ratio;
    // shrunk until it fits the desktop work area
    if (use_settings) {
        host_state.aspect     = std::clamp(settings.aspect, 0, launcher::ASPECT_COUNT - 1);
        host_state.widescreen = settings.widescreen;
    }
    if (aspect_flag >= 0) host_state.aspect = std::clamp(aspect_flag, 0, launcher::ASPECT_COUNT - 1);
    if (widescreen_flag >= 0) host_state.widescreen = widescreen_flag == 1;
    int client_h = use_settings ? settings.window_height : 720;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    RECT wr{};
    for (;;) {
        wr = RECT{0, 0, launcher::window_width_for(client_h, host_state.aspect), client_h};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        if (client_h <= 240 || ((wr.right - wr.left) <= (work.right - work.left) &&
                                (wr.bottom - wr.top) <= (work.bottom - work.top))) {
            break;
        }
        client_h -= 60;
    }
    const int win_w = wr.right - wr.left, win_h = wr.bottom - wr.top;

    HWND hwnd = CreateWindowExA(
        0, wc.lpszClassName,
        "Vagrant Story Native Port",
        WS_OVERLAPPEDWINDOW | (hidden_window ? 0u : WS_VISIBLE),
        work.left + ((work.right - work.left) - win_w) / 2, work.top + ((work.bottom - work.top) - win_h) / 2,
        win_w, win_h,
        nullptr, nullptr, wc.hInstance, nullptr);

    SetWindowLongPtrA(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&host_state));
    host_state.hidden = hidden_window;
    host_log("Game window created (%s)", hwnd ? "ok" : "FAILED");
    if (hwnd && !hidden_window) {
        // Raw mouse movement (WM_INPUT) for the mouse camera: counts, not cursor positions, so it
        // keeps turning at the window edge
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01; // Generic desktop
        rid.usUsage     = 0x02; // Mouse
        rid.hwndTarget  = hwnd;
        if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) host_log("Mouse camera: raw mouse input could not be registered");
    }

    bool gpu_renderer_wanted = false; // Upscaled picture on the graphics card (the in-game menu keeps it so)
    if (!sw_present) {
        std::string d3d_err;
        RECT client{};
        GetClientRect(hwnd, &client);
        if (d3d.initialize(hwnd, static_cast<u32>(client.right), static_cast<u32>(client.bottom), &d3d_err)) {
            if (use_settings) {
                d3d.set_shader_mode(static_cast<UpscaleShaderMode>(settings.filter));
                d3d.set_integer_scaling(settings.integer_scale);
                d3d.set_color_filter(settings.color_filter);
                d3d.set_text_scale(static_cast<float>(settings.text_size) / 100.0f);
                d3d.set_gamma(static_cast<float>(settings.brightness) / 100.0f);
            }
            if (color_filter_flag >= 0) d3d.set_color_filter(color_filter_flag);
            // Default: graphics card (settings "renderer" 0); --gpu-hr / --cpu-hr override
            const bool want_gpu = gpu_hr == 1 || (gpu_hr < 0 && (!use_settings || settings.renderer == 0));
            gpu_renderer_wanted = want_gpu;
            if (!want_gpu && rt.gpu().internal_scale() > 6u) {
                rt.gpu().set_internal_scale(6); // 7x / 8x are far too slow on the processor
                host_log("Processor renderer: internal resolution limited to 6x");
            }
            if (want_gpu && rt.gpu().internal_scale() > 1u) {
                use_gpu_hr(d3d.device_handle()); // Shares the window's device: no CPU copy per frame
            }
            std::printf("[vs_host] Direct3D 11 aktif (%s) - Shader: %s\n",
                        d3d.adapter_name().c_str(), d3d.shader_mode_name());
            host_log("Direct3D 11: %s (presents: %s), upscaled picture %s", d3d.adapter_name().c_str(), d3d.present_mode(),
                     rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view() ? "on the graphics card" : "on the processor");
        } else {
            std::printf("[vs_host] D3D11 failed to start (%s), falling back to GDI.\n", d3d_err.c_str());
            host_log("Direct3D 11 failed to start (%s), GDI", d3d_err.c_str());
        }
    }
    if (audio.initialize(PsxSpu::SAMPLE_RATE)) {
        std::printf("[vs_host] %s 44.1 kHz stereo SPU ADPCM sound output active.\n", audio.backend());
    }
    host_log("Sound: %s", audio.is_open() ? audio.backend() : "could not open");
    Win32GamepadInput gamepad;
    gamepad.set_log([](const char* line) { host_log("%s", line); });
    gamepad.initialize(hwnd);
    host_log("Controller input ready");
    std::printf("[vs_host] Gamepad support active (XInput + DirectInput); controllers can be plugged in at any time.\n");
    std::fflush(stdout);
    if (use_settings) {
        gamepad.set_button_map(settings.pad_map);
        gamepad.set_rumble_strength(settings.rumble_strength);
        audio.set_muted(settings.muted);
        audio.set_volume(static_cast<u32>(settings.volume));
        host_state.show_stats = settings.show_fps;
        host_state.show_timer = settings.show_timer;
        if (settings.fullscreen || launcher::started_from_big_picture()) {
            host_state.toggle_fullscreen(hwnd);
            host_log("Fullscreen");
        }
    }
    if (show_fps_flag) host_state.show_stats = true;
    if (show_timer_flag) host_state.show_timer = true;
    host_state.no_notices = no_notices_flag;
    if (hide_2d_flag) rt.gpu().set_hide_2d(true);
    if (hidden_window) audio.set_muted(true); // Test window: silent, also with settings
    host_state.update_window_title(hwnd);

    std::vector<u32> frame_bgra;
    // --frame-times: vblank, present of that vblank, when its picture was ready, when it was shown
    // (microseconds since the emulation started)
    struct FrameTime { u32 vblank, sub; long long ready_us, shown_us; };
    std::vector<FrameTime> frame_times;
    MSG msg{};
    bool running = true;

    // Real-time frame pacing. The emulated CPU runs far faster than a PS1, so every emulated
    // VBlank waits until its wall-clock slot: 50 Hz for PAL, 60 Hz for NTSC (matching the runtime's
    // VBlank period, so SPU audio stays at 44.1 kHz). Hold Tab to fast-forward.
    // Cutscenes can run 2 or 3 times as fast (setting). Never while a button is held, so menus
    // and dialogue answers keep their pace; the sound skips parts as with Tab.
    int cutscene_speed = std::clamp(cutscene_speed_flag > 0 ? cutscene_speed_flag : (use_settings ? settings.cutscene_speed : 1), 1, 3);
    bool cutscene_fast = false;
    bool high_refresh_on = use_settings ? settings.high_refresh : true; // More in-between pictures on 120 Hz+ screens
    u32 frame_presents = 1;   // Presents in the last vblank (several on high refresh rate screens)
    u32 refresh_check = 0;    // Vblanks until the screen's refresh rate is looked at again
    LARGE_INTEGER qpc_freq{};
    LARGE_INTEGER next_frame{};
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&next_frame);
    const LONGLONG times_start = next_frame.QuadPart;
    const auto time_us = [&] {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return (now.QuadPart - times_start) * 1000000 / qpc_freq.QuadPart;
    };
    long long ready_us = 0;
    const auto note_present = [&](u32 sub) {
        if (!frame_times_path.empty()) frame_times.push_back({rt.vblank_count(), sub, ready_us, time_us()});
    };
    timeBeginPeriod(1);
    // Tab fast-forwards only while the game window is in front: a Tab typed elsewhere (or the one
    // of Alt+Tab) is not the player holding it
    const auto fast_forward_held = [&]() {
        return !hidden_window && GetForegroundWindow() == hwnd && (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
    };
    auto throttle_frame = [&]() {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (fast_forward_held()) {
            next_frame = now;
            return;
        }
        // Cutscene speed-up: N game frames in the time of one
        const LONGLONG period = qpc_freq.QuadPart / (rt.video_60hz() ? 60 : 50) / (cutscene_fast ? cutscene_speed : 1);
        next_frame.QuadPart += period;
        if (now.QuadPart > next_frame.QuadPart + period * 4) {
            next_frame = now; // Far behind (slow frame or window drag): resync instead of racing
            return;
        }
        for (;;) {
            QueryPerformanceCounter(&now);
            const LONGLONG remain = next_frame.QuadPart - now.QuadPart;
            if (remain <= 0) break;
            const LONGLONG ms = remain * 1000 / qpc_freq.QuadPart;
            Sleep(ms > 2 ? static_cast<DWORD>(ms - 1) : 0u);
        }
    };

    // RetroAchievements (softcore): needs a login made in the settings window (token in the ini)
    ra::Achievements achievements;
    if (use_settings && settings.ra_enabled && !settings.ra_token.empty() && !hidden_window) {
        host_log("RetroAchievements: connecting as %s", settings.ra_user.c_str());
        achievements.start(rt, settings.ra_user, settings.ra_token, disc_path,
                           [&](const std::string& m) { host_state.show_notice(hwnd, m, 5000); host_log("%s", m.c_str()); },
                           [&](const std::string& m) { host_log("%s", m.c_str()); });
    }

    // Runahead: after each real vblank (input, sound) the state is saved, N vblanks are run ahead
    // with the same input and the last one is shown, then the saved state is loaded back. The
    // game answers a button N vblanks sooner; it costs N extra emulated vblanks per vblank.
    const int runahead = runahead_flag >= 0 ? runahead_flag : (use_settings ? std::clamp(settings.runahead, 0, 3) : 0);
    int ra_phase = 0;          // 0 = real vblank next, 1..runahead = vblanks ahead
    u32 ra_real_vb = 0;        // Vblank count of the real timeline (what is shown is ra_real_vb + runahead)
    std::vector<u8> ra_state;  // State after the last real vblank

    // Photo mode (field only): the moment is kept as a state and loaded again after every new
    // picture, so the game stands still while the camera is turned, tilted and moved nearer or
    // farther; the HUD is hidden and the sound is dropped meanwhile.
    bool photo_on = false, photo_reload = false, photo_hid_2d = false, photo_interp = false;
    std::vector<u8> photo_state;
    FreeCamera::View photo_view;
    u64 photo_swaps = 0;
    u32 photo_wait = 0;
    u16 photo_prev = 0;
    std::vector<s16> photo_drop;
    u32 photo_vb_lost = 0; // Vblanks the replays took back: test triggers and the speed line go on
    const auto timeline_vb = [&] { return rt.vblank_count() + photo_vb_lost; };
    if (runahead > 0) {
        rt.gpu().set_frame_interpolation(false); // Both re-show frames: not together
        host_log("Run-ahead: %d frames", runahead);
    }

    // Save states: files next to the memory card (slot 0 = automatic "continue" state)
    const bool autosave_on = use_settings && settings.autosave && !hidden_window;
    const bool rewind_on   = use_settings ? settings.rewind : false;
    constexpr u32 REWIND_EVERY_VBLANKS       = 50; // One snapshot per second of PAL game time
    constexpr std::size_t REWIND_MAX_STATES  = 30; // ~30 s, ~110 MB
    std::deque<std::vector<u8>> rewind_states;
    bool snapshot_due = false, rewinding = false, test_save_due = false;
    const std::filesystem::path state_dir =
        (memcard_path.empty() ? launcher::default_memcard_path() : std::filesystem::path(memcard_path)).parent_path();
    host_state.state_dir = state_dir;
    if (show_slot_flag > 0) {
        host_state.state_slot = show_slot_flag;
        host_state.show_slot(hwnd);
        host_state.notice_until = GetTickCount64() + 600000; // Stays for the test picture
    }
    const auto state_file = [&](int slot) {
        return state_dir / (slot == 0 ? std::string("VagrantStory_devam.vss") : "VagrantStory_durum" + std::to_string(slot) + ".vss");
    };
    const auto save_state_file = [&](const std::filesystem::path& path, const std::string& what) {
        const std::vector<u8> st = rt.save_state(ctx);
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(st.data()), static_cast<std::streamsize>(st.size()));
        const bool ok = static_cast<bool>(out);
        host_log("State %s: %s (%zu bytes)", path_text(path.filename()).c_str(), ok ? "saved" : "NOT SAVED", st.size());
        if (ok) {
            // A small picture of the moment (half the native picture) for the F6 slot notice
            std::vector<u32> full, half;
            u32 fw = 0, fh = 0;
            rt.gpu().export_bgra8888(full, fw, fh, false);
            if (fw >= 2 && fh >= 2) {
                const u32 hw = fw / 2, hh = fh / 2;
                half.resize(static_cast<std::size_t>(hw) * hh);
                for (u32 y = 0; y < hh; ++y) {
                    for (u32 x = 0; x < hw; ++x) {
                        const u32 a = full[(2 * y) * fw + 2 * x], b = full[(2 * y) * fw + 2 * x + 1];
                        const u32 c = full[(2 * y + 1) * fw + 2 * x], d = full[(2 * y + 1) * fw + 2 * x + 1];
                        u32 o = 0xFF000000u;
                        for (int sh = 0; sh <= 16; sh += 8) {
                            const u32 s = ((a >> sh) & 0xFFu) + ((b >> sh) & 0xFFu) + ((c >> sh) & 0xFFu) + ((d >> sh) & 0xFFu);
                            o |= ((s + 2u) / 4u) << sh;
                        }
                        half[static_cast<std::size_t>(y) * hw + x] = o;
                    }
                }
                write_thumb_bmp(std::filesystem::path(path).replace_extension(".bmp"), half, hw, hh);
            }
        }
        host_state.show_notice(hwnd, what + (ok ? txt(" saved", " kaydedildi") : txt(" NOT SAVED", " KAYDEDİLEMEDİ")));
        return ok;
    };
    const auto load_state_file = [&](const std::filesystem::path& path, const std::string& what) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            host_state.show_notice(hwnd, what + txt(": nothing saved", ": kayıt yok"));
            return false;
        }
        std::vector<u8> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const bool ok = rt.load_state(std::move(data), ctx);
        host_log("State %s: %s", path_text(path.filename()).c_str(), ok ? "loaded" : "NOT LOADED (damaged or from an older version)");
        host_state.show_notice(hwnd, what + (ok ? txt(" loaded", " yüklendi") : txt(" could not be loaded", " yüklenemedi")));
        return ok;
    };

    // In-game menu (F1, or L3 + R3 on a controller). It runs inside the vblank callback, so the game
    // waits while it is open; the last picture is shown again under it. Changes apply at once and
    // are kept for the next start.
    struct MenuItem {
        std::function<std::string()> text;
        std::function<void(int)> act; // -1 / +1 = left / right, 0 = confirm
    };
    bool quit_armed = false;
    const auto run_menu = [&]() {
        const auto on_off = [](bool b) { return std::string(b ? txt("On", "Açık") : txt("Off", "Kapalı")); };
        const auto wrap = [](int v, int d, int n) { return ((v + d) % n + n) % n; };
        static const char* const FILTER_EN[] = {"Sharp pixels", "Smooth", "CRT", "Sharpened"};
        static const char* const FILTER_TR[] = {"Keskin piksel", "Yumuşak", "CRT", "Keskinleştirilmiş"};
        static const char* const COLOR_EN[] = {"Off", "Protanopia", "Deuteranopia", "Tritanopia"};
        static const char* const COLOR_TR[] = {"Kapalı", "Protanopi", "Döteranopi", "Tritanopi"};
        int color_filter = use_settings ? settings.color_filter : 0;
        std::vector<MenuItem> items;
        bool close = false;
        int page = -1, next_page = 0; // 0 = main menu, 1 = cheat codes (pages change between key presses)
        // A cheat switched in the menu is written to the cheat file at once (only its [Name] line)
        const auto switch_cheat = [&](std::size_t i, bool on) {
            cheats.set_enabled(i, on);
            std::string text;
            {
                std::ifstream in(cheats_path, std::ios::binary);
                text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            std::filesystem::path tmp = cheats_path;
            tmp += ".tmp";
            bool ok = false;
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                const std::string updated = CheatList::with_enabled(text, i, on);
                out.write(updated.data(), static_cast<std::streamsize>(updated.size()));
                ok = out.good();
            }
            std::error_code ec;
            if (ok) std::filesystem::rename(tmp, cheats_path, ec);
            host_log("Cheat \"%s\" %s%s", cheats.cheats()[i].name.c_str(), on ? "on" : "off", ok && !ec ? "" : " (the file could not be written)");
        };
        const auto fill_cheats = [&]() {
            items.push_back({[] { return std::string(txt("Back", "Geri")); }, [&](int d) { if (d == 0) next_page = 0; }});
            items.push_back({[&] { return std::string(txt("Cheat codes\t", "Hile kodları\t")) + on_off(cheats_on); },
                             [&](int) { cheats_on = !cheats_on; if (use_settings) settings.cheats = cheats_on; }});
            if (cheats.cheats().empty()) {
                items.push_back({[] { return std::string(txt("No cheats yet: settings window, Advanced, \"Open cheat file\"",
                                                             "Henüz hile yok: ayarlar penceresi, Gelişmiş, \"Hile dosyasını aç\"")); }, [](int) {}});
            }
            for (std::size_t i = 0; i < cheats.cheats().size(); ++i) {
                items.push_back({[&, i] { return "   " + cheats.cheats()[i].name + "\t" + on_off(cheats.cheats()[i].enabled); },
                                 [&, i](int) { switch_cheat(i, !cheats.cheats()[i].enabled); }});
            }
        };
        const auto fill_main = [&]() {
        items.push_back({[] { return std::string(txt("Continue", "Devam et")); }, [&](int d) { if (d == 0) close = true; }});
        items.push_back({[&] { return txt("Save state (slot ", "Durum kaydet (yuva ") + std::to_string(host_state.state_slot) + ")"; },
                         [&](int d) { if (d == 0) { host_state.state_op = Win32HostState::OP_SAVE; rt.request_break(); close = true; } }});
        items.push_back({[&] { return txt("Load state (slot ", "Durum yükle (yuva ") + std::to_string(host_state.state_slot) + ")"; },
                         [&](int d) { if (d == 0) { host_state.state_op = Win32HostState::OP_LOAD; rt.request_break(); close = true; } }});
        items.push_back({[&] { return std::string(txt("State slot\t", "Durum yuvası\t")) + std::to_string(host_state.state_slot); },
                         [&](int d) { host_state.state_slot = wrap(host_state.state_slot - 1, d == 0 ? 1 : d, 5) + 1; }});
        items.push_back({[&] { return std::string(txt("Aspect ratio\t", "Görüntü oranı\t")) + launcher::aspect_name(host_state.aspect); },
                         [&](int d) {
                             host_state.aspect = wrap(host_state.aspect, d == 0 ? 1 : d, launcher::ASPECT_COUNT);
                             host_state.widescreen = host_state.aspect != 0;
                             host_state.fit_window_to_aspect(hwnd);
                             host_state.apply_gte_widening(hwnd);
                             host_state.update_window_title(hwnd);
                         }});
        items.push_back({[&] { return std::string(txt("Widen 3D view\t", "3D genişlet\t")) + on_off(host_state.widescreen); },
                         [&](int) { host_state.widescreen = !host_state.widescreen; host_state.apply_gte_widening(hwnd); }});
        items.push_back({[&] { const int m = static_cast<int>(d3d.shader_mode()); return std::string(txt("Picture filter\t", "Görüntü filtresi\t")) + txt(FILTER_EN[m], FILTER_TR[m]); },
                         [&](int d) { const int n = wrap(static_cast<int>(d3d.shader_mode()), d == 0 ? 1 : d, static_cast<int>(UPSCALE_SHADER_MODES)); d3d.set_shader_mode(static_cast<UpscaleShaderMode>(n)); }});
        items.push_back({[&] { return std::string(txt("Internal resolution\t", "İç çözünürlük\t")) + std::to_string(rt.gpu().internal_scale()) + "x"; },
                         [&](int d) {
                             const bool on_gpu = rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view();
                             const int top = (gpu_renderer_wanted || on_gpu) ? 8 : 6;
                             const int s = std::clamp(static_cast<int>(rt.gpu().internal_scale()) + (d == 0 ? 1 : d), 1, top);
                             rt.gpu().set_internal_scale(static_cast<u32>(s));
                             if (s > 1 && gpu_renderer_wanted && !(rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view())) use_gpu_hr(d3d.device_handle());
                             rt.pgxp().set_enabled(pgxp_mode > 0 && s > 1);
                         }});
        items.push_back({[&] { return std::string(txt("Frame interpolation\t", "Ara kare\t")) + on_off(rt.gpu().frame_interpolation()); },
                         [&](int) { if (runahead == 0) rt.gpu().set_frame_interpolation(!rt.gpu().frame_interpolation()); refresh_check = 0; }});
        items.push_back({[&] { return std::string(txt("120 Hz+ screens\t", "120 Hz+ ekranlar\t")) +
                                      (high_refresh_on ? txt("More in-between frames", "Daha çok ara kare") : txt("Off", "Kapalı")); },
                         [&](int) { high_refresh_on = !high_refresh_on; refresh_check = 0; }});
        items.push_back({[&] { return std::string(txt("Brightness\t", "Parlaklık\t")) + std::to_string(static_cast<int>(std::lround(d3d.gamma() * 100.0f))) + "%"; },
                         [&](int d) {
                             // 80 .. 150 %, in steps of 10 (Enter: one step up, round)
                             const int now = static_cast<int>(std::lround(d3d.gamma() * 100.0f));
                             const int next = wrap((now - 80) / 10, d == 0 ? 1 : d, 8) * 10 + 80;
                             d3d.set_gamma(static_cast<float>(next) / 100.0f);
                             if (use_settings) settings.brightness = next;
                         }});
        items.push_back({[&] { return std::string(txt("Colour filter\t", "Renk filtresi\t")) + txt(COLOR_EN[color_filter], COLOR_TR[color_filter]); },
                         [&](int d) { color_filter = wrap(color_filter, d == 0 ? 1 : d, COLOR_FILTER_COUNT); d3d.set_color_filter(color_filter); if (use_settings) settings.color_filter = color_filter; }});
        items.push_back({[&] { return std::string(txt("Dialogue text\t", "Diyalog yazısı\t")) + (instant_text_on ? txt("At once", "Bir anda") : txt("Letter by letter", "Harf harf")); },
                         [&](int) { instant_text_on = !instant_text_on; }});
        items.push_back({[&] { return std::string(txt("Left stick walking\t", "Sol çubukla yürüme\t")) +
                                      (analog_walk_on ? txt("Any angle", "Her açıda") : txt("8 directions", "8 yön")); },
                         [&](int) { analog_walk_on = !analog_walk_on; }});
        items.push_back({[&] { return std::string(txt("Cutscene speed\t", "Ara sahne hızı\t")) + (cutscene_speed > 1 ? std::to_string(cutscene_speed) + "x" : std::string(txt("Normal", "Normal"))); },
                         [&](int d) { cutscene_speed = d < 0 ? (cutscene_speed + 1) % 3 + 1 : cutscene_speed % 3 + 1; }});
        items.push_back({[&] { return std::string("PAL 60 Hz\t") + on_off(rt.pal60()); },
                         [&](int) { rt.set_pal60(!rt.pal60()); }});
        items.push_back({[&] { return std::string(txt("Volume\t", "Ses düzeyi\t")) + (audio.is_muted() ? std::string(txt("muted", "kapalı")) : std::to_string(audio.volume()) + "%"); },
                         [&](int d) {
                             if (d == 0) { audio.toggle_mute(); return; }
                             if (audio.is_muted()) audio.toggle_mute();
                             audio.set_volume(static_cast<u32>(std::clamp(static_cast<int>(audio.volume()) + d * 10, 0, 100)));
                         }});
        items.push_back({[&] { return std::string(txt("Speed line (F9)\t", "Hız satırı (F9)\t")) + on_off(host_state.show_stats); },
                         [&](int) { host_state.show_stats = !host_state.show_stats; }});
        items.push_back({[&] { return std::string(txt("Play time (speedruns)\t", "Oyun süresi (speedrun)\t")) + on_off(host_state.show_timer); },
                         [&](int) { host_state.show_timer = !host_state.show_timer; }});
        items.push_back({[&] { return std::string(txt("Text size\t", "Yazı boyutu\t")) + std::to_string(static_cast<int>(std::lround(d3d.text_scale() * 100.0f))) + "%"; },
                         [&](int d) {
                             // 75 / 100 / 125 / 150 %, round
                             const int now = static_cast<int>(std::lround(d3d.text_scale() * 100.0f));
                             const int next = wrap((now - 75) / 25, d == 0 ? 1 : d, 4) * 25 + 75;
                             d3d.set_text_scale(static_cast<float>(next) / 100.0f);
                             if (use_settings) settings.text_size = next;
                         }});
        items.push_back({[&] { return std::string(photo_on ? txt("Photo mode (P)\tOn", "Fotoğraf modu (P)\tAçık") : txt("Photo mode (P)\tOff", "Fotoğraf modu (P)\tKapalı")); },
                         [&](int) { host_state.photo_toggle = true; rt.request_break(); }});
        items.push_back({[&] { return std::string(txt("Hide HUD (screenshots, F12)\t", "HUD'u gizle (ekran görüntüsü, F12)\t")) + on_off(rt.gpu().hide_2d()); },
                         [&](int) { rt.gpu().set_hide_2d(!rt.gpu().hide_2d()); }});
        items.push_back({[&] {
                             std::size_t n = 0;
                             for (const auto& c : cheats.cheats()) n += c.enabled ? 1u : 0u;
                             return std::string(txt("Cheat codes >\t", "Hile kodları >\t")) +
                                    (cheats_on ? std::to_string(n) + " / " + std::to_string(cheats.cheats().size()) + txt(" on", " açık") : on_off(false));
                         },
                         [&](int d) { if (d == 0) next_page = 1; }});
        items.push_back({[&] { return std::string(quit_armed ? txt("Quit: press again", "Çıkış: tekrar basın") : txt("Quit the game", "Oyundan çık")); },
                         [&](int d) {
                             if (d != 0) return;
                             if (quit_armed) { close = true; PostQuitMessage(0); } else quit_armed = true;
                         }});
        };

        int sel = 0;
        u16 prev_pad = 0xFFFFu; // Buttons held when the menu opened do nothing until let go
        ULONGLONG repeat_at = 0;
        host_log("Menu opened");
        int test_frames = 0;
        while (!close && running && host_state.menu_open) {
            if (next_page != page) {
                page = next_page;
                items.clear();
                if (page == 1) fill_cheats(); else fill_main();
                sel = 0;
                quit_armed = false;
            }
            if (!menu_test_keys.empty()) { // Test: keys given on the command line, one per frame
                host_state.menu_keys.push_back(menu_test_keys.front());
                menu_test_keys.erase(menu_test_keys.begin());
            }
            while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { running = false; rt.request_break(); close = true; }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            // Controller: d-pad / left stick moves, × or ○ confirms, △ / START / L3+R3 closes
            const u16 pad = hidden_window ? 0u : gamepad.poll();
            const u16 fresh = static_cast<u16>(pad & ~prev_pad);
            const ULONGLONG now = GetTickCount64();
            u16 held = 0;
            if ((pad & (pad::UP | pad::DOWN | pad::LEFT | pad::RIGHT)) != 0 && (pad & (pad::UP | pad::DOWN | pad::LEFT | pad::RIGHT)) == (prev_pad & (pad::UP | pad::DOWN | pad::LEFT | pad::RIGHT))) {
                if (now >= repeat_at) { held = pad; repeat_at = now + 120; } // Held direction repeats
            } else if (fresh != 0) {
                repeat_at = now + 400;
            }
            prev_pad = pad;
            const u16 go = static_cast<u16>(fresh | held);
            std::vector<WPARAM> keys;
            keys.swap(host_state.menu_keys);
            if (go & pad::UP) keys.push_back(VK_UP);
            if (go & pad::DOWN) keys.push_back(VK_DOWN);
            if (go & pad::LEFT) keys.push_back(VK_LEFT);
            if (go & pad::RIGHT) keys.push_back(VK_RIGHT);
            if (fresh & (pad::CROSS | pad::CIRCLE)) keys.push_back(VK_RETURN);
            if ((fresh & (pad::TRIANGLE | pad::START)) || ((fresh & (pad::L3 | pad::R3)) && (pad & pad::L3) && (pad & pad::R3))) keys.push_back(VK_F1);
            const int count = static_cast<int>(items.size());
            for (WPARAM k : keys) {
                if (k == VK_UP) { sel = (sel + count - 1) % count; quit_armed = false; }
                else if (k == VK_DOWN) { sel = (sel + 1) % count; quit_armed = false; }
                else if (k == VK_LEFT) items[static_cast<std::size_t>(sel)].act(-1);
                else if (k == VK_RIGHT) items[static_cast<std::size_t>(sel)].act(1);
                else if (k == VK_RETURN || k == VK_SPACE) items[static_cast<std::size_t>(sel)].act(0);
                else if (k == VK_ESCAPE || k == VK_F1 || k == VK_BACK) { if (page == 1) next_page = 0; else close = true; } // Cheat page: back
                if (close) break;
            }
            // The menu text: the chosen line marked, values after a tab
            std::string text = txt("MENU", "MENÜ");
            text += txt("      (arrows / d-pad, Enter / ×, Esc / △)", "      (oklar / yön, Enter / ×, Esc / △)");
            text += "\n";
            for (int i = 0; i < count; ++i) {
                text += (i == sel ? "\xE2\x96\xB6  " : "     ");
                text += items[static_cast<std::size_t>(i)].text();
                text += "\n";
            }
            std::wstring wt(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0)), L'\0');
            if (!wt.empty()) { MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wt.data(), static_cast<int>(wt.size())); wt.pop_back(); }
            if (d3d.is_initialized()) {
                d3d.set_menu_text(close ? L"" : wt);
                const bool dump_now = hidden_window && !window_dump_path.empty() && menu_test_keys.empty() && ++test_frames == 3;
                if (dump_now) d3d.request_backbuffer_dump(window_dump_path);
                d3d.present_vram(rt.gpu(), host_state.show_full_vram,
                                 launcher::ASPECT_VALUES[std::clamp(host_state.aspect, 0, launcher::ASPECT_COUNT - 1)], false);
                if (dump_now) { window_dump_path.clear(); PostQuitMessage(0); }
            }
            Sleep(16);
        }
        host_state.menu_open = false;
        quit_armed = false;
        if (d3d.is_initialized()) d3d.set_menu_text(L"");
        host_log("Menu closed");
    };
    u16 prev_l3r3 = 0;

    auto present_and_pump = [&]() {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                host_log("Quit message received, stopping emulation");
                start_exit_watchdog();
                running = false;
                // Not ctx.halted: run() returns at a clean point, so the state can still be saved
                rt.request_break();
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!running) return;
        if (show_menu_flag != 0 && timeline_vb() >= show_menu_flag) { show_menu_flag = 0; host_state.menu_open = true; } // Test
        if (photo_at_vb != 0 && timeline_vb() >= photo_at_vb) { photo_at_vb = 0; host_state.photo_toggle = true; rt.request_break(); } // Test
        if (host_state.menu_open) run_menu();
        if (!running) return;
        achievements.pump(); // Server answers (login, game, unlocks)
        if (cheats_on) cheats.apply(rt);
        if (runahead > 0) {
            rt.request_break(); // The main loop takes over after every vblank (see runahead above)
            if (ra_phase > 0 && ra_phase < runahead) return; // Silent vblank ahead
        }
        const bool ra_show = runahead > 0 && ra_phase == runahead; // Last vblank ahead: only shown
        // The picture is ready: wait for this vblank's slot, then take the input and show it. So
        // pictures come at even intervals however long each one took to make (shown as soon as they
        // were ready, the gaps varied with the work and looked like stutter), and the input is as
        // fresh as it can be for the next one. Photo mode's replayed vblanks are not shown: no wait.
        const bool photo_replay = photo_on && rt.gpu().display_swaps() < photo_swaps + 2u && photo_wait + 1u < 12u;
        if ((runahead == 0 || ra_show) && !photo_replay) {
            rt.gpu().flush_hr(); // Queued drawing is part of the work, not of the time after the slot
            ready_us = time_us();
            if (!no_throttle) throttle_frame();
        }
        if (!ra_show) {
        if (runahead > 0) ra_real_vb = rt.vblank_count();

        // Title notice expired -> normal title
        if (!host_state.notice.empty() && GetTickCount64() >= host_state.notice_until) {
            host_state.notice.clear();
            host_state.update_window_title(hwnd);
            if (d3d.is_initialized()) d3d.set_overlay_text(L"");
        }
        // Save state requests for the main loop
        const u32 vb_now = rt.vblank_count();
        if (save_state_vblank != 0 && vb_now == save_state_vblank) { test_save_due = true; rt.request_break(); }
        rewinding = rewind_on && !hidden_window && GetForegroundWindow() == hwnd && (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (rewinding) {
            rt.request_break();
        } else if (rewind_on && vb_now % REWIND_EVERY_VBLANKS == 0) {
            snapshot_due = true;
            rt.request_break();
        }

        // Keyboard (only while the game window has focus) + gamepads, merged as active-high
        // PS1 bits, then inverted to the pad's active-low format
        u16 pressed = hidden_window ? 0u : gamepad.poll(); // Hidden test window: no real input
        float cam_x = 0.0f, cam_y = 0.0f;                  // Right stick (free camera)
        float raw_x = 0.0f, raw_y = 0.0f;
        float walk_x = 0.0f, walk_y = 0.0f;                // Left stick (analog walking)
        if (!hidden_window) {
            gamepad.right_stick(raw_x, raw_y);
            cam_x = FreeCamera::shape(raw_x, 0.2f);
            cam_y = FreeCamera::shape(raw_y, 0.2f);
            gamepad.left_stick(walk_x, walk_y);
        }
        {
            // Mouse camera (right button held): about a full turn per 1024 counts, tilt a third as
            // fast, given as the stick value that moves the camera that far in this frame
            const long dx = host_state.mouse_dx, dy = host_state.mouse_dy;
            host_state.mouse_dx = host_state.mouse_dy = 0;
            if (host_state.mouse_look && (dx != 0 || dy != 0)) {
                const float fps = rt.video_60hz() ? 60.0f : 50.0f;
                cam_x += static_cast<float>(dx) * 4.0f * fps / 2048.0f;
                cam_y += static_cast<float>(dy) * 1.25f * fps / 640.0f;
            }
        }
        for (const auto& pr : presses) {                    // Scripted --press, as in headless mode
            if (timeline_vb() >= pr.at_vblank && timeline_vb() < pr.at_vblank + pr.frames) {
                pressed |= pr.bits;
                if (pr.sx != 0.0f) cam_x = pr.sx;
                if (pr.sy != 0.0f) cam_y = pr.sy;
                if (pr.lx != 0.0f || pr.ly != 0.0f) { walk_x = pr.lx; walk_y = pr.ly; }
            }
        }
        if (!hidden_window && GetForegroundWindow() == hwnd) {
            // Keyboard camera: J / L turn, I / K tilt
            if ((GetAsyncKeyState('J') & 0x8000) != 0) cam_x = -1.0f;
            if ((GetAsyncKeyState('L') & 0x8000) != 0) cam_x = 1.0f;
            if ((GetAsyncKeyState('I') & 0x8000) != 0) cam_y = -1.0f;
            if ((GetAsyncKeyState('K') & 0x8000) != 0) cam_y = 1.0f;
            struct KeyBind { int vk; u16 bit; };
            constexpr KeyBind KEYS[] = {
                {VK_RETURN, pad::START}, {VK_BACK, pad::SELECT},
                {VK_UP, pad::UP}, {VK_RIGHT, pad::RIGHT}, {VK_DOWN, pad::DOWN}, {VK_LEFT, pad::LEFT},
                {'Z', pad::CROSS}, {'X', pad::CIRCLE}, {'A', pad::SQUARE}, {'S', pad::TRIANGLE},
                {'Q', pad::L1}, {'W', pad::R1}, {'E', pad::L2}, {'R', pad::R2},
            };
            for (const auto& k : KEYS) {
                if ((GetAsyncKeyState(k.vk) & 0x8000) != 0) pressed |= k.bit;
            }
        }
        // L3 + R3 together opens the in-game menu (not passed to the game)
        if ((pressed & pad::L3) && (pressed & pad::R3)) {
            if (!((prev_l3r3 & pad::L3) && (prev_l3r3 & pad::R3))) host_state.menu_open = true;
            pressed = static_cast<u16>(pressed & ~(pad::L3 | pad::R3));
            prev_l3r3 = pad::L3 | pad::R3;
        } else {
            prev_l3r3 = static_cast<u16>(pressed & (pad::L3 | pad::R3));
        }
        if (photo_on) {
            // Photo mode: right stick (J/L/I/K) turns and tilts, Start (P) leaves. The game gets no
            // buttons; it replays the kept moment. (The struct's distance field does not change
            // the picture, so there is no zoom.)
            const float per = 1.0f / (rt.video_60hz() ? 60.0f : 50.0f);
            photo_view.yaw += static_cast<s32>(std::lround(cam_x * 2048.0f * per));
            photo_view.pitch = std::clamp(photo_view.pitch + static_cast<s32>(std::lround(cam_y * 640.0f * per)),
                                          FreeCamera::PITCH_MIN, FreeCamera::PITCH_MAX);
            if ((pressed & pad::START) && !(photo_prev & pad::START)) { host_state.photo_toggle = true; rt.request_break(); }
            photo_prev = pressed;
            rt.set_pad_buttons(0xFFFFu);
            free_cam.set_view(rt, photo_view);
            rt.spu().pop_samples(photo_drop, rt.spu().buffered_frames());
            cutscene_fast = false;
            // The first picture after the load was drawn before the kept moment (old camera); the
            // second one is drawn from the camera written above
            if (rt.gpu().display_swaps() < photo_swaps + 2u && ++photo_wait < 12u) return;
            photo_wait = 0;
            photo_reload = true; // Shown below, then the main loop loads the moment again
            rt.request_break();
        } else {
            // The Start that left photo mode stays away from the game until it is let go
            const u16 raw = pressed;
            if (photo_prev & pad::START) pressed = static_cast<u16>(pressed & ~pad::START);
            photo_prev = static_cast<u16>(photo_prev & raw);
            rt.set_pad_buttons(static_cast<u16>(~pressed));
        }
        {
            const bool fast = !photo_on && cutscene_speed > 1 && pressed == 0 && free_cam.in_cutscene(rt);
            if (fast != cutscene_fast) host_log("Cutscene speed-up %s (vblank %u)", fast ? "on" : "off", rt.vblank_count());
            cutscene_fast = fast;
        }
        if (cheats_on) cheats.apply(rt);
        if (free_cam_on && !photo_on) free_cam.apply(rt, cam_x, cam_y, rt.video_60hz() ? 60u : 50u);
        analog_walk.update(rt, free_cam, analog_walk_on && !photo_on, walk_x, walk_y);
        {
            // Game log: each push of the right stick (or J/L/I/K), with the raw stick and what the
            // camera did, so a controller that does not turn it can be told apart from the game
            const bool pushed = cam_x != 0.0f || cam_y != 0.0f || raw_x * raw_x + raw_y * raw_y > 0.09f;
            const FreeCamera::Status st = free_cam_on ? free_cam.status() : FreeCamera::Status::Idle;
            if (pushed && (!cam_log_pushed || st != cam_log_status) && cam_log_lines < 200) {
                ++cam_log_lines;
                host_log("Right stick: raw x=%.2f y=%.2f, used x=%.2f y=%.2f -> %s", raw_x, raw_y, cam_x, cam_y,
                         free_cam_on ? FreeCamera::status_text(st) : "free camera is off in the settings");
                if (st == FreeCamera::Status::NotField) {
                    host_log("  camera 0x%08X: active=%u pointer=0x%08X distance=%d", free_cam.camera(), free_cam.last_active(),
                             free_cam.last_ptr(), free_cam.last_dist());
                }
            }
            cam_log_pushed = pushed;
            cam_log_status = st;
        }
        if (rumble_on && !hidden_window) gamepad.set_rumble(rt.pad_motor_small(), rt.pad_motor_large());
        instant_text.update(rt, instant_text_on);

        // Stream synthesized PS1 SPU 44.1 kHz Stereo PCM to Windows audio ring buffer (runahead:
        // the main loop takes the sound of the real vblank only)
        if (runahead == 0) audio.pump_from_spu(rt.spu());
        if (!photo_on) achievements.do_frame(); // Real vblanks only (never the ones run ahead or replayed)
        if (runahead > 0) return; // Real vblank: shown after running ahead
        } // !ra_show

        host_state.apply_gte_widening(hwnd); // Follows window resizes in "fill" mode
        if (refresh_check-- == 0u) {
            // Presents per vblank for the screen the window is on (checked every 2 s): 120 / 144 Hz
            // get 2, 180 Hz 3, 240 Hz 4 (in-between pictures only with frame interpolation)
            refresh_check = 120u;
            const u32 hz = monitor_hz(hwnd), rate = rt.video_60hz() ? 60u : 50u;
            const u32 m = presents_flag > 0 ? static_cast<u32>(presents_flag)
                        : (high_refresh_on && rt.gpu().frame_interpolation() ? std::clamp((hz * 10u / rate + 1u) / 10u, 1u, 4u) : 1u);
            if (m != rt.gpu().presents_per_vblank()) {
                host_log("Screen %u Hz: %u picture(s) per game frame", hz, m);
                rt.gpu().set_presents_per_vblank(m);
            }
        }
        if (d3d.is_initialized()) {
            const u32 shown_vb = runahead > 0 ? ra_real_vb : timeline_vb(); // Runahead: count of the real timeline
            const bool dump_now = !window_dump_path.empty() && shown_vb >= window_dump_frame;
            if (dump_now) d3d.request_backbuffer_dump(window_dump_path);
            std::filesystem::path shot;
            if (host_state.screenshot_requested || (screenshot_at_vb != 0 && shown_vb >= screenshot_at_vb)) {
                // F12: screenshots\VagrantStory_YYYYMMDD_HHMMSS.png next to the exe
                host_state.screenshot_requested = false;
                screenshot_at_vb = 0;
                std::time_t t = std::time(nullptr);
                std::tm tmv{};
                localtime_s(&tmv, &t);
                char name[64];
                std::strftime(name, sizeof(name), "VagrantStory_%Y%m%d_%H%M%S.png", &tmv);
                shot = (screenshot_dir.empty() ? launcher::settings_path().parent_path() / "screenshots" : screenshot_dir) / name;
                d3d.request_screenshot(shot);
            }
            // No vsync: pacing comes from throttle_frame(), not the monitor's refresh rate
            d3d.present_vram(rt.gpu(), host_state.show_full_vram,
                             launcher::ASPECT_VALUES[std::clamp(host_state.aspect, 0, launcher::ASPECT_COUNT - 1)], false);
            note_present(0);
            frame_presents = 1;
            const u32 subs = rt.gpu().presents_per_vblank();
            if (subs > 1u && !no_throttle && !fast_forward_held()) {
                // High refresh rate screen: the other presents of this vblank, evenly between this
                // vblank's slot and the next (the in-between pictures of PsxGpu, else the same picture)
                const LONGLONG period = qpc_freq.QuadPart / (rt.video_60hz() ? 60 : 50) / (cutscene_fast ? cutscene_speed : 1);
                for (u32 j = 1; j < subs; ++j) {
                    const LONGLONG at = next_frame.QuadPart + period * static_cast<LONGLONG>(j) / static_cast<LONGLONG>(subs);
                    for (;;) {
                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        const LONGLONG remain = at - now.QuadPart;
                        if (remain <= 0) break;
                        const LONGLONG ms = remain * 1000 / qpc_freq.QuadPart;
                        Sleep(ms > 2 ? static_cast<DWORD>(ms - 1) : 0u);
                    }
                    rt.gpu().set_present_sub(j);
                    d3d.present_vram(rt.gpu(), host_state.show_full_vram,
                                     launcher::ASPECT_VALUES[std::clamp(host_state.aspect, 0, launcher::ASPECT_COUNT - 1)], false);
                    note_present(j);
                    ++frame_presents;
                }
                rt.gpu().set_present_sub(0);
            }
            if (!shot.empty()) {
                const bool ok = d3d.screenshot_ok();
                host_log("Screenshot %s: %s", path_text(shot.filename()).c_str(), ok ? "saved" : "NOT SAVED");
                host_state.show_notice(hwnd, ok ? txt("Screenshot saved: ", "Ekran görüntüsü kaydedildi: ") + path_text(shot.filename())
                                                : std::string(txt("Screenshot could not be saved", "Ekran görüntüsü kaydedilemedi")));
            }
            if (dump_now) {
                std::printf("[vs_host] Window picture saved: %s (vblank %u)\n", window_dump_path.c_str(), rt.vblank_count());
                std::fflush(stdout);
                PostQuitMessage(0);
                window_dump_path.clear();
            }
            if (simulate_lost_vb != 0 && timeline_vb() >= simulate_lost_vb) {
                simulate_lost_vb = 0;
                d3d.simulate_device_lost();
            }
            if (d3d.device_lost()) {
                // Graphics card lost (driver updated or reset after a hang): a new device for the
                // window, the upscaled picture rebuilt from the native one. The game keeps running.
                host_log("Direct3D 11: device lost %s, starting it again", d3d.lost_reason().c_str());
                // Also at 1x, where a backend made earlier is kept but not used: anything left on the
                // old device keeps its swap chain on the window, and a new one could not be made
                const bool had_gpu_hr = rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view();
                rt.gpu().set_hr_backend(make_software_hr_backend());
                d3d.shutdown();
                RECT client{};
                GetClientRect(hwnd, &client);
                std::string d3d_err;
                if (d3d.initialize(hwnd, static_cast<u32>(std::max<LONG>(client.right, 1)), static_cast<u32>(std::max<LONG>(client.bottom, 1)), &d3d_err)) {
                    if (had_gpu_hr) use_gpu_hr(d3d.device_handle());
                    host_log("Direct3D 11: started again (%s), upscaled picture %s", d3d.adapter_name().c_str(),
                             rt.gpu().hr_backend() && rt.gpu().hr_backend()->gpu_picture_view() ? "on the graphics card" : "on the processor");
                    host_state.show_notice(hwnd, txt("Graphics card was reset; picture restored", "Ekran kartı sıfırlandı; görüntü geri geldi"), 4000);
                } else {
                    host_log("Direct3D 11: could not start again (%s), GDI", d3d_err.c_str());
                }
            }
        } else {
            u32 fw = 0, fh = 0;
            rt.gpu().export_bgra8888(frame_bgra, fw, fh, host_state.show_full_vram);
            if (!host_state.show_full_vram && !rt.gpu().display_enabled()) {
                std::fill(frame_bgra.begin(), frame_bgra.end(), 0u); // Video output off: black
            }

            RECT cr{};
            GetClientRect(hwnd, &cr);
            const int win_w = cr.right - cr.left;
            const int win_h = cr.bottom - cr.top;

            if (win_w > 0 && win_h > 0 && fw > 0 && fh > 0) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth       = static_cast<LONG>(fw);
                bmi.bmiHeader.biHeight      = -static_cast<LONG>(fh); // Top-down scanlines
                bmi.bmiHeader.biPlanes      = 1;
                bmi.bmiHeader.biBitCount    = 32;
                bmi.bmiHeader.biCompression = BI_RGB;

                HDC hdc = GetDC(hwnd);
                StretchDIBits(hdc, 0, 0, win_w, win_h,
                              0, 0, static_cast<int>(fw), static_cast<int>(fh),
                              frame_bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
                ReleaseDC(hwnd, hdc);
            }
        }
        {
            // Game log: real speed every 10 s (emulated vblanks per real second against the target),
            // so "the game runs too fast" can be told apart from a smoother picture
            static LARGE_INTEGER spd_t0{};
            static u32 spd_vb0 = 0, spd_calls = 0, spd_lines = 0;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            spd_calls += frame_presents;
            if (spd_t0.QuadPart == 0) { spd_t0 = now; spd_vb0 = timeline_vb(); spd_calls = 0; }
            const double sec = static_cast<double>(now.QuadPart - spd_t0.QuadPart) / static_cast<double>(qpc_freq.QuadPart);
            if (sec >= 10.0) {
                if (spd_lines < 60 && !hidden_window) {
                    ++spd_lines;
                    host_log("Speed: %.1f frames/s (target %d), %.1f presents/s, Tab %s, in-between frames %llu, sound queue %u ms", (timeline_vb() - spd_vb0) / sec,
                             rt.video_60hz() ? 60 : 50, spd_calls / sec, fast_forward_held() ? "held" : "up",
                             static_cast<unsigned long long>(rt.gpu().interp_shown()), audio.queue_ms());
                }
                spd_t0 = now;
                spd_vb0 = timeline_vb();
                spd_calls = 0;
            }
        }
        static std::wstring stats_line; // F9 line, kept between its updates
        if (!host_state.show_stats) stats_line.clear();
        if (host_state.show_stats && d3d.is_initialized()) {
            // F9 speed line, twice a second: pictures on screen per second, new game pictures per
            // second, emulation speed against the target
            static LARGE_INTEGER st_t0{};
            static u32 st_vb0 = 0, st_calls = 0;
            static u64 st_swaps0 = 0;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            st_calls += frame_presents;
            if (st_t0.QuadPart == 0) { st_t0 = now; st_vb0 = timeline_vb(); st_swaps0 = rt.gpu().display_swaps(); st_calls = 0; }
            const double sec = static_cast<double>(now.QuadPart - st_t0.QuadPart) / static_cast<double>(qpc_freq.QuadPart);
            if (sec >= 0.5) {
                const double target = rt.video_60hz() ? 60.0 : 50.0;
                const double vbs = (timeline_vb() - st_vb0) / sec;
                wchar_t line[160];
                std::swprintf(line, 160, txt(L"%.0f fps on screen  |  game %.0f fps  |  speed %.0f%%",
                                             L"Ekranda %.0f fps  |  oyun %.0f fps  |  hız %%%.0f"),
                              st_calls / sec, static_cast<double>(rt.gpu().display_swaps() - st_swaps0) / sec, vbs / target * 100.0);
                stats_line = line;
                st_t0 = now;
                st_vb0 = timeline_vb();
                st_swaps0 = rt.gpu().display_swaps();
                st_calls = 0;
            }
        }
        if (d3d.is_initialized()) {
            std::wstring text = stats_line; // Empty: the box is not drawn
            if (host_state.show_timer) {
                if (!text.empty()) text += L'\n';
                static PlayTimeClock play_clock;
                text += play_clock.text(rt);
            }
            d3d.set_stats_text(text);
        }
    };

    if (host_state.self_demo) {
        while (running) {
            host_state.demo_angle += 0.025f;
            step_hardware_self_demo(rt, host_state.demo_angle);
            present_and_pump();
        }
    } else {
        host_log("Emulation started");
        rt.set_vblank_callback(present_and_pump);
        if (!load_state_path.empty()) {
            load_state_file(load_state_path, txt("Test state", "Test durumu"));
        } else if (autosave_on && std::filesystem::exists(state_file(0))) {
            load_state_file(state_file(0), txt("Continue where you left off", "Kaldığınız yerden devam"));
        }
        while (!ctx.halted) {
            rt.run(ctx, 0x00FF'FFFF'FFFF'FFFFull);
            if (ctx.halted) break;
            if (runahead > 0 && running) {
                if (ra_phase == 0) {
                    // A real vblank has run: take its sound, remember this point, then run ahead
                    audio.pump_from_spu(rt.spu());
                    ra_state = rt.save_state(ctx);
                    rt.runahead_snapshot(false);
                    ra_phase = 1;
                    continue;
                }
                if (ra_phase < runahead) {
                    ++ra_phase;
                    continue;
                }
            }
            if (runahead > 0 && ra_phase > 0) {
                // The last vblank ahead has been shown (or quitting): back to the real timeline,
                // where save states, rewind and quitting below happen
                if (!rt.load_state_fast(ra_state, ctx)) host_log("Run-ahead: state could not be restored");
                rt.runahead_snapshot(true);
                ra_phase = 0;
            }
            const bool photo_leave = photo_on && (host_state.photo_toggle || !running || host_state.state_op != Win32HostState::OP_NONE);
            if (photo_leave) {
                // Back to the kept moment with the game's own camera; play goes on from there
                const u32 vb_before = rt.vblank_count();
                if (!rt.load_state_fast(photo_state, ctx)) host_log("Photo mode: state could not be restored");
                photo_vb_lost += vb_before - rt.vblank_count();
                photo_on = photo_reload = false;
                photo_state.clear();
                rt.gpu().set_hide_2d(photo_hid_2d);
                rt.gpu().set_frame_interpolation(photo_interp);
                host_state.show_notice(hwnd, txt("Photo mode off", "Fotoğraf modu kapandı"));
                host_log("Photo mode off");
            } else if (host_state.photo_toggle && running) {
                FreeCamera::View v;
                if (runahead > 0) {
                    host_state.show_notice(hwnd, txt("Photo mode does not work with run-ahead", "Fotoğraf modu gecikme azaltmayla çalışmaz"));
                } else if (!free_cam.field_view(rt, v)) {
                    host_state.show_notice(hwnd, txt("Photo mode: only while walking in the field", "Fotoğraf modu: yalnızca alanda yürürken"));
                    host_log("Photo mode refused: %s", FreeCamera::status_text(free_cam.status()));
                } else {
                    photo_state = rt.save_state(ctx);
                    photo_view = v;
                    photo_on = true;
                    photo_reload = false;
                    photo_wait = 0;
                    photo_prev = 0xFFFFu; // A Start still held from opening does not close it
                    photo_swaps = rt.gpu().display_swaps();
                    photo_hid_2d = rt.gpu().hide_2d();
                    photo_interp = rt.gpu().frame_interpolation();
                    rt.gpu().set_frame_interpolation(false); // Every picture is a replay of the same moment
                    rt.gpu().set_hide_2d(true);
                    host_state.show_notice(hwnd, txt("Photo mode: right stick turns and tilts, F12 picture, Start leaves",
                                                     "Fotoğraf modu: sağ çubuk döndürür ve eğer, F12 resim, Start çıkar"), 5000);
                    host_log("Photo mode on: yaw %d pitch %d", v.yaw, v.pitch);
                }
            } else if (photo_on && photo_reload) {
                photo_reload = false;
                const u32 vb_before = rt.vblank_count();
                if (!rt.load_state_fast(photo_state, ctx)) host_log("Photo mode: state could not be restored");
                photo_vb_lost += vb_before - rt.vblank_count();
                free_cam.set_view(rt, photo_view);
                photo_swaps = rt.gpu().display_swaps();
            }
            host_state.photo_toggle = false;
            if (!running) {
                // Quitting, stopped at a clean point: keep the state for "continue where you left off"
                if (autosave_on) save_state_file(state_file(0), txt("Autosave", "Otomatik kayıt"));
                break;
            }
            if (test_save_due) {
                test_save_due = false;
                save_state_file(save_state_path, txt("Test state", "Test durumu"));
            }
            if (host_state.state_op == Win32HostState::OP_SAVE) {
                save_state_file(state_file(host_state.state_slot), txt("State ", "Durum ") + std::to_string(host_state.state_slot));
            } else if (host_state.state_op == Win32HostState::OP_LOAD) {
                if (load_state_file(state_file(host_state.state_slot), txt("State ", "Durum ") + std::to_string(host_state.state_slot))) achievements.reset();
            }
            host_state.state_op = Win32HostState::OP_NONE;
            if (snapshot_due) {
                snapshot_due = false;
                rewind_states.push_back(rt.save_state(ctx));
                if (rewind_states.size() > REWIND_MAX_STATES) rewind_states.pop_front();
            }
            if (rewinding && !rewind_states.empty()) {
                // One step back per ~120 ms while F8 is held; the oldest state stays
                std::vector<u8> st = rewind_states.back();
                if (rewind_states.size() > 1) rewind_states.pop_back();
                if (rt.load_state(std::move(st), ctx)) {
                    host_state.show_notice(hwnd, txt("Rewinding", "Geri sarılıyor"));
                    achievements.reset();
                }
                Sleep(120);
            }
        }
        host_log(running ? "Emulation stopped (CPU halted), window open" : "Emulation stopped");
        if (analog_walk_on) host_log("Analog walking: %s, %llu steps turned to the stick", analog_walk.hooked() ? "found" : "not found",
                                     static_cast<unsigned long long>(analog_walk.steps_turned()));
        if (analog_walk.hooked()) {
            const u32 ashley = analog_walk.ashley(rt);
            if (ashley != 0) {
                host_log("Ashley at x %d y %d z %d, facing %u", static_cast<s16>(rt.read16(ashley + 0x1Cu)), static_cast<s16>(rt.read16(ashley + 0x1Eu)),
                         static_cast<s16>(rt.read16(ashley + 0x20u)), rt.read16(ashley + 0x26u));
            }
        }
        while (running) {
            present_and_pump();
        }
    }
    timeEndPeriod(1);
    if (!frame_times_path.empty()) {
        std::ofstream ft(frame_times_path, std::ios::binary);
        ft << "vblank,present,ready_us,shown_us\n";
        for (const FrameTime& f : frame_times) ft << f.vblank << "," << f.sub << "," << f.ready_us << "," << f.shown_us << "\n";
    }
    if (use_settings) {
        // Keep in-game changes (F4 filter, F3 16:9, M mute) for the next start
        if (d3d.is_initialized()) settings.filter = static_cast<int>(d3d.shader_mode());
        settings.widescreen = host_state.widescreen;
        settings.aspect     = host_state.aspect;
        settings.muted      = audio.is_muted();
        settings.show_fps   = host_state.show_stats;
        settings.show_timer = host_state.show_timer;
        settings.cutscene_speed = cutscene_speed;
        settings.high_refresh = high_refresh_on;
        settings.analog_walk  = analog_walk_on;
        // In-game menu changes
        settings.internal_scale = static_cast<int>(rt.gpu().internal_scale());
        settings.frame_interp   = runahead == 0 ? rt.gpu().frame_interpolation() : settings.frame_interp;
        settings.instant_text   = instant_text_on;
        settings.pal60          = rt.pal60();
        settings.volume         = static_cast<int>(audio.volume());
        launcher::save_settings(launcher::settings_path(), settings);
        host_log("Settings saved");
    }
    gamepad.set_rumble(false, 0);
    // Shut down step by step (a hang shows in the log); the rest goes when main returns
    if (achievements.active()) {
        achievements.shutdown(); // Waits a moment for unlocks still being sent
        host_log("RetroAchievements shut down");
    }
    if (audio.is_open()) {
        std::printf("[vs_host] Sound queue: %u ms (%s)\n", audio.queue_ms(), audio.backend());
        host_log("Sound queue: %u ms (%s), %s", audio.queue_ms(), audio.backend(), audio.stats().c_str());
    }
    audio.shutdown();
    host_log("Sound closed");
    rt.gpu().set_hr_backend(nullptr); // Before the Direct3D device it may share
    d3d.shutdown();
    host_log("Direct3D closed");
    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    if (g_host_log) {
        std::atexit([] {
            host_log("Process ended");
            std::fclose(g_host_log);
            g_host_log = nullptr;
        });
    }
#endif
    return 0;
}
