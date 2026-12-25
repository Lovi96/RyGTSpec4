// REFACTOR-SGT-308: NativeRenderer's temporal pictures, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {


// DLSS-GT7-001 (temporal DLSS; see ryty_upscale.h): GT7's temporal
// anti-aliasing pass in a race. Its pixel shader 0xcfa125dd reads the depth, the motion vectors
// (RG16F, written by every scene draw as a second target), the frame's colour and the history,
// and writes the new history (target 0) and the resolved picture (target 1). Its constants hold
// the frame's jitter: the shader samples at position - c14*c20, - c15*c21 (c14/c15 turn motion
// units into pixels: 960, -540 at 1920x1080; c20/c21 follow a 49-frame sequence within +-0.25
// pixel), and reads the history at position - motion * (c14, c15). Measured in two of the user's
// races on 2026-11-11 (dry and rain, chase and cockpit views); the frame of a camera cut has no
// such pass, which is the history reset. The pictures are noted for the presenter's DLSS pass,
// and the resolved picture is replaced with the un-resolved colour, so that what reaches DLSS
// still carries the jitter. Only while DLSS can take the inputs (TemporalActive).
void NativeRenderer::NoteTemporalDraw(const GraphicsPipeline& pipeline, const Targets& targets,
                                      const DrawBindings& b) {
    constexpr u64 Gt7TemporalAa = 0xcfa125dd;
    const Shader::Info* fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    if (!fs || fs->pgm_hash != Gt7TemporalAa) {
        return;
    }
    // Set again below once the result's replacement is scheduled: a pass left to the game must
    // not inherit the last frame's way.
    temporal.mirror = false;
    if (temporal.size_refused) {
        return; // the result's size is not the display's (FindDisplay): left to the game
    }
    // FIX-SGT-200: a menu shown at 16:9 in a window of another shape (RYGT_ULTRAWIDE_MENUS) does
    // not split its HUD (HudSplitNow), so the mirror's second HUD draw below has no interface to
    // lay over the scene: World Circuits' zoomed map came out without its track list, header and
    // event panel (16:10 and 21:9, with DLSS on). Such a menu's pass is left to the game.
    if (center_wide_menu) {
        return;
    }
    // Only in a race, and only while the interface does not read the display back. The game
    // runs the same pass behind menus that have a 3D scene (the title screen over the world
    // map, the layout cards over the globe, the pre-race page; seen by the user on 2026-11-12),
    // and their pages and frosted panels copy the display picture while they draw: with the
    // interface kept in the HUD pictures they copied the bare scene (the title's artwork lost
    // to the map, cards showing the globe, panels shimmering with the un-resolved frames).
    // There the pass is left alone and DLSS runs as without the prototype. A race is told as
    // GT7-UW tells it, by its HUD's track and course maps, seen in one of the last two frames
    // (menus that draw a course map pass for one, hence the second rule); a read of the display
    // keeps the prototype off for half a second. SHADGT_DLSS_TEMPORAL_MENUS=1: every frame with
    // the pass.
    // Since the same day those frames are taken another way (temporal.mirror): the game's
    // pictures are left as it draws them, so what it reads back is its own, and the tone mapping
    // and the HUD are drawn a second time beside them for DLSS (Draw). That costs a record more
    // a HUD draw, which is why a race keeps the first way. SHADGT_DLSS_TEMPORAL_MIRROR=0: such
    // frames are left to the game as before; =2: every frame goes this way, races too.
    static const bool menus_too = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_MENUS");
        return env && env[0] == '1';
    }();
    const bool race_hud =
        temporal.race_hud_frame != ~u64{0} && frame - temporal.race_hud_frame <= 2;
    const bool read_back =
        temporal.display_read_frame != ~u64{0} && frame - temporal.display_read_frame <= 30;
    const bool race = race_hud && !read_back;
    if (race != temporal.race && temporal.race_changes++ < 32) {
        LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: frame {}: {}", frame,
                    race ? "a race's HUD and no read of the display, the temporal pass is taken"
                    : read_back ? "the interface reads the display back, the temporal pass is "
                                  "left to the game"
                                : "no race's HUD, the temporal pass is left to the game");
    }
    temporal.race = race;
    static const int mirror_mode = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_MIRROR");
        return env && env[0] >= '0' && env[0] <= '2' ? env[0] - '0' : 0;
    }();
    // 2026-11-12: three records a HUD draw took the main menu from 60 to 57 frames a second,
    // which a G-SYNC screen shows as flicker. Only where it is needed, then: while the interface
    // reads the display back, and in a scene's first half second (a page that keeps a copy of
    // the display, as the title screen's artwork, must find it whole in its first frame).
    // Elsewhere the HUD stays out of the display, its record over white run in place outside a
    // race (a menu's pieces share one scratch picture). Page Down forces one way (ryty_upscale.h).
    //
    // Measured the same day on the title screen: even so, drawing the interface beside the game's
    // costs the GPU about 3.4 ms a frame there (it alternates ~50 times a frame between a scratch
    // picture and the display, and each time the GPU must drain before the scratch is drawn
    // again): 46 frames a second instead of 60. The quick way chosen by the user: outside a race,
    // where the interface reads the display back or a scene has just started, the pass is left to
    // the game (classic DLSS there; the title screen's 3D map is hidden behind its artwork
    // anyway). A race keeps the frames left as drawn while its HUD reads the display back (a
    // race is held by the game's own pace, the cost does not show there). SHADGT_DLSS_TEMPORAL_
    // MIRROR=1: such menu frames left as drawn and drawn beside (the way before), =2 every frame.
    if (temporal.seen_frame == ~u64{0} || temporal.seen_frame + 1 < frame) {
        temporal.run_start = frame;
    }
    temporal.seen_frame = frame;
    const bool fresh = frame - temporal.run_start < 30;
    const u32 hud_mode = RytyUpscale::TemporalHudMode().load(std::memory_order_relaxed);
    const bool mirror =
        hud_mode == 1 ||
        (hud_mode == 0 && !menus_too &&
         (mirror_mode == 2 || (mirror_mode == 1 && (read_back || fresh)) ||
          (mirror_mode == 0 && race_hud && read_back)));
    // Menus (no race HUD), since the same day: the interface is not split off; it stays in the
    // display DLSS gets, drawn shifted by the frame's jitter like the scene (Draw; Home switches
    // it). The game's pages read their display as the game drew it, and no record is added: the
    // menus cost what the classic DLSS costs (the title screen held 60 frames a second only that
    // way; with the interface drawn apart it fell to 45, whatever the way). Animated interface
    // pieces may leave trails, since they carry the scene's motion.
    // SHADGT_DLSS_TEMPORAL_MENU_CLASSIC=1: classic DLSS where a menu reads its display back (the
    // quick way of earlier the same day).
    static const bool menu_classic = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_MENU_CLASSIC");
        return env && env[0] == '1';
    }();
    // Not with GT7-UW's wide screen (RytyDisplayAspect): there the menus' interface is split off
    // in the black and white HUD pictures and laid over DLSS's picture, where a jitter shift
    // would only make it shake (and its record over white is not shifted).
    const bool through = !menu_classic && hud_mode == 0 && !menus_too &&
                         mirror_mode == 0 && !race_hud && RytyDisplayAspect() <= 0.0f;
    if (through) {
        temporal.through_frame = frame;
    }
    if (through != temporal.through && temporal.through_changes++ < 64) {
        LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: frame {}: {}", frame,
                    through ? "a menu: its interface goes through DLSS"
                            : "a race's HUD: drawn apart at twice the size");
    }
    temporal.through = through;
    const bool left = menu_classic && hud_mode == 0 && !menus_too &&
                      mirror_mode == 0 && !race_hud && (read_back || fresh);
    if (left != temporal.left && temporal.left_changes++ < 64) {
        LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: frame {}: {}", frame,
                    !left ? "the temporal pass is taken"
                    : read_back
                        ? "the interface reads the display back: classic DLSS for this frame"
                        : "a scene has just started: classic DLSS for this frame");
    }
    temporal.left = left;
    temporal.white_inline = hud_mode == 2 || (hud_mode == 0 && !race_hud);
    static bool mirror_logged = false;
    static u32 mirror_changes = 0;
    if (mirror != mirror_logged && mirror_changes++ < 32) {
        LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: frame {}: {} ({} frames drawn beside so far)",
                    frame,
                    mirror ? "the frame is left as the game draws it and drawn beside for DLSS"
                           : "the pass's result is replaced in place",
                    temporal.mirrored);
    }
    mirror_logged = mirror;
    if (left) {
        return;
    }
    const auto refuse = [&](const char* why) {
        if (temporal.refused++ < 8) {
            LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: frame {}: the temporal pass is not used: {}",
                        frame, why);
        }
    };
    const Native::ImageEntry* out = targets.colors[1];
    if (!out) {
        refuse("no second colour target");
        return;
    }
    const Native::ImageEntry* depth = nullptr;
    const Native::ImageEntry* motion = nullptr;
    const Native::ImageEntry* color = nullptr;
    for (const auto* entry : b.sampled) {
        // (Single-sample only: DLSS takes a 2D view; the PS4 Pro mode's depth has 2 samples.)
        if (!entry || entry->info.num_samples != 1 ||
            entry->info.size.width != out->info.size.width ||
            entry->info.size.height != out->info.size.height) {
            continue;
        }
        if (entry->info.props.is_depth) {
            depth = entry;
        } else if (entry->info.pixel_format == vk::Format::eR16G16Sfloat) {
            motion = entry;
        } else if (entry != out && entry != targets.colors[0] &&
                   entry->image->Desc().format == out->image->Desc().format) {
            color = entry;
        }
    }
    if (!depth || !motion) {
        refuse("no depth or no RG16F motion picture of the result's size among its textures");
        return;
    }
    // The constants: the stage's first guest buffer (128 bytes of floats).
    std::array<float, 24> c{};
    bool read = false;
    for (const auto& desc : fs->buffers) {
        if (desc.IsSpecial()) {
            continue;
        }
        const auto vsharp = desc.GetSharp(*fs);
        const u64 base = vsharp.base_address;
        read = base != 0 && vsharp.GetSize() >= sizeof(c) &&
               Core::RytyMemory::GuardedCopy(c.data(), reinterpret_cast<const void*>(base),
                                             sizeof(c));
        break;
    }
    const float width = static_cast<float>(out->info.size.width);
    const float height = static_cast<float>(out->info.size.height);
    const float jitter_x = -c[14] * c[20];
    const float jitter_y = -c[15] * c[21];
    if (!read || !std::isfinite(jitter_x) || !std::isfinite(jitter_y) ||
        std::abs(jitter_x) > 1.0f || std::abs(jitter_y) > 1.0f || c[14] == 0.0f || c[15] == 0.0f ||
        std::abs(c[14]) > width || std::abs(c[15]) > height) {
        refuse("its constants are unreadable or not the ones measured");
        return;
    }
    if (!color) {
        refuse("no colour picture of the result's format to replace it with");
        return;
    }
    // From here the result is replaced: only then are the frame's jitter and pictures handed to
    // DLSS (a resolved picture given with a jitter would be shifted back and forth by DLSS).
    if (temporal.frame != frame) {
        temporal.reset = temporal.frame + 1 != frame;
    }
    temporal.depth = depth;
    temporal.result = out;
    temporal.motion = motion;
    temporal.frame = frame;
    temporal.jitter[0] = jitter_x;
    temporal.jitter[1] = jitter_y;
    // motion * (c14, c15) = current - previous position in pixels; DLSS wants the opposite.
    temporal.mvec_scale[0] = -c[14] / width;
    temporal.mvec_scale[1] = -c[15] / height;
    if (temporal.seen++ < 4) {
        LOG_WARNING(Render_Vulkan,
                    "DLSS-GT7-001: frame {}: temporal pass, depth {:#x} motion {:#x} colour {:#x} "
                    "-> {:#x} {}x{}, c14 {} c15 {}, jitter {:.4f},{:.4f} px{}",
                    frame, depth->info.guest_address, motion->info.guest_address,
                    color->info.guest_address, out->info.guest_address, out->info.size.width,
                    out->info.size.height, c[14], c[15], jitter_x, jitter_y,
                    temporal.reset ? ", after a frame without one" : "");
    }
    // The game's bloom and exposure passes read the pass's result right after it, at a quarter
    // of its size and less: they keep the game's resolved picture (steady from frame to frame;
    // on the un-resolved one the highlights of car bodies flickered, seen by the user on
    // 2026-11-11), and the result is replaced before the first draw into a display buffer, which
    // is the tone mapping (DLSS-GT7-003, Draw). SHADGT_DLSS_TEMPORAL_BLOOM=1: before the next draw
    // into the result too, as until 2026-11-13; =0: replaced at once.
    static const bool late = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_BLOOM");
        return !(env && env[0] == '0');
    }();
    temporal.mirror = mirror;
    if (mirror) {
        temporal.mirror_frame = frame;
    }
    temporal.pending_color = color;
    temporal.pending_out = out;
    temporal.raw_result_frame = ~u64{0}; // DLSS-GT7-003: a new pass, a new copy (two in a frame)
    if (!late && !mirror) {
        ApplyTemporalReplace();
    }
}

