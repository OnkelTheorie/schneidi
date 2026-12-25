// SPDX-License-Identifier: AGPL-3.0-only
// Black viewer because the clip under the playhead is switched off (key D): a quiet note over the picture says so
// (TimelineOps::onlyDisabledAt, MainWindow::updateViewerOffNote). Not when another picture shows there, the track is
// hidden, or a source clip is viewed.
// VIEWER_OFF_DUMP=<png>: picture of the window with the note.

#include "check.h"

#include "app/MainWindow.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "ui/Viewer.h"

#include <QApplication>
#include <QTemporaryDir>
#include <clocale>

namespace {

Clip clip(int id, int start, int length, bool enabled)
{
    Clip c;
    c.id = id;
    c.mediaPath = "a.mp4";
    c.start = start;
    c.in = 0;
    c.out = length - 1;
    c.enabled = enabled;
    return c;
}

void testWhere()
{
    Timeline tl;
    tl.video.resize(2);
    tl.video[0].clips = {clip(1, 10, 20, false)};
    CHECK(!TimelineOps::onlyDisabledAt(tl, 9));
    CHECK(TimelineOps::onlyDisabledAt(tl, 10));
    CHECK(TimelineOps::onlyDisabledAt(tl, 29));
    CHECK(!TimelineOps::onlyDisabledAt(tl, 30));
    // Another picture shows there
    tl.video[1].clips = {clip(2, 20, 5, true)};
    CHECK(TimelineOps::onlyDisabledAt(tl, 19));
    CHECK(!TimelineOps::onlyDisabledAt(tl, 20));
    // An adjustment clip has no picture of its own
    tl.video[1].clips[0].kind = ClipKind::Adjustment;
    CHECK(TimelineOps::onlyDisabledAt(tl, 20));
    // Dissolve into an enabled clip: that one shows already before the cut
    Timeline cross;
    cross.video.resize(1);
    cross.video[0].clips = {clip(1, 0, 50, false), clip(2, 50, 50, true)};
    cross.video[0].clips[1].in += 100;
    cross.video[0].clips[1].out += 100;
    CHECK(TimelineOps::onlyDisabledAt(cross, 47));
    cross.video[0].clips[0].transOut = cross.video[0].clips[1].transIn = 24;
    CHECK(!TimelineOps::onlyDisabledAt(cross, 47));
    CHECK(TimelineOps::onlyDisabledAt(cross, 20));
    cross.video[0].clips[1].enabled = false;
    CHECK(TimelineOps::onlyDisabledAt(cross, 47));
    // A hidden track: the eye is why it is black
    tl.video[0].hidden = true;
    CHECK(!TimelineOps::onlyDisabledAt(tl, 10));
}

void testMainWindow(const QString& dir)
{
    if (!Check::haveFfmpeg()) return;
    const QString a = Check::makeMedia(dir + "/a.mp4", {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=4",
                                                        "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!a.isEmpty())) return;
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 950);
    w.show();
    w.importFiles({a}, true);
    QApplication::processEvents();
    auto* viewer = w.findChild<Viewer*>();
    auto* editor = w.findChild<Editor*>();
    if (!CHECK(viewer && editor)) return;
    CHECK(viewer->offNote().isEmpty());

    editor->selectAll();
    editor->toggleSelectionEnabled();
    engine.seek(10);
    QApplication::processEvents();
    CHECK_EQ(viewer->offNote(), T("Der Clip unter dem Abspielkopf ist ausgeschaltet"));
    if (const QString dump = qEnvironmentVariable("VIEWER_OFF_DUMP"); !dump.isEmpty()) w.grab().save(dump);

    // The timeline's picture on a second monitor, the viewer keeps a source frame: the note is not about that one
    engine.showSource(a, 5);
    QApplication::processEvents();
    CHECK(viewer->offNote().isEmpty());
    viewer->setProgramElsewhere(true);
    engine.showTimeline(10);
    QApplication::processEvents();
    CHECK(viewer->programElsewhere() && !viewer->programAwayPageShown());
    CHECK(viewer->offNote().isEmpty());
    viewer->setProgramElsewhere(false); // back home: its own black picture
    CHECK_EQ(viewer->offNote(), T("Der Clip unter dem Abspielkopf ist ausgeschaltet"));

    editor->toggleSelectionEnabled();
    QApplication::processEvents();
    CHECK(viewer->offNote().isEmpty());
}

} // namespace

int main(int argc, char* argv[])
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("viewer-off");
    QTemporaryDir dir;
    testWhere();
    testMainWindow(dir.path());
    return Check::result();
}
