// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bindless_switch.h"
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include "common/diagnostics.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/polyfill_thread.h"
#include "common/scm_rev.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/bindless_rows.h"
#include "shader_recompiler/direct_learning.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/lane_read_policy.h"

#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/cache_storage.h"
#include "video_core/shader_store_codec.h"
#include "video_core/shader_store_prune.h"
#include "video_core/shader_store_file.h"
#include "video_core/shader_store_policy.h"
#include "video_core/deferred_task_queue.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/shader_capture.h" // FEAT-SGT-324
#include <xxhash.h>                                    // FEAT-SGT-324

#include <miniz.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <iterator>
#include <mutex>
#include <queue>

namespace {

Storage::DeferredTaskQueue<std::packaged_task<void()>> requests;
std::atomic_bool directory_writes_paused{};
std::atomic_bool reported_blob_error{}; // FIX-SGT-097: not only the I/O worker writes blobs.
std::atomic<u64> blob_write_failures{};  // FEAT-SGT-324

mz_zip_archive zip_ar{};
bool ar_is_read_only{true};

// FIX-SGT-442: what the tidy thread is to delete.
std::mutex removals_mutex;
std::condition_variable_any removals_queued;
std::vector<std::filesystem::path> removals;

} // namespace

namespace Storage {

namespace {

// SHD-010 (shadgt7) cleared a store filled by another renderer build. FIX-271 keeps that intent
// without build or GPU identity purges: stores carry a translation version (FIX-213) and an
// incompatible store is preserved while a compatible numbered sibling is opened instead.

// Tests: a store of its own for this tag. A test keeps one store per renderer and switches.
// NEO-GT7-007: SHADGT_NEO_SDWA_CMP=0 translates SDWA compares the old way (to VCC), which breaks the
// PS4 Pro checkerboard resolve; those translations get a store of their own, so a session run once
// with the switch leaves nothing wrong in the usual store. Only with the Pro mode's switch
// (SHADGT_NEO=1; ryGT7's libkernel reads the same switch as RYGT_NEO, which SWITCH-001 hands
// on under this name): the base mode has no SDWA, so its store stays.
std::string StoreTag() {
    const char* env = std::getenv("SHADGT_SHADER_STORE_TAG");
    std::string tag = env && *env ? std::string{"-"} + env : std::string{};
    // NEO-GTS-505: whatever turned the Pro mode on (GT Sport's SHADGT_PS4_PRO or config too):
    // the base mode has no SDWA, so the tag costs it nothing.
    const char* sdwa = std::getenv("SHADGT_NEO_SDWA_CMP");
    if (sdwa && sdwa[0] == '0') {
        tag += "-sdwa-vcc";
    }
    return tag;
}

} // namespace

std::filesystem::path RetranslationMarksPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           fmt::format("{}{}.else-scope-fix", Common::ElfInfo::Instance().GameSerial(), StoreTag());
}

bool StoreMayHoldOtherBuilds() {
    // FIX-271: stores are never cleared for another build, so they may always hold its
    // translations (FIX-GT7-055's retranslation checks stay on).
    return true;
}

void ProcessIO(const std::stop_token& stoken) {
    Common::SetCurrentThreadName("shadGT:PipelineCacheIO");

    while (auto request = requests.Pop(stoken)) {
        if (request->valid()) (*request)();
    }
}

// PERF-SGT-443: the store's files of earlier builds (and of D10's old store) moved into its pack.
void PackStoreFiles(BlobPack* pack, const std::filesystem::path& folder, const std::stop_token& stop) {
    if (!pack || !pack->Writable()) return;
    const auto start = std::chrono::steady_clock::now();
    const auto result = PackLooseFiles(
        *pack, folder, false,
        [](std::string_view name) {
            return name.ends_with(".spv") || name.ends_with(".meta") || name.ends_with(".key");
        },
        [](std::string_view name, std::vector<u8>&& raw) {
            if ((name.ends_with(".spv") || name.ends_with(".meta")) && !Codec::IsCompressed(raw)) {
                return Codec::Encode(raw, Codec::WriteLevel());
            }
            return std::move(raw);
        },
        stop);
    if (result.packed || result.stale || result.failed) {
        LOG_WARNING(Render, "PERF-SGT-443: {} files of {} moved into its pack, {} older than the "
                            "pack's deleted, {} failed (left as files) in {} s",
                    result.packed, folder.string(), result.stale, result.failed,
                    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start)
                        .count());
    }
}

