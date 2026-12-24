// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <map>
#include <numeric>
#include <random>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "video_core/amdgpu/frame_turns.h"
#include "video_core/amdgpu/keep_close.h"
#include "video_core/amdgpu/read_ahead_states.h"
#include "video_core/amdgpu/regs_delta.h"
#include "video_core/amdgpu/state_blocks.h"

using AmdGpu::ReadAheadStates;

namespace {

std::vector<u32> RegisterFile(u32 fill = 0) {
    return std::vector<u32>(ReadAheadStates::RegisterFileDwords, fill);
}

constexpr u32 ContextReg = ReadAheadStates::ContextFirst + 0x10;
constexpr u32 PsUserData = ReadAheadStates::ShGfxFirst + 0xC;   // PS user data 0
constexpr u32 PsProgram = ReadAheadStates::ShGfxFirst + 0x8;    // PS program address
constexpr u32 VsUserData = ReadAheadStates::ShGfxFirst + 0x4C;  // VS user data 0
constexpr u32 Primitive = ReadAheadStates::PrimitiveFirst + 0x42; // primitive type
constexpr u32 OutsideRanges = 0x1000;

} // namespace

// PERF-SGT-488: the command thread's lead over the recorders.
TEST(KeepClose, AsksOnlyWhenItCanBeTooMuch) {
    AmdGpu::KeepClose keep;
    u64 done = 0;
    u32 asked = 0;
    for (u64 queued = 0; queued < 1000; ++queued) {
        done = std::max(done, queued - std::min<u64>(queued, 20)); // twenty behind, always
        keep.Before(queued, 100, [&] {
            ++asked;
            return queued - done;
        });
    }
    EXPECT_LE(asked, 14u); // about every 80th job
    EXPECT_EQ(keep.Take().waits, 0u);
}

TEST(KeepClose, WaitsUntilAQuarterIsDone) {
    AmdGpu::KeepClose keep;
    u64 done = 0, looked = 0;
    for (u64 queued = 0; queued < 5000; ++queued) {
        keep.Before(queued, 64, [&] {
            if (std::exchange(looked, queued) == queued && done < queued) ++done; // one is done between two looks
            return queued - done;
        });
        ASSERT_LT(queued - done, 64u);
    }
    const auto counts = keep.Take();
    EXPECT_GT(counts.waits, 100u);
    EXPECT_EQ(counts.gave_up, 0u);
}

TEST(KeepClose, DoesNotWaitForARecorderThatStandsStill) {
    AmdGpu::KeepClose keep;
    const auto from = std::chrono::steady_clock::now();
    for (u64 queued = 0; queued < 1000; ++queued) keep.Before(queued, 100, [&] { return queued; });
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds{2}); // (nine waits of 0.3 ms)
    const auto counts = keep.Take();
    EXPECT_EQ(counts.waits, 0u);
    EXPECT_EQ(counts.gave_up, 9u);
}

TEST(KeepClose, HoldsWithARealRecorder) {
    AmdGpu::KeepClose keep;
    std::atomic<u64> queued{0}, done{0};
    std::jthread recorder{[&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            if (done.load() == queued.load()) continue;
            for (u32 i = 0; i < 20; ++i) _mm_pause();
            done.fetch_add(1);
        }
    }};
    u64 most = 0;
    for (u64 job = 0; job < 20000; ++job) {
        keep.Before(job, 128, [&] { return job - done.load(); });
        most = std::max(most, job - done.load());
        queued.store(job + 1);
    }
    const auto counts = keep.Take();
    EXPECT_TRUE(most < 128 || counts.gave_up != 0) << most; // (given up: the recorder's thread was not on a core)
    EXPECT_GT(counts.waits + counts.gave_up, 10u);
}

