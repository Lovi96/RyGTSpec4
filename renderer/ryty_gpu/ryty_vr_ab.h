// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

/// DIAG-GT7-419: two ways of doing something compared within one run. Launches of the same build differ by
/// 6 % (Tokyo, 2026-12-21), so a change of a few percent can't be seen between two of them. With RYGT_VR_AB=1
/// Side() goes old, new, new, old in stretches of half a second in a race, and what a job and a picture took
/// on each side is written with its uncertainty. Without it, and in a release, Side() is always the new way.
namespace Vulkan::RytyVr::Ab {
#ifdef RYGT_VR_DEV
inline const bool g_on = std::getenv("RYGT_VR_AB") != nullptr;
alignas(64) inline std::atomic<bool> g_side{true};
alignas(64) inline std::atomic<std::uint64_t> g_pictures{0};
/// DIAG-GT7-751: RYGT_VR_AB=1 switches everything that asks, a letter only what has that letter.
inline const char g_what = [] {
    const char* const env = std::getenv("RYGT_VR_AB");
    return env ? env[0] : '1';
}();
inline bool Side(char what = '1') noexcept {
    return (g_what != '1' && what != g_what) || g_side.load(std::memory_order_relaxed);
}

/// The recorder's thread, after each batch: the jobs it ran and the time they took.
inline void Step(std::uint64_t now_ns, std::uint64_t jobs, std::uint64_t ns, bool race) {
    static std::uint64_t from = 0, all_jobs = 0, all_ns = 0, pictures = 0;
    static unsigned at = 0;
    static double cost[2], rate[2]; // this group of four's
    static double n = 0, sum_a = 0, sum_b = 0, d1 = 0, d2 = 0, r1 = 0, r2 = 0, ra = 0;
    if (!g_on) {
        return;
    }
    all_jobs += jobs, all_ns += ns;
    if (!race) {
        from = 0;
        return;
    }
    if (from != 0 && now_ns - from < 500'000'000) {
        return;
    }
    const std::uint64_t made = g_pictures.load(std::memory_order_relaxed);
    if (from != 0 && all_jobs != 0) {
        const bool side = g_side.load(std::memory_order_relaxed);
        cost[side] += double(all_ns) / double(all_jobs);
        rate[side] += double(made - pictures) * 1e9 / double(now_ns - from);
        if (++at == 4) {
            const double a = cost[0] / 2, b = cost[1] / 2, d = b / a - 1, r = rate[1] / rate[0] - 1;
            if (rate[0] > 0) {
                n += 1, sum_a += a, sum_b += b, d1 += d, d2 += d * d, r1 += r, r2 += r * r, ra += rate[0] / 2;
            }
            at = 0, cost[0] = cost[1] = rate[0] = rate[1] = 0;
            if (n >= 3 && int(n) % 4 == 0) {
                const auto err = [&](double s, double q) { return 100 * std::sqrt((q / n - s / n * s / n) / (n - 1)); };
                std::fprintf(stderr,
                             "[ab] %d groups: a job %.0f -> %.0f ns, %+.2f %% (+-%.2f); pictures from %.1f/s, %+.2f %% (+-%.2f)\n",
                             int(n), sum_a / n, sum_b / n, 100 * d1 / n, err(d1, d2), ra / n, 100 * r1 / n, err(r1, r2));
            }
        }
    }
    g_side.store(at == 1 || at == 2, std::memory_order_relaxed);
    from = now_ns, all_jobs = all_ns = 0, pictures = made;
}
#else
constexpr bool Side(char = '1') noexcept {
    return true;
}
#endif
} // namespace Vulkan::RytyVr::Ab
