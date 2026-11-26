// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Chapters.h"

#include "core/I18n.h"
#include "core/TimelineOps.h"

#include <QLocale>

#include <algorithm>
#include <cmath>

namespace Chapters {

namespace {
// A title on one line (a name typed with a line break would break the text list and some players)
QString oneLine(QString s) { return s.replace('\r', ' ').replace('\n', ' ').simplified(); }
} // namespace

bool hasNamed(const Timeline& tl, int from, int to)
{
    for (int m : tl.markers)
        if ((to <= from || (m >= from && m < to)) && !TimelineOps::markerName(tl, m).trimmed().isEmpty()) return true;
    return false;
}

QVector<Chapter> forRange(const Timeline& tl, int from, int to, double fps)
{
    QVector<Chapter> out;
    if (fps <= 0 || to <= from) return out;
    const auto ms = [&](int frame) { return qint64(std::llround((frame - from) * 1000.0 / fps)); };
    QString before; // the last named marker before the range: the chapter the range starts in
    for (int m : tl.markers) {
        const QString name = oneLine(TimelineOps::markerName(tl, m));
        if (name.isEmpty()) continue;
        if (m < from) {
            before = name;
            continue;
        }
        if (m >= to) break;
        out << Chapter{ms(m), 0, name};
    }
    if (out.isEmpty()) return out;
    if (out.first().startMs > 0) out.prepend(Chapter{0, 0, before.isEmpty() ? T("Intro") : before});
    const qint64 end = ms(to);
    for (int i = 0; i < out.size(); ++i) out[i].endMs = i + 1 < out.size() ? out[i + 1].startMs : end;
    return out;
}

QString clock(qint64 ms, bool hours)
{
    const qint64 s = std::max<qint64>(0, ms / 1000); // YouTube counts whole seconds: the chapter's own second
    if (hours) return QString("%1:%2:%3").arg(s / 3600).arg((s / 60) % 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'));
    return QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}

QString youtubeText(const QVector<Chapter>& chapters)
{
    if (chapters.isEmpty()) return {};
    const bool hours = chapters.last().endMs >= 3600 * 1000;
    QStringList lines;
    for (const Chapter& c : chapters) lines << clock(c.startMs, hours) + ' ' + c.title;
    return lines.join('\n');
}

QStringList youtubeProblems(const QVector<Chapter>& chapters)
{
    QStringList out;
    if (chapters.isEmpty()) return {T("Keine Kapitel: benenne Marker in der Timeline (Rechtsklick ins Lineal).")};
    if (chapters.first().startMs != 0) out << T("Das erste Kapitel muss bei 0:00 beginnen.");
    if (chapters.size() < kYoutubeMinChapters)
        out << T("YouTube braucht mindestens %1 Kapitel, hier sind es %2.").arg(kYoutubeMinChapters).arg(chapters.size());
    const bool hours = chapters.last().endMs >= 3600 * 1000;
    for (const Chapter& c : chapters)
        if (c.endMs - c.startMs < kYoutubeMinMs)
            out << T("Kapitel „%1“ (%2) ist nur %3 s lang, YouTube verlangt mindestens 10 s.")
                       .arg(c.title, clock(c.startMs, hours))
                       .arg(QLocale().toString((c.endMs - c.startMs) / 1000.0, 'f', 1)); // "2,0" in German
    return out;
}

QString youtubeSummary(const QVector<Chapter>& chapters)
{
    if (youtubeProblems(chapters).isEmpty()) return {};
    if (chapters.isEmpty()) return T("Keine Kapitel");
    const auto shortOnes = std::count_if(chapters.cbegin(), chapters.cend(),
                                         [](const Chapter& c) { return c.endMs - c.startMs < kYoutubeMinMs; });
    const bool few = chapters.size() < kYoutubeMinChapters;
    if (few && shortOnes > 0)
        return T("%1 Kapitel, %2 kürzer als 10 s – YouTube nimmt die Liste so nicht an").arg(chapters.size()).arg(shortOnes);
    if (few) return T("Nur %1 Kapitel – YouTube nimmt erst ab 3 eine Liste an").arg(chapters.size());
    if (shortOnes > 0) return T("%1 Kapitel kürzer als 10 s – YouTube nimmt die Liste so nicht an").arg(shortOnes);
    return T("YouTube nimmt die Liste so nicht an");
}

} // namespace Chapters
