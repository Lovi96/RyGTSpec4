// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Native {

/// GFX-GT7-733: the side of GT7's four shadow maps of the sun, which the compute queue may read in VR (PERF-GT7-399).
/// Set once before the game starts, when SHADGT_GT7_SHADOW_MAP_SIZE has made them larger.
inline u32 cascade_side = 1024;

} // namespace Native
