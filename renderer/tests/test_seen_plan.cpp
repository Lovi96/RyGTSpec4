// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-484: a stage's plan against what it takes the place of: the generated walker it is made from, and the
// full check's hash of the descriptors (vk_rasterizer_seen.cpp: MixBuffer, MixImage, StageInputs).

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <random>
#include <ranges>
#include <set>
#include <utility>
#include <vector>
#include <gtest/gtest.h>

#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/ir/passes/srt_walk.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/amdgpu/draw_identity.h"
#include "video_core/renderer_vulkan/seen_plan.h"

namespace {

namespace IR = Shader::IR;
using Vulkan::StagePlan;

constexpr u32 Registers = Shader::NUM_USER_DATA_REGS;

std::span<const u8> CodeOf(const Shader::Info& info) {
    return {reinterpret_cast<const u8*>(info.srt_info.walker_func), info.srt_info.walker_func_size};
}

/// A shader that reads runs of words through a random tree of tables, and memory with that tree in it.
class Tree {
public:
    explicit Tree(u32 seed) : random{seed} {
        block = pools.block_pool.Create(pools.inst_pool);
        program.blocks.push_back(block);
        program.post_order_blocks.push_back(block);
        IR::IREmitter ir{*block};
        for (auto& word : user_data) word = random();
        const u32 roots = 1 + random() % 3;
        for (u32 i = 0; i < roots; ++i) {
            const auto reg = static_cast<IR::ScalarReg>(i * 4 + random() % 3);
            const auto& table = NewTable();
            Point(&user_data[u32(reg)], table);
            Reads(ir, ir.CompositeConstruct(ir.GetUserData(reg), ir.GetUserData(reg + 1)), tables.size() - 1, 0);
        }
        info.user_data = user_data;
        Shader::Optimization::FlattenExtendedUserdataPass(program);
    }

    std::vector<u32> ByWalker() const {
        std::vector<u32> flat(info.srt_info.flattened_bufsize_dw);
        std::vector<u64> sources(flat.size());
        std::memcpy(flat.data(), user_data.data(), sizeof(user_data));
        info.srt_info.walker_func(user_data.data(), flat.data(), sources.data());
        return flat;
    }
    std::vector<u32> ByPlan(const StagePlan& plan) const {
        std::vector<u32> flat(plan.FlatDwords() + 8, 0xABABABAB); // (what lies behind stays as it is)
        std::memcpy(flat.data(), user_data.data(), sizeof(user_data));
        plan.Walk(user_data.data(), flat.data());
        EXPECT_TRUE(std::all_of(flat.end() - 8, flat.end(), [](u32 word) { return word == 0xABABABAB; }));
        flat.resize(plan.FlatDwords());
        return flat;
    }
    void NewContents() {
        for (size_t t = 0; t < tables.size(); ++t) {
            for (u32 i = 0; i < tables[t].size(); ++i) {
                if (!pointers[t][i]) tables[t][i] = random();
            }
        }
    }

    Shader::Info info{};

private:
    static constexpr u32 TableWords = 700;

    std::vector<u32>& NewTable() {
        auto& table = tables.emplace_back(TableWords);
        pointers.emplace_back(TableWords);
        for (auto& word : table) word = random();
        return table;
    }
    void Point(u32* at, const std::vector<u32>& table) {
        // The upper 16 bits of a pointer are no part of the address.
        const u64 address = reinterpret_cast<u64>(table.data()) | u64(random() & 0xFFFF) << 48;
        std::memcpy(at, &address, sizeof(address));
    }
    void Reads(IR::IREmitter& ir, const IR::Value& base, size_t table, u32 depth) {
        for (u32 i = 0, runs = 1 + random() % 5; i < runs; ++i) {
            const u32 at = random() % 3 == 0 ? random() % 40 : random() % (TableWords - 40);
            for (u32 word = 0, words = 1 + random() % 20; word < words; ++word) {
                (void)ir.ReadConst(base, ir.Imm32(at + word));
            }
        }
        for (u32 i = 0, children = depth < 3 ? random() % 3 : 0; i < children && tables.size() < 9; ++i) {
            const u32 at = random() % (TableWords - 1);
            if (pointers[table][at] || pointers[table][at + 1]) continue;
            NewTable();
            const size_t child = tables.size() - 1;
            Point(&tables[table][at], tables[child]);
            pointers[table][at] = pointers[table][at + 1] = true;
            const auto low = ir.ReadConst(base, ir.Imm32(at)), high = ir.ReadConst(base, ir.Imm32(at + 1));
            Reads(ir, ir.CompositeConstruct(low, high), child, depth + 1);
        }
    }

