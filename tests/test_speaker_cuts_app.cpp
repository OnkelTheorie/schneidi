// SPDX-License-Identifier: AGPL-3.0-only
// Timeline › Multicam › "Nach Sprecher schneiden…" (app/SpeakerCutsDialog, app/MainWindowSpeakerCuts.cpp):
// synthetic multicam clip with two voiced angles (alternating tone bursts) and one silent wide angle; runs the
// action headless (QT_QPA_PLATFORM=offscreen), verifies dialog notes (silent angle, <2 angles with sound), In/Out
// enablement, background job, cuts made with picture-only audio kept on one angle, one undo step (undo restores
// original), status bar summary, and cancel (✕) leaving the timeline unchanged.

#include "check.h"

#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "app/SpeakerCutsDialog.h"
#include "cli/Live.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "ui/BackgroundJobs.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/TimelineView.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QRadioButton>
#include <QSet>
#include <QSpinBox>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>

#include <clocale>
#include <cmath>
#include <functional>

namespace {

template <class F> bool waitFor(F f, int ms = 30000)
{
    for (int t = 0; t < ms && !f(); t += 50) QTest::qWait(50);
    return f();
}

int clipsOnV1(Project* p) { return p->timeline().video.isEmpty() ? 0 : int(p->timeline().video[0].clips.size()); }

void answerDialog(const std::function<void(QDialog*)>& fill)
{
    auto* timer = new QTimer;
    timer->setInterval(50);
    QObject::connect(timer, &QTimer::timeout, [timer, fill] {
        auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dlg || dlg->objectName() != "speaker_cuts_dialog") return;
        timer->stop();
        timer->deleteLater();
        if (fill) fill(dlg);
        if (auto* ok = dlg->findChild<QPushButton*>("speaker_cuts_ok")) ok->click();
    });
    timer->start();
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("speaker-cuts-app");
    I18n::install("de");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");

