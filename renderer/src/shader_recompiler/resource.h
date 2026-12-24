// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include "common/read_once.h"
#include "common/types.h"
#include "shader_recompiler/ir/type.h"
#include "video_core/amdgpu/resource.h"

#include <boost/container/static_vector.hpp>

namespace Shader {

static constexpr u32 NUM_USER_DATA_REGS = 16;
static constexpr u32 NUM_IMAGES = 64;
static constexpr u32 NUM_BUFFERS = 40;
static constexpr u32 NUM_SAMPLERS = 16;
// FIX-GT7-043: every read of a T# that looks like an FMask takes a place, not only size queries: one
// race launch had up to 6 in a program, and a list that overflows ends the process.
static constexpr u32 NUM_FMASKS = 24;

using SharpLocation = u16;

constexpr SharpLocation UNKNOWN_LOCATION = std::numeric_limits<u16>::max();

template <typename T>
struct SharpFetch {
    static constexpr std::size_t N = sizeof(T) / sizeof(u32);
    static_assert(N <= 8);

    enum class Summary : u8 {
        SingleLoad,
        MultiLoad,
        Invalid,
    };

    Summary summary{Summary::MultiLoad};
    std::array<u32, N> immediates;
    std::array<SharpLocation, N> offsets;
    u8 load_mask;

    bool operator==(const SharpFetch&) const = default;

    /// PERF-062: whether every dword Fetch reads lies within a flattened buffer of this size.
    constexpr bool FitsIn(size_t num_flat_dwords) const {
        if (summary == Summary::SingleLoad) {
            return size_t(offsets[0]) + N <= num_flat_dwords;
        }
        if (summary == Summary::Invalid) {
            return true;
        }
        u8 mask = load_mask;
        for (u32 i = 0; i < N; i++, mask >>= 1) {
            if ((mask & 1) && size_t(offsets[i]) >= num_flat_dwords) {
                return false;
            }
        }
        return true;
    }

    template <u32 num_dwords = N>
        requires(num_dwords <= N)
    constexpr bool Fetch(const u32* flatbuf, T* out) const {
        if (summary == Summary::SingleLoad) [[likely]] {
            std::memcpy(out, flatbuf + offsets[0], num_dwords * sizeof(u32));
            return true;
        } else if (summary == Summary::Invalid) [[unlikely]] {
            return false;
        }
        u8 mask = load_mask;
        std::array<u32, num_dwords> out_dw;
        for (u32 i = 0; i < num_dwords; i++) {
            out_dw[i] = (mask & 1) ? flatbuf[offsets[i]] : immediates[i];
            mask >>= 1;
        }
        std::memcpy(out, out_dw.data(), sizeof(out_dw));
        return true;
    }
};

enum class SharpFetchPostOp : u8 {
    None,
    // For buffers
    BitwiseOrDw1WithImm,
    OffsetByProgramBase,
    // For images,
    ConvertCubeTo2DArray,
    // For samplers
    DisableAnisoIfSingleLod,
    ForceRepeatXyzClamp,
    ForceLastTexelXyClamp,
    ClearAnisoRatioAndThreshold,
    // A scalar-memory base pointer, rather than a guest V# descriptor.
    ReadConstPointer,
    // Sample a cube through a native cube-array view, retaining cross-face filtering.
    NativeCubeSampling,
};

enum class BufferType : u8 {
    Guest,
    Flatbuf,
    BdaPagetable,
    FaultBuffer,
    GdsBuffer,
    SharedMemory,
    ClipPlanes,
    DirectTable, // D2: per-draw guest addresses of the direct buffers + page table
};

struct BufferResource {
    SharpFetch<AmdGpu::Buffer> sharp_fetch{};
    IR::Type used_types{};
    BufferType buffer_type{};
    bool is_written{};
    bool is_formatted{};
    SharpFetchPostOp post_op{};
    u32 post_op_dw1_mask{};

