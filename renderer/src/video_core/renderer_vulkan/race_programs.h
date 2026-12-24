// SPDX-FileCopyrightText: Copyright 2026 RyGT contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-810: which stored pipelines the race that loads now can draw with: those whose programs all lie
// in the game's memory. GT7 reads a track's and its cars' programs while it loads; a program's footer
// (AmdGpu::BinaryInfo, "OrbShdr") names its hash. In four races every one of the 1,372 to 1,979 stored
// pipelines that weren't in memory was found this way (2026-12-23), and it needs no list of tracks or cars.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>

#include "common/read_capture.h"
#include "common/thread.h"
#include "common/types.h"
#include "video_core/amdgpu/regs_shader.h"

namespace Vulkan::RacePreload {

class Programs {
public:
    static constexpr size_t Stages = 6;
    struct Row {
        u64 key;                      ///< the pipeline's key hash
        std::array<u64, Stages> programs; ///< 0: no such stage
    };

    void Set(std::vector<Row>&& all) {
        rows = std::move(all);
        users.clear();
        for (u32 i = 0; i < rows.size(); ++i) {
            const auto& programs = rows[i].programs;
            for (size_t s = 0; s < Stages; ++s) {
                // A program that stands in two stages is waited for once.
                if (programs[s] && std::find(programs.begin(), programs.begin() + s, programs[s]) == programs.begin() + s) {
                    users[programs[s]].push_back(i);
                }
            }
        }
    }
    size_t Count() const { return rows.size(); }
    size_t Seen() const { return seen.size(); }

    /// A new race: nothing has been seen.
    void Reset() {
        seen.clear();
        missing.assign(rows.size(), 0);
        for (const auto& [program, list] : users) {
            for (const u32 i : list) ++missing[i];
        }
    }

    /// One pass over the guest memory from `low` to `high` on `width` threads. ready(key hash) comes once in a
    /// race for each pipeline whose programs have all been seen; one call at a time. Returns the bytes read.
    template <typename Ready, typename Stop>
    u64 Sweep(u64 low, u64 high, u32 width, Ready&& ready, Stop&& stop) {
        std::vector<std::pair<u64, u32>> blocks;
        MEMORY_BASIC_INFORMATION mbi{};
        for (u64 a = low; a < high && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) == sizeof(mbi);) {
            const u64 base = reinterpret_cast<u64>(mbi.BaseAddress), end = base + mbi.RegionSize;
            if (Readable(mbi)) {
                const u64 last = std::min(end, high);
                for (u64 at = std::max(a, base); at < last; at += Block) blocks.emplace_back(at, u32(std::min(Block, last - at)));
            }
            if (end <= a) break;
            a = end;
        }
        std::atomic<size_t> next{0};
        std::atomic<u64> read{0};
        std::mutex mutex;
        const auto work = [&] {
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
            std::vector<u8> buffer(Block + Footer);
            std::vector<u64> found;
            for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < blocks.size() && !stop();) {
                found.clear();
                read.fetch_add(Read(blocks[i].first, blocks[i].second, buffer, found), std::memory_order_relaxed);
                if (found.empty()) continue;
                std::scoped_lock lk{mutex};
                for (const u64 program : found) {
                    if (!seen.insert(program).second) continue;
                    const auto it = users.find(program);
                    if (it == users.end()) continue;
                    for (const u32 row : it->second) {
                        if (--missing[row] == 0) ready(rows[row].key);
                    }
                }
            }
        };
        std::vector<std::jthread> threads;
        try {
            for (u32 i = 0; i < width; ++i) threads.emplace_back(work);
        } catch (const std::system_error&) { // fewer threads, or none: the next pass tries again
        }
        threads.clear(); // joins
        return read.load();
    }

private:
    static constexpr u64 Block = u64{1} << 20;
    static constexpr size_t Footer = sizeof(AmdGpu::BinaryInfo);

    /// As shader_capture.cpp's ReadableView: the game's mapped memory, never video memory's views.
    static bool Readable(const MEMORY_BASIC_INFORMATION& mbi) {
        const DWORD prot = mbi.Protect & 0xff;
        return mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED &&
               !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) &&
               (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READ ||
                prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_WRITECOPY);
    }

    static u64 Read(u64 at, u32 size, std::vector<u8>& buffer, std::vector<u64>& found) {
        MEMORY_BASIC_INFORMATION now{};
        if (VirtualQuery(reinterpret_cast<void*>(at), &now, sizeof(now)) != sizeof(now) || !Readable(now)) return 0;
        const u64 end = reinterpret_cast<u64>(now.BaseAddress) + now.RegionSize;
        const size_t length = size_t(std::min<u64>(u64{size} + Footer, end - at)); // a footer read whole
        if (length < Footer || !Core::RytyMemory::GuardedCopy(buffer.data(), reinterpret_cast<const void*>(at), length)) return 0;
        const auto& sig = AmdGpu::BinaryInfo::signature_ref;
        u32 first;
        std::memcpy(&first, sig.data(), 4);
        // All 34,000 footers seen stood on 4 bytes. 64 bytes at a time: nearly none holds one.
        const size_t last = length - Footer;
        for (size_t block = 0; block <= last; block += 64) {
            u32 words[16]{};
            std::memcpy(words, buffer.data() + block, std::min<size_t>(64, length - block));
            u32 any = 0;
            for (const u32 word : words) any |= u32(word == first);
            if (!any) continue;
            for (size_t o = block; o < block + 64 && o <= last; o += 4) {
                if (std::memcmp(buffer.data() + o, sig.data(), sig.size()) != 0) continue;
                AmdGpu::BinaryInfo info;
                std::memcpy(&info, buffer.data() + o, sizeof(info));
                if (info.shader_hash != 0) found.push_back(info.shader_hash);
            }
        }
        return length;
    }

    std::vector<Row> rows;
    std::unordered_map<u64, std::vector<u32>> users; ///< program -> rows
    std::vector<u8> missing;                         ///< per row: its programs not seen yet
    std::unordered_set<u64> seen;
};

} // namespace Vulkan::RacePreload
