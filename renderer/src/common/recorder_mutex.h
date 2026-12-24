// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdlib>
#include <mutex>

#include "common/types.h"

#if defined(_MSC_VER) || defined(__x86_64__)
#include <immintrin.h>
#endif

namespace Common {

/// PERF-GT7-722 (SHADGT_RECORDER_LOCK=0: a std::recursive_mutex as before): a recursive mutex that one thread, the
/// recorder, takes with every draw and others a few times a frame. A locked instruction waits until all the thread
/// wrote before has reached the cache, and the lines a draw writes were last on another core: the unlock alone was
/// 2.3 % of the recorder. The owner thread now only stores `inside` and looks at `others`. Who else wants the lock
/// notes itself in `others`, has every processor do a fence (as PERF-GT7-420 does) and waits until the owner is out;
/// the owner then queues at `base` like anybody. Lockable; not for std::condition_variable.
class RecorderMutex {
public:
    RecorderMutex() = default;
    RecorderMutex(const RecorderMutex&) = delete;
    RecorderMutex& operator=(const RecorderMutex&) = delete;

    static bool On() noexcept {
#ifdef _WIN32
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_RECORDER_LOCK");
            return !(env && env[0] == '0');
        }();
        return on;
#else
        return false;
#endif
    }

    /// While it lives, its thread is the owner of every RecorderMutex. One at a time (a second one does nothing);
    /// made and ended while its thread holds none of them.
    class Owner {
    public:
        Owner() noexcept {
            if (On() && !owned.exchange(true)) {
                is_owner = true;
            }
        }
        ~Owner() {
            if (is_owner) {
                is_owner = false;
                owned.store(false, std::memory_order_release);
            }
        }
        Owner(const Owner&) = delete;
        Owner& operator=(const Owner&) = delete;
    };

    void lock() {
        if (is_owner) {
            LockOwner();
        } else {
            LockOther();
        }
    }

    void unlock() {
        if (is_owner) {
            UnlockOwner();
        } else {
            UnlockOther();
        }
    }

    /// Times another thread than the owner took one of them, each with a fence on every processor.
    static u64 OthersLocks() noexcept {
        return others_locks.load(std::memory_order_relaxed);
    }

private:
    void LockOwner() {
        if (depth++ != 0) {
            return;
        }
        inside.store(1, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst); // the processor's part: FlushOthers
        if (others.load(std::memory_order_acquire) == 0) [[likely]] {
            return;
        }
        inside.store(0, std::memory_order_release);
        inside.notify_all();
        base.lock();
        through_base = true;
    }

    void UnlockOwner() {
        if (--depth != 0) {
            return;
        }
        if (through_base) {
            through_base = false;
            base.unlock();
            return;
        }
        inside.store(0, std::memory_order_release);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (others.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            inside.notify_all();
        }
    }

    void LockOther() {
        if (!On()) {
            base.lock();
            return;
        }
        others.fetch_add(1);
        base.lock();
        if (other_depth++ != 0 || !owned.load()) {
            return;
        }
        others_locks.fetch_add(1, std::memory_order_relaxed);
        FlushOthers(); // now the owner has seen `others`, or its `inside` is seen here
        for (u32 spins = 0; inside.load(std::memory_order_acquire) != 0; ++spins) {
            if (spins < 256) {
#if defined(_MSC_VER) || defined(__x86_64__)
                _mm_pause();
#endif
            } else {
                inside.wait(1, std::memory_order_acquire);
            }
        }
    }

    void UnlockOther() {
        if (!On()) {
            base.unlock();
            return;
        }
        --other_depth;
        base.unlock();
        others.fetch_sub(1, std::memory_order_release);
    }

    /// A full fence on every processor that runs a thread of this process (thread.cpp).
    static void FlushOthers() noexcept;

    static inline thread_local bool is_owner = false;
    static inline std::atomic<bool> owned{false};
    static inline std::atomic<u64> others_locks{0};

    std::recursive_mutex base;
    u32 other_depth{}; ///< under base
    alignas(64) std::atomic<u32> inside{0}; ///< the owner holds it, not through base
    std::atomic<u32> others{0};             ///< threads that hold it or want it
    u32 depth{};                            ///< the owner's thread only
    bool through_base{};                    ///< the owner's thread only
};

} // namespace Common
