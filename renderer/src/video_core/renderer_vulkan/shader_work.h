// SPDX-FileCopyrightText: Copyright 2026 RyGT contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/types.h"

/// DIAG-GT7-700: what the pipeline store does, so that a run's log tells when a new track's shaders are all there.
/// Counted where a compile takes milliseconds, read by the headset's thread for its report.
namespace Vulkan::ShaderWork {

inline std::atomic<u32> building{}; ///< compiles by the driver running now
inline std::atomic<u32> built{};    ///< compiled by the driver
inline std::atomic<u32> loaded{};   ///< taken from the store
inline std::atomic<u32> skipped{};  ///< draws left out while their pipeline was made

struct Compiling {
    Compiling() { building.fetch_add(1, std::memory_order_relaxed); }
    ~Compiling() {
        building.fetch_sub(1, std::memory_order_relaxed);
        built.fetch_add(1, std::memory_order_relaxed);
    }
    Compiling(const Compiling&) = delete;
    Compiling& operator=(const Compiling&) = delete;
};

} // namespace Vulkan::ShaderWork
