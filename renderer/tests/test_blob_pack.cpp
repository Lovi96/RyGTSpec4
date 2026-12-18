// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-443: a folder's blobs in a few pack files.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "video_core/blob_pack.h"
#include "video_core/pack_dictionary.h"

namespace {
namespace fs = std::filesystem;
using Storage::BlobPack;

std::vector<std::uint8_t> Bytes(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t i = 0; i < size; ++i) bytes[i] = std::uint8_t(seed + i * 31 + (i >> 7));
    return bytes;
}

std::string BlobName(int i) {
    return "0x" + std::to_string(1000000 + i) + "_0.spv";
}

#ifdef _WIN32
// The writer of KilledWriterKeepsEveryPut: run as a child, it stores blobs, says how many after
// each Put returned, and is killed (no destructor, no flush, nothing closed).
const bool killed_writer = [] {
    const char* dir = std::getenv("SHADGT_PACK_TEST_WRITER");
    if (!dir || !*dir) return false;
    auto pack = BlobPack::Open(dir, BlobPack::Mode::Write);
    std::ofstream progress{fs::path{dir} / "progress.txt"};
    for (int i = 0; i < 300; ++i) {
        if (!pack->Put(BlobName(i), Bytes(5000 + i * 13, std::uint8_t(i)))) break;
        progress << i + 1 << '\n' << std::flush;
    }
    TerminateProcess(GetCurrentProcess(), 9);
    return true;
}();
#endif

struct TempDir {
    fs::path path = fs::temp_directory_path() /
                    ("shadgt-pack-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
    TempDir() { fs::remove_all(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

TEST(BlobPack, StoresReplacesAndLists) {
    TempDir dir;
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack && pack->Writable());
    const auto a = Bytes(70000, 1), b = Bytes(10, 2), c = Bytes(0, 3);
    EXPECT_TRUE(pack->Put("0x00000000000000AB.meta", a));
    EXPECT_TRUE(pack->Put("g_0x0000000000000001.key", b));
    EXPECT_TRUE(pack->Put("chunks\\00ff-10", c));
    std::vector<std::uint8_t> out;
    EXPECT_TRUE(pack->Get("0x00000000000000ab.meta", out)); // names without case, as Windows
    EXPECT_EQ(out, a);
    EXPECT_TRUE(pack->Get("chunks/00ff-10", out));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(pack->Get("missing.meta", out));
    EXPECT_FALSE(pack->Has("missing.meta"));
    EXPECT_TRUE(pack->Put("0x00000000000000ab.meta", b)); // replaced
    EXPECT_TRUE(pack->Get("0x00000000000000ab.meta", out));
    EXPECT_EQ(out, b);
    EXPECT_EQ(pack->Count(), 3u);
    EXPECT_EQ(pack->Count([](std::string_view n) { return n.ends_with(".key"); }), 1u);
    EXPECT_EQ(pack->LiveBytes(), 20u);
    const auto listed = pack->List([](std::string_view n) { return n.starts_with("g_"); });
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed[0].name, "g_0x0000000000000001.key");
}

TEST(BlobPack, ReopenedPackHasEverything) {
    TempDir dir;
    const auto old_time = BlobPack::Time::clock::now() - std::chrono::hours{5};
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        for (int i = 0; i < 200; ++i) ASSERT_TRUE(pack->Put(BlobName(i), Bytes(3000 + i, std::uint8_t(i)), old_time));
        EXPECT_TRUE(pack->Remove(BlobName(7)));
        EXPECT_TRUE(pack->Touch(BlobName(9)));
        EXPECT_TRUE(pack->Put(BlobName(11), Bytes(5, 5), old_time));
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Read);
    ASSERT_TRUE(pack);
    EXPECT_FALSE(pack->Writable());
    EXPECT_EQ(pack->Count(), 199u);
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(pack->Get(BlobName(7), out));
    EXPECT_TRUE(pack->Get(BlobName(11), out));
    EXPECT_EQ(out, Bytes(5, 5));
    for (int i : {0, 100, 199}) {
        EXPECT_TRUE(pack->Get(BlobName(i), out));
        EXPECT_EQ(out, Bytes(3000 + i, std::uint8_t(i)));
    }
    for (const auto& blob : pack->List()) {
        const bool touched = blob.name == BlobName(9);
        EXPECT_EQ(blob.time > old_time + std::chrono::hours{1}, touched) << blob.name;
    }
}

TEST(BlobPack, ATornIndexTailIsCutOff) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        for (int i = 0; i < 20; ++i) ASSERT_TRUE(pack->Put(BlobName(i), Bytes(100, std::uint8_t(i))));
    }
    const auto size = fs::file_size(dir.path / "pack.idx");
    {
        std::ofstream idx{dir.path / "pack.idx", std::ios::binary | std::ios::app};
        idx << "RPI1\x00\x00\x30"; // half an entry: the process killed while writing it
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack);
    EXPECT_EQ(pack->Count(), 20u);
    EXPECT_EQ(fs::file_size(dir.path / "pack.idx"), size); // cut back
    EXPECT_TRUE(pack->Put(BlobName(50), Bytes(9, 9)));
    pack.reset();
    pack = BlobPack::Open(dir.path, BlobPack::Mode::Read);
    EXPECT_EQ(pack->Count(), 21u);
}

