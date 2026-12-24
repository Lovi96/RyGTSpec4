// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include "common/assert.h"
#include "common/diagnostics.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/attribute.h"
#include "shader_recompiler/ir/microinstruction.h"
#include "shader_recompiler/ir/patch.h"
#include "shader_recompiler/runtime_info.h"

#include <magic_enum/magic_enum.hpp>

namespace Shader::Backend::SPIRV {

using PointerType = EmitContext::PointerType;
using PointerSize = EmitContext::PointerSize;

// FIX-GT7-005: the tessellation attribute arrays are sized from the hull's constants and not
// defined when a stride there is 0. Sirit aborts the process on an undefined id (a race start
// crashed in a translation worker); this fails the translation instead, which drops a worker's
// job or skips the draw.
static Id AttrArray(Id array, const char* which) {
    ASSERT_MSG(array.value != 0, "{} not defined: a stride of 0 in the tessellation constants",
               which);
    return array;
}

static std::pair<Id, bool> OutputAttrComponentType(EmitContext& ctx, IR::Attribute attr) {
    if (IR::IsParam(attr)) {
        const u32 index{u32(attr) - u32(IR::Attribute::Param0)};
        const auto& info{ctx.output_params.at(index)};
        return {info.component_type, info.is_integer};
    }
    if (IR::IsMrt(attr)) {
        const u32 index{u32(attr) - u32(IR::Attribute::RenderTarget0)};
        const auto& info{ctx.frag_outputs.at(index)};
        return {info.component_type, info.is_integer};
    }
    switch (attr) {
    case IR::Attribute::Position0:
    case IR::Attribute::ClipDistance:
    case IR::Attribute::CullDistance:
    case IR::Attribute::Depth:
    case IR::Attribute::PointSize:
        return {ctx.F32[1], false};
    case IR::Attribute::RenderTargetIndex:
    case IR::Attribute::ViewportIndex:
    case IR::Attribute::SampleMask:
        return {ctx.U32[1], true};
    case IR::Attribute::StencilRef:
        return {ctx.S32[1], true};
    default:
        UNREACHABLE_MSG("Write attribute {}", attr);
    }
}

// FIX-GT7-302: the single-sample map has one buffer and no sample table.
// The recorder reserves the last word of the fragment offsets for these draws.
Id EmitGetGt7MapPass(EmitContext& ctx) {
    const Id ptr = ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, ctx.U32[1]),
                                     ctx.push_data_block, ctx.ConstU32(PushData::BufOffsetIndex),
                                     ctx.ConstU32(PushData::Sample0OffsetsByte / u32(sizeof(u32))));
    return ctx.OpLoad(ctx.U32[1], ptr);
}

Id EmitGetUserData(EmitContext& ctx, IR::ScalarReg reg) {
    const Id ud_reg{ctx.EmitFlatbufferLoadAt(static_cast<u32>(reg))};
    ctx.Name(ud_reg, fmt::format("ud_{}", u32(reg)));
    return ud_reg;
}

Id EmitReadConst(EmitContext& ctx, IR::Inst* inst, Id addr, Id offset) {
    const u32 flatbuf_off_dw = inst->Flags<u32>();
    if (!EmulatorSettings.IsDirectMemoryAccessEnabled()) {
        return ctx.EmitFlatbufferLoadAt(flatbuf_off_dw);
    }
    if (flatbuf_off_dw == 0) {
        return ctx.OpFunctionCall(ctx.U32[1], ctx.read_const_dynamic, addr, offset);
    } else {
        return ctx.EmitFlatbufferLoadAt(flatbuf_off_dw);
    }
}

// PERF-GTS-473: a read of a direct-eligible buffer is described as parts (the SSBO read captured
// by value), so that EmitDirectLoads can put the reads of one buffer behind a single branch.
static Id SingleDirectValue(std::span<const Id> values) {
    return values[0];
}

static Id FinishDirectLoad(EmitContext& ctx, const DirectLoadDesc& desc) {
    const std::vector<Id> values = ctx.EmitDirectLoads(desc.handle, desc.parts);
    return desc.combine(values);
}

static DirectLoadDesc DescribeReadConstBuffer(EmitContext& ctx, u32 handle, Id index) {
    const auto& buffer = ctx.buffers[handle];
    const Id guest_index = index; // D2: dword index from the guest base address
    if (const Id offset = buffer.Offset(PointerSize::B32); Sirit::ValidId(offset)) {
        index = ctx.OpIAdd(ctx.U32[1], index, offset);
    }
    const auto alias = buffer.Alias(PointerType::U32);
    const Id id = alias.id;
    const Id pointer_type = alias.pointer_type;
    const Id byte = ctx.OpShiftLeftLogical(ctx.U32[1], guest_index, ctx.ConstU32(2U));
    DirectLoadDesc desc{.handle = handle, .combine = SingleDirectValue};
    desc.parts.push_back({byte, 4, ctx.U32[1], ctx.physical_pointer_type_u32,
                          [&ctx, id, pointer_type, index] {
                              const Id ptr{ctx.OpAccessChain(pointer_type, id,
                                                             ctx.u32_zero_value, index)};
                              return ctx.OpLoad(ctx.U32[1], ptr);
                          }});
    return desc;
}

Id EmitReadConstBuffer(EmitContext& ctx, u32 handle, Id index) {
    if (ctx.IsDirectBuffer(handle)) {
        return FinishDirectLoad(ctx, DescribeReadConstBuffer(ctx, handle, index));
    }
    const auto& buffer = ctx.buffers[handle];
    if (const Id offset = buffer.Offset(PointerSize::B32); Sirit::ValidId(offset)) {
        index = ctx.OpIAdd(ctx.U32[1], index, offset);
    }
    return ctx.BufferRead(handle, PointerType::U32, index, ctx.U32[1]);
}

