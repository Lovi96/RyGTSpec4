// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FIX-SGT-192: one small driver pipeline cache per pipeline, on disk, for drivers without
// VK_KHR_pipeline_binary (Intel Arc on Windows has none: RyGT #128) or where it is off.
//
// The single driver cache file was loaded whole and the driver keeps all of it in memory, so GT7
// moved a file over 1 GB aside at start (FIX-SGT-010) and a heavy player compiled everything
// again. Here every pipeline gets a VkPipelineCache of its own, made from its own file just before
// the pipeline is created and destroyed just after: only the pipelines a session builds are read,
// and none stays in memory. The file name is a key that stays the same from run to run (the
// stages' SPIR-V hashes and the state, not handles); the driver checks the contents itself, so a
// key that names the wrong pipeline is only a compile, never a wrong pipeline. A miss (the
// creation feedback says the cache was not used) writes the file again.

#pragma once

#include "video_core/renderer_vulkan/shader_work.h"
#include "video_core/blob_pack.h"
#include "video_core/pack_dictionary.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <list>
#include <memory>
#include <span>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/diagnostics.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_driver_base_guard.h" // FIX-GT7-897
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/shader_capture.h" // FEAT-SGT-324

namespace Vulkan::PipelineCacheFiles {

/// FIX-SGT-309: raised when keys change, so a finished precompile's record (which says what the
/// files hold) is not trusted across it: "files2" in PipelineCache::PrecompiledFingerprint.
inline constexpr u32 KeyVersion = 3; // 3: FIX-GT7-863, files from before NVIDIA's cache began anew

namespace detail {

inline VkResult Make(vk::Device device, VkPipelineCache cache,
                     const VkGraphicsPipelineCreateInfo& info, VkPipeline* pipeline) {
    return VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateGraphicsPipelines(device, cache, 1, &info,
                                                                   nullptr, pipeline);
}

inline VkResult Make(vk::Device device, VkPipelineCache cache,
                     const VkComputePipelineCreateInfo& info, VkPipeline* pipeline) {
    return VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateComputePipelines(device, cache, 1, &info,
                                                                  nullptr, pipeline);
}

struct Stats {
    std::atomic<u64> hits{};        // made from its file, the driver says from the cache
    std::atomic<u64> written{};     // compiled, its file written
    std::atomic<u64> rewritten{};   // of those, a file that was there but missed
    std::atomic<u64> unchanged{};   // a miss or no feedback, but the file already had it all
    std::atomic<u64> no_key{};      // a module or library the key cannot name: the shared cache
    std::atomic<u64> shaderless{};  // PERF-SGT-444: a library without shaders, made without a cache
    std::atomic<u64> refused{};     // a file the driver refused: started empty
    std::atomic<u64> write_failed{};
    std::atomic<u64> bytes_read{};
};

inline Stats& GetStats() {
    static Stats stats;
    return stats;
}

// The keys of pipelines (libraries) made here, so a pipeline linked from them has a key too.
struct Libraries {
    std::mutex mutex;
    std::unordered_map<VkPipeline, u64> keys;
};

inline Libraries& GetLibraries() {
    static Libraries libraries;
    return libraries;
}

inline u64 LibraryKey(VkPipeline pipeline) {
    auto& libraries = GetLibraries();
    std::scoped_lock lock{libraries.mutex};
    const auto it = libraries.keys.find(pipeline);
    return it != libraries.keys.end() ? it->second : 0;
}

inline void RememberLibrary(VkPipeline pipeline, u64 key) {
    auto& libraries = GetLibraries();
    std::scoped_lock lock{libraries.mutex};
    libraries.keys.insert_or_assign(pipeline, key);
}

class Hasher {
public:
    void Bytes(const void* data, std::size_t size) {
        const auto* p = static_cast<const u8*>(data);
        if (size) bytes.insert(bytes.end(), p, p + size);
    }
    template <class T>
    void Add(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        Bytes(&value, sizeof(T));
    }
    // A structure with no pointers after its sType and pNext: its fields after pNext, as bytes,
    // up to the end of `last`. FIX-SGT-309: not to sizeof(T): most of these end in 4 bytes of
    // padding (pNext aligns them to 8), which hold whatever the stack held, so one pipeline got
    // a key per caller (a draw's first build, the precompile) and the precompile compiled what a
    // draw had already put in its file. Their fields are all 4 bytes or wider and in order, so
    // nothing else between them is padding.
    template <class T, class M>
    void Tail(const T* value, const M T::*last) {
        constexpr std::size_t start = offsetof(T, pNext) + sizeof(void*);
        const auto* base = reinterpret_cast<const char*>(value);
        const std::size_t end =
            static_cast<std::size_t>(reinterpret_cast<const char*>(&(value->*last)) - base) +
            sizeof(M);
        Add(static_cast<u32>(value->sType));
        Bytes(base + start, end - start);
    }
    u64 Digest() {
        return XXH3_64bits(bytes.data(), bytes.size()) | 1; // never 0
    }
    bool ok = true;

private:
    std::vector<u8> bytes;
};

// A chain of the structures the renderer puts there. Known ones by value; any other by its type,
// which can only make two pipelines share a key (a compile, never a wrong pipeline).
// `output`: whether the pipeline has the fragment output interface, the only part that uses the
// attachments' formats and sample counts (FIX-SGT-309, see KeyOf).
inline void Chain(Hasher& h, const void* next, bool output = true) {
    for (auto* base = static_cast<const VkBaseInStructure*>(next); base; base = base->pNext) {
        switch (base->sType) {
        case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(base),
                   &VkGraphicsPipelineLibraryCreateInfoEXT::flags);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR:
            h.Tail(reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(base),
                   &VkPipelineCreateFlags2CreateInfoKHR::flags);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
            const auto* r = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(base);
            h.Add(r->sType);
            h.Add(r->viewMask);
            if (!output) break;
            h.Add(r->colorAttachmentCount);
            h.Bytes(r->pColorAttachmentFormats, r->colorAttachmentCount * sizeof(VkFormat));
            h.Add(r->depthAttachmentFormat);
            h.Add(r->stencilAttachmentFormat);
            break;
        }
        case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: {
            const auto* s = reinterpret_cast<const VkAttachmentSampleCountInfoAMD*>(base);
            h.Add(s->sType);
            if (!output) break;
            h.Add(s->colorAttachmentCount);
            h.Bytes(s->pColorAttachmentSamples,
                    s->colorAttachmentCount * sizeof(VkSampleCountFlagBits));
            h.Add(s->depthStencilAttachmentSamples);
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR: {
            const auto* l = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(base);
            h.Add(l->sType);
            h.Add(l->libraryCount);
            for (u32 i = 0; i < l->libraryCount; ++i) {
                const u64 key = LibraryKey(l->pLibraries[i]);
                if (key == 0) h.ok = false; // a library made without a key
                h.Add(key);
            }
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
            h.Tail(reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(base),
                   &VkPipelineShaderStageRequiredSubgroupSizeCreateInfo::requiredSubgroupSize);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(base),
                   &VkPipelineRasterizationDepthClipStateCreateInfoEXT::depthClipEnable);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(base),
                   &VkPipelineRasterizationProvokingVertexStateCreateInfoEXT::provokingVertexMode);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT*>(base),
                   &VkPipelineRasterizationLineStateCreateInfoEXT::lineStipplePattern);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT*>(base),
                   &VkPipelineRasterizationConservativeStateCreateInfoEXT::extraPrimitiveOverestimationSize);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT:
            h.Tail(reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(base),
                   &VkPipelineViewportDepthClipControlCreateInfoEXT::negativeOneToOne);
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO:
            h.Tail(reinterpret_cast<const VkPipelineTessellationDomainOriginStateCreateInfo*>(base),
                   &VkPipelineTessellationDomainOriginStateCreateInfo::domainOrigin);
            break;
        default:
            h.Add(base->sType);
            break;
        }
    }
}

