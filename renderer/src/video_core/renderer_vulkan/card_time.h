// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>

#include "common/assert.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/second_queue.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/// PERF-SGT-496 (only where ways take turns: SHADGT_ASYNC_COMPUTE=2, SHADGT_PIECES_TURNS=1): how long the card works for the main
/// queue in a frame, for each way.
/// At the game's 60 fps limit the frames' times say nothing. Each submission goes between two command buffers of one timestamp
/// each, recorded once.
class CardTime {
public:
    static constexpr u32 Slots = 512; ///< submissions between the command thread and the end of the card's work
    static constexpr u32 NotCounted = 0xFF;

    /// The frame a submission belongs to, and its arm.
    struct Mark {
        u64 frame = 0;
        u32 arm = NotCounted;
    };
    struct Sum {
        std::atomic<u64> ns{0};
        std::atomic<u64> frames{0};
    };

    CardTime(vk::Device device_, u32 family, double ns_a_tick_) : device{device_}, ns_a_tick{ns_a_tick_} {
        auto [pool_result, new_pool] =
            device.createQueryPoolUnique({.queryType = vk::QueryType::eTimestamp, .queryCount = Slots * 2});
        auto [commands_result, new_commands] = device.createCommandPoolUnique({.queueFamilyIndex = family});
        ASSERT_MSG(pool_result == vk::Result::eSuccess && commands_result == vk::Result::eSuccess,
                   "PERF-SGT-496: no pools for the card's timestamps");
        queries = std::move(new_pool);
        commands = std::move(new_commands);
        const auto [result, buffers] = device.allocateCommandBuffers({
            .commandPool = *commands,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = Slots * 2,
        });
        ASSERT_MSG(result == vk::Result::eSuccess, "PERF-SGT-496: no command buffers for the card's timestamps");
        for (u32 i = 0; i < Slots; ++i) {
            auto& slot = slots[i];
            slot.before = buffers[i * 2];
            slot.after = buffers[i * 2 + 1];
            bool ok = slot.before.begin(vk::CommandBufferBeginInfo{}) == vk::Result::eSuccess;
            slot.before.resetQueryPool(*queries, i * 2, 2);
            slot.before.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *queries, i * 2);
            ok &= slot.before.end() == vk::Result::eSuccess;
            ok &= slot.after.begin(vk::CommandBufferBeginInfo{}) == vk::Result::eSuccess;
            slot.after.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *queries, i * 2 + 1);
            ok &= slot.after.end() == vk::Result::eSuccess;
            ASSERT_MSG(ok, "PERF-SGT-496: the card's timestamps cannot be recorded");
        }
    }

    /// The command thread: the submission `tick` is about to go. `done(tick)`: whether the card is through with one.
    void Wrap(auto& buffers, u64 tick, Mark mark, auto&& done) {
        for (; read != next && done(slots[read % Slots].tick); ++read) {
            Read(read % Slots);
        }
        if (next - read == Slots) {
            return; // (512 submissions on their way: this one goes unmeasured)
        }
        auto& slot = slots[next++ % Slots];
        slot.tick = tick;
        slot.mark = mark;
        buffers.insert(buffers.begin(), slot.before);
        buffers.push_back(slot.after);
    }

    /// Any thread: ms of the card's work a frame in this arm since the last time.
    double Take(u32 arm) {
        const u64 frames = sums[arm].frames.exchange(0, std::memory_order_relaxed);
        const u64 ns = sums[arm].ns.exchange(0, std::memory_order_relaxed);
        return frames != 0 ? double(ns) / 1e6 / double(frames) : 0.0;
    }

private:
    struct Slot {
        vk::CommandBuffer before, after;
        u64 tick = 0;
        Mark mark;
    };

    void Read(u32 at) {
        std::array<u64, 2> ticks{};
        const vk::Result result = device.getQueryPoolResults(*queries, at * 2, 2, sizeof(ticks), ticks.data(), sizeof(u64),
                                                             vk::QueryResultFlagBits::e64);
        if (result != vk::Result::eSuccess) {
            return;
        }
        const u64 added = busy.Add(ticks[0], ticks[1]); // (those not counted as well: the next one begins where they end)
        const Mark mark = slots[at].mark;
        if (mark.arm >= sums.size()) {
            return;
        }
        sums[mark.arm].ns.fetch_add(u64(double(added) * ns_a_tick), std::memory_order_relaxed);
        if (std::exchange(last_frame, mark.frame) != mark.frame) {
            sums[mark.arm].frames.fetch_add(1, std::memory_order_relaxed);
        }
    }

    vk::Device device;
    double ns_a_tick;
    vk::UniqueQueryPool queries;
    vk::UniqueCommandPool commands;
    std::array<Slot, Slots> slots;
    u64 next = 0, read = 0; ///< the command thread
    CardBusy busy;
    u64 last_frame = ~u64{0};
    std::array<Sum, 8> sums; ///< as many arms as AmdGpu::FrameTurns has
};

} // namespace Vulkan