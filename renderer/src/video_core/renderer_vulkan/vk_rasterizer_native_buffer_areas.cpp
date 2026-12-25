// FEAT-SGT-091 to 093: a draw's buffers bound from its stages' plans and the areas of guest memory they
// lie in.
//
// GT7's paused cockpit view binds about 36,000 buffers a frame for 3,900 draws, 1.2 us a draw. Nearly
// none is a new question: what a buffer is bound as follows from what its shader does with it (known
// once a stage, BufferPlan) and from what lies around its address (BufferArea): a region, a mirror, an
// imported view, or none of them. BindBuffers finds both out at every bind, over some 250 bytes a
// buffer: its entry in the stage's list, its memo, the ranges listed in place, the regions' and mirrors'
// arrays, a memo of the views. There are thousands of buffers a frame but few areas, and an area is one
// line.
//
// An area holds for one kind of buffer (BufferArea::Kind) and as long as its stamp: any region or mirror
// made or dropped, view imported or dropped, memory mapped or unmapped, or per-frame memory grown ends
// all of them, and they are made again as they are asked for. All that BindBuffers looks at besides is
// looked at here too, at every bind: writes waiting to be copied in, CPU stacks, GPU writes lately. What
// this file has no answer for goes through BindBuffers, one buffer at a time.
#include <chrono>
#include <cstdlib>
#include "common/read_once.h"
#include "common/vr_switch.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "common/bindless_switch.h"
#include "common/buffer_parts.h"
#include "shader_recompiler/bindless_rows.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"

