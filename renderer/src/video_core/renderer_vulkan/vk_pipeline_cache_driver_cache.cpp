// REFACTOR-SGT-308: PipelineCache's construction, destruction and the driver cache, moved from vk_pipeline_cache.cpp.
#include "common/bindless_switch.h"
#include "video_core/shader_store_prune.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {

// DIAG-SGT-144 (RyGT #86, SHADGT_DIAG_TES_DUMP=<hex domain shader hash>): a host-visible buffer
// with a device address that the domain shader appends to while word 0 is set (EmitTesDump). A file
// named tes-dump.now in the RyGT folder turns it on for 2 s; then the counts and records are
// written to captures\tes-dump-<n>.bin (header: 3 u32 words enabled/vertices/patches, then the
// raw buffer). Allocated once and never freed (diagnosis only).
static u64 DiagTesDumpHash() {
    static const u64 hash = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_TES_DUMP");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : 0ull;
    }();
    return hash;
}
static u64 DiagTesDumpAddress(const Instance& instance) {
    static const u64 address = [&]() -> u64 {
        if (DiagTesDumpHash() == 0)
            return 0;
        const vk::Device device = instance.GetDevice();
        constexpr vk::DeviceSize size = 256 + 512ull * 1024 * 8 * 4 + 16ull * 1024 * (4 + 256) * 4;
        const auto [buffer_result, buffer] = device.createBuffer(vk::BufferCreateInfo{
            .size = size,
            .usage = vk::BufferUsageFlagBits::eStorageBuffer |
                     vk::BufferUsageFlagBits::eShaderDeviceAddress,
        });
        if (buffer_result != vk::Result::eSuccess)
            return 0;
        const auto requirements = device.getBufferMemoryRequirements(buffer);
        const auto properties = instance.GetPhysicalDevice().getMemoryProperties();
        constexpr auto wanted =
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        u32 type = ~0u;
        for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) &&
                (properties.memoryTypes[i].propertyFlags & wanted) == wanted) {
                type = i;
                break;
            }
        }
        if (type == ~0u)
            return 0;
        const vk::MemoryAllocateFlagsInfo flags{.flags =
                                                    vk::MemoryAllocateFlagBits::eDeviceAddress};
        const auto [memory_result, memory] = device.allocateMemory(vk::MemoryAllocateInfo{
            .pNext = &flags, .allocationSize = requirements.size, .memoryTypeIndex = type});
        if (memory_result != vk::Result::eSuccess)
            return 0;
        if (device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess)
            return 0;
        const auto [map_result, mapped] = device.mapMemory(memory, 0, size);
        if (map_result != vk::Result::eSuccess)
            return 0;
        std::memset(mapped, 0, size);
        auto* words = static_cast<volatile u32*>(mapped);
        const u64 gpu = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
        const auto root = Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path();
        static std::jthread watch{[words, size, root](std::stop_token stop) {
            u32 n = 0;
            while (!stop.stop_requested()) {
                std::error_code error;
                if (std::filesystem::remove(root / "tes-dump.now", error)) {
                    words[1] = 0;
                    words[2] = 0;
                    words[3] = 0; // hull read trace count
                    words[0] = 1;
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    words[0] = 0;
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    std::filesystem::create_directories(root / "captures", error);
                    const auto path = root / "captures" / fmt::format("tes-dump-{}.bin", n++);
                    std::ofstream out{path, std::ios::binary};
                    out.write(reinterpret_cast<const char*>(const_cast<const u32*>(words)),
                              std::streamsize(size));
                    LOG_WARNING(Render_Vulkan,
                                "DIAG-SGT-144: TES dump of {:#x}: {} vertices, {} patches, {} "
                                "hull reads traced -> {}",
                                DiagTesDumpHash(), words[1], words[2], words[3], path.string());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        }};
        LOG_WARNING(Render_Vulkan,
                    "DIAG-SGT-144: TES dump for {:#x} ready at {:#x}; create {} to capture",
                    DiagTesDumpHash(), gpu, (root / "tes-dump.now").string());
        return gpu;
    }();
    return address;
}
u64 DiagLdsReadCountersAddress(const Instance& instance) {
    static const u64 address = [&]() -> u64 {
        const char* env = std::getenv("SHADGT_DIAG_LDS_READS");
        if (!(env && env[0] == '1')) return 0;
        const vk::Device device = instance.GetDevice();
        constexpr vk::DeviceSize size = 64 * 8;
        const auto [buffer_result, buffer] = device.createBuffer(vk::BufferCreateInfo{
            .size = size,
            .usage = vk::BufferUsageFlagBits::eStorageBuffer |
                     vk::BufferUsageFlagBits::eShaderDeviceAddress,
        });
        if (buffer_result != vk::Result::eSuccess) return 0;
        const auto requirements = device.getBufferMemoryRequirements(buffer);
        const auto properties = instance.GetPhysicalDevice().getMemoryProperties();
        constexpr auto wanted = vk::MemoryPropertyFlagBits::eHostVisible |
                                vk::MemoryPropertyFlagBits::eHostCoherent;
        u32 type = ~0u;
        for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) &&
                (properties.memoryTypes[i].propertyFlags & wanted) == wanted) {
                type = i;
                break;
            }
        }
        if (type == ~0u) return 0;
        const vk::MemoryAllocateFlagsInfo flags{
            .flags = vk::MemoryAllocateFlagBits::eDeviceAddress};
        const auto [memory_result, memory] = device.allocateMemory(vk::MemoryAllocateInfo{
            .pNext = &flags, .allocationSize = requirements.size, .memoryTypeIndex = type});
        if (memory_result != vk::Result::eSuccess) return 0;
        if (device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess) return 0;
        const auto [map_result, mapped] = device.mapMemory(memory, 0, size);
        if (map_result != vk::Result::eSuccess) return 0;
        std::memset(mapped, 0, size);
        g_lds_read_counters.store(static_cast<u32*>(mapped), std::memory_order_release);
        const u64 gpu = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
        LOG_WARNING(Render_Vulkan, "DIAG-GTS-459: hull shader LDS read counters at {:#x}", gpu);
        return gpu;
    }();
    return address;
}

// FIX-SGT-134: the game waits at the renderer's start gate (Common::GuestClock), before its first
// call into the renderer returns, until the splash precompile is done; its clock is not held, so
// none of its threads works through the hold in no time. Holding only the clock (PERF-102), the
// game ran its start under a 12-15 s splash in no time and GT Sport, past its HDR switch, drew
// its SDR shader variants into the HDR10 display buffers (cyan sky, burnt whites).
// The gate makes the start ~5 s longer (the game's own start no longer runs under the hold), so
// by default it is only where the held clock did harm: GT Sport with an HDR10 output (the
// launcher's HDR box and a display in HDR). GT Sport in SDR draws its SDR variants anyway, and
// GT7's HDR was right under the old hold (played 23-11, RTX 4070 only): both keep the old hold.
// SHADGT_PRECOMPILE_START_GATE=1: the gate for every start; 0: never.
bool SwapchainOffersHdr10(); // vk_swapchain.cpp, made before the pipeline cache

static bool PrecompileStartGateOn() {
    static const bool on = [] {
        if (const char* env = std::getenv("SHADGT_PRECOMPILE_START_GATE"); env && *env) {
            return env[0] != '0';
        }
        return !Common::IsGt7() && SwapchainOffersHdr10();
    }();
    return on;
}

bool CompileSlowMotion() {
    const s64 last = g_last_skip_ns.load(std::memory_order_relaxed);
#ifdef RYTY_GPU
    // FIX-113: a race keeps going at full speed while its new pipelines build (objects show a
    // moment later instead of the race slowing down). -DisablePerf 136 slows races down too.
    static const bool race_keeps_going = Common::PerfFeatureEnabled(136);
    if (race_keeps_going && RytyGtsInRace()) {
        return false;
    }
#endif
    return CompileMode() == 1 && last != 0 &&
           std::chrono::steady_clock::now().time_since_epoch().count() - last < 50'000'000;
}

