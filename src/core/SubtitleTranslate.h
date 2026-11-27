// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Translating a subtitle track through an AI provider (0.27): splits cues into batches, builds the translation prompt
// (numbered JSON array of strings), parses and validates the JSON array reply (tolerating a ```json fence), and applies
// translated texts into a copy of the track with cue times and style preserved and long lines re-wrapped.
// Pure and stateless: no widgets, no network, directly testable (tests/test_subtitle_translate.cpp).

#include "core/Subtitles.h"
#include "core/Types.h"

#include <QString>
#include <QStringList>
#include <QVector>

namespace SubtitleTranslate {

// Cues per request (~40 keeps responses reliable and gives steady progress)
inline constexpr int kBatchSize = 40;

struct Batch {
    int start = 0;     // index of the first cue in the track
    QStringList texts; // source texts of the cues in this batch
};

struct ParseResult {
    QStringList texts;
    QString error; // empty on success
    bool ok() const { return error.isEmpty(); }
};

// Split a track's cues into contiguous batches of at most `batchSize` cues.
QVector<Batch> batches(const QVector<SubtitleCue>& cues, int batchSize = kBatchSize);

// Build the prompt for one batch of cue texts: instruction to translate into `language`, keep meaning, tone and short
// line counts, and return ONLY a JSON array of the same length, followed by a numbered JSON array of strings.
QString buildRequest(const QStringList& texts, const QString& language);

// Parse and validate an AI reply for a batch of `expectedCount` cues: accepts a plain JSON array of strings or one
// wrapped in a ```json / ``` markdown code fence; fails on invalid JSON, wrong length or any non-string element.
ParseResult parseReply(const QString& reply, int expectedCount);

// If a model echoed the prompt's 1-based "1. ", "2. ", ... numbering on every cue of a batch (while the source cues
// did not all start with those numbers), strip those prefixes so they never end up on screen.
QStringList stripBatchNumbers(const QStringList& source, const QStringList& translated);

// Display name of the new translated track: "<old name> (<language>)"
QString translatedTrackName(const QString& oldName, const QString& language);

// Create a translated copy of `source`: same cue count, start/end times, style and caption settings; original track
// stays untouched. Cue ids are cleared (assigned when added to the timeline), source word timings are cleared (new
// language has different words), and long lines are re-wrapped with Subtitles::wrapText.
// Returns an empty track (no cues) if `translated.size() != source.cues.size()`.
SubtitleTrack apply(const SubtitleTrack& source, const QStringList& translated, const QString& newName,
                    int lineChars = Subtitles::ReadableRules{}.lineChars);

} // namespace SubtitleTranslate
