// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "video_core/blob_pack.h"
#include "video_core/shader_store_codec.h"

// PERF-SGT-443: the driver cache's chunks compressed with a zstd dictionary kept in their pack.
// A chunk is a piece of the driver's pipeline data (FIX-SGT-192), about 34 KB; alone it hardly
// compresses (1.04x: the driver compresses its data already), but chunks of related pipelines are
// much alike and a dictionary trained on them makes them 1.34x smaller (GT7: 15.3 GB to ~11.4 GB).
// A chunk is still read on its own. The dictionary is stored in the pack as zdict/<id>.dict; a
// chunk stored before it (or one that doesn't get smaller) stays as it was, and a frame names the
// dictionary it needs. Chunks keep their names (the hash and size of the data they hold).
namespace Storage {

class PackDictionaries {
public:
    /// The dictionaries stored in `pack`.
    explicit PackDictionaries(const BlobPack& pack);

    /// The one new chunks are compressed with (null before one is trained).
    [[nodiscard]] std::shared_ptr<const Codec::Dictionary> Current() const;
    void Add(std::shared_ptr<const Codec::Dictionary> dict);

    /// A chunk as stored, made smaller with the current dictionary when it gets smaller.
    [[nodiscard]] std::vector<std::uint8_t> Encode(std::span<const std::uint8_t> chunk) const;
    /// A stored chunk as written: a frame is decoded with its dictionary. Data that isn't such a
    /// frame, or that doesn't decode to `expected` bytes, is left as it is (a chunk stored raw
    /// that happens to begin like a frame).
    void Decode(std::vector<std::uint8_t>& data, std::size_t expected) const;

private:
    mutable std::shared_mutex mutex;
    std::map<std::uint32_t, std::shared_ptr<const Codec::Dictionary>> by_id;
    std::shared_ptr<const Codec::Dictionary> current;
};

struct CompressedChunks {
    bool trained = false;
    std::uint32_t files = 0;      // data files written again and dropped
    std::uint64_t chunks = 0;     // chunks stored compressed
    std::uint64_t bytes_before = 0, bytes_after = 0;
    bool done = false;            // every file written before the dictionary is done
};

/// Trains the pack's dictionary when it has none and holds at least `min_chunks` chunks (names
/// starting with `prefix`), then writes the data files written before it again, oldest first,
/// chunks compressed: each file's live blobs put anew (a blob changed meanwhile is left alone),
/// flushed, and the file dropped. Where it got to is kept in the pack (zdict/pass), so a stop
/// goes on at the next start.
CompressedChunks CompressPackChunks(BlobPack& pack, PackDictionaries& dicts, std::string_view prefix,
                                    std::size_t min_chunks, std::stop_token stop);

} // namespace Storage