    QTemporaryDir dir;
    const auto voice = [](double hz, const QString& when) {
        return QString("0.4*sin(2*PI*%1*t)*(%2)+0.003*(random(0)-0.5)").arg(hz).arg(when);
    };
    const QString onA = "between(t,0.5,5)+between(t,10,14)", onB = "between(t,5,10)";
    const auto makeVoiced = [&](const QString& path, const QString& color, const QString& expr) {
        return Check::makeMedia(path, {"-f", "lavfi", "-i", QString("color=%1:size=160x90:rate=25:duration=15").arg(color),
                                       "-f", "lavfi", "-i", QString("aevalsrc='%1':s=48000:d=15").arg(expr), "-c:v",
                                       "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "pcm_s16le",
                                       "-shortest"});
    };
    const QString va =
        makeVoiced(dir.filePath("anna.mkv"), "red", voice(300, onA) + "+" + voice(450, onB).replace("0.4*", "0.04*"));
    const QString vb =
        makeVoiced(dir.filePath("ben.mkv"), "blue", voice(450, onB) + "+" + voice(300, onA).replace("0.4*", "0.04*"));
    const QString vw = Check::makeMedia(dir.filePath("wide.mkv"),
                                        {"-f", "lavfi", "-i", "color=green:size=160x90:rate=25:duration=15", "-an", "-c:v",
                                         "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!va.isEmpty() && !vb.isEmpty() && !vw.isEmpty())) return Check::result();

    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");

    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1400, 900);
    w.show();
    w.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&w));
    w.setUserRunner([&w](const QString& command, const QJsonObject& args, const QString& undoText) {
        return Cli::Live::runForUser(&w, command, args, undoText);
    });
    w.setBackgroundRunner([&w](const QString& command, const QJsonObject& args,
                               const std::function<void(double, const QString&)>& onProgress,
                               const std::function<void(const QJsonObject&)>& onDone, QObject* receiver) {
        const Cli::Live::JobHandle h = Cli::Live::runInBackground(command, args, onProgress, onDone, &w, receiver);
        return std::function<void()>([h] { h.cancel(); });
    });

    Project* project = w.liveProject();
    Editor* editor = w.editor();
    if (!CHECK(project && editor)) return Check::result();
    {
        ProjectFormat f = project->format();
        f.width = 160;
        f.height = 90;
        f.rate = {25, 1};
        w.setProjectFormat(f);
    }

    // Build a multicam clip with 2 voiced angles ("Anna", "Ben") and 1 silent wide angle ("Totale")
    const QJsonObject mcOp{
        {"op", "multicam"},
        {"name", "Talk"},
        {"sync", "start"},
        {"angles", QJsonArray{QJsonObject{{"name", "Anna"}, {"files", QJsonArray{va}}},
                              QJsonObject{{"name", "Ben"}, {"files", QJsonArray{vb}}},
                              QJsonObject{{"name", "Totale"}, {"files", QJsonArray{vw}}}}},
        {"at", 0},
    };
    const QJsonObject created =
        Cli::Live::runForUser(&w, "edit", {{"project", "@app"}, {"ops", QJsonArray{mcOp}}}, "setup");
    if (!CHECK(created["ok"].toBool()) || !CHECK_EQ(clipsOnV1(project), 1)) return Check::result();

    // Action exists without default shortcut and appears in the multicam clip context menu
    QAction* action = InputBindings::instance().action("multicam_speaker_cuts");
    if (!CHECK(action)) return Check::result();
    CHECK_EQ(action->text(), T("Nach Sprecher schneiden…"));
    CHECK(action->shortcut().isEmpty());

    const Clip mc = project->timeline().video[0].clips[0];
    editor->selection()->set({mc.id});
    QStringList menuTexts;
    QTimer::singleShot(300, [&] {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            for (QAction* a : menu->actions()) menuTexts << a->text();
            menu->close();
        }
    });
    emit w.findChild<TimelinePanel*>()->view()->clipMenuRequested(w.mapToGlobal(QPoint(400, 500)));
    QTest::qWait(50);
    CHECK(menuTexts.contains(T("Nach Sprecher schneiden…")));

    // Run "Nach Sprecher schneiden…" with fixed dialog values: checks silent-angle note, background job, cuts, undo
    auto* jobs = w.findChild<BackgroundJobs*>();
    QUndoStack* undo = project->undoStack();
    {
        bool dialogSeen = false;
        QString noteText;
        bool inOutEnabled = true;
        answerDialog([&](QDialog* dlg) {
            dialogSeen = true;
            if (auto* note = dlg->findChild<QLabel*>("speaker_cuts_note")) noteText = note->text();
            if (auto* inout = dlg->findChild<QRadioButton*>("speaker_cuts_inout")) inOutEnabled = inout->isEnabled();
            if (auto* wide = dlg->findChild<QComboBox*>("speaker_cuts_wide")) wide->setCurrentIndex(0);
            if (auto* minShot = dlg->findChild<QDoubleSpinBox*>("speaker_cuts_min_shot")) minShot->setValue(2.0);
            if (auto* above = dlg->findChild<QSpinBox*>("speaker_cuts_above_db")) above->setValue(10);
        });
        const int steps = undo->index();
        w.statusBar()->clearMessage();
        action->trigger();
        CHECK(dialogSeen);
        CHECK_EQ(noteText, T("Winkel %1 hat keinen eigenen Ton und wird nur als Totale gezeigt.").arg("Totale"));
        CHECK(!inOutEnabled);
        CHECK(jobs && jobs->hasJob("speaker_cuts"));
        CHECK(waitFor([&] { return clipsOnV1(project) == 3; }));

        QVector<QPair<int, int>> got;
        for (const Clip& c : project->timeline().video[0].clips)
            if (c.isMulticam()) got << QPair<int, int>{c.start, c.angle};
        if (CHECK_EQ(got.size(), 3)) {
            CHECK(got[0] == (QPair<int, int>{0, 0}));
            CHECK(got[1].second == 1 && std::abs(got[1].first - 120) <= 4);
            CHECK(got[2].second == 0 && std::abs(got[2].first - 245) <= 4);
        }
        // Picture only: sound stays on one angle
        QSet<int> audioAngles;
        for (const Clip& c : project->timeline().audio[0].clips)
            if (c.isMulticam()) audioAngles.insert(c.angle);
        CHECK_EQ(audioAngles.size(), 1);
        // Status bar summary from the op's note
        const QString msg = w.statusBar()->currentMessage();
        CHECK(msg.contains("3 Einstellungen:") && msg.contains("Anna 2×") && msg.contains("Ben 1×"));
        // Exactly one undo step; undo restores the original single multicam clip
        CHECK_EQ(undo->index(), steps + 1);
        CHECK_EQ(undo->undoText(), T("Nach Sprecher schneiden"));
        undo->undo();
        CHECK_EQ(clipsOnV1(project), 1);
    }

    // Cancel (✕) leaves the timeline unchanged
    {
        editor->selection()->set({project->timeline().video[0].clips[0].id});
        answerDialog([](QDialog*) {});
        w.statusBar()->clearMessage();
        action->trigger();
        auto* cancel = jobs ? jobs->findChild<QToolButton*>("background_jobs_cancel") : nullptr;
        if (CHECK(cancel)) cancel->click();
        CHECK(waitFor([&] { return !w.statusBar()->currentMessage().isEmpty(); }));
        CHECK_EQ(w.statusBar()->currentMessage(), T("Nach Sprecher schneiden abgebrochen"));
        CHECK_EQ(clipsOnV1(project), 1);
    }

    // Fewer than two angles with sound: note shown and OK disabled; In/Out enabled when marks exist
    {
        Sequence oneMic;
        oneMic.multicam = true;
        oneMic.name = "OneMic";
        TimelineOps::ensureTracks(oneMic.timeline, TrackKind::Audio, 1);
        Clip a;
        a.id = 1;
        a.mediaPath = va;
        a.in = 0;
        a.out = 24;
        oneMic.timeline.audio[0].clips << a;
        MulticamAngle a1;
        a1.name = "Anna";
        a1.audioTracks = {0};
        MulticamAngle a2;
        a2.name = "Totale";
        oneMic.angles = {a1, a2};
        SpeakerCutsDialog dlg(oneMic, true);
        auto* note = dlg.findChild<QLabel*>("speaker_cuts_note");
        auto* ok = dlg.findChild<QPushButton*>("speaker_cuts_ok");
        auto* inout = dlg.findChild<QRadioButton*>("speaker_cuts_inout");
        if (CHECK(note && ok && inout)) {
            CHECK_EQ(note->text(), T("Nach Sprecher schneiden braucht pro Person ein eigenes Mikro: mindestens zwei Winkel mit Ton."));
            CHECK(!ok->isEnabled());
            CHECK(inout->isEnabled());
        }
    }

    Cli::Live::cancelAllBackground();
    return Check::result();
}