static void SlowMotionThread(std::stop_token stop) {
    Common::SetCurrentThreadName("shadGT:CompileSlowMotion");
    using namespace std::chrono_literals;
    while (!stop.stop_requested()) {
        if (!CompileSlowMotion()) {
            std::this_thread::sleep_for(5ms);
            continue;
        }
        Common::GuestClock::TakeHold();
        std::this_thread::sleep_for(3ms);
        Common::GuestClock::ReleaseHold();
        std::this_thread::sleep_for(1ms);
    }
}

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

// PERF-GT7-117 : SHADGT_MANIFEST_PRETRANSLATE (on unless =0, FEAT-GTS-478) translates at start, the
// manifest's records whose program the shader store does not have, from the local code, and
// stores them as a draw's translation would be: the draws then find them as in a warm start
// instead of waiting for (or skipping on) their translations. A record is stored only when every
// guest read replays as recorded. shadGT: an index is taken only where the store has nothing
// (UnoccupiedShaderSlot, FIX-271), and programs the store has are never touched.
// FEAT-GTS-470: the per-GPU folders (<vendor>-<device>) of older manifests, merged into the one
// folder: each record rewritten there with the folder's GPU as its origin. A folder whose records
// were all merged is renamed <vendor>-<device>.merged, so nothing is deleted.
static void MergeManifestFolders() {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> folders;
    for (const auto& entry : fs::directory_iterator(g_manifest_dir, ec)) {
        const auto name = entry.path().filename().string();
        unsigned vendor = 0, device = 0;
        char rest = 0;
        if (entry.is_directory() && name.size() == 9 &&
            std::sscanf(name.c_str(), "%4x-%4x%c", &vendor, &device, &rest) == 2) {
            folders.push_back(entry.path());
        }
    }
    for (const auto& folder : folders) {
        unsigned vendor = 0, device = 0;
        std::sscanf(folder.filename().string().c_str(), "%4x-%4x", &vendor, &device);
        u64 merged = 0, failed = 0;
        for (const auto& entry : fs::directory_iterator(folder, ec)) {
            if (entry.path().extension() != ".rec") continue;
            ManifestRecord r;
            if (!ReadManifestRecord(entry.path(), r)) {
                ++failed;
                continue;
            }
            if (r.origin_vendor == 0) {
                r.origin_vendor = vendor;
                r.origin_device = device;
            }
            if (WriteManifestRecordFile(r)) ++merged;
            else ++failed;
        }
        if (failed == 0) {
            auto renamed = folder;
            renamed += ".merged";
            fs::rename(folder, renamed, ec);
        }
        LOG_WARNING(Render_Vulkan, "FEAT-GTS-470: manifest folder {} merged: {} records, {} not "
                    "merged{}", folder.filename().string(), merged, failed,
                    failed ? " (folder kept)" : "");
    }
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    if (liverpool) {
        liverpool->on_command_buffer_start = [this] { ReadAheadAtBufferStart(); };
    }
    PipelineUses::Preload(); // FIX-SGT-192: the use counts are read here, not by a draw
    // FIX-SGT-289 (RyGT #220): no relaxed float by default on NVIDIA drivers 600+ (black GT7 tyres).
    Shader::relaxed_float_default.store(
        !(instance.GetVendorID() == 0x10DE && ((instance.GetDriverVersion() >> 22) & 0x3ff) >= 600),
        std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "FIX-SGT-289: relaxed float {}", Shader::RelaxedFloat() ? "on" : "off");
    Shader::joined_mad_default.store(VideoCore::CurrentTitleDefaults().joined_mad &&
                                         instance.GetVendorID() == 0x10DE && Common::BindlessOn(),
                                     std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "PERF-GT7-318: bindless {}, joined multiply-adds {}", Common::BindlessOn() ? "on" : "off",
             Shader::JoinedMad() ? "on" : "off");
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        // FIX-SGT-193: SHADGT_FLOAT64=0 translates as for a GPU without 64-bit floats (Intel Arc
        // A-series), to check that path on another GPU.
        .support_float64 = instance.IsShaderFloat64Supported() && [] {
            const char* env = std::getenv("SHADGT_FLOAT64");
            return !(env && env[0] == '0');
        }(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        // FIX-223 (SHADGT_DISCARD_KILL=0 or 1 overrides): AMD ends discarded pixels at once.
        .discard_kills = [&] {
            const char* env = std::getenv("SHADGT_DISCARD_KILL");
            return env && *env ? *env == '1'
                               : instance.GetDriverID() == vk::DriverId::eAmdProprietary;
        }(),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .amd_vertex_order = instance_.GetAmdVertexOrder(), // AMD-311
        // AMD-313: FIX-215/216 drew the purple car again on an RX 7600 (fresh store), so RX 7000
        // cards leave them out; SHADGT_AMD_NAN_RULES=0/1 overrides for any GPU.
        .amd_nan_rules =
            [] {
                if (const char* env = std::getenv("SHADGT_AMD_NAN_RULES"); env && *env) {
                    return env[0] != '0';
                }
                return GetStoreGpuFamily() != StoreGpuFamily::AmdRdna3;
            }(),
        // FIX-GT7-138: SHADGT_MED3_NAN=0 turns the rule off. Shaders already in the store keep the
        // rule they were translated with: compare in a store of their own (SHADGT_SHADER_STORE_TAG).
        .med3_nan_rule =
            [] {
                const char* env = std::getenv("SHADGT_MED3_NAN");
                return !(env && env[0] == '0');
            }(),
        .supports_quad_derivatives = instance_.IsQuadDerivativesSupported(), // AMD-306
        .vertex_order_check = instance_.IsVertexOrderCheckEnabled(),         // AMD-307
        // AMD-315: on AMD's explicit vertex path a V_INTERP_MOV makes the whole attribute
        // per-vertex, and the other components' V_INTERP_P2 reads then return vertex 0: flat,
        // single-colour triangles (hills at Fuji on an RX 6600 XT). AMD's older compiler keeps
        // that path (AMD-314), so it does GCN's P1/P2 arithmetic by hand, as 217d4011 does for
        // the KHR path. SHADGT_MANUAL_INTERP=0/1 overrides.
        // DIAG-230 (port, diagnosis): SHADGT_DIAG_NO_MANUAL_INTERP turns off NVIDIA's default
        // hand-made interpolation (its translations get a store of their own, cache_storage.cpp).
        .needs_manual_interpolation =
            [&] {
                if (const char* env = std::getenv("SHADGT_MANUAL_INTERP"); env && *env) {
                    return env[0] != '0';
                }
                return (instance.IsFragmentShaderBarycentricSupported() &&
                        instance.GetDriverID() == vk::DriverId::eNvidiaProprietary &&
                        !Common::DiagEnv("SHADGT_DIAG_NO_MANUAL_INTERP")) ||
                       (instance.IsAmdShaderExplicitVertexParameterSupported() &&
                        instance.IsAmdLegacyShaderCompiler()) ||
                       AmdManualInterpByDefault(); // FIX-SGT-145
            }(),
        // PERF-SGT-151: only on AMD's older compiler (AMD-315's cause, V_INTERP_MOV making its
        // attribute per-vertex, is known there). RX 7000/9000 (FIX-SGT-145) keep every attribute.
        .manual_interp_mov_only =
            [&] {
                const char* env = std::getenv("SHADGT_MANUAL_INTERP_ALL");
                return !(env && env[0] == '1') &&
                       ((instance.IsAmdShaderExplicitVertexParameterSupported() &&
                         instance.IsAmdLegacyShaderCompiler()) ||
                        Shader::InterpByAttribute()); // PERF-SGT-264
            }(),
        // FIX-SGT-139: GCN code leaves out the shared memory barriers of a 64-thread workgroup,
        // one wave there. RX 7000/9000 on AMD's driver (LLPC) need them too, though their compute
        // runs 64 wide (RyGT #92: GT7 sky flicker on an RX 9050, gone with them); so do they on
        // RADV (FIX-SGT-410).
        // SHADGT_LDS_BARRIERS=1: on for any GPU, other value: off; part of the store key.
        .needs_lds_barriers =
            [&] {
                if (const char* env = std::getenv("SHADGT_LDS_BARRIERS"); env && *env) {
                    return env[0] == '1';
                }
                return instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                       instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp ||
                       AmdLdsBarriersByDefault();
            }(),
        .intel_arc_workarounds = instance.IsIntel(),
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
    };
    if (SingleSampleBarycentricRequested() && instance.GetVendorID() == 0x1002) { // FIX-GT7-061
        LOG_WARNING(Render_Vulkan, "AMD-BARY: single-sample compiler path enabled; KHR {}",
                    profile.supports_fragment_shader_barycentric);
    }
    // D2: read-only guest buffers are read in place through the direct-memory page table.
    profile.direct_buffers =
        VideoCore::DirectMemory::Enabled() && instance.IsExternalMemoryHostSupported();
    profile.bindless = Common::BindlessOn(); // FEAT-SGT-082
    // PERF-GTS-479: buffers earlier runs never read in place, read before any translation.
    // FIX-SGT-202: only with SHADGT_LEARNED_DIRECT=1.
    if (profile.direct_buffers && !Shader::DirectLearning::Enabled()) {
        LOG_INFO(Render_Vulkan, "FIX-SGT-202: every buffer keeps its direct-memory path; learning "
                                "from shaders/<serial>.direct-reads is off (SHADGT_LEARNED_DIRECT=1: on)");
    }
    if (profile.direct_buffers && Shader::DirectLearning::Enabled()) {
        const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                          fmt::format("{}.direct-reads", serial);
        const size_t shaders = Shader::DirectLearning::Load(path);
        LOG_INFO(Render_Vulkan,
                 "PERF-GTS-479: {} shaders in {}; buffers they never read in place are "
                 "translated without the direct-memory path (SHADGT_LEARNED_DIRECT=1)",
                 shaders, path.string());
    }
    LOG_INFO(Render_Vulkan, "FIX-SGT-139: shared memory barriers in 64-thread compute: {}",
             profile.needs_lds_barriers);
    profile.lds_read_counters = DiagLdsReadCountersAddress(instance); // DIAG-GTS-459
    profile.tess_attr_pad = TessAttrPad();                            // FIX-SGT-143
    if (profile.tess_attr_pad != 0) {
        LOG_INFO(Render_Vulkan,
                 "FIX-SGT-143: hull and domain shaders declare {} more control-point "
                 "attribute(s) (SHADGT_TESS_ATTR_PAD)",
                 profile.tess_attr_pad);
    }
    profile.tes_dump_address = DiagTesDumpAddress(instance); // DIAG-SGT-144
    profile.tes_dump_hash = DiagTesDumpHash();
#ifdef RYTY_GPU
    // FIX-GTS-364 (FIX-GT7-151): an RX 480 drew GT7 right only with the legacy 2D-array cube
    // sampling path, so GCN Radeons take it by default. SHADGT_NATIVE_CUBE=0 picks the legacy
    // path on any GPU, =1 the native one.
    {
        const char* native_cube_env = std::getenv("SHADGT_NATIVE_CUBE");
        const bool native_cube = native_cube_env && *native_cube_env ? native_cube_env[0] != '0'
                                                                     : !instance.IsAmdGcn();
        profile.native_cube_sampling =
            NativeModeRequested() && instance.IsImageCubeArraySupported() && native_cube;
        LOG_INFO(Render_Vulkan, "FIX-GTS-364 (FIX-GT7-151): native cube sampling {}{}",
                 profile.native_cube_sampling ? "on" : "off",
                 native_cube_env && *native_cube_env ? " (SHADGT_NATIVE_CUBE)"
                 : instance.IsAmdGcn()              ? " (GCN Radeon)"
                                                    : "");
    }
    SetNativeCubeCacheEnabled(profile.native_cube_sampling);
#endif
    SetVertexOrderCheckCacheEnabled(profile.vertex_order_check); // AMD-307
    SetDiscardKillCacheEnabled(profile.discard_kills);           // FIX-223
    SetSingleSampleBarycentricCacheEnabled(UseSingleSampleBarycentric(
        instance.GetVendorID(), profile.supports_fragment_shader_barycentric, 1,
        SingleSampleBarycentricRequested())); // FIX-419-GTS (FIX-GT7-061)
    CreateDriverCache();
    // FIX-GT7-897: before anything asks for a stored pipeline.
    try { CheckDriverBase(); }
    catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "FIX-GT7-897: check of the stored pipelines stopped: {}", e.what()); }
    if (WarmComputeOn()) {
        try {
            warm_compute_thread = std::jthread([this](std::stop_token stop) {
                try { WarmComputePipelines(stop); }
                catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "Warm compute stopped: {}", e.what()); }
                catch (...) { LOG_WARNING(Render_Vulkan, "Warm compute stopped unexpectedly"); }
            });
        } catch (const std::exception& e) {
            LOG_WARNING(Render_Vulkan, "Warm compute unavailable: {}", e.what());
        }
    }
    // PERF-GT7-108: the compile pack's start-up compile (SHADGT_COMPILE_PACK=1, off by default).
    static const bool so_cache = [] {
        const char* env = std::getenv("SHADGT_SO_CACHE");
        return !(env && env[0] == '0');
    }();
    if (CompilePack::CompileOn() && so_cache && instance.IsShaderObjectEnabled()) {
        try {
            compile_pack_thread = std::jthread([this](std::stop_token stop) {
                try { CompilePackShaders(stop); }
                catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "PERF-GT7-108: compile pack stopped: {}", e.what()); }
                catch (...) { LOG_WARNING(Render_Vulkan, "PERF-GT7-108: compile pack stopped unexpectedly"); }
            });
        } catch (const std::exception& e) {
            LOG_WARNING(Render_Vulkan, "PERF-GT7-108: compile pack unavailable: {}", e.what());
        }
    } else if (CompilePack::CompileOn()) {
        // FIX-GT7-136: the pack's recipes are shader object sets, and SPIR-V is kept only with
        // shader objects on; with pipelines (the default since FIX-GTS-366) there is nothing to compile.
        LOG_WARNING(Render_Vulkan, "PERF-GT7-108: the compile pack needs shader objects (see "
                                   "SO-001; SHADGT_SHADER_OBJECT=1{}): no start-up compile",
                    so_cache ? "" : "; SHADGT_SO_CACHE not 0");
    }
    bool pretranslate_wanted = false;
    {
        // PERF-GT7-111: the manifest and capture folders, and the start-up verification.
        const auto cache_dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir);
        const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
        // FEAT-GTS-470: one folder for every GPU's records; older per-GPU folders merged into it.
        g_manifest_vendor = instance.GetVendorID();
        g_manifest_device = instance.GetDeviceID();
        g_manifest_dir = cache_dir / fmt::format("{}.manifest", serial);
        g_capture_dir = cache_dir / fmt::format("{}.capture", serial);
        g_programs_dir = cache_dir / fmt::format("{}-programs", serial); // FEAT-GTS-470
        const auto manifest_on = [](const char* name) {
            const char* env = std::getenv(name);
            return env && env[0] == '1';
        };
        // FEAT-GTS-478: pre-translation is on unless SHADGT_MANIFEST_PRETRANSLATE=0: a manifest
        // from RyGTS's Set up (or this PC's own records) is translated on the splash screen.
        const char* pretranslate = std::getenv("SHADGT_MANIFEST_PRETRANSLATE");
        pretranslate_wanted = !(pretranslate && pretranslate[0] == '0');
        if (ManifestRecordOn() || manifest_on("SHADGT_MANIFEST_VERIFY") || pretranslate_wanted) {
            try { MergeManifestFolders(); }
            catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "FEAT-GTS-470: manifest merge stopped: {}", e.what()); }
        }
        const char* verify = std::getenv("SHADGT_MANIFEST_VERIFY");
        if (verify && verify[0] == '1') {
            try {
                verify_thread = std::jthread([this](std::stop_token stop) {
                    try { VerifyManifest(stop); }
                    catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "PERF-GT7-111: verification stopped: {}", e.what()); }
                });
            } catch (const std::exception& e) {
                LOG_WARNING(Render_Vulkan, "PERF-GT7-111: verification unavailable: {}", e.what());
            }
        }
        // FEAT-SGT-316: a part of the tour compiles on every core: the splash's boost (every
        // startup worker, SetCompileCoresWide) while it runs. Its builds are made after the
        // splash, so the workers are there. FEAT-SGT-401: its translations too.
        ShaderCapture::SetTourBoost([this](bool on) {
            if (build_workers) {
                build_workers->SetBoost(on);
            }
            if (translate_workers) {
                translate_workers->SetWide(on);
            }
            LOG_INFO(Render_Vulkan, "FEAT-SGT-316: preparation tour part {}: compiles on {}",
                     on ? "started" : "ended", on ? "every core" : "the usual cores");
        });
        // FEAT-SGT-324: whether the tour's pipelines are all built, and whether any file failed.
        ShaderCapture::SetTourStoreCheck([this] {
            return ShaderCapture::TourStore{
                .building = build_workers && !build_workers->ForegroundIdle(),
                .failed_writes =
                    PipelineCacheFiles::detail::GetStats().write_failed.load(std::memory_order_relaxed) +
                    Storage::BlobWriteFailures()};
        });
    }
    // PERF-032: the shader store is used again, without the startup precompile Lance had removed:
    // a program's stored translations are read when a draw first uses it, and new translations
    // are stored. -DisablePerf 47 leaves the store closed.
    // FIX-186 (RyGT): at any RAM setting. The launcher's 16 GB setting turns
    // pipeline_cache_enabled off for the driver's cache file, and that closed the store too, so
    // with 16 GB nothing was written to or read from the shaders folder (Lance, 2026-10-21).
