// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/gpu_markers.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/memory.h"
#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan::GpuMarkers {

bool g_on = false;

namespace {

// DIAG-SGT-473: the last 131072 draws and dispatches: at GT7's ~20,000 a second, about 6 s, more
// than the watchdog's first warning needs (5 s after the GPU stopped). 1 MiB of GPU-written
// markers, 12 MiB of what each one was.
constexpr u32 SlotCount = 1u << 17;
constexpr u32 ProgramCount = 5; // a draw's stages in GetStages() order; a dispatch uses the first

struct Desc {
    Kind kind{};
    u64 frame{}, key{}, detail{};
    std::array<u64, ProgramCount> programs{};
    bool async{};
};
struct Entry {
    std::atomic<u32> id{};
    Desc d;
};

std::unique_ptr<Entry[]> g_entries;

// DIAG-SGT-474: the inputs of the last 16384 (the stuck work is among the last ~1000 recorded).
constexpr u32 InputSlotCount = 1u << 14;
struct InputEntry {
    std::atomic<u32> id{};
    DrawInputs in;
};
std::unique_ptr<InputEntry[]> g_inputs;
std::atomic<u64> g_draws{}, g_draws_without_ranges{}, g_indexed_without_indices{};
std::atomic<u32> g_sequence{};
vk::Buffer g_buffer{};
vk::DeviceMemory g_memory{};
const volatile u32* g_markers{}; // two words a slot: the id at its start, the id at its end
std::atomic<u32> g_stall_reports{}; // each stall's first warning, the first 8 stalls
std::atomic_flag g_lost_reported = ATOMIC_FLAG_INIT;

std::string Describe(u32 id, const Desc& e) {
    static constexpr const char* draw_stages[ProgramCount] = {"fs", "hs", "ds", "vs", "gs"};
    std::string text;
    switch (e.kind) {
    case Kind::Draw:
        text = fmt::format("#{} frame {} draw, pipeline {:#018x}, {} indices x {} instances", id,
                           e.frame, e.key, u32(e.detail), u32(e.detail >> 32));
        for (u32 i = 0; i < ProgramCount; ++i) {
            if (e.programs[i]) text += fmt::format(", {} {:#x}", draw_stages[i], e.programs[i]);
        }
        break;
    case Kind::Dispatch:
    case Kind::DispatchIndirect:
        text = fmt::format("#{} frame {} {}, cs {:#x}", id, e.frame,
                           e.kind == Kind::Dispatch ? "dispatch" : "indirect dispatch",
                           e.programs[0]);
        if (e.kind == Kind::Dispatch) {
            text += fmt::format(", {}x{}x{} groups", e.detail & 0x1fffff, (e.detail >> 21) & 0x1fffff,
                                e.detail >> 42);
        }
        break;
    case Kind::Command: // DIAG-GT7-300
        text = fmt::format("#{} {} at {}:{}, {:#x} {:#x} {:#x} {:#x} {:#x}", id,
                           reinterpret_cast<const char*>(e.frame),
                           reinterpret_cast<const char*>(e.key), e.detail, e.programs[0],
                           e.programs[1], e.programs[2], e.programs[3], e.programs[4]);
        break;
    default:
        text = fmt::format("#{} (unknown kind)", id);
        break;
    }
    return text;
}

// DIAG-GT7-300: a copy, clear, fill, blit or the renderer's own dispatch.
u32 BeginCommand(const CmdBuf& cmd, const char* what, const std::source_location& where,
                 const std::array<u64, 5>& values) {
    u32 id = g_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    if (id == 0) id = g_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    Entry& e = g_entries[id % SlotCount];
    e.id.store(0, std::memory_order_release);
    e.d.kind = Kind::Command;
    e.d.frame = reinterpret_cast<u64>(what);
    e.d.key = reinterpret_cast<u64>(where.file_name());
    e.d.detail = where.line();
    e.d.programs = values;
    e.d.async = t_async;
    e.id.store(id, std::memory_order_release);
    const vk::Buffer buffer = g_buffer;
    const vk::DeviceSize offset = vk::DeviceSize{id % SlotCount} * 2 * sizeof(u32);
    cmd.Invoke([buffer, offset, id](vk::CommandBuffer c) {
        c.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, buffer, offset, id);
    });
    return id;
}

