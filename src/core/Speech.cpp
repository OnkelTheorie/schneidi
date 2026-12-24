// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Speech.h"
#include "core/AppPaths.h"
#include "core/I18n.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>

namespace Speech {

namespace {
QString number(double v) { return QString::number(v, 'f', 3); } // C locale: the same key everywhere
} // namespace

namespace {
// Emoji and other pictographs: espeak reads some of them by their name ("Gesicht mit Freudentränen"), others not at
// all; neither belongs in a voice-over or its captions. Signs below the arrows block (°, ©, €) stay.
bool isPictograph(char32_t c)
{
    if (c == 0x200D || c == 0xFE0E || c == 0xFE0F || c == 0x20E3) return true; // joiner, variation selectors, keycap
    if (c >= 0x1F3FB && c <= 0x1F3FF) return true;                           // skin tones
    if (c >= 0xE0020 && c <= 0xE007F) return true;                           // tag characters (flags)
    return c >= 0x2190 && QChar::category(c) == QChar::Symbol_Other;
}
} // namespace

QString normalizedText(const QString& text)
{
    // One line per text: piper speaks each line as its own utterance into the same file. Line breaks of a list or
    // between paragraphs end a sentence (else "- Tempo\n- Preis" runs together as "Tempo Preis"); a line break inside
    // a sentence (wrapped text) is a space. List markers are not spoken.
    static const QRegularExpression marker(QStringLiteral("^[-*•–—·]\\s+"));
    struct Line {
        QString text;
        bool item = false, paragraphEnd = false;
    };
    QVector<Line> lines;
    for (const QString& raw : text.split('\n')) {
        QString clean;
        for (const char32_t c : raw.toUcs4())
            if (!isPictograph(c)) clean += QString::fromUcs4(&c, 1);
        Line l{clean.simplified()};
        if (l.text.contains(marker)) {
            l.text = l.text.remove(marker).trimmed();
            l.item = true;
        }
        if (l.text.isEmpty()) {
            if (!lines.isEmpty()) lines.last().paragraphEnd = true;
            continue;
        }
        if (l.item && !lines.isEmpty()) lines.last().paragraphEnd = true; // the line before a list item ends too
        lines << l;
    }
    QStringList out;
    for (int i = 0; i < lines.size(); ++i) {
        QString t = lines[i].text;
        static const QString ends = QStringLiteral(".!?…:;,");
        const bool last = i + 1 == lines.size();
        if (!last && (lines[i].item || lines[i].paragraphEnd) && !ends.contains(t.back())) t += '.';
        out << t;
    }
    return out.join(' ');
}

QString cacheKey(const QString& text, const Options& o)
{
    // v1: piper 2023.11.14-2; a new piper build (other sound) gets a new version here
    const QByteArray data = QStringList{"v1", o.voice, o.voiceVersion, number(std::clamp(o.speed, kMinSpeed, kMaxSpeed)),
                                        number(std::clamp(o.pause, 0.0, kMaxPause)), normalizedText(text)}
                                .join('\n')
                                .toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex().left(16));
}

QString fileName(const QString& text, const Options& options)
{
    // The first words as a hint for people looking into the folder; letters outside ASCII become their base letter
    // ("Grüße" -> "gruse") or are left out
    const QString plain = normalizedText(text).normalized(QString::NormalizationForm_KD).toLower();
    QString slug;
    for (const QChar c : plain) {
        if (c.isLetterOrNumber() && c.unicode() < 128) slug += c;
        else if (c.isSpace() && !slug.endsWith('-')) slug += '-';
        if (slug.size() >= 24) break;
    }
    while (slug.endsWith('-')) slug.chop(1);
    return "speech-" + (slug.isEmpty() ? QString() : slug + "-") + cacheKey(text, options) + ".wav";
}

QString folder(const QString& projectPath)
{
    if (projectPath.isEmpty() || projectPath.startsWith('@'))
        return QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("tts");
    const QFileInfo fi(projectPath);
    return fi.absoluteDir().filePath(fi.completeBaseName() + "-tts");
}

QStringList piperArguments(const QString& model, const Options& o, const QString& outFile, const QString& config)
{
    QStringList args{"--model", model};
    if (!config.isEmpty()) args << "--config" << config;
    return args << "--output_file" << outFile << "--length_scale" << number(1.0 / std::clamp(o.speed, kMinSpeed, kMaxSpeed))
                << "--sentence_silence" << number(std::clamp(o.pause, 0.0, kMaxPause)) << "--quiet";
}

QByteArray stdinText(const QString& text) { return normalizedText(text).toUtf8() + '\n'; }

