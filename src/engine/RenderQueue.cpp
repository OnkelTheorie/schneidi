// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/RenderQueue.h"

#include "core/ChannelLayout.h"
#include "core/Chapters.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "engine/DeviceMedia.h"
#include "engine/ExportWriter.h"
#include "engine/HardwareEncoders.h"
#include "engine/MediaProbe.h"
#include "core/SourceBitrate.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QLocale>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
RenderQueue::ReviewMarks g_reviewMarks;
RenderQueue::SoundCheck g_soundCheck;

// Two spellings of one file (a link, on Windows other case) count as the same
bool samePath(const QString& a, const QString& b) { return a == b || QFileInfo(a) == QFileInfo(b); }

const RenderJob* findJob(const Project& project, int id)
{
    for (const RenderJob& j : project.renderQueue())
        if (j.id == id) return &j;
    return nullptr;
}

// What a finished job wrote: the file (an image sequence: its folder) and the subtitle files beside it
QStringList outputFiles(const RenderJob& job)
{
    QStringList out{job.settings.kind() == RenderKind::ImageSequence ? imageSequenceDir(job.path) : job.path};
    if (job.settings.subtitles == RenderSettings::SrtFile || job.settings.subtitles == RenderSettings::VttFile) {
        const QFileInfo fi(job.path);
        for (const QFileInfo& sub : fi.dir().entryInfoList({fi.completeBaseName() + "*.srt",
                                                             fi.completeBaseName() + "*.vtt"}, QDir::Files))
            out << sub.absoluteFilePath();
    }
    return out;
}
}

void RenderQueue::setSoundCheck(SoundCheck check) { g_soundCheck = std::move(check); }

void RenderQueue::setReviewMarks(ReviewMarks make) { g_reviewMarks = std::move(make); }

RenderQueue::RenderQueue(Project* project, QObject* parent)
    : QObject(parent), m_project(project), m_exporter(new Exporter(this))
{
    connect(m_exporter, &Exporter::progress, this, [this](int percent) {
        if (!m_current || m_preparing) return;
        m_percent = percent;
        emit progress(m_current, percent);
    });
    connect(m_exporter, &Exporter::started, this, [this] {
        if (!m_current) return;
        m_preparing = false;
        emit progress(m_current, 0);
    });
    connect(m_exporter, &Exporter::finished, this, &RenderQueue::onExportFinished);
    connect(m_project, &Project::renderQueueChanged, this, &RenderQueue::dropStaleMeasurements);
}

RenderQueue::~RenderQueue()
{
    // A review job's marks still being made (on its own copy of the project): stop it, wait for it, delete it
    for (const MarksThread& m : std::as_const(m_threads)) m.cancel->store(true);
    for (const MarksThread& m : std::as_const(m_threads))
        if (m.thread) {
            m.thread->wait();
            delete m.thread.data();
        }
    // A finished file's sound still being measured: stop it. One that hangs in a read (a network folder that is gone)
    // is left behind: it has copies of all it uses and deletes itself, closing must not wait for the network
    for (const Measuring& m : std::as_const(m_measuring)) m.cancel->store(true);
    QElapsedTimer waited;
    waited.start();
    for (const Measuring& m : std::as_const(m_measuring))
        if (m.thread && m.thread->wait(QDeadlineTimer(std::max<qint64>(0, 2000 - waited.elapsed())))) delete m.thread.data();
}

int RenderQueue::skippedStart(const RenderJob& job, const Timeline& tl)
{
    if (job.inOut || job.settings.keepEmptyStart) return 0;
    const int lead = TimelineOps::leadGap(tl, true);
    return lead < TimelineOps::endFrame(tl) ? lead : 0; // (nothing but subtitles: nothing to render anyway)
}

std::pair<int, int> RenderQueue::range(const RenderJob& job, const Timeline& tl)
{
    const int end = TimelineOps::endFrame(tl);
    const int from = job.inOut ? std::clamp(job.from, 0, end) : skippedStart(job, tl);
    const int to = job.inOut && job.to >= 0 ? std::clamp(job.to + 1, from, end) : end;
    return {from, to};
}

