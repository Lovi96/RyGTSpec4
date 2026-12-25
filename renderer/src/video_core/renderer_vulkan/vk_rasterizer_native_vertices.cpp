// REFACTOR-SGT-308: NativeRenderer's vertex and index buffers, moved from vk_rasterizer_native.cpp.
#include "ryty_gpu/ryty_vr_ab.h"
#include "common/read_once.h"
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
                                          const AmdGpu::Regs& regs, VertexIndexState& v,
                                          const AmdGpu::Buffer* raw) {
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline.GetVertexInputs(v.attributes, v.input_bindings, divisors, guest_buffers,
                             regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1, raw);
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
            near->Ask(base, sharp_size); // PERF-GT7-880
            NoteGraphicsUse(base, sharp_size); // PERF-GT7-888: the copy that fills a new mirror reads it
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
        if (found && !via_near && Ctx().last_bound != Bound::Mirror) CheckUse(base, size, pipeline.GetStage(Shader::SwStage::Vertex).pgm_hash);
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
            s.vertex_layout = 0; // FEAT-SGT-090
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
    RecordIndexBuffer(v, known);
}

void NativeRenderer::RecordIndexBuffer(const VertexIndexState& v, bool known) {
    Stream& s = Ctx().stream;
    if (v.index_buffer) {
        if (!known || s.index_buffer != v.index_buffer || s.index_offset != v.index_offset ||
            s.index_type != v.index_type) {
            s.cmd.bindIndexBuffer(v.index_buffer, v.index_offset, v.index_type);
            s.index_buffer = v.index_buffer;
            s.index_offset = v.index_offset;
            s.index_type = v.index_type;
        }
    }
}

// FEAT-SGT-090: GT7 draws the same meshes every frame, in nearly the same order. What their V#s and
// indices resolve to is kept, in a record a draw finds by the V#s' bytes and reads in the order of
// the frame before; a match looks up no buffer, builds no layout and compares no arrays of them.
u64 NativeRenderer::VertexCut() const {
    // As a buffer memo's cut (BindBuffers, by range), without the imported views: a record binds
    // from regions and mirrors only.
    return PerFrameEnd() + (1 + unmap_generation.load(std::memory_order_acquire) +
                            (buffer_hard_generation << 32)) *
                               0x9E3779B97F4A7C15ull;
}

bool NativeRenderer::OwnsSource(VertexSource& source) {
    const VAddr begin = source.Begin();
    const u64 size = source.hull_size;
    const auto is = [&](const auto& owner) {
        return owner.begin <= begin && owner.end >= begin + size && owner.begin == source.zero &&
               owner.buffer &&
               vk::Buffer{Handle<VkBuffer_T>(owner.buffer->NativeHandle())} == source.buffer;
    };
    if (Region* const region = RegionOver(begin, size)) {
        source.owner = region;
        return is(*region);
    }
    Mirror* const mirror = MirrorHolding(begin, size);
    source.owner = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(mirror) | 1);
    return mirror && is(*mirror);
}

const AmdGpu::Buffer* NativeRenderer::RawVertexSharps() {
    const auto& records = Ctx().vertex_records;
    return records && records->key_known ? records->sharps : nullptr;
}

/// PERF-GT7-907: what became of the draws that asked for a record, a picture, in the log every 600.
namespace VertexRecordCheck {
static void Count(Native::MemoCounter what, u64 frame) {
    static std::array<std::atomic<u64>, Native::MemoCounters> counts{};
    static std::atomic<u64> since{0};
    counts[what].fetch_add(1, std::memory_order_relaxed);
    u64 from = since.load(std::memory_order_relaxed);
    if (from != 0 && frame < from + 600) return;
    if (!since.compare_exchange_strong(from, frame)) return;
    const auto each = [&](Native::MemoCounter which) { return double(counts[which].exchange(0)) / double(std::max<u64>(frame - from, 1)); };
    const double hit = each(Native::MemoVertexHit), none = each(Native::MemoVertexNone), cut = each(Native::MemoVertexCut), touched = each(Native::MemoVertexTouched),
                 refused = each(Native::MemoVertexInPlace), pending = each(Native::MemoVertexPending), other = each(Native::MemoVertexNotPlain), differed = each(Native::MemoVertexDiffered);
    if (from != 0) {
        std::fprintf(stderr, "[vertices] PERF-GT7-907: a frame: %.0f draws from a record; not: %.0f none, %.0f can have none, %.0f cut, %.0f touched, %.0f pending, %.0f not plain; %.3f DIFFERED from the lookup\n",
                     hit, none, refused, cut, touched, pending, other, differed);
    }
}
} // namespace VertexRecordCheck

