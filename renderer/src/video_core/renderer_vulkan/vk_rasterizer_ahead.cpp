// REFACTOR-SGT-308: Rasterizer's draw filtering, read-ahead pipeline selection and buffer planning, moved from vk_rasterizer.cpp.
#include <chrono>
#include <map>
#include <string>

#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_internal.h"

namespace Vulkan {

namespace {


struct SelectingAhead {
    const bool before = std::exchange(t_selecting_ahead, true);
    ~SelectingAhead() {
        t_selecting_ahead = before;
    }
};
/// What FilterDraw does with a draw instead of drawing it, decided from the registers alone
/// (PERF-047: the command thread selects pipelines only for draws that are drawn).
enum class DrawFilter { Draw, EliminateFastClear, FmaskDecompress, Resolve, NoPrimitive, Copy };

DrawFilter ClassifyDraw(const AmdGpu::Regs& regs, bool& depth_copy, bool& stencil_copy) {
    depth_copy = false;
    stencil_copy = false;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        return DrawFilter::EliminateFastClear;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        return DrawFilter::FmaskDecompress;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        return DrawFilter::Resolve;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return DrawFilter::NoPrimitive;
    }
    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        return DrawFilter::Copy;
    }
    return DrawFilter::Draw;
}
} // namespace


// FEAT-SGT-080: a draw FilterDraw would draw (no clear, decompress, resolve or copy).
bool SeenPlainDraw(const AmdGpu::Regs& regs) {
    bool depth_copy;
    bool stencil_copy;
    return ClassifyDraw(regs, depth_copy, stencil_copy) == DrawFilter::Draw;
}

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->DrawRegs();
    bool depth_copy;
    bool stencil_copy;
    switch (ClassifyDraw(regs, depth_copy, stencil_copy)) {
    case DrawFilter::EliminateFastClear:
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    case DrawFilter::FmaskDecompress:
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    case DrawFilter::Resolve:
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    case DrawFilter::NoPrimitive:
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    case DrawFilter::Copy:
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    case DrawFilter::Draw:
        break;
    }
    return true;
}

bool Rasterizer::SelectsPipelinesAhead() const {
#ifdef RYTY_GPU
    // Thumbnail dependencies must stop the recorder at the actual draw, with
    // its guest-clock hold, rather than compile ahead of its queued resources.
    // PERF-GTS-488: only where the game's menu captures are hooked (GT Sport's icon captures).
    // A game without them (GT7: the hooks match GT Sport's code only) has no such dependency
    // and selects ahead at its menus too, as shadgt7 always did.
    if (!RytyGtsInRace() && RytyGtsMenuCaptureAvailable()) return false;
#endif
    // PERF-047: -DisablePerf 59 selects every pipeline on the recorder thread as before.
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([&] { return Common::PerfFeatureEnabled(59); });
    return enabled && liverpool->Pipelined();
}

void Rasterizer::SeedStage(SelectedStage& selected, const Shader::Info* info) {
    // FIX-077: the recorder's ShadowOf copied a new info under the lookup lock, which the
    // command thread holds while it builds pipelines or waits for one; the recorder sat in the
    // lock (most of its time in GT Sport's hitches) with earlier draws still to record.
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([&] { return Common::PerfFeatureEnabled(101); });
    if (!enabled) {
        return;
    }
    auto& seeded = seeded_infos[info];
    if (seeded != info->identity) {
        seeded = info->identity;
        selected.seed = std::make_shared<const Shader::Info>(*info);
    }
}

void Rasterizer::CopySelectedStages(std::array<SelectedStage, Shader::MaxStageTypes>& out) {
    const auto& infos = pipeline_cache.SelectedInfos();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        auto& selected = out[stage];
        const Shader::Info* info = stage < infos.size() ? infos[stage] : nullptr;
        selected.present = info != nullptr;
        selected.seed.reset();
        selected.run = 0;
        selected.same_run = false;
        selected.contents = {}; // PERF-SGT-490
        if (!info) {
            continue;
        }
        SeedStage(selected, info);
        selected.pgm_base = info->pgm_base;
        selected.num_user_data = static_cast<u32>(info->user_data.size());
        ASSERT(selected.num_user_data <= selected.user_data.size());
        std::ranges::copy(info->user_data, selected.user_data.begin());
        selected.flattened = info->flattened_ud_buf;
#ifndef NDEBUG
        if (GeometryTrace::current) GeometryTrace::Record("stage_cpu_flat", GeometryTrace::current,
            stage, info->pgm_hash, selected.flattened.size(), GeometryTrace::Hash(selected.flattened));
#endif
    }
}

static Rasterizer::RepeatRules MakeRepeatRules(const Shader::Info& info, const GraphicsPipeline& pipeline) {
    Rasterizer::RepeatRules rules{.identity = info.identity};
    rules.same.assign(info.flattened_ud_buf.size(), 0);
    rules.tables.assign(info.flattened_ud_buf.size(), 0);
    rules.pictures.assign(info.flattened_ud_buf.size(), 0);
    rules.bases.assign(info.flattened_ud_buf.size(), 0);
    bool table = false;
    const auto mark = [&](const auto& fetch, u32 free_low = 0, u32 free_high = 0) {
        using Fetch = std::decay_t<decltype(fetch)>;
        for (u32 i = 0; i < Fetch::N; ++i) {
            u32 at;
            if (fetch.summary == Fetch::Summary::SingleLoad) {
                at = fetch.offsets[0] + i;
            } else if (fetch.summary == Fetch::Summary::Invalid || !((fetch.load_mask >> i) & 1)) {
                continue;
            } else {
                at = fetch.offsets[i];
            }
            const u32 bits = ~(i == 0 ? free_low : i == 1 ? free_high : 0u);
            if (at < rules.same.size()) {
                rules.same[at] |= bits;
                (table ? rules.tables : rules.pictures)[at] |= bits;
                rules.bases[at] |= ~bits;
            }
        }
        return std::pair<u16, u16>{fetch.offsets[0],
                                   fetch.summary == Fetch::Summary::SingleLoad ? fetch.offsets[0] + 1 : fetch.offsets[1]};
    };
    for (const auto& desc : info.images) mark(desc.sharp_fetch);
    for (const auto& desc : info.samplers) {
        mark(desc.sharp_fetch);
        if (desc.post_op == Shader::SharpFetchPostOp::DisableAnisoIfSingleLod) { // it reads the picture's levels
            if (const u32 at = desc.post_op_tsharp_dw3_off; at < rules.same.size()) rules.same[at] = rules.pictures[at] = ~0u;
        }
    }
    table = true;
    for (const auto& desc : info.fmasks) mark(desc.sharp_fetch);
    for (const auto& desc : info.buffers) {
        if (desc.IsSpecial()) continue;
        const auto at = mark(desc.sharp_fetch, ~0u, 0xffu); // the address: 40 bits
        using Fetch = std::decay_t<decltype(desc.sharp_fetch)>;
        const bool loaded = desc.sharp_fetch.summary == Fetch::Summary::SingleLoad ||
                            (desc.sharp_fetch.summary == Fetch::Summary::MultiLoad && (desc.sharp_fetch.load_mask & 3) == 3);
        if (loaded && at.first < rules.same.size() && at.second < rules.same.size()) rules.addresses.push_back(at);
    }
    // The vertex buffers' tables: where the same registers (the first flat words) point.
    if (info.sw_stage == Shader::SwStage::Vertex) {
        if (const auto& fetch = pipeline.GetFetchShader(); !fetch.Empty()) {
            for (const auto& attribute : fetch.attributes) {
                const bool in_registers = attribute.sgpr_base == Shader::IR::NumScalarRegs;
                const u32 at = in_registers ? attribute.dword_offset : attribute.sgpr_base;
                for (u32 i = 0; i < (in_registers ? 4u : 2u); ++i) {
                    if (at + i < rules.same.size()) rules.same[at + i] = rules.tables[at + i] = ~0u;
                }
            }
        }
    }
    return rules;
}

bool Rasterizer::RepeatSelection(SelectedPipeline& selected, bool& other_textures) {
    other_textures = false;
    bool pictures = false;
    bool vertices = false;
    bool moved = false, to_one = false, to_zero = false; // PERF-GT7-714
    const auto& regs = liverpool->DrawRegs();
    auto& last = last_selection;
    const auto& stages = last.pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        auto& out = selected.stages[stage];
        // As the program lookup does: the cache's info takes the draw's user data (under the lock).
        auto* const info = const_cast<Shader::Info*>(stages[stage]);
        out.present = info != nullptr;
        out.seed.reset();
        out.run = 0; // FEAT-SGT-094, PERF-SGT-490: SelectSeenAhead's alone
        out.same_run = false;
        out.contents = {};
        if (!info) continue;
        const auto* const program = regs.ProgramForStage(u32(info->hw_stage));
        const RepeatRules* const rules = last.rules[stage];
        if (!program || !rules || rules->identity != info->identity) return false;
        info->user_data = program->user_data;
        info->pgm_base = program->template Address<VAddr>();
        info->RefreshFlatBuf();
        refreshed[stage] = info;
        auto& flat = info->flattened_ud_buf;
        auto& before = last.flat[stage];
        if (flat.size() != before.size() || flat.size() != rules->same.size()) return false;
        u32 differs = 0, tables = 0, shown = 0, bases = 0, up = 0, down = 0;
        const bool vertex = stage == u32(Shader::SwStage::Vertex);
        for (size_t i = 0; i < flat.size(); ++i) {
            const u32 change = flat[i] ^ before[i];
            differs |= change & rules->same[i];
            tables |= change & rules->tables[i];
            shown |= change & rules->pictures[i];
            bases |= change & rules->bases[i];
            up |= u32(change == 1) & u32(flat[i] == 1);
            down |= u32(change == 1) & u32(flat[i] == 0);
        }
        moved |= bases != 0;
        to_one |= vertex && up != 0;
        to_zero |= vertex && down != 0;
        vertices |= tables != 0; // PERF-GT7-404
        pictures |= differs != 0;
        selected.other_pictures |= shown != 0; // PERF-GT7-768
        for (const auto& [low, high] : rules->addresses) {
            if (((flat[low] | (flat[high] & 0xff)) == 0) != ((before[low] | (before[high] & 0xff)) == 0)) return false;
        }
        std::ranges::copy(flat, before.begin());
        out.pgm_base = info->pgm_base;
        out.num_user_data = static_cast<u32>(info->user_data.size());
        std::ranges::copy(info->user_data, out.user_data.begin());
        out.flattened = flat;
    }
    selected.other_vertices = vertices;
    if (pictures || vertices) { // the program variant may be another one: selected in full
        other_textures = true;
        return false;
    }
    selected.other_eye = !moved && to_one && !to_zero;
    selected.pipeline = last.pipeline;
    selected.keepalive[0] = last.keepalive;
    return true;
}