void EndCommand(const CmdBuf& cmd, u32 id) {
    End(cmd, id);
}

// A copy of a slot's description, if it still holds `id` (the recorders may be overwriting it).
bool Read(u32 id, Desc& out) {
    const Entry& e = g_entries[id % SlotCount];
    if (e.id.load(std::memory_order_acquire) != id) return false;
    out = e.d;
    return e.id.load(std::memory_order_acquire) == id;
}

bool ReadInputs(u32 id, DrawInputs& out) {
    const InputEntry& e = g_inputs[id % InputSlotCount];
    if (e.id.load(std::memory_order_acquire) != id) return false;
    out = e.in;
    return e.id.load(std::memory_order_acquire) == id;
}

const char* BoundName(u8 bound) {
    static constexpr const char* names[] = {"in place", "region", "mirror", "near mirror",
                                            "nowhere", "?"};
    return names[std::min<u8>(bound, 5)];
}

#ifdef RYTY_GPU // FIX-SGT-478
// Why a guarded read failed: page tracking (the renderer's own protection), or not the game's.
const char* Unreadable(u64 base, u64 size) {
    if (Core::RytyMemory::TrackingMadeUnreadable(base)) return "protected by page tracking";
    if (!Core::RytyMemory::IsGuestReadable(base, size)) return "not mapped or not readable";
    return "the read faulted";
}
#endif

// DIAG-SGT-474: the work's inputs as noted when it was recorded.
void LogInputs(const DrawInputs& in) {
    if (in.index_size || in.viewport[2] != 0.0f || in.width || in.indirect) {
        LOG_CRITICAL(Render_Vulkan,
                     "DIAG-SGT-474:     {}{} vertex offset {} instance offset {}, viewport {}/{} "
                     "{}x{}, scissor {}/{} {}x{}, target {}x{}",
                     in.indirect ? "indirect (counts from GPU memory), " : "",
                     in.index_size ? fmt::format("{}-bit indices{},", in.index_size * 8,
                                                 in.quads ? " (quads expanded)" : "")
                                   : std::string{"not indexed,"},
                     in.vertex_offset, in.instance_offset, in.viewport[0], in.viewport[1],
                     in.viewport[2], in.viewport[3], in.scissor[0], in.scissor[1], in.scissor[2],
                     in.scissor[3], in.width, in.height);
    }
    if (in.count == 0) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:     no ranges noted");
    }
    // Shader::SwStage order, as Describe's draw_stages.
    static constexpr const char* stages[] = {"fs", "hs", "ds", "vs", "gs", "cs"};
    for (u32 i = 0; i < in.count; ++i) {
        const auto& r = in.ranges[i];
        std::string what;
        switch (r.kind) {
        case 'i':
            what = "indices";
            break;
        case 'v':
            what = fmt::format("vertex binding {}, stride {}{}", r.stage, r.stride,
                               r.flag ? ", per instance" : "");
            break;
        default:
            what = fmt::format("{} buffer {}{}", r.stage < 6 ? stages[r.stage] : "?", r.stride,
                               r.flag ? " (written)" : "");
            break;
        }
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:     {} {:#x}+{:#x}{}", what, r.base, r.size,
                     r.bound < 5 ? fmt::format(" ({})", BoundName(r.bound)) : std::string{});
    }
    if (in.dropped) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:     ... and {} more ranges", in.dropped);
    }
}

