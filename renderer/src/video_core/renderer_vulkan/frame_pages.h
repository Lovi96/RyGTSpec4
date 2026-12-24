// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan {

/// PERF-GT7-303: which pages of a memory's copy are up to date, which have to be copied, and which are not to be read there. For
/// FrameCopy; without the memory itself. One thread.
class FramePages {
public:
    static constexpr u32 PageBits = 12;
    static constexpr u64 PageBytes = u64{1} << PageBits;
    /// A page the GPU wrote is read in guest memory for this many frames (as PERF-SGT-247 counts).
    static constexpr u32 WrittenFrames = 5;

    struct Run {
        u32 from, to;
        bool operator==(const Run&) const = default;
    };

    explicit FramePages(u64 bytes) : fresh((bytes >> PageBits) / 64), written_until(bytes >> PageBits) {}

    void BeginFrame(u64 number) noexcept {
        frame = u32(number);
    }

    /// Whether work recorded now, in this epoch, may read the bytes [offset, offset + size) in the copy: what is not up to date
    /// of them is due. False, and nothing due: GPU work wrote there lately.
    bool Read(u64 offset, u64 size, u32 epoch) {
        const u32 first = u32(offset >> PageBits);
        const u32 last = u32((offset + size - 1) >> PageBits);
        if (epoch != fresh_epoch) {
            for (const u32 word : touched) {
                fresh[word] = 0;
            }
            touched.clear();
            fresh_epoch = epoch;
        }
        if (Fresh(first, last)) {
            return true;
        }
        for (u32 page = first; page <= last; ++page) {
            if (written_until[page] > frame) {
                return false;
            }
        }
        for (u32 page = first; page <= last; ++page) {
            u64& word = fresh[page / 64];
            const u64 bit = u64{1} << (page % 64);
            if (word & bit) {
                continue;
            }
            if (word == 0) {
                touched.push_back(page / 64);
            }
            word |= bit;
            if (!due.empty() && due.back().to == page) {
                ++due.back().to;
            } else {
                due.push_back({page, page + 1});
            }
            ++due_pages;
        }
        return true;
    }

    /// GPU work writes the bytes [offset, offset + size) of the memory itself.
    void Written(u64 offset, u64 size) {
        for (u32 page = u32(offset >> PageBits); page <= u32((offset + size - 1) >> PageBits); ++page) {
            written_until[page] = frame + WrittenFrames;
            fresh[page / 64] &= ~(u64{1} << (page % 64));
        }
    }

    /// Pages to be copied before what was asked for is read.
    u32 DuePages() const noexcept {
        return due_pages;
    }
    const std::vector<Run>& Due() const noexcept {
        return due;
    }
    void ClearDue() noexcept {
        due.clear();
        due_pages = 0;
    }

private:
    bool Fresh(u32 first, u32 last) const noexcept {
        for (u32 word = first / 64; word <= last / 64; ++word) {
            u64 wanted = ~u64{0};
            if (word == first / 64) {
                wanted &= ~u64{0} << (first % 64);
            }
            if (word == last / 64) {
                wanted &= ~u64{0} >> (63 - last % 64);
            }
            if ((fresh[word] & wanted) != wanted) {
                return false;
            }
        }
        return true;
    }

    std::vector<u64> fresh;         ///< a bit for each page copied, or due, in fresh_epoch
    std::vector<u32> touched;       ///< the words of `fresh` that are not 0
    std::vector<u32> written_until; ///< by page: read in the memory itself before this frame
    std::vector<Run> due;
    u32 fresh_epoch = 0;
    u32 frame = 0;
    u32 due_pages = 0;
};

} // namespace Vulkan