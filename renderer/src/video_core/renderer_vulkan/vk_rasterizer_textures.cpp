// REFACTOR-SGT-308: Rasterizer's texture binding and layouts, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


void Rasterizer::LogInvalidTextureContext(const Shader::Info& stage, u32 sharp_offset) {
    // This compute shader supplies several live UI textures. Capture its bad descriptor
    // inputs in normal-speed runs too; the Khronos layer makes GT Sport too slow to inspect.
    const bool trace_gt_sport_ui = stage.pgm_hash == 0xaa3822a3;
    if ((!EmulatorSettings.IsVkValidationEnabled() && !trace_gt_sport_ui) ||
        invalid_texture_context_count >= (trace_gt_sport_ui ? 4 : 16)) {
        return;
    }
    ++invalid_texture_context_count;
    const auto words =
        std::span{stage.flattened_ud_buf.data(),
                  std::min<size_t>(stage.flattened_ud_buf.size(), trace_gt_sport_ui ? 96 : 256)};
    LOG_WARNING(Render_Vulkan, "Invalid T# context shader={}_{:#x} flatbuf[0:{}]={:08x}",
                stage.hw_stage, stage.pgm_hash, words.size(), fmt::join(words, " "));
    const auto sharp_begin = sharp_offset > 16 ? sharp_offset - 16 : 0;
    const auto sharp_end = std::min<size_t>(stage.flattened_ud_buf.size(), sharp_offset + 8);
    if (sharp_begin < sharp_end) {
        const auto sharp_words =
            std::span{stage.flattened_ud_buf.data() + sharp_begin, sharp_end - sharp_begin};
        LOG_WARNING(Render_Vulkan, "Invalid T# table flatbuf[{}:{}]={:08x}", sharp_begin, sharp_end,
                    fmt::join(sharp_words, " "));
    }
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& resource = stage.buffers[index];
        if (resource.IsSpecial()) {
            continue;
        }
        const auto buffer = resource.GetSharp(stage);
        const u64 size = buffer.GetSize();
        const u64 checked_size = std::min<u64>(size, 4_KB);
        const bool gpu_modified =
            buffer.base_address != 0 && checked_size != 0 &&
            buffer_cache.IsRegionGpuModified(buffer.base_address, checked_size);
        LOG_WARNING(Render_Vulkan,
                    "Invalid T# buffer context shader={}_{:#x} buffer={} address={:#x} "
                    "size={:#x} checked_size={:#x} gpu_modified={} written={}",
                    stage.hw_stage, stage.pgm_hash, index, u64(buffer.base_address), size,
                    checked_size, gpu_modified, resource.is_written);
    }
}

