// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Render queue like in DaVinci (Deliver → Render Queue): renders the jobs of the project one after another
// via the exporter, reports progress and sets the status per job in the project (saved with it).

#include "core/RenderJob.h"
#include "core/TargetSize.h"
#include "engine/Exporter.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

class Project;
struct ProjectData;
class QThread;

class RenderQueue : public QObject {
    Q_OBJECT
public:
    explicit RenderQueue(Project* project, QObject* parent = nullptr);
    ~RenderQueue() override;

    // also between two jobs (the next one starts via timer)
    bool isRunning() const { return m_current > 0 || !m_pending.isEmpty(); }
    int currentJob() const { return m_current; } // id, 0 = none
    int currentProgress() const { return m_percent; }
    // The current job is being prepared: waiting for the graphics card probe, opening its files, stabilization
    // analyses. All of it in the background (the window stays usable, cancel() works), then progress(id, 0).
    bool isPreparing() const { return m_current > 0 && m_preparing; }

    // Renders the jobs ids in queue order (as it is when the next job starts: dragging waiting jobs changes which one
    // comes next); empty = all that are not finished yet.
    // Finished jobs in ids are rendered again. false = nothing to do or already running.
    bool start(const QVector<int>& ids = {});
    // Cancel the running job (half file is deleted) and leave the rest as they are
    void cancel();

    // Frames an export of the job leaves out at the start: the timeline's empty start (TimelineOps::leadGap) when the
    // job renders the whole timeline and does not keep it (RenderSettings::keepEmptyStart), else 0
    static int skippedStart(const RenderJob& job, const Timeline& tl);
    // The frames [from, to) the job exports of `tl` (its In/Out range, or the whole timeline after skippedStart), cut to
    // the timeline end
    static std::pair<int, int> range(const RenderJob& job, const Timeline& tl);
    // Settings for the exporter (output size, codecs, range) from a job. Picks the video encoder: with Auto or a
    // hardware encoder this may wait once per session for the graphics card probe (HardwareEncoders).
    static ExportSettings exportSettings(const RenderJob& job, const ProjectFormat& format);
    // The same with the project's media lengths (ExportSettings::mediaLengths) and a file size limit
    // (RenderSettings::maxMb) as sizePlan gives it, when that plan works out
    static ExportSettings exportSettings(const RenderJob& job, const Project& project);
    // ... for `tl`, the timeline that is rendered, where it is not the project's as it is (the CLI's `mute_tracks`):
    // everything read from a timeline (empty start, chapters, HDR, size limit) comes from it
    static ExportSettings exportSettings(const RenderJob& job, const Project& project, const Timeline& tl);
    // File size limit (RenderSettings::hasMaxMb): bit rates and size for the job's range as the timeline is now.
    // scale: the picture may get smaller; audioFixed: the sound's bit rate stays as set (else at most 128 kbit/s)
    static TargetSize::Plan sizePlan(const RenderJob& job, const Project& project, bool scale = true, bool audioFixed = false);
    static TargetSize::Plan sizePlan(const RenderJob& job, const Project& project, const Timeline& tl, bool scale, bool audioFixed);
    // A size-limited job whose file (`bytes`) is still over its limit after the last try: the note for the job (the
    // CLI's fits:false); empty when it fits or has no limit
    static QString sizeMissNote(const RenderJob& job, const Project& project, qint64 bytes);
    // The plan into the exporter's settings: its rates and size, no smart render, no other quality target
    static void applySizePlan(ExportSettings& s, const TargetSize::Plan& plan);
    // Quality "like source": the video bit rate (kbit/s) the job would aim at with the timeline as it is now (its range,
    // output size and frame rate); 0 = another quality or nothing known (renders as "High"). Probes the files' headers.
    static int sourceBitrateK(const RenderJob& job, const Project& project);
    // A review render (marks drawn onto every frame): no smart render, the fastest encoder setting, lower quality; the
    // own H.264 encoder (no fast setting) becomes plain H.264
    static void makeReview(ExportSettings& s);