TEST(FrameTurns, CountsTheFramesOfEachArmPastTheFirstThree) {
    using AmdGpu::FrameTurns;
    using namespace std::chrono_literals;
    FrameTurns turns{3, 16};
    FrameTurns::Clock::time_point at{1h};
    EXPECT_FALSE(turns.Take(at, 1s)); // from here on
    for (u64 frame = 160; frame < 160 + 3 * 48; ++frame) {
        const u32 arm = turns.Begin(frame, at);
        ASSERT_EQ(arm, frame / 16 % 3);
        at += frame % 16 < 3 ? 100ms : 10ms + arm * 1ms;
    }
    EXPECT_FALSE(turns.Take(FrameTurns::Clock::time_point{1h} + 500ms, 1s)); // too early
    const auto arms = turns.Take(at, 1s);
    ASSERT_TRUE(arms);
    for (u32 arm = 0; arm < 3; ++arm) {
        EXPECT_NEAR((*arms)[arm].Mean(), 10.0 + arm, 1e-9);
        EXPECT_GE((*arms)[arm].frames, 38u); // (the last frame has not ended)
    }
    EXPECT_EQ((*arms)[3].frames, 0u);
    // After a break the frame before it is not counted.
    turns.Begin(1000 * 48 + 5, at);
    turns.Begin(1000 * 48 + 9, at + 10s);
    EXPECT_EQ((*turns.Take(at + 20s, 1s))[0].frames, 0u);
}

// PERF-SGT-485: the registers' number by blocks is the same exactly when the hash of them all is.
TEST(StateBlocks, ChangesAsTheFullHashDoes) {
    using AmdGpu::StateBlocks;
    const std::vector<u32> places{
        PsProgram, ContextReg, Primitive, ReadAheadStates::ContextFirst + 0x1FF, // counted
        ReadAheadStates::ShGfxFirst + ReadAheadStates::ShGfxCount - 1, ReadAheadStates::PrimitiveFirst + 0xFF,
        PsUserData, VsUserData + 15, OutsideRanges, 0xA1F9, 0xA29E, 0xC24C, 0xA080, 0xA15A, 0xA2DF}; // not all of these
    auto regs = RegisterFile();
    AmdGpu::RegsDelta<ReadAheadStates::RegisterFileDwords> marks;
    StateBlocks blocks;
    std::map<u64, u64> number_of, hash_of;
    std::mt19937 random{5};
    for (u32 step = 0; step < 20000; ++step) {
        for (u32 writes = random() % 4; writes != 0; --writes) {
            const u32 reg = places[random() % places.size()];
            regs[reg] = random() % 2;
            marks.Mark(reg, 1);
        }
        const u64 written = StateBlocks::Written([&](u32 word) { return marks.Marks(word); });
        marks = {};
        if (step % 1000 == 999) {
            blocks.Forget(); // all of them again: the same number
        }
        const u64 number = blocks.Update(regs, written);
        const u64 hash = ReadAheadStates::PipelineStateHash(regs);
        ASSERT_EQ(number_of.try_emplace(hash, number).first->second, number) << step;
        ASSERT_EQ(hash_of.try_emplace(number, hash).first->second, hash) << step;
    }
    EXPECT_GE(number_of.size(), 32u);
    EXPECT_LE(number_of.size(), 64u);
}

// Every register the full hash reads is in some block, and no other one counts.
// PERF-GTS-534: what only moves with the camera or the frame makes no new state, in either of the two numbers.
TEST(StateBlocks, LeavesOutWhatMovesWithTheFrame) {
    auto regs = RegisterFile();
    AmdGpu::StateBlocks blocks;
    u64 by_blocks = blocks.Update(regs, 0), whole = ReadAheadStates::PipelineStateHash(regs);
    const auto changes = [&](u32 reg, u32 value) {
        regs[reg] = value;
        const u64 now = blocks.Update(regs, AmdGpu::StateBlocks::All), all = ReadAheadStates::PipelineStateHash(regs);
        const bool a = std::exchange(by_blocks, now) != now, b = std::exchange(whole, all) != all;
        EXPECT_EQ(a, b) << std::hex << reg;
        return a;
    };
    for (u32 plane = 0xA16F; plane < 0xA16F + 24; ++plane) EXPECT_FALSE(changes(plane, 0x3F7FFBE4)) << std::hex << plane;
    for (u32 band = 0xA2FA; band < 0xA2FE; ++band) EXPECT_FALSE(changes(band, 0x4371C71C)) << std::hex << band;
    EXPECT_FALSE(changes(0xA08D, 0x8000C));
    // The four patterns GT Sport takes turns with, with alpha to mask off.
    for (const u32 pattern : {0x1B100u, 0x1C600u, 0x11B00u, 0x16C00u, 0u}) EXPECT_FALSE(changes(0xA2DC, pattern));
    // On is another pipeline, whatever the pattern.
    EXPECT_TRUE(changes(0xA2DC, 0x1B101));
    EXPECT_FALSE(changes(0xA2DC, 0x1C601));
    EXPECT_TRUE(changes(0xA2DC, 0x1C600));
    // Their neighbours count as before.
    for (const u32 reg : {0xA16Eu, 0xA187u, 0xA2F9u, 0xA2FEu, 0xA08Cu, 0xA08Eu, 0xA2DAu, 0xA2DDu}) {
        EXPECT_EQ(changes(reg, 1), !ReadAheadStates::IsDynamic(reg)) << std::hex << reg;
    }
}

