// REFACTOR-SGT-308: NativeRenderer's RecordDraw and indirect draws, moved from vk_rasterizer_native.cpp.
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_ab.h" // DIAG-GT7-419
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_programs.h"
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"
#include "video_core/renderer_vulkan/glass_motion.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/corner_in_place.h"
#include "video_core/renderer_vulkan/level_in_place.h"
#include "video_core/renderer_vulkan/cull_watch.h"

#ifdef RYGT_VR_DEV
void RytyVrNoteFarMap(u64 image, u32 side); // DIAG-GT7-454: ryty_vr.cpp, word `farmap`
#endif
#include "shader_recompiler/gt7_map.h"
#ifdef RYTY_GPU
#include "ryty_gpu/gt7_menu_layout.h"
#include "ryty_gpu/gt7_pause_backdrop.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
extern std::unique_ptr<Vulkan::Presenter> presenter;
#endif

namespace Vulkan {

#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
// DIAG-SGT-313: in an F1 or F8 capture, each draw or dispatch skipped because its pipeline is not
// ready gets a line in events.txt, in GPU order among the passes. A target that misses objects
// (a headlight's shadow map that lets the light through a car or a wall) then shows which draws
// were left out of it.
static u64 SkippedProgramHash(const AmdGpu::Regs& regs, Shader::HwStage stage) {
    if (!regs.stage_enable.IsStageEnabled(u32(stage))) {
        return 0;
    }
    const auto* pgm = regs.ProgramForStage(u32(stage));
    return pgm && pgm->Address<u32*>() ? AmdGpu::GetParams(*pgm).hash : 0;
}

static std::string SkippedDrawText(const AmdGpu::Regs& regs) {
    std::string text = fmt::format("skipped draw (no pipeline): vs {:#x} ps {:#x} n {}",
                                   SkippedProgramHash(regs, Shader::HwStage::Vertex),
                                   SkippedProgramHash(regs, Shader::HwStage::Fragment),
                                   regs.num_indices);
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            const auto& col_buf = regs.color_buffers[cb];
            if (col_buf && regs.color_target_mask.GetMask(cb) != 0) {
                text += fmt::format(" c{}={:#x}", cb, col_buf.Address());
            }
        }
    }
    if (regs.depth_buffer.DepthValid()) {
        const auto& dc = regs.depth_control;
        text += fmt::format(" z={:#x} {}x{} test {} write {}", regs.depth_buffer.DepthAddress(),
                            regs.depth_buffer.Pitch(), regs.depth_buffer.Height(),
                            u32(dc.depth_enable), u32(dc.depth_write_enable));
    }
    return text;
}
#endif

namespace {


std::shared_ptr<AheadContext> FindAheadBlocking(const NativeRenderer* renderer) {
    if(!AheadRequested())return {};std::scoped_lock lock{ahead_context_mutex};const auto it=ahead_contexts.find(renderer);
    return it==ahead_contexts.end()?std::shared_ptr<AheadContext>{}:it->second;
}
struct ScopedParallelBindingCapture {
    ParallelBindingCapture* previous;
    explicit ScopedParallelBindingCapture(ParallelBindingCapture& capture):previous(parallel_binding_capture) {parallel_binding_capture=&capture;}
    ~ScopedParallelBindingCapture(){parallel_binding_capture=previous;}
};
// Recorder-owned interval diagnostics. Closure bits describe predicates that
// actually caused the close; queued means accepted by the coordinator only.
enum PassCloseReason : u32 { CloseFast=1,CloseIneligible=2,CloseNotRendering=4,
    CloseTarget=8,CloseFull=16,CloseMissingSets=32 };
std::atomic<bool> parallel_sidecar_init_failed{false};
bool ParallelDirectVertexEnabled() { static const bool yes=[] {const char* p=std::getenv("SHADGT_PARALLEL_DIRECT_VERTEX");return p && p[0]=='1' && p[1]=='\0';}();return yes; }
bool ParallelVertexEnabled() { static const bool yes=[] {const char* p=std::getenv("SHADGT_PARALLEL_VERTEX");return p && p[0]=='1' && p[1]=='\0';}();return yes; }
// Experimental indexed/MRT/depth packet. Clear admission remains separately gated.
bool ParallelExtendedEnabled() {static const bool on=[] {const char* p=std::getenv("SHADGT_PARALLEL_EXTENDED");return p && p[0]=='1' && !p[1];}();return on;}
bool ParallelD2Enabled() { static const bool yes=[] {const char* p=std::getenv("SHADGT_PARALLEL_D2"); return p && p[0]=='1' && p[1]=='\0';}();return yes; }
#if !defined(NDEBUG)
struct SampledProofTimer {
    ProofPhaseStats* stats{};std::chrono::steady_clock::time_point start{};
    SampledProofTimer(ProofPhaseStats& s,bool sampled) noexcept {if(sampled){stats=&s;start=std::chrono::steady_clock::now();}}
    ~SampledProofTimer() {if(!stats)return;const auto raw=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();const u64 wall=raw>0?u64(raw):0;
        ++stats->count;stats->wall_ns+=wall;stats->wall_max=std::max(stats->wall_max,wall);}
};
// Sequential slices of the existing whole-preflight sample. Counts differ when
// guards skip sections; intervals include instrumentation overhead.
struct WholePhaseTimer {
    std::array<ProofPhaseStats,8>* phases{};std::chrono::steady_clock::time_point start{};size_t current{};
    WholePhaseTimer(std::array<ProofPhaseStats,8>& p,bool sampled) noexcept {if(sampled){phases=&p;start=std::chrono::steady_clock::now();}}
    void Stop() noexcept {if(!phases)return;const auto now=std::chrono::steady_clock::now();
        const auto raw=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();const u64 wall=raw>0?u64(raw):0;
        auto& s=(*phases)[current];++s.count;s.wall_ns+=wall;s.wall_max=std::max(s.wall_max,wall);start=now;}
    void Next(size_t phase) noexcept {if(!phases)return;Stop();current=phase;}
    ~WholePhaseTimer() {Stop();}
};
template<class F> auto TimedProofInvoke(ProofPhaseStats& stats,bool sampled,F&& fn) {
    if(!sampled)return std::forward<F>(fn)();
    SampledProofTimer timer{stats,true};return std::forward<F>(fn)();
}
#else
struct SampledProofTimer {
    constexpr SampledProofTimer(ProofPhaseStats&,bool) noexcept {}
};
struct WholePhaseTimer {
    constexpr WholePhaseTimer(std::array<ProofPhaseStats,8>&,bool) noexcept {}
    constexpr void Stop() noexcept {}
    constexpr void Next(size_t) noexcept {}
};
template<class F> auto TimedProofInvoke(ProofPhaseStats&,bool,F&& fn) {
    return std::forward<F>(fn)();
}
#endif
} // namespace

bool RytyGt7RacePaused();
bool RytyRaceStartSignal(); // GAME-006: a hook reads the race's state
namespace {


// The race's composition while the camera is widened: it fills the whole wide output. Scenes
// shot with a 16:9 camera (pre-race and result screens, menus) and the HUD keep the game's 16:9
// in the middle, so nothing is stretched.

// WIDE-017: per picture width (up to 8), whether its latest smoothing pass wrote the atlas turn,
// and the frame it did; and the address the menus' boxes compose their pictures from.
struct AtlasTurn {
    std::atomic<u32> width{0};
    std::atomic<bool> bad{false};
    std::atomic<u64> frame{0};
    std::atomic<s32> offset{0}; // where its turn in the history image goes (WIDE-018)
};
std::array<AtlasTurn, 8> g_atlas_turns;
// WIDE-018: the scene image the menus' smoothing pass (184b619c) writes in place (11-11-10
// format), on the turns its own history image is missing.
std::atomic<u64> g_taa_in_place{0};
void NoteAtlasTurn(u32 width, bool bad, s32 offset) {
    for (auto& turn : g_atlas_turns) {
        u32 expected = 0;
        if (turn.width.load(std::memory_order_relaxed) == width ||
            turn.width.compare_exchange_strong(expected, width, std::memory_order_relaxed)) {
            if (turn.width.load(std::memory_order_relaxed) != width) continue;
            turn.bad.store(bad, std::memory_order_relaxed);
            if (offset > 0) {
                turn.offset.store(offset, std::memory_order_relaxed);
            }
            turn.frame.store(g_prepared_frames.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
            return;
        }
    }
}

// WIDE-031: the camera a vertex shader is given (in its flattened user data or its constant
// buffers), without changing anything: 1 a 16:9 one, 2 one already as wide as the screen, 0 none.
int CameraShape(const Shader::Info& vs) {
    static const float wide_ratio = 1.0f / RytyDisplayAspect();
    int shape = 0;
    const auto look = [&](const float* data, size_t count) {
        FindCameraMatrices(data, count, [&](size_t, bool, float, float, float) { shape = 1; });
        if (shape == 0) {
            FindCameraMatrices(data, count, [&](size_t, bool, float, float, float) { shape = 2; },
                               wide_ratio);
        }
    };
    if (vs.flattened_ud_buf.size() >= 16) {
        static thread_local std::vector<float> f;
        f.resize(vs.flattened_ud_buf.size());
        std::memcpy(f.data(), vs.flattened_ud_buf.data(), f.size() * 4);
        look(f.data(), f.size());
        if (shape != 0) return shape;
    }
    static thread_local std::vector<float> m;
    for (const auto& buffer : vs.buffers) {
        if (buffer.IsSpecial() || buffer.is_written) continue;
        const auto sharp = buffer.GetSharp(vs);
        const u64 size = std::min<u64>(sharp.GetSize(), 64_KB) & ~u64(3);
        if (!sharp.base_address || size < 64) continue;
        m.resize(size / 4);
        if (!Core::RytyMemory::GuardedCopy(m.data(), reinterpret_cast<const void*>(sharp.base_address),
                                           size)) continue;
        look(m.data(), m.size());
        if (shape != 0) return shape;
    }
    return 0;
}

// The cameras in a vertex shader's constant buffers (up to 64 KB each), widened in guest memory;
// the write is reported (note_write) so the GPU's copy of those bytes is refreshed.
template <typename NoteWrite>
void WidenCameraMatrices(const Shader::Info& vs, NoteWrite&& note_write) {
    const float factor = WideFactor();
    if (factor == 1.0f) return;
    static thread_local std::vector<float> m;
    for (const auto& buffer : vs.buffers) {
        if (buffer.IsSpecial() || buffer.is_written) continue;
        const auto sharp = buffer.GetSharp(vs);
        const u64 size = std::min<u64>(sharp.GetSize(), 64_KB) & ~u64(3);
        if (!sharp.base_address || size < 64) continue;
        m.resize(size / 4);
        if (!Core::RytyMemory::GuardedCopy(m.data(), reinterpret_cast<const void*>(sharp.base_address),
                                           size)) continue;
        FindCameraMatrices(m.data(), m.size(), [&](size_t o, bool rows, float l0, float l1, float l3) {
            const VAddr address = sharp.base_address + u64(o) * 4;
            note_write(address, 64); // opens the pages and notes the write
            float* guest = reinterpret_cast<float*>(address);
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(guest, &info, sizeof(info)) ||
                !(info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) {
                static std::atomic<u32> refused{};
                if (refused.fetch_add(1) < 5) {
                    std::fprintf(stderr, "[wide] WIDE-030 camera matrix at %#llx not writable\n",
                                 static_cast<unsigned long long>(address));
                }
                return;
            }
            for (int c = 0; c < 4; ++c) {
                float v = (rows ? m[o + c] : m[o + c * 4]) * factor;
                std::memcpy(rows ? &guest[c] : &guest[c * 4], &v, 4);
            }
            LogWidened("buffer", vs.pgm_hash, o * 4, rows, l0, l1, l3);
        });
    }
}

// WIDE-034: the cameras a 3D draw's vertex shader reads through its user data pointers. The
// shader reads them from guest memory when it runs (the flattened copy, WIDE-030, is only the
// command thread's record of them), so they are widened there: each 16:9 camera found in the
// flattened copy is looked up (its 64 bytes, exactly) in the memory the user data points at,
// and its row0 is scaled in place, the write reported (note_write) like a CPU write. Once
// widened, later reads find no 16:9 camera there, so nothing is widened twice.
template <typename NoteWrite>
void WidenUserDataCameras(const Shader::Info& vs, NoteWrite&& note_write) {
    const float factor = WideFactor();
    const auto& flat = vs.flattened_ud_buf;
    if (factor == 1.0f || flat.size() < 16) return;
    static thread_local std::vector<float> f;
    f.resize(flat.size());
    std::memcpy(f.data(), flat.data(), f.size() * 4);
    static thread_local std::vector<std::pair<size_t, bool>> found;
    found.clear();
    FindCameraMatrices(f.data(), f.size(), [&](size_t o, bool rows, float, float, float) {
        found.emplace_back(o, rows);
    });
    if (found.empty()) return;
    // WIDE-036: where each flattened dword came from, as the walker reads it again (the
    // recorder's copy keeps no sources); each camera's row0 written at its own source addresses.
    {
        auto& info = const_cast<Shader::Info&>(vs);
        static thread_local std::vector<u32> saved;
        saved.assign(flat.begin(), flat.end());
        info.RefreshFlatBuf();
        const auto& src = info.flattened_ud_src;
        info.flattened_ud_buf.assign(saved.begin(), saved.end());
        bool all = !found.empty();
        for (const auto& [o, rows] : found) {
            bool written = false;
            for (int c = 0; c < 4; ++c) {
                const size_t i = rows ? o + size_t(c) : o + size_t(c) * 4;
                const VAddr address = i < src.size() ? src[i] : 0;
                if (address == 0) continue;
                note_write(address, 4);
                float* guest = reinterpret_cast<float*>(address);
                MEMORY_BASIC_INFORMATION mem{};
                if (VirtualQuery(guest, &mem, sizeof(mem)) &&
                    (mem.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) {
                    const float v = f[i] * factor;
                    std::memcpy(guest, &v, 4);
                    written = true;
                }
            }
            all &= written;
            static std::mutex mutex;
            static std::unordered_set<u64> seen;
            std::scoped_lock lock{mutex};
            if (seen.size() < 200 &&
                seen.insert((vs.pgm_hash << 16) ^ (u64(o) << 2) ^ (written ? 1 : 0)).second) {
                std::fprintf(stderr, "[wide] WIDE-036 screen %d vs %#llx (direct %d) flattened +%zu: "
                             "%s\n", RytyGtsMenuScreen(), static_cast<unsigned long long>(vs.pgm_hash),
                             int(vs.uses_direct), o * 4,
                             written ? "widened at its source in memory"
                                     : "no source address; searching memory");
            }
        }
        if (all) return;
    }
    static thread_local std::vector<VAddr> pointers;
    pointers.clear();
    const auto add = [&](u32 lo, u32 hi) {
        const VAddr p = (u64(hi) << 32) | lo;
        if (hi != 0 && hi < 0x100 && (p & 3) == 0 &&
            std::find(pointers.begin(), pointers.end(), p) == pointers.end()) {
            pointers.push_back(p);
        }
    };
    for (size_t i = 0; i + 1 < vs.user_data.size(); ++i) add(vs.user_data[i], vs.user_data[i + 1]);
    for (size_t i = 0; i + 1 < std::min<size_t>(flat.size(), 64); ++i) add(flat[i], flat[i + 1]);
    constexpr u64 Window = 16_KB;
    static thread_local std::vector<u8> memory;
    memory.resize(Window);
    for (const auto& [o, rows] : found) {
        const u8* pattern = reinterpret_cast<const u8*>(flat.data() + o);
        bool done = false;
        for (const VAddr p : pointers) {
            for (u64 chunk = 0; chunk < Window && !done; chunk += 4_KB) {
                const u64 bytes = std::min<u64>(4_KB + 64, Window - chunk + 64);
                if (!Core::RytyMemory::GuardedCopy(memory.data(),
                                                   reinterpret_cast<const void*>(p + chunk), bytes)) {
                    break;
                }
                for (u64 at = 0; at + 64 <= bytes; at += 4) {
                    if (std::memcmp(memory.data() + at, pattern, 64) != 0) continue;
                    const VAddr address = p + chunk + at;
                    note_write(address, 64);
                    float* guest = reinterpret_cast<float*>(address);
                    MEMORY_BASIC_INFORMATION info{};
                    if (VirtualQuery(guest, &info, sizeof(info)) &&
                        (info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) {
                        for (int c = 0; c < 4; ++c) {
                            const size_t i = rows ? size_t(c) : size_t(c) * 4;
                            const float v = f[o + i] * factor;
                            std::memcpy(&guest[i], &v, 4);
                        }
                        static std::mutex mutex;
                        static std::unordered_set<u64> seen;
                        std::scoped_lock lock{mutex};
                        if (seen.size() < 200 &&
                            seen.insert((vs.pgm_hash << 16) ^ (u64(o) << 2) ^
                                        u64(RytyGtsMenuScreen())).second) {
                            std::fprintf(stderr, "[wide] WIDE-034 screen %d camera widened in "
                                         "memory: vs %#llx, flattened +%zu at %#llx\n",
                                         RytyGtsMenuScreen(),
                                         static_cast<unsigned long long>(vs.pgm_hash), o * 4,
                                         static_cast<unsigned long long>(address));
                        }
                    }
                    done = true;
                    break;
                }
            }
            if (done) break;
        }
        if (!done) {
            static std::mutex mutex;
            static std::unordered_set<u64> seen;
            std::scoped_lock lock{mutex};
            if (seen.size() < 100 && seen.insert((vs.pgm_hash << 16) ^ (u64(o) << 2)).second) {
                std::fprintf(stderr, "[wide] WIDE-034 screen %d vs %#llx flattened +%zu: camera "
                             "not found in memory (%zu pointers)\n", RytyGtsMenuScreen(),
                             static_cast<unsigned long long>(vs.pgm_hash), o * 4, pointers.size());
            }
        }
    }
}


// FIX-GT7-302: 0xdae2f442 reads position from attr0 and three rows from the first constant
// buffer. The instance selects four vec4s; position uses rows 1, 2 and 4.
std::optional<std::array<float, 4>> Gt7MapBounds(const GraphicsPipeline& pipeline,
                                                const AmdGpu::Regs& regs,
                                                const Shader::Info& vs) {
    if (vs.pgm_hash != 0xdae2f442 || regs.num_indices != 4 ||
        regs.num_instances.NumInstances() != 1) {
        return std::nullopt;
    }

    const auto [first_vertex, first_instance] = DrawOffsets(regs, vs, pipeline.GetFetchShader());
    // The guest shader shifts the instance index left by six before indexing.
    if (first_instance >= (1u << 25)) {
        return std::nullopt;
    }

    std::array<float, 16> matrix{};
    bool found = false;
    for (const auto& buffer : vs.buffers) {
        if (buffer.IsSpecial() || buffer.is_written) {
            continue;
        }
        const auto sharp = buffer.GetSharp(vs);
        const u64 offset = u64(first_instance) * 64 + 16;
        if (sharp.base_address && offset + sizeof(matrix) <= sharp.GetSize()) {
            found = Core::RytyMemory::GuardedCopy(matrix.data(),
                reinterpret_cast<const void*>(u64(sharp.base_address) + offset), sizeof(matrix));
        }
        break;
    }
    if (!found) {
        return std::nullopt;
    }

    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest;
    pipeline.GetVertexInputs(attributes, bindings, divisors, guest,
                             regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    const auto position = std::ranges::find(attributes, 0u,
        &vk::VertexInputAttributeDescription2EXT::location);
    if (position == attributes.end() || position->binding >= guest.size() ||
        position->format != vk::Format::eR32G32Sfloat) {
        return std::nullopt;
    }
    const auto binding = std::ranges::find(bindings, position->binding,
        &vk::VertexInputBindingDescription2EXT::binding);
    if (binding == bindings.end() || binding->inputRate != vk::VertexInputRate::eVertex) {
        return std::nullopt;
    }
    const auto& vb = guest[position->binding];
    const auto stride = vb.GetStride();
    const u64 first = u64(first_vertex) * stride + position->offset;
    if (!vb.base_address || position->offset + 8 > stride || stride > 32 ||
        first + 3 * stride + 8 > vb.GetSize()) {
        return std::nullopt;
    }
    std::array<u8, 104> vertices{};
    if (!Core::RytyMemory::GuardedCopy(vertices.data(),
            reinterpret_cast<const void*>(u64(vb.base_address) + first), 3 * stride + 8)) {
        return std::nullopt;
    }
    std::array bounds{1.0f, 0.0f, 1.0f, 0.0f};
    for (u32 i = 0; i < 4; ++i) {
        std::array<float, 2> xy;
        std::memcpy(xy.data(), vertices.data() + i * stride, sizeof(xy));
        const auto clip = [&](u32 axis) {
            return xy[1] * matrix[axis + 4] + (xy[0] * matrix[axis] + matrix[axis + 12]);
        };
        const float w = clip(3);
        if (!std::isfinite(w) || w <= 0.0f) {
            return std::nullopt;
        }
        const float u = 0.5f + 0.5f * clip(0) / w;
        const float v = 0.5f - 0.5f * clip(1) / w;
        if (!std::isfinite(u) || !std::isfinite(v)) {
            return std::nullopt;
        }
        bounds[0] = std::min(bounds[0], u);
        bounds[1] = std::max(bounds[1], u);
        bounds[2] = std::min(bounds[2], v);
        bounds[3] = std::max(bounds[3], v);
    }
    return bounds;
}

// WIDE-010: where a HUD draw lands, from its geometry: the UI's vertex shaders place their
// vertices (attribute 0, x y in pixels) with a matrix in their first constant buffer (clip =
// M * (x, y, 0, 1), its third column 0 0 -1 -1). The vertices' bounding box in fractions of the
// HUD (0..1 left to right, top to bottom), or nothing when the draw is not of that kind.
std::optional<std::array<float, 4>> HudBounds(const GraphicsPipeline& pipeline,
                                              const AmdGpu::Regs& regs, const Shader::Info& vs) {
    std::array<float, 16> m{};
    bool have = false;
    for (const auto& buffer : vs.buffers) {
        if (buffer.IsSpecial() || buffer.is_written) continue;
        const auto sharp = buffer.GetSharp(vs);
        if (!sharp.base_address || sharp.GetSize() < sizeof(m)) break;
        have = Core::RytyMemory::GuardedCopy(m.data(),
                                             reinterpret_cast<const void*>(sharp.base_address),
                                             sizeof(m));
        break;
    }
    if (!have || std::abs(m[10] + 1.0f) > 1e-3f || std::abs(m[11] + 1.0f) > 1e-3f ||
        !(m[15] > 0.0f)) {
        return std::nullopt;
    }
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest;
    pipeline.GetVertexInputs(attributes, bindings, divisors, guest, regs.vgt_instance_step_rate_0,
                             regs.vgt_instance_step_rate_1);
    const vk::VertexInputAttributeDescription2EXT* position = nullptr;
    for (const auto& a : attributes) {
        if (a.location == 0) position = &a;
    }
    if (!position || position->binding >= guest.size() ||
        (position->format != vk::Format::eR32G32Sfloat &&
         position->format != vk::Format::eR32G32B32Sfloat &&
         position->format != vk::Format::eR32G32B32A32Sfloat)) {
        return std::nullopt;
    }
    const auto& vb = guest[position->binding];
    const u64 stride = vb.GetStride();
    if (!vb.base_address || stride < 8 || stride > 128 || position->offset + 8 > stride) {
        return std::nullopt;
    }
    const u64 count = std::min<u64>(vb.GetSize() / stride, 64);
    if (count == 0) {
        return std::nullopt;
    }
    std::vector<u8> bytes(count * stride);
    if (!Core::RytyMemory::GuardedCopy(bytes.data(), reinterpret_cast<const void*>(vb.base_address),
                                       bytes.size())) {
        return std::nullopt;
    }
    float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
    for (u64 i = 0; i < count; ++i) {
        float xy[2];
        std::memcpy(xy, bytes.data() + i * stride + position->offset, sizeof(xy));
        if (!std::isfinite(xy[0]) || !std::isfinite(xy[1])) continue;
        const float cx = m[0] * xy[0] + m[4] * xy[1] + m[12];
        const float cy = m[1] * xy[0] + m[5] * xy[1] + m[13];
        const float cw = m[3] * xy[0] + m[7] * xy[1] + m[15];
        if (!(std::abs(cw) > 1e-6f)) continue;
        const float u = (cx / cw + 1.0f) * 0.5f, v = (1.0f - cy / cw) * 0.5f;
        u0 = std::min(u0, u); u1 = std::max(u1, u);
        v0 = std::min(v0, v); v1 = std::max(v1, v);
    }
    if (u1 < u0 || v1 < v0) {
        return std::nullopt;
    }
    return std::array<float, 4>{u0, u1, v0, v1};
}

// What vk_rasterizer.cpp's ClassifyDraw decides, from the registers alone.
enum class Filter { Draw, EliminateFastClear, FmaskDecompress, Resolve, NoPrimitive, Copy };

Filter Classify(const AmdGpu::Regs& regs) {
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        return Filter::EliminateFastClear;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        return Filter::FmaskDecompress;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        return Filter::Resolve;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return Filter::NoPrimitive;
    }
    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        return Filter::Copy;
    }
    return Filter::Draw;
}
constexpr u64 MaxQuadIndexBytes = 16ULL << 20;
} // namespace


// DLSS-GT7-001: the part of a picture drawn at a display buffer's address that the screen shows:
// the size the buffer was registered with, from the top left corner. In the PS4 Pro mode GT7
// draws into a 3840x2160 surface and shows its 1920x1080 or 3200x1800 corner (NEO-GT7-006); the
// prototype's pictures standing for the display (HUD pictures, the scene drawn beside, the scene
// before a menu's interface) are made that size, so they match what FindDisplay shows. Elsewhere
// the picture's own size.
static vk::Extent2D ShownPart(const Native::ImageEntry& picture, bool* pq = nullptr) {
    bool has_pq = false;
    bool has_sdr = false;
    const vk::Extent2D size{picture.info.size.width, picture.info.size.height};
    std::scoped_lock lock{g_display_slots_mutex};
    int best_rank = -1;
    auto shown = size;
    for (const auto& slot : g_display_slots) {
        if (slot.address.load(std::memory_order_relaxed) != picture.info.guest_address ||
            !slot.extent.width || !slot.extent.height) {
            continue;
        }
        // Prefer the matching row layout. At equal pitch prefer an exact size, then
        // the first slot (the primary view when a padded Pro target needs cropping).
        const int rank = 2 * (slot.pitch == picture.info.pitch) + (slot.extent == size);
        // FIX-GT7-303: GT7 can match an exact extent even with a padded pitch.
        // Mixed registrations at this address keep the two ordinary HUD draws.
        if (pq && rank > 0) {
            has_pq |= slot.pq;
            has_sdr |= !slot.pq;
        }
        if (rank > best_rank) {
            best_rank = rank;
            shown.width = std::min(size.width, slot.extent.width);
            shown.height = std::min(size.height, slot.extent.height);
        }
    }
    if (pq) {
        *pq = has_pq && !has_sdr;
    }
    return shown;
}
// FEAT-GT7-204 (F05): the pictures a page makes of the screen (Gt7ShowMiddle) also on a race project's
// own pages while the race does not run: the licence test's page with its dialogue, the pre-race
// page, the pause menu. They are made the same way as the menus' and showed the same fault (the
// picture behind the page did not fit the scene around it). Not while the race runs, and only
// where the game's race state is read (GAME-006).
static bool Gt7WideNow() {
    if (!Gt7WideMenusOn() || RytyGt7MenuActive()) {
        return false;
    }
    return !RytyGtsInRace() || (RytyRaceStartSignal() && !RytyRaceRunning());
}
// FEAT-GT7-204 (F03): the pixel shaders that put the scene on the display (tone mapping with the bloom), as
// seen in a frame's first display draw. A page that draws something else first (the garage's
// Scapes movies) puts its scene on the display with the same shader in a later draw, which the
// HUD split takes for the interface: the whole wide scene went into the 16:9 HUD, its bloom did
// not fit it, and the page came out as a 16:9 picture. Such a draw goes to the display as the
// scene it is, as on the pages that draw it first (Brand Central's movies).
// FEAT-GT7-204 (F07): the three seen so far are known from the start, and a later draw teaches its shader
// too. Learned from first draws alone, a page was wide or not by what had been visited before it:
// GT Auto's workshop draws its interface first, so it stayed a 16:9 picture until a camera shot
// of its Learn More talk, or the livery editor, had drawn the scene first.
static std::unordered_set<u64> g_gt7_scene_shaders{0xdf75f23bull, 0xabe484107e4ac039ull, 0x34c219917e4ac039ull, // 1.71, 1.73 (FIX-GT7-816)
                                                   0x48b1d92full};

// PERF-GTS-493: a one-off picture skipped in a race (its pipeline was not built yet), kept until a
// draw writes it. What is left when the race stops running (or every 60 s in a race) is written to
// the log: pictures the game drew only while their pipeline was missing, so missing for the race.
// DIAG-GTS-507 (PS4 Pro mode only, SHADGT_SAMPLE_LOCS_DIAG=0 turns it off): the sample positions
// a multi-sample draw asks for (PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0..X1Y1, 0xA2FE, 4 registers a pixel
// of the 2x2 quad, 4 samples a register, each a signed 4-bit x then y in 1/16 pixel from the pixel's
// centre), with PA_SC_AA_CONFIG and PA_SC_CENTROID_PRIORITY. The renderer does not give them to
// Vulkan yet (RECHERCHE-POSITIONS-ECHANTILLONS-PRO.md); a GPU with a 1x1 sample-location grid
// (NVIDIA) can only take them if the four pixels of the quad ask for the same ones. One line for
// each distinct setting (64 at most), with the pixel shader of its first draw.
[[maybe_unused]] static void NoteSampleLocations(const AmdGpu::Regs& regs) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_SAMPLE_LOCS_DIAG");
        return Libraries::Kernel::sceKernelIsNeoMode() != 0 && !(env && env[0] == '0');
    }();
    if (!on || regs.aa_config.msaa_num_samples == 0) {
        return;
    }
    constexpr u32 kLocs = 0xA2FE;
    constexpr u32 kCentroid = 0xA2F5;
    std::array<u32, 19> key{};
    std::memcpy(&key[0], &regs.aa_config, sizeof(u32));
    for (u32 i = 0; i < 16; ++i) {
        key[1 + i] = regs.reg_array[kLocs + i];
    }
    key[17] = regs.reg_array[kCentroid];
    key[18] = regs.reg_array[kCentroid + 1];
    static std::mutex mutex;
    static std::vector<std::array<u32, 19>> seen;
    {
        std::scoped_lock lock{mutex};
        if (seen.size() >= 64 || std::ranges::find(seen, key) != seen.end()) {
            return;
        }
        seen.push_back(key);
    }
    const u32 samples = regs.aa_config.NumSamples();
    const auto position = [&](u32 pixel, u32 sample) {
        const u32 word = regs.reg_array[kLocs + pixel * 4 + sample / 4];
        const u32 byte = (word >> ((sample % 4) * 8)) & 0xff;
        const int x = static_cast<int>(byte & 0xf) - ((byte & 0x8) ? 16 : 0);
        const int y = static_cast<int>(byte >> 4) - ((byte & 0x80) ? 16 : 0);
        return std::pair{x, y};
    };
    std::string text;
    bool same = true;
    for (u32 pixel = 0; pixel < 4; ++pixel) {
        text += fmt::format(" {}:", pixel == 0 ? "X0Y0" : pixel == 1 ? "X1Y0" : pixel == 2 ? "X0Y1" : "X1Y1");
        for (u32 sample = 0; sample < std::min<u32>(samples, 16); ++sample) {
            const auto [x, y] = position(pixel, sample);
            text += fmt::format(" ({},{})", x, y);
            same = same && position(0, sample) == position(pixel, sample);
        }
    }
    u64 ps_hash = 0;
    if (regs.stage_enable.IsStageEnabled(u32(Shader::HwStage::Fragment))) {
        if (const auto* pgm = regs.ProgramForStage(u32(Shader::HwStage::Fragment));
            pgm && pgm->Address<u32*>()) {
            ps_hash = AmdGpu::GetParams(*pgm).hash;
        }
    }
    LOG_WARNING(Render_Vulkan,
                "DIAG-GTS-507: {} samples (aa_config {:#010x}, max dist {}, exposed {}), quad "
                "pixels {}: positions in 1/16 pixel from the centre{}; centroid priority "
                "{:#010x} {:#010x}; ps {:#x}",
                samples, key[0], u32(regs.aa_config.max_sample_dst),
                1u << regs.aa_config.msaa_exposed_samples, same ? "alike" : "DIFFER", text, key[17],
                key[18], ps_hash);
}

// DIAG-GTS-510 (replaces DIAG-GTS-509's draw lines): every draw into a 2-sample depth (the PS4 Pro
// checkerboard's depth and whatever else draws there), one line for each distinct one (128 at
// most; DB_ALPHA_TO_MASK, whose dither changes every frame, and the A/B pattern are left out of the
// key): its shaders and what decides how its samples would be treated with the game's positions
// (per-sample inputs, kill, Z or mask export, coverage to mask, alpha to mask), its colour targets
// and their sample counts, the kind of positions it asks for (standard, alike, differ) and whether
// the race runs. Its targets join the images whose readers are logged below.
[[maybe_unused]] static void NoteCheckerboardDraw(const AmdGpu::Regs& regs, u64 frame) {
    if (!CheckerboardDiagOn()) {
        return;
    }
    const auto& db = regs.depth_buffer;
    if (db.DepthAddress() == 0 || db.NumSamples() != 2) {
        return;
    }
    constexpr u32 kLocs = 0xA2FE;
    const u32 samples = regs.aa_config.NumSamples();
    const u32 even = regs.reg_array[kLocs] & 0xff;
    const u32 odd = regs.reg_array[kLocs + 8] & 0xff;
    const char* positions = samples != 2 ? "aa_config not 2 samples"
                            : even != odd ? "differ (checkerboard)"
                                          : "alike";
    const int even_x = static_cast<int>(even & 0xf) - ((even & 0x8) ? 16 : 0);
    const auto raw = [](const auto& field) {
        u32 value = 0;
        std::memcpy(&value, &field, sizeof(value));
        return value;
    };
    const auto stage_hash = [&](Shader::HwStage stage) -> u64 {
        if (!regs.stage_enable.IsStageEnabled(u32(stage))) {
            return 0;
        }
        const auto* pgm = regs.ProgramForStage(u32(stage));
        return pgm && pgm->Address<u32*>() ? AmdGpu::GetParams(*pgm).hash : 0;
    };
    const u64 ps = stage_hash(Shader::HwStage::Fragment);
    const u64 vs = stage_hash(Shader::HwStage::Vertex);
    const u64 hs = stage_hash(Shader::HwStage::Hull);
    const u32 input = raw(regs.ps_input_ena);
    const u32 control = raw(regs.depth_shader_control);
    std::array<u64, 18> key{ps, vs, hs, input, raw(regs.ps_input_addr), raw(regs.barycentric_control),
                            control, regs.reg_array[0xA201] /* DB_EQAA */,
                            regs.reg_array[0xA30E], regs.reg_array[0xA30F] /* PA_SC_AA_MASK */,
                            db.DepthAddress(), regs.color_target_mask.raw, samples,
                            even != odd ? 1u : 0u, 0, 0, 0, 0};
    std::string colours;
    u32 slot = 14;
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
        const auto& cb = regs.color_buffers[i];
        if (((regs.color_target_mask.raw >> (i * 4)) & 0xf) == 0 || cb.Address() == 0) {
            continue;
        }
        colours += fmt::format(" cb{} {:#x} {}x{} samples {} fmt {}", i, cb.Address(), cb.Pitch(),
                               cb.Height(), cb.NumSamples(), u32(cb.GetDataFmt()));
        if (slot < key.size()) {
            key[slot++] = cb.Address();
        }
    }
    bool new_draw = false;
    bool log_frame = false;
    {
        std::scoped_lock lock{CheckerboardDiag::mutex};
        CheckerboardDiag::targets.insert(db.DepthAddress());
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
            const auto& cb = regs.color_buffers[i];
            if (((regs.color_target_mask.raw >> (i * 4)) & 0xf) != 0 && cb.Address() != 0) {
                CheckerboardDiag::targets.insert(cb.Address());
            }
        }
        if (even != odd && frame != CheckerboardDiag::last_frame && CheckerboardDiag::frames < 12) {
            CheckerboardDiag::last_frame = frame;
            ++CheckerboardDiag::frames;
            log_frame = true;
        }
        static std::vector<std::array<u64, 18>> seen;
        if (seen.size() < 128 && std::ranges::find(seen, key) == seen.end()) {
            seen.push_back(key);
            new_draw = true;
        }
    }
    if (log_frame) {
        LOG_WARNING(Render_Vulkan, "DIAG-GTS-510: frame {} checkerboard pattern {} (sample 0 on even "
                                   "rows at x {})",
                    frame, even_x < 0 ? "A" : "B", even_x);
    }
    if (new_draw) {
        LOG_WARNING(
            Render_Vulkan,
            "DIAG-GTS-510: draw into the 2-sample depth {:#x} ({}x{}), race {}: ps {:#x} vs {:#x} hs "
            "{:#x}; positions {}; ps inputs {:#x} (persp_sample {}, linear_sample {}, coverage {}); "
            "db_shader_control {:#x} (kill {}, z export {}, mask export {}, coverage to mask {}); "
            "alpha to mask {:#x}; baryc_cntl {:#x}; db_eqaa {:#x}; aa_mask {:#010x} {:#010x};{}",
            db.DepthAddress(), db.Pitch(), db.Height(), RytyRaceRunning() ? "on" : "off", ps, vs, hs,
            positions, input, input & 1, (input >> 4) & 1, (input >> 14) & 1, control,
            (control >> 6) & 1, control & 1, (control >> 8) & 1, (control >> 7) & 1,
            regs.db_alpha_to_mask, key[5], key[7], key[8], key[9],
            colours.empty() ? std::string{" no colour target"} : colours);
    }
}

// NEO-GTS-511 (PS4 Pro mode): every 30 s while a race runs, how the 2-sample draws (the
// checkerboard, its depth passes) got their sample positions: the game's (and how many of those
// run once per pixel because they could not have the positions table), or the standard ones and
// why. On a GPU with a 2x2 grid for 2 samples the standard count should stay 0: a depth written
// at some positions and tested at others is undefined (black blocks in GT7's trees).
namespace TwoSampleCount {
enum Kind : u32 {
    Game, PerPixel, Device, Shader, Count, OnePoint, Quad,
    Sample0, CentreNormal, CentreNoTable, CentreBuffers, Kinds
};
inline std::array<std::atomic<u64>, Kinds> counts{};
inline std::atomic<s64> last_ms{0};
} // namespace TwoSampleCount

[[maybe_unused]] static void CountTwoSampleDraw(const GraphicsPipeline& pipeline,
                                                SampleLocations::Why why) {
    static const bool pro = Libraries::Kernel::sceKernelIsNeoMode() != 0;
    if (!pro || pipeline.RasterSamples() != 2 || !RytyRaceRunning()) {
        return;
    }
    using namespace TwoSampleCount;
    Kind kind = Game;
    if (pipeline.SampleLocationSamples() == 0) {
        kind = pipeline.SampleLocationExclusion() == 2 ? Shader : Device;
    } else if (why != SampleLocations::Why::Game) {
        kind = why == SampleLocations::Why::CountDiffers ? Count
               : why == SampleLocations::Why::OnePoint   ? OnePoint
                                                         : Quad;
    }
    counts[kind].fetch_add(1, std::memory_order_relaxed);
    if (kind == Game && pipeline.PerPixelFallback()) {
        counts[PerPixel].fetch_add(1, std::memory_order_relaxed);
    }
    // NEO-GTS-512: the colour draws run once per pixel, shaded at sample 0 or at the centre.
    if (const u32 shading = pipeline.PixelRateShading(); shading != 0) {
        counts[shading == 1   ? Sample0
               : shading == 2 ? CentreNormal
               : shading == 3 ? CentreNoTable
                              : CentreBuffers]
            .fetch_add(1, std::memory_order_relaxed);
    }
    const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 last = last_ms.load(std::memory_order_relaxed);
    if (last == 0) {
        last_ms.compare_exchange_strong(last, now, std::memory_order_relaxed);
        return;
    }
    if (now - last < 30000 || !last_ms.compare_exchange_strong(last, now)) {
        return;
    }
    std::array<u64, Kinds> n{};
    for (u32 i = 0; i < Kinds; ++i) {
        n[i] = counts[i].exchange(0, std::memory_order_relaxed);
    }
    LOG_WARNING(Render_Vulkan,
                "NEO-GTS-511: 2-sample draws in the last {} s of race: {} at the game's positions "
                "({} of them once per pixel, no positions table); at the standard positions: {} "
                "(device or switch {}, shader interpolates at a sample {}, PA_SC_AA_CONFIG count "
                "differs {}, registers on one point {}, quad pixels differ on a 1x1 grid {}); "
                "colour once per pixel: shaded at the game's sample 0 {}, at the centre {} (as "
                "on the console {}, no table {}, too many buffers {}) (NEO-GTS-512/513)",
                (now - last) / 1000, n[Game], n[PerPixel],
                n[Device] + n[Shader] + n[Count] + n[OnePoint] + n[Quad], n[Device], n[Shader],
                n[Count], n[OnePoint], n[Quad], n[Sample0],
                n[CentreNormal] + n[CentreNoTable] + n[CentreBuffers], n[CentreNormal],
                n[CentreNoTable], n[CentreBuffers]);
}

void NativeRenderer::YieldToMappingChanges() {
    // PERF-GTS-368: the recorder takes `mutex` for each draw and dispatch and took it straight
    // back after each one, so a game thread unmapping memory (OnUnmap) waited out whole
    // stretches of recording: 250 to 390 ms at the Autopolis start (no CPU time used), and
    // the game's GPU work waited for that thread. With a mapping change waiting, the recorder
    // lets it in before its next lock; at most 4 ms, so a lock this thread already holds
    // further up cannot deadlock it. Off unless SHADGT_UNMAP_HANDOFF=1: A/B runs at Autopolis came
    // out even (the long waits are one draw building a region, not lock starvation).
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_UNMAP_HANDOFF");
        return env && env[0] == '1';
    });
    if (!enabled || mapping_waiters.load(std::memory_order_acquire) == 0) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    while (mapping_waiters.load(std::memory_order_acquire) != 0 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
}

// PERF-GT7-384 (SHADGT_DRAW_REPEAT=0 off, =check: the full way runs too and is compared): in stereo GT7
// draws each mesh twice in a row, for the left and the right eye, with one pointer changed in the user
// data: 1,130 pairs a frame in a pack of 20 cars. The second one is recorded from the first: the same
// pipeline, targets, state, vertices, textures and unchanged buffers, nothing looked up again.
static int DrawRepeatMode() {
    static const int mode = [] {
        // PERF-GT7-318: draws bound without sets, or recognised before their pipeline is looked up, have upstream's
        // ways of their own for the draws that come again (SelectSeenAhead, FEAT-SGT-083 to 095).
        if (Common::BindlessOn() || Rasterizer::SeenSelectOn()) return 0;
        const char* env = std::getenv("SHADGT_DRAW_REPEAT");
        return env && env[0] == '0' ? 0 : env && env[0] == 'c' ? 2 : 1;
    }();
    return mode;
}

bool Rasterizer::ChecksRepeats() {
    return DrawRepeatMode() == 2;
}

bool Rasterizer::RepeatsDraws() {
    return DrawRepeatMode() != 0;
}

// PERF-GT7-879 (SHADGT_REPEAT_LETTERS=1; no gain at rainy Spa): draws with a geometry shader (GT7's lettering, two vertices each) are recorded
// from the one before them too. Their pipeline is never one remembered by its registers: those leave out the geometry program.
bool Rasterizer::RepeatsLetters() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_REPEAT_LETTERS");
        return env && env[0] == '1';
    }();
    return on && RytyVr::Ab::Side('7');
}

// PERF-GT7-879 (SHADGT_REPEAT_HULLS=1; no gain at rainy Spa): and tessellated ones, whose pipeline is still chosen the long way each time: only the
// recorder's part is saved. Not with FIX-227's scratch memory (LdsEmulation, off by default): it is each draw's own.
bool Rasterizer::RepeatsHulls() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_REPEAT_HULLS");
        return env && env[0] == '1';
    }();
    return on && RytyVr::Ab::Side('8');
}

namespace {
struct RepeatCheck {
    bool waiting = false;
    std::vector<vk::DescriptorBufferInfo> buffers;
    std::vector<vk::DescriptorImageInfo> images;
    std::vector<const Native::ImageEntry*> sampled; ///< PERF-GT7-768
    Shader::PushData push{};
    size_t writes = 0;
    vk::Buffer args{}, count{}; ///< PERF-GT7-761
    u64 args_offset = 0, count_offset = 0;
    u32 max_count = 0;
} g_repeat_check;
#ifdef RYGT_VR_DEV
std::array<u64, 6> g_joins{}; ///< DIAG-GT7-714: joined; not: no other eye, pipeline, nothing kept, other mesh, handed over
enum RepeatEnd : u32 { Done, NothingBefore, OtherPipeline, OtherVertices, OtherTextures, BindFailed, RepeatEnds };
std::array<u64, RepeatEnds> g_repeat_ends{};
void CountRepeat(RepeatEnd end, u64 frame) {
    static u64 since = frame;
    if (frame >= since + 600) {
        std::fprintf(stderr, "[vr] draws repeated, a frame: %.1f; not: nothing before %.1f, pipeline %.1f, vertices %.1f, "
                             "textures %.1f, binding %.1f\n",
                     g_repeat_ends[0] / double(frame - since), g_repeat_ends[1] / double(frame - since),
                     g_repeat_ends[2] / double(frame - since), g_repeat_ends[3] / double(frame - since),
                     g_repeat_ends[4] / double(frame - since), g_repeat_ends[5] / double(frame - since));
        g_repeat_ends = {};
        std::fprintf(stderr, "[vr] draws put into the other eye's, a frame: %.1f; not: other words %.1f, pipeline %.1f, nothing kept %.1f, mesh %.1f, handed over %.1f\n",
                     g_joins[0] / double(frame - since), g_joins[1] / double(frame - since), g_joins[2] / double(frame - since),
                     g_joins[3] / double(frame - since), g_joins[4] / double(frame - since), g_joins[5] / double(frame - since));
        g_joins = {};
        since = frame;
    }
    ++g_repeat_ends[end];
}
#define REPEAT_END(why) CountRepeat(why, frame)
#else
#define REPEAT_END(why) ((void)0)
#endif
} // namespace

bool NativeRenderer::OcclusionIdle() const {
    const auto* const o = occlusion.get();
    return !o || (!o->book.IsOpen() && o->predicate == OcclusionQueryBook::NoSlot);
}

#ifdef RYGT_VR_DEV
#define JOIN_END(why) ++g_joins[why]
#else
#define JOIN_END(why) ((void)0)
#endif
#ifdef RYGT_VR_DEV
// DIAG-GT7-887 (RYGT_TEST_CEILING=1, by turns with RYGT_VR_AB=x): what joining the two eyes of draws the card counts could bring at most. The second
// one becomes a second draw of the first command, WITH THE LEFT EYE'S WORDS: the right eye lacks these objects. Only to be measured.
struct Ceiling {
    CmdBuf::IndirectNumbers* kept = nullptr;
    u64 at = 0, job = 0, since = 0, joined = 0, late = 0, elsewhere = 0;
    VAddr address = 0;
};
static Ceiling g_ceiling;
static bool CeilingOn() {
    static const bool on = std::getenv("RYGT_TEST_CEILING") != nullptr;
    return on && RytyVr::Ab::Side('x');
}
#endif
#ifdef RYGT_VR_DEV
// DIAG-GT7-886 (RYGT_TEST_JOIN_CHECK=1): a pair is taken for the two eyes when some word of the vertex program goes from 0 to 1. Is it always the
// same word of that program? Another one would be an object's own flag: two objects joined, and the pixels of both take the constants of one.
static void CheckJoined(const GraphicsPipeline& pipeline, const Rasterizer::SelectedPipeline& selected, u64 frame) {
    static const bool on = std::getenv("RYGT_TEST_JOIN_CHECK") != nullptr;
    if (!on) return;
    struct Seen {
        std::map<u32, u64> words; ///< a word that went up -> joined draws
        u64 several{}, pixels{};  ///< more than one went up; the pixel program's words differ too
        u64 pixel_program{};
    };
    static std::map<u64, Seen> programs;
    static u64 since = frame, joined = 0, layout = 0;
    const auto stages = pipeline.GetStages();
    ++joined;
    std::vector<u32> up;
    bool pixels = false;
    for (u32 i = 0; i < Shader::MaxStageTypes && i < stages.size(); ++i) {
        const Shader::Info* const left = stages[i];
        const auto& right = selected.stages[i];
        if ((left != nullptr) != right.present || (left && (left->pgm_base != right.pgm_base || left->flattened_ud_buf.size() != right.flattened.size() ||
                                                           left->user_data.size() != right.num_user_data))) {
            ++layout;
            continue;
        }
        if (!left) continue;
        for (u32 k = 0; k < right.flattened.size(); ++k) {
            const u32 was = left->flattened_ud_buf[k], now = right.flattened[k];
            if (i == u32(Shader::SwStage::Vertex) && was == 0 && now == 1) up.push_back(k);
            pixels |= i == u32(Shader::SwStage::Fragment) && was != now;
        }
    }
    const auto* const vs = stages[u32(Shader::SwStage::Vertex)];
    const auto* const fs = stages[u32(Shader::SwStage::Fragment)];
    if (vs) {
        Seen& seen = programs[vs->pgm_hash];
        for (const u32 word : up) ++seen.words[word];
        seen.several += up.size() > 1, seen.pixels += pixels;
        if (fs) seen.pixel_program = fs->pgm_hash;
    }
    if (frame < since + 900) return;
    u64 unsure = 0;
    std::string text;
    for (const auto& [program, seen] : programs) {
        if (seen.words.size() <= 1 && seen.several == 0) continue;
        unsure += seen.several;
        text += fmt::format(" | {:x}/{:x} several {} pixels {} words", program, seen.pixel_program, seen.several, seen.pixels);
        for (const auto& [word, count] : seen.words) text += fmt::format(" {}:{}", word, count);
    }
    std::fprintf(stderr, "[joincheck] %llu draws joined, %llu with other stages, %zu vertex programs; %llu draws with several words up%s\n", (unsigned long long)joined,
                 (unsigned long long)layout, programs.size(), (unsigned long long)unsure, text.c_str());
    since = frame;
}
#endif
// PERF-GT7-714 (SHADGT_VR_PAIRS=0: off): the second draw of an eye pair becomes more instances of the first, whose
// command still lies in the ring; only the right eye's flat words are written (RytyVr::EyesPatch reads them).
bool NativeRenderer::JoinDraw(const GraphicsPipeline& pipeline, bool is_indexed, u32 index_offset) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_PAIRS");
        return !(env && (env[0] == '0' || env[0] == 'o')) && DrawRepeatMode() == 1;
    }();
    if (!wanted) return false;
    RepeatedDraw& last = repeated;
    const auto* const selected = r.Rec().selected_pipeline;
    if (!selected->repeats || !selected->other_eye) return JOIN_END(1), false;
    if (!pipeline.JoinsEyes()) return JOIN_END(2), false;
    Stream& s = Ctx().stream;
    CommandRing* const ring = s.cmd.Ring();
    if (!last.numbers || !OcclusionIdle()) return JOIN_END(3), false;
    const auto& regs = r.liverpool->DrawRegs();
    const auto& next = selected->stages[u32(Shader::SwStage::Vertex)];
    const auto& fetch = pipeline.GetFetchShader();
    u32 vertex_offset = regs.index_offset, first = 0;
    if (!fetch.Empty()) {
        if (vertex_offset == 0 && fetch.vertex_offset_sgpr != -1) vertex_offset = next.user_data[fetch.vertex_offset_sgpr];
        if (fetch.instance_offset_sgpr != -1) first = next.user_data[fetch.instance_offset_sgpr];
    }
    auto& numbers = *last.numbers;
    if (last.is_indexed != is_indexed || last.index_base != regs.index_base_address.Address<VAddr>() ||
        last.num_indices != regs.num_indices || last.index_offset != index_offset || numbers.count != regs.num_indices ||
        numbers.instances != regs.num_instances.NumInstances() || numbers.vertex_offset != s32(vertex_offset) ||
        numbers.first_instance != first || first >= 1u << 20 || numbers.instances >= 1u << 20) {
        return JOIN_END(4), false;
    }
    if (ring->Published() > last.numbers_at) return JOIN_END(5), false;
#ifdef RYGT_VR_DEV
    CheckJoined(pipeline, *selected, frame);
#endif
    const auto& stages = pipeline.GetStages();
    for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
        const Shader::Info* const stage = stages[i];
        if (!stage || stage->eye_words == 0) continue;
        u8* const to = last.bindings->right_eye[u32(stage->sw_stage)];
        if (!to) return JOIN_END(2), false;
        const auto& flat = selected->stages[i].flattened;
        std::memcpy(to, flat.data(), std::min<size_t>(flat.size(), stage->eye_words) * sizeof(u32));
    }
    numbers.instances *= 2;
    numbers.first_instance = RytyVr::kBothEyes | first * 2;
    last.numbers = nullptr;
    last.job = r.Rec().job;
    ++s.commands;
    JOIN_END(0);
    ring->Hold(); // hands over what is due
    ring->Release();
    return true;
}

/// Whether the draw of this job comes right after the one `repeated` holds, in the same list, with nothing it was
/// recorded from changed since. (RepeatDraw's first test, JoinNext's too.)
bool NativeRenderer::FollowsRepeated(bool is_indexed, bool indirect) {
    const RepeatedDraw& last = repeated;
    const Stream& s = Ctx().stream;
    const auto* const selected = r.Rec().selected_pipeline;
    static const bool trusted = Common::PerfFeatureEnabled(69);
    return !(!last.pipeline || !trusted || !selected || selected->is_compute || selected->indirect != indirect ||
             selected->is_quad_list || last.job + 1 != r.Rec().job || last.frame != frame || last.list != s.list ||
             last.stream_serial != s.serial || last.recording_serial != s.resource_recording_serial || !s.rendering ||
             last.generation != ReuseGeneration() || last.is_indexed != is_indexed ||
             !binder || !s.cmd.Ring() || temporal.hud_batch_open || in_async || s.fb_held || s.fb_open ||
             RytyVr::t_star_box.known || !late_bound_done.empty() || !binder_held.empty());
}

// PERF-GT7-837 (SHADGT_VR_JOIN_AHEAD=0: off): the command thread saw that this draw is the one before for the other
// eye. It goes straight into that one's command, without a draw's set-up and without the comparison of each stage:
// RepeatSelection chose the same pipeline from the same registers. False: nothing was done, the usual way it is.
bool NativeRenderer::JoinNext(u32 index_offset) {
    YieldToMappingChanges();
    std::scoped_lock lock{mutex};
    if (Ctx().side.open || !FollowsRepeated(true, false)) return false;
    const auto* const selected = r.Rec().selected_pipeline;
    const GraphicsPipeline* const pipeline = repeated.pipeline;
    if (!selected->repeats || !selected->other_eye || selected->pipeline != pipeline ||
        !PipelineOwnerMatches(pipeline, selected->keepalive[0]) || GlassMotion::Concerns(pipeline->GetGraphicsKey())) {
        return false;
    }
#ifdef RYGT_VR_DEV
    if (RytyVr::DrawLog::On(frame)) return false; // it is logged there
#endif
    if (!JoinDraw(*pipeline, true, index_offset)) return false;
    Ctx().last_draw.plain = false; // FEAT-SGT-095: as with every draw
#ifdef RYGT_VR_DEV
    CountRepeat(Done, frame);
    AmdGpu::g_job_kind = 2; // [jobs] shows these as r1x<height>
    AmdGpu::g_job_width = 1;
    AmdGpu::g_job_height = Ctx().stream.render.height;
#endif
    ChunkFlushCheck();
    Report();
    return true;
}

// PERF-GT7-872 (SHADGT_VR_EMPTY_SPRAY=1): GT7 clears a small picture, draws spray, smoke and dust into it and lays it over each
// eye's view, whether there is any or not: 0.03 ms an eye with the sharp view's. vr_spray.frag leaves out a pixel whose nine texels
// cover nothing, so over a picture that is still to be cleared (what is drawn into it has it cleared first) nothing is written.
constexpr u64 kSprayProgram = 0xdf9189f9;

static bool EmptySprayOn() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_EMPTY_SPRAY");
        return env && env[0] == '1' && Common::IsGt7() && RytyVr::SprayWanted();
    }();
    return on;
}

bool NativeRenderer::NothingSprayed(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs) {
    const Shader::Info* const fs = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    if (!fs || fs->pgm_hash != kSprayProgram || in_async) return false;
#ifdef RYGT_VR_DEV
    static u64 left_out = 0, made = 0, told = 0;
    static std::map<std::string_view, u64> reasons;
    if (left_out + made >= told + 1000) {
        told = left_out + made;
        std::string text;
        for (const auto& [why, count] : reasons) text += fmt::format(" | {} {}", why, count);
        std::fprintf(stderr, "[nospray] left out %llu, drawn %llu%s\n", (unsigned long long)left_out, (unsigned long long)made, text.c_str());
    }
#endif
    const auto no = [&]([[maybe_unused]] const char* why) {
#ifdef RYGT_VR_DEV
        ++made;
        if (++reasons[why] == 1) { // the first time for each reason: what the draw reads
            std::string text;
            for (const auto& one : fs->images) {
                const auto t = one.GetSharp(*fs);
                text += fmt::format(" | {:x} {}x{} type {} format {}/{} depth {} layers {}-{} levels {}-{} channels {}{}{}{}{}", t.Address(), t.width + 1, t.height + 1,
                                    u32(t.GetType()), u32(t.GetDataFmt()), u32(t.GetNumberFmt()), u32(t.depth), u32(t.base_array), u32(t.last_array), u32(t.base_level),
                                    u32(t.last_level), u32(t.dst_sel_x), u32(t.dst_sel_y), u32(t.dst_sel_z), u32(t.dst_sel_w), one.is_written ? " written" : "");
            }
            std::fprintf(stderr, "[nospray] drawn, %s, frame %llu:%s\n", why, (unsigned long long)frame, text.c_str());
        }
#endif
        return false;
    };
    if (!RytyVr::Ab::Side('4')) return no("the other side");
    // The small picture is the third (binding 3 of vr_spray.frag). With several samples a pixel the shader is the game's own.
    if (fs->images.size() < 5) return no("too few pictures");
    for (const auto& image : fs->images) {
        const auto type = image.GetSharp(*fs).GetType();
        if (image.is_written) return no("a picture it writes");
        if (type == AmdGpu::ImageType::Color2DMsaa || type == AmdGpu::ImageType::Color2DMsaaArray) return no("several samples a pixel");
    }
    const auto& image = fs->images[2];
    const auto tsharp = image.GetSharp(*fs);
    if (tsharp.Address() == 0 || !r.memory->IsValidGpuMapping(tsharp.Address(), 0)) return no("no small picture");
    // The game may call it an array, the shader reads one layer of it: all of them have to be empty then (below).
    if (tsharp.GetType() != AmdGpu::ImageType::Color2D && tsharp.GetType() != AmdGpu::ImageType::Color2DArray) return no("the small picture's type");
    if (tsharp.GetDataFmt() != AmdGpu::DataFormat::Format16_16_16_16 || tsharp.GetNumberFmt() != AmdGpu::NumberFormat::Float) return no("the small picture's format");
    if (VideoCore::CheckImageDescriptorGeometry(tsharp, r.instance.GetImageLimits()) != VideoCore::ImageDescriptorGeometryError::None) return no("the small picture's size");
    // How much it covers is read from alpha, wherever that comes from: 0 in a cleared picture unless it is a fixed 1.
    if (tsharp.DstSelect().a == AmdGpu::CompSwizzle::One) return no("the small picture's alpha is 1");
    // A clear of its target that the draw would make is not lost.
    for (const auto& color : regs.color_buffers) {
        if (color && color.CmaskAddress() != 0 && cleared_meta.contains(color.CmaskAddress())) return no("a target to be cleared");
    }
    const VAddr htile = regs.depth_htile_data_base.GetAddress();
    if (regs.depth_render_control.depth_clear_enable || regs.depth_render_control.stencil_clear_enable ||
        (htile != 0 && cleared_meta.contains(htile))) {
        return no("a target to be cleared");
    }
    const VideoCore::TextureCache::ImageDesc desc{tsharp, image};
    Native::ImageEntry* const entry = registry->Find(desc.info, false, frame, false);
    if (!entry || !entry->image) return no("not made yet");
    if (entry->info.resources.levels != 1 || entry->info.num_samples != 1 || entry->info.props.is_depth || entry->info.props.is_volume) return no("kept as another kind of picture");
    using Rewrite = Native::ImageEntry::Rewrite;
    if (entry->rewrite != Rewrite::Clear) return no("drawn into, or cleared before");
    if (entry->rewrite_pattern[0] != 0 || entry->rewrite_pattern[1] != 0) return no("cleared to something else");
    if (entry->rewrite_bytes < entry->info.guest_size) return no("not a clear of all of it"); // (its layers too)
    if (entry->needs_upload.load(std::memory_order_acquire) || entry->force_upload.load(std::memory_order_acquire)) return no("to be uploaded");
    if (entry->foreign_clock.load(std::memory_order_relaxed) > entry->rewrite_clock ||
        entry->write_version.load(std::memory_order_relaxed) > entry->rewrite_clock ||
        (entry->from_cpu && entry->gpu_rewritten.load(std::memory_order_relaxed) > entry->rewrite_seen)) {
        return no("written after the clear");
    }
    if (entry->remembered_fill_pending && entry->remembered_fill_invalid) return no("a remembered clear that no longer holds");
    {
        // What is drawn into a target over its memory is copied in after the clear.
        std::scoped_lock lock{entry->sources_mutex};
        for (const auto& link : entry->sources) {
            if (link.source->write_version.load(std::memory_order_relaxed) > entry->rewrite_clock) return no("drawn into a target of its own");
        }
    }
#ifdef RYGT_VR_DEV
    ++left_out;
    static const bool checked = [] {
        const char* const env = std::getenv("RYGT_TEST_SPRAY_CHECK");
        return env && env[0] == '1';
    }();
    if (checked && left_out % 37 == 0) CheckNoSpray(*entry);
#endif
    return true;
}

#ifdef RYGT_VR_DEV
/// RYGT_TEST_SPRAY_CHECK=1: every 37th time the small picture is made as the draw would have it and looked through.
void NativeRenderer::CheckNoSpray(Native::ImageEntry& entry) {
    struct Check {
        std::unique_ptr<Native::Rhi::Buffer> texels;
        u64 size = 0, tick = 0, frame = 0;
    };
    static std::vector<Check> waiting; // the recorder's
    static u64 empty = 0, wrong = 0;
    const u64 done = r.scheduler.GetWorkSemaphore()->KnownGpuTick();
    std::erase_if(waiting, [&](const Check& check) {
        if (check.tick > done) return false;
        check.texels->Invalidate(0, check.size);
        u64 covered = 0;
        for (u64 at = 0; at < check.size; at += 8) { // any channel: alpha may be read from another one
            u64 texel;
            std::memcpy(&texel, check.texels->Mapped() + at, 8);
            covered += (texel & 0x7fff7fff7fff7fffull) != 0;
        }
        ++(covered ? wrong : empty);
        if (covered) std::fprintf(stderr, "[nospray] WRONG: frame %llu, %llu texels cover something\n", (unsigned long long)check.frame, (unsigned long long)covered);
        if ((empty + wrong) % 20 == 0) std::fprintf(stderr, "[nospray] check: %llu empty, %llu not\n", (unsigned long long)empty, (unsigned long long)wrong);
        return true;
    });
    if (waiting.size() >= 8) return;
    const auto& made = entry.image->Desc();
    Check check{.size = u64(made.width) * made.height * made.layers * 8, .frame = frame};
    check.texels = device->CreateBuffer({.size = check.size,
                                         .usage = Native::Rhi::BufferUsageTransferDst | Native::Rhi::BufferUsageStorage,
                                         .memory = Native::Rhi::MemoryKind::Readback,
                                         .name = "spray check"});
    if (!check.texels || !check.texels->Mapped()) return;
    Stream& s = Begin();
    ApplyRewrite(entry);
    RefreshSources(entry);
    GlobalBarrier();
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())}, vk::ImageLayout::eGeneral,
                            vk::Buffer{Handle<VkBuffer_T>(check.texels->NativeHandle())},
                            vk::BufferImageCopy{
                                .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = made.layers},
                                .imageExtent = {made.width, made.height, 1},
                            });
    ++s.commands;
    GlobalBarrier();
    check.tick = r.scheduler.CurrentTick() + 1;
    waiting.push_back(std::move(check));
}
#endif

bool NativeRenderer::RepeatDraw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect) {
    RepeatedDraw& last = repeated;
    Stream& s = Ctx().stream;
    auto* const selected = r.Rec().selected_pipeline;
    if (!FollowsRepeated(is_indexed, indirect != nullptr)) {
        REPEAT_END(NothingBefore);
        return false;
    }
    if (last.is_indirect != (indirect != nullptr) ||
        (indirect && (last.indirect.vertex_sgpr_offset != indirect->vertex_sgpr_offset || last.indirect.stride != indirect->stride ||
                      last.indirect.instance_sgpr_offset != indirect->instance_sgpr_offset ||
                      selected->vertex_sgpr_offset != indirect->vertex_sgpr_offset ||
                      selected->instance_sgpr_offset != indirect->instance_sgpr_offset ||
                      last.indirect.max_count != indirect->max_count ||
                      (last.indirect.count_address != 0) != (indirect->count_address != 0)))) { // PERF-GT7-761
        REPEAT_END(OtherPipeline);
        return false;
    }
    const GraphicsPipeline* const pipeline = last.pipeline;
    const bool other_textures = selected->other_textures; // PERF-GT7-389
    if (!selected->repeats && !(other_textures && !Gt7TemporalRequested())) { // another picture, sampler, vertex buffer or shader variant
        REPEAT_END(OtherTextures);
        return false;
    }
    if (selected->pipeline != pipeline || !PipelineOwnerMatches(pipeline, selected->keepalive[0])) {
        REPEAT_END(OtherPipeline);
        return false;
    }
    const auto& stages = pipeline->GetStages();
    for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
        const Shader::Info* const stage = stages[i];
        const auto& next = selected->stages[i];
        if (bool(stage) != next.present) {
            REPEAT_END(OtherPipeline);
            return false;
        }
        if (!stage) continue;
        if (stage->pgm_base != next.pgm_base || stage->user_data.size() != next.num_user_data ||
            stage->flattened_ud_buf.size() != next.flattened.size()) {
            REPEAT_END(OtherPipeline);
            return false;
        }
    }
    if (EmptySprayOn()) { // PERF-GT7-872: asked on the usual way
        if (const auto* const fs = stages[u32(Shader::SwStage::Fragment)]; fs && fs->pgm_hash == kSprayProgram) {
            REPEAT_END(OtherPipeline);
            return false;
        }
    }
#ifdef RYGT_VR_DEV
    if (const Shader::Info* const fs = stages[u32(Shader::SwStage::Fragment)]; fs && !(DrawRepeatMode() == 2)) {
        if (RytyVr::LeaveProgramOut('p', fs->pgm_hash, frame, r.liverpool->DrawRegs().depth_control.depth_enable && r.liverpool->DrawRegs().num_indices > 6)) return true;
    }
#endif
    // GFX-GT7-456: other triangles may be other glass, or none: only if the motion would be written otherwise than recorded.
    // Asked for the others too, it takes note of tints.
    if (const auto& key = pipeline->GetGraphicsKey(); GlassMotion::Concerns(key) &&
        GlassMotion::Leaves(key, r.liverpool->DrawRegs()) == bool(s.dynamic.color_write_masks[1])) {
        REPEAT_END(OtherPipeline);
        return false;
    }
#ifdef RYGT_VR_DEV
    if (RytyVr::DrawLog::On(frame)) { // DIAG-GT7-713: a repeat, and which words are others: v/f user data, V/F flat data, t textures, b vertex buffers
        const auto& now = r.liverpool->DrawRegs();
        std::string other;
        u32 words = 0;
        for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
            const Shader::Info* const stage = stages[i];
            if (!stage) continue;
            const auto& next = selected->stages[i];
            const bool vs = i == u32(Shader::SwStage::Vertex);
            for (u32 k = 0; k < next.num_user_data; ++k) {
                if (stage->user_data[k] != next.user_data[k]) other += fmt::format("{}{}", vs ? 'v' : 'f', k);
            }
            static u32 told = 0;
            const bool tell = last.index_base == now.index_base_address.Address<u64>() && !other_textures && told < 60;
            if (tell) other += fmt::format("[{} of {}:", vs ? "V" : "F", next.flattened.size());
            for (size_t k = 0; k < next.flattened.size(); ++k) {
                if (stage->flattened_ud_buf[k] == next.flattened[k]) continue;
                ++words;
                if (tell) other += fmt::format(" {}={:x}/{:x}", k, stage->flattened_ud_buf[k], next.flattened[k]);
            }
            if (tell) {
                ++told;
                other += "]";
                for (u32 k = 0; k < next.num_user_data; ++k) other += fmt::format(" {:x}", next.user_data[k]);
                for (const auto& buffer : stage->buffers) { const auto sharp = buffer.GetSharp(*stage); other += fmt::format(" <{:x}+{:x} t{}>", u64(sharp.base_address), sharp.GetSize(), u32(buffer.buffer_type)); }
            }
        }
        const auto* const ds = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
        const auto* const fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        RytyVr::DrawLog::Add(fmt::format("{} rep {:x} {:x} {} {} {:x} {} {}{}{} flat {} mesh {} {:.0f}", frame, ds ? ds->pgm_hash : 0, fs ? fs->pgm_hash : 0,
            now.num_indices, now.num_instances.NumInstances(), now.index_base_address.Address<u64>(), index_offset, other.empty() ? "-" : other,
            other_textures ? "t" : "", selected->other_vertices ? "b" : "", words,
            last.index_base == now.index_base_address.Address<u64>() + 0 && last.num_indices == now.num_indices && last.index_offset == index_offset ? "same" :
            last.index_base + last.num_indices * 2ull == now.index_base_address.Address<u64>() ? "next" : "other", now.viewports[0].xoffset));
    }
#endif
#ifdef RYGT_VR_DEV
    if (indirect) { // DIAG-GT7-884: could the second eye's draw be more instances of the first's, too?
        static std::array<u64, 6> pairs{}; // other words, no joining program; pairs with: the same arguments, the next ones, others near by, far ones
        static u64 since = frame;
        static VAddr address_before = 0, count_before = 0; // of the draw right before, if that was a repeat too (last.indirect: the one all were recorded from)
        static u64 job_before = 0;
        const bool follows = job_before + 1 == r.Rec().job;
        const VAddr from = follows ? address_before : last.indirect.address, count_from = follows ? count_before : last.indirect.count_address;
        address_before = indirect->address, count_before = indirect->count_address, job_before = r.Rec().job;
        const s64 apart = s64(indirect->address) - s64(from);
        ++pairs[!selected->repeats || !selected->other_eye ? 0 : !pipeline->JoinsEyes() ? 1 : apart == 0 ? 2 : apart == 20 ? 3 : std::abs(apart) < 65536 ? 4 : 5];
        static u32 told = 0;
        if (selected->repeats && selected->other_eye && told++ % 20000 < 6) {
            std::fprintf(stderr, "[pairs] arguments %llx after %llx, stride %u, most %u, count at %llx after %llx\n", (unsigned long long)indirect->address, (unsigned long long)from,
                         indirect->stride, indirect->max_count, (unsigned long long)indirect->count_address, (unsigned long long)count_from);
        }
        if (frame >= since + 600) {
            const double frames = double(frame - since);
            std::fprintf(stderr, "[pairs] indirect repeats a frame: no pair %.1f, pair but no joining program %.1f, pair with the same arguments %.1f, the next %.1f, near %.1f, far %.1f\n", pairs[0] / frames,
                         pairs[1] / frames, pairs[2] / frames, pairs[3] / frames, pairs[4] / frames, pairs[5] / frames);
            pairs = {}, since = frame;
        }
    }
#endif
#ifdef RYGT_VR_DEV
    const auto ceiling_join = [&] {
        Ceiling& c = g_ceiling;
        auto* const kept = std::exchange(c.kept, nullptr);
        if (!kept || !CeilingOn() || !selected->repeats || !selected->other_eye || !pipeline->JoinsEyes() || !is_indexed || c.job + 1 != r.Rec().job ||
            indirect->address != c.address + 20 || indirect->stride != 20 || indirect->max_count != 1 || indirect->count_address != 0 || !OcclusionIdle()) {
            return false;
        }
        CommandRing* const ring = s.cmd.Ring();
        if (!ring || ring->Published() > c.at) return ++c.late, false;
        const u64 recorded = ring->Recorded();
        const auto found = ResolveIndirect(*indirect, true);
        if (!found || found->args != kept->buffer || found->args_offset != kept->offset + 20 || ring->Recorded() != recorded || s.buffers_written || !s.rendering ||
            ring->Published() > c.at) {
            return ++c.elsewhere, false;
        }
        for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
            const Shader::Info* const stage = stages[i];
            u8* const to = stage && stage->eye_words != 0 ? last.bindings->right_eye[u32(stage->sw_stage)] : nullptr;
            const auto& flat = selected->stages[i].flattened;
            if (to) std::memcpy(to, flat.data(), std::min<size_t>(flat.size(), stage->eye_words) * sizeof(u32));
        }
        kept->draws = 2;
        last.job = r.Rec().job;
        ++s.commands;
        ++c.joined;
        ring->Hold();
        ring->Release();
        return true;
    };
    if (indirect && ceiling_join()) {
        REPEAT_END(Done);
        ChunkFlushCheck();
        Report();
        return true;
    }
#endif
    if (!indirect && JoinDraw(*pipeline, is_indexed, index_offset)) { // PERF-GT7-714
        REPEAT_END(Done);
        ChunkFlushCheck();
        Report();
        return true;
    }
    // The new words go into the stages; the selection takes the old ones (and gives them back below).
    if (!r.InstallDrawStages(pipeline, selected->stages, true)) return false;
    pipeline->NoteEyeWords();
    const auto& regs = r.liverpool->DrawRegs();
    const u64 index_base = regs.index_base_address.Address<VAddr>();
    const bool other_indices = last.index_base != index_base || last.num_indices != regs.num_indices ||
                               last.index_offset != index_offset; // PERF-GT7-404
    const bool other_vertices = other_textures && selected->other_vertices;
    // PERF-GT7-768: with only other vertex buffers or tables, the pictures of the draw before are this one's.
    static const bool keeps_pictures = [] {
        const char* env = std::getenv("SHADGT_REPEAT_PICTURES");
        return !(env && env[0] == '0');
    }();
    const bool other_pictures = other_textures && (selected->other_pictures || !keeps_pictures);
    static thread_local VertexIndexState indices; // its index half only, but for other vertex buffers
    DropDuePerFrameRegions();
    const auto taken_in = regions_taken_in;
    std::optional<IndirectBuffers> arguments; // PERF-GT7-761: looked up before the buffers, as the full way does
    if (indirect) arguments = ResolveIndirect(*indirect, is_indexed);
    DrawBindings& before = *last.bindings;
    DrawBindings& b = NextBindings();
    b.Clear();
    b.push = before.push;
    repeating = &last;
    for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
        const Shader::Info* const stage = stages[i];
        if (!stage) continue;
        last.stage_flat = selected->stages[i].flattened.data();
        auto binding = PlanStageResourceBindings(*stage, Shader::Backend::StageStart(u32(stage->sw_stage)), false).buffers;
        BindBuffers(*stage, regs, false, binding, b);
    }
    repeating = nullptr;
    const size_t buffers = b.writes.size();
    if (other_pictures && !b.failed) {
        for (u32 i = 0; i < Shader::MaxStageTypes; ++i) {
            const Shader::Info* const stage = stages[i];
            if (!stage) continue;
            auto binding = PlanStageResourceBindings(*stage, Shader::Backend::StageStart(u32(stage->sw_stage)), false).textures;
            BindTextures(*stage, regs, binding, b);
        }
    }
    const VertexRecord* vertex_record = nullptr; // PERF-GT7-907: brings its indices too
    const bool recordable = other_vertices && !indirect && !pipeline->LdsEmulation();
    if (recordable && !b.failed) vertex_record = FindVertexRecord(*pipeline, regs, is_indexed, index_offset, indices);
    if (other_vertices && !b.failed && !vertex_record) {
        indices.attributes.clear();
        indices.input_bindings.clear();
        indices.buffers.clear();
        indices.offsets.clear();
        indices.sizes.clear();
        indices.strides.clear();
        indices.index_buffer = vk::Buffer{};
        ResolveVertexBuffers(*pipeline, regs, indices, recordable ? RawVertexSharps() : nullptr);
    }
    const bool makes_record = recordable && !b.failed && !vertex_record && RawVertexSharps() != nullptr;
    const bool indices_found = !(other_indices || makes_record) || b.failed || vertex_record ||
                               ResolveIndices(regs, is_indexed, index_offset, false, indices);
    if (makes_record && indices_found) MakeVertexRecord(*pipeline, indices);
    bool good = !b.failed && indices_found && !b.writes_buffers && b.gpu_writes.empty() && !b.region_writeback &&
                taken_in == regions_taken_in && before.writes.size() >= buffers &&
                b.buffers.size() == before.buffers.size() && last.list == s.list && s.rendering &&
                last.recording_serial == s.resource_recording_serial && last.generation == ReuseGeneration();
    // PERF-GT7-761: numbers a dispatch of this list wrote want a barrier first; asked last, a lookup above may have written.
    if (indirect && (!arguments || s.buffers_written)) good = false;
    if (good && other_pictures) {
        // The full way for a picture this list wrote, one to be uploaded, a target.
        good = b.stored.empty() && b.writes.size() == before.writes.size() && !device->PendingImageInit() &&
               !registry->HasPendingUploads() && !NeedsBarrierFor(b);
        for (const auto* const entry : b.sampled) {
            if (!good) break;
            good = entry && !(entry->from_cpu && registry->UploadDue(*entry)) &&
                   std::ranges::find(last.targets, entry) == last.targets.end();
        }
        if (good) {
            NoteSkippedReads(b, stages[u32(Shader::SwStage::Fragment)]);
            for (const auto* const entry : b.sampled) s.read.Add(entry, s.hud);
        }
    } else if (good) {
        b.images.assign(before.images.begin(), before.images.end());
        for (size_t i = buffers; i < before.writes.size(); ++i) {
            const auto& from = before.writes[i];
            if (!from.pImageInfo || from.pNext) {
                good = false;
                break;
            }
            b.writes.emplace_back(from).pImageInfo = b.images.data() + (from.pImageInfo - before.images.data()); // PERF-GT7-716
            b.write_sets.push_back(before.write_sets[i]);
        }
        b.sampled.assign(before.sampled.begin(), before.sampled.end());
        // PERF-GT7-768: as BindTextures would find them: a picture with work due goes the full way.
        const auto twin_newer = [&](const Native::ImageEntry& entry) {
            if (!entry.possible_depth_twin.load(std::memory_order_acquire)) return false;
            if (entry.twin_generation != registry->Generation()) return true; // not known
            return entry.twin_seen && entry.twin_seen->write_version.load(std::memory_order_relaxed) >
                                          entry.write_version.load(std::memory_order_relaxed);
        };
        for (const auto* const entry : b.sampled) {
            if (!good || !other_textures) break;
            good = entry && entry->rewrite == Native::ImageEntry::Rewrite::None && !entry->stencil_clear_pending &&
                   !entry->sources_dirty.load(std::memory_order_relaxed) &&
                   (entry->from_cpu ? !entry->needs_upload.load(std::memory_order_acquire)
                                    : !twin_newer(*entry));
        }
    }
    if (!good || (DrawRepeatMode() == 2)) {
        if (good) {
            g_repeat_check.waiting = true;
            g_repeat_check.buffers.assign(b.buffers.begin(), b.buffers.end());
            g_repeat_check.images.assign(b.images.begin(), b.images.end());
            g_repeat_check.sampled.assign(b.sampled.begin(), b.sampled.end());
            g_repeat_check.push = b.push;
            g_repeat_check.writes = b.writes.size();
            if (arguments) {
                g_repeat_check.args = arguments->args, g_repeat_check.args_offset = arguments->args_offset;
                g_repeat_check.count = arguments->count, g_repeat_check.count_offset = arguments->count_offset;
                g_repeat_check.max_count = arguments->max_count;
            }
        }
        r.InstallDrawStages(pipeline, selected->stages, true); // as they were
        REPEAT_END(good ? Done : BindFailed);
        return false;
    }
    if (indirect) {
        const auto* const vs = stages[u32(Shader::SwStage::Vertex)];
        CardWrites::NoteDraw(frame, vs ? vs->pgm_hash : 0, indirect->address, r.scheduler.CurrentTick()); // DIAG-GT7-458
#ifdef RYGT_VR_DEV
        static const bool cull_watch = std::getenv("RYGT_CULL_WATCH") != nullptr; // DIAG-GT7-457
        if (cull_watch && vs && !CullWatch::Draw(indirect->address, arguments->args, arguments->args_offset, vs->pgm_hash, frame)) {
            ++stats.skipped; // the card would be lost
            last.pipeline = nullptr;
            return true;
        }
#endif
        ++stats.indirect_draws;
    }
    struct RingHold {
        CommandRing* ring;
        explicit RingHold(CommandRing* ring_) : ring{ring_} {
            if (ring) ring->Hold();
        }
        ~RingHold() {
            if (ring) ring->Release();
        }
        RingHold(const RingHold&) = delete;
        RingHold& operator=(const RingHold&) = delete;
    } ring_hold{r.scheduler.CommandThreadRing()};
    binding_prepared = nullptr;
    PushBindings(*pipeline, vk::PipelineBindPoint::eGraphics, b);
    if (last.moved_viewports) {
        s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(last.viewports.size()), last.viewports.data()));
    }
    if (other_vertices) {
        if (!other_indices) indices.index_buffer = vk::Buffer{}; // stays bound
        if (vertex_record) BindVertexRecord(*vertex_record, indices);
        else RecordVertexIndex(indices);
    }
    if (other_indices) {
        if (is_indexed && (s.index_buffer != indices.index_buffer || s.index_offset != indices.index_offset ||
                           s.index_type != indices.index_type)) {
            CmdBuf{s.cmd}.bindIndexBuffer(indices.index_buffer, indices.index_offset, indices.index_type);
            s.index_buffer = indices.index_buffer;
            s.index_offset = indices.index_offset;
            s.index_type = indices.index_type;
        }
        last.index_base = index_base;
        last.num_indices = regs.num_indices;
        last.index_offset = index_offset;
    }
    if (indirect) {
        const OcclusionScope occlusion_scope{*this, regs};
        RecordIndirect(*indirect, *arguments, is_indexed);
        last.numbers = nullptr;
    } else {
        const auto [vertex_offset, instance_offset] =
            DrawOffsets(regs, pipeline->GetStage(Shader::SwStage::Vertex), pipeline->GetFetchShader());
        const CmdBuf cmdbuf{s.cmd};
        const OcclusionScope occlusion_scope{*this, regs};
        last.numbers = cmdbuf.drawKept({regs.num_indices, regs.num_instances.NumInstances(), instance_offset, s32(vertex_offset), is_indexed}, last.numbers_at);
        if (!OcclusionIdle() || !pipeline->JoinsEyes()) last.numbers = nullptr;
        if (last.numbers) s.cmd.Ring()->ExpectMore();
    }
    if (last.moved_viewports) {
        s.cmd.setViewportWithCount(
            vk::ArrayProxy<const vk::Viewport>(u32(last.own_viewports.size()), last.own_viewports.data()));
    }
    if (GpuSegment* seg = GpuSeg()) ++seg->draws;
    NATIVE_DIAGNOSTIC(++stats.draws);
    ++s.commands;
    last.bindings = &b;
    last.job = r.Rec().job;
    last.recording_serial = s.resource_recording_serial;
    REPEAT_END(Done);
    ChunkFlushCheck();
    Report();
    return true;
}

void NativeRenderer::CheckRepeat(const DrawBindings& b, const IndirectBuffers* arguments) {
    auto& check = g_repeat_check;
    check.waiting = false;
    static u64 checked = 0, wrong = 0;
    const auto uploaded = [&](vk::Buffer buffer) {
        return std::ranges::any_of(Ctx().stream.chunks, [&](const auto& chunk) {
            return vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())} == buffer;
        });
    };
    bool same = check.buffers.size() == b.buffers.size() && check.images.size() == b.images.size() &&
                check.writes == b.writes.size() && std::memcmp(&check.push, &b.push, sizeof(b.push)) == 0;
    int at = -1;
    for (size_t i = 0; same && i < b.buffers.size(); ++i) {
        const auto &x = check.buffers[i], &y = b.buffers[i];
        const bool copies = uploaded(x.buffer) && uploaded(y.buffer);
        same = copies ? x.range == y.range : x == y;
        if (!same) at = int(i);
    }
    for (size_t i = 0; same && i < b.images.size(); ++i) {
        same = check.images[i] == b.images[i];
        if (!same) at = int(1000 + i);
    }
    if (same && !std::ranges::equal(check.sampled, b.sampled)) { // PERF-GT7-768
        same = false;
        at = 3000;
    }
    static u64 with_arguments = 0;
    if (same && arguments) { // PERF-GT7-761
        ++with_arguments;
        same = check.args == arguments->args && check.args_offset == arguments->args_offset && check.count == arguments->count &&
               check.count_offset == arguments->count_offset && check.max_count == arguments->max_count;
        if (!same) at = 2000;
    }
    static u64 staged = 0, staged_wrong = 0; // PERF-GT7-879: with a geometry or hull shader
    if (const auto& stages = r.liverpool->DrawRegs().stage_enable; stages.gs_en || stages.hs_en) {
        ++staged, staged_wrong += !same;
        if (staged % 20000 == 0) {
            std::fprintf(stderr, "[vr] draw repeat check: %llu with a geometry or hull shader, %llu of them differ\n",
                         (unsigned long long)staged, (unsigned long long)staged_wrong);
        }
    }
    ++checked;
    if (!same && wrong++ < 40) {
        std::fprintf(stderr, "[vr] draw repeat check: differs at %d (buffers %zu/%zu images %zu/%zu writes %zu/%zu push %d)\n", at,
                     check.buffers.size(), b.buffers.size(), check.images.size(), b.images.size(), check.writes,
                     b.writes.size(), std::memcmp(&check.push, &b.push, sizeof(b.push)));
    }
    if (checked % 100000 == 0) {
        std::fprintf(stderr, "[vr] draw repeat check: %llu checked (%llu indirect), %llu differ\n", (unsigned long long)checked,
                     (unsigned long long)with_arguments, (unsigned long long)wrong);
    }
}

void NativeRenderer::Draw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect,
                          bool world_hud) {
    if (Ctx().side.open) [[unlikely]] {
        std::scoped_lock lock{mutex};
        MainJob(0); // PERF-SGT-496: the open list goes out before the first draw after its jobs
    }
    bool use_game_taa = false;
    RecordDraw(is_indexed, index_offset, indirect, world_hud, use_game_taa);
    if (use_game_taa) {
        // Record the original composition through the usual display/ultrawide routing.
        RecordDraw(is_indexed, index_offset, indirect, world_hud, use_game_taa);
    }
}

void NativeRenderer::RecordDraw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect,
                                bool world_hud, bool& use_game_taa) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::DrawTotal}; // DIAG-SGT-023
    GpuMarkers::ResetInputs(); // DIAG-SGT-474
    YieldToMappingChanges(); // PERF-GTS-368
    std::scoped_lock lock{mutex};
    struct DrawTimer { // FEAT-SGT-085: all of a draw, for the report
        const u64 from = Native::MemoCountsOn() ? __rdtsc() : 0;
        ~DrawTimer() {
            if (!from) return;
            const u64 ticks = __rdtsc() - from;
            Native::MemoCount(Native::MemoDrawTicks, ticks);
            Native::MemoCount(Native::MemoDraws);
            Native::t_draw_ticks.ticks += ticks; // FEAT-SGT-091
            ++Native::t_draw_ticks.draws;
        }
    } draw_timer;
    // FEAT-SGT-088: one draw in eight has the parts of its set-up timed, others in each frame.
    if (Ctx().setup_frame != frame) {
        Ctx().setup_frame = frame;
        Ctx().setup_draws = u32(frame);
    }
    Ctx().setup_timed = Native::MemoCountsOn() && (++Ctx().setup_draws & 7) == 0;
    const bool after_plain = std::exchange(Ctx().last_draw.plain, false); // FEAT-SGT-095
    if (Ctx().setup_timed) Native::MemoCount(Native::MemoSetupTimed);
    EnsureAheadArena(); // PERF-GTS-377
    struct StreamUnwindGuard {
        NativeRenderer& renderer;
        const bool armed=ParallelRecordingRequested(); // PERF-GT7-715
        int exceptions=armed ? std::uncaught_exceptions() : 0;
        ~StreamUnwindGuard() noexcept {
            if(armed && std::uncaught_exceptions()>exceptions) {
                if(auto* runtime=FindParallelRuntime(&renderer);runtime && runtime->draw_stream)
                    renderer.EndRendering();
            }
        }
    } stream_unwind_guard{*this};
    if (ParallelRecordingRequested() && !parallel_sidecar_init_failed.load(std::memory_order_relaxed) && RytyGtsInRace() && !r.instance.IsIntel() && !FindParallelRuntime(this)) {
        try {
            auto sidecar=std::make_unique<ParallelRuntime>();
            sidecar->ahead_context=FindAheadBlocking(this);
            if(PreparedSampledProofRequested()) {
                sidecar->prepared_proof_context=prepared_proof_contexts.FindBlocking(this);
            }
#if !defined(NDEBUG)
            if(const char* path=std::getenv("SHADGT_PARALLEL_MODE_FILE");path && *path) {
                const char* initial=std::getenv("SHADGT_PARALLEL_INITIAL_MODE");
                const bool enabled=Native::Parallel::InitialMode(path,initial);
                sidecar->applied_mode=Native::Parallel::AppliedMode(enabled);
                sidecar->mode_controller=std::make_unique<Native::Parallel::ModeController>(std::filesystem::path(path),enabled);
            }
            if(const char* path=std::getenv("SHADGT_PARALLEL_VIEW_MODE_FILE");path && *path)
                sidecar->view_mode_controller=std::make_unique<Native::Parallel::ModeController>(std::filesystem::path(path),sidecar->view_applied_mode.Enabled());
#endif
            // Worker count configurable via SHADGT_PARALLEL_WORKERS (default 2, range 1-8)
            int worker_count = 2;
            if (const char* env = std::getenv("SHADGT_PARALLEL_WORKERS")) {
                worker_count = std::clamp(std::atoi(env), 1, 8);
            }
            // CPU affinity masks configurable via SHADGT_PARALLEL_AFFINITY (comma-separated hex masks, e.g., "0x400,0x1000" for CPUs 10,12)
            using AffinityMask = Native::Parallel::AffinityMask;
            std::vector<AffinityMask> worker_affinity_masks;
            bool affinity_parse_failed = false;
            if (const char* env = std::getenv("SHADGT_PARALLEL_AFFINITY")) {
                std::string affinity_str(env);
                // Check for trailing comma (trailing empty entry)
                if (!affinity_str.empty() && affinity_str.back() == ',') {
                    LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: trailing comma (empty entry); ignoring all affinity settings");
                    affinity_parse_failed = true;
                }
                size_t start = 0;
                while (start < affinity_str.size() && !affinity_parse_failed) {
                    size_t end = affinity_str.find(',', start);
                    if (end == std::string::npos) end = affinity_str.size();
                    std::string mask_str = affinity_str.substr(start, end - start);
                    // Trim whitespace
                    size_t mask_start = mask_str.find_first_not_of(" \t");
                    size_t mask_end = mask_str.find_last_not_of(" \t");
                    if (mask_start == std::string::npos || mask_end == std::string::npos) {
                        LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: empty mask entry at position {}", worker_affinity_masks.size());
                        affinity_parse_failed = true;
                        break;
                    }
                    mask_str = mask_str.substr(mask_start, mask_end - mask_start + 1);
                    // Reject negative masks (e.g., "-1")
                    if (!mask_str.empty() && mask_str[0] == '-') {
                        LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: negative mask '{}' not allowed", mask_str);
                        affinity_parse_failed = true;
                        break;
                    }
                    char* endptr = nullptr;
                    errno = 0;
                    unsigned long long mask_val = std::strtoull(mask_str.c_str(), &endptr, 0);
                    if (endptr != mask_str.c_str() + mask_str.size()) {
                        LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: invalid mask '{}' (trailing characters)", mask_str);
                        affinity_parse_failed = true;
                        break;
                    } else if (errno == ERANGE || mask_val == 0) {
                        LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: invalid mask '{}' (out of range or zero)", mask_str);
                        affinity_parse_failed = true;
                        break;
                    } else {
                        worker_affinity_masks.push_back(static_cast<AffinityMask>(mask_val));
                    }
                    start = end + 1;
                }
            }
            if (affinity_parse_failed) {
                LOG_ERROR(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY: parsing failed; ignoring all affinity settings");
                worker_affinity_masks.clear();
            } else if (!worker_affinity_masks.empty() && worker_affinity_masks.size() != static_cast<size_t>(worker_count)) {
                LOG_WARNING(Render_Vulkan, "SHADGT_PARALLEL_AFFINITY mask count ({}) does not match worker count ({}); ignoring affinity",
                    worker_affinity_masks.size(), worker_count);
                worker_affinity_masks.clear();
            }
            // PERF-GTS-400: 256 nodes and 256 MB of packets in flight (64 and 64 MB). A pass and the
            // recorder's list before it stay charged until the GPU ran them; with the lists longer
            // (PERF-GTS-397) and the ring on (399) the 64 MB were full most of the time, and a
            // third of the passes (10,824 of 33,035 in 10 s at Tokyo) were refused and recorded
            // by the recorder itself.
            sidecar->coordinator=std::make_unique<Native::Parallel::PassCoordinator>(*device,r.instance,*timeline,worker_count,32,256*1024*1024,256,worker_affinity_masks);
            if(ParallelRingOn())sidecar->coordinator->acquire_replacement=[this]{return AcquireReplacementList();}; // PERF-GTS-399
#if !defined(NDEBUG)
            if(const char* path=std::getenv("SHADGT_PARALLEL_TRANSFER_MODE_FILE");path && *path)
                sidecar->transfer_mode_controller=std::make_unique<Native::Parallel::ModeController>(std::filesystem::path(path),sidecar->transfer_applied_mode.Enabled());
#endif
            std::lock_guard sidecar_lock(parallel_sidecars_mutex);
            auto [where,inserted]=parallel_sidecars.emplace(this,std::move(sidecar));
            if(inserted && where->second->prepared_proof_context)where->second->prepared_proof_context->SetMode(where->second->applied_mode.Enabled());
            if(inserted && where->second->ahead_context) {
                std::scoped_lock ahead_lock{ahead_context_mutex};
                if(!where->second->ahead_context->closing.load(std::memory_order_acquire))
                    SetAheadMode(*where->second->ahead_context,where->second->applied_mode.Enabled());
            }
            parallel_sidecars_generation.fetch_add(1,std::memory_order_release);
        } catch(const std::exception&) {parallel_sidecar_init_failed.store(true,std::memory_order_relaxed);LOG_WARNING(Render_Vulkan,"PARALLEL-RECORD: initialization failed, using serial recorder");}
    }
    // DLSS-GT7-001: a draw into a display buffer may join the open batch of HUD draws (Begin).
    struct DisplayDraw {
        bool& flag;
        ~DisplayDraw() {
            flag = false;
        }
    } display_draw{temporal.display_draw_now};
    if (Gt7TemporalRequested()) { // (a static: nothing a draw without the prototype)
        const auto& cb0 = r.liverpool->DrawRegs().color_buffers[0];
        temporal.display_draw_now = cb0 && IsDisplayAddress(cb0.Address());
    }
    AmdGpu::RecorderParts::Scope recorder_part{AmdGpu::RecorderParts::Part::Draws}; // DIAG-GT7-005
#if !defined(NDEBUG)
    const auto start = std::chrono::steady_clock::now();
    t_timed = r.FrameDumpCollecting() || (++timing_tick & 15) == 0; // F8: every draw
    SceneTrace::CpuScope scene_trace{r.FrameDumpCollecting(),frame,"draw",stats.phase_ns,stats.record_ns,
                                    &stats_reset_generation};
    if (SceneTrace::Id()) r.FrameDumpEvent(fmt::format("scene-pass id={} kind=draw indexed={} index_offset={}", SceneTrace::Id(),is_indexed,index_offset));
    NATIVE_DIAGNOSTIC(stats.timed_draws += t_timed ? 1 : 0);
    struct Timed {
        std::chrono::steady_clock::time_point start;
        Stats& stats;
        bool sampled;
        std::array<u64, 8> phase_before{};
        std::array<u64, 8> record_before{};
        Timed(std::chrono::steady_clock::time_point start_, Stats& stats_)
            : start{start_}, stats{stats_}, sampled{t_timed} {
            if (sampled) {
                phase_before = stats.phase_ns;
                record_before = stats.record_ns;
            }
        }
        ~Timed() {
            const u64 elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count();
            NATIVE_DIAGNOSTIC(stats.draw_ns += elapsed);
            if (!sampled || elapsed < 1'000'000) {
                return;
            }
            static thread_local auto next_report = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (now < next_report) {
                return;
            }
            next_report = now + std::chrono::milliseconds{100};
            // Report() may reset the interval counters at the end of this draw.
            for (size_t i = 0; i < phase_before.size(); ++i) {
                if (stats.phase_ns[i] < phase_before[i] ||
                    stats.record_ns[i] < record_before[i]) {
                    return;
                }
            }
            std::array<double, 8> phases{}, parts{};
            for (size_t i = 0; i < phases.size(); ++i) {
                phases[i] = (stats.phase_ns[i] - phase_before[i]) / 1e6;
                parts[i] = (stats.record_ns[i] - record_before[i]) / 1e6;
            }
            LOG_WARNING(Render_Vulkan,
                "NAT: slow sampled draw {:.2f} ms; pipeline/targets/buffers/textures/sources/vertices/prepare/record "
                "{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}; "
                "record barrier/begin/dynamic/vertex/pipeline/bindings/draw/notes "
                "{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}/{:.2f}",
                elapsed / 1e6, phases[0], phases[1], phases[2], phases[3], phases[4],
                phases[5], phases[6], phases[7], parts[0], parts[1], parts[2], parts[3],
                parts[4], parts[5], parts[6], parts[7]);
        }
    } timed{start, stats};

#endif
    r.scheduler.PopPendingOperations();
#ifdef RYGT_VR_DEV
    SCOPE_EXIT { // DIAG-GT7-402
        if (AmdGpu::g_job_kind == 0) AmdGpu::g_job_kind = 1;
        AmdGpu::g_job_width = Ctx().stream.render.width;
        AmdGpu::g_job_height = Ctx().stream.render.height;
    };
    if (AmdGpu::g_anew.what != 0) { // DIAG-GT7-878
        AmdGpu::g_anew.indexed = is_indexed;
        if (const auto* const chosen = r.Rec().selected_pipeline; chosen && !chosen->is_compute && chosen->pipeline) {
            const auto& stages = chosen->pipeline->CanonicalStages(); // the draw's own are not installed yet
            AmdGpu::g_anew.lds = chosen->pipeline->LdsEmulation() != 0;
            for (u32 i = 0; i < AmdGpu::g_anew.programs.size(); ++i) {
                AmdGpu::g_anew.programs[i] = stages[i] ? stages[i]->pgm_hash : 0;
            }
        }
    }
#endif
    if (!world_hud && r.Rec().same_registers && RepeatDraw(is_indexed, index_offset, indirect)) {
#ifdef RYGT_VR_DEV
        AmdGpu::g_job_kind = 2;
#endif
        return; // PERF-GT7-384
    }
    repeated.pipeline = nullptr;
    bool plain_draw = false;
    CmdBuf::DrawNumbers* kept_numbers = nullptr; // PERF-GT7-714
    u64 kept_numbers_at = 0;
    // NAT-161: an indirect draw that returns before its draw command is counted as skipped.
    struct IndirectSkip {
        u64* skipped;
        ~IndirectSkip() {
            if (skipped) {
                ++*skipped;
            }
        }
    } indirect_skip{indirect ? &stats.indirect_skipped : nullptr};
    const auto& regs = r.liverpool->DrawRegs();
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    if (WriteHistoryOn()) {
        // DIAG-189 (diagnosis): every draw's targets as it comes in, drawn or skipped later
        // (the filter in the program field: 0 draw, 1 fast clear eliminate, 2 FMASK decompress,
        // 3 resolve, 4 no primitive, 5 depth copy).
        const u64 filter = u64(Classify(regs));
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
            const auto& col_buf = regs.color_buffers[i];
            if (col_buf && col_buf.Address() != 0) {
                NoteHistory(col_buf.Address(), u64(col_buf.GetColorSliceSize()) * col_buf.NumSlices(),
                            13, filter | (u64(i) << 8));
            }
        }
        if (regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteAddress() != 0) {
            NoteHistory(regs.depth_buffer.DepthWriteAddress(),
                        regs.depth_buffer.GetDepthSliceSize(), 14, filter);
        }
    }
#endif
    switch (Classify(regs)) {
    case Filter::EliminateFastClear: {
        // Fast-cleared tiles get the clear colour now when nothing drew into the target since
        // its CMASK was cleared (otherwise the pass that drew started with the clear).
        const auto& col_buf = regs.color_buffers[0];
        if (UiHires::Enabled() && UiHires::KnownAddress(col_buf.Address())) {
            ResolveUiDisplay(col_buf.Address(), false);
        }
        if (col_buf && col_buf.info.fast_clear && cleared_meta.erase(col_buf.CmaskAddress())) {
            const VideoCore::TextureCache::ImageDesc desc{col_buf, r.liverpool->DrawCbExtent(0)};
            if (Native::ImageEntry* entry = registry->Find(desc.info, true, frame)) {
                Stream& s = Begin();
                ApplyRewrite(*entry); // NAT-122
                PrepareImages();
                GlobalBarrier();
                const vk::ImageSubresourceRange range{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = desc.view_info.range.base.layer,
                    .layerCount = desc.view_info.range.extent.layers,
                };
                CmdBuf{s.cmd}.clearColorImage(
                    vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
                    vk::ImageLayout::eGeneral, LiverpoolToVK::ColorBufferClearValue(col_buf).color,
                    range);
                Written(entry);
                s.buffers_written = true; // the next work waits for the clear
                ++s.commands;
            }
        }
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    case Filter::FmaskDecompress:
    case Filter::NoPrimitive:
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    case Filter::Resolve:
        ResolveDraw(regs);
        return;
    case Filter::Copy: {
        static std::atomic<u32> logged{};
        if (Sample(logged)) {
            LOG_WARNING(Render_Vulkan, "NAT-102: depth/stencil copy draw skipped");
        }
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    case Filter::Draw:
        break;
    }

    const bool quad_list = regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
    // NAT-161: an indirect draw's vertex count is in GPU memory, so its quads are drawn through
    // the tessellation helpers (as the old path's DrawIndirect does).
    bool quad_triangles = quad_list && !indirect && Common::PerfFeatureEnabled(28) &&
                          u64(regs.num_indices) / 4 * 6 * sizeof(u32) <= MaxQuadIndexBytes;
    // OPT-010: the draw a game job thread prepared, if any (job threads prepare direct draws).
    static constinit Common::ReadOnce<bool> prepare_once;
    const bool prepare = prepare_once([&] { return PrepareEnabled(); });
    PreparedDraw* prepared = nullptr;
    if (prepare && !indirect && !r.FrameDumpCollecting() && PrepareScope()) { // NAT-161: direct draws only
        prepared = TakePrepared(Rasterizer::t_draw_packet);
        // FIX-GTS-492: a prepared draw kept under this packet's address but made for another
        // draw (other programs, or the same ones with other user data: its own frame's tables)
        // is never installed. A cold GT Sport race lost the GPU device on a tessellated pipeline
        // taken that way for a plain draw. The draw goes the ordinary way.
        if (prepared && PreparedLifetimeOn() && !PreparedIsForDraw(*prepared, regs)) {
            prepared_mismatched.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u32> logged{};
            if (const u32 n = ++logged; n <= 8 || n % 10000 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-GTS-492: a prepared draw at {} was made for another draw "
                            "(other programs or other user data): dropped ({} times)",
                            fmt::ptr(Rasterizer::t_draw_packet), n);
            }
            FreePrepared(prepared);
            prepared = nullptr;
        }
        NATIVE_DIAGNOSTIC(stats.prepared_missing += prepared ? 0 : 1);
        Native::OrderedTiming::NotePrepared(prepared ? Native::OrderedTiming::PreparedFound
                                                     : Native::OrderedTiming::PreparedMissing);
    }
    // DIAG-SGT-085: the draw's identity tag, for the tables' verify phase.
    u64 changed_tag = 0;
    if (Native::g_direct_tables_verify.load(std::memory_order_relaxed)) {
        if (const auto* selection = r.Rec().selected_pipeline) changed_tag = selection->seen_tag;
    }
    // FEAT-SGT-083 (M2): the draw's identity tag, for its retained draw (plain direct draws).
    static const bool retained_on = RetainedDrawsOn();
    u64 retained_tag = 0;
    bool retained_verify = false;
    if (retained_on && !prepared && !indirect && !quad_list && !world_hud && !use_game_taa && !binder &&
        !r.FrameDumpCollecting()) {
        const auto* selection = r.Rec().selected_pipeline;
        retained_tag = selection && !selection->is_quad_list && !selection->indirect ? selection->seen_tag : 0;
        static const bool verify_env = [] {
            const char* env = std::getenv("SHADGT_RETAINED_VERIFY");
            return env && env[0] == '1';
        }();
        retained_verify = retained_tag && (verify_env || selection->retained_verify);
        retained.counts[9] += retained_tag == 0;
    }
    if (!late_bound_done.empty()) { // PERF-GTS-398
        for (PreparedDraw* done : late_bound_done) FreePrepared(done);
        late_bound_done.clear();
    }
    if (!binder_held.empty()) {
        ReleaseBinderHeld(); // FEAT-SGT-022
    }
    struct GiveBack {
        NativeRenderer& n;
        PreparedDraw* p;
        ~GiveBack() {
            n.binding_prepared = nullptr; // FEAT-SGT-022
            n.binding_retained = nullptr; // FEAT-SGT-083
            n.binding_retained_verify = false;
            n.binding_retained_m3 = false;
            if (p) {
                n.FreePrepared(p);
            }
        }
    } give_back{*this, prepared};
    // OPT-012: when the command thread didn't select (it saw the prepared draw), the job
    // thread's selection is installed and trusted.
    bool trusted = false;
    std::shared_ptr<const void> pipeline_owner;
    // NAT-161: as the old path's DrawIndirect: the vertex shader reads the base vertex and
    // first instance the CP would write into its user data SGPRs from the BaseVertex and
    // BaseInstance built-ins, i.e. from the draw's arguments.
    const DrawIndirectParams params =
        indirect ? DrawIndirectParams{
                       .vertex_sgpr_offset = indirect->vertex_sgpr_offset,
                       .instance_sgpr_offset = indirect->instance_sgpr_offset,
                       .tessellate_quads = true,
                       .is_indirect = true, // FIX-192
                   }
                 : DrawIndirectParams{
                       .vertex_sgpr_offset = 0,
                       .instance_sgpr_offset = 0,
                       .tessellate_quads = quad_list && !quad_triangles,
                   };
    const GraphicsPipeline* pipeline = [&]() -> const GraphicsPipeline* {
        PhaseClock clock{stats.phase_ns[0]};
        if (prepared && !quad_list && r.Rec().selected_pipeline == nullptr && prepared->pipeline &&
            PipelineOwnerMatches(prepared->pipeline, prepared->pipeline_keepalive)) {
            if (const GraphicsPipeline* installed = InstallPrepared(*prepared)) {
                pipeline_owner = prepared->pipeline_keepalive;
                trusted = true;
                return installed;
            }
        }
        return r.AcquireGraphicsPipeline(params, !indirect && !quad_list, &pipeline_owner);
    }();
#ifndef NDEBUG // PERF-SGT-025: a lock and a key search per draw in Pro mode, for log lines
    NoteSampleLocations(regs); // DIAG-GTS-507
    NoteCheckerboardDraw(regs, frame); // DIAG-GTS-509
#endif
    // PERF-GTS-493: in a race (from its countdown with GAME-006) no one-off draw waits (FIX-198,
    // FIX-GT7-121/135/153): looked up again without waiting, skipped if not ready, and watched.
    const bool one_off = !pipeline && DrawMustNotSkip(regs);
    const bool must_wait = one_off && !PipelineCache::RaceNeverWaits();
    // FIX-GT7-121: a picture known to be sampled before any redraw waits whatever the budget.
    // FIX-GT7-135: so does a never-drawn level of a texture, out of play.
    // FIX-GT7-153: and a draw into a circuit's shadow map at its first drawing, or out of play.
    // FIX-SGT-307: and a colour target no picture has at all, out of play (see DrawMustNotSkip).
    const bool in_play = g_game_in_play.load(std::memory_order_relaxed);
    const bool kept_shadow_wait =
        must_wait && one_off_kept_shadow && (one_off_kept_shadow_first || !in_play);
    const bool harmful_wait =
        must_wait && (one_off_photo_output || OneOffKnownHarmful() || kept_shadow_wait ||
                      one_off_never_drawn ||
                      (one_off_texture_level && !in_play));
    if (must_wait && (harmful_wait || OneOffBudgetLeft())) {
        // FIX-198: drawn once its pipeline is built (see DrawMustNotSkip).
        PhaseClock clock{stats.phase_ns[0]};
        const auto wait_start = std::chrono::steady_clock::now();
        pipeline = r.AcquireGraphicsPipelineWaiting(
            params,
            harmful_wait ? std::chrono::steady_clock::time_point::max() : OneOffDeadline(),
            &pipeline_owner); // FIX-GT7-109, FIX-GT7-121
        one_off_wait_ns_frame += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - wait_start)
                                         .count()); // FIX-GT7-102
        if (pipeline) {
            ++stats.one_off_waits;
            stats.one_off_harmful_waits += harmful_wait && !one_off_kept_shadow ? 1 : 0;
            if (one_off_kept_shadow) {
                // FIX-GT7-153: its own count; a line for the first waits of 1 ms or more.
                const u64 waited_ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - wait_start)
                                              .count());
                ++stats.kept_shadow_waits;
                stats.kept_shadow_wait_ns += waited_ns;
                stats.kept_shadow_wait_max_ns = std::max(stats.kept_shadow_wait_max_ns, waited_ns);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                static std::atomic<u32> kept_logged{};
                if (waited_ns >= 1000000) {
                    if (const u32 n = kept_logged++; n < 64 || n % 500 == 0) {
                        const auto& db = regs.depth_buffer;
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-GT7-153: a draw into the shadow map at {:#x} ({}x{}, "
                                    "16-bit) waited {:.1f} ms for its pipeline ({}, frame {})",
                                    db.DepthAddress(), db.Pitch(), db.Height(), waited_ns / 1e6,
                                    kept_shadow_wait ? "no deadline" : "the frame's budget", frame);
                    }
                }
#endif
            }
            WatchOneOffs(regs, false); // DIAG-GT7-008, PERF-GT7-023
        } else {
            ++stats.one_off_budget_skips; // FIX-GT7-109: not ready within the play budget
            stats.kept_shadow_skips += one_off_kept_shadow ? 1 : 0; // FIX-GT7-153: a redraw in play
            WatchOneOffs(regs, true);
        }
    } else if (must_wait) {
        // FIX-GT7-102: this frame already waited its budget for one-off pipelines: skipped as
        // other draws are, and watched as a skip (it never makes its kind safe).
        ++stats.one_off_budget_skips;
        stats.kept_shadow_skips += one_off_kept_shadow ? 1 : 0; // FIX-GT7-153: a redraw in play
        WatchOneOffs(regs, true);
    } else if (one_off) {
        // PERF-GTS-493: the recorder's own lookup, not the command thread's selection (which said
        // "no pipeline"): it starts the pipeline's build, or installs it once built, and skips
        // otherwise, as for any draw in a race. Left to the selection only, some of GT7's one-off
        // pictures were never looked up again and stayed missing for the whole race (their skips
        // kept growing with the compile queue empty).
        pipeline = r.AcquireGraphicsPipeline(params, false, &pipeline_owner);
        if (pipeline) {
            WatchOneOffs(regs, false);
        } else {
            ++stats.one_off_race_skips;
            stats.kept_shadow_skips += one_off_kept_shadow ? 1 : 0;
#ifdef SHADGT_DIAGNOSTICS
            NoteRaceMissing(regs); // for the end-of-race report (diagnostics builds only)
#endif
            WatchOneOffs(regs, true);
        }
    } else if (!pipeline && !one_off_hits.empty()) {
        // PERF-GT7-023: one-off pictures of kinds that no longer wait only: skipped as other
        // draws are, and still watched (one sampled before its redraw makes its kind wait again).
        ++stats.one_off_exempt;
        WatchOneOffs(regs, true);
    } else if (pipeline && OneOffDiagAll() && DrawMustNotSkip(regs)) {
        WatchOneOffs(regs, false); // DIAG-GT7-008: it would have waited
    }
    if (!pipeline) {
        if (one_off_observer) {
            const auto outputs = GetOneOffOutputs(regs);
            for (size_t i = 0; i < outputs.count; ++i) one_off_observer->Skipped(outputs.keys[i]);
        }
        if (occlusion) {
            occlusion->book.Uncounted(); // FIX-SGT-314: a guest query counting it is not known
        }
        NATIVE_DIAGNOSTIC(++stats.no_pipeline);
        RytyVr::Events::Note("draw left out", regs.vs_program.Address<u64>(), regs.ps_program.Address<u64>()); // DIAG-GT7-777
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
        if (r.FrameDumpActive() && r.FrameDumpCollecting()) {
            r.FrameDumpEvent(SkippedDrawText(regs)); // DIAG-SGT-313
        }
#endif
#ifndef NDEBUG
        if (GeometryTrace::current)
            GeometryTrace::Record("draw_no_pipeline", GeometryTrace::current);
#endif
        // FIX-GT7-131: a draw into a colour layout no picture has, skipped all the same (its
        // pipeline not ready within the frame's budget), leaves its target empty rather than
        // missing: a later read of that layout would otherwise read guest memory. At a Scapes
        // photo's first frames that was the scratch pool's other pictures (RGBA8 menu pictures read
        // as RGBA16F: huge values, NaN) and the photo's average kept them to the end.
        static const bool empty_target = [] {
            const char* env = std::getenv("SHADGT_NATIVE_ONE_OFF_LAYOUT");
            return !(env && env[0] == '0');
        }();
        // FIX-SGT-048: each existing picture the draw writes notes the skip; if one was read in a
        // frame whose draws into it were all skipped, the pipeline is looked up again below.
        const bool skipped_read_first = PipelineCache::SkippedReadFirst();
        bool promote = false;
        bool fresh_cleared = false; // FIX-SGT-307: a target with no picture at all, just cleared
        if ((empty_target || skipped_read_first) &&
            regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
            for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto& col_buf = regs.color_buffers[cb];
                if (!col_buf || regs.color_target_mask.GetMask(cb) == 0) {
                    continue;
                }
                const VideoCore::TextureCache::ImageDesc desc{col_buf,
                                                              r.liverpool->DrawCbExtent(cb)};
                const auto& info = desc.info;
                Native::ImageEntry* const existing =
                    info.num_samples != 1
                        ? nullptr
                        : registry->FindExisting(col_buf.Address(), [&](const Native::ImageEntry& e) {
                              return !e.from_cpu && e.image != nullptr &&
                                     e.info.pitch == info.pitch &&
                                     e.info.num_bits == info.num_bits &&
                                     e.info.tile_mode == info.tile_mode &&
                                     e.info.num_samples == info.num_samples;
                          });
                if (existing && skipped_read_first) {
                    existing->skipped_frame.store(frame, std::memory_order_relaxed);
                    promote |= existing->read_after_skip.load(std::memory_order_relaxed);
                }
                if (!empty_target || info.num_samples != 1 || existing) {
                    continue;
                }
                Native::ImageEntry* const made = registry->Find(info, true, frame);
                if (!made || made->write_version.load(std::memory_order_relaxed) != 0) {
                    continue;
                }
                made->needs_upload.store(false, std::memory_order_relaxed);
                made->force_upload.store(false, std::memory_order_relaxed);
                made->rewrite = Native::ImageEntry::Rewrite::Clear;
                made->rewrite_pattern = {0, 0};
                made->rewrite_bytes = made->info.guest_size;
                fresh_cleared = true; // FIX-SGT-307
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                static std::atomic<u32> empty_logged{};
                if (const u32 n = empty_logged++; n < 64 || n % 500 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-GT7-131: a draw into {:#x} {}x{} skipped without its pipeline: "
                                "its target starts empty (frame {}, {} so far)",
                                col_buf.Address(), info.size.width, info.size.height, frame, n + 1);
                }
#endif
            }
        }
#ifdef RYTY_GPU
        // FIX-GT7-740: without the temporal pass, the haze and the last step there is no sharp view: at the first start on a
        // track they waited behind hundreds of others, and the headset stood still for 2 s.
        static const bool steps_first = [] {
            const char* env = std::getenv("SHADGT_VR_STEPS_FIRST");
            return !(env && env[0] == '0');
        }();
        if (steps_first && !promote && RytyVr::InStereo() && regs.color_buffers[0] &&
            regs.stage_enable.IsStageEnabled(u32(Shader::HwStage::Fragment))) {
            if (const auto* pgm = regs.ProgramForStage(u32(Shader::HwStage::Fragment)); pgm && pgm->Address<u32*>()) {
                promote = RytyVr::FocusPushes(AmdGpu::GetParams(*pgm).hash);
            }
        }
#endif
        if (promote) {
            // FIX-SGT-048: the lookup moves what the draw waits for to the front of its queue
            // (the listing of its stored shaders, their translation, or its pipeline build) and
            // waits for nothing; the draw stays skipped this frame and draws at a later one.
            const char* stop = nullptr;
            u64 stop_hash = 0;
            bool found = false;
            {
                PipelineCache::PromoteSkippedScope promote_scope;
                std::unique_lock lock{r.pipeline_cache.LookupMutex()};
                found = r.pipeline_cache.GetGraphicsPipelineUnlocked(params, lock) != nullptr;
                stop = PipelineCache::PromoteStop();
                stop_hash = PipelineCache::PromoteHash();
            }
            if constexpr (Common::DiagnosticsBuilt) {
                // Where the lookup stopped, once per program and step (diagnostics builds only).
                u64 ps_hash = 0;
                if (regs.stage_enable.IsStageEnabled(u32(Shader::HwStage::Fragment))) {
                    if (const auto* pgm = regs.ProgramForStage(u32(Shader::HwStage::Fragment));
                        pgm && pgm->Address<u32*>()) {
                        ps_hash = AmdGpu::GetParams(*pgm).hash;
                    }
                }
                static std::mutex promoted_mutex;
                static std::unordered_set<u64> promoted_seen;
                const char* const what = found ? "found built" : stop ? stop : "another step";
                bool first = false;
                {
                    std::scoped_lock seen_lock{promoted_mutex};
                    first = promoted_seen.size() < 512 &&
                            promoted_seen
                                .insert(ps_hash ^ (std::hash<std::string_view>{}(what) << 1))
                                .second;
                }
                if (first) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-SGT-048: a skipped draw of ps {:#x} into a picture read "
                                "stale: its lookup stopped at {} ({:#x}), moved to the front "
                                "(frame {})",
                                ps_hash, what, stop_hash, frame);
                }
            }
        }
        // FIX-SGT-307: the targets above had no picture at all, so this draw is the only one that
        // will ever fill them — a menu's render-to-texture pass (GT7's Used Cars card photos,
        // 360x203, drawn once as the screen opens) — and skipping it leaves them empty for every
        // later read, which is the flat grey card. Wait for the pipeline and draw it, as the
        // FIX-GT7-130/135 cases do. Out of play the wait has no budget; in play it keeps the
        // frame's (FIX-GT7-109). SHADGT_NATIVE_FRESH_TARGET_WAIT=0: as before.
        if (fresh_cleared) {
            static const bool fresh_wait = [] {
                const char* env = std::getenv("SHADGT_NATIVE_FRESH_TARGET_WAIT");
                return !(env && env[0] == '0');
            }();
            if (fresh_wait && !PipelineCache::RaceNeverWaits()) {
                pipeline = r.AcquireGraphicsPipelineWaiting(
                    params,
                    g_game_in_play.load(std::memory_order_relaxed)
                        ? OneOffDeadline()
                        : std::chrono::steady_clock::time_point::max(),
                    &pipeline_owner);
                static std::atomic<u32> fresh_logged{};
                if (const u32 n = fresh_logged++; n < 64 || n % 500 == 0) {
                    if (pipeline) {
                        NATIVE_DIAGNOSTIC(++stats.one_off_waits);
                        WatchOneOffs(regs, false);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-SGT-307: a draw into a colour target nothing had drawn "
                                    "waited for its pipeline and is drawn (frame {}, {} so far)",
                                    frame, n + 1);
#endif
                    } else {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-SGT-307: a draw into a colour target nothing had drawn "
                                    "waited for its pipeline that did not come (frame {}, {} so far)",
                                    frame, n + 1);
#endif
                    }
                }
            }
        }
        if (!pipeline) {
            return;
        }
    }
    ASSERT_MSG(PipelineOwnerMatches(pipeline, pipeline_owner), "Graphics pipeline owner mismatch");
#ifndef NDEBUG
    r.pipeline_cache.TraceRecorderSelected(*pipeline, DrawIndirectParams{
        .vertex_sgpr_offset = 0, .instance_sgpr_offset = 0,
        .tessellate_quads = quad_list && !quad_triangles, .is_indirect = false});
#endif
#ifdef RYGT_VR_DEV
    { // DIAG-GT7-348
        const auto& stages = pipeline->GetStages();
        const Shader::Info* const fs = stages[u32(Shader::SwStage::Fragment)];
        const Shader::Info* const vs = stages[u32(Shader::SwStage::Vertex)];
        if (RytyVr::LeaveProgramOut(fs ? 'p' : 'v', fs ? fs->pgm_hash : vs ? vs->pgm_hash : 0, frame, fs && r.liverpool->DrawRegs().depth_control.depth_enable && r.liverpool->DrawRegs().num_indices > 6)) return;
    }
#endif
    if (EmptySprayOn() && !indirect && NothingSprayed(*pipeline, regs)) return; // PERF-GT7-872
#if !defined(NDEBUG)
    // DIAG-152 (SHADGT_NATIVE_SKIP_PS=<hex,...>): draws with these pixel shaders are skipped.
    static const std::vector<u64> skip_ps = [] {
        std::vector<u64> hashes;
        if (const char* env = std::getenv("SHADGT_NATIVE_SKIP_PS"); env && *env) {
            const std::string list{env};
            for (size_t start = 0; start < list.size();) {
                const size_t end = std::min(list.find(',', start), list.size());
                hashes.push_back(std::stoull(list.substr(start, end - start), nullptr, 16));
                start = end + 1;
            }
        }
        return hashes;
    }();
    const u64 diagnostic_skip = DiagnosticPassOptions(frame).second;
    if (!skip_ps.empty() || diagnostic_skip) {
        const auto& stages = pipeline->GetStages();
        const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
        if (fs && (fs->pgm_hash == diagnostic_skip ||
                   std::ranges::find(skip_ps, fs->pgm_hash) != skip_ps.end())) {
            NATIVE_DIAGNOSTIC(++stats.skipped);
            static std::atomic<u32> logged{};
            if (logged++ < 32) {
                LOG_WARNING(Render_Vulkan, "DIAG-152: draw with ps {:#x} skipped", fs->pgm_hash);
            }
            return;
        }
    }
#endif
    if (RytyGhost::ShouldSmooth(regs) && ++smooth_ghost_draws == 1) {
        const auto& appearance = RytyGhost::GetAppearance();
        LOG_INFO(Render_Vulkan,
                 "Native ghost smoothing: body {}%, rubber {}%, rim {}%, rim brightness {}%",
                 appearance.body_opacity, appearance.rubber_opacity, appearance.rim_opacity,
                 appearance.rim_brightness);
    }
    SyncUiReads(pipeline->GetStages());
#ifndef NDEBUG // PERF-SGT-025: a lock and a set search per indirect draw, for log lines
    if (indirect) {
        // DIAG-162: the first kinds of indirect draws, by shaders and argument layout.
        static std::mutex seen_mutex;
        static std::set<std::tuple<u64, u64, bool, u32, bool, u32>> seen;
        const auto& stages = pipeline->GetStages();
        const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
        const Shader::Info* fs = stages[u32(Shader::SwStage::Fragment)];
        const auto key = std::make_tuple(vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0, is_indexed,
                                         indirect->max_count, indirect->count_address != 0,
                                         indirect->stride);
        std::scoped_lock lock{seen_mutex};
        if (seen.size() < 64 && seen.insert(key).second) {
            LOG_WARNING(Render_Vulkan,
                        "DIAG-162: indirect draw vs {:#x} ps {:#x} {} max_count {} count {:#x} "
                        "stride {} args {:#x} sgprs {}/{}",
                        std::get<0>(key), std::get<1>(key), is_indexed ? "indexed" : "arrays",
                        indirect->max_count, indirect->count_address, indirect->stride,
                        indirect->address, indirect->vertex_sgpr_offset,
                        indirect->instance_sgpr_offset);
        }
    }
#endif
    // FEAT-SGT-095: a draw that changes neither state nor pipeline does only what is its own.
    bool check_repeat = false;
    if (after_plain && !indirect && !world_hud && !quad_list && !use_game_taa && !prepared && !retained_tag) {
        const Repeat repeat = RepeatDraw(regs, *pipeline, pipeline_owner, is_indexed, index_offset);
        if (repeat == Repeat::Done) return;
        check_repeat = repeat == Repeat::Check;
    }
    const u64 repeat_list = Ctx().stream.serial, repeat_pass = Ctx().stream.pass_serial;
    bool repeat_state = true;
    Stream& s = Begin();
    // NAT-161: the arguments are looked up before the draw's other buffers, as DispatchIndirect
    // does: a region a later lookup makes takes theirs in and leaves it as it was, holding what
    // the GPU wrote there; made last, their region could take in one this draw binds for
    // writing, whose writes would then go to the buffer left behind.
    std::optional<IndirectBuffers> arguments;
    if (indirect) {
        arguments = ResolveIndirect(*indirect, is_indexed);
        if (!arguments) {
            ++stats.skipped;
            return;
        }
        const auto* const arguments_vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
        CardWrites::NoteDraw(frame, arguments_vs ? arguments_vs->pgm_hash : 0, indirect->address,
                             r.scheduler.CurrentTick()); // DIAG-GT7-458
#ifdef RYGT_VR_DEV
        static const bool cull_watch = std::getenv("RYGT_CULL_WATCH") != nullptr; // DIAG-GT7-457
        if (cull_watch && !in_async && arguments_vs &&
            !CullWatch::Draw(indirect->address, arguments->args, arguments->args_offset, arguments_vs->pgm_hash, frame)) {
            ++stats.skipped; // the card would be lost
            return;
        }
#endif
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
        // DIAG-211 (diagnosis): a watched shader's arguments as the GPU reads them.
        static const bool watching = Common::DiagEnv("SHADGT_WATCH_SHADERS") != nullptr;
        if (watching && frame % 10 == 0) {
            for (const auto* stage : pipeline->GetStages()) {
                if (stage && IsWatchedShader(stage->pgm_hash)) {
                    const u32 command = is_indexed ? 20u : 16u;
                    const u64 bytes =
                        u64(std::max(indirect->stride, command)) * (arguments->max_count - 1) +
                        command;
                    CompareRegion(indirect->address, bytes, std::max(indirect->stride, command),
                                  arguments->args, arguments->args_offset, stage->pgm_hash, true);
                    break;
                }
            }
        }
#endif
    }
    // DIAG-SGT-023: the binding phase's time, and whether it recorded resource work (a barrier
    // into the stream) at the draw's place, which a draw resolved ahead could not leave out.
    std::optional<Native::OrderedTiming::Scope> bind_phase;
    bind_phase.emplace(Native::OrderedTiming::BindPhase);
    const u64 resolve_serial = Ctx().stream.resource_recording_serial;
    Targets targets;
    {
        PhaseClock clock{stats.phase_ns[1]};
        SetupClock setup{Ctx().setup_timed, Native::MemoSetupTargetTicks};
        ResolveTargets(regs, *pipeline, targets);
    }

    // Experimental post-process resolution: only the known full-screen composition draw.
    static constinit Common::ReadOnce<bool> low_composition_once;
    const bool low_composition = low_composition_once([] {
        const char* env = std::getenv("SHADGT_LOW_RES_COMPOSITION");
        return env && env[0] == '1';
    });
    const auto* composition_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    bool scale_composition = false;
    if (low_composition && composition_fs && composition_fs->pgm_hash == 0xb33ec4df &&
        targets.colors[0] && !targets.depth && !regs.blend_control[0].enable && regs.color_target_mask.GetMask(0) == 0xf &&
        std::none_of(targets.colors.begin() + 1, targets.colors.end(), [](auto* e) { return e != nullptr; })) {
        const auto& desc = targets.colors[0]->image->Desc();
        const auto flags = r.instance.GetPhysicalDevice().getFormatProperties(
            targets.color_formats[0]).optimalTilingFeatures;
        const auto required = vk::FormatFeatureFlagBits::eBlitSrc |
                              vk::FormatFeatureFlagBits::eBlitDst |
                              vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        if (desc.width == 1920 && desc.height == 1080 && desc.samples == 1 &&
            desc.layers == 1 && desc.mips == 1 && u32(desc.format) == u32(targets.color_formats[0]) &&
            (flags & required) == required) {
            if (!composition_scratch) {
                auto scratch_desc = desc;
                scratch_desc.width = 960;
                scratch_desc.height = 540;
                scratch_desc.usage = Native::Rhi::ImageUsageTransferSrc |
                                     Native::Rhi::ImageUsageTransferDst;
                scratch_desc.name = "composition scale scratch";
                composition_scratch = device->CreateImage(scratch_desc);
            }
            scale_composition = composition_scratch &&
                composition_scratch->Desc().format == desc.format;
        }
    }

    // DLSS-GT7-001: the temporal pass's result is replaced before the first draw into it or
    // into a display buffer.
    // In a frame left as the game draws it (temporal.mirror), the result is only lent: it holds
    // the un-resolved colour from here until the tone mapping, which is drawn first into the
    // prototype's own display picture (what DLSS will see), then, with the game's result back,
    // into the game's. A draw into the result in between (the flares) is drawn into the kept
    // result too.
    std::optional<RenderState> raw_scene_state;
    std::optional<RenderState> kept_result_state;
    if (temporal.pending_out) {
        const bool to_display =
            targets.colors[0] && IsDisplayAddress(targets.colors[0]->info.guest_address);
        bool to_out = false;
        for (const auto* color : targets.colors) {
            to_out |= color == temporal.pending_out;
        }
        // DLSS-GT7-003: a draw into the result before the tone mapping (GT7's motion blur in a
        // pre-race, a replay or a TV camera; its light glows in a race). The result used to be
        // replaced right here, so whatever the game read from it afterwards was the un-resolved
        // colour: the bloom, when it comes after the motion blur, and its halos then blinked
        // with the jitter (RECHERCHE-SCINTILLEMENT-LUMIERES-GT7.md, C1). Now the game's result
        // stays resolved until the tone mapping, and the draw is recorded twice: into the result
        // as the game draws it, and into a copy of the un-resolved colour, which is what replaces
        // the result at the tone mapping. SHADGT_DLSS_TEMPORAL_BLOOM=1: as before.
        bool beside = false;
        if (to_out && !to_display && TemporalKeepsResolved() &&
            targets.state.num_color_attachments == 1 &&
            targets.colors[0] == temporal.pending_out) {
            if (temporal.raw_result_frame != frame) {
                if (Native::ImageEntry* raw =
                        TemporalPicture(temporal.raw_result, *temporal.pending_out)) {
                    CopyPicture(*temporal.pending_color, *raw);
                    temporal.pending_color = raw;
                    temporal.raw_result_frame = frame;
                }
            }
            if (temporal.raw_result_frame == frame) {
                const VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[0],
                                                              r.liverpool->DrawCbExtent(0)};
                if (const vk::ImageView view =
                        View(*temporal.raw_result, desc.view_info, ViewUse::Attachment)) {
                    kept_result_state = targets.state;
                    kept_result_state->color_attachments[0].image_view = view;
                    beside = true;
                    if (temporal.beside_logged < 8) {
                        ++temporal.beside_logged;
                        const Shader::Info* fs =
                            pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
                        LOG_WARNING(Render_Vulkan,
                                    "DLSS-GT7-003: frame {}: a draw into the anti-aliased picture "
                                    "before the tone mapping (ps {:#x}, {} vertices): the game "
                                    "keeps its resolved picture, DLSS's copy gets the draw too",
                                    frame, fs ? fs->pgm_hash : 0, regs.num_indices);
                    }
                }
            }
        }
        if (beside) {
            // (the result is replaced, or lent, at the tone mapping)
        } else if ((to_display || to_out) && !temporal.mirror) {
            ApplyTemporalReplace();
        } else if (to_display || to_out) {
            const bool single = targets.state.num_color_attachments == 1;
            if (TemporalSwapIn()) {
                const VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[0],
                                                              r.liverpool->DrawCbExtent(0)};
                if (to_display) {
                    Native::ImageEntry* raw =
                        single ? TemporalPicture(temporal.raw_display, *targets.colors[0],
                                                 ShownPart(*targets.colors[0]))
                               : nullptr;
                    const vk::ImageView view =
                        raw ? View(*raw, desc.view_info, ViewUse::Attachment) : vk::ImageView{};
                    if (view) {
                        raw_scene_state = targets.state;
                        raw_scene_state->color_attachments[0].image_view = view;
                        // (the shown part only: a PS4 Pro surface is larger, NEO-GT7-006)
                        raw_scene_state->width = static_cast<u16>(
                            std::min<u32>(raw_scene_state->width, raw->info.size.width));
                        raw_scene_state->height = static_cast<u16>(
                            std::min<u32>(raw_scene_state->height, raw->info.size.height));
                    } else {
                        TemporalSwapOut(); // nothing for DLSS in this frame
                    }
                    temporal.pending_color = nullptr;
                    temporal.pending_out = nullptr;
                } else if (single && targets.colors[0] == temporal.pending_out) {
                    const vk::ImageView view =
                        View(*temporal.kept, desc.view_info, ViewUse::Attachment);
                    if (view) {
                        kept_result_state = targets.state;
                        kept_result_state->color_attachments[0].image_view = view;
                    }
                }
            } else {
                temporal.pending_color = nullptr;
                temporal.pending_out = nullptr;
            }
        }
    }
    // DLSS-GT7-001: set below for a menu's interface, drawn shifted by the frame's jitter.
    bool jitter_shift = false;
    // DLSS-GT7-001: in a menu frame whose interface goes through DLSS, the interface (the draws
    // into the display after the frame's first, the scene) is drawn shifted by the frame's jitter
    // like the scene, so DLSS gathers it as it gathers the scene (Home switches it).
    if (temporal.through_frame == frame && temporal.frame == frame && targets.colors[0] &&
        targets.state.num_color_attachments == 1 &&
        IsDisplayAddress(targets.colors[0]->info.guest_address)) {
        if (temporal.scene_draw_frame != frame) {
            temporal.scene_draw_frame = frame;
        } else {
            // The interface's first draw: the display as it is now (the scene alone) is kept,
            // so DLSS's motion pass finds where the interface drew and gives it no motion where
            // it stays put on the screen (End switches it; dlss_motion.comp). One copy and two
            // barriers a frame.
            if (temporal.ui_scene_frame != frame &&
                RytyUpscale::TemporalUiMask().load(std::memory_order_relaxed)) {
                const u32 slot = static_cast<u32>(frame & 1);
                if (Native::ImageEntry* scene =
                        TemporalPicture(temporal.ui_scene[slot], *targets.colors[0],
                                        ShownPart(*targets.colors[0]))) {
                    CopyPicture(*targets.colors[0], *scene);
                    temporal.ui_scene_frame = frame;
                    temporal.ui_scene_slot = slot;
                    temporal.ui_scene_address = targets.colors[0]->info.guest_address;
                }
            }
            if (RytyUpscale::TemporalUiJitter().load(std::memory_order_relaxed)) {
                jitter_shift = true;
            }
        }
    }
    // GT7-UW: the frame's first draw into a display buffer is the scene; later ones the HUD,
    // drawn into the display's black and white HUD pictures instead.
    std::optional<RenderState> hud_black_state;
    std::optional<RenderState> hud_white_state;
    HudLayer* hud_layer = nullptr;
    u32 hud_scale = 1; // DLSS-GT7-001
    // (Multisampled, as a race's track and course maps are; a menu's small pictures drawn with
    // depth, like the World Map's 256x256 probe, are not.)
    if (HudSplitOn() && targets.colors[0] && targets.depth &&
        targets.colors[0]->info.num_samples > 1 &&
        targets.colors[0]->info.size.width <= 1024 && targets.colors[0]->info.size.height <= 600) {
        hud_depth_drawn[targets.colors[0]->info.guest_address] = frame;
    }
#ifdef RYTY_GPU
    // FIX-GT7-855: the two blur passes write the full dialog backdrop into
    // the same scratch surface as the small button captures. Track its last writer.
    if (targets.colors[0]) {
        const auto& dst = targets.colors[0]->info;
        if (dst.guest_address == pause_blur_address) {
            pause_blur_address = 0;
        }
        if (dst.size.width == 1920 && regs.num_indices == 4 && !indirect &&
            std::abs(regs.viewports[0].xscale) == 960.f &&
            std::abs(regs.viewports[0].yscale) == 540.f) {
            const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            if (fs && fs->pgm_hash == 0x3be222a4 && vs && vs->pgm_hash == 0x482206fa &&
                Common::IsGt7() && RytyGt7RacePaused() &&
                Gt7MenuLayout::Is16By10(RytyDisplayAspect())) {
                pause_blur_address = dst.guest_address;
                pause_blur_frame = frame;
            }
        }
    }
#endif
    if (HudSplitNow() && targets.colors[0] &&
        targets.state.num_color_attachments == 1 &&
        IsDisplayAddress(targets.colors[0]->info.guest_address)) {
        HudLayer& layer = hud_layers[targets.colors[0]->info.guest_address];
        bool gt7_scene_again = false; // FEAT-GT7-204 (F03)
#ifdef RYTY_GPU
        bool pause_backdrop = false;
#endif
        if (layer.composite_frame == frame && !world_hud) {
            const Shader::Info* scene_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            gt7_scene_again = Gt7WideMenusNow() && scene_fs &&
                              g_gt7_scene_shaders.contains(scene_fs->pgm_hash);
#ifdef RYTY_GPU
            // FIX-GT7-855: draw the blurred scene at display size. The following
            // dialog and help text can then stay on their own centered HUD.
            if (pause_blur_frame == frame && pause_blur_address && scene_fs && layer.black &&
                scene_fs->pgm_hash == (layer.pq_display ? 0xba262d29 : 0x5ad38338) &&
                scene_fs->images.size() == 1 && regs.num_indices == 4 &&
                !is_indexed && !indirect && !targets.depth &&
                regs.viewport_control.xscale_enable && regs.viewport_control.yscale_enable &&
                !(temporal.mirror && temporal.frame == frame)) {
                const auto image = scene_fs->images[0].GetSharp(*scene_fs);
                const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
                const auto& size = layer.black->info.size;
                const vk::Extent2D extent{size.width / layer.scale, size.height / layer.scale};
                const auto covers_display = [&] {
                    // Use the same offsets and combined scissors as the draw.
                    DynamicState geometry{};
                    auto* previous = Rasterizer::t_dynamic_state;
                    Rasterizer::t_dynamic_state = &geometry;
                    r.UpdateViewportScissorState();
                    Rasterizer::t_dynamic_state = previous;
                    if (geometry.viewports.size() != 1 || geometry.scissors.size() != 1) {
                        return false;
                    }
                    const auto& vp = geometry.viewports.front();
                    const auto& clip = geometry.scissors.front();
                    return vp.x == 0.f && vp.width == extent.width &&
                           std::min(vp.y, vp.y + vp.height) == 0.f &&
                           std::abs(vp.height) == extent.height &&
                           clip.offset == vk::Offset2D{} && clip.extent.width >= extent.width &&
                           clip.extent.height >= extent.height;
                };
                if (vs && vs->pgm_hash == 0xfa3f5430 && image.Address() == pause_blur_address &&
                    image.width + 1 == 1920 && image.height + 1 == 1080 &&
                    covers_display()) {
                    pause_backdrop = true;
                    layer.pause_backdrop_frame = frame;
                    pause_blur_address = 0;
                }
            }
            // FIX-GT7-279: Rewards draws UI before its full-size pilot scene.
            // Match the recorded scene pipeline before using the existing scene-over-HUD path.
            if (!gt7_scene_again && scene_fs && scene_fs->pgm_hash == 0x48b1d92full &&
                Common::IsGt7() && !RytyRaceRunning() &&
                Gt7MenuLayout::Is16By10(RytyDisplayAspect())) {
                const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
                gt7_scene_again = vs && vs->pgm_hash == 0xc830abbfull &&
                                  regs.num_indices == 4 && !regs.blend_control[0].enable;
            }
#endif
        }
        if (layer.composite_frame != frame) {
            // FIX-GT7-861: keep the pair during navigation, then retire it
            // through the same native and presenter ticks as resized HUDs.
            if ((layer.dialog[0] || layer.dialog[1]) && frame - layer.dialog_frame > 120 &&
                TemporalRetirementEnabled()) {
                for (auto& image : layer.dialog) {
                    if (image) {
                        RetireTemporalPicture(image);
                    }
                }
            }
            layer.composite_frame = frame;
            layer.clear_pending = true;
            // DLSS-GT7-001: the shown part of the display (ShownPart), times the HUD's scale.
            const vk::Extent2D shown = ShownPart(*targets.colors[0], &layer.pq_display);
            layer.scale = HudScale();
            const vk::Extent2D size{shown.width * layer.scale, shown.height * layer.scale};
            TemporalPicture(layer.black, *targets.colors[0], size);
            TemporalPicture(layer.white, *targets.colors[0], size);
        } else if (world_hud) {
            // The scene fills the ultrawide window. Keep camera-projected signs on that
            // target so both their glyphs and their screen positions follow the cars.
            [[maybe_unused]] static const int seen =
                std::fputs("[native] GT7 CarSign: drawing projected labels with the race scene\n", stderr);
#ifdef RYTY_GPU
        } else if (pause_backdrop) {
            // FIX-GT7-860: the dialog fades in over the paused race. Draw
            // its blur into the scene without clearing the existing dimmer
            // and controls from the two HUD records.
            // FIX-GT7-861: reserve the last unused plane pair for the
            // centered overlay, without displacing an existing HDR map.
            if (layer.hud_frame == frame && !layer.clear_pending && layer.race_frame == frame &&
                (layer.map_frame != frame || layer.map_count < layer.map_rects.size()) &&
                layer.dialog_frame != frame && frame >= layer.dialog_retry_frame &&
                presenter && presenter->CanComposeGt7Dialog()) {
                const auto& size = layer.black->info.size;
                const vk::Extent2D extent{size.width, size.height};
                const VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[0],
                                                              r.liverpool->DrawCbExtent(0)};
                // FIX-GT7-861: preflight the identity view FindDisplay samples for GT7 VideoOut.
                VideoCore::ImageViewInfo sampled{};
                sampled.format = vk::Format::eA2R10G10B10UnormPack32;
                const auto ready = [&](auto& slot) {
                    return TemporalPicture(slot, *targets.colors[0], extent) &&
                           View(*slot, desc.view_info, ViewUse::Attachment) &&
                           View(*slot, sampled, ViewUse::Sampled);
                };
                if (ready(layer.dialog[0]) && ready(layer.dialog[1])) {
                    layer.dialog_frame = frame;
                    layer.dialog_clear_pending = true;
                } else {
                    // Stay on the single HUD path under memory pressure.
                    layer.dialog_retry_frame = frame + 120;
                }
            }
#endif
        } else if (gt7_scene_again) {
            // The scene: into the display itself. The game draws it over what the interface drew
            // before it (the garage's own page under a Scapes movie), so the HUD pictures start
            // again with the next HUD draw (the movie's logo).
            layer.clear_pending = true;
            layer.pause_backdrop_frame = ~u64{0};
            layer.dialog_frame = ~u64{0};
            layer.map_count = 0; // FIX-GT7-302: start the map records over with the HUD.
            layer.map_frame = ~u64{0};
            g_gt7_scene_over[targets.colors[0]->info.guest_address] = frame; // FEAT-GT7-204 (F06)
        } else if (layer.black && layer.white) {
            const VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[0],
                                                          r.liverpool->DrawCbExtent(0)};
            const bool dialog = layer.dialog_frame == frame;
            const vk::ImageView black = View(*(dialog ? layer.dialog[0] : layer.black),
                                             desc.view_info, ViewUse::Attachment);
            const vk::ImageView white = View(*(dialog ? layer.dialog[1] : layer.white),
                                             desc.view_info, ViewUse::Attachment);
            if (black && white) {
                hud_black_state = targets.state;
                hud_white_state = targets.state;
                auto& b0 = hud_black_state->color_attachments[0];
                auto& w0 = hud_white_state->color_attachments[0];
                b0.image_view = black;
                w0.image_view = white;
                const bool clear = dialog ? layer.dialog_clear_pending : layer.clear_pending;
                b0.is_clear = w0.is_clear = clear ? 1u : 0u;
                b0.clear_value = {};
                const u32 one = std::bit_cast<u32>(1.0f);
                w0.clear_value = clear ? std::array<u32, 4>{one, one, one, one}
                                       : std::array<u32, 4>{};
                layer.clear_pending = false;
                layer.hud_frame = frame;
                hud_layer = &layer;
                // DLSS-GT7-001: larger pictures, larger render area; never past the pictures
                // (made the shown part's size: a PS4 Pro surface is larger, NEO-GT7-006).
                if (layer.scale > 1) {
                    hud_scale = layer.scale;
                }
                for (auto* state : {&*hud_black_state, &*hud_white_state}) {
                    state->width = static_cast<u16>(std::min<u32>(
                        u32{state->width} * layer.scale, layer.black->info.size.width));
                    state->height = static_cast<u16>(std::min<u32>(
                        u32{state->height} * layer.scale, layer.black->info.size.height));
                }
            }
        }
    }
    // DLSS-GT7-001: the two records above go the way a HUD draw's do: first into the first
    // state, then again into the second. A HUD draw of a frame left as the game draws it is
    // recorded a third time, into the display itself, at its own size.
    std::array<std::optional<RenderState>, 2> map_coefficient_states;
    vk::Rect2D map_rect{};
    const auto* map_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const auto supported_map = [&] {
#ifndef RYTY_GPU
        return false;
#else
        if (!presenter || !presenter->CanComposeGt7Maps() || pipeline->RasterSamples() != 1 ||
            pipeline->UsesSample0Offsets() ||
            map_stage->buffers.size() > Shader::PushData::Sample0OffsetsMaxBuffers) {
            return false;
        }
        for (const auto& buffer : map_stage->buffers) {
            if (buffer.IsSpecial() || buffer.is_written) continue;
            const auto sharp = buffer.GetSharp(*map_stage);
            std::array<u32, 16> words{};
            return sharp.base_address && sharp.GetSize() >= sizeof(words) &&
                   Core::RytyMemory::GuardedCopy(words.data(),
                       reinterpret_cast<const void*>(u64(sharp.base_address)), sizeof(words)) &&
                   words[8] == 0x41400000u && words[9] == 0x3f800000u && words[15] == 0;
        }
        return false;
#endif
    };
    // (The layer first, which few draws have: no draw has read its pixel stage yet, and asking every one for the
    // hash here waited 0.2 ms a frame for that line.)
    if (hud_layer && hud_layer->pq_display && hud_layer->dialog_frame != frame &&
        hud_black_state && hud_white_state &&
        map_stage && map_stage->pgm_hash == Shader::Gt7Map::Variant &&
        !raw_scene_state && !kept_result_state && !indirect && !targets.depth && supported_map() &&
        !temporal.mirror && hud_scale == 1 && regs.blend_control[0].enable &&
        u32(regs.blend_control[0].color_src_factor) == 1 &&
        u32(regs.blend_control[0].color_dst_factor) == 0 &&
        u32(regs.blend_control[0].color_func) == 0) {
        const VideoCore::TextureCache::ImageDesc desc{regs.color_buffers[0],
                                                      r.liverpool->DrawCbExtent(0)};
        const auto& size = hud_layer->black->info.size;
        if (hud_layer->map_frame != frame) {
            hud_layer->map_count = 0;
        }
        map_rect.extent = vk::Extent2D{size.width, size.height};
        const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
        const auto& vp = regs.viewports[0];
        // First use the actual Vulkan scissors. This is a conservative crop even when
        // the vertex layout is not understood by the CPU geometry reader.
        DynamicState geometry{};
        auto* previous_dynamic = Rasterizer::t_dynamic_state;
        Rasterizer::t_dynamic_state = &geometry;
        r.UpdateViewportScissorState();
        Rasterizer::t_dynamic_state = previous_dynamic;
        if (geometry.scissors.size() == 1) {
            const auto& scissor = geometry.scissors.front();
            const auto crop_axis = [](s32 offset, u32 extent, u32 limit) {
                const auto low = u32(std::clamp(offset - 2, 0, s32(limit))) & ~7u;
                const auto high = u32(std::clamp(offset + s32(extent) + 2, 0, s32(limit)));
                return std::pair{low, std::min(limit, (high + 7u) & ~7u)};
            };
            const auto [left, right] = crop_axis(scissor.offset.x, scissor.extent.width, size.width);
            const auto [top, bottom] = crop_axis(scissor.offset.y, scissor.extent.height, size.height);
            if (right > left && bottom > top) {
                map_rect = vk::Rect2D{.offset = {s32(left), s32(top)},
                                      .extent = {right - left, bottom - top}};
            }
        }
        const auto bounds = vs && !is_indexed ? Gt7MapBounds(*pipeline, regs, *vs) : std::nullopt;
        bool have_crop = false;
        if (vs && regs.num_indices == 4 && !is_indexed && !regs.IsClipDisabled() &&
            regs.viewport_control.xscale_enable && regs.viewport_control.yscale_enable &&
            regs.viewport_control.xoffset_enable && regs.viewport_control.yoffset_enable &&
            vp.xscale > 0.0f && vp.yscale < 0.0f) {
            if (bounds) {
                // HudBounds is in normalized quad coordinates. Preserve one filter tap past
                // each rasterized edge, and align the origin to 8 to preserve quad boundaries.
                const auto [x0, x1, y0, y1] = *bounds;
                const auto axis = [](float lo, float hi, float offset, float scale, u32 limit) {
                    const float start = offset - scale + 2.0f * scale * lo;
                    const float end = offset - scale + 2.0f * scale * hi;
                    if (!std::isfinite(start) || !std::isfinite(end) || end <= start) {
                        return std::pair{0u, limit};
                    }
                    const auto before = std::clamp(std::floor(start) - 2.0f, 0.0f, float(limit));
                    const auto after = std::clamp(std::ceil(end) + 2.0f, 0.0f, float(limit));
                    return std::pair{u32(before) & ~7u, std::min(limit, (u32(after) + 7u) & ~7u)};
                };
                const auto [left, right] = axis(x0, x1, vp.xoffset, vp.xscale, size.width);
                const auto [top, bottom] = axis(y0, y1, vp.yoffset, -vp.yscale, size.height);
                const auto x = std::max(left, u32(map_rect.offset.x));
                const auto y = std::max(top, u32(map_rect.offset.y));
                const auto end_x = std::min(right, u32(map_rect.offset.x) + map_rect.extent.width);
                const auto end_y = std::min(bottom, u32(map_rect.offset.y) + map_rect.extent.height);
                if (end_x > x && end_y > y) {
                    have_crop = true;
                    map_rect = vk::Rect2D{.offset = {s32(x), s32(y)},
                                          .extent = {end_x - x, end_y - y}};
                }
            }
        }
        if (have_crop && u64(map_rect.extent.width) * map_rect.extent.height * 4 <=
                         u64(size.width) * size.height &&
            hud_layer->map_count < hud_layer->map_rects.size()) {
            for (size_t i = 0; i < map_coefficient_states.size(); ++i) {
                auto* picture = TemporalPicture(hud_layer->map_coefficients[2 * hud_layer->map_count + i],
                                                *targets.colors[0], map_rect.extent);
                const auto view = picture ? View(*picture, desc.view_info, ViewUse::Attachment)
                                          : vk::ImageView{};
                // FIX-GT7-303: retain the ordinary draw if the presenter cannot sample either plane.
                VideoCore::ImageViewInfo sampled{};
                sampled.format = vk::Format::eA2R10G10B10UnormPack32;
                if (view && View(*picture, sampled, ViewUse::Sampled)) {
                    auto state = *hud_black_state;
                    auto& attachment = state.color_attachments[0];
                    attachment.image_view = view;
                    state.width = u16(map_rect.extent.width);
                    state.height = u16(map_rect.extent.height);
                    attachment.is_clear = true;
                    attachment.clear_value = {};
                    map_coefficient_states[i] = state;
                }
            }
        }
    }
    bool second_inline = false;
    bool hud_unscaled = false;
    const bool hud_mirrored =
        hud_black_state && hud_layer && temporal.mirror && temporal.frame == frame;
    if (raw_scene_state) {
        hud_black_state = raw_scene_state;
    }
    if (kept_result_state) {
        hud_white_state = kept_result_state;
        second_inline = true;
    }
    if (hud_mirrored || (hud_black_state && hud_layer && temporal.frame == frame &&
                         temporal.white_inline)) {
        // A menu's interface draws its pieces through one scratch picture, written again for
        // each piece: the record over white must run where it stands, not later in the HUD's
        // own list, or it samples the scratch as a later piece left it (colours off in menus,
        // seen by the user on 2026-11-12; my reading of the cause, not measured).
        second_inline = true;
    }
    // FIX-SGT-237: the same without DLSS for every interface drawn into the HUD's pictures while
    // the race is not running (GT7's race state, GAME-006): the menus on a screen taller than
    // 16:9, the pre-race screen, the pause menu. Their pages are drawn through that scratch
    // picture; with the record over white left to the HUD's own list the two pictures disagreed
    // from one frame to the next. Seen both ways on the owner's plays of 2026-11-27 (RTX 4070,
    // 1920x1200 and 1920x1440): with this, steady menus; in a build without it, the menus'
    // backgrounds went black every other frame from the title screen on (his videos), the look of
    // a white record equal to the black one. Why the taller menus are split at all while the
    // ultrawide ones are not is not known. The DLSS path keeps its own rule above, as merged.
    // RYGT_GT7_INTERFACE_INLINE=0: off.
    static constinit Common::ReadOnce<bool> interface_inline_once;
    const bool interface_inline = interface_inline_once([] {
        const char* env = std::getenv("RYGT_GT7_INTERFACE_INLINE");
        return Common::IsGt7() && !Gt7TemporalRequested() && !(env && env[0] == '0');
    });
    if (interface_inline && hud_black_state && hud_layer && RytyRaceStartSignal() &&
        !RytyRaceRunning()) {
        second_inline = true;
    }
    if (r.FrameDumpActive() || Rasterizer::ExposureLogOn()) {
        if (r.FrameDumpCollecting()) {
            SnapPass(targets); // DIAG-226 (diagnosis)
        }
        r.FrameDumpPass(regs, targets.state, pipeline); // NAT-117
    }
    // WIDE-031: the menus' 3D scenes (Home, the livery editor's car, helmet and suit) shot wide.
    // Their cameras are 16:9 and the scene is the screen's shape, so the picture came out
    // stretched. Changing the camera's numbers (WIDE-023..030) did not reach the GPU's draws
    // reliably; instead each 3D draw into the scene is drawn into a viewport narrowed around its
    // centre by 16:9 / the screen's aspect, which is the same as a camera that wide. A 3D draw:
    // into the scene's depth buffer (its size) with more than 6 vertices.
    widen_flat = false;
    widen_3d = false;
    if (targets.depth && RytyWideViews() &&
        (RytyGtsMenuScreen() == 2 || RytyGtsMenuScreen() == 3)) {
        static const auto scene = RytySceneSize();
        const auto& depth_size = targets.depth->info.size;
        const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
        if (vs && depth_size.width == scene.width && depth_size.height == scene.height &&
            WideFactor() != 1.0f) {
            const int shape = CameraShape(*vs);
            // WIDE-034: the narrowed viewport (WIDE-031) clipped everything outside the middle
            // (black sides); the cameras themselves are widened instead, where the shader reads
            // them: in guest memory (its constant buffers and what its user data points at) and
            // in the flattened copy the bindings are made from (here, not the job thread's).
            widen_3d = false;
            // WIDE-037: off. None of WIDE-023..036 changed what the menus' 3D views show (the
            // cameras the GPU draws with are not these copies); widening some of them only
            // broke the pictures (black lines, smears, wings). Home and the livery editor are
            // back to their stretched pictures until the cameras are widened where the game
            // sets them up.
            constexpr bool widen_menu_cameras = false;
            if (widen_menu_cameras && shape == 1) {
                const auto note = [this](VAddr address, u64 size) {
                    OnCpuWrite(address, size, size);
                };
                WidenUserDataCameras(*vs, note);
                WidenCameraMatrices(*vs, note);
                widen_flat = true;
            }
            static std::mutex mutex;
            static std::unordered_set<u64> seen;
            const auto* fs_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const u64 key = (vs->pgm_hash << 8) ^ (fs_stage ? fs_stage->pgm_hash : 0) ^
                            (u64(widen_3d) << 63) ^ (u64(RytyGtsMenuScreen()) << 60) ^
                            (u64(shape) << 56);
            std::scoped_lock lock{mutex};
            if (seen.size() < 400 && seen.insert(key).second) {
                std::fprintf(stderr, "[wide] WIDE-031 screen %d vs %#llx fs %#llx %u vertices, "
                             "camera %s: %s\n", RytyGtsMenuScreen(),
                             static_cast<unsigned long long>(vs->pgm_hash),
                             static_cast<unsigned long long>(fs_stage ? fs_stage->pgm_hash : 0),
                             u32(regs.num_indices),
                             shape == 1 ? "16:9" : shape == 2 ? "already wide" : "none found",
                             widen_flat ? "camera widened" : "as the game drew it");
            }
        }
    }
    // FEAT-SGT-083 (M2): the retained draw for the tag and pipeline, else one made now;
    // committed below as a prepared draw is (its checks, then the ordered part), instead of
    // binding again.
    PreparedDraw* retained_draw = nullptr;
    bool retained_made = false;
    bool retained_moved = false; // its buffers done again this draw
    bool retained_m3_hit = false; // M3: bound through a retained draw made before
    const bool retained_timed = RetainedDrawsOn();
    const auto retained_bind_start =
        retained_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    u64 retained_generation = 0;
    const u64 retained_key =
        retained_tag ^ (reinterpret_cast<u64>(pipeline) * 0x9E3779B97F4A7C15ull);
    // Not for draws into a display buffer (the HUD and composition paths), the composition
    // FEAT-SGT-189 clamps (bound with the clamp in BindStagesStable), nor with the hull
    // shader's LDS emulation (FIX-229).
    const Shader::Info* const retained_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    // M2 (SHADGT_RETAINED_M2=1, off): PreparedDraw's commit as the hit; it cost more than the
    // bind it replaced (5.1 against 3.3 us a draw). M3 below is the retained draw.
    static constinit Common::ReadOnce<bool> retained_m2_once;
    const bool retained_m2 = retained_m2_once([] {
        const char* env = std::getenv("SHADGT_RETAINED_M2");
        return env && env[0] == '1';
    });
    if (retained_m2 && retained_tag && !prepared && !widen_flat && !temporal.display_draw_now &&
        !(targets.colors[0] && IsDisplayAddress(targets.colors[0]->info.guest_address)) &&
        !(retained_fs && retained_fs->pgm_hash == 0xdf75f23b) && pipeline->LdsEmulation() == 0) {
        SweepRetained();
        retained_generation = registry->Generation(); // read before the checks
        if (const auto it = retained.by_tag.find(retained_key); it != retained.by_tag.end()) {
            PreparedDraw* const kept = it->second;
            if (kept->pipeline != pipeline) {
                ++retained.counts[6];
                DropRetained(kept);
            } else if (kept->retained_border != u64(regs.ta_bc_base.Address())) {
                ++retained.counts[7];
                DropRetained(kept);
            } else if (kept->retained_views != VideoCore::DirectMemory::ImportedViewEpoch()) {
                ++retained.counts[24];
                DropRetained(kept);
            } else if (kept->retained_cut != PerFrameEnd()) {
                ++retained.counts[25];
                DropRetained(kept);
            } else {
                kept->bindings.images = kept->retained_images;
                kept->bindings.push = kept->retained_push;
                kept->bindings.key_layout = nullptr;
                kept->kept_flat_same = false;
                // Its buffers moved, the rest of its sharps as they were (GT7's per-frame
                // constants): that part is worked out again, the pictures and samplers stand.
                const auto kept_stages = pipeline->GetStages();
                bool sharps_same = true;
                for (u32 i = 0; i < kept_stages.size() && i < kept->stage_hashes.size(); ++i) {
                    if ((kept_stages[i] ? StageHash(*kept_stages[i]) : 0) != kept->stage_hashes[i]) {
                        sharps_same = false;
                        break;
                    }
                }
                bool usable = true;
                if (!sharps_same) {
                    bool shape_same = true;
                    for (u32 i = 0; i < kept_stages.size() && i < kept->retained_shapes.size(); ++i) {
                        if ((kept_stages[i] ? StageShapeHash(*kept_stages[i]) : 0) != kept->retained_shapes[i]) {
                            shape_same = false;
                            break;
                        }
                    }
                    if (!shape_same) {
                        ++retained.counts[34];
                        usable = false;
                    } else if (RebufferRetained(*kept, regs, *pipeline)) {
                        ++retained.counts[32];
                        retained_moved = true;
                    } else {
                        ++retained.counts[33];
                        usable = false;
                    }
                }
                if (!usable) {
                    DropRetained(kept); // made again below (or backed off)
                } else {
                // Its flattened user data as kept: the commit then leaves them bound there.
                if (kept->kept_flats != ~0u && !retained_moved) {
                    const auto stages = pipeline->GetStages();
                    size_t at = 0;
                    bool same = true;
                    for (const auto& upload : kept->uploads) {
                        const Shader::Info* const stage =
                            upload.flat_stage >= 0 && size_t(upload.flat_stage) < stages.size()
                                ? stages[upload.flat_stage] : nullptr;
                        const size_t n = stage ? stage->flattened_ud_buf.size() * sizeof(u32) : 0;
                        if (!stage || n != upload.size || at + n > kept->kept_flat.size() ||
                            std::memcmp(kept->kept_flat.data() + at, stage->flattened_ud_buf.data(), n) != 0) {
                            same = false;
                            break;
                        }
                        at += n;
                    }
                    kept->kept_flat_same = same && at == kept->kept_flat.size();
                }
                retained_draw = kept;
                }
            }
        }
        if (!retained_draw) {
            const auto backing_off = retained.backoff.find(retained_key);
            if (backing_off != retained.backoff.end() && frame < backing_off->second.second) {
                ++retained.counts[26];
            } else if ((retained_draw = MakeRetained(retained_key, regs, *pipeline, pipeline_owner,
                                                     is_indexed, index_offset))) {
                retained.by_tag[retained_key] = retained_draw;
                retained_made = true;
                ++retained.counts[1];
            } else {
                // Not keepable (mostly for good: what it binds): not tried again for a while,
                // longer each time, so a refused draw costs one bind, not two, each frame.
                auto& [streak, until] = retained.backoff[retained_key];
                ++streak;
                until = frame + (u64{60} << std::min<u32>(streak, 5));
            }
        }
        prepared = retained_draw;
    }
    // OPT-010: the bindings the job thread worked out ahead, when they hold.
    bool from_prepared = false;
    bool buffer_freshness_certified = false;
    u64 buffer_freshness_seq = 0;
    // GFX-GT7-366: the game's TAA binds its constants here, not ahead, while the eyes are
    // jittered: the jitter of this frame is written into them as they are bound.
    const bool taa_jittered = [&] {
        float x, y;
        const Shader::Info* taa = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        return taa && u32(taa->pgm_hash) == 0xcfa125dd && RytyVr::FrameJitter(x, y);
    }();
    if (prepared && !widen_flat && !taa_jittered) {
        PhaseClock clock{stats.phase_ns[2]};
        from_prepared = CommitPrepared(*prepared, *pipeline, regs, trusted);
        if (from_prepared) {
            buffer_freshness_seq = buffer_log.Seq();
            buffer_freshness_certified = true;
        }
    }
    bool prepared_vertices_valid=false;
    if(from_prepared && prepared->has_vertices && !prepared->bindings.failed) {
        PhaseClock clock{stats.phase_ns[5]};
        prepared_vertices_valid=CommitPreparedVertices(*prepared,*pipeline,regs,is_indexed,index_offset,quad_triangles,trusted);
        // MirrorBuffer may process CPU writes after CommitPrepared. A changed
        // range invalidates both prepared bindings and vertices, not only vi.
        if(prepared->unmap_gen!=unmap_generation.load(std::memory_order_acquire) ||
           prepared->sampler_drops!=samplers_dropped.load(std::memory_order_acquire) || // FIX-GTS-503
           !PreparedBuffersUntouched(*prepared,prepared->buffer_seq)) {
            from_prepared=false;prepared_vertices_valid=false;buffer_freshness_certified=false;
            Native::OrderedTiming::NotePrepared(Native::OrderedTiming::PreparedDropped);
        } else {
            buffer_freshness_seq=buffer_log.Seq();
            buffer_freshness_certified=true;
        }
    }
    if (from_prepared) {
        Native::OrderedTiming::NotePrepared(Native::OrderedTiming::PreparedUsed);
    }
    // GFX-GT7-366: the game's TAA (ps cfa125dd) un-jitters by its constants 20/21; with the eyes
    // jittered by RyGT (SHADGT_VR_JITTER) they are set to that jitter: c20 = -2 jx, c21 = 2 jy.
    if (float jx, jy; RytyVr::FrameJitter(jx, jy)) {
        if (const Shader::Info* taa = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            taa && u32(taa->pgm_hash) == 0xcfa125dd) {
            for (const auto& desc : taa->buffers) {
                if (desc.IsSpecial()) continue;
                const auto vsharp = desc.GetSharp(*taa);
                if (vsharp.base_address && vsharp.GetSize() >= 88) {
                    const std::array<float, 2> c{-2.0f * jx, 2.0f * jy};
                    Core::RytyMemory::GuardedCopy(reinterpret_cast<void*>(vsharp.base_address + 80), c.data(), sizeof(c));
                    std::array<float, 2> half{}; // GFX-GT7-370, as in the bindings
                    if (vsharp.GetSize() >= 104) {
                        Core::RytyMemory::GuardedCopy(half.data(), reinterpret_cast<const void*>(vsharp.base_address + 56), sizeof(half));
                        const std::array<float, 2> back{half[0] * c[0], half[1] * c[1]};
                        Core::RytyMemory::GuardedCopy(reinterpret_cast<void*>(vsharp.base_address + 96), back.data(), sizeof(back));
                    }
                }
                break;
            }
        }
    }
    if (retained_draw) { // FEAT-SGT-083
        if (!from_prepared) {
            ++retained.counts[4];
            ++retained.counts[10 + std::min<u32>(commit_rejected, 7)];
            // Turned down twice in a row: none made for a while (longer each time).
            auto& [streak, until] = retained.backoff[retained_key];
            ++streak;
            until = streak >= 2 ? frame + (u64{30} << std::min<u32>(streak, 6)) : 0;
            DropRetained(retained_draw);
            prepared = nullptr;
            retained_draw = nullptr;
        } else {
            if (retained_made || retained_moved) {
                retained_draw->retained_images = retained_draw->bindings.images;
                retained_draw->retained_push = retained_draw->bindings.push;
            }
            if (!retained_made) {
                ++retained.counts[0];
                if (retained_verify) {
                    VerifyRetained(*retained_draw, regs, *pipeline, is_indexed, index_offset,
                                   prepared_vertices_valid);
                }
                if (!retained.backoff.empty()) retained.backoff.erase(retained_key);
            }
            if (retained_draw->has_vertices && !prepared_vertices_valid) ++retained.counts[5];
            // What the next commit checks from: the changes since these checks.
            retained_draw->image_generation = retained_generation;
            retained_draw->buffer_seq = buffer_freshness_seq;
            retained_draw->retained_frame = frame;
            binding_retained = retained_draw; // its kept tables (PushBindless)
            binding_retained_verify = retained_verify;
        }
    }
    DrawBindings& b = from_prepared ? prepared->bindings : NextBindings();
    binding_prepared = from_prepared ? prepared : nullptr; // FEAT-SGT-022: its binds may go to the binder
    // GT7-UW: a HUD draw showing a small picture drawn with depth this frame (the race's maps).
    // DLSS-GT7-001: the same sign, without a HUD layer, tells the prototype a race is on.
    const auto note_race_hud = [&] {
        const bool for_layer = hud_layer && hud_layer->race_frame != frame;
        const bool for_temporal =
            Gt7TemporalRequested() && temporal.race_hud_frame != frame &&
            targets.colors[0] && IsDisplayAddress(targets.colors[0]->info.guest_address);
        if (!for_layer && !for_temporal) {
            return;
        }
        for (const auto* sampled : b.sampled) {
            if (!sampled) {
                continue;
            }
            const auto it = hud_depth_drawn.find(sampled->info.guest_address);
            if (it != hud_depth_drawn.end() && it->second == frame) {
                if (for_layer) {
                    hud_layer->race_frame = frame;
                }
                if (for_temporal) {
                    temporal.race_hud_frame = frame;
                }
                return;
            }
        }
    };
    if (!from_prepared) {
        StartBindings(*pipeline, regs, b, !retained_tag && !RytyUpscale::GuestOutputDlss()); // FEAT-SGT-094
        // FEAT-SGT-189: GT7's final composition (0xdf75f23b) reads an unwritten full-screen
        // RGBA16F input described at the guest output's size (2560x1440) over memory the game
        // allocated for the scene (1280x720): it read other resources' data, a dark band across
        // the screen. Taken at the scene's size there, as the game has it without the output
        // patch (all zeros). SHADGT_DLSS_COMPOSITION_CLAMP=0: as before.
        static const bool composition_clamp = [] {
            const char* env = std::getenv("SHADGT_DLSS_COMPOSITION_CLAMP");
            return !(env && env[0] == '0');
        }();
        auto& clamp = VideoCore::g_texture_extent_clamp;
        clamp = {};
        if (composition_clamp && Common::IsGt7() && RytyUpscale::GuestOutputDlss()) {
            const auto& layout = RytyUpscale::DlssLayout();
            const Shader::Info* cfs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            if (cfs && cfs->pgm_hash == 0xdf75f23b && layout.scene.width &&
                layout.scene.width < layout.output.width) {
                clamp = {layout.output.width, layout.output.height, layout.scene.width,
                         layout.scene.height};
            }
        }
        pipeline->NoteEyeWords(); // PERF-GT7-714
        // FEAT-SGT-083 (M3): a draw seen again binds through its retained draw's own memos.
        auto& ctx = Ctx();
        if (retained_tag && !retained_m2) {
            if (frame - ctx.retained_slots_swept >= 60) {
                ctx.retained_slots_swept = frame;
                for (auto it = ctx.retained_slots.begin(); it != ctx.retained_slots.end();) {
                    if (frame - it->second->frame > 120) {
                        ++retained.counts[41];
                        it = ctx.retained_slots.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            auto& slots = ctx.retained_slots[retained_key];
            if (slots) {
                retained_m3_hit = true;
                ++retained.counts[35];
            } else {
                slots = std::make_unique<RetainedSlots>();
                ++retained.counts[36];
            }
            slots->frame = frame;
            ctx.active_slots = slots.get();
        }
        const u64 bind_start = Native::MemoCountsOn() ? __rdtsc() : 0; // FEAT-SGT-084
        BindStagesStable(pipeline->GetStages(), regs, false, b);
        if (bind_start) {
            Native::MemoCount(Native::MemoBindTicks, __rdtsc() - bind_start);
            Native::MemoCount(Native::MemoBindDraws);
        }
        if (b.verify_tables && !b.failed && changed_tag) { // DIAG-SGT-085
            NoteChangedSlots(b, pipeline->GetStages(),
                             changed_tag ^ (reinterpret_cast<u64>(pipeline) * 0x9E3779B97F4A7C15ull));
        }
        ctx.active_slots = nullptr;
        if (retained_m3_hit && retained_verify) {
            // The same binds through the shared memos: what the retained draw's must match.
            static thread_local DrawBindings full;
            full.Clear();
            full.push = UserData(regs);
            BindStagesStable(pipeline->GetStages(), regs, false, full);
            ++retained.counts[42];
            const auto same_set = [](std::vector<const Native::ImageEntry*> x,
                                     std::vector<const Native::ImageEntry*> y) {
                std::ranges::sort(x);
                std::ranges::sort(y);
                return x == y;
            };
            bool same = full.failed == b.failed && full.images.size() == b.images.size() &&
                        full.bindless_rows.size() == b.bindless_rows.size() &&
                        same_set(full.sampled, b.sampled) && same_set(full.stored, b.stored);
            for (size_t i = 0; same && i < b.images.size(); ++i) {
                same = full.images[i].imageView == b.images[i].imageView &&
                       full.images[i].sampler == b.images[i].sampler &&
                       full.images[i].imageLayout == b.images[i].imageLayout;
            }
            for (size_t i = 0; same && i < b.bindless_rows.size(); ++i) {
                // In place rows hold the range; bound ones are compared below.
                same = full.bindless_rows[i][3] == b.bindless_rows[i][3] &&
                       (b.bindless_rows[i][3] != 1 || full.bindless_rows[i] == b.bindless_rows[i]);
            }
            // Bound buffers: a view or region must be the same one at the same place (uploads
            // and copies are made again by each bind, so another place there is expected:
            // counted apart, logged with both sides).
            if (same && full.buffers.size() == b.buffers.size()) {
                for (size_t i = 0; i < b.buffers.size(); ++i) {
                    const auto& x = full.buffers[i];
                    const auto& y = b.buffers[i];
                    if (x.buffer != y.buffer || x.offset != y.offset || x.range != y.range) {
                        ++retained.counts[46];
                        static std::atomic<u32> logged{};
                        if (logged.fetch_add(1) < 12) {
                            LOG_WARNING(Render_Vulkan, "FEAT-SGT-083 (M3): retained draw {:#x} buffer {} "
                                        "bound at {:#x}+{:#x}/{:#x}, the shared memos' bind at "
                                        "{:#x}+{:#x}/{:#x}", retained_key, i, u64(VkBuffer(y.buffer)),
                                        y.offset, y.range, u64(VkBuffer(x.buffer)), x.offset, x.range);
                        }
                        break;
                    }
                }
            }
            same = same && full.push.buf_offsets == b.push.buf_offsets;
            if (!same) {
                ++retained.counts[43];
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1) < 16) {
                    LOG_WARNING(Render_Vulkan, "FEAT-SGT-083 (M3): retained draw {:#x} binds other than "
                                "the shared memos: images {} / {}, rows {} / {}, sampled {} / {}",
                                retained_key, b.images.size(), full.images.size(),
                                b.bindless_rows.size(), full.bindless_rows.size(), b.sampled.size(),
                                full.sampled.size());
                }
            }
        }
        clamp = {};
    }
    if (retained_tag && !retained_m2) SweepRetained(); // the report
    binding_retained_m3 = retained_m3_hit; // (PushBindless's timer)
    if (retained_timed && !retained_verify) { // FEAT-SGT-083: what a retained hit costs against a full bind
        const u32 slot = retained_m3_hit || (from_prepared && retained_draw) ? 0 : 1;
        retained.bind_ns[slot] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - retained_bind_start)
                                          .count());
        ++retained.timed[slot];
    }
    WritebacksAfterSide(b); // includes worker-prepared bindings
    if (b.failed) {
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    NoteSkippedReads(b, pipeline->GetStages()[u32(Shader::SwStage::Fragment)]); // FIX-SGT-048
    static thread_local VertexIndexState vertex_index;
    const VertexIndexState* vi = &vertex_index;
    // FEAT-SGT-090: the record the draw's vertices are bound from. vertex_index then has its
    // indices only; what reads more of it asks full_vertices first.
    const VertexRecord* vertex_record = nullptr;
    const auto full_vertices = [&] {
        if (vertex_record) FillVertexState(*vertex_record, vertex_index);
        vertex_record = nullptr;
    };
    const bool recordable = !indirect && !quad_triangles && !pipeline->LdsEmulation() &&
                            !ParallelRecordingRequested();
    {
        PhaseClock clock{stats.phase_ns[5]};
        SetupClock setup{Ctx().setup_timed, Native::MemoSetupVertexTicks};
        if (from_prepared && prepared_vertices_valid) {
            vi = prepared->vertex_index.get(); // OPT-011
        } else if (recordable && (vertex_record = FindVertexRecord(*pipeline, regs, is_indexed,
                                                                   index_offset, vertex_index))) {
        } else {
            // PERF-SGT-463: emptied in place. Assigning a new state built and copied six
            // 32-entry arrays' bookkeeping at every draw (2% of the recorder's time in GT7's
            // paused Tokyo cockpit replay). SHADGT_VERTEX_STATE_ASSIGN=1: as before.
            static const bool assign_state = [] {
                const char* env = std::getenv("SHADGT_VERTEX_STATE_ASSIGN");
                return env && env[0] == '1';
            }();
            if (assign_state) {
                vertex_index = {};
            } else {
                vertex_index.attributes.clear();
                vertex_index.input_bindings.clear();
                vertex_index.buffers.clear();
                vertex_index.offsets.clear();
                vertex_index.sizes.clear();
                vertex_index.strides.clear();
                vertex_index.index_buffer = vk::Buffer{};
                vertex_index.index_offset = 0;
                vertex_index.index_type = vk::IndexType::eUint32;
                vertex_index.index_count = 0;
            }
            ResolveVertexBuffers(*pipeline, regs, vertex_index,
                                 recordable ? RawVertexSharps() : nullptr);
            // NAT-161: an indexed indirect draw's indices start at the index base; num_indices
            // is then the index buffer's size (INDEX_BUFFER_SIZE), as the old path binds it.
            if (!ResolveIndices(regs, is_indexed, index_offset, quad_triangles, vertex_index)) {
                if (indirect && is_indexed) {
                    static const bool logged = [&] {
                        LOG_WARNING(Render_Vulkan,
                                    "NAT-161: indexed indirect draw skipped: its {} indices at "
                                    "{:#x} can't be bound",
                                    regs.num_indices, regs.index_base_address.Address());
                        return true;
                    }();
                }
                NATIVE_DIAGNOSTIC(++stats.skipped);
                return;
            }
            if (indirect && is_indexed && regs.index_offset != 0) {
                // The GPU adds VGT_INDX_OFFSET to every index it fetches; the arguments have
                // their own base vertex, and nothing adds this one (as in the old path).
                static const bool logged = [&] {
                    LOG_WARNING(Render_Vulkan,
                                "NAT-161: indexed indirect draw with VGT_INDX_OFFSET {} drawn "
                                "without it",
                                regs.index_offset);
                    return true;
                }();
            }
            if (!indirect) { // NAT-161: an indirect draw's counts are in GPU memory
                CheckVertexReach(*pipeline, regs, is_indexed, index_offset); // FIX-181 (diagnosis)
            }
            if (recordable) MakeVertexRecord(*pipeline, vertex_index); // FEAT-SGT-090
        }
    }
    // DLSS-GT7-001: in a frame left as the game draws it, a HUD draw goes into the display in the
    // main list as the game draws it, and into the HUD pictures in two lists of their own that
    // run after the main one: consecutive HUD draws then stay in one pass each, instead of
    // switching between three pictures at every draw (2026-11-12, the main menu: 1,450 passes
    // and 360 pass barriers a frame instead of 350 and 24, 45 frames a second instead of 60).
    // A draw that reads a display picture, and any other work, runs after the batch (Begin).
    // Decided before the draw's barrier and its pictures' preparation: with the HUD pictures as
    // its target the main list saw a change of pass at every draw and put a barrier there
    // (the first try on 2026-11-12 halved the passes, but kept 365 barriers a frame).
    // SHADGT_DLSS_TEMPORAL_HUD_BATCH=0: every HUD draw switches pictures as before.
    bool hud_batched = false;
    std::optional<RenderState> batched_black;
    std::optional<RenderState> batched_white;
    if (hud_mirrored && HudBatchOn() && hud_black_state && hud_white_state && !regs.stage_enable.hs_en) {
        bool reads_display = false;
        for (const auto* sampled : b.sampled) {
            reads_display |= sampled && IsDisplayAddress(sampled->info.guest_address);
            // FEAT-GT7-204 (F01b): so does a draw that gets the middle of a wide picture (Gt7ShowMiddle).
            reads_display |= Gt7WideNow() && Gt7WidePicture(sampled);
        }
        hud_batched = !reads_display;
    }
    if (temporal.hud_batch_open && !hud_batched) {
        CloseHudBatch();
        Begin();
    }
    if (hud_batched) {
        batched_black = std::exchange(hud_black_state, std::nullopt);
        batched_white = std::exchange(hud_white_state, std::nullopt);
    }
    {
        PhaseClock clock{stats.phase_ns[6]};
        // (FEAT-SGT-094: a kept stage's pictures are quiet.)
        PrepareImages(std::span<const Native::ImageEntry* const>{b.sampled}.subspan(
                          b.pixel.kept ? b.pixel.sampled : 0),
                      b.stored); // PERF-SGT-467
    }
    if (g_gt7_title_frame != frame && Gt7WideMenusNow() && targets.colors[0] &&
        IsDisplayAddress(targets.colors[0]->info.guest_address)) { // FEAT-GT7-204 (F04): the title's logo
        // 1.71's logo, a file texture: 1520x559 on a 1440-row display, 1225x450 on a 1080-row one (both
        // measured). Another display size falls back to the 5400-frame start.
        for (const auto* sampled : b.sampled) {
            if (!sampled || !sampled->from_cpu) {
                continue;
            }
            const u32 w = sampled->info.size.width;
            const u32 h = sampled->info.size.height;
            if ((w == 1520 && h == 559) || (w == 1225 && h == 450) ||
                (w == 1285 && h == 1080)) { // FEAT-GT7-316: 1.73's title art (1080, 1440 and 1520 rows)
                g_gt7_title_frame = frame;
                break;
            }
        }
    }
    if (Gt7WideNow() && targets.colors[0]) { // FEAT-GT7-204 (F01b)
        const auto& target_info = targets.colors[0]->info;
        const bool into_display = IsDisplayAddress(target_info.guest_address);
        u64 dw = target_info.size.width;
        u64 dh = target_info.size.height;
        if (regs.viewport_control.xscale_enable && regs.viewport_control.yscale_enable) {
            const float vw = 2.0f * std::abs(regs.viewports[0].xscale);
            const float vh = 2.0f * std::abs(regs.viewports[0].yscale);
            if (vw >= 1.0f && vh >= 1.0f) {
                dw = static_cast<u64>(vw + 0.5f);
                dh = static_cast<u64>(vh + 0.5f);
            }
        }
        const bool hud = hud_black_state && hud_white_state;
        // FEAT-GT7-204 (F03): a draw into the display itself that shows the scene's float picture at the
        // game's screen size: its shader is the scene's. FEAT-GT7-204 (F07): so is that of a draw taken
        // for the interface that shows it over the whole screen; from the next frame on it goes
        // to the display.
        const u64 game_screen = RytyGt7ScreenExtent();
        const u64 game_w = game_screen >> 32;
        const u64 game_h = game_screen & 0xffffffffull;
        const bool later_draw = hud || hud_batched;
        const bool whole_screen = dw + 2 >= game_w && dw <= game_w + 2 && dh + 2 >= game_h &&
                                  dh <= game_h + 2;
        if (into_display && (!later_draw || whole_screen) && !g_gt7_title_page &&
            !RytyGtsInRace() && b.sampled.size() <= 8) { // (five pictures as a rule)
            for (const auto* sampled : b.sampled) {
                if (sampled && sampled->image && !sampled->from_cpu &&
                    sampled->info.pixel_format == vk::Format::eB10G11R11UfloatPack32 &&
                    sampled->info.size.width == game_w && sampled->info.size.height == game_h) {
                    const Shader::Info* scene_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
                    if (scene_fs && g_gt7_scene_shaders.insert(scene_fs->pgm_hash).second) {
                        std::fprintf(stderr, "[wide] FEAT-GT7-204 (F03): frame %llu the scene's shader is %#llx%s\n",
                                     static_cast<unsigned long long>(frame),
                                     static_cast<unsigned long long>(scene_fs->pgm_hash),
                                     later_draw ? " (seen in a later draw)" : "");
                        std::fflush(stderr);
                    }
                    break;
                }
            }
        }
        if (hud || !into_display) {
            Gt7ShowMiddle(b, hud, dw, dh);
        }
    }
    GtsSceneBinding scene_binding;
    const bool native_fsr_composition = !use_game_taa && !indirect &&
        BeginNativeFsr(*pipeline, targets, b, scene_binding);
    SCOPE_EXIT {
        if (scene_binding.slot) {
            DrainBinder(); // A queued descriptor bind may still refer to this slot.
            scene_binding.Restore();
            b.key_layout = nullptr;
        }
    };
    if (native_fsr_composition) scale_composition = false;
    if (!native_fsr_composition && !PrepareUiTarget(targets, *pipeline)) {
        NATIVE_DIAGNOSTIC(++stats.skipped);
        return;
    }
    // The race HUD uses scene coordinates. A native menu sub-viewport already
    // addresses its rectangle inside the UHD display.
    const auto& guest_vp = regs.viewports[0];
    const auto& layout = RytyUpscale::DlssLayout();
    // Older launchers supplied only the 4K Performance flag.
    const auto hud_scene = layout.scene.width ? layout.scene : vk::Extent2D{1920, 1080};
    const auto hud_output = layout.output.width ? layout.output : vk::Extent2D{3840, 2160};
    const bool scale_guest_display = RytyUpscale::GuestOutputDlss() && !native_fsr_composition &&
        r.temporalDlss.ActiveQuality() != RYGT_DLSS_QUALITY_DLAA && !UiHires::Wide() &&
        targets.state.num_color_attachments == 1 && targets.colors[0] &&
        targets.state.width == hud_output.width && targets.state.height == hud_output.height &&
        std::abs(guest_vp.xscale) <= hud_scene.width * .5f &&
        std::abs(guest_vp.yscale) <= hud_scene.height * .5f &&
        IsDisplayAddress(targets.colors[0]->info.guest_address) && !RytyGt7NativeDlssMenu();
    if (scale_guest_display) {
        auto& ui = UiHires::Get();
        ui.scale = float(hud_output.width) / hud_scene.width;
        ui.scale_y = float(hud_output.height) / hud_scene.height;
        ui.offset_x = ui.offset_y = 0.f;
        // GT7 clips its race HUD at screen * screen / 1920x1080 (1499x843 for a 1696x954
        // scene, DIAG-SGT-188): the panels sliding in on the right were cut at 88%. The clip is
        // the whole screen at 1920x1080, so it is widened to the scene here.
        ui.widen_x_from = (hud_scene.width * hud_scene.width + 1919) / 1920;
        ui.widen_x_to = hud_scene.width;
        ui.widen_y_from = (hud_scene.height * hud_scene.height + 1079) / 1080;
        ui.widen_y_to = hud_scene.height;
    } else {
        UiHires::Get().widen_x_from = 0;
    }
    for (unsigned attempt = 0; b.region_writeback && !RegionPlanValid(*b.region_writeback) && attempt < 4; ++attempt) {
        b.Clear();
        b.push = UserData(regs);
        pipeline->NoteEyeWords(); // PERF-GT7-714
        BindStagesStable(pipeline->GetStages(), regs, false, b);
        if (b.failed) return;
        vertex_index = {};
        vertex_record = nullptr; // FEAT-SGT-090
        ResolveVertexBuffers(*pipeline, regs, vertex_index);
        if (!ResolveIndices(regs, is_indexed, index_offset, quad_triangles, vertex_index)) return;
        vi = &vertex_index;
        WritebacksAfterSide(b);
        if (b.failed) return;
        PrepareImages();
    }
    targets.state.smooth = PrepareSmoothMirror(targets, *pipeline); // FEAT-SGT-511
    // GFX-GT7-428: the glass of a car's mirror shows a picture 1024 texels wide: at the edge of the view, one shader
    // run for 4x4 pixels turned that into blocks. A few draws a frame: full detail. SHADGT_VR_MIRROR_FULL=0: as before.
    static const bool mirror_full = [] {
        const char* env = std::getenv("SHADGT_VR_MIRROR_FULL");
        return !(env && env[0] == '0');
    }();
    // FIX-GT7-745: and a step over the whole screen, which may come with the depth attached for its stencil test: the fog
    // (ps 0xfe46fd51) at Deep Forest, Daytona and others. It reads the finished picture and writes it anew, so 2x2 pixels for
    // one shader run made blocks of all the left eye showed, its outlines too. SHADGT_VR_STEPS_FULL=0: as before.
    static const bool steps_full = [] {
        const char* env = std::getenv("SHADGT_VR_STEPS_FULL");
        return !(env && env[0] == '0');
    }();
    const bool whole_step = steps_full && targets.state.depth_stencil_attachment.has_depth && !regs.depth_control.depth_enable &&
        !regs.depth_control.depth_write_enable && !indirect && regs.num_indices <= 4 && targets.state.num_layers == 2 &&
        targets.state.width == targets.state.height && RytyVr::InStereo();
    targets.state.full_detail = whole_step ||
        mirror_full && targets.state.num_layers == 2 && targets.state.width == targets.state.height && RytyVr::InStereo() &&
        std::ranges::any_of(b.sampled, [](const Native::ImageEntry* entry) {
            return entry && RytyVr::IsMirrorPicture(entry->info.size.width, entry->info.size.height,
                                                    entry->info.resources.layers);
        });
    if (const Shader::Info* const ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)]; // PERF-GT7-845
        ps && !targets.state.full_detail && targets.state.num_layers <= 2 && targets.state.width == targets.state.height && // (one layer: the right eye alone)
        RytyVr::SoftProgram(u32(ps->pgm_hash)) && RytyVr::InStereo()) {
        targets.state.full_detail = 2;
    }
#ifdef RYGT_VR_DEV
    if (const Shader::Info* const ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)]; ps && RytyVr::SoftProgram(u32(ps->pgm_hash))) {
        static u32 seen[4]{};
        if (const u32 kind = targets.state.full_detail & 3; ++seen[kind] == 1 || seen[kind] % 20000 == 0) {
            const auto& fs = pipeline->GetGraphicsKey();
            std::fprintf(stderr, "[vr] soft ps %llx: %u with %u, pass %ux%ux%u, samples %u\n", (unsigned long long)ps->pgm_hash, seen[kind], kind, targets.state.width,
                         targets.state.height, targets.state.num_layers, u32(fs.num_samples));
        }
    }
#endif
#ifdef RYGT_VR_DEV
    if (targets.state.full_detail == 1 && !whole_step) { // DIAG-GT7-822: the pictures the mirrors' glass reads
        static std::mutex told_mutex;
        static std::set<std::pair<u64, const void*>> told;
        const Shader::Info* const ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        for (const Native::ImageEntry* const entry : b.sampled) {
            if (!entry || !RytyVr::IsMirrorPicture(entry->info.size.width, entry->info.size.height, entry->info.resources.layers)) continue;
            std::scoped_lock told_lock{told_mutex};
            if (told.size() >= 40 || !told.insert({ps ? ps->pgm_hash : 0, entry}).second) continue;
            std::fprintf(stderr, "[vr] DIAG-GT7-822 glass ps %llx reads %llx %ux%u layers %u samples %u %s, written %llu, frame %u\n", (unsigned long long)(ps ? ps->pgm_hash : 0),
                         (unsigned long long)entry->info.guest_address, entry->info.size.width, entry->info.size.height, entry->info.resources.layers, entry->info.num_samples,
                         vk::to_string(entry->info.pixel_format).c_str(), (unsigned long long)entry->write_version.load(), u32(frame));
        }
    }
    if (targets.state.num_layers == 2 && targets.state.width == targets.state.height && RytyVr::InStereo() && !regs.depth_control.depth_enable) {
        // DIAG-GT7-744: draws in the eyes' passes without a depth test, once for each kind: do they take the shading rates?
        const Shader::Info* const ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        static std::mutex mutex;
        static std::map<std::array<u64, 3>, u32> kinds;
        const auto& ds = targets.state.depth_stencil_attachment;
        const std::array<u64, 3> kind{ps ? ps->pgm_hash : 0, u64(ds.has_depth) | u64(ds.has_stencil) << 1 | u64(targets.state.full_detail) << 2 |
            u64(bool(regs.depth_control.stencil_enable)) << 3, u64(targets.state.width) << 8 | (regs.viewports[0].xoffset > float(targets.state.width) ? 1 : 0)};
        std::scoped_lock lock{mutex};
        if (++kinds[kind] == 40) {
            std::fprintf(stderr, "[vr] no depth test: ps %llx %u: depth %u stencil %u full %u stencil test %u, %u indices, colours %u, first %p\n", (unsigned long long)kind[0],
                         targets.state.width, u32(ds.has_depth), u32(ds.has_stencil), u32(targets.state.full_detail), u32(bool(regs.depth_control.stencil_enable)),
                         regs.num_indices, targets.state.num_color_attachments, (void*)targets.colors[0]);
        }
    }
#endif
    const bool sampled_depth = targets.depth &&
        std::ranges::find(b.sampled, targets.depth) != b.sampled.end();
    const auto& db_feedback = targets.state.depth_stencil_attachment;
    // PERF-SGT-150: the stencil counts as written only when the draw can change it (a write mask
    // and an op other than Keep), not for every stencil test. GT7's full-screen passes test the
    // stencil with Keep ops and sample the depth (RDNA2 iGPU, Tokyo rain replay: ~42 a frame);
    // without the feedback-loop extensions (AMD's Windows driver) each of them copied the whole
    // 1920x1080 depth-stencil target first. SHADGT_STENCIL_KEEP_READ_ONLY=0: every stencil
    // test counts as a write, as before.
    static constinit Common::ReadOnce<bool> stencil_keep_read_only_once;
    const bool stencil_keep_read_only = stencil_keep_read_only_once([] {
        const char* env = std::getenv("SHADGT_STENCIL_KEEP_READ_ONLY");
        return !(env && env[0] == '0');
    });
    const auto& dc = regs.depth_control;
    const auto& sc = regs.stencil_control;
    const bool stencil_writes = db_feedback.has_stencil &&
        (stencil_keep_read_only
             ? Native::StencilMayWrite(dc.stencil_enable, dc.backface_enable,
                   u32(sc.stencil_fail_front), u32(sc.stencil_zpass_front),
                   u32(sc.stencil_zfail_front), u32(sc.stencil_fail_back),
                   u32(sc.stencil_zpass_back), u32(sc.stencil_zfail_back),
                   regs.stencil_ref_front.stencil_write_mask,
                   regs.stencil_ref_back.stencil_write_mask)
             : bool(dc.stencil_enable));
    const bool depth_writes = db_feedback.depth_clear || db_feedback.stencil_clear ||
        (dc.depth_enable && dc.depth_write_enable) || stencil_writes;
    const auto depth_feedback = Native::DecideDepthFeedback(
        sampled_depth, depth_writes, r.instance.IsAttachmentFeedbackLoopLayoutSupported());
    // NEO-GTS-511: the pixel shader's positions table (the draw's own positions, as given to
    // Vulkan) replaces PA_SC_AA_MASK in the push constants: such a pipeline has no AA mask and
    // no hull shader (vk_pipeline_cache.cpp). Before any push of the bindings below.
    if (pipeline->UsesSampleTable() || pipeline->UsesSample0Offsets() ||
        pipeline->RasterSamples() == 2) {
        SampleLocations::Why why = SampleLocations::Why::Game;
        const SampleLocations::Pattern locations = r.SampleLocationPattern(pipeline, &why);
        if (pipeline->UsesSampleTable()) {
            b.push.quad_sample_mask = SampleLocations::QuadTable(locations);
        }
        if (pipeline->UsesSample0Offsets()) {
            // NEO-GTS-513: past the pixel shader's own offsets (12 buffers at most).
            const u32 word = SampleLocations::Sample0Word(locations);
            std::memcpy(&b.push.buf_offsets[Shader::PushData::Sample0OffsetsByte], &word,
                        sizeof(word));
        }
#ifndef NDEBUG // PERF-SGT-025: a clock read and shared counters per draw, for a log line
        CountTwoSampleDraw(*pipeline, why);
#endif
    }
    struct DepthSnapshot {
        std::unique_ptr<Native::Rhi::Image> image;
        std::vector<vk::UniqueImageView> views;
        // FIX-SGT-060: kept descriptor sets (PERF-GTS-375) written with these views must go
        // before the views do: the next snapshot's view gets the same handle value, finds the
        // kept set, and samples this destroyed image (AMD, 2026-11-20: a GPU page fault).
        ~DepthSnapshot() {
            for (const auto& view : views) Native::DeadHandles::Note(static_cast<VkImageView>(*view));
        }
    };
    std::shared_ptr<DepthSnapshot> depth_snapshot;
    std::vector<std::pair<vk::ImageView, vk::ImageView>> snapshot_views;
    if (depth_feedback.unsupported) {
        // Without feedback-loop support, sample an immutable copy of the attachment
        // as it stood before this draw. The original remains the writable target.
        depth_snapshot = std::make_shared<DepthSnapshot>();
        auto desc = targets.depth->image->Desc();
        desc.usage = Native::Rhi::ImageUsageSampled | Native::Rhi::ImageUsageTransferDst |
                     (desc.usage & Native::Rhi::ImageUsageCube);
        desc.name = "Depth attachment feedback snapshot";
        depth_snapshot->image = device->CreateImage(desc);
        if (!depth_snapshot->image) std::terminate();
        const vk::Image snapshot_image{Handle<VkImage_T>(depth_snapshot->image->NativeHandle())};
        std::scoped_lock view_lock{views_mutex};
        const auto found = views.find(targets.depth);
        if (found == views.end()) std::terminate();
        for (const auto& record : found->second) {
            if (record.use != ViewUse::Sampled && record.use != ViewUse::CubeSampled) continue;
            if (std::ranges::none_of(b.images, [&](const auto& image) { return image.imageView == *record.view; })) continue;
            auto info = record.info;
            const u32 mips = std::max(desc.mips, 1u);
            const u32 layers = std::max(desc.layers, 1u);
            info.range.base.level = std::min<u32>(info.range.base.level, mips - 1);
            info.range.extent.levels = std::clamp<u32>(info.range.extent.levels, 1, mips - info.range.base.level);
            info.range.base.layer = std::min<u32>(info.range.base.layer, layers - 1);
            info.range.extent.layers = std::clamp<u32>(info.range.extent.layers, 1, layers - info.range.base.layer);
            auto type = VideoCore::ConvertImageViewType(info.type);
            if (record.use == ViewUse::CubeSampled) {
                info.range.extent.layers = Native::CubeViewLayers(r.instance.IsImageCubeArraySupported(),
                    false, desc.width, desc.height, desc.layers, desc.samples, info.range.extent.layers);
                if (!info.range.extent.layers) std::terminate();
                type = vk::ImageViewType::eCubeArray;
            } else if (type == vk::ImageViewType::e2D && info.range.extent.layers > 1) {
                type = vk::ImageViewType::e2DArray;
            }
            const auto aspect = targets.depth->info.props.has_stencil &&
                !LiverpoolToVK::IsFormatDepthCompatible(info.format) && LiverpoolToVK::IsFormatStencilCompatible(info.format)
                ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
            vk::ImageViewMinLodCreateInfoEXT min_lod{};
            if (info.min_lod && r.instance.IsImageViewMinLodSupported())
                min_lod.minLod = std::min(float(info.min_lod) / 256.f,
                    float(info.range.base.level + info.range.extent.levels - 1));
            const vk::ImageViewCreateInfo ci{
                .pNext = info.min_lod && r.instance.IsImageViewMinLodSupported() ? &min_lod : nullptr,
                .image = snapshot_image, .viewType = type,
                .format = static_cast<vk::Format>(desc.format),
                .components = info.mapping == AmdGpu::IdentityMapping ? vk::ComponentMapping{}
                    : LiverpoolToVK::ComponentMapping(info.mapping),
                .subresourceRange{aspect, info.range.base.level, info.range.extent.levels,
                                  info.range.base.layer, info.range.extent.layers}};
            auto [result, view] = r.instance.GetDevice().createImageViewUnique(ci);
            if (result != vk::Result::eSuccess) std::terminate();
            snapshot_views.emplace_back(*record.view, *view);
            depth_snapshot->views.push_back(std::move(view));
        }
        if (snapshot_views.empty()) std::terminate();
        Native::ReserveAdditional(s.writeback_plan_leases, 1);
    }
    if (b.region_writeback) ValidateRegionPlan(*b.region_writeback);
    if (b.region_writeback) {
        ApplyRegionWritebackFallback(*b.region_writeback);
        RecordRegionSnapshots(b.region_writeback);
    }
    Begin();
    if (depth_snapshot) {
        // Earlier parallel nodes must be submitted before this pre-draw copy.
        Splice();
        Begin();
        PrepareImages();
        GlobalBarrier();
        Native::ReserveAdditional(s.writeback_plan_leases, 1);
        s.writeback_plan_leases.push_back(depth_snapshot);
        const auto& desc = targets.depth->image->Desc();
        const auto copies = Native::DepthSnapshotCopies(desc.width, desc.height, desc.mips,
                                                        desc.layers, targets.depth->info.props.has_stencil);
        s.cmd.copyImage(vk::Image{Handle<VkImage_T>(targets.depth->image->NativeHandle())},
                        vk::ImageLayout::eGeneral,
                        vk::Image{Handle<VkImage_T>(depth_snapshot->image->NativeHandle())},
                        vk::ImageLayout::eGeneral, copies);
        GlobalBarrier();
        for (auto& image : b.images) for (const auto& [old_view, new_view] : snapshot_views)
            if (image.imageView == old_view) image.imageView = new_view;
        b.key_layout = nullptr; // cached descriptor keys named the original views
    }
    bool resolve_recorded = Ctx().stream.resource_recording_serial != resolve_serial; // DIAG-SGT-023
    bind_phase.reset();
    // An image sampled while this draw uses it as an attachment is a feedback attachment. Native
    // images normally stay in GENERAL, but that does not make an overlapping attachment
    // read legal. Enter the feedback layout for this draw and restore GENERAL afterward.
    boost::container::small_vector<const Native::ImageEntry*, 9> feedback;
    if (r.instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        for (u32 cb = 0; cb < targets.colors.size(); ++cb) {
            const auto* target = targets.colors[cb];
            if (target && std::ranges::find(b.sampled, target) != b.sampled.end() &&
                std::ranges::find(feedback, target) == feedback.end()) {
                // Output-resolution UI can redirect this attachment to a separate proxy.
                // Only the original image's own attachment views form a feedback loop.
                std::scoped_lock lock{views_mutex};
                const auto found = views.find(target);
                if (found != views.end() && std::ranges::any_of(found->second, [&](const auto& view) {
                        return view.use == ViewUse::Attachment &&
                               *view.view == targets.state.color_attachments[cb].image_view;
                    })) {
                    feedback.push_back(target);
                }
            }
        }
    }
    if (depth_feedback.active || depth_feedback.read_only) feedback.push_back(targets.depth);
    const bool has_feedback = Native::BlocksParallelFeedback(!feedback.empty(), bool(depth_snapshot));
    const auto depth_read_layout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    // NEO-GTS-508: whether a layout change of the feedback pictures carries sample positions.
    const auto feedback_locations = [&](size_t i) {
        const auto* entry = feedback[i];
        const SampleLocations::Pattern locations = entry->written_locations;
        return entry == targets.depth && entry->info.props.is_depth && locations.samples != 0 &&
               entry->image->Desc().samples == locations.samples;
    };
    // PERF-SGT-447: a feedback draw had a full barrier and its pictures' layout change straight
    // after each other, before it and again after it (~45 pairs a frame in GT7 races): they go
    // in one command when nothing else has to come between. Write-backs due are recorded by the
    // full barrier and copy pictures in GENERAL, and sample positions need a command of their
    // own: then the two stay apart.
    // SHADGT_NATIVE_SKIP_REPEAT_BARRIERS=0 keeps them apart.
    static constinit Common::ReadOnce<bool> merge_feedback_once;
    const bool merge_feedback = merge_feedback_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_SKIP_REPEAT_BARRIERS");
        return !(env && env[0] == '0');
    });
    const auto feedback_merges = [&] {
        if (!merge_feedback || !writebacks.empty()) return false;
        for (size_t i = 0; i < feedback.size(); ++i) {
            if (feedback_locations(i)) return false;
        }
        return true;
    };
    using FeedbackBarriers = boost::container::static_vector<vk::ImageMemoryBarrier2, 9>;
    const auto feedback_barriers = [&](vk::ImageLayout from, vk::ImageLayout to) {
        FeedbackBarriers barriers;
        for (const auto* entry : feedback) {
            const vk::ImageAspectFlags aspects = entry->info.props.is_depth
                ? vk::ImageAspectFlagBits::eDepth |
                      (entry->info.props.has_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlags{})
                : vk::ImageAspectFlagBits::eColor;
            barriers.push_back(vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout = entry == targets.depth && depth_feedback.read_only && from != vk::ImageLayout::eGeneral
                    ? depth_read_layout : from,
                .newLayout = entry == targets.depth && depth_feedback.read_only && to != vk::ImageLayout::eGeneral
                    ? depth_read_layout : to,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
                .subresourceRange{
                    .aspectMask = aspects,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            });
        }
        return barriers;
    };
    const auto feedback_layout = [&](vk::ImageLayout from, vk::ImageLayout to, bool with_full) {
        FeedbackBarriers barriers = feedback_barriers(from, to);
        // NEO-GTS-508: a multi-sample depth target written with the game's sample positions
        // keeps them through its layout change (VkSampleLocationsInfoEXT in its barrier).
        // Recorded with the structure built when the command runs (the ring copies no chained
        // structures). NEO-GTS-511: the positions of the depth's last write (written_locations,
        // set before each draw that writes it), on both sides of the change. These feedback-loop
        // changes are the only layout changes a game depth image goes through with its content
        // kept: the native renderer keeps images in GENERAL, the others start from UNDEFINED, and
        // DLSS and FSR copy the depth into their own images. On a 1x1-grid GPU only 4-sample and
        // larger draws whose quad pixels ask for the same positions take the game's; 2-sample
        // draws stay standard (TakesSampleLocations).
        if (with_full) {
            GlobalBarrierWith(std::span<const vk::ImageMemoryBarrier2>{barriers.data(),
                                                                       barriers.size()});
            return;
        }
        for (size_t i = 0; i < feedback.size(); ++i) {
            if (!feedback_locations(i)) {
                continue;
            }
            const SampleLocations::Pattern locations = feedback[i]->written_locations;
            s.cmd.Run([barriers, locations, i](vk::CommandBuffer cmd) mutable {
                std::array<vk::SampleLocationEXT, 64> storage;
                const vk::SampleLocationsInfoEXT info =
                    SampleLocations::ToVulkan(locations, storage);
                barriers[i].pNext = &info;
                cmd.pipelineBarrier2(vk::DependencyInfo{
                    .imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
                    .pImageMemoryBarriers = barriers.data(),
                });
            });
            return;
        }
        s.cmd.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
            .pImageMemoryBarriers = barriers.data(),
        });
    };
    // PERF-GT7-426: draws in a row that sample the depth attached for reading only (GT7's decals on the road, 34 a
    // frame in Tokyo with the pack) stay in one pass: none writes what the next one reads. Each had a pass of its
    // own behind a full barrier, twice with the sharp view. SHADGT_DEPTH_READ_RUNS=0: as before.
    static const bool depth_read_runs = [] {
        const char* env = std::getenv("SHADGT_DEPTH_READ_RUNS");
        return env ? env[0] != '0' : Common::IsGt7();
    }();
    const bool only_reads_depth = depth_read_runs && RytyVr::DepthReadRuns() && depth_feedback.read_only &&
                                  feedback.size() == 1 && feedback[0] == targets.depth && !s.hud && !in_async;
    bool same_run = false;
    if (s.fb_open) {
        same_run = only_reads_depth && s.rendering && feedback_merges() && !(indirect && s.buffers_written) &&
                   !NeedsBarrierFor(b) &&
                   std::ranges::equal(feedback_barriers(vk::ImageLayout::eGeneral, depth_read_layout), s.fb_restore,
                                      [](const auto& next, const auto& held) {
                                          return next.image == held.image && next.newLayout == held.oldLayout &&
                                                 next.subresourceRange.aspectMask == held.subresourceRange.aspectMask;
                                      });
        if (!same_run) EndRendering(); // held from here on, as after a single one
        s.fb_open = false;
    }
    if (!feedback.empty()) {
        // PERF-SGT-448: the last feedback draw left the same pictures in the same layouts, with
        // nothing recorded since: they stay, and only its writes are ordered before this draw.
        bool kept = false;
        if (s.fb_held) {
            const FeedbackBarriers in = feedback_barriers(
                vk::ImageLayout::eGeneral, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT);
            kept = std::ranges::equal(in, s.fb_restore, [](const auto& next, const auto& held) {
                return next.image == held.image && next.newLayout == held.oldLayout &&
                       next.subresourceRange.aspectMask == held.subresourceRange.aspectMask;
            });
            if (kept) {
                s.fb_held = false;
                s.cmd.Ring()->SetPreRecord(nullptr, nullptr);
            } else {
                ReleaseFeedbackHold(s);
            }
        }
        if (same_run) {
            // The depth is in the layout, the pass open.
        } else if (kept) {
            GlobalBarrier();
        } else {
            const bool merged = feedback_merges(); // PERF-SGT-447
            if (!merged) GlobalBarrier();
            feedback_layout(vk::ImageLayout::eGeneral,
                            vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT, merged);
        }
        for (u32 cb = 0; cb < targets.colors.size(); ++cb) {
            if (std::ranges::find(feedback, targets.colors[cb]) != feedback.end()) {
                targets.state.color_attachments[cb].image_layout =
                    vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
            }
        }
        if (depth_feedback.active || depth_feedback.read_only) {
            targets.state.depth_stencil_attachment.image_layout =
                depth_feedback.read_only ? depth_read_layout : vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
        }
        std::scoped_lock lock{views_mutex};
        for (const auto* entry : feedback) {
            const auto found = views.find(entry);
            if (found == views.end()) {
                continue;
            }
            for (const auto& view : found->second) {
                if (view.use != ViewUse::Sampled && view.use != ViewUse::CubeSampled) {
                    continue;
                }
                for (auto& image : b.images) {
                    if (image.imageView == *view.view) {
                        image.imageLayout = entry == targets.depth && depth_feedback.read_only
                            ? depth_read_layout : vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
                    }
                }
            }
        }
        b.key_layout = nullptr; // attachment layout changes descriptor image layouts
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    SnapProgramMips(pipeline->GetStages(), b); // DIAG-234 (diagnosis)
#endif
    // PERF-GT7-869, 870
    bool covered = false; // nothing of what the target held is left after the draw
    if ((LevelInPlace::On() || CornerInPlace::On()) && Common::IsGt7() && targets.state.num_color_attachments == 1 && targets.colors[0] && !indirect && !prepared &&
        !world_hud && !s.hud && !in_async && !use_game_taa && !raw_scene_state && !kept_result_state && !hud_black_state && !hud_white_state &&
        !hud_batched && !hud_layer && !scale_composition && !native_fsr_composition && !scale_guest_display && feedback.empty() &&
        !depth_snapshot && b.stored.empty() && !b.writes_buffers && b.gpu_writes.empty() && !b.region_writeback && !b.failed) {
        const auto* const fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (LevelInPlace::On()) DrawLevelInPlace(targets, b, fs ? fs->pgm_hash : 0);
        if (CornerInPlace::On() && !targets.level && fs && CornerInPlace::Is(fs->pgm_hash)) covered = DrawCornerInPlace(targets, b, regs, fs);
    }
    PhaseClock record_clock{stats.phase_ns[7]};
    {
        PhaseClock part{stats.record_ns[0]}; // OPT-011
        // NAT-140: a full barrier only when the draw reads what was written since the last
        // one, or draws into what was read since; a pass that draws into pictures earlier
        // passes drew waits for their attachment writes only; other passes don't wait.
        static constinit Common::ReadOnce<bool> pass_barriers_once;
        const bool pass_barriers = pass_barriers_once([] {
            const char* env = std::getenv("SHADGT_NATIVE_PASS_BARRIERS");
            return !(env && env[0] == '0');
        });
        const bool pass_change =
            !s.rendering || !(s.render == (hud_black_state ? *hud_black_state : targets.state));
        // FIX-183 (diagnosis, SHADGT_NATIVE_DRAW_BARRIER=1): a full barrier before every draw.
        static constinit Common::ReadOnce<bool> draw_barrier_once;
        const bool draw_barrier = draw_barrier_once([] {
            const char* env = std::getenv("SHADGT_NATIVE_DRAW_BARRIER");
            return env && env[0] == '1';
        });
        if (draw_barrier) {
            GlobalBarrier();
        }
        // PERF-SGT-466
        const auto targets_in = [&](const auto& uses) {
            if (uses.entries.empty()) {
                return false;
            }
            for (const auto* entry : targets.colors) {
                if (uses.Contains(entry, s.hud)) {
                    return true;
                }
            }
            return uses.Contains(targets.depth, s.hud);
        };
        // NAT-161: an indirect draw reads its arguments (and count) at the draw-indirect stage.
        // Buffers written since the last global barrier (by the dispatch that wrote them) get
        // one now, whose second scope (all commands, all memory reads) takes in indirect command
        // reads; NeedsBarrierFor asks for it too, but the arguments keep it whatever that checks.
        const bool reads_arguments = indirect && s.buffers_written;
#if !defined(NDEBUG)
        {
            // DIAG-GTS-451: which rule makes this draw's barrier, and whose draw it is.
            const auto* vs_stage = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            g_barrier_draw_vs = vs_stage ? vs_stage->pgm_hash : 0;
            g_barrier_draw_rule = NeedsBarrierFor(b)                    ? 1
                                  : reads_arguments                     ? 2
                                  : (pass_change && targets_in(s.read)) ? 3
                                                                        : 0;
        }
#endif
        // DIAG-GTS-454 (diagnosis, unsafe, SHADGT_DIAG_NO_DRAW_BARRIERS=1): no full barrier for a
        // draw that only reads what was written since the last one, to measure what those cost
        // the GPU (GT Sport's garage: ~45,000 in 10 s). Can draw wrong.
        static constinit Common::ReadOnce<bool> no_draw_barriers_once;
        const bool no_draw_barriers = no_draw_barriers_once([] {
            const char* env = std::getenv("SHADGT_DIAG_NO_DRAW_BARRIERS");
            return env && env[0] == '1';
        });
        const bool reads_written = !no_draw_barriers && NeedsBarrierFor(b);
        // FEAT-SGT-095: a repeat is given up there too.
        if (reads_written || !s.rendering || b.region_writeback) check_repeat = false;
        if (!pass_barriers) {
            if (pass_change || reads_written || reads_arguments) {
                GlobalBarrier();
            }
        } else if (reads_written || reads_arguments || (pass_change && targets_in(s.read))) {
            GlobalBarrier();
        } else if (pass_change && targets_in(s.attach_dirty)) {
            PassBarrier();
        } else if (pass_change) {
            NATIVE_DIAGNOSTIC(++stats.passes_unblocked);
        }
#if !defined(NDEBUG)
        g_barrier_draw_rule = 0; // DIAG-GTS-451
#endif
    }
    // FIX-210: a target's pending pictures (from the targets it is made of, and from the larger
    // target it is a part of) go in before the draw, which counts as drawing its whole view.
    // FEAT-SGT-089: the draw before did, and nothing was written since.
    const bool parts_synced = PassStillKept(targets);
    const bool sync_verify = parts_synced && Native::g_setup_verify.load(std::memory_order_relaxed);
    if (PartSyncOn() && !covered && (!parts_synced || sync_verify)) {
        SetupClock setup{Ctx().setup_timed, Native::MemoSetupTargetTicks};
        const u64 copies_before = stats.source_copies;
        const u64 sources_serial = Ctx().stream.resource_recording_serial; // DIAG-SGT-023
        for (size_t cb = 0; cb < targets.colors.size(); ++cb) {
            if (auto* color = const_cast<Native::ImageEntry*>(targets.colors[cb])) {
                RefreshSources(*color);
                SyncPartFromWholes(*color, targets.color_ranges[cb]);
            }
        }
        resolve_recorded |= Ctx().stream.resource_recording_serial != sources_serial;
        if (sync_verify) {
            Native::MemoCount(Native::MemoPassVerified);
            if (stats.source_copies != copies_before ||
                Ctx().stream.resource_recording_serial != sources_serial) {
                Native::MemoCount(Native::MemoPassDiffered);
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-089: a kept target had pictures to be copied in");
                }
            }
        }
        if (stats.source_copies != copies_before) {
#if !defined(NDEBUG)
            g_barrier_draw_rule = 4; // DIAG-GTS-451
#endif
            GlobalBarrier(); // the copies are done before the draw writes the targets
        }
    }
    Native::OrderedTiming::NoteResolve(resolve_recorded); // DIAG-SGT-023
    // DIAG-SGT-023: the rest of the draw is the encode side (ends with the draw's scope).
    Native::OrderedTiming::Scope encode_phase{Native::OrderedTiming::EncodePhase};
    // PERF-SGT-463: the draw's commands (about six) are published to the command thread together
    // when the draw is recorded, not one by one: each publication is a full-barrier store and a
    // read of the sleeping flag on a line the command thread spins on. GT7's paused Tokyo
    // cockpit replay: 56% fewer publications, the encode phase 8-9% shorter. Anything that waits
    // for the command thread publishes first. SHADGT_DRAW_PUBLISH_ONCE=0: one by one, as before.
    static constinit Common::ReadOnce<bool> publish_once_once;
    const bool publish_once = publish_once_once([] {
        const char* env = std::getenv("SHADGT_DRAW_PUBLISH_ONCE");
        return !(env && env[0] == '0');
    });
    struct RingHold {
        CommandRing* ring;
        explicit RingHold(CommandRing* ring_) : ring{ring_} {
            if (ring) ring->Hold();
        }
        ~RingHold() {
            if (ring) ring->Release();
        }
        RingHold(const RingHold&) = delete;
        RingHold& operator=(const RingHold&) = delete;
    } ring_hold{publish_once ? r.scheduler.CommandThreadRing() : nullptr};
    auto* parallel=FindParallelRuntime(this);
    const auto partition_mode=parallel && parallel->applied_mode.Enabled()?1u:0u;
    RecordPartitionEndGuard end_partition_guard{parallel?&parallel->record_partition[partition_mode][4]:nullptr};
    RecordPartitionClock admission_partition{parallel?&parallel->record_partition[partition_mode][0]:nullptr};
    // Narrow upper bound only; no draw eligibility is enabled. Unknown query,
    // alias and lifetime constraints are not established by these counters.
    if (ParallelEligibilityEnabled()) {
        if (parallel_eligibility_owner != this) { parallel_eligibility_stats={}; parallel_eligibility_owner=this; }
        auto& probe=parallel_eligibility_stats;
        if (!s.rendering || !(s.render==targets.state)) probe.Flush();
        ++probe.observed;
        const auto& depth=targets.state.depth_stencil_attachment;
        const bool in_race=RytyGtsInRace();
        probe.race+=in_race; probe.nonindexed+=!quad_list && !is_indexed;
        probe.single_color+=targets.state.num_color_attachments==1;
        probe.no_clear+=targets.state.num_color_attachments==1 && !targets.state.color_attachments[0].is_clear;
        probe.no_depth+=!depth.has_depth && !depth.has_stencil; probe.no_descriptors+=b.writes.empty();
        probe.no_storage+=!b.writes_buffers && b.stored.empty(); probe.no_feedback+=!has_feedback;
        const bool eligible=in_race && !r.FrameDumpActive() && !quad_list && !is_indexed &&
            targets.state.num_color_attachments==1 && !targets.state.color_attachments[0].is_clear &&
            !depth.has_depth && !depth.has_stencil && b.writes.empty() && !b.writes_buffers &&
            b.stored.empty() && !has_feedback;
        if (eligible) {++probe.eligible;++probe.current;} else probe.Flush();
    }
    // Experimental first subset: a complete, descriptor-free, vertexless color
    // scope. Every eligibility uncertainty falls back to the existing recorder.
    // Declared after GiveBack: an uncommitted draw flushes before prepared owners
    // and the renderer mutex are released, including during exception unwinding.
    struct PendingDrawGuard {
        PendingDescriptorUpdates* pending;vk::Device device;bool committed{};
        ~PendingDrawGuard() noexcept {if(pending && !committed)pending->Flush(device,PendingDescriptorUpdates::Abandoned);}
    } pending_draw_guard{parallel?&parallel->descriptor_updates:nullptr,r.instance.GetDevice()};
    static const bool natural_boundary_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_NATURAL_BOUNDARY");return p && p[0]=='1' && !p[1];}();
    bool preclosed_serial_scope=false;
    bool serial_split_started=false;
    bool serial_split_prebound=false;
    const auto cancel_empty_split=[&]() noexcept {
        if(!serial_split_started || !parallel || !parallel->active || !parallel->active->draws.empty())return;
        NATIVE_DIAGNOSTIC(++parallel->pass_closure.empty_aborts[parallel->pass_closure.origin]);
        parallel->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::Abandoned);
        if(!parallel->sync_pins.CancelEmpty(parallel->pin_slot))std::terminate();
        parallel->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
        parallel->scratch_draws.swap(parallel->active->draws);
        parallel->active.reset();parallel->lease.reset();s.rendering=false;
        s.dynamic.Invalidate();s.pipelines.Invalidate();s.vertex_state_known=false;
    };
    struct EmptySplitGuard {
        const decltype(cancel_empty_split)& cancel;
        ~EmptySplitGuard() noexcept {cancel();}
    } empty_split_guard{cancel_empty_split};
    if(parallel && !parallel->closing && parallel->applied_mode.Enabled() && natural_boundary_enabled) {
        preclosed_serial_scope=Native::Parallel::CloseChangedSerialScope(true,bool(parallel->active),s.rendering,s.render,targets.state,[&]{EndRendering();});
        if(preclosed_serial_scope)NATIVE_DIAGNOSTIC(++parallel->natural_preclosed);
    }
    bool parallel_draw=false;
    bool parallel_index_safe=false;u64 parallel_index_bytes=0;
    ParallelBindingCapture parallel_bindings{};
    bool parallel_late_bind=false; // PERF-GTS-398
    std::shared_ptr<const DescriptorSnapshot> parallel_push_writes;
    std::size_t parallel_descriptor_bytes=0;
    u32 parallel_required_sets=0;
    PreparedDraw::CpuProof* worker_result=nullptr;
    bool worker_identity=false;
    // Producer totals cover every ordinary row, including descriptor-cache hits.
    // Match each bounded group span before using them with the live structure proof.
    // Like known_structure, this relies on published row metadata remaining immutable.
    const auto set_count_proof=[&] {
        if(!worker_identity || !worker_result->descriptor_structure || !worker_result->counts_valid ||
           !b.groups_ready || worker_result->counts_push!=pipeline->PushSet())return;
        for(size_t i=0;i<b.grouped_writes.size();++i)
            if(worker_result->group_data[i]!=b.grouped_writes[i].data() || worker_result->group_sizes[i]!=b.grouped_writes[i].size())return;
        parallel_bindings.counts_proven=true;
        parallel_bindings.ordinary_writes=worker_result->ordinary_writes;
        parallel_bindings.ordinary_buffers=worker_result->ordinary_buffers;
        parallel_bindings.ordinary_images=worker_result->ordinary_images;
    };
    // NAT-161 indirect draws and GT7-UW HUD draws stay on the serial recorder.
    if(parallel && !parallel->closing && parallel->applied_mode.Enabled() && !indirect && !hud_black_state && !scale_guest_display) {
#if !defined(NDEBUG)
        static const bool whole_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_WHOLE_PREFLIGHT");return p && p[0]=='1' && p[1]=='\0';}();
        const bool whole_sample=whole_enabled && ((++parallel->whole_seq & 127u)==0);
        u64 whole_cpu_begin=0,whole_cpu_end=0;
        const bool whole_cpu_started=whole_sample && DescriptorThreadCpu100ns(whole_cpu_begin);
        const auto whole_begin=whole_sample?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};

#else
        constexpr bool whole_sample=false;
#endif
        WholePhaseTimer whole_phases{parallel->whole_phases,whole_sample};
        NATIVE_DIAGNOSTIC(++parallel->considered);
        const auto& fast_depth=targets.state.depth_stencil_attachment;
        const bool extended=ParallelExtendedEnabled();
        bool any_clear=targets.state.color_attachments[0].is_clear;
        if(extended) {
            any_clear=fast_depth.depth_clear || fast_depth.stencil_clear;
            for(u32 i=0;i<targets.state.num_color_attachments && i<targets.state.color_attachments.size();++i)any_clear|=targets.state.color_attachments[i].is_clear;
        }
        const bool prohibited_clear=any_clear;
        const bool fast_race=RytyGtsInRace(),fast_patch=EmulatorSettings.IsPatchShaders();
        const bool fast_trace=r.FrameDumpActive() || SceneTrace::Id() || Native::GpuCheckpoints::Requested() ||
            GpuMarkers::On(); // DIAG-SGT-473: marked draws take the serial path
        const bool inline_safe=bool(parallel->active) && pipeline->LdsEmulation()==0 && fast_race && !fast_trace && !prohibited_clear && !has_feedback &&
            !scale_composition && !native_fsr_composition;
#if !defined(NDEBUG)
        static const bool serial_audit=[] {const char* p=std::getenv("SHADGT_PARALLEL_SERIAL_AUDIT");return p && p[0]=='1' && p[1]=='\0';}();
#else
        constexpr bool serial_audit=false;
#endif
        // Split only a matching scope whose attachments need LOAD on continuation.
        bool split_clear=fast_depth.depth_clear || fast_depth.stencil_clear;
        for(u32 i=0;i<targets.state.num_color_attachments && i<targets.state.color_attachments.size();++i)
            split_clear|=targets.state.color_attachments[i].is_clear;
        const bool same_serial_scope=s.rendering && !parallel->active && s.render==targets.state;
        const bool split_candidate=same_serial_scope && !split_clear;
        const bool serial_scope_bypass=!serial_audit && s.rendering && !parallel->active && !split_candidate;
        // Do not build a captured pass when even its prefix and pass nodes
        // cannot fit. Recheck on later serial draws as retired nodes may free.
        const bool no_pass_room=!parallel->active && !parallel->coordinator->HasRoomForPass();
        bool fast_reject=pipeline->LdsEmulation()!=0 || no_pass_room || serial_scope_bypass || !fast_race || fast_patch || fast_trace || quad_list || quad_triangles ||
            (!extended && is_indexed) || scale_composition || native_fsr_composition ||
            (!extended && targets.state.num_color_attachments!=1) || targets.state.num_color_attachments>8 || prohibited_clear ||
            (!extended && (fast_depth.has_depth || fast_depth.has_stencil || bool(vi->index_buffer))) ||
            has_feedback || !prepared || !from_prepared ||
            prepared->pipeline!=pipeline || !prepared->pipeline_keepalive ||
            b.writes_buffers || !b.gpu_writes.empty() || !b.stored.empty();
        // UI/stream preparation may retire mirrors after vertex commit. Do not
        // inspect prepared owner pointers if any prepared range changed since.
        // The recorder owns log writes. Reuse only a successful check from this
        // Draw while its sequence is unchanged; otherwise scan the original ranges.
        if(!fast_reject && (prepared->unmap_gen!=unmap_generation.load(std::memory_order_acquire) ||
           prepared->sampler_drops!=samplers_dropped.load(std::memory_order_acquire) || // FIX-GTS-503
           !(from_prepared && buffer_freshness_certified && buffer_log.Seq()==buffer_freshness_seq) &&
           !PreparedBuffersUntouched(*prepared,prepared->buffer_seq))) fast_reject=true;
        if(fast_reject) {
            NATIVE_DIAGNOSTIC(++parallel->fast_rejected);if(no_pass_room)NATIVE_DIAGNOSTIC(++parallel->no_pass_room_rejected);if(extended && any_clear)NATIVE_DIAGNOSTIC(++parallel->extended_clear_rejected);if(serial_scope_bypass)NATIVE_DIAGNOSTIC(++parallel->serial_scope_bypassed);
            if(ParallelGateDiagEnabled()) {
                // Bit 25 means deeper stage/view/alias/descriptor checks were not examined.
                u64 mask=u64{1}<<25;if(serial_scope_bypass)mask|=u64{1}<<26;const auto fail=[&](u32 bit,bool bad){if(bad)mask|=u64{1}<<bit;};
                fail(27,no_pass_room);fail(0,!fast_race);fail(1,fast_patch);fail(2,fast_trace);fail(4,has_feedback);
                fail(5,!extended && targets.state.num_color_attachments!=1);fail(6,prohibited_clear);
                fail(7,!extended && (fast_depth.has_depth || fast_depth.has_stencil));fail(8,quad_list || quad_triangles || (!extended && is_indexed));
                fail(9,scale_composition || native_fsr_composition);fail(12,!extended && bool(vi->index_buffer));
                fail(13,!prepared || !from_prepared || prepared->pipeline!=pipeline || !prepared->pipeline_keepalive);
                fail(23,b.writes_buffers || !b.gpu_writes.empty() || !b.stored.empty());parallel->gates.Add(mask,true);
            }
            parallel->FinishSerialEligibleRun();
            if(parallel->active && !ContinueSmallParallelPass(targets.state,CloseFast,inline_safe)) {
                EndRendering(CloseFast);PassBarrier();
            }
        } else {
        whole_phases.Next(1);
        worker_result = parallel && prepared && from_prepared && prepared->pipeline==pipeline ? &prepared->cpu_proof : nullptr;
        worker_identity = worker_result && worker_result->prepared_identity==prepared &&
            worker_result->pipeline_identity==pipeline && worker_result->pipeline_layout==pipeline->GetLayout() &&
            worker_result->writes_data==b.writes.data() && worker_result->writes_size==b.writes.size() &&
            worker_result->buffers_data==b.buffers.data() && worker_result->buffers_size==b.buffers.size() &&
            worker_result->images_data==b.images.data() && worker_result->images_size==b.images.size();
        const auto& db=targets.state.depth_stencil_attachment;
        // These draw-local requirements are mandatory in cheap_eligible below.
        // Avoid region/mirror scans for draws that can never be admitted.
        const bool vertex_preflight= !quad_list && !quad_triangles && (extended || !is_indexed) &&
            !scale_composition && !native_fsr_composition && (extended || targets.state.num_color_attachments==1) &&
            !prohibited_clear && (extended || (!db.has_depth && !db.has_stencil && !vi->index_buffer)) &&
            !has_feedback && prepared && from_prepared &&
            prepared->pipeline==pipeline && prepared->pipeline_keepalive;
        const bool vertex_requested=ParallelVertexEnabled();
        const bool has_vertex_input=!vi->buffers.empty() || !vi->input_bindings.empty() || !vi->attributes.empty();
        bool vertex_safe=!has_vertex_input && vi->offsets.empty() && vi->sizes.empty() && vi->strides.empty() && (extended || !vi->index_buffer);
        bool vertex_shape_ok=false,vertex_binding_ok=true,vertex_pnext_ok=true,vertex_owner_missing=false;
        bool native_vi_receipt_used=false,native_vi_attempted=false,native_upload_receipt_used=false,native_upload_attempted=false;size_t native_vertex_skipped=0;
        const bool native_receipt_valid=trusted && from_prepared && prepared && worker_identity &&
            prepared->proof_context && prepared->proof_context==parallel->prepared_proof_context &&
            prepared->proof_context->Valid(prepared->proof_mode_state) &&
            prepared->unmap_gen==unmap_generation.load(std::memory_order_acquire) &&
            buffer_freshness_certified && buffer_log.Seq()==buffer_freshness_seq;
        const bool known_shape=worker_identity && worker_result->vertex_identity==vi &&
            worker_result->vertex_buffers_data==vi->buffers.data() && worker_result->vertex_buffers_size==vi->buffers.size() && worker_result->vertex_shape;
        if(vertex_requested && has_vertex_input && vertex_preflight &&
           prepared->has_vertices && prepared->vertex_index.get()==vi &&
            (known_shape || (vi->buffers.size()<=32 && vi->input_bindings.size()<=32 && vi->attributes.size()<=32 &&
           vi->buffers.size()==vi->offsets.size() && vi->buffers.size()==vi->sizes.size() &&
           vi->buffers.size()==vi->strides.size() && !vi->buffers.empty() &&
            vi->buffers.size()==vi->input_bindings.size() && vi->buffers.size()==vi->attributes.size()))) {
            vertex_shape_ok=true;vertex_safe=true;
            if (known_shape) {vertex_binding_ok=worker_result->vertex_bindings;vertex_pnext_ok=worker_result->vertex_pnext;NATIVE_DIAGNOSTIC(++parallel->producer_vertex_hits);}
            else {
                for(std::size_t i=0;i<vi->buffers.size();++i)
                    if(vi->input_bindings[i].binding!=i || vi->attributes[i].binding!=i)vertex_binding_ok=false;
                for(const auto& x:vi->input_bindings) if(x.pNext)vertex_pnext_ok=false;
                for(const auto& x:vi->attributes) if(x.pNext)vertex_pnext_ok=false;
            }
            vertex_safe=vertex_binding_ok && vertex_pnext_ok;
            const bool native_vertex=vertex_safe && known_shape && native_receipt_valid && prepared->native_vertex_receipt;
            if(native_vertex) {native_vi_receipt_used=true;native_vertex_skipped=vi->buffers.size();}
            if(!native_vertex) {
            const Region* vertex_region_hint=nullptr;
            const Mirror* vertex_mirror_hint=nullptr;
            vk::Buffer vertex_handle_hint{};
            // Direct vertex ranges are appended in binding order by PrepareVertices.
            // This is only a scan hint; every candidate still gets a live proof.
            std::size_t vertex_direct_hint=0;
            for(std::size_t i=0;i<vi->buffers.size() && vertex_safe;++i) {
                const auto handle=vi->buffers[i];const auto offset=vi->offsets[i],size=vi->sizes[i];
                bool owned=false;
                const auto matches=[&](const auto* value){
                    if(!value || !value->buffer || !handle || !size)return false;
                    if(vk::Buffer{Handle<VkBuffer_T>(value->buffer->NativeHandle())}!=handle)return false;
                    const u64 capacity=value->buffer->Size();return offset<=capacity && size<=capacity-offset;
                };
                if(handle==vertex_handle_hint)
                    owned=matches(vertex_region_hint) || matches(vertex_mirror_hint);
                if(!owned) {
                    vertex_region_hint=nullptr;vertex_mirror_hint=nullptr;vertex_handle_hint=vk::Buffer{};
                    for(const auto& region:prepared->regions) if(matches(region.region)){owned=true;vertex_region_hint=region.region;break;}
                    if(!owned)for(const auto* mirror:prepared->mirrors)if(matches(mirror)){owned=true;vertex_mirror_hint=mirror;break;}
                    if(owned)vertex_handle_hint=handle;
                }
                if(!owned && handle && size && ParallelDirectVertexEnabled() && ParallelD2Enabled() &&
                   prepared->in_place.size()<=32) {
                    auto* direct=r.buffer_cache.GetDirectMemory();
                    auto candidate=vertex_direct_hint;
                    if(direct) for(std::size_t n=0;n<prepared->in_place.size();++n) {
                        const auto& [address,bytes]=prepared->in_place[candidate];
                        const auto next=candidate+1==prepared->in_place.size()?0:candidate+1;
                        if(bytes!=size){candidate=next;continue;}
                        NATIVE_DIAGNOSTIC(++parallel->vertex_direct_attempts);
                        u32 parts=0;bool exact=false;
                        const bool covered=direct->TryForEachPart(address,bytes,
                            [&] {return VideoCore::ParallelDirectViewCoherent(direct,address,bytes);},
                            [&](const VideoCore::Buffer& source,u64 source_offset,u64 part_offset,u64 length) {
                                ++parts;exact=source.Handle()==handle && source_offset==offset && part_offset==0 && length==bytes;
                            });
                        if(covered && parts==1 && exact){
                            owned=true;NATIVE_DIAGNOSTIC(++parallel->vertex_direct_matches);
                            vertex_direct_hint=next;
                            break;
                        }
                        candidate=next;
                    }
                }
                if(!owned){vertex_owner_missing=true;vertex_safe=false;}
            }
            }
        }
        if(vertex_requested && has_vertex_input) {
            if(vertex_preflight) {native_vi_attempted=true;NATIVE_DIAGNOSTIC(++parallel->native_vi_attempts);}
            NATIVE_DIAGNOSTIC(++parallel->vertex_candidates);
            if(vertex_preflight) {
                NATIVE_DIAGNOSTIC(++parallel->vertex_preflight_draws);
                if(!vertex_shape_ok)NATIVE_DIAGNOSTIC(++parallel->vertex_bad_structure);
                else if(!vertex_binding_ok)NATIVE_DIAGNOSTIC(++parallel->vertex_bad_binding);
                else if(!vertex_pnext_ok)NATIVE_DIAGNOSTIC(++parallel->vertex_bad_pnext);
                else if(vertex_owner_missing)NATIVE_DIAGNOSTIC(++parallel->vertex_unknown_backing);
                if(prepared && !prepared->in_place.empty())NATIVE_DIAGNOSTIC(++parallel->vertex_direct_ranges);
            }
            if(vertex_safe)NATIVE_DIAGNOSTIC(++parallel->vertex_backing_pass);
        }
        whole_phases.Next(2);
        bool stages_safe=true,resource_key_known=true;
        const auto& stage_summary=pipeline->GetParallelStageSummary();
        // An older seed/shadow can retain unknown flags after the same canonical
        // identity recovers them. Preserve the original live gate for that draw.
        const bool draw_stages_known=stage_summary.known && std::ranges::all_of(pipeline->GetStages(),[](const auto* stage) {
            return !stage || (stage->attribute_flags_known && stage->resource_usage_known);
        });
        if(draw_stages_known) {
            stages_safe=stage_summary.safe &&
                (!stage_summary.vertex_fetch || (vertex_requested && has_vertex_input && vertex_safe)) &&
                (!stage_summary.uses_direct || ParallelD2Enabled());
        } else for(const auto* stage:pipeline->GetStages()) if(stage) {
            if(!stage->resource_usage_known) resource_key_known=false;
            if(!stage->fmasks.empty() || !stage->attribute_flags_known || !stage->resource_usage_known || stage->translation_failed ||
             (stage->sw_stage!=Shader::SwStage::Vertex && stage->sw_stage!=Shader::SwStage::Fragment) ||
             (stage->has_fetch_shader && !(vertex_requested && has_vertex_input && vertex_safe && stage->sw_stage==Shader::SwStage::Vertex)) || stage->uses_patches || stage->uses_dma ||
             (stage->uses_direct && !ParallelD2Enabled()) ||
             stage->has_storage_images || stage->uses_shader_clock ||
             std::ranges::any_of(stage->buffers,[](const auto& buffer){return buffer.is_written;})) stages_safe=false;
        }
        if(!resource_key_known) NATIVE_DIAGNOSTIC(++parallel->unknown_resource_key);
        // Submission-window N protects only views actually tracked by the native
        // registry; the epoch token itself is not an owning image reference.
        whole_phases.Next(3);
        bool native_attachment=true;
        {
            std::scoped_lock views_lock{views_mutex};
            const auto tracked=[&](const Native::ImageEntry* entry,vk::ImageView handle) {
                if(!entry || !handle)return false;
                const auto found=views.find(entry);
                return found!=views.end() && std::ranges::any_of(found->second,[&](const auto& view){return view.use==ViewUse::Attachment && *view.view==handle;});
            };
            for(u32 i=0;i<targets.state.num_color_attachments;++i) {
                const auto handle=targets.state.color_attachments[i].image_view;
                if(handle ? !tracked(targets.colors[i],handle) : bool(targets.colors[i]))native_attachment=false;
            }
            if(db.has_depth || db.has_stencil) {
                if(!tracked(targets.depth,db.image_view))native_attachment=false;
            } else if(extended && (targets.depth || db.image_view))native_attachment=false;
            if(!extended && (!targets.colors[0] || !targets.state.color_attachments[0].image_view))native_attachment=false;
        }
        std::array<Native::Parallel::GuestImageRange,9> writable_ranges{};std::size_t writable_count=0;
        if(extended) {
            for(u32 i=0;i<targets.state.num_color_attachments;++i)if(const auto* e=targets.colors[i])
                writable_ranges[writable_count++]={e->info.guest_address,e->info.guest_size};
            if(targets.depth)writable_ranges[writable_count++]={targets.depth->info.guest_address,targets.depth->info.guest_size};
        }
        bool sampled_alias=extended && !Native::Parallel::WritableRangesDisjoint(writable_ranges,writable_count);
        for(const auto* sampled:b.sampled) {
            if(!sampled || !sampled->info.guest_size || (extended && !Native::Parallel::ValidGuestImageRange({sampled->info.guest_address,sampled->info.guest_size}))){sampled_alias=true;break;}
            const auto overlaps=[&](const Native::ImageEntry* target) {
                if(!target)return false;const u64 a=sampled->info.guest_address,as=sampled->info.guest_size;
                const u64 t=target->info.guest_address,ts=target->info.guest_size;
                return !ts || (a<=t ? t-a<as : a-t<ts);
            };
            for(const auto* target:targets.colors)if(overlaps(target)){sampled_alias=true;break;}
            if(extended && overlaps(targets.depth))sampled_alias=true;
            if(sampled_alias)break;
        }
        // Match the committed index packet to the exact prepared guest interval
        // and a currently tracked backing. The worker retains handles only.
        bool index_safe=!is_indexed && !vi->index_buffer;
        u64 checked_index_bytes=0;
        if(extended && is_indexed && prepared && prepared->has_vertices && prepared->vertex_index.get()==vi &&
           prepared->indexed && prepared->index_offset==index_offset && vi->index_buffer && vi->index_count==regs.num_indices &&
           (vi->index_type==vk::IndexType::eUint16 || vi->index_type==vk::IndexType::eUint32)) {
            const u64 element=vi->index_type==vk::IndexType::eUint16?2:4;
            const u64 base=regs.index_base_address.Address<VAddr>();
            const u64 address=prepared->index_address;
            if(Native::Parallel::PreparedIndexRange(base,index_offset,regs.num_indices,element,address,vi->index_offset,checked_index_bytes)) {
                if(!native_vi_attempted){native_vi_attempted=true;NATIVE_DIAGNOSTIC(++parallel->native_vi_attempts);}
                const auto matches=[&](const auto* value){
                    if(!value || !value->buffer || vk::Buffer{Handle<VkBuffer_T>(value->buffer->NativeHandle())}!=vi->index_buffer)return false;
                    return Native::Parallel::PreparedIndexBacking(address,checked_index_bytes,value->begin,value->end,vi->index_offset,value->buffer->Size());
                };
                if(native_receipt_valid && prepared->native_index_receipt) {index_safe=true;native_vi_receipt_used=true;}
                else {
                    for(const auto& use:prepared->regions)if(matches(use.region)){index_safe=true;break;}
                    if(!index_safe)for(const auto* mirror:prepared->mirrors)if(matches(mirror)){index_safe=true;break;}
                }
                if(!index_safe && ParallelDirectVertexEnabled() && ParallelD2Enabled()) {
                    auto* direct=r.buffer_cache.GetDirectMemory();
                    if(direct && std::ranges::any_of(prepared->in_place,[&](const auto& part){return part.first==address && part.second==checked_index_bytes;})) {
                        u32 parts=0;bool exact=false;
                        const bool covered=direct->TryForEachPart(address,checked_index_bytes,
                            [&]{return VideoCore::ParallelDirectViewCoherent(direct,address,checked_index_bytes);},
                            [&](const VideoCore::Buffer& source,u64 source_offset,u64 part_offset,u64 length){++parts;exact=source.Handle()==vi->index_buffer && source_offset==vi->index_offset && !part_offset && length==checked_index_bytes;});
                        index_safe=covered && parts==1 && exact;
                    }
                }
            }
        }
        if(!b.buffers.empty())NATIVE_DIAGNOSTIC(++parallel->buffer_rejected);
        if(sampled_alias)NATIVE_DIAGNOSTIC(++parallel->alias_rejected);
        const bool cheap_eligible=native_attachment && !sampled_alias && !EmulatorSettings.IsPatchShaders() && RytyGtsInRace() &&
            !r.FrameDumpActive() && !SceneTrace::Id() && !Native::GpuCheckpoints::Requested() && !GpuMarkers::On() &&
            !quad_list && !quad_triangles && (extended || !is_indexed) && !scale_composition && !native_fsr_composition &&
            (extended || targets.state.num_color_attachments==1) && !prohibited_clear &&
            (extended || (!db.has_depth && !db.has_stencil)) && !has_feedback && vertex_safe && index_safe &&
            prepared && from_prepared && prepared->pipeline==pipeline && prepared->pipeline_keepalive && stages_safe;
        bool descriptor_safe=cheap_eligible && !b.writes_buffers && b.gpu_writes.empty() && b.stored.empty();
        u32 descriptor_fail_reason=0;
#if !defined(NDEBUG)
        const bool sample_preflight=descriptor_safe && ((++parallel->preflight_seq & 127u)==0);
        const bool phase_sample=sample_preflight && ParallelProofPhaseEnabled();
        u64 preflight_cpu_begin=0,preflight_cpu_end=0;
        const bool preflight_cpu_started=sample_preflight && DescriptorThreadCpu100ns(preflight_cpu_begin);
        const auto preflight_begin=sample_preflight?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};

#else
        constexpr bool sample_preflight=false;
        constexpr bool phase_sample=false;
#endif
        whole_phases.Next(4);
        if(descriptor_safe && !b.writes.empty()) {
            try {
                constexpr std::size_t MaxSnapshotBytes=64*1024;
                // Inspect ordinary writes in place; only the push group is copied.
                const auto image_infos=std::span<const vk::DescriptorImageInfo>{b.images.data(),b.images.size()};
                const auto buffer_infos=std::span<const vk::DescriptorBufferInfo>{b.buffers.data(),b.buffers.size()};
                static const bool reuse_stage_proof=[] {const char* p=std::getenv("SHADGT_PARALLEL_DRAW_PROOF_REUSE");return p && p[0]=='1' && !p[1];}();
                std::optional<Native::Parallel::PerDrawStageProof<Shader::Info,Shader::MaxStageTypes-1>> stage_proof;
                if(reuse_stage_proof)stage_proof.emplace();
                static const bool view_proof_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_VIEW_PROOF_INDEX");return p && p[0]=='1' && !p[1];}();
                static const bool wanted_view_filter=[] {const char* p=std::getenv("SHADGT_PARALLEL_WANTED_VIEW_FILTER");return p && p[0]=='1' && !p[1];}();
#if !defined(NDEBUG)
                static const bool view_sample_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_VIEW_PROOF_SAMPLE");return p && p[0]=='1' && !p[1];}();
#else
                constexpr bool view_sample_enabled=false;
#endif
                const bool sample_view=view_sample_enabled && ((++parallel->view_sample.sequence & 127u)==0);
                Native::Parallel::ViewProofStats local_view_stats{};const bool gate_view=ParallelGateDiagEnabled();
                Native::Parallel::PerDrawViewProof<vk::ImageView> view_proof{sample_view?&local_view_stats:(gate_view?&parallel->view_proof_stats:nullptr),wanted_view_filter};
                const auto note_view_cardinality=[&](std::size_t n) {if(sample_view)NATIVE_DIAGNOSTIC(++parallel->view_sample.cardinality[n==0?0:n==1?1:n==2?2:n<=4?3:n<=8?4:n<=16?5:n<=32?6:n<=64?7:n<=128?8:9]);};
                const bool known_structure=worker_identity && worker_result->descriptor_structure;
                const bool image_batch=known_structure && (worker_result->image_seal_mask[0] || worker_result->image_seal_mask[1]) &&
                    worker_result->image_seal_owner==this && !has_feedback && prepared->proof_context &&
                    prepared->proof_context==parallel->prepared_proof_context &&
                    prepared->proof_context->Valid(prepared->proof_mode_state) &&
                    sampler_cache_epoch.load(std::memory_order_acquire)==worker_result->image_seal_epoch;
                if(!image_batch)NATIVE_DIAGNOSTIC(++parallel->image_batch_fallbacks);
                size_t image_batch_infos=0;
                const bool known_actions=known_structure && prepared->descriptor_actions.size()==b.writes.size();
                const auto current_stages=pipeline->GetStages();
                bool known_stage_schema=known_actions;
                if(known_stage_schema)for(size_t si=0;si<worker_result->stages.size();++si) {
                    const auto* stage=si<current_stages.size()?current_stages[si]:nullptr;
                    const auto& schema=worker_result->stages[si];
                    if((stage && !stage->identity) || (stage ? stage->identity : 0)!=schema.identity ||
                       (stage ? stage->buffers.size() : 0)!=schema.count){known_stage_schema=false;break;}
                }
                bool buffer_prefix=false;
                if(prepared && from_prepared) {
                    NATIVE_DIAGNOSTIC(++parallel->buffer_prefix_attempts);
                    if(prepared->buffer_prefix_sealed) {
                        const auto prefix=b.buffers.size();
                        buffer_prefix=trusted && known_structure && known_actions && known_stage_schema && prefix<=128 && prefix<=b.writes.size() &&
                            prepared->proof_context && prepared->proof_context==parallel->prepared_proof_context &&
                            prepared->proof_context->Valid(prepared->proof_mode_state) &&
                            prepared->unmap_gen==unmap_generation.load(std::memory_order_acquire) &&
                            buffer_freshness_certified && buffer_log.Seq()==buffer_freshness_seq &&
                            (!prepared->buffer_prefix_clip || (ParallelReadonlyDescriptorEnabled() && !regs.clipper_control.user_clip_plane_enable));
                        if(buffer_prefix && prepared->buffer_prefix_direct) {
                            const auto* direct=r.buffer_cache.GetDirectMemory();
                            buffer_prefix=direct==prepared->buffer_prefix_direct && direct && r.instance.GetDevice() &&
                                direct->L1Address()==prepared->buffer_prefix_l1 && direct->ZeroPageAddress()==prepared->buffer_prefix_zero;
                            if(buffer_prefix && !prepared->buffer_prefix_ranges.empty() &&
                               !VideoCore::ParallelDirectViewsCoherent(direct,std::span{prepared->buffer_prefix_ranges.data(),prepared->buffer_prefix_ranges.size()})) {
                                NATIVE_DIAGNOSTIC(++parallel->buffer_prefix_coherence_misses);buffer_prefix=false;
                            }
                        }
                        // CommitPrepared is the sole writer of these buffer infos after
                        // publication; a new list or Splice invalidates this receipt.
                        if(buffer_prefix && !prepared->uploads.empty()) {
                            native_upload_attempted=true;NATIVE_DIAGNOSTIC(++parallel->native_upload_attempts);
                            native_upload_receipt_used=prepared->upload_receipt_incarnation &&
                                prepared->upload_receipt_incarnation==s.upload_incarnation;
                        }
                        if(buffer_prefix)for(const auto& upload:prepared->uploads) {
                            if(upload.info>=prefix) {buffer_prefix=false;break;}
                            const auto& info=b.buffers[upload.info];
                            if(info.range!=upload.size || !info.range || info.range==VK_WHOLE_SIZE ||
                               (!native_upload_receipt_used && !std::ranges::any_of(s.chunks,[&](const auto& chunk) {
                                   if(!chunk.buffer || !chunk.buffer->Mapped() ||
                                      vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())}!=info.buffer)return false;
                                   const u64 size=chunk.buffer->Size();return info.offset<=size && info.range<=size-info.offset;
                               }) && !AheadRetained(*prepared,upload.info,info))) {buffer_prefix=false;break;} // FIX-GTS-393
                        }
                        if(!buffer_prefix)native_upload_receipt_used=false;
                    }
                    if(buffer_prefix)NATIVE_DIAGNOSTIC(++parallel->buffer_prefix_accepts);else NATIVE_DIAGNOSTIC(++parallel->buffer_prefix_fallbacks);
                }
                if(known_structure)NATIVE_DIAGNOSTIC(++parallel->producer_structure_hits);
                if(known_actions)NATIVE_DIAGNOSTIC(++parallel->producer_action_hits);
                if(known_stage_schema)NATIVE_DIAGNOSTIC(++parallel->producer_stage_schema_hits);
                struct DrawTableCache {const std::byte* data{};std::size_t size{};const void* owner{};u64 l1{},zero{};};
                std::array<DrawTableCache,Shader::MaxStageTypes-1> table_cache{};
                whole_phases.Next(5);
                std::size_t action_index=buffer_prefix?b.buffers.size():0, action_upload_lookups=0;
                const auto low_mask=[](size_t n) {return n==64 ? ~u64{0} : (u64{1}<<n)-1;};
                bool image_bitmap=image_batch && worker_result->image_seal_infos && worker_result->image_seal_infos<=SIZE_MAX &&
                    b.writes.size()<=128 && action_index<=b.writes.size();
                std::array<u64,2> pending{};
                if(image_bitmap) {
                    for(size_t word=0;word<2;++word) {
                        const size_t base=word*64;
                        const size_t before=action_index<=base?0:std::min<size_t>(64,action_index-base);
                        const size_t used=b.writes.size()<=base?0:std::min<size_t>(64,b.writes.size()-base);
                        if(worker_result->image_seal_mask[word] & low_mask(before))image_bitmap=false;
                        pending[word]=~worker_result->image_seal_mask[word] & low_mask(used) & ~low_mask(before);
                    }
                }
                if(image_bitmap) {
                    image_batch_infos=worker_result->image_seal_infos;
                    NATIVE_DIAGNOSTIC(++parallel->image_bitmap_draws);NATIVE_DIAGNOSTIC(parallel->image_bitmap_rows+=worker_result->image_seal_rows);
                }
                size_t linear_row=action_index, word=0;
                const auto next_row=[&]() -> size_t {
                    if(!image_bitmap)return linear_row<b.writes.size()?linear_row++:b.writes.size();
                    while(word<2 && !pending[word])++word;
                    if(word==2)return b.writes.size();
                    const size_t row=word*64+std::countr_zero(pending[word]);
                    pending[word]&=pending[word]-1;return row;
                };
                for(size_t row=next_row();row<b.writes.size();row=next_row()) {
                    const auto& write=b.writes[row];action_index=row+1;
                    if(!image_bitmap && image_batch && action_index<=128 && (worker_result->image_seal_mask[(action_index-1)/64] & (u64{1}<<((action_index-1)%64)))) {
                        image_batch_infos+=write.descriptorCount;continue;
                    }
                    const auto* action=known_actions ? &prepared->descriptor_actions[action_index-1] : nullptr;
                    if(!known_structure && (write.pNext || write.pTexelBufferView)){descriptor_fail_reason=1;descriptor_safe=false;break;}
                    const bool buffer_type=action ? action->is_buffer :
                        (write.descriptorType==vk::DescriptorType::eUniformBuffer || write.descriptorType==vk::DescriptorType::eStorageBuffer);
                    if(buffer_type) {
                        SampledProofTimer phase{parallel->proof_phases[0],phase_sample};
                        if(!known_structure && (write.pImageInfo || !DescriptorSnapshot::BufferSliceValid(write.pBufferInfo,write.descriptorCount,buffer_infos))) {descriptor_fail_reason=2;descriptor_safe=false;break;}
                        for(u32 j=0;j<write.descriptorCount;++j) {
                            const auto* info=&write.pBufferInfo[j];
                            const std::size_t index=action ? action->buffer_first+j : static_cast<std::size_t>(info-b.buffers.data());
                            bool planned_stage_checked=false;const Shader::Info* planned_stage_value=nullptr;
                            const auto planned_stage=[&]() -> const Shader::Info* {
                                if(planned_stage_checked)return planned_stage_value;
                                planned_stage_checked=true;
                                if(!known_stage_schema || !action || write.descriptorCount!=1 ||
                                   action->stage_index>=current_stages.size() || action->stage_index>=worker_result->stages.size())return nullptr;
                                const auto* stage=current_stages[action->stage_index];
                                if(stage && action->stage_local<stage->buffers.size()) {NATIVE_DIAGNOSTIC(++parallel->producer_stage_lookup_hits);planned_stage_value=stage;return stage;}
                                return nullptr;
                            };
                            // This is the old final clip proof reached early only for a
                            // validated current stage and the same live null/clip predicates.
                            if(ParallelReadonlyDescriptorEnabled() && write.descriptorType==vk::DescriptorType::eStorageBuffer &&
                               !info->buffer && info->offset==0 && info->range==VK_WHOLE_SIZE && !regs.clipper_control.user_clip_plane_enable) {
                                const auto fast_clip=[&]() -> bool {
                                    if(const auto* stage=planned_stage()) {
                                        const auto& desc=stage->buffers[action->stage_local];
                                        if(desc.buffer_type==Shader::BufferType::ClipPlanes && !desc.is_written) {
                                            NATIVE_DIAGNOSTIC(++parallel->descriptor_clip_nulls);NATIVE_DIAGNOSTIC(++parallel->clip_fast_hits);return true;
                                        }
                                    }
                                    return false;
                                };
                                if(TimedProofInvoke(parallel->proof_phases[8],phase_sample,fast_clip))continue;
                            }
                            const auto absent_slot=[&](const Shader::Info& stage,std::size_t local,std::span<const std::byte> bytes) -> bool {
                                static constinit Common::ReadOnce<bool> enabled_once;
                                const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_ABSENT_GUEST");return p && p[0]=='1' && !p[1];});
                                if(!enabled || write.descriptorType!=vk::DescriptorType::eStorageBuffer || local>=stage.buffers.size() ||
                                   stage.buffers.size()>(SIZE_MAX-16)/16 || bytes.size()!=16+stage.buffers.size()*16)return false;
                                u32 words[4]{};std::memcpy(words,bytes.data()+16+local*16,sizeof(words));
                                if(words[3]!=0)return false;
                                NATIVE_DIAGNOSTIC(++parallel->absent_mode0_attempts);
                                const auto& desc=stage.buffers[local];const auto sharp=desc.GetSharp(stage);
                                // The linked Instance requires and enables nullDescriptor before
                                // exposing its logical device; see vk_instance.cpp 394-400, 687.
                                const bool null_enabled=bool(r.instance.GetDevice());
                                const bool accepted=Native::Parallel::IsPreparedAbsentDirectSlot(bytes,stage.buffers.size(),local,
                                    desc.IsDirectEligible(),null_enabled,!info->buffer,info->offset,info->range,sharp.base_address,sharp.GetSize());
                                if(accepted)NATIVE_DIAGNOSTIC(++parallel->absent_mode0_accepted);else NATIVE_DIAGNOSTIC(++parallel->absent_mode0_rejected);
                                return accepted;
                            };
                            const auto direct_slot=[&]() -> bool {
                                if(info->buffer || info->offset!=0 || info->range!=VK_WHOLE_SIZE) return false;
                                auto* direct=r.buffer_cache.GetDirectMemory();if(!direct)return false;
                                const auto stages=pipeline->GetStages();
                                if(const auto* stage=planned_stage()) {
                                    const auto& schema=worker_result->stages[action->stage_index];
                                    if(schema.table_local<stage->buffers.size() && schema.table_upload<prepared->uploads.size() &&
                                       stage->buffers[schema.table_local].buffer_type==Shader::BufferType::DirectTable &&
                                       index>=action->stage_local && index-action->stage_local<=SIZE_MAX-schema.table_local &&
                                       prepared->uploads[schema.table_upload].info==index-action->stage_local+schema.table_local) {
                                        const auto local=action->stage_local;
                                        const auto n=stage->buffers.size();
                                        if(!stage->uses_direct || !stage->buffers[local].IsDirectEligible() || n>(SIZE_MAX-16)/16)return false;
                                        const auto expected=16+n*16;const auto& upload=prepared->uploads[schema.table_upload];
                                        auto& cached=table_cache[action->stage_index];const u64 l1=direct->L1Address(),zero=direct->ZeroPageAddress();
                                        const std::byte* data=cached.data;
                                        if(data && cached.owner==direct && cached.size==expected && cached.l1==l1 && cached.zero==zero)NATIVE_DIAGNOSTIC(++parallel->direct_table_cache_hits);
                                        else {
                                            if(upload.flat_stage>=0 || upload.size!=expected || upload.offset>prepared->upload_bytes.size() ||
                                               expected>prepared->upload_bytes.size()-upload.offset)return false;
                                            data=reinterpret_cast<const std::byte*>(prepared->upload_bytes.data()+upload.offset);
                                            u32 header[4]{};std::memcpy(header,data,sizeof(header));
                                            if((u64(header[0])|(u64(header[1])<<32))!=l1 || (u64(header[2])|(u64(header[3])<<32))!=zero)return false;
                                            cached={data,expected,direct,l1,zero};
                                        }
                                        const auto bytes=std::span<const std::byte>{reinterpret_cast<const std::byte*>(data),expected};
                                        if(absent_slot(*stage,local,bytes))return true;
                                        if(!Native::Parallel::IsPreparedDirectSlot(bytes,n,local,true,true,info->offset,info->range))return false;
                                        u32 words[4]{};std::memcpy(words,data+16+local*16,sizeof(words));
                                        return VideoCore::ParallelDirectViewCoherent(direct,u64(words[0])|(u64(words[1])<<32),words[2]);
                                    }
                                }
                                if(reuse_stage_proof) {
                                    const auto* hit=stage_proof->Find(stages,index);if(!hit)return false;
                                    const auto local=index-hit->begin;const auto* stage=hit->stage;
                                    if(!stage->uses_direct || !stage->buffers[local].IsDirectEligible())return false;
                                    const auto bytes=stage_proof->Table(hit,prepared->uploads,prepared->upload_bytes,
                                        direct->L1Address(),direct->ZeroPageAddress(),[](const auto& slot){return slot.buffer_type==Shader::BufferType::DirectTable;});
                                    if(bytes.empty())return false;
                                    if(absent_slot(*stage,local,bytes))return true;
                                    if(!Native::Parallel::IsPreparedDirectSlot(bytes,hit->count,local,true,true,info->offset,info->range))return false;
                                    u32 words[4]{};std::memcpy(words,bytes.data()+16+local*16,sizeof(words));
                                    const u64 address=u64(words[0])|(u64(words[1])<<32);
                                    return VideoCore::ParallelDirectViewCoherent(direct,address,words[2]);
                                }
                                const auto count=std::min<std::size_t>(stages.size(),Shader::MaxStageTypes-1);
                                std::size_t base_index=0;
                                for(std::size_t si=0;si<count;++si) {
                                    const auto* stage=stages[si];if(!stage)continue;
                                    const auto n=stage->buffers.size();
                                    if(index<base_index || index-base_index>=n){base_index+=n;continue;}
                                    const auto local=index-base_index;
                                    if(!stage->uses_direct || !stage->buffers[local].IsDirectEligible())return false;
                                    std::size_t table_index=n;
                                    for(std::size_t j=0;j<n;++j)if(stage->buffers[j].buffer_type==Shader::BufferType::DirectTable){if(table_index!=n)return false;table_index=j;}
                                    if(table_index==n || n>(SIZE_MAX-16)/16)return false;
                                    const auto expected=16+n*16;const auto global_table=base_index+table_index;
                                    const PreparedDraw::Upload* table_upload=nullptr;
                                    for(const auto& upload:prepared->uploads)if(upload.info==global_table){if(table_upload)return false;table_upload=&upload;}
                                    if(!table_upload || table_upload->flat_stage>=0 || table_upload->size!=expected ||
                                       table_upload->offset>prepared->upload_bytes.size() || expected>prepared->upload_bytes.size()-table_upload->offset)return false;
                                    const auto* data=prepared->upload_bytes.data()+table_upload->offset;
                                    u32 header[4]{};std::memcpy(header,data,sizeof(header));
                                    const u64 l1=u64(header[0])|(u64(header[1])<<32),zero=u64(header[2])|(u64(header[3])<<32);
                                    if(l1!=direct->L1Address() || zero!=direct->ZeroPageAddress())return false;
                                    const auto bytes=std::span<const std::byte>{reinterpret_cast<const std::byte*>(data),expected};
                                    if(absent_slot(*stage,local,bytes))return true;
                                    if(!Native::Parallel::IsPreparedDirectSlot(bytes,n,local,true,true,info->offset,info->range))return false;
                                    u32 words[4]{};std::memcpy(words,data+16+local*16,sizeof(words));
                                    const u64 address=u64(words[0])|(u64(words[1])<<32);
                                    return VideoCore::ParallelDirectViewCoherent(direct,address,words[2]);
                                }
                                return false;
                            };
                            const bool recorded=TimedProofInvoke(parallel->proof_phases[4],phase_sample,[&] {
                                if(action && action->upload_match!=2) {
                                    ++action_upload_lookups;
                                    return action->upload_match==1 && action->upload_size==info->range;
                                }
                                return std::ranges::any_of(prepared->uploads,[&](const auto& upload){return upload.info==index && upload.size==info->range;});
                            });
                            const auto retained_scan=[&] {return TimedProofInvoke(parallel->proof_phases[5],phase_sample,[&] {return std::ranges::any_of(s.chunks,[&](const auto& chunk){
                                if(!chunk.buffer || !chunk.buffer->Mapped() ||
                                   vk::Buffer{Handle<VkBuffer_T>(chunk.buffer->NativeHandle())}!=info->buffer ||
                                   info->range==VK_WHOLE_SIZE || !info->range)return false;
                                const u64 size=chunk.buffer->Size();return info->offset<=size && info->range<=size-info->offset;
                            });});};
                            // FIX-GTS-393: or bytes of the ahead arena (PERF-GTS-377).
                            const bool retained=recorded && (retained_scan() || (prepared && AheadRetained(*prepared,index,*info)));
                            const auto readonly_slot=[&]() -> bool {
                                if(!ParallelReadonlyDescriptorEnabled() || write.descriptorType!=vk::DescriptorType::eStorageBuffer || !info->buffer || !info->range ||
                                   info->range==VK_WHOLE_SIZE || prepared->buffer_ranges.size()>64 || prepared->regions.size()>64)return false;
                                NATIVE_DIAGNOSTIC(++parallel->descriptor_readonly_attempts);
                                const auto stages=pipeline->GetStages();const auto stage_count=std::min<std::size_t>(stages.size(),Shader::MaxStageTypes-1);
                                const Shader::Info* matched=planned_stage();std::size_t local=matched?action->stage_local:0,start=0;
                                if(!matched)for(std::size_t si=0;si<stage_count;++si){const auto* stage=stages[si];if(!stage)continue;const auto n=stage->buffers.size();
                                    if(index>=start && index-start<n){matched=stage;local=index-start;break;}start+=n;}
                                if(!matched){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[0]);return false;}
                                const auto& desc=matched->buffers[local];
                                if(desc.IsSpecial()) {
                                    NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[1]);
                                    const auto kind=static_cast<std::size_t>(desc.buffer_type);
                                    NATIVE_DIAGNOSTIC(++parallel->readonly_special_kinds[std::min(kind,parallel->readonly_special_kinds.size()-1)]);
                                    return false;
                                }
                                if(desc.is_written){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[2]);return false;}
                                const auto sharp=desc.GetSharp(*matched);const u64 base=sharp.base_address,sharp_size=sharp.GetSize();
                                // ClampRangeSize returns the original size below 1 GiB without a map lookup.
                                // Larger ranges remain on the serial path; do not add a recorder map lock.
                                constexpr u64 Limit=u64{1}<<40,NoClampLimit=u64{1}<<30;
                                if(!base){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[3]);return false;}
                                if(!sharp_size){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[4]);return false;}
                                if(sharp_size>=NoClampLimit){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[5]);return false;}
                                if(base>=Limit || sharp_size>Limit-base){NATIVE_DIAGNOSTIC(++parallel->readonly_guard_failures[6]);return false;}
                                const u64 bytes=sharp_size;
                                const auto contains=[&](const auto& range) {
                                    const auto [begin,end]=range;
                                    return begin<=base && end>=base && bytes<=end-base;
                                };
                                bool range_hit=false;
                                const bool contained=Native::Parallel::ReadonlyHintOrScan(prepared->buffer_ranges,
                                    action ? action->range_hint : SIZE_MAX,contains,range_hit);
                                if(range_hit)NATIVE_DIAGNOSTIC(++parallel->readonly_range_hint_hits);else NATIVE_DIAGNOSTIC(++parallel->readonly_range_hint_misses);
                                if(!contained){NATIVE_DIAGNOSTIC(++parallel->descriptor_readonly_uncontained);return false;}
                                const u64 alignment=r.instance.StorageMinAlignment();if(!alignment)return false;
                                const auto normalized=[&](u64 source_offset,u64 count) {
                                    const u64 aligned=Common::AlignDown(source_offset,alignment),adjust=source_offset-aligned;
                                    return count<=UINT64_MAX-adjust && info->offset==aligned && info->range==count+adjust;
                                };
                                const auto matches_region=[&](const auto& use) {
                                    if(use.address!=base || use.size!=bytes || !use.region || !use.region->buffer || base<use.region->begin)return false;
                                    const auto& buffer=*use.region->buffer;const u64 source_offset=base-use.region->begin;
                                    return vk::Buffer{Handle<VkBuffer_T>(buffer.NativeHandle())}==info->buffer &&
                                       source_offset<=buffer.Size() && bytes<=buffer.Size()-source_offset && normalized(source_offset,bytes);
                                };
                                bool region_hit=false;
                                const bool region_match=Native::Parallel::ReadonlyHintOrScan(prepared->regions,
                                    action ? action->region_hint : SIZE_MAX,matches_region,region_hit);
                                if(region_hit)NATIVE_DIAGNOSTIC(++parallel->readonly_region_hint_hits);else NATIVE_DIAGNOSTIC(++parallel->readonly_region_hint_misses);
                                if(region_match){NATIVE_DIAGNOSTIC(++parallel->descriptor_readonly_regions);return true;}
                                auto* direct=r.buffer_cache.GetDirectMemory();
                                if(direct){u32 parts=0;bool exact=false;
                                    const bool covered=direct->TryForEachPart(base,bytes,
                                        [&]{return VideoCore::ParallelDirectViewCoherent(direct,base,bytes);},
                                        [&](const VideoCore::Buffer& source,u64 source_offset,u64 part_offset,u64 length){
                                            ++parts;exact=source.Handle()==info->buffer && part_offset==0 && length==bytes && normalized(source_offset,bytes);
                                        });
                                    if(covered && parts==1 && exact){NATIVE_DIAGNOSTIC(++parallel->descriptor_readonly_imports);return true;}
                                }
                                NATIVE_DIAGNOSTIC(++parallel->descriptor_readonly_unmatched);
                                return false;
                            };
                            const auto disabled_clip_null=[&]() -> bool {
                                if(!ParallelReadonlyDescriptorEnabled() || write.descriptorType!=vk::DescriptorType::eStorageBuffer ||
                                   info->buffer || info->offset!=0 || info->range!=VK_WHOLE_SIZE ||
                                   regs.clipper_control.user_clip_plane_enable!=0)return false;
                                if(const auto* stage=planned_stage()) {
                                    const auto& desc=stage->buffers[action->stage_local];
                                    if(desc.buffer_type!=Shader::BufferType::ClipPlanes || desc.is_written)return false;
                                    NATIVE_DIAGNOSTIC(++parallel->descriptor_clip_nulls);return true;
                                }
                                const auto stages=pipeline->GetStages();std::size_t start=0;
                                for(std::size_t si=0;si<std::min<std::size_t>(stages.size(),Shader::MaxStageTypes-1);++si){
                                    const auto* stage=stages[si];if(!stage)continue;const auto n=stage->buffers.size();
                                    if(index>=start && index-start<n){const auto& desc=stage->buffers[index-start];
                                        if(desc.buffer_type!=Shader::BufferType::ClipPlanes || desc.is_written)return false;
                                        NATIVE_DIAGNOSTIC(++parallel->descriptor_clip_nulls);return true;
                                    }start+=n;
                                }
                                return false;
                            };
                            if(!recorded || !retained){NATIVE_DIAGNOSTIC(++parallel->direct_slot_attempts);const bool direct_ok=TimedProofInvoke(parallel->proof_phases[6],phase_sample,direct_slot);if(!direct_ok && !TimedProofInvoke(parallel->proof_phases[7],phase_sample,readonly_slot) && !TimedProofInvoke(parallel->proof_phases[8],phase_sample,disabled_clip_null)){
                                descriptor_fail_reason=3;
                                if(sample_preflight && parallel->descriptor_samples<4) {
                                    NATIVE_DIAGNOSTIC(++parallel->descriptor_samples);u32 stage_id=~u32{0},kind=~u32{0},mode=~u32{0};bool stage_direct=false,eligible=false;
                                    std::size_t start=0;const auto stages=pipeline->GetStages();
                                    for(std::size_t si=0;si<std::min<std::size_t>(stages.size(),Shader::MaxStageTypes-1);++si) {
                                        const auto* stage=stages[si];if(!stage)continue;const auto n=stage->buffers.size();
                                        if(index>=start && index-start<n) {
                                            const auto local=index-start;stage_id=static_cast<u32>(si);const auto& desc=stage->buffers[local];
                                            kind=static_cast<u32>(desc.buffer_type);stage_direct=stage->uses_direct;eligible=desc.IsDirectEligible();
                                            for(std::size_t k=0;k<n;++k)if(stage->buffers[k].buffer_type==Shader::BufferType::DirectTable)
                                                for(const auto& upload:prepared->uploads)if(upload.info==start+k && upload.flat_stage<0 &&
                                                   upload.offset<=prepared->upload_bytes.size() && upload.size<=prepared->upload_bytes.size()-upload.offset &&
                                                   n<=(SIZE_MAX-16)/16 && upload.size==16+n*16) {
                                                    std::memcpy(&mode,prepared->upload_bytes.data()+upload.offset+16+local*16+12,4);
                                                }
                                            break;
                                        }
                                        start+=n;
                                    }
                                    LOG_INFO(Render_Vulkan,"PARALLEL-DESCRIPTOR-SAMPLE index={} type={} null={} offset={} range={} upload={} retained={} stage={} resource_kind={} stage_direct={} direct_eligible={} direct_mode={}",
                                        index,u32(write.descriptorType),!info->buffer,info->offset,info->range,recorded,
                                        recorded ? retained : retained_scan(),stage_id,kind,stage_direct,eligible,mode);
                                }
                                descriptor_safe=false;break;}else if(direct_ok)NATIVE_DIAGNOSTIC(++parallel->direct_slot_accepted);}
                        }
                        if(!descriptor_safe)break;
                        continue;
                    }
                    if(!known_structure && (write.pBufferInfo || !DescriptorSnapshot::ImageSliceValid(write.pImageInfo,write.descriptorCount,image_infos) ||
                       (write.descriptorType!=vk::DescriptorType::eSampledImage && write.descriptorType!=vk::DescriptorType::eSampler))) {descriptor_fail_reason=4;descriptor_safe=false;break;}
                    for(u32 j=0;j<write.descriptorCount;++j) {
                        const auto& info=write.pImageInfo[j];
                        if(write.descriptorType==vk::DescriptorType::eSampler) {
                            SampledProofTimer phase{parallel->proof_phases[1],phase_sample};
                            if(!info.sampler || info.imageView) {descriptor_fail_reason=5;descriptor_safe=false;break;}
                            bool known=false;
                            static const bool sampler_cache_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_SAMPLER_PROOF_CACHE");return p && p[0]=='1' && !p[1];}();
                            if(sampler_cache_enabled) {
                                const auto handle_key=reinterpret_cast<u64>(static_cast<VkSampler>(info.sampler));
                                const bool diag=ParallelGateDiagEnabled();
                                // FIX-GTS-503: what it vouched for may have been destroyed.
                                if(const u64 drops=samplers_dropped.load(std::memory_order_acquire);drops!=parallel->sampler_proof_drops) {parallel->sampler_proof.Clear();parallel->sampler_proof_drops=drops;}
                                known=parallel->sampler_proof.Contains(info.sampler,handle_key);
                                if(known) {if(diag)NATIVE_DIAGNOSTIC(++parallel->sampler_proof_hits);}
                                else {
                                    if(diag)NATIVE_DIAGNOSTIC(++parallel->sampler_proof_misses);
                                    std::scoped_lock sampler_lock{sampler_mutex};
                                    for(const auto& [key,value]:samplers) {if(diag)NATIVE_DIAGNOSTIC(++parallel->sampler_scan_steps);if(value.sampler && value.sampler->Handle()==info.sampler) {known=true;break;}}
                                    if(known){parallel->sampler_proof.Insert(info.sampler,handle_key);if(diag)NATIVE_DIAGNOSTIC(++parallel->sampler_scan_positives);}
                                }
                            } else {std::scoped_lock sampler_lock{sampler_mutex};
                                for(const auto& [key,value]:samplers) if(value.sampler && value.sampler->Handle()==info.sampler) {known=true;break;}}
                            if(!known){descriptor_fail_reason=6;descriptor_safe=false;break;}
                        } else {
                            SampledProofTimer phase{parallel->proof_phases[2],phase_sample};
                            if(!info.imageView || info.sampler || info.imageLayout!=vk::ImageLayout::eGeneral) {
                                if(ParallelGateDiagEnabled()) {
                                    if(!info.imageView)NATIVE_DIAGNOSTIC(++parallel->sampled_null_view);
                                    if(info.sampler)NATIVE_DIAGNOSTIC(++parallel->sampled_nonnull_sampler);
                                    if(info.imageLayout!=vk::ImageLayout::eGeneral)NATIVE_DIAGNOSTIC(++parallel->sampled_nongeneral);
                                    if(!info.imageView && !info.sampler && info.imageLayout==vk::ImageLayout::eGeneral)NATIVE_DIAGNOSTIC(++parallel->sampled_canonical_null);
                                }
                                static const bool absent_sampled_enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_ABSENT_SAMPLED_IMAGE");return p && p[0]=='1' && !p[1];}();
                                bool absent_sampled=false;
                                const bool canonical_attempt=absent_sampled_enabled && !info.imageView && !info.sampler && info.imageLayout==vk::ImageLayout::eGeneral;
                                if(canonical_attempt && ParallelGateDiagEnabled())NATIVE_DIAGNOSTIC(++parallel->absent_sampled_attempts);
                                if(absent_sampled_enabled && !info.imageView && !info.sampler &&
                                   info.imageLayout==vk::ImageLayout::eGeneral && r.instance.GetDevice() &&
                                   b.write_sets.size()==b.writes.size()) {
                                    const auto index=static_cast<std::size_t>(&write-b.writes.data());
                                    const auto stages=pipeline->GetStages();
                                    absent_sampled=Native::Parallel::AbsentSampledImage<Shader::Info>(
                                        {stages.data(),stages.size()},b.write_sets[index],write.dstBinding,
                                        write.dstArrayElement,write.descriptorCount,
                                        [](const Shader::Info& stage) {return Shader::Backend::StageSet(u32(stage.sw_stage));},
                                        [](const Shader::Info& stage) -> u64 {
                                            const auto start=Shader::Backend::StageStart(u32(stage.sw_stage));
                                            if(stage.buffers.size()>u64(UINT32_MAX)-start.unified)return UINT64_MAX;
                                            // Only the texture base is needed; avoid planning unused later bindings.
                                            return u64(start.unified)+stage.buffers.size();
                                        });
                                }
                                if(absent_sampled) {if(ParallelGateDiagEnabled())NATIVE_DIAGNOSTIC(++parallel->absent_sampled_accepted);continue;}
                                if(canonical_attempt && ParallelGateDiagEnabled())NATIVE_DIAGNOSTIC(++parallel->absent_sampled_rejected);
                                descriptor_fail_reason=7;descriptor_safe=false;break;
                            }
                            const auto full_scan=[&](vk::ImageView wanted) {
                                std::scoped_lock views_lock{views_mutex};
                                for(const auto* entry:b.sampled) {const auto it=views.find(entry);if(sample_view)note_view_cardinality(it==views.end()?0:it->second.size());if(it==views.end())continue;
                                    if(std::ranges::any_of(it->second,[&](const auto& view){return (view.use==ViewUse::Sampled || view.use==ViewUse::CubeSampled) && *view.view==wanted;}))return true;}
                                return false;
                            };
                            // FIX-GTS-395: the depth stand-in (FIX-GT7-133) is no picture of the registry,
                            // so no entry of b.sampled owns its view and every draw that binds it for an
                            // empty shadow map was refused here (404,241 of 476,119 draws considered in
                            // 10 s at Tokyo, as many as images were bound empty). It is the renderer's own
                            // 1x1 image, cleared once when made and never written again, kept as long as
                            // the renderer: a worker may bind it as it is.
                            const VkImageView raw_view=static_cast<VkImageView>(info.imageView);
                            bool known=raw_view==depth_stand_in_handles[0].load(std::memory_order_acquire) ||
                                       raw_view==depth_stand_in_handles[1].load(std::memory_order_acquire);
                            if(!known && PreparedSampledProofRequested() && from_prepared && prepared && prepared->pipeline==pipeline &&
                               prepared->proof_context && prepared->proof_context->Valid(prepared->proof_mode_state)) {
                                NATIVE_DIAGNOSTIC(++parallel->prepared_view_attempts);
                                const auto slot=static_cast<std::size_t>(&info-b.images.data());
                                known=Native::Parallel::MatchSampledViewProof(prepared->sampled_view_proofs,slot,info.imageView,
                                    sampler_cache_epoch.load(std::memory_order_acquire),b.sampled);
                                if(known)NATIVE_DIAGNOSTIC(++parallel->prepared_view_accepted);else NATIVE_DIAGNOSTIC(++parallel->prepared_view_fallbacks);
                            }
                            if(!known && view_proof_enabled) {
                                const auto hash=[](vk::ImageView h) noexcept {u64 key=reinterpret_cast<u64>(static_cast<VkImageView>(h));key^=key>>33;key*=0xff51afd7ed558ccdULL;key^=key>>33;return key;};
                                const auto walk=[&](std::size_t& cursor,vk::ImageView wanted,auto&& add) {
                                    std::scoped_lock views_lock{views_mutex};
                                    if(parallel->view_applied_mode.Enabled()) return Native::Parallel::BatchViewWalk(cursor,b.sampled.size(),wanted,
                                        [&](std::size_t i,auto&& visit) {
                                            const auto it=views.find(b.sampled[i]);
                                            if(sample_view)note_view_cardinality(it==views.end()?0:it->second.size());
                                            if(it!=views.end())for(const auto& view:it->second) {
                                                const bool sampled=view.use==ViewUse::Sampled || view.use==ViewUse::CubeSampled;
                                                if(!visit(sampled,sampled?*view.view:vk::ImageView{}))return false;
                                            }
                                            return true;
                                        },add);
                                    while(cursor<b.sampled.size()) {
                                        const auto it=views.find(b.sampled[cursor]);if(sample_view)note_view_cardinality(it==views.end()?0:it->second.size());bool found=false;
                                        if(it!=views.end())for(const auto& view:it->second) {
                                            if(view.use!=ViewUse::Sampled && view.use!=ViewUse::CubeSampled)continue;
                                            const auto handle=*view.view;found|=handle==wanted;
                                            if(!add(handle))return false;
                                        }
                                        ++cursor;if(found)return true;
                                    }
                                    return false;
                                };
                                const auto build_wanted=[&](auto&& add) {
                                    // b.images is owned and stable through this draw; do not inspect
                                    // future write pointers before their normal validation.
                                    if(b.images.size()>512)return false;
                                    for(const auto& image:b.images)if(image.imageView && !image.sampler && image.imageLayout==vk::ImageLayout::eGeneral)
                                        if(!add(image.imageView))return false;
                                    return true;
                                };
                                known=view_proof.Query(info.imageView,hash,full_scan,walk,build_wanted);
                            } else if(!known) known=full_scan(info.imageView);
                            if(!known){descriptor_fail_reason=8;descriptor_safe=false;break;}
                        }
                    }
                    if(!descriptor_safe)break;
                }
                if(descriptor_safe && (image_batch_infos || buffer_prefix || native_vi_receipt_used)) {
                    const bool context_valid=prepared->proof_context->Valid(prepared->proof_mode_state);
                    const bool image_valid=!image_batch_infos || sampler_cache_epoch.load(std::memory_order_acquire)==worker_result->image_seal_epoch;
                    const bool buffer_valid=(!buffer_prefix && !native_vi_receipt_used) ||
                        (prepared->unmap_gen==unmap_generation.load(std::memory_order_acquire) &&
                         buffer_freshness_certified && buffer_log.Seq()==buffer_freshness_seq &&
                         (!native_upload_receipt_used || (prepared->upload_receipt_incarnation &&
                          prepared->upload_receipt_incarnation==s.upload_incarnation)));
                    if(!context_valid || !image_valid || !buffer_valid) {
                        descriptor_fail_reason=10;descriptor_safe=false;
                        if(image_batch_infos && (!context_valid || !image_valid))NATIVE_DIAGNOSTIC(++parallel->image_batch_invalidations);
                        if(buffer_prefix && (!context_valid || !buffer_valid))NATIVE_DIAGNOSTIC(++parallel->buffer_prefix_invalidations);
                    } else if(image_batch_infos) {NATIVE_DIAGNOSTIC(++parallel->image_batch_draws);NATIVE_DIAGNOSTIC(parallel->image_batch_infos+=image_batch_infos);}
                }
                NATIVE_DIAGNOSTIC(parallel->producer_upload_lookup_hits+=action_upload_lookups);
                if(sample_view) {
                    auto& v=parallel->view_sample;++v.draws;if(local_view_stats.queries)++v.queried_draws;
                    v.image_infos+=b.images.size();v.sampled_entries+=b.sampled.size();
                    const auto add=[](auto& to,const auto& from) {to.queries+=from.queries;to.first_hits+=from.first_hits;to.index_hits+=from.index_hits;to.walks+=from.walks;to.fallbacks+=from.fallbacks;to.overflows+=from.overflows;to.wanted_builds+=from.wanted_builds;to.wanted_overflows+=from.wanted_overflows;to.filtered_views+=from.filtered_views;};
                    add(v.proof,local_view_stats);if(gate_view)add(parallel->view_proof_stats,local_view_stats);
                }
                if(stage_proof && ParallelGateDiagEnabled()){NATIVE_DIAGNOSTIC(parallel->proof_table_builds+=stage_proof->Builds());NATIVE_DIAGNOSTIC(parallel->proof_table_hits+=stage_proof->Hits());}
                whole_phases.Next(6);
                if(descriptor_safe) {
                    if(!b.groups_ready)b.PrepareWriteGroups();
                    const u32 push=pipeline->PushSet();
                    if(push<b.grouped_writes.size() && !b.grouped_writes[push].empty()) {
                        SampledProofTimer phase{parallel->proof_phases[3],phase_sample};
                        const auto snapshot_matches=[&] {
                            if(!worker_identity || !known_structure || has_feedback || !worker_result->push_snapshot || worker_result->push_index!=push ||
                               worker_result->push_data!=b.grouped_writes[push].data() || worker_result->push_size!=b.grouped_writes[push].size()) return false;
                            // Producer group rows and image values remain immutable after publication; feedback is excluded above.
                            return true;
                        };
                        bool reused_snapshot=false;
                        if(snapshot_matches() && worker_result->push_snapshot.use_count()==1 &&
                           worker_result->push_buffer_first<=b.buffers.size() &&
                           worker_result->push_buffer_count<=b.buffers.size()-worker_result->push_buffer_first) {
                            auto owned=std::static_pointer_cast<DescriptorSnapshot>(std::move(worker_result->push_snapshot));
                            const auto current=std::span<const vk::DescriptorBufferInfo>{b.buffers.data(),b.buffers.size()}.subspan(worker_result->push_buffer_first,worker_result->push_buffer_count);
                            if(owned->PatchBufferBindings(current)) {
                                parallel_push_writes=std::move(owned);NATIVE_DIAGNOSTIC(++parallel->producer_snapshot_hits);
                                parallel_descriptor_bytes=parallel_push_writes->OwnedBytes()+128;reused_snapshot=true;
                            }
                        }
                        if(!reused_snapshot) {
                            auto snap=DescriptorSnapshot::Make(b.grouped_writes[push],
                                std::span<const vk::DescriptorBufferInfo>{b.buffers.data(),b.buffers.size()},
                                std::span<const vk::DescriptorImageInfo>{b.images.data(),b.images.size()},MaxSnapshotBytes);
                            if(!snap){descriptor_fail_reason=9;descriptor_safe=false;}
                            else {parallel_descriptor_bytes=snap->OwnedBytes()+128;parallel_push_writes=std::make_shared<const DescriptorSnapshot>(std::move(*snap));}
                        }
                    }
                }
            } catch(const std::bad_alloc&) {descriptor_fail_reason=9;descriptor_safe=false;parallel_push_writes.reset();}
        }
        if(descriptor_safe && b.writes.empty() && native_vi_receipt_used &&
           (!prepared->proof_context->Valid(prepared->proof_mode_state) ||
            prepared->unmap_gen!=unmap_generation.load(std::memory_order_acquire) ||
            !buffer_freshness_certified || buffer_log.Seq()!=buffer_freshness_seq)) {
            descriptor_fail_reason=10;descriptor_safe=false;
        }
        whole_phases.Next(7);
#if !defined(NDEBUG)
        if(sample_preflight) {
            NATIVE_DIAGNOSTIC(++parallel->preflight_samples);
            NATIVE_DIAGNOSTIC(parallel->preflight_wall_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-preflight_begin).count());
            if(preflight_cpu_started && DescriptorThreadCpu100ns(preflight_cpu_end) && preflight_cpu_end>=preflight_cpu_begin) {
                NATIVE_DIAGNOSTIC(++parallel->preflight_cpu_samples);NATIVE_DIAGNOSTIC(parallel->preflight_cpu_100ns+=preflight_cpu_end-preflight_cpu_begin);
            }
        }

#endif
        if(native_vi_attempted) {
            if(descriptor_safe && native_vi_receipt_used) {NATIVE_DIAGNOSTIC(++parallel->native_vi_accepts);NATIVE_DIAGNOSTIC(parallel->native_vi_skipped+=native_vertex_skipped);}
            else NATIVE_DIAGNOSTIC(++parallel->native_vi_fallbacks);
        }
        if(native_upload_attempted) {
            if(descriptor_safe && native_upload_receipt_used) {NATIVE_DIAGNOSTIC(++parallel->native_upload_accepts);NATIVE_DIAGNOSTIC(parallel->native_upload_skipped+=prepared->uploads.size());}
            else NATIVE_DIAGNOSTIC(++parallel->native_upload_fallbacks);
        }
        if(cheap_eligible && !descriptor_safe){NATIVE_DIAGNOSTIC(++parallel->descriptor_rejected);NATIVE_DIAGNOSTIC(++parallel->descriptor_fail_reasons[descriptor_fail_reason]);}
        if(ParallelGateDiagEnabled()) {
            u64 mask=0;const auto fail=[&](u32 bit,bool bad){if(bad)mask|=u64{1}<<bit;};
            fail(0,!RytyGtsInRace());fail(1,EmulatorSettings.IsPatchShaders());
            fail(2,r.FrameDumpActive() || SceneTrace::Id() || Native::GpuCheckpoints::Requested() || GpuMarkers::On());
            fail(3,!native_attachment);fail(4,sampled_alias || has_feedback);
            fail(5,!extended && targets.state.num_color_attachments!=1);fail(6,prohibited_clear);
            fail(7,!extended && (db.has_depth || db.has_stencil));fail(8,quad_list || quad_triangles || (!extended && is_indexed));
            fail(9,scale_composition || native_fsr_composition);fail(10,vertex_preflight && !vertex_safe && !vi->buffers.empty());
            fail(11,vertex_preflight && !vertex_safe && (!vi->input_bindings.empty() || !vi->attributes.empty()));fail(12,!index_safe);
            fail(13,!prepared || !from_prepared || prepared->pipeline!=pipeline || !prepared->pipeline_keepalive);
            for(const auto* stage:pipeline->GetStages()) if(stage) {
                fail(14,(stage->sw_stage!=Shader::SwStage::Vertex && stage->sw_stage!=Shader::SwStage::Fragment) || stage->uses_patches);
                fail(15,!stage->attribute_flags_known);fail(16,!stage->resource_usage_known);fail(17,stage->translation_failed);
                fail(18,stage->has_fetch_shader && !(vertex_requested && has_vertex_input && (!vertex_preflight || vertex_safe) && stage->sw_stage==Shader::SwStage::Vertex));fail(19,stage->uses_dma || (stage->uses_direct && !ParallelD2Enabled()));
                fail(20,!stage->fmasks.empty() || stage->has_storage_images);fail(21,stage->uses_shader_clock);
                fail(22,std::ranges::any_of(stage->buffers,[](const auto& buffer){return buffer.is_written;}));
            }
            const bool stable=(mask==0)==cheap_eligible;
            fail(23,cheap_eligible && (b.writes_buffers || !b.gpu_writes.empty() || !b.stored.empty()));
            fail(24,cheap_eligible && !descriptor_safe && !b.writes_buffers && b.gpu_writes.empty() && b.stored.empty());
            parallel->gates.Add(mask,stable);
        }
        // A streaming reservation covers each descriptor snapshot before its
        // immutable slot becomes visible to the recording worker.
        // WIDE-008/031/060: the 32:9 draws set their own viewports and scissors around the
        // draw (record_wide_draw), which a worker's captured draw does not replay.
        const bool wide_draw=hud_spread || widen_3d || widen_flat || RytyGtsPhotoMode();
        const bool eligible=!wide_draw && !pipeline->UsesShaderObjects() && descriptor_safe && parallel_descriptor_bytes<=
            Native::Parallel::PassCoordinator::StreamDescriptorBytesPerDraw;
        if(eligible) {NATIVE_DIAGNOSTIC(++parallel->eligible);
            if(parallel->active)NATIVE_DIAGNOSTIC(++parallel->eligible_in_active_scope);
            else if(s.rendering)NATIVE_DIAGNOSTIC(++parallel->eligible_in_serial_scope);
            else NATIVE_DIAGNOSTIC(++parallel->eligible_at_boundary);
        }
        if(eligible && same_serial_scope)
            parallel->NoteSerialEligible();
        else parallel->FinishSerialEligibleRun();
        // Bound stable storage for incremental publication. Every draw still
        // passes the existing admission proof before worker visibility.
        u32 close_reason=0;
        if(parallel->active && ((!eligible && (close_reason|=CloseIneligible,true)) ||
           (!s.rendering && (close_reason|=CloseNotRendering,true)) ||
           (!(s.render==targets.state) && (close_reason|=CloseTarget,true)) ||
           (parallel->active->draws.size()>=Native::Parallel::PassCoordinator::StreamDrawLimit && (close_reason|=CloseFull,true)))) {
            if(close_reason!=CloseIneligible || !ContinueSmallParallelPass(targets.state,close_reason,inline_safe)) {
                EndRendering(close_reason);PassBarrier(); // continuation uses LOAD, with an attachment dependency
            }
        }
        const bool split_now=split_candidate && s.rendering && !parallel->active && s.render==targets.state;
        if(eligible && !parallel->active && (!s.rendering || split_now)) {
            // Allocate every packet container before changing logical rendering.
            try {
                if(split_now)NATIVE_DIAGNOSTIC(++parallel->serial_split_attempts);
                parallel->sync_pins.Collect(r.scheduler.GetWorkSemaphore()->KnownGpuTick(),
                    [&](auto& callback) noexcept {return Native::Rhi::TryEnqueueCompleted(*device,callback);});
                const auto slot=parallel->sync_pins.Reserve();
                if(slot!=Native::Parallel::SyncOwnerPins<>::Invalid) {
                    parallel->pin_slot=slot;
                    struct ReservedPinGuard {
                        ParallelRuntime* parallel;
                        bool committed=false;
                        ~ReservedPinGuard() noexcept {
                            if(!committed) {
                                if(!parallel->sync_pins.CancelEmpty(parallel->pin_slot))std::terminate();
                                parallel->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
                            }
                        }
                    } reserved_pin{parallel};
                    parallel->scratch_draws.reserve(Native::Parallel::PassCoordinator::StreamDrawLimit);
                    const u64 epoch=r.scheduler.CurrentTick();
                    auto lease=std::make_shared<const u64>(epoch);
                    Native::Parallel::Pass pass{};pass.target=targets.state;pass.resource_lease=lease;pass.extended_verified=extended;
                    bool prebind_ok=true;
                    if(split_now) {
                        const auto* prebind_list=s.list;
                        const auto prebind_cmd=s.cmd.Direct();
                        parallel_bindings.write_structure_proven=true;
                        set_count_proof();
                        {ScopedParallelBindingCapture capture{parallel_bindings};PushBindings(*pipeline,vk::PipelineBindPoint::eGraphics,b);}
                        if(!b.writes.empty())for(u32 i=0;i<b.grouped_writes.size();++i) {
                            if(i==pipeline->PushSet() || b.grouped_writes[i].empty())continue;
                            parallel_required_sets|=u32{1}<<i;
                            if(!parallel_bindings.sets[i])prebind_ok=false;
                        }
                        prebind_ok=prebind_ok && s.rendering && !parallel->active && s.render==targets.state &&
                            s.list==prebind_list && s.cmd.Direct()==prebind_cmd && r.scheduler.CurrentTick()==epoch;
                        if(!prebind_ok)parallel->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::Abandoned);
                    }
                    if(prebind_ok) {
                        static_assert(std::is_nothrow_move_constructible_v<Native::Parallel::Pass>);
                        pass.draws.swap(parallel->scratch_draws);
                        auto active=std::make_shared<Native::Parallel::Pass>(std::move(pass));
                        if(split_now) {EndRendering();PassBarrier();serial_split_started=true;NATIVE_DIAGNOSTIC(++parallel->serial_split_success);serial_split_prebound=true;}
                        parallel->epoch=epoch;parallel->lease=std::move(lease);parallel->active=std::move(active);
                        parallel->stream_attempted=false;
                        parallel->active_list=s.list;parallel->active_cmd=s.cmd.Direct();
                        NATIVE_DIAGNOSTIC(parallel->pass_closure.origin=split_now?0:preclosed_serial_scope?1:2);
                        reserved_pin.committed=true;
                        s.rendering=true;s.render=targets.state;NATIVE_DIAGNOSTIC(++stats.passes);NATIVE_DIAGNOSTIC(++parallel->passes);
                    }
                } else NATIVE_DIAGNOSTIC(++parallel->owner_slot_pressure);
            } catch(const std::bad_alloc&) {
                if(parallel->pin_slot!=Native::Parallel::SyncOwnerPins<>::Invalid)parallel->sync_pins.CancelEmpty(parallel->pin_slot);
                parallel->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;parallel->active.reset();parallel->lease.reset();
            }
        }
        parallel_draw=parallel->active && s.rendering && s.render==targets.state && eligible;
        if(parallel_draw){parallel_index_safe=index_safe;parallel_index_bytes=checked_index_bytes;}
        }
#if !defined(NDEBUG)
        whole_phases.Stop();
        whole_phases.phases=nullptr;
        if(whole_sample) {
            const u64 elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-whole_begin).count();
            NATIVE_DIAGNOSTIC(++parallel->whole_samples);NATIVE_DIAGNOSTIC(parallel->whole_wall_ns+=elapsed);parallel->whole_max_ns=std::max(parallel->whole_max_ns,elapsed);
            if(whole_cpu_started && DescriptorThreadCpu100ns(whole_cpu_end) && whole_cpu_end>=whole_cpu_begin){
                NATIVE_DIAGNOSTIC(++parallel->whole_cpu_samples);NATIVE_DIAGNOSTIC(parallel->whole_cpu_100ns+=whole_cpu_end-whole_cpu_begin);
            }
        }
#endif

    }
    // Wait for an existing non-rendering boundary: never restart a clear pass for diagnostics.
    if(preclosed_serial_scope && !parallel_draw)NATIVE_DIAGNOSTIC(++parallel->natural_serial_fallback);
    if(SceneTrace::Id() && !SceneTrace::state.attempted && !s.rendering && !preclosed_serial_scope) {
        const auto families=r.instance.GetPhysicalDevice().getQueueFamilyProperties();
        const u32 family=r.instance.GetGraphicsQueueFamilyIndex();
        SceneTrace::Prepare(r.instance.GetDevice(),s.cmd,
            family<families.size()?families[family].timestampValidBits:0,
            r.instance.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    }
    admission_partition.Finish();
    // Deferred readers own their pipeline and copy descriptor metadata; GPU objects
    // remain alive under the stream's existing graphics retirement policy.
    const auto lds_proposed_size = pipeline->LdsEmulation() ? TessLdsScratchLayout(regs.num_indices,
        regs.num_instances.NumInstances(), regs.ls_hs_config.hs_input_control_points,
        pipeline->LdsVertexBytes(), pipeline->LdsGroupPatches(), pipeline->LdsEmulation()) : std::optional<TessLdsLayout>{};
    const bool lds_readonly_stages = !pipeline->LdsEmulation() || std::ranges::all_of(pipeline->GetStages(), [](const Shader::Info* stage) {
        return !stage || (stage->resource_usage_known && !stage->uses_dma && !stage->uses_direct &&
            !stage->has_storage_images && !stage->uses_shader_clock &&
            std::ranges::none_of(stage->buffers, [](const auto& buffer) { return buffer.is_written; }));
    });
    // PERF-GT7-133 (SHADGT_LDS_OWNED_MEMO=0: as before): the handles of the regions and mirrors,
    // sorted, kept while neither map changes. Each tessellated draw walked both maps for each of
    // its buffers, with a NativeHandle() call per entry, and a buffer that is in neither (a
    // wrapper over imported guest memory, the usual case) walked them whole: ~0.6 ms a frame of the
    // recorder in a GT7 race (~145 such draws a frame, a few hundred regions). Every place that
    // puts a region or mirror in or takes one out moves g_lds_owned_epoch (NoteOwnedMapChange), as
    // does a renderer going; both maps' sizes are checked too. buffer_generation is not used: it
    // also moves for dirty pages, and the set would then be made again for nearly every draw. The
    // chunks are the list's own and few: still walked.
    static constinit Common::ReadOnce<bool> owned_memo_on_once;
    const bool owned_memo_on = owned_memo_on_once([] {
        const char* env = std::getenv("SHADGT_LDS_OWNED_MEMO");
        return !(env && env[0] == '0');
    });
    struct OwnedHandles {
        const NativeRenderer* owner = nullptr;
        u64 epoch = 0;
        size_t regions = 0;
        size_t mirrors = 0;
        std::vector<VkBuffer> handles;
    };
    static thread_local OwnedHandles owned_handles;
    const auto handle_of = [](const auto& buffer) {
        return vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())};
    };
    const u64 owned_epoch = g_lds_owned_epoch.load(std::memory_order_acquire);
    if (owned_memo_on && pipeline->LdsEmulation() &&
        (owned_handles.owner != this || owned_handles.epoch != owned_epoch ||
         owned_handles.regions != regions.size() || owned_handles.mirrors != mirrors.size())) {
        owned_handles.owner = this;
        owned_handles.epoch = owned_epoch;
        owned_handles.regions = regions.size();
        owned_handles.mirrors = mirrors.size();
        owned_handles.handles.clear();
        for (const auto& [_, region] : regions) {
            if (region.buffer) owned_handles.handles.push_back(static_cast<VkBuffer>(handle_of(region.buffer)));
        }
        for (const auto& [_, mirror] : mirrors) {
            if (mirror.buffer) owned_handles.handles.push_back(static_cast<VkBuffer>(handle_of(mirror.buffer)));
        }
        std::ranges::sort(owned_handles.handles);
    }
    const auto lds_owned_buffer = [&](vk::Buffer handle) {
        if (!handle) return true;
        const auto matches = [&](const auto& buffer) { return buffer && handle_of(buffer) == handle; };
        // s.keep can also contain non-owning wrappers over imported guest memory.
        if (std::ranges::any_of(s.chunks, [&](const auto& chunk) { return matches(chunk.buffer); })) return true;
        if (owned_memo_on) {
            return std::ranges::binary_search(owned_handles.handles, static_cast<VkBuffer>(handle));
        }
        for (const auto& [_, region] : regions) if (matches(region.buffer)) return true;
        for (const auto& [_, mirror] : mirrors) if (matches(mirror.buffer)) return true;
        return false;
    };
    const bool lds_owned_buffers = !pipeline->LdsEmulation() ||
        (std::ranges::all_of(b.buffers, [&](const auto& descriptor) { return lds_owned_buffer(descriptor.buffer); }) &&
         std::ranges::all_of(vi->buffers, lds_owned_buffer) && lds_owned_buffer(vi->index_buffer));
    const bool lds_safe_draw = pipeline->LdsEmulation() && !indirect && // NAT-161: direct draws only
        TessLdsSafeShape(regs.num_instances.NumInstances(), quad_triangles, lds_readonly_stages && lds_owned_buffers,
                         !b.stored.empty() || !b.gpu_writes.empty() || b.writes_buffers,
                         regs.reg_array[0xa30e] == ~0u && regs.reg_array[0xa30f] == ~0u) && !has_feedback &&
        !r.FrameDumpActive() && !SceneTrace::Id() && !Native::GpuCheckpoints::Requested() && !GpuMarkers::On() &&
        !scale_composition && !native_fsr_composition &&
        b.push.quad_sample_mask[0] == ~0u && b.push.quad_sample_mask[1] == ~0u;
    const bool lds_batch_candidate = lds_proposed_size && LdsBatchOn() && lds_safe_draw &&
                                     !pipeline->UsesShaderObjects();
    if (!s.lds_readers.empty() && (!lds_batch_candidate || s.lds_readers.size() >= 1024 ||
        s.lds_bytes + lds_proposed_size->size > (32ull << 20))) FlushLdsReaders(0);
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    {
        // DIAG-214 (diagnosis, SHADGT_DIAG_RECORD_DRAWS=1): every 30th frame, each draw reading a
        // 144-byte-stride buffer (GT7's crowd records): its programs, records, depth test, targets.
        static const bool record_draws = Common::DiagEnv("SHADGT_DIAG_RECORD_DRAWS") != nullptr;
        if (record_draws && b.diag_records != 0 && frame % 30 == 0) {
            std::string programs;
            for (const auto* stage : pipeline->GetStages()) {
                if (stage) {
                    programs += fmt::format(" {:#x}", stage->pgm_hash);
                }
            }
            const auto& dc = regs.depth_control;
            const auto& dsa = targets.state.depth_stencil_attachment;
            LOG_WARNING(Render_Vulkan, "DIAG-214: frame {} draw{} records {:#x} | depth {:#x} test {} "
                        "write {} func {} | entry {} {} {}x{} v{} clear {} view {} | c0 {:#x} mask "
                        "{:#x} | indirect {} n {} inst {}", frame,
                        programs, b.diag_records,
                        targets.depth ? targets.depth->info.guest_address : 0, u32(dc.depth_enable),
                        u32(dc.depth_write_enable), u32(dc.depth_func),
                        static_cast<const void*>(targets.depth),
                        targets.depth ? vk::to_string(targets.depth->info.pixel_format) : "-",
                        targets.depth ? targets.depth->info.size.width : 0,
                        targets.depth ? targets.depth->info.size.height : 0,
                        targets.depth ? targets.depth->write_version.load() : 0, dsa.depth_clear,
                        static_cast<const void*>(static_cast<VkImageView>(dsa.image_view)),
                        targets.colors[0] ? targets.colors[0]->info.guest_address : 0,
                        regs.color_target_mask.raw, indirect != nullptr, regs.num_indices,
                        regs.num_instances.NumInstances());
        }
    }
    {
        // DIAG-212 (diagnosis, SHADGT_DIAG_CAPTURE=<hex program>,<every n frames>): every n-th
        // frame, the color target the program's first draw writes, right before that draw, and
        // (in FindDisplay) the display picture the frame ends with.
        // Several programs: <hex>+<hex>+...,<n>; each one's first draw in the frame is captured.
        struct CaptureConfig {
            std::vector<u64> programs;
            u64 every = 30;
        };
        static const CaptureConfig capture = [] {
            CaptureConfig c;
            if (const char* env = Common::DiagEnv("SHADGT_DIAG_CAPTURE"); env && *env) {
                const char* at = env;
                char* end = nullptr;
                while (true) {
                    c.programs.push_back(std::strtoull(at, &end, 16));
                    if (!end || *end != '+') {
                        break;
                    }
                    at = end + 1;
                }
                c.every = end && *end == ',' ? std::max<u64>(std::strtoull(end + 1, nullptr, 10), 1)
                                             : 30;
            }
            return c;
        }();
        static u64 captured_frame = ~u64{0};
        static std::vector<u64> captured;
        if (!capture.programs.empty() && frame % capture.every == 0 && targets.colors[0]) {
            if (captured_frame != frame) {
                captured_frame = frame;
                captured.clear();
            }
            for (const auto* stage : pipeline->GetStages()) {
                if (stage && std::ranges::find(capture.programs, stage->pgm_hash) !=
                                 capture.programs.end() &&
                    std::ranges::find(captured, stage->pgm_hash) == captured.end()) {
                    captured.push_back(stage->pgm_hash);
                    capture_frame = frame;
                    CaptureImage(*targets.colors[0], frame,
                                 fmt::format("before_{:x}", stage->pgm_hash));
                    break;
                }
            }
        }
    }
    // DIAG-208 (diagnosis): the vertex data of a logged draw as the GPU reads it (GT7's probe
    // passes take each triangle's layer, LOD and scale from it).
    if (std::ranges::any_of(targets.colors, [&](const auto* color) { return SeqTraced(color); })) {
        full_vertices(); // FEAT-SGT-090
        for (size_t i = 0; i < vi->buffers.size() && i < 2 && refresh_probes.size() < 64; ++i) {
            const u64 bytes = std::min<u64>(vi->sizes[i], 2048);
            if (bytes == 0 || !vi->buffers[i]) {
                continue;
            }
            auto buffer = device->CreateBuffer({.size = bytes,
                                                .usage = Native::Rhi::BufferUsageStorage |
                                                         Native::Rhi::BufferUsageTransferDst,
                                                .memory = Native::Rhi::MemoryKind::Readback,
                                                .name = "vertex probe"});
            if (!buffer || !buffer->Mapped()) {
                continue;
            }
            GlobalBarrier();
            Ctx().stream.cmd.copyBuffer(vi->buffers[i],
                                  vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                  vk::BufferCopy{.srcOffset = vi->offsets[i], .dstOffset = 0,
                                                 .size = bytes});
            GlobalBarrier();
            const auto* color = *std::ranges::find_if(
                targets.colors, [&](const auto* c) { return SeqTraced(c); });
            refresh_probes.push_back({std::move(buffer), r.scheduler.CurrentTick() + 1, frame,
                                      fmt::format("vertex floats of binding {} (stride {}) of a "
                                                  "draw into {:#x}",
                                                  i, vi->strides[i], color->info.guest_address)});
        }
    }
#endif
    {
        PhaseClock part{stats.record_ns[1]};
        if(!parallel_draw) BeginRendering(hud_black_state ? *hud_black_state : targets.state); // GT7-UW
    }
    // PERF-GT7-303: behind the draw's stops and layout changes, which look at what was recorded since the last one.
    if (frame_copy) frame_copy->Hand(s.cmd.Ring(), false);

    // DLSS-GT7-001 (GT7's temporal path; nothing elsewhere: the scale stays 1 and no shift is
    // asked for): the viewports and scissors of a record into the HUD's larger pictures, and of a
    // menu's interface drawn shifted by the frame's jitter. After UpdateViewportScissorState.
#ifdef RYGT_VR_DEV
    for (const auto* const entry : b.sampled) { // DIAG-GT7-454
        if (entry && entry->image && entry->info.pixel_format == vk::Format::eD16Unorm && entry->info.size.width >= 2048) {
            RytyVrNoteFarMap(entry->image->NativeHandle(), entry->image->Desc().width);
        }
    }
#endif
    // GFX-GT7-454: a far shadow map held larger than the game's.
    const u32 far_shadow = targets.depth && !targets.colors[0]
                               ? std::max(targets.depth->image->Desc().width / std::max(targets.depth->info.size.width, 1u), 1u)
                               : 1u;
    const auto hud_view_state = [&] {
        if (far_shadow > 1) {
            auto viewports = s.dynamic.viewports;
            for (auto& viewport : viewports) {
                viewport.x *= far_shadow;
                viewport.y *= far_shadow;
                viewport.width *= far_shadow;
                viewport.height *= far_shadow;
            }
            s.dynamic.SetViewports(viewports);
            auto scissors = s.dynamic.scissors;
            for (auto& scissor : scissors) {
                scissor.offset.x *= s32(far_shadow);
                scissor.offset.y *= s32(far_shadow);
                scissor.extent.width *= far_shadow;
                scissor.extent.height *= far_shadow;
            }
            s.dynamic.SetScissors(scissors);
        }
        if (hud_scale > 1 && hud_black_state && !hud_unscaled) {
            // The HUD's pictures are hud_scale times the display's size.
            const float k = static_cast<float>(hud_scale);
            auto viewports = s.dynamic.viewports;
            for (auto& viewport : viewports) {
                viewport.x *= k;
                viewport.y *= k;
                viewport.width *= k;
                viewport.height *= k;
            }
            s.dynamic.SetViewports(viewports);
            auto scissors = s.dynamic.scissors;
            for (auto& scissor : scissors) {
                scissor.offset.x *= static_cast<s32>(hud_scale);
                scissor.offset.y *= static_cast<s32>(hud_scale);
                scissor.extent.width *= hud_scale;
                scissor.extent.height *= hud_scale;
            }
            s.dynamic.SetScissors(scissors);
        }
        if (jitter_shift) {
            // Drawn where the jittered scene under it is (temporal.jitter: the scene's shift in
            // pixels, x right, y down).
            auto viewports = s.dynamic.viewports;
            for (auto& viewport : viewports) {
                viewport.x += temporal.jitter[0];
                viewport.y += temporal.jitter[1];
            }
            s.dynamic.SetViewports(viewports);
        }
    };

    // NEO-GTS-511: the positions a multi-sample depth is written with, for its layout changes.
    if (targets.depth && depth_writes && !depth_feedback.read_only &&
        targets.depth->image->Desc().samples > 1) {
        targets.depth->written_locations = r.SampleLocationPattern(pipeline);
    }
    // The renderer's dynamic state code, filling this list's state.
    {
        PhaseClock part{stats.record_ns[2]};
        DynamicState* const saved = Rasterizer::t_dynamic_state;
        Rasterizer::t_dynamic_state = &s.dynamic;
        vk::ImageAspectFlags feedback_aspects{};
        for (const auto* entry : feedback) {
            if (entry == targets.depth && depth_feedback.read_only) {
                continue;
            } else if (entry->info.props.is_depth) {
                feedback_aspects |= vk::ImageAspectFlagBits::eDepth;
                if (entry->info.props.has_stencil) feedback_aspects |= vk::ImageAspectFlagBits::eStencil;
            } else {
                feedback_aspects |= vk::ImageAspectFlagBits::eColor;
            }
        }
        r.ctx->attachment_feedback_loop = feedback_aspects;
        {
            SetupClock clock{Ctx().setup_timed, Native::MemoSetupStateTicks};
            r.UpdateChangedState(pipeline, is_indexed, quad_triangles); // FEAT-SGT-088
        }
#ifdef RYTY_GPU
        const auto* pause_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (pause_fs && Gt7PauseBackdrop::IsLibraryShader(pause_fs->pgm_hash, Gt7PauseBackdrop::FragmentHash) &&
            pipeline->GetGraphicsKey().blend_controls[0] == Gt7PauseBackdrop::AttenuateColor() &&
            (!regs.blend_control[0].enable || regs.color_buffers[0].info.blend_bypass) &&
            RytyGt7RacePaused() && !(temporal.mirror && temporal.frame == frame) &&
            b.sampled.size() == 1 && b.sampled.front()) {
            const bool button = targets.state.width == Gt7PauseBackdrop::CaptureWidth &&
                                targets.state.height == Gt7PauseBackdrop::CaptureHeight;
            // FIX-GT7-860: the panel samples the display after the full blur,
            // before the pause dimmer from the HUD has reached the display.
            const bool panel = targets.state.width == Gt7PauseBackdrop::PanelWidth &&
                               regs.num_indices == 4 && !indirect && !is_indexed &&
                               std::abs(regs.viewports[0].xscale) * 2.f == targets.state.width &&
                               std::abs(regs.viewports[0].yscale) * 4.f == targets.state.height;
            const auto layer = hud_layers.find(b.sampled.front()->info.guest_address);
            if (layer != hud_layers.end() && layer->second.hud_frame == frame &&
                !layer->second.clear_pending &&
                (button || (panel && layer->second.pause_backdrop_frame == frame))) {
                const float brightness = button ? Gt7PauseBackdrop::Brightness
                                                : Gt7PauseBackdrop::PanelBrightness;
                s.dynamic.SetBlendConstants({brightness, brightness, brightness, 1.0f});
                s.dynamic.made_from.blend = 0; // (FEAT-SGT-088: not what the registers give)
            }
        }
#endif
        if (check_repeat) repeat_state = !s.dynamic.Pending(); // FEAT-SGT-095
        hud_view_state(); // DLSS-GT7-001
        if (scale_composition) {
            auto viewports = s.dynamic.viewports;
            auto scissors = s.dynamic.scissors;
            scale_composition = viewports.size() == 1 && scissors.size() == 1 &&
                viewports[0].x == 0.f && viewports[0].width == 1920.f &&
                ((viewports[0].height == 1080.f && viewports[0].y == 0.f) ||
                 (viewports[0].height == -1080.f && viewports[0].y == 1080.f)) &&
                scissors[0].offset.x == 0 && scissors[0].offset.y == 0 &&
                scissors[0].extent.width == 1920 && scissors[0].extent.height == 1080;
            if (scale_composition) {
                viewports[0].x *= 0.5f; viewports[0].y *= 0.5f;
                viewports[0].width *= 0.5f; viewports[0].height *= 0.5f;
                scissors[0].extent = vk::Extent2D{960, 540};
                s.dynamic.SetViewports(viewports);
                s.dynamic.SetScissors(scissors);
            }
        }
        if (native_fsr_composition) {
            auto viewports = s.dynamic.viewports;
            auto scissors = s.dynamic.scissors;
            // WIDE-063: from the game's size (targets now has the wide scene's size).
            const float sx = float(fsr_composition->size.width) / fsr_game_extent.width;
            const float sy = float(fsr_composition->size.height) / fsr_game_extent.height;
            for (auto& v : viewports) {
                v.x *= sx; v.width *= sx; v.y *= sy; v.height *= sy;
            }
            for (auto& sc : scissors) {
                sc.offset = {s32(std::floor(sc.offset.x * sx)), s32(std::floor(sc.offset.y * sy))};
                sc.extent = {u32(std::ceil(sc.extent.width * sx)),
                             u32(std::ceil(sc.extent.height * sy))};
            }
            s.dynamic.SetViewports(viewports);
            s.dynamic.SetScissors(scissors);
        }
        // WIDE-017: the colour selection's car takes turns between two pictures: every other
        // frame its smoothing pass (184b619c) writes it beside the interior's place (an atlas), and
        // what the game then shows from that turn comes out black in the wide scene. Note, per
        // picture width, whether its latest smoothing pass was such a turn; the menu box keeps
        // its previous picture then (RefreshSources).
        if (targets.colors[0] && !s.dynamic.viewports.empty()) {
            const auto* frag = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            static const auto scene = RytySceneSize();
            const auto& info = targets.colors[0]->info;
            // PERF-SGT-337: the race-view check reads the clock, so it comes last, only for the
            // smoothing pass's own draws and no longer for every draw of the frame.
            if (frag && frag->pgm_hash == 0x184b619c && scene.width > 1920 &&
                info.size.width == scene.width && info.size.height == scene.height &&
                !Ryty::Camera::RaceViewActive()) {
                if (info.pixel_format == vk::Format::eB10G11R11UfloatPack32) {
                    g_taa_in_place.store(info.guest_address, std::memory_order_relaxed); // WIDE-018
                }
                if (info.pixel_format == vk::Format::eR16G16B16A16Sfloat) {
                    g_taa_history.store(info.guest_address, std::memory_order_relaxed); // WIDE-018
                }
                NoteAtlasTurn(u32(std::lround(s.dynamic.viewports[0].width)),
                              s.dynamic.viewports[0].x > 0.5f,
                              info.pixel_format == vk::Format::eB10G11R11UfloatPack32
                                  ? 0
                                  : s32(std::lround(s.dynamic.viewports[0].x)));
            }
        }
        if(!parallel_draw) s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
        Rasterizer::t_dynamic_state = saved;
    }
    {
        PhaseClock part{stats.record_ns[3]};
        SetupClock setup{Ctx().setup_timed, Native::MemoSetupVertexTicks};
        if (vertex_record) {
            BindVertexRecord(*vertex_record, vertex_index); // FEAT-SGT-090
        } else if(!parallel_draw) RecordVertexIndex(*vi);
    }
    const u32 index_count = vi->index_count;
    const CmdBuf cmdbuf{s.cmd};
    retired_pipeline_owners.Hold(pipeline_owner);
    {
        PhaseClock part{stats.record_ns[4]};
        if (!parallel_draw) BindGraphics(s, *pipeline, pipeline_owner);
    }
    {
        PhaseClock part{stats.record_ns[5]};
        if(parallel_draw) {
            std::shared_ptr<AheadLease> ahead;std::function<void()> ahead_release;
            std::size_t ahead_slot=parallel->ahead_flights.size();
            if(!serial_split_prebound && from_prepared && prepared && AheadRequested()) {
                ahead=std::static_pointer_cast<AheadLease>(prepared->ahead_descriptor_lease.load(std::memory_order_acquire));
                if(ahead && ahead->context && ahead->lease && ahead->context->mode.load(std::memory_order_acquire)) {
                    for(std::size_t n=0;n<parallel->ahead_flights.size();++n) {
                        const auto i=(parallel->ahead_cursor+n)%parallel->ahead_flights.size();
                        if(!parallel->ahead_flights[i].release){ahead_slot=i;parallel->ahead_cursor=(i+1)%parallel->ahead_flights.size();break;}
                    }
                    if(ahead_slot<parallel->ahead_flights.size()) {
                        try {ahead_release=[owner=ahead]{};parallel_bindings.ahead=ahead.get();}
                        catch(...) {ahead_slot=parallel->ahead_flights.size();}
                    }
                    else ahead->context->capacity.fetch_add(1,std::memory_order_relaxed);
                }
            }
            // Retain before PushBindings: an exception after caching an ahead set must
            // not allow its pool to reset while that cache entry is still reachable.
            if(ahead && ahead_slot<parallel->ahead_flights.size()) {
                parallel->ahead_flights[ahead_slot].lease=ahead;parallel->ahead_flights[ahead_slot].release=std::move(ahead_release);parallel->ahead_flights[ahead_slot].tick=0;++parallel->ahead_live;
            }
            if(!serial_split_prebound) {
                // PERF-GTS-398: the worker looks the sets up when it records the draw.
                parallel_late_bind=from_prepared && prepared && prepared->pipeline==pipeline &&
                    CanBindLate(*pipeline,b);
                if(parallel_late_bind) {
                    LongSetsUpkeep();
                } else {
                parallel_bindings.write_structure_proven=true; // descriptor_safe validated every source row
                set_count_proof();
                {ScopedParallelBindingCapture capture{parallel_bindings};PushBindings(*pipeline,vk::PipelineBindPoint::eGraphics,b);}
                }
            }
            if(parallel_bindings.ahead_used) {
                ASSERT_MSG(ahead && ahead_slot<parallel->ahead_flights.size(),"ahead descriptor lease missing");
                ahead->used=true;ahead->context->used.fetch_add(1,std::memory_order_relaxed);
            } else if(ahead && ahead_slot<parallel->ahead_flights.size()) {
                // No ahead set reached the cache or command stream.
                auto& flight=parallel->ahead_flights[ahead_slot];flight.lease.reset();flight.release={};--parallel->ahead_live;
            }
            static_assert(Shader::Backend::MaxDescriptorSets<=32);
            bool missing=false;
            if(!b.writes.empty()) for(u32 i=0;i<b.grouped_writes.size();++i) {
                if(i==pipeline->PushSet() || b.grouped_writes[i].empty())continue;
                parallel_required_sets|=u32{1}<<i;
                if(!parallel_late_bind && !parallel_bindings.sets[i])missing=true;
            }
            if(missing) {
                // A fresh secondary cannot inherit a serial command buffer's old
                // descriptor bindings. Never enqueue an incomplete packet.
                if(parallel->active->draws.empty()) {
                    NATIVE_DIAGNOSTIC(++parallel->pass_closure.empty_aborts[parallel->pass_closure.origin]);
                    parallel->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::Abandoned);
                    ASSERT_MSG(parallel->sync_pins.CancelEmpty(parallel->pin_slot),"parallel empty owner slot not empty");
                    parallel->pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
                    parallel->scratch_draws.swap(parallel->active->draws);
                    parallel->active.reset();parallel->lease.reset();s.rendering=false;
                    s.dynamic.Invalidate();s.pipelines.Invalidate();s.vertex_state_known=false;
                } else {EndRendering(CloseMissingSets);PassBarrier();}
                if(preclosed_serial_scope)NATIVE_DIAGNOSTIC(++parallel->natural_binding_skip);
                NATIVE_DIAGNOSTIC(++parallel->missing_sets);NATIVE_DIAGNOSTIC(++stats.skipped);
                return;
            }
        } else {
            const u64 push_start = Native::MemoCountsOn() ? __rdtsc() : 0; // FEAT-SGT-085
            PushBindings(*pipeline, vk::PipelineBindPoint::eGraphics, b);
            if (push_start) Native::MemoCount(Native::MemoPushTicks, __rdtsc() - push_start);
        }
        if (one_off_observer && one_off_observer->HasWatches()) {
            const auto outputs = GetOneOffOutputs(regs);
            for (size_t i = 0; i < outputs.count; ++i) one_off_observer->Redrawn(outputs.keys[i]);
        }
    }
    note_race_hud(); // GT7-UW
    // DLSS-GT7-001: a draw that reads a display picture back (GT7's interface copies what is
    // under a panel or a page into its scratch picture, for frosted panels and whole pages).
    if (Gt7TemporalRequested() && temporal.display_read_frame != frame) {
        for (const auto* sampled : b.sampled) {
            if (sampled && IsDisplayAddress(sampled->info.guest_address)) {
                temporal.display_read_frame = frame;
                break;
            }
        }
    }
    {
        PhaseClock part{stats.record_ns[6]};
        const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [vertex_offset, instance_offset] =
            DrawOffsets(regs, vs_info, pipeline->GetFetchShader());
        const u32 instances = regs.num_instances.NumInstances();
        const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
#if !defined(NDEBUG)
        scene_trace.Programs(vs_info.pgm_hash,fs?fs->pgm_hash:0);
#endif
        if(SceneTrace::Id()) {
            const auto& d=s.dynamic;
            r.FrameDumpEvent(fmt::format("scene-occlusion-registers id={} db_render={:08x} db_count={:08x} db_depth_view={:08x} db_override={:08x}",SceneTrace::Id(),regs.reg_array[0xA000],regs.reg_array[0xA001],regs.reg_array[0xA002],regs.reg_array[0xA003]));
            r.FrameDumpEvent(fmt::format("scene-draw id={} vs={:#x} ps={:#x} indices={} instances={} vertex_offset={} instance_offset={} depth_test={} depth_write={} compare={} bias_enable={} depth_bias={}/{}/{} cull={} front={} discard={} viewport_count={} depth_target={:#x} size={}x{} layers={}",
                SceneTrace::Id(),vs_info.pgm_hash,fs?fs->pgm_hash:0,regs.num_indices,instances,vertex_offset,instance_offset,
                d.depth_test_enabled,d.depth_write_enabled,u32(d.depth_compare_op),d.depth_bias_enabled,d.depth_bias_constant,d.depth_bias_slope,d.depth_bias_clamp,
                u32(d.cull_mode),u32(d.front_face),d.rasterizer_discard_enable,d.viewports.size(),targets.depth?targets.depth->info.guest_address:0,targets.state.width,targets.state.height,targets.state.num_layers));
            if(targets.depth)r.FrameDumpEvent(fmt::format("scene-depth id={} address={:#x} format={} clear_depth={} clear_stencil={} write={}",SceneTrace::Id(),targets.depth->info.guest_address,u32(targets.depth->info.pixel_format),targets.state.depth_stencil_attachment.depth_clear,targets.state.depth_stencil_attachment.stencil_clear,d.depth_write_enabled));
            for(size_t cb=0;cb<targets.colors.size();++cb)if(const auto* e=targets.colors[cb])r.FrameDumpEvent(fmt::format("scene-target id={} attachment={} address={:#x} size={}x{} format={} samples={} levels={} layers={} mask={} clear={}",SceneTrace::Id(),cb,e->info.guest_address,e->info.size.width,e->info.size.height,u32(e->info.pixel_format),e->info.num_samples,e->info.resources.levels,e->info.resources.layers,regs.color_target_mask.GetMask(cb),targets.state.color_attachments[cb].is_clear));
            for(size_t vi=0;vi<d.viewports.size();++vi){const auto& v=d.viewports[vi];r.FrameDumpEvent(fmt::format("scene-viewport id={} slot={} xy={}/{} size={}/{} depth={}/{}",SceneTrace::Id(),vi,v.x,v.y,v.width,v.height,v.minDepth,v.maxDepth));}
        }
        if(parallel_draw) {
            auto& draws=parallel->active->draws;
            draws.emplace_back();
            struct UnfinishedDrawGuard {
                std::vector<Native::Parallel::Draw>& draws;
                bool committed=false;
                ~UnfinishedDrawGuard() {if(!committed)draws.pop_back();}
            } unfinished_draw_guard{draws};
            auto& captured=draws.back();
            captured.pipeline=pipeline->Handle();captured.layout=pipeline->GetLayout();
            captured.pipeline_owner=prepared->pipeline_keepalive;captured.dynamic=s.dynamic;captured.push=b.push;
            captured.sets=parallel_bindings.sets;captured.required_sets_mask=parallel_required_sets;
            captured.dynamic_counts=parallel_bindings.dynamic_counts;captured.dynamic_offsets=parallel_bindings.dynamic_offsets; // FIX-GTS-394
            if(parallel_late_bind) {
                // PERF-GTS-398: the packet points at the prepared draw, which is kept until the
                // list's passes have been recorded (Splice).
                prepared->late_dead_seq=long_sets.dead_count;
                prepared->late_retire_tick=r.scheduler.CurrentTick()+1;
                captured.late_bind=&NativeRenderer::BindLateThunk;captured.late_owner=this;captured.late_prepared=prepared;
                late_bound_prepared.push_back(prepared);give_back.p=nullptr;
            }
            captured.immutable_upload_buffers_verified=true;captured.push_writes=std::move(parallel_push_writes);
            captured.push_set=pipeline->PushSet()<captured.sets.size()?pipeline->PushSet():static_cast<u32>(captured.sets.size());
            captured.descriptor_bytes=parallel_descriptor_bytes;
            captured.vertex_attribute_count=static_cast<u32>(vi->attributes.size());
            captured.vertex_binding_count=static_cast<u32>(vi->input_bindings.size());
            captured.vertex_buffer_count=static_cast<u32>(vi->buffers.size());
            captured.vertex_backing_verified=true;
            captured.vertex_attributes.assign(vi->attributes.begin(),vi->attributes.end());
            captured.vertex_bindings.assign(vi->input_bindings.begin(),vi->input_bindings.end());
            captured.vertex_buffers.assign(vi->buffers.begin(),vi->buffers.end());
            captured.vertex_offsets.assign(vi->offsets.begin(),vi->offsets.end());
            captured.vertex_sizes.assign(vi->sizes.begin(),vi->sizes.end());
            captured.vertex_strides.assign(vi->strides.begin(),vi->strides.end());
            captured.vertices=regs.num_indices;captured.instances=instances;
            captured.first_vertex=vertex_offset;captured.first_instance=instance_offset;
            if(is_indexed) {captured.indexed=true;captured.index_backing_verified=parallel_index_safe;
                captured.index_buffer=vi->index_buffer;captured.index_offset=vi->index_offset;captured.index_size=parallel_index_bytes;
                captured.index_type=vi->index_type;captured.vertex_offset=s32(vertex_offset);}
            ASSERT_MSG(parallel->sync_pins.Pin(parallel->pin_slot,captured.pipeline_owner),"parallel pipeline owner pin failed");
            if(ParallelGateDiagEnabled()) {const auto n=captured.vertex_buffer_count;
                NATIVE_DIAGNOSTIC(++parallel->captured_vertex_counts[n==0?0:n==1?1:n<4?2:n<8?3:n<16?4:n<32?5:6]);NATIVE_DIAGNOSTIC(parallel->captured_vertex_sum+=n);}
            unfinished_draw_guard.committed=true;pending_draw_guard.committed=true;NATIVE_DIAGNOSTIC(++parallel->draws);
            if(serial_split_started)NATIVE_DIAGNOSTIC(++parallel->serial_split_first_draws);
            if(preclosed_serial_scope)NATIVE_DIAGNOSTIC(++parallel->natural_captured);
            // Use one worker invocation and command list for the whole scope.
            // Publish from the first fully admitted draw. Later packets share
            // this worker/list and retain the ordered prefix until pass closure.
            if(parallel->draw_stream || !parallel->stream_attempted) {
                parallel->descriptor_updates.Flush(r.instance.GetDevice(),PendingDescriptorUpdates::EndPass);
                if(parallel->draw_stream) {
                    ASSERT_MSG(parallel->coordinator->PublishStream(parallel->draw_stream,draws.size()),
                               "parallel draw publication failed");
                } else {
                    parallel->stream_attempted=true;
                    parallel->draw_stream=parallel->coordinator->BeginStream(parallel->epoch,parallel->active,
                        s.list,parallel->lease);
                }
            }
        } else {
        SceneTrace::GpuBegin(s.cmd);
        if (Native::GpuCheckpoints::Requested()) {
            const auto vs_hash = vs_info.pgm_hash, fs_hash = fs ? fs->pgm_hash : 0;
            const auto count = regs.num_indices;
            const auto captured_frame = frame;
            s.cmd.Invoke([=](vk::CommandBuffer cmd) {
                Native::GpuCheckpoints::Record(static_cast<VkCommandBuffer>(cmd), 1, captured_frame,
                                               vs_hash, fs_hash, count);
            });
        }
        // DIAG-SGT-473: the GPU's own record of starting and finishing this draw.
        u32 gpu_marker = 0;
        if (GpuMarkers::On()) {
            auto& in = GpuMarkers::Inputs(); // DIAG-SGT-474: the rest of what it is fed
            in.vertex_offset = s32(vertex_offset);
            in.instance_offset = instance_offset;
            in.indirect = indirect != nullptr;
            if (!s.dynamic.viewports.empty()) {
                const auto& v = s.dynamic.viewports[0];
                in.viewport = {v.x, v.y, v.width, v.height};
            }
            if (!s.dynamic.scissors.empty()) {
                const auto& c = s.dynamic.scissors[0];
                in.scissor = {c.offset.x, c.offset.y, s32(c.extent.width), s32(c.extent.height)};
            }
            in.width = targets.state.width;
            in.height = targets.state.height;
            const auto& key = pipeline->GetGraphicsKey();
            gpu_marker = GpuMarkers::Begin(s.cmd, GpuMarkers::Kind::Draw, frame,
                                           XXH3_64bits(&key, sizeof(key)), pipeline->GetStages(),
                                           u64(regs.num_indices) | u64(instances) << 32);
        }
        // DIAG-243: the draws recorded last, for the report of a lost device.
        if (r.instance.NotesDrawsForFault()) {
            const auto& key = pipeline->GetGraphicsKey();
            NoteDrawForFault(XXH3_64bits(&key, sizeof(key)),
                             (pipeline->LdsEmulation() & 0xff) |
                                 (u32(regs.stage_enable.hs_en != 0) << 8));
        }
        // WIDE-008/031/060: the draw is split from its preparation, so the 32:9 paths can
        // issue it with their own viewports and scissors (several times for a split HUD element).
        const auto prepare_draw = [&] {
        retired_pipeline_owners.Hold(pipeline_owner);
        if (depth_snapshot) {
            // Preparation may splice after the copy. Retain the image again in
            // the actual draw stream immediately before recording its read.
            Native::ReserveAdditional(s.writeback_plan_leases, 1);
            s.writeback_plan_leases.push_back(depth_snapshot);
        }
        };
        CmdBuf::DrawNumbers* numbers = nullptr; // PERF-GT7-714
        u64 numbers_at = 0;
        // FIX-GT7-302: keep the normal attachment clears but omit the map's
        // opaque scene composite from both HUD records. Draw it twice below.
        const bool record_map = map_coefficient_states[0] && map_coefficient_states[1] &&
                                b.sampled.size() == 2 && !hud_mirrored;
        u32 map_record = 0;
        const auto issue = [&] {
        // PERF-SGT-478: PushBindings made no tables: the draw would read the last draw's, and
        // constants are read unchecked.
        if (b.failed) return;
        const CmdBuf cmdbuf{Ctx().stream.cmd}; // GT7-UW: the HUD list's when it is swapped in
        if (record_map && !map_record) return;
        constexpr u32 map_flag_offset = u32(offsetof(Shader::PushData, buf_offsets)) +
                                        Shader::PushData::Sample0OffsetsByte;
        if (map_record) {
            cmdbuf.pushConstants(pipeline->GetLayout(), AllGraphicsStageBits, map_flag_offset, 4u,
                                 &map_record);
        }
        SCOPE_EXIT {
            if (map_record) {
                cmdbuf.pushConstants(pipeline->GetLayout(), AllGraphicsStageBits, map_flag_offset, 4u,
                                     &b.push.buf_offsets[Shader::PushData::Sample0OffsetsByte]);
            }
        };
        const OcclusionScope occlusion_scope{*this, regs}; // FIX-SGT-314
        if (indirect) {
            RecordIndirect(*indirect, *arguments, is_indexed); // NAT-161
            return;
        }
        if (RytyVr::t_star_box.known && !quad_triangles) { // PERF-GT7-336: right before its draw
            cmdbuf.Invoke([stars = RytyVr::t_star_box](vk::CommandBuffer) { RytyVr::StarsNext(stars); });
        }
        if (quad_triangles) {
            if (index_count != 0) {
                cmdbuf.drawIndexed(index_count, instances, 0, s32(vertex_offset),
                                   instance_offset);
            }
        } else {
            numbers = cmdbuf.drawKept({regs.num_indices, instances, instance_offset, s32(vertex_offset), is_indexed}, numbers_at);
        }
        };
        const auto record_draw = [&] {
            prepare_draw();
            issue();
        };
        // GT7-UW / DLSS-GT7-001: the draw's state again, for a record of it into another target
        // or another list (the HUD pictures, the display itself, DLSS's own pictures).
        const auto bind_state = [&] {
            DynamicState* const saved = Rasterizer::t_dynamic_state;
            Rasterizer::t_dynamic_state = &s.dynamic;
            r.UpdateViewportScissorState();
            hud_view_state();
            r.UpdateDepthStencilState();
            r.UpdatePrimitiveState(is_indexed, quad_triangles);
            r.UpdateRasterizationState(pipeline);
            r.UpdateColorBlendingState(pipeline);
            s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
            Rasterizer::t_dynamic_state = saved;
            full_vertices();
            RecordVertexIndex(*vi);
            BindGraphics(s, *pipeline, pipeline_owner);
            PushBindings(*pipeline, vk::PipelineBindPoint::eGraphics, b);
        };
        const auto record_wide_draw = [&] {
            prepare_draw();
            // WIDE-060: photo mode's settings pages show the camera's picture in a box (1380x946 of
            // the 16:9 page). In the race session the camera is widened, so the picture in the box
            // was squeezed sideways. Drawn twice as wide around the box's centre, its scissor keeping
            // it inside the box, it shows the middle of the picture at its proper shape.
            const bool photo_box = fs && fs->pgm_hash == 0xcc4e73c3 && RytyGtsPhotoMode() &&
                                   !s.dynamic.viewports.empty() && targets.colors[0] &&
                                   UiHires::KnownAddress(targets.colors[0]->info.guest_address) &&
                                   std::abs(s.dynamic.viewports[0].width) < 1900.0f;
            if (photo_box) {
                const auto viewports = s.dynamic.viewports;
                auto vps = viewports;
                for (auto& v : vps) {
                    const float centre = v.x + v.width * 0.5f;
                    v.width *= 2.0f;
                    v.x = centre - v.width * 0.5f;
                }
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                issue();
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(viewports.size()), viewports.data()));
            } else if (hud_spread && !s.dynamic.viewports.empty() &&
                s.dynamic.viewports.size() == s.dynamic.scissors.size()) {
                // WIDE-008: where the element goes (WideHud), then drawn there.
                const auto viewports = s.dynamic.viewports;
                const auto scissors = s.dynamic.scissors;
                auto& hud = WideHud::Get();
                std::scoped_lock hud_lock{hud.mutex};
                WideHud::BeginFrame(r.instance, r.scheduler, hud, WideHud::passes, hud_rect);
                const float hx = float(hud_rect.offset.x), hy = float(hud_rect.offset.y);
                const float w = float(hud_rect.extent.width), h = float(hud_rect.extent.height);
                const auto& sc0 = scissors[0];
                const float fx0 = std::max(0.0f, (float(sc0.offset.x) - hx) / w);
                const float fx1 = std::min(1.0f, (float(sc0.offset.x + s32(sc0.extent.width)) - hx) / w);
                const float fy0 = std::max(0.0f, (float(sc0.offset.y) - hy) / h);
                const float fy1 = std::min(1.0f, (float(sc0.offset.y + s32(sc0.extent.height)) - hy) / h);
                const bool whole_hud = fx0 <= 0.002f && fx1 >= 0.998f && fy0 <= 0.002f && fy1 >= 0.998f;
                WideHud::Place place = WideHud::Place::Split;
                u64 key = 0, id = 0;
                float item_y0 = -1.0f; // WIDE-055: top of an element placed on its own
                // FEAT-SGT-209: on a taller screen, where an element placed on its own goes up or
                // down (HudTall::Move of its box); 0 for the others.
                s32 tall_move = 0;
                const bool tall = UiHires::Tall();
                // WIDE-010: from the geometry where it can be read (the scissor still clips it).
                std::optional<std::array<float, 4>> bounds;
                if (fx1 > fx0 && fy1 > fy0) {
                    bounds = HudBounds(*pipeline, regs, vs_info);
                }
                if (bounds) {
                    const auto [u0, u1, v0, v1] = *bounds;
                    const float bx0 = std::max(u0, fx0), bx1 = std::min(u1, fx1);
                    const float by0 = std::max(v0, fy0), by1 = std::min(v1, fy1);
                    item_y0 = by0;
                    if (tall && bx1 > bx0 && by1 > by0) {
                        tall_move = HudTall::Move(bx0, bx1, by0, by1, 0.025f);
                    }
                    if (bx1 <= bx0 || by1 <= by0) {
                        place = WideHud::Place::Middle; // off the HUD: as the game drew it
                    } else if (bx0 <= 0.01f && bx1 >= 0.99f && by0 <= 0.01f && by1 >= 0.99f) {
                        place = WideHud::Place::Fill;
                    } else {
                        // A panel reaching a little past its side's edge still belongs to it.
                        place = WideHud::FromScissor(bx0, bx1, by0, by1, 0.025f);
                    }
                } else if (!whole_hud) {
                    item_y0 = fy0;
                    place = fx1 > fx0 && fy1 > fy0 ? WideHud::FromScissor(fx0, fx1, fy0, fy1)
                                                   : WideHud::Place::Bar; // outside the HUD
                    if (tall && fx1 > fx0 && fy1 > fy0) {
                        tall_move = HudTall::Move(fx0, fx1, fy0, fy1);
                    }
                } else if (fs && IsSceneCompositionShader(fs->pgm_hash)) {
                    // WIDE-038: a 3D scene composed in the HUD's pass (the results screen's driver)
                    // covers the whole screen: always a fill, so what is drawn over it stays whole.
                    // Its place was worked out frame by frame (whole-screen draws without readable
                    // geometry) and came out "fill" in some frames and "split" in others, so the
                    // results screen flickered between its 16:9 layout and one spread to the edges.
                    place = WideHud::Place::Fill;
                } else {
                    key = (u64(vs_info.pgm_hash) << 32) ^ u64(fs ? fs->pgm_hash : 0) ^
                          (u64(regs.num_indices) << 20);
                    const u32 nth = hud.seen[key]++;
                    id = key ^ (u64(nth + 1) * 0x9e3779b97f4a7c15ull);
                    if (const auto found = hud.verdicts.find(id); found != hud.verdicts.end()) {
                        const auto last = hud.last_seen.find(key);
                        if (last != hud.last_seen.end() && last->second == found->second.equals) {
                            place = found->second.place;
                        }
                    }
                }
                // WIDE-012: what is drawn over a whole-screen darkening (the pause menu, its cursor)
                // stays whole in the middle, where the game expects it.
                if (place == WideHud::Place::Fill) {
                    hud.overlay = true;
                } else if (hud.overlay && place != WideHud::Place::Bar) {
                    place = WideHud::Place::Middle;
                }
                // WIDE-055: the replay's control bar (bottom 16%: the camera hint, lap time, buttons,
                // progress line, exit) stays whole in the middle: spread, its pieces landed apart
                // (the hint's last letters, the restart button, the exit sign).
                if (Ryty::Camera::ReplayOn() && item_y0 >= 0.84f &&
                    (place == WideHud::Place::Left || place == WideHud::Place::Right)) {
                    place = WideHud::Place::Middle;
                }
                ++hud.counts[u32(place)];
                // FEAT-SGT-209: on a taller screen nothing moves sideways (no sides); the top
                // pieces move up and the bottom row down by the band's height instead.
                const s32 shift = tall ? 0 : hud_rect.offset.x;
                const s32 lift = tall ? hud_rect.offset.y : 0;
                if (place == WideHud::Place::Left || place == WideHud::Place::Middle ||
                    place == WideHud::Place::Right) {
                    // Whole, on its side (clipped to the HUD as before).
                    const s32 dx = place == WideHud::Place::Left    ? -shift
                                 : place == WideHud::Place::Right ? shift
                                                                   : 0;
                    // What is drawn over a whole-screen darkening stays where the game drew it.
                    const s32 dy = place == WideHud::Place::Middle && hud.overlay ? 0
                                                                                  : tall_move * lift;
                    auto vps = viewports;
                    auto scs = scissors;
                    bool any = false;
                    for (size_t i = 0; i < scs.size(); ++i) {
                        const s32 x0 = std::max<s32>(scs[i].offset.x, hud_rect.offset.x);
                        const s32 y0 = std::max<s32>(scs[i].offset.y, hud_rect.offset.y);
                        const s32 x1 = std::min<s32>(scs[i].offset.x + s32(scs[i].extent.width),
                                                     hud_rect.offset.x + s32(hud_rect.extent.width));
                        const s32 y1 = std::min<s32>(scs[i].offset.y + s32(scs[i].extent.height),
                                                     hud_rect.offset.y + s32(hud_rect.extent.height));
                        if (x1 <= x0 || y1 <= y0) {
                            scs[i] = vk::Rect2D{{0, 0}, {0, 0}};
                            continue;
                        }
                        any = true;
                        scs[i] = vk::Rect2D{{std::max<s32>(x0 + dx, 0), std::max<s32>(y0 + dy, 0)},
                                            {u32(x1 - x0), u32(y1 - y0)}};
                        vps[i].x += float(dx);
                        vps[i].y += float(dy);
                    }
                    if (any) {
                        s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                        s.cmd.setScissorWithCount(vk::ArrayProxy<const vk::Rect2D>(u32(scs.size()), scs.data()));
                        issue();
                    }
                } else if (place == WideHud::Place::Fill) {
                    // Over the whole screen: the HUD's width stretched to the output's.
                    const float k = float(2 * hud_rect.offset.x + s32(hud_rect.extent.width)) / w;
                    // WIDE-039: a 16:9 copy of the screen (the time trial results' blurred backdrop)
                    // is enlarged evenly instead, so it keeps its proportions; its top and bottom
                    // fall off the screen. The scene's own picture is wide and still stretched.
                    bool screen_copy = false, scene_picture = false;
                    {
                        static const auto scene = RytySceneSize();
                        for (const auto* e : b.sampled) {
                            if (!e) continue;
                            const auto& size = e->info.size;
                            if ((size.width == scene.width && size.height == scene.height) ||
                                (size.width == 3840 && size.height == 2160)) {
                                scene_picture = true;
                            } else if (size.width >= 900 && e->from_cpu &&
                                       size.width * 9 >= size.height * 15 &&
                                       size.width * 9 <= size.height * 17) {
                                std::scoped_lock sources_lock{
                                    const_cast<Native::ImageEntry*>(e)->sources_mutex};
                                screen_copy |= !e->sources.empty();
                            }
                        }
                    }
                    const bool even = screen_copy && !scene_picture;
                    if (even) {
                        static std::atomic<u32> logged{};
                        if (logged.fetch_add(1, std::memory_order_relaxed) < 3) {
                            std::fprintf(stderr, "[wide] WIDE-048 screen copy backdrop not drawn "
                                                 "(fs %#llx)\n",
                                         static_cast<unsigned long long>(fs ? fs->pgm_hash : 0));
                        }
                    }
                    const float cy = hy + h * 0.5f;
                    if (even) {
                        // WIDE-048: during the race that copy is the pause menus' backdrop (Driving
                        // Options, the replay's save question): the game's 16:9 copy of the screen,
                        // made from the widened picture, so it showed two mismatched views
                        // (WIDE-039 enlarged it, WIDE-046 kept it 16:9 with black sides). It is not
                        // drawn: the race picture stays behind the menu, as with the pause menu.
                    } else {
                    auto vps = viewports;
                    auto scs = scissors;
                    // FEAT-SGT-209: on a taller screen, the HUD's height stretched to the
                    // output's instead (the pause menu's darkening covers the bands too).
                    const float kh = float(2 * hud_rect.offset.y + s32(hud_rect.extent.height)) / h;
                    for (size_t i = 0; i < scs.size(); ++i) {
                        if (tall) {
                            vps[i].y = (vps[i].y - hy) * kh;
                            vps[i].height *= kh;
                            scs[i] = vk::Rect2D{{scs[i].offset.x, 0},
                                                {scs[i].extent.width,
                                                 u32(2 * hud_rect.offset.y) + hud_rect.extent.height}};
                            continue;
                        }
                        vps[i].x = (vps[i].x - hx) * k;
                        vps[i].width *= k;
                        if (even) {
                            vps[i].y = cy + (vps[i].y - cy) * k;
                            vps[i].height *= k;
                        }
                        scs[i] = vk::Rect2D{{0, scs[i].offset.y},
                                            {u32(2 * hud_rect.offset.x) + hud_rect.extent.width,
                                             scs[i].extent.height}};
                    }
                    s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                    s.cmd.setScissorWithCount(vk::ArrayProxy<const vk::Rect2D>(u32(scs.size()), scs.data()));
                    issue();
                    } // WIDE-046
                } else if (place == WideHud::Place::Split) {
                    // Once per zone, each part moved with its zone, its pixels counted.
                    auto& slot = hud.slots[hud.current];
                    s32 ordinal = -1;
                    if (whole_hud && hud.measuring && slot.ids.size() < WideHud::kMaxDraws) {
                        ordinal = s32(slot.ids.size());
                        slot.ids.push_back(id);
                        slot.keys.push_back(key);
                        slot.issued.push_back(0);
                    }
                    const auto& zones = WideHud::ActiveZones(); // FEAT-SGT-209: tall ones there
                    for (u32 z = 0; z < WideHud::kZones; ++z) {
                        const auto& zone = zones[z];
                        const s32 px0 = hud_rect.offset.x + s32(std::lround(zone.u0 * w));
                        const s32 px1 = hud_rect.offset.x + s32(std::lround(zone.u1 * w));
                        const s32 py0 = hud_rect.offset.y + s32(std::lround(zone.v0 * h));
                        const s32 py1 = hud_rect.offset.y + s32(std::lround(zone.v1 * h));
                        const s32 dx = zone.move * shift;
                        const s32 dy = zone.move * lift;
                        auto vps = viewports;
                        auto scs = scissors;
                        bool any = false;
                        for (size_t i = 0; i < scs.size(); ++i) {
                            const s32 x0 = std::max<s32>(scs[i].offset.x, px0);
                            const s32 y0 = std::max<s32>(scs[i].offset.y, py0);
                            const s32 x1 =
                                std::min<s32>(scs[i].offset.x + s32(scs[i].extent.width), px1);
                            const s32 y1 =
                                std::min<s32>(scs[i].offset.y + s32(scs[i].extent.height), py1);
                            if (x1 <= x0 || y1 <= y0) {
                                scs[i] = vk::Rect2D{{0, 0}, {0, 0}};
                                continue;
                            }
                            any = true;
                            scs[i] = vk::Rect2D{{std::max<s32>(x0 + dx, 0), std::max<s32>(y0 + dy, 0)},
                                                {u32(x1 - x0), u32(y1 - y0)}};
                            vps[i].x += float(dx);
                            vps[i].y += float(dy);
                        }
                        if (!any) {
                            continue;
                        }
                        s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                        s.cmd.setScissorWithCount(vk::ArrayProxy<const vk::Rect2D>(u32(scs.size()), scs.data()));
                        if (ordinal >= 0) {
                            const vk::QueryPool pool = slot.pool;
                            const u32 query = u32(ordinal) * WideHud::kZones + z;
                            s.cmd.Invoke([=](vk::CommandBuffer cmd) { cmd.beginQuery(pool, query, {}); });
                            issue();
                            s.cmd.Invoke([=](vk::CommandBuffer cmd) { cmd.endQuery(pool, query); });
                            slot.issued[ordinal] |= u16(1u << z);
                        } else {
                            issue();
                        }
                    }
                }
                // Back to what the dynamic state cache recorded.
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(viewports.size()), viewports.data()));
                s.cmd.setScissorWithCount(vk::ArrayProxy<const vk::Rect2D>(u32(scissors.size()), scissors.data()));
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) == 0) {
                    std::fprintf(stderr, "[wide] race HUD spread to the screen's edges\n");
                }
            } else if (widen_3d && !s.dynamic.viewports.empty()) {
                // WIDE-031: the 3D draw narrowed around its viewport's centre.
                const auto viewports = s.dynamic.viewports;
                auto vps = viewports;
                const float factor = WideFactor();
                for (auto& v : vps) {
                    const float centre = v.x + v.width * 0.5f;
                    v.width *= factor;
                    v.x = centre - v.width * 0.5f;
                }
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                issue();
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(viewports.size()), viewports.data()));
            } else if (float jx, jy; targets.depth &&
                       targets.depth->info.resources.layers == 2 && targets.depth->info.size.width >= 1024 &&
                       !s.dynamic.viewports.empty() && RytyVr::FrameJitter(jx, jy)) {
                // GFX-GT7-366: the scene's draws into the eyes moved by this frame's sub-pixel
                // jitter, as the game moves its flat view for its TAA (the motion stays as it is).
                const auto viewports = s.dynamic.viewports;
                auto vps = viewports;
                const float px = jx * float(targets.depth->info.size.width);
                const float py = jy * float(targets.depth->info.size.height);
                for (auto& v : vps) v.x += px, v.y += py;
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(vps.size()), vps.data()));
                issue();
                plain_draw = repeated.moved_viewports = true;
                kept_numbers = numbers, kept_numbers_at = numbers_at;
                repeated.viewports.assign(vps.begin(), vps.end());
                repeated.own_viewports.assign(viewports.begin(), viewports.end());
                s.cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>(u32(viewports.size()), viewports.data()));
            } else {
                issue();
                plain_draw = true;
                kept_numbers = numbers, kept_numbers_at = numbers_at;
                repeated.moved_viewports = false;
            }
        };
        bool lds_used = false;
        bool lds_deferred = false;
        std::optional<DynamicState> lds_draw_dynamic;
        if (pipeline->LdsEmulation() || !s.lds_readers.empty()) lds_draw_dynamic = s.dynamic;
        if (lds_safe_draw) {
            const u32 cp = std::max<u32>(regs.ls_hs_config.hs_input_control_points, 1u);
            const u64 vertex_bytes = pipeline->LdsVertexBytes();
            // Per-draw owned storage survives with the stream until its graphics tick retires.
            // Cap the allocation; on failure the shader sees its ordinary all-ones mask.
            if (const auto layout = TessLdsScratchLayout(regs.num_indices, instances, cp, vertex_bytes,
                                                         pipeline->LdsGroupPatches(), pipeline->LdsEmulation())) {
                auto scratch = device->CreateBuffer({.size = layout->size,
                    .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageDeviceAddress | Native::Rhi::BufferUsageTransferDst,
                    .memory = Native::Rhi::MemoryKind::DeviceLocal, .name = "hull LDS scratch"});
                if (scratch && scratch->GpuAddress() && (scratch->GpuAddress() & 3u) == 0 &&
                    u32(scratch->GpuAddress() >> 32) != ~0u) {
                    const u64 address = scratch->GpuAddress();
                    const auto* scratch_buffer = scratch.get();
                    s.keep.push_back(std::move(scratch));
                    bool deferred = false;
                    if (lds_batch_candidate) {
                        try {
                            s.lds_readers.emplace_back();
                            auto& reader = s.lds_readers.back();
                            reader.pipeline = pipeline;
                            reader.pipeline_owner = pipeline_owner;
                            reader.dynamic = s.dynamic;
                            reader.vertices = *vi;
                            if (!reader.pipeline_owner || !CaptureLdsReader(reader, b)) {
                                s.lds_readers.pop_back();
                            } else {
                            reader.address = address;
                            reader.scratch = scratch_buffer;
                            reader.tail_offset = layout->written;
                            reader.tail_size = layout->size - layout->written;
                            reader.indexed = quad_triangles || is_indexed;
                            reader.count = quad_triangles ? index_count : regs.num_indices;
                            reader.instances = instances;
                            reader.vertex_offset = u32(vertex_offset);
                            reader.first_instance = instance_offset;
                            s.lds_bytes += layout->size;
                            deferred = true;
                            }
                        } catch (const std::bad_alloc&) {
                            if (!s.lds_readers.empty() && !s.lds_readers.back().address)
                                s.lds_readers.pop_back();
                        }
                    }
                    const auto push_scratch = [&](u64 value) {
                        const std::array<u32, 2> words{u32(value), u32(value >> 32)};
                        s.cmd.pushConstants(pipeline->GetLayout(), AllGraphicsStageBits,
                            u32(offsetof(Shader::PushData, quad_sample_mask)), 8u, words.data());
                    };
                    if (!deferred && !s.lds_readers.empty()) {
                        FlushLdsReaders(0);
                        s.dynamic = *lds_draw_dynamic;
                        s.dynamic.Invalidate();
                        s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
                        RecordVertexIndex(*vi);
                        BindGraphics(s, *pipeline, pipeline_owner);
                        PushBindings(*pipeline, vk::PipelineBindPoint::eGraphics, b);
                    }
                    push_scratch(address | 1);
                    record_draw();
                    if (deferred) {
                        // The reader is emitted in order after the run's shared barrier.
                        lds_deferred = true;
                        lds_used = true;
                    } else {
                    RenderState resumed = s.render;
                    for (u32 i = 0; i < resumed.num_color_attachments; ++i)
                        resumed.color_attachments[i].is_clear = false;
                    resumed.depth_stencil_attachment.depth_clear = false;
                    resumed.depth_stencil_attachment.stencil_clear = false;
                    const RenderState current = s.render;
                    EndRendering();
                    if (layout->written < layout->size)
                        s.list->FillBuffer(scratch_buffer, layout->written, layout->size - layout->written, 0);
                    GlobalBarrier();
                    BeginRendering(resumed);
                    s.render = current;
                    push_scratch(address);
                    lds_used = true;
                    }
                }
            }
        }
        if (!lds_deferred) {
            if (!s.lds_readers.empty()) {
                FlushLdsReaders(0);
                s.dynamic = *lds_draw_dynamic;
                s.dynamic.Invalidate();
                s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
                full_vertices();
                RecordVertexIndex(*vi);
                BindGraphics(s, *pipeline, pipeline_owner);
                PushBindings(*pipeline, vk::PipelineBindPoint::eGraphics, b);
            }
            record_wide_draw(); // WIDE-008/031/060
        }
#ifdef RYGT_VR_DEV
        if (targets.level_view) { // PERF-GT7-869: the same draw into the target of its own, to compare
            RenderState own = targets.state;
            own.color_attachments[0].image_view = targets.level_view;
            BeginRendering(own);
            issue();
            CheckLevel(targets, fs ? fs->pgm_hash : 0);
        }
#endif
        if (lds_used) {
            s.cmd.pushConstants(pipeline->GetLayout(), AllGraphicsStageBits,
                u32(offsetof(Shader::PushData, quad_sample_mask)), 8u, b.push.quad_sample_mask.data());
        }
        if (hud_white_state && HudStreamOn() && !Ctx().stream.wrapped_list && !second_inline) {
            // GT7-UW: the same draw over white, in the HUD list (its state recorded there too).
            DrainBinder(); // FEAT-SGT-022: its jobs point at the streams
            std::swap(Ctx().stream, Ctx().hud_stream);
            BeginHudStream();
            BeginRendering(*hud_white_state);
            bind_state();
            issue();
            DrainBinder(); // FEAT-SGT-022: its jobs point at the streams
            std::swap(Ctx().stream, Ctx().hud_stream);
        } else if (hud_white_state) {
            // GT7-UW: the same draw again over white (the pipeline, bindings and dynamic state
            // stay bound across the change of attachment).
            BeginRendering(*hud_white_state);
            if (jitter_shift) {
                jitter_shift = false; // DLSS-GT7-001: the game's own copy, unshifted
                bind_state();
            }
            issue();
        }
        // FIX-GT7-861: a skipped first draw must leave the next clear armed.
        if (hud_white_state && hud_layer && hud_layer->dialog_frame == frame) {
            hud_layer->dialog_clear_pending = false;
        }
        if (record_map) {
            for (size_t i = 0; i < map_coefficient_states.size(); ++i) {
                map_record = i == 0 ? Shader::Gt7Map::Foreground : Shader::Gt7Map::Coverage;
                BeginRendering(*map_coefficient_states[i]);
                bind_state();
                auto viewports = s.dynamic.viewports;
                auto scissors = s.dynamic.scissors;
                for (auto& vp : viewports) {
                    vp.x -= map_rect.offset.x;
                    vp.y -= map_rect.offset.y;
                }
                for (auto& scissor : scissors) {
                    const auto clip = [](s32 offset, u32 size, s32 origin, u32 limit) {
                        const s32 start = std::clamp(offset - origin, 0, s32(limit));
                        const s32 end = std::clamp(offset + s32(size) - origin, start, s32(limit));
                        return std::pair{start, u32(end - start)};
                    };
                    const auto [x, w] = clip(scissor.offset.x, scissor.extent.width,
                                             map_rect.offset.x, map_rect.extent.width);
                    const auto [y, h] = clip(scissor.offset.y, scissor.extent.height,
                                             map_rect.offset.y, map_rect.extent.height);
                    scissor = vk::Rect2D{.offset = {x, y}, .extent = {w, h}};
                }
                s.dynamic.SetViewports(viewports);
                s.dynamic.SetScissors(scissors);
                s.dynamic.Commit(r.instance, CmdBuf{s.cmd});
                record_draw();
            }
            const u32 map = hud_layer->map_count++;
            hud_layer->map_rects[map] = map_rect;
            hud_layer->map_frame = frame;
        }
        map_record = 0u;
        // (Merge, shadGT: GT7's records below stay in the serial branch, where the draw's
        // lambdas are; a worker's captured draw has no HUD or temporal record.)
        if (raw_scene_state) {
            // DLSS-GT7-001: the tone mapping is drawn for DLSS; now for the game, with its own
            // result back.
            EndRendering();
            TemporalSwapOut();
            temporal.raw_frame = frame;
            temporal.raw_address = targets.colors[0]->info.guest_address;
            ++temporal.mirrored;
            BeginRendering(targets.state);
            bind_state();
            record_draw();
        } else if (hud_mirrored && !hud_batched) {
            // DLSS-GT7-001: the HUD draw into the display itself, as the game expects to read it.
            hud_unscaled = true;
            BeginRendering(targets.state);
            bind_state();
            record_draw();
            hud_unscaled = false;
        }
        if (hud_batched) {
            // DLSS-GT7-001: the same draw over black and over white, in the HUD lists.
            hud_black_state = batched_black; // bind_state sizes it for the HUD pictures
            for (const bool white : {false, true}) {
                Stream& side = white ? Ctx().hud_stream : Ctx().hud_black_stream;
                DrainBinder(); // FEAT-SGT-022
                std::swap(Ctx().stream, side);
                BeginHudStream();
                BeginRendering(white ? *batched_white : *batched_black);
                bind_state();
                record_draw();
                DrainBinder(); // FEAT-SGT-022
                std::swap(Ctx().stream, side);
            }
            temporal.hud_batch_open = true;
            ++temporal.batched_draws;
        }
        if (gpu_marker) GpuMarkers::End(s.cmd, gpu_marker); // DIAG-SGT-473
        SceneTrace::GpuEnd(s.cmd);
        }
    }
    retired_pipeline_owners.Hold(pipeline_owner);
    {
        PhaseClock part{stats.record_ns[7]};
        NoteWrites(&targets, b, only_reads_depth);
    }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    for (size_t cb = 0; cb < targets.colors.size(); ++cb) {
        const auto* color = targets.colors[cb];
        if (!SeqTraced(color)) {
            continue;
        }
        // DIAG-208 (diagnosis): the draw, the subresources it was noted as drawing.
        const auto& range = targets.color_ranges[cb];
        LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} draw into {:#x} {}x{}: mip {} layers {}+{}{} -> v{}",
                    frame, color->info.guest_address, color->info.size.width,
                    color->info.size.height, range.mip, range.layer, range.layers,
                    targets.state.color_attachments[cb].is_clear ? " CLEAR" : "",
                    color->write_version.load());
    }
    ProbeDraw(targets, regs); // DIAG-170 (diagnosis)
    StripDraw(targets);       // DIAG-173 (diagnosis)
#endif
    if (GpuSegment* seg = GpuSeg()) { // DIAG-GT7-001
        ++seg->draws;
        const u64 prims = u64(regs.num_indices) * std::max<u32>(regs.num_instances.NumInstances(), 1);
        if (prims > seg->max_prims) {
            const Shader::Info* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            seg->max_prims = prims;
            seg->max_prims_ps = ps ? ps->pgm_hash : 0;
            seg->width = s.render.width, seg->height = s.render.height, seg->layers = s.render.num_layers;
        }
    }
    RecordPartitionClock tail_partition{parallel?&parallel->record_partition[partition_mode][1]:nullptr};
    if (only_reads_depth && s.rendering && s.cmd.Ring() && s.lds_readers.empty() && feedback_merges()) {
        s.fb_restore = feedback_barriers(depth_read_layout, vk::ImageLayout::eGeneral);
        s.fb_open = true; // PERF-GT7-426
    } else if (!feedback.empty()) {
        EndRendering();
        // PERF-SGT-447: the full barrier the next draw took for this one's writes
        // (buffers_written), now in the layout change's command when they merge.
        const bool merged = feedback_merges();
        // PERF-SGT-448: the change back to GENERAL waits for the ring's next command; the next
        // feedback draw on the same pictures takes them as they are (~22 a frame in GT7 races,
        // 80% of feedback draws, each a layout change back and in again). Its writes are
        // ordered before what follows by the full barrier buffers_written asks for, as before
        // PERF-SGT-447. Not with sample positions (their own command) or write-backs due
        // (feedback_merges), nor without a ring (nothing to hook). SHADGT_NATIVE_HOLD_FEEDBACK=0
        // changes them back at once.
        static const bool hold_feedback = [] {
            const char* env = std::getenv("SHADGT_NATIVE_HOLD_FEEDBACK");
            return !(env && env[0] == '0');
        }();
        CommandRing* const hold_ring = s.cmd.Ring();
        if (merged && hold_feedback && hold_ring) {
            s.fb_restore = feedback_barriers(vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                                             vk::ImageLayout::eGeneral);
            s.fb_held = true;
            hold_ring->SetPreRecord(&FlushFeedbackHold, &s);
            s.buffers_written = true;
        } else {
            feedback_layout(vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                            vk::ImageLayout::eGeneral, merged);
            if (!merged) s.buffers_written = true;
        }
    }

    // DIAG-208 (SHADGT_PIXEL_TRACE=1): while a frame is dumped, the scene target's traced pixels
    // are copied after each draw into it, to name the draw that first writes a wrong colour.
#if !defined(NDEBUG)
    static const bool pixel_trace = [] {
        const char* env = std::getenv("SHADGT_PIXEL_TRACE");
        return env && env[0] == '1';
    }();
    if (r.FrameDumpCollecting() && !g_pixel_trace.armed) {
        g_pixel_trace.armed = true;
        g_pixel_trace.rect = false;
        static const auto trace_file =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir).parent_path() / "pixel-trace.txt";
        if (std::ifstream in{trace_file}) {
            std::string target_text;
            s32 x{}, y{};
            u32 w{}, h{};
            if (in >> target_text >> x >> y >> w >> h && w && h && x >= 0 && y >= 0) {
                g_pixel_trace.target = std::strtoull(target_text.c_str(), nullptr, 16);
                g_pixel_trace.x = x;
                g_pixel_trace.y = y;
                g_pixel_trace.w = w;
                g_pixel_trace.h = h;
                g_pixel_trace.capacity = std::min<u64>(PixelTraceDraws, (256ull << 20) / (u64(w) * h * 4));
                g_pixel_trace.rect = g_pixel_trace.capacity != 0;
                LOG_WARNING(Render_Vulkan, "DIAG-GTS-429: pixel trace of {:#x} at {},{} {}x{} ({} draws)",
                            g_pixel_trace.target, x, y, w, h, g_pixel_trace.capacity);
            }
        }
    }
    // DIAG-GTS-445: the traced target may also be the depth buffer (its depth aspect, 32-bit).
    const bool trace_depth = g_pixel_trace.rect && targets.depth &&
                             targets.depth->info.guest_address == g_pixel_trace.target &&
                             !(targets.colors[0] &&
                               targets.colors[0]->info.guest_address == g_pixel_trace.target);
    const Native::ImageEntry* const traced =
        trace_depth ? targets.depth : targets.colors[0];
    if (g_pixel_trace.rect && r.FrameDumpCollecting() && traced &&
        traced->info.guest_address == g_pixel_trace.target &&
        g_pixel_trace.hashes.size() < g_pixel_trace.capacity &&
        u64(g_pixel_trace.x) + g_pixel_trace.w <= traced->info.size.width &&
        u64(g_pixel_trace.y) + g_pixel_trace.h <= traced->info.size.height) {
        const u64 stride = u64(g_pixel_trace.w) * g_pixel_trace.h * 4;
        const u64 size = stride * g_pixel_trace.capacity;
        if (!g_pixel_trace.buffer || g_pixel_trace.buffer_size != size) {
            g_pixel_trace.buffer = device->CreateBuffer(
                {.size = size,
                 .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst,
                 .memory = Native::Rhi::MemoryKind::Readback,
                 .name = "pixel trace rect"});
            g_pixel_trace.buffer_size = g_pixel_trace.buffer ? size : 0;
        }
        if (g_pixel_trace.buffer && g_pixel_trace.buffer->Mapped()) {
            EndRendering();
            GlobalBarrier();
            const vk::BufferImageCopy copy{
                .bufferOffset = g_pixel_trace.hashes.size() * stride,
                .imageSubresource{.aspectMask = trace_depth ? vk::ImageAspectFlagBits::eDepth
                                                            : vk::ImageAspectFlagBits::eColor,
                                  .mipLevel = 0,
                                  .baseArrayLayer = 0,
                                  .layerCount = 1},
                .imageOffset = {g_pixel_trace.x, g_pixel_trace.y, 0},
                .imageExtent = {g_pixel_trace.w, g_pixel_trace.h, 1}};
            Ctx().stream.cmd.copyImageToBuffer(
                vk::Image{Handle<VkImage_T>(traced->image->NativeHandle())},
                vk::ImageLayout::eGeneral,
                vk::Buffer{Handle<VkBuffer_T>(g_pixel_trace.buffer->NativeHandle())}, copy);
            GlobalBarrier();
            const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            g_pixel_trace.hashes.emplace_back(vs ? vs->pgm_hash : 0, ps ? ps->pgm_hash : 0);
        }
    } else if (!g_pixel_trace.rect && pixel_trace && r.FrameDumpCollecting() && targets.colors[0] &&
        targets.colors[0]->info.guest_address == TracedTarget &&
        g_pixel_trace.hashes.size() < PixelTraceDraws) {
        if (!g_pixel_trace.buffer) {
            g_pixel_trace.buffer = device->CreateBuffer(
                {.size = PixelTraceDraws * TracedPixels.size() * 4,
                 .usage = Native::Rhi::BufferUsageStorage | Native::Rhi::BufferUsageTransferDst,
                 .memory = Native::Rhi::MemoryKind::Readback,
                 .name = "pixel trace"});
        }
        if (g_pixel_trace.buffer && g_pixel_trace.buffer->Mapped()) {
            EndRendering();
            GlobalBarrier();
            const u64 base = g_pixel_trace.hashes.size() * TracedPixels.size() * 4;
            std::array<vk::BufferImageCopy, TracedPixels.size()> copies;
            for (size_t i = 0; i < copies.size(); ++i) {
                copies[i] = vk::BufferImageCopy{
                    .bufferOffset = base + i * 4,
                    .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                      .mipLevel = 0,
                                      .baseArrayLayer = 0,
                                      .layerCount = 1},
                    .imageOffset = {TracedPixels[i].first, TracedPixels[i].second, 0},
                    .imageExtent = {1, 1, 1}};
            }
            Ctx().stream.cmd.copyImageToBuffer(
                vk::Image{Handle<VkImage_T>(targets.colors[0]->image->NativeHandle())},
                vk::ImageLayout::eGeneral,
                vk::Buffer{Handle<VkBuffer_T>(g_pixel_trace.buffer->NativeHandle())}, copies);
            GlobalBarrier();
            const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            g_pixel_trace.hashes.emplace_back(vs ? vs->pgm_hash : 0, ps ? ps->pgm_hash : 0);
        }
    }

#endif
    if (native_fsr_composition) {
        use_game_taa = !FinishNativeFsr(targets);
    } else if (use_game_taa) {
        const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        LOG_INFO(Render_Vulkan, "Temporal fallback: composed game TAA with shader {:#x} into {}x{}",
                 fs->pgm_hash, targets.state.width, targets.state.height);
    } else {
        CaptureNativeFsr(*pipeline, targets, b);
    }

    if (scale_composition) {
        EndRendering();
        GlobalBarrier();
        const vk::Image scratch{Handle<VkImage_T>(composition_scratch->NativeHandle())};
        const vk::Image output{Handle<VkImage_T>(targets.colors[0]->image->NativeHandle())};
        if (!composition_scratch_initialized) {
            const vk::ImageMemoryBarrier2 transition{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = scratch,
                .subresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            s.cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                    .pImageMemoryBarriers = &transition});
            composition_scratch_initialized = true;
        }
        {
            const vk::ImageCopy copy{
                .srcSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstSubresource{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .extent{960, 540, 1}};
            s.cmd.copyImage(output, vk::ImageLayout::eGeneral, scratch,
                            vk::ImageLayout::eGeneral, copy);
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeTransfer);
            vk::ImageBlit blit{};
            blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
            blit.dstSubresource = blit.srcSubresource;
            blit.srcOffsets[1] = vk::Offset3D{960, 540, 1};
            blit.dstOffsets[1] = vk::Offset3D{1920, 1080, 1};
            s.cmd.blitImage(scratch, vk::ImageLayout::eGeneral, output,
                            vk::ImageLayout::eGeneral, blit, vk::Filter::eLinear);
        }
        s.list->Barrier(Native::Rhi::ScopeAll, Native::Rhi::ScopeAll);
        s.written.Add(targets.colors[0], s.hud);
        static std::atomic<u32> scale_logged{};
        if (Sample(scale_logged)) {
            LOG_WARNING(Render_Vulkan, "COMPOSITION-SCALE: 960x540 shading, 1920x1080 output; HUD unchanged");
        }
    }

    NATIVE_DIAGNOSTIC(++stats.draws);
    if (indirect) {
        indirect_skip.skipped = nullptr; // NAT-161
        ++stats.indirect_draws;
    }
    ++s.commands;
#ifdef RYGT_VR_DEV
    if (RytyVr::DrawLog::On(frame)) { // DIAG-GT7-383
        const auto& stages = pipeline->GetStages();
        const Shader::Info* const fs = stages[u32(Shader::SwStage::Fragment)];
        const Shader::Info* const vs = stages[u32(Shader::SwStage::Vertex)];
        const auto* const at = targets.colors[0] ? targets.colors[0] : targets.depth;
        std::string words;
        for (const Shader::Info* const stage : {vs, fs}) {
            words += " |";
            if (stage) for (const u32 word : stage->user_data) words += fmt::format(" {:x}", word);
        }
        const auto& mix = regs.blend_control[0];
        words += fmt::format(" | mix {} {} {} {} depth {}{}", u32(mix.enable), u32(mix.color_src_factor), u32(mix.color_func), u32(mix.color_dst_factor),
            u32(regs.depth_control.depth_enable), u32(regs.depth_control.depth_write_enable));
        RytyVr::DrawLog::Add(fmt::format("{} {} {:x} {:x} {} {} {} {:x} {} {}x{} {} {} {:.1f} {:.1f} {}{}", frame,
            std::chrono::steady_clock::now().time_since_epoch().count(), vs ? vs->pgm_hash : 0, fs ? fs->pgm_hash : 0,
            fmt::ptr(pipeline), regs.num_indices, regs.num_instances.NumInstances(),
            is_indexed ? u64(regs.index_base_address.Address<VAddr>()) : 0, index_offset, at ? at->info.size.width : 0,
            at ? at->info.size.height : 0, fmt::ptr(targets.colors[0]), fmt::ptr(targets.depth), regs.viewports[0].xoffset,
            regs.viewports[0].xscale, indirect ? 1 : 0, words));
    }
    // GFX-GT7-361 (test builds): where the game's own temporal anti-aliasing pass draws.
    if (const Shader::Info* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        fs && (fs->pgm_hash == 0xcfa125dd || fs->pgm_hash == 0xaa3822a3)) {
        static std::atomic<u32> seen{};
        if (const u32 n = seen.fetch_add(1); n < 12 || (n > 4000 && n < 4012)) {
            const auto* c = targets.colors[0];
            const auto* r = targets.colors[1];
            extern std::atomic<const void*> g_vr_taa_result;
            if (c && c->info.size.width == 2048) g_vr_taa_result = r;
            for (const auto* in : b.sampled) {
                std::fprintf(stderr, "[vr]   TAA reads %p %ux%u layers %u\n", (const void*)in, in ? in->info.size.width : 0,
                             in ? in->info.size.height : 0, in ? u32(in->info.resources.layers) : 0);
            }
            std::array<float, 29> k{};
            for (const auto& desc : fs->buffers) {
                if (desc.IsSpecial()) continue;
                const auto vsharp = desc.GetSharp(*fs);
                if (vsharp.base_address && vsharp.GetSize() >= sizeof(k)) {
                    Core::RytyMemory::GuardedCopy(k.data(), reinterpret_cast<const void*>(vsharp.base_address), sizeof(k));
                }
                break;
            }
            std::string all;
            for (u32 i = 0; i < k.size(); ++i) all += fmt::format(" {}:{:g}", i, k[i]);
            std::fprintf(stderr, "[vr] game AA constants%s\n", all.c_str());
            std::fprintf(stderr, "[vr] game AA %#x #%u frame %llu target %ux%u (%p) result %ux%u (%p) layers %u/%u, viewport-layer %u, c14 %g c15 %g c20 %g c21 %g c22 %g c23 %g c24 %g c25 %g c12 %g c13 %g c16 %g c17 %g\n",
                         u32(fs->pgm_hash), n, (unsigned long long)frame, c ? c->info.size.width : 0,
                         c ? c->info.size.height : 0, (const void*)c, r ? r->info.size.width : 0,
                         r ? r->info.size.height : 0, (const void*)r, c ? u32(c->info.resources.layers) : 0, r ? u32(r->info.resources.layers) : 0, u32(targets.color_ranges[0].layer), k[14], k[15], k[20], k[21], k[22], k[23], k[24], k[25], k[12], k[13], k[16], k[17]);
        }
    }
#endif
    SoftenMirrorLevel(targets, b, *pipeline); // FEAT-SGT-511
    if (Gt7TemporalActive()) {
        NoteTemporalDraw(*pipeline, targets, b); // DLSS-GT7-001
    }
    // FEAT-SGT-095: whether the next draw can repeat this one: nothing of the above but the ordinary was
    // done for it, and it went on in, or began, a pass whose writes are noted.
    if (Native::RepeatDrawsOn()) {
        const auto* const versions = r.liverpool->DrawRegVersions();
        const auto* const last_fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const u64 last_hash = last_fs ? last_fs->pgm_hash : 0;
        const auto& last_depth = targets.state.depth_stencil_attachment;
        bool clears = last_depth.depth_clear || last_depth.stencil_clear;
        for (u32 cb = 0; cb < targets.state.num_color_attachments; ++cb) {
            clears |= bool(targets.state.color_attachments[cb].is_clear);
        }
        // (Programs with a rule of their own above: photo mode's box, the TAA's atlas, the composition.)
        const bool own_rule = last_hash == 0xcc4e73c3 || last_hash == 0x184b619c || last_hash == 0xdf75f23b;
        static const bool every_barrier = [] { // (FIX-183: a full barrier before every draw)
            const char* env = std::getenv("SHADGT_NATIVE_DRAW_BARRIER");
            return env && env[0] == '1';
        }();
        const bool plain =
            versions && versions->Known() && s.list && s.rendering && s.kept_pass.registers != 0 &&
            s.kept_pass.pass == s.pass_serial && s.kept_pass.list == s.serial && !clears && !indirect &&
            !world_hud && !quad_list && !use_game_taa && !prepared && !retained_tag && !retained_draw &&
            !hud_black_state && !hud_white_state && !hud_batched && !hud_layer && !raw_scene_state &&
            !kept_result_state && !jitter_shift && feedback.empty() && !depth_snapshot &&
            !scale_composition && !native_fsr_composition && !scale_guest_display && !widen_flat &&
            !widen_3d && !hud_spread && !own_rule && !every_barrier && !b.failed && b.stored.empty() && b.gpu_writes.empty() &&
            !b.writes_buffers && !b.region_writeback && !parallel && s.lds_readers.empty() && !s.fb_held &&
            pipeline->LdsEmulation() == 0 && !pipeline->UsesSampleTable() &&
            !pipeline->UsesSample0Offsets() && pipeline->RasterSamples() != 2 &&
            UiHires::Get().scale == 0.0f && !Gt7TemporalRequested() && !Gt7WideNow() && !RytyWideViews() &&
            !(targets.colors[0] && IsDisplayAddress(targets.colors[0]->info.guest_address));
        if (plain) {
            Ctx().last_draw = {.plain = true,
                               .is_indexed = is_indexed,
                               .pipeline = pipeline,
                               .registers = versions->at,
                               .commands = s.list,
                               .list = s.serial,
                               .pass = s.pass_serial};
        }
        if (check_repeat) {
            Native::MemoCount(Native::MemoRepeatChecked);
            if (!plain || !repeat_state || s.serial != repeat_list || s.pass_serial != repeat_pass) {
                Native::MemoCount(Native::MemoRepeatDiffered);
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1) < 20) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-095: a repeated draw is not the last one's: plain {}, state {}, "
                                "list {}, pass {}, ps {:#x}",
                                plain, repeat_state, s.serial == repeat_list, s.pass_serial == repeat_pass,
                                last_hash);
                }
            }
        }
    }
    tail_partition.Finish();
    if (g_repeat_check.waiting) CheckRepeat(b, arguments ? &*arguments : nullptr);
    // PERF-GT7-384: what the next draw needs to be recorded from this one.
    if (plain_draw && r.Rec().job != ~u64{0} && !quad_list && !quad_triangles && !from_prepared &&
        !prepared && feedback.empty() && !depth_snapshot && !scale_composition && !native_fsr_composition &&
        !use_game_taa && !hud_layer && !hud_black_state && !hud_white_state && !hud_batched && !lds_safe_draw &&
        !pipeline->LdsEmulation() && (!regs.stage_enable.hs_en || Rasterizer::RepeatsHulls()) && b.stored.empty() && !b.writes_buffers &&
        b.gpu_writes.empty() && !b.region_writeback && !b.failed && !in_async && !world_hud &&
        !r.FrameDumpActive() && !Gt7TemporalActive() && s.rendering && s.list && binder && s.lds_readers.empty()) {
        repeated.bindings = &b;
        repeated.list = s.list;
        repeated.stream_serial = s.serial;
        repeated.recording_serial = s.resource_recording_serial;
        repeated.job = r.Rec().job;
        repeated.frame = frame;
        repeated.generation = ReuseGeneration();
        repeated.index_offset = index_offset;
        repeated.num_indices = regs.num_indices;
        repeated.index_base = regs.index_base_address.Address<VAddr>();
        repeated.is_indexed = is_indexed;
        repeated.is_indirect = indirect != nullptr; // PERF-GT7-761
        repeated.indirect = indirect ? *indirect : IndirectDraw{};
        std::ranges::copy(targets.colors, repeated.targets.begin());
        repeated.targets[8] = targets.depth;
        repeated.pipeline = pipeline;
        repeated.numbers = pipeline->JoinsEyes() && OcclusionIdle() ? kept_numbers : nullptr;
        repeated.numbers_at = kept_numbers_at;
        if (repeated.numbers) s.cmd.Ring()->ExpectMore();
    }
    {RecordPartitionClock chunk_partition{parallel?&parallel->record_partition[partition_mode][2]:nullptr};ChunkFlushCheck();}
    {RecordPartitionClock report_partition{parallel?&parallel->record_partition[partition_mode][3]:nullptr};Report();}
}

std::optional<NativeRenderer::IndirectBuffers> NativeRenderer::ResolveIndirect(
    const IndirectDraw& indirect, bool is_indexed) {
    // What Vulkan can't draw as the GPU would is skipped, rather than drawn wrong.
    const u32 command_size =
        is_indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
    if (indirect.max_count == 0) {
        return std::nullopt; // no draws (none on the GPU either)
    }
    if (!r.instance.IsDrawIndirectFirstInstanceSupported()) {
        // The shaders read the first instance from the arguments (BaseInstance), which Vulkan
        // leaves undefined there without the feature unless it is 0.
        static const bool logged = [] {
            LOG_WARNING(Render_Vulkan, "NAT-161: indirect draws skipped: the device can't start "
                                       "them at an instance other than 0 "
                                       "(drawIndirectFirstInstance)");
            return true;
        }();
        return std::nullopt;
    }
    if (indirect.count_address != 0 && (!r.instance.IsDrawIndirectCountSupported() ||
                                        indirect.max_count > r.instance.MaxDrawIndirectCount())) {
        static const bool logged = [&] {
            LOG_WARNING(
                Render_Vulkan,
                "NAT-161: indirect draw of up to {} draws counted at {:#x} skipped: the "
                "device can't take that many draws from a count in memory "
                "(drawIndirectCount, at most {})",
                indirect.max_count, indirect.count_address,
                r.instance.IsDrawIndirectCountSupported() ? r.instance.MaxDrawIndirectCount() : 0u);
            return true;
        }();
        return std::nullopt;
    }
    // Several draws step through the arguments by the stride, which Vulkan wants 4-byte aligned
    // and no shorter than one draw's arguments (one draw's stride is ignored).
    if ((indirect.max_count > 1 || indirect.count_address != 0) &&
        (indirect.stride % 4 != 0 || indirect.stride < command_size)) {
        static const bool logged = [&] {
            LOG_WARNING(Render_Vulkan,
                        "NAT-161: indirect draw of up to {} draws with arguments {} bytes apart "
                        "skipped (Vulkan needs a multiple of 4, at least {})",
                        indirect.max_count, indirect.stride, command_size);
            return true;
        }();
        return std::nullopt;
    }
    // With a count in memory, max_count is only an upper bound (the GPU reads min(count,
    // max_count) draws), so the arguments looked up end where the mapping does, and at most
    // MaxCountArgs in: a huge bound would otherwise make GuestBuffer merge and drop regions for
    // a range that cannot exist.
    constexpr u64 MaxCountArgs = 16_MB;
    u32 max_count = indirect.max_count;
    u64 size = u64(indirect.stride) * (max_count - 1) + command_size;
    if (indirect.count_address != 0) {
        const u64 reach = std::min(r.memory->ClampRangeSize(indirect.address, size), MaxCountArgs);
        if (reach < command_size) {
            static const bool logged = [&] {
                LOG_WARNING(Render_Vulkan,
                            "NAT-161: indirect draw skipped: its arguments at {:#x} are not mapped",
                            indirect.address);
                return true;
            }();
            return std::nullopt;
        }
        if (reach < size) {
            max_count = static_cast<u32>((reach - command_size) / indirect.stride + 1);
            size = u64(indirect.stride) * (max_count - 1) + command_size;
        }
    }
    // The arguments where the GPU has them: in their region when shaders wrote them (NAT-114;
    // GT7's come from compute shader 850c97f9), else guest memory read in place.
    const auto args = GuestBuffer(indirect.address, size, false);
    if (!args || args->second % 4 != 0) {
        static const bool logged = [&] {
            LOG_WARNING(Render_Vulkan,
                        "NAT-161: indirect draw skipped: its arguments at {:#x}+{:#x} are {}",
                        indirect.address, size,
                        args ? "not 4-byte aligned" : "not readable by the GPU");
            return true;
        }();
        return std::nullopt;
    }
    IndirectBuffers buffers{.args = args->first, .args_offset = args->second, .max_count = max_count};
    if (indirect.count_address != 0) {
        const auto count = GuestBuffer(indirect.count_address, sizeof(u32), false);
        if (!count || count->second % 4 != 0) {
            static const bool logged = [&] {
                LOG_WARNING(Render_Vulkan,
                            "NAT-161: indirect draw skipped: its draw count at {:#x} is {}",
                            indirect.count_address,
                            count ? "not 4-byte aligned" : "not readable by the GPU");
                return true;
            }();
            return std::nullopt;
        }
        buffers.count = count->first;
        buffers.count_offset = count->second;
    }
    return buffers;
}

void NativeRenderer::RecordIndirect(const IndirectDraw& indirect, const IndirectBuffers& buffers,
                                    bool is_indexed) {
    // The guest's argument structures are Vulkan's (pm4_cmds.h): index or vertex count,
    // instance count, first index or vertex, (base vertex,) first instance.
    const CmdBuf cmdbuf{Ctx().stream.cmd};
#ifdef RYGT_VR_DEV
    if (CeilingOn() && is_indexed && !buffers.count && buffers.max_count == 1 && indirect.stride == 20) {
        Ceiling& c = g_ceiling;
        c.kept = cmdbuf.drawIndexedIndirectKept({buffers.args, buffers.args_offset, 1, 20}, c.at);
        c.address = indirect.address, c.job = r.Rec().job;
        if (c.kept) Ctx().stream.cmd.Ring()->ExpectMore();
        if (frame >= c.since + 600) {
            const double frames = double(frame - c.since);
            std::fprintf(stderr, "[ceiling] a frame: %.1f joined, %.1f too late, %.1f elsewhere\n", c.joined / frames, c.late / frames, c.elsewhere / frames);
            c.joined = c.late = c.elsewhere = 0, c.since = frame;
        }
        return;
    }
#endif
    if (buffers.count) {
        if (is_indexed) {
            cmdbuf.drawIndexedIndirectCount(buffers.args, buffers.args_offset, buffers.count,
                                            buffers.count_offset, buffers.max_count,
                                            indirect.stride);
        } else {
            cmdbuf.drawIndirectCount(buffers.args, buffers.args_offset, buffers.count,
                                     buffers.count_offset, buffers.max_count, indirect.stride);
        }
        return;
    }
    // A command makes at most maxDrawIndirectCount draws (1 without multiDrawIndirect).
    const u32 per_command = std::max(r.instance.MaxDrawIndirectCount(), 1u);
    for (u32 first = 0; first < buffers.max_count;) {
        const u32 count = std::min(per_command, buffers.max_count - first);
        const u64 offset = buffers.args_offset + u64(first) * indirect.stride;
        if (is_indexed) {
            cmdbuf.drawIndexedIndirect(buffers.args, offset, count, indirect.stride);
        } else {
            cmdbuf.drawIndirect(buffers.args, offset, count, indirect.stride);
        }
        first += count;
    }
}

} // namespace Vulkan
