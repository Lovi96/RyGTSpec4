// PERF-GT7-869 (SHADGT_LEVELS_IN_PLACE=0: off): the smaller levels that GT7 draws one by one (the car's reflections, the mirrors, the light
// probes) are drawn into the texture that holds them all. Before, each was a target of its own, copied into that texture before its
// next read, and for the probes out of it before each draw: 40 steps and 0.3 ms a picture on the card at Suzuka in rain.
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include "common/types.h"

namespace Vulkan::LevelInPlace {

inline bool Set(const char* name) {
    const char* env = std::getenv(name);
    return env && env[0] == '1';
}

inline bool On() {
    // (With the other two the targets go back to guest memory.)
    // Asked at every draw: the lookup belongs inside the static. Outside of it, for an hour, it cost 1.6 us a draw, 20 % of the recorder's time.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_LEVELS_IN_PLACE");
        return !(env && env[0] == '0') && !Set("SHADGT_GT7_WRITEBACK_ALL") && !Set("SHADGT_GT7_WRITEBACK_HDR");
    }();
    return on;
}

#ifdef RYGT_VR_DEV
/// What is drawn and copied, by the texture that holds the levels.
struct Row {
    u64 address = 0;
    u32 width = 0, height = 0;
    u64 drawn = 0, old = 0; ///< draws into it, and into the targets of their own
    u64 into = 0, back = 0; ///< copies of levels into it, and out of it into those targets
    u64 program = 0;        ///< the pixel shader last seen
};
struct Counts {
    std::array<Row, 24> rows{};
    std::array<std::pair<const char*, u64>, 16> why{}; ///< in the order they came up
};
inline Counts g_counts;

inline Row& RowOf(u64 address, u32 width, u32 height) {
    for (Row& row : g_counts.rows) {
        if (row.address == address && row.width == width && row.height == height) return row;
        if (row.address == 0) return row = {.address = address, .width = width, .height = height};
    }
    return g_counts.rows.back(); // (the rest together)
}

inline void Fell(const char* why) {
    for (auto& [name, count] : g_counts.why) {
        if (name && std::strcmp(name, why) != 0) continue;
        name = why;
        ++count;
        return;
    }
}

/// Every ten seconds, while such levels are drawn.
inline void Tell(u64 frame) {
    static auto from = std::chrono::steady_clock::now();
    static u64 first = frame;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 10.0) return;
    u64 drawn = 0, old = 0, into = 0, back = 0;
    for (const Row& row : g_counts.rows) drawn += row.drawn, old += row.old, into += row.into, back += row.back;
    std::fprintf(stderr, "[level] %llu frames, %.1f s: drawn in place %llu, old way %llu; copies into the wholes %llu, out of them %llu; first reason: %s",
                 (unsigned long long)(frame - first), seconds, (unsigned long long)drawn, (unsigned long long)old, (unsigned long long)into,
                 (unsigned long long)back, g_counts.why[0].first ? g_counts.why[0].first : "none");
    for (const auto& [name, count] : g_counts.why) {
        if (name) std::fprintf(stderr, " | %s %llu", name, (unsigned long long)count);
    }
    std::fprintf(stderr, "\n");
    for (const Row& row : g_counts.rows) {
        if (row.address == 0) break;
        std::fprintf(stderr, "[level]   %llx %ux%u: in place %llu, old way %llu, copies in %llu, out %llu, ps %llx\n", (unsigned long long)row.address,
                     row.width, row.height, (unsigned long long)row.drawn, (unsigned long long)row.old, (unsigned long long)row.into,
                     (unsigned long long)row.back, (unsigned long long)row.program);
    }
    g_counts = {}, first = frame, from = now;
}

/// RYGT_TEST_LEVEL_CHECK=1: see NativeRenderer::CheckLevel.
inline bool Checked() {
    static const bool on = Set("RYGT_TEST_LEVEL_CHECK");
    return on;
}
#endif

} // namespace Vulkan::LevelInPlace
