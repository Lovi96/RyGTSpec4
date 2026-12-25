// FEAT-SGT-511: the several-sample pictures behind the mirror of GT7's wet roads (smooth_mirror.h).
#include <bit>
#include "common/game_title.h"
#include "video_core/host_shaders/fs_tri_vert.h"
#include "video_core/host_shaders/ms_image_blit_frag.h"
#include "video_core/host_shaders/smooth_mirror_copy_frag.h"
#include "video_core/renderer_vulkan/smooth_mirror.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

bool NativeRenderer::MakeSmoothMirror(u32 samples) {
    auto& m = smooth_mirror;
    if (m.seed) {
        return true;
    }
    const vk::Device vk_device = r.instance.GetDevice();
    const auto count = static_cast<vk::SampleCountFlagBits>(samples);
    const auto make = [&](vk::Format format, vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect, u32 rhi_usage,
                          std::unique_ptr<Native::Rhi::Image>& image, vk::UniqueImageView& view) {
        const vk::ImageCreateInfo image_ci{
            .flags = r.instance.SampleLocationsDepthFlag(format, vk::ImageType::e2D, usage, {}),
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent{SmoothMirror::Width(), SmoothMirror::Height(), 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = count,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        Native::Rhi::ImageDesc desc{};
        desc.format = Native::Rhi::FormatFromVk(static_cast<u32>(format));
        desc.width = SmoothMirror::Width();
        desc.height = SmoothMirror::Height();
        desc.samples = samples;
        desc.usage = rhi_usage;
        desc.name = "smooth wet mirror";
        image = Native::Rhi::CreateVulkanImage(*device, static_cast<const VkImageCreateInfo&>(image_ci), desc);
        if (!image) {
            return false;
        }
        auto [result, made] = vk_device.createImageViewUnique(vk::ImageViewCreateInfo{
            .image = vk::Image{Handle<VkImage_T>(image->NativeHandle())},
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange{aspect, 0, 1, 0, 1},
        });
        view = std::move(made);
        return result == vk::Result::eSuccess;
    };
    constexpr vk::Format color_format = vk::Format::eB10G11R11UfloatPack32;
    if (!make(color_format, vk::ImageUsageFlagBits::eColorAttachment, vk::ImageAspectFlagBits::eColor,
              Native::Rhi::ImageUsageColorTarget, m.color, m.color_view) ||
        !make(vk::Format::eD32SfloatS8Uint, vk::ImageUsageFlagBits::eDepthStencilAttachment,
              vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil,
              Native::Rhi::ImageUsageDepthTarget, m.depth, m.depth_view)) {
        return false;
    }

    // Two small steps over a whole picture: `seed`, what the game's picture held before the first pass into every
    // sample, and `copy`, a smaller level.
    const auto step = [&](vk::DescriptorType type, std::span<const u32> code, vk::SampleCountFlagBits step_samples,
                          bool any_size, vk::UniqueDescriptorSetLayout& set_out, vk::UniquePipelineLayout& layout_out,
                          vk::UniquePipeline& out) {
        const vk::DescriptorSetLayoutBinding binding{
            .binding = 0,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        auto [set_result, set_layout] = vk_device.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 1,
            .pBindings = &binding,
        });
        if (set_result != vk::Result::eSuccess) {
            return false;
        }
        set_out = std::move(set_layout);
        auto [layout_result, layout] = vk_device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1,
            .pSetLayouts = &*set_out,
        });
        if (layout_result != vk::Result::eSuccess) {
            return false;
        }
        layout_out = std::move(layout);
        const auto vertex = CompileSPV(FS_TRI_VERT, vk_device);
        const auto fragment = CompileSPV(code, vk_device);
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = vertex, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = fragment, .pName = "main"},
        };
        const vk::PipelineVertexInputStateCreateInfo vertex_input{};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0.0f, 0.0f, float(SmoothMirror::Width()), float(SmoothMirror::Height()), 0.0f, 1.0f};
        const vk::Rect2D scissor{{0, 0}, {SmoothMirror::Width(), SmoothMirror::Height()}};
        const vk::PipelineViewportStateCreateInfo viewports{
            .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
        const vk::PipelineRasterizationStateCreateInfo raster{
            .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone, .lineWidth = 1.0f};
        const vk::PipelineMultisampleStateCreateInfo multisampling{.rasterizationSamples = step_samples};
        const vk::PipelineColorBlendAttachmentState blend{
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
        const vk::PipelineColorBlendStateCreateInfo blending{.attachmentCount = 1, .pAttachments = &blend};
        const std::array dynamic{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamics{
            .dynamicStateCount = any_size ? u32(dynamic.size()) : 0u, .pDynamicStates = dynamic.data()};
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = 1, .pColorAttachmentFormats = &color_format};
        auto [result, pipeline] = vk_device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering,
            .stageCount = static_cast<u32>(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &assembly,
            .pViewportState = &viewports,
            .pRasterizationState = &raster,
            .pMultisampleState = &multisampling,
            .pColorBlendState = &blending,
            .pDynamicState = &dynamics,
            .layout = *layout_out,
        });
        vk_device.destroyShaderModule(vertex);
        vk_device.destroyShaderModule(fragment);
        out = std::move(pipeline);
        return result == vk::Result::eSuccess;
    };
    auto [sampler_result, sampler] = vk_device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    });
    if (sampler_result != vk::Result::eSuccess) {
        return false;
    }
    m.sampler = std::move(sampler);
    if (!step(vk::DescriptorType::eCombinedImageSampler, SMOOTH_MIRROR_COPY_FRAG, vk::SampleCountFlagBits::e1, true,
              m.copy_set_layout, m.copy_layout, m.copy) ||
        !step(vk::DescriptorType::eSampledImage, MS_IMAGE_BLIT_FRAG, count, false, m.set_layout, m.layout, m.seed)) {
        m.seed.reset();
        return false;
    }
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-511: pictures of {}x{} with {} samples for the wet road's mirror (frame {})",
                SmoothMirror::Width(), SmoothMirror::Height(), samples, frame);
    return true;
}

