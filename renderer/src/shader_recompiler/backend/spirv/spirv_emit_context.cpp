#include "common/recoverable.h"
// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/div_ceil.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/ir/attribute.h"
#include "shader_recompiler/ir/microinstruction.h"
#include "shader_recompiler/runtime_info.h"

#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <spirv/unified1/spirv.hpp11>

#include <numbers>
#include <string_view>

namespace Shader::Backend::SPIRV {

/// FIX-SGT-143 (RyGT #86): the per-vertex attribute count hull and domain shaders declare: the
/// used ones plus `pad` kept in use (EmitEpilogue), at most 32 (a vec4 location each).
static u32 TessAttrsWithPad(u32 used, u32 pad) {
    return used == 0 ? 0 : std::min<u32>(used + pad, 32);
}
namespace {

std::string_view StageName(HwStage stage) {
    switch (stage) {
    case HwStage::Vertex:
        return "vs";
    case HwStage::Local:
        return "ls";
    case HwStage::Export:
        return "es";
    case HwStage::Hull:
        return "hs";
    case HwStage::Geometry:
        return "gs";
    case HwStage::Fragment:
        return "fs";
    case HwStage::Compute:
        return "cs";
    }
    UNREACHABLE_MSG("Invalid hw stage {}", u32(stage));
}

static constexpr u32 NumVertices(AmdGpu::PrimitiveType type) {
    switch (type) {
    case AmdGpu::PrimitiveType::PointList:
        return 1u;
    case AmdGpu::PrimitiveType::LineList:
    case AmdGpu::PrimitiveType::LineStrip:
        return 2u;
    case AmdGpu::PrimitiveType::TriangleList:
    case AmdGpu::PrimitiveType::TriangleStrip:
    case AmdGpu::PrimitiveType::RectList:
        return 3u;
    case AmdGpu::PrimitiveType::AdjTriangleList:
        return 6u;
    case AmdGpu::PrimitiveType::AdjLineList:
        return 4u;
    default:
        UNREACHABLE();
    }
}

template <typename... Args>
void Name(EmitContext& ctx, Id object, std::string_view format_str, Args&&... args) {
    ctx.Name(object, fmt::format(fmt::runtime(format_str), StageName(ctx.hw_stage),
                                 std::forward<Args>(args)...)
                         .c_str());
}

} // Anonymous namespace

EmitContext::EmitContext(const Profile& profile_, const RuntimeInfo& runtime_info_, Info& info_,
                         Bindings& binding_)
    : Sirit::Module(profile_.supported_spirv), info{info_}, runtime_info{runtime_info_},
      profile{profile_}, hw_stage{info.hw_stage}, sw_stage{info.sw_stage}, binding{binding_} {
    const bool lds_emulation = info.sw_stage == SwStage::TessellationControl &&
                               runtime_info.sw.tcs.lds_emulation != 0; // FIX-227
    const bool tes_dump = (info.sw_stage == SwStage::TessellationEval ||
                           info.sw_stage == SwStage::TessellationControl) &&
                          profile.TesDump(info.pgm_hash); // DIAG-SGT-144
    if (info.uses_dma || info.uses_direct || lds_emulation || tes_dump || profile.bindless) {
        SetMemoryModel(spv::AddressingModel::PhysicalStorageBuffer64, spv::MemoryModel::GLSL450);
    } else {
        SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    }
    String(fmt::format("{:#x}", info.pgm_hash));

    AddCapability(spv::Capability::Shader);
    DefineArithmeticTypes();
    DefineInterfaces();
    DefineSharedMemory();
    DefineBuffers();
    DefineImagesAndSamplers();
    DefineFunctions();
}

EmitContext::~EmitContext() = default;

Id EmitContext::Def(const IR::Value& value) {
    if (!value.IsImmediate()) {
        return value.Inst()->Definition<Id>();
    }
    switch (value.Type()) {
    case IR::Type::Void:
        return Id{};
    case IR::Type::U1:
        return value.U1() ? true_value : false_value;
    case IR::Type::U32:
        return ConstU32(value.U32());
    case IR::Type::U64:
        return Constant(U64, value.U64());
    case IR::Type::F32:
        return ConstF32(value.F32());
    case IR::Type::F64:
        return Constant(F64[1], value.F64());
    case IR::Type::StringLiteral:
        return String(value.StringLiteral());
    default:
        UNREACHABLE_MSG("Immediate type {}", value.Type());
    }
}

void EmitContext::DefineArithmeticTypes() {
    void_id = Name(TypeVoid(), "void_id");
    U1[1] = Name(TypeBool(), "bool_id");
    U8 = Name(TypeUInt(8), "u8_id");
    S8 = Name(TypeSInt(8), "i8_id");
    U16 = Name(TypeUInt(16), "u16_id");
    S16 = Name(TypeSInt(16), "i16_id");
    if (info.uses_fp16) {
        F16[1] = Name(TypeFloat(16), "f16_id");
    }
    if (info.uses_fp64) {
        F64[1] = Name(TypeFloat(64), "f64_id");
    }
    F32[1] = Name(TypeFloat(32), "f32_id");
    S32[1] = Name(TypeSInt(32), "i32_id");
    U32[1] = Name(TypeUInt(32), "u32_id");
    U64 = Name(TypeUInt(64), "u64_id");

    for (u32 i = 2; i <= 4; i++) {
        if (info.uses_fp16) {
            F16[i] = Name(TypeVector(F16[1], i), fmt::format("f16vec{}_id", i));
        }
        if (info.uses_fp64) {
            F64[i] = Name(TypeVector(F64[1], i), fmt::format("f64vec{}_id", i));
        }
        F32[i] = Name(TypeVector(F32[1], i), fmt::format("f32vec{}_id", i));
        S32[i] = Name(TypeVector(S32[1], i), fmt::format("i32vec{}_id", i));
        U32[i] = Name(TypeVector(U32[1], i), fmt::format("u32vec{}_id", i));
        U1[i] = Name(TypeVector(U1[1], i), fmt::format("bvec{}_id", i));
    }

    true_value = ConstantTrue(U1[1]);
    false_value = ConstantFalse(U1[1]);
    u8_one_value = Constant(U8, 1U);
    u8_zero_value = Constant(U8, 0U);
    u16_zero_value = Constant(U16, 0U);
    u32_one_value = ConstU32(1U);
    u32_zero_value = ConstU32(0U);
    f32_zero_value = ConstF32(0.0f);
    u64_one_value = Constant(U64, 1ULL);
    u64_zero_value = Constant(U64, 0ULL);

    pi_x2 = ConstF32(2.0f * float{std::numbers::pi});

    input_f32 = Name(TypePointer(spv::StorageClass::Input, F32[1]), "input_f32");
    input_u32 = Name(TypePointer(spv::StorageClass::Input, U32[1]), "input_u32");
    input_s32 = Name(TypePointer(spv::StorageClass::Input, S32[1]), "input_s32");

    output_f32 = Name(TypePointer(spv::StorageClass::Output, F32[1]), "output_f32");
    output_u32 = Name(TypePointer(spv::StorageClass::Output, U32[1]), "output_u32");
    output_s32 = Name(TypePointer(spv::StorageClass::Output, S32[1]), "output_s32");

    full_result_i32x2 = Name(TypeStruct(S32[1], S32[1]), "full_result_i32x2");
    full_result_u32x2 = Name(TypeStruct(U32[1], U32[1]), "full_result_u32x2");
    frexp_result_f32 = Name(TypeStruct(F32[1], S32[1]), "frexp_result_f32");
    if (info.uses_fp64) {
        frexp_result_f64 = Name(TypeStruct(F64[1], S32[1]), "frexp_result_f64");
    }
    if (info.uses_dma || info.uses_direct || profile.bindless ||
        ((info.sw_stage == SwStage::TessellationEval ||
          info.sw_stage == SwStage::TessellationControl) &&
         profile.TesDump(info.pgm_hash))) {
        physical_pointer_type_u32 = TypePointer(spv::StorageClass::PhysicalStorageBuffer, U32[1]);
    }
    if (info.uses_direct || profile.bindless ||
        (info.sw_stage == SwStage::TessellationControl && runtime_info.sw.tcs.lds_emulation != 0)) { // FIX-227
        physical_pointer_type_f32 = TypePointer(spv::StorageClass::PhysicalStorageBuffer, F32[1]);
        physical_pointer_type_u64 = TypePointer(spv::StorageClass::PhysicalStorageBuffer, U64);
        if (profile.support_int8) {
            physical_pointer_type_u8 = TypePointer(spv::StorageClass::PhysicalStorageBuffer, U8);
        }
        if (profile.support_int16) {
            physical_pointer_type_u16 = TypePointer(spv::StorageClass::PhysicalStorageBuffer, U16);
        }
    }
}

void EmitContext::DefineInterfaces() {
    DefinePushDataBlock();
    DefineInputs();
    DefineOutputs();
}

const VectorIds& GetAttributeType(EmitContext& ctx, AmdGpu::NumberFormat fmt) {
    switch (GetNumberClass(fmt)) {
    case AmdGpu::NumberClass::Float:
        return ctx.F32;
    case AmdGpu::NumberClass::Sint:
        return ctx.S32;
    case AmdGpu::NumberClass::Uint:
        return ctx.U32;
    default:
        break;
    }
    UNREACHABLE_MSG("Invalid attribute type {}", fmt);
}

EmitContext::SpirvAttribute EmitContext::GetAttributeInfo(AmdGpu::NumberFormat fmt, Id id,
                                                          u32 num_components, bool output,
                                                          bool loaded, bool array) {
    switch (GetNumberClass(fmt)) {
    case AmdGpu::NumberClass::Float:
        return {id, output ? output_f32 : input_f32, F32[1], num_components, false, loaded, array};
    case AmdGpu::NumberClass::Uint:
        return {id, output ? output_u32 : input_u32, U32[1], num_components, true, loaded, array};
    case AmdGpu::NumberClass::Sint:
        return {id, output ? output_s32 : input_s32, S32[1], num_components, true, loaded, array};
    default:
        break;
    }
    UNREACHABLE_MSG("Invalid attribute type {}", fmt);
}

Id EmitContext::GetBufferSize(const u32 sharp_idx) {
    // Can this be done with memory access? Like we do now with ReadConst
    ASSERT(buffers[flatbuf_index].buffer_type == BufferType::Flatbuf);
    const auto rsrc1{EmitFlatbufferLoadAt(sharp_idx + 1)};
    const auto rsrc2{EmitFlatbufferLoadAt(sharp_idx + 2)};

    const auto stride{OpBitFieldUExtract(U32[1], rsrc1, ConstU32(16u), ConstU32(14u))};
    const auto num_records{rsrc2};

    const auto stride_zero{OpIEqual(U1[1], stride, u32_zero_value)};
    const auto stride_size{OpIMul(U32[1], num_records, stride)};
    return OpSelect(U32[1], stride_zero, num_records, stride_size);
}

void EmitContext::DefineBufferProperties() {
    if (hw_stage == HwStage::Compute && info.uses_direct && !profile.bindless) {
        // The per-dispatch table is immutable. Load scalar-pointer entries in the prologue
        // so their IDs dominate all uses, including dynamic constant reads inside loops.
        direct_table_words.resize(4 + info.buffers.size() * 4);
        for (u32 i = 0; i < info.buffers.size(); ++i) {
            if (!IsDirectBuffer(i) ||
                info.buffers[i].post_op != SharpFetchPostOp::ReadConstPointer) {
                continue;
            }
            for (u32 word = 4 + i * 4; word < 8 + i * 4; ++word) {
                direct_table_words[word] = DirectTableWord(word);
            }
        }
    }
    if (profile.bindless &&
        (!info.buffers.empty() || !info.images.empty() || !info.samplers.empty())) {
        // FEAT-SGT-082: the table is fixed for the draw. Load its address and the words this
        // shader reads once in main's first block; code in main reuses them (functions defined
        // before this point, and words left out here, load their own at the use).
        // Left out: rows 0-1 unless a buffer takes the pointer path, a heap buffer's mode word,
        // and a mip fallback image's level words (read at word + lod where used).
        std::tie(bindless_table_slot, bindless_table_base) = BindlessTablePlace();
        direct_table_words.resize(SamplerWord(u32(info.samplers.size()))); // rows, slots
        const auto load = [&](u32 word) {
            if (word < direct_table_words.size()) {
                direct_table_words[word] = DirectTableWord(word);
            }
        };
        bool any_pointer = false;
        for (u32 h = 0; h < info.buffers.size(); ++h) {
            const u32 entry = TableEntry(h);
            const bool descriptor = BindlessBufferIsDescriptor(h);
            if (!descriptor && info.buffers[h].buffer_type == BufferType::Flatbuf) {
                load(entry);
                load(entry + 1);
                DefineFlatConstants(entry);
                continue;
            }
            any_pointer |= !descriptor;
            for (u32 word = entry; word < entry + (descriptor ? 3u : 4u); ++word) {
                load(word);
            }
        }
        if (any_pointer) {
            for (u32 word = 0; word < 6; ++word) {
                load(word);
            }
        }
        for (u32 i = 0; i < images.size(); ++i) {
            load(ImageWord(i));
        }
        for (u32 j = 0; j < info.samplers.size(); ++j) {
            load(SamplerWord(j));
        }
    }
    if (!profile.needs_buffer_offsets || profile.bindless) { // FEAT-SGT-082: exact addresses
        return;
    }
    for (u32 i = 0; i < buffers.size(); i++) {
        auto& buffer = buffers[i];
        const auto& desc = info.buffers[i];
        const u32 binding = buffer.binding;
        if (buffer.buffer_type != BufferType::Guest) {
            continue;
        }

        const u32 half = PushData::BufOffsetIndex + (binding >> 4);
        const u32 comp = (binding & 0xf) >> 2;
        const u32 offset = (binding & 0x3) << 3;
        const Id ptr{OpAccessChain(TypePointer(spv::StorageClass::PushConstant, U32[1]),
                                   push_data_block, ConstU32(half), ConstU32(comp))};
        const Id value{OpLoad(U32[1], ptr)};

        const Id buf_offset{OpBitFieldUExtract(U32[1], value, ConstU32(offset), ConstU32(8U))};
        Name(buf_offset, fmt::format("buf{}_off", binding));
        buffer.Offset(PointerSize::B8) = buf_offset;

        if (True(desc.used_types & IR::Type::U16)) {
            const Id buf_word_offset{OpShiftRightLogical(U32[1], buf_offset, ConstU32(1U))};
            Name(buf_word_offset, fmt::format("buf{}_word_off", binding));
            buffer.Offset(PointerSize::B16) = buf_word_offset;
        }
        if (True(desc.used_types & IR::Type::U32)) {
            const Id buf_dword_offset{OpShiftRightLogical(U32[1], buf_offset, ConstU32(2U))};
            Name(buf_dword_offset, fmt::format("buf{}_dword_off", binding));
            buffer.Offset(PointerSize::B32) = buf_dword_offset;
        }
        if (True(desc.used_types & IR::Type::U64)) {
            const Id buf_qword_offset{OpShiftRightLogical(U32[1], buf_offset, ConstU32(3U))};
            Name(buf_qword_offset, fmt::format("buf{}_qword_off", binding));
            buffer.Offset(PointerSize::B64) = buf_qword_offset;
        }
    }
}

// AMD-311: VK_AMD_shader_explicit_vertex_parameter leaves to the driver which vertex
// InterpolateAtVertexAMD(k) returns for the barycentric weights (1 - i - j, i, j) of
// BaryCoordSmoothAMD. GT Sport blends per-vertex inputs with those weights (FIX-191); the RX 7600
// numbers them in order 0, while an RX 6600 XT drew its hills and an RX 9060 XT its road as
// triangles smeared in different directions. Vertex k of the weights reads vertex order[k].
static constexpr std::array<std::array<u32, 3>, 6> AmdVertexOrders{{
    {0, 1, 2}, {1, 2, 0}, {2, 0, 1}, {0, 2, 1}, {2, 1, 0}, {1, 0, 2}}};

void EmitContext::DefineAmdPerVertexAttribs() {
    if (!profile.supports_amd_shader_explicit_vertex_parameter) {
        return;
    }
    const auto& order = AmdVertexOrders[profile.amd_vertex_order % AmdVertexOrders.size()];
    const std::optional<std::array<Id, 3>> order_check = FindVertexOrder();
    for (s32 i = 0; i < runtime_info.hw.fs.num_inputs; i++) {
        const auto& input = runtime_info.hw.fs.inputs[i];
        if (input.IsDefault() || !info.loads.GetAny(IR::Attribute::Param0 + i) ||
            info.fs_interpolation[i].primary != Qualifier::PerVertex) {
            continue;
        }
        auto& param = input_params[i];
        const Id pointer = param.id;
        const Id type = F32[param.num_components];
        // The driver's raw vertices 0, 1, 2. AMD-307's check finds raw indices, so it selects
        // among these directly; AMD-311's fixed order applies only without the check.
        const std::array<Id, 3> values{OpInterpolateAtVertexAMD(type, pointer, ConstU32(0U)),
                                       OpInterpolateAtVertexAMD(type, pointer, ConstU32(1U)),
                                       OpInterpolateAtVertexAMD(type, pointer, ConstU32(2U))};
        for (u32 k = 0; k < 3; ++k) {
            if (!order_check) {
                param.id_array[k] = values[order[k]];
                continue;
            }
            // AMD-307: vertex k of the barycentrics is the raw per-vertex value at
            // (*order_check)[k].
            param.id_array[k] =
                OpSelect(type, OpIEqual(U1[1], (*order_check)[k], ConstU32(0U)), values[0],
                         OpSelect(type, OpIEqual(U1[1], (*order_check)[k], ConstU32(1U)), values[1],
                                  values[2]));
        }
        param.is_loaded = true;
    }
}

std::optional<std::array<Id, 3>> EmitContext::FindVertexOrder() {
    // AMD-307: VK_AMD_shader_explicit_vertex_parameter leaves the vertex numbering of
    // InterpolateAtVertexAMD to the driver, and FIX-191's reads combine it with BaryCoordSmoothAMD.
    // AMD's older shader compiler (RX 6600 XT) numbered them differently from the RX 7600's, and
    // terrain, kerbs and walls smeared. The position is written interpolated and per vertex; of
    // the six vertex orders, the one whose barycentric blend of the per-vertex copy reproduces the
    // interpolated copy is the driver's, whatever it is.
    if (!ValidId(order_ref_in)) {
        return std::nullopt;
    }
    const Id bary = OpLoad(F32[2], bary_coord_smooth);
    const Id weight_i = OpCompositeExtract(F32[1], bary, 0U);
    const Id weight_j = OpCompositeExtract(F32[1], bary, 1U);
    const std::array<Id, 3> weights{
        OpFSub(F32[1], OpFSub(F32[1], ConstF32(1.0f), weight_i), weight_j), weight_i, weight_j};
    const std::array<Id, 3> corners{
        OpInterpolateAtVertexAMD(F32[4], order_vertex_in, ConstU32(0U)),
        OpInterpolateAtVertexAMD(F32[4], order_vertex_in, ConstU32(1U)),
        OpInterpolateAtVertexAMD(F32[4], order_vertex_in, ConstU32(2U))};
    const Id reference = OpLoad(F32[4], order_ref_in);
    const Id ones = ConstF32(1.0f, 1.0f, 1.0f, 1.0f);
    Id best_error{};
    std::array<Id, 3> best{};
    for (const auto& order : AmdVertexOrders) {
        Id blend = OpVectorTimesScalar(F32[4], corners[order[0]], weights[0]);
        blend = OpFAdd(F32[4], blend, OpVectorTimesScalar(F32[4], corners[order[1]], weights[1]));
        blend = OpFAdd(F32[4], blend, OpVectorTimesScalar(F32[4], corners[order[2]], weights[2]));
        const Id error = OpDot(F32[1], OpFAbs(F32[4], OpFSub(F32[4], blend, reference)), ones);
        if (!ValidId(best_error)) {
            best_error = error;
            for (u32 k = 0; k < 3; ++k) {
                best[k] = ConstU32(order[k]);
            }
            continue;
        }
        const Id better = OpFOrdLessThan(U1[1], error, best_error);
        best_error = OpSelect(F32[1], better, error, best_error);
        for (u32 k = 0; k < 3; ++k) {
            best[k] = OpSelect(U32[1], better, ConstU32(order[k]), best[k]);
        }
    }
    return best;
}

void EmitContext::DefineWorkgroupIndex() {
    const Id workgroup_id_val{OpLoad(U32[3], workgroup_id)};
    const Id workgroup_x{OpCompositeExtract(U32[1], workgroup_id_val, 0)};
    const Id workgroup_y{OpCompositeExtract(U32[1], workgroup_id_val, 1)};
    const Id workgroup_z{OpCompositeExtract(U32[1], workgroup_id_val, 2)};
    const Id num_workgroups{OpLoad(U32[3], num_workgroups_id)};
    const Id num_workgroups_x{OpCompositeExtract(U32[1], num_workgroups, 0)};
    const Id num_workgroups_y{OpCompositeExtract(U32[1], num_workgroups, 1)};
    workgroup_index_id =
        OpIAdd(U32[1], OpIAdd(U32[1], workgroup_x, OpIMul(U32[1], workgroup_y, num_workgroups_x)),
               OpIMul(U32[1], workgroup_z, OpIMul(U32[1], num_workgroups_x, num_workgroups_y)));
    Name(workgroup_index_id, "workgroup_index");
}

void EmitContext::DefineInputs() {
    if (info.uses_lane_id) {
        subgroup_local_invocation_id = DefineVariable(
            U32[1], spv::BuiltIn::SubgroupLocalInvocationId, spv::StorageClass::Input);
        if (sw_stage != SwStage::Vertex) {
            Decorate(subgroup_local_invocation_id, spv::Decoration::Flat);
        }
    }
    if (info.loads.GetAny(IR::Attribute::SubgroupLtMask)) {
        subgroup_lt_mask =
            DefineVariable(U32[4], spv::BuiltIn::SubgroupLtMask, spv::StorageClass::Input);
        Decorate(subgroup_lt_mask, spv::Decoration::Flat);
    }
    switch (sw_stage) {
    case SwStage::Vertex: {
        vertex_index = DefineVariable(U32[1], spv::BuiltIn::VertexIndex, spv::StorageClass::Input);
        instance_id = DefineVariable(U32[1], spv::BuiltIn::InstanceIndex, spv::StorageClass::Input);
        if (info.loads.Get(IR::Attribute::BaseVertex)) {
            base_vertex =
                DefineVariable(U32[1], spv::BuiltIn::BaseVertex, spv::StorageClass::Input);
        }
        if (info.loads.Get(IR::Attribute::BaseInstance)) {
            base_instance =
                DefineVariable(U32[1], spv::BuiltIn::BaseInstance, spv::StorageClass::Input);
        }

        Shader::Gcn::FetchShaderData fetch_shader;
        if (!Gcn::ParseFetchShader(info, fetch_shader)) {
            break;
        }
        ASSERT(fetch_shader.attributes.size() <= IR::NumParams);
        for (u32 semantic = 0; semantic < fetch_shader.attributes.size(); ++semantic) {
            const auto& attrib = fetch_shader.attributes[semantic];
            const auto sharp = attrib.GetSharpForCode(info);
            const Id type{GetAttributeType(*this, sharp.GetNumberFmt())[4]};
            Id id{DefineInput(type, semantic)};
            if (attrib.GetStepRate() != Gcn::VertexAttribute::InstanceIdType::None) {
                Name(id, fmt::format("vs_instance_attr{}", semantic));
            } else {
                Name(id, fmt::format("vs_in_attr{}", semantic));
            }
            input_params[semantic] = GetAttributeInfo(sharp.GetNumberFmt(), id, 4, false);
        }
        break;
    }
    case SwStage::Fragment: {
        // NEO-GTS-511: the sample table is indexed by the pixel's place in its 2x2 quad.
        // NEO-GTS-512: so is a pixel-rate shader's at sample 0, FragCoord's offset included.
        const bool sample_table = runtime_info.hw.fs.SampleTable() &&
                                  (info.loads.GetAny(IR::Attribute::BaryCoordSmoothSample) ||
                                   (runtime_info.hw.fs.FragCoordAtSample() &&
                                    info.loads.GetAny(IR::Attribute::FragCoord)));
        if (info.loads.GetAny(IR::Attribute::FragCoord) || runtime_info.hw.fs.quad_sample_mask ||
            sample_table ||
            (info.loads.GetAny(IR::Attribute::BaryCoordPullModel) &&
             !profile.supports_amd_shader_explicit_vertex_parameter)) {
            frag_coord = DefineVariable(F32[4], spv::BuiltIn::FragCoord, spv::StorageClass::Input);
        }
        if (info.loads.Get(IR::Attribute::IsFrontFace)) {
            front_facing =
                DefineVariable(U1[1], spv::BuiltIn::FrontFacing, spv::StorageClass::Input);
        }
        if (info.loads.GetAny(IR::Attribute::RenderTargetIndex)) {
            output_layer = DefineVariable(U32[1], spv::BuiltIn::Layer, spv::StorageClass::Input);
            Decorate(output_layer, spv::Decoration::Flat);
        }
        // NEO-GT7-005: a shader that runs once per pixel reads sample 0 (EmitGetAttributeU32)
        // and declares no SampleId, which would make it run per sample.
        const bool pixel_rate = runtime_info.hw.fs.PixelRate();
        if (info.loads.Get(IR::Attribute::SampleIndex) && !pixel_rate) {
            sample_index = DefineVariable(U32[1], spv::BuiltIn::SampleId, spv::StorageClass::Input);
            Decorate(sample_index, spv::Decoration::Flat);
        }
        if (info.loads.Get(IR::Attribute::IsHelperInvocation)) {
            helper_invocation =
                DefineVariable(U1[1], spv::BuiltIn::HelperInvocation, spv::StorageClass::Input);
        }
        if (info.loads.Get(IR::Attribute::SampleMask)) {
            sample_mask_in = DefineVariable(TypeArray(U32[1], u32_one_value),
                                            spv::BuiltIn::SampleMask, spv::StorageClass::Input);
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordSmooth)) {
            if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_smooth = DefineVariable(F32[2], spv::BuiltIn::BaryCoordSmoothAMD,
                                                   spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric && !ValidId(bary_coord)) {
                bary_coord =
                    DefineVariable(F32[3], spv::BuiltIn::BaryCoordKHR, spv::StorageClass::Input);
            }
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordPullModel)) {
            if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_pull_model = DefineVariable(F32[3], spv::BuiltIn::BaryCoordPullModelAMD,
                                                       spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric && !ValidId(bary_coord)) {
                bary_coord =
                    DefineVariable(F32[3], spv::BuiltIn::BaryCoordKHR, spv::StorageClass::Input);
            }
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordSmoothCentroid)) {
            if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_smooth_centroid = DefineVariable(
                    F32[2], spv::BuiltIn::BaryCoordSmoothCentroidAMD, spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric && !ValidId(bary_coord)) {
                bary_coord =
                    DefineVariable(F32[3], spv::BuiltIn::BaryCoordKHR, spv::StorageClass::Input);
            }
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordSmoothSample)) {
            if (pixel_rate) {
                // NEO-GT7-005: the sample's barycentrics are the pixel centre's.
                if (profile.supports_amd_shader_explicit_vertex_parameter) {
                    if (!ValidId(bary_coord_smooth)) {
                        bary_coord_smooth = DefineVariable(
                            F32[2], spv::BuiltIn::BaryCoordSmoothAMD, spv::StorageClass::Input);
                    }
                    bary_coord_smooth_sample = bary_coord_smooth;
                } else if (profile.supports_fragment_shader_barycentric && !ValidId(bary_coord)) {
                    bary_coord = DefineVariable(F32[3], spv::BuiltIn::BaryCoordKHR,
                                                spv::StorageClass::Input);
                }
            } else if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_smooth_sample = DefineVariable(
                    F32[2], spv::BuiltIn::BaryCoordSmoothSampleAMD, spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric) {
                if (!ValidId(bary_coord)) {
                    bary_coord = DefineVariable(F32[3], spv::BuiltIn::BaryCoordKHR,
                                                spv::StorageClass::Input);
                }
                // we would need sample_index to interpolate the bary_coord later
                if (!ValidId(sample_index)) {
                    sample_index =
                        DefineVariable(U32[1], spv::BuiltIn::SampleId, spv::StorageClass::Input);
                    Decorate(sample_index, spv::Decoration::Flat);
                }
            }
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordNoPersp)) {
            if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_nopersp = DefineVariable(F32[2], spv::BuiltIn::BaryCoordNoPerspAMD,
                                                    spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric) {
                bary_coord_nopersp = DefineVariable(F32[3], spv::BuiltIn::BaryCoordNoPerspKHR,
                                                    spv::StorageClass::Input);
            }
        }
        if (info.loads.GetAny(IR::Attribute::BaryCoordNoPerspSample)) {
            if (pixel_rate && profile.supports_amd_shader_explicit_vertex_parameter) {
                // NEO-GT7-005: the pixel centre's (the KHR path below has no Sample decoration).
                if (!ValidId(bary_coord_nopersp)) {
                    bary_coord_nopersp = DefineVariable(F32[2], spv::BuiltIn::BaryCoordNoPerspAMD,
                                                        spv::StorageClass::Input);
                }
                bary_coord_nopersp_sample = bary_coord_nopersp;
            } else if (profile.supports_amd_shader_explicit_vertex_parameter) {
                bary_coord_nopersp_sample = DefineVariable(
                    F32[2], spv::BuiltIn::BaryCoordNoPerspSampleAMD, spv::StorageClass::Input);
            } else if (profile.supports_fragment_shader_barycentric) {
                bary_coord_nopersp_sample = DefineVariable(
                    F32[3], spv::BuiltIn::BaryCoordNoPerspKHR, spv::StorageClass::Input);
                // Decorate(bary_coord_nopersp_sample, spv::Decoration::Sample);
            }
        }

        const bool has_clip_distance_inputs = runtime_info.hw.fs.clip_distance_emulation;
        // Clip distances attribute vector is the last in inputs array
        const auto num_inputs = runtime_info.hw.fs.num_inputs - (has_clip_distance_inputs ? 1 : 0);

        for (s32 i = 0; i < num_inputs; i++) {
            const auto& input = runtime_info.hw.fs.inputs[i];
            const IR::Attribute param = IR::Attribute::Param0 + i;
            if (input.IsDefault() || !info.loads.GetAny(param)) {
                continue;
            }
            const u32 num_components = info.loads.NumComponents(param);
            const auto [primary, auxiliary] = info.fs_interpolation[i];
            const Id type = F32[num_components];
            const Id attr_id = [&] {
                const auto bind_location = input.param_index + (has_clip_distance_inputs ? 1 : 0);
                if (primary == Qualifier::PerVertex &&
                    profile.supports_fragment_shader_barycentric) {
                    return Name(DefineInput(TypeArray(type, ConstU32(3U)), bind_location),
                                fmt::format("fs_in_attr{}_p", i));
                }
                return Name(DefineInput(type, bind_location), fmt::format("fs_in_attr{}", i));
            }();
            if (primary == Qualifier::PerVertex) {
                Decorate(attr_id, profile.supports_amd_shader_explicit_vertex_parameter
                                      ? spv::Decoration::ExplicitInterpAMD
                                      : spv::Decoration::PerVertexKHR);
            } else if (primary != Qualifier::Smooth) {
                Decorate(attr_id, primary == Qualifier::Flat ? spv::Decoration::Flat
                                                             : spv::Decoration::NoPerspective);
            }
            // NEO-GT7-005: once per pixel, a sample-interpolated input is read at the centre.
            if (auxiliary != Qualifier::None && !(pixel_rate && auxiliary == Qualifier::Sample)) {
                Decorate(attr_id, auxiliary == Qualifier::Centroid ? spv::Decoration::Centroid
                                                                   : spv::Decoration::Sample);
            }
            input_params[i] = GetAttributeInfo(AmdGpu::NumberFormat::Float, attr_id, num_components,
                                               false, false, primary == Qualifier::PerVertex);
        }

        // AMD-307: a shader with per-vertex reads reads the position copies the stage before
        // wrote, to find the vertex order (see FindVertexOrder).
        if (runtime_info.hw.fs.vertex_order_check &&
            profile.supports_amd_shader_explicit_vertex_parameter) {
            bool per_vertex = false;
            u32 last_location = 0;
            for (s32 i = 0; i < num_inputs; i++) {
                const auto& input = runtime_info.hw.fs.inputs[i];
                if (input.IsDefault() || !info.loads.GetAny(IR::Attribute::Param0 + i)) {
                    continue;
                }
                per_vertex |= info.fs_interpolation[i].primary == Qualifier::PerVertex;
                last_location = std::max<u32>(
                    last_location, input.param_index + (has_clip_distance_inputs ? 1 : 0));
            }
            // PERF-SGT-126: right after the exports when the pipeline cache put them there.
            const u32 ref_location = runtime_info.hw.fs.OrderLocation();
            if (per_vertex && last_location < ref_location) {
                order_ref_in = Name(DefineInput(F32[4], ref_location), "order_ref_in");
                order_vertex_in =
                    Name(DefineInput(F32[4], ref_location + 1), "order_vertex_in");
                Decorate(order_vertex_in, spv::Decoration::ExplicitInterpAMD);
                if (!ValidId(bary_coord_smooth)) {
                    bary_coord_smooth = DefineVariable(F32[2], spv::BuiltIn::BaryCoordSmoothAMD,
                                                       spv::StorageClass::Input);
                }
            }
        }

        if (has_clip_distance_inputs) {
            const auto type = F32[MaxEmulatedClipDistances];
            const auto attr_id = Name(DefineInput(type, 0), fmt::format("cldist_attr{}", 0));
            input_params[num_inputs] = GetAttributeInfo(AmdGpu::NumberFormat::Float, attr_id,
                                                        MaxEmulatedClipDistances, false);
        }
        break;
    }
    case SwStage::Compute:
        if (info.loads.GetAny(IR::Attribute::WorkgroupIndex) ||
            info.loads.GetAny(IR::Attribute::WorkgroupId)) {
            workgroup_id =
                DefineVariable(U32[3], spv::BuiltIn::WorkgroupId, spv::StorageClass::Input);
        }
        if (info.loads.GetAny(IR::Attribute::WorkgroupIndex)) {
            num_workgroups_id =
                DefineVariable(U32[3], spv::BuiltIn::NumWorkgroups, spv::StorageClass::Input);
        }
        if (info.loads.GetAny(IR::Attribute::LocalInvocationId)) {
            local_invocation_id =
                DefineVariable(U32[3], spv::BuiltIn::LocalInvocationId, spv::StorageClass::Input);
        }
        if (info.loads.Get(IR::Attribute::LocalInvocationIndex)) {
            local_invocation_index = DefineVariable(U32[1], spv::BuiltIn::LocalInvocationIndex,
                                                    spv::StorageClass::Input);
        }
        break;
    case SwStage::Geometry: {
        primitive_id = DefineVariable(U32[1], spv::BuiltIn::PrimitiveId, spv::StorageClass::Input);
        const auto gl_per_vertex =
            Name(TypeStruct(F32[4], F32[1], TypeArray(F32[1], ConstU32(1u))), "gl_PerVertex");
        MemberName(gl_per_vertex, 0, "gl_Position");
        MemberName(gl_per_vertex, 1, "gl_PointSize");
        MemberName(gl_per_vertex, 2, "gl_ClipDistance");
        MemberDecorate(gl_per_vertex, 0, spv::Decoration::BuiltIn,
                       static_cast<u32>(spv::BuiltIn::Position));
        MemberDecorate(gl_per_vertex, 1, spv::Decoration::BuiltIn,
                       static_cast<u32>(spv::BuiltIn::PointSize));
        MemberDecorate(gl_per_vertex, 2, spv::Decoration::BuiltIn,
                       static_cast<u32>(spv::BuiltIn::ClipDistance));
        Decorate(gl_per_vertex, spv::Decoration::Block);
        const auto num_verts_in = NumVertices(runtime_info.hw.gs.in_primitive);
        const auto vertices_in = TypeArray(gl_per_vertex, ConstU32(num_verts_in));
        gl_in = Name(DefineVar(vertices_in, spv::StorageClass::Input), "gl_in");
        interfaces.push_back(gl_in);

        const auto num_params = runtime_info.hw.gs.in_vertex_data_size / 4 - 1u;
        for (int param_id = 0; param_id < num_params; ++param_id) {
            const Id type{TypeArray(F32[4], ConstU32(num_verts_in))};
            const Id id{DefineInput(type, param_id)};
            Name(id, fmt::format("gs_in_attr{}", param_id));
            input_params[param_id] =
                GetAttributeInfo(AmdGpu::NumberFormat::Float, id, 4, false, false, true);
        }
        break;
    }
    case SwStage::TessellationControl: {
        invocation_id =
            DefineVariable(U32[1], spv::BuiltIn::InvocationId, spv::StorageClass::Input);
        patch_vertices =
            DefineVariable(U32[1], spv::BuiltIn::PatchVertices, spv::StorageClass::Input);
        primitive_id = DefineVariable(U32[1], spv::BuiltIn::PrimitiveId, spv::StorageClass::Input);

        const u32 num_attrs = Common::AlignUp(runtime_info.sw.tcs.ls_stride, 16) >> 4;
        if (num_attrs > 0) {
            const Id per_vertex_type{TypeArray(F32[4], ConstU32(num_attrs))};
            // The input vertex count isn't statically known, so make length 32 (what
            // glslang does)
            const Id patch_array_type{TypeArray(per_vertex_type, ConstU32(32u))};
            input_attr_array = DefineInput(patch_array_type, 0);
            Name(input_attr_array, "in_attrs");
        }
        break;
    }
    case SwStage::TessellationEval: {
        tess_coord = DefineInput(F32[3], std::nullopt, spv::BuiltIn::TessCoord);
        primitive_id = DefineVariable(U32[1], spv::BuiltIn::PrimitiveId, spv::StorageClass::Input);

        if (runtime_info.sw.tes.hs_output_cp_stride > 64u * 1024u) {
            throw Common::RecoverableFailure{"Tessellation interface stride exceeds 64 KiB LDS"};
        }
        // FIX-SGT-143: both stages declare profile.tess_attr_pad more attributes (AMD).
        const u32 num_attrs =
            TessAttrsWithPad(Common::AlignUp(runtime_info.sw.tes.hs_output_cp_stride, 16) >> 4,
                             profile.tess_attr_pad);
        if (num_attrs > 0) {
            const Id per_vertex_type{TypeArray(F32[4], ConstU32(num_attrs))};
            // The input vertex count isn't statically known, so make length 32 (what
            // glslang does)
            const Id patch_array_type{TypeArray(per_vertex_type, ConstU32(32u))};
            input_attr_array = DefineInput(patch_array_type, 0);
            Name(input_attr_array, "in_attrs");
        }

        const u32 patch_base_location = num_attrs;
        for (size_t index = 0; index < 30; ++index) {
            if (!(info.uses_patches & (1U << index))) {
                continue;
            }
            const Id id{DefineInput(F32[4], patch_base_location + index)};
            Decorate(id, spv::Decoration::Patch);
            Name(id, fmt::format("patch_in{}", index));
            patches[index] = id;
        }
        break;
    }
    default:
        break;
    }
}