#ifdef RYTY_GPU
    const char* shader_store = std::getenv("SHADGT_SHADER_STORE");
    const bool store_wanted = !(shader_store && shader_store[0] == '0');
#else
    const bool store_wanted = EmulatorSettings.IsPipelineCacheEnabled();
#endif
#ifndef NDEBUG
    // Instrumented shader binaries share ordinary shader keys. Keep this Debug run
    // out of the persistent store so later normal runs cannot load them.
    const char* nan_trace = std::getenv("SHADGT_NAN_TRACE");
    const bool instrumenting = nan_trace && std::strtoull(nan_trace, nullptr, 16) != 0;
#else
    constexpr bool instrumenting = false;
#endif
    if (store_wanted && !instrumenting && Common::PerfFeatureEnabled(47)) {
        if (EmulatorSettings.IsPipelineCacheArchived()) {
            LOG_WARNING(Render_Vulkan, "PERF-032: the shader store is not used with an archived "
                                       "pipeline cache (pipeline_cache_archived)");
        } else {
            Storage::DataBase::Instance().Open();
            use_stored_shaders = Storage::DataBase::Instance().IsOpened();
            if (use_stored_shaders) LoadElseScopeFixed();
            if (pretranslate_wanted && use_stored_shaders) { // PERF-GT7-117
                try {
                    g_pretranslate_pending = true; // FEAT-GTS-469, before the precompile starts
                    pretranslate_thread = std::jthread([this](std::stop_token stop) {
                        try { PretranslateManifest(stop); }
                        catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "PERF-GT7-117: pre-translation stopped: {}", e.what()); }
                    });
                } catch (const std::exception& e) {
                    g_pretranslate_pending = false;
                    LOG_WARNING(Render_Vulkan, "PERF-GT7-117: pre-translation unavailable: {}", e.what());
                }
            }
            const char* readers = std::getenv("SHADGT_STORE_READERS");
            if (use_stored_shaders && !(readers && readers[0] == '0')) {
                try { store_readers = std::make_unique<StoreReaders>(8, *this); }
                catch (const std::exception& e) {
                    LOG_WARNING(Render_Vulkan, "Shader store readers unavailable, using synchronous reads: {}", e.what());
                }
            }
            // D10: the old renderer's translations stand in while the new renderer's are built.
            // SHADGT_LEGACY_FALLBACK=0 turns it off.
            // SHD-002: not with stage descriptor sets: the old translations bind everything
            // in set 0.
            if (profile.direct_buffers && false) {
                const char* fallback_env = std::getenv("SHADGT_LEGACY_FALLBACK");
                if (!fallback_env || fallback_env[0] != '0') {
                    Storage::DataBase::Legacy().OpenLegacy();
                    legacy_fallback = Storage::DataBase::Legacy().IsOpened();
#ifndef NDEBUG
                    legacy_stats.since = std::chrono::steady_clock::now();
#endif
                    LOG_WARNING(Render_Vulkan, "D10: old-renderer shader fallback {}",
                                legacy_fallback ? "on" : "off (no old shader store)");
                }
            }
            LOG_WARNING(Render_Vulkan,
                        "PERF-032: shader translations are loaded from the store on first use");
            // PERF-038: opt-in (SHADGT_PREWARM=1): the stored pipelines are built in the
            // background while the game runs, most recently used first. -DisablePerf 52. ryGT
            // turns it on unless SHADGT_PREWARM=0, so GTSport.exe runs without a launcher.
            const char* prewarm = std::getenv("SHADGT_PREWARM");
