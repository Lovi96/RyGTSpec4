// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

// PERF-SGT-441: the shader store's translations (.spv) and their shader info (.meta) are kept as
// one zstd frame each. GT7's store held 24 GB in 417,000 such files (SPIR-V of ~100 KB each);
// zstd at level 3 makes them about 3.7x (.spv) and 2.9x (.meta) smaller and reads back at several
// hundred MB/s. A file is a plain zstd frame (the `zstd` tool reads it). A blob written before,
// raw, is read as it is: raw SPIR-V starts 03 02 23 07 and a raw .meta with its small version
// number, never with the zstd magic 28 B5 2F FD. Pipeline keys (.key) stay raw.
namespace Storage::Codec {

inline constexpr std::uint32_t FrameMagic = 0xFD2FB528u;
/// No stored blob comes near this; a frame claiming more is refused (a torn or foreign file).
inline constexpr std::size_t MaxBlobSize = 256u << 20;

[[nodiscard]] inline bool IsCompressed(std::span<const std::uint8_t> bytes) {
    std::uint32_t magic{};
    if (bytes.size() < sizeof(magic)) return false;
    std::memcpy(&magic, bytes.data(), sizeof(magic));
    return magic == FrameMagic;
}

/// SHADGT_STORE_ZSTD_LEVEL: the level new blobs are written at (default 3; 0 writes them raw, as
/// before, for a store a build without PERF-SGT-441 must read too).
[[nodiscard]] int WriteLevel();

/// One zstd frame holding `bytes` (with its size). Empty on failure.
[[nodiscard]] std::vector<std::uint8_t> Compress(std::span<const std::uint8_t> bytes, int level);

/// The blob a frame holds into `out`. False (out cleared) for a torn frame, a frame without its
/// size, or one above MaxBlobSize.
[[nodiscard]] bool Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out);

/// A stored blob as its readers want it: a frame is decompressed in place, a raw blob is left as
/// it is. False (v cleared) for a frame that can't be read or whose size doesn't fit T.
template <typename T>
[[nodiscard]] bool Decode(std::vector<T>& v) {
    const std::span<const std::uint8_t> bytes{reinterpret_cast<const std::uint8_t*>(v.data()),
                                              v.size() * sizeof(T)};
    if (!IsCompressed(bytes)) return true;
    std::vector<std::uint8_t> plain;
    if (!Decompress(bytes, plain) || plain.size() % sizeof(T) != 0) {
        v.clear();
        return false;
    }
    if constexpr (sizeof(T) == 1) {
        v.assign(plain.begin(), plain.end());
    } else {
        v.resize(plain.size() / sizeof(T));
        if (!plain.empty()) std::memcpy(v.data(), plain.data(), plain.size());
    }
    return true;
}

/// PERF-SGT-443: a zstd dictionary, for blobs too small to compress alone that are much like each
/// other (the driver cache's chunks: 1.04x alone, 1.34x with one). A frame names its dictionary's
/// id; the dictionary is needed to read it back. Safe from several threads at once.
class Dictionary {
public:
    /// Null when `bytes` isn't a zstd dictionary.
    static std::shared_ptr<const Dictionary> Make(std::span<const std::uint8_t> bytes, int level);
    ~Dictionary();
    Dictionary(const Dictionary&) = delete;
    Dictionary& operator=(const Dictionary&) = delete;

    [[nodiscard]] std::uint32_t Id() const { return id; }
    [[nodiscard]] const std::vector<std::uint8_t>& Bytes() const { return bytes; }
    /// One frame naming this dictionary. Empty on failure.
    [[nodiscard]] std::vector<std::uint8_t> Compress(std::span<const std::uint8_t> data) const;
    /// As Codec::Decompress, for a frame made with this dictionary.
    [[nodiscard]] bool Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out) const;

private:
    Dictionary() = default;
    std::vector<std::uint8_t> bytes;
    std::uint32_t id{};
    void* cdict{};
    void* ddict{};
};

/// A dictionary of about `size` bytes trained on `samples`. Empty when training fails (too few
/// or too small samples).
[[nodiscard]] std::vector<std::uint8_t> TrainDictionary(const std::vector<std::vector<std::uint8_t>>& samples,
                                                        std::size_t size);

/// The dictionary id a frame names (0: none, or not a frame).
[[nodiscard]] std::uint32_t FrameDictionaryId(std::span<const std::uint8_t> frame);

/// Raw bytes as stored: a frame at `level` (raw when level is 0 or compression fails).
template <typename T>
[[nodiscard]] std::vector<std::uint8_t> Encode(const std::vector<T>& v, int level) {
    const std::span<const std::uint8_t> bytes{reinterpret_cast<const std::uint8_t*>(v.data()),
                                              v.size() * sizeof(T)};
    if (level > 0 && !bytes.empty()) {
        if (auto frame = Compress(bytes, level); !frame.empty()) return frame;
    }
    return {bytes.begin(), bytes.end()};
}

} // namespace Storage::Codec
