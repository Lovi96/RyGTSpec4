// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/shader_capture.h"

#if defined(RYTY_GPU) && defined(_WIN32)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "video_core/cache_storage.h"
#include "common/read_capture.h"
#include "common/thread.h"
#include "video_core/amdgpu/regs_shader.h"

namespace Vulkan {
bool RytyRaceRunning(); // GAME-006, ryty_game_patch.cpp
bool RytyIdleDemo();    // FEAT-SGT-387, ryty_game_patch.cpp
} // namespace Vulkan

namespace Vulkan::ShaderCapture {
namespace {

// FEAT-SGT-387: a race the player drives: GT7's idle demo is none (the capture scans through it).
bool PlayerRace() {
    return RytyRaceRunning() && !RytyIdleDemo();
}

using Clock = std::chrono::steady_clock;

constexpr size_t Chunk = size_t{4} << 20;
constexpr size_t Footer = sizeof(AmdGpu::BinaryInfo);
constexpr u64 MaxProgram = u64{4} << 20; // larger lengths in a footer are not code
constexpr u32 Tries = 3;                 // scans that may fail to copy a program before it is left out

struct Pending {
    u32 bytes; // the largest code its records name
    u32 failures;
};

std::filesystem::path g_programs_dir; // set before the thread starts
std::filesystem::path g_manifest_dir;
std::filesystem::path g_capture_dir;

// Scans asked by ScanNowAndWait.
std::mutex g_request_mutex;
std::condition_variable g_request_cv;
u64 g_requested = 0; // under g_request_mutex
u64 g_served = 0;
bool g_last_scanned = false;
std::atomic<double> g_last_scan_seconds{0.0};
std::atomic<bool> g_running{false};
std::atomic<u64> g_unserved{0};

bool ReadableView(const MEMORY_BASIC_INFORMATION& mbi) {
    const DWORD prot = mbi.Protect & 0xff;
    return mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED && !(mbi.Protect & PAGE_GUARD) &&
           !(mbi.Protect & (PAGE_NOCACHE | PAGE_WRITECOMBINE)) && // video memory views: never read
           (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READ ||
            prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY ||
            prot == PAGE_EXECUTE_WRITECOPY);
}

// The manifest's programs whose code this PC lacks, with the size their records name.
std::unordered_map<u64, Pending> ReadPending(u64& bound) {
    std::unordered_map<u64, Pending> pending;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(g_manifest_dir, ec)) {
        const auto name = entry.path().filename().string();
        if (name.size() != 16 + 1 + 16 + 4 || !name.ends_with(".rec") || name[16] != '-') continue;
        // The header every record format starts with: magic, version, stages, hash, code hash, words.
        u8 head[40];
        std::FILE* f = std::fopen(entry.path().string().c_str(), "rb");
        if (!f) continue;
        const bool read = std::fread(head, 1, sizeof(head), f) == sizeof(head);
        std::fclose(f);
        if (!read || std::memcmp(head, "RYGTMAN1", 8) != 0) continue;
        u64 hash;
        u32 words;
        std::memcpy(&hash, head + 20, 8);
        std::memcpy(&words, head + 36, 4);
        if (words == 0 || u64{words} * 4 > MaxProgram) continue;
        auto& one = pending[hash];
        one.bytes = std::max(one.bytes, words * 4);
    }
    // Code already here: captured before (programs folder) or written when this PC translated it.
    for (const auto* dir : {&g_programs_dir, &g_capture_dir}) {
        for (const auto& entry : std::filesystem::directory_iterator(*dir, ec)) {
            const auto name = entry.path().filename().string();
            if (name.size() >= 16 && (name.ends_with(".bin") || name.ends_with(".code"))) {
                pending.erase(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
            }
        }
    }
    bound = 16u << 20; // a margin for footers that name a little more than the records
    for (const auto& [hash, one] : pending) bound += one.bytes;
    return pending;
}

// Copies one program's code to <hash>.bin (written aside, then renamed: a cut file is never left).
// False when its start isn't found or memory can't be read; `write_failed` on a file error.
bool Capture(u64 hash, u32 length, u64 footer, bool& write_failed) {
    const u64 back = std::min<u64>(u64{length} + 0x10000, MaxProgram);
    const u64 low = (footer > back ? footer - back : 0) & ~u64{0xff};
    const u64 first = footer & ~u64{0xff};
    if (first <= low || length < 8 || length % 4 != 0) return false;
    std::vector<u32> block(size_t(first - low) / 4 + 2);
    if (!Core::RytyMemory::GuardedCopy(block.data(), reinterpret_cast<const void*>(low),
                                       block.size() * 4)) {
        return false;
    }
    const auto start = FindProgramStart(block, low, footer);
    if (!start) return false;
    std::vector<u32> code(length / 4);
    if (!Core::RytyMemory::GuardedCopy(code.data(), reinterpret_cast<const void*>(*start), length)) {
        return false;
    }
    const auto file = g_programs_dir / fmt::format("{:016x}.bin", hash);
    auto aside = file;
    aside += ".part";
    std::FILE* f = std::fopen(aside.string().c_str(), "wb");
    if (!f) {
        write_failed = true;
        return false;
    }
    const bool ok = std::fwrite(code.data(), 4, code.size(), f) == code.size();
    const bool closed = std::fclose(f) == 0;
    std::error_code ec;
    if (ok && closed) std::filesystem::rename(aside, file, ec);
    if (!ok || !closed || ec) {
        std::filesystem::remove(aside, ec);
        write_failed = true;
        return false;
    }
    return true;
}

struct Totals {
    u64 captured = 0, failed = 0, left_out = 0, bytes = 0, bound = 0;
    bool stopped = false; // a write failed or the bound was reached
};

// One pass over the guest arena's mapped, committed, readable views, where every program was found
// (DIAG-SGT-074). Each 4 MB chunk is checked again just before it is read, and read through Ryty's
// guarded copy: a range the game unmaps or protects meanwhile is skipped.
void Scan(std::unordered_map<u64, Pending>& pending, Totals& totals, std::vector<u8>& buffer) {
    const auto& sig = AmdGpu::BinaryInfo::signature_ref;
    const auto [arena_low, arena_high] = Core::RytyMemory::GuestArena();
    u8* address = reinterpret_cast<u8*>(arena_low);
    MEMORY_BASIC_INFORMATION mbi{};
    while (!pending.empty() && !totals.stopped &&
           reinterpret_cast<u64>(address) < arena_high &&
           VirtualQuery(address, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        u8* const base = static_cast<u8*>(mbi.BaseAddress);
        const size_t size = mbi.RegionSize;
        if (ReadableView(mbi) && size >= Footer) {
            for (size_t offset = 0; offset < size && !pending.empty(); offset += Chunk) {
                if (PlayerRace()) return; // never during a race, not even to finish a pass
                MEMORY_BASIC_INFORMATION now{};
                if (VirtualQuery(base + offset, &now, sizeof(now)) != sizeof(now) || !ReadableView(now)) {
                    continue;
                }
                size_t length = std::min(Chunk + Footer, size - offset); // a footer read whole
                length = std::min(length, size_t(static_cast<u8*>(now.BaseAddress) + now.RegionSize -
                                                  (base + offset)));
                if (length < Footer || !Core::RytyMemory::GuardedCopy(buffer.data(), base + offset, length)) {
                    continue;
                }
                const u8* p = buffer.data();
                const u8* const last = buffer.data() + std::min(Chunk, length - Footer + 1);
                while (p < last) {
                    p = static_cast<const u8*>(std::memchr(p, sig[0], size_t(last - p)));
                    if (!p) break;
                    if (std::memcmp(p, sig.data(), sig.size()) == 0) {
                        AmdGpu::BinaryInfo info;
                        std::memcpy(&info, p, sizeof(info));
                        const auto it = info.Valid() ? pending.find(info.shader_hash) : pending.end();
                        if (it != pending.end() && info.length != 0 && info.length <= MaxProgram) {
                            if (totals.bytes + info.length > totals.bound) {
                                totals.stopped = true;
                                LOG_WARNING(Render_Vulkan, "FEAT-SGT-117: the capture stops at {} MB, "
                                            "what the records name", totals.bound >> 20);
                                return;
                            }
                            bool write_failed = false;
                            const u64 footer = reinterpret_cast<u64>(base + offset) + u64(p - buffer.data());
                            if (Capture(it->first, u32(info.length), footer, write_failed)) {
                                ++totals.captured;
                                totals.bytes += info.length;
                                pending.erase(it);
                            } else if (write_failed) {
                                totals.stopped = true;
                                LOG_WARNING(Render_Vulkan, "FEAT-SGT-117: the capture stops: {} can't be "
                                            "written", g_programs_dir.string());
                                return;
                            } else if (++it->second.failures >= Tries) {
                                ++totals.left_out;
                                pending.erase(it);
                            } else {
                                ++totals.failed;
                            }
                        }
                    }
                    ++p;
                }
            }
        }
        u8* const next = base + size;
        if (reinterpret_cast<uintptr_t>(next) <= reinterpret_cast<uintptr_t>(base)) break;
        address = next;
    }
}

void Loop() {
    Common::SetCurrentThreadName("shadGT:ShaderCapture");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    Totals totals;
    auto pending = ReadPending(totals.bound);
    const size_t wanted = pending.size();
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-117: preparation: {} recorded programs without code here, up "
                "to {} MB, captured into {}", wanted, totals.bound >> 20, g_programs_dir.string());
    std::error_code ec;
    std::filesystem::create_directories(g_programs_dir, ec);
    std::vector<u8> buffer(Chunk + Footer);
    // Between scans, at least 2 s and three times the last scan: a quarter of a core at most.
    constexpr auto Period = std::chrono::seconds{2};
    auto next_scan = Clock::now();
    auto next_report = Clock::now() + std::chrono::seconds{30};
    u64 reported = ~u64{0};
    for (;;) {
        u64 asked = 0;
        {
            std::unique_lock lk{g_request_mutex};
            g_request_cv.wait_until(lk, std::min(next_scan, next_report),
                                    [] { return g_requested > g_served; });
            if (g_requested > g_served) asked = g_requested;
        }
        bool scanned = false;
        if ((asked != 0 || Clock::now() >= next_scan) && !PlayerRace() && !pending.empty() &&
            !totals.stopped) {
            const auto started = Clock::now();
            Scan(pending, totals, buffer);
            const auto took = Clock::now() - started;
            g_last_scan_seconds.store(std::chrono::duration<double>(took).count(), std::memory_order_relaxed);
            next_scan = Clock::now() + std::max<Clock::duration>(Period, 3 * took);
            scanned = true;
        } else if (Clock::now() >= next_scan) {
            next_scan = Clock::now() + Period;
        }
        if (asked != 0) {
            {
                std::scoped_lock lk{g_request_mutex};
                g_served = asked;
                g_last_scanned = scanned;
            }
            g_request_cv.notify_all();
        }
        if (Clock::now() >= next_report || (pending.empty() && reported != totals.captured)) {
            next_report = Clock::now() + std::chrono::seconds{30};
            if (reported != totals.captured || pending.empty()) {
                reported = totals.captured;
                LOG_WARNING(Render_Vulkan, "FEAT-SGT-117: {} of {} programs captured ({} MB), {} left out "
                            "after {} tries, {} copies to try again, {} scans asked and not served in time",
                            totals.captured, wanted, totals.bytes >> 20, totals.left_out, Tries,
                            totals.failed, g_unserved.load(std::memory_order_relaxed));
            }
        }
    }
}

} // namespace

namespace {
// FEAT-SGT-322: SHADGT_PREPARE_SHADERS: 1 on, auto: on a fresh store (Start), else off. (Unset was auto, which put the tour's
// hooks and menu script into every game: races' loads hung now and then, FIX-SGT-426. The cause is not known.)
enum class TourMode { Off, On, Auto };
TourMode Mode() {
    static const TourMode mode = [] {
        const char* env = std::getenv("SHADGT_PREPARE_SHADERS");
        return !env ? TourMode::Off : env[0] == '1' ? TourMode::On : env[0] == 'a' ? TourMode::Auto : TourMode::Off;
    }();
    return mode;
}
constexpr size_t FreshStorePipelines = 500;
constexpr const char* TourStateFile = "rygt-prepare.txt";
std::atomic<bool> g_enabled{Mode() == TourMode::On};
std::mutex g_decision_mutex;
std::optional<std::pair<bool, bool>> g_decision; // allowed, fresh
std::function<void(bool, bool)> g_on_decided;
std::filesystem::path g_tour_state; // a pending store's state file, once Start found or wrote it
TourResumePoint g_tour_progress; // FEAT-SGT-324, under g_decision_mutex
std::mutex g_store_check_mutex;
std::function<TourStore()> g_store_check;

std::string ReadTourState(const std::filesystem::path& path) {
    std::string text;
    if (std::FILE* f = _wfopen(path.c_str(), L"rb")) {
        // FEAT-SGT-324: the whole file: a pending store's missed steps can make it long.
        char buffer[4096];
        for (size_t read; text.size() < (size_t{1} << 20) && (read = std::fread(buffer, 1, sizeof(buffer), f)) != 0;) {
            text.append(buffer, read);
        }
        std::fclose(f);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    return text;
}

bool WriteTourState(const std::filesystem::path& path, const char* state) {
    std::FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    const bool ok = std::fputs(state, f) >= 0;
    return std::fclose(f) == 0 && ok;
}

// Under no lock: reads the store's folder. Returns allowed, fresh.
std::pair<bool, bool> DecideTour(const std::filesystem::path& store_dir) {
    if (Mode() == TourMode::On) return {true, false};
    if (Mode() == TourMode::Off || store_dir.empty()) return {false, false};
    const auto state_path = store_dir / TourStateFile;
    const std::string state = ReadTourState(state_path);
    if (state == "done") {
        LOG_INFO(Render_Vulkan, "FEAT-SGT-322: this shader store's preparation has run: no tour");
        return {false, false};
    }
    if (state.starts_with("pending")) {
        g_tour_state = state_path;
        // FEAT-SGT-324: "pending <upto> of <steps> missed <step> <step>..."
        const char* text = state.c_str() + 7;
        char* after = nullptr;
        g_tour_progress.upto = static_cast<u32>(std::strtoul(text, &after, 10));
        if (const char* of = std::strstr(after, " of ")) {
            g_tour_progress.steps = static_cast<u32>(std::strtoul(of + 4, &after, 10));
        }
        if (const char* missed = std::strstr(after, "missed")) {
            text = missed + 6;
            for (;;) {
                const unsigned long step = std::strtoul(text, &after, 10);
                if (after == text) break;
                g_tour_progress.missed.push_back(static_cast<u32>(step));
                text = after;
            }
        }
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-322: this shader store's preparation hasn't run whole: the tour "
                                   "runs in the menus");
        return {true, false};
    }
    // PERF-SGT-443: the store's pipelines are in its pack; files are what an earlier build left.
    size_t pipelines = Storage::DataBase::Instance().CountBlobs(Storage::BlobType::PipelineKey, "g_");
    if (pipelines >= FreshStorePipelines) {
        LOG_INFO(Render_Vulkan, "FEAT-SGT-322: the shader store isn't fresh ({} pipelines): no tour "
                                "(SHADGT_PREPARE_SHADERS=1 runs it)", pipelines);
        return {false, false};
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it{store_dir, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.starts_with("g_") && it->path().extension() == ".key" && ++pipelines >= FreshStorePipelines) {
            LOG_INFO(Render_Vulkan, "FEAT-SGT-322: the shader store isn't fresh ({} pipelines or more): no tour "
                                    "(SHADGT_PREPARE_SHADERS=1 runs it)", FreshStorePipelines);
            return {false, false};
        }
    }
    if (!WriteTourState(state_path, "pending")) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-322: can't write {}: no tour", state_path.string());
        return {false, false};
    }
    g_tour_state = state_path;
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-322: a fresh shader store ({} pipelines): the tour runs in the menus",
                pipelines);
    return {true, true};
}
} // namespace

