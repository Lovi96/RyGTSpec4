// REFACTOR-SGT-308: PipelineCache's stored modules, shader dumps and tessellation checks, moved from vk_pipeline_cache.cpp.
#include "video_core/renderer_vulkan/vk_pipeline_cache_internal.h"

namespace Vulkan {


vk::ShaderModule PipelineCache::LoadStoredModule(u64 pgm_hash, size_t perm_idx) {
    return LoadStoredModule(pgm_hash, perm_idx, Storage::DataBase::Instance());
}

vk::ShaderModule PipelineCache::LoadStoredModule(u64 pgm_hash, size_t perm_idx,
                                                 Storage::DataBase& store) {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    static u64 loaded = 0;
    static u64 prefetched = 0;
#endif
    if (&store == &Storage::DataBase::Instance()) {
        // PERF-GT7-118: made by a store reader already.
        std::scoped_lock lk{prefetched_mutex};
        if (const auto it = prefetched_modules.find(HashCombine(pgm_hash, u64{perm_idx}));
            it != prefetched_modules.end()) {
            const auto module = it->second;
            prefetched_modules.erase(it);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            if (++prefetched % 500 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "PERF-GT7-118: {} stored modules made by the store readers ({} on "
                            "this thread; {} waiting, {} destroyed untaken)",
                            prefetched, loaded, prefetched_modules.size(), prefetched_evicted);
            }
#endif
            return module;
        }
    }
    std::vector<u32> spv;
    store.Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx), spv);
    if (!IsCompleteSpirv(spv)) {
        static u32 reports = 0;
        if (reports++ < 20) {
            LOG_WARNING(Render_Vulkan,
                        "PERF-032: stored shader {:#x} permutation {} is incomplete; translating "
                        "it again",
                        pgm_hash, perm_idx);
        }
        return {};
    }
    // FIX-GT7-011: FIX-226 changed how float atomic min/max are made without
    // VK_EXT_shader_atomic_float2, and the stored translations kept their version: one made the
    // other way than SHADGT_FLOAT_ATOMIC_EXACT asks is translated again (GT7's occlusion depth
    // pyramid came out wrong from the old way).
    if (const auto emulation = FindFloatAtomicEmulation(spv);
        emulation != FloatAtomicEmulation::None &&
        emulation != (Shader::Backend::SPIRV::FloatAtomicExact()
                          ? FloatAtomicEmulation::OneAtomic
                          : FloatAtomicEmulation::BothAtomics)) {
        static u32 reports = 0;
        if (reports++ < 20) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-011: stored shader {:#x} permutation {} makes its float atomic "
                        "min/max the other way; translating it again",
                        pgm_hash, perm_idx);
        }
        return {};
    }
    if (HasNullConstant(spv)) {
        static u32 reports = 0;
        if (reports++ < 20) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-193: stored shader {:#x} permutation {} has a constant without a "
                        "result id (64-bit float immediates without 64-bit floats); translating "
                        "it again",
                        pgm_hash, perm_idx);
        }
        return {};
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
    if (++loaded % 500 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "PERF-032: {} shader S().modules loaded from the store instead of translated",
                    loaded);
    }
#endif
    return CompileSPV(spv, instance.GetDevice(), instance.IsShaderObjectEnabled());
}

vk::ShaderModule PipelineCache::TakePrefetchedModule(u64 pgm_hash, size_t perm_idx) {
    std::scoped_lock lk{prefetched_mutex};
    const auto it = prefetched_modules.find(HashCombine(pgm_hash, u64{perm_idx}));
    if (it == prefetched_modules.end()) {
        return {};
    }
    const auto module = it->second;
    prefetched_modules.erase(it);
    return module;
}

