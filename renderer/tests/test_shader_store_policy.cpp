// SPDX-License-Identifier: GPL-2.0-or-later
#include <chrono>
#include <algorithm>
#include <array>
#include <fstream>
#include <thread>
#include <vector>
#include <optional>
#include <span>
#include <gtest/gtest.h>
#include "shader_recompiler/lane_read_policy.h"
#include "video_core/shader_store_file.h"
#include "video_core/shader_store_policy.h"
#include "video_core/renderer_vulkan/shader_fix_scan_cache.h"
#ifdef _WIN32
#include <io.h>
#endif

TEST(ShaderStorePolicy, FailedPublicationPreservesOldBlobAndAllowsRetry) {
    const auto dir = std::filesystem::temp_directory_path() /
        ("ryty-blob-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(dir));
    const auto blob = dir / "program.spv";
    const auto complete = [](std::FILE* file) { return std::fputs("previous", file) >= 0; };
    ASSERT_FALSE(Storage::PublishShaderBlob(blob, complete));
    const auto disk_full = [](std::FILE* file) {
        EXPECT_EQ(std::fwrite("partial", 1, 7, file), 7u);
        errno = ENOSPC;
        return false;
    };
    EXPECT_EQ(Storage::PublishShaderBlob(blob, disk_full), std::errc::no_space_on_device);
    std::string contents;
    std::getline(std::ifstream(blob), contents);
    EXPECT_EQ(contents, "previous");
    EXPECT_EQ(Storage::PublishShaderBlob(dir / "new.spv", disk_full), std::errc::no_space_on_device);
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(dir), {}), 1);
#ifdef _WIN32
    // Force the CRT's final buffer flush to fail, after fwrite has reported success.
    char buffer[1024];
    const auto late_error = Storage::PublishShaderBlob(blob, [&](std::FILE* file) {
        EXPECT_EQ(std::setvbuf(file, buffer, _IOFBF, sizeof(buffer)), 0);
        EXPECT_EQ(std::fwrite("buffered", 1, 8, file), 8u);
        auto* reader = _wfopen(blob.c_str(), L"rb");
        if (!reader) return false;
        EXPECT_EQ(_dup2(_fileno(reader), _fileno(file)), 0);
        std::fclose(reader);
        return true;
    });
    EXPECT_TRUE(late_error);
    std::getline(std::ifstream(blob), contents);
    EXPECT_EQ(contents, "previous");
#endif
    ASSERT_FALSE(Storage::PublishShaderBlob(blob, [](std::FILE* file) {
        return std::fputs("replacement", file) >= 0;
    }));
    std::getline(std::ifstream(blob), contents);
    EXPECT_EQ(contents, "replacement");
    std::filesystem::remove(blob);
    std::filesystem::remove(dir);
}

TEST(ShaderStorePolicy, UnchangedBlobIsOnlyTouched) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ryty-refresh-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(dir));
    const auto blob = dir / "g_0x0123456789abcdef.key";
    const std::string bytes = "pipeline key";
    ASSERT_FALSE(Storage::PublishShaderBlob(blob, [&](std::FILE* file) {
        return std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    }));
    const auto old_time = std::filesystem::file_time_type::clock::now() - std::chrono::hours{24};
    std::filesystem::last_write_time(blob, old_time);

    EXPECT_TRUE(Storage::RefreshUnchangedBlob(blob, bytes.data(), bytes.size()));
    EXPECT_GT(std::filesystem::last_write_time(blob), old_time + std::chrono::hours{1});
    const auto entries = std::distance(std::filesystem::directory_iterator{dir},
                                       std::filesystem::directory_iterator{});
    EXPECT_EQ(entries, 1); // no temporary left behind: nothing was written

    const std::string other = "pipeline kez";
    EXPECT_FALSE(Storage::RefreshUnchangedBlob(blob, other.data(), other.size()));
    const std::string longer = "pipeline key, longer";
    EXPECT_FALSE(Storage::RefreshUnchangedBlob(blob, longer.data(), longer.size()));
    EXPECT_FALSE(Storage::RefreshUnchangedBlob(dir / "missing.key", bytes.data(), bytes.size()));

    std::string contents;
    std::getline(std::ifstream{blob, std::ios::binary}, contents);
    EXPECT_EQ(contents, bytes);
    std::filesystem::remove_all(dir);
}

