// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <new>
#include <span>
#include <vector>
#include <immintrin.h>
#include <intrin.h>
#include <xxhash.h>

#include "common/types.h"
#include "shader_recompiler/ir/passes/srt_walk.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/stage_contents.h"

namespace Vulkan {

/// PERF-SGT-484: one step of a seen draw's key. Every bit of `a` and `b` reaches every bit of the result, and
/// steps in another order give another key.
inline u64 FoldWords(u64 key, u64 a, u64 b) {
    u64 high;
    const u64 low = _umul128(a ^ key ^ 0xa0761d6478bd642full, b ^ 0xe7037ed1a0b428dbull, &high);
    return low ^ high;
}

/// PERF-SGT-484: what the seen draws' check (FEAT-SGT-080) needs of one shader stage, in one small block: the
/// tables its generated walker follows, the runs of words it copies, and where the descriptors lie in them.
/// It took the walker's code (4.6 KB on average in GT7) and the info's resource lists (about 1 KB) before,
/// and a hash call for each descriptor.
///
/// The key is made of what the check's own hash holds: a descriptor without its address and record count,
/// which of them have none or point past the GPU's memory, and which are no descriptor at all. It may tell
/// two draws apart that the check would not (then the check decides), never the other way round.
class alignas(64) StagePlan {
public:
    struct Delete {
        void operator()(StagePlan* plan) const {
            plan->~StagePlan();
            ::operator delete(plan, std::align_val_t{alignof(StagePlan)});
        }
    };
    using Ptr = std::unique_ptr<StagePlan, Delete>;

    struct Attribute { ///< where a vertex attribute's V# is: a table's address in two registers, words in it
        u8 sgpr;
        u8 dword;
    };
    struct Stage {
        const Shader::SrtWalk* walk{}; ///< none: a stage that reads its user data registers only
        u32 flat_dwords{};
        u32 user_dwords{};
        std::span<const Shader::BufferResource> buffers;
        std::span<const Shader::ImageResource> images;
        std::span<const Shader::FMaskResource> fmasks;
        std::span<const Shader::SamplerResource> samplers;
        s32 fetch_sgpr{-1}; ///< the fetch shader's address; -1: no fetch shader
        std::span<const Attribute> attributes;
    };

