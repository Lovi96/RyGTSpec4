// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/native/ordered_timing.h"
#include "video_core/renderer_vulkan/vk_lost_book.h" // FEAT-SGT-079 (free15)
#include "video_core/amdgpu/lock_time.h" // FEAT-SGT-079 (free2)
#include <stop_token>
#include "ryty_gpu/native/buffer_sizes.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include <thread>
#include <condition_variable>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include "ryty_gpu/native/memory_range_runs.h"
#include "ryty_gpu/native/epoch_lookup_memo.h"
#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#ifdef _WIN32
#include <windows.h>
#endif

#include "common/thread.h"
#include "common/game_title.h" // FIX-SGT-261
#include "common/logging/log.h"
#include "common/thread.h"
#include "core/memory.h"
#include "shader_recompiler/direct_learning.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/buffer_cache/defer_import_releases.h"
#include "video_core/buffer_cache/import_cleanup_worker.h"
#include "video_core/buffer_cache/imported_view_lease.h"
#include "video_core/buffer_cache/imported_part_plan.h"
#include "ryty_gpu/native/slow_call_trace.h"
#include "ryty_gpu/native/direct_coherence_registry.h"
#include "ryty_gpu/native/parallel_direct_capability.h"
#include "ryty_gpu/native/snapshot_backing_protocol.h"
#include "video_core/buffer_cache/proto_import.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "ryty_gpu/native/image_registry.h" // FEAT-SGT-084: the memo counts

namespace VideoCore {

namespace {
// Every view insertion/removal and owner lifetime change invalidates all local
// shortcuts. The view mutex still protects each lookup and returned wrapper.
std::atomic<u64> imported_view_epoch{1};
Native::Parallel::DirectCoherenceRegistry<> direct_coherence;
bool TrackParallelDirect() noexcept {
    static const bool active=[] { const char* p=std::getenv("SHADGT_PARALLEL_D2"); return p && p[0]=='1' && p[1]=='\0'; }();
    return active;
}

using MapAliasFn = void* (*)(std::uintptr_t, std::size_t);
using UnmapAliasFn = void (*)(void*);

std::atomic<bool> g_dmabuf_marker_alias{false};
void* DmabufMarkerAlias(std::uintptr_t address, std::size_t bytes);
void DmabufMarkerUnalias(void*) {}

MapAliasFn MapAlias() {
#ifdef _WIN32
    if (g_dmabuf_marker_alias.load(std::memory_order_relaxed)) return &DmabufMarkerAlias;
    const auto& protocol = Vulkan::SnapshotLease::BackingProtocol::Get();
    // Alias bridge capability is distinct from snapshot admission. A cold
    // driver prerequisite must not permanently select the legacy alias that
    // poisons every future range. All actual reuse still checks the full gate.
    if (protocol.AliasBridgeAvailable())
        return reinterpret_cast<MapAliasFn>(protocol.renderer_alias);
    static const auto fn = [] {
        HMODULE libc = GetModuleHandleA("libc.prx");
        return libc ? reinterpret_cast<MapAliasFn>(GetProcAddress(libc, "TXQU8CpoEtI")) : nullptr;
    }();
    return fn;
#else
    return nullptr;
#endif
}

UnmapAliasFn UnmapAlias() {
#ifdef _WIN32
    if (g_dmabuf_marker_alias.load(std::memory_order_relaxed)) return &DmabufMarkerUnalias;
    static const auto fn = [] {
        HMODULE libc = GetModuleHandleA("libc.prx");
        return libc ? reinterpret_cast<UnmapAliasFn>(GetProcAddress(libc, "674-w6lwWXI"))
                    : nullptr;
    }();
    return fn;
#else
    return nullptr;
#endif
}

struct DmabufImport {
    VkDeviceMemory memory;
    VkDeviceSize offset;
    u32 type_index;
    VkBuffer buffer;
    std::vector<std::shared_ptr<void>> keep;
};

#ifdef _WIN32
using DmabufRunFn = int (*)(std::uintptr_t, std::uint64_t, int*, std::uint64_t*, std::uint64_t*,
                            std::uint64_t*, std::uint64_t*);
DmabufRunFn DmabufRun() {
    static const DmabufRunFn fn = [] {
        const HMODULE kernel = GetModuleHandleA("libkernel.prx");
        using EnabledFn = int (*)();
        const auto enabled =
            kernel ? reinterpret_cast<EnabledFn>(GetProcAddress(kernel, "RygtDmabufEnabled"))
                   : EnabledFn{};
        const auto run =
            kernel ? reinterpret_cast<DmabufRunFn>(GetProcAddress(kernel, "RygtDmabufRun"))
                   : DmabufRunFn{};
        const bool on = enabled && run && enabled() == 1;
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-295: runtime {}",
                    !enabled || !run ? "has no dma-buf support"
                                     : (on ? "backs direct memory with dma-bufs"
                                           : "dma-bufs off (see stderr [FEAT-RT-087])"));
        return on ? run : DmabufRunFn{};
    }();
    return fn;
}
#endif

bool DmabufActive(const Vulkan::Instance& instance) {
#ifdef _WIN32
    return instance.IsExternalMemoryDmaBufSupported() && DmabufRun() != nullptr;
#else
    return false;
#endif
}

constexpr VkBufferUsageFlags DmabufBufferUsage =
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

std::optional<DmabufImport> ImportDmabuf(const Vulkan::Instance& instance, VAddr base, u64 size) {
#ifdef _WIN32
    if (!DmabufActive(instance)) return std::nullopt;
    static std::atomic<u32> logged{};
    const auto warn = [&](const char* why, int code) -> std::optional<DmabufImport> {
        if (logged.fetch_add(1, std::memory_order_relaxed) < 48) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-295: {:#x}+{:#x} not imported: {} ({})", base, size,
                        why, code);
        }
        return std::nullopt;
    };
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    const VkDevice device = instance.GetDevice();
    struct Imported {
        VkDevice device;
        VkDeviceMemory memory;
        u32 type_index;
        Imported(VkDevice device_, VkDeviceMemory memory_, u32 type_index_)
            : device{device_}, memory{memory_}, type_index{type_index_} {}
        Imported(const Imported&) = delete;
        Imported& operator=(const Imported&) = delete;
        ~Imported() { VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, memory, nullptr); }
    };
    static std::mutex cache_mutex;
    static std::unordered_map<u64, std::weak_ptr<Imported>> cache;
    const auto backing_memory = [&](VAddr at, u64 id,
                                    u64 backing_size) -> std::shared_ptr<Imported> {
        std::scoped_lock lock{cache_mutex};
        if (const auto it = cache.find(id); it != cache.end()) {
            if (auto alive = it->second.lock()) return alive;
            cache.erase(it);
        }
        if (cache.size() > 256) std::erase_if(cache, [](const auto& e) { return e.second.expired(); });
        int fd = -1;
        std::uint64_t offset = 0, bsize = 0, bid = 0, run = 0;
        if (DmabufRun()(at, 1, &fd, &offset, &bsize, &bid, &run) != 1 || bid != id || fd < 0) {
            return nullptr;
        }
        const auto get_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            d.vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
        VkMemoryFdPropertiesKHR fd_props{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (!get_fd_props ||
            get_fd_props(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_props) !=
                VK_SUCCESS ||
            fd_props.memoryTypeBits == 0) {
            return nullptr;
        }
        const auto& mem_props = instance.GetMemoryProperties();
        u32 type_index = static_cast<u32>(std::countr_zero(fd_props.memoryTypeBits));
        for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
            const auto flags = mem_props.memoryTypes[i].propertyFlags;
            if ((fd_props.memoryTypeBits & (1u << i)) &&
                (flags & vk::MemoryPropertyFlagBits::eHostCached) &&
                !(flags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                type_index = i;
                break;
            }
        }
        VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                             VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
        VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &flags_info,
                                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, backing_size,
                                  type_index};
        VkDeviceMemory memory{};
        if (const VkResult r = d.vkAllocateMemory(device, &info, nullptr, &memory);
            r != VK_SUCCESS) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-295: backing {} import refused ({})", id,
                        static_cast<int>(r));
            return nullptr;
        }
        auto made = std::make_shared<Imported>(device, memory, type_index);
        cache[id] = made;
        static std::atomic<u32> imports_logged{};
        if (imports_logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-295: backing {} imported ({:#x} bytes, {} cached)",
                        id, backing_size, cache.size());
        }
        return made;
    };

    struct Run {
        u64 begin, bytes, id, offset, backing_size;
    };
    std::vector<Run> runs;
    for (VAddr cursor = base; cursor < base + size;) {
        std::uint64_t offset = 0, bsize = 0, id = 0, run = 0;
        const int r = DmabufRun()(cursor, base + size - cursor, nullptr, &offset, &bsize, &id, &run);
        if (r != 1 || run == 0) {
            return warn(r == -2 ? "pagefile-backed" : (r == -1 ? "not direct memory" : "no run"),
                        r);
        }
        runs.push_back({cursor - base, run, id, offset, bsize});
        cursor += run;
        if (runs.size() > 4096) return warn("too many runs", static_cast<int>(runs.size()));
    }
    static std::atomic<u32> made{};
    static std::atomic<u64> made_bytes{};
    const auto note = [&](const char* kind) {
        const u64 bytes = made_bytes.fetch_add(size, std::memory_order_relaxed) + size;
        if (const u32 n = made.fetch_add(1, std::memory_order_relaxed) + 1;
            n <= 16 || (n & (n - 1)) == 0) {
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-295: import {}: {:#x}+{:#x} {} ({} runs, first in backing {} at "
                        "+{:#x}), {} MiB so far",
                        n, base, size, kind, runs.size(), runs[0].id, runs[0].offset, bytes >> 20);
        }
    };
    if (runs.size() == 1) {
        const auto imported = backing_memory(base, runs[0].id, runs[0].backing_size);
        if (!imported) return warn("backing import failed", 0);
        note("bound");
        return DmabufImport{imported->memory, runs[0].offset, imported->type_index, VK_NULL_HANDLE,
                            {imported}};
    }

    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                              nullptr,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external,
                                   VK_BUFFER_CREATE_SPARSE_BINDING_BIT};
    buffer_info.size = size;
    buffer_info.usage = DmabufBufferUsage;
    VkBuffer buffer{};
    if (const VkResult r = d.vkCreateBuffer(device, &buffer_info, nullptr, &buffer);
        r != VK_SUCCESS) {
        return warn("sparse buffer failed", static_cast<int>(r));
    }
    Native::DeadHandles::Born(buffer); // FEAT-SGT-079 (free13)
    VkMemoryRequirements req{};
    d.vkGetBufferMemoryRequirements(device, buffer, &req);
    std::vector<VkSparseMemoryBind> binds;
    u32 type_index = 0;
    std::vector<std::shared_ptr<void>> keep;
    for (const auto& run : runs) {
        const bool last = &run == &runs.back();
        if ((run.begin % req.alignment) || (run.offset % req.alignment) ||
            (!last && (run.bytes % req.alignment))) {
            d.vkDestroyBuffer(device, buffer, nullptr);
            return warn("runs not aligned for sparse binding", static_cast<int>(req.alignment));
        }
        const auto imported = backing_memory(base + run.begin, run.id, run.backing_size);
        if (!imported) {
            d.vkDestroyBuffer(device, buffer, nullptr);
            return warn("backing import failed", 0);
        }
        type_index = imported->type_index;
        keep.push_back(imported);
        const u64 bytes = run.bytes;
        binds.push_back({run.begin, bytes, imported->memory, run.offset, 0});
    }
    VkSparseBufferMemoryBindInfo buffer_bind{buffer, static_cast<u32>(binds.size()), binds.data()};
    VkBindSparseInfo bind_info{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bind_info.bufferBindCount = 1;
    bind_info.pBufferBinds = &buffer_bind;
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    d.vkCreateFence(device, &fence_info, nullptr, &fence);
    VkResult bound;
    u64 booked = 0; // FEAT-SGT-079 (free55, SHADGT_STALL_BOOK): in the stall book's queue order
    {
        std::scoped_lock queue_lock{Vulkan::Scheduler::submit_mutex};
        bound = d.vkQueueBindSparse(instance.GetGraphicsQueue(), 1, &bind_info, fence);
        booked = Vulkan::LostBook::NoteQueueOp(
            Vulkan::LostBook::OpDmabufBind, reinterpret_cast<u64>(static_cast<VkQueue>(instance.GetGraphicsQueue())),
            s32(bound), 1, reinterpret_cast<u64>(fence), {}, {});
    }
    if (bound == VK_SUCCESS) {
        Vulkan::LostBook::QueueOpFence(booked, false);
        bound = d.vkWaitForFences(device, 1, &fence, VK_TRUE, ~u64{0});
        Vulkan::LostBook::QueueOpFence(booked, true, s32(bound));
    }
    d.vkDestroyFence(device, fence, nullptr);
    if (bound != VK_SUCCESS) {
        d.vkDestroyBuffer(device, buffer, nullptr);
        return warn("sparse bind failed", static_cast<int>(bound));
    }
    note("sparse");
    return DmabufImport{VK_NULL_HANDLE, 0, type_index, buffer, std::move(keep)};
#else
    return std::nullopt;
#endif
}