const NativeRenderer::VertexRecord* NativeRenderer::FindVertexRecord(
    const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
    VertexIndexState& v) {
#if defined(NDEBUG)
    static constinit Common::ReadOnce<bool> allowed_once;
    const bool allowed = allowed_once([&] {
        return !Common::DiagnosticsBuilt && MirrorKind('v') && MirrorKind('i') &&
                                r.instance.IsVertexInputDynamicState();
    });
#else
    static constexpr bool allowed = false; // debug builds watch every buffer
#endif
    auto& owned = Ctx().vertex_records;
    if (owned) owned->key_known = false;
    if (!allowed || !Native::VertexRecordsOn() || !RytyVr::Ab::Side('r')) {
        return nullptr;
    }
    if (!owned) owned = std::make_unique<VertexRecords>();
    VertexRecords& c = *owned;
    const bool checked = Native::VertexRecordsChecked();
    const auto no = [&](Native::MemoCounter why) -> const VertexRecord* {
        Native::MemoCount(why);
        if (checked) VertexRecordCheck::Count(why, frame);
        return nullptr;
    };
    if (GpuMarkers::On() || InPlaceSampled()) {
        return no(Native::MemoVertexNotPlain);
    }
    // PERF-SGT-491: the V#s as the command thread read them for this draw, with their number; else read here.
    const auto* given = r.Rec().vertices;
    if (given && (Shader::t_replay || Common::t_read_capture || Common::t_guest_read_log ||
                  given->count != pipeline.GetFetchShader().attributes.size())) {
        given = nullptr;
    }
    int count = -1;
    if (given && g_check_lookups && (++c.given_turn & 255) == 0) {
        CountStage(StageCount::VerticesChecked);
        count = pipeline.ReadRawVertexSharps(c.raw);
        if (count >= 0 && (count != int(given->count) ||
                           std::memcmp(c.raw.data(), given->sharps.data(), size_t(count) * sizeof(AmdGpu::Buffer)) != 0)) {
            CountStage(StageCount::VerticesDiffered);
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1) < 20) {
                LOG_WARNING(Render_Vulkan, "PERF-SGT-491: a draw's vertex V#s ({} and {}) are not those the command thread "
                            "read", count, given->count);
            }
            given = nullptr;
        }
    }
    if (given) {
        CountStage(StageCount::Vertices);
        count = int(given->count);
        c.sharps = given->sharps.data();
    } else {
        if (count < 0) count = pipeline.ReadRawVertexSharps(c.raw);
        c.sharps = c.raw.data();
    }
    if (count < 0 || count > int(VertexRecord::MaxAttributes)) {
        return no(Native::MemoVertexNotPlain);
    }
    // The key.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const VAddr index_address =
        is_indexed ? regs.index_base_address.Address<VAddr>() +
                         u64(index_offset) * (is_index16 ? sizeof(u16) : sizeof(u32))
                   : 0;
    const XXH128_hash_t hash =
        given        ? XXH128_hash_t{.low64 = given->number, .high64 = ~u64{0}}
        : count != 0 ? XXH3_128bits(c.raw.data(), size_t(count) * sizeof(AmdGpu::Buffer))
                     : XXH128_hash_t{};
    const u64 rates = u64(regs.vgt_instance_step_rate_0) | u64(regs.vgt_instance_step_rate_1) << 32;
    c.key = VertexKey{
        .lo = hash.low64 ^ (rates * 0xC2B2AE3D27D4EB4Full),
        .hi = hash.high64,
        .index = index_address | u64(!is_indexed ? 0 : is_index16 ? 1 : 2) << 56,
        .index_count = is_indexed ? u32(regs.num_indices) : 0u,
        .pipeline = pipeline.Serial(),
    };
    u64 mixed = c.key.lo ^ (c.key.index * 0x9E3779B97F4A7C15ull);
    mixed ^= (u64(c.key.index_count) << 32 | c.key.pipeline) * 0x165667B19E3779F9ull;
    mixed ^= mixed >> 29;
    mixed *= 0xBF58476D1CE4E5B9ull;
    mixed ^= mixed >> 32;
    c.mixed = mixed;
    c.count = u32(count);
    c.stale = VertexRecords::None;
    c.key_known = true;
    // The next record of the last frame's order, or one near; else by the index.
    const u32 tag = u32(mixed >> 32);
    u32 number = VertexRecords::None;
    for (size_t at = c.cursor, end = std::min(c.cursor + 8, c.order_last.size()); at < end; ++at) {
        if (u32(c.order_last[at] >> 32) != tag) continue;
        const u32 candidate = u32(c.order_last[at]);
        if (c.pool[candidate].key == c.key) {
            number = candidate;
            c.cursor = at + 1;
            Native::MemoCount(Native::MemoVertexNext);
            break;
        }
    }
    if (number == VertexRecords::None) {
        const size_t slot = mixed & (VertexRecords::IndexSlots - 1);
        u32 candidate = c.index[slot];
        if (candidate == VertexRecords::None || !(c.pool[candidate].key == c.key)) candidate = c.index[slot ^ 1]; // PERF-GT7-907: two may share a place
        if (candidate == VertexRecords::None || !(c.pool[candidate].key == c.key)) {
            if (const auto& refused = c.refused[mixed & (c.refused.size() - 1)]; refused.mixed == mixed && frame < refused.until) {
                c.key_known = false; // none will be made
                return no(Native::MemoVertexInPlace);
            }
            return no(Native::MemoVertexNone);
        }
        number = candidate;
        if (const u32 place = c.place[number]; place != VertexRecords::None && place >= c.cursor) {
            c.cursor = size_t(place) + 1;
        }
    }
    if (c.cursor < c.order_last.size()) {
        const auto* next = reinterpret_cast<const char*>(&c.pool[u32(c.order_last[c.cursor])]);
        _mm_prefetch(next, _MM_HINT_T0);
        _mm_prefetch(next + 64, _MM_HINT_T0);
    }
    VertexRecord& record = c.pool[number];
    c.stale = number; // unless it holds
    // Whether it holds: what GuestBuffer asks of a memo, once for each region or mirror.
    SortRegionWrites();
    if (record.cut != VertexCut()) {
        return no(Native::MemoVertexCut);
    }
    if (record.epoch != buffer_generation) {
        for (u32 i = 0; i < record.sources; ++i) {
            auto& source = record.source[i];
            if (BuffersUntouched(record.epoch, source.Begin(), source.End()) != 1) {
                VertexSource now = source; // found again, it may be the same one
                if (!OwnsSource(now) || now.owner != source.owner) {
                    return no(Native::MemoVertexTouched);
                }
            }
        }
        record.epoch = buffer_generation;
    }
    // The ranges the draw reads, as the lookup asks for them: between a mesh's vertices and its indices may lie others.
    const u64 index_size = is_indexed ? u64(regs.num_indices) * (is_index16 ? 2 : 4) : 0;
    const auto each_range = [&](auto&& take) {
        const auto& attributes = pipeline.GetFetchShader().attributes;
        VAddr from = 0, to = 0;
        u32 at = VertexRecord::NullSource;
        for (u32 i = 0; i < c.count; ++i) {
            const u32 source = u32(record.source_map >> (i * 3)) & 7;
            if (source == VertexRecord::NullSource) continue;
            const VAddr begin = c.sharps[i].base_address + (record.fetch_offsets ? attributes[i].inst_offset : 0), end = begin + c.sharps[i].GetSize();
            if (source == at && begin <= to && end >= from) {
                from = std::min(from, begin), to = std::max(to, end);
                continue;
            }
            if (at != VertexRecord::NullSource) take(at, from, to - from);
            at = source, from = begin, to = end;
        }
        if (at != VertexRecord::NullSource) take(at, from, to - from);
        if (record.index_source != VertexRecord::NullSource && index_size != 0) take(u32(record.index_source), index_address, index_size);
    };
    const auto held = [&](const Region* region, u32 number) {
        bool any = false;
        each_range([&](u32 source, VAddr begin, u64 size) { any |= source == number && region->HeldOver(begin, size); });
        return any;
    };
    for (u32 i = 0; i < record.sources; ++i) {
        const auto& source = record.source[i];
        if (Mirror* const mirror = source.MirrorOf()) {
            if (!mirror->dirty_pages.empty() || !MirrorOutsideCpuStacks(mirror->begin, mirror->end)) {
                return no(Native::MemoVertexPending);
            }
            if (mirror->used_frame != frame) mirror->used_frame = frame;
        } else if (Region* const region = source.RegionOf(); !region->dirty_pages.empty() || (region->HeldOver(source.Begin(), source.hull_size) && held(region, i))) { // PERF-GT7-720
            return no(Native::MemoVertexPending);
        }
    }
    each_range([&](u32, VAddr begin, u64 size) { NoteGraphicsUse(begin, size); }); // PERF-GT7-888; 880's notes were made with the record, and stay
    // It does: the addresses to bind and the indices.
    for (u32 i = 0; i < c.count; ++i) {
        c.bases[i] = c.sharps[i].base_address;
    }
    if (record.fetch_offsets) {
        const auto& attributes = pipeline.GetFetchShader().attributes;
        for (u32 i = 0; i < c.count; ++i) c.bases[i] += attributes[i].inst_offset;
    }
    v.index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    v.index_count = regs.num_indices;
    v.index_buffer = vk::Buffer{};
    v.index_offset = 0;
    if (record.index_source != VertexRecord::NullSource) {
        const auto& source = record.source[record.index_source];
        v.index_buffer = source.buffer;
        v.index_offset = index_address - source.zero;
    }
    if (checked || Native::g_setup_verify.load(std::memory_order_relaxed)) {
        static thread_local VertexIndexState kept, full;
        kept = v;
        FillVertexState(record, kept);
        full = {};
        ResolveVertexBuffers(pipeline, regs, full, c.sharps);
        const bool found = ResolveIndices(regs, is_indexed, index_offset, false, full);
        const bool same_layout = std::ranges::equal(kept.attributes, full.attributes) &&
                                 std::ranges::equal(kept.input_bindings, full.input_bindings);
        const bool same_vertices = std::ranges::equal(kept.buffers, full.buffers) &&
                                   std::ranges::equal(kept.offsets, full.offsets);
        const bool same_indices = found && kept.index_buffer == full.index_buffer &&
                                  kept.index_offset == full.index_offset &&
                                  kept.index_type == full.index_type &&
                                  kept.index_count == full.index_count;
        Native::MemoCount(Native::MemoVertexVerified);
        if (!same_layout || !same_vertices || !same_indices) {
            Native::MemoCount(Native::MemoVertexDiffered);
            if (checked) VertexRecordCheck::Count(Native::MemoVertexDiffered, frame);
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
                LOG_WARNING(Render_Vulkan,
                            "FEAT-SGT-090: a vertex record is not what the lookup finds: layout {}, "
                            "buffers {}, indices {} ({} attributes, {} sources)",
                            same_layout, same_vertices, same_indices, record.attributes,
                            record.sources);
            }
            return nullptr; // looked up in full, and its record made again
        }
    }
    c.stale = VertexRecords::None;
    c.used[number] = u32(frame);
    if (c.order_now.size() < VertexRecords::MaxOrder) c.order_now.push_back(u64(tag) << 32 | number);
    Native::MemoCount(Native::MemoVertexHit);
    if (checked) VertexRecordCheck::Count(Native::MemoVertexHit, frame);
    return &record;
}

