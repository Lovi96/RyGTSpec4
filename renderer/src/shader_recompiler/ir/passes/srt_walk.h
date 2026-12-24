// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "common/types.h"

namespace Shader {

/// PERF-SGT-484: what a generated SRT walker (FlattenExtendedUserdataPass) does, as data. A walker runs four
/// instructions, up to 28 bytes of code, for every word it copies, and every permutation of a program has
/// its own: in GT7 4.6 KB of code on average for 172 words in 14 runs from two or three tables.
struct SrtWalk {
    struct Table {
        u16 from;  ///< the table this one's address is read from (0: the user data registers)
        u16 dword; ///< where in it
    };
    struct Read {
        u16 table;
        u16 dword; ///< where in the table
        u16 to;    ///< its place in the flattened words
    };
    static constexpr u32 MaxTables = 16;

    std::vector<Table> tables{Table{}}; ///< the first is the user data registers themselves
    std::vector<Read> reads;            ///< in the walker's order: a table's own, then its children's
};

/// The walk a walker's code makes. Nothing for code with anything else in it: offsets computed from other
/// words, loads the fault handler patched, descriptor guards (FIX-SGT-115). The walk is written out as code
/// again and compared, so what comes back is that walker to the byte.
std::optional<SrtWalk> ReadSrtWalker(std::span<const u8> code);

/// The code the generator makes for a walk; empty when the tables are not in its order.
std::vector<u8> WriteSrtWalker(const SrtWalk& walk);

} // namespace Shader