// --- PERF-GT7-396: choices remembered by register state (SHADGT_VR_CHOICES=0: off) ---

static std::array<u64, 3> g_choice_misses{}; ///< DIAG-GT7-396: no such state; too old; other words

static bool RemembersChoices() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_CHOICES");
        return !(env && env[0] == '0');
    }();
    return on && Rasterizer::RepeatsDraws();
}

static Rasterizer::ChoiceRules MakeChoiceRules(const Shader::Info& info) {
    Rasterizer::ChoiceRules rules{.identity = info.identity};
    rules.flat_words = u32(info.flattened_ud_buf.size());
    std::vector<u32> same(info.flattened_ud_buf.size(), 0);
    // `bits`: what counts of each word; `zero`: the bits that count only as zero or not.
    const auto mark = [&](const auto& fetch, const auto& bits, const auto& zero) {
        using Fetch = std::decay_t<decltype(fetch)>;
        Rasterizer::ChoiceRules::Zeros zeros{};
        bool any = false, whole = true;
        std::array<int, Fetch::N> at{};
        for (u32 i = 0; i < Fetch::N; ++i) {
            at[i] = fetch.summary == Fetch::Summary::SingleLoad ? int(fetch.offsets[0] + i)
                    : fetch.summary == Fetch::Summary::Invalid || !((fetch.load_mask >> i) & 1) ? -1
                                                                                                : int(fetch.offsets[i]);
            whole &= at[i] < 0 || size_t(at[i]) < same.size(); // a word not loaded is a constant of the shader
        }
        for (u32 i = 0; i < Fetch::N; ++i) {
            if (at[i] < 0 || size_t(at[i]) >= same.size()) {
                continue;
            }
            same[at[i]] |= whole ? bits[i] : ~0u;
            if (whole && zero[i] != 0) {
                zeros.at[i] = u16(at[i]);
                zeros.bits[i] = zero[i];
                any = true;
            }
        }
        if (any) {
            rules.zeros.push_back(zeros);
        }
    };
    const auto words = [](auto sharp) {
        std::array<u32, sizeof(sharp) / 4> result;
        std::memcpy(result.data(), &sharp, sizeof(sharp));
        return result;
    };
    for (const auto& desc : info.images) {
        AmdGpu::Image bits{}, zero{};
        bits.data_format = bits.num_format = ~0ull;
        bits.dst_sel_x = bits.dst_sel_y = bits.dst_sel_z = bits.dst_sel_w = ~0ull;
        bits.type = ~0ull;
        if (desc.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
            bits.base_level = bits.last_level = ~0ull;
        }
        zero.base_address = ~0ull;
        mark(desc.sharp_fetch, words(bits), words(zero));
    }
    for (const auto& desc : info.samplers) {
        const std::array<u32, 4> bits{1u << 15 | 1u << 20, 0, 0, 0}, zero{~0u, ~0u, ~0u, ~0u};
        mark(desc.sharp_fetch, bits, zero);
    }
    for (const auto& desc : info.fmasks) {
        std::array<u32, 8> bits, zero{};
        bits.fill(~0u);
        mark(desc.sharp_fetch, bits, zero);
    }
    for (const auto& desc : info.buffers) {
        if (desc.IsSpecial()) {
            continue;
        }
        // PERF-GT7-719: what StageSpecialization::SetBufferSpec takes. The size counts only as none, bound empty or
        // neither: GT7's buffers of one shader differ in it from car to car.
        const size_t index = &desc - info.buffers.data();
        const bool strides = !info.resource_usage_known || info.buffer_stride_used[index];
        std::array<u32, 4> bits{0, strides ? 0xffff0000u : 0x80000000u, ~0u,
                                desc.is_formatted ? ~0u : ~0x7ffffu};
        const std::array<u32, 4> zero{~0u, 0xffu, 0, 0};
        using Fetch = std::decay_t<decltype(desc.sharp_fetch)>;
        std::array<u16, 3> places{};
        bool loaded = desc.sharp_fetch.summary != Fetch::Summary::Invalid;
        for (u32 i = 0; i < 3 && loaded; ++i) {
            const bool single = desc.sharp_fetch.summary == Fetch::Summary::SingleLoad;
            loaded = single || (desc.sharp_fetch.load_mask >> i & 1);
            const u32 at = loaded ? u32(single ? desc.sharp_fetch.offsets[0] + i : desc.sharp_fetch.offsets[i]) : 0u;
            loaded = loaded && at < same.size();
            places[i] = u16(at);
        }
        if (loaded) {
            bits[2] = 0;
            rules.sizes.push_back(places);
        }
        mark(desc.sharp_fetch, bits, zero);
    }
    if (info.has_fetch_shader) { // the same fetch code
        for (u32 i = 0; i < 2; ++i) {
            if (info.fetch_shader_sgpr_base + i < same.size()) {
                same[info.fetch_shader_sgpr_base + i] = ~0u;
            }
        }
    }
    for (u32 i = 0; i < same.size(); ++i) {
        if (same[i] != 0) {
            rules.same.emplace_back(i, same[i]);
        }
    }
    return rules;
}

/// What the variant takes of a vertex attribute (StageSpecialization::SetVertexAttributeSpec).
static u32 AttributeWord(const Shader::Gcn::VertexAttribute& attribute, const Shader::Info& info) {
    const auto sharp = attribute.GetSharp(info);
    if (!sharp) {
        return 0;
    }
    if (Shader::Gcn::VertexAttribute::IsGarbage(sharp)) {
        return 1;
    }
    const auto select = sharp.DstSelect();
    return 2 | u32(AmdGpu::GetNumberClass(sharp.GetNumberFmt())) << 4 | u32(select.array[0]) << 16 |
           u32(select.array[1]) << 20 | u32(select.array[2]) << 24 | u32(select.array[3]) << 28;
}

/// A hash of what the rules (and a vertex stage's attributes) take of a stage's words.
static u64 ChoiceHash(const Rasterizer::ChoiceRules& rules, const Shader::Info& info,
                      const GraphicsPipeline& pipeline) {
    const u32* const flat = info.flattened_ud_buf.data();
    u64 hash = 0, factor = 0x9E3779B97F4A7C15ull;
    const auto add = [&](u32 word) { // a sum: no step waits for the one before it
        hash += (u64{word} + 0x243F6A88ull) * factor;
        factor += 0xD1B54A32D192ED02ull * 2;
    };
    for (const auto& [at, bits] : rules.same) {
        add(flat[at] & bits);
    }
    for (const auto& zeros : rules.zeros) {
        u32 any = 0;
        for (u32 i = 0; i < 4; ++i) {
            any |= flat[zeros.at[i]] & zeros.bits[i];
        }
        add(any != 0);
    }
    for (const auto& at : rules.sizes) { // PERF-GT7-719
        const std::array<u32, 4> words{flat[at[0]], flat[at[1]], flat[at[2]], 0};
        AmdGpu::Buffer sharp;
        std::memcpy(&sharp, words.data(), sizeof(sharp));
        add(sharp.num_records == 0 ? 0 : 1 + Shader::StageSpecialization::IsBoundEmpty(sharp));
    }
    if (info.sw_stage == Shader::SwStage::Vertex) {
        for (const auto& attribute : pipeline.GetFetchShader().attributes) {
            add(AttributeWord(attribute, info));
        }
    }
    return hash ^ hash >> 32;
}

