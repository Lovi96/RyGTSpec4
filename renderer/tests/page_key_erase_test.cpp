// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <gtest/gtest.h>
#include "ryty_gpu/native/page_key_erase.h"

namespace {

using namespace Native;
using Address = std::uint64_t;

std::unordered_map<Address, int> Pages(Address first, std::size_t count, Address step = 4096) {
    std::unordered_map<Address, int> pages;
    for (std::size_t n = 0; n < count; ++n) {
        pages.emplace(first + n * step, static_cast<int>(n));
    }
    return pages;
}

std::vector<Address> Keys(const std::unordered_map<Address, int>& pages) {
    std::vector<Address> keys;
    for (const auto& [page, value] : pages) {
        keys.push_back(page);
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

TEST(PageKeyErase, CountsThePossibleKeys) {
    EXPECT_EQ(KeysIn(0x1000, 0x1000, 4096), 0u);
    EXPECT_EQ(KeysIn(0x2000, 0x1000, 4096), 0u);
    EXPECT_EQ(KeysIn(0x1000, 0x1001, 4096), 1u);
    EXPECT_EQ(KeysIn(0x1000, 0x2000, 4096), 1u);
    EXPECT_EQ(KeysIn(0x1000, 0x2001, 4096), 2u);
    EXPECT_EQ(KeysIn(0x10000, 0x30000, 0x10000), 2u);
}

TEST(PageKeyErase, SmallRangeInALargeTableGoesKeyByKey) {
    auto pages = Pages(0x100000, 64);
    EXPECT_EQ(EraseKeysIn(pages, 0x102000, 0x104000, 4096), 2u);
    EXPECT_EQ(pages.size(), 62u);
    EXPECT_FALSE(pages.contains(0x102000));
    EXPECT_FALSE(pages.contains(0x103000));
    EXPECT_TRUE(pages.contains(0x101000));
    EXPECT_TRUE(pages.contains(0x104000));
}

TEST(PageKeyErase, LargeRangeOverASmallTableWalksIt) {
    auto pages = Pages(0x100000, 4);
    pages.emplace(0x900000, 9);
    EXPECT_EQ(EraseKeysIn(pages, 0x0, 0x800000, 4096), 4u);
    EXPECT_EQ(Keys(pages), std::vector<Address>{0x900000});
}

TEST(PageKeyErase, BothWaysEraseTheSameKeys) {
    // The same range against a table just under and just over the range's 16 possible keys.
    for (const std::size_t count : {8u, 16u, 17u, 40u}) {
        auto pages = Pages(0x200000 - 4 * 4096, count);
        auto expected = Keys(pages);
        std::erase_if(expected, [](Address page) { return page >= 0x200000 && page < 0x210000; });
        EraseKeysIn(pages, 0x200000, 0x210000, 4096);
        EXPECT_EQ(Keys(pages), expected) << count;
    }
}

TEST(PageKeyErase, EndInsideAPageTakesThatPage) {
    auto pages = Pages(0x100000, 64);
    EXPECT_EQ(EraseKeysIn(pages, 0x100000, 0x101001, 4096), 2u);
    EXPECT_FALSE(pages.contains(0x101000));
    EXPECT_TRUE(pages.contains(0x102000));
}

TEST(PageKeyErase, EmptyRangeOrTableChangesNothing) {
    auto pages = Pages(0x100000, 8);
    EXPECT_EQ(EraseKeysIn(pages, 0x100000, 0x100000, 4096), 0u);
    EXPECT_EQ(pages.size(), 8u);
    std::unordered_map<Address, int> none;
    EXPECT_EQ(EraseKeysIn(none, 0x100000, 0x200000, 4096), 0u);
}

TEST(PageKeyErase, WorksOnSetsAndOtherSteps) {
    std::unordered_set<Address> chunks{0x10000, 0x20000, 0x30000, 0x40000};
    EXPECT_EQ(EraseKeysIn(chunks, 0x20000, 0x40000, 0x10000), 2u);
    EXPECT_EQ(chunks, (std::unordered_set<Address>{0x10000, 0x40000}));
    std::unordered_set<Address> few{0x20000};
    EXPECT_EQ(EraseKeysIn(few, 0x0, 0x100000, 0x10000), 1u);
    EXPECT_TRUE(few.empty());
}

} // namespace
