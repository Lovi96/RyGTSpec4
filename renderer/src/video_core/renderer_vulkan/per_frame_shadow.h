// PERF-GT7-303: GT7's per-frame memory (draw constants, instance data, dynamic vertices) read from video memory.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/bindless_switch.h"
#include "common/vr_switch.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/types.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_early.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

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
// bytes are left out of the copies until the ring comes round: two frames later (counted from their
// last reader, FIX-GT7-459), or sooner when the guest's own bytes there change.
//
// The Vulkan command thread does the copying (PERF-GT7-304): the recorder, the thread the frame waits
// for, only says which bytes, in the command ring. They are copied before the submit that follows,
// and stay the same until the GPU has passed it.
//
// FIX-GT7-459: GT7's compute queues run ahead: more than half of the instance counts the GPU makes for its
// draws are recorded before the flip of the frame before. Counted from the frame they were written in they were
// given up while the GPU could still be at the draws that read them. When their page was then copied again
// (something else in it, or a read that reaches past its end), the guest's bytes went over them: for some 100
// buffers of arguments in the first 40 s at Lago Maggiore. Those bytes were 0 or 1 whenever they were looked at, so
// objects were left out of a picture. But the game soon puts floats there, and -1.0 as an instance count is 3.2
// billion: that may be how the device was lost (FIX-GT7-460), which is not shown. They now stay for a frame after
// the one that read them, and a page is copied again only when the GPU is done with the frame before last, which
// the copying, done by the CPU, does not wait for by itself. SHADGT_GT7_FRAME_COPY_WAIT=0: it doesn't wait.
//
// SHADGT_GT7_FRAME_COPY: 0 off, 1 reads only (pages the GPU writes are read in guest memory), 2 all
// (the default in VR).
class PerFrameShadow {
public:
    static constexpr u32 PageBits = 12;
    static constexpr u64 PageBytes = u64{1} << PageBits;
    static constexpr u64 Capacity = u64{192} << 20;
    static constexpr u64 MaxRange = u64{1} << 20;
    /// PERF-GT7-826: what the card itself writes may be larger. GT7 1.73's SUGO lists 1.15 to 1.3 MB of objects a view; over
    /// MaxRange these lists stayed in the PC's memory, where the culling wrote them and each vertex read them over PCIe.
    /// SHADGT_GT7_FRAME_COPY_LARGE=0: as before.
    static u64 LargestWrite() {
        static const u64 most = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY_LARGE");
            return env && env[0] == '0' ? MaxRange : u64{8} << 20;
        }();
        return most;
    }

    static int Mode() {
        static const int mode = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY");
            const char* vr = std::getenv("SHADGT_VR"); // tested in VR races only
            const int asked = env && *env ? std::atoi(env) : vr && vr[0] == '1' ? 2 : 0;
            // Bindless draws find most buffers by the area they lie in (FEAT-SGT-091) and would miss what the GPU wrote into
            // this copy, instance counts too. They have one of their own (FrameCopy). Not so in a headset: no draw finds its
            // buffers by areas there, and the game's next frame is built over memory the card would still read (FIX-GT7-443).
            return Common::BindlessOn() && !Common::VrAsked() ? 0 : asked;
        }();
        return mode;
    }

    /// PERF-GT7-832: compute lists go ahead of the draws recorded before them. Their pages are copied in their own ring, and
    /// `lane_needs` is how far the main ring has to be: past the last copy it makes of a page they read or write.
    static inline CommandRing* lane = nullptr;
    static inline u64 lane_needs = 0;

    /// How far past its start an unbounded binding (a scalar-memory pointer, a V# without a size) may read.
    static u64 Reach() {
        static const u64 reach = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY_REACH");
            return env && *env ? std::strtoull(env, nullptr, 0) : u64{64} << 10;
        }();
        return reach;
    }

    using WaitFor = void (*)(Scheduler&, u64 tick);
    PerFrameShadow(const Instance& instance, VAddr begin_, CommandRing* ring_, Scheduler& scheduler_, Semaphore& gpu_,
                   WaitFor wait_for_)
        : begin{begin_}, ring{ring_}, scheduler{scheduler_}, gpu{gpu_}, wait_for{wait_for_},
          buffer{instance, 0, Capacity, VideoCore::MemoryType::Stream, "GT7 per-frame memory"},
          pages(Capacity >> PageBits), fresh((Capacity >> PageBits) / 64), owner{std::this_thread::get_id()} {
        usable = !buffer.mapped_data.empty() && buffer.is_coherent;
        LOG_WARNING(Render_Vulkan, "PERF-GT7-303: per-frame memory copy at {:#x}, mode {}, {}", begin, Mode(),
                    usable ? "on" : "no memory for it");
    }

    /// Makes [address, address + size) readable in the copy; size may be cut to what the copy holds.
    std::optional<std::pair<vk::Buffer, u64>> Read(VAddr address, u64 size, u64 frame) {
        const u64 offset = address - begin;
        if (!Usable(address, size) || !Refresh(offset, size, frame)) return std::nullopt;
        NoteLane(offset, size);
        if (!RytyVr::Early::g_compute_list) NoteDrawn(offset >> PageBits, (offset + size - 1) >> PageBits, frame);
        if (Page& page = pages[offset >> PageBits]; page.owned && page.kept != frame) KeepForNext(page, offset >> PageBits, frame);
        ++reads;
        return std::pair{buffer.Handle(), offset};
    }

    /// PERF-GT7-826: how much of a binding of `size` bytes a draw may read: all of it, or with no end known the first bytes.
    u64 Needed(VAddr address, u64 size) const {
        return size <= MaxRange || OfCard(address, size) ? size : std::min(Reach(), Left(address));
    }

    bool Is(vk::Buffer other) const {
        return buffer.Handle() == other;
    }

    std::span<const u8> Mapped() const {
        return buffer.mapped_data;
    }

    /// PERF-GT7-871: does the game's memory hold the very bytes that are here: copied in this epoch, none the card's?
    /// (For the recorder, whose the pages are.)
    bool OnlyGames(u64 offset, u64 size) const {
        if (size == 0 || offset + size > Capacity) return false;
        const u64 first = offset >> PageBits, last = (offset + size - 1) >> PageBits;
        for (u64 page = first; page <= last; ++page) {
            if (pages[page].owned) return false;
        }
        return Fresh(first, last);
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
        if (Mode() >= 2 && Usable(address, size, true) && Refresh(offset, size, frame, true)) {
            NoteLane(offset, size);
            // PERF-GT7-769: over what the last frame's draws may still read.
            if (const u64 of = LastDrawn(offset >> PageBits, last, frame)) AwaitDrawn(of, frame);
            // PERF-GT7-826: one more job of the same list. The game's bytes were compared in this epoch: they need not be read again.
            // SUGO has some 20 jobs a list, each read all of it: 300 MB a frame.
            if (std::ranges::any_of(owned, [&](const Owned& o) {
                    return o.begin == offset && o.end == offset + size && o.frame == frame && o.checked == fresh_epoch;
                })) {
                ++writes;
                return std::pair{buffer.Handle(), offset};
            }
            // PERF-GT7-818: an older range inside this one says nothing more: its bytes are this write's now. GT7 1.73's SUGO
            // writes the same large ranges again and again, and each was compared for each page.
            std::erase_if(owned, [&](const Owned& o) { return o.begin >= offset && o.end <= offset + size; });
            owned.push_back({offset, offset + size, frame, frame, Hash(address, size), fresh_epoch});
            for (u64 page = offset >> PageBits; page <= last; ++page) pages[page].owned = true;
            ++writes;
            return std::pair{buffer.Handle(), offset};
        }
        for (u64 page = offset >> PageBits; page <= last; ++page) {
            pages[page].refused_until = frame + 5;
            fresh[page / 64] &= ~(u64{1} << (page % 64));
        }
        return std::nullopt;
    }

