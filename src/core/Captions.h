// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Word captions (shorts/reels style): which word of a subtitle cue is spoken when, the pop-in of a word, line breaks,
// and cues built from transcript words (optionally one word per beat). Pure data functions; the picture engine draws
// them (engine/picture/Renderer, subtitle layer), the Editor/CLI create them.

#include "core/TranscriptCut.h"
#include "core/Types.h"

#include <QJsonObject>
#include <QSize>
#include <QStringList>
#include <QVector>

#include <functional>
#include <vector>

namespace Captions {

// Per-word emphasis (captions `stress` / `words[].stress`, storyboard `lines[].stress`)
inline const QColor kStressColor{255, 90, 54};
inline constexpr double kStressScale = 1.25;

// The words of a cue's text (split at white space and line breaks)
QStringList words(const QString& text);

// true when any word in the cue carries per-word stress emphasis
bool hasStress(const SubtitleCue& cue);

// Mark words matching any entry in `stressWords` (case- and edge-punctuation-insensitive) as stressed
void applyStressWords(QVector<TranscriptCut::Word>& words, const QStringList& stressWords);

// When each word of the cue is spoken (frames from cue.start, one per word of `words(text)`): the stored times when
// they fit the text, otherwise the cue's length shared by the words' lengths (an SRT import, an edited text)
QVector<CueWord> timing(const SubtitleCue& cue);

// true when the cue has its own word times for every word of its text (a word caption from a transcript)
bool timed(const SubtitleCue& cue);

// Index of the word spoken at timeline frame `frame` (the last one that started; it stays until the next one starts),
// -1 = none yet or outside the cue
int activeWord(const SubtitleCue& cue, int frame);

// Pop-in of a word `ageMs` after it started: grows from 60 % with an overshoot (about 108 %) and fades in during the
// first half. popMs <= 0 = no animation.
struct Pop {
    double scale = 1.0, opacity = 1.0;
};
Pop popIn(double ageMs, int popMs);

// Line breaks for words of the given widths: a new line when the next word would make the line wider than
// `maxWidth` or when `maxWords` (> 0) are on it. Returns the index of each line's first word (always starts with 0
// when there are words).
QVector<int> lineStarts(const QVector<double>& widths, double spaceWidth, double maxWidth, int maxWords);

// The cue limited to [start, end) of the timeline: words that start outside are dropped with their text (only when
// the cue has its own word times; otherwise just the times change). Word times follow the new start.
void crop(SubtitleCue& cue, int start, int end);
// true when `after` (a crop/remap of `before`) lost every word of a word caption: its text is empty now
bool lostAllWords(const SubtitleCue& before, const SubtitleCue& after);
// The deltas a cue edge may move without dropping every word of a word caption (start edge: up to the last word's
// start; end edge: down to just after the first word's start); plain cues: no limit (INT_MIN/INT_MAX)
int maxStartDelta(const SubtitleCue& cue);
int minEndDelta(const SubtitleCue& cue);
// Every word time mapped through `pos` (timeline frame -> new timeline frame, e.g. a ripple), cue start/end set to
// newStart/newEnd; words that shrink to nothing are dropped with their text
void remap(SubtitleCue& cue, const std::function<int(int)>& pos, int newStart, int newEnd);

// Text style of a new word caption track for the format: big bold letters with an outline and no box; on a portrait
// picture above the part phone apps cover (ExportCheck's safe area), otherwise near the bottom. One word at a time
// is drawn larger.
TitleStyle defaultStyle(QSize format, CaptionMode mode = CaptionMode::Karaoke);
// Width the words of a caption line may take (pixels of the project format): narrower than plain subtitles so that
// the side buttons of phone apps do not cover them
double lineWidth(QSize format);

// Mode by id ("lines", "karaoke", "word"); unknown = nullptr
const CaptionModeInfo* modeInfo(const QString& id);
const CaptionModeInfo& modeInfo(CaptionMode mode);
// Project file / CLI: only the values that differ from the default (empty object = plain lines); reading takes
// missing keys from `base`, unknown modes (newer files) are plain lines
QJsonObject toJson(const CaptionStyle& c);
CaptionStyle fromJson(const QJsonObject& o, const CaptionStyle& base = {});

// ---- Building captions from words ----

struct Options {
    int maxWords = 4;        // per cue (short phrases read better on a phone)
    int maxGapFrames = 18;   // a longer pause starts a new cue
    int minFrames = 12;      // a cue stays at least this long (up to the next one)
    QVector<int> beats;      // timeline frames: each word starts on the next beat (one word per beat), empty = as spoken
    QVector<int> cuts;       // timeline frames of cuts between clips (Transcript::cutFrames): no cue spans one or
                             // lasts past it
    // A cue the next cut leaves shorter than this (frames; 0 = no rule): when its first word began at least `heardFrames`
    // before the cut, it joins the cue before it (same speaker, right before, no cut between) or stays as it is;
    // otherwise (a word the cut cuts off before it is heard: "nee," for 0.03 s) it is dropped
    int minAtCutFrames = 0;
    int heardFrames = 0;
    // The words' `track` is a speaker (explicit speakers: op captions speakers/words with speaker): a cue never mixes
    // two. Without (a timeline's words of several audio tracks) the track does not split cues
    bool bySpeaker = false;
};
// Words placed on beats: each word moves to the nearest beat after the beat of the word before (a word never shares
// a beat), and lasts until the next word's beat
QVector<TranscriptCut::Word> onBeats(const QVector<TranscriptCut::Word>& words, const QVector<int>& beats);
// Cues with word times from timeline words (TranscriptCut::timelineWords): a cue ends after a sentence, before a long
// pause, when it has maxWords or where the next word is another track's (another speaker); a comma after half of them
// is a good place too. ids stay 0.
QVector<SubtitleCue> fromWords(const QVector<TranscriptCut::Word>& words, const Options& options);
// The words of several speakers (one voice track each, transcribed on its own) as one list in time order: every word
// at its own time (two people talking at once overlap - op 'captions' gives each speaker a track of their own), its
// speaker (index into `speakers`) in `track`, so a cue never mixes two of them
QVector<TranscriptCut::Word> mergeSpeakers(const QVector<QVector<TranscriptCut::Word>>& speakers);

// A speaker's phrases: index ranges [first, last] of `words` (one speaker, in time order); a sentence end or a pause
// over `pauseFrames` (from the end of a spoken word to the next one) closes one
QVector<QPair<int, int>> phrases(const QVector<TranscriptCut::Word>& words, int pauseFrames);

// Word times moved onto the sound of the speaker's own stream: whisper's times are loose (mostly for short
// interjections), a voice chat or a gated microphone is (near) silent between words. `framePeaks`: the sample peak
// (linear) of each timeline frame of only this speaker's track. For each phrase the speech onset/offset within
// +-`windowS` of whisper's start/end (the level over the stream's noise floor) becomes its first word's start and its
// last word's spoken end - only at a clear edge (quiet on the other side; a stream without at least 20 dB between its
// quiet and its speech keeps whisper's times). Inner words stay when they still fit, else they are spread in
// proportion; words keep their order, none gets shorter than `minWordS` (or its old length), a phrase never moves over
// the speaker's phrase before or after it. Returns the number of phrases moved.
struct SnapOptions {
    double windowS = 0.4;
    // Whisper's start inside speech: back to the speech onset up to this far (it set in 1.45 s late on a quick "Ja,
    // ja, ja"); still only at a clear edge and never over the speaker's phrase before
    double onsetBackS = 1.5;
    double minWordS = 0.08;
    double minContrastDb = 20;
};
int snapToSound(QVector<TranscriptCut::Word>& words, const std::vector<float>& framePeaks, double fps, int pauseFrames,
                const SnapOptions& options = {});

// ---- Two speech models must agree (automatic captions nobody proofreads: rather no line than a wrong one) ----

// The same words, as two speech models write them: compared without case and punctuation, numbers 0-12 as words
// (de/en), "'ne"/"ne" = "eine". A phrase of one or two words: each word equal, a word of 5+ letters may differ by one
// letter ("Wowzone" for "Warzone" is two: not the same). Three words or more: the letters (spaces counted) may differ
// by at most a fifth of the longer text ("leck meine fetten" ~ "leck mal 'ne fette"; "war ich nicht scheu" !~ "war
// nicht toll"). Two empty texts are the same, one empty one is not.
bool sameWords(const QString& a, const QString& b);
// `transcribe find`: where a sentence was said, also when the speech model heard it a bit wrong ("cracker" for
// "Kraken"): windows of the transcript's words about as long as `query`, compared without case and punctuation and with
// letters that sound alike folded (c/k, ph/f, th/t, y/i, doubled letters); score 1 = the same, hits of at least
// `minScore`, best first, never overlapping, at most `max`. first/last index `words`.
struct PhraseHit {
    int first = 0, last = 0;
    double score = 0;
};
QVector<PhraseHit> findPhrase(const QStringList& words, const QString& query, int max = 5, double minScore = 0.6);
// A phrase of `heard` (ms of the source) the check did not confirm, with what the check model heard there
struct Disagreement {
    qint64 from = 0, to = 0;
    QString heard, other;
};
// The words of `heard` whose phrase (a sentence end or a pause over pauseMs closes one) the `check` transcript of the
// same sound confirms (sameWords with the check's words around it: those starting within 0.4 s of the phrase, each
// given to the nearest phrase); the other phrases are left out as a whole (*left: each with both readings)
QVector<TranscriptWord> keepAgreed(const QVector<TranscriptWord>& heard, const QVector<TranscriptWord>& check,
                                   qint64 pauseMs, QVector<Disagreement>* left = nullptr);

// Colour of speaker `k` (0 = the first; it keeps `first`, the others a small palette of clearly different bright
// colours, cycling): their highlighted word, in the word and lines modes their text
QColor speakerColor(int k, const QColor& first);
// Several speakers' caption tracks (lanes[0] = the first speaker) placed apart: each one's posY above every lower lane
// whose cues are shown at the same time as one of its own, by the tallest of those cues (`height`: the block a cue
// covers, pixels of the project format) and a small gap; a lane that is never shown together with a lower one keeps
// the base position
void stackLanes(QVector<SubtitleTrack>& lanes, const std::function<double(const SubtitleTrack&, const SubtitleCue&)>& height);

} // namespace Captions