ExportSettings RenderQueue::exportSettings(const RenderJob& job, const ProjectFormat& format)
{
    const RenderFormatInfo& f = renderFormat(job.settings.format);
    ExportSettings s;
    s.path = job.path;
    s.format = format;
    s.videoCodec = f.videoCodec;
    if (f.hardware) { // H.264/H.265: software or hardware encoder (may probe the graphics card once)
        const HardwareEncoders::Choice c = HardwareEncoders::resolve(job.settings.encoder, job.settings.format);
        s.videoCodec = c.codec;
        s.softwareCodec = c.fallback;
        s.encoderNote = c.note;
    }
    s.audioCodec = job.settings.audioCodec();
    s.audioSampleFormat = job.settings.audioSampleFormat();
    s.rate = job.settings.outputRate(format.rate);
    s.pixFmt = f.pixFmt;
    s.output = f.kind == RenderKind::Gif             ? ExportSettings::Output::Gif
               : f.kind == RenderKind::ImageSequence ? ExportSettings::Output::ImageSequence
                                                     : ExportSettings::Output::File;
    s.outputColor = job.settings.canOutputColor() ? job.settings.outputColor : OutputColorSpace::Auto;
    s.codecOptions = QString(f.options).split(' ', Qt::SkipEmptyParts);
    s.crf = job.settings.crf();
    s.audioBitrateK = job.settings.audioBitrateK;
    s.audioChannels = job.settings.audioChannels; // 0 = the mix's format (Timeline::audioChannels)
    s.threads = Exporter::savedThreads(); // applies per machine, not per job
    // Size fixed when adding; without it (audio only, old file) per the settings
    s.size = job.size.isEmpty() ? job.settings.outputSize(format.size()) : job.size;
    if (job.settings.audioOnly()) s.size = format.size(); // is not rendered, but convert nothing
    s.burnSubtitles = job.settings.subtitles == RenderSettings::BurnSubtitles;
    // H.264/H.265 at quality "High", "Web" or "Like source": copied pictures keep the file's bit rate (a camera or game
    // recording often has 50–130 Mbit/s), so "Medium"/"Small" encode everything and "Web" copies only below its cap
    // (ExportWriter); "Like source" aims at the files' rate anyway
    s.smartRender = job.settings.smartRender && s.outputColor == OutputColorSpace::Auto && f.hardware
                    && (job.settings.quality == 0 || job.settings.quality == RenderSettings::kQualityWeb
                        || job.settings.quality == RenderSettings::kQualitySource);
    s.sourceQuality = job.settings.sourceQuality();
    if (job.settings.subtitles == RenderSettings::SrtFile || job.settings.subtitles == RenderSettings::VttFile) {
        const QFileInfo fi(job.path);
        s.subtitlePath = fi.dir().filePath(fi.completeBaseName()
                                           + (job.settings.subtitles == RenderSettings::VttFile ? ".vtt" : ".srt"));
    }
    s.embedSubtitles = job.settings.embedSubtitles && job.settings.canEmbedSubtitles();
    s.chapters = job.settings.chapters && job.settings.canChapters(job.path); // (only named markers make any)
    s.separateAudioTracks = job.settings.separateAudio && job.settings.canSeparateAudio(job.path);
    s.maxBitrateK = job.settings.maxBitrateK(s.size, s.rate.num > 0 ? s.rate : format.rate);
    if (job.inOut) {
        s.from = std::max(0, job.from);
        s.to = job.to;
    }
    if (job.review) makeReview(s);
    return s;
}

void RenderQueue::makeReview(ExportSettings& s)
{
    // Small and fast: every frame is drawn on (nothing copied), the fastest encoder setting
    s.smartRender = false;
    s.outputColor = OutputColorSpace::Auto;
    s.preset = "ultrafast";
    s.crf = std::max(s.crf, 28);
    s.sourceQuality = false; // quality "Like source" would aim at the recordings' full bit rate: a constant quality
    // The own H.264 encoder has no fast preset (it ignores "preset"; two passes with a cap): plain H.264 instead
    if (ExportWriter::isOwnH264(s.videoCodec)) {
        const HardwareEncoders::Choice c = HardwareEncoders::resolve(VideoEncoder::Software, QStringLiteral("h264"));
        if (!c.codec.isEmpty()) {
            s.videoCodec = c.codec;
            s.softwareCodec = c.fallback;
        }
    }
}