// DIAG-SGT-474: the inputs as memory holds them now (the game may have rewritten them since).
void LogMemoryNow(const DrawInputs& in) {
#ifdef RYTY_GPU
    u64 lowest = ~0ull, highest = 0, restarts = 0;
    bool have_indices = false;
    for (u32 i = 0; i < in.count; ++i) {
        const auto& r = in.ranges[i];
        if (r.kind != 'i' || !in.index_size || r.base == 0) continue;
        std::vector<u8> bytes(std::min<u64>(r.size, 16u << 20));
        if (!Core::RytyMemory::GuardedCopy(bytes.data(), reinterpret_cast<const void*>(r.base),
                                           bytes.size())) {
            LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:   now: the indices at {:#x}: {}", r.base,
                         Unreadable(r.base, bytes.size()));
            continue;
        }
        const u64 count = bytes.size() / in.index_size;
        const u64 restart = in.index_size == 2 ? 0xffff : 0xffffffffull;
        for (u64 k = 0; k < count; ++k) {
            u32 value = 0;
            std::memcpy(&value, bytes.data() + k * in.index_size, in.index_size);
            if (value == restart) {
                ++restarts;
                continue;
            }
            lowest = std::min<u64>(lowest, value);
            highest = std::max<u64>(highest, value);
        }
        have_indices = true;
        LOG_CRITICAL(Render_Vulkan,
                     "DIAG-SGT-474:   now: {} indices, lowest {}, highest {}, {} all-ones (restart)",
                     count, lowest == ~0ull ? 0 : lowest, highest, restarts);
    }
    for (u32 i = 0; i < in.count; ++i) {
        const auto& r = in.ranges[i];
        if (r.kind == 'i' || r.base == 0) continue;
        std::array<u32, 8> head{};
        const u64 length = std::min<u64>(r.size, sizeof(head));
        const bool readable = length != 0 && Core::RytyMemory::GuardedCopy(
            head.data(), reinterpret_cast<const void*>(r.base), length);
        std::string records;
        if (r.kind == 'v' && r.stride) {
            const u64 have = r.size / r.stride;
            records = fmt::format(", {} records", have);
            // A binding read per instance has as many records as instances, not vertices.
            const u64 reach = highest + u64(std::max(in.vertex_offset, 0));
            if (have_indices && !r.flag && reach >= have) {
                records += fmt::format(" (highest index + vertex offset = {} is past them)", reach);
            }
        }
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:   now: {} {:#x}{}: {}",
                     r.kind == 'v' ? fmt::format("vertex binding {}", r.stage)
                                   : fmt::format("buffer {}", r.stride),
                     r.base, records,
                     readable ? fmt::format("{:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
                                            head[0], head[1], head[2], head[3], head[4], head[5],
                                            head[6], head[7])
                     : length == 0 ? std::string{"empty (size 0)"}
                                   : std::string{Unreadable(r.base, length)});
    }
#endif
}

} // namespace

DrawInputs& Inputs() {
    static thread_local DrawInputs inputs;
    return inputs;
}

// 1 = on; 2 = on, with one report 60 s after start, to check the markers on a working GPU.
static int Mode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_GPU_MARKERS");
        return env && (env[0] == '1' || env[0] == '2') && env[1] == '\0' ? env[0] - '0' : 0;
    }();
    return mode;
}

bool Requested() {
    return Mode() != 0;
}

void Tick() {
    static u32 seconds = 0;
    static bool done = false;
    if (!g_on || Mode() != 2 || done || ++seconds < 60) return;
    done = true;
    Report(false, "self-test, 60 s after start (most should have finished)");
}

