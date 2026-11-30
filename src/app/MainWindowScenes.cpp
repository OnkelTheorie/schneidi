// SPDX-License-Identifier: AGPL-3.0-only
// "Szenen erkennen…" (Media Pool and timeline clip menu): the `scenes` analysis of the CLI runs as a background job
// (MainWindow::setBackgroundRunner = Cli::Live::runInBackground; progress and ✕ in BackgroundJobs, the GUI thread
// never waits), then a small dialog shows how many cuts it found - with the sensitivity (the command's threshold; a
// new value runs again, the picture scores are cached, so that is quick) - and applies them: a timeline clip is cut
// at the scenes (one undo step); a Media Pool file goes onto the end of the timeline as one clip per scene (one undo
// step) or gets source markers.
#include "app/MainWindow.h"

#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/TimelineOps.h"
#include "ui/BackgroundJobs.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QSet>
#include <QSlider>
#include <QStatusBar>
#include <QTimer>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

constexpr const char* kJobId = "scenes";
constexpr double kDefaultThreshold = 0.3; // the command's default
// Slider 1..19 = sensitivity; threshold = 1 - value / 20 (default 0.3 = 14): more sensitive finds more cuts
int sliderOf(double threshold) { return std::clamp(int(std::lround((1 - threshold) * 20)), 1, 19); }
double thresholdOf(int slider) { return 1 - slider / 20.0; }

// The cut times (seconds from the file start) of a `scenes` reply
QVector<double> cutsOf(const QJsonObject& reply)
{
    QVector<double> out;
    for (const QJsonValue& v : reply.value("result").toObject().value("cuts").toArray()) out << v.toObject().value("s").toDouble();
    return out;
}

} // namespace

void MainWindow::cancelScenes()
{
    ++m_scenesRun; // a late reply of the running one changes nothing
    if (m_scenesCancel) {
        auto cancel = std::move(m_scenesCancel);
        m_scenesCancel = {};
        cancel();
    }
    if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
}

void MainWindow::detectScenesOfSelection()
{
    const int id = selectedVideoClip();
    const Clip* c = id ? TimelineOps::findClip(m_project->timeline(), id) : nullptr;
    if (!c || c->kind != ClipKind::Media || c->mediaPath.isEmpty()) {
        statusBar()->showMessage(T("Szenen erkennen: zuerst einen Video-Clip auswählen"), 5000);
        return;
    }
    detectScenes(c->mediaPath, id);
}