QString voiceLanguage(const QString& voice)
{
    static const QRegularExpression re("(?:^|[/\\\\-])([a-z]{2,3})_[A-Z]{2}-");
    const QString name = QFileInfo(voice).fileName();
    const QRegularExpressionMatch m = re.match(name.startsWith("piper-voice-") ? name.mid(12) : name);
    return m.hasMatch() ? m.captured(1) : QString();
}

QString textLanguage(const QString& text)
{
    // Only words the other language does not have ("die", "was", "in", "an", "also" are in both)
    static const QSet<QString> de{"der", "das", "den", "dem", "des", "ein", "eine", "einen", "einem", "einer", "und", "oder",
        "aber", "nicht", "nur", "ich", "du", "er", "sie", "wir", "ihr", "mich", "dich", "sich", "mir", "dir", "ist", "sind",
        "bin", "bist", "wird", "werden", "haben", "habe", "hast", "hatte", "mit", "von", "vom", "zu", "zum", "zur", "auf",
        "aus", "bei", "beim", "für", "über", "unter", "nach", "vor", "wenn", "dann", "weil", "dass", "wie", "wo", "wer",
        "auch", "noch", "schon", "jetzt", "heute", "immer", "hier", "alle", "alles", "kein", "keine", "mein", "dein",
        "sein", "dieser", "diese", "dieses", "sehr", "mal", "ja", "nein", "im", "am", "kann", "muss", "machen", "macht"};
    static const QSet<QString> en{"the", "a", "and", "or", "but", "not", "only", "i", "you", "he", "she", "it", "we",
        "they", "me", "him", "them", "my", "your", "his", "our", "their", "is", "are", "am", "were", "been", "have", "has",
        "had", "with", "from", "to", "of", "on", "at", "by", "for", "about", "after", "before", "if", "then", "because",
        "that", "this", "these", "those", "how", "where", "who", "what", "when", "now", "today", "always", "here",
        "all", "no", "yes", "very", "can", "must", "do", "does", "every", "everyone", "everybody", "into", "there"};
    int german = 0, english = 0;
    static const QRegularExpression split("[^\\p{L}']+");
    for (const QString& word : text.toLower().split(split, Qt::SkipEmptyParts)) {
        const bool inDe = de.contains(word), inEn = en.contains(word);
        if (inDe && !inEn) ++german;
        if (inEn && !inDe) ++english;
        if (word.contains(QChar(0xE4)) || word.contains(QChar(0xF6)) || word.contains(QChar(0xFC)) || word.contains(QChar(0xDF)))
            ++german;
    }
    if (german == english) return {};
    return german > english ? QStringLiteral("de") : QStringLiteral("en");
}

QVector<TranscriptWord> estimateWords(const QString& text, qint64 from, qint64 to, qint64 pauseMs)
{
    const QStringList words = normalizedText(text).split(' ', Qt::SkipEmptyParts);
    QVector<TranscriptWord> out;
    if (words.isEmpty() || to <= from) return out;
    // Weight of each word: its letters (at least 2: short words still take time) plus the pause after a sentence
    // end, measured in characters at the pace of the whole text
    QVector<double> chars;
    QVector<bool> sentenceEnd;
    double total = 0;
    for (const QString& w : words) {
        int n = 0;
        for (const QChar c : w) n += c.isLetterOrNumber() ? 1 : 0;
        chars << std::max(2, n);
        total += chars.last();
        const QChar last = w.back();
        sentenceEnd << (last == '.' || last == '!' || last == '?' || last == ':' || last == ';');
    }
    int pauses = 0;
    for (int i = 0; i + 1 < words.size(); ++i) pauses += sentenceEnd[i] ? 1 : 0;
    const qint64 span = to - from;
    const qint64 pauseTotal = std::min<qint64>(span / 2, pauseMs * pauses); // never more than half the time
    const double msPerChar = (span - pauseTotal) / total;
    const double pause = pauses ? double(pauseTotal) / pauses : 0;
    double t = from;
    for (int i = 0; i < words.size(); ++i) {
        TranscriptWord w;
        w.from = qint64(std::llround(t));
        t += chars[i] * msPerChar;
        if (i + 1 < words.size() && sentenceEnd[i]) t += pause;
        w.to = i + 1 < words.size() ? qint64(std::llround(t)) : to;
        w.text = words[i];
        out << w;
    }
    return out;
}