private:
    struct Page {
        u64 frame = ~u64{0};
        u64 refused_until = 0;
        u64 kept = 0; ///< the frame KeepForNext last looked at it in
        u64 main_at = 0; ///< PERF-GT7-832: the main ring's position after its last copy there
        u32 epoch = 0;
        bool owned = false;
    };
    struct Owned {
        u64 begin, end, frame, last, hash; ///< last: the frame that read it last
        u32 checked = 0;                   ///< the epoch in which the game's bytes were last found unchanged (PERF-GT7-818)
        bool told = false;
    };

    /// Does a range the card wrote hold all of this one?
    bool OfCard(VAddr address, u64 size) const {
        const u64 offset = address - begin;
        return size <= LargestWrite() && std::ranges::any_of(owned, [&](const Owned& o) {
            return o.begin <= offset && o.end >= offset + size;
        });
    }

    /// Does the card's work own a part of this one, so that guest memory has the wrong bytes there?
    bool TouchesCard(VAddr address, u64 size) const {
        const u64 offset = address - begin;
        return LargestWrite() > MaxRange && size <= 2 * LargestWrite() && std::ranges::any_of(owned, [&](const Owned& o) {
            return o.end - o.begin > MaxRange && o.begin < offset + size && o.end > offset;
        });
    }

    bool Usable(VAddr address, u64 size, bool write = false) {
        if (!usable || address < begin || size == 0 || address + size > begin + Capacity) return false;
        if (size > MaxRange && !(write ? size <= LargestWrite() : TouchesCard(address, size))) return false;
        if (std::this_thread::get_id() != owner) {
            static std::atomic<bool> told{};
            if (!told.exchange(true)) LOG_ERROR(Render_Vulkan, "PERF-GT7-303: asked by a second thread");
            return false;
        }
        return true;
    }

    u64 Hash(VAddr address, u64 size) {
        hashed += size;
        return XXH3_64bits(reinterpret_cast<const void*>(address), size);
    }

    /// FIX-GT7-459: has the GPU done all work of a frame that read this copy?
    bool Finished(u64 frame) {
        const auto& [of, tick] = last_use[frame % last_use.size()];
        if (of != frame || gpu.IsFree(tick)) return true;
        gpu.Refresh();
        return gpu.IsFree(tick);
    }

    /// FIX-GT7-459: what the GPU wrote for one frame can be read in the next (its compute queues run ahead).
    /// Once a frame for each page read: all ranges in it.
    void KeepForNext(Page& page, u64 index, u64 frame) {
        page.kept = frame;
        const u64 from = index << PageBits, to = from + PageBytes;
        for (Owned& o : owned) {
            if (o.frame + 1 == frame && o.begin < to && o.end > from && o.last != frame) {
                o.last = frame;
                ++CardWrites::g_next_reads;
            }
        }
    }

    /// FIX-GT7-459: before a page last copied for frame `of` is copied again in `frame`.
    void AwaitReaders(u64 of, u64 frame) {
        if (of == ~u64{0} || of + 1 >= frame || Finished(of)) return;
        ++CardWrites::g_early_pages;
        Await(of, frame);
    }

    /// PERF-GT7-769: a frame is built while the card still draws the one whose memory it takes over, and GT7's compute
    /// work for it is recorded before the frame between them: a page the last frame's draws read can be due again while
    /// they are still to come. One only its compute work read is not: the draws it belongs to are this frame's.
    void NoteDrawn(u64 first, u64 last, u64 frame) {
        auto& [of, words] = drawn[frame % drawn.size()];
        if (of != frame) {
            words.fill(0);
            of = frame;
        }
        for (u64 word = first / 64; word <= last / 64; ++word) {
            u64 bits = ~u64{0};
            if (word == first / 64) bits &= ~u64{0} << (first % 64);
            if (word == last / 64) bits &= ~u64{0} >> (63 - last % 64);
            if ((words[word] & bits) != bits) words[word] |= bits;
        }
    }

    /// The latest of the last two frames whose lists read one of these pages and are not done; 0: none.
    u64 LastDrawn(u64 first, u64 last, u64 frame) {
        for (u64 back = 1; back <= 2 && back < frame; ++back) {
            const auto& [of, words] = drawn[(frame - back) % drawn.size()];
            if (of != frame - back) continue;
            for (u64 page = first; page <= last; ++page) {
                if ((words[page / 64] >> (page % 64)) & 1) {
                    if (!Finished(of)) return of;
                    break;
                }
            }
        }
        return 0;
    }

    /// Some 30 pages in 600 frames get here: read back over PCIe, some 10 us each. Bytes the card wrote are not compared:
    /// CopyUnowned looks after those.
    bool Changed(u64 page, const Page& at) {
        ++RytyVr::Early::g_pages_due;
        const u64 from = page << PageBits;
        std::array<u8, PageBytes> now;
        if (at.owned || !Core::RytyMemory::GuardedCopy(now.data(), reinterpret_cast<const void*>(begin + from), PageBytes)) return true;
        return std::memcmp(now.data(), buffer.mapped_data.data() + from, PageBytes) != 0;
    }

    void AwaitDrawn(u64 of, u64 frame) {
        static const bool wait = [] {
            const char* env = std::getenv("SHADGT_VR_BUILD_EARLY_WAIT");
            return !(env && env[0] == '0');
        }();
        if (!wait) return;
        ++RytyVr::Early::g_page_waits;
        Await(of, frame);
    }

    void Await(u64 of, u64 frame) {
        CardWrites::g_last_early = frame;
        static const bool wait = [] {
            const char* env = std::getenv("SHADGT_GT7_FRAME_COPY_WAIT");
            return !(env && env[0] == '0');
        }();
        if (wait) wait_for(scheduler, last_use[of % last_use.size()].second);
    }

    bool Refresh(u64 offset, u64 size, u64 frame, bool write = false) {
        last_use[frame % last_use.size()] = {frame, gpu.CurrentTick()};
        // Read first: what is copied after it is at least as new as this epoch's.
        const u32 epoch = VideoCore::g_upload_epoch.load(std::memory_order_acquire);
        if (epoch != fresh_epoch) {
            for (const u32 word : fresh_words) fresh[word] = 0;
            fresh_words.clear();
            fresh_epoch = epoch;
        }
        if (Fresh(offset >> PageBits, (offset + size - 1) >> PageBits)) return true;
        u64 run_from = 0, run_to = 0; // pages next to each other are copied together
        for (u64 page = offset >> PageBits; page <= (offset + size - 1) >> PageBits; ++page) {
            Page& at = pages[page];
            if (at.refused_until > frame) return CopyPart(run_from, run_to), false;
            if (at.epoch == epoch) {
                if (write && at.frame == ~u64{0}) return CopyPart(run_from, run_to), false; // a read found no memory there
                continue;
            }
#ifdef SHADGT_DIAGNOSTICS
            Poison(page, frame);
#endif
            const u64 from = page << PageBits, to = from + PageBytes;
            AwaitReaders(at.frame, frame); // FIX-GT7-459
            if (const u64 of = at.frame != ~u64{0} ? LastDrawn(page, page, frame) : 0) {
                if (Changed(page, at)) {
                    AwaitDrawn(of, frame);
                } else {
                    // FIX-GT7-779: nothing to copy. The command thread would do it later, over bytes the card still reads,
                    // and by then the game may have filled the page for the next frame. (at.frame stays.)
                    at.epoch = epoch;
                    if (fresh[page / 64] == 0) fresh_words.push_back(static_cast<u32>(page / 64));
                    fresh[page / 64] |= u64{1} << (page % 64);
                    continue;
                }
            }
            if (at.frame == ~u64{0}) { // its first copy is made here: is the memory there?
                if (!CopyPart(run_from, run_to)) return false;
                run_from = run_to = 0;
                if (!CopyNow(from, to)) {
                    // FIX-GT7-779: an open-ended read runs past the end of the mapped memory: what lies before it is there.
                    // (Not for the card's own writes: their bytes are read for the comparison.)
                    if (write || page == offset >> PageBits) return false;
                    at.epoch = epoch;
                    break;
                }
            } else if (at.owned && std::ranges::any_of(owned, [&](const Owned& o) { // PERF-GT7-826
                           return o.begin <= from && o.end >= to && o.checked == epoch && o.last + 1 >= frame;
                       })) {
                // Inside a range of the card's the game has not written: nothing to copy (a list has 300 such pages).
            } else if (at.owned) {
                if (!CopyPart(run_from, run_to) || !CopyUnowned(from, to, at, frame)) return false;
                run_from = run_to = 0;
            } else if (from == run_to) {
                run_to = to;
            } else {
                if (!CopyPart(run_from, run_to)) return false;
                run_from = from, run_to = to;
            }
            at.epoch = epoch;
            at.frame = frame;
            if (fresh[page / 64] == 0) fresh_words.push_back(static_cast<u32>(page / 64));
            fresh[page / 64] |= u64{1} << (page % 64);
            ++copies;
        }
        if (frame >= report_frame + 600) Report(frame);
        return CopyPart(run_from, run_to);
    }

    /// PERF-GT7-305: are all these pages up to date in this epoch? Most reads end here.
    bool Fresh(u64 first, u64 last) const {
        for (u64 word = first / 64; word <= last / 64; ++word) {
            u64 wanted = ~u64{0};
            if (word == first / 64) wanted &= ~u64{0} << (first % 64);
            if (word == last / 64) wanted &= ~u64{0} >> (63 - last % 64);
            if ((fresh[word] & wanted) != wanted) return false;
        }
        return true;
    }

    bool CopyNow(u64 from, u64 to) {
        return Core::RytyMemory::GuardedCopy(buffer.mapped_data.data() + from,
                                             reinterpret_cast<const void*>(begin + from), to - from);
    }

    void NoteLane(u64 offset, u64 size) {
        if (!lane || !RytyVr::Early::g_compute_list) return;
        for (u64 page = offset >> PageBits; page <= (offset + size - 1) >> PageBits; ++page) {
            lane_needs = std::max(lane_needs, pages[page].main_at);
        }
    }

    /// Copied at this point of the command thread's work, or here without it.
    bool CopyPart(u64 from, u64 to) {
        if (from >= to) return true;
        ++parts;
        if (!ring) return CopyNow(from, to);
        CommandRing* const at = lane && RytyVr::Early::g_compute_list ? lane : ring; // PERF-GT7-832
        SCOPE_EXIT {
            if (at != ring) return;
            for (u64 page = from >> PageBits; page <= (to - 1) >> PageBits; ++page) pages[page].main_at = ring->Recorded();
        };
        at->RecordControlHeld([this, from, to](Scheduler&) {
            if (!CopyNow(from, to)) {
                static std::atomic<bool> told{};
                if (!told.exchange(true)) {
                    LOG_ERROR(Render_Vulkan, "PERF-GT7-304: {:#x}+{:#x} could not be read", begin + from, to - from);
                }
            }
        });
        return true;
    }

    /// A page without the bytes the GPU wrote.
    bool CopyUnowned(u64 from, u64 to, Page& at, u64 frame) {
        std::erase_if(owned, [&](Owned& o) {
            const bool old = o.last + 1 < frame;
            if (o.begin >= to || o.end <= from) return old && Finished(o.last);
            // PERF-GT7-818: once an epoch, not for each page of the range: what the game writes after an epoch's start is due in
            // the next one, as for a page copied already. A range of 1 MB was read 256 times each time it was looked at.
            const bool changed = !old && o.checked != fresh_epoch && Hash(begin + o.begin, o.end - o.begin) != o.hash;
            if (!old && !changed) o.checked = fresh_epoch;
            if (!old && !changed) {
                if (o.frame + 1 < frame && !o.told && !Finished(o.last)) { // lost before KeepForNext
                    o.told = true;
                    CardWrites::NoteSaved(begin + o.begin, o.end - o.begin, o.frame, frame, 0);
                }
                return false;
            }
            if (o.last < frame && !Finished(o.last)) { // FIX-GT7-459: its draws are still to come
                ++(old ? CardWrites::g_early_owned : CardWrites::g_early_changed);
                if (changed) CardWrites::NoteSaved(begin + o.begin, o.end - o.begin, o.frame, frame, 1);
                Await(o.last, frame);
            } else if (changed && o.last == frame) { // this frame's own draws may read it: no waiting for those
                ++CardWrites::g_changed_now;
                CardWrites::NoteSaved(begin + o.begin, o.end - o.begin, o.frame, frame, 2);
            }
            return true;
        });
        kept.clear();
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
        constexpr u64 BlockPages = (u64{2} << 20) >> PageBits;
        const u64 block = page & ~(BlockPages - 1);
        if (!on || std::exchange(poisoned[block / BlockPages], frame) == frame) return;
        for (u64 p = block; p < block + BlockPages; ++p) {
            if (p == page || (pages[p].frame != ~u64{0} && pages[p].frame + 1 >= frame)) continue;
            auto* words = reinterpret_cast<u32*>(buffer.mapped_data.data() + (p << PageBits));
            const auto fill = [words](Scheduler&) { std::fill_n(words, PageBytes / 4, 0x7fc0deadu); };
            if (ring) {
                (lane && RytyVr::Early::g_compute_list ? lane : ring)->RecordControlHeld(fill);
            } else {
                std::fill_n(words, PageBytes / 4, 0x7fc0deadu);
            }
            pages[p].epoch = 0;
            fresh[p / 64] &= ~(u64{1} << (p % 64));
        }
    }
    std::array<u64, (Capacity >> 21)> poisoned{};
