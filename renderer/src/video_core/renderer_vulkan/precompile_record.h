// FIX-SGT-440: the splash precompile's record (FIX-SGT-255), its text format and whether a start
// may use it. Kept apart from the pipeline cache so it can be tested on its own.
//
// magic \n fingerprint \n holding \n count \n names... \n xxh3 of everything before it
//
// A record names stored pipelines that are in the driver's cache already; every other stored
// pipeline is built at the splash. A record written part way through a precompile (FIX-SGT-440)
// names only the builds that finished, so it is the same format: the next start builds the rest.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

namespace Vulkan::PrecompileRecord {

struct Contents {
    std::string magic;
    std::string fingerprint;
    std::uint64_t holding{}; ///< driver cache files (or bytes) when it was written
    std::vector<std::string> names;
};

template <typename Names>
std::string Encode(std::string_view magic, std::string_view fingerprint, std::uint64_t holding,
                   const Names& names) {
    std::string body;
    body.reserve(64 + names.size() * 20);
    body += magic;
    body += '\n';
    body += fingerprint;
    body += '\n';
    body += fmt::format("{}\n{}\n", holding, names.size());
    for (const auto& name : names) {
        body += name;
        body += '\n';
    }
    body += fmt::format("{:016x}\n", XXH3_64bits(body.data(), body.size()));
    return body;
}

/// Empty when the checksum fails (a torn or edited file).
inline std::optional<Contents> Decode(std::string_view text) {
    const auto last = text.rfind('\n', text.size() >= 2 ? text.size() - 2 : 0);
    if (last == std::string_view::npos) return std::nullopt;
    const std::string_view body = text.substr(0, last + 1);
    const std::string sum{text.substr(last + 1)};
    if (std::strtoull(sum.c_str(), nullptr, 16) != XXH3_64bits(body.data(), body.size())) {
        return std::nullopt;
    }
    std::istringstream lines{std::string{body}};
    Contents contents;
    std::string holding_text, count_text;
    std::getline(lines, contents.magic);
    std::getline(lines, contents.fingerprint);
    std::getline(lines, holding_text);
    std::getline(lines, count_text);
    contents.holding = std::strtoull(holding_text.c_str(), nullptr, 10);
    contents.names.reserve(std::strtoull(count_text.c_str(), nullptr, 10));
    for (std::string name; std::getline(lines, name);) {
        if (!name.empty()) contents.names.push_back(std::move(name));
    }
    return contents;
}

/// FIX-SGT-440: one record per shader store and fingerprint. It was one per GPU and driver
/// (<serial>-<vendor>-<device>-<driver>-<uuid>[.binstore].precompiled), so a run on another store
/// (SHADGT_SHADER_STORE_TAG, a store version's .vN sibling) or with a counted switch changed
/// replaced the record, and going back built everything again. Now
/// <that stem>.<store folder>.<xxh3 of the fingerprint>.precompiled: each keeps its own.
inline std::filesystem::path StorePath(const std::filesystem::path& shared,
                                       const std::string& store_folder,
                                       std::string_view fingerprint) {
    if (shared.empty() || store_folder.empty()) return shared;
    auto path = shared;
    path.replace_extension(fmt::format(".{}.{:016x}.precompiled", store_folder,
                                       XXH3_64bits(fingerprint.data(), fingerprint.size())));
    return path;
}

/// Why a decoded record can't be used at this start, or nullptr when it can. The driver's cache
/// must still hold at least 95% of what it held, so a lost or rotated cache builds everything.
inline const char* Rejection(const Contents& record, std::string_view magic,
                             std::string_view fingerprint, std::uint64_t now_holding) {
    if (record.magic != magic) return "another format";
    if (record.fingerprint != fingerprint) return "driver, store or switches changed";
    if (now_holding * 20 < record.holding * 19) return "the driver's cache lost entries";
    return nullptr;
}

} // namespace Vulkan::PrecompileRecord