void NativeRenderer::SeedSmoothMirror(vk::ImageView game) {
    GlobalBarrier(); // whatever wrote the game's picture; also ends the open pass, which averages into it
    Stream& s = Ctx().stream;
    device->RecordPendingImageInit(*s.list);
    const vk::RenderingAttachmentInfo color{
        .imageView = *smooth_mirror.color_view,
        .imageLayout = vk::ImageLayout::eGeneral,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    s.cmd.beginRendering(vk::RenderingInfo{
        .renderArea{.offset = {0, 0}, .extent = {SmoothMirror::Width(), SmoothMirror::Height()}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
    });
    s.cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *smooth_mirror.seed);
    const vk::DescriptorImageInfo image{.imageView = game, .imageLayout = vk::ImageLayout::eGeneral};
    s.cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *smooth_mirror.layout, 0,
                               vk::WriteDescriptorSet{
                                   .dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &image,
                               });
    s.cmd.draw(3, 1, 0, 0);
    s.cmd.endRendering();
    GlobalBarrier();
    // It bound a pipeline and a set of its own.
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.so_known = false;
    s.vertex_state_known = false;
}

[[gnu::noinline]] u16 NativeRenderer::PrepareSmoothMirror(Targets& targets, const GraphicsPipeline& pipeline) noexcept {
    const u32 samples = SmoothMirror::Samples(r.instance);
    if (samples == 1) {
        return 0;
    }
    // The pipeline decides: it draws more samples than its pictures have.
    const auto& key = pipeline.GetGraphicsKey();
    const auto* const color = targets.colors[0];
    const auto* const depth = targets.depth;
    if (key.num_samples != samples || (!color && !depth) || (color && (color->info.num_samples != 1 || key.color_samples[0] != samples)) ||
        (depth && (depth->info.num_samples != 1 || key.depth_samples != samples))) {
        return 0;
    }
    auto& m = smooth_mirror;
    if (!MakeSmoothMirror(samples)) {
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-511: no pictures for the wet road's mirror: off");
        SmoothMirror::TurnOff();
        return 0;
    }
    auto& db = targets.state.depth_stencil_attachment;
    if (depth && m.depth_fill != depth->rewrite_clock) {
        // GT Sport clears the depth with a job that fills its memory, not with the pass (GT7 does both): ours gets the same.
        m.depth_fill = depth->rewrite_clock;
        if (!db.depth_clear && depth->rewrite_pattern[0] == depth->rewrite_pattern[1] &&
            depth->rewrite_bytes >= depth->info.guest_size) {
            db.depth_clear = db.has_depth;
            db.stencil_clear = db.has_stencil;
            db.clear_value[0] = depth->rewrite_pattern[0];
            db.clear_value[1] = depth->stencil_clear_value;
            m.depth_address = depth->info.guest_address;
            static bool told = false;
            if (!std::exchange(told, true)) {
                LOG_WARNING(Render_Vulkan, "FEAT-GTS-537: the mirror's depth is cleared with the game's, to {} and {} (frame {})",
                            std::bit_cast<float>(db.clear_value[0]), db.clear_value[1], frame);
            }
        }
    }
    if (depth && m.depth_address != depth->info.guest_address) {
        if (!db.depth_clear) {
            // Never seen: the game clears the depth at the start of the mirror. What it held is not brought over.
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 10) {
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-511: depth {:#x} taken over without a clear (must not happen)",
                            depth->info.guest_address);
            }
            db.depth_clear = db.has_depth;
            db.stencil_clear = db.has_stencil;
            db.clear_value[0] = std::bit_cast<u32>(Common::IsGt7() ? 0.0f : 1.0f); // the far end
            db.clear_value[1] = 0;
        }
        m.depth_address = depth->info.guest_address;
    }
    if (color) {
        const auto& cb = targets.state.color_attachments[0];
        if (m.color_address != color->info.guest_address || m.color_frame != frame || (depth && db.depth_clear)) {
            if (!cb.is_clear) {
                SeedSmoothMirror(cb.image_view);
            }
            m.color_address = color->info.guest_address;
            m.color_frame = frame;
        }
    }
    return static_cast<u16>(samples);
}

