// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace Native {

/// PERF-SGT-472: by 16 KiB page of guest memory, the last frame GPU work wrote it. Any thread writes
/// and reads it, without a lock. A page's place follows from its number and lies beside its
/// neighbours': a cache line covers 1 MB of guest memory. 64 MB share a block of 16 KB, made when
/// something in them is first written and kept for the process's life.
class GpuWritePages {
public:
    static constexpr std::uint32_t PageBits = 14, BlockBits = 12, AddressBits = 40;
    static constexpr std::uint64_t Limit = std::uint64_t{1} << AddressBits;

    static bool Covers(std::uint64_t address, std::uint64_t size) {
        return address < Limit && size <= Limit - address;
    }

    /// Only raised: of two frames noted for a page the later one stays.
    void Note(std::uint64_t address, std::uint64_t size, std::uint64_t frame) {
        if (size == 0 || !Covers(address, size)) return;
        const std::uint32_t stamp = std::uint32_t(frame + 1); // (0: never written)
        const std::uint64_t last = (address + size - 1) >> PageBits;
        for (std::uint64_t page = address >> PageBits; page <= last;) {
            Block& block = At(page >> BlockBits);
            const std::uint64_t stop = std::min(last, page | (BlockPages - 1));
            for (; page <= stop; ++page) {
                auto& place = block[page & (BlockPages - 1)];
                std::uint32_t seen = place.load(std::memory_order_relaxed);
                while (seen < stamp && !place.compare_exchange_weak(seen, stamp)) {
                }
            }
        }
    }

    /// Whether a page of the range was written in `frame`, one of the `frames` before it, or later.
    bool WroteLately(std::uint64_t address, std::uint64_t size, std::uint64_t frame,
                     std::uint64_t frames) const {
        if (address >= Limit) return false;
        size = std::min(std::max<std::uint64_t>(size, 1), Limit - address);
        const std::uint64_t last = (address + size - 1) >> PageBits;
        for (std::uint64_t page = address >> PageBits; page <= last;) {
            const std::uint64_t stop = std::min(last, page | (BlockPages - 1));
            const Block* const block = blocks[page >> BlockBits].load(std::memory_order_acquire);
            if (!block) {
                page = stop + 1;
                continue;
            }
            for (; page <= stop; ++page) {
                const std::uint64_t stamp = (*block)[page & (BlockPages - 1)].load();
                if (stamp != 0 && stamp + frames > frame) return true; // (a stamp is its frame + 1)
            }
        }
        return false;
    }

private:
    static constexpr std::uint64_t BlockPages = std::uint64_t{1} << BlockBits;
    using Block = std::array<std::atomic<std::uint32_t>, BlockPages>;

    Block& At(std::uint64_t index) {
        auto& slot = blocks[index];
        Block* block = slot.load(std::memory_order_acquire);
        if (!block) {
            Block* const made = new Block{};
            if (slot.compare_exchange_strong(block, made, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                block = made;
            } else {
                delete made; // another thread's came first
            }
        }
        return *block;
    }

    std::array<std::atomic<Block*>, std::uint64_t{1} << (AddressBits - PageBits - BlockBits)> blocks{};
};

} // namespace Native