// FIX-SGT-442: deletes the extra stores on a low-priority thread, beside the precompile. A deletion a shutdown stops goes on at the next start.
void TidyStores(const std::stop_token& stop, BlobPack* pack, std::filesystem::path folder) {
    Common::SetCurrentThreadName("shadGT:StoreTidy");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    PackStoreFiles(pack, folder, stop);
    while (!stop.stop_requested()) {
        std::filesystem::path path;
        {
            std::unique_lock lock{removals_mutex};
            if (!removals_queued.wait(lock, stop, [] { return !removals.empty(); })) return;
            path = std::move(removals.back());
            removals.pop_back();
        }
        const auto start = std::chrono::steady_clock::now();
        const bool gone = Prune::Remove(path, stop);
        LOG_WARNING(Render, "FIX-SGT-442: {} {} ({} s); a game keeps {} driver caches and {} shader "
                            "stores (SHADGT_STORE_KEEP)",
                    gone ? "deleted" : "could not delete all of", path.string(),
                    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start)
                        .count(),
                    Prune::KeepCount(), Prune::KeepStores());
    }
}

constexpr std::string GetBlobFileExtension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta: {
        return "meta";
    }
    case BlobType::ShaderBinary: {
        return "spv";
    }
    case BlobType::PipelineKey: {
        return "key";
    }
    case BlobType::ShaderProfile: {
        return "bin";
    }
    default:
        UNREACHABLE();
    }
}

// FIX-SGT-311: only DataBase writes these two kinds into a directory store (ImportForeignPipelines
// writes .key files itself), so every one on disk is in DataBase::blob_names.
bool NameListed(BlobType type) {
    return type == BlobType::ShaderMeta || type == BlobType::ShaderBinary;
}

/// PERF-SGT-441: the blobs kept as zstd frames in a directory store (the archive compresses its own).
bool Compressed(BlobType type) {
    return type == BlobType::ShaderMeta || type == BlobType::ShaderBinary;
}

/// The name a blob has in the folder, as Exists and LoadVector build it.
std::string BlobFileName(BlobType type, const std::string& name) {
    return std::filesystem::path{name}.replace_extension(GetBlobFileExtension(type)).string();
}