// PERF-GTS-534: programs and settings of stages a draw does not have were left there by another one.
TEST(StateBlocks, CountsAStageOnlyWithItsDraws) {
    using AmdGpu::StateBlocks;
    const std::vector<u32> hull{0x2D07, 0x2D08, 0x2D0A, 0x2D47, 0x2D48, 0x2D7F, 0xA2D6, 0xA2DB};
    const std::vector<u32> geometry{0x2C80, 0x2C88, 0x2C8B, 0x2CC8, 0x2CFF};
    const std::vector<u32> every{PsProgram, 0x2C48, 0x2D80, 0xA2D7, 0xA2DA, 0xA290, 0xA286};
    auto regs = RegisterFile();
    AmdGpu::RegsDelta<ReadAheadStates::RegisterFileDwords> marks;
    StateBlocks blocks;
    u64 by_blocks = blocks.Update(regs, 0), whole = ReadAheadStates::PipelineStateHash(regs);
    const auto write = [&](u32 reg, u32 value) {
        regs[reg] = value;
        marks.Mark(reg, 1);
    };
    const auto changed = [&] {
        const u64 now = blocks.Update(regs, StateBlocks::Written([&](u32 word) { return marks.Marks(word); }));
        const u64 all = ReadAheadStates::PipelineStateHash(regs);
        marks = {};
        const bool a = std::exchange(by_blocks, now) != now, b = std::exchange(whole, all) != all;
        EXPECT_EQ(a, b);
        return a;
    };
    u32 value = 0x10BF9700;
    const std::vector<std::tuple<u32, bool, bool>> draws{
        {0, false, false}, {0x45, true, false}, {0xB0, false, true}, {0xAD, true, true}, {0, false, false}};
    for (const auto& [stages, with_hull, with_geometry] : draws) {
        write(0xA2D5, stages);
        EXPECT_EQ(changed(), value != 0x10BF9700); // (the first draw has no stages either)
        for (const u32 reg : hull) {
            write(reg, ++value);
            EXPECT_EQ(changed(), with_hull) << std::hex << reg << " stages " << stages;
        }
        for (const u32 reg : geometry) {
            write(reg, ++value);
            EXPECT_EQ(changed(), with_geometry) << std::hex << reg << " stages " << stages;
        }
        for (const u32 reg : every) {
            write(reg, ++value);
            EXPECT_TRUE(changed()) << std::hex << reg << " stages " << stages;
        }
    }
    // What was written meanwhile counts as soon as a draw has the stage; the same draws have the same numbers again.
    std::map<u64, u64> number_of, hash_of;
    std::mt19937 random{7};
    const std::vector<u32> places{0x2D08, 0x2D48, 0xA2D6, 0xA2DB, 0x2C88, 0x2CC8, PsProgram, 0xA2DC};
    for (const u32 reg : places) write(reg, 0);
    for (u32 step = 0; step < 60000; ++step) {
        for (u32 writes = random() % 4; writes != 0; --writes) write(places[random() % places.size()], random() % 2);
        if (random() % 3 == 0) write(0xA2D5, std::array{0u, 0x45u, 0xB0u, 0xADu}[random() % 4]);
        const u64 number = blocks.Update(regs, StateBlocks::Written([&](u32 word) { return marks.Marks(word); }));
        const u64 hash = ReadAheadStates::PipelineStateHash(regs);
        marks = {};
        ASSERT_EQ(number_of.try_emplace(hash, number).first->second, number) << step;
        ASSERT_EQ(hash_of.try_emplace(number, hash).first->second, hash) << step;
    }
    // Two registers for every draw, four more with the hull stage, two more with the geometry stage.
    EXPECT_EQ(number_of.size(), 4u + 64u + 16u + 256u);
}