TEST(BlobPack, AMissingIndexIsMadeFromTheData) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        for (int i = 0; i < 50; ++i) ASSERT_TRUE(pack->Put(BlobName(i), Bytes(777, std::uint8_t(i))));
        ASSERT_TRUE(pack->Put(BlobName(3), Bytes(12, 12))); // the later record wins
    }
    fs::remove(dir.path / "pack.idx");
    {
        // Half a record at the end of the data (killed before its index entry was written).
        std::ofstream dat{dir.path / "pack-000.dat", std::ios::binary | std::ios::app};
        dat << "RPK1\x05";
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack);
    EXPECT_EQ(pack->Count(), 50u);
    std::vector<std::uint8_t> out;
    EXPECT_TRUE(pack->Get(BlobName(3), out));
    EXPECT_EQ(out, Bytes(12, 12));
    EXPECT_TRUE(pack->Get(BlobName(49), out));
    EXPECT_EQ(out, Bytes(777, 49));
    EXPECT_TRUE(fs::exists(dir.path / "pack.idx"));
}

TEST(BlobPack, DamagedDataIsRefused) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        ASSERT_TRUE(pack->Put("a.spv", Bytes(4000, 1)));
        ASSERT_TRUE(pack->Put("b.spv", Bytes(4000, 2)));
    }
    {
        std::fstream dat{dir.path / "pack-000.dat", std::ios::binary | std::ios::in | std::ios::out};
        dat.seekp(100); // inside a.spv's data
        dat.put('\x7f');
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Read);
    std::vector<std::uint8_t> out;
    EXPECT_FALSE(pack->Get("a.spv", out));
    EXPECT_TRUE(out.empty());
    EXPECT_TRUE(pack->Get("b.spv", out));
}

TEST(BlobPack, ASecondWriterOpensReadOnly) {
    TempDir dir;
    auto first = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(first->Put("a.key", Bytes(10, 1)));
    auto second = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(second);
    EXPECT_TRUE(first->Writable());
    EXPECT_FALSE(second->Writable());
    EXPECT_FALSE(second->Put("b.key", Bytes(10, 2)));
    EXPECT_TRUE(second->Has("a.key"));
    first.reset();
    second.reset();
    EXPECT_TRUE(BlobPack::Open(dir.path, BlobPack::Mode::Write)->Writable());
}

TEST(BlobPack, ChunksPutAtOnceAreStoredOnce) {
    TempDir dir;
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    std::vector<std::jthread> threads;
    std::atomic<int> failed{0};
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 200; ++i) {
                if (!pack->PutIfAbsent("chunks/" + std::to_string(i), Bytes(2000, std::uint8_t(i)))) ++failed;
            }
        });
    }
    threads.clear();
    EXPECT_EQ(failed.load(), 0);
    EXPECT_EQ(pack->Count(), 200u);
    EXPECT_EQ(pack->FileBytes(), pack->LiveBytes() + 200u * (20 + std::string{"chunks/"}.size()) +
                                     [] { std::size_t n = 0; for (int i = 0; i < 200; ++i) n += std::to_string(i).size(); return n; }());
}

