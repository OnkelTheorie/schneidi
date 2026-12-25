// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Work running in the background, shown small at the bottom right of the main window (its page bar): a slim bar, one
// line of text ("Proxy 2/5 – clip.mp4 – 34 %") and a ✕ that cancels. Any part of the app reports there by an id
// (proxies today; render queue, transcription and analysis can follow): setJob() while it runs, finishJob() at the
// end - the done text stays a moment, then the indicator hides once no job is left. Several jobs: the first one is
// shown, the others counted ("+1"); the tooltip lists all of them. A notice (a failure to report) stays until its ✕.

#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>
#include <functional>

class ElidedLabel;
class QProgressBar;
class QTimer;
class QToolButton;

class BackgroundJobs : public QWidget {
    Q_OBJECT
public:
    struct Job {
        QString text;                // one short line
        double fraction = -1;        // 0..1, below 0 = busy without a known amount
        QString toolTip;             // details (what is waiting)
        std::function<void()> cancel; // empty = no ✕
        QString cancelToolTip;        // what the ✕ does, when not "Abbrechen" (e.g. it pauses)
        // A message, not work (e.g. "3 proxies failed", details in the tooltip): no bar, not counted as running, shown
        // when nothing runs, stays until its ✕ (cancel: dismiss it) or removeJob
        bool notice = false;
        // Going on by itself, only good to know (files being read in): text without a bar, behind everything else, not counted
        bool quiet = false;
    };

    explicit BackgroundJobs(QWidget* parent = nullptr);

    void setJob(const QString& id, const Job& job);
    // The job ended: `doneText` is shown for holdMs(), then the job goes (a new setJob in between keeps it)
    void finishJob(const QString& id, const QString& doneText);
    void removeJob(const QString& id);
    // Every job of `other` - running, notices, just finished (their done text) - (the indicator the window had
    // before it built its widgets again, MainWindow::rebuildUi); their next update brings their text in the new language
    void adoptJobs(const BackgroundJobs& other);

    QStringList jobIds() const;
    bool hasJob(const QString& id) const;
    // What the indicator shows now (tests)
    QString text() const;
    int percent() const; // -1 = busy bar or a done text
    int holdMs() const { return m_holdMs; }
    // Small form for the phone's top bar: the bar above a short line (percent or the elided text) and the ✕; a tap on
    // it emits detailsRequested (touch has no tooltip: MainWindow shows the full text)
    void setCompact(bool on);
    bool compact() const { return m_compact; }

signals:
    void detailsRequested(const QString& text);

protected:
    void mouseReleaseEvent(class QMouseEvent* event) override;

public:
    void setHoldMs(int ms) { m_holdMs = ms; } // tests

private:
    struct Entry {
        QString id;
        Job job;
        bool done = false;
        QTimer* timer = nullptr;
    };
    int indexOf(const QString& id) const;
    const Entry* shownEntry() const; // the one the line shows: the first running job, else a notice, else a done one
    void refresh();

    QVector<Entry> m_jobs;
    QProgressBar* m_bar;
    ElidedLabel* m_text;
    QToolButton* m_cancel;
    int m_holdMs = 2000;
    bool m_compact = false;
};
