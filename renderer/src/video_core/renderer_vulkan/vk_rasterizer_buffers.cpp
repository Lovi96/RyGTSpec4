// REFACTOR-SGT-308: Rasterizer's resource, vertex, index and buffer binding, moved from vk_rasterizer.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {


static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
#ifdef RYTY_GPU
    push_data.quad_sample_mask = RytyGhost::DrawSampleMask(regs);
#else
    push_data.quad_sample_mask = regs.AaSampleMask();
#endif
    return push_data;
}

// PERF-028: quad lists are drawn as triangle lists through generated indices instead of the
// tessellation helper shaders. On GT Sport's Nurburgring the grass is drawn as quad lists, and
// through the helpers some patches got corners matching no vertex shader output (RenderDoc:
// 66 of 714 patches of one draw, with correct vertex data and sequential indices), stretching
// grass and terrain across the screen.
// Quad (v0, v1, v2, v3) becomes two triangles that keep its winding and its provoking vertex:
// v0 with the first-vertex convention, v3 with the last-vertex one (the OpenGL rule for
// independent quads). Which diagonal the PS4 itself splits along is not documented.
static constexpr std::array<u32, 6> QuadCornersFirstVertex{0, 1, 2, 0, 2, 3};
static constexpr std::array<u32, 6> QuadCornersLastVertex{0, 1, 3, 1, 2, 3};
static constexpr u64 MaxQuadListIndexBytes = 16ULL << 20;

template <typename T>
static u32 ExpandQuadListIndices(const T* in, u32 count, const std::optional<T> restart,
                                 const std::array<u32, 6>& corners, T* out) {
    u32 written = 0;
    if (!restart) {
        for (u32 quad = 0; quad + 4 <= count; quad += 4) {
            for (const u32 corner : corners) {
                out[written++] = in[quad + corner];
            }
        }
        return written;
    }
    // A restart index ends the current primitive; an unfinished quad is dropped.
    std::array<T, 4> quad{};
    u32 filled = 0;
    for (u32 i = 0; i < count; ++i) {
        if (in[i] == *restart) {
            filled = 0;
            continue;
        }
        quad[filled++] = in[i];
        if (filled == 4) {
            for (const u32 corner : corners) {
                out[written++] = quad[corner];
            }
            filled = 0;
        }
    }
    return written;
}
static u32 g_written_next = 0;
static void NoteWrittenRange(VAddr address, u64 size, u64 hash) {
    std::scoped_lock lk{g_written_mutex};
    g_written_ranges[g_written_next++ % g_written_ranges.size()] = {address, size, hash};
}
namespace {

template <size_t N>
void MarkBlocks(std::array<std::atomic<u64>, N>& table, u32 bits, VAddr address, u64 size,
                u32 now) {
    const u64 first = address >> bits;
    const u64 last = (address + size - 1) >> bits;
    for (u64 block = first; block <= last; ++block) {
        table[block % N].store((block << 32) | now, std::memory_order_relaxed);
    }
}
} // namespace


