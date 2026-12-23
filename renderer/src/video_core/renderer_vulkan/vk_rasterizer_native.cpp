#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {
void RytyWatchWrites(std::uint64_t address, std::uint32_t ms, std::string label); // DIAG-067

namespace {
std::shared_ptr<AheadContext> BeginAheadShutdown(const NativeRenderer* renderer) {
    if(!AheadRequested())return {};std::scoped_lock lock{ahead_context_mutex};const auto it=ahead_contexts.find(renderer);
    if(it==ahead_contexts.end())return {};auto c=it->second;c->closing.store(true,std::memory_order_release);SetAheadMode(*c,false);c->pools.BeginClose();ahead_contexts.erase(it);return c;
}
}

// FEAT-SGT-022: out of line, where SnapshotUploadMemo is complete.
NativeRenderer::RecordContext::RecordContext() = default;
NativeRenderer::RecordContext::~RecordContext() = default;

void NativeRenderer::DrawBindings::PrepareDescriptorKeys(const Pipeline& pipeline) {
    if (!groups_ready) PrepareWriteGroups();
    for (u32 set = 0; set < grouped_writes.size(); ++set) {
        if (grouped_writes[set].empty() || set == pipeline.PushSet()) continue;
        descriptor_keys[set].Build<false>(pipeline.SetLayout(set), grouped_writes[set]);
        auto& key = descriptor_keys[set];
        if (key.cacheable && (!SkipRedundantDescriptorWork() || pipeline.DynamicBuffers(set) == 0)) {
            key.hash = Native::Parallel::AdaptiveXXH3(key.words.data(), key.words.size() * sizeof(u64));
        }
    }
    key_layout = pipeline.GetLayout();
}

void NativeRenderer::DrawBindings::AppendStorageWrite(u32 slot, bool in_place) {
    if (in_place) {
        auto& write = writes.emplace_back();
        write.dstBinding = slot;
        write.descriptorCount = 1;
        write.descriptorType = vk::DescriptorType::eStorageBuffer;
        write.pBufferInfo = &buffers.back();
        return;
    }
    writes.push_back(vk::WriteDescriptorSet{
        .dstSet = VK_NULL_HANDLE,
        .dstBinding = slot,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffers.back(),
    });
}

void NativeRenderer::DrawBindings::PrepareWriteGroups() {
    grouped_writes = GroupDescriptorWrites<vk::WriteDescriptorSet>(
        std::span<const vk::WriteDescriptorSet>{writes.data(), writes.size()},
        std::span<const u8>{write_sets.data(), write_sets.size()}, grouped_storage);
    groups_ready = true;
}

namespace {
// OPT-013..015 on (SHADGT_NATIVE_REUSE=0 off; DIAG-GT7-003 switches it while the game runs).
std::atomic<bool> g_reuse_on{[] {
    const char* env = std::getenv("SHADGT_NATIVE_REUSE");
    return !(env && env[0] == '0');
}()};
// PERF-GT7-013..016 (SHADGT_NATIVE_NEXT=1).
std::atomic<bool> g_next_on{[] {
    const char* env = std::getenv("SHADGT_NATIVE_NEXT");
    return env && env[0] == '1';
}()};
// PERF-GT7-018 (on; SHADGT_NATIVE_RING=0 off; DIAG-GT7-003 switches it while the game runs).
std::atomic<bool> g_ring_on{[] {
    const char* env = std::getenv("SHADGT_NATIVE_RING");
    return !(env && env[0] == '0');
}()};

} // namespace

bool NativeRenderer::NextOn() {
    return g_next_on.load(std::memory_order_relaxed);
}

bool NativeRenderer::ReuseOn() {
    return g_reuse_on.load(std::memory_order_relaxed);
}

bool NativeRenderer::RingOn() {
    return g_ring_on.load(std::memory_order_relaxed);
}

bool NativeRenderer::PreparedOn() {
    return PrepareEnabled();
}

// PERF-GT7-010 (on; SHADGT_NATIVE_GPU_PRIORITY=0 off since PERF-419-GTS, as in shadgt7): the
// native threads run above normal priority, see Common::NativeCpuPriorityRequested.
bool NativeRenderer::BoostOn() {
    return Common::NativeCpuPriorityRequested();
}



bool NativeRenderer::AbOn() {
    static const bool on = [] {
        const char* env = Common::DiagEnv("SHADGT_NATIVE_AB");
        return env && env[0] == '1';
    }();
    return on;
}

std::string NativeRenderer::DispatchPartsText() const {
    // DIAG-GT7-004: us a dispatch by DIAG-188 part, its bindings and notes by piece, and the
    // FIX-203 copies before the work.
    const double count = double(std::max<u64>(stats.dispatches, 1));
    const auto per = [&](u64 ns) { return ns / 1000.0 / count; };
    u64 pieces = 0;
    for (const u64 ns : stats.dispatch_bind_ns) {
        pieces += ns;
    }
    const u64 bindings = stats.dispatch_part_ns[1];
    const auto& part = stats.dispatch_part_ns;
    const auto& bind = stats.dispatch_bind_ns;
    return fmt::format(
        "us in pipeline/bindings/images/barrier/record/notes {:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/"
        "{:.2f}; bindings in begin/buffers/textures/copies before/fill/rest "
        "{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f} (region refreshes {:.2f}); notes in "
        "write-backs/GPU writes {:.2f}/{:.2f}; copies before {} ({:.1f} MB), buffers made {}, "
        "reused {}; image slots {} ({} from the memo, {:.1f} views each)",
        per(part[0]), per(part[1]), per(part[2]), per(part[3]), per(part[4]), per(part[5]),
        per(bind[0]), per(bind[1]), per(bind[2]), per(bind[3]), per(bind[4]),
        per(bindings > pieces ? bindings - pieces : 0), per(stats.dispatch_refresh_ns),
        per(stats.dispatch_note_ns[0]), per(stats.dispatch_note_ns[1]), stats.writeback_befores,
        stats.snapshot_bytes / 1048576.0, stats.snapshots_made, stats.snapshots_reused,
        stats.compute_texture_lookups, stats.compute_texture_hits,
        stats.compute_texture_lookups
            ? double(stats.compute_texture_bindings) / double(stats.compute_texture_lookups)
            : 0.0);
}

u32 NativeRenderer::AbMode() const {
    // A the defaults without PERF-GT7-018, B with it.
    return u32(ab_window % 2);
}

void NativeRenderer::ForgetBindings(Stream& s) {
    s.memo_layout = vk::PipelineLayout{};
    s.push_known = false;
    for (auto& memo : s.set_memos) {
        memo.valid = false;
    }
}

u64 NativeRenderer::ReuseGeneration() const {
    // FIX-GTS-503: a dropped sampler's handle may come back for another sampler (no caller in
    // the merged renderer; the binding commands' generation carries the same count).
    return registry->Generation() + unmap_generation.load(std::memory_order_relaxed) +
           buffer_generation + samplers_dropped.load(std::memory_order_relaxed);
}

std::pair<vk::Buffer, u64> NativeRenderer::UploadBytes(u32 slot, const void* data, u32 size,
                                                      u64 align) {
    Stream& s = Ctx().stream;
    if (ReuseOn() && slot < s.upload_memos.size()) {
        UploadMemo& memo = s.upload_memos[slot];
        if (memo.list == s.serial && memo.bytes.size() == size &&
            std::memcmp(memo.bytes.data(), data, size) == 0) {
            ++stats.uploads_reused;
            return {memo.buffer, memo.offset};
        }
        const auto [buffer, offset, mapped] = Allocate(size, align);
        std::memcpy(mapped, data, size);
        memo.list = s.serial;
        memo.buffer = buffer;
        memo.offset = offset;
        memo.bytes.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
        return {buffer, offset};
    }
    const auto [buffer, offset, mapped] = Allocate(size, align);
    std::memcpy(mapped, data, size);
    return {buffer, offset};
}

void NativeRenderer::DrawBindings::Clear() {
    writes.clear();
    write_sets.clear();
    grouped_writes = {};
    groups_ready = false;
    key_layout = nullptr;
    buffers.clear();
    images.clear();
    bindless_rows.clear();
    direct_tables = verify_tables = false; // FEAT-SGT-085 (a table is emptied as its bind begins)
    table_sets = 0;
    buffer_places.clear();
    image_places.clear();
    push = {};
    sampled.clear();
    stored.clear();
    image_entries.clear(); // FIX-GT7-080
    gpu_writes.clear();
    region_writeback.reset();
    fill_pattern.reset();
    fill_arguments_snapshot.reset();
    fill_address = 0;
    fill_size = 0;
    writes_buffers = false;
    failed = false;
    diag_records = 0;
    pixel = {}; // FEAT-SGT-094
}

GtsSceneImage NativeRenderer::TemporalImage(const Native::ImageEntry& entry) {
    auto aspects = entry.info.props.is_depth ? vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth}
                                            : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor};
    if (entry.info.pixel_format == vk::Format::eD32SfloatS8Uint ||
        entry.info.pixel_format == vk::Format::eD24UnormS8Uint)
        aspects |= vk::ImageAspectFlagBits::eStencil;
    return {entry.info, entry.image->NativeHandle(),
            vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())}, aspects,
            [this, &entry](vk::Format format) {
                VideoCore::ImageViewInfo view{};
                view.format = format;
                return View(entry, view, ViewUse::Sampled);
            }, [this, &entry] { Written(&entry); }};
}
static bool IsPrimaryDisplayExtent(vk::Extent2D extent);

bool IsHybridHdrBackendActive();
bool IsHybridDlssGActive();

