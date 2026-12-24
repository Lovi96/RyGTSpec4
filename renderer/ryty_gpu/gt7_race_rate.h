// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317 (SHADGT_RACE_RATE): GT7 1.71's races take more than 60 steps a second, each as much
// shorter, so more than 60 different pictures a second come out at the normal speed. What the game's
// refresh clock (VideoOut) has to know of it; the hooks are in gt7_race_rate.inl.

#pragma once

#include "common/types.h"

namespace Gt7RaceRate {

/// SHADGT_RACE_RATE is set and the hooks are in the game's code.
bool Installed();

/// The refreshes a second GT7 gets while a race is on the track. 0: those of the settings.
u32 Refreshes();

} // namespace Gt7RaceRate
