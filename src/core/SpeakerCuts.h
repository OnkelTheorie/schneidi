// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Multicam by speaker without a speech model (0.27): every person has a microphone of their own (an angle's sound
// tracks), so the angle whose voice is on is the one to show. From the sound level of each angle's microphone per
// frame: the active voice per moment (clearly above that microphone's own room noise, and louder than what the other
// microphones pick up of it), several at once = the wide shot (if there is one), a shot held for at least minShot,
// the cut a little before the voice starts. Pure: no files, no project (cli/EditOpsMulticam.cpp `speaker_cuts`).

#include <QVector>

#include <vector>

namespace SpeakerCuts {

struct Params {
    double fps = 25;
    double minShotS = 2.0;  // a shot stays at least this long (shorter turns join the shot before)
    double aboveFloorDb = 10; // a voice is on when its microphone is this much above its own room noise
    double marginDb = 6;    // two voices this close (each against its floor) speak at once
    double leadS = 0.2;     // the cut comes this much before the voice starts
    int wide = -1;          // angle for several voices at once (and the start before anyone speaks); -1 = none
};

struct Cut {
    int frame = 0; // index into the level lists (frame of the multicam sequence from `offset`)
    int angle = 0;
    bool operator==(const Cut&) const = default;
};

// levels[angle]: sample peak (linear) of the angle's microphone per frame, all of the same length (an empty list = the
// angle has no sound: it is only shown as the wide shot). The first cut is at frame 0. Empty = nobody ever speaks.
QVector<Cut> decide(const std::vector<std::vector<float>>& levels, const Params& p);

} // namespace SpeakerCuts
