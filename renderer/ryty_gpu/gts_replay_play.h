// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>

// FIX-GTS-531: whether a GT Sport replay plays, from the race state GAME-006's hook reads each
// time the race module runs (ryty_game_patch.cpp). A replay never requests a start, so GAME-006
// never counts it as a running race; it plays when the race's session is open (gate) in phase 3
// (no live session; the pre-race screen is race type 3) with no start requested or made, not
// paused, while the race's clock runs (frozen 0: Impl+0x7438 in GT Sport 1.69, 1 through the
// replay's loading and its opening shots). A field the hook could not read is -1 and never counts.
namespace GtsReplayPlay {

struct Fields {
    int gate = -1;
    int requested = -1;
    int started = -1;
    int phase = -1;
    int type = -1;
    int paused = -1;
    int frozen = -1;
};

constexpr bool TimeRuns(const Fields& f) {
    return f.gate == 1 && f.requested == 0 && f.started == 0 && f.phase == 3 && f.type != 3 &&
           f.type >= 0 && f.paused == 0 && f.frozen == 0;
}

/// The race module's frames in a row with the replay's time running before it counts as playing
/// (a quarter of a second at 60): a frame's flicker during the loading does not count.
inline constexpr std::uint32_t kFramesToPlay = 15;

/// Counts the module's frames; Note answers whether the replay plays. It stops at once.
struct Counter {
    std::uint32_t frames = 0;

    bool Note(bool time_runs) {
        frames = time_runs ? std::min<std::uint32_t>(frames + 1, 1u << 20) : 0;
        return frames >= kFramesToPlay;
    }
};

} // namespace GtsReplayPlay