bool Enabled() {
    return g_enabled.load(std::memory_order_relaxed);
}

bool Wanted() {
    return Mode() != TourMode::Off;
}

void OnTourDecided(std::function<void(bool, bool)> decided) {
    std::unique_lock lock{g_decision_mutex};
    if (g_decision) {
        const auto [allowed, fresh] = *g_decision;
        lock.unlock();
        if (decided) decided(allowed, fresh);
        return;
    }
    g_on_decided = std::move(decided);
}

void NoteTourDone() {
    std::scoped_lock lock{g_decision_mutex};
    if (g_tour_state.empty()) return;
    if (WriteTourState(g_tour_state, "done")) {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-322: the preparation has run: {} says done", g_tour_state.string());
    }
    g_tour_state.clear();
    g_tour_progress = {};
}

TourResumePoint TourResume() {
    std::scoped_lock lock{g_decision_mutex};
    return g_tour_progress;
}

void NoteTourProgress(u32 upto, u32 steps, const std::vector<u32>& missed) {
    std::scoped_lock lock{g_decision_mutex};
    if (g_tour_state.empty() || (g_tour_progress.upto == upto && g_tour_progress.steps == steps &&
                                 g_tour_progress.missed == missed)) {
        return;
    }
    g_tour_progress = {upto, steps, missed};
    std::string text = fmt::format("pending {} of {}", upto, steps);
    if (!missed.empty()) {
        text += " missed";
        for (const u32 step : missed) text += fmt::format(" {}", step);
    }
    WriteTourState(g_tour_state, text.c_str());
}

