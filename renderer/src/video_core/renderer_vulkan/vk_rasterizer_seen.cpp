// FEAT-SGT-080: the seen-draw selection (SHADGT_SEEN_SELECT=1 or 0; unset: on where bindless is on).
//
// A draw GT7 issued last frame with the same identity tag (FEAT-SGT-079, SHADGT_DRAW_TAG_SEND), the
// same pipeline registers and the same resource descriptors but for their addresses takes the
// pipeline it was given then, without the pipeline cache's lookup (the lookup lock, the stage
// keys, the permutation search and the pipeline map). Only this draw's user data and flattened
// user data are made again: the recorder binds from them.
//
// A record holds the pipeline's keepalive, so the pipeline outlives it, and the stage infos it
// reads are pinned in the cache (SeenPinHeld: retention keeps them in use). Records nobody hit for
// ten seconds are dropped, so retention can retire their pipelines. The cache's selection epoch
// (programs translated again, modules reloaded, programs dropped) and guest unmaps drop them all.
//
// PERF-SGT-484, 485 (SHADGT_SEEN_PLAN=0: off): the check itself reads little more than what changed. A stage's words are
// copied by its plan (seen_plan.h), not by the generated walker, and the plan's key says whether the
// descriptors are of the same kinds as when the record last held; a key that is another says nothing, the
// check goes on in full as before. The registers' number is made again only of the blocks written since the
// last draw (state_blocks.h). SHADGT_SEEN_PLAN_VERIFY=1: every hit by the plans is checked in full too
// (with SHADGT_SEEN_STATS=1 or a comparison in turns one of 256, otherwise none).
//
// SHADGT_SEEN_VERIFY=1: every hit also runs the full selection and counts differences (it draws
// with the full one). SHADGT_SEEN_STATS=1: a line every 5 s. SHADGT_SEEN_AB=<s>: phases of <s>
// seconds in cycles of off, on, off, on, verify for the whole run, with a line at each phase's end.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"
#include "common/bindless_switch.h"
#include "common/buffer_parts.h"
#include "common/lean_switch.h"
#include "video_core/amdgpu/draw_identity.h"
#include "video_core/amdgpu/read_ahead_states.h"
#include "video_core/amdgpu/state_blocks.h"
#include "video_core/renderer_vulkan/seen_plan.h"
#include "video_core/renderer_vulkan/stage_contents.h"
#include "video_core/title_defaults.h"
#include "ryty_gpu/ryty_hdr_ui.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/ir/passes/srt.h"
#include <optional>
#include <unordered_map>
#include <intrin.h>
#include <boost/container/static_vector.hpp>