Id EmitGetAttribute(EmitContext& ctx, IR::Attribute attr, u32 comp, u32 index) {
    if (IR::IsParam(attr)) {
        const u32 param_index{u32(attr) - u32(IR::Attribute::Param0)};
        const auto& param{ctx.input_params.at(param_index)};
        const Id value = [&] {
            if (param.is_array) {
                ASSERT(param.num_components > 1);
                if (param.is_loaded) {
                    return ctx.OpCompositeExtract(param.component_type, param.id_array[index],
                                                  comp);
                } else {
                    return ctx.OpLoad(param.component_type,
                                      ctx.OpAccessChain(param.pointer_type, param.id,
                                                        ctx.ConstU32(index), ctx.ConstU32(comp)));
                }
            } else {
                ASSERT(!param.is_loaded);
                if (param.num_components > 1) {
                    return ctx.OpLoad(
                        param.component_type,
                        ctx.OpAccessChain(param.pointer_type, param.id, ctx.ConstU32(comp)));
                } else {
                    return ctx.OpLoad(param.component_type, param.id);
                }
            }
        }();
        return param.is_integer ? ctx.OpBitcast(ctx.F32[1], value) : value;
    }
    if (IR::IsBarycentricCoord(attr) && attr != IR::Attribute::BaryCoordPullModel &&
        ctx.profile.supports_fragment_shader_barycentric) {
        ++comp;
    }
    switch (attr) {
    case IR::Attribute::Position0:
        ASSERT(ctx.sw_stage == SwStage::Geometry);
        return ctx.OpLoad(ctx.F32[1],
                          ctx.OpAccessChain(ctx.input_f32, ctx.gl_in, ctx.ConstU32(index),
                                            ctx.ConstU32(0U), ctx.ConstU32(comp)));
    case IR::Attribute::FragCoord: {
        const Id value = ctx.OpLoad(
            ctx.F32[1], ctx.OpAccessChain(ctx.input_f32, ctx.frag_coord, ctx.ConstU32(comp)));
        // NEO-GTS-512: once per pixel, the position SPI_BARYC_CNTL puts at the sample is sample
        // 0's (the PS4 Pro's), not the centre.
        if (comp < 2 && ctx.runtime_info.hw.fs.PixelRate() &&
            ctx.runtime_info.hw.fs.FragCoordAtSample() && Sirit::ValidId(ctx.sample_table_offset)) {
            return ctx.OpFAdd(ctx.F32[1], value,
                              ctx.OpCompositeExtract(ctx.F32[1], ctx.sample_table_offset, comp));
        }
        return value;
    }
    case IR::Attribute::TessellationEvaluationPointU:
        return ctx.OpLoad(ctx.F32[1],
                          ctx.OpAccessChain(ctx.input_f32, ctx.tess_coord, ctx.u32_zero_value));
    case IR::Attribute::TessellationEvaluationPointV:
        return ctx.OpLoad(ctx.F32[1],
                          ctx.OpAccessChain(ctx.input_f32, ctx.tess_coord, ctx.ConstU32(1U)));
    case IR::Attribute::BaryCoordSmooth:
        if (ctx.profile.supports_amd_shader_explicit_vertex_parameter) {
            return ctx.OpLoad(ctx.F32[1], ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_smooth,
                                                            ctx.ConstU32(comp)));
        } else {
            return ctx.OpCompositeExtract(ctx.F32[1], ctx.OpLoad(ctx.F32[3], ctx.bary_coord), comp);
        }
    case IR::Attribute::BaryCoordSmoothCentroid:
        if (ctx.profile.supports_amd_shader_explicit_vertex_parameter) {
            return ctx.OpLoad(ctx.F32[1],
                              ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_smooth_centroid,
                                                ctx.ConstU32(comp)));
        } else {
            return ctx.OpCompositeExtract(
                ctx.F32[1], ctx.OpInterpolateAtCentroid(ctx.F32[3], ctx.bary_coord), comp);
        }
    case IR::Attribute::BaryCoordSmoothSample:
        if (ctx.runtime_info.hw.fs.single_sample_barycentric) {
            // The single-sample AMD path must not query InterpolateAtSample on BaryCoordKHR:
            // the checked UV reference disagreed by .18; direct loads agreed within 1.2e-7.
            return ctx.OpCompositeExtract(ctx.F32[1], ctx.OpLoad(ctx.F32[3], ctx.bary_coord), comp);
        }
        if (ctx.profile.supports_amd_shader_explicit_vertex_parameter) {
            // (NEO-GT7-005: once per pixel, bary_coord_smooth_sample is the centre's.)
            return ctx.OpLoad(
                ctx.F32[1],
                ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_smooth_sample, ctx.ConstU32(comp)));
        } else if (ctx.runtime_info.hw.fs.SampleTable() &&
                   (!ctx.runtime_info.hw.fs.PixelRate() ||
                    Sirit::ValidId(ctx.sample_table_offset))) {
            // NEO-GTS-511: at the game's sample position (EmitPrologue's offset), not with
            // InterpolateAtSample, which custom sample locations forbid (VUID 01524).
            // NEO-GTS-512: once per pixel, at the game's sample 0, where the PS4 Pro shades.
            return ctx.OpCompositeExtract(
                ctx.F32[1],
                ctx.OpInterpolateAtOffset(ctx.F32[3], ctx.bary_coord, ctx.sample_table_offset),
                comp);
        } else if (ctx.runtime_info.hw.fs.PixelRate()) {
            // NEO-GT7-005: once per pixel, the sample's barycentrics are the centre's.
            return ctx.OpCompositeExtract(ctx.F32[1], ctx.OpLoad(ctx.F32[3], ctx.bary_coord), comp);
        } else {
            return ctx.OpCompositeExtract(
                ctx.F32[1],
                ctx.OpInterpolateAtSample(ctx.F32[3], ctx.bary_coord,
                                          ctx.OpLoad(ctx.U32[1], ctx.sample_index)),
                comp);
        }
    case IR::Attribute::BaryCoordNoPersp:
        return ctx.OpLoad(ctx.F32[1], ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_nopersp,
                                                        ctx.ConstU32(comp)));
    case IR::Attribute::BaryCoordNoPerspSample:
        return ctx.OpLoad(
            ctx.F32[1],
            ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_nopersp_sample, ctx.ConstU32(comp)));
    case IR::Attribute::BaryCoordPullModel: {
        ASSERT_MSG(comp < 3, "Invalid BaryCoordPullModel component {}", comp);

        if (ctx.profile.supports_amd_shader_explicit_vertex_parameter) {
            return ctx.OpLoad(
                ctx.F32[1],
                ctx.OpAccessChain(ctx.input_f32, ctx.bary_coord_pull_model, ctx.ConstU32(comp)));
        }

        // FragCoord.w is reciprocal clip W at the fragment center. Perspective barycentrics
        // are (I/W)/(1/W) and (J/W)/(1/W), so multiplying by FragCoord.w recovers the
        // pull-model values expected by the guest.
        const Id inv_w = ctx.OpLoad(
            ctx.F32[1], ctx.OpAccessChain(ctx.input_f32, ctx.frag_coord, ctx.ConstU32(3U)));
        if (comp == 2) {
            return inv_w;
        }
        const Id ij =
            ctx.OpCompositeExtract(ctx.F32[1], ctx.OpLoad(ctx.F32[3], ctx.bary_coord), comp + 1);
        return ctx.OpFMul(ctx.F32[1], ij, inv_w);
    }
    default:
        UNREACHABLE_MSG("Read attribute {}", attr);
    }
}

