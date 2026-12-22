// REFACTOR-SGT-308: NativeRenderer's render targets, wide UI and stage binding, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

#include "ryty_gpu/gt7_menu_layout.h"

namespace Vulkan {

u32 RytyGt7MenuHeight(u32 registered_width, u32 registered_height);

namespace {


// FIX-GT7-282: each native tall-menu flip uses the same VideoOut allocation height.
// A slot can get its first draw after the menu resize and otherwise keep a short backing
// while the other slots reuse full-height images. Keep the original draw extent in ResolveTargets.
u32 Gt7TallFlipBackingHeight(const VideoCore::ImageInfo& info) {
    static const bool tall_gt7 = Common::IsGt7() && Gt7MenuLayout::Is16By10(RytyDisplayAspect());
    if (!tall_gt7 || info.pixel_format != vk::Format::eA2B10G10R10UnormPack32 ||
        info.num_samples != 1 || info.resources.levels != 1 || info.resources.layers != 1 ||
        info.array_mode == AmdGpu::ArrayMode::ArrayLinearGeneral ||
        !IsDisplayAddress(info.guest_address) || RytyGt7NativeDlssMenu()) {
        return info.size.height;
    }
    std::scoped_lock lock{g_display_slots_mutex};
    const auto count = g_display_slot_count.load(std::memory_order_relaxed);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& slot = g_display_slots[index];
        if (slot.address.load(std::memory_order_relaxed) == info.guest_address &&
            slot.extent.width == info.size.width && slot.pitch == info.pitch &&
            slot.extent.height > info.size.height &&
            RytyGt7MenuHeight(slot.extent.width, slot.extent.height) == info.size.height) {
            return slot.extent.height;
        }
    }
    return info.size.height;
}

void LogWide(const char* what) {
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
        std::fprintf(stderr, "[wide] %s\n", what);
    }
}

// FEAT-SGT-079 (free13): what a depth/stencil pass clears if its replayed begin takes the HTILE's
// pending clear (the flags already set are what holds if it does not), with the clear values.
void DepthClearIf(RenderAttachment& db, const AmdGpu::Regs& regs, VAddr htile) {
    const auto aspects = DepthStencilClearAspects(regs.depth_buffer, regs.depth_control,
                                                  regs.depth_render_control, true);
    const bool depth = db.has_depth && bool(aspects & vk::ImageAspectFlagBits::eDepth);
    const bool stencil = db.has_stencil && bool(aspects & vk::ImageAspectFlagBits::eStencil);
    db.clear_meta = htile;
    db.clear_if = (depth ? 1u : 0u) | (stencil ? 2u : 0u);
    if (depth) db.clear_value[0] = std::bit_cast<u32>(regs.depth_clear);
    if (stencil) db.clear_value[1] = regs.stencil_clear;
}
} // namespace


// WIDE-001: temporal DLSS reconstructed the composed scene at the output's size; the display
// buffer only got a 1080p copy of it. That reconstruction becomes the proxy's picture (whole for a
// race scene, else in the 16:9 middle), and the HUD then draws over it.
void NativeRenderer::SeedWideUi(const Native::ImageEntry& target, bool full) {
    if (!UiHires::Wide()) {
        return;
    }
    auto& state = UiHires::Get();
    std::scoped_lock lock{state.mutex};
    const auto found = state.proxies.find(target.info.guest_address);
    if (found == state.proxies.end() || found->second.size.width == 0 ||
        found->second.phase != UiHires::Phase::Idle) {
        return;
    }
    auto& proxy = found->second;
    if (!UiHires::CreateImages(r.instance, proxy, target.info.pixel_format)) {
        proxy.phase = UiHires::Phase::Off;
        return;
    }
    r.scheduler.EndRendering();
    const vk::CommandBuffer cmd = r.scheduler.DirectCommandBuffer();
    UiHires::ClearProxyForBlit(cmd, proxy);
    const vk::Rect2D rect = full ? vk::Rect2D{{0, 0}, proxy.size} : UiHires::UiRect(proxy);
    const bool seeded = r.temporalDlss.BlitOutputInto(proxy.image, rect);
    UiHires::ProxyBarrier(cmd, proxy, vk::ImageLayout::eGeneral, UiHires::DrawStages,
                          UiHires::DrawAccess);
    if (!seeded) {
        return; // the next draw takes the display buffer's copy (UpscaleNative)
    }
    UiHires::ClearUiLayer(cmd, proxy);
    proxy.dlss_used = true;
    proxy.full = full;
    proxy.phase = UiHires::Phase::Ui;
    // A race picture is wider than what the display buffer got: reads take the 16:9 middle.
    UiHires::MarkStale(proxy, full);
    LogWide(full ? "race picture: DLSS reconstruction at the full output size"
                 : "menu picture: DLSS reconstruction in the 16:9 middle");
}

void NativeRenderer::ResolveUiDisplay(VAddr address, bool keep) {
    auto& state = UiHires::Get();
    std::scoped_lock lock{state.mutex};
    const auto found = state.proxies.find(address);
    if (found == state.proxies.end() || found->second.phase != UiHires::Phase::Ui) {
        return;
    }
    auto& proxy = found->second;
    if (!proxy.native_stale) {
        if (!keep) {
            proxy.phase = UiHires::Phase::Off;
        }
        return;
    }
    auto* entry = registry->FindExisting(
        address,
        [&](const Native::ImageEntry& candidate) {
            return !candidate.from_cpu && !candidate.info.props.is_depth &&
                   candidate.info.num_samples == 1 && candidate.info.resources.levels == 1 &&
                   candidate.info.resources.layers == 1 &&
                   candidate.info.size.width >= proxy.native.width &&
                   candidate.info.size.height >= proxy.native.height;
        },
        true);
    if (!entry) {
        return;
    }
    const bool changed = proxy.native_stale;
    Splice();
    r.scheduler.EndRendering();
    UiHires::ResolveNative(r.scheduler.DirectCommandBuffer(),
                           vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())}, proxy, keep);
    if (changed) {
        Written(entry);
        if (++ui_resolves == 1) {
            LOG_INFO(
                Render_Vulkan,
                "Native UI: synchronized output-resolution UI to a guest display read at {:#x}",
                address);
        }
    }
    Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
    Native::StampUse(*entry, frame); // FEAT-SGT-079 (stamps1)
}

void NativeRenderer::SyncUiReads(std::span<const Shader::Info* const> stages) {
    if (!UiHires::Enabled()) {
        return;
    }
    const bool dirty = UiHires::Get().stale.load(std::memory_order_relaxed) != 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        for (const auto& image : stage->images) {
            if (!dirty && !image.is_written) {
                continue;
            }
            const auto sharp = image.GetSharp(*stage);
            if (UiHires::KnownAddress(sharp.Address())) {
                Native::LockTime::FreeTake(Native::LockTime::FreeRareWork); // FEAT-SGT-079 (free7): not audited free
                ResolveUiDisplay(sharp.Address(), !image.is_written);
            }
        }
    }
}

void NativeRenderer::SyncUiRange(VAddr address, u64 size, bool keep) {
    if (!UiHires::Enabled() || size == 0) {
        return;
    }
    std::vector<VAddr> overlaps;
    auto& state = UiHires::Get();
    {
        std::scoped_lock lock{state.mutex};
        for (const auto& [base, proxy] : state.proxies) {
            if (proxy.phase != UiHires::Phase::Ui) {
                continue;
            }
            const auto* entry = registry->FindExisting(base, [](const Native::ImageEntry& image) {
                return !image.from_cpu && !image.info.props.is_depth;
            });
            const u64 bytes =
                entry ? entry->info.guest_size : u64(proxy.native.width) * proxy.native.height * 4;
            if ((base >= address && base - address < size) ||
                (address >= base && address - base < bytes)) {
                overlaps.push_back(base);
            }
        }
    }
    for (const auto base : overlaps) {
        ResolveUiDisplay(base, keep);
    }
}