void DataBase::Open() {
    if (opened) {
        return;
    }
    compatible_sibling = false;

    const auto& game_info = Common::ElfInfo::Instance();

    using namespace Common::FS;
    archived = EmulatorSettings.IsPipelineCacheArchived();
    if (archived) {
        mz_zip_zero_struct(&zip_ar);

        cache_path = GetUserPath(PathType::CacheDir) /
                     std::filesystem::path{game_info.GameSerial()}.replace_extension(".zip");
        if (!mz_zip_reader_init_file(&zip_ar, cache_path.string().c_str(),
                                     MZ_ZIP_FLAG_READ_ALLOW_WRITING) ||
            !mz_zip_validate_archive(&zip_ar, 0)) {
            LOG_INFO(Render, "Cache archive {} is not found or archive is corrupted",
                     cache_path.string().c_str());
            mz_zip_reader_end(&zip_ar);
            // Never let a writer truncate the old archive. Use a directory store.
            LOG_WARNING(Render, "Preserving unreadable or missing cache archive {}; using a directory store",
                        cache_path.string());
            archived = false;
        }
    }
    if (!archived) {
        const char* writes = std::getenv("SHADGT_SHADER_STORE_WRITES");
        directory_writes_paused = writes && std::string_view{writes} == "0";
        reported_blob_error = false;
        cache_path = GetUserPath(PathType::CacheDir) / game_info.GameSerial();
        // D2: direct-memory shaders differ from the stored ones, which load unchecked.
        if (VideoCore::DirectMemory::Enabled()) {
            // SHD-002: stage descriptor sets: translations of their own.
            cache_path += "-direct-sets";
        }
        cache_path += StoreTag(); // SHADGT_SHADER_STORE_TAG (tests)
        // FIX-213: translations from incompatible shader policies must not be reused.
        // FIX-271 preserves existing stores and opens a compatible sibling instead.
        // Raise the version whenever a change makes stored translations wrong.
        // AMD-311: each vertex order of AMD's per-vertex reads has a store of its own version.
        // AMD-312: Radeon RX 9000 cards (RDNA4) use store 4: an RX 9060 XT drew the road at
        // Brands Hatch as streaks with a store made earlier and right once it was translated
        // again. Other GPUs (the RX 7000 series) keep store 3, so their store stays in use.
        const char* order_env = std::getenv("SHADGT_AMD_VERTEX_ORDER");
        // AMD-313: RX 7000 cards leave FIX-215/216 out (purple car); their store 5 sets aside
        // stores translated with them.
        const auto family = Vulkan::GetStoreGpuFamily();
        const std::string StoreVersion =
            std::string{family == Vulkan::StoreGpuFamily::AmdRdna4
                            ? "RyGT shader store 4 (FIX-215/216 NaN on AMD, AMD-311 vertex order)"
                        : family == Vulkan::StoreGpuFamily::AmdRdna3
                            ? "RyGT shader store 5 (RX 7000: FIX-215/216 off, AMD-313)"
                        : family == Vulkan::StoreGpuFamily::AmdLegacy
                            ? "RyGT shader store 8 (RX 6000 to RX 400: AMD-306/307/308/315, order "
                              "check gated)"
                            : "RyGT shader store 3 (FIX-215/216 MED3, MIN3, MAX3 NaN on AMD)"} +
            (order_env && *order_env ? fmt::format(", SHADGT_AMD_VERTEX_ORDER={}", order_env[0])
                                     : std::string{}) +
            [] {
                // AMD-313, AMD-306, AMD-307, AMD-308: the switches that change translations.
                // FIX-SGT-281: a confirmed report: pipelines from a store translated before
                // PR #195 compile slower than from one translated since. Every store made before
                // is set aside (kept on disk, as any incompatible one) and the shaders are
                // translated again. Raise this when stored translations should be made anew.
                std::string parts = ", rev 2";
                for (const char* name :
                     {"SHADGT_AMD_NAN_RULES", "SHADGT_QUAD_CONTROL", "SHADGT_VERTEX_ORDER",
                      "SHADGT_FP32_IMAGE_ATOMICS", "SHADGT_MANUAL_INTERP", "SHADGT_LDS_BARRIERS",
                      "SHADGT_MANUAL_INTERP_ALL"}) {
                    if (const char* env = std::getenv(name); env && *env) {
                        parts += fmt::format(", {}={}", name, env[0]);
                    }
                }
                // FIX-SGT-139: RX 7000/9000 stores made before were translated without the
                // shared memory barriers that are now on by default there.
                if (const char* env = std::getenv("SHADGT_LDS_BARRIERS");
                    !(env && *env) && Vulkan::AmdLdsBarriersByDefault()) {
                    parts += ", lds barriers";
                }
                // PERF-SGT-151: AMD's older compiler interpolates by hand only the attributes
                // read with V_INTERP_MOV; stores made with every attribute by hand stay apart.
                if (const char* env = std::getenv("SHADGT_MANUAL_INTERP_ALL");
                    !(env && env[0] == '1') &&
                    Vulkan::GetStoreGpuFamily() == Vulkan::StoreGpuFamily::AmdLegacy) {
                    parts += ", interp by attribute";
                }
                // FIX-SGT-145: RX 7000/9000 stores made before were translated without the
                // hand-made interpolation that is now on by default there.
                if (const char* env = std::getenv("SHADGT_MANUAL_INTERP");
                    !(env && *env) && Vulkan::AmdManualInterpByDefault()) {
                    parts += ", manual interp";
                }
                // FIX-SGT-143: hull/domain translations with padding attributes (AMD by default)
                // are kept apart from those made without.
                if (const u32 pad = Vulkan::TessAttrPad(); pad != 0) {
                    parts += fmt::format(", tess attr pad {}", pad);
                }
                // DIAG-230 (port): without SHADGT_MANUAL_INTERP, the diagnosis switch changes
                // NVIDIA's translations (vk_pipeline_cache.cpp); they are kept apart.
                if (const char* manual = std::getenv("SHADGT_MANUAL_INTERP");
                    !(manual && *manual) && Common::DiagEnv("SHADGT_DIAG_NO_MANUAL_INTERP")) {
                    parts += ", no manual interp";
                }
                // FIX-GTS-441: translations with the invariant position (the default) are kept
                // apart from those made without it.
                if (const char* env = std::getenv("SHADGT_INVARIANT_POSITION");
                    !(env && env[0] == '0')) {
                    parts += ", invariant position";
                }
                // DIAG-GTS-459: translations with this run's counter address are never reused.
                if (const char* env = std::getenv("SHADGT_DIAG_LDS_READS"); env && env[0] == '1') {
                    parts += fmt::format(", lds read diag {}",
                                         std::chrono::system_clock::now().time_since_epoch().count());
                }
                // PERF-GTS-458: hull LDS writer stores shared by the patch's invocations.
                if (const char* env = std::getenv("SHADGT_TESS_LDS_SPREAD");
                    !(env && env[0] == '0')) {
                    parts += ", lds spread";
                }
                // FIX-SGT-115: stored walkers empty the descriptors of branches that are off.
                // Switched off, such translations must not be read: a store of its own. Unset,
                // the version is unchanged and existing stores stay in use.
                if (const char* env = std::getenv("SHADGT_BRANCH_OFF_DESCRIPTORS");
                    env && env[0] == '0') {
                    parts += ", branch-off descriptors read";
                }
                // FEAT-SGT-082: bindless translations (table and heap, no stage sets).
                if (Common::BindlessOn()) {
                    parts += ", bindless uniform tables"; // M1d: stage tables in uniform buffer windows
                    if (Shader::Backend::SPIRV::BindlessWalkBranchEnabled()) {
                        parts += ", walk branch"; // PERF-SGT-476
                    }
                    if (Shader::DirectLearning::TessInPlace()) {
                        parts += ", tess in place"; // PERF-SGT-477
                    }
                    if (Shader::BindlessConstantsByAddress()) {
                        parts += ", constants by address"; // PERF-SGT-478
                    }
                }
                // PERF-GTS-473: direct buffer reads that share one branch per run of reads.
                if (Shader::Backend::SPIRV::DirectLoadGroupsEnabled()) {
                    parts += ", direct groups";
                }
                // PERF-SGT-263/264: relaxed float and interpolation by attribute.
                if (Shader::RelaxedFloat()) {
                    parts += ", relaxed float";
                }
                if (Shader::JoinedMad()) { // PERF-SGT-479
                    parts += ", joined mad";
                }
                if (Shader::InterpByAttribute()) {
                    parts += ", interp by attribute (switch)";
                }
                // PERF-SGT-257: fragment reads without the direct path (read in place by
                // descriptor) are translations of their own.
                if (Shader::DirectLearning::FragmentInPlace()) {
                    parts += ", fragment in place by descriptor";
                }
                // PERF-SGT-262: the same for vertex shaders.
                if (Shader::DirectLearning::VertexInPlace()) {
                    parts += ", vertex in place by descriptor";
                }
                // DIAG-GTS-447: constant-output diagnosis shaders get a store of their own.
                if (const char* env = std::getenv("SHADGT_DIAG_FS_CONST"); env && *env) {
                    parts += fmt::format(", fs const {}", env);
                }
                // FIX-GTS-443: -1..1 depth converted in the vertex shader (opt-in).
                if (const char* env = std::getenv("SHADGT_DEPTH_CLIP_CONTROL");
                    env && env[0] == '0') {
                    parts += ", depth in shader";
                }
                return parts;
            }() + std::string{Shader::LaneReadStoreSuffix(Shader::LaneReadUnbranchEnabled())};
        const auto original = cache_path;
        const auto selected = VideoCore::OpenCompatibleShaderStore(original, StoreVersion);
        if (!selected) {
            LOG_WARNING(Render, "No compatible shader-store directory available; preserving existing stores");
            return;
        }
        cache_path = *selected;
        compatible_sibling = cache_path != original;
        if (cache_path != original) {
            std::error_code exists_error;
            // FIX-SGT-394: the first name may be missing (a store deleted by hand).
            if (std::filesystem::exists(original, exists_error))
                LOG_INFO(Render, "Preserved incompatible shader store {}; using compatible sibling {}",
                         original.string(), cache_path.string());
            else
                LOG_INFO(Render, "FIX-SGT-394: no shader store at {}; using compatible sibling {}",
                         original.string(), cache_path.string());
        }
    }

    if (!archived) {
        ListBlobNames(); // FIX-SGT-311
        // PERF-SGT-443: the store's blobs go to its pack.
        pack = BlobPack::Open(cache_path, BlobPack::Mode::Write);
        if (!pack) {
            LOG_WARNING(Render, "PERF-SGT-443: cannot open the pack in {}; a file per blob",
                        cache_path.string());
        } else {
            LOG_WARNING(Render, "PERF-SGT-443: shader store pack: {} blobs, {} MB{}", pack->Count(),
                        pack->LiveBytes() >> 20,
                        pack->Writable() ? "" : " (read only: another process writes it)");
            PackStoreSideFiles();
        }
        // FIX-SGT-442: this store is the newest; the extras beyond the kept ones go.
        Prune::Touch(cache_path);
        {
            std::scoped_lock lock{removals_mutex};
            removals.clear();
        }
        tidy_worker = std::jthread{TidyStores, pack.get(), cache_path};
        RemoveLater(Prune::ExtraShaderStores(cache_path.parent_path(), game_info.GameSerial(),
                                             cache_path, Prune::KeepStores()));
    }
    io_worker = std::jthread{ProcessIO};
    opened = true;
}

