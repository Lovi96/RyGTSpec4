// REFACTOR-SGT-308: NativeRenderer's vertex and index buffers, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "ryty_gpu/ryty_vr_probe.h"

namespace Vulkan {

namespace {


// PERF-028's quad corners (vk_rasterizer.cpp).
constexpr std::array<u32, 6> QuadFirstVertex{0, 1, 2, 0, 2, 3};
constexpr std::array<u32, 6> QuadLastVertex{0, 1, 3, 1, 2, 3};

template <typename T>
u32 ExpandQuads(const T* in, u32 count, const std::optional<T> restart,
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
} // namespace


bool NativeRenderer::MirrorKind(char kind) {
    // FIX-177 (diagnosis, SHADGT_NATIVE_MIRRORS=v or i): only vertex or only index ranges mirrored.
    static const char only = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRRORS");
        return env && (env[0] == 'v' || env[0] == 'i') ? env[0] : '\0';
    }();
    return only == '\0' || only == kind;
}

void NativeRenderer::ResolveVertexBuffers(const GraphicsPipeline& pipeline,
                                          const AmdGpu::Regs& regs, VertexIndexState& v) {
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline.GetVertexInputs(v.attributes, v.input_bindings, divisors, guest_buffers,
                             regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    // OPT-004: a draw's attributes mostly read one mesh (~12 V#s a draw in GT Sport races): a
    // range inside the mirror the previous attribute was bound from, while it is there with
    // nothing to copy in, is bound from it without a lookup (what the lookup would return).
    Mirror* near = nullptr;
    u64 near_generation = 0;
    const bool sampled = InPlaceSampled();
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    static const bool probing = [] {
        const char* env = Common::DiagEnv("SHADGT_PROBE_AT");
        return env && *env; // DIAG-170
    }();
    probe_vertices.clear();
#endif
    for (u32 index = 0; index < guest_buffers.size(); ++index) {
        const auto& guest = guest_buffers[index];
        std::optional<std::pair<vk::Buffer, u64>> found;
        u64 size = 0;
        const VAddr base = guest.base_address;
        const u64 sharp_size = guest.GetSize();
#ifndef NDEBUG
        if (GeometryTrace::current) {
            GeometryTrace::Record("vertex_guest", GeometryTrace::current,
                pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash, base, sharp_size,
                (u64(index) << 32) | guest.GetStride());
        }
#endif
        // FIX-178 (diagnosis, SHADGT_NATIVE_VERTEX_NEAR=0): every attribute looked up.
        static const bool near_on = [] {
            const char* env = std::getenv("SHADGT_NATIVE_VERTEX_NEAR");
            return !(env && env[0] == '0');
        }();
        const bool near_allowed = near && near_generation == buffer_generation &&
                                  MirrorOutsideCpuStacks(near->begin, near->end);
        [[maybe_unused]] bool via_near = false; // DIAG-170
        if (near_on && near_allowed && !sampled && base != 0 && sharp_size > 0 &&
            near_generation == buffer_generation && base >= near->begin &&
            base + sharp_size <= near->end && near->dirty_pages.empty()) {
            via_near = true;
            size = sharp_size;
            found = std::pair{vk::Buffer{Handle<VkBuffer_T>(near->buffer->NativeHandle())},
                              u64{base - near->begin}};
            NATIVE_DIAGNOSTIC(++stats.mirror_binds);
            NATIVE_DIAGNOSTIC(++stats.vertex_near);
        } else if (base != 0 && sharp_size > 0 && r.memory->MappedAreaEnd(base, base + 1) != 0) {
            size = r.memory->ClampRangeSize(base, sharp_size);
            found = GuestBuffer(base, size, false, MirrorKind('v')); // FIX-177
            if (sampled) {
                in_place.Note(BoundKind(0), base, size); // NAT-142
            }
            near = found ? Ctx().last_mirror : nullptr;
            near_generation = buffer_generation;
        }
#ifdef RYGT_VR_DEV
        if (const u64 vs = pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash; RytyVr::Probe::Follows(vs)) { // DIAG-GT7-784
            const Region* const over = base && size ? RegionOver(base, size) : nullptr;
            RytyVr::Probe::NoteRead(vs, 'v', index, base, sharp_size, guest.GetStride(), over ? over->begin : FrameShadow(base) ? 1 : 0);
        }
#endif
        v.buffers.push_back(found ? found->first : vk::Buffer{});
        v.offsets.push_back(found ? found->second : 0);
        v.sizes.push_back(found ? size : 0);
        v.strides.push_back(guest.GetStride() > r.instance.GetImageLimits().maxVertexInputBindingStride ? 0u : guest.GetStride()); // FIX-GTS-430
        if (GpuMarkers::On()) { // DIAG-SGT-474
            GpuMarkers::NoteRange('v', base, found ? size : sharp_size, guest.GetStride(), u8(index),
                                  !found     ? 4
                                  : via_near ? 3
                                             : u8(Ctx().last_bound),
                                  index < v.input_bindings.size() &&
                                      v.input_bindings[index].inputRate ==
                                          vk::VertexInputRate::eInstance);
        }
#ifndef NDEBUG
        if (GeometryTrace::current) {
            GeometryTrace::Record("vertex_resolved", GeometryTrace::current,
                index, found ? GeometryTrace::HandleIdentity(static_cast<VkBuffer>(found->first)) : 0,
                found ? found->second : 0, buffer_generation);
            GeometryTrace::Record("vertex_extent", GeometryTrace::current,
                index, found ? size : 0, frame, r.scheduler.CurrentTick());
        }
#endif
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
        {
            // DIAG-211 (diagnosis, SHADGT_DIAG_REGION_COMPARE with SHADGT_WATCH_SHADERS): a watched
            // shader's vertex buffers, how they are bound, every 10th frame.
            static const bool on = [] {
                const char* env = Common::DiagEnv("SHADGT_DIAG_REGION_COMPARE");
                return env != nullptr && env[0] != '4' &&
                       Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
            }();
            if (on && frame % 10 == 0) {
                bool watched = false;
                for (const auto* stage : pipeline.GetStages()) {
                    watched |= stage && IsWatchedShader(stage->pgm_hash);
                }
                if (watched) {
                    std::array<u32, 4> head{};
                    Core::RytyMemory::GuardedCopy(head.data(), reinterpret_cast<const void*>(base),
                                                  std::min<u64>(sharp_size, sizeof(head)));
                    LOG_WARNING(Render_Vulkan, "DIAG-211: frame {} vertex binding {} {:#x}+{:#x} "
                                "stride {} bound {} (offset {:#x}); memory {:08x} {:08x} {:08x} "
                                "{:08x}", frame, index, base, sharp_size, guest.GetStride(),
                                !found                        ? "nowhere"
                                : via_near                    ? "near mirror"
                                : Ctx().last_bound == Bound::Region ? "region"
                                : Ctx().last_bound == Bound::Mirror ? "mirror"
                                                              : "in place",
                                found ? found->second : 0, head[0], head[1], head[2], head[3]);
                    if (found && size <= 512_KB) {
                        CompareRegion(base, size, std::max<u32>(guest.GetStride(), 4u),
                                      found->first, found->second, 0, false); // GPU vs memory
                    }
                }
            }
        }
        if (probing && found && probe_vertices.size() < 2) {
            std::array<u8, 512> bytes{};
            const u64 length = std::min<u64>(size, 512);
            if (Core::RytyMemory::GuardedCopy(bytes.data(), reinterpret_cast<const void*>(base),
                                              length)) {
                std::array<u32, 4> head{};
                std::memcpy(head.data(), bytes.data(), std::min<u64>(length, 16));
                probe_vertices.push_back({base, length, found->first, found->second,
                                          XXH3_64bits(bytes.data(), length),
                                          via_near ? 9u : u32(Ctx().last_bound),
                                          head});
            }
        }
#endif
#ifndef NDEBUG // PERF-SGT-470
        Mirror* bound_mirror = found && near && near_generation == buffer_generation &&
                                       base >= near->begin &&
                                       base + std::max<u64>(size, 1) <= near->end
                                   ? near
                                   : nullptr;
        if (bound_mirror && found->first == vk::Buffer{Handle<VkBuffer_T>(
                                                bound_mirror->buffer->NativeHandle())}) {
            CheckMirrorBind(*bound_mirror, base, size); // FIX-179 (diagnosis)
        }
#endif
    }
}

void NativeRenderer::CheckVertexReach(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                                      bool is_indexed, u32 index_offset) {
#if !defined(NDEBUG)
    // FIX-181 (diagnosis, SHADGT_NATIVE_VERTEX_REACH_CHECK=<n>): every n-th draw, the highest
    // vertex it can read (its indices read from guest memory, or its vertex count) against each
    // vertex V#'s end and the mirror bound there: draws reading past a mirror's end got zeros
    // (the tunnel explosions went away with mirrors 256 KB longer).
    // DIAG-SGT-144 (RyGT #86, debug builds): SHADGT_DIAG_VERTEX_INPUTS=<hex vs hash> logs that
    // draw's vertex attributes and bindings (format, offset, stride, guest base) 8 times.
    static const u64 inputs_hash = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_VERTEX_INPUTS");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : 0ull;
    }();
    static std::atomic<u32> inputs_logged{};
    if (inputs_hash != 0 && pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash == inputs_hash &&
        inputs_logged.fetch_add(1) < 8) {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        VertexInputs<AmdGpu::Buffer> guest_buffers;
        pipeline.GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                 regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
        // Restart indices in the index list, and whether restart is on (patch lists: AMD lacks
        // primitiveTopologyPatchListRestart, so the renderer turns restart off for them).
        if (is_indexed) {
            const bool is16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
            const u32 index_size = is16 ? 2 : 4;
            const VAddr address =
                regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
            const u64 bytes = std::min<u64>(u64(regs.num_indices) * index_size, 1_MB);
            std::vector<u8> indices(bytes);
            u64 restarts = 0, first_restart = ~0ull, max_index = 0;
            const u32 restart_index =
                is16 ? (regs.primitive_restart_index & 0xffff) : regs.primitive_restart_index;
            if (bytes && Core::RytyMemory::GuardedCopy(
                             indices.data(), reinterpret_cast<const void*>(address), bytes)) {
                for (u64 i = 0; i < bytes / index_size; ++i) {
                    const u32 v = is16 ? u32(reinterpret_cast<const u16*>(indices.data())[i])
                                       : reinterpret_cast<const u32*>(indices.data())[i];
                    if (v == restart_index) {
                        ++restarts;
                        first_restart = std::min(first_restart, i);
                    } else {
                        max_index = std::max<u64>(max_index, v);
                    }
                }
            }
            LOG_WARNING(
                Render_Vulkan,
                "DIAG-SGT-144: indices (vs {:#x}): primitive type {} restart enabled {} index "
                "{:#x} 16-bit {} count {}: {} restart indices (first at {}), max other {}; "
                "patch list restart supported {}",
                inputs_hash, u32(regs.primitive_type), regs.enable_primitive_restart & 1,
                restart_index, is16, regs.num_indices, restarts,
                first_restart == ~0ull ? -1ll : static_cast<long long>(first_restart), max_index,
                r.instance.IsPatchListRestartSupported());
        }
        for (const auto& a : attributes) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-SGT-144: vertex input (vs {:#x}): location {} binding {} format {} "
                        "offset {}",
                        inputs_hash, a.location, a.binding, vk::to_string(a.format), a.offset);
        }
        for (u32 i = 0; i < guest_buffers.size(); ++i) {
            const auto& g = guest_buffers[i];
            LOG_WARNING(
                Render_Vulkan,
                "DIAG-SGT-144: vertex binding {}: stride {} rate {} guest base {:#x} (mod 4 = {}) "
                "V# stride {} records {} size {} indices {} indexed {}",
                bindings[i].binding, bindings[i].stride,
                bindings[i].inputRate == vk::VertexInputRate::eInstance ? "instance" : "vertex",
                g.base_address, g.base_address % 4, g.GetStride(), g.num_records, g.GetSize(),
                regs.num_indices, is_indexed);
        }
    }
    static const u32 every = [] {
        const char* env = std::getenv("SHADGT_NATIVE_VERTEX_REACH_CHECK");
        return env && *env ? u32(std::strtoull(env, nullptr, 10)) : 0u;
    }();
    if (every == 0 || ++reach_check_counter % every != 0) {
        return;
    }
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline.GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                             regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    if (guest_buffers.empty()) {
        return;
    }
    const auto [vertex_offset, instance_offset] =
        DrawOffsets(regs, pipeline.GetStage(Shader::SwStage::Vertex), pipeline.GetFetchShader());
    u64 max_index = 0;
    const u32 count = regs.num_indices;
    if (is_indexed) {
        const bool is16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
        const u32 index_size = is16 ? 2 : 4;
        const VAddr address =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
        const u64 bytes = std::min<u64>(u64(count) * index_size, 1_MB);
        static thread_local std::vector<u8> indices;
        indices.resize(bytes);
        if (bytes == 0 ||
            !Core::RytyMemory::GuardedCopy(indices.data(), reinterpret_cast<const void*>(address),
                                           bytes)) {
            return;
        }
        const bool restart = regs.enable_primitive_restart & 1;
        const u32 restart_index = regs.primitive_restart_index;
        for (u64 i = 0; i < bytes / index_size; ++i) {
            const u32 value = is16 ? u32(reinterpret_cast<const u16*>(indices.data())[i])
                                   : reinterpret_cast<const u32*>(indices.data())[i];
            if (restart && value == (is16 ? (restart_index & 0xffff) : restart_index)) {
                continue;
            }
            max_index = std::max<u64>(max_index, value);
        }
    } else {
        max_index = count == 0 ? 0 : count - 1;
    }
    NATIVE_DIAGNOSTIC(++stats.reach_checks);
    for (u32 i = 0; i < guest_buffers.size(); ++i) {
        const auto& guest = guest_buffers[i];
        const u64 stride = guest.GetStride();
        if (stride == 0) {
            continue;
        }
        const bool per_instance = bindings[i].inputRate == vk::VertexInputRate::eInstance;
        const u64 divisor = per_instance ? std::max<u32>(bindings[i].divisor, 1) : 1;
        const u64 instances = std::max<u32>(regs.num_instances.NumInstances(), 1);
        const u64 last = per_instance ? u64(instance_offset) + (instances - 1) / divisor
                                      : u64(vertex_offset) + max_index;
        const VAddr base = guest.base_address;
        const VAddr sharp_end = base + guest.GetSize();
        const VAddr reach = base + (last + 1) * stride;
        if (reach <= sharp_end) {
            continue;
        }
        NATIVE_DIAGNOSTIC(++stats.reach_past_sharp);
        const Mirror* mirror = MirrorHolding(base, 1);
        const bool past_mirror = mirror && reach > mirror->end;
        NATIVE_DIAGNOSTIC(stats.reach_past_mirror += past_mirror ? 1 : 0);
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-181: draw (vs {:#x}) binding {} ({}) V# {:#x} stride {} records {} "
                        "reads to element {} (vertex offset {}, max index {}, instance offset {}, "
                        "{} instances): {:#x} past the V#'s end{}",
                        pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash, i,
                        per_instance ? "per instance" : "per vertex", base, stride,
                        guest.num_records, last, vertex_offset, max_index, instance_offset,
                        instances, reach - sharp_end,
                        mirror ? fmt::format(", mirror {:#x}+{:#x}{}", mirror->begin,
                                             mirror->end - mirror->begin,
                                             past_mirror ? " (past its end too)" : "")
                               : std::string{});
        }
    }
#endif
}

void NativeRenderer::CheckMirrorBind(Mirror& mirror, VAddr base, u64 size) {
#if !defined(NDEBUG)
    // FIX-179 (diagnosis, SHADGT_NATIVE_MIRROR_CHECK=<n>): every n-th vertex range bound from a
    // mirror, the mirror's bytes and guest memory's bytes there are copied out side by side right
    // before the draw (the GPU's view of both at that point) and compared once the GPU is done.
    static const u32 every = [] {
        const char* env = std::getenv("SHADGT_NATIVE_MIRROR_CHECK");
        return env && *env ? u32(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    if (every == 0) {
        return;
    }
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    for (auto it = mirror_checks.begin(); it != mirror_checks.end();) {
        if (it->tick > done) {
            ++it;
            continue;
        }
        const u8* a = it->buffer->Mapped();
        const u8* b = a + it->size;
        u64 first = it->size, last = 0, differ = 0;
        for (u64 i = 0; i < it->size; ++i) {
            if (a[i] != b[i]) {
                first = std::min(first, i);
                last = i;
                ++differ;
            }
        }
        NATIVE_DIAGNOSTIC(++stats.mirror_checks);
        if (differ != 0) {
            NATIVE_DIAGNOSTIC(++stats.mirror_check_differ);
            static std::atomic<u32> logged{};
            if (Sample(logged)) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-179: vertex range {:#x}+{:#x} (frame {}): mirror {:#x}+{:#x} "
                            "differs from guest memory in {} bytes ({:#x}..{:#x}); mirror made or "
                            "copied in last at frame {}, {} dirty pages then",
                            it->base, it->size, it->frame, it->mirror_begin, it->mirror_size,
                            differ, first, last, it->mirror_used, it->dirty);
            }
        }
        it = mirror_checks.erase(it);
    }
    if (++mirror_check_counter % every != 0 || mirror_checks.size() >= 64) {
        return;
    }
    const u64 bytes = std::min<u64>(size, 16_KB) & ~u64{3};
    if (bytes == 0) {
        return;
    }
    auto* direct = r.buffer_cache.GetDirectMemory();
    if (!direct || !direct->EnsureImported(base, bytes)) {
        return;
    }
    auto buffer = device->CreateBuffer({.size = bytes * 2,
                                        .usage = Native::Rhi::BufferUsageStorage |
                                                 Native::Rhi::BufferUsageTransferDst,
                                        .memory = Native::Rhi::MemoryKind::Readback,
                                        .name = "mirror check"});
    if (!buffer || !buffer->Mapped()) {
        return;
    }
    Stream& s = Begin();
    GlobalBarrier();
    const vk::Buffer dst{Handle<VkBuffer_T>(buffer->NativeHandle())};
    s.cmd.copyBuffer(vk::Buffer{Handle<VkBuffer_T>(mirror.buffer->NativeHandle())}, dst,
                     vk::BufferCopy{.srcOffset = base - mirror.begin, .dstOffset = 0,
                                    .size = bytes});
    direct->ForEachPart(base, bytes,
                        [&](const VideoCore::Buffer& view, u64 view_offset, u64 offset,
                            u64 part) {
                            s.cmd.copyBuffer(view.Handle(), dst,
                                             vk::BufferCopy{.srcOffset = view_offset,
                                                            .dstOffset = bytes + offset,
                                                            .size = part});
                        });
    s.buffers_written = true;
    mirror_checks.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, bytes, base,
                             frame, mirror.begin, mirror.end - mirror.begin, mirror.used_frame,
                             mirror.dirty_pages.size()});
#endif
}