bool NativeRenderer::PrepareUiTarget(Targets& targets, const GraphicsPipeline& pipeline) {
    auto& state = UiHires::Get();
    UiHires::DrawMapping().scale = 0.f; // FEAT-SGT-079: per recorder thread
    Ctx().hud_spread = false;
    Ctx().menu_ui = false;
    const bool ui_layer = pipeline.GetGraphicsKey().color_buffers[0].hdr_ui_layer;
    if (!UiHires::Enabled()) {
        return !ui_layer;
    }
    std::unique_lock lock{state.mutex};
    for (u32 cb = 0; cb < targets.state.num_color_attachments; ++cb) {
        const auto* entry = targets.colors[cb];
        if (!entry) {
            continue;
        }
        const auto found = state.proxies.find(entry->info.guest_address);
        if (found == state.proxies.end() || found->second.size.width == 0) {
            continue;
        }
        auto& proxy = found->second;
        const bool supported = targets.state.num_color_attachments == 1 && !targets.depth &&
                               entry->info.num_samples == 1 && entry->info.resources.layers == 1 &&
                               entry->info.resources.levels == 1 &&
                               entry->info.size.width >= proxy.native.width &&
                               entry->info.size.height >= proxy.native.height &&
                               targets.state.width >= proxy.native.width &&
                               targets.state.height >= proxy.native.height;
        if (proxy.phase == UiHires::Phase::Off) {
            return !ui_layer;
        }
        if (!supported) {
            if (proxy.phase == UiHires::Phase::Ui) {
                lock.unlock();
                ResolveUiDisplay(entry->info.guest_address, false);
            } else {
                proxy.phase = UiHires::Phase::Off;
            }
            return !ui_layer;
        }
        // WIDE-001: the race's composition draws straight into the proxy, filling it.
        bool full = false;
        if (!ui_layer && proxy.phase == UiHires::Phase::Idle) {
            const auto* fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
            if (fs && IsWideRaceComposition(fs->pgm_hash) &&
                UiHires::CreateImages(r.instance, proxy, targets.color_formats[cb])) {
                Splice();
                r.scheduler.EndRendering();
                UiHires::StartWithoutScene(r.scheduler, proxy);
                proxy.full = true;
                full = true;
                LogWide("race picture: composed at the full output size");
            } else {
                proxy.phase = UiHires::Phase::Scene;
                return true;
            }
        }
        if (proxy.phase != UiHires::Phase::Ui) {
            if (!UiHires::CreateImages(r.instance, proxy, targets.color_formats[cb])) {
                proxy.phase = UiHires::Phase::Off;
                return !ui_layer;
            }
            if (proxy.phase == UiHires::Phase::Idle) {
                Splice();
                r.scheduler.EndRendering();
                UiHires::StartWithoutScene(r.scheduler, proxy);
            } else {
                auto* source = CropDisplay(*targets.colors[cb], proxy.native);
                if (!source) {
                    proxy.phase = UiHires::Phase::Off;
                    return !ui_layer;
                }
                Splice();
                r.scheduler.EndRendering();
                VideoCore::ImageViewInfo view_info{};
                view_info.format = targets.color_formats[cb];
                const auto view = View(*source, view_info, ViewUse::Sampled);
                if (!view) {
                    proxy.phase = UiHires::Phase::Off;
                    return !ui_layer;
                }
                UiHires::UpscaleNative(r.scheduler.DirectCommandBuffer(),
                                       vk::Image{Handle<VkImage_T>(source->image->NativeHandle())},
                                       view, view_info.format, proxy);
            }
        }
        auto& attachment = targets.state.color_attachments[cb];
        attachment.image_view =
            ui_layer ? *proxy.ui_view
                     : UiHires::View(r.instance, proxy, targets.color_formats[cb], false);
        attachment.image_layout = vk::ImageLayout::eGeneral;
        targets.state.width = proxy.size.width;
        targets.state.height = proxy.size.height;
        proxy.ui_used |= ui_layer;
        UiHires::MarkStale(proxy, true);
        UiHires::SetMapping(proxy, full); // WIDE-001: the HUD in the 16:9 middle
        // WIDE-008: while the race camera runs (driving, paused, in the pits) the HUD's side
        // elements go to the screen's edges; what is in the middle stays. The screens before
        // the start and the results keep their layout.
        // WIDE-014: only once the race camera has run for a moment, so the pre-race screen
        // fading out over the first race frames keeps its layout.
        static std::atomic<u64> race_view_since{0};
        bool race_view_settled = false;
        if (Ryty::Camera::RaceViewActive()) {
            const u64 now = GetTickCount64();
            u64 since = race_view_since.load(std::memory_order_relaxed);
            if (since == 0) {
                race_view_since.store(now, std::memory_order_relaxed);
                since = now;
            }
            race_view_settled = now - since >= 400;
        } else {
            race_view_since.store(0, std::memory_order_relaxed);
        }
        // WIDE-051: a replay's TV and track cameras spread the HUD too, like its driving cameras
        // (the replay is known from those; it ends with the race session).
        if (!RytyGtsRaceSession()) {
            Ryty::Camera::EndReplay();
        }
        // WIDE-056: and only while the replay's letterboxed picture is on screen: the pre-race
        // screen after a replay (same race session) was spread too.
        const bool replay_any_camera =
            Ryty::Camera::ReplayOn() && RytyGtsRaceSession() &&
            GetTickCount64() - g_letterbox_ms.load(std::memory_order_relaxed) < 1000;
        // RACE-002: once the race has ended the results keep their 16:9 layout.
        if (!full && UiHires::Wide() && RytyHudSpread() &&
            (race_view_settled || replay_any_camera) && !Ryty::Camera::RaceFinished()) {
            Ctx().hud_spread = true; // WIDE-005
            WideHud::passes = state.frames;
            Ctx().hud_rect = UiHires::UiRect(proxy);
            proxy.spread = true;
        } else if (!full && UiHires::Wide() && proxy.phase == UiHires::Phase::Ui &&
                   !RytyGtsRaceSession()) {
            Ctx().menu_ui = true; // WIDE-019
            WideHud::menu_frame = state.frames; // WIDE-025
            Ctx().hud_rect = UiHires::UiRect(proxy);
            Ctx().hud_image = ui_layer ? vk::Image{} : vk::Image{proxy.image};
            hud_size = proxy.size;
        }
        if (++ui_draws == 1) {
            LOG_INFO(Render_Vulkan,
                     "Native UI: drawing {}x{} over a {}x{} scene; DLSS {}, HDR layer {}",
                     proxy.size.width, proxy.size.height, proxy.native.width, proxy.native.height,
                     proxy.dlss_used, ui_layer);
        }
        return true;
    }
    return !ui_layer;
}

