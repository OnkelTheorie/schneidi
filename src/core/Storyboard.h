// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Pure timing logic for the `storyboard` edit op: turns a script of spoken lines (with word times) and silent beats
// plus their picture clips into gapless timeline cuts, material in/out points, slow-down speeds (never below 0.7x)
// and action-to-word alignment misses. No Qt GUI, no disk I/O.

#include "core/ProjectFormat.h"
#include "core/Types.h"

#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

namespace Storyboard {

inline constexpr double kDefaultPauseSeconds = 0.2;
inline constexpr double kDefaultTailSeconds = 0.5;
inline constexpr double kMinSpeed = 0.7;
inline constexpr int kActionMissNoteMs = 150;
inline constexpr int kActionSuggestMs = 80;
inline constexpr int kActionSuggestMax = 4;
inline constexpr double kMusicUnderVoiceLu = 10.0; // midpoint of 8..12 LU under voice while speaking
inline constexpr double kMusicDuckDb = -6.0;       // gentle swell in pauses without burying short sections
inline constexpr qint64 kTrimSilencePadMs = 40;    // lead-in and tail silence kept when trimming a recording
inline constexpr double kMusicUnmeasuredDb = -18.0; // a section whose loudness cannot be measured

struct WordRef {
    enum class Kind { None, Index, Text };
    Kind kind = Kind::None;
    int index = 0; // 1-based word number when kind == Index
    QString text;  // word text when kind == Text