    std::mt19937 random;
    Shader::Pools pools;
    IR::Program program{info};
    IR::Block* block;
    std::array<u32, Registers> user_data{};
    std::deque<std::vector<u32>> tables;
    std::deque<std::vector<bool>> pointers;
};

TEST(SeenPlan, CopiesWhatTheGeneratedWalkerCopies) {
    size_t words = 0, tables = 0;
    for (u32 seed = 1; seed <= 400; ++seed) {
        Tree tree{seed};
        const auto walk = Shader::ReadSrtWalker(CodeOf(tree.info));
        ASSERT_TRUE(walk) << "seed " << seed;
        const auto plan = StagePlan::Make(
            {.walk = &*walk, .flat_dwords = tree.info.srt_info.flattened_bufsize_dw, .user_dwords = Registers});
        ASSERT_TRUE(plan) << "seed " << seed;
        EXPECT_FALSE(plan->HasOdd());
        for (u32 round = 0; round < 3; ++round, tree.NewContents()) {
            ASSERT_EQ(tree.ByPlan(*plan), tree.ByWalker()) << "seed " << seed;
        }
        words += walk->reads.size();
        tables += walk->tables.size() - 1;
        // The same work makes the same block, whichever copy of the walker it came from.
        const auto again = StagePlan::Make(
            {.walk = &*walk, .flat_dwords = tree.info.srt_info.flattened_bufsize_dw, .user_dwords = Registers});
        EXPECT_TRUE(plan->SameAs(*again));
        EXPECT_EQ(plan->ContentHash(), again->ContentHash());
    }
    EXPECT_GT(words, 10000u);
    EXPECT_GT(tables, 800u);
}

TEST(SeenPlan, KnowsNothingButTheGeneratorsLoads) {
    Tree tree{7};
    const auto original = CodeOf(tree.info);
    std::vector<u8> code(original.begin(), original.end());
    ASSERT_TRUE(Shader::ReadSrtWalker(code));
    // Every place where one byte is another: no walk, or one that is written as exactly these bytes.
    for (size_t at = 0; at < code.size(); ++at) {
        const u8 kept = code[at];
        for (const u8 other : {u8(kept ^ 1), u8(kept ^ 0x40), u8(kept ^ 0x80), u8(0x90), u8(0xC3)}) {
            code[at] = other;
            if (const auto walk = Shader::ReadSrtWalker(code)) ASSERT_EQ(Shader::WriteSrtWalker(*walk), code);
        }
        code[at] = kept;
    }
    // A load the fault handler patched (mov r10d, [rdi + at] -> xor r10d, r10d; nop...).
    const std::array<u8, 2> load{0x44, 0x8B};
    auto patched = code;
    const auto found = std::search(patched.begin(), patched.end(), load.begin(), load.end());
    ASSERT_NE(found, patched.end());
    const u32 mode = found[2] >> 6;
    const std::array<u8, 7> zero{0x45, 0x31, 0xD2, 0x90, 0x90, 0x90, 0x90};
    std::copy_n(zero.begin(), mode == 0 ? 3 : mode == 1 ? 4 : 7, found);
    EXPECT_FALSE(Shader::ReadSrtWalker(patched));
    // Cut short, and with something behind it.
    EXPECT_FALSE(Shader::ReadSrtWalker(std::span{code}.first(code.size() - 1)));
    code.push_back(0xCC);
    EXPECT_FALSE(Shader::ReadSrtWalker(code));
}

TEST(SeenPlan, LeavesComputedOffsetsToTheWalker) {
    Shader::Pools pools;
    Shader::Info info{};
    IR::Program program{info};
    auto* block = pools.block_pool.Create(pools.inst_pool);
    program.blocks.push_back(block);
    program.post_order_blocks.push_back(block);
    IR::IREmitter ir{*block};
    std::array<u32, 8> data{0, 1, 2, 3, 4, 5, 6, 7};
    std::array<u32, 16> user_data{};
    const auto address = reinterpret_cast<u64>(data.data());
    std::memcpy(user_data.data(), &address, sizeof(address));
    info.user_data = user_data;
    const auto base = ir.CompositeConstruct(ir.GetUserData(IR::ScalarReg::S0), ir.GetUserData(IR::ScalarReg::S1));
    (void)ir.ReadConst(base, ir.ReadConst(base, ir.Imm32(3U)));
    Shader::Optimization::FlattenExtendedUserdataPass(program);
    ASSERT_TRUE(info.srt_info.walker_func);
    EXPECT_FALSE(Shader::ReadSrtWalker(CodeOf(info)));
}

// The full check's hash, as vk_rasterizer_seen.cpp has it: what the plans' key must tell apart.
struct FullKey {
    std::vector<u32> words;