bool NativeRenderer::TargetsFromMemo(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline,
                                     Targets& out) {
    const bool downstream = ClearsDownstream(); // FEAT-SGT-079 (free13)
    TargetsMemo& m = Ctx().targets_memo;
    const auto& key = pipeline.GetGraphicsKey();
    if (!m.valid ||
        m.generation != registry->Generation() + unmap_generation.load(std::memory_order_relaxed) ||
        m.mrt_mask != key.mrt_mask || m.color_mode != u32(regs.color_control.mode) ||
        m.target_mask != regs.color_target_mask.raw) {
        return false;
    }
    for (u32 cb = 0; cb < m.num_colors; ++cb) {
        if (std::memcmp(&m.color_buffers[cb], &regs.color_buffers[cb], sizeof(AmdGpu::ColorBuffer)) !=
                0 ||
            m.cb_extents[cb].raw != r.liverpool->DrawCbExtent(cb).raw) {
            return false;
        }
    }
    const bool depth_used = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                            (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (depth_used != m.depth_used) {
        return false;
    }
    if (depth_used &&
        (m.depth_flags != (u32(regs.depth_control.depth_enable) |
                           (u32(regs.depth_control.stencil_enable) << 1) |
                           (u32(regs.depth_control.depth_write_enable) << 2)) ||
         std::memcmp(&m.depth_buffer, &regs.depth_buffer, sizeof(AmdGpu::DepthBuffer)) != 0 ||
         std::memcmp(&m.depth_view, &regs.depth_view, sizeof(AmdGpu::DepthView)) != 0 ||
         m.htile != regs.depth_htile_data_base.GetAddress() ||
         m.db_extent.raw != r.liverpool->DrawDbExtent().raw)) {
        return false;
    }
    // The pictures, views and ranges are the ones the lookups would give; what each draw does
    // to them (pending rewrites, depth twins, clears of their metadata, their last use) is done
    // as without the memo.
    out = m.targets;
    for (u32 cb = 0; cb < m.num_colors; ++cb) {
        auto* entry = const_cast<Native::ImageEntry*>(out.colors[cb]);
        if (!entry) {
            continue;
        }
        Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
        Native::StampUse(*entry, frame); // FEAT-SGT-079 (stamps1)
        ApplyRewrite(*entry); // NAT-120
        auto& attachment = out.state.color_attachments[cb];
        // FEAT-SGT-079 (free13): downstream, the pass begin takes it when replayed.
        const bool pending = downstream && m.cmasks[cb] != 0;
        const bool is_clear = !downstream && m.cmasks[cb] != 0 && TakeClearedMeta(m.cmasks[cb]);
        attachment.clear_meta = pending ? m.cmasks[cb] : 0;
        attachment.clear_if = pending ? 1u : 0u;
        attachment.clear_value =
            is_clear || pending ? LiverpoolToVK::ColorBufferClearValue(regs.color_buffers[cb]).color.uint32
                                : std::array<u32, 4>{};
        attachment.is_clear = is_clear;
    }
    if (auto* entry = const_cast<Native::ImageEntry*>(out.depth)) {
        Native::LockTime::NoteOrdered(Native::LockTime::OrdStamp); // FEAT-SGT-079 (ordered1)
        Native::StampUse(*entry, frame); // FEAT-SGT-079 (stamps1)
        ApplyRewrite(*entry); // NAT-120
        SyncDepthTwin(*entry); // FIX-212
        bool meta_clear = false;
        if (m.htile != 0) {
            meta_clear = !downstream && TakeClearedMeta(m.htile); // free13: or the pass begin's
            if (!meta_clear && m.htile_meta && !entry->from_cpu &&
                entry->write_version.load(std::memory_order_relaxed) == 0) {
                meta_clear = true; // FIX-156
                NATIVE_DIAGNOSTIC(++stats.meta_clears);
            }
        }
        const auto aspects = DepthStencilClearAspects(regs.depth_buffer, regs.depth_control,
                                                      regs.depth_render_control, meta_clear);
        const bool depth_clear = bool(aspects & vk::ImageAspectFlagBits::eDepth);
        const bool stencil_clear = bool(aspects & vk::ImageAspectFlagBits::eStencil);
        auto& db = out.state.depth_stencil_attachment;
        if (db.has_depth) {
            db.clear_value[0] = depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            db.depth_clear = depth_clear;
        }
        if (db.has_stencil) {
            db.clear_value[1] = stencil_clear ? regs.stencil_clear : 0u;
            db.stencil_clear = stencil_clear;
        }
        db.clear_meta = 0;
        db.clear_if = 0;
        if (downstream && m.htile != 0) DepthClearIf(db, regs, m.htile); // FEAT-SGT-079 (free13)
    }
    NATIVE_DIAGNOSTIC(++stats.targets_reused);
    return true;
}

bool NativeRenderer::PassIsKept(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline) {
#if defined(NDEBUG)
    static const bool allowed = !Common::DiagnosticsBuilt && !ParallelRecordingRequested();
#else
    static constexpr bool allowed = false; // debug builds watch every target
#endif
    if (!allowed || !AmdGpu::KeepPassOn()) {
        return false;
    }
    const auto no = [](Native::MemoCounter why) {
        Native::MemoCount(why);
        return false;
    };
    const Stream& s = Ctx().stream;
    const auto& kept = s.kept_pass;
    const auto* const versions = r.liverpool->DrawRegVersions();
    if (!versions || kept.registers != versions->at[AmdGpu::RegVersions::Targets] ||
        r.FrameDumpCollecting() || Native::OrderedTiming::Enabled()) {
        return no(Native::MemoPassRegs);
    }
    if (kept.frame != frame || kept.list != s.serial) {
        return no(Native::MemoPassList);
    }
    if (kept.written != Ctx().image_epoch) {
        return no(Native::MemoPassWritten);
    }
    const TargetsMemo& m = Ctx().targets_memo;
    if (!m.valid || kept.memo != m.serial ||
        m.generation != registry->Generation() + unmap_generation.load(std::memory_order_relaxed) ||
        m.mrt_mask != pipeline.GetGraphicsKey().mrt_mask) {
        return no(Native::MemoPassMemo);
    }
    const auto& control = regs.depth_control;
    const bool depth_used = (control.depth_enable && regs.depth_buffer.DepthValid()) ||
                            (control.stencil_enable && regs.depth_buffer.StencilValid());
    if (depth_used != m.depth_used ||
        (depth_used && m.depth_flags != (u32(control.depth_enable) |
                                         (u32(control.stencil_enable) << 1) |
                                         (u32(control.depth_write_enable) << 2)))) {
        return no(Native::MemoPassMemo);
    }
    if (depth_used &&
        DepthStencilClearAspects(regs.depth_buffer, control, regs.depth_render_control, false)) {
        return no(Native::MemoPassClear);
    }
    // What other threads and the uploads ask of a picture without writing it (ApplyRewrite,
    // RefreshSources).
    const auto pending = [](const Native::ImageEntry* entry) {
        return entry && (entry->rewrite != Native::ImageEntry::Rewrite::None ||
                         entry->stencil_clear_pending ||
                         entry->sources_dirty.load(std::memory_order_relaxed) ||
                         (entry->from_cpu && entry->needs_upload.load(std::memory_order_acquire)));
    };
    for (u32 cb = 0; cb < m.num_colors; ++cb) {
        if (pending(m.targets.colors[cb])) return no(Native::MemoPassPending);
    }
    if (pending(m.targets.depth)) return no(Native::MemoPassPending);
    Native::MemoCount(Native::MemoPassKept);
    return true;
}

bool NativeRenderer::PassStillKept(const Targets& targets) {
    const auto& kept = Ctx().stream.kept_pass;
    if (!Ctx().pass_kept || kept.written != Ctx().image_epoch || kept.depth != targets.depth ||
        kept.colors != targets.colors ||
        std::memcmp(&kept.color_ranges, &targets.color_ranges, sizeof(kept.color_ranges)) != 0 ||
        Ctx().targets_memo.generation !=
            registry->Generation() + unmap_generation.load(std::memory_order_relaxed)) {
        return false;
    }
    // A picture made since may be a source of one of them.
    return std::ranges::none_of(targets.colors, [](const Native::ImageEntry* entry) {
        return entry && entry->sources_dirty.load(std::memory_order_relaxed);
    });
}

bool NativeRenderer::WritesAlreadyNoted(const Targets& targets) {
    if (!Ctx().pass_kept) {
        return false;
    }
    const Stream& s = Ctx().stream;
    const auto& kept = s.kept_pass;
    const auto no = [](Native::MemoCounter why) {
        Native::MemoCount(why);
        return false;
    };
    if (kept.pass != s.pass_serial || kept.list != s.serial || !s.rendering) {
        return no(Native::MemoNotePass);
    }
    if (kept.written != Ctx().image_epoch) {
        return no(Native::MemoNoteWritten);
    }
    if (kept.depth != targets.depth || kept.colors != targets.colors ||
        std::memcmp(&kept.color_ranges, &targets.color_ranges, sizeof(kept.color_ranges)) != 0) {
        return no(Native::MemoNoteOther);
    }
    return true;
}

void NativeRenderer::KeepPass(const Targets& targets, bool whole) {
    Stream& s = Ctx().stream;
    auto& kept = s.kept_pass;
    const TargetsMemo& m = Ctx().targets_memo;
    const auto* const versions = AmdGpu::KeepPassOn() ? r.liverpool->DrawRegVersions() : nullptr;
    if (!versions || !m.valid || !whole || !s.rendering) {
        kept.registers = 0;
        if (versions && !whole) Native::MemoCount(Native::MemoNoteWriteback);
        return;
    }
    kept.registers = versions->at[AmdGpu::RegVersions::Targets];
    kept.frame = frame;
    kept.list = s.serial;
    kept.pass = s.pass_serial;
    kept.written = Ctx().image_epoch;
    kept.memo = m.serial;
    kept.depth = targets.depth;
    kept.colors = targets.colors;
    kept.color_ranges = targets.color_ranges;
}

bool NativeRenderer::ResolveTargets(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline,
                                    Targets& out) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Targets}; // DIAG-SGT-023
    static const bool reuse = [] {
        const char* env = std::getenv("SHADGT_NATIVE_REUSE");
        return !(env && env[0] == '0');
    }();
    const bool memo = reuse && Native::WatchedTextures().empty() && !r.FrameDumpActive();
    // FEAT-SGT-079 (free13): this draw's decision serial, carried by its pass begins.
    const bool downstream = ClearsDownstream();
    if (downstream) t_clear_serial = NextClearSerial();
    Ctx().pass_kept = memo && PassIsKept(regs, pipeline); // FEAT-SGT-089
    if (Ctx().pass_kept) {
        if (!Native::g_setup_verify.load(std::memory_order_relaxed)) {
            out = Ctx().targets_memo.targets; // (without clears, see where it is filled)
            return true;
        }
        const Targets kept = Ctx().targets_memo.targets;
        const u64 recorded = Ctx().stream.resource_recording_serial;
        const u64 written = Ctx().image_epoch;
        const bool found = TargetsFromMemo(regs, pipeline, out);
        const bool same = found && recorded == Ctx().stream.resource_recording_serial &&
                          written == Ctx().image_epoch && out.state == kept.state &&
                          out.colors == kept.colors && out.depth == kept.depth &&
                          out.color_formats == kept.color_formats &&
                          std::memcmp(&out.color_ranges, &kept.color_ranges,
                                      sizeof(kept.color_ranges)) == 0;
        Native::MemoCount(Native::MemoPassVerified);
        if (!same) {
            Native::MemoCount(Native::MemoPassDiffered);
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-089: kept targets are not the draw's: found {}, recorded {}, "
                            "written {}, state {}, pictures {}",
                            found, recorded != Ctx().stream.resource_recording_serial,
                            written != Ctx().image_epoch, out.state == kept.state,
                            out.colors == kept.colors && out.depth == kept.depth);
            }
        }
        if (found) return true;
        Ctx().pass_kept = false;
    }
    if (memo && TargetsFromMemo(regs, pipeline, out)) return true;
    // FEAT-SGT-079 (free25): a free draw finds its targets as the memo's hit does (its pictures stamped, their
    // rewrites applied, clears by the pass begin downstream); it takes `mutex` only where it makes a picture
    // or a view (FreeTake, no lock held), or a larger picture supersedes the one found (MarkReused's change,
    // taken outside the registry's lock). SHADGT_RECORDER_B_FREE25=0: the take here, as free24.
    namespace L = Native::LockTime;
    const bool free_found = L::Free25On() && L::FreeLock::Unlocked() && downstream;
    if (free_found) {
        Native::LockTime::Count(L::g_free_phase.targets_found);
    } else {
        L::NoteFreeRead(L::FreeTargetsOffMemo); // FEAT-SGT-079 (free1)
    }
    // Found, or made after `mutex` is taken; a view as View gives it, made after `mutex` is taken.
    const auto find_target = [&](const VideoCore::ImageInfo& info) {
        if (!free_found || !L::FreeLock::Unlocked()) return registry->Find(info, true, frame);
        if (Native::ImageEntry* found = registry->Find(info, true, frame, false)) return found;
        Native::LockTime::Count(L::g_free_phase.targets_make);
        L::FreeTake(L::FreeTargetsOffMemo);
        return registry->Find(info, true, frame);
    };
    const auto view_of = [&](const Native::ImageEntry& entry, const VideoCore::ImageViewInfo& info) {
        if (free_found && L::FreeLock::Unlocked() && !HasView(entry, info, ViewUse::Attachment)) {
            Native::LockTime::Count(L::g_free_phase.targets_view);
            L::FreeTake(L::FreeTargetsOffMemo);
        }
        return View(entry, info, ViewUse::Attachment);
    };
    const u64 generation = registry->Generation() + unmap_generation.load(std::memory_order_relaxed);
    bool htile_meta = false;
    const auto& key = pipeline.GetGraphicsKey();
    RenderState& state = out.state;
    state = {};
    out.colors = {};
    out.depth = nullptr;
    u32 width = r.instance.GetMaxFramebufferWidth();
    u32 height = r.instance.GetMaxFramebufferHeight();
    u32 num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = static_cast<u16>(std::bit_width(key.mrt_mask));
    const bool skip_cb = regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
        auto& attachment = state.color_attachments[cb];
        attachment = {};
        attachment.image_layout = vk::ImageLayout::eGeneral;
        const auto& col_buf = regs.color_buffers[cb];
        if (skip_cb || !col_buf || !regs.color_target_mask.GetMask(cb) ||
            (key.mrt_mask & (1u << cb)) == 0) {
            continue;
        }
        const VideoCore::TextureCache::ImageDesc desc{col_buf, r.liverpool->DrawCbExtent(cb)};
        const u32 backing_height = Gt7TallFlipBackingHeight(desc.info);
        Native::ImageEntry* entry = nullptr;
        if (backing_height != desc.info.size.height) {
            // FEAT-SGT-079 (free25): this may make or retire a picture.
            if (free_found && L::FreeLock::Unlocked()) L::FreeTake(L::FreeTargetsOffMemo);
            auto backing = desc.info;
            backing.size.height = backing_height;
            backing.UpdateSize();
            entry = registry->Find(backing, true, frame);
            if (entry && entry->made_frame == frame) {
                // Retire any shorter target created before the first full-height draw.
                registry->Find(desc.info, true, frame, false);
            }
        }
        if (!entry) {
            entry = find_target(desc.info); // FEAT-SGT-079 (free25)
        }
        if (!entry) {
            NATIVE_DIAGNOSTIC(++stats.null_images);
            continue;
        }
        if (ahead_books && entry->made_frame == frame) AheadNote(AheadTargetMade); // FEAT-SGT-079
        const vk::ImageView view = view_of(*entry, desc.view_info); // FEAT-SGT-079 (free25)
        if (!view) {
            continue;
        }
        ApplyRewrite(*entry); // NAT-120
        NoteOrder(OrderTargets, entry->info.guest_address); // FEAT-SGT-079 (free13)
