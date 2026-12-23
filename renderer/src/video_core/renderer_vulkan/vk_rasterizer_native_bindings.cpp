// REFACTOR-SGT-308: NativeRenderer's buffer and texture bindings, long-lived sets and late binding, moved from vk_rasterizer_native.cpp.
#include <map>
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "ryty_gpu/ryty_vr_in_place.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_probe.h"
#ifdef RYGT_VR_DEV
namespace Vulkan {
// GFX-GT7-366: who reads the game's TAA result in VR (set by the TAA pass's log in _draw.cpp).
std::atomic<const void*> g_vr_taa_result{};
std::atomic<u32> g_vr_taa_reads{};
inline void VrTaaRead(const void* entry, bool storage) {
    if (entry && entry == g_vr_taa_result.load(std::memory_order_relaxed) &&
        g_vr_taa_reads.fetch_add(1) < 16) {
        std::fprintf(stderr, "[vr] the TAA result %p is %s by a later pass\n", entry, storage ? "stored to" : "read");
    }
}
} // namespace Vulkan
#else
#define VrTaaRead(entry, storage) ((void)0)
#endif

namespace Vulkan {

#ifdef SHADGT_DIAGNOSTICS
// DIAG-GT7-303 (SHADGT_DIAG_PER_FRAME=1): every 5 s, what a video-memory copy of GT7's per-frame memory
// would take: its shader buffer reads and writes a frame, the upload epochs (submits, waits) they
// fall in, the 16 KB pages a copy would refresh, and the reads on pages the GPU writes.
template <class Stage, class Desc>
static void NotePerFrameUse(const Stage& stage, u32 index, VAddr base, u64 size, u64 frame, const Desc& desc) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DIAG_PER_FRAME");
        return env && env[0] == '1';
    }();
    if (!on || !InPerFrameMemory(base, 1)) return;
    static std::mutex mutex;
    static std::unordered_map<u64, u64> written;             // page -> frame the GPU wrote it
    static std::unordered_map<u64, std::pair<u64, u64>> last; // page -> frame, epoch it was copied for
    static u64 first = ~u64{0}, reads = 0, writes = 0, large_writes = 0, copies = 0, pages = 0, refused = 0, epochs = 0,
               epoch_seen = ~u64{0}, exact = 0;
    struct Slot { u64 binds = 0, refused = 0, smallest = ~u64{0}, largest = 0, stride = 0; };
    static std::map<std::array<u64, 4>, Slot> slots; // shader, buffer, kind, flags
    static auto since = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    if (first == ~u64{0}) first = frame;
    const u64 epoch = VideoCore::g_upload_epoch.load();
    if (epoch != epoch_seen) ++epochs, epoch_seen = epoch;
    Slot& slot = slots[{stage.pgm_hash, index, u64(desc.post_op),
                        u64(desc.is_written) | u64(desc.NoDirect()) << 1 | u64(desc.is_formatted) << 2 |
                            u64(stage.sw_stage) << 4}];
    ++slot.binds;
    slot.smallest = std::min(slot.smallest, size);
    slot.largest = std::max(slot.largest, size);
    if (desc.is_written) {
        ++writes;
        if (size > 1_MB) ++large_writes;
        for (u64 page = base >> 14; page <= (base + std::min<u64>(size, 1_MB) - 1) >> 14; ++page) written[page] = frame;
    } else {
        ++reads;
        bool bad = false;
        for (u64 page = base >> 14; page <= (base + std::min<u64>(size, 64_KB) - 1) >> 14; ++page) {
            if (const auto it = written.find(page); it != written.end() && it->second + 4 >= frame) {
                bad = true;
                continue;
            }
            auto& at = last[page];
            if (at.first != frame) ++pages;
            if (at != std::pair{frame, epoch}) ++copies, at = {frame, epoch};
        }
        refused += bad;
        slot.refused += bad;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds{5}) return;
    const double frames = double(std::max<u64>(1, frame - first));
    LOG_WARNING(Render_Vulkan,
                "DIAG-GT7-303: {:.0f} reads a frame ({:.0f} on pages the GPU wrote), {:.0f} writes ({:.1f} over 1 MB), "
                "{:.1f} epochs, {:.0f} pages of 16 KB, {:.0f} page copies",
                reads / frames, refused / frames, writes / frames, large_writes / frames, epochs / frames, pages / frames,
                copies / frames);
    std::vector<std::pair<std::array<u64, 4>, Slot>> top(slots.begin(), slots.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.binds > b.second.binds; });
    u32 n_written = 0, n_read = 0;
    for (const auto& [key, s] : top) {
        if ((key[3] & 1 ? n_written : n_read)++ >= 45) continue;
        LOG_WARNING(Render_Vulkan,
                    "DIAG-GT7-303: {} {:#x} stage {} buffer {} kind {}{}{}: {:.1f} a frame, {:.1f} refused, size {}-{}",
                    key[3] & 1 ? "write" : "read", key[0], key[3] >> 4, key[1], key[2], key[3] & 2 ? " nodirect" : "",
                    key[3] & 4 ? " formatted" : "", s.binds / frames, s.refused / frames, s.smallest, s.largest);
    }
    LOG_WARNING(Render_Vulkan, "DIAG-GT7-303: end, {:.0f} frames", frames);
    reads = writes = large_writes = copies = pages = refused = epochs = 0;
    slots.clear();
    first = frame;
    since = now;
}
#endif

namespace {


// WIDE-030: the same in a copy of a shader's flattened user data (constants the shader reads
// through user data pointers, copied when the draw was set up).
void WidenFlattened(u64 hash, u8* data, u32 size) {
    const float factor = WideFactor();
    if (factor == 1.0f || size < 64) return;
    static thread_local std::vector<float> m;
    m.resize(size / 4);
    std::memcpy(m.data(), data, m.size() * 4);
    FindCameraMatrices(m.data(), m.size(), [&](size_t o, bool rows, float l0, float l1, float l3) {
        for (int c = 0; c < 4; ++c) {
            const size_t i = rows ? o + c : o + c * 4;
            const float v = m[i] * factor;
            std::memcpy(data + i * 4, &v, 4);
        }
        LogWidened("flattened", hash, o * 4, rows, l0, l1, l3);
    });
}
} // namespace


// DIAG-GTS-509: a shader binding as a texture an image a checkerboard draw wrote.
static void NoteCheckerboardRead(VAddr address, u64 program, bool storage) {
    if (!CheckerboardDiagOn()) {
        return;
    }
    {
        std::scoped_lock lock{CheckerboardDiag::mutex};
        if (!CheckerboardDiag::targets.contains(address) || CheckerboardDiag::readers.size() >= 128 ||
            std::ranges::find(CheckerboardDiag::readers, std::pair{address, program}) !=
                CheckerboardDiag::readers.end()) {
            return;
        }
        CheckerboardDiag::readers.emplace_back(address, program);
    }
    LOG_WARNING(Render_Vulkan, "DIAG-GTS-510: shader {:#x} binds as a texture the image {:#x} a "
                               "2-sample-depth draw wrote{}",
                program, address, storage ? " as storage" : "");
}
void NativeRenderer::BindBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs, bool compute,
                                 Shader::Backend::Bindings& binding, DrawBindings& b) {
    const u64 alignment = r.instance.StorageMinAlignment();
#if !defined(NDEBUG)
    if (r.FrameDumpCollecting() && !compute &&
        regs.depth_buffer.DepthAddress() == 0x100ca70000 &&
        stage.sw_stage == Shader::SwStage::Vertex) {
        std::string values;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 64); ++i) {
            values += fmt::format(" {}:{:08x}@{:x}", i, stage.flattened_ud_buf[i],
                i < stage.flattened_ud_src.size() ? stage.flattened_ud_src[i] : 0);
        }
        r.FrameDumpEvent(fmt::format("shadow constants vs {:#x}:{}", stage.pgm_hash, values));
    }
    // DIAG-150 (SHADGT_WATCH_SHADERS=<hex,...>): a watched shader's buffers, how they are bound
    // and the first bytes guest memory holds there, and its flattened user data.
    if (Rasterizer::ExposureLogOn()) {
        r.ExposureLogShader(stage, "native"); // FIX-153 (diagnosis)
    }
    static const bool watching = Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
    const bool watched = watching && IsWatchedShader(stage.pgm_hash);
    static std::atomic<u64> watched_binds{};
    const u64 watched_bind = watched ? ++watched_binds : 0;
    // SHADGT_WATCH_SHADERS_ALL=1: every bind of the watched shaders, not a sample.
    static const bool log_all = Common::DiagEnv("SHADGT_WATCH_SHADERS_ALL") != nullptr;
    const bool log_watched =
        watched && (log_all || watched_bind <= 8 || watched_bind % 300 == 0);
    if (log_watched) {
        std::string flat;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 192); ++i) {
            flat += fmt::format(" {:08x}", stage.flattened_ud_buf[i]);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-150: native shader {:#x} use {}: {} dwords flattened:{}",
                    stage.pgm_hash, watched_bind, stage.flattened_ud_buf.size(), flat);
        // FIX-153 (diagnosis): where the walker read each run of flattened dwords.
        std::string sources;
        const auto& src = stage.flattened_ud_src;
        for (size_t i = 0; i < src.size();) {
            size_t j = i + 1;
            while (j < src.size() && src[j] != 0 && src[j] == src[j - 1] + 4) {
                ++j;
            }
            if (src[i] != 0) {
                sources += fmt::format(" [{}..{}] {:#x}", i, j - 1, src[i]);
            }
            i = j;
        }
        LOG_WARNING(Render_Vulkan, "DIAG-150: native shader {:#x} use {} sources:{}",
                    stage.pgm_hash, watched_bind, sources);
    }
#else
    constexpr bool watched = false;
    constexpr bool log_watched = false;
#endif
    // AMD defaults to the validated descriptor-backed buffer path
    // rather than repeating guest page-table walks for each scalar constant load.
    static const bool composition_descriptors = [&] {
        const char* env = std::getenv("SHADGT_COMPOSITION_BUFFER_DESCRIPTORS");
        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
    }();
    const bool descriptor_composition = composition_descriptors &&
        stage.sw_stage == Shader::SwStage::Fragment && IsSceneCompositionShader(stage.pgm_hash);
    static const bool postprocess_descriptors = [&] {
        const char* env = std::getenv("SHADGT_POSTPROCESS_BUFFER_DESCRIPTORS");
        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
    }();
    const bool descriptor_postprocess = postprocess_descriptors &&
        stage.sw_stage == Shader::SwStage::Fragment &&
        (stage.pgm_hash == 0x184b619c || stage.pgm_hash == 0x7cd92fb8);
#if !defined(NDEBUG)
    // Diagnostic A/B: retain shader compilation but use descriptor bindings.
    static const bool descriptor_only_a82d2fe = [] {
        const char* value = std::getenv("SHADGT_A82D2FE_DESCRIPTOR_ONLY");
        return value && value[0] == '1';
    }();
    const bool force_descriptor = descriptor_only_a82d2fe &&
        stage.sw_stage == Shader::SwStage::Compute && stage.pgm_hash == 0xa82d2fe;
    static std::atomic<bool> descriptor_diagnostic_logged{};
    if (force_descriptor && !descriptor_diagnostic_logged.exchange(true))
        LOG_WARNING(Render_Vulkan, "DIAG: 0xa82d2fe descriptor-only buffer binding active");
#else
    constexpr bool force_descriptor = false;
