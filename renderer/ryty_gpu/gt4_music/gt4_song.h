// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: plays the menu music of a PS2 copy of Gran Turismo 4. There it is no recording: a
// tune is a list of notes (<name>.sqt) for a set of short samples (<name>.ins), which the PS2's
// sound chip plays.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Gt4Music {

/// Interleaved stereo at 48 kHz.
using Pcm = std::vector<std::int16_t>;

/// How many tunes an .sqt file holds; 0 when it is none.
std::size_t SongCount(std::span<const std::uint8_t> sqt);

/// Plays one tune: its beginning and its loop, the loop again when that is still short, and then a
/// fade. Empty when the files are not what they should be.
Pcm RenderSong(std::span<const std::uint8_t> sqt, std::span<const std::uint8_t> ins, std::size_t song);

/// Brings a track to the common loudness, rounding off what would be too loud.
void Level(std::vector<float>& stereo);
Pcm ToPcm(std::vector<float> stereo);

} // namespace Gt4Music
