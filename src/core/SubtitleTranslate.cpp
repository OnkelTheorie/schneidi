// SPDX-License-Identifier: AGPL-3.0-only
#include "core/SubtitleTranslate.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>

#include <algorithm>

namespace SubtitleTranslate {

namespace {

// Strip a surrounding ```json ... ``` or ``` ... ``` markdown code fence (also tolerating a short lead-in before an
// explicit fenced block).
QString unwrapJsonFence(const QString& raw)
{
    QString s = raw.trimmed();
    if (s.startsWith(QLatin1String("```"))) {
        const qsizetype nl = s.indexOf('\n');
        if (nl < 0) return {};
        s = s.mid(nl + 1);
        const qsizetype close = s.lastIndexOf(QLatin1String("```"));
        if (close >= 0) s = s.left(close);
        return s.trimmed();
    }
    const qsizetype open = s.indexOf(QLatin1String("```"));
    if (open >= 0) {
        const qsizetype nl = s.indexOf('\n', open + 3);
        const qsizetype close = nl >= 0 ? s.indexOf(QLatin1String("```"), nl + 1) : -1;
        if (nl >= 0 && close > nl) return s.mid(nl + 1, close - nl - 1).trimmed();
    }
    return s;
}

bool startsWithIndex(const QString& text, int oneBased)
{
    const QString prefix = QString::number(oneBased) + QLatin1String(". ");
    return text.startsWith(prefix);
}

} // namespace

QVector<Batch> batches(const QVector<SubtitleCue>& cues, int batchSize)
{
    QVector<Batch> out;
    if (cues.isEmpty()) return out;
    const int size = std::max(1, batchSize);
    for (int i = 0; i < cues.size(); i += size) {
        Batch b;
        b.start = i;
        const int end = std::min(int(cues.size()), i + size);
        b.texts.reserve(end - i);
        for (int k = i; k < end; ++k) b.texts << cues[k].text;
        out << std::move(b);
    }
    return out;
}

QString buildRequest(const QStringList& texts, const QString& language)
{
    const QString lang = language.trimmed();
    QJsonArray numbered;
    for (int i = 0; i < texts.size(); ++i)
        numbered << QString("%1. %2").arg(i + 1).arg(texts[i]);
    const QString json = QString::fromUtf8(QJsonDocument(numbered).toJson(QJsonDocument::Indented)).trimmed();
    return QString(
               "Translate the following %1 subtitle cues into %2.\n"
               "Keep the original meaning and tone, and keep the line count short (1-2 short lines per subtitle).\n"
               "Return ONLY a JSON array of %1 strings in the same order, without the leading numbering and without "
               "any extra text.\n\n"
               "%3")
        .arg(texts.size())
        .arg(lang, json);
}

ParseResult parseReply(const QString& reply, int expectedCount)
{
    ParseResult out;
    const QString jsonText = unwrapJsonFence(reply);
    if (jsonText.isEmpty()) {
        out.error = QStringLiteral("Empty reply (expected a JSON array of %1 strings)").arg(expectedCount);
        return out;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        out.error = err.error != QJsonParseError::NoError
                        ? QStringLiteral("Reply is not valid JSON: %1").arg(err.errorString())
                        : QStringLiteral("Reply is not a JSON array");
        return out;
    }
    const QJsonArray arr = doc.array();
    if (arr.size() != expectedCount) {
        out.error = QStringLiteral("Expected %1 translated cues, got %2").arg(expectedCount).arg(arr.size());
        return out;
    }
    out.texts.reserve(arr.size());
    for (int i = 0; i < arr.size(); ++i) {
        if (!arr[i].isString()) {
            out.error = QStringLiteral("Entry %1 in reply is not a string").arg(i + 1);
            out.texts.clear();
            return out;
        }
        out.texts << arr[i].toString();
    }
    return out;
}

QStringList stripBatchNumbers(const QStringList& source, const QStringList& translated)
{
    if (source.isEmpty() || source.size() != translated.size()) return translated;
    bool allTranslatedNumbered = true;
    bool allSourceNumbered = true;
    for (int i = 0; i < translated.size(); ++i) {
        if (!startsWithIndex(translated[i].trimmed(), i + 1)) allTranslatedNumbered = false;
        if (!startsWithIndex(source[i].trimmed(), i + 1)) allSourceNumbered = false;
    }
    if (!allTranslatedNumbered || allSourceNumbered) return translated;
    QStringList cleaned;
    cleaned.reserve(translated.size());
    for (int i = 0; i < translated.size(); ++i) {
        const QString t = translated[i].trimmed();
        const QString prefix = QString::number(i + 1) + QLatin1String(". ");
        cleaned << t.mid(prefix.size());
    }
    return cleaned;
}

QString translatedTrackName(const QString& oldName, const QString& language)
{
    const QString base = oldName.simplified();
    const QString lang = language.simplified();
    if (lang.isEmpty()) return base;
    if (base.isEmpty()) return lang;
    return QStringLiteral("%1 (%2)").arg(base, lang);
}

SubtitleTrack apply(const SubtitleTrack& source, const QStringList& translated, const QString& newName, int lineChars)
{
    if (translated.size() != source.cues.size()) return {};
    SubtitleTrack out = source;
    out.name = newName.simplified();
    out.locked = false;
    out.captionGroup = 0;
    for (int i = 0; i < out.cues.size(); ++i) {
        out.cues[i].id = 0;
        out.cues[i].text = Subtitles::wrapText(translated[i], lineChars);
        out.cues[i].words.clear();
    }
    return out;
}

} // namespace SubtitleTranslate