inline void Stage(Hasher& h, const VkPipelineShaderStageCreateInfo& stage) {
    h.Add(stage.flags);
    h.Add(stage.stage);
    const u64 code = ModuleHash(vk::ShaderModule{stage.module});
    if (code == 0) h.ok = false; // no module (inline code) or one made without its hash
    h.Add(code);
    const std::string_view name = stage.pName ? stage.pName : "";
    h.Bytes(name.data(), name.size());
    if (const auto* spec = stage.pSpecializationInfo) {
        h.Add(spec->mapEntryCount);
        h.Bytes(spec->pMapEntries, spec->mapEntryCount * sizeof(VkSpecializationMapEntry));
        h.Bytes(spec->pData, spec->dataSize);
    }
    Chain(h, stage.pNext);
}

// Whether a graphics create info has the fragment output interface: a whole pipeline, a linked
// one, or a library made with it.
inline bool HasFragmentOutput(const VkGraphicsPipelineCreateInfo& info) {
    if (!(info.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) return true;
    for (auto* base = static_cast<const VkBaseInStructure*>(info.pNext); base; base = base->pNext) {
        if (base->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
            return reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(base)->flags &
                   VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        }
    }
    return true;
}

// 0: no key (the pipeline goes to the shared driver cache, as before).
inline u64 KeyOf(const VkGraphicsPipelineCreateInfo& info) {
    // FIX-SGT-309: a library without the fragment output interface (vertex input,
    // pre-rasterization, fragment shader) leaves the attachments' formats and sample counts and
    // the color blend state out: the driver doesn't use them there (Vulkan's graphics pipeline
    // library state subsets). A draw's first build passes the render target's, the precompile
    // the stored pipeline's, so the same library had two keys and the precompile compiled it
    // again (GT7, 136 of 516 traced misses; padding, see Hasher::Tail, the other 380).
    const bool output = HasFragmentOutput(info);
    Hasher h;
    h.Add(u32{1}); // graphics; bump to give every key a new name
    h.Add(info.flags);
    Chain(h, info.pNext, output);
    h.Add(info.stageCount);
    for (u32 i = 0; i < info.stageCount; ++i) Stage(h, info.pStages[i]);
    if (const auto* v = info.pVertexInputState) {
        h.Add(v->flags);
        h.Add(v->vertexBindingDescriptionCount);
        h.Bytes(v->pVertexBindingDescriptions,
                v->vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription));
        h.Add(v->vertexAttributeDescriptionCount);
        h.Bytes(v->pVertexAttributeDescriptions,
                v->vertexAttributeDescriptionCount * sizeof(VkVertexInputAttributeDescription));
        Chain(h, v->pNext);
    }
    if (const auto* a = info.pInputAssemblyState) {
        h.Tail(a, &VkPipelineInputAssemblyStateCreateInfo::primitiveRestartEnable);
        Chain(h, a->pNext, output);
    }
    if (const auto* t = info.pTessellationState) {
        h.Tail(t, &VkPipelineTessellationStateCreateInfo::patchControlPoints);
        Chain(h, t->pNext, output);
    }
    if (const auto* v = info.pViewportState) {
        h.Add(v->flags);
        h.Add(v->viewportCount);
        h.Add(v->scissorCount);
        if (v->pViewports) h.Bytes(v->pViewports, v->viewportCount * sizeof(VkViewport));
        if (v->pScissors) h.Bytes(v->pScissors, v->scissorCount * sizeof(VkRect2D));
        Chain(h, v->pNext);
    }
    if (const auto* r = info.pRasterizationState) {
        h.Tail(r, &VkPipelineRasterizationStateCreateInfo::lineWidth);
        Chain(h, r->pNext, output);
    }
    if (const auto* m = info.pMultisampleState) {
        h.Add(m->flags);
        h.Add(m->rasterizationSamples);
        h.Add(m->sampleShadingEnable);
        h.Add(m->minSampleShading);
        h.Add(m->alphaToCoverageEnable);
        h.Add(m->alphaToOneEnable);
        if (m->pSampleMask) h.Bytes(m->pSampleMask, ((m->rasterizationSamples + 31) / 32) * 4);
        Chain(h, m->pNext);
    }
    if (const auto* d = info.pDepthStencilState) {
        h.Tail(d, &VkPipelineDepthStencilStateCreateInfo::maxDepthBounds);
        Chain(h, d->pNext, output);
    }
    if (const auto* c = output ? info.pColorBlendState : nullptr) {
        h.Add(c->flags);
        h.Add(c->logicOpEnable);
        h.Add(c->logicOp);
        h.Add(c->attachmentCount);
        if (c->pAttachments) {
            h.Bytes(c->pAttachments,
                    c->attachmentCount * sizeof(VkPipelineColorBlendAttachmentState));
        }
        h.Add(c->blendConstants);
        Chain(h, c->pNext);
    }
    if (const auto* d = info.pDynamicState) {
        h.Add(d->dynamicStateCount);
        h.Bytes(d->pDynamicStates, d->dynamicStateCount * sizeof(VkDynamicState));
    }
    h.Add(info.renderPass != VK_NULL_HANDLE);
    h.Add(info.subpass);
    // The layout is left out: with the same SPIR-V it is the same but for a handle.
    return h.ok ? h.Digest() : 0;
}