ExportSettings RenderQueue::exportSettings(const RenderJob& job, const Project& project)
{
    return exportSettings(job, project, project.renderTimeline(job.sequence));
}

ExportSettings RenderQueue::exportSettings(const RenderJob& job, const Project& project, const Timeline& tl)
{
    ExportSettings s = exportSettings(job, project.sequenceFormat(job.sequence)); // the timeline's own resolution
    // The whole timeline: from its first clip, unless the job keeps the empty start (the timeline as it is now)
    if (const int skip = skippedStart(job, tl); skip > 0) s.from = skip;
    // YouTube's chapter list next to the file, when the range has named markers (none: no empty file)
    if (job.settings.chaptersFile && !job.review) {
        const int end = TimelineOps::endFrame(tl);
        // The range as the Exporter renders it: cut to the timeline end (a named marker behind it is no chapter)
        if (Chapters::hasNamed(tl, s.from, s.to >= 0 ? std::min(s.to + 1, end) : end))
            s.chaptersPath = chaptersFilePath(job.path);
    }
    for (const MediaInfo& m : project.media()) s.mediaLengths.insert(m.path, m.length);
    // HDR files shown as they are: passed through (a 10-bit format), see Exporter::hdrPassThrough
    if (!s.videoCodec.isEmpty() && !job.review) {
        const int end = TimelineOps::endFrame(tl);
        s.hdr = Exporter::hdrPassThrough(tl, s.from, s.to >= 0 ? std::min(s.to + 1, end) : end,
                                         [&project](const QString& path) {
                                             // The Media Pool's mark (HdrScan), else the file itself (the CLI's
                                             // projects never had the scan; cached per file)
                                             const MediaInfo* m = project.mediaInfo(path);
                                             if (m && !m->hdr.isEmpty()) return m->hdr;
                                             if (m && m->isImage) return QString();
                                             return QString::fromLatin1(HdrTone::name(MediaProbe::hdrTransfer(path)));
                                         },
                                         &s.hdrSource);
    }
    if (job.settings.hasMaxMb() && !job.review)
        if (const TargetSize::Plan p = sizePlan(job, project, tl, true, false); p.ok) applySizePlan(s, p);
    return s;
}

TargetSize::Plan RenderQueue::sizePlan(const RenderJob& job, const Project& project, bool scale, bool audioFixed)
{
    return sizePlan(job, project, project.renderTimeline(job.sequence), scale, audioFixed);
}

TargetSize::Plan RenderQueue::sizePlan(const RenderJob& job, const Project& project, const Timeline& tl, bool scale,
                                       bool audioFixed)
{
    const ProjectFormat format = project.sequenceFormat(job.sequence);
    const RenderFormatInfo& f = renderFormat(job.settings.format);
    const auto [from, to] = range(job, tl);
    const FrameRate rate = job.settings.outputRate(format.rate);
    TargetSize::Input in;
    in.maxMb = job.settings.maxMb;
    in.seconds = format.rate.fps() > 0 ? (to - from) / format.rate.fps() : 0;
    in.fps = rate.fps();
    in.size = job.size.isEmpty() ? job.settings.outputSize(format.size()) : job.size;
    in.scale = scale;
    in.sound = job.settings.hasAudio();
    in.audioK = job.settings.audioBitrateK;
    in.audioFixed = audioFixed;
    if (job.settings.separateAudio && job.settings.canSeparateAudio(job.path)) // the mix + one stream per track
        in.audioStreams = 1 + int(Exporter::separateAudioTracks(tl).size());
    if (job.settings.audioCodec() == QLatin1String("ac3")) { // fixed by the codec
        const int channels = job.settings.audioChannels > 0 ? job.settings.audioChannels : ChannelLayout::valid(tl.audioChannels);
        in.audioK = RenderSettings::ac3BitrateK(channels);
        in.audioFixed = true;
    }
    in.extension = QFileInfo(job.path).suffix().toLower();
    in.videoCodec = f.videoCodec;
    return TargetSize::plan(in);
}

