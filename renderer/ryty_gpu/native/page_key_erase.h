// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace Native {

/// How many multiples of `step` lie in [first, end), `first` being one of them.
constexpr std::uint64_t KeysIn(std::uint64_t first, std::uint64_t end, std::uint64_t step) {
    return end > first ? (end - first + step - 1) / step : 0;
}

/// PERF-SGT-334: erases the keys in [first, end) from a hash table whose keys are all multiples
/// of `step` (page or chunk addresses), `first` being one of them, and returns how many went.
/// A range with fewer possible keys than the table holds is erased key by key; only a larger one
/// walks the table. Walking it for every range made an unmap cost as much as the table is big:
/// GT7 frees thousands of ranges when a race session ends, and each walked up to a million
/// recently written pages.
template <class Table>
std::size_t EraseKeysIn(Table& table, std::uint64_t first, std::uint64_t end, std::uint64_t step) {
    const std::uint64_t keys = KeysIn(first, end, step);
    if (keys == 0 || table.empty()) {
        return 0;
    }
    std::size_t erased = 0;
    std::uint64_t walk = table.size();
    if constexpr (requires { table.begin().key(); }) {
        walk = std::max<std::uint64_t>(walk, table.bucket_count() / 8); // PERF-GT7-721: tsl's walk every place
    }
    if (keys < walk) {
        for (std::uint64_t n = 0; n < keys; ++n) {
            erased += table.erase(first + n * step);
        }
        return erased;
    }
    for (auto it = table.begin(); it != table.end();) {
        const auto& entry = *it;
        const std::uint64_t key = [&]() -> std::uint64_t {
            if constexpr (requires { entry.first; }) {
                return entry.first;
            } else {
                return entry;
            }
        }();
        if (key >= first && key < end) {
            it = table.erase(it);
            ++erased;
        } else {
            ++it;
        }
    }
    return erased;
}

} // namespace Native