void Setup(const Instance& instance, bool coherent) {
    const vk::Device device = instance.GetDevice();
    const vk::DeviceSize size = vk::DeviceSize{SlotCount} * 2 * sizeof(u32);
    auto [buffer_result, buffer] = device.createBuffer(vk::BufferCreateInfo{
        .size = size,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
    });
    if (buffer_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "DIAG-SGT-473: GPU markers off: no buffer ({})",
                  vk::to_string(buffer_result));
        return;
    }
    const auto requirements = device.getBufferMemoryRequirements(buffer);
    const auto memory = instance.GetPhysicalDevice().getMemoryProperties();
    using F = vk::MemoryPropertyFlagBits;
    const vk::MemoryPropertyFlags host = F::eHostVisible | F::eHostCoherent;
    const vk::MemoryPropertyFlags uncached = F::eDeviceCoherentAMD | F::eDeviceUncachedAMD;
    // Best first: host memory the GPU writes past its caches, then any host-coherent memory
    // outside video memory, then any host-coherent memory.
    u32 type = ~0u;
    int best = -1;
    for (u32 i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(requirements.memoryTypeBits & (1u << i))) continue;
        const auto flags = memory.memoryTypes[i].propertyFlags;
        if ((flags & host) != host) continue;
        const bool is_uncached = (flags & uncached) == uncached;
        if (is_uncached && !coherent) continue;
        const int score = (is_uncached ? 2 : 0) + (flags & F::eDeviceLocal ? 0 : 1);
        if (score > best) {
            best = score;
            type = i;
        }
    }
    if (type == ~0u) {
        device.destroyBuffer(buffer);
        LOG_ERROR(Render_Vulkan, "DIAG-SGT-473: GPU markers off: no host-coherent memory type");
        return;
    }
    auto [memory_result, device_memory] = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = type,
    });
    if (memory_result != vk::Result::eSuccess) {
        device.destroyBuffer(buffer);
        LOG_ERROR(Render_Vulkan, "DIAG-SGT-473: GPU markers off: no memory ({})",
                  vk::to_string(memory_result));
        return;
    }
    void* mapped = nullptr;
    if (device.bindBufferMemory(buffer, device_memory, 0) != vk::Result::eSuccess ||
        device.mapMemory(device_memory, 0, VK_WHOLE_SIZE, {}, &mapped) != vk::Result::eSuccess ||
        !mapped) {
        device.destroyBuffer(buffer);
        device.freeMemory(device_memory);
        LOG_ERROR(Render_Vulkan, "DIAG-SGT-473: GPU markers off: the buffer could not be mapped");
        return;
    }
    std::memset(mapped, 0, size);
    g_entries = std::make_unique<Entry[]>(SlotCount);
    g_inputs = std::make_unique<InputEntry[]>(InputSlotCount); // DIAG-SGT-474
    g_buffer = buffer;
    g_memory = device_memory;
    g_markers = static_cast<const volatile u32*>(mapped);
    g_on = true;
    g_command_marks = {BeginCommand, EndCommand}; // DIAG-GT7-300
    const auto flags = memory.memoryTypes[type].propertyFlags;
    LOG_WARNING(Render_Vulkan,
                "DIAG-SGT-473: GPU markers on: each draw and dispatch writes one before and one "
                "after it (memory type {}{}{})",
                type, (flags & uncached) == uncached ? ", written past the GPU's caches" : "",
                flags & F::eDeviceLocal ? ", in video memory" : "");
}

u32 Begin(CmdBuf cmd, Kind kind, u64 frame, u64 pipeline_key,
          std::span<const Shader::Info* const> programs, u64 detail) {
    u32 id = g_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    if (id == 0) id = g_sequence.fetch_add(1, std::memory_order_relaxed) + 1; // 0 means none
    Entry& e = g_entries[id % SlotCount];
    e.id.store(0, std::memory_order_release);
    e.d.kind = kind;
    e.d.frame = frame;
    e.d.key = pipeline_key;
    e.d.detail = detail;
    e.d.async = t_async;
    for (u32 i = 0; i < ProgramCount; ++i) {
        e.d.programs[i] = i < programs.size() && programs[i] ? programs[i]->pgm_hash : 0;
    }
    e.id.store(id, std::memory_order_release);
    // DIAG-SGT-474: this thread's notes go with the marker, and start again for the next work.
    DrawInputs& noted = Inputs();
    InputEntry& in = g_inputs[id % InputSlotCount];
    in.id.store(0, std::memory_order_release);
    in.in = noted;
    in.id.store(id, std::memory_order_release);
    if (kind == Kind::Draw) { // the self-test's count of draws the notes missed
        g_draws.fetch_add(1, std::memory_order_relaxed);
        if (noted.count == 0) g_draws_without_ranges.fetch_add(1, std::memory_order_relaxed);
        if (noted.index_size && std::ranges::none_of(noted.ranges.begin(),
                                                     noted.ranges.begin() + noted.count,
                                                     [](const auto& r) { return r.kind == 'i'; })) {
            g_indexed_without_indices.fetch_add(1, std::memory_order_relaxed);
        }
    }
    noted = DrawInputs{};
    const vk::Buffer buffer = g_buffer;
    const vk::DeviceSize offset = vk::DeviceSize{id % SlotCount} * 2 * sizeof(u32);
    cmd.Invoke([buffer, offset, id](vk::CommandBuffer c) {
        c.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, buffer, offset, id);
    });
    return id;
}