void SetTourStoreCheck(std::function<TourStore()> check) {
    std::scoped_lock lock{g_store_check_mutex};
    g_store_check = std::move(check);
}

std::optional<TourStore> CheckTourStore() {
    std::scoped_lock lock{g_store_check_mutex};
    if (!g_store_check) return std::nullopt;
    return g_store_check();
}

void Start(const std::filesystem::path& programs_dir, const std::filesystem::path& manifest_dir,
           const std::filesystem::path& capture_dir, const std::filesystem::path& store_dir) {
    {
        static std::once_flag decide;
        std::call_once(decide, [&] {
            const auto [allowed, fresh] = DecideTour(store_dir);
            g_enabled.store(allowed, std::memory_order_relaxed);
            std::function<void(bool, bool)> decided;
            {
                std::scoped_lock lock{g_decision_mutex};
                g_decision = std::pair{allowed, fresh};
                decided = std::move(g_on_decided);
            }
            if (decided) decided(allowed, fresh);
        });
    }
    if (!Enabled()) return;
    static std::once_flag once;
    std::call_once(once, [&] {
        g_programs_dir = programs_dir;
        g_manifest_dir = manifest_dir;
        g_capture_dir = capture_dir;
        g_running.store(true, std::memory_order_release);
        std::thread(Loop).detach();
    });
}

