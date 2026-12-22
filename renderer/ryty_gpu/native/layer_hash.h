// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>
#include <utility>

namespace Native {
// Hashes correspond to the most recently recorded upload, not the last scan.
class LayerHashState {
public:
    template<class Hash>
    void Capture(std::uint32_t layers, std::uint64_t layer_size, Hash hash, bool whole = true) {
        if (!layers || layer_size < 256) {
            sampled.clear(); uploaded.clear(); cursor = 0;
            return;
        }
        std::vector<std::uint64_t> next;
        std::vector<std::uint64_t> next_samples;
        next.reserve(layers);
        next_samples.reserve(layers);
        for (std::uint32_t i = 0; i < layers; ++i) {
            if (whole) next.push_back(hash(i, 0, layer_size));
            std::uint64_t sample = 0;
            for (std::uint32_t p = 0; p < 4; ++p)
                sample = sample * 1099511628211ull ^ hash(i, layer_size / 4 * p, 64);
            next_samples.push_back(sample);
        }
        uploaded = std::move(next);
        sampled = std::move(next_samples);
        cursor = 0;
        ++upload_serial;
    }
    /// PERF-GTS-380: this frame's share of the whole-layer hashes, for another thread to make:
    /// fn(layer, the hash it had at the upload). Call after Changed(..., whole = false).
    template<class Fn>
    void TakeWholeShare(std::uint32_t layers, std::uint64_t layer_size, Fn fn) {
        if (!layers || layer_size < 256 || uploaded.size() != layers) return;
        const auto count = std::clamp<std::uint64_t>((4ull << 20) / layer_size, 1, layers);
        for (std::uint64_t n = 0; n < count; ++n) {
            const auto i = cursor;
            cursor = (cursor + 1) % layers;
            fn(i, uploaded[i]);
        }
    }
    /// Which upload the hashes are of (a result for an earlier one says nothing).
    std::uint64_t UploadSerial() const { return upload_serial; }
    bool Checked(std::uint64_t frame) const { return last_frame == frame; }
    template<class Hash>
    bool Changed(std::uint32_t layers, std::uint64_t layer_size, std::uint64_t frame, Hash hash,
                 bool samples, bool whole) {
        if (!layers || layer_size < 256 || last_frame == frame) return false;
        last_frame = frame;
        bool changed = false;
        if (samples) {
            const bool first = sampled.size() != layers;
            sampled.resize(layers);
            for (std::uint32_t i = 0; i < layers; ++i) {
                std::uint64_t value = 0;
                for (std::uint32_t p = 0; p < 4; ++p)
                    value = value * 1099511628211ull ^ hash(i, layer_size / 4 * p, 64);
                changed |= !first && sampled[i] != value;
                sampled[i] = value;
            }
        }
        if (whole && uploaded.size() == layers) {
            const auto count = std::clamp<std::uint64_t>((4ull << 20) / layer_size, 1, layers);
            for (std::uint64_t n = 0; n < count; ++n) {
                const auto i = cursor;
                cursor = (cursor + 1) % layers;
                changed |= hash(i, 0, layer_size) != uploaded[i];
            }
        }
        return changed;
    }
    void ClearUpload() { uploaded.clear(); cursor = 0; ++upload_serial; }
private:
    std::vector<std::uint64_t> sampled, uploaded;
    std::uint64_t last_frame = UINT64_MAX;
    std::uint64_t upload_serial = 0;
    std::uint32_t cursor = 0;
};

// PERF-GTS-452: a texture's layer hashes and the result of the check a background thread ran.
// Shared with that check, so an entry evicted meanwhile leaves it valid. The mutex guards
// state; Capture (an upload) bumps generation, and a check begun before it is dropped.
struct LayerHashShared {
    std::mutex mutex;
    LayerHashState state;
    std::atomic<bool> busy{false};
    std::atomic<bool> changed{false};
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::uint64_t> checked_frame{UINT64_MAX};
    /// FEAT-SGT-079 (S8): the sequencer found a hash-only upload candidate of the picture due (no
    /// bytes to record); its next use marks it stale again. Here, so the sequencer never touches
    /// the entry and no level allocates more.
    std::atomic<bool> s8_restale{false};
};
}