#ifdef RYTY_GPU
            // PERF-098: GPU.precompile_shaders unless the variable says otherwise, for both games
            // (PERF-GT7-137: GT7 no longer has its own "off"; the title-screen device loss that
            // kept it off went with FIX-GT7-187).
            const bool prewarm_on =
                prewarm ? prewarm[0] != '0' : EmulatorSettings.IsPrecompileShaders();
#else
            const bool prewarm_on = prewarm && prewarm[0] == '1';
#endif
            if (prewarm_on && Common::PerfFeatureEnabled(52)) {
                if (!instance.IsVertexInputDynamicState()) {
                    LOG_WARNING(Render_Vulkan, "PERF-038: background pipeline builds need dynamic "
                                               "vertex input; not available here");
                } else {
                    prewarm_enabled = true;
#ifdef RYTY_GPU
                    // FIX-SGT-134: made while the game's first call into the renderer waits for
                    // its initialization; that call returns once the hold is released.
                    if (PrecompileStartGateOn()) {
                        TakePrecompileHold(false);
                        Common::GuestClock::CloseStartGate();
                        LOG_WARNING(Render_Vulkan, "FIX-SGT-134: the game waits at the start gate "
                                                   "until the splash precompile is done, its clock "
                                                   "running (SHADGT_PRECOMPILE_START_GATE=0: it runs "
                                                   "under the hold, as before)");
                    } else {
                        LOG_WARNING(Render_Vulkan, "FIX-SGT-134: no start gate ({}): the game runs "
                                                   "under the splash hold, its clock held",
                                    Common::IsGt7() ? "GT7" : "GT Sport without an HDR10 output");
                    }
#endif
#ifndef NDEBUG
                    prewarm_stats.since = std::chrono::steady_clock::now();
#endif
                    // FIX-SGT-440: the record of the builds finished so far, while they run.
                    precompiled_saver = std::jthread{
                        [this](std::stop_token stop) { PrecompiledProgressSaver(stop); }};
                    if (AsyncPipelines()) { // PERF-GT7-810 (switched off it only counts)
                        race_preload_thread = std::jthread{[this](std::stop_token stop) { RacePreloadThread(stop); }};
                    }
                    prewarm_reader = std::jthread{[this](std::stop_token stop) {
                        PrewarmRead(stop);
                        // FIX-SGT-255: once every queued build is done (the hold's limit may let
                        // the game go before), what this start built is recorded.
                        if (precompiled_save) {
                            while (!stop.stop_requested() && GetPrecompileProgress().active) {
                                std::this_thread::sleep_for(std::chrono::milliseconds{100});
                            }
                            if (!stop.stop_requested()) SavePrecompiled();
                        }
                        // FEAT-GTS-471: the recipes, once the game plays (and a while into it).
                        if (!ManifestRecordOn()) return;
                        const auto since = std::chrono::steady_clock::now();
                        while (!stop.stop_requested() &&
                               (PrecompileHoldsGame() ||
                                std::chrono::steady_clock::now() - since < std::chrono::seconds{30})) {
                            std::this_thread::sleep_for(std::chrono::milliseconds{250});
                        }
                        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                        try { ExportPipelineRecipes(stop); }
                        catch (const std::exception& e) { LOG_WARNING(Render_Vulkan, "FEAT-GTS-471: recipe export stopped: {}", e.what()); }
                    }};
                }
            }
        }
    }
    // FEAT-SGT-117: a preparation run captures the recorded programs' code, into the folder
    // pre-translation reads. FEAT-SGT-322: once the store is open, which decides whether it runs.
    ShaderCapture::Start(g_programs_dir, g_manifest_dir, g_capture_dir,
                         Storage::DataBase::Instance().IsOpened() ? Storage::DataBase::Instance().StorePath()
                                                                  : std::filesystem::path{});
    if (CompileMode() == 1 && AsyncPipelines()) {
        static std::jthread slow_motion{SlowMotionThread}; // PERF-103
    }
