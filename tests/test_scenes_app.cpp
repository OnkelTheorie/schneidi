// SPDX-License-Identifier: AGPL-3.0-only
// "Szenen erkennen…" (0.27, app/MainWindowScenes.cpp) on synthetic material: two colour bars (red 2 s, blue 2 s)
// joined into one file. Editor::fileTimesInClip/splitClipAt cut the timeline clip at the scene change (one undo
// step, a trimmed clip at its own time); the app flow runs `scenes` as a background job (the indicator shows it),
// the small dialog shows the count and applies: the clip cut, a Media Pool file's scenes as clips at the end of the
// timeline (one undo step) or as source markers. The clip menu has the entry for video clips, without a shortcut.

#include "check.h"

#include "app/InputBindings.h"
#include "app/MainWindow.h"
#include "cli/Commands.h"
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

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QJsonArray>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QRadioButton>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>
#include <clocale>

namespace {

template <class F> bool waitFor(F f, int ms = 20000)
{
    for (int t = 0; t < ms && !f(); t += 50) QTest::qWait(50);
    return f();
}

QVector<double> sceneCuts(const QString& file)
{
    const Cli::Command* cmd = Cli::find("scenes");
    Cli::Context ctx;
    QVector<double> out;
    for (const QJsonValue& v : cmd->run(Cli::normalize(*cmd, {{"file", file}}), ctx)["cuts"].toArray())
        out << v.toObject()["s"].toDouble();
    return out;
}

int clipsOnV1(Project* p) { return p->timeline().video.isEmpty() ? 0 : int(p->timeline().video[0].clips.size()); }

// Answers the scenes dialog when it shows (it runs its own event loop): what its count line said; asMarkers picks
// the second choice of a Media Pool file
struct DialogAnswer {
    QString text;
    QStringList ends; // the hint labels at the slider's ends
    bool seen = false;
};
void answerDialog(DialogAnswer* answer, bool asMarkers = false)
{
    auto* timer = new QTimer;
    timer->setInterval(100);
    QObject::connect(timer, &QTimer::timeout, [timer, answer, asMarkers] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        auto* count = dialog ? dialog->findChild<QLabel*>("scenesCount") : nullptr;
        auto* box = dialog ? dialog->findChild<QDialogButtonBox*>() : nullptr;
        if (!count || !box || !box->button(QDialogButtonBox::Ok)->isEnabled()) return;
        answer->text = count->text();
        answer->seen = true;
        for (QLabel* l : dialog->findChildren<QLabel*>("hint")) answer->ends << l->text();
        if (auto* markers = dialog->findChild<QRadioButton*>("scenesAsMarkers"); markers && asMarkers) markers->setChecked(true);
        box->button(QDialogButtonBox::Ok)->click();
        timer->stop();
        timer->deleteLater();
    });
    timer->start();
}

void testEditor(Project* project, Editor* editor, const QString& file)
{
    const QVector<double> cuts = sceneCuts(file);
    if (!CHECK_EQ(cuts.size(), 1)) return;
    CHECK(std::abs(cuts[0] - 2.0) < 0.05);
    const int fps = project->fps();
    if (!CHECK_EQ(clipsOnV1(project), 1)) return;
    const Clip c = project->timeline().video[0].clips[0];
    QVector<int> frames = editor->fileTimesInClip(c.id, cuts);
    CHECK_EQ(frames, (QVector<int>{c.start + 2 * fps}));
    QUndoStack* undo = project->undoStack();
    const int steps = undo->index();
    CHECK_EQ(editor->splitClipAt(c.id, frames, "An Szenen schneiden"), 1);
    CHECK_EQ(clipsOnV1(project), 2);
    CHECK_EQ(undo->index(), steps + 1); // one step
    CHECK_EQ(project->timeline().video[0].clips[1].start, c.start + 2 * fps);
    undo->undo();
    CHECK_EQ(clipsOnV1(project), 1);
    // Trimmed at the head by 1 s: the cut comes 1 s earlier in the timeline; a cut outside the clip counts not
    editor->modifyClips({c.id}, "trim", [fps](Clip& x) { x.in = fps; });
    frames = editor->fileTimesInClip(c.id, {cuts[0], 3.9 + 10});
    CHECK_EQ(frames, (QVector<int>{c.start + fps}));
    undo->undo();
    // A freeze frame has no scenes (and says so)
    editor->modifyClips({c.id}, "freeze", [](Clip& x) { x.freeze = true; });
    QString why;
    CHECK(editor->fileTimesInClip(c.id, cuts, &why).isEmpty() && !why.isEmpty());
    undo->undo();
}

