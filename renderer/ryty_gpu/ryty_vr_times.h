// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// FEAT-GT7-300, test builds only (RYGT_VR_DEV): when each part of the pipe did what, to see who waits
// for whom. The word "times" in SHADGT_VR_TEST's file fills the list once; it is written beside it.
#ifdef RYGT_VR_DEV
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

namespace RyVr {

struct TimeNote {
    char kind;
    std::int64_t ns;
    std::uint64_t value;
};
inline constexpr std::uint32_t TimeNotes = 40000;
inline std::unique_ptr<TimeNote[]> g_times = std::make_unique<TimeNote[]>(TimeNotes);
inline std::atomic<bool> g_times_on{};
/// The word "nohold": compute fences are signaled when recorded (measurement only, renders wrong).
inline std::atomic<bool> g_compute_not_held{};
inline std::atomic<std::uint32_t> g_times_next{};

/// The word "timesall": every note goes to the file at once, for what happens before a crash.
inline std::atomic<std::FILE*> g_times_file{};

inline void Time(char kind, std::uint64_t value = 0) {
    if (std::FILE* const file = g_times_file.load(std::memory_order_acquire)) {
        std::fprintf(file, "%c,%lld,%llu\n", kind,
                     (long long)std::chrono::steady_clock::now().time_since_epoch().count(),
                     (unsigned long long)value);
        std::fflush(file);
        return;
    }
    if (!g_times_on.load(std::memory_order_relaxed)) {
        return;
    }
    if (const auto i = g_times_next.fetch_add(1, std::memory_order_relaxed); i < TimeNotes) {
        g_times[i] = {kind, std::chrono::steady_clock::now().time_since_epoch().count(), value};
    }
}

/// Once per frame: `wanted` says if the word is there.
inline void TimesFrame(bool wanted, const char* beside) {
    static std::uint32_t frames = 0;
    if (!wanted) {
        frames = 0;
        return;
    }
    if (frames > 400) {
        return;
    }
    if (++frames == 1) {
        g_times_next = 0;
        g_times_on = true;
    } else if (frames == 400) {
        g_times_on = false;
    } else if (frames == 401) { // nobody is writing a note any more
        if (std::FILE* file = std::fopen((std::string{beside} + ".times").c_str(), "w")) {
            for (std::uint32_t i = 0; i < g_times_next && i < TimeNotes; ++i) {
                std::fprintf(file, "%c,%lld,%llu\n", g_times[i].kind, (long long)g_times[i].ns,
                             (unsigned long long)g_times[i].value);
            }
            std::fclose(file);
        }
    }
}

} // namespace RyVr
#define RYVR_TIME(...) ::RyVr::Time(__VA_ARGS__)
#else
#define RYVR_TIME(...) ((void)0)
#endif