// DIAG-031: where each dword of a rejected T# came from: its flat buffer slot, the guest address
// the SRT walker read it from, that address's value now, and whether the GPU has written it.
template <typename Fetch>
static void LogRejectedSharpSource(const Shader::Info& stage, const Fetch& fetch, u32 image,
                                   VideoCore::BufferCache& buffer_cache) {
    static std::atomic<u32> logged{};
    if (++logged > 30) {
        return;
    }
    std::string dwords;
    for (u32 i = 0; i < fetch.offsets.size(); ++i) {
        const bool single = fetch.summary == Fetch::Summary::SingleLoad;
        if (!single && !((fetch.load_mask >> i) & 1)) {
            dwords += fmt::format(" imm={:08x}", fetch.immediates[i]);
            continue;
        }
        const u32 off = single ? u32(fetch.offsets[0]) + i : u32(fetch.offsets[i]);
        const u64 src = off < stage.flattened_ud_src.size() ? stage.flattened_ud_src[off] : 0;
        dwords += fmt::format(" [{}]={:08x}{}", off,
                              off < stage.flattened_ud_buf.size() ? stage.flattened_ud_buf[off] : 0,
                              src ? fmt::format("@{:#x} now {:08x} gpu={}", src,
                                                *reinterpret_cast<const u32*>(src),
                                                buffer_cache.IsRegionGpuModified(src, 4))
                                  : std::string(" (user data)"));
    }
    LOG_WARNING(Render_Vulkan,
                "DIAG-031: rejected T# {} of {}_{:#x}: fetch summary {} mask {:#x}:{}", image,
                stage.hw_stage, stage.pgm_hash, u32(fetch.summary), fetch.load_mask, dwords);
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = ctx->image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;

    // PERF-121: stages fill image_bindings one after the other, so bound_textures can point at
    // their descriptions instead of copying them.
    u32 num_images = ctx->image_binding_base;
    const u32 first_binding = num_images;
    static const bool decode_once = Common::PerfFeatureEnabled(54);
    if (decode_once && ctx->decoded_tsharps.empty()) {
        ctx->decoded_tsharps.resize(4096);
    }
    if (const u64 epoch = tsharp_epoch.load(std::memory_order_acquire); epoch != ctx->decoded_epoch) {
        // FIX-046: memory was unmapped; T#s are checked against the mappings again.
        ctx->decoded_epoch = epoch;
        for (auto& entry : ctx->decoded_tsharps) {
            entry.valid = false;
        }
    }
    std::optional<Common::PhaseTimer> pass1_timer{std::in_place, Common::Phase::TexPass1};
#ifndef NDEBUG
    u64 stage_tex_hash = 0xcbf29ce484222325ULL ^ u64(stage.pgm_hash); // DIAG-120
#endif
    // PERF-123: the stage reads the same T#s as in its previous draw and no image was registered
    // or unregistered since: the bindings found then are bound again without decoding or lookups.
    static const bool stage_memo_enabled = [] {
        const char* env = std::getenv("SHADGT_STAGE_IMAGE_MEMO");
        return Common::PerfFeatureEnabled(123) && (!env || env[0] != '0');
    }();
    auto& stage_memo = ctx->stage_image_memos[u32(stage.hw_stage) & 7];
    u64 memo_hash = 0;
    const u64 memo_generation = texture_cache.RegistryGeneration();
    const u64 memo_epoch = ctx->decoded_epoch;
    bool memo_hit = false;
    if (stage_memo_enabled && decode_once && !stage.images.empty()) {
        memo_hash = 0xcbf29ce484222325ULL;
        for (const auto& image_desc : stage.images) {
            const auto tsharp = image_desc.GetSharp(stage);
            std::array<u32, 8> words;
            std::memcpy(words.data(), &tsharp, sizeof(words));
            const u8 flags = u8(image_desc.is_depth) | u8(image_desc.is_written) << 1 |
                             u8(image_desc.is_array) << 2;
            memo_hash = (memo_hash ^ XXH3_64bits(words.data(), sizeof(words)) ^ flags) *
                        0x100000001b3ULL;
        }
        memo_hit = stage_memo.valid && stage_memo.stage == &stage &&
                   stage_memo.hash == memo_hash && stage_memo.generation == memo_generation &&
                   stage_memo.epoch == memo_epoch &&
                   num_images + stage_memo.bindings.size() <= ctx->image_bindings.size();
    }
    static std::atomic<u64> memo_hits{}, memo_misses{};
    if (memo_hit) {
        if (const u64 n = ++memo_hits; n % 200000 == 0) {
            LOG_WARNING(Render_Vulkan, "PERF-123: {} stage image sets reused, {} looked up", n,
                        memo_misses.load());
        }
        for (const auto& cached : stage_memo.bindings) {
            auto& entry = ctx->image_bindings[num_images++];
            entry.image_id = cached.image_id;
            std::construct_at(&entry.desc, cached.desc);
            if (cached.image_id) {
                auto& image = texture_cache.GetImage(cached.image_id);
                if (image.binding.is_bound) {
                    image.binding.force_general |=
                        cached.desc.type == VideoCore::TextureCache::BindingType::Storage;
                }
                image.binding.is_bound = 1u;
                texture_cache.NoteImageUsed(cached.image_id);
            }
        }
        image_descriptor_array_sizes.assign(stage_memo.array_sizes.begin(),
                                            stage_memo.array_sizes.end());
    } else if (memo_hash != 0) {
        ++memo_misses;
    }
    for (const auto& image_desc :
         memo_hit ? std::span<const Shader::ImageResource>{}
                  : std::span<const Shader::ImageResource>{stage.images.data(),
                                                           stage.images.size()}) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        // PERF-042: a T# decoded before skips the checks and the decode below.
        DecodedTsharp* decoded = nullptr;
        bool decoded_hit = false;
        if (decode_once) {
            std::array<u32, 8> words;
            std::memcpy(words.data(), &tsharp, sizeof(words));
            const u8 flags = u8(image_desc.is_depth) | u8(image_desc.is_written) << 1 |
                             u8(image_desc.is_array) << 2;
            u64 hash = XXH3_64bits(words.data(), sizeof(words));
            hash ^= u64(flags) * 0x9E3779B97F4A7C15ull;
#ifndef NDEBUG
            stage_tex_hash = (stage_tex_hash ^ hash) * 0x100000001b3ULL; // DIAG-120
#endif
            decoded = &ctx->decoded_tsharps[hash & (ctx->decoded_tsharps.size() - 1)];
            decoded_hit = decoded->valid && decoded->flags == flags && decoded->sharp == words;
            if (!decoded_hit) {
                decoded->valid = false;
                decoded->sharp = words;
                decoded->flags = flags;
                decoded->find_memo = {};
            }
        }
        const auto bind_null_image = [&] {
            const u32 array_size =
                ForEachImageDescriptorBinding(stage, image_desc, [&](bool is_written) {
                    auto& [image_id, desc] = ctx->image_bindings[num_images++];
                    image_id = {};
                    desc = {};
                    // Preserve every compiled mip slot and its sampled/storage type when
                    // rejecting the guest descriptor, including reused scratch entries.
                    desc.type = is_written ? VideoCore::TextureCache::BindingType::Storage
                                           : VideoCore::TextureCache::BindingType::Texture;
                });
            image_descriptor_array_sizes.push_back(array_size);
        };
        if (!decoded_hit &&
            (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid)) {
            bind_null_image();
            continue;
        }

        if (!decoded_hit && !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}, shader={}_{:#x}, sharp_offset={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt), stage.hw_stage, stage.pgm_hash,
                        image_desc.sharp_fetch.offsets[0]);
            LogInvalidTextureContext(stage, image_desc.sharp_fetch.offsets[0]);
            LogRejectedSharpSource(stage, image_desc.sharp_fetch, num_images, buffer_cache);
            bind_null_image();
            continue;
        }

        if (!decoded_hit &&
            LiverpoolToVK::TrySurfaceFormat(data_fmt, num_fmt) == vk::Format::eUndefined) {
            LOG_WARNING(Render_Vulkan,
                        "Binding null image for unsupported T# format data={} number={} "
                        "address={:#x} shader={}_{:#x}",
                        static_cast<u32>(data_fmt), static_cast<u32>(num_fmt), tsharp.Address(),
                        stage.hw_stage, stage.pgm_hash);
            bind_null_image();
            continue;
        }

        if (!decoded_hit) {
            constexpr auto sampled = vk::FormatFeatureFlagBits2::eSampledImage;
            const auto format = instance.GetSupportedFormat(
                LiverpoolToVK::TrySurfaceFormat(data_fmt, num_fmt), sampled);
            if (!instance.IsFormatSupported(format, sampled)) {
                static std::atomic<u64> rejected{};
                if (const auto count = ++rejected; count <= 20 || count % 1000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "Binding null image for device-unsupported sampled format {} "
                                "address={:#x} shader={}_{:#x} sharp_offset={}",
                                vk::to_string(format), tsharp.Address(), stage.hw_stage,
                                stage.pgm_hash, image_desc.sharp_fetch.offsets[0]);
                }
                bind_null_image();
                continue;
            }
        }

        const auto geometry_error =
            decoded_hit ? VideoCore::ImageDescriptorGeometryError::None
                        : VideoCore::CheckImageDescriptorGeometry(tsharp, instance.GetImageLimits());
        if (geometry_error != VideoCore::ImageDescriptorGeometryError::None) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# geometry={} address={:#x} type={} "
                        "extent={}x{}x{} pitch={} layers={} levels={} base_level={} samples={} "
                        "data_format={} num_format={} shader={}_{:#x} sharp_offset={}",
                        magic_enum::enum_name(geometry_error), tsharp.Address(),
                        AmdGpu::NameOf(tsharp.GetType()), tsharp.width + 1, tsharp.height + 1,
                        tsharp.depth + 1, tsharp.Pitch(), tsharp.NumLayers(), tsharp.NumLevels(),
                        tsharp.base_level, tsharp.NumSamples(), static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt), stage.hw_stage, stage.pgm_hash,
                        image_desc.sharp_fetch.offsets[0]);
            LogInvalidTextureContext(stage, image_desc.sharp_fetch.offsets[0]);
            bind_null_image();
            continue;
        }

        if (ShouldTraceCrashPage(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan,
                        "Crash-page T# shader={}_{:#x} address={:#x} type={} extent={}x{}x{} "
                        "pitch={} layers={} levels={} tiling={} data_format={} num_format={} "
                        "written={} sharp_offset={}",
                        stage.hw_stage, stage.pgm_hash, tsharp.Address(),
                        AmdGpu::NameOf(tsharp.GetType()), tsharp.width + 1, tsharp.height + 1,
                        tsharp.depth + 1, tsharp.Pitch(), tsharp.NumLayers(), tsharp.NumLevels(),
                        u32(tsharp.tiling_index), static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt), image_desc.is_written,
                        image_desc.sharp_fetch.offsets[0]);
        }
        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        if (!decoded_hit) {
            // FIX-046: the image must start inside the guest address space. A garbage T# of
            // GT Sport's grass compute shader 0xaa3822a3 with base 0xa000 passed the checks
            // above (they only bound the address to 40 bits), and tracking its 4 MB stopped the
            // emulator (Protect: "addr 0xa000 out of bounds", October 9 22:03). Like the
            // rejections above, the binding becomes a null image. Checked when a T# is first
            // decoded.
            const VideoCore::TextureCache::ImageDesc checked{tsharp, image_desc};
            const auto& info = checked.info;
            // FIX-081: GT Sport's grass compute shader 0xaa3822a3 reads the T# at flattened
            // offset 109 from data that is mostly floats when the texture is not used (addresses
            // like 0x3f80000000 and 0xbf80000000 are the bits of 1.0f and -1.0f). Creating and
            // detiling those images reset the GPU ("device lost") in races, past every geometry
            // check. From that slot only an image the game already made (a render target, a
            // texture another draw uploaded) is used; anything else becomes a null image.
            if (stage.pgm_hash == 0xaa3822a3 && image_desc.sharp_fetch.offsets[0] == 109 &&
                !texture_cache.AnyImageInRegion(info.guest_address, 1)) {
                static std::atomic<u32> skipped{};
                if (const u32 n = ++skipped; n <= 10 || n % 5000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-081: grass T# {} at {:#x} is not an existing image; bound "
                                "as a null image",
                                n, info.guest_address);
                }
                bind_null_image();
                continue;
            }
            if (!IsMappedStart(info.guest_address)) {
                static std::atomic<u32> rejected{};
                if (const u32 n = ++rejected; n <= 20 || n % 1000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-046: rejecting T# {} at {:#x}+{:#x} outside the guest address "
                                "space, shader={}_{:#x}, sharp_offset={}",
                                n, info.guest_address, info.guest_size, stage.hw_stage,
                                stage.pgm_hash, image_desc.sharp_fetch.offsets[0]);
                }
                bind_null_image();
                continue;
            }
            if (decoded) {
                std::construct_at(&decoded->desc, checked);
                decoded->valid = true;
            }
        }
        for (auto i = 0; i < num_bindings; i++) {
            auto& [image_id, desc] = ctx->image_bindings[num_images++];
            if (decoded) {
                std::construct_at(&desc, decoded->desc);
            } else {
                std::construct_at(&desc, tsharp, image_desc);
            }

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            {
                Common::PhaseTimer find_timer{Common::Phase::TexFindImage};
                // PERF-114: a decoded T# with one plain binding looks its image up through a memo.
                if (decoded && num_bindings == 1 &&
                    mip_fallback_mode == Shader::MipStorageFallbackMode::None) {
                    image_id = texture_cache.FindImageMemo(desc, decoded->find_memo);
                } else {
                    image_id = texture_cache.FindImage(desc);
                }
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
            // DIAG-139 (SHADGT_DIAG_FROSTED=1): the pictures GT Sport's frosted glass
            // (ps 0x90b5dcdd) reads, a few times a second.
            static const bool diag_frosted = [] {
                const char* env = Common::DiagEnv("SHADGT_DIAG_FROSTED");
                return env && env[0] == '1';
            }();
            if (diag_frosted && ((stage.pgm_hash & 0xffffffff) == 0x90b5dcdd || t_frosted_rt ||
                                 (image->info.guest_address == 0x1009bc0000 && RytyGtsInRace()))) {
                static auto last = std::chrono::steady_clock::now();
                static u32 in_window = 0;
                const auto now = std::chrono::steady_clock::now();
                if (now - last > std::chrono::milliseconds(250)) {
                    last = now;
                    in_window = 0;
                }
                if (RytyGtsInRace() || in_window++ < 4) {
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-139: frame {} ps {:#x} reads image {} at {:#x} {}x{} fmt {} "
                                "tile {} flags {:#x} contents {} race {}{}",
                                g_prepared_frames.load(std::memory_order_relaxed),
                                stage.pgm_hash & 0xffffffff, image_id.index,
                                image->info.guest_address, image->info.size.width,
                                image->info.size.height, u32(image->info.pixel_format),
                                u32(image->info.tile_mode), u32(image->flags),
                                image->contents_version, RytyGtsInRace(),
                                t_frosted_rt ? " (into the bar's blur)" : "");
                }
            }
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    pass1_timer.reset();
    if (stage_memo_enabled && memo_hash != 0 && !memo_hit) {
        // PERF-123: kept when no image was (un)registered while looking them up.
        stage_memo.valid = texture_cache.RegistryGeneration() == memo_generation;
        stage_memo.stage = &stage;
        stage_memo.hash = memo_hash;
        stage_memo.generation = memo_generation;
        stage_memo.epoch = memo_epoch;
        stage_memo.bindings.assign(ctx->image_bindings.begin() + first_binding,
                                   ctx->image_bindings.begin() + num_images);
        stage_memo.array_sizes.assign(image_descriptor_array_sizes.begin(),
                                      image_descriptor_array_sizes.end());
    }
#ifndef NDEBUG
    {
        // DIAG-120: how often a stage binds exactly the T#s it bound in the previous draw.
        static std::array<u64, 8> last_hash{};
        static u64 same = 0, total = 0;
        static auto since = std::chrono::steady_clock::now();
        auto& last = last_hash[u32(stage.hw_stage) & 7];
        same += last == stage_tex_hash;
        ++total;
        last = stage_tex_hash;
        if (const auto now = std::chrono::steady_clock::now();
            now - since >= std::chrono::seconds{2}) {
            LOG_WARNING(Render_Vulkan, "DIAG-120: texture sets in 2 s: {} of {} same as the "
                        "stage's previous draw", same, total);
            same = total = 0;
            since = now;
        }
    }
#endif
    // Second pass to re-bind images that were updated after binding
    for (u32 i = first_binding; i < num_images; ++i) {
        auto& [image_id, desc] = ctx->image_bindings[i];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            if (DiagHistoryEnabled()) {
                ctx->diag_empty_bindings += fmt::format(" | EMPTY img {} of {:#x}", i, stage.pgm_hash);
            }
            ctx->image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                image_id = texture_cache.FindImage(desc);
            }

            ctx->bound_images.emplace_back(image_id);
            if (is_storage) {
                ctx->diag_storage_images.push_back(image_id);
            }

            auto& image = texture_cache.GetImage(image_id);
            // FIX-152 (diagnosis): SHADGT_FRAME_DUMP_ALL_TEXTURES=1 dumps uploaded ones too.
            static const bool dump_all = [] {
                const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_ALL_TEXTURES");
                return env && env[0] == '1';
            }();
            if (frame_dump_collecting && !is_storage &&
                (VideoCore::FullFrameDump() || dump_all || True(image.flags & VideoCore::ImageFlagBits::GpuModified))) {
                auto key = FrameDumpTextureKey(desc.info); // NAT-123
                if (std::ranges::find(frame_dump_textures, key,
                                      [](const auto& t) { return std::get<0>(t); }) ==
                    frame_dump_textures.end()) {
                    frame_dump_textures.emplace_back(std::move(key), image_id, image.image_uid);
                }
            }
            std::optional<Common::PhaseTimer> part_timer{std::in_place, Common::Phase::TexView};
            auto& image_view = texture_cache.FindTexture(image_id, desc);
            part_timer.emplace(Common::Phase::TexTransit);
            const auto binding = image.binding;

            if (binding.is_target && image.info.props.is_depth) {
                const bool depth_write = ctx->db_desc.second.view_info.is_storage;
                const bool stencil_write = image.info.props.has_stencil &&
                                           liverpool->DrawRegs().depth_control.stencil_enable &&
                                           !depth_write;
                const auto layout =
                    DepthAttachmentLayout(image.info.props.has_stencil, depth_write, stencil_write,
                                          true, instance.IsAttachmentFeedbackLoopLayoutSupported());
                ctx->needs_barrier |=
                    runtime.Transit(&image, layout, vk::PipelineStageFlagBits2::eAllGraphics,
                                    vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
            } else if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                // FIX-130: a draw that samples the color target it renders into (a feedback loop)
                // must see what earlier draws wrote to it. Consecutive draws in one rendering pass
                // have no dependency, so their reads raced the earlier writes. GT Sport blurs each
                // frosted-glass panel in two passes into one picture, the second reading what the
                // first wrote; on the race preview the top bar's blur came out dark now and then
                // (on Lance's PC most frames). -DisablePerf 152 leaves it as before.
                static const bool feedback_barrier = Common::PerfFeatureEnabled(152);
                if (feedback_barrier && image.binding.is_target) {
                    scheduler.EndRendering();
                    runtime.FlushBarriers();
                    const vk::MemoryBarrier2 written{
                        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                        vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                         vk::AccessFlagBits2::eColorAttachmentRead |
                                         vk::AccessFlagBits2::eColorAttachmentWrite,
                    };
                    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
                        .memoryBarrierCount = 1,
                        .pMemoryBarriers = &written,
                    });
                }
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    ctx->needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    ctx->needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                }
            } else {
                if (is_storage) {
                    ctx->needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    ctx->needs_barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;

            ctx->image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view,
                                     image.backing->state.layout);
            ctx->bound_textures.emplace_back(ctx->image_infos.size() - 1, image_id, &desc, image.GetImage());
        }
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = first_binding;
    ctx->image_binding_base = num_images;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [_, desc] = ctx->image_bindings[image_binding_idx];
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        ctx->set_write_sets[ctx->set_write_index] =
            u8(Shader::Backend::StageSet(u32(stage.sw_stage))); // SHD-002
        auto& set_write = ctx->set_writes[ctx->set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &ctx->image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    Common::PhaseTimer samplers_timer{Common::Phase::TexSamplers};
    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->DrawRegs().ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}, shader={}_{:#x}, "
                        "sharp_offset={}, min_lod={}, max_lod={}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->DrawRegs().ta_bc_base.Address(), stage.hw_stage, stage.pgm_hash,
                        sampler.sharp_fetch.offsets[0], ssharp.MinLod(), ssharp.MaxLod());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->DrawRegs().ta_bc_base, sampler.is_depth);
        ctx->image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        ctx->set_write_sets[ctx->set_write_index] =
            u8(Shader::Backend::StageSet(u32(stage.sw_stage))); // SHD-002
        auto& set_write = ctx->set_writes[ctx->set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &ctx->image_infos.back();
    }
}