Id EmitGetAttributeU1(EmitContext& ctx, IR::Attribute attr, u32 comp) {
    ASSERT(comp == 0);
    switch (attr) {
    case IR::Attribute::IsFrontFace:
        return ctx.OpLoad(ctx.U1[1], ctx.front_facing);
    case IR::Attribute::IsHelperInvocation:
        return ctx.OpLoad(ctx.U1[1], ctx.helper_invocation);
    default:
        UNREACHABLE_MSG("Unsupported U1 attribute {}", attr);
    }
}

Id EmitGetAttributeU32(EmitContext& ctx, IR::Attribute attr, u32 comp) {
    switch (attr) {
    case IR::Attribute::VertexId:
        return ctx.OpLoad(ctx.U32[1], ctx.vertex_index);
    case IR::Attribute::InstanceId:
        return ctx.OpLoad(ctx.U32[1], ctx.instance_id);
    case IR::Attribute::BaseVertex:
        return ctx.OpLoad(ctx.U32[1], ctx.base_vertex);
    case IR::Attribute::BaseInstance:
        return ctx.OpLoad(ctx.U32[1], ctx.base_instance);
    case IR::Attribute::WorkgroupIndex:
        return ctx.workgroup_index_id;
    case IR::Attribute::WorkgroupId:
        return ctx.OpCompositeExtract(ctx.U32[1], ctx.OpLoad(ctx.U32[3], ctx.workgroup_id), comp);
    case IR::Attribute::LocalInvocationId:
        return ctx.OpCompositeExtract(ctx.U32[1], ctx.OpLoad(ctx.U32[3], ctx.local_invocation_id),
                                      comp);
    case IR::Attribute::LocalInvocationIndex:
        return ctx.OpLoad(ctx.U32[1], ctx.local_invocation_index);
    case IR::Attribute::SampleIndex:
        // NEO-GT7-005: a shader that runs once per pixel is sample 0.
        if (ctx.runtime_info.hw.fs.PixelRate()) {
            return ctx.u32_zero_value;
        }
        return ctx.OpLoad(ctx.U32[1], ctx.sample_index);
    case IR::Attribute::SampleMask: {
        const Id mask = ctx.OpLoad(
            ctx.U32[1], ctx.OpAccessChain(ctx.input_u32, ctx.sample_mask_in, ctx.u32_zero_value));
        return ctx.runtime_info.hw.fs.quad_sample_mask
                   ? ctx.OpBitwiseAnd(ctx.U32[1], mask, ctx.quad_sample_mask)
                   : mask;
    }
    case IR::Attribute::RenderTargetIndex:
        return ctx.OpLoad(ctx.U32[1], ctx.output_layer);
    case IR::Attribute::PrimitiveId:
        return ctx.OpLoad(ctx.U32[1], ctx.primitive_id);
    case IR::Attribute::InvocationId:
        ASSERT(ctx.info.sw_stage == SwStage::Geometry ||
               ctx.info.sw_stage == SwStage::TessellationControl);
        return ctx.OpLoad(ctx.U32[1], ctx.invocation_id);
    case IR::Attribute::SubgroupLtMask:
        return ctx.OpLoad(
            ctx.U32[1], ctx.OpAccessChain(ctx.input_u32, ctx.subgroup_lt_mask, ctx.ConstU32(comp)));
    case IR::Attribute::PatchVertices:
        ASSERT(ctx.info.sw_stage == SwStage::TessellationControl);
        return ctx.OpLoad(ctx.U32[1], ctx.patch_vertices);
    case IR::Attribute::PackedHullInvocationInfo: {
        ASSERT(ctx.info.sw_stage == SwStage::TessellationControl);
        // [0:8]: patch id within VGT
        // [8:12]: output control point id
        // But 0:8 should be treated as 0 for attribute addressing purposes
        if (ctx.runtime_info.sw.tcs.IsPassthrough()) {
            // Gcn shader would run with 1 thread, but we need to run a thread for
            // each output control point.
            // If Gcn shader uses this value, we should make sure all threads in the
            // Vulkan shader use 0
            return ctx.u32_zero_value;
        } else {
            const Id invocation_id = ctx.OpLoad(ctx.U32[1], ctx.invocation_id);
            return ctx.OpShiftLeftLogical(ctx.U32[1], invocation_id, ctx.ConstU32(8u));
        }
    }
    default:
        UNREACHABLE_MSG("Read U32 attribute {}", attr);
    }
}