u32 EmitContext::LastParamOutputLocation() const {
    // AMD-307: the highest location a parameter output of this stage takes (0 if none), using
    // the same offsets as DefineOutputs. The order check only takes 30/31 when this is below.
    u32 last = 0;
    if (sw_stage == SwStage::Geometry) {
        return info.gs_copy_data.num_attrs > 0 ? info.gs_copy_data.num_attrs - 1 : 0;
    }
    const bool clip_offset = hw_stage == HwStage::Vertex && profile.needs_clip_distance_emulation &&
                             info.stores.GetAny(IR::Attribute::ClipDistance);
    const bool layer_offset = sw_stage == SwStage::Vertex &&
                              runtime_info.sw.vs.tess_emulated_primitive &&
                              info.stores.GetAny(IR::Attribute::RenderTargetIndex);
    const u32 offset = (clip_offset ? 1 : 0) + (layer_offset ? 1 : 0);
    for (u32 i = 0; i < IR::NumParams; i++) {
        if (info.stores.GetAny(IR::Attribute::Param0 + i)) {
            last = std::max(last, i + offset);
        }
    }
    return std::max(last, offset);
}

void EmitContext::DefineVertexBlock() {
    const std::array<Id, 8> zero{f32_zero_value, f32_zero_value, f32_zero_value, f32_zero_value,
                                 f32_zero_value, f32_zero_value, f32_zero_value, f32_zero_value};
    output_position = DefineVariable(F32[4], spv::BuiltIn::Position, spv::StorageClass::Output);
    // FIX-GTS-441: GT Sport draws a surface, then draws over it again with a different vertex
    // shader and a less-or-equal depth test, relying on bit-identical positions. A shader object
    // and a pipeline are compiled separately, so without Invariant their positions could differ
    // in the last bits: with one of the two on shader objects, the garage floor z-fought (flickered
    // or vanished). SHADGT_INVARIANT_POSITION=0 leaves the decoration out.
    static const bool invariant_position = [] {
        const char* env = std::getenv("SHADGT_INVARIANT_POSITION");
        return !(env && env[0] == '0');
    }();
    if (invariant_position) {
        Decorate(output_position, spv::Decoration::Invariant);
    }
    // AMD-307: the stage that feeds the rasterizer also writes the position to two locations the
    // pixel shader reads interpolated and per vertex (see DefineAmdPerVertexAttribs).
    // PERF-SGT-126: a plain vertex shader puts them right after its exports.
    const u32 order_ref_location =
        hw_stage == HwStage::Vertex && sw_stage == SwStage::Vertex &&
                runtime_info.hw.vs.order_location != 0
            ? runtime_info.hw.vs.order_location
            : OrderCheckRefLocation;
    if (profile.vertex_order_check &&
        (hw_stage == HwStage::Vertex || sw_stage == SwStage::Geometry) &&
        LastParamOutputLocation() < order_ref_location) {
        order_ref_out = Name(DefineOutput(F32[4], order_ref_location), "order_ref_out");
        order_vertex_out = Name(DefineOutput(F32[4], order_ref_location + 1), "order_vertex_out");
    }
    const bool needs_clip_distance_emulation = sw_stage == SwStage::Vertex &&
                                               hw_stage == HwStage::Vertex &&
                                               profile.needs_clip_distance_emulation;
    const auto has_clip_distance_outputs = info.stores.GetAny(IR::Attribute::ClipDistance);
    if (has_clip_distance_outputs && !needs_clip_distance_emulation) {
        const Id type{TypeArray(F32[1], ConstU32(8U))};
        const Id initializer{ConstantComposite(type, zero)};
        clip_distances = DefineVariable(type, spv::BuiltIn::ClipDistance, spv::StorageClass::Output,
                                        initializer);
    }
    if (info.stores.GetAny(IR::Attribute::CullDistance)) {
        const Id type{TypeArray(F32[1], ConstU32(8U))};
        const Id initializer{ConstantComposite(type, zero)};
        cull_distances = DefineVariable(type, spv::BuiltIn::CullDistance, spv::StorageClass::Output,
                                        initializer);
    }
    if (info.stores.GetAny(IR::Attribute::PointSize)) {
        output_point_size =
            DefineVariable(F32[1], spv::BuiltIn::PointSize, spv::StorageClass::Output);
    }
    if (info.stores.GetAny(IR::Attribute::RenderTargetIndex)) {
        if (sw_stage == SwStage::Vertex && runtime_info.sw.vs.tess_emulated_primitive) {
            // Layer cannot be a tessellation-control input builtin. Carry it as a user
            // varying until the auxiliary evaluation shader writes the final builtin.
            output_layer = DefineOutput(U32[1], AuxLayerLocation);
        } else {
            output_layer = DefineVariable(U32[1], spv::BuiltIn::Layer, spv::StorageClass::Output);
        }
    }
    if (info.stores.GetAny(IR::Attribute::ViewportIndex)) {
        output_viewport_index =
            DefineVariable(U32[1], spv::BuiltIn::ViewportIndex, spv::StorageClass::Output);
    }
}

