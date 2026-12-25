#pragma once

// Sound from the SPU (44.1 kHz) to the sound card's own rate, and the small speed adjustment
// that keeps the queue between them at its target: the game's clock and the sound card's clock
// never run exactly alike, and without it the queue slowly fills (sound dropped: a skip) or
// empties (a gap).

#include "vsport/types.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace vsport {

// Stereo 16-bit resampler with a ratio that may change between calls: windowed sinc (Lanczos,
// 8 taps) over 256 sub-sample phases.
class StereoResampler {
public:
    static constexpr int TAPS = 8, HALF = TAPS / 2, PHASES = 256;

    StereoResampler() {
        for (int p = 0; p <= PHASES; ++p) {
            const double f = static_cast<double>(p) / PHASES; // Position between input frames
            double sum = 0.0;
            for (int k = 0; k < TAPS; ++k) {
                const double x = static_cast<double>(k - (HALF - 1)) - f;
                const double w = x == 0.0 ? 1.0 : (HALF * std::sin(PI * x) * std::sin(PI * x / HALF)) / (PI * PI * x * x);
                table_[static_cast<std::size_t>(p)][static_cast<std::size_t>(k)] = static_cast<float>(w);
                sum += w;
            }
            for (float& w : table_[static_cast<std::size_t>(p)]) w = static_cast<float>(w / sum); // No change of loudness
        }
        reset();
    }

    void reset() {
        l_.assign(static_cast<std::size_t>(HALF - 1), 0.0f); // Silence before the first frame
        r_.assign(static_cast<std::size_t>(HALF - 1), 0.0f);
        pos_ = 0.0;
    }

    // Interleaved stereo frames in
    void push(const s16* frames, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            l_.push_back(static_cast<float>(frames[i * 2]));
            r_.push_back(static_cast<float>(frames[i * 2 + 1]));
        }
    }

    // Input frames not used yet
    [[nodiscard]] double buffered() const noexcept {
        return std::max(0.0, static_cast<double>(l_.size()) - (HALF - 1) - pos_);
    }

    // Drops the oldest input so that at most keep frames wait (fast forward); returns how many
    std::size_t drop_to(std::size_t keep) {
        const double extra = buffered() - static_cast<double>(keep);
        if (extra < 1.0) return 0;
        const std::size_t n = static_cast<std::size_t>(extra);
        pos_ += static_cast<double>(n);
        compact();
        return n;
    }

    // Up to max_out interleaved stereo frames, step input frames apart (input rate / output
    // rate); returns how many were made (fewer when the input runs out)
    std::size_t pull(s16* out, std::size_t max_out, double step) {
        std::size_t made = 0;
        while (made < max_out) {
            const std::size_t i0 = static_cast<std::size_t>(pos_);
            if (i0 + TAPS > l_.size()) break; // Needs HALF frames after the position
            const double f = pos_ - static_cast<double>(i0);
            const auto& w = table_[static_cast<std::size_t>(f * PHASES + 0.5)];
            float sl = 0.0f, sr = 0.0f;
            for (int k = 0; k < TAPS; ++k) {
                sl += w[static_cast<std::size_t>(k)] * l_[i0 + static_cast<std::size_t>(k)];
                sr += w[static_cast<std::size_t>(k)] * r_[i0 + static_cast<std::size_t>(k)];
            }
            out[made * 2]     = clamp16(sl);
            out[made * 2 + 1] = clamp16(sr);
            ++made;
            pos_ += step;
        }
        compact();
        return made;
    }

private:
    static constexpr double PI = 3.14159265358979323846;
    static s16 clamp16(float v) noexcept {
        return static_cast<s16>(std::lround(std::clamp(v, -32768.0f, 32767.0f)));
    }
    // Forgets input that is no longer needed (keeps the frames before the position the filter reads)
    void compact() {
        const std::size_t used = static_cast<std::size_t>(pos_);
        if (used < 4096) return;
        l_.erase(l_.begin(), l_.begin() + static_cast<std::ptrdiff_t>(used));
        r_.erase(r_.begin(), r_.begin() + static_cast<std::ptrdiff_t>(used));
        pos_ -= static_cast<double>(used);
    }

    std::array<std::array<float, TAPS>, PHASES + 1> table_{};
    std::vector<float> l_, r_;
    double pos_ = 0.0; // Index of the frame before the next output position, minus HALF - 1
};

// How much faster or slower than nominal to play so that the queued sound stays at its target:
// at most half a percent either way (not heard), changed gently. level and target in the same
// unit (frames or seconds); the result multiplies the resampler's step / the stream's speed.
class QueueRateControl {
public:
    double update(double level, double target) {
        if (target <= 0.0) return speed_;
        const double err  = (level - target) / target; // More queued than wanted: play a little faster
        const double want = 1.0 + std::clamp(err * 0.01, -MAX, MAX);
        speed_ += (want - speed_) * 0.05;
        lowest_  = std::min(lowest_, speed_);
        highest_ = std::max(highest_, speed_);
        return speed_;
    }
    [[nodiscard]] double speed() const noexcept { return speed_; }
    [[nodiscard]] double lowest() const noexcept { return lowest_; }
    [[nodiscard]] double highest() const noexcept { return highest_; }

    static constexpr double MAX = 0.005;

private:
    double speed_ = 1.0, lowest_ = 1.0, highest_ = 1.0;
};

} // namespace vsport
