// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <type_traits>
#include "common/assert.h"
#include "common/recursive_lock.h"

namespace Common::Detail {

struct RecursiveLockState {
    void* mutex;
    RecursiveLockType type;
    int count;
};

// FIX-SGT-525: plain data, which no destructor takes away. Game code still runs on a thread whose
// thread-local objects are gone: libkernel calls the game's destructors for thread-specific data
// when the thread ends, after the renderer's (loaded later, so taken down first). A write of
// theirs to a tracked page then brought the fault handler here (Rasterizer::IsMapped). With an
// std::unordered_map, by then destroyed, the lookup itself faulted, the handler took that fault
// too, and so on until the stack was used up (0xc00000fd on a 'WorkT' thread, GT7 back at the
// menus after a race). One mutex uses these locks; a few entries are plenty.
using LockStates = std::array<RecursiveLockState, 8>;
static_assert(std::is_trivially_destructible_v<LockStates>);
constinit thread_local LockStates g_recursive_locks{};

static RecursiveLockState* FindLock(void* mutex) {
    for (auto& state : g_recursive_locks) {
        if (state.count != 0 && state.mutex == mutex) {
            return &state;
        }
    }
    return nullptr;
}

bool IncrementRecursiveLock(void* mutex, RecursiveLockType type) {
    if (auto* state = FindLock(mutex)) {
        ASSERT(state->type == type);
        ++state->count;
        return false;
    }
    for (auto& state : g_recursive_locks) {
        if (state.count == 0) {
            state = {mutex, type, 1};
            return true;
        }
    }
    UNREACHABLE_MSG("More than {} recursive locks held by one thread", g_recursive_locks.size());
}

bool DecrementRecursiveLock(void* mutex, RecursiveLockType type) {
    auto* state = FindLock(mutex);
    ASSERT(state != nullptr && state->type == type);
    return --state->count == 0;
}

} // namespace Common::Detail