    void Buffer(AmdGpu::Buffer sharp) {
        constexpr u64 Limit = 1ull << 40;
        const u64 base = sharp.base_address, size = sharp.GetSize();
        const bool bound_empty =
            sharp.num_records != 0 &&
            (base == 0 || (sharp.num_records != UINT32_MAX && (size >= Limit || base + size > Limit)));
        words.push_back(u32(base == 0) | u32(bound_empty) << 1);
        sharp.base_address = 0;
        sharp.num_records = 0;
        Put(sharp);
    }
    void Image(AmdGpu::Image image) {
        words.push_back(image.base_address != 0);
        image.base_address = 0;
        Put(image);
    }
    template <typename T>
    void Put(const T& sharp) {
        std::array<u32, sizeof(T) / sizeof(u32)> raw;
        std::memcpy(raw.data(), &sharp, sizeof(T));
        words.insert(words.end(), raw.begin(), raw.end());
    }
    bool operator==(const FullKey&) const = default;
};

/// One stage with every kind of descriptor, its words and its vertex attributes' V#s.
class Descriptors {
public:
    explicit Descriptors(u32 seed) : random{seed}, flat(Registers + 120) {
        using PostOp = Shader::SharpFetchPostOp;
        Whole(buffers.emplace_back().sharp_fetch, 16);
        Whole(buffers.emplace_back().sharp_fetch, 20);
        auto& pointer = buffers.emplace_back(); // two words of a pointer
        pointer.sharp_fetch.summary = Shader::SharpFetch<AmdGpu::Buffer>::Summary::MultiLoad;
        pointer.sharp_fetch.load_mask = 3;
        pointer.sharp_fetch.offsets = {24, 25, 0, 0};
        pointer.sharp_fetch.immediates = {};
        pointer.post_op = PostOp::ReadConstPointer;
        auto& pieces = buffers.emplace_back(); // three words loaded, one given
        pieces.sharp_fetch.summary = Shader::SharpFetch<AmdGpu::Buffer>::Summary::MultiLoad;
        pieces.sharp_fetch.load_mask = 0b1011;
        pieces.sharp_fetch.offsets = {26, 27, 0, 28};
        pieces.sharp_fetch.immediates = {0, 0, 64, 0};
        auto& few = buffers.emplace_back(); // one word loaded, the flags given
        few.sharp_fetch.summary = Shader::SharpFetch<AmdGpu::Buffer>::Summary::MultiLoad;
        few.sharp_fetch.load_mask = 0b0001;
        few.sharp_fetch.offsets = {29, 0, 0, 0};
        few.sharp_fetch.immediates = {0, 0x100002, 0xFFFF0040, 0x24FAC};
        auto& inline_buffer = buffers.emplace_back(); // relative to the program
        Whole(inline_buffer.sharp_fetch, 30);
        inline_buffer.post_op = PostOp::OffsetByProgramBase;
        Given(buffers.emplace_back().sharp_fetch); // held by the program: the same at every draw
        auto& given = buffers.emplace_back();
        Given(given.sharp_fetch);
        given.post_op = PostOp::OffsetByProgramBase;
        auto& special = buffers.emplace_back(); // not the game's: no part of any key
        special.buffer_type = Shader::BufferType::Flatbuf;
        special.sharp_fetch.summary = Shader::SharpFetch<AmdGpu::Buffer>::Summary::Invalid;
        Whole(images.emplace_back().sharp_fetch, 40);
        auto& depth = images.emplace_back();
        Whole(depth.sharp_fetch, 48);
        depth.is_depth = true;
        auto& cube = images.emplace_back();
        Whole(cube.sharp_fetch, 56);
        cube.post_op = PostOp::ConvertCubeTo2DArray;
        auto& half = images.emplace_back(); // a T# of four words
        Whole(half.sharp_fetch, 64);
        half.is_r128 = true;
        Whole(fmasks.emplace_back().sharp_fetch, 72);
        Whole(samplers.emplace_back().sharp_fetch, 80);
        auto& levels = samplers.emplace_back();
        Whole(levels.sharp_fetch, 84);
        levels.post_op = PostOp::DisableAnisoIfSingleLod;
        levels.post_op_tsharp_dw3_off = 43; // the first T#'s
        Given(samplers.emplace_back().sharp_fetch);
        auto& given_levels = samplers.emplace_back();
        Given(given_levels.sharp_fetch);
        given_levels.post_op = PostOp::DisableAnisoIfSingleLod;
        given_levels.post_op_tsharp_dw3_off = 51; // the depth T#'s
        Shader::SrtWalk walk; // (what fills the words is not looked at here)
        walk.tables.push_back({0, 0});
        for (u32 to = Registers; to < flat.size(); ++to) walk.reads.push_back({1, u16(to - Registers), u16(to)});
        plan = StagePlan::Make({.walk = &walk,
                                .flat_dwords = u32(flat.size()),
                                .user_dwords = Registers,
                                .buffers = buffers,
                                .images = images,
                                .fmasks = fmasks,
                                .samplers = samplers,
                                .fetch_sgpr = 4,
                                .attributes = attributes});
        for (auto& word : flat) word = random();
        for (auto& word : table) word = random();
        for (u32 at : {16u, 20u, 26u, 30u}) flat[at + 3 - (at == 26)] &= 0x3FFFFFFF; // V#s
        for (u32 at : {40u, 48u, 56u}) flat[at + 3] |= 0x80000000;                   // T#s
        flat[49] = (flat[49] & ~(0x3Fu << 20)) | u32(AmdGpu::DataFormat::Format32) << 20; // one a depth format
        const auto address = reinterpret_cast<u64>(table.data());
        std::memcpy(&flat[6], &address, sizeof(address));
    }

