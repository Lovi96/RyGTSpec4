// REFACTOR-SGT-308: NativeRenderer's one-off draws, kept shadow maps and draw skipping, moved from vk_rasterizer_native.cpp.
#include "common/read_once.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {


bool NativeRenderer::OneOffDiagOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_ONE_OFF_REDRAW");
        return (RyDiag::Enabled() && !(env && env[0] == '0')) || OneOffDiagAll();
    });
    return on;
}

bool NativeRenderer::OneOffDiagAll() {
    // SHADGT_DIAG_ONE_OFF_REDRAW=1: also the draws that found their pipeline built (they would
    // have waited for it), so any race start counts, not only one whose pipelines are new.
    static const bool all = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_ONE_OFF_REDRAW");
        return env && env[0] == '1';
    }();
    return all;
}

bool NativeRenderer::OneOffLearnOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_ONE_OFF_LEARN");
        return !(env && env[0] == '0');
    });
    return on;
}

bool NativeRenderer::OneOffTrackOn() {
    return OneOffLearnOn() || OneOffDiagOn();
}

namespace {
// PERF-GT7-023: pictures of a kind redrawn after their wait before it stops waiting (the 128x128
// colour and 256x128 depth pictures of GT7's races had 34 and 137 in five runs, none sampled
// first).
constexpr u32 OneOffSafeCount = 8;
// At one address, 4 (the per-frame targets there come back at the same address run after run).
constexpr u32 OneOffPlaceSafeCount = 4;

// FIX-GT7-149 (SHADGT_ONE_OFF_KEPT_RULE=0: as before): which pictures FIX-GT7-121 waits for without
// a deadline. "Sampled in a later frame before any redraw" counted as harmful at once, and one
// such sighting made a kind wait for ever. A picture sampled the frame after its draw and drawn
// again the frame after that fell in it: skipped, it is wrong for a frame or two, as any skipped
// draw. On the PC measured, 115 of 306 kinds were marked, full-screen colour targets among them
// (1920x1088: safe 2,914 times, harmful twice), and on a cold Nurburgring race start 27.0 of
// the 27.2 s of waits without a deadline were for pictures drawn again within 4 frames (RTX
// 4070, 16 threads, one run); the pictures really kept (shadow maps) cost next to nothing.
// Now a picture is harmful when sampled and not drawn again within OneOffRedrawGrace frames,
// and a kind waits without a deadline when seen harmful more often than safe; a place (its
// address) still does after one sighting. The rule learns in a file of its own (the old rule's
// is left as it is, and SHADGT_ONE_OFF_KEPT_RULE=0 goes on with it), started from the old one:
// kinds as they are (the old sightings outnumbered no longer count), places seen safe at
// least as often as harmful without their harmful count, and one safe sighting short of
// PERF-GT7-023's exemption, so that none is skipped outright on the old rule's word.
bool OneOffKeptRule() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        // GT7 only (FIX-GT7-149): GT Sport keeps its rule and its learned file.
        const char* env = std::getenv("SHADGT_ONE_OFF_KEPT_RULE");
        return Common::IsGt7() && !(env && env[0] == '0');
    });
    return on;
}
// Frames after its draw in which a redraw still makes a sampled picture harmless: skipped, it
// would have been wrong that long at most.
constexpr u64 OneOffRedrawGrace = 4;

bool OneOffKindExempt(u32 safe, u32 harmful) {
    return harmful == 0 && safe >= OneOffSafeCount;
}

bool OneOffPlaceExempt(u32 safe, u32 harmful) {
    return harmful == 0 && safe >= OneOffPlaceSafeCount;
}

// FIX-GTS-497: the first part of FIX-GT7-153 (a draw into a circuit's shadow map waits for its
// pipeline, without a deadline at its first drawing) for both games. GT Sport's terrain shadow
// map has the same shape (square 16-bit depth, 16384x16384 at 0x2900000000 at Northern Isle) and
// was skipped there while its pipeline built on a cold first race, then never drawn again: no
// shadow past the cascades for the whole race (seen 11-16 morning; end-of-race report of 18:12).
// Keeping the drawn map in memory stays each game's own rule (EvictImages). SHADGT_KEPT_SHADOW_MAPS=0
// turns both parts off.
bool KeptShadowMapWaitOn() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_KEPT_SHADOW_MAPS");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

bool KeptShadowMapTarget(const AmdGpu::Regs& regs) {
    const auto& db = regs.depth_buffer;
    return KeptShadowMapWaitOn() &&
           IsKeptShadowMapShape(db.z_info.format == AmdGpu::DepthBuffer::ZFormat::Z16, db.Pitch(),
                                db.Height(), regs.depth_view.NumSlices(), db.NumSamples());
}

// The family of a kind: its format and tiling, whatever its size.
template <typename Kind>
Kind FamilyOf(Kind kind) {
    kind.pitch = kind.height = kind.slices = kind.samples = 0;
    return kind;
}

std::filesystem::path OneOffKindsPath(bool kept_rule) {
    const auto& serial = Common::Singleton<Common::ElfInfo>::Instance()->GameSerial();
    // FIX-GT7-149: the kept rule's file is another one.
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           fmt::format("{}.one_off_kinds{}.txt", serial, kept_rule ? "2" : "");
}
} // namespace

size_t NativeRenderer::OneOffKindHash::operator()(const OneOffKind& kind) const noexcept {
    const std::array<u64, 4> words{u64(kind.depth) << 32 | kind.pitch,
                                   u64(kind.height) << 32 | kind.slices,
                                   u64(kind.samples) << 32 | kind.format,
                                   u64(kind.number_format) << 32 | kind.tile};
    return MemoHash(words.data(), words.size(), 0x198);
}