#endif

    /// SHADGT_DIAG_FRAME_COPY=1: a line every 600 frames.
    void Report(u64 frame) {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_DIAG_FRAME_COPY");
            return env && env[0] == '1';
        }();
        const double n = double(frame - report_frame);
        u64 bytes = 0, widest = 0;
        for (const Owned& o : owned) bytes += o.end - o.begin, widest = std::max(widest, o.end - o.begin);
        if (on) std::fprintf(stderr, "[frame copy] a frame: %.0f reads, %.0f writes, %.0f page copies (%.2f MB) in %.0f parts, %.2f MB of the card's ranges compared; held: %zu ranges, %.2f MB, the largest %.2f\n",
                     reads / n, writes / n, copies / n, copies / n * PageBytes / 1e6, parts / n, hashed / n / 1e6, owned.size(), bytes / 1e6, widest / 1e6);
        reads = writes = copies = parts = hashed = 0;
        report_frame = frame;
    }
    u64 report_frame = 0;

    const VAddr begin;
    CommandRing* const ring;
    Scheduler& scheduler;
    Semaphore& gpu;
    const WaitFor wait_for;
    std::array<std::pair<u64, u64>, 8> last_use{}; ///< by frame: the last list that read or wrote the copy
    VideoCore::Buffer buffer;
    std::vector<Page> pages;
    std::vector<u64> fresh; ///< A bit for each page copied in fresh_epoch and not refused.
    std::vector<u32> fresh_words;
    /// PERF-GT7-769: a bit for each page the graphics' lists read, by frame
    std::array<std::pair<u64, std::array<u64, (Capacity >> PageBits) / 64>>, 3> drawn{};
    u32 fresh_epoch = 0;
    std::vector<Owned> owned;
    std::vector<std::pair<u64, u64>> kept;
    std::thread::id owner;
    bool usable = false;
    u64 reads = 0, writes = 0, copies = 0, parts = 0, hashed = 0;
};

