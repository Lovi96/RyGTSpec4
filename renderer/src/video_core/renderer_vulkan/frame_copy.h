// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "common/types.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/frame_pages.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"

namespace Vulkan {

/// PERF-GT7-303, 304 for bindless draws, which find their buffers by area (FEAT-SGT-091; PerFrameShadow serves descriptor sets):
/// GT7's per-frame memory, read from video memory. The game writes its draws' constants and instance data into a ring of some 130 MB of guest memory, and the shaders read
/// them there, over PCIe: in the paused Tokyo cockpit view 13,700 bindings a frame, beside 4,200 small ones that the recorder
/// copied one by one (PERF-SGT-462). What a frame uses of the ring is a few MB. So the pages a binding may read are copied into a
/// video-memory buffer laid out as the ring is, once per upload epoch (within one, what a submitted command buffer reads is
/// stable). The game writes over a draw's bytes only when the card is through with it, so a page copied again for a later draw
/// leaves an earlier draw's bytes as they were.
///
/// The recorder only says which pages; the Vulkan command thread copies them, before the submission that reads them.
///
/// GPU work goes on writing the ring itself in guest memory. A page it wrote is read there too, for the next frames: when the
/// card gets to that write is not known here.
///
/// One recorder, with the renderer's mutex held.
class FrameCopy {
public:
    static constexpr u64 Capacity = u64{192} << 20;
    /// What an open-ended read (a bare pointer, a V# without a size) may reach from its start.
    static constexpr u64 Reach = u64{64} << 10;
    /// Larger buffers are read where they are.
    static constexpr u64 Largest = u64{1} << 20;

    FrameCopy(VAddr begin_, u8* mapped_, u64 handle_) : begin{begin_}, mapped{mapped_}, handle{handle_} {}

    u64 Handle() const noexcept {
        return handle;
    }
    VAddr Begin() const noexcept {
        return begin;
    }
    VAddr End() const noexcept {
        return begin + Capacity;
    }

    /// Whether work recorded now may read [address, address + size) in the copy: its pages are made ready. False: GPU work wrote
    /// there lately.
    bool Read(VAddr address, u64 size, u32 epoch) {
        return pages.Read(address - begin, size, epoch);
    }

    /// GPU work writes there, in guest memory.
    void Written(VAddr address, u64 size) {
        const VAddr from = std::max(address, begin);
        const VAddr to = std::min(address + size, End());
        if (from < to) {
            pages.Written(from - begin, to - from);
        }
    }

    void BeginFrame(u64 number) noexcept {
        pages.BeginFrame(number);
    }

    /// The pages asked for go to the command thread, a few together; `all`: before a submission.
    void Hand(CommandRing* ring, bool all) {
        const auto& due = pages.Due();
        if (due.empty() || (!all && pages.DuePages() < Together)) {
            return;
        }
        handed += pages.DuePages();
        for (size_t at = 0; at < due.size(); at += PerRecord) {
            std::array<FramePages::Run, PerRecord> part{};
            const u32 count = u32(std::min<size_t>(PerRecord, due.size() - at));
            std::copy_n(due.begin() + at, count, part.begin());
            const auto copy = [this, part, count] {
                for (u32 i = 0; i < count; ++i) {
                    Copy(part[i]);
                }
            };
            if (ring) {
                ring->RecordControlHeld([copy](Scheduler&) { copy(); });
            } else {
                copy();
            }
        }
        pages.ClearDue();
    }

    /// Pages handed over since the last time.
    u64 TakePages() noexcept {
        return std::exchange(handed, 0);
    }

private:
    static constexpr u32 Together = 16;
    static constexpr size_t PerRecord = 14;

    /// The command thread. A page that cannot be read (the end of the mapped memory) is zeros, as a read there gives.
    void Copy(FramePages::Run run) const {
        const u64 from = u64(run.from) << FramePages::PageBits;
        const u64 bytes = u64(run.to - run.from) << FramePages::PageBits;
        if (Core::RytyMemory::GuardedCopy(mapped + from, reinterpret_cast<const void*>(begin + from), bytes)) {
            return;
        }
        for (u32 page = run.from; page < run.to; ++page) {
            const u64 at = u64(page) << FramePages::PageBits;
            if (!Core::RytyMemory::GuardedCopy(mapped + at, reinterpret_cast<const void*>(begin + at), FramePages::PageBytes)) {
                std::memset(mapped + at, 0, FramePages::PageBytes);
            }
        }
    }

    const VAddr begin;
    u8* const mapped;
    const u64 handle;
    FramePages pages{Capacity};
    u64 handed = 0;
};
/// The copy, once there is one (NoteGpuWrite tells it what GPU work writes).
inline FrameCopy* g_frame_copy = nullptr;

} // namespace Vulkan