static s64 ChoiceClock() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Rasterizer::RememberedSelection(SelectedPipeline& selected, u64 state) {
    const auto found = choices.find(state);
    if (found == choices.end()) {
        ++g_choice_misses[0];
        return false;
    }
    const auto& regs = liverpool->DrawRegs();
    auto& ways = found.value();
    const s64 now = ChoiceClock();
    const u64 unmaps = g_guest_unmaps.load(std::memory_order_acquire);
    // Chosen anew now and then: the cache keeps the pipelines it is asked for.
    std::erase_if(ways, [&](const Choice& choice) { return now - choice.made > 2000 || choice.unmaps != unmaps; });
    g_choice_misses[1] += ways.empty();
    g_choice_misses[2] += !ways.empty(); // less those that fit
    // PERF-GT7-719: the hashes of this draw's words, taken once for all the ways that share them.
    std::array<const ChoiceRules*, Shader::MaxStageTypes> hashed{};
    std::array<const GraphicsPipeline*, Shader::MaxStageTypes> hashed_for{};
    std::array<u64, Shader::MaxStageTypes> hashes{};
    const auto fits = [&](Choice& choice) {
        const auto& stages = choice.pipeline->CanonicalStages();
        for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
            auto* const info = const_cast<Shader::Info*>(stages[stage]);
            if (!info) {
                continue;
            }
            const auto* const program = regs.ProgramForStage(u32(info->hw_stage));
            const ChoiceRules* const rules = choice.rules[stage];
            if (!program || !rules || rules->identity != info->identity ||
                choice.repeat_rules[stage]->identity != info->identity) {
                return false;
            }
            if (refreshed[stage] != info) { // else RepeatSelection has read them for this very draw
                info->user_data = program->user_data;
                info->pgm_base = program->template Address<VAddr>();
                info->RefreshFlatBuf();
                refreshed[stage] = info;
            }
            if (info->flattened_ud_buf.size() != rules->flat_words) {
                return false;
            }
            const bool vertex = info->sw_stage == Shader::SwStage::Vertex; // its attributes are the pipeline's
            if (hashed[stage] != rules || (vertex && hashed_for[stage] != choice.pipeline)) {
                hashed[stage] = rules;
                hashed_for[stage] = choice.pipeline;
                hashes[stage] = ChoiceHash(*rules, *info, *choice.pipeline);
            }
            if (hashes[stage] != choice.hash[stage]) {
                return false;
            }
        }
        return true;
    };
    for (size_t way = 0; way < ways.size(); ++way) {
        if (!fits(ways[way])) {
            continue;
        }
        if (way != 0) {
            std::swap(ways[way], ways[0]);
        }
        --g_choice_misses[2];
        const Choice& choice = ways[0];
        const auto& stages = choice.pipeline->CanonicalStages();
        for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
            auto& out = selected.stages[stage];
            const Shader::Info* const info = stages[stage];
            out.present = info != nullptr;
            out.seed.reset();
            out.run = 0; // FEAT-SGT-094, PERF-SGT-490
            out.same_run = false;
            out.contents = {};
            last_selection.rules[stage] = info ? choice.repeat_rules[stage] : nullptr;
            if (!info) {
                continue;
            }
            out.pgm_base = info->pgm_base;
            out.num_user_data = static_cast<u32>(info->user_data.size());
            std::ranges::copy(info->user_data, out.user_data.begin());
            out.flattened = info->flattened_ud_buf;
            last_selection.flat[stage] = info->flattened_ud_buf;
        }
        selected.pipeline = last_selection.pipeline = choice.pipeline;
        selected.keepalive[0] = last_selection.keepalive = choice.keepalive;
        return true;
    }
    return false;
}

void Rasterizer::RememberSelection(const SelectedPipeline& selected, u64 state) {
    if (choices.size() > 16384) {
        choices.clear();
    }
    Choice choice;
    choice.pipeline = selected.pipeline;
    choice.keepalive = selected.keepalive[0];
    choice.made = ChoiceClock();
    choice.unmaps = g_guest_unmaps.load(std::memory_order_acquire);
    const auto& stages = selected.pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        if (!stages[stage]) {
            continue;
        }
        if (!selected.stages[stage].present || !last_selection.rules[stage]) {
            return;
        }
        const Shader::Info& info = *stages[stage];
        auto& rules = choice_rules[&info];
        if (rules.identity != info.identity) {
            rules = MakeChoiceRules(info);
        }
        choice.rules[stage] = &rules;
        choice.repeat_rules[stage] = last_selection.rules[stage];
        if (info.flattened_ud_buf.size() != rules.flat_words) {
            return;
        }
        choice.hash[stage] = ChoiceHash(rules, info, *selected.pipeline);
    }
    auto& ways = choices[state];
    if (ways.size() >= 8) {
        ways.pop_back();
    }
    ways.insert(ways.begin(), std::move(choice));
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-718 (RYGT_VR_CHOICE_LOG): what differs between draws that are chosen the long way and still get a pipeline
/// chosen before: the registers in the state's hash, or the words in the choices' hashes (by the bits that count).
static void NoteLongWay(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool state_known, bool pipeline_known,
                        const std::array<const Rasterizer::ChoiceRules*, Shader::MaxStageTypes>& rules) {
    using States = AmdGpu::ReadAheadStates;
    struct Last {
        std::vector<u32> regs;
        std::array<std::vector<u32>, Shader::MaxStageTypes> flat;
    };
    static std::unordered_map<const GraphicsPipeline*, Last> lasts;
    static std::map<std::string, u64> kinds;
    static auto since = std::chrono::steady_clock::now();
    static const auto marked = [] {
        std::vector<u32> result;
        for (u32 reg = 0; reg < AmdGpu::Regs::NumRegs; ++reg) {
            if (States::AffectsPipeline(reg, 1)) result.push_back(reg);
        }
        return result;
    }();
    Last& last = lasts[pipeline];
    std::string kind = state_known ? (pipeline_known ? "words, same pipeline:" : "words, other pipeline") : "state:";
    if (!state_known && last.regs.empty()) {
        kind = "state, pipeline first seen";
    } else if (!state_known) {
        u32 listed = 0;
        for (size_t i = 0; i < marked.size(); ++i) {
            if (last.regs[i] != regs.reg_array[marked[i]] && ++listed <= 10) kind += fmt::format(" {:x}", marked[i]);
        }
        kind += fmt::format(" n{}", listed);
    }
    last.regs.resize(marked.size());
    for (size_t i = 0; i < marked.size(); ++i) last.regs[i] = regs.reg_array[marked[i]];
    const auto& stages = pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        if (!stages[stage] || !rules[stage]) continue;
        const auto& flat = stages[stage]->flattened_ud_buf;
        auto& before = last.flat[stage];
        if (state_known && pipeline_known && before.size() == flat.size()) {
            std::map<u32, u32> bits_changed;
            for (const auto& [at, bits] : rules[stage]->same) {
                if ((flat[at] ^ before[at]) & bits) ++bits_changed[bits];
            }
            for (const auto& [bits, count] : bits_changed) kind += fmt::format(" s{} {:08x}", stage, bits);
            for (const auto& zeros : rules[stage]->zeros) {
                u32 a = 0, b = 0;
                for (u32 i = 0; i < 4; ++i) a |= flat[zeros.at[i]] & zeros.bits[i], b |= before[zeros.at[i]] & zeros.bits[i];
                if ((a != 0) != (b != 0)) { kind += fmt::format(" s{} zero", stage); break; }
            }
        }
        before.assign(flat.begin(), flat.end());
    }
    ++kinds[kind];
    const auto now = std::chrono::steady_clock::now();
    if (now - since > std::chrono::seconds(5)) {
        since = now;
        std::vector<std::pair<std::string, u64>> top(kinds.begin(), kinds.end());
        std::ranges::sort(top, [](const auto& x, const auto& y) { return x.second > y.second; });
        u64 all = 0;
        for (const auto& [name, count] : top) all += count;
        std::fprintf(stderr, "[choice] %llu/s, %zu kinds, %zu pipelines\n", (unsigned long long)all / 5, top.size(), lasts.size());
        for (size_t i = 0; i < std::min<size_t>(top.size(), 25); ++i) {
            std::fprintf(stderr, "[choice]   %llu/s %s\n", (unsigned long long)top[i].second / 5, top[i].first.c_str());
        }
        kinds.clear();
    }
}
#endif

