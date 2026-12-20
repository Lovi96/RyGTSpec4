// PERF-GT7-303: GT7's per-frame memory (draw constants, instance data, dynamic vertices) read from video memory.
#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/types.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/renderer_vulkan/vk_instance.h"

#include <xxhash.h>

namespace Vulkan {

// GT7 writes its draw constants and instance data into a ring of about 130 MB of guest memory and
// every draw reads them from there, over PCIe: in a race 15,000 bindings a frame, each read a
// wait of about a microsecond for the GPU (a VR frame's eye passes drew 2.4 million triangles at a
// third of the card's power). All of it lies in under 3 MB a frame, so the pages a binding may read
// are copied, when it is recorded, into a video-memory buffer laid out as the ring is, once per
// upload epoch (within one, what a submitted command buffer reads is stable). A draw's bytes don't
// change until the GPU has passed it, so copying a page again for a later draw leaves earlier
// draws' bytes as they were, as in guest memory itself.
//
// What the GPU writes there (culled instances, indirect arguments) goes to the same buffer; those
// bytes are left out of the copies until the ring comes round: two frames later, or sooner when
// the guest's own bytes there change.
//
// SHADGT_GT7_FRAME_COPY: 0 off, 1 reads only (pages the GPU writes are read in guest memory), 2 all
// (the default in VR).
class PerFrameShadow {
public:
    static constexpr u32 PageBits = 14;
    static constexpr u64 PageBytes = u64{1} << PageBits;
    static constexpr u64 Capacity = u64{192} << 20;
    static constexpr u64 MaxRange = u64{1} << 20;

    static int Mode() {
        static const int mode = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY");
            if (env && *env) return std::atoi(env);
            const char* vr = std::getenv("SHADGT_VR"); // tested in VR races only
            return vr && vr[0] == '1' ? 2 : 0;
        }();
        return mode;
    }

    /// How far past its start an unbounded binding (a scalar-memory pointer, a V# without a size) may read.
    static u64 Reach() {
        static const u64 reach = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY_REACH");
            return env && *env ? std::strtoull(env, nullptr, 0) : u64{64} << 10;
        }();
        return reach;
    }

    PerFrameShadow(const Instance& instance, VAddr begin_)
        : begin{begin_},
          buffer{instance, 0, Capacity, VideoCore::MemoryType::Stream, "GT7 per-frame memory"},
          pages(Capacity >> PageBits), owner{std::this_thread::get_id()} {
        usable = !buffer.mapped_data.empty() && buffer.is_coherent;
        LOG_WARNING(Render_Vulkan, "PERF-GT7-303: per-frame memory copy at {:#x}, mode {}, {}", begin, Mode(),
                    usable ? "on" : "no memory for it");
    }

    /// Makes [address, address + size) readable in the copy; size may be cut to what the copy holds.
    std::optional<std::pair<vk::Buffer, u64>> Read(VAddr address, u64 size, u64 frame) {
        const u64 offset = address - begin;
        if (!Usable(address, size)) return std::nullopt;
        if (!Refresh(offset, size, frame)) return std::nullopt;
        ++reads;
        return std::pair{buffer.Handle(), offset};
    }

    /// The bytes left from `address` to the end of the copy.
    u64 Left(VAddr address) const {
        return begin + Capacity - address;
    }

    /// A range GPU work writes. nullopt: it writes guest memory, and the pages are read there.
    std::optional<std::pair<vk::Buffer, u64>> Write(VAddr address, u64 size, u64 frame) {
        const u64 offset = address - begin;
        if (address < begin || size == 0 || offset >= Capacity) return std::nullopt;
        const u64 last = (std::min(offset + size, Capacity) - 1) >> PageBits;
        if (Mode() >= 2 && Usable(address, size) && Refresh(offset, size, frame)) {
            owned.push_back({offset, offset + size, frame, Hash(address, size)});
            for (u64 page = offset >> PageBits; page <= last; ++page) pages[page].owned = true;
            ++writes;
            return std::pair{buffer.Handle(), offset};
        }
        for (u64 page = offset >> PageBits; page <= last; ++page) pages[page].refused_until = frame + 5;
        return std::nullopt;
    }

