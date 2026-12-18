// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include "common/serdes.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

// Set before cache readers/workers start; candidate blobs are ignored on other profiles.
void SetSingleSampleBarycentricCacheEnabled(bool enabled);
void SetVertexOrderCheckCacheEnabled(bool enabled); // AMD-307
void SetDiscardKillCacheEnabled(bool enabled);      // FIX-223
void SetNativeCubeCacheEnabled(bool enabled);       // FIX-GT7-083

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata);
void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata);
/// FIX-SGT-097: `now` as in Storage::DataBase::Save; both return what it returned.
bool RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash, size_t perm_idx,
                        bool now = false);
bool RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx, bool now = false);
/// FIX-GT7-088: `other_cube_sampling` is set when a whole entry was refused only because the other
/// engine's cube sampling made it (FIX-GT7-083): its index is that translation's, not a free one.
bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx,
                    bool* other_cube_sampling = nullptr);
/// PERF-038: the program hash and permutation index of stored shader metadata, without decoding
/// the rest (decoding registers SRT walker code, which only the GPU thread may do).
/// FEAT-GTS-470: writes a stored graphics pipeline file at once (see RegisterPipelineData).
/// PERF-SGT-443: stored in the shader store (its pack) as `name` (g_<hash>), written now.
bool WriteStoredGraphicsPipeline(const std::string& name, const GraphicsPipelineKey& key,
                                 GraphicsPipeline::SerializationSupport& sdata);
bool PeekShaderMeta(std::vector<u8>&& blob, u64& pgm_hash, size_t& perm_idx);
/// FIX-SGT-119: a stored permutation's specialization as LoadShaderMeta reads it, without its
/// shader info (nothing registered: any thread). `spec.info` is left as the caller set it.
bool PeekShaderSpec(std::vector<u8>&& blob, Shader::StageSpecialization& spec, size_t& perm_idx);
/// PERF-038: a stored graphics pipeline of the current key version (others are skipped).
bool LoadStoredGraphicsPipeline(std::vector<u8>&& blob, GraphicsPipelineKey& key,
                                GraphicsPipeline::SerializationSupport& sdata);

} // namespace Vulkan