void MainWindow::detectScenes(const QString& path, int clipId)
{
    const MediaInfo* m = m_project->mediaInfo(path);
    if (clipId == 0 && (!m || !m->hasVideo || m->isImage)) {
        statusBar()->showMessage(T("Szenen erkennen: nur bei Videodateien"), 5000);
        return;
    }
    if (clipId != 0) { // what the clip cannot take is said before anything runs
        QString why;
        if (m_editor->fileTimesInClip(clipId, {}, &why).isEmpty() && !why.isEmpty()) {
            statusBar()->showMessage(T("Szenen erkennen: %1").arg(why), 6000);
            return;
        }
    }
    if (!m_backgroundRunner) {
        statusBar()->showMessage(T("Szenen erkennen ist hier nicht verfügbar"), 5000);
        return;
    }
    if (!QFileInfo::exists(path)) {
        statusBar()->showMessage(T("Szenen erkennen: die Datei fehlt (%1)").arg(QFileInfo(path).fileName()), 6000);
        return;
    }
    if (m_scenesCancel) { // one at a time: the earlier one goes
        auto cancel = std::move(m_scenesCancel);
        m_scenesCancel = {};
        cancel();
    }
    const int run = ++m_scenesRun;
    const QString name = QFileInfo(path).fileName();
    BackgroundJobs::Job job;
    job.text = T("Szenen erkennen – %1").arg(name);
    job.fraction = 0;
    job.cancel = [this, run] {
        if (run != m_scenesRun || !m_scenesCancel) return;
        auto cancel = std::move(m_scenesCancel);
        m_scenesCancel = {};
        cancel(); // its CANCELED reply ends the run below
    };
    if (m_backgroundJobs) m_backgroundJobs->setJob(kJobId, job);
    const auto progress = [this, run, job](double fraction, const QString&) mutable {
        if (run != m_scenesRun || !m_backgroundJobs) return;
        job.fraction = fraction;
        m_backgroundJobs->setJob(kJobId, job);
    };
    const auto done = [this, run, path, clipId, name](const QJsonObject& reply) {
        if (run != m_scenesRun) return; // an older run's late reply
        m_scenesCancel = {};
        if (!reply.value("ok").toBool()) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            const QJsonObject error = reply.value("error").toObject();
            // Canceled by its ✕: said (a run that a newer one replaced returned above, silently)
            statusBar()->showMessage(error.value("code").toString() == "CANCELED"
                                         ? T("Szenen erkennen abgebrochen")
                                         : T("Szenen erkennen fehlgeschlagen: %1").arg(error.value("message").toString()),
                                     error.value("code").toString() == "CANCELED" ? 4000 : 8000);
            return;
        }
        const QVector<double> cuts = cutsOf(reply);
        if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, T("Szenen: %1 Schnitte in %2").arg(cuts.size()).arg(name));
        // Out of the job's callback first: the dialog has its own event loop, the queue goes on meanwhile
        QTimer::singleShot(0, this, [this, run, path, clipId, cuts] {
            if (run == m_scenesRun) showScenesDialog(path, clipId, cuts); // (another project opened meanwhile: none)
        });
    };
    auto finished = std::make_shared<bool>(false);
    const auto finish = [done, finished](const QJsonObject& reply) {
        *finished = true;
        done(reply);
    };
    std::function<void()> cancel = m_backgroundRunner(
        "scenes", QJsonObject{{"file", path}, {"threshold", kDefaultThreshold}}, progress, finish, this);
    if (!*finished && run == m_scenesRun) m_scenesCancel = std::move(cancel);
}

