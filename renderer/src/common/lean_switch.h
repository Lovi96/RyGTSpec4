// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/read_once.h"
#include "common/vr_switch.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace Common {

/// PERF-SGT-472 to 475: what the recorder spends on keeping track of guest memory, mostly for
/// dispatches: noting the pages GPU work wrote (472), copying the CPU's writes into regions (473),
/// looking for idle pictures at a frame's end (474) and for the pictures over a range (475).
/// SHADGT_LEAN=0: all four as before. SHADGT_LEAN_AB=1 with SHADGT_SEEN_AB: by phase.
enum class LeanPhase : std::uint32_t { AsSet, Off, On, Turns, Verify };
/// What the phase asks for. The recorder takes it up between two frames (BufferAreasFrame).
inline std::atomic<LeanPhase> g_lean_phase{LeanPhase::AsSet};
inline std::atomic<bool> g_lean{true}; ///< set by NativeRenderer::SetLean only

inline bool LeanOn() {
    static constinit Common::ReadOnce<bool> env_once;
    const bool env = env_once([] {
        const char* v = std::getenv("SHADGT_LEAN");
        return v && *v ? v[0] != '0' : !VrAsked();
    });
    return env && g_lean.load();
}

} // namespace Common