#ifndef NDEBUG
    // PB-1 (SHADGT_REPLAY_TEST=<folder of <hash>.bin programs>): translates every stored shader
    // again from its program and its stored record, and counts how many match the stored SPIR-V.
    if (const char* codes = std::getenv("SHADGT_REPLAY_TEST"); codes && *codes) {
        static std::jthread replay_test{[this, dir = std::string{codes}] { ReplayTest(dir); }};
    }
    if (const char* dir = std::getenv("SHADGT_TEMPLATE_TEST"); dir && *dir) {
        static std::jthread template_test{[this, d = std::string{dir}] { TemplateTest(d); }};
    }
    if (const char* dir = std::getenv("SHADGT_DUMP_STORE"); dir && *dir) {
        static std::jthread dump_store{[this, d = std::string{dir}] { DumpStore(d); }};
    }
#endif
    // PERF-GT7-028: up to half the logical CPUs translate shaders; the
    // independent heavy-driver-compile admission limit remains in force.
    // FEAT-SGT-316: a preparation run (SHADGT_PREPARE_SHADERS=1) translates on every logical CPU.
    if (const u32 count = ShaderCapture::Enabled()
                              ? std::max(2u, std::thread::hardware_concurrency())
                              : std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);
        Common::PerfFeatureEnabled(102)) {
        translate_workers =
            std::make_unique<TranslateWorkers>(profile, instance.GetDevice(), count,
                                               instance.IsShaderObjectEnabled());
#ifndef NDEBUG
        translate_stats.since = std::chrono::steady_clock::now();
#endif
    }
    if (!ExitCacheRegistry().Register(this))
        LOG_WARNING(Render_Vulkan, "CACHE-EXIT: another pipeline cache owns exit-save registration");
}

PipelineCache::~PipelineCache() {
    ExitCacheRegistry().Unregister(this); // Wait for an in-flight close save before teardown.
    Shader::DirectLearning::Save(); // PERF-GTS-479
    if (compile_pack_thread.joinable()) { // PERF-GT7-108: before the device and caches go
        compile_pack_thread.request_stop();
        compile_pack_thread.join();
    }
    // PERF-GT7-111/117: they read the cache's tables, the store and the device.
    for (std::jthread* thread : {&race_preload_thread, &pretranslate_thread, &verify_thread}) { // PERF-GT7-810
        if (thread->joinable()) {
            thread->request_stop();
            thread->join();
        }
    }
    if (warm_compute_thread.joinable()) {
        warm_compute_thread.request_stop();
        warm_compute_thread.join();
    }
    store_readers.reset(); // Join reads before the shader store and pipeline cache teardown.
    {
        // PERF-GT7-118: the modules the readers made that no draw took.
        std::scoped_lock lk{prefetched_mutex};
        for (const auto& [key, module] : prefetched_modules) {
            ForgetModuleCode(instance.GetDevice(), module);
            instance.GetDevice().destroyShaderModule(module);
        }
        prefetched_modules.clear();
        prefetched_order.clear();
    }
    if (liverpool) {
        liverpool->on_command_buffer_start = nullptr;
    }
    // Join producers and compiler workers while their cache, shader modules and descriptor
    // heap are still alive. Do not serialize the driver cache concurrently with teardown.
    precompiled_saver.request_stop(); // FIX-SGT-440: before the cache it measures goes
    prewarm_reader.request_stop();
    if (precompiled_saver.joinable()) precompiled_saver.join();
    if (prewarm_reader.joinable()) prewarm_reader.join();
    ShaderCapture::SetTourBoost({}); // FEAT-SGT-316
    ShaderCapture::SetTourStoreCheck({}); // FEAT-SGT-324
    translate_workers.reset();
    build_workers.reset();
    // Shutdown only: deliver all GPU-complete handoffs and drain before device teardown.
    scheduler.Finish();
    scheduler.PopPendingOperations();
    FlushCompletedPipelineOwners(); // PERF-SGT-017
    PipelineRetirementWorker().Drain();
    SaveDriverCache(true);
    PipelineBinaryStore::Summary(); // FIX-SGT-192
    PipelineUses::Save();           // FIX-SGT-192
}

// PERF-167: the driver cache file's size limit, from the launcher's Graphics page
// (SHADGT_DRIVER_CACHE_MAX_MB): 0 turns the file off, -1 has no limit; unset keeps the bounded
// 4 GB limit (PERF-GTS-407; it was DriverCacheDiskBudget, 2 GB). A file over it is not loaded.
static u64 DriverCacheMaxBytes() {
    static const u64 limit = [] {
        const char* env = std::getenv("SHADGT_DRIVER_CACHE_MAX_MB");
        if (!env || !*env) {
            // TITLE-001: 4096 for GT Sport, 2048 for GT7 (FIX-GT7-049).
            return u64{VideoCore::CurrentTitleDefaults().driver_cache_max_mb} << 20;
        }
        const long long mb = std::strtoll(env, nullptr, 10);
        return mb < 0 ? ~u64{0} : u64(mb) << 20;
    }();
    return limit;
}

// FIX-SGT-010 (SHADGT_DRIVER_CACHE_ROTATE_MB): a driver cache file over this size is moved to
// .old at start and the driver begins an empty one (title_defaults.h has why). Unset: 1024 for
// GT7, 2048 for GT Sport; 0 turns it off. Separate from the limit above, which the launcher sets
// from the disk budget (up to 100 GB): that one only stops a larger file being loaded.
static u64 DriverCacheRotateBytes() {
    static const u64 limit = [] {
        const char* env = std::getenv("SHADGT_DRIVER_CACHE_ROTATE_MB");
        if (!env || !*env) {
            return u64{VideoCore::CurrentTitleDefaults().driver_cache_rotate_mb} << 20;
        }
        const long long mb = std::strtoll(env, nullptr, 10);
        return mb <= 0 ? u64{0} : u64(mb) << 20;
    }();
    return limit;
}