TEST(StateBlocks, CountsTheSameRegisters) {
    using AmdGpu::StateBlocks;
    auto regs = RegisterFile();
    StateBlocks blocks;
    const u64 number = blocks.Update(regs, 0), hash = ReadAheadStates::PipelineStateHash(regs);
    for (u32 reg = 0; reg < regs.size(); ++reg) {
        AmdGpu::RegsDelta<ReadAheadStates::RegisterFileDwords> marks;
        marks.Mark(reg, 1);
        const u64 written = StateBlocks::Written([&](u32 word) { return marks.Marks(word); });
        regs[reg] = 1;
        ASSERT_EQ(blocks.Update(regs, written) != number, ReadAheadStates::PipelineStateHash(regs) != hash)
            << std::hex << reg;
        regs[reg] = 0;
        ASSERT_EQ(blocks.Update(regs, written), number) << std::hex << reg;
    }
}

TEST(ReadAheadStates, TakeWritesTheQueuedRangesOnly) {
    ReadAheadStates states;
    auto regs = RegisterFile();
    for (u32 i = 0; i < regs.size(); ++i) {
        regs[i] = i * 3 + 1;
    }
    ASSERT_TRUE(states.Offer(regs));
    auto out = RegisterFile(0xDEAD);
    ASSERT_TRUE(states.Take(out));
    for (const auto& range : ReadAheadStates::Ranges) {
        for (u32 reg = range.first; reg < range.first + range.count; ++reg) {
            ASSERT_EQ(out[reg], regs[reg]) << std::hex << reg;
        }
    }
    EXPECT_EQ(out[OutsideRanges], 0xDEADu);
    EXPECT_EQ(out[ReadAheadStates::ShGfxFirst + ReadAheadStates::ShGfxCount], 0xDEADu)
        << "compute shader registers are not part of a state";
    EXPECT_TRUE(states.Empty());
    EXPECT_FALSE(states.Take(out));
}

TEST(ReadAheadStates, UserDataDoesNotMakeANewState) {
    ReadAheadStates states;
    auto regs = RegisterFile();
    ASSERT_TRUE(states.Offer(regs));
    regs[PsUserData] = 0x1234;
    regs[VsUserData] = 0x5678;
    EXPECT_FALSE(states.Offer(regs));
    regs[OutsideRanges] = 7;
    EXPECT_FALSE(states.Offer(regs));
    regs[ContextReg] = 1;
    EXPECT_TRUE(states.Offer(regs));
    regs[PsProgram] = 0x100;
    EXPECT_TRUE(states.Offer(regs));
    regs[Primitive] = 4;
    EXPECT_TRUE(states.Offer(regs));
    // The same programs and state again.
    regs[ContextReg] = 0;
    regs[PsProgram] = 0;
    regs[Primitive] = 0;
    EXPECT_FALSE(states.Offer(regs));
}