Rasterizer::SelectedPipelinePtr Rasterizer::SelectPipelineAhead(
    const DrawIndirectParams* indirect, bool repeats, u64 state, SeenCapture* capture) {
    // The command thread's registers are those of the draw it is decoding.
    const auto& regs = liverpool->DrawRegs();
    bool depth_copy;
    bool stencil_copy;
    const bool quad_list = !indirect && regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
    // PERF-068: a quad list's pipeline depends on whether its indices are GPU-written, which
    // only the recorder's buffer cache knows: both are selected, the recorder takes its one.
    // -DisablePerf 75 leaves quad lists to the recorder.
    static const bool select_quads = Common::PerfFeatureEnabled(75);
    if (ClassifyDraw(regs, depth_copy, stencil_copy) != DrawFilter::Draw ||
        (quad_list && !select_quads)) {
        return nullptr;
    }
    Common::PhaseTimer timer{Common::Phase::SelectAhead};
    const SelectingAhead selecting_ahead; // FIX-SGT-115
    auto snapshot = selected_recycler.Take(); // PERF-056, PERF-GT7-125
    if (!snapshot) {
        snapshot = std::make_unique<SelectedPipeline>();
    }
    SelectedPipeline& selected = *snapshot;
    selected.is_compute = false;
    selected.compute = nullptr;
    selected.is_quad_list = quad_list;
    selected.indirect = indirect != nullptr;
    selected.vertex_sgpr_offset = indirect ? indirect->vertex_sgpr_offset : 0;
    selected.instance_sgpr_offset = indirect ? indirect->instance_sgpr_offset : 0;
    selected.quad_tess_pipeline = nullptr;
    selected.repeats = selected.other_textures = selected.other_vertices = selected.other_pictures = selected.other_eye = false;
    bool other_textures = false;
    // PERF-GT7-761: an indirect draw repeats only one of its own kind.
    const u64 key = indirect ? 1ull << 63 | u64{indirect->vertex_sgpr_offset} << 32 | indirect->instance_sgpr_offset : 0;
    const bool same_key = std::exchange(last_selection.key, key) == key;
    const GraphicsPipeline* const pipeline_before = same_key ? last_selection.pipeline : nullptr;
    selected.seen_tag = 0; // FEAT-SGT-083
    selected.retained_verify = false;
    selected.vertices.number = 0; // PERF-SGT-491
    std::unique_lock lk{pipeline_cache.LookupMutex()};
    refreshed = {};
    bool again = repeats && same_key && last_selection.pipeline && RepeatSelection(selected, other_textures); // PERF-GT7-384
    if (again && regs.stage_enable.hs_en) { // PERF-GT7-879: the constants a hull shader is made for lie in memory, looked at below
        again = false;
        other_textures = true;
    }
    if (again) {
        selected.repeats = true;
        if (ChecksRepeats()) {
            static u64 checked = 0, wrong = 0;
            const auto* const own = pipeline_cache.GetGraphicsPipelineUnlocked(indirect ? *indirect : DrawIndirectParams{
                .vertex_sgpr_offset = 0, .instance_sgpr_offset = 0, .tessellate_quads = false}, lk);
            if (own != selected.pipeline && wrong++ < 20) {
                std::fprintf(stderr, "[vr] selection repeat check: %p, not %p\n", (const void*)selected.pipeline,
                             (const void*)own);
            }
            if (++checked % 200000 == 0) {
                std::fprintf(stderr, "[vr] selection repeat check: %llu checked, %llu differ\n",
                             (unsigned long long)checked, (unsigned long long)wrong);
            }
        }
        return snapshot;
    }
#ifdef RYGT_VR_DEV
    static u64 long_way = 0, remembered = 0; // DIAG-GT7-396
    if ((long_way + remembered) >= 500000) {
        std::fprintf(stderr, "[vr] pipelines remembered: %llu, chosen the long way: %llu (new state %llu, old %llu, other words %llu)\n",
                     (unsigned long long)remembered, (unsigned long long)long_way, (unsigned long long)g_choice_misses[0],
                     (unsigned long long)g_choice_misses[1], (unsigned long long)g_choice_misses[2]);
        g_choice_misses = {};
        long_way = remembered = 0;
    }
#endif
    const bool plain = RemembersChoices() && !quad_list && !regs.stage_enable.hs_en && !regs.stage_enable.gs_en;
    if (indirect) { // these are in the pipeline's key too
        state ^= (u64{indirect->vertex_sgpr_offset} << 32 | indirect->instance_sgpr_offset | 1ull << 63) * 0x9E3779B97F4A7C15ull;
    }
    if (plain && RememberedSelection(selected, state)) { // PERF-GT7-396
#ifdef RYGT_VR_DEV
        ++remembered;
#endif
        selected.other_textures = other_textures && selected.pipeline == pipeline_before;
        if (ChecksRepeats()) {
            static u64 checked = 0, wrong = 0;
            const auto* const own = pipeline_cache.GetGraphicsPipelineUnlocked(indirect ? *indirect : DrawIndirectParams{
                .vertex_sgpr_offset = 0, .instance_sgpr_offset = 0, .tessellate_quads = false}, lk);
            if (own != selected.pipeline && wrong++ < 40) {
                std::fprintf(stderr, "[vr] remembered pipeline check: %p, not %p\n", (const void*)selected.pipeline,
                             (const void*)own);
            }
            if (++checked % 200000 == 0) {
                std::fprintf(stderr, "[vr] remembered pipeline check: %llu checked, %llu differ\n",
                             (unsigned long long)checked, (unsigned long long)wrong);
            }
        }
        return snapshot;
    }
#ifdef RYGT_VR_DEV
    ++long_way;
#endif
    selected.pipeline = pipeline_cache.GetGraphicsPipelineUnlocked(indirect ? *indirect : DrawIndirectParams{
        .vertex_sgpr_offset = 0,
        .instance_sgpr_offset = 0,
        .tessellate_quads = false,
    }, lk);
    selected.keepalive[0] = pipeline_cache.KeepAlive(selected.pipeline);
    if (selected.pipeline) {
        CopySelectedStages(selected.stages);
        if (capture) {
            TakeSeenCapture(*capture); // PERF-SGT-484
            if (capture->compare && capture->compare != selected.pipeline) {
                capture->also_fits = pipeline_cache.AlsoFits(selected.pipeline->GetGraphicsKey(),
                                                             capture->compare->GetGraphicsKey());
            }
        }
    }
    selected.other_textures = other_textures && selected.pipeline && selected.pipeline == pipeline_before; // PERF-GT7-389
    selected.other_pictures = true; // PERF-GT7-768: the tables were read again since they were compared
    last_selection.pipeline = nullptr;
    if (RepeatsDraws() && selected.pipeline && !quad_list &&
        (!regs.stage_enable.hs_en || (!indirect && RepeatsHulls())) &&
        (!regs.stage_enable.gs_en || (!indirect && RepeatsLetters()))) { // PERF-GT7-384
        const auto& stages = selected.pipeline->CanonicalStages();
        for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
            last_selection.rules[stage] = nullptr;
            if (!stages[stage] || !selected.stages[stage].present) continue;
            auto& rules = last_selection.known[stages[stage]];
            if (rules.identity != stages[stage]->identity) {
                rules = MakeRepeatRules(*stages[stage], *selected.pipeline);
            }
            last_selection.rules[stage] = &rules;
            last_selection.flat[stage] = selected.stages[stage].flattened;
        }
        last_selection.keepalive = selected.keepalive[0];
        last_selection.pipeline = selected.pipeline;
        if (plain) {
#ifdef RYGT_VR_DEV
            static const bool log_choices = std::getenv("RYGT_VR_CHOICE_LOG") != nullptr;
            if (log_choices) {
                const auto found = choices.find(state);
                const bool known = found != choices.end();
                std::array<const ChoiceRules*, Shader::MaxStageTypes> own{};
                for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
                    const auto rules = stages[stage] ? choice_rules.find(stages[stage]) : choice_rules.end();
                    own[stage] = rules != choice_rules.end() ? &rules->second : nullptr;
                }
                NoteLongWay(regs, selected.pipeline, known,
                            known && std::ranges::any_of(found->second, [&](const Choice& c) { return c.pipeline == selected.pipeline; }), own);
            }
#endif
            RememberSelection(selected, state);
        }
    }
    if (quad_list) {
        selected.quad_tess_pipeline = pipeline_cache.GetGraphicsPipelineUnlocked({
            .vertex_sgpr_offset = 0,
            .instance_sgpr_offset = 0,
            .tessellate_quads = true,
        }, lk);
        selected.keepalive[2] = pipeline_cache.KeepAlive(selected.quad_tess_pipeline);
        if (selected.quad_tess_pipeline) {
            CopySelectedStages(selected.quad_tess_stages);
        }
    }
    return snapshot;
}

void Rasterizer::CopyComputeStage(std::array<SelectedStage, Shader::MaxStageTypes>& out) {
    // The cache's compute lookup leaves the program's info in its first slot; the pipeline keeps
    // it in the compute slot.
    const auto& infos = pipeline_cache.SelectedInfos();
    for (auto& stage : out) {
        stage.present = false;
        stage.contents = {}; // PERF-SGT-490
    }
    const Shader::Info* info = infos[0];
    auto& selected = out[u32(Shader::SwStage::Compute)];
    selected.present = info != nullptr;
    selected.seed.reset();
    selected.run = 0;
    selected.same_run = false;
    if (!info) {
        return;
    }
    SeedStage(selected, info);
    selected.pgm_base = info->pgm_base;
    selected.num_user_data = static_cast<u32>(info->user_data.size());
    ASSERT(selected.num_user_data <= selected.user_data.size());
    std::ranges::copy(info->user_data, selected.user_data.begin());
    selected.flattened = info->flattened_ud_buf;
#ifndef NDEBUG
    if (GeometryTrace::current) GeometryTrace::Record("stage_cpu_flat", GeometryTrace::current,
        u32(Shader::SwStage::Compute), info->pgm_hash, selected.flattened.size(), GeometryTrace::Hash(selected.flattened));
#endif
}

const GraphicsPipeline* Rasterizer::LookupJobPipeline(std::shared_ptr<const void>& keepalive,
                                                      const char** miss) {
    keepalive.reset();
    const auto& regs = liverpool->DrawRegs();
    bool depth_copy;
    bool stencil_copy;
    if (ClassifyDraw(regs, depth_copy, stencil_copy) != DrawFilter::Draw) {
        if (miss) {
            *miss = "special draw";
        }
        return nullptr;
    }
    // A quad list's pipeline here is the triangle-list one (PERF-068: the command thread selects
    // both and the recorder picks); its tessellated twin is looked up the same way when needed.
    std::shared_lock lk{pipeline_cache.LookupMutex()}; // NAT-031: job threads at once
    const auto* pipeline = pipeline_cache.LookupBuiltPipeline({});
    keepalive = pipeline_cache.KeepAlive(pipeline);
    if (!pipeline && miss) {
        *miss = pipeline_cache.LookupMiss();
    }
    return pipeline;
}

u64 Rasterizer::SharpsHash(std::span<const Shader::Info* const> stages) {
    static thread_local std::vector<u32> words;
    words.clear();
    const auto add = [](const auto& sharp) {
        const auto* data = reinterpret_cast<const u32*>(&sharp);
        words.insert(words.end(), data, data + sizeof(sharp) / sizeof(u32));
    };
    for (u32 stage = 0; stage < stages.size(); ++stage) {
        const Shader::Info* info = stages[stage];
        if (!info) {
            continue;
        }
        words.push_back(stage);
        for (const auto& desc : info->buffers) {
            if (!desc.IsSpecial()) {
                add(desc.GetSharp(*info));
            }
        }
        for (const auto& desc : info->images) {
            add(desc.GetSharp(*info));
        }
        for (const auto& desc : info->samplers) {
            add(desc.GetSharp(*info));
        }
        for (const auto& desc : info->fmasks) {
            add(desc.GetSharp(*info));
        }
    }
    return XXH3_64bits(words.data(), words.size() * sizeof(u32));
}