namespace Vulkan {

namespace {
/// The addresses BindBuffers takes for guest memory without asking (Rasterizer::IsMappedStart).
constexpr VAddr ArenaBegin = 0x200000000;
constexpr VAddr ArenaEnd = 0xFC00000000;
/// Native::ReadableBindingSize looks at reads from this size on.
constexpr u64 LargeRead = 4_MB;

vk::Buffer AsBuffer(u64 handle) {
    return vk::Buffer{Handle<VkBuffer_T>(handle)};
}
} // namespace

inline bool NativeRenderer::InFrameCopy(VAddr base, VAddr to) const {
    return copying.on && base >= frame_copy->Begin() && to <= std::min(frame_copy->End(), PerFrameEnd());
}

NativeRenderer::BufferArea& NativeRenderer::BufferAreas::Take(u32 place) {
    const u32 at = next;
    next = next + 1 < Areas ? next + 1 : 1;
    begins[place] = u16(at);
    areas[at] = {};
    return areas[at];
}

NativeRenderer::BufferPlan& NativeRenderer::BufferPlanOf(BufferAreas& areas, const Shader::Info& stage) {
    const u64 mixed = (stage.identity ^ (u64(reinterpret_cast<uintptr_t>(&stage)) << 16)) *
                      0x9E3779B97F4A7C15ull;
    BufferPlan* const ways = &areas.plans[(mixed >> (64 - BufferAreas::PlanBits)) * BufferAreas::Ways];
    for (u32 i = 0; i < BufferAreas::Ways; ++i) {
        if (ways[i].stage == &stage && ways[i].identity == stage.identity) return ways[i];
    }
    areas.Count(Native::MemoAreaPlans);
    u32 way = 0;
    while (way < BufferAreas::Ways && ways[way].stage) ++way;
    if (way == BufferAreas::Ways) way = areas.next_way++ % BufferAreas::Ways;
    BufferPlan& plan = ways[way];
    plan = {};
    plan.stage = &stage;
    plan.identity = stage.identity;
    plan.direct = stage.uses_direct;
    // The programs BindBuffers binds in a way of their own.
    const bool fragment = stage.sw_stage == Shader::SwStage::Fragment;
    if (stage.buffers.size() > BufferPlan::MaxParts || stage.sw_stage == Shader::SwStage::Compute ||
        stage.pgm_hash == 0x8aa6e00c || stage.pgm_hash == 0xd0af5a54 ||
        (fragment && (IsSceneCompositionShader(stage.pgm_hash) || stage.pgm_hash == 0x184b619c ||
                      stage.pgm_hash == 0x7cd92fb8))) {
        return plan;
    }
    using Fetch = decltype(Shader::BufferResource::sharp_fetch);
    u32 words = 0;
    for (const auto& desc : stage.buffers) {
        BufferPlan::Part& part = plan.parts[plan.count++];
        if (desc.IsSpecial()) {
            part.how = desc.buffer_type == Shader::BufferType::Flatbuf      ? BufferPlan::Flat
                       : desc.buffer_type == Shader::BufferType::ClipPlanes ? BufferPlan::ClipPlanes
                       : desc.buffer_type == Shader::BufferType::DirectTable // (the rows are its table)
                           ? BufferPlan::Nothing
                           : BufferPlan::Special;
            if (Shader::BindlessAddressRow(stage, desc)) part.how |= BufferPlan::Address; // PERF-SGT-478
            continue;
        }
        if (desc.is_written) {
            part.how = BufferPlan::Written;
            continue;
        }
        const auto& fetch = desc.sharp_fetch;
        const bool pointer = desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer;
        u16 how = BufferPlan::Computed;
        if (fetch.summary == Fetch::Summary::Invalid) {
            how = BufferPlan::Nothing;
        } else if (fetch.summary == Fetch::Summary::SingleLoad) {
            words = std::max<u32>(words, u32(fetch.offsets[0]) + u32(Fetch::N));
            if (pointer || desc.post_op == Shader::SharpFetchPostOp::None) {
                how = pointer ? BufferPlan::Pointer : BufferPlan::Sharp;
                part.at = fetch.offsets[0];
            }
        } else {
            for (u32 i = 0; i < Fetch::N; ++i) {
                if (fetch.load_mask & (1u << i)) words = std::max<u32>(words, fetch.offsets[i] + 1u);
            }
        }
        part.how = u16(how | (desc.IsDirectCandidate() ? BufferPlan::Candidate : 0) |
                       (desc.NoDirect() ? BufferPlan::NoDirect : 0) |
                       (desc.IsDirectEligible() ? BufferPlan::Eligible : 0) |
                       (Shader::BindlessAddressRow(stage, desc) ? BufferPlan::Address : 0));
    }
    plan.words = u16(std::min<u32>(words, 0xFFFF));
    plan.usable = words < 0xFFFF;
    return plan;
}

u64 NativeRenderer::AreaStamp(bool open) const {
    // As the bind memos' (binding_cut), and the regions' and mirrors' generation with it.
    return (copying.on ? 0xD6E8FEB86659FD93ull : 0) + (open ? Core::RytyMemory::MappingGeneration() * 0x165667B19E3779F9ull : 0) + PerFrameEnd() +
           buffer_generation * 0xC2B2AE3D27D4EB4Full +
           (1 + unmap_generation.load(std::memory_order_acquire) +
            VideoCore::DirectMemory::ImportedViewEpoch() + (buffer_hard_generation << 32)) *
               0x9E3779B97F4A7C15ull;
}

NativeRenderer::BufferArea* NativeRenderer::MakeArea(BufferAreas& areas, u32 kind, VAddr base, u64 size,
                                                     u64 stamp, u16& index) {
    if (base < ArenaBegin || base + size > ArenaEnd) return nullptr;
    const VAddr to = base + size;
    BufferArea made{};
    made.stamp = stamp;
    made.kind = u8(kind);
    const auto over = [&](const std::vector<VAddr>& begins) {
        return size_t(std::upper_bound(begins.begin(), begins.end(), base) - begins.begin());
    };
    // A region or mirror that holds all of the buffer. Not one in listed memory: a buffer there may be
    // bound in place although a region is over it (FIX-SGT-004).
    const auto inside = [&](auto& owner, BufferArea::Way way) {
        if (to > owner.end || owner.end - owner.begin > 0xFFFFFFFFull ||
            ListedInPlace(owner.begin, owner.end - owner.begin)) {
            return false;
        }
        made.begin = owner.begin;
        made.end = owner.end;
        made.handle = u64(owner.buffer->NativeHandle());
        made.way = way;
        return true;
    };
    made.begin = ArenaBegin;
    made.end = ArenaEnd;
    // The gap between two of them, up to where the next begins.
    const auto gap = [&](const std::vector<VAddr>& begins, const std::vector<VAddr>& ends, size_t next) {
        if (next != 0) made.begin = std::max(made.begin, ends[next - 1]);
        if (next != begins.size()) made.end = std::min(made.end, begins[next]);
        return made.begin <= base && to <= made.end;
    };
    const size_t region = over(region_begins);
    if (region != 0 && base < region_ends[region - 1]) {
        if (!inside(*region_ptrs[region - 1], BufferArea::InRegion)) return nullptr;
        made.region = region_ptrs[region - 1];
    } else {
        if (!gap(region_begins, region_ends, region)) return nullptr;
        // No buffer over the per-frame memory's end (NotePerFrameRange) or past where a read of it is
        // cut (PerFrameReadCut).
        if (const auto [listed, listed_end] = PerFrameListed(); listed != 0) {
            for (const VAddr edge : {PerFrameEnd(), listed_end + 64_MB}) {
                if (edge <= base) {
                    made.begin = std::max(made.begin, edge);
                } else if (edge >= to) {
                    made.end = std::min(made.end, edge);
                } else {
                    return nullptr;
                }
            }
        }
        if (InFrameCopy(base, to)) { // PERF-GT7-303 (no mirror is made there: the memory is listed)
            made.begin = std::max(made.begin, frame_copy->Begin());
            made.end = std::min(made.end, frame_copy->End());
            made.start = made.begin - frame_copy->Begin();
            made.handle = frame_copy->Handle();
            made.way = BufferArea::InCopy;
        } else if (kind == BufferArea::Sized) {
            const size_t mirror = over(mirror_begins);
            if (mirror != 0 && base < mirror_ends[mirror - 1]) {
                if (!inside(*mirror_ptrs[mirror - 1], BufferArea::InMirror)) return nullptr;
                made.mirror = mirror_ptrs[mirror - 1];
            } else {
                if (!gap(mirror_begins, mirror_ends, mirror)) return nullptr;
                auto* const direct = r.buffer_cache.GetDirectMemory();
                const auto found = direct ? direct->FindBuffer(base, size) : std::nullopt;
                if (!found) return nullptr;
                const VAddr view = base - found->second;
                const u64 bytes = found->first->SizeBytes();
                if (bytes > 0xFFFFFFFFull) return nullptr;
                made.begin = std::max(made.begin, view);
                made.end = std::min<VAddr>(made.end, view + bytes);
                made.start = made.begin - view;
                made.handle = u64(VkBuffer(found->first->Handle()));
                made.way = BufferArea::InView;
                if (to > made.end) return nullptr;
            }
        }
    }
    // The same area known already, from another 64 KB of it or before its stamp moved on.
    const u32 place = BufferAreas::BeginPlace(kind, made.begin);
    const u32 known = areas.begins[place];
    if (BufferArea& area = areas.areas[known]; area.kind == made.kind && area.begin == made.begin) {
        index = u16(known);
        if (area.Holds(kind, base, size, stamp)) {
            areas.Count(Native::MemoAreaFound);
            return &area;
        }
        areas.Count(Native::MemoAreaMade);
        area = made;
        return &area;
    }
    areas.Count(Native::MemoAreaMade);
    BufferArea& area = areas.Take(place);
    index = areas.begins[place];
    area = made;
    return &area;
}

// An open-ended read (no size in its V#, or a bare pointer) is cut by the end of the mapping, then where
// BindBuffers cuts it (PerFrameReadCut, ListedReadCut), so the reads from one place on end together.
// This is that end, and the last start for which each step still decides the same.
bool NativeRenderer::OpenEnd(VAddr base, VAddr& last, VAddr& end) const {
    if (base < ArenaBegin || base >= ArenaEnd) return false;
    const u64 mapped = r.memory->ClampRangeSize(base, UINT32_MAX);
    if (mapped >= UINT32_MAX || mapped < LargeRead) return false;
    end = base + mapped;
    if (end > ArenaEnd || Core::RytyMemory::MappedAreaEnd(end, end + 1) != 0) {
        return false; // (the look at the mapping stopped short of its end)
    }
    last = end - LargeRead;
    const auto [listed, listed_end] = PerFrameListed();
    const VAddr per_frame_end = PerFrameEnd();
    if (listed != 0) {
        if (base < listed) {
            last = std::min(last, listed - 1);
        } else if (base < per_frame_end) {
            last = std::min(last, per_frame_end - 1);
            if (end > listed_end + 64_MB) end = per_frame_end;
        }
    }
    for (const auto& [range_begin, range_end] : InplaceRanges()) {
        if (listed != 0 && range_begin >= listed && range_end <= per_frame_end) continue;
        if (base >= range_end || end <= range_end + 64_MB) continue;
        end = range_end + 64_MB;
        last = std::min(last, range_end - 1);
        break;
    }
    // (a small rest is copied)
    last = std::min(last, end - SmallBufferCopyBytes() - 1);
    return base <= last;
}

void NativeRenderer::LearnOpenArea(BufferAreas& areas, u32 kind, VAddr base, const PlannedBuffer& bound,
                                   u64 stamp) {
    VAddr last = 0, end = 0;
    BufferArea made{};
    made.kind = u8(kind);
    made.begin = base;
    made.way = kind == BufferArea::OpenDirect ? BufferArea::PageTable : BufferArea::InView;
    const auto fits = [&] {
        if (!OpenEnd(base, last, end) || end - base != bound.size || RegionOver(base, bound.size)) {
            return false;
        }
        if (kind == BufferArea::OpenDirect) return bound.mode == 1;
        if (bound.mode < 2) return false;
        // A view over all of it, not a copy or a gathered buffer.
        auto* const direct = r.buffer_cache.GetDirectMemory();
        auto view = direct ? direct->FindBuffer(base, bound.size) : std::nullopt;
        if (!view && direct && kind == BufferArea::OpenView) {
            view = direct->FindSpan(base, bound.size); // (the full bind just made it, if any)
        }
        if (!view || u64(VkBuffer(view->first->Handle())) != bound.handle ||
            view->second != bound.start || view->second + bound.size > 0xFFFFFFFFull) {
            return false;
        }
        made.handle = bound.handle;
        made.start = bound.start;
        return true;
    };
    // Nothing moved since before the full bind: an unmap on another thread drops its views some time
    // after it moved the first of the counts, so a stamp taken only now could be good for a view that
    // went after it was looked up. (An import by the full bind moves it too: learnt at the next one.)
    if (!fits() || AreaStamp(true) != stamp) {
        areas.Count(Native::MemoAreaUnfit);
        return;
    }
    areas.Count(Native::MemoAreaLearnt);
    if (kind != BufferArea::OpenDirect && InFrameCopy(base, base + FrameCopy::Reach)) { // PERF-GT7-303
        end = std::min(end, frame_copy->End());
        last = std::min(last, end - FrameCopy::Reach);
        made.start = base - frame_copy->Begin();
        made.handle = frame_copy->Handle();
        made.way = BufferArea::InCopy;
    }
    made.end = end;
    made.last = last;
    made.stamp = stamp;
    // Reads from further down that end there too are taken into it.
    BufferArea* into = nullptr;
    for (const u16 at : areas.open) {
        BufferArea& area = areas.areas[at];
        if (area.kind < BufferArea::OpenView || area.kind == BufferArea::NoKind) continue;
        if (area.stamp != made.stamp) {
            if (!into) into = &area;
        } else if (area.kind == made.kind && area.end == made.end && area.handle == made.handle &&
                   area.begin <= made.last && made.begin <= area.last) {
            if (area.begin < made.begin) {
                made.begin = area.begin;
                made.start = area.start;
            }
            made.last = std::max(made.last, area.last);
            into = &area;
            break;
        }
    }
    if (!into) {
        into = &areas.Take(BufferAreas::BeginPlace(kind, made.end));
        areas.open[areas.next_open++ % areas.open.size()] = u16(into - areas.areas.data());
    }
    *into = made;
    areas.index[BufferAreas::Place(kind, base)] = u16(into - areas.areas.data());
}

u8* NativeRenderer::PlaceUpload(DrawBindings& b, u64 size, u64 alignment, PlannedBuffer& out) {
    const auto [buffer, offset, data] = Allocate(size, alignment);
    Chunk& chunk = Ctx().stream.chunks.back();
    out.handle = u64(VkBuffer(buffer));
    out.start = offset;
    out.size = size;
    out.copy = data;
    if (out.mode == 2) {
        if (!chunk.address) chunk.address = BufferAddress(b, buffer);
        out.address = chunk.address + offset;
        return chunk.address ? data : nullptr;
    }
    if (!chunk.slot || !b.heap->Owns(BindlessHeap::Buffer, chunk.slot, out.handle)) {
        chunk.slot = HeapSlot(*b.heap, out.handle, BindlessHeap::Buffer);
    }
    out.slot = chunk.slot;
    return data;
}

bool NativeRenderer::BindPlannedBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs,
                                        Shader::Backend::Bindings& binding, DrawBindings& b) {
#if defined(NDEBUG)
    // What only the full bind reports on or takes from its environment.
    static constinit Common::ReadOnce<bool> allowed_once;
    const bool allowed = allowed_once([] {
        if (Common::DiagnosticsBuilt || BindSplitDiagOn() || GridVramMode() != 0) return false;
        // PERF-GT7-303: the plans read the game's per-frame memory where it lies, not the frame's copy; and in VR
        // the full bind also gives the right eye's words (PERF-GT7-714) and the camera's jitter (GFX-GT7-366).
        if (Common::VrAsked() || PerFrameShadow::Mode() != 0) return false;
        for (const char* name : {"SHADGT_BUFFER_BIND_MEMO", "SHADGT_NATIVE_MIRROR_STORAGE",
                                 "SHADGT_DIAG_INPLACE_BYTES", "SHADGT_NATIVE_READABLE_CUT"}) {
            if (std::getenv(name)) return false;
        }
        if (Shader::DirectLearning::Enabled()) return false; // it watches the full binds
        return Common::BindlessOn();
    });
#else
    static constexpr bool allowed = false; // debug builds watch every bind
#endif
    if (!allowed) return false;
    const u32 parts = Common::BufferParts();
    if (!(parts & Common::BufferPlans) || !b.TablesOnly() || Ctx().active_slots || widen_flat ||
        Native::OrderedTiming::Enabled() || r.FrameDumpCollecting() || SceneTrace::Id() ||
        GpuMarkers::On() || InPlaceSampled() || SnapshotBelow() != 0) {
        return false;
    }
    if (stage.buffers.empty()) return true;
    auto& owned = Ctx().buffer_areas;
    if (!owned) owned = std::make_unique<BufferAreas>();
    BufferAreas& areas = *owned;
    const BufferPlan& plan = BufferPlanOf(areas, stage);
    if (!plan.usable || plan.words > stage.flattened_ud_buf.size()) {
        areas.Count(Native::MemoAreaUnplanned);
        return false;
    }
    areas.Count(Native::MemoAreaStages);
    const bool verify = Common::g_buffer_verify.load(std::memory_order_relaxed);
    const u32* const flat = stage.flattened_ud_buf.data();
    const u64 flat_bytes = stage.flattened_ud_buf.size() * sizeof(u32);
    const u64 alignment = r.instance.StorageMinAlignment();
    const u64 small_bytes = SmallBufferCopyBytes();
    const bool has_direct = plan.direct && r.buffer_cache.GetDirectMemory();
    const u32 table_set = Shader::Backend::StageSet(u32(stage.sw_stage));
    const u32 upload_epoch = VideoCore::g_upload_epoch.load(std::memory_order_acquire); // PERF-GT7-303

    const auto sharp_at = [&](u32 at) {
        AmdGpu::Buffer sharp;
        std::memcpy(&sharp, flat + at, sizeof(sharp));
        return sharp;
    };
    // The small buffers' bytes were written on other cores: asked for now, they arrive while the
    // others are bound.
    for (u32 i = 0; i < plan.count; ++i) {
        const BufferPlan::Part part = plan.parts[i];
        if ((part.how & BufferPlan::KindMask) != BufferPlan::Sharp) continue;
        const AmdGpu::Buffer sharp = sharp_at(part.at);
        const u64 size = sharp.GetSize();
        const VAddr base = sharp.base_address;
        if (!sharp.Valid() || size - 1 >= small_bytes || base < ArenaBegin) continue;
        if (InFrameCopy(base, base + size)) continue; // (the command thread copies it)
        const VAddr to = base + std::min<u64>(size, 512);
        for (VAddr at = Common::AlignDown(base, 64); at < to; at += 64) {
            _mm_prefetch(reinterpret_cast<const char*>(at), _MM_HINT_T0);
        }
    }

    for (u32 i = 0; i < plan.count; ++i) {
        const u32 how = plan.parts[i].how;
        PlannedBuffer out;
        VAddr base = 0, records = 0;
        u32 kind = BufferArea::NoKind;
        u64 stamp = 0; // (0: no area asked)
        // Where the buffer is bound, into `out` (false: BindBuffers says).
        const auto answer = [&]() -> bool {
            // As BindBuffers' rows.
            const u32 mode = how & BufferPlan::Address ? 2 : 3;
            u64 size = 0;
            bool open = false;
            switch (how & BufferPlan::KindMask) {
            case BufferPlan::Nothing:
                areas.Count(Native::MemoAreaNull);
                return true;
            case BufferPlan::Flat: {
                areas.Count(Native::MemoAreaFlat);
                if (flat_bytes == 0) return mode == 3; // (an unchecked read: BindBuffers says so)
                out.mode = mode;
                u8* const data = PlaceUpload(b, flat_bytes, alignment, out);
                if (!data) return false;
                std::memcpy(data, flat, flat_bytes);
                return true;
            }
            case BufferPlan::ClipPlanes:
                if (regs.clipper_control.user_clip_plane_enable != 0) {
                    areas.Count(Native::MemoAreaOldSpecial);
                    return false;
                }
                areas.Count(Native::MemoAreaNull);
                return true;
            case BufferPlan::Written:
                areas.Count(Native::MemoAreaOldWritten);
                return false;
            case BufferPlan::Special:
                areas.Count(Native::MemoAreaOldSpecial);
                return false;
            case BufferPlan::Pointer: { // (as BufferResource::GetSharp)
                u64 address;
                std::memcpy(&address, flat + plan.parts[i].at, sizeof(address));
                address &= 0xFFFFFFFFFFFFull;
                base = address < (1ull << 40) ? address : 0;
                size = UINT32_MAX;
                open = true;
                break;
            }
            default: {
                const AmdGpu::Buffer sharp = (how & BufferPlan::KindMask) == BufferPlan::Sharp
                                                 ? sharp_at(plan.parts[i].at)
                                                 : stage.buffers[i].GetSharp(stage);
                if (sharp.Valid()) {
                    base = sharp.base_address;
                    size = sharp.GetSize();
                    open = sharp.num_records == UINT32_MAX;
                    if (sharp.GetStride() == 144) records = base; // DIAG-214 (diagnosis)
                }
                break;
            }
            }
            if (base == 0 || size == 0) {
                areas.Count(Native::MemoAreaNull);
                records = 0;
                return true;
            }
            if (open ? size != UINT32_MAX : size >= LargeRead) {
                areas.Count(Native::MemoAreaOldLarge);
                return false;
            }
            if (open) {
                kind = has_direct && (how & BufferPlan::Eligible) ? BufferArea::OpenDirect
                       : (how & BufferPlan::Candidate) && (how & BufferPlan::NoDirect)
                           ? BufferArea::OpenView
                           : BufferArea::OpenOther;
            } else {
                kind = size <= small_bytes ? BufferArea::Small : BufferArea::Sized;
            }
            // A part of the feature that is off.
            if (open ? kind != BufferArea::OpenDirect && !(parts & Common::BufferViews)
                     : kind == BufferArea::Sized &&
                           !(parts & (Common::BufferViews | Common::BufferOwners))) {
                kind = BufferArea::NoKind;
                areas.Count(Native::MemoAreaOldPart);
                return false;
            }
            stamp = AreaStamp(open);
            u16& index = areas.index[BufferAreas::Place(kind, base)];
            BufferArea* area = &areas.areas[index];
            if (!area->Holds(kind, base, size, stamp)) {
                area = nullptr;
                if (!open) {
                    area = MakeArea(areas, kind, base, size, stamp, index);
                } else {
                    for (const u16 at : areas.open) {
                        if (!areas.areas[at].Holds(kind, base, size, stamp)) continue;
                        areas.Count(Native::MemoAreaFound);
                        area = &areas.areas[at];
                        index = at;
                        break;
                    }
                }
                if (!area) {
                    areas.Count(Native::MemoAreaOldNone);
                    return false;
                }
            }
            switch (area->way) {
            case BufferArea::PageTable:
                areas.Count(Native::MemoAreaRow);
                out.mode = 1;
                out.start = base;
                out.size = area->end - base;
                return true;
            case BufferArea::Copied: {
                // PERF-SGT-462, as GuestBuffer copies it. A range that can't be read as a whole goes
                // the other way, where what can't be is zeros.
                const void* const source = reinterpret_cast<const void*>(base);
                if (GpuWroteLately(frame, base, size) || Native::ReadablePrefix(source, size) != size) {
                    areas.Count(Native::MemoAreaOldWrote);
                    return false;
                }
                out.mode = mode;
                u8* const data = PlaceUpload(b, size, alignment, out);
                if (!data || !Core::RytyMemory::GuardedCopy(data, source, size)) {
                    areas.Count(Native::MemoAreaOldWrote);
                    return false;
                }
                areas.Count(Native::MemoAreaCopy);
                return true;
            }
            case BufferArea::InMirror:
            case BufferArea::InRegion: {
                if (!(parts & Common::BufferOwners)) {
                    areas.Count(Native::MemoAreaOldPart);
                    return false;
                }
                // CPU writes since: pages to copy in first, or a mirror dropped.
                if (has_pending_region_writes.load(std::memory_order_acquire)) {
                    SortRegionWrites();
                    if (AreaStamp() != stamp) {
                        areas.Count(Native::MemoAreaOldPending);
                        return false;
                    }
                }
                if (area->way == BufferArea::InMirror) {
                    Mirror& mirror = *area->mirror;
                    if (!mirror.dirty_pages.empty() || !MirrorOutsideCpuStacks(mirror.begin, mirror.end)) {
                        areas.Count(Native::MemoAreaOldPending);
                        return false;
                    }
                    mirror.Ask(base, size); // PERF-GT7-880
                    if (mirror.used_frame != frame) mirror.used_frame = frame;
                    areas.Count(Native::MemoAreaMirror);
                } else {
                    if (!area->region->dirty_pages.empty() || area->region->HeldOver(base, size)) { // PERF-GT7-720
                        areas.Count(Native::MemoAreaOldPending);
                        return false;
                    }
                    areas.Count(Native::MemoAreaRegion);
                }
                break;
            }
            case BufferArea::InView:
                if (!(parts & Common::BufferViews)) {
                    areas.Count(Native::MemoAreaOldPart);
                    return false;
                }
                if (open) {
                    areas.Count(Native::MemoAreaOpenView);
                    break;
                }
                // Each such range is offered as a mirror once a frame (MirrorBuffer), which the full
                // bind does.
                if (const u64 mixed = (base ^ (size << 40)) * 0x9E3779B97F4A7C15ull;
                    std::exchange(areas.offered[mixed >> 54],
                                  u32(mixed) ^ u32(frame) * 0x9E3779B1u) !=
                    (u32(mixed) ^ u32(frame) * 0x9E3779B1u)) {
                    areas.Count(Native::MemoAreaOldOffer);
                    return false;
                }
                areas.Count(Native::MemoAreaView);
                break;
            case BufferArea::InCopy: { // PERF-GT7-303
                const u64 reads = open ? std::min<u64>(FrameCopy::Reach, area->end - base) : size;
                if (reads > FrameCopy::Largest || !frame_copy->Read(base, reads, upload_epoch)) {
                    kind = BufferArea::NoKind; // read in place this time: nothing to learn from that
                    return false;
                }
                break;
            }
            }
            const u64 into = base - area->begin;
            out.handle = area->handle;
            out.start = area->start + into;
            out.size = open ? area->end - base : size;
            if (mode == 2) {
                if (!area->address) {
                    const u64 whole = BufferAddress(b, AsBuffer(area->handle));
                    if (!whole) return false; // (BindBuffers says so)
                    area->address = whole + area->start;
                }
                out.address = area->address + into;
            } else {
                if (!area->slot || !b.heap->Owns(BindlessHeap::Buffer, area->slot, area->handle)) {
                    area->slot = HeapSlot(*b.heap, area->handle, BindlessHeap::Buffer);
                }
                out.slot = area->slot;
            }
            out.mode = mode;
            return true;
        };
        const bool answered = answer();
        const u32 entry = b.table_next[table_set];
        const u32 at = binding.buffer;
        if (!answered || verify) {
            const u32 unified = binding.unified;
            const size_t places = b.buffer_places.size(), infos = b.buffers.size();
            const VAddr records_before = b.diag_records;
            BindBuffers(stage, regs, false, binding, b, i, i + 1);
            const bool learn = !answered && kind >= BufferArea::OpenView && kind != BufferArea::NoKind;
            if (!answered && !learn) continue;
            const u32 offset = at < b.push.buf_offsets.size() ? b.push.buf_offsets[at] : 0u;
            const PlannedBuffer bound = LastBuffer(b, table_set, offset);
            if (!answered) {
                LearnOpenArea(areas, kind, base, bound, stamp);
                continue;
            }
            // The full bind's row is the draw's; what would have been written instead of it is compared
            // with it. (A copy's cannot be: CheckPlannedBuffer.)
            const PlannedRow row = RowOf(out, entry, table_set, alignment);
            const auto& info = b.buffers.back();
            const bool same_lists =
                b.table_next[table_set] == entry + 4 && binding.buffer == at + 1 &&
                binding.unified == unified + 1 && b.buffer_places.size() == places + 1 &&
                b.buffers.size() == infos + 1 && b.buffer_places.back() == row.place &&
                b.diag_records == (records ? records : records_before);
            const bool same_row =
                same_lists &&
                (out.copy || (std::equal(row.words.begin(), row.words.end(),
                                         b.tables[table_set].data() + entry) &&
                              offset == row.adjust && info.buffer == row.info.buffer &&
                              info.offset == row.info.offset && info.range == row.info.range));
            CheckPlannedBuffer(areas, b, stage, i, out, bound, base, same_row,
                               stamp != 0 && AreaStamp(kind >= BufferArea::OpenView) != stamp);
            continue;
        }
        // Written down as BindBuffers and TableBuffer do (a row that binds nothing is zeros already).
        b.table_next[table_set] = entry + 4;
        if (at < b.push.buf_offsets.size()) b.push.buf_offsets[at] = 0;
        const PlannedRow row = RowOf(out, entry, table_set, alignment);
        if (out.mode != 0) {
            std::copy(row.words.begin(), row.words.end(), b.tables[table_set].data() + entry);
            if (out.mode != 1) b.push.AddOffset(at, row.adjust);
        }
        if (records) b.diag_records = records;
        b.buffer_places.push_back(row.place);
        b.buffers.push_back(row.info);
        ++binding.unified;
        ++binding.buffer;
    }
    return true;
}

