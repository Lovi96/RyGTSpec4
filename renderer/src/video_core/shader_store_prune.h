// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

// FIX-SGT-442: a game keeps at most two shader stores and two driver caches: the one in use and
// the one used most recently before it. Every store a switch, a tag (SHADGT_SHADER_STORE_TAG), a
// store version (.vN siblings, FIX-271) or a renamed test copy made was kept for good: GT7's test
// folder held seven stores of ~500,000 files each, and a new GPU driver leaves another driver cache
// (15 GB for GT7) each time. The extras are deleted on a background thread when the game starts.
// SHADGT_STORE_KEEP=<n>: keep n of each (0 keeps every one, as before).
namespace Storage::Prune {

namespace fs = std::filesystem;

/// How many of each kind a game keeps, the one in use included (0: all).
[[nodiscard]] inline std::size_t KeepCount() {
    static const std::size_t keep = [] {
        const char* env = std::getenv("SHADGT_STORE_KEEP");
        return env && *env ? std::size_t(std::strtoul(env, nullptr, 10)) : std::size_t{2};
    }();
    return keep;
}

/// Shader stores alone: a headset's runs and a monitor's have one each (FEAT-SGT-082 is off in VR), and a
/// headset's holds 187,000 pipelines: two more runs with another switch must not delete it. They are far smaller
/// than a driver cache.
[[nodiscard]] inline std::size_t KeepStores() {
    const char* env = std::getenv("SHADGT_STORE_KEEP");
    return env && *env ? KeepCount() : std::size_t{4};
}

/// A name of this game: the serial, then the end or a separator (CUSA2476 is not CUSA24769's).
[[nodiscard]] inline bool OfGame(std::string_view name, std::string_view serial) {
    return name.starts_with(serial) &&
           (name.size() == serial.size() || name[serial.size()] == '-' || name[serial.size()] == '.');
}

[[nodiscard]] inline fs::file_time_type Newest(const std::vector<fs::path>& paths) {
    fs::file_time_type newest{};
    for (const auto& path : paths) {
        std::error_code ec;
        const auto time = fs::last_write_time(path, ec);
        if (!ec && time > newest) newest = time;
    }
    return newest;
}

/// Groups beyond the `keep` newest, the current one always kept. Each group's newest write time
/// says when it was last used (the one in use is touched first, Touch).
[[nodiscard]] inline std::vector<fs::path> Beyond(std::map<std::string, std::vector<fs::path>>&& groups,
                                                   const std::string& current, std::size_t keep) {
    std::vector<fs::path> extras;
    if (keep == 0) return extras;
    std::vector<std::pair<fs::file_time_type, std::string>> others;
    for (const auto& [key, paths] : groups) {
        if (key != current) others.emplace_back(Newest(paths), key);
    }
    std::ranges::sort(others, std::greater{});
    const std::size_t others_kept = keep - 1;
    for (std::size_t i = others_kept; i < others.size(); ++i) {
        auto& paths = groups[others[i].second];
        extras.insert(extras.end(), paths.begin(), paths.end());
    }
    return extras;
}

/// A store's marks, deleted last: store-version.txt (earlier builds) and the pack's index
/// (PERF-SGT-443: the version is in the pack).
inline constexpr std::string_view StoreMarks[] = {"store-version.txt", "pack.idx"};

/// The game's shader stores (folders holding store-version.txt or a pack, not its driver caches)
/// beyond `keep`, `current` kept.
[[nodiscard]] inline std::vector<fs::path> ExtraShaderStores(const fs::path& cache_dir,
                                                             std::string_view serial,
                                                             const fs::path& current, std::size_t keep) {
    std::map<std::string, std::vector<fs::path>> groups;
    const std::string driver_caches = std::string{serial} + "-pipelines-";
    std::error_code ec;
    for (fs::directory_iterator it{cache_dir, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        std::error_code entry_ec;
        // <serial> alone is D10's old renderer's store, read beside the new one: never deleted.
        if (!OfGame(name, serial) || name == serial || name.starts_with(driver_caches) ||
            !it->is_directory(entry_ec) ||
            std::ranges::none_of(StoreMarks, [&](std::string_view mark) {
                std::error_code mark_ec;
                return fs::exists(it->path() / mark, mark_ec);
            })) {
            continue;
        }
        groups[name].push_back(it->path());
    }
    if (ec) return {};
    return Beyond(std::move(groups), current.filename().string(), keep);
}

/// The game's driver caches of other drivers beyond `keep`: per driver identity
/// (<vendor>-<device>-<driver>-<cache uuid>), the folder <serial>-pipelines-<identity> and the
/// files <serial>-<identity>.* (the cache file, its rotations, the precompile records).
[[nodiscard]] inline std::vector<fs::path> ExtraDriverCaches(const fs::path& cache_dir,
                                                             std::string_view serial,
                                                             const std::string& identity, std::size_t keep) {
    std::map<std::string, std::vector<fs::path>> groups;
    const std::string folders = std::string{serial} + "-pipelines-";
    const std::string files = std::string{serial} + "-";
    std::error_code ec;
    for (fs::directory_iterator it{cache_dir, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        std::error_code entry_ec;
        if (name.starts_with(folders) && it->is_directory(entry_ec)) {
            groups[name.substr(folders.size())].push_back(it->path());
        } else if (name.starts_with(files) && it->is_regular_file(entry_ec)) {
            // <serial>-<identity>.vkpipelinecache, .binstore.vkpipelinecache, ...precompiled
            const auto dot = name.find('.', files.size());
            const auto key = name.substr(files.size(), dot == std::string::npos ? std::string::npos
                                                                                 : dot - files.size());
            // An identity has four parts; other <serial>-x files (none today) are left alone.
            if (std::ranges::count(key, '-') == 3) groups[key].push_back(it->path());
        }
    }
    if (ec) return {};
    return Beyond(std::move(groups), identity, keep);
}

/// The one in use is the newest of its kind, even when this session writes nothing to it.
inline void Touch(const fs::path& path) {
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now(), ec);
}

/// Deletes a file, or a folder's files and then the folder; a store's marks go last (StoreMarks),
/// so a deletion stopped halfway is still a store, and the next start goes on with it. True: gone.
inline bool Remove(const fs::path& path, std::stop_token stop) {
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
        return fs::remove(path, ec) || !fs::exists(path, ec);
    }
    const auto is_mark = [](const fs::path& file) {
        return std::ranges::any_of(StoreMarks, [&](std::string_view mark) { return file == mark; });
    };
    std::vector<fs::path> folders;
    for (fs::recursive_directory_iterator it{path, ec}, end; !ec && it != end; it.increment(ec)) {
        if (stop.stop_requested()) return false;
        std::error_code entry_ec;
        if (it->is_directory(entry_ec)) {
            folders.push_back(it->path());
        } else if (!(it.depth() == 0 && is_mark(it->path().filename()))) {
            fs::remove(it->path(), entry_ec);
        }
    }
    if (ec || stop.stop_requested()) return false;
    for (auto it = folders.rbegin(); it != folders.rend(); ++it) fs::remove(*it, ec);
    for (const auto mark : StoreMarks) fs::remove(path / mark, ec);
    fs::remove(path, ec);
    return !fs::exists(path, ec);
}

} // namespace Storage::Prune
