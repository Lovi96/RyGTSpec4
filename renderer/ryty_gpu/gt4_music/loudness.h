// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: how loud music is, and making it as loud as GT7's own.

#pragma once

#include <vector>

namespace Gt4Music {

/// The integrated loudness (ITU-R BS.1770) of 48 kHz stereo, in LUFS; -99 when there is nothing to hear.
double LoudnessOf(const std::vector<float>& stereo);

/// Brings a track to a loudness, its peaks held down.
void Level(std::vector<float>& stereo, double lufs);

} // namespace Gt4Music