    u64 Key() const {
        u64 key = 0;
        EXPECT_TRUE(plan->Key(flat.data(), flat.data(), ProgramBase, key));
        return key;
    }
    FullKey Full() const {
        struct {
            const std::vector<u32>& flattened_ud_buf;
            VAddr pgm_base;
        } const view{flat, ProgramBase};
        FullKey full;
        for (const auto& desc : buffers) {
            if (!desc.IsSpecial()) full.Buffer(desc.GetSharp(view));
        }
        for (const auto& desc : images) full.Image(desc.GetSharp(view));
        for (const auto& desc : fmasks) full.Image(desc.GetSharp(view));
        for (const auto& desc : samplers) full.Put(desc.GetSharp(view));
        full.words.insert(full.words.end(), {flat[4], flat[5]}); // the fetch shader's address
        for (const auto& attribute : attributes) {
            AmdGpu::Buffer sharp;
            std::memcpy(&sharp, table.data() + attribute.dword, sizeof(sharp));
            full.Buffer(sharp);
        }
        return full;
    }
    /// Changes a word somewhere; often in a way that matters to neither or only sometimes.
    void Change() {
        const bool in_table = random() % 4 == 0;
        const bool fetch = random() % 40 == 0; // the fetch shader's address
        u32& word = in_table ? table[random() % table.size()]
                    : fetch  ? flat[4 + random() % 2]
                             : flat[8 + random() % (flat.size() - 8)];
        switch (random() % 6) {
        case 0: word = random(); break;
        case 1: word ^= 1u << (random() % 32); break;
        case 2: word = 0; break;
        case 3: word = 0xFFFFFFFF; break;
        case 4: word &= 0xFF; break;
        default: word += 0x100; break;
        }
    }

    static constexpr VAddr ProgramBase = 0x12345600;
    std::mt19937 random;
    std::vector<u32> flat;
    std::array<u32, 32> table{};
    std::vector<Shader::BufferResource> buffers;
    std::vector<Shader::ImageResource> images;
    std::vector<Shader::FMaskResource> fmasks;
    std::vector<Shader::SamplerResource> samplers;
    std::vector<StagePlan::Attribute> attributes{{6, 0}, {6, 4}, {6, 20}};
    StagePlan::Ptr plan;

    template <typename T>
    static void Given(Shader::SharpFetch<T>& fetch) {
        fetch.summary = Shader::SharpFetch<T>::Summary::MultiLoad;
        fetch.load_mask = 0;
        fetch.offsets = {};
        fetch.immediates = {0x1000, 0x100000, 64, 0x24FAC};
    }

private:
    template <typename T>
    static void Whole(Shader::SharpFetch<T>& fetch, u16 at) {
        fetch.summary = Shader::SharpFetch<T>::Summary::SingleLoad;
        fetch.offsets = {};
        fetch.immediates = {};
        fetch.offsets[0] = at;
    }
};

TEST(SeenPlan, KeyTellsApartWhatTheFullCheckDoes) {
    u32 same_both = 0, same_full = 0, other = 0;
    for (u32 seed = 1; seed <= 60; ++seed) {
        Descriptors draw{seed};
        ASSERT_TRUE(draw.plan);
        EXPECT_TRUE(draw.plan->HasOdd());
        for (u32 step = 0; step < 4000; ++step) {
            const auto flat = draw.flat;
            const auto table = draw.table;
            const u64 key = draw.Key();
            const auto full = draw.Full();
            for (u32 changes = 1 + draw.random() % 3; changes != 0; --changes) draw.Change();
            const bool full_same = draw.Full() == full, key_same = draw.Key() == key;
            // The one thing that must never be: the plans say "the same" where the full check would not.
            ASSERT_TRUE(!key_same || full_same) << "seed " << seed << " step " << step;
            same_both += key_same;
            same_full += full_same;
            other += !full_same;
            if (draw.random() % 8 != 0) { // mostly from the same draw again
                draw.flat = flat;
                draw.table = table;
            }
        }
    }
    EXPECT_GT(other, 50000u);
    EXPECT_GT(same_both, 50000u);
    // The full check can say "the same" of more: words that are no descriptor at all count as none there.
    EXPECT_GT(same_both, same_full * 8 / 10);
}

TEST(SeenPlan, AddressesAndRecordCountsAreNoPartOfTheKey) {
    Descriptors draw{3};
    const auto set = [&](u32 at, u64 base, u32 records) {
        draw.flat[at] = u32(base);
        draw.flat[at + 1] = (draw.flat[at + 1] & ~0xFFu) | u32(base >> 32);
        draw.flat[at + 2] = records;
    };
    set(16, 0x201234500, 100);
    const u64 key = draw.Key();
    set(16, 0x2FFFFF000, 7);
    EXPECT_EQ(draw.Key(), key);
    set(16, 0x2FFFFF000, 0); // no records: bound to nothing, not past the memory's end
    EXPECT_EQ(draw.Key(), key);
    set(16, 0, 7); // no address
    EXPECT_NE(draw.Key(), key);
    set(16, 0xFFFFFFFF00, 0x40000000); // past the end
    EXPECT_NE(draw.Key(), key);
    set(16, 0x201234500, 100);
    draw.flat[40] ^= 0x1000; // a T#'s address
    EXPECT_EQ(draw.Key(), key);
    draw.flat[42] ^= 1; // its width
    EXPECT_NE(draw.Key(), key);
}

TEST(SeenPlan, WhatTheProgramHoldsTakesNoPlace) {
    std::vector<Shader::BufferResource> buffers(2);
    std::vector<Shader::SamplerResource> samplers(1);
    std::vector<Shader::ImageResource> images(1);
    for (auto& desc : buffers) Descriptors::Given(desc.sharp_fetch);
    for (auto& desc : samplers) Descriptors::Given(desc.sharp_fetch);
    for (auto& desc : images) Descriptors::Given(desc.sharp_fetch);
    buffers[1].post_op = Shader::SharpFetchPostOp::OffsetByProgramBase;
    const auto with = StagePlan::Make(
        {.flat_dwords = 16, .user_dwords = 16, .buffers = buffers, .images = images, .samplers = samplers});
    const auto without = StagePlan::Make({.flat_dwords = 16, .user_dwords = 16});
    ASSERT_TRUE(with && without);
    EXPECT_FALSE(with->HasOdd());
    EXPECT_TRUE(with->SameAs(*without));
    // One word of it loaded: it is put together at every draw, from the block alone.
    buffers[0].sharp_fetch.load_mask = 1;
    buffers[0].sharp_fetch.immediates[0] = 5; // (not looked at)
    const auto pieces = StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .buffers = buffers});
    ASSERT_TRUE(pieces);
    EXPECT_FALSE(pieces->HasOdd());
    EXPECT_FALSE(pieces->SameAs(*without));
    buffers[0].sharp_fetch.immediates[0] = 6;
    EXPECT_TRUE(pieces->SameAs(*StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .buffers = buffers})));
    buffers[0].sharp_fetch.immediates[3] ^= 1u << 20; // a word the program holds
    EXPECT_FALSE(pieces->SameAs(*StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .buffers = buffers})));
    // Relative to the program: not by the block.
    buffers[1].sharp_fetch.load_mask = 1;
    const auto odd = StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .buffers = buffers});
    ASSERT_TRUE(odd);
    EXPECT_EQ(odd->OddKindsMask(), 1u << StagePlan::OddOfProgram);
}