NativeRenderer::PlannedRow NativeRenderer::RowOf(const PlannedBuffer& planned, u32 entry, u32 set,
                                                 u64 alignment) {
    PlannedRow row;
    if (planned.mode == 0) return row;
    if (planned.mode == 3) {
        row.words = {planned.slot, u32(planned.start), u32(planned.size), 3u};
        row.place = entry | set << 16 | u32(BindlessHeap::Buffer) << 24;
    } else {
        const u64 address = planned.mode == 1 ? planned.start : planned.address;
        row.words = {u32(address), u32(address >> 32), u32(planned.size), planned.mode};
    }
    if (planned.mode != 1) {
        row.adjust = u32(planned.start - Common::AlignDown(planned.start, alignment));
        row.info = {AsBuffer(planned.handle), planned.start - row.adjust, planned.size + row.adjust};
    }
    return row;
}

NativeRenderer::PlannedBuffer NativeRenderer::LastBuffer(const DrawBindings& b, u32 set, u32 adjust) const {
    PlannedBuffer bound;
    const u32* const row = b.tables[set].data() + b.table_next[set] - 4;
    const auto& info = b.buffers.back();
    bound.mode = row[3];
    if (row[3] == 1) {
        bound.start = u64(row[0]) | u64(row[1]) << 32;
        bound.size = row[2];
    } else if (info.buffer) {
        bound.handle = u64(VkBuffer(info.buffer));
        bound.start = info.offset + adjust;
        bound.size = info.range - adjust;
        bound.slot = row[3] == 3 ? row[0] : 0;
        bound.address = row[3] == 2 ? u64(row[0]) | u64(row[1]) << 32 : 0;
        if (const auto& chunks = Ctx().stream.chunks; !chunks.empty()) {
            const auto& buffer = *chunks.back().buffer;
            if (AsBuffer(u64(buffer.NativeHandle())) == info.buffer && buffer.Mapped()) {
                bound.copy = buffer.Mapped() + bound.start;
            }
        }
    }
    return bound;
}

