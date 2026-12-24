// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <functional>

#include <mutex>

#include "common/assert.h"
#include "common/bindless_switch.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include "ryty_gpu/native/image_registry.h" // FEAT-SGT-086: KeepSlotsOn, the counts
#include "common/logging/log.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"

namespace Vulkan {

namespace {
constexpr std::array<u32, BindlessHeap::Kinds> Capacity{
    BindlessHeap::SampledSlots, BindlessHeap::StorageSlots, BindlessHeap::SamplerSlots,
    BindlessHeap::BufferSlots, BindlessHeap::WindowSlots};
constexpr std::array<vk::DescriptorType, BindlessHeap::Kinds> Types{
    vk::DescriptorType::eSampledImage, vk::DescriptorType::eStorageImage,
    vk::DescriptorType::eSampler, vk::DescriptorType::eStorageBuffer,
    vk::DescriptorType::eUniformBuffer};
} // namespace

BindlessHeap::BindlessHeap(vk::Device device_) : device{device_} {
    for (u32 kind = 0; kind < u32(Window); ++kind) {
        owners[kind] = std::make_unique<std::atomic<u64>[]>(Capacity[kind]);
    }
    std::array<vk::DescriptorSetLayoutBinding, Kinds> bindings{};
    std::array<vk::DescriptorBindingFlags, Kinds> flags{};
    for (u32 i = 0; i < Kinds; ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = Types[i],
                       .descriptorCount = Capacity[i],
                       .stageFlags = vk::ShaderStageFlagBits::eAll};
        flags[i] = vk::DescriptorBindingFlagBits::eUpdateAfterBind |
                   vk::DescriptorBindingFlagBits::ePartiallyBound |
                   vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending;
    }
    const vk::DescriptorSetLayoutBindingFlagsCreateInfo flags_ci{
        .bindingCount = u32(flags.size()), .pBindingFlags = flags.data()};
    const vk::DescriptorSetLayoutCreateInfo layout_ci{
        .pNext = &flags_ci,
        .flags = vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data()};
    if (auto [result, made] = device.createDescriptorSetLayout(layout_ci);
        result == vk::Result::eSuccess) {
        layout = made;
    } else {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: the heap's set layout failed: {}",
                  vk::to_string(result));
        return;
    }
    std::array<vk::DescriptorPoolSize, Kinds> sizes{};
    for (u32 i = 0; i < Kinds; ++i) {
        sizes[i] = {.type = Types[i], .descriptorCount = Capacity[i]};
    }
    const vk::DescriptorPoolCreateInfo pool_ci{
        .flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind,
        .maxSets = 1,
        .poolSizeCount = u32(sizes.size()),
        .pPoolSizes = sizes.data()};
    if (auto [result, made] = device.createDescriptorPool(pool_ci); result == vk::Result::eSuccess) {
        pool = made;
    } else {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: the heap's pool failed: {}", vk::to_string(result));
        return;
    }
    const vk::DescriptorSetAllocateInfo set_ai{
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
    if (auto [result, made] = device.allocateDescriptorSets(set_ai);
        result == vk::Result::eSuccess && !made.empty()) {
        set = made[0];
    } else {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: the heap's set failed: {}", vk::to_string(result));
        return;
    }
    // The push ranges of the pipelines' own layouts (vk_graphics_pipeline, vk_compute_pipeline).
    const auto make_layout = [&](vk::ShaderStageFlags stages, vk::PipelineLayout& out) {
        const vk::PushConstantRange push_range{
            .stageFlags = stages, .offset = 0, .size = sizeof(Shader::PushData)};
        const vk::PipelineLayoutCreateInfo pipeline_layout_ci{.setLayoutCount = 1,
                                                              .pSetLayouts = &layout,
                                                              .pushConstantRangeCount = 1,
                                                              .pPushConstantRanges = &push_range};
        if (auto [result, made] = device.createPipelineLayout(pipeline_layout_ci);
            result == vk::Result::eSuccess) {
            out = made;
            return true;
        }
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-082: a bindless pipeline layout failed");
        return false;
    };
    if (!make_layout(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
                         vk::ShaderStageFlagBits::eTessellationEvaluation |
                         vk::ShaderStageFlagBits::eGeometry | vk::ShaderStageFlagBits::eFragment,
                     graphics_layout) ||
        !make_layout(vk::ShaderStageFlagBits::eCompute, compute_layout)) {
        return;
    }
    // Slot 0 of each array: a null descriptor (robustness2 nullDescriptor), for unbound handles.
    const vk::DescriptorImageInfo null_image{.imageView = {}, .imageLayout = vk::ImageLayout::eGeneral};
    if (auto [result, made] = device.createSampler(vk::SamplerCreateInfo{}); result == vk::Result::eSuccess) {
        default_sampler = made;
    }
    const vk::DescriptorImageInfo null_sampler{.sampler = default_sampler};
    const vk::DescriptorBufferInfo null_buffer{.buffer = {}, .offset = 0, .range = VK_WHOLE_SIZE};
    std::array<vk::WriteDescriptorSet, Kinds> writes{};
    for (u32 i = 0; i < 2; ++i) {
        writes[i] = {.dstSet = set,
                     .dstBinding = i,
                     .dstArrayElement = 0,
                     .descriptorCount = 1,
                     .descriptorType = Types[i],
                     .pImageInfo = &null_image};
    }
    writes[2] = {.dstSet = set,
                 .dstBinding = 2,
                 .dstArrayElement = 0,
                 .descriptorCount = 1,
                 .descriptorType = Types[2],
                 .pImageInfo = &null_sampler};
    // Buffer slot 0 is null: reads see zeros, writes are dropped (robustness2).
    writes[3] = {.dstSet = set,
                 .dstBinding = 3,
                 .dstArrayElement = 0,
                 .descriptorCount = 1,
                 .descriptorType = Types[3],
                 .pBufferInfo = &null_buffer};
    device.updateDescriptorSets(2u, writes.data(), 0, nullptr);
    if (default_sampler) {
        device.updateDescriptorSets(1u, &writes[2], 0, nullptr);
    }
    device.updateDescriptorSets(1u, &writes[3], 0, nullptr);
    writes[4] = writes[3];
    writes[4].dstBinding = 4;
    writes[4].descriptorType = Types[4];
    device.updateDescriptorSets(1u, &writes[4], 0, nullptr);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-082: bindless heap made ({} pictures, {} storage pictures, {} samplers, "
                "{} buffers, {} table windows)",
                SampledSlots, StorageSlots, SamplerSlots, BufferSlots, WindowSlots);
}