void EmitContext::DefineOutputs() {
    switch (sw_stage) {
    case SwStage::Vertex: {
        DefineVertexBlock();
        if (hw_stage == Shader::HwStage::Local) {
            const u32 num_attrs = Common::AlignUp(runtime_info.hw.ls.ls_stride, 16) >> 4;
            if (num_attrs > 0) {
                const Id type{TypeArray(F32[4], ConstU32(num_attrs))};
                output_attr_array = DefineOutput(type, 0);
                Name(output_attr_array, "out_attrs");
            }
        } else {
            const bool needs_clip_distance_emulation =
                hw_stage == HwStage::Vertex && profile.needs_clip_distance_emulation &&
                info.stores.GetAny(IR::Attribute::ClipDistance);
            const bool exports_layer = runtime_info.sw.vs.tess_emulated_primitive &&
                                       info.stores.GetAny(IR::Attribute::RenderTargetIndex);
            const u32 layer_offset = exports_layer ? 1 : 0;
            u32 num_attrs = 0u;
            for (u32 i = 0; i < IR::NumParams; i++) {
                const IR::Attribute param{IR::Attribute::Param0 + i};
                if (!info.stores.GetAny(param)) {
                    continue;
                }
                const u32 num_components = info.stores.NumComponents(param);
                const Id id{
                    DefineOutput(F32[num_components],
                                 i + (needs_clip_distance_emulation ? 1 : 0) + layer_offset)};
                Name(id, fmt::format("out_attr{}", i));
                output_params[i] =
                    GetAttributeInfo(AmdGpu::NumberFormat::Float, id, num_components, true);
                ++num_attrs;
            }

            if (needs_clip_distance_emulation) {
                clip_distances = Id{DefineOutput(F32[MaxEmulatedClipDistances], layer_offset)};
                output_params[num_attrs] = GetAttributeInfo(
                    AmdGpu::NumberFormat::Float, clip_distances, MaxEmulatedClipDistances, true);
                Name(clip_distances, fmt::format("cldist_attr{}", 0));
            }
        }
        break;
    }
    case SwStage::TessellationControl: {
        if (info.stores_tess_level_outer) {
            const Id type{TypeArray(F32[1], ConstU32(4U))};
            output_tess_level_outer =
                DefineOutput(type, std::nullopt, spv::BuiltIn::TessLevelOuter);
            Decorate(output_tess_level_outer, spv::Decoration::Patch);
        }
        if (info.stores_tess_level_inner) {
            const Id type{TypeArray(F32[1], ConstU32(2U))};
            output_tess_level_inner =
                DefineOutput(type, std::nullopt, spv::BuiltIn::TessLevelInner);
            Decorate(output_tess_level_inner, spv::Decoration::Patch);
        }

        if (runtime_info.sw.tcs.hs_output_cp_stride > 64u * 1024u) {
            throw Common::RecoverableFailure{"Tessellation interface stride exceeds 64 KiB LDS"};
        }
        // FIX-SGT-143: both stages declare profile.tess_attr_pad more attributes (AMD).
        const u32 num_attrs =
            TessAttrsWithPad(Common::AlignUp(runtime_info.sw.tcs.hs_output_cp_stride, 16) >> 4,
                             profile.tess_attr_pad);
        if (num_attrs > 0) {
            const Id per_vertex_type{TypeArray(F32[4], ConstU32(num_attrs))};
            // The input vertex count isn't statically known, so make length 32 (what
            // glslang does)
            const Id patch_array_type{
                TypeArray(per_vertex_type, ConstU32(runtime_info.sw.tcs.NumOutputControlPoints()))};
            output_attr_array = DefineOutput(patch_array_type, 0);
            Name(output_attr_array, "out_attrs");
        }

        const u32 patch_base_location = num_attrs;
        for (size_t index = 0; index < 30; ++index) {
            if (!(info.uses_patches & (1U << index))) {
                continue;
            }
            const Id id{DefineOutput(F32[4], patch_base_location + index)};
            Decorate(id, spv::Decoration::Patch);
            Name(id, fmt::format("patch_out{}", index));
            patches[index] = id;
        }
        break;
    }
    case SwStage::TessellationEval: {
        DefineVertexBlock();
        for (u32 i = 0; i < IR::NumParams; i++) {
            const IR::Attribute param{IR::Attribute::Param0 + i};
            if (!info.stores.GetAny(param)) {
                continue;
            }
            const u32 num_components = info.stores.NumComponents(param);
            const Id id{DefineOutput(F32[num_components], i)};
            Name(id, fmt::format("out_attr{}", i));
            output_params[i] =
                GetAttributeInfo(AmdGpu::NumberFormat::Float, id, num_components, true);
        }
        break;
    }
    case SwStage::Fragment: {
        if (info.stores.Get(IR::Attribute::Depth)) {
            frag_depth = DefineVariable(F32[1], spv::BuiltIn::FragDepth, spv::StorageClass::Output);
        }
        if (info.stores.Get(IR::Attribute::SampleMask) || runtime_info.hw.fs.quad_sample_mask) {
            sample_mask = DefineVariable(TypeArray(U32[1], u32_one_value), spv::BuiltIn::SampleMask,
                                         spv::StorageClass::Output);
        }
        if (info.stores.Get(IR::Attribute::StencilRef) && profile.supports_shader_stencil_export) {
            stencil_ref =
                DefineVariable(S32[1], spv::BuiltIn::FragStencilRefEXT, spv::StorageClass::Output);
        }
        u32 num_render_targets = 0;
        for (u32 i = 0; i < IR::NumRenderTargets; i++) {
            const IR::Attribute mrt{IR::Attribute::RenderTarget0 + i};
            if (!info.stores.GetAny(mrt)) {
                continue;
            }
            const u32 num_components = info.stores.NumComponents(mrt);
            const AmdGpu::NumberFormat num_format{runtime_info.hw.fs.color_buffers[i].num_format};
            const Id type{GetAttributeType(*this, num_format)[num_components]};
            Id id;
            if (runtime_info.hw.fs.dual_source_blending) {
                id = DefineOutput(type, 0);
                Decorate(id, spv::Decoration::Index, i);
            } else {
                id = DefineOutput(type, i);
            }
            Name(id, fmt::format("frag_color{}", i));
            frag_outputs[i] = GetAttributeInfo(num_format, id, num_components, true);
            ++num_render_targets;
        }
        // Dual source blending allows at most 2 render targets, one for each source.
        // Fewer targets are allowed but the missing blending source values will be
        // undefined.
        ASSERT_MSG(!runtime_info.hw.fs.dual_source_blending || num_render_targets <= 2,
                   "Dual source blending enabled, there must be at most two MRT exports");
        break;
    }
    case SwStage::Geometry: {
        DefineVertexBlock();
        for (u32 attr_id = 0; attr_id < info.gs_copy_data.num_attrs; attr_id++) {
            const Id id{DefineOutput(F32[4], attr_id)};
            Name(id, fmt::format("out_attr{}", attr_id));
            output_params[attr_id] = GetAttributeInfo(AmdGpu::NumberFormat::Float, id, 4, true);
        }
        break;
    }
    case SwStage::Compute:
        break;
    default:
        UNREACHABLE();
    }
}

