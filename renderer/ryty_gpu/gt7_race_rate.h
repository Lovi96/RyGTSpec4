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

/// FIX-GT7-895 (SHADGT_VR_RACE_PHYSICS): the part of the hooks that corrects a headset's races is in the game's code.
/// Installed() is false then: the steps and the refreshes are ryty_vr.cpp's.
bool HeadsetInstalled();

/// Called by ryty_vr.cpp in the race's part of each update, before its steps (`race`: GTFramework::Organizer::Impl): how
/// many of them a second has, 60 are the game's own. Without the hooks nothing happens.
void HeadsetUpdate(const u8* race, u32 rate);

/// And at the end of each step: whether the race's clock moves on by a tick with the next one, and that step goes on
/// past it; `ticked`: it did with this one, of which the share `past` came after the tick (FIX-GT7-906).
void HeadsetStep(bool ticks, bool passes, bool ticked, float past);

} // namespace Gt7RaceRate
