#pragma once

#include "vsport/psx_gpu.hpp"
#include "vsport/types.hpp"

#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace vsport {

enum class UpscaleShaderMode : u32 {
    SharpPixel   = 0, // Sub-texel anti-shimmer sharp pixel filter
    SmoothLinear = 1, // Bilinear RGB555 interpolation
    TrinitronCrt = 2, // Sony PVM / Trinitron scanline & aperture grille
    Sharpened    = 3  // Smooth, then contrast-adaptive sharpening (as AMD's CAS)
};
constexpr u32 UPSCALE_SHADER_MODES = 4;

// Direct3D 11 Hardware-Accelerated Renderer (GPU VRAM upload + HLSL RGB555/RGB888 & CRT post-processing)
class D3D11Renderer {
public:
    D3D11Renderer();
    ~D3D11Renderer();

    D3D11Renderer(const D3D11Renderer&)            = delete;
    D3D11Renderer& operator=(const D3D11Renderer&) = delete;

#ifdef _WIN32
    bool initialize(HWND hwnd, u32 width, u32 height, std::string* err = nullptr);
#endif
    void shutdown();

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    // The graphics card device was lost (driver update / reset after a hang): nothing is drawn
    // until the host calls shutdown() and initialize() again. lost_reason(): codes for the log.
    [[nodiscard]] bool device_lost() const noexcept { return device_lost_; }
    [[nodiscard]] const std::string& lost_reason() const noexcept { return lost_reason_; }
    void simulate_device_lost() noexcept { device_lost_ = true; lost_reason_ = "simulated (test)"; } // Diagnostics

    void resize(u32 width, u32 height);
    // aspect: picture width / height (4:3 = 1.333...); 0 = stretch to fill the whole window
    void present_vram(const PsxGpu& gpu, bool full_vram, float aspect, bool vsync = true);

    void cycle_shader_mode() noexcept {
        shader_mode_ = static_cast<UpscaleShaderMode>((static_cast<u32>(shader_mode_) + 1u) % UPSCALE_SHADER_MODES);
    }
    [[nodiscard]] UpscaleShaderMode shader_mode() const noexcept { return shader_mode_; }
    void set_shader_mode(UpscaleShaderMode m) noexcept { shader_mode_ = m; }
    // Integer scaling: the picture height is a whole multiple of the PS1 display height
    // (no uneven pixel rows), with black borders filling the rest of the window
    void set_integer_scaling(bool on) noexcept { integer_scaling_ = on; }
    [[nodiscard]] bool integer_scaling() const noexcept { return integer_scaling_; }
    [[nodiscard]] const char* shader_mode_name() const noexcept;
    [[nodiscard]] const std::string& adapter_name() const noexcept { return adapter_name_; }
    // How pictures reach the screen, for the log: "flip, tearing allowed", "flip" or "blt"
    [[nodiscard]] const char* present_mode() const noexcept { return present_mode_; }
    // ID3D11Device* of the window (opaque), to share with a graphics card HrBackend; null if not initialized
    [[nodiscard]] void* device_handle() const noexcept;
    // Diagnostics: the next present_vram() saves the finished window picture to a PPM file
    void request_backbuffer_dump(const std::string& path) { dump_path_ = path; }
    // Screenshot: the next present_vram() saves the picture (without the text boxes) as PNG;
    // screenshot_ok() tells afterwards whether it was written
    void request_screenshot(const std::filesystem::path& path) { shot_path_ = path; shot_ok_ = false; }
    [[nodiscard]] bool screenshot_ok() const noexcept { return shot_ok_; }
    // Short message drawn over the picture at the bottom centre (also in fullscreen); empty = none
    void set_overlay_text(const std::wstring& text);
    // The same with a picture above the text (0xFFRRGGBB pixels, w x h); set_overlay_text drops it
    void set_overlay_picture(const std::wstring& text, const std::vector<u32>& pixels, u32 w, u32 h);
    // In-game menu: lines aligned left in a dark box in the middle (empty = hidden)
    void set_menu_text(const std::wstring& text);
    // Small speed line in the top right corner (empty = hidden)
    void set_stats_text(const std::wstring& text);
    // Size of the port's own text (menu, notices, speed line): 1 = as made for the window height
    void set_text_scale(float s) noexcept { text_scale_ = s < 0.5f ? 0.5f : (s > 2.0f ? 2.0f : s); }
    [[nodiscard]] float text_scale() const noexcept { return text_scale_; }
    // Colour blindness filter over the whole picture (vsport/color_filter.hpp; 0 = off)
    void set_color_filter(int filter) noexcept { color_filter_ = static_cast<u32>(filter < 0 || filter > 3 ? 0 : filter); }
    // Brightness of the picture as gamma (1 = as the game made it; above 1 brighter in the dark)
    void set_gamma(float g) noexcept { gamma_ = g < 0.5f ? 0.5f : (g > 2.0f ? 2.0f : g); }
    [[nodiscard]] float gamma() const noexcept { return gamma_; }

private:
    struct Impl;
    Impl* impl_                    = nullptr;
    bool initialized_              = false;
    UpscaleShaderMode shader_mode_ = UpscaleShaderMode::SharpPixel;
    bool integer_scaling_          = false;
    u32 color_filter_              = 0;
    float gamma_                   = 1.0f;
    bool device_lost_              = false;
    std::filesystem::path shot_path_;
    bool shot_ok_                  = false;
    std::string lost_reason_;
#ifdef _WIN32
    void present_frame(bool vsync);
    void check_lost(long hr); // Notes a lost device (hr: HRESULT of a call on the swap chain)
#endif
    std::string adapter_name_;
    const char* present_mode_ = "blt";
    float text_scale_ = 1.0f;
    std::string dump_path_;
};

} // namespace vsport