    bool isSet() const { return kind != Kind::None; }
    static WordRef byIndex(int oneBased) { return {Kind::Index, oneBased, {}}; }
    static WordRef byText(const QString& t) { return {Kind::Text, 0, t}; }
};

struct ShotInput {
    QString media;
    int mediaLength = 0;            // probed length in project frames (ignored for images)
    bool isImage = false;
    bool sound = false;             // keep clip's own sound under the line
    std::optional<int> inFrame;     // explicit source in frame (mutually exclusive with actionFrame)
    std::optional<int> actionFrame; // source frame where the action happens
    WordRef onWord;                 // word the action must land on (default: last word of the shot/line)
    WordRef fromWord;               // required for shot index >= 1 (word where this shot cuts in)
};

struct SfxInput {
    enum class At { Default, Action, Start };
    QString sound;            // built-in sfx name, pack/user sound, or media path
    WordRef onWord;           // optional word ref (mutually exclusive with explicit At::Action / At::Start)
    At at = At::Default;      // Default = action moment if the line has an action, else line start
    std::optional<double> db; // optional explicit clip volume in dB
};

struct VoiceClipPlan {
    QString media;
    int startFrame = 0;  // timeline start frame (when in LineInput: offset from line start)
    int materialIn = 0;  // source frame (inclusive)
    int materialOut = 0; // source frame (inclusive)
    int fadeIn = 0;      // frames
    int fadeOut = 0;     // frames
};

struct LineInput {
    QString text;                   // empty = silent beat
    int speechFrames = 0;           // probed WAV duration in project frames (spoken lines)
    QVector<TranscriptWord> words;  // ms from the start of this line's speech
    std::optional<int> holdFrames;  // required for silent beat (frames, > 0)
    std::optional<int> pauseFrames; // optional line-level pause override (frames, >= 0)
    QVector<ShotInput> shots;       // >= 1 shot
    QVector<SfxInput> sfx;          // optional per-line sound effects
    QVector<WordRef> stress;        // optional words to emphasize in captions
    QVector<VoiceClipPlan> voiceClips; // optional explicit voice ranges (offset from line start); empty = whole file
};

struct Options {
    int startFrame = 0;         // timeline frame where line 1 starts
    FrameRate rate{25, 1};      // exact project frame rate (e.g. 30/1 or 30000/1001)
    int defaultPauseFrames = 0; // silence between spoken lines when line.pauseFrames is unset
    int tailFrames = 0;         // picture tail after the last spoken line when its pauseFrames is unset
};

struct ShotPlan {
    QString media;
    bool isImage = false;
    bool sound = false;
    int startFrame = 0;      // timeline start frame
    int endFrame = 0;        // timeline end frame (exclusive)
    int materialIn = 0;      // Clip::in (material frames)
    int materialOut = 0;     // Clip::out (material frames, inclusive; length == endFrame - startFrame)
    double speed = 1.0;      // Clip::speed (kMinSpeed .. 1.0)
    double inSeconds = 0.0;  // source in time in seconds
    double outSeconds = 0.0; // source out time in seconds
    bool hasAction = false;
    double actionAtSeconds = 0.0; // timeline seconds where the action actually lands
    QString word;                 // matched word text
    double wordAtSeconds = 0.0;   // timeline seconds where the target word starts
    int offMs = 0;                // rounded (actionAtSeconds - wordAtSeconds) * 1000
    QStringList onSuggestions;    // ready-to-use `on` values (quoted word or 1-based index, <= 4) landing within 80 ms
    QString missNote;             // plain-text note when |offMs| > kActionMissNoteMs
};

struct LinePlan {
    int lineNumber = 0; // 1-based
    QString said;
    int fromFrame = 0;    // timeline start frame of this line's picture slot
    int toFrame = 0;      // timeline end frame of this line's picture slot (exclusive)
    int speechFrames = 0; // 0 for a silent beat
    double speechRate = 0.0; // syllables/s for spoken lines (0 for silent beats)
    QVector<ShotPlan> shots;
    QVector<int> stressedWords; // sorted, deduplicated 0-based word indices into this line's words
    QVector<VoiceClipPlan> voiceClips; // absolute timeline voice clips when explicit ranges/cuts are used
};

struct SfxPlan {
    int lineNumber = 0;       // 1-based
    QString sound;
    double atSeconds = 0.0;   // timeline seconds where the SFX anchor lands
    int atFrame = 0;          // rounded timeline frame
    QString target;           // "action", "start", or matched word text
    std::optional<double> db;
};

struct MusicInput {
    int fromLine = 0;               // 1-based line number
    std::optional<int> toLine;      // optional 1-based line number (inclusive); default = up to next section or end
    QString mood;                   // music_bed mood id (mutually exclusive with media)
    QString media;                  // audio file path (mutually exclusive with mood)
    std::optional<double> db;       // optional explicit clip volume in dB
    unsigned seed = 1;              // optional music_bed seed (default 1)
};

struct MusicSectionPlan {
    int fromLine = 0;   // 1-based
    int toLine = 0;     // 1-based (inclusive)
    int fromFrame = 0;  // picture start of fromLine
    int toFrame = 0;    // picture end of toLine (exclusive)
    QString mood;
    QString media;
    std::optional<double> db;
    unsigned seed = 1;
};

struct MediaSlice {
    int timelineStart = 0;
    int materialIn = 0;
    int materialOut = 0; // inclusive
};

struct DuckGain {
    double baseDb = 0.0;          // clip volume when nobody speaks
    double duckDb = kMusicDuckDb; // ducking amountDb (negative; baseDb + duckDb = level while speaking)
};

struct Plan {
    bool ok = false;
    QString error;
    int startFrame = 0;
    int endFrame = 0;
    QVector<LinePlan> lines;
    QVector<SfxPlan> sfx;
    QVector<MusicSectionPlan> music;
};

// Resolve `ref` (1-based index or text) against `words`, preferring matches in [preferFrom, preferTo).
// Returns the 0-based index, or -1 and sets `error` listing the line's words.
int resolveWord(const QVector<TranscriptWord>& words, const WordRef& ref, int lineNumber, const QString& field,
                QString* error, int preferFrom = 0, int preferTo = -1);

// Split a music section [fromFrame, toFrame) into 1 or more slices of a media file of `mediaLength` frames
// (cut to length if mediaLength >= section length, looped back-to-back if shorter).
QVector<MediaSlice> loopSlices(int fromFrame, int toFrame, int mediaLength);

// Compute base clip volume and duck amount so ducked music sits kMusicUnderVoiceLu (10 LU) under voice while speaking.
DuckGain computeMusicGain(double voiceLufs, double musicLufs);

struct VoiceEditResult {
    QVector<VoiceClipPlan> clips;  // relative to line start (startFrame = 0 for first clip), back-to-back
    QVector<TranscriptWord> words; // remapped to shortened line ms (0 = start of clips[0])
    int totalFrames = 0;           // total timeline frames across all voice clips
    qint64 totalMs = 0;            // total duration in ms
    qint64 speechFromMs = 0;       // first audible sound in shortened line ms
    qint64 speechToMs = 0;         // last audible sound in shortened line ms
};

// Trim lead-in/tail silence (keep kTrimSilencePadMs = 40 ms when trimEdges is true) and shorten quiet stretches
// inside [rangeFromMs, rangeToMs) longer than maxGapMs (> 0) into back-to-back voice clips with short fades at cuts.
// Remaps measured words to the shortened line time, or re-estimates words over the shortened speech span.
VoiceEditResult editVoiceRange(const QString& media, int mediaLengthFrames, const QVector<double>& levelsDb,
                               int blockMs, qint64 rangeFromMs, qint64 rangeToMs, double fps,
                               bool trimEdges, qint64 maxGapMs,
                               const QString& text, const QVector<TranscriptWord>& sourceWords,
                               bool wordsAreMeasured, qint64 pauseMs = 200);

struct SpokenLineRef {
    int lineNumber = 0; // 1-based line number in lines[] (for error messages)
    QString text;
};

struct SplitLineRange {
    qint64 fromMs = 0; // source file ms (inclusive)
    qint64 toMs = 0;   // source file ms (exclusive)
    QVector<TranscriptWord> words; // matched measured words in source file ms (empty for pause split)
};

struct AudioSplitResult {
    bool ok = false;
    QString error;
    QVector<SplitLineRange> lines; // parallel to spokenLines
};

// Split one recording across `spokenLines` in order using measured words (ScriptAlign), cutting in the middle of the
// quiet stretch between two lines and never inside a word. Fails with line number, its text and what was heard there
// if any line is not found.
AudioSplitResult splitAudioByScript(const QVector<SpokenLineRef>& spokenLines,
                                    const QVector<TranscriptWord>& measuredWords,
                                    const QVector<double>& levelsDb, int blockMs, qint64 durationMs);

// Split one recording across `spokenLineCount` spoken lines without whisper: cuts in the middle of the longest
// (spokenLineCount - 1) pauses, only if they are clearly longer than all other internal pauses.
AudioSplitResult splitAudioByPauses(const QVector<double>& levelsDb, int blockMs, qint64 durationMs,
                                    int spokenLineCount);

// Compute gapless cuts, source in/out points, slow-down speeds, action misses, SFX moments and music sections.
Plan plan(const QVector<LineInput>& lines, const Options& options, const QVector<MusicInput>& music = {});

} // namespace Storyboard
