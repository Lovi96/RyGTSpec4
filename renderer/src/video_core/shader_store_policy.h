// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <cstdint>
#include <iterator>
#include <vector>

#include "video_core/blob_pack.h"

namespace VideoCore {
inline std::filesystem::path ShaderStoreMarksPath(const std::filesystem::path& cache_root,
    std::string_view serial, const std::filesystem::path& store, bool sibling) {
    return sibling ? store / "else-scope-fix" : cache_root / (std::string(serial) + ".else-scope-fix");
}
// An existing store with unknown or incompatible translation metadata stays untouched.
// FIX-SGT-394: every existing store is looked at before a new one is made. A missing name before
// a compatible sibling (the base store deleted, .v6 left) used to become a new, empty store, and
// every shader was translated again (GT7: 105,825 translations, 187 s) beside the full one.
// PERF-SGT-443: the version is kept in the store's pack (store-version.txt there); a file of that
// name is a store of earlier builds, or one just made (the pack takes it in when it opens). A
// folder with neither is never taken for a store of this version.
/// The whole of store-version.txt (its line and the newline), from the file or the pack.
inline std::optional<std::string> ShaderStoreVersionText(const std::filesystem::path& path) {
    if (std::ifstream file(path / "store-version.txt", std::ios::binary); file) {
        std::string text(std::istreambuf_iterator<char>{file}, {});
        if (!text.empty()) return text;
    }
    std::vector<std::uint8_t> bytes;
    if (!Storage::BlobPack::Peek(path, "store-version.txt", bytes)) return std::nullopt;
    return std::string(bytes.begin(), bytes.end());
}

inline bool ShaderStoreHasVersion(const std::filesystem::path& path, std::string_view expected) {
    const auto text = ShaderStoreVersionText(path);
    if (!text) return false;
    std::string_view version{*text};
    version = version.substr(0, version.find('\n'));
    if (version.ends_with('\r')) version.remove_suffix(1);
    return version == expected;
}

inline std::filesystem::path ShaderStoreSibling(const std::filesystem::path& original,
                                                unsigned suffix) {
    auto path = original;
    if (suffix) path += ".v" + std::to_string(suffix);
    return path;
}

inline std::optional<std::filesystem::path> OpenCompatibleShaderStore(
    const std::filesystem::path& original, std::string_view expected) {
    constexpr unsigned Siblings = 1024;
    for (unsigned suffix = 0; suffix != Siblings; ++suffix) {
        const auto path = ShaderStoreSibling(original, suffix);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) return {};
        if (exists && ShaderStoreHasVersion(path, expected)) return path;
    }
    // None fits: a new store under the first free name.
    for (unsigned suffix = 0; suffix != Siblings; ++suffix) {
        const auto path = ShaderStoreSibling(original, suffix);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) return {};
        if (exists) {
            if (ShaderStoreHasVersion(path, expected)) return path; // made meanwhile
            continue;
        }
        if (!std::filesystem::create_directories(path, ec)) {
            if (ec) return {};
            // Another process created it: use it if it is ours, else inspect a sibling.
            if (ShaderStoreHasVersion(path, expected)) return path;
            continue;
        }
        std::ofstream file(path / "store-version.txt", std::ios::out | std::ios::trunc);
        file << expected << '\n';
        file.close();
        if (!file) return {}; // Leave any partial new directory intact.
        return path;
    }
    return {};
}
}