    /// PERF-GTS-479: a bit of used_types no IR type uses (old stores leave it 0): this buffer's
    /// translation has no direct-memory path, because earlier runs never read it in place. Its
    /// draws always bind it as an SSBO.
    static constexpr IR::Type NoDirectFlag = static_cast<IR::Type>(1u << 30);
    bool NoDirect() const noexcept {
        return True(used_types & NoDirectFlag);
    }

    /// D2: read through the direct-memory page table when the draw's table says so.
    bool IsDirectEligible() const noexcept {
        return buffer_type == BufferType::Guest && !is_written && !is_formatted && !NoDirect();
    }

    /// PERF-GTS-479: eligible apart from the learned flag (what the flag is decided for).
    bool IsDirectCandidate() const noexcept {
        return buffer_type == BufferType::Guest && !is_written && !is_formatted;
    }

    bool IsSpecial() const noexcept {
        return buffer_type != BufferType::Guest;
    }

    constexpr AmdGpu::Buffer GetSharp(const auto& info) const noexcept {
        AmdGpu::Buffer buffer;
        if (!sharp_fetch.Fetch(info.flattened_ud_buf.data(), &buffer)) {
            return AmdGpu::Buffer::Null();
        }
        if (post_op == SharpFetchPostOp::ReadConstPointer) {
            u64 address;
            std::memcpy(&address, &buffer, sizeof(address));
            address &= 0xFFFFFFFFFFFFULL;
            // Ordinary guest buffer bindings encode 40-bit addresses. Do not let
            // a wider scalar-memory pointer become stride or swizzle bits.
            if (address >= (1ULL << 40)) {
                return AmdGpu::Buffer::Null();
            }
            buffer = {};
            buffer.base_address = address;
            // Scalar loads have no V# bounds. Binding clamps this open-ended
            // range to the mapped guest allocation before accessing the cache.
            buffer.num_records = UINT32_MAX;
        } else if (post_op == SharpFetchPostOp::BitwiseOrDw1WithImm) {
            reinterpret_cast<u32*>(&buffer)[1] |= post_op_dw1_mask;
        } else if (post_op == SharpFetchPostOp::OffsetByProgramBase) {
            buffer.base_address += info.pgm_base;
        }
        if (!buffer.Valid()) {
            return AmdGpu::Buffer::Null();
        }
        return buffer;
    }
};
using BufferResourceList = boost::container::static_vector<BufferResource, NUM_BUFFERS>;

/// FIX-GT7-043: whether the key tells an FMask from anything else. SHADGT_FMASK_KEY=0: as before.
inline bool FMaskKeyEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_FMASK_KEY");
        return !(env && env[0] == '0');
    });
    return enabled;
}

/// FIX-GT7-125: an MSAA array T# (Color2DMsaaArray, kept by array instructions) is translated:
/// samples and loads read it as a multisampled array, its size is queried without a level. The
/// translation stopped at the image type before (no SPIR-V type, no sample coordinates for it),
/// and GT7's draws with such a T# were queued again and again and never drawn (one failed
/// translation every 2 s in quiet race stretches of 11-08). SHADGT_MSAA_ARRAY_SAMPLE=0: as before.
inline bool MsaaArrayEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_MSAA_ARRAY_SAMPLE");
        return !(env && env[0] == '0');
    });
    return enabled;
}

/// FIX-GT7-125: the multisampled view types the translation handles.
inline bool IsMsaaView(AmdGpu::ImageType type) {
    return type == AmdGpu::ImageType::Color2DMsaa ||
           (type == AmdGpu::ImageType::Color2DMsaaArray && MsaaArrayEnabled());
}

/// FIX-SGT-193: the program of the compute pipeline the recorder bound last (0 before any), for
/// the GPU-thread fault line (DIAG-049): a crash in the driver's bind names its program.
/// PERF-SGT-356: set and read in diagnostics builds only.
inline std::atomic<u64>& LastComputeBindProgram() {
    static std::atomic<u64> program{};
    return program;
}

enum class MipStorageFallbackMode : u16 {
    None,
    DynamicIndex,
    ConstantIndex,
};