void DataBase::RemoveLater(std::vector<std::filesystem::path>&& paths) {
    if (paths.empty() || !tidy_worker.joinable()) {
        return;
    }
    for (const auto& path : paths) {
        LOG_WARNING(Render, "FIX-SGT-442: {} is beyond the ones kept for this game ({} driver caches, {} stores); deleting it",
                    path.filename().string(), Prune::KeepCount(), Prune::KeepStores());
    }
    {
        std::scoped_lock lock{removals_mutex};
        removals.insert(removals.end(), std::make_move_iterator(paths.begin()),
                        std::make_move_iterator(paths.end()));
    }
    removals_queued.notify_one();
}

void DataBase::ListBlobNames() {
    blob_names.Clear();
    if (const char* env = std::getenv("SHADGT_STORE_NAME_INDEX"); env && env[0] == '0') {
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    const std::array<std::filesystem::path, 2> extensions{
        "." + GetBlobFileExtension(BlobType::ShaderMeta),
        "." + GetBlobFileExtension(BlobType::ShaderBinary)};
    if (const auto ec = blob_names.List(cache_path, extensions)) {
        LOG_WARNING(Render,
                    "FIX-SGT-311: could not list the shader store {} ({}); each probe "
                    "asks the file system",
                    cache_path.string(), ec.message());
        return;
    }
    // A warning, so the default log shows whether the list is in use (and what it cost).
    LOG_WARNING(Render, "FIX-SGT-311: {} stored translation files listed in {} ms",
                blob_names.Size(),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
}

bool DataBase::MayExist(BlobType type, const std::string& name) const {
    // The list holds the folder's own files: a name with a folder in it is asked of the disk.
    return !NameListed(type) || name.find_first_of("/\\") != std::string::npos ||
           blob_names.MayHold(BlobFileName(type, name));
}

void DataBase::NoteBlobName(BlobType type, const std::string& name) {
    if (NameListed(type)) {
        blob_names.Note(BlobFileName(type, name));
    }
}

void DataBase::OpenLegacy() {
    if (opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    const auto& game_info = Common::ElfInfo::Instance();
    cache_path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / game_info.GameSerial();
    std::error_code ec;
    opened = std::filesystem::is_directory(cache_path, ec);
    LOG_INFO(Render, "D10: old renderer's shader store {} at {}", opened ? "found" : "not found",
             cache_path.string());
    if (opened) {
        ListBlobNames(); // FIX-SGT-311
        // PERF-SGT-443: the old store's files go into a pack of its own as well.
        pack = BlobPack::Open(cache_path, BlobPack::Mode::Write);
        if (pack && pack->Writable()) {
            tidy_worker = std::jthread{[folder = cache_path, p = pack.get()](std::stop_token stop) {
                Common::SetCurrentThreadName("shadGT:StoreTidy");
                Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                PackStoreFiles(p, folder, stop);
            }};
        }
    }
}

void DataBase::Close() {
    if (!IsOpened()) {
        return;
    }

    io_worker.request_stop();
    io_worker.join();
    if (tidy_worker.joinable()) {
        tidy_worker.request_stop();
        tidy_worker.join();
    }

    if (archived) {
        mz_zip_writer_finalize_archive(&zip_ar);
        mz_zip_writer_end(&zip_ar);
    }

    pack.reset(); // after the writers: nothing writes to it any more
    opened = false;
    blob_names.Clear();
    LOG_INFO(Render, "Cache dumped");
}

/// PERF-SGT-306: whether a blob stored again unchanged only gets a new write time
/// (SHADGT_STORE_REFRESH_SAME=0: written anew, as before).
bool RefreshSameBlobs() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_STORE_REFRESH_SAME");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FEAT-SGT-324
u64 Storage::BlobWriteFailures() {
    return blob_write_failures.load(std::memory_order_relaxed);
}

/// One blob of a directory store, published at once. True: it is on disk.
/// PERF-SGT-441: a compressed type is compressed here, on the thread that writes it.
template <typename T>
bool PublishBlob(BlobType type, const std::filesystem::path& path, const std::vector<T>& data,
                 BlobPack* pack, const std::string& pack_name) {
    if (directory_writes_paused.load(std::memory_order_relaxed)) {
        blob_write_failures.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-324: not written either
        Vulkan::ShaderCapture::NoteTourFailure();
        return false;
    }
    // PERF-SGT-443: into the pack. One stored again unchanged (by content: raw, or a frame of
    // another level) only gets a new write time, as a file did (PERF-SGT-306).
    if (pack && pack->Writable()) {
        const std::size_t size = data.size() * sizeof(T);
        if (RefreshSameBlobs()) {
            std::vector<u8> stored;
            if (pack->Get(pack_name, stored) && Codec::Decode(stored) && stored.size() == size &&
                (size == 0 || std::memcmp(stored.data(), data.data(), size) == 0)) {
                return pack->Touch(pack_name);
            }
        }
        const int level = Compressed(type) ? Codec::WriteLevel() : 0;
        if (pack->Put(pack_name, Codec::Encode(data, level))) {
            // FEAT-SGT-324: the read-back: the pack gives what was written (its size and XXH3).
            const u64 hash = Vulkan::ShaderCapture::TourWriting() ? XXH3_64bits(data.data(), size) : 0;
            Vulkan::ShaderCapture::NoteTourWrite(path, [pack, pack_name, size, hash] {
                std::vector<u8> bytes;
                return pack->Get(pack_name, bytes) && Codec::Decode(bytes) && bytes.size() == size &&
                       XXH3_64bits(bytes.data(), size) == hash;
            });
            return true;
        }
        blob_write_failures.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-324
        Vulkan::ShaderCapture::NoteTourFailure();
        if (!reported_blob_error.exchange(true)) {
            LOG_WARNING(Render, "PERF-SGT-443: could not store {} in the pack; other entries will "
                                "still be written", pack_name);
        }
        return false;
    }
    // Compared by content: a blob already on disk raw or at another level is only touched.
    if (RefreshSameBlobs() && RefreshUnchangedBlob(path, data.data(), data.size() * sizeof(T))) {
        return true;
    }
    const int level = Compressed(type) ? Codec::WriteLevel() : 0;
    const auto bytes = Codec::Encode(data, level);
    const auto error = PublishShaderBlob(path, [&](std::FILE* file) {
        return bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    });
    if (error) {
        blob_write_failures.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-324
        Vulkan::ShaderCapture::NoteTourFailure();
    } else {
        // FEAT-SGT-324: the read-back: the file holds what was written (its size and XXH3).
        const u64 size = data.size() * sizeof(T);
        const u64 hash = Vulkan::ShaderCapture::TourWriting() ? XXH3_64bits(data.data(), size) : 0;
        Vulkan::ShaderCapture::NoteTourWrite(path, [path, size, hash] {
            std::ifstream file{path, std::ios::binary};
            std::vector<u8> bytes{std::istreambuf_iterator<char>{file}, {}};
            return Codec::Decode(bytes) && bytes.size() == size &&
                   XXH3_64bits(bytes.data(), size) == hash;
        });
    }
    if (error == std::errc::no_space_on_device) {
        directory_writes_paused = true;
        LOG_WARNING(Render, "Shader cache write failed for {} ({}); pausing cache "
                            "writes for this session. Rendering and cache reads continue.",
                    path.string(), error.message());
    } else if (error && !reported_blob_error.exchange(true)) {
        // A reader or antivirus can briefly lock a single destination on Windows.
        LOG_WARNING(Render, "Skipping shader cache entry {} ({}); other entries will "
                            "still be written.", path.string(), error.message());
    }
    return !error;
}

template <typename T>
bool WriteVector(const BlobType type, std::filesystem::path&& path_, std::vector<T>&& v, bool archived,
                 bool now, BlobPack* pack, std::string pack_name) {
    if (!archived && directory_writes_paused.load(std::memory_order_relaxed)) {
        blob_write_failures.fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-324: not written
        Vulkan::ShaderCapture::NoteTourFailure();
        return false;
    }
    if (now && !archived) { // FIX-SGT-097 (the archive has one writer: always queued)
        path_.replace_extension(GetBlobFileExtension(type));
        return PublishBlob(type, path_, v, pack, pack_name);
    }
    {
        // FEAT-SGT-324: written later, for the tour step that asked for it.
        auto request = std::packaged_task<void()>{Vulkan::ShaderCapture::WithTourStep([type, path=std::move(path_), data=std::move(v), archived,
                                                   pack, pack_name = std::move(pack_name)]() mutable {
            path.replace_extension(GetBlobFileExtension(type));
            if (archived) {
                ASSERT_MSG(!ar_is_read_only,
                           "The archive is read-only. Did you forget to call `FinishPreload`?");
                if (!mz_zip_writer_add_mem(&zip_ar, path.string().c_str(), data.data(),
                                           data.size() * sizeof(T), MZ_BEST_COMPRESSION)) {
                    LOG_ERROR(Render, "Failed to add {} to the archive", path.string().c_str());
                }
            } else {
                PublishBlob(type, path, data, pack, pack_name);
            }
        })}; // FEAT-SGT-324
        requests.Push(std::move(request));
    }

    return true;
}

/// PERF-SGT-441: a stored blob as its readers want it (a zstd frame decompressed). A frame that
/// can't be read leaves the blob empty, as a missing one, and is reported once.
template <typename T>
void DecodeBlob(const std::filesystem::path& path, std::vector<T>& v) {
    static std::atomic_bool reported{};
    if (!Codec::Decode(v) && !reported.exchange(true)) {
        LOG_WARNING(Render, "PERF-SGT-441: stored blob {} is a zstd frame that can't be read; "
                            "it is treated as missing", path.string());
    }
}

template <typename T>
void LoadVector(BlobType type, std::filesystem::path& path, std::vector<T>& v, bool archived,
                const BlobPack* pack = nullptr, const std::string& pack_name = {}) {
    using namespace Common::FS;
    path.replace_extension(GetBlobFileExtension(type));
    if (pack) { // PERF-SGT-443
        std::vector<u8> bytes;
        if (pack->Get(pack_name, bytes)) {
            DecodeBlob(path, bytes);
            v.resize(bytes.size() / sizeof(T));
            if (!v.empty()) std::memcpy(v.data(), bytes.data(), v.size() * sizeof(T));
            return;
        }
        // Not packed: a file of an earlier build, if there is one (a miss asks nothing more).
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            // Moved into the pack just now (PackStoreFiles)?
            if (pack->Get(pack_name, bytes)) {
                DecodeBlob(path, bytes);
                v.resize(bytes.size() / sizeof(T));
                if (!v.empty()) std::memcpy(v.data(), bytes.data(), v.size() * sizeof(T));
            } else {
                v.clear();
            }
            return;
        }
    }
    if (archived) {
        int index{-1};
        index = mz_zip_reader_locate_file(&zip_ar, path.string().c_str(), nullptr, 0);
        if (index < 0) {
            LOG_WARNING(Render, "File {} is not found in the archive", path.string().c_str());
            return;
        }
        mz_zip_archive_file_stat stat{};
        mz_zip_reader_file_stat(&zip_ar, index, &stat);
        v.resize(stat.m_uncomp_size / sizeof(T));
        mz_zip_reader_extract_to_mem(&zip_ar, index, v.data(), stat.m_uncomp_size, 0);
    } else {
        const auto file = IOFile{path, FileAccessMode::Read};
        // Read as bytes: a frame's size needn't be a multiple of T.
        std::vector<u8> bytes(file.GetSize());
        file.Read(bytes);
        DecodeBlob(path, bytes);
        v.resize(bytes.size() / sizeof(T));
        if (!v.empty()) std::memcpy(v.data(), bytes.data(), v.size() * sizeof(T));
    }
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data, bool now) {
    if (!opened) {
        return false;
    }
    if (!archived) {
        // FIX-SGT-311: listed before the file is written; Exists still asks the file system then.
        NoteBlobName(type, name);
    }

    auto path = archived ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data), archived, now, pack.get(),
                       BlobFileName(type, name));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data, bool now) {
    if (!opened) {
        return false;
    }
    if (!archived) {
        // FIX-SGT-311: listed before the file is written; Exists still asks the file system then.
        NoteBlobName(type, name);
    }

    auto path = archived ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data), archived, now, pack.get(),
                       BlobFileName(type, name));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    if (!opened) {
        return;
    }

    auto path = archived ? std::filesystem::path{name}
                                                           : cache_path / name;
    return LoadVector(type, path, data, archived, pack.get(), BlobFileName(type, name));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    if (!opened) {
        return;
    }

    auto path = archived ? std::filesystem::path{name}
                                                           : cache_path / name;
    return LoadVector(type, path, data, archived, pack.get(), BlobFileName(type, name));
}