void End(CmdBuf cmd, u32 id) {
    if (id == 0) return;
    const vk::Buffer buffer = g_buffer;
    const vk::DeviceSize offset = vk::DeviceSize{id % SlotCount} * 2 * sizeof(u32) + sizeof(u32);
    cmd.Invoke([buffer, offset, id](vk::CommandBuffer c) {
        c.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eBottomOfPipe, buffer, offset, id);
    });
}

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

u32 Newest() {
    return g_sequence.load(std::memory_order_acquire);
}

void Report(bool device_lost, const char* note) {
    if (!g_on) return;
    if (!note && (device_lost ? g_lost_reported.test_and_set() : g_stall_reports.fetch_add(1) >= 8)) {
        return;
    }
    const char* why = note ? note : device_lost ? "the device was lost" : "the GPU has stalled for 5 s";
    const u32 newest = g_sequence.load(std::memory_order_acquire);
    const u32 span = std::min(newest, SlotCount - 1);
    struct Started {
        u32 id;
        Desc entry;
    };
    std::vector<Started> unfinished;
    // PERF-GT7-332: never started although later work finished: the compute queue's list that hangs.
    std::vector<Started> overtaken;
    u32 unfinished_count = 0, not_started = 0, last_finished = 0;
    Desc last_finished_entry{};
    for (u32 back = 0; back < span; ++back) {
        const u32 id = newest - back;
        const u32 slot = id % SlotCount;
        const u32 began = g_markers[slot * 2], ended = g_markers[slot * 2 + 1];
        if (ended == id) {
            if (!last_finished) {
                last_finished = id;
                if (!Read(id, last_finished_entry)) last_finished_entry.kind = Kind{};
            }
            continue;
        }
        if (began != id) {
            if (!last_finished) ++not_started;
            else if (Started waiting{.id = id}; overtaken.size() < 4096 && Read(id, waiting.entry)) {
                overtaken.push_back(waiting);
            }
            continue;
        }
        ++unfinished_count;
        Started started{.id = id};
        if (Read(id, started.entry)) unfinished.push_back(started);
    }
    LOG_CRITICAL(Render_Vulkan,
                 "DIAG-SGT-473: {}: of the last {} draws and dispatches recorded, the GPU started "
                 "{} without finishing them; {} recorded after the last one it finished were not "
                 "started (or not submitted)",
                 why, span, unfinished_count, not_started);
    if (const auto tell = g_tell_async.load()) tell();
    TellBindings();
    for (u32 back = 0, shown = 0; back < span && shown < 60; ++back) {
        const u32 id = newest - back;
        if (Desc d; Read(id, d) && d.async) {
            ++shown;
            LOG_CRITICAL(Render_Vulkan, "PERF-GT7-332:   compute queue, {}: {}",
                         g_markers[id % SlotCount * 2 + 1] == id ? "finished"
                         : g_markers[id % SlotCount * 2] == id   ? "STARTED"
                                                                 : "not started",
                         Describe(id, d));
        }
    }
    std::ranges::sort(overtaken, {}, &Started::id);
    for (size_t i = 0; i < overtaken.size() && i < 40; ++i) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   never started ({} such): {}", overtaken.size(),
                     Describe(overtaken[i].id, overtaken[i].entry));
        if (DrawInputs inputs; i < 4 && ReadInputs(overtaken[i].id, inputs)) LogInputs(inputs);
    }
    // DIAG-GT7-300: what was recorded after the last one finished.
    for (u32 i = 1; last_finished && i <= 12 && last_finished + i <= newest; ++i) {
        Desc d;
        if (Read(last_finished + i, d)) {
            LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   recorded later: {}",
                         Describe(last_finished + i, d));
        }
    }
    // Oldest first: the oldest one the GPU started and never finished is the likeliest to hold
    // the rest up (later ones may only be waiting for it).
    std::ranges::sort(unfinished, {}, &Started::id);
    // DIAG-SGT-474: the guest memory of one of them is read last, after every other line is out.
    DrawInputs memory_of{};
    bool read_memory = false;
    constexpr size_t Shown = 24;
    for (size_t i = 0; i < unfinished.size() && i < Shown; ++i) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   started, not finished: {}",
                     Describe(unfinished[i].id, unfinished[i].entry));
        DrawInputs inputs; // DIAG-SGT-474: what the first few read
        if (i < 4 && ReadInputs(unfinished[i].id, inputs)) {
            LogInputs(inputs);
            if (i == 0) {
                memory_of = inputs;
                read_memory = true;
            }
        }
    }
    if (unfinished.size() > Shown) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   ... and {} more started, not finished",
                     unfinished.size() - Shown);
    }
    if (last_finished) {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   last finished: {}",
                     last_finished_entry.kind != Kind{} ? Describe(last_finished, last_finished_entry)
                                                        : fmt::format("#{}", last_finished));
        DrawInputs inputs;
        if (ReadInputs(last_finished, inputs)) LogInputs(inputs); // DIAG-SGT-474
    } else {
        LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-473:   none of them finished");
    }
    if (note && last_finished) {
        // DIAG-SGT-474 self-test: how many draws the notes missed, and the notes of a recent large
        // draw (its memory read too) and a recent dispatch, finished ones.
        LOG_CRITICAL(Render_Vulkan,
                     "DIAG-SGT-474: {} draws marked so far; {} with no ranges noted, {} indexed "
                     "with no index range",
                     g_draws.load(), g_draws_without_ranges.load(),
                     g_indexed_without_indices.load());
        bool draw_shown = false, dispatch_shown = false;
        for (u32 back = 0; back < InputSlotCount && (!draw_shown || !dispatch_shown); ++back) {
            const u32 id = last_finished - back;
            Desc d;
            DrawInputs inputs;
            if (id == 0 || !Read(id, d) || !ReadInputs(id, inputs)) continue;
            const bool large_draw = d.kind == Kind::Draw && u32(d.detail) >= 1000 &&
                                    inputs.index_size != 0;
            const bool dispatch = d.kind != Kind::Draw;
            if ((large_draw && !draw_shown) || (dispatch && !dispatch_shown)) {
                LOG_CRITICAL(Render_Vulkan, "DIAG-SGT-474:   sample: {}", Describe(id, d));
                LogInputs(inputs);
                if (large_draw) {
                    draw_shown = true;
                    memory_of = inputs;
                    read_memory = true;
                } else {
                    dispatch_shown = true;
                }
            }
        }
    }
    if (read_memory) LogMemoryNow(memory_of);
}

