// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"

namespace AmdGpu {

/// PERF-SGT-245: what the command processor knew about a dispatch when it handed it to the
/// recorder. Set on the recorder thread by the dispatch's job, around the renderer's call.
/// `unsynced`: the guest queue sent no packet that orders work (event, wait, release, acquire,
/// memory write or copy) since its previous dispatch, so on the PS4 the two may run at once and
/// the game cannot depend on their order. `queue`: 0 for graphics, vqid + 1 for compute;
/// ~0u when unknown.
struct GuestDispatch {
    u32 queue = ~0u;
    bool unsynced = false;
};

inline thread_local GuestDispatch t_guest_dispatch;

/// FEAT-GT7-300: the guest compute queue (vqid + 1) whose job the recorder runs, 0 for graphics.
inline thread_local u32 t_guest_queue = 0;

class GuestQueueScope {
public:
    explicit GuestQueueScope(u32 queue) {
        t_guest_queue = queue;
    }
    ~GuestQueueScope() {
        t_guest_queue = 0;
    }
    GuestQueueScope(const GuestQueueScope&) = delete;
    GuestQueueScope& operator=(const GuestQueueScope&) = delete;
};

/// Sets t_guest_dispatch for the scope of one dispatch call.
class GuestDispatchScope {
public:
    GuestDispatchScope(u32 queue, bool unsynced) {
        t_guest_dispatch = {queue, unsynced};
    }
    ~GuestDispatchScope() {
        t_guest_dispatch = {};
    }
    GuestDispatchScope(const GuestDispatchScope&) = delete;
    GuestDispatchScope& operator=(const GuestDispatchScope&) = delete;
};

} // namespace AmdGpu