// PERF-GT7-118: the module of a stored permutation, made on a store reader from the SPIR-V it
// just read instead of on the command thread when a draw matches it: GT7's first race frame
// matched ~700 stored programs and opened, read and turned each one into a module there, one
// after another (~0.3 ms each). Same checks as LoadStoredModule. SHADGT_PREFETCH_MODULES=0: as
// before.
void PipelineCache::PrefetchStoredModule(u64 pgm_hash, size_t perm_idx,
                                         const std::vector<u32>& words) {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_PREFETCH_MODULES");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !IsCompleteSpirv(words)) {
        return;
    }
    if (const auto emulation = FindFloatAtomicEmulation(words);
        emulation != FloatAtomicEmulation::None &&
        emulation != (Shader::Backend::SPIRV::FloatAtomicExact()
                          ? FloatAtomicEmulation::OneAtomic
                          : FloatAtomicEmulation::BothAtomics)) {
        return; // FIX-GT7-011: translated again on the command thread
    }
    if (HasNullConstant(words)) {
        return; // FIX-SGT-193: translated again on the command thread
    }
    const u64 key = HashCombine(pgm_hash, u64{perm_idx});
    {
        std::scoped_lock lk{prefetched_mutex};
        if (prefetched_modules.contains(key)) {
            return;
        }
    }
    const vk::Device device = instance.GetDevice();
    const auto module = CompileSPV(words, device, instance.IsShaderObjectEnabled());
    if (!module) {
        return;
    }
    std::scoped_lock lk{prefetched_mutex};
    if (!prefetched_modules.emplace(key, module).second) {
        ForgetModuleCode(device, module);
        device.destroyShaderModule(module);
        return;
    }
    prefetched_order.push_back(key);
    // Bounded: the oldest modules no draw took yet go (a key taken already is just skipped).
    while (prefetched_modules.size() > MaxPrefetchedModules && !prefetched_order.empty()) {
        const u64 oldest = prefetched_order.front();
        prefetched_order.pop_front();
        if (const auto it = prefetched_modules.find(oldest); it != prefetched_modules.end()) {
            ForgetModuleCode(device, it->second);
            device.destroyShaderModule(it->second);
            prefetched_modules.erase(it);
            ++prefetched_evicted;
        }
    }
    // The order queue keeps keys already taken; it is bounded by the readers' own work.
    if (prefetched_order.size() > 4 * MaxPrefetchedModules) {
        std::erase_if(prefetched_order,
                      [this](u64 queued) { return !prefetched_modules.contains(queued); });
    }
}

void PipelineCache::DumpFailedShader(std::span<const u32> code, u64 hash, Shader::HwStage stage) {
    // FIX-034: the guest code of a shader that could not be translated, raw and as a listing,
    // in the log folder (once per program), so it can be studied and tested offline.
    if (!failed_shaders.insert(hash).second) {
        return;
    }
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "failed_shaders";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto name = fmt::format("{}_{:#x}", stage, hash);
    Common::FS::IOFile{dir / (name + ".bin"), Common::FS::FileAccessMode::Create}.WriteSpan(code);
    std::ofstream{dir / (name + ".txt")} << Shader::ListGcnCode(code);
}

void PipelineCache::LoadElseScopeFixed() {
    const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
    const auto& store = Storage::DataBase::Instance();
    else_scope_fixed_path = VideoCore::ShaderStoreMarksPath(
        Common::FS::GetUserPath(Common::FS::PathType::CacheDir), serial, store.StorePath(),
        store.UsesCompatibleSibling());
    // PERF-SGT-443: kept in the store's pack; the file of earlier builds (beside the store for the
    // first store, in it for a sibling) is read until the marks are saved there.
    std::string text = store.IsOpened() ? store.ReadStoreText("else-scope-fix", false) : std::string{};
    if (text.empty()) {
        std::ifstream file{else_scope_fixed_path, std::ios::binary};
        text.assign(std::istreambuf_iterator<char>{file}, {});
    }
    std::istringstream file{text};
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream fields{line};
        u64 hash{};
        size_t boundary{};
        u32 fixes = 1; // Lines written before FIX-020 have no mask.
        if (fields >> std::hex >> hash >> std::dec >> boundary) {
            fields >> fixes;
            else_scope_fixed[hash] = {boundary, fixes};
        }
    }
    if (!else_scope_fixed.empty()) {
        LOG_INFO(Render_Vulkan, "FIX-018: {} programs already translated with the else-scope fix",
                 else_scope_fixed.size());
    }
}

