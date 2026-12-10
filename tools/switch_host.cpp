// Nintendo Switch homebrew host (libnx, devkitA64): the first, small version to see how fast the
// port runs on the Switch. Picture drawn by the processor at native resolution, scaled into a
// 1280x720 framebuffer (4:3 in the middle); sound through audout (44.1 kHz -> 48 kHz); Joy-Con /
// Pro Controller with the PS1 buttons by position. Files live on the SD card in
// /switch/VagrantStory/: the disc (the first .cue there, its .sbi next to it), the memory card
// (saves/VagrantStory_kart1.mcr) and log.txt (speed every 10 s). Plus + Minus held: quit.
#include "vsport/analog_walk.hpp"
#include "vsport/cdrom_iso.hpp"
#include "vsport/free_camera.hpp"
#include "vsport/instant_text.hpp"
#include "vsport/pad_mapping.hpp"
#include "vsport/psx_exe.hpp"
#include "vsport/runtime.hpp"

#ifdef VSPORT_HAS_AOT_MODULES
#include "vs_aot_registry.hpp"
#endif

#include <switch.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <malloc.h>
#include <string>
#include <vector>

using namespace vsport;
namespace fs = std::filesystem;

namespace {

const fs::path ROOT = "/switch/VagrantStory";
FILE* g_log = nullptr;

void host_log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_log, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

// First .cue (else .iso / .bin) in the folder
fs::path find_disc() {
    std::error_code ec;
    fs::path best;
    for (const auto& e : fs::directory_iterator(ROOT, ec)) {
        const std::string ext = e.path().extension().string();
        if (ext == ".cue" || ext == ".CUE") return e.path();
        if (best.empty() && (ext == ".iso" || ext == ".bin" || ext == ".ISO" || ext == ".BIN")) best = e.path();
    }
    return best;
}

// Sound: audout plays 48 kHz stereo s16 from page-aligned buffers it hands back when played
class SwitchAudio {
public:
    bool open() {
        if (R_FAILED(audoutInitialize())) return false;
        if (R_FAILED(audoutStartAudioOut())) { audoutExit(); return false; }
        rate_ = audoutGetSampleRate();
        if (rate_ == 0) rate_ = 48000;
        for (auto& b : bufs_) {
            b.mem = static_cast<s16*>(memalign(0x1000, BUF_BYTES));
            if (!b.mem) return false;
            std::memset(b.mem, 0, BUF_BYTES);
            b.free = true;
        }
        open_ = true;
        return true;
    }
    void close() {
        if (!open_) return;
        audoutStopAudioOut();
        audoutExit();
        for (auto& b : bufs_) std::free(b.mem);
        open_ = false;
    }
    // Takes what the SPU made this vblank, converts it to the output rate (linear) and queues it
    void pump(PsxSpu& spu) {
        if (!open_) return;
        AudioOutBuffer* released = nullptr;
        u32 count = 0;
        while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count > 0) {
            for (auto& b : bufs_) if (&b.desc == released) b.free = true;
        }
        const std::size_t n = spu.buffered_frames();
        if (n == 0) return;
        spu.pop_samples(in_, n);
        // 44100 -> rate_: step through the input with a carried phase
        out_.clear();
        const double step = static_cast<double>(PsxSpu::SAMPLE_RATE) / static_cast<double>(rate_);
        const std::size_t frames = in_.size() / 2u;
        for (; phase_ < static_cast<double>(frames); phase_ += step) {
            const std::size_t i = static_cast<std::size_t>(phase_);
            const double f = phase_ - static_cast<double>(i);
            const std::size_t j = i + 1u < frames ? i + 1u : i;
            for (int c = 0; c < 2; ++c) {
                const double v = in_[i * 2u + c] * (1.0 - f) + in_[j * 2u + c] * f;
                out_.push_back(static_cast<s16>(v));
            }
        }
        phase_ -= static_cast<double>(frames);
        // Queue in buffer-sized pieces; with every buffer still playing the rest is dropped
        std::size_t pos = 0;
        while (pos < out_.size()) {
            Buf* b = nullptr;
            for (auto& x : bufs_) if (x.free) { b = &x; break; }
            if (!b) break;
            const std::size_t take = std::min<std::size_t>(out_.size() - pos, BUF_BYTES / sizeof(s16));
            std::memcpy(b->mem, out_.data() + pos, take * sizeof(s16));
            b->desc.next = nullptr;
            b->desc.buffer = b->mem;
            b->desc.buffer_size = BUF_BYTES;
            b->desc.data_size = take * sizeof(s16);
            b->desc.data_offset = 0;
            if (R_FAILED(audoutAppendAudioOutBuffer(&b->desc))) break;
            b->free = false;
            pos += take;
        }
    }

private:
    static constexpr std::size_t BUF_BYTES = 0x1000; // 1024 stereo frames (~21 ms)
    struct Buf { AudioOutBuffer desc{}; s16* mem = nullptr; bool free = true; };
    Buf bufs_[8];
    bool open_ = false;
    u32 rate_ = 48000;
    double phase_ = 0.0;
    std::vector<s16> in_, out_;
};

} // namespace

