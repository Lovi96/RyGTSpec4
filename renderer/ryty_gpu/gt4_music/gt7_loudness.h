// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Test builds only: measures how loud GT7's own songs are, to give GT4's the same loudness.

#pragma once

#include <cstdint>
#include <span>

namespace Gt4Music {

struct Loudness {
    double lufs = -99;     // integrated (ITU-R BS.1770)
    double loud_half = -99; // what Level() goes by, in dB
    double peak = -99;     // dB
    double seconds = 0;
    int errors = 0;
};

/// Of the ATRAC9 superframes of a song.
Loudness MeasureSong(std::span<const std::uint8_t> audio, std::size_t format);

} // namespace Gt4Music