void NativeRenderer::CheckPlannedBuffer(BufferAreas& areas, DrawBindings& b, const Shader::Info& stage,
                                        u32 at, const PlannedBuffer& planned, const PlannedBuffer& bound,
                                        VAddr base, bool same_row, bool moved) {
    areas.Count(Native::MemoAreaVerified);
    if (frame_copy && planned.handle == frame_copy->Handle()) {
        return; // PERF-GT7-303: the full bind reads the per-frame memory where it is
    }
    // The slot or address written is the planned buffer's own, whatever the full bind took.
    const auto placed = [&](const PlannedBuffer& buffer) {
        return buffer.mode == 3 ? b.heap->Owns(BindlessHeap::Buffer, buffer.slot, buffer.handle)
                                : buffer.address == BufferAddress(b, AsBuffer(buffer.handle)) + buffer.start;
    };
    bool same = same_row && planned.mode == bound.mode && planned.size == bound.size &&
                !planned.copy == !bound.copy;
    if (same && planned.copy) {
        // Copied twice, to two places: the bytes, and that the first can be found.
        // (One copy in 16: they lie in upload memory, slow to read, and comparing all of them left
        // GT7 at under 4 frames a second.)
        same = placed(planned);
        if (same && (areas.copies_checked++ & 15) == 0 &&
            std::memcmp(planned.copy, bound.copy, planned.size) != 0) {
            areas.Count(Native::MemoAreaBytes);
            return;
        }
    } else if (!same && planned.mode >= 2 && planned.mode == bound.mode && planned.size == bound.size &&
               !planned.copy && !bound.copy && planned.handle != bound.handle && placed(planned)) {
        // The same memory by another view over it: each of the two is one that holds it now.
        auto* const direct = r.buffer_cache.GetDirectMemory();
        const auto view = direct ? direct->FindBuffer(base, bound.size) : std::nullopt;
        const auto span = view ? direct->FindSpan(base, bound.size) : std::nullopt;
        const auto is = [](const auto& found, const PlannedBuffer& buffer) {
            return found && u64(VkBuffer(found->first->Handle())) == buffer.handle &&
                   found->second == buffer.start;
        };
        if ((is(view, planned) && is(span, bound)) || (is(span, planned) && is(view, bound))) {
            areas.Count(Native::MemoAreaOtherView);
            return;
        }
    }
    if (same) return;
    if (moved) {
        areas.Count(Native::MemoAreaMoved);
        return;
    }
    areas.Count(Native::MemoAreaDiffered);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-091: program {:#x} buffer {} ({:#x}, plan {:#x}) differs: mode {} {:#x}+{:#x}/{:#x} "
                    "slot {} address {:#x}{}, the full bind: mode {} {:#x}+{:#x}/{:#x} slot {} address {:#x}{}",
                    stage.pgm_hash, at, base, BufferPlanOf(areas, stage).parts[at].how, planned.mode,
                    planned.handle, planned.start, planned.size, planned.slot, planned.address,
                    planned.copy ? " copied" : "", bound.mode, bound.handle, bound.start, bound.size,
                    bound.slot, bound.address, bound.copy ? " copied" : "");
    }
}