bool DataBase::Exists(BlobType type, const std::string& name) const {
    if (!opened) {
        return false;
    }
    if (archived) {
        std::filesystem::path path{name};
        path.replace_extension(GetBlobFileExtension(type));
        return mz_zip_reader_locate_file(&zip_ar, path.string().c_str(), nullptr, 0) >= 0;
    }
    if (pack && pack->Has(BlobFileName(type, name))) { // PERF-SGT-443
        return true;
    }
    if (!MayExist(type, name)) { // FIX-SGT-311
        return false;
    }
    auto path = cache_path / name;
    path.replace_extension(GetBlobFileExtension(type));
    std::error_code ec;
    // PERF-SGT-443: or moved into the pack while this asked.
    return std::filesystem::exists(path, ec) || (pack && pack->Has(BlobFileName(type, name)));
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func) {
    const auto& ext = GetBlobFileExtension(type);
    if (archived) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            file_name.fill(0);
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            if (std::string{file_name.data()}.ends_with(ext)) {
                mz_zip_archive_file_stat stat{};
                mz_zip_reader_file_stat(&zip_ar, index, &stat);
                std::vector<u8> data(stat.m_uncomp_size);
                mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
                func(std::move(data));
            }
        }
    } else {
        // PERF-SGT-443: the packed blobs, then files of earlier builds the pack lacks. The files
        // are listed first: one moved into the pack meanwhile (PackStoreFiles) is then in the pack.
        std::vector<std::filesystem::directory_entry> loose;
        for (const auto& file_name : std::filesystem::directory_iterator{cache_path}) {
            loose.push_back(file_name);
        }
        if (pack) {
            const std::string suffix = "." + ext;
            for (const auto& blob : pack->List([&](std::string_view n) { return n.ends_with(suffix); })) {
                std::vector<u8> data;
                if (pack->Get(blob.name, data)) {
                    DecodeBlob(cache_path / blob.name, data);
                    func(std::move(data));
                }
            }
        }
        for (const auto& file_name : loose) {
            if (pack && pack->Has(file_name.path().filename().string())) continue;
            if (file_name.path().extension().string().ends_with(ext)) {
                using namespace Common::FS;
                const auto& file = IOFile{file_name, FileAccessMode::Read};
                if (file.IsOpen()) {
                    std::vector<u8> data(file.GetSize());
                    file.Read(data);
                    DecodeBlob(file_name.path(), data); // PERF-SGT-441
                    func(std::move(data));
                }
            }
        }
    }
}

