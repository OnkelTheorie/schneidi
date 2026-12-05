// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiChatVoice.h"

#include "core/I18n.h"
#include "core/Vocabulary.h"
#include "engine/Extensions.h"
#include "engine/Transcriber.h"

#include <QFile>
#include <QStringList>

AiChatVoice::AiChatVoice(QObject* parent) : QObject(parent) {}

AiChatVoice::~AiChatVoice()
{
    ++m_serial;
    if (m_active) {
        delete m_active.data(); // ~Transcriber kills the process and waits before we remove the WAV (Windows lock)
        m_active = nullptr;
    }
    if (!m_activeWav.isEmpty()) QFile::remove(m_activeWav);
}

QString AiChatVoice::normalizeLanguage(const QString& uiLanguage)
{
    const QString code = uiLanguage.trimmed().toLower().left(2);
    if (code.isEmpty() || code == QLatin1String("au") || uiLanguage.trimmed().compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("de");
    return code;
}

QString AiChatVoice::pickModel(const QString& language)
{
    const QString lang = normalizeLanguage(language);
    if (!Extensions::whisperProgram().isEmpty()) {
        // Extensions::detectionWhisperModel picks the smallest installed catalog whisper model (tiny, base, small,
        // turbo/"Schnell", large), else the first existing custom whisper model
        if (const QString model = Extensions::detectionWhisperModel(); !model.isEmpty()) return model;
    }
    if (!Extensions::parakeetProgram().isEmpty() && Transcriber::parakeetLanguage(lang)) {
        if (const QString pk = Extensions::parakeetModel(); !pk.isEmpty()) return pk;
    }
    return {};
}

QString AiChatVoice::missingModelMessage()
{
    return T("Dafür wird die Erweiterung „Whisper“ mit einem Sprachmodell gebraucht (einmaliger Download).");
}

bool AiChatVoice::available(const QString& language, QString* missingMessage) const
{
    if (!pickModel(language).isEmpty()) return true;
    if (missingMessage) *missingMessage = missingModelMessage();
    return false;
}

void AiChatVoice::transcribe(const QString& wavPath, const QString& language,
                             std::function<void(bool ok, const QString& text, const QString& error)> onFinished)
{
    cancel();
    const int serial = ++m_serial;
    const QString lang = normalizeLanguage(language);
    const QString model = pickModel(lang);
    if (model.isEmpty()) {
        if (!wavPath.isEmpty()) QFile::remove(wavPath);
        if (onFinished) onFinished(false, {}, missingModelMessage());
        return;
    }
    auto* transcriber = new Transcriber(this);
    m_active = transcriber;
    m_activeWav = wavPath;

    TranscribeRequest req;
    req.media = wavPath;
    req.model = model;
    req.language = lang; // explicit UI language hint, never auto-detect
    req.checkLanguage = false;
    req.vocabulary = Vocabulary::stored();

    connect(transcriber, &Transcriber::finished, this,
            [this, transcriber, serial, wavPath, onFinished = std::move(onFinished)](bool ok, const QString& error) {
                // Process has exited: safe to delete the temp WAV on Windows too
                if (!wavPath.isEmpty()) QFile::remove(wavPath);
                if (m_active == transcriber) {
                    m_active = nullptr;
                    m_activeWav.clear();
                }
                QString text;
                if (ok) {
                    QStringList parts;
                    for (const Transcript::Word& w : transcriber->result().words)
                        if (!w.text.isEmpty()) parts << w.text;
                    text = parts.join(QLatin1Char(' ')).trimmed();
                }
                transcriber->deleteLater();
                if (serial != m_serial) return;
                if (onFinished) onFinished(ok, text, error);
            });

    QString error;
    if (!transcriber->start(req, &error)) {
        if (!wavPath.isEmpty()) QFile::remove(wavPath);
        m_active = nullptr;
        m_activeWav.clear();
        transcriber->deleteLater();
        if (onFinished) onFinished(false, {}, error.isEmpty() ? T("Spracherkennung fehlgeschlagen.") : error);
    }
}

void AiChatVoice::cancel()
{
    ++m_serial;
    if (!m_active) return;
    Transcriber* old = m_active.data();
    const QString wav = std::exchange(m_activeWav, {});
    m_active = nullptr;
    // Let the cancelled Transcriber finish exiting and delete its WAV in its finished slot
    if (!wav.isEmpty()) QFile::remove(wav); // works immediately on Linux; Windows retries on finished
    old->cancel();
}