void LogDmabufDevice(const Vulkan::Instance& instance) {
#ifdef _WIN32
    using DeviceFn = int (*)(std::uint8_t*, char*, std::uint64_t);
    const HMODULE kernel = GetModuleHandleA("libkernel.prx");
    const auto device =
        kernel ? reinterpret_cast<DeviceFn>(GetProcAddress(kernel, "RygtDmabufDevice")) : DeviceFn{};
    std::uint8_t uuid[VK_UUID_SIZE]{};
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]{};
    if (!device || device(uuid, name, sizeof(name)) != 1) return;
    const auto ours = instance.GetPhysicalDevice()
                          .getProperties2<vk::PhysicalDeviceProperties2,
                                          vk::PhysicalDeviceIDProperties>();
    const auto& id = ours.get<vk::PhysicalDeviceIDProperties>();
    if (std::memcmp(uuid, id.deviceUUID.data(), VK_UUID_SIZE) != 0) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-295: the runtime's dma-bufs come from {} but the renderer uses {}",
                    name,
                    ours.get<vk::PhysicalDeviceProperties2>().properties.deviceName.data());
    }
#endif
}

void* DmabufMarkerAlias(std::uintptr_t address, std::size_t bytes) {
#ifdef _WIN32
    const auto run_fn = DmabufRun();
    if (!run_fn || bytes == 0) return nullptr;
    for (std::uintptr_t cursor = address; cursor < address + bytes;) {
        std::uint64_t offset = 0, bsize = 0, id = 0, run = 0;
        if (run_fn(cursor, address + bytes - cursor, nullptr, &offset, &bsize, &id, &run) != 1 ||
            run == 0) {
            return nullptr;
        }
        cursor += run;
    }
    return reinterpret_cast<void*>(address);
#else
    return nullptr;
#endif
}

} // namespace

bool ParallelDirectViewsCoherent(const DirectMemory* owner, std::span<const std::pair<std::uint64_t,std::uint64_t>> ranges) noexcept {
    return ranges.empty() || (TrackParallelDirect() && direct_coherence.CoversAll(owner,ranges));
}

bool ParallelDirectViewCoherent(const DirectMemory* owner, std::uint64_t base, std::uint64_t size) noexcept {
    return TrackParallelDirect() && direct_coherence.Covers(owner,base,size);
}

u64 DirectMemory::ImportedViewEpoch() {
    return imported_view_epoch.load(std::memory_order_acquire);
}

DirectMemory::DirectMemory(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, imported_coverage{[] {
          const char* flag = std::getenv("SHADGT_IMPORT_COVERAGE_SUMMARY"); // PERF-SGT-224
          return !(flag && std::strcmp(flag, "0") == 0);
      }()} {
    imported_view_epoch.fetch_add(1, std::memory_order_acq_rel);
    l1 = std::make_unique<Buffer>(instance, 0, L1Entries * sizeof(u64), MemoryType::Stream,
                                  "D1 page table L1");
    l2_pool = std::make_unique<Buffer>(instance, 0, MaxL2Tables * L2Entries * sizeof(u64),
                                       MemoryType::Stream, "D1 page table L2");
    zero_page = std::make_unique<Buffer>(instance, 0, 2 * PageSize, MemoryType::Stream,
                                         "D1 zero page");
    if (TrackParallelDirect()) direct_coherence.Register(this,
        l1->is_coherent && l2_pool->is_coherent && zero_page->is_coherent);
    std::memset(zero_page->mapped_data.data(), 0, zero_page->mapped_data.size());
    std::memset(l1->mapped_data.data(), 0, l1->mapped_data.size());
    l2_index.assign(L1Entries, 0);
    volatile_bits = std::make_unique<std::atomic<u64>[]>(VolatileWords);
    import_cleanup = std::make_shared<ImportCleanupWorker>([] {
        Common::SetCurrentThreadName("shadGT:ImportCleanup");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
#ifdef _WIN32
        SetThreadPriorityBoost(GetCurrentThread(), TRUE);
#endif
    });
    if (DmabufActive(instance)) {
        const char* keep = std::getenv("RYGT_DMABUF_ALIAS");
        g_dmabuf_marker_alias = !(keep && keep[0] == '1');
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-295: imports {} alias views",
                    g_dmabuf_marker_alias ? "make no" : "keep real");
        LogDmabufDevice(instance);
    }
    LOG_WARNING(Render_Vulkan, "D1: direct memory on (page table L1 at {:#x})",
                l1->BufferDeviceAddress());
}