void EmitSetAttribute(EmitContext& ctx, IR::Attribute attr, Id value, u32 element) {
    const auto op_store = [&](Id pointer) {
        const auto [component_type, is_integer] = OutputAttrComponentType(ctx, attr);
        if (is_integer) {
            ctx.OpStore(pointer, ctx.OpBitcast(component_type, value));
        } else {
            ctx.OpStore(pointer, value);
        }
    };
    if (IR::IsParam(attr)) {
        const u32 attr_index{u32(attr) - u32(IR::Attribute::Param0)};
        if (ctx.hw_stage == HwStage::Local) {
            const auto component_ptr = ctx.TypePointer(spv::StorageClass::Output, ctx.F32[1]);
            return op_store(ctx.OpAccessChain(component_ptr,
                                              AttrArray(ctx.output_attr_array, "out_attrs"),
                                              ctx.ConstU32(attr_index), ctx.ConstU32(element)));
        } else {
            const auto& info{ctx.output_params.at(attr_index)};
            ASSERT(info.num_components > 0);
            if (info.num_components == 1) {
                return op_store(info.id);
            } else {
                return op_store(
                    ctx.OpAccessChain(info.pointer_type, info.id, ctx.ConstU32(element)));
            }
        }
    }
    if (IR::IsMrt(attr)) {
        const u32 index{u32(attr) - u32(IR::Attribute::RenderTarget0)};
        const auto& info{ctx.frag_outputs.at(index)};
        if (element < 3 && ctx.runtime_info.hw.fs.color_buffers[index].blend_self_scale) {
            // Emulates GCN's factor-scaled min/max blend: min/max(src*src, dst*dst).
            value = ctx.OpFMul(ctx.F32[1], value, value);
        }
        if (info.num_components == 1) {
            return op_store(info.id);
        } else {
            return op_store(ctx.OpAccessChain(info.pointer_type, info.id, ctx.ConstU32(element)));
        }
    }
    switch (attr) {
    case IR::Attribute::Position0:
        op_store(ctx.OpAccessChain(ctx.output_f32, ctx.output_position, ctx.ConstU32(element)));
        if (Sirit::ValidId(ctx.order_ref_out)) { // AMD-307
            op_store(ctx.OpAccessChain(ctx.output_f32, ctx.order_ref_out, ctx.ConstU32(element)));
            op_store(
                ctx.OpAccessChain(ctx.output_f32, ctx.order_vertex_out, ctx.ConstU32(element)));
        }
        return;
    case IR::Attribute::ClipDistance:
        return op_store(
            ctx.OpAccessChain(ctx.output_f32, ctx.clip_distances, ctx.ConstU32(element)));
    case IR::Attribute::CullDistance:
        return op_store(
            ctx.OpAccessChain(ctx.output_f32, ctx.cull_distances, ctx.ConstU32(element)));
    case IR::Attribute::PointSize:
        return op_store(ctx.output_point_size);
    case IR::Attribute::RenderTargetIndex: {
        // DIAG-231 (diagnosis, SHADGT_DIAG_TES_LAYER0=1): domain shaders draw into layer 0.
        static const bool tes_layer0 = Common::DiagEnv("SHADGT_DIAG_TES_LAYER0") != nullptr;
        if (tes_layer0 && ctx.sw_stage == SwStage::TessellationEval) {
            value = ctx.ConstF32(0.0f);
            return op_store(ctx.output_layer);
        }
        return op_store(ctx.output_layer);
    }
    case IR::Attribute::ViewportIndex:
        return op_store(ctx.output_viewport_index);
    case IR::Attribute::Depth:
        return op_store(ctx.frag_depth);
    case IR::Attribute::SampleMask:
        if (ctx.runtime_info.hw.fs.quad_sample_mask) {
            ctx.OpStore(ctx.OpAccessChain(ctx.output_u32, ctx.sample_mask, ctx.u32_zero_value),
                        ctx.OpBitwiseAnd(ctx.U32[1], ctx.OpBitcast(ctx.U32[1], value),
                                         ctx.quad_sample_mask));
            return;
        }
        return op_store(ctx.OpAccessChain(ctx.output_u32, ctx.sample_mask, ctx.u32_zero_value));
    case IR::Attribute::StencilRef:
        if (ctx.profile.supports_shader_stencil_export) {
            return op_store(ctx.stencil_ref);
        }
        return;
    default:
        UNREACHABLE_MSG("Write attribute {}", attr);
    }
}

