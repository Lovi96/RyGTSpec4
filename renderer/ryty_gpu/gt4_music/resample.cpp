// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

#include "ryty_gpu/gt4_music/sound_file.h"

namespace Gt4Music {

std::vector<float> To48k(const std::vector<float>& in, unsigned rate) {
    if (rate == 48000 || rate == 0) return in;
    // A windowed sinc of 32 samples for each of the places between two samples that occur.
    const unsigned g = std::gcd(rate, 48000u), up = 48000 / g, down = rate / g;
    constexpr int kHalf = 16;
    const double cut = std::min(1.0, 48000.0 / rate) * 0.95;
    std::vector<float> filter(std::size_t{up} * kHalf * 2);
    for (unsigned phase = 0; phase < up; ++phase) {
        double sum = 0;
        float* f = &filter[std::size_t{phase} * kHalf * 2];
        for (int i = 0; i < kHalf * 2; ++i) {
            const double x = i - (kHalf - 1) - static_cast<double>(phase) / up;
            const double angle = std::numbers::pi * x * cut;
            const double window = 0.42 + 0.5 * std::cos(std::numbers::pi * x / kHalf) + 0.08 * std::cos(2 * std::numbers::pi * x / kHalf);
            const double value = (x == 0 ? 1 : std::sin(angle) / angle) * (std::fabs(x) < kHalf ? window : 0);
            f[i] = static_cast<float>(value);
            sum += value;
        }
        for (int i = 0; i < kHalf * 2; ++i) f[i] = static_cast<float>(f[i] / sum);
    }
    const auto frames = static_cast<std::int64_t>(in.size() / 2);
    const std::int64_t total = frames * up / down;
    std::vector<float> out(static_cast<std::size_t>(total) * 2);
    for (std::int64_t i = 0; i < total; ++i) {
        const std::int64_t at = i * down / up;
        const float* f = &filter[static_cast<std::size_t>(i * down % up) * kHalf * 2];
        float left = 0, right = 0;
        for (int k = 0; k < kHalf * 2; ++k) {
            const std::int64_t j = at + k - (kHalf - 1);
            if (j < 0 || j >= frames) continue;
            left += f[k] * in[2 * j], right += f[k] * in[2 * j + 1];
        }
        out[2 * i] = left, out[2 * i + 1] = right;
    }
    return out;
}

} // namespace Gt4Music