u64 Rasterizer::JobSharpsHash() {
    return SharpsHash(PipelineCache::JobInfos());
}

Rasterizer::SelectedPipelinePtr Rasterizer::SelectComputePipelineAhead() {
    // PERF-055: as SelectPipelineAhead, for a direct dispatch. -DisablePerf 66 looks every
    // compute pipeline up on the recorder, under the lookup lock, as before.
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([&] { return Common::PerfFeatureEnabled(66); });
    if (!enabled) {
        return nullptr;
    }
    Common::PhaseTimer timer{Common::Phase::SelectAhead};
    const SelectingAhead selecting_ahead; // FIX-SGT-115
    auto snapshot = selected_recycler.Take(); // PERF-056, PERF-GT7-125
    if (!snapshot) {
        snapshot = std::make_unique<SelectedPipeline>();
    }
    SelectedPipeline& selected = *snapshot;
    selected.pipeline = nullptr;
    selected.indirect = false;
    selected.is_compute = true;
    selected.seen_tag = 0; // FEAT-SGT-083
    selected.retained_verify = false;
    std::scoped_lock lk{pipeline_cache.LookupMutex()};
    selected.compute = pipeline_cache.GetComputePipeline(true);
    if (pipeline_cache.TakeComputeDeferred()) {
        // PERF-GTS-501: its build started; no selection, so the dispatch is a barrier job for
        // the buffer stage and the recorder looks the pipeline up itself (and waits for it).
        selected_recycler.Give(std::move(snapshot));
        return nullptr;
    }
    selected.keepalive[1] = pipeline_cache.KeepAlive(selected.compute);
    selected.vertices.number = 0;
    if (selected.compute) {
        CopyComputeStage(selected.stages);
        selected.NoteContents(); // the fast lane (PERF-GT7-398) hands it to the recorder as it is
    }
    return snapshot;
}

const ComputePipeline* Rasterizer::AcquireComputePipeline() {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::PipelineLookup}; // DIAG-SGT-023
    SelectedPipeline* const selected_pipeline = Rec().selected_pipeline;
    if (SelectsPipelinesAhead() && selected_pipeline && selected_pipeline->is_compute) {
        const auto* pipeline = selected_pipeline->compute;
        if (!pipeline) {
#ifndef NDEBUG
            ++select_stats.compute_ahead;
            if (GeometryTrace::current) GeometryTrace::Record("compute_no_pipeline", GeometryTrace::current, 1);
#endif
            return nullptr;
        }
        if (InstallDrawStages(pipeline, selected_pipeline->stages, true, selected_pipeline->present)) {
#ifndef NDEBUG
            ++select_stats.compute_ahead;
#endif
            static const bool verify = !Common::LeanRun();
            if (!verify || read_capture || ++select_verify_count % 64 != 0) {
                return pipeline;
            }
#ifndef NDEBUG
            ++select_stats.verified;
#endif
            const ComputePipeline* own;
            {
                // FIX-077: a check, not needed to draw: skipped while the command thread holds
                // the lock (it may be building a pipeline) instead of waiting for it.
                std::unique_lock lk{pipeline_cache.LookupMutex(), std::try_to_lock};
                if (!lk.owns_lock()) {
                    return pipeline;
                }
                own = pipeline_cache.GetComputePipeline();
            }
            if (own == pipeline) {
                return pipeline;
            }
#ifndef NDEBUG
            ++select_stats.verify_failed;
#endif
            static u32 reports = 0;
            if (reports++ < 20) {
                LOG_ERROR(Render_Vulkan,
                          "PERF-055: compute pipeline selected on the command thread differs "
                          "from the one selected here");
            }
            // Fall through: select here and use that one.
        } else {
#ifndef NDEBUG
            ++select_stats.mismatched;
#endif
        }
    }
    // Earlier race dispatches may have installed a shadow on this cached pipeline.
    // Refresh its recorder-owned stage even when ahead selection is now disabled
    // by the race-to-menu transition.
    static const bool copies = Common::PerfFeatureEnabled(66);
    const bool install = copies;
    std::array<SelectedStage, Shader::MaxStageTypes> stages{};
    const ComputePipeline* pipeline;
    {
        std::scoped_lock lk{pipeline_cache.LookupMutex()};
        pipeline = pipeline_cache.GetComputePipelineUnlocked(); // PERF-SGT-507
        if (!pipeline) {
#ifndef NDEBUG
            if (GeometryTrace::current) GeometryTrace::Record("compute_no_pipeline", GeometryTrace::current, 2);
#endif
            return nullptr;
        }
        if (install) {
            CopyComputeStage(stages);
        }
    }
    if (install) {
        // The pipeline may still point at copies installed for an earlier dispatch.
        InstallDrawStages(pipeline, stages, false);
    }
    return pipeline;
}

void Rasterizer::HashDrawPagesAhead(const SelectedPipeline& selected, u32 epoch) {
    // Opt-in (SHADGT_HASH_AHEAD=1): in the October 10 Nurburgring benchmark it hashed about
    // 600,000 pages per 2 s ahead (a new upload epoch starts about 10 times a frame) of which a
    // quarter were used, and decoding a submission went from 5 to 14 ms (27 FPS against 35).
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([&] {
        return [] {
        const char* env = std::getenv("SHADGT_HASH_AHEAD");
        return env && env[0] == '1';
    }() && Common::PerfFeatureEnabled(70) &&
                                EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Precise;
    });
    if (!enabled) {
        return;
    }
    const Pipeline* pipeline = selected.is_compute
                                   ? static_cast<const Pipeline*>(selected.compute)
                                   : static_cast<const Pipeline*>(selected.pipeline);
    if (!pipeline) {
        return;
    }
    struct FlatView {
        const std::vector<u32>& flattened_ud_buf;
        VAddr pgm_base;
    };
    boost::container::small_vector<std::pair<VAddr, u64>, 16> ranges;
    const auto& canonical = pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        const auto& sel = selected.stages[stage];
        const Shader::Info* info = canonical[stage];
        if (!info || !sel.present) {
            continue;
        }
        const FlatView view{sel.flattened, sel.pgm_base};
        for (const auto& desc : info->buffers) {
            if (desc.IsSpecial() || desc.is_written) {
                continue;
            }
            if (!desc.sharp_fetch.FitsIn(sel.flattened.size())) {
                continue;
            }
            const auto vsharp = desc.GetSharp(view);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0 ||
                !IsMappedStart(vsharp.base_address)) {
                continue;
            }
            // Open-ended (scalar pointer) ranges are clamped to their mapping, as BindBuffers
            // does before binding them.
            const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
            if (size == 0 || size > 64_MB) {
                continue;
            }
            ranges.emplace_back(vsharp.base_address, size);
        }
    }
    if (!ranges.empty()) {
        buffer_cache.HashPagesAhead(std::span{ranges.data(), ranges.size()}, epoch);
    }
}

bool Rasterizer::CaptureGuestRange(Common::ReadCapture& capture, VAddr address, u64 size) {
    if (address == 0 || size == 0) {
        return true;
    }
    if (size > 64_MB || !IsMappedStart(address)) {
        return size <= 64_MB; // An unmapped source reads nothing from guest memory.
    }
    size = memory->ClampRangeSize(address, size);
    thread_local std::array<u8, Common::ReadCapture::PageSize> bytes;
    for (VAddr page = Common::AlignDown(address, Common::ReadCapture::PageSize);
         page < address + size; page += Common::ReadCapture::PageSize) {
        if (!page_manager.IsUnwatched(page)) {
            if (!capture.AddWatched(page)) {
                return false;
            }
            continue;
        }
        if (capture.Has(page)) {
            continue;
        }
        memory->CopySparseMemory(page, bytes.data(), bytes.size());
        if (!capture.Add(page, bytes.data())) {
            return false;
        }
    }
    return true;
}

