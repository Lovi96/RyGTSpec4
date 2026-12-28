// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "ryty_gpu/gt4_music/loudness.h"

namespace Gt4Music {

namespace {

constexpr float kPeak = 0.89f; // -1 dB: the encoder adds a little

// The standard's weighting at 48 kHz: a shelf, then a high pass.
struct Weighting {
    double a1 = 0, a2 = 0, b1 = 0, b2 = 0;
    double operator()(double x) {
        const double a = x + 1.69065929318241 * a1 - 0.73248077421585 * a2;
        const double shelf = 1.53512485958697 * a - 2.69169618940638 * a1 + 1.19839281085285 * a2;
        a2 = a1, a1 = a;
        const double b = shelf + 1.99004745483398 * b1 - 0.99007225036621 * b2;
        const double y = b - 2 * b1 + b2;
        b2 = b1, b1 = b;
        return y;
    }
};

// Turns down in time for each peak, and comes back slowly.
void Limit(std::vector<float>& stereo) {
    const std::size_t frames = stereo.size() / 2;
    constexpr std::size_t kAhead = 240; // 5 ms
    std::vector<float> least(frames, 1.0f);
    for (std::size_t i = 0; i < frames; ++i) {
        const float peak = std::max(std::fabs(stereo[2 * i]), std::fabs(stereo[2 * i + 1]));
        if (peak > kPeak) least[i] = kPeak / peak;
    }
    // Back in 200 ms, then forth: down by a straight line that is at the peak's level when it comes.
    for (std::size_t i = 1; i < frames; ++i) least[i] = std::min(least[i], least[i - 1] + (1 - least[i - 1]) / 9600);
    for (std::size_t i = frames; i-- > 1;) least[i - 1] = std::min(least[i - 1], least[i] + 1.0f / kAhead);
    for (std::size_t i = 0; i < frames; ++i) stereo[2 * i] *= least[i], stereo[2 * i + 1] *= least[i];
}

} // namespace

double LoudnessOf(const std::vector<float>& stereo) {
    constexpr std::size_t kStep = 4800; // 100 ms
    std::array<Weighting, 2> weighting;
    std::vector<double> steps;
    for (std::size_t i = 0; i + 2 * kStep <= stereo.size(); i += 2 * kStep) {
        double sum = 0;
        for (std::size_t j = i; j < i + 2 * kStep; ++j) {
            const double y = weighting[j & 1](stereo[j]);
            sum += y * y;
        }
        steps.push_back(sum / kStep);
    }
    // Of the blocks of 400 ms those count that are not silent, and not far below the others.
    const auto mean = [&](double above) {
        double sum = 0;
        std::size_t count = 0;
        for (std::size_t i = 0; i + 4 <= steps.size(); ++i) {
            const double power = (steps[i] + steps[i + 1] + steps[i + 2] + steps[i + 3]) / 4;
            if (power > above) sum += power, ++count;
        }
        return count ? sum / static_cast<double>(count) : 0;
    };
    const double silent = std::pow(10, (-70 + 0.691) / 10);
    const double power = mean(std::max(silent, mean(silent) / 10));
    return power > 0 ? 10 * std::log10(power) - 0.691 : -99;
}

void Level(std::vector<float>& stereo, double lufs) {
    const double now = LoudnessOf(stereo);
    if (now <= -99) return;
    // Holding the peaks down costs loudness, so what is missing is added and it is done again; but not
    // much of it, or a track with high peaks is squashed.
    constexpr double kMost = 2.5;
    const std::vector<float> before = stereo;
    double gain = lufs - now;
    for (int i = 0;; ++i) {
        const auto factor = static_cast<float>(std::pow(10, gain / 20));
        for (std::size_t j = 0; j < stereo.size(); ++j) stereo[j] = before[j] * factor;
        Limit(stereo);
        const double missing = lufs - LoudnessOf(stereo);
        const double more = std::min(gain + missing, lufs - now + kMost);
        if (i == 4 || std::fabs(more - gain) < 0.1) return;
        gain = more;
    }
}

} // namespace Gt4Music