// A V# whose words lie in several places counts by its words, wherever they come from.
TEST(SeenPlan, PiecesCountAsTheWholeDescriptor) {
    std::mt19937 random{9};
    using Fetch = Shader::SharpFetch<AmdGpu::Buffer>;
    std::vector<u32> flat(64);
    for (u32 step = 0; step < 4000; ++step) {
        for (auto& word : flat) word = random();
        flat[23] &= random() % 4 ? 0x3FFFFFFF : ~0u; // mostly a V#
        if (random() % 4 == 0) flat[20] = 0, flat[21] &= ~0xFFu; // no address
        if (random() % 4 == 0) flat[22] = random() % 2 ? 0 : 0xFFFFFFFF;
        std::array<Shader::BufferResource, 1> whole{}, pieces{};
        whole[0].sharp_fetch.summary = Fetch::Summary::SingleLoad;
        whole[0].sharp_fetch.offsets = {20, 0, 0, 0};
        auto& fetch = pieces[0].sharp_fetch;
        fetch.summary = Fetch::Summary::MultiLoad;
        fetch.load_mask = u8(1 + random() % 15);
        for (u32 i = 0; i < 4; ++i) {
            if (fetch.load_mask >> i & 1) {
                fetch.offsets[i] = u16(30 + (i * 7 + step) % 32);
            } else {
                fetch.immediates[i] = flat[20 + i];
            }
        }
        for (u32 i = 0; i < 4; ++i) {
            if (fetch.load_mask >> i & 1) flat[fetch.offsets[i]] = flat[20 + i];
        }
        Shader::SrtWalk walk;
        walk.tables.push_back({0, 0});
        for (u32 to = Registers; to < flat.size(); ++to) walk.reads.push_back({1, u16(to), u16(to)});
        const auto key = [&](std::span<const Shader::BufferResource> buffers) {
            const auto plan = StagePlan::Make(
                {.walk = &walk, .flat_dwords = u32(flat.size()), .user_dwords = Registers, .buffers = buffers});
            u64 made = 77;
            EXPECT_TRUE(plan && !plan->HasOdd() && plan->Key(flat.data(), flat.data(), 0, made));
            return made;
        };
        ASSERT_EQ(key(whole), key(pieces)) << step;
    }
}

// PERF-SGT-490: the number of a stage's pictures and samplers.
struct PictureStage {
    std::vector<Shader::ImageResource> images{4};
    std::vector<Shader::SamplerResource> samplers{2};
    std::vector<u32> flat = std::vector<u32>(Registers + 48);
    StagePlan::Ptr plan;