namespace {
struct Binding {
    u64 base, size, object;
    s64 ms;
    u32 object_type;
    bool bound, internal;
};
constexpr size_t BindingCount = 1u << 20;
std::mutex g_bindings_mutex;
std::vector<Binding> g_bindings;
size_t g_next_binding = 0;

VKAPI_ATTR vk::Bool32 VKAPI_CALL AddressCallback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT, vk::DebugUtilsMessageTypeFlagsEXT,
    const vk::DebugUtilsMessengerCallbackDataEXT* data, void*) {
    for (auto* next = static_cast<const vk::BaseInStructure*>(data->pNext); next;
         next = next->pNext) {
        if (next->sType != vk::StructureType::eDeviceAddressBindingCallbackDataEXT) continue;
        const auto& report =
            *reinterpret_cast<const vk::DeviceAddressBindingCallbackDataEXT*>(next);
        Binding entry{report.baseAddress, report.size, 0, NowMs(), 0,
                      report.bindingType == vk::DeviceAddressBindingTypeEXT::eBind,
                      bool(report.flags & vk::DeviceAddressBindingFlagBitsEXT::eInternalObject)};
        if (data->objectCount) {
            entry.object = data->pObjects[0].objectHandle;
            entry.object_type = static_cast<u32>(data->pObjects[0].objectType);
        }
        std::scoped_lock lock{g_bindings_mutex};
        if (g_bindings.size() < BindingCount) {
            g_bindings.push_back(entry);
        } else {
            g_bindings[g_next_binding++ % BindingCount] = entry;
        }
    }
    return false;
}
} // namespace

