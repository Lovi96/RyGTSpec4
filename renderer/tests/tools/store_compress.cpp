// SPDX-License-Identifier: GPL-2.0-or-later
// PERF-SGT-441: compresses the raw .spv and .meta blobs of an existing shader store into zstd
// frames, the form the renderer now writes. Run it with the game closed. Each file is replaced only
// by a frame that decompresses back to the same bytes, through a temporary file and a rename, and
// keeps its write time (the precompile builds the most recently used pipelines first).
// .key files and everything else are left as they are.
//
// PERF-SGT-443: --pack moves the folder's blobs into its pack (BlobPack), for a shader store
// (.spv, .meta compressed as above, .key) or a driver cache (<key>.vkpc and chunks/*). Every blob
// is read back from the pack and compared, a driver cache's pipelines are put together from the
// pack alone and checked against their XXH3, and the pack is flushed to the disk; only then are
// the loose files deleted. Write times are kept. The text files stay. The game holds the pack's
// lock while it runs: the tool refuses a pack it can't write.
//
// Usage: shadgt_store_compress <folder> [--pack [--keep-loose]] [--level N] [--threads N]
//                              [--dry-run] [--clean-temp]
//   --level       zstd level (default 12; reading back is as fast at any level)
//   --clean-temp  also deletes the writer's leftovers (<blob>.tmp-<n>) of an interrupted session
//   --keep-loose  packs and checks, but leaves the loose files
//   --compress-chunks  a driver cache's pack: trains its chunk dictionary and writes the chunks
//                      again compressed (as the game does in the background), then checks every
//                      pipeline comes together
//   --check       a driver cache's pack: checks every pipeline comes together

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <cstring>
#include <mutex>
#include <xxhash.h>

#include "video_core/blob_pack.h"
#include "video_core/pack_dictionary.h"
#include "video_core/shader_store_codec.h"

namespace fs = std::filesystem;
namespace Codec = Storage::Codec;

namespace {

bool ReadFile(const fs::path& path, std::vector<std::uint8_t>& bytes) {
    std::ifstream in{path, std::ios::binary};
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const auto size = std::streamoff(in.tellg());
    if (size < 0) return false;
    bytes.resize(std::size_t(size));
    in.seekg(0);
    return size == 0 || bool(in.read(reinterpret_cast<char*>(bytes.data()), size));
}

bool WriteFile(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    out.close();
    return bool(out);
}

bool IsWriterTemp(const fs::path& path) {
    // <name>.meta.tmp-12 / <name>_0.spv.tmp-7 (PublishShaderBlob)
    const auto ext = path.extension().string();
    return ext.starts_with(".tmp-") || ext == ".tmp-zc";
}

template <typename Work>
void RunPool(std::size_t count, unsigned threads, Work&& work) {
    std::atomic<std::size_t> next{0};
    std::vector<std::jthread> pool;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&] {
            for (std::size_t i; (i = next.fetch_add(1)) < count;) work(i);
        });
    }
}

// PERF-SGT-443: a driver cache's pipeline from the pack alone, checked whole.
bool PipelineFromPack(const Storage::BlobPack& pack, const Storage::PackDictionaries& dicts,
                      const std::string& index_name) {
    std::vector<std::uint8_t> index, piece;
    if (!pack.Get(index_name, index) || index.size() < 24) return false;
    std::uint32_t magic, count;
    std::uint64_t size, hash;
    std::memcpy(&magic, index.data(), 4);
    std::memcpy(&size, index.data() + 4, 8);
    std::memcpy(&hash, index.data() + 12, 8);
    std::memcpy(&count, index.data() + 20, 4);
    if (magic != 0x31434350 || index.size() != 24 + std::size_t{count} * 12) return false;
    XXH3_state_t* state = XXH3_createState();
    XXH3_64bits_reset(state);
    std::uint64_t total = 0;
    bool ok = true;
    for (std::uint32_t i = 0; ok && i < count; ++i) {
        std::uint64_t chunk_hash;
        std::uint32_t chunk_size;
        std::memcpy(&chunk_hash, index.data() + 24 + i * 12, 8);
        std::memcpy(&chunk_size, index.data() + 32 + i * 12, 4);
        char name[64];
        std::snprintf(name, sizeof(name), "chunks/%016llx-%x",
                      static_cast<unsigned long long>(chunk_hash), chunk_size);
        ok = pack.Get(name, piece);
        if (ok) dicts.Decode(piece, chunk_size);
        ok = ok && piece.size() == chunk_size;
        if (ok) {
            XXH3_64bits_update(state, piece.data(), piece.size());
            total += piece.size();
        }
    }
    ok = ok && total == size && XXH3_64bits_digest(state) == hash;
    XXH3_freeState(state);
    return ok;
}