DirectMemory::~DirectMemory() {
    if (TrackParallelDirect()) direct_coherence.Erase(this);
    imported_view_epoch.fetch_add(1, std::memory_order_acq_rel);
    // Active mapped views can still be referenced by the final non-native submission. Their
    // lease deleters free Vulkan memory when the map is destroyed immediately after this body.
    if (!views.empty() || !held_native_releases.empty()) scheduler.Finish();
}

bool DirectMemory::Enabled() {
    // D11: the direct renderer is the renderer (GPU.direct_renderer from older launchers is
    // ignored). SHADGT_DIRECT=0 still turns it off, for comparisons.
    static const bool enabled = [] {
        if (const char* env = std::getenv("SHADGT_DIRECT"); env && *env) {
            return env[0] == '1';
        }
        return true;
    }();
    return enabled;
}

void DirectMemory::MarkVolatile(VAddr address, u64 size) {
    const u64 first = address >> PageBits;
    const u64 last = (address + std::max<u64>(size, 1) - 1) >> PageBits;
    for (u64 page = first; page <= last && (page >> 6) < VolatileWords; ++page) {
        const u64 bit = u64{1} << (page & 63);
        if (!(volatile_bits[page >> 6].fetch_or(bit, std::memory_order_relaxed) & bit)) {
            if (const u64 n = ++volatile_pages; n <= 20 || n % 100 == 0) {
                LOG_WARNING(Render_Vulkan, "D4: page {:#x} is volatile ({} pages)",
                            page << PageBits, n);
            }
        }
    }
}

bool DirectMemory::IsVolatile(VAddr address, u64 size) const {
    const u64 first = address >> PageBits;
    const u64 last = (address + std::max<u64>(size, 1) - 1) >> PageBits;
    if ((last >> 6) >= VolatileWords) {
        return true;
    }
    // A word (64 pages, 1 MiB) at a time.
    for (u64 word = first >> 6; word <= (last >> 6); ++word) {
        u64 mask = ~u64{0};
        if (word == (first >> 6)) {
            mask &= ~u64{0} << (first & 63);
        }
        if (word == (last >> 6)) {
            mask &= ~u64{0} >> (63 - (last & 63));
        }
        if (volatile_bits[word].load(std::memory_order_relaxed) & mask) {
            return true;
        }
    }
    return false;
}

vk::DeviceAddress DirectMemory::ZeroPageAddress() const {
    return zero_page->BufferDeviceAddress();
}

vk::DeviceAddress DirectMemory::L1Address() const {
    return l1->BufferDeviceAddress();
}

u64* DirectMemory::L2For(VAddr address, bool create) {
    const u64 index = address >> (PageBits + L2Bits);
    if (index >= L1Entries) {
        return nullptr;
    }
    if (l2_index[index] == 0) {
        if (!create || l2_used >= MaxL2Tables) {
            return nullptr;
        }
        const u32 table = l2_used++;
        u64* entries = reinterpret_cast<u64*>(l2_pool->mapped_data.data()) + table * L2Entries;
        std::memset(entries, 0, L2Entries * sizeof(u64));
        const u64 table_address = l2_pool->BufferDeviceAddress() + table * L2Entries * sizeof(u64);
        reinterpret_cast<u64*>(l1->mapped_data.data())[index] = table_address;
        l2_index[index] = table + 1;
    }
    return reinterpret_cast<u64*>(l2_pool->mapped_data.data()) +
           (l2_index[index] - 1) * L2Entries;
}

void DirectMemory::MapPages(VAddr begin, VAddr end, vk::DeviceAddress device_address) {
    Native::VisitPageTableRuns<PageBits, L2Bits>(begin, end,
      [&](u64 address, u64 first, u64 count) {
        if (u64* l2 = L2For(address, true)) {
            for (u64 i = 0; i < count; ++i)
                l2[first + i] = device_address + (address - begin) + i * PageSize;
        }
      });
}

void DirectMemory::UnmapPages(VAddr begin, VAddr end) {
    Native::VisitPageTableRuns<PageBits, L2Bits>(begin, end,
      [&](u64 address, u64 first, u64 count) {
        if (u64* l2 = L2For(address, false)) {
            std::fill_n(l2 + first, count, u64{0});
            Vulkan::LostBook::Add(Vulkan::LostBook::Unmaps, count); // FEAT-SGT-079 (free15)
        }
      });
}

bool DirectMemory::Covered(VAddr address, u64 size) const {
    return imported_coverage.Covers(address, size);
}

std::optional<std::pair<const Buffer*, u64>> DirectMemory::FindBuffer(VAddr address,
                                                                     u64 size) const {
    // PERF-GT7-127 (SHADGT_DIRECT_FIND_RECENT=0 off): in a 20-car race the recorder asked for a
    // view ~10,000 times a frame, each time under the lock and down the map (2.5% of its busy
    // time in the map walk alone), almost always for one of a few dozen views. The thread's
    // own memo of the views it found is checked before the lock: it is this thread's alone,
    // and a view only goes when imported_view_epoch moves on.
    static const bool recent_on = [] {
        const char* env = std::getenv("SHADGT_DIRECT_FIND_RECENT");
        return !(env && env[0] == '0');
    }();
    static thread_local Native::EpochRangeMemo<const Buffer*> memo;
    if (recent_on) {
        const auto epoch = imported_view_epoch.load(std::memory_order_acquire);
        if (const auto found = memo.Find(this, epoch, address, size))
            return std::make_pair(found->value, found->offset);
    }
    std::scoped_lock lk{mutex};
    const auto epoch = imported_view_epoch.load(std::memory_order_acquire);
    if (const auto found = memo.Find(this, epoch, address, size))
        return std::make_pair(found->value, found->offset);
    auto it = views.upper_bound(address);
    if (it == views.begin()) {
        return std::nullopt;
    }
    const View& view = std::prev(it)->second;
    if (address < view.begin || address > view.end || size > view.end - address || !view.wrapper) {
        return std::nullopt;
    }
    memo.Store(this, epoch, view.begin, view.end, view.wrapper.get());
    return std::make_pair(static_cast<const Buffer*>(view.wrapper.get()), address - view.begin);
}

// FIX-SGT-014 (SHADGT_LISTED_SPAN_VIEWS=0: as before): a read reaching over a listed in-place
// range stays in guest memory as one binding even when no view holds it. In GT7's rain a buffer of
// 77-85 MB from 0x101d8d9490 runs through the GPU culling block (0x1020000000-0x1020412000); no
// view held it (GT7 maps that memory 2 MB at a time), so FIX-SGT-004 let it fall back to a
// region, which copied the culling block. Its reader saw that copy while the culling passes wrote
// the block in place, and the road went dark for single frames (DIAG-SGT-013). The alias here
// spans the whole read (GuestArenaMapAlias stitches the pieces, FIX-RT-001).
// FIX-SGT-041: in GT7's PS4 Pro mode the same read is 602 MB (0x1016603260+0x259fcda0, Tokyo in
// rain), over the old 256 MiB cap; it fell back to a 702 MiB region over the culling block and
// the occlusion bug came back. Span views now reach 1 GiB.
// FIX-SGT-254 (RyGT #148): under Wine/Proton with RADV every import is refused (guest memory is
// file-backed there; the kernel only imports anonymous memory), and the renderer kept retrying:
// each draw mapped an alias and asked the driver again (1 FPS in the menus), and a region refresh
// stopped the game at the World Map. After four refusals with no import ever made, imports are
// off for the session and the renderer copies guest memory, as when an import fails on Windows.
// FIX-SGT-274: only Wine can turn imports off. On Windows some drivers refuse the first imports
// (more than these counts) and accept later ones, so nothing is counted there.
// FIX-SGT-258 (RyGT #148): under Proton the refusals came back as out-of-memory results, which
// FIX-SGT-254 left uncounted, so imports were never turned off and a picture's write-back stopped
// the game at the first loading screen. While no import has succeeded, those count too, after 16
// of them rather than 4 (a passing shortage refuses a few). The first refusals log their result.
// SHADGT_FORCE_IMPORT_REFUSAL refuses them all (testing, on Windows too): 1 as an invalid handle,
// 2 as out of host memory.
static bool UnderWine() { // FIX-SGT-274: the launcher's check (DetectWine)
#ifdef _WIN32
    static const bool wine = [] {
        const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        return kernel && GetProcAddress(kernel, "wine_get_unix_file_name");
    }();
    return wine;
#else
    return false;
#endif
}

