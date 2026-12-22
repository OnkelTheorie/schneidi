// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Text to speech with Piper (engine/Extensions downloads it and its voices): text -> piper (a separate process, text on
// stdin) -> a WAV file in the project's speech folder (core/Speech). The same text with the same voice and options
// is made only once (the file name carries the cache key). On request word times too: measured by whisper when it
// is installed, else estimated from the text (Speech::estimateWords); kept beside the WAV (<file>.words.json).
//
// Seam for other providers (a cloud voice later): everything outside this file only sees Request -> Result.

#include "core/Speech.h"
#include "core/Types.h"

#include <QObject>
#include <QProcess>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

class Transcriber;

namespace Tts {

struct Request {
    QString text;
    Speech::Options options;
    QString folder;     // where the file goes (Speech::folder of the project)
    bool words = false; // also word times (captions)
};

struct Result {
    QString path;           // the WAV
    bool cached = false;    // it was there already
    qint64 durationMs = 0;
    QVector<TranscriptWord> words; // ms from the file start (Request::words)
    // "whisper" (measured), "whisper-span" (whisper heard other words: its start and end of speech, the words spread
    // between) or "estimate" (from the text and the sound's level)
    QString wordSource;
    QString voice;                 // the voice used (id or path)
};

// The voice for an empty Options::voice: an installed one of the language the text is written in (when that is clear),
// else of the UI language, else the first installed; empty = none
QString defaultVoice(const QString& text = {});
// Error text for the user when speech cannot be made (no piper, no voice); empty = ready
QString notReady(const QString& voice = {});

// What a 16-bit PCM WAV holds (piper's output)
struct WavInfo {
    int sampleRate = 0, channels = 0;
    qint64 durationMs = 0;
    double peakDb = -120;       // highest sample
    qint64 speechFromMs = 0;    // first / last stretch louder than -40 dBFS (piper's silence before and after)
    qint64 speechToMs = 0;
};
std::optional<WavInfo> readWav(const QString& path);

// How long piper may take for a text before it counts as hung and is killed: generous, 30 s + 2 s per 100
// characters (piper itself needs well under a second per sentence). SCHNEIDI_TTS_TIMEOUT_MS overrides it (tests).
int piperTimeoutMs(const QString& text);

class Speaker : public QObject {
    Q_OBJECT
public:
    explicit Speaker(QObject* parent = nullptr);
    ~Speaker() override;
    // false + error: cannot start (no piper, no voice, empty text, folder not writable). A file that is there already
    // finishes right away (cached, still through the signal).
    bool start(const Request& request, QString* error);
    void cancel();
    bool isRunning() const { return m_running; }
    const Result& result() const { return m_result; }

signals:
    void progress(double fraction);
    void finished(bool ok, const QString& error);

private:
    void piperDone(int exitCode, QProcess::ExitStatus status);
    void wordsDone(const QVector<TranscriptWord>& measured, const QString& source);
    bool startWords();
    void done(bool ok, const QString& error);

    Request m_request;
    Result m_result;
    QProcess m_process;
    QTimer* m_timeout = nullptr; // piper hangs: kill it (piperTimeoutMs)
    std::unique_ptr<Transcriber> m_transcriber;
    QString m_part;
    bool m_running = false;
    bool m_cancelled = false;
    bool m_timedOut = false;
};

// Blocking (an event loop until the speaker is done): for schneidi-cli. false + error on failure.
bool speak(const Request& request, Result* out, QString* error, const std::function<void(double)>& progress = {});

// 10 ms RMS block levels (dBFS) of any audio file (WAV, MP3, FLAC, M4A, MP4 ...) via Audio::Reader.
// Never modifies or copies the file. Fills *durationMs if provided.
QVector<double> audioLevels(const QString& path, qint64* durationMs = nullptr, int blockMs = 10);

// Whether whisper can run in this environment (program + model installed, and SCHNEIDI_TTS_WORDS != "estimate").
bool canTranscribe();

// Blocking whisper transcription of one audio file (no sidecar files written).
bool transcribeAudio(const QString& path, const QString& language, QVector<TranscriptWord>* words,
                     QString* detectedLanguage = nullptr, QString* error = nullptr,
                     const std::function<void(double)>& progress = {});

struct WordTimingRequest {
    QString path;
    QString text;                          // optional; empty = use transcript as text (requires whisper/injected)
    QString language;                      // optional language hint ("de", "en", or empty/"auto")
    qint64 durationMs = 0;                 // optional; measured from audio if <= 0
    qint64 pauseMs = 200;                  // sentence pause weight for estimateWords
    bool allowWhisper = true;              // false skips invoking whisper
    bool needLevels = false;               // true always measures 10 ms block levels (for trim / max_gap)
    QVector<TranscriptWord> injectedWords; // optional pre-transcribed words (tests or live _transcripts)
};

struct WordTimingResult {
    bool ok = false;
    QString error;
    bool whisperMissing = false;
    QVector<TranscriptWord> words;
    QVector<TranscriptWord> measured; // as heard (whisper or injected), before mapping onto the text; empty = estimated
    QString wordSource; // "whisper", "whisper-span", or "estimate"
    QString language;
    QVector<double> blockLevelsDb;
    int blockMs = 10;
    qint64 durationMs = 0;
    qint64 speechFromMs = 0;
    qint64 speechToMs = 0;
};

// Shared word-time resolver for finished recordings (used by op `storyboard`): whisper when installed (or injected
// words), mapped onto `text` with Speech::mapWordsToText, else sound-level estimate. Never writes sidecar files.
WordTimingResult measureWords(const WordTimingRequest& request, const std::function<void(double)>& progress = {});

} // namespace Tts
