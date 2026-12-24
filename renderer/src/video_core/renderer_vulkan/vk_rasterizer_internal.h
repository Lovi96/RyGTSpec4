// REFACTOR-SGT-308: private to the vk_rasterizer*.cpp files (not vk_rasterizer_native*). The
// includes and the file-local helpers those files share, moved here from vk_rasterizer.cpp; what
// was in an anonymous namespace there is in RasterizerShared, and its functions and variables are
// inline so every file uses one instance of each.
#pragma once

#include "ryty_gpu/native/ordered_timing.h"
#include "common/debug_environment.h"
#include "common/game_title.h"
#include "common/geometry_trace.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif
#include <filesystem>
#include <array>
#include <map>
#include <mutex>
#include <deque>
#include <fstream>
#include <optional>
#include <xxhash.h>
#include <unordered_map>
#include <unordered_set>
#include <boost/container/small_vector.hpp>
#include <fmt/ranges.h>
#include "common/debug.h"
#include "common/mapping_writeback_gate.h"
#include "common/diagnostics.h"
#include "common/path_util.h"
#include "common/perf_monitor.h"
#include "ryty_gpu/native/slow_call_trace.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/guest_hash.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderdoc.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/depth_min_offset.h"
#include "video_core/renderer_vulkan/vk_ui_hires.h"
#include "video_core/renderer_vulkan/depth_attachment.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/resource_binding.h"
#include "video_core/renderer_vulkan/stencil_reference.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "shader_recompiler/direct_learning.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/pipeline_owner.h"
#include "video_core/renderer_vulkan/draw_selection_identity.h"
#include "video_core/renderer_vulkan/native_fence_batch.h"
#include "common/elf_info.h"
#ifdef RYTY_GPU
#include "ryty_gpu/native/image_registry.h"
#include "ryty_gpu/native/shadow.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#endif
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_descriptor.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_ghost.h"
#endif

namespace Vulkan {

#ifdef RYTY_GPU
bool RytyGtsInRace();
bool RytyGtsMenuCaptureAvailable(); // ryty_game_patch.cpp
#endif

/// Copies guest memory for a diagnostic; false where it is not readable. Ryty's guarded copy
/// (the game may have released the memory), or the emulator's own mapping check first.
inline bool ReadGuestMemory(void* dest, VAddr address, u64 size) {
#ifdef RYTY_GPU
    return Core::RytyMemory::GuardedCopy(dest, reinterpret_cast<const void*>(address), size);
#else
    auto* memory = Core::Memory::Instance();
    for (VAddr at = address; at < address + size;) {
        const VAddr area_end = memory->MappedAreaEnd(at, address + size);
        if (area_end <= at) {
            return false;
        }
        at = area_end;
    }
    std::memcpy(dest, reinterpret_cast<const void*>(address), size);
    return true;
#endif
}
inline namespace RasterizerShared {

/// FIX-SGT-115: set while the command thread selects a pipeline ahead. The recorder binds such a
/// selection's flattened buffers without their sources (PERF-061, InstallDrawStages), so no word
/// the walks read is copied again (FlatSourcesMayChange).
inline thread_local bool t_selecting_ahead = false;
} // namespace RasterizerShared


// FIX-111: set while PrepareBuffersAhead only asks IsComputeImageCopy/MetaClear/ImageClear.
inline thread_local bool t_special_dry_run = false;

// PERF-039: the per-draw history behind DIAG-041/043 (the thumbnail investigation) and the
// empty-binding notes it carries cost every draw a record, image lookups and a lock. It is kept
// only with SHADGT_DIAG_HISTORY=1.
inline bool DiagHistoryEnabled() {
    static const bool enabled = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_HISTORY");
        return env && env[0] == '1';
    }();
    return enabled;
}

extern std::atomic<u64> g_prepared_frames; // DIAG-137, vk_presenter.cpp
inline namespace RasterizerShared {

// DIAG-080 (SHADGT_LOG_DRAW_SET=1): every second, the vertex/pixel shader pairs drawn, with how
// many of their draws were recorded and how many were dropped (no pipeline yet, or resources not
// bound), written to user/log/draw_set.txt. For finding effects that never reach the screen.
struct DrawSetEntry {
    u32 drawn{};
    u32 no_pipeline{};
    u32 no_resources{};
    u32 indirect{};
    u32 prim{}, instances{}, indices{}, width{}, height{}, format{}, blend{}, targets{};
};
struct DrawShape {
    u32 prim{}, instances{}, indices{}, width{}, height{}, format{}, blend{}, targets{};
};
inline thread_local DrawShape t_draw_shape{};
inline std::mutex g_draw_set_mutex;
inline std::map<std::pair<u64, u64>, DrawSetEntry> g_draw_set;
inline std::chrono::steady_clock::time_point g_draw_set_start{};
inline FILE* g_draw_set_file{};

inline bool DrawSetPerFrame() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_LOG_DRAW_SET");
        return env && env[0] == '2';
    }();
    return enabled;
}

