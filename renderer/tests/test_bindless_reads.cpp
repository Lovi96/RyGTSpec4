// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-476: bindless reads of a buffer that may hold a guest address walk the direct-memory
// page table behind a branch, also inside branches and loops. The modules' structure is checked
// here; SHADGT_TEST_SPV_DIR=<folder> writes them out for spirv-val.
// PERF-SGT-477, 478, 479: hull shaders without the walk, constants read by address, and the PS4's
// multiply-adds joined. The switches of 477 and 479 are read once, so their tests run where the
// environment has them on (tests/CMakeLists.txt) and are skipped elsewhere.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp11>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/bindless_rows.h"
#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"

// PERF-GTS-533: a GPU that lacks one thing the heap needs keeps descriptor sets.
TEST(BindlessHeap, RefusesAGpuThatLacksOneThing) {
    using Vulkan::BindlessHeap;
    constexpr u32 Whole = BindlessHeap::SampledSlots + BindlessHeap::StorageSlots +
                          BindlessHeap::SamplerSlots + BindlessHeap::BufferSlots +
                          BindlessHeap::WindowSlots;
    vk::PhysicalDeviceFeatures features{};
    features.shaderInt64 = features.shaderUniformBufferArrayDynamicIndexing =
        features.shaderSampledImageArrayDynamicIndexing =
            features.shaderStorageBufferArrayDynamicIndexing =
                features.shaderStorageImageArrayDynamicIndexing = true;
    vk::PhysicalDeviceVulkan12Features vk12{};
    vk12.bufferDeviceAddress = vk12.runtimeDescriptorArray = vk12.descriptorBindingPartiallyBound =
        vk12.descriptorBindingUpdateUnusedWhilePending =
            vk12.descriptorBindingUniformBufferUpdateAfterBind =
                vk12.descriptorBindingSampledImageUpdateAfterBind =
                    vk12.descriptorBindingStorageImageUpdateAfterBind =
                        vk12.descriptorBindingStorageBufferUpdateAfterBind = true;
    vk::PhysicalDeviceLimits limits{};
    limits.maxUniformBufferRange = u32(BindlessHeap::WindowBytes);
    vk::PhysicalDeviceVulkan12Properties most{};
    most.maxPerStageDescriptorUpdateAfterBindSampledImages =
        most.maxDescriptorSetUpdateAfterBindSampledImages = BindlessHeap::SampledSlots;
    most.maxPerStageDescriptorUpdateAfterBindStorageImages =
        most.maxDescriptorSetUpdateAfterBindStorageImages = BindlessHeap::StorageSlots;
    most.maxPerStageDescriptorUpdateAfterBindSamplers =
        most.maxDescriptorSetUpdateAfterBindSamplers = BindlessHeap::SamplerSlots;
    most.maxPerStageDescriptorUpdateAfterBindStorageBuffers =
        most.maxDescriptorSetUpdateAfterBindStorageBuffers = BindlessHeap::BufferSlots;
    most.maxPerStageDescriptorUpdateAfterBindUniformBuffers =
        most.maxDescriptorSetUpdateAfterBindUniformBuffers = BindlessHeap::WindowSlots;
    most.maxPerStageUpdateAfterBindResources = Whole - BindlessHeap::SamplerSlots;
    most.maxUpdateAfterBindDescriptorsInAllPools = Whole;
    const auto lacks = [&] { return BindlessHeap::Lacks(features, vk12, limits, most); };
    EXPECT_EQ(lacks(), nullptr);
    const auto without = [&](auto& value) {
        const auto was = value;
        value = std::remove_reference_t<decltype(value)>(was - 1);
        EXPECT_NE(lacks(), nullptr);
        value = was;
        EXPECT_EQ(lacks(), nullptr);
    };
    without(features.shaderInt64);
    without(features.shaderUniformBufferArrayDynamicIndexing);
    without(features.shaderSampledImageArrayDynamicIndexing);
    without(features.shaderStorageBufferArrayDynamicIndexing);
    without(features.shaderStorageImageArrayDynamicIndexing);
    without(vk12.bufferDeviceAddress);
    without(vk12.runtimeDescriptorArray);
    without(vk12.descriptorBindingPartiallyBound);
    without(vk12.descriptorBindingUpdateUnusedWhilePending);
    without(vk12.descriptorBindingUniformBufferUpdateAfterBind);
    without(vk12.descriptorBindingSampledImageUpdateAfterBind);
    without(vk12.descriptorBindingStorageImageUpdateAfterBind);
    without(vk12.descriptorBindingStorageBufferUpdateAfterBind);
    without(limits.maxUniformBufferRange);
    without(most.maxPerStageDescriptorUpdateAfterBindSampledImages);
    without(most.maxDescriptorSetUpdateAfterBindSampledImages);
    without(most.maxPerStageDescriptorUpdateAfterBindStorageImages);
    without(most.maxDescriptorSetUpdateAfterBindStorageImages);
    without(most.maxPerStageDescriptorUpdateAfterBindSamplers);
    without(most.maxDescriptorSetUpdateAfterBindSamplers);
    without(most.maxPerStageDescriptorUpdateAfterBindStorageBuffers);
    without(most.maxDescriptorSetUpdateAfterBindStorageBuffers);
    without(most.maxPerStageDescriptorUpdateAfterBindUniformBuffers);
    without(most.maxDescriptorSetUpdateAfterBindUniformBuffers);
    without(most.maxPerStageUpdateAfterBindResources);
    without(most.maxUpdateAfterBindDescriptorsInAllPools);
}

