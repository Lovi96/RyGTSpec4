// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// PERF-SGT-301: which cores the renderer's busiest threads get (Common::ClaimRendererCore), apart
// from the system calls, so that it can be tested anywhere.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <vector>

#include "common/types.h"

namespace Common {

/// PERF-SGT-301: the renderer threads that wait on one another all frame, in the order they get
/// a core: the command processor, the recorder, the Vulkan command thread and the binder.
enum class RendererCore : u32 { CommandProcessor, Recorder, VulkanCommands, Binder, Count };

/// The physical cores left to the process's other threads, the first core among them.
inline constexpr size_t RendererCoresLeft = 4;

struct RendererCorePlan {
    /// By RendererCore: the processors of the thread's core (one group's mask), 0 for none.
    std::array<u64, size_t(RendererCore::Count)> cores{};
    u64 reserved = 0;              ///< all of them
    const char* skipped = nullptr; ///< why no thread gets a core, when none does
};

/// From each physical core's processors (one group's masks, in any order) and whether the cores
/// are of one kind: each thread in RendererCore order gets a whole core, from the second core on
/// (the first takes most interrupts), as many as leave RendererCoresLeft cores to the rest. None
/// without SMT or with two kinds of cores (not measured).
inline RendererCorePlan PlanRendererCores(std::vector<u64> cores, bool one_kind) {
    RendererCorePlan plan;
    std::erase(cores, u64{0});
    std::ranges::sort(cores, {}, [](u64 mask) { return std::countr_zero(mask); });
    const bool smt = std::ranges::any_of(cores, [](u64 mask) { return std::popcount(mask) > 1; });
    const size_t count =
        cores.size() > RendererCoresLeft
            ? std::min(size_t(RendererCore::Count), cores.size() - RendererCoresLeft)
            : 0;
    if (!smt) {
        plan.skipped = "no SMT";
    } else if (!one_kind) {
        plan.skipped = "two kinds of cores";
    } else if (count == 0) {
        plan.skipped = "too few cores";
    }
    if (plan.skipped) {
        return plan;
    }
    for (size_t i = 0; i < count; ++i) {
        plan.cores[i] = cores[1 + i];
        plan.reserved |= cores[1 + i];
    }
    return plan;
}

/// The affinity to give another thread: its own without the reserved processors; 0 to leave it as
/// it is (already off them, or confined to them alone by the game).
inline u64 AffinityOffRendererCores(u64 current, u64 reserved) {
    const u64 rest = current & ~reserved;
    return rest != 0 && rest != current ? rest : 0;
}

} // namespace Common