void RequestScan() { // FEAT-SGT-385
    if (!g_running.load(std::memory_order_acquire)) return;
    std::scoped_lock lk{g_request_mutex};
    ++g_requested;
    g_request_cv.notify_all();
}

bool ScanNowAndWait(const std::function<bool()>& give_up) {
    if (!g_running.load(std::memory_order_acquire)) return false;
    // As long as the last scans took, with a margin: a slow PC scans slower, and waits longer.
    const double limit = std::max(5.0, 4.0 * g_last_scan_seconds.load(std::memory_order_relaxed));
    std::unique_lock lk{g_request_mutex};
    const u64 ticket = ++g_requested;
    g_request_cv.notify_all();
    // FEAT-SGT-323: in slices, so the caller can stop waiting (the game has commands to run).
    const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                             std::chrono::duration<double>(limit));
    while (g_served < ticket) {
        const auto slice = std::min<Clock::time_point>(deadline, Clock::now() + std::chrono::milliseconds(100));
        g_request_cv.wait_until(lk, slice, [ticket] { return g_served >= ticket; });
        if (g_served >= ticket) break;
        if (Clock::now() >= deadline || (give_up && give_up())) {
            g_unserved.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return g_last_scanned;
}

namespace {
std::atomic<bool> g_hold_translations{false}; // FEAT-SGT-127
std::atomic<bool> g_tour_part{false};         // FEAT-SGT-314: a part of the tour runs
std::atomic<u64> g_tour_refused{0};           // FEAT-SGT-314: its translations the walker refused
} // namespace

// FEAT-SGT-314: the tour records by default. Its draws are translated, recorded in the manifest and
// their pipelines stored, so a preparation adds what this PC never drew (every car with its
// interior, driver and rims, each course's load, the reward screen), not only the code of what was
// recorded before. Frames are held while it compiles, which a preparation run can afford.
// SHADGT_PREPARE_RECORD=0: the hold of FEAT-SGT-127 (nothing new translated while a part runs).
// FEAT-SGT-393: off unless SHADGT_PREPARE_RECORD=1. The tour is for each player's PC to build its
// own pipelines, not to record for others: without it, no boost of every core. FIX-SGT-398: what
// its loads draw is still translated (SHADGT_PREPARE_HOLD=1 holds it, as before).
bool RecordsDuringTour() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PREPARE_RECORD");
        return env && env[0] == '1';
    }();
    return Enabled() && on;
}

