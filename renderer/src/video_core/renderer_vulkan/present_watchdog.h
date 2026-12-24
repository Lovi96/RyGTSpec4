// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include "common/types.h"

namespace Vulkan {

/// What a call the present watchdog watches (FIX-SGT-292) waits for.
enum class WatchedWork : u8 {
    Window,       ///< Acquire and present: the window as well, so a time alone never ends them.
    Submitted,    ///< GPU work the driver has: it finishes within seconds or it was lost.
    NotSubmitted, ///< FIX-SGT-481: GPU work one of the renderer's threads has yet to submit.
};

/// A watched call in progress.
struct WatchedCall {
    s64 since = 0; ///< When it began, steady-clock ns; 0: none.
    const char* name = "";
    WatchedWork work = WatchedWork::Window;
};

/// The call in progress for the longest time, of any kind or only waits for submitted GPU work.
inline WatchedCall OldestCall(std::span<const WatchedCall> calls, bool submitted_only) {
    WatchedCall oldest;
    for (const WatchedCall& call : calls) {
        if (call.since != 0 && (oldest.since == 0 || call.since < oldest.since) &&
            (!submitted_only || call.work == WatchedWork::Submitted)) {
            oldest = call;
        }
    }
    return oldest;
}

/// Whether GPU work was lost, going by the time a wait for it takes. Only submitted work counts
/// (FIX-SGT-481): a wait for work not submitted yet lasts as long as the thread that records it
/// takes, over 10 s when it stands still for pipelines, and says nothing about the GPU.
class LostWorkCheck {
public:
    /// Seconds a wait for submitted work may take; 0: any time.
    explicit LostWorkCheck(s64 limit_seconds) : limit{limit_seconds} {}

    /// Called once a second with the calls in progress; true when the oldest wait for submitted
    /// work is over the limit. It must be over it in these ticks too, so a debugger's pause, one
    /// tick, is not 10 s. `patience`: how many times the limit it may take now (FIX-GT7-786).
    bool Tick(std::span<const WatchedCall> calls, s64 now, s64 patience = 1) {
        const s64 longest = limit * patience;
        const WatchedCall oldest = OldestCall(calls, true);
        if (oldest.since != wait.since) {
            ticks = 0;
        }
        ++ticks;
        wait = oldest;
        seconds = wait.since != 0 ? (now - wait.since) / 1'000'000'000 : 0;
        return limit > 0 && wait.since != 0 && seconds >= longest &&
               ticks >= static_cast<u32>(longest) - 1;
    }

    /// The wait the last tick looked at, and how long it had taken.
    const WatchedCall& Wait() const {
        return wait;
    }
    s64 Seconds() const {
        return seconds;
    }

private:
    s64 limit;
    WatchedCall wait;
    s64 seconds = 0;
    u32 ticks = 0;
};

} // namespace Vulkan
