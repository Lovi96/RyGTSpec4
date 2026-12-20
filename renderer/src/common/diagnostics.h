// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Diagnostics in the build (CMake's SHADGT_DIAGNOSTICS: on in Debug and RelWithDebInfo, off in
// Release unless asked for). Without them, a diagnostic environment switch reads as unset, so the
// code it guards is dropped at compile time and Release behaves like a run with none of them set.
// Switches that change what the game shows or how it runs keep std::getenv in every build.

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace Common {

/// PERF-SGT-367: a switch that hot code checks (per draw, per binding, per scope). `read` runs at
/// the first check (threads that check first at the same time each run it, with one answer); each
/// later check is one load and a branch, inlined where it is made. A function-local
/// `static const bool` costs a thread-safe-static guard at each check (MSVC reads the thread's TLS
/// block for it) and, in a header, keeps a scope's constructor too large to inline: a diagnostics
/// build paid a call for each scope whose diagnostic was off. Read at the first check rather than
/// when the module loads: OldSwitchNames sets the SHADGT_ names of RYGT_ switches from a static
/// initializer, in an order other files' initializers do not know.
class DiagSwitch {
public:
    using Read = bool (*)();
    constexpr explicit DiagSwitch(Read read_) noexcept : read{read_} {}

    bool On() const noexcept {
        const std::int8_t known = state.load(std::memory_order_relaxed);
        if (known >= 0) [[likely]] {
            return known != 0;
        }
        return Load();
    }

private:
    bool Load() const noexcept {
        const bool on = read();
        state.store(on ? 1 : 0, std::memory_order_relaxed);
        return on;
    }

    Read read;
    mutable std::atomic<std::int8_t> state{-1};
};

#ifdef SHADGT_DIAGNOSTICS
inline constexpr bool DiagnosticsBuilt = true;

/// std::getenv for a diagnostic switch (SHADGT_DIAG_*, RYGT_AB, the F1 dumps, ...).
inline const char* DiagEnv(const char* name) {
    return std::getenv(name);
}
#else
inline constexpr bool DiagnosticsBuilt = false;

constexpr const char* DiagEnv(const char*) {
    return nullptr;
}
#endif

} // namespace Common