void testApp(MainWindow& w, Project* project, Editor* editor, const QString& file)
{
    w.setBackgroundRunner([&w](const QString& command, const QJsonObject& args,
                               const std::function<void(double, const QString&)>& onProgress,
                               const std::function<void(const QJsonObject&)>& onDone, QObject* receiver) {
        const Cli::Live::JobHandle h = Cli::Live::runInBackground(command, args, onProgress, onDone, &w, receiver);
        return std::function<void()>([h] { h.cancel(); });
    });
    auto* jobs = w.findChild<BackgroundJobs*>();
    QUndoStack* undo = project->undoStack();
    const Clip c = project->timeline().video[0].clips[0];

    // The clip menu: the entry for a video clip, no shortcut by default
    editor->selection()->set({c.id});
    QAction* action = InputBindings::instance().action("scene_detect");
    if (CHECK(action)) CHECK(action->shortcut().isEmpty());
    QStringList texts;
    QTimer::singleShot(300, [&] {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            for (QAction* a : menu->actions()) texts << a->text();
            menu->close();
        }
    });
    emit w.findChild<TimelinePanel*>()->view()->clipMenuRequested(w.mapToGlobal(QPoint(400, 500)));
    QTest::qWait(50);
    CHECK(texts.contains(T("Szenen erkennen…")));

    // Timeline clip: background job, dialog "1 change", the clip cut in one undo step
    {
        DialogAnswer answer;
        answerDialog(&answer);
        const int steps = undo->index();
        w.detectScenesOfSelection();
        CHECK(jobs && jobs->hasJob("scenes")); // shown at once, the analysis runs on its own thread
        CHECK(waitFor([&] { return clipsOnV1(project) == 2; }));
        CHECK(answer.seen && answer.text.contains("1"));
        CHECK_EQ(w.statusBar()->currentMessage(), T("Clip in %1 Szenen geschnitten").arg(2)); // short, the count first
        CHECK_EQ(undo->index(), steps + 1);
        undo->undo();
        CHECK_EQ(clipsOnV1(project), 1);
    }
    // Media Pool file: one clip per scene at the end of the timeline, one undo step
    {
        DialogAnswer answer;
        answerDialog(&answer);
        const int steps = undo->index();
        w.detectScenes(file, 0);
        CHECK(waitFor([&] { return clipsOnV1(project) == 3; }));
        CHECK(answer.seen && answer.text.contains("2")); // 2 scenes (1 cut)
        CHECK(answer.ends.contains(T("Nur harte Schnitte")) && answer.ends.contains(T("Auch weiche Wechsel")));
        if (clipsOnV1(project) == 3) {
            const QVector<Clip>& clips = project->timeline().video[0].clips;
            CHECK_EQ(clips[2].start - clips[1].start, 2 * project->fps());
            CHECK(clips[1].start >= clips[0].end()); // behind what was there
        }
        CHECK_EQ(undo->index(), steps + 1);
        undo->undo();
        CHECK_EQ(clipsOnV1(project), 1);
    }
    // Or as markers in the source
    {
        DialogAnswer answer;
        answerDialog(&answer, true);
        w.detectScenes(file, 0);
        CHECK(waitFor([&] { const MediaInfo* m = project->mediaInfo(file); return m && !m->markers.isEmpty(); }));
        if (const MediaInfo* m = project->mediaInfo(file)) CHECK_EQ(m->markers, (QVector<int>{2 * project->fps()}));
        CHECK_EQ(clipsOnV1(project), 1);
        CHECK_EQ(w.statusBar()->currentMessage(), T("%1 Szenen-Marker in der Quelle").arg(1));
    }
    // The same again: nothing new, and the message says they were there (not "0 set")
    {
        DialogAnswer answer;
        answerDialog(&answer, true);
        w.statusBar()->clearMessage();
        w.detectScenes(file, 0);
        CHECK(waitFor([&] { return !w.statusBar()->currentMessage().isEmpty(); }));
        CHECK_EQ(w.statusBar()->currentMessage(), T("Die Szenen-Marker gab es schon"));
        if (const MediaInfo* m = project->mediaInfo(file)) CHECK_EQ(m->markers.size(), 1);
    }
    // Canceled by the ✕ of its job: no dialog, a message that says so
    {
        w.statusBar()->clearMessage();
        w.detectScenes(file, 0);
        auto* cancel = jobs ? jobs->findChild<QToolButton*>("background_jobs_cancel") : nullptr;
        if (CHECK(cancel)) cancel->click();
        CHECK(waitFor([&] { return !w.statusBar()->currentMessage().isEmpty(); }));
        CHECK_EQ(w.statusBar()->currentMessage(), T("Szenen erkennen abgebrochen"));
        CHECK(!QApplication::activeModalWidget());
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("scenes-app");
    I18n::install("de");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir dir;
    const QString file = Check::makeMedia(
        dir.filePath("bars.mp4"),
        {"-f", "lavfi", "-i", "color=c=red:size=160x90:rate=25:duration=2", "-f", "lavfi", "-i",
         "color=c=blue:size=160x90:rate=25:duration=2", "-filter_complex", "[0:v][1:v]concat=n=2:v=1[v]", "-map", "[v]",
         "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!file.isEmpty())) return Check::result();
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
    Project* project = w.findChild<Project*>();
    Editor* editor = w.findChild<Editor*>();
    if (!CHECK(project && editor)) return Check::result();
    w.importFiles({file}, true);
    CHECK(waitFor([&] { return clipsOnV1(project) == 1; }));
    if (clipsOnV1(project) != 1) return Check::result();
    testEditor(project, editor, file);
    testApp(w, project, editor, file);
    Cli::Live::cancelAllBackground();
    return Check::result();
}
