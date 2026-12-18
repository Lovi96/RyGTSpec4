#pragma once
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <compare>
#include <cstdlib>
#include <filesystem>
#include "GameSerial.hpp"
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// File management shared by runtimes; no operating-system headers or APIs.
namespace RuntimeLogFiles {
inline std::string Timestamp() {
    using namespace std::chrono;
    const auto now = floor<milliseconds>(system_clock::now());
    const auto day = floor<days>(now);
    const year_month_day date{day};
    const hh_mm_ss clock{now - day};
    char stamp[40];
    std::snprintf(stamp, sizeof(stamp), "%04d%02u%02uT%02lld%02lld%02lld%03lldZ",
        int(date.year()), unsigned(date.month()), unsigned(date.day()),
        static_cast<long long>(clock.hours().count()), static_cast<long long>(clock.minutes().count()),
        static_cast<long long>(clock.seconds().count()), static_cast<long long>(clock.subseconds().count()));
    return stamp;
}

// FIX-RT-026: an archived log keeps its extension: stdout-20261122T172045123Z.log, not
// stdout.log.20261122T172045123Z. GitHub (and other sites) refused to attach a file whose
// extension is a timestamp, so players could not upload the log of the session that failed.
// `tag` marks a log moved from the package root ("-legacy"); `i` resolves a same-millisecond
// collision ("-1", "-2", ...).
inline std::filesystem::path ArchivePath(const std::filesystem::path& current, const std::string& stamp,
                                         const std::string& tag, unsigned i) {
    auto name = current.stem().string() + "-" + stamp + tag + (i ? "-" + std::to_string(i) : "");
    return current.parent_path() / (name + current.extension().string());
}

// FIX-RT-152: each log keeps its newest archives only, and a log its session left empty is deleted
// instead of archived (under Wine the game writes to the launcher's console, and every start used
// to archive two empty files). The launcher's LogFiles (loader/Logging.cs) does the same.
inline constexpr std::size_t ArchivesKept = 20;

inline bool Archive(const std::filesystem::path& source, const std::filesystem::path& current,
                    const std::string& tag = {}) {
    std::error_code error;
    if (!std::filesystem::exists(source, error)) return !error;
    if (std::filesystem::file_size(source, error) == 0 && !error) {
        std::filesystem::remove(source, error);
        return !error;
    }
    error.clear();
    const auto stamp = Timestamp();
    for (unsigned i = 0; i < 10000; ++i) {
        const auto target = ArchivePath(current, stamp, tag, i);
        // Creating a new link cannot overwrite an existing archive, even if another
        // process archives at the same instant. Copy without overwrite on other volumes.
        std::filesystem::create_hard_link(source, target, error);
        if (error == std::errc::file_exists) continue;
        if (error) {
            error.clear();
            std::filesystem::copy_file(source, target, std::filesystem::copy_options::none, error);
            if (error == std::errc::file_exists) continue;
            if (error) return false;
        }
        std::filesystem::remove(source, error);
        return !error;
    }
    return false;
}

// When an archive was made: its UTC time, then a log moved from the package root before the
// session's own (both take one Prepare's time), then the same-millisecond number.
struct ArchiveOrder {
    std::string stamp;
    bool session = false;
    unsigned long number = 0;
    auto operator<=>(const ArchiveOrder&) const = default;
};

// The order of `file` if it is one of ArchivePath's names for `current`:
// <stem>-<8 digits>T<9 digits>Z, "-legacy" and "-N" if any, then the extension.
inline std::optional<ArchiveOrder> ArchiveOf(const std::filesystem::path& file,
                                             const std::filesystem::path& current) {
    const auto name = file.filename().string(), stem = current.stem().string() + "-",
               extension = current.extension().string();
    constexpr std::size_t stampSize = 19; // 20261122T172045123Z
    if (name.size() < stem.size() + stampSize + extension.size() || !name.starts_with(stem) ||
        !name.ends_with(extension))
        return std::nullopt;
    const auto digits = [](std::string_view text) {
        return !text.empty() && text.size() <= 9 &&
               text.find_first_not_of("0123456789") == std::string_view::npos;
    };
    std::string_view rest{name};
    rest = rest.substr(stem.size(), rest.size() - stem.size() - extension.size());
    if (!digits(rest.substr(0, 8)) || rest[8] != 'T' || !digits(rest.substr(9, 9)) || rest[18] != 'Z')
        return std::nullopt;
    ArchiveOrder order{std::string(rest.substr(0, stampSize)), true, 0};
    rest.remove_prefix(stampSize);
    if (rest.starts_with("-legacy")) {
        order.session = false;
        rest.remove_prefix(7);
    }
    if (rest.empty()) return order;
    if (!rest.starts_with("-") || !digits(rest.substr(1))) return std::nullopt;
    order.number = std::stoul(std::string(rest.substr(1)));
    return order;
}

// Deletes all but the newest `kept` archives of `current`, and empty ones (older launchers and
// runtimes made one at every start) whatever their age. An archive that cannot be deleted now
// stays for the next start.
inline void PruneArchives(const std::filesystem::path& current, std::size_t kept = ArchivesKept) {
    std::error_code error;
    std::vector<std::pair<ArchiveOrder, std::filesystem::path>> archives;
    for (std::filesystem::directory_iterator file{current.parent_path(), error}, end;
         !error && file != end; file.increment(error))
        if (auto order = ArchiveOf(file->path(), current)) {
            std::error_code size_error;
            if (file->file_size(size_error) == 0 && !size_error)
                std::filesystem::remove(file->path(), size_error);
            else
                archives.emplace_back(std::move(*order), file->path());
        }
    if (error || archives.size() <= kept) return;
    std::sort(archives.begin(), archives.end());
    for (std::size_t i = 0; i < archives.size() - kept; ++i)
        std::filesystem::remove(archives[i].second, error);
}

inline std::filesystem::path Prepare(const std::filesystem::path& root, const std::filesystem::path& name, bool runtimeLaunch = false) {
    std::error_code error;
    // logs\<serial>: each game's logs in its own folder (GameSerial.hpp, GAME-004).
    const auto directory = root / "logs" / GameSerial::GameSerial();
    std::filesystem::create_directories(directory, error);
    if (error) return {};
    const auto current = directory / name;
    if (runtimeLaunch) {
        if (const char* prepared = std::getenv("RYGT_LOG_DIRECTORY")) {
            if (std::filesystem::equivalent(directory, prepared, error) && !error)
                return current; // The launcher has already rotated and opened this session.
            error.clear();
        }
    }
    if (!Archive(root / name, current, "-legacy") || !Archive(current, current)) return {};
    PruneArchives(current);
    return current;
}
}
