// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <vector>

#include <libatrac9.h>

#include "ryty_gpu/gt4_music/at9_stream.h"
#include "ryty_gpu/gt4_music/gt7_loudness.h"

namespace Gt4Music {

namespace {

// BS.1770's weighting at 48 kHz: a shelf, then a high pass.
struct Weighting {
    double a1 = 0, a2 = 0, b1 = 0, b2 = 0;
    double operator()(double x) {
        const double u = x + 1.69065929318241 * a1 - 0.73248077421585 * a2;
        const double y = 1.53512485958697 * u - 2.69169618940638 * a1 + 1.19839281085285 * a2;
        a2 = a1, a1 = u;
        const double v = y + 1.99004745483398 * b1 - 0.99007225036621 * b2;
        const double z = v - 2 * b1 + b2;
        b2 = b1, b1 = v;
        return z;
    }
};

double Mean(const std::vector<double>& values, double above) {
    double sum = 0;
    std::size_t count = 0;
    for (const double v : values) {
        if (v > above) sum += v, ++count;
    }
    return count ? sum / static_cast<double>(count) : 0;
}

} // namespace

Loudness MeasureSong(std::span<const std::uint8_t> audio, std::size_t format) {
    Loudness result;
    void* handle = Atrac9GetHandle();
    auto config = kFormats[format];
    if (!handle || Atrac9InitDecoder(handle, config.data()) != 0) return result;
    const std::size_t size = kSuperframeBytes[format];
    std::array<std::uint8_t, 768 + 64> padded{};
    std::array<std::int16_t, 512> pcm{};
    std::array<Weighting, 2> weighting;
    constexpr std::size_t kStep = 4800; // 100 ms
    std::vector<double> steps, plain;
    double sum = 0, raw = 0;
    std::size_t in_step = 0;
    int peak = 0;
    for (std::size_t at = 0; at + size <= audio.size(); at += size) {
        std::memcpy(padded.data(), &audio[at], size);
        std::size_t used_bytes = 0;
        for (int frame = 0; frame < 4; ++frame) {
            int used = 0;
            if (used_bytes >= size || Atrac9Decode(handle, padded.data() + used_bytes, static_cast<int>(size - used_bytes), pcm.data(), &used, 0) != 0 || used <= 0) {
                ++result.errors;
                break;
            }
            used_bytes += static_cast<std::size_t>(used);
            for (std::size_t i = 0; i < 256; ++i) {
                for (std::size_t ch = 0; ch < 2; ++ch) {
                    const int s = pcm[2 * i + ch];
                    peak = std::max(peak, std::abs(s));
                    const double x = s / 32768.0, w = weighting[ch](x);
                    sum += w * w, raw += x * x;
                }
                if (++in_step == kStep) steps.push_back(sum / kStep), plain.push_back(raw / (2 * kStep)), sum = raw = 0, in_step = 0;
            }
        }
    }
    Atrac9ReleaseHandle(handle);
    result.seconds = static_cast<double>(steps.size()) / 10;
    if (peak) result.peak = 20 * std::log10(peak / 32768.0);

    std::vector<double> blocks; // 400 ms, one each 100 ms
    for (std::size_t i = 0; i + 4 <= steps.size(); ++i) blocks.push_back((steps[i] + steps[i + 1] + steps[i + 2] + steps[i + 3]) / 4);
    const auto power = [](double lufs) { return std::pow(10, (lufs + 0.691) / 10); };
    const double loud = Mean(blocks, power(-70)), gated = Mean(blocks, std::max(power(-70), loud / 10));
    if (gated > 0) result.lufs = 10 * std::log10(gated) - 0.691;

    std::vector<double> halves; // half seconds, the louder half of them
    for (std::size_t i = 0; i + 5 <= plain.size(); i += 5) halves.push_back((plain[i] + plain[i + 1] + plain[i + 2] + plain[i + 3] + plain[i + 4]) / 5);
    std::sort(halves.begin(), halves.end(), std::greater<>{});
    halves.resize((halves.size() + 1) / 2);
    if (const double mean = Mean(halves, 0); mean > 0) result.loud_half = 10 * std::log10(mean);
    return result;
}

} // namespace Gt4Music