void NativeRenderer::CaptureNativeFsr(const GraphicsPipeline& pipeline, const Targets& targets,
                                     const DrawBindings& bindings) {
    const bool gt7 = Common::IsGt7();
    const bool original_capture =
        (!gt7 || RytyUpscale::GuestOutputDlss()) &&
        r.temporalDlss.Enabled();

    const bool hybrid_fg_capture =
        gt7 && IsHybridHdrBackendActive() && (RytyFrameGen::Requested() || IsHybridDlssGActive());

    if (!original_capture && !hybrid_fg_capture) return;

    const auto& regs = r.liverpool->DrawRegs();
    const auto* fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    // GT7's 4K race captures identify this TAA draw and its four scene-sized resources.
    if (!fs || (gt7 && fs->pgm_hash != 0xcfa125dd) || regs.num_indices > 6 ||
        regs.num_instances.NumInstances() != 1 || targets.state.num_color_attachments != 2 ||
        bindings.sampled.size() != 4 || !targets.colors[0] || !targets.colors[1]) { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 1, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
    const auto* history_out = targets.colors[0];
    const auto* resolved = targets.colors[1];
    const vk::Extent2D size{resolved->info.size.width, resolved->info.size.height};
    if (RytyUpscale::GuestOutputDlss()) {
        if (RytyGt7NativeDlssMenu()) return;
        const auto& layout = RytyUpscale::DlssLayout();
        if (layout.scene.width) {
            if (size != layout.scene || !RytyGtsInRace()) return;
        } else if (r.temporalDlss.ActiveQuality() == RYGT_DLSS_QUALITY_DLAA) {
            if (!RytyGtsInRace() || !IsPrimaryDisplayExtent(size)) return;
        } else if (size != vk::Extent2D{1920, 1080}) return;
    }
    if (history_out->info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        resolved->info.pixel_format != vk::Format::eB10G11R11UfloatPack32 ||
        history_out->info.size.width != size.width || history_out->info.size.height != size.height)
        { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 2, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
    const Native::ImageEntry *color{}, *depth{}, *motion{}, *history{};
    for (const auto* e : bindings.sampled) {
        const auto& i = e->info;
        if (i.size.width != size.width || i.size.height != size.height || i.num_samples != 1 ||
            i.resources.layers != 1 || i.resources.levels != 1) { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 3, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
        // The sampled R32 descriptor may alias the real depth/stencil attachment.
        // TemporalScratchImage preserves its actual aspects; Capture extracts D32 through
        // a buffer into FSR's separate R32 image instead of making a D32-only view.
        if (i.pixel_format == vk::Format::eR32Sfloat ||
            i.pixel_format == vk::Format::eD32Sfloat ||
            i.pixel_format == vk::Format::eD32SfloatS8Uint) depth = e;
        else if (i.pixel_format == vk::Format::eR16G16Sfloat) motion = e;
        else if (i.pixel_format == vk::Format::eB10G11R11UfloatPack32) color = e;
        else if (i.pixel_format == vk::Format::eR16G16B16A16Sfloat) history = e;
        else { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 4, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
    }
    if (!color || !depth || !motion || !history || color == resolved || history == history_out) { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 5, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
    std::array<float, 28> constants{};
    bool valid = false;
    for (const auto& buffer : fs->buffers) {
        if (buffer.IsSpecial() || buffer.is_written) continue;
        const auto sharp = buffer.GetSharp(*fs);
        if (!sharp.base_address || (gt7 ? sharp.GetSize() < sizeof(constants) : sharp.GetSize() != sizeof(constants))) continue;
        if (!Core::RytyMemory::GuardedCopy(constants.data(),
                reinterpret_cast<const void*>(sharp.base_address), sizeof(constants))) { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 6, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
        const bool known_scale = gt7
            ? constants[14] != 0.f && constants[15] != 0.f &&
              std::abs(constants[14]) <= size.width && std::abs(constants[15]) <= size.height
            : std::abs(constants[14] - size.width * .5f) <= .01f &&
              std::abs(constants[15] + size.height * .5f) <= .01f &&
              ((constants[16] == size.width && constants[17] == size.height) ||
               (RytyWideScene() && constants[16] == 0.f && constants[17] == 0.f));
        valid = known_scale && std::ranges::all_of(constants, [](float v) { return std::isfinite(v); }) &&
            std::abs(constants[20] * constants[14]) <= 1.f &&
            std::abs(constants[21] * constants[15]) <= 1.f;
        break;
    }
    if (!valid) { NATIVE_DIAGNOSTIC(static u32 rejected{}; if (rejected++ < 3) LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture gate 7, fs {:#x}", fs ? fs->pgm_hash : 0);); return; }
    if (!original_capture &&
        (!hybrid_fg_capture || r.temporalDlss.Enabled())) return;

    Splice();
    const auto captured_frame = g_prepared_frames.load(std::memory_order_relaxed);
    const bool captured = r.temporalDlss.Capture(captured_frame, TemporalImage(*color),
        TemporalImage(*depth), TemporalImage(*motion), TemporalImage(*resolved),
        constants, !original_capture);
#if !defined(NDEBUG)
    static u32 captured_logged{};
    if (captured_logged++ < 12)
        LOG_INFO(Render_Vulkan, "NATIVE-FSR: capture frame {} fs {:#x} accepted {} resolved {:#x}",
            captured_frame, fs->pgm_hash, captured, resolved->image->NativeHandle());
#endif
}

bool NativeRenderer::BeginNativeFsr(const GraphicsPipeline& pipeline, Targets& targets,
                                    DrawBindings& bindings, GtsSceneBinding& scene_binding) {
    const bool gt7 = Common::IsGt7();
    const bool guest_output = RytyUpscale::GuestOutputDlss();
    if ((gt7 && !guest_output) || !r.temporalDlss.Enabled() || RytyGt7NativeDlssMenu()) return false;
    const auto* fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    const auto& regs = r.liverpool->DrawRegs();
    if (!fs || (gt7 ? fs->pgm_hash != 0xdf75f23b : !IsSceneCompositionShader(fs->pgm_hash)) ||
        regs.num_indices > 6 ||
        regs.num_instances.NumInstances() != 1 || targets.depth ||
        targets.state.num_color_attachments != 1 || !targets.colors[0] ||
        regs.blend_control[0].enable || regs.color_target_mask.GetMask(0) != 0xf) return false;
    const auto* target = targets.colors[0];
    const auto& desc = target->image->Desc();
    if (target->info.pixel_format != vk::Format::eA2B10G10R10UnormPack32 ||
        desc.samples != 1 || desc.layers != 1 || desc.mips != 1 ||
        targets.state.width != desc.width || targets.state.height != desc.height) return false;
    const auto now = g_prepared_frames.load(std::memory_order_relaxed);
    const auto scene = std::ranges::find_if(bindings.sampled, [&](const auto* e) {
        return r.temporalDlss.HasScene(now, e->image->NativeHandle());
    });
    if (scene == bindings.sampled.end() || bindings.region_writeback || bindings.writes_buffers ||
        !bindings.stored.empty()) return false; // A failed reconstruction can replay this draw.
    const auto size = r.temporalDlss.RenderSize();
    if (guest_output) {
        const vk::Extent2D output{desc.width, desc.height};
        const auto& layout = RytyUpscale::DlssLayout();
        // GT Sport's wide UI proxy receives the full reconstruction after composing its display.
        const bool wide_proxy = !gt7 && layout.Wide() && UiHires::Wide() &&
                                IsWideRaceComposition(fs->pgm_hash) && IsDisplayAddress(target->info.guest_address);
        if ((!wide_proxy && r.temporalDlss.OutputSize() != output) ||
            (gt7 && !IsDisplayAddress(target->info.guest_address))) return false;
        if (layout.scene.width) {
            if (size != layout.scene || r.temporalDlss.OutputSize() != layout.output) return false;
        } else if (r.temporalDlss.ActiveQuality() == RYGT_DLSS_QUALITY_DLAA) {
            if (size != output || !RytyGtsInRace()) return false;
        } else if (size != vk::Extent2D{1920, 1080} || output != vk::Extent2D{3840, 2160}) return false;
    }
    // WIDE-063: the wide race scene is wider than the game's display buffer (3840x1080 against
    // 1920x1080), so the composition cannot be drawn into it at the scene's size. It is drawn
    // into the reconstruction's input image instead (below), and the reconstruction is shown
    // at the full output size (SeedWideUi).
    const bool wide = UiHires::Wide() && IsWideRaceComposition(fs->pgm_hash);
    if (!wide && (size.width > desc.width || size.height > desc.height)) return false;
    const auto features = r.instance.GetPhysicalDevice().getFormatProperties(
        target->info.pixel_format).optimalTilingFeatures;
    const auto required = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst |
                          vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
    if ((features & required) != required) return false;
    // Startup-only scene dimensions: retain the scratch allocation until renderer teardown.
    // Unexpected size/format changes fall back without destroying in-flight resources.
    if (fsr_composition && (fsr_composition->size != size ||
                           fsr_composition->format != target->info.pixel_format)) return false;
    if (!fsr_composition) {
        auto scratch = std::make_unique<FsrComposition>();
        auto scratch_desc = desc;
        scratch_desc.width = size.width; scratch_desc.height = size.height;
        scratch_desc.usage = Native::Rhi::ImageUsageSampled | Native::Rhi::ImageUsageTransferSrc |
                             Native::Rhi::ImageUsageTransferDst |
                             Native::Rhi::ImageUsageColorTarget; // WIDE-063: drawn into
        scratch_desc.name = "Native FSR scene composition";
        scratch->image = device->CreateImage(scratch_desc);
        if (!scratch->image) return false;
        scratch->size = size; scratch->format = target->info.pixel_format;
        const vk::Image image{Handle<VkImage_T>(scratch->image->NativeHandle())};
        auto [result, view] = r.instance.GetDevice().createImageViewUnique({
            .image = image, .viewType = vk::ImageViewType::e2D, .format = scratch->format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        if (result != vk::Result::eSuccess) return false;
        scratch->view = std::move(view);
        fsr_composition = std::move(scratch);
        PrepareImages();
    }
    // Substitute only the descriptor that reads the TAA result in this composition draw.
    // Leave unusual or ambiguous views to the game.
    {
        std::scoped_lock lock{views_mutex};
        const auto found = views.find(*scene);
        if (found == views.end()) return false;
        vk::DescriptorImageInfo* slot{};
        const VideoCore::ImageViewInfo* info{};
        for (const auto& record : found->second) {
            for (auto& descriptor : bindings.images) {
                if (descriptor.imageView != *record.view) continue;
                if (slot || record.use != ViewUse::Sampled) return false;
                slot = &descriptor;
                info = &record.info;
            }
        }
        if (!slot || !r.temporalDlss.BindSceneColor(*info, *slot, scene_binding)) return false;
        bindings.key_layout = nullptr;
    }
    Splice();
    Begin();
    UiHires::Get().scale = 0.f;
    fsr_wide_full = IsWideRaceComposition(fs->pgm_hash); // WIDE-001
    // GT7 can request a scene-sized viewport for this draw on a full-sized display image.
    // In that case its coordinates already address the DLSS input directly.
    const auto& vp = regs.viewports[0];
    const bool scene_viewport = guest_output && vp.xscale == size.width * 0.5f &&
        std::abs(vp.yscale) == size.height * 0.5f && vp.xoffset == size.width * 0.5f &&
        vp.yoffset == size.height * 0.5f;
    fsr_game_extent = scene_viewport ? size : vk::Extent2D{targets.state.width, targets.state.height};
    // Render the entire tone-mapped scene into the input image. The reconstructed result goes
    // into the real display before HUD drawing, even when that display is already full-size.
    fsr_wide_drawn = guest_output || (wide && (size.width > desc.width || size.height > desc.height));
    if (fsr_wide_drawn) {
        // WIDE-063: the composition goes straight into the reconstruction's input, at its size.
        auto& attachment = targets.state.color_attachments[0];
        attachment.image_view = *fsr_composition->view;
        attachment.image_layout = vk::ImageLayout::eGeneral;
        targets.state.width = size.width;
        targets.state.height = size.height;
        static std::atomic<u32> logged{};
        if (!guest_output && logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            std::fprintf(stderr, "[wide] WIDE-063 race composition drawn at %ux%u for DLSS "
                                 "(display buffer %ux%u)\n",
                         size.width, size.height, desc.width, desc.height);
        }
    }
    return true;
}

bool NativeRenderer::FinishNativeFsr(const Targets& targets) {
    EndRendering();
    GlobalBarrier();
    auto& s = Begin();
    const auto* target = targets.colors[0];
    const vk::Image source{Handle<VkImage_T>(target->image->NativeHandle())};
    const vk::Image scratch{Handle<VkImage_T>(fsr_composition->image->NativeHandle())};
    const auto size = fsr_composition->size;
    const vk::ImageCopy copy{
        .srcSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .extent{size.width, size.height, 1}};
    // WIDE-063: a wide composition was drawn into the scratch image itself.
    const bool drawn_in_scratch = fsr_wide_drawn;
    fsr_wide_drawn = false;
    if (!drawn_in_scratch) {
        s.cmd.copyImage(source, vk::ImageLayout::eGeneral, scratch, vk::ImageLayout::eGeneral,
                        copy);
    }
    Splice();
    // This is a real scene-sized image, not a cropped view of the full-sized game target.
    auto info = target->info;
    info.size.width = size.width; info.size.height = size.height;
    GtsSceneImage scene{info, target->image->NativeHandle(), scratch,
        vk::ImageAspectFlagBits::eColor,
        [this](vk::Format) { return *fsr_composition->view; }, [] {}};
    const auto now = g_prepared_frames.load(std::memory_order_relaxed);
    if (r.temporalDlss.ResolveNativeComposition(now, scene, TemporalImage(*target))) {
        SeedWideUi(*target, fsr_wide_full); // WIDE-001: the reconstruction at full size
        fsr_display_address = target->info.guest_address;
        fsr_display_frame = frame;
        fsr_display_backend = r.temporalDlss.BackendName();
        static u32 logged{};
        if (logged++ < 8)
            LOG_INFO(Render_Vulkan, "NATIVE-FSR: reconstructed {}x{} to {}x{}, composed into {}x{} before HUD",
                size.width, size.height, r.temporalDlss.OutputSize().width,
                r.temporalDlss.OutputSize().height, target->info.size.width, target->info.size.height);
    } else {
        Begin(); // NGX may already have recorded commands before reporting an error.
        return false;
    }
    Written(target);
    Begin(); // Direct backend commands invalidate cached Native pipeline/dynamic state.
    return true;
}

// FIX-GT7-321: GT7 draws the labels over the cars into the display, against the scene's depth. With
// DLSS or FSR 3.1 below native the display is larger than the depth: the draw was cut to the
// depth's size and kept the scene's coordinates, so the labels were lost. The depth is stretched
// to the display's size here (nearest) and the draw is placed as the rest of the HUD is.
bool NativeRenderer::UseDisplayDepth(Targets& targets, bool label, const char*& refused) {
    const auto no = [&](const char* why) {
        refused = why;
        return false;
    };
    auto& db = targets.state.depth_stencil_attachment;
    const auto& layout = RytyUpscale::DlssLayout();
    if (!Common::IsGt7() || !RytyUpscale::GuestOutputDlss() || !layout.scene.width ||
        layout.scene.width >= layout.output.width) return no("no smaller scene");
    if (!targets.depth) return no("no depth");
    if (!targets.colors[0] || targets.state.num_color_attachments != 1) return no("colours");
    if (!label && !IsDisplayAddress(targets.colors[0]->info.guest_address)) return no("not a display");
    if (RytyGt7NativeDlssMenu()) return no("menu layout");
    const auto& color = targets.colors[0]->image->Desc();
    if (color.width != layout.output.width || color.height != layout.output.height)
        return no("display size");
    // The labels may describe the scene's depth with the display's size, which gives a picture of
    // its own: the scene-sized one at that address is the real one. Sizes taken from the pitch are
    // rounded up. Without one, the scene is in the top left corner of the larger picture.
    const Native::ImageEntry* depth = targets.depth;
    const auto scene_sized = [&](const Native::ImageEntry& e) {
        return e.image && e.info.size.width >= layout.scene.width &&
               e.info.size.width < layout.scene.width + 128 &&
               e.info.size.height >= layout.scene.height &&
               e.info.size.height < layout.scene.height + 64;
    };
    if (!scene_sized(*depth)) {
        depth = registry->FindExisting(depth->info.guest_address, [&](const Native::ImageEntry& e) {
            return scene_sized(e) && e.info.props.is_depth && !e.from_cpu &&
                   e.info.pixel_format == targets.depth->info.pixel_format;
        }, true);
        if (!depth && label) depth = targets.depth;
        if (!depth) return no("no scene depth at its address");
    }
    if (depth == targets.depth && (db.depth_clear || db.stencil_clear)) return no("clears");
    const auto source = depth->image->Desc();
    if (source.width < layout.scene.width || source.height < layout.scene.height)
        return no("depth smaller than the scene");
    if (source.samples != 1 || source.layers != 1 || source.mips != 1) return no("depth layout");
    const auto format = depth->info.pixel_format;
    const vk::ImageAspectFlags stencil = depth->info.props.has_stencil
                                             ? vk::ImageAspectFlagBits::eStencil
                                             : vk::ImageAspectFlags{};
    if (display_depth && display_depth->image->Desc().format != source.format) {
        return no("format"); // Kept until teardown: earlier frames may still use it.
    }
    if (!display_depth) {
        auto made = std::make_unique<DisplayDepth>();
        auto desc = source;
        desc.width = layout.output.width;
        desc.height = layout.output.height;
        desc.usage = Native::Rhi::ImageUsageDepthTarget | Native::Rhi::ImageUsageTransferDst;
        desc.name = "GT7 scene depth at the display's size";
        made->image = device->CreateImage(desc);
        if (!made->image) return no("image");
        auto [result, view] = r.instance.GetDevice().createImageViewUnique({
            .image = vk::Image{Handle<VkImage_T>(made->image->NativeHandle())},
            .viewType = vk::ImageViewType::e2D,
            .format = static_cast<vk::Format>(desc.format),
            .subresourceRange = {vk::ImageAspectFlagBits::eDepth | stencil, 0, 1, 0, 1}});
        if (result != vk::Result::eSuccess) return no("view");
        made->view = std::move(view);
        const auto features = r.instance.GetPhysicalDevice().getFormatProperties(
            static_cast<vk::Format>(desc.format)).optimalTilingFeatures;
        made->blit = bool(features & vk::FormatFeatureFlagBits::eBlitSrc) &&
                     bool(features & vk::FormatFeatureFlagBits::eBlitDst);
        LOG_WARNING(Render_Vulkan, "FIX-GT7-321: scene depth {}x{} {} taken to {}x{} {}({})",
                    source.width, source.height, vk::to_string(format), desc.width, desc.height,
                    depth == targets.depth ? "" : "(described as another size) ",
                    made->blit ? "stretched" : "this GPU cannot: labels show through cars");
        display_depth = std::move(made);
    }
    auto& scaled = *display_depth;
    const u64 version = depth->write_version.load(std::memory_order_relaxed);
    if (scaled.frame != frame || scaled.source != depth || scaled.version != version) {
        EndRendering();
        Splice();
        auto& s = Begin();
        PrepareImages();
        GlobalBarrier();
        const vk::Image from{Handle<VkImage_T>(depth->image->NativeHandle())};
        const vk::Image to{Handle<VkImage_T>(scaled.image->NativeHandle())};
        const vk::Offset3D from_end{s32(layout.scene.width), s32(layout.scene.height), 1};
        const vk::Offset3D to_end{s32(layout.output.width), s32(layout.output.height), 1};
        s.cmd.Run([from, to, from_end, to_end, stencil, blit = scaled.blit](vk::CommandBuffer cmd) {
            if (!blit) {
                // GT7's depth has near at 1: 0 is the far end, which hides nothing.
                const vk::ClearDepthStencilValue far_end{0.f, 0};
                const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eDepth | stencil,
                                                      0, 1, 0, 1};
                cmd.clearDepthStencilImage(to, vk::ImageLayout::eGeneral, far_end, range);
                return;
            }
            for (const vk::ImageAspectFlags aspect :
                 {vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth}, stencil}) {
                if (!aspect) continue;
                vk::ImageBlit region{};
                region.srcSubresource = {aspect, 0, 0, 1};
                region.dstSubresource = region.srcSubresource;
                region.srcOffsets[1] = from_end;
                region.dstOffsets[1] = to_end;
                cmd.blitImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral,
                              region, vk::Filter::eNearest);
            }
        });
        GlobalBarrier();
        scaled.frame = frame;
        scaled.source = depth;
        scaled.version = version;
    }
    db.image_view = *scaled.view;
    db.depth_clear = db.stencil_clear = false;
    targets.depth = nullptr; // The copy is this renderer's own, not a picture of the game's.
    targets.state.width = static_cast<u16>(layout.output.width);
    targets.state.height = static_cast<u16>(layout.output.height);
    return true;
}

static bool InPlaceStorageWritesRequested() {
    const char* value = std::getenv("SHADGT_IN_PLACE_STORAGE_WRITES"); // PERF-SGT-211
    return !(value && std::strcmp(value, "0") == 0);
}

NativeRenderer::NativeRenderer(Rasterizer& rasterizer)
    : r{rasterizer}, in_place_storage_writes{InPlaceStorageWritesRequested()} {
    const char* dedup = std::getenv("SHADGT_DEDUP_DOWNLOAD_PAGES"); // PERF-SGT-231
    dedup_download_pages = !(dedup && dedup[0] == '0' && dedup[1] == '\0');
    copy_literal_samplers = true; // PERF-SGT-232: on unless exactly 0
    if (const char* value = std::getenv("SHADGT_COPY_LITERAL_SAMPLERS")) { // PERF-SGT-232
        copy_literal_samplers = !(value[0] == '0' && value[1] == '\0');
        LOG_INFO(Render_Vulkan, "Literal sampler copies {}", copy_literal_samplers);
    }
    read_clean_sources = true; // PERF-SGT-233: on unless exactly 0
    if (const char* value = std::getenv("SHADGT_READ_CLEAN_SOURCES")) { // PERF-SGT-233
        read_clean_sources = !(value[0] == '0' && value[1] == '\0');
        LOG_INFO(Render_Vulkan, "Texture source refresh: {}", read_clean_sources ? "read first" : "stock");
    }
    const char* skip_upkeep = std::getenv("SHADGT_SKIP_EMPTY_DESCRIPTOR_UPKEEP"); // PERF-SGT-234
    skip_empty_long_sets_upkeep = !(skip_upkeep && std::strcmp(skip_upkeep, "0") == 0);
    DecideGtsCpuWritebackNow(); // FIX-GTS-529: before the game sets up its save memory
    SnapshotLease::BackingProtocol::Initialize(r.instance.GetVendorID());
    sampler_cache_epoch.fetch_add(1, std::memory_order_acq_rel);
    if(PreparedSampledProofRequested())try {prepared_proof_contexts.Register(this);} catch(...) {}
    device = Native::Rhi::CreateVulkanDevice(r.instance);
    ASSERT_MSG(device, "NAT-100: no native device");
    const VkSemaphore semaphore = r.scheduler.GetWorkSemaphore()->Handle();
    timeline = device->ImportFence(reinterpret_cast<u64>(semaphore));
    device->UseExternalTimeline(timeline.get(), [this] { return r.scheduler.CurrentTick(); });
    LOG_INFO(Render_Vulkan, "DRAW-PREP: mask {} (1 range union, 2 region dedup, 4 thread-local stats, 8 batched diagnostic polling)", DrawPreparationMask());
    registry = std::make_unique<Native::ImageRegistry>(*device);
    {
        const std::array<Native::Rhi::BindingSlot, 3> slots{{
            {0, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
            {1, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
            {2, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
        }};
        writeback_layout = device->CreatePipelineLayout({.bindings = slots,
            .push_constant_bytes = sizeof(u32), .push_constant_stages = Native::Rhi::StageCompute});
        if (writeback_layout) {
            writeback_pipeline = device->CreateComputePipeline({.layout = writeback_layout.get(),
                .shader = {Native::Rhi::ShaderStage::Compute, NATIVE_REGION_WRITEBACK_COMP},
                .name = "native region write-back"});
        }
    }
    registry->SetImageFactory([this](const VideoCore::ImageInfo& info, bool render_target) {
        return MakeImage(info, render_target);
    });
    registry->SetBackingValidator([this](VAddr address, u64 size) {
        return HasImageBacking(address, size);
    });
    registry->SetMemoryClamp([this](VAddr address, u64 size) -> u64 {
        Native::SlowCallTrace<3> trace{Native::trace_guest_hash_calls, "image-readable-prefix",
            {"valid-mapping", "clamp-area", "readable-prefix"}};
        trace.Next(0, address, size);
        // Mapped, and readable by the CPU (GPU-only memory is not: NAT-106).
        if (!r.memory->IsValidMapping(address)) {
            return 0;
        }
        trace.Next(1);
        const u64 mapped = r.memory->ClampRangeSize(address, size);
        trace.Next(2);
        return Native::ReadablePrefix(reinterpret_cast<const void*>(address), mapped);
    });
    registry->SetUploadSource([this](const Native::ImageEntry& entry,
                                     Native::Rhi::CommandList& list) {
        Native::UploadPhaseTrace<10> trace{t_timed || entry.info.guest_size >= 4_MB,
            "image-gpu-source-detail",
            {"region-lookup", "region-refresh", "wrap-region", "import-guest", "find-import",
             "gather-allocate", "gather-copies", "refresh-overlaps", "copy-overlaps", "cpu-stage-policy"}};
        // NAT-107: textures are uploaded from guest memory as the GPU sees it, in GPU order.
        Native::ImageRegistry::UploadSource source;
        auto* direct = r.buffer_cache.GetDirectMemory();
        const VAddr address = entry.info.guest_address;
        const u64 size = entry.info.guest_size;
        const auto cpu_source = [&]() {
            Native::ImageRegistry::UploadSource staged;
            if (size == 0 || size > 64_MB) return staged;
            Native::UploadPhaseTrace<8> detail{size >= 4_MB,"cpu-texture-source",
                {"allocate", "mapping", "readable-prefix", "zero-tail", "guarded-copy",
                 "sparse-copy", "wrap-buffer", "local-stage"}};
            detail.Next(0,address,size);
            // FIX-SGT-140 (RyGT #103): with device memory gone (an 8 GB card, a track change
            // while shaders compile) this stopped the renderer (NAT-100). Without upload memory
            // the registry's own CPU copy is tried, and when that fails too the texture keeps
            // what it has until its next upload.
            const auto [buffer, offset, destination] =
                Allocate(size, r.instance.StorageMinAlignment(), nullptr, true);
            if (!destination) {
                static std::atomic<u32> logged{};
                if (OutOfMemoryLogDue(logged)) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-SGT-140: texture {:#x}+{:#x} not staged: upload memory ran out",
                                address, size);
                }
                return staged;
            }
            detail.Next(1);
            u64 readable = 0;
            if (r.memory->IsValidMapping(address)) {
                const u64 mapped = r.memory->ClampRangeSize(address, size);
                detail.Next(2);
                readable = Native::ReadablePrefix(reinterpret_cast<const void*>(address), mapped);
            }
            detail.Next(3);
            if (readable < size) std::memset(destination + readable, 0, size - readable);
            detail.Next(4);
            if (readable && !Core::RytyMemory::GuardedCopy(destination,
                    reinterpret_cast<const void*>(address), readable)) {
                detail.Next(5);
                r.memory->CopySparseMemory(address, destination, readable);
            }
            detail.Next(6);
            auto wrapped = device->WrapBuffer(reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)),
                                               Ctx().stream.chunks.back().buffer->Size());
            staged.buffer = wrapped.get();
            staged.offset = offset;
            staged.kind = 4;
            staged.keep.push_back(std::move(wrapped));
            detail.Next(7);
            return Native::LocalTiledSource(*registry,list,std::move(staged),size,
                                            entry.info.props.is_tiled,r.instance.GetVendorID());
        };
        trace.Next(0, address, size);
        if (!direct || size == 0) {
            return source;
        }
        // PERF-SGT-284: GT7's occlusion grid from its video-memory copy.
        if (const auto* grid = GridUploadSource(address, size, frame)) {
            list.Barrier(Native::Rhi::ScopeAll,
                         Native::Rhi::ScopeTransfer | Native::Rhi::ScopeCompute);
            auto wrapped = device->WrapBuffer(grid->NativeHandle(), grid->Size());
            source.buffer = wrapped.get();
            source.offset = 0;
            source.kind = 1;
            source.guest_writes_tracked = true;
            source.keep.push_back(std::move(wrapped));
            return source;
        }
        // NAT-146: the GPU's bytes there are in a region (shader-written memory lives in video
        // memory): the upload reads the region.
        Region* overlap = RegionOver(address, size);
        if (Region* region = overlap;
            region && address >= region->begin && address + size <= region->end &&
            (address - region->begin) % r.instance.StorageMinAlignment() == 0) {
            trace.Next(1);
            RefreshRegion(*region, address, size);
            // RefreshRegion may record transfer writes after FlushUploads' initial barrier.
            // The upload or untiling dispatch must read those refreshed bytes (FIX-196).
            // SHADGT_NATIVE_UPLOAD_BARRIER=0: no barrier, as before FIX-196 (diagnosis only:
            // textures the CPU writes in a region can upload stale).
            static const bool upload_barrier = [] {
                const char* env = std::getenv("SHADGT_NATIVE_UPLOAD_BARRIER");
                return !(env && env[0] == '0');
            }();
            if (upload_barrier) {
                list.Barrier(Native::Rhi::ScopeTransfer,
                             Native::Rhi::ScopeTransfer | Native::Rhi::ScopeCompute);
            }
            trace.Next(2);
            auto wrapped = device->WrapBuffer(region->buffer->NativeHandle(), region->buffer->Size());
            source.buffer = wrapped.get();
            source.offset = address - region->begin;
            source.kind = 1;
            // MakeRegion watches the complete range before any target is initialized from it.
            source.guest_writes_tracked = true;
            source.keep.push_back(std::move(wrapped));
            return source;
        }
        // PERF-GT7-130 (SHADGT_UPLOAD_COPY_KB=0 off; default 1024): GT7 streams a track's textures
        // into 64 KB mappings, and each mapping was imported as a view of its own for this one
        // upload: ~0.13 ms a view in the driver, 250 to 720 views in one frame while driving
        // (frames of 50 to 150 ms), and as many releases when the game unmaps them. A texture
        // not imported yet whose memory starts in a mapping of at most that size is copied
        // into upload memory instead (a few microseconds per 64 KB) and uploaded from there.
        // The copy is taken now, not when the GPU gets there; GPU-written memory is in a
        // region and was handled above.
        if (size <= 64_MB) {
            if (InSmallUnimportedMapping(*direct, address, size)) {
                auto copy = device->CreateBuffer({.size = size,
                                                  .usage = Native::Rhi::BufferUsageStorage |
                                                           Native::Rhi::BufferUsageTransferSrc |
                                                           Native::Rhi::BufferUsageTransferDst,
                                                  .memory = Native::Rhi::MemoryKind::Upload,
                                                  .name = "native upload copy",
                                                  // PERF-GTS-362: each copy was a new
                                                  // dedicated allocation and its own free;
                                                  // meeting another thread's in the driver,
                                                  // either took ~100 ms and held the frame.
                                                  .recycle = true});
                if (copy && copy->Mapped() &&
                    Core::RytyMemory::GuardedCopy(copy->Mapped(),
                                                  reinterpret_cast<const void*>(address), size)) {
                    static u64 copies = 0, copied_bytes = 0;
                    static auto since = std::chrono::steady_clock::now();
                    ++copies;
                    copied_bytes += size;
                    if (const auto now = std::chrono::steady_clock::now();
                        now - since >= std::chrono::seconds{10}) {
                        LOG_INFO(Render_Vulkan,
                                 "PERF-GT7-130 (10 s): {} textures uploaded from a copy ({} KB)",
                                 copies, copied_bytes >> 10);
                        copies = copied_bytes = 0;
                        since = now;
                    }
                    source.buffer = copy.get();
                    source.offset = 0;
                    source.kind = 5;
                    source.keep.push_back(std::move(copy));
                    return source;
                }
            }
        }
        // Many large streamed textures span over a thousand 16 KiB host views.
        // Repeated import attempts cost 17-35 ms even after the first upload.
        // A never-GPU-written CPU texture can use RecordUploads' guarded staging
        // copy instead. Existing imports and every authoritative GPU source keep
        // the original path, including partial region overlays.
        // AMD-PERF-003: AMD too (it was gated to the NVIDIA card it was tested on); AMD's
        // driver pays the same per-view import cost. SHADGT_AMD_TEXTURE_STAGING=0 turns it off.
        static const bool amd_staging = [] {
            const char* env = std::getenv("SHADGT_AMD_TEXTURE_STAGING");
            return !(env && env[0] == '0');
        }();
        const u32 vendor = r.instance.GetVendorID();
        if (entry.from_cpu && size > 4_MB && size <= 64_MB &&
            !entry.gpu_backing_written.load(std::memory_order_acquire) && !overlap &&
            (vendor == 0x10de || (vendor == 0x1002 && amd_staging))) {
            trace.Next(9);
            Native::UploadPhaseTrace<5> policy_trace{true,"cpu-staging-eligibility",
                {"sources-lock", "gpu-history", "find-import", "readable-check", "cpu-source"}};
            policy_trace.Next(0,address,size);
            bool has_sources;
            {
                std::scoped_lock lock{const_cast<Native::ImageEntry&>(entry).sources_mutex};
                has_sources = !entry.sources.empty();
            }
            policy_trace.Next(1);
            const bool gpu_written = entry.write_version.load(std::memory_order_relaxed) != 0 ||
                                     entry.foreign_clock.load(std::memory_order_relaxed) != 0 ||
                                     entry.rewrite_clock != 0;
            policy_trace.Next(2);
            const bool single_import=direct->FindBuffer(address,size).has_value();
            policy_trace.Next(3);
            const bool cpu_readable=Native::Readable(reinterpret_cast<const void*>(address),size);
            if (Native::PreferCpuTextureStaging(size, true, true, true, gpu_written,
                    has_sources, false, single_import,cpu_readable)) {
                policy_trace.Next(4);
                static std::atomic<u64> staged{};
                const u64 count = ++staged;
                if (count <= 8 || count % 128 == 0) {
                    LOG_INFO(Render_Vulkan,
                             "UPLOAD-STAGING: CPU-only texture {:#x}+{:#x} avoids host import ({} total)",
                             address, size, count);
                }
                return cpu_source();
            }
        }
        trace.Next(3);
        if (!direct->EnsureImported(address, size)) {
            return cpu_source();
        }
        trace.Next(4);
        if (const auto found = direct->FindBuffer(address, size);
            !overlap && found && found->second % r.instance.StorageMinAlignment() == 0) {
            auto wrapped = device->WrapBuffer(
                reinterpret_cast<u64>(static_cast<VkBuffer>(found->first->Handle())),
                found->first->SizeBytes());
            source.buffer = wrapped.get();
            source.offset = found->second;
            source.kind = 2;
            source.keep.push_back(std::move(wrapped));
            return Native::LocalTiledSource(*registry,list,std::move(source),size,
                                            entry.info.props.is_tiled,r.instance.GetVendorID());
        }
        trace.Next(5);
        std::unique_ptr<Native::Rhi::Buffer> temporary_gather;
        auto* gathered = registry->AcquireUploadGatherScratch(list, size);
        if (!gathered) {
            temporary_gather = device->CreateBuffer({.size = size,
                                              .usage = Native::Rhi::BufferUsageStorage |
                                                       Native::Rhi::BufferUsageTransferSrc |
                                                       Native::Rhi::BufferUsageTransferDst,
                                              .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                              .name = "native upload gather"});
            gathered = temporary_gather.get();
        }
        if (!gathered) {
            return source;
        }
        const CmdBuf cmd = CmdOf(list);
        const vk::Buffer dst{Handle<VkBuffer_T>(gathered->NativeHandle())};
        trace.Next(6);
        const bool all = direct->ForEachPart(
            address, size, [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset, u64 bytes) {
                cmd.copyBuffer(view.Handle(), dst,
                               vk::BufferCopy{.srcOffset = view_offset, .dstOffset = offset,
                                              .size = bytes});
            });
        if (all) {
            if (overlap) {
                trace.Next(7);
                // The texture can straddle several GPU-written regions and imported guest
                // memory. Keep guest bytes in the gaps, but use the GPU's current bytes for
                // every overlap. Reading the whole range from the import loses those writes.
                for (auto it = FirstRegion(address); // PERF-SGT-031: the regions over it
                     it != regions.end() && it->second.begin < address + size; ++it) {
                    Region& region = it->second;
                    const VAddr begin = std::max(address, region.begin);
                    const VAddr end = std::min(address + size, region.end);
                    if (begin < end) {
                        RefreshRegion(region, begin, end - begin);
                    }
                }
                list.Barrier(Native::Rhi::ScopeDraw | Native::Rhi::ScopeCompute |
                                 Native::Rhi::ScopeTransfer,
                             Native::Rhi::ScopeTransfer);
                trace.Next(8);
                for (auto it = FirstRegion(address); // PERF-SGT-031
                     it != regions.end() && it->second.begin < address + size; ++it) {
                    Region& region = it->second;
                    const VAddr begin = std::max(address, region.begin);
                    const VAddr end = std::min(address + size, region.end);
                    if (begin < end) {
                        cmd.copyBuffer(
                            vk::Buffer{Handle<VkBuffer_T>(region.buffer->NativeHandle())}, dst,
                            vk::BufferCopy{.srcOffset = begin - region.begin,
                                           .dstOffset = begin - address,
                                           .size = end - begin});
                    }
                }
            }
            list.Barrier(Native::Rhi::ScopeTransfer,
                         Native::Rhi::ScopeCompute | Native::Rhi::ScopeTransfer);
            source.buffer = gathered;
            source.kind = 3;
        }
        if (temporary_gather) source.keep.push_back(std::move(temporary_gather));
        return source;
    });
    {
        // FIX-203: FIX-194's write-back of the words a draw or dispatch changed.
        const std::array<Native::Rhi::BindingSlot, 3> slots{{
            {0, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
            {1, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
            {2, Native::Rhi::BindingType::StorageBuffer, Native::Rhi::StageCompute},
        }};
        writeback_layout = device->CreatePipelineLayout({.bindings = slots,
                                                         .push_constant_bytes = sizeof(u32),
                                                         .push_constant_stages =
                                                             Native::Rhi::StageCompute});
        if (writeback_layout) {
            writeback_pipeline = device->CreateComputePipeline({
                .layout = writeback_layout.get(),
                .shader = {Native::Rhi::ShaderStage::Compute, NATIVE_REGION_WRITEBACK_COMP},
                .name = "native region write-back",
            });
        }
    }
    VideoCore::DirectMemory::HoldReleasesForSplice(); // FIX-205
    registry->SetUploadHook([this](Native::ImageEntry& entry) {
        // PERF-GT7-052: small textures in GT7's per-frame memory are checked each frame instead
        // (their pages hold the data the game rewrites every frame: watched, every one of those
        // writes faulted, 170,000-257,000 times in 10 s of a race).
        const u64 size = std::max<u64>(entry.info.guest_size, 1);
        if (PolledFrameTexture(entry.info.guest_address, size)) {
            std::scoped_lock lock{polled_mutex};
            polled_textures.emplace_back(entry.info.guest_address, size);
            return;
        }
        // NAT-105: CPU writes to a texture's memory from now on fault once, and the texture
        // is uploaded again.
        WatchPages(entry.info.guest_address, size);
    });
    gds = device->CreateBuffer({.size = 64_KB,
                                .usage = Native::Rhi::BufferUsageStorage |
                                         Native::Rhi::BufferUsageTransferSrc |
                                         Native::Rhi::BufferUsageTransferDst,
                                .memory = Native::Rhi::MemoryKind::Upload,
                                .name = "native gds"});
    ASSERT_MSG(gds && gds->Mapped(), "NAT-100: no GDS buffer");
    std::memset(gds->Mapped(), 0, gds->Size());
    // FIX-SGT-357: occlusion predication is off by default on AMD GPUs (RyGT #273).
    SetOcclusionPredicationDefault(r.instance.GetVendorID() != 0x1002);
    if (OcclusionPredicationOn()) {
        // FIX-SGT-314: the guest's occlusion queries and predication. Without the extension,
        // hostQueryReset (the pool's first reset) or with the parallel recorder (its passes are
        // recorded elsewhere), every predicated draw is drawn, as before.
        if (!r.instance.IsConditionalRenderingSupported() || !r.instance.IsHostQueryResetSupported()) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-314: occlusion predication off: no conditional "
                                       "rendering or host query reset on this device");
        } else if (ParallelRecordingRequested()) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-314: occlusion predication off with SHADGT_PARALLEL_RECORDING=1");
        } else {
            auto made = std::make_unique<OcclusionPredication>();
            const vk::Device vk_device = r.instance.GetDevice();
            const auto [result, pool] = vk_device.createQueryPool(vk::QueryPoolCreateInfo{
                .queryType = vk::QueryType::eOcclusion,
                .queryCount = OcclusionPredication::Slots,
            });
            made->words = device->CreateBuffer(
                {.size = OcclusionPredication::Slots * sizeof(u32),
                 .usage = Native::Rhi::BufferUsageConditionalRendering |
                          Native::Rhi::BufferUsageTransferDst,
                 .memory = Native::Rhi::MemoryKind::DeviceLocal,
                 .name = "native occlusion predicates"});
            if (result == vk::Result::eSuccess && made->words) {
                vk_device.resetQueryPool(pool, 0, OcclusionPredication::Slots);
                made->pool = pool;
                occlusion = std::move(made);
                LOG_INFO(Render_Vulkan, "FIX-SGT-314: occlusion predication on ({} queries)",
                         OcclusionPredication::Slots);
            } else {
                if (result == vk::Result::eSuccess) vk_device.destroyQueryPool(pool);
                LOG_WARNING(Render_Vulkan, "FIX-SGT-314: occlusion predication off: no query "
                                           "pool or predicate buffer");
            }
        }
    }
    mirror_preparation = std::make_unique<AsyncMirrorBuffer<Native::Rhi::Buffer>>(
        [this](auto request) -> std::unique_ptr<Native::Rhi::Buffer> {
            if (request.generation != unmap_generation.load()) return {};
            auto* direct = r.buffer_cache.GetDirectMemory();
            if (!direct) return {};
            direct->WarmImported(request.begin, request.end - request.begin);
            VideoCore::DirectMemory::PartOutcome coverage{};
            direct->TryForEachPart(request.begin, request.end - request.begin, [] { return false; },
                [](const VideoCore::Buffer&, u64, u64, u64) {}, &coverage);
            // Do not park a Ready allocation when bounded warming was partial or busy.
            if (coverage != VideoCore::DirectMemory::PartOutcome::Covered ||
                request.generation != unmap_generation.load()) return {};
            return device->CreateBuffer({.size = request.end - request.begin,
                .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageVertex |
                         Native::Rhi::BufferUsageIndex | Native::Rhi::BufferUsageTransferSrc |
                         Native::Rhi::BufferUsageTransferDst,
                .memory = Native::Rhi::MemoryKind::DeviceLocal,
                .name = "native mirror"});
        }, [] {
#ifdef _WIN32
            SetThreadDescription(GetCurrentThread(), L"shadGT:GeometryPrepare");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            SetThreadPriorityBoost(GetCurrentThread(), TRUE);
#endif
        });
    if(AheadRequested() && ParallelRecordingRequested() && !r.instance.IsIntel()) {
        try {auto context=std::make_shared<AheadContext>(r.instance.GetDevice());std::scoped_lock guard{ahead_context_mutex};ahead_contexts.emplace(this,context);}
        catch(...) {LOG_WARNING(Render_Vulkan,"PARALLEL-PRODUCER-DESC setup failed; using original descriptors");}
    }
    LOG_INFO(Render_Vulkan, "NAT-100: native mode: draws, dispatches and copies are recorded with "
                            "native images and guest memory read in place");
    if (auto* direct = r.buffer_cache.GetDirectMemory()) direct->HoldNativeReleases();
    static const bool learn = [] {
        const char* value = std::getenv("SHADGT_ONE_OFF_LEARN");
        // A sampled skipped output may be an ordinary multi-pass frame, not a
        // persistent bake. Learning is investigative and must not silently turn
        // subsequent Keep Going misses into required waits at reused addresses.
        return value && std::strcmp(value, "1") == 0;
    }();
    if (learn) {
        try {
            std::string serial{Common::ElfInfo::Instance().GameSerial()};
            for (auto& c : serial) {
                if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_')) c = '_';
            }
            if (serial.empty()) serial = "unknown";
            const auto path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                              fmt::format("{}.one_off_harmful_v1.txt", serial);
            one_off_observer = std::make_shared<OneOffObserver>(path);
            g_one_off_observer.store(one_off_observer, std::memory_order_release);
        } catch (...) {
            LOG_WARNING(Render_Vulkan, "One-off observation unavailable; existing wait policy remains active");
        }
    }
    LoadOneOffKinds(); // PERF-GT7-023
    if (const u64 address = HwWatchAddress(); address != 0) {
        const char* env = Common::DiagEnv("SHADGT_DIAG_HW_WATCH");
        const char* comma = std::strchr(env, ',');
        const u32 delay = comma ? u32(std::strtoul(comma + 1, nullptr, 10)) : 10;
        std::thread([address, delay] {
            std::this_thread::sleep_for(std::chrono::seconds(delay));
            RytyWatchWrites(address, 1000 * 1000, "ring hw watch"); // DIAG-193
        }).detach();
    }
}

NativeRenderer::~NativeRenderer() {
    if (binder) { // FEAT-SGT-022: every job made before anything its jobs use goes
        binder->Drain();
    }
    g_lds_owned_epoch.fetch_add(1, std::memory_order_acq_rel); // PERF-GT7-133
    auto expected_observer = one_off_observer;
    g_one_off_observer.compare_exchange_strong(expected_observer, {}, std::memory_order_acq_rel);
    if(PreparedSampledProofRequested())prepared_proof_contexts.Close(this);
    auto ahead_shutdown=BeginAheadShutdown(this);
    if(ahead_shutdown)while(ahead_shutdown->active.load(std::memory_order_acquire) || !ahead_shutdown->pools.Quiescent())std::this_thread::yield();
    // Finish all deferred recording before resources referenced by replay are destroyed.
    if (!ParallelRecordingRequested()) {
        Splice();
        ApplyRingPriority(false);
        r.scheduler.Finish();
        r.scheduler.SyncCommandThread();
    }
    if (binder) { // FEAT-SGT-022: its placeholders replayed, nothing points at it any more
        binder->WaitReplayed();
        binder.reset();
    }
    scene_indirect_buffer.reset();scene_indirect_args.clear();
    if(SceneTrace::state.pool){const auto pool=SceneTrace::state.pool;const auto device=r.instance.GetDevice();r.scheduler.DeferOperation([device,pool]{device.destroyQueryPool(pool);});SceneTrace::state={};}
    mirror_preparation.reset(); // Join before any device or direct-memory teardown.
    sampler_cache_epoch.fetch_add(1, std::memory_order_acq_rel);
    std::scoped_lock lock{mutex};
    if (auto* sidecar=FindParallelRuntime(this)) {
        sidecar->closing=true;
        EndRendering();Splice();
        const auto ahead_pending=[&] {return sidecar->ahead_live!=0;};
        if(sidecar->coordinator->InFlightNodes() || sidecar->sync_pins.Waiting() || ahead_pending()) {
            r.scheduler.Finish();
            while(sidecar->coordinator->InFlightNodes() || sidecar->sync_pins.Waiting() || ahead_pending()) {
                const u64 done=timeline->Completed();sidecar->coordinator->Collect(done);
                sidecar->sync_pins.Collect(done,[&](auto& callback) noexcept {return Native::Rhi::TryEnqueueCompleted(*device,callback);});
                for(auto& flight:sidecar->ahead_flights)if(flight.release && flight.tick && flight.tick<=done){
                    flight.lease.reset();if(!Native::Rhi::TryEnqueueCompleted(*device,flight.release))continue;flight.tick=0;--sidecar->ahead_live;}
                if(sidecar->coordinator->InFlightNodes() || sidecar->sync_pins.Waiting() || ahead_pending())std::this_thread::yield();
            }
        }
        std::lock_guard sidecar_lock(parallel_sidecars_mutex);
        parallel_sidecars_generation.fetch_add(1,std::memory_order_release);
        parallel_sidecars.erase(this); // joins workers before device/view destruction
    }
    if(ahead_shutdown) {
        {std::scoped_lock prepared_lock{prepared_pool_mutex};for(auto& prepared:prepared_all)if(prepared)prepared->ahead_descriptor_lease.store({},std::memory_order_release);}
        r.scheduler.Finish();
        while(!ahead_shutdown->pools.DestroyReady(timeline->Completed()))std::this_thread::yield();

    }
    if (Ctx().stream.list) Splice();
    // Snapshot owners also need GPU retirement when direct imports are unavailable.
    r.scheduler.Finish();
    if (ParallelRingOn()) { // PERF-GTS-399: as without parallel recording, above
        ApplyRingPriority(false);
        r.scheduler.SyncCommandThread();
    }
    ClearTemporalPictures();
    retired_pipeline_owners.ClearAfterGpuIdle();
    Ctx().stream.writeback_plan_leases.clear();
    retired_writeback_plans.ClearAfterGpuIdle();
    if (auto* direct = r.buffer_cache.GetDirectMemory()) {
        // Teardown must also cover an earlier enqueue failure and any pending scheduler
        // callback that has not yet run, before either device or imported backing dies.
        Ctx().stream.imported_view_leases.clear();
        direct->ReleaseHeldAfterGpuIdle();
    }
    SaveOneOffKinds(true); // PERF-GT7-023
    const vk::Device vk_device = r.instance.GetDevice();
    for (const auto pool : free_pools) {
        vk_device.destroyDescriptorPool(pool);
    }
    for (const auto& [tick, pool] : retiring_pools) {
        vk_device.destroyDescriptorPool(pool);
    }
    for (const auto pool : Ctx().stream.pools) {
        vk_device.destroyDescriptorPool(pool);
    }
    for (const auto pool : gpu_timing_pools) { // DIAG-GT7-001
        vk_device.destroyQueryPool(pool);
    }
    if (occlusion) { // FIX-SGT-314
        vk_device.destroyQueryPool(occlusion->pool);
    }
    for (const auto& timing : gpu_timing_pending) {
        vk_device.destroyQueryPool(timing->pool);
    }
    views.clear();
    sampler_lookup.clear(); // FIX-GTS-503: it points into the table
    sampler_stand_in_lines.clear();
    samplers.clear();
    retired_samplers.clear();
    spare_samplers = {};
}

// VideoOut may register multiple views of the same address, each with its own pitch.

void SetDisplaySlot(std::size_t index, VAddr address, const Libraries::VideoOut::BufferAttribute& view) {
    std::scoped_lock lock{g_display_slots_mutex};
    auto& slot = g_display_slots[index];
    slot.extent = vk::Extent2D{view.width, view.height};
    slot.pitch = view.pitch_in_pixel;
    slot.pq = view.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
    slot.address.store(address, std::memory_order_relaxed);
    auto count = std::max(index + 1, g_display_slot_count.load(std::memory_order_relaxed));
    while (count && !g_display_slots[count - 1].address.load(std::memory_order_relaxed)) {
        --count;
    }
    g_display_slot_count.store(count, std::memory_order_release);
}

static bool IsPrimaryDisplayExtent(vk::Extent2D extent) {
    std::scoped_lock lock{g_display_slots_mutex};
    return g_display_slots[0].address.load(std::memory_order_relaxed) &&
           g_display_slots[0].extent == extent;
}

static bool HybridFgHudSplitRequested() {
    return IsHybridHdrBackendActive() &&
           (RytyFrameGen::Requested() || IsHybridDlssGActive());
}

bool NativeRenderer::HudSplitOn() {
    // FIX-SGT-472
    static constinit Common::ReadOnce<bool> allowed_once;
    const bool allowed = allowed_once([] {
        const char* env = std::getenv("SHADGT_HUD_SPLIT");
        return Common::IsGt7() && !(env && env[0] == '0');
    });
    static constinit Common::ReadOnce<bool> split_once;
    const bool split = split_once([&] { return allowed && (RytyDisplayAspect() > 0.0f || Gt7TemporalRequested()); });
    return split || (allowed && HybridFgHudSplitRequested());
}

bool NativeRenderer::HudStreamOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_HUD_STREAM");
        return !(env && env[0] == '0');
    }();
    return on;
}

// Called with the HUD list swapped in as the stream.
void NativeRenderer::BeginHudStream() {
    Stream& s = Ctx().stream;
    s.hud = true; // FIX-SGT-314
    if (s.list) {
        return;
    }
    AcquireList(s); // PERF-GT7-018
    s.rendering = false;
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.so_known = false; // SO-010
    s.vertex_state_known = false;
    s.commands = 0;
    s.run_program = 0; // PERF-GT7-043
    s.run_queue = ~0u; // PERF-SGT-245
    s.run_texels.Clear(); // PERF-GT7-057
    ++s.serial;        // OPT-015
    ForgetBindings(s); // OPT-014
    // It runs after the main list: what that list wrote is finished first.
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                              .pMemoryBarriers = &barrier});
}

// Runs the HUD list after the main one (in the same command buffer, at the same tick).
void NativeRenderer::SpliceHudStream(u64 tick) {
    SpliceStream(Ctx().hud_stream, tick);
    SpliceStream(Ctx().hud_black_stream, tick); // DLSS-GT7-001
    temporal.hud_batch_open = false;
}

bool NativeRenderer::HudBatchOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_HUD_BATCH");
        return !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::CloseHudBatch() {
    temporal.hud_batch_open = false;
    if (++temporal.batches == 1 || temporal.batches % 6000 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "DLSS-GT7-001: HUD draws batched in their own lists: {} draws in {} batches",
                    temporal.batched_draws, temporal.batches);
    }
    if (Ctx().stream.list) {
        Splice(); // the main list, then the HUD lists
        return;
    }
    r.scheduler.EndRendering();
    const u64 tick = r.scheduler.CurrentTick();
    SpliceHudStream(tick);
    SealTemporalPictures(std::max(tick, ActiveSubmitSignal()));
}

void NativeRenderer::SpliceStream(Stream& s, u64 tick) {
    if (!s.list) {
        return;
    }
    DrainBinder(); // FEAT-SGT-022: its jobs use the list's pools and binds
    ReleaseFeedbackHold(s); // PERF-SGT-448
    if (s.rendering) {
        s.cmd.endRendering();
        s.rendering = false;
    }
    s.list->End();
    r.scheduler.CommandBuffer().executeCommands(s.cmd);
    device->MarkExecuted(s.list, {timeline.get(), tick});
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        for (auto& chunk : s.chunks) {
            chunk.retire_tick = tick;
            retiring_chunks.push_back(std::move(chunk));
        }
        for (const auto pool : s.pools) {
            retiring_pools.emplace_back(tick, pool);
        }
    }
    s.chunks.clear();
    s.chunk_used = 0;
    s.pools.clear();
    for (auto& snapshot : s.pooled_snapshots) { // PERF-GT7-007
        if (!snapshot_pool.Retire(snapshot, tick)) s.keep.push_back(std::move(snapshot));
    }
    s.pooled_snapshots.clear();
    s.keep.clear();
    s.gathers.clear(); // PERF-GTS-365: they went with the list
    s.gather_max = 0;
    s.gather_bytes = 0; // FIX-SGT-282
    s.list = nullptr;
    s.cmd = CmdBuf{};
    ++s.serial;        // OPT-015: the list's upload memory retires with it
    ForgetBindings(s); // OPT-014
}

void NativeRenderer::Gt7ShowMiddle(DrawBindings& b, bool hud, u64 dw, u64 dh) {
    const float aspect = RytyDisplayAspect();
    if (!hud) {
        // A picture of the interface's own (not a display, not a wide one): it takes the screen
        // for a panel's fill. The bloom's passes take seven pictures; the globe's is 1938 wide.
        if (dw < 16 || dh < 16) {
            return;
        }
    }
    // FEAT-GT7-204 (F03): a draw outside the HUD into a wide picture copies the whole screen (the picture
    // behind a menu book or a dialogue, which a HUD draw then shows by its middle). It gets the
    // whole screen, scaled into the corner the interface reads; without that it read the top
    // left two thirds of the screen.
    // (A picture of the screen's shape and at least 800 wide: a button's 360x70 fill is wider
    // than the screen is, and takes the middle like any panel. The first F03 took the whole
    // screen for those.)
    // FEAT-GT7-204 (F04): on a title frame the display holds the game's own 16:9 screen over its whole
    // width, so every picture made from it takes the whole of it.
    const bool whole = !hud && (g_gt7_title_page ||
                                (dh != 0 && dw >= 800 &&
                                 static_cast<float>(dw) >= static_cast<float>(dh) * aspect * 0.95f &&
                                 static_cast<float>(dw) <= static_cast<float>(dh) * aspect * 1.05f));
    // (16:9 within 6%: a picture of the interface's own screen)
    const bool sixteen_nine = dw * 9 * 100 >= dh * 16 * 94 && dw * 9 * 100 <= dh * 16 * 106;
    struct Middle {
        std::array<std::shared_ptr<TemporalScratchImage>, 8> crops{};
        u32 used = 0;
        u64 version = ~0ull;
        u64 at = ~0ull;
    };
    static std::unordered_map<u64, Middle> middles;
    for (const auto* sampled : b.sampled) {
        if (!Gt7WidePicture(sampled)) {
            continue;
        }
        const auto& si = sampled->info;
        const u64 w = si.size.width;
        const u64 h = si.size.height;
        const bool display = IsDisplayAddress(si.guest_address);
        if (hud) {
            if (display) {
                continue; // the screen's own picture stays whole in a HUD draw
            }
        } else {
            if (b.sampled.size() > 3) {
                continue;
            }
            // FEAT-GT7-204 (F02): as in the 16:9-base build, a draw outside the HUD takes the screen's own
            // picture only (F01c's wider rule changed nothing on screen and is gone). The
            // globe's 1938-wide picture is taken too: it is the screen like any other.
            if (!display) {
                continue;
            }
            if (!whole && dw > ((h * 16 / 9 + 1) & ~1ull) && !sixteen_nine) {
                continue; // it takes the screen point by point
            }
        }
        const auto& desc = sampled->image->Desc();
        if (desc.mips > 1 || desc.layers > 1 || desc.samples > 1) {
            continue;
        }
        std::vector<std::pair<size_t, VideoCore::ImageViewInfo>> uses;
        {
            std::scoped_lock lock{views_mutex};
            const auto it = views.find(sampled);
            if (it != views.end()) {
                for (size_t i = 0; i < b.images.size(); ++i) {
                    if (!b.images[i].imageView) {
                        continue;
                    }
                    for (const auto& record : it->second) {
                        if (record.use == ViewUse::Sampled && *record.view == b.images[i].imageView) {
                            uses.emplace_back(i, record.info);
                            break;
                        }
                    }
                }
            }
        }
        if (uses.empty()) {
            continue;
        }
        const u32 crop_w =
            whole ? static_cast<u32>(w)
                  : std::min<u32>(static_cast<u32>(w), static_cast<u32>((h * 16 / 9 + 1) & ~1ull));
        const u32 crop_x = (static_cast<u32>(w) - crop_w) / 2;
        // FEAT-GT7-204 (F02): the game's screen is smaller than the display it is shown on (3413x960 on
        // 5120x1440 with DLSS): the display's picture holds the whole screen, and the interface
        // reads the screen's own size from its corner (two thirds each way). So the middle goes,
        // scaled by the same factor, into that corner of the draw's image. (F01b copied it one
        // to one: the interface showed two thirds of the middle, enlarged.)
        u32 part_w = crop_w;
        u32 part_h = static_cast<u32>(h);
        if (display) {
            const u64 game_screen = RytyGt7ScreenExtent();
            const u64 gw = game_screen >> 32;
            const u64 gh = game_screen & 0xffffffffull;
            if (gw >= 240 && gh >= 64 && gw < w && gh < h) {
                part_w = static_cast<u32>((u64{crop_w} * gw + w / 2) / w);
                part_h = static_cast<u32>(gh);
            }
        }
        const bool scaled = part_w != crop_w || part_h != static_cast<u32>(h);
        if (whole && !scaled) {
            continue; // the screen as it is
        }
        Middle& m = middles[si.guest_address ^ (w << 40) ^ (h << 52) ^ (whole ? 2ull : 0ull)];
        if (m.at != frame) {
            m.at = frame;
            m.used = 0;
        }
        const u64 version = sampled->write_version.load(std::memory_order_relaxed);
        if (m.used == 0 || m.version != version) {
            if (m.used < m.crops.size()) {
                ++m.used;
            }
            auto& crop = m.crops[m.used - 1];
            if (crop && (crop->info.pixel_format != si.pixel_format || crop->info.size.width != crop_w ||
                         crop->info.size.height != h)) {
                crop.reset();
            }
            if (!crop) {
                Native::ImageEntry like{};
                like.info = si;
                like.info.pitch = crop_w;
                like.info.resources.levels = 1;
                like.info.resources.layers = 1;
                crop = MakeHudPicture(like, vk::Extent2D{crop_w, static_cast<u32>(h)});
            }
            if (crop && crop->image) {
                EndRendering();
                GlobalBarrier();
                auto& s = Begin();
                const vk::Image from{Handle<VkImage_T>(sampled->image->NativeHandle())};
                const vk::Image to{Handle<VkImage_T>(crop->image->NativeHandle())};
                const vk::ImageCopy copy{
                    .srcSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                    .srcOffset{static_cast<s32>(crop_x), 0, 0},
                    .dstSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                    .extent{crop_w, static_cast<u32>(h), 1}};
                // (whole first also when scaled: what lies past the corner is then the picture
                // too, so the corner's last row and column do not blend with nothing)
                s.cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, copy);
                if (scaled) {
                    GlobalBarrier();
                    auto& s2 = Begin();
                    vk::ImageBlit blit{};
                    blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
                    blit.dstSubresource = blit.srcSubresource;
                    blit.srcOffsets[0] = vk::Offset3D{static_cast<s32>(crop_x), 0, 0};
                    blit.srcOffsets[1] =
                        vk::Offset3D{static_cast<s32>(crop_x + crop_w), static_cast<s32>(h), 1};
                    blit.dstOffsets[1] =
                        vk::Offset3D{static_cast<s32>(part_w), static_cast<s32>(part_h), 1};
                    s2.cmd.blitImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, blit,
                                     vk::Filter::eLinear);
                }
                GlobalBarrier();
                m.version = version;
            } else {
                m.version = ~0ull;
            }
        }
        const auto& shown = m.used ? m.crops[m.used - 1] : m.crops[0];
        if (!shown || !shown->image) {
            continue;
        }
        for (const auto& [index, view_info] : uses) {
            if (const vk::ImageView view = View(*shown, view_info, ViewUse::Sampled)) {
                b.images[index].imageView = view;
                b.key_layout = nullptr; // the descriptor set is this draw's own
            }
        }
    }
}

