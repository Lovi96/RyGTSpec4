// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <immintrin.h>
#include <optional>

#include "common/assert.h"
#include "common/game_title.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "video_core/renderer_vulkan/second_queue.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"

namespace Vulkan {

static AsyncCompute* g_lists = nullptr;

char AsyncCompute::Asked() {
    static const char asked = [] {
        return Common::IsGt7()
                   ? QueueSwitch(std::getenv("SHADGT_VR_PARTICLE_QUEUE"), "124", g_compute_queues_by_default.load())
                   : '0';
    }();
    return asked;
}

bool AsyncCompute::DropsWaits() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_DROP_WAITS");
        return !(env && env[0] == '0');
    }();
    return on;
}

AsyncCompute::AsyncCompute(const Instance& instance_, Semaphore& graphics_)
    : instance{instance_}, graphics{graphics_}, timeline{instance_} {
    g_lists = this;
    GpuMarkers::g_tell_async = [] {
        if (g_lists) g_lists->TellLists();
    };
    thread = std::jthread([this](std::stop_token stop) { Run(stop); });
}

AsyncCompute::~AsyncCompute() {
    GpuMarkers::g_tell_async = nullptr;
    g_lists = nullptr;
}

bool AsyncCompute::SameQueue() const {
    return instance.GetAsyncComputeQueue() == instance.GetGraphicsQueue();
}

u64 AsyncCompute::Submit(CommandRing& ring, const vk::CommandBuffer* slot,
                         vk::Semaphore graphics_handle, u64 wait, vk::Semaphore side, u64 side_wait) {
    const u64 value = timeline.NextTick();
    RYVR_TIME('b', value);
    if (GpuMarkers::On()) {
        const u32 at = told_count.load(std::memory_order_relaxed);
        told[at % told.size()] = {value, wait, graphics.CurrentTick(), GpuMarkers::Newest(), GpuMarkers::NowMs()};
        told_count.store(at + 1, std::memory_order_release);
    }
    ring.RecordControl([this, slot, graphics_handle, wait, side, side_wait, value](Scheduler& scheduler) {
        RYVR_TIME('y', value);
        // PERF-GT7-852 (SHADGT_VR_DROP_WAITS=0: off): work already done is not waited for. Such a list took 0.7 to 1.3 ms at rainy
        // Suzuka, one without a wait 0.2: the driver takes another way. Its first barrier makes visible what that work wrote.
        u64 open_wait = wait;
        if (wait != 0) {
            if (!graphics.IsFree(wait)) graphics.Refresh();
            if (graphics.IsFree(wait)) {
                RYVR_TIME('e', value << 1);
                if (DropsWaits() && RytyVr::Ab::Side('d')) open_wait = 0;
            } else {
                RYVR_TIME('e', value << 1 | 1);
            }
        }
        std::array<vk::SemaphoreSubmitInfo, 2> before{};
        u32 waits = 0;
        for (const auto& [semaphore, until] : {std::pair{graphics_handle, open_wait}, std::pair{side, side_wait}}) {
            if (until != 0) {
                before[waits++] = {.semaphore = semaphore, .value = until, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
            }
        }
        const vk::SemaphoreSubmitInfo after{
            .semaphore = timeline.Handle(),
            .value = value,
            // PERF-GT7-342: a signal also waits for everything submitted to its queue before, in these
            // stages: on the graphics queue not for the eye passes.
            .stageMask = SameQueue() ? vk::PipelineStageFlagBits2::eComputeShader |
                                           vk::PipelineStageFlagBits2::eAllTransfer
                                     : vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eAllCommands},
        };
        const vk::CommandBufferSubmitInfo commands{.commandBuffer = *slot};
        const vk::SubmitInfo2 submit{
            .waitSemaphoreInfoCount = waits,
            .pWaitSemaphoreInfos = before.data(),
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &commands,
            .signalSemaphoreInfoCount = 1,
            .pSignalSemaphoreInfos = &after,
        };
        const auto result = SameQueue() ? scheduler.SubmitBeforeHeld(submit, wait)
                                        : instance.GetAsyncComputeQueue().submit2(submit);
        if (result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceFault();
        }
        ASSERT_MSG(result == vk::Result::eSuccess, "async compute submit failed: {}",
                   vk::to_string(result));
        if (wait != 0) list_waits.store(wait, std::memory_order_relaxed);
        submitted.store(value, std::memory_order_release);
        timeline.NoteSubmitted(value); // FIX-SGT-481
        RYVR_TIME('Y', value);
    });
    return value;
}

