// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "ryty_gpu/ryty_vr_events.h"

/// PERF-GT7-769: with SHADGT_VR_BUILD_EARLY the game builds a frame over the memory of the one before last as soon as
/// that one is recorded. That is safe only when nothing of it is still to be read from guest memory by the card. What
/// leaves such a read behind says so here (the recorder); such a frame counts as recorded only when the card is done with it.
namespace Vulkan::RytyVr::Early {
enum Reads : std::uint32_t {
    NewMirror,  ///< a mirror made: filled by a copy the card makes
    Gather,     ///< views gathered by one
    NoCopy,     ///< per-frame memory the copy (per_frame_shadow.h) did not take
    ByDispatch, ///< other memory bound where it is, by a dispatch in the graphics list (a compute list is waited for)
    InPlace,    ///< by a draw
    Listed,     ///< the same for the listed ranges, which the card mostly writes itself
    LateCopy,   ///< DIAG-GT7-910: a mirror's pages the card copies when it gets there, where it wrote lately (RefreshMirror)
    Kinds,
};
inline std::atomic<std::uint32_t> g_reads{0};
inline void Note(Reads kind) noexcept {
    const std::uint32_t had = g_reads.load(std::memory_order_relaxed);
    if (!((had >> kind) & 1)) g_reads.store(had | (1u << kind), std::memory_order_relaxed);
}
/// Those a frame is held for. The last two are looked at by SHADGT_VR_WATCH_IN_PLACE: none of it was seen to change.
constexpr std::uint32_t Held = (1u << NewMirror) | (1u << Gather) | (1u << NoCopy); // ByDispatch: see how often
/// Of the per-frame copy: pages due again that the last frame's draws may still read, and those that had changed (the recorder).
inline std::uint64_t g_pages_due = 0, g_page_waits = 0;
/// A list for the compute queue is being recorded (the recorder): a frame counts as recorded only when those are done.
inline bool g_compute_list = false;
/// A dispatch is being recorded, not a draw (the recorder).
inline bool g_dispatch = false;
struct DispatchScope {
    const bool was = g_dispatch;
    DispatchScope() { g_dispatch = true; }
    ~DispatchScope() { g_dispatch = was; }
    DispatchScope(const DispatchScope&) = delete;
    DispatchScope& operator=(const DispatchScope&) = delete;
};
} // namespace Vulkan::RytyVr::Early