#if !defined(NDEBUG)
        if (Native::WatchedTexture(entry->info.guest_address, entry->info.guest_address + 1) &&
            Native::WatchSample()) {
            LOG_WARNING(Render_Vulkan, "FIX-153 watch: draw into target {:#x} {}x{} layers {} "
                        "({:#x} bytes), view layers {}+{} mip {}",
                        entry->info.guest_address, entry->info.size.width,
                        entry->info.size.height, entry->info.resources.layers,
                        entry->info.guest_size, desc.view_info.range.base.layer,
                        desc.view_info.range.extent.layers, desc.view_info.range.base.level);
        }
#endif
        out.colors[cb] = entry;
        out.color_formats[cb] = desc.view_info.format;
        out.color_ranges[cb] = {.mip = desc.view_info.range.base.level,
                                .mips = 1,
                                .layer = desc.view_info.range.base.layer,
                                .layers = desc.view_info.range.extent.layers}; // FIX-208
        // FIX-154: the draw covers the target it names, not the larger picture it may share
        // (a clear of the small one must leave the rest alone).
        const u32 mip = desc.view_info.range.base.level;
        width = std::min<u32>(width, std::max(std::min(entry->info.size.width,
                                                       desc.info.size.width) >> mip, 1u));
        height = std::min<u32>(height, std::max(std::min(entry->info.size.height,
                                                         desc.info.size.height) >> mip, 1u));
        num_layers = std::min<u32>(num_layers, desc.view_info.range.extent.layers);
        const VAddr cmask = col_buf.CmaskAddress();
        bool is_clear = false;
        if (cmask != 0) {
            AddKnownMeta(cmask);
            if (downstream) { // FEAT-SGT-079 (free13): the sequencer decides at the pass begin
                attachment.clear_meta = cmask;
                attachment.clear_if = 1;
            } else {
                is_clear = TakeClearedMeta(cmask);
            }
        }
        attachment.image_view = view;
        attachment.clear_value =
            is_clear || attachment.clear_meta ? LiverpoolToVK::ColorBufferClearValue(col_buf).color.uint32
                                              : std::array<u32, 4>{};
        attachment.is_clear = is_clear;
    }
    auto& db = state.depth_stencil_attachment;
    db = {};
    db.image_layout = vk::ImageLayout::eGeneral;
    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const VAddr htile = regs.depth_htile_data_base.GetAddress();
        const VideoCore::TextureCache::ImageDesc desc{regs.depth_buffer, regs.depth_view,
                                                      regs.depth_control, htile,
                                                      r.liverpool->DrawDbExtent()};
        htile_meta = desc.info.meta_info.htile_addr != 0;
        Native::ImageEntry* entry = find_target(desc.info); // FEAT-SGT-079 (free25)
        if (ahead_books && entry && entry->made_frame == frame) AheadNote(AheadTargetMade); // FEAT-SGT-079
        const vk::ImageView view = entry ? view_of(*entry, desc.view_info) : vk::ImageView{}; // free25
        if (view) {
            ApplyRewrite(*entry); // NAT-120
            SyncDepthTwin(*entry); // FIX-212
            if (regs.depth_buffer.StencilValid() && entry->info.props.has_stencil) {
                std::scoped_lock stencil_lock{stencil_owners_mutex}; // FEAT-SGT-079
                Native::LockTime::LeafHold leaf_hold_536{Native::LockTime::LeafStencilOwners}; // FEAT-SGT-079 (free26)
                auto& owners = stencil_owners[regs.depth_buffer.StencilAddress()];
                if (std::ranges::find(owners, entry) == owners.end()) {
                    owners.push_back(entry);
                }
            }
            bool meta_clear = false;
            bool fresh = false;
            htile_meta = desc.info.meta_info.htile_addr != 0; // OPT-013
            if (htile != 0) {
                AddKnownMeta(htile);
                // FEAT-SGT-079 (free13): downstream, the take is the pass begin's (replayed).
                meta_clear = !downstream && TakeClearedMeta(htile);
                // FIX-156: a depth buffer with HTILE the GPU never drew into starts out cleared,
                // as in the old renderer (a new depth image's HTILE counts as cleared). The game
                // fast-clears the HTILE before the first pass that uses the buffer, while that
                // memory is not yet known as metadata. GT Sport draws the track from above once
                // while a race loads, and the cockpit's night lighting reads a map made of that
                // depth: started from the zeros of fresh memory, every fragment failed the depth
                // test, the map came out empty, and the cockpit went dark but for the odd frame.
                if (!meta_clear && desc.info.meta_info.htile_addr != 0 && !entry->from_cpu &&
                    entry->write_version.load(std::memory_order_relaxed) == 0) {
                    meta_clear = fresh = true;
                    NATIVE_DIAGNOSTIC(++stats.meta_clears);
                }
            }
            const auto aspects =
                DepthStencilClearAspects(regs.depth_buffer, regs.depth_control,
                                         regs.depth_render_control, meta_clear);
            const bool depth_clear = bool(aspects & vk::ImageAspectFlagBits::eDepth);
            const bool stencil_clear = bool(aspects & vk::ImageAspectFlagBits::eStencil);
#if !defined(NDEBUG)
            if (Native::WatchedTexture(entry->info.guest_address, entry->info.guest_address + 1) &&
                Native::WatchSample()) {
                const auto& dc = regs.depth_control;
                LOG_WARNING(Render_Vulkan, "FIX-156 watch: depth pass {:#x} {}x{} htile {:#x} "
                            "(tile surface {}) version {} meta clear {}{} -> depth clear {} ({}) "
                            "stencil clear {} | test {} write {} func {} stencil {} | render "
                            "control clear {}/{} (frame {})",
                            entry->info.guest_address, entry->info.size.width,
                            entry->info.size.height, htile,
                            u32(regs.depth_buffer.z_info.tile_surface_enable),
                            entry->write_version.load(), meta_clear, fresh ? " (fresh)" : "",
                            depth_clear, regs.depth_clear, stencil_clear, u32(dc.depth_enable),
                            u32(dc.depth_write_enable), u32(dc.depth_func),
                            u32(dc.stencil_enable),
                            u32(regs.depth_render_control.depth_clear_enable),
                            u32(regs.depth_render_control.stencil_clear_enable), frame);
            }
#endif
            db.image_view = view;
            if (r.FrameDumpCollecting() && entry->info.guest_address == 0x100ca70000) {
                r.FrameDumpEvent(fmt::format(
                    "shadow binding: target {}x{} layers {}, view layer {}+{}, instances {}, "
                    "indices {}, depth clear {}, stencil clear {}",
                    entry->info.size.width, entry->info.size.height, entry->info.resources.layers,
                    desc.view_info.range.base.layer, desc.view_info.range.extent.layers,
                    regs.num_instances.NumInstances(), regs.num_indices, depth_clear, stencil_clear));
            }
            if (regs.depth_buffer.DepthValid()) {
                db.clear_value[0] = depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
                db.has_depth = true;
                db.depth_clear = depth_clear;
            }
            if (regs.depth_buffer.StencilValid() && entry->info.props.has_stencil) {
                db.clear_value[1] = stencil_clear ? regs.stencil_clear : 0u;
                db.has_stencil = true;
                db.stencil_clear = stencil_clear;
            }
            if (downstream && htile != 0) DepthClearIf(db, regs, htile); // FEAT-SGT-079 (free13)
            width = std::min<u32>(width, std::min(entry->info.size.width, desc.info.size.width));
            height =
                std::min<u32>(height, std::min(entry->info.size.height, desc.info.size.height));
            num_layers = std::min<u32>(num_layers, desc.view_info.range.extent.layers);
            out.depth = entry;
        } else {
            NATIVE_DIAGNOSTIC(++stats.null_images);
        }
    }
    state.width = static_cast<u16>(std::min<u32>(width, 0xffff));
    state.height = static_cast<u16>(std::min<u32>(height, 0xffff));
    state.num_layers = static_cast<u16>(
        num_layers == std::numeric_limits<u16>::max() ? 1u : std::max(num_layers, 1u));
    TargetsMemo& m = Ctx().targets_memo; // OPT-013
    m.valid = memo;
    if (memo) {
        ++m.serial; // FEAT-SGT-089
        m.generation = generation;
        m.mrt_mask = key.mrt_mask;
        m.color_mode = u32(regs.color_control.mode);
        m.target_mask = regs.color_target_mask.raw;
        m.num_colors = state.num_color_attachments;
        for (u32 cb = 0; cb < m.num_colors; ++cb) {
            m.color_buffers[cb] = regs.color_buffers[cb];
            m.cb_extents[cb] = r.liverpool->DrawCbExtent(cb);
            m.cmasks[cb] = regs.color_buffers[cb].CmaskAddress();
        }
        m.depth_used = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                       (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
        m.depth_flags = u32(regs.depth_control.depth_enable) |
                        (u32(regs.depth_control.stencil_enable) << 1) |
                        (u32(regs.depth_control.depth_write_enable) << 2);
        m.depth_buffer = regs.depth_buffer;
        m.depth_view = regs.depth_view;
        m.htile = regs.depth_htile_data_base.GetAddress();
        m.db_extent = r.liverpool->DrawDbExtent();
        m.htile_meta = htile_meta;
        m.targets = out;
        // FEAT-SGT-089: remembered without this draw's clears (each draw has its own). FEAT-SGT-079
        // (free13): but for the value of one the sequencer decides on as the pass begins (clear_if):
        // every draw of the pass has it, and a kept one without it would not be of the same pass.
        for (auto& attachment : m.targets.state.color_attachments) {
            attachment.is_clear = false;
            if (attachment.clear_if == 0) attachment.clear_value = std::array<u32, 4>{};
        }
        auto& depth = m.targets.state.depth_stencil_attachment;
        depth.depth_clear = depth.stencil_clear = false;
        if (depth.clear_if == 0) depth.clear_value = {};
    }
    return true;
}