// PERF-SGT-472: between two frames, by the recorder. The pages GPU work wrote are noted in another record
// from here on, which does not know the last four frames: for six frames both are written and asked.
static constexpr u32 BothFrames = 6;
void NativeRenderer::SetLean(bool on, bool check) {
    constexpr u64 Never = ~u64{0};
    const bool checking = gpu_notes_checked_from.load() != Never;
    if (check && !checking) {
        gpu_notes_both_until.store(Never);
        gpu_notes_checked_from.store(frame + BothFrames);
    } else if (!check && checking) {
        gpu_notes_checked_from.store(Never);
        gpu_notes_both_until.store(frame + BothFrames);
    }
    if (Common::g_lean.load() == on) return;
    if (!check) gpu_notes_both_until.store(frame + BothFrames);
    Common::g_lean.store(on); // (last: who sees it sees the frames above)
}

// The paired phase (SHADGT_AREAS_AB, SHADGT_LEAN_AB): GT7's frame time drifts by more between two 20 s
// phases than these parts are worth, so they are also turned off and on every 16 frames, off on on off,
// and each two turns that follow one another are compared. The first frame of a turn is left out (for
// SHADGT_LEAN_AB the first six, which keep both write records). With SHADGT_LEAN_AB the off turns
// refresh regions a little cheaper than the code before did (fewer lists, fewer looks into cpu_pages),
// and drop some of the pictures that went idle in on turns: the first makes the difference shown too
// small, the second that of the idle pictures too large (the phases show those).
void NativeRenderer::BufferAreasFrame() {
    // PERF-GT7-909: SHADGT_VR_KEEP_SETUP=c with SHADGT_MEMO_COUNTS=1: what was kept and compared, a picture, every 600.
    static const bool compared = Common::VrAsked() && Native::MemoCountsOn() && Native::g_setup_verify.load();
    if (static u64 since = 0; compared && frame >= since + 600) {
        const auto each = [&](Native::MemoCounter which) { return double(Native::g_memo_counts[which].exchange(0)) / double(frame - since); };
        const double state = each(Native::MemoStateKept), made = each(Native::MemoStateMade), pass = each(Native::MemoPassKept), noted = each(Native::MemoNoteKept),
                     states = each(Native::MemoStateVerified), passes = each(Native::MemoPassVerified), wrong_state = each(Native::MemoStateDiffered),
                     wrong_pass = each(Native::MemoPassDiffered);
        if (since != 0) {
            std::fprintf(stderr, "[setup] PERF-GT7-909: a frame: %.0f parts of the state kept, %.0f made; %.0f passes kept, %.0f with their writes noted; compared %.0f states, %.0f "
                         "passes; %.3f states and %.3f passes DIFFERED\n", state, made, pass, noted, states, passes, wrong_state, wrong_pass);
        }
        since = frame;
    }
    if (BufferAreas* const areas = Ctx().buffer_areas.get()) {
        for (u32 i = 0; i < areas->counts.size(); ++i) {
            if (areas->counts[i]) {
                Native::MemoCount(Native::MemoCounter(Native::MemoAreaFirst + i), areas->counts[i]);
            }
        }
        areas->counts = {};
        areas->copies_checked = u32(frame); // (another sixteenth of the copies each frame)
    }
    const Common::LeanPhase lean_phase = Common::g_lean_phase.load(std::memory_order_relaxed);
    if (lean_phase == Common::LeanPhase::Off) SetLean(false, false);
    if (lean_phase == Common::LeanPhase::On) SetLean(true, false);
    if (lean_phase == Common::LeanPhase::Verify) SetLean(true, true);
    /// A frame, a draw, and a frame's dispatches, refreshes of regions and look for idle pictures.
    enum Measure : u32 { Frame, Draw, Dispatches, Refreshes, Evictions, Measures };
    using Turn = std::array<double, Measures>; ///< ticks
    struct Pairs {
        bool running = false, lean = false, keep = false; ///< keep: FEAT-SGT-094, 095
        u32 turn = 0, frames = 0, pairs = 0;
        u64 frame_ticks = 0, last = 0, first = 0;
        Native::DrawTicks sums, taken;
        std::chrono::steady_clock::time_point since;
        Turn before{};
        std::array<Turn, 2> sides{};    ///< off, on: sums over the pairs
        Turn squares{}, differences{};
    };
    static thread_local Pairs p;
    constexpr u32 TurnFrames = 16;
    const auto off_turn = [](u32 turn) { return (turn & 3) == 0 || (turn & 3) == 3; };
    const auto take_turn = [&](u32 turn) {
        if (p.keep) {
            Native::g_keep_draws.store(!off_turn(turn), std::memory_order_relaxed);
        } else if (p.lean) {
            SetLean(!off_turn(turn), false);
        } else {
            Common::g_buffer_pair_off.store(off_turn(turn), std::memory_order_relaxed);
        }
    };
    const u64 now = __rdtsc();
    const bool lean = lean_phase == Common::LeanPhase::Turns;
    const bool keep = !lean && Native::KeepTurnsOn();
    // (Those have no phases: a line every 24 pairs, about 15 s, and on they go.)
    if ((keep && p.keep && p.pairs >= 24) ||
        (!keep && !lean && !Common::g_buffer_pairs.load(std::memory_order_relaxed))) {
        if (!p.running) return;
        if (p.keep) Native::g_keep_draws.store(true, std::memory_order_relaxed);
        Common::g_buffer_pair_off.store(false, std::memory_order_relaxed);
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - p.since).count();
        const double ticks_per_ms = ms > 0 ? double(now - p.first) / ms : 1.0;
        if (p.pairs >= 2) {
            const double n = p.pairs;
            const auto side = [&](Measure i, u32 on) { return p.sides[on][i] / n / ticks_per_ms; };
            const auto saved = [&](Measure i) { return p.differences[i] / n / ticks_per_ms; };
            const auto error = [&](Measure i) {
                const double mean = p.differences[i] / n;
                return std::sqrt(std::max(0.0, p.squares[i] / n - mean * mean) / (n - 1)) / ticks_per_ms;
            };
            LOG_WARNING(Render_Vulkan,
                        "{} pairs {}: frame off {:.3f} ms, on {:.3f} ms, off - on {:.3f} "
                        "+- {:.3f} ms; draw off {:.3f} us, on {:.3f} us, off - on {:.3f} +- {:.3f} us",
                        p.keep   ? "FEAT-SGT-094: keep"
                        : p.lean ? "PERF-SGT-472: lean"
                                 : "FEAT-SGT-091: buffer",
                        p.pairs, side(Frame, 0),
                        side(Frame, 1), saved(Frame), error(Frame), side(Draw, 0) * 1000.0,
                        side(Draw, 1) * 1000.0, saved(Draw) * 1000.0, error(Draw) * 1000.0);
            if (p.lean) {
                LOG_WARNING(Render_Vulkan,
                            "PERF-SGT-472: lean pairs, ms a frame: dispatches off {:.3f} on {:.3f}, off - on "
                            "{:.3f} +- {:.3f}; refreshes (some in those) off {:.3f} on {:.3f}, off - on {:.3f} +- "
                            "{:.3f}; idle pictures off {:.3f} on {:.3f}, off - on {:.3f} +- {:.3f}",
                            side(Dispatches, 0), side(Dispatches, 1), saved(Dispatches), error(Dispatches),
                            side(Refreshes, 0), side(Refreshes, 1), saved(Refreshes), error(Refreshes),
                            side(Evictions, 0), side(Evictions, 1), saved(Evictions), error(Evictions));
            }
        }
        p = {};
        return;
    }
    const Native::DrawTicks sums = Native::t_draw_ticks;
    const u32 left_out = lean ? BothFrames : 1;
    if (!p.running) {
        p = {};
        p.running = true;
        p.lean = lean;
        p.keep = keep;
        p.first = now;
        p.since = std::chrono::steady_clock::now();
        take_turn(0);
    } else {
        if (p.frames >= left_out) {
            p.frame_ticks += now - p.last;
            p.sums.ticks += sums.ticks - p.taken.ticks;
            p.sums.draws += sums.draws - p.taken.draws;
            p.sums.dispatches += sums.dispatches - p.taken.dispatches;
            p.sums.refreshes += sums.refreshes - p.taken.refreshes;
            p.sums.evictions += sums.evictions - p.taken.evictions;
        }
        if (++p.frames == TurnFrames) {
            const auto a_frame = [&](u64 ticks) { return double(ticks) / (TurnFrames - left_out); };
            const Turn done{a_frame(p.frame_ticks),
                            p.sums.draws ? double(p.sums.ticks) / p.sums.draws : 0.0,
                            a_frame(p.sums.dispatches), a_frame(p.sums.refreshes),
                            a_frame(p.sums.evictions)};
            if (p.turn & 1) {
                const Turn& off = off_turn(p.turn) ? done : p.before;
                const Turn& on = off_turn(p.turn) ? p.before : done;
                for (u32 i = 0; i < Measures; ++i) {
                    p.sides[0][i] += off[i];
                    p.sides[1][i] += on[i];
                    const double d = off[i] - on[i];
                    p.differences[i] += d;
                    p.squares[i] += d * d;
                }
                ++p.pairs;
            }
            p.before = done;
            ++p.turn;
            p.frames = 0;
            p.frame_ticks = 0;
            p.sums = {};
            take_turn(p.turn);
        }
    }
    p.last = now;
    p.taken = sums;
}