void Rasterizer::RebindTextures(bool is_compute, u32 num_color_targets) {
    const auto refresh_targets = [&](bool gpu_dirty_only) {
        if (is_compute) {
            return;
        }
        for (u32 cb = 0; cb < num_color_targets; ++cb) {
            auto& [image_id, desc] = ctx->cb_descs[cb];
            if (!image_id) {
                continue;
            }
            if (texture_cache.GetImage(image_id).binding.needs_rebind) {
                image_id = ctx->bound_images.emplace_back(texture_cache.FindImage(desc));
            }
            auto& image = texture_cache.GetImage(image_id);
            image.binding.is_target = 1u;
            if (!gpu_dirty_only || True(image.flags & VideoCore::ImageFlagBits::GpuDirty)) {
                texture_cache.UpdateImage(image_id);
            }
        }
        auto& [image_id, desc] = ctx->db_desc;
        if (image_id) {
            if (texture_cache.GetImage(image_id).binding.needs_rebind) {
                image_id = ctx->bound_images.emplace_back(texture_cache.FindImage(desc));
            }
            auto& image = texture_cache.GetImage(image_id);
            image.binding.is_target = 1u;
            if (!gpu_dirty_only || True(image.flags & VideoCore::ImageFlagBits::GpuDirty)) {
                texture_cache.UpdateImage(image_id);
            }
        }
    };
    // Target refreshes can export sampled/storage aliases too. Finish them before the final
    // texture refresh sweep, rather than allowing BeginRendering to invalidate a bound image.
    refresh_targets(false);
    // A later stage may expand an image that an earlier stage already bound. Preserve each
    // descriptor's image and range until all image discovery and refresh operations finish.
    for (auto& bound : ctx->bound_textures) {
        const auto old_binding = texture_cache.GetImage(bound.image_id).binding;
        if (old_binding.needs_rebind) {
            bound.image_id = texture_cache.FindImage(*bound.desc);
            auto* image = &texture_cache.GetImage(bound.image_id);
            if (const auto depth_id = texture_cache.GetAssociatedDepth(*image)) {
                bound.image_id = depth_id;
                image = &texture_cache.GetImage(depth_id);
            }
            image->binding.is_target |= old_binding.is_target;
            image->binding.force_general |= old_binding.force_general;
            ctx->bound_images.emplace_back(bound.image_id);
        }
        auto& image = texture_cache.GetImage(bound.image_id);
        image.binding.is_bound = 1u;
        const auto& view = texture_cache.FindTexture(bound.image_id, *bound.desc);
        ctx->image_infos[bound.descriptor_index].imageView = *view.image_view;
        bound.backing_image = image.GetImage();
    }
    // A CPU-dirty alias refreshed later in the sweep can export an earlier bound image and
    // leave it GpuDirty. Consume that arena authority before a pending storage-image write.
    // GpuDirty aliases themselves block competing exports, so this cleanup cannot export
    // another overlapping authoritative image and restart the cycle.
    refresh_targets(true);
    for (auto& bound : ctx->bound_textures) {
        auto& image = texture_cache.GetImage(bound.image_id);
        if (False(image.flags & VideoCore::ImageFlagBits::GpuDirty)) {
            continue;
        }
        const auto& view = texture_cache.FindTexture(bound.image_id, *bound.desc);
        ctx->image_infos[bound.descriptor_index].imageView = *view.image_view;
        bound.backing_image = image.GetImage();
    }
}

