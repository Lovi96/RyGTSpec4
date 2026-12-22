#pragma once

#include <memory>
#include <algorithm>
#include <cstdint>
#include <vector>
#include <utility>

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
        if ((active.size() + 1) * 2 > held.size()) Grow();
        std::size_t at = Place(owner.get());
        while (held[at] && held[at] != owner.get()) at = (at + 1) & (held.size() - 1);
        if (!held[at]) {
            active.push_back(owner); // (first: it may throw)
            held[at] = owner.get();
        }
        last = owner.get();
    }
    void Retire(std::uint64_t tick) {
        pending.reserve(pending.size() + active.size());
        for (auto& owner : active) pending.emplace_back(tick, std::move(owner));
        active.clear();
        Forget();
    }
    /// FEAT-SGT-079 (S3): the open list's references, retired later with the tick of the submit
    /// that carried the list (RetireTaken).
    std::vector<std::shared_ptr<const void>> TakeActive() {
        std::vector<std::shared_ptr<const void>> taken = std::move(active);
        active.clear();
        Forget();
        active.reserve(taken.size() + 8); // the next list has about as many
        return taken;
    }
    void RetireTaken(std::vector<std::shared_ptr<const void>>&& owners, std::uint64_t tick) {
        pending.reserve(pending.size() + owners.size());
        for (auto& owner : owners) pending.emplace_back(tick, std::move(owner));
        owners.clear();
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
    void ClearAfterGpuIdle() { active.clear(); pending.clear(); Forget(); }
private:
    void Forget() {
        std::fill(held.begin(), held.end(), nullptr);
        last = nullptr;
    }
    std::size_t Place(const void* owner) const {
        return (reinterpret_cast<std::uintptr_t>(owner) * 0x9E3779B97F4A7C15ull >> 32) & (held.size() - 1);
    }
    void Grow() {
        std::vector<const void*> larger(held.empty() ? 128 : held.size() * 2, nullptr);
        larger.swap(held);
        for (const auto& owner : active) {
            std::size_t at = Place(owner.get());
            while (held[at]) at = (at + 1) & (held.size() - 1);
            held[at] = owner.get();
        }
    }
    std::vector<std::shared_ptr<const void>> active;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> pending;
    std::vector<const void*> held; // active's, by address (a node of a set was allocated for each before)
    const void* last{};
};
} // namespace Vulkan
