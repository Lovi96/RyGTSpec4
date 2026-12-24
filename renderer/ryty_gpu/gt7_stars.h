// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

#include "common/types.h"

namespace Vulkan::RytyVr {

/// Around a draw's stars in the picture's units, -1 to 1 (PERF-GT7-336).
struct StarBox {
    float left = 0.0f, right = 0.0f, low = 0.0f, high = 0.0f;
    bool known = false;
};

/// PERF-GT7-332: whether none of a draw's stars can light a pixel of this frame's picture, worked out from what the draw's
/// vertex stage reads: the view's constants and the star list. It reads the list up to the first star that can be seen (16
/// bytes each; all lists together are 2 MB). False: `seen` is around the stars that can be, if `box_wanted`.
inline bool NoStarSeen(const u32* user_data, u32 first, u32 count, bool box_wanted, StarBox& seen) {
    seen = {};
    StarBox box;
    const auto pointer = [&](const u32* words) {
        return (u64{words[1] & 0xfff} << 32) | words[0];
    };
    const u64 view_at = pointer(user_data), list_at = pointer(user_data + 2);
    if (view_at == 0 || list_at == 0) {
        return false;
    }
    u32 list[11];
    std::memcpy(list, reinterpret_cast<const void*>(list_at), sizeof(list));
    const u32 stride = (list[1] >> 16) & 0x3fff, stars = list[2];
    if (list[10] != 0 || stride != 16 || u64{first} + count > stars) {
        return false; // the other kind, given by its place: always drawn
    }
    const float* const view = reinterpret_cast<const float*>(view_at);
    const float* const matrix = view + 0x3da; // a star's direction, four floats a row, to the picture
    const float far_away = view[0x42d] * view[0x149];
    // Half the widest quad the shaders make of a star, in the picture's units.
    const float edge = 1.0f + std::max(view[0x433], std::sqrt(std::max(view[0x12f], 0.0f)) * view[0x43c]) *
                                  std::max(view[0x156], view[0x157]);
    if (!(edge >= 1.0f && edge < 2.0f)) {
        return false;
    }
    constexpr float kHorizon = -0.05f; // three degrees under it: the ground is in front
    const float* star = reinterpret_cast<const float*>(pointer(list)) + u64{first} * 4;
    for (u32 i = 0; i < count; ++i, star += 4) {
        const float up = star[0] * view[0x3fb] + star[1] * view[0x3ff] + star[2] * view[0x403];
        if (up < kHorizon) {
            continue;
        }
        const float x = star[0] * far_away, y = star[1] * far_away, z = star[2] * far_away;
        const auto at = [&](u32 k) { return x * matrix[k] + y * matrix[4 + k] + z * matrix[8 + k] + matrix[12 + k]; };
        const float reach = at(3) * edge;
        // Written so that anything that is not a number counts as seen.
        if (!(reach <= 0.0f || std::abs(at(0)) > reach || std::abs(at(1)) > reach)) {
            if (!box_wanted) {
                return false;
            }
            const float across = at(0) / at(3), up_there = at(1) / at(3), half = edge - 1.0f;
            if (!(std::abs(across) <= 4.0f && std::abs(up_there) <= 4.0f)) {
                return false; // not a number: no box, drawn everywhere
            }
            const StarBox one{across - half, across + half, up_there - half, up_there + half, true};
            box = !box.known ? one
                             : StarBox{std::min(box.left, one.left), std::max(box.right, one.right),
                                       std::min(box.low, one.low), std::max(box.high, one.high), true};
        }
    }
    seen = box;
    return !box.known;
}

} // namespace Vulkan::RytyVr
