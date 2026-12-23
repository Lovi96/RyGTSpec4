// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>

#include "common/read_once.h"
#include "common/types.h"
#ifdef RYTY_GPU
#include "video_core/renderer_vulkan/native_mode.h"
#include "video_core/title_defaults.h"
#endif

namespace Common {

/// What was asked for: SHADGT_BINDLESS, and while it is unset the game's default (PERF-GTS-533, PERF-GT7-318). That
/// needs the native renderer, which alone binds these shaders, and gives way to GT Sport's parallel
/// recorder, which records from prepared draws and their descriptor sets.
inline bool BindlessAsked() {
    if (const char* v = std::getenv("SHADGT_BINDLESS"); v && *v) {
        return v[0] == '1';
    }
#ifdef RYTY_GPU
    const char* parallel = std::getenv("SHADGT_PARALLEL_RECORDING");
    return VideoCore::CurrentTitleDefaults().bindless && Vulkan::NativeModeRequested() &&
           !(parallel && parallel[0] == '1');
#else
    return false;
#endif
}

inline constinit std::atomic<u8> g_bindless{0}; ///< 0: not asked yet, 1: off, 2: on

/// FEAT-SGT-082 (SHADGT_BINDLESS=1 or 0; unset: on): the native renderer's
/// bindless mode. Shaders read every buffer through a per-stage table of device addresses and every
/// picture and sampler through one persistent descriptor heap; draws pass one table address per
/// stage instead of descriptor sets. Asked once, and settled when the device is made.
inline bool BindlessOn() {
    u8 now = g_bindless.load(std::memory_order_relaxed);
    if (now == 0) [[unlikely]] {
        const u8 asked = BindlessAsked() ? 2 : 1;
        if (g_bindless.compare_exchange_strong(now, asked, std::memory_order_relaxed)) now = asked;
    }
    return now == 2;
}

/// The GPU cannot hold the heap: descriptor sets, whatever was asked for. Called while the device is
/// made, before the first shader or pipeline.
inline void RefuseBindless() {
    g_bindless.store(1, std::memory_order_relaxed);
}

/// FEAT-SGT-082 diagnosis (SHADGT_BINDLESS_DUMP=1; off by default): every bindless module is
/// written once to shadgt-bindless-dump\ next to the game, for spirv-val.
inline bool BindlessDumpOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* v = std::getenv("SHADGT_BINDLESS_DUMP");
        return v && v[0] == '1';
    });
    return on;
}
} // namespace Common