// SPDX-License-Identifier: GPL-2.0-or-later
// FIX-SGT-442: a game keeps two shader stores and two driver caches.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <gtest/gtest.h>

#include "video_core/shader_store_prune.h"

namespace {
namespace fs = std::filesystem;
namespace Prune = Storage::Prune;
using namespace std::chrono_literals;

struct TempDir {
    fs::path path = fs::temp_directory_path() /
                    ("shadgt-prune-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
    TempDir() { fs::remove_all(path); fs::create_directories(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

void File(const fs::path& path, const std::string& text = "x") {
    fs::create_directories(path.parent_path());
    std::ofstream{path} << text;
}

/// A store folder last used `age` ago.
fs::path Store(const fs::path& dir, const std::string& name, std::chrono::minutes age) {
    const auto store = dir / name;
    File(store / "store-version.txt", "RyGT shader store 3");
    File(store / "0x0000000000000001.meta");
    File(store / "0x0000000000000001_0.spv");
    const auto when = fs::file_time_type::clock::now() - age;
    for (const auto& entry : fs::directory_iterator{store}) fs::last_write_time(entry.path(), when);
    fs::last_write_time(store, when);
    return store;
}

std::set<std::string> Names(const std::vector<fs::path>& paths) {
    std::set<std::string> names;
    for (const auto& path : paths) names.insert(path.filename().string());
    return names;
}

TEST(ShaderStorePrune, KeepsTheCurrentAndTheNewestOther) {
    TempDir dir;
    const auto current = Store(dir.path, "CUSA24769-direct-sets.v2", 300min); // oldest, but in use
    Store(dir.path, "CUSA24769-direct-sets", 10min);
    Store(dir.path, "CUSA24769-direct-sets-cold-428", 20min);
    Store(dir.path, "CUSA24769-direct-sets.cold-1207", 30min);
    const auto extras = Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 2);
    EXPECT_EQ(Names(extras), (std::set<std::string>{"CUSA24769-direct-sets-cold-428",
                                                    "CUSA24769-direct-sets.cold-1207"}));
    EXPECT_EQ(Names(Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 1)).size(), 3u);
    EXPECT_TRUE(Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 0).empty());
    EXPECT_TRUE(Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 4).empty());
}

TEST(ShaderStorePrune, LeavesWhatIsNotThisGamesStore) {
    TempDir dir;
    const auto current = Store(dir.path, "CUSA24769-direct-sets", 0min);
    Store(dir.path, "CUSA03220-direct-sets", 50min);      // another game
    Store(dir.path, "CUSA247690-direct-sets", 50min);     // another serial with this one's start
    Store(dir.path, "CUSA24769", 50min);                  // D10: the old renderer's store
    File(dir.path / "CUSA24769-programs" / "a.bin");       // no store-version.txt
    File(dir.path / "CUSA24769-pipelines-10de-2860-9a4a8000-aa" / "x.vkpc");
    File(dir.path / "CUSA24769.pipeline_uses");
    Store(dir.path, "CUSA24769-direct-sets-a", 40min);
    Store(dir.path, "CUSA24769-direct-sets-b", 60min);
    EXPECT_EQ(Names(Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 2)),
              (std::set<std::string>{"CUSA24769-direct-sets-b"}));
}