void EmitContext::DefinePushDataBlock() {
    // Create push constants block for instance steps rates
    const Id struct_type{
        Name(TypeStruct(F32[1], F32[1], F32[1], F32[1], U32[4], U32[4], U32[4], U32[4],
                        U32[4], U32[4], U32[2]),
             "AuxData")};
    Decorate(struct_type, spv::Decoration::Block);
    MemberName(struct_type, PushData::XOffsetIndex, "xoffset");
    MemberName(struct_type, PushData::YOffsetIndex, "yoffset");
    MemberName(struct_type, PushData::XScaleIndex, "xscale");
    MemberName(struct_type, PushData::YScaleIndex, "yscale");
    MemberName(struct_type, PushData::BufOffsetIndex + 0, "buf_offsets0");
    MemberName(struct_type, PushData::BufOffsetIndex + 1, "buf_offsets1");
    MemberName(struct_type, PushData::BufOffsetIndex + 2, "buf_offsets2");
    MemberName(struct_type, PushData::BufOffsetIndex + 3, "buf_offsets3"); // SHD-002
    MemberName(struct_type, PushData::BufOffsetIndex + 4, "buf_offsets4");
    MemberName(struct_type, PushData::BufOffsetIndex + 5, "buf_offsets5");
    MemberName(struct_type, PushData::QuadSampleMaskIndex, "quad_sample_mask");
    MemberDecorate(struct_type, PushData::XOffsetIndex, spv::Decoration::Offset, 0U);
    MemberDecorate(struct_type, PushData::YOffsetIndex, spv::Decoration::Offset, 4U);
    MemberDecorate(struct_type, PushData::XScaleIndex, spv::Decoration::Offset, 8U);
    MemberDecorate(struct_type, PushData::YScaleIndex, spv::Decoration::Offset, 12U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 0, spv::Decoration::Offset, 16U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 1, spv::Decoration::Offset, 32U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 2, spv::Decoration::Offset, 48U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 3, spv::Decoration::Offset, 64U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 4, spv::Decoration::Offset, 80U);
    MemberDecorate(struct_type, PushData::BufOffsetIndex + 5, spv::Decoration::Offset, 96U);
    MemberDecorate(struct_type, PushData::QuadSampleMaskIndex, spv::Decoration::Offset, 112U);
    push_data_block = DefineVar(struct_type, spv::StorageClass::PushConstant);
    Name(push_data_block, "push_data");
    interfaces.push_back(push_data_block);
}