bool NativeRenderer::TemporalKeepsResolved() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_BLOOM");
        return !(env && (env[0] == '0' || env[0] == '1'));
    }();
    return on;
}

void NativeRenderer::CopyPicture(const Native::ImageEntry& from, const Native::ImageEntry& to) {
    Stream& s = Begin();
    GlobalBarrier();
    const vk::ImageSubresourceLayers layers{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                            .mipLevel = 0,
                                            .baseArrayLayer = 0,
                                            .layerCount = 1};
    const vk::ImageCopy copy{
        .srcSubresource = layers,
        .dstSubresource = layers,
        .extent{to.info.size.width, to.info.size.height, 1},
    };
    CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(from.image->NativeHandle())},
                            vk::ImageLayout::eGeneral,
                            vk::Image{Handle<VkImage_T>(to.image->NativeHandle())},
                            vk::ImageLayout::eGeneral, copy);
    s.buffers_written = true;
    ++s.commands;
}

// FIX-SGT-063: neither a CPU recording scope nor an unsubmitted list has a completed GPU tick.
void NativeRenderer::NoteTemporalRead(const Display& display, u64 tick) {
    if (std::ranges::none_of(display.temporal_images, [](const auto& image) { return bool(image); })) {
        return;
    }
    std::scoped_lock lock{temporal_read_mutex};
    for (const auto& image : display.temporal_images) {
        if (image) image->presenter_tick = std::max(image->presenter_tick, tick);
    }
}

