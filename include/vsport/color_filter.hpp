#pragma once

#include "vsport/types.hpp"

#include <algorithm>

namespace vsport {

// Colour blindness filters ("daltonize"): the colour is passed through a simulation of the
// colour vision deficiency (Machado, Oliveira & Fernandes 2009, full severity), and the
// difference the eye cannot see is moved into the channels it can. The Direct3D 11 renderer runs
// the same numbers in its pixel shader (d3d11_renderer.cpp, ColorFilter); keep them in step.
enum class ColorFilter : u8 { Off = 0, Protanopia = 1, Deuteranopia = 2, Tritanopia = 3 };
inline constexpr int COLOR_FILTER_COUNT = 4;

inline void apply_color_filter(int filter, u8& r8, u8& g8, u8& b8) noexcept {
    if (filter <= 0 || filter > 3) return;
    static constexpr float SIM[3][9] = {
        {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
        {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
        {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f},
    };
    const float* m = SIM[filter - 1];
    const float r = r8 / 255.0f, g = g8 / 255.0f, b = b8 / 255.0f;
    const float er = r - (m[0] * r + m[1] * g + m[2] * b);
    const float eg = g - (m[3] * r + m[4] * g + m[5] * b);
    const float eb = b - (m[6] * r + m[7] * g + m[8] * b);
    const auto to8 = [](float v) { return static_cast<u8>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    g8 = to8(g + 0.7f * er + eg);
    b8 = to8(b + 0.7f * er + eb);
    r8 = to8(r);
}

} // namespace vsport
