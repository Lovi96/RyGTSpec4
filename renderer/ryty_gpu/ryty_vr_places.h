// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// FEAT-GT7-820: the VR code names every place in the game by its address in update 1.71. In update 1.73 the
// same code and variables lie elsewhere; the table in ryty_vr_places.cpp (made from both programs by
// tools/gt7-places) says where, and which bytes are there. A place that is not in it has not been found or not
// been checked: what needs it stays off with 1.73.

#include <span>

#include "common/types.h"

namespace Vulkan::RytyVr::Places {

enum class Update : u8 { None, V171, V173 };

/// Which update runs, by the code at its head pose getter and its VR switch. Before anything else here.
Update Detect(const u8* game);
Update Running();

/// Where `address` of 1.71 is in the running update. A place the table lacks: logged once, and an address
/// that is never mapped, so that a check left out ends in a plain fault instead of a write into other code.
u64 Lookup(u64 address);
extern bool g_moved; ///< 1.73 runs
inline u64 At(u64 address) {
    return g_moved ? Lookup(address) : address;
}
bool Known(u64 address);

/// The bytes the running update has at `address` of 1.71, given 1.71's; empty: not known, or not as many.
std::span<const u8> Bytes(u64 address, std::span<const u8> of_171);

} // namespace Vulkan::RytyVr::Places