// FIX-SGT-010: moves an oversized driver cache to <file>.old (replacing an earlier .old) before it
// is opened. Returns true when the file was moved, so the session starts and saves a fresh cache.
static bool RotateOversizedDriverCache(const std::filesystem::path& path) {
    const u64 rotate = DriverCacheRotateBytes();
    if (rotate == 0) return false;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size <= rotate) return false;
    auto old = path;
    old += ".old";
    std::filesystem::remove(old, error);
    error.clear();
    std::filesystem::rename(path, old, error);
    if (error) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-010: driver cache {} is {} MB, over {} MB, but could "
                    "not be moved to .old ({}); loading it as before",
                    path.filename().string(), size >> 20, rotate >> 20, error.message());
        return false;
    }
    LOG_WARNING(Render_Vulkan, "FIX-SGT-010: driver cache {} was {} MB, over {} MB: moved to {} "
                "and starting an empty one (pipelines build again this session)",
                path.filename().string(), size >> 20, rotate >> 20, old.filename().string());
    return true;
}

// Bounded persistence is automatic; the environment variable is a diagnostic opt-out.
static bool DriverCacheFileEnabled() {
#ifndef NDEBUG
    const char* nan_trace = std::getenv("SHADGT_NAN_TRACE");
    if (nan_trace && std::strtoull(nan_trace, nullptr, 16) != 0) return false;
#endif
#ifdef RYTY_GPU
    const char* env = std::getenv("SHADGT_DRIVER_CACHE");
    if (VideoCore::CurrentTitleDefaults().driver_cache_follows_pipeline_cache &&
        !EmulatorSettings.IsPipelineCacheEnabled()) {
        // FIX-SGT-112: say why. Nothing was logged, so a GT7 player on the launcher's 16 GB
        // memory setting (which turns pipeline_cache_enabled off) saw every pipeline compile
        // again at each start with no hint (RyGT issue 58). Called once, at startup.
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-112: driver pipeline cache file off: pipeline_cache_enabled is "
                    "false (the launcher's 16 GB System memory setting); pipelines compile again "
                    "at every start. The 32 GB+ setting keeps the file");
        return false; // TITLE-001: GT7, as shadgt7
    }
    return (!env || env[0] != '0') && DriverCacheMaxBytes() != 0; // PERF-167: 0 turns it off
#else
    return EmulatorSettings.IsPipelineCacheEnabled();
#endif
}

// Verify the closed temporary file before replacing the previous cache.
static bool VerifyDriverCacheFile(const std::filesystem::path& path,
                                  std::span<const u8> expected) {
    try {
        Common::RecoverableScope recoverable;
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
    if (!file.IsOpen() || file.GetSize() != expected.size()) return false;
    std::array<u8, 64 * 1024> buffer{};
    for (size_t offset = 0; offset < expected.size();) {
        const size_t count = std::min(buffer.size(), expected.size() - offset);
        if (file.ReadSpan<u8>(std::span<u8>{buffer.data(), count}) != count ||
            !std::equal(buffer.begin(), buffer.begin() + count, expected.begin() + offset))
            return false;
        offset += count;
    }
    return true;

    } catch (...) {
        return false;
    }
}

static bool WriteVerifiedDriverCacheFile(const std::filesystem::path& path,
                                       std::span<const u8> data) {
    try {
        Common::RecoverableScope recoverable;
    {
        const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
        if (!file.IsOpen() || file.WriteSpan<u8>(data) != data.size() || !file.Commit())
            return false;
    }
    return VerifyDriverCacheFile(path, data);

    } catch (...) {
        return false;
    }
}


// A rejected file is retained before a healthy replacement may be saved.
// No overwrite: existing distinct evidence remains intact. Four slots bound duplicates.
static bool QuarantineRejectedDriverCache(const std::filesystem::path& source,
                                          std::span<const u8> data) {
    try {
        Common::RecoverableScope recoverable;
    const u64 hash = XXH3_64bits(data.data(), data.size());
    for (u32 slot = 0; slot < 4; ++slot) {
        auto dest = source;
        dest += fmt::format(".rejected-{:016x}-{}", hash, slot);
        std::error_code ec;
        const bool exists = std::filesystem::exists(dest, ec);
        if (ec) return false;
        if (exists) {
            if (!VerifyDriverCacheFile(dest, data)) continue;
        } else {
            if (!std::filesystem::copy_file(source, dest, std::filesystem::copy_options::none, ec))
                continue;
        }
        {
            const Common::FS::IOFile durable{dest, Common::FS::FileAccessMode::ReadWrite};
            if (!durable.IsOpen() || !durable.Commit()) return false;
        }
        if (!VerifyDriverCacheFile(dest, data)) return false;
        LOG_WARNING(Render_Vulkan, "Rejected driver cache preserved at {}", dest.string());
        return true;
    }
    return false;

    } catch (...) {
        return false;
    }
}

// FIX-SGT-192 (SHADGT_PIPELINE_CACHE_FILES_MB): on AMD, a file per pipeline once the single
// driver cache file (or the .old FIX-SGT-010 moved aside) is over this size; unset 512, 0 never.
// Under both titles' rotate sizes (1024 MB GT7, 2048 MB GT Sport), so the files come first.
static u64 CacheFilesFromBytes() {
    static const u64 limit = [] {
        const char* env = std::getenv("SHADGT_PIPELINE_CACHE_FILES_MB");
        if (!env || !*env) return u64{512} << 20;
        const long long mb = std::strtoll(env, nullptr, 10);
        return mb <= 0 ? ~u64{0} : u64(mb) << 20;
    }();
    return limit;
}

// Once chosen it stays: a <serial>-pipelines-<vendor>-<device>-* folder (this or an earlier
// driver's, for this GPU only: a laptop's other GPU has its own) keeps the files on, so deleting
// the old big file or a driver update does not compile everything twice.
void PipelineCache::ChooseCacheFilesBySize(const std::filesystem::path& full) {
    std::error_code error;
    u64 size = 0;
    auto old = full;
    old += ".old";
    for (const auto& path : {full, old}) {
        const auto bytes = std::filesystem::file_size(path, error);
        if (!error) size = std::max<u64>(size, bytes);
        error.clear();
    }
    const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
    const auto props = instance.GetPhysicalDevice().getProperties();
    const std::string prefix = fmt::format("{}-pipelines-{:04x}-{:04x}-", serial, props.vendorID,
                                           props.deviceID);
    bool chosen_before = false;
    for (std::filesystem::directory_iterator it{full.parent_path(), error}, end;
         !error && it != end; it.increment(error)) {
        if (it->is_directory(error) && it->path().filename().string().starts_with(prefix)) {
            chosen_before = true;
            break;
        }
    }
    const bool on = chosen_before || size > CacheFilesFromBytes();
    instance.ChoosePipelineCacheFilesBySize(on);
    LOG_WARNING(Render_Vulkan,
                "FIX-SGT-192: AMD driver cache file {} MB ({} MB limit, "
                "SHADGT_PIPELINE_CACHE_FILES_MB): {}",
                size >> 20, CacheFilesFromBytes() == ~u64{0} ? 0 : CacheFilesFromBytes() >> 20,
                on ? (chosen_before && size <= CacheFilesFromBytes()
                          ? "a file per pipeline, as in earlier runs"
                          : "a file per pipeline from now on (this run builds them once)")
                   : "kept as one file");
}

