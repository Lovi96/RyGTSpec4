// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <numbers>
#include <utility>

#include "ryty_gpu/gt4_music/gt4_loop.h"
#include "ryty_gpu/gt4_music/loudness.h"

namespace Gt4Music {

namespace {

constexpr double kRate = 48000;

// GT4's marks on the CD, in seconds, and the CD's fade, which is sin(pi / 2 * (end - t) / length) ^ power.
// Measured: after its loop a track plays the same music again under the fade, or, where the fade is over
// before that, against the notes.
struct CdMarks {
    int track;
    double length;
    double loop_start;
    double loop_samples; // of the CD, 44100 a second
    double fade_end, fade_length, fade_power;
};
constexpr CdMarks kCdTracks[] = {
    {9, 110.97, 19.568, 3386884, 108.20, 15.4, 2.51},
    {10, 109.11, 0.966, 4657070, 106.63, 13.9, 3.12},
    {11, 138.12, 0.474, 6157974, 135.30, 20.9, 2.58},
    {12, 99.12, 0.812, 3681395, 96.09, 20.3, 2.42},
    {13, 132.96, 13.968, 4515845, 130.09, 15.0, 2.55},
    {14, 147.25, 0.366, 6157970, 144.17, 18.3, 2.18},
    {15, 122.88, 15.724, 4064261, 120.00, 16.1, 2.56},
    {16, 101.40, 15.738, 4064344, 98.28, 18.6, 2.21},
    {17, 142.61, 17.689, 4741637, 139.50, 18.7, 2.70},
};

constexpr double kJoin = 0.25;       // from the end of the loop into its beginning
constexpr double kIntoNotes = 2;     // from the CD into the notes
constexpr double kQuietest = 0.0631; // -24 dB: what the fade has left is used down to here

const CdMarks* Find(int track) {
    const auto it = std::find_if(std::begin(kCdTracks), std::end(kCdTracks), [&](const CdMarks& c) { return c.track == track; });
    return it == std::end(kCdTracks) ? nullptr : it;
}

double LoopEnd(const CdMarks& c) {
    return c.loop_start + c.loop_samples / 44100;
}

double Fade(const CdMarks& c, double seconds) {
    const double part = std::clamp((c.fade_end - seconds) / c.fade_length, 0.0, 1.0);
    return std::pow(std::sin(std::numbers::pi / 2 * part), c.fade_power);
}

// Until when the track can be used.
double UsableEnd(const CdMarks& c) {
    return c.fade_end - c.fade_length * 2 / std::numbers::pi * std::asin(std::pow(kQuietest, 1 / c.fade_power));
}

constexpr std::size_t kWindow = 2048;
using Spectrum = std::array<std::complex<double>, kWindow>;

void Fourier(Spectrum& x, bool back) {
    for (std::size_t i = 1, j = 0; i < kWindow; ++i) {
        std::size_t bit = kWindow / 2;
        for (; j & bit; bit /= 2) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    for (std::size_t size = 2; size <= kWindow; size *= 2) {
        const auto turn = std::polar(1.0, (back ? 2 : -2) * std::numbers::pi / static_cast<double>(size));
        for (std::size_t i = 0; i < kWindow; i += size) {
            std::complex<double> w = 1;
            for (std::size_t k = 0; k < size / 2; ++k, w *= turn) {
                const auto a = x[i + k], b = x[i + k + size / 2] * w;
                x[i + k] = a + b, x[i + k + size / 2] = a - b;
            }
        }
    }
}

double Window(std::size_t i) {
    return std::sin(std::numbers::pi * (static_cast<double>(i) + 0.5) / kWindow);
}

// Both channels of a piece at once, as the real and the imaginary part.
Spectrum Piece(const std::vector<float>& stereo, std::size_t frame) {
    Spectrum x{};
    for (std::size_t i = 0; i < kWindow && 2 * (frame + i) + 1 < stereo.size(); ++i) {
        x[i] = std::complex<double>{stereo[2 * (frame + i)], stereo[2 * (frame + i) + 1]} * Window(i);
    }
    Fourier(x, false);
    return x;
}

constexpr std::size_t kBands = 27; // thirds of an octave from 50 Hz
std::size_t Band(std::size_t bin) {
    const double hz = static_cast<double>(std::min(bin, kWindow - bin)) * kRate / kWindow;
    return static_cast<std::size_t>(std::clamp(std::log2(std::max(hz, 1.0) / 50) * 3, 0.0, kBands - 1.0));
}

// Gives the notes the CD's tone and loudness, by what the two have in common up to the fade.
void MatchTone(std::vector<float>& notes, const std::vector<float>& cd, double from, double to) {
    std::array<double, kBands> have{}, want{};
    for (auto i = static_cast<std::size_t>(from * kRate); i + kWindow < static_cast<std::size_t>(to * kRate); i += kWindow) {
        const Spectrum a = Piece(notes, i), b = Piece(cd, i);
        for (std::size_t k = 1; k < kWindow; ++k) have[Band(k)] += std::norm(a[k]), want[Band(k)] += std::norm(b[k]);
    }
    std::array<double, kBands> gain;
    for (std::size_t b = 0; b < kBands; ++b) gain[b] = std::log(std::clamp(std::sqrt((want[b] + 1e-9) / (have[b] + 1e-9)), 0.2, 5.0));
    std::vector<double> bins(kWindow);
    for (std::size_t k = 0; k < kWindow; ++k) {
        const double hz = static_cast<double>(std::min(k, kWindow - k)) * kRate / kWindow;
        const double at = std::clamp(std::log2(std::max(hz, 1.0) / 50) * 3 - 0.5, 0.0, kBands - 1.001);
        const auto b = static_cast<std::size_t>(at);
        bins[k] = std::exp(gain[b] + (gain[b + 1] - gain[b]) * (at - static_cast<double>(b)));
    }
    std::vector<float> out(notes.size());
    for (std::size_t i = 0; 2 * i < notes.size(); i += kWindow / 2) {
        Spectrum x = Piece(notes, i);
        for (std::size_t k = 0; k < kWindow; ++k) x[k] *= bins[k] / kWindow;
        Fourier(x, true);
        for (std::size_t j = 0; j < kWindow && 2 * (i + j) + 1 < out.size(); ++j) {
            out[2 * (i + j)] += static_cast<float>(x[j].real() * Window(j));
            out[2 * (i + j) + 1] += static_cast<float>(x[j].imag() * Window(j));
        }
    }
    notes = std::move(out);
}

} // namespace

double CdSeconds(int track) {
    const CdMarks* c = Find(track);
    return c ? c->length : 0;
}

double CdLoopEnd(int track) {
    const CdMarks* c = Find(track);
    return c ? LoopEnd(*c) : 0;
}

bool NeedsNotes(int track) {
    const CdMarks* c = Find(track);
    return c && LoopEnd(*c) + kJoin > UsableEnd(*c);
}

Music LoopCdTrack(int track, std::vector<float> stereo, const Music* notes) {
    const CdMarks* c = Find(track);
    Music music{std::move(stereo)};
    std::vector<float>& cd = music.stereo;
    const bool fill = NeedsNotes(track);
    if (!c || std::fabs(static_cast<double>(cd.size()) / 2 / kRate - c->length) > 1) return music; // another edition
    if (fill && (!notes || notes->loop_end <= 0)) return music;

    const double usable = UsableEnd(*c);
    const auto frames = static_cast<std::size_t>((LoopEnd(*c) + kJoin) * kRate) + 2;
    std::vector<float> rest;
    if (fill) {
        // The notes at the CD's time, both going round at the same place.
        const auto shift = static_cast<std::ptrdiff_t>(std::lround((notes->loop_start - c->loop_start) * kRate));
        rest.resize(frames * 2);
        for (std::size_t i = 0; i < frames; ++i) {
            const auto from = static_cast<std::ptrdiff_t>(i) + shift;
            if (from < 0 || 2 * static_cast<std::size_t>(from) + 1 >= notes->stereo.size()) continue;
            rest[2 * i] = notes->stereo[2 * from], rest[2 * i + 1] = notes->stereo[2 * from + 1];
        }
        const double fade = c->fade_end - c->fade_length;
        MatchTone(rest, cd, std::max(fade - 45, 1.0), fade);
    }
    cd.resize(frames * 2);
    for (std::size_t i = 0; i < frames; ++i) {
        const double seconds = static_cast<double>(i) / kRate;
        const double part = fill ? std::clamp((seconds - usable + kIntoNotes) / kIntoNotes, 0.0, 1.0) : 0;
        const double keep = part < 1 ? std::cos(part * std::numbers::pi / 2) / Fade(*c, seconds) : 0, take = std::sin(part * std::numbers::pi / 2);
        for (std::size_t ch = 0; ch < 2; ++ch) {
            cd[2 * i + ch] = static_cast<float>(cd[2 * i + ch] * keep + (fill ? rest[2 * i + ch] * take : 0));
        }
    }
    music.loop_start = c->loop_start, music.loop_end = LoopEnd(*c);
    return music;
}

FinishedTune FinishTune(Music music, double lufs) {
    std::vector<float>& x = music.stereo;
    const auto start = static_cast<std::size_t>(std::lround(music.loop_start * kRate)), end = static_cast<std::size_t>(std::lround(music.loop_end * kRate));
    const auto join = static_cast<std::size_t>(kJoin * kRate), fade = static_cast<std::size_t>(5 * kRate);
    Level(x, lufs);
    if (end <= start + 2 * join || 2 * (end + join) > x.size()) return {ToPcm(x)};

    // Over the join the second time round becomes the first: from there on they are the same.
    x.resize(2 * (end + join));
    for (std::size_t i = 0; i < join; ++i) {
        const float part = static_cast<float>(i) / static_cast<float>(join);
        for (std::size_t ch = 0; ch < 2; ++ch) x[2 * (end + i) + ch] += (x[2 * (start + i) + ch] - x[2 * (end + i) + ch]) * part;
    }
    const std::size_t length = 2 * (end - start), least = 2 * std::max(end + join + fade, static_cast<std::size_t>(150 * kRate));
    x.reserve(least);
    while (x.size() < least) x.push_back(x[x.size() - length]);
    FinishedTune tune{ToPcm(x), start + join, end + join};
    for (std::size_t i = 0; i < fade; ++i) {
        const double g = static_cast<double>(i) / static_cast<double>(fade);
        for (std::size_t ch = 0; ch < 2; ++ch) {
            auto& sample = tune.pcm[tune.pcm.size() - 2 - 2 * i + ch];
            sample = static_cast<std::int16_t>(sample * g * g);
        }
    }
    return tune;
}

} // namespace Gt4Music
