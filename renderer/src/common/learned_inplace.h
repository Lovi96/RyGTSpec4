// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>
#include "common/types.h"

namespace Common {

// FIX-SGT-329: guest ranges kept in guest memory as the listed in-place ranges are, learned while
// the game runs. GT7's launcher lists its GPU culling memory at a fixed address (0x1020000000), but
// only one culling user gets that block: a menu's second scene (0x103be4e200 in GT7 1.71, from
// the first menus on) and, after the shader preparation tour's scene loaded a course, the race
// itself put their occlusion blocks and visibility states in course memory. There the culling's
// readers (0xaca0d43e, 0xc959ee53) bound a region copy that the occlusion pass's write-backs
// (PERF-SGT-284) never reached, and the visibility states GT7's CPU reads back were written to a
// region: the race culled against a stale depth grid (missing ground, floating scenery) until it
// ended, a race after it dropped scenery for single frames. The renderer learns the blocks where
// the pass opens them and the states where 0xc959ee53 writes them; they are forgotten when that
// memory is unmapped. A list's users get it with the learned ranges after its own
// (WithLearnedInplace).
struct LearnedInplaceState {
    using Range = std::pair<u64, u64>; // [begin, end)
    std::mutex mutex;
    std::vector<Range> ranges;      // with `mutex` held
    std::atomic<u64> version{0};    // bumped after each change
};

inline LearnedInplaceState& LearnedInplace() {
    static LearnedInplaceState state;
    return state;
}

/// Learns [begin, end) unless a learned range holds it already. Returns whether it was added.
inline bool LearnInplace(u64 begin, u64 end) {
    auto& s = LearnedInplace();
    std::scoped_lock lock{s.mutex};
    if (std::ranges::any_of(s.ranges, [&](const auto& r) { return r.first <= begin && end <= r.second; })) {
        return false;
    }
    s.ranges.emplace_back(begin, end);
    s.version.fetch_add(1, std::memory_order_release);
    return true;
}

/// Forgets the learned ranges that meet [begin, end) (unmapped memory). Returns how many.
inline size_t ForgetInplace(u64 begin, u64 end) {
    auto& s = LearnedInplace();
    if (s.version.load(std::memory_order_acquire) == 0) return 0; // nothing ever learned
    std::scoped_lock lock{s.mutex};
    const size_t erased = std::erase_if(s.ranges, [&](const auto& r) {
        return r.first < end && begin < r.second;
    });
    if (erased) s.version.fetch_add(1, std::memory_order_release);
    return erased;
}

/// `base` with the learned ranges after it. `cache` is the caller's own (one per list). A list
/// handed out stays valid for the process: a caller may still be walking an older one, so they
/// are never freed (one per change, a few per race at most).
struct LearnedInplaceCache {
    struct Snapshot {
        u64 version;
        std::vector<LearnedInplaceState::Range> list;
    };
    std::atomic<const Snapshot*> current{nullptr};
};

inline const std::vector<LearnedInplaceState::Range>& WithLearnedInplace(
    const std::vector<LearnedInplaceState::Range>& base, LearnedInplaceCache& cache) {
    auto& s = LearnedInplace();
    const u64 version = s.version.load(std::memory_order_acquire);
    if (version == 0) return base;
    const auto* now = cache.current.load(std::memory_order_acquire);
    if (now && now->version == version) return now->list;
    std::scoped_lock lock{s.mutex};
    now = cache.current.load(std::memory_order_acquire);
    const u64 latest = s.version.load(std::memory_order_acquire);
    if (now && now->version == latest) return now->list;
    auto* made = new LearnedInplaceCache::Snapshot{latest, base};
    made->list.insert(made->list.end(), s.ranges.begin(), s.ranges.end());
    cache.current.store(made, std::memory_order_release);
    return made->list;
}

} // namespace Common
