// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan::CompilePlay {

/// PERF-SGT-505: whether pipeline builds are held to a race's few at a time (FIX-GT7-109).
/// Out of a race session "in play" is only a measure: frames slower than 19 ms. A cold GT7 start
/// passes for play that way: its opening shows 26 frames a second with 2 draws each, and the first
/// menu's ~500 new pipelines were then built two at a time (11.5 pixel shaders a second on a Ryzen
/// 7 7745HX, against 29 with a menu's workers and 42 with a backlog's). So where the game tells when
/// a race runs (`race_known`, GAME-006), only a race narrows the builds; without that signal the
/// measure still does. What draws wait for still follows the measure (g_game_in_play).
constexpr bool NarrowsBuilds(bool in_play, bool race_session, bool race_known, bool races_only) {
    return in_play && (race_session || !race_known || !races_only);
}

} // namespace Vulkan::CompilePlay