EmitContext::BufferSpv EmitContext::DefineBuffer(bool is_written, bool is_coherent, u32 elem_shift,
                                                 BufferType buffer_type, Id data_type) {
    // Define array type.
    const Id record_array_type{TypeRuntimeArray(data_type)};
    // Define block struct type. Don't perform decorations twice on the same Id.
    const Id struct_type{TypeStruct(record_array_type)};
    if (std::ranges::find(buf_type_ids, record_array_type.value, &Id::value) ==
        buf_type_ids.end()) {
        Decorate(record_array_type, spv::Decoration::ArrayStride, 1 << elem_shift);
        Decorate(struct_type, spv::Decoration::Block);
        MemberName(struct_type, 0, "data");
        MemberDecorate(struct_type, 0, spv::Decoration::Offset, 0U);
        buf_type_ids.push_back(record_array_type);
    }
    // Define buffer binding interface.
    constexpr auto storage_class = spv::StorageClass::StorageBuffer;
    const Id struct_pointer_type{TypePointer(storage_class, struct_type)};
    const Id pointer_type = TypePointer(storage_class, data_type);
    const Id id{AddGlobalVariable(struct_pointer_type, storage_class)};
    Decorate(id, spv::Decoration::Binding, binding.unified);
    Decorate(id, spv::Decoration::DescriptorSet, Backend::StageSet(u32(sw_stage))); // SHD-002
    if (!is_written) {
        Decorate(id, spv::Decoration::NonWritable);
    } else if (is_coherent) {
        // The guest V# MTYPE marks this buffer as shared between invocations;
        // Coherent forbids caching its accesses in registers across barriers.
        Decorate(id, spv::Decoration::Coherent);
    }
    switch (buffer_type) {
    case BufferType::GdsBuffer:
        Name(id, "gds_buffer");
        break;
    case BufferType::Flatbuf:
        Name(id, "srt_flatbuf");
        break;
    case BufferType::ClipPlanes:
        Name(id, "clip_planes");
        break;
    case BufferType::BdaPagetable:
        Name(id, "bda_pagetable");
        break;
    case BufferType::FaultBuffer:
        Name(id, "fault_buffer");
        break;
    case BufferType::DirectTable:
        Name(id, "direct_table");
        break;
    case BufferType::SharedMemory:
        Name(id, "ssbo_shmem");
        break;
    default:
        Name(id, fmt::format("ssbo_{}", binding.buffer));
        break;
    }
    interfaces.push_back(id);
    return {id, pointer_type};
};

void EmitContext::DefineBuffers() {
    const auto stage = static_cast<u32>(info.sw_stage);
    if (!profile.bindless && // FEAT-SGT-082: no push offsets
        (stage >= StageBufferOffsetCount.size() || info.buffers.size() > StageBufferOffsetCount[stage])) {
        throw Common::RecoverableFailure{"Shader exceeds its stage's push-offset range"};
    }
    for (const auto& desc : info.buffers) {
        const auto buf_sharp = desc.GetSharp(info);
        // MTYPE class 3 marks guest buffers shared between invocations; shared
        // memory lowered to a storage buffer needs the same guarantee.
        const bool is_coherent =
            desc.buffer_type == BufferType::SharedMemory || buf_sharp.mtype == 3;

        // Set indexes for special buffers.
        if (desc.buffer_type == BufferType::Flatbuf) {
            flatbuf_index = buffers.size();
        } else if (desc.buffer_type == BufferType::BdaPagetable) {
            bda_pagetable_index = buffers.size();
        } else if (desc.buffer_type == BufferType::FaultBuffer) {
            fault_buffer_index = buffers.size();
        } else if (desc.buffer_type == BufferType::DirectTable) {
            direct_table_index = buffers.size();
        }

        // Define aliases depending on the shader usage.
        auto& spv_buffer = buffers.emplace_back(binding.buffer++, desc.buffer_type);
        spv_buffer.coherent = is_coherent;
        if (profile.bindless) {
            // FEAT-SGT-082: no buffer variables; BufferPointer reads the stage's table.
            continue;
        }
        if (True(desc.used_types & IR::Type::U64)) {
            spv_buffer.Alias(PointerType::U64) =
                DefineBuffer(desc.is_written, is_coherent, 3, desc.buffer_type, U64);
        }
        if (True(desc.used_types & IR::Type::U32)) {
            spv_buffer.Alias(PointerType::U32) =
                DefineBuffer(desc.is_written, is_coherent, 2, desc.buffer_type, U32[1]);
        }
        if (True(desc.used_types & IR::Type::F32)) {
            spv_buffer.Alias(PointerType::F32) =
                DefineBuffer(desc.is_written, is_coherent, 2, desc.buffer_type, F32[1]);
        }
        if (True(desc.used_types & IR::Type::U16)) {
            spv_buffer.Alias(PointerType::U16) =
                DefineBuffer(desc.is_written, is_coherent, 1, desc.buffer_type, U16);
        }
        if (True(desc.used_types & IR::Type::U8)) {
            spv_buffer.Alias(PointerType::U8) =
                DefineBuffer(desc.is_written, is_coherent, 0, desc.buffer_type, U8);
        }
        ++binding.unified;
    }
}

spv::ImageFormat GetFormat(const AmdGpu::Image& image) {
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Uint) {
        return spv::ImageFormat::R32ui;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Sint) {
        return spv::ImageFormat::R32i;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::R32f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32_32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::Rg32f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32_32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Uint) {
        return spv::ImageFormat::Rg32ui;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32_32_32_32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Uint) {
        return spv::ImageFormat::Rgba32ui;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::R16f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Uint) {
        return spv::ImageFormat::R16ui;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16_16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::Rg16f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16_16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Snorm) {
        return spv::ImageFormat::Rg16Snorm;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format8_8 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) {
        return spv::ImageFormat::Rg8;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16_16_16_16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::Rgba16f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format16_16_16_16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) {
        return spv::ImageFormat::Rgba16;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format8 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) {
        return spv::ImageFormat::R8;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format8_8_8_8 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) {
        return spv::ImageFormat::Rgba8;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format8_8_8_8 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Uint) {
        return spv::ImageFormat::Rgba8ui;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format10_11_11 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::R11fG11fB10f;
    }
    if (image.GetDataFmt() == AmdGpu::DataFormat::Format32_32_32_32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        return spv::ImageFormat::Rgba32f;
    }
    UNREACHABLE_MSG("Unknown storage format data_format={}, num_format={}", image.GetDataFmt(),
                    image.GetNumberFmt());
}

Id ImageType(EmitContext& ctx, const ImageResource& desc, Id sampled_type) {
    const auto image = desc.GetSharp(ctx.info);
    const auto format = desc.is_atomic ? GetFormat(image) : spv::ImageFormat::Unknown;
    const auto type = image.GetViewType(desc.is_array);
    const u32 sampled = desc.is_written ? 2 : 1;
    if (desc.post_op == SharpFetchPostOp::NativeCubeSampling) {
        ctx.AddCapability(spv::Capability::SampledCubeArray);
        return ctx.TypeImage(sampled_type, spv::Dim::Cube, false, true, false, sampled, format);
    }
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color2D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, false, false, sampled, format);
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, true, false, sampled, format);
    case AmdGpu::ImageType::Color2DMsaa:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, false, true, sampled, format);
    case AmdGpu::ImageType::Color2DMsaaArray:
        if (!MsaaArrayEnabled()) {
            break;
        }
        // FIX-GT7-125: a multisampled array; a storage one needs ImageMSArray.
        if (sampled == 2) {
            ctx.AddCapability(spv::Capability::ImageMSArray);
        }
        return ctx.TypeImage(sampled_type, spv::Dim::Dim2D, false, true, true, sampled, format);
    case AmdGpu::ImageType::Color3D:
        return ctx.TypeImage(sampled_type, spv::Dim::Dim3D, false, false, false, sampled, format);
    default:
        break;
    }
    // FIX-GT7-125: which program and T#.
    UNREACHABLE_MSG("Invalid texture type {} (program {:#x}, T# {:#x} format {}/{} {}x{}, {} "
                    "samples)",
                    type, ctx.info.pgm_hash, image.Address(), u32(image.GetDataFmt()),
                    u32(image.GetNumberFmt()), image.width + 1, image.height + 1,
                    image.NumSamples());
}

void EmitContext::DefineImagesAndSamplers() {
    for (const auto& image_desc : info.images) {
        const auto sharp = image_desc.GetSharp(info);
        const auto nfmt = sharp.GetNumberFmt();
        const bool is_integer = AmdGpu::IsInteger(nfmt);
        const bool is_storage = image_desc.is_written;
        const MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const VectorIds& data_types = GetAttributeType(*this, nfmt);
        const Id sampled_type = data_types[1];
        const Id image_type{ImageType(*this, image_desc, sampled_type)};

        const u32 num_bindings = image_desc.NumBindings(info);
        Id pointee_type = image_type;
        if (mip_fallback_mode == MipStorageFallbackMode::DynamicIndex) {
            pointee_type = TypeArray(pointee_type, ConstU32(num_bindings));
        }

        Id id{};
        if (profile.bindless) {
            // FEAT-SGT-082: read from the heap (ImagePointer).
            BindlessHeapVariable(image_type, is_storage);
        } else {
        const Id pointer_type{TypePointer(spv::StorageClass::UniformConstant, pointee_type)};
        id = AddGlobalVariable(pointer_type, spv::StorageClass::UniformConstant);
        Decorate(id, spv::Decoration::Binding, binding.unified);
        binding.unified += num_bindings;
        Decorate(id, spv::Decoration::DescriptorSet, Backend::StageSet(u32(sw_stage))); // SHD-002
        Name(id, fmt::format("{}_{}{}", hw_stage, "img", images.size()));
        }
        images.push_back({
            .data_types = &data_types,
            .id = id,
            .sampled_type = is_storage ? sampled_type : TypeSampledImage(image_type),
            .image_type = image_type,
            .view_type = sharp.GetViewType(image_desc.is_array),
            .is_integer = is_integer,
            .is_storage = is_storage,
            .native_cube = image_desc.post_op == SharpFetchPostOp::NativeCubeSampling,
            .mip_fallback_mode = mip_fallback_mode,
            .table_word = image_words,
        });
        image_words += num_bindings;
        if (Sirit::ValidId(id)) {
            interfaces.push_back(id);
        }
    }
    if (std::ranges::any_of(info.images,
                            [](const ImageResource& image) { return image.is_atomic; })) {
        image_u32 = TypePointer(spv::StorageClass::Image, U32[1]);
        image_f32 = TypePointer(spv::StorageClass::Image, F32[1]);
    }
    if (info.samplers.empty()) {
        return;
    }
    sampler_type = TypeSampler();
    sampler_pointer_type = TypePointer(spv::StorageClass::UniformConstant, sampler_type);
    if (profile.bindless) {
        // FEAT-SGT-082: the heap's sampler array (binding 2).
        heap_samplers = AddGlobalVariable(
            TypePointer(spv::StorageClass::UniformConstant, TypeRuntimeArray(sampler_type)),
            spv::StorageClass::UniformConstant);
        Decorate(heap_samplers, spv::Decoration::Binding, 2U);
        Decorate(heap_samplers, spv::Decoration::DescriptorSet, 0U);
        Name(heap_samplers, "heap_samplers");
        interfaces.push_back(heap_samplers);
        samplers.resize(info.samplers.size());
        return;
    }
    for (const auto& samp_desc : info.samplers) {
        const Id id{AddGlobalVariable(sampler_pointer_type, spv::StorageClass::UniformConstant)};
        Decorate(id, spv::Decoration::Binding, binding.unified++);
        Decorate(id, spv::Decoration::DescriptorSet, Backend::StageSet(u32(sw_stage))); // SHD-002
        Name(id, fmt::format("{}_{}{}", hw_stage, "samp", samplers.size()));
        samplers.push_back(id);
        interfaces.push_back(id);
    }
}

