// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: GT4's menu tunes go round without an end, between two marks in the list of notes. The
// soundtrack CD has the same recordings of them, once round and then faded out. Here either becomes a
// tune that goes round at GT4's marks.

#pragma once

#include <cstddef>
#include <vector>

#include "ryty_gpu/gt4_music/gt4_song.h"

namespace Gt4Music {

/// A tune ready to be encoded. When the music gets to `loop_end` it goes on at `loop_start` (samples;
/// both 0: it has no loop). The loop is in it more than once, with a fade at the end, for a song that
/// cannot go round.
struct FinishedTune {
    Pcm pcm;
    std::size_t loop_start = 0, loop_end = 0;
};

/// Closes the loop and brings the tune to a loudness.
FinishedTune FinishTune(Music music, double lufs);

/// Where the loop ends in the CD's track, in seconds; 0 when this is not one of the menu tunes.
double CdLoopEnd(int track);

/// How long the CD's track is, in seconds; 0 when this is not one of the menu tunes.
double CdSeconds(int track);

/// Whether the CD's track is over before its loop is, so that the last bars have to come from the notes.
bool NeedsNotes(int track);

/// The CD's track up to the end of the loop, the fade taken back. `notes` is the same tune from the
/// notes, for a track that needs it. Without them, and for another edition or another recording of a menu tune
/// (track 0), it goes back from before its fade to an earlier place that sounds the same.
Music LoopCdTrack(int track, std::vector<float> stereo, const Music* notes);

} // namespace Gt4Music
