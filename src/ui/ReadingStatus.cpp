// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/ReadingStatus.h"

#include "core/I18n.h"
#include "engine/MediaCache.h"
#include "ui/BackgroundJobs.h"

#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace {

const QString kJob = QStringLiteral("reading");

QString describe(const MediaCache::Reading& r)
{
    const QString file = QFileInfo(r.path).fileName();
    if (r.waveform && r.filmstrip) return T("Liest %1 ein (Wellenform und Filmstreifen)").arg(file);
    return (r.waveform ? T("Liest %1 ein (Wellenform)") : T("Liest %1 ein (Filmstreifen)")).arg(file);
}

// In the status bar there is room for a name, not for the rest as well: that stands in the tooltip
QString brief(const MediaCache::Reading& r)
{
    constexpr int kMost = 28; // characters; the end of a name (a date, a number) tells as much as its start
    QString file = QFileInfo(r.path).fileName();
    if (file.size() > kMost) file = file.left(kMost / 2 - 1) + QChar(0x2026) + file.right(kMost / 2);
    return T("Liest %1 ein").arg(file);
}

} // namespace

ReadingStatus::ReadingStatus(MediaCache* cache, BackgroundJobs* jobs, int showAfterMs, int goneAfterMs)
    : QObject(jobs), m_cache(cache), m_jobs(jobs), m_showAfterMs(showAfterMs), m_goneAfterMs(goneAfterMs)
{
    m_later.setSingleShot(true);
    connect(&m_later, &QTimer::timeout, this, &ReadingStatus::update);
    connect(cache, &MediaCache::readingChanged, this, &ReadingStatus::update, Qt::QueuedConnection);
    if (jobs->hasJob(kJob)) m_since.start(); // taken over from the indicator before (MainWindow::rebuildUi)
    update();
}

void ReadingStatus::update()
{
    const QVector<MediaCache::Reading> now = m_cache->reading();
    if (now.isEmpty()) {
        if (!m_since.isValid()) return;
        if (!m_ending) { // the next file may follow at once
            m_ending = true;
            m_later.start(m_goneAfterMs);
        } else if (!m_later.isActive()) {
            m_ending = false;
            m_since.invalidate();
            m_named.invalidate();
            m_jobs->removeJob(kJob);
        }
        return;
    }
    if (std::exchange(m_ending, false)) m_later.stop();
    if (!m_since.isValid()) m_since.start();
    // Short jobs show nothing; a row of short files does not change the name faster than one can read it
    const qint64 wait = std::max(m_showAfterMs - m_since.elapsed(), m_named.isValid() ? 1000 - m_named.elapsed() : qint64(0));
    if (wait > 0 && !(m_jobs->hasJob(kJob) && !m_named.isValid())) {
        if (!m_later.isActive()) m_later.start(int(wait));
        return;
    }
    QStringList lines;
    for (const MediaCache::Reading& r : now) lines << describe(r);
    BackgroundJobs::Job job;
    job.text = brief(now.first());
    lines << T("Nur einmal pro Datei, das Ergebnis wird gespeichert. Das Tempo lässt sich in den Einstellungen unter "
               "Allgemein › Leistung begrenzen.");
    job.toolTip = lines.join('\n');
    job.quiet = true;
    m_jobs->setJob(kJob, job);
    m_named.start();
}