void NoteDrawKey(std::pair<u64, u64> key, int outcome);

inline void NoteDrawKey(std::pair<u64, u64> key, int outcome) {
    std::scoped_lock lock{g_draw_set_mutex};
    const auto now = std::chrono::steady_clock::now();
    if (g_draw_set_start == std::chrono::steady_clock::time_point{}) {
        g_draw_set_start = now;
        g_draw_set_file = std::fopen("user/log/draw_set.txt", "w");
    }
    static auto window = now;
    // DIAG-137 (SHADGT_LOG_DRAW_SET=2): one line per game frame instead: its number and the
    // pairs drawn in it.
    if (DrawSetPerFrame()) {
        static u64 frame = 0;
        const u64 current = g_prepared_frames.load(std::memory_order_relaxed);
        if (current != frame && g_draw_set_file) {
            std::fprintf(g_draw_set_file, "F %llu", static_cast<unsigned long long>(frame));
            for (const auto& [pair, e] : g_draw_set) {
                std::fprintf(g_draw_set_file, " %08llx:%08llx:%u",
                             static_cast<unsigned long long>(pair.first & 0xffffffff),
                             static_cast<unsigned long long>(pair.second & 0xffffffff), e.drawn);
            }
            std::fputc('\n', g_draw_set_file);
            g_draw_set.clear();
            frame = current;
        }
        auto& e = g_draw_set[key];
        if (outcome == 0) ++e.drawn;
        return;
    }
    if (now - window >= std::chrono::seconds{1} && g_draw_set_file) {
        const double t = std::chrono::duration<double>(now - g_draw_set_start).count();
        for (const auto& [pair, e] : g_draw_set) {
            std::fprintf(g_draw_set_file, "%.0f %016llx %016llx %u %u %u %u\n", t,
                         static_cast<unsigned long long>(pair.first),
                         static_cast<unsigned long long>(pair.second), e.drawn, e.no_pipeline,
                         e.no_resources, e.indirect);
            std::fprintf(g_draw_set_file, "  shape %u %u %u %ux%u fmt %u blend %u targets %u\n",
                         e.prim, e.instances, e.indices, e.width, e.height, e.format, e.blend,
                         e.targets);
        }
        std::fflush(g_draw_set_file);
        g_draw_set.clear();
        window = now;
    }
    auto& e = g_draw_set[key];
    e.prim = t_draw_shape.prim;
    e.instances = std::max(e.instances, t_draw_shape.instances);
    e.indices = std::max(e.indices, t_draw_shape.indices);
    e.width = t_draw_shape.width;
    e.height = t_draw_shape.height;
    e.format = t_draw_shape.format;
    e.blend = t_draw_shape.blend;
    e.targets = t_draw_shape.targets;
    if (outcome == 0) ++e.drawn;
    else if (outcome == 1) ++e.no_pipeline;
    else if (outcome == 3) ++e.indirect;
    else ++e.no_resources;
}
} // namespace RasterizerShared


void NoteMenuBarDraw(u64 vs, u64 ps); // FIX-127
inline thread_local bool t_frosted_rt = false; // DIAG-139: the draw renders the bar's blur

#ifdef RYTY_GPU
bool RytyGtsInRace();
#endif

// DIAG-011: constants the traced tonemap draw used, re-checked after later submissions.
struct TonemapConstantCheck {
    VAddr address{};
    std::array<u32, 76> used{};
    u32 checks_left{};
    u64 id{};
};
inline std::vector<TonemapConstantCheck> g_tonemap_checks;

extern std::atomic<u64> g_defer_readbacks; // DIAG-068
extern std::atomic<u64> g_defer_address;
extern std::atomic<u64> g_defer_order;
extern std::atomic<u64> g_defer_unflushed; // D5