TEST(ReadAheadStates, AffectsPipelineMatchesTheHash) {
    EXPECT_TRUE(ReadAheadStates::AffectsPipeline(ContextReg, 1));
    EXPECT_TRUE(ReadAheadStates::AffectsPipeline(PsProgram, 2));
    EXPECT_TRUE(ReadAheadStates::AffectsPipeline(Primitive, 1));
    EXPECT_FALSE(ReadAheadStates::AffectsPipeline(PsUserData, 16));
    EXPECT_FALSE(ReadAheadStates::AffectsPipeline(VsUserData, 4));
    EXPECT_FALSE(ReadAheadStates::AffectsPipeline(OutsideRanges, 1));
    EXPECT_FALSE(ReadAheadStates::AffectsPipeline(
        ReadAheadStates::ShGfxFirst + ReadAheadStates::ShGfxCount, 8));
    // A write that spans user data into the next program registers.
    EXPECT_TRUE(ReadAheadStates::AffectsPipeline(PsUserData + 15, 2));
    // Every register AffectsPipeline rejects leaves the hash as it is.
    auto regs = RegisterFile();
    const u64 base = ReadAheadStates::PipelineStateHash(regs);
    for (u32 reg = 0; reg < regs.size(); ++reg) {
        regs[reg] = 0xFFFFFFFF;
        const bool changed = ReadAheadStates::PipelineStateHash(regs) != base;
        regs[reg] = 0;
        if (changed) {
            ASSERT_TRUE(ReadAheadStates::AffectsPipeline(reg, 1)) << std::hex << reg;
        }
    }
}

TEST(ReadAheadStates, FullQueueDoesNotMarkTheStateSeen) {
    ReadAheadStates states{2};
    auto regs = RegisterFile();
    regs[ContextReg] = 1;
    ASSERT_TRUE(states.Offer(regs));
    regs[ContextReg] = 2;
    ASSERT_TRUE(states.Offer(regs));
    EXPECT_EQ(states.Space(), 0u);
    regs[ContextReg] = 3;
    EXPECT_FALSE(states.Offer(regs));
    auto out = RegisterFile();
    ASSERT_TRUE(states.Take(out));
    EXPECT_EQ(out[ContextReg], 1u);
    EXPECT_TRUE(states.Offer(regs)) << "the state that did not fit is offered again";
    ASSERT_TRUE(states.Take(out));
    EXPECT_EQ(out[ContextReg], 2u);
    ASSERT_TRUE(states.Take(out));
    EXPECT_EQ(out[ContextReg], 3u);
}

TEST(ReadAheadStates, MissesAreSeenOnce) {
    ReadAheadStates states;
    EXPECT_FALSE(states.TakeNewMiss());
    EXPECT_FALSE(states.MissWithin(std::chrono::seconds{5}));
    states.NoteMiss();
    states.NoteMiss();
    EXPECT_TRUE(states.TakeNewMiss());
    EXPECT_FALSE(states.TakeNewMiss());
    EXPECT_TRUE(states.MissWithin(std::chrono::seconds{5}));
}

TEST(ReadAheadStates, StatesArriveInOrderAcrossThreads) {
    constexpr u32 Count = 5000;
    ReadAheadStates states{64};
    std::thread producer{[&] {
        auto regs = RegisterFile();
        for (u32 i = 1; i <= Count; ++i) {
            regs[ContextReg] = i;
            regs[PsUserData] = i * 7; // carried along, not hashed
            while (!states.Offer(regs)) {
                std::this_thread::yield();
            }
        }
    }};
    auto out = RegisterFile();
    for (u32 expected = 1; expected <= Count;) {
        if (!states.Take(out)) {
            std::this_thread::yield();
            continue;
        }
        ASSERT_EQ(out[ContextReg], expected);
        ASSERT_EQ(out[PsUserData], expected * 7);
        ++expected;
    }
    producer.join();
    EXPECT_TRUE(states.Empty());
    EXPECT_EQ(states.TakeOffered(), Count);
}

TEST(ReadAheadStates, DrawPacketRegistersDoNotMakeANewState) {
    // PERF-037: index base and size, the draw initiator and the index count change per draw.
    ReadAheadStates states;
    auto regs = RegisterFile();
    ASSERT_TRUE(states.Offer(regs));
    for (const u32 reg : ReadAheadStates::PerDrawRegisters) {
        EXPECT_FALSE(ReadAheadStates::AffectsPipeline(reg, 1)) << std::hex << reg;
        regs[reg] = 0x1234 + reg;
        EXPECT_FALSE(states.Offer(regs)) << std::hex << reg;
    }
    // The index type next to max_index_size still counts.
    EXPECT_TRUE(ReadAheadStates::AffectsPipeline(0xA29F, 1));
    regs[0xA29F] = 1;
    EXPECT_TRUE(states.Offer(regs));
}
