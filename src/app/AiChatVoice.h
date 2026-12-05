// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Local speech-to-text backend for the AI chat's voice input (app/AiChatPanel.h): selects the smallest/fastest
// installed whisper model (or Parakeet when no whisper model is installed and it supports the UI language), runs
// engine/Transcriber with an explicit UI language hint (never auto-detect), and removes the temporary WAV file once
// transcription ends or is cancelled.

#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>

class Transcriber;

class AiChatVoice : public QObject {
    Q_OBJECT
public:
    explicit AiChatVoice(QObject* parent = nullptr);
    ~AiChatVoice() override;

    // Normalized 2-letter whisper language code from a UI language code (never "auto"; fallback "de")
    static QString normalizeLanguage(const QString& uiLanguage);
    // Smallest/fastest installed local model for `language`: whisper (tiny -> base -> small -> turbo -> large -> custom),
    // falling back to Parakeet if installed and it supports `language`. Empty = none installed.
    static QString pickModel(const QString& language);
    static QString missingModelMessage();

    bool available(const QString& language, QString* missingMessage = nullptr) const;
    void transcribe(const QString& wavPath, const QString& language,
                    std::function<void(bool ok, const QString& text, const QString& error)> onFinished);
    void cancel();

private:
    QPointer<Transcriber> m_active;
    QString m_activeWav;
    int m_serial = 0;
};