#endif
    // OPT-015: the stage set's upload memos (flattened user data, clip planes, D3 table).
    const u32 upload_slot = Shader::Backend::StageSet(u32(stage.sw_stage)) * 3;
    auto* direct = stage.uses_direct && !descriptor_composition && !force_descriptor
        ? r.buffer_cache.GetDirectMemory() : nullptr;
    // D3's table: page table L1 and zero page, then base, size and valid of each buffer read
    // through it.
    static thread_local DirectTableScratch table_scratch;
    auto direct_entries = table_scratch.Begin(stage.buffers.size(), direct != nullptr);
    constexpr u64 GpuAddressLimit = 1ULL << 40;
    // PERF-SGT-468
    auto& bind_memos = Ctx().bind_memos;
    const bool memo_stage = stage.pgm_hash != 0x8aa6e00c && stage.pgm_hash != 0xd0af5a54 &&
                            !BindSplitDiagOn() && !watched && !log_watched && GridVramMode() == 0 &&
                            !Common::DiagnosticsBuilt && !Native::OrderedTiming::Enabled();
    const u64 small_copy_bytes = SmallBufferCopyBytes();
    u32 index = 0;
    for (const auto& desc : stage.buffers) {
        const u32 buffer_index = index++;
        vk::DescriptorBufferInfo info{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
        // PERF-GT7-384: as the draw before bound it, when its descriptor holds the same words.
        bool taken = false;
        if (repeating && !direct) {
            if (!desc.IsSpecial()) {
                std::array<u32, 4> now{}, was{};
                desc.sharp_fetch.Fetch(stage.flattened_ud_buf.data(), reinterpret_cast<AmdGpu::Buffer*>(now.data()));
                desc.sharp_fetch.Fetch(repeating->stage_flat, reinterpret_cast<AmdGpu::Buffer*>(was.data()));
                taken = now == was;
            } else {
                taken = desc.buffer_type == Shader::BufferType::ClipPlanes;
            }
            if (taken) {
                info = repeating->bindings->buffers[b.buffers.size()];
                b.push.buf_offsets[binding.buffer] = repeating->bindings->push.buf_offsets[binding.buffer];
            }
        }
        if (taken) {
        } else if (desc.IsSpecial()) {
            switch (desc.buffer_type) {
            case Shader::BufferType::GdsBuffer:
                info = {Handle<VkBuffer_T>(gds->NativeHandle()), 0, gds->Size()};
                break;
            case Shader::BufferType::Flatbuf: {
                const u32 size = static_cast<u32>(stage.flattened_ud_buf.size() * sizeof(u32));
                if (size != 0 && stage.eye_words != 0) {
                    // PERF-GT7-714: twice, the second time for what is drawn into the right eye (EyesPatch).
                    const u32 one = stage.eye_words * u32(sizeof(u32));
                    const auto [buffer, offset, data] = Allocate(one * 2, alignment);
                    u8* const to = reinterpret_cast<u8*>(data);
                    std::memcpy(to, stage.flattened_ud_buf.data(), std::min(size, one));
                    std::memcpy(to + one, stage.flattened_ud_buf.data(), std::min(size, one));
                    b.right_eye[u32(stage.sw_stage)] = to + one;
                    info = {buffer, offset, one * 2};
                } else if (size != 0) {
                    const auto [buffer, offset, data] = Allocate(size, alignment);
                    static const bool on_binder = [] {
                        const char* env = std::getenv("SHADGT_FLAT_ON_BINDER");
                        return env && env[0] == '1' && !ParallelRecordingRequested();
                    }();
                    // GT7's temporal pass reads its constants' descriptors again after the binds.
                    if (on_binder && binder && !compute && !widen_flat && !hud_spread && !watched && !binding_prepared &&
                        stage.pgm_hash != 0xcfa125dd && &b >= Ctx().binding_slots.data() &&
                        &b < Ctx().binding_slots.data() + Ctx().binding_slots.size() &&
                        b.num_flats < b.flats.size()) {
                        auto& flat = b.flats[b.num_flats++];
                        flat.from = const_cast<Shader::Info*>(&stage);
                        flat.to = reinterpret_cast<u8*>(data);
                        flat.size = size;
                    } else {
                        std::memcpy(data, stage.flattened_ud_buf.data(), size);
                    }
                    if (widen_flat && stage.sw_stage == Shader::SwStage::Vertex) {
                        WidenFlattened(stage.pgm_hash, reinterpret_cast<u8*>(data), size); // WIDE-030
                    }
                    info = {buffer, offset, size};
                }
                if (watched) {
                    CompareFlatSources(stage); // DIAG-211 (diagnosis)
                }
#ifdef SHADGT_DIAGNOSTICS
                if (g_note_stale_flats.On()) {
                    NoteStaleFlats(stage); // DIAG-237 (diagnosis)
                }
#endif
                break;
            }
            case Shader::BufferType::ClipPlanes:
                if (regs.clipper_control.user_clip_plane_enable != 0) {
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const auto [buffer, offset] = UploadBytes(upload_slot + 1, planes.data(),
                                                              sizeof(planes), alignment); // OPT-015
                    info = {buffer, offset, sizeof(planes)};
                }
                break;
            case Shader::BufferType::DirectTable: {
                auto* memory = r.buffer_cache.GetDirectMemory();
                const auto table = table_scratch.Pack(stage.buffers.size(), direct_entries, memory);
                if (memory) {
                    Shader::DirectLearning::NoteBind(stage.pgm_hash, table.subspan(1), [&](u32 slot) {
                        return stage.buffers[slot].IsDirectEligible();
                    });
                }
                const u32 bytes = static_cast<u32>(table.size_bytes());
                const auto [buffer, offset] = UploadBytes(upload_slot + 2, table.data(), bytes, alignment);
                info = {buffer, offset, bytes};
                break;
            }
            case Shader::BufferType::SharedMemory: {
                const auto& cs_program = r.liverpool->DrawCsRegs();
                const u64 lds_size =
                    std::max<u64>(u64(cs_program.SharedMemSize()) * cs_program.NumWorkgroups(), 16);
                // GCN LDS is undefined when a workgroup starts: one GPU-only buffer serves every
                // dispatch (they are separated by barriers).
                auto& scratch = in_async ? lds_async : lds; // the queues overlap (PERF-GT7-318)
                if (!scratch || scratch->Size() < lds_size) {
                    scratch = device->CreateBuffer({
                        .size = std::max<u64>(Common::AlignUp(lds_size, 1_MB), 4_MB),
                        .usage = Native::Rhi::BufferUsageStorage,
                        .memory = Native::Rhi::MemoryKind::DeviceLocal,
                        .name = "native lds",
                    });
                }
                if (scratch) {
                    info = {Handle<VkBuffer_T>(scratch->NativeHandle()), 0, lds_size};
                }
                break;
            }
            default: {
                static std::atomic<u32> logged{};
                if (Sample(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "NAT-101: shader {:#x} uses buffer type {}, not supported in "
                                "native mode; bound empty",
                                stage.pgm_hash, u32(desc.buffer_type));
                }
                break;
            }
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            const u64 base = vsharp.base_address;
            const u64 sharp_size = vsharp.GetSize();
            if (GpuMarkers::On()) { // DIAG-SGT-474 (how it is bound is not followed here)
                GpuMarkers::NoteRange('b', base, sharp_size, buffer_index, u8(stage.sw_stage), 5,
                                      desc.is_written);
            }
#ifdef SHADGT_DIAGNOSTICS
            NotePerFrameUse(stage, buffer_index, base, sharp_size, frame, desc); // DIAG-GT7-303
#endif
            // PERF-SGT-457 (SHADGT_BUFFER_BIND_MEMO=0: off, =check: the full path still runs and
            // its answer is compared): a buffer read in place resolves to the same imported view
            // and offset while nothing it was resolved from has changed, so the answer is
            // remembered by address, size and the descriptor properties the path below tests.
            // What it was resolved from: the regions, mirrors and mappings (buffer_generation
            // and unmap_generation), the imported views (their epoch) and the end of the game's
            // per-frame memory; the listed ranges behind the cuts are fixed at start. In GT7's
            // cockpit view 90% of 19,500 such binds a frame repeat an earlier one, each at about
            // a quarter of the full path's cost. The table is small on purpose: at 1 MB its own
            // lines pushed the recorder's data out of the cache and took back most of the gain.
            static const int memo_mode = [] {
                const char* env = std::getenv("SHADGT_BUFFER_BIND_MEMO");
#if !defined(NDEBUG)
                // A hit skips this path's debug probes and watches: off unless asked for.
                if (!env || !*env) return 0;
#endif
                return !env || !*env ? 1 : env[0] == '0' ? 0 : env[0] == 'c' ? 2 : 1;
            }();
            BufferBindMemo* memo_set = nullptr;
            BufferBindMemo* memo_found = nullptr; // the entry holding this key
            bool memo_hit = false, memo_bound = false;
            // GFX-GT7-366: with the eye cameras jittered, the game's TAA constants are copied
            // when bound (not remembered, mirrored or read in place) and the jitter written in.
            float taa_jx = 0.0f, taa_jy = 0.0f;
            const bool taa_jitter = u32(stage.pgm_hash) == 0xcfa125dd && !desc.is_written &&
                                    RytyVr::FrameJitter(taa_jx, taa_jy);
            bool memo_in_view = false, memo_mirror_try = false;
            u32 memo_adjust = 0;
            const u64 memo_key = (sharp_size << 8) | 0x80 |
                                 (vsharp.num_records == UINT32_MAX ? 1 : 0) |
                                 (desc.IsDirectCandidate() ? 2 : 0) | (desc.NoDirect() ? 4 : 0) |
                                 (desc.IsDirectEligible() ? 8 : 0) |
                                 (descriptor_postprocess ? 16 : 0) | (direct ? 32 : 0);
            // Each of the three only ever counts up, so their sum moves when any does.
            const auto binding_epoch = [&] {
                return buffer_generation + unmap_generation.load(std::memory_order_acquire) +
                       VideoCore::DirectMemory::ImportedViewEpoch();
            };
            const u64 memo_epoch = binding_epoch();
            const u64 memo_cut = PerFrameEnd();
            const u32 memo_frame = static_cast<u32>(frame) & 0x7fffffffu;
#ifdef RYGT_VR_DEV
            if (RytyVr::Probe::Follows(stage.pgm_hash) && base && sharp_size) { // DIAG-GT7-784
                const Region* const over = RegionOver(base, std::min<u64>(sharp_size, 1_MB));
                RytyVr::Probe::NoteRead(stage.pgm_hash, 'b', buffer_index, base, sharp_size, vsharp.GetStride(), over ? over->begin : FrameShadow(base) ? 1 : 0);
            }
            if (base && sharp_size > PerFrameShadow::MaxRange && vsharp.num_records != UINT32_MAX && FrameShadow(base)) {
                static std::map<u64, u64> most; // the recorder's
                u64& known = most[stage.pgm_hash];
                RytyVr::Events::Note("buffer of the frame cut to 64 KB", base, sharp_size);
                if (sharp_size > known + known / 4) std::fprintf(stderr, "[cut] %llx b%u stride %u: %llx+%llx, frame %llu\n", (unsigned long long)stage.pgm_hash, u32(buffer_index), u32(vsharp.GetStride()), (unsigned long long)base, (unsigned long long)sharp_size, (unsigned long long)frame), known = sharp_size;
            }
#endif
            // PERF-GT7-303: a read of GT7's per-frame memory comes from its video-memory copy. An unbounded
            // one needs the bytes a draw can reach from its start; the rest of its range is only bound.
            if (!desc.is_written && base != 0 && sharp_size != 0 && stage.pgm_hash != 0x8aa6e00c && !taa_jitter) {
                if (auto* shadow = FrameShadow(base)) {
                    const u64 needed = sharp_size <= PerFrameShadow::MaxRange
                                           ? sharp_size
                                           : std::min(PerFrameShadow::Reach(), shadow->Left(base));
                    if (!RegionOver(base, needed)) {
                        if (const auto found = shadow->Read(base, needed, frame)) {
                            const u64 aligned = Common::AlignDown(found->second, alignment);
                            const u64 adjust = found->second - aligned;
                            b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                            info = {found->first, aligned, std::min(sharp_size, shadow->Left(base)) + adjust};
                            Ctx().last_bound = Bound::InPlace;
                            memo_bound = true;
                        } else {
                            NoteNotCopied(base, needed); // PERF-GT7-769
                        }
                    }
                }
            }
            if (!memo_bound && memo_mode != 0 && memo_stage && !desc.is_written &&
                base != 0 && sharp_size != 0 && sharp_size < GpuAddressLimit) {
                if (!bind_memos) {
                    bind_memos = std::make_unique<BufferBindMemo[]>(BindMemoSets * 2);
                }
                const u64 mixed = (base ^ (memo_key << 20)) * 0x9E3779B97F4A7C15ull;
                memo_set = &bind_memos[(mixed >> 56) * 2];
                if (memo_set[0].base == base && memo_set[0].key == memo_key) {
                    memo_found = &memo_set[0];
                } else if (memo_set[1].base == base && memo_set[1].key == memo_key) {
                    memo_found = &memo_set[1];
                }
                // PERF-SGT-462: not what may be copied when recorded (its size as bound, after
                // the cuts: the V#'s own is often far larger). A copy is never remembered.
                memo_hit = memo_found && memo_found->epoch == memo_epoch &&
                           memo_found->cut == memo_cut &&
                           (!(memo_found->frame_try & 0x80000000u) ||
                            (memo_found->frame_try & 0x7fffffffu) == memo_frame) &&
                           memo_found->info.range - memo_found->adjust >
                               std::max(small_copy_bytes, SnapshotBelow());
                if (memo_hit && memo_mode == 1 && !taa_jitter) {
                    const u64 size = memo_found->info.range - memo_found->adjust;
                    if ((memo_found->frame_try & 0x7fffffffu) != memo_frame) {
                        memo_found->frame_try = memo_frame;
                    }
                    info = memo_found->info;
                    b.push.AddOffset(binding.buffer, memo_found->adjust);
                    Ctx().last_bound = Bound::InPlace;
                    g_bind_hash = stage.pgm_hash; // DIAG-SGT-003
                    if (vsharp.GetStride() == 144) {
                        b.diag_records = base; // DIAG-214 (diagnosis)
                    }
                    if (InPlaceSampled()) {
                        in_place.Note(BoundKind(3), base, size); // NAT-142
                    }
                    memo_bound = true;
                }
            }
            if (!memo_bound) {
#if !defined(NDEBUG)
            // DIAG-204 (SHADGT_PROBE_SHADER=<hash>): that program's buffers and their first bytes.
            static const u64 probe_hash = [] {
                const char* env = std::getenv("SHADGT_PROBE_SHADER");
                return env && *env ? std::strtoull(env, nullptr, 16) : 0;
            }();
            if (probe_hash != 0 && stage.pgm_hash == probe_hash) {
                static std::atomic<u32> probes{};
                if (const u32 n = probes++; n < 64) {
                    std::array<u32, 16> head{};
                    const bool read = base != 0 && Core::RytyMemory::GuardedCopy(
                        head.data(), reinterpret_cast<const void*>(base), sizeof(head));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-204: {:#x} buffer {} V# base {:#x} stride {} records {} "
                                "dfmt {} nfmt {} swizzle {} tid {}: {}",
                                stage.pgm_hash, buffer_index, base, vsharp.GetStride(),
                                vsharp.num_records, u32(vsharp.GetDataFmt()),
                                u32(vsharp.GetNumberFmt()), u32(vsharp.swizzle_enable),
                                u32(vsharp.add_tid_enable),
                                read ? fmt::format("{:08x}", fmt::join(head, " "))
                                     : std::string{"unreadable"});
                }
            }
#endif
            // FIX-031 / FIX-036 / FIX-046: V#s that are not buffers are bound empty.
            const bool impossible =
                vsharp.num_records != UINT32_MAX &&
                (sharp_size >= GpuAddressLimit || base + sharp_size > GpuAddressLimit ||
                 (sharp_size >= 1_GB && base != 0 && !r.memory->IsValidMapping(base)));
            const bool unmapped =
                !impossible && base != 0 && sharp_size != 0 && !r.IsMappedStart(base);
            const bool bindable = base != 0 && sharp_size != 0 && !impossible && !unmapped;
            u64 size = bindable ? r.memory->ClampRangeSize(base, sharp_size) : 0;
            static const bool readable_cut = [] {
                const char* env = std::getenv("SHADGT_NATIVE_READABLE_CUT");
                return !(env && env[0] == '0');
            }();
            auto* readable_direct = r.buffer_cache.GetDirectMemory();
            g_bind_hash = stage.pgm_hash; // DIAG-SGT-003
            // FIX-SGT-329: 0xc959ee53's visibility states (GT7's CPU reads them back), right after
            // its occlusion blocks, go to guest memory wherever GT7 put them (0x10201ac700+0x27100
            // listed; in course memory after the preparation tour's scene).
            if (bindable && desc.is_written && stage.pgm_hash == 0xc959ee53 && size >= 4_KB) {
                LearnInplaceRange(base, size, "GT7 visibility states");
            }
            if (bindable) size = Native::ReadableBindingSize(base, size, desc.is_written,
                readable_cut, readable_direct != nullptr,
                [&](u64 a, u64 n) { std::shared_lock lock{buffer_map_mutex}; return RegionOver(a, n) != nullptr; },
                [&](u64 a, u64 n) { return readable_direct->EnsureImported(a, n); },
                [&](u64 a, u64 n) { return Native::ReadablePrefix(reinterpret_cast<const void*>(a), n); });
            if (bindable) size = PerFrameReadCut(base, size, desc.is_written); // FIX-GT7-195
            if (bindable) size = PerFrameWriteCut(base, size, desc.is_written); // FIX-SGT-191
            if (bindable) size = ListedReadCut(base, size, desc.is_written); // FIX-GT7-196
            // PERF-SGT-284: GT7's occlusion block from video memory.
            std::optional<std::pair<vk::Buffer, u64>> grid;
            if (bindable && size != 0) grid = GridScratch(&stage, base, size);
            if (grid) {
                info = {grid->first, grid->second, size};
                b.writes_buffers |= desc.is_written;
                if (desc.is_written) {
                    SnapshotLease::MarkUnsafe(base, size, 16);
                    b.gpu_writes.emplace_back(base, size); // NAT-119
                    if (RytyVr::InPlaceWatch::g_on) RytyVr::InPlaceWatch::g_bound_hash = stage.pgm_hash, RytyVr::InPlaceWatch::Written(base, size); // DIAG-GT7-762
                }
            }
            if (bindable && size != 0 && !grid) {
#if !defined(NDEBUG)
                // FIX-174 (diagnosis, SHADGT_NATIVE_WATCH_BUFFER=<hex address>+<hex size>): the
                // shaders that bind a buffer over that range (the first ones, then now and then).
                static const std::pair<VAddr, VAddr> watch_buffer = [] {
                    const char* env = Common::DiagEnv("SHADGT_NATIVE_WATCH_BUFFER");
                    if (!env || !*env) {
                        return std::pair<VAddr, VAddr>{};
                    }
                    char* end = nullptr;
                    const VAddr at = std::strtoull(env, &end, 16);
                    const u64 length = end && *end == '+' ? std::strtoull(end + 1, nullptr, 16) : 1;
                    return std::pair<VAddr, VAddr>{at, at + std::max<u64>(length, 1)};
                }();
                if (watch_buffer.first != 0 && base < watch_buffer.second &&
                    base + size > watch_buffer.first) {
                    static std::atomic<u32> watch_logged{};
                    if (Sample(watch_logged)) {
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-174 watch: {} shader {:#x} binds buffer {} {:#x}+{:#x} "
                                    "(frame {})",
                                    stage.sw_stage == Shader::SwStage::Compute ? "compute" : "draw",
                                    stage.pgm_hash, desc.is_written ? "write" : "read", base,
                                    size, frame);
                    }
                }
#endif
                if (vsharp.GetStride() == 144 && !desc.is_written) {
                    b.diag_records = base; // DIAG-214 (diagnosis)
                }
#if !defined(NDEBUG)
                const auto log_buffer = [&](const char* how) {
                    if (!log_watched) {
                        return;
                    }
                    std::array<u32, 4> head{};
                    const bool read = Core::RytyMemory::GuardedCopy(head.data(),
                                                        reinterpret_cast<const void*>(base),
                                                        std::min<u64>(size, sizeof(head)));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-150: frame {} native shader {:#x} use {} buffer {} {} "
                                "{:#x}+{:#x} stride {} records {:#x}: {}; memory {}",
                                frame, stage.pgm_hash, watched_bind, buffer_index,
                                desc.is_written ? "write" : "read", base, size, vsharp.GetStride(),
                                vsharp.num_records, how,
                                read ? fmt::format("{:08x} {:08x} {:08x} {:08x}", head[0], head[1],
                                                   head[2], head[3])
                                     : std::string{"unreadable"});
                };
#else
                constexpr auto log_buffer = [](const char*) {};
#endif
                // This known shader's 12-byte arguments are CPU command parameters. Freeze
                // them once for both the shader fallback and transfer path; GPU-backed
                // arguments retain the normal shader path and are never read as CPU values.
                const bool freeze_fill_args = stage.pgm_hash == 0x8aa6e00c &&
                    !desc.is_written && size >= 12 &&
                    (size == 12 || size == 16 ||
                     desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) &&
                    !RegionOver(base, 12);
                // 1848e4ed: keep bounded, read-only storage in a reusable device-local
                // mirror. The first direct view avoids a cross-piece gather while warming it.
                static const u64 mirror_storage = [] {
                    const char* env = std::getenv("SHADGT_NATIVE_MIRROR_STORAGE");
                    if (!env || !*env) return u64{64} * 1_MB;
                    char* end = nullptr;
                    const auto mb = std::strtoull(env, &end, 10);
                    if (*env == '-' || end == env || *end || mb > 4096) return u64{64} * 1_MB;
                    return u64{mb} * 1_MB;
                }();
                // PERF-SGT-462: a small read-only buffer no GPU work touched lately is copied
                // when recorded, as below the menus' limit: no mirror, no read in place.
                const u64 menu_below = SnapshotBelow();
                const bool copy_small = taa_jitter || (!desc.is_written && size > menu_below &&
                    size <= small_copy_bytes && !GpuWroteLately(frame, base, size));
                const u64 snapshot_below = copy_small ? size : menu_below;
                const bool mirrored_read = !freeze_fill_args && !desc.is_written &&
                    size <= mirror_storage && size > snapshot_below &&
                    vsharp.num_records != UINT32_MAX;
                bool mirror_bound = mirrored_read;
                std::optional<std::pair<vk::Buffer, u64>> in_view;
#if !defined(NDEBUG)
                const auto note_path = [&](u32 slot) { // DIAG-GTS-456
                    std::scoped_lock lock{g_barrier_stats_mutex};
                    auto& c = g_stage_buffer_paths[std::min<u32>(u32(stage.sw_stage), 7)];
                    ++c[slot];
                    c[slot + 1] += size;
                };
#endif
                if (mirrored_read && !RegionOver(base, size) && !MirrorHolding(base, size)) {
#if !defined(NDEBUG)
                    note_path(4); // first use: mirror made, this bind reads a direct view
#endif
                    std::ignore = MirrorBuffer(base, size);
                    memo_mirror_try = true;
                    mirror_bound = false;
                    if (direct && direct->EnsureImported(base, size)) {
                        if (const auto view = direct->FindBuffer(base, size)) {
                            in_view = std::pair{view->first->Handle(), view->second};
                            Ctx().last_bound = Bound::InPlace;
                            if (BindSplitDiagOn()) { // DIAG-SGT-003
                                NoteBindSplit(base, size, BindInPlaceRead, frame, stage.pgm_hash);
                            }
                        }
                    }
                }
#if !defined(NDEBUG)
                if (mirror_bound) note_path(2); // DIAG-GTS-456: bound from the mirror
#endif
                // PERF-SGT-257: a slot translated without the direct path (PERF-GTS-479's learned
                // flag, or SHADGT_FRAGMENT_IN_PLACE) is read in place through its storage descriptor
                // where the page table would have read it: the imported view holding the range,
                // else one span alias over it (FIX-SGT-014). Without this it fell to GuestBuffer,
                // which copies a range no single view holds (FIX-SGT-202's 59 -> 18 fps).
                if (!freeze_fill_args && !mirror_bound && !in_view && readable_direct &&
                    desc.IsDirectCandidate() && desc.NoDirect() &&
                    !(descriptor_postprocess && !desc.is_written) && size < (u64{1} << 32) &&
                    size > snapshot_below && !RegionOver(base, size) &&
                    readable_direct->EnsureImported(base, size)) {
                    auto view = readable_direct->FindBuffer(base, size);
#ifdef SHADGT_DIAGNOSTICS
                    const bool single = view.has_value();
#endif
                    // Without span aliases two thirds of GT Sport's such reads were copied
                    // (about 4 fps in a race).
                    if (!view) {
                        view = readable_direct->FindOrImportSpan(base, size);
                    }
                    if (view) {
                        in_view = std::pair{view->first->Handle(), view->second};
                        Ctx().last_bound = Bound::InPlace;
                    }
#ifdef SHADGT_DIAGNOSTICS
                    NoteNoDirectBind(stage.sw_stage, single ? 0 : view ? 1 : 2, size);
#endif
                }
                // PERF-GTS-479: a slot learned off that would read in place here is learned back.
                // Not gated on RegionOver: the region over such a buffer is the one its copy made
                // (and it kept the other shaders' direct reads off the range too).
                if (desc.IsDirectCandidate() && desc.NoDirect() && !freeze_fill_args &&
                    !mirror_bound && !in_view && direct &&
                    !(descriptor_postprocess && !desc.is_written) && size < (u64{1} << 32) &&
                    (desc.is_written || size > snapshot_below)) {
                    Shader::DirectLearning::NoteWouldReadInPlace(stage.pgm_hash, buffer_index);
                }
                if (!freeze_fill_args && !mirror_bound && !in_view && direct &&
                    !(descriptor_postprocess && !desc.is_written) &&
                    desc.IsDirectEligible() && size < (u64{1} << 32) &&
                    (desc.is_written || size > snapshot_below) && // FIX-170
                    !RegionOver(base, size) && direct->EnsureImported(base, size)) {
                    // D3: read in place through the page table; nothing bound.
                    direct_entries[buffer_index] = {u32(base), u32(base >> 32), u32(size), 1u};
                    if (desc.is_written) {
                        NoteGpuWrite(frame, base, size); // PERF-SGT-247
                        DropGathers(base, size);         // FIX-SGT-282
                    }
                    if (BindSplitDiagOn()) { // DIAG-SGT-003
                        NoteBindSplit(base, size, desc.is_written ? BindDirectWrite : BindDirectRead,
                                      frame, stage.pgm_hash);
                    }
                    // PERF-SGT-247: GT7 (races too) when nothing wrote the prefix lately.
                    const bool prefix_snapshot = SnapshotBelow() >= 4_KB ||
                        (ComputePrefixSnapshotOn() && !desc.is_written &&
                         stage.hw_stage == Shader::HwStage::Compute && size >= 4_KB &&
                         desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer &&
                         !GpuWroteLately(frame, base, 4_KB));
                    if (prefix_snapshot && stage.hw_stage == Shader::HwStage::Compute &&
                        size >= 4_KB &&
                        desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) {
                        constexpr u64 PrefixSize = 4_KB;
                        const auto [source, offset] = SnapshotRange(base, PrefixSize).value();
                        // PERF-GTS-461: the dispatch reads the snapshot where it lies in the
                        // list's upload memory (storage-aligned, kept until the list retires),
                        // instead of a device-local copy made for it. Each copy came with a
                        // transfer->compute barrier and ended rendering: ~170 GPU drains a frame
                        // in GT Sport's garage. SHADGT_COMPUTE_PREFIX_COPY=1: copy, as before.
                        static const bool prefix_copy = [] {
                            const char* env = std::getenv("SHADGT_COMPUTE_PREFIX_COPY");
                            return env && env[0] == '1';
                        }();
                        if (!prefix_copy) {
                            info = {source, offset, PrefixSize};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                        }
                        auto prefix = !prefix_copy ? nullptr : device->CreateBuffer({
                            .size = PrefixSize,
                            .usage = Native::Rhi::BufferUsageStorage |
                                     Native::Rhi::BufferUsageTransferDst,
                            .memory = Native::Rhi::MemoryKind::DeviceLocal,
                            .name = "native scalar prefix"});
                        if (prefix) {
                            EndRendering();
                            const vk::Buffer target{Handle<VkBuffer_T>(prefix->NativeHandle())};
                            // PERF-GTS-453: no resource_recording_serial bump. The copy writes a
                            // buffer made for this dispatch, and the transfer->compute barrier
                            // below orders it; the bump only made RunNeedsBarrier add a full
                            // barrier before every such dispatch (GT Sport's cube-map filter
                            // 0xd0af5a54, ~144 dispatches a frame in the garage, never overlapped).
                            Ctx().stream.cmd.copyBuffer(source, target,
                                vk::BufferCopy{.srcOffset = offset, .dstOffset = 0,
                                               .size = PrefixSize});
                            Ctx().stream.list->Barrier(Native::Rhi::ScopeTransfer,
                                                 Native::Rhi::ScopeCompute);
                            info = {target, 0, PrefixSize};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                            Ctx().stream.keep.push_back(std::move(prefix));
                        }
                    }
                    // Bounded zero-copy scalar prefix: alias an existing imported view.
                    // No gather, snapshot or new buffer allocation; out-of-prefix reads
                    // retain the existing direct translation and its full bounds.
                    static const bool prefix_descriptor = [&] {
                        const char* env = std::getenv("SHADGT_COMPUTE_PREFIX_DESCRIPTOR");
                        return env && *env ? env[0] == '1' : r.instance.GetVendorID() == 0x1002;
                    }();
                    if (prefix_descriptor && stage.sw_stage == Shader::SwStage::Compute &&
                        stage.pgm_hash == 0xd0af5a54 && !desc.is_written && size >= 4_KB &&
                        direct_entries[buffer_index][3] == 1u &&
                        desc.post_op == Shader::SharpFetchPostOp::ReadConstPointer) {
                        constexpr u64 PrefixSize = 4_KB;
                        if (const auto found = direct->FindBuffer(base, PrefixSize)) {
                            const u64 aligned = Common::AlignDown(found->second, alignment);
                            const u64 adjust = found->second - aligned;
                            b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                            info = {found->first->Handle(), aligned, PrefixSize + adjust};
                            direct_entries[buffer_index][3] = u32(PrefixSize);
                        }
                    }
                    if (InPlaceSampled()) {
                        in_place.Note(2, base, size); // NAT-142
                    }
#if !defined(NDEBUG)
                    {
                        // DIAG-GTS-456: read in place over the page table, by stage.
                        std::scoped_lock lock{g_barrier_stats_mutex};
                        auto& c = g_stage_buffer_paths[std::min<u32>(u32(stage.sw_stage), 7)];
                        ++c[0];
                        c[1] += size;
                        if (desc.is_written) ++c[6];
                        if (mirrored_read) ++c[7];
                    }
#endif
                    log_buffer("in place through the page table (D3)");
                    NoteGraphicsUse(base, size); // PERF-GT7-318
                } else if (const auto found = freeze_fill_args
                                                  ? SnapshotRange(base, 12)
                                                  : taa_jitter ? SnapshotRange(base, size)
                                                  : (in_view ? in_view : GuestBuffer(
                                                        base, size, desc.is_written, mirror_bound,
                                                        copy_small))) {
                    log_buffer(Ctx().last_bound == Bound::Region   ? "region"
                               : Ctx().last_bound == Bound::Mirror ? "mirror"
                                                             : "in place");
                    // GFX-GT7-366: the game's TAA (ps cfa125dd) un-jitters by its constants 20/21;
                    // with the eye cameras jittered by RyGT they become that jitter (c20 = -2 jx,
                    // c21 = 2 jy). Written into the copy the draw reads: the game's memory was
                    // copied already.
                    if (const float jx = taa_jx, jy = taa_jy; taa_jitter && size >= 88) {
                        for (const auto& chunk : Ctx().stream.chunks) {
                            if (chunk.buffer->Mapped() &&
                                vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} == found->first &&
                                found->second + 88 <= chunk.buffer->Size()) {
                                const std::array<float, 2> c{-2.0f * jx, 2.0f * jy};
                                u8* const at = chunk.buffer->Mapped() + found->second;
                                std::memcpy(at + 80, c.data(), sizeof(c));
                                // GFX-GT7-370: the shader also starts from the un-jittered place when it
                                // looks into the picture before, for the game's motion holds the jitter.
                                // Ours moves the viewport, so the motion does not: 24/25 take it back.
                                if (size >= 104) {
                                    std::array<float, 2> half;
                                    std::memcpy(half.data(), at + 56, sizeof(half));
                                    const std::array<float, 2> back{half[0] * c[0], half[1] * c[1]};
                                    std::memcpy(at + 96, back.data(), sizeof(back));
                                }
                                // GFX-GT7-430: told to vr_taa.frag in constants of the game's own way.
                                if (float share, falloff; RytyVr::TaaShare(share, falloff, true)) {
                                    const auto set = [at](u32 index, float value) {
                                        std::memcpy(at + index * 4, &value, sizeof(value));
                                    };
                                    if (RytyVr::FocusWanted()) set(7, RytyVr::GlintKnee());
                                    set(5, RytyVr::TaaMark()), set(10, falloff), set(22, share), set(23, RytyVr::SunAsGame());
                                }
                                break;
                            }
                        }
                    }
                    // A transfer fill may only use the exact CPU-owned argument snapshot
                    // already bound to this dispatch, never a later read of guest memory.
                    if (stage.pgm_hash == 0x8aa6e00c && !desc.is_written && size >= 12) {
                        for (const auto& chunk : Ctx().stream.chunks) {
                            if (chunk.buffer->Mapped() &&
                                vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} ==
                                    found->first && found->second <= chunk.buffer->Size() &&
                                12 <= chunk.buffer->Size() - found->second) {
                                std::array<u32, 3> words{};
                                std::memcpy(words.data(), chunk.buffer->Mapped() + found->second,
                                            sizeof(words));
                                b.fill_arguments_snapshot = words;
                                break;
                            }
                        }
                    }
                    if (watched && Ctx().last_bound == Bound::Region && !desc.is_written) {
                        CompareRegion(base, size, vsharp.GetStride(), found->first, found->second,
                                      stage.pgm_hash); // DIAG-211 (diagnosis)
                    }
                    const u64 aligned = Common::AlignDown(found->second, alignment);
                    const u64 adjust = found->second - aligned;
                    b.push.AddOffset(binding.buffer, static_cast<u32>(adjust));
                    const u64 bound_size = freeze_fill_args ? 12 : size;
                    memo_in_view = in_view.has_value();
                    memo_adjust = static_cast<u32>(adjust);
                    info = {found->first, aligned, bound_size + adjust};
                    b.writes_buffers |= desc.is_written;
                    if (InPlaceSampled()) {
                        in_place.Note(BoundKind(desc.is_written ? 4 : 3), base, size); // NAT-142
                    }
                    if (desc.is_written) {
                        SnapshotLease::MarkUnsafe(base, size, 16);
                        b.gpu_writes.emplace_back(base, size); // NAT-119
                    if (RytyVr::InPlaceWatch::g_on) RytyVr::InPlaceWatch::g_bound_hash = stage.pgm_hash, RytyVr::InPlaceWatch::Written(base, size); // DIAG-GT7-762
                    }
                } else if (RegionOver(base, size)) {
                    // A failed overlapping merge cannot fall back to a null descriptor:
                    // the work must not read stale guest bytes or silently drop its writes.
                    b.failed = true;
                }
            }
            if (memo_set) {
                if (memo_hit && !(memo_in_view && memo_found->info.buffer == info.buffer &&
                                  memo_found->info.offset == info.offset &&
                                  memo_found->info.range == info.range &&
                                  memo_found->adjust == memo_adjust)) {
                    static std::atomic<u32> logged{};
                    if (Sample(logged)) {
                        LOG_ERROR(Render_Vulkan,
                                  "PERF-SGT-457 check: shader {:#x} buffer {:#x}+{:#x} key {:#x} "
                                  "in view {} offset {:#x} range {:#x} adjust {}, remembered "
                                  "{:#x} {:#x} {} (frame {})",
                                  stage.pgm_hash, base, sharp_size, memo_key & 0xff, memo_in_view,
                                  u64(info.offset), u64(info.range), memo_adjust,
                                  u64(memo_found->info.offset), u64(memo_found->info.range),
                                  memo_found->adjust, frame);
                    }
                }
                if (memo_in_view && memo_epoch == binding_epoch() && memo_cut == PerFrameEnd()) {
                    BufferBindMemo* into = memo_found;
                    if (!into) {
                        // An empty way, else the one not used for longer, else either.
                        const u32 f0 = memo_set[0].frame_try & 0x7fffffffu;
                        const u32 f1 = memo_set[1].frame_try & 0x7fffffffu;
                        into = &memo_set[memo_set[0].base == 0 ? 0 : memo_set[1].base == 0 ? 1
                                         : f0 != f1 ? (f0 < f1 ? 0 : 1) : (base >> 6) & 1];
                    }
                    *into = {base, memo_key, memo_epoch, memo_cut, info, memo_adjust,
                             memo_frame | (memo_mirror_try ? 0x80000000u : 0u)};
                } else if (memo_found) {
                    *memo_found = {}; // bound another way now
                }
            }
            } // PERF-SGT-457
        }
        if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-buffer id={} stage={} program={:#x} binding={} descriptor={} special={} written={} handle={:#x} offset={} range={} direct={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,buffer_index,desc.IsSpecial(),desc.is_written,reinterpret_cast<u64>(static_cast<VkBuffer>(info.buffer)),info.offset,info.range,stage.uses_direct));
#ifdef RYGT_VR_DEV
        // DIAG-GT7-804: where the rain's lists lie, whichever way they were bound
        if (stage.pgm_hash == 0x9dec127e || stage.pgm_hash == 0x11dde19e || stage.pgm_hash == 0xf1badc8e || stage.pgm_hash == 0xf13d135c) {
            static std::unordered_map<u64, u32> seen;
            static std::mutex seen_mutex;
            std::scoped_lock lock{seen_mutex};
            if (u32& n = seen[stage.pgm_hash * 64 + binding.unified]; n++ % 600 == 5) {
                const auto is = [&](const auto& held) { return held && vk::Buffer{Handle<VkBuffer_T>(held->NativeHandle())} == info.buffer; };
                const char* how = "IN PLACE";
                for (const auto& [at, region] : regions) if (is(region.buffer)) how = "region";
                for (const auto& [at, mirror] : mirrors) if (is(mirror.buffer)) how = "mirror";
                for (const auto& chunk : Ctx().stream.chunks) if (is(chunk.buffer)) how = "copied";
                std::fprintf(stderr, "[rain] %llx slot %u offset %llx size %llx %s\n", static_cast<unsigned long long>(stage.pgm_hash), u32(binding.unified),
                             static_cast<unsigned long long>(info.offset), static_cast<unsigned long long>(info.range), how);
            }
        }
#endif
        b.buffers.push_back(info);
        b.write_sets.push_back(u8(Shader::Backend::StageSet(u32(stage.sw_stage)))); // SHD-002
        b.AppendStorageWrite(binding.unified++, in_place_storage_writes);
        ++binding.buffer;
    }
    (void)compute;
}