u32 NativeRenderer::VertexLayoutNumber(const VertexIndexState& v) {
    VertexRecords& c = *Ctx().vertex_records;
    u64 hash = v.attributes.size() * 0x9E3779B97F4A7C15ull;
    const auto mix = [&](u64 value) {
        hash = (hash ^ value) * 0xC2B2AE3D27D4EB4Full;
        hash ^= hash >> 31;
    };
    for (const auto& a : v.attributes) {
        mix(u64(a.location) << 32 | a.binding);
        mix(u64(u32(a.format)) << 32 | a.offset);
    }
    for (const auto& b : v.input_bindings) {
        mix(u64(b.binding) << 32 | b.stride);
        mix(u64(u32(b.inputRate)) << 32 | b.divisor);
    }
    if (const auto it = c.layout_numbers.find(hash); it != c.layout_numbers.end()) {
        const VertexLayout& known = *c.layouts[it->second - 1];
        return std::ranges::equal(known.attributes, v.attributes) &&
                       std::ranges::equal(known.bindings, v.input_bindings)
                   ? it->second
                   : 0;
    }
    if (c.layouts.size() >= 16384) {
        return 0;
    }
    c.layouts.push_back(std::make_unique<VertexLayout>(VertexLayout{
        .attributes = {v.attributes.begin(), v.attributes.end()},
        .bindings = {v.input_bindings.begin(), v.input_bindings.end()},
    }));
    const u32 number = u32(c.layouts.size());
    c.layout_numbers.emplace(hash, number);
    return number;
}

