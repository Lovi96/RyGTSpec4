// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-GT7-348, test builds only (RYGT_VR_DEV): which programs the game draws and computes with, and leaving
// some of them out. SHADGT_VR_DEV_SKIP_PS / _SKIP_CS=<hex,...>; SHADGT_VR_DEV_TELL_PROGRAMS=1 writes, every 600
// frames, how often each was used since the last time ('p' pixel, 'v' vertex without a pixel shader, 'c' compute).
#pragma once

#ifdef RYGT_VR_DEV
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan::RytyVr {

inline std::vector<u64> ProgramList(const char* name) {
    std::vector<u64> hashes;
    const char* at = std::getenv(name);
    while (at && *at) {
        char* end = nullptr;
        const u64 hash = std::strtoull(at, &end, 16);
        if (end == at) break;
        hashes.push_back(hash);
        at = *end == ',' ? end + 1 : end;
    }
    return hashes;
}

/// Word "hide=<first>-<last>" in SHADGT_VR_TEST's file: pixel programs with hashes in that range are not drawn.
inline bool HiddenNow(u64 hash) {
    static const char* const path = std::getenv("SHADGT_VR_TEST");
    if (!path) return false;
    static std::atomic<u64> range{~u64{0} >> 32 << 32}; // first above, last below: none
    static std::atomic<s64> read{};
    const s64 now = std::chrono::steady_clock::now().time_since_epoch() / std::chrono::milliseconds(200);
    if (read.exchange(now) != now) {
        char text[256]{};
        if (std::FILE* file = std::fopen(path, "rb")) {
            std::fread(text, 1, sizeof(text) - 1, file);
            std::fclose(file);
        }
        unsigned first = ~0u, last = 0;
        if (const char* at = std::strstr(text, "hide=")) std::sscanf(at, "hide=%x-%x", &first, &last);
        range = u64{first} << 32 | last;
    }
    const u64 r = range.load(std::memory_order_relaxed);
    return u32(hash) >= u32(r >> 32) && u32(hash) <= u32(r);
}

/// Counts the program; whether its draw or dispatch is to be left out.
inline bool LeaveProgramOut(char kind, u64 hash, u64 frame) {
    static const std::vector<u64> pixel = ProgramList("SHADGT_VR_DEV_SKIP_PS");
    static const std::vector<u64> compute = ProgramList("SHADGT_VR_DEV_SKIP_CS");
    static const bool tell = std::getenv("SHADGT_VR_DEV_TELL_PROGRAMS") != nullptr;
    if (kind == 'p' && HiddenNow(hash)) return true;
    const std::vector<u64>& list = kind == 'c' ? compute : pixel;
    const bool out = !list.empty() && std::ranges::find(list, hash) != list.end();
    if (!tell && !out) return false;
    static std::mutex mutex;
    static std::map<std::pair<char, u64>, u64> used;
    static u64 told_frame = 0, left_out = 0;
    std::scoped_lock lock{mutex};
    if (out && (++left_out == 1 || left_out % 20000 == 0)) {
        std::fprintf(stderr, "[programs] left out %llu, the last %c%llx\n", (unsigned long long)left_out, kind,
                     (unsigned long long)hash);
    }
    if (tell) {
        ++used[{kind, hash}];
        if (frame >= told_frame + 600) {
            told_frame = frame;
            for (const auto& [program, times] : used) {
                std::fprintf(stderr, "[programs] %llu %c%llx %llu\n", (unsigned long long)frame, program.first,
                             (unsigned long long)program.second, (unsigned long long)times);
            }
            used.clear();
        }
    }
    return out;
}

} // namespace Vulkan::RytyVr
#endif
