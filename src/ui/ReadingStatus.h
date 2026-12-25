// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Tells in the background jobs line which file is being read in and what for ("Reading film.mkv (waveform)"): a film on
// a server fills the line for a while, and without a word that looks like anything but a video editor. Quiet: only
// after a second of reading, behind every other job, one name for at least a second, gone shortly after the end.

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>

class BackgroundJobs;
class MediaCache;

class ReadingStatus : public QObject {
    Q_OBJECT
public:
    // A child of `jobs`
    ReadingStatus(MediaCache* cache, BackgroundJobs* jobs, int showAfterMs = 1000, int goneAfterMs = 500);

private:
    void update();
    MediaCache* m_cache;
    BackgroundJobs* m_jobs;
    const int m_showAfterMs, m_goneAfterMs;
    QElapsedTimer m_since;  // reading without a longer break since then (invalid: nothing is read)
    QElapsedTimer m_named;  // the line's text is this old
    QTimer m_later;         // looks again
    bool m_ending = false;  // nothing is read any more, the line waits for the next file a moment
};
