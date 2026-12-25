// PERF-GT7-867 (SHADGT_CUBE_IN_PLACE=0: off): GT7's jobs that make the levels of its reflection cubes read and write the cube
// picture itself. Before, each level of each face was a small picture of its own: copied out of the cube, cleared,
// written, and copied back into the cube (0.2 ms a picture on the card at Suzuka in rain).
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include "common/types.h"

namespace Vulkan::CubeInPlace {

/// The jobs of 1.73: one face each, four levels and two, from 512, 128 and 64 texels a side.
constexpr bool Is(u64 program) {
    return program == 0x34c2199141c56817 || program == 0x34c21991f445e041 || program == 0x34c21991ac0af1bc;
}

inline bool On() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_CUBE_IN_PLACE");
        const char* all = std::getenv("SHADGT_GT7_WRITEBACK_ALL"); // the small pictures go back to guest memory then
        return !(env && env[0] == '0') && !(all && all[0] == '1');
    }();
    return on;
}

#ifdef RYGT_VR_DEV
struct Counts {
    u64 read = 0, stored = 0, fell = 0; ///< pictures bound: from the cube, into it, the old way
    u64 jobs = 0, free = 0;             ///< jobs all in place, and those of them that waited for no other face
    u64 tops = 0, levels = 0, back = 0; ///< copies: the drawn faces into the cube, small levels into it, and out of it
    u64 uploads = 0;                    ///< uploads over a cube that jobs wrote
    std::array<std::pair<const char*, u64>, 16> why{}; ///< in the order they came up
};
inline Counts g_counts;

inline void Fell(const char* why) {
    ++g_counts.fell;
    for (auto& [name, count] : g_counts.why) {
        if (name && std::strcmp(name, why) != 0) continue;
        name = why;
        ++count;
        return;
    }
}

/// Every ten seconds, while such jobs come.
inline void Tell(u64 frame) {
    static auto from = std::chrono::steady_clock::now();
    static u64 first = frame;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 10.0) return;
    const auto& c = g_counts;
    std::fprintf(stderr, "[cube] %llu frames, %.1f s: in place %llu read %llu stored, old way %llu; jobs in place %llu, %llu without a wait; "
                 "copies into cubes %llu drawn faces %llu small levels, out of them %llu; uploads over them %llu; first reason: %s",
                 (unsigned long long)(frame - first), seconds, (unsigned long long)c.read, (unsigned long long)c.stored,
                 (unsigned long long)c.fell, (unsigned long long)c.jobs, (unsigned long long)c.free, (unsigned long long)c.tops,
                 (unsigned long long)c.levels, (unsigned long long)c.back, (unsigned long long)c.uploads, c.why[0].first ? c.why[0].first : "none");
    for (const auto& [name, count] : c.why) {
        if (name) std::fprintf(stderr, " | %s %llu", name, (unsigned long long)count);
    }
    std::fprintf(stderr, "\n");
    g_counts = {}, first = frame, from = now;
}

/// RYGT_TEST_CUBE_CHECK=1: see NativeRenderer::CheckCubeJob.
inline bool Checked() {
    static const bool on = [] {
        const char* env = std::getenv("RYGT_TEST_CUBE_CHECK");
        return env && env[0] == '1';
    }();
    return on;
}
#endif

} // namespace Vulkan::CubeInPlace
