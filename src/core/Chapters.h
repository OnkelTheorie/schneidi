// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Chapters of an exported file from the timeline's named markers (Timeline::markerNames): written into MP4/MOV/MKV/
// WebM as chapter metadata (engine/ExportWriter), and as a text list in YouTube's format ("0:00 Intro") for a video
// description (Deliver "Kapitel kopieren", `render chapters:"txt"`). Only markers with a name count: a plain marker
// is a note to oneself (a beat, a spot to fix) and stays out. Pure functions, no Qt beyond containers and strings.

#include "core/Types.h"

#include <QString>
#include <QStringList>
#include <QVector>

namespace Chapters {

struct Chapter {
    qint64 startMs = 0; // from the file start
    qint64 endMs = 0;   // the next chapter's start, the last one's the file end
    QString title;
    bool operator==(const Chapter&) const = default;
};

// Does the timeline have a named marker (in [from, to) when to > from)?
bool hasNamed(const Timeline& tl, int from = 0, int to = -1);

// The chapters of a file that shows timeline frames [from, to) at `fps`: one per named marker in the range, the time
// from the file start (a range export shifts them and leaves out those outside). The first chapter always starts at
// 0, as players and YouTube expect: when the first named marker comes later, a chapter at 0 comes before it, named
// after the last named marker before the range (a range export from the middle of a chapter) or "Intro". Empty when
// no named marker lies in the range.
QVector<Chapter> forRange(const Timeline& tl, int from, int to, double fps);

// "0:00 Intro\n1:23 Gameplay\n…" (YouTube's format; h:mm:ss for a file of an hour or more), one line per chapter
QString youtubeText(const QVector<Chapter>& chapters);
// A start time as YouTube writes it ("1:23", "1:02:03"); hours = always with the hour
QString clock(qint64 ms, bool hours);
// Why YouTube would not show these as chapters (empty = it would): it wants the first at 0:00, at least 3 chapters
// and each at least 10 s long
QStringList youtubeProblems(const QVector<Chapter>& chapters);
// The same in one short line for a status line ("3 Kapitel kürzer als 10 s – YouTube nimmt die Liste so nicht an");
// empty = YouTube would take them. youtubeProblems() has the details (a tooltip)
QString youtubeSummary(const QVector<Chapter>& chapters);
inline constexpr int kYoutubeMinChapters = 3;
inline constexpr qint64 kYoutubeMinMs = 10000;

} // namespace Chapters