#ifdef _WIN32
TEST(BlobPack, LooseFilesMoveIntoThePack) {
    TempDir dir;
    fs::create_directories(dir.path / "chunks");
    const auto write = [](const fs::path& path, const std::vector<std::uint8_t>& bytes) {
        std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(bytes.data()),
                                                    std::streamsize(bytes.size()));
    };
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours{30};
    write(dir.path / "00000000000000aa.vkpc", Bytes(100, 1));
    fs::last_write_time(dir.path / "00000000000000aa.vkpc", old_time);
    write(dir.path / "chunks" / "00ff-40", Bytes(64, 2));
    write(dir.path / "00000000000000bb.vkpc", Bytes(50, 3)); // older than the pack's
    write(dir.path / "store-version.txt", Bytes(5, 4));      // not a blob: stays
    write(dir.path / "00000000000000cc.vkpc.tmp-3", Bytes(5, 5)); // a writer's leftover: stays
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack && pack->Writable());
    ASSERT_TRUE(pack->Put("00000000000000bb.vkpc", Bytes(60, 6)));
    const auto result = Storage::PackLooseFiles(
        *pack, dir.path, true,
        [](std::string_view n) { return n.ends_with(".vkpc") || n.starts_with("chunks/"); },
        [](std::string_view, std::vector<std::uint8_t>&& raw) {
            raw.push_back(0xEE); // the encoding is what's stored
            return std::move(raw);
        },
        std::stop_token{});
    EXPECT_EQ(result.packed, 2u);
    EXPECT_EQ(result.stale, 1u);
    EXPECT_EQ(result.failed, 0u);
    std::vector<std::uint8_t> out, expected = Bytes(100, 1);
    expected.push_back(0xEE);
    EXPECT_TRUE(pack->Get("00000000000000aa.vkpc", out));
    EXPECT_EQ(out, expected);
    EXPECT_TRUE(pack->Get("chunks/00ff-40", out));
    EXPECT_TRUE(pack->Get("00000000000000bb.vkpc", out));
    EXPECT_EQ(out, Bytes(60, 6)); // the pack's won
    const auto listed = pack->List([](std::string_view n) { return n == "00000000000000aa.vkpc"; });
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_LT(std::chrono::abs(listed[0].time - old_time), std::chrono::seconds{2}); // time kept
    EXPECT_FALSE(fs::exists(dir.path / "00000000000000aa.vkpc"));
    EXPECT_FALSE(fs::exists(dir.path / "00000000000000bb.vkpc"));
    EXPECT_FALSE(fs::exists(dir.path / "chunks")); // emptied, removed
    EXPECT_TRUE(fs::exists(dir.path / "store-version.txt"));
    EXPECT_TRUE(fs::exists(dir.path / "00000000000000cc.vkpc.tmp-3"));
}

TEST(BlobPack, ADroppedFileLeavesAGap) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        ASSERT_TRUE(pack->Put("a", Bytes(100, 1)));
        ASSERT_TRUE(pack->Put("b", Bytes(100, 2)));
        EXPECT_EQ(pack->Roll(), 1u);
        EXPECT_FALSE(pack->DropFile(0)); // still holds a and b
        std::vector<std::uint8_t> out;
        for (const auto& blob : pack->ListFile(0)) {
            ASSERT_TRUE(pack->Get(blob.name, out));
            EXPECT_TRUE(pack->PutIfUnchanged(blob.name, out, blob.time, BlobPack::CheckOf(blob.name, out)));
        }
        EXPECT_FALSE(pack->PutIfUnchanged("a", Bytes(5, 9), BlobPack::Time::clock::now(), 1234)); // not that
        EXPECT_TRUE(pack->DropFile(0));
        EXPECT_FALSE(fs::exists(dir.path / "pack-000.dat"));
        ASSERT_TRUE(pack->Get("a", out));
        EXPECT_EQ(out, Bytes(100, 1));
        ASSERT_TRUE(pack->Put("c", Bytes(10, 3)));
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack);
    EXPECT_EQ(pack->Count(), 3u);
    std::vector<std::uint8_t> out;
    EXPECT_TRUE(pack->Get("b", out));
    EXPECT_EQ(out, Bytes(100, 2));
    EXPECT_TRUE(pack->Get("c", out));
    EXPECT_EQ(pack->DataFileCount(), 2u);
}

TEST(BlobPack, AnEmptiedFileIsDroppedAtOpen) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        ASSERT_TRUE(pack->Put("a", Bytes(100, 1)));
        pack->Roll();
        ASSERT_TRUE(pack->Put("a", Bytes(100, 2))); // file 0 holds nothing live now
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    EXPECT_FALSE(fs::exists(dir.path / "pack-000.dat"));
    std::vector<std::uint8_t> out;
    EXPECT_TRUE(pack->Get("a", out));
    EXPECT_EQ(out, Bytes(100, 2));
}

// Chunks much like each other, as a driver's pipelines: a few shared blocks, each chunk some of
// them with its own bytes mixed in.
std::vector<std::uint8_t> LikeChunk(int i) {
    std::mt19937 random{std::uint32_t(i)};
    std::vector<std::uint8_t> chunk;
    for (int part = 0; part < 12; ++part) {
        const auto block = Bytes(2048, std::uint8_t(random() % 6 * 41));
        chunk.insert(chunk.end(), block.begin(), block.end());
        for (int n = 0; n < 200; ++n) chunk.push_back(std::uint8_t(random()));
    }
    return chunk;
}