void MainWindow::showScenesDialog(const QString& path, int clipId, const QVector<double>& firstCuts)
{
    QDialog dialog(this);
    dialog.setWindowTitle(T("Szenen erkennen"));
    auto* lay = new QVBoxLayout(&dialog);
    auto* count = new QLabel;
    count->setObjectName("scenesCount");
    lay->addWidget(count);
    lay->addWidget(new QLabel(T("Empfindlichkeit:")));
    auto* slider = new QSlider(Qt::Horizontal);
    slider->setObjectName("scenesSensitivity");
    slider->setRange(1, 19);
    slider->setValue(sliderOf(kDefaultThreshold));
    lay->addWidget(slider);
    // What each end means, under its end of the slider
    auto* ends = new QHBoxLayout;
    auto* low = new QLabel(T("Nur harte Schnitte"));
    auto* high = new QLabel(T("Auch weiche Wechsel"));
    low->setObjectName("hint");
    high->setObjectName("hint");
    ends->addWidget(low);
    ends->addStretch(1);
    ends->addWidget(high);
    lay->addLayout(ends);
    QRadioButton* asClips = nullptr;
    QRadioButton* asMarkers = nullptr;
    if (clipId == 0) { // a Media Pool file: one clip per scene at the end of the timeline, or markers in the source
        asClips = new QRadioButton(T("Als einzelne Clips ans Ende der Timeline"));
        asClips->setObjectName("scenesAsClips");
        asClips->setChecked(true);
        asMarkers = new QRadioButton(T("Als Marker in der Quelle"));
        asMarkers->setObjectName("scenesAsMarkers");
        lay->addWidget(asClips);
        lay->addWidget(asMarkers);
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QPushButton* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(T("Übernehmen"));
    buttons->button(QDialogButtonBox::Cancel)->setText(T("Abbrechen"));
    lay->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    // What the cuts make here: for a clip only those inside it
    auto cuts = std::make_shared<QVector<double>>(firstCuts);
    const auto show = [this, count, ok, cuts, clipId] {
        const int n = clipId != 0 ? int(m_editor->fileTimesInClip(clipId, *cuts).size()) : int(cuts->size());
        count->setText(n == 0             ? T("Keine Szenenwechsel gefunden.")
                       : clipId != 0      ? T("%1 Szenenwechsel im Clip: er wird in %2 Clips geschnitten.").arg(n).arg(n + 1)
                                          : T("%1 Szenen gefunden (%2 Schnitte).").arg(n + 1).arg(n));
        ok->setEnabled(n > 0);
    };
    show();
    // Another sensitivity: the analysis again (cached scores), after the slider rests a moment
    auto again = std::make_shared<std::function<void()>>();
    auto rerun = std::make_shared<int>(0);
    auto* rest = new QTimer(&dialog);
    rest->setSingleShot(true);
    rest->setInterval(250);
    QPointer<QDialog> alive(&dialog);
    connect(rest, &QTimer::timeout, &dialog, [this, path, slider, count, ok, cuts, again, rerun, alive, show] {
        if (*again) (*again)();
        const int mine = ++*rerun;
        count->setText(T("Sucht …"));
        ok->setEnabled(false);
        *again = m_backgroundRunner(
            "scenes", QJsonObject{{"file", path}, {"threshold", thresholdOf(slider->value())}}, {},
            [cuts, rerun, mine, alive, show, count](const QJsonObject& reply) {
                if (!alive || mine != *rerun) return;
                if (!reply.value("ok").toBool()) {
                    if (reply.value("error").toObject().value("code").toString() != "CANCELED")
                        count->setText(reply.value("error").toObject().value("message").toString());
                    return;
                }
                *cuts = cutsOf(reply);
                show();
            },
            alive.data());
    });
    connect(slider, &QSlider::valueChanged, rest, qOverload<>(&QTimer::start));
    const bool accepted = dialog.exec() == QDialog::Accepted;
    if (*again) (*again)();
    if (!accepted || cuts->isEmpty()) return;

    if (clipId != 0) {
        QString why;
        const QVector<int> frames = m_editor->fileTimesInClip(clipId, *cuts, &why);
        if (frames.isEmpty()) { // the clip went or changed meanwhile
            statusBar()->showMessage(why.isEmpty() ? T("Szenen erkennen: keine Schnitte im Clip") : why, 6000);
            return;
        }
        const int n = m_editor->splitClipAt(clipId, frames, T("An Szenen schneiden"));
        statusBar()->showMessage(T("Clip in %1 Szenen geschnitten").arg(n + 1), 5000); // short: the status bar cuts
        return;
    }
    const double fps = m_project->frameRate();
    if (asMarkers && asMarkers->isChecked()) {
        const MediaInfo* m = m_project->mediaInfo(path);
        if (!m) return;
        QVector<int> markers = m->markers;
        for (double s : std::as_const(*cuts))
            if (const int f = int(std::lround(s * fps)); f > 0 && f < m->length && !markers.contains(f)) markers << f;
        std::sort(markers.begin(), markers.end());
        const int added = int(markers.size() - m->markers.size()); // (cuts already marked are not counted again)
        if (added == 0) { // a second run: nothing new, and not "0 set"
            statusBar()->showMessage(T("Die Szenen-Marker gab es schon"), 5000);
            return;
        }
        m_project->setMediaMarkers(path, markers);
        statusBar()->showMessage(T("%1 Szenen-Marker in der Quelle").arg(added), 6000);
        return;
    }
    // One clip per scene at the end of the timeline: placed as Shift+F12 does, then cut - one undo step
    QSet<int> before;
    for (const auto* tracks : {&m_project->timeline().video, &m_project->timeline().audio})
        for (const Track& t : *tracks)
            for (const Clip& c : t.clips) before.insert(c.id);
    QUndoStack* undo = m_project->undoStack();
    undo->beginMacro(T("Szenen als Clips anhängen"));
    sourceEditPath(Editor::SourceEditMode::AppendAtEnd, path);
    int placed = 0;
    for (const Track& t : m_project->timeline().video)
        for (const Clip& c : t.clips)
            if (!before.contains(c.id) && c.mediaPath == path) placed = c.id;
    int n = 0;
    if (placed) n = m_editor->splitClipAt(placed, m_editor->fileTimesInClip(placed, *cuts), T("An Szenen schneiden"));
    undo->endMacro();
    statusBar()->showMessage(placed ? T("%1 Szenen-Clips angehängt").arg(n + 1)
                                    : T("Szenen erkennen: die Datei ließ sich nicht anhängen"),
                             5000);
}