bool NativeRenderer::HudSplitNow() const {
    // DLSS-GT7-001: not in a menu frame whose interface goes through DLSS (NoteTemporalDraw).
    return !center_wide_menu && HudSplitOn() && (RytyDisplayAspect() > 0.0f ||
                            (temporal.frame == frame && temporal.through_frame != frame) ||
                            (HybridFgHudSplitRequested() && RytyGtsInRace()));
}

// DLSS-GT7-001: the prototype's HUD pictures are twice the display's size, and the HUD's draws
// get their viewports and scissors doubled, so a 1920x1080 HUD is drawn at 3840x2160 instead of
// being stretched (the user saw it "left in low resolution" beside the DLSS picture). The draws
// that give screen positions use a 16384-wide viewport: doubled, it needs 32768 (NVIDIA has it;
// without it the HUD stays at the display's size).
u32 NativeRenderer::HudScale() const {
    static const bool wanted = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_HUD_SCALE");
        return !(env && env[0] == '1');
    }();
    if (!wanted || !Gt7TemporalRequested() || RytyDisplayAspect() > 0.0f) {
        return 1;
    }
    return r.instance.GetMaxViewportWidth() >= 32768 && r.instance.GetMaxViewportHeight() >= 32768
               ? 2
               : 1;
}

std::shared_ptr<NativeRenderer::TemporalScratchImage> NativeRenderer::MakeHudPicture(
    const Native::ImageEntry& like, vk::Extent2D size) {
    auto entry = std::make_shared<TemporalScratchImage>();
    entry->info = like.info;
    entry->info.size.width = size.width;
    entry->info.size.height = size.height;
    Native::MadeImage made = MakeImage(entry->info, true);
    if (!made.image) {
        return {};
    }
    entry->image = std::move(made.image);
    entry->backend_usage = made.usage;
    entry->backend_features = made.features;
    // New pictures start undefined; native mode keeps its pictures in the general layout.
    Stream& s = Begin();
    EndRendering();
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
    s.cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                              .pImageMemoryBarriers = &barrier});
    LOG_INFO(Render_Vulkan, "GT7-UW: HUD picture for the display {:#x} ({}x{}), {}x{}",
             like.info.guest_address, like.info.size.width, like.info.size.height,
             entry->info.size.width, entry->info.size.height);
    return entry;
}

} // namespace Vulkan

#undef NATIVE_DIAGNOSTIC

#ifndef NDEBUG
#include "video_core/renderer_vulkan/prt_view_selftest.h"
#include "video_core/renderer_vulkan/prt_view_gpu_test.h"
#endif
