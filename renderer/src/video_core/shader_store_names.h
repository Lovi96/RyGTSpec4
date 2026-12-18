// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace Storage {

/// FIX-SGT-311: the names of a folder's files with some extensions, listed once, so that a lookup
/// of a missing file needs no file system. Under Wine a missing name makes the file system read the
/// whole folder, to rule the name out in another case. Names are compared without case, as Windows
/// does. Holds every such file of the folder only while nothing but its owner adds files there:
/// the owner notes each name before writing the file.
class StoreNames {
public:
    /// Lists the folder's files with these extensions (".meta"). On an error nothing is listed and
    /// the error is returned; MayHold then answers true for every name.
    std::error_code List(const std::filesystem::path& folder,
                         std::span<const std::filesystem::path> extensions) {
        std::unordered_set<std::string> found;
        std::error_code ec;
        for (std::filesystem::directory_iterator it{folder, ec}, end; !ec && it != end;
             it.increment(ec)) {
            const auto extension = it->path().extension();
            bool wanted = false;
            for (const auto& listed : extensions) {
                wanted = wanted || extension == listed;
            }
            if (!wanted) {
                continue;
            }
            try {
                found.insert(Lower(it->path().filename().string()));
            } catch (const std::exception&) {
                // Characters the narrow code page lacks: a name the owner never writes.
            }
        }
        std::unique_lock lock{mutex};
        listed = !ec;
        names = listed ? std::move(found) : std::unordered_set<std::string>{};
        return ec;
    }

    void Clear() {
        std::unique_lock lock{mutex};
        names.clear();
        listed = false;
    }

    /// False only when the folder was listed and the file is neither in it nor noted since. Ask
    /// only about names with one of the listed extensions.
    [[nodiscard]] bool MayHold(std::string_view file_name) const {
        std::shared_lock lock{mutex};
        return !listed || names.contains(Lower(file_name));
    }

    /// A file the owner is about to write.
    void Note(std::string_view file_name) {
        std::unique_lock lock{mutex};
        if (listed) {
            names.insert(Lower(file_name));
        }
    }

    [[nodiscard]] bool Listed() const {
        std::shared_lock lock{mutex};
        return listed;
    }

    [[nodiscard]] size_t Size() const {
        std::shared_lock lock{mutex};
        return names.size();
    }

private:
    static std::string Lower(std::string_view text) {
        std::string lower{text};
        for (char& c : lower) {
            if (c >= 'A' && c <= 'Z') {
                c = char(c - 'A' + 'a');
            }
        }
        return lower;
    }

    mutable std::shared_mutex mutex;
    std::unordered_set<std::string> names;
    bool listed{};
};

} // namespace Storage