    /// Nothing when some of what the stage reads has no place in a plan.
    static Ptr Make(const Stage& stage) {
        constexpr u32 Registers = Shader::NUM_USER_DATA_REGS;
        const u32 flat_dwords = stage.flat_dwords;
        if (flat_dwords < Registers || flat_dwords > 0xFFFF || stage.user_dwords > Registers) return {};
        std::array<std::vector<u16>, Lists> lists;
        const auto put = [&](List list, std::initializer_list<u32> words) {
            for (const u32 word : words) lists[list].push_back(static_cast<u16>(word));
        };
        // The walk: every flattened word past the registers once, in order.
        u32 next = Registers;
        if (stage.walk) {
            const auto& walk = *stage.walk;
            if (walk.tables.size() > Shader::SrtWalk::MaxTables) return {};
            for (size_t t = 1; t < walk.tables.size(); ++t) {
                const auto& table = walk.tables[t];
                if (table.from >= t || (table.from == 0 && table.dword + 1u >= stage.user_dwords)) return {};
                put(Tables, {table.from, table.dword});
            }
            for (size_t i = 0; i < walk.reads.size();) {
                const auto first = walk.reads[i];
                u32 run = 0;
                for (; i < walk.reads.size(); ++i, ++run) {
                    const auto& read = walk.reads[i];
                    if (read.table != first.table || read.dword != first.dword + run || read.to != first.to + run) break;
                }
                if (first.to != next || first.table == 0 || first.table >= walk.tables.size()) return {};
                next += run;
                // In pieces of 8, 4, 2 and 1 words; the last of a size overlaps the one before it.
                const u32 size = run >= 8 ? 8 : run >= 4 ? 4 : run >= 2 ? 2 : 1;
                const List list = size == 8 ? Eights : size == 4 ? Fours : size == 2 ? Twos : Ones;
                for (u32 at = 0; at < run; at += size) {
                    const u32 from = std::min(at, run - size);
                    put(list, {first.table, first.dword + from, first.to + from});
                }
            }
        }
        if (next != flat_dwords) return {};
        // The descriptors, by kind. One that lies in one piece is read there; one the program holds itself, no
        // word of it loaded, is the same at every draw and has no part in the key (the program has); any other
        // keeps its resource.
        auto odd = std::make_unique<Odd>();
        u32 kinds = 0;
        const auto keep = [&](auto& list, const auto& desc, OddKind kind) {
            list.push_back(desc);
            kinds |= 1u << kind;
        };
        using PostOp = Shader::SharpFetchPostOp;
        for (const auto& desc : stage.buffers) {
            if (desc.IsSpecial()) continue;
            const auto& fetch = desc.sharp_fetch;
            if (!fetch.FitsIn(flat_dwords)) return {};
            const bool whole = InOnePiece(fetch);
            if (IsGiven(fetch, desc.post_op == PostOp::ReadConstPointer ? 2 : 4)) continue;
            if (whole && desc.post_op == PostOp::None) {
                put(Buffers, {fetch.offsets[0]});
            } else if (InPieces(fetch) && desc.post_op == PostOp::None) {
                const auto loaded = [&](u32 i) { return (fetch.load_mask >> i & 1) != 0; };
                for (u32 i = 0; i < 4; ++i) put(Pieces, {loaded(i) ? u32(fetch.offsets[i]) : NoPlace});
                for (u32 i = 0; i < 4; ++i) {
                    const u32 word = loaded(i) ? 0 : fetch.immediates[i];
                    put(Pieces, {word & 0xFFFF, word >> 16});
                }
            } else if (desc.post_op == PostOp::ReadConstPointer && whole) {
                put(Pointers, {fetch.offsets[0], fetch.offsets[0] + 1u});
            } else if (desc.post_op == PostOp::ReadConstPointer && InPieces(fetch) && (fetch.load_mask & 3) == 3) {
                put(Pointers, {fetch.offsets[0], fetch.offsets[1]});
            } else {
                keep(odd->buffers, desc,
                     desc.post_op == PostOp::ReadConstPointer      ? OddPointer
                     : desc.post_op == PostOp::OffsetByProgramBase ? OddOfProgram
                     : desc.post_op == PostOp::BitwiseOrDw1WithImm ? OddBitsAdded
                                                                   : OddBuffer);
            }
        }
        bool pictures = stage.images.size() <= 64; // (nor without any: the block is then one for all such stages)
        for (u32 i = 0; i < stage.images.size(); ++i) {
            const auto& desc = stage.images[i];
            if (!desc.sharp_fetch.FitsIn(flat_dwords)) return {};
            if (IsGiven(desc.sharp_fetch, desc.is_r128 ? 4 : 8)) continue;
            if (InOnePiece(desc.sharp_fetch) && !desc.is_r128) {
                // (A cube map read as an array gets its type from GetSharp: whatever it has counts as a T#.)
                put(desc.post_op == PostOp::ConvertCubeTo2DArray ? PlainImages : Images,
                    {desc.sharp_fetch.offsets[0], i, HowRead(desc)});
            } else {
                keep(odd->images, desc, desc.is_r128 ? OddShortImage : OddImage);
                pictures = false;
            }
        }
        for (const auto& desc : stage.fmasks) {
            if (!desc.sharp_fetch.FitsIn(flat_dwords)) return {};
            if (IsGiven(desc.sharp_fetch, desc.is_r128 ? 4 : 8)) continue;
            if (InOnePiece(desc.sharp_fetch) && !desc.is_r128) {
                put(PlainImages, {desc.sharp_fetch.offsets[0], NoPicture, 0});
            } else {
                keep(odd->fmasks, desc, OddFMask);
            }
        }
        for (const auto& desc : stage.samplers) {
            if (!desc.sharp_fetch.FitsIn(flat_dwords)) return {};
            const bool by_levels = desc.post_op == PostOp::DisableAnisoIfSingleLod;
            if (by_levels && desc.post_op_tsharp_dw3_off >= flat_dwords) return {};
            if (IsGiven(desc.sharp_fetch, 4)) {
                if (by_levels) put(Levels, {desc.post_op_tsharp_dw3_off});
            } else if (InOnePiece(desc.sharp_fetch) && by_levels) {
                put(LevelSamplers, {desc.sharp_fetch.offsets[0], desc.post_op_tsharp_dw3_off});
            } else if (InOnePiece(desc.sharp_fetch)) {
                put(Samplers, {desc.sharp_fetch.offsets[0]});
            } else {
                keep(odd->samplers, desc, OddSampler);
                pictures = false;
            }
        }
        if (stage.fetch_sgpr >= 0 && u32(stage.fetch_sgpr) + 1 >= stage.user_dwords) return {};
        for (const auto& attribute : stage.attributes) {
            if (attribute.sgpr + 1u >= stage.user_dwords) return {};
            put(Attributes, {attribute.sgpr, attribute.dword});
        }
        bool in_a_row = !stage.attributes.empty() && stage.attributes.size() <= MaxVertexRun;
        for (size_t i = 1; in_a_row && i < stage.attributes.size(); ++i) {
            in_a_row = stage.attributes[i].sgpr == stage.attributes[0].sgpr &&
                       stage.attributes[i].dword == stage.attributes[0].dword + i * 4;
        }
        size_t words = 0;
        for (const auto& list : lists) words += list.size();
        Ptr plan{new (::operator new(sizeof(StagePlan) + words * sizeof(u16), std::align_val_t{alignof(StagePlan)}))
                     StagePlan};
        u16* to = plan->Words();
        for (u32 i = 0; i < Lists; ++i) {
            plan->counts[i] = static_cast<u16>(lists[i].size() / EntryWords[i]);
            to = std::copy(lists[i].begin(), lists[i].end(), to);
        }
        plan->words = static_cast<u32>(words);
        plan->flat_dwords = static_cast<u16>(flat_dwords);
        plan->user_dwords = static_cast<u8>(stage.user_dwords);
        plan->fetch_sgpr = static_cast<s8>(stage.fetch_sgpr);
        plan->odd_kinds = static_cast<u8>(kinds);
        plan->has_pictures = pictures;
        plan->vertex_run = in_a_row ? static_cast<u8>(stage.attributes.size()) : u8{0};
        if (kinds != 0) plan->odd = std::move(odd);
        return plan;
    }
    /// Descriptors that are put together from several places or with something added, by kind.
    enum OddKind : u32 {
        OddBuffer,     ///< a V# in pieces
        OddOfProgram,  ///< relative to the program's address
        OddBitsAdded,  ///< with bits of the second word set
        OddPointer,    ///< a scalar memory pointer, one word of it loaded
        OddImage,      ///< a T# in pieces
        OddShortImage, ///< a T# of four words
        OddSampler,    ///< an S# in pieces
        OddFMask,
        OddKinds
    };
    /// A bit for each OddKind it has.
    u32 OddKindsMask() const {
        return odd_kinds;
    }