void PipelineCache::SaveElseScopeFixed() const {
    if (else_scope_fixed_path.empty()) {
        return;
    }
    std::ostringstream file;
    for (const auto& [hash, program] : else_scope_fixed) {
        file << std::hex << hash << ' ' << std::dec << program.boundary << ' ' << program.fixes
             << '\n';
    }
    const std::string text = file.str();
    auto& store = Storage::DataBase::Instance();
    // PERF-SGT-443: into the store's pack; the file of earlier builds goes (a first store's
    // in-store file was never read: it went too).
    if (store.IsOpened() && store.StoreFilesPacked()) {
        if (store.WriteStoreFile("else-scope-fix",
                                 std::span{reinterpret_cast<const u8*>(text.data()), text.size()})) {
            std::error_code ec;
            std::filesystem::remove(else_scope_fixed_path, ec);
        }
        return;
    }
    std::ofstream{else_scope_fixed_path, std::ios::trunc} << text;
}

bool PipelineCache::HullWaitBudgeted(SwStage sw_stage, const Shader::ShaderParams& params) {
    // Under SHD-005's conditions (but for its memory-write check, which every hull shader fails):
    // a draw skipped for its translation only makes sense where a draw without its pipeline is
    // skipped too (AsyncPipelines), never for a forced or one-off wait.
    static const bool shd005 = Common::PerfFeatureEnabled(171);
    return sw_stage == SwStage::TessellationControl && HsWaitBudget().count() > 0 && shd005 &&
           !force_wait && !wait_for_shaders && regs_override == nullptr && AsyncTranslation() &&
           AsyncPipelines() && !MenusWait() && !PreservesDepthOutput() &&
           !IsGt7OneShotShader(params.hash) && !LearnedOneOffWait(Regs());
}

bool PipelineCache::SkipTranslationWait(SwStage sw_stage, const Shader::ShaderParams& params) {
    if (HullWaitBudgeted(sw_stage, params)) {
        auto& window = HsWindow();
        if (window.used >= HsWaitBudget()) {
            ++window.skipped;
            return true; // PERF-GT7-115
        }
    }
    // SHD-005: as a race's draws are skipped while their new pipeline builds (PERF-076), a draw
    // whose new shader still translates on a worker is skipped too, instead of the command thread
    // waiting for it (GT Sport's first race on a track stopped for 100-300 ms whenever a few
    // dozen new shaders came at once). Not compute, and not a shader that writes memory (later
    // work reads what it writes). -DisablePerf 171 waits as before.
    static const bool enabled = Common::PerfFeatureEnabled(171);
    if (!enabled || PreservesDepthOutput() || IsGt7OneShotShader(params.hash) ||
        regs_override != nullptr || sw_stage == SwStage::Compute ||
        force_wait || wait_for_shaders || LearnedOneOffWait(Regs()) ||
        !AsyncTranslation() || !AsyncPipelines() || MenusWait()) {
        return false;
    }
    auto [it, inserted] = code_writes_memory.try_emplace(params.hash, false);
    if (inserted) {
        it.value() = Shader::HasMemoryWrites(params.code);
    }
    return !it->second;
}

bool PipelineCache::AsyncTranslation() const {
    // FIX-078: -DisablePerf 102 translates on the command thread as before. Dumped, collected or
    // patched shaders need their permutation index while they are translated.
    static const bool enabled = Common::PerfFeatureEnabled(102) &&
 #ifndef NDEBUG
                                !EmulatorSettings.IsDumpShaders() &&
 #endif
                                !EmulatorSettings.IsShaderCollect() &&
                                !EmulatorSettings.IsPatchShaders();
    return enabled && translate_workers != nullptr;
}

} // namespace Vulkan