static void NoteShaderWrite(VAddr address, u64 size) {
    if (!RecentWritesEnabled() || size == 0) {
        return;
    }
    const u32 now = NowMs();
    if (size <= (u64{16} << 20)) {
        MarkBlocks(g_fine_writes, FineBits, address, size, now);
    }
    MarkBlocks(g_coarse_writes, CoarseBits, address, size, now);
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    {
        const int special = IsComputeImageCopy(pipeline)    ? 1
                            : IsComputeMetaClear(pipeline)  ? 2
                            : IsComputeImageClear(pipeline) ? 3
                                                            : 0;
        if (special != 0) {
            // DIAG-122 (SHADGT_DIAG_SPECIAL=1): which dispatches the renderer replaces.
            static const bool diag = Common::DiagEnv("SHADGT_DIAG_SPECIAL") != nullptr;
            static std::atomic<u32> logged{};
            if (diag && logged++ < 400) {
                const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
                std::string bufs;
                for (const auto& desc : info.buffers) {
                    const auto sharp = desc.GetSharp(info);
                    bufs += fmt::format(" {:#x}+{:#x}{}", sharp.base_address, sharp.GetSize(),
                                        desc.is_written ? "w" : "");
                }
                LOG_WARNING(Render_Vulkan, "DIAG-122: cs {:#x} {}{}", info.pgm_hash,
                            special == 1 ? "image copy" : special == 2 ? "meta clear" : "image clear",
                            bufs);
            }
            return false;
        }
    }

#ifdef RYTY_GPU
    if (t_draw_packet != nullptr && Native::ShadowEnabled()) {
        // NAT-032: the sharps this draw reads here, against what its job read on its thread.
        Native::ShadowCheckSharps(t_draw_packet, SharpsHash(pipeline->GetStages()));
    }
#endif
    ctx->set_write_index = 0;
    ctx->set_writes.clear();
    ctx->set_write_sets.clear(); // SHD-002
    ctx->buffer_infos.clear();
    ctx->image_infos.clear();
    ctx->bound_textures.clear();
    ctx->image_binding_base = 0; // PERF-121

    if (BufferPlan* const plan = Rec().buffer_plan; plan && !plan->uploads.empty()) {
        // PERF-067: the uploads the buffer stage prepared for this draw's buffers.
        buffer_cache.RecordAheadUploads(plan->uploads);
    }

    bool uses_dma = false;

    // Preserve the compiled stage binding numbers while resolving every buffer alias before
    // texture descriptors and attachment layouts are finalized.
    Shader::Backend::Bindings binding{};
    std::array<StageResourceBindings, Shader::MaxStageTypes> stage_bindings{};
    const auto stages = pipeline->GetStages();
    ctx->push_data = MakeUserData(liverpool->DrawRegs());
    if (!pipeline->IsCompute()) {
        // NEO-GTS-511: the pixel shader's positions table (as the native renderer's Draw).
        const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
        if (graphics->UsesSampleTable()) {
            ctx->push_data.quad_sample_mask =
                SampleLocations::QuadTable(SampleLocationPattern(graphics));
        }
        if (graphics->UsesSample0Offsets()) { // NEO-GTS-513
            const u32 word = SampleLocations::Sample0Word(SampleLocationPattern(graphics));
            std::memcpy(&ctx->push_data.buf_offsets[Shader::PushData::Sample0OffsetsByte], &word,
                        sizeof(word));
        }
    }
    for (u32 i = 0; i < stages.size(); ++i) {
        const auto* stage = stages[i];
        if (!stage) {
            continue;
        }
        ctx->set_writes.resize(ctx->set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        ctx->set_write_sets.resize(ctx->set_writes.size()); // SHD-002
        // SHD-002: each stage binds in its own set, from its own start.
        stage_bindings[i] =
            PlanStageResourceBindings(*stage, Shader::Backend::StageStart(u32(stage->sw_stage)));
        auto buffer_binding = stage_bindings[i].buffers;
        Common::PhaseTimer t{Common::Phase::Buffers};
        BindBuffers(*stage, buffer_binding, ctx->push_data);
        binding = stage_bindings[i].next;
        uses_dma |= stage->uses_dma;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }

    for (u32 i = 0; i < stages.size(); ++i) {
        if (const auto* stage = stages[i]) {
            auto texture_binding = stage_bindings[i].textures;
            Common::PhaseTimer t{Common::Phase::Textures};
            BindTextures(*stage, texture_binding);
        }
    }
    const u32 num_color_targets =
        pipeline->IsCompute()
            ? 0u
            : std::bit_width(
                  static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask);
    {
        Common::PhaseTimer t{Common::Phase::TextureRebind};
        RebindTextures(pipeline->IsCompute(), num_color_targets);
    }
#ifdef RYTY_GPU
    if (temporalDlss.Enabled()) {
        const u64 frame = g_prepared_frames.load(std::memory_order_relaxed);
        for (const auto& binding : ctx->bound_textures) {
            auto& image = texture_cache.GetImage(binding.image_id);
            if (binding.desc->type == VideoCore::TextureCache::BindingType::Storage) {
                temporalDlss.FallbackHud(frame, image, image.backing->state.layout);
            } else {
                temporalDlss.SyncGuestRead(frame, image);
            }
        }
    }
#endif
    if (pipeline->IsCompute()) {
        FinalizeTextureLayouts();
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    Common::PhaseTimer vtx_timer{Common::Phase::VtxBind}; // DIAG-119
    const auto& regs = liverpool->DrawRegs();
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    // DIAG-081 (SHADGT_TRACE_GS_INPUTS=N): the vertex inputs of the first N geometry-shader
    // draws after 150 s: each V# and the first floats at its address.
    if (static const int trace_gs = [] {
            const char* env = Common::DiagEnv("SHADGT_TRACE_GS_INPUTS");
            return env ? std::atoi(env) : 0;
        }();
        trace_gs > 0 && pipeline->GetStages()[u32(Shader::SwStage::Geometry)] != nullptr) {
        static const auto start = std::chrono::steady_clock::now();
        static std::atomic<int> traced{};
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds{150} &&
            traced < trace_gs) {
            ++traced;
            std::string text;
            for (const auto& b : guest_buffers) {
                std::array<float, 8> f{};
                Common::CopyGuest(f.data(), reinterpret_cast<const void*>(b.base_address),
                                  sizeof(f));
                text += fmt::format(" [{:#x} size {:#x} stride {} fmt {}/{}: {} {} {} {} {} {} {} {}]",
                                    u64(b.base_address), b.GetSize(), b.GetStride(),
                                    u32(b.GetDataFmt()), u32(b.GetNumberFmt()), f[0], f[1],
                                    f[2], f[3], f[4], f[5], f[6], f[7]);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-081: gs draw es {:#x} gs {:#x} prim {} indices {} "
                        "inst {}: {} buffers{}",
                        pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                        pipeline->GetStage(Shader::SwStage::Geometry).pgm_hash,
                        u32(regs.primitive_type), regs.num_indices,
                        regs.num_instances.NumInstances(), guest_buffers.size(), text);
        }
    }

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

#ifdef RYTY_GPU
    // FIX-053: a V# whose start is not mapped is garbage (the game rewrote its descriptors
    // before this draw was recorded). Binding it made the buffer cache try to hold hundreds of
    // megabytes and the GPU ran out of memory; such a binding is left empty instead.
    for (size_t index = 0; index < guest_buffers.size(); ++index) {
        auto& buffer = guest_buffers[index];
        if (buffer.base_address != 0 && buffer.GetSize() > 0 &&
            memory->MappedAreaEnd(buffer.base_address, buffer.base_address + 1) == 0) {
            static std::atomic<u32> logged{};
            if (const u32 n = logged++; n < 10 || n % 500 == 0) {
                const auto& draw_regs = liverpool->DrawRegs();
                LOG_WARNING(Render_Vulkan,
                            "FIX-053: vertex buffer at unmapped {:#x}+{:#x} not bound ({} times; "
                            "draw of {} indices x {} instances, vs {:#x})",
                            u64{buffer.base_address}, buffer.GetSize(), n + 1,
                            draw_regs.num_indices, draw_regs.num_instances.num_instances,
                            pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
            }
            // DIAG-071: where the V# was read from, what is there now, and the renderer's own
            // writes to it (garbage V#s came back in race summaries with a faster recorder).
            static std::atomic<u32> traced{};
            const auto& attribs = pipeline->GetFetchShader().attributes;
            const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
            if (index < attribs.size() && attribs[index].sgpr_base != Shader::IR::NumScalarRegs &&
                traced++ < 30) {
                const auto& attrib = attribs[index];
                u64 table = 0;
                std::memcpy(&table, &vs.user_data[attrib.sgpr_base], sizeof(table));
                table &= 0xFFFFFFFFFFFFULL;
                const VAddr source = table + attrib.dword_offset * 4;
                std::array<u32, 4> now{};
                Common::CopyGuest(now.data(), reinterpret_cast<const void*>(source), sizeof(now));
                std::array<u32, 4> read{};
                std::memcpy(read.data(), &buffer, sizeof(read));
                LOG_WARNING(Render_Vulkan,
                            "DIAG-071: garbage V# {:08x} {:08x} {:08x} {:08x} read from {:#x} "
                            "(table {:#x} + {:#x}); now {:08x} {:08x} {:08x} {:08x}; renderer "
                            "writes near it:{}; range: {}; readbacks over it:{}; {}",
                            read[0], read[1], read[2], read[3], source, table,
                            attrib.dword_offset * 4, now[0], now[1], now[2], now[3],
                            memory->DescribeBackingWrites(source, 4096),
                            buffer_cache.DescribeRange(source, 16),
                            buffer_cache.DescribeRecentReadbacks(source, 16),
                            buffer_cache.DescribeReadbackPage(source));
            }
            buffer.base_address = 0;
        }
    }
#endif
    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            // Bound each descriptor before merging, so open-ended ranges cannot bridge unmapped
            // guest memory and make another vertex buffer appear resident in the first buffer.
            const u64 size = memory->ClampRangeSize(buffer.base_address, buffer.GetSize());
            ranges.emplace_back(buffer.base_address, buffer.base_address + size);
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    const bool quad_list = regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        if (quad_list) {
            buffer_cache.RefreshReadPages(range.base_address, size,
                                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                                          true);
        }
        // D6: vertices read in place from imported guest memory.
        // Off by default: vertex fetch over PCIe made the GPU the limit (90% busy, 27 fps).
        // SHADGT_DIRECT_VB=<max KB>: only ranges up to that size (small, often rewritten ones).
        static const u64 direct_vertex_limit = [] {
            const char* env = std::getenv("SHADGT_DIRECT_VB");
            return env && *env ? std::strtoull(env, nullptr, 10) * 1024 : u64{0};
        }();
        if (const auto direct = size <= direct_vertex_limit
                                    ? DirectReadBuffer(range.base_address, size)
                                    : std::nullopt) {
            std::tie(range.buffer, range.offset) = *direct;
        } else
        // MT-004: obtained ahead by the buffer stage when it planned this draw's vertex buffers.
        if (const auto planned =
                Rec().buffer_plan && Rec().buffer_plan->vertices
                    ? TakePlannedBuffer(range.base_address, static_cast<u32>(size), false, false)
                    : std::nullopt) {
            std::tie(range.buffer, range.offset) = *planned;
        } else {
            Common::PhaseTimer obtain_timer{Common::Phase::BufObtain}; // DIAG-119
            std::tie(range.buffer, range.offset) =
                buffer_cache.ObtainBuffer(range.base_address, size, false);
        }
        ctx->needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        // FIX-016: record the vertex fetch as a read of the range, so a later upload into it
        // (GT Sport rewrites grass vertex buffers between draws) waits for this draw. Without
        // it the copy can overwrite the vertices while this draw still reads them, mixing
        // old and new data (the suspected cause of stretched NÃ¼rburgring grass and terrain).
        ctx->bound_buffers.emplace_back(range.buffer, range.offset, size, false);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        u64 host_size{};
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            const u64 offset =
                host_buffer_info->offset + buffer.base_address - host_buffer_info->base_address;
            host_offsets.push_back(offset);
            const u64 mapped_size = memory->ClampRangeSize(buffer.base_address, buffer.GetSize());
            host_size = std::min(mapped_size, host_buffer_info->buffer->SizeBytes() - offset);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(host_size);
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto num_buffers = guest_buffers.size();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    Common::PhaseTimer idx_timer{Common::Phase::IdxBind}; // DIAG-119
    const auto& regs = liverpool->DrawRegs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    // MT-005: obtained ahead by the buffer stage when it planned this draw's index buffer.
    const auto planned = Rec().buffer_plan && Rec().buffer_plan->index
                             ? TakePlannedBuffer(index_address, index_buffer_size, false, false)
                             : std::nullopt;
    static const bool direct_indices = [] { // D6: SHADGT_DIRECT_IB=0 turns it off
        const char* env = std::getenv("SHADGT_DIRECT_IB");
        return !env || env[0] != '0';
    }();
    const auto direct = planned || !direct_indices
                            ? std::nullopt
                            : DirectReadBuffer(index_address, index_buffer_size);
    const auto [buffer, offset] =
        planned  ? *planned
        : direct ? *direct
                 : buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
    ctx->needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    ctx->bound_buffers.emplace_back(buffer, offset, index_buffer_size, false); // FIX-016
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindIndexBuffer(buffer->Handle(), offset, index_type);
}

bool Rasterizer::CanDrawQuadListAsTriangles(bool is_indexed, u32 index_offset) {
    const auto& regs = liverpool->DrawRegs();
    if (u64(regs.num_indices) / 4 * 6 * sizeof(u32) > MaxQuadListIndexBytes) {
        static const bool logged = [&] {
            LOG_WARNING(Render_Vulkan, "Quad list of {} vertices drawn through tessellation",
                        regs.num_indices);
            return true;
        }();
        return false;
    }
    if (!is_indexed) {
        return true;
    }
    // The indices are read from guest memory here, so they must not be waiting in a GPU write.
    const u32 index_size = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2 : 4;
    const VAddr address = regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
    if (buffer_cache.IsRegionGpuModified(address, u64(regs.num_indices) * index_size)) {
        static const bool logged = [&] {
            LOG_WARNING(Render_Vulkan,
                        "Quad list with GPU-written indices drawn through tessellation");
            return true;
        }();
        return false;
    }
    return true;
}

u32 Rasterizer::BindQuadListIndices(bool is_indexed, u32 index_offset) {
    const auto& regs = liverpool->DrawRegs();
    const auto& corners = regs.polygon_control.provoking_vtx_last == AmdGpu::ProvokingVtxLast::Last
                              ? QuadCornersLastVertex
                              : QuadCornersFirstVertex;
    const u32 count = regs.num_indices;
    const u32 max_indices = count / 4 * 6;
    if (max_indices == 0) {
        return 0;
    }
    auto& stream = buffer_cache.GetStreamBuffer();
    const auto cmdbuf = scheduler.CommandBuffer();
    if (!is_indexed) {
        const auto [data, offset] = stream.Map(u64(max_indices) * sizeof(u32), sizeof(u32));
        auto* out = reinterpret_cast<u32*>(data);
        for (u32 quad = 0; quad + 4 <= count; quad += 4) {
            for (const u32 corner : corners) {
                *out++ = quad + corner;
            }
        }
        stream.Commit();
        cmdbuf.bindIndexBuffer(stream.Handle(), offset, vk::IndexType::eUint32);
        return max_indices;
    }
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr address = regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
    const bool restart = (regs.enable_primitive_restart & 1) != 0;
    const auto [data, offset] = stream.Map(u64(max_indices) * index_size, sizeof(u32));
    u32 written;
    if (is_index16) {
        written = ExpandQuadListIndices<u16>(
            reinterpret_cast<const u16*>(address), count,
            restart ? std::optional<u16>{u16(regs.primitive_restart_index)} : std::nullopt, corners,
            reinterpret_cast<u16*>(data));
    } else {
        written = ExpandQuadListIndices<u32>(
            reinterpret_cast<const u32*>(address), count,
            restart ? std::optional<u32>{regs.primitive_restart_index} : std::nullopt, corners,
            reinterpret_cast<u32*>(data));
    }
    stream.Commit();
    cmdbuf.bindIndexBuffer(stream.Handle(), offset,
                           is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32);
    return written;
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : ctx->bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written, guest_address] : ctx->bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
        if (is_written && guest_address != 0) {
            // A texture or attachment refresh during binding may have consumed the earlier
            // invalidation. The scheduled shader write makes these aliases stale again.
            texture_cache.InvalidateMemoryFromGPU(guest_address, size);
        }
    }
    {
        // DIAG-057: the resources this draw uses, for the batch measurement.
        boost::container::small_vector<std::tuple<vk::Buffer, u64, u64, bool>, 32> buffers;
        for (const auto& bound : ctx->bound_buffers) {
            buffers.emplace_back(bound.buffer->Handle(), bound.offset, bound.size,
                                 bound.is_written);
        }
        boost::container::small_vector<vk::Image, 32> images;
        for (const auto id : ctx->bound_images) {
            images.push_back(texture_cache.GetImage(id).GetImage());
        }
        // Render targets are left out: the color slots past the draw's targets keep ids of
        // images that may be gone.
        runtime.DiagBatchDraw(buffers, images);
        runtime.NoteSessionDraw(buffers); // PERF-066
    }
    ctx->bound_images.clear();
    ctx->bound_buffers.clear();
    ctx->diag_empty_bindings.clear();
    ctx->diag_storage_images.clear();
    ctx->needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written &&
                (t_special_dry_run ? texture_cache.IsMeta(address).has_value()
                                   : texture_cache.ClearMeta(address))) {
                // FIX-103: GT Sport reuses memory between frames' passes, so a CMASK address of
                // one pass can be a color picture's memory in another. When the written range
                // holds a picture, the dispatch is the game clearing that picture: run it.
                // Skipping it left a 16 KB block of an effect picture uncleared, and its stale
                // invalid numbers became the pink and black rectangles of dust, smoke and rain.
                const auto sharp = desc.GetSharp(info);
                if (buffer_cache.HasGpuImageAlias(address, std::max<u64>(sharp.GetSize(), 4))) {
                    if (t_special_dry_run) {
                        return false;
                    }
                    if (FrameDumpActive()) {
                        FrameDumpEvent(fmt::format("dispatch: metadata clear {:#x} (holds a "
                                                   "picture, run)", address));
                    }
                    if (DiagHistoryEnabled()) {
                        static std::atomic<u32> logged{};
                        if (logged++ < 3000) {
                            LOG_WARNING(Render_Vulkan,
                                        "DIAG-105: compute clear {:#x}+{:#x} kept (holds a "
                                        "picture)", address, sharp.GetSize());
                        }
                    }
                    return false;
                }
                if (DiagHistoryEnabled()) {
                    static std::atomic<u32> logged{};
                    if (logged++ < 3000) {
                        LOG_WARNING(Render_Vulkan, "DIAG-105: compute meta clear {:#x}", address);
                    }
                }
                if (FrameDumpActive()) {
                    FrameDumpEvent(fmt::format("dispatch: metadata clear {:#x}", address));
                }
                // FIX-112: the metadata is marked cleared, and the dispatch still runs. GT Sport
                // fills a 20 KB block (0x10057f8000) with this shader every frame, and that
                // memory was a CMASK of another pass; skipped, the block kept old values and the
                // top bar's frosted-glass blur came out black (always, or now and then).
                // -DisablePerf 135 skips the dispatch as before.
                static const bool run_clears = Common::PerfFeatureEnabled(135);
                if (run_clears) {
                    return false;
                }
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->DrawCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    if (t_special_dry_run) {
        return true; // FIX-111
    }
    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->DrawCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    if (t_special_dry_run) {
        return true; // FIX-111
    }
    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    if (ExposureLogOn()) {
        ExposureLogShader(stage, "old"); // FIX-153 (diagnosis)
    }
    const bool watched = IsWatchedShader(stage.pgm_hash);
#ifndef NDEBUG
    static std::atomic<u64> watched_binds{};
    const u64 watched_bind = watched ? ++watched_binds : 0;
    const bool log_watched = watched && (watched_bind <= 12 || watched_bind % 300 == 0);
    if (log_watched) {
        std::string flat;
        for (size_t i = 0; i < std::min<size_t>(stage.flattened_ud_buf.size(), 192); ++i) {
            flat += fmt::format(" {:08x}", stage.flattened_ud_buf[i]);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-150: old shader {:#x} use {}: {} dwords flattened:{}",
                    stage.pgm_hash, watched_bind, stage.flattened_ud_buf.size(), flat);
    }
#endif
#ifndef NDEBUG
    // DIAG-032: once, well into the session, dump the GPU copy of every buffer of a grass vertex
    // dispatch (cs 0xab6a2d10), then the vertex ranges of the grass draws that follow.
    static std::atomic<u32> grass_dispatches{};
    static const u32 dump_at = [] {
        const char* env = Common::DiagEnv("SHADGT_DUMP_GRASS_AT");
        return env && *env ? u32(std::stoul(env)) : 0u;
    }();
    if (stage.pgm_hash == 0xab6a2d10 && ++grass_dispatches == dump_at) {
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "grass-dump";
        std::filesystem::create_directories(dir);
        std::ofstream index{dir / "index.txt"};
        u32 i = 0;
        for (const auto& desc : stage.buffers) {
            const u32 index_number = i++;
            if (desc.IsSpecial()) {
                continue;
            }
            const auto vsharp = desc.GetSharp(stage);
            const u64 size = vsharp.base_address
                                 ? memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize())
                                 : 0;
            index << fmt::format("buffer {} {} {:#x}+{:#x} stride {} records {:#x}\n", index_number,
                                 desc.is_written ? "write" : "read", u64(vsharp.base_address), size,
                                 vsharp.GetStride(), vsharp.num_records);
            if (size != 0 && size <= 64_MB) {
                buffer_cache.DumpRange(vsharp.base_address, size,
                                       dir / fmt::format("dispatch_buffer{}", index_number));
            }
        }
        buffer_cache.grass_dump_dir = dir;
        buffer_cache.grass_vertex_dumps_left = 5;
        LOG_WARNING(Render_Vulkan, "DIAG-032: dumped the buffers of grass dispatch {} to {}",
                    dump_at, dir.string());
    }
#endif
    u32 buffer_index = 0;
    // D3: guest addresses of the buffers this stage reads through the direct-memory page table
    // (base low, base high, size, valid per buffer), written into its table at the end.
    auto* direct = stage.uses_direct ? buffer_cache.GetDirectMemory() : nullptr;
    static thread_local std::vector<std::array<u32, 4>> direct_entries;
    if (direct) {
        direct_entries.assign(stage.buffers.size(), {});
    }
    for (const auto& desc : stage.buffers) {
        ++buffer_index;
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                ctx->buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                ctx->needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                ctx->bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                RefreshGpuWrittenConstants(stage, vk_buffer, offset);
                ctx->buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->DrawRegs().clipper_control.user_clip_plane_enable == 0) {
                    ctx->buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->DrawRegs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    ctx->buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                ctx->buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::DirectTable) {
                // DIAG-133 (SHADGT_DIAG_SLOW_US=<us>): busy-waits that long per direct table, to
                // tell timing races from wrong reads.
                static const s64 slow_us = [] {
                    const char* env = Common::DiagEnv("SHADGT_DIAG_SLOW_US");
                    return env && *env ? std::atoll(env) : s64{0};
                }();
                if (slow_us > 0) {
                    const auto until =
                        std::chrono::steady_clock::now() + std::chrono::microseconds(slow_us);
                    while (std::chrono::steady_clock::now() < until) {
                    }
                }
                // D3: page table L1, zero page, then the entries.
                std::vector<u32> table(4 + stage.buffers.size() * 4, 0u);
                if (direct) {
                    const u64 l1 = direct->L1Address();
                    const u64 zero = direct->ZeroPageAddress();
                    table[0] = u32(l1);
                    table[1] = u32(l1 >> 32);
                    table[2] = u32(zero);
                    table[3] = u32(zero >> 32);
                    for (size_t i = 0; i < stage.buffers.size(); ++i) {
                        std::memcpy(&table[4 + i * 4], direct_entries[i].data(), 16);
                    }
                    // PERF-GTS-479: which direct candidates this draw read in place.
                    Shader::DirectLearning::NoteBind(stage.pgm_hash, direct_entries, [&](u32 slot) {
                        return stage.buffers[slot].IsDirectEligible();
                    });
                }
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 table_size = static_cast<u32>(table.size() * sizeof(u32));
                const u64 offset = vk_buffer.Copy(table.data(), table_size, alignment);
                ctx->buffer_infos.emplace_back(vk_buffer.Handle(), offset, table_size);
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                ctx->buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->DrawCsRegs();
                const u64 lds_size = u64(cs_program.SharedMemSize()) * cs_program.NumWorkgroups();
                // GCN LDS is undefined at workgroup launch, so only reserve a GPU-only region.
                const auto offset = lds_buffer.Reserve(lds_size, alignment);
                ASSERT_MSG(offset, "Emulated shared memory size {:#x} exceeds the stream buffer",
                           lds_size);
                ctx->buffer_infos.emplace_back(lds_buffer.Handle(), *offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            // FIX-031: a V# that ends past the GPU's 40-bit address space is not a buffer. GT
            // Sport's dealership shader 0xae32f77f has V#s made of float constants (base and
            // records 0x3f800000, terabytes long); clamped to guest memory they became 1 GB
            // buffers over module code, uploading GBs until the GPU ran out of memory (and the
            // tracking froze libc). Bind no buffer, so reads give 0 and writes are dropped.
            // -DisablePerf 39 binds the clamped range.
            static const bool null_impossible = Common::PerfFeatureEnabled(39);
            constexpr u64 GpuAddressLimit = 1ULL << 40;
            // FIX-036: also a V# of 1 GB or more whose base is outside guest memory (the same
            // shader, base 0x92 at the purchase dialog); ClampRangeSize asserted on it.
            const bool impossible =
                null_impossible && vsharp.num_records != UINT32_MAX &&
                (vsharp.GetSize() >= GpuAddressLimit ||
                 u64(vsharp.base_address) + vsharp.GetSize() > GpuAddressLimit ||
                 (vsharp.GetSize() >= 1_GB && vsharp.base_address != 0 &&
                  !memory->IsValidMapping(vsharp.base_address)));
            if (impossible) {
                static std::atomic<u32> logged{};
                if (const u32 n = ++logged; n <= 20 || n % 1000 == 0) {
                    // DIAG-039: where each V# dword came from (user data index, its value,
                    // and the guest address it was loaded from).
                    std::string source;
                    const auto& fetch = desc.sharp_fetch;
                    const bool single =
                        fetch.summary == std::remove_cvref_t<decltype(fetch)>::Summary::SingleLoad;
                    for (u32 i = 0; i < 4; ++i) {
                        if (!single && !((fetch.load_mask >> i) & 1)) {
                            source += fmt::format(" imm={:08x}", fetch.immediates[i]);
                            continue;
                        }
                        const u32 off = single ? u32(fetch.offsets[0]) + i : u32(fetch.offsets[i]);
                        const u64 src =
                            off < stage.flattened_ud_src.size() ? stage.flattened_ud_src[off] : 0;
                        source += fmt::format(
                            " [{}]={:08x}{}", off,
                            off < stage.flattened_ud_buf.size() ? stage.flattened_ud_buf[off] : 0,
                            src ? fmt::format("@{:#x}", src) : std::string(" ud"));
                    }
                    LOG_WARNING(Render,
                                "FIX-031: buffer {} (binding {}) for stage {:#x} bound empty: "
                                "base={:#x}, stride={}, records={:#x} ends past the GPU address "
                                "space or starts outside guest memory; V# from{}",
                                n, ctx->buffer_infos.size(), stage.pgm_hash, u64(vsharp.base_address),
                                vsharp.GetStride(), vsharp.num_records, source);
                }
            }
            // FIX-046: a V# outside the guest address space would be tracked like the T# at
            // 0xa000.
            const bool unmapped = !impossible && vsharp.base_address != 0 &&
                                  vsharp.GetSize() != 0 && !IsMappedStart(vsharp.base_address);
            if (unmapped) {
                static std::atomic<u32> rejected{};
                if (const u32 n = ++rejected; n <= 20 || n % 1000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-046: buffer {} of stage {:#x} bound empty: {:#x}+{:#x} is "
                                "outside the guest address space",
                                n, stage.pgm_hash, u64(vsharp.base_address), vsharp.GetSize());
                }
            }
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0 || impossible || unmapped) {
                // DIAG-041: empty buffer bindings of the draw.
                if (DiagHistoryEnabled()) {
                    ctx->diag_empty_bindings += fmt::format(
                        " | EMPTY buf {} of {:#x}: base={:#x} stride={} records={:#x}",
                        ctx->buffer_infos.size(), stage.pgm_hash, u64(vsharp.base_address),
                        vsharp.GetStride(), vsharp.num_records);
                }
                ctx->buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                // D3: a read-only buffer the GPU reads in place: no obtain, a null binding.
                // Ranges with GPU-written bytes only the arena holds take the usual path.
                static const bool direct_reads = [] { // D3 bisect: SHADGT_DIRECT_READS=0
                    const char* env = std::getenv("SHADGT_DIRECT_READS");
                    return !env || env[0] != '0';
                }();
                const bool read_in_place = [&] {
#ifdef RYTY_GPU
                    if (temporalDlss.Enabled() && stage.sw_stage == Shader::SwStage::Fragment &&
                        stage.images.size() == 4 && size == 112) return false;
#endif
                    // DIAG-128 bisect: SHADGT_DIRECT_READS_STAGES=<hex mask of SwStage bits>,
                    // SHADGT_DIRECT_READS_MAX=<bytes> (larger ranges take the usual path),
                    // SHADGT_DIRECT_READS_MIN=<bytes> (smaller ranges take the usual path).
                    static const u32 stage_mask = [] {
                        const char* env = std::getenv("SHADGT_DIRECT_READS_STAGES");
                        return env && *env ? u32(std::strtoul(env, nullptr, 16)) : ~0u;
                    }();
                    static const u64 max_size = [] {
                        const char* env = std::getenv("SHADGT_DIRECT_READS_MAX");
                        return env && *env ? std::strtoull(env, nullptr, 10) : ~u64{0};
                    }();
                    static const u64 min_size = [] {
                        const char* env = std::getenv("SHADGT_DIRECT_READS_MIN");
                        return env && *env ? std::strtoull(env, nullptr, 10) : u64{0};
                    }();
                    if (!direct || !direct_reads || !desc.IsDirectEligible() ||
                        size >= (u64{1} << 32) || size > max_size || size < min_size ||
                        !((stage_mask >> u32(stage.sw_stage)) & 1)) {
                        return false;
                    }
                    Common::PhaseTimer direct_timer{Common::Phase::BufDirect}; // DIAG-119
                    return !direct->IsVolatile(vsharp.base_address, size) &&
                           direct->EnsureImported(vsharp.base_address, size) &&
                           !buffer_cache.IsRegionGpuModified(vsharp.base_address, size) &&
                           !WrittenRecently(vsharp.base_address, size) && // FIX-123
                           DirectReadsHere() && // FIX-124
                           !buffer_cache.DirectReadHitsImage(vsharp.base_address, size); // FIX-122
                }();
                if (read_in_place) {
                    NoteDirectRead(); // FIX-125
                    if (DirectHazardDiag()) {
                        CheckInPlaceHazard("buffer", vsharp.base_address, size, stage.pgm_hash);
                    }
                    // DIAG-131 (SHADGT_DIAG_DIRECT_CHANGE=1): bytes read in place that the CPU
                    // changed between recording (what a copy would have used) and the GPU's
                    // completion.
                    static const bool change_diag = [] {
                        const char* env = Common::DiagEnv("SHADGT_DIAG_DIRECT_CHANGE");
                        return env && env[0] == '1';
                    }();
                    if (change_diag && size <= 64_KB) {
                        const VAddr address = vsharp.base_address;
                        const u64 before = Core::HashGuestBytes(address, size);
                        const u64 reader = stage.pgm_hash;
                        scheduler.DeferPriorityOperation([address, size, before, reader] {
                            static std::mutex mutex;
                            static std::unordered_map<u64, u64> counts;
                            static u64 total = 0;
                            if (Core::HashGuestBytes(address, size) == before) {
                                return;
                            }
                            std::scoped_lock lk{mutex};
                            const u64 n = ++counts[reader];
                            ++total;
                            if (n <= 3 || n == 100 || n == 1000 || n == 10000) {
                                LOG_WARNING(Render_Vulkan,
                                            "DIAG-131: {:#x}+{:#x} read in place by {:#x} changed "
                                            "before the GPU finished ({} times for it, {} total)",
                                            address, size, reader, n, total);
                            }
                        });
                    }
                    direct_entries[buffer_index - 1] = {u32(vsharp.base_address),
                                                        u32(u64(vsharp.base_address) >> 32),
                                                        u32(size), 1u};
                    ctx->buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                // Max-record descriptors intentionally expose an open-ended guest range.
                // Clamp it to mapped memory before creating a finite Vulkan binding.
                if (size != vsharp.GetSize() && vsharp.num_records != UINT32_MAX) {
                    LOG_ERROR(Render,
                              "Clamped size from {} to {} for stage {:#x}: base={:#x}, stride={}, "
                              "records={:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash, u64(vsharp.base_address),
                              vsharp.GetStride(), vsharp.num_records);
                }
                // DIAG-006: trace GT Sport's 304-byte fragment constant buffers (tonemap).
                if (stage.sw_stage == Shader::SwStage::Fragment && size == 304 &&
                    !desc.is_written) {
                    static std::unordered_set<u64> seen_shaders;
                    static u64 traced = 0;
                    const bool first =
                        seen_shaders.size() < 64 && seen_shaders.insert(stage.pgm_hash).second;
                    if (first ||
                        (stage.pgm_hash == 0xb33ec4df && (++traced <= 20 || traced % 300 == 0))) {
                        const auto* words = reinterpret_cast<const u32*>(vsharp.base_address);
                        // DIAG-008: where each V# dword came from (user data or guest memory).
                        std::string vsharp_source;
                        const auto& fetch = desc.sharp_fetch;
                        for (u32 i = 0; i < 4; ++i) {
                            const bool single =
                                fetch.summary ==
                                std::remove_cvref_t<decltype(fetch)>::Summary::SingleLoad;
                            if (!single && !((fetch.load_mask >> i) & 1)) {
                                vsharp_source += fmt::format(" imm={:08x}", fetch.immediates[i]);
                                continue;
                            }
                            const u32 off =
                                single ? u32(fetch.offsets[0]) + i : u32(fetch.offsets[i]);
                            const u64 src = off < stage.flattened_ud_src.size()
                                                ? stage.flattened_ud_src[off]
                                                : 0;
                            const u32 now = src ? *reinterpret_cast<const u32*>(src) : 0;
                            vsharp_source += fmt::format(
                                " [{}]={:08x}{}", off,
                                off < stage.flattened_ud_buf.size() ? stage.flattened_ud_buf[off]
                                                                    : 0,
                                src ? fmt::format("@{:#x}/now {:08x}", src, now)
                                    : std::string(" ud"));
                        }
                        const auto dump = liverpool->FindRecentConstDump(vsharp.base_address, size);
                        const auto describe_cmd = [&](VAddr address, u64 bytes) {
                            const auto cmd = liverpool->FindRecentCmdBuffer(address, bytes);
                            return cmd ? fmt::format("{}{:#x}+{:#x}@{} ago",
                                                     cmd->ce_count ? "ib " : "dcb ", cmd->address,
                                                     cmd->size,
                                                     liverpool->CmdBufferSequence() - cmd->sequence)
                                       : std::string("none");
                        };
                        const u64 table_address =
                            !stage.flattened_ud_src.empty() &&
                                    fetch.offsets[0] < stage.flattened_ud_src.size()
                                ? stage.flattened_ud_src[fetch.offsets[0]]
                                : 0;
                        if (g_tonemap_checks.size() < 32) {
                            static u64 check_id = 0;
                            auto& check = g_tonemap_checks.emplace_back();
                            check.address = vsharp.base_address;
                            std::memcpy(check.used.data(), words, sizeof(check.used));
                            check.checks_left = 2;
                            check.id = ++check_id;
                        }
                        LOG_WARNING(Render_Vulkan, "Constants in cmdbuf: buffer {} table {}",
                                    describe_cmd(vsharp.base_address, size),
                                    table_address ? describe_cmd(table_address, 16)
                                                  : std::string("ud"));
                        const auto [ce, de] = liverpool->CeDeCounters();
                        LOG_WARNING(
                            Render_Vulkan,
                            "Constants V# source{} pending_submits={} ce={} de={} dump={}",
                            vsharp_source, liverpool->PendingSubmits(), ce, de,
                            dump ? fmt::format("{:#x}+{:#x} {} dumps ago at ce={} de={}",
                                               dump->address, dump->size,
                                               liverpool->ConstDumpSequence() - dump->sequence,
                                               dump->ce_count, dump->de_count)
                                 : std::string("none"));
                        LOG_WARNING(Render_Vulkan,
                                    "Constants {}_{:#x} at {:#x} frame {} cpu_modified={} "
                                    "gpu_modified={} [4..7]={:08x} {:08x} {:08x} {:08x} "
                                    "[47]={:08x}",
                                    stage.hw_stage, stage.pgm_hash, u64(vsharp.base_address),
                                    DebugState.GetFrameNum(),
                                    buffer_cache.IsRegionCpuModified(vsharp.base_address, size),
                                    buffer_cache.IsRegionGpuModified(vsharp.base_address, size),
                                    words[4], words[5], words[6], words[7], words[47]);
                    }
                }
                if (ShouldTraceCrashPage(vsharp.base_address)) {
                    LOG_WARNING(Render_Vulkan,
                                "Crash-page V# shader={}_{:#x} base={:#x} size={:#x} stride={} "
                                "records={:#x} written={} formatted={}",
                                stage.hw_stage, stage.pgm_hash, u64(vsharp.base_address), size,
                                vsharp.GetStride(), vsharp.num_records, desc.is_written,
                                desc.is_formatted);
                }
#if defined(RYTY_GPU) && !defined(NDEBUG)
                if (log_watched) {
                    std::array<u32, 4> head{};
                    const bool read =
                        size != 0 && ReadGuestMemory(head.data(), u64(vsharp.base_address),
                                                     std::min<u64>(size, sizeof(head)));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-030: shader {:#x} use {} buffer {} {} {:#x}+{:#x} stride {} "
                                "records {:#x}: {}; memory {} (DIAG-150)",
                                stage.pgm_hash, watched_bind, buffer_index - 1,
                                desc.is_written ? "write" : "read", u64(vsharp.base_address), size,
                                vsharp.GetStride(), vsharp.num_records,
                                buffer_cache.DescribeRange(vsharp.base_address, size),
                                read ? fmt::format("{:08x} {:08x} {:08x} {:08x}", head[0], head[1],
                                                   head[2], head[3])
                                     : std::string{"unreadable"});
                }
#endif
                if (watched && !desc.is_written && size <= 32_MB) {
                    buffer_cache.RefreshReadPages(vsharp.base_address, size, stage.pgm_hash, false);
                }
                VideoCore::g_gpu_write_kind = "shader";
                VideoCore::g_gpu_write_tag = stage.pgm_hash;
                const auto [buffer, offset] = [&] {
                    Common::PhaseTimer obtain_timer{Common::Phase::BufObtain};
                    if (const auto planned = TakePlannedBuffer(
                            vsharp.base_address, u32(size), desc.is_written, desc.is_formatted)) {
                        return *planned; // PERF-067
                    }
                    return buffer_cache.ObtainBuffer(vsharp.base_address, size, desc.is_written,
                                                     desc.is_formatted);
                }();
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                ctx->push_data.AddOffset(binding.buffer, adjust);
                ctx->buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                ctx->bound_buffers.emplace_back(buffer, offset, size, desc.is_written,
                                           vsharp.base_address);
                if (desc.is_written) {
                    NoteShaderWrite(vsharp.base_address, size); // FIX-123
                    if (DirectHazardDiag()) {
                        NoteWrittenRange(vsharp.base_address, size, stage.pgm_hash); // DIAG-129
                    }
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                ctx->needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                } // D3
            }
        }

        ctx->set_write_sets[ctx->set_write_index] =
            u8(Shader::Backend::StageSet(u32(stage.sw_stage))); // SHD-002
        auto& set_write = ctx->set_writes[ctx->set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &ctx->buffer_infos.back();
        ++binding.buffer;
    }
}

template <typename Run>
bool Rasterizer::ForEachGpuWrittenRun(std::span<const u64> sources, Run&& run) {
    constexpr u64 TrackedAddressLimit = 1ULL << VideoCore::MemoryTracker::MAX_CPU_PAGE_BITS;
    for (u32 begin = Shader::NUM_USER_DATA_REGS; begin < sources.size();) {
        const VAddr address = sources[begin];
        u32 end = begin + 1;
        while (end < sources.size() && address != 0 &&
               sources[end] == address + u64(end - begin) * sizeof(u32)) {
            ++end;
        }
        const u64 size = u64(end - begin) * sizeof(u32);
        if (address != 0 && address + size <= TrackedAddressLimit &&
            buffer_cache.IsRegionGpuModified(address, size) && run(begin, end, address)) {
            return true;
        }
        begin = end;
    }
    return false;
}

bool Rasterizer::FlatSourcesMayChange(const void* rasterizer, std::span<const u64> sources) {
    auto& self = *static_cast<Rasterizer*>(const_cast<void*>(rasterizer));
#ifdef RYTY_GPU
    // The native renderer binds the walked copy as it is (NativeRenderer::BindBuffers): no word
    // is copied again. GT7 always runs on it (FIX-231).
    if (self.native) {
        return false;
    }
#endif
    // Nor is one of a selection made ahead, bound without its sources.
    if (t_selecting_ahead) {
        return false;
    }
    // Otherwise the same test as the copies below: a word they leave alone is the one read.
    return self.ForEachGpuWrittenRun(sources, [](u32, u32, VAddr) { return true; });
}

void Rasterizer::RefreshGpuWrittenConstants(const Shader::Info& stage,
                                            const VideoCore::Buffer& flat_buffer, u64 flat_offset) {
    // The SRT walker copied these dwords from guest memory while recording. A GPU write to that
    // memory is not visible there (and may not have executed yet), so replace the stale values
    // with a copy that runs after earlier GPU work, as hardware scalar loads would.
    u32 refreshed{};
    ForEachGpuWrittenRun(stage.flattened_ud_src, [&](u32 begin, u32 end, VAddr address) {
        const u64 size = u64(end - begin) * sizeof(u32);
        const auto [buffer, buffer_offset] = buffer_cache.ObtainBuffer(address, size, false);
        const vk::BufferCopy copy = {
            .srcOffset = buffer_offset,
            .dstOffset = flat_offset + u64(begin) * sizeof(u32),
            .size = size,
        };
        runtime.CopyBuffer(buffer, &flat_buffer, std::span{&copy, 1});
        refreshed += end - begin;
        return false;
    });
    if (refreshed == 0) {
        return;
    }
    // The copies are tracked writes to the flat buffer; order them before this draw's reads.
    ctx->needs_barrier = true;
    // Each refresh ends the current render pass, so report how often it happens.
    if (const u64 count = ++gpu_constant_refresh_count;
        count >= 1000 && count == next_gpu_constant_refresh_report) {
        next_gpu_constant_refresh_report *= 10;
        LOG_WARNING(Render_Vulkan, "GPU-written flattened constants refreshed for {} bindings",
                    count);
    }
    static constexpr size_t MaxLoggedShaders = 64;
    if (logged_gpu_constant_shaders.size() < MaxLoggedShaders &&
        logged_gpu_constant_shaders.insert(stage.pgm_hash).second) {
        LOG_WARNING(Render_Vulkan,
                    "Refreshing {} GPU-written flattened constants on the GPU for shader {}_{:#x}",
                    refreshed, stage.hw_stage, stage.pgm_hash);
    }
}

} // namespace Vulkan
