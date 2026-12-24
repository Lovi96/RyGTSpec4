// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/read_once.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace Common {

/// FEAT-SGT-091 to 093 (bindless): how the recorder binds a draw's buffers. Each part has its switch, and
/// a part whose switch is off goes the way it did before:
/// SHADGT_BUFFER_PLAN=0 (all three off): a stage's V#s are read from where its plan says, and null
/// buffers, user data, small copies and buffers read through the page table are answered from it;
/// SHADGT_BUFFER_AREAS=0: buffers in imported guest memory from the record of their surroundings;
/// SHADGT_MIRROR_AREAS=0: buffers in a mirror or region from the record of it.
enum BufferPart : std::uint32_t { BufferPlans = 1, BufferViews = 2, BufferOwners = 4 };

/// SHADGT_AREAS_AB=1 with SHADGT_SEEN_AB: the parts of the phase.
inline std::atomic<std::uint32_t> g_buffer_parts{7};
inline std::atomic<bool> g_buffer_verify{false}; ///< bound both ways and compared
/// The paired phase: the parts off and on in turn, 16 frames each. The recorder alone sets the second.
inline std::atomic<bool> g_buffer_pairs{false};
inline std::atomic<bool> g_buffer_pair_off{false};

inline std::uint32_t BufferParts() {
    static constinit Common::ReadOnce<std::uint32_t> env_once;
    const std::uint32_t env = env_once([] {
        const auto off = [](const char* name) {
            const char* v = std::getenv(name);
            return v && v[0] == '0';
        };
        if (off("SHADGT_BUFFER_PLAN")) return 0u;
        return BufferPlans | (off("SHADGT_BUFFER_AREAS") ? 0u : BufferViews) |
               (off("SHADGT_MIRROR_AREAS") ? 0u : BufferOwners);
    });
    if (env == 0 || g_buffer_pair_off.load(std::memory_order_relaxed)) return 0;
    return env & g_buffer_parts.load(std::memory_order_relaxed);
}

} // namespace Common
