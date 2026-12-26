// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

#include "ryty_gpu/gt4_music/gt4_song.h"

namespace Gt4Music {

/// A FLAC, MP3, AAC or WAV file as 48 kHz stereo at the common loudness (Windows' own decoders). Empty
/// when it cannot be read.
Pcm ReadSoundFile(const std::filesystem::path& path);

/// Stereo from one sample rate to 48 kHz.
std::vector<float> To48k(const std::vector<float>& stereo, unsigned rate);

} // namespace Gt4Music
