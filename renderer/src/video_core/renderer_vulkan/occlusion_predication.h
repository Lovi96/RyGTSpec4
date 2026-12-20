// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Vulkan {

// FIX-SGT-314: the guest's occlusion queries and the predication on their results.
//
// A GNM occlusion query is a pair of ZPASS_DONE events around draws: the begin writes the pixel
// counters at the address of the query's result block, the end at that address + 8 (one pair per
// render backend, 16 bytes apart). SET_PREDICATION (operation ZPASS) later names the block: the
// command processor sums end - begin over the pairs and runs the next draws only if the count is
// (or, with the other action, is not) zero. GT Sport tests each headlight's glare this way: a
// point drawn against the scene's depth inside a query, then the glare drawn under predication on
// its count, so a glare behind a car is not drawn. The renderer ignored the predication and wrote
// made-up counts, so every glare was drawn, through the cars in front.
//
// The renderer counts with Vulkan occlusion queries and draws predicated draws with conditional
// rendering. Each guest query gets a slot: a Vulkan query around its draw and a 32-bit word that
// a flush, outside a render pass, fills with the count (or a known value). This class keeps the
// slots' states, without Vulkan.
class OcclusionQueryBook {
public:
    static constexpr std::uint32_t NoSlot = ~0u;

    /// What a flush writes into a slot's word.
    enum class Fill : std::uint8_t {
        Query,   ///< the Vulkan query's count
        Visible, ///< not known: 1, drawn as before. A query without a counted draw is not known
                 ///< either: its draw may have been skipped (no pipeline yet), and a glare is
                 ///< better drawn through a car than missing.
    };
    struct Flush {
        std::uint32_t slot;
        Fill fill;
        bool reset; ///< the Vulkan query was used: reset it after the copy
    };
    /// The slot holding the result of a query, and whether its word is still to be flushed.
    struct Lookup {
        std::uint32_t slot = NoSlot;
        bool pending = false;
    };

    explicit OcclusionQueryBook(std::uint32_t capacity) : slots(capacity) {}

    std::uint32_t Capacity() const {
        return static_cast<std::uint32_t>(slots.size());
    }

    /// ZPASS_DONE writing at `address`: a query's begin (address bit 3 clear) or the end of the
    /// one begun at address - 8. One query is counted at a time, as one Vulkan occlusion query
    /// may be active: a begin before the open one's end makes that one Visible.
    void Event(std::uint64_t address) {
        if (address & 8) {
            End(address - 8);
        } else {
            Begin(address);
        }
    }

    /// A draw while a query may count it: the slot whose Vulkan query is to be active around the
    /// draw, or NoSlot. Only one draw per query has a Vulkan query (its count can be copied as
    /// is): a second one, or one that cannot be counted (`can_count` false: the pool is not
    /// reset yet), makes the query Visible.
    std::uint32_t CountDraw(bool can_count) {
        if (open == NoSlot) {
            return NoSlot;
        }
        Slot& slot = slots[open];
        if (!can_count || slot.draws != 0 || slot.visible) {
            slot.visible = true;
            return NoSlot;
        }
        slot.draws = 1;
        slot.query_used = true;
        return open;
    }

    /// The open query cannot know its count (a draw inside it was skipped): it is Visible.
    void Uncounted() {
        if (open != NoSlot) {
            slots[open].visible = true;
        }
    }

    bool IsOpen() const {
        return open != NoSlot;
    }

    Lookup Find(std::uint64_t address) const {
        const auto it = by_base.find(address);
        if (it == by_base.end()) {
            return {};
        }
        const Slot& slot = slots[it->second];
        if (slot.state == State::Ended) {
            return {it->second, true};
        }
        if (slot.state == State::Ready) {
            return {it->second, false};
        }
        return {}; // still open: its count is not known yet
    }

    bool HasPending() const {
        return !pending.empty();
    }

    /// The slots ended since the last call, in slot order; their words hold their results once
    /// the flush is recorded, and the slots may be used again after it.
    void TakePending(std::vector<Flush>& out) {
        out.clear();
        std::sort(pending.begin(), pending.end());
        for (const std::uint32_t index : pending) {
            Slot& slot = slots[index];
            const Fill fill = slot.draws && !slot.visible ? Fill::Query : Fill::Visible;
            out.push_back({index, fill, slot.query_used});
            slot.state = State::Ready;
            slot.query_used = false;
        }
        pending.clear();
    }

private:
    enum class State : std::uint8_t {
        Free,  ///< never used
        Open,  ///< begun, counting
        Ended, ///< ended, its word not flushed yet
        Ready, ///< its word holds its result; the slot may be used again
    };
    struct Slot {
        std::uint64_t base = 0;
        State state = State::Free;
        std::uint8_t draws = 0;
        bool visible = false;
        bool query_used = false;
    };

    void Begin(std::uint64_t base) {
        if (open != NoSlot) {
            slots[open].visible = true;
            Close();
        }
        // A slot not open or waiting for its flush, round robin: the oldest results go first.
        for (std::uint32_t tries = 0; tries < Capacity(); ++tries) {
            const std::uint32_t index = next;
            next = (next + 1) % Capacity();
            Slot& slot = slots[index];
            if (slot.state == State::Open || slot.state == State::Ended) {
                continue;
            }
            if (slot.state == State::Ready) {
                const auto old = by_base.find(slot.base);
                if (old != by_base.end() && old->second == index) {
                    by_base.erase(old);
                }
            }
            slot = Slot{.base = base, .state = State::Open};
            by_base[base] = index;
            open = index;
            return;
        }
        by_base.erase(base); // no slot free: its result is not known
    }

    void End(std::uint64_t base) {
        if (open != NoSlot && slots[open].base == base) {
            Close();
        }
    }

    void Close() {
        slots[open].state = State::Ended;
        pending.push_back(open);
        open = NoSlot;
    }

    std::vector<Slot> slots;
    std::unordered_map<std::uint64_t, std::uint32_t> by_base;
    std::vector<std::uint32_t> pending;
    std::uint32_t open = NoSlot;
    std::uint32_t next = 0;
};

/// FIX-SGT-314: SET_PREDICATION's second dword: the operation (bits 16-18: 0 clear, 1 ZPASS),
/// the action (bit 8: 1 draws if visible, 0 if not), the hint (bit 12) and the continue bit (31).
struct GuestPredication {
    std::uint64_t address = 0;
    std::uint32_t op = 0;
    bool draw_if_visible = false;
    bool continued = false;

    static constexpr GuestPredication Decode(std::uint32_t lo, std::uint32_t hi) {
        return GuestPredication{
            .address = (std::uint64_t(hi & 0xff) << 32) | (lo & ~0xfu),
            .op = (hi >> 16) & 7,
            .draw_if_visible = ((hi >> 8) & 1) != 0,
            .continued = (hi >> 31) != 0,
        };
    }
};

} // namespace Vulkan