VkResult DirectMemory::ForcedImportResult() {
    static const VkResult forced = [] {
        const char* env = std::getenv("SHADGT_FORCE_IMPORT_REFUSAL");
        if (!env) return VK_SUCCESS;
        if (env[0] == '1') return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        if (env[0] == '2') return VK_ERROR_OUT_OF_HOST_MEMORY;
        return VK_SUCCESS;
    }();
    return forced;
}

void DirectMemory::NoteImportRefused(VkResult result) {
    if (!UnderWine() && ForcedImportResult() == VK_SUCCESS) return; // FIX-SGT-274
    if (DmabufActive(instance)) return;
    const u64 made = imports_made.load(std::memory_order_relaxed);
    if (imports_refusals_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-258: host-memory import refused with result {} ({} imports made)",
                    static_cast<int>(result), made);
    }
    if (made != 0) return;
    const bool memory =
        result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const u32 refusals =
        (memory ? imports_refused_memory_count : imports_refused_count)
            .fetch_add(1, std::memory_order_relaxed) +
        1;
    if (refusals < (memory ? 16u : 4u) || imports_refused.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "FIX-SGT-254: the driver refused {} host-memory imports and accepted none (result "
                "{}); imports are off and guest memory is copied instead (Wine/Proton: guest "
                "memory is file-backed there). GPU results the CPU reads may be missing.",
                refusals, static_cast<int>(result));
}

namespace {
const std::vector<std::pair<VAddr, VAddr>>& ListedInPlaceRanges();
} // namespace

std::optional<std::pair<const Buffer*, u64>> DirectMemory::FindSpan(VAddr address, u64 size) const {
    if (size == 0 || address > UINT64_MAX - size) return std::nullopt;
    std::scoped_lock lk{mutex};
    for (const auto& [key, span] : span_views) {
        if (key > address) break;
        if (span.begin <= address && address + size <= span.end && span.wrapper) {
            return std::make_pair(static_cast<const Buffer*>(span.wrapper.get()), address - span.begin);
        }
    }
    return std::nullopt;
}

std::optional<std::pair<const Buffer*, u64>> DirectMemory::FindOrImportSpan(VAddr address,
                                                                           u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Import}; // DIAG-SGT-023
#ifdef _WIN32
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_LISTED_SPAN_VIEWS");
        return !(env && env[0] == '0');
    }();
    if (!enabled || ImportsRefused() || size == 0 || address > UINT64_MAX - size)
        return std::nullopt; // FIX-SGT-254
    constexpr u64 Granularity = 64 * 1024; // MapViewOfFile3 pieces (FIX-RT-001)
    constexpr u64 MaxSpan = 1ull << 30;     // FIX-SGT-041 (256 MiB before)
    const VAddr want_end = address + size;
    std::scoped_lock lk{mutex};
    for (const auto& [key, span] : span_views) {
        if (key > address) break;
        if (span.begin <= address && want_end <= span.end && span.wrapper) {
            return std::make_pair(static_cast<const Buffer*>(span.wrapper.get()),
                                  address - span.begin);
        }
    }
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeImportWork); // FEAT-SGT-079 (free2): a new span view
    static std::atomic<u32> refused{};
    const auto refuse = [&](const char* why) -> std::optional<std::pair<const Buffer*, u64>> {
        if (refused.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-014: no span view over {:#x}+{:#x}: {}", address,
                        size, why);
        }
        return std::nullopt;
    };
    if (span_views.size() >= 32) return refuse("32 span views already");
    const auto map_alias = MapAlias();
    const auto unmap_alias = UnmapAlias();
    if (!map_alias || !unmap_alias) return refuse("no GuestArenaMapAlias");
    // 64 KiB-aligned bounds first; the exact pages when those reach unmapped memory.
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    const auto started = std::chrono::steady_clock::now();
#endif
    VAddr base = address & ~(Granularity - 1);
    VAddr end = (want_end + Granularity - 1) & ~(Granularity - 1);
    if (end - base > MaxSpan) return refuse("over 1 GiB");
    // FIX-SGT-191 (RyGT #120): a range that could not be aliased is not tried again for 2 s, nor
    // a range holding it (it can't be aliased either). GT7's weather radar in rain binds a 310 MB
    // write from the per-frame memory at every draw; each try was two or three failed aliases
    // (each a caught exception in the runtime). An unmap over the range forgets it at once.
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(span_refused, [&](const auto& refused_range) {
        return now - refused_range.second.second > std::chrono::seconds{2};
    });
    for (const auto& [refused_begin, refused_until] : span_refused) {
        if (refused_begin >= end) break;
        if (refused_begin >= base && refused_until.first <= end) {
            return std::nullopt; // logged when it was refused
        }
    }
    // A smaller span view at the same start (the read grew: 77 then 85 MB in one race) is
    // retired like an unmapped one and replaced. FIX-SGT-191: only once the new alias is made;
    // a failed one left the reads it held to import it again (14-24 ms each, every frame).
    const auto retire_at = [&](VAddr at) {
        if (const auto old = span_views.find(at); old != span_views.end()) {
            // FEAT-SGT-092: remembered binds (and PERF-SGT-457's) must not outlive it.
            Native::DeadHandles::Retiring(u64(old->second.buffer), Native::DeadHandles::DeadBuffer,
                                          "direct memory: a span view replaced by a larger one (FIX-SGT-191)",
                                          old->second.begin, old->second.end); // FEAT-SGT-079 (free14)
            imported_view_epoch.fetch_add(1, std::memory_order_acq_rel); // free14: the bind memo's epoch moves
            held_native_releases.push_back(std::move(old->second.lease));
            span_views.erase(old);
            if (!hold_native_releases) {
                RetireLeasesAfterSplice(held_native_releases, scheduler.CurrentTick());
            }
        }
    };
    // PERF-SGT-257: with fragment reads in place by descriptor, a read inside a listed in-place
    // range aliases all the guest memory around it there that is committed without a gap. GT7's
    // per-frame reads in 0x200000000+128 MiB start lower and lower with one end (0x200bd540c..
    // 0x207c00000): each start made its own alias (20-26 ms on the recorder), 32 of them filled
    // the table within two races, and the reads after that were copied whole (~110 MB each). The
    // whole listed range can't be aliased (it has gaps), so the alias grows down and up over the
    // committed allocations next to the read, inside the listed range.
    void* alias = nullptr;
    if (Shader::DirectLearning::AnyInPlace()) {
        for (const auto& [listed_begin, listed_end] : ListedInPlaceRanges()) {
            // FIX-SGT-282: a read that starts in the range and ends past it grows too. GT7's
            // per-frame reads end at 0x208600000, past the listed 0x200000000+128 MiB: none
            // grew, each start took a span view, and once 32 were taken the reads were gathered
            // (17 GB at a race's results, then the device was lost).
            if (base < listed_begin || base >= listed_end) continue;
            VAddr lo = GuestViewBase(base);
            if (lo == 0 || lo < listed_begin || GuestViewEnd(lo, base - lo) < base) lo = base;
            for (int step = 0; step < 256 && lo > listed_begin; ++step) {
                const VAddr below = GuestViewBase(lo - 1);
                if (below == 0 || below < listed_begin || GuestViewEnd(below, lo - below) < lo) break;
                lo = below;
            }
            VAddr hi = end;
            for (int step = 0; step < 256 && hi < listed_end; ++step) {
                const VAddr more = GuestViewEnd(hi, listed_end - hi);
                if (more <= hi) break;
                hi = more;
            }
            lo = (lo + Granularity - 1) & ~(Granularity - 1);
            hi = std::max(std::min(hi, listed_end) & ~(Granularity - 1), end); // FIX-SGT-282
            if (lo <= base && end <= hi && hi - lo <= MaxSpan && (lo != base || hi != end)) {
                alias = map_alias(lo, hi - lo);
                if (alias) {
                    base = lo;
                    end = hi;
                }
            }
            break;
        }
    }
    // Headroom: up to 32 MiB past the read where the memory goes on, so a read that grows keeps
    // its alias. Importing pins the memory: tens to hundreds of ms on the recorder for this size.
    VAddr padded_end = end;
    if (!alias) {
        const VAddr target = std::min<VAddr>(base + MaxSpan, end + (32ull << 20));
        VAddr hi = end;
        for (int step = 0; step < 64 && hi < target; ++step) {
            const VAddr more = GuestViewEnd(hi, target - hi);
            if (more <= hi) break;
            hi = more;
        }
        hi = std::min(hi, target) & ~(Granularity - 1);
        if (hi > end) padded_end = hi;
    }
    if (alias) {
        // the whole listed range (PERF-SGT-257)
    } else if ((alias = map_alias(base, padded_end - base))) {
        end = padded_end;
    } else if (padded_end != end) {
        alias = map_alias(base, end - base);
    }
    if (!alias) {
        base = address & ~(PageSize - 1);
        end = (want_end + PageSize - 1) & ~(PageSize - 1);
        alias = map_alias(base, end - base);
    }
    if (!alias) {
        span_refused[base] = {end, now}; // FIX-SGT-191
        return refuse("no alias over the range");
    }
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    const VkDevice device = instance.GetDevice();
    VkDeviceMemory memory{};
    VkDeviceSize bind_offset = 0;
    VkDeviceMemory bind_memory{};
    std::vector<std::shared_ptr<void>> dmabuf_keep;
    VkBuffer premade{};
    VkExternalMemoryHandleTypeFlags handle_type =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    if (const auto shared = ImportDmabuf(instance, base, end - base)) {
        bind_memory = shared->memory;
        dmabuf_keep = shared->keep;
        premade = shared->buffer;
        bind_offset = shared->offset;
        handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    } else if (DmabufActive(instance)) {
        unmap_alias(alias);
        span_refused[base] = {end, now};
        return refuse("not in one GPU-shared backing (FEAT-SGT-295)");
    } else {
    VkMemoryHostPointerPropertiesEXT ptr_props{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (d.vkGetMemoryHostPointerPropertiesEXT(device,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                              alias, &ptr_props) != VK_SUCCESS ||
        ptr_props.memoryTypeBits == 0) {
        unmap_alias(alias);
        return refuse("no memory type for the alias");
    }
    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                         VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            &flags_info,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            alias};
    u32 memory_type_index = static_cast<u32>(std::countr_zero(ptr_props.memoryTypeBits));
    const auto& mem_props = instance.GetMemoryProperties();
    for (u32 i = 0; instance.IsIntel() && i < mem_props.memoryTypeCount; ++i) { // FIX-188
        if ((ptr_props.memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eHostCached)) {
            memory_type_index = i;
            break;
        }
    }
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, end - base,
                              memory_type_index};
    const VkResult forced = ForcedImportResult(); // FIX-SGT-258
    const VkResult allocated = forced != VK_SUCCESS
                                   ? forced
                                   : d.vkAllocateMemory(device, &info, nullptr, &memory);
    if (allocated != VK_SUCCESS) {
        unmap_alias(alias);
        NoteImportRefused(allocated); // FIX-SGT-254
        return refuse("import refused");
    }
    }
    imports_made.fetch_add(1, std::memory_order_relaxed);
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                              nullptr, handle_type};
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    buffer_info.size = end - base;
    buffer_info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    VkBuffer buffer{};
    if (premade) {
        buffer = premade;
    } else if (d.vkCreateBuffer(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS ||
        d.vkBindBufferMemory(device, buffer, bind_memory ? bind_memory : memory, bind_offset) !=
            VK_SUCCESS) {
        if (buffer) d.vkDestroyBuffer(device, buffer, nullptr);
        d.vkFreeMemory(device, memory, nullptr);
        unmap_alias(alias);
        return refuse("buffer over the import failed");
    }
    Native::DeadHandles::Born(buffer); // FEAT-SGT-079 (free13)
    VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr,
                                           buffer};
    const vk::DeviceAddress device_address = d.vkGetBufferDeviceAddress(device, &address_info);
    std::shared_ptr<Buffer> wrapper;
    std::shared_ptr<ImportedViewLease> lease;
    decltype(span_views)::iterator made_it{};
    try {
        wrapper = std::make_shared<Buffer>(instance, base, end - base, vk::Buffer{buffer});
        lease = std::make_shared<ImportedViewLease>(
            [device, unmap_alias, memory, alias, owned = wrapper,
             keep = dmabuf_keep]() mutable {
                owned.reset();
                keep.clear();
                VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, memory, nullptr);
                unmap_alias(alias);
            });
        // PERF-SGT-257: with fragment reads in place by descriptor (thousands of span binds a
        // second), the smaller alias is kept, beside the new one, until the unmap that meets
        // it. Retiring it here lost the device at a GT Sport race's end (RTX 4070, once; a cold
        // race with four restarts kept it and ran). FIX-SGT-191's rule otherwise.
        if (!Shader::DirectLearning::AnyInPlace()) {
            retire_at(base); // FIX-SGT-191: the new alias is made
        }
        made_it = span_views.emplace(base, View{base, end, alias, memory, buffer,
                                                device_address, lease, wrapper});
    } catch (...) {
        const bool wrapper_owns_buffer = bool(wrapper);
        const bool lease_owns_memory = bool(lease);
        wrapper.reset();
        lease.reset();
        if (!wrapper_owns_buffer) {
            Native::DeadHandles::Note(buffer);
            Native::BufferSizes::Forget(buffer); // PERF-SGT-020
            d.vkDestroyBuffer(device, buffer, nullptr);
        }
        if (!lease_owns_memory) {
            d.vkFreeMemory(device, memory, nullptr);
            unmap_alias(alias);
        }
        return refuse("could not retain the span view");
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    const auto took_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - started).count();
    static std::atomic<u32> made{};
    if (made.fetch_add(1, std::memory_order_relaxed) < 16 || took_ms >= 20.0) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-014: span view {:#x}+{:#x} for a read {:#x}+{:#x} "
                    "over a listed in-place range, imported in {:.1f} ms ({} span views)", base,
                    end - base, address, size, took_ms, span_views.size());
    }
