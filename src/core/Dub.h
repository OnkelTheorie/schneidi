// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Subtitle track dubbing with Piper ("Nachsprechen", 0.27): pure timing decisions per spoken line.
// Given each cue's timeline [start, end) and its natural spoken length at 1.0x, chooses the Piper speed (1.0 up to
// maxSpeed, default 1.25) so the line fits into its room (until the next cue's start, or cue end + 1 s for the last
// cue). Lines that still exceed their room at maxSpeed stay at maxSpeed without shifting later cues and are counted
// as too long.

#include <QString>
#include <QVector>

namespace Dub {

inline constexpr double kDefaultMaxSpeed = 1.25;
inline constexpr double kMinMaxSpeed = 1.0;
inline constexpr double kMaxMaxSpeed = 1.5;
inline constexpr double kLastCueTailSeconds = 1.0;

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
};

// Decide speed and pause overrun for every line in timeline order. `maxSpeed` is clamped to [1.0, 1.5].
Plan plan(const QVector<LineInput>& inputs, double fps, double maxSpeed = kDefaultMaxSpeed);

// Milliseconds (e.g. Tts::Result::durationMs) -> timeline frames (at least 1 when ms > 0).
int msToFrames(qint64 ms, double fps);

// Default name of the new audio track: "Nachsprechen (<track name>)" (translated via T()).
QString defaultTrackName(const QString& subtitleTrackName);

// English CLI note: "N lines, M sped up, K too long (cue numbers …)" (or "0 too long" when K == 0).
QString summaryNote(const Plan& plan);

// Translated UI status bar summary matching summaryNote().
QString statusSummary(const Plan& plan);

} // namespace Dub
