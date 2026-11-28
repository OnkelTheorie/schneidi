// SPDX-License-Identifier: AGPL-3.0-only
// Subtitle track header › "Nachsprechen…" (0.27): speaks every cue of a subtitle track with Piper (engine/Tts),
// speeds up lines that exceed their room up to 1.25x (core/Dub), places all clips on one new audio track
// "Nachsprechen (<track name>)", and optionally ducks the original audio under them — all asynchronously
// (BackgroundJobs, ✕ cancel, GUI never blocks) and in one undo step.
#include "app/MainWindow.h"

#include "app/ExtensionsDialog.h"
#include "core/Dub.h"
#include "core/Ducking.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Speech.h"
#include "engine/AudioAnalysis.h"
#include "engine/Extensions.h"
#include "engine/MediaProbe.h"
#include "engine/Tts.h"
#include "ui/BackgroundJobs.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHash>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QStatusBar>
#include <QThread>
#include <QVBoxLayout>

#include <algorithm>
#include <atomic>
#include <memory>

namespace {

constexpr const char* kJobId = "subtitle_dub";

struct DubCueEntry {
    int cueNumber = 0;
    int start = 0;
    int end = 0;
    QString text;
};

} // namespace

void MainWindow::cancelSubtitleDub(bool wait)
{
    ++m_subtitleDubRun;
    if (m_subtitleDubCancel) {
        auto cancel = std::move(m_subtitleDubCancel);
        m_subtitleDubCancel = {};
        cancel(wait);
    }
    if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
}