#endif
    const View& made_view = made_it->second;
    return std::make_pair(static_cast<const Buffer*>(made_view.wrapper.get()), address - base);
#else
    return std::nullopt;
#endif
}

namespace {
// FIX-SGT-005: the listed in-place ranges (GT7's launcher sets them; GT Sport has none), as
// [begin, end). The renderer reads the same list in vk_rasterizer_native.cpp (InplaceRanges).
const std::vector<std::pair<VAddr, VAddr>>& ListedInPlaceRanges() {
    static const auto ranges = [] {
        std::vector<std::pair<VAddr, VAddr>> out;
        const char* value = Common::NativeInplaceRangesSetting(); // FIX-SGT-261
        for (const char* at = value; at && *at;) {
            char* end = nullptr;
            const VAddr begin = std::strtoull(at, &end, 16);
            if (end == at || *end != '+') break;
            at = end + 1;
            const u64 size = std::strtoull(at, &end, 16);
            if (end == at || size == 0) break;
            out.emplace_back(begin, begin + size);
            at = *end == ',' ? end + 1 : end;
        }
        return out;
    }();
    return ranges;
}

// PERF-GT7-022 (Will Scarlett): import a bounded piece when first used rather
// than pinning a whole multi-GiB allocation in one driver call. Zero restores
// the original whole-allocation policy. Invalid/overflowing input uses 256 MiB.
u64 ViewPiece() {
    static const u64 piece = [] {
        const char* env = std::getenv("SHADGT_D1_VIEW_MB");
        u64 mb = 256;
        if (env && *env) {
            char* end = nullptr;
            errno = 0;
            const u64 parsed = std::strtoull(env, &end, 10);
            if (*env != '-' && end != env && *end == '\0' && errno != ERANGE && parsed <= 4096) {
                mb = parsed;
            }
        }
        return mb == 0 ? u64{1} << 32 : mb << 20;
    }();
    return piece;
}
} // namespace

