// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Native {

/// GFX-GT7-733: the side of GT7's four shadow maps of the sun, which the compute queue may read (PERF-GT7-399).
/// Set once before the game starts, when SHADGT_GT7_SHADOW_MAP_SIZE has made them larger.
inline u32 cascade_side = 1024;

/// PERF-SGT-499: whether a map of them has this side. The one GT7's particles read keeps the game's own 1024 when the shadow
/// maps are made larger. (Without a branch: the profile of DispatchDirect, which asks this, fits only so.)
inline bool IsSunMapSide(u32 side) {
    return (side == cascade_side) | (side == 1024);
}
inline bool IsSunMap(u32 width, u32 height, u32 layers, u32 mips) {
    return IsSunMapSide(width) && height == width && layers == 4 && mips == 1;
}

} // namespace Native