    u32 FlatDwords() const {
        return flat_dwords;
    }
    u32 UserDwords() const {
        return user_dwords;
    }
    /// The block's size.
    size_t Bytes() const {
        return sizeof(StagePlan) + words * sizeof(u16);
    }
    /// Whether it has descriptors of more than one piece (their resources are kept beside the block).
    bool HasOdd() const {
        return odd != nullptr;
    }
    const void* Next() const { ///< what is read after the head, for a prefetch
        return this + 1;
    }

    /// Fills flat[16, FlatDwords()) as the generated walker does. Reads guest memory: in a guarded read.
    void Walk(const u32* user_data, u32* flat) const {
        const u16* at = Words();
        std::array<const u32*, Shader::SrtWalk::MaxTables> table;
        table[0] = user_data;
        for (u32 i = 1; i <= counts[Tables]; ++i, at += 2) {
            u64 address;
            std::memcpy(&address, table[at[0]] + at[1], sizeof(address));
            table[i] = reinterpret_cast<const u32*>(address & 0xFFFFFFFFFFFFull);
        }
        for (u32 i = counts[Eights]; i != 0; --i, at += 3) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(flat + at[2]),
                                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(table[at[0]] + at[1])));
        }
        for (u32 i = counts[Fours]; i != 0; --i, at += 3) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(flat + at[2]),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(table[at[0]] + at[1])));
        }
        for (u32 i = counts[Twos]; i != 0; --i, at += 3) {
            std::memcpy(flat + at[2], table[at[0]] + at[1], sizeof(u64));
        }
        for (u32 i = counts[Ones]; i != 0; --i, at += 3) {
            std::memcpy(flat + at[2], table[at[0]] + at[1], sizeof(u32));
        }
    }

    /// Folds into `key` what of the stage's words chose its pipeline. The vertex attributes' V#s are read from
    /// guest memory: in a guarded read. False: an attribute's table has no address.
    bool Key(const u32* user_data, const u32* flat, VAddr pgm_base, u64& key) const {
        const u16* at = Words() + size_t(counts[Tables]) * 2 +
                        (size_t(counts[Eights]) + counts[Fours] + counts[Twos] + counts[Ones]) * 3;
        u64 k = key;
        for (u32 i = counts[Buffers]; i != 0; --i, ++at) k = FoldBuffer<true>(k, flat + *at);
        for (u32 i = counts[Pointers]; i != 0; --i, at += 2) {
            // A pointer's V# holds nothing but the address; the check sees whether it is zero.
            k = FoldWords(k, flat[at[0]] == 0 && (flat[at[1]] & 0xFFFF) == 0, 1);
        }
        for (u32 i = counts[Pieces]; i != 0; --i, at += 12) {
            std::array<u32, 4> words;
            for (u32 w = 0; w < 4; ++w) {
                words[w] = at[w] != NoPlace ? flat[at[w]] : u32(at[4 + w * 2]) | u32(at[5 + w * 2]) << 16;
            }
            k = FoldBuffer<true>(k, words.data());
        }
        for (u32 i = counts[Images]; i != 0; --i, at += 3) k = FoldImage<true>(k, flat + at[0]);
        for (u32 i = counts[PlainImages]; i != 0; --i, at += 3) k = FoldImage<false>(k, flat + at[0]);
        for (u32 i = counts[Samplers]; i != 0; --i, ++at) k = FoldSampler(k, flat + *at, 0);
        for (u32 i = counts[LevelSamplers]; i != 0; --i, at += 2) {
            k = FoldSampler(k, flat + at[0], ((flat[at[1]] >> 12) & 0xFF) == 0 ? 1 : 2);
        }
        for (u32 i = counts[Levels]; i != 0; --i, ++at) k = FoldWords(k, ((flat[*at] >> 12) & 0xFF) == 0, 4);
        if (fetch_sgpr >= 0) k = FoldWords(k, Pair(user_data + fetch_sgpr), 2);
        for (u32 i = counts[Attributes]; i != 0; --i, at += 2) {
            const u64 table = Pair(user_data + at[0]) & 0xFFFFFFFFFFFFull;
            if (table == 0) return false;
            k = FoldBuffer<false>(k, reinterpret_cast<const u32*>(table) + at[1]);
        }
        if (odd) [[unlikely]] {
            k = odd->Key(k, flat, pgm_base);
        }
        key = k;
        return true;
    }

    /// PERF-SGT-490: whether every T# and S# of the stage is in the block, so that Pictures() tells them all.
    bool HasPictures() const {
        return has_pictures;
    }
    /// What the stage's T#s and S#s are in these flattened words, addresses and all. `identity`: the stage's
    /// (Shader::Info); `moving`: see StageContents.
    StageContents Pictures(const u32* flat, u64 identity, u64 moving) const {
        const u16* at = Words() + size_t(counts[Tables]) * 2 +
                        (size_t(counts[Eights]) + counts[Fours] + counts[Twos] + counts[Ones]) * 3 + counts[Buffers] +
                        size_t(counts[Pointers]) * 2 + size_t(counts[Pieces]) * 12;
        // FIX-SGT-495: the identity, a counter, and `moving` as the two factors. Xored into one another they made two
        // stages begin alike, and one was bound from the other's record.
        u64 all = FoldWords(11, identity, moving), moves = 12;
        u32 moved = 0;
        for (u32 i = u32(counts[Images]) + counts[PlainImages]; i != 0; --i, at += 3) {
            const u32* const words = flat + at[0];
            if (at[1] < 64 && (moving >> at[1] & 1) != 0) [[unlikely]] {
                // (With its place among those that move: the recorder finds them in that order.)
                const u32 before = static_cast<u32>(std::popcount(moving & ((u64{1} << at[1]) - 1)));
                moves = FoldWords(FoldWords(moves, Pair(words), Pair(words + 2)), Pair(words + 4), Pair(words + 6));
                moves = FoldWords(moves, u64(at[2]) | u64(before) << 16, 13);
                ++moved;
            } else {
                all = FoldWords(FoldWords(all, Pair(words), Pair(words + 2)), Pair(words + 4), Pair(words + 6));
            }
        }
        for (u32 i = counts[Samplers]; i != 0; --i, ++at) all = FoldWords(all, Pair(flat + *at), Pair(flat + *at + 2));
        for (u32 i = counts[LevelSamplers]; i != 0; --i, at += 2) {
            all = FoldSampler(all, flat + at[0], ((flat[at[1]] >> 12) & 0xFF) == 0 ? 1 : 2);
        }
        for (u32 i = counts[Levels]; i != 0; --i, ++at) all = FoldWords(all, ((flat[*at] >> 12) & 0xFF) == 0, 4);
        if (moved != static_cast<u32>(std::popcount(moving))) { // one of them is the program's own: known for this stage
            moves = FoldWords(moves, identity, moving);
        }
        return {.pictures = all != 0 ? all : 1, .moves = moving == 0 ? 0 : moves != 0 ? moves : 1, .moving = moving};
    }

    /// PERF-SGT-491: how many vertex attributes the stage has if their V#s lie behind one another in one table (0: not
    /// so), and where the first is. Guest memory: in a guarded read.
    static constexpr u32 MaxVertexRun = 24;
    u32 VertexRun() const {
        return vertex_run;
    }
    const u32* VertexTable(const u32* user_data) const {
        const u16* const at = Words() + words - size_t(counts[Attributes]) * 2; // the last list
        return reinterpret_cast<const u32*>(Pair(user_data + at[0]) & 0xFFFFFFFFFFFFull) + at[1];
    }

    /// The same block for the same work, whichever program it was made from.
    bool SameAs(const StagePlan& other) const {
        return !odd && !other.odd && words == other.words && flat_dwords == other.flat_dwords &&
               user_dwords == other.user_dwords && fetch_sgpr == other.fetch_sgpr && counts == other.counts &&
               has_pictures == other.has_pictures &&
               std::memcmp(Words(), other.Words(), words * sizeof(u16)) == 0;
    }
    u64 ContentHash() const {
        const u64 head = XXH3_64bits_withSeed(counts.data(), sizeof(counts),
                                              u64(flat_dwords) | u64(user_dwords) << 16 | u64(u8(fetch_sgpr)) << 24);
        return XXH3_64bits_withSeed(Words(), words * sizeof(u16), head);
    }