inline u64 KeyOf(const VkComputePipelineCreateInfo& info) {
    Hasher h;
    h.Add(u32{2}); // compute
    h.Add(info.flags);
    Chain(h, info.pNext);
    Stage(h, info.stage);
    return h.ok ? h.Digest() : 0;
}

inline std::string DriverIdentity(const Instance& instance) {
    const auto props = instance.GetPhysicalDevice().getProperties();
    std::string uuid;
    for (const auto byte : props.pipelineCacheUUID) uuid += fmt::format("{:02x}", byte);
    return fmt::format("{:04x}-{:04x}-{:08x}-{}", props.vendorID, props.deviceID,
                       props.driverVersion, uuid);
}

// The folder for this game and driver (a new driver starts a new one); empty when unusable.
inline const std::filesystem::path& Folder(const Instance& instance) {
    static std::once_flag once;
    static std::filesystem::path folder;
    std::call_once(once, [&instance] {
        const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
        auto path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                    (std::string{serial} + "-pipelines-" + DriverIdentity(instance));
        std::error_code error;
        std::filesystem::create_directories(path, error);
        if (error) {
            LOG_WARNING(Render_Vulkan, "FIX-SGT-192: cannot create {}: {}", path.string(),
                        error.message());
            return;
        }
        folder = std::move(path);
        LOG_WARNING(Render_Vulkan, "FIX-SGT-192: one driver cache file per pipeline in {}",
                    folder.string());
    });
    return folder;
}

// PERF-SGT-443: the pack's chunk dictionaries (pack_dictionary.h); null without a pack. Set once,
// with the pack, and never destroyed (as the pack).
inline Storage::PackDictionaries*& ChunkDictionaries() {
    static Storage::PackDictionaries* dicts = nullptr;
    return dicts;
}

// PERF-SGT-443: the folder's pack (pack-NNN.dat, pack.idx): every pipeline's index and every chunk
// in a few files instead of a file each (GT7: 687,451). Files of earlier builds still in the folder
// are read when the pack lacks them (the converter moves them in). Null when the folder is unusable.
inline Storage::BlobPack* Pack(const Instance& instance) {
    static std::once_flag once;
    // Never destroyed: the mover below may still run while statics are torn down at exit (the
    // operating system closes the files; every Put is with it already).
    static Storage::BlobPack* pack = nullptr;
    std::call_once(once, [&instance] {
        const auto& folder = Folder(instance);
        if (folder.empty()) return;
        pack = Storage::BlobPack::Open(folder, Storage::BlobPack::Mode::Write).release();
        if (!pack) {
            LOG_WARNING(Render_Vulkan, "PERF-SGT-443: cannot open the pack in {}; a file per pipeline",
                        folder.string());
        } else if (!pack->Writable()) {
            LOG_WARNING(Render_Vulkan, "PERF-SGT-443: another process writes the pack in {}; read only",
                        folder.string());
        }
        if (pack) ChunkDictionaries() = new Storage::PackDictionaries(*pack);
        if (pack && pack->Writable()) {
            // The files of earlier builds move into the pack, on a low-priority thread; reads find
            // a blob in either place meanwhile. Never joined (a join in a DLL's static teardown
            // can hang): the process ending stops it, between a batch's Sync and its deletes at
            // worst, which leaves files the next start finds in the pack and deletes.
            // Then the chunks are compressed with the pack's dictionary (trained once).
            new std::jthread{[folder, p = pack, dicts = ChunkDictionaries()](std::stop_token stop) {
                Common::SetCurrentThreadName("shadGT:PackDriverFiles");
                Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                const auto start = std::chrono::steady_clock::now();
                const auto result = Storage::PackLooseFiles(
                    *p, folder, true,
                    [](std::string_view name) {
                        return name.ends_with(".vkpc") || name.starts_with("chunks/");
                    },
                    {}, stop);
                if (result.packed || result.stale || result.failed) {
                    LOG_WARNING(Render_Vulkan,
                                "PERF-SGT-443: {} driver cache files moved into its pack, {} older "
                                "than the pack's deleted, {} failed (left as files) in {} s",
                                result.packed, result.stale, result.failed,
                                std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count());
                }
                if (stop.stop_requested()) return;
                const auto compress_start = std::chrono::steady_clock::now();
                const auto compressed = Storage::CompressPackChunks(*p, *dicts, "chunks/", 20000, stop);
                if (compressed.trained || compressed.files || compressed.chunks) {
                    LOG_WARNING(Render_Vulkan,
                                "PERF-SGT-443: driver cache chunks {}: {} data files written again, "
                                "{} chunks {} MB -> {} MB{} in {} s",
                                compressed.trained ? "dictionary trained" : "compressed",
                                compressed.files, compressed.chunks, compressed.bytes_before >> 20,
                                compressed.bytes_after >> 20,
                                compressed.done ? "" : " (goes on at the next start)",
                                std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now() - compress_start)
                                    .count());
                }
            }};
        }
    });
    return pack;
}

