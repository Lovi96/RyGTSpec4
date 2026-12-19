// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <random>

#include "video_core/pack_dictionary.h"

namespace Storage {

namespace {

constexpr std::string_view DictPrefix = "zdict/";
constexpr std::string_view PassName = "zdict/pass";
constexpr int Level = 6;
constexpr std::size_t DictSize = 112640;
constexpr std::size_t Samples = 4000;

std::string DictName(std::uint32_t id) {
    char name[32];
    std::snprintf(name, sizeof(name), "zdict/%08x.dict", id);
    return name;
}

// "<first file after the pass> <next file to do>"
bool ReadPass(const BlobPack& pack, std::uint32_t& end, std::uint32_t& next) {
    std::vector<std::uint8_t> text;
    if (!pack.Get(PassName, text)) return false;
    text.push_back(0);
    unsigned e = 0, n = 0;
    if (std::sscanf(reinterpret_cast<const char*>(text.data()), "%u %u", &e, &n) != 2) return false;
    end = e;
    next = n;
    return true;
}

bool WritePass(BlobPack& pack, std::uint32_t end, std::uint32_t next) {
    char text[32];
    const int size = std::snprintf(text, sizeof(text), "%u %u\n", end, next);
    return pack.Put(PassName, std::span{reinterpret_cast<const std::uint8_t*>(text), std::size_t(size)});
}

} // namespace

PackDictionaries::PackDictionaries(const BlobPack& pack) {
    for (const auto& blob : pack.List([](std::string_view n) {
             return n.starts_with(DictPrefix) && n.ends_with(".dict");
         })) {
        std::vector<std::uint8_t> bytes;
        if (!pack.Get(blob.name, bytes)) continue;
        if (auto dict = Codec::Dictionary::Make(bytes, Level)) Add(std::move(dict));
    }
}

std::shared_ptr<const Codec::Dictionary> PackDictionaries::Current() const {
    std::shared_lock lock{mutex};
    return current;
}

void PackDictionaries::Add(std::shared_ptr<const Codec::Dictionary> dict) {
    if (!dict) return;
    std::unique_lock lock{mutex};
    by_id[dict->Id()] = dict;
    if (!current || dict->Id() > current->Id()) current = std::move(dict);
}

std::vector<std::uint8_t> PackDictionaries::Encode(std::span<const std::uint8_t> chunk) const {
    if (const auto dict = Current()) {
        auto frame = dict->Compress(chunk);
        if (!frame.empty() && frame.size() < chunk.size()) return frame;
    }
    return {chunk.begin(), chunk.end()};
}

void PackDictionaries::Decode(std::vector<std::uint8_t>& data, std::size_t expected) const {
    if (data.size() == expected || !Codec::IsCompressed(data)) return;
    const std::uint32_t id = Codec::FrameDictionaryId(data);
    std::vector<std::uint8_t> plain;
    bool ok;
    if (id == 0) {
        ok = Codec::Decompress(data, plain);
    } else {
        std::shared_ptr<const Codec::Dictionary> dict;
        {
            std::shared_lock lock{mutex};
            const auto it = by_id.find(id);
            if (it != by_id.end()) dict = it->second;
        }
        ok = dict && dict->Decompress(data, plain);
    }
    if (ok && plain.size() == expected) data = std::move(plain);
}

CompressedChunks CompressPackChunks(BlobPack& pack, PackDictionaries& dicts, std::string_view prefix,
                                    std::size_t min_chunks, std::stop_token stop) {
    CompressedChunks result;
    if (!pack.Writable()) return result;
    std::uint32_t end = 0, next = 0;
    if (!dicts.Current()) {
        auto chunks = pack.List([prefix](std::string_view n) { return n.starts_with(prefix); });
        if (chunks.size() < min_chunks) return result;
        std::mt19937_64 random{0x5EED};
        std::shuffle(chunks.begin(), chunks.end(), random);
        chunks.resize(std::min(chunks.size(), Samples));
        std::vector<std::vector<std::uint8_t>> samples(chunks.size());
        for (std::size_t i = 0; i < chunks.size() && !stop.stop_requested(); ++i) {
            if (!pack.Get(chunks[i].name, samples[i]) || Codec::IsCompressed(samples[i])) samples[i].clear();
        }
        if (stop.stop_requested()) return result;
        const auto bytes = Codec::TrainDictionary(samples, DictSize);
        samples = {};
        auto dict = Codec::Dictionary::Make(bytes, Level);
        if (!dict) return result;
        // Stored before anything is compressed with it; then the files before it are listed.
        if (!pack.Put(DictName(dict->Id()), dict->Bytes())) return result;
        dicts.Add(std::move(dict));
        end = pack.Roll();
        if (!WritePass(pack, end, 0) || !pack.Sync()) return result;
        result.trained = true;
    } else if (!ReadPass(pack, end, next)) {
        result.done = true; // compressed already
        return result;
    }
    std::vector<std::uint8_t> data;
    for (std::uint32_t file = next; file < end && !stop.stop_requested(); ++file) {
        for (const auto& blob : pack.ListFile(file)) {
            if (stop.stop_requested()) break;
            if (!pack.Get(blob.name, data)) continue;
            const std::uint64_t check = BlobPack::CheckOf(blob.name, data);
            if (blob.name.starts_with(prefix) && !Codec::IsCompressed(data)) {
                auto encoded = dicts.Encode(data);
                if (encoded.size() < data.size()) {
                    result.bytes_before += data.size();
                    result.bytes_after += encoded.size();
                    ++result.chunks;
                    data = std::move(encoded);
                }
            }
            pack.PutIfUnchanged(blob.name, data, blob.time, check);
        }
        if (stop.stop_requested() || !pack.Sync()) break;
        if (pack.DropFile(file)) ++result.files;
        if (!WritePass(pack, end, file + 1)) break;
        next = file + 1;
    }
    if (next >= end && !stop.stop_requested()) {
        pack.Remove(PassName);
        pack.Sync();
        result.done = true;
    }
    return result;
}

} // namespace Storage