// PERF-GT7-303 (SHADGT_GT7_FRAME_COPY; off): 1 or 2 on, 3 by turns of 16 frames to measure it.
void NativeRenderer::InitFrameCopy() {
    const char* const env = std::getenv("SHADGT_GT7_FRAME_COPY");
    const char asked = env ? env[0] : '0';
    if (asked < '1' || asked > '3' || !Common::BindlessOn()) {
        return; // (with descriptor sets it is PerFrameShadow's)
    }
    const VAddr begin = PerFrameListed().first;
    if (begin == 0 || !Common::IsGt7()) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-303: SHADGT_GT7_FRAME_COPY not used: it is for GT7's per-frame memory");
        return;
    }
    frame_copy_buffer = device->CreateBuffer({.size = FrameCopy::Capacity,
                                              .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageUniform |
                                                       Native::Rhi::BufferUsageDeviceAddress,
                                              .memory = Native::Rhi::MemoryKind::Upload,
                                              .name = "GT7 per-frame memory"});
    if (!frame_copy_buffer || !frame_copy_buffer->Mapped()) {
        LOG_WARNING(Render_Vulkan, "PERF-GT7-303: no memory for a copy of GT7's per-frame memory");
        frame_copy_buffer.reset();
        return;
    }
    frame_copy = std::make_unique<FrameCopy>(begin, frame_copy_buffer->Mapped(), frame_copy_buffer->NativeHandle());
    frame_copy->BeginFrame(frame);
    g_frame_copy = frame_copy.get();
    copying.on = true;
    copying.turns = asked == '3' && second.mode != 2 && r.scheduler.CommandThreadRing();
    if (copying.turns) {
        r.scheduler.MeasureCard();
    }
    LOG_WARNING(Render_Vulkan, "PERF-GT7-303: GT7's per-frame memory from {:#x} on is read from a copy in video memory{}", begin,
                copying.turns  ? ", by turns of 16 frames"
                : asked == '3' ? " (no turns: PERF-SGT-496 takes them already, or there is no command thread)"
                               : "");
}