// A shader store: store-version.txt in the folder, or in its pack (PERF-SGT-443).
bool IsShaderStore(const fs::path& folder) {
    std::error_code ec;
    std::vector<std::uint8_t> version;
    return fs::exists(folder / "store-version.txt", ec) ||
           Storage::BlobPack::Peek(folder, "store-version.txt", version);
}

int Pack(const fs::path& folder, int level, unsigned threads, bool dry_run, bool keep_loose) {
    std::error_code ec;
    const bool shader_store = IsShaderStore(folder);
    struct Loose {
        fs::path path;
        std::string name;
    };
    std::vector<Loose> files;
    std::uint64_t pipelines = 0;
    const auto add = [&](const fs::path& path, const std::string& name) {
        files.push_back({path, Storage::PackName(name)});
    };
    for (fs::directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        const auto ext = path.extension().string();
        if (it->is_regular_file()) {
            if (IsWriterTemp(path)) continue;
            if (shader_store ? (ext == ".spv" || ext == ".meta" || ext == ".key") : ext == ".vkpc") {
                add(path, path.filename().string());
                pipelines += ext == ".vkpc";
            }
        } else if (!shader_store && it->is_directory() && path.filename() == "chunks") {
            std::error_code chunk_ec;
            for (fs::directory_iterator c{path, chunk_ec}, cend; !chunk_ec && c != cend;
                 c.increment(chunk_ec)) {
                if (c->is_regular_file() && !IsWriterTemp(c->path())) {
                    add(c->path(), "chunks/" + c->path().filename().string());
                }
            }
            if (chunk_ec) ec = chunk_ec;
        }
    }
    if (ec) {
        std::fprintf(stderr, "can't list %s: %s\n", folder.string().c_str(), ec.message().c_str());
        return 1;
    }
    std::printf("%zu loose blobs in %s (%s)%s\n", files.size(), folder.string().c_str(),
                shader_store ? "shader store" : "driver cache", dry_run ? " (dry run)" : "");
    if (dry_run || files.empty()) return 0;
    auto pack = Storage::BlobPack::Open(folder, Storage::BlobPack::Mode::Write);
    if (!pack || !pack->Writable()) {
        std::fprintf(stderr, "can't write the pack in %s (is the game running?)\n",
                     folder.string().c_str());
        return 1;
    }
    std::printf("pack before: %zu blobs\n", pack->Count());

    std::atomic<std::uint64_t> stored{0}, present{0}, failed{0}, before{0}, after{0};
    std::vector<std::uint8_t> ok(files.size(), 0);
    const auto start = std::chrono::steady_clock::now();
    RunPool(files.size(), threads, [&](std::size_t i) {
        const auto& file = files[i];
        std::vector<std::uint8_t> raw, back;
        if (!ReadFile(file.path, raw)) { ++failed; return; }
        if (pack->Has(file.name)) {
            // Written by the game since (the pack is read first): the loose file is stale.
            ++present;
            ok[i] = 1;
            return;
        }
        std::error_code time_ec;
        const auto time = fs::last_write_time(file.path, time_ec);
        if (time_ec) { ++failed; return; }
        std::vector<std::uint8_t> data = raw;
        const auto ext = file.path.extension();
        if (shader_store && (ext == ".spv" || ext == ".meta") && !Codec::IsCompressed(raw) && level > 0) {
            auto frame = Codec::Compress(raw, level);
            if (!frame.empty() && frame.size() < raw.size() && Codec::Decompress(frame, back) &&
                back == raw) {
                data = std::move(frame);
            }
        }
        if (!pack->Put(file.name, data, time) || !pack->Get(file.name, back) || back != data) {
            ++failed;
            return;
        }
        before += raw.size();
        after += data.size();
        ok[i] = 1;
        if (const auto n = ++stored; n % 50000 == 0) {
            std::printf("  %llu packed\n", static_cast<unsigned long long>(n));
            std::fflush(stdout);
        }
    });
    if (!pack->Sync()) {
        std::fprintf(stderr, "can't flush the pack: the loose files are kept\n");
        return 1;
    }
    std::atomic<std::uint64_t> broken{0};
    if (!shader_store) {
        std::vector<std::size_t> indexes;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (files[i].name.ends_with(".vkpc")) indexes.push_back(i);
        }
        const Storage::PackDictionaries dicts{*pack};
        RunPool(indexes.size(), threads, [&](std::size_t n) {
            if (!PipelineFromPack(*pack, dicts, files[indexes[n]].name)) ++broken;
        });
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("packed %llu, in the pack already %llu, failed %llu in %.0f s; %.0f MB -> %.0f MB\n",
                static_cast<unsigned long long>(stored.load()), static_cast<unsigned long long>(present.load()),
                static_cast<unsigned long long>(failed.load()), seconds, before.load() / 1048576.0,
                after.load() / 1048576.0);
    if (!shader_store) {
        std::printf("pipelines: %llu loose, %zu in the pack, %llu not put together from the pack\n",
                    static_cast<unsigned long long>(pipelines),
                    pack->Count([](std::string_view n) { return n.ends_with(".vkpc"); }),
                    static_cast<unsigned long long>(broken.load()));
    }
    std::printf("pack after: %zu blobs, %.0f MB in its files\n", pack->Count(), pack->FileBytes() / 1048576.0);
    if (failed.load() || keep_loose) {
        std::printf("loose files kept%s\n", failed.load() ? " (failures)" : "");
        return failed.load() ? 1 : 0;
    }
    // A pipeline that doesn't come together from the pack didn't from the files either (its blobs
    // are the same bytes): reported, not a reason to keep the files.
    std::uint64_t removed = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        std::error_code remove_ec;
        if (ok[i] && fs::remove(files[i].path, remove_ec)) ++removed;
    }
    if (!shader_store) {
        std::error_code remove_ec;
        fs::remove(folder / "chunks", remove_ec); // only when empty
    }
    std::printf("deleted %llu loose files\n", static_cast<unsigned long long>(removed));
    return 0;
}

