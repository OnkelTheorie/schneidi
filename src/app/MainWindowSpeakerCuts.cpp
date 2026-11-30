// SPDX-License-Identifier: AGPL-3.0-only
// "Nach Sprecher schneiden…" (Timeline › Multicam and multicam clip right-click menu): asks for the options
// (SpeakerCutsDialog), runs edit op `speaker_cuts` with `_prepare: true` as a background job through
// MainWindow::m_backgroundRunner (progress and ✕ in BackgroundJobs, GUI thread never waits), then applies the
// precomputed `_decided` cuts through MainWindow::m_userRunner as ONE undo step.
#include "app/MainWindow.h"

#include "app/SpeakerCutsDialog.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Multicam.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "ui/BackgroundJobs.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"

#include <QApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QStatusBar>

#include <memory>

namespace {

constexpr const char* kJobId = "speaker_cuts";

// Extracts the precomputed `_decided` array from the dry-run prepare reply's notes.
bool extractDecided(const QJsonObject& reply, QJsonArray* out)
{
    for (const QJsonValue& n : reply.value("result").toObject().value("notes").toArray()) {
        const QJsonObject o = n.toObject();
        if (o.contains("speaker_cuts_decided")) {
            *out = o.value("speaker_cuts_decided").toArray();
            return true;
        }
    }
    return false;
}

// Finds the op's English note string ("speaker_cuts: ...").
QString speakerNoteOf(const QJsonObject& reply)
{
    for (const QJsonValue& n : reply.value("result").toObject().value("notes").toArray()) {
        const QString s = n.toString();
        if (s.startsWith(QLatin1String("speaker_cuts:"))) return s;
    }
    return {};
}

// Parses "speaker_cuts: 12 shots (Anna 6×, Ben 4×, Totale 2×), picture only: ..." -> count and inner breakdown.
bool parseShotsNote(const QString& note, int* count, QString* detail)
{
    QString s = note;
    static const QString prefix = QStringLiteral("speaker_cuts: ");
    if (!s.startsWith(prefix)) return false;
    s = s.mid(prefix.size());
    static const QString suffix = QStringLiteral(", picture only: the sound keeps its angle");
    if (s.endsWith(suffix)) s.chop(suffix.size());
    static const QString marker = QStringLiteral(" shots (");
    const qsizetype pos = s.indexOf(marker);
    if (pos < 0 || !s.endsWith(')')) return false;
    bool ok = false;
    const int n = s.left(pos).toInt(&ok);
    if (!ok) return false;
    *count = n;
    *detail = s.mid(pos + marker.size(), s.size() - pos - marker.size() - 1);
    return true;
}

} // namespace

void MainWindow::cancelSpeakerCuts()
{
    ++m_speakerCutsRun; // a late reply of the running one changes nothing
    if (m_speakerCutsCancel) {
        auto cancel = std::move(m_speakerCutsCancel);
        m_speakerCutsCancel = {};
        cancel();
    }
    if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
}

