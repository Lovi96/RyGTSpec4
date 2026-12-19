// FIX-SGT-440: the splash precompile's record (FIX-SGT-255), written whole or part way through.
#include <algorithm>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/precompile_record.h"

namespace PR = Vulkan::PrecompileRecord;

static constexpr std::string_view Magic = "RYGTPRECOMPILED2";
static constexpr std::string_view Print = "10de-2860-9a4a8000|0123456789abcdef|fedcba9876543210|files3";

TEST(PrecompileRecord, RoundTrip) {
    const std::unordered_set<std::string> names{"g_0000000000000001", "g_00000000deadbeef",
                                                "g_ffffffffffffffff"};
    const auto text = PR::Encode(Magic, Print, 115788, names);
    const auto record = PR::Decode(text);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->magic, Magic);
    EXPECT_EQ(record->fingerprint, Print);
    EXPECT_EQ(record->holding, 115788u);
    EXPECT_EQ(std::set<std::string>(record->names.begin(), record->names.end()),
              std::set<std::string>(names.begin(), names.end()));
    EXPECT_EQ(PR::Rejection(*record, Magic, Print, 115788), nullptr);
}

// The text FIX-SGT-255 wrote before this change still reads: existing records are kept.
TEST(PrecompileRecord, ReadsTheEarlierWriterFormat) {
    std::string body = std::string{Magic} + "\n" + std::string{Print} + "\n100\n2\ng_a\ng_b\n";
    body += fmt::format("{:016x}\n", XXH3_64bits(body.data(), body.size()));
    const auto record = PR::Decode(body);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->names, (std::vector<std::string>{"g_a", "g_b"}));
    EXPECT_EQ(PR::Encode(Magic, Print, 100, std::vector<std::string>{"g_a", "g_b"}), body);
}

TEST(PrecompileRecord, AnEmptyPartialRecordIsValid) {
    const auto record = PR::Decode(PR::Encode(Magic, Print, 0, std::vector<std::string>{}));
    ASSERT_TRUE(record);
    EXPECT_TRUE(record->names.empty());
    EXPECT_EQ(PR::Rejection(*record, Magic, Print, 0), nullptr);
}

TEST(PrecompileRecord, ATornOrEditedFileIsRefused) {
    const auto text = PR::Encode(Magic, Print, 10, std::vector<std::string>{"g_a", "g_b"});
    EXPECT_FALSE(PR::Decode(text.substr(0, text.size() / 2)));
    auto edited = text;
    edited[edited.find("g_a")] = 'x';
    EXPECT_FALSE(PR::Decode(edited));
    EXPECT_FALSE(PR::Decode(""));
    EXPECT_FALSE(PR::Decode("\n"));
}

TEST(PrecompileRecord, Rejections) {
    const auto record = *PR::Decode(PR::Encode(Magic, Print, 1000, std::vector<std::string>{"g_a"}));
    EXPECT_STREQ(PR::Rejection(record, "RYGTPRECOMPILED1", Print, 1000), "another format");
    EXPECT_STREQ(PR::Rejection(record, Magic, "other", 1000), "driver, store or switches changed");
    // At least 95% of what the driver's cache held.
    EXPECT_EQ(PR::Rejection(record, Magic, Print, 950), nullptr);
    EXPECT_STREQ(PR::Rejection(record, Magic, Print, 949), "the driver's cache lost entries");
    EXPECT_EQ(PR::Rejection(record, Magic, Print, 5000), nullptr); // grown since: fine
}

// One record per store and fingerprint: a tagged or .vN store, or a run with a counted switch
// changed, no longer replaces the main store's record.
TEST(PrecompileRecord, OneRecordPerStoreAndFingerprint) {
    const std::filesystem::path shared{
        "shaders/CUSA24769-10de-2860-9a4a8000-8785f0609e1d7eb34775e6dac5b94899.binstore.precompiled"};
    const std::string main = "CUSA24769-direct-sets";
    const auto name = PR::StorePath(shared, main, Print).filename().string();
    EXPECT_TRUE(name.starts_with("CUSA24769-10de-2860-9a4a8000-8785f0609e1d7eb34775e6dac5b94899."
                                 "binstore.CUSA24769-direct-sets."));
    EXPECT_TRUE(name.ends_with(".precompiled"));
    EXPECT_EQ(name.find('|'), std::string::npos); // the fingerprint is hashed into the name
    EXPECT_EQ(PR::StorePath(shared, main, Print), PR::StorePath(shared, main, Print));
    EXPECT_NE(PR::StorePath(shared, main, Print), PR::StorePath(shared, main, "other switches"));
    EXPECT_NE(PR::StorePath(shared, main, Print),
              PR::StorePath(shared, "CUSA24769-direct-sets-cold-428", Print));
    EXPECT_NE(PR::StorePath(shared, main, Print),
              PR::StorePath(shared, "CUSA24769-direct-sets.v2", Print));
    EXPECT_EQ(PR::StorePath(shared, "x", Print).parent_path(), shared.parent_path());
    EXPECT_EQ(PR::StorePath(shared, "", Print), shared); // no store open: the shared name
    EXPECT_TRUE(PR::StorePath({}, "x", Print).empty());
}

// A partial record written each interval only grows, so a later one never names fewer builds.
TEST(PrecompileRecord, PartialRecordsGrow) {
    std::unordered_set<std::string> built{"g_old1", "g_old2"}; // from the earlier record
    const auto first = *PR::Decode(PR::Encode(Magic, Print, 2, built));
    built.insert("g_new1");
    const auto second = *PR::Decode(PR::Encode(Magic, Print, 3, built));
    const std::set<std::string> a(first.names.begin(), first.names.end());
    const std::set<std::string> b(second.names.begin(), second.names.end());
    EXPECT_TRUE(std::includes(b.begin(), b.end(), a.begin(), a.end()));
    EXPECT_EQ(b.size(), 3u);
}