namespace Vulkan {

bool SeenPlainDraw(const AmdGpu::Regs& regs); // vk_rasterizer_ahead.cpp

namespace {

constexpr u32 SeenWays = 4;
constexpr u32 SeenBuckets = 8192;
constexpr u32 SeenStagesMax = 4;

/// One cache line per bucket: what the lookup compares first.
struct alignas(64) SeenBucket {
    std::array<u64, SeenWays> tag{};
    std::array<u64, SeenWays> state{};
    /// PERF-SGT-485: the registers' number by blocks, while the turns of SHADGT_SEEN_PLAN=2 ask for both.
    /// With one of the two in use it is in `state`, and this line is not touched.
    std::array<u64, SeenWays> block_state{};
};

/// The parts of a draw's inputs besides its registers, kept apart so a miss says which differed.
enum SeenPart : u32 { PartIdentity, PartBuffers, PartImages, PartSamplers, PartFetch, PartVertex, Parts };
using SeenParts = std::array<u64, Parts>;

struct alignas(64) SeenRecord {
    u64 epoch{};
    u64 last_use{}; ///< TSC
    const GraphicsPipeline* pipeline{};
    std::shared_ptr<const void> keepalive;
    u64 plan_key{};     ///< PERF-SGT-484: the key of the stages' plans when the record last held
    u32 plan_patches{}; ///< Shader::SrtWalkerPatches() when the plans were made
    bool planned{};     ///< every stage has a plan
    u8 plan_strikes{};  ///< how often in a row the full check held and the plans' key was another
    u8 tess_stages{};   ///< a bit for each stage whose tessellation constants count
    u8 num_stages{};
    std::array<u8, SeenStagesMax> hw{};
    std::array<u8, SeenStagesMax> sw{};
    /// The draw's own program addresses. A record's infos can be another copy of the same program
    /// (the lookup matches by code), whose pgm_base is not this draw's address.
    std::array<VAddr, SeenStagesMax> pgm{};
    std::array<const StagePlan*, SeenStagesMax> plans{};
    std::array<VAddr, SeenStagesMax> pgm_base{}; ///< the info's when it was selected
    std::array<const Shader::Info*, SeenStagesMax> infos{};
    std::array<u64, SeenStagesMax> identities{}; ///< the infos' own when the plans were made
    /// PERF-SGT-490: of the pipeline's own infos, which the recorder binds through (a draw may match another info of the
    /// same translation): their identities and which of their pictures move.
    std::array<u64, SeenStagesMax> own_identities{};
    std::array<const std::atomic<u64>*, SeenStagesMax> own_moving{}; ///< (null: it binds none)
    u64 inputs{};
    SeenParts parts{}; ///< read only when the inputs differ
    std::array<std::shared_ptr<const std::atomic<u64>>, SeenStagesMax> own_moving_keep{};
};
static_assert(offsetof(SeenRecord, pgm) == 64);

enum SeenReason : u32 {
    SeenUntagged,
    SeenExcluded,    ///< quad list, hull stage, special draw
    SeenNewTag,      ///< no record with this tag (never seen, or its records were replaced)
    SeenState,       ///< records with this tag, none with these pipeline registers
    SeenEpoch,
    SeenProgram,     ///< a stage's program register no longer matches
    SeenGuard,       ///< the walker emptied a guarded descriptor
    SeenUnkeyable,   ///< a fetch shader without its parsed form, or a V# out of the user data
    SeenInIdentity,  ///< the stage infos differ
    SeenInBuffers,
    SeenInImages,
    SeenInSamplers,
    SeenInFetch,     ///< the fetch shader's address
    SeenInVertex,    ///< the vertex attributes' V#s
    SeenReasons,
};
constexpr std::array<const char*, SeenReasons> SeenReasonNames{
    "untagged", "excluded", "new-tag", "state", "epoch", "program", "guard", "unkeyable",
    "in-identity", "in-buffers", "in-images", "in-samplers", "in-fetch", "in-vertex"};

/// Why a missed draw's full selection was not stored.
enum SeenRefuse : u32 {
    RefuseNoPipeline, ///< no pipeline (not built yet, skipped, special draw)
    RefuseLegacy,     ///< the old renderer's translations
    RefuseQuad,
    RefusePresent,    ///< a stage's info and the selection's stages disagree
    RefuseStages,     ///< more than four stages
    RefuseGuarded,    ///< FIX-GT7-295's program
    RefuseNoLayout,   ///< a vertex stage whose fetch layout could not be had
    RefuseVsharpRange, ///< a vertex attribute's V# pointer outside the user data registers
    RefuseVsharpNull,
    RefuseKeepalive,
    RefuseNoStages,
    Refuses,
};
constexpr std::array<const char*, Refuses> SeenRefuseNames{
    "no-pipeline", "legacy", "quad", "present", "stages", "guarded", "no-layout", "vsharp-range", "vsharp-null", "keepalive", "no-stages"};

struct SeenStats {
    u64 draws{}, hits{}, recorded{}, not_recorded{}, rehashes{};
    u64 hit_ticks{}, miss_ticks{}, verified{}, verify_failed{}, verify_flat{}, verify_copy{};
    std::array<u64, SeenReasons> misses{};
    std::array<u64, Refuses> refused{};
    u64 not_canonical{}; ///< stored with infos other than the pipeline's own (counted only)
    u64 stand_in{};      ///< untagged draws given a stand-in tag
    std::array<u64, 3> excluded{}; ///< quad list, hull stage, not a plain draw
    u64 verify_other{};  ///< compared: another variant of a shader that fits the draw as well
};

/// The descriptors a stage reads, as GetSharp reads them from a flattened user data buffer.
struct FlatView {
    const std::vector<u32>& flattened_ud_buf;
    VAddr pgm_base;
};

u64 Mix(u64 h, u64 v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

u64 MixBytes(u64 h, const void* data, size_t size) {
    return XXH3_64bits_withSeed(data, size, h);
}

bool BufferBoundEmpty(const AmdGpu::Buffer& sharp) {
    constexpr u64 GpuAddressLimit = 1ULL << 40;
    const u64 base = sharp.base_address;
    const u64 size = sharp.GetSize();
    return sharp.num_records != 0 &&
           (base == 0 || (sharp.num_records != UINT32_MAX &&
                          (size >= GpuAddressLimit || base + size > GpuAddressLimit)));
}

/// A V# as its specialization reads it: not its address or size, only whether it is empty or
/// bound past the GPU's address space (StageSpecialization's IsBoundEmpty).
u64 MixBuffer(u64 h, AmdGpu::Buffer sharp) {
    const u64 cls = u64(sharp.base_address == 0) | u64(BufferBoundEmpty(sharp)) << 1;
    sharp.base_address = 0;
    sharp.num_records = 0;
    return MixBytes(Mix(h, cls), &sharp, sizeof(sharp));
}

/// A T# without its address (ImageSpecialization reads no address; whether it has one decides
/// whether it is a null image).
u64 MixImage(u64 h, AmdGpu::Image image) {
    const u64 cls = u64(image.base_address != 0);
    image.base_address = 0;
    return MixBytes(Mix(h, cls), &image, sizeof(image));
}

/// The tessellation constants in guest memory that a hull stage's program (or its local stage's) is chosen by:
/// the local stage's ls_stride, the hull's runtime info, and whether the draw is drawn (SaneTessConstants).
/// Read as Info::ReadTessConstants reads them, from this draw's user data. False: they cannot be read.
bool SeenTessConstants(const Shader::Info& info, std::span<const u32> user_data,
                       Shader::TessellationDataConstantBuffer& constants) {
    const u32 ptr_base = u32(info.tess_consts_ptr_base);
    const u32 offset = u32(info.tess_consts_dword_offset);
    AmdGpu::Buffer sharp{};
    if (ptr_base == Shader::IR::NumScalarRegs) {
        if (u64(offset) + sizeof(sharp) / 4 > user_data.size()) return false;
        std::memcpy(&sharp, user_data.data() + offset, sizeof(sharp));
    } else {
        if (u64(ptr_base) + 2 > user_data.size()) return false;
        const u64 table = (user_data[ptr_base] | u64(user_data[ptr_base + 1]) << 32) & 0xFFFFFFFFFFFFULL;
        if (table == 0) return false;
        Common::CopyGuest(&sharp, reinterpret_cast<const u32*>(table) + offset, sizeof(sharp));
    }
    const VAddr base = sharp.base_address;
#ifdef RYTY_GPU
    if (base == 0 || !Core::RytyMemory::IsGuestReadable(base, sizeof(constants))) return false;
#else
    if (base == 0) return false;
#endif
    Common::CopyGuest(&constants, reinterpret_cast<const void*>(base), sizeof(constants));
    return true;
}

/// What of a stage, besides the registers, chooses its permutation: the info (and its identity),
/// its descriptors without addresses, and its fetch shader and vertex attribute V#s. False when
/// the stage cannot be keyed.
/// StageInputs: 0, or why the stage cannot be keyed.
enum : u32 { KeyOk, KeyNoLayout, KeyVsharpRange, KeyVsharpNull };

u32 StageInputs(SeenParts& parts, u32 sw, const Shader::Info& info, VAddr pgm_base, const std::vector<u32>& flat,
                 std::span<const u32> user_data, const Shader::Gcn::FetchShaderData* fetch) {
    parts[PartIdentity] = Mix(Mix(Mix(parts[PartIdentity], sw), reinterpret_cast<uintptr_t>(&info)),
                              info.identity);
    const FlatView view{flat, pgm_base};
    for (const auto& desc : info.buffers) {
        if (desc.IsSpecial()) continue;
        parts[PartBuffers] = MixBuffer(parts[PartBuffers], desc.GetSharp(view));
    }
    for (const auto& desc : info.images) {
        parts[PartImages] = MixImage(parts[PartImages], desc.GetSharp(view));
    }
    for (const auto& desc : info.fmasks) {
        parts[PartImages] = MixImage(parts[PartImages], desc.GetSharp(view));
    }
    for (const auto& desc : info.samplers) {
        const auto sampler = desc.GetSharp(view);
        parts[PartSamplers] = MixBytes(parts[PartSamplers], &sampler, sizeof(sampler));
    }
    if (info.tess_consts_dword_offset >= 0) {
        Shader::TessellationDataConstantBuffer constants{};
        if (!SeenTessConstants(info, user_data, constants)) return KeyNoLayout;
        parts[PartIdentity] = MixBytes(parts[PartIdentity], &constants, sizeof(constants));
    }
    if (info.has_fetch_shader) {
        if (!fetch || info.fetch_shader_sgpr_base + 1 >= user_data.size()) return KeyNoLayout;
        parts[PartFetch] = Mix(parts[PartFetch], user_data[info.fetch_shader_sgpr_base] |
                                                     u64(user_data[info.fetch_shader_sgpr_base + 1]) << 32);
        for (const auto& attrib : fetch->attributes) {
            if (u32(attrib.sgpr_base) + 1 >= user_data.size()) return KeyVsharpRange;
            // As Info::ReadUdReg reads it (the pointer in two user data registers).
            u64 address = user_data[attrib.sgpr_base] | u64(user_data[attrib.sgpr_base + 1]) << 32;
            address &= 0xFFFFFFFFFFFFULL;
            if (address == 0) return KeyVsharpNull;
            AmdGpu::Buffer sharp;
            Common::CopyGuest(&sharp, reinterpret_cast<const u32*>(address) + attrib.dword_offset,
                              sizeof(sharp));
            parts[PartVertex] = MixBuffer(parts[PartVertex], sharp);
        }
    }
    return KeyOk;
}

/// The fetch shader's address in a stage's user data (0: none or out of range).
u64 FetchAddress(const Shader::Info& info, std::span<const u32> user_data) {
    if (!info.has_fetch_shader || info.fetch_shader_sgpr_base + 1 >= user_data.size()) return 0;
    return (user_data[info.fetch_shader_sgpr_base] |
            u64(user_data[info.fetch_shader_sgpr_base + 1]) << 32) & 0xFFFFFFFFFFFFULL;
}

u64 FoldParts(const GraphicsPipeline* pipeline, const SeenParts& parts) {
    u64 h = Mix(0, reinterpret_cast<uintptr_t>(pipeline));
    for (const u64 part : parts) h = Mix(h, part);
    return h;
}
bool EnvOn(const char* name) {
    const char* value = std::getenv(name);
    return value && value[0] == '1';
}

/// PERF-SGT-484: the stages' plans, made with the records and kept: one for all programs and permutations
/// that read the same words (2,000 for the 5,000 walkers of a GT7 session). Command thread only.
class StagePlans {
public:
    /// The plan of a stage with this fetch layout, or null: it has none.
    const StagePlan* Of(const Shader::Info& info, const Shader::Gcn::FetchShaderData* fetch, u32 user_dwords) {
        if (const u32 now = Shader::SrtWalkerPatches(); now != patches || known.size() >= 65536) {
            patches = now;
            known.clear(); // (the plans stay: records hold them)
        }
        std::vector<StagePlan::Attribute> attributes;
        if (info.has_fetch_shader) {
            if (!fetch) return nullptr;
            for (const auto& attrib : fetch->attributes) attributes.push_back({attrib.sgpr_base, attrib.dword_offset});
        }
        const u64 key = Mix(Mix(Mix(reinterpret_cast<uintptr_t>(&info), info.identity), user_dwords),
                            MixBytes(0, attributes.data(), attributes.size() * sizeof(StagePlan::Attribute)));
        if (const auto it = known.find(key); it != known.end()) return it->second;
        ++stages;
        std::optional<Shader::SrtWalk> walk;
        const auto& srt = info.srt_info;
        if (srt.walker_func) {
            walk = Shader::ReadSrtWalker({reinterpret_cast<const u8*>(srt.walker_func), srt.walker_func_size});
        }
        StagePlan::Ptr made;
        if (walk || !srt.walker_func) {
            made = StagePlan::Make({.walk = walk ? &*walk : nullptr,
                                    .flat_dwords = srt.flattened_bufsize_dw,
                                    .user_dwords = user_dwords,
                                    .buffers = {info.buffers.data(), info.buffers.size()},
                                    .images = {info.images.data(), info.images.size()},
                                    .fmasks = {info.fmasks.data(), info.fmasks.size()},
                                    .samplers = {info.samplers.data(), info.samplers.size()},
                                    .fetch_sgpr = info.has_fetch_shader ? s32(info.fetch_shader_sgpr_base) : -1,
                                    .attributes = attributes});
        }
        const StagePlan* plan = nullptr;
        if (made) {
            odd += made->HasOdd();
            for (u32 kind = 0; kind < StagePlan::OddKinds; ++kind) odd_kinds[kind] += made->OddKindsMask() >> kind & 1;
            const auto [first, last] = by_content.equal_range(made->ContentHash());
            for (auto it = first; it != last && !plan; ++it) {
                if (it->second->SameAs(*made)) plan = it->second;
            }
            if (!plan) {
                plan = made.get();
                bytes += made->Bytes();
                by_content.emplace(made->ContentHash(), plan);
                all.push_back(std::move(made));
            }
        } else {
            ++unplanned;
        }
        known.emplace(key, plan);
        return plan;
    }

    u64 Made() const {
        return all.size();
    }
    u64 bytes{}, stages{}, unplanned{}, odd{};
    std::array<u64, StagePlan::OddKinds> odd_kinds{};

private:
    u32 patches{};
    tsl::robin_map<u64, const StagePlan*, Common::IdentityHash> known; ///< by info, registers and fetch layout
    std::unordered_multimap<u64, const StagePlan*> by_content;
    std::vector<StagePlan::Ptr> all;
};

/// The plans of a record's stages at work, inside a guarded read (Core::RytyMemory::GuardedCall): no lock, and
/// nothing made that a fault would leave behind.
struct PlanWork {
    const SeenRecord& rec;
    Rasterizer::SelectedPipeline& selected;
    bool walk; ///< copies the stages' words first (else they are there)
    bool numbers; ///< PERF-SGT-490, 491: the stages' pictures and the vertex V#s for the recorder
    bool keyed{};
    u64 key{};
};
__declspec(noinline) void RunPlans(void* context) {
    auto& work = *static_cast<PlanWork*>(context);
    const SeenRecord& rec = work.rec;
    u64 key = 0;
    bool keyed = true;
    for (u32 i = 0; i < rec.num_stages && keyed; ++i) {
        const StagePlan& plan = *rec.plans[i];
        auto& stage = work.selected.stages[rec.sw[i]];
        if (work.walk) plan.Walk(stage.user_data.data(), stage.flattened.data());
        keyed = plan.Key(stage.user_data.data(), stage.flattened.data(), rec.pgm_base[i], key);
        if (!work.numbers || !keyed) continue;
        if (!rec.own_moving[i]) {
            stage.contents.moving = StageContents::None;
        } else if (plan.HasPictures()) {
            stage.contents = plan.Pictures(stage.flattened.data(), rec.own_identities[i],
                                           rec.own_moving[i]->load(std::memory_order_relaxed));
        }
        if (const u32 run = plan.VertexRun(); run != 0 && rec.sw[i] == u8(Shader::SwStage::Vertex)) {
            auto& vertices = work.selected.vertices;
            std::memcpy(vertices.sharps.data(), plan.VertexTable(stage.user_data.data()), run * sizeof(AmdGpu::Buffer));
            u64 number = run;
            for (u32 v = 0; v < run; ++v) {
                u64 words[2];
                std::memcpy(words, &vertices.sharps[v], sizeof(words));
                number = FoldWords(number, words[0], words[1]);
            }
            vertices.count = run;
            vertices.number = number != 0 ? number : 1;
        }
    }
    work.key = key;
    work.keyed = keyed;
}

/// What the plans of the record's stages make of the draw in `selected`; nothing when some of it cannot be read.
std::optional<u64> PlanKey(const SeenRecord& rec, Rasterizer::SelectedPipeline& selected, bool walk,
                           bool numbers = false) {
    PlanWork work{rec, selected, walk, numbers};
#ifdef RYTY_GPU
    if (!Core::RytyMemory::GuardedCall(&RunPlans, &work)) return std::nullopt;
#else
    RunPlans(&work);
#endif
    if (!work.keyed) return std::nullopt;
    for (u32 i = 0, left = rec.tess_stages; left != 0; ++i, left >>= 1) {
        if ((left & 1) == 0) continue;
        const auto& stage = selected.stages[rec.sw[i]];
        Shader::TessellationDataConstantBuffer constants{};
        if (!SeenTessConstants(*rec.infos[i], {stage.user_data.data(), stage.num_user_data}, constants)) {
            return std::nullopt;
        }
        work.key = MixBytes(work.key, &constants, sizeof(constants));
    }
    return work.key;
}

/// A key no draw has: the record's plans are asked, and the full check decides and leaves the right one.
constexpr u64 NoPlanKey = 0;

/// The plans of a record's stages, whose fetch layouts are `layouts` (by the record's own order). They have no
/// key yet.
void PlanRecord(StagePlans& plans, SeenRecord& rec,
                const std::array<const Shader::Gcn::FetchShaderData*, SeenStagesMax>& layouts,
                const Rasterizer::SelectedPipeline& full) {
    rec.planned = false;
    rec.plan_key = NoPlanKey;
    rec.plan_strikes = 0;
    rec.tess_stages = 0;
    rec.plan_patches = Shader::SrtWalkerPatches();
    const auto& canonical = (rec.pipeline ? rec.pipeline : full.pipeline)->CanonicalStages();
    for (u32 i = 0; i < rec.num_stages; ++i) {
        const Shader::Info* const own = canonical[rec.sw[i]];
        if (!own) return;
        rec.own_identities[i] = own->identity;
        rec.own_moving_keep[i] = own->moving_pictures;
        rec.own_moving[i] = own->images.empty() && own->samplers.empty() ? nullptr : own->moving_pictures.get();
        const Shader::Info& info = *rec.infos[i];
        const auto& stage = full.stages[rec.sw[i]];
        rec.plans[i] = plans.Of(info, layouts[i], stage.num_user_data);
        if (!rec.plans[i] || stage.flattened.size() != rec.plans[i]->FlatDwords()) return;
        rec.identities[i] = info.identity;
        if (info.tess_consts_dword_offset >= 0) rec.tess_stages |= u8(1u << i);
    }
    rec.planned = true;
}

enum class PlanAnswer {
    Same,         ///< a hit: the draw's words are in `selected`
    Unlike,       ///< another key: the full check decides
    OtherProgram, ///< a stage's program register no longer matches
    Unreadable,   ///< a read faulted, or a table has no address
    Stale,        ///< the plans are not these stages' any more
};

/// The draw against a record by the plans of its stages.
PlanAnswer CheckByPlans(const SeenRecord& rec, const AmdGpu::Regs& regs, Rasterizer::SelectedPipeline& selected,
                        u64& key, bool numbers) {
    if (rec.plan_patches != Shader::SrtWalkerPatches()) return PlanAnswer::Stale;
    for (u32 i = 0; i < rec.num_stages; ++i) { // three lines a stage, most of them seen last a frame ago
        _mm_prefetch(reinterpret_cast<const char*>(rec.plans[i]), _MM_HINT_T0);
        _mm_prefetch(static_cast<const char*>(rec.plans[i]->Next()), _MM_HINT_T0);
        _mm_prefetch(reinterpret_cast<const char*>(&rec.infos[i]->identity), _MM_HINT_T0);
    }
    for (auto& stage : selected.stages) {
        stage.present = false;
        stage.seed.reset();
        stage.contents = {};
    }
    selected.vertices.number = 0;
    for (u32 i = 0; i < rec.num_stages; ++i) {
        const auto* pgm = regs.ProgramForStage(rec.hw[i]);
        if (!pgm || pgm->Address<VAddr>() != rec.pgm[i]) return PlanAnswer::OtherProgram;
        if (rec.infos[i]->identity != rec.identities[i]) return PlanAnswer::Stale;
        const StagePlan& plan = *rec.plans[i];
        auto& out = selected.stages[rec.sw[i]];
        out.present = true;
        out.pgm_base = rec.pgm_base[i];
        out.num_user_data = plan.UserDwords();
        out.run = 0;
        out.same_run = false;
        out.user_data = pgm->user_data;
        out.flattened.resize(plan.FlatDwords());
        std::memcpy(out.flattened.data(), out.user_data.data(), sizeof(out.user_data));
    }
    const auto made = PlanKey(rec, selected, true, numbers);
    if (!made) return PlanAnswer::Unreadable;
    key = *made;
    return key == rec.plan_key ? PlanAnswer::Same : PlanAnswer::Unlike;
}

} // namespace

namespace {
/// PERF-GTS-534: what a draw draws, as one number: its programs and its indices (without any: how many vertices).
u64 DrawnThing(const AmdGpu::Regs& regs) {
    constexpr u32 AutoIndex = 2; // VGT_DRAW_INITIATOR's SOURCE_SELECT; the index registers are an earlier draw's then
    const u64 indices =
        (regs.draw_initiator & 3) == AutoIndex ? 0 : regs.index_base_address.Address<VAddr>();
    return Mix(Mix(regs.vs_program.address, regs.ps_program.address), indices ^ u64(regs.num_indices) << 40);
}
} // namespace

struct Rasterizer::SeenTable {
    bool used{}; ///< a selection was stored here
    std::array<SeenBucket, SeenBuckets> buckets{};
    std::array<SeenRecord, SeenBuckets * SeenWays> records{};
    u64 state{};
    bool state_valid{};
    /// Fetch shader layouts by code address, for vertex stages without a translated layout
    /// (parsed once from guest code as the full lookup parses it at every draw; dropped at unmaps).
    tsl::robin_map<u64, Shader::Gcn::FetchShaderData> fetch_layouts;
    u64 fetch_unmaps{};
    u32 draws_since_tick{};
    u32 hits_unscanned{}; ///< hits the cache's scan cadence has not counted (NoteDrawsWithoutLookup)
    DrawIdentity::Ordinals ordinals; ///< PERF-GTS-534: draws without a marker, by what they draw
    u32 verify_turn{};
    u64 last_tag{};       ///< the last tagged draw's tag (stand-in tags count from it)
    u32 since_tag{};
    std::chrono::steady_clock::time_point coarse_now{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point last_sweep{coarse_now};
    // Statistics (SHADGT_SEEN_STATS, SHADGT_SEEN_AB).
    SeenStats stats{};
    std::chrono::steady_clock::time_point window_start{coarse_now};
    u32 window_frames_start{};
    bool phase_on{true};
    bool verify_phase{}; ///< SHADGT_SEEN_AB: the fifth phase of each cycle verifies
    u32 phase_index{};
    /// FEAT-SGT-083 (SHADGT_RETAINED_AB=1 with SHADGT_SEEN_AB): the phases turn the recorder's
    /// retained draws on and off (and check them in the fifth) while seen-select stays on.
    bool retained_phase{true};
    bool retained_verify{};
    /// FEAT-SGT-094: the last pixel stage selected here, and its number.
    struct {
        const Shader::Info* info{};
        u64 identity{};
        u32 num_user_data{};
        std::array<u32, Shader::NUM_USER_DATA_REGS> user_data{};
        std::vector<u32> flattened;
        u64 run{};
    } pixel;
    u64 pixel_runs{};
    // PERF-SGT-484, 485.
    AmdGpu::StateBlocks blocks;
    StagePlans plans;
    SeenPlanStats plan_stats{};
    u64 plan_hits{};
    std::array<std::vector<u32>, SeenStagesMax> plan_words; ///< a hit by the plans that is checked in full too
};

static bool RetainedAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_RETAINED_AB");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-084 (SHADGT_RANGE_AB=1 with SHADGT_SEEN_AB): the phases turn the memos' checks by
/// range on and off (on in the fifth too) while seen-select stays on.
static bool RangeAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_RANGE_AB");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-085 (SHADGT_TABLES_AB=1 with SHADGT_SEEN_AB): the phases have the bind write the stage
/// tables itself or by way of descriptor writes (both, compared, in the fifth).
static bool TablesAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_TABLES_AB");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-086 (SHADGT_SLOTS_AB=1 with SHADGT_SEEN_AB): the phases keep heap slots while their own
/// handles live, or look all up again when any handle died (the fifth: kept, and compared with
/// tables whose slots come from the heap's map).
static bool SlotsAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_SLOTS_AB");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-087 (SHADGT_SETS_AB=1 with SHADGT_SEEN_AB): the phases bind a stage's pictures from
/// records or one by one (the fifth: one by one, and compared with the record).
static bool SetsAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_SETS_AB");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-088 to 090 (SHADGT_SETUP_AB=1 with SHADGT_SEEN_AB): a draw's set-up done anew at every
/// draw (phases 1 and 3 of five), with its state and vertices kept (2), with its pass kept too (4),
/// and all of it, compared with the full way (5).
static bool SetupAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_SETUP_AB");
        return v && v[0] == '1';
    }();
    return on;
}
static void SetupPhase(u32 in_cycle) {
    const bool some = in_cycle == 1 || in_cycle == 3 || in_cycle == 4;
    AmdGpu::g_state_versions.store(some, std::memory_order_relaxed);
    Native::g_vertex_records.store(some, std::memory_order_relaxed);
    AmdGpu::g_keep_pass.store(some && in_cycle != 1, std::memory_order_relaxed);
    Native::g_setup_verify.store(in_cycle == 4, std::memory_order_relaxed);
}
static const char* SetupName() {
    return Native::g_setup_verify.load()   ? "setup verify"
           : AmdGpu::KeepPassOn()          ? "setup all"
           : AmdGpu::StateVersionsOn()     ? "setup state and vertices"
           : Native::VertexRecordsOn()     ? "setup vertices"
                                           : "setup off";
}

/// FEAT-SGT-091 to 093 (SHADGT_AREAS_AB=1 with SHADGT_SEEN_AB): a draw's buffers bound in full (the
/// first phase of five), by plan with only what needs no view or mirror (2), all and none in turns of 16
/// frames (3, see BufferAreasFrame), all (4), and all, compared with the full way (5).
static bool AreasAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_AREAS_AB");
        return v && v[0] == '1';
    }();
    return on;
}
static void AreasPhase(u32 in_cycle) {
    Common::g_buffer_parts.store(in_cycle == 0   ? 0u
                                 : in_cycle == 1 ? u32(Common::BufferPlans)
                                                 : 7u,
                                 std::memory_order_relaxed);
    Common::g_buffer_pairs.store(in_cycle == 2, std::memory_order_relaxed);
    Common::g_buffer_verify.store(in_cycle == 4, std::memory_order_relaxed);
}
static const char* AreasName() {
    if (Common::g_buffer_verify.load()) return "areas verify";
    if (Common::g_buffer_pairs.load()) return "areas in turns";
    const u32 parts = Common::BufferParts();
    return parts == 0 ? "areas off" : parts == Common::BufferPlans ? "areas plans only" : "areas all";
}