void RenderQueue::applySizePlan(ExportSettings& s, const TargetSize::Plan& plan)
{
    if (!plan.ok) return;
    s.targetBitrateK = plan.videoK;
    if (plan.audioK > 0) s.audioBitrateK = plan.audioK;
    s.size = plan.size;
    s.smartRender = false; // a copied stretch keeps the source's rate
    s.sourceQuality = false;
    s.maxBitrateK = 0;
}

int RenderQueue::sourceBitrateK(const RenderJob& job, const Project& project)
{
    if (!job.settings.sourceQuality()) return 0;
    const ProjectFormat format = project.sequenceFormat(job.sequence);
    const QSize size = job.size.isEmpty() ? job.settings.outputSize(format.size()) : job.size;
    const Timeline tl = project.renderTimeline(job.sequence);
    return SourceBitrate::target(tl, job.inOut ? job.from : skippedStart(job, tl), job.inOut ? job.to : -1, size,
                                 job.settings.outputRate(format.rate),
                                 [](const QString& path) { return MediaProbe::videoRate(path); })
        .targetK;
}

bool RenderQueue::start(const QVector<int>& ids)
{
    if (isRunning()) return false;
    m_pending.clear();
    for (const RenderJob& j : m_project->renderQueue()) {
        const bool wanted = ids.isEmpty() ? j.status != RenderStatus::Done : ids.contains(j.id);
        if (wanted) m_pending << j.id;
    }
    if (m_pending.isEmpty()) return false;
    ++m_run;
    m_done = m_failed = 0;
    QVector<RenderJob> q = m_project->renderQueue(); // in one go: every change rebuilds the queue's cards
    for (RenderJob& j : q)
        if (m_pending.contains(j.id)) {
            j.status = RenderStatus::Queued;
            j.message.clear();
        }
    m_project->setRenderQueue(q);
    emit runningChanged(true);
    next();
    return true;
}

void RenderQueue::next()
{
    while (!m_pending.isEmpty()) {
        // The first job of this run in the queue's order as it is now (jobs may have been dragged meanwhile)
        const auto& q = m_project->renderQueue();
        const auto it = std::find_if(q.cbegin(), q.cend(), [this](const RenderJob& j) { return m_pending.contains(j.id); });
        if (it == q.cend()) { // the rest was deleted meanwhile
            m_pending.clear();
            break;
        }
        const RenderJob job = *it;
        const int id = job.id;
        m_pending.removeOne(id);
        m_current = id;
        m_percent = 0;
        m_preparing = true;
        setStatus(id, RenderStatus::Rendering);
        m_clock.start();
        emit preparing(id);
        // Auto or a hardware encoder needs the graphics card probe (once per session, a few seconds): wait for it
        // without blocking the window, then start
        if (renderFormat(job.settings.format).hardware && job.settings.encoder != VideoEncoder::Software
            && !HardwareEncoders::probed()) {
            HardwareEncoders::probeInBackground(); // no-op when it runs already
            m_probeWait = connect(HardwareEncoders::notifier(), &HardwareEncoders::Notifier::probed, this, [this] {
                disconnect(m_probeWait);
                if (!launch()) next();
            });
            if (!HardwareEncoders::probed()) return; // continues when the probe has finished
            disconnect(m_probeWait); // finished in between
        }
        if (launch()) return; // continues in onExportFinished
    }
    m_current = 0;
    m_preparing = false;
    emit runningChanged(false);
    emit finished(m_done, m_failed);
}

