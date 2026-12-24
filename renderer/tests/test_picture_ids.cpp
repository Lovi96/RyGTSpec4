// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <set>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include "ryty_gpu/native/picture_ids.h"

using Native::PictureIds;

namespace {
/// Whether a record made at `since` that names the picture still holds, as NativeRenderer::PicturesHold asks it.
bool Holds(u16 id, u64 since) {
    return PictureIds::touched[id].load() <= since;
}
/// All the numbers there are; and none is left.
std::vector<u16> TakeAll() {
    std::vector<u16> all;
    while (const u16 id = PictureIds::Take()) all.push_back(id);
    return all;
}
void ReturnAll(const std::vector<u16>& ids) {
    for (const u16 id : ids) PictureIds::Return(id);
}
} // namespace

TEST(PictureIds, HandsOutEachNumberOnce) {
    const auto all = TakeAll();
    EXPECT_EQ(all.size(), PictureIds::Max - 1); // 0 is none
    EXPECT_EQ(std::set<u16>(all.begin(), all.end()).size(), all.size());
    EXPECT_EQ(PictureIds::Take(), 0);
    PictureIds::Return(77);
    EXPECT_EQ(PictureIds::Take(), 77);
    ReturnAll(all);
}

// PERF-GTS-535: made while all were taken, a picture gets a number as soon as another one gives its up.
TEST(PictureIds, GivesALateNumber) {
    auto all = TakeAll();
    std::atomic<u16> number{0};
    EXPECT_FALSE(PictureIds::Give(number, 100));
    EXPECT_EQ(number.load(), 0);
    // A picture with a record from generation 90 is dropped: marked first, then the generation moves on (to 101), then
    // its number comes back.
    const u16 id = all.back();
    all.pop_back();
    PictureIds::touched[id].store(5);
    ASSERT_TRUE(Holds(id, 90));
    PictureIds::touched[id].store(~u64{0});
    EXPECT_FALSE(Holds(id, 100));
    PictureIds::Return(id);
    ASSERT_TRUE(PictureIds::Give(number, 101));
    EXPECT_EQ(number.load(), id);
    // The dropped picture's record does not hold for the new one, whenever it held last; one of the new picture does,
    // even if nothing changes any more (a paused scene).
    EXPECT_FALSE(Holds(id, 90));
    EXPECT_FALSE(Holds(id, 100));
    EXPECT_TRUE(Holds(id, 101));
    all.push_back(id);
    ReturnAll(all);
}

TEST(PictureIds, SeveralRecordersGiveOne) {
    const size_t before = TakeAll().size(); // (they stay taken but for the ones given back here)
    ASSERT_EQ(before, PictureIds::Max - 1);
    for (u16 id = 1; id <= 64; ++id) PictureIds::Return(id);
    for (u32 round = 0; round < 200; ++round) {
        std::atomic<u16> number{0};
        std::atomic<u32> ready{0};
        std::vector<std::thread> recorders;
        for (u32 i = 0; i < 4; ++i) {
            recorders.emplace_back([&] {
                for (ready.fetch_add(1); ready.load() < 4;) std::this_thread::yield();
                EXPECT_TRUE(PictureIds::Give(number, round));
            });
        }
        for (auto& recorder : recorders) recorder.join();
        ASSERT_NE(number.load(), 0);
        PictureIds::Return(number.load());
    }
    // None was lost, none was handed out twice.
    const auto left = TakeAll();
    EXPECT_EQ(left.size(), 64u);
    EXPECT_EQ(std::set<u16>(left.begin(), left.end()).size(), left.size());
}
