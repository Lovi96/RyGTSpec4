// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "common/vr_switch.h"

namespace Vulkan {

/// PERF-GT7-329: whether the switches of both compute queues (SHADGT_ASYNC_COMPUTE, SHADGT_VR_PARTICLE_QUEUE) count as 1 where
/// they are not set. Vulkan::Instance says so as it picks the card's queues, before either is asked for.
inline std::atomic<bool> g_compute_queues_by_default{false};

/// A switch of one character: '1' or '0' by default where it has no value, '0' where its value is none of `known`.
constexpr char QueueSwitch(const char* value, std::string_view known, bool by_default) {
    if (!value || !*value) return by_default ? '1' : '0';
    return value[1] == '\0' && known.find(*value) != known.npos ? *value : '0';
}

/// PERF-SGT-496 (SHADGT_ASYNC_COMPUTE): jobs of the game's compute queues on the card's compute-only queue, beside the
/// draws instead of between them. 0: off; 1: on; 2: in turns of 16 frames, with a line comparing them every 10 s.
/// It needs bindless, which is off in a headset unless asked for (vr_switch.h): off there too then, with all that goes by it
/// (the card's queues, the buffers' sharing, OcclusionMode).
inline int SecondQueueMode() {
    static const int mode = [] {
        if (Common::VrAsked()) {
            const char* const bindless = std::getenv("SHADGT_BINDLESS");
            if (!(bindless && bindless[0] == '1')) return 0;
        }
        return QueueSwitch(std::getenv("SHADGT_ASYNC_COMPUTE"), "012", g_compute_queues_by_default.load()) - '0';
    }();
    return mode;
}

/// PERF-SGT-496: how long the card works for a queue: its submissions' times put together, without what two of them share (the
/// card takes up the next one before the last has left it) and without the gaps between them.
class CardBusy {
public:
    /// The next submission: what it adds.
    u64 Add(u64 begin, u64 end) {
        const u64 from = std::max(begin, last);
        last = std::max(last, end);
        return end > from ? end - from : 0;
    }

private:
    u64 last = 0;
};

/// PERF-SGT-496: the ticks of the main queue's timeline that a list on the second queue hangs on. What a tick's work used is
/// freed once the tick is reached, and the second queue's lists use the same memory: such a tick counts as reached only when
/// its list is done too. Any thread.
class SideWork {
public:
    /// The list that signals `value` hangs on `tick`: before that tick's work is submitted. Both only ever go up.
    void Attach(u64 tick, u64 value) {
        std::scoped_lock lock{mutex};
        pending.push_back({tick, value});
        any.store(true, std::memory_order_release);
    }

    bool Any() const noexcept {
        return any.load(std::memory_order_acquire);
    }

    /// The tick that counts as reached, with the main queue at `main` (read first) and the second one at `side`.
    u64 Reached(u64 main, u64 side) {
        std::scoped_lock lock{mutex};
        while (!pending.empty() && pending.front().value <= side) {
            pending.pop_front();
        }
        if (pending.empty()) {
            any.store(false, std::memory_order_release);
            return main;
        }
        return std::min(main, pending.front().tick - 1);
    }

    /// What the second queue has to signal before `tick` counts as reached (0: nothing).
    u64 Needs(u64 tick) {
        std::scoped_lock lock{mutex};
        u64 value = 0;
        for (const auto& at : pending) {
            if (at.tick > tick) {
                break;
            }
            value = at.value;
        }
        return value;
    }

private:
    struct At {
        u64 tick, value;
    };
    std::mutex mutex;
    std::deque<At> pending;
    std::atomic<bool> any{false};
};

/// PERF-SGT-496: the guest memory that lists of the second queue write, by list, until a list is known to be done. A few dozen
/// ranges: the block's jobs write the same ones again and again. With the renderer's mutex held.
class SideWrites {
public:
    bool Empty() const noexcept {
        return ranges.empty();
    }

    void Note(u64 begin, u64 end, u64 value) {
        for (auto& at : ranges) {
            if (at.begin == begin && at.end == end) {
                at.value = value;
                return;
            }
        }
        ranges.push_back({begin, end, value});
    }

    /// The last list before `before` that writes in [begin, end) (0: none).
    u64 Over(u64 begin, u64 end, u64 before = ~u64{0}) const {
        u64 value = 0;
        for (const auto& at : ranges) {
            if (at.begin < end && begin < at.end && at.value < before) {
                value = std::max(value, at.value);
            }
        }
        return value;
    }

    /// The lists up to this one are done.
    void Forget(u64 done) {
        std::erase_if(ranges, [done](const auto& at) { return at.value <= done; });
    }

private:
    struct At {
        u64 begin, end, value;
    };
    std::vector<At> ranges;
};

} // namespace Vulkan