int main(int, char**) {
    std::error_code ec;
    fs::create_directories(ROOT / "saves", ec);
    g_log = std::fopen((ROOT / "log.txt").c_str(), "w");
    host_log("Vagrant Story Switch test build");

    // Faster processor while the game runs (the same mode games use while loading: 1785 MHz)
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);

    Framebuffer fb;
    framebufferCreate(&fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2);
    framebufferMakeLinear(&fb);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState npad;
    padInitializeDefault(&npad);

    const auto fail = [&](const char* msg) {
        host_log("ERROR: %s", msg);
        // A red screen until Plus is pressed (the message is in log.txt)
        while (appletMainLoop()) {
            padUpdate(&npad);
            if (padGetButtonsDown(&npad) & HidNpadButton_Plus) break;
            u32 stride = 0;
            u32* px = static_cast<u32*>(framebufferBegin(&fb, &stride));
            for (u32 y = 0; y < 720; ++y) std::fill(px + y * (stride / 4u), px + y * (stride / 4u) + 1280, 0xFF000080u);
            framebufferEnd(&fb);
        }
        framebufferClose(&fb);
        appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        if (g_log) std::fclose(g_log);
        return 1;
    };

    const fs::path disc_path = find_disc();
    if (disc_path.empty()) return fail("No disc image (.cue / .iso / .bin) in /switch/VagrantStory");

    PsxRuntime rt(PSX_RAM_SIZE_2MB);
    CpuContext ctx{};
    DiscImage disc;
    std::string err;
    if (!disc.open(disc_path, &err)) { host_log("%s", err.c_str()); return fail("Could not open the disc"); }
    fs::path sbi = disc_path;
    sbi.replace_extension(".sbi");
    if (fs::exists(sbi, ec) && !disc.load_sbi(sbi, &err)) host_log("SBI: %s", err.c_str());
    rt.set_pal60(true);
    // Drawing on its own core (core 1; in Ryujinx 52-56 vblanks/s against 43-46 on one core).
    // /switch/VagrantStory/gpu_thread_off turns it off (a check on a real Switch)
    if (!fs::exists(ROOT / "gpu_thread_off", ec)) {
        rt.set_gpu_thread(true, [] { svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 1u << 1); });
        host_log("Drawing on a second core");
    }
    rt.set_pad_dualshock(true);
    rt.attach_disc(&disc);
    if (!rt.attach_memory_card(0, ROOT / "saves" / "VagrantStory_kart1.mcr", &err)) host_log("Memory card: %s", err.c_str());
    const auto cnf = disc.parse_system_cnf();
    if (!cnf) return fail("No SYSTEM.CNF on the disc");
    PsxExeImage exe{};
    if (!parse_psx_exe(disc.extract_file(cnf->boot_path), exe, &err)) return fail("Could not read the PS-X EXE");
    rt.load_exe(exe, ctx);
#ifdef VSPORT_HAS_AOT_MODULES
    const std::size_t aot = register_all_generated_modules(rt);
#else
    const std::size_t aot = 0;