/// PERF-SGT-472 to 475 (SHADGT_LEAN_AB=1 with SHADGT_SEEN_AB): the ways before (the first phase of
/// five), the new ones (2, 4), both in turns of 16 frames (3, see BufferAreasFrame), and the new ones
/// with the write notes kept and asked both ways, and buffers bound both ways (5).
static bool LeanAb() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_LEAN_AB");
        return v && v[0] == '1';
    }();
    return on;
}
static void SetLeanPhase(u32 in_cycle) {
    using Common::LeanPhase;
    Common::g_lean_phase.store(in_cycle == 0   ? LeanPhase::Off
                               : in_cycle == 2 ? LeanPhase::Turns
                               : in_cycle == 4 ? LeanPhase::Verify
                                               : LeanPhase::On,
                               std::memory_order_relaxed);
    Common::g_buffer_verify.store(in_cycle == 4, std::memory_order_relaxed);
}
static const char* LeanName() {
    switch (Common::g_lean_phase.load(std::memory_order_relaxed)) {
    case Common::LeanPhase::AsSet: return "lean as set";
    case Common::LeanPhase::Off: return "lean off";
    case Common::LeanPhase::On: return "lean on";
    case Common::LeanPhase::Turns: return "lean in turns";
    default: return "lean verify";
    }
}