size_t NativeRenderer::TextureMemoSlot(const std::array<u64, 4>& raw_sharp, u32 flags) const {
    // PERF-GT7-767: two multiplications in place of a call to XXH3 (1 % of the recorder).
    const auto folded = [](u64 a, u64 b) {
        u64 high;
        const u64 low = _umul128(a, b, &high);
        return low ^ high;
    };
    const u64 hash = folded(folded(raw_sharp[0] ^ 0x9E3779B97F4A7C15ULL ^ flags, raw_sharp[1] ^ 0xFF51AFD7ED558CCDULL) ^
                                folded(raw_sharp[2] ^ 0xC4CEB9FE1A85EC53ULL, raw_sharp[3] ^ 0xA0761D6478BD642FULL),
                            0xE7037ED1A0B428DBULL);
    return hash & (Ctx().texture_memos.size() - 1);
}

/// PERF-SGT-456: see BindTextures.
static bool QuietTextureBinds() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_QUIET_TEXTURE_BIND");
        return !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::BindTextures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                                  Shader::Backend::Bindings& binding, DrawBindings& b) {
    if (NextMemoEnabled() && stage.images.size() > 1 && !r.FrameDumpCollecting()) {
        // PERF-GT7-014 (C): the stage's texture memo slots are fetched into the cache first;
        // each slot's first touch was the costliest line of BindTextures (a 1.4 MB table).
        for (const auto& image_desc : stage.images) {
            const auto tsharp = image_desc.GetSharp(stage);
            if (tsharp.Address() == 0) {
                continue;
            }
            std::array<u64, 4> raw_sharp{};
            std::memcpy(raw_sharp.data(), &tsharp, sizeof(raw_sharp));
            const u32 memo_flags = u32(image_desc.is_written) | (u32(image_desc.is_array) << 1) |
                                   (u32(image_desc.is_depth) << 2) |
                                   (u32(image_desc.mip_fallback_mode) << 3) |
                                   ((image_desc.constant_mip_index & 0xff) << 6) |
                                   (image_desc.NumBindings(stage) << 16) |
                                   (u32(image_desc.post_op == Shader::SharpFetchPostOp::NativeCubeSampling) << 31);
            const char* line =
                reinterpret_cast<const char*>(&Ctx().texture_memos[TextureMemoSlot(raw_sharp, memo_flags)]);
            _mm_prefetch(line, _MM_HINT_T0);
            _mm_prefetch(line + 64, _MM_HINT_T0);
        }
    }
    if(SceneTrace::Id()) {
        std::string constants;
        for(size_t i=0;i<std::min<size_t>(stage.flattened_ud_buf.size(),128);++i)constants+=fmt::format(" {}:{:08x}",i,stage.flattened_ud_buf[i]);
        r.FrameDumpEvent(fmt::format("scene-stage id={} stage={} program={:#x} image_count={} sampler_count={} scalar_words={} captured_words={} values{}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,stage.images.size(),stage.samplers.size(),stage.flattened_ud_buf.size(),std::min<size_t>(stage.flattened_ud_buf.size(),128),constants));
    }
    // Local, F8-only Autopolis cascade-consumer trace. Never changes bindings.
    const bool trace_cascade = r.FrameDumpCollecting() &&
        stage.sw_stage == Shader::SwStage::Fragment &&
        std::ranges::any_of(stage.images, [&](const auto& image) {
            const auto address = image.GetSharp(stage).Address();
            return address == 0x100ca70000 || address == 0x2900000000 ||
                   address == 0x2920000000;
        });
    if (trace_cascade) {
        std::string values;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 384); ++i) {
            values += fmt::format(" {}:{:08x}@{:x}", i, stage.flattened_ud_buf[i],
                i < stage.flattened_ud_src.size() ? stage.flattened_ud_src[i] : 0);
        }
        r.FrameDumpEvent(fmt::format("cascade-reader ps {:#x} indices {} instances {}:{}",
            stage.pgm_hash, regs.num_indices, regs.num_instances.NumInstances(), values));
        for (const auto& sampler : stage.samplers) {
            const auto sharp = sampler.GetSharp(stage);
            std::array<u32, sizeof(sharp) / sizeof(u32)> words{};
            std::memcpy(words.data(), &sharp, sizeof(sharp));
            std::string raw;
            for (const auto word : words) raw += fmt::format(" {:08x}", word);
            std::array<u32,4> color{};
            const auto address = regs.ta_bc_base.Address() +
                u64(sharp.border_color_ptr.Value()) * sizeof(color);
            const bool custom = sharp.border_color_type.Value() == AmdGpu::BorderColor::Custom;
            const bool readable = custom && Core::RytyMemory::GuardedCopy(
                color.data(), reinterpret_cast<const void*>(address), sizeof(color));
            r.FrameDumpEvent(fmt::format(
                "cascade-sampler ps {:#x} compare {} lod {}..{} bias {} border {:#x} "
                "custom {} readable {} rgba {:08x}/{:08x}/{:08x}/{:08x} raw{}",
                stage.pgm_hash, sampler.is_depth, sharp.MinLod(), sharp.MaxLod(),
                sharp.LodBias(), address, custom, readable, color[0],color[1],color[2],color[3],raw));
        }
    }
#if !defined(NDEBUG)
    // DIAG-207 (SHADGT_NULL_TEXTURES=<hash>:<hex slot mask>): that program's chosen texture slots
    // are bound empty, to see which one carries a wrong colour. Recorder-side draws only.
    static const std::pair<u64, u64> null_textures = [] {
        const char* env = std::getenv("SHADGT_NULL_TEXTURES");
        if (!env || !*env) {
            return std::pair<u64, u64>{0, 0};
        }
        char* end{};
        const u64 hash = std::strtoull(env, &end, 16);
        const u64 mask = end && *end == ':' ? std::strtoull(end + 1, nullptr, 16) : ~u64{0};
        return std::pair<u64, u64>{hash, mask};
    }();
    u32 slot = 0;
#endif
    for (const auto& image_desc : stage.images) {
#if !defined(NDEBUG)
        const bool null_slot = null_textures.first != 0 && stage.pgm_hash == null_textures.first &&
                               slot < 64 && ((null_textures.second >> slot) & 1);
        ++slot;
#endif
        auto tsharp = image_desc.GetSharp(stage);
        MatchExperimentalCompositionTexture(tsharp, stage, image_desc, *registry);
        {
            // DIAG-186 (diagnosis, with SHADGT_DIAG_PROGRAM_TEXTURES=<hash>): where that program's
            // small textures' descriptors were read (guest address of the T#'s first dword), and
            // whether GPU work writes there (a region), every 120 frames.
            static const u64 watched = [] {
                const char* env = Common::DiagEnv("SHADGT_DIAG_PROGRAM_TEXTURES");
                return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
            }();
            if (watched != 0 && stage.pgm_hash == watched && frame % 120 == 0 &&
                u64(tsharp.width + 1) * (tsharp.height + 1) <= 64) {
                const u32 at = image_desc.sharp_fetch.offsets[0];
                const u64 src = at < stage.flattened_ud_src.size() ? stage.flattened_ud_src[at] : 0;
                const bool region = src != 0 && RegionOver(src, 32) != nullptr;
                LOG_WARNING(Render_Vulkan, "DIAG-186: frame {} program {:#x} T# {:#x} {}x{} from "
                            "flat dword {} read at {:#x} ({}); T# {:08x} {:08x} {:08x} {:08x}",
                            frame, stage.pgm_hash, tsharp.Address(), tsharp.width + 1,
                            tsharp.height + 1, at, src,
                            src == 0 ? "user data" : region ? "in a GPU-written region" : "guest memory",
                            reinterpret_cast<const u32*>(&tsharp)[0],
                            reinterpret_cast<const u32*>(&tsharp)[1],
                            reinterpret_cast<const u32*>(&tsharp)[2],
                            reinterpret_cast<const u32*>(&tsharp)[3]);
                // DIAG-187: what wrote the descriptor there, and what the GPU holds there.
                static u32 histories = 0;
                if (src != 0 && histories < 4) {
                    ++histories;
                    PrintHistory(src, 32);
                    Region* over = RegionOver(src, 32);
                    if (over && src >= over->begin && src + 32 <= over->end &&
                        refresh_probes.size() < 64) {
                        auto buffer = device->CreateBuffer(
                            {.size = 32,
                             .usage = Native::Rhi::BufferUsageStorage |
                                      Native::Rhi::BufferUsageTransferDst,
                             .memory = Native::Rhi::MemoryKind::Readback,
                             .name = "descriptor probe"});
                        if (buffer && buffer->Mapped()) {
                            Begin();
                            GlobalBarrier();
                            Ctx().stream.cmd.copyBuffer(
                                vk::Buffer{Handle<VkBuffer_T>(over->buffer->NativeHandle())},
                                vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                vk::BufferCopy{.srcOffset = src - over->begin,
                                               .dstOffset = 0,
                                               .size = 32});
                            GlobalBarrier();
                            refresh_probes.push_back(
                                {std::move(buffer), r.scheduler.CurrentTick() + 1, frame,
                                 fmt::format("region words of the T# read at {:#x}", src)});
                        }
                    }
                }
            }
        }
        const bool cube_sampling = image_desc.post_op == Shader::SharpFetchPostOp::NativeCubeSampling;
        const u32 num_bindings = image_desc.NumBindings(stage);
        const u32 first = static_cast<u32>(b.images.size());
        const bool storage = image_desc.is_written;
        const bool compute_stage = stage.sw_stage == Shader::SwStage::Compute; // PERF-GT7-009
        if (compute_stage) {
            ++stats.compute_texture_lookups;
            stats.compute_texture_bindings += num_bindings;
        }
        // FIX-GT7-080: which descriptor of a compute stage each picture is bound to (SameTexelKey).
        const auto note_entry = [&](const Native::ImageEntry* entry) {
            if (!compute_stage) {
                return;
            }
            const size_t index = size_t(&image_desc - stage.images.data());
            if (b.image_entries.size() <= index) {
                b.image_entries.resize(index + 1, nullptr);
            }
            b.image_entries[index] = entry;
        };
        const auto add_write = [&] {
            b.write_sets.push_back(u8(Shader::Backend::StageSet(u32(stage.sw_stage)))); // SHD-002
            auto& write = b.writes.emplace_back(); // PERF-GT7-716: in place; made aside, the copy waited for the stores
            write.dstBinding = binding.unified;
            write.descriptorCount = num_bindings;
            write.descriptorType = storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
            write.pImageInfo = &b.images[first];
            binding.unified += num_bindings;
        };
        // DIAG-213 (diagnosis, SHADGT_WATCH_SHADERS with SHADGT_DIAG_IMAGE_SLOTS=1): every 30th
        // frame, each image slot of a watched shader: its T# and what it was bound to.
        static const bool slot_log = Common::DiagEnv("SHADGT_DIAG_IMAGE_SLOTS") != nullptr &&
                                     Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
        const bool log_slot = slot_log && frame % 30 == 0 && IsWatchedShader(stage.pgm_hash);
        // PERF-GT7-006: the slot's text is only made when it is logged (A, the reference, still
        // makes it for every slot, as before).
        const bool make_text = log_slot || !ReuseOn();
        const auto slot_text = [&](const auto& make_bound) {
            if (!make_text) {
                return;
            }
            const std::string bound = make_bound();
            if (log_slot) {
                LOG_WARNING(Render_Vulkan, "DIAG-213: frame {} program {:#x} slot {} T# {:#x} {}x{} "
                            "fmt {}/{} type {} levels {}-{} layers {}-{}{} -> {}", frame,
                            stage.pgm_hash, first, tsharp.Address(), tsharp.width + 1,
                            tsharp.height + 1, u32(tsharp.GetDataFmt()), u32(tsharp.GetNumberFmt()),
                            u32(tsharp.GetType()), u32(tsharp.base_level), u32(tsharp.last_level),
                            u32(tsharp.base_array), u32(tsharp.last_array),
                            image_desc.is_written ? " (store)" : "", bound);
            }
        };
        const auto bind_null = [&](u32 reason) {
            if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-null-image id={} stage={} program={:#x} binding={} reason={} address={:#x}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,reason,tsharp.Address()));
            const vk::ImageView stand_in =
                image_desc.is_depth && !storage && num_bindings == 1 && !cube_sampling
                    ? DepthStandIn(image_desc.is_array, true) // FIX-GT7-133
                    : vk::ImageView{};
            for (u32 i = 0; i < num_bindings; ++i) {
                b.images.push_back({VK_NULL_HANDLE, stand_in, vk::ImageLayout::eGeneral});
            }
            NATIVE_DIAGNOSTIC(++stats.null_images);
            NATIVE_DIAGNOSTIC(++stats.null_reasons[reason]);
            slot_text([&] { return fmt::format("NULL (reason {})", reason); }); // DIAG-213
            add_write();
        };
#if !defined(NDEBUG)
        if (null_slot) {
            static std::atomic<u32> logged{};
            if (logged++ < 16) {
                LOG_WARNING(Render_Vulkan, "DIAG-207: {:#x} texture slot {} bound empty",
                            stage.pgm_hash, slot - 1);
            }
            bind_null(0);
            continue;
        }
#endif
        // PERF-GT7-006: an empty T# (no address or format: ~0.8 a draw in GT7) is bound empty
        // before the memo is hashed; the memo never holds one.
        if (ReuseOn() && (tsharp.Address() == 0 ||
                          tsharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid ||
                          !magic_enum::enum_contains(tsharp.GetDataFmt()) ||
                          !magic_enum::enum_contains(tsharp.GetNumberFmt()))) {
            NATIVE_DIAGNOSTIC(++stats.texture_lookups);
            bind_null(0);
            continue;
        }
        // OPT-002: the picture and views this T# resolved to last time.
        NATIVE_DIAGNOSTIC(++stats.texture_lookups);
        TextureMemo* memo = nullptr;
        std::array<u64, 4> raw_sharp{};
        static_assert(sizeof(tsharp) == sizeof(raw_sharp));
        std::memcpy(raw_sharp.data(), &tsharp, sizeof(raw_sharp));
        const u32 memo_flags = u32(storage) | (u32(image_desc.is_array) << 1) |
                               (u32(image_desc.is_depth) << 2) |
                               (u32(image_desc.mip_fallback_mode) << 3) |
                               ((image_desc.constant_mip_index & 0xff) << 6) |
                               (num_bindings << 16) | (u32(cube_sampling) << 31);
        if (num_bindings <= 4 && stage.pgm_hash != 0xaa3822a3 && !r.FrameDumpCollecting()) {
            const size_t memo_slot = TextureMemoSlot(raw_sharp, memo_flags);
            memo = &Ctx().texture_memos[memo_slot];
            { // PERF-GT7-421
                auto& c = Ctx();
                c.texture_order.Seen(u32(memo_slot));
                const char* const line = reinterpret_cast<const char*>(&c.texture_memos[c.texture_order.Expected(5)]);
                _mm_prefetch(line, _MM_HINT_T0);
                _mm_prefetch(line + 64, _MM_HINT_T0);
                if (const auto* const due = c.texture_memos[c.texture_order.Expected(1)].entry) {
                    _mm_prefetch(reinterpret_cast<const char*>(&due->rewrite), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(&due->sources_dirty), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(&due->from_cpu), _MM_HINT_T0);
                }
            }
            // Revalidate the complete lookup/returned-image range before ever
            // dereferencing the old entry. Unmaps always invalidate it.
            if (memo->entry && memo->flags == memo_flags && memo->sharp == raw_sharp &&
                memo->generation != registry->Generation() + unmap_generation) {
                static const bool revalidate = [] {
                    const char* env = std::getenv("SHADGT_NATIVE_TEXTURE_REVALIDATE");
                    return !(env && env[0] == '0');
                }();
                const u64 registry_now = registry->Generation();
                const u64 unmap_now = unmap_generation.load(std::memory_order_acquire);
                const std::pair<VAddr, VAddr> range{memo->range_begin, memo->range_end};
                if (revalidate && memo->unmap_generation == unmap_now &&
                    registry_now - memo->registry_generation <= 256 &&
                    registry->Untouched(memo->registry_generation, {&range, 1})) {
                    memo->generation = registry_now + unmap_now;
                    memo->registry_generation = registry_now;
                }
            }
            if (memo->entry && memo->flags == memo_flags && memo->sharp == raw_sharp &&
                memo->generation == registry->Generation() + unmap_generation) {
                Native::ImageEntry* entry = memo->entry;
                // PERF-SGT-456 (SHADGT_QUIET_TEXTURE_BIND=0: off): a sampled picture with nothing
                // pending. Each call of the block below returns at its first test for it
                // (ApplyRewrite: no upload due, no rewrite, no stencil clear; SyncDepthTwin: a CPU
                // texture, or a drawn picture that can have no twin; RewrittenSmall: nothing
                // rewritten since seen; LayersRewritten: under 16 layers or 4 MB; RefreshSources:
                // sources clean), so none is called: 99% of 46,000 binds a frame in GT7's cockpit
                // view. A large layered texture's change check is still made, once (the block
                // makes it twice; the second finds the frame already checked).
                bool quiet = QuietTextureBinds() && !storage && read_clean_sources &&
                             !Common::DiagnosticsBuilt && !Native::OrderedTiming::Enabled() &&
                             entry->rewrite == Native::ImageEntry::Rewrite::None &&
                             !entry->stencil_clear_pending &&
                             !entry->sources_dirty.load(std::memory_order_relaxed);
                if (quiet && entry->from_cpu) {
                    quiet = !entry->needs_upload.load(std::memory_order_acquire) &&
                            entry->gpu_rewritten.load(std::memory_order_relaxed) <=
                                entry->rewrite_seen &&
                            !(entry->info.resources.layers >= 16 &&
                              entry->info.guest_size > (4ull << 20) &&
                              registry->LayersRewritten(*entry, frame));
                } else if (quiet) {
                    quiet = !(entry->image &&
                              entry->possible_depth_twin.load(std::memory_order_acquire));
                }
                entry->last_use.store(frame, std::memory_order_relaxed);
#if !defined(NDEBUG)
                if (Native::WatchedTexture(entry->info.guest_address,
                                           entry->info.guest_address + 1)) {
                    WatchBind(*entry, tsharp, storage, true, stage.pgm_hash); // FIX-157
                    NoteCheckerboardRead(entry->info.guest_address, stage.pgm_hash,
                                         storage); // DIAG-GTS-509
                }
#endif
                SeqBind(*entry, tsharp, storage, stage.pgm_hash); // DIAG-208 (diagnosis)
                if (!quiet) {
                    if (!storage && entry->from_cpu) registry->LayersRewritten(*entry, frame);
                    const bool skipped = ApplyRewrite(*entry, !storage); // NAT-120
                    SyncDepthTwin(*entry); // FIX-212
                    if (!storage) {
                        if (entry->from_cpu && registry->RewrittenSmall(*entry)) {
                            ++stats.small_rewrites; // FIX-202
                        }
                        if (entry->from_cpu) {
                            registry->LayersRewritten(*entry, frame); // FIX-221
                        }
                        RefreshCleared(*entry, skipped); // NAT-104 (FIX-197: targets too)
                    } else if (PartSyncOn()) {
                        RefreshSources(*entry); // FIX-210: a store counts as writing all of it
                    }
                }
                for (u32 i = 0; i < num_bindings; ++i) {
                    b.images.push_back({VK_NULL_HANDLE, memo->views[i], vk::ImageLayout::eGeneral});
                }
                (storage ? b.stored : b.sampled).push_back(entry); VrTaaRead(entry, storage); // GFX-GT7-366 (test builds)
                if (!storage && one_off_observer) one_off_observer->Sampled(entry->info.guest_address);
                note_entry(entry);
                slot_text([&] {
                    return fmt::format("{} {:#x} {}x{} v{} (memo)",
                                       entry->from_cpu ? "texture" : "target",
                                       entry->info.guest_address, entry->info.size.width,
                                       entry->info.size.height, entry->write_version.load());
                }); // DIAG-213
                add_write();
                NATIVE_DIAGNOSTIC(++stats.texture_memo_hits);
                NATIVE_DIAGNOSTIC(stats.compute_texture_hits += compute_stage ? 1 : 0);
                continue;
            }
        }
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            bind_null(0);
            continue;
        }
        if (!r.memory->IsValidGpuMapping(tsharp.Address(), 0)) {
            bind_null(1);
            continue;
        }
        if (LiverpoolToVK::TrySurfaceFormat(data_fmt, num_fmt) == vk::Format::eUndefined) {
            bind_null(2);
            continue;
        }
        if (const auto geometry_error =
                VideoCore::CheckImageDescriptorGeometry(tsharp, r.instance.GetImageLimits());
            geometry_error != VideoCore::ImageDescriptorGeometryError::None) {
            // FIX-GT7-076 (diagnosis): the first rejected sample counts, to tell a garbage T#
            // from a real 16-sample texture.
            if (geometry_error == VideoCore::ImageDescriptorGeometryError::SampleCount) {
                static std::atomic<u32> sample_rejects{0};
                if (sample_rejects.fetch_add(1, std::memory_order_relaxed) < 8) {
                    std::array<u64, 4> words{};
                    std::memcpy(words.data(), &tsharp, sizeof(words));
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-076: T# with {} samples bound empty, shader {:#x}, "
                                "address {:#x}, {}x{} type {} tile {} fmt {}/{}, words {:016x} "
                                "{:016x} {:016x} {:016x}",
                                tsharp.NumSamples(), stage.pgm_hash, tsharp.Address(),
                                tsharp.width + 1, tsharp.height + 1, u32(tsharp.GetType()),
                                u32(tsharp.GetTileMode()), u32(tsharp.GetDataFmt()),
                                u32(tsharp.GetNumberFmt()), words[0], words[1], words[2],
                                words[3]);
                }
            }
            bind_null(3);
            continue;
        }
        VideoCore::TextureCache::ImageDesc desc{tsharp, image_desc};
        const bool original_backing=HasImageBacking(desc.info.guest_address,desc.info.guest_size);
        const u64 original_address=desc.info.guest_address;
        const u32 original_first_mip=desc.view_info.range.base.level;
        const bool resident_view=!original_backing && !storage && !cube_sampling && num_bindings==1 &&
            image_desc.mip_fallback_mode==Shader::MipStorageFallbackMode::None &&
            RebaseResidentPrtView(desc,[&](u64 address,u64 bytes){return HasImageBacking(address,bytes);});
        if (resident_view && SceneTrace::Id()) r.FrameDumpEvent(fmt::format(
            "scene-prt-resident-view id={} program={:#x} original={:#x} first_mip={} resolved={:#x} bytes={} size={}x{} levels={}",
            SceneTrace::Id(),stage.pgm_hash,original_address,original_first_mip,desc.info.guest_address,
            desc.info.guest_size,desc.info.size.width,desc.info.size.height,desc.info.resources.levels));
        const auto trace_rejected_backing = [&](const char* failure) {
#ifdef _WIN32
            if (!SceneTrace::Id()) return;
            static thread_local u64 observed_frame=~u64{};
            static thread_local std::vector<std::pair<u64,u64>> seen;
            if (observed_frame!=frame) { observed_frame=frame; seen.clear(); }
            const std::pair<u64,u64> key{desc.info.guest_address,desc.info.guest_size};
            if (std::find(seen.begin(),seen.end(),key)!=seen.end() || seen.size()>=64) return;
            seen.push_back(key);
            const auto snapshot=SceneResidency::Observe(key.first,key.second,[](u64 address,SceneResidency::Region& region) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<const void*>(address),&info,sizeof(info))) return false;
                const auto begin=reinterpret_cast<u64>(info.BaseAddress);
                if (info.RegionSize>std::numeric_limits<u64>::max()-begin) return false;
                region={begin,begin+info.RegionSize,info.State,info.Protect,info.Type};
                return true;
            });
            const auto total=SceneResidency::Cover(snapshot,key.first,key.second);
            r.FrameDumpEvent(fmt::format("scene-rejected-backing id={} failure={} program={:#x} binding={} address={:#x} bytes={} tile={} prt={} size={}x{} levels={} layers={} view_base_mip={} view_last_mip={} min_lod={} cached_image={} observed={} committed={} complete={} query_failed={} invalid={} raw={:016x}/{:016x}/{:016x}/{:016x}",
                SceneTrace::Id(),failure,stage.pgm_hash,binding.unified,key.first,key.second,
                u32(desc.info.tile_mode),AmdGpu::IsPrt(desc.info.array_mode),desc.info.size.width,desc.info.size.height,
                desc.info.resources.levels,desc.info.resources.layers,u32(tsharp.base_level),u32(tsharp.last_level),
                float(tsharp.min_lod)/256.0f,registry->HasImageAt(key.first),total.observed,total.committed,snapshot.Complete(),
                snapshot.query_failed,snapshot.invalid,raw_sharp[0],raw_sharp[1],raw_sharp[2],raw_sharp[3]));
            for (const auto& region:snapshot.regions) {
                r.FrameDumpEvent(fmt::format("scene-backing-region id={} address={:#x} begin={:#x} end={:#x} state={:#x} protect={:#x} type={:#x}",
                    SceneTrace::Id(),key.first,region.begin,region.end,region.state,region.protect,region.type));
            }
            for (u32 mip=0;mip<std::min<u32>(desc.info.resources.levels,desc.info.mips_layout.size());++mip) {
                const auto& layout=desc.info.mips_layout[mip];
                const auto coverage=SceneResidency::Cover(snapshot,key.first+layout.offset,layout.size);
                r.FrameDumpEvent(fmt::format("scene-backing-mip id={} address={:#x} mip={} offset={} bytes={} observed={} committed={} complete={}",
                    SceneTrace::Id(),key.first,mip,layout.offset,layout.size,coverage.observed,coverage.committed,coverage.complete));
            }
