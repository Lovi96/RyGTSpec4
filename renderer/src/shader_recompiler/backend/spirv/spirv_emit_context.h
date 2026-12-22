// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>
#include <sirit/sirit.h>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/bindless_rows.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/value.h"
#include "shader_recompiler/profile.h"

namespace Shader::Backend::SPIRV {

using Sirit::Id;

struct VectorIds {
    [[nodiscard]] Id& operator[](u32 index) {
        return ids[index - 1];
    }

    [[nodiscard]] const Id& operator[](u32 index) const {
        return ids[index - 1];
    }

    [[nodiscard]] Id& Get(u32 index) {
        return ids[index - 1];
    }

    [[nodiscard]] const Id& Get(u32 index) const {
        return ids[index - 1];
    }

    std::array<Id, 4> ids;
};

/// AMD-307: locations of the position copies for the vertex order check (Profile::
/// vertex_order_check); parameters use the locations below them.
inline constexpr u32 OrderCheckRefLocation = 30;
inline constexpr u32 OrderCheckVertexLocation = 31;

class EmitContext final : public Sirit::Module {
public:
    explicit EmitContext(const Profile& profile, const RuntimeInfo& runtime_info, Info& info,
                         Bindings& binding);
    ~EmitContext();

    Id Def(const IR::Value& value);

    void DefineBufferProperties();
    void DefineAmdPerVertexAttribs();
    /// AMD-307: the per-vertex index of each barycentric vertex, when the order is checked.
    std::optional<std::array<Id, 3>> FindVertexOrder();
    void DefineWorkgroupIndex();

    [[nodiscard]] Id DefineInput(Id type, std::optional<u32> location = std::nullopt,
                                 std::optional<spv::BuiltIn> builtin = std::nullopt) {
        const Id input_id{DefineVariable(type, builtin, spv::StorageClass::Input)};
        if (location) {
            Decorate(input_id, spv::Decoration::Location, *location);
        }
        return input_id;
    }

    [[nodiscard]] Id DefineOutput(Id type, std::optional<u32> location = std::nullopt,
                                  std::optional<spv::BuiltIn> builtin = std::nullopt) {
        const Id output_id{DefineVariable(type, builtin, spv::StorageClass::Output)};
        if (location) {
            Decorate(output_id, spv::Decoration::Location, *location);
        }
        return output_id;
    }

    [[nodiscard]] Id DefineUniformConst(Id type, u32 set, u32 binding, bool readonly = false) {
        const Id uniform_id{DefineVar(type, spv::StorageClass::UniformConstant)};
        Decorate(uniform_id, spv::Decoration::DescriptorSet, set);
        Decorate(uniform_id, spv::Decoration::Binding, binding);
        if (readonly) {
            Decorate(uniform_id, spv::Decoration::NonWritable);
        }
        return uniform_id;
    }

    template <bool global = true>
    [[nodiscard]] Id DefineVar(Id type, spv::StorageClass storage_class,
                               std::optional<Id> initializer = std::nullopt) {
        const Id pointer_type_id{TypePointer(storage_class, type)};
        return global ? AddGlobalVariable(pointer_type_id, storage_class, initializer)
                      : AddLocalVariable(pointer_type_id, storage_class, initializer);
    }

    [[nodiscard]] Id DefineVariable(Id type, std::optional<spv::BuiltIn> builtin,
                                    spv::StorageClass storage_class,
                                    std::optional<Id> initializer = std::nullopt) {
        const Id id{DefineVar(type, storage_class, initializer)};
        if (builtin) {
            Decorate(id, spv::Decoration::BuiltIn, *builtin);
        }
        interfaces.push_back(id);
        return id;
    }