void PipelineCache::CreateDriverCache() {
    std::vector<u8> data;
    try {
    Common::RecoverableScope recoverable;
    if (DriverCacheFileEnabled()) {
        const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
        const auto identity = instance.GetPhysicalDevice().getProperties();
        std::string uuid;
        for (auto byte : identity.pipelineCacheUUID) uuid += fmt::format("{:02x}", byte);
        driver_cache_path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
            fmt::format("{}-{:04x}-{:04x}-{:08x}-{}.vkpipelinecache", serial,
                        identity.vendorID, identity.deviceID, identity.driverVersion, uuid);
        {
            // FIX-SGT-442: this driver's caches are the newest; other drivers' beyond the kept
            // ones go (a driver update left a whole cache behind each time).
            const auto driver = fmt::format("{:04x}-{:04x}-{:08x}-{}", identity.vendorID,
                                            identity.deviceID, identity.driverVersion, uuid);
            const auto cache_dir = driver_cache_path.parent_path();
            Storage::Prune::Touch(cache_dir / fmt::format("{}-pipelines-{}", serial, driver));
            Storage::Prune::Touch(driver_cache_path);
            Storage::DataBase::Instance().RemoveLater(Storage::Prune::ExtraDriverCaches(
                cache_dir, serial, driver, Storage::Prune::KeepCount()));
        }
        // FIX-SGT-192: with every pipeline kept in a file of its own (binaries or a driver
        // cache each), the shared driver cache holds only fast links and pipelines without a
        // key. It gets a file of its own, so the full one of earlier builds is not loaded whole
        // into memory; that one is left as it is (SHADGT_PIPELINE_BINARIES=0 and
        // SHADGT_PIPELINE_CACHE_FILES=0 use it again).
        if (instance.IsPipelineCacheFilesBySize()) ChooseCacheFilesBySize(driver_cache_path);
        if (PipelineBinaryStore::StoresEverything(instance)) {
            std::error_code full_error;
            if (std::filesystem::exists(driver_cache_path, full_error)) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-SGT-192: pipelines are kept a file each; {} ({} MB) is not loaded "
                            "and may be deleted",
                            driver_cache_path.filename().string(),
                            std::filesystem::file_size(driver_cache_path, full_error) >> 20);
            }
            driver_cache_path.replace_extension(".binstore.vkpipelinecache");
        }
        RotateOversizedDriverCache(driver_cache_path); // FIX-SGT-010
        std::error_code exists_error;
        const bool existing_cache = std::filesystem::exists(driver_cache_path, exists_error);
        if (exists_error) rejected_driver_cache.store(true);
        const Common::FS::IOFile file{driver_cache_path, Common::FS::FileAccessMode::Read};
        if (existing_cache && (!file.IsOpen() || file.GetSize() > DriverCacheMaxBytes()))
            rejected_driver_cache.store(true);
        if (file.IsOpen() && file.GetSize() <= DriverCacheMaxBytes()) {
            try {
                data.resize(file.GetSize());
                if (file.Read(data) != data.size()) {
                    rejected_driver_cache.store(true);
                    data.clear();
                }
            } catch (const std::bad_alloc&) {
                rejected_driver_cache.store(true);
                data.clear();
                LOG_WARNING(Render_Vulkan, "CACHE-LOAD-DEFER: allocation failed; starting with an empty cache");
            }
        }
        // Header (Vulkan spec, VkPipelineCacheHeaderVersionOne): size, version, vendor,
        // device, UUID. Data from another GPU or driver starts an empty cache.
        const auto props = instance.GetPhysicalDevice().getProperties();
        struct Header {
            u32 size;
            u32 version;
            u32 vendor_id;
            u32 device_id;
            std::array<u8, VK_UUID_SIZE> uuid;
        } header{};
        if (data.size() < sizeof(Header)) {
            if (existing_cache) rejected_driver_cache.store(true);
            data.clear();
        } else {
            std::memcpy(&header, data.data(), sizeof(Header));
            if (header.size < sizeof(Header) || header.size > data.size() ||
                header.version != static_cast<u32>(vk::PipelineCacheHeaderVersion::eOne) ||
                header.vendor_id != props.vendorID || header.device_id != props.deviceID ||
                std::memcmp(header.uuid.data(), props.pipelineCacheUUID.data(), VK_UUID_SIZE)) {
                LOG_INFO(Render_Vulkan, "Driver pipeline cache is from another GPU or driver");
                rejected_driver_cache.store(true);
                data.clear();
            }
        }
    }
    } catch (...) {
        rejected_driver_cache.store(true);
        data.clear();
        LOG_WARNING(Render_Vulkan, "CACHE-LOAD-DEFER: cache read failed; keeping original");
    }
    auto [cache_result, cache] =
        instance.GetDevice().createPipelineCacheUnique(vk::PipelineCacheCreateInfo{
            .initialDataSize = data.size(),
            .pInitialData = data.data(),
        });
    if (cache_result != vk::Result::eSuccess && !data.empty()) {
        LOG_WARNING(Render_Vulkan, "Driver pipeline cache rejected ({}), starting empty",
                    vk::to_string(cache_result));
        bool preserved = false;
        try {
            preserved = QuarantineRejectedDriverCache(driver_cache_path, data);
        } catch (...) {
            // Preservation is optional; retain the existing file on any failure.
        }
        if (!preserved) {
            rejected_driver_cache.store(true);
            LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: could not preserve rejected cache; keeping original");
        }
        data.clear(); // The accepted fallback is empty; report the actual loaded size.
        auto [empty_result, empty_cache] = instance.GetDevice().createPipelineCacheUnique({});
        cache_result = empty_result;
        cache = std::move(empty_cache);
    }
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);
    pipelines_at_driver_save = num_new_pipelines;
    driver_cache_saved_at = std::chrono::steady_clock::now();
    LOG_INFO(Render_Vulkan, "Driver pipeline cache: loaded {} bytes, hash {:016x}, file {}",
             data.size(), data.empty() ? 0ull : XXH3_64bits(data.data(), data.size()),
             driver_cache_path.string());
}

// A disk-cache snapshot is optional. Query its size before allocating, and never let an
// allocation failure in this optimization terminate the game. Unlike the enhanced Vulkan-Hpp
// overload, this makes a single bounded read rather than reallocating while the cache grows.
static std::vector<u8> ReadDriverCacheSnapshot(vk::Device device, vk::PipelineCache cache) {
    try {
        u64 available = std::numeric_limits<u64>::max();
#ifdef _WIN32
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory)) return {};
        available = memory.ullAvailPageFile;
#endif
        auto data = ReadBoundedDriverCache([&](size_t* size, void* bytes) {
            return static_cast<int>(device.getPipelineCacheData(cache, size, bytes));
        }, available, DriverCacheMaxBytes()); // PERF-167
        if (data.empty()) {
            LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: no usable bounded driver snapshot; keeping previous cache");
        }
        return data;
    } catch (const std::bad_alloc&) {
        LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: bounded snapshot allocation failed; keeping previous cache");
        return {};
    }
}

#ifdef _WIN32
// FIX-SGT-192 (SHADGT_DRIVER_CACHE_SAVE_MAPPED, on unless 0): the driver writes its cache data
// straight into a mapped view of the temporary file. A buffer of the file's size (935 MB on an
// RX 9050 with 16 GB of RAM, RyGT #104) is then never allocated: the view's pages are backed by
// the file, not by the page file, so they add no commit charge and Windows may write them out
// instead of paging. The file's space is reserved first, so a full disk fails here and not as
// a fault inside the driver. Checked by reading the file back against the view's hash. Returns
// the bytes written, 0 when it did not work (the buffered save is used then).
static size_t SaveDriverCacheMapped(vk::Device device, vk::PipelineCache cache,
                                    const std::filesystem::path& temp, u64* hash) {
    size_t reported = 0;
    if (device.getPipelineCacheData(cache, &reported, nullptr) != vk::Result::eSuccess ||
        reported < 32) {
        return 0;
    }
    reported = static_cast<size_t>(std::min<u64>(reported, DriverCacheMaxBytes()));
    size_t written = 0;
    {
        const HANDLE file = CreateFileW(temp.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return 0;
        SCOPE_EXIT {
            CloseHandle(file);
        };
        FILE_ALLOCATION_INFO allocation{};
        allocation.AllocationSize.QuadPart = static_cast<LONGLONG>(reported);
        if (!SetFileInformationByHandle(file, FileAllocationInfo, &allocation,
                                        sizeof(allocation))) {
            return 0;
        }
        LARGE_INTEGER size{};
        size.QuadPart = static_cast<LONGLONG>(reported);
        const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE,
                                                  static_cast<DWORD>(size.HighPart),
                                                  size.LowPart, nullptr);
        if (!mapping) return 0;
        void* view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, reported);
        CloseHandle(mapping);
        if (!view) return 0;
        written = reported;
        const vk::Result result = device.getPipelineCacheData(cache, &written, view);
        bool ok = (result == vk::Result::eSuccess || result == vk::Result::eIncomplete) &&
                  written >= 32 && written <= reported;
        if (ok) *hash = XXH3_64bits(view, written);
        ok = ok && FlushViewOfFile(view, 0);
        UnmapViewOfFile(view);
        if (!ok) return 0;
        LARGE_INTEGER end{};
        end.QuadPart = static_cast<LONGLONG>(written);
        if (!SetFilePointerEx(file, end, nullptr, FILE_BEGIN) || !SetEndOfFile(file) ||
            !FlushFileBuffers(file)) {
            return 0;
        }
    }
    // Read back in pieces: the check needs no second copy either.
    std::ifstream check{temp, std::ios::binary};
    XXH3_state_t* state = XXH3_createState();
    if (!check || !state) {
        if (state) XXH3_freeState(state);
        return 0;
    }
    XXH3_64bits_reset(state);
    std::vector<char> piece(1u << 20);
    size_t read = 0;
    while (check.read(piece.data(), piece.size()) || check.gcount() > 0) {
        XXH3_64bits_update(state, piece.data(), static_cast<size_t>(check.gcount()));
        read += static_cast<size_t>(check.gcount());
    }
    const u64 file_hash = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return read == written && file_hash == *hash ? written : 0;
}

