// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-498 (SHADGT_RACE_AHEAD): in a race on a monitor GT7 hands its next picture over while the card
// still draws the last one. The game has it built by then, but its submit thread keeps it until the card is
// done. The card then had nothing to do until the first of its work was decoded and recorded (1.4 of 9.0 ms
// in a race), and the renderer's threads stood still for the rest of the card's time.
//
// Made after flyingkangooroo's PERF-GT7-316 and 395 for the headset (ryty_vr.cpp): an end the game hears of
// early only lets its submit thread go on. Whatever else an end means to it, above all that it gets the
// picture's memory back, waits for the card, and the picture after the next is not begun before that. So no
// more of the game's memory is in use than without this, and nothing the card still reads is written over.

#pragma once

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan {
class Rasterizer;
}

namespace Vulkan::Gt7LateFrames {

/// Which frames the game was told of before the card was done with them, and what is held back for that.
/// Knows nothing of the game (tests/test_gt7_late_frames.cpp). Its owner locks.
class Book {
public:
    /// The submit thread is about to take the next built frame, which lets the builder go on: with the frame
    /// whose memory is that of the oldest one held back.
    void BeforeTake() {
        builder_needs = held;
    }
    /// It has one and will submit it. The end of the frame before has been decoded by now, so the next end the
    /// command processor meets is this one's.
    void Submits(bool early) {
        may_be_early = early;
    }
    /// The command processor is at that end. True: the game is to hear of it at once.
    bool TakeEarly() {
        if (!std::exchange(may_be_early, false)) {
            return false;
        }
        ++told;
        return true;
    }
    /// The game's interrupt thread hears of an end. `frame`: what the game knows the frame by.
    bool Heard(u64* frame) {
        last_early = told != heard;
        heard = told;
        if (last_early) {
            frames.emplace_back(heard, frame);
        }
        return last_early;
    }
    bool LastWasEarly() const {
        return last_early;
    }
    /// The number of the early end heard of last.
    u64 LastEnd() const {
        return heard;
    }
    /// The card is done with one more of the frames that ended early. They finish in their order.
    void CardDone() {
        ++done;
    }
    bool IsDone(u64 end) const {
        return done >= end;
    }
    /// The frame of an early end, once.
    u64* TakeFrame(u64 end) {
        const auto at = std::ranges::find(frames, end, [](const auto& frame) { return frame.first; });
        if (at == frames.end()) {
            return nullptr;
        }
        u64* const frame = at->second;
        frames.erase(at);
        return frame;
    }
    /// A frame's completion is held back, and later made up for.
    void Hold() {
        ++held;
    }
    void Complete() {
        ++completed;
    }
    bool BuilderMayGoOn() const {
        return completed >= builder_needs;
    }

private:
    bool may_be_early{}, last_early{};
    u64 told{}, heard{}, done{};
    u64 held{}, completed{}, builder_needs{};
    std::vector<std::pair<u64, u64*>> frames;
};

/// When a race's next picture begins, with two of them on their way. Each begins as soon as the memory of the last but one is
/// free, and nothing keeps the two apart: once the second is close behind the first it stays there. In a race on 2026-12-24
/// pictures came 6 and 13 ms after one another, in turns, while the race's steps are all of one length. One that is held back
/// once keeps that distance, too, so to hold back what comes too soon costs hardly a picture. Times are in ms; knows nothing of
/// the game (tests/test_gt7_late_frames.cpp).
class EvenPace {
public:
    /// A picture begins, `passed` after the one before.
    void Began(double passed) {
        if (!(passed < Stop)) { // says nothing about the ones to come
            *this = {};
            return;
        }
        about = seen == 0 ? passed : about + std::clamp(passed - about, -about / 4, about / 4) / Calm;
        before = last;
        last = passed;
        seen = std::min(seen + 1, 2);
    }
    /// The next one is to begin no sooner than this after it. 0: as soon as it can.
    double Least() const {
        // The last two show at once when the pictures get faster; what they are about keeps a single long one out of it.
        return seen < 2 ? 0 : Share * std::min((before + last) / 2, about);
    }

private:
    static constexpr double Share = 0.95; ///< by so much each picture may be faster than the last ones
    static constexpr double Calm = 16;    ///< pictures over which `about` takes on another length
    static constexpr double Stop = 100;
    int seen{};
    double last{}, before{}, about{};
};

/// Puts the hooks into GT7's submit loop (updates 1.71 and 1.73), if the race rate's are in. Before the game runs.
void Install(u8* exe_base);

// The command processor's questions at a frame's end, for the headset (ryty_vr.h) and the monitor alike.

/// Whether a frame that may end early does so as soon as it is decoded, not only when it is recorded.
bool EndsAtDecode();
/// At a frame's end interrupt. True: tell the game now, and call EndOnGpu when the card gets there.
bool TakeEarlyEnd();
/// The recorder got to that end.
void EndRecorded(Rasterizer& rasterizer);
void EndOnGpu();

/// VideoOut's thread: the refresh a race's next picture begins with is due. When it is to come (EvenPace).
std::chrono::steady_clock::time_point EvenRefresh(std::chrono::steady_clock::time_point due);

} // namespace Vulkan::Gt7LateFrames