void NativeRenderer::RetireTemporalPicture(std::shared_ptr<TemporalScratchImage>& slot) {
    auto& retired = temporal.retired.emplace_back();
    retired.picture = std::move(slot);
}

void NativeRenderer::SealTemporalPictures(u64 tick) {
    // Unsealed images form a suffix. A later splice must never extend a sealed lifetime.
    for (auto it = temporal.retired.rbegin(); it != temporal.retired.rend() && !it->native_tick; ++it) {
        it->native_tick = tick;
    }
}

void NativeRenderer::ReleaseTemporalPicture(std::shared_ptr<TemporalScratchImage>& picture) {
    if (!picture) return;
    {
        std::scoped_lock lock{views_mutex};
        const auto found = views.find(picture.get());
        if (found != views.end()) {
            for (const auto& record : found->second) {
                Native::DeadHandles::Note(static_cast<VkImageView>(*record.view));
            }
            views.erase(found);
        }
    }
    picture.reset();
}

bool NativeRenderer::TemporalRetirementEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL_RETIRE");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

void NativeRenderer::CollectTemporalPictures(u64 completed) {
    if (!TemporalRetirementEnabled() || temporal.retired.empty()) return;
    // While an unpublished Display exists it owns a reference. After its last reference drops
    // this lock makes its submitted tick visible without relying on use_count for ordering.
    std::scoped_lock read_lock{temporal_read_mutex};
    std::erase_if(temporal.retired, [&](RetiredTemporalPicture& item) {
        if (!item.native_tick || item.native_tick > completed || item.picture.use_count() != 1 ||
            item.picture->presenter_tick > completed) {
            return false;
        }
        ReleaseTemporalPicture(item.picture);
        return true;
    });
}

