// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317, FEAT-GTS-536 (SHADGT_RACE_RATE): the races of GT7 (updates 1.71 and 1.73) and GT Sport (1.69) show
// 30 to 240 pictures a second at their normal speed, each with a race step of its own. What the game's refresh clock
// (VideoOut) has to know of it; the hooks are in race_rate_frames.inl.

#pragma once

#include <chrono>

#include "common/types.h"

namespace Gt7RaceRate {

/// SHADGT_RACE_RATE is set and the hooks are in the game's code.
bool Installed();

/// The most refreshes a second the game gets while a race is on the track. 0: those of the settings.
u32 Refreshes();

/// A refresh is due. In such a race it waits until the game can begin its next picture, as the refresh of a
/// screen with a variable rate does. When it comes.
std::chrono::steady_clock::time_point Refresh(std::chrono::steady_clock::time_point due);

} // namespace Gt7RaceRate
