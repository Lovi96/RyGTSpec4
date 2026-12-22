#pragma once

#include <memory>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <unordered_set>
#include <utility>
#include "common/fast_hash.h"

namespace Vulkan {
template <typename Pipeline>
bool PipelineOwnerMatches(const Pipeline* pipeline, const std::shared_ptr<const void>& owner) {
    return pipeline && owner.get() == pipeline;
}

// Recorder-owned: a list holds one reference per distinct pipeline. A completed
// splice transfers those references to the GPU retirement tick.
class PipelineOwnerRetirement {
public:
    void Hold(const std::shared_ptr<const void>& owner) {
        if (!owner) return;
        if (last == owner.get()) return;
        // PERF-GT7-721 (SHADGT_OWNER_TABLE=0: off): the set made a node for every pipeline of every list.
        static const bool table = [] {
            const char* const env = std::getenv("SHADGT_OWNER_TABLE");
            return !(env && env[0] == '0');
        }();
        if (table) {
            if ((active.size() + 1) * 2 > held.size()) GrowTable();
            Held& place = held[PlaceOf(owner.get())];
            if (place.list != list) {
                active.push_back(owner);
                place = {owner.get(), list};
            }
            last = owner.get();
            return;
        }
        auto [it, inserted] = identities.insert(owner.get());
        if (inserted) {
            try { active.push_back(owner); }
            catch (...) { identities.erase(it); throw; }
        }
        last = owner.get();
    }
    void Retire(std::uint64_t tick) {
        pending.reserve(pending.size() + active.size());
        for (auto& owner : active) pending.emplace_back(tick, std::move(owner));
        active.clear();
        identities.clear();
        ++list; // empties the table
        last = nullptr;
    }
    template <typename Release>
    void Collect(std::uint64_t completed, Release release) {
        std::vector<std::shared_ptr<const void>> completed_owners;
        const auto count = std::count_if(pending.begin(), pending.end(),
            [completed](const auto& entry) { return entry.first <= completed && entry.second; });
        if (!count) return;
        completed_owners.reserve(static_cast<std::size_t>(count));
        for (auto& entry : pending) {
            if (entry.first <= completed && entry.second) {
                completed_owners.push_back(std::move(entry.second));
            }
        }
        std::erase_if(pending, [](const auto& entry) { return !entry.second; });
        release(std::move(completed_owners));
    }
    void ClearAfterGpuIdle() { active.clear(); pending.clear(); identities.clear(); ++list; last = nullptr; }
private:
    // PERF-GT7-721: a place counts only for the list that filled it. At most half of them are filled.
    struct Held {
        const void* owner{};
        std::uint64_t list{};
    };
    /// Where the pipeline is, or the free place where it goes.
    std::size_t PlaceOf(const void* owner) const {
        std::size_t at = Common::PointerHash{}(owner) & (held.size() - 1);
        while (held[at].list == list && held[at].owner != owner) at = (at + 1) & (held.size() - 1);
        return at;
    }
    void GrowTable() {
        std::vector<Held> larger(std::max<std::size_t>(512, held.size() * 2));
        held.swap(larger);
        for (const auto& owner : active) held[PlaceOf(owner.get())] = {owner.get(), list};
    }
    std::vector<Held> held;
    std::uint64_t list = 1;
    std::vector<std::shared_ptr<const void>> active;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> pending;
    std::unordered_set<const void*> identities;
    const void* last{};
};
} // namespace Vulkan