void NativeRenderer::ClearTemporalPictures() {
    // The scheduler has finished and the presenter no longer records commands.
    for (auto& [address, layer] : hud_layers) {
        ReleaseTemporalPicture(layer.black);
        ReleaseTemporalPicture(layer.white);
        for (auto& image : layer.dialog) {
            ReleaseTemporalPicture(image);
        }
        for (auto& coefficients : layer.map_coefficients) {
            ReleaseTemporalPicture(coefficients);
        }
    }
    for (auto& slot : temporal.ui_scene) ReleaseTemporalPicture(slot);
    ReleaseTemporalPicture(temporal.kept);
    ReleaseTemporalPicture(temporal.raw_display);
    ReleaseTemporalPicture(temporal.raw_result);
    for (auto& item : temporal.retired) ReleaseTemporalPicture(item.picture);
    temporal.retired.clear();
}

Native::ImageEntry* NativeRenderer::TemporalPicture(std::shared_ptr<TemporalScratchImage>& slot,
                                                    const Native::ImageEntry& like,
                                                    vk::Extent2D size) {
    if (size.width == 0 || size.height == 0) {
        size = vk::Extent2D{like.info.size.width, like.info.size.height};
    }
    if (slot && (slot->info.size.width != size.width || slot->info.size.height != size.height ||
                 slot->image->Desc().format != like.image->Desc().format)) {
        RetireTemporalPicture(slot);
    }
    if (!slot) {
        slot = MakeHudPicture(like, size);
    }
    return slot.get();
}