[[gnu::noinline]] void NativeRenderer::SoftenMirrorLevel(const Targets& targets, const DrawBindings& b,
                                                         const GraphicsPipeline& pipeline) noexcept {
    auto& m = smooth_mirror;
    if (!m.seed || m.color_address == 0 || b.sampled.size() != 1 || b.failed || !targets.colors[0]) {
        return;
    }
    // The program that makes a level of the one above it, GT7's (its library's part of the number changes with the
    // version) and GT Sport's.
    const Shader::Info* const fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    const Native::ImageEntry* const mirror = b.sampled[0];
    if (!fs || (u32(fs->pgm_hash) != 0x339649b3 && u32(fs->pgm_hash) != 0x90885c7b) || !mirror || mirror->info.guest_address != m.color_address ||
        mirror->info.size.width != SmoothMirror::Width() || mirror->info.size.height != SmoothMirror::Height() ||
        mirror->info.pixel_format != vk::Format::eB10G11R11UfloatPack32 ||
        targets.color_formats[0] != mirror->info.pixel_format) {
        return;
    }
    const u32 width = targets.state.width, height = targets.state.height;
    u32 level = 1;
    while (level < mirror->info.resources.levels && (SmoothMirror::Width() >> level) != width) {
        ++level;
    }
    if (level >= mirror->info.resources.levels || std::max(SmoothMirror::Height() >> level, 1u) != height) {
        return;
    }
    VideoCore::ImageViewInfo above{};
    above.format = mirror->info.pixel_format;
    above.range.base = {.level = u16(level - 1), .layer = 0};
    above.range.extent = {.levels = 1, .layers = 1};
    const vk::ImageView source = View(*mirror, above, ViewUse::Sampled);
    if (!source) {
        return;
    }
    GlobalBarrier(); // ends the pass of the game's draw, whose level this one replaces
    Stream& s = Ctx().stream;
    const vk::RenderingAttachmentInfo color{
        .imageView = targets.state.color_attachments[0].image_view,
        .imageLayout = vk::ImageLayout::eGeneral,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    s.cmd.beginRendering(vk::RenderingInfo{
        .renderArea{.offset = {0, 0}, .extent = {width, height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
    });
    s.cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *m.copy);
    s.cmd.setViewport(0, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
    s.cmd.setScissor(0, vk::Rect2D{{0, 0}, {width, height}});
    const vk::DescriptorImageInfo image{
        .sampler = *m.sampler, .imageView = source, .imageLayout = vk::ImageLayout::eGeneral};
    s.cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *m.copy_layout, 0,
                               vk::WriteDescriptorSet{
                                   .dstBinding = 0,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                   .pImageInfo = &image,
                               });
    s.cmd.draw(3, 1, 0, 0);
    s.cmd.endRendering();
    GlobalBarrier();
    s.dynamic.Invalidate();
    s.pipelines.Invalidate();
    s.so_known = false;
    s.vertex_state_known = false;
    static bool told = false;
    if (!std::exchange(told, true)) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-511: the levels of the wet road's mirror are made softer (from level {}, frame {})",
                    level, frame);
    }
}

[[gnu::noinline]] void NativeRenderer::AttachSmoothMirror(const RenderState& state, vk::RenderingAttachmentInfo& color,
                                                          vk::RenderingAttachmentInfo& depth,
                                                          vk::RenderingAttachmentInfo& stencil) noexcept {
    if (state.smooth == 0) {
        return;
    }
    const auto swap = [](vk::RenderingAttachmentInfo& to, vk::ImageView ours, vk::ResolveModeFlagBits mode) {
        if (!to.imageView) {
            return;
        }
        if (to.storeOp != vk::AttachmentStoreOp::eNone) { // (a depth that is only read has nothing new)
            to.resolveMode = mode;
            to.resolveImageView = to.imageView;
            to.resolveImageLayout = to.imageLayout;
        }
        to.imageView = ours;
        to.imageLayout = vk::ImageLayout::eGeneral;
    };
    if (state.num_color_attachments != 0) {
        swap(color, *smooth_mirror.color_view, vk::ResolveModeFlagBits::eAverage);
    }
    swap(depth, *smooth_mirror.depth_view, vk::ResolveModeFlagBits::eSampleZero);
    swap(stencil, *smooth_mirror.depth_view, vk::ResolveModeFlagBits::eSampleZero);
}

} // namespace Vulkan