TEST(BlobPack, ChunksAreCompressedWithTheDictionary) {
    TempDir dir;
    std::vector<std::vector<std::uint8_t>> chunks;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        for (int i = 0; i < 400; ++i) {
            chunks.push_back(LikeChunk(i));
            ASSERT_TRUE(pack->Put("chunks/" + std::to_string(i), chunks.back()));
        }
        ASSERT_TRUE(pack->Put("0001.vkpc", Bytes(50, 7)));
        const auto before = pack->FileBytes();
        Storage::PackDictionaries dicts{*pack};
        const auto result = Storage::CompressPackChunks(*pack, dicts, "chunks/", 100, std::stop_token{});
        EXPECT_TRUE(result.trained);
        EXPECT_TRUE(result.done);
        EXPECT_EQ(result.files, 1u);
        EXPECT_GT(result.chunks, 300u);
        EXPECT_LT(pack->FileBytes(), before / 2);
        EXPECT_FALSE(fs::exists(dir.path / "pack-000.dat"));
        ASSERT_TRUE(dicts.Current());
        // A new chunk is compressed as it is stored; read back as it was.
        const auto stored = dicts.Encode(LikeChunk(1000));
        EXPECT_LT(stored.size(), LikeChunk(1000).size());
    }
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    const Storage::PackDictionaries dicts{*pack};
    std::vector<std::uint8_t> out;
    for (int i = 0; i < 400; ++i) {
        ASSERT_TRUE(pack->Get("chunks/" + std::to_string(i), out));
        dicts.Decode(out, chunks[i].size());
        ASSERT_EQ(out, chunks[i]) << i;
    }
    ASSERT_TRUE(pack->Get("0001.vkpc", out));
    EXPECT_EQ(out, Bytes(50, 7)); // not a chunk: as it was
    EXPECT_FALSE(pack->Has("zdict/pass"));
    // Nothing more to do.
    Storage::PackDictionaries again{*pack};
    const auto second = Storage::CompressPackChunks(*pack, again, "chunks/", 100, std::stop_token{});
    EXPECT_TRUE(second.done);
    EXPECT_EQ(second.files, 0u);
}

TEST(BlobPack, KilledWriterKeepsEveryPut) {
    TempDir dir;
    fs::create_directories(dir.path);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    SetEnvironmentVariableW(L"SHADGT_PACK_TEST_WRITER", dir.path.c_str());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + std::wstring{self} + L"\" --gtest_filter=None";
    ASSERT_TRUE(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi));
    SetEnvironmentVariableW(L"SHADGT_PACK_TEST_WRITER", nullptr);
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    EXPECT_EQ(code, 9u);
    int stored = 0;
    std::ifstream progress{dir.path / "progress.txt"};
    for (int n; progress >> n;) stored = n;
    EXPECT_EQ(stored, 300);
    auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
    ASSERT_TRUE(pack && pack->Writable()); // the killed writer's lock is gone with it
    EXPECT_EQ(pack->Count(), std::size_t(stored));
    std::vector<std::uint8_t> out;
    for (int i = 0; i < stored; ++i) {
        ASSERT_TRUE(pack->Get(BlobName(i), out)) << i;
        ASSERT_EQ(out, Bytes(5000 + i * 13, std::uint8_t(i))) << i;
    }
}
#endif

// PERF-SGT-443: one blob read without opening the pack (a store's version, the pack held or not).
TEST(BlobPack, PeekReadsOneBlob) {
    TempDir dir;
    {
        auto pack = BlobPack::Open(dir.path, BlobPack::Mode::Write);
        ASSERT_TRUE(pack);
        ASSERT_TRUE(pack->Put("store-version.txt", Bytes(20, 1)));
        for (int i = 0; i < 50; ++i) ASSERT_TRUE(pack->Put(BlobName(i), Bytes(300, std::uint8_t(i))));
        ASSERT_TRUE(pack->Put("Store-Version.txt", Bytes(30, 2))); // stored again
        std::vector<std::uint8_t> out;
        ASSERT_TRUE(BlobPack::Peek(dir.path, "store-version.txt", out)); // while held
        EXPECT_EQ(out, Bytes(30, 2));
        ASSERT_TRUE(pack->Remove(BlobName(3)));
    }
    std::vector<std::uint8_t> out;
    EXPECT_TRUE(BlobPack::Peek(dir.path, BlobName(7), out));
    EXPECT_EQ(out, Bytes(300, 7));
    EXPECT_FALSE(BlobPack::Peek(dir.path, BlobName(3), out));
    EXPECT_FALSE(BlobPack::Peek(dir.path, "missing", out));
    EXPECT_FALSE(BlobPack::Peek(dir.path / "nothing", "store-version.txt", out));
}
} // namespace