// DIAG-SGT-144 (RyGT #86, SHADGT_DIAG_TES_DUMP=<hull hash>): while the dump is on, invocation 3 of
// the patches with PrimitiveID % 16 == 14 or 15 appends every input read to the dump buffer at 8
// MB: 8 words (PrimitiveID, invocation, vertex index, attribute, component, flags (1 = from the
// scratch path, 2 = valid scratch read), value bits, dword index); count in header word 3.
void EmitTcsReadTrace(EmitContext& ctx, Id vertex_index, Id attr_index, Id comp_index,
                      Id from_scratch, Id valid, Id value, Id dword) {
    constexpr u64 TraceBase = 8ull << 20;
    constexpr u32 TraceCapacity = 256 * 1024;
    const u64 base = ctx.profile.tes_dump_address;
    const Id primitive = ctx.OpLoad(ctx.U32[1], ctx.primitive_id);
    const Id invocation = ctx.OpLoad(ctx.U32[1], ctx.invocation_id);
    const Id base_id =
        ctx.profile.needs_clip_distance_emulation
            ? ctx.OpIAdd(ctx.U64, ctx.Constant(ctx.U64, base),
                         ctx.OpUConvert(ctx.U64, ctx.OpShiftRightLogical(ctx.U32[1], primitive,
                                                                         ctx.ConstU32(31u))))
            : ctx.Constant(ctx.U64, base);
    const auto u32_ptr = [&](Id address) {
        return ctx.OpConvertUToPtr(ctx.physical_pointer_type_u32, address);
    };
    const auto offset = [&](Id address, u64 bytes) {
        return ctx.OpIAdd(ctx.U64, address, ctx.Constant(ctx.U64, bytes));
    };
    const Id enabled =
        ctx.OpLoad(ctx.U32[1], u32_ptr(base_id),
                   spv::MemoryAccessMask::Aligned | spv::MemoryAccessMask::Volatile, 4u);
    const Id group_slot = ctx.OpBitwiseAnd(ctx.U32[1], primitive, ctx.ConstU32(15u));
    const Id wanted = ctx.OpLogicalAnd(
        ctx.U1[1], ctx.OpINotEqual(ctx.U1[1], enabled, ctx.u32_zero_value),
        ctx.OpLogicalAnd(ctx.U1[1], ctx.OpIEqual(ctx.U1[1], invocation, ctx.ConstU32(3u)),
                         ctx.OpUGreaterThanEqual(ctx.U1[1], group_slot, ctx.ConstU32(14u))));
    const Id on_label = ctx.OpLabel();
    const Id end_label = ctx.OpLabel();
    ctx.OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(wanted, on_label, end_label);
    ctx.AddLabel(on_label);
    const Id index = ctx.OpAtomicIAdd(ctx.U32[1], u32_ptr(offset(base_id, 12)),
                                      ctx.ConstU32(u32(spv::Scope::Device)), ctx.u32_zero_value,
                                      ctx.u32_one_value);
    const Id fits = ctx.OpULessThan(ctx.U1[1], index, ctx.ConstU32(TraceCapacity));
    const Id store_label = ctx.OpLabel();
    const Id store_end = ctx.OpLabel();
    ctx.OpSelectionMerge(store_end, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(fits, store_label, store_end);
    ctx.AddLabel(store_label);
    const Id record = ctx.OpIAdd(
        ctx.U64, offset(base_id, TraceBase),
        ctx.OpIMul(ctx.U64, ctx.OpUConvert(ctx.U64, index), ctx.Constant(ctx.U64, u64(32))));
    const Id flags = ctx.OpBitwiseOr(
        ctx.U32[1], ctx.OpSelect(ctx.U32[1], from_scratch, ctx.u32_one_value, ctx.u32_zero_value),
        ctx.OpSelect(ctx.U32[1], valid, ctx.ConstU32(2u), ctx.u32_zero_value));
    const std::array<Id, 8> words{primitive,
                                  invocation,
                                  vertex_index,
                                  attr_index,
                                  comp_index,
                                  flags,
                                  ctx.OpBitcast(ctx.U32[1], value),
                                  dword};
    for (u32 i = 0; i < 8; ++i) {
        ctx.OpStore(u32_ptr(offset(record, i * 4)), words[i], spv::MemoryAccessMask::Aligned, 4u);
    }
    ctx.OpBranch(store_end);
    ctx.AddLabel(store_end);
    ctx.OpBranch(end_label);
    ctx.AddLabel(end_label);
}

Id EmitGetTessGenericAttribute(EmitContext& ctx, Id vertex_index, Id attr_index, Id comp_index) {
    // DIAG-238 (diagnosis, SHADGT_DIAG_TCS_CLAMP_VERTEX=1): hull shader input reads stay inside the
    // patch (an index past gl_PatchVerticesIn reads undefined values in Vulkan).
    static const bool clamp_vertex = Common::DiagEnv("SHADGT_DIAG_TCS_CLAMP_VERTEX") != nullptr;
    if (clamp_vertex && ctx.sw_stage == SwStage::TessellationControl &&
        Sirit::ValidId(ctx.patch_vertices)) {
        const Id last = ctx.OpISub(ctx.U32[1], ctx.OpLoad(ctx.U32[1], ctx.patch_vertices),
                                   ctx.u32_one_value);
        vertex_index = ctx.OpUMin(ctx.U32[1], vertex_index, last);
    }
    if (ctx.sw_stage == SwStage::TessellationControl && Sirit::ValidId(ctx.lds_vertex_base)) {
        // FIX-227: from the scratch buffer the writer pass filled.
        const u32 num_attrs = (ctx.runtime_info.sw.tcs.ls_stride + 15) / 16;
        const Id vertex = ctx.OpIAdd(ctx.U32[1], ctx.lds_vertex_base, vertex_index);
        const Id dword = ctx.OpIAdd(ctx.U32[1], ctx.OpIMul(ctx.U32[1], vertex, ctx.ConstU32(num_attrs * 4)),
            ctx.OpIAdd(ctx.U32[1], ctx.OpShiftLeftLogical(ctx.U32[1], attr_index, ctx.ConstU32(2u)), comp_index));
        const Id address = ctx.OpIAdd(ctx.U64, ctx.lds_scratch_base,
            ctx.OpUConvert(ctx.U64, ctx.OpShiftLeftLogical(ctx.U32[1], dword, ctx.ConstU32(2u))));
        const u32 num_cp = std::max(ctx.runtime_info.sw.tcs.num_input_control_points, 1u);
        const u32 group_vertices_all =
            std::max<u32>(ctx.runtime_info.sw.tcs.num_patches, 1u) * num_cp; // RyGT #86 trace
        const Id in_range = ctx.OpULessThan(ctx.U1[1], vertex_index, ctx.ConstU32(num_cp));
        const Id attr_valid = ctx.OpLogicalAnd(ctx.U1[1],
            ctx.OpULessThan(ctx.U1[1], attr_index, ctx.ConstU32(num_attrs)),
            ctx.OpULessThan(ctx.U1[1], comp_index, ctx.ConstU32(4u)));
        const Id from_scratch = ctx.OpLogicalOr(ctx.U1[1], ctx.OpLogicalNot(ctx.U1[1], attr_valid),
            ctx.OpLogicalNot(ctx.U1[1], in_range));
        if (ctx.profile.lds_read_counters != 0) {
            // DIAG-GTS-459: count this read, and whether it leaves the patch (a vertex past the
            // patch's own control points, which only the writer pass's scratch can serve).
            const u64 slot = ctx.info.pgm_hash % 64;
            const auto counter = [&](u64 offset) {
                return ctx.OpConvertUToPtr(ctx.physical_pointer_type_u32,
                                           ctx.Constant(ctx.U64, ctx.profile.lds_read_counters +
                                                                     slot * 8 + offset));
            };
            const Id scope = ctx.ConstU32(u32(spv::Scope::Device));
            const Id semantics = ctx.u32_zero_value;
            ctx.OpAtomicIAdd(ctx.U32[1], counter(0), scope, semantics, ctx.u32_one_value);
            const Id outside = ctx.OpLogicalAnd(ctx.U1[1], attr_valid,
                                                ctx.OpLogicalNot(ctx.U1[1], in_range));
            ctx.OpAtomicIAdd(ctx.U32[1], counter(4), scope, semantics,
                             ctx.OpSelect(ctx.U32[1], outside, ctx.u32_one_value,
                                          ctx.u32_zero_value));
        }
        const Id own_label = ctx.OpLabel();
        const Id scratch_label = ctx.OpLabel();
        const Id valid_label = ctx.OpLabel();
        const Id invalid_label = ctx.OpLabel();
        const Id scratch_merge = ctx.OpLabel();
        const Id merge_label = ctx.OpLabel();
        ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(from_scratch, scratch_label, own_label);
        ctx.AddLabel(own_label);
        // FIX-GT7-010: FIX-GT7-005's guard on this read too (the array isn't defined for an
        // LS stride of 0, which the LDS emulation accepts).
        const auto own_ptr = ctx.TypePointer(spv::StorageClass::Input, ctx.F32[1]);
        const Id own_value = ctx.OpLoad(
            ctx.F32[1], ctx.OpAccessChain(own_ptr, AttrArray(ctx.input_attr_array, "in_attrs"),
                                          vertex_index, attr_index, comp_index));
        ctx.OpBranch(merge_label);
        ctx.AddLabel(scratch_label);
        const u32 group_vertices = std::max<u32>(ctx.runtime_info.sw.tcs.num_patches, 1u) * num_cp;
        const Id valid = ctx.OpLogicalAnd(ctx.U1[1], attr_valid,
            ctx.OpLogicalAnd(ctx.U1[1], ctx.lds_enabled,
                ctx.OpULessThan(ctx.U1[1], vertex_index, ctx.ConstU32(group_vertices))));
        ctx.OpSelectionMerge(scratch_merge, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(valid, valid_label, invalid_label);
        ctx.AddLabel(valid_label);
        const Id scratch_value = ctx.OpLoad(ctx.F32[1], ctx.OpConvertUToPtr(ctx.physical_pointer_type_f32, address),
                                             spv::MemoryAccessMask::Aligned, 4u);
        ctx.OpBranch(scratch_merge);
        ctx.AddLabel(invalid_label);
        ctx.OpBranch(scratch_merge);
        ctx.AddLabel(scratch_merge);
        const Id checked = ctx.OpPhi(ctx.F32[1], scratch_value, valid_label, ctx.ConstF32(0.0f), invalid_label);
        ctx.OpBranch(merge_label);
        ctx.AddLabel(merge_label);
        const Id result = ctx.OpPhi(ctx.F32[1], checked, scratch_merge, own_value, own_label);
        if (ctx.profile.TesDump(ctx.info.pgm_hash)) {
            // Recomputed here: `valid` was made in a block that does not dominate the merge.
            const Id valid_here = ctx.OpLogicalAnd(
                ctx.U1[1], attr_valid,
                ctx.OpLogicalAnd(
                    ctx.U1[1], ctx.lds_enabled,
                    ctx.OpULessThan(ctx.U1[1], vertex_index, ctx.ConstU32(group_vertices_all))));
            EmitTcsReadTrace(ctx, vertex_index, attr_index, comp_index, from_scratch, valid_here,
                             result, dword);
        }
        return result;
    }
    const auto attr_comp_ptr = ctx.TypePointer(spv::StorageClass::Input, ctx.F32[1]);
    return ctx.OpLoad(ctx.F32[1],
                      ctx.OpAccessChain(attr_comp_ptr, AttrArray(ctx.input_attr_array, "in_attrs"),
                                        vertex_index, attr_index, comp_index));
}

Id EmitReadTcsGenericOuputAttribute(EmitContext& ctx, Id vertex_index, Id attr_index,
                                    Id comp_index) {
    const auto attr_comp_ptr = ctx.TypePointer(spv::StorageClass::Output, ctx.F32[1]);
    return ctx.OpLoad(ctx.F32[1],
                      ctx.OpAccessChain(attr_comp_ptr, AttrArray(ctx.output_attr_array, "out_attrs"),
                                        vertex_index, attr_index, comp_index));
}

void EmitSetTcsGenericAttribute(EmitContext& ctx, Id value, Id attr_index, Id comp_index) {
    // Implied vertex index is invocation_id
    const auto component_ptr = ctx.TypePointer(spv::StorageClass::Output, ctx.F32[1]);
    Id pointer =
        ctx.OpAccessChain(component_ptr, AttrArray(ctx.output_attr_array, "out_attrs"),
                          ctx.OpLoad(ctx.U32[1], ctx.invocation_id), attr_index, comp_index);
    ctx.OpStore(pointer, value);
}

Id EmitGetPatch(EmitContext& ctx, IR::Patch patch) {
    const u32 index{IR::GenericPatchIndex(patch)};
    const Id element{ctx.ConstU32(IR::GenericPatchElement(patch))};
    const Id type{ctx.sw_stage == SwStage::TessellationControl ? ctx.output_f32 : ctx.input_f32};
    const Id pointer{ctx.OpAccessChain(type, ctx.patches.at(index), element)};
    return ctx.OpLoad(ctx.F32[1], pointer);
}

void EmitSetPatch(EmitContext& ctx, IR::Patch patch, Id value) {
    const Id pointer{[&] {
        if (IR::IsGeneric(patch)) {
            const u32 index{IR::GenericPatchIndex(patch)};
            const Id element{ctx.ConstU32(IR::GenericPatchElement(patch))};
            return ctx.OpAccessChain(ctx.output_f32, ctx.patches.at(index), element);
        }
        switch (patch) {
        case IR::Patch::TessellationLodLeft:
        case IR::Patch::TessellationLodRight:
        case IR::Patch::TessellationLodTop:
        case IR::Patch::TessellationLodBottom: {
            const u32 index{static_cast<u32>(patch) - u32(IR::Patch::TessellationLodLeft)};
            const Id index_id{ctx.ConstU32(index)};
            return ctx.OpAccessChain(ctx.output_f32, ctx.output_tess_level_outer, index_id);
        }
        case IR::Patch::TessellationLodInteriorU:
            return ctx.OpAccessChain(ctx.output_f32, ctx.output_tess_level_inner,
                                     ctx.u32_zero_value);
        case IR::Patch::TessellationLodInteriorV:
            return ctx.OpAccessChain(ctx.output_f32, ctx.output_tess_level_inner, ctx.ConstU32(1u));
        default:
            UNREACHABLE_MSG("Patch {}", u32(patch));
        }
    }()};
    // DIAG-229 (diagnosis, SHADGT_DIAG_TESS_MIN1=1): tessellation levels below 1 or NaN become 1,
    // so no patch is culled by its factors.
    static const bool min1 = Common::DiagEnv("SHADGT_DIAG_TESS_MIN1") != nullptr;
    if (min1 && !IR::IsGeneric(patch)) {
        value = ctx.OpNMax(ctx.F32[1], value, ctx.ConstF32(1.0f));
    }
    ctx.OpStore(pointer, value);
}

template <u32 N, PointerType alias>
static DirectLoadDesc DescribeLoadBufferB32xN(EmitContext& ctx, u32 handle, Id address) {
    const auto& spv_buffer = ctx.buffers[handle];
    const Id guest_index = address; // D2: dword index from the guest base address
    if (const Id offset = spv_buffer.Offset(PointerSize::B32); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    const Id scalar_type = alias == PointerType::U32 ? ctx.U32[1] : ctx.F32[1];
    const Id vector_type = alias == PointerType::U32 ? ctx.U32[N] : ctx.F32[N];
    const auto buffer_alias = spv_buffer.Alias(alias);
    const Id id = buffer_alias.id;
    const Id pointer_type = buffer_alias.pointer_type;
    const Id physical_type = alias == PointerType::U32 ? ctx.physical_pointer_type_u32
                                                       : ctx.physical_pointer_type_f32;
    DirectLoadDesc desc{.handle = handle};
    for (u32 i = 0; i < N; i++) {
        const Id index_i = i == 0 ? address : ctx.OpIAdd(ctx.U32[1], address, ctx.ConstU32(i));
        const Id guest_i =
            i == 0 ? guest_index : ctx.OpIAdd(ctx.U32[1], guest_index, ctx.ConstU32(i));
        const Id byte_i = ctx.OpShiftLeftLogical(ctx.U32[1], guest_i, ctx.ConstU32(2U));
        desc.parts.push_back({byte_i, 4, scalar_type, physical_type,
                              [&ctx, id, pointer_type, index_i, scalar_type] {
                                  const Id ptr_i = ctx.OpAccessChain(
                                      pointer_type, id, ctx.u32_zero_value, index_i);
                                  return ctx.OpLoad(scalar_type, ptr_i);
                              }});
    }
    desc.combine = [&ctx, vector_type](std::span<const Id> values) {
        return N == 1 ? values[0] : ctx.OpCompositeConstruct(vector_type, values);
    };
    return desc;
}

template <u32 N, PointerType alias>
static Id EmitLoadBufferB32xN(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    if (ctx.IsDirectBuffer(handle)) {
        return FinishDirectLoad(ctx, DescribeLoadBufferB32xN<N, alias>(ctx, handle, address));
    }
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B32); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    const auto& data_types = alias == PointerType::U32 ? ctx.U32 : ctx.F32;

    boost::container::static_vector<Id, N> ids;
    for (u32 i = 0; i < N; i++) {
        const Id index_i = i == 0 ? address : ctx.OpIAdd(ctx.U32[1], address, ctx.ConstU32(i));
        ids.push_back(ctx.BufferRead(handle, alias, index_i, data_types[1]));
    }

    const Id result = N == 1 ? ids[0] : ctx.OpCompositeConstruct(data_types[N], ids);
    return result;
}

// PERF-GTS-473: a narrow or wide read of a direct-eligible buffer (U8, U16, U64).
static DirectLoadDesc DescribeLoadBufferScalar(EmitContext& ctx, u32 handle, Id address,
                                               PointerSize size, PointerType alias, Id type,
                                               Id physical_type, u32 bytes, u32 byte_shift) {
    const auto& spv_buffer = ctx.buffers[handle];
    const Id guest_index = address;
    if (const Id offset = spv_buffer.Offset(size); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    const auto buffer_alias = spv_buffer.Alias(alias);
    const Id id = buffer_alias.id;
    const Id pointer_type = buffer_alias.pointer_type;
    const Id byte = byte_shift == 0 ? guest_index
                                    : ctx.OpShiftLeftLogical(ctx.U32[1], guest_index,
                                                             ctx.ConstU32(byte_shift));
    // U64's access chain indexes with a 64-bit zero, as before.
    const Id zero = alias == PointerType::U64 ? ctx.u64_zero_value : ctx.u32_zero_value;
    DirectLoadDesc desc{.handle = handle, .combine = SingleDirectValue};
    desc.parts.push_back({byte, bytes, type, physical_type,
                          [&ctx, id, pointer_type, address, type, zero] {
                              const Id ptr{ctx.OpAccessChain(pointer_type, id, zero, address)};
                              return ctx.OpLoad(type, ptr);
                          }});
    return desc;
}

static DirectLoadDesc DescribeLoadBufferU8(EmitContext& ctx, u32 handle, Id address) {
    return DescribeLoadBufferScalar(ctx, handle, address, PointerSize::B8, PointerType::U8,
                                    ctx.U8, ctx.physical_pointer_type_u8, 1, 0);
}

static DirectLoadDesc DescribeLoadBufferU16(EmitContext& ctx, u32 handle, Id address) {
    return DescribeLoadBufferScalar(ctx, handle, address, PointerSize::B16, PointerType::U16,
                                    ctx.U16, ctx.physical_pointer_type_u16, 2, 1);
}

static DirectLoadDesc DescribeLoadBufferU64(EmitContext& ctx, u32 handle, Id address) {
    return DescribeLoadBufferScalar(ctx, handle, address, PointerSize::B64, PointerType::U64,
                                    ctx.U64, ctx.physical_pointer_type_u64, 8, 3);
}

Id EmitLoadBufferU8(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    if (ctx.IsDirectBuffer(handle) && Sirit::ValidId(ctx.physical_pointer_type_u8)) {
        return FinishDirectLoad(ctx, DescribeLoadBufferU8(ctx, handle, address));
    }
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B8); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    return ctx.BufferRead(handle, PointerType::U8, address, ctx.U8);
}

Id EmitLoadBufferU16(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    if (ctx.IsDirectBuffer(handle) && Sirit::ValidId(ctx.physical_pointer_type_u16)) {
        return FinishDirectLoad(ctx, DescribeLoadBufferU16(ctx, handle, address));
    }
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B16); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    return ctx.BufferRead(handle, PointerType::U16, address, ctx.U16);
}

// DIAG-SGT-144: in the traced hull, each loaded dword goes to the read trace too (vertex field
// 0x10000 + buffer handle, attribute field = dword index, component = lane).
static Id TraceBufferLoad(EmitContext& ctx, u32 handle, Id address, Id result, u32 n) {
    if (ctx.sw_stage != SwStage::TessellationControl || !ctx.profile.TesDump(ctx.info.pgm_hash) ||
        !Sirit::ValidId(ctx.lds_vertex_base)) {
        return result;
    }
    const Id no = ctx.ConstantFalse(ctx.U1[1]);
    for (u32 i = 0; i < n; ++i) {
        const Id word = n == 1 ? result : ctx.OpCompositeExtract(ctx.U32[1], result, i);
        const Id index = i == 0 ? address : ctx.OpIAdd(ctx.U32[1], address, ctx.ConstU32(i));
        EmitTcsReadTrace(ctx, ctx.ConstU32(0x10000u + handle), index, ctx.ConstU32(i), no, no,
                         ctx.OpBitcast(ctx.F32[1], word), index);
    }
    return result;
}

Id EmitLoadBufferU32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return TraceBufferLoad(ctx, handle, address,
                           EmitLoadBufferB32xN<1, PointerType::U32>(ctx, inst, handle, address), 1);
}

