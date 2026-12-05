// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Local speech-to-text backend for the AI chat's voice input (app/AiChatPanel.h): selects the user's chosen
// transcription model (QSettings "transcribe/model") if installed and compatible with the UI language, else the
// smallest installed multilingual whisper model (never a *.en model unless the language is "en"), runs
// engine/Transcriber with an explicit UI language hint (never auto-detect), formats words via Transcript::text, and
// removes the temporary WAV file once transcription ends, is cancelled, or this object is destroyed.

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVector>

#include <functional>

class Transcriber;

class AiChatVoice : public QObject {
    Q_OBJECT
public:
    explicit AiChatVoice(QObject* parent = nullptr);
    ~AiChatVoice() override;

    // Normalized 2-letter whisper language code from a UI language code (never "auto"; fallback "de")
    static QString normalizeLanguage(const QString& uiLanguage);
    // True when `modelPath` is an English-only whisper model (e.g. ggml-tiny.en.bin, ggml-base.en-q5_1.bin)
    static bool isEnglishOnlyModel(const QString& modelPath);
    // Model to transcribe `language` with: user's stored transcribe model ("transcribe/model") if installed and
    // compatible, else the smallest multilingual installed whisper model (or *.en when language is "en"), falling back
    // to Parakeet when it supports `language`. Empty = none installed.
    static QString pickModel(const QString& language);
    static QString missingModelMessage();
    // Deletes leftover schneidi-chat-voice-*.wav files older than `maxAgeSeconds` in `dir` (default: TempLocation).
    static int sweepStaleTempFiles(qint64 maxAgeSeconds = 3600, const QString& dir = {});

    bool available(const QString& language, QString* missingMessage = nullptr) const;
    void transcribe(const QString& wavPath, const QString& language,
                    std::function<void(bool ok, const QString& text, const QString& error)> onFinished);
    void cancel();

private:
    struct Job {
        QPointer<Transcriber> transcriber;
        QString wavPath;
    };
    QVector<Job> m_jobs; // active and cancelling jobs, kept until process exit so Windows WAV cleanup never leaks
    int m_serial = 0;
};