void NativeRenderer::BindStagesStable(std::span<const Shader::Info* const> stages,
                                      const AmdGpu::Regs& regs, bool compute, DrawBindings& b) {
    Native::LockTime::PhaseScope lock_phase{Native::LockTime::PhaseBindStages}; // FEAT-SGT-079 (LOCKTIME)
    DropDuePerFrameRegions(); // FIX-GT7-122: before this work binds anything
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_STABLE_BINDINGS");
        return !env || env[0] != '0';
    }();
    if (!enabled) {
        BindStages(stages, regs, compute, b);
        return;
    }
    if (BindRegionsStable([&] { return TakenInNow(); }, [&] { // FEAT-SGT-079 (S14)
            BindStages(stages, regs, compute, b);
            return !b.failed;
        }, [&] {
            b.Clear();
            b.push = UserData(regs);
        })) return;
    if (b.failed) return;
    // Do not submit descriptors that might refer to a retired region.
    b.failed = true;
    LOG_WARNING(Render_Vulkan, "FIX-GT7-090: region bindings did not stabilize");
}

// PERF-SGT-062 (SHADGT_BIND_COMMIT, off by default): binding, then a commit of what binding asked
// to change, on the one recorder thread. Binding queues the work that only changes contents (a
// region's or mirror's dirty pages copied in, a picture's pending rewrite, a depth twin's or a
// texture's sources copied in) instead of doing it: the handles and views bound do not depend on
// it, and the flags that ask for it (dirty pages, `rewrite`, `sources_dirty`) stay set until the
// commit does it. The commit runs right after binding, before anything records the work's
// commands, in the order binding asked, so the GPU sees what it sees today. Work that makes or
// drops something (regions, mirrors, pictures, snapshots) is still done where binding asks: it
// gives the handles binding returns. If any of it happened after the first queued op (a
// generation moved), the queue is dropped and the work binds again with everything done at once.
// This is what a second recorder needs: binding that only reads, a commit list in GPU order, and
// a check of the generations it was bound under.
// 1 = on; 2 = on and off in turns every 2 s at a frame boundary (an A/B within one drive).
static int BindCommitMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_BIND_COMMIT");
        return env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    }();
    return mode;
}

