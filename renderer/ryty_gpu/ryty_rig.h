// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-793: the car's data for a sim rig's programs. GT7 itself answers the programs that know the
// console game (Qubic Manager on UDP 33741, Sensit Cockpit on 33739: docs/dev/GT7-RIG.md); this sends it
// to those that can't share these ports or want it in their own form: SimHub (fans, shakers) and Simucube
// Tuner (the ActivePedal's effects). Both are off until the launcher's Rig page turns them on:
//   RYGT_RIG_SIMHUB=1 (or a UDP port), RYGT_RIG_PEDAL=1.
#pragma once
#include <cstdint>

namespace RytyRig {

// Starts what the switches ask for. base: the game's executable (GT7 1.71 or 1.73).
void Install(std::uint8_t* base);
// Around the game's update of its Simulator Interface packet, on its thread.
void BeforeUpdate();
void Publish(const std::uint8_t* packet);
// The game ends: everything on the rig is told to rest.
void Stop();

} // namespace RytyRig