/// FEAT-SGT-084: the memo counts since the last line, a frame.
static void MemoLine(u32 phase, u32 frames, double ticks_per_us) {
    if (!Native::MemoCountsOn() || frames == 0) return;
    std::array<double, Native::MemoCounters> c{};
    for (u32 i = 0; i < Native::MemoCounters; ++i) {
        c[i] = double(Native::g_memo_counts[i].exchange(0, std::memory_order_relaxed)) / frames;
    }
    using namespace Native;
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-084: memo phase {} (range {}{}), bind {:.2f} us a draw ({:.0f} draws a frame); "
                "verified {:.0f} differed {:.0f}; a frame: textures current (checked or not) {:.0f}, by stamps "
                "{:.0f} changed {:.0f}, by log {:.0f} changed {:.0f}, full {:.0f}; buffers same {:.0f}, "
                "by stamps {:.0f}, none {:.0f}, cut {:.0f}, touched {:.0f}, wide {:.0f}, listed {:.0f}, "
                "mirror rule {:.0f}, small {:.0f}, not remembered {:.0f}, none but in view {:.0f}; moved: pictures made {:.1f} "
                "evicted {:.1f} reused {:.1f}, regions made {:.1f} dropped {:.1f}, mirrors promoted "
                "{:.1f} dropped {:.1f} evicted {:.1f}, unmap or hard {:.1f}, views imported {:.1f}",
                phase, RangeMemosOn() ? "on" : "off", g_range_verify.load() ? ", verify" : "",
                c[MemoBindDraws] ? c[MemoBindTicks] / ticks_per_us / c[MemoBindDraws] : 0.0,
                c[MemoBindDraws], c[MemoVerified], c[MemoVerifyDiffered], c[MemoTexHit], c[MemoTexStampYes],
                c[MemoTexStampNo], c[MemoTexLogYes], c[MemoTexLogNo], c[MemoTexFull], c[MemoBufSame],
                c[MemoBufStampYes], c[MemoBufNone], c[MemoBufCut], c[MemoBufTouched], c[MemoBufWide],
                c[MemoBufListed], c[MemoBufFrameTry], c[MemoBufSmall], c[MemoBufNotMemo],
                c[MemoBufNoneInView],
                c[MemoMovePicMade], c[MemoMovePicEvicted], c[MemoMovePicReused], c[MemoMoveRegion],
                c[MemoMoveRegionDrop], c[MemoMovePromote], c[MemoMoveMirrorDrop],
                c[MemoMoveMirrorEvict], c[MemoMoveHard], c[MemoMoveImport]);
    // FEAT-SGT-085: the bind and the push together (the tables' work moves between them).
    const auto us = [&](MemoCounter ticks, MemoCounter calls) {
        return c[calls] ? c[ticks] / ticks_per_us / c[calls] : 0.0;
    };
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-085: tables phase {} ({}{}), bind {:.2f} + push {:.2f} = {:.2f} us a draw, all of "
                "a draw {:.2f} us ({:.0f} draws a frame); a frame: slots not in the thread's cache {:.1f}, "
                "memos' slots looked up {:.1f}, tables looked up again {:.1f}; verified {:.0f} differed {:.1f}",
                phase, DirectTablesOn() ? "direct" : "writes", g_direct_tables_verify.load() ? ", verify" : "",
                us(MemoBindTicks, MemoBindDraws), us(MemoPushTicks, MemoBindDraws),
                us(MemoBindTicks, MemoBindDraws) + us(MemoPushTicks, MemoBindDraws),
                us(MemoDrawTicks, MemoDraws), c[MemoDraws], c[MemoSlotLookup],
                c[MemoSlotAgain] + c[MemoSlotMoved], c[MemoTablesAgain] + c[MemoTablesSwapped],
                c[MemoVerified], c[MemoVerifyDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-086: slots phase {} ({}), a frame: handles dropped {:.1f} times, {:.1f} handles, "
                "{:.1f} with a slot; memos after a drop: slots held {:.0f}, looked up {:.0f}; new memos' "
                "{:.0f}; look-ups past the thread's cache {:.0f} taking {:.3f} ms; tables looked up again at "
                "the push: a drop {:.1f}, a picture swapped {:.1f}",
                phase, KeepSlotsOn() ? "kept" : "all again", c[MemoDrops], c[MemoDropHandles], c[MemoDropSlots],
                c[MemoSlotKept], c[MemoSlotMoved], c[MemoSlotAgain], c[MemoSlotLookup],
                c[MemoSlotTicks] / ticks_per_us / 1000.0, c[MemoTablesAgain], c[MemoTablesSwapped]);
    const double others = c[MemoPicStages] - c[MemoSetHit];
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-087: sets phase {} ({}{}), pictures {:.3f} us a draw; a frame: stages {:.0f}, from "
                "a record {:.0f} at {:.3f} us, others {:.0f} at {:.3f} us; verified {:.0f} differed {:.1f} "
                "not quiet {:.1f}",
                phase, PictureSetsOn() ? "on" : "off", g_picture_sets_verify.load() ? ", verify" : "",
                us(MemoPicTicks, MemoBindDraws), c[MemoPicStages], c[MemoSetHit],
                us(MemoSetHitTicks, MemoSetHit), others,
                others > 0 ? (c[MemoPicTicks] - c[MemoSetHitTicks]) / ticks_per_us / others : 0.0,
                c[MemoSetVerified], c[MemoSetDiffered], c[MemoSetNotQuiet]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-087: sets phase {} why, a frame: no record {:.0f}, touched {:.0f}, slots {:.0f}, "
                "samplers {:.0f}, not kept for the stage {:.0f}; made {:.0f}, not made (null {:.0f}, no memo "
                "{:.0f}, range {:.0f}, slot {:.0f}); plans {:.1f} (moved {:.1f}); pictures asked about {:.0f}, settled "
                "{:.0f}; records used {:.0f}, {:.0f} KB",
                phase, c[MemoSetNew], c[MemoSetTouched], c[MemoSetSlots], c[MemoSetSamplers],
                c[MemoSetNotPlain], c[MemoSetMade], c[MemoSetUnfitNull], c[MemoSetUnfitNoMemo],
                c[MemoSetUnfitRange], c[MemoSetUnfitSlot], c[MemoSetPlans],
                c[MemoSetPlansMoved], c[MemoSetAsked],
                c[MemoSetSettled], c[MemoSetUsed], c[MemoSetBytes] / 1024.0);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-087: sets phase {} pictures that move, a frame: looked up beside a record {:.0f}, not "
                "found so {:.0f} (memo of another T# {:.0f}, changed there {:.0f}, no slot {:.0f}); places that "
                "turned {:.2f}",
                phase, c[MemoSetMoves], c[MemoSetMoveOther] + c[MemoSetMoveChanged] + c[MemoSetMoveSlot],
                c[MemoSetMoveOther], c[MemoSetMoveChanged], c[MemoSetMoveSlot], c[MemoSetMoveTurned]);
    if (const double seen = c[MemoMissSets]; seen > 0) { // a few frames of 16: shares, not counts
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-087: sets phase {} missed sets against the most alike of three frames: stage not "
                    "seen {:.1f}%; parts that differ {:.2f} a set; of 100 sets: T# address {:.0f}, rest of word 0 "
                    "{:.0f}, word 1 {:.0f}, word 2 {:.0f}, word 3 {:.0f}, S# {:.0f}",
                    phase, 100 * c[MemoMissStage] / seen, c[MemoMissParts] / seen,
                    100 * c[MemoMissAddress] / seen, 100 * c[MemoMissWord0] / seen,
                    100 * c[MemoMissWord1] / seen, 100 * c[MemoMissWord2] / seen,
                    100 * c[MemoMissWord3] / seen, 100 * c[MemoMissSampler] / seen);
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-088: setup phase {} ({}), us a draw: state {:.3f}, targets {:.3f}, vertices "
                "{:.3f} ({:.0f} draws a frame timed); state parts a frame: kept {:.0f}, made {:.0f}; "
                "verified {:.0f} differed {:.3f}",
                phase, SetupName(), us(MemoSetupStateTicks, MemoSetupTimed),
                us(MemoSetupTargetTicks, MemoSetupTimed), us(MemoSetupVertexTicks, MemoSetupTimed),
                c[MemoSetupTimed], c[MemoStateKept], c[MemoStateMade], c[MemoStateVerified],
                c[MemoStateDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-089: setup phase {} targets, a frame: as the draw before {:.0f}; not: registers "
                "{:.0f}, frame or list {:.0f}, written {:.0f}, pictures {:.0f}, clear {:.0f}, pending {:.0f}; "
                "writes already noted {:.0f}, noted {:.0f} (pass begun {:.0f}, written {:.0f}, others {:.0f}; "
                "written back {:.0f}); verified {:.0f} differed {:.3f}",
                phase, c[MemoPassKept], c[MemoPassRegs], c[MemoPassList], c[MemoPassWritten],
                c[MemoPassMemo], c[MemoPassClear], c[MemoPassPending], c[MemoNoteKept], c[MemoNoteMade],
                c[MemoNotePass], c[MemoNoteWritten], c[MemoNoteOther], c[MemoNoteWriteback],
                c[MemoPassVerified], c[MemoPassDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-090: setup phase {} vertices, a frame: from a record {:.0f} (next in order {:.0f}); "
                "not: none {:.0f}, cut {:.0f}, touched {:.0f}, pending {:.0f}, not plain {:.0f}; made {:.0f} "
                "({:.1f} attributes, {:.1f} sources), not made: listed {:.0f}, in place {:.0f}, unmapped "
                "{:.0f}, too many sources {:.0f}, no room {:.0f}; verified {:.0f} differed {:.3f}",
                phase, c[MemoVertexHit], c[MemoVertexNext], c[MemoVertexNone], c[MemoVertexCut],
                c[MemoVertexTouched], c[MemoVertexPending], c[MemoVertexNotPlain], c[MemoVertexMade],
                c[MemoVertexMade] ? c[MemoVertexAttributes] / c[MemoVertexMade] : 0.0,
                c[MemoVertexMade] ? c[MemoVertexSources] / c[MemoVertexMade] : 0.0, c[MemoVertexListed],
                c[MemoVertexInPlace], c[MemoVertexNoOwner], c[MemoVertexWide], c[MemoVertexFull],
                c[MemoVertexVerified], c[MemoVertexDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-091: areas phase {} ({}), buffers {:.3f} us a draw; a frame: stages {:.0f} (by plan "
                "{:.0f}, not to be planned {:.0f}); null {:.0f}, user data {:.0f}, copied {:.0f}, in a mirror "
                "{:.0f}, region {:.0f}, view {:.0f}, open-ended in a view {:.0f}, by page table {:.0f}; "
                "verified {:.0f} differed {:.3f}",
                phase, AreasAb() ? AreasName() : "as set", us(MemoBufTicks, MemoBindDraws), c[MemoBufStages],
                c[MemoAreaStages], c[MemoAreaUnplanned], c[MemoAreaNull], c[MemoAreaFlat],
                c[MemoAreaCopy], c[MemoAreaMirror], c[MemoAreaRegion], c[MemoAreaView],
                c[MemoAreaOpenView], c[MemoAreaRow], c[MemoAreaVerified], c[MemoAreaDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-091: areas phase {} bound in full, a frame: written {:.0f}, special {:.0f}, large "
                "{:.0f}, written lately or not readable {:.0f}, first offered {:.0f}, pages pending {:.0f}, no "
                "area {:.0f}, part off {:.0f}; areas made {:.1f}, found {:.1f}, learnt {:.1f}, not to be learnt "
                "{:.1f}; stages planned {:.1f}; verify: changed meanwhile {:.2f}, other view {:.1f}, bytes "
                "(of one copy in 16) {:.2f}",
                phase, c[MemoAreaOldWritten], c[MemoAreaOldSpecial], c[MemoAreaOldLarge],
                c[MemoAreaOldWrote], c[MemoAreaOldOffer], c[MemoAreaOldPending], c[MemoAreaOldNone],
                c[MemoAreaOldPart], c[MemoAreaMade], c[MemoAreaFound], c[MemoAreaLearnt],
                c[MemoAreaUnfit], c[MemoAreaPlans], c[MemoAreaMoved], c[MemoAreaOtherView],
                c[MemoAreaBytes]);
    const auto ms = [&](MemoCounter i) { return c[i] / ticks_per_us / 1000.0; };
    LOG_WARNING(Render_Vulkan,
                "PERF-SGT-472: lean phase {} ({}), a frame: dispatches {:.0f} in {:.3f} ms; refreshes {:.0f} "
                "of {:.0f} pages in {:.3f} ms (some in dispatches); idle pictures {:.3f} ms; written lately "
                "asked both ways {:.0f} differed {:.3f}",
                phase, LeanAb() ? LeanName() : "as set", c[MemoLeanDispatches], ms(MemoLeanDispatchTicks),
                c[MemoLeanRefreshes], c[MemoLeanRefreshPages], ms(MemoLeanRefreshTicks),
                ms(MemoLeanEvictTicks), c[MemoLeanAsked], c[MemoLeanDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-094: keep phase {} (pixel stage {}), a frame: as the draw before {:.0f}, kept {:.0f}; "
                "not: a job between {:.0f}, another list {:.0f}, buffers or pictures made or written {:.0f}, a "
                "picture with work {:.0f}, other {:.0f}; checked {:.2f} differed {:.4f}",
                phase, KeepPixelOn() ? "on" : "off", c[MemoKeepAsked], c[MemoKept], c[MemoKeepJob],
                c[MemoKeepList], c[MemoKeepStamp], c[MemoKeepPicture], c[MemoKeepOther], c[MemoKeepChecked],
                c[MemoKeepDiffered]);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-095: keep phase {} (repeated draws {}), a frame: after a plain draw {:.0f}, repeated "
                "{:.0f}; not: pipeline or registers {:.0f}, pass {:.0f}, given up {:.0f}; checked {:.2f} "
                "differed {:.4f}",
                phase, RepeatDrawsOn() ? "on" : "off", c[MemoRepeatAsked], c[MemoRepeated],
                c[MemoRepeatState], c[MemoRepeatPass], c[MemoRepeatGaveUp], c[MemoRepeatChecked],
                c[MemoRepeatDiffered]);
    if (c[MemoChDraws] + c[MemoChNew] >= 1.0) { // DIAG-SGT-085 (less: counts late from the phase before)
        static constexpr std::array<const char*, MemoChKinds> names{
            "draws, all parts", "draws, pictures and samplers", "V#s", "buffer places", "user data",
            "user data but V#s", "user data read from memory but V#s", "pictures", "samplers"};
        LOG_WARNING(Render_Vulkan, "DIAG-SGT-085: draws compared {:.0f} a frame, not seen in the last {} frames {:.0f}",
                    c[MemoChDraws], MemoChBack, c[MemoChNew]);
        for (u32 kind = 0; kind < MemoChKinds; ++kind) {
            const double* const at = c.data() + MemoChFirst + kind * (MemoChBack + 1);
            double all = 0;
            for (u32 n = 0; n <= MemoChBack; ++n) all += at[n];
            std::string text;
            for (u32 n = 0; n <= MemoChBack && all > 0; ++n) {
                text += n < MemoChBack ? fmt::format(" {}:{:.1f}%", n + 1, 100.0 * at[n] / all)
                                       : fmt::format(" none:{:.1f}%", 100.0 * at[n] / all);
            }
            LOG_WARNING(Render_Vulkan, "DIAG-SGT-085: {} ({:.0f} a frame) last the same, frames back:{}",
                        names[kind], all, text);
        }
    }
}

static double SeenTicksPerUs() {
    static const double ticks_per_us = [] {
        const u64 tsc0 = __rdtsc();
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        const u64 tsc1 = __rdtsc();
        const auto t1 = std::chrono::steady_clock::now();
        return double(tsc1 - tsc0) / std::chrono::duration<double, std::micro>(t1 - t0).count();
    }();
    return ticks_per_us;
}

void Rasterizer::ForgetPixelRun() {
    if (seen_table) seen_table->pixel.run = 0;
}

bool Rasterizer::SeenSelectOn() {
    static const bool on = [] {
        if (const char* value = std::getenv("SHADGT_SEEN_SELECT"); value && *value) {
            return value[0] == '1' || value[0] == '2';
        }
#ifdef RYTY_GPU
        // PERF-GTS-534, PERF-GT7-318: a game's default, measured with bindless only.
        return VideoCore::CurrentTitleDefaults().recognise_draws && Common::BindlessOn();
#else
        return false;
#endif
    }();
    return on;
}

void Rasterizer::SeenWindow(SeenTable& t, bool force_line) {
    static const bool stats_on = EnvOn("SHADGT_SEEN_STATS") || SeenPlanMode() == 4;
    static const u32 ab_seconds = [] {
        const char* value = std::getenv("SHADGT_SEEN_AB");
        return value ? u32(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    if (!stats_on && ab_seconds == 0) return;
    const auto now = t.coarse_now;
    const double seconds = std::chrono::duration<double>(now - t.window_start).count();
    const double window = ab_seconds ? double(ab_seconds) : 5.0;
    if (!force_line && seconds < window) return;
    const u32 frames_now = DebugState.GetFrameNum();
    const u32 frames = frames_now - t.window_frames_start;
    const auto& s = t.stats;
    const u64 gc_ticks = s.hit_ticks + s.miss_ticks;
    const double ticks_per_us = SeenTicksPerUs();
    const double per_frame = frames ? 1.0 / frames : 0.0;
    const u64 misses = s.draws - s.hits;
    std::string refused;
    for (u32 i = 0; i < Refuses; ++i) {
        refused += fmt::format(" {} {:.0f}", SeenRefuseNames[i], s.refused[i] * per_frame);
    }
    std::string reasons;
    for (u32 i = 0; i < SeenReasons; ++i) {
        reasons += fmt::format(" {} {:.0f}", SeenReasonNames[i], s.misses[i] * per_frame);
    }
    // Two lines, the numbers first (log readers cut long lines).
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-080: seen phase {} ({}) {:.2f} ms a frame, {} frames; a frame: draws "
                "{:.0f} hits {:.0f}; check {:.2f} us a hit, full {:.2f} us a miss, select {:.2f} ms; "
                "recorded {:.0f} not {:.0f} rehash {:.0f}; verified {} failed {} flat {}",
                t.phase_index,
                AreasAb() ? AreasName() :
                LeanAb() ? LeanName() :
                RangeAb() ? (Native::g_range_verify.load() ? "range verify"
                             : Native::RangeMemosOn() ? "range on" : "range off") :
                TablesAb() ? (Native::g_direct_tables_verify.load() ? "tables verify"
                              : Native::DirectTablesOn() ? "tables direct" : "tables by writes") :
                SlotsAb() ? (Native::g_direct_tables_verify.load() ? "slots verify"
                             : Native::KeepSlotsOn() ? "slots kept" : "slots all again") :
                SetsAb() ? (Native::g_picture_sets_verify.load() ? "sets verify"
                            : Native::PictureSetsOn() ? "sets on" : "sets off") :
                SetupAb() ? SetupName() :
                RetainedAb() ? (t.retained_verify ? "retained verify" : t.retained_phase ? "retained on" : "retained off")
                             : t.verify_phase ? "verify" : t.phase_on ? "on" : "off",
                frames ? seconds * 1000.0 / frames : 0.0, frames, s.draws * per_frame,
                s.hits * per_frame, s.hits ? s.hit_ticks / ticks_per_us / s.hits : 0.0,
                misses ? s.miss_ticks / ticks_per_us / misses : 0.0,
                gc_ticks / ticks_per_us / 1000.0 * per_frame,
                s.recorded * per_frame, s.not_recorded * per_frame, s.rehashes * per_frame,
                s.verified, s.verify_failed, s.verify_flat);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-080: seen phase {} why, a frame: misses {}; not recorded {}; not own infos "
                "{:.0f}",
                t.phase_index, reasons.empty() ? "" : reasons.substr(1),
                refused.empty() ? "" : refused.substr(1), s.not_canonical * per_frame);
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-080: seen phase {} more, a frame: stand-in tags {:.0f}; excluded quad {:.0f} "
                "hull {:.0f} not plain {:.0f}; verify other program copy {}, another variant that fits too {}",
                t.phase_index, s.stand_in * per_frame, s.excluded[0] * per_frame,
                s.excluded[1] * per_frame, s.excluded[2] * per_frame, s.verify_copy, s.verify_other);
    MemoLine(t.phase_index, frames, ticks_per_us); // FEAT-SGT-084
    t.stats = {};
    t.window_start = now;
    t.window_frames_start = frames_now;
    if (ab_seconds) {
        ++t.phase_index;
        // A cycle of five: off, on, off, on, verify, repeated for the whole run.
        const u32 in_cycle = t.phase_index % 5;
        t.phase_on = in_cycle == 1 || in_cycle == 3 || in_cycle == 4;
        t.verify_phase = in_cycle == 4;
        if (AreasAb()) { // FEAT-SGT-091
            AreasPhase(in_cycle);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (LeanAb()) { // PERF-SGT-472
            SetLeanPhase(in_cycle);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (RetainedAb()) { // FEAT-SGT-083
            t.retained_phase = t.phase_on;
            t.retained_verify = t.verify_phase;
            t.phase_on = true;
            t.verify_phase = false;
        } else if (RangeAb()) { // FEAT-SGT-084
            Native::g_range_memos.store(t.phase_on, std::memory_order_relaxed);
            Native::g_range_verify.store(t.verify_phase, std::memory_order_relaxed);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (TablesAb()) { // FEAT-SGT-085
            Native::g_direct_tables.store(t.phase_on, std::memory_order_relaxed);
            Native::g_direct_tables_verify.store(t.verify_phase, std::memory_order_relaxed);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (SlotsAb()) { // FEAT-SGT-086
            Native::g_keep_slots.store(t.phase_on, std::memory_order_relaxed);
            Native::g_direct_tables_verify.store(t.verify_phase, std::memory_order_relaxed);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (SetsAb()) { // FEAT-SGT-087
            Native::g_picture_sets.store(t.phase_on, std::memory_order_relaxed);
            Native::g_picture_sets_verify.store(t.verify_phase, std::memory_order_relaxed);
            t.phase_on = true;
            t.verify_phase = false;
        } else if (SetupAb()) { // FEAT-SGT-088
            SetupPhase(in_cycle);
            t.phase_on = true;
            t.verify_phase = false;
        }
    }
}

void Rasterizer::SeenTick(SeenTable& t) {
    using namespace std::chrono;
    pipeline_cache.SeenHousekeeping(t.hits_unscanned);
    t.hits_unscanned = 0;
    t.draws_since_tick = 0;
    t.coarse_now = steady_clock::now();
    SeenWindow(t, false);
    if (t.coarse_now - t.last_sweep < seconds{2}) return;
    t.last_sweep = t.coarse_now;
    // Records nobody hit for about ten seconds let their pipelines go.
    const u64 tsc = __rdtsc();
    static const u64 stale_ticks = [] {
        const u64 tsc0 = __rdtsc();
        std::this_thread::sleep_for(milliseconds{10});
        return (__rdtsc() - tsc0) * 1000; // ten seconds
    }();
    for (u32 b = 0; t.used && b < SeenBuckets; ++b) {
        for (u32 w = 0; w < SeenWays; ++w) {
            auto& rec = t.records[b * SeenWays + w];
            if (t.buckets[b].tag[w] != 0 && tsc - rec.last_use > stale_ticks) {
                t.buckets[b].tag[w] = 0;
                rec.keepalive.reset();
                rec.pipeline = nullptr;
            }
        }
    }
    // The infos the live records read stay pinned in the cache (retention keeps them); the
    // dropped records' infos are let go.
    std::vector<const Shader::Info*> pins;
    for (u32 b = 0; t.used && b < SeenBuckets; ++b) {
        for (u32 w = 0; w < SeenWays; ++w) {
            if (t.buckets[b].tag[w] == 0) continue;
            const auto& rec = t.records[b * SeenWays + w];
            pins.insert(pins.end(), rec.infos.begin(), rec.infos.begin() + rec.num_stages);
        }
    }
    pipeline_cache.SeenRepin(std::move(pins));
}

Rasterizer::SeenTable& Rasterizer::MadeSeenTable() {
    if (!seen_table) {
        // Lives as long as the rasterizer (the process): it holds pipeline keepalives, which the
        // pipeline cache's own teardown never waits for.
        seen_table = new SeenTable{};
        if (std::getenv("SHADGT_SEEN_AB")) {
            // FEAT-SGT-083: seen-select stays on
            seen_table->phase_on =
                RetainedAb() || RangeAb() || TablesAb() || SlotsAb() || SetsAb() || SetupAb() ||
                AreasAb() || LeanAb();
            seen_table->retained_phase = !RetainedAb();
            if (AreasAb()) AreasPhase(0);
            else if (LeanAb()) SetLeanPhase(0);
            else if (RangeAb()) Native::g_range_memos.store(false, std::memory_order_relaxed); // phase 0: off
            else if (TablesAb() && !RetainedAb()) Native::g_direct_tables.store(false, std::memory_order_relaxed);
            else if (SlotsAb() && !RetainedAb()) Native::g_keep_slots.store(false, std::memory_order_relaxed);
            else if (SetsAb() && !RetainedAb()) Native::g_picture_sets.store(false, std::memory_order_relaxed);
            else if (SetupAb() && !RetainedAb()) SetupPhase(0);
        }
    }
    return *seen_table;
}

// PERF-SGT-484, 485.
u32 Rasterizer::SeenPlanMode() {
    static const u32 mode = [] {
        const char* value = std::getenv("SHADGT_SEEN_PLAN");
        if (!SeenSelectOn() || std::getenv("SHADGT_SEEN_AB")) return 0u; // (that one has phases of its own)
        if (const char* select = std::getenv("SHADGT_SEEN_SELECT"); select && select[0] == '2') {
            return 4u; // seen-select itself on and off in turns
        }
        return value && (value[0] == '0' || value[0] == '2' || value[0] == '3') ? u32(value[0] - '0') : 1u;
    }();
    return mode;
}

u32 Rasterizer::SeenPlanParts() {
    static const u32 parts = [] {
        const char* value = std::getenv("SHADGT_SEEN_PLAN_PARTS");
        return value && *value ? u32(std::strtoul(value, nullptr, 10)) & AmdGpu::LeanAll : u32(AmdGpu::LeanAll);
    }();
    return parts;
}

Rasterizer::SeenPlanStats Rasterizer::TakeSeenPlanStats() {
    if (!seen_table) return {};
    auto& t = *seen_table;
    SeenPlanStats stats = std::exchange(t.plan_stats, SeenPlanStats{});
    stats.plans = t.plans.Made();
    stats.plan_bytes = t.plans.bytes;
    stats.stages = t.plans.stages;
    stats.unplanned = t.plans.unplanned;
    stats.odd = t.plans.odd;
    static_assert(std::tuple_size_v<decltype(stats.odd_kinds)> == StagePlan::OddKinds);
    stats.odd_kinds = t.plans.odd_kinds;
    stats.ticks_per_us = SeenTicksPerUs();
    return stats;
}

Rasterizer::SelectedPipelinePtr Rasterizer::SelectSeenAhead(u64 tag, AmdGpu::SeenRegs& written) {
    auto& t = MadeSeenTable();
    if (const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire); unmaps != t.fetch_unmaps) {
        t.fetch_layouts.clear();
        t.fetch_unmaps = unmaps;
    }
    // A stage's fetch layout: its translated one, else the one parsed for its fetch shader's
    // address (when a selection was stored with it).
    const auto fetch_of = [&](const Shader::Info& info,
                              std::span<const u32> user_data) -> const Shader::Gcn::FetchShaderData* {
        if (!info.has_fetch_shader) return nullptr;
        if (const auto* own = info.translated_fetch_shader.get()) return own;
        const auto it = t.fetch_layouts.find(FetchAddress(info, user_data));
        return it != t.fetch_layouts.end() ? &it->second : nullptr;
    };
    static const bool stats_on = EnvOn("SHADGT_SEEN_STATS") || std::getenv("SHADGT_SEEN_AB") || SeenPlanMode() >= 2;
    static const bool verify_env = EnvOn("SHADGT_SEEN_VERIFY");
    // (In turns, one draw of 256 is selected in full as well, and compared.)
    static const bool verify_some = SeenPlanMode() == 4;
    const bool verify = verify_env || t.verify_phase || (verify_some && (++t.verify_turn & 255) == 0);
    const u64 start = stats_on ? __rdtsc() : 0;
    const auto& regs = liverpool->DrawRegs();
    const auto miss = [&](SeenReason reason) {
        ++t.stats.misses[reason];
        return reason;
    };
    if (++t.draws_since_tick >= 64) SeenTick(t);
    if (stats_on) ++t.stats.draws;
    if (!t.phase_on || written.off) {
        auto full = SelectPipelineAhead();
        if (stats_on) t.stats.miss_ticks += __rdtsc() - start;
        return full;
    }
    // An untagged draw (from a call site without an identity stub) gets a stand-in tag: the last
    // tagged draw's tag and how many draws came after it. Stable while the game's draw order is;
    // a wrong one only misses (the record still checks state, programs and inputs).
    // SHADGT_SEEN_STAND_IN=0: untagged draws take the full selection, as before.
    static constinit Common::ReadOnce<bool> stand_in_once;
    const bool stand_in = stand_in_once([] {
        const char* v = std::getenv("SHADGT_SEEN_STAND_IN");
        return !(v && v[0] == '0');
    });
    // PERF-GTS-534: where the game has no markers at all (GT Sport; an update of GT7 whose draw calls are others), such a count
    // never comes back, and a draw is known by what it draws. SHADGT_SEEN_CONTENT=1: every draw without a marker,
    // 0: none.
    static constinit Common::ReadOnce<bool> by_content_once;
    const bool by_content = by_content_once([] {
        const char* v = std::getenv("SHADGT_SEEN_CONTENT");
        return v && *v ? v[0] == '1' : !DrawIdentity::Installed();
    });
    if (tag != 0) {
        t.last_tag = tag;
        t.since_tag = 0;
    } else if (by_content) {
        tag = t.ordinals.TagOf(DrawnThing(regs), written.frame);
        if (stats_on) ++t.stats.stand_in;
    } else if (stand_in) {
        tag = 0xFull << 44 | (Mix(t.last_tag, ++t.since_tag) & ((1ull << 44) - 1)) | 1;
        if (stats_on) ++t.stats.stand_in;
    }
    // SHADGT_SEEN_HULL=0: tessellated draws take the full selection, as before.
    static constinit Common::ReadOnce<bool> seen_hull_once;
    const bool seen_hull = seen_hull_once([] {
        const char* v = std::getenv("SHADGT_SEEN_HULL");
        return !(v && v[0] == '0');
    });
    const bool quad = regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
    const bool hull = !quad && regs.stage_enable.hs_en && !seen_hull;
    if (tag == 0 || quad || hull || !SeenPlainDraw(regs)) {
        if (tag != 0 && stats_on) ++t.stats.excluded[quad ? 0 : hull ? 1 : 2];
        miss(tag == 0 ? SeenUntagged : SeenExcluded);
        auto full = SelectPipelineAhead();
        if (stats_on) t.stats.miss_ticks += __rdtsc() - start;
        return full;
    }
    // SHADGT_SEEN_REHASH=1: the registers are hashed at every draw (to time it, or to rule out a
    // register write that bypassed MarkRegs).
    static constinit Common::ReadOnce<bool> always_rehash_once;
    const bool always_rehash = always_rehash_once([&] { return EnvOn("SHADGT_SEEN_REHASH"); });
    // PERF-SGT-485: by the blocks written, or all of them hashed: two numbers for the same registers.
    const std::span<const u32> all_regs{regs.reg_array.data(), regs.reg_array.size()};
#ifdef RYTY_GPU
    // (What else chooses a pipeline, read once: both numbers of a draw have the same.)
    const u64 other_state = u64(Ryty::g_hdr_output.load(std::memory_order_relaxed)) |
                            u64(Ryty::g_ui_layer_ready.load(std::memory_order_relaxed)) << 1 |
                            u64(RytyGhost::ShouldSmooth(regs)) << 2;
#endif
    const auto state_by = [&](bool blocks) {
        u64 state;
        if (blocks) {
            const u64 marks = std::exchange(written.blocks, u64{0});
            state = t.blocks.Update(all_regs, always_rehash ? ~u64{0} : marks);
        } else {
            if (written.written || !t.state_valid || always_rehash) {
                t.state = AmdGpu::ReadAheadStates::PipelineStateHash(all_regs);
                t.state_valid = true;
                written.written = false;
                ++t.stats.rehashes;
            }
            state = t.state;
        }
#ifdef RYTY_GPU
        state = Mix(state, other_state);
#endif
        return state;
    };
    const bool lean_blocks = (written.lean & AmdGpu::LeanBlocks) != 0;
    const bool lean_tables = (written.lean & AmdGpu::LeanTables) != 0 && !Native::KeepPixelOn();
    static constinit Common::ReadOnce<bool> both_states_once;
    const bool both_states =
        both_states_once([] { return SeenPlanMode() == 2 && (SeenPlanParts() & AmdGpu::LeanBlocks) != 0; });
    const u64 state = state_by(lean_blocks);
    const u64 epoch = pipeline_cache.SelectionEpoch() << 32 ^
                      g_guest_unmaps.load(std::memory_order_acquire);
    const u32 b = u32((tag * 0x9E3779B97F4A7C15ull) >> 51) & (SeenBuckets - 1);
    auto& bucket = t.buckets[b];
    auto& states = both_states && lean_blocks ? bucket.block_state : bucket.state;

    auto snapshot = selected_recycler.Take();
    if (!snapshot) snapshot = std::make_unique<SelectedPipeline>();
    SelectedPipeline& selected = *snapshot;
    SeenReason reason = SeenNewTag;
    // A record in full: this draw's user data and flattened user data, through the recorded stages' walkers,
    // and whether what they read is what the record was made with (else `reason` says why not).
    const auto holds_in_full = [&](const SeenRecord& rec) {
        for (auto& stage : selected.stages) {
            stage.present = false;
            stage.seed.reset();
            stage.contents = {}; // PERF-SGT-490
        }
        selected.vertices.number = 0;
        SeenParts parts{};
        for (u32 i = 0; i < rec.num_stages; ++i) {
            const Shader::Info& info = *rec.infos[i];
            const auto* pgm = regs.ProgramForStage(rec.hw[i]);
            if (!pgm || pgm->Address<VAddr>() != rec.pgm[i]) {
                reason = SeenProgram;
                return false;
            }
            auto& out = selected.stages[rec.sw[i]];
            out.present = true;
            out.pgm_base = rec.pgm_base[i]; // (the info's own is written by every lookup, under its lock)
            out.num_user_data = static_cast<u32>(info.user_data.size());
            std::copy_n(pgm->user_data.begin(), out.num_user_data, out.user_data.begin());
            const size_t flat_dw = info.srt_info.flattened_bufsize_dw;
            if (flat_dw < out.num_user_data) {
                reason = SeenUnkeyable;
                return false;
            }
            out.flattened.resize(flat_dw);
            // FEAT-SGT-094: the program and registers of the last pixel stage: its words first (some of
            // them no walker writes), then what they are now.
            auto& pixel = t.pixel;
            const bool is_pixel = rec.sw[i] == u8(Shader::SwStage::Fragment) && Native::KeepPixelOn();
            const bool as_last = is_pixel && pixel.run != 0 && pixel.info == &info &&
                                 pixel.identity == info.identity &&
                                 pixel.num_user_data == out.num_user_data &&
                                 pixel.flattened.size() == flat_dw &&
                                 std::equal(out.user_data.begin(),
                                            out.user_data.begin() + out.num_user_data,
                                            pixel.user_data.begin());
            if (as_last) std::memcpy(out.flattened.data(), pixel.flattened.data(), flat_dw * 4);
            out.run = 0;
            out.same_run = false;
            std::memcpy(out.flattened.data(), out.user_data.data(), out.num_user_data * 4);
            if (info.srt_info.walker_func) {
                static thread_local std::vector<u64> sources;
                sources.assign(flat_dw, 0);
                info.srt_info.walker_func(out.user_data.data(), out.flattened.data(),
                                          sources.data());
                if (sources[Shader::SrtWalkerGuardEmptied] != 0) {
                    reason = SeenGuard;
                    return false;
                }
            }
            if (is_pixel) {
                out.same_run = as_last && out.flattened == pixel.flattened;
                if (!out.same_run) {
                    pixel.info = &info;
                    pixel.identity = info.identity;
                    pixel.num_user_data = out.num_user_data;
                    pixel.user_data = out.user_data;
                    pixel.flattened = out.flattened;
                    pixel.run = ++t.pixel_runs;
                }
                out.run = pixel.run;
            }
            const std::span<const u32> ud{out.user_data.data(), out.num_user_data};
            if (StageInputs(parts, rec.sw[i], info, rec.pgm_base[i], out.flattened, ud, fetch_of(info, ud)) != KeyOk) {
                reason = SeenUnkeyable;
                return false;
            }
        }
        if (FoldParts(rec.pipeline, parts) == rec.inputs) return true;
        reason = SeenInIdentity;
        for (u32 part = 0; part < Parts; ++part) {
            if (parts[part] != rec.parts[part]) {
                reason = SeenReason(SeenInIdentity + part);
                break;
            }
        }
        return false;
    };
    // PERF-SGT-484: the tag's records by their stages' plans. The key a record last held with: a hit. Any
    // other answer is none: the full checks below decide.
    u32 plan_way = SeenWays, unlike = 0, stale = 0;
    std::array<u64, SeenWays> plan_keys;
    for (u32 w = 0; lean_tables && w < SeenWays; ++w) {
        if (bucket.tag[w] != tag || states[w] != state) continue;
        auto& rec = t.records[b * SeenWays + w];
        if (rec.epoch != epoch || !rec.planned) continue;
        const PlanAnswer answer =
            CheckByPlans(rec, regs, selected, plan_keys[w], (written.lean & AmdGpu::LeanNumbers) != 0);
        if (answer == PlanAnswer::Same) {
            plan_way = w;
            break;
        }
        unlike |= u32(answer == PlanAnswer::Unlike) << w;
        stale |= u32(answer == PlanAnswer::Stale) << w; // a walker was patched since: made again below
        if (answer == PlanAnswer::Unreadable) {
            rec.planned = false; // until a new record takes its place
            ++t.plan_stats.given_up;
            ++t.plan_stats.faults;
        }
    }
    static constinit Common::ReadOnce<bool> check_all_once;
    const bool checked = plan_way != SeenWays &&
                         (check_all_once([] { return EnvOn("SHADGT_SEEN_PLAN_VERIFY"); }) ||
                          (g_check_lookups && (++t.plan_hits & 255) == 0));
    for (u32 w = plan_way != SeenWays ? plan_way : 0; w < SeenWays; ++w) {
        if (bucket.tag[w] != tag) continue;
        if (states[w] != state) {
            if (reason == SeenNewTag) reason = SeenState;
            continue;
        }
        auto& rec = t.records[b * SeenWays + w];
        if (rec.epoch != epoch) {
            reason = SeenEpoch;
            continue;
        }
        const bool by_plans = w == plan_way;
        if (by_plans && !checked) {
            rec.plan_strikes = 0;
        } else if (by_plans) { // a hit by the plans, looked at in full as well: it must be one there too
            for (u32 i = 0; i < rec.num_stages; ++i) t.plan_words[i] = selected.stages[rec.sw[i]].flattened;
            ++t.plan_stats.checked;
            if (!holds_in_full(rec)) {
                rec.planned = false;
                static std::atomic<u32> logged{};
                if (++t.plan_stats.differed; logged.fetch_add(1) < 20) {
                    LOG_WARNING(Render_Vulkan, "PERF-SGT-484: tag {:#x} held by its stages' plans but not in full ({})",
                                tag, SeenReasonNames[reason]);
                }
                continue;
            }
            for (u32 i = 0; i < rec.num_stages; ++i) {
                const auto& now = selected.stages[rec.sw[i]].flattened;
                const auto& words = t.plan_words[i];
                constexpr size_t From = Shader::NUM_USER_DATA_REGS; // (the registers are not the plans' work)
                if (words.size() != now.size() || !std::equal(words.begin() + From, words.end(), now.begin() + From)) {
                    ++t.plan_stats.words;
                    break;
                }
            }
        } else {
            if (!holds_in_full(rec)) continue;
            if ((stale >> w & 1) != 0) {
                std::array<const Shader::Gcn::FetchShaderData*, SeenStagesMax> layouts{};
                for (u32 i = 0; i < rec.num_stages; ++i) {
                    const auto& stage = selected.stages[rec.sw[i]];
                    layouts[i] = fetch_of(*rec.infos[i], {stage.user_data.data(), stage.num_user_data});
                }
                PlanRecord(t.plans, rec, layouts, selected);
            } else if ((unlike >> w & 1) != 0) {
                // The same kinds of descriptors in other words: what it holds with from now on, if they are still
                // the words the plans saw (a transfer may write them between the two looks).
                if (const auto again = PlanKey(rec, selected, false); again && *again == plan_keys[w]) {
                    rec.plan_key = *again;
                }
                ++t.plan_stats.unlike;
                if (++rec.plan_strikes == 8) { // words that never settle: the plans would only be read in vain
                    rec.planned = false;
                    ++t.plan_stats.given_up;
                }
            }
        }
        // Hit.
        selected.is_compute = false;
        selected.compute = nullptr;
        selected.is_quad_list = false;
        selected.indirect = false;
        selected.vertex_sgpr_offset = 0;
        selected.instance_sgpr_offset = 0;
        selected.quad_tess_pipeline = nullptr;
        selected.pipeline = rec.pipeline;
        selected.keepalive[0] = rec.keepalive;
        selected.keepalive[1].reset();
        selected.keepalive[2].reset();
        selected.seen_tag = t.retained_phase ? tag : 0; // FEAT-SGT-083
        selected.retained_verify = t.retained_verify;
        rec.last_use = __rdtsc();
        rec.pipeline->NoteRetentionUse(t.coarse_now);
        ++t.hits_unscanned;
        if (stats_on) {
            const u64 ticks = __rdtsc() - start;
            ++t.stats.hits;
            t.stats.hit_ticks += ticks;
            if (!checked) { // PERF-SGT-484
                ++t.plan_stats.hits[lean_tables];
                t.plan_stats.hit_ticks[lean_tables] += ticks;
            }
            t.plan_stats.by_plans += by_plans;
        }
        if (verify) {
            ++t.stats.verified;
            SeenCapture compared;
            compared.compare = rec.pipeline;
            auto full = SelectPipelineAhead(nullptr, false, 0, &compared);
            const bool alike = full && std::ranges::all_of(std::views::iota(0u, u32(Shader::MaxStageTypes)),
                                                  [&](u32 s) {
                                                      const auto& a = full->stages[s];
                                                      const auto& c = selected.stages[s];
                                                      return a.present == c.present &&
                                                             (!a.present || a.num_user_data == c.num_user_data);
                                                  });
            const bool same = alike && full->pipeline == selected.pipeline;
            // Two variants of a shader can fit a draw, and the lookup takes the one it found last (which draws came
            // before decides): the record's is as good.
            const bool fits = alike && !same && compared.also_fits;
            t.stats.verify_other += fits;
            // Same pipeline and stages, but another copy of a stage's program (the full path
            // binds whichever copy its lookup matched): counted apart from real failures.
            if (same) {
                for (u32 s = 0; s < Shader::MaxStageTypes; ++s) {
                    if (full->stages[s].present && full->stages[s].pgm_base != selected.stages[s].pgm_base) {
                        ++t.stats.verify_copy;
                        break;
                    }
                }
            }
            // The flattened user data the recorder binds from (its words past what the walker
            // writes keep earlier draws' values on both sides, so this can differ harmlessly).
            if (same) {
                for (u32 s = 0; s < Shader::MaxStageTypes; ++s) {
                    if (full->stages[s].present &&
                        full->stages[s].flattened != selected.stages[s].flattened) {
                        ++t.stats.verify_flat;
                        break;
                    }
                }
            }
            if (!same && !fits) {
                static std::atomic<u32> logged{};
                if (++t.stats.verify_failed, logged.fetch_add(1) < 20) {
                    LOG_WARNING(Render_Vulkan,
                                "FEAT-SGT-080: seen select verify: tag {:#x} chose {} but the full "
                                "selection chose {}",
                                tag, fmt::ptr(selected.pipeline),
                                fmt::ptr(full ? full->pipeline : nullptr));
                }
            }
            RecycleSelectedPipeline(std::move(snapshot));
            if (full) full->seen_tag = t.retained_phase ? tag : 0; // FEAT-SGT-083
            return full;
        }
        return snapshot;
    }
    miss(reason);
    RecycleSelectedPipeline(std::move(snapshot));

    // Miss: the full selection, then its record.
    // What the lookup matched is taken under its lock; read after it, it could be that of a lookup of the
    // recorder's, and this draw's record would have read its descriptors by another shader's layout.
    SeenCapture capture;
    auto full = SelectPipelineAhead(nullptr, false, 0, &capture);
    const auto record = [&]() -> SeenRefuse {
        if (!full || !full->pipeline || !capture.taken) return RefuseNoPipeline;
        if (full->is_quad_list) return RefuseQuad;
        if (capture.legacy) return RefuseLegacy;
        // The infos this draw's lookup matched (what its flattened user data came from). A
        // pipeline's own infos are those of the draw that installed it; later draws with the same
        // key can match other infos of the same translations.
        const auto& canonical = full->pipeline->CanonicalStages();
        SeenRecord rec{};
        bool not_canonical = false;
        for (u32 sw = 0; sw < Shader::MaxStageTypes; ++sw) {
            const Shader::Info* info = capture.infos[sw];
            const Shader::Info* own = sw < canonical.size() ? canonical[sw] : nullptr;
            if (bool(info) != full->stages[sw].present || bool(info) != bool(own)) {
                return RefusePresent;
            }
            if (!info) continue;
            not_canonical |= info != own;
            if (rec.num_stages == SeenStagesMax) return RefuseStages;
#ifdef RYTY_GPU
            if (info->pgm_hash == 0x0c4fac70 && Common::IsGt7()) return RefuseGuarded; // FIX-GT7-295
#endif
            const auto& stage = full->stages[sw];
            rec.infos[rec.num_stages] = info;
            rec.hw[rec.num_stages] = u8(info->hw_stage);
            const auto* own_pgm = regs.ProgramForStage(u8(info->hw_stage));
            if (!own_pgm) return RefusePresent;
            rec.pgm[rec.num_stages] = own_pgm->Address<VAddr>();
            rec.pgm_base[rec.num_stages] = stage.pgm_base;
            rec.sw[rec.num_stages] = u8(sw);
            ++rec.num_stages;
        }
        if (rec.num_stages == 0) return RefuseNoStages;
        if (!full->keepalive[0]) return RefuseKeepalive;
        // PERF-SGT-484: the plans' key before the full one and after it: the same, or it is not kept (what lies in
        // guest memory may change between).
        std::optional<u64> plan_key;
        if (SeenPlanMode() != 0 && (SeenPlanParts() & AmdGpu::LeanTables)) {
            std::array<const Shader::Gcn::FetchShaderData*, SeenStagesMax> layouts{};
            for (u32 i = 0; i < rec.num_stages; ++i) layouts[i] = capture.fetch[rec.sw[i]].get();
            PlanRecord(t.plans, rec, layouts, *full);
            if (rec.planned) plan_key = PlanKey(rec, *full, false);
        }
        SeenParts parts{};
        for (u32 i = 0; i < rec.num_stages; ++i) {
            const u32 sw = rec.sw[i];
            const Shader::Info& info = *rec.infos[i];
            const auto& stage = full->stages[sw];
            const std::span<const u32> ud{stage.user_data.data(), stage.num_user_data};
            const auto& fetch = capture.fetch[sw];
            if (const u32 key = StageInputs(parts, sw, info, stage.pgm_base, stage.flattened, ud, fetch.get());
                key != KeyOk) {
                return SeenRefuse(RefuseNoLayout + key - KeyNoLayout);
            }
            if (fetch && !info.translated_fetch_shader) t.fetch_layouts.try_emplace(FetchAddress(info, ud), *fetch);
        }
        if (plan_key && PlanKey(rec, *full, false) == plan_key) rec.plan_key = *plan_key;
        const u64 inputs = FoldParts(full->pipeline, parts);
        rec.inputs = inputs;
        rec.parts = parts;
        rec.epoch = epoch;
        rec.last_use = __rdtsc();
        rec.pipeline = full->pipeline;
        rec.keepalive = full->keepalive[0];
        // (Pinned with the capture: retention does not drop an info a record reads.)
        // The same tag, state and inputs again, else a free way, else the least recently hit.
        u32 way = SeenWays;
        for (u32 w = 0; w < SeenWays && way == SeenWays; ++w) {
            if (bucket.tag[w] == tag && states[w] == state &&
                t.records[b * SeenWays + w].inputs == inputs) {
                way = w;
            }
        }
        for (u32 w = 0; w < SeenWays && way == SeenWays; ++w) {
            if (bucket.tag[w] == 0) way = w;
        }
        if (way == SeenWays) {
            way = 0;
            for (u32 w = 1; w < SeenWays; ++w) {
                if (t.records[b * SeenWays + w].last_use < t.records[b * SeenWays + way].last_use) {
                    way = w;
                }
            }
        }
        bucket.tag[way] = tag;
        states[way] = state;
        if (both_states) (lean_blocks ? bucket.state : bucket.block_state)[way] = state_by(!lean_blocks);
        t.records[b * SeenWays + way] = std::move(rec);
        t.used = true;
        if (not_canonical) ++t.stats.not_canonical;
        return Refuses;
    };
    if (const SeenRefuse refused = record(); refused == Refuses) {
        ++t.stats.recorded;
    } else {
        ++t.stats.not_recorded;
        ++t.stats.refused[refused];
    }
    if (full) full->seen_tag = t.retained_phase ? tag : 0; // FEAT-SGT-083
    if (stats_on) t.stats.miss_ticks += __rdtsc() - start;
    return full;
}

namespace {
/// The fetch layout of the info's fetch shader, parsed once a thread for each address and dropped at
/// unmaps (see SeenTable::fetch_layouts). Under the lookup lock: the info has this draw's user data.
std::shared_ptr<const Shader::Gcn::FetchShaderData> ParsedFetchLayout(const Shader::Info& info) {
    static thread_local tsl::robin_map<u64, std::shared_ptr<const Shader::Gcn::FetchShaderData>> layouts;
    static thread_local u64 unmaps_seen = 0;
    if (const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire); unmaps != unmaps_seen) {
        layouts.clear();
        unmaps_seen = unmaps;
    }
    const u64 address = FetchAddress(info, info.user_data);
    if (address == 0) return {};
    if (const auto it = layouts.find(address); it != layouts.end()) return it->second;
    auto data = std::make_shared<Shader::Gcn::FetchShaderData>();
    try {
        Common::RecoverableScope recoverable;
        if (!Shader::Gcn::ParseFetchShader(info, *data)) return {};
    } catch (const Common::RecoverableFailure&) {
        return {};
    }
    return layouts.emplace(address, std::move(data)).first->second;
}

} // namespace

// Under the lookup lock, right after a lookup: the infos it matched, before another thread's lookup.
void Rasterizer::TakeSeenCapture(SeenCapture& capture) {
    const auto& infos = pipeline_cache.SelectedInfos();
    boost::container::static_vector<const Shader::Info*, Shader::MaxStageTypes> pins;
    capture.legacy = pipeline_cache.LastKeyUsedLegacy();
    for (u32 sw = 0; sw < Shader::MaxStageTypes; ++sw) {
        const Shader::Info* info = sw < infos.size() ? infos[sw] : nullptr;
        capture.infos[sw] = info;
        capture.fetch[sw].reset();
        if (!info) continue;
        pins.push_back(info);
        if (!info->has_fetch_shader) continue;
        capture.fetch[sw] =
            info->translated_fetch_shader ? info->translated_fetch_shader : ParsedFetchLayout(*info);
    }
    pipeline_cache.SeenPinHeld(std::span<const Shader::Info* const>{pins.data(), pins.size()});
    capture.taken = true;
}

} // namespace Vulkan