#endif
        };
        // A valid base address is not sufficient: stale optional descriptors can
        // span gigabytes beyond their allocation. Reject before image creation,
        // guest-memory import, staging allocation or a detiling dispatch.
        if (!original_backing && !resident_view) {
            trace_rejected_backing("span");
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                LOG_WARNING(Render_Vulkan,
                    "IMAGE-BACKING: rejected ps/vs {:#x} image {:#x}+{:#x} {}x{}x{} pitch {} "
                    "mips {} layers {} tile {} bits {}; raw {:016x} {:016x} {:016x} {:016x}",
                    stage.pgm_hash, desc.info.guest_address, desc.info.guest_size,
                    desc.info.size.width, desc.info.size.height, desc.info.size.depth,
                    desc.info.pitch, desc.info.resources.levels, desc.info.resources.layers,
                    u32(desc.info.tile_mode), desc.info.num_bits,
                    raw_sharp[0], raw_sharp[1], raw_sharp[2], raw_sharp[3]);
            }
            bind_null(4);
            continue;
        }

        // FIX-046: an image must start inside the guest address space. FIX-081: GT Sport's grass
        // shader reads garbage T#s from one slot when the texture is unused; from there only an
        // image the game already made is bound.
        if (!r.IsMappedStart(desc.info.guest_address)) {
            trace_rejected_backing("start");
            bind_null(4);
            continue;
        }
        if (stage.pgm_hash == 0xaa3822a3 && image_desc.sharp_fetch.offsets[0] == 109 &&
            !registry->HasImageAt(desc.info.guest_address)) {
            bind_null(5);
            continue;
        }
        // FIX-GT7-184: a texture that would be made now over memory with no committed page, no
        // region the GPU wrote and no picture the GPU drew is bound empty, as FIX-GT7-068 does
        // for buffers. Nothing can be read for it: its upload copied zeros for its whole size
        // (NAT-042). IsMappedStart only tells that the start is in the guest arena, and the
        // geometry check allows up to 4 GiB. GT7's pixel shader 0x2a265dff (a 720x540
        // depth-to-distance pass) declares two textures it reads in a branch that is off in
        // races; the game leaves their slots as they were, and they hold whatever was there,
        // floats among them: a T# at 0x3f80000000 (1.0f) of 1x129 with 6 mips and 0x2ac00000
        // bytes, or of 1x385 with 5 or 6 mips and 0xaa000000 or 0xaa800000 bytes, with or
        // without the PS4 Pro mode. Each time the renderer made one of those and uploaded its
        // 0.7 or 2.7 GiB of zeros, the GPU device was lost right after (RyGT-Team/rygt7 issue
        // 54, on an RTX 3070 Ti; VK_EXT_device_fault: a write to an invalid address). Which
        // write faults is not known. Smaller ones pass at a price: a 1.3 GiB one was followed
        // by a 757 ms frame on an RTX 4070. An empty slot is not a zero-filled texture in every
        // respect (alpha 0 where a format without alpha gave 1, no swizzle, sizes of 0, the
        // depth stand-in for a depth compare): that only shows to a shader that reads it. From
        // 4 MB, as FIX-GT7-068: below, the zero-filled texture costs little and stays. The test
        // runs at each bind, so a texture whose memory is mapped later, or whose range a target
        // is drawn into later, is made then. SHADGT_NATIVE_UNREADABLE_TEXTURES=0: as before.
        static const bool unreadable_textures = [] {
            const char* env = std::getenv("SHADGT_NATIVE_UNREADABLE_TEXTURES");
            return !(env && env[0] == '0');
        }();
        Native::ImageEntry* entry = nullptr;
        if (unreadable_textures && !storage && desc.info.guest_size >= 4_MB) {
            entry = registry->Find(desc.info, false, frame, false);
            if (!entry && NothingToRead(desc.info)) {
                static std::atomic<u32> logged{};
                if (Sample(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-184: texture {:#x}+{:#x} ({}x{}, pitch {}, {} mips, {} "
                                "layers, tile {}, {}) of shader {:#x} has no mapped page and "
                                "nothing the GPU wrote; bound empty; T# {:016x} {:016x} {:016x} "
                                "{:016x}",
                                desc.info.guest_address, desc.info.guest_size,
                                desc.info.size.width, desc.info.size.height, desc.info.pitch,
                                desc.info.resources.levels, desc.info.resources.layers,
                                u32(desc.info.tile_mode), vk::to_string(desc.info.pixel_format),
                                stage.pgm_hash, raw_sharp[0], raw_sharp[1], raw_sharp[2],
                                raw_sharp[3]);
                }
                bind_null(7);
                continue;
            }
        }
        if (!entry) {
            entry = registry->Find(desc.info, storage, frame);
        }
        if (!entry) {
            bind_null(6);
            continue;
        }
        // A sampled-only fallback must never become a writable storage image.
        if (storage && !(vk::ImageUsageFlags{entry->backend_usage} &
                         vk::ImageUsageFlagBits::eStorage)) {
            bind_null(7);
            continue;
        }
#if !defined(NDEBUG)
        if (Native::WatchedTexture(desc.info.guest_address, desc.info.guest_address + 1)) {
            WatchBind(*entry, tsharp, storage, false, stage.pgm_hash); // FIX-157 (diagnosis)
            NoteCheckerboardRead(entry->info.guest_address, stage.pgm_hash,
                                 storage); // DIAG-GTS-509
        }
#endif
        SeqBind(*entry, tsharp, storage, stage.pgm_hash); // DIAG-208 (diagnosis)
        if (!storage && entry->from_cpu) registry->LayersRewritten(*entry, frame);
        const bool skipped = ApplyRewrite(*entry, !storage); // NAT-120 (NAT-133: textures too)
        SyncDepthTwin(*entry); // FIX-212
        if (!storage && r.FrameDumpCollecting()) {
            // FIX-152 (diagnosis): SHADGT_FRAME_DUMP_ALL_TEXTURES=1 dumps uploaded ones too.
            static const bool dump_all = [] {
                const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_ALL_TEXTURES");
                return env && env[0] == '1';
            }();
            if (VideoCore::FullFrameDump() || dump_all || !entry->from_cpu || SceneTrace::Id()) {
                auto key = Rasterizer::FrameDumpTextureKey(desc.info); // NAT-123
                if (std::ranges::find(dump_textures, key, &decltype(dump_textures)::value_type::first) ==
                    dump_textures.end()) {
                    dump_textures.emplace_back(std::move(key), entry);
                }
            }
        }
        if (!storage) {
            if (entry->from_cpu && registry->RewrittenSmall(*entry)) {
                ++stats.small_rewrites; // FIX-202
            }
            if (entry->from_cpu) {
                registry->LayersRewritten(*entry, frame); // FIX-221
            }
            // (part of the textures' time; reported apart; OPT-001: on timed draws only)
            PhaseClock sources_clock{stats.phase_ns[4]};
            RefreshCleared(*entry, skipped); // NAT-104 (FIX-197: targets too)
        } else if (PartSyncOn()) {
            RefreshSources(*entry); // FIX-210: a store counts as writing all of it
        }
        const auto fallback = image_desc.mip_fallback_mode;
        for (u32 i = 0; i < num_bindings; ++i) {
            auto view_info = desc.view_info;
            if (fallback == Shader::MipStorageFallbackMode::ConstantIndex) {
                view_info.range.base.level += image_desc.constant_mip_index;
                view_info.range.extent.levels = 1;
            } else if (fallback == Shader::MipStorageFallbackMode::DynamicIndex) {
                view_info.range.base.level += i;
                view_info.range.extent.levels = 1;
            }
            const vk::ImageView view =
                View(*entry, view_info, storage ? ViewUse::Storage
                                               : cube_sampling ? ViewUse::CubeSampled
                                                           : ViewUse::Sampled);
            if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-image id={} stage={} program={:#x} binding={} element={} storage={} comparison={} requested={:#x} actual={:#x} format={} size={}x{} levels={} layers={} view_mip={}+{} view_layer={}+{} min_lod={} fallback={} version={} dirty={} from_cpu={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,i,storage,image_desc.is_depth,desc.info.guest_address,entry->info.guest_address,u32(entry->info.pixel_format),entry->info.size.width,entry->info.size.height,entry->info.resources.levels,entry->info.resources.layers,view_info.range.base.level,view_info.range.extent.levels,view_info.range.base.layer,view_info.range.extent.layers,view_info.min_lod,u32(fallback),entry->write_version.load(),entry->needs_upload.load(),entry->from_cpu));
            if (trace_cascade) {
                r.FrameDumpEvent(fmt::format(
                    "cascade-view ps {:#x} requested {:#x} {}x{} mips {} layers {} "
                    "actual {:#x} {}x{} mips {} layers {} from-cpu {} depth {} "
                    "view mip {}+{} layer {}+{} min-lod {} comparison {} raw {:016x}/{:016x}/{:016x}/{:016x} "
                    "version {} uploads {} dirty {} kept {} tracked {} guest-modified {}",
                    stage.pgm_hash, desc.info.guest_address, desc.info.size.width, desc.info.size.height,
                    desc.info.resources.levels, desc.info.resources.layers, entry->info.guest_address,
                    entry->info.size.width, entry->info.size.height, entry->info.resources.levels,
                    entry->info.resources.layers, entry->from_cpu, bool(entry->info.props.is_depth),
                    view_info.range.base.level, view_info.range.extent.levels,
                    view_info.range.base.layer, view_info.range.extent.layers, view_info.min_lod,
                    image_desc.is_depth, raw_sharp[0],raw_sharp[1],raw_sharp[2],raw_sharp[3],
                    entry->write_version.load(),entry->total_uploads.load(),entry->needs_upload.load(),
                    entry->kept.load(),entry->guest_writes_tracked,entry->guest_modified.load()));
            }
            b.images.push_back({VK_NULL_HANDLE, view, vk::ImageLayout::eGeneral});
        }
        if (memo) {
            // OPT-002: remembered for the next draws reading this T# the same way.
            memo->sharp = raw_sharp;
            memo->flags = memo_flags;
            memo->entry = entry;
            for (u32 i = 0; i < num_bindings; ++i) {
                memo->views[i] = b.images[first + i].imageView;
            }
            memo->registry_generation = registry->Generation();
            memo->unmap_generation = unmap_generation.load(std::memory_order_acquire);
            memo->generation = memo->registry_generation + memo->unmap_generation;
            // PERF-GT7-047: what Find looked at, and the picture it answered with.
            memo->range_begin = std::min(desc.info.guest_address, entry->info.guest_address);
            memo->range_end =
                std::max(desc.info.guest_address + std::max<u64>(desc.info.guest_size, 1),
                         entry->info.guest_address + std::max<u64>(entry->info.guest_size, 1));
        }
        (storage ? b.stored : b.sampled).push_back(entry); VrTaaRead(entry, storage); // GFX-GT7-366 (test builds)
        if (!storage && one_off_observer) one_off_observer->Sampled(entry->info.guest_address);
        note_entry(entry);
        slot_text([&] {
            return fmt::format("{} {:#x} {}x{} v{}", entry->from_cpu ? "texture" : "target",
                               entry->info.guest_address, entry->info.size.width,
                               entry->info.size.height, entry->write_version.load());
        }); // DIAG-213
        add_write();
    }
    for (const auto& sampler : stage.samplers) {
        auto ssharp = ReadBindingSampler(sampler, stage, copy_literal_samplers);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                regs.ta_bc_base.Address() == 0)) {
            ssharp = AmdGpu::Sampler{};
        }
        if(SceneTrace::Id())r.FrameDumpEvent(fmt::format("scene-sampler id={} stage={} program={:#x} binding={} comparison={} compare_op={} min_lod={} max_lod={} original_bias={} sanitized_bias={} effective_bias={} effective_max_lod={} mip_filter={} min_filter={} mag_filter={} anisotropy={} clamp={}/{}/{} border={}",SceneTrace::Id(),u32(stage.sw_stage),stage.pgm_hash,binding.unified,sampler.is_depth,u32(ssharp.depth_compare_func.Value()),ssharp.MinLod(),ssharp.MaxLod(),sampler.GetSharp(stage).LodBias(),ssharp.LodBias(),std::min(ssharp.LodBias(),r.instance.MaxSamplerLodBias()),std::max(ssharp.MinLod(),ssharp.MaxLod()),u32(ssharp.mip_filter.Value()),u32(ssharp.xy_min_filter.Value()),u32(ssharp.xy_mag_filter.Value()),ssharp.MaxAniso(),u32(ssharp.clamp_x.Value()),u32(ssharp.clamp_y.Value()),u32(ssharp.clamp_z.Value()),u32(ssharp.border_color_type.Value())));
        // DIAG-235 (diagnosis, SHADGT_DIAG_HS_SAMPLERS=1): hull shader samplers, 40 at most.
        static const bool diag235 = Common::DiagEnv("SHADGT_DIAG_HS_SAMPLERS") != nullptr;
        static u32 diag235_lines = 0;
        if (diag235 && stage.sw_stage == Shader::SwStage::TessellationControl && diag235_lines < 40) {
            ++diag235_lines;
            LOG_WARNING(Render_Vulkan, "DIAG-235: hs {:#x} S# unnorm {} mip_filter {} xy_min {} "
                        "xy_mag {} min_lod {} max_lod {} lod_bias {}",
                        stage.pgm_hash, u32(ssharp.force_unnormalized.Value()),
                        u32(ssharp.mip_filter.Value()), u32(ssharp.xy_min_filter.Value()),
                        u32(ssharp.xy_mag_filter.Value()), ssharp.MinLod(), ssharp.MaxLod(),
                        u32(ssharp.lod_bias.Value()));
        }
        const vk::Sampler sampler_now = SamplerFor(ssharp, regs.ta_bc_base, sampler.is_depth, sampler.explicit_lod);
        auto& image_now = b.images.emplace_back(); // PERF-GT7-716
        image_now.sampler = sampler_now;
        image_now.imageLayout = vk::ImageLayout::eGeneral;
        b.write_sets.push_back(u8(Shader::Backend::StageSet(u32(stage.sw_stage)))); // SHD-002
        auto& write = b.writes.emplace_back();
        write.dstBinding = binding.unified++;
        write.descriptorCount = 1;
        write.descriptorType = vk::DescriptorType::eSampler;
        write.pImageInfo = &image_now;
    }
}

