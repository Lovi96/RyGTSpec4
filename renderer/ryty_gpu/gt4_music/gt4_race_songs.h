// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-342: the race music of a PS2 copy of Gran Turismo 4: recordings (bgm\us\race_NN.ads), and a
// list with their titles and artists (ads.inf).

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Gt4Music {

struct RaceSong {
    std::filesystem::path file;
    std::string title, artist, genre;
    double seconds = 0;
    bool own_file = false; // not of the PS2 copy, but one of the player's music files
};

/// The race songs in a folder, in the order of their numbers.
std::vector<RaceSong> FindRaceSongs(const std::filesystem::path& folder);

/// Whether this is the name of one of its files. (Not every name on a player's disk can be a plain string.)
bool IsRaceSong(const std::filesystem::path& path);

/// An .ads file as interleaved stereo at 48 kHz. Empty when it is none.
std::vector<float> ReadAds(const std::filesystem::path& path);

} // namespace Gt4Music
