// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>

#include "ryty_gpu/gt4_music/at9_encoder.h"

extern "C" {
#include <huffCodes.h>
#include <tables.h>
#include <utility.h>
#include <libatrac9.h>
}

namespace Gt4Music {

namespace {

constexpr int kUnitCount = 30; // all 18 bands
constexpr int kBandCount = 18;

struct Tables {
    std::array<double, 256> window;                 // analysis
    std::array<double, 256> cosine, sine;           // DCT-IV rotations
    std::array<std::array<unsigned char, 48>, 48> curve; // the format's gradient curves
    std::array<double, kUnitCount> hearing;         // threshold in quiet, as energy per coefficient
    std::array<double, kUnitCount> bark;
};

const Tables& Get() {
    static const Tables tables = [] {
        Tables t{};
        for (int i = 0; i < 256; ++i) {
            t.window[i] = (std::sin(((i + 0.5) / 256 - 0.5) * std::numbers::pi) + 1.0) * 0.5;
        }
        static constexpr unsigned char kBase[48] = {1,  1,  1,  1,  2,  2,  2,  2,  3,  3,  3,  4,  4,  5,  5,  6,
                                                    7,  8,  9,  10, 11, 12, 13, 15, 16, 18, 19, 20, 21, 22, 23, 24,
                                                    25, 26, 26, 27, 27, 28, 28, 28, 29, 29, 29, 29, 30, 30, 30, 30};
        for (int length = 1; length <= 48; ++length) {
            for (int i = 0; i < length; ++i) t.curve[length - 1][i] = kBase[i * 48 / length];
        }
        for (int u = 0; u < kUnitCount; ++u) {
            const double khz = (QuantUnitToCoeffIndex[u] + QuantUnitToCoeffCount[u] * 0.5) * 93.75 / 1000.0;
            const double quiet = 3.64 * std::pow(khz, -0.8) - 6.5 * std::exp(-0.6 * (khz - 3.3) * (khz - 3.3)) +
                                 1e-3 * std::pow(khz, 4.0);
            t.hearing[u] = std::pow(10.0, (std::min(quiet, 60.0) - 4.0) / 10.0);
            t.bark[u] = 13.0 * std::atan(0.76 * khz) + 3.5 * std::atan(khz * khz / 56.25);
        }
        return t;
    }();
    return tables;
}

// DCT-IV of 256 values by a complex FFT of 128.
void Dct4(const double* in, double* out) {
    constexpr int n = 256, half = n / 2;
    static const auto twiddle = [] {
        std::array<double, 2 * half> t{};
        for (int i = 0; i < half; ++i) {
            const double a = -std::numbers::pi * (8 * i + 1) / (8.0 * n); // half of the phase before, half after
            t[2 * i] = std::cos(a), t[2 * i + 1] = std::sin(a);
        }
        return t;
    }();
    static const auto roots = [] {
        std::array<double, half> t{};
        for (int i = 0; i < half / 2; ++i) {
            const double a = -2 * std::numbers::pi * i / half;
            t[2 * i] = std::cos(a), t[2 * i + 1] = std::sin(a);
        }
        return t;
    }();
    double re[half], im[half];
    for (int i = 0; i < half; ++i) {
        const double a = in[2 * i], b = in[n - 1 - 2 * i], c = twiddle[2 * i], s = twiddle[2 * i + 1];
        int r = 0;
        for (int bit = 0; bit < 7; ++bit) r |= ((i >> bit) & 1) << (6 - bit);
        re[r] = a * c - b * s, im[r] = a * s + b * c;
    }
    for (int size = 2; size <= half; size *= 2) {
        const int step = half / size;
        for (int base = 0; base < half; base += size) {
            for (int i = 0; i < size / 2; ++i) {
                const double c = roots[2 * i * step], s = roots[2 * i * step + 1];
                const int p = base + i, q = p + size / 2;
                const double x = re[q] * c - im[q] * s, y = re[q] * s + im[q] * c;
                re[q] = re[p] - x, im[q] = im[p] - y;
                re[p] += x, im[p] += y;
            }
        }
    }
    for (int i = 0; i < half; ++i) {
        const double c = twiddle[2 * i], s = twiddle[2 * i + 1];
        out[2 * i] = re[i] * c - im[i] * s;
        out[n - 1 - 2 * i] = -(re[i] * s + im[i] * c);
    }
}

class Bits {
public:
    explicit Bits(std::span<std::uint8_t> out) : m_out{out} {}
    void Put(unsigned value, int bits) {
        for (int i = bits - 1; i >= 0; --i, ++m_at) {
            if ((value >> i & 1) && m_at / 8 < m_out.size()) m_out[m_at / 8] |= 0x80 >> (m_at & 7);
        }
    }
    void Align() { m_at = (m_at + 7) & ~std::size_t{7}; }
    std::size_t At() const { return m_at; }

private:
    std::span<std::uint8_t> m_out;
    std::size_t m_at = 0;
};

const HuffmanCodebook* Spectrum(int set, int unit, int precision) {
    return precision + 1 <= 7 ? &HuffmanSpectrum[set][precision + 1][QuantUnitToCodebookIndex[unit]] : nullptr;
}

} // namespace

struct At9Encoder::Channel {
    double spectrum[kFrame];
    int sf[kUnits];
    int mask[kUnits];
    int set[kUnits];
    double threshold[kUnits];
    // Per unit and precision, filled when first asked for.
    bool known[kUnits][16];
    int bits[kUnits][16];
    double noise[kUnits][16];
    signed short value[kFrame][16];
    // How the scale factors are written.
    int sf_mode, sf_a, sf_b, sf_bits; // sf_a: weights or base value, sf_b: length field
    int sf_base;
    int sf_value[kUnits];
};

struct At9Encoder::Choice {
    int mode, start_unit, end_unit, start_value, end_value, boundary;
};

At9Encoder::At9Encoder(std::span<const std::uint8_t, 4> config) {
    const unsigned word = config[0] << 24 | config[1] << 16 | config[2] << 8 | config[3];
    m_frame_bytes = (word >> 5 & 0x7ff) + 1;
    m_frames = 1 << (word >> 3 & 3);
    // FE, 48 kHz (7), one stereo block (2), 0. Below 88 bytes a frame every band would not fit well.
    m_valid = (word >> 16) == 0xfe74 && m_frame_bytes >= 88 && m_frame_bytes <= 512;
    // LibAtrac9 fills its code tables when a decoder is made.
    static const bool ready = [] {
        std::array<unsigned char, 4> any{0xfe, 0x74, 0x0f, 0xf0};
        void* decoder = Atrac9GetHandle();
        const bool made = decoder && Atrac9InitDecoder(decoder, any.data()) == 0;
        if (decoder) Atrac9ReleaseHandle(decoder);
        return made;
    }();
    m_valid = m_valid && ready;
}

void At9Encoder::Analyse(Channel& c, const double* x0, const double* x1) {
    const Tables& t = Get();
    double folded[kFrame];
    constexpr int half = kFrame / 2;
    for (int i = 0; i < half; ++i) {
        folded[half + i] = t.window[i] * x0[i] - t.window[255 - i] * x0[255 - i];
        folded[half - 1 - i] = -t.window[255 - i] * x1[i] - t.window[i] * x1[255 - i];
    }
    Dct4(folded, c.spectrum);
    for (double& x : c.spectrum) x *= 2.0 / kFrame;
    Weigh(c);
}

void At9Encoder::Weigh(Channel& c) {
    const Tables& t = Get();
    double energy[kUnits];
    for (int u = 0; u < kUnits; ++u) {
        double peak = 0;
        energy[u] = 0;
        for (int k = QuantUnitToCoeffIndex[u]; k < QuantUnitToCoeffIndex[u + 1]; ++k) {
            peak = std::max(peak, std::fabs(c.spectrum[k]));
            energy[u] += c.spectrum[k] * c.spectrum[k];
        }
        int sf = 0;
        while (sf < 31 && SpectrumScale[sf] < peak) ++sf;
        c.sf[u] = std::min(sf, 31);
    }
    // What a unit may hide: its own and its neighbours' energy, spread over the ear's bands.
    for (int u = 0; u < kUnits; ++u) {
        double sum = 0;
        for (int v = 0; v < kUnits; ++v) {
            const double d = t.bark[u] - t.bark[v];
            const double db = d >= 0 ? -10.0 * d : 25.0 * d;
            if (db > -60) sum += energy[v] * std::pow(10.0, db / 10.0);
        }
        const double width = QuantUnitToCoeffCount[u];
        const double offset = 14.0 + t.bark[u] * 0.25; // dB below what hides it
        c.threshold[u] = std::max(sum * std::pow(10.0, -offset / 10.0), t.hearing[u] * width);
    }
    std::memset(c.known, 0, sizeof(c.known));
    std::memset(c.mask, 0, sizeof(c.mask));
    for (int u = 1; u < kUnits; ++u) {
        const int delta = c.sf[u] - c.sf[u - 1];
        if (delta > 1) c.mask[u] += std::min(delta - 1, 5);
        else if (delta < -1) c.mask[u - 1] += std::min(-delta - 1, 5);
    }
    // The decoder's choice between its two sets of code books.
    std::memset(c.set, 0, sizeof(c.set));
    int average = 6;
    for (int u = 0; u < 12; ++u) average += c.sf[u];
    average /= 12;
    const auto next = [&](int u) { return c.sf[std::min(u + 1, kUnits - 1)]; };
    for (int u = 8; u < kUnits; ++u) {
        const int low = std::min(c.sf[u - 1], next(u));
        if (c.sf[u] - low >= 3 || 2 * c.sf[u] - c.sf[u - 1] - next(u) >= 3) c.set[u] = 1;
    }
    for (int u = 12; u < kUnits; ++u) {
        const int low = std::min(c.sf[u - 1], next(u));
        if (!c.set[u] && c.sf[u] - low >= 2 && c.sf[u] >= average - (QuantUnitToCoeffCount[u] == 16 ? 1 : 0)) c.set[u] = 1;
    }
}

void At9Encoder::UnitCost(Channel& c, int unit, int p) {
    if (c.known[unit][p]) return;
    c.known[unit][p] = true;
    const int first = QuantUnitToCoeffIndex[unit], count = QuantUnitToCoeffCount[unit];
    const double scale = SpectrumScale[c.sf[unit]], step = QuantizerStepSize[p] * scale;
    const int limit = (1 << p) - 1;
    for (int k = first; k < first + count; ++k) {
        const double x = c.spectrum[k];
        const int v = std::min(limit, static_cast<int>(std::fabs(x) / step + 0.46));
        c.value[k][p] = static_cast<signed short>(x < 0 ? -v : v);
    }
    int bits = 0;
    if (const HuffmanCodebook* book = Spectrum(c.set[unit], unit, p)) {
        const int mask = (1 << book->ValueBits) - 1;
        for (int k = first; k < first + count; k += book->ValueCount) {
            int code = 0;
            for (int j = 0; j < book->ValueCount; ++j) code |= (c.value[k + j][p] & mask) << (j * book->ValueBits);
            if (!book->Bits[code]) {
                // Some groups have no code, such as nothing but zeros at the lowest precision (the scale
                // factor says that a unit is not empty): take the nearest one that has.
                double nearest = 1e300;
                for (int other = 0; other < book->Length; ++other) {
                    if (!book->Bits[other]) continue;
                    double error = 0;
                    for (int j = 0; j < book->ValueCount; ++j) {
                        const double d = c.spectrum[k + j] - SignExtend32(other >> (j * book->ValueBits) & mask, book->ValueBits) * step;
                        error += d * d;
                    }
                    if (error < nearest) nearest = error, code = other;
                }
                for (int j = 0; j < book->ValueCount; ++j) {
                    c.value[k + j][p] = static_cast<signed short>(SignExtend32(code >> (j * book->ValueBits) & mask, book->ValueBits));
                }
            }
            bits += book->Bits[code];
        }
    } else {
        bits = count * (p + 1);
    }
    double noise = 0;
    for (int k = first; k < first + count; ++k) {
        const double error = c.spectrum[k] - c.value[k][p] * step;
        noise += error * error;
    }
    c.bits[unit][p] = bits;
    c.noise[unit][p] = noise;
}

// The cheapest of the format's ways to write the scale factors.
void At9Encoder::ScaleFactorCode(Channel& c, int index, const Channel* other, bool first_frame, const int* before) {
    c.sf_bits = 1 << 20;
    // Plain values above a base.
    if (index == 0) {
        const auto [low, high] = std::minmax_element(c.sf, c.sf + kUnits);
        for (int length = 2; length <= 5; ++length) {
            const int base = length < 5 ? *low : 0;
            const int bits = 2 + 2 + (length < 5 ? 5 : 0) + kUnits * length;
            if (*high - base >= 1 << length || bits >= c.sf_bits) continue;
            c.sf_mode = 1, c.sf_b = length - 2, c.sf_a = 0, c.sf_base = base, c.sf_bits = bits;
            for (int u = 0; u < kUnits; ++u) c.sf_value[u] = c.sf[u] - base;
        }
    }
    const auto deltas = [&](int mode, int a, int min_length, const int* v, int length_field, int extra, int base_low, int base_high) {
        const auto [low, high] = std::minmax_element(v, v + kUnits);
        if (*low < base_low || *low > base_high) return;
        for (int length = min_length; length <= min_length + 3; ++length) {
            if (*high - *low >= 1 << length) continue;
            const HuffmanCodebook& book = HuffmanScaleFactorsUnsigned[length];
            int bits = extra + length;
            for (int u = 1; u < kUnits; ++u) {
                const int n = book.Bits[(v[u] - v[u - 1]) & ((1 << length) - 1)];
                bits += n ? n : 4096;
            }
            if (bits >= c.sf_bits) continue;
            c.sf_mode = mode, c.sf_a = a, c.sf_b = length - length_field, c.sf_base = *low, c.sf_bits = bits;
            for (int u = 0; u < kUnits; ++u) c.sf_value[u] = v[u] - *low;
        }
    };
    int v[kUnits];
    for (int w = 0; w < 8; ++w) {
        for (int u = 0; u < kUnits; ++u) v[u] = c.sf[u] + ScaleFactorWeights[w][u];
        deltas(0, w, 3, v, 3, 2 + 3 + 5 + 2, 0, 31);
    }
    // Against the frame before, or the other channel.
    const auto against = [&](const int* base, int distance_mode, int delta_mode) {
        for (int u = 0; u < kUnits; ++u) v[u] = c.sf[u] - base[u];
        for (int length = 2; length <= 5; ++length) {
            const HuffmanCodebook& book = HuffmanScaleFactorsSigned[length];
            const int mask = (1 << length) - 1, top = (1 << (length - 1)) - 1;
            int bits = 2 + 2;
            bool fits = true;
            for (int u = 0; u < kUnits && fits; ++u) {
                const int n = book.Bits[v[u] & mask];
                fits = v[u] >= -top - 1 && v[u] <= top && n;
                bits += n;
            }
            if (!fits || bits >= c.sf_bits) continue;
            c.sf_mode = distance_mode, c.sf_a = -1, c.sf_b = length - 2, c.sf_bits = bits;
            for (int u = 0; u < kUnits; ++u) c.sf_value[u] = v[u] & mask;
        }
        if (delta_mode >= 0) deltas(delta_mode, -2, 1, v, 1, 2 + 5 + 2, -16, 15);
    };
    if (index == 0) {
        if (!first_frame) against(before, 2, 3);
    } else {
        against(other->sf, 1, 2);
        if (!first_frame) against(before, 3, -1);
    }
}

void At9Encoder::Encode(std::span<const std::int16_t> pcm, std::span<std::uint8_t> out) {
    const Tables& t = Get();
    // The code books' lookup tables are the decoder's; Bits and Codes are constant data.
    std::fill(out.begin(), out.end(), std::uint8_t{0});
    if (!m_valid || pcm.size() < static_cast<std::size_t>(SuperframeSamples() + kFrame) * 2 || out.size() < SuperframeBytes()) return;
    Bits w{out.first(SuperframeBytes())};
    const std::size_t total = SuperframeBytes() * 8;
    thread_local Channel channels[2];
    int before[2][kUnits]{};

    for (int f = 0; f < m_frames; ++f) {
        for (int ch = 0; ch < 2; ++ch) {
            double x[2][kFrame];
            for (int part = 0; part < 2; ++part) {
                for (int i = 0; i < kFrame; ++i) x[part][i] = pcm[((f + part) * kFrame + i) * 2 + ch];
            }
            Analyse(channels[ch], x[0], x[1]);
            ScaleFactorCode(channels[ch], ch, &channels[0], f == 0, before[ch]);
        }
        // Frames may differ in size within a superframe: this one gets its share of what is left.
        const std::size_t left = total - w.At();
        const int frames_left = m_frames - f;
        const int budget = static_cast<int>(left / frames_left) & ~7;

        Choice best{1, 0, 31, 31, 31, 0};
        double best_cost = 1e300;
        int gradient[kUnits + 1];
        const auto precision = [&](const Channel& c, const Choice& g, int u) {
            int p = c.sf[u] - gradient[u];
            if (g.mode) {
                p += c.mask[u];
                if (p > 0) p = g.mode == 1 ? p / 2 : g.mode == 2 ? 3 * p / 8 : p / 4;
            }
            return std::max(p, 1) + (u < g.boundary ? 1 : 0);
        };
        const auto make = [&](const Choice& g) {
            for (int u = 0; u <= kUnits; ++u) gradient[u] = u < g.end_unit ? g.start_value : g.end_value;
            const int values = g.end_value - g.start_value, units = g.end_unit - g.start_unit;
            if (units <= 0 || values == 0) return;
            const double scale = (std::abs(values) - 1) / 31.0;
            for (int u = g.start_unit; u < g.end_unit && u <= kUnits; ++u) {
                const int rise = 1 + static_cast<int>(t.curve[units - 1][u - g.start_unit] * scale);
                gradient[u] = g.start_value + (values < 0 ? -rise : rise);
            }
        };
        const auto head = [&] { return 1 + 1 + (f == 0 ? 4 + 4 + 1 : 0) + 2 + 4 + 2 + 1 + channels[0].sf_bits + channels[1].sf_bits; };
        // Gives the frame's bits, or -1 when a unit would need the second, finer layer.
        const auto measure = [&](const Choice& g, double* cost) {
            make(g);
            int bits = head() + (g.mode ? 10 : 22);
            double sum = 0;
            for (int ch = 0; ch < 2; ++ch) {
                Channel& c = channels[ch];
                for (int u = 0; u < kUnits; ++u) {
                    const int p = precision(c, g, u);
                    if (p > 15) return -1;
                    UnitCost(c, u, p);
                    bits += c.bits[u][p];
                    if (cost) {
                        const double ratio = c.noise[u][p] / c.threshold[u];
                        // Audible noise counts by how far it is above the threshold; hidden noise a little.
                        sum += (ratio > 1 ? 1.0 + 3.0 * std::log2(ratio) : ratio) * std::sqrt(QuantUnitToCoeffCount[u]);
                    }
                }
            }
            if (cost) *cost = sum;
            return bits;
        };
        const auto consider = [&](Choice g) {
            // The more start_value, the fewer bits: the smallest that fits.
            int low = 0, high = 31;
            while (low < high) {
                g.start_value = (low + high) / 2;
                const int bits = measure(g, nullptr);
                if (bits < 0 || bits > budget) low = g.start_value + 1;
                else high = g.start_value;
            }
            g.start_value = low;
            double cost = 0;
            int bits = measure(g, &cost);
            if (bits < 0 || bits > budget) return;
            // What is left over goes to the low units, one more bit each.
            for (int more : {4, 8, 12, 15}) {
                Choice wider = g;
                wider.boundary = more;
                double wider_cost = 0;
                const int wider_bits = measure(wider, &wider_cost);
                if (wider_bits < 0 || wider_bits > budget) break;
                if (wider_cost < cost) g = wider, cost = wider_cost, bits = wider_bits;
            }
            if (cost < best_cost) best = g, best_cost = cost;
        };
        // Even the coarsest steps cost something for each coefficient. In the rare frame where that is too
        // much, the highest units go until the rest fits.
        for (int kept = kUnits; kept >= 0; kept -= 2) {
            if (kept < kUnits) {
                for (int ch = 0; ch < 2; ++ch) {
                    std::fill(channels[ch].spectrum + QuantUnitToCoeffIndex[kept], channels[ch].spectrum + kFrame, 0.0);
                    Weigh(channels[ch]);
                    ScaleFactorCode(channels[ch], ch, &channels[0], f == 0, before[ch]);
                }
            }
            for (int mode = 1; mode <= 3; ++mode) {
                for (int start : {0, 6, 12, 16, 20, 24, 28, 31}) consider({mode, start, 31, 0, 31, 0});
            }
            for (int end_value : {6, 8, 10, 12, 14, 16, 18, 20, 23, 26}) {
                for (int start : {0, 8, 16}) consider({0, start, kUnits, 0, end_value, 0});
            }
            if (best_cost < 1e300) break;
        }

        make(best);
        w.Put(f != 0, 1);
        w.Put(f != 0, 1); // the bands are the first frame's
        if (f == 0) {
            w.Put(kBandCount - 3, 4);
            w.Put(kBandCount - 3, 4); // separate channels in every band
            w.Put(0, 1);              // no band extension
        }
        w.Put(best.mode, 2);
        if (best.mode) {
            w.Put(best.start_unit, 5), w.Put(best.start_value, 5);
        } else {
            w.Put(best.start_unit, 6), w.Put(best.end_unit - 1, 6), w.Put(best.start_value, 5), w.Put(best.end_value, 5);
        }
        w.Put(best.boundary, 4);
        w.Put(0, 1); // first channel is the primary one
        w.Put(0, 1); // no signs
        w.Put(0, 1); // no extension data
        for (int ch = 0; ch < 2; ++ch) {
            Channel& c = channels[ch];
            w.Put(c.sf_mode, 2);
            if (c.sf_a == -1) { // distances
                w.Put(c.sf_b, 2);
                const HuffmanCodebook& book = HuffmanScaleFactorsSigned[c.sf_b + 2];
                for (int u = 0; u < kUnits; ++u) w.Put(book.Codes[c.sf_value[u]], book.Bits[c.sf_value[u]]);
            } else if (ch == 0 && c.sf_mode == 1) { // plain
                w.Put(c.sf_b, 2);
                const int length = c.sf_b + 2;
                if (length < 5) w.Put(c.sf_base, 5);
                for (int u = 0; u < kUnits; ++u) w.Put(c.sf_value[u], length);
            } else { // steps from unit to unit
                const bool weights = c.sf_a >= 0;
                if (weights) w.Put(c.sf_a, 3);
                w.Put(weights ? c.sf_base : c.sf_base + 16, 5);
                w.Put(c.sf_b, 2);
                const int length = c.sf_b + (weights ? 3 : 1);
                const HuffmanCodebook& book = HuffmanScaleFactorsUnsigned[length];
                w.Put(c.sf_value[0], length);
                for (int u = 1; u < kUnits; ++u) {
                    const int step = (c.sf_value[u] - c.sf_value[u - 1]) & ((1 << length) - 1);
                    w.Put(book.Codes[step], book.Bits[step]);
                }
            }
            for (int u = 0; u < kUnits; ++u) {
                const int p = precision(c, best, u), first = QuantUnitToCoeffIndex[u], count = QuantUnitToCoeffCount[u];
                UnitCost(c, u, p);
                if (const HuffmanCodebook* book = Spectrum(c.set[u], u, p)) {
                    const int mask = (1 << book->ValueBits) - 1;
                    for (int k = first; k < first + count; k += book->ValueCount) {
                        int code = 0;
                        for (int j = 0; j < book->ValueCount; ++j) code |= (c.value[k + j][p] & mask) << (j * book->ValueBits);
                        w.Put(book->Codes[code], book->Bits[code]);
                    }
                } else {
                    for (int k = first; k < first + count; ++k) w.Put(c.value[k][p] & ((1 << (p + 1)) - 1), p + 1);
                }
            }
            std::copy(c.sf, c.sf + kUnits, before[ch]);
        }
        w.Align();
    }
    // What the last frame leaves over is bytes of 1: the console's decoder gives up on a stream with
    // anything else there.
    std::fill(out.begin() + static_cast<std::ptrdiff_t>(std::min(w.At() / 8, out.size())), out.end(), std::uint8_t{1});
}

} // namespace Gt4Music
