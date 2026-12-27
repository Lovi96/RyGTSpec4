// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-347: finds GT4's songs in a folder with the player's own music files, whatever these are called.

#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Gt4Music {

/// A song to look for. `titles`, `artists` and `versions` are alternatives with | between them, in small
/// letters and digits only ("&" is "and").
struct WantedSong {
    const char* titles;        // the first is its usual one
    const char* artists;       // a part of the name is enough; "" when it is not known
    const char* versions = ""; // GT4 has a version of its own: words that tell it from others
    bool only_version = false; // the other versions are other music
    int number = 0;            // its track on the first disc of the official soundtrack, and how long that is
    double seconds = 0;
};

struct FoundSong {
    std::filesystem::path file;
    double seconds = 0;
    bool version = false; // it is the version that `versions` tells of
};

/// The player's file of each song, by the title and artist in its tags or its name; for the CD's tracks also by
/// their number and length, unless the file says that it is something else. FLAC goes before WAV, M4A and MP3.
std::vector<std::optional<FoundSong>> FindSongs(const std::filesystem::path& folder, std::span<const WantedSong> wanted);

} // namespace Gt4Music