// DIAG-129 (SHADGT_DIAG_DIRECT_HAZARD=1): ranges recently bound as written, checked against the
// ranges the GPU reads in place. An overlap means an in-place read can see bytes a shader wrote
// into a cached copy that guest memory does not have yet.
inline bool DirectHazardDiag() {
    static const bool enabled = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_DIRECT_HAZARD");
        return env && env[0] == '1';
    }();
    return enabled;
}
struct WrittenRange {
    VAddr address;
    u64 size;
    u64 hash;
};
inline std::mutex g_written_mutex;
inline std::array<WrittenRange, 4096> g_written_ranges{};
inline void CheckInPlaceHazard(const char* what, VAddr address, u64 size, u64 reader) {
    std::scoped_lock lk{g_written_mutex};
    static std::unordered_set<u64> seen;
    for (const auto& w : g_written_ranges) {
        if (w.size == 0 || w.address >= address + size || address >= w.address + w.size) {
            continue;
        }
        const u64 key = reader * 31 + w.hash;
        if (seen.size() < 400 && seen.insert(key).second) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-129: {} read in place {:#x}+{:#x} by {:#x} overlaps written "
                        "{:#x}+{:#x} by {:#x}",
                        what, address, size, reader, w.address, w.size, w.hash);
        }
        return;
    }
}
inline namespace RasterizerShared {

constexpr u32 FineBits = 10;
constexpr u32 CoarseBits = 20;
constexpr u64 RecentWriteMs = 250;
inline std::array<std::atomic<u64>, 1u << 20> g_fine_writes{};
inline std::array<std::atomic<u64>, 1u << 14> g_coarse_writes{};
inline u32 NowMs() {
    return u32(std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}
inline bool RecentWritesEnabled() {
    static const bool enabled = Common::PerfFeatureEnabled(145);
    return enabled;
}
template <size_t N>
bool AnyRecent(const std::array<std::atomic<u64>, N>& table, u32 bits, VAddr address, u64 size,
               u32 now) {
    const u64 first = address >> bits;
    const u64 last = (address + size - 1) >> bits;
    for (u64 block = first; block <= last; ++block) {
        const u64 entry = table[block % N].load(std::memory_order_relaxed);
        if ((entry >> 32) == block && u32(now - u32(entry)) < RecentWriteMs) {
            return true;
        }
    }
    return false;
}
} // namespace RasterizerShared


#ifdef RYTY_GPU
bool RytyGtsInRace(); // FIX-110, ryty_game_patch.cpp
#else
// FIX-110 asks Ryty's game patch whether a race project runs; the emulator has no game patch,
// so it never knows of one.
inline bool RytyGtsInRace() {
    return false;
}
#endif

// FIX-124: outside races buffers are not read in place. GT Sport's car screens still showed a
// blown-out car or a white dashboard panel every few seconds with FIX-122/123 (no cause found
// yet; it needs small and large ranges read in place together). The menus run at 60 fps either
// way; races keep the direct reads. -DisablePerf 146 reads in place everywhere.
// FIX-127: GT Sport's menu top bar (ps 0x90b5dcdd, its frosted glass: drawn in every menu, the race
// preview and the pause menu, never while driving) also turns in-place reads off, and with them
// the fence waits (FIX-125): on the race preview, a race already, the bar's frosted glass came out
// dark every other frame on Lance's PC (exclusive fullscreen at 240 Hz) even with FIX-126.
// -DisablePerf 149 leaves the race preview to FIX-126 alone.
inline std::atomic<u32> g_menu_bar_ms{0};
inline void NoteMenuBarDraw(u64 vs, u64 ps) {
    if ((ps & 0xffffffff) == 0x90b5dcdd) {
        g_menu_bar_ms.store(NowMs() | 1, std::memory_order_relaxed);
    }
}
inline bool MenuBarShown() {
    static const bool enabled = Common::PerfFeatureEnabled(149);
    const u32 last = g_menu_bar_ms.load(std::memory_order_relaxed);
    return enabled && last != 0 && u32(NowMs() - last) < 500;
}

inline bool DirectReadsHere() {
    static const bool menus_off = Common::PerfFeatureEnabled(146);
    return !menus_off || (RytyGtsInRace() && !MenuBarShown());
}

// FIX-125: graphics fences wait for the GPU only while buffers are read in place (and for 0.5 s
// after the last such read). The wait is what makes in-place reads safe, but it changes the
// game's frame pacing: GT Sport's frosted-glass bars (top bar, car list) lost their blur about
// every third frame in the menus, where FIX-124 reads nothing in place anyway.
// -DisablePerf 147 holds them always.
inline std::atomic<u32> g_last_direct_read_ms{0};
inline void NoteDirectRead() {
    g_last_direct_read_ms.store(NowMs() | 1, std::memory_order_relaxed);
    // DIAG-141 (SHADGT_DIAG_FROSTED=1): in-place reads while the menu bar is on screen.
    static const bool diag = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_FROSTED");
        return env && env[0] == '1';
    }();
    if (diag && MenuBarShown()) {
        static std::atomic<u32> n{};
        if (const u32 c = ++n; c <= 20 || c % 1000 == 0) {
            LOG_WARNING(Render_Vulkan, "DIAG-141: in-place read {} while the menu bar shows", c);
        }
    }
}