bool NativeRenderer::ResolveIndices(const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
                                    bool quad_triangles, VertexIndexState& v) {
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    v.index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    v.index_count = regs.num_indices;
    if (GpuMarkers::On()) { // DIAG-SGT-474: the guest's indices (quads: before they are expanded)
        auto& in = GpuMarkers::Inputs();
        in.index_size = is_indexed ? u8(index_size) : 0;
        in.quads = quad_triangles;
        if (is_indexed) {
            const VAddr address =
                regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
            GpuMarkers::NoteRange('i', address, u64(regs.num_indices) * index_size, 0, 0,
                                  quad_triangles ? 5 : 4); // 4 until GuestBuffer finds it
        }
    }
    if (quad_triangles) {
        const auto& corners =
            regs.polygon_control.provoking_vtx_last == AmdGpu::ProvokingVtxLast::Last
                ? QuadLastVertex
                : QuadFirstVertex;
        const u32 count = regs.num_indices;
        const u32 max_indices = count / 4 * 6;
        v.index_count = 0;
        if (max_indices == 0) {
            return true;
        }
        if (!is_indexed) {
            const auto [buffer, offset, data] = Allocate(u64(max_indices) * sizeof(u32), 4);
            auto* out = reinterpret_cast<u32*>(data);
            for (u32 quad = 0; quad + 4 <= count; quad += 4) {
                for (const u32 corner : corners) {
                    *out++ = quad + corner;
                }
            }
            v.index_buffer = buffer;
            v.index_offset = offset;
            v.index_type = vk::IndexType::eUint32;
            v.index_count = max_indices;
            return true;
        }
        const VAddr address =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
        if (!Native::Readable(reinterpret_cast<const void*>(address), u64(count) * index_size)) {
            return false; // NAT-106: indices the CPU can't read
        }
        const bool restart = (regs.enable_primitive_restart & 1) != 0;
        const auto [buffer, offset, data] = Allocate(u64(max_indices) * index_size, 4);
        if (is_index16) {
            v.index_count = ExpandQuads<u16>(
                reinterpret_cast<const u16*>(address), count,
                restart ? std::optional<u16>{u16(regs.primitive_restart_index)} : std::nullopt,
                corners, reinterpret_cast<u16*>(data));
        } else {
            v.index_count = ExpandQuads<u32>(
                reinterpret_cast<const u32*>(address), count,
                restart ? std::optional<u32>{regs.primitive_restart_index} : std::nullopt,
                corners, reinterpret_cast<u32*>(data));
        }
        v.index_buffer = buffer;
        v.index_offset = offset;
        return true;
    }
    if (!is_indexed) {
        return true;
    }
    const VAddr address =
        regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
    const auto found =
        GuestBuffer(address, u64(regs.num_indices) * index_size, false, MirrorKind('i')); // FIX-177
    if (!found) {
        return false;
    }
    if (InPlaceSampled()) {
        in_place.Note(BoundKind(1), address, u64(regs.num_indices) * index_size); // NAT-142
    }
    if (GpuMarkers::On()) { // DIAG-SGT-474: how the indices noted above were found
        auto& in = GpuMarkers::Inputs();
        for (u32 i = in.count; i-- > 0;) {
            if (in.ranges[i].kind == 'i') {
                in.ranges[i].bound = u8(Ctx().last_bound);
                break;
            }
        }
    }
    v.index_buffer = found->first;
    v.index_offset = found->second;
    return true;
}