Id EmitLoadBufferU32x2(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return TraceBufferLoad(ctx, handle, address,
                           EmitLoadBufferB32xN<2, PointerType::U32>(ctx, inst, handle, address), 2);
}

Id EmitLoadBufferU32x3(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return TraceBufferLoad(ctx, handle, address,
                           EmitLoadBufferB32xN<3, PointerType::U32>(ctx, inst, handle, address), 3);
}

Id EmitLoadBufferU32x4(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return TraceBufferLoad(ctx, handle, address,
                           EmitLoadBufferB32xN<4, PointerType::U32>(ctx, inst, handle, address), 4);
}

Id EmitLoadBufferU64(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    if (ctx.IsDirectBuffer(handle)) {
        return FinishDirectLoad(ctx, DescribeLoadBufferU64(ctx, handle, address));
    }
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B64); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    return ctx.BufferRead(handle, PointerType::U64, address, ctx.U64);
}

std::optional<u32> GroupableDirectLoad(const EmitContext& ctx, const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::ReadConstBuffer:
    case IR::Opcode::LoadBufferU32:
    case IR::Opcode::LoadBufferU32x2:
    case IR::Opcode::LoadBufferU32x3:
    case IR::Opcode::LoadBufferU32x4:
    case IR::Opcode::LoadBufferF32:
    case IR::Opcode::LoadBufferF32x2:
    case IR::Opcode::LoadBufferF32x3:
    case IR::Opcode::LoadBufferF32x4:
    case IR::Opcode::LoadBufferU64:
        break;
    case IR::Opcode::LoadBufferU8:
        if (!Sirit::ValidId(ctx.physical_pointer_type_u8)) {
            return std::nullopt;
        }
        break;
    case IR::Opcode::LoadBufferU16:
        if (!Sirit::ValidId(ctx.physical_pointer_type_u16)) {
            return std::nullopt;
        }
        break;
    default:
        return std::nullopt;
    }
    if (!inst.Arg(0).IsImmediate()) {
        return std::nullopt;
    }
    const u32 handle = inst.Arg(0).U32();
    if (!ctx.CanGroupDirectLoads(handle)) {
        return std::nullopt;
    }
    return handle;
}