// FIX-GT7-133: an empty T# (address 0) sampled with a depth comparison was bound as a null
// descriptor, which reads 0 whatever the sampler says, so every comparison failed: "in shadow".
// On the console the texture unit still applies the sampler's addressing, and outside [0, 1] a
// border-clamped sampler returns its border colour. GT7's Scapes backdrop shades the ground the
// car's cascade doesn't cover with a fallback shadow map that is such an empty 1x1 T#, its matrix
// putting every point far outside, under a white-bordered, less-equal sampler: lit on the console,
// in full shadow here. All the ground around the car was about six times too dark (a pale
// rectangle where the car's cascade lit it, a dark band where the ground ended). A 1x1 depth image
// at the far depth (1.0: nothing in front, as an absent shadow map means) now stands in for such
// T#s; at 0, the strip of ground the matrix puts inside [0, 1] stayed a thin dark line across the
// road. SHADGT_NATIVE_DEPTH_STAND_IN=0: null descriptors, as before.
bool NativeRenderer::DepthStandInOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_DEPTH_STAND_IN");
        return !(env && env[0] == '0');
    }();
    return on;
}

vk::ImageView NativeRenderer::DepthStandIn(bool array, bool may_create) {
    if (!DepthStandInOn()) {
        return {};
    }
    const u32 i = array ? 1 : 0;
    if (const VkImageView ready = depth_stand_in_handles[i].load(std::memory_order_acquire)) {
        return vk::ImageView{ready};
    }
    if (!may_create) {
        return {};
    }
    if (!depth_stand_in) {
        depth_stand_in = device->CreateImage({
            .dim = Native::Rhi::ImageDim::D2,
            .format = Native::Rhi::FormatFromVk(VK_FORMAT_D32_SFLOAT),
            .width = 1,
            .height = 1,
            .layers = 1,
            .mips = 1,
            .usage = Native::Rhi::ImageUsageSampled | Native::Rhi::ImageUsageTransferDst,
            .name = "native depth stand-in",
        });
        if (!depth_stand_in) {
            return {};
        }
        Stream& s = Begin();
        EndRendering();
        device->RecordPendingImageInit(*s.list);
        s.cmd.clearDepthStencilImage(
            vk::Image{Handle<VkImage_T>(depth_stand_in->NativeHandle())}, vk::ImageLayout::eGeneral,
            vk::ClearDepthStencilValue{1.0f, 0},
            vk::ImageSubresourceRange{.aspectMask = vk::ImageAspectFlagBits::eDepth,
                                      .baseMipLevel = 0,
                                      .levelCount = 1,
                                      .baseArrayLayer = 0,
                                      .layerCount = 1});
        GlobalBarrier();
        LOG_WARNING(Render_Vulkan, "FIX-GT7-133: a 1x1 depth image at 1.0 stands in for empty T#s "
                    "sampled with a depth comparison (frame {})", frame);
    }
    auto& view = depth_stand_in_views[i];
    if (!view) {
        view = device->CreateImageView(
            depth_stand_in.get(),
            Native::Rhi::ImageViewDesc{.dim = array ? Native::Rhi::ViewDim::D2Array
                                                    : Native::Rhi::ViewDim::D2,
                                       .aspect = Native::Rhi::AspectDepth});
        if (!view) {
            return {};
        }
    }
    const VkImageView handle = Handle<VkImageView_T>(view->NativeHandle());
    depth_stand_in_handles[i].store(handle, std::memory_order_release);
    return vk::ImageView{handle};
}

void NativeRenderer::EnsureAheadArena() {
    if (ahead_arena.tried) return;
    ahead_arena.tried = true;
    // PERF-GTS-377 (SHADGT_AHEAD_UPLOAD_MB, 0 = off): a race draw's constants (about 550 bytes,
    // 25 to 34 MB a second) were hashed, copied to upload memory and copied again as a
    // reference by the recorder at commit: about 1.0 us of the 8.2 us a draw costs it.
    const char* env = std::getenv("SHADGT_AHEAD_UPLOAD_MB");
    // PERF-GTS-407: 128 MB unless set (0 = off).
    const u64 megabytes = env && *env ? std::strtoull(env, nullptr, 10) : 128;
    if (megabytes == 0) return;
    const u64 capacity = std::bit_ceil(std::clamp<u64>(megabytes, 16, 1024)) << 20;
    auto buffer = device->CreateBuffer({
        .size = capacity,
        .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageUniform |
                 Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageVertex |
                 Native::Rhi::BufferUsageIndirect | Native::Rhi::BufferUsageTransferSrc,
        .memory = Native::Rhi::MemoryKind::Upload,
        .name = "native ahead upload",
    });
    if (!buffer || !buffer->Mapped()) {
        LOG_WARNING(Render_Vulkan, "PERF-GTS-377: no {} MB ahead upload arena", capacity >> 20);
        return;
    }
    const u64 segments = capacity >> AheadArena::SegmentBits;
    ahead_arena.busy = std::make_unique<std::atomic<u64>[]>(segments);
    for (u64 i = 0; i < segments; ++i) ahead_arena.busy[i].store(0, std::memory_order_relaxed);
    ahead_arena.capacity = capacity;
    ahead_arena.handle = vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())};
    u8* const mapped = buffer->Mapped();
    ahead_arena.buffer = std::move(buffer);
    ahead_arena.mapped.store(mapped, std::memory_order_release);
    LOG_INFO(Render_Vulkan, "PERF-GTS-377: job threads copy draw constants into a {} MB arena",
             capacity >> 20);
}

