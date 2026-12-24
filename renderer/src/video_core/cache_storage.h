// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "video_core/blob_pack.h"
#include "video_core/shader_store_names.h"

namespace Storage {

/// FIX-018/020's marks: up to which stored permutation each program was translated before a fix.
[[nodiscard]] std::filesystem::path RetranslationMarksPath();

/// FEAT-SGT-324: blobs of the directory store that couldn't be written in this session (a full disk
/// or a locked file), so the preparation tour can tell whether what it recorded was stored.
[[nodiscard]] u64 BlobWriteFailures();

/// SHD-010 leaves another build's translations in the store (SHADGT_KEEP_SHADER_CACHE=1, or a build
/// that knows neither its commit nor its description).
[[nodiscard]] bool StoreMayHoldOtherBuilds();

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

/// PERF-SGT-443: another store's blobs, read only: its pack, then files of that name. Names are file
/// names (with the extension); blobs come back decoded (PERF-SGT-441).
class StoreReader {
public:
    explicit StoreReader(std::filesystem::path folder);
    bool Read(const std::string& file_name, std::vector<u8>& data) const;
    /// File names starting with `prefix` and ending with `extension`, and their write times.
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> List(
        std::string_view prefix, std::string_view extension) const;

private:
    std::filesystem::path folder;
    std::unique_ptr<BlobPack> pack;
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    void Open();
    /// D10: the store the old renderer fills, read-only next to the new renderer's own store.
    static DataBase& Legacy() {
        static DataBase legacy;
        return legacy;
    }
    /// D10: opens Legacy() for reading (not with an archived cache).
    void OpenLegacy();
    void Close();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    [[nodiscard]] bool UsesCompatibleSibling() const { return compatible_sibling; }
    [[nodiscard]] const std::filesystem::path& StorePath() const { return cache_path; }
    void FinishPreload();

    /// Queued for the store's writer. FIX-SGT-097: with `now` (a directory store only), written on
    /// the caller's thread instead; true then means that the file is in place (not flushed).
    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data, bool now = false);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data, bool now = false);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);
    /// Whether a blob is stored, without reporting a missing one (on-demand loading probes).
    [[nodiscard]] bool Exists(BlobType type, const std::string& name) const;

    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);
    /// FIX-SGT-442: extra stores and driver caches, deleted on the store's tidy thread (nothing
    /// is deleted when the store isn't open as a folder).
    void RemoveLater(std::vector<std::filesystem::path>&& paths);
    /// PERF-SGT-443: how many blobs of a type whose names start with `prefix` the store holds
    /// (packed or in files), as FEAT-SGT-322's fresh store check counts g_ pipelines.
    [[nodiscard]] std::size_t CountBlobs(BlobType type, std::string_view prefix) const;
    /// PERF-038: names (without extension) and modification times of the stored blobs of a
    /// type. Empty for an archived store.
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> ListBlobs(
        BlobType type) const;

    /// PERF-SGT-443: the store's own files (store-version.txt, recipe-perms.txt, the marks), kept
    /// in its pack under their names; a file of the name in the folder when the pack lacks it (or
    /// can't be written: another process has it). False when there is neither.
    /// `loose` false: the pack's copy only.
    bool ReadStoreFile(std::string_view name, std::vector<u8>& data, bool loose = true) const;
    std::string ReadStoreText(std::string_view name, bool loose = true) const;
    /// Into the pack (the folder's file of the name then deleted), else the file.
    bool WriteStoreFile(std::string_view name, std::span<const u8> data);
    bool AppendStoreFile(std::string_view name, std::span<const u8> data);
    /// Whether the store's files go to its pack (it is open for writing).
    [[nodiscard]] bool StoreFilesPacked() const { return pack && pack->Writable(); }
    /// The store files PERF-SGT-443 moves into the pack when the store opens.
    static constexpr std::string_view StoreFiles[] = {"store-version.txt", "recipe-perms.txt",
                                                      "recipe-export.txt", "recipe-imports.txt"};

private:
    void PackStoreSideFiles();

    /// FIX-SGT-311: the .meta and .spv names of a directory store, listed when it opens and noted
    /// by Save. A probe for an absent blob (8 after each program's stored permutations) then asks
    /// no file system: under Wine each one read the whole folder of ~20,000 files.
    /// SHADGT_STORE_NAME_INDEX=0: every probe asks the file system, as before.
    void ListBlobNames();
    [[nodiscard]] bool MayExist(BlobType type, const std::string& name) const;
    void NoteBlobName(BlobType type, const std::string& name);

    StoreNames blob_names;
    /// PERF-SGT-443: the store's pack (null for an archive or D10's old store); files of earlier
    /// builds in the folder are read when the pack lacks them.
    std::unique_ptr<BlobPack> pack;
    std::mutex store_files_mutex; // appends: read, then written whole

    std::jthread io_worker{};
    std::jthread tidy_worker{}; // FIX-SGT-442: deletes the extra stores
    std::filesystem::path cache_path{};
    bool opened{};
    bool archived{};
    bool compatible_sibling{};
};

} // namespace Storage