bool NativeRenderer::BindCommitOn() {
    const int mode = BindCommitMode();
    if (mode != 2) {
        return mode == 1;
    }
    static u64 seen_frame = ~u64{0};
    static bool on = false;
    static auto since = std::chrono::steady_clock::now();
    if (seen_frame != frame) {
        seen_frame = frame;
        const auto now = std::chrono::steady_clock::now();
        if (now - since >= std::chrono::seconds{2}) {
            on = !on;
            since = now;
        }
    }
    return on;
}

bool NativeRenderer::QueueCommit(CommitKind kind, void* target, VAddr address, u64 size) {
    auto& c = Ctx().commit;
    if (!c.queueing) {
        return false;
    }
    if (!c.armed) {
        c.armed = true;
        c.buffer_generation = buffer_generation + UnmarkedReleases(); // FEAT-SGT-079 (free47)
        c.hard_generation = buffer_hard_generation;
        c.registry_generation = registry->Generation();
        c.unmap_generation = unmap_generation.load(std::memory_order_relaxed);
    }
    c.ops.push_back({kind, target, address, size, ChurnOn() ? ChurnUseNow() : u8{0}}); // FEAT-SGT-079
    return true;
}

void NativeRenderer::BindStages(std::span<const Shader::Info* const> stages,
                                const AmdGpu::Regs& regs, bool compute, DrawBindings& b) {
    if (BindCommitOn()) {
        BindStagesCommitted(stages, regs, compute, b);
    } else {
        BindStagesNow(stages, regs, compute, b);
    }
}

