// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: finds out how a song of GT7 is laid out, and lays another over it.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace Gt4Music {

/// The stream formats GT7's songs have: 168, 192 and 288 kbit/s.
inline constexpr std::array<std::array<std::uint8_t, 4>, 3> kFormats{{
    {0xfe, 0x74, 0x0d, 0xf0}, {0xfe, 0x74, 0x0f, 0xf0}, {0xfe, 0x74, 0x17, 0xf0}}};
inline constexpr std::array<std::size_t, 3> kSuperframeBytes{448, 512, 768};
inline constexpr std::size_t kSuperframeSamples = 1024;

struct Framing {
    std::size_t format;  // of kFormats
    std::uint64_t start; // where the audio begins in the file
};

/// The framing of a song, from a piece of its file that was read at `offset`; nothing when the piece
/// is too short or no song.
std::optional<Framing> FindFraming(std::span<const std::uint8_t> data, std::uint64_t offset);

/// Whether another piece of the file goes with the framing.
bool Fits(const Framing& framing, std::span<const std::uint8_t> data, std::uint64_t offset);

/// Encodes 48 kHz stereo; the end is filled up with silence.
std::vector<std::uint8_t> EncodeSong(std::span<const std::int16_t> pcm, std::size_t format);

/// Gives superframes of what is to be heard, from `first` on.
using ReadSuperframes = std::function<bool(std::uint64_t first, std::span<std::uint8_t> out)>;

/// The last superframes before `end`, faded out.
std::vector<std::uint8_t> FadedEnd(std::size_t format, std::uint64_t end, std::size_t count, const ReadSuperframes& read);

} // namespace Gt4Music