    // Review render (RenderJob::review): what is burned into its frames. Made by the app (cli/RenderReview: cuts,
    // beats of the music track, hits, sections …) from a copy of the project, in a worker thread while the job is
    // being prepared; called with the job's timeline (sequence id, 0 = the open one). `cancel` turns true when the job
    // is canceled or the queue goes away: return soon (anything; the result is dropped). The job renders the timeline
    // as it was when the copy was taken, so the marks fit it. Not set (a bare engine): a review job renders its small
    // fast picture without marks.
    using Overlay = std::function<void(uint8_t* rgba, int width, int height, int64_t frame)>;
    using ReviewMarks = std::function<Overlay(const ProjectData& project, int sequence, const std::atomic<bool>& cancel)>;
    static void setReviewMarks(ReviewMarks make);

    // After a job is done its file's sound is measured in the background (AudioAnalysis::finishedSound) and noted with
    // the job (RenderJob::sound); the next job does not wait for it. Nothing is noted for files without (audible)
    // sound, review renders, or when the file cannot be read. It stops when the job goes, is rendered again or another
    // job writes the same file.
    bool isMeasuring() const { return !m_measuring.isEmpty(); }
    // Tests: something else than AudioAnalysis::finishedSound ({} = that again)
    using SoundCheck = std::function<std::optional<FinishedSound>(const QString& path, const std::function<bool(double)>& goOn)>;
    static void setSoundCheck(SoundCheck check);

signals:
    void progress(int jobId, int percent); // percent 0 = preparing has ended, frames are rendered
    void preparing(int jobId);             // a job starts: preparing (isPreparing()) until its first progress()
    void runningChanged(bool running);
    void jobFinished(int jobId, RenderStatus status);
    void finished(int done, int failed); // queue finished resp. canceled

private:
    // The timeline of the running job as it is rendered, to measure the finished file's sound
    struct RenderedMix {
        ProjectFormat format;
        std::shared_ptr<const Timeline> timeline;
        int sequence = 0; // its id (RenderJob::sequence may be 0 = the open one)
        int from = 0, to = 0;
        QHash<QString, int> mediaLengths; // as the exporter has them
    };

    void next();
    bool launch(); // starts the exporter for m_current; false = failed at once (status set)
    void makeReviewMarks(const RenderJob& job); // in a worker thread, then launch() again with m_overlay
    void onExportFinished(bool ok, const QString& message);
    void measureSound(const RenderJob& job, const RenderedMix& mix); // in a worker thread
    void dropStaleMeasurements(); // cancels those whose job is gone, waits or renders again
    // Measurements still reading `path` are canceled; true = launch() comes again when they have let go of it
    bool waitForFile(const QString& path);
    // A job with a size limit came out larger: renders it once more at a lower rate (true = started that)
    bool retryForSize(int id);
    // sourceBitrateK >= 0: quality "like source" aimed at it (0 = unknown, "High"); kept with the job
    void setStatus(int id, RenderStatus status, const QString& message = {}, qint64 ms = -1, const QString& encoder = {},
                   int sourceBitrateK = -1);

    Project* m_project;
    Exporter* m_exporter;
    QVector<int> m_pending;
    int m_run = 0; // counts up on start/cancel: a still scheduled follow-up job of an old run does not start
    int m_current = 0;
    int m_percent = 0;
    bool m_preparing = false;
    int m_retryVideoK = 0; // the running job's second try for its size limit: this video rate (0 = first try)
    QMetaObject::Connection m_probeWait; // waiting for the graphics card probe (HardwareEncoders::notifier)
    // Review job: its marks are being made (m_marksJob = that run's token; a canceled one's result is dropped)
    int m_marksJob = 0;
    bool m_marksReady = false;
    Overlay m_overlay;
    std::optional<Timeline> m_marksTimeline; // the timeline the marks were made of (rendered as it was then)
    struct MarksThread {
        QPointer<QThread> thread;
        std::shared_ptr<std::atomic<bool>> cancel;
    };
    std::optional<RenderedMix> m_mix;
    struct Measuring {
        QPointer<QThread> thread;
        std::shared_ptr<std::atomic<bool>> cancel;
        int job = 0, token = 0;
        QString path;
    };
    QVector<Measuring> m_measuring; // still running, the canceled ones too
    bool m_fileWait = false;        // the current job waits for a canceled measurement to let go of its file
    QVector<MarksThread> m_threads; // still running mark threads (canceled and waited for when the queue goes)
    int m_done = 0, m_failed = 0;
    bool m_canceling = false;
    QElapsedTimer m_clock;
};