bool RenderQueue::launch()
{
    const int id = m_current;
    const auto& q = m_project->renderQueue();
    const auto it = std::find_if(q.cbegin(), q.cend(), [id](const RenderJob& j) { return j.id == id; });
    QString error;
    // A size limit too small for the range (an empty range is not that: the exporter names it)
    const auto tooSmall = [this](const RenderJob& j) {
        if (!j.settings.hasMaxMb() || j.review) return false;
        const TargetSize::Plan p = sizePlan(j, *m_project);
        return !p.ok && !p.empty;
    };
    if (it == q.cend()) { // cannot happen: the running job is not deleted (RenderQueuePanel::removeJobs)
        error = T("Export abgebrochen.");
    } else if (waitForFile(it->path)) {
        return true; // launch() again when the file is free
    } else if (it->sequence && !m_project->sequence(it->sequence)) {
        error = T("Die Timeline gibt es nicht mehr.");
    } else if (it->review && g_reviewMarks && !m_marksReady) {
        makeReviewMarks(*it); // launch() again when the marks are there
        return true;
    } else if (tooSmall(*it)) {
        error = T("Passt nicht in %1 MB: für diese Länge bleibt zu wenig Bitrate fürs Bild. Bereich kürzen oder die "
                  "Grenze erhöhen.").arg(QLocale().toString(it->settings.maxMb, 'g', 4));
    } else {
        ExportSettings es = exportSettings(*it, *m_project);
        if (m_retryVideoK > 0 && es.targetBitrateK > 0) es.targetBitrateK = m_retryVideoK; // a size limit's second try
        // A review job renders the timeline its marks were made of (an edit while they were made would not fit them)
        const Timeline tl = it->review && m_marksTimeline ? *m_marksTimeline : m_project->renderTimeline(it->sequence);
        if (it->review) es.overlay = std::move(m_overlay);
        m_mix.reset();
        if (it->settings.hasAudio() && !it->review) { // (a review render is only for looking at the edit)
            const auto [from, to] = range(*it, tl);
            m_mix = RenderedMix{m_project->sequenceFormat(it->sequence), std::make_shared<const Timeline>(tl),
                                it->sequence ? it->sequence : m_project->currentSequence(), from, to, es.mediaLengths};
        }
        m_marksReady = false;
        m_overlay = {};
        m_marksTimeline.reset();
        // Preparing (opening the files) goes on in the background until the exporter reports started()
        if (m_exporter->start(tl, es, &error)) return true;
    }
    m_mix.reset();
    m_retryVideoK = 0;
    m_marksReady = false;
    m_overlay = {};
    m_marksTimeline.reset();
    m_current = 0;
    m_preparing = false;
    ++m_failed;
    setStatus(id, RenderStatus::Failed, error);
    emit jobFinished(id, RenderStatus::Failed);
    return false;
}

void RenderQueue::makeReviewMarks(const RenderJob& job)
{
    static int tokens = 0;
    const int token = ++tokens, id = job.id, sequence = job.sequence;
    m_marksJob = token;
    m_marksTimeline = m_project->renderTimeline(sequence); // the same moment as the copy for the marks
    auto result = std::make_shared<Overlay>();
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    QThread* t = QThread::create([data = m_project->data(), sequence, result, cancel, make = g_reviewMarks] {
        *result = make(data, sequence, *cancel);
    });
    m_threads << MarksThread{t, cancel};
    connect(t, &QThread::finished, this, [this, t, token, id, result, cancel] {
        m_threads.erase(std::remove_if(m_threads.begin(), m_threads.end(),
                                       [t](const MarksThread& m) { return m.thread == t || !m.thread; }),
                        m_threads.end());
        t->deleteLater();
        if (cancel->load() || m_marksJob != token || m_current != id) return; // canceled meanwhile
        m_marksJob = 0;
        m_overlay = *result;
        m_marksReady = true;
        if (!launch()) next();
    });
    t->start(QThread::LowPriority);
}