inline bool WrittenRecently(VAddr address, u64 size) {
    if (!RecentWritesEnabled() || size == 0) {
        return false;
    }
    const u32 now = NowMs();
    if (size <= (u64{64} << 10)) {
        return AnyRecent(g_fine_writes, FineBits, address, size, now);
    }
    return AnyRecent(g_coarse_writes, CoarseBits, address, size, now);
}

#ifdef RYTY_GPU
// FIX-419-GTS (follows shadgt7's fence batching): GT7's two labels its job threads spin on are
// never batched. GT7 only: the addresses are GT7's. GAME-001 decides (its own serial and name test
// never matched under Ryty, whose serial was GT Sport's for both games, so the exemption shadgt7
// always had was off in the unified renderer).
inline bool Gt7SpunLabel(VAddr address) {
    static const bool gt7 = Common::IsGt7();
    return gt7 && ((address >= 0x102046a3f0 && address < 0x102046a400) ||
                   (address >= 0x10200004e0 && address < 0x1020000500));
}

inline s64 NativeFenceBatchInterval() {
    static const s64 interval = [] {
        const char* value = std::getenv("SHADGT_NATIVE_FENCE_BATCH_MS");
        if (!value || !*value) {
            // PERF-GT7-308: GT7 in a headset waits on its compute answers one after the other.
            const char* vr = std::getenv("SHADGT_VR");
            if (vr && vr[0] == '1' && Common::IsGt7()) value = "0.25";
        }
        return NativeFenceBatchNs(value ? value : "");
    }();
    return interval;
}

// FIX-SGT-273: in native mode a fence held for the GPU (D5) is submitted at once, as with
// SHADGT_DIRECT_HOLD_FLUSH=1 (DIAG-134). Held labels written between draws used to ride the next
// submit, and an end-of-pipe fence within the batch interval of the last one the one after: on
// a slow GPU (Radeon 610M, AI cars on screen: 100-400 ms a frame) that was the next frame's, so
// GT7 saw the label a whole GPU frame late. It frees the memory of its HUD text behind such
// labels; with the overhead driver names on it ran short and left strings out for 1 to 28
// frames: the standings' names, the timer, the pause menu's labels. Submitted 2 ms of
// recording later instead, a label still waited for the GPU work recorded after it (on that GPU
// 50 ms and more of a car pass), and batched by the fence interval the names still dropped out.
// Sent at once every time, it cost the RTX 4070 5.8% of its frames in a heavy replay stretch
// (about 10,000 more submits a second; in-run A/B). So by default it is on only while frames
// are slow: the flip interval, averaged, above 50 ms (off again below 33 ms), where the
// GPU runs a frame or more behind and the labels are late enough to matter. With 100 ms the
// 610M at a 640x360 scene (frames at 50 to 65 ms) still dropped the names.
// SHADGT_HELD_LABEL_FLUSH=0: as before; 1 (default): while frames are slow; 3: always;
// =2: always on and off by turns every 2 s, with flips and submits counted by arm every 10 s
// (pricing within one run).
inline int HeldLabelMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_HELD_LABEL_FLUSH");
        if (env && env[0] >= '0' && env[0] <= '3') return env[0] - '0';
        return 1;
    }();
    return mode;
}

inline std::atomic<bool> g_held_slow_frames{false};

inline u32 HeldLabelAbArm() { // 0: the "on" arm, 1: the "off" arm
    const s64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    return u32((ns / 2'000'000'000) & 1);
}

inline std::array<std::atomic<u64>, 2> g_held_ab_submits{};

inline bool HeldLabelFlushNow() {
    const int mode = HeldLabelMode();
    return mode == 3 || (mode == 1 && g_held_slow_frames.load(std::memory_order_relaxed)) ||
           (mode == 2 && HeldLabelAbArm() == 0);
}
#endif

// DIAG-017: bindings on the page that precedes every device loss in GT Sport.
inline bool ShouldTraceCrashPage(VAddr address) {
#ifndef NDEBUG
    static constexpr VAddr TracedBegin = 0x3f80000000;
    static constexpr VAddr TracedEnd = TracedBegin + 0x10000;
    if (address < TracedBegin || address >= TracedEnd) {
        return false;
    }
    static std::atomic<u64> count{};
    const u64 n = ++count;
    return n <= 64 || n % 1000 == 0;
#else
    return false;
#endif
}
} // namespace Vulkan
