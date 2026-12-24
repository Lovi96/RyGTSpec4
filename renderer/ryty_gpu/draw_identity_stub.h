// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <vector>

/// FEAT-SGT-079 (free80, SHADGT_DRAW_TAG_SEND=4): the machine code of RyGT's draw identity stubs (RyGT's own; no game
/// code). A stub stores four values into the calling thread's TEB slots (gs-relative), then the site's number into a
/// fifth, then jumps on to the call's original target. Only r11 is used as scratch (dead at a call site: caller-saved,
/// no argument); flags are untouched (mov only). No dependency beyond the standard library, so b_identitytest builds and
/// runs this file as it is.
namespace DrawIdentityStub {

/// free100: R12 (the register at the call) and RbpR12 (qword [rbp-0x2c0], the interpreter frame slot that holds r12;
/// design note 52qw-re) for the fifth value of SHADGT_DRAW_TAG_SEND=8 and 9.
/// FEAT-GT7-821, update 1.73's frame slots: RbpModel173 [rbp-0x218], RbpItem173 [rbp-0x1d0] (the batch run's item),
/// RbpR14_173 [rbp-0x280] (the sub-view number; r14 holds it at the loop's call, but not at the last run's).
enum Src : std::uint8_t { None, R13, R14, R15, Rdx, RbpModel, R12, RbpR12, RbpModel173, RbpItem173, RbpR14_173 };

inline void Emit(std::vector<std::uint8_t>& out, std::initializer_list<std::uint8_t> bytes) {
    out.insert(out.end(), bytes);
}
inline void Emit32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(v >> (8 * i)));
}
/// mov qword ptr gs:[slot], <reg>: 65 REX.W(+R) 89 /r, ModRM 00 reg 100, SIB 25 (disp32, no base or index).
inline void StoreReg(std::vector<std::uint8_t>& out, std::uint8_t rex, std::uint8_t reg3, std::uint32_t slot) {
    Emit(out, {0x65, rex, 0x89, std::uint8_t(0x04 | reg3 << 3), 0x25});
    Emit32(out, slot);
}
/// mov qword ptr gs:[slot], imm32 (sign-extended): 65 48 C7 04 25 disp32 imm32.
inline void StoreImm(std::vector<std::uint8_t>& out, std::uint32_t slot, std::uint32_t imm) {
    Emit(out, {0x65, 0x48, 0xc7, 0x04, 0x25});
    Emit32(out, slot);
    Emit32(out, imm);
}

/// slot[0]: the site's slot, slot[1..5]: the values' (TEB offsets). RbpModel is qword [rbp-0x1d8]. free100: five values.
inline std::vector<std::uint8_t> Build(const std::array<Src, 5>& src, const std::array<std::uint32_t, 6>& slot,
                                       std::uint32_t site, std::uint64_t target) {
    std::vector<std::uint8_t> code;
    for (std::uint32_t i = 0; i < 5; ++i) {
        const std::uint32_t at = slot[1 + i];
        switch (src[i]) {
        case R13: StoreReg(code, 0x4c, 5, at); break;
        case R14: StoreReg(code, 0x4c, 6, at); break;
        case R15: StoreReg(code, 0x4c, 7, at); break;
        case Rdx: StoreReg(code, 0x48, 2, at); break;
        case R12: StoreReg(code, 0x4c, 4, at); break; // free100: 65 4C 89 24 25 disp32
        case RbpR12:
            Emit(code, {0x4c, 0x8b, 0x9d, 0x40, 0xfd, 0xff, 0xff}); // free100: mov r11, qword ptr [rbp-0x2c0]
            StoreReg(code, 0x4c, 3, at);
            break;
        case RbpModel:
            Emit(code, {0x4c, 0x8b, 0x9d, 0x28, 0xfe, 0xff, 0xff}); // mov r11, qword ptr [rbp-0x1d8]
            StoreReg(code, 0x4c, 3, at);
            break;
        case RbpModel173:
            Emit(code, {0x4c, 0x8b, 0x9d, 0xe8, 0xfd, 0xff, 0xff}); // FEAT-GT7-821: mov r11, qword ptr [rbp-0x218]
            StoreReg(code, 0x4c, 3, at);
            break;
        case RbpItem173:
            Emit(code, {0x4c, 0x8b, 0x9d, 0x30, 0xfe, 0xff, 0xff}); // mov r11, qword ptr [rbp-0x1d0]
            StoreReg(code, 0x4c, 3, at);
            break;
        case RbpR14_173:
            Emit(code, {0x4c, 0x8b, 0x9d, 0x80, 0xfd, 0xff, 0xff}); // mov r11, qword ptr [rbp-0x280]
            StoreReg(code, 0x4c, 3, at);
            break;
        case None: StoreImm(code, at, 0); break;
        }
    }
    StoreImm(code, slot[0], site);          // the site last: it is what the draw writer looks for
    Emit(code, {0xff, 0x25, 0, 0, 0, 0});    // jmp qword ptr [rip]: on to the call's own target
    for (int i = 0; i < 8; ++i) code.push_back(std::uint8_t(target >> (8 * i)));
    return code;
}

} // namespace DrawIdentityStub