    template <typename T>
    static void Whole(Shader::SharpFetch<T>& fetch, u16 at) {
        fetch.summary = Shader::SharpFetch<T>::Summary::SingleLoad;
        fetch.offsets = {};
        fetch.immediates = {};
        fetch.offsets[0] = at;
    }
    PictureStage() {
        for (u32 i = 0; i < 4; ++i) Whole(images[i].sharp_fetch, u16(16 + i * 8));
        images[1].is_depth = true;
        images[2].post_op = Shader::SharpFetchPostOp::ConvertCubeTo2DArray;
        Whole(samplers[0].sharp_fetch, 48);
        Whole(samplers[1].sharp_fetch, 52);
        samplers[1].post_op = Shader::SharpFetchPostOp::DisableAnisoIfSingleLod;
        samplers[1].post_op_tsharp_dw3_off = 16 + 3 * 8 + 3; // the last T#'s
        Make();
        for (u32 i = 0; i < flat.size(); ++i) flat[i] = i * 0x9E3779B9u;
    }
    void Make() {
        Shader::SrtWalk walk;
        walk.tables.push_back({0, 0});
        for (u32 to = Registers; to < flat.size(); ++to) walk.reads.push_back({1, u16(to - Registers), u16(to)});
        plan = StagePlan::Make({.walk = &walk, .flat_dwords = u32(flat.size()), .user_dwords = Registers,
                                .images = images, .samplers = samplers});
    }
    Vulkan::StageContents Of(u64 moving, u64 identity = 7) const {
        return plan->Pictures(flat.data(), identity, moving);
    }
};

TEST(SeenPlan, PicturesNumberTellsEveryWordApart) {
    PictureStage stage;
    ASSERT_TRUE(stage.plan && stage.plan->HasPictures());
    for (const u64 moving : {u64{0}, u64{1} << 3, u64{1} << 1 | u64{1} << 2}) {
        const auto was = stage.Of(moving);
        EXPECT_EQ(was.moving, moving);
        EXPECT_NE(was.pictures, 0u);
        EXPECT_EQ(was.moves != 0, moving != 0);
        for (u32 word = 0; word < stage.flat.size(); ++word) {
            for (const u32 bit : {0u, 13u, 31u}) {
                stage.flat[word] ^= 1u << bit;
                const auto now = stage.Of(moving);
                stage.flat[word] ^= 1u << bit;
                const bool picture = word >= 16 && word < 48, sampler = word >= 48 && word < 56;
                const bool moves = picture && (moving >> ((word - 16) / 8) & 1) != 0;
                // (The word that says how many levels the last T# has counts for a sampler too, if it moves.)
                const bool level = word == 43 && (now.pictures != was.pictures);
                EXPECT_EQ(now.pictures != was.pictures, (picture && !moves) || sampler || (moves && level)) << word;
                EXPECT_EQ(now.moves != was.moves, moves) << word;
            }
        }
        EXPECT_NE(stage.Of(moving, 8).pictures, was.pictures); // another stage
    }
    EXPECT_NE(stage.Of(0).pictures, stage.Of(8).pictures);
}

TEST(SeenPlan, MovesNumberIsTheSameInEveryStageThatReadsThemSo) {
    PictureStage one, other;
    // The T# that moves is the first of another stage's pictures, at other words.
    PictureStage::Whole(other.images[0].sharp_fetch, 24);
    PictureStage::Whole(other.images[1].sharp_fetch, 16);
    other.images[0].is_depth = true;
    other.images[1].is_depth = false;
    other.Make();
    EXPECT_EQ(one.Of(1 << 1, 7).moves, other.Of(1 << 0, 9).moves); // the depth T# at 24 in both
    EXPECT_NE(one.Of(1 << 0, 7).moves, one.Of(1 << 1, 7).moves);
    other.images[0].is_depth = false; // read in another way
    other.Make();
    EXPECT_NE(one.Of(1 << 1, 7).moves, other.Of(1 << 0, 9).moves);
    // Two that move, in the other order: the recorder would put them in each other's place.
    EXPECT_NE(one.Of(1 << 0 | 1 << 3).moves, [&] {
        PictureStage swapped;
        std::swap(swapped.images[0], swapped.images[3]);
        swapped.Make();
        return swapped.Of(1 << 0 | 1 << 3).moves;
    }());
    // One of the program's own among them: known for this stage only.
    PictureStage given;
    Descriptors::Given(given.images[0].sharp_fetch);
    given.Make();
    ASSERT_TRUE(given.plan->HasPictures());
    EXPECT_NE(given.Of(1, 7).moves, given.Of(1, 9).moves);
    Descriptors::Given(given.images[1].sharp_fetch); // And which of them: the recorder would put one in the other's place.
    given.Make();
    EXPECT_NE(given.Of(1 << 0).moves, given.Of(1 << 1).moves);
}