DirectLoadDesc DescribeDirectLoad(EmitContext& ctx, IR::Inst* inst) {
    const u32 handle = inst->Arg(0).U32();
    const Id address = ctx.Def(inst->Arg(1));
    switch (inst->GetOpcode()) {
    case IR::Opcode::ReadConstBuffer:
        return DescribeReadConstBuffer(ctx, handle, address);
    case IR::Opcode::LoadBufferU8:
        return DescribeLoadBufferU8(ctx, handle, address);
    case IR::Opcode::LoadBufferU16:
        return DescribeLoadBufferU16(ctx, handle, address);
    case IR::Opcode::LoadBufferU32:
        return DescribeLoadBufferB32xN<1, PointerType::U32>(ctx, handle, address);
    case IR::Opcode::LoadBufferU32x2:
        return DescribeLoadBufferB32xN<2, PointerType::U32>(ctx, handle, address);
    case IR::Opcode::LoadBufferU32x3:
        return DescribeLoadBufferB32xN<3, PointerType::U32>(ctx, handle, address);
    case IR::Opcode::LoadBufferU32x4:
        return DescribeLoadBufferB32xN<4, PointerType::U32>(ctx, handle, address);
    case IR::Opcode::LoadBufferU64:
        return DescribeLoadBufferU64(ctx, handle, address);
    case IR::Opcode::LoadBufferF32:
        return DescribeLoadBufferB32xN<1, PointerType::F32>(ctx, handle, address);
    case IR::Opcode::LoadBufferF32x2:
        return DescribeLoadBufferB32xN<2, PointerType::F32>(ctx, handle, address);
    case IR::Opcode::LoadBufferF32x3:
        return DescribeLoadBufferB32xN<3, PointerType::F32>(ctx, handle, address);
    case IR::Opcode::LoadBufferF32x4:
        return DescribeLoadBufferB32xN<4, PointerType::F32>(ctx, handle, address);
    default:
        UNREACHABLE_MSG("PERF-GTS-473: {} is not a direct buffer read", inst->GetOpcode());
    }
}

