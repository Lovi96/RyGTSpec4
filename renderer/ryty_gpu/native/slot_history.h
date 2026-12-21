// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

namespace Native {

/// PERF-GT7-421: what was looked up in a table after what. A frame's draws bind nearly the same things in nearly
/// the same order as the one before, so the entries due next can be asked for before the lookup that needs
/// them. A guess only: nothing is decided by it. One thread.
template <std::uint32_t TableSlots>
class SlotHistory {
public:
    static constexpr std::uint32_t Kept = 1u << 16; ///< more than two frames' (the mirrors come every other)

    /// `slot` is looked up now.
    void Seen(std::uint32_t slot) noexcept {
        std::uint32_t at = next;
        for (std::uint32_t ahead = 0;; ++ahead) {
            if (kept[(next + ahead) % Kept] == slot) {
                at = next + ahead;
                break;
            }
            if (ahead == 5) {
                at = last_at[slot]; // elsewhere: where it was last
                break;
            }
        }
        next = at + 1;
        kept[write % Kept] = slot;
        last_at[slot] = write++;
    }
    /// The slot expected `ahead` lookups after the next.
    std::uint32_t Expected(std::uint32_t ahead) const noexcept {
        return kept[(next + ahead) % Kept];
    }

private:
    std::array<std::uint32_t, Kept> kept{};
    std::array<std::uint32_t, TableSlots> last_at{};
    std::uint32_t next = 0, write = 0;
};

} // namespace Native