namespace {
std::mutex g_tour_boost_mutex;
std::function<void(bool)> g_tour_boost; // FEAT-SGT-316
} // namespace

void SetTourBoost(std::function<void(bool)> boost) {
    std::scoped_lock lock{g_tour_boost_mutex};
    g_tour_boost = std::move(boost);
}

void HoldTranslations(bool on) {
    on = on && Enabled();
    if (on) g_tour_refused.store(0, std::memory_order_relaxed);
    const bool was = g_tour_part.exchange(on, std::memory_order_relaxed);
    // FIX-SGT-398: the tour translates what its loads draw, recording or not, as play does: held
    // (FEAT-SGT-393), a store without a car's translations built nothing for it (2026-12-07, a cold
    // store: 25 cars, no builds). SHADGT_PREPARE_HOLD=1 holds them again.
    static const bool hold = [] {
        const char* env = std::getenv("SHADGT_PREPARE_HOLD");
        return env && env[0] == '1';
    }();
    g_hold_translations.store(on && hold && !RecordsDuringTour(), std::memory_order_relaxed);
    // FEAT-SGT-316: a part compiles on every core, as the splash precompile does. FEAT-SGT-401:
    // recording or not; a race (WatchPrepareRace) ends it until the menus.
    if (was != on) {
        std::scoped_lock lock{g_tour_boost_mutex};
        if (g_tour_boost) g_tour_boost(on);
    }
}

