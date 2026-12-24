// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/// FEAT-SGT-082 (SHADGT_BINDLESS=1): the native renderer's one descriptor heap. Set 0 of every
/// bindless pipeline: binding 0 sampled images, 1 storage images, 2 samplers, each a large array
/// (update after bind, partially bound). A picture view or a sampler gets a slot the first time
/// a draw binds it and keeps it until the view or sampler is destroyed; draws pass slots in their
/// stage tables, so nothing is written or bound per draw. Slot 0 of each array is null.
class BindlessHeap {
public:
    static constexpr u32 SampledSlots = 65536;
    static constexpr u32 StorageSlots = 16384;
    static constexpr u32 SamplerSlots = 8192;
    static constexpr u32 BufferSlots = 32768;
    static constexpr u32 WindowSlots = 4096;
    static constexpr u32 Kinds = 5;
    /// Binding 4: uniform buffers, each a 64 KB window of an upload chunk holding stage tables
    /// (read through the constant cache). A window slot lives for one list: it is written when
    /// a list's first table lands in the window and freed once the GPU ran that list.
    static constexpr u64 WindowBytes = 64 * 1024;
    static constexpr u64 WindowStride = WindowBytes / 2; ///< a table up to this size fits
    /// Binding 3: storage buffers, a whole VkBuffer a slot (the draw's offset and size are in
    /// its stage table), read through the descriptor path with robustness2 bounds.
    enum Kind : u32 { Sampled = 0, Storage = 1, Sampler = 2, Buffer = 3, Window = 4 };

    /// The device's heap, made at the first call (null when bindless mode is off).
    static BindlessHeap* Get(vk::Device device);

    /// What the GPU lacks for the heap and the shaders that read it; null when nothing (PERF-GTS-533).
    static const char* Lacks(const vk::PhysicalDeviceFeatures& features,
                             const vk::PhysicalDeviceVulkan12Features& vk12,
                             const vk::PhysicalDeviceLimits& limits,
                             const vk::PhysicalDeviceVulkan12Properties& most) {
        if (!features.shaderInt64 || !vk12.bufferDeviceAddress) {
            return "buffers read by a 64-bit address";
        }
        if (!features.shaderUniformBufferArrayDynamicIndexing ||
            !features.shaderSampledImageArrayDynamicIndexing ||
            !features.shaderStorageBufferArrayDynamicIndexing ||
            !features.shaderStorageImageArrayDynamicIndexing) {
            return "descriptor arrays indexed by a value";
        }
        if (!vk12.runtimeDescriptorArray || !vk12.descriptorBindingPartiallyBound ||
            !vk12.descriptorBindingUpdateUnusedWhilePending) {
            return "descriptor arrays filled while in use";
        }
        if (!vk12.descriptorBindingUniformBufferUpdateAfterBind) {
            return "uniform buffers written after their set is bound";
        }
        if (!vk12.descriptorBindingSampledImageUpdateAfterBind ||
            !vk12.descriptorBindingStorageImageUpdateAfterBind ||
            !vk12.descriptorBindingStorageBufferUpdateAfterBind) {
            return "pictures and buffers written after their set is bound";
        }
        if (most.maxPerStageDescriptorUpdateAfterBindSampledImages < SampledSlots ||
            most.maxDescriptorSetUpdateAfterBindSampledImages < SampledSlots ||
            most.maxPerStageDescriptorUpdateAfterBindStorageImages < StorageSlots ||
            most.maxDescriptorSetUpdateAfterBindStorageImages < StorageSlots) {
            return "room for the pictures";
        }
        if (most.maxPerStageDescriptorUpdateAfterBindSamplers < SamplerSlots ||
            most.maxDescriptorSetUpdateAfterBindSamplers < SamplerSlots) {
            return "room for the samplers";
        }
        if (most.maxPerStageDescriptorUpdateAfterBindStorageBuffers < BufferSlots ||
            most.maxDescriptorSetUpdateAfterBindStorageBuffers < BufferSlots ||
            most.maxPerStageDescriptorUpdateAfterBindUniformBuffers < WindowSlots ||
            most.maxDescriptorSetUpdateAfterBindUniformBuffers < WindowSlots ||
            limits.maxUniformBufferRange < WindowBytes) {
            return "room for the buffers";
        }
        constexpr u32 Resources = SampledSlots + StorageSlots + BufferSlots + WindowSlots;
        if (most.maxPerStageUpdateAfterBindResources < Resources ||
            most.maxUpdateAfterBindDescriptorsInAllPools < Resources + SamplerSlots) {
            return "room for the whole heap";
        }
        return nullptr;
    }