void MainWindow::speakerCutsDialog(int clipId)
{
    const Timeline& tl = m_project->timeline();
    if (clipId == 0) {
        // Selected multicam clip (prefer video track), else the multicam clip at the playhead
        for (int id : m_editor->clipIdsOf(m_selection->ids())) {
            TrackRef ref;
            const Clip* c = TimelineOps::findClip(tl, id, &ref);
            if (!c || !c->isMulticam()) continue;
            if (clipId == 0 || ref.kind == TrackKind::Video) clipId = id;
            if (ref.kind == TrackKind::Video) break;
        }
        if (clipId == 0)
            if (const Clip* c = Multicam::clipAt(tl, m_timeline->view()->playhead())) clipId = c->id;
    }
    const Clip* clip = clipId ? TimelineOps::findClip(tl, clipId) : nullptr;
    const Sequence* seq = clip && clip->isMulticam() ? m_project->sequence(clip->sequenceId) : nullptr;
    if (!seq) {
        QApplication::beep();
        statusBar()->showMessage(T("Nach Sprecher schneiden: zuerst einen Multicam-Clip auswählen oder am Abspielkopf platzieren"), 5000);
        return;
    }
    if (!m_backgroundRunner || !m_userRunner) {
        statusBar()->showMessage(T("Nach Sprecher schneiden ist hier nicht verfügbar"), 5000);
        return;
    }

    const bool hasInOut = tl.markIn >= 0 && tl.markOut >= tl.markIn;
    SpeakerCutsDialog dlg(*seq, hasInOut, this);
    if (dlg.exec() != QDialog::Accepted) return;

    QJsonObject op{
        {"op", "speaker_cuts"},
        {"clip", clipId},
        {"min_shot", QString::number(dlg.minShotSeconds(), 'f', 1) + "s"},
        {"above_db", dlg.aboveDb()},
    };
    if (dlg.wideAngle() >= 0) op["wide"] = dlg.wideAngle() + 1;
    if (dlg.useInOut() && hasInOut) {
        op["from"] = tl.markIn;
        op["to"] = tl.markOut + 1; // half-open [from, to); markOut is inclusive
    }

    if (m_speakerCutsCancel) { // one at a time: the earlier one goes
        auto cancel = std::move(m_speakerCutsCancel);
        m_speakerCutsCancel = {};
        cancel();
    }
    const int run = ++m_speakerCutsRun;
    const int timelineSeq = m_project->currentSequence();
    const QString clipName = seq->name;

    BackgroundJobs::Job job;
    job.text = T("Nach Sprecher schneiden – %1").arg(clipName);
    job.fraction = 0;
    job.cancel = [this, run] {
        if (run != m_speakerCutsRun || !m_speakerCutsCancel) return;
        auto cancel = std::move(m_speakerCutsCancel);
        m_speakerCutsCancel = {};
        cancel(); // its CANCELED reply ends the run below
    };
    if (m_backgroundJobs) m_backgroundJobs->setJob(kJobId, job);

    const auto progress = [this, run, job](double fraction, const QString&) mutable {
        if (run != m_speakerCutsRun || !m_backgroundJobs) return;
        job.fraction = fraction;
        m_backgroundJobs->setJob(kJobId, job);
    };

    const auto done = [this, run, timelineSeq, op](const QJsonObject& reply) {
        if (run != m_speakerCutsRun) return; // an older run's late reply
        m_speakerCutsCancel = {};
        if (!reply.value("ok").toBool()) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            const QJsonObject error = reply.value("error").toObject();
            const bool canceled = error.value("code").toString() == "CANCELED";
            statusBar()->showMessage(canceled ? T("Nach Sprecher schneiden abgebrochen")
                                              : T("Nach Sprecher schneiden fehlgeschlagen: %1").arg(error.value("message").toString()),
                                     canceled ? 4000 : 8000);
            return;
        }
        QJsonArray decided;
        if (!extractDecided(reply, &decided)) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            statusBar()->showMessage(T("Nach Sprecher schneiden fehlgeschlagen: unerwartete Antwort"), 8000);
            return;
        }
        QJsonObject applyOp = op;
        applyOp["_decided"] = decided;
        const QJsonObject applied = m_userRunner(
            "edit",
            {{"project", "@app"}, {"timeline", QString::number(timelineSeq)}, {"ops", QJsonArray{applyOp}}},
            T("Nach Sprecher schneiden"));
        if (!applied.value("ok").toBool()) {
            if (m_backgroundJobs) m_backgroundJobs->removeJob(kJobId);
            const QJsonObject error = applied.value("error").toObject();
            statusBar()->showMessage(
                T("Nach Sprecher schneiden fehlgeschlagen: %1").arg(error.value("message").toString()), 8000);
            return;
        }
        const QString note = speakerNoteOf(applied);
        if (note.contains(QLatin1String("no voice found"))) {
            if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, T("Nach Sprecher: keine Stimme gefunden"));
            statusBar()->showMessage(T("Keine Stimme gefunden – „Stimme über Rauschen“ ggf. niedriger stellen"), 6000);
            return;
        }
        int made = 0;
        QString detail;
        if (parseShotsNote(note, &made, &detail)) {
            if (made == 0) {
                if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, T("Nach Sprecher: keine Schnitte"));
                statusBar()->showMessage(T("Nach Sprecher schneiden: keine Schnitte im gewählten Bereich"), 6000);
                return;
            }
            if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, T("Nach Sprecher: %1 Einstellungen").arg(made));
            statusBar()->showMessage(made == 1 ? T("1 Einstellung: %1").arg(detail)
                                               : T("%1 Einstellungen: %2").arg(made).arg(detail),
                                     6000);
            return;
        }
        if (m_backgroundJobs) m_backgroundJobs->finishJob(kJobId, T("Nach Sprecher schneiden fertig"));
        if (!note.isEmpty()) statusBar()->showMessage(note, 6000);
    };

    auto finished = std::make_shared<bool>(false);
    const auto finish = [done, finished](const QJsonObject& reply) {
        *finished = true;
        done(reply);
    };
    QJsonObject prepOp = op;
    prepOp["_prepare"] = true;
    std::function<void()> cancel = m_backgroundRunner(
        "edit",
        {{"project", "@app"}, {"timeline", QString::number(timelineSeq)}, {"dry_run", true}, {"ops", QJsonArray{prepOp}}},
        progress, finish, this);
    if (!*finished && run == m_speakerCutsRun) m_speakerCutsCancel = std::move(cancel);
}
