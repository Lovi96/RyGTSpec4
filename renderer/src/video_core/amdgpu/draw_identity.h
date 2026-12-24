// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
#include <intrin.h>
#endif
#include "video_core/title_defaults.h"

/// FEAT-SGT-079 (free80, SHADGT_DRAW_TAG_SEND=4, the default in GT7): the engine's identity of a draw. RyGT's stubs at
/// three of GT7's draw call sites (ryty_game_patch.cpp, Gt7DrawIdentity) store what identifies the draw there into
/// four per-thread slots and the site's number into a fifth, then go on to the game's own call. The game's draw goes
/// on, on the same thread, to RyGT's sceGnm draw writer, which takes the slots (Take: the site slot is cleared, so a
/// draw from another site on that thread finds none) and turns them into the tag of the draw's trailing NOP.
/// The slots are TEB TlsSlots (TlsAlloc indices below 64), read and written through gs; g_slot holds their offsets.
namespace DrawIdentity {

/// TEB offsets of the slots: [0] the site (0: none), [1..5] its values (free100: a fifth). All 0 until the stubs are
/// installed, and for good where none of the calls is the expected one.
inline std::array<std::uint32_t, 6> g_slot{};

/// How the draw writer tags draws (gnmdriver.cpp): what AskedForm says, set before the game's first draw.
inline int g_form = 0;

/// SHADGT_DRAW_TAG_SEND; unset: 4 where the game has such places (PERF-GT7-318), else 0.
inline int AskedForm() {
    if (const char* v = std::getenv("SHADGT_DRAW_TAG_SEND"); v && *v) return std::atoi(v);
    return VideoCore::CurrentTitleDefaults().draw_markers ? 4 : 0;
}

struct Taken {
    std::uint64_t site;
    std::array<std::uint64_t, 5> v;
};

/// gs:[offset] = 0 (clang has __readgsqword but no __writegsqword).
inline void ClearGs(std::uint32_t offset) noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("movq $0, %%gs:(%0)" : : "r"(std::uint64_t{offset}) : "memory");
#else
    __writegsqword(offset, 0);
#endif
#else
    static_cast<void>(offset);
#endif
}

inline bool Installed() noexcept {
    return g_slot[0] != 0;
}

/// The identity a stub left for this draw, taken (the site slot cleared); false when there is none.
inline bool Take(Taken& out) noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (g_slot[0] == 0) return false;
    out.site = __readgsqword(g_slot[0]);
    if (out.site == 0) return false;
    for (std::uint32_t i = 0; i < 5; ++i) out.v[i] = __readgsqword(g_slot[1 + i]);
    ClearGs(g_slot[0]);
    return true;
#else
    static_cast<void>(out);
    return false;
#endif
}

/// A draw writer that does not tag (indirect draws) drops what a stub may have left, so no later draw takes it.
inline void Drop() noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (g_slot[0] != 0 && __readgsqword(g_slot[0]) != 0) ClearGs(g_slot[0]);
#endif
}

inline std::uint64_t Mix(std::uint64_t h) noexcept {
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 32;
    return h;
}

/// The calling game thread's own ordinal state (thread-local in the draw writer; nothing shared).
struct Run {
    std::uint64_t last = ~0ull;  ///< the hash of this thread's last tagged draw
    std::uint64_t packet = 0;    ///< where that draw's packet was (the game's command buffer)
    std::uint32_t run = 0;       ///< how many draws of that identity came right before this one
};
/// Packets of one run lie close together, after one another, in one command buffer; a draw whose packet is not within
/// this distance after the previous one on its thread starts a new run (another buffer: the next frame's, or a pass's).
inline constexpr std::uint64_t kRunReach = 64 * 1024;