void EmitContext::DefineSharedMemory() {
    if (std::popcount(static_cast<u32>(info.shared_types)) == 0) {
        return;
    }
    if (profile.intel_arc_workarounds) {
        info.shared_types |= IR::Type::U32; // FIX-188: the 64-bit halves are 32-bit accesses
    }
    const auto num_types = std::popcount(static_cast<u32>(info.shared_types));
    ASSERT(info.hw_stage == HwStage::Compute);
    const u32 shared_memory_size =
        runtime_info.hw.cs.shared_memory_size + info.shared_memory_scratch_size;

    const auto make_type = [&](IR::Type type, Id element_type, u32 element_size,
                               std::string_view name) {
        if (False(info.shared_types & type)) {
            // Skip unused shared memory types.
            return std::make_tuple(Id{}, Id{}, Id{});
        }

        const u32 num_elements{Common::DivCeil(shared_memory_size, element_size)};
        const Id array_type{TypeArray(element_type, ConstU32(num_elements))};

        const auto mem_type = [&] {
            if (num_types > 1) {
                const Id struct_type{TypeStruct(array_type)};
                Decorate(struct_type, spv::Decoration::Block);
                MemberDecorate(struct_type, 0u, spv::Decoration::Offset, 0u);
                return struct_type;
            } else {
                return array_type;
            }
        }();

        const Id pointer = TypePointer(spv::StorageClass::Workgroup, mem_type);
        const Id element_pointer = TypePointer(spv::StorageClass::Workgroup, element_type);
        const Id variable = AddGlobalVariable(pointer, spv::StorageClass::Workgroup);
        Name(variable, name);
        interfaces.push_back(variable);

        if (num_types > 1) {
            Decorate(array_type, spv::Decoration::ArrayStride, element_size);
            Decorate(variable, spv::Decoration::Aliased);
        }

        return std::make_tuple(variable, element_pointer, pointer);
    };
    std::tie(shared_memory_u16, shared_u16, shared_memory_u16_type) =
        make_type(IR::Type::U16, U16, 2u, "shared_mem_u16");
    std::tie(shared_memory_u32, shared_u32, shared_memory_u32_type) =
        make_type(IR::Type::U32, U32[1], 4u, "shared_mem_u32");
    std::tie(shared_memory_u64, shared_u64, shared_memory_u64_type) =
        make_type(IR::Type::U64, U64, 8u, "shared_mem_u64");
}

Id EmitContext::DefineFloat32ToUfloatM5(u32 mantissa_bits, const std::string_view name) {
    // https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/util/format_r11g11b10f.h
    const auto func_type{TypeFunction(U32[1], F32[1])};
    const auto func{OpFunction(U32[1], spv::FunctionControlMask::MaskNone, func_type)};
    const auto value{OpFunctionParameter(F32[1])};
    Name(func, name);
    AddLabel();

    const auto raw_value{OpBitcast(U32[1], value)};
    const auto exponent{
        OpBitcast(S32[1], OpBitFieldSExtract(U32[1], raw_value, ConstU32(23U), ConstU32(8U)))};
    const auto sign{OpBitFieldUExtract(U32[1], raw_value, ConstU32(31U), ConstU32(1U))};

    const auto is_zero{OpLogicalOr(U1[1], OpIEqual(U1[1], raw_value, ConstU32(0U)),
                                   OpIEqual(U1[1], sign, ConstU32(1U)))};
    const auto is_nan{OpIsNan(U1[1], value)};
    const auto is_inf{OpIsInf(U1[1], value)};
    const auto is_denorm{OpSLessThanEqual(U1[1], exponent, ConstS32(-15))};

    const auto denorm_mantissa{OpConvertFToU(
        U32[1],
        OpRoundEven(F32[1], OpFMul(F32[1], value,
                                   ConstF32(static_cast<float>(1 << (mantissa_bits + 14))))))};
    const auto denorm_overflow{
        OpINotEqual(U1[1], OpShiftRightLogical(U32[1], denorm_mantissa, ConstU32(mantissa_bits)),
                    ConstU32(0U))};
    const auto denorm{
        OpSelect(U32[1], denorm_overflow, ConstU32(1U << mantissa_bits), denorm_mantissa)};

    const auto norm_mantissa{OpConvertFToU(
        U32[1],
        OpRoundEven(F32[1],
                    OpLdexp(F32[1], value,
                            OpISub(S32[1], ConstS32(static_cast<int>(mantissa_bits)), exponent))))};
    const auto norm_overflow{
        OpUGreaterThanEqual(U1[1], norm_mantissa, ConstU32(2U << mantissa_bits))};
    const auto norm_final_mantissa{OpBitwiseAnd(
        U32[1],
        OpSelect(U32[1], norm_overflow, OpShiftRightLogical(U32[1], norm_mantissa, ConstU32(1U)),
                 norm_mantissa),
        ConstU32((1U << mantissa_bits) - 1))};
    const auto norm_final_exponent{OpBitcast(
        U32[1],
        OpIAdd(S32[1],
               OpSelect(S32[1], norm_overflow, OpIAdd(S32[1], exponent, ConstS32(1)), exponent),
               ConstS32(15)))};
    const auto norm{OpBitFieldInsert(U32[1], norm_final_mantissa, norm_final_exponent,
                                     ConstU32(mantissa_bits), ConstU32(5U))};

    const auto result{OpSelect(U32[1], is_zero, ConstU32(0U),
                               OpSelect(U32[1], is_nan, ConstU32(31u << mantissa_bits | 1U),
                                        OpSelect(U32[1], is_inf, ConstU32(31U << mantissa_bits),
                                                 OpSelect(U32[1], is_denorm, denorm, norm))))};

    OpReturnValue(result);
    OpFunctionEnd();
    return func;
}

Id EmitContext::DefineUfloatM5ToFloat32(u32 mantissa_bits, const std::string_view name) {
    // https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/util/format_r11g11b10f.h
    const auto func_type{TypeFunction(F32[1], U32[1])};
    const auto func{OpFunction(F32[1], spv::FunctionControlMask::MaskNone, func_type)};
    const auto value{OpFunctionParameter(U32[1])};
    Name(func, name);
    AddLabel();

    const Id exponent{OpBitFieldUExtract(U32[1], value, ConstU32(mantissa_bits), ConstU32(5U))};
    const Id mantissa{OpBitFieldUExtract(U32[1], value, ConstU32(0U), ConstU32(mantissa_bits))};
    const Id mantissa_f{OpConvertUToF(F32[1], mantissa)};
    const Id a{OpSelect(F32[1], OpINotEqual(U1[1], mantissa, u32_zero_value),
                        OpFMul(F32[1], ConstF32(1.f / (1 << (14 + mantissa_bits))), mantissa_f),
                        f32_zero_value)};
    const Id b{OpBitcast(F32[1], OpBitwiseOr(U32[1], mantissa, ConstU32(0x7f800000U)))};
    const Id exponent_c{OpISub(U32[1], exponent, ConstU32(15U))};
    const Id scale_a{
        OpFDiv(F32[1], ConstF32(1.f),
               OpConvertUToF(F32[1], OpShiftLeftLogical(U32[1], u32_one_value,
                                                        OpSNegate(U32[1], exponent_c))))};
    const Id scale_b{OpConvertUToF(F32[1], OpShiftLeftLogical(U32[1], u32_one_value, exponent_c))};
    const Id scale{
        OpSelect(F32[1], OpSLessThan(U1[1], exponent_c, u32_zero_value), scale_a, scale_b)};
    const Id c{OpFMul(F32[1], scale,
                      OpFAdd(F32[1], ConstF32(1.f),
                             OpFDiv(F32[1], mantissa_f, ConstF32(f32(1 << mantissa_bits)))))};
    const Id result{OpSelect(F32[1], OpIEqual(U1[1], exponent, u32_zero_value), a,
                             OpSelect(F32[1], OpIEqual(U1[1], exponent, ConstU32(31U)), b, c))};
    OpReturnValue(result);
    OpFunctionEnd();
    return func;
}

// PERF-SGT-478: the flattened user data as an array behind their device address. The reads' offsets
// are constants below flattened_bufsize_dw, and a draw or dispatch whose row has no address is not
// recorded, so there is no bounds check.
void EmitContext::DefineFlatConstants(u32 entry) {
    // (A length of its own: this type's decorations must not land on another u32 array's.)
    const Id words = TypeArray(U32[1], ConstU32(65536U));
    Decorate(words, spv::Decoration::ArrayStride, 4U);
    const Id block = TypeStruct(words);
    Decorate(block, spv::Decoration::Block);
    MemberName(block, 0, "constants");
    MemberDecorate(block, 0, spv::Decoration::Offset, 0U);
    MemberDecorate(block, 0, spv::Decoration::NonWritable);
    flat_constants = OpConvertUToPtr(TypePointer(spv::StorageClass::PhysicalStorageBuffer, block),
                                     DirectTableAddress(entry));
    Name(flat_constants, "flat_constants");
}

Id EmitContext::DirectTableWord(u32 index) {
    if (index < direct_table_words.size() && Sirit::ValidId(direct_table_words[index])) {
        return direct_table_words[index];
    }
    if (profile.bindless) {
        // FEAT-SGT-082: the stage's table, a uniform buffer window of the heap.
        return BindlessTableWord(ConstU32(index));
    }
    const auto& table = buffers[direct_table_index];
    const auto [id, pointer_type] = table.Alias(PointerType::U32);
    return OpLoad(U32[1], OpAccessChain(pointer_type, id, u32_zero_value, ConstU32(index)));
}

Id EmitContext::DirectTableAddress(u32 index) {
    const Id lo = OpUConvert(U64, DirectTableWord(index));
    const Id hi = OpUConvert(U64, DirectTableWord(index + 1));
    return OpBitwiseOr(U64, lo, OpShiftLeftLogical(U64, hi, ConstU32(32U)));
}

// D2: guest address -> device address through the two-level page table (16 KiB pages; L1
// entries cover 32 MiB). Unmapped addresses resolve into a zero page, so loads give 0.
Id EmitContext::DefineDirectTranslate() {
    const auto func_type{TypeFunction(U64, U64)};
    const auto func{OpFunction(U64, spv::FunctionControlMask::MaskNone, func_type)};
    const auto address{OpFunctionParameter(U64)};
    Name(func, "direct_translate");
    AddLabel();
    const Id l1 = DirectTableAddress(0);
    const Id zero_page = DirectTableAddress(2);
    const Id l1_index = OpBitwiseAnd(U64, OpShiftRightLogical(U64, address, ConstU32(25U)),
                                     Constant(U64, u64{(1ULL << 15) - 1}));
    const Id l1_entry = OpIAdd(U64, l1, OpShiftLeftLogical(U64, l1_index, ConstU32(3U)));
    const Id l2 = OpLoad(U64, OpConvertUToPtr(physical_pointer_type_u64, l1_entry),
                         spv::MemoryAccessMask::Aligned, 8u);
    const Id l2_index = OpBitwiseAnd(U64, OpShiftRightLogical(U64, address, ConstU32(14U)),
                                     Constant(U64, u64{2047}));
    const Id l2_entry = OpSelect(U64, OpIEqual(U1[1], l2, u64_zero_value), zero_page,
                                 OpIAdd(U64, l2, OpShiftLeftLogical(U64, l2_index, ConstU32(3U))));
    const Id page = OpLoad(U64, OpConvertUToPtr(physical_pointer_type_u64, l2_entry),
                           spv::MemoryAccessMask::Aligned, 8u);
    const Id in_page = OpBitwiseAnd(U64, address, Constant(U64, u64{0x3fff}));
    const Id result = OpSelect(U64, OpIEqual(U1[1], page, u64_zero_value), zero_page,
                               OpIAdd(U64, page, in_page));
    OpReturnValue(result);
    OpFunctionEnd();
    return func;
}

