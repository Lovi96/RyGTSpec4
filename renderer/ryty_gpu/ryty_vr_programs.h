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
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"
#include "ryty_vr_ab.h"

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

/// DIAG-GT7-451: word "codes": each eye picture leaves out the depth tested draws of about half the pixel programs, those
/// whose code has the bit of this picture (0 to 11), and none in every 13th. The bits a surface is missing in are its
/// program's code. Needs the TAA off (SHADGT_VR_GAME_TAA=0 SHADGT_VR_JITTER=0).
inline std::atomic<s32> g_code_bit{-1}; ///< -1: none left out, not asked for; 12: none left out
inline u32 ProgramCode(u64 hash) {
    return u32(hash) * 0x9E3779B1u >> 20;
}

/// Word "hide=<first>-<last>" in SHADGT_VR_TEST's file: pixel programs with hashes in that range are not drawn.
inline bool HiddenNow(u64 hash) {
    static const char* const path = std::getenv("SHADGT_VR_TEST");
    if (!path) return false;
    static std::atomic<u64> range{~u64{0} >> 32 << 32}; // first above, last below: none
    static std::atomic<s64> read{};
    static std::atomic<u32> turns{}; // the clock costs more than the rest of this: read every 1024th draw
    const u32 turn = turns.load(std::memory_order_relaxed);
    turns.store(turn + 1, std::memory_order_relaxed);
    const s64 now = turn & 1023 ? read.load(std::memory_order_relaxed)
                                : std::chrono::steady_clock::now().time_since_epoch() / std::chrono::milliseconds(200);
    if (read.load(std::memory_order_relaxed) != now && read.exchange(now) != now) {
        char text[256]{};
        if (std::FILE* file = std::fopen(path, "rb")) {
            std::fread(text, 1, sizeof(text) - 1, file);
            std::fclose(file);
        }
        unsigned first = ~0u, last = 0;
        if (const char* at = std::strstr(text, "hide=")) if (std::sscanf(at, "hide=%x-%x", &first, &last) == 1) last = first; // (one alone is itself)
        range = u64{first} << 32 | last;
    }
    const u64 r = range.load(std::memory_order_relaxed);
    return u32(hash) >= u32(r >> 32) && u32(hash) <= u32(r);
}

/// Counts the program; whether its draw or dispatch is to be left out.
inline bool LeaveProgramOut(char kind, u64 hash, u64 frame, bool scene = false) {
    static const std::vector<u64> pixel = ProgramList("SHADGT_VR_DEV_SKIP_PS");
    static const std::vector<u64> compute = ProgramList("SHADGT_VR_DEV_SKIP_CS");
    static const bool tell = std::getenv("SHADGT_VR_DEV_TELL_PROGRAMS") != nullptr;
    if (kind == 'p' && (HiddenNow(hash) || (hash != 0 && u32(hash) == Ab::Hidden()))) return true;
    if (const s32 bit = g_code_bit.load(std::memory_order_relaxed); scene && bit >= 0 && ProgramCode(hash) >> bit & 1) return true;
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

/// DIAG-GT7-383: the word "drawlog" writes three frames' draws in order beside the words' file (.draws).
namespace DrawLog {
inline std::vector<std::string> lines;
inline bool On(u64 frame) { // the recorder's thread only
    static u64 first = 0;
    static std::chrono::steady_clock::time_point read{};
    static bool wanted = false;
    if (first && frame < first + 3) return frame >= first;
    if (first && !lines.empty()) {
        if (std::FILE* const file = std::fopen((std::string(std::getenv("SHADGT_VR_TEST")) + ".draws").c_str(), "w")) {
            for (const std::string& line : lines) std::fprintf(file, "%s\n", line.c_str());
            std::fclose(file);
        }
        lines.clear();
    }
    static u32 turn = 0;
    if (++turn & 1023) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - read < std::chrono::milliseconds(200)) return false;
    read = now;
    char text[256]{};
    const char* const path = std::getenv("SHADGT_VR_TEST");
    if (std::FILE* const file = path ? std::fopen(path, "rb") : nullptr) {
        std::fread(text, 1, sizeof(text) - 1, file);
        std::fclose(file);
    }
    const bool now_wanted = std::strstr(text, "drawlog") != nullptr;
    if (now_wanted && !wanted) first = frame + 1, lines.reserve(20000);
    wanted = now_wanted;
    return false;
}
inline void Add(std::string line) { lines.push_back(std::move(line)); }
} // namespace DrawLog

} // namespace Vulkan::RytyVr
#endif