/// The 48-bit tag: site << 44 | repeat << 43 | 43 bits of hash(site, values, ordinal). The ordinal counts consecutive
/// draws of the same identity on the calling thread whose packets follow one another in one command buffer (an
/// interpreter op's sub-views and passes run one after another on the thread running that op), so it restarts at
/// every new buffer, i.e. every frame, and is the same each frame while that op's loop is. Repeats on other threads,
/// or not consecutive, keep ordinal 0 and share a tag: the register key tells them apart (counted as "seen this frame").
/// free81 variants (launch-selectable, SHADGT_DRAW_TAG_SEND): 5 leaves r15 out of the hash, 6 the ordinal, 7 both.
/// free100: 8 and 9 add the fifth value (r12 at the call, or its interpreter frame slot) to form 4's hash; without
/// it the hash is form 4's as before.
inline std::uint64_t TagOf(const Taken& t, std::uint64_t packet, Run& s, bool with_r15 = true,
                           bool with_ordinal = true, bool with_fifth = false) noexcept {
    constexpr std::uint64_t kHash = (1ull << 43) - 1;
    std::uint64_t h = Mix(t.site * 0x9E3779B97F4A7C15ull);
    for (std::uint32_t i = 0; i < 4; ++i) h = Mix(h ^ (i == 3 && !with_r15 ? 0 : t.v[i]));
    if (with_fifth) h = Mix(h ^ t.v[4] ^ 0x5bd1e9955bd1e995ull);
    const bool follows = with_ordinal && packet > s.packet && packet - s.packet < kRunReach;
    s.packet = packet;
    std::uint64_t& last = s.last;
    std::uint32_t& run = s.run;
    if (h == last && follows) {
        ++run;
    } else {
        last = h;
        run = 0;
    }
    const std::uint64_t hash = (run ? Mix(h ^ (std::uint64_t(run) * 0xD6E8FEB86659FD93ull)) : h) & kHash;
    return (t.site & 0xf) << 44 | std::uint64_t(run ? 1 : 0) << 43 | (hash ? hash : 1);
}

/// PERF-GTS-534: the identity of a draw in a game whose draw calls carry no marker (GT Sport): what is drawn, a number,
/// and the how manieth draw of that it is in its frame. It stays from frame to frame while the draws of that very
/// thing come in the same order, whatever others come or go between them. A wrong one only misses: a draw seen before
/// is still checked by its state, its programs and what they read. For one thread.
class Ordinals {
public:
    static constexpr std::uint32_t kPlaceBits = 12; ///< 16 KB; two things at one place share its count
    std::uint64_t TagOf(std::uint64_t what, std::uint32_t frame) noexcept {
        Place& at = places[what >> (64 - kPlaceBits)];
        const auto now = static_cast<std::uint16_t>(frame);
        if (at.frame != now) at = {now, 0};
        const std::uint64_t nth = at.count++;
        return 0xEull << 44 | (Mix(what ^ nth * 0xD6E8FEB86659FD93ull) & ((1ull << 44) - 1)) | 1;
    }

private:
    struct Place {
        std::uint16_t frame = 0xffff, count = 0;
    };
    std::array<Place, 1u << kPlaceBits> places{};
};

