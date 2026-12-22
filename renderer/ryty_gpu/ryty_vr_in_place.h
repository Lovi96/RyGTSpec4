// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include <windows.h>

#include <xxhash.h>

#include "core/memory.h"

/// DIAG-GT7-762 (test builds, SHADGT_VR_WATCH_IN_PLACE=1): which guest memory that the card reads where it lies is written
/// by the game before the card is done with the frame. Each range is hashed when it is bound and again at the frame's end on
/// the card; those that differ are counted by 64 KB block, apart for frames after which the next was built early.
#ifdef RYGT_VR_DEV
extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif
namespace Vulkan::RytyVr::InPlaceWatch {
#ifdef RYGT_VR_DEV
inline const bool g_on = std::getenv("SHADGT_VR_WATCH_IN_PLACE") != nullptr;
struct Range {
    std::uint64_t address, hash;
    std::uint32_t size, from;
    std::array<std::uint64_t, 4> bound; ///< shader, address, size, written by the card lately
    std::shared_ptr<std::vector<std::uint8_t>> bytes{}; ///< of the draws' small buffers, to show what changed
};
inline bool Small(const std::array<std::uint64_t, 4>& bound) { return bound[2] == 0x1590; }
inline thread_local std::array<std::uint64_t, 4> g_bound{};
inline thread_local std::uint64_t g_bound_hash{};
inline std::map<std::uint32_t, std::array<void*, 7>> g_stacks; ///< by a hash of it: who asked for the range
inline std::uint32_t Caller() {
    std::array<void*, 7> frames{};
    unsigned long hash = 0;
    RtlCaptureStackBackTrace(2, 7, frames.data(), &hash);
    g_stacks.try_emplace(hash, frames);
    return hash;
}
inline std::mutex g_mutex;
inline std::vector<Range> g_now;
inline std::unordered_set<std::uint64_t> g_have;
inline std::deque<std::vector<Range>> g_frames;
inline std::unordered_set<std::uint64_t> g_written;             ///< pages the card itself writes in the frame being recorded
inline std::deque<std::unordered_set<std::uint64_t>> g_writes;  ///< and in those before, the newest last

inline std::uint64_t g_small{}; ///< the 16 KB one of those lies in
inline std::uint64_t Hash(std::uint64_t address, std::uint32_t size) {
    static thread_local std::array<std::uint8_t, 65536> bytes;
    return Core::RytyMemory::GuardedCopy(bytes.data(), reinterpret_cast<const void*>(address), size) ? XXH3_64bits(bytes.data(), size) : 0;
}
inline void Note(std::uint64_t address, std::uint64_t size, std::uint32_t) {
    if (!g_on || size == 0) return;
    std::scoped_lock lock{g_mutex};
    const std::uint32_t from = Caller();
    const std::uint64_t end = address + std::min<std::uint64_t>(size, 1 << 20);
    for (std::uint64_t at = address; at < end;) { // by 4 KB page
        const std::uint64_t to = std::min(end, (at | 4095) + 1);
        if (g_have.insert(at * 4096 + (to - at) % 4096).second && g_now.size() < 100000) {
            g_now.push_back({at, Hash(at, std::uint32_t(to - at)), std::uint32_t(to - at), from, g_bound});
            if (Small(g_bound)) {
                g_now.back().bytes = std::make_shared<std::vector<std::uint8_t>>(to - at);
                Core::RytyMemory::GuardedCopy(g_now.back().bytes->data(), reinterpret_cast<const void*>(at), to - at);
                g_small = at >> 14;
            }
        }
        at = to;
    }
}
/// The card itself writes there: a difference says nothing.
inline void Written(std::uint64_t address, std::uint64_t size) {
    if (!g_on || size == 0) return;
    std::scoped_lock lock{g_mutex};
    if (g_small && address >> 14 <= g_small && (address + size - 1) >> 14 >= g_small) {
        static std::map<std::array<std::uint64_t, 3>, int> seen;
        if (seen.size() < 60 && seen.try_emplace({address, size, g_bound_hash}, 0).second) {
            std::fprintf(stderr, "[in place] near the small one the card writes %llx+%llx (shader %llx, caller %u)\n", (unsigned long long)address, (unsigned long long)size,
                         (unsigned long long)g_bound_hash, Caller());
        }
    }
    for (std::uint64_t page = address >> 12; page <= (address + size - 1) >> 12; ++page) g_written.insert(page);
}
/// The recorder is done with a frame.
inline void Recorded() {
    if (!g_on) return;
    std::scoped_lock lock{g_mutex};
    g_frames.push_back(std::move(g_now));
    g_now.clear();
    g_have.clear();
    g_writes.push_back(std::move(g_written));
    g_written.clear();
}
/// The card is done with the oldest.
inline void Done(bool early) {
    if (!g_on) return;
    struct Count {
        std::uint64_t ranges[2]{}, bytes[2]{};
        std::uint32_t from = 0;
    };
    static std::map<std::uint64_t, Count> blocks;
    static std::uint64_t frames[2]{}, checked[2]{};
    static std::map<std::uint32_t, Count> callers;
    static std::map<std::array<std::uint64_t, 4>, Count> binds;
    static std::map<std::array<std::uint64_t, 3>, Count> pages;
    std::vector<Range> ranges;
    std::unordered_set<std::uint64_t> written, now_written;
    {
        std::scoped_lock lock{g_mutex};
        if (g_frames.empty()) return;
        ranges = std::move(g_frames.front());
        g_frames.pop_front();
        // the frame's own, those of the three before it (still to come when a range was hashed) and of the one after
        while (g_writes.size() > g_frames.size() + 4) g_writes.pop_front();
        for (const auto& one : g_writes) written.insert(one.begin(), one.end());
        now_written = g_written;
    }
    ++frames[early], checked[early] += ranges.size();
    static std::map<std::array<std::uint64_t, 4>, std::uint64_t> used; ///< in how many frames: memory taken by turns is used in every second
    std::map<std::array<std::uint64_t, 4>, bool> here;
    for (const Range& range : ranges) here[range.bound] = true;
    for (const auto& [bound, yes] : here) ++used[bound];
    for (const Range& range : ranges) {
        if (Hash(range.address, range.size) == range.hash) continue;
        if (static int told = 0; range.bytes && told < 40) {
            std::vector<std::uint8_t> now(range.bytes->size());
            Core::RytyMemory::GuardedCopy(now.data(), reinterpret_cast<const void*>(range.address), now.size());
            int n = 0, first = -1, last = -1;
            for (size_t i = 0; i + 4 <= now.size(); i += 4) {
                if (std::memcmp(&now[i], &(*range.bytes)[i], 4) != 0) ++n, last = int(i), first = first < 0 ? int(i) : first;
            }
            if (n) {
                ++told;
                std::fprintf(stderr, "[in place] small %llx of %llx %s%s: %d words differ, %x..%x:", (unsigned long long)range.address, (unsigned long long)range.bound[0],
                             early ? "early" : "after", written.contains(range.address >> 12) ? " (page written by the card)" : "", n, first, last);
                for (int i = first, k = 0; i <= last && k < 6; i += 4) {
                    std::uint32_t was, is;
                    std::memcpy(&was, &(*range.bytes)[i], 4), std::memcpy(&is, &now[i], 4);
                    if (was != is) std::fprintf(stderr, " %x:%08x>%08x", i, was, is), ++k;
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (written.contains(range.address >> 12)) continue;
        Count& by = callers[range.from];
        ++by.ranges[early], by.bytes[early] += range.size;
        ++binds[range.bound].ranges[early];
        // which page, and does the frame being recorded write it on the card?
        ++pages[{range.address >> 12, std::uint64_t(now_written.contains(range.address >> 12)), range.bound[0]}].ranges[early];
        Count& count = blocks[range.address >> 16];
        ++count.ranges[early], count.bytes[early] += range.size, count.from = range.from;
    }
    if ((frames[0] + frames[1]) % 1000 != 0) return;
    std::fprintf(stderr, "[in place] %llu frames built after (%llu ranges), %llu early (%llu): changed before the card was done, a 100 frames\n",
                 (unsigned long long)frames[0], (unsigned long long)checked[0], (unsigned long long)frames[1], (unsigned long long)checked[1]);
    std::vector<std::pair<double, std::uint64_t>> order;
    for (const auto& [block, count] : blocks) {
        order.emplace_back(-(100.0 * count.ranges[1] / std::max<double>(1, double(frames[1])) - 100.0 * count.ranges[0] / std::max<double>(1, double(frames[0]))), block);
    }
    std::ranges::sort(order);
    for (size_t i = 0; i < order.size() && i < 40; ++i) {
        const Count& count = blocks[order[i].second];
        std::string by;
        for (void* const at : g_stacks[count.from]) by += " " + std::to_string(at ? std::uintptr_t(at) - std::uintptr_t(&__ImageBase) : 0);
        std::fprintf(stderr, "[in place]   %llx0000 by%s: %.1f after, %.1f early\n", (unsigned long long)order[i].second, by.c_str(),
                     100.0 * count.ranges[0] / std::max<double>(1, double(frames[0])), 100.0 * count.ranges[1] / std::max<double>(1, double(frames[1])));
    }
    for (const auto& [from, count] : callers) {
        std::string by;
        for (void* const at : g_stacks[from]) by += " " + std::to_string(at ? std::uintptr_t(at) - std::uintptr_t(&__ImageBase) : 0);
        std::fprintf(stderr, "[in place] all by%s: %.1f after, %.1f early\n", by.c_str(), 100.0 * count.ranges[0] / std::max<double>(1, double(frames[0])),
                     100.0 * count.ranges[1] / std::max<double>(1, double(frames[1])));
    }
    for (const auto& [bound, count] : binds) {
        std::fprintf(stderr, "[in place] bound %llx: %llx+%llx%s: %llu after, %llu early; used in %llu frames\n", (unsigned long long)bound[0], (unsigned long long)bound[1],
                     (unsigned long long)bound[2], bound[3] ? " (card wrote lately)" : "", (unsigned long long)count.ranges[0], (unsigned long long)count.ranges[1], (unsigned long long)used[bound]);
    }
    for (const auto& [page, count] : pages) {
        std::fprintf(stderr, "[in place] page %llx000 of %llx%s: %llu after, %llu early\n", (unsigned long long)page[0], (unsigned long long)page[2],
                     page[1] ? " (card writes it in the newest frame)" : "", (unsigned long long)count.ranges[0], (unsigned long long)count.ranges[1]);
    }
    pages.clear();
    used.clear();
    binds.clear();
    callers.clear();
    blocks.clear();
    frames[0] = frames[1] = checked[0] = checked[1] = 0;
}
#else
inline constexpr bool g_on = false;
inline void Note(std::uint64_t, std::uint64_t, std::uint32_t) {}
inline std::array<std::uint64_t, 4> g_bound{};
inline std::uint64_t g_bound_hash{};
inline void Written(std::uint64_t, std::uint64_t) {}
inline void Recorded() {}
inline void Done(bool) {}
#endif
} // namespace Vulkan::RytyVr::InPlaceWatch
