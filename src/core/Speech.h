// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Text to speech ("Sprechertext"): the pure parts - which file a text becomes (cache key), where it lies, the piper
// command line, word times when no recogniser measured them, and where the clip goes on the timeline. The program
// itself runs in engine/Tts.

#include "core/Types.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

namespace Speech {

struct Options {
    QString voice;        // voice id ("piper-voice-de_DE-thorsten"), short name or .onnx path; empty = default voice
    double speed = 1.0;   // 0.5..2: 2 = twice as fast (piper length_scale = 1 / speed)
    double pause = 0.2;   // seconds of silence after each sentence
    // Which build of the voice (engine/Tts fills it: the catalog's checksum, or size and time of a voice file): a
    // new download or a changed file makes a new speech file instead of taking the old one
    QString voiceVersion;
};
constexpr double kMinSpeed = 0.5, kMaxSpeed = 2.0, kMaxPause = 3.0;

// What piper speaks, as one line (it reads one line per utterance; several lines would each overwrite the output
// file): whitespace collapsed, a line break after a list item or a paragraph becomes a sentence end, list markers
// ("- ", "• ") and emoji left out. The caption words are the words of this text.
QString normalizedText(const QString& text);
// Same text + voice (and its version) + options = same key (16 hex digits); so a second run takes the file that is there
QString cacheKey(const QString& text, const Options& options);
// "speech-hallo-das-ist-<key>.wav": the first words (ASCII, for any file system) and the key
QString fileName(const QString& text, const Options& options);
// Folder for the speech files of a project: "<project folder>/<project name>-tts" next to a saved project, else
// "tts" in the app's data folder (an unsaved project has no folder; the files must outlive any cache)
QString folder(const QString& projectPath);

// Arguments of the piper program for one file (text comes on stdin, see stdinText). config: the voice's .json when
// piper cannot find it as "<model>.json" itself (a short 8.3 model path ends in ".ONN")
QStringList piperArguments(const QString& model, const Options& options, const QString& outFile,
                           const QString& config = {});
QByteArray stdinText(const QString& text); // UTF-8, one line

// Language of a voice ("de_DE-thorsten", a model file "en_US-ljspeech-medium.onnx" -> "de" / "en"); empty = unknown
QString voiceLanguage(const QString& voice);

// Language a text is written in, by its everyday words and letters: "de", "en" (the languages voices are offered for),
// or empty when neither clearly leads (names, numbers, other languages)
QString textLanguage(const QString& text);

// Word times without a recogniser: the words share [speechFromMs, speechToMs) by their length in characters, a
// sentence end weighs like `pauseMs` of silence after it (piper's sentence pause). Rough, but the right order and
// pace for word captions.
QVector<TranscriptWord> estimateWords(const QString& text, qint64 speechFromMs, qint64 speechToMs, qint64 pauseMs);

struct MappedWords {
    QVector<TranscriptWord> words;
    QString source; // "whisper", "whisper-span", "estimate", or empty when neither text nor measured words exist
};
// Shared word-to-text mapping used by Tts::Speaker and finished recordings in `storyboard`:
// - If `text` has no spoken words: keeps `measured` verbatim (or empty when `measured` is empty).
// - If `measured` has the same word count as `text`: keeps measured times with the written spelling (`measuredSource`).
// - If `measured` is non-empty with a different count: spreads `text` over [measured.first().from, measured.last().to]
//   ("whisper-span").
// - Otherwise: estimates from [speechFromMs, speechToMs] ("estimate").
MappedWords mapWordsToText(const QString& text, const QVector<TranscriptWord>& measured, qint64 speechFromMs,
                           qint64 speechToMs, qint64 pauseMs = 200,
                           const QString& measuredSource = QStringLiteral("whisper"));

// Silence threshold (dBFS) for 10 ms RMS block levels of a voice recording (adapts to quiet or noisy mics without
// cutting continuous speech).
double quietThresholdDb(const QVector<double>& levelsDb);

// First and last audible time [fromMs, toMs) in `levelsDb` (each entry = `blockMs` ms); falls back to [0, durationMs]
// when the recording is silent.
QPair<qint64, qint64> speechSpan(const QVector<double>& levelsDb, int blockMs, qint64 durationMs);

// Simple vowel-group syllable count (German and English): contiguous vowel runs (a, e, i, o, u, y, umlauts/accents)
// per word, at least 1 per letter-word; 0 for empty or punctuation/digits only.
int countSyllables(const QString& text);

// Audio track for a clip in [from, to): `preferred` if it is free there (>= 0), else the first free one, else a new
// one (= audio.size()). Locked tracks are never free. Not chosen by itself: a muted track (nothing would be heard), the
// sound effects' and, unless the clip is `music`, the music's (a music bed does not go down under what lies there).
int freeAudioTrack(const Timeline& timeline, int from, int to, int preferred = -1, bool music = false);
// The track op 'sfx' puts its sounds on (by name); music lookups leave it out
inline const QString kSfxTrackName = QStringLiteral("SFX");
bool isMusicTrackName(const QString& name); // "Musik" / "Music" / the app's language

} // namespace Speech