/// The draw replay's tag table (ReplayState::tags; GC thread only). free81: set-associative, so that one identity can
/// hold several answers (draws of one shape record with other register state: passes, or state that alternates from
/// frame to frame) and tags that share a slot do not evict each other: kTagBuckets buckets of kTagWays entries, each
/// bucket one 64-byte line. bucket = (tag ^ tag >> 11 ^ tag >> 22) & 0x7ff; entry = tag >> 11 (37 bits) << 27 |
/// shared << 26 | frame (10 bits) << 16 | (record + 1). With the bucket the entry names the tag exactly.
inline constexpr std::uint32_t kTagWays = 8, kTagBuckets = 2048, kTagSize = kTagWays * kTagBuckets;
inline constexpr std::uint32_t kTagPerIdentity = 4; ///< answers kept for one tag (matched by the register key)
inline std::uint32_t TagBucket(std::uint64_t tag) noexcept {
    return std::uint32_t(tag ^ (tag >> 11) ^ (tag >> 22)) & (kTagBuckets - 1);
}
inline bool TagSame(std::uint64_t e, std::uint64_t tag) noexcept {
    return (e & 0xffff) != 0 && (e >> 27) == (tag >> 11);
}
inline std::uint32_t TagAge(std::uint64_t e, std::uint64_t frame) noexcept {
    return std::uint32_t(frame - (e >> 16)) & 0x3ff;
}
inline bool TagAgain(std::uint64_t e, std::uint64_t frame) noexcept {
    return TagAge(e, frame) == 0;
}
inline bool TagShared(std::uint64_t e) noexcept {
    return (e >> 26 & 1) != 0;
}
inline std::uint32_t TagRecord(std::uint64_t e) noexcept {
    return std::uint32_t(e & 0xffff) - 1;
}
inline std::uint64_t TagEntry(std::uint64_t tag, std::uint64_t frame, std::uint32_t record, bool shared) noexcept {
    return (tag >> 11) << 27 | std::uint64_t(shared) << 26 | (frame & 0x3ff) << 16 | (record + 1);
}

/// A lookup: the way whose record `matches` (or -1), how many entries hold the tag, and whether it is shared (two
/// draws of the tag in one frame, now or before).
struct TagProbe {
    int hit = -1;
    std::uint32_t same = 0;
    bool shared = false;
};
template <typename Matches>
inline TagProbe ProbeBucket(const std::uint64_t* b, std::uint64_t tag, std::uint64_t frame, Matches&& matches) {
    TagProbe p;
    for (std::uint32_t w = 0; w < kTagWays; ++w) {
        const std::uint64_t e = b[w];
        if (!TagSame(e, tag)) continue;
        ++p.same;
        p.shared |= TagShared(e) || TagAgain(e, frame);
        if (p.hit < 0 && matches(TagRecord(e))) p.hit = int(w);
    }
    return p;
}
/// After a hit: the entry stamped with this frame (shared kept, or set when it was seen this frame already).
inline void TouchBucket(std::uint64_t* b, int way, std::uint64_t tag, std::uint64_t frame, bool shared) noexcept {
    b[way] = TagEntry(tag, frame, TagRecord(b[way]), shared);
}
/// A store: refreshes the entry naming this tag and record, else replaces the oldest of the tag's own entries when
/// it holds kTagPerIdentity, else takes an empty way, else the oldest way. Returns whether another tag's entry used this frame or
/// the one before was evicted (a "not found" that the table's size caused).
inline bool StoreBucket(std::uint64_t* b, std::uint64_t tag, std::uint64_t frame, std::uint32_t record) noexcept {
    std::uint32_t same = 0;
    bool shared = false;
    int own = -1, empty = -1, oldest_same = -1, oldest = -1;
    for (std::uint32_t w = 0; w < kTagWays; ++w) {
        const std::uint64_t e = b[w];
        if ((e & 0xffff) == 0) {
            if (empty < 0) empty = int(w);
            continue;
        }
        if (TagSame(e, tag)) {
            ++same;
            shared |= TagShared(e) || TagAgain(e, frame);
            if (TagRecord(e) == record) own = int(w);
            if (oldest_same < 0 || TagAge(e, frame) > TagAge(b[oldest_same], frame)) oldest_same = int(w);
        }
        if (oldest < 0 || TagAge(e, frame) > TagAge(b[oldest], frame)) oldest = int(w);
    }
    const int way = own >= 0 ? own : same >= kTagPerIdentity ? oldest_same : empty >= 0 ? empty : oldest;
    const std::uint64_t victim = b[way];
    const bool evicted_live = own < 0 && (victim & 0xffff) != 0 && !TagSame(victim, tag) && TagAge(victim, frame) <= 1;
    b[way] = TagEntry(tag, frame, record, shared);
    return evicted_live;
}
} // namespace DrawIdentity