bool EmitContext::IsDirectBuffer(u32 handle) const {
    // FEAT-SGT-082: bindless reads take BufferPointer, which picks the direct path per row.
    return !profile.bindless && info.uses_direct && handle < info.buffers.size() &&
           info.buffers[handle].IsDirectEligible();
}

Id EmitContext::EmitDirectLoad(u32 handle, Id byte_offset, u32 bytes, Id result_type,
                               Id physical_pointer_type, const std::function<Id()>& fallback) {
    // Table entry of the buffer: base address (2 words), size in bytes, valid.
    const u32 entry = 4 + handle * 4;
    const Id direct_label = OpLabel();
    const Id fallback_label = OpLabel();
    const Id merge_label = OpLabel();
    const Id mode = DirectTableWord(entry + 3);
    Id valid = OpINotEqual(U1[1], mode, u32_zero_value);
    if (info.hw_stage == HwStage::Compute &&
        info.buffers[handle].post_op == SharpFetchPostOp::ReadConstPointer) {
        // 0: ordinary SSBO, 1: direct guest reads, >1: SSBO prefix length. Reads beyond
        // the prefix retain the original direct path and its full guest-buffer bounds.
        const Id end = OpIAdd(U32[1], byte_offset, ConstU32(bytes));
        const Id cached = OpLogicalAnd(U1[1], OpUGreaterThan(U1[1], mode, ConstU32(1U)),
            OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, mode),
                          OpUGreaterThanEqual(U1[1], end, byte_offset)));
        valid = OpLogicalAnd(U1[1], valid, OpLogicalNot(U1[1], cached));
    }
    OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(valid, direct_label, fallback_label);

    AddLabel(direct_label);
    const Id base = DirectTableAddress(entry);
    const Id size = DirectTableWord(entry + 2);
    const Id end = OpIAdd(U32[1], byte_offset, ConstU32(bytes));
    const Id in_bounds = OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, size),
                                      OpUGreaterThanEqual(U1[1], end, byte_offset));
    const Id address = OpSelect(U64, in_bounds, OpIAdd(U64, base, OpUConvert(U64, byte_offset)),
                                u64_zero_value);
    const Id device = OpFunctionCall(U64, direct_translate, address);
    const Id value = OpLoad(result_type, OpConvertUToPtr(physical_pointer_type, device),
                            spv::MemoryAccessMask::Aligned, std::min(bytes, 4u));
    OpBranch(merge_label);

    AddLabel(fallback_label);
    const Id fallback_value = fallback();
    OpBranch(merge_label);

    AddLabel(merge_label);
    return OpPhi(result_type, value, direct_label, fallback_value, fallback_label);
}

bool EmitContext::CanGroupDirectLoads(u32 handle) const {
    return DirectLoadGroupsEnabled() && IsDirectBuffer(handle) &&
           !(info.hw_stage == HwStage::Compute &&
             info.buffers[handle].post_op == SharpFetchPostOp::ReadConstPointer);
}

std::vector<Id> EmitContext::EmitDirectLoads(u32 handle, const std::vector<DirectPart>& parts) {
    std::vector<Id> values;
    values.reserve(parts.size());
    if (parts.size() == 1 || !CanGroupDirectLoads(handle)) {
        for (const DirectPart& part : parts) {
            values.push_back(EmitDirectLoad(handle, part.byte_offset, part.bytes,
                                            part.result_type, part.physical_pointer_type,
                                            part.fallback));
        }
        return values;
    }
    // The same table word picks the path for every read of the buffer, so one branch serves
    // them all; inside it each read is exactly what EmitDirectLoad does.
    const u32 entry = 4 + handle * 4;
    const Id direct_label = OpLabel();
    const Id fallback_label = OpLabel();
    const Id merge_label = OpLabel();
    const Id valid = OpINotEqual(U1[1], DirectTableWord(entry + 3), u32_zero_value);
    OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(valid, direct_label, fallback_label);

    AddLabel(direct_label);
    const Id base = DirectTableAddress(entry);
    const Id size = DirectTableWord(entry + 2);
    std::vector<Id> direct_values;
    direct_values.reserve(parts.size());
    for (const DirectPart& part : parts) {
        const Id end = OpIAdd(U32[1], part.byte_offset, ConstU32(part.bytes));
        const Id in_bounds =
            OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, size),
                         OpUGreaterThanEqual(U1[1], end, part.byte_offset));
        const Id address =
            OpSelect(U64, in_bounds, OpIAdd(U64, base, OpUConvert(U64, part.byte_offset)),
                     u64_zero_value);
        const Id device = OpFunctionCall(U64, direct_translate, address);
        direct_values.push_back(OpLoad(part.result_type,
                                       OpConvertUToPtr(part.physical_pointer_type, device),
                                       spv::MemoryAccessMask::Aligned, std::min(part.bytes, 4u)));
    }
    const Id direct_end = last_label;
    OpBranch(merge_label);

    AddLabel(fallback_label);
    std::vector<Id> fallback_values;
    fallback_values.reserve(parts.size());
    for (const DirectPart& part : parts) {
        fallback_values.push_back(part.fallback());
    }
    const Id fallback_end = last_label;
    OpBranch(merge_label);

    AddLabel(merge_label);
    for (size_t i = 0; i < parts.size(); ++i) {
        values.push_back(OpPhi(parts[i].result_type, direct_values[i], direct_end,
                               fallback_values[i], fallback_end));
    }
    return values;
}

Id EmitContext::DefineGetBdaPointer() {
    const auto caching_pagebits{Constant(U64, static_cast<u64>(profile.sparse_page_shift))};
    const auto caching_pagemask{
        Constant(U64, static_cast<u64>((1u << profile.sparse_page_shift) - 1))};

    const auto func_type{TypeFunction(U64, U64)};
    const auto func{OpFunction(U64, spv::FunctionControlMask::MaskNone, func_type)};
    const auto address{OpFunctionParameter(U64)};
    Name(func, "get_bda_pointer");
    AddLabel();

    const auto fault_label{OpLabel()};
    const auto available_label{OpLabel()};
    const auto merge_label{OpLabel()};

    // Get page BDA
    const auto page{OpShiftRightLogical(U64, address, caching_pagebits)};
    const auto page32{OpUConvert(U32[1], page)};
    const auto bda{BufferLoad(BufferPointer(u32(bda_pagetable_index), PointerType::U64, page32, false), U64)};

    // Check if page is GPU cached
    const auto is_fault{OpIEqual(U1[1], bda, u64_zero_value)};
    OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(is_fault, fault_label, available_label);

    // First time acces, mark as fault
    AddLabel(fault_label);
    const auto page_div32{OpShiftRightLogical(U32[1], page32, ConstU32(5U))};
    const auto page_mod32{OpBitwiseAnd(U32[1], page32, ConstU32(31U))};
    const auto page_mask{OpShiftLeftLogical(U32[1], u32_one_value, page_mod32)};
    const auto fault_ptr{BufferPointer(u32(fault_buffer_index), PointerType::U32, page_div32, true)};
    const auto fault_value{BufferLoad(fault_ptr, U32[1])};
    const auto fault_value_masked{OpBitwiseOr(U32[1], fault_value, page_mask)};
    BufferStore(fault_ptr, fault_value_masked);

    // Return null pointer
    const auto fallback_result{u64_zero_value};
    OpBranch(merge_label);

    // Value is available, compute address
    AddLabel(available_label);
    const auto offset_in_bda{OpBitwiseAnd(U64, address, caching_pagemask)};
    const auto addr{OpIAdd(U64, bda, offset_in_bda)};
    OpBranch(merge_label);

    // Merge
    AddLabel(merge_label);
    const auto result{OpPhi(U64, addr, available_label, fallback_result, fault_label)};
    OpReturnValue(result);
    OpFunctionEnd();
    return func;
}

Id EmitContext::DefineReadConst(bool dynamic) {
    const auto func_type{!dynamic ? TypeFunction(U32[1], U32[2], U32[1], U32[1])
                                  : TypeFunction(U32[1], U32[2], U32[1])};
    const auto func{OpFunction(U32[1], spv::FunctionControlMask::MaskNone, func_type)};
    const auto base{OpFunctionParameter(U32[2])};
    const auto offset{OpFunctionParameter(U32[1])};
    const auto flatbuf_offset{!dynamic ? OpFunctionParameter(U32[1]) : Id{}};
    Name(func, dynamic ? "read_const_dynamic" : "read_const");
    AddLabel();

    const auto base_lo{OpUConvert(U64, OpCompositeExtract(U32[1], base, 0))};
    const auto base_hi{OpUConvert(U64, OpCompositeExtract(U32[1], base, 1))};
    const auto base_shift{OpShiftLeftLogical(U64, base_hi, ConstU32(32U))};
    const auto base_addr{OpBitwiseOr(U64, base_lo, base_shift)};
    const auto offset_bytes{OpShiftLeftLogical(U32[1], offset, ConstU32(2U))};
    const auto addr{OpIAdd(U64, base_addr, OpUConvert(U64, offset_bytes))};

    const auto result = EmitDwordMemoryRead(addr, [&]() {
        if (dynamic) {
            return u32_zero_value;
        } else {
            return EmitFlatbufferLoad(flatbuf_offset);
        }
    });

    OpReturnValue(result);
    OpFunctionEnd();
    return func;
}

// FEAT-SGT-082: bindless mode.
std::pair<Id, Id> EmitContext::BindlessTablePlace() {
    if (Sirit::ValidId(bindless_table_slot)) {
        return {bindless_table_slot, bindless_table_base};
    }
    // 8 bytes of the push block's offset area (PushData::BindlessTableByte), clear of the
    // checkerboard sample offsets (bytes 12-15): the window slot, then the byte offset in it.
    const u32 byte = PushData::BindlessTableByte(Backend::StageSet(u32(sw_stage)));
    const Id ptr_type = TypePointer(spv::StorageClass::PushConstant, U32[1]);
    const Id member = ConstU32(PushData::BufOffsetIndex + byte / 16);
    const u32 comp = (byte % 16) / 4;
    const Id slot = OpLoad(U32[1], OpAccessChain(ptr_type, push_data_block, member, ConstU32(comp)));
    const Id offset =
        OpLoad(U32[1], OpAccessChain(ptr_type, push_data_block, member, ConstU32(comp + 1)));
    return {slot, OpShiftRightLogical(U32[1], offset, ConstU32(4U))};
}

Id EmitContext::BindlessTableWord(Id word) {
    if (!Sirit::ValidId(heap_tables)) {
        // The heap's binding 4: uniform buffers of 64 KB (a uvec4 array), one per window.
        const Id array_type = TypeArray(U32[4], ConstU32(4096U));
        Decorate(array_type, spv::Decoration::ArrayStride, 16U);
        const Id block = TypeStruct(array_type);
        Decorate(block, spv::Decoration::Block);
        MemberName(block, 0, "words");
        MemberDecorate(block, 0, spv::Decoration::Offset, 0U);
        heap_tables = AddGlobalVariable(
            TypePointer(spv::StorageClass::Uniform, TypeRuntimeArray(block)),
            spv::StorageClass::Uniform);
        Decorate(heap_tables, spv::Decoration::Binding, 4U);
        Decorate(heap_tables, spv::Decoration::DescriptorSet, 0U);
        Name(heap_tables, "heap_tables");
        interfaces.push_back(heap_tables);
    }
    const auto [slot, base] = BindlessTablePlace();
    const Id vec = OpIAdd(U32[1], base, OpShiftRightLogical(U32[1], word, ConstU32(2U)));
    const Id comp = OpBitwiseAnd(U32[1], word, ConstU32(3U));
    const Id pointer = TypePointer(spv::StorageClass::Uniform, U32[1]);
    return OpLoad(U32[1], OpAccessChain(pointer, heap_tables, slot, u32_zero_value, vec, comp));
}

std::pair<u32, Id> EmitContext::PhysicalElement(PointerType alias) {
    u32 shift{};
    Id physical{};
    switch (alias) {
    case PointerType::U8:
        shift = 0, physical = physical_pointer_type_u8;
        break;
    case PointerType::U16:
        shift = 1, physical = physical_pointer_type_u16;
        break;
    case PointerType::U32:
        shift = 2, physical = physical_pointer_type_u32;
        break;
    case PointerType::F32:
        shift = 2, physical = physical_pointer_type_f32;
        break;
    case PointerType::U64:
        shift = 3, physical = physical_pointer_type_u64;
        break;
    default:
        UNREACHABLE_MSG("FEAT-SGT-082: buffer alias {}", u32(alias));
    }
    ASSERT_MSG(Sirit::ValidId(physical), "FEAT-SGT-082: no physical pointer type for alias {}",
               u32(alias));
    return {shift, physical};
}

bool EmitContext::BindlessWalks(u32 handle) const {
    return profile.bindless && Sirit::ValidId(direct_translate) && info.uses_direct &&
           handle < info.buffers.size() && info.buffers[handle].IsDirectEligible();
}

