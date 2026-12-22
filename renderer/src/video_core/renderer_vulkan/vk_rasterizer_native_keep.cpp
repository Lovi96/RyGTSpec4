// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-SGT-094, 095: what GT7 leaves as it was from one draw to the next is kept.
//
// The game sets a draw up by what changes: in its paused cockpit view 34% of the pixel stages have the
// program, registers and user data of the draw before, and 42% of the draws change no render state and
// neither program, only what the draw's own stages read. Every draw was bound and checked anew.
//
// 094: the pixel stage is always the first in a draw's bindings. When it is the last draw's, that part of
// the bindings stays, with the table and the constants uploaded for it: no buffer is looked up, no picture
// and nothing copied. The command thread says whether it is (SelectedStage::run); what the bind took from
// elsewhere is asked here (PixelStamps, the pictures' own state).
//
// 095: a draw that goes on with the last one's pass, state and pipeline does only what is its own: its
// stages' bindings, its vertices and its draw (RepeatDraw). Where anything turns out not to be so, the draw
// goes through RecordDraw as if it had not been tried.
//
// Both hold inside one command list only, and compare with the draw this recorder recorded last.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "common/bindless_switch.h"
#include "common/buffer_parts.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"

namespace Vulkan {

namespace {
constexpr u32 PixelStage = u32(Shader::SwStage::Fragment);
constexpr u32 PixelSet = Shader::Backend::StageSet(PixelStage);
static_assert(PixelStage == 0 && Shader::Backend::StageStart(PixelStage).buffer == 0);

/// The last draw's pixel stage, put aside for a draw that is bound in full and compared with it.
struct KeptCheck {
    bool due = false;
    const Shader::Info* stage = nullptr;
    std::vector<vk::DescriptorBufferInfo> buffers;
    std::vector<vk::DescriptorImageInfo> images;
    std::vector<const Native::ImageEntry*> sampled;
    std::vector<u32> table;
};
thread_local KeptCheck t_check;

/// Every n-th time (0: never).
bool CheckThis(u32& count) {
    const u32 every = Native::KeepCheckEvery();
    return every != 0 && ++count % every == 0;
}

u64 HandleOf(const vk::DescriptorImageInfo& info) {
    return u64(VkImageView(info.imageView)) | u64(VkSampler(info.sampler));
}
} // namespace

NativeRenderer::PixelStamps NativeRenderer::PixelStampsNow(const AmdGpu::Regs& regs) const {
    return {AreaStamp(true),
            registry->Generation(),
            registry->NotedGeneration(),
            SamplerState(),
            u64(regs.ta_bc_base.Address()),
            gpu_write_notes.load(std::memory_order_acquire),
            u64(writebacks.size()),
            region_writes_sorted};
}

bool NativeRenderer::KeepAllowed() const {
#if defined(NDEBUG)
    static const bool allowed = Common::BindlessOn() && !Common::DiagnosticsBuilt &&
                                !ParallelRecordingRequested() &&
                                !RetainedDrawsOn() && SnapshotBelow() == 0;
#else
    static constexpr bool allowed = false; // debug builds watch every bind
#endif
    using std::memory_order_relaxed;
    // FEAT-SGT-079: not with several recorders. What stands between two draws of one is looked at as if
    // nobody else recorded (the sources a later job took, the write-backs queued, the write sorts).
    return allowed && Native::g_keep_draws.load(memory_order_relaxed) && !r.liverpool->SecondQueueOn() && !CtxBinder() && !Ctx().active_slots &&
           !one_off_observer && read_clean_sources && !Ctx().widen_flat && !per_frame_drop_due &&
           Native::DirectTablesOn() &&
           Native::PictureSetsOn() && (Common::BufferParts() & Common::BufferPlans) &&
           !Native::g_direct_tables_verify.load(memory_order_relaxed) &&
           !Native::g_picture_sets_verify.load(memory_order_relaxed) &&
           !Common::g_buffer_verify.load(memory_order_relaxed) &&
           !Native::g_setup_verify.load(memory_order_relaxed) && !Native::OrderedTiming::Enabled() &&
           !r.FrameDumpCollecting() && !SceneTrace::Id() && !GpuMarkers::On() && !InPlaceSampled();
}

bool NativeRenderer::KeepPixel(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                               DrawBindings& b) {
    auto& px = b.pixel;
    px.kept = false;
    if (px.run == 0 || px.run != r.Rec().pixel_run || !Native::KeepPixelOn() || !KeepAllowed()) {
        return false;
    }
    Native::MemoCount(Native::MemoKeepAsked);
    const auto no = [](Native::MemoCounter why) {
        Native::MemoCount(why);
        return false;
    };
    const Shader::Info* const stage = pipeline.GetStages()[PixelStage];
    if (!stage || stage != px.stage || stage->identity != px.identity || b.failed || !b.TablesOnly() ||
        !b.heap || !(b.table_sets & (1u << PixelSet))) {
        return no(Native::MemoKeepOther);
    }
    // A job in between may have written what the stage's small buffers were copied from. (The same job:
    // a draw RepeatDraw gave up.)
    const u64 job = AmdGpu::t_recorder_jobs;
    if (job == 0 || (px.job + 1 != job && px.job != job)) return no(Native::MemoKeepJob);
    // The table and the copies lie in the list's upload memory.
    const Stream& s = Ctx().stream;
    if (!s.list || px.list != s.serial || px.commands != s.list || px.frame != frame) {
        return no(Native::MemoKeepList);
    }
    if (has_pending_region_writes.load(std::memory_order_acquire) || px.stamps != PixelStampsNow(regs) || SettleHeap(*b.heap) != b.slot_sequence) {
        return no(Native::MemoKeepStamp);
    }
    for (u32 i = 0; i < px.sampled; ++i) {
        auto* const entry = const_cast<Native::ImageEntry*>(b.sampled[i]);
        if (entry && !QuietPicture(*entry)) return no(Native::MemoKeepPicture);
    }
    // (One swapped for another after the bind, or read in another layout, was that draw's own.)
    for (u32 i = 0; i < px.images; ++i) {
        if (HandleOf(b.images[i]) != b.image_places[i].handle ||
            b.images[i].imageLayout != vk::ImageLayout::eGeneral) {
            return no(Native::MemoKeepPicture);
        }
    }
    static thread_local u32 checks = 0;
    if (CheckThis(checks)) {
        KeptCheck& check = t_check;
        check.due = true;
        check.stage = stage;
        check.buffers.assign(b.buffers.begin(), b.buffers.begin() + px.buffers);
        check.images.assign(b.images.begin(), b.images.begin() + px.images);
        check.sampled.assign(b.sampled.begin(), b.sampled.begin() + px.sampled);
        check.table = b.tables[PixelSet];
        return false;
    }
    // What the other stages added goes, as Clear does it.
    b.buffers.resize(px.buffers);
    b.buffer_places.resize(px.buffers);
    b.images.resize(px.images);
    b.image_places.resize(px.images);
    b.sampled.resize(px.sampled);
    b.stored.clear();
    b.image_entries.clear();
    b.gpu_writes.clear();
    b.region_writeback.reset();
    b.fill_pattern.reset();
    b.fill_arguments_snapshot.reset();
    b.fill_address = 0;
    b.fill_size = 0;
    b.writes_buffers = false;
    b.diag_records = 0;
    b.key_layout = nullptr;
    px.kept = true;
    px.job = AmdGpu::t_recorder_jobs;
    Native::MemoCount(Native::MemoKept);
    return true;
}

void NativeRenderer::StartBindings(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                                   DrawBindings& b, bool may_keep) {
    t_check.due = false;
    if (may_keep && KeepPixel(pipeline, regs, b)) {
        b.push = UserData(regs);
        std::copy(b.pixel.offsets.begin(), b.pixel.offsets.end(), b.push.buf_offsets.begin());
        return;
    }
    b.Clear();
    b.push = UserData(regs);
}

void NativeRenderer::CheckKeptPixel(const DrawBindings& b) {
    KeptCheck& check = t_check;
    if (!std::exchange(check.due, false)) return;
    Native::MemoCount(Native::MemoKeepChecked);
    const auto& table = b.tables[PixelSet];
    const char* what = nullptr;
    size_t at = 0;
    if (b.buffers.size() < check.buffers.size() || b.images.size() < check.images.size() ||
        b.sampled.size() < check.sampled.size() || table.size() != check.table.size()) {
        what = "sizes";
    }
    for (size_t i = 0; !what && i < check.sampled.size(); ++i) {
        if (b.sampled[i] != check.sampled[i]) what = "picture", at = i;
    }
    for (size_t i = 0; !what && i < check.images.size(); ++i) {
        if (HandleOf(b.images[i]) != HandleOf(check.images[i])) what = "view", at = i;
    }
    const size_t slots = 8 + check.buffers.size() * 4;
    for (size_t i = slots; !what && i < table.size(); ++i) {
        if (table[i] != check.table[i]) what = "slot", at = i - slots;
    }
    // A copy is at another place each time: its bytes are compared.
    const auto bytes = [&](const vk::DescriptorBufferInfo& info) -> const u8* {
        for (const auto& chunk : Ctx().stream.chunks) {
            if (chunk.buffer->NativeHandle() == u64(VkBuffer(info.buffer)) && chunk.buffer->Mapped()) {
                return chunk.buffer->Mapped() + info.offset;
            }
        }
        return nullptr;
    };
    for (size_t i = 0; !what && i < check.buffers.size(); ++i) {
        const u32* const row = table.data() + 8 + i * 4;
        const u32* const kept = check.table.data() + 8 + i * 4;
        if (std::equal(row, row + 4, kept)) continue;
        const auto& now = b.buffers[i];
        const auto& then = check.buffers[i];
        const u8* const x = bytes(now);
        const u8* const y = bytes(then);
        if (row[2] != kept[2] || row[3] != kept[3] || now.range != then.range || !x || !y ||
            std::memcmp(x, y, now.range) != 0) {
            what = "buffer", at = i;
        }
    }
    if (!what) return;
    Native::MemoCount(Native::MemoKeepDiffered);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1) < 20) {
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-094: a kept pixel stage is not what a full bind gives: program {:#x}, {} {} "
                    "({} buffers, {} pictures and samplers)",
                    check.stage->pgm_hash, what, at, check.buffers.size(), check.images.size());
    }
}