/// PERF-GT7-857 (SHADGT_VR_FRAME_COPIES=1: one, as before): GT7 uses each piece of its per-frame memory again two frames later,
/// while the card may still draw from the copy of it. The recorder then waited: at Suzuka in rain in every third frame, some 3 ms
/// each, and the game waited for the recorder. Now three copies take turns, a frame each. What the card writes stays in
/// the copy it was written to, and who works on it or reads it, in that frame or the next two, goes there. Each copy
/// looks after its own readers as the one did, so where the turns do not help it waits as before.
class PerFrameCopies {
public:
    static constexpr u32 Most = 3;
    static u32 Count() {
        static const u32 count = [] {
            const char* env = std::getenv("SHADGT_VR_FRAME_COPIES");
            return env && *env ? std::clamp<u32>(static_cast<u32>(std::atoi(env)), 1, Most) : 1; // off: the waits went (190 to 25 in 600 frames), but Suzuka in rain -1.1 % +-0.7
        }();
        return count;
    }

    template <class Make>
    explicit PerFrameCopies(VAddr begin_, Make&& make) : begin{begin_} {
        for (u32 i = 0; i < Count(); ++i) copies[i] = make();
    }

    /// PERF-GT7-826
    u64 Needed(VAddr address, u64 size) const {
        u64 most = 0;
        for (u32 i = 0; i < Count(); ++i) most = std::max(most, copies[i]->Needed(address, size));
        return most;
    }

