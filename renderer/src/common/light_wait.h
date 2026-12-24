// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// PERF-GT7-314 (SHADGT_LIGHT_WAIT=1): a spinning thread sleeps until the value's cache line is written
// (MWAITX), so the core's other thread gets nearly all of the core. Processors without it: PAUSE.

#include <atomic>
#include <cstdlib>
#include <immintrin.h>
#if defined(_WIN32) && defined(__clang__)
#include <intrin.h>
#include <mwaitxintrin.h>
#endif

namespace Common {

#if defined(_WIN32) && defined(__clang__)
inline const bool light_wait = [] {
    const char* const env = std::getenv("SHADGT_LIGHT_WAIT");
    int id[4]{};
    __cpuid(id, static_cast<int>(0x80000001u));
    return env && env[0] == '1' && (id[2] & (1 << 29)) != 0;
}();

template <typename T>
__attribute__((target("mwaitx"), noinline)) void MwaitWhile(const std::atomic<T>& value, T seen) {
    _mm_monitorx(const_cast<std::atomic<T>*>(&value), 0, 0);
    if (value.load(std::memory_order_acquire) == seen) {
        _mm_mwaitx(2, 0xf0, 20000); // at most about 5 us, in the lightest sleep (C0)
    }
}
#endif

/// One turn of a spin loop that waits for `value` to be something else than `seen`; how many PAUSEs it is worth.
template <typename T>
inline unsigned LightPause(const std::atomic<T>& value, T seen) {
#if defined(_WIN32) && defined(__clang__)
    if (light_wait) {
        MwaitWhile(value, seen);
        return 256;
    }
#endif
    _mm_pause();
    return 1;
}

} // namespace Common
