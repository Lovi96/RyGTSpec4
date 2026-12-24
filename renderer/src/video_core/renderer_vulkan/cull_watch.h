// DIAG-GT7-457 (RYGT_CULL_WATCH=1, test builds): what GT7's culling passes leave for the draws it feeds.
#pragma once
#ifdef RYGT_VR_DEV
#include <array>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <vector>
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan::CullWatch {

constexpr u64 Cull = 0x5972569e, Sum = 0x9c199f98, List = 0x7dd8d7b6, Args = 0x542d1c1c, Fill = 0xabe484108a360b66;
constexpr u32 SlotSize = 32 * 1024, Slots = 1024;
struct Copy {
    u32 slot, kind; ///< kind 0: counters before the culling, 1: counters after it, 2: arguments, 3: the draws' table
    u64 tick, frame, round, groups;
    VAddr base;
    u32 size;
};
struct Range { VAddr base; u64 size, frame, round; vk::Buffer buffer; u64 offset; VAddr over_from, over_to; const char* why; u32 worst; };
inline std::unique_ptr<Native::Rhi::Buffer> g_none;
inline std::vector<Copy> g_copies;
inline std::array<Range, 256> g_ranges{};
inline Range g_counters{};
inline const char* g_why = "";
inline std::array<VAddr, 1024> g_counter_base{};
inline u64 g_guest_counts = 0, g_guest_huge = 0;
inline u32 g_guest_worst = 0;
inline u64 g_overs = 0, g_over_draws = 0;
inline u64 g_round = 0, g_groups = 0, g_next = 0, g_range = 0, g_said = 0;
inline std::map<u64, std::array<u64, 3>> g_order; ///< program: barrier before it, none, unsynced
inline u64 g_max_instances = 0, g_max_first = 0, g_rounds_read = 0, g_draws = 0, g_draws_unknown = 0, g_draws_old = 0, g_draws_moved = 0, g_draws_next = 0;
inline std::map<u64, std::array<u64, 3>> g_vs; ///< vertex program: draws, unknown arguments, old ones

inline bool Is(u64 p) { return p == Cull || p == Sum || p == List || p == Args; }
inline u64 g_not_clear = 0; ///< rounds with a counter that is not 0 before them (more than one culling in a round counts too)
inline bool Say() { return g_said++ < 300; }

inline void Order(u64 p, bool barrier, bool unsynced) {
    auto& o = g_order[p];
    ++o[barrier ? 0 : 1];
    o[2] += unsynced;
}

/// Guest memory (`bytes`) goes over [from, from + size) of a region.
inline void Over(VAddr from, u64 size, const u8* bytes, const char* why) {
    if (!g_range) return;
    const auto over = [&](Range& x, u32 stride, u32 field) {
        if (!x.size || from >= x.base + x.size || x.base >= from + size) return;
        ++g_overs;
        const VAddr a = std::max(from, x.base), b = std::min(from + size, x.base + x.size);
        x.over_from = x.over_to ? std::min(x.over_from, a) : a;
        x.over_to = std::max(x.over_to, b), x.why = why;
        for (VAddr at = x.base + field; at + 4 <= b; at += stride)
            if (u32 v; at >= a) std::memcpy(&v, bytes + (at - from), 4), x.worst = std::max(x.worst, v);
    };
    for (auto& x : g_ranges) over(x, 20, 4);
    over(g_counters, 8, 0);
}

inline void Counters(VAddr base, u64 frame) {
    if (g_counters.base == base && g_counters.over_to && Say())
        std::fprintf(stderr, "[cull] OVERWRITTEN: frame %llu round %llu makes arguments of counters %llx after a page refresh (%s) put guest memory over %llx to %llx; largest count there %u\n", (unsigned long long)frame, (unsigned long long)g_round, (unsigned long long)base, g_counters.why, (unsigned long long)g_counters.over_from, (unsigned long long)g_counters.over_to, g_counters.worst);
}

/// False: its arguments are old bytes, the draw must not run.
inline bool Draw(VAddr at, vk::Buffer buffer, u64 offset, u64 vs, u64 frame) {
    ++g_draws;
    auto& v = g_vs[vs];
    ++v[0];
    const Range* best = nullptr;
    for (const auto& x : g_ranges)
        if (x.size && at >= x.base && at + 20 <= x.base + x.size && (!best || x.round > best->round)) best = &x;
    if (!best) { ++g_draws_unknown, ++v[1]; return true; }
    // What the draw would get if the guest's bytes went over its arguments.
    if (const u32* old = reinterpret_cast<const u32*>(at); old[1] != 0) {
        ++g_guest_counts;
        g_guest_worst = std::max(g_guest_worst, old[1]);
        if (old[1] > 100'000) {
            ++g_guest_huge;
            static u32 lines = 0;
            if (lines++ < 60) std::fprintf(stderr, "[cull] GUEST BYTES: frame %llu draw vs %llx, arguments %llx of frame %llu: in guest memory %08x %08x %08x %08x %08x, %u instances\n", (unsigned long long)frame, (unsigned long long)vs, (unsigned long long)at, (unsigned long long)best->frame, old[0], old[1], old[2], old[3], old[4], old[1]);
        }
    }
    const bool over = best->over_to > at && best->over_from < at + 20;
    if (over) {
        ++g_over_draws;
        if (Say()) std::fprintf(stderr, "[cull] OVERWRITTEN: frame %llu draw vs %llx reads arguments %llx of round %llu (frame %llu, %llx+%llx) after a page refresh (%s) put guest memory over %llx to %llx; largest instance count there %u\n", (unsigned long long)frame, (unsigned long long)vs, (unsigned long long)at, (unsigned long long)best->round, (unsigned long long)best->frame, (unsigned long long)best->base, (unsigned long long)best->size, best->why, (unsigned long long)best->over_from, (unsigned long long)best->over_to, best->worst);
    }
    g_draws_next += best->frame + 1 == frame;
    if (best->frame + 1 < frame) {
        ++g_draws_old, ++v[2];
        if (Say()) std::fprintf(stderr, "[cull] frame %llu draw vs %llx reads arguments %llx written in frame %llu (round %llu)\n", (unsigned long long)frame, (unsigned long long)vs, (unsigned long long)at, (unsigned long long)best->frame, (unsigned long long)best->round);
    }
    if (best->buffer != buffer || best->offset + (at - best->base) != offset) {
        ++g_draws_moved;
        if (Say()) std::fprintf(stderr, "[cull] frame %llu draw vs %llx reads arguments %llx from another buffer than round %llu wrote (frame %llu)\n", (unsigned long long)frame, (unsigned long long)vs, (unsigned long long)at, (unsigned long long)best->round, (unsigned long long)best->frame);
    }
    return !over;
}

/// Does the game put something else where the arguments of a draw are while the card is not done with it? Once this
/// memory is used again it holds floats: -1.0 as an instance count is 3.2 billion.
inline u64 g_new_seen = 0, g_new_early = 0, g_new_other = 0;
inline std::array<u64, 10> g_new_after{}; ///< by frames since the draw
inline std::array<u64, 4096> g_new_id{};
inline void Reused(Semaphore& gpu, u64 frame) {
    static u64 whole = 0;
    const bool all = std::exchange(whole, frame) != frame;
    const u64 done = gpu.KnownGpuTick(), count = std::min<u64>(CardWrites::g_draw_count, CardWrites::g_draws.size());
    for (u64 back = 0; back < count; ++back) {
        const u64 id = CardWrites::g_draw_count - 1 - back, slot = id % CardWrites::g_draws.size();
        const auto d = CardWrites::g_draws[slot];
        if (!all && d.tick <= done) break;
        if (g_new_id[slot] == id + 1) continue;
        std::array<u32, 5> w{};
        if (!Core::RytyMemory::GuardedCopy(w.data(), reinterpret_cast<const void*>(d.arguments), 20)) continue;
        if (d.tick > done && (w[0] | w[1] | w[2] | w[3] | w[4])) ++g_new_other;
        if (w[1] <= 100'000) continue;
        g_new_id[slot] = id + 1;
        ++g_new_seen, ++g_new_after[std::min<u64>(frame - d.frame, 9)];
        if (d.tick <= done) continue;
        gpu.Refresh();
        if (d.tick <= gpu.KnownGpuTick()) continue;
        if (g_new_early++ < 60) std::fprintf(stderr, "[cull] USED AGAIN TOO EARLY: frame %llu, vs %llx of frame %llu, arguments %llx, now %08x %08x %08x %08x %08x in guest memory, the card is %llu lists behind\n", (unsigned long long)frame, (unsigned long long)d.vertex_program, (unsigned long long)d.frame, (unsigned long long)d.arguments, w[0], w[1], w[2], w[3], w[4], (unsigned long long)(d.tick - gpu.KnownGpuTick()));
    }
}

inline void Read(const u8* mapped, u64 done, u64 frame) {
    for (const Copy& c : g_copies) if (c.kind == 1) g_counter_base[c.round % 1024] = c.base; // the sum has no other buffer
    std::erase_if(g_copies, [&](const Copy& c) {
        if (c.tick > done) return false;
        const u32* w = reinterpret_cast<const u32*>(mapped + u64{c.slot} * SlotSize);
        const u32 n = c.size / 4;
        if (c.kind == 0) {
            if (g_counter_base[c.round % 1024] != c.base) return true; // the instance list
            u32 bad = 0, first = 0;
            for (u32 i = 0; i + 1 < n; i += 2) if (w[i]) { if (!bad++) first = i; }
            g_not_clear += bad != 0;
            if (bad && Say()) std::fprintf(stderr, "[cull] frame %llu round %llu: %u of %u counters at %llx not 0 before the culling, first [%u] = %x %x\n", (unsigned long long)c.frame, (unsigned long long)c.round, bad, n / 2, (unsigned long long)c.base, first / 2, w[first], w[first + 1]);
        } else if (c.kind == 1) {
            u64 sum = 0;
            for (u32 i = 0; i + 1 < n; i += 2) sum += w[i];
            if (sum > c.groups * 64 && Say()) std::fprintf(stderr, "[cull] frame %llu round %llu: counters at %llx add up to %llu, more than %llu groups can count\n", (unsigned long long)c.frame, (unsigned long long)c.round, (unsigned long long)c.base, (unsigned long long)sum, (unsigned long long)c.groups);
        } else if (c.kind == 2) {
            ++g_rounds_read;
            for (u32 i = 0; i + 4 < n; i += 5) {
                g_max_instances = std::max<u64>(g_max_instances, w[i + 1]);
                g_max_first = std::max<u64>(g_max_first, w[i + 4]);
                if ((w[i + 1] > 12288 || w[i] > 1'000'000 || w[i + 4] > 100'000) && Say())
                    std::fprintf(stderr, "[cull] frame %llu round %llu: arguments [%u] at %llx: %x %x %x %x %x\n", (unsigned long long)c.frame, (unsigned long long)c.round, i / 5, (unsigned long long)c.base, w[i], w[i + 1], w[i + 2], w[i + 3], w[i + 4]);
            }
        }
        return true;
    });
    static u64 saved = 0, saved_args = 0;
    static u32 saved_worst = 0;
    for (saved = std::max(saved, CardWrites::g_saved_count - std::min<u64>(CardWrites::g_saved_count, CardWrites::g_saved.size())); saved < CardWrites::g_saved_count; ++saved) {
        const auto& x = CardWrites::g_saved[saved % CardWrites::g_saved.size()];
        const bool args = std::ranges::any_of(g_ranges, [&](const Range& a) { return a.size && a.base == x.base; });
        static constexpr const char* names[]{"SAVED", "CHANGED BY THE GAME", "CHANGED IN ITS OWN FRAME"};
        saved_args += args;
        if (args) saved_worst = std::max(saved_worst, x.worst);
        if (x.kind != 0 || Say()) std::fprintf(stderr, "[cull] %s: %s %llx+%llx of frame %llu, page copied again in frame %llu before the card was done; largest count in the guest's bytes %u\n", names[x.kind], args ? "arguments" : "other data", (unsigned long long)x.base, (unsigned long long)x.size, (unsigned long long)x.written, (unsigned long long)x.frame, x.worst);
    }
    static u64 told = 0;
    if (frame < told + 600) return;
    told = frame;
    std::fprintf(stderr, "[cull] frame %llu: %llu rounds read, most instances %llu, highest first %llu; indirect draws %llu, unknown %llu, old %llu, moved %llu; refreshed over %llu, drawn from such %llu; counters not 0 before %llu\n", (unsigned long long)frame, (unsigned long long)g_rounds_read, (unsigned long long)g_max_instances, (unsigned long long)g_max_first, (unsigned long long)g_draws, (unsigned long long)g_draws_unknown, (unsigned long long)g_draws_old, (unsigned long long)g_draws_moved, (unsigned long long)g_overs, (unsigned long long)g_over_draws, (unsigned long long)g_not_clear);
    std::fprintf(stderr, "[cull]   FIX-GT7-458: %llu pages kept %llu words of the card, last in frame %llu; %llu pages without a copy of before\n", (unsigned long long)CardWrites::g_pages_kept, (unsigned long long)CardWrites::g_words_kept, (unsigned long long)CardWrites::g_last_kept, (unsigned long long)CardWrites::g_unknown);
    std::fprintf(stderr, "[cull]   FIX-GT7-459: before the card was done with their frame: %llu pages due, %llu ranges of the card due to go, %llu changed by the game, last in frame %llu; %llu read a frame later; %llu draws with arguments of the frame before\n", (unsigned long long)CardWrites::g_early_pages, (unsigned long long)CardWrites::g_early_owned, (unsigned long long)CardWrites::g_early_changed, (unsigned long long)CardWrites::g_last_early, (unsigned long long)CardWrites::g_next_reads, (unsigned long long)g_draws_next);
    std::fprintf(stderr, "[cull]   GUEST BYTES under these draws' arguments: a count that is not 0 for %llu draws, over 100000 for %llu, the largest %u\n", (unsigned long long)g_guest_counts, (unsigned long long)g_guest_huge, g_guest_worst);
    std::fprintf(stderr, "[cull]   SAVED so far: %llu ranges, %llu of them arguments of these draws, largest count in the guest's bytes there %u\n", (unsigned long long)CardWrites::g_saved_count, (unsigned long long)saved_args, saved_worst);
    std::fprintf(stderr, "[cull]   USED AGAIN: %llu draws' arguments hold a count over 100000 in guest memory later, %llu while the card was not done with them; not 0 before it was done: %llu looks; frames after the draw 0..9+:", (unsigned long long)g_new_seen, (unsigned long long)g_new_early, (unsigned long long)g_new_other);
    for (const u64 n : g_new_after) std::fprintf(stderr, " %llu", (unsigned long long)n);
    std::fprintf(stderr, "\n");
    static u32 largest = 0; // DIAG-GT7-460: the log of a lost device, tried now and then in a run that goes well
    const auto start = std::chrono::steady_clock::now();
    const u32 read = CardWrites::TellLargest(
        [](void* to, const void* from, size_t bytes) { return Core::RytyMemory::GuardedCopy(to, from, bytes); },
        [](const CardWrites::IndirectDraw& d, const std::array<u32, 5>& w) {
            largest = std::max(largest, w[1]);
            std::fprintf(stderr, "[cull]     LARGEST frame %llu vs %llx at %llx: %u indices %u instances, first %u %u %u\n", (unsigned long long)d.frame, (unsigned long long)d.vertex_program, (unsigned long long)d.arguments, w[0], w[1], w[2], w[3], w[4]);
        });
    std::fprintf(stderr, "[cull]   LARGEST: %u draws read in %.1f ms, most instances in one so far %u\n", read, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), largest);
    for (const auto& [p, o] : g_order) std::fprintf(stderr, "[cull]   %llx: %llu with a barrier, %llu without, %llu unsynced\n", (unsigned long long)p, (unsigned long long)o[0], (unsigned long long)o[1], (unsigned long long)o[2]);
    for (const auto& [p, o] : g_vs) std::fprintf(stderr, "[cull]   vs %llx: %llu draws, %llu unknown, %llu old\n", (unsigned long long)p, (unsigned long long)o[0], (unsigned long long)o[1], (unsigned long long)o[2]);
}

} // namespace Vulkan::CullWatch
#endif
