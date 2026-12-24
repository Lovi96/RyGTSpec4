// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-321: what was made for GT7 in a headset and serves a monitor as well.

#include <cstdlib>

#include "common/game_title.h"
#include "ryty_gpu/gt7_stars.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_focus.h"

namespace Vulkan {

bool RytyGtsInRace();

namespace RytyVr {

bool SceneRuns() {
    return Requested() ? InStereo() : Common::IsGt7() && RytyGtsInRace();
}

bool SkipStars(u64 vertex_shader, const u32* user_data, u32 first, u32 count, StarBox& seen) {
    seen = {};
    constexpr u64 kStars = 0xc5f3bdff; // the vertex stage: reads a star, turns and projects it
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_STAR_SKIP");
        return !(env && env[0] == '0');
    }();
    if (vertex_shader != kStars || !wanted || !SceneRuns()) {
        return false;
    }
    static const bool sharp = [] {
        const char* const env = std::getenv("SHADGT_VR_STAR_SKIP_SHARP");
        return !(env && env[0] == '0') && FocusWanted();
    }();
    return NoStarSeen(user_data, first, count, sharp, seen);
}

} // namespace RytyVr
} // namespace Vulkan