void NativeRenderer::MakeVertexRecord(const GraphicsPipeline& pipeline, const VertexIndexState& v) {
    auto& owned = Ctx().vertex_records;
    if (!owned || !owned->key_known) {
        return;
    }
    VertexRecords& c = *owned;
    if (v.buffers.size() != c.count) {
        return;
    }
    VertexRecord made{.key = c.key};
    const auto refuse = [&](Native::MemoCounter why) { // PERF-GT7-907
        Native::MemoCount(why);
        c.refused[c.mixed & (c.refused.size() - 1)] = {c.mixed, frame + 120 + (c.mixed >> 20 & 63)};
    };
    const auto source_of = [&](vk::Buffer buffer, VAddr address, u64 size, u64 offset) -> u32 {
        const VAddr zero = address - offset;
        u32 i = 0;
        while (i < made.sources &&
               !(made.source[i].buffer == buffer && made.source[i].zero == zero)) {
            ++i;
        }
        if (i == VertexRecord::MaxSources || offset + size > ~u32{0}) {
            return VertexRecord::NullSource;
        }
        auto& source = made.source[i];
        if (i == made.sources) {
            ++made.sources;
            source = {.buffer = buffer, .zero = zero, .hull = u32(offset), .hull_size = u32(size)};
        } else {
            const u32 end = std::max(source.hull + source.hull_size, u32(offset + size));
            source.hull = std::min(source.hull, u32(offset));
            source.hull_size = end - source.hull;
        }
        return i;
    };
    const auto& attributes = pipeline.GetFetchShader().attributes;
    for (u32 i = 0; i < c.count; ++i) {
        const auto& raw = c.sharps[i];
        const VAddr base = raw.base_address + attributes[i].inst_offset;
        made.fetch_offsets |= attributes[i].inst_offset != 0;
        u32 source = VertexRecord::NullSource;
        if (v.buffers[i]) {
            source = source_of(v.buffers[i], base, v.sizes[i], v.offsets[i]);
            if (source == VertexRecord::NullSource) {
                refuse(Native::MemoVertexWide);
                return;
            }
        } else if (base != 0 && raw.GetSize() != 0) {
            Native::MemoCount(Native::MemoVertexNoOwner); // not mapped now: may be later
            return;
        }
        made.source_map |= u64(source) << (i * 3);
    }
    if (v.index_buffer) {
        const VAddr address = c.key.index & ((u64{1} << 56) - 1);
        const u64 size = u64(c.key.index_count) * (v.index_type == vk::IndexType::eUint16 ? 2 : 4);
        const u32 source = source_of(v.index_buffer, address, size, v.index_offset);
        if (source == VertexRecord::NullSource) {
            refuse(Native::MemoVertexWide);
            return;
        }
        made.index_source = u8(source);
    }
    for (u32 i = 0; i < made.sources; ++i) {
        // GT7's per-frame memory and the listed ranges are read in place or from a region by turns
        // (FIX-GTS-520), and hold new data each frame; a range read in place has no owner, and may
        // get a mirror any time.
        if (ListedInPlace(made.source[i].Begin(), made.source[i].hull_size)) {
            refuse(Native::MemoVertexListed);
            return;
        }
        if (!OwnsSource(made.source[i])) {
            refuse(Native::MemoVertexInPlace);
            return;
        }
    }
    made.layout = VertexLayoutNumber(v);
    if (made.layout == 0) {
        Native::MemoCount(Native::MemoVertexFull);
        return;
    }
    made.attributes = u8(c.count);
    made.epoch = buffer_generation;
    made.cut = VertexCut();
    u32 number = c.stale;
    if (number == VertexRecords::None) {
        if (c.made < VertexRecords::Count) {
            number = c.made++;
        } else {
            // One no draw of this frame or the last used.
            for (u32 tries = 0; tries < 256 && number == VertexRecords::None; ++tries) {
                const u32 at = c.hand;
                c.hand = (c.hand + 1) % VertexRecords::Count;
                if (u32(frame) - c.used[at] > 1) number = at;
            }
            if (number == VertexRecords::None) {
                Native::MemoCount(Native::MemoVertexFull);
                return;
            }
        }
    }
    c.pool[number] = made;
    c.used[number] = u32(frame);
    size_t slot = c.mixed & (VertexRecords::IndexSlots - 1);
    if (const u32 here = c.index[slot], other = c.index[slot ^ 1]; here != VertexRecords::None && here != number &&
        (other == VertexRecords::None || other == number || c.used[other] < c.used[here])) slot ^= 1;
    c.index[slot] = number;
    if (c.order_now.size() < VertexRecords::MaxOrder) {
        c.order_now.push_back((c.mixed & ~u64{0xFFFFFFFF}) | number);
    }
    Native::MemoCount(Native::MemoVertexMade);
    Native::MemoCount(Native::MemoVertexAttributes, made.attributes);
    Native::MemoCount(Native::MemoVertexSources, made.sources);
}

