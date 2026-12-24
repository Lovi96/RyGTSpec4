// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "common/types.h"

// FEAT-SGT-117: a preparation run (SHADGT_PREPARE_SHADERS=1) copies, from the game's memory, the code
// of every shader program the manifest has a record for and this PC has no code of, into
// <serial>-programs/<hash>.bin. The start-up pre-translation of the next launches reads it there
// (cut to the record's length and checked against its XXH3), so the records can be translated before
// the game draws them. The code stays on this PC. Without the switch nothing runs.
namespace Vulkan::ShaderCapture {

/// Whether the preparation runs. SHADGT_PREPARE_SHADERS=1: from the start. FEAT-SGT-322: auto, it
/// is decided at Start, from the shader store (TourDecided). False in builds where the capture can't
/// run (not Ryty on Windows), and with SHADGT_PREPARE_SHADERS=0 or unset.
bool Enabled();

/// FEAT-SGT-322: whether the preparation may run in this game: SHADGT_PREPARE_SHADERS is 1, or auto
/// (then Start decides). The tour's hooks go in when it is.
bool Wanted();

/// FEAT-SGT-322: SHADGT_PREPARE_SHADERS=auto, the preparation runs on a fresh shader store only: one
/// with fewer than 500 stored pipelines when the game starts, which `store_dir`/rygt-prepare.txt
/// then marks "pending" until the whole tour has run (NoteTourDone: "done"). A store whose
/// preparation is pending runs it again at the next starts, however many pipelines it holds then.
/// `decided(allowed, fresh)` is called once Start has decided (at once if it already has; with
/// allowed true and fresh false when the switch is 1); fresh: the store was just marked pending.
void OnTourDecided(std::function<void(bool allowed, bool fresh)> decided);

/// FEAT-SGT-322: the whole tour has run: a pending store is marked "done", and it doesn't run again.
void NoteTourDone();

/// FEAT-SGT-324: how far a pending store's tour got, which rygt-prepare.txt keeps ("pending <upto> of
/// <steps>", then " missed" and step numbers), so that a later run, in this game or the next one,
/// runs only the steps (the one run's loads, numbered from 0) that haven't passed: those from `upto`
/// on, and the `missed` ones before it. `steps`: how many the tour had then; a tour with another
/// count runs whole. Nothing (upto 0) without a pending store.
struct TourResumePoint {
    u32 upto = 0;
    u32 steps = 0;
    std::vector<u32> missed;
};
TourResumePoint TourResume();
void NoteTourProgress(u32 upto, u32 steps, const std::vector<u32>& missed = {});

/// FEAT-SGT-324: what the pipeline cache says of the tour's results: whether pipelines a draw asked
/// for are still being built, and how many pipeline or shader files couldn't be written so far.
struct TourStore {
    bool building = false;
    u64 failed_writes = 0;
};
void SetTourStoreCheck(std::function<TourStore()> check);
std::optional<TourStore> CheckTourStore();

/// FEAT-SGT-324: the tour's step (a load of its one run) that the host runs (SetTourStep; none out
/// of a part). What's made for a draw is that step's: a pipeline build, queued at the draw, keeps
/// the step it was asked for in (TourStepScope, WithTourStep), so a build that lags behind the tour,
/// its file written or failed steps later, is still charged to the step that drew it.
void SetTourStep(std::optional<u32> step);
std::optional<u32> TourStep(); // this thread's: the job's it runs, else the host's
class TourStepScope {
public:
    explicit TourStepScope(std::optional<u32> step);
    ~TourStepScope();
    TourStepScope(const TourStepScope&) = delete;
    TourStepScope& operator=(const TourStepScope&) = delete;

private:
    s64 previous;
};
/// A job's hold on its step: the step's work isn't over while a job queued for it is alive (run or
/// dropped, it ends with the job). Null without a step.
std::shared_ptr<void> HoldTourStep(std::optional<u32> step);
bool TourStepIdle(u32 step); // no job queued for it is alive
template <typename F>
auto WithTourStep(F&& job) {
    const auto step = TourStep();
    return [step, hold = HoldTourStep(step), job = std::forward<F>(job)](auto&&... args) mutable {
        TourStepScope scope{step};
        return job(std::forward<decltype(args)>(args)...);
    };
}

/// FEAT-SGT-324: a store file that couldn't be written (or a translation refused, `refused`), for
/// the step of TourStep(); TakeTourFailures gives the steps since the last call (each once).
void NoteTourFailure(bool refused = false);
struct TourFailures {
    std::vector<u32> steps;
    bool refused = false; // among them, a refused translation
};
TourFailures TakeTourFailures();

/// FEAT-SGT-324: the read-back. The store's writers note each file they wrote for a step of the tour
/// and how to read it back from the disk (NoteTourWrite: true when what's there is what was
/// written); at the end, ReadBackTourWrites reads them all back and gives the steps whose files
/// didn't (each once), with how many files it read and how many didn't read back.
bool TourWriting(); // whether a write now would be noted
/// FEAT-SGT-327: keyed by the file's path: each file is read back once, against its last write.
/// Called for every write that succeeded, the tour's or not: out of a step (TourWriting false) it
/// only drops an earlier note of that file, which the new contents would fail.
void NoteTourWrite(const std::filesystem::path& path, std::function<bool()> read_back);
struct TourReadBack {
    std::vector<u32> steps;
    u64 files = 0, bad = 0;
};
TourReadBack ReadBackTourWrites();
void ForgetTourWrites(); // and the failures

/// Starts the capture thread when Enabled(): it reads the manifest's records, leaves out the programs
/// whose code is already in `programs_dir` or `capture_dir`, then scans the game's memory now and then.
/// Called once, by the pipeline cache, once its folders are known and merged; `store_dir` is the
/// shader store's own folder (FEAT-SGT-322).
void Start(const std::filesystem::path& programs_dir, const std::filesystem::path& manifest_dir,
           const std::filesystem::path& capture_dir, const std::filesystem::path& store_dir);

/// For a preparation that loads things one after the other: has the capture thread scan now and waits
/// for that scan, as long as the last scans took (5 s at least). Returns whether it was scanned; at
/// once (false) when the capture is off. Never scans during a race.
/// FEAT-SGT-323: `give_up`, checked every 100 ms while waiting, ends the wait early (false).
bool ScanNowAndWait(const std::function<bool()>& give_up = {});
/// FEAT-SGT-385: asks for a scan as soon as the capture thread can; doesn't wait for it.
void RequestScan();

/// FEAT-SGT-127: set while a slice of the preparation tour runs. Nothing new is translated then, and
/// a draw that would need it is skipped: the tour stores no permutation and builds no menu pipeline,
/// so its frames stay short and the SRT walker storage is not filled by hundreds of cars. Never
/// holds during a race, nor without SHADGT_PREPARE_SHADERS.
/// FEAT-SGT-314: with SHADGT_PREPARE_RECORD (on unless 0), HoldTranslations(true) only marks a part
/// of the tour as running: its draws are translated and recorded, nothing is held.
void HoldTranslations(bool on);
bool HoldsTranslations();

/// FEAT-SGT-314: whether the tour records what it draws (SHADGT_PREPARE_SHADERS=1 and
/// SHADGT_PREPARE_RECORD not 0).
bool RecordsDuringTour();

/// FEAT-SGT-314: a translation the SRT walker storage refused (FIX-SGT-094). Counted while a part of
/// the tour runs: that part didn't record all it drew, so it doesn't count as done.
void NoteRefusedTranslation();

/// FEAT-SGT-314: the refusals counted since the part started, set back to 0.
u64 TakeTourRefusals();

/// FEAT-SGT-315: the same count, left as it is (for the progress on screen).
u64 TourRefusals();

/// FEAT-SGT-316: called with true when a part of the tour starts and false when it ends or a race
/// pauses it: the pipeline cache builds and (FEAT-SGT-401) translates on every core meanwhile, as on
/// the splash screen.
void SetTourBoost(std::function<void(bool)> boost);

/// A program's code starts 256-byte aligned with s_mov_b32 vcc_hi (0xBEEB03FF), whose operand puts its
/// footer at start + (operand + 1) * 8 bytes (AmdGpu::SearchBinaryInfo). `block` holds the words from
/// `low` (256-byte aligned) to at least 8 bytes past the last 256-byte boundary at or below `footer`.
/// Returns the start nearest below the footer that points at it, if any.
inline std::optional<u64> FindProgramStart(std::span<const u32> block, u64 low, u64 footer) {
    constexpr u32 Token = 0xBEEB03FF;
    if (footer < low || (low & 0xff) != 0) {
        return std::nullopt;
    }
    for (u64 at = footer & ~u64{0xff};; at -= 0x100) {
        const size_t i = size_t(at - low) / 4;
        if (i + 1 < block.size() && block[i] == Token && at + (u64{block[i + 1]} + 1) * 8 == footer) {
            return at;
        }
        if (at < low + 0x100) {
            return std::nullopt;
        }
    }
}

} // namespace Vulkan::ShaderCapture