Id EmitLoadBufferF32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return EmitLoadBufferB32xN<1, PointerType::F32>(ctx, inst, handle, address);
}

Id EmitLoadBufferF32x2(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return EmitLoadBufferB32xN<2, PointerType::F32>(ctx, inst, handle, address);
}

Id EmitLoadBufferF32x3(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return EmitLoadBufferB32xN<3, PointerType::F32>(ctx, inst, handle, address);
}

Id EmitLoadBufferF32x4(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    return EmitLoadBufferB32xN<4, PointerType::F32>(ctx, inst, handle, address);
}

Id EmitLoadBufferFormatF32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address) {
    UNREACHABLE_MSG("SPIR-V instruction");
}

template <u32 N, PointerType alias>
static void EmitStoreBufferB32xN(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address,
                                 Id value) {
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B32); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    const auto& data_types = alias == PointerType::U32 ? ctx.U32 : ctx.F32;

    for (u32 i = 0; i < N; i++) {
        const Id index_i = i == 0 ? address : ctx.OpIAdd(ctx.U32[1], address, ctx.ConstU32(i));
        const Id value_i = N == 1 ? value : ctx.OpCompositeExtract(data_types[1], value, i);
        ctx.BufferStore(ctx.BufferPointer(handle, alias, index_i, true), value_i);
    }
}

void EmitStoreBufferU8(EmitContext& ctx, IR::Inst*, u32 handle, Id address, Id value) {
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B8); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    ctx.BufferStore(ctx.BufferPointer(handle, PointerType::U8, address, true), value);
}

void EmitStoreBufferU16(EmitContext& ctx, IR::Inst*, u32 handle, Id address, Id value) {
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B16); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    ctx.BufferStore(ctx.BufferPointer(handle, PointerType::U16, address, true), value);
}

void EmitStoreBufferU32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<1, PointerType::U32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferU32x2(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<2, PointerType::U32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferU32x3(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<3, PointerType::U32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferU32x4(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<4, PointerType::U32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferU64(EmitContext& ctx, IR::Inst*, u32 handle, Id address, Id value) {
    const auto& spv_buffer = ctx.buffers[handle];
    if (const Id offset = spv_buffer.Offset(PointerSize::B64); Sirit::ValidId(offset)) {
        address = ctx.OpIAdd(ctx.U32[1], address, offset);
    }
    ctx.BufferStore(ctx.BufferPointer(handle, PointerType::U64, address, true), value);
}

void EmitStoreBufferF32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<1, PointerType::F32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferF32x2(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<2, PointerType::F32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferF32x3(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<3, PointerType::F32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferF32x4(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    EmitStoreBufferB32xN<4, PointerType::F32>(ctx, inst, handle, address, value);
}

void EmitStoreBufferFormatF32(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address, Id value) {
    UNREACHABLE_MSG("SPIR-V instruction");
}

void EmitGetScalarRegister(EmitContext&) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitSetScalarRegister(EmitContext&) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitGetVectorRegister(EmitContext& ctx) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitSetVectorRegister(EmitContext& ctx) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitSetVirtualRegister(EmitContext& ctx) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitGetVirtualRegister(EmitContext& ctx) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitSetGotoVariable(EmitContext&) {
    UNREACHABLE_MSG("Unreachable instruction");
}

void EmitGetGotoVariable(EmitContext&) {
    UNREACHABLE_MSG("Unreachable instruction");
}

} // namespace Shader::Backend::SPIRV