// PERF-GTS-534: a draw without a marker keeps its identity while the draws of the same thing keep their order.
TEST(SeenPlan, KnowsADrawByWhatItDraws) {
    constexpr u64 Car = 0x1230000000000001, Tree = 0x4560000000000001, Sign = 0x7890000000000001;
    constexpr u64 Beside = Tree ^ 0x55; // shares the tree's place in the table
    auto ordinals = std::make_unique<DrawIdentity::Ordinals>();
    auto frame = [&, n = 0u](std::vector<u64> things) mutable {
        std::vector<std::pair<u64, u64>> tags; // what, tag
        for (const u64 what : things) tags.emplace_back(what, ordinals->TagOf(what, n));
        ++n;
        return tags;
    };
    const auto of = [](const std::vector<std::pair<u64, u64>>& tags, u64 what) {
        std::vector<u64> all;
        for (const auto& [thing, tag] : tags) {
            if (thing == what) all.push_back(tag);
        }
        return all;
    };
    const auto first = frame({Car, Tree, Tree, Car, Sign, Tree});
    std::set<u64> distinct;
    for (const auto& [what, tag] : first) {
        distinct.insert(tag);
        EXPECT_NE(tag, 0u);
        EXPECT_EQ(tag >> 44, 0xEu); // 48 bits, a kind of its own
    }
    EXPECT_EQ(distinct.size(), 6u);
    EXPECT_EQ(frame({Car, Tree, Tree, Car, Sign, Tree}), first);
    // Others come, go or change places: the rest keep theirs.
    const auto more = frame({Sign, Car, Sign, Tree, Car, Tree, Car, Tree});
    EXPECT_EQ(of(more, Tree), of(first, Tree));
    EXPECT_TRUE(std::ranges::equal(of(first, Car), of(more, Car) | std::views::take(2)));
    EXPECT_EQ(of(more, Sign).front(), of(first, Sign).front());
    const auto fewer = frame({Tree, Car, Tree});
    EXPECT_TRUE(std::ranges::equal(of(fewer, Tree), of(first, Tree) | std::views::take(2)));
    // Two at one place count together: still told apart, and the same again in the same order.
    const auto both = frame({Tree, Beside, Tree, Beside});
    EXPECT_EQ(std::set<u64>({both[0].second, both[1].second, both[2].second, both[3].second}).size(), 4u);
    EXPECT_EQ(frame({Tree, Beside, Tree, Beside}), both);
}

// PERF-SGT-491: only the stages a draw has are asked for. (Pixel 0, hull 1, domain 2, vertex 3, geometry 4, compute 5.)
TEST(SeenPlan, AsksAheadForTheStagesADrawHas) {
    using Vulkan::SpansOf, Vulkan::StageSpans;
    static_assert(u32(Shader::SwStage::Fragment) == 0 && u32(Shader::SwStage::Vertex) == 3 &&
                  u32(Shader::SwStage::Compute) == 5);
    EXPECT_EQ(SpansOf(0b001001), (StageSpans{1, 3, 1})); // pixel, vertex
    EXPECT_EQ(SpansOf(0b001000), (StageSpans{0, 3, 1})); // vertex alone
    EXPECT_EQ(SpansOf(0b001111), (StageSpans{4, 0, 0})); // tessellated
    EXPECT_EQ(SpansOf(0b001110), (StageSpans{0, 1, 3})); // the same without a pixel stage
    EXPECT_EQ(SpansOf(0b011001), (StageSpans{1, 3, 2})); // with a geometry stage
    EXPECT_EQ(SpansOf(0b100000), (StageSpans{0, 5, 1})); // a dispatch
    EXPECT_EQ(SpansOf(0), (StageSpans{0, 0, 0}));
    EXPECT_EQ(SpansOf(~0u), (StageSpans{32, 0, 0}));
}

// Two stages that read the same pictures but for one that moves, each at another place in its list (or one stage whose
// empty places took turns at being left out): the words of the others and so the first half of the key are the same.
TEST(SeenPlan, RecordsThatLeaveOutOtherPicturesHaveOtherKeys) {
    constexpr u32 Place = 13;
    const auto key = [](u64 moving) { // as BindPictureSet makes it, of the same words
        return std::pair{u64{0x40a022d021274994}, u64{0x9c20d549d2fbe7d1} ^ (moving * 0x9E3779B97F4A7C15ull)};
    };
    const auto word = [&](u64 moving) {
        const auto [lo, hi] = key(moving);
        return Vulkan::KeyInOneWord(lo, hi, Place);
    };
    EXPECT_EQ(key(0b10010100).first, key(0b100010100).first); // the crash of 2026-12-22: pictures 2, 4, 7 and 2, 4, 8
    EXPECT_NE(word(0b10010100), word(0b100010100));
    std::set<u64> words;
    u32 count = 0;
    for (u32 a = 0; a < 44; ++a) {
        for (u32 b = a; b < 44; ++b, ++count) words.insert(word(u64{1} << a | u64{1} << b));
    }
    EXPECT_EQ(words.size(), count);
    for (const u64 w : words) EXPECT_EQ(w & ((1u << Place) - 1), key(0).first & ((1u << Place) - 1)); // one place
    // And two of other words are told apart as before, whichever half differs.
    EXPECT_NE(Vulkan::KeyInOneWord(1ull << 40, 0, Place), Vulkan::KeyInOneWord(1ull << 41, 0, Place));
    EXPECT_NE(Vulkan::KeyInOneWord(5, 1ull << 40, Place), Vulkan::KeyInOneWord(5, 1ull << 41, Place));
    EXPECT_NE(Vulkan::KeyInOneWord(5, 0, Place), Vulkan::KeyInOneWord(6, 0, Place));
}

