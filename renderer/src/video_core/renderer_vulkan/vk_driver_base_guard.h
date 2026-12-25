// FIX-GT7-897 (SHADGT_CACHE_BASE_GUARD=0: off): whether NVIDIA's driver still takes the stored
// pipelines, asked once at the start.
//
// The driver takes a file of PipelineCacheFiles only while its own cache on the disk
// (%LOCALAPPDATA%\NVIDIA\GLCache) holds the base the file was made beside (FIX-GT7-863). When
// something empties that cache every file is refused, and nothing noticed: the precompile's record
// went on saying that all is built, and each pipeline was compiled in the race (about 250 ms).
//
// A few compute pipelines the driver took from their files at the last good start are made from
// them again. One taken: the base is there. All refused, at least Enough of them: it is gone, and
// the files get a new generation, a number in their names, so everything is built once more on the
// splash screen while the older files stay as they are. When the pipelines of an earlier
// generation are taken again (the cache was put back), that one is used again.
//
// A false alarm costs a build of about 38 minutes, so only files with the very bytes the driver
// took before count. A generation the driver was never seen to take can't raise an alarm either:
// a cache emptied before every start doesn't mean a build at every start.
//
// Kept apart from the pipeline cache so it can be tested on its own. <pipelines folder>/base.txt:
// magic \n current <generation> \n newest <generation> \n taken <generation> <contents> <recipe> ...
// \n xxh3 of everything before it
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

namespace Vulkan::DriverBase {

inline constexpr std::string_view Magic = "RYGTBASE1";
inline constexpr std::size_t Enough = 4;    ///< that many must agree before the generation changes
inline constexpr std::size_t Wanted = 8;    ///< pipelines remembered for each generation
inline constexpr std::size_t MostAsked = 64; ///< recipes looked at in a start to find them

enum class Answer {
    Taken,   ///< the driver made the pipeline from its file
    Refused, ///< it compiled it although the file is there
    None,    ///< no file, other contents than asked for, or the driver doesn't say
};

enum class Verdict {
    Good,    ///< the driver takes the current generation's files
    Back,    ///< it takes an earlier generation's again; that one is current now
    Gone,    ///< it takes none of the files it took before: BeginGeneration, if there is room; if
             ///< not, the files must stay as they are, so that the next start says Gone again
    Unknown, ///< too little to go by: nothing changes
};

/// A pipeline the driver took from its file.
struct Taken {
    std::string recipe;       ///< its file in <serial>.warm_compute
    std::uint64_t contents{}; ///< XXH3 of what its cache file held (0 in a question: anything)
    bool operator==(const Taken&) const = default;
};

struct Contents {
    std::uint32_t current{}; ///< the generation whose files are used; 0: names without a number
    std::uint32_t newest{};  ///< the highest one ever begun, so that no number is used twice
    std::map<std::uint32_t, std::vector<Taken>> taken;
};

inline std::string Encode(const Contents& contents) {
    std::string body = fmt::format("{}\ncurrent {}\nnewest {}\n", Magic, contents.current,
                                   contents.newest);
    for (const auto& [generation, names] : contents.taken) {
        for (const auto& name : names) {
            body += fmt::format("taken {} {:016x} {}\n", generation, name.contents, name.recipe);
        }
    }
    body += fmt::format("{:016x}\n", XXH3_64bits(body.data(), body.size()));
    return body;
}

/// Empty when the checksum fails (a torn or edited file) or it is another format.
inline std::optional<Contents> Decode(std::string_view text) {
    const auto last = text.rfind('\n', text.size() >= 2 ? text.size() - 2 : 0);
    if (last == std::string_view::npos) return std::nullopt;
    const std::string_view body = text.substr(0, last + 1);
    const std::string sum{text.substr(last + 1)};
    if (std::strtoull(sum.c_str(), nullptr, 16) != XXH3_64bits(body.data(), body.size())) {
        return std::nullopt;
    }
    std::istringstream lines{std::string{body}};
    std::string line;
    if (!std::getline(lines, line) || line != Magic) return std::nullopt;
    Contents contents;
    while (std::getline(lines, line)) {
        std::istringstream words{line};
        std::string what;
        words >> what;
        if (what == "current") {
            words >> contents.current;
        } else if (what == "newest") {
            words >> contents.newest;
        } else if (what == "taken") {
            std::uint32_t generation{};
            Taken name;
            words >> generation >> std::hex >> name.contents >> name.recipe;
            if (words) contents.taken[generation].push_back(std::move(name));
        }
        if (!words) return std::nullopt;
    }
    if (contents.current > contents.newest) return std::nullopt;
    return contents;
}

/// `ask(generation, recipe, contents)` makes one pipeline from its file of that generation and
/// answers; `contents` is what the file must hold, or, when 0, is set to what it holds. No pipeline
/// is asked for twice, and none serves two generations: a refused one is compiled, and the driver
/// may know it from then on without any file.
template <typename Ask>
Verdict Judge(Contents& contents, const std::vector<std::string>& recipes, const Ask& ask) {
    struct Tally {
        std::vector<Taken> taken;
        std::size_t refused{};
    };
    std::set<std::string> asked;
    const auto ask_known = [&](std::uint32_t generation) {
        Tally tally;
        const auto known = contents.taken.find(generation);
        if (known == contents.taken.end()) return tally;
        for (Taken name : known->second) {
            asked.insert(name.recipe);
            const Answer answer = ask(generation, name.recipe, name.contents);
            if (answer == Answer::Taken) tally.taken.push_back(std::move(name));
            if (answer == Answer::Refused) ++tally.refused;
        }
        return tally;
    };

    Tally now = ask_known(contents.current);
    // Not taken, or not known yet (a generation begun at the last start): the earlier ones, the
    // newest first. They are complete, so they come before a new one that may be half built.
    if (now.taken.empty()) {
        for (auto it = contents.taken.rbegin(); it != contents.taken.rend(); ++it) {
            if (it->first == contents.current) continue;
            Tally earlier = ask_known(it->first);
            if (earlier.taken.size() < Enough) continue;
            contents.current = it->first;
            it->second = std::move(earlier.taken);
            return Verdict::Back;
        }
    }

    // Others of the current generation: to remember Wanted of them, and before an alarm to see
    // whether the driver takes any at all.
    for (const auto& [generation, names] : contents.taken) {
        for (const auto& name : names) asked.insert(name.recipe);
    }
    std::size_t looked = 0;
    std::size_t refused = 0;
    for (const auto& recipe : recipes) {
        if (now.taken.size() >= Wanted || looked >= MostAsked || refused >= Enough) break;
        if (!asked.insert(recipe).second) continue;
        ++looked;
        Taken name{recipe, 0};
        const Answer answer = ask(contents.current, name.recipe, name.contents);
        if (answer == Answer::Taken) now.taken.push_back(std::move(name));
        if (answer == Answer::Refused) ++refused;
    }
    if (!now.taken.empty()) {
        contents.taken[contents.current] = std::move(now.taken);
        return Verdict::Good;
    }
    return now.refused >= Enough ? Verdict::Gone : Verdict::Unknown;
}

/// After Verdict::Gone: the files made from now on carry a number no earlier ones have.
inline void BeginGeneration(Contents& contents) {
    contents.current = ++contents.newest;
}

} // namespace Vulkan::DriverBase
