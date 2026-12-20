// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// FIX-SGT-311: the shader store's list of file names.
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <gtest/gtest.h>
#include "video_core/shader_store_names.h"

namespace {
namespace fs = std::filesystem;

const std::array<fs::path, 2> kExtensions{".meta", ".spv"};

class StoreNamesTest : public testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned> sequence{};
        folder = fs::temp_directory_path() /
                 ("shadgt-store-names-" +
                  std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                  "-" + std::to_string(sequence++));
        fs::create_directories(folder);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(folder, ec);
    }
    void Touch(const char* name) {
        std::ofstream{folder / name} << 'x';
    }
    fs::path folder;
};
} // namespace

TEST_F(StoreNamesTest, UnlistedHoldsEverything) {
    Storage::StoreNames names;
    EXPECT_FALSE(names.Listed());
    EXPECT_TRUE(names.MayHold("0x0000000000000001.meta"));
    names.Note("0x0000000000000002.meta"); // Not listed: nothing is kept.
    EXPECT_EQ(names.Size(), 0u);
}

TEST_F(StoreNamesTest, ListsOnlyTheWantedExtensions) {
    Touch("0x00000000000000ab.meta");
    Touch("0x00000000000000ab_0.spv");
    Touch("g_0x00000000000000cd.key");
    Touch("0x00000000000000ef.meta.tmp-3");
    Storage::StoreNames names;
    EXPECT_FALSE(names.List(folder, kExtensions));
    EXPECT_TRUE(names.Listed());
    EXPECT_EQ(names.Size(), 2u);
    EXPECT_TRUE(names.MayHold("0x00000000000000ab.meta"));
    EXPECT_TRUE(names.MayHold("0x00000000000000ab_0.spv"));
    EXPECT_FALSE(names.MayHold("0x00000000000000ab_1.spv"));
    EXPECT_FALSE(names.MayHold("0x00000000000000ef.meta"));
}

TEST_F(StoreNamesTest, IgnoresCaseAsWindowsDoes) {
    Touch("0x00000000000000AB.meta");
    Storage::StoreNames names;
    ASSERT_FALSE(names.List(folder, kExtensions));
    EXPECT_TRUE(names.MayHold("0x00000000000000ab.META"));
    names.Note("0X00000000000000CD.SPV");
    EXPECT_TRUE(names.MayHold("0x00000000000000cd.spv"));
}

TEST_F(StoreNamesTest, NotedNamesAreHeldAfterTheList) {
    Storage::StoreNames names;
    ASSERT_FALSE(names.List(folder, kExtensions));
    EXPECT_FALSE(names.MayHold("0x0000000000000003.meta"));
    names.Note("0x0000000000000003.meta");
    EXPECT_TRUE(names.MayHold("0x0000000000000003.meta"));
}

TEST_F(StoreNamesTest, AMissingFolderListsNothing) {
    Storage::StoreNames names;
    EXPECT_TRUE(names.List(folder / "missing", kExtensions));
    EXPECT_FALSE(names.Listed());
    EXPECT_TRUE(names.MayHold("0x0000000000000004.meta"));
}

TEST_F(StoreNamesTest, ClearHoldsEverythingAgain) {
    Storage::StoreNames names;
    ASSERT_FALSE(names.List(folder, kExtensions));
    EXPECT_FALSE(names.MayHold("0x0000000000000005.meta"));
    names.Clear();
    EXPECT_TRUE(names.MayHold("0x0000000000000005.meta"));
}