void NativeRenderer::RecordVertexIndex(const VertexIndexState& v) {
    Stream& s = Ctx().stream;
    const CmdBuf cmdbuf{s.cmd};
    const bool dynamic_input = r.instance.IsVertexInputDynamicState();
    // OPT-005: what the list already has is not recorded again (vertex input state and vertex
    // and index bindings outlive pipeline binds; the list's other pipelines are compute).
    const bool known = s.vertex_state_known;
    s.vertex_state_known = true;
    if (dynamic_input) {
        if (!known || !std::ranges::equal(s.input_bindings, v.input_bindings) ||
            !std::ranges::equal(s.attributes, v.attributes)) {
            cmdbuf.setVertexInputEXT(v.input_bindings, v.attributes);
            s.input_bindings.assign(v.input_bindings.begin(), v.input_bindings.end());
            s.attributes.assign(v.attributes.begin(), v.attributes.end());
        } else {
            NATIVE_DIAGNOSTIC(++stats.vertex_skipped);
        }
    }
    if (const u32 count = static_cast<u32>(v.buffers.size()); count != 0) {
        const bool same = known && std::ranges::equal(s.vertex_buffers, v.buffers) &&
                          std::ranges::equal(s.vertex_offsets, v.offsets) &&
                          (dynamic_input || (std::ranges::equal(s.vertex_sizes, v.sizes) &&
                                             std::ranges::equal(s.vertex_strides, v.strides)));
        if (!same) {
            if (dynamic_input) {
                cmdbuf.bindVertexBuffers(0, count, v.buffers.data(), v.offsets.data());
            } else {
                cmdbuf.bindVertexBuffers2(0, count, v.buffers.data(), v.offsets.data(),
                                          v.sizes.data(), v.strides.data());
            }
            s.vertex_buffers.assign(v.buffers.begin(), v.buffers.end());
            s.vertex_offsets.assign(v.offsets.begin(), v.offsets.end());
            s.vertex_sizes.assign(v.sizes.begin(), v.sizes.end());
            s.vertex_strides.assign(v.strides.begin(), v.strides.end());
        }
    }
    if (v.index_buffer) {
        if (!known || s.index_buffer != v.index_buffer || s.index_offset != v.index_offset ||
            s.index_type != v.index_type) {
            cmdbuf.bindIndexBuffer(v.index_buffer, v.index_offset, v.index_type);
            s.index_buffer = v.index_buffer;
            s.index_offset = v.index_offset;
            s.index_type = v.index_type;
        }
    }
}

} // namespace Vulkan