size_t NativeRenderer::OneOffPlaceHash::operator()(const OneOffPlace& place) const noexcept {
    return OneOffKindHash{}(place.kind) ^ (u64(place.address) * 0x9E3779B97F4A7C15ULL);
}

NativeRenderer::OneOffKind NativeRenderer::KindOf(const OneOffHit& hit) {
    return {.depth = hit.depth,
            .pitch = hit.pitch,
            .height = hit.height,
            .slices = hit.slices,
            .samples = hit.samples,
            .format = hit.format,
            .number_format = hit.number_format,
            .tile = hit.tile};
}

bool NativeRenderer::OneOffExempt(const OneOffHit& hit) const {
    if (!OneOffLearnOn()) {
        return false;
    }
    const OneOffKind kind = KindOf(hit);
    if (const auto it = one_off_kinds.find(kind);
        it != one_off_kinds.end() && OneOffKindExempt(it->second.safe, it->second.harmful)) {
        return true;
    }
    if (const auto it = one_off_places.find({hit.address, FamilyOf(kind)});
        it != one_off_places.end() && OneOffKindExempt(it->second.safe, it->second.harmful)) {
        return true;
    }
    const auto it = one_off_places.find({hit.address, kind});
    return it != one_off_places.end() && OneOffPlaceExempt(it->second.safe, it->second.harmful);
}

bool NativeRenderer::OneOffKnownHarmful() const {
    // FIX-GT7-121: a picture of a kind (or at a place) already seen sampled before its redraw
    // (PERF-GT7-023's harmful count) is one the game draws once and keeps: skipped at FIX-GT7-102/
    // 109's deadline, it stays wrong for good. GT7's car shadows (1024x1024 maps drawn once a
    // race) showed as dark rectangles under every car after a cold race start: ~20 of their draws
    // had given up at the 12 ms deadline. Such a draw waits for its pipeline whatever the budget;
    // the compile pack and the pre-translation remove the wait. SHADGT_ONE_OFF_HARMFUL_WAIT=0: the
    // deadline for every kind, as before.
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_ONE_OFF_HARMFUL_WAIT");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !OneOffLearnOn()) {
        return false;
    }
    for (const OneOffHit& hit : one_off_hits) {
        const OneOffKind kind = KindOf(hit);
        if (const auto it = one_off_kinds.find(kind);
            it != one_off_kinds.end() &&
            (OneOffKeptRule() ? it->second.harmful > it->second.safe // FIX-GT7-149
                              : it->second.harmful != 0)) {
            return true;
        }
        if (const auto it = one_off_places.find({hit.address, kind});
            it != one_off_places.end() && it->second.harmful != 0) {
            return true;
        }
        if (const auto it = one_off_places.find({hit.address, FamilyOf(kind)});
            it != one_off_places.end() && it->second.harmful != 0) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::LoadOneOffKinds() {
    if (!OneOffLearnOn()) {
        return;
    }
    // FIX-GT7-149: the kept rule's own file, or at its first start the old rule's, taken over.
    std::error_code exists_ec;
    const bool take_over = OneOffKeptRule() &&
                           !std::filesystem::exists(OneOffKindsPath(true), exists_ec);
    std::ifstream file{OneOffKindsPath(OneOffKeptRule() && !take_over)};
    std::string line;
    u32 exempt = 0;
    u32 places_exempt = 0;
    u32 cleared = 0;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream in{line};
        std::string what;
        VAddr address = 0;
        if (!(in >> what)) {
            continue;
        }
        if (what == "at") { // a place: "at <address> <kind ...>"
            std::string where;
            if (!(in >> where >> what)) {
                continue;
            }
            address = std::strtoull(where.c_str(), nullptr, 16);
        }
        OneOffKind kind{};
        OneOffKindStats seen{};
        if (!(in >> kind.pitch >> kind.height >> kind.slices >> kind.samples >> kind.format >>
              kind.number_format >> kind.tile >> seen.safe >> seen.harmful)) {
            continue;
        }
        kind.depth = what == "depth";
        one_off_kinds_changed |= take_over; // written to the kept rule's file
        if (take_over && address != 0 && seen.harmful != 0 && seen.harmful <= seen.safe) {
            // The old rule's sightings, outnumbered: waits with the frame's budget again,
            // until the kept rule has seen it for itself.
            seen.harmful = 0;
            seen.safe = std::min(seen.safe, OneOffPlaceSafeCount - 1);
            ++cleared;
        }
        if (address != 0) {
            one_off_places[{address, kind}] = seen;
            places_exempt += OneOffPlaceExempt(seen.safe, seen.harmful) ? 1 : 0;
        } else {
            one_off_kinds[kind] = seen;
            exempt += OneOffKindExempt(seen.safe, seen.harmful) ? 1 : 0;
        }
    }
    LOG_INFO(Render_Vulkan,
             "PERF-GT7-023: {} kinds of one-off pictures known, {} of them no longer waited for; "
             "{} places, {} of them no longer waited for",
             one_off_kinds.size(), exempt, one_off_places.size(), places_exempt);
    if (cleared != 0) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-GT7-149: the old rule's file taken over; the harmful counts of {} places "
                    "are dropped (seen safe at least as often)",
                    cleared);
    }
}