void NativeRenderer::BindStagesCommitted(std::span<const Shader::Info* const> stages,
                                         const AmdGpu::Regs& regs, bool compute,
                                         DrawBindings& b) {
    auto& c = Ctx().commit;
    // An earlier bind left by an exception queued nothing it consumed: its flags are still set.
    c.ops.clear();
    c.armed = false;
    c.queueing = true;
    struct Stop {
        RecordContext::BindCommit& c;
        ~Stop() {
            c.queueing = false;
        }
    } stop{c};
    BindStagesNow(stages, regs, compute, b);
    c.queueing = false;
    if (c.ops.empty()) {
        return;
    }
    // The check: nothing was made or dropped since the first queued op (the pointers queued are
    // live and the work's order against what was made is today's).
    const auto changed = [&] {
        return c.buffer_generation != buffer_generation + UnmarkedReleases() || // free47
               c.hard_generation != buffer_hard_generation ||
               c.registry_generation != registry->Generation() ||
               c.unmap_generation != unmap_generation.load(std::memory_order_relaxed);
    };
    bool ok = true;
    for (const auto& op : c.ops) {
        // A copy may start a list (Begin makes the pending mirrors): checked before each.
        if (changed()) {
            ok = false;
            break;
        }
        // FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): the bind kind it was queued under (else "queued").
        ChurnScope churn_use{op.churn_use != ChurnOther ? op.churn_use : u8{ChurnCommit}};
        switch (op.kind) {
        case CommitKind::RefreshRegion:
            RefreshRegion(*static_cast<Region*>(op.target), op.address, op.size);
            break;
        case CommitKind::RefreshMirror:
            ok = RefreshMirror(*static_cast<Mirror*>(op.target));
            break;
        case CommitKind::ApplyRewrite:
            ApplyRewrite(*static_cast<Native::ImageEntry*>(op.target));
            break;
        case CommitKind::SyncDepthTwin:
            SyncDepthTwin(*static_cast<Native::ImageEntry*>(op.target));
            break;
        case CommitKind::RefreshSources:
            RefreshSources(*static_cast<Native::ImageEntry*>(op.target));
            break;
        }
        if (!ok) {
            break;
        }
    }
    c.ops.clear();
    c.armed = false;
    if (!ok) {
        // What was not committed is still flagged: binding again does it at once, in today's
        // order.
        b.Clear();
        b.push = UserData(regs);
        BindStagesNow(stages, regs, compute, b);
    }
}