BindlessHeap* BindlessHeap::Get(vk::Device device) {
    if (!Common::BindlessOn()) {
        return nullptr;
    }
    static std::once_flag once;
    static BindlessHeap* heap = nullptr; // lives as long as the device (the process)
    std::call_once(once, [&] {
        heap = new BindlessHeap(device);
        Native::DeadHandles::enabled.store(true, std::memory_order_release);
    });
    return heap;
}

vk::PipelineLayout BindlessHeap::GraphicsLayout(const vk::PipelineLayoutCreateInfo& info) {
    // FIX-SGT-494: set 0 is compatible only if both layouts agree on INDEPENDENT_SETS.
    // Mixing them made the RX 6600 XT read zeros from the stage tables. Only create this
    // variant when a pipeline requests it, so devices without GPL keep the plain layout.
    if (!(info.flags & vk::PipelineLayoutCreateFlagBits::eIndependentSetsEXT)) {
        return graphics_layout;
    }
    std::call_once(independent_once, [&] {
        auto [result, made] = device.createPipelineLayoutUnique(info);
        ASSERT_MSG(result == vk::Result::eSuccess, "Failed to create bindless graphics layout: {}",
                   vk::to_string(result));
        independent_graphics_layout = std::move(made);
    });
    return *independent_graphics_layout;
}

BindlessHeap::~BindlessHeap() {
    if (graphics_layout) device.destroyPipelineLayout(graphics_layout);
    if (compute_layout) device.destroyPipelineLayout(compute_layout);
    if (default_sampler) device.destroySampler(default_sampler);
    if (pool) device.destroyDescriptorPool(pool);
    if (layout) device.destroyDescriptorSetLayout(layout);
}

u32 BindlessHeap::Drop(std::span<const u64> dead, u64 current_tick) {
    u32 dropped = 0;
    for (const u64 handle : dead) {
        for (u32 kind = 0; kind < u32(Window); ++kind) {
            const auto it = slots.find(handle << 2 | kind);
            if (it == slots.end()) {
                continue;
            }
            // The open list may still read the slot: free once the GPU ran it.
            retiring[kind].emplace_back(current_tick, it->second);
            owners[kind][it->second].store(0, std::memory_order_release); // FEAT-SGT-086
            slots.erase(it);
            ++stats.dropped;
            ++dropped;
        }
    }
    return dropped;
}

u32 BindlessHeap::Allocate(Kind kind, u64 current_tick, const std::function<bool(u64)>& tick_done) {
    auto& queue = retiring[kind];
    while (!queue.empty() && queue.front().first < current_tick && tick_done(queue.front().first)) {
        free[kind].push_back(queue.front().second);
        queue.pop_front();
    }
    if (!free[kind].empty()) {
        const u32 slot = free[kind].back();
        free[kind].pop_back();
        return slot;
    }
    if (next[kind] < Capacity[kind]) {
        return next[kind]++;
    }
    return 0;
}

