// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-332: which draws of GT7's stars may be left out.

#include <array>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

#include "ryty_gpu/gt7_stars.h"

using Vulkan::RytyVr::NoStarSeen;
using Vulkan::RytyVr::StarBox;

namespace {

/// A view along +z with a field of 90 degrees both ways, y up, and what the vertex stage reads beside it.
struct Sky {
    std::vector<float> view = std::vector<float>(0x500);
    std::vector<std::array<float, 4>> stars;
    std::array<u32, 11> list{};
    std::array<u32, 4> user{};

    Sky() {
        view[0x42d] = 1000.0f; // how far away the stars are drawn
        view[0x149] = 1.0f;
        view[0x3ff] = 1.0f; // up is +y
        float* const matrix = view.data() + 0x3da;
        matrix[0] = 1.0f;  // x of the picture from x
        matrix[5] = 1.0f;  // y from y
        matrix[11] = 1.0f; // w from z
    }
    bool Unseen(u32 first, u32 count, StarBox& box, bool box_wanted = false) {
        const u64 view_at = reinterpret_cast<u64>(view.data()), stars_at = reinterpret_cast<u64>(stars.data());
        const u64 list_at = reinterpret_cast<u64>(list.data());
        list[0] = u32(stars_at), list[1] = u32(stars_at >> 32) | 16u << 16, list[2] = u32(stars.size());
        user = {u32(view_at), u32(view_at >> 32), u32(list_at), u32(list_at >> 32)};
        return NoStarSeen(user.data(), first, count, box_wanted, box);
    }
    bool Unseen(u32 first, u32 count) {
        StarBox box;
        return Unseen(first, count, box);
    }
};

/// The shader's pointers have 44 bits.
class Gt7Stars : public testing::Test {
protected:
    void SetUp() override {
        const int here = 0;
        const std::vector<int> heap(1);
        if ((reinterpret_cast<u64>(&here) | reinterpret_cast<u64>(heap.data())) >> 44 != 0) {
            GTEST_SKIP() << "this system's addresses have more than 44 bits";
        }
    }
};

} // namespace

TEST_F(Gt7Stars, OneStarInThePictureKeepsTheDraw) {
    Sky sky;
    sky.stars = {{0.0f, 0.1f, -1.0f, 1.0f}, {0.0f, 0.1f, 1.0f, 1.0f}};
    EXPECT_TRUE(sky.Unseen(0, 1));
    EXPECT_FALSE(sky.Unseen(1, 1));
    EXPECT_FALSE(sky.Unseen(0, 2));
}

TEST_F(Gt7Stars, OutsideThePictureOrUnderTheGroundIsNotSeen) {
    Sky sky;
    sky.stars = {{1.5f, 0.1f, 1.0f, 1.0f}, {-1.5f, 0.1f, 1.0f, 1.0f}, {0.0f, 1.5f, 1.0f, 1.0f}, {0.0f, -0.5f, 1.0f, 1.0f}};
    EXPECT_TRUE(sky.Unseen(0, 4));
    // Just outside, but its quad reaches in.
    sky.stars = {{1.01f, 0.1f, 1.0f, 1.0f}};
    EXPECT_TRUE(sky.Unseen(0, 1));
    sky.view[0x433] = 0.02f;
    sky.view[0x156] = sky.view[0x157] = 1.0f;
    EXPECT_FALSE(sky.Unseen(0, 1));
}

TEST_F(Gt7Stars, WhatIsNotAsExpectedIsDrawn) {
    Sky sky;
    sky.stars = {{0.0f, 0.1f, -1.0f, 1.0f}};
    EXPECT_FALSE(sky.Unseen(0, 2)); // past the list's end
    sky.list[10] = 1;               // the other kind of list
    EXPECT_FALSE(sky.Unseen(0, 1));
    sky.list[10] = 0;
    EXPECT_TRUE(sky.Unseen(0, 1));
    sky.view[0x433] = 5.0f; // a quad wider than the picture
    sky.view[0x156] = 1.0f;
    EXPECT_FALSE(sky.Unseen(0, 1));
    sky.view[0x433] = 0.0f;
    sky.stars[0][2] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(sky.Unseen(0, 1));
    const std::array<u32, 4> nothing{};
    StarBox box;
    EXPECT_FALSE(NoStarSeen(nothing.data(), 0, 1, false, box));
}

TEST_F(Gt7Stars, TheBoxIsAroundTheStarsSeen) {
    Sky sky;
    sky.stars = {{-0.5f, 0.25f, 1.0f, 1.0f}, {0.0f, 0.1f, -1.0f, 1.0f}, {0.25f, 0.5f, 1.0f, 1.0f}};
    StarBox box;
    EXPECT_FALSE(sky.Unseen(0, 3, box, true));
    EXPECT_TRUE(box.known);
    EXPECT_FLOAT_EQ(box.left, -0.5f);
    EXPECT_FLOAT_EQ(box.right, 0.25f);
    EXPECT_FLOAT_EQ(box.low, 0.25f);
    EXPECT_FLOAT_EQ(box.high, 0.5f);
}