// Every pipeline of a driver cache's pack put together and checked.
std::uint64_t CheckPipelines(const Storage::BlobPack& pack, unsigned threads, std::size_t& total) {
    const Storage::PackDictionaries dicts{pack};
    const auto indexes = pack.List([](std::string_view n) { return n.ends_with(".vkpc"); });
    total = indexes.size();
    std::atomic<std::uint64_t> broken{0};
    RunPool(indexes.size(), threads, [&](std::size_t n) {
        if (!PipelineFromPack(pack, dicts, indexes[n].name)) ++broken;
    });
    return broken.load();
}

int CompressChunks(const fs::path& folder, unsigned threads, bool check_only) {
    auto pack = Storage::BlobPack::Open(folder, Storage::BlobPack::Mode::Write);
    if (!pack || !pack->Writable()) {
        std::fprintf(stderr, "can't write the pack in %s (is the game running?)\n", folder.string().c_str());
        return 1;
    }
    std::size_t total = 0;
    if (!check_only) {
        const auto start = std::chrono::steady_clock::now();
        std::printf("pack: %zu blobs, %.0f MB in its files\n", pack->Count(), pack->FileBytes() / 1048576.0);
        Storage::PackDictionaries dicts{*pack};
        const auto result = Storage::CompressPackChunks(*pack, dicts, "chunks/", 20000, std::stop_token{});
        std::printf("%s; %u files written again, %llu chunks %.0f MB -> %.0f MB%s in %.0f s\n",
                    result.trained ? "dictionary trained" : "dictionary there already", result.files,
                    static_cast<unsigned long long>(result.chunks), result.bytes_before / 1048576.0,
                    result.bytes_after / 1048576.0, result.done ? "" : " (not finished)",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        std::printf("pack: %zu blobs, %.0f MB in its files\n", pack->Count(), pack->FileBytes() / 1048576.0);
    }
    const auto broken = CheckPipelines(*pack, threads, total);
    std::printf("pipelines: %zu, %llu not put together\n", total, static_cast<unsigned long long>(broken));
    return broken ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: shadgt_store_compress <store folder> [--level N] [--threads N] "
                             "[--dry-run] [--clean-temp]\n");
        return 2;
    }
    const fs::path store = argv[1];
    int level = 12;
    unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    bool dry_run = false, clean_temp = false, pack = false, keep_loose = false, compress_chunks = false,
         check = false;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--level" && i + 1 < argc) level = std::atoi(argv[++i]);
        else if (arg == "--threads" && i + 1 < argc) threads = unsigned(std::max(1, std::atoi(argv[++i])));
        else if (arg == "--dry-run") dry_run = true;
        else if (arg == "--clean-temp") clean_temp = true;
        else if (arg == "--pack") pack = true;
        else if (arg == "--keep-loose") keep_loose = true;
        else if (arg == "--compress-chunks") compress_chunks = true;
        else if (arg == "--check") check = true;
        else { std::fprintf(stderr, "unknown argument %s\n", arg.c_str()); return 2; }
    }
    std::error_code ec;
    if (compress_chunks || check) return CompressChunks(store, threads, check && !compress_chunks);
    if (pack) return Pack(store, level, threads, dry_run, keep_loose);
    if (!IsShaderStore(store)) {
        std::fprintf(stderr, "%s is not a shader store (no store-version.txt)\n", store.string().c_str());
        return 2;
    }

    std::vector<fs::path> files;
    std::uint64_t temps = 0, temp_bytes = 0;
    for (fs::directory_iterator it{store, ec}, end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        const auto& path = it->path();
        if (IsWriterTemp(path)) {
            ++temps;
            std::error_code size_ec;
            temp_bytes += it->file_size(size_ec);
            if (clean_temp && !dry_run) fs::remove(path, size_ec);
            continue;
        }
        const auto ext = path.extension();
        if (ext == ".spv" || ext == ".meta") files.push_back(path);
    }
    if (ec) {
        std::fprintf(stderr, "can't list %s: %s\n", store.string().c_str(), ec.message().c_str());
        return 1;
    }
    std::printf("%zu .spv/.meta files in %s; level %d, %u threads%s\n", files.size(),
                store.string().c_str(), level, threads, dry_run ? " (dry run)" : "");

    std::atomic<std::size_t> next{0};
    std::atomic<std::uint64_t> done{0}, already{0}, failed{0}, kept_raw{0}, before{0}, after{0};
    const auto start = std::chrono::steady_clock::now();
    auto work = [&] {
        std::vector<std::uint8_t> raw, check;
        for (std::size_t i; (i = next.fetch_add(1)) < files.size();) {
            const auto& path = files[i];
            if (!ReadFile(path, raw)) { ++failed; continue; }
            if (Codec::IsCompressed(raw)) {
                ++already;
                before += raw.size();
                after += raw.size();
                continue;
            }
            const auto frame = Codec::Compress(raw, level);
            if (frame.empty() || frame.size() >= raw.size()) {
                ++kept_raw;
                before += raw.size();
                after += raw.size();
                continue;
            }
            if (!Codec::Decompress(frame, check) || check != raw) { ++failed; continue; }
            before += raw.size();
            after += frame.size();
            if (!dry_run) {
                std::error_code file_ec;
                const auto time = fs::last_write_time(path, file_ec);
                auto temp = path;
                temp += ".tmp-zc";
                if (file_ec || !WriteFile(temp, frame)) { fs::remove(temp, file_ec); ++failed; continue; }
                fs::last_write_time(temp, time, file_ec);
                fs::rename(temp, path, file_ec);
                if (file_ec) { fs::remove(temp, file_ec); ++failed; continue; }
            }
            if (const auto n = ++done; n % 20000 == 0) {
                std::printf("  %llu compressed\n", static_cast<unsigned long long>(n));
                std::fflush(stdout);
            }
        }
    };
    {
        std::vector<std::jthread> pool;
        for (unsigned t = 0; t < threads; ++t) pool.emplace_back(work);
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("compressed %llu, already compressed %llu, left raw %llu, failed %llu in %.0f s\n",
                static_cast<unsigned long long>(done.load()), static_cast<unsigned long long>(already.load()),
                static_cast<unsigned long long>(kept_raw.load()), static_cast<unsigned long long>(failed.load()),
                seconds);
    std::printf("%.0f MB -> %.0f MB\n", before.load() / 1048576.0, after.load() / 1048576.0);
    std::printf("writer leftovers (.tmp-N): %llu, %.1f MB%s\n", static_cast<unsigned long long>(temps),
                temp_bytes / 1048576.0, temps && clean_temp && !dry_run ? ", deleted" : "");
    return failed.load() ? 1 : 0;
}