TEST(ShaderStorePolicy, ProgramFixScansAreReusedAndComputeScansAreLazy) {
    Vulkan::ShaderFixScanCache cache;
    unsigned base_calls = 0, compute_calls = 0;
    const auto base = [&] { ++base_calls; return 17u; };
    const auto compute = [&] { ++compute_calls; return std::pair{true, false}; };
    EXPECT_EQ(cache.Get(9, false, base, compute).base_fixes, 17u);
    EXPECT_EQ(cache.Get(9, false, base, compute).base_fixes, 17u);
    EXPECT_EQ(base_calls, 1u);
    EXPECT_EQ(compute_calls, 0u);
    EXPECT_TRUE(cache.Get(9, true, base, compute).lane_reads);
    EXPECT_TRUE(cache.Get(9, true, base, compute).lane_reads);
    EXPECT_EQ(base_calls, 1u);
    EXPECT_EQ(compute_calls, 1u);
    cache.Get(10, true, base, compute);
    EXPECT_EQ(base_calls, 2u);
    EXPECT_EQ(compute_calls, 2u);
}

TEST(ShaderStorePolicy, StoredBoundaryAndLegacyControlActualScansAcrossComputeVariants) {
    Vulkan::ShaderFixScanCache cache;
    unsigned base_calls = 0, compute_calls = 0;
    const auto base = [&] { ++base_calls; return 16u; };
    const auto compute = [&] { ++compute_calls; return std::pair{true, true}; };
    // A fresh translation uses the current lowering regardless of the skipped compatibility scan.
    EXPECT_EQ(cache.GetIfNeeded(1, true, false, true, 0, base, compute), nullptr);
    EXPECT_EQ(base_calls, 0u);
    EXPECT_EQ(compute_calls, 0u);
    EXPECT_EQ(Shader::LaneReadFixMarker(true, 32, 64, true), 2048u);
    EXPECT_EQ(Shader::LaneReadFixMarker(true, 32, 128, true), 0u);
    // A stored program first seen at 32 threads can later require the 64-thread policy.
    const auto* stored = cache.GetIfNeeded(2, true, false, true, 3, base, compute);
    ASSERT_NE(stored, nullptr);
    EXPECT_TRUE(stored->lane_reads);
    EXPECT_EQ(cache.GetIfNeeded(2, false, false, true, 3, base, compute), stored);
    EXPECT_EQ(base_calls, 1u);
    EXPECT_EQ(compute_calls, 1u);
    // D10 must classify even if this store did not list a matching program.
    ASSERT_NE(cache.GetIfNeeded(1, false, true, true, 0, base, compute), nullptr);
    EXPECT_EQ(base_calls, 2u);
    EXPECT_EQ(compute_calls, 2u);
    EXPECT_EQ(cache.GetIfNeeded(2, false, false, false, 3, base, compute), nullptr);
}

