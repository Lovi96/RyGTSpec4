// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>

#include "common/types.h"
#include "common/unique_function.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

namespace Vulkan {

class CommandRing;
class Instance;

/// FEAT-GT7-300: the card's compute-only queue, for the guest's compute queues whose work reads and
/// writes guest memory only. GT7 builds a frame on answers from a chain of some thirty small
/// compute submits; behind the graphics work in one queue each answer took milliseconds.
/// Every graphics submission waits for the compute lists before it, so graphics work sees their
/// results, and whatever they use can retire with the graphics timeline.
class AsyncCompute {
public:
    /// PERF-GT7-398: the guest queues (bits, vqid + 1) whose work goes to this queue in a race.
    static inline std::atomic<u32> guest_queues{0};
    /// PERF-GT7-723: the rain's simulation counts as a guest queue of its own (the game uses eight): the rain around
    /// the car, the drops on the windows (new ones, their way, their sorting).
    static constexpr u32 RainLane = 31;
    /// PERF-SGT-500 (SHADGT_GRID_LANE=0: off; 2: on, and the order of its signals is checked): so does the queue of GT7's depth grid while a race hands its pictures over early
    /// (PERF-SGT-498). The game cannot finish a picture before the grid's answer, and asks for it with all of the last picture
    /// still before the card. The second queue's lists (PERF-SGT-496) come behind that; a lane takes along what its jobs need
    /// beforehand and waits only for work on the same memory. At other times the second queue is the better place: all graphics
    /// work waits for the lanes before it.
    static constexpr u32 GridLane = 30;
    static inline std::atomic<u32> grid_ring{0}; ///< that queue (vqid + 1), found by its first program; 0: not yet
    static bool GridLaneOn();
    static bool GridLaneChecked(); ///< SHADGT_GRID_LANE=2: its signals are watched, too
    static constexpr std::array<u64, 4> RainPrograms{0x27914ee1, 0x323618e9, 0xa0a712ee, 0x092c91ee};
    /// PERF-GT7-756: the guest queue of the culling; the rain comes in the same submits. Its label "this submit is done"
    /// must wait for rain work that went with the graphics too: told before it, the game used the memory again while the
    /// card still wrote there (a crash in the game's "PCL Event" thread, 2026-12-22).
    static inline std::atomic<u32> cull_queue{0};
    static inline std::array<std::atomic<u64>, 4> rain_programs{}; ///< where they lie in guest memory

    /// SHADGT_VR_PARTICLE_QUEUE in GT7, in the headset or on a monitor (PERF-GT7-321): '1' the card's compute queue; '2' that by
    /// turns of 16 frames, to measure it; '4' lists of their own on the graphics queue (PERF-GT7-342); '0' neither. Not set:
    /// '1' where PERF-GT7-329 turns both compute queues on, else '0'.
    static char Asked();

    AsyncCompute(const Instance& instance, Semaphore& graphics);
    /// PERF-GT7-342: the lists go to the graphics queue, between its own.
    bool SameQueue() const;
    ~AsyncCompute();

    /// Switched by tests; lists and fences in flight finish as they were begun.
    static inline std::atomic<bool> enabled{true};
    /// PERF-GT7-321: this turn's frames keep the work with the graphics.
    static inline std::atomic<bool> resting{false};

    /// PERF-GT7-852 (SHADGT_VR_DROP_WAITS=0: off): a submission leaves out a wait for work that is done.
    static bool DropsWaits();
    Semaphore& Timeline() {
        return timeline;
    }
    /// The value the list being recorded (or the next one) will signal.
    u64 OpenValue() const {
        return timeline.CurrentTick();
    }
    /// Submits the command buffer at `slot` on the thread that replays `ring`, behind graphics
    /// value `wait` (0: nothing) and the second queue's `side_wait` (0: nothing; PERF-SGT-496). Returns the value it signals.
    u64 Submit(CommandRing& ring, const vk::CommandBuffer* slot, vk::Semaphore graphics, u64 wait, vk::Semaphore side = {},
               u64 side_wait = 0);
    /// Runs `fn` once `value` is reached, in order. Returns its number, for WaitRan.
    u64 Defer(u64 value, Common::UniqueFunction<void>&& fn);
    void WaitRan(u64 number);
    /// A graphics submission waits for compute value `value` (for the log).
    void NoteGraphicsWait(u64 value) {
        graphics_waits.store(value, std::memory_order_relaxed);
    }

    /// The last submissions and both timelines, for GpuMarkers' report.
    void TellLists();

private:
    void Run(std::stop_token stop);
    void WaitFor(u64 value);
    void TellStuck(const char* who, u64 value, u64 seconds);

    struct Op {
        Common::UniqueFunction<void> fn;
        u64 value{};
    };
    const Instance& instance;
    Semaphore& graphics;
    Semaphore timeline;
    std::atomic<u64> submitted{0};      ///< the last value handed to the card
    std::atomic<u64> list_waits{0};     ///< the last graphics value a list waits for
    std::atomic<u64> graphics_waits{0}; ///< the last compute value a graphics submission waits for
    std::mutex mutex;
    std::condition_variable_any added;
    std::queue<Op> ops;
    u64 deferred = 0;
    std::atomic<u64> ran{0};
    struct Told {
        u64 value, wait, graphics_tick;
        u32 last_work;
        s64 ms;
    };
    std::array<Told, 64> told{};
    std::atomic<u32> told_count{0};
    std::jthread thread;
};

} // namespace Vulkan
