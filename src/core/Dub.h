// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Subtitle track dubbing with Piper ("Nachsprechen", 0.27): timing decisions per spoken line and the voice clips.
// Given each cue's timeline [start, end) and its natural spoken length at 1.0x, chooses the Piper speed (1.0 up to
// maxSpeed, default 1.25) so the line fits into its room (until the next cue's start, or cue end + 1 s for the last
// cue). Lines that still exceed their room at maxSpeed stay at maxSpeed without shifting later cues, keep their full
// length, and push an overlapping next line onto a second track ("<name> 2") instead of cutting it off (only when
// both tracks are busy is the earlier second-track line cut as a last resort).

#include "core/Types.h"

#include <QString>
#include <QVector>

namespace Dub {

inline constexpr double kDefaultMaxSpeed = 1.25;
inline constexpr double kMinMaxSpeed = 1.0;
inline constexpr double kMaxMaxSpeed = 1.5;
inline constexpr double kLastCueTailSeconds = 1.0;
inline constexpr double kTrimSeconds = 0.3;

struct LineInput {
    int cueNumber = 0;     // 1-based cue number in the subtitle track (0 -> filled in as i + 1)
    int start = 0;         // timeline start frame
    int end = 0;           // timeline end frame
    int naturalFrames = 0; // spoken duration at speed 1.0 (timeline frames)
};

struct LineDecision {
    int cueNumber = 0;          // 1-based cue number
    int start = 0;              // timeline start frame (never moved)
    int end = 0;                // timeline end frame of the cue
    int room = 0;               // available frames until the next cue's start (last cue: cue length + 1 s)
    int naturalFrames = 0;      // spoken duration at speed 1.0 (timeline frames)
    double speed = 1.0;         // chosen Piper speed (1.0 .. maxSpeed)
    bool runsIntoPause = false; // spoken line extends past `end` into the pause after the cue
    bool spedUp = false;        // speed > 1.0
    bool tooLong = false;       // still longer than `room` even at maxSpeed
};

struct Plan {
    QVector<LineDecision> lines;
    int spedUpCount = 0;
    int tooLongCount = 0;
    QVector<int> tooLongCues; // 1-based cue numbers that stay too long at maxSpeed
    // How far a line that fits by this plan may run into the next one and be trimmed there (Piper's fixed sentence
    // pause, rounding): kTrimSeconds in frames. Longer: it keeps its length like a too-long line
    int trimFrames = 0;
};

struct LinePlacement {
    int lane = 0;     // 0 = main track, 1 = overflow track ("<name> 2")
    int out = 0;      // inclusive clip out point (in = 0, length = out + 1)
    bool cut = false; // true when a later line had to cut this line on lane 1 (both lanes busy)
};

struct Lanes {
    QVector<LinePlacement> lines; // one entry per line in Plan
    int secondTrackCount = 0;     // how many lines go onto lane 1
    int cutCount = 0;             // how many lines had to be cut (both lanes busy)
};

struct SpokenFile {
    QString mediaPath;
    int length = 0; // probed duration in timeline frames
};

struct ClipLanes {
    QVector<QVector<Clip>> clips; // [0] = main track, [1] = overflow track (omitted when unused)
    Lanes placement;
};

// Decide speed and pause overrun for every line in timeline order. `maxSpeed` is clamped to [1.0, 1.5].
Plan plan(const QVector<LineInput>& inputs, double fps, double maxSpeed = kDefaultMaxSpeed);

// Assign every line to lane 0 (main track) or lane 1 (overflow track) without moving any line in time.
// `spokenFrames[i]` is the probed duration in timeline frames of line `i`'s spoken audio.
// Rule: a line the plan let fit (not tooLong) that still runs into the next line's start by at most plan.trimFrames
// is trimmed there (Piper's fixed sentence pause, rounding: a few frames, mostly silence). A too-long line keeps its length; the next line then goes on the
// other lane. Both lanes busy: the line that ends sooner is cut at `start` (counted in `cutCount`) and its lane taken.
Lanes lanes(const Plan& plan, const QVector<int>& spokenFrames);

// Turn `plan` and each line's probed spoken file into ready-to-place audio clips per lane (shared by CLI and app).
ClipLanes buildClips(const Plan& plan, const QVector<SpokenFile>& files);

// Adds each non-empty lane of `built` as an audio track to `tl` (a probe copy for the ducking analysis); returns the
// indices of the added tracks.
QVector<int> appendProbeTracks(Timeline& tl, const ClipLanes& built);

// Milliseconds (e.g. Tts::Result::durationMs) -> timeline frames (at least 1 when ms > 0).
int msToFrames(qint64 ms, double fps);

// Default name of the new audio track: "Nachsprechen (<track name>)" (translated via T()).
QString defaultTrackName(const QString& subtitleTrackName);

// English CLI note: "N lines, M sped up, K too long (cue numbers …)" (or "0 too long" when K == 0),
// plus ", L on a second track" and ", C cut" when non-zero.
QString summaryNote(const Plan& plan, const Lanes& placement = {});

// Translated UI status bar summary matching summaryNote().
QString statusSummary(const Plan& plan, const Lanes& placement = {});

} // namespace Dub