// FIX-GT7-897: the generation of the pipelines' files (vk_driver_base_guard.h). Only the names of
// the files have it, never a key: libraries keep theirs. Set by PipelineCache::CheckDriverBase
// before the first file is asked for. 0 is the names every earlier build wrote.
inline std::atomic<u32>& Generation() {
    static std::atomic<u32> generation{};
    return generation;
}

// FIX-GT7-897: the driver takes none of the stored files, and nothing is built anew at this start
// (no room on the disk, say). Create then leaves the refused files as they are: removing them
// (FIX-GT7-863) would only empty the generation, until its record is refused and a whole build
// is made that writes nothing. Set by PipelineCache::CheckDriverBase, before the first Create.
inline std::atomic<bool>& KeepRefused() {
    static std::atomic<bool> keep{};
    return keep;
}

/// FIX-GT7-911: files this thread has taken away because the driver refused them and gave the same bytes back. A build that did
/// so has no file until its next one: PipelineCache::FinishBuild takes its name out of the precompile's record.
inline u32& DroppedHere() {
    static thread_local u32 dropped{};
    return dropped;
}

inline std::string IndexName(u64 key, u32 generation = Generation().load(std::memory_order_relaxed)) {
    return generation ? fmt::format("{:016x}-g{}.vkpc", key, generation) : fmt::format("{:016x}.vkpc", key);
}

/// The highest generation the pack has files of (base.txt is missing or damaged).
inline u32 NewestGeneration(const Storage::BlobPack* pack) {
    u32 newest = 0;
    if (!pack) return newest;
    pack->Count([&newest](std::string_view name) {
        if (name.size() > 18 && name.substr(16, 2) == "-g" && name.ends_with(".vkpc")) {
            const std::string number{name.substr(18)};
            newest = std::max(newest, static_cast<u32>(std::strtoul(number.c_str(), nullptr, 10)));
        }
        return false;
    });
    return newest;
}

inline bool ReadWhole(const std::filesystem::path& path, std::vector<u8>& data) {
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    if (!file) return false;
    const auto size = static_cast<std::streamoff>(file.tellg());
    if (size <= 0 || size > (std::streamoff{256} << 20)) return false;
    data.resize(static_cast<std::size_t>(size));
    file.seekg(0);
    return static_cast<bool>(file.read(reinterpret_cast<char*>(data.data()), size));
}

// A temporary of this thread's own, then a rename: two builds of one pipeline never share it.
inline bool WriteWhole(const std::filesystem::path& path, const u8* data, std::size_t size) {
    auto temp = path;
    temp += fmt::format(".{}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream file{temp, std::ios::binary | std::ios::trunc};
        if (!file) return false;
        file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!file) return false;
    }
    std::error_code error;
    std::filesystem::rename(temp, path, error);
    if (error) std::filesystem::remove(temp, error);
    return !error;
}

// Chunks: NVIDIA's driver puts the same 2 MB block in every pipeline's cache data, at no fixed
// place (beside 5-150 KB of the pipeline's own); whole files took 7.2 GB in four minutes of GT7.
// The data is cut where its content says (a gear hash, so the shared block is cut the same way
// wherever it sits), each piece is kept once under its hash, and a pipeline's file lists them.
namespace chunk {

inline constexpr std::size_t Min = 8 << 10;
inline constexpr std::size_t Max = 128 << 10;
inline constexpr u64 Mask = (u64{1} << 15) - 1; // about 32 KB past the minimum on average
inline constexpr u32 Magic = 0x31434350;          // "PCC1"

inline const std::array<u64, 256>& Gear() {
    static const std::array<u64, 256> table = [] {
        std::array<u64, 256> t{};
        u64 x = 0x9E3779B97F4A7C15ull; // splitmix64: the same table on every run
        for (auto& v : t) {
            x += 0x9E3779B97F4A7C15ull;
            u64 z = x;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            v = z ^ (z >> 31);
        }
        return t;
    }();
    return table;
}

// The ends of the chunks of `data`.
inline std::vector<std::size_t> Cuts(std::span<const u8> data) {
    const auto& gear = Gear();
    std::vector<std::size_t> cuts;
    std::size_t start = 0;
    while (start < data.size()) {
        const std::size_t end = std::min(data.size(), start + Max);
        std::size_t at = std::min(end, start + Min);
        u64 hash = 0;
        for (; at < end; ++at) {
            hash = (hash << 1) + gear[data[at]];
            if ((hash & Mask) == 0) {
                ++at;
                break;
            }
        }
        cuts.push_back(at);
        start = at;
    }
    return cuts;
}

struct Ref {
    u64 hash;
    u32 size;
};

// Recently read chunks, so the shared block is not read from disk for every pipeline.
// PERF-SGT-444: a chunk is handed out shared, not copied under the lock: a hit is ~54 chunks
// (2 MB, 95% of them from here), and build threads queued behind each other's copies (GT7's
// pack, 8 threads: 135 us of wall time per hit, 42 us shared).
struct Memo {
    using Piece = std::shared_ptr<const std::vector<u8>>;
    std::mutex mutex;
    std::list<std::pair<u64, Piece>> order; // most recent first
    std::unordered_map<u64, decltype(order)::iterator> index;
    std::size_t bytes = 0;
    static constexpr std::size_t Limit = 16 << 20;