MappedWords mapWordsToText(const QString& text, const QVector<TranscriptWord>& measured, qint64 speechFromMs,
                           qint64 speechToMs, qint64 pauseMs, const QString& measuredSource)
{
    const QString clean = normalizedText(text);
    const QStringList textWords = clean.split(' ', Qt::SkipEmptyParts);
    if (textWords.isEmpty()) {
        if (measured.isEmpty()) return {};
        return {measured, measuredSource};
    }
    if (!measured.isEmpty() && measured.size() == textWords.size()) {
        QVector<TranscriptWord> out = measured;
        for (int i = 0; i < textWords.size(); ++i) out[i].text = textWords[i];
        return {out, measuredSource};
    }
    if (!measured.isEmpty()) {
        return {estimateWords(text, measured.first().from, measured.last().to, pauseMs), QStringLiteral("whisper-span")};
    }
    return {estimateWords(text, speechFromMs, speechToMs, pauseMs), QStringLiteral("estimate")};
}

double quietThresholdDb(const QVector<double>& levelsDb)
{
    if (levelsDb.isEmpty()) return -40.0;
    QVector<double> sorted = levelsDb;
    std::sort(sorted.begin(), sorted.end());
    const double peakDb = sorted[std::min<qsizetype>(sorted.size() - 1, sorted.size() * 95 / 100)];
    if (peakDb <= -60.0) return -40.0;
    const double p10 = sorted[sorted.size() / 10];
    if (p10 > -48.0 && peakDb >= p10 + 12.0) return std::min(p10 + 6.0, peakDb - 12.0);
    return std::min(-40.0, peakDb - 25.0);
}

QPair<qint64, qint64> speechSpan(const QVector<double>& levelsDb, int blockMs, qint64 durationMs)
{
    if (levelsDb.isEmpty() || blockMs <= 0) return {0, std::max<qint64>(0, durationMs)};
    const double threshold = quietThresholdDb(levelsDb);
    qint64 first = -1, last = -1;
    for (qsizetype i = 0; i < levelsDb.size(); ++i) {
        if (levelsDb[i] > threshold) {
            if (first < 0) first = i;
            last = i;
        }
    }
    if (first < 0) return {0, std::max<qint64>(0, durationMs)};
    const qint64 fromMs = first * blockMs;
    const qint64 toMs = durationMs > 0 ? std::min(durationMs, (last + 1) * blockMs) : (last + 1) * blockMs;
    return {fromMs, std::max(fromMs, toMs)};
}

int countSyllables(const QString& text)
{
    const auto isVowel = [](QChar c) {
        const ushort u = c.unicode();
        return u == 'a' || u == 'e' || u == 'i' || u == 'o' || u == 'u' || u == 'y';
    };
    const QString norm = text.toLower().normalized(QString::NormalizationForm_KD);
    int total = 0;
    bool inWord = false;
    bool inVowel = false;
    int wordGroups = 0;
    const auto flushWord = [&] {
        if (!inWord) return;
        total += std::max(1, wordGroups);
        inWord = false;
        inVowel = false;
        wordGroups = 0;
    };
    for (const QChar c : norm) {
        if (c.category() == QChar::Mark_NonSpacing) continue;
        if (c.isLetter()) {
            inWord = true;
            if (isVowel(c)) {
                if (!inVowel) {
                    ++wordGroups;
                    inVowel = true;
                }
            } else {
                inVowel = false;
            }
        } else if (c != QLatin1Char('\'') && c != QChar(0x2019)) { // "don't" is one word
            flushWord();
        }
    }
    flushWord();
    return total;
}

bool isMusicTrackName(const QString& name)
{
    const QString t = name.trimmed();
    return !t.isEmpty()
           && (t.compare(T("Musik"), Qt::CaseInsensitive) == 0 || t.compare("Musik", Qt::CaseInsensitive) == 0
               || t.compare("Music", Qt::CaseInsensitive) == 0);
}

int freeAudioTrack(const Timeline& tl, int from, int to, int preferred, bool music)
{
    const auto isFree = [&](int i) {
        if (i < 0 || i >= tl.audio.size()) return false;
        const Track& t = tl.audio[i];
        if (t.locked) return false;
        return std::none_of(t.clips.begin(), t.clips.end(), [&](const Clip& c) { return c.start < to && c.end() > from; });
    };
    if (preferred >= 0 && (isFree(preferred) || preferred >= tl.audio.size())) return preferred;
    for (int i = 0; i < tl.audio.size(); ++i) {
        const Track& t = tl.audio[i];
        if (t.muted || t.name == kSfxTrackName || (!music && isMusicTrackName(t.name))) continue;
        if (isFree(i)) return i;
    }
    return int(tl.audio.size());
}

} // namespace Speech