bool NativeRenderer::AheadAllocate(u32 size, u64& position, u8*& data) {
    auto& arena = ahead_arena;
    u8* const mapped = arena.mapped.load(std::memory_order_acquire);
    if (!mapped || size == 0 || size > (u64{1} << AheadArena::SegmentBits)) return false;
    const u64 bytes = Common::AlignUp<u64>(size, AheadArena::Align);
    const u64 capacity = arena.capacity;
    u64 pos = 0, offset = 0;
    for (u32 attempt = 0;; ++attempt) {
        // The claim first, then the look at the segments (the recorder marks a segment first
        // and then looks at the head): one of the two always sees the other.
        pos = arena.head.fetch_add(bytes, std::memory_order_seq_cst);
        offset = pos & (capacity - 1);
        if (offset + bytes <= capacity) break; // else it straddles the end: claim again
        if (attempt == 2) return false;
    }
    auto* const semaphore = r.scheduler.GetWorkSemaphore();
    u64 known = semaphore->KnownGpuTick();
    const u64 first = offset >> AheadArena::SegmentBits;
    const u64 last = (offset + bytes - 1) >> AheadArena::SegmentBits;
    const u64 lap = pos / capacity;
    bool asked = false;
    for (u64 segment = first; segment <= last; ++segment) {
        // A segment's mark is the lap and the GPU tick of the last bytes bound in it. Bytes
        // of this lap are other claims, beside this one: only an earlier lap's can lie under
        // it. (Without the lap, the draws just bound in the segment being filled refused 30
        // to 45% of the copies.)
        const u64 mark = arena.busy[segment].load(std::memory_order_seq_cst);
        if ((mark >> AheadArena::TickBits) >= lap) continue;
        const u64 tick = mark & AheadArena::TickMask;
        if (tick > known && !asked) {
            semaphore->Refresh(); // the known tick is only as new as the last question
            known = semaphore->KnownGpuTick();
            asked = true;
        }
        if (tick > known) {
            arena.refused.fetch_add(1, std::memory_order_relaxed);
            return false; // the GPU has not run what was bound there
        }
    }
    position = pos;
    data = mapped + offset;
    arena.copied.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool NativeRenderer::AheadCommit(u64 position, u32 size, vk::DescriptorBufferInfo& info) {
    auto& arena = ahead_arena;
    if (!arena.buffer) return false;
    const u64 bytes = Common::AlignUp<u64>(size, AheadArena::Align);
    const u64 capacity = arena.capacity;
    const u64 offset = position & (capacity - 1);
    // The list being recorded binds them: the segments wait for the GPU to run it.
    const u64 tick = r.scheduler.CurrentTick() + 1;
    const u64 mark = ((position / capacity) << AheadArena::TickBits) |
                     (tick & AheadArena::TickMask);
    const u64 first = offset >> AheadArena::SegmentBits;
    const u64 last = (offset + bytes - 1) >> AheadArena::SegmentBits;
    for (u64 segment = first; segment <= last; ++segment) {
        auto& busy = arena.busy[segment];
        u64 seen = busy.load(std::memory_order_seq_cst);
        while (seen < mark && !busy.compare_exchange_weak(seen, mark, std::memory_order_seq_cst)) {
        }
    }
    // Claims only grow: once the head is a capacity past the position, a later claim may
    // have the same offsets.
    if (arena.head.load(std::memory_order_seq_cst) - position >= capacity) {
        ++arena.stale;
        return false;
    }
    info = vk::DescriptorBufferInfo{arena.handle, offset, size};
    ++arena.bound;
    return true;
}

static bool LongLivedSetsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_LONG_LIVED_SETS");
        // PERF-GTS-407: on unless set to something else
        const bool enabled = (!env || !*env || env[0] == '1') && !UiHires::Enabled();
        if (enabled) Native::DeadHandles::enabled.store(true, std::memory_order_release);
        return enabled;
    }();
    return on;
}

// PERF-GTS-398 (with SHADGT_PARALLEL_RECORDING=1; SHADGT_PARALLEL_LATE_BINDINGS=0: as before): a
// draw recorded by a pass worker has its descriptor sets looked up by that worker. The
// recorder did it for every such draw (PushBindings, 9.6% of its CPU time in a race at Tokyo
// with 87% of the draws recorded by workers), and handed over the sets.
static bool LateBindingsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PARALLEL_LATE_BINDINGS");
        return !(env && env[0] == '0') && ParallelRecordingRequested();
    }();
    return on;
}

// PERF-SGT-020: the recorder's last looked-up buffer sizes. Emptied when handles die: the
// driver may give a new buffer of another size the same handle value.
namespace {
/// FEAT-SGT-022: bumped when handles die, so the binder thread's cache is emptied too.
std::atomic<u64> g_buffer_size_epoch{0};
struct BufferSizeCache {
    std::array<std::pair<u64, u64>, 64> entries{};
    u64 epoch = 0;
    u64 Get(vk::Buffer buffer) {
        if (const u64 now = g_buffer_size_epoch.load(std::memory_order_acquire); now != epoch) {
            entries.fill({});
            epoch = now;
        }
        const u64 handle = u64(VkBuffer(buffer));
        auto& entry = entries[((handle >> 4) ^ (handle >> 11)) & 63];
        if (entry.first != handle) {
            entry = {handle, Native::BufferSizes::Find(handle)};
        }
        return entry.second;
    }
};
thread_local BufferSizeCache t_buffer_sizes;

/// The range a buffer bound with a dynamic offset is written with: the next power of two
/// (256 bytes or more) when the buffer still holds it from `offset`, or the range itself.
u64 BucketRange(vk::Buffer buffer, u64 offset, u64 range) {
    const u64 bucket = std::bit_ceil(std::max<u64>(range, 256));
    if (bucket == range || bucket > (u64{1} << 30)) return range;
    return offset + bucket <= t_buffer_sizes.Get(buffer) ? bucket : range;
}
} // namespace

void NativeRenderer::LongSetsUpkeep() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::LongSetsUpkeep}; // DIAG-SGT-023
    if (!LongLivedSetsOn()) return;
    static thread_local std::vector<u64> dead;
    const bool some = Native::DeadHandles::Take(dead);
    if (some) g_buffer_size_epoch.fetch_add(1, std::memory_order_release); // PERF-SGT-020
    if (skip_empty_long_sets_upkeep && !some && !long_sets_over_limit.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock<std::mutex> lock{long_sets_mutex, std::defer_lock};
    if (ParallelRecordingRequested() || binder) lock.lock(); // FEAT-SGT-022: the binder's too
    if (some) DropLongSets(dead);
    if (long_sets.entries.Size() > LongSetLimit || long_sets.unused_sets > 20000) FlushLongSets();
    if (skip_empty_long_sets_upkeep) long_sets_over_limit.store(false, std::memory_order_release);
}

bool NativeRenderer::CanBindLate(const Pipeline& pipeline, DrawBindings& b) {
    if (!LateBindingsOn() || !LongLivedSetsOn() || b.writes.empty()) return false;
    if (!b.groups_ready) b.PrepareWriteGroups();
    if (b.key_layout != pipeline.GetLayout()) b.PrepareDescriptorKeys(pipeline);
    u32 offsets = 0;
    bool any = false;
    for (u32 index = 0; index < b.grouped_writes.size(); ++index) {
        if (b.grouped_writes[index].empty() || index == pipeline.PushSet()) continue;
        const u32 dynamic = pipeline.DynamicBuffers(index);
        if (dynamic == 0 || !b.descriptor_keys[index].cacheable || !pipeline.SetLayout(index)) {
            return false; // a set of the list's own cache: the recorder's
        }
        offsets += dynamic;
        any = true;
    }
    return any && offsets <= 128;
}

void NativeRenderer::BindLateThunk(void* owner, void* prepared,
        std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
        std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
        boost::container::static_vector<u32, 128>& offsets) {
    static_cast<NativeRenderer*>(owner)->BindLate(*static_cast<PreparedDraw*>(prepared), sets,
                                                  counts, offsets);
}

void NativeRenderer::BindLate(PreparedDraw& p,
        std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
        std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
        boost::container::static_vector<u32, 128>& offsets) {
    // As PushBindings does for a long-lived set, without the stream: the key without the
    // offsets, the table, and on a miss a set written at once (it is bound right after, and
    // another thread may find it in the table as soon as the lock is given up).
    const Pipeline& pipeline = *p.pipeline;
    DrawBindings& b = p.bindings;
    const vk::Device vk_device = r.instance.GetDevice();
    static thread_local std::vector<u64> key;
    static thread_local std::vector<vk::WriteDescriptorSet> updates;
    static thread_local std::vector<vk::DescriptorBufferInfo> infos;
    static thread_local std::vector<u64> handles;
    const auto fits = [](const vk::DescriptorBufferInfo& info) {
        return info.buffer && info.range != VK_WHOLE_SIZE && info.offset <= 0xFFFFFFFFull;
    };
    for (u32 index = 0; index < b.grouped_writes.size() && index < sets.size(); ++index) {
        const auto& writes = b.grouped_writes[index];
        if (writes.empty() || index == pipeline.PushSet()) continue;
        const u32 dynamic = pipeline.DynamicBuffers(index);
        auto& prepared_key = b.descriptor_keys[index];
        if (dynamic == 0 || offsets.size() + dynamic > offsets.capacity()) continue; // CanBindLate
        prepared_key.RefreshBuffers<false>();
        const auto& words = prepared_key.words;
        const size_t at = offsets.size();
        offsets.resize(at + dynamic, 0u);
        key.assign(words.begin(), words.end());
        for (const auto& entry : prepared_key.buffers) {
            const u64 buffer = words[entry.word];
            const u64 offset = words[entry.word + 1];
            const u64 range = words[entry.word + 2];
            if (entry.slot >= dynamic || buffer == 0 || range == VK_WHOLE_SIZE ||
                offset > 0xFFFFFFFFull) {
                continue;
            }
            offsets[at + entry.slot] = static_cast<u32>(offset);
            key[entry.word + 1] = 0;
        }
        const XXH128_hash_t wide = XXH3_128bits(key.data(), key.size() * sizeof(u64));
        counts[index] = static_cast<u8>(dynamic);
        const vk::DescriptorSetLayout layout = pipeline.SetLayout(index);
        const u64 layout_key = u64(VkDescriptorSetLayout(layout));
        std::scoped_lock lock{long_sets_mutex};
        if (const auto kept = long_sets.entries.Find(wide.low64, wide.high64)) {
            sets[index] = kept;
            ++long_sets.late_hits;
            continue;
        }
        const vk::DescriptorSet set = MakeLongSet(layout);
        if (!set) continue; // as a draw the recorder finds no set for: not bound
        size_t buffer_count = 0;
        for (const auto& write : writes) {
            if (write.pBufferInfo) buffer_count += write.descriptorCount;
        }
        updates.clear();
        infos.clear();
        infos.reserve(buffer_count);
        handles.clear();
        handles.push_back(layout_key);
        for (const auto& write : writes) {
            auto update = write;
            update.dstSet = set;
            if (write.pBufferInfo) {
                const size_t first = infos.size();
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    auto info = write.pBufferInfo[n];
                    handles.push_back(u64(VkBuffer(info.buffer)));
                    if (write.descriptorType == vk::DescriptorType::eStorageBuffer &&
                        write.dstBinding + n < dynamic && fits(info)) {
                        info.offset = 0;
                    }
                    infos.push_back(info);
                }
                if (write.descriptorType == vk::DescriptorType::eStorageBuffer) {
                    update.descriptorType = vk::DescriptorType::eStorageBufferDynamic;
                }
                update.pBufferInfo = infos.data() + first;
            } else if (write.pImageInfo) {
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    handles.push_back(u64(VkImageView(write.pImageInfo[n].imageView)));
                    handles.push_back(u64(VkSampler(write.pImageInfo[n].sampler)));
                }
            }
            updates.push_back(update);
        }
        vk_device.updateDescriptorSets(
            vk::ArrayProxy<const vk::WriteDescriptorSet>{static_cast<u32>(updates.size()),
                                                         updates.data()}, {});
        // A handle of the set that died after the draw went into its packet: the recorder
        // has dropped that handle's sets already and would not see this one. It is used for
        // this draw and written again once the GPU ran the draw's list.
        bool died = long_sets.dead_count - p.late_dead_seq > long_sets.dead_ring.size();
        for (u64 n = p.late_dead_seq; !died && n < long_sets.dead_count; ++n) {
            const u64 dead = long_sets.dead_ring[n % long_sets.dead_ring.size()];
            died = std::ranges::find(handles, dead) != handles.end();
        }
        if (died || !StoreLongSet(wide.low64, wide.high64, layout, set, handles)) {
            long_sets.retired.push_back({p.late_retire_tick, layout_key, set});
            ++long_sets.late_not_kept;
        } else {
            ++long_sets.late_made;
        }
        sets[index] = set;
    }
}

vk::DescriptorSet NativeRenderer::MakeLongSet(vk::DescriptorSetLayout layout) {
    const vk::Device vk_device = r.instance.GetDevice();
    // PERF-GTS-376: a set of a dropped entry first (the GPU is done with it).
    const u64 layout_key = u64(VkDescriptorSetLayout(layout));
    if (!long_sets.retired.empty()) {
        const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        while (!long_sets.retired.empty() && long_sets.retired.front().tick <= done) {
            const auto& ready = long_sets.retired.front();
            long_sets.spare[ready.layout].push_back(ready.set);
            long_sets.retired.pop_front();
        }
    }
    if (const auto it = long_sets.spare.find(layout_key);
        it != long_sets.spare.end() && !it->second.empty()) {
        const vk::DescriptorSet set = it->second.back();
        it->second.pop_back();
        ++long_sets.rewritten;
        return set;
    }
    for (u32 attempt = 0; attempt < 2; ++attempt) {
        if (long_sets.pools.empty() || attempt == 1) {
            long_sets.pools.push_back(TakeDescriptorPool());
        }
        const vk::DescriptorSetAllocateInfo alloc{
            .descriptorPool = long_sets.pools.back(),
            .descriptorSetCount = 1,
            .pSetLayouts = &layout,
        };
        vk::DescriptorSet set{};
        if (vk_device.allocateDescriptorSets(&alloc, &set) == vk::Result::eSuccess) {
            return set;
        }
    }
    return {};
}

bool NativeRenderer::AheadRetained(const PreparedDraw& p, size_t info_index,
                                   const vk::DescriptorBufferInfo& info) {
    // FIX-GTS-393: with SHADGT_AHEAD_UPLOAD_MB a prepared draw's constants are bound from the
    // ahead arena (PERF-GTS-377), not from one of the list's upload chunks. Parallel recording
    // only took a buffer info for upload memory when its buffer was one of those chunks, so
    // with the arena on it refused every draw (742,275 of 840,428 in 10 s at Tokyo, all at
    // this check). The arena's bytes hold as a chunk's do: the segments are marked with the
    // tick of the list being recorded, and no thread writes there before the GPU ran it. The
    // mark is made again here, for the list open now (a Splice since the commit opened a new
    // one), and the position is checked against the head as at the commit.
    const auto& arena = ahead_arena;
    if (!arena.buffer || info.buffer != arena.handle || info.range == 0 ||
        info.range == VK_WHOLE_SIZE) {
        return false;
    }
    for (const auto& upload : p.uploads) {
        if (upload.info != info_index || upload.size != info.range || upload.ahead == ~u64{0} ||
            (upload.ahead & (arena.capacity - 1)) != info.offset) {
            continue;
        }
        vk::DescriptorBufferInfo again;
        return AheadCommit(upload.ahead, upload.size, again) && again.offset == info.offset;
    }
    return false;
}

bool NativeRenderer::StoreLongSet(u64 hash, u64 check, vk::DescriptorSetLayout layout,
                                  vk::DescriptorSet set, std::span<const u64> handles) {
    // FIX-GTS-503: a sampler dropped between the draw's lookups and here (its note possibly taken
    // before this set existed) would leave the set kept for good, found again by a new sampler
    // given the same handle value. Used for this draw only, as a set whose handle died.
    if (HoldsDroppedSampler(handles)) {
        return false;
    }
    long_sets.entries.Insert(hash, check, u64(VkDescriptorSetLayout(layout)), set);
    if (skip_empty_long_sets_upkeep && long_sets.entries.Size() == LongSetLimit + 1) {
        long_sets_over_limit.store(true, std::memory_order_release);
    }
    // PERF-GTS-378: a list per handle (a multimap walked a handle they all hold at each insert).
    // FIX-SGT-044: the set goes once into each distinct handle's list, and a list is thinned by
    // ids and serials (Native::KeptSetUsers), so a pass always removes more than half of it.
    // The ahead upload arena lives as long as the renderer and is left out.
    long_sets.users.Add(hash, check, handles, u64(VkBuffer(ahead_arena.handle)));
    ++long_sets.made;
    return true;
}

bool NativeRenderer::HoldsDroppedSampler(std::span<const u64> handles) {
    if (samplers_dropped.load(std::memory_order_acquire) == 0) {
        return false; // none ever dropped (the usual case: the table far from its budget)
    }
    std::scoped_lock lock{sampler_mutex};
    for (const auto& [tick, sampler] : retired_samplers) {
        const u64 dropped = u64(VkSampler(sampler->Handle()));
        if (std::ranges::find(handles, dropped) != handles.end()) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::DropLongSets(std::span<const u64> dead_handles) {
    for (const u64 handle : dead_handles) {
        long_sets.dead_ring[long_sets.dead_count++ % long_sets.dead_ring.size()] = handle; // PERF-GTS-398
        // The open list may have bound the set: it is written again only after the GPU ran it.
        const u64 tick = r.scheduler.CurrentTick() + 1;
        const bool had_sets = long_sets.users.Drop(handle, [&](u64 hash, u64 check) {
            vk::DescriptorSet set{};
            u64 layout = 0;
            if (!long_sets.entries.Erase(hash, check, set, layout)) {
                return;
            }
            ++long_sets.dropped;
            // DIAG-SGT-019: by what was destroyed (the sets are empty with the switch off)
            ++stats.miss_diag_drops[stats.miss_diag_views.contains(handle) ? 0
                                    : stats.miss_diag_buffers_seen.contains(handle) ? 1 : 2];
            if (layout == handle) {
                ++long_sets.unused_sets; // its layout goes: no pipeline can use it again
            } else {
                long_sets.retired.push_back({tick, layout, set});
            }
        });
        if (had_sets) long_sets.spare.erase(handle); // sets of a layout that goes
    }
}

void NativeRenderer::FlushLongSets() {
    // The open list may bind these sets: the pools are reset once the GPU ran it.
    const u64 tick = r.scheduler.CurrentTick() + 1;
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        for (const auto pool : long_sets.pools) {
            retiring_pools.emplace_back(tick, pool);
        }
    }
    long_sets.pools.clear();
    long_sets.entries.Clear();
    long_sets.users.Clear();
    long_sets.retired.clear();
    long_sets.spare.clear();
    long_sets.unused_sets = 0;
    ++long_sets.flushes;
}

static int RecorderBinderWanted() {
    // FEAT-SGT-022: PushBindings on a thread of its own, on by default (GT7 at Alsace: 55.0 to
    // 57.2 fps); SHADGT_RECORDER_BINDER=0 off, =2 a drain after every job. Not with parallel
    // recording (its captures and pending updates are the recorder's) nor with the descriptor
    // diagnostics, whose counters the recorder reports.
    static const int wanted = [] {
        const char* env = std::getenv("SHADGT_RECORDER_BINDER");
        const bool asked = env && *env;
        const int mode = !asked ? 1 : env[0] == '1' || env[0] == '2' ? env[0] - '0' : 0;
        if (mode == 0) return 0;
        const char* reuse_diag = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
        if (ParallelRecordingRequested() || DescriptorAllocDiagEnabled() ||
            (reuse_diag && reuse_diag[0] == '1')) {
            if (asked) {
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-022: SHADGT_RECORDER_BINDER is ignored with "
                                           "parallel recording or the descriptor diagnostics");
            }
            return 0;
        }
        return mode;
    }();
    return wanted;
}

NativeRenderer::DrawBindings& NativeRenderer::NextBindings() {
    RecordContext& c = Ctx();
    if (!binder) {
        return c.binding_slots[0];
    }
    const u32 slot = c.binding_next++ % RecordContext::BindingSlots;
    namespace OT = Native::OrderedTiming;
    const u64 from = OT::Enabled() ? OT::Ticks() : 0;
    binder->WaitDoneSeen(c.binding_jobs[slot]);
    if (OT::Enabled()) OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
    {
        // PERF-GT7-423: the binder read the next slot last, on another core. Its lines are asked for now, to be
        // written; as many as this slot had filled the last time, a guess.
        const DrawBindings& had = c.binding_slots[slot];
        DrawBindings& due = c.binding_slots[(slot + 1) % RecordContext::BindingSlots];
        const auto ask = [](auto& list, size_t count) {
            const char* const from_byte = reinterpret_cast<const char*>(list.data());
            const size_t bytes = std::min(list.capacity(), count) * sizeof(*list.data());
            for (size_t at = 0; at < bytes; at += 64) _m_prefetchw(from_byte + at);
        };
        ask(due.writes, std::min<size_t>(had.writes.size(), 24));
        ask(due.write_sets, std::min<size_t>(had.write_sets.size(), 64));
        ask(due.buffers, std::min<size_t>(had.buffers.size() + 2, 24));
        ask(due.images, std::min<size_t>(had.images.size() + 2, 24));
        ask(due.sampled, std::min<size_t>(had.sampled.size(), 24));
        {
            // The heads of the lists (where their contents are) one slot earlier still.
            DrawBindings& after = c.binding_slots[(slot + 2) % RecordContext::BindingSlots];
            _m_prefetchw(&after.writes);
            _m_prefetchw(&after.sampled);
            _m_prefetchw(reinterpret_cast<const char*>(after.buffers.data()) - 1);
        }
        _m_prefetchw(&due.push);
        _m_prefetchw(reinterpret_cast<const char*>(&due.push) + 64);
    }
    return c.binding_slots[slot];
}