    Piece Get(u64 hash) {
        std::scoped_lock lock{mutex};
        const auto it = index.find(hash);
        if (it == index.end()) return nullptr;
        order.splice(order.begin(), order, it->second);
        return it->second->second;
    }
    void Put(u64 hash, Piece piece) {
        std::scoped_lock lock{mutex};
        if (index.contains(hash)) return;
        bytes += piece->size();
        order.emplace_front(hash, std::move(piece));
        index.emplace(hash, order.begin());
        while (bytes > Limit && !order.empty()) {
            bytes -= order.back().second->size();
            index.erase(order.back().first);
            order.pop_back();
        }
    }
};

inline Memo& GetMemo() {
    static Memo memo;
    return memo;
}

inline std::string NameOf(const Ref& ref) {
    return fmt::format("chunks/{:016x}-{:x}", ref.hash, ref.size);
}

inline std::filesystem::path PathOf(const std::filesystem::path& folder, const Ref& ref) {
    return folder / "chunks" / fmt::format("{:016x}-{:x}", ref.hash, ref.size);
}

} // namespace chunk

// A blob of the pack, or the file of that name an earlier build left in the folder.
inline bool ReadBlob(Storage::BlobPack* pack, const std::filesystem::path& folder, const std::string& name,
                     std::vector<u8>& data) {
    if (pack && pack->Get(name, data)) return true;
    if (ReadWhole(folder / std::filesystem::path{name}.make_preferred(), data)) return true;
    return pack && pack->Get(name, data); // moved into the pack just now (PackDriverFiles)
}

// A pipeline's index: u32 "PCC1", u64 size, u64 XXH3 of the data, u32 chunk count, then per
// chunk u64 hash and u32 size. The data is checked whole after it is put together.
inline bool ReadFile(Storage::BlobPack* pack, const std::filesystem::path& folder, u64 key,
                     std::vector<u8>& data,
                     u32 generation = Generation().load(std::memory_order_relaxed)) {
    std::vector<u8> index;
    if (!ReadBlob(pack, folder, IndexName(key, generation), index) || index.size() < 24) return false;
    u32 magic, count;
    u64 size, hash;
    std::memcpy(&magic, index.data(), 4);
    std::memcpy(&size, index.data() + 4, 8);
    std::memcpy(&hash, index.data() + 12, 8);
    std::memcpy(&count, index.data() + 20, 4);
    if (magic != chunk::Magic || size > (u64{256} << 20) ||
        index.size() != 24 + std::size_t{count} * 12) {
        return false;
    }
    data.clear();
    data.reserve(size);
    for (u32 i = 0; i < count; ++i) {
        chunk::Ref ref;
        std::memcpy(&ref.hash, index.data() + 24 + i * 12, 8);
        std::memcpy(&ref.size, index.data() + 32 + i * 12, 4);
        auto piece = chunk::GetMemo().Get(ref.hash);
        if (!piece) {
            std::vector<u8> read;
            if (!ReadBlob(pack, folder, chunk::NameOf(ref), read)) return false;
            if (const auto* dicts = ChunkDictionaries()) dicts->Decode(read, ref.size); // PERF-SGT-443
            if (read.size() != ref.size) return false;
            piece = std::make_shared<const std::vector<u8>>(std::move(read));
            chunk::GetMemo().Put(ref.hash, piece);
        }
        if (piece->size() != ref.size) return false;
        data.insert(data.end(), piece->begin(), piece->end());
    }
    return data.size() == size && XXH3_64bits(data.data(), data.size()) == hash;
}

// FEAT-SGT-324: the tour's read-back: whether the index and its chunks as stored (not the memo's)
// put together `size` bytes whose XXH3 is `hash`.
inline bool ReadBackFile(Storage::BlobPack* pack, const std::filesystem::path& folder, u64 key, u64 size,
                         u64 hash) {
    std::vector<u8> index;
    if (!ReadBlob(pack, folder, IndexName(key), index) || index.size() < 24) return false;
    u32 magic, count;
    u64 file_size, file_hash;
    std::memcpy(&magic, index.data(), 4);
    std::memcpy(&file_size, index.data() + 4, 8);
    std::memcpy(&file_hash, index.data() + 12, 8);
    std::memcpy(&count, index.data() + 20, 4);
    if (magic != chunk::Magic || file_size != size || file_hash != hash ||
        index.size() != 24 + std::size_t{count} * 12) {
        return false;
    }
    std::vector<u8> data, piece;
    data.reserve(size);
    for (u32 i = 0; i < count; ++i) {
        chunk::Ref ref;
        std::memcpy(&ref.hash, index.data() + 24 + i * 12, 8);
        std::memcpy(&ref.size, index.data() + 32 + i * 12, 4);
        if (!ReadBlob(pack, folder, chunk::NameOf(ref), piece)) return false;
        if (const auto* dicts = ChunkDictionaries()) dicts->Decode(piece, ref.size);
        if (piece.size() != ref.size) return false;
        data.insert(data.end(), piece.begin(), piece.end());
    }
    return data.size() == size && XXH3_64bits(data.data(), data.size()) == hash;
}