bool NativeRenderer::TemporalSwapIn() {
    if (temporal.swapped_out) {
        return true;
    }
    const Native::ImageEntry* color = temporal.pending_color;
    const Native::ImageEntry* out = temporal.pending_out;
    if (!color || !out || !TemporalPicture(temporal.kept, *out)) {
        return false;
    }
    CopyPicture(*out, *temporal.kept);
    CopyPicture(*color, *out);
    temporal.swapped_out = out;
    return true;
}

void NativeRenderer::TemporalSwapOut() {
    const Native::ImageEntry* out = std::exchange(temporal.swapped_out, nullptr);
    if (!out || !temporal.kept) {
        return;
    }
    CopyPicture(*temporal.kept, *out);
    Written(out);
    // The tone mapping drawn again for the game (Draw, a frame left as the game draws it) reads
    // the result right after this copy, past the draw's own barrier decision.
    GlobalBarrier();
}

void NativeRenderer::ApplyTemporalReplace() {
    const Native::ImageEntry* color = std::exchange(temporal.pending_color, nullptr);
    const Native::ImageEntry* out = std::exchange(temporal.pending_out, nullptr);
    if (!color || !out) {
        return;
    }
    Stream& s = Begin();
    GlobalBarrier();
    const vk::ImageSubresourceLayers layers{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                            .mipLevel = 0,
                                            .baseArrayLayer = 0,
                                            .layerCount = 1};
    const vk::ImageCopy copy{
        .srcSubresource = layers,
        .dstSubresource = layers,
        .extent{out->info.size.width, out->info.size.height, 1},
    };
    const vk::Image src_image{Handle<VkImage_T>(color->image->NativeHandle())};
    const vk::Image dst_image{Handle<VkImage_T>(out->image->NativeHandle())};
    CmdBuf{s.cmd}.copyImage(src_image, vk::ImageLayout::eGeneral, dst_image,
                            vk::ImageLayout::eGeneral, copy);
    Written(out);
    s.buffers_written = true;
    ++s.commands;
    ++temporal.replaced;
    temporal.replaced_frame = frame;
}

} // namespace Vulkan
