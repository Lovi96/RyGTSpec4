// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <numbers>
#include <optional>

#include "ryty_gpu/gt4_music/gt4_song.h"

namespace Gt4Music {

namespace {

using Bytes = std::span<const std::uint8_t>;
constexpr double kRate = 48000.0;
constexpr double kChipRate = 44100.0; // a sample's own rate at its root note
constexpr double kMore = 3.0; // of the second time round
constexpr double kLongest = 600.0;
constexpr double kLoudness = 0.27; // about -11 dB
constexpr float kPeak = 0.89f;     // -1 dB: the encoder adds a little

struct OutOfRange {};

template <class T>
T Read(Bytes data, std::size_t at) {
    if (at > data.size() || data.size() - at < sizeof(T)) throw OutOfRange{};
    T value;
    std::memcpy(&value, data.data() + at, sizeof(T));
    return value;
}

struct Event {
    double seconds;
    std::uint8_t status, a, b;
};

// The notes in playing order.
struct Sequence {
    std::vector<Event> events;
    double end = 0;
    double loop_start = 0, loop_end = 0;
};

Sequence ReadSequence(Bytes song) {
    if (Read<std::uint32_t>(song, 0) != 0x71737353) throw OutOfRange{}; // "Sssq"
    const double ticks_per_beat = Read<std::uint32_t>(song, 4);
    if (ticks_per_beat < 1) throw OutOfRange{};
    std::size_t at = 8;
    double seconds = 0, tempo = 0.5;
    int status = 0;
    std::vector<Event> events;
    std::optional<double> loop_start, loop_end;
    std::size_t loop_first = 0, loop_last = 0;
    for (;;) {
        std::uint32_t delta = 0;
        for (int i = 0; i < 5; ++i) {
            const auto b = Read<std::uint8_t>(song, at++);
            delta = delta << 7 | (b & 0x7f);
            if (b < 0x80) break;
        }
        seconds += delta * tempo / ticks_per_beat;
        if (seconds > kLongest) throw OutOfRange{};
        if (Read<std::uint8_t>(song, at) >= 0x80) status = song[at++];
        if (status == 0xff) {
            const auto kind = Read<std::uint8_t>(song, at), length = Read<std::uint8_t>(song, at + 1);
            if (kind == 0x51) tempo = (Read<std::uint8_t>(song, at + 2) << 16 | Read<std::uint8_t>(song, at + 3) << 8 | Read<std::uint8_t>(song, at + 4)) / 1e6;
            at += 2 + length;
            if (kind == 0x2f) break;
            continue;
        }
        const int kind = status & 0xf0;
        const bool one = kind == 0x80 || kind >= 0xc0;
        const Event event{seconds, static_cast<std::uint8_t>(status), Read<std::uint8_t>(song, at),
                          one ? std::uint8_t{0} : Read<std::uint8_t>(song, at + 1)};
        at += one ? 1 : 2;
        if (kind == 0xb0 && event.a == 99) { // the loop's marks
            if (event.b == 20 && !loop_start) loop_start = seconds, loop_first = events.size();
            if (event.b == 30 && loop_start) loop_end = seconds, loop_last = events.size();
            continue;
        }
        events.push_back(event);
    }
    Sequence s;
    if (!loop_start || !loop_end || *loop_end - *loop_start < 5) {
        s.events = std::move(events);
        s.end = seconds + 3;
        return s;
    }
    // A little of the second time round, for what still sounds from the first.
    s.loop_start = *loop_start, s.loop_end = *loop_end;
    s.events.assign(events.begin(), events.begin() + loop_last);
    for (std::size_t i = loop_first; i < loop_last; ++i) {
        Event e = events[i];
        e.seconds += *loop_end - *loop_start;
        if (e.seconds > *loop_end + kMore) break;
        s.events.push_back(e);
    }
    s.end = *loop_end + kMore;
    return s;
}

struct Tone {
    int low, high, root, fine;
    std::size_t offset;
    std::uint16_t adsr1, adsr2;
    int pan, volume, bend;
};

struct Program {
    int volume = 127, pan = 64, bend = 2;
    std::vector<Tone> tones;
};

struct Sample {
    std::vector<float> data;
    std::optional<std::size_t> loop;
};

class Instruments {
public:
    explicit Instruments(Bytes ins) : m_ins{ins}, m_body{Read<std::uint32_t>(ins, 8)} {
        const std::size_t table = 0x20 + std::size_t{Read<std::uint32_t>(ins, 0x30)};
        const int count = Read<std::uint16_t>(ins, table) + 1;
        for (int i = 0; i < std::min(count, 128); ++i) {
            const auto offset = Read<std::uint16_t>(ins, table + 2 + 2 * i);
            if (offset == 0xffff) continue;
            const std::size_t p = table + offset;
            Program program;
            const auto head = Read<std::array<std::uint8_t, 8>>(ins, p);
            program.volume = head[1], program.pan = head[2], program.bend = head[4];
            const bool kit = head[0] == 0xff; // one sample for each key; else the number of tones, bit 7 a flag
            const int tones = kit ? head[7] - head[6] + 1 : (head[0] & 0x7f) + 1;
            for (int j = 0; j < tones; ++j) {
                const auto t = Read<std::array<std::uint8_t, 16>>(ins, p + 8 + 16 * j);
                if (std::all_of(t.begin(), t.end(), [](std::uint8_t b) { return b == 0xff; })) continue;
                Tone tone;
                tone.low = kit ? head[6] + j : t[0], tone.high = kit ? head[6] + j : t[1];
                tone.root = t[2], tone.fine = static_cast<std::int8_t>(t[3]);
                tone.offset = (std::size_t{t[5]} << 16 | t[7] << 8 | t[6]) * 16;
                tone.adsr1 = static_cast<std::uint16_t>(t[8] | t[9] << 8), tone.adsr2 = static_cast<std::uint16_t>(t[10] | t[11] << 8);
                tone.volume = t[12], tone.pan = t[13], tone.bend = t[14];
                program.tones.push_back(tone);
            }
            m_programs[i] = std::move(program);
        }
    }

