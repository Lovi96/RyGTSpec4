// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"

#include "common/assert.h"

namespace Vulkan {

constexpr u64 WAIT_TIMEOUT = std::numeric_limits<u64>::max();
// FIX-SGT-481: how often a wait for work not submitted yet looks whether it is now (ns).
constexpr u64 NOT_SUBMITTED_TIMEOUT = 250'000'000;

Semaphore::Semaphore(const Instance& instance_) : instance{instance_} {
    const vk::StructureChain semaphore_chain = {
        vk::SemaphoreCreateInfo{},
        vk::SemaphoreTypeCreateInfo{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        },
    };
    auto [semaphore_result, sem] =
        instance.GetDevice().createSemaphoreUnique(semaphore_chain.get());
    ASSERT_MSG(semaphore_result == vk::Result::eSuccess, "Failed to create master semaphore: {}",
               vk::to_string(semaphore_result));
    semaphore = std::move(sem);
}

Semaphore::~Semaphore() = default;

void Semaphore::Refresh() {
    u64 this_tick{};
    u64 counter{};
    do {
        this_tick = gpu_tick.load(std::memory_order_acquire);
        auto [counter_result, cntr] = instance.GetDevice().getSemaphoreCounterValue(*semaphore);
        if (counter_result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceFault(); // DIAG-206
        }
        ASSERT_MSG(counter_result == vk::Result::eSuccess,
                   "Failed to get master semaphore value: {}", vk::to_string(counter_result));
        counter = cntr;
        // PERF-SGT-496: this queue's own part, then what counts with the lists of the second queue that hang on it (asked
        // after this queue's counter: a list is attached before its tick is submitted).
        u64 own = own_tick.load(std::memory_order_relaxed);
        while (own < counter && !own_tick.compare_exchange_weak(own, counter, std::memory_order_release,
                                                                std::memory_order_relaxed)) {
        }
        if (side_work.Any()) {
            side->Refresh();
            counter = side_work.Reached(counter, side->KnownGpuTick());
        }
        if (counter <= this_tick) { // PERF-GT7-715: known already; writing it again took the line from all readers
            return;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
}

void Semaphore::Wait(u64 tick) {
    // No need to wait if the GPU is ahead of the tick
    if (IsFree(tick)) {
        return;
    }
    WaitOwn(tick);
    if (side && !IsFree(tick)) { // PERF-SGT-496: the second queue's part of it
        if (const u64 value = side_work.Needs(tick); value != 0) {
            side->Wait(value);
        }
        Refresh();
    }
}

void Semaphore::WaitOwn(u64 tick) {
    if (IsOwnDone(tick)) {
        return;
    }
    // Update the GPU tick and try again
    Refresh();
    if (IsOwnDone(tick)) {
        return;
    }

    // If none of the above is hit, fallback to a regular wait
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &semaphore.get(),
        .pValues = &tick,
    };

    // FIX-SGT-481: while no thread has submitted the work (the recorder builds or waits for
    // pipelines), the wait says nothing about the GPU: the present watchdog must not take it for
    // lost work. Its time limit starts with the second watch, once the work is submitted.
    vk::Result result = vk::Result::eTimeout;
    if (!IsSubmitted(tick)) {
        const DeviceWaitWatch watched{"wait for GPU work not submitted yet",
                                      WatchedWork::NotSubmitted};
        do {
            result = instance.GetDevice().waitSemaphores(&wait_info, NOT_SUBMITTED_TIMEOUT);
        } while (result != vk::Result::eSuccess && !IsSubmitted(tick));
    }
    if (result != vk::Result::eSuccess) {
        const DeviceWaitWatch watched{"wait for GPU work", WatchedWork::Submitted}; // FIX-SGT-292
        while (instance.GetDevice().waitSemaphores(&wait_info, WAIT_TIMEOUT) !=
               vk::Result::eSuccess) {
        }
    }
    Refresh();
}

} // namespace Vulkan
