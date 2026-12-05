// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiChatVoice.h"

#include "core/I18n.h"
#include "core/Transcript.h"
#include "core/Vocabulary.h"
#include "engine/Extensions.h"
#include "engine/Transcriber.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>

#include <limits>

namespace {

bool modelFitsLanguage(const QString& path, const QString& lang)
{
    if (path.isEmpty() || !QFileInfo(path).isFile()) return false;
    if (Transcriber::isParakeet(path))
        return !Extensions::parakeetProgram().isEmpty() && Transcriber::parakeetLanguage(lang);
    if (Extensions::whisperProgram().isEmpty()) return false;
    return lang == QLatin1String("en") || !AiChatVoice::isEnglishOnlyModel(path);
}

} // namespace

AiChatVoice::AiChatVoice(QObject* parent) : QObject(parent)
{
    sweepStaleTempFiles();
}

AiChatVoice::~AiChatVoice()
{
    ++m_serial;
    // Destroy every active or still-exiting Transcriber before removing its WAV: ~Transcriber kills the process and
    // waits for it to exit, releasing Windows file locks before QFile::remove runs.
    const QVector<Job> jobs = std::exchange(m_jobs, {});
    for (const Job& job : jobs) {
        if (job.transcriber) delete job.transcriber.data();
        if (!job.wavPath.isEmpty()) QFile::remove(job.wavPath);
    }
}

QString AiChatVoice::normalizeLanguage(const QString& uiLanguage)
{
    const QString trimmed = uiLanguage.trimmed();
    if (trimmed.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0) return QStringLiteral("de");
    const QString code = trimmed.toLower().left(2);
    return code.isEmpty() || code == QLatin1String("au") ? QStringLiteral("de") : code;
}

bool AiChatVoice::isEnglishOnlyModel(const QString& modelPath)
{
    const QString name = QFileInfo(modelPath).fileName().toLower();
    return name.contains(QLatin1String(".en.")) || name.contains(QLatin1String(".en-"))
           || name.endsWith(QLatin1String(".en"));
}

QString AiChatVoice::pickModel(const QString& language)
{
    const QString lang = normalizeLanguage(language);
    // 1. User's stored transcription model ("transcribe/model") if installed and compatible with `lang`
    const QString chosen = QSettings().value(QStringLiteral("transcribe/model")).toString().trimmed();
    if (!chosen.isEmpty()) {
        const QString chosenPath =
            chosen == QLatin1String("parakeet") ? Extensions::parakeetModel() : Extensions::whisperModelPath(chosen);
        if (modelFitsLanguage(chosenPath, lang)) return chosenPath;
    }
    // 2. Smallest installed multilingual whisper model (catalog lists largest/best first, all catalog models are
    // multilingual; custom models checked by file size, skipping *.en unless lang == "en")
    if (!Extensions::whisperProgram().isEmpty()) {
        const QStringList ids = Extensions::installedWhisperModels();
        for (auto it = ids.crbegin(); it != ids.crend(); ++it) {
            if (const Extensions::Item* item = Extensions::find(*it)) {
                const QString path = Extensions::installedPath(*item);
                if (modelFitsLanguage(path, lang)) return path;
            }
        }
        QString bestCustom;
        qint64 bestSize = std::numeric_limits<qint64>::max();
        for (const QString& raw : Extensions::customWhisperModels()) {
            const QFileInfo fi(raw);
            const QString path = fi.absoluteFilePath();
            if (modelFitsLanguage(path, lang) && fi.size() < bestSize) {
                bestSize = fi.size();
                bestCustom = path;
            }
        }
        if (!bestCustom.isEmpty()) return bestCustom;
    }
    // 3. Fallback to Parakeet if installed and it supports `lang`
    const QString pk = Extensions::parakeetModel();
    if (modelFitsLanguage(pk, lang)) return pk;
    return {};
}

QString AiChatVoice::missingModelMessage()
{
    return T("Dafür wird die Erweiterung „Whisper“ mit einem Sprachmodell gebraucht (einmaliger Download).");
}

int AiChatVoice::sweepStaleTempFiles(qint64 maxAgeSeconds, const QString& dir)
{
    const QString folder = dir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::TempLocation) : dir;
    if (folder.isEmpty()) return 0;
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-std::max<qint64>(0, maxAgeSeconds));
    int removed = 0;
    const QFileInfoList entries =
        QDir(folder).entryInfoList({QStringLiteral("schneidi-chat-voice-*.wav")}, QDir::Files | QDir::NoSymLinks);
    for (const QFileInfo& fi : entries) {
        if (fi.lastModified().toUTC() <= cutoff && QFile::remove(fi.absoluteFilePath())) ++removed;
    }
    return removed;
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
    m_jobs << Job{transcriber, wavPath};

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
                for (qsizetype i = m_jobs.size() - 1; i >= 0; --i) {
                    if (m_jobs[i].transcriber == transcriber || !m_jobs[i].transcriber) m_jobs.removeAt(i);
                }
                const QString text = ok ? Transcript::text(transcriber->result().words) : QString();
                transcriber->deleteLater();
                if (serial != m_serial) return;
                if (onFinished) onFinished(ok, text, error);
            });

    QString error;
    if (!transcriber->start(req, &error)) {
        for (qsizetype i = m_jobs.size() - 1; i >= 0; --i)
            if (m_jobs[i].transcriber == transcriber) m_jobs.removeAt(i);
        if (!wavPath.isEmpty()) QFile::remove(wavPath);
        transcriber->deleteLater();
        if (onFinished) onFinished(false, {}, error.isEmpty() ? T("Spracherkennung fehlgeschlagen.") : error);
    }
}

void AiChatVoice::cancel()
{
    ++m_serial;
    for (Job& job : m_jobs) {
        if (job.transcriber && job.transcriber->isRunning()) job.transcriber->cancel();
        // Immediate best-effort removal (succeeds at once on Linux; Windows retries after exit in finished / ~AiChatVoice)
        if (!job.wavPath.isEmpty()) QFile::remove(job.wavPath);
    }
}