bool DirectMemory::ImportView(VAddr address, VAddr want_end) {
    Native::SlowCallTrace<8> trace{Native::trace_guest_hash_calls, "import-guest-view",
        {"guest-view", "map-alias", "host-properties", "allocate-memory", "create-bind-buffer",
         "device-address", "map-pages", "store-view"}};
    trace.Next(0, address, 0);
#ifdef _WIN32
    if (ImportsRefused()) return false; // FIX-SGT-254
    const VAddr allocation = GuestViewBase(address);
    if (allocation == 0) {
        return false;
    }
    const u64 piece = ViewPiece();
    VAddr base = allocation + (address - allocation) / piece * piece;
    if (auto next = views.upper_bound(address); next != views.begin()) {
        base = std::max(base, std::prev(next)->second.end);
    }
    if (failed.contains(base)) {
        return false;
    }
    const VAddr pieces_end = want_end > base + piece
        ? std::min(base + 2 * piece,
                   allocation + (want_end - 1 - allocation) / piece * piece + piece)
        : base + piece;
    VAddr end = std::min(GuestViewEnd(base, pieces_end - base), pieces_end);
    if (const auto next = views.upper_bound(base); next != views.end()) {
        end = std::min(end, next->second.begin);
    }
    // FIX-SGT-005: a listed in-place range is imported as one view even when the game mapped it in
    // several pieces. GT7 maps its culling memory 2 MB at a time (0x1020200000 and 0x1020400000 are
    // two Windows allocations), so a view stopped at 0x1020400000 and its buffer 0x10203e0e00+
    // 0x27100 was in no single view: its writes fell back to a video-memory region that the rest
    // of the culling did not read, and scenery, the ground or shadows went missing for single
    // frames until a restart (DIAG-SGT-003). The view now runs from the allocation where the
    // listed range starts to the one where it ends, when that memory is contiguous and nothing
    // imported is in the way; GuestArenaMapAlias makes one alias across the pieces.
    // SHADGT_LISTED_ONE_VIEW=0: as before.
    static const bool listed_one_view = [] {
        const char* env = std::getenv("SHADGT_LISTED_ONE_VIEW");
        return !(env && env[0] == '0');
    }();
    const VAddr unwidened_base = base, unwidened_end = end;
    for (const auto& [listed_begin, listed_end] : ListedInPlaceRanges()) {
        if (!listed_one_view) break;
        // The view, not only the address, decides: the first import over GT7's culling memory
        // came from just below the listed range (0x1020200000), and a plain piece made then kept
        // the range split for the session.
        if (end <= listed_begin || base >= listed_end) continue;
        if (listed_begin >= base && listed_end <= end) continue; // already inside this view
        VAddr lo = GuestViewBase(listed_begin);
        if (lo == 0 || lo > base) lo = base;
        if (auto prev = views.upper_bound(address); prev != views.begin()) {
            lo = std::max(lo, std::prev(prev)->second.end);
        }
        VAddr hi = lo;
        for (int step = 0; step < 32 && hi < std::max(end, listed_end); ++step) {
            const VAddr more = GuestViewEnd(hi, 64_MB);
            if (more <= hi) break;
            hi = more;
        }
        if (const auto next = views.upper_bound(address); next != views.end()) {
            hi = std::min(hi, next->second.begin);
        }
        if (lo <= base && hi >= end && (lo < base || hi > end) && hi - lo <= 256_MB) {
            static std::mutex log_mutex;
            static std::map<VAddr, u32> logged; // per listed range
            std::scoped_lock log_lock{log_mutex};
            if (logged[listed_begin]++ < 4) {
                LOG_INFO(Render_Vulkan,
                         "FIX-SGT-005: view {:#x}+{:#x} widened to {:#x}+{:#x} for listed range "
                         "{:#x}-{:#x}",
                         base, end - base, lo, hi - lo, listed_begin, listed_end);
            }
            base = lo;
            end = hi;
        }
        break;
    }
    const auto fail = [&](const char* why) {
        // An unmap/remap can leave the allocation temporarily uncommitted or split
        // before the requested page. That is not a permanent import failure.
        if (end > address && (base & (PageSize - 1)) == 0 &&
            ((end - base) & (PageSize - 1)) == 0) {
            failed.emplace(base, end);
        }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        if (++failed_count <= 40) {
            LOG_WARNING(Render_Vulkan, "D1: view {:#x}+{:#x} not imported: {}", base, end - base,
                        why);
        }
#else
        ++failed_count;
#endif
        return false;
    };
    if (end <= base || end > ImportedPageCoverage<>::Limit ||
        (base & (PageSize - 1)) != 0 || ((end - base) & (PageSize - 1)) != 0) {
        return fail("not whole pages");
    }
    if (end <= address) {
        return fail("the address is past the piece"); // PERF-GT7-022: not expected
    }
    const auto map_alias = MapAlias();
    if (!map_alias) {
        return fail("no GuestArenaMapAlias");
    }
    trace.Next(1, base, end - base);
    void* alias = map_alias(base, end - base);
    if (!alias && (base != unwidened_base || end != unwidened_end)) {
        // FIX-SGT-005: no alias across the pieces; import the piece alone, as before.
        static std::atomic<u32> warned{};
        if (warned.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-005: no alias over {:#x}+{:#x}; importing {:#x}+{:#x}", base,
                        end - base, unwidened_base, unwidened_end - unwidened_base);
        }
        base = unwidened_base;
        end = unwidened_end;
        alias = map_alias(base, end - base);
    }
    if (!alias) {
        return fail("no alias (not shared memory)");
    }
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    const VkDevice device = instance.GetDevice();
    const auto& mem_props = instance.GetMemoryProperties();
    VkDeviceMemory memory{};
    u32 memory_type_index = 0;
    VkDeviceSize bind_offset = 0;
    VkDeviceMemory bind_memory{};
    std::vector<std::shared_ptr<void>> dmabuf_keep;
    VkBuffer premade{};
    VkExternalMemoryHandleTypeFlags handle_type =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    trace.Next(2);
    auto shared = ImportDmabuf(instance, base, end - base);
    if (!shared && DmabufActive(instance) &&
        (base != unwidened_base || end != unwidened_end)) {
        UnmapAlias()(alias);
        base = unwidened_base;
        end = unwidened_end;
        alias = map_alias(base, end - base);
        if (!alias) return fail("no alias (not shared memory)");
        shared = ImportDmabuf(instance, base, end - base);
    }
    if (shared) {
        bind_memory = shared->memory;
        dmabuf_keep = shared->keep;
        premade = shared->buffer;
        memory_type_index = shared->type_index;
        bind_offset = shared->offset;
        handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    } else if (DmabufActive(instance)) {
        UnmapAlias()(alias);
        return fail("not in one GPU-shared backing (FEAT-SGT-295)");
    } else {
    VkMemoryHostPointerPropertiesEXT ptr_props{
        VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (d.vkGetMemoryHostPointerPropertiesEXT(device,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                              alias, &ptr_props) != VK_SUCCESS ||
        ptr_props.memoryTypeBits == 0) {
        UnmapAlias()(alias);
        return fail("no memory type for the alias");
    }
    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                         VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            &flags_info,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            alias};
    memory_type_index = static_cast<u32>(std::countr_zero(ptr_props.memoryTypeBits));
    // FIX-188: Intel Arc (#65) imports into cached host memory (uncached stalls the CPU).
    for (u32 i = 0; instance.IsIntel() && i < mem_props.memoryTypeCount; ++i) {
        if ((ptr_props.memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eHostCached)) {
            memory_type_index = i;
            break;
        }
    }
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, end - base,
                              memory_type_index};
    trace.Next(3);
    if (const VkResult forced = ForcedImportResult(), // FIX-SGT-258
        r = forced != VK_SUCCESS ? forced : d.vkAllocateMemory(device, &info, nullptr, &memory);
        r != VK_SUCCESS) {
        UnmapAlias()(alias);
        NoteImportRefused(r); // FIX-SGT-254
        return fail("import refused");
    }
    }
    imports_made.fetch_add(1, std::memory_order_relaxed);
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                              nullptr, handle_type};
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    buffer_info.size = end - base;
    buffer_info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT; // NAT-100: dispatch arguments
    VkBuffer buffer{};
    trace.Next(4);
    if (premade) {
        buffer = premade;
    } else if (d.vkCreateBuffer(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS ||
        d.vkBindBufferMemory(device, buffer, bind_memory ? bind_memory : memory, bind_offset) !=
            VK_SUCCESS) {
        if (buffer) {
            d.vkDestroyBuffer(device, buffer, nullptr);
        }
        d.vkFreeMemory(device, memory, nullptr);
        UnmapAlias()(alias);
        return fail("buffer over the import failed");
    }
    Native::DeadHandles::Born(buffer); // FEAT-SGT-079 (free13)
    VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr,
                                           buffer};
    trace.Next(5);
    const vk::DeviceAddress device_address = d.vkGetBufferDeviceAddress(device, &address_info);
    if (!device_address) {
        d.vkDestroyBuffer(device, buffer, nullptr);
        d.vkFreeMemory(device, memory, nullptr);
        UnmapAlias()(alias);
        return fail("no device address");
    }
    trace.Next(6);
    const auto vk_device = instance.GetDevice();
    const auto unmap_alias = UnmapAlias();
    std::shared_ptr<Buffer> wrapper;
    std::shared_ptr<ImportedViewLease> lease;
    try {
        wrapper = std::make_shared<Buffer>(instance, base, end - base, vk::Buffer{buffer});
        lease = std::make_shared<ImportedViewLease>(
            [vk_device, unmap_alias, memory, alias, owned = wrapper,
             keep = dmabuf_keep]() mutable {
                owned.reset();
                keep.clear();
                VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(vk_device, memory, nullptr);
                unmap_alias(alias);
            });
        const auto [it, inserted] = views.emplace(
            base, View{base, end, alias, memory, buffer, device_address, lease, wrapper});
        if (!inserted) throw std::bad_alloc{};
    } catch (...) {
        const bool wrapper_owns_buffer = bool(wrapper);
        const bool lease_owns_memory = bool(lease);
        wrapper.reset();
        lease.reset();
        if (!wrapper_owns_buffer) {
            Native::DeadHandles::Note(buffer); // PERF-GTS-375
            Native::BufferSizes::Forget(buffer); // PERF-SGT-020
            d.vkDestroyBuffer(device, buffer, nullptr);
        }
        if (!lease_owns_memory) {
            d.vkFreeMemory(device, memory, nullptr);
            unmap_alias(alias);
        }
        return fail("could not retain imported buffer");
    }
    MapPages(base, end, device_address);
    trace.Next(7);
    if (TrackParallelDirect()) direct_coherence.Add(this,base,end,
        bool(mem_props.memoryTypes[memory_type_index].propertyFlags & vk::MemoryPropertyFlagBits::eHostCoherent));
    Native::MemoCountNow(Native::MemoMoveImport); // FEAT-SGT-084
    imported_view_epoch.fetch_add(1, std::memory_order_acq_rel);
    imported_bytes += end - base;
    imported_coverage.Publish(base, end); // publish only the completed view and page table
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    if (views.size() <= 20 || views.size() % 100 == 0) {
        LOG_WARNING(Render_Vulkan, "D1: imported view {:#x}+{:#x} ({} views, {} MiB)", base,
                    end - base, views.size(), imported_bytes.load() >> 20);
    }