inline bool WriteFile(Storage::BlobPack* pack, const std::filesystem::path& folder, u64 key,
                      const std::vector<u8>& data) {
    // Without a pack of ours (another process writes it): files, as before.
    if (pack && !pack->Writable()) pack = nullptr;
    std::error_code error;
    if (!pack) std::filesystem::create_directories(folder / "chunks", error);
    std::vector<chunk::Ref> refs;
    std::size_t start = 0;
    for (const std::size_t end : chunk::Cuts(data)) {
        const chunk::Ref ref{XXH3_64bits(data.data() + start, end - start),
                             static_cast<u32>(end - start)};
        // A chunk already kept is not written again.
        if (pack) {
            const auto name = chunk::NameOf(ref);
            const std::span<const u8> piece{data.data() + start, end - start};
            const auto* dicts = ChunkDictionaries();
            if (!pack->Has(name) &&
                !pack->PutIfAbsent(name, dicts ? dicts->Encode(piece) : std::vector<u8>(piece.begin(), piece.end()))) {
                return false;
            }
        } else if (const auto chunk_path = chunk::PathOf(folder, ref);
                   !std::filesystem::exists(chunk_path, error) &&
                   !WriteWhole(chunk_path, data.data() + start, end - start)) {
            return false;
        }
        refs.push_back(ref);
        start = end;
    }
    std::vector<u8> index(24 + refs.size() * 12);
    const u32 magic = chunk::Magic;
    const u64 size = data.size();
    const u64 hash = XXH3_64bits(data.data(), data.size());
    const u32 count = static_cast<u32>(refs.size());
    std::memcpy(index.data(), &magic, 4);
    std::memcpy(index.data() + 4, &size, 8);
    std::memcpy(index.data() + 12, &hash, 8);
    std::memcpy(index.data() + 20, &count, 4);
    for (u32 i = 0; i < count; ++i) {
        std::memcpy(index.data() + 24 + i * 12, &refs[i].hash, 8);
        std::memcpy(index.data() + 32 + i * 12, &refs[i].size, 4);
    }
    if (pack) return pack->Put(IndexName(key), index);
    return WriteWhole(folder / IndexName(key), index.data(), index.size());
}

/// FIX-SGT-255's count of what the driver's cache holds: the pipelines in the pack and those still
/// in files of their own (not in the pack), each once. FIX-GT7-897: those of the generation in use.
inline u64 CountPipelines(Storage::BlobPack* pack, const std::filesystem::path& folder) {
    const u32 generation = Generation().load(std::memory_order_relaxed);
    const std::string ending = generation ? fmt::format("-g{}.vkpc", generation) : std::string{".vkpc"};
    const auto counts = [&](std::string_view name) {
        return name.ends_with(ending) && (generation || name.find("-g") == std::string_view::npos);
    };
    // The files first: one moved into the pack meanwhile (PackDriverFiles) is then in the pack.
    std::vector<std::string> loose;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(folder, ec);
         !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
        if (it->path().extension() != ".vkpc") continue;
        if (auto name = it->path().filename().string(); counts(name)) loose.push_back(std::move(name));
    }
    u64 count = pack ? pack->Count(counts) : 0;
    for (const auto& name : loose) {
        count += !(pack && pack->Has(name));
    }
    return count;
}

#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
// FIX-SGT-255 (SHADGT_DIAG_CACHE_FILES=<file>): a line per create through the files, to tell
// whether the driver reused a pipeline's file (by its create time, not only the feedback bit) and
// whether a pipeline's key is the same from run to run. Diagnostics builds only.
struct Trace {
    std::mutex mutex;
    std::FILE* file = nullptr;
    Trace() {
        if (const char* path = std::getenv("SHADGT_DIAG_CACHE_FILES"); path && *path) {
            file = std::fopen(path, "ab");
            if (file) std::fputs("# key kind flags stages had_file in out valid hit read_us cache_us create_us write_us\n", file);
        }
    }
    ~Trace() {
        if (file) std::fclose(file);
    }
};

inline Trace& GetTrace() {
    static Trace trace;
    return trace;
}

// The stages' code hashes, an identity that leaves the state out, to pair keys across runs.
inline u64 StagesOf(const VkGraphicsPipelineCreateInfo& info) {
    Hasher h;
    h.Add(info.flags);
    for (u32 i = 0; i < info.stageCount; ++i) h.Add(ModuleHash(vk::ShaderModule{info.pStages[i].module}));
    for (auto* base = static_cast<const VkBaseInStructure*>(info.pNext); base; base = base->pNext) {
        if (base->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
            h.Add(reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(base)->flags);
        }
    }
    return h.Digest();
}

inline u64 StagesOf(const VkComputePipelineCreateInfo& info) {
    Hasher h;
    h.Add(info.flags);
    h.Add(ModuleHash(vk::ShaderModule{info.stage.module}));
    return h.Digest();
}
#endif

inline void Report() {
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV) // PERF-SGT-356: diagnostics builds only
    auto& s = GetStats();
    const u64 total = s.hits + s.written + s.unchanged;
    if (total != 0 && total % 500 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-192: {} pipelines from their cache files, {} compiled and written ({} of them over a file that missed), "
                    "{} unchanged, {} without a key (shared cache), {} files refused, {} writes "
                    "failed, {} MB read",
                    s.hits.load(), s.written.load(), s.rewritten.load(), s.unchanged.load(), s.no_key.load(),
                    s.refused.load(), s.write_failed.load(), s.bytes_read.load() >> 20);
    }
#endif
}

} // namespace detail

/// Whether pipelines get a cache file each (Instance decides: SHADGT_PIPELINE_CACHE_FILES).
inline bool On(const Instance& instance) {
    return instance.IsPipelineCacheFiles();
}