    explicit BindlessHeap(vk::Device device);
    ~BindlessHeap();
    BindlessHeap(const BindlessHeap&) = delete;
    BindlessHeap& operator=(const BindlessHeap&) = delete;

    vk::DescriptorSetLayout Layout() const {
        return layout;
    }
    vk::DescriptorSet Set() const {
        return set;
    }
    /// The layout every bindless graphics (compute) pipeline is used with: the heap and the
    /// push block. Each pipeline's own layout is made the same way, so they are compatible and
    /// the heap stays bound across pipelines.
    vk::PipelineLayout GraphicsLayout() const {
        return graphics_layout;
    }
    vk::PipelineLayout ComputeLayout() const {
        return compute_layout;
    }
    bool Valid() const {
        return set && graphics_layout && compute_layout;
    }

    /// The slots of a draw's views, samplers and buffers (a null handle: slot 0), any recorder thread.
    /// Handles destroyed since the last call (Native::DeadHandles) are dropped first. A thread's
    /// own cache answers without the lock while nothing was dropped (FEAT-SGT-086: for each handle
    /// that still owns its slot). True when handles died. from_map: never from that cache.
    bool Slots(std::span<const u64> handles, std::span<const u8> kinds, std::span<u32> slots,
               u64 current_tick, const std::function<bool(u64)>& tick_done, bool from_map = false);

    /// FEAT-SGT-086: whether a slot this thread was given for `handle` earlier is still its slot
    /// (no lock). Ask after Settle: a handle destroyed since then still owns its slot, and
    /// SlotsHold of that sequence says no.
    bool Owns(u32 kind, u32 slot, u64 handle) const {
        return owners[kind][slot].load(std::memory_order_acquire) == handle;
    }

    /// FEAT-SGT-085: the calling thread's own answer for one handle, without the lock (false:
    /// not held; ask Slots).
    bool Cached(u64 handle, u32 kind, u32& slot) const;
    /// FEAT-SGT-085: destroyed handles are dropped now if any wait; the drop sequence (even).
    /// Slots looked up from here on hold while SlotsHold(it) says so.
    u64 Settle(u64 current_tick, bool& died);

    /// A window slot over buffer [offset, offset + range), freed once retire_tick is done
    /// (0: the heap is full).
    u32 TableWindow(vk::Buffer buffer, u64 offset, u64 range, u64 retire_tick,
                    const std::function<bool(u64)>& tick_done);

    /// FEAT-SGT-083: a window slot over buffer [offset, offset + range) that is never freed (the
    /// retained draws' table pages, which live as long as the renderer). 0: the heap is full.
    u32 KeptWindow(vk::Buffer buffer, u64 offset, u64 range);
    /// FEAT-SGT-083: moves on whenever handles are dropped (odd while they are): a table whose
    /// slots were looked up at one even value still holds while it stays.
    u64 DropSequence() const {
        return drop_sequence.load(std::memory_order_acquire);
    }
    /// Whether slots looked up at drop sequence `sequence` still hold: no handle dropped since
    /// and none destroyed waiting to be.
    bool SlotsHold(u64 sequence) const;

    struct Stats {
        u64 written = 0, dropped = 0, full = 0;
        u32 used[Kinds]{};
    };
    Stats TakeStats();

private:
    u32 Allocate(Kind kind, u64 current_tick, const std::function<bool(u64)>& tick_done);
    u32 Drop(std::span<const u64> dead, u64 current_tick); ///< the slots dropped
    bool DropWaiting(u64 current_tick); ///< (mutex held) true when handles had died

    vk::Device device;
    vk::DescriptorSetLayout layout{};
    vk::DescriptorPool pool{};
    vk::DescriptorSet set{};
    vk::PipelineLayout graphics_layout{};
    vk::PipelineLayout compute_layout{};
    /// Odd while handles are dropped; a thread's cache holds answers of one even value.
    std::atomic<u64> drop_sequence{0};
    vk::Sampler default_sampler{}; ///< sampler slot 0

    std::mutex mutex;
    /// (handle << 2 | kind) -> slot
    std::unordered_map<u64, u32> slots;
    /// FEAT-SGT-086: slot -> the handle whose descriptor it holds, 0 from the moment that handle is
    /// dropped (written with the mutex held). 8 bytes a slot in use; slots are given out in order.
    std::array<std::unique_ptr<std::atomic<u64>[]>, Window> owners;
    std::array<u32, Kinds> next{1, 1, 1, 1, 1};
    std::array<std::vector<u32>, Kinds> free;
    /// Slots of destroyed handles, free once the GPU ran the list open when they were dropped.
    std::array<std::deque<std::pair<u64, u32>>, Kinds> retiring;
    Stats stats{};
};

} // namespace Vulkan