struct ImageResource {
    SharpFetch<AmdGpu::Image> sharp_fetch{};
    bool is_depth{};
    bool is_atomic{};
    bool is_array{};
    bool is_written{};
    bool is_r128{};
    u8 constant_mip_index{};
    MipStorageFallbackMode mip_fallback_mode{};
    SharpFetchPostOp post_op{};

    constexpr bool HasSameBinding(const ImageResource& other) const noexcept {
        // Vulkan uses different image types and formats for ordinary and comparison sampling.
        return sharp_fetch == other.sharp_fetch && is_depth == other.is_depth &&
               is_array == other.is_array && mip_fallback_mode == other.mip_fallback_mode &&
               constant_mip_index == other.constant_mip_index && post_op == other.post_op;
    }

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        AmdGpu::Image image{};
        if (!Fetch(info.flattened_ud_buf.data(), &image)) {
            return AmdGpu::Image::Null(is_depth);
        }
        if (post_op == SharpFetchPostOp::ConvertCubeTo2DArray) {
            image.type = u64(AmdGpu::ImageType::Color2DArray);
            image.depth = (image.depth + 1) * 6 - 1;
        }
        if (!image.Valid()) {
            image = AmdGpu::Image::Null(is_depth);
        } else if (!image && AmdGpu::IsFmask(image.GetDataFmt()) && FMaskKeyEnabled()) {
            // FIX-GT7-043: float data GT7 leaves in a slot, not an FMask: an empty slot. As an
            // FMask, its code would have no address to tell it from a T# that isn't one, and each
            // such slot would make a variant (27 on one launch instead of 2).
            image = AmdGpu::Image::Null(is_depth);
        } else if (is_depth) {
            const auto data_fmt = image.GetDataFmt();
            if (data_fmt != AmdGpu::DataFormat::Format16 &&
                data_fmt != AmdGpu::DataFormat::Format32) {
                image = AmdGpu::Image::Null(true);
            }
        }
        return image;
    }

    constexpr bool Fetch(const u32* flatbuf, AmdGpu::Image* out) const {
        if (!is_r128) {
            // Fetch full 8 byte T#
            return sharp_fetch.Fetch(flatbuf, out);
        }
        // Fetch r128 T# and fix pitch
        if (!sharp_fetch.Fetch<4>(flatbuf, out)) {
            return false;
        }
        out->pitch = out->width;
        return true;
    }

    u32 NumBindings(const auto& info) const {
        // The T# is read only when it decides the count.
        if (mip_fallback_mode != MipStorageFallbackMode::DynamicIndex) {
            return 1;
        }
        const AmdGpu::Image tsharp = GetSharp(info);
        if (tsharp.last_level < tsharp.base_level) {
            return 1;
        }
        return tsharp.last_level - tsharp.base_level + 1;
    }
};
using ImageResourceList = boost::container::static_vector<ImageResource, NUM_IMAGES>;

/// FIX-215: whether samplers of cube maps clamp at the faces' edges (SHADGT_CUBE_SAMPLER_CLAMP=0 off).
inline bool CubeSamplerClampEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_CUBE_SAMPLER_CLAMP");
        return !(env && env[0] == '0');
    });
    return enabled;
}

struct SamplerResource {
    SharpFetch<AmdGpu::Sampler> sharp_fetch{};
    SharpFetchPostOp post_op{};
    SharpLocation post_op_tsharp_dw3_off{};
    bool is_depth{};
    bool is_cube{}; ///< FIX-215: sampled with a cube image (read as a 2D array of its faces)
    /// FIX-GT7-182: some instruction reads with this sampler at an explicit level (IMAGE_SAMPLE_L
    /// and its variants). A level the shader chose must not get the DLSS texture bias.
    bool explicit_lod{};