void NoteRefusedTranslation() {
    if (g_tour_part.load(std::memory_order_relaxed)) {
        g_tour_refused.fetch_add(1, std::memory_order_relaxed);
        NoteTourFailure(true); // FEAT-SGT-324: the draw's step
    }
}

u64 TakeTourRefusals() {
    return g_tour_refused.exchange(0, std::memory_order_relaxed);
}

u64 TourRefusals() {
    return g_tour_refused.load(std::memory_order_relaxed);
}

bool HoldsTranslations() {
    return g_hold_translations.load(std::memory_order_relaxed) && !PlayerRace();
}

} // namespace Vulkan::ShaderCapture

#else

#include <cstdlib>

#include "common/logging/log.h"
#include "video_core/cache_storage.h"

namespace Vulkan::ShaderCapture {
bool Enabled() {
    return false;
}
bool Wanted() {
    return false;
}
void OnTourDecided(std::function<void(bool, bool)> decided) {
    if (decided) decided(false, false);
}
void NoteTourDone() {}
TourResumePoint TourResume() {
    return {};
}
void NoteTourProgress(u32, u32, const std::vector<u32>&) {}
void SetTourStoreCheck(std::function<TourStore()>) {}
std::optional<TourStore> CheckTourStore() {
    return std::nullopt;
}
void Start(const std::filesystem::path&, const std::filesystem::path&, const std::filesystem::path&,
           const std::filesystem::path&) {
    const char* env = std::getenv("SHADGT_PREPARE_SHADERS");
    if (env && env[0] == '1') {
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-117: the preparation's capture runs only under Ryty on "
                                   "Windows; nothing is captured");
    }
}
bool ScanNowAndWait(const std::function<bool()>&) {
    return false;
}
void RequestScan() {}
void HoldTranslations(bool) {}
bool HoldsTranslations() {
    return false;
}
bool RecordsDuringTour() {
    return false;
}
void NoteRefusedTranslation() {}
u64 TakeTourRefusals() {
    return 0;
}
u64 TourRefusals() {
    return 0;
}
void SetTourBoost(std::function<void(bool)>) {}
} // namespace Vulkan::ShaderCapture

#endif

