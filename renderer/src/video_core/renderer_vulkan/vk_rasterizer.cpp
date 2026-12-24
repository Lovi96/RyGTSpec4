#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()}
#ifdef RYTY_GPU
      , temporalDlss{instance, scheduler, runtime}
#endif
{
    // R5: buffer stage workers use their own rings.
    AmdGpu::DrawPipe::worker_init = [](u32 index) { VideoCore::BufferCache::SetStageWorker(index); };
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);
    scheduler.StartPerfMonitor();
    // FIX-SGT-115: SRT walks keep a guarded descriptor when its branch's word may be replaced at
    // the binding (RefreshGpuWrittenConstants).
    Shader::g_flat_sources_probe.store(&flat_sources_probe, std::memory_order_release);

    // FIX-188: on Intel Arc (#65) the native work is spliced and barriers flushed when the
    // session ends, before the submit callback (the scheduler ends it first there).
    const auto end_session = [this] {
#ifdef RYTY_GPU
        if (native) {
            native->SubmitAsync(); // FEAT-GT7-300: before the graphics work that comes after it
            native->Splice(); // NAT-100: native work recorded so far runs in this submission
        }
#endif
        runtime.FlushBarriers();
    };
    if (instance.IsIntel()) {
        scheduler.SetSessionCallback(end_session);
    }
    scheduler.SetSubmitCallback([this, end_session](Vulkan::SubmitInfo& info) {
        if (!instance.IsIntel()) {
            end_session();
        }
        buffer_cache.SubmitPendingArenaBinds(info);
#ifdef RYTY_GPU
        if (native) {
            native->WaitForAsync(info);
        }
#endif
    });

    // PERF-084: Vulkan calls on a command thread. -DisablePerf 97 makes them here as before.
    if (Common::PerfFeatureEnabled(97)) {
        scheduler.EnableCommandThread();
    }
#ifdef RYTY_GPU
    if (NativeModeRequested()) {
        native = std::make_unique<NativeRenderer>(*this); // NAT-100
    }
#endif
}

Rasterizer::~Rasterizer() {
    const Shader::FlatSourcesProbe* ours = &flat_sources_probe;
    Shader::g_flat_sources_probe.compare_exchange_strong(ours, nullptr);
}



} // namespace Vulkan