bool Rasterizer::CaptureDrawReads(const SelectedPipeline& selected,
                                  Common::ReadCapture& capture, VAddr index_address,
                                  u64 index_size) {
    const Pipeline* pipeline = selected.is_compute
                                   ? static_cast<const Pipeline*>(selected.compute)
                                   : static_cast<const Pipeline*>(selected.pipeline);
    capture_failure = nullptr;
    capture_writes.clear();
    if (!pipeline) {
        capture_failure = "no pipeline";
        return false;
    }
    auto& scan = capture_scan;
    if (scan.capture_id != capture.Id()) {
        scan.capture_id = capture.Id();
        scan.ranges.clear();
    }
    thread_local std::array<u8, Common::ReadCapture::PageSize> page_bytes;
    bool complete = true;
    // Copies the unprotected pages of a range (each range once per capture).
    const auto capture_range = [&](VAddr address, u64 size) {
        if (address == 0 || size == 0) {
            return;
        }
        if (!IsMappedStart(address)) {
            return; // Not read by the recorder either (bound null).
        }
        size = memory->ClampRangeSize(address, size);
        if (size > 64_MB) {
            complete = false;
            capture_failure = "range over 64 MB";
            return;
        }
        const u64 key = (address * 0x9E3779B97F4A7C15ull) ^ size;
        if (!scan.ranges.insert(key).second) {
            return;
        }
        for (VAddr page = Common::AlignDown(address, Common::ReadCapture::PageSize);
             page < address + size; page += Common::ReadCapture::PageSize) {
            ++scan.pages_checked;
            if (!page_manager.IsUnwatched(page)) {
                // Protected: a CPU write faults; the fault waits while this work is pending.
                // Pages of large ranges (shadow maps, big textures the game does not rewrite
                // during play) are not listed, to keep the list small.
                if (size <= 8_MB && !capture.AddWatched(page)) {
                    complete = false;
                    capture_failure = "capture full";
                    return;
                }
                continue;
            }
            if (capture.Has(page)) {
                continue;
            }
            memory->CopySparseMemory(page, page_bytes.data(), page_bytes.size());
            if (!capture.Add(page, page_bytes.data())) {
                complete = false;
                capture_failure = "capture full";
                return;
            }
        }
    };
    struct FlatView {
        const std::vector<u32>& flattened_ud_buf;
        VAddr pgm_base;
    };
    const auto& canonical = pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes && complete; ++stage) {
        const auto& sel = selected.stages[stage];
        const Shader::Info* info = canonical[stage];
        if (!info || !sel.present) {
            continue;
        }
        if (info->hw_stage == Shader::HwStage::Hull) {
            capture_failure = "tessellation";
            return false; // Tessellation constants are read through a pointer; not covered.
        }
        const FlatView view{sel.flattened, sel.pgm_base};
        for (const auto& desc : info->buffers) {
            if (desc.IsSpecial()) {
                continue;
            }
            if (!desc.sharp_fetch.FitsIn(sel.flattened.size())) {
                capture_failure = "sharp outside the flattened data";
                return false;
            }
            const auto vsharp = desc.GetSharp(view);
            if (vsharp.num_records == UINT32_MAX) {
                // An open-ended V# is bound up to the end of its mapping: copying that for
                // every window cost more than the early fence saved (October 10 benchmark).
                capture_failure = "open-ended buffer";
                static std::atomic<u32> logged{};
                if (vsharp.base_address != 0 && IsMappedStart(vsharp.base_address) &&
                    logged.fetch_add(1) < 40) {
                    const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                    u64 unwatched = 0;
                    for (VAddr page = Common::AlignDown(vsharp.base_address, 4096);
                         page < vsharp.base_address + std::min<u64>(size, 256_MB); page += 4096) {
                        unwatched += page_manager.IsUnwatched(page);
                    }
                    LOG_WARNING(Render_Vulkan,
                                "PERF-063: open-ended V# shader {}_{:#x} binding {} base {:#x} "
                                "stride {} bound {:#x} bytes, {} of its pages unprotected",
                                info->hw_stage, info->pgm_hash, &desc - info->buffers.data(),
                                u64(vsharp.base_address), vsharp.GetStride(), size, unwatched);
                }
                return false;
            }
            capture_range(vsharp.base_address, vsharp.GetSize());
            if (desc.is_written && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                IsMappedStart(vsharp.base_address)) {
                // PERF-070: guarded until recorded, so the CPU does not read it before.
                capture_writes.emplace_back(
                    vsharp.base_address,
                    memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
        }
        for (const auto& desc : info->images) {
            if (!desc.sharp_fetch.FitsIn(sel.flattened.size())) {
                capture_failure = "sharp outside the flattened data";
                return false;
            }
            const auto tsharp = desc.GetSharp(view);
            if (tsharp.Address() == 0 ||
                tsharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid ||
                !magic_enum::enum_contains(tsharp.GetDataFmt()) ||
                !magic_enum::enum_contains(tsharp.GetNumberFmt()) ||
                LiverpoolToVK::TrySurfaceFormat(tsharp.GetDataFmt(), tsharp.GetNumberFmt()) ==
                    vk::Format::eUndefined ||
                VideoCore::CheckImageDescriptorGeometry(tsharp, instance.GetImageLimits()) !=
                    VideoCore::ImageDescriptorGeometryError::None) {
                continue; // Bound null by the recorder (the same checks as BindTextures).
            }
            const VideoCore::TextureCache::ImageDesc image{tsharp, desc};
            capture_range(image.info.guest_address, image.info.guest_size);
        }
    }
    if (!complete) {
        return false;
    }
    if (!selected.is_compute) {
        // Vertex buffers: their V#s are read through a pointer in the vertex shader's user
        // data; the V# table entries are captured as well as the buffers.
        const auto& fetch = selected.pipeline->GetFetchShader();
        const auto& vs = selected.stages[u32(Shader::SwStage::Vertex)];
        if (!fetch.attributes.empty() && !vs.present) {
            capture_failure = "vertex stage missing";
            return false;
        }
        for (const auto& attrib : fetch.attributes) {
            if (attrib.sgpr_base == Shader::IR::NumScalarRegs ||
                attrib.sgpr_base + 1u >= vs.num_user_data) {
                capture_failure = "vertex table outside user data";
                return false;
            }
            VAddr table;
            std::memcpy(&table, &vs.user_data[attrib.sgpr_base], sizeof(table));
            table &= 0xFFFFFFFFFFFFULL;
            const VAddr entry = table + attrib.dword_offset * sizeof(u32);
            capture_range(entry, sizeof(AmdGpu::Buffer));
            if (!complete || !IsMappedStart(entry)) {
                if (complete) {
                    capture_failure = "vertex table unmapped";
                }
                return false;
            }
            AmdGpu::Buffer vsharp;
            capture.Copy(entry, reinterpret_cast<u8*>(&vsharp), sizeof(vsharp),
                         [this](VAddr address, u8* to, u64 n) {
                             memory->CopySparseMemory(address, to, n);
                         });
            vsharp.base_address += attrib.inst_offset;
            capture_range(vsharp.base_address, vsharp.GetSize());
        }
        capture_range(index_address, std::min<u64>(index_size, 16_MB));
    }
    return complete;
}

void Rasterizer::OrderBuffersAhead(const SelectedPipeline& selected, BufferPlan& plan) {
    // R5 (stage dispatcher, in job order): the job's number and the ranges it writes, before
    // any worker plans a later job.
    static const bool track_writes = Common::PerfFeatureEnabled(129);
    if (!track_writes) {
        return;
    }
    plan.seq = ++stage_seq;
    PrepareBuffersAhead(selected, plan, 0, 0, true);
}

bool Rasterizer::PrepareBuffersAhead(const SelectedPipeline& selected, BufferPlan& plan,
                                     VAddr index_address, u32 index_bytes, bool order_only) {
    const Pipeline* pipeline = selected.is_compute
                                   ? static_cast<const Pipeline*>(selected.compute)
                                   : static_cast<const Pipeline*>(selected.pipeline);
    // FIX-111: only asks whether the dispatch is a copy or clear the renderer does itself; doing
    // it here, ahead of the draws before it, copied a picture before it was drawn (GT Sport's top
    // bar blur came out black on some frames, or on all of them).
    t_special_dry_run = true;
    const bool special = pipeline && (IsComputeImageCopy(pipeline) ||
                                      IsComputeMetaClear(pipeline) || IsComputeImageClear(pipeline));
    t_special_dry_run = false;
    if (!pipeline || special) {
        return true; // Nothing to obtain, or BindResources is not reached.
    }
    // MT-007: reads over a range an earlier planned job writes are left to the recorder.
    static const bool track_writes = Common::PerfFeatureEnabled(129);
    boost::container::small_vector<PendingWrite, 4> job_writes;
    if (order_only) {
        const u64 recorded = recorded_seq.load(std::memory_order_acquire);
        std::scoped_lock lk{pending_writes_mutex};
        while (!pending_writes.empty() && pending_writes.front().seq <= recorded) {
            pending_writes.pop_front();
        }
    } else {
        // R5: a plan redone after a refusal starts over (its uploads stay: they are recorded
        // with the job).
        plan.entries.clear();
        plan.next = 0;
        plan.vertices = false;
        plan.index = false;
        plan.generation = texture_cache.RegistryGeneration();
        plan.labels_done = liverpool->LabelsDone(); // PERF-082
        plan.labels_pushed = liverpool->LabelsPushed();
    }
    const auto pending_overlap = [&](VAddr begin, u64 size) {
        std::scoped_lock lk{pending_writes_mutex};
        for (const auto& write : pending_writes) {
            if (write.seq < plan.seq && write.begin < begin + size && begin < write.end) {
                return true;
            }
        }
        return false;
    };
    // MT-004: the vertex buffers too, merged as BindVertexBuffers merges them (it takes these
    // entries first). Quad lists refresh their pages first and are left to the recorder.
    static const bool plan_vertices = Common::PerfFeatureEnabled(126);
    if (!order_only && plan_vertices && !selected.is_compute && !selected.is_quad_list && selected.pipeline) {
        const auto& fetch = selected.pipeline->GetFetchShader();
        const auto& vs = selected.stages[u32(Shader::SwStage::Vertex)];
        if (!fetch.Empty() && !fetch.attributes.empty()) {
            if (!vs.present) {
                return false;
            }
            struct Range {
                VAddr begin;
                VAddr end;
            };
            boost::container::small_vector<Range, 16> ranges;
            for (const auto& attrib : fetch.attributes) {
                if (attrib.sgpr_base == Shader::IR::NumScalarRegs ||
                    attrib.sgpr_base + 1u >= vs.num_user_data) {
                    return false;
                }
                VAddr table;
                std::memcpy(&table, &vs.user_data[attrib.sgpr_base], sizeof(table));
                table &= 0xFFFFFFFFFFFFULL;
                const VAddr entry = table + attrib.dword_offset * sizeof(u32);
                if (!IsMappedStart(entry)) {
                    return false;
                }
                AmdGpu::Buffer vsharp;
                memory->CopySparseMemory(entry, reinterpret_cast<u8*>(&vsharp), sizeof(vsharp));
                vsharp.base_address += attrib.inst_offset;
                if (vsharp.base_address == 0 || vsharp.GetSize() == 0 ||
                    memory->MappedAreaEnd(vsharp.base_address, vsharp.base_address + 1) == 0) {
                    continue; // Bound empty by the recorder (FIX-053).
                }
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                ranges.push_back({vsharp.base_address, vsharp.base_address + size});
            }
            std::ranges::sort(ranges, {}, &Range::begin);
            boost::container::small_vector<Range, 16> merged;
            for (const auto& range : ranges) {
                if (merged.empty() || merged.back().end < range.begin) {
                    merged.push_back(range);
                } else {
                    merged.back().end = std::max(merged.back().end, range.end);
                }
            }
            for (const auto& range : merged) {
                const u32 size =
                    static_cast<u32>(memory->ClampRangeSize(range.begin, range.end - range.begin));
                if (track_writes && pending_overlap(range.begin, size)) {
                    plan.entries.push_back({range.begin, 0, false, false, nullptr, 0, false});
                    continue;
                }
                bool overlapped = false;
                const auto result = buffer_cache.ObtainBufferAhead(
                    range.begin, size, false, false, plan.uploads, &overlapped);
                if (!result) {
#ifndef NDEBUG
                    ++plan_refusals[2];
#endif
                    return false;
                }
                plan.entries.push_back(
                    {range.begin, size, false, false, result->first, result->second, overlapped});
            }
            plan.vertices = true;
        }
    }
    static const bool plan_index = Common::PerfFeatureEnabled(127);
    if (!order_only && plan_index && index_bytes != 0 && index_address != 0 && !selected.is_compute &&
        !selected.is_quad_list) {
        bool overlapped = false;
        if (track_writes && pending_overlap(index_address, index_bytes)) {
            plan.entries.push_back({index_address, 0, false, false, nullptr, 0, false});
            plan.index = true;
        } else {
            const auto result = buffer_cache.ObtainBufferAhead(
                index_address, index_bytes, false, false, plan.uploads, &overlapped);
            if (!result) {
#ifndef NDEBUG
                ++plan_refusals[2];
#endif
                return false;
            }
            plan.entries.push_back({index_address, index_bytes, false, false, result->first,
                                    result->second, overlapped});
            plan.index = true;
        }
    }
    struct FlatView {
        const std::vector<u32>& flattened_ud_buf;
        VAddr pgm_base;
    };
    static const bool null_impossible = Common::PerfFeatureEnabled(39);
    constexpr u64 GpuAddressLimit = 1ULL << 40;
    bool barrier_after = false;
    const auto& canonical = pipeline->CanonicalStages();
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        const auto& sel = selected.stages[stage];
        const Shader::Info* info = canonical[stage];
        if (!info || !sel.present) {
            continue;
        }
        if (!order_only && IsWatchedShader(info->pgm_hash)) {
#ifndef NDEBUG
            ++plan_refusals[0];
#endif
            return false; // Its read pages are checked again before each use (FIX-017).
        }
        const FlatView view{sel.flattened, sel.pgm_base};
        // FIX-083: a buffer the draw writes is left to the recorder, and the stage waits until
        // the recorder has recorded the draw. Obtained ahead, the write was registered while
        // earlier draws were still to be recorded: those then read the range from the GPU copy
        // without the CPU's newer bytes, and a CPU fault there wrote the GPU copy back over
        // them (cockpit shadows flickered). -DisablePerf 105 plans written buffers again.
        static const bool written_to_recorder = Common::PerfFeatureEnabled(105);
        static const bool skip_written = Common::PerfFeatureEnabled(128);
        for (const auto& desc : info->buffers) {
            if (desc.IsSpecial()) {
                continue;
            }
            if (order_only && !desc.is_written) {
                continue;
            }
            // D9: read in place by the recorder (BindBuffers), not obtained.
            if (info->uses_direct && desc.IsDirectEligible() && buffer_cache.GetDirectMemory()) {
                continue;
            }
            if (!order_only && written_to_recorder && desc.is_written) {
#ifndef NDEBUG
                ++plan_refusals[3];
#endif
                if (!skip_written) {
                    return false;
                }
            }
            if (!desc.sharp_fetch.FitsIn(sel.flattened.size())) {
                if (order_only) {
                    continue;
                }
#ifndef NDEBUG
                ++plan_refusals[1];
#endif
                return false;
            }
            const auto vsharp = desc.GetSharp(view);
            // The same rejections as BindBuffers, which then obtains nothing.
            const bool impossible =
                null_impossible && vsharp.num_records != UINT32_MAX &&
                (vsharp.GetSize() >= GpuAddressLimit ||
                 u64(vsharp.base_address) + vsharp.GetSize() > GpuAddressLimit ||
                 (vsharp.GetSize() >= 1_GB && vsharp.base_address != 0 &&
                  !memory->IsValidMapping(vsharp.base_address)));
            const bool unmapped = !impossible && vsharp.base_address != 0 &&
                                  vsharp.GetSize() != 0 && !IsMappedStart(vsharp.base_address);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0 || impossible || unmapped) {
                continue;
            }
            const u32 size =
                static_cast<u32>(memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            if (order_only) {
                job_writes.push_back({plan.seq, vsharp.base_address, vsharp.base_address + size});
                continue;
            }
            if (written_to_recorder && desc.is_written) {
                // MT-006: the buffer is left to the recorder (an entry without a buffer), the
                // draw's other buffers are still planned, and the stage waits after the draw
                // (MT-007: or remembers the range and goes on).
                plan.entries.push_back(
                    {vsharp.base_address, 0, true, desc.is_formatted, nullptr, 0, false});
                if (!track_writes) {
                    barrier_after = true;
                }
                continue;
            }
            if (track_writes && pending_overlap(vsharp.base_address, size)) {
                plan.entries.push_back(
                    {vsharp.base_address, 0, false, desc.is_formatted, nullptr, 0, false});
                continue;
            }
            bool overlapped = false;
            const auto result = buffer_cache.ObtainBufferAhead(
                vsharp.base_address, size, desc.is_written, desc.is_formatted, plan.uploads,
                &overlapped);
            if (!result) {
#ifndef NDEBUG
                ++plan_refusals[2];
#endif
                return false;
            }
            plan.entries.push_back({vsharp.base_address, size, desc.is_written, desc.is_formatted,
                                    result->first, result->second, overlapped});
        }
    }
    if (order_only && !job_writes.empty()) {
        std::scoped_lock lk{pending_writes_mutex};
        pending_writes.insert(pending_writes.end(), job_writes.begin(), job_writes.end());
    }
    return !barrier_after;
}