// PERF-SGT-476: a buffer that may hold a guest address is read behind a branch on its row's mode,
// as EmitDirectLoad does without bindless: the page-table walk runs for a guest address only.
// Selecting between the two addresses instead ran the walk on every read and threw it away (GT7's
// heaviest compute shader has 249 such reads, and next to no draw binds a guest address). Each arm
// loads for itself, as there: the form whose walk the driver was seen to skip.
Id EmitContext::BufferRead(u32 handle, PointerType alias, Id index, Id type) {
    if (!BindlessWalks(handle) || !BindlessWalkBranchEnabled()) {
        return BufferLoad(BufferPointer(handle, alias, index, false), type);
    }
    const auto [shift, physical] = PhysicalElement(alias);
    const u32 bytes = 1u << shift;
    const u32 entry = TableEntry(handle);
    const bool coherent = buffers[handle].coherent;
    const Id byte = shift == 0 ? index : OpShiftLeftLogical(U32[1], index, ConstU32(shift));
    const Id size = DirectTableWord(entry + 2);
    const Id end = OpIAdd(U32[1], byte, ConstU32(bytes));
    const Id in_bounds = OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, size),
                                      OpUGreaterThanEqual(U1[1], end, byte));
    const Id address = OpIAdd(U64, DirectTableAddress(entry), OpUConvert(U64, byte));
    // The branch depends on the row alone, so every read of a buffer branches the same way.
    const Id is_guest = OpIEqual(U1[1], DirectTableWord(entry + 3), u32_one_value);
    const Id guest_label = OpLabel();
    const Id device_label = OpLabel();
    const Id merge_label = OpLabel();
    OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(is_guest, guest_label, device_label);

    // Outside the buffer (mode 0: size 0) either arm reads the zero page.
    // Mode 1: a guest address.
    AddLabel(guest_label);
    const Id walked = OpFunctionCall(U64, direct_translate,
                                     OpSelect(U64, in_bounds, address, u64_zero_value));
    const Id guest = OpSelect(U64, in_bounds, walked, DirectTableAddress(2));
    const Id guest_value = BufferLoad({OpConvertUToPtr(physical, guest), bytes, coherent}, type);
    OpBranch(merge_label);

    // Mode 2: a device address.
    AddLabel(device_label);
    const Id device = OpSelect(U64, in_bounds, address, DirectTableAddress(2));
    const Id device_value = BufferLoad({OpConvertUToPtr(physical, device), bytes, coherent}, type);
    OpBranch(merge_label);

    AddLabel(merge_label);
    return OpPhi(type, guest_value, guest_label, device_value, device_label);
}

EmitContext::BufferElement EmitContext::BufferPointer(u32 handle, PointerType alias, Id index,
                                                      bool write) {
    const auto& buffer = buffers[handle];
    if (!profile.bindless) {
        const auto [id, pointer_type] = buffer.Alias(alias);
        const Id zero = alias == PointerType::U64 ? u64_zero_value : u32_zero_value;
        return {OpAccessChain(pointer_type, id, zero, index), 0, false};
    }
    const auto [shift, physical] = PhysicalElement(alias);
    const u32 bytes = 1u << shift;
    const u32 entry = TableEntry(handle);
    const Id byte = shift == 0 ? index : OpShiftLeftLogical(U32[1], index, ConstU32(shift));
    if (BindlessBufferIsDescriptor(handle)) {
        // The heap's descriptor for the whole buffer, indexed from the draw's start. Outside
        // the draw's range the index is past any buffer: robustness2 reads zeros, drops writes.
        const Id slot = DirectTableWord(entry);
        const Id start = DirectTableWord(entry + 1);
        const Id size = DirectTableWord(entry + 2);
        const Id end = OpIAdd(U32[1], byte, ConstU32(bytes));
        const Id in_bounds = OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, size),
                                          OpUGreaterThanEqual(U1[1], end, byte));
        const Id at_byte = OpIAdd(U32[1], start, byte);
        const Id element =
            shift == 0 ? at_byte : OpShiftRightLogical(U32[1], at_byte, ConstU32(shift));
        const Id at = OpSelect(U32[1], in_bounds, element, ConstU32(0xFFFFFFFFu));
        const bool written = write || (handle < info.buffers.size() && info.buffers[handle].is_written);
        const auto [variable, pointer_type] =
            BindlessBufferVariable(alias, written, buffer.coherent);
        return {OpAccessChain(pointer_type, variable, slot, u32_zero_value, at), 0, false};
    }
    const Id base = DirectTableAddress(entry);
    const Id size = DirectTableWord(entry + 2);
    const Id end = OpIAdd(U32[1], byte, ConstU32(bytes));
    Id in_bounds = OpLogicalAnd(U1[1], OpULessThanEqual(U1[1], end, size),
                                      OpUGreaterThanEqual(U1[1], end, byte));
    const Id address = OpIAdd(U64, base, OpUConvert(U64, byte));
    const bool walks = !write && BindlessWalks(handle);
    if (!walks) {
        // A guest address (mode 1) is only read, and only where this shader walks the page
        // table: elsewhere it counts as outside (zero page, sink).
        in_bounds = OpLogicalAnd(U1[1], in_bounds,
                                 OpINotEqual(U1[1], DirectTableWord(entry + 3), u32_one_value));
    }
    // Outside the buffer: reads see the zero page (row 0), writes go to the sink (row 1).
    const Id outside = DirectTableAddress(write ? 4 : 2);
    Id device = OpSelect(U64, in_bounds, address, outside);
    if (walks) {
        // Mode 1: a guest address, through the direct-memory page table. Only an in-bounds
        // guest address is walked; anything else walks 0 and is not used.
        const Id mode = DirectTableWord(entry + 3);
        const Id walk = OpLogicalAnd(U1[1], in_bounds, OpIEqual(U1[1], mode, u32_one_value));
        const Id guest = OpFunctionCall(U64, direct_translate,
                                        OpSelect(U64, walk, address, u64_zero_value));
        device = OpSelect(U64, walk, guest, device);
    }
    // Aligned must cover the type (VUID-StandaloneSpirv-PhysicalStorageBuffer64-06314): a U64 is 8.
    return {OpConvertUToPtr(physical, device), bytes, buffer.coherent};
}

Id EmitContext::BufferLoad(const BufferElement& element, Id type) {
    if (element.align == 0) {
        return OpLoad(type, element.pointer);
    }
    if (element.is_volatile) {
        return OpLoad(type, element.pointer,
                      spv::MemoryAccessMask::Aligned | spv::MemoryAccessMask::Volatile,
                      element.align);
    }
    return OpLoad(type, element.pointer, spv::MemoryAccessMask::Aligned, element.align);
}

void EmitContext::BufferStore(const BufferElement& element, Id value) {
    if (element.align == 0) {
        OpStore(element.pointer, value);
    } else if (element.is_volatile) {
        OpStore(element.pointer, value,
                spv::MemoryAccessMask::Aligned | spv::MemoryAccessMask::Volatile, element.align);
    } else {
        OpStore(element.pointer, value, spv::MemoryAccessMask::Aligned, element.align);
    }
}

std::pair<Id, Id> EmitContext::BindlessBufferVariable(PointerType alias, bool written,
                                                      bool coherent) {
    const u32 flags = (written ? 1u : 0u) | (written && coherent ? 2u : 0u);
    for (const auto& [kind, have, variable, pointer] : heap_buffers) {
        if (kind == u32(alias) && have == flags) {
            return {variable, pointer};
        }
    }
    u32 shift{};
    Id data_type{};
    switch (alias) {
    case PointerType::U8:
        shift = 0, data_type = U8;
        break;
    case PointerType::U16:
        shift = 1, data_type = U16;
        break;
    case PointerType::U32:
        shift = 2, data_type = U32[1];
        break;
    case PointerType::F32:
        shift = 2, data_type = F32[1];
        break;
    case PointerType::U64:
        shift = 3, data_type = U64;
        break;
    default:
        UNREACHABLE_MSG("FEAT-SGT-082: buffer alias {}", u32(alias));
    }
    // As DefineBuffer: a block of one runtime array (decorated once per type).
    const Id record_array_type{TypeRuntimeArray(data_type)};
    const Id struct_type{TypeStruct(record_array_type)};
    if (std::ranges::find(buf_type_ids, record_array_type.value, &Id::value) ==
        buf_type_ids.end()) {
        Decorate(record_array_type, spv::Decoration::ArrayStride, 1 << shift);
        Decorate(struct_type, spv::Decoration::Block);
        MemberName(struct_type, 0, "data");
        MemberDecorate(struct_type, 0, spv::Decoration::Offset, 0U);
        buf_type_ids.push_back(record_array_type);
    }
    constexpr auto storage_class = spv::StorageClass::StorageBuffer;
    const Id variable = AddGlobalVariable(
        TypePointer(storage_class, TypeRuntimeArray(struct_type)), storage_class);
    Decorate(variable, spv::Decoration::Binding, 3U);
    Decorate(variable, spv::Decoration::DescriptorSet, 0U);
    if (!written) {
        Decorate(variable, spv::Decoration::NonWritable);
    } else if (coherent) {
        Decorate(variable, spv::Decoration::Coherent);
    }
    Name(variable, fmt::format("heap_buffers{}", heap_buffers.size()));
    interfaces.push_back(variable);
    const Id pointer = TypePointer(storage_class, data_type);
    heap_buffers.emplace_back(u32(alias), flags, variable, pointer);
    return {variable, pointer};
}

Id EmitContext::BindlessHeapVariable(Id image_type, bool storage) {
    for (const auto& [type, is_storage, variable] : heap_variables) {
        if (type == image_type.value && is_storage == storage) {
            return variable;
        }
    }
    // One runtime array per image type, all on the heap's sampled (0) or storage (1) binding.
    const Id variable = AddGlobalVariable(
        TypePointer(spv::StorageClass::UniformConstant, TypeRuntimeArray(image_type)),
        spv::StorageClass::UniformConstant);
    Decorate(variable, spv::Decoration::Binding, storage ? 1U : 0U);
    Decorate(variable, spv::Decoration::DescriptorSet, 0U);
    Name(variable, fmt::format("heap_{}{}", storage ? "storage" : "sampled", heap_variables.size()));
    interfaces.push_back(variable);
    heap_variables.emplace_back(image_type.value, storage, variable);
    return variable;
}

Id EmitContext::ImagePointer(u32 image, Id lod) {
    const auto& texture = images[image];
    const Id single = TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
    if (!profile.bindless) {
        return Sirit::ValidId(lod) ? OpAccessChain(single, texture.id, lod) : texture.id;
    }
    Id slot{};
    if (Sirit::ValidId(lod)) {
        // Mip fallback: one slot word per level, the level's at word + lod.
        slot = BindlessTableWord(OpIAdd(U32[1], ConstU32(ImageWord(image)), lod));
    } else {
        slot = DirectTableWord(ImageWord(image));
    }
    return OpAccessChain(single, BindlessHeapVariable(texture.image_type, texture.is_storage), slot);
}

Id EmitContext::LoadImage(u32 image) {
    return OpLoad(images[image].image_type, ImagePointer(image));
}

Id EmitContext::LoadSampler(u32 sampler) {
    if (!profile.bindless) {
        return OpLoad(sampler_type, samplers[sampler]);
    }
    const Id slot = DirectTableWord(SamplerWord(sampler));
    return OpLoad(sampler_type,
                  OpAccessChain(sampler_pointer_type, heap_samplers, slot));
}

void EmitContext::DefineFunctions() {
    if (info.uses_pack_10_11_11) {
        f32_to_uf11 = DefineFloat32ToUfloatM5(6, "f32_to_uf11");
        f32_to_uf10 = DefineFloat32ToUfloatM5(5, "f32_to_uf10");
    }
    if (info.uses_unpack_10_11_11) {
        uf11_to_f32 = DefineUfloatM5ToFloat32(6, "uf11_to_f32");
        uf10_to_f32 = DefineUfloatM5ToFloat32(5, "uf10_to_f32");
    }
    if (info.uses_dma) {
        get_bda_pointer = DefineGetBdaPointer();
    }
    // PERF-SGT-477: bindless, only where a read may take it.
    if (info.uses_direct &&
        (!profile.bindless || std::ranges::any_of(info.buffers, [](const auto& buffer) {
             return buffer.IsDirectEligible();
         }))) {
        direct_translate = DefineDirectTranslate();
    }

    if (True(info.readconst_types & Info::ReadConstType::Immediate)) {
        LOG_DEBUG(Render_Recompiler, "Shader {:#x} uses immediate ReadConst", info.pgm_hash);
        read_const = DefineReadConst(false);
    }
    if (True(info.readconst_types & Info::ReadConstType::Dynamic)) {
        LOG_DEBUG(Render_Recompiler, "Shader {:#x} uses dynamic ReadConst", info.pgm_hash);
        read_const_dynamic = DefineReadConst(true);
    }
}

} // namespace Shader::Backend::SPIRV