NativeRenderer::BindInputs NativeRenderer::TakeBindInputs(Stream& s, const DrawBindings& b) {
    BindInputs inputs;
    inputs.generation = registry->Generation() + unmap_generation.load(std::memory_order_acquire) +
                        buffer_generation +
                        samplers_dropped.load(std::memory_order_acquire); // FIX-GTS-503
    inputs.pipeline_epoch = s.pipelines.InvalidationEpoch();
    inputs.invalidate = std::exchange(s.binding_commands_stale, false);
    inputs.push = b.push;
    return inputs;
}

void NativeRenderer::RunBindJob(void* owner, BindJob& job, CommandRing&) {
    // PERF-SGT-335 (diagnostics builds only): the binder times the binds of the draws the
    // recorder times. Its own flag was never set and stayed on, so every bind read the thread's
    // CPU time and the clock at each of its nine phases while the recorder and the command
    // thread waited for it: GT7's menus ran at 31 frames a second, 56 with the sample followed.
    NATIVE_DIAGNOSTIC(t_timed = job.inputs.timed);
    static_cast<NativeRenderer*>(owner)->PushBindingsWith(*job.pipeline, job.bind_point,
                                                          *job.bindings, *job.bind, job.cmd,
                                                          job.inputs);
}

void NativeRenderer::PushBindings(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                                  DrawBindings& b) {
    LongSetsUpkeep();
    Stream& s = Ctx().stream;
    RecordContext& c = Ctx();
    if (!binder && RecorderBinderWanted() != 0 && s.cmd.Ring()) {
        binder = std::make_unique<Native::RecorderBinder<BindJob>>(this, &RunBindJob);
        binder_mode = RecorderBinderWanted();
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-022: descriptor binds are made on a binder thread{}",
                    binder_mode == 2 ? ", one at a time (SHADGT_RECORDER_BINDER=2)" : "");
    }
    namespace OT = Native::OrderedTiming;
    // FEAT-SGT-022: the binds of a draw whose bindings sit in a slot go to the binder; the
    // command thread replays them where this placeholder is. Others (prepared draws, parallel
    // captures) are made here, after the binder's.
    const bool in_slot = &b >= c.binding_slots.data() &&
                         &b < c.binding_slots.data() + c.binding_slots.size();
    // A prepared draw's bindings live in it, kept until its jobs have run (FreePrepared).
    const bool in_prepared = binding_prepared && &b == &binding_prepared->bindings;
    // The words go along with the job; the next draw puts its own into the stage.
    const u32 flats = std::exchange(b.num_flats, 0);
    for (u32 i = 0; i < flats; ++i) {
        std::swap(b.flats[i].words, b.flats[i].from->flattened_ud_buf);
    }
    if (binder && (in_slot || in_prepared) && !parallel_binding_capture && s.cmd.Ring()) {
        const u64 from = OT::Enabled() ? OT::Ticks() : 0;
        BindJob& job = binder->Next();
        if (OT::Enabled()) OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
        job.pipeline = &pipeline;
        job.bind_point = bind_point;
        job.bindings = &b;
        job.bind = s.bind.get();
        job.cmd = s.cmd.OnRing(&binder->Ring());
        job.inputs = TakeBindInputs(s, b);
        job.inputs.on_binder = true;
        job.inputs.flats = flats;
        NATIVE_DIAGNOSTIC(job.inputs.timed = t_timed); // PERF-SGT-335
        const u64 seq = binder->Push();
        if (in_slot) {
            c.binding_jobs[&b - c.binding_slots.data()] = seq;
        } else {
            binding_prepared->binder_job = seq;
        }
        auto* const owner = binder.get();
        s.cmd.ControlHeld([owner, seq](Scheduler& scheduler) {
            owner->WaitDone(seq);
            scheduler.ReplayFrom(owner->Ring(), owner->Ring().Replayed(), owner->End(seq));
            owner->Replayed(seq);
        });
        OT::NoteBinder(OT::BinderJobs);
        if (binder_mode == 2) DrainBinder();
        return;
    }
    if (binder) {
        DrainBinder();
        OT::NoteBinder(OT::BinderInline);
    }
    BindInputs inputs = TakeBindInputs(s, b);
    inputs.flats = flats;
    PushBindingsWith(pipeline, bind_point, b, *s.bind, s.cmd, inputs);
}

void NativeRenderer::ReclaimBindPart(BindPart& part, u64 tick) {
    if (!part.pools.empty()) {
        std::scoped_lock chunk_lock{chunk_mutex};
        for (const auto pool : part.pools) {
            retiring_pools.emplace_back(tick, pool);
        }
    }
    part.pools.clear();
    part.descriptor_reserve.Clear(); // never-written spares retire with their pools
    part.descriptor_sets.Clear();
    part.binding_commands.Invalidate(); // a new list has nothing bound
    ++part.serial;
}

void NativeRenderer::LeaveBindPart(Stream& s, u64 tick) {
    while (!left_bind_parts.empty() && binder->Done(left_bind_parts.front().seq)) {
        auto& left = left_bind_parts.front();
        ReclaimBindPart(*left.part, left.tick);
        spare_bind_parts.push_back(std::move(left.part));
        left_bind_parts.pop_front();
    }
    if (!binder || binder->Done(binder->Made())) {
        ReclaimBindPart(*s.bind, tick);
        return;
    }
    left_bind_parts.push_back({std::move(s.bind), binder->Made(), tick});
    if (spare_bind_parts.empty()) {
        s.bind = std::make_unique<BindPart>();
    } else {
        s.bind = std::move(spare_bind_parts.back());
        spare_bind_parts.pop_back();
    }
}