void RenderQueue::measureSound(const RenderJob& job, const RenderedMix& mix)
{
    static int tokens = 0;
    const int token = ++tokens, id = job.id;
    auto result = std::make_shared<std::optional<FinishedSound>>();
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    QThread* t = QThread::create([path = job.path, mix, channels = m_exporter->audioChannels(), result,
                                  cancel, check = g_soundCheck] {
        const auto goOn = [&cancel](double) { return !cancel->load(); };
        *result = check ? check(path, goOn)
                        : AudioAnalysis::finishedSound(path, mix.format, *mix.timeline, mix.from, mix.to, channels, goOn,
                                                         mix.mediaLengths);
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater); // (also one the queue has left behind)
    m_measuring << Measuring{t, cancel, id, token, job.path};
    m_project->noteRenderSound(id, token, std::nullopt);
    connect(t, &QThread::finished, this, [this, t, token, id, result, cancel, timeline = mix.timeline, sequence = mix.sequence] {
        m_measuring.erase(std::remove_if(m_measuring.begin(), m_measuring.end(),
                                         [t](const Measuring& m) { return m.thread == t || !m.thread; }),
                          m_measuring.end());
        if (const RenderJob* j = findJob(*m_project, id);
            !cancel->load() && j && j->soundCheck == token && j->status == RenderStatus::Done) {
            const bool audible = *result && (*result)->truePeakDb > -90; // (a silent sound track says nothing)
            if (audible) m_project->noteRenderSound(id, 0, *result, timeline, sequence);
            else m_project->noteRenderSound(id, 0, std::nullopt);
        }
        if (m_fileWait) { // the current job writes this file or one still being let go
            m_fileWait = false;
            if (!launch()) next();
        }
    });
    t->start(QThread::LowPriority);
}

void RenderQueue::dropStaleMeasurements()
{
    for (const Measuring& m : std::as_const(m_measuring)) {
        const RenderJob* j = findJob(*m_project, m.job);
        if (!j || j->soundCheck != m.token || j->status != RenderStatus::Done) m.cancel->store(true);
    }
}

bool RenderQueue::waitForFile(const QString& path)
{
    m_fileWait = false;
    for (const Measuring& m : std::as_const(m_measuring))
        if (samePath(m.path, path)) {
            m.cancel->store(true);
            m_fileWait = true;
        }
    return m_fileWait;
}

QString RenderQueue::sizeMissNote(const RenderJob& job, const Project& project, qint64 bytes)
{
    if (!job.settings.hasMaxMb() || job.review) return {};
    const TargetSize::Plan plan = sizePlan(job, project);
    const qint64 limit = plan.limitBytes > 0 ? plan.limitBytes : qint64(std::floor(job.settings.maxMb * TargetSize::kBytesPerMb));
    if (bytes <= limit) return {};
    return T("Größer als %1 MB: die Datei hat %2 MB, auch nach einem zweiten Versuch mit weniger Bitrate.")
        .arg(QLocale().toString(job.settings.maxMb, 'g', 4), QLocale().toString(bytes / TargetSize::kBytesPerMb, 'f', 2));
}

bool RenderQueue::retryForSize(int id)
{
    const auto& q = m_project->renderQueue();
    const auto it = std::find_if(q.cbegin(), q.cend(), [id](const RenderJob& j) { return j.id == id; });
    if (it == q.cend() || !it->settings.hasMaxMb() || it->review) return false;
    const qint64 bytes = QFileInfo(it->path).size();
    const TargetSize::Plan plan = sizePlan(*it, *m_project);
    if (!plan.ok || bytes <= plan.limitBytes) return false;
    m_retryVideoK = TargetSize::retryVideoK(plan, bytes);
    qInfo("Render queue: job %d came out at %lld bytes, over its limit of %lld: once more at %d kbit/s", id,
          static_cast<long long>(bytes), static_cast<long long>(plan.limitBytes), m_retryVideoK);
    m_percent = 0;
    m_preparing = true;
    emit preparing(id);
    // After the exporter has been cleaned up (as for the next job); a cancel meanwhile ends the job here
    QTimer::singleShot(0, this, [this, id, run = m_run] {
        if (run != m_run || m_current != id) return;
        if (m_canceling) {
            onExportFinished(false, {});
            return;
        }
        if (!launch()) next();
    });
    return true;
}

void RenderQueue::onExportFinished(bool ok, const QString& message)
{
    const int id = m_current;
    if (!id) return;
    // A size limit missed: one more try (the first file is replaced)
    if (ok && !m_canceling && m_retryVideoK == 0 && retryForSize(id)) return;
    m_retryVideoK = 0;
    const int run = m_run; // cancel() from within jobFinished already ends the run itself
    m_current = 0;
    m_preparing = false;
    RenderStatus status = RenderStatus::Done;
    if (m_canceling) {
        status = RenderStatus::Canceled;
    } else if (!ok) {
        status = RenderStatus::Failed;
        ++m_failed;
    } else {
        ++m_done;
    }
    // Done: the encoder note (e.g. hardware encoder fell back to software) stays with the job, and a size limit still
    // missed after the retry
    QString note = m_canceling ? QString() : ok ? m_exporter->note() : message;
    if (ok && !m_canceling && !m_exporter->codeNote().isEmpty()) // the file shows an error's panel: first of all
        note = note.isEmpty() ? m_exporter->codeNote() : m_exporter->codeNote() + "\n" + note;
    if (ok && !m_canceling)
        if (const auto it = std::find_if(m_project->renderQueue().cbegin(), m_project->renderQueue().cend(),
                                         [id](const RenderJob& j) { return j.id == id; });
            it != m_project->renderQueue().cend())
            if (const QString miss = sizeMissNote(*it, *m_project, QFileInfo(it->path).size()); !miss.isEmpty())
                note = note.isEmpty() ? miss : miss + "\n" + note;
    if (ok && !m_canceling)
        if (const auto it = std::find_if(m_project->renderQueue().cbegin(), m_project->renderQueue().cend(),
                                         [id](const RenderJob& j) { return j.id == id; });
            it != m_project->renderQueue().cend())
            DeviceMedia::announce(outputFiles(*it)); // Android: the gallery and music apps list it (elsewhere nothing)
    setStatus(id, status, note, m_clock.elapsed(),
              ok ? m_exporter->usedCodec() : QString(), ok ? m_exporter->targetBitrateK() : -1);
    // The sound of the file as written, in the background: the job is done and the next one starts meanwhile
    if (std::optional<RenderedMix> mix = std::exchange(m_mix, std::nullopt); mix && status == RenderStatus::Done)
        if (const RenderJob* j = findJob(*m_project, id)) measureSound(*j, *mix);
    emit jobFinished(id, status);
    if (m_canceling) {
        m_canceling = false;
        for (int rest : std::as_const(m_pending)) setStatus(rest, RenderStatus::Queued);
        m_pending.clear();
        emit runningChanged(false);
        emit finished(m_done, m_failed);
        return;
    }
    // Only start the next job after the exporter has been cleaned up
    QTimer::singleShot(0, this, [this, run] {
        if (run == m_run) next();
    });
}

void RenderQueue::cancel()
{
    if (!isRunning()) return;
    if (!m_current) { // between two jobs: do not start the rest anymore
        ++m_run;
        for (int rest : std::as_const(m_pending)) setStatus(rest, RenderStatus::Queued);
        m_pending.clear();
        emit runningChanged(false);
        emit finished(m_done, m_failed);
        return;
    }
    m_canceling = true;
    if (m_marksJob) { // still making a review job's marks: the exporter has not started; stop the thread
        m_marksJob = 0;
        m_marksTimeline.reset();
        for (const MarksThread& m : std::as_const(m_threads)) m.cancel->store(true);
        onExportFinished(false, {});
        return;
    }
    if (m_fileWait) { // still waiting for a measurement to let go of the file: the exporter has not started
        m_fileWait = false;
        onExportFinished(false, {});
        return;
    }
    if (m_probeWait) { // still waiting for the graphics card probe: the exporter has not started
        disconnect(m_probeWait);
        onExportFinished(false, {});
        return;
    }
    m_exporter->cancel(); // reports finished() immediately
}

void RenderQueue::setStatus(int id, RenderStatus status, const QString& message, qint64 ms, const QString& encoder,
                            int sourceBitrateK)
{
    QVector<RenderJob> q = m_project->renderQueue();
    // A render starts: what was measured on its file (by another job, too) does not count anymore
    if (status == RenderStatus::Rendering)
        if (const RenderJob* job = findJob(*m_project, id))
            for (RenderJob& j : q)
                if (j.id == id || ((j.sound || j.soundCheck) && samePath(j.path, job->path))) {
                    j.sound.reset();
                    j.soundMix.reset();
                    j.soundCheck = 0;
                }
    for (RenderJob& j : q)
        if (j.id == id) {
            j.status = status;
            j.message = message;
            if (ms >= 0) j.renderMs = ms;
            if (!encoder.isEmpty()) j.encoderUsed = encoder;
            if (sourceBitrateK >= 0 && j.settings.sourceQuality()) j.sourceBitrateK = sourceBitrateK;
        }
    m_project->setRenderQueue(q);
}