namespace {
using namespace Shader;
using Node = IR::AbstractSyntaxNode;

struct Counts {
    u32 walks = 0;          // calls of direct_translate
    u32 walks_branched = 0; // of them, those in a conditional branch's first block
    u32 reads_joined = 0;   // of them, those with both arms and their phi in place
    u32 raw_loads = 0;      // loads through a raw address, outside direct_translate
    u32 constants = 0;      // of them, those of the constants' array
    u32 translators = 0;    // functions that walk
    u32 heap_chains = 0;    // pointers into the heap's buffers
};

Counts Count(const std::vector<u32>& code) {
    std::map<u32, std::string> names;
    std::set<u32> taken;
    std::vector<std::pair<u32, u32>> calls; // (block, function)
    Counts counts;
    struct Branch {
        u32 cond, other, merge;
    };
    std::map<u32, Branch> branches;               // by the first block
    std::map<u32, u32> jumps, raw_blocks;         // block -> its target; raw load -> its block
    std::map<u32, std::vector<u32>> phis;         // block -> its first phi's (value, parent) pairs
    std::map<u32, std::pair<u32, u32>> equals;    // comparison -> operands
    std::set<u32> ones, constant_chains;
    u32 block = 0, function = 0, merge = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16;
        if (words == 0 || at + words > code.size()) {
            ADD_FAILURE() << "broken module";
            return counts;
        }
        switch (spv::Op(code[at] & 0xffff)) {
        case spv::Op::OpName:
            names[code[at + 1]] = reinterpret_cast<const char*>(&code[at + 2]);
            break;
        case spv::Op::OpFunction:
            function = code[at + 2];
            counts.translators += names[function] == "direct_translate";
            break;
        case spv::Op::OpAccessChain:
            if (names[code[at + 3]] == "flat_constants") constant_chains.insert(code[at + 2]);
            counts.heap_chains += names[code[at + 3]].starts_with("heap_buffers");
            break;
        case spv::Op::OpLabel:
            block = code[at + 1];
            break;
        case spv::Op::OpSelectionMerge:
            merge = code[at + 1];
            break;
        case spv::Op::OpBranchConditional:
            taken.insert(code[at + 2]);
            branches[code[at + 2]] = {code[at + 1], code[at + 3], merge};
            break;
        case spv::Op::OpBranch:
            jumps[block] = code[at + 1];
            break;
        case spv::Op::OpPhi:
            if (!phis.contains(block)) {
                phis[block].assign(code.begin() + at + 3, code.begin() + at + words);
            }
            break;
        case spv::Op::OpIEqual:
            equals[code[at + 2]] = {code[at + 3], code[at + 4]};
            break;
        case spv::Op::OpConstant:
            if (words == 4 && code[at + 3] == 1) {
                ones.insert(code[at + 2]);
            }
            break;
        case spv::Op::OpFunctionCall:
            calls.emplace_back(block, code[at + 3]);
            break;
        case spv::Op::OpLoad:
            if (words > 4 && names[function] != "direct_translate") {
                ++counts.raw_loads;
                counts.constants += constant_chains.contains(code[at + 3]);
                raw_blocks[code[at + 2]] = block;
            }
            break;
        default:
            break;
        }
        at += words;
    }
    // A whole read: the walk's block is taken when a word equals 1 (the row's mode for a guest
    // address), both arms jump to the merge block, and its phi takes the value loaded in each arm
    // from that arm.
    const auto joined = [&](u32 in) {
        const auto it = branches.find(in);
        if (it == branches.end()) {
            return false;
        }
        const auto [cond, other, to] = it->second;
        const auto equal = equals.find(cond);
        const auto phi = phis.find(to);
        return equal != equals.end() && ones.contains(equal->second.second) && jumps[in] == to &&
               jumps[other] == to && phi != phis.end() && phi->second.size() == 4 &&
               phi->second[1] == in && phi->second[3] == other &&
               raw_blocks.contains(phi->second[0]) && raw_blocks[phi->second[0]] == in &&
               raw_blocks.contains(phi->second[2]) && raw_blocks[phi->second[2]] == other;
    };
    for (const auto& [in, callee] : calls) {
        if (names[callee] == "direct_translate") {
            ++counts.walks;
            counts.walks_branched += taken.contains(in);
            counts.reads_joined += joined(in);
        }
    }
    return counts;
}