static bool SaveMappedOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DRIVER_CACHE_SAVE_MAPPED");
        return !(env && env[0] == '0');
    }();
    return on;
}
#endif

void PipelineCache::SaveDriverCache(bool wait) {
    // FIX-GT7-050: wait even when a rejected cache or empty path prevents a new save.
    if (wait && driver_cache_writer.joinable()) driver_cache_writer.join();
    if (rejected_driver_cache.load() || driver_cache_path.empty() || !pipeline_cache) {
        return;
    }
    // PERF-036: GT Sport's driver cache grows to several GB (3.4 GB on October 9). Reading it out
    // with vkGetPipelineCacheData took about 1.1 s on the GPU thread every 30 s, a frozen frame
    // each time. The read and the write now run on their own thread; a save still running is
    // not waited for, the next one comes later. Pipeline caches are internally synchronized, so
    // builds go on meanwhile. -DisablePerf 51 reads it here as before.
    static const bool off_thread = Common::PerfFeatureEnabled(51);
    if (!wait && driver_cache_writing.load()) {
        return;
    }
    if (driver_cache_writer.joinable()) {
        driver_cache_writer.join();
    }
    pipelines_at_driver_save = num_new_pipelines;
    driver_cache_saved_at = std::chrono::steady_clock::now();
    const auto write = [path = driver_cache_path](std::vector<u8> data) {
        // Write beside the file and rename, so an interrupted write never leaves a broken cache.
        auto temp = path;
        temp += ".tmp";
        if (!WriteVerifiedDriverCacheFile(temp, data)) {
            LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: cache write, durable flush or verification failed; keeping previous cache");
            return false;
        }
#ifdef _WIN32
        const bool replaced = MoveFileExW(temp.c_str(), path.c_str(),
                                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        std::error_code ec;
        std::filesystem::rename(temp, path, ec);
        const bool replaced = !ec;
#endif
        if (!replaced) LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: cache replacement failed; keeping previous cache");
        if (replaced) LOG_INFO(Render_Vulkan,
            "CACHE-SAVED: {} bytes, hash {:016x}, file {}", data.size(),
            XXH3_64bits(data.data(), data.size()), path.string());
        return replaced;
    };
    const vk::Device device = instance.GetDevice();
    const vk::PipelineCache cache = *pipeline_cache;
    if (off_thread) {
        driver_cache_writing = true;
        driver_cache_writer = std::jthread([this, device, cache, write] {
            SCOPE_EXIT {
                driver_cache_writing = false;
            };
            try {
                Common::RecoverableScope recoverable;
                Common::SetCurrentThreadName("shadGT:DriverCacheSave");
                const auto start = std::chrono::steady_clock::now();
#ifdef _WIN32
                if (SaveMappedOn()) {
                    auto temp = driver_cache_path;
                    temp += ".tmp";
                    u64 hash = 0;
                    const size_t size = SaveDriverCacheMapped(device, cache, temp, &hash);
                    if (size != 0) {
                        if (MoveFileExW(temp.c_str(), driver_cache_path.c_str(),
                                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
                            LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: cache replacement "
                                                       "failed; keeping previous cache");
                            return;
                        }
                        LOG_INFO(Render_Vulkan, "CACHE-SAVED: {} bytes, hash {:016x}, file {}",
                                 size, hash, driver_cache_path.string());
                        LOG_WARNING(Render_Vulkan,
                                    "PERF-036: driver pipeline cache saved off the GPU thread: "
                                    "{} MB, written through a file mapping in {:.0f} ms "
                                    "(FIX-SGT-192, no buffer of its size)",
                                    size >> 20,
                                    std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - start)
                                        .count());
                        return;
                    }
                    std::error_code remove_error;
                    std::filesystem::remove(temp, remove_error);
                    LOG_WARNING(Render_Vulkan, "FIX-SGT-192: mapped driver cache save failed; "
                                               "saving through a buffer");
                }
#endif
                auto data = ReadDriverCacheSnapshot(device, cache);
                const auto read_end = std::chrono::steady_clock::now();
                if (!data.empty()) {
                    const size_t size = data.size();
                    if (!write(std::move(data))) return;
                    LOG_WARNING(Render_Vulkan,
                                "PERF-036: driver pipeline cache saved off the GPU thread: {} MB, "
                                "read {:.0f} ms, written {:.0f} ms",
                                size >> 20,
                                std::chrono::duration<double, std::milli>(read_end - start).count(),
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - read_end)
                                    .count());
                }
            } catch (const std::exception& error) {
                LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: cache save failed: {}", error.what());
            }
        });
    } else {
        auto data = ReadDriverCacheSnapshot(device, cache);
        if (data.empty()) {
            return;
        }
        driver_cache_writing = true;
        driver_cache_writer = std::jthread([this, write, data = std::move(data)]() mutable {
            SCOPE_EXIT {
                driver_cache_writing = false;
            };
            try {
                Common::RecoverableScope recoverable;
                write(std::move(data));
            } catch (const std::exception& error) {
                LOG_WARNING(Render_Vulkan, "CACHE-SAVE-DEFER: cache save failed: {}", error.what());
            }
        });
    }
    if (wait) {
        driver_cache_writer.join();
    }
}

void PipelineCache::MaybeSaveDriverCache() {
    using namespace std::chrono_literals;
    // PERF-GT7-108: once the compile pack's start-up compile asked for a save, at the next look
    // (its library recipes are in the driver's cache; the writer thread is this thread's).
    if (driver_cache_save_requested.exchange(false, std::memory_order_acq_rel)) {
        SaveDriverCache(false);
        return;
    }
#ifdef RYTY_GPU
    // CACHE-KEEP-001 (was FIX-165: never during play). GT Sport saved the driver cache only when
    // its window was closed, so a crash or a forced close lost every pipeline compiled in the
    // session and the next run compiled them all again. The read and the write now run on their
    // own thread (PERF-036), so save rarely: 256 new pipelines and 5 minutes since the last save.
    if (num_new_pipelines - pipelines_at_driver_save >= 256 &&
        std::chrono::steady_clock::now() - driver_cache_saved_at >= 5min) {
        SaveDriverCache(false);
    }
    return;
#endif
    // New pipelines are compiled during play; save them in batches without blocking the frame.
    if (num_new_pipelines - pipelines_at_driver_save >= 64 &&
        std::chrono::steady_clock::now() - driver_cache_saved_at >= 30s) {
        SaveDriverCache(false);
    }
}

} // namespace Vulkan
