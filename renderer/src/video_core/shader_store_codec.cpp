// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#define ZSTD_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include "video_core/shader_store_codec.h"

namespace Storage::Codec {

int WriteLevel() {
    static const int level = [] {
        const char* env = std::getenv("SHADGT_STORE_ZSTD_LEVEL");
        if (!env || !*env) return 3;
        const int value = std::atoi(env);
        return value <= 0 ? 0 : value > ZSTD_maxCLevel() ? ZSTD_maxCLevel() : value;
    }();
    return level;
}

std::vector<std::uint8_t> Compress(std::span<const std::uint8_t> bytes, int level) {
    std::vector<std::uint8_t> frame(ZSTD_compressBound(bytes.size()));
    const std::size_t size = ZSTD_compress(frame.data(), frame.size(), bytes.data(), bytes.size(), level);
    if (ZSTD_isError(size)) return {};
    frame.resize(size);
    return frame;
}

bool Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out) {
    out.clear();
    const unsigned long long size = ZSTD_getFrameContentSize(frame.data(), frame.size());
    if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR || size > MaxBlobSize) {
        return false;
    }
    // Exactly one frame: trailing bytes are a torn or foreign file.
    if (ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size()) {
        return false;
    }
    out.resize(std::size_t(size));
    const std::size_t got = ZSTD_decompress(out.data(), out.size(), frame.data(), frame.size());
    if (ZSTD_isError(got) || got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

namespace {

// A frame's checks before it's read: its size known and within reason, and nothing after it.
bool FrameSize(std::span<const std::uint8_t> frame, std::size_t& size) {
    const unsigned long long content = ZSTD_getFrameContentSize(frame.data(), frame.size());
    if (content == ZSTD_CONTENTSIZE_UNKNOWN || content == ZSTD_CONTENTSIZE_ERROR || content > MaxBlobSize) {
        return false;
    }
    if (ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size()) return false;
    size = std::size_t(content);
    return true;
}

struct Contexts {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    ZSTD_DCtx* d = ZSTD_createDCtx();
    ~Contexts() {
        ZSTD_freeCCtx(c);
        ZSTD_freeDCtx(d);
    }
};

Contexts& ThreadContexts() {
    thread_local Contexts contexts;
    return contexts;
}

} // namespace

std::shared_ptr<const Dictionary> Dictionary::Make(std::span<const std::uint8_t> bytes, int level) {
    const unsigned id = ZDICT_getDictID(bytes.data(), bytes.size());
    if (id == 0) return nullptr;
    auto dict = std::shared_ptr<Dictionary>(new Dictionary);
    dict->bytes.assign(bytes.begin(), bytes.end());
    dict->id = id;
    dict->cdict = ZSTD_createCDict(dict->bytes.data(), dict->bytes.size(), level);
    dict->ddict = ZSTD_createDDict(dict->bytes.data(), dict->bytes.size());
    if (!dict->cdict || !dict->ddict) return nullptr;
    return dict;
}

Dictionary::~Dictionary() {
    ZSTD_freeCDict(static_cast<ZSTD_CDict*>(cdict));
    ZSTD_freeDDict(static_cast<ZSTD_DDict*>(ddict));
}

std::vector<std::uint8_t> Dictionary::Compress(std::span<const std::uint8_t> data) const {
    std::vector<std::uint8_t> frame(ZSTD_compressBound(data.size()));
    const std::size_t size = ZSTD_compress_usingCDict(ThreadContexts().c, frame.data(), frame.size(),
                                                      data.data(), data.size(),
                                                      static_cast<const ZSTD_CDict*>(cdict));
    if (ZSTD_isError(size)) return {};
    frame.resize(size);
    return frame;
}

bool Dictionary::Decompress(std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& out) const {
    out.clear();
    std::size_t size;
    if (!FrameSize(frame, size)) return false;
    out.resize(size);
    const std::size_t got = ZSTD_decompress_usingDDict(ThreadContexts().d, out.data(), out.size(), frame.data(),
                                                       frame.size(), static_cast<const ZSTD_DDict*>(ddict));
    if (ZSTD_isError(got) || got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

std::vector<std::uint8_t> TrainDictionary(const std::vector<std::vector<std::uint8_t>>& samples,
                                          std::size_t size) {
    std::vector<std::uint8_t> joined;
    std::vector<std::size_t> sizes;
    for (const auto& sample : samples) {
        if (sample.empty()) continue;
        joined.insert(joined.end(), sample.begin(), sample.end());
        sizes.push_back(sample.size());
    }
    if (sizes.size() < 16) return {};
    std::vector<std::uint8_t> dict(size);
    const std::size_t got = ZDICT_trainFromBuffer(dict.data(), dict.size(), joined.data(), sizes.data(),
                                                  unsigned(sizes.size()));
    if (ZDICT_isError(got)) return {};
    dict.resize(got);
    return dict;
}

std::uint32_t FrameDictionaryId(std::span<const std::uint8_t> frame) {
    if (!IsCompressed(frame)) return 0;
    return ZSTD_getDictID_fromFrame(frame.data(), frame.size());
}

} // namespace Storage::Codec
