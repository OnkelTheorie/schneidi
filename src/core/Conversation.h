// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Who speaks when in a conversation (0.27, the recipe "talk" knows the speakers): from one microphone per person (a
// voice track each, or each multicam angle's own sound) - or, later, from per-word speaker labels of a single track
// (diarization: whoFromLabels is the hook) - one speaker index per frame. From that: the turns (a speaker holding the
// floor), each speaker's share and turn count, the speaker before and after a pause (a turn change keeps a natural gap
// instead of being cut to the pads), and on a multicam clip the shots (the angle follows the speaker) with short
// cutaways to the listener during long monologues. Pure: frames and levels in, frames out (cli/EditOpsPauses.cpp
// measures, cli/DirectRecipesTalk.cpp applies).

#include <QPair>
#include <QVector>

#include <vector>

namespace Conversation {

// Per frame: the speaker clearly talking - the one whose level is the most above its own threshold (dB); -1 = nobody
// above. peaks[i] (linear sample peaks per frame, all of one length or shorter = quiet) / thresholdsDb[i] belong to
// speaker i. What one microphone hears of the other person (bleed) is lower against its threshold than that person's
// own microphone, so it never wins.
std::vector<int> whoFromLevels(const QVector<std::vector<float>>& peaks, const QVector<double>& thresholdsDb, int length);

// The hook for a speaker model on one track: labelled spans (words of a transcript with their speaker) -> the same
// per-frame speaker list (frames [from, to); later spans win where they overlap; outside them nobody)
struct Label {
    int from = 0, to = 0;
    int speaker = 0;
};
std::vector<int> whoFromLabels(const QVector<Label>& labels, int length);

// The speaker heard most in who[from, to) (clamped to the list), -1 = nobody there
int dominant(const std::vector<int>& who, int from, int to);

// A turn: one speaker holding the floor [from, to). Frames of nobody join the turn before (a breath is no turn
// change); a run shorter than minTurn frames ("mhm", a laugh) joins the turn before it (the first one: after it).
// The turns cover [first talking frame, length) without gaps.
struct Turn {
    int from = 0, to = 0;
    int speaker = 0;
    int speech = 0; // frames its speaker is heard in it (the silence folded in does not count)
    bool operator==(const Turn&) const = default;
};
QVector<Turn> turns(const std::vector<int>& who, int minTurn);

// Per speaker: frames heard talking, their share of all talking frames (0..1), turns and the longest turn (its speech
// frames)
struct Share {
    int frames = 0;
    double share = 0;
    int turns = 0;
    int longest = 0;
};
QVector<Share> shares(const std::vector<int>& who, const QVector<Turn>& turns, int speakers);

// Cutaways (reaction shots) during long monologues, only in speech: `quiet` = the ranges that are silence (the pauses
// that may be cut out; a turn's trailing silence among them). A turn whose speech - its length without them - is longer
// than `every` frames gets floor(speech / every) cutaways of `length` frames to a listener, spread evenly over its
// speech, never within `edge` frames of where its speech starts or ends and never overlapping a quiet range. The listener: the speaker of the turn before, else of the turn after, else the first other one that can be
// shown (canShow[speaker] = has a picture). None for a speaker without a listener to show.
struct CutawayParams {
    int every = 200;  // frames (8 s at 25 fps)
    int length = 38;  // frames (1.5 s)
    int edge = 50;    // frames (2 s)
};
struct Cutaway {
    int from = 0, to = 0;
    int speaker = 0;  // who talks (the turn's speaker)
    int listener = 0; // who is shown
    bool operator==(const Cutaway&) const = default;
};
QVector<Cutaway> cutaways(const QVector<Turn>& turns, const QVector<bool>& canShow, const CutawayParams& p,
                          const QVector<QPair<int, int>>& quiet = {});

// The shots of a multicam clip that follows the speaker: one per turn of a speaker that can be shown, `lead` frames
// before the voice (the first one at `start`); a speaker without a picture keeps the shot before. Sorted by frame.
struct Shot {
    int frame = 0;
    int speaker = 0;
    bool operator==(const Shot&) const = default;
};
QVector<Shot> shots(const QVector<Turn>& turns, const QVector<bool>& canShow, int lead, int start);

// A frame of the timeline before cutting `removed` ([from, to) ranges, any order, may overlap) -> the same moment after
// the cut (a frame inside a removed range lands where the range was)
int afterCut(int frame, const QVector<QPair<int, int>>& removed);

} // namespace Conversation