    u64 Left(VAddr address) const {
        return copies[0]->Left(address);
    }

    bool Is(vk::Buffer other) const {
        for (u32 i = 0; i < Count(); ++i) {
            if (copies[i]->Is(other)) return true;
        }
        return false;
    }

    std::span<const u8> Mapped() const {
        return copies[0]->Mapped();
    }

    /// PERF-GT7-871 (not where copies take turns)
    bool OnlyGames(u64 offset, u64 size) const {
        return Count() == 1 && copies[0]->OnlyGames(offset, size);
    }

    std::optional<std::pair<vk::Buffer, u64>> Read(VAddr address, u64 size, u64 frame) {
        return copies[Count() == 1 ? 0 : Holder(address - begin, size, frame, 2, 0)]->Read(address, size, frame);
    }

    std::optional<std::pair<vk::Buffer, u64>> Write(VAddr address, u64 size, u64 frame) {
        if (Count() == 1) return copies[0]->Write(address, size, frame);
        const u64 offset = address - begin;
        // Lists that lie close together may be read as one: a page more on each side.
        const u32 at = Holder(offset, size, frame, 1, PerFrameShadow::PageBytes);
        const auto found = copies[at]->Write(address, size, frame);
        if (!found) return found;
        for (Written& one : written) {
            if (one.begin == offset && one.end == offset + size && one.copy == at) {
                one.frame = frame;
                Mark(offset, size, frame);
                return found;
            }
        }
        std::erase_if(written, [&](const Written& one) { return one.frame + 2 < frame || (one.begin >= offset && one.end <= offset + size); });
        written.push_back({offset, offset + size, frame, at});
        Mark(offset, size, frame);
        return found;
    }

private:
    struct Written {
        u64 begin, end, frame;
        u32 copy;
    };