void NativeRenderer::PushBindingsWith(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                                      DrawBindings& b, BindPart& s, const CmdBuf& cmdbuf,
                                      const BindInputs& inputs) {
    for (u32 i = 0; i < inputs.flats; ++i) {
        std::memcpy(b.flats[i].to, b.flats[i].words.data(), b.flats[i].size);
    }
    // PERF-GTS-375 (SHADGT_LONG_LIVED_SETS=1, with SHADGT_DYNAMIC_BUFFER_OFFSETS=1): sets with
    // dynamic offsets are kept across lists. A list has about 40 draws, so its own cache reused
    // 18% of them; 93% match a set of the last 10 s (DIAG-GTS-373).
    static const bool long_sets_on = LongLivedSetsOn();
    // PERF-GTS-398: with parallel recording the table is the pass workers' too.
    static const bool long_sets_shared = ParallelRecordingRequested();
    // FEAT-SGT-022: and the binder's (locked as it is shared, without changing what is kept).
    const bool long_sets_locked = long_sets_shared || binder != nullptr;
    auto* pending_owner = inputs.on_binder ? nullptr : FindParallelRuntime(this);
    if(!parallel_binding_capture && pending_owner)
        pending_owner->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::Serial);
    Native::SlowCallTrace<9> trace{t_timed, "descriptor-bindings",
        {"push-constants", "groups-keys", "push-descriptor", "hash-lookup", "allocate",
         "copy-writes", "update-descriptors", "store-key", "bind-set"}};
    if (bind_point == vk::PipelineBindPoint::eGraphics && !inputs.on_binder) {
        trace.AccumulateInto(stats.bind_phase_ns, stats.bind_phase_calls); // DIAG-GTS-372
    }
    static const bool reuse_enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_REUSE");
        return !(env && env[0] == '0');
    }();
    const bool reuse = reuse_enabled && !parallel_binding_capture;
    if (inputs.invalidate) {
        s.binding_commands.Invalidate(); // FIX-GTS-420, in the order the binds were asked for
    }
    if (reuse) {
        s.binding_commands.Prepare(pipeline.GetLayout(), u32(bind_point), inputs.generation,
                                   inputs.pipeline_epoch);
    }
    const auto stage_flags =
        pipeline.IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    if (!parallel_binding_capture && (!reuse || !s.binding_commands.SamePush(inputs.push))) {
        cmdbuf.pushConstants(pipeline.GetLayout(), stage_flags, 0u, sizeof(inputs.push),
                             &inputs.push);
        if (reuse) s.binding_commands.NotePush(inputs.push);
    }
    if (b.writes.empty()) {
        return;
    }
    // SHD-002: each stage's writes go to its own set; one set may be pushed.
    trace.Next(1);
    if (!b.groups_ready) b.PrepareWriteGroups();
    const auto& by_set = b.grouped_writes;
    // GFX-GT7-452: the sharp view's glass gets another picture than the one bound here.
    if (!pipeline.IsCompute() && !parallel_binding_capture) {
        if (const auto& glass = static_cast<const GraphicsPipeline&>(pipeline).Glass(); glass.layout) {
            for (const auto& write : by_set[glass.set]) {
                if (write.dstBinding != glass.binding || !write.pImageInfo) continue;
                cmdbuf.Invoke([view = static_cast<VkImageView>(write.pImageInfo->imageView),
                               layout = static_cast<VkImageLayout>(write.pImageInfo->imageLayout)](vk::CommandBuffer) {
                    RytyVr::GlassNext(view, layout);
                });
            }
        }
    }
    const bool built_here = b.key_layout != pipeline.GetLayout();
    if (built_here) b.PrepareDescriptorKeys(pipeline);
    const vk::Device vk_device = r.instance.GetDevice();
    static thread_local boost::container::small_vector<vk::WriteDescriptorSet, 64> updates;
    updates.clear();
    std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets> sets{};
    // PERF-GTS-374: a dynamic set's offsets (by binding), the infos its new set is written
    // with (offset 0) and its key without the offsets.
    static thread_local std::array<boost::container::static_vector<u32, 96>,
                                   Shader::Backend::MaxDescriptorSets> dynamic_offsets;
    static thread_local std::vector<vk::DescriptorBufferInfo> dynamic_infos;
    static thread_local std::vector<u64> dynamic_key;
    for (auto& offsets : dynamic_offsets) {
        if (!offsets.empty()) offsets.clear();
    }
    dynamic_infos.clear();
    dynamic_infos.reserve(512);
    const auto dynamic_offset_fits = [](const vk::DescriptorBufferInfo& info) {
        return info.buffer && info.range != VK_WHOLE_SIZE && info.offset <= 0xFFFFFFFFull;
    };
    PendingDescriptorUpdates* pending=parallel_binding_capture && pending_owner ? &pending_owner->descriptor_updates : nullptr;
    bool deferred=false;u64 staged_before=0;
    if(pending) {
        const auto check=[&] {
            const auto buffers=std::span<const vk::DescriptorBufferInfo>{b.buffers.data(),b.buffers.size()};
            const auto images=std::span<const vk::DescriptorImageInfo>{b.images.data(),b.images.size()};
            if(parallel_binding_capture->counts_proven)
                return pending->CheckCounts(parallel_binding_capture->ordinary_writes,parallel_binding_capture->ordinary_buffers,parallel_binding_capture->ordinary_images);
            return parallel_binding_capture->write_structure_proven
                ? pending->Check<true>(by_set,pipeline.PushSet(),buffers,images)
                : pending->Check(by_set,pipeline.PushSet(),buffers,images);
        };
        auto admission=check();
        if(admission==PendingDescriptorUpdates::Admission::Capacity) {
            NATIVE_DIAGNOSTIC(++pending->overflow_draws);
            pending->Flush(vk_device,PendingDescriptorUpdates::Capacity);
            admission=check(); // revalidate all rows; capacity may have stopped the first scan
        }
        deferred=admission==PendingDescriptorUpdates::Admission::Yes;
        if(!deferred) {
            const bool overflow=admission==PendingDescriptorUpdates::Admission::Capacity;
            if(!overflow)NATIVE_DIAGNOSTIC(++pending->unsupported_draws);
            pending->Flush(vk_device,overflow?PendingDescriptorUpdates::Capacity:PendingDescriptorUpdates::Unsupported);
        }
        staged_before=pending->staged_rows;
    }
    const bool alloc_diag = DescriptorAllocDiagEnabled();
    const unsigned alloc_kind = pipeline.IsCompute() ? 1 : 0;
    u32 alloc_misses = 0;
    if (alloc_diag && descriptor_alloc_owner != this) { descriptor_alloc_metrics = {}; std::fill_n(descriptor_bind_sets, 2, 0); std::fill_n(descriptor_bind_runs, 2, 0); std::fill_n(descriptor_bind_multi, 2, 0); descriptor_alloc_owner = this; }
    try { for (u32 index = 0; index < by_set.size(); ++index) {
        auto& writes = by_set[index];
        if (writes.empty()) {
            continue;
        }
        if (index == pipeline.PushSet()) {
            continue; // recorded in the original set order after host updates
        }
        const vk::DescriptorSetLayout layout = pipeline.SetLayout(index);
        trace.Next(3, index, writes.size());
        // Cache values, never pointers into per-draw binding storage. Rebind even
        // on a hit so pipeline-layout switches and intervening passes remain safe.
        auto& prepared_key = b.descriptor_keys[index];
        // Preparation hashed the complete key. Commit changes only buffer slots;
        // recompute the same XXH3 hash only when those values actually changed.
        const bool key_changed = (!built_here || parallel_binding_capture || !SkipRedundantDescriptorWork()) &&
                                 prepared_key.RefreshBuffers<false>();
        const auto& key = prepared_key.words;
        const bool cacheable = prepared_key.cacheable;
        std::span<const u64> descriptor_key{key.data(), key.size()};
        const u32 dynamic_buffers = pipeline.DynamicBuffers(index);
        u64 key_check = 0; // PERF-GTS-376: the other half of a dynamic set's 128-bit hash
        if (dynamic_buffers != 0) {
            // hashed below, without the offsets
        } else if (cacheable && (key_changed || (SkipRedundantDescriptorWork() && prepared_key.hash == 0))) {
            prepared_key.hash = Native::Parallel::AdaptiveXXH3(key.data(), key.size() * sizeof(u64));
            NATIVE_DIAGNOSTIC(++descriptor_hash_refreshed);
        } else if (cacheable) {
            NATIVE_DIAGNOSTIC(++descriptor_hash_reused);
        }
        u64 key_hash = cacheable ? prepared_key.hash : 0;
        // PERF-SGT-020 (SHADGT_DYNAMIC_RANGE_BUCKETS=0: as before): a kept set's key held each
        // buffer's exact range, and GT7's draws bind constant blocks of many sizes (about
        // 11,000 different ranges in a race). With 13,600 views and 144 buffers that made
        // 4 million different keys: 30% of a race's sets were new ones, made and written at
        // 19,000 a second, and the table was emptied every 20 s at its 200,000 limit
        // (DIAG-SGT-019). The range is rounded up to a power of two when the buffer still
        // holds it from this draw's offset, in the key and in the written set.
        static const bool range_buckets_on = [] {
            const char* env = std::getenv("SHADGT_DYNAMIC_RANGE_BUCKETS");
            return !(env && env[0] == '0');
        }();
        const bool bucket_ranges = range_buckets_on && long_sets_on && !long_sets_shared &&
                                   !pending && cacheable && dynamic_buffers != 0;
        if (dynamic_buffers != 0) {
            // PERF-GTS-374: the offsets go to the bind; the set is looked up without them.
            auto& offsets = dynamic_offsets[index];
            offsets.assign(dynamic_buffers, 0u);
            if (cacheable) dynamic_key.assign(key.begin(), key.end());
            size_t patch = 0;
            // PERF-GTS-391: a cacheable key lists every buffer info of the set in order, with
            // its binding, and RefreshBuffers has just made its words equal to the infos: the
            // offsets are taken from the key, without going over the writes and their infos
            // again (that loop was 1.6% of the recorder's CPU time in a race at Tokyo, at
            // 110,000 sets a second). The offsets and the key are the same as from the loop.
            if (cacheable) {
                for (const auto& entry : prepared_key.buffers) {
                    const u64 buffer = key[entry.word];
                    const u64 offset = key[entry.word + 1];
                    const u64 range = key[entry.word + 2];
                    if (entry.slot >= dynamic_buffers || buffer == 0 || range == VK_WHOLE_SIZE ||
                        offset > 0xFFFFFFFFull) {
                        continue;
                    }
                    offsets[entry.slot] = static_cast<u32>(offset);
                    dynamic_key[entry.word + 1] = 0;
                    if (bucket_ranges) {
                        dynamic_key[entry.word + 2] = BucketRange(
                            vk::Buffer{reinterpret_cast<VkBuffer>(buffer)},
                            offset, range);
                    }
                }
            } else
            for (const auto& write : writes) {
                if (!write.pBufferInfo) continue;
                for (u32 n = 0; n < write.descriptorCount; ++n, ++patch) {
                    const auto& info = write.pBufferInfo[n];
                    const u32 slot = write.dstBinding + n;
                    if (slot >= dynamic_buffers || !dynamic_offset_fits(info)) continue;
                    offsets[slot] = static_cast<u32>(info.offset);
                    if (cacheable && patch < prepared_key.buffers.size()) {
                        dynamic_key[prepared_key.buffers[patch].word + 1] = 0;
                    }
                }
            }
            if (cacheable) {
                descriptor_key = std::span<const u64>{dynamic_key.data(), dynamic_key.size()};
                const XXH128_hash_t wide =
                    XXH3_128bits(dynamic_key.data(), dynamic_key.size() * sizeof(u64));
                key_hash = wide.low64;
                key_check = wide.high64;
            }
        }
        // DIAG-GTS-373 (SHADGT_DIAG_DESCRIPTOR_REUSE=1): what dynamic buffer offsets would buy.
        // Counts only; nothing recorded changes.
        static const bool reuse_diag = [] {
            const char* env = std::getenv("SHADGT_DIAG_DESCRIPTOR_REUSE");
            return env && env[0] == '1';
        }();
        if (reuse_diag && cacheable && bind_point == vk::PipelineBindPoint::eGraphics) {
            static thread_local std::vector<u64> without_offsets;
            without_offsets.assign(key.begin(), key.end());
            for (const auto& patch : prepared_key.buffers) {
                without_offsets[patch.word + 1] = 0;
            }
            const u64 loose = Native::Parallel::AdaptiveXXH3(
                without_offsets.data(), without_offsets.size() * sizeof(u64));
            if (stats.reuse_diag_serial != s.serial) {
                stats.reuse_diag_serial = s.serial;
                stats.reuse_diag_in_list.clear();
            }
            if (stats.reuse_diag_frame_number != frame) {
                stats.reuse_diag_frame_number = frame;
                stats.reuse_diag_in_frame.clear();
            }
            ++stats.reuse_diag_sets;
            stats.reuse_diag_list += !stats.reuse_diag_in_list.insert(loose).second;
            stats.reuse_diag_frame += !stats.reuse_diag_in_frame.insert(loose).second;
            stats.reuse_diag_window += !stats.reuse_diag_in_window.insert(loose).second;
            stats.reuse_diag_exact += bool(s.descriptor_sets.Find(key_hash, descriptor_key));
        }
        // DIAG-SGT-019 (same switch): how each graphics set's lookup goes, and for a kept set
        // that is not found: whether the same key was made before, whether it names a view,
        // buffer or range never seen in a key, and which kinds of key words differ from the
        // nearest recent new key of the same layout. Counts only.
        if (reuse_diag && bind_point == vk::PipelineBindPoint::eGraphics && !long_sets_shared) {
            if (!cacheable) {
                ++stats.miss_diag_counts[0];
            } else if (dynamic_buffers == 0 || !long_sets_on) {
                ++stats.miss_diag_counts[1];
            } else if (long_sets.entries.Find(key_hash, key_check)) {
                ++stats.miss_diag_counts[2];
            } else {
                ++stats.miss_diag_counts[3];
                stats.miss_diag_remade += !stats.miss_diag_keys.insert(key_hash).second;
                static thread_local std::vector<u8> kinds;
                kinds.assign(descriptor_key.size(), u8{3});
                {
                    size_t next = 1;
                    for (const auto& write : writes) {
                        next += 4;
                        for (u32 n = 0; n < write.descriptorCount && next + 2 < kinds.size();
                             ++n, next += 3) {
                            const u8 first = write.pBufferInfo ? 0 : 4;
                            kinds[next] = first;
                            kinds[next + 1] = first + 1;
                            kinds[next + 2] = first + 2;
                        }
                    }
                }
                bool new_view = false, new_buffer = false, new_range = false;
                for (size_t w = 0; w < kinds.size(); ++w) {
                    const u64 value = descriptor_key[w];
                    if (kinds[w] == 5 && value) {
                        new_view |= stats.miss_diag_views.insert(value).second;
                    } else if (kinds[w] == 0 && value) {
                        new_buffer |= stats.miss_diag_buffers_seen.insert(value).second;
                    } else if (kinds[w] == 2) {
                        new_range |= stats.miss_diag_ranges.insert(value).second;
                    }
                }
                stats.miss_diag_new_view_sets += new_view;
                stats.miss_diag_new_buffer_sets += new_buffer;
                stats.miss_diag_new_range_sets += new_range;
                auto& recent = stats.miss_diag_recent[u64(VkDescriptorSetLayout(layout))];
                size_t best = ~size_t{0};
                const std::vector<u64>* nearest = nullptr;
                u32 best_kinds = 0;
                for (const auto& old : recent.keys) {
                    if (old.size() != descriptor_key.size()) continue;
                    size_t differ = 0;
                    u32 mask = 0;
                    for (size_t w = 0; w < old.size(); ++w) {
                        if (old[w] == descriptor_key[w]) continue;
                        ++differ;
                        mask |= 1u << kinds[w];
                    }
                    if (differ < best) {
                        best = differ;
                        best_kinds = mask;
                        nearest = &old;
                    }
                }
                if (!nearest) {
                    ++stats.miss_diag_first;
                } else {
                    ++stats.miss_diag_by_kinds[best_kinds];
                    stats.miss_diag_words += best;
                    {
                        std::scoped_lock names_lock{views_mutex};
                        for (size_t w = 0; w < kinds.size(); ++w) {
                            if (kinds[w] != 5 || (*nearest)[w] == descriptor_key[w]) continue;
                            const auto name = stats.miss_diag_view_names.find(descriptor_key[w]);
                            ++stats.miss_diag_view_misses[name == stats.miss_diag_view_names.end()
                                                              ? std::string{"unnamed"}
                                                              : name->second];
                        }
                    }
                    if ((best_kinds & 4) && stats.miss_diag_sampled < 12 &&
                        (stats.miss_diag_counts[3] & 0x3ff) == 1) {
                        ++stats.miss_diag_sampled;
                        for (size_t w = 2; w < kinds.size(); ++w) {
                            if (kinds[w] != 2 || (*nearest)[w] == descriptor_key[w]) continue;
                            stats.miss_diag_samples += fmt::format(
                                " [{} words, word {}: range {:#x} was {:#x}, offset {:#x}, "
                                "buffer {:#x} was {:#x}]",
                                kinds.size(), w, descriptor_key[w], (*nearest)[w], key[w - 1],
                                descriptor_key[w - 2], (*nearest)[w - 2]);
                        }
                    }
                }
                if (recent.keys.size() < 64) {
                    recent.keys.emplace_back(descriptor_key.begin(), descriptor_key.end());
                } else {
                    recent.keys[recent.next++ % 64].assign(descriptor_key.begin(),
                                                           descriptor_key.end());
                }
            }
        }
        // PERF-GTS-396: for a draw captured for a parallel pass too. They were left out, so
        // every draw a worker recorded had its sets made and written anew by the recorder (25
        // descriptor rows a draw, 55,000 to 93,000 sets reused in 10 s at Tokyo where the
        // serial recorder reuses a million): 11.5 us a draw for 5.6. The worker binds a kept
        // set with its offsets as the recorder does (FIX-GTS-394); a new one's rows are
        // staged and written before the pass is handed over, and before any serial draw.
        bool long_lived = long_sets_on && dynamic_buffers != 0 && cacheable;
        // PERF-GTS-398: held from the lookup until the new set is in the table.
        std::unique_lock<std::mutex> long_lock{long_sets_mutex, std::defer_lock};
        if (long_lived) {
            if (long_sets_locked) long_lock.lock();
            if (const auto kept = long_sets.entries.Find(key_hash, key_check)) {
                sets[index] = kept;
                ++long_sets.hits;
                NATIVE_DIAGNOSTIC(++stats.descriptor_reuses);
                continue;
            }
        }
        if (cacheable && !long_lived) {
            if (const auto reused = s.descriptor_sets.Find(key_hash, descriptor_key)) {
                sets[index] = reused;
                NATIVE_DIAGNOSTIC(++stats.descriptor_reuses);
                if (alloc_diag) ++descriptor_alloc_metrics.cache_hits[alloc_kind];
                continue;
            }
        }
        trace.Next(4);
        const u64 layout_key = u64(VkDescriptorSetLayout(layout));
        vk::DescriptorSet set{};
        if(parallel_binding_capture && parallel_binding_capture->ahead && !long_lived) {
            auto* ahead=parallel_binding_capture->ahead;
            if(ahead->pipeline_layout==pipeline.GetLayout() && ahead->layouts[index]==layout && ahead->sets[index]) {
                set=ahead->sets[index];++ahead->used_sets;ahead->context->used_sets.fetch_add(1,std::memory_order_relaxed);parallel_binding_capture->ahead_used=true;
            }
        }
        const bool ahead_hit=bool(set);
        if (long_lived) {
            set = MakeLongSet(layout);
            if (!set) long_lived = false; // as before, from the list's pools
        }
        if(!set)set=s.descriptor_reserve.Take(layout_key);
        const bool reserve_hit=bool(set) && !ahead_hit;
        if(reserve_hit)NATIVE_DIAGNOSTIC(++stats.descriptor_reserve_hits);
        if (alloc_diag) { if (reserve_hit) ++descriptor_alloc_metrics.reserve_hits[alloc_kind]; else if(!set) ++alloc_misses; }
        if(!set) {
        std::array<vk::DescriptorSetLayout, 32> layouts;
        layouts.fill(layout);
        std::array<vk::DescriptorSet, 32> allocated{};
        u32 allocate_count = u32(s.descriptor_reserve.BatchSize(layout_key));
        for (u32 attempt = 0; attempt < 3 && !set; ++attempt) {
            if (s.pools.empty() || attempt == 2) {
                if (alloc_diag) { if (s.pools.empty()) ++descriptor_alloc_metrics.pool_initial; else ++descriptor_alloc_metrics.pool_rotate; }
                s.pools.push_back(TakeDescriptorPool());
            }
            // A block may not fit: try one in the same pool, then one in a new pool.
            if (attempt != 0) allocate_count = 1;
            const vk::DescriptorSetAllocateInfo alloc{
                .descriptorPool = s.pools.back(),
                .descriptorSetCount = allocate_count,
                .pSetLayouts = layouts.data(),
            };
            NATIVE_DIAGNOSTIC(++stats.descriptor_allocate_calls);
#if !defined(NDEBUG)
            const bool sampled = alloc_diag && descriptor_alloc_metrics.NextSample();
            u64 cpu_before=0, cpu_after=0;
            const bool cpu_started = sampled && DescriptorThreadCpu100ns(cpu_before);
            const auto wall_start = sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
#endif
            const auto allocation_result = vk_device.allocateDescriptorSets(&alloc, allocated.data());
#if !defined(NDEBUG)
            if (alloc_diag) {
                u64 wall_ns=0; bool cpu_valid=false;
                if (sampled) {
                    wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-wall_start).count();
                    cpu_valid=cpu_started && DescriptorThreadCpu100ns(cpu_after) && cpu_after >= cpu_before;
                }
                const auto result = allocation_result == vk::Result::eSuccess ? Native::DescriptorResult::Success :
                    (allocation_result == vk::Result::eErrorOutOfPoolMemory || allocation_result == vk::Result::eErrorFragmentedPool)
                        ? Native::DescriptorResult::Capacity : Native::DescriptorResult::Other;
                descriptor_alloc_metrics.Attempt(allocate_count > 1, attempt, result, sampled, wall_ns, cpu_valid, cpu_valid ? cpu_after-cpu_before : 0);
            }
#endif
            if (allocation_result == vk::Result::eSuccess) {
                set = allocated[0];
                NATIVE_DIAGNOSTIC(stats.descriptor_allocations += allocate_count);
                if (allocate_count > 1) s.descriptor_reserve.Store(layout_key,
                    std::span<const vk::DescriptorSet>{allocated.data() + 1, allocate_count - 1});
            }
        }
        }
        if (!set) {
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_ERROR(Render_Vulkan, "NAT-100: no descriptor set for a draw");
            }
            continue;
        }
        // A miss needs mutable destinations. Hits and push sets borrow the original
        // writes directly; never leave a destination handle in per-draw storage.
        trace.Next(5);
        // PERF-GTS-398: a set a worker may find in the table is written before it is put
        // there, not staged or batched (a worker would bind it unwritten).
        const bool write_now = long_lived && long_sets_shared;
        if(deferred && !write_now) {
            pending->Stage(writes,set);
            // FIX-GTS-394: the staged rows too are written as dynamic buffers at offset 0 (as
            // the rows below are). They were staged as plain storage buffers at their offsets,
            // into a set whose layout has dynamic ones (SHADGT_DYNAMIC_BUFFER_OFFSETS=1).
            if(dynamic_buffers!=0)for(size_t u=pending->nw-writes.size();u<pending->nw;++u) {
                auto& row=pending->writes[u];
                if(!row.pBufferInfo || row.descriptorType!=vk::DescriptorType::eStorageBuffer)continue;
                row.descriptorType=vk::DescriptorType::eStorageBufferDynamic;
                auto* const infos=pending->buffers.data()+(row.pBufferInfo-pending->buffers.data()); // Stage's copies
                for(u32 n=0;n<row.descriptorCount;++n)
                    if(row.dstBinding+n<dynamic_buffers && dynamic_offset_fits(infos[n]))infos[n].offset=0;
            }
        }
        else Native::AppendDescriptorUpdates(writes,set,updates);
        if (dynamic_buffers != 0 && (!deferred || write_now)) {
            // PERF-GTS-374: written as dynamic buffers at offset 0 (the bind gives the offset).
            for (size_t u = updates.size() - writes.size(); u < updates.size(); ++u) {
                auto& update = updates[u];
                if (!update.pBufferInfo ||
                    update.descriptorType != vk::DescriptorType::eStorageBuffer) {
                    continue;
                }
                update.descriptorType = vk::DescriptorType::eStorageBufferDynamic;
                const size_t first = dynamic_infos.size();
                ASSERT_MSG(first + update.descriptorCount <= dynamic_infos.capacity(),
                           "PERF-GTS-374: more buffer writes than reserved");
                for (u32 n = 0; n < update.descriptorCount; ++n) {
                    auto info = update.pBufferInfo[n];
                    if (update.dstBinding + n < dynamic_buffers && dynamic_offset_fits(info)) {
                        if (bucket_ranges) { // PERF-SGT-020: as in the key
                            info.range = BucketRange(info.buffer, info.offset, info.range);
                        }
                        info.offset = 0;
                    }
                    dynamic_infos.push_back(info);
                }
                update.pBufferInfo = dynamic_infos.data() + first;
            }
        }
        if (write_now) {
            const size_t rows = writes.size();
            vk_device.updateDescriptorSets(
                vk::ArrayProxy<const vk::WriteDescriptorSet>{static_cast<u32>(rows),
                                                             updates.data() + (updates.size() - rows)}, {});
            updates.resize(updates.size() - rows);
        }
        trace.Next(7);
        if (long_lived) {
            static thread_local std::vector<u64> handles;
            handles.clear();
            handles.push_back(u64(VkDescriptorSetLayout(layout)));
            for (const auto& write : writes) {
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    if (write.pBufferInfo) {
                        handles.push_back(u64(VkBuffer(write.pBufferInfo[n].buffer)));
                    } else if (write.pImageInfo) {
                        handles.push_back(u64(VkImageView(write.pImageInfo[n].imageView)));
                        handles.push_back(u64(VkSampler(write.pImageInfo[n].sampler)));
                    }
                }
            }
            if (!StoreLongSet(key_hash, key_check, layout, set, handles)) {
                // FIX-GTS-503: written again once the GPU ran this list.
                long_sets.retired.push_back({r.scheduler.CurrentTick() + 1, layout_key, set});
            }
        } else if (cacheable) s.descriptor_sets.Store(key_hash, descriptor_key, set);
        sets[index] = set;
    }} catch(...) {
        // A partially built immediate draw may already have published earlier sets.
        // Keep its borrowed payload alive until all such writes have been applied.
        if(pending) {
            pending->Flush(vk_device,PendingDescriptorUpdates::Exception);
            if(!updates.empty()) {vk_device.updateDescriptorSets(updates,{});NATIVE_DIAGNOSTIC(++pending->actual_calls);}
        }
        throw;
    }
    if (alloc_diag) descriptor_alloc_metrics.Draw(alloc_kind, alloc_misses);
    if(parallel_binding_capture) {
        if(deferred && pending->staged_rows!=staged_before)NATIVE_DIAGNOSTIC(++pending->logical_draws);
        if(!updates.empty()) {trace.Next(6);vk_device.updateDescriptorSets(updates,{});
            if(pending){NATIVE_DIAGNOSTIC(++pending->actual_calls);NATIVE_DIAGNOSTIC(++pending->logical_draws);NATIVE_DIAGNOSTIC(++pending->immediate_draws);}}
        // FIX-GTS-394: the offsets the worker binds each dynamic set with. A draw with more
        // of them than a packet holds loses that set, and is recorded by the recorder.
        auto& capture=*parallel_binding_capture;
        capture.dynamic_counts={};capture.dynamic_offsets.clear();
        for(u32 index=0;index<sets.size();++index) {
            const auto& offsets=dynamic_offsets[index];
            if(!sets[index] || offsets.empty())continue;
            if(offsets.size()>capture.dynamic_offsets.capacity()-capture.dynamic_offsets.size()) {
                sets[index]=vk::DescriptorSet{};continue;
            }
            capture.dynamic_counts[index]=static_cast<u8>(offsets.size());
            capture.dynamic_offsets.insert(capture.dynamic_offsets.end(),offsets.begin(),offsets.end());
        }
        capture.sets=sets;
        return;
    }
    std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets> bind_run{};
    u32 bind_first = 0, bind_count = 0;
    const auto flush_bind_run = [&] {
        if (!bind_count) return;
        trace.Next(8);
        cmdbuf.bindDescriptorSets(bind_point, pipeline.GetLayout(), bind_first,
                                  vk::ArrayProxy<const vk::DescriptorSet>{bind_count, bind_run.data()}, {});
        if (alloc_diag) { descriptor_bind_sets[alloc_kind] += bind_count; ++descriptor_bind_runs[alloc_kind]; if (bind_count > 1) ++descriptor_bind_multi[alloc_kind]; }
        if (reuse) {
            for (u32 i = 0; i < bind_count; ++i)
                s.binding_commands.NoteSet(bind_first + i, bind_run[i]);
        }
        bind_count = 0;
    };
    // PERF-GTS-371 (SHADGT_ASYNC_DESCRIPTOR_UPDATES=1): a race draw allocates and writes about two
    // new descriptor sets (1,040,164 sets for 514,080 draws in 10 s, 3% reused), each write a
    // driver call on the recorder. The sets are new, so nothing binds them before the binds
    // recorded below: the writes go into the command ring ahead of those binds and are made by
    // the command thread (5 to 7% busy) when it replays them.
    static const bool async_updates = [] {
        const char* env = std::getenv("SHADGT_ASYNC_DESCRIPTOR_UPDATES");
        return env && env[0] == '1';
    }();
    Native::CommitDescriptorBatch(updates,sets,pipeline.PushSet(),by_set,
        [&](const auto& all) {
            trace.Next(6);
            const vk::ArrayProxy<const vk::WriteDescriptorSet> proxy{u32(all.size()), all.data()};
            if (async_updates && cmdbuf.updateDescriptorSets(vk_device, proxy)) {
                NATIVE_DIAGNOSTIC(++stats.descriptor_async_updates);
                return;
            }
            vk_device.updateDescriptorSets(all,{});
        },
        [&](u32 index,const auto& writes) {
            static thread_local std::vector<u64> signature;
            signature.clear();
            bool cacheable = reuse;
            if (reuse) for (const auto& write : writes) {
                if (write.pNext || write.pTexelBufferView ||
                    (bool(write.pBufferInfo) == bool(write.pImageInfo))) {
                    cacheable = false;
                    break;
                }
                signature.push_back(write.dstBinding);
                signature.push_back(write.dstArrayElement);
                signature.push_back(u64(write.descriptorType));
                signature.push_back(write.descriptorCount);
                for (u32 n = 0; n < write.descriptorCount; ++n) {
                    if (write.pBufferInfo) {
                        const auto& info = write.pBufferInfo[n];
                        signature.push_back(u64(VkBuffer(info.buffer)));
                        signature.push_back(info.offset);
                        signature.push_back(info.range);
                    } else {
                        const auto& info = write.pImageInfo[n];
                        signature.push_back(u64(VkSampler(info.sampler)));
                        signature.push_back(u64(VkImageView(info.imageView)));
                        signature.push_back(u64(info.imageLayout));
                    }
                }
            }
            if (cacheable && s.binding_commands.SamePushed(index, signature)) return;
            flush_bind_run();
            trace.Next(2);cmdbuf.pushDescriptorSetKHR(bind_point,pipeline.GetLayout(),index,writes);
            if (cacheable) s.binding_commands.NotePushed(index, signature);
            else if (reuse) s.binding_commands.ForgetSet(index);
        },
        [&](u32 index,vk::DescriptorSet set) {
            if (const auto& offsets = dynamic_offsets[index]; !offsets.empty()) {
                // PERF-GTS-374: the same set with other offsets is another binding.
                flush_bind_run();
                trace.Next(8);
                cmdbuf.bindDescriptorSets(bind_point, pipeline.GetLayout(), index, set,
                    vk::ArrayProxy<const u32>{static_cast<u32>(offsets.size()), offsets.data()});
                if (reuse) s.binding_commands.ForgetSet(index);
                return;
            }
            if (reuse && s.binding_commands.SameSet(index, set)) return;
            if (bind_count && index != bind_first + bind_count) flush_bind_run();
            if (!bind_count) bind_first = index;
            bind_run[bind_count++] = set;
        });
    flush_bind_run();
}

} // namespace Vulkan
