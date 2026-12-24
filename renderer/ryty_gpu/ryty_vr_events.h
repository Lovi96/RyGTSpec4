// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <utility>

/// DIAG-GT7-777 (the word flash in development builds): what the renderer did in the last pictures before one that was wrong.
namespace Vulkan::RytyVr::Events {
struct Event {
    std::int64_t at;
    const char* what; ///< a literal
    std::uint64_t a, b;
};
inline std::atomic<bool> g_on{false};
inline std::array<Event, 8192> g_events{};
inline std::atomic<std::uint32_t> g_next{0};
inline std::int64_t Now() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline void Note(const char* what, std::uint64_t a = 0, std::uint64_t b = 0) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    g_events[g_next.fetch_add(1, std::memory_order_relaxed) % g_events.size()] = {Now(), what, a, b};
}
/// Those of the last `ms`, by kind; the first few of each with their time before now. Diagnosis: one written meanwhile may be torn.
inline void Print(std::FILE* out, const char* title, int ms) {
    const std::int64_t now = Now();
    std::map<const char*, std::pair<std::uint32_t, std::uint32_t>> kinds;
    const std::uint32_t next = g_next.load(), n = next < g_events.size() ? next : std::uint32_t(g_events.size());
    std::fprintf(out, "[events] %s\n", title);
    for (std::uint32_t i = 0; i < n; ++i) {
        const Event e = g_events[(next - 1 - i) % g_events.size()];
        if (!e.what || now - e.at > ms * std::int64_t{1000}) break;
        auto& [all, shown] = kinds[e.what];
        ++all;
        if (shown < 6) {
            ++shown;
            std::fprintf(out, "[events]   -%.1f ms %s %llx %llx\n", double(now - e.at) / 1000, e.what, (unsigned long long)e.a, (unsigned long long)e.b);
        }
    }
    for (const auto& [what, count] : kinds) std::fprintf(out, "[events]   %s: %u in %d ms\n", what, count.first, ms);
}
} // namespace Vulkan::RytyVr::Events