namespace {
/// A recorder thread's answers: (handle << 2 | kind) -> slot, of one drop sequence.
struct SlotCache {
    static constexpr u32 Size = 2048;
    std::array<std::pair<u64, u32>, Size> entries{};
    u64 sequence = ~0ull;
    static u32 Index(u64 key) {
        return u32((key >> 4) ^ (key >> 15) ^ (key >> 27)) & (Size - 1);
    }
};
thread_local SlotCache t_slots;
} // namespace

bool BindlessHeap::DropWaiting(u64 current_tick) {
    static thread_local std::vector<u64> dead;
    bool died = false;
    if (Native::DeadHandles::pending.load(std::memory_order_acquire)) {
        drop_sequence.fetch_add(1, std::memory_order_acq_rel); // odd: dropping
        if (Native::DeadHandles::Take(dead)) {
            died = true;
            const u32 dropped = Drop(dead, current_tick);
            Native::MemoCountNow(Native::MemoDrops);
            Native::MemoCountNow(Native::MemoDropHandles, dead.size());
            Native::MemoCountNow(Native::MemoDropSlots, dropped);
        }
        drop_sequence.fetch_add(1, std::memory_order_acq_rel);
    }
    return died;
}

u64 BindlessHeap::Settle(u64 current_tick, bool& died) {
    died = false;
    if (const u64 sequence = drop_sequence.load(std::memory_order_acquire);
        !(sequence & 1) && !Native::DeadHandles::pending.load(std::memory_order_acquire)) {
        return sequence;
    }
    std::scoped_lock lock{mutex};
    died = DropWaiting(current_tick);
    return drop_sequence.load(std::memory_order_acquire);
}

bool BindlessHeap::Cached(u64 handle, u32 kind, u32& slot) const {
    const SlotCache& cache = t_slots;
    if (Native::DeadHandles::pending.load(std::memory_order_acquire)) {
        return false;
    }
    const u64 sequence = drop_sequence.load(std::memory_order_acquire);
    const bool keep = Native::KeepSlotsOn(); // FEAT-SGT-086
    if (keep ? (sequence & 1) != 0 : cache.sequence != sequence) {
        return false; // (a cache's sequence is never odd)
    }
    const u64 key = handle << 2 | kind;
    const auto& entry = cache.entries[SlotCache::Index(key)];
    slot = entry.second;
    return entry.first == key && (!keep || Owns(kind, slot, handle));
}