// FEAT-SGT-324: the tour's steps, its store's failures and the read-back's list (any platform: the
// writers call them; only Ryty's host sets a step).
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vulkan::ShaderCapture {
namespace {

constexpr s64 NoStep = -1;
constexpr s64 HostStep = -2; // a thread out of any job: the host's step
std::atomic<s64> g_tour_step{NoStep};
thread_local s64 t_tour_step = HostStep;

struct TourWrite {
    u32 step;
    std::function<bool()> read_back;
};
std::mutex g_tour_writes_mutex;
std::unordered_map<std::filesystem::path::string_type, TourWrite> g_tour_writes; // by path
std::vector<u32> g_tour_failed_steps; // under g_tour_writes_mutex
bool g_tour_failed_refused = false;

s64 CurrentStep() {
    return t_tour_step != HostStep ? t_tour_step : g_tour_step.load(std::memory_order_relaxed);
}

void AddOnce(std::vector<u32>& steps, u32 step) {
    if (std::find(steps.begin(), steps.end(), step) == steps.end()) steps.push_back(step);
}
} // namespace

void SetTourStep(std::optional<u32> step) {
    g_tour_step.store(step ? s64{*step} : NoStep, std::memory_order_relaxed);
}

std::optional<u32> TourStep() {
    const s64 step = CurrentStep();
    if (step < 0) return std::nullopt;
    return static_cast<u32>(step);
}

TourStepScope::TourStepScope(std::optional<u32> step) : previous{t_tour_step} {
    t_tour_step = step ? s64{*step} : NoStep;
}

TourStepScope::~TourStepScope() {
    t_tour_step = previous;
}

namespace {
std::mutex g_busy_mutex;
std::unordered_map<u32, u32> g_busy; // jobs alive, by step
} // namespace

std::shared_ptr<void> HoldTourStep(std::optional<u32> step) {
    if (!step) return nullptr;
    {
        std::scoped_lock lock{g_busy_mutex};
        ++g_busy[*step];
    }
    return std::shared_ptr<void>(nullptr, [step = *step](void*) {
        std::scoped_lock lock{g_busy_mutex};
        if (const auto it = g_busy.find(step); it != g_busy.end() && --it->second == 0) g_busy.erase(it);
    });
}

bool TourStepIdle(u32 step) {
    std::scoped_lock lock{g_busy_mutex};
    return !g_busy.contains(step);
}

void NoteTourFailure(bool refused) {
    const s64 step = CurrentStep();
    if (step < 0) return;
    std::scoped_lock lock{g_tour_writes_mutex};
    AddOnce(g_tour_failed_steps, static_cast<u32>(step));
    g_tour_failed_refused = g_tour_failed_refused || refused;
}

TourFailures TakeTourFailures() {
    std::scoped_lock lock{g_tour_writes_mutex};
    TourFailures failures{std::exchange(g_tour_failed_steps, {}), std::exchange(g_tour_failed_refused, false)};
    std::sort(failures.steps.begin(), failures.steps.end());
    return failures;
}

bool TourWriting() {
    return CurrentStep() >= 0;
}

void NoteTourWrite(const std::filesystem::path& path, std::function<bool()> read_back) {
    const s64 step = CurrentStep();
    std::scoped_lock lock{g_tour_writes_mutex};
    if (step < 0) {
        g_tour_writes.erase(path.native());
        return;
    }
    g_tour_writes.insert_or_assign(path.native(), TourWrite{static_cast<u32>(step), std::move(read_back)});
}

TourReadBack ReadBackTourWrites() {
    std::unordered_map<std::filesystem::path::string_type, TourWrite> writes;
    {
        std::scoped_lock lock{g_tour_writes_mutex};
        writes.swap(g_tour_writes);
    }
    TourReadBack result;
    for (const auto& [path, write] : writes) {
        ++result.files;
        if (write.read_back()) continue;
        ++result.bad;
        AddOnce(result.steps, write.step);
    }
    std::sort(result.steps.begin(), result.steps.end());
    return result;
}

void ForgetTourWrites() {
    std::scoped_lock lock{g_tour_writes_mutex};
    g_tour_writes.clear();
    g_tour_failed_steps.clear();
    g_tour_failed_refused = false;
}
} // namespace Vulkan::ShaderCapture