    constexpr AmdGpu::Sampler GetSharp(const auto& info) const noexcept {
        AmdGpu::Sampler sampler{};
        sharp_fetch.Fetch(info.flattened_ud_buf.data(), &sampler);
        if (post_op == SharpFetchPostOp::DisableAnisoIfSingleLod) {
            const u32 tsharp_dw3 = info.flattened_ud_buf[post_op_tsharp_dw3_off];
            if (((tsharp_dw3 >> 12) & 0xff) == 0) {
                sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            }
        } else if (post_op == SharpFetchPostOp::ForceRepeatXyzClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ForceLastTexelXyClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ClearAnisoRatioAndThreshold) {
            sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            sampler.aniso_threshold.Assign(0);
        }
        if (is_cube && CubeSamplerClampEnabled()) {
            // FIX-215: the hardware samples a cube map seamlessly whatever the sampler's address
            // modes; here its faces are layers of a 2D array, so a wrapping sampler filtered the
            // texels of a face's far edge into its near one: a bright line where the sky cube's
            // faces meet (GT7). Each face is clamped at its edges instead.
            sampler.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
        }
        return sampler;
    }
};
using SamplerResourceList = boost::container::static_vector<SamplerResource, NUM_SAMPLERS>;

struct FMaskResource {
    // FIX-GT7-043: as the image's own fetch. Eight dwords read in a row from the first one's place
    // went past the buffer's end for a T# of four, and were another T# for one with scattered dwords.
    SharpFetch<AmdGpu::Image> sharp_fetch{};
    bool is_r128{};
    bool size_read{};

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        AmdGpu::Image image{};
        const bool fetched = is_r128 ? sharp_fetch.Fetch<4>(info.flattened_ud_buf.data(), &image)
                                     : sharp_fetch.Fetch(info.flattened_ud_buf.data(), &image);
        return fetched ? image : AmdGpu::Image::Null(false);
    }
};
using FMaskResourceList = boost::container::static_vector<FMaskResource, NUM_FMASKS>;

struct PushData {
    static constexpr u32 XOffsetIndex = 0;
    static constexpr u32 YOffsetIndex = 1;
    static constexpr u32 XScaleIndex = 2;
    static constexpr u32 YScaleIndex = 3;
    static constexpr u32 BufOffsetIndex = 4;
    /// After the six buffer-offset vectors.
    static constexpr u32 QuadSampleMaskIndex = 10;
    /// FIX-227: the hull shader LDS scratch address (bit 0: the writer pass), in the quad sample
    /// mask's place (only draws whose mask is all ones use it), so the push block keeps its size
    /// and every cached pipeline stays valid.
    static constexpr u32 LdsScratchIndex = QuadSampleMaskIndex;
    /// NEO-GTS-513: when that slot is taken (a game AA mask, FIX-227's LDS scratch), a pixel-rate
    /// shader of the PS4 Pro checkerboard finds its sample 0 positions (a byte a quad pixel) in
    /// the last word of the pixel shader's buffer offsets (Backend::StageBufferOffsetBase: bytes
    /// 0-15), free when it has 12 buffers at most (one offset byte a buffer, from 0).
    static constexpr u32 Sample0OffsetsByte = 12;
    static constexpr u32 Sample0OffsetsMaxBuffers = 12;

    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    /// 96 offsets, each stage with its own range (Backend::StageBufferOffsetBase).
    std::array<u8, 96> buf_offsets;
    std::array<u32, 2> quad_sample_mask{~0u, ~0u};

    /// FEAT-SGT-082 (bindless): where in buf_offsets a stage set's table address (u64) lies.
    static constexpr u32 BindlessTableByte(u32 set) {
        return 16 + set * 8;
    }
    void SetBindlessTable(u32 set, u64 address) {
        std::memcpy(&buf_offsets[BindlessTableByte(set)], &address, sizeof(address));
    }

    u64 BindlessTable(u32 set) const { // FEAT-SGT-094
        u64 address = 0;
        std::memcpy(&address, &buf_offsets[BindlessTableByte(set)], sizeof(address));
        return address;
    }

    void AddOffset(u32 binding, u32 offset) {
        ASSERT(offset < 256 && binding < buf_offsets.size());
        buf_offsets[binding] = offset;
    }
};
static_assert(offsetof(PushData, quad_sample_mask) == 112 && sizeof(PushData) == 120);
static_assert(sizeof(PushData) <= 128,
              "PushData size is greater than minimum size guaranteed by Vulkan spec");

} // namespace Shader