#endif
    return true;
#else
    return false;
#endif
}

bool DirectMemory::ForEachPart(VAddr address, u64 size,
                               const std::function<void(const Buffer&, u64, u64, u64)>& fn) const {
    std::scoped_lock lk{mutex};
    const VAddr end = address + size;
    for (VAddr cursor = address; cursor < end;) {
        auto it = views.upper_bound(cursor);
        if (it == views.begin()) {
            return false;
        }
        const View& view = std::prev(it)->second;
        if (cursor < view.begin || cursor >= view.end || !view.wrapper) {
            return false;
        }
        const u64 bytes = std::min(end, view.end) - cursor;
        fn(*view.wrapper, cursor - view.begin, cursor - address, bytes);
        cursor += bytes;
    }
    return true;
}

std::optional<std::vector<DirectMemory::LeasedPart>> DirectMemory::PlanLeasedParts(
    VAddr address, u64 size, u64 alignment, u64 size_alignment) const {
    std::scoped_lock lock{mutex};
    return PlanImportedParts<LeasedPart>(views, address, size, alignment, size_alignment,
        [](const View& view, u64 offset, u64 range_offset, u64 bytes) {
            return LeasedPart{view.wrapper->Handle(), offset, range_offset, bytes,
                              view.wrapper->SizeBytes(), view.lease};
        });
}

bool DirectMemory::RetireLeasesAfterSplice(std::vector<std::shared_ptr<void>>& leases, u64 tick, bool by_split) {
    if (!leases.empty() && tick == 0) return false;
    auto cleanup = import_cleanup;
    return RetireImportedLeases(leases,
        [&](auto callback) { scheduler.DeferPriorityOperationAt(tick, std::move(callback), 0, by_split); },
        [cleanup](auto held) {
            try {
                cleanup->Enqueue([held] {
                    // FEAT-SGT-079 (free14): the handle check's destroy site
                    Native::DeadHandles::Site site{"direct memory: imported view leases freed (their tick done)"};
                    held->clear();
                });
            } catch (...) {
                Native::DeadHandles::Site site{"direct memory: imported view leases freed (their tick done)"};
                held->clear(); // GPU is already complete here.
            }
        });
}

void DirectMemory::HoldNativeReleases() {
    std::scoped_lock lock{mutex};
    hold_native_releases = true;
}

bool DirectMemory::ReleaseHeldAfterSplice(u64 tick, bool stop_holding) {
    std::scoped_lock lock{mutex};
    const bool queued = RetireLeasesAfterSplice(held_native_releases, tick);
    if (queued && stop_holding) hold_native_releases = false;
    return queued;
}

void DirectMemory::ReleaseHeldAfterGpuIdle() {
    std::vector<std::shared_ptr<void>> held;
    {
        std::scoped_lock lock{mutex};
        hold_native_releases = false;
        held.swap(held_native_releases);
    }
    held.clear(); // GPU is idle; no view lock is held during driver destruction.
}

bool DirectMemory::TryForEachPart(
    VAddr address, u64 size, const std::function<bool()>& ready,
    const std::function<void(const Buffer&, u64, u64, u64)>& fn, PartOutcome* outcome) const {
    if (outcome) *outcome = PartOutcome::Invalid;
    if (address > ImportedPageCoverage<>::Limit ||
        size == 0 || size > ImportedPageCoverage<>::Limit - address) return false;
    std::unique_lock lock{mutex, std::try_to_lock};
    if (!lock.owns_lock()) { if (outcome) *outcome = PartOutcome::Busy; return false; }
    if (outcome) *outcome = PartOutcome::MissingCoverage;
    const VAddr end = address + size;
    // Two passes: a missing suffix must not leave a partially recorded copy.
    for (VAddr cursor = address; cursor < end;) {
        const auto it = views.upper_bound(cursor);
        if (it == views.begin()) return false;
        const View& view = std::prev(it)->second;
        if (cursor < view.begin || cursor >= view.end || !view.wrapper) return false;
        if (cursor == address && end <= view.end) {
            if (outcome) *outcome = PartOutcome::Covered;
            if (!ready()) return false;
            fn(*view.wrapper, address - view.begin, 0, size);
            return true;
        }
        cursor = std::min(end, view.end);
    }
    if (outcome) *outcome = PartOutcome::Covered;
    if (!ready()) return false;
    for (VAddr cursor = address; cursor < end;) {
        const View& view = std::prev(views.upper_bound(cursor))->second;
        const u64 bytes = std::min(end, view.end) - cursor;
        fn(*view.wrapper, cursor - view.begin, cursor - address, bytes);
        cursor += bytes;
    }
    return true;
}

// PERF-SGT-300 (SHADGT_WARM_SKIP_REFUSED=0: off): the mirror worker warms a mirror's range before
// copying it. A range in an allocation over 4 MiB was looked over with VirtualQuery up to 4 MiB
// (one call per run of equal page protections, each one scanning Wine's page table under its
// global virtual memory lock) and then left to the normal path, but nothing remembered it: the
// mirror stayed unready and the same walk ran again at every frame. In about two of five GT7
// replay passes under Proton, that thread spent 0.1-0.2 of a core in Wine's page table on the
// pre-replay screen or in the replay, and that part ran slower: 49-51 FPS instead of 54-60 on
// the screen, 34-39 instead of 39-45 in the replay. Such an allocation is now skipped until the
// guest mappings change.
static bool WarmSkipsRefused() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_WARM_SKIP_REFUSED");
        return !(env && env[0] == '0');
    }();
    return on;
}

void DirectMemory::WarmImported(VAddr address, u64 size) {
    // Speculative preparation must not wait behind another worker or the recorder.
    // Bound both driver calls and time spent holding the shared view mutex. Large
    // Windows allocations stay on the normal path: warming a tiny texture must
    // not eagerly pin hundreds of MiB of unrelated backing.
    constexpr u64 MaxWarmViewBytes = 4ull << 20;
    constexpr u32 MaxWarmImports = 8;
    if (size == 0 || size > (64ull << 20) || address > ImportedPageCoverage<>::Limit ||
        size > ImportedPageCoverage<>::Limit - address) {
        return;
    }
    std::unique_lock lock{mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        return;
    }
#ifdef RYTY_GPU
    const u64 mapping_generation = Core::RytyMemory::MappingGeneration();
    if (failed_generation != mapping_generation) {
        failed.clear();
        failed_generation = mapping_generation;
    }
    if (warm_refused_generation != mapping_generation) {
        warm_refused.clear();
        warm_refused_generation = mapping_generation;
    }
#endif
    const VAddr end = address + size;
    const auto started = std::chrono::steady_clock::now();
    const bool remember_declines = DmabufActive(instance);
    static std::unordered_map<VAddr, std::chrono::steady_clock::time_point> warm_declined;
    if (warm_declined.size() > 65536) warm_declined.clear();
    const auto decline = [&](VAddr at) {
        if (remember_declines) warm_declined[at] = started + std::chrono::seconds(5);
    };
    u32 imported = 0;
    for (VAddr page = address & ~(PageSize - 1); page < end;) {
        const auto failure = failed.upper_bound(page);
        if (failure != failed.begin() && page < std::prev(failure)->second) {
            return;
        }
        auto it = views.upper_bound(page);
        if (it != views.begin()) {
            const auto& view = std::prev(it)->second;
            if (page >= view.begin && page < view.end) {
                page = view.end;
                continue;
            }
        }
        if (imported >= MaxWarmImports ||
            std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(1)) {
            return;
        }
        if (const auto declined = remember_declines ? warm_declined.find(page) : warm_declined.end();
            declined != warm_declined.end()) {
            if (started < declined->second) return;
            warm_declined.erase(declined);
        }
        if (WarmSkipsRefused()) {
            const auto refused = warm_refused.upper_bound(page);
            if (refused != warm_refused.begin() && page < std::prev(refused)->second) {
                return;
            }
        }
        const VAddr base = GuestViewBase(page);
        const VAddr view_end = base ? GuestViewEnd(base, MaxWarmViewBytes) : 0;
        if (!base || view_end <= page || view_end - base > MaxWarmViewBytes) {
            decline(page);
            // PERF-SGT-300: the next visit stops here at once (a page past the view as well).
            if (base && view_end > page) {
                warm_refused[base] = view_end;
            } else {
                warm_refused[page] = page + PageSize;
            }
            return;
        }
        if (!ImportView(page, end)) {
            decline(page);
            return;
        }
        ++imported;
    }
}