    /// The copy with what the card wrote there last, in this frame or one of the `back` before it; else this frame's.
    u32 Holder(u64 offset, u64 size, u64 frame, u64 back, u64 around) {
        const u32 turn = RytyVr::Ab::Side('t') ? static_cast<u32>(frame % Count()) : 0;
        if (offset >= PerFrameShadow::Capacity || size == 0) return turn;
        const u64 from = offset > around ? offset - around : 0, to = std::min(offset + size + around, PerFrameShadow::Capacity);
        if (!Marked(from, to, frame)) return turn;
        const Written* last = nullptr;
        [[maybe_unused]] bool mixed = false;
        for (const Written& one : written) {
            if (one.begin >= to || one.end <= from || one.frame + back < frame) continue;
            mixed |= last && last->copy != one.copy && last->frame + 1 >= frame && one.frame + 1 >= frame;
            if (!last || one.frame >= last->frame) last = &one;
        }
#ifdef RYGT_VR_DEV
        if (mixed && back == 2) { // read as one, but written to two copies: one of them has old bytes
            static u32 told = 0;
            if (told++ < 40 || told % 1000 == 0) std::fprintf(stderr, "[copies] %u: %llx+%llx is in two copies, frame %llu\n", told, (unsigned long long)offset, (unsigned long long)size, (unsigned long long)frame);
        }
#endif
        return last ? last->copy : turn;
    }

