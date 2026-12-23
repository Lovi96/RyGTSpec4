// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <vector>

#include "common/types.h"

namespace Native {

/// FEAT-SGT-087: a small number for each picture of the registry, and by it the last generation
/// that made, dropped or reused a picture over its memory (~0: it was dropped itself). A record
/// that names pictures asks here first, before it reads any of them: a dropped one is freed.
struct PictureIds {
    static constexpr u32 Max = 16384;
    static inline std::array<std::atomic<u64>, Max> touched{};

    static u16 Take() { ///< 0: none left (such a picture is in no record)
        auto& pool = Pool();
        std::scoped_lock lock{pool.mutex};
        if (!pool.free.empty()) {
            const u16 id = pool.free.back();
            pool.free.pop_back();
            return id;
        }
        return pool.next < Max ? u16(pool.next++) : u16{0};
    }
    static void Return(u16 id) {
        auto& pool = Pool();
        std::scoped_lock lock{pool.mutex};
        pool.free.push_back(id);
    }

    /// PERF-GTS-535: a number for a picture that was made while all were taken, asked for when it is bound again.
    /// Without one every draw that reads it is bound from scratch for as long as it lives: in GT Sport, once a replay
    /// had loaded, 40% of the stages, with 12,500 numbers free again. `now` is the registry's generation: a record that
    /// names the picture that had this number before is older, for that number came back after the generation had moved
    /// on from the drop. The bind that asks is not recorded, the next one is: a change noted on the picture while it had
    /// no number came before that one. Any number of recorders may ask for the same picture at once.
    static bool Give(std::atomic<u16>& number, u64 now) {
        const u16 id = Take();
        if (id == 0) return false;
        touched[id].store(now, std::memory_order_release);
        u16 none = 0;
        if (!number.compare_exchange_strong(none, id)) Return(id); // another recorder was faster
        return true;
    }

private:
    struct FreeIds {
        std::mutex mutex;
        std::vector<u16> free;
        u32 next = 1;
    };
    static FreeIds& Pool() {
        static FreeIds* const pool = new FreeIds; // (pictures may be freed as the process ends)
        return *pool;
    }
};

} // namespace Native