TEST(ShaderStorePolicy, LaneReadSwitchKeepsDefaultAndOffStoresSeparate) {
    EXPECT_TRUE(Shader::LaneReadUnbranchPolicy(nullptr));
    EXPECT_TRUE(Shader::LaneReadUnbranchPolicy(""));
    EXPECT_TRUE(Shader::LaneReadUnbranchPolicy("1"));
    EXPECT_FALSE(Shader::LaneReadUnbranchPolicy("0"));
    // The marker is independent of the separate loop-optimization feature switch.
    EXPECT_EQ(Shader::LaneReadFixMarker(true, 32, 64, true), 2048u);
    EXPECT_EQ(Shader::LaneReadFixMarker(true, 32, 64, false), 0u);
    EXPECT_EQ(Shader::LaneReadFixMarker(true, 32, 128, true), 0u);
    const auto parent = std::filesystem::temp_directory_path() /
        ("ryty-lane-policy-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto original = parent / "store";
    ASSERT_TRUE(std::filesystem::create_directory(original));
    { std::ofstream(original / "store-version.txt") << "base\n"; }
    { std::ofstream(original / "sentinel") << "preserve"; }
    const std::string on = "base" + std::string(Shader::LaneReadStoreSuffix(true));
    const std::string off = "base" + std::string(Shader::LaneReadStoreSuffix(false));
    const auto enabled = VideoCore::OpenCompatibleShaderStore(original, on);
    const auto disabled = VideoCore::OpenCompatibleShaderStore(original, off);
    ASSERT_TRUE(enabled);
    ASSERT_TRUE(disabled);
    EXPECT_EQ(*enabled, original);
    EXPECT_NE(*disabled, original);
    EXPECT_EQ(VideoCore::OpenCompatibleShaderStore(original, off), disabled);
    EXPECT_EQ(VideoCore::OpenCompatibleShaderStore(original, on), enabled);
    EXPECT_TRUE(std::filesystem::exists(original / "sentinel"));
    std::filesystem::remove(*disabled / "store-version.txt");
    std::filesystem::remove(*disabled);
    std::filesystem::remove(original / "store-version.txt");
    std::filesystem::remove(original / "sentinel");
    std::filesystem::remove(original);
    std::filesystem::remove(parent);
}

TEST(ShaderStorePolicy, PreservesOriginalAndReusesCompatibleSibling) {
    const auto parent=std::filesystem::temp_directory_path() /
        ("ryty-store-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto original=parent/"shader-store";
    ASSERT_TRUE(std::filesystem::create_directory(original));
    { std::ofstream(original/"store-version.txt") << "old-policy\n"; }
    { std::ofstream(original/"sentinel.bin") << "keep"; }
    { std::ofstream(parent/"shaders-pack.txt") << "pack"; }
    { std::ofstream(parent/"game.else-scope-fix") << "old-marks"; }
    const auto same=VideoCore::OpenCompatibleShaderStore(original,"old-policy");
    ASSERT_TRUE(same); EXPECT_EQ(*same,original);
    const auto next=VideoCore::OpenCompatibleShaderStore(original,"new-policy");
    ASSERT_TRUE(next); EXPECT_NE(*next,original);
    EXPECT_EQ(VideoCore::ShaderStoreMarksPath(parent,"game",original,false),parent/"game.else-scope-fix");
    EXPECT_EQ(VideoCore::ShaderStoreMarksPath(parent,"game",*next,true),*next/"else-scope-fix");
    { std::ofstream(VideoCore::ShaderStoreMarksPath(parent,"game",*next,true)) << "new-marks"; }
    std::string old_marks;
    { std::ifstream input(parent/"game.else-scope-fix"); std::getline(input,old_marks); }
    EXPECT_EQ(old_marks,"old-marks");
    { std::ofstream(*next/"new.bin") << "new"; }
    const auto again=VideoCore::OpenCompatibleShaderStore(original,"new-policy");
    ASSERT_TRUE(again); EXPECT_EQ(*again,*next);
    EXPECT_TRUE(std::filesystem::exists(original/"sentinel.bin"));
    EXPECT_TRUE(std::filesystem::exists(parent/"shaders-pack.txt"));
    const auto third=VideoCore::OpenCompatibleShaderStore(original,"third-policy");
    ASSERT_TRUE(third); EXPECT_NE(*third,*next); EXPECT_NE(*third,original);
    EXPECT_TRUE(std::filesystem::exists(*next/"new.bin"));
    std::filesystem::remove(original/"sentinel.bin");
    std::filesystem::remove(original/"store-version.txt");
    std::filesystem::remove(*next/"new.bin");
    std::filesystem::remove(*next/"else-scope-fix");
    std::filesystem::remove(*next/"store-version.txt");
    std::filesystem::remove(*third/"store-version.txt");
    std::filesystem::remove(parent/"shaders-pack.txt");
    std::filesystem::remove(parent/"game.else-scope-fix");
    std::filesystem::remove(original); std::filesystem::remove(*next);
    std::filesystem::remove(*third); std::filesystem::remove(parent);
}

TEST(ShaderStorePolicy, NonDirectoryAndWriteFailureLeaveExistingFileUntouched) {
    const auto parent=std::filesystem::temp_directory_path() /
        ("ryty-store-invalid-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto file=parent/"not-a-directory";
    { std::ofstream(file) << "keep"; }
    EXPECT_FALSE(VideoCore::OpenCompatibleShaderStore(file/"child","policy"));
#ifdef _WIN32
    EXPECT_FALSE(VideoCore::OpenCompatibleShaderStore(parent/"invalid?name","policy"));
#endif
    std::string content; { std::ifstream input(file); std::getline(input,content); }
    EXPECT_EQ(content,"keep");
    std::filesystem::remove(file); std::filesystem::remove(parent);
}

TEST(ShaderStorePolicy, ConcurrentSamePolicyCreatorsPreserveOriginalAndReuseACompatibleStore) {
    const auto parent=std::filesystem::temp_directory_path() /
        ("ryty-store-race-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto original=parent/"store";
    ASSERT_TRUE(std::filesystem::create_directory(original));
    { std::ofstream(original/"store-version.txt") << "old\n"; }
    { std::ofstream(original/"sentinel") << "keep"; }
    std::array<std::optional<std::filesystem::path>,8> choices;
    std::vector<std::jthread> threads;
    for (size_t i=0;i<choices.size();++i)
        threads.emplace_back([&,i] { choices[i]=VideoCore::OpenCompatibleShaderStore(original,"new"); });
    threads.clear();
    for (const auto& choice:choices) ASSERT_TRUE(choice);
    const auto again=VideoCore::OpenCompatibleShaderStore(original,"new");
    ASSERT_TRUE(again);
    EXPECT_TRUE(std::ranges::any_of(choices,[&](const auto& choice) { return *choice==*again; }));
    std::string content; { std::ifstream input(original/"sentinel"); std::getline(input,content); }
    EXPECT_EQ(content,"keep");
    for (const auto& choice:choices) {
        std::filesystem::remove(*choice/"store-version.txt");
        std::filesystem::remove(*choice);
    }
    std::filesystem::remove(original/"sentinel");
    std::filesystem::remove(original/"store-version.txt");
    std::filesystem::remove(original); std::filesystem::remove(parent);
}

// FIX-SGT-394: a compatible sibling is found even when an earlier name is missing; no new store.
TEST(ShaderStorePolicy, CompatibleSiblingAfterAMissingNameIsUsed) {
    const auto parent=std::filesystem::temp_directory_path() /
        ("ryty-store-gap-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto original=parent/"store";
    auto v2=original; v2+=".v2";
    auto v6=original; v6+=".v6";
    ASSERT_TRUE(std::filesystem::create_directory(v2));
    ASSERT_TRUE(std::filesystem::create_directory(v6));
    { std::ofstream(v2/"store-version.txt") << "other\n"; }
    { std::ofstream(v6/"store-version.txt") << "current\n"; }
    const auto chosen=VideoCore::OpenCompatibleShaderStore(original,"current");
    ASSERT_TRUE(chosen);
    EXPECT_EQ(*chosen,v6);
    EXPECT_FALSE(std::filesystem::exists(original));
    // A version nobody has: the first free name, the base one.
    const auto fresh=VideoCore::OpenCompatibleShaderStore(original,"new");
    ASSERT_TRUE(fresh);
    EXPECT_EQ(*fresh,original);
    EXPECT_EQ(VideoCore::OpenCompatibleShaderStore(original,"current"),chosen);
    std::filesystem::remove_all(parent);
}

// PERF-SGT-443: the version kept in the store's pack (store-version.txt deleted, or moved in): the
// store is reopened in place, no new one made beside it. A pack without a version is never taken.
TEST(ShaderStorePolicy, VersionInThePackReopensTheStore) {
    const auto parent=std::filesystem::temp_directory_path() /
        ("ryty-store-pack-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(parent));
    const auto original=parent/"store";
    {
        auto pack=Storage::BlobPack::Open(original,Storage::BlobPack::Mode::Write);
        ASSERT_TRUE(pack);
        const std::string version="current\n";
        ASSERT_TRUE(pack->Put("store-version.txt",
            std::span{reinterpret_cast<const std::uint8_t*>(version.data()),version.size()}));
        const std::vector<std::uint8_t> blob(100,7);
        ASSERT_TRUE(pack->Put("g_0x0000000000000001.key",blob));
    }
    EXPECT_FALSE(std::filesystem::exists(original/"store-version.txt"));
    EXPECT_EQ(VideoCore::ShaderStoreVersionText(original),std::optional<std::string>{"current\n"});
    const auto chosen=VideoCore::OpenCompatibleShaderStore(original,"current");
    ASSERT_TRUE(chosen);
    EXPECT_EQ(*chosen,original);
    auto v1=original; v1+=".v1";
    EXPECT_FALSE(std::filesystem::exists(v1));
    // Held by a writer (the game running): still read.
    {
        auto held=Storage::BlobPack::Open(original,Storage::BlobPack::Mode::Write);
        ASSERT_TRUE(held && held->Writable());
        EXPECT_EQ(VideoCore::OpenCompatibleShaderStore(original,"current"),chosen);
    }
    // A pack with no version: left alone, a store of its own made beside it.
    const auto bare=parent/"bare";
    {
        auto pack=Storage::BlobPack::Open(bare,Storage::BlobPack::Mode::Write);
        ASSERT_TRUE(pack);
        ASSERT_TRUE(pack->Put("g_0x0000000000000002.key",std::vector<std::uint8_t>(10,1)));
    }
    EXPECT_FALSE(VideoCore::ShaderStoreVersionText(bare));
    const auto beside=VideoCore::OpenCompatibleShaderStore(bare,"current");
    ASSERT_TRUE(beside);
    auto bare_v1=bare; bare_v1+=".v1";
    EXPECT_EQ(*beside,bare_v1);
    // A removed version is gone.
    {
        auto pack=Storage::BlobPack::Open(original,Storage::BlobPack::Mode::Write);
        ASSERT_TRUE(pack && pack->Remove("store-version.txt"));
    }
    EXPECT_FALSE(VideoCore::ShaderStoreVersionText(original));
    std::filesystem::remove_all(parent);
}