    using Bits = std::array<u64, (PerFrameShadow::Capacity >> PerFrameShadow::PageBits) / 64>;
    void Mark(u64 offset, u64 size, u64 frame) {
        auto& [of, words] = marks[frame % marks.size()];
        if (of != frame) words.fill(0), of = frame;
        const u64 last = (std::min(offset + size, PerFrameShadow::Capacity) - 1) >> PerFrameShadow::PageBits;
        for (u64 page = offset >> PerFrameShadow::PageBits; page <= last; ++page) words[page / 64] |= u64{1} << (page % 64);
    }
    /// Most reads end here: the card wrote nothing in their pages lately.
    bool Marked(u64 from, u64 to, u64 frame) const {
        const u64 first = from >> PerFrameShadow::PageBits, last = (to - 1) >> PerFrameShadow::PageBits;
        for (const auto& [of, words] : marks) {
            if (of + 2 < frame) continue;
            for (u64 word = first / 64; word <= last / 64; ++word) {
                u64 bits = words[word];
                if (word == first / 64) bits &= ~u64{0} << (first % 64);
                if (word == last / 64) bits &= ~u64{0} >> (63 - last % 64);
                if (bits) return true;
            }
        }
        return false;
    }

    const VAddr begin;
    std::array<PerFrameShadow*, Most> copies{}; ///< never freed: submitted work may still read them when the game quits
    std::vector<Written> written;
    std::array<std::pair<u64, Bits>, 3> marks{};
};

} // namespace Vulkan
