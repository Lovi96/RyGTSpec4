// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-301: the cores the renderer's busiest threads get (Common::PlanRendererCores).
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "common/renderer_cores.h"

namespace {
using Common::PlanRendererCores;
using Common::RendererCore;

// Windows numbers the second hardware threads after the first ones: core i is i and i + count.
std::vector<u64> SmtCores(u32 count) {
    std::vector<u64> cores;
    for (u32 i = 0; i < count; ++i) {
        cores.push_back(u64{1} << i | u64{1} << (i + count));
    }
    return cores;
}

u64 Core(const Common::RendererCorePlan& plan, RendererCore role) {
    return plan.cores[size_t(role)];
}
} // namespace

TEST(RendererCores, EightCoresGiveFourThreadsACoreEachAfterTheFirst) {
    const auto plan = PlanRendererCores(SmtCores(8), true);
    EXPECT_EQ(plan.skipped, nullptr);
    EXPECT_EQ(Core(plan, RendererCore::CommandProcessor), 0x0202u);
    EXPECT_EQ(Core(plan, RendererCore::Recorder), 0x0404u);
    EXPECT_EQ(Core(plan, RendererCore::VulkanCommands), 0x0808u);
    EXPECT_EQ(Core(plan, RendererCore::Binder), 0x1010u);
    EXPECT_EQ(plan.reserved, 0x1e1eu);
}

TEST(RendererCores, SixCoresGiveTheCommandProcessorAndTheRecorderOnly) {
    const auto plan = PlanRendererCores(SmtCores(6), true);
    EXPECT_EQ(Core(plan, RendererCore::CommandProcessor), 0x082u);
    EXPECT_EQ(Core(plan, RendererCore::Recorder), 0x104u);
    EXPECT_EQ(Core(plan, RendererCore::VulkanCommands), 0u);
    EXPECT_EQ(Core(plan, RendererCore::Binder), 0u);
    EXPECT_EQ(plan.reserved, 0x186u);
}

TEST(RendererCores, ManyCoresStillGiveFour) {
    const auto plan = PlanRendererCores(SmtCores(16), true);
    EXPECT_EQ(plan.reserved, (u64{0x1e} << 16) | 0x1e);
}

TEST(RendererCores, FourCoresOrFewerGiveNone) {
    for (u32 count : {1u, 2u, 4u}) {
        const auto plan = PlanRendererCores(SmtCores(count), true);
        EXPECT_EQ(plan.reserved, 0u) << count;
        EXPECT_STREQ(plan.skipped, "too few cores") << count;
    }
}

TEST(RendererCores, NoneWithoutSmtOrWithTwoKindsOfCores) {
    std::vector<u64> single;
    for (u32 i = 0; i < 8; ++i) {
        single.push_back(u64{1} << i);
    }
    EXPECT_STREQ(PlanRendererCores(single, true).skipped, "no SMT");
    EXPECT_EQ(PlanRendererCores(single, true).reserved, 0u);
    EXPECT_STREQ(PlanRendererCores(SmtCores(8), false).skipped, "two kinds of cores");
    EXPECT_EQ(PlanRendererCores(SmtCores(8), false).reserved, 0u);
}

TEST(RendererCores, CoresAreTakenInProcessorOrderWhateverTheListOrder) {
    auto cores = SmtCores(8);
    std::reverse(cores.begin(), cores.end());
    cores.push_back(0); // a core outside the process's processors
    const auto plan = PlanRendererCores(cores, true);
    EXPECT_EQ(Core(plan, RendererCore::CommandProcessor), 0x0202u);
    EXPECT_EQ(plan.reserved, 0x1e1eu);
}

TEST(RendererCores, OtherThreadsLeaveTheReservedProcessorsUnlessNothingElseIsLeft) {
    using Common::AffinityOffRendererCores;
    EXPECT_EQ(AffinityOffRendererCores(0xffff, 0x1e1e), 0xe1e1u);
    EXPECT_EQ(AffinityOffRendererCores(0x0f0f, 0x1e1e), 0x0101u);
    EXPECT_EQ(AffinityOffRendererCores(0xe1e1, 0x1e1e), 0u); // already off them
    EXPECT_EQ(AffinityOffRendererCores(0x0202, 0x1e1e), 0u); // confined to them alone
}