private:
    enum List : u32 {
        Tables,        ///< the table its address is in, the word there
        Eights,        ///< (and the next three) table, word, place in the flattened words
        Fours,
        Twos,
        Ones,
        Buffers,       ///< a V#'s place
        Pointers,      ///< a scalar memory pointer's two words' places
        Pieces,        ///< a V#'s four words' places (NoPlace: the program holds it), those the program holds
        Images,        ///< a T#'s place, its number among the stage's pictures, how it is read (HowRead)
        PlainImages,   ///< the same for a T# taken as it is (an FMask's: no picture; a cube map's)
        Samplers,      ///< an S#'s place
        LevelSamplers, ///< an S#'s place and that of the T# word that says how many levels there are
        Levels,        ///< that word's place, for an S# the program holds itself
        Attributes,    ///< the register of the table's address, the word there
        Lists
    };
    static constexpr std::array<u32, Lists> EntryWords{2, 3, 3, 3, 3, 1, 2, 12, 3, 3, 1, 2, 1, 2};
    static constexpr u32 NoPicture = 0xFFFF;
    static constexpr u32 NoPlace = 0xFFFF; ///< (past every flattened word: FlatDwords() is no more than that)

    StagePlan() = default;
    ~StagePlan() = default;

    u16* Words() {
        return reinterpret_cast<u16*>(this + 1);
    }
    const u16* Words() const {
        return reinterpret_cast<const u16*>(this + 1);
    }
    template <typename T>
    static bool InOnePiece(const Shader::SharpFetch<T>& fetch) {
        return fetch.summary == Shader::SharpFetch<T>::Summary::SingleLoad;
    }
    template <typename T>
    static bool InPieces(const Shader::SharpFetch<T>& fetch) {
        return fetch.summary == Shader::SharpFetch<T>::Summary::MultiLoad;
    }
    /// Whether none of its first `words` words is loaded: the program holds them, or it has no descriptor.
    template <typename T>
    static bool IsGiven(const Shader::SharpFetch<T>& fetch, u32 words) {
        return fetch.summary == Shader::SharpFetch<T>::Summary::Invalid ||
               (InPieces(fetch) && (fetch.load_mask & ((1u << words) - 1)) == 0);
    }
    /// All that a picture's memo depends on besides its T# (TextureMemoFlags, ImageResource::GetSharp).
    static u32 HowRead(const Shader::ImageResource& desc) {
        using PostOp = Shader::SharpFetchPostOp;
        return u32(desc.is_array) | u32(desc.is_depth) << 1 | (u32(desc.mip_fallback_mode) & 7) << 2 |
               u32(desc.constant_mip_index) << 5 | u32(desc.post_op == PostOp::NativeCubeSampling) << 13 |
               u32(desc.post_op == PostOp::ConvertCubeTo2DArray) << 14 | u32(desc.is_written) << 15;
    }
    static u64 Pair(const u32* words) {
        u64 pair;
        std::memcpy(&pair, words, sizeof(pair));
        return pair;
    }

    /// As MixBuffer (vk_rasterizer_seen.cpp): a V# without address and record count, whether it has no address
    /// and whether it is bound past the GPU's memory. Checked: what is no V# counts as the null one (GetSharp).
    template <bool Checked>
    static u64 FoldBuffer(u64 key, const u32* words) {
        constexpr u64 Limit = 1ull << 40;
        const u64 low = Pair(words), high = Pair(words + 2);
        const u64 base = low & (Limit - 1), stride = (low >> 48) & 0x3FFF, records = static_cast<u32>(high);
        const u64 size = stride == 0 ? records : stride * records;
        const u64 none = base == 0;
        const u64 past = records != 0 && (none || (records != 0xFFFFFFFF && base + size > Limit));
        const u64 is_buffer = Checked ? u64(high >> 62 == 0) : 1; // the type: zero for a V#
        const u64 mask = u64{0} - is_buffer;
        return FoldWords(key, ((low & ~(Limit - 1)) | none | past << 1) & mask, high & 0xFFFFFFFF00000000ull & mask);
    }
    /// As MixImage: a T# without its address, and whether it has one. Checked: what is no T# counts as the
    /// null one.
    template <bool Checked>
    static u64 FoldImage(u64 key, const u32* words) {
        constexpr u64 Base = (1ull << 38) - 1;
        const u64 w0 = Pair(words), w1 = Pair(words + 2), w2 = Pair(words + 4), w3 = Pair(words + 6);
        const u64 mask = Checked ? u64{0} - (w1 >> 63) : ~u64{0}; // the type's top bit: set for a T#
        key = FoldWords(key, ((w0 & ~Base) | u64((w0 & Base) != 0)) & mask, w1 & mask);
        return FoldWords(key, w2 & mask, w3 & mask);
    }
    static u64 FoldSampler(u64 key, const u32* words, u64 levels) {
        return FoldWords(FoldWords(key, levels, 3), Pair(words), Pair(words + 2));
    }

    /// Descriptors of several pieces or with an address made at run time: read as the check reads them.
    struct Odd {
        std::vector<Shader::BufferResource> buffers;
        std::vector<Shader::ImageResource> images;
        std::vector<Shader::FMaskResource> fmasks;
        std::vector<Shader::SamplerResource> samplers;

        u64 Key(u64 key, const u32* flat, VAddr pgm_base) const {
            struct View {
                struct Words {
                    const u32* words;
                    const u32* data() const noexcept {
                        return words;
                    }
                    u32 operator[](size_t i) const noexcept {
                        return words[i];
                    }
                } flattened_ud_buf;
                VAddr pgm_base;
            } const view{{flat}, pgm_base};
            const auto words = [](const auto& sharp) {
                std::array<u32, sizeof(sharp) / sizeof(u32)> out;
                std::memcpy(out.data(), &sharp, sizeof(sharp));
                return out;
            };
            for (const auto& desc : buffers) key = FoldBuffer<false>(key, words(desc.GetSharp(view)).data());
            for (const auto& desc : images) key = FoldImage<false>(key, words(desc.GetSharp(view)).data());
            for (const auto& desc : fmasks) key = FoldImage<false>(key, words(desc.GetSharp(view)).data());
            for (const auto& desc : samplers) key = FoldSampler(key, words(desc.GetSharp(view)).data(), 0);
            return key;
        }
    };

    std::array<u16, Lists> counts{};
    u32 words{};
    u16 flat_dwords{};
    u8 user_dwords{};
    s8 fetch_sgpr{-1};
    u8 odd_kinds{};
    bool has_pictures{};
    u8 vertex_run{};
    std::unique_ptr<const Odd> odd;
    // The lists' words follow.
};
static_assert(sizeof(StagePlan) == 64);

} // namespace Vulkan
