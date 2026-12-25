// PERF-GT7-870 (SHADGT_CORNER_IN_PLACE=0: off): the glow's small pictures (160 texels a side and less) are drawn into the textures that the
// next step reads. Before, each was drawn into the corner of the largest target at its address (FIX-154) and copied from there: 14 steps
// a picture. What the largest target keeps besides does not change: it and what is made of it take the corner in when they are read.
#pragma once
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include "common/types.h"

namespace Vulkan::CornerInPlace {

constexpr u32 MaxSide = 160;

/// Their two programs: the smaller copy and the blur along one axis. Neither discards, both fill the viewport.
constexpr bool Is(u64 program) {
    return program == 0x34c219917e4ac039 || program == 0x1baa3db5;
}

inline bool On() {
    static const bool on = [] {
        const auto set = [](const char* name) {
            const char* env = std::getenv(name);
            return env && env[0] == '1';
        };
        // (With the other two the targets go back to guest memory.)
        const char* env = std::getenv("SHADGT_CORNER_IN_PLACE");
        return !(env && env[0] == '0') && !set("SHADGT_GT7_WRITEBACK_ALL") && !set("SHADGT_GT7_WRITEBACK_HDR");
    }();
    return on;
}

#ifdef RYGT_VR_DEV
struct Counts {
    u64 drawn = 0, whole = 0, old = 0;            ///< draws into the texture, over all of the target itself, and into its corner
    u64 copies = 0, back = 0, less = 0;           ///< copies into such textures, out of them, and those out of one that is smaller than the reader
    std::array<std::pair<const char*, u64>, 16> why{}; ///< in the order they came up
};
inline Counts g_counts;

inline void Fell(const char* why) {
    for (auto& [name, count] : g_counts.why) {
        if (name && std::strcmp(name, why) != 0) continue;
        name = why;
        ++count;
        return;
    }
}

/// Every ten seconds, while such pictures are drawn.
inline void Tell(u64 frame) {
    static auto from = std::chrono::steady_clock::now();
    static u64 first = frame;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 10.0) return;
    const auto& c = g_counts;
    std::fprintf(stderr, "[glow] %llu frames, %.1f s: drawn in place %llu, whole targets %llu, old way %llu; copies into the textures %llu, out of them %llu "
                 "(%llu for a larger reader)", (unsigned long long)(frame - first), seconds, (unsigned long long)c.drawn, (unsigned long long)c.whole,
                 (unsigned long long)c.old, (unsigned long long)c.copies, (unsigned long long)c.back, (unsigned long long)c.less);
    for (const auto& [name, count] : c.why) {
        if (name) std::fprintf(stderr, " | %s %llu", name, (unsigned long long)count);
    }
    std::fprintf(stderr, "\n");
    g_counts = {}, first = frame, from = now;
}
#endif

} // namespace Vulkan::CornerInPlace