std::optional<std::pair<const VideoCore::Buffer*, u64>> Rasterizer::TakePlannedBuffer(
    VAddr address, u32 size, bool written, bool texel) {
    auto* plan = Rec().buffer_plan;
    if (!plan || plan->next >= plan->entries.size()) {
        return std::nullopt;
    }
    const auto& entry = plan->entries[plan->next];
    if (!entry.buffer && entry.address == address && entry.written == written &&
        entry.texel == texel) {
        ++plan->next; // MT-006: left to the recorder
        return std::nullopt;
    }
    if (entry.address != address || entry.size != size || entry.written != written ||
        entry.texel != texel) {
        // The recorder binds something else than planned: it obtains the rest itself.
#ifndef NDEBUG
        ++plan_stats.mismatched;
#endif
        plan->next = plan->entries.size();
        return std::nullopt;
    }
    ++plan->next;
    if (liverpool->LabelWrittenOver(plan->labels_done, plan->labels_pushed, address, size)) {
        // PERF-082: a label was written into it after the stage read it.
#ifndef NDEBUG
        ++plan_stats.redone;
#endif
        return std::nullopt;
    }
    // MT-003: only an image registered over the range since the plan (any image change used to
    // redo every planned range under an image: ~15% of the plans in races).
    static const bool precise_redo = Common::PerfFeatureEnabled(125);
    if (texture_cache.RegistryGeneration() != plan->generation &&
        (precise_redo ? texture_cache.ImageRegisteredSince(plan->generation, address, size)
                      : texture_cache.AnyImageInRegion(address, size))) {
        // An image over the range appeared since: obtained again, with its export.
#ifndef NDEBUG
        ++plan_stats.redone;
#endif
        return std::nullopt;
    }
    if (entry.overlapped && buffer_cache.ExportImagesOver(address, size)) {
        // PERF-079: an image over it had to be exported first; obtained again after it.
#ifndef NDEBUG
        ++plan_stats.redone;
#endif
        return std::nullopt;
    }
    // R5: with several stage workers, another may have found the range dirty for a later job.
    static const bool settle = VideoCore::BufferCache::StageWorkerCount() > 1;
    if (settle) {
        buffer_cache.SettleAheadRange(address, size);
    }
#ifndef NDEBUG
    ++plan_stats.used;
#endif
    return std::pair<const VideoCore::Buffer*, u64>{entry.buffer, entry.offset};
}