std::vector<std::pair<std::string, std::filesystem::file_time_type>> DataBase::ListBlobs(
    BlobType type) const {
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> blobs;
    if (!opened || archived) {
        return blobs;
    }
    const auto ext = "." + GetBlobFileExtension(type);
    // PERF-SGT-443: files of earlier builds the pack lacks, and the packed blobs. The files are
    // listed first: one moved into the pack meanwhile (PackStoreFiles) is then in the pack.
    std::vector<std::filesystem::directory_entry> loose;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{cache_path, ec}) {
        if (entry.path().extension().string() == ext) loose.push_back(entry);
    }
    if (pack) {
        for (auto& blob : pack->List([&](std::string_view n) { return n.ends_with(ext); })) {
            blob.name.resize(blob.name.size() - ext.size());
            blobs.emplace_back(std::move(blob.name), blob.time);
        }
    }
    for (const auto& entry : loose) {
        const auto& path = entry.path();
        if (pack && pack->Has(path.filename().string())) {
            continue;
        }
        std::error_code time_ec;
        const auto time = entry.last_write_time(time_ec);
        blobs.emplace_back(path.stem().string(), time_ec ? std::filesystem::file_time_type{} : time);
    }
    return blobs;
}

std::size_t DataBase::CountBlobs(BlobType type, std::string_view prefix) const {
    std::size_t count = 0;
    for (const auto& [name, time] : ListBlobs(type)) {
        count += name.starts_with(prefix);
    }
    return count;
}