void NativeRenderer::BindStagesNow(std::span<const Shader::Info* const> stages,
                                   const AmdGpu::Regs& regs, bool compute, DrawBindings& b) {
    // FEAT-SGT-083 (M3): a retained draw's slots from the first, sized for the whole draw now
    // (a slot bound from must not move while the draw binds).
    Ctx().texture_cursor = Ctx().buffer_cursor = 0;
    if (RetainedSlots* const slots = Ctx().active_slots) {
        size_t images = 0, buffers = 0;
        for (const auto* stage : stages) {
            if (stage) {
                images += stage->images.size();
                buffers += stage->buffers.size();
            }
        }
        if (slots->textures.size() < images) slots->textures.resize(images);
        if (slots->buffers.size() < buffers) slots->buffers.resize(buffers);
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    const u64 nulls_before = stats.null_images; // DIAG-170
    const auto reasons_before = stats.null_reasons;
#endif
    size_t total = 0;
    for (const auto* stage : stages) {
        if (stage) {
            total += stage->buffers.size() + stage->images.size() + stage->samplers.size();
        }
    }
    BeginTables(stages, b); // FEAT-SGT-085
    if (!b.TablesOnly()) b.writes.reserve(total);
    std::array<StageResourceBindings, Shader::MaxStageTypes> plans{};
    // FEAT-SGT-094: the pixel stage (the first) may be the last draw's already. Else it is noted for the
    // next draw, when all of it was bound in the ways whose answers PixelStamps knows.
    const bool pixel_kept = !compute && b.pixel.kept;
    const auto* const pixel = compute || stages.empty() ? nullptr : stages[0];
    bool note_pixel = !pixel_kept && pixel && r.Rec().pixel_run != 0 && KeepAllowed() && b.TablesOnly() &&
                      !(pixel->buffers.empty() && pixel->images.empty() && pixel->samplers.empty());
    DrawBindings::Pixel noted;
    if (note_pixel) noted.stamps = PixelStampsNow(regs);
    for (u32 i = 0; i < stages.size(); ++i) {
        const auto* stage = stages[i];
        if (!stage || (i == 0 && pixel_kept)) {
            continue;
        }
        // SHD-002: each stage binds in its own set, from its own start.
        plans[i] = PlanStageResourceBindings(*stage, Shader::Backend::StageStart(u32(stage->sw_stage)),
                                             false); // PERF-SGT-214: the end is not read here
        auto buffer_binding = plans[i].buffers;
        PhaseClock clock{stats.phase_ns[2]};
        PartClock part{compute ? &stats.dispatch_bind_ns[1] : nullptr}; // DIAG-GT7-004
        Native::LockTime::LookupClock loop_time{Native::LockTime::LoopBuffers}; // FEAT-SGT-079 (LOCKTIME)
        // FEAT-SGT-091
        const u64 from = Native::MemoCountsOn() && !compute ? __rdtsc() : 0;
        if (compute || !BindPlannedBuffers(*stage, regs, buffer_binding, b)) {
            BindBuffers(*stage, regs, compute, buffer_binding, b);
            if (i == 0) note_pixel = false;
        }
        if (i == 0 && note_pixel) {
            note_pixel = !b.failed && !b.writes_buffers && b.gpu_writes.empty() && !b.region_writeback &&
                         b.diag_records == 0;
            noted.buffers = u32(b.buffers.size());
        }
        if (from) {
            Native::MemoCount(Native::MemoBufTicks, __rdtsc() - from);
            Native::MemoCount(Native::MemoBufStages);
        }
    }
    // FEAT-SGT-079 (HITS): the pictures' stamps go in one record for the draw.
    std::optional<HitRun> hit_run{std::in_place, *this};
    for (u32 i = 0; i < stages.size(); ++i) {
        if (const auto* stage = stages[i]; stage && !(i == 0 && pixel_kept)) {
            auto texture_binding = plans[i].textures;
            PhaseClock clock{stats.phase_ns[3]};
            PartClock part{compute ? &stats.dispatch_bind_ns[2] : nullptr}; // DIAG-GT7-004
            Native::LockTime::LookupClock loop_time{Native::LockTime::LoopTextures}; // FEAT-SGT-079 (LOCKTIME)
            if (compute) {
                BindTextures(*stage, regs, texture_binding, b);
            } else {
                const bool plain = BindPictures(*stage, regs, texture_binding, b); // FEAT-SGT-087
                if (i == 0 && note_pixel) {
                    note_pixel = plain && b.stored.empty();
                    noted.images = u32(b.images.size());
                    noted.sampled = u32(b.sampled.size());
                }
            }
        }
    }
    hit_run.reset();
    if (note_pixel && !b.failed) {
        noted.run = r.Rec().pixel_run;
        noted.stage = pixel;
        noted.identity = pixel->identity;
        noted.job = AmdGpu::t_recorder_jobs;
        noted.frame = frame;
        std::copy_n(b.push.buf_offsets.begin(), noted.offsets.size(), noted.offsets.begin());
        b.pixel = noted;
    }
    if (!compute) CheckKeptPixel(b);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    // DIAG-169 (diagnosis, SHADGT_WATCH_DRAW_TEXTURE=<w>x<h>[,<w>x<h>...]): for draws sampling a
    // picture of that size, what guest memory holds now under each buffer they read.
    static const std::vector<std::pair<u32, u32>> watch_sizes = [] {
        std::vector<std::pair<u32, u32>> list;
        const char* env = Common::DiagEnv("SHADGT_WATCH_DRAW_TEXTURE");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            const u32 w = u32(std::strtoul(at, &end, 10));
            if (end == at || *end != 'x') {
                break;
            }
            const u32 h = u32(std::strtoul(end + 1, &end, 10));
            list.emplace_back(w, h);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    Ctx().probe_buffers.clear();
    Ctx().probe_bound_hashes.clear();
    for (const auto* stage : stages) {
        if (stage) {
            Ctx().history_program = stage->pgm_hash; // DIAG-187: the last stage's
        }
    }
    for (const auto* stage : stages) {
        if (stage && !compute) {
            NoteProgramTextures(stage->pgm_hash, b); // DIAG-184 (diagnosis)
        }
    }
    // DIAG-233 (diagnosis, SHADGT_DIAG_STAGE_TEXTURES=<hex program hash>): every texture of the draws
    // using that program, once a frame (400 lines at most).
    static const u64 diag233_program = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_STAGE_TEXTURES");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
    }();
    static u32 diag233_lines = 0;
    static u64 diag233_frame = ~u64{0};
    if (diag233_program != 0 && diag233_lines < 400 && diag233_frame != frame &&
        std::ranges::any_of(stages, [](const auto* stage) {
            return stage && stage->pgm_hash == diag233_program;
        })) {
        diag233_frame = frame;
        for (const auto* sampled : b.sampled) {
            if (!sampled || diag233_lines >= 400) {
                continue;
            }
            ++diag233_lines;
            LOG_WARNING(Render_Vulkan, "DIAG-233: frame {} {} {:#x}+{:#x} {}x{} mips {} layers {} {} "
                        "made frame {}",
                        frame, sampled->from_cpu ? "texture" : "target",
                        sampled->info.guest_address, sampled->info.guest_size,
                        sampled->info.size.width, sampled->info.size.height,
                        sampled->info.resources.levels, sampled->info.resources.layers,
                        vk::to_string(sampled->info.pixel_format), sampled->made_frame);
            if (sampled->info.resources.levels > 1 && diag233_lines < 400) {
                std::string mips;
                for (u32 m = 0; m < sampled->info.resources.levels; ++m) {
                    const auto& mip = sampled->info.mips_layout[m];
                    mips += fmt::format(" {}:{:#x}+{:#x}p{}", m, mip.offset, mip.size, mip.pitch);
                }
                ++diag233_lines;
                LOG_WARNING(Render_Vulkan, "DIAG-233: {:#x} tile {} array {} pitch {} micro mips {}:{}",
                            sampled->info.guest_address, u32(sampled->info.tile_mode),
                            u32(sampled->info.array_mode), sampled->info.pitch,
                            sampled->info.micro_tiled_mips, mips);
            }
        }
    }
    if (!diag_program_textures.empty() && diag185_lines < 200) {
        diag_what.clear(); // DIAG-185: the work's programs
        for (const auto* stage : stages) {
            if (stage) {
                diag_what += fmt::format(" {:#x}", stage->pgm_hash);
            }
        }
    }
    if (DiagFrame()) {
        // DIAG-178: this work's programs.
        diag_what.clear();
        for (const auto* stage : stages) {
            if (stage) {
                diag_what += fmt::format(" {:#x}", stage->pgm_hash);
            }
        }
    }
    if (strip_frame == frame) {
        // DIAG-173: what this draw or dispatch is, for the strip's pixel history.
        strip_what.clear();
        for (const auto* stage : stages) {
            if (stage) {
                strip_what += fmt::format(" {:#x}", stage->pgm_hash);
            }
        }
        strip_what += " |";
        for (const auto* entry : b.sampled) {
            strip_what += fmt::format(" {:#x}:{}x{}l{}{}", entry->info.guest_address,
                                      entry->info.size.width, entry->info.size.height,
                                      entry->info.resources.layers,
                                      entry->from_cpu ? "t" : "");
        }
    }
    // SHADGT_PROBE_AFTER=<seconds>: DIAG-169/170 only from then on (the game runs at full speed
    // until the scene to look at).
    static const auto watch_from = [] {
        const char* env = Common::DiagEnv("SHADGT_PROBE_AFTER");
        return std::chrono::steady_clock::now() +
               std::chrono::seconds(env && *env ? std::atoi(env) : 0);
    }();
    if (!watch_sizes.empty() && !compute && std::chrono::steady_clock::now() >= watch_from) {
        const Native::ImageEntry* hit = nullptr;
        for (const auto* entry : b.sampled) {
            for (const auto& [w, h] : watch_sizes) {
                if (entry && entry->info.size.width == w && entry->info.size.height == h) {
                    hit = entry;
                }
            }
        }
        if (hit) {
            std::string text;
            for (const auto* stage : stages) {
                if (!stage) {
                    continue;
                }
                u32 index = 0;
                for (const auto& desc : stage->buffers) {
                    const u32 buffer_index = index++;
                    if (desc.IsSpecial()) {
                        continue;
                    }
                    const auto vsharp = desc.GetSharp(*stage);
                    const u64 size = std::min<u64>(vsharp.GetSize(), 512);
                    std::array<u32, 128> words{};
                    const bool read =
                        size != 0 &&
                        Core::RytyMemory::GuardedCopy(words.data(),
                                                      reinterpret_cast<const void*>(
                                                          VAddr(vsharp.base_address)),
                                                      size);
                    // The whole buffer's hash in guest memory, and whether a region (the GPU's
                    // copy) holds it, so draws of different frames compare.
                    const u64 whole = std::min<u64>(vsharp.GetSize(), 256_KB);
                    std::vector<u8> all(whole);
                    const bool read_all =
                        whole != 0 && Core::RytyMemory::GuardedCopy(
                                          all.data(),
                                          reinterpret_cast<const void*>(VAddr(vsharp.base_address)),
                                          whole);
                    bool in_region = false;
                    {
                        std::shared_lock map_lock{buffer_map_mutex};
                        in_region = RegionOver(VAddr(vsharp.base_address),
                                               std::max<u64>(vsharp.GetSize(), 1)) != nullptr;
                    }
                    text += fmt::format(" | {:#x} b{} {:#x}+{:#x}{} h{:016x}:", stage->pgm_hash,
                                        buffer_index, VAddr(vsharp.base_address),
                                        vsharp.GetSize(), in_region ? " region" : "",
                                        read_all ? XXH3_64bits(all.data(), whole) : 0);
                    if (read && Ctx().probe_buffers.size() < 2) {
                        Ctx().probe_buffers.emplace_back(VAddr(vsharp.base_address), size); // DIAG-170
                        Ctx().probe_bound_hashes += fmt::format(
                            " {:016x}", XXH3_64bits(words.data(), size));
                    }
                    for (u64 w = 0; read && w < std::min<u64>(size, 64) / 4; ++w) {
                        text += fmt::format(" {:08x}", words[w]);
                    }
                }
            }
            static const bool quiet = [] {
                const char* env = Common::DiagEnv("SHADGT_PROBE_AT");
                return env && *env; // DIAG-170 says what it needs
            }();
            if (!quiet) {
                std::string sampled_text;
                for (const auto* entry : b.sampled) {
                    if (entry) {
                        sampled_text += fmt::format(" {:#x}{}", entry->info.guest_address,
                                                    entry->from_cpu ? "t" : "");
                    }
                }
                LOG_WARNING(Render_Vulkan, "DIAG-169: draw sampling {:#x} {}x{} (frame {}) images{}{}",
                            hit->info.guest_address, hit->info.size.width,
                            hit->info.size.height, frame, sampled_text, text);
            }
        }
        probe_sampled = hit; // DIAG-170
        if (hit) {
            probe_bound = fmt::format("{} empty", stats.null_images - nulls_before);
            for (size_t k = 0; k < stats.null_reasons.size(); ++k) {
                if (stats.null_reasons[k] != reasons_before[k]) {
                    probe_bound += fmt::format(" (reason {})", k);
                }
            }
            for (const auto& image : b.images) {
                probe_bound += fmt::format(" {:x}", u64(static_cast<VkImageView>(image.imageView)) & 0xffffff);
            }
            for (const auto* entry : b.sampled) {
                probe_bound += fmt::format(" [{:#x} {}x{}{}]", entry->info.guest_address,
                                           entry->info.size.width, entry->info.size.height,
                                           entry->from_cpu ? " tex" : "");
            }
        }
    }
#endif
}

} // namespace Vulkan
