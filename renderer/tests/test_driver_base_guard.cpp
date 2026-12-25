// FIX-GT7-897: whether the driver still takes the stored pipelines, and which generation of files is used.
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/vk_driver_base_guard.h"

namespace DB = Vulkan::DriverBase;

namespace {

/// A store and a driver: the files of each generation, and the generations whose base is there.
struct Driver {
    std::map<std::pair<std::uint32_t, std::string>, std::uint64_t> files;
    std::set<std::uint32_t> bases;
    std::set<std::string> bad; ///< refused although the base is there
    std::vector<std::string> asked;

    DB::Verdict Start(DB::Contents& contents, const std::vector<std::string>& recipes) {
        asked.clear();
        return DB::Judge(contents, recipes,
                         [&](std::uint32_t generation, const std::string& recipe, std::uint64_t& holds) {
                             asked.push_back(recipe);
                             const auto file = files.find({generation, recipe});
                             if (file == files.end() || (holds && holds != file->second)) {
                                 return DB::Answer::None;
                             }
                             holds = file->second;
                             return bases.contains(generation) && !bad.contains(recipe)
                                        ? DB::Answer::Taken : DB::Answer::Refused;
                         });
    }
    void Build(std::uint32_t generation, const std::vector<std::string>& recipes) {
        for (std::size_t i = 0; i < recipes.size(); ++i) {
            files[{generation, recipes[i]}] = (generation + 1) * 1000 + i;
        }
    }
};

std::vector<std::string> Recipes(int count) {
    std::vector<std::string> recipes;
    for (int i = 0; i < count; ++i) recipes.push_back(fmt::format("{:#018x}-{:#018x}.bin", i, 7));
    return recipes;
}

} // namespace

TEST(DriverBaseGuard, RoundTripAndDamage) {
    DB::Contents contents{.current = 1, .newest = 2};
    contents.taken[0] = {{"a.bin", 0xfedcba9876543210ull}, {"b.bin", 10}};
    contents.taken[1] = {{"c.bin", 3}};
    const auto text = DB::Encode(contents);
    const auto read = DB::Decode(text);
    ASSERT_TRUE(read);
    EXPECT_EQ(read->current, 1u);
    EXPECT_EQ(read->newest, 2u);
    EXPECT_EQ(read->taken, contents.taken);
    EXPECT_FALSE(DB::Decode(text.substr(0, text.size() / 2)));
    EXPECT_FALSE(DB::Decode(""));
    EXPECT_FALSE(DB::Decode("\n"));
}

// The store of an earlier build, without a base.txt: its files stay in use, whatever the driver says.
TEST(DriverBaseGuard, FirstStart) {
    const auto recipes = Recipes(20);
    Driver driver;
    driver.Build(0, recipes);
    DB::Contents contents;
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Unknown); // refused, but never seen taken
    EXPECT_EQ(contents.current, 0u);
    EXPECT_TRUE(contents.taken.empty());
    driver.bases = {0};
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    EXPECT_EQ(contents.current, 0u);
    EXPECT_EQ(contents.taken[0].size(), DB::Wanted);
}

TEST(DriverBaseGuard, GoneRebuiltAndBack) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents contents;
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    driver.bases = {};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
    EXPECT_EQ(contents.current, 0u); // the caller decides
    DB::BeginGeneration(contents);
    EXPECT_EQ(contents.current, 1u);
    // Built at that start; the next one remembers what is taken, and none of generation 0's.
    driver.Build(1, recipes);
    driver.bases = {1};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    EXPECT_EQ(contents.current, 1u);
    for (const auto& name : contents.taken[1]) {
        for (const auto& other : contents.taken[0]) EXPECT_NE(name.recipe, other.recipe);
    }
    // NVIDIA's cache put back: generation 0 again, and a later loss takes a number of its own.
    driver.bases = {0};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Back);
    EXPECT_EQ(contents.current, 0u);
    driver.bases = {};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
    DB::BeginGeneration(contents);
    EXPECT_EQ(contents.current, 2u);
}

// A loss that was none (the driver could not read its cache at one start): the complete generation
// is used again, not the one just begun.
TEST(DriverBaseGuard, BackFromAGenerationJustBegun) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents contents;
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    driver.bases = {};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
    DB::BeginGeneration(contents);
    driver.bases = {0};
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Back);
    EXPECT_EQ(contents.current, 0u);
}

// Gone, but no room to build: with the files left as they are every start says so again, until there is room.
TEST(DriverBaseGuard, ALossNotActedOnIsNoticedAgain) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents contents;
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    const auto good = contents.taken;
    driver.bases = {};
    for (int start = 0; start < 3; ++start) {
        ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
        EXPECT_EQ(contents.current, 0u);
        EXPECT_EQ(contents.taken, good);
    }
    DB::BeginGeneration(contents);
    EXPECT_EQ(contents.current, 1u);
}

// A generation never seen taken raises no alarm: no build at every start.
TEST(DriverBaseGuard, NoSecondAlarmWithoutAGoodStart) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents contents;
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    driver.bases = {};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
    DB::BeginGeneration(contents);
    driver.Build(1, recipes);
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Unknown);
    EXPECT_EQ(contents.current, 1u);
}

TEST(DriverBaseGuard, NoAlarm) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents good;
    ASSERT_EQ(driver.Start(good, recipes), DB::Verdict::Good);

    // One of them taken is enough.
    auto contents = good;
    for (std::size_t i = 1; i < DB::Wanted; ++i) driver.bad.insert(good.taken[0][i].recipe);
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    // All of them refused, but others taken.
    driver.bad.insert(good.taken[0][0].recipe);
    contents = good;
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    driver.bad.clear();

    // Files written again since they were taken say nothing, and fewer than Enough don't either.
    driver.bases = {};
    contents = good;
    for (std::size_t i = DB::Enough - 1; i < DB::Wanted; ++i) ++driver.files[{0, good.taken[0][i].recipe}];
    EXPECT_EQ(driver.Start(contents, recipes), DB::Verdict::Unknown);
    EXPECT_EQ(contents.taken, good.taken);
}

TEST(DriverBaseGuard, NoPipelineIsAskedForTwice) {
    const auto recipes = Recipes(40);
    Driver driver;
    driver.Build(0, recipes);
    driver.bases = {0};
    DB::Contents contents;
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Good);
    driver.bases = {};
    ASSERT_EQ(driver.Start(contents, recipes), DB::Verdict::Gone);
    EXPECT_EQ(std::set<std::string>(driver.asked.begin(), driver.asked.end()).size(), driver.asked.size());
}
