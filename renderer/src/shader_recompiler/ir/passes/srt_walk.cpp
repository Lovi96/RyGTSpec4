// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <initializer_list>

#include "shader_recompiler/ir/passes/srt_walk.h"

namespace Shader {
namespace {

// The generator's instructions (flatten_extended_userdata_pass.cpp: GenerateSrtProgram, VisitPointer). A memory
// operand is a ModRM byte, whose low six bits name the registers, and a displacement of 0, 1 or 4 bytes.
constexpr std::initializer_list<u8> Start{0x49, 0x89, 0xD3};   // mov r11, rdx
constexpr std::initializer_list<u8> Enter{0x57, 0x48, 0x8B};   // push rdi; mov rdi, [rdi + at]
constexpr u8 EnterOperand = 0x3F;
constexpr std::initializer_list<u8> Address{0x49, 0xBA, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00,
                                            0x4C, 0x21, 0xD7}; // mov r10, 0xFFFFFFFFFFFF; and rdi, r10
constexpr std::initializer_list<u8> Source{0x48, 0x8D};        // lea rcx, [rdi + at]
constexpr u8 SourceOperand = 0x0F;
constexpr std::initializer_list<u8> Load{0x44, 0x8B};          // mov r10d, [rdi + at]
constexpr u8 LoadOperand = 0x17;
constexpr std::initializer_list<u8> Store{0x44, 0x89};         // mov [rsi + to * 4], r10d
constexpr u8 StoreOperand = 0x16;
constexpr std::initializer_list<u8> StoreSource{0x49, 0x89};   // mov [r11 + to * 8], rcx
constexpr u8 StoreSourceOperand = 0x0B;
constexpr std::initializer_list<u8> Leave{0x5F};               // pop rdi
constexpr std::initializer_list<u8> End{0xC3};                 // ret

struct Reader {
    std::span<const u8> code;
    size_t at = 0;

    bool Take(std::initializer_list<u8> bytes) {
        if (code.size() - at < bytes.size() || !std::equal(bytes.begin(), bytes.end(), code.begin() + at)) {
            return false;
        }
        at += bytes.size();
        return true;
    }
    /// A memory operand with these registers; its displacement in units of `size` bytes.
    bool Operand(u8 registers, u32 size, u16& units) {
        if (at >= code.size() || (code[at] & 0x3F) != registers) {
            return false;
        }
        const u32 mode = code[at++] >> 6;
        s32 displacement = 0;
        if (mode == 1 && at < code.size()) {
            displacement = static_cast<s8>(code[at++]);
        } else if (mode == 2 && code.size() - at >= sizeof(displacement)) {
            std::memcpy(&displacement, code.data() + at, sizeof(displacement));
            at += sizeof(displacement);
        } else if (mode != 0) {
            return false;
        }
        if (displacement < 0 || displacement % s32(size) != 0 || displacement / s32(size) > 0xFFFF) {
            return false;
        }
        units = static_cast<u16>(displacement / s32(size));
        return true;
    }
};

struct Writer {
    std::vector<u8> code;

    void Put(std::initializer_list<u8> bytes) {
        code.insert(code.end(), bytes.begin(), bytes.end());
    }
    void Operand(u8 registers, u32 displacement) {
        if (displacement == 0) {
            code.push_back(registers);
        } else if (displacement <= 127) {
            code.push_back(u8(0x40 | registers));
            code.push_back(static_cast<u8>(displacement));
        } else {
            code.push_back(u8(0x80 | registers));
            for (u32 i = 0; i < 4; ++i) {
                code.push_back(static_cast<u8>(displacement >> (i * 8)));
            }
        }
    }
};

} // Anonymous namespace

std::vector<u8> WriteSrtWalker(const SrtWalk& walk) {
    Writer out;
    out.code.reserve(64 + walk.reads.size() * 28);
    out.Put(Start);
    std::vector<u16> inside{0}; // the tables the walker is in, the innermost last
    size_t next = 0;
    for (u16 table = 1; table < walk.tables.size(); ++table) {
        while (inside.back() != walk.tables[table].from) {
            if (inside.size() == 1) {
                return {};
            }
            out.Put(Leave);
            inside.pop_back();
        }
        out.Put(Enter);
        out.Operand(EnterOperand, walk.tables[table].dword * 4u);
        out.Put(Address);
        inside.push_back(table);
        for (; next < walk.reads.size() && walk.reads[next].table == table; ++next) {
            const auto& read = walk.reads[next];
            out.Put(Source);
            out.Operand(SourceOperand, read.dword * 4u);
            out.Put(Load);
            out.Operand(LoadOperand, read.dword * 4u);
            out.Put(Store);
            out.Operand(StoreOperand, read.to * 4u);
            out.Put(StoreSource);
            out.Operand(StoreSourceOperand, read.to * 8u);
        }
    }
    if (next != walk.reads.size()) {
        return {};
    }
    for (; inside.size() > 1; inside.pop_back()) {
        out.Put(Leave);
    }
    out.Put(End);
    return std::move(out.code);
}

std::optional<SrtWalk> ReadSrtWalker(std::span<const u8> code) {
    Reader in{code};
    SrtWalk walk;
    std::vector<u16> inside{0};
    if (!in.Take(Start)) {
        return std::nullopt;
    }
    while (!in.Take(End)) {
        if (in.Take(Enter)) {
            u16 at;
            if (walk.tables.size() == SrtWalk::MaxTables || !in.Operand(EnterOperand, 4, at) || !in.Take(Address)) {
                return std::nullopt;
            }
            walk.tables.push_back({inside.back(), at});
            inside.push_back(static_cast<u16>(walk.tables.size() - 1));
        } else if (in.Take(Leave)) {
            if (inside.size() == 1) {
                return std::nullopt;
            }
            inside.pop_back();
        } else {
            u16 source, load, to, source_to;
            if (!in.Take(Source) || !in.Operand(SourceOperand, 4, source) || !in.Take(Load) ||
                !in.Operand(LoadOperand, 4, load) || !in.Take(Store) || !in.Operand(StoreOperand, 4, to) ||
                !in.Take(StoreSource) || !in.Operand(StoreSourceOperand, 8, source_to) || load != source ||
                source_to != to) {
                return std::nullopt;
            }
            walk.reads.push_back({inside.back(), load, to});
        }
    }
    const auto again = WriteSrtWalker(walk);
    if (!std::ranges::equal(again, code)) {
        return std::nullopt;
    }
    return walk;
}

} // namespace Shader