NativeRenderer::Repeat NativeRenderer::RepeatDraw(const AmdGpu::Regs& regs,
                                                  const GraphicsPipeline& pipeline,
                                                  const std::shared_ptr<const void>& owner,
                                                  bool is_indexed, u32 index_offset) {
    RecordContext& ctx = Ctx();
    const RecordContext::LastDraw& last = ctx.last_draw;
    Stream& s = ctx.stream;
    if (!Native::RepeatDrawsOn() || !KeepAllowed()) return Repeat::No;
    Native::MemoCount(Native::MemoRepeatAsked);
    const auto no = [](Native::MemoCounter why) {
        Native::MemoCount(why);
        return Repeat::No;
    };
    static_assert(std::tuple_size_v<decltype(last.registers)> == AmdGpu::RegVersions::Count);
    const auto* const versions = r.liverpool->DrawRegVersions();
    if (last.pipeline != &pipeline || last.is_indexed != is_indexed || !versions ||
        last.registers != versions->at) {
        return no(Native::MemoRepeatState);
    }
    const auto in_pass = [&] {
        return s.list && s.list == last.commands && s.serial == last.list && s.rendering &&
               s.pass_serial == last.pass;
    };
    if (!in_pass() || s.fb_held || !s.lds_readers.empty() || s.buffers_written || writebacks_due) {
        return no(Native::MemoRepeatPass);
    }
    using Versions = AmdGpu::RegVersions;
    const auto& made = s.dynamic.made_from;
    if (made.viewports != versions->at[Versions::Viewport] ||
        made.depth_stencil != versions->at[Versions::DepthStencil] ||
        made.primitive != versions->at[Versions::Primitive] ||
        made.raster != versions->at[Versions::Raster] || made.blend != versions->at[Versions::Blend] ||
        s.dynamic.Pending() ||
        UiHires::DrawMapping().scale != 0.0f || temporal.pending_out || temporal.hud_batch_open ||
        r.FrameDumpActive() || Rasterizer::ExposureLogOn() || Native::GpuCheckpoints::Requested()) {
        return no(Native::MemoRepeatState);
    }
    ctx.pass_kept = PassIsKept(regs, pipeline);
    const Targets& targets = ctx.targets_memo.targets;
    if (!ctx.pass_kept || !PassStillKept(targets)) return no(Native::MemoRepeatPass);
    static thread_local u32 checks = 0;
    if (CheckThis(checks)) return Repeat::Check;

    DrawBindings& b = NextBindings();
    StartBindings(pipeline, regs, b, true);
    const u64 bind_start = Native::MemoCountsOn() ? __rdtsc() : 0;
    BindStagesStable(pipeline.GetStages(), regs, false, b);
    if (bind_start) {
        Native::MemoCount(Native::MemoBindTicks, __rdtsc() - bind_start);
        Native::MemoCount(Native::MemoBindDraws);
    }
    if (b.failed || b.region_writeback || !b.gpu_writes.empty() || !b.stored.empty() || b.writes_buffers) {
        return no(Native::MemoRepeatGaveUp);
    }
    if (!b.pixel.kept) NoteSkippedReads(b, pipeline.GetStages()[PixelStage]);

    static thread_local VertexIndexState indices;
    const VertexRecord* record = nullptr;
    {
        SetupClock setup{ctx.setup_timed, Native::MemoSetupVertexTicks};
        record = FindVertexRecord(pipeline, regs, is_indexed, index_offset, indices);
        if (!record) {
            indices.attributes.clear();
            indices.input_bindings.clear();
            indices.buffers.clear();
            indices.offsets.clear();
            indices.sizes.clear();
            indices.strides.clear();
            indices.index_buffer = vk::Buffer{};
            indices.index_offset = 0;
            indices.index_type = vk::IndexType::eUint32;
            indices.index_count = 0;
            ResolveVertexBuffers(pipeline, regs, indices, RawVertexSharps());
            if (!ResolveIndices(regs, is_indexed, index_offset, false, indices)) {
                return no(Native::MemoRepeatGaveUp);
            }
            CheckVertexReach(pipeline, regs, is_indexed, index_offset);
            MakeVertexRecord(pipeline, indices);
        }
    }
    // The kept pictures are quiet, and the last draw read them in this pass.
    const std::span<const Native::ImageEntry* const> pictures{b.sampled};
    const auto others = pictures.subspan(b.pixel.kept ? b.pixel.sampled : 0);
    PrepareImages(others, {});
    // Anything recorded for the bindings ended the pass; a picture written since the last barrier (the
    // targets are among them) needs one.
    if (!in_pass() || s.buffers_written || writebacks_due || !PassStillKept(targets) ||
        std::ranges::any_of(others, [&](const Native::ImageEntry* entry) {
            return s.written.Contains(entry, s.hud);
        })) {
        return no(Native::MemoRepeatGaveUp);
    }

    // PERF-SGT-463: the draw's commands are published together.
    static const bool publish_once = [] {
        const char* env = std::getenv("SHADGT_DRAW_PUBLISH_ONCE");
        return !(env && env[0] == '0');
    }();
    struct RingHold {
        CommandRing* ring;
        explicit RingHold(CommandRing* ring_) : ring{ring_} {
            if (ring) ring->Hold();
        }
        ~RingHold() {
            if (ring) ring->Release();
        }
        RingHold(const RingHold&) = delete;
        RingHold& operator=(const RingHold&) = delete;
    } ring_hold{publish_once ? r.scheduler.CommandThreadRing() : nullptr};
    {
        SetupClock setup{ctx.setup_timed, Native::MemoSetupVertexTicks};
        if (record) {
            BindVertexRecord(*record, indices);
        } else {
            RecordVertexIndex(indices);
        }
    }
    Ctx().retired_pipeline_owners.Hold(owner);
    BindGraphics(s, pipeline, owner);
    const u64 push_start = Native::MemoCountsOn() ? __rdtsc() : 0;
    PushBindings(pipeline, vk::PipelineBindPoint::eGraphics, b);
    if (push_start) Native::MemoCount(Native::MemoPushTicks, __rdtsc() - push_start);
    const auto [vertex_offset, instance_offset] =
        DrawOffsets(regs, pipeline.GetStage(Shader::SwStage::Vertex), pipeline.GetFetchShader());
    const u32 instances = regs.num_instances.NumInstances();
    if (r.instance.NotesDrawsForFault()) {
        const auto& key = pipeline.GetGraphicsKey();
        NoteDrawForFault(XXH3_64bits(&key, sizeof(key)), u32(regs.stage_enable.hs_en != 0) << 8);
    }
    if (!b.failed) { // (no tables: as RecordDraw)
        const CmdBuf cmdbuf{s.cmd};
        const OcclusionScope occlusion_scope{*this, regs};
        if (is_indexed) {
            cmdbuf.drawIndexed(regs.num_indices, instances, 0, s32(vertex_offset), instance_offset);
        } else {
            cmdbuf.draw(regs.num_indices, instances, vertex_offset, instance_offset);
        }
    }
    // The targets' writes are noted already (PassStillKept, in this pass); of the reads, the others'.
    for (const auto* entry : others) s.read.Add(entry, s.hud);
    Native::MemoCount(Native::MemoNoteKept);
    if (GpuSegment* seg = GpuSeg()) {
        ++seg->draws;
        const u64 prims = u64(regs.num_indices) * std::max<u32>(instances, 1);
        if (prims > seg->max_prims) {
            const Shader::Info* const ps = pipeline.GetStages()[PixelStage];
            seg->max_prims = prims;
            seg->max_prims_ps = ps ? ps->pgm_hash : 0;
        }
    }
    CaptureNativeFsr(pipeline, targets, b);
    NATIVE_DIAGNOSTIC(++stats.draws);
    ++s.commands;
    ctx.last_draw.plain = true;
    Native::MemoCount(Native::MemoRepeated);
    ChunkFlushCheck();
    Report();
    return Repeat::Done;
}

} // namespace Vulkan