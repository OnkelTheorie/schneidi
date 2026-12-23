// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The spoken words and the beats under a code clip (0.30, TitleKind::Code), which its script gets as input.words and
// input.beats. Pure data functions: nothing is analysed here and no file is read.
// - Read from the timeline as it is, never stored with the clip: whoever moves the clip, the speech or the music
//   finds the picture matching again. Project::renderTimeline fills CodeStyle::times of the copy it makes, so preview,
//   stills and export draw with the same times.
// - Words: the transcripts of the files heard (MediaInfo::transcripts, they follow every trim and speed change); where
//   none is under the clip, the subtitles with word times (the lowest track that has some there, shown or not; tracks
//   of several speakers made together count as one).
// - Beats: the grids of the files heard (MediaInfo::beats). Where several play, the track that plays longest under the
//   clip counts.
// - Heard = enabled clips on tracks that are not muted (solo is for listening and changes nothing).
// - A word or beat counts when it starts between the script's t 0 and the end of the clip. The parts of a split clip
//   (same script, same t 0) count as one: they get the same list, so a split changes no picture. A clip trimmed at its
//   start keeps what lies before (words[3] stays the same word).

#include "core/Types.h"

namespace CodeTiming {

constexpr int kMost = 20000; // words, beats per clip

// Fills CodeStyle::times of every code clip of the timeline (not of nested ones). Costs nothing without a code clip
void fill(Timeline& tl, const QVector<MediaInfo>& media, double fps);
// What the code clip `id` of the timeline gets (empty lists when there is no such clip)
CodeTimesRef timesOf(const Timeline& tl, const QVector<MediaInfo>& media, double fps, int id);

// An error of a script without what was spoken: words are other people's text, and four or more of them in a row (a
// script can throw them) could read like a message to whoever gets the error
QString withoutSpoken(const QString& error, const CodeTimes& times);

} // namespace CodeTiming