/// Whether a create info has a key and its file exists (a warm-up has nothing to do then).
template <class RawInfo>
bool Stored(const Instance& instance, const RawInfo& raw) {
    const auto& folder = detail::Folder(instance);
    const u64 key = detail::KeyOf(raw);
    if (key == 0 || folder.empty()) return false;
    if (auto* pack = detail::Pack(instance); pack && pack->Has(detail::IndexName(key))) return true;
    std::error_code error;
    return std::filesystem::exists(folder / detail::IndexName(key), error);
}

/// Creates a pipeline with a cache of its own; `shared` (the shared driver cache) when the create
/// info has no key. A library's key is remembered for the pipelines linked from it.
template <class RawInfo>
VkResult Create(const Instance& instance, vk::Device device, vk::PipelineCache shared,
                const RawInfo& raw, VkPipeline* pipeline) {
    using namespace detail;
    const auto& folder = Folder(instance);
    const u64 key = KeyOf(raw);
    if (key == 0 || folder.empty()) {
        if (key == 0) ++GetStats().no_key;
        return Make(device, shared, raw, pipeline);
    }
    // PERF-SGT-444: a library without shaders (vertex input or fragment output interface) is made
    // in microseconds and no cache helps it: GT7 read a 194 KB file for each of ~10,000 a start
    // (0.76 ms each) and the driver never hit it. Made without one; its key is still remembered
    // for the pipelines linked from it.
    if constexpr (std::is_same_v<RawInfo, VkGraphicsPipelineCreateInfo>) {
        if (raw.stageCount == 0 && (raw.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) {
            ++GetStats().shaderless;
            const VkResult result = Make(device, VK_NULL_HANDLE, raw, pipeline);
            if (result == VK_SUCCESS) RememberLibrary(*pipeline, key);
            return result;
        }
    }
    auto* pack = Pack(instance);
    std::vector<u8> data;
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
    using TraceClock = std::chrono::steady_clock;
    const auto us = [](TraceClock::time_point a, TraceClock::time_point b) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count());
    };
    const auto t_read = TraceClock::now();
#endif
    bool had_file = ReadFile(pack, folder, key, data);
#ifdef RYGT_VR_DEV
    const std::vector<u8> old = data;
    if (static const bool fresh = std::getenv("RYGT_TEST_CACHE_FRESH") != nullptr; fresh) { // DIAG-GT7-863: the driver starts with nothing
        data.clear(), had_file = false;
    }
#endif
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
    const auto t_cache = TraceClock::now();
    TraceClock::time_point t_create{}, t_write{}, t_end{};
    std::size_t traced_out = 0;
    VkPipelineCreationFeedback traced_feedback{};
#endif
    if (had_file) GetStats().bytes_read += data.size();

    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    VkPipelineCacheCreateInfo cache_info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0,
                                         data.size(), data.data()};
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (d.vkCreatePipelineCache(device, &cache_info, nullptr, &cache) != VK_SUCCESS) {
        ++GetStats().refused;
        cache_info.initialDataSize = 0;
        cache_info.pInitialData = nullptr;
        if (d.vkCreatePipelineCache(device, &cache_info, nullptr, &cache) != VK_SUCCESS) {
            return Make(device, shared, raw, pipeline);
        }
    }

    // The creation feedback says whether the cache was used.
    VkPipelineCreationFeedback feedback{};
    const VkPipelineCreationFeedbackCreateInfo feedback_info{
        VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, raw.pNext, &feedback, 0, nullptr};
    RawInfo with_feedback = raw;
    with_feedback.pNext = &feedback_info;
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
    t_create = TraceClock::now();
#endif
#ifdef RYGT_VR_DEV
    bool same_contents = false;
#endif
    ShaderWork::building.fetch_add(1, std::memory_order_relaxed);
    const VkResult result =
        Make(device, cache, with_feedback, pipeline);
    ShaderWork::building.fetch_sub(1, std::memory_order_relaxed);
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
    t_write = TraceClock::now();
    traced_feedback = feedback;