bool DataBase::ReadStoreFile(std::string_view name, std::vector<u8>& data, bool loose) const {
    data.clear();
    if (pack && pack->Get(name, data)) return true;
    if (!loose) return false;
    std::ifstream in{cache_path / name, std::ios::binary};
    if (!in) return false;
    data.assign(std::istreambuf_iterator<char>{in}, {});
    return true;
}

std::string DataBase::ReadStoreText(std::string_view name, bool loose) const {
    std::vector<u8> data;
    ReadStoreFile(name, data, loose);
    return std::string{data.begin(), data.end()};
}

bool DataBase::WriteStoreFile(std::string_view name, std::span<const u8> data) {
    if (cache_path.empty()) return false;
    std::error_code ec;
    if (pack && pack->Writable()) {
        if (!pack->Put(name, data)) return false;
        std::filesystem::remove(cache_path / name, ec);
        return true;
    }
    std::ofstream out{cache_path / name, std::ios::binary | std::ios::trunc};
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    return bool(out);
}

bool DataBase::AppendStoreFile(std::string_view name, std::span<const u8> data) {
    std::scoped_lock lock{store_files_mutex};
    std::vector<u8> whole;
    ReadStoreFile(name, whole);
    whole.insert(whole.end(), data.begin(), data.end());
    return WriteStoreFile(name, whole);
}