void ListenToAddresses(vk::Instance instance) {
    const auto [result, messenger] =
        instance.createDebugUtilsMessengerEXT(vk::DebugUtilsMessengerCreateInfoEXT{
            .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                               vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
            .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eDeviceAddressBinding,
            .pfnUserCallback = AddressCallback,
        });
    LOG_WARNING(Render_Vulkan, "DIAG-GT7-300: GPU address reports: {}", vk::to_string(result));
}

void TellBindings() {
    std::scoped_lock lock{g_bindings_mutex};
    const s64 now = NowMs();
    const size_t count = g_bindings.size();
    for (size_t back = 0; back < std::min<size_t>(count, 40); ++back) {
        const size_t at = count < BindingCount ? count - 1 - back : (g_next_binding - 1 - back) % BindingCount;
        const Binding& b = g_bindings[at];
        LOG_WARNING(Render_Vulkan, "PERF-GT7-332:   memory {} {} ms ago: {:#x}+{:#x} {}{}", b.bound ? "bound" : "freed",
                    now - b.ms, b.base, b.size, vk::to_string(static_cast<vk::ObjectType>(b.object_type)),
                    b.internal ? " (the driver's own)" : "");
    }
}

void ReportAddress(u64 address) {
    std::scoped_lock lock{g_bindings_mutex};
    const s64 now = NowMs();
    const size_t count = g_bindings.size();
    const auto log = [&](const char* what, const Binding& b) {
        LOG_CRITICAL(Render_Vulkan,
                     "DIAG-GT7-300:   {} {:.3f} s ago: {} {:#x}+{:#x}, {} {:#x}{}", what,
                     double(now - b.ms) / 1000.0, b.bound ? "bound" : "unbound", b.base, b.size,
                     vk::to_string(static_cast<vk::ObjectType>(b.object_type)), b.object,
                     b.internal ? " (internal)" : "");
    };
    LOG_CRITICAL(Render_Vulkan, "DIAG-GT7-300: {:#x}, among {} address reports:", address, count);
    u32 shown = 0;
    const Binding *below = nullptr, *above = nullptr;
    for (size_t back = 0; back < count; ++back) {
        const size_t at = count < BindingCount ? count - 1 - back
                                               : (g_next_binding - 1 - back) % BindingCount;
        const Binding& b = g_bindings[at];
        if (address >= b.base && address - b.base < b.size) {
            if (shown++ < 16) log("held it", b);
        } else if (b.base <= address) {
            if (!below || b.base > below->base) below = &b;
        } else if (!above || b.base < above->base) {
            above = &b;
        }
    }
    if (below) log("next below", *below);
    if (above) log("next above", *above);
}

} // namespace Vulkan::GpuMarkers