// FIX-SGT-495: a stage's identity is a counter and `moving` has a bit a picture. One stage leaves out a picture that
// moves; another, whose identity differs from its in that very bit, reads only the others. Taken for one another, the
// first was bound from the second's record, where a heap slot stands for how many pictures come before the one that
// moves: the crash of 2026-12-23.
TEST(SeenPlan, PicturesNumberTellsStagesApartWhoseIdentityMakesUpForAPictureThatMoves) {
    PictureStage all;
    ASSERT_TRUE(all.plan && all.plan->HasPictures());
    for (u32 left_out = 0; left_out < 4; ++left_out) {
        PictureStage others;
        others.images.erase(others.images.begin() + left_out);
        others.Make();
        ASSERT_TRUE(others.plan && others.plan->HasPictures());
        const u64 moving = u64{1} << left_out;
        for (const u64 identity : {u64{7}, u64{1000}, u64{9713}}) {
            EXPECT_NE(all.Of(moving, identity).pictures, others.Of(0, identity ^ moving).pictures) << left_out;
        }
    }
}
TEST(SeenPlan, PicturesNeedEveryDescriptorInTheBlock) {
    PictureStage stage;
    stage.images[1].is_r128 = true; // four words of T#: kept beside the block
    stage.Make();
    ASSERT_TRUE(stage.plan);
    EXPECT_FALSE(stage.plan->HasPictures());
    // Of the program's own alone: one number for the stage, whatever the words are.
    std::vector<Shader::ImageResource> images(1);
    Descriptors::Given(images[0].sharp_fetch);
    const auto own = StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .images = images});
    std::array<u32, 16> flat{};
    const auto was = own->Pictures(flat.data(), 7, 0);
    flat.fill(5);
    EXPECT_EQ(own->Pictures(flat.data(), 7, 0).pictures, was.pictures);
    EXPECT_NE(own->Pictures(flat.data(), 8, 0).pictures, was.pictures);
}

// PERF-SGT-491: the vertex attributes' V#s, when they lie behind one another.
TEST(SeenPlan, FindsTheVertexTable) {
    std::array<u32, 40> table{};
    std::array<u32, Registers> user{};
    const u64 address = reinterpret_cast<u64>(table.data()) | u64{0xABCD} << 48;
    std::memcpy(&user[6], &address, sizeof(address));
    const auto made = [&](std::vector<StagePlan::Attribute> attributes) {
        return StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .attributes = attributes});
    };
    const auto row = made({{6, 4}, {6, 8}, {6, 12}});
    ASSERT_TRUE(row);
    EXPECT_EQ(row->VertexRun(), 3u);
    EXPECT_EQ(row->VertexTable(user.data()), table.data() + 4);
    EXPECT_EQ(made({{6, 4}})->VertexRun(), 1u);
    EXPECT_EQ(made({{6, 4}, {6, 12}})->VertexRun(), 0u);         // a gap
    EXPECT_EQ(made({{6, 8}, {6, 4}})->VertexRun(), 0u);          // backwards
    EXPECT_EQ(made({{6, 4}, {8, 8}})->VertexRun(), 0u);          // two tables
    EXPECT_EQ(made({})->VertexRun(), 0u);
}

TEST(SeenPlan, RefusesWhatItCannotHold) {
    Shader::SrtWalk walk;
    walk.tables.push_back({0, 0});
    walk.reads = {{1, 0, 16}, {1, 1, 17}};
    const auto made = [&](u32 flat, u32 user) {
        return bool(StagePlan::Make({.walk = &walk, .flat_dwords = flat, .user_dwords = user}));
    };
    EXPECT_TRUE(made(18, 16));
    EXPECT_FALSE(made(19, 16)); // a word no read fills
    EXPECT_FALSE(made(17, 16)); // one too many
    EXPECT_FALSE(made(18, 1));  // a table's address past the registers
    walk.reads[1].to = 18;
    EXPECT_FALSE(made(19, 16)); // a hole
    EXPECT_TRUE(StagePlan::Make({.flat_dwords = 16, .user_dwords = 16}));
    EXPECT_FALSE(StagePlan::Make({.flat_dwords = 20, .user_dwords = 16})); // words, but no walk
    Shader::BufferResource outside;
    outside.sharp_fetch.summary = Shader::SharpFetch<AmdGpu::Buffer>::Summary::SingleLoad;
    outside.sharp_fetch.offsets = {13, 0, 0, 0};
    EXPECT_FALSE(StagePlan::Make({.flat_dwords = 16, .user_dwords = 16, .buffers = {&outside, 1}}));
}

} // namespace