bool DirectMemory::EnsureImported(VAddr address, u64 size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Import}; // DIAG-SGT-023
    Native::SlowCallTrace<9> trace{Native::trace_guest_hash_calls, "ensure-imported",
        {"pending-lock", "completion-query", "destroy-wrapper", "free-memory", "unmap-alias",
         "recent-cache", "view-mutex", "mapping-generation", "lookup-import"}};
    trace.Next(0, address, size);
    // Imported-view destruction is queued at OnUnmap to the scheduler's
    // GPU-gated background runner. Never drain old imports on a draw's bind path.
    // PERF-GT7-129 (port): this already keeps view releases off the recorder, always, so
    // shadgt7's switch for it (SHADGT_D1_ASYNC_RELEASE) is gone. PERF-GT7-002 (port): its
    // per-thread memo of imported ranges is imported_coverage below, which needs no lock.
    if (address > ImportedPageCoverage<>::Limit ||
        size > ImportedPageCoverage<>::Limit - address) return false;
    if (ImportsRefused()) return false; // FIX-SGT-254: nothing is imported, nothing to look up
    const VAddr end = address + size;
    trace.Next(5);
#ifndef NDEBUG
    static thread_local u64 coverage_hits{}, coverage_misses{};
#endif
    if (imported_coverage.Covers(address, size)) {
#ifndef NDEBUG
        if ((++coverage_hits & 65535) == 0) {
            LOG_INFO(Render_Vulkan,
                     "IMPORT-COVERAGE: {} completed-range hits without view lock, {} misses",
                     coverage_hits, coverage_misses);
        }
#endif
        return true;
    }
#ifndef NDEBUG
    ++coverage_misses;
#endif
    Native::LockTime::NoteFreeRead(Native::LockTime::FreeImportWork); // FEAT-SGT-079 (free2): past the lock-free coverage
    trace.Next(6);
    std::scoped_lock lk{mutex};
#ifdef RYTY_GPU
    // OnUnmap is reported before the host remap. A lookup during that window can
    // fail, so discard negative results after the completed mapping is reported too.
    trace.Next(7);
    const u64 mapping_generation = Core::RytyMemory::MappingGeneration();
    if (failed_generation != mapping_generation) {
        failed.clear();
        failed_generation = mapping_generation;
    }
#endif
    trace.Next(8);
    for (VAddr page = address & ~(PageSize - 1); page < end;) {
        // The bitmap skips already imported prefixes even when a later view in
        // the request is missing. Retry each missing view through the old path.
        if (const auto missing = imported_coverage.FirstMissing(page, end - page)) {
            page = *missing;
            if (page >= end) break;
        }
        // A failed view is retried by many draws (and again by the gather fallback).
        // Its bounds are already known: avoid querying Windows for its base each time.
        const auto failure = failed.upper_bound(page);
        if (failure != failed.begin() && page < std::prev(failure)->second) {
            return false;
        }
        auto it = views.upper_bound(page);
        if (it != views.begin()) {
            const auto& view = std::prev(it)->second;
            if (page >= view.begin && page < view.end) {
                page = view.end;
                continue;
            }
        }
        if (!ImportView(page, end)) {
            return false;
        }
    }
    return true;
}

void DirectMemory::OnUnmap(VAddr address, u64 size) {
    std::unique_lock lk{mutex};
    imported_view_epoch.fetch_add(1, std::memory_order_acq_rel);
    {
    auto invalidate_coverage = imported_coverage.Invalidate();
    const VAddr end = address + size;
    if (TrackParallelDirect()) direct_coherence.Remove(this,address,end);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    const u64 tick = scheduler.CurrentTick();
#endif
    OnUnmapImportedViews(views, address, end, held_native_releases, hold_native_releases,
        [&](View& view) {
        Native::DeadHandles::Retiring(u64(view.buffer), Native::DeadHandles::DeadBuffer,
                                      "direct memory: an imported view unmapped (OnUnmap)", view.begin,
                                      view.end); // FEAT-SGT-079 (free14)
        imported_coverage.Clear(view.begin, view.end);
        UnmapPages(view.begin, view.end);
        imported_bytes -= view.end - view.begin;
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        // DIAG-132: views dropped while GPU work may still read them.
        static std::atomic<u32> dropped{};
        if (const u32 n = ++dropped; n <= 40 || n % 100 == 0) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-132: view {:#x}+{:#x} dropped (unmap {:#x}+{:#x}, tick {}, GPU at "
                        "{}, {} dropped)",
                        view.begin, view.end - view.begin, address, size, tick,
                        scheduler.CurrentTick(), n);
        }
#endif
        }, [&](auto& held) { RetireLeasesAfterSplice(held, scheduler.CurrentTick()); });
    // FIX-SGT-014: span views over the unmapped memory go the same way (leased until the GPU
    // work recorded so far is done).
    bool spans_dropped = false;
    for (auto it = span_views.begin(); it != span_views.end();) {
        if (it->second.begin < end && it->second.end > address) {
            Native::DeadHandles::Retiring(u64(it->second.buffer), Native::DeadHandles::DeadBuffer,
                                          "direct memory: a span view unmapped (OnUnmap)", it->second.begin,
                                          it->second.end); // FEAT-SGT-079 (free14)
            held_native_releases.push_back(std::move(it->second.lease));
            it = span_views.erase(it);
            spans_dropped = true;
        } else {
            ++it;
        }
    }
    if (spans_dropped && !hold_native_releases) {
        RetireLeasesAfterSplice(held_native_releases, scheduler.CurrentTick());
    }
    std::erase_if(span_refused, [&](const auto& refused_range) { // FIX-SGT-191
        return refused_range.first < end && refused_range.second.first > address;
    });
    // Even a partial unmap can replace part of a failed view with importable memory.
    std::erase_if(failed, [&](const auto& view) {
        return view.first < end && (view.second > address || view.first >= address);
    });
    }
    // Invalidate the GPU page table and coverage before publishing releases.
    // The runner waits for its captured CurrentTick before invoking callbacks;
    // a later tick is conservative if the recorder advanced during this unmap.
    // On queue failure the owners remain in held_native_releases until a later
    // successful retirement or GPU-idle teardown.
}

bool DirectMemory::ViewsOver(VAddr address, u64 size) {
    std::scoped_lock lk{mutex};
    const VAddr end = address + std::max<u64>(size, 1);
    std::erase_if(failed, [&](const auto& view) { return view.first < end && view.second > address; });
    auto it = views.upper_bound(address);
    if (it != views.begin() && std::prev(it)->second.end > address) {
        return true;
    }
    return it != views.end() && it->first < end;
}

// FIX-205: views dropped at an unmap are leased (ImportedViewLease) and, in native mode, held in
// held_native_releases until the native list that may use them is spliced
// (HoldNativeReleases / ReleaseHeldAfterSplice). The static pair below is kept for callers of the
// earlier interface; the leases already give them the same guarantee.
void DirectMemory::HoldReleasesForSplice() {}

void DirectMemory::ReleaseHeldAfter(u64) {}

DirectMemory::Stats DirectMemory::GetStats() const {
    std::scoped_lock lk{mutex};
    return {views.size(), imported_bytes.load(), failed_count.load()};
}

void DirectMemory::Release(View& view) {
    view.wrapper.reset();
    view.lease.reset();
}

} // namespace VideoCore