bool BindlessHeap::Slots(std::span<const u64> handles, std::span<const u8> kinds,
                         std::span<u32> out, u64 current_tick,
                         const std::function<bool(u64)>& tick_done, bool from_map) {
    SlotCache& cache = t_slots;
    // FEAT-SGT-086: an answer stands while its handle owns the slot; the cache is not emptied (its
    // sequence then stays behind, so it is once this is turned off).
    const bool keep = Native::KeepSlotsOn();
    // Without the lock: nothing died since this thread's answers and nothing is being dropped.
    if (!from_map && !Native::DeadHandles::pending.load(std::memory_order_acquire)) {
        const u64 sequence = drop_sequence.load(std::memory_order_acquire);
        if (!(sequence & 1)) {
            if (!keep && cache.sequence != sequence) {
                cache.entries.fill({});
                cache.sequence = sequence;
            }
            bool all = true;
            for (size_t i = 0; i < handles.size(); ++i) {
                if (handles[i] == 0) {
                    out[i] = 0;
                    continue;
                }
                const u64 key = handles[i] << 2 | kinds[i];
                const auto& entry = cache.entries[SlotCache::Index(key)];
                if (entry.first != key || (keep && !Owns(kinds[i], entry.second, handles[i]))) {
                    all = false;
                    break;
                }
                out[i] = entry.second;
            }
            if (all && drop_sequence.load(std::memory_order_acquire) == sequence) {
                return false;
            }
        }
    }
    std::scoped_lock lock{mutex};
    const bool died = DropWaiting(current_tick);
    if (const u64 sequence = drop_sequence.load(std::memory_order_acquire);
        !keep && cache.sequence != sequence) {
        cache.entries.fill({});
        cache.sequence = sequence;
    }
    static thread_local std::vector<vk::DescriptorImageInfo> infos;
    static thread_local std::vector<vk::DescriptorBufferInfo> buffer_infos;
    static thread_local std::vector<vk::WriteDescriptorSet> writes;
    struct Given {
        u64 handle;
        u32 kind, slot;
    };
    static thread_local std::vector<Given> given; // FEAT-SGT-086: the slots given out here
    given.clear();
    infos.clear();
    buffer_infos.clear();
    writes.clear();
    infos.reserve(handles.size());
    buffer_infos.reserve(handles.size());
    for (size_t i = 0; i < handles.size(); ++i) {
        const u64 handle = handles[i];
        const Kind kind = Kind(kinds[i]);
        if (handle == 0) {
            out[i] = 0;
            continue;
        }
        const u64 key = handle << 2 | kind;
        const auto [it, made] = slots.try_emplace(key, 0u);
        if (made) {
            const u32 slot = Allocate(kind, current_tick, tick_done);
            if (slot == 0) {
                slots.erase(it);
                ++stats.full;
                out[i] = 0;
                continue;
            }
            it->second = slot;
            given.push_back({handle, u32(kind), slot});
            if (kind == Buffer) {
                // The whole buffer: draws index it from their table's offset.
                const vk::DescriptorBufferInfo& info = buffer_infos.emplace_back(
                    vk::Buffer{reinterpret_cast<VkBuffer>(handle)}, 0, VK_WHOLE_SIZE);
                writes.push_back({.dstSet = set,
                                  .dstBinding = u32(kind),
                                  .dstArrayElement = slot,
                                  .descriptorCount = 1,
                                  .descriptorType = Types[kind],
                                  .pBufferInfo = &info});
                ++stats.written;
                out[i] = slot;
                cache.entries[SlotCache::Index(key)] = {key, slot};
                continue;
            }
            vk::DescriptorImageInfo& info = infos.emplace_back();
            if (kind == Sampler) {
                info.sampler = vk::Sampler{reinterpret_cast<VkSampler>(handle)};
            } else {
                info.imageView = vk::ImageView{reinterpret_cast<VkImageView>(handle)};
                info.imageLayout = vk::ImageLayout::eGeneral;
            }
            writes.push_back({.dstSet = set,
                              .dstBinding = u32(kind),
                              .dstArrayElement = slot,
                              .descriptorCount = 1,
                              .descriptorType = Types[kind],
                              .pImageInfo = &info});
            ++stats.written;
        }
        out[i] = it->second;
        cache.entries[SlotCache::Index(key)] = {key, it->second};
    }
    if (!writes.empty()) {
        // infos and buffer_infos are reserved to the handle count: the pointers above stay valid.
        device.updateDescriptorSets(writes, {});
    }
    // FEAT-SGT-086: owned from here on, its descriptor written (another thread may still hold the
    // slot from an earlier object with the same handle value).
    for (const Given& made : given) {
        owners[made.kind][made.slot].store(made.handle, std::memory_order_release);
    }
    return died;
}

u32 BindlessHeap::TableWindow(vk::Buffer buffer, u64 offset, u64 range, u64 retire_tick,
                              const std::function<bool(u64)>& tick_done) {
    std::scoped_lock lock{mutex};
    const u32 slot = Allocate(Window, retire_tick, tick_done);
    if (slot == 0) {
        ++stats.full;
        return 0;
    }
    // Free again once the list that reads it ran (the list open now, at retire_tick).
    retiring[Window].emplace_back(retire_tick, slot);
    const vk::DescriptorBufferInfo info{buffer, offset, range};
    const vk::WriteDescriptorSet write{.dstSet = set,
                                       .dstBinding = u32(Window),
                                       .dstArrayElement = slot,
                                       .descriptorCount = 1,
                                       .descriptorType = Types[Window],
                                       .pBufferInfo = &info};
    device.updateDescriptorSets(1u, &write, 0, nullptr);
    ++stats.written;
    return slot;
}

bool BindlessHeap::SlotsHold(u64 sequence) const {
    return !(sequence & 1) && !Native::DeadHandles::pending.load(std::memory_order_acquire) &&
           drop_sequence.load(std::memory_order_acquire) == sequence;
}

u32 BindlessHeap::KeptWindow(vk::Buffer buffer, u64 offset, u64 range) {
    std::scoped_lock lock{mutex};
    const u32 slot = Allocate(Window, 0, [](u64) { return false; });
    if (slot == 0) {
        ++stats.full;
        return 0;
    }
    const vk::DescriptorBufferInfo info{buffer, offset, range};
    const vk::WriteDescriptorSet write{.dstSet = set,
                                       .dstBinding = u32(Window),
                                       .dstArrayElement = slot,
                                       .descriptorCount = 1,
                                       .descriptorType = Types[Window],
                                       .pBufferInfo = &info};
    device.updateDescriptorSets(1u, &write, 0, nullptr);
    ++stats.written;
    return slot;
}

BindlessHeap::Stats BindlessHeap::TakeStats() {
    std::scoped_lock lock{mutex};
    Stats taken = stats;
    for (u32 kind = 0; kind < Kinds; ++kind) {
        taken.used[kind] = next[kind] - 1 - u32(free[kind].size()) - u32(retiring[kind].size());
    }
    stats.written = stats.dropped = stats.full = 0;
    return taken;
}

} // namespace Vulkan
