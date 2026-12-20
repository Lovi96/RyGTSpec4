// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>

#include "common/types.h"

#if defined(_MSC_VER) || defined(__x86_64__)
#include <immintrin.h>
#else
#include <thread>
#endif

namespace Common {

/// PERF-SGT-302: a mutex for locks taken at every draw and seldom contended. Unlocking it wakes a
/// thread only when one waits. A std::mutex is an SRW lock on Windows, and Wine's release of an
/// SRW lock always calls RtlWakeAddressAll, which takes a spin lock in a process-wide table of
/// waiters. Here a lock and an unlock without contention are one atomic operation each (3 ns
/// against 17 for a std::mutex under Proton). A waiter spins briefly, then waits on the address
/// (WaitOnAddress, a futex on Linux). Lockable; not for std::condition_variable.
class LeanMutex {
public:
    LeanMutex() = default;
    LeanMutex(const LeanMutex&) = delete;
    LeanMutex& operator=(const LeanMutex&) = delete;

    void lock() noexcept {
        u32 expected = Free;
        if (!state.compare_exchange_strong(expected, Locked, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            LockContended();
        }
    }

    [[nodiscard]] bool try_lock() noexcept {
        u32 expected = Free;
        return state.compare_exchange_strong(expected, Locked, std::memory_order_acquire,
                                             std::memory_order_relaxed);
    }

    void unlock() noexcept {
        if (state.exchange(Free, std::memory_order_release) == Waited) {
            state.notify_one();
        }
    }

private:
    static constexpr u32 Free = 0;
    static constexpr u32 Locked = 1; ///< and no thread waits
    static constexpr u32 Waited = 2; ///< and a thread may wait: the unlock wakes one

    void LockContended() noexcept {
        // The holders keep these locks for well under a microsecond: spin a little first.
        for (u32 spins = 0; spins < 64; ++spins) {
#if defined(_MSC_VER) || defined(__x86_64__)
            _mm_pause();
#else
            std::this_thread::yield();
#endif
            u32 expected = Free;
            if (state.load(std::memory_order_relaxed) == Free &&
                state.compare_exchange_weak(expected, Locked, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return;
            }
        }
        // Marked Waited, the lock is held by this thread when it was Free before: a thread that
        // took it so wakes another at its unlock, which can only cost an extra wake.
        while (state.exchange(Waited, std::memory_order_acquire) != Free) {
            state.wait(Waited, std::memory_order_relaxed);
        }
    }

    std::atomic<u32> state{Free};
};

} // namespace Common