TEST(ShaderStorePrune, DriverCachesGoByDriver) {
    TempDir dir;
    const std::string now_driver = "10de-2860-9a4a8000-8785f060";
    const std::string last_driver = "10de-2860-9a2b0000-1111aaaa";
    const std::string old_driver = "10de-2860-99f00000-2222bbbb";
    const auto age = [&](const fs::path& path, std::chrono::minutes ago) {
        fs::last_write_time(path, fs::file_time_type::clock::now() - ago);
    };
    for (const auto& [driver, ago] : {std::pair{now_driver, 500min}, std::pair{last_driver, 5min},
                                      std::pair{old_driver, 50min}}) {
        const auto folder = dir.path / ("CUSA24769-pipelines-" + driver);
        File(folder / "chunks" / "c1");
        File(folder / "a.vkpc");
        age(folder, ago);
        for (const auto* ext : {".binstore.vkpipelinecache", ".vkpipelinecache",
                                ".binstore.precompiled", ".binstore.precompiled.cold-1206"}) {
            File(dir.path / ("CUSA24769-" + driver + ext));
            age(dir.path / ("CUSA24769-" + driver + ext), ago);
        }
    }
    File(dir.path / "CUSA03220-10de-2860-99f00000-2222bbbb.vkpipelinecache"); // another game
    File(dir.path / "CUSA24769-direct-sets" / "store-version.txt");           // not a driver cache
    const auto extras = Prune::ExtraDriverCaches(dir.path, "CUSA24769", now_driver, 2);
    EXPECT_EQ(Names(extras), (std::set<std::string>{
                                 "CUSA24769-pipelines-" + old_driver,
                                 "CUSA24769-" + old_driver + ".binstore.vkpipelinecache",
                                 "CUSA24769-" + old_driver + ".vkpipelinecache",
                                 "CUSA24769-" + old_driver + ".binstore.precompiled",
                                 "CUSA24769-" + old_driver + ".binstore.precompiled.cold-1206"}));
}

TEST(ShaderStorePrune, RemoveDeletesTheVersionLast) {
    TempDir dir;
    const auto store = Store(dir.path, "CUSA24769-direct-sets-old", 10min);
    File(store / "sub" / "deep.bin");
    std::stop_source stopped;
    stopped.request_stop();
    EXPECT_FALSE(Prune::Remove(store, stopped.get_token()));
    // Stopped: still a store, so the next start deletes it.
    EXPECT_TRUE(fs::exists(store / "store-version.txt"));
    EXPECT_EQ(Prune::ExtraShaderStores(dir.path, "CUSA24769", dir.path / "CUSA24769-direct-sets", 1).size(), 1u);
    EXPECT_TRUE(Prune::Remove(store, {}));
    EXPECT_FALSE(fs::exists(store));
    File(dir.path / "CUSA24769-x.vkpipelinecache");
    EXPECT_TRUE(Prune::Remove(dir.path / "CUSA24769-x.vkpipelinecache", {}));
    EXPECT_FALSE(fs::exists(dir.path / "CUSA24769-x.vkpipelinecache"));
}

TEST(ShaderStorePrune, TouchMakesTheCurrentNewest) {
    TempDir dir;
    const auto store = Store(dir.path, "CUSA24769-direct-sets", 600min);
    Prune::Touch(store);
    EXPECT_GT(fs::last_write_time(store), fs::file_time_type::clock::now() - 1min);
}

// PERF-SGT-443: a store whose version is in its pack (no store-version.txt) is still a store; the
// game's driver caches (packs too) are not; the pack's index goes last.
TEST(ShaderStorePrune, PackedStoresAreStores) {
    TempDir dir;
    const auto current = Store(dir.path, "CUSA24769-direct-sets", 0min);
    const auto packed = dir.path / "CUSA24769-direct-sets-old";
    File(packed / "pack.idx");
    File(packed / "pack-000.dat");
    File(packed / "pack.lock", "");
    fs::last_write_time(packed, fs::file_time_type::clock::now() - 50min);
    const auto newer = dir.path / "CUSA24769-direct-sets-newer";
    File(newer / "pack.idx");
    fs::last_write_time(newer, fs::file_time_type::clock::now() - 5min);
    File(dir.path / "CUSA24769-pipelines-10de-2860-9a4a8000-aa" / "pack.idx");
    EXPECT_EQ(Names(Prune::ExtraShaderStores(dir.path, "CUSA24769", current, 2)),
              (std::set<std::string>{"CUSA24769-direct-sets-old"}));
    std::stop_source stopped;
    stopped.request_stop();
    EXPECT_FALSE(Prune::Remove(packed, stopped.get_token()));
    EXPECT_TRUE(fs::exists(packed / "pack.idx"));
    EXPECT_TRUE(Prune::Remove(packed, {}));
    EXPECT_FALSE(fs::exists(packed));
}

} // namespace