void NativeRenderer::SaveOneOffKinds(bool wait) {
    if (!OneOffLearnOn() || !one_off_kinds_changed) {
        return;
    }
    one_off_kinds_changed = false;
    std::string text = "# PERF-GT7-023: FIX-198 picture kinds (kind pitch height slices samples "
                       "format number_format tile safe harmful),\n# and places (at address kind "
                       "... safe harmful)\n";
    const auto kind_text = [](const OneOffKind& kind, const OneOffKindStats& seen) {
        return fmt::format("{} {} {} {} {} {} {} {} {} {}\n", kind.depth ? "depth" : "color",
                           kind.pitch, kind.height, kind.slices, kind.samples, kind.format,
                           kind.number_format, kind.tile, seen.safe, seen.harmful);
    };
    for (const auto& [kind, seen] : one_off_kinds) {
        text += kind_text(kind, seen);
    }
    for (const auto& [place, seen] : one_off_places) {
        text += fmt::format("at {:#x} ", place.address) + kind_text(place.kind, seen);
    }
    auto write = [path = OneOffKindsPath(OneOffKeptRule()), text = std::move(text)] {
        static std::mutex write_mutex;
        std::scoped_lock lk{write_mutex};
        auto temp = path;
        temp += ".tmp";
        {
            std::ofstream out{temp, std::ios::binary | std::ios::trunc};
            out << text;
            if (!out) {
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(temp, path, ec);
    };
    if (wait) {
        write();
    } else {
        std::thread(std::move(write)).detach(); // a cold file open costs the recorder ~5 ms
    }
}

void NativeRenderer::NoteSkippedReads(const DrawBindings& b, const Shader::Info* reader) {
    // FIX-SGT-048 (skipped_picture_read.h): a picture this draw or dispatch samples, whose draws
    // in this frame were all skipped for want of their pipeline, holds an older frame whole. From
    // then on a skipped draw into it moves its pipeline's build to the front of the queue (Draw).
    if (!PipelineCache::SkippedReadFirst()) {
        return;
    }
    for (const auto* sampled : b.sampled) {
        if (!sampled || !SkippedPictureRead::ReadsOnlySkipped(
                            sampled->skipped_frame.load(std::memory_order_relaxed),
                            sampled->written_frame.load(std::memory_order_relaxed), frame)) {
            continue;
        }
        auto* entry = const_cast<Native::ImageEntry*>(sampled);
        if (entry->read_after_skip.exchange(true, std::memory_order_relaxed)) {
            continue;
        }
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        static std::atomic<u32> logged{};
        if (const u32 n = logged++; n < 64 || n % 500 == 0) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-048: shader {:#x} reads {:#x} {}x{}, whose draws were all skipped "
                        "in this frame (frame {}): their pipelines go first from now on ({} so far)",
                        reader ? reader->pgm_hash : 0, entry->info.guest_address,
                        entry->info.size.width, entry->info.size.height, frame, n + 1);
        }
#endif
    }
}

void NativeRenderer::WatchOneOffs(const AmdGpu::Regs& regs, bool skipped) {
    if (!OneOffTrackOn()) {
        return;
    }
    u64 ps_hash = 0;
    if (regs.stage_enable.IsStageEnabled(u32(Shader::HwStage::Fragment))) {
        if (const auto* pgm = regs.ProgramForStage(u32(Shader::HwStage::Fragment));
            pgm && pgm->Address<u32*>()) {
            ps_hash = AmdGpu::GetParams(*pgm).hash;
        }
    }
    for (const OneOffHit& hit : one_off_hits) {
        auto [it, first] = one_off_watch.try_emplace(hit.address);
        if (first) {
            if (one_off_watch.size() > 4096) {
                one_off_watch.erase(it);
                continue;
            }
            it->second.hit = hit;
            it->second.frame = frame;
            it->second.ps_hash = ps_hash;
            it->second.skipped = skipped;
        }
        it->second.skipped &= skipped;
        ++it->second.waits;
        if (it->second.frame == frame) {
            ++it->second.draws;
        }
    }
    one_off_hits.clear();
}

#ifdef SHADGT_DIAGNOSTICS
// PERF-GTS-493, DIAG-SGT-071: the race report is diagnostic only (its one reader is the log
// line), so it is built, writers and reader together, in diagnostics builds only.
void NativeRenderer::NoteRaceMissing(const AmdGpu::Regs& regs) {
    u64 ps_hash = 0;
    if (regs.stage_enable.IsStageEnabled(u32(Shader::HwStage::Fragment))) {
        if (const auto* pgm = regs.ProgramForStage(u32(Shader::HwStage::Fragment));
            pgm && pgm->Address<u32*>()) {
            ps_hash = AmdGpu::GetParams(*pgm).hash;
        }
    }
    for (const OneOffHit& hit : one_off_hits) {
        if (race_missing.size() >= 4096 && !race_missing.contains(hit.address)) {
            continue;
        }
        auto [it, first] = race_missing.try_emplace(hit.address);
        if (first) {
            it->second.hit = hit;
            it->second.frame = frame;
            it->second.ps_hash = ps_hash;
        }
        ++it->second.skips;
        // DIAG-SGT-071: a read is counted from the last skip on (what it reads is that stale).
        it->second.last_skip = frame;
        it->second.first_read = 0;
        it->second.last_read = 0;
        it->second.read_frames = 0;
    }
}

void NativeRenderer::CheckRaceMissing() {
    std::erase_if(race_missing, [&](auto& item) {
        const Native::ImageEntry* entry = registry->FindExisting(
            item.first, [](const Native::ImageEntry& e) { return !e.from_cpu && e.image != nullptr; });
        if (!entry) {
            return false;
        }
        if (entry->written_frame.load(std::memory_order_relaxed) > item.second.frame) {
            return true;
        }
        // DIAG-SGT-071: whether the game reads the picture it could not draw (then a stale or
        // empty picture is on screen) or never does (the skip cost nothing), and when. Reads
        // and skips are known by frame, so a read in the frame of the last skip counts: one-off
        // pictures are usually drawn and then sampled in the same frame, the very case to see.
        // A read earlier in that frame, before the skip, counts too; it is rare, and that read
        // also saw a picture the frame did not draw. A draw count per skip and per read would
        // tell the two apart, at the cost of one more counter on every draw.
        auto& missing = item.second;
        const u64 read = entry->race_read_frame;
        if (read >= missing.last_skip && read != missing.last_read) {
            if (missing.first_read == 0) {
                missing.first_read = read;
            }
            missing.last_read = read;
            ++missing.read_frames;
        }
        return false;
    });
    const bool in_race = RytyGtsInRace();
    const bool running = RytyRaceRunning();
    const auto now = std::chrono::steady_clock::now();
    const bool session_ended = race_missing_state.in_race && !in_race;
    const bool ended = session_ended || (race_missing_state.running && !running);
    const bool periodic = in_race && !race_missing.empty() &&
                          now - race_missing_state.last >= std::chrono::seconds{60};
    race_missing_state.in_race = in_race;
    race_missing_state.running = running;
    if ((!ended && !periodic) || race_missing.empty()) { // nothing missing: no line
        return;
    }
    race_missing_state.last = now;
    std::string list;
    u32 shown = 0;
    for (const auto& [address, missing] : race_missing) {
        if (shown++ == 24) {
            list += " ...";
            break;
        }
        const auto& h = missing.hit;
        // DIAG-SGT-071: and whether it was read from the frame of its last skip on.
        const std::string read =
            missing.first_read == 0
                ? std::string{"not read since"}
                : fmt::format("read since (frames {} to {}, {} seen)", missing.first_read,
                              missing.last_read, missing.read_frames);
        list += fmt::format(" {:#x} {} {}x{} format {}/{} ps {:#x}, skipped {} times from frame "
                            "{} to {}, {};",
                            address, h.depth ? std::string{"depth"} : fmt::format("color{}", h.cb), h.pitch,
                            h.height, h.format, h.number_format, missing.ps_hash, missing.skips,
                            missing.frame, missing.last_skip, read);
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-GTS-493 {}: {} one-off pictures skipped in the race and not drawn since{}{}",
                session_ended ? "end of the race session"
                : ended       ? "race stopped (pause, retry or finish)"
                              : "race report (60 s)",
                race_missing.size(),
                list.empty() ? "" : ":", list);
    if (ended && !in_race) {
        race_missing.clear(); // a new session's pictures are its own
    }
}
#endif // SHADGT_DIAGNOSTICS

void NativeRenderer::CheckOneOffs() {
    if (!OneOffTrackOn() || one_off_watch.empty()) {
        return;
    }
    std::erase_if(one_off_watch, [&](const auto& item) {
        const auto& [address, watch] = item;
        const Native::ImageEntry* entry = registry->FindExisting(
            address, [](const Native::ImageEntry& e) { return !e.from_cpu && e.image != nullptr; });
        const u64 written = entry ? entry->written_frame.load(std::memory_order_relaxed) : 0;
        const u64 sampled = entry ? entry->sampled_frame.load(std::memory_order_relaxed) : 0;
        size_t outcome;
        if (written > watch.frame) {
            const u64 after = written - watch.frame;
            outcome = after <= 1 ? 0 : after <= 4 ? 1 : after <= 16 ? 2 : after <= 64 ? 3 : 4;
        } else if (sampled > watch.frame) {
            if (OneOffKeptRule() && frame - watch.frame <= OneOffRedrawGrace) {
                return false; // FIX-GT7-149: still watched, a redraw within the grace clears it
            }
            outcome = 5;
        } else if (frame - watch.frame > 300) {
            outcome = 6;
        } else {
            return false; // still watched
        }
        const auto& hit = watch.hit;
        if (OneOffLearnOn()) {
            // PERF-GT7-023: what its kind learns. A picture whose draws were all skipped proves
            // nothing when redrawn (nothing waited), only when sampled first.
            const bool was_exempt = OneOffExempt(hit);
            auto& seen = one_off_kinds[KindOf(hit)];
            auto& here = one_off_places[{address, KindOf(hit)}];
            auto& family = one_off_places[{address, FamilyOf(KindOf(hit))}];
            if (outcome <= 4 && !watch.skipped) {
                ++seen.safe;
                ++here.safe;
                ++family.safe;
                one_off_kinds_changed = true;
            } else if (outcome == 5) {
                ++seen.harmful;
                ++here.harmful;
                ++family.harmful;
                if (was_exempt) {
                    LOG_WARNING(Render_Vulkan,
                                "PERF-GT7-023: picture {:#x} ({} {}x{} format {}/{}) sampled "
                                "before its redraw{}: it waits again",
                                address, hit.depth ? "depth" : "color", hit.pitch, hit.height,
                                hit.format, hit.number_format,
                                watch.skipped ? " after a skipped draw" : "");
                }
                one_off_kinds_changed = true;
            }
        }
        if (!OneOffDiagOn()) {
            return true;
        }
        const size_t why = hit.never ? 0 : 1;
        ++one_off_stats.pictures[why][outcome];
        one_off_stats.waits[why][outcome] += watch.waits;
        static constexpr std::array<const char*, 7> Outcomes{
            "redrawn", "redrawn", "redrawn", "redrawn", "redrawn", "sampled first", "neither"};
        LOG_WARNING(Render_Vulkan,
                    "DIAG-GT7-008 picture {:#x} {}{} {}x{} slices {} samples {} format {}/{} tile "
                    "{} ps {:#x} {} first frame {} draws {} waits {}: {} after {} frames",
                    address, hit.depth ? "depth" : "color", hit.depth ? "" : std::to_string(hit.cb),
                    hit.pitch, hit.height, hit.slices, hit.samples, hit.format, hit.number_format,
                    hit.tile, watch.ps_hash, hit.never ? "never" : "gap", watch.frame, watch.draws,
                    watch.waits, Outcomes[outcome],
                    outcome <= 4 ? written - watch.frame
                                 : (outcome == 5 ? sampled - watch.frame : frame - watch.frame));
        return true;
    });
}

std::string NativeRenderer::OneOffText() {
    u64 total = 0;
    for (const auto& row : one_off_stats.pictures) {
        for (const u64 n : row) {
            total += n;
        }
    }
    if (total == 0 && one_off_watch.empty()) {
        return {};
    }
    const auto row = [&](size_t why) {
        const auto& p = one_off_stats.pictures[why];
        const auto& w = one_off_stats.waits[why];
        return fmt::format("redrawn after 1 frame {} ({} waits), 2-4 {} ({}), 5-16 {} ({}), 17-64 {} "
                           "({}), 65-300 {} ({}); sampled in a later frame before any redraw {} "
                           "({}); neither in 300 frames {} ({})",
                           p[0], w[0], p[1], w[1], p[2], w[2], p[3], w[3], p[4], w[4], p[5], w[5],
                           p[6], w[6]);
    };
    std::string text = fmt::format("pictures FIX-198 waited for, never drawn: {}; not drawn for 64 "
                                   "frames: {}; {} still watched",
                                   row(0), row(1), one_off_watch.size());
    one_off_stats = {};
    return text;
}

// FIX-GT7-109: a frame's wait for one-off pipelines in play (0: as at loads).
static u64 PlayBudgetNs() {
    static const u64 ns = [] {
        u64 ms = 12;
        if (const char* env = std::getenv("SHADGT_ONE_OFF_PLAY_BUDGET_MS"); env && *env) {
            ms = std::strtoull(env, nullptr, 10);
        }
        return ms * 1000000ull;
    }();
    return ns;
}

bool NativeRenderer::OneOffBudgetLeft() {
    // FIX-GT7-102: on a first GT7 race load (every shader new) one frame lasted 185 s: about
    // 5,000 draws into ~20 new pictures waited for their pipelines (FIX-198), one after the
    // other, as each draw's GPU work had to finish before the command stream went on. DIAG-GT7-008
    // then saw nearly all of those pictures redrawn the very next frame (0 or 1 not redrawn within
    // 300 frames, 3 or 4 sampled before their redraw). A frame now waits that long at most; its
    // other one-off draws are skipped and show as their pipelines arrive, as in keep-going mode.
    // In play the pipelines are usually known and the budget is not reached.
    static const u64 budget_ns = [] {
        u64 ms = 40; // FIX-GT7-109: 250 before, with waits as long as a compile
        if (const char* env = std::getenv("SHADGT_ONE_OFF_BUDGET_MS"); env && *env) {
            ms = std::strtoull(env, nullptr, 10);
        }
        return ms * 1000000ull;
    }();
    if (budget_ns == 0) {
        return true;
    }
    if (one_off_budget_frame != frame) {
        one_off_budget_frame = frame;
        one_off_wait_ns_frame = 0;
        // FIX-GT7-109: in play (the game at 15 frames a second or more) a frame's one-off draws
        // wait SHADGT_ONE_OFF_PLAY_BUDGET_MS in all (12 by default), never for a whole compile:
        // a new track's race start had frames of 400-940 ms (translations and pipelines of
        // one-off pictures), races 60-120 ms ones. Loads (slow frames) keep the budget above.
        // The game's own frame count, over half a second or more.
        const auto now = std::chrono::steady_clock::now();
        const u64 game_frames = Common::GetGameFrameTotals().frames;
        if (one_off_rate_since == std::chrono::steady_clock::time_point{}) {
            one_off_rate_since = now;
            one_off_rate_frames = game_frames;
        } else if (now - one_off_rate_since >= std::chrono::milliseconds{500}) {
            const double seconds = std::chrono::duration<double>(now - one_off_rate_since).count();
            // 15 frames a second, as FIX-GT7-109's race state: a slower PC races at 20-25.
            one_off_interactive = double(game_frames - one_off_rate_frames) / seconds >= 15.0 ||
                                  g_game_in_play.load(std::memory_order_relaxed);
            one_off_rate_since = now;
            one_off_rate_frames = game_frames;
        }
    }
    return one_off_wait_ns_frame < (one_off_interactive ? PlayBudgetNs() : budget_ns);
}

std::chrono::steady_clock::time_point NativeRenderer::OneOffDeadline() {
    // FIX-GT7-109: every wait ends at the frame's budget (in play or at a load), so no frame
    // waits a whole compile (a race start had frames of 170-940 ms). SHADGT_ONE_OFF_BUDGET_MS=0:
    // unbounded at loads, as before FIX-GT7-102.
    static const u64 load_ns = [] {
        u64 ms = 40;
        if (const char* env = std::getenv("SHADGT_ONE_OFF_BUDGET_MS"); env && *env) {
            ms = std::strtoull(env, nullptr, 10);
        }
        return ms * 1000000ull;
    }();
    const u64 budget = one_off_interactive ? PlayBudgetNs() : load_ns;
    if (budget == 0) {
        return std::chrono::steady_clock::time_point::max();
    }
    const u64 left = budget > one_off_wait_ns_frame ? budget - one_off_wait_ns_frame : 0;
    return std::chrono::steady_clock::now() + std::chrono::nanoseconds{left};
}

// FIX-GT7-135: a texture (several levels) one of whose levels 1 and up is this target.
std::pair<VAddr, s32> NativeRenderer::TextureLevelOf(const VideoCore::ImageInfo& target) {
    std::pair<VAddr, s32> found{0, -1};
    registry->ForEachOverlapping(target.guest_address, target.guest_address + 1,
                                 [&](Native::ImageEntry& e) {
                                     if (found.second >= 1 || e.image == nullptr ||
                                         e.info.resources.levels <= 1) {
                                         return;
                                     }
                                     const Native::SourcePlace place = Native::PlaceOf(target, e.info);
                                     if (place.mip >= 1) {
                                         found = {e.info.guest_address, place.mip};
                                     }
                                 });
    return found;
}

bool NativeRenderer::DrawMustNotSkip(const AmdGpu::Regs& regs) {
    // FIX-198: GPU.compile_mode 2 (keep going) skips a draw while its new pipeline builds, so
    // the game never stops for a compile: what it draws shows a frame or so later, as it's drawn
    // again every frame. A draw into a picture that isn't drawn every frame (one drawn once and
    // kept: a texture the game renders for later frames, a cached shadow map, the first frame of
    // a new picture) would leave it missing for good, so such a draw waits for its pipeline. A
    // picture counts as drawn every frame when one of the last four frames drew into it.
    // SHADGT_NATIVE_WAIT_ONE_OFF=0 skips them too.
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WAIT_ONE_OFF");
        return !(env && env[0] == '0');
    }();
    if (!enabled) {
        one_off_hits.clear();
        return false;
    }
    // DIAG-220 (diagnosis, SHADGT_DIAG_ONE_OFF=1): why targets count as one-off: never drawn
    // into, or how many frames since they were last drawn into.
    static const bool diag = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_ONE_OFF");
        return env && env[0] == '1';
    }();
    const auto note = [&](u64 gap) {
        if (!diag) {
            return;
        }
        static std::array<u32, 6> buckets{}; // never, 5-8, 9-16, 17-64, 65-600, more
        static u64 report_frame = 0;
        const size_t i = gap == 0 ? 0 : gap <= 8 ? 1 : gap <= 16 ? 2 : gap <= 64 ? 3 : gap <= 600 ? 4 : 5;
        ++buckets[i];
        if (frame >= report_frame + 300) {
            report_frame = frame;
            LOG_WARNING(Render_Vulkan,
                        "DIAG-220: one-off targets in 300 frames: never drawn {}, last drawn 5-8 "
                        "frames ago {}, 9-16 {}, 17-64 {}, 65-600 {}, more {}",
                        buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], buckets[5]);
            buckets = {};
        }
    };
    one_off_hits.clear(); // DIAG-GT7-008
    one_off_texture_level = false; // FIX-GT7-135
    one_off_photo_output = false;
    one_off_never_drawn = false;   // FIX-SGT-307
    one_off_kept_shadow = false;   // FIX-GT7-153
    one_off_kept_shadow_first = false;
    bool target_recent = false; // FIX-GT7-153: the frame window as drawn_lately read it, last call
    OneOffHit described{};
    // FIX-GT7-131: a colour target counts as drawn lately only through a picture of its own memory
    // layout (pitch, texel size, tiling, samples). Another layout at the same address (GT7's scratch
    // pool holds a 1920x2160 menu backdrop, a pitch of 2048, where Scapes put a photo's 1920x1080
    // work picture, a pitch of 1920) made a draw into a layout never drawn skippable: at a photo's
    // first frames the work picture's draw was skipped for its new pipeline, the frames' average
    // read the pool's memory instead (small RGBA8 menu pictures read as RGBA16F: huge values, NaN)
    // and kept them to the end: noise blocks in every first photo. SHADGT_NATIVE_ONE_OFF_LAYOUT=0:
    // any picture at the address, as before.
    static const bool same_layout_on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_ONE_OFF_LAYOUT");
        return !(env && env[0] == '0');
    }();
    // Out of play only (FIX-GT7-109): in a Monza race the rule made draws into GT7's scratch pool
    // (0x100a0b0000, other layouts drawn there every frame) wait for new pipelines: 40-60 ms
    // frames, and a 1.36 s one where FIX-GT7-121 knew the kind as harmful and the wait had no
    // bound. In play another layout at the address counts again, as before; a draw skipped into a
    // layout no picture has still leaves its target empty (in Draw), which kept the photos clean.
    // FIX-SGT-049: a cold photo capture skipped both the full image and its preview.
    // Both photo editors reuse render-target memory. A previously drawn layout at the same
    // address or a fast editor frame does not make this first write safe to skip.
    static const bool wait_photo = [] {
        const char* value = std::getenv("SHADGT_PHOTO_PIPELINE_WAIT");
        return !(value && value[0] == '0');
    }();
    const bool photo = wait_photo && RytyGtsPhotoMode() && !RytyGtsInRace();
    const bool same_layout = same_layout_on && (photo || !g_game_in_play.load(std::memory_order_relaxed));
    const VideoCore::ImageInfo* layout = nullptr;
    // FIX-GT7-135: a colour target never drawn into that is a level (1 and up) of a texture the
    // game samples is drawn once, when the game builds the texture's levels: skipped, the level
    // stays empty for good, whatever PERF-GT7-023 learned of its kind. A Scapes location whose
    // backdrop is a 6024x4016 RGBA16F texture of 5 levels (the salt flat) has its levels 1-4
    // drawn at the load, each from the level above; on a PC whose races had taught that RGBA16F
    // targets of 2048x1024, 1024x512 and 512x256 may be skipped (redrawn every frame there),
    // levels 2-4 were skipped and stayed empty: the editor, which reads the smaller levels, showed
    // the location at about an eighth of its brightness, the photo (level 0) did not. The harm
    // was never learned: the texture reads its levels' memory, not those targets. Such a draw
    // is not exempted by its kind and, out of play, waits whatever the budget; in play
    // (FIX-GT7-109) it keeps the frame's budget. SHADGT_NATIVE_TEXTURE_LEVEL_WAIT=0: as before.
    static const bool texture_levels = [] {
        const char* env = std::getenv("SHADGT_NATIVE_TEXTURE_LEVEL_WAIT");
        return !(env && env[0] == '0');
    }();
    // FIX-SGT-307: out of play, a colour target that nothing has drawn yet is filled by one draw
    // and by nothing else: a menu's render-to-texture pass (GT7's Used Cars card photos, 360x203,
    // drawn once as the screen opens). The kind's exemption (PERF-GT7-023) was learned on pictures
    // other targets redraw every frame; this target is not one of them, and dropping its only draw
    // leaves it empty for every later read (the cards came out flat grey). Such a draw waits for
    // its pipeline whatever the frame's budget, as FIX-GT7-135's texture levels and FIX-GT7-153's
    // kept shadow maps do. In play it keeps the budget (FIX-GT7-109: no frame waits a whole
    // compile). SHADGT_NATIVE_FRESH_TARGET_WAIT=0: as before.
    static const bool fresh_wait = [] {
        const char* env = std::getenv("SHADGT_NATIVE_FRESH_TARGET_WAIT");
        return !(env && env[0] == '0');
    }();
    s32 target_cb = -1; // FIX-GT7-135: the colour buffer drawn_lately looks at (-1: depth)
    const auto drawn_lately = [&](VAddr address) {
        target_recent = false; // FIX-GT7-153
        const Native::ImageEntry* entry = registry->FindExisting(
            address, [&](const Native::ImageEntry& e) {
                return !e.from_cpu && e.image != nullptr &&
                       (!layout || (e.info.pitch == layout->pitch &&
                                    e.info.num_bits == layout->num_bits &&
                                    e.info.tile_mode == layout->tile_mode &&
                                    e.info.num_samples == layout->num_samples));
            });
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only (the search is the line's)
        if (!entry && layout && registry->FindExisting(address, [](const Native::ImageEntry& e) {
                return !e.from_cpu && e.image != nullptr;
            })) {
            static std::atomic<u32> layout_logged{};
            if (const u32 n = layout_logged++; n < 64 || n % 500 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-GT7-131: a draw into {:#x} (pitch {}, {} bits, tile {}) waits for its "
                            "pipeline: only other layouts were drawn there (frame {}, {} so far)",
                            address, layout->pitch, layout->num_bits, u32(layout->tile_mode), frame,
                            n + 1);
            }
        }
#endif
        if (photo && target_cb >= 0 &&
            (!entry || entry->write_version.load(std::memory_order_relaxed) == 0)) {
            one_off_photo_output = true;
            return false;
        }
        if (!entry) {
            note(0);
            if (OneOffTrackOn()) {
                described.address = address;
                described.never = true;
                one_off_hits.push_back(described);
            }
            if (texture_levels && target_cb >= 0) {
                // The target's description is made here only, for a target never drawn into
                // (out of play FIX-GT7-131 made it already), not for every draw without its
                // pipeline.
                std::optional<VideoCore::ImageInfo> made;
                if (!layout) {
                    made.emplace(regs.color_buffers[target_cb],
                                 r.liverpool->DrawCbExtent(u32(target_cb)));
                }
                const VideoCore::ImageInfo& target = layout ? *layout : *made;
                if (const auto [texture, mip] = TextureLevelOf(target); mip >= 1) {
                    one_off_texture_level = true;
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                    static std::atomic<u32> level_logged{};
                    if (const u32 n = level_logged++; n < 64 || n % 500 == 0) {
                        LOG_WARNING(Render_Vulkan,
                                    "FIX-GT7-135: a draw into {:#x} {}x{}, level {} of the texture "
                                    "at {:#x}, never drawn, waits for its pipeline (frame {}, {} "
                                    "so far)",
                                    address, target.size.width, target.size.height, mip, texture,
                                    frame, n + 1);
                    }
#endif
                    return false; // FIX-GT7-135: whatever its kind
                }
            }
            if (fresh_wait && target_cb >= 0 &&
                !g_game_in_play.load(std::memory_order_relaxed)) {
                one_off_never_drawn = true;
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
                static std::atomic<u32> fresh_logged{};
                if (const u32 n = fresh_logged++; n < 64 || n % 500 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-SGT-307: a draw into {:#x} waits for its pipeline: its target "
                                "starts empty, and only this draw fills it (frame {}, {} so far)",
                                address, frame, n + 1);
                }
#endif
                return false; // FIX-SGT-307: whatever its kind, out of play
            }
            return OneOffExempt(described); // never drawn into; PERF-GT7-023: unless its kind
        }
        // FIX-GT7-130: a picture a fill rewrote whole, with nothing drawn into it since: skipped,
        // the draw would leave the fill (black), not the last frame's picture as a skip usually
        // does. GT7's Scapes clear a work picture at a photo's last frame and draw the photo's
        // result into it, once, before filtering it into the photo: with that draw's pipeline
        // new, it was skipped and every first photo of a game came out black (the second, its
        // pipeline built, did not). Such a draw waits as a one-off draw does, within its frame's
        // budget (FIX-GT7-102/109). SHADGT_NATIVE_WAIT_AFTER_FILL=0: as before.
        static const bool after_fill = [] {
            const char* env = std::getenv("SHADGT_NATIVE_WAIT_AFTER_FILL");
            return !(env && env[0] == '0');
        }();
        if (after_fill && registry->FilledWhole(address, entry->info.guest_size)) {
            one_off_photo_output = photo && target_cb >= 0;
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            static std::atomic<u32> fill_logged{};
            if (const u32 n = fill_logged++; n < 64 || n % 500 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-GT7-130: a draw into {:#x} {}x{}, filled whole and not drawn "
                            "since, waits for its pipeline (frame {}, {} so far)",
                            address, entry->info.size.width, entry->info.size.height, frame, n + 1);
            }
#endif
            return false;
        }
        const u64 last = entry->written_frame.load(std::memory_order_relaxed);
        const u64 earlier =
            last < frame ? last : entry->written_frame_before.load(std::memory_order_relaxed);
        // PERF-165: a picture drawn into within the last 64 frames is redrawn regularly (GT7
        // redraws some every 9-64 frames: DIAG-220 counted up to 983 such draws in 300 frames,
        // and they waited for new pipelines as one-off pictures); a skipped draw shows at its next
        // redraw. Never-drawn pictures still wait. SHADGT_NATIVE_ONE_OFF_FRAMES=4: as before.
        static const u64 window = [] {
            const char* env = std::getenv("SHADGT_NATIVE_ONE_OFF_FRAMES");
            return env && *env ? std::strtoull(env, nullptr, 10) : u64{64};
        }();
        const bool lately = earlier != 0 && frame - earlier <= window;
        target_recent = lately; // FIX-GT7-153
        if (!lately) {
            note(earlier == 0 ? 0 : frame - earlier);
            if (OneOffTrackOn()) {
                described.address = address;
                described.never = earlier == 0;
                one_off_hits.push_back(described);
            }
        }
        // FIX-SGT-307: a picture that exists but has never been drawn (its written frame still 0:
        // made by a bind, or by FIX-GT7-131's clearing) is in the same case as one no picture has
        // at all: this draw is the only one that fills it. GT7's Used Cars card photos are drawn
        // so, once, as the screen opens, and a skip left them flat grey.
        if (!lately && earlier == 0 && fresh_wait && target_cb >= 0 &&
            !g_game_in_play.load(std::memory_order_relaxed)) {
            one_off_never_drawn = true;
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
            static std::atomic<u32> never_logged{};
            if (const u32 n = never_logged++; n < 64 || n % 500 == 0) {
                LOG_WARNING(Render_Vulkan,
                            "FIX-SGT-307: a draw into {:#x} {}x{} waits for its pipeline: nothing "
                            "has been drawn there yet, and only this draw fills it (frame {}, {} "
                            "so far)",
                            address, entry->info.size.width, entry->info.size.height, frame,
                            n + 1);
            }
#endif
            return false;
        }
        return lately || OneOffExempt(described); // PERF-GT7-023
    };
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            const auto& col_buf = regs.color_buffers[cb];
            if (OneOffTrackOn() && col_buf) {
                described = {.depth = false,
                             .cb = cb,
                             .pitch = col_buf.Pitch(),
                             .height = col_buf.Height(),
                             .slices = col_buf.NumSlices(),
                             .samples = col_buf.NumSamples(),
                             .format = u32(col_buf.GetDataFmt()),
                             .number_format = u32(col_buf.GetNumberFmt()),
                             .tile = u32(col_buf.GetTileMode())};
            }
            if (col_buf && regs.color_target_mask.GetMask(cb) != 0) {
                std::optional<VideoCore::ImageInfo> info;
                if (same_layout) {
                    info.emplace(col_buf, r.liverpool->DrawCbExtent(cb)); // FIX-GT7-131
                }
                layout = info ? &*info : nullptr;
                target_cb = s32(cb); // FIX-GT7-135
                const bool lately = drawn_lately(col_buf.Address());
                layout = nullptr;
                target_cb = -1;
                if (!lately) {
                    return true;
                }
            }
        }
    }
    if (OneOffTrackOn() && regs.depth_buffer.DepthValid()) {
        const auto& db = regs.depth_buffer;
        described = {.depth = true,
                     .pitch = db.Pitch(),
                     .height = db.Height(),
                     .slices = regs.depth_view.NumSlices(),
                     .samples = db.NumSamples(),
                     .format = u32(db.z_info.format),
                     .tile = u32(db.GetTileMode())};
    }
    if (regs.depth_control.depth_enable && regs.depth_control.depth_write_enable &&
        regs.depth_buffer.DepthValid()) {
        const bool lately = drawn_lately(regs.depth_buffer.DepthAddress());
        if (KeptShadowMapTarget(regs)) {
            // FIX-GT7-153: waits whatever its kind; without a deadline at its first drawing.
            one_off_kept_shadow = true;
            one_off_kept_shadow_first = !target_recent;
            return true;
        }
        if (!lately) {
            return true;
        }
    }
    return false;
}

} // namespace Vulkan