#endif
    if (result == VK_SUCCESS) {
        const bool valid = feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
        const bool hit = valid && (feedback.flags &
                                   VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        if (hit) {
            ++GetStats().hits;
            ShaderWork::loaded.fetch_add(1, std::memory_order_relaxed);
        } else {
            ShaderWork::built.fetch_add(1, std::memory_order_relaxed);
            // A miss, or a driver that doesn't say: write the file unless it has all of it.
            // FIX-GT7-863 (SHADGT_CACHE_FILE_COMPARE=0: by the size alone): NVIDIA's data can be as long as the file's and still be
            // other data, after its own cache of shaders began anew. Such a file missed at every start and was never replaced.
            // Other drivers' feedback may not say it that way (FIX-SGT-255): NVIDIA only.
            static const bool compare = [&instance] {
                const char* env = std::getenv("SHADGT_CACHE_FILE_COMPARE");
                return !(env && env[0] == '0') && instance.GetVendorID() == 0x10de;
            }();
            // FIX-GT7-897: a compute pipeline without a file gets none either: the check at the next start would find it
            // taken, call the store good and never notice this loss again.
            const bool leave = KeepRefused().load(std::memory_order_relaxed) &&
                               (had_file || std::is_same_v<RawInfo, VkComputePipelineCreateInfo>);
            std::size_t size = 0;
            if (!leave && d.vkGetPipelineCacheData(device, cache, &size, nullptr) == VK_SUCCESS &&
                size != 0 && !(had_file && size == data.size() && !(compare && valid))) {
                std::vector<u8> out(size);
                const bool got = d.vkGetPipelineCacheData(device, cache, &size, out.data()) == VK_SUCCESS;
                out.resize(size);
#ifdef RYGT_VR_DEV
                if (!had_file && !old.empty()) {
                    static std::atomic<u32> told{};
                    std::size_t same = 0;
                    while (same < out.size() && same < old.size() && out[same] == old[same]) ++same;
                    if (told.fetch_add(1) < 60)
                        std::fprintf(stderr, "[cache] %016llx old %zu, new %zu, the same up to %zu%s\n", (unsigned long long)key, old.size(), out.size(), same, out == old ? " (equal)" : "");
                }
#endif
                if (got && had_file && out == data) {
                    ++GetStats().unchanged;
                    // The driver gives back what it was started with, so nothing new can be written now. Without its file
                    // this pipeline starts with an empty cache next time, and what that gives is good again.
                    if (pack && pack->Writable()) pack->Remove(IndexName(key));
                    std::error_code gone;
                    std::filesystem::remove(folder / IndexName(key), gone);
                    ++DroppedHere();
#ifdef RYGT_VR_DEV
                    same_contents = true;
#endif
                } else if (got) {
                    const bool wrote = WriteFile(pack, folder, key, out);
                    ++(wrote ? GetStats().written : GetStats().write_failed);
                    // FEAT-SGT-324: for the tour step that drew it: failed, or read back at the end.
                    if (!wrote) {
                        ShaderCapture::NoteTourFailure();
                    } else {
                        ShaderCapture::NoteTourWrite(
                            folder / IndexName(key), [pack, folder, key, size = u64{out.size()},
                                   hash = ShaderCapture::TourWriting() ? XXH3_64bits(out.data(), out.size()) : 0] {
                                return ReadBackFile(pack, folder, key, size, hash);
                            });
                    }
                    // A file that was there and still missed: the key named another pipeline,
                    // or the driver gave no feedback.
                    if (wrote && had_file) ++GetStats().rewritten;
                }
            } else {
                ++GetStats().unchanged;
            }
        }
        if constexpr (std::is_same_v<RawInfo, VkGraphicsPipelineCreateInfo>) {
            if (raw.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) RememberLibrary(*pipeline, key);
        }
        Report();
    }
#if defined(SHADGT_DIAGNOSTICS) || defined(RYGT_VR_DEV)
    t_end = TraceClock::now();
    if (auto& trace = GetTrace(); trace.file) {
        d.vkGetPipelineCacheData(device, cache, &traced_out, nullptr);
        const auto line = fmt::format(
            "{:016x} {} {:x} {:016x} {} {} {} {} {} {} {} {} {} {}\n", key,
            std::is_same_v<RawInfo, VkGraphicsPipelineCreateInfo> ? 'g' : 'c', u32(raw.flags),
            StagesOf(raw), int(had_file), data.size(), traced_out,
            int((traced_feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) != 0),
            int((traced_feedback.flags &
                 VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0),
            us(t_read, t_cache), us(t_cache, t_create), us(t_create, t_write), us(t_write, t_end),
#ifdef RYGT_VR_DEV
            int(same_contents)
#else
            0
#endif
        );
        std::scoped_lock lock{trace.mutex};
        std::fputs(line.c_str(), trace.file);
    }
#endif
    d.vkDestroyPipelineCache(device, cache, nullptr);
    return result;
}

/// FIX-GT7-897: makes a compute pipeline from its file of `generation`, only to see whether the
/// driver takes the file; no file is written or removed, and the pipeline goes at once. `contents`:
/// what the file must hold (XXH3), or, when 0, set to what it holds. `made`: the pipelines asked for
/// at this start; the driver may know them by now without a file, so none is asked for again.
inline DriverBase::Answer Ask(const Instance& instance, vk::Device device,
                              const VkComputePipelineCreateInfo& raw, u32 generation, u64& contents,
                              std::unordered_set<u64>& made) {
    using namespace detail;
    using DriverBase::Answer;
    const auto& folder = Folder(instance);
    const u64 key = KeyOf(raw);
    std::vector<u8> data;
    if (key == 0 || folder.empty() || made.contains(key) ||
        !ReadFile(Pack(instance), folder, key, data, generation)) {
        return Answer::None;
    }
    const u64 holds = XXH3_64bits(data.data(), data.size()) | 1; // never 0
    if (contents != 0 && contents != holds) return Answer::None;
    contents = holds;
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    const VkPipelineCacheCreateInfo cache_info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0,
                                               data.size(), data.data()};
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (d.vkCreatePipelineCache(device, &cache_info, nullptr, &cache) != VK_SUCCESS) return Answer::None;
    VkPipelineCreationFeedback feedback{};
    const VkPipelineCreationFeedbackCreateInfo feedback_info{
        VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, raw.pNext, &feedback, 0, nullptr};
    VkComputePipelineCreateInfo with_feedback = raw;
    with_feedback.pNext = &feedback_info;
    made.insert(key);
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = Make(device, cache, with_feedback, &pipeline);
    if (pipeline != VK_NULL_HANDLE) d.vkDestroyPipeline(device, pipeline, nullptr);
    d.vkDestroyPipelineCache(device, cache, nullptr);
    if (result != VK_SUCCESS || !(feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) {
        return Answer::None;
    }
    return feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT
               ? Answer::Taken
               : Answer::Refused;
}

/// The totals so far, logged at shutdown.
inline void Summary() {
    auto& s = detail::GetStats();
    if (s.hits + s.written + s.unchanged + s.no_key + s.shaderless == 0) return;
    LOG_WARNING(Render_Vulkan,
                "FIX-SGT-192: at exit {} pipelines from their cache files, {} compiled and "
                "written ({} of them over a file that missed), {} unchanged, {} without a key (shared cache), "
                "{} libraries without shaders (no cache, PERF-SGT-444), {} files refused, {} "
                "writes failed, {} MB read",
                s.hits.load(), s.written.load(), s.rewritten.load(), s.unchanged.load(), s.no_key.load(),
                s.shaderless.load(), s.refused.load(), s.write_failed.load(), s.bytes_read.load() >> 20);
}

} // namespace Vulkan::PipelineCacheFiles
