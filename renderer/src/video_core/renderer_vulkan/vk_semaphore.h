// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <thread>
#include <queue>
#include "common/types.h"
#include "video_core/renderer_vulkan/second_queue.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

class Semaphore {
public:
    explicit Semaphore(const Instance& instance_);
    ~Semaphore();

    [[nodiscard]] u64 CurrentTick() const noexcept {
        return current_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 KnownGpuTick() const noexcept {
        return gpu_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return KnownGpuTick() >= tick;
    }

    [[nodiscard]] u64 NextTick() noexcept {
        return current_tick.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] vk::Semaphore Handle() const noexcept {
        return semaphore.get();
    }

    /// FIX-SGT-481: the work signaling `tick` goes to the driver now. CurrentTick is ahead of
    /// this: the recorder takes a tick before a command thread submits its work. Wait needs it
    /// from whoever submits, to tell late work from lost work.
    void NoteSubmitted(u64 tick) noexcept {
        submitted_tick.store(tick, std::memory_order_release);
    }

    [[nodiscard]] bool IsSubmitted(u64 tick) const noexcept {
        return submitted_tick.load(std::memory_order_acquire) >= tick;
    }

    /// Refresh the known GPU tick
    void Refresh();

    /// Waits for a tick to be hit on the GPU
    void Wait(u64 tick);

    /// PERF-SGT-496: from now on lists that signal `side` may hang on this timeline's ticks. A tick counts as reached
    /// (KnownGpuTick, IsFree, Wait) once its list is done too: what is freed by tick is what the lists use as well.
    void SetSide(Semaphore* side_) noexcept {
        side = side_;
    }

    /// PERF-SGT-496: a list that signals `value` hangs on `tick`. Before that tick's work is submitted.
    void AttachSide(u64 tick, u64 value) {
        side_work.Attach(tick, value);
    }

    /// PERF-SGT-496: what the second queue has to signal before `tick` counts as reached (0: nothing).
    [[nodiscard]] u64 SideNeeded(u64 tick) {
        return side_work.Any() ? side_work.Needs(tick) : 0;
    }

    /// PERF-SGT-496: whether this queue alone has done the tick's work, as last asked.
    [[nodiscard]] bool IsOwnDone(u64 tick) const noexcept {
        return own_tick.load(std::memory_order_acquire) >= tick;
    }

    /// PERF-SGT-496: waits for this queue's own part of the tick only.
    void WaitOwn(u64 tick);

protected:
    const Instance& instance;
    vk::UniqueSemaphore semaphore;    ///< Timeline semaphore.
    // PERF-GT7-715: the recorder reads current_tick for every draw, other threads write gpu_tick: a cache line each.
    alignas(64) std::atomic<u64> gpu_tick{0};     ///< Current known GPU tick.
    // PERF-SGT-496
    Semaphore* side{};            ///< the second queue's timeline
    std::atomic<u64> own_tick{0}; ///< how far this queue is by itself
    SideWork side_work;
    alignas(64) std::atomic<u64> current_tick{1}; ///< Current logical tick.
    /// FIX-SGT-481: last tick whose work the driver was given.
    alignas(64) std::atomic<u64> submitted_tick{0};
};

} // namespace Vulkan
