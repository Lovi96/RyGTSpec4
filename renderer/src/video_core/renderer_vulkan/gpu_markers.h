// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"

namespace Shader {
struct Info;
}

namespace Vulkan {
class Instance;
}

// DIAG-SGT-473: SHADGT_GPU_MARKERS=1 has the GPU write a marker before and after each draw and
// compute dispatch the native renderer records (VK_AMD_buffer_marker, which AMD's and NVIDIA's
// drivers both have). When the GPU stops finishing its work (RyGT #289: a shader that runs for
// seconds or never ends), the report names the draws and dispatches the GPU started and did not
// finish, with their programs and pipeline key, at the present watchdog's first warning and again
// when the device is lost. DIAG-243's draw list (SHADGT_DEVICE_FAULT=1) only names what was
// recorded last, which need not be what the GPU was running, and has no dispatches.
//
// With the switch on, draws take the serial recording path (as with SHADGT_GPU_CHECKPOINTS): the
// race's parallel and batched paths are off, so every draw passes the markers. The GPU's timing
// changes, which may make a hang rarer. Not bracketed: GPU fills and copies that stand in for a
// dispatch, and the copies of a draw into GT7's HUD lists (the main list's markers enclose them).
//
// It is in every build, like DIAG-243, because the players who hit these hangs run Release: off,
// it costs one test of a flag set at start per draw and per dispatch, and (DIAG-SGT-474) per
// vertex binding, index lookup and shader buffer bind.
namespace Vulkan::GpuMarkers {

/// Set once before any recording: the switch is on and the marker buffer is ready.
extern bool g_on;

inline bool On() noexcept {
    return g_on;
}

/// PERF-GT7-332: this thread records for the card's compute queue.
inline thread_local bool t_async = false;
/// Says what the compute queue and the graphics wait for, with the report.
inline std::atomic<void (*)()> g_tell_async{nullptr};
/// The number of the last work recorded.
u32 Newest();
s64 NowMs();
/// The last objects the driver bound to or took off GPU addresses.
void TellBindings();

/// Before the device is made: whether SHADGT_GPU_MARKERS=1 asks for the markers.
bool Requested();

/// After the device is made, with VK_AMD_buffer_marker enabled (`coherent`: the AMD
/// device-coherent memory feature too, so the GPU's writes do not wait in its caches).
void Setup(const Instance& instance, bool coherent);

enum class Kind : u8 { Draw = 1, Dispatch = 2, DispatchIndirect = 3, Command = 4 };

/// The work's marker before it starts (top of the pipe); returns the work's number for End.
/// `programs`: the stages' shader infos (null entries are skipped).
u32 Begin(CmdBuf cmd, Kind kind, u64 frame, u64 pipeline_key,
          std::span<const Shader::Info* const> programs, u64 detail);

/// The work's marker once it has finished (bottom of the pipe).
void End(CmdBuf cmd, u32 id);

/// Logs the work the GPU started and has not finished, and the last it finished: at the present
/// watchdog's first 5 s warning of each stall (the first 8), once when the device is lost.
/// `note`, if given, names the moment and skips those limits. Reads the marker memory, then, last
/// (DIAG-SGT-474), the stuck work's guest ranges through guarded reads.
void Report(bool device_lost, const char* note = nullptr);

/// DIAG-GT7-300: which objects the driver bound to GPU addresses and when
/// (VK_EXT_device_address_binding_report), kept so a fault's address can be named.
void ListenToAddresses(vk::Instance instance);
void ReportAddress(u64 address);

/// The present watchdog's tick, once a second: with SHADGT_GPU_MARKERS=2, one report 60 s after
/// start, so a player can check the markers work on their GPU.
void Tick();

// DIAG-SGT-474: what a marked draw or dispatch reads, so a report of one the GPU never finished
// says what it was fed (RyGT #289: one plain draw stuck, its pipeline fine a draw earlier). The
// recorder notes its index, vertex and shader buffer ranges while it looks them up, and the draw's
// offsets, viewport and scissor before Begin; Begin keeps them with the marker (the last 16384).
// For the oldest one never finished, the report also reads those ranges as memory holds them now:
// the lowest and highest index, how many records each vertex binding has, a buffer's first bytes.
struct DrawInputs {
    struct Range {
        u64 base;
        u32 size;
        u32 stride;  // a vertex binding's stride; a shader buffer's slot
        char kind;   // 'i' indices, 'v' a vertex binding, 'b' a shader buffer
        u8 stage;    // a shader buffer's stage (Shader::SwStage), a vertex binding's number
        u8 bound;    // 0 read in place, 1 a region, 2 a mirror, 3 near mirror, 4 nowhere, 5 unknown
        u8 flag;     // a shader buffer the shader writes; a vertex binding read per instance
    };
    static constexpr u32 MaxRanges = 24;
    std::array<Range, MaxRanges> ranges{};
    u8 count = 0;
    u8 dropped = 0;    // ranges past MaxRanges
    u8 index_size = 0; // 0 = not indexed, 2 or 4
    bool quads = false;
    bool indirect = false; // the counts come from GPU memory; the marker's index count is not it
    s32 vertex_offset = 0;
    u32 instance_offset = 0;
    std::array<float, 4> viewport{}; // x, y, width, height of viewport 0
    std::array<s32, 4> scissor{};    // x, y, width, height of scissor 0
    u32 width = 0, height = 0;       // the render target
};

/// This recorder thread's notes for the draw or dispatch it is recording.
DrawInputs& Inputs();

/// Clears this thread's notes: at the start of each draw and dispatch (one that never reached
/// Begin leaves nothing for the next).
inline void ResetInputs() {
    if (On()) Inputs() = DrawInputs{};
}

/// Notes one range the work reads.
inline void NoteRange(char kind, u64 base, u64 size, u32 stride, u8 stage, u8 bound,
                      bool flag = false) {
    if (!On()) return;
    DrawInputs& in = Inputs();
    if (in.count == DrawInputs::MaxRanges) {
        if (in.dropped != 0xff) ++in.dropped;
        return;
    }
    in.ranges[in.count++] = {base, u32(std::min<u64>(size, 0xffffffffu)), stride, kind, stage,
                             bound, u8(flag)};
}

} // namespace Vulkan::GpuMarkers
