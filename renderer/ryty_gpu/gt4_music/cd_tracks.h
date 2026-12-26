// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <map>
#include <span>

namespace Gt4Music {

/// A track of the first disc of GT4's official soundtrack.
struct CdTrack {
    int number;
    const char* title;
    double seconds;
};

/// The player's files of these tracks, whatever they are called: known by the title in the name, or by
/// the track number in it, or by how long they are. FLAC goes before WAV, M4A and MP3.
std::map<int, std::filesystem::path> FindCdTracks(const std::filesystem::path& folder, std::span<const CdTrack> tracks);

/// How long a FLAC, WAV, M4A or MP3 file says it is, in seconds; 0 when that is not found.
double SoundFileSeconds(const std::filesystem::path& path);

} // namespace Gt4Music
