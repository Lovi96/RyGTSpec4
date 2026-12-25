// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

/// DIAG-GT7-419: two ways of doing something compared within one run. Launches of the same build differ by
/// 6 % (Tokyo, 2026-12-21), so a change of a few percent can't be seen between two of them. With RYGT_VR_AB=1
/// Side() goes old, new, new, old in stretches of half a second in a race, and what a job and a picture took
/// on each side is written with its uncertainty. Without it, and in a release, Side() is always the new way.
namespace Vulkan::RytyVr::Ab {
#ifdef RYGT_VR_DEV
inline const bool g_on = std::getenv("RYGT_VR_AB") != nullptr;
alignas(64) inline std::atomic<bool> g_side{true};
alignas(64) inline std::atomic<std::uint64_t> g_pictures{0};
/// DIAG-GT7-751: RYGT_VR_AB=1 switches everything that asks, a letter only what has that letter. DIAG-GT7-844: several
/// letters take turns, four stretches each, so one race compares them all; what is not up goes the new way.
inline const std::string_view g_all = [] {
    const char* const env = std::getenv("RYGT_VR_AB");
    return std::string_view{env && *env ? env : "1"};
}();
inline std::atomic<char> g_what{g_all[0]};
inline std::atomic<bool> g_begun{false}; ///< the race's first RYGT_VR_AB_FROM seconds (0) go the new way, nothing hidden: the plain speed
/// Seconds of a stretch: RYGT_VR_AB_STRETCH, else a half. How even the pictures are shows only in long ones (DIAG-GT7-877).
inline double Stretch() noexcept {
    static const double seconds = [] {
        const char* const env = std::getenv("RYGT_VR_AB_STRETCH");
        const double value = env ? std::strtod(env, nullptr) : 0.0;
        return value >= 0.1 && value <= 120.0 ? value : 0.5;
    }();
    return seconds;
}
inline bool Side(char what = '1') noexcept {
    const char now = g_what.load(std::memory_order_relaxed);
    return (now != '1' && what != now) || g_side.load(std::memory_order_relaxed);
}
/// The capital letters A, B, .. hide the pixel programs of RYGT_VR_AB_HIDE=<hash>,<hash>.. in turn, on the new side:
/// what a program costs in truth, as the pictures it gives when it is gone.
/// DIAG-GT7-847: p<width>x<height> there leaves out the draws of all passes of that size, `sharp` those of the sharp view.
/// q9+8 the compute jobs of those two guest queues. DIAG-GT7-868: h1+2 every second one of the reflection cubes those queues make, j1+2 of
/// the relit ones alone (not the car's own, drawn anew each picture).
constexpr std::uint64_t PassBit = 1ull << 63, SharpBit = 1ull << 62, QueueBit = 1ull << 61, HalfBit = 1ull << 60, RelitBit = 1ull << 59;
inline std::uint64_t HiddenNow() noexcept {
    static const std::array<std::uint64_t, 26> programs = [] {
        std::array<std::uint64_t, 26> all{};
        const char* at = std::getenv("RYGT_VR_AB_HIDE");
        for (std::size_t i = 0; at && *at && i < all.size(); ++i) {
            char* end = nullptr;
            if (*at == 'p') {
                const std::uint64_t width = std::strtoul(at + 1, &end, 10);
                all[i] = PassBit | width << 16 | (*end == 'x' ? std::strtoul(end + 1, &end, 10) : width);
                at = *end == ',' ? end + 1 : end;
                continue;
            }
            if (*at == 'q' || *at == 'h' || *at == 'j') {
                all[i] = QueueBit | (*at != 'q' ? HalfBit : 0) | (*at == 'j' ? RelitBit : 0);
                do {
                    all[i] |= 1ull << (std::strtoul(at + 1, &end, 10) & 31), at = end;
                } while (*at == '+');
                at += *at == ',';
                continue;
            }
            if (std::strncmp(at, "sharp", 5) == 0) {
                all[i] = SharpBit, at += at[5] == ',' ? 6 : 5;
                continue;
            }
            all[i] = static_cast<std::uint32_t>(std::strtoul(at, &end, 16));
            if (end == at) break;
            at = *end == ',' ? end + 1 : end;
        }
        return all;
    }();
    const char now = g_what.load(std::memory_order_relaxed);
    return g_begun.load(std::memory_order_relaxed) && now >= 'A' && now <= 'Z' && g_side.load(std::memory_order_relaxed) ? programs[now - 'A'] : 0;
}
inline std::uint32_t Hidden() noexcept {
    const std::uint64_t what = HiddenNow();
    return what >> 61 ? 0 : static_cast<std::uint32_t>(what);
}
inline bool QueueHidden(std::uint32_t queue) noexcept {
    const std::uint64_t what = HiddenNow();
    return what >> 61 == 1 && !(what & HalfBit) && queue < 32 && (what >> queue & 1);
}
/// A cube is a run of jobs: a relit one starts with eaa446ae, the car's own with the first of six 34c21991f445e041.
inline bool CubeHidden(std::uint32_t queue, std::uint64_t program) noexcept {
    struct Run {
        std::uint64_t last{};
        std::uint32_t begun[2]{};
        bool own{}, skip{};
    };
    static thread_local std::array<Run, 32> runs;
    if (!g_on || queue >= 32) return false;
    Run& run = runs[queue];
    const bool own = program == 0x34c21991f445e041, begins = program == 0xeaa446ae || (own && run.last != program);
    run.last = program;
    const std::uint64_t what = HiddenNow();
    if (begins) {
        run.own = own;
        run.skip = (++run.begun[own] & 1) != 0;
    }
    return what >> 61 == 1 && (what & HalfBit) && (what >> queue & 1) && run.skip && !(run.own && (what & RelitBit));
}
inline bool PassHidden(std::uint32_t width, std::uint32_t height) noexcept {
    return HiddenNow() == (PassBit | std::uint64_t{width} << 16 | height);
}

/// The recorder's thread, after each batch: the jobs it ran and the time they took.
inline void Step(std::uint64_t now_ns, std::uint64_t jobs, std::uint64_t ns, bool race) {
    static std::uint64_t from = 0, all_jobs = 0, all_ns = 0, pictures = 0;
    static unsigned at = 0;
    static double cost[2], rate[2]; // this group of four's
    struct Sums {
        double n = 0, sum_a = 0, sum_b = 0, d1 = 0, d2 = 0, r1 = 0, r2 = 0, ra = 0;
    };
    static std::array<Sums, 128> all_sums;
    static std::size_t letter = 0;
    if (!g_on) {
        return;
    }
    auto& [n, sum_a, sum_b, d1, d2, r1, r2, ra] = all_sums[g_all[letter] & 127];
    all_jobs += jobs, all_ns += ns;
    static std::uint64_t race_from = 0;
    if (!race) {
        from = race_from = 0;
        at = 0, cost[0] = cost[1] = rate[0] = rate[1] = 0;
        g_begun.store(false, std::memory_order_relaxed);
        g_side.store(true, std::memory_order_relaxed);
        return;
    }
    static const std::uint64_t wait = [] {
        const char* const env = std::getenv("RYGT_VR_AB_FROM");
        return env ? std::strtoull(env, nullptr, 10) * 1'000'000'000 : 0;
    }();
    if (race_from == 0) race_from = now_ns;
    if (now_ns - race_from < wait) return;
    g_begun.store(true, std::memory_order_relaxed);
    if (from != 0 && now_ns - from < std::uint64_t(Stretch() * 1e9)) {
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
            const char what = g_all[letter];
            letter = (letter + 1) % g_all.size();
            g_what.store(g_all[letter], std::memory_order_relaxed);
            at = 0, cost[0] = cost[1] = rate[0] = rate[1] = 0;
            if (n >= 3) {
                const auto err = [&](double s, double q) { return 100 * std::sqrt((q / n - s / n * s / n) / (n - 1)); };
                std::fprintf(stderr,
                             "[ab] %c %d groups: a job %.0f -> %.0f ns, %+.2f %% (+-%.2f); pictures from %.1f/s, %+.2f %% (+-%.2f)\n",
                             what, int(n), sum_a / n, sum_b / n, 100 * d1 / n, err(d1, d2), ra / n, 100 * r1 / n, err(r1, r2));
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