    const Program* Find(int program) const {
        const auto it = m_programs.find(program);
        return it == m_programs.end() ? nullptr : &it->second;
    }

    // PS-ADPCM: 16 bytes for 28 samples.
    const Sample& Get(std::size_t offset) {
        const auto [it, added] = m_samples.try_emplace(offset);
        Sample& s = it->second;
        if (!added) return s;
        static constexpr int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
        int s1 = 0, s2 = 0;
        for (std::size_t p = m_body + offset; p + 16 <= m_ins.size(); p += 16) {
            const int shift = m_ins[p] & 15, filter = std::min(m_ins[p] >> 4, 4), flags = m_ins[p + 1];
            if (flags & 4) s.loop = s.data.size();
            for (int i = 0; i < 28; ++i) {
                const int nibble = m_ins[p + 2 + i / 2] >> (i & 1 ? 4 : 0) & 15;
                int v = shift < 13 ? ((nibble ^ 8) - 8) * 4096 >> shift : 0;
                v += (s1 * kFilter[filter][0] + s2 * kFilter[filter][1]) >> 6;
                v = std::clamp(v, -32768, 32767);
                s2 = s1, s1 = v;
                s.data.push_back(static_cast<float>(v) / 32768.0f);
            }
            if (flags & 1) {
                if (!(flags & 2)) s.loop.reset();
                break;
            }
        }
        if (s.loop && *s.loop >= s.data.size()) s.loop.reset();
        return s;
    }

private:
    Bytes m_ins;
    std::size_t m_body;
    std::map<int, Program> m_programs;
    std::map<std::size_t, Sample> m_samples;
};

// The sound chip's envelope, in steps of 32 samples.
class Envelope {
public:
    Envelope(std::uint16_t a, std::uint16_t b) : m_a{a}, m_b{b} {}
    /// The level after the next step, 0 to 1; negative when the voice has ended.
    float Step(bool held) {
        if (!held) m_phase = 3;
        switch (m_phase) {
        case 0:
            Add(m_a >> 8 & 127, false, m_a >> 15);
            if (m_level >= 0x7fff) m_level = 0x7fff, m_phase = 1;
            break;
        case 1: {
            const double sustain = std::min((m_a & 15) * 0x800 + 0x800, 0x7fff);
            Add((m_a >> 4 & 15) * 4, true, true);
            if (m_level <= sustain) m_level = sustain, m_phase = 2;
            break;
        }
        case 2:
            Add(m_b >> 6 & 127, m_b >> 14 & 1, m_b >> 15);
            break;
        default:
            Add((m_b & 31) * 4, true, m_b >> 5 & 1);
            if (m_level < 8) return -1;
        }
        m_level = std::clamp(m_level, 0.0, 32767.0);
        return static_cast<float>(m_level / 32768.0);
    }

private:
    void Add(int rate, bool falling, bool exponential) {
        const int shift = rate >> 2;
        double step = falling ? -(8 - (rate & 3)) : 7 - (rate & 3);
        step = std::ldexp(step, 11 - shift);
        if (exponential && !falling && m_level > 0x6000) step /= 4;
        if (exponential && falling) step *= m_level / 32768.0;
        m_level += step * 32;
    }
    std::uint16_t m_a, m_b;
    int m_phase = 0;
    double m_level = 0;
};

struct Note {
    int program, key, velocity, volume, expression, pan, channel;
    double from, to;
    int bend;
};

} // namespace

std::size_t SongCount(Bytes sqt) {
    if (sqt.size() < 12 || std::memcmp(sqt.data(), "Ssqt", 4) != 0) return 0;
    std::uint32_t last;
    std::memcpy(&last, sqt.data() + 4, 4);
    return last < 256 && 8 + 4 * (std::size_t{last} + 1) <= sqt.size() ? last + 1 : 0;
}

double SongLoopEnd(Bytes sqt, std::size_t song) try {
    if (song >= SongCount(sqt)) return 0;
    const std::size_t start = Read<std::uint32_t>(sqt, 8 + 4 * song);
    return start < sqt.size() ? ReadSequence(sqt.subspan(start)).loop_end : 0;
} catch (const OutOfRange&) {
    return 0;
}

Music RenderSong(Bytes sqt, Bytes ins, std::size_t song) try {
    if (song >= SongCount(sqt)) return {};
    const std::size_t start = Read<std::uint32_t>(sqt, 8 + 4 * song);
    if (start >= sqt.size()) return {};
    const Sequence sequence = ReadSequence(sqt.subspan(start));
    Instruments instruments{ins};

    struct ChannelState { int program = 0, volume = 127, expression = 127, pan = 64, bend = 64; };
    std::array<ChannelState, 16> channels;
    std::array<std::vector<std::pair<double, int>>, 16> bends;
    std::map<int, std::deque<Note>> held;
    std::vector<Note> notes;
    for (const Event& e : sequence.events) {
        const int ch = e.status & 15, kind = e.status & 0xf0;
        ChannelState& c = channels[ch];
        if (kind == 0xb0) {
            if (e.a == 7) c.volume = e.b;
            if (e.a == 10) c.pan = e.b;
            if (e.a == 11) c.expression = e.b;
        } else if (kind == 0xc0) {
            c.program = e.a;
        } else if (kind == 0xe0) {
            c.bend = e.a;
            bends[ch].emplace_back(e.seconds, e.a);
        } else if (kind == 0x90 && e.b) {
            held[ch << 8 | e.a].push_back({c.program, e.a, e.b, c.volume, c.expression, c.pan, ch, e.seconds, 0, c.bend});
        } else if (kind == 0x80 || kind == 0x90) {
            auto& queue = held[ch << 8 | e.a];
            if (queue.empty()) continue;
            notes.push_back(queue.front());
            notes.back().to = e.seconds;
            queue.pop_front();
        }
    }
    for (auto& [key, queue] : held) {
        for (Note& n : queue) n.to = sequence.end, notes.push_back(n);
    }

    const auto total = static_cast<std::size_t>(sequence.end * kRate);
    std::vector<float> mix(total * 2);
    for (const Note& n : notes) {
        const Program* program = instruments.Find(n.program);
        if (!program) continue;
        for (const Tone& tone : program->tones) {
            if (n.key < tone.low || n.key > tone.high) continue;
            const Sample& sample = instruments.Get(tone.offset);
            if (sample.data.size() < 2) continue;
            const double range = tone.bend ? tone.bend : program->bend;
            const double base = std::exp2((n.key - tone.root + tone.fine / 256.0) / 12.0) * kChipRate / kRate;
            const auto bent = [&](int bend) { return base * std::exp2((bend - 64) / 64.0 * range / 12.0); };
            double step = bent(n.bend);
            const auto& moves = bends[n.channel];
            auto move = std::lower_bound(moves.begin(), moves.end(), n.from, [](const auto& m, double t) { return m.first < t; });
            const double gain = n.velocity / 127.0 * n.volume / 127.0 * n.expression / 127.0 * program->volume / 127.0 * tone.volume / 127.0;
            const int pan = std::clamp(n.pan + program->pan - 64 + tone.pan - 64, 0, 127);
            const float left = static_cast<float>(gain * std::cos(pan / 127.0 * std::numbers::pi / 2));
            const float right = static_cast<float>(gain * std::sin(pan / 127.0 * std::numbers::pi / 2));

            Envelope envelope{tone.adsr1, tone.adsr2};
            const auto first = static_cast<std::size_t>(n.from * kRate), release = static_cast<std::size_t>(n.to * kRate);
            const std::size_t size = sample.data.size();
            double at = 0;
            float level = 0;
            bool ended = false;
            for (std::size_t block = first; block < total && !ended; block += 32) {
                while (move != moves.end() && move->first * kRate <= static_cast<double>(block)) step = bent((move++)->second);
                const float next = envelope.Step(block < release);
                if (next < 0) break;
                const float rise = (next - level) / 32;
                for (std::size_t i = block; i < std::min(block + 32, total); ++i) {
                    if (at >= static_cast<double>(size)) {
                        if (!sample.loop) { ended = true; break; }
                        at = *sample.loop + std::fmod(at - *sample.loop, static_cast<double>(size - *sample.loop));
                    }
                    // Between two samples: a curve through the four around it.
                    const auto k = static_cast<std::size_t>(at);
                    const auto t = static_cast<float>(at - static_cast<double>(k));
                    const auto pick = [&](std::size_t j) { return j < size ? sample.data[j] : sample.loop ? sample.data[*sample.loop + (j - size) % (size - *sample.loop)] : 0.0f; };
                    const float a = k ? sample.data[k - 1] : 0.0f, b = sample.data[k], c = pick(k + 1), d = pick(k + 2);
                    const float y = b + 0.5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
                    level += rise;
                    mix[2 * i] += y * level * left, mix[2 * i + 1] += y * level * right;
                    at += step;
                }
            }
        }
    }
    return {std::move(mix), sequence.loop_start, sequence.loop_end};
} catch (const OutOfRange&) {
    return {};
}

void Level(std::vector<float>& stereo) {
    // The mean of the louder half of the track's half seconds, so silence and quiet bars do not count.
    constexpr std::size_t kBlock = 48000;
    std::vector<double> power;
    for (std::size_t i = 0; i + kBlock <= stereo.size(); i += kBlock) {
        double sum = 0;
        for (std::size_t j = i; j < i + kBlock; ++j) sum += double{stereo[j]} * stereo[j];
        power.push_back(sum / kBlock);
    }
    if (power.empty()) return;
    std::sort(power.begin(), power.end(), std::greater<>{});
    power.resize((power.size() + 1) / 2);
    double mean = 0;
    for (const double p : power) mean += p / static_cast<double>(power.size());
    if (mean <= 0) return;
    const auto gain = static_cast<float>(kLoudness / std::sqrt(mean));
    for (float& x : stereo) x *= gain;

    // A limiter: turns down in time for each peak, and comes back slowly.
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

Pcm ToPcm(const std::vector<float>& stereo) {
    Pcm pcm(stereo.size());
    for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<std::int16_t>(std::lrint(std::clamp(stereo[i], -1.0f, 1.0f) * 32767.0f));
    return pcm;
}

} // namespace Gt4Music