u64 AsyncCompute::Defer(u64 value, Common::UniqueFunction<void>&& fn) {
    u64 number;
    {
        std::scoped_lock lock{mutex};
        ops.push({std::move(fn), value});
        number = ++deferred;
    }
    added.notify_one();
    return number;
}

void AsyncCompute::WaitRan(u64 number) {
    using namespace std::chrono;
    steady_clock::time_point begun{};
    u64 told = 0;
    for (u32 turns = 1; ran.load(std::memory_order_acquire) < number; ++turns) {
        std::this_thread::yield();
        if (turns % 1024 == 0) {
            const auto now = steady_clock::now();
            if (begun == steady_clock::time_point{}) begun = now;
            const u64 seconds = duration_cast<std::chrono::seconds>(now - begun).count();
            if (seconds >= told + (told < 10 ? 2 : 10)) {
                told = seconds;
                TellStuck("a graphics label waits for the compute queue's label number", number, seconds);
            }
        }
    }
}

/// Both timelines, to see which one stands still and whether what is awaited was submitted at all.
void AsyncCompute::TellStuck(const char* who, u64 value, u64 seconds) {
    timeline.Refresh();
    graphics.Refresh();
    u64 labels;
    {
        std::scoped_lock lock{mutex};
        labels = deferred;
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-318: {} {} for {} s; compute: recorded {}, submitted {}, completed {}, the last "
                "graphics submission waits for {}; graphics: recorded {}, completed {}, the last compute "
                "list waits for {}; labels: {} deferred, {} signalled",
                who, value, seconds, timeline.CurrentTick() - 1, submitted.load(), timeline.KnownGpuTick(),
                graphics_waits.load(), graphics.CurrentTick() - 1, graphics.KnownGpuTick(),
                list_waits.load(), labels, ran.load());
}

void AsyncCompute::TellLists() {
    TellStuck("report, last submitted list", submitted.load(), 0);
    const u32 count = told_count.load(std::memory_order_acquire);
    for (u32 i = count > 12 ? count - 12 : 0; i < count; ++i) {
        const Told& list = told[i % told.size()];
        LOG_WARNING(Render_Vulkan,
                    "PERF-GT7-332:   compute list {}: waits for graphics {}, submitted while graphics {} was "
                    "recorded, after work #{}, {} ms ago",
                    list.value, list.wait, list.graphics_tick, list.last_work, GpuMarkers::NowMs() - list.ms);
    }
}

void AsyncCompute::WaitFor(u64 value) {
    if (timeline.IsFree(value)) {
        return;
    }
    timeline.Refresh();
    if (timeline.IsFree(value)) {
        return;
    }
    const vk::Semaphore handle = timeline.Handle();
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &handle,
        .pValues = &value,
    };
    // FIX-SGT-292; FIX-SGT-481: a list the card was not given yet has no time limit.
    bool given = submitted.load(std::memory_order_acquire) >= value;
    std::optional<DeviceWaitWatch> watched;
    const auto watch = [&] {
        watched.emplace("wait for the card's compute queue", given ? WatchedWork::Submitted : WatchedWork::NotSubmitted);
    };
    watch();
    for (u64 waits = 1; instance.GetDevice().waitSemaphores(&wait_info, 2'000'000'000) !=
                        vk::Result::eSuccess; ++waits) {
        if (!given && submitted.load(std::memory_order_acquire) >= value) {
            given = true;
            watch();
        }
        if (waits <= 5 || waits % 5 == 0) {
            TellStuck("a label waits for compute value", value, waits * 2); // asserts if the device is lost
        }
    }
    timeline.Refresh();
}

void AsyncCompute::Run(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:AsyncComputeFences");
    while (true) {
        Op op;
        {
            std::unique_lock lock{mutex};
            if (!added.wait(lock, stop, [this] { return !ops.empty(); })) {
                return;
            }
            op = std::move(ops.front());
            ops.pop();
        }
        // As Scheduler's priority thread (PERF-GT7-313): the game waits for several answers in a row.
        static const s64 spin_us = [] {
            const char* env = std::getenv("SHADGT_ANSWER_SPIN_US");
            return env && *env ? std::clamp<s64>(std::atoll(env), 0, 5000) : s64{0};
        }();
        if (spin_us > 0 && !timeline.IsFree(op.value)) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{spin_us};
            do {
                for (int i = 0; i < 16; ++i) _mm_pause();
                timeline.Refresh();
            } while (!timeline.IsFree(op.value) && !stop.stop_requested() &&
                     std::chrono::steady_clock::now() < until);
        }
        WaitFor(op.value);
        RYVR_TIME('z', op.value);
        op.fn();
        ran.fetch_add(1, std::memory_order_release);
    }
}

} // namespace Vulkan