Rasterizer::ShadowInfo& Rasterizer::ShadowOf(const Shader::Info* canonical,
                                              const Shader::Info* seed) {
    // PERF-065: most draws use the infos of the draws before them; the map is looked up once.
    RecorderStages& rec = Rec();
    auto& cached = rec.shadow_lookup[(reinterpret_cast<uintptr_t>(canonical) >> 6) %
                                     rec.shadow_lookup.size()];
    if (cached.first != canonical) {
        cached = {canonical, &rec.shadow_infos[canonical]};
    }
    auto& shadow = *cached.second;
    const auto count_lists = [&shadow] { // PERF-GT7-721
        const auto count = [](const auto& list) { return u8(std::min<size_t>(list.size(), 255)); };
        shadow.num_buffers = count(shadow.info->buffers);
        shadow.num_images = count(shadow.info->images);
        shadow.num_samplers = count(shadow.info->samplers);
    };
    // A cached info's identity never changes; a different one means the address was reused.
    if (!shadow.info || shadow.identity != canonical->identity) {
        // FIX-077: the command thread's copy, when it made one for this info.
        if (seed && seed->identity == canonical->identity) {
            shadow.info = std::make_unique<Shader::Info>(*seed);
            shadow.identity = seed->identity;
            count_lists();
            shadow.run = 0; // FEAT-SGT-094
            return shadow;
        }
        // The command thread rewrites the cached info's per-draw fields under the lock.
        std::scoped_lock lk{pipeline_cache.LookupMutex()};
        shadow.info = std::make_unique<Shader::Info>(*canonical);
        shadow.identity = canonical->identity;
        count_lists();
        shadow.run = 0; // FEAT-SGT-094
    }
    return shadow;
}

bool Rasterizer::InstallDrawStages(const Pipeline* pipeline,
                                   std::array<SelectedStage, Shader::MaxStageTypes>& stages,
                                   bool validate, u32 present, bool fetch_lists) {
    const auto& canonical = pipeline->CanonicalStages();
    std::array<const Shader::Info*, Shader::MaxStageTypes> draw_stages{};
    // PERF-061: the flattened user data the command thread read is used as is; the
    // recorder no longer walks the shader resource tables again to check it (in millions of
    // checks it never differed). -DisablePerf 69 reads them again and compares.
    static constinit Common::ReadOnce<bool> trust_selection_once;
    const bool trust_selection = trust_selection_once([&] { return Common::PerfFeatureEnabled(69); });
    Rec().pixel_run = 0;
    Rec().vertices = nullptr; // PERF-SGT-491: whoever installs a selection's own stages sets it
    for (u32 stage = 0; stage < Shader::MaxStageTypes; ++stage) {
        auto& selected = stages[stage];
        const bool here =
            present == SelectedPipeline::AllStages ? selected.present : ((present >> stage) & 1) != 0;
        if (!canonical[stage] || !here) {
            if (canonical[stage] || here) {
                return false;
            }
            continue;
        }
        // PERF-SGT-490: numbers of the very words installed below (not of ones read again here).
        Rec().contents[stage] = validate && trust_selection ? selected.contents : StageContents{};
        // PERF-SGT-458 (SHADGT_STAGE_SHADOW_SLOT=0: off): the recorder's copy of the stage's
        // info is kept in the pipeline's own line beside the pointers installed below. ShadowOf
        // finds it through a 512-slot table by the canonical info's address and then reads the
        // canonical info's identity; skipping both was 2 to 6% of the recorder's time in GT7's
        // cockpit view, by launch (which of the two costs it was not told apart). See
        // Pipeline::StageShadow for why the copy found once stays the right one.
        static constinit Common::ReadOnce<bool> shadow_slot_once;
        const bool shadow_slot = shadow_slot_once([] {
            const char* env = std::getenv("SHADGT_STAGE_SHADOW_SLOT");
            return !(env && env[0] == '0');
        });
        void*& slot = pipeline->StageShadow(stage);
        ShadowInfo* found = shadow_slot ? static_cast<ShadowInfo*>(slot) : nullptr;
        if (!found) {
            found = &ShadowOf(canonical[stage], selected.seed.get());
            slot = found;
        }
        DEBUG_ASSERT(found->info && found->identity == canonical[stage]->identity);
        auto& shadow = *found;
        auto& info = *shadow.info;
        // FEAT-SGT-094: as the draw before put it in: its lines on the command thread's core are not
        // read at all.
        const u64 run = validate && trust_selection ? selected.run : 0;
        if (stage == u32(Shader::SwStage::Fragment)) Rec().pixel_run = run;
        if (run != 0 && shadow.run == run) {
            draw_stages[stage] = &info;
            continue;
        }
        shadow.run = run;
        // PERF-GT7-721 (SHADGT_LIST_PREFETCH=0: off): BindStages waited for these lists of a stage it had not
        // bound lately. Asked for now, they arrive while the targets are resolved. The counts, which lie behind
        // the lists, first. More than these would fill the processor's queue of open reads.
        static const bool list_prefetch = [] {
            const char* const env = std::getenv("SHADGT_LIST_PREFETCH");
            return !(env && env[0] == '0');
        }();
#if defined(_M_X64) || defined(__x86_64__)
        if (fetch_lists && list_prefetch) {
            const auto ask = [](const void* at, size_t bytes) {
                const uintptr_t end = uintptr_t(at) + bytes;
                for (uintptr_t line = uintptr_t(at) & ~uintptr_t{63}; line < end; line += 64) {
                    _mm_prefetch(reinterpret_cast<const char*>(line), _MM_HINT_T0);
                }
            };
            const auto ask_count = [&ask](const auto& list) {
                ask(reinterpret_cast<const char*>(&list) + sizeof(list) - sizeof(u64), sizeof(u64));
            };
            const auto ask_list = [&ask](const auto& list, size_t count, size_t most) {
                if (count != 0) ask(list.data(), std::min(count, most) * sizeof(*list.data()));
            };
            ask_count(info.buffers);
            ask_count(info.images);
            ask_count(info.samplers);
            ask_list(info.buffers, shadow.num_buffers, 8);
            ask_list(info.images, shadow.num_images, 6);
            ask_list(info.samplers, shadow.num_samplers, 4);
        }
#else
        static_cast<void>(fetch_lists && list_prefetch);
#endif
        std::copy_n(selected.user_data.begin(), selected.num_user_data, shadow.user_data.begin());
        info.user_data = std::span<const u32>{shadow.user_data.data(), selected.num_user_data};
        info.pgm_base = selected.pgm_base;
        if (validate && trust_selection) {
            // PERF-065: moved, not copied; the selection is recycled after the draw and keeps
            // the shadow's old buffer (its capacity).
            std::swap(info.flattened_ud_buf, selected.flattened);
            // PERF-GT7-122 (SHADGT_FLAT_PREFETCH=0 off): the command thread wrote these dwords on
            // another core a moment ago, and the first read of each stage's buffer descriptors
            // was 40% of BindBuffers' own time in a 20-car race (profile by line, 2026-11-10):
            // Asked for now, their cache lines arrive while the targets are resolved.
            static constinit Common::ReadOnce<bool> prefetch_once;
            const bool prefetch = prefetch_once([] {
                const char* env = std::getenv("SHADGT_FLAT_PREFETCH");
                return !(env && env[0] == '0');
            });
#if defined(_M_X64) || defined(__x86_64__)
            if (prefetch) {
                const char* const data = reinterpret_cast<const char*>(info.flattened_ud_buf.data());
                const size_t bytes = std::min<size_t>(info.flattened_ud_buf.size() * sizeof(u32), 1024);
                for (size_t at = 0; at < bytes; at += 64) {
                    _mm_prefetch(data + at, _MM_HINT_T0);
                }
            }
#else
            static_cast<void>(prefetch);
#endif
            // PERF-GT7-016 (C): in native mode only diagnostics read where the dwords came from
            // (zeros here anyway), so the zero fill at every draw is left out while the size holds.
            bool keep_sources = false;
#ifdef RYTY_GPU
            keep_sources = native && NativeRenderer::NextOn() &&
                           info.flattened_ud_src.size() == info.flattened_ud_buf.size();
#endif
            // PERF-SGT-463: nor is it repeated over zeros. The draws here take their dwords from
            // the selection, so nothing fills the sources between two of them, and GT7's paused
            // Tokyo cockpit replay zeroed 11.4 MB a frame again (9,900 installs, 2.4% of the
            // recorder's time in the fill alone). Zeroed when RefreshFlatBuf ran on this shadow
            // since, or the size changed. SHADGT_FLAT_SOURCES_REFILL=1: at every draw, as before.
            static constinit Common::ReadOnce<bool> refill_always_once;
            const bool refill_always = refill_always_once([] {
                const char* env = std::getenv("SHADGT_FLAT_SOURCES_REFILL");
                return env && env[0] == '1';
            });
            if (!keep_sources &&
                (refill_always || info.flattened_ud_src_filled ||
                 info.flattened_ud_src.size() != info.flattened_ud_buf.size())) {
                info.flattened_ud_src.assign(info.flattened_ud_buf.size(), 0);
                info.flattened_ud_src_filled = false;
            }
        } else {
            // The sharps are read again from the memory as the recorder sees it now.
            info.RefreshFlatBuf();
            if (validate && info.flattened_ud_buf != selected.flattened) {
#ifndef NDEBUG
                if (GeometryTrace::current) GeometryTrace::Record("stage_rejected", GeometryTrace::current,
                    stage, info.pgm_hash, info.flattened_ud_buf.size(), GeometryTrace::Hash(info.flattened_ud_buf));
#endif
                return false;
            }
        }
#ifndef NDEBUG
        if (GeometryTrace::current) {
            GeometryTrace::Record("stage_installed", GeometryTrace::current, stage, info.pgm_hash,
                info.flattened_ud_buf.size(), GeometryTrace::Hash(info.flattened_ud_buf));
            GeometryTrace::Record("stage_mode", GeometryTrace::current, stage, validate, trust_selection,
                reinterpret_cast<std::uintptr_t>(pipeline));
        }
#endif
        draw_stages[stage] = &info;
    }
    pipeline->SetDrawStages(draw_stages);
    return true;
}

} // namespace Vulkan