void MainWindow::dubSubtitleTrack(int trackIndex)
{
    const QString title = T("Nachsprechen");
    const Timeline& tl = m_project->timeline();
    if (trackIndex < 0 || trackIndex >= tl.subtitles.size()) return;
    const SubtitleTrack source = tl.subtitles[trackIndex];
    QVector<DubCueEntry> cues;
    cues.reserve(source.cues.size());
    for (int i = 0; i < source.cues.size(); ++i) {
        if (Speech::normalizedText(source.cues[i].text).isEmpty()) continue;
        cues << DubCueEntry{i + 1, source.cues[i].start, source.cues[i].end, source.cues[i].text};
    }
    if (cues.isEmpty()) {
        QMessageBox::information(this, title, T("Diese Untertitelspur hat keine Einträge."));
        return;
    }

    const QString oldName = subtitleTrackDisplayName(source, trackIndex);
    QSettings settings;

    QDialog dialog(this);
    dialog.setObjectName("subtitleDubDialog");
    dialog.setWindowTitle(title);
    auto* lay = new QVBoxLayout(&dialog);
    auto* info = new QLabel(T("%1 · %2 Untertitel").arg(oldName).arg(cues.size()));
    info->setObjectName("subtitleDubInfo");
    lay->addWidget(info);

    auto* voiceCombo = new QComboBox;
    voiceCombo->setObjectName("subtitleDubVoice");
    auto* duckCheck = new QCheckBox(T("Originalton leiser"));
    duckCheck->setObjectName("subtitleDubDuck");
    duckCheck->setChecked(settings.value("dub/duck", true).toBool());

    auto* form = new QFormLayout;
    form->addRow(T("Stimme"), voiceCombo);
    form->addRow(QString(), duckCheck);
    lay->addLayout(form);

    auto* missing = new QLabel;
    missing->setObjectName("subtitleDubMissing");
    missing->setWordWrap(true);
    lay->addWidget(missing);
    auto* extensionsBtn = new QPushButton(T("Weitere Stimmen…"));
    lay->addWidget(extensionsBtn, 0, Qt::AlignLeft);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QPushButton* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(T("Nachsprechen"));
    buttons->button(QDialogButtonBox::Cancel)->setText(T("Abbrechen"));
    lay->addWidget(buttons);

    const auto fillVoices = [voiceCombo] {
        const QString current = voiceCombo->currentData().toString();
        QSettings s;
        const QString saved = !current.isEmpty() ? current
                              : !s.value("dub/voice").toString().isEmpty() ? s.value("dub/voice").toString()
                                                                           : s.value("speech/voice").toString();
        voiceCombo->clear();
        for (const QString& id : Extensions::installedVoices()) {
            const Extensions::Item* item = Extensions::find(id);
            voiceCombo->addItem(item ? T(item->name) : Extensions::voiceName(id), id);
        }
        int index = voiceCombo->findData(saved);
        if (index < 0) index = voiceCombo->findData(Tts::defaultVoice());
        voiceCombo->setCurrentIndex(std::max(0, index));
        voiceCombo->setEnabled(voiceCombo->count() > 0); // no voice installed: no empty list to open
    };

    const auto updateState = [voiceCombo, missing, extensionsBtn, ok] {
        const QString why = Tts::notReady(voiceCombo->currentData().toString());
        missing->setText(why);
        missing->setVisible(!why.isEmpty());
        extensionsBtn->setText(why.isEmpty() ? T("Weitere Stimmen…") : T("Erweiterungen öffnen…"));
        ok->setEnabled(why.isEmpty());
    };

    connect(extensionsBtn, &QPushButton::clicked, &dialog, [this, fillVoices, updateState] {
        ExtensionsDialog ext(this);
        ext.exec();
        fillVoices();
        updateState();
    });
    connect(voiceCombo, &QComboBox::currentIndexChanged, &dialog, updateState);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    fillVoices();
    updateState();
    if (dialog.exec() != QDialog::Accepted) return;

    const QString voice = voiceCombo->currentData().toString();
    const bool duck = duckCheck->isChecked();
    settings.setValue("dub/voice", voice);
    settings.setValue("dub/duck", duck);

    // One dubbing job at a time: replace any running one cleanly
    cancelSubtitleDub(false);
    const int run = ++m_subtitleDubRun;

    struct State {
        QVector<DubCueEntry> cues;
        QString oldName;
        QString voice;
        QString folder;
        bool duck = true;
        int sequenceId = 0;
        ProjectFormat format;
        QVector<Tts::Result> results;
        QVector<Dub::LineInput> inputs;
        Dub::Plan plan;
        QVector<int> speedupIndices;
        int phase = 1; // 1 = natural 1.0x pass, 2 = sped-up pass, 3 = probe & ducking analysis
        int index = 0;
        QPointer<Tts::Speaker> speaker;
        QPointer<QThread> worker;
        std::shared_ptr<std::atomic<bool>> workerCancel = std::make_shared<std::atomic<bool>>(false);
    };
    auto state = std::make_shared<State>();
    state->cues = std::move(cues);
    state->oldName = oldName;
    state->voice = voice;
    state->folder = Speech::folder(m_projectPath);
    state->duck = duck;
    state->sequenceId = m_project->currentSequence();
    state->format = m_project->timelineFormat();
    state->results.reserve(state->cues.size());
    state->inputs.reserve(state->cues.size());
    state->speaker = new Tts::Speaker(this);

    const auto cleanup = [this, state](bool wait) {
        state->workerCancel->store(true);
        if (state->speaker) {
            Tts::Speaker* sp = state->speaker;
            state->speaker = nullptr;
            sp->disconnect(this);
            sp->cancel();
            sp->deleteLater();
        }
        if (state->worker) {
            QThread* w = state->worker;
            state->worker = nullptr;
            w->disconnect(this);
            if (wait) {
                w->disconnect();
                w->wait();
                delete w;
            }
        }
    };
    m_subtitleDubCancel = cleanup;

    const auto setProgress = [this, run, cleanup](double fraction, const QString& text) {
        if (run != m_subtitleDubRun || !m_backgroundJobs) return;
        BackgroundJobs::Job job;
        job.text = text;
        job.fraction = fraction;
        job.cancel = [this, run, cleanup] {
            if (run != m_subtitleDubRun) return;
            ++m_subtitleDubRun;
            m_subtitleDubCancel = {};
            cleanup(false);
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Nachsprechen abgebrochen"), 4000);
        };
        m_backgroundJobs->setJob(kJobId, job);
    };

    const auto failJob = [this, run, cleanup](const QString& message) {
        if (run != m_subtitleDubRun) return;
        m_subtitleDubCancel = {};
        cleanup(false);
        if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
        statusBar()->showMessage(T("Nachsprechen fehlgeschlagen: %1").arg(message), 8000);
    };

    const auto startFinalize = [this, run, state, setProgress, failJob] {
        if (run != m_subtitleDubRun) return;
        if (state->speaker) {
            Tts::Speaker* sp = state->speaker;
            state->speaker = nullptr;
            sp->disconnect(this);
            sp->deleteLater();
        }
        if (m_project->currentSequence() != state->sequenceId) {
            m_subtitleDubCancel = {};
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Nachsprechen abgebrochen: andere Timeline geöffnet"), 6000);
            return;
        }
        state->phase = 3;
        setProgress(0.9, T("Nachsprechen (%1) – Ton wird angepasst …").arg(state->oldName));

        const ProjectFormat format = m_project->timelineFormat();
        const Timeline curTl = m_project->timeline();
        bool hasExistingAudio = false;
        for (const Track& t : curTl.audio)
            if (!t.locked && !t.clips.isEmpty()) {
                hasExistingAudio = true;
                break;
            }
        const Timeline renderTl = (state->duck && hasExistingAudio) ? m_project->renderTimeline() : Timeline{};
        const Dub::Plan plan = state->plan;
        QStringList paths;
        paths.reserve(state->results.size());
        for (const Tts::Result& r : state->results) paths << r.path;
        const bool wantDuck = state->duck && hasExistingAudio;
        const auto cancelFlag = state->workerCancel;

        struct WorkerOut {
            QVector<MediaInfo> probed;
            QVector<Clip> clips;
            Ducking::Ranges duckRanges;
            Ducking::Params duckParams;
            QString error;
        };
        auto out = std::make_shared<WorkerOut>();
        out->duckParams = Ducking::defaults(format.rate.fps());

        QThread* thread = QThread::create([format, renderTl, plan, paths, wantDuck, cancelFlag, out] {
            QHash<QString, MediaInfo> byPath;
            for (const QString& p : paths) {
                if (cancelFlag->load()) return;
                if (byPath.contains(p)) continue;
                const auto info = MediaProbe::read(p, format.rate);
                if (!info || info->length <= 0) {
                    out->error = T("Audiodatei konnte nicht gelesen werden: %1").arg(p);
                    return;
                }
                byPath.insert(p, *info);
                out->probed << *info;
            }
            const int n = int(plan.lines.size());
            out->clips.reserve(n);
            for (int i = 0; i < n; ++i) {
                const MediaInfo& m = byPath[paths[i]];
                Clip c;
                c.kind = ClipKind::Media;
                c.mediaPath = m.path;
                c.start = std::max(0, plan.lines[i].start);
                c.in = 0;
                int maxOut = std::max(0, m.length - 1);
                if (i + 1 < n) {
                    const int nextStart = std::max(0, plan.lines[i + 1].start);
                    if (nextStart > c.start) maxOut = std::min(maxOut, nextStart - c.start - 1);
                }
                c.out = maxOut;
                c.audioStream = 0;
                out->clips << c;
            }
            if (wantDuck && !cancelFlag->load()) {
                Timeline probeTl = renderTl;
                Track voiceTrack;
                voiceTrack.clips = out->clips;
                probeTl.audio << voiceTrack;
                const auto ranges = AudioAnalysis::soundRanges(
                    format, probeTl, {int(probeTl.audio.size()) - 1}, out->duckParams,
                    [cancelFlag](double) { return !cancelFlag->load(); });
                if (ranges) out->duckRanges = *ranges;
            }
        });
        state->worker = thread;
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        connect(thread, &QThread::finished, this, [this, run, state, out, failJob] {
            if (run != m_subtitleDubRun || state->workerCancel->load()) return;
            state->worker = nullptr;
            m_subtitleDubCancel = {};
            if (!out->error.isEmpty()) {
                failJob(out->error);
                return;
            }
            if (m_project->currentSequence() != state->sequenceId) {
                if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
                statusBar()->showMessage(T("Nachsprechen abgebrochen: andere Timeline geöffnet"), 6000);
                return;
            }
            for (const MediaInfo& info : out->probed)
                if (!m_project->mediaInfo(info.path)) m_project->addMedia(info);
            const QString trackName = Dub::defaultTrackName(state->oldName);
            int duckedCount = 0;
            const int newTrack =
                m_editor->addDubTrack(trackName, out->clips, out->duckRanges, out->duckParams, trackName, &duckedCount);
            if (newTrack < 0) {
                failJob(T("Audiospur konnte nicht angelegt werden."));
                return;
            }
            const QString doneText = Dub::statusSummary(state->plan);
            if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, doneText);
            statusBar()->showMessage(doneText, 6000);
        });
        thread->start();
    };

    auto startNext = std::make_shared<std::function<void()>>();
    *startNext = [this, run, state, setProgress, failJob, startFinalize] {
        if (run != m_subtitleDubRun || !state->speaker) return;
        if (state->phase == 1) {
            if (state->index >= state->cues.size()) {
                state->plan = Dub::plan(state->inputs, state->format.rate.fps(), Dub::kDefaultMaxSpeed);
                for (int i = 0; i < state->plan.lines.size(); ++i)
                    if (state->plan.lines[i].spedUp) state->speedupIndices << i;
                state->phase = 2;
                state->index = 0;
                if (state->speedupIndices.isEmpty()) {
                    startFinalize();
                    return;
                }
            }
        }
        if (state->phase == 2 && state->index >= state->speedupIndices.size()) {
            startFinalize();
            return;
        }

        Tts::Request req;
        req.options.voice = state->voice;
        req.folder = state->folder;
        req.words = false;
        if (state->phase == 1) {
            const int total = int(state->cues.size());
            setProgress(0.6 * double(state->index) / std::max(1, total),
                        T("Nachsprechen (%1) – %2/%3").arg(state->oldName).arg(state->index + 1).arg(total));
            req.text = state->cues[state->index].text;
            req.options.speed = 1.0;
        } else {
            const int total = int(state->speedupIndices.size());
            const int cueIdx = state->speedupIndices[state->index];
            setProgress(0.6 + 0.3 * double(state->index) / std::max(1, total),
                        T("Nachsprechen (%1) – Tempo %2/%3").arg(state->oldName).arg(state->index + 1).arg(total));
            req.text = state->cues[cueIdx].text;
            req.options.speed = state->plan.lines[cueIdx].speed;
        }
        QString error;
        if (!state->speaker->start(req, &error)) failJob(error);
    };

    connect(state->speaker, &Tts::Speaker::finished, this, [this, run, state, startNext, failJob](bool ok, const QString& err) {
        if (run != m_subtitleDubRun) return;
        if (!ok) {
            failJob(err);
            return;
        }
        if (state->phase == 1) {
            const Tts::Result res = state->speaker->result();
            const DubCueEntry& cue = state->cues[state->index];
            state->results << res;
            state->inputs << Dub::LineInput{cue.cueNumber, cue.start, cue.end,
                                            Dub::msToFrames(res.durationMs, state->format.rate.fps())};
            ++state->index;
        } else {
            const int cueIdx = state->speedupIndices[state->index];
            state->results[cueIdx] = state->speaker->result();
            ++state->index;
        }
        (*startNext)();
    });

    (*startNext)();
}
