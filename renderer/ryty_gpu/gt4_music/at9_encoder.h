// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: an ATRAC9 encoder for stereo music at 48 kHz (frames of 256 samples), the format of
// GT7's own songs. It writes the plain features of the format only: every band, no joint stereo and
// no band extension, which the rates of GT7's music (168 to 288 kbit/s) do not need.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Gt4Music {

class At9Encoder {
public:
    static constexpr int kFrame = 256;

    /// `config` is the stream's four configuration bytes (FE ...). Check Valid() before use.
    explicit At9Encoder(std::span<const std::uint8_t, 4> config);

    bool Valid() const { return m_valid; }
    std::size_t SuperframeBytes() const { return m_frame_bytes * m_frames; }
    int SuperframeSamples() const { return kFrame * m_frames; }

    /// Encodes one superframe. `pcm` holds SuperframeSamples() + 256 interleaved stereo samples: the
    /// superframe's own and the 256 behind them, which its last frame overlaps. The decoder gives
    /// exactly the superframe's own samples back, once it has decoded the frame before them. No state
    /// is kept, so superframes can be made in any order.
    void Encode(std::span<const std::int16_t> pcm, std::span<std::uint8_t> out);

private:
    static constexpr int kUnits = 30;
    struct Channel;
    struct Choice;

    void Analyse(Channel& channel, const double* previous, const double* current);
    void Weigh(Channel& channel);
    void ScaleFactorCode(Channel& channel, int index, const Channel* first, bool first_frame, const int* before);
    void UnitCost(Channel& channel, int unit, int precision);

    bool m_valid = false;
    std::size_t m_frame_bytes = 0;
    int m_frames = 0;
};

} // namespace Gt4Music