    [[nodiscard]] Id ConstU32(u32 value) {
        return Constant(U32[1], value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstU32(Args&&... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(U32[1], values)...};
        const Id type = size <= 4 ? U32[size] : TypeArray(U32[1], ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    [[nodiscard]] Id ConstS32(s32 value) {
        return Constant(S32[1], value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstS32(Args&&... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(S32[1], values)...};
        const Id type = size <= 4 ? S32[size] : TypeArray(S32[1], ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    [[nodiscard]] Id ConstF32(f32 value) {
        return Constant(F32[1], value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstF32(Args... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(F32[1], values)...};
        const Id type = size <= 4 ? F32[size] : TypeArray(F32[1], ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    inline Id AddLabel() {
        last_label = Module::AddLabel();
        return last_label;
    }

    inline Id AddLabel(Id label) {
        last_label = Module::AddLabel(label);
        return last_label;
    }

    Id EmitDwordMemoryRead(Id address, auto&& fallback) {
        const Id available_label = OpLabel();
        const Id fallback_label = OpLabel();
        const Id merge_label = OpLabel();

        const Id addr = OpFunctionCall(U64, get_bda_pointer, address);
        const Id is_available = OpINotEqual(U1[1], addr, u64_zero_value);
        OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(is_available, available_label, fallback_label);

        // Available
        AddLabel(available_label);
        const Id addr_ptr = OpConvertUToPtr(physical_pointer_type_u32, addr);
        const Id result = OpLoad(U32[1], addr_ptr, spv::MemoryAccessMask::Aligned, 4u);
        OpBranch(merge_label);

        // Fallback
        AddLabel(fallback_label);
        const Id fallback_result = fallback();
        OpBranch(merge_label);

        // Merge
        AddLabel(merge_label);
        const Id final_result =
            OpPhi(U32[1], fallback_result, fallback_label, result, available_label);
        return final_result;
    }

    Id EmitSharedMemoryAccess(const Id result_type, const Id shared_mem, const Id index) {
        if (std::popcount(static_cast<u32>(info.shared_types)) > 1) {
            return OpAccessChain(result_type, shared_mem, u32_zero_value, index);
        }
        // Workgroup layout struct omitted.
        return OpAccessChain(result_type, shared_mem, index);
    }

    Id EmitFlatbufferLoad(Id flatbuf_offset) {
        ASSERT(buffers[flatbuf_index].buffer_type == BufferType::Flatbuf);
        return BufferLoad(BufferPointer(u32(flatbuf_index), PointerType::U32, flatbuf_offset, false),
                          U32[1]);
    }

    /// Dword dword of the flattened user data, an offset known here.
    Id EmitFlatbufferLoadAt(u32 dword) {
        if (Sirit::ValidId(flat_constants) && dword < info.srt_info.flattened_bufsize_dw) {
            // PERF-SGT-478: by address, unchecked: the binder uploads all flattened_bufsize_dw.
            return OpLoad(U32[1],
                          OpAccessChain(physical_pointer_type_u32, flat_constants, u32_zero_value,
                                        ConstU32(dword)),
                          spv::MemoryAccessMask::Aligned, 4u);
        }
        return EmitFlatbufferLoad(ConstU32(dword));
    }

    Info& info;
    const RuntimeInfo& runtime_info;
    const Profile& profile;
    HwStage hw_stage;
    SwStage sw_stage{};

    Id last_label{};

    Id void_id{};
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U64{};
    VectorIds F16{};
    VectorIds F32{};
    VectorIds F64{};
    VectorIds S32{};
    VectorIds U32{};
    VectorIds U1{};

    Id full_result_i32x2;
    Id full_result_u32x2;
    Id frexp_result_f32;
    Id frexp_result_f64;

    Id pi_x2;

    Id true_value{};
    Id false_value{};
    Id u8_one_value{};
    Id u8_zero_value{};
    Id u16_zero_value{};
    Id u32_one_value{};
    Id u32_zero_value{};
    Id f32_zero_value{};
    Id u64_one_value{};
    Id u64_zero_value{};

    Id shared_u16{};
    Id shared_u32{};
    Id shared_u64{};

    Id input_u32{};
    Id input_f32{};
    Id input_s32{};
    Id output_u32{};
    Id output_f32{};
    Id output_s32{};

    Id gl_in{};

    boost::container::small_vector<Id, 16> interfaces;

    Id output_position{};
    Id output_point_size{};
    Id output_layer{};
    Id output_viewport_index{};
    Id primitive_id{};
    Id vertex_index{};
    Id instance_id{};
    Id push_data_block{};
    Id base_vertex{};
    Id base_instance{};
    Id frag_coord{};
    Id front_facing{};
    Id frag_depth{};
    Id stencil_ref{};
    Id sample_mask{};
    Id quad_sample_mask{};
    Id sample_table_offset{}; ///< NEO-GTS-511: this sample's offset from the pixel centre
    Id lds_scratch_base{}; ///< FIX-227: u64 scratch address of the hull shader's LDS inputs
    Id lds_vertex_base{};  ///< FIX-227: the scratch vertex a read of input slot 0 reads
    Id lds_enabled{};      ///< FIX-227: bool, the draw runs with a scratch buffer
    u32 trace_site{};      ///< DIAG-SGT-144: emission order of traced float ops
    Id sample_mask_in{};
    Id helper_invocation{};
    Id sample_index{};
    Id clip_distances{};
    Id cull_distances{};

    Id patch_vertices{};
    Id output_tess_level_outer{};
    Id output_tess_level_inner{};
    Id tess_coord;
    std::array<Id, 30> patches{};

    Id workgroup_id{};
    Id num_workgroups_id{};
    Id workgroup_index_id{};
    Id local_invocation_id{};
    Id local_invocation_index{};
    Id invocation_id{};
    Id subgroup_local_invocation_id{};
    Id subgroup_lt_mask{};
    Id image_u32{};
    Id image_f32{};

    Id shared_memory_u16{};
    Id shared_memory_u32{};
    Id shared_memory_u64{};

    Id shared_memory_u16_type{};
    Id shared_memory_u32_type{};
    Id shared_memory_u64_type{};

    Id bary_coord{};
    Id bary_coord_smooth{};
    Id bary_coord_smooth_centroid{};
    Id bary_coord_smooth_sample{};
    Id bary_coord_pull_model{};
    Id bary_coord_nopersp{};
    Id bary_coord_nopersp_sample{};
    // AMD-307: the position copies for the per-triangle vertex order check.
    u32 LastParamOutputLocation() const; ///< AMD-307
    Id order_ref_out{};
    Id order_vertex_out{};
    Id order_ref_in{};
    Id order_vertex_in{};

    struct TextureDefinition {
        const VectorIds* data_types;
        Id id;
        Id sampled_type;
        Id image_type;
        AmdGpu::ImageType view_type;
        bool is_integer = false;
        bool is_storage = false;
        bool native_cube = false;
        MipStorageFallbackMode mip_fallback_mode{};
        u32 table_word = 0; ///< FEAT-SGT-082: its first slot word (one a binding)
    };

    enum class PointerType : u32 {
        U8,
        U16,
        U32,
        F32,
        U64,
        F64,
        NumAlias,
    };

    enum class PointerSize : u32 {
        B8,
        B16,
        B32,
        B64,
        NumClass,
    };

    struct BufferSpv {
        Id id;
        Id pointer_type;
    };

    struct BufferDefinition {
        u32 binding;
        BufferType buffer_type;
        bool coherent = false; ///< FEAT-SGT-082: bindless accesses are volatile
        std::array<Id, u32(PointerSize::NumClass)> offsets;
        std::array<BufferSpv, u32(PointerType::NumAlias)> aliases;

        template <class Self>
        auto& Alias(this Self& self, PointerType alias) {
            return self.aliases[u32(alias)];
        }

        template <class Self>
        auto& Offset(this Self& self, PointerSize size) {
            return self.offsets[u32(size)];
        }
    };

    Bindings& binding;
    boost::container::small_vector<Id, 16> buf_type_ids;
    boost::container::small_vector<BufferDefinition, 16> buffers;
    boost::container::small_vector<TextureDefinition, 8> images;
    boost::container::small_vector<Id, 4> samplers;
    std::unordered_map<u32, Id> first_to_last_label_map;

    size_t flatbuf_index{};
    size_t bda_pagetable_index{};
    size_t fault_buffer_index{};
    Id physical_pointer_type_u32;
    Id physical_pointer_type_f32;
    Id physical_pointer_type_u64;
    Id physical_pointer_type_u8;
    Id physical_pointer_type_u16;
    size_t direct_table_index{}; // D2
    /// FEAT-SGT-082 (Profile::bindless): an element of a buffer. In bindless mode a physical
    /// pointer from the stage's table (row TableEntry(handle): base, size, mode), out-of-bounds
    /// reads pointing at the zero page and writes at the sink; else an access chain into the SSBO.
    struct BufferElement {
        Id pointer;
        u32 align; ///< 0: an SSBO access chain
        bool is_volatile;
    };
    /// The first table word of a buffer's row (bindless: after row 0 and row 1).
    u32 TableEntry(u32 handle) const {
        return (profile.bindless ? 8u : 4u) + handle * 4u;
    }
    /// Bindless: the table word holding image binding i's heap slot, and sampler j's.
    /// (One word per binding of each image, so a mip fallback image has one per level.)
    u32 ImageWord(u32 image) const {
        return 8u + u32(info.buffers.size()) * 4u + images[image].table_word;
    }
    u32 SamplerWord(u32 sampler) const {
        return 8u + u32(info.buffers.size()) * 4u + image_words + sampler;
    }
    u32 image_words = 0;
    BufferElement BufferPointer(u32 handle, PointerType alias, Id index, bool write);
    Id BufferLoad(const BufferElement& element, Id type);
    /// Reads element index of a guest buffer: BufferPointer and BufferLoad, or (PERF-SGT-476) a
    /// branch where the row may hold a guest address. Starts new blocks then (last_label).
    Id BufferRead(u32 handle, PointerType alias, Id index, Id type);
    /// Bindless: whether a read of this buffer may have to walk the direct-memory page table.
    bool BindlessWalks(u32 handle) const;
    /// log2 of an alias's size in bytes, and its physical pointer type.
    std::pair<u32, Id> PhysicalElement(PointerType alias);
    void BufferStore(const BufferElement& element, Id value);
    /// A pointer to image binding image (mip fallback: + lod), loaded or for a texel pointer.
    Id ImagePointer(u32 image, Id lod = {});
    Id LoadImage(u32 image);
    Id LoadSampler(u32 sampler);
    /// The stage's table: {window slot, byte offset in the window} from the push constants.
    std::pair<Id, Id> BindlessTablePlace();
    /// Table word word (a u32 value, constant or not), read from the heap's window.
    Id BindlessTableWord(Id word);
    Id heap_tables{};
    Id BindlessHeapVariable(Id image_type, bool storage);
    /// The heap's storage-buffer array (binding 3) seen as alias's element type; NonWritable
    /// unless written, Coherent if written and coherent. Second: the element pointer type.
    std::pair<Id, Id> BindlessBufferVariable(PointerType alias, bool written, bool coherent);
    std::vector<std::tuple<u32, u32, Id, Id>> heap_buffers; ///< (alias, flags, variable, pointer)
    /// A buffer whose row holds an address (BindlessAddressRow) goes through the pointer path;
    /// any other through the heap's buffer descriptors (row {slot, start, size, 3}).
    bool BindlessBufferIsDescriptor(u32 handle) const {
        return !(handle < info.buffers.size() && BindlessAddressRow(info, info.buffers[handle]));
    }
    std::vector<std::tuple<u32, bool, Id>> heap_variables; ///< (image type, storage, variable)
    Id heap_samplers{};
    Id bindless_table_slot{}; ///< main's, once DefineBufferProperties ran
    Id bindless_table_base{}; ///< the table's first uvec4 in the window
    std::vector<Id> direct_table_words; ///< entry-point IDs; helpers are emitted before these
    Id direct_translate{};
    Id flat_constants{}; ///< PERF-SGT-478: main's pointer to the flattened user data, once there
    bool IsDirectBuffer(u32 handle) const;
    Id EmitDirectLoad(u32 handle, Id byte_offset, u32 bytes, Id result_type,
                      Id physical_pointer_type, const std::function<Id()>& fallback);
    /// PERF-GTS-473: one read of a direct-eligible buffer (a byte, short, dword or qword).
    struct DirectPart {
        Id byte_offset;
        u32 bytes;
        Id result_type;
        Id physical_pointer_type;
        std::function<Id()> fallback; ///< the SSBO read; captures by value
    };
    /// PERF-GTS-473: reads of one buffer behind a single direct/SSBO branch (one per read
    /// before). Each read keeps its own bounds check and translation.
    std::vector<Id> EmitDirectLoads(u32 handle, const std::vector<DirectPart>& parts);
    /// PERF-GTS-473: whether reads of this buffer may share one branch. Compute reads of a
    /// scalar-pointer buffer pick the path per read (SSBO prefix), so they keep their own.
    bool CanGroupDirectLoads(u32 handle) const;
    Id DirectTableWord(u32 index);
    Id DirectTableAddress(u32 index);
    void DefineFlatConstants(u32 entry);
    Id DefineDirectTranslate();

    Id sampler_type{};
    Id sampler_pointer_type{};

    struct SpirvAttribute {
        union {
            Id id;
            std::array<Id, 3> id_array;
        };
        Id pointer_type;
        Id component_type;
        u32 num_components;
        bool is_integer{};
        bool is_loaded{};
        bool is_array{};
    };
    Id input_attr_array;
    Id output_attr_array;
    std::array<SpirvAttribute, IR::NumParams> input_params{};
    std::array<SpirvAttribute, IR::NumParams> output_params{};
    std::array<SpirvAttribute, IR::NumRenderTargets> frag_outputs{};

    Id uf11_to_f32{};
    Id f32_to_uf11{};
    Id uf10_to_f32{};
    Id f32_to_uf10{};

    Id get_bda_pointer{};

    Id read_const{};
    Id read_const_dynamic{};

private:
    void DefineArithmeticTypes();
    void DefineInterfaces();
    void DefineInputs();
    void DefineVertexBlock();
    void DefineOutputs();
    void DefinePushDataBlock();
    void DefineBuffers();
    void DefineImagesAndSamplers();
    void DefineSharedMemory();
    void DefineFunctions();

    SpirvAttribute GetAttributeInfo(AmdGpu::NumberFormat fmt, Id id, u32 num_components,
                                    bool output, bool loaded = false, bool array = false);

    BufferSpv DefineBuffer(bool is_written, bool is_coherent, u32 elem_shift,
                           BufferType buffer_type, Id data_type);

    Id DefineFloat32ToUfloatM5(u32 mantissa_bits, std::string_view name);
    Id DefineUfloatM5ToFloat32(u32 mantissa_bits, std::string_view name);

    Id DefineGetBdaPointer();

    Id DefineReadConst(bool dynamic);

    Id GetBufferSize(u32 sharp_idx);
};

/// PERF-GTS-473: a buffer read of a direct-eligible buffer, split into the reads EmitDirectLoads
/// makes and the step that builds the instruction's value from their results.
struct DirectLoadDesc {
    u32 handle{};
    std::vector<EmitContext::DirectPart> parts;
    std::function<Id(std::span<const Id>)> combine;
};

/// PERF-GTS-473: the handle of a buffer read that EmitDirectLoads can share with the reads around
/// it, or nullopt (not a read, not direct, or a compute scalar-pointer buffer).
std::optional<u32> GroupableDirectLoad(const EmitContext& ctx, const IR::Inst& inst);
/// PERF-GTS-473: emits the address math of a read GroupableDirectLoad accepted, before the branch.
DirectLoadDesc DescribeDirectLoad(EmitContext& ctx, IR::Inst* inst);

} // namespace Shader::Backend::SPIRV
