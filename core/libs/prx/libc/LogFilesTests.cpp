#include "prx/libc/include/LogFiles.hpp"
#include "stdout_level.h"
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <iostream>
#include <vector>

static void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

int main() {
    namespace fs = std::filesystem;
    using namespace Common::Log;
    Require(StdoutLevel::Names.size() == 5 && StdoutLevel::Parse("Critical") == 4, "Critical maps to Error");
    for (unsigned minimum = 0; minimum < StdoutLevel::Names.size(); ++minimum) {
        Require(StdoutLevel::Parse(StdoutLevel::Names[minimum]) == minimum, "severity parsing");
        for (unsigned message = 0; message < StdoutLevel::Names.size(); ++message)
            Require(StdoutLevel::Enabled(message, minimum) == (message >= minimum), "severity threshold");
    }
    Require(StdoutLevel::Parse("invalid") == 3 && StdoutLevel::Parse(" warning \r") == 3, "Warning default");
    const auto root = fs::temp_directory_path() / ("RyGT-portable-logs-" + RuntimeLogFiles::Timestamp());
    Require(fs::create_directory(root), "unique test directory");
    try {
        Require(StdoutLevel::Read(root / "missing.ini") == 3, "missing setting default");
        { std::ofstream settings(root / "RyGT.ini"); settings << "game=test\nstdout_level= DEBUG\r\n"; }
        Require(StdoutLevel::Read(root / "RyGT.ini") == 1, "persisted threshold");
        for (const auto* name : {"stdout.log", "stderr.log", "setup.log"}) {
            { std::ofstream previous(root / name); previous << "legacy"; }
            auto path = RuntimeLogFiles::Prepare(root, name);
            // GAME-004: logs\<serial> (the test was left at logs\ when that came in).
            const auto logs = root / "logs" / GameSerial::GameSerial();
            Require(path == logs / name, "logs folder");
            Require(!fs::exists(root / name), "legacy migration");
            const auto archives = [&] {
                std::vector<std::string> contents;
                for (const auto& file : fs::directory_iterator(logs)) {
                    // FIX-RT-026: archives are <stem>-<UTC time>[-legacy][-N]<extension>.
                    const fs::path base{name};
                    const auto archive = file.path().filename().string();
                    if (!archive.starts_with(base.stem().string() + "-") ||
                        file.path().extension() != base.extension()) continue;
                    Require(RuntimeLogFiles::ArchiveOf(file.path(), logs / name).has_value(), "archive name");
                    std::ifstream input(file.path());
                    std::getline(input, contents.emplace_back());
                }
                return contents;
            };
            const auto has = [](const std::vector<std::string>& contents, const std::string& text) {
                return std::find(contents.begin(), contents.end(), text) != contents.end();
            };
            for (unsigned i = 0; i < 5; ++i) {
                { std::ofstream current(path); current << "session " << i; }
                path = RuntimeLogFiles::Prepare(root, name);
                Require(!path.empty(), "session rotation");
            }
            Require(archives().size() == 6 && has(archives(), "legacy") && has(archives(), "session 4"),
                    "archives retained without overwrite");
            // FIX-RT-152: an older runtime's empty archive goes at the next start.
            { std::ofstream empty(logs / (fs::path(name).stem().string() + "-20261001T120000000Z" +
                                          fs::path(name).extension().string())); }
            Require(archives().size() == 7, "an empty archive is an archive");
            { std::ofstream current(path); current << "session 4b"; }
            path = RuntimeLogFiles::Prepare(root, name);
            Require(archives().size() == 7 && !has(archives(), ""), "empty archives deleted");
            // FIX-RT-152: a session that wrote nothing leaves no archive.
            for (unsigned i = 0; i < 3; ++i) {
                { std::ofstream current(path); }
                path = RuntimeLogFiles::Prepare(root, name);
                Require(!path.empty() && !fs::exists(path), "empty log removed");
            }
            Require(archives().size() == 7, "empty logs not archived");
            // FIX-RT-152: only the newest ArchivesKept archives stay.
            // One session a millisecond, as in play: pruning frees the oldest names, and a 21st archive
            // made in the oldest one's millisecond would take its name back.
            for (unsigned i = 5; i < 30; ++i) {
                for (const auto stamp = RuntimeLogFiles::Timestamp(); RuntimeLogFiles::Timestamp() == stamp;) {}
                { std::ofstream current(path); current << "session " << i; }
                path = RuntimeLogFiles::Prepare(root, name);
            }
            const auto kept = archives();
            Require(kept.size() == RuntimeLogFiles::ArchivesKept && !has(kept, "legacy") &&
                        !has(kept, "session 9") && has(kept, "session 10") && has(kept, "session 29"),
                    "the oldest archives go first");
        }
        const auto logs = root / "logs" / GameSerial::GameSerial();
        for (const auto* other : {"stdout.log.20261001T120000000Z", "stdout-notes.log",
                                  "stdout-20261001T12000000Z.log", "stdout-20261001T120000000Z-x.log"})
            Require(!RuntimeLogFiles::ArchiveOf(logs / other, logs / "stdout.log"), "not an archive");
        // Made in this order within one millisecond: by name, "-1" would sort before the first one
        // and "-10" before "-2".
        const char* sameMillisecond[] = {"stdout-20261001T120000000Z-legacy.log", "stdout-20261001T120000000Z.log",
                                         "stdout-20261001T120000000Z-1.log", "stdout-20261001T120000000Z-2.log",
                                         "stdout-20261001T120000000Z-10.log", "stdout-20261001T120000001Z.log"};
        for (std::size_t i = 0; i + 1 < std::size(sameMillisecond); ++i) {
            const auto older = RuntimeLogFiles::ArchiveOf(logs / sameMillisecond[i], logs / "stdout.log");
            const auto newer = RuntimeLogFiles::ArchiveOf(logs / sameMillisecond[i + 1], logs / "stdout.log");
            Require(older && newer && *older < *newer, "archives in the order they were made");
        }
        fs::remove_all(root);
    } catch (...) { fs::remove_all(root); throw; }
    std::cout << "PASS: portable severity gates, Warning default, config, folder creation, migration and rotation\n";
}