#endif
    host_log("Disc %s (%s), %s, picture by the processor at 1x", disc_path.filename().c_str(), disc.volume_id().c_str(),
             aot ? "compiled game code" : "interpreter");

    // A machine state made on a PC (F5 / --save-state), for measuring a scene: test.vss
    {
        const fs::path st = ROOT / "test.vss";
        if (fs::exists(st, ec)) {
            std::FILE* f = std::fopen(st.c_str(), "rb");
            std::vector<u8> data;
            if (f) {
                std::fseek(f, 0, SEEK_END);
                data.resize(static_cast<std::size_t>(std::ftell(f)));
                std::fseek(f, 0, SEEK_SET);
                data.resize(std::fread(data.data(), 1, data.size(), f));
                std::fclose(f);
            }
            host_log("test.vss: %s (vblank %u)", rt.load_state(std::move(data), ctx) ? "loaded" : "NOT loaded", rt.vblank_count());
        }
    }

    SwitchAudio audio;
    if (!audio.open()) host_log("Sound could not be opened");

    FreeCamera free_cam;
    AnalogWalk analog_walk;
    std::vector<u32> frame;
    bool running = true;
    const u64 freq = armGetSystemTickFreq();
    u64 next_tick = armGetSystemTick();
    u64 speed_t0 = next_tick;
    u32 speed_vb0 = rt.vblank_count();
    u64 t_last = next_tick, t_emu = 0, t_pic = 0, t_sound = 0; // Where the time goes (log)
    u64 last_swaps = ~0ull;
    u32 same_frames = 0;
    std::vector<u32> cols, rgba;
    u32 cols_fw = 0;

    rt.set_vblank_callback([&] {
        if (!appletMainLoop()) { running = false; rt.request_break(); return; }
        padUpdate(&npad);
        const u64 held = padGetButtons(&npad);
        if ((held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) { running = false; rt.request_break(); return; }

        // PS1 buttons by position: B bottom = Cross, A right = Circle, Y left = Square, X top = Triangle
        u16 p = 0;
        if (held & HidNpadButton_B) p |= pad::CROSS;
        if (held & HidNpadButton_A) p |= pad::CIRCLE;
        if (held & HidNpadButton_Y) p |= pad::SQUARE;
        if (held & HidNpadButton_X) p |= pad::TRIANGLE;
        if (held & HidNpadButton_L) p |= pad::L1;
        if (held & HidNpadButton_R) p |= pad::R1;
        if (held & HidNpadButton_ZL) p |= pad::L2;
        if (held & HidNpadButton_ZR) p |= pad::R2;
        if (held & HidNpadButton_Plus) p |= pad::START;
        if (held & HidNpadButton_Minus) p |= pad::SELECT;
        if (held & HidNpadButton_Up) p |= pad::UP;
        if (held & HidNpadButton_Down) p |= pad::DOWN;
        if (held & HidNpadButton_Left) p |= pad::LEFT;
        if (held & HidNpadButton_Right) p |= pad::RIGHT;
        const HidAnalogStickState ls = padGetStickPos(&npad, 0), rs = padGetStickPos(&npad, 1);
        const float lx = static_cast<float>(ls.x) / JOYSTICK_MAX, ly = -static_cast<float>(ls.y) / JOYSTICK_MAX; // +y down
        if (ly < -0.49f) p |= pad::UP;
        if (ly > 0.49f) p |= pad::DOWN;
        if (lx < -0.49f) p |= pad::LEFT;
        if (lx > 0.49f) p |= pad::RIGHT;
        rt.set_pad_buttons(static_cast<u16>(~p));
        free_cam.apply(rt, FreeCamera::shape(static_cast<float>(rs.x) / JOYSTICK_MAX, 0.2f),
                       FreeCamera::shape(-static_cast<float>(rs.y) / JOYSTICK_MAX, 0.2f), rt.video_60hz() ? 60u : 50u);
        analog_walk.update(rt, free_cam, true, lx, ly);
        const u64 t_cb = armGetSystemTick();
        t_emu += t_cb - t_last;
        audio.pump(rt.spu());
        const u64 t_snd = armGetSystemTick();
        t_sound += t_snd - t_cb;

        // Picture, only when the game shows a new one (25 / 30 a second): native size scaled to
        // fit 720 rows, 4:3 in the middle, black around. Each source row is converted once
        // (0xFFRRGGBB -> RGBA8888 in memory, 0xAABBGGRR) and widened through a column table;
        // output rows from the same source row are copied.
        const u64 swaps = rt.gpu().display_swaps();
        if (swaps != last_swaps || !rt.gpu().display_enabled() || ++same_frames >= 4u) {
            last_swaps = swaps;
            same_frames = 0;
            u32 fw = 0, fh = 0;
            rt.gpu().export_bgra8888(frame, fw, fh, false);
            u32 stride = 0;
            u32* px = static_cast<u32*>(framebufferBegin(&fb, &stride));
            const u32 pitch = stride / 4u;
            const u32 out_w = 960, out_x = (1280 - out_w) / 2;
            const bool show = fw > 0 && fh > 0 && rt.gpu().display_enabled();
            if (show && (cols.size() != out_w || cols_fw != fw)) {
                cols.resize(out_w);
                for (u32 x = 0; x < out_w; ++x) cols[x] = x * fw / out_w;
                cols_fw = fw;
            }
            rgba.resize(fw);
            s32 last_src = -1;
            for (u32 y = 0; y < 720; ++y) {
                u32* row = px + y * pitch;
                if (!show) { std::fill(row, row + 1280, 0xFF000000u); continue; }
                const s32 sy = static_cast<s32>(y * fh / 720u);
                if (sy == last_src) { std::memcpy(row, row - pitch, 1280u * 4u); continue; }
                last_src = sy;
                const u32* src = frame.data() + static_cast<std::size_t>(sy) * fw;
                for (u32 x = 0; x < fw; ++x) {
                    const u32 c = src[x];
                    rgba[x] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
                }
                std::fill(row, row + out_x, 0xFF000000u);
                std::fill(row + out_x + out_w, row + 1280, 0xFF000000u);
                u32* o = row + out_x;
                for (u32 x = 0; x < out_w; ++x) o[x] = rgba[cols[x]];
            }
            framebufferEnd(&fb);
        }
        t_pic += armGetSystemTick() - t_snd;

        // Real-time pacing, and the speed in the log every 10 s
        const u64 period = freq / (rt.video_60hz() ? 60u : 50u);
        next_tick += period;
        const u64 now = armGetSystemTick();
        if (now > next_tick + period * 4u) next_tick = now; // Far behind: start counting again
        else if (next_tick > now) svcSleepThread(static_cast<s64>((next_tick - now) * 1000000000ull / freq));
        if (now - speed_t0 >= freq * 10u) {
            const double sec = static_cast<double>(now - speed_t0) / static_cast<double>(freq);
            const u32 vbs = rt.vblank_count() - speed_vb0;
            const auto ms = [&](u64 t) { return vbs ? static_cast<double>(t) * 1000.0 / static_cast<double>(freq) / vbs : 0.0; };
            host_log("Speed: %.1f vblanks/s (target %u); per vblank: game %.2f ms, picture %.2f ms, sound %.2f ms",
                     vbs / sec, rt.video_60hz() ? 60u : 50u, ms(t_emu), ms(t_pic), ms(t_sound));
#ifdef VSPORT_PROFILE
            {
                auto& pf = rt.profile();
                const double gpu = vbs ? pf.gpu_ns / 1e6 / vbs : 0.0, spu = vbs ? pf.spu_ns / 1e6 / vbs : 0.0;
                host_log("  of the game: GPU drawing %.2f ms, SPU sound %.2f ms, CPU and the rest %.2f ms", gpu, spu, ms(t_emu) - gpu - spu);
                pf = {};
            }
#endif
            speed_t0 = now;
            speed_vb0 = rt.vblank_count();
            t_emu = t_pic = t_sound = 0;
        }
        t_last = armGetSystemTick();
    });

    while (running && !ctx.halted) rt.run(ctx, 0x00FF'FFFF'FFFF'FFFFull);
    rt.set_vblank_callback(nullptr);
    host_log("Stopped (vblank %u)", rt.vblank_count());

    audio.close();
    framebufferClose(&fb);
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    if (g_log) std::fclose(g_log);
    return 0;
}