private:
    struct Page {
        u64 frame = ~u64{0};
        u64 refused_until = 0;
        u32 epoch = 0;
        bool owned = false;
    };
    struct Owned {
        u64 begin, end, frame, hash;
    };

    bool Usable(VAddr address, u64 size) {
        if (!usable || address < begin || size == 0 || size > MaxRange || address + size > begin + Capacity) return false;
        if (std::this_thread::get_id() != owner) {
            static std::atomic<bool> told{};
            if (!told.exchange(true)) LOG_ERROR(Render_Vulkan, "PERF-GT7-303: asked by a second thread");
            return false;
        }
        return true;
    }

    static u64 Hash(VAddr address, u64 size) {
        return XXH3_64bits(reinterpret_cast<const void*>(address), size);
    }

    bool Refresh(u64 offset, u64 size, u64 frame) {
        // Read first: what is copied after it is at least as new as this epoch's.
        const u32 epoch = VideoCore::g_upload_epoch.load(std::memory_order_acquire);
        for (u64 page = offset >> PageBits; page <= (offset + size - 1) >> PageBits; ++page) {
            Page& at = pages[page];
            if (at.refused_until > frame) return false;
            if (at.epoch == epoch) continue;
#ifdef SHADGT_DIAGNOSTICS
            Poison(page, frame);
#endif
            if (!Copy(page, at, frame)) return false;
            at.epoch = epoch;
            at.frame = frame;
            ++copies;
        }
#ifdef SHADGT_DIAGNOSTICS
        Report(frame);
#endif
        return true;
    }

    bool CopyPart(u64 from, u64 to) {
        return from >= to || Core::RytyMemory::GuardedCopy(buffer.mapped_data.data() + from,
                                                           reinterpret_cast<const void*>(begin + from), to - from);
    }

    bool Copy(u64 page, Page& at, u64 frame) {
        const u64 from = page << PageBits, to = from + PageBytes;
        if (!at.owned) return CopyPart(from, to);
        std::erase_if(owned, [&](const Owned& o) {
            return o.frame + 1 < frame ||
                   (o.begin < to && o.end > from && Hash(begin + o.begin, o.end - o.begin) != o.hash);
        });
        std::vector<std::pair<u64, u64>> kept;
        for (const Owned& o : owned) {
            if (o.begin < to && o.end > from) kept.emplace_back(std::max(o.begin, from), std::min(o.end, to));
        }
        at.owned = !kept.empty();
        std::ranges::sort(kept);
        u64 next = from;
        for (const auto& [b, e] : kept) {
            if (!CopyPart(next, b)) return false;
            next = std::max(next, e);
        }
        return CopyPart(next, to);
    }

#ifdef SHADGT_DIAGNOSTICS
    /// SHADGT_DIAG_FRAME_COPY_POISON=1: when a frame first touches a 2 MB block, its other pages not used in
    /// the last frame are filled with NaN: a read past Reach() then shows.
    void Poison(u64 page, u64 frame) {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_DIAG_FRAME_COPY_POISON");
            return env && env[0] == '1';
        }();
        const u64 block = page & ~u64{127};
        if (!on || std::exchange(poisoned[block >> 7], frame) == frame) return;
        for (u64 p = block; p < block + 128; ++p) {
            if (p == page || (pages[p].frame != ~u64{0} && pages[p].frame + 1 >= frame)) continue;
            auto* words = reinterpret_cast<u32*>(buffer.mapped_data.data() + (p << PageBits));
            std::fill_n(words, PageBytes / 4, 0x7fc0deadu);
            pages[p].epoch = 0;
        }
    }
    std::array<u64, (Capacity >> PageBits) / 128> poisoned{};

    void Report(u64 frame) {
        if (frame < report_frame + 300) return;
        const double n = double(frame - report_frame);
        LOG_WARNING(Render_Vulkan, "PERF-GT7-303: {:.0f} reads, {:.0f} writes, {:.0f} page copies a frame, {} ranges held",
                    reads / n, writes / n, copies / n, owned.size());
        reads = writes = copies = 0;
        report_frame = frame;
    }
    u64 report_frame = 0;
#endif

    const VAddr begin;
    VideoCore::Buffer buffer;
    std::vector<Page> pages;
    std::vector<Owned> owned;
    std::thread::id owner;
    bool usable = false;
    u64 reads = 0, writes = 0, copies = 0;
};

} // namespace Vulkan