void NativeRenderer::FillVertexState(const VertexRecord& record, VertexIndexState& v) {
    const VertexRecords& c = *Ctx().vertex_records;
    const VertexLayout& layout = *c.layouts[record.layout - 1];
    v.attributes.assign(layout.attributes.begin(), layout.attributes.end());
    v.input_bindings.assign(layout.bindings.begin(), layout.bindings.end());
    v.buffers.clear();
    v.offsets.clear();
    v.sizes.clear();
    v.strides.clear();
    for (u32 i = 0; i < record.attributes; ++i) {
        const u32 at = u32(record.source_map >> (i * 3)) & 7;
        const bool found = at != VertexRecord::NullSource;
        const VertexSource source = found ? record.source[at] : VertexSource{};
        v.buffers.push_back(source.buffer);
        v.offsets.push_back(found ? c.bases[i] - source.zero : 0);
        v.sizes.push_back(found ? source.End() - c.bases[i] : 0);
        v.strides.push_back(layout.bindings[i].stride);
    }
}

void NativeRenderer::BindVertexRecord(const VertexRecord& record, const VertexIndexState& indices) {
    Stream& s = Ctx().stream;
    const VertexRecords& c = *Ctx().vertex_records;
    // OPT-005: what the list already has is not recorded again.
    const bool known = s.vertex_state_known;
    s.vertex_state_known = true;
    if (!known || s.vertex_layout != record.layout) {
        const VertexLayout& layout = *c.layouts[record.layout - 1];
        if (!known || !std::ranges::equal(s.input_bindings, layout.bindings) ||
            !std::ranges::equal(s.attributes, layout.attributes)) {
            s.cmd.setVertexInputEXT(layout.bindings, layout.attributes);
            s.input_bindings.assign(layout.bindings.begin(), layout.bindings.end());
            s.attributes.assign(layout.attributes.begin(), layout.attributes.end());
        }
        s.vertex_layout = record.layout;
    }
    if (const u32 count = record.attributes; count != 0) {
        bool same = known && s.vertex_buffers.size() == count && s.vertex_offsets.size() == count;
        if (!same) {
            s.vertex_buffers.resize(count);
            s.vertex_offsets.resize(count);
        }
        for (u32 i = 0; i < count; ++i) {
            const u32 at = u32(record.source_map >> (i * 3)) & 7;
            vk::Buffer buffer{};
            vk::DeviceSize offset = 0;
            if (at != VertexRecord::NullSource) {
                buffer = record.source[at].buffer;
                offset = c.bases[i] - record.source[at].zero;
            }
            same &= s.vertex_buffers[i] == buffer && s.vertex_offsets[i] == offset;
            s.vertex_buffers[i] = buffer;
            s.vertex_offsets[i] = offset;
        }
        if (!same) {
            s.cmd.bindVertexBuffers(0, count, s.vertex_buffers.data(), s.vertex_offsets.data());
        }
    }
    RecordIndexBuffer(indices, known);
}

void NativeRenderer::VertexRecordsFrame() {
    if (!Ctx().vertex_records) return;
    VertexRecords& c = *Ctx().vertex_records;
    c.order_last.swap(c.order_now);
    c.order_now.clear();
    c.cursor = 0;
    std::ranges::fill(c.place, VertexRecords::None);
    for (size_t i = c.order_last.size(); i-- > 0;) { // a record's first place wins
        c.place[u32(c.order_last[i])] = u32(i);
    }
}

} // namespace Vulkan
