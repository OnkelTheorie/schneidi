// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Jump cuts (0.17 package "hide jumps"): two clips of one track that touch, play the same file and stream at normal
// speed, and skip a part of it between them (a pause or a word cut out of one take) - the picture jumps. Found here
// for the edit op hide_jumps (alternating zoom, so the jump looks like a camera change) and for `check` (jump_cut).
// Also the opposite: the second clip goes back and plays a part again (`check`: shot_repeat).
// Pure functions on the model, no Qt beyond containers.

#include "core/Types.h"

#include <QVector>

#include <functional>

namespace JumpCut {

struct Jump {
    int left = 0, right = 0; // clip ids
    int at = 0;              // timeline frame of the cut
    int skipped = 0;         // source frames left out between them (< 0: back in the file)
};

// The jumps on `track`, in time order: |skipped| >= minSkip frames (and at least one). A cut to another file or
// stream, a speed change, a title or a gap between the clips is no jump.
QVector<Jump> find(const Track& track, int minSkip);

// Two touching clips of one file whose second starts before the point the first ended at: the picture goes back.
struct Back {
    int left = 0, right = 0; // clip ids
    int at = 0;              // timeline frame of the cut
    double back = 0;         // source frames from the first one's end back to the second one's start
    double twice = 0;        // source frames both show (0 = none: it goes back to another part)
    int from = 0, to = 0;    // timeline frames in the second clip where they play again (twice > 0)
    double next = 0;         // source frame the first ended at: the second would go on there
    double need = 0;         // source frames the second plays
    bool loop = false;       // the same range again, or the start of a file that had run to its end: may be meant
};

// Those on `track` by at least minBack source frames, in time order; also between clips of different speed. Left out is
// what is a style of its own: backwards, a frozen frame, a replay (one at less than 0.7 x the other's speed), pieces
// shorter than minBack (a stutter), three or more plays of a loop (the last may be cut short), and a teaser: a clip that ends
// before `teaserEnd` whose whole range comes again in a later clip. fileLength: frames of a file, 0 = unknown, < 0 = a
// still picture (left out).
QVector<Back> backs(const Track& track, double minBack, int teaserEnd,
                    const std::function<int(const QString&)>& fileLength);

// Whether the two clips look the same where they meet: same zoom, position and rotation (a jump shows);
// atCut false = at the start of both
bool sameFraming(const Clip& a, const Clip& b, bool atCut = true);

} // namespace JumpCut