void Rasterizer::FinalizeTextureLayouts(RenderState* render_state) {
    const auto& regs = liverpool->DrawRegs();
    for (u32 i = 0; i < ctx->bound_textures.size(); ++i) {
        const auto& bound = ctx->bound_textures[i];
        if (std::ranges::any_of(std::span{ctx->bound_textures.data(), i}, [&](const auto& previous) {
                return previous.image_id == bound.image_id &&
                       previous.backing_image == bound.backing_image;
            })) {
            continue;
        }
        auto& image = texture_cache.GetImage(bound.image_id);
        const auto backing = std::ranges::find_if(image.backing_images, [&](const auto& backing) {
            return backing.image.image == bound.backing_image;
        });
        ASSERT(backing != image.backing_images.end());

        ImageBindingRequirements requirements{
            .is_depth = bool(image.info.props.is_depth),
            .has_stencil = bool(image.info.props.has_stencil),
            .feedback_layout_supported = instance.IsAttachmentFeedbackLoopLayoutSupported(),
            .is_compute = render_state == nullptr,
        };
        for (const auto& other : ctx->bound_textures) {
            if (other.image_id == bound.image_id && other.backing_image == bound.backing_image) {
                requirements.is_storage |=
                    other.desc->type == VideoCore::TextureCache::BindingType::Storage;
            }
        }
        // The image may have separate single- and multi-sample backings. Attachment layout
        // requirements apply only to the physical backing used by the attachment.
        if (render_state && image.GetImage() == bound.backing_image) {
            for (u32 cb = 0; cb < render_state->num_color_attachments; ++cb) {
                requirements.color_attachment |= ctx->cb_descs[cb].image_id == bound.image_id;
            }
            requirements.depth_attachment = ctx->db_desc.first == bound.image_id;
            requirements.depth_write = ctx->db_desc.second.view_info.is_storage ||
                                       render_state->depth_stencil_attachment.depth_clear;
            requirements.stencil_write =
                requirements.has_stencil &&
                (render_state->depth_stencil_attachment.stencil_clear ||
                 (regs.depth_control.stencil_enable && !requirements.depth_write));
        }
        const auto state = FinalImageBindingState(requirements);
        auto* active_backing = image.backing;
        image.backing = &*backing;
        // Every descriptor of this backing must agree over its entire view. A final full-image
        // transition also repairs partial sampled/storage overlaps and attachment promotions.
        ctx->needs_barrier |= runtime.Transit(&image, state.layout, state.stages, state.access);
        image.backing = active_backing;

        for (const auto& other : ctx->bound_textures) {
            if (other.image_id == bound.image_id && other.backing_image == bound.backing_image) {
                ctx->image_infos[other.descriptor_index].imageLayout = state.layout;
            }
        }
        if (requirements.color_attachment) {
            for (u32 cb = 0; cb < render_state->num_color_attachments; ++cb) {
                if (ctx->cb_descs[cb].image_id == bound.image_id) {
                    render_state->color_attachments[cb].image_layout = state.layout;
                }
            }
        }
        if (requirements.depth_attachment) {
            render_state->depth_stencil_attachment.image_layout = state.layout;
        }
    }
}

} // namespace Vulkan