// PERF-SGT-443: the store's own files into its pack, so its folder holds the pack alone and a file
// deleted by hand (store-version.txt made a new, empty store) costs nothing. A file in the folder is
// newer than the pack's copy (only an earlier build, which can't read the pack, writes one).
void DataBase::PackStoreSideFiles() {
    if (!pack || !pack->Writable()) return;
    std::vector<std::string_view> moved;
    for (const auto name : StoreFiles) {
        std::ifstream in{cache_path / name, std::ios::binary};
        if (!in) continue;
        const std::vector<u8> data(std::istreambuf_iterator<char>{in}, {});
        in.close();
        if (pack->Put(name, data)) moved.push_back(name);
    }
    if (moved.empty() || !pack->Sync()) return;
    for (const auto name : moved) {
        std::error_code ec;
        std::filesystem::remove(cache_path / name, ec);
    }
    LOG_WARNING(Render, "PERF-SGT-443: {} of the store's own files moved into its pack",
                moved.size());
}

StoreReader::StoreReader(std::filesystem::path folder_)
    : folder{std::move(folder_)}, pack{BlobPack::Open(folder, BlobPack::Mode::Read)} {}

bool StoreReader::Read(const std::string& file_name, std::vector<u8>& data) const {
    data.clear();
    if (!(pack && pack->Get(file_name, data))) {
        std::ifstream in{folder / file_name, std::ios::binary};
        if (!in) return false;
        data.assign(std::istreambuf_iterator<char>{in}, {});
        if (data.empty()) return false;
    }
    return Codec::Decode(data);
}

std::vector<std::pair<std::string, std::filesystem::file_time_type>> StoreReader::List(
    std::string_view prefix, std::string_view extension) const {
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> listed;
    const auto wanted = [&](std::string_view name) {
        return name.starts_with(prefix) && name.ends_with(extension);
    };
    if (pack) {
        for (auto& blob : pack->List(wanted)) listed.emplace_back(std::move(blob.name), blob.time);
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
        const auto name = entry.path().filename().string();
        if (!wanted(name) || (pack && pack->Has(name))) continue;
        std::error_code time_ec;
        listed.emplace_back(name, entry.last_write_time(time_ec));
    }
    return listed;
}

void DataBase::FinishPreload() {
    if (archived) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
    }
}

} // namespace Storage