void NativeRenderer::FrameCopyFrame() {
    if (!frame_copy) {
        return;
    }
    auto& c = copying;
    frame_copy->BeginFrame(frame);
    const u64 pages = frame_copy->TakePages();
    c.counts[c.arm].pages += c.counted ? pages : 0;
    if (!c.turns) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    c.arm = c.taken.Begin(frame, now);
    c.counted = frame % FrameCopying::TurnFrames >= AmdGpu::FrameTurns::Settle;
    c.on = c.arm != 0;
    r.scheduler.SetCardMark(frame, c.counted ? c.arm : CardTime::NotCounted);
    const auto arms = c.taken.Take(now, std::chrono::seconds{10});
    if (!arms) {
        return;
    }
    const auto counts = std::exchange(c.counts, {});
    const auto& place = (*arms)[0];
    const auto& copy = (*arms)[1];
    const double frames = double(std::max<u64>(copy.frames, 1));
    LOG_WARNING(Render_Vulkan,
                "PERF-GT7-303 in 10 s: ms a frame (frames; ms of the card's work for the main queue): read in place {:.3f} ({}; {:.3f}), "
                "from the copy {:.3f} ({}; {:.3f}); {:.2f} MB copied a frame",
                place.Mean(), place.frames, r.scheduler.TakeCardMs(0), copy.Mean(), copy.frames, r.scheduler.TakeCardMs(1),
                double(counts[1].pages * FramePages::PageBytes) / (1024.0 * 1024.0) / frames);
}

} // namespace Vulkan
