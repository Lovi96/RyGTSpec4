// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#include "common/types.h"

// FIX-GT7-458: what shaders wrote into regions this frame and the last, so that a page of guest memory copied
// in after a CPU write does not go over it. RefreshRegion copies such a page whole when the CPU had not written
// it for 600 frames: guest memory never got what the GPU wrote there (FIX-194 writes back into recently written
// pages only). GT7 culls instances on the GPU and draws them with arguments the GPU wrote (cs 0x5972569e,
// 0x542d1c1c). Were the CPU's first write to such a page to fall between the culling and its draw, the draw
// would read old bytes as its instance count. Found by reading the code while looking for the lost device
// (FIX-GT7-460); in the runs since no page with arguments or counters in a region was copied again in time to do
// harm. FIX-GT7-459 (per_frame_shadow.h) is the same fault in another copy, and there it did happen.
// SHADGT_KEEP_CARD_WRITES=0: as before.
namespace Vulkan::CardWrites {

constexpr u64 MaxSize = 64 * 1024; ///< larger writes are no draw arguments and would make the lists long
constexpr u32 PageWords = 1024;

struct Frame {
    u64 number = ~u64{0};
    std::vector<std::pair<VAddr, VAddr>> writes;
    std::bitset<65536> pages; ///< by the page number's low bits: most pages are ruled out by one look
};
// All under NativeRenderer::mutex, as the regions.
inline std::array<Frame, 2> g_frames;
/// FIX-GT7-459, the per-frame copy: pages due again while the GPU was still at their frame, ranges the GPU wrote
/// that were due to go then for their age or for a change of the guest's bytes, the frame of the last, and ranges
/// read a frame after they were written.
inline u64 g_early_pages = 0, g_early_owned = 0, g_early_changed = 0, g_last_early = 0, g_next_reads = 0;
inline u64 g_changed_now = 0; ///< changed by the game in the frame that reads them
inline u64 g_pages_kept = 0, g_words_kept = 0, g_last_kept = 0, g_unknown = 0;

/// DIAG-GT7-459: a range the GPU wrote in frame `written` for draws of the next one, which it had still to do in
/// `frame`, when the page was copied again. Before the fix the guest's old bytes went over it.
struct Saved {
    VAddr base = 0;
    u64 size = 0, written = 0, frame = 0;
    u32 kind = 0;  ///< 0: due to go for its age, 1: changed by the game, 2: changed in the frame that reads it
    u32 worst = 0; ///< test builds: the largest second word of five in those bytes, a draw's instance count
};
inline std::array<Saved, 64> g_saved;
inline u64 g_saved_count = 0;

inline void NoteSaved(VAddr base, u64 size, u64 written, u64 frame, u32 kind) {
    u32 worst = 0;
#ifdef RYGT_VR_DEV
    for (u64 at = 4; at + 4 <= size; at += 20) worst = std::max(worst, *reinterpret_cast<const u32*>(base + at));
#endif
    g_saved[g_saved_count++ % g_saved.size()] = {base, size, written, frame, kind, worst};
}

/// DIAG-GT7-458: the last draws with arguments in memory, for the report of a lost device.
struct IndirectDraw {
    u64 frame = 0, vertex_program = 0;
    VAddr arguments = 0;
    u64 tick = 0; ///< the GPU is done with it at this one
};
inline std::array<IndirectDraw, 4096> g_draws; ///< some eight frames
/// The per-frame copy, mapped: the arguments as the GPU has them can be read there while it hangs.
inline const u8* g_copy = nullptr;
inline VAddr g_copy_begin = 0;
inline u64 g_copy_size = 0;
inline u64 (*g_done_tick)() = nullptr; ///< how far the GPU is, as last known; 0: not known
inline u64 g_draw_count = 0;
inline u32 g_not_read = 0; ///< TellLargest: draws the GPU is not done with whose arguments lie outside the copy

inline void NoteDraw(u64 frame, u64 vertex_program, VAddr arguments, u64 tick) {
    g_draws[g_draw_count++ % g_draws.size()] = {frame, vertex_program, arguments, tick};
}

/// DIAG-GT7-460: the largest draws the GPU is not done with, by indices times instances, with their arguments as they
/// are in video memory now (of those it is done with the game has the memory again, for other things).
/// `read(to, from, bytes)`: false if it can't be read. `say(draw, words)`, the largest first. Returns how many
/// could be read.
template <typename Read, typename Say>
u32 TellLargest(Read&& read, Say&& say) {
    struct Found {
        u64 work = 0;
        IndirectDraw draw;
        std::array<u32, 5> words{};
    };
    std::array<Found, 8> most{};
    u32 seen = 0;
    g_not_read = 0;
    const u64 done = g_done_tick ? g_done_tick() : 0, count = std::min<u64>(g_draw_count, g_draws.size());
    for (u64 back = 0; back < count; ++back) {
        Found f{.draw = g_draws[(g_draw_count - 1 - back) % g_draws.size()]};
        if (f.draw.tick <= done) break;
        const u64 at = f.draw.arguments - g_copy_begin;
        if (!g_copy || f.draw.arguments < g_copy_begin || at + 20 > g_copy_size || !read(f.words.data(), g_copy + at, 20)) {
            ++g_not_read;
            continue;
        }
        ++seen;
        f.work = u64{f.words[0]} * f.words[1];
        for (Found& m : most) {
            if (f.work > m.work) std::swap(f, m);
        }
    }
    for (const Found& m : most) {
        if (m.work) say(m.draw, m.words);
    }
    return seen;
}

/// A shader's write of [address, address + size), noted before it is recorded.
inline void Note(VAddr address, u64 size, u64 frame) {
    if (size == 0 || size > MaxSize) return;
    Frame& f = g_frames[frame & 1];
    if (f.number != frame) {
        f.number = frame;
        f.writes.clear();
        f.pages.reset();
    }
    // PERF-GT7-834: each job of GT7's culling writes the same two tables, one after the other. With only the last one looked at
    // SUGO's 400 jobs a frame put 800 lines here, and CopyAround goes through all of two frames' for each page it copies.
    const std::pair<VAddr, VAddr> range{address, address + size};
    const auto recent = f.writes.end() - std::min<std::ptrdiff_t>(std::ptrdiff_t(f.writes.size()), 4);
    if (std::find(recent, f.writes.end(), range) != f.writes.end()) return;
    f.writes.push_back(range);
    for (VAddr page = address >> 12; page <= (address + size - 1) >> 12; ++page) f.pages.set(page & 0xffff);
}

/// Whether the GPU may have written into a page this frame or the last.
inline bool MayTouch(VAddr page, u64 frame) {
    for (const Frame& f : g_frames)
        if (f.number + 1 >= frame && f.number <= frame && f.pages.test((page >> 12) & 0xffff)) return true;
    return false;
}

/// Copies a page of guest memory in without the words the GPU wrote lately and the CPU left alone.
/// `now` and `before`: the page now and before the CPU's first write. `changed_only`: only what the CPU changed.
/// False: the GPU wrote nothing there, nothing was copied. `copy(offset, bytes)`.
template <typename Copy>
bool CopyAround(VAddr page, u64 bytes, u64 frame, const u8* now, const u8* before, bool changed_only, Copy&& copy) {
    std::bitset<PageWords> card;
    for (const Frame& f : g_frames) {
        if (f.number + 1 < frame || f.number > frame) continue;
        for (const auto& [begin, end] : f.writes) {
            if (begin >= page + bytes || end <= page) continue;
            const u64 from = (std::max(begin, page) - page + 3) / 4, to = (std::min(end, page + bytes) - page) / 4;
            for (u64 w = from; w < to; ++w) card.set(w);
        }
    }
    if (card.none()) return false;
    std::array<u32, PageWords> a, b;
    std::memcpy(a.data(), now, bytes);
    std::memcpy(b.data(), before, bytes);
    const u32 words = static_cast<u32>(bytes / 4);
    u32 kept = 0, run = words, last = 0; // run: the open run's first word (words: none), last: past its last
    for (u32 w = 0; w < words; ++w) {
        const bool changed = a[w] != b[w];
        if (changed || (!changed_only && !card[w])) {
            if (run == words) run = w;
            last = w + 1;
            continue;
        }
        kept += card[w];
        // Changed pieces less than 64 bytes apart go in one copy, unless the GPU wrote between them.
        if (run != words && (card[w] || w - last >= 16)) {
            copy(u64{run} * 4, u64{last - run} * 4);
            run = words;
        }
    }
    if (run != words) copy(u64{run} * 4, u64{last - run} * 4);
    if (kept) {
        ++g_pages_kept;
        g_words_kept += kept;
        g_last_kept = frame;
    }
    return true;
}

} // namespace Vulkan::CardWrites