/// Reads in straight code, in an if, in a loop's body and after it: `lanes` elements in all.
/// guest: from a buffer only read (it may hold a guest address), else from the written one.
/// constants: with reads of the flattened user data, four inside it and one past its end.
std::vector<u32> Emit(HwStage hw, SwStage sw, bool bindless, bool guest, u32& lanes,
                      bool constants = false) {
    Info info{};
    info.hw_stage = hw;
    info.sw_stage = sw;
    info.srt_info.flattened_bufsize_dw = 64;
    info.flattened_ud_buf.resize(64);
    const auto types = IR::Type::U8 | IR::Type::U16 | IR::Type::U32 | IR::Type::F32 | IR::Type::U64;
    info.buffers.push_back({.used_types = types, .buffer_type = BufferType::Guest});
    info.buffers.push_back(
        {.used_types = types, .buffer_type = BufferType::Guest, .is_written = true});
    IR::Program program{info};
    Pools pools{};
    const auto make = [&] {
        auto* const block = pools.block_pool.Create(pools.inst_pool);
        program.blocks.push_back(block);
        return block;
    };
    auto *const entry = make(), *const then = make(), *const join = make(), *const header = make(),
              *const body = make(), *const next = make(), *const exit = make();
    entry->AddBranch(then);
    entry->AddBranch(join);
    then->AddBranch(join);
    join->AddBranch(header);
    header->AddBranch(body);
    body->AddBranch(next);
    next->AddBranch(header);
    next->AddBranch(exit);

    const auto handle = [&](IR::IREmitter& ir) { return ir.Imm32(guest ? 0u : 1u); };
    const IR::BufferInstInfo flags{};
    lanes = 0;
    const auto wide = [&](IR::IREmitter& ir, const IR::U32& at, int n) {
        const IR::Value value = ir.LoadBufferU32(n, handle(ir), at, flags);
        lanes += n;
        IR::U32 sum = n == 1 ? IR::U32{value} : IR::U32{ir.CompositeExtract(value, 0)};
        for (int i = 1; i < n; ++i) {
            sum = IR::U32{ir.IAdd(sum, IR::U32{ir.CompositeExtract(value, i)})};
        }
        return sum;
    };
    const auto phi = [](IR::Block* block, IR::Type type) -> IR::Inst& {
        IR::Inst& inst = *block->PrependNewInst(block->begin(), IR::Opcode::Phi);
        inst.SetFlags(type);
        return inst;
    };

    IR::IREmitter a{*entry};
    a.Prologue();
    const IR::U32 place = hw == HwStage::Compute
                              ? a.GetAttributeU32(IR::Attribute::WorkgroupId, 0)
                          : hw == HwStage::Hull
                              ? a.GetAttributeU32(IR::Attribute::InvocationId)
                              : a.BitCast<IR::U32>(a.GetAttribute(IR::Attribute::FragCoord, 0));
    const auto constant = [&](IR::IREmitter& ir, const IR::U32& sum, u32 dword) {
        if (!constants) return sum;
        const IR::Value base = ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u));
        const IR::U32 read = ir.ReadConst(base, ir.Imm32(0u));
        read.Inst()->SetFlags<u32>(dword);
        return IR::U32{ir.IAdd(sum, read)};
    };
    const IR::U32 first = a.ReadConstBuffer(handle(a), a.Imm32(229u), flags);
    IR::U32 first_sum{a.IAdd(first, wide(a, place, 4))};
    if (constants) first_sum = IR::U32{a.IAdd(first_sum, a.GetUserData(IR::ScalarReg::S3))};
    ++lanes;
    const IR::U1 cond = a.ILessThan(first, place, false);

    IR::IREmitter b{*then};
    const IR::U32 narrow{b.UConvert(32, b.LoadBufferU8(handle(b), first, flags))};
    const IR::U32 half{b.UConvert(32, b.LoadBufferU16(handle(b), first, flags))};
    const IR::Value pair = b.UnpackUint2x32(b.LoadBufferU64(handle(b), first, flags));
    lanes += 3;
    IR::U32 then_sum{b.IAdd(narrow, half)};
    then_sum = IR::U32{b.IAdd(then_sum, IR::U32{b.CompositeExtract(pair, 1)})};
    then_sum = IR::U32{b.IAdd(then_sum, wide(b, constant(b, then_sum, 17), 2))};

    // The phis' blocks end with a read: their parents are the reads' last blocks.
    IR::Inst& joined = phi(join, IR::Type::U32);
    joined.AddPhiOperand(entry, first_sum);
    joined.AddPhiOperand(then, then_sum);

    IR::Inst& step = phi(header, IR::Type::U32);
    IR::Inst& sum = phi(header, IR::Type::U32);
    IR::IREmitter c{*body};
    const IR::U32 body_sum{c.IAdd(constant(c, IR::U32{&sum}, 63), wide(c, IR::U32{&step}, 3))};
    IR::IREmitter d{*next};
    // (at least 1 more a round: the module also ends when it is run)
    const IR::U32 more{d.BitwiseAnd(wide(d, body_sum, 1), d.Imm32(3u))};
    const IR::U32 next_step{d.IAdd(IR::U32{d.IAdd(IR::U32{&step}, d.Imm32(1u))}, more)};
    const IR::U1 again = d.ILessThan(next_step, d.Imm32(16u), false);
    step.AddPhiOperand(join, d.Imm32(0u));
    step.AddPhiOperand(next, next_step);
    sum.AddPhiOperand(join, IR::U32{&joined});
    sum.AddPhiOperand(next, body_sum);

    IR::IREmitter e{*exit};
    const IR::U32 result{
        e.IAdd(constant(e, constant(e, body_sum, 40), 64), wide(e, body_sum, 1))};
    if (hw != HwStage::Fragment) {
        e.StoreBufferU32(1, e.Imm32(1u), place, result, flags);
    } else {
        e.SetAttribute(IR::Attribute::RenderTarget0, e.BitCast<IR::F32>(result));
    }
    e.Epilogue();

    const auto node = [&](Node::Type type) -> Node& {
        program.syntax_list.emplace_back();
        program.syntax_list.back().type = type;
        return program.syntax_list.back();
    };
    const auto block = [&](IR::Block* what) { node(Node::Type::Block).data.block = what; };
    block(entry);
    node(Node::Type::If).data.if_node = {cond, then, join, false};
    block(then);
    node(Node::Type::EndIf).data.end_if = {join};
    block(join);
    block(header);
    node(Node::Type::Loop).data.loop = {body, next, exit};
    block(body);
    block(next);
    node(Node::Type::Repeat).data.repeat = {again, header, exit};
    block(exit);
    node(Node::Type::Return);
    program.post_order_blocks = IR::PostOrder(entry);

    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.subgroup_size = 32;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.direct_buffers = true;
    profile.bindless = bindless;
    RuntimeInfo runtime{};
    runtime.Initialize(hw, sw);
    if (hw == HwStage::Compute) {
        runtime.hw.cs.workgroup_size = {8, 8, 1};
    } else if (hw == HwStage::Hull) {
        runtime.sw.tcs.num_input_control_points = 1;
        runtime.sw.tcs.num_threads = 1;
        runtime.sw.tcs.ls_stride = 16;
        runtime.sw.tcs.hs_output_cp_stride = 16;
    } else {
        runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    }
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    return Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Save(const std::vector<u32>& code, const char* name) {
    if (const char* dir = std::getenv("SHADGT_TEST_SPV_DIR")) { // for spirv-val
        std::ofstream file{std::filesystem::path(dir) / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        ASSERT_TRUE(file);
    }
}

TEST(BindlessReads, WalkOnlyBehindABranch) {
    u32 lanes = 0;
    const auto compute = Emit(HwStage::Compute, SwStage::Compute, true, true, lanes);
    Save(compute, "bindless_guest_compute.spv");
    auto counts = Count(compute);
    EXPECT_EQ(counts.walks, lanes);
    EXPECT_EQ(counts.walks_branched, lanes);
    EXPECT_EQ(counts.reads_joined, lanes);
    EXPECT_EQ(counts.raw_loads, 2 * lanes); // an arm each

    const auto fragment = Emit(HwStage::Fragment, SwStage::Fragment, true, true, lanes);
    Save(fragment, "bindless_guest_fragment.spv");
    counts = Count(fragment);
    EXPECT_EQ(counts.walks, lanes);
    EXPECT_EQ(counts.reads_joined, lanes);
    EXPECT_EQ(counts.raw_loads, 2 * lanes);
}

TEST(BindlessReads, HeapReadsHaveNoWalk) {
    u32 lanes = 0;
    const auto code = Emit(HwStage::Compute, SwStage::Compute, true, false, lanes);
    Save(code, "bindless_heap_compute.spv");
    const auto counts = Count(code);
    EXPECT_EQ(counts.walks, 0u);
    EXPECT_EQ(counts.raw_loads, 0u);
}

// Without bindless a read keeps its own branch (EmitDirectLoad) and its buffer fallback.
TEST(BindlessReads, SetsKeepTheirBranch) {
    u32 lanes = 0;
    const auto code = Emit(HwStage::Compute, SwStage::Compute, false, true, lanes);
    Save(code, "sets_guest_compute.spv");
    const auto counts = Count(code);
    EXPECT_EQ(counts.walks, lanes);
    EXPECT_EQ(counts.walks_branched, lanes);
    EXPECT_EQ(counts.raw_loads, lanes);
}

// PERF-SGT-477: a hull reads by address alone, and what a binder writes agrees with it.
TEST(BindlessReads, HullsReadByAddressAlone) {
    if (!DirectLearning::TessInPlace()) {
        GTEST_SKIP() << "needs SHADGT_BINDLESS=1";
    }
    u32 lanes = 0;
    const auto code = Emit(HwStage::Hull, SwStage::TessellationControl, true, true, lanes);
    Save(code, "bindless_guest_hull.spv");
    const auto counts = Count(code);
    EXPECT_EQ(counts.walks, 0u);
    EXPECT_EQ(counts.translators, 0u);
    EXPECT_EQ(counts.raw_loads, lanes);
    EXPECT_EQ(counts.heap_chains, 1u); // the store

    Info info{};
    info.uses_direct = true;
    BufferResource desc{.used_types = IR::Type::U32 | BufferResource::NoDirectFlag,
                        .buffer_type = BufferType::Guest};
    const std::array<u32, 4> address{12, 0, 0, 2}, slot{12, 0, 0, 3};
    info.sw_stage = SwStage::TessellationControl;
    EXPECT_EQ(BindlessBoundRow(info, desc, 12), address);
    info.sw_stage = SwStage::TessellationEval;
    EXPECT_EQ(BindlessBoundRow(info, desc, 12), address);
    info.sw_stage = SwStage::Fragment; // (learnt off: by descriptor, as before)
    EXPECT_EQ(BindlessBoundRow(info, desc, 12), slot);
    info.sw_stage = SwStage::TessellationControl;
    desc.is_written = true;
    EXPECT_EQ(BindlessBoundRow(info, desc, 12), slot);
    desc.is_written = false;
    desc.is_formatted = true;
    EXPECT_EQ(BindlessBoundRow(info, desc, 12), slot);
}

// PERF-SGT-478: a constant read is one load from the constants' array; one past what the binder
// uploads keeps its check.
TEST(BindlessReads, ConstantsByAddress) {
    if (!BindlessConstantsByAddress()) {
        GTEST_SKIP() << "SHADGT_BINDLESS_CONSTANTS=0";
    }
    const std::pair<HwStage, SwStage> stages[]{{HwStage::Compute, SwStage::Compute},
                                               {HwStage::Fragment, SwStage::Fragment}};
    for (const auto& [hw, sw] : stages) {
        u32 lanes = 0;
        const auto code = Emit(hw, sw, true, false, lanes, true);
        Save(code, hw == HwStage::Compute ? "bindless_constants_compute.spv"
                                          : "bindless_constants_fragment.spv");
        const auto counts = Count(code);
        EXPECT_EQ(counts.constants, 4u);
        EXPECT_EQ(counts.raw_loads, 5u);
        EXPECT_EQ(counts.walks, 0u);
        EXPECT_EQ(counts.heap_chains, lanes + (hw == HwStage::Compute ? 1 : 0));
    }
    u32 both = 0;
    const auto guest = Emit(HwStage::Compute, SwStage::Compute, true, true, both, true);
    Save(guest, "bindless_constants_guest_compute.spv");
    EXPECT_EQ(Count(guest).constants, 4u);

    Info info{};
    const BufferResource flat{.used_types = IR::Type::U32, .buffer_type = BufferType::Flatbuf};
    EXPECT_EQ(BindlessBoundRow(info, flat, 0), (std::array<u32, 4>{0, 0, 1, 2}));

    u32 lanes = 0;
    const auto plain = Emit(HwStage::Compute, SwStage::Compute, false, false, lanes, true);
    Save(plain, "sets_constants_compute.spv");
    const auto sets = Count(plain);
    EXPECT_EQ(sets.constants, 0u);
    EXPECT_EQ(sets.raw_loads, 0u);
}

// PERF-SGT-479: V_MAC, V_MAD and V_MADMK as one operation in graphics stages, two in compute.
TEST(BindlessReads, MultiplyAddsJoined) {
    const auto translate = [](HwStage hw, SwStage sw) {
        Info info{};
        info.hw_stage = hw;
        info.sw_stage = sw;
        IR::Program program{info};
        Pools pools{};
        IR::Block* const block = pools.block_pool.Create(pools.inst_pool);
        program.blocks.push_back(block);
        Profile profile{};
        RuntimeInfo runtime{};
        runtime.Initialize(hw, sw);
        Gcn::Translator translator(program.info, runtime, profile);
        translator.EmitPrologue(block);
        Gcn::GcnInst inst{};
        for (u32 i = 0; i < 3; ++i) {
            inst.src[i].field = Gcn::OperandField::VectorGPR;
            inst.src[i].code = i;
            inst.src[i].type = Gcn::ScalarType::Float32;
        }
        inst.dst[0].field = Gcn::OperandField::VectorGPR;
        inst.dst[0].code = 3;
        inst.dst[0].type = Gcn::ScalarType::Float32;
        inst.src_count = 3;
        inst.dst_count = 1;
        translator.V_MAC_F32(inst);
        translator.V_MAD_F32(inst);
        translator.V_MADMK_F32(inst);
        std::array<u32, 3> ops{}; // joined, multiplies, adds
        for (const IR::Inst& one : block->Instructions()) {
            ops[0] += one.GetOpcode() == IR::Opcode::FPFma32;
            ops[1] += one.GetOpcode() == IR::Opcode::FPMul32;
            ops[2] += one.GetOpcode() == IR::Opcode::FPAdd32;
        }
        return ops;
    };
    const std::array<u32, 3> two{0, 3, 3}, one{3, 0, 0};
    EXPECT_EQ(translate(HwStage::Compute, SwStage::Compute), two);
    EXPECT_EQ(translate(HwStage::Fragment, SwStage::Fragment), JoinedMad() ? one : two);
    EXPECT_EQ(translate(HwStage::Hull, SwStage::TessellationControl), JoinedMad() ? one : two);
}
} // namespace
