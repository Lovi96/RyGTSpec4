// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>

#include <bit>

#include "common/types.h"

namespace Vulkan {

/// PERF-SGT-490: what a stage's T#s and S#s are in a draw, addresses and all, as numbers the command thread makes
/// (StagePlan::Pictures): it has every one of those words in hand when it checks the draw. Zero: not made.
struct StageContents {
    u64 pictures{}; ///< all but the T#s in `moving`; of this very stage, for this `moving`
    u64 moves{};    ///< the T#s in `moving` and how a shader reads them, whichever stage it is
    u64 moving{};   ///< the stage's pictures, a bit each, that the game puts at a new address every frame
    /// In `moving`, without a number: the stage binds no picture and no sampler.
    static constexpr u64 None = ~u64{0};
};

/// PERF-SGT-491: which of a selection's stages the recorder asks for ahead of a draw, from a bit each for the ones the
/// draw has: the first `front`, which lie behind the selection's own fields, then the next `count` that lie together,
/// from `from` on (a pixel stage and a vertex stage have two hull and domain places between them).
struct StageSpans {
    u32 front{}, from{}, count{};
    constexpr bool operator==(const StageSpans&) const = default;
};
constexpr StageSpans SpansOf(u32 present) {
    const u32 front = u32(std::countr_one(present));
    const u32 rest = front < 32 ? present >> front << front : 0;
    if (rest == 0) return {front, 0, 0};
    const u32 from = u32(std::countr_zero(rest));
    return {front, from, u32(std::countr_one(rest >> from))};
}

/// The key of a record of a stage's pictures (NativeRenderer::PictureKey) in one word: the record's place in the low
/// bits, both halves of the key above them. Which of the stage's pictures move is in the second half only: the first
/// alone is the same for two stages that leave out different pictures and read the same others.
constexpr u64 KeyInOneWord(u64 lo, u64 hi, u32 place_bits) {
    const u64 place = (u64{1} << place_bits) - 1;
    return ((lo ^ hi) & ~place) | (lo & place);
}

/// Whether one lookup of 256 is also made the old way and compared, and what is found is counted: only for the switches
/// that ask for it (SHADGT_SEEN_STATS=1, SHADGT_SEEN_PLAN_VERIFY=1, any comparison in turns). Set before the first draw.
inline constinit bool g_check_lookups{false};

/// What the recorder makes of them, for the 10 s line: it alone counts, the command thread takes the counts (one lost
/// now and then does not matter).
enum class StageCount : u32 {
    Stages,          ///< came with a number
    Known,           ///< and were bound from the record it led to
    Moves,           ///< had pictures that move
    MovesKnown,      ///< and those were known by their number too
    Checked,         ///< looked up the old way as well
    Differed,        ///< with another answer (must be 0)
    Vertices,        ///< draws whose vertex V#s came along
    VerticesChecked, ///< read here as well
    VerticesDiffered, ///< and were others (must be 0)
    Counts
};
inline std::array<std::atomic<u64>, size_t(StageCount::Counts)> g_stage_counts{};
inline void CountStage(StageCount which) {
    if (!g_check_lookups) return;
    auto& count = g_stage_counts[size_t(which)];
    count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

} // namespace Vulkan