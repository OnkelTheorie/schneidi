// SPDX-License-Identifier: AGPL-3.0-only
// Test mouse operation of the timeline (offscreen): selection rectangle, auto-scroll at the edge, reorder tracks;
// plus selection from the playhead (Y / Ctrl+Y / Alt+Y), edit points by keyboard (V, U, , / .) and the Slip/Slide
// tools (drag anywhere on a clip = trim mode's slip/slide, toolbar buttons, , / . with them); where wheel zoom stays
// put (ZoomAnchor: the mouse by default, the visible playhead by choice); a playhead move in the ruler is framed by
// playheadMoveStarted/-Finished (press ... release) for the "after moving the playhead" rule (PlayheadMove), whose
// table is checked here too (with an engine: test_viewer_large); a sideways wheel delta (touchpad) pans sideways;
// the view follows the playing playhead only by choice (page/centre) and stops when the user scrolls or zooms;
// a click into the tracks sets the playhead by choice; snapping remembered, its targets and reach by choice;
// thumbnail tiles for each choice (filmstrip, first, first and last, none); waveform height (dB/linear) and shape;
// the magnetic main track by mouse (shorter: no gap, along V1: reorder, longer: pushes); clip groups (a click selects
// the group, Alt-click one clip, the frame touching one selects all, a drag moves all, an edge trims one).
#include "check.h"
#include "timeline_guard.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "ui/timeline/TimelinePanel.h"
#include "ui/timeline/PlayheadMove.h"
#include "ui/timeline/TimelineOptions.h"
#include "ui/timeline/TimelineView.h"
#include "ui/timeline/ZoomAnchor.h"

#include <QApplication>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QSettings>
#include <QTest>
#include <QToolButton>
#include <QUndoStack>
#include <QWheelEvent>
#include <cmath>

namespace {

Clip clip(int id, int start, int length)
{
    Clip c;
    c.id = id;
    c.mediaPath = "/x/a.mp4";
    c.start = start;
    c.in = 0;
    c.out = length - 1;
    return c;
}

void mouse(QWidget& w, QEvent::Type type, QPoint pt, Qt::MouseButtons buttons, Qt::KeyboardModifiers mods = {})
{
    QMouseEvent e(type, pt, w.mapToGlobal(pt), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, mods);
    QApplication::sendEvent(&w, &e);
}

void drag(QWidget& w, QPoint from, QPoint to, Qt::KeyboardModifiers mods = {})
{
    mouse(w, QEvent::MouseButtonPress, from, Qt::LeftButton, mods);
    mouse(w, QEvent::MouseMove, (from + to) / 2, Qt::LeftButton, mods);
    mouse(w, QEvent::MouseMove, to, Qt::LeftButton, mods);
    mouse(w, QEvent::MouseButtonRelease, to, Qt::NoButton, mods);
}

struct Fixture {
    Project project;
    TimelineGuard guard_project{project};
    Selection sel;
    Editor editor{&project, &sel};
    TimelineView tv{&editor};

    Fixture()
    {
        project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 3000, true, false, false});
        Timeline tl;
        tl.video.resize(2);
        tl.audio.resize(1);
        tl.video[0].clips << clip(1, 0, 100) << clip(2, 150, 100); // V1
        tl.video[1].clips << clip(3, 50, 70);                       // V2
        tl.audio[0].clips << clip(4, 0, 100);                       // A1
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 5, 0});
        tv.resize(1200, 500);
        tv.show();
        QApplication::processEvents();
    }
    // Rows: V2 from y 30, V1 from 94 (64 high each), separator 6, A1 from 164
    int x(double frame) const { return int(std::lround(TimelineView::kHeaderW + (frame - tv.view().leftFrame) * tv.view().pxPerFrame)); }
};

void testRubber()
{
    Fixture f;
    // Rectangle from V2 (frame 130, empty) to V1 (frame 95): touches 3 and 1 - they do not have to be fully inside
    drag(f.tv, {f.x(130), 40}, {f.x(95), 120});
    CHECK(f.sel.ids() == (QSet<int>{1, 3}));
    CHECK(f.project.timeline().video[1].clips[0].start == 50); // nothing moved

    // Click on an empty spot clears the selection
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    CHECK(f.sel.isEmpty());

    // Rectangle without hit -> nothing; dragged up/left works the same
    drag(f.tv, {f.x(140), 120}, {f.x(110), 100});
    CHECK(f.sel.isEmpty());
    drag(f.tv, {f.x(130), 200}, {f.x(90), 170});
    CHECK(f.sel.ids() == QSet<int>{4});

    // Ctrl or Shift: add to the existing selection
    drag(f.tv, {f.x(140), 120}, {f.x(160), 110}, Qt::ControlModifier);
    CHECK(f.sel.ids() == (QSet<int>{2, 4}));
    drag(f.tv, {f.x(125), 40}, {f.x(115), 50}, Qt::ShiftModifier);
    CHECK(f.sel.ids() == (QSet<int>{2, 3, 4}));

    // Locked track: nothing on it is selected
    f.editor.toggleTrackLock({TrackKind::Video, 0});
    drag(f.tv, {f.x(125), 40}, {f.x(95), 120});
    CHECK(f.sel.ids() == QSet<int>{3});
}

// A click into a gap picks it (highlight); Delete closes it on all unlocked tracks - refused while another
// unlocked track has something inside it (lock that track); a clip click drops the gap
void testGap()
{
    Fixture f;
    QString said;
    QObject::connect(&f.tv, &TimelineView::message, [&](const QString& m) { said = m; });
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    CHECK(f.tv.hasGap());
    // V2's clip (50..120) reaches into V1's gap 100..150: not closed, a note why, the gap stays picked
    CHECK(f.tv.closeSelectedGap());
    CHECK(said.contains("V2"));
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 150);
    CHECK(f.tv.hasGap());
    // V2 locked: closed in one undo step, V1's later clip moves up, the locked V2 stays
    f.editor.toggleTrackLock({TrackKind::Video, 1});
    const int steps = f.project.undoStack()->index();
    CHECK(f.tv.closeSelectedGap());
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 100);
    CHECK_EQ(f.project.timeline().video[1].clips[0].start, 50);
    CHECK_EQ(f.project.undoStack()->index(), steps + 1);
    CHECK(!f.tv.hasGap());
    f.project.undoStack()->undo();
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 150);
    // No gap behind the last clip; a clip click drops a picked gap; nothing picked = Delete is not taken
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(400), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(400), 120}, Qt::NoButton);
    CHECK(!f.tv.hasGap());
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    CHECK(f.tv.hasGap());
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(50), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(50), 120}, Qt::NoButton);
    CHECK(!f.tv.hasGap());
    CHECK(!f.tv.closeSelectedGap());
    // Picking a gap drops the clip selection (Delete then means the gap); selecting a clip drops the gap
    f.sel.set({1});
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton, Qt::ControlModifier);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton, Qt::ControlModifier);
    CHECK(f.tv.hasGap() && f.sel.isEmpty());
    f.sel.set({1});
    CHECK(!f.tv.hasGap());
    // The gap filled by an edit (a clip moved into it): no longer picked, Delete is not taken
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    CHECK(f.tv.hasGap());
    f.project.edit("fill", [](Timeline& tl) { tl.video[0].clips[1].start = 100; });
    CHECK(!f.tv.hasGap());
    f.project.undoStack()->undo();
    // The gap's own track locked: refused with a note (the others would move, it not)
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    CHECK(f.tv.hasGap());
    f.editor.toggleTrackLock({TrackKind::Video, 0});
    said.clear();
    CHECK(f.tv.hasGap()); // locking keeps the pick (the gap is still there)
    CHECK(f.tv.closeSelectedGap());
    CHECK(said.contains("V1"));
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 150);
    f.editor.toggleTrackLock({TrackKind::Video, 0});
    // A clip behind the gap whose linked sound lies on a locked track: refused (they would come apart)
    f.project.edit("link", [](Timeline& tl) {
        tl.video[0].clips[1].linkId = 7;
        Clip a = tl.audio[0].clips[0];
        a.id = 20, a.start = 150, a.linkId = 7;
        tl.audio[0].clips << a;
    });
    f.editor.toggleTrackLock({TrackKind::Audio, 0});
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 120}, Qt::NoButton);
    said.clear();
    CHECK(f.tv.closeSelectedGap());
    CHECK(said.contains("gesperrten Spur"));
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 150);
}

// An empty start (nothing at frame 0): the button on it closes it in one step; none while something starts at 0
void testLeadGap()
{
    Fixture f;
    CHECK_EQ(f.tv.leadGap(), 0);
    CHECK(f.tv.leadGapButton()->isHidden());
    f.project.edit("away", [](Timeline& tl) {
        tl.video[0].clips.removeFirst(); // V1 now starts at 150, V2 at 50, A1 at 0
        tl.audio[0].clips.clear();
    });
    QApplication::processEvents();
    CHECK_EQ(f.tv.leadGap(), 50);
    QToolButton* btn = f.tv.leadGapButton();
    CHECK(btn->isVisible());
    CHECK(btn->x() >= TimelineView::kHeaderW && btn->x() < f.x(50));
    const int steps = f.project.undoStack()->index();
    btn->click();
    CHECK_EQ(f.project.timeline().video[1].clips[0].start, 0);
    CHECK_EQ(f.project.timeline().video[0].clips[0].start, 100); // everything moved up together
    CHECK_EQ(f.project.undoStack()->index(), steps + 1);
    QApplication::processEvents();
    CHECK(btn->isHidden());
    f.project.undoStack()->undo();
    QApplication::processEvents();
    CHECK(btn->isVisible());
    // Scrolled past the gap: the button goes; every track locked: refused with a note
    f.tv.setLeftFrame(400);
    QApplication::processEvents();
    CHECK(btn->isHidden());
    f.tv.setLeftFrame(0);
    QApplication::processEvents();
    CHECK(btn->isVisible());
    // Too narrow for the button beside the headers: none (never over the headers)
    f.tv.resize(TimelineView::kHeaderW + 60, 500);
    QApplication::processEvents();
    CHECK(btn->isHidden());
    f.tv.resize(1200, 500);
    QApplication::processEvents();
    CHECK(btn->isVisible());
    // A locked track with clips would stay while the rest moves: refused with a note, nothing moves (also when the
    // locked one holds the first clip and the unlocked ones are empty)
    QString said;
    QObject::connect(&f.tv, &TimelineView::message, [&](const QString& m) { said = m; });
    f.editor.toggleTrackLock({TrackKind::Video, 0});
    CHECK(!f.tv.closeLeadGap());
    CHECK(said.contains("V1"));
    CHECK_EQ(f.project.timeline().video[1].clips[0].start, 50);
    CHECK_EQ(f.project.timeline().video[0].clips[0].start, 150);
    f.editor.toggleTrackLock({TrackKind::Video, 0});
    f.editor.toggleTrackLock({TrackKind::Video, 1});
    said.clear();
    CHECK(!f.tv.closeLeadGap());
    CHECK(said.contains("V2"));
    f.editor.toggleTrackLock({TrackKind::Video, 1});
    // Only subtitles: they move up too
    f.project.edit("subs only", [](Timeline& tl) {
        for (Track& t : tl.video) t.clips.clear();
        SubtitleTrack st;
        SubtitleCue cue;
        cue.id = 91, cue.start = 30, cue.end = 60, cue.text = "Hallo";
        st.cues << cue;
        tl.subtitles << st;
    });
    CHECK_EQ(f.tv.leadGap(), 30);
    CHECK(f.tv.closeLeadGap());
    CHECK_EQ(f.project.timeline().subtitles[0].cues[0].start, 0);
    f.project.undoStack()->undo();
    f.project.undoStack()->undo();
    // A subtitle at 0 counts as a start too
    CHECK_EQ(f.tv.leadGap(), 50);
    f.project.edit("sub", [](Timeline& tl) {
        SubtitleTrack st;
        SubtitleCue cue;
        cue.id = 90, cue.start = 0, cue.end = 20, cue.text = "Hallo";
        st.cues << cue;
        tl.subtitles << st;
    });
    CHECK_EQ(f.tv.leadGap(), 0);
}

void testAutoScroll()
{
    Fixture f;
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    // Rectangle from frame 120 in V1, mouse beyond the right edge: timeline scrolls along, rectangle start stays
    // at frame 120 (clip 1 ends at 100 -> not inside)
    const QPoint from(f.x(120), 120);
    mouse(f.tv, QEvent::MouseButtonPress, from, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, from + QPoint(20, 0), Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.tv.width() + 10, 120}, Qt::LeftButton);
    QTest::qWait(300);
    const double scrolled = f.tv.view().leftFrame;
    CHECK(scrolled > 20);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.tv.width() + 10, 120}, Qt::NoButton);
    CHECK(f.sel.ids() == QSet<int>{2});
    QTest::qWait(100);
    CHECK_EQ(f.tv.view().leftFrame, scrolled); // no further scrolling after release

    // back to the left edge: scrolls to frame 0 and no further
    CHECK(scrolled < 120); // frame 130 (empty in V1) still visible
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(130), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(120), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {TimelineView::kHeaderW - 40, 120}, Qt::LeftButton);
    QTest::qWait(1500);
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    mouse(f.tv, QEvent::MouseButtonRelease, {TimelineView::kHeaderW - 40, 120}, Qt::NoButton);
    CHECK(f.sel.ids() == QSet<int>{1}); // rectangle now spans from frame 0 to 130

    // Move clip beyond the right edge: lands further right by the scrolled amount
    const QPoint grab(f.x(200), 120);
    mouse(f.tv, QEvent::MouseButtonPress, grab, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, grab + QPoint(10, 0), Qt::LeftButton);
    const QPoint edge(f.tv.width() - 5, 120);
    mouse(f.tv, QEvent::MouseMove, edge, Qt::LeftButton);
    QTest::qWait(300);
    mouse(f.tv, QEvent::MouseButtonRelease, edge, Qt::NoButton);
    const double left = f.tv.view().leftFrame;
    CHECK(left > 0);
    const Clip* c = TimelineOps::findClip(f.project.timeline(), 2);
    const int expect = 150 + int(std::lround((edge.x() - grab.x()) / f.tv.view().pxPerFrame + left));
    CHECK(c && std::abs(c->start - expect) <= 1);
}

void testTrackMove()
{
    Fixture f;
    // Drag track header V2 onto V1: V2 becomes V1 (clip 3 on track 0)
    drag(f.tv, {100, 50}, {100, 130});
    const Timeline& tl = f.project.timeline();
    CHECK(tl.video[0].clips.size() == 1 && tl.video[0].clips[0].id == 3);
    CHECK_EQ(tl.video[1].clips.size(), 2);
    // far beyond the audio tracks: next video track (V1) is the target, without change
    drag(f.tv, {100, 120}, {100, 400});
    CHECK(f.project.timeline().video[0].clips[0].id == 3);
}

void testSelectFromPlayhead()
{
    Fixture f;
    // without selection: target tracks V1 + A1; clip under the playhead belongs to it
    f.editor.selectFromPlayhead(60, true, false);
    CHECK(f.sel.ids() == (QSet<int>{1, 2, 4}));
    f.editor.selectFromPlayhead(60, false, false);
    CHECK(f.sel.ids() == (QSet<int>{1, 4}));
    // all tracks
    f.editor.selectFromPlayhead(110, true, true);
    CHECK(f.sel.ids() == (QSet<int>{2, 3}));
    f.editor.selectFromPlayhead(110, false, true);
    CHECK(f.sel.ids() == (QSet<int>{1, 3, 4}));
    // with selection: its tracks (here V2)
    f.sel.set({3});
    f.editor.selectFromPlayhead(0, true, false);
    CHECK(f.sel.ids() == QSet<int>{3});
    // locked track is left out
    f.editor.toggleTrackLock({TrackKind::Audio, 0});
    f.editor.selectFromPlayhead(0, true, true);
    CHECK(f.sel.ids() == (QSet<int>{1, 2, 3}));
}

void testEditPoints()
{
    Project project;
    TimelineGuard guard_project{project};
    Selection sel;
    Editor editor(&project, &sel);
    project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 3000, true, false, false});
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(1);
    Clip b = clip(2, 100, 100);
    b.in = 50;
    b.out = 149;
    tl.video[0].clips << clip(1, 0, 100) << b;
    tl.audio[0].clips << clip(3, 0, 80);
    project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 5, 0});
    auto clipAt = [&](int id) { return *TimelineOps::findClip(project.timeline(), id); };

    CHECK(!editor.nudgeEditPoint(1, false)); // nothing chosen -> normal nudge
    // V: next cut on the target tracks (V1 + A1), at the cut of two clips both sides
    editor.selectNearestEditPoint(90);
    CHECK(sel.editPoint() == (EditPoint{1, 2, 0}));
    CHECK(sel.isEmpty());
    // . = roll by 1 frame, one undo step
    const int undo0 = project.undoStack()->count();
    CHECK(editor.nudgeEditPoint(1, false));
    CHECK_EQ(clipAt(1).end(), 101);
    CHECK(clipAt(2).start == 101 && clipAt(2).in == 51 && clipAt(2).end() == 200);
    CHECK_EQ(project.undoStack()->count(), undo0 + 1);
    CHECK(sel.editPoint() == (EditPoint{1, 2, 0})); // stays selected
    // U: left side only (end of clip 1), without ripple
    editor.cycleEditPointSide();
    CHECK_EQ(sel.editPoint().side, -1);
    editor.nudgeEditPoint(-2, false);
    CHECK(clipAt(1).end() == 99 && clipAt(2).start == 101);
    // U: right side (start of clip 2), then both again
    editor.cycleEditPointSide();
    CHECK_EQ(sel.editPoint().side, 1);
    editor.nudgeEditPoint(-1, false);
    CHECK_EQ(clipAt(2).start, 100);
    editor.cycleEditPointSide();
    CHECK_EQ(sel.editPoint().side, 0);
    // Edge at a gap: one side only, U changes nothing; trim mode = ripple
    editor.selectNearestEditPoint(260);
    CHECK(sel.editPoint() == (EditPoint{2, 0, -1}));
    editor.cycleEditPointSide();
    CHECK_EQ(sel.editPoint().side, -1);
    editor.nudgeEditPoint(5, true);
    CHECK_EQ(clipAt(2).end(), 205);
    // End of A1 is nearer to 85 than the cut at 99/100
    editor.selectNearestEditPoint(85);
    CHECK(sel.editPoint() == (EditPoint{3, 0, -1}));
    // Clip selection clears the edit point
    sel.set({1});
    CHECK(sel.editPoint().isNull());
}

// Slip/Slide tools: V1 a [0,100) in 100 | b [100,200) in 500 | c [200,300) in 1000, A1 a' linked to a
struct ToolFixture {
    Project project;
    TimelineGuard guard_project{project};
    Selection sel;
    Editor editor{&project, &sel};
    TimelineView tv{&editor};
    QVector<TrimFrames::View> views;
    int ended = 0;

    ToolFixture()
    {
        project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 3000, true, true, false});
        Timeline tl;
        tl.video.resize(1);
        tl.audio.resize(1);
        auto at = [](int id, int start, int in, int link = 0) {
            Clip c = clip(id, start, 100);
            c.in = in;
            c.out = in + 99;
            c.linkId = link;
            return c;
        };
        tl.video[0].clips << at(1, 0, 100, 1) << at(2, 100, 500) << at(3, 200, 1000);
        tl.audio[0].clips << at(4, 0, 100, 1);
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 5, 1});
        tv.resize(1400, 400);
        tv.show();
        QApplication::processEvents();
        QObject::connect(&tv, &TimelineView::trimFramesChanged, [this](const TrimFrames::View& v) { views << v; });
        QObject::connect(&tv, &TimelineView::trimFramesEnded, [this] { ++ended; });
    }
    // V1 from y 30 (64 high, title bar = the top 16 px of the clip), A1 from y 100
    int x(double frame) const { return int(std::lround(TimelineView::kHeaderW + (frame - tv.view().leftFrame) * tv.view().pxPerFrame)); }
    int frames(int n) const { return int(std::lround(n * tv.view().pxPerFrame)); }
    QString dump() const { return Check::dump(project.timeline()); }
};

void testSlipSlideTools()
{
    using TimelineOps::TrimKind;
    const QString original = ToolFixture().dump();

    // Slip: what trim mode does on the clip body, the slip tool does anywhere on the clip - here on the title bar at
    // the left edge, where trim mode would slide resp. ripple
    QString slipped;
    {
        ToolFixture f;
        f.tv.setTool(TimelineView::Tool::Trim);
        drag(f.tv, {f.x(50), 75}, {f.x(50) + f.frames(10), 75});
        slipped = f.dump();
        CHECK(slipped != original);
    }
    {
        ToolFixture f;
        QVector<TimelineView::Tool> changed;
        QObject::connect(&f.tv, &TimelineView::toolChanged, [&](TimelineView::Tool t) { changed << t; });
        f.tv.setTool(TimelineView::Tool::Slip);
        CHECK(changed == QVector<TimelineView::Tool>{TimelineView::Tool::Slip});
        CHECK(f.tv.trimTool());
        mouse(f.tv, QEvent::MouseMove, {f.x(1), 33}, Qt::NoButton); // over the clip: the slip cursor
        CHECK(f.tv.cursor().shape() == Qt::BitmapCursor);
        mouse(f.tv, QEvent::MouseMove, {f.x(350), 33}, Qt::NoButton);
        CHECK(f.tv.cursor().shape() == Qt::ArrowCursor);
        const int undo0 = f.project.undoStack()->count();
        const QPoint grab(f.x(1), 33);
        mouse(f.tv, QEvent::MouseButtonPress, grab, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, grab + QPoint(f.frames(5), 0), Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, grab + QPoint(f.frames(10), 0), Qt::LeftButton);
        // four-up trim view like trim mode's slip, ended on release
        if (CHECK(!f.views.isEmpty())) {
            CHECK(f.views.last().kind == TrimKind::Slip);
            CHECK_EQ(f.views.last().small.size(), 2);
            CHECK_EQ(f.views.last().main.size(), 2);
        }
        mouse(f.tv, QEvent::MouseButtonRelease, grab + QPoint(f.frames(10), 0), Qt::NoButton);
        CHECK_EQ(f.ended, 1);
        CHECK_EQ(f.dump(), slipped);
        const Clip* a = TimelineOps::findClip(f.project.timeline(), 1);
        const Clip* partner = TimelineOps::findClip(f.project.timeline(), 4);
        CHECK(a && a->start == 0 && a->length() == 100 && a->in != 100); // content moved, place and length stay
        CHECK(partner && a && partner->in == a->in);                      // linked audio slips along
        CHECK_EQ(f.project.undoStack()->count(), undo0 + 1);
        f.project.undoStack()->undo();
        CHECK_EQ(f.dump(), original);
    }

    // Slide: on b's body next to the cut with c (trim mode: roll there) like trim mode on the title bar, snapping
    // included (the playhead at 112: dragged by 11 frames, b lands on 112)
    QString slid;
    {
        ToolFixture f;
        f.tv.setPlayhead(112);
        f.tv.setTool(TimelineView::Tool::Trim);
        drag(f.tv, {f.x(150), 33}, {f.x(150) + f.frames(11), 33});
        slid = f.dump();
        CHECK_EQ(TimelineOps::findClip(f.project.timeline(), 2)->start, 112);
    }
    {
        ToolFixture f;
        f.tv.setPlayhead(112);
        f.tv.setTool(TimelineView::Tool::Slide);
        const QPoint grab(f.x(200) - 1, 75);
        mouse(f.tv, QEvent::MouseButtonPress, grab, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, grab + QPoint(f.frames(11), 0), Qt::LeftButton);
        if (CHECK(!f.views.isEmpty())) CHECK(f.views.last().kind == TrimKind::Slide);
        mouse(f.tv, QEvent::MouseButtonRelease, grab + QPoint(f.frames(11), 0), Qt::NoButton);
        CHECK_EQ(f.dump(), slid);
        const Timeline& tl = f.project.timeline();
        CHECK(TimelineOps::findClip(tl, 1)->end() == 112 && TimelineOps::findClip(tl, 3)->start == 212);
        CHECK_EQ(TimelineOps::findClip(tl, 2)->in, 500); // slide keeps the content
        CHECK(f.sel.contains(2));
        CHECK_EQ(f.ended, 1);
    }

    // Locked tracks: nothing on V1 is grabbed; a locked partner (A1) stays where it is
    {
        ToolFixture f;
        f.tv.setTool(TimelineView::Tool::Slip);
        f.editor.toggleTrackLock({TrackKind::Video, 0});
        const int undo0 = f.project.undoStack()->count();
        drag(f.tv, {f.x(50), 75}, {f.x(50) + f.frames(10), 75});
        CHECK(f.views.isEmpty());
        CHECK_EQ(f.project.undoStack()->count(), undo0);
        f.editor.toggleTrackLock({TrackKind::Video, 0});
        f.editor.toggleTrackLock({TrackKind::Audio, 0});
        f.guard_project.allowSlip({1}); // its sound is locked: slips alone
        drag(f.tv, {f.x(50), 75}, {f.x(50) + f.frames(10), 75});
        CHECK(TimelineOps::findClip(f.project.timeline(), 1)->in != 100);
        CHECK_EQ(TimelineOps::findClip(f.project.timeline(), 4)->in, 100);
    }

    // Another tool leaves it: the select tool moves the clip again
    {
        ToolFixture f;
        f.tv.setTool(TimelineView::Tool::Slide);
        f.tv.setTool(TimelineView::Tool::Select);
        CHECK(!f.tv.trimTool());
        drag(f.tv, {f.x(350), 75}, {f.x(350), 75}); // click on empty space: deselect
        drag(f.tv, {f.x(250), 75}, {f.x(250) + f.frames(20), 75});
        CHECK_EQ(TimelineOps::findClip(f.project.timeline(), 3)->start, 220);
        CHECK(f.views.isEmpty());
    }

    // Toolbar: a button per tool, it follows the tool
    {
        Project project;
        TimelineGuard guard_project{project};
        Selection sel;
        Editor editor(&project, &sel);
        TimelinePanel panel(&editor);
        auto* slip = panel.findChild<QToolButton*>("tool_slip");
        auto* slide = panel.findChild<QToolButton*>("tool_slide");
        if (CHECK(slip && slide)) {
            slip->click();
            CHECK(panel.view()->tool() == TimelineView::Tool::Slip);
            CHECK(slip->isChecked());
            panel.view()->setTool(TimelineView::Tool::Slide);
            CHECK(slide->isChecked() && !slip->isChecked());
            panel.view()->setTool(TimelineView::Tool::Blade);
            CHECK(!slide->isChecked() && panel.findChild<QToolButton*>("tool_blade")->isChecked());
        }
    }

    // , and . with the slide tool: the selection slides (one undo step); slip tool: slips
    {
        ToolFixture f;
        f.sel.set({2});
        const int undo0 = f.project.undoStack()->count();
        f.editor.slideSelection(5);
        const Timeline& tl = f.project.timeline();
        CHECK(TimelineOps::findClip(tl, 1)->end() == 105 && TimelineOps::findClip(tl, 2)->start == 105);
        CHECK(TimelineOps::findClip(tl, 3)->start == 205 && TimelineOps::findClip(tl, 3)->in == 1005);
        CHECK_EQ(f.project.undoStack()->count(), undo0 + 1);
        f.editor.slipSelection(-3);
        CHECK(TimelineOps::findClip(tl, 2)->start == 105 && TimelineOps::findClip(tl, 2)->in != 500);
    }
}

} // namespace

// Alt-drag at a cut rolls only that track's edge (J/L cut): picture and sound stay linked, the other track keeps its
// cut; with the select tool on the clip edge and with the trim tool on the cut
void testSplitEdit()
{
    struct Split : ToolFixture {
        Split()
        {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            auto at = [](int id, int start, int in, int link) {
                Clip c = clip(id, start, 100);
                c.in = in;
                c.out = in + 99;
                c.linkId = link;
                return c;
            };
            tl.video[0].clips << at(1, 0, 100, 1) << at(2, 100, 500, 2);
            tl.audio[0].clips << at(3, 0, 100, 1) << at(4, 100, 500, 2);
            project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 4, 2});
            project.undoStack()->clear();
            QApplication::processEvents();
        }
        const Clip& c(int id) const { return *TimelineOps::findClip(project.timeline(), id); }
    };
    {
        // Select tool, Alt on the sound edge: J cut (the next sound starts 10 frames early)
        Split f;
        const QString original = f.dump();
        drag(f.tv, {f.x(100) + 2, 125}, {f.x(100) + 2 - f.frames(10), 125}, Qt::AltModifier);
        CHECK_EQ(f.c(3).end(), 90);
        CHECK_EQ(f.c(4).start, 90);
        CHECK_EQ(f.c(4).in, 490);
        CHECK_EQ(f.c(1).end(), 100);
        CHECK_EQ(f.c(2).start, 100);
        CHECK_EQ(f.c(4).linkId, 2);
        CHECK(f.sel.ids() == QSet<int>{4}); // only the sound part is selected
        CHECK_EQ(f.project.undoStack()->count(), 1);
        f.project.undoStack()->undo();
        CHECK_EQ(f.dump(), original);
        // Without Alt the linked edges trim together and overwrite the neighbours (their ends go)
        drag(f.tv, {f.x(100) + 2, 125}, {f.x(100) + 2 - f.frames(10), 125});
        CHECK_EQ(f.c(4).start, 90);
        CHECK_EQ(f.c(2).start, 90);
        CHECK_EQ(f.c(2).in, 490);
        CHECK_EQ(f.c(1).end(), 90);
        CHECK_EQ(f.c(3).end(), 90);
    }
    {
        // Trim tool, Alt on the picture cut: only the picture rolls (the sound runs on: an L cut seen from the picture)
        Split f;
        f.tv.setTool(TimelineView::Tool::Trim);
        drag(f.tv, {f.x(100) + 1, 60}, {f.x(100) + 1 + f.frames(10), 60}, Qt::AltModifier);
        CHECK_EQ(f.c(1).end(), 110);
        CHECK_EQ(f.c(2).start, 110);
        CHECK_EQ(f.c(3).end(), 100);
        CHECK_EQ(f.c(4).start, 100);
        f.project.undoStack()->undo();
        // Without Alt the roll takes the sound along
        drag(f.tv, {f.x(100) + 1, 60}, {f.x(100) + 1 + f.frames(10), 60});
        CHECK_EQ(f.c(2).start, 110);
        CHECK_EQ(f.c(4).start, 110);
    }
}

// Select tool: an edge dragged into the neighbour overwrites it (shortened, or removed where all of it is covered) -
// one undo step, the linked sound alike; the neighbour's edge snaps but does not stop the drag. The trim tool keeps
// its ripple.
void testTrimOverwrite()
{
    struct Over : ToolFixture {
        Over()
        {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            auto at = [](int id, int start, int len, int in, int link) {
                Clip c = clip(id, start, len);
                c.in = in;
                c.out = in + len - 1;
                c.linkId = link;
                return c;
            };
            // V1: 1 [0,100) 2 [100,160) 3 [160,260); A1: their sounds 4, 5, 6
            tl.video[0].clips << at(1, 0, 100, 0, 1) << at(2, 100, 60, 500, 2) << at(3, 160, 100, 1000, 3);
            tl.audio[0].clips << at(4, 0, 100, 0, 1) << at(5, 100, 60, 500, 2) << at(6, 160, 100, 1000, 3);
            project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 6, 3});
            project.undoStack()->clear();
            QApplication::processEvents();
        }
        const Clip* c(int id) const { return TimelineOps::findClip(project.timeline(), id); }
    };
    {
        // End of 1 dragged 30 frames into 2: 2 (and its sound) starts later, its content stays in place
        Over f;
        const QString original = f.dump();
        drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 + f.frames(30), 60});
        CHECK_EQ(f.c(1)->end(), 130);
        CHECK_EQ(f.c(4)->end(), 130);
        CHECK(f.c(2) && f.c(2)->start == 130 && f.c(2)->in == 530 && f.c(2)->end() == 160);
        CHECK(f.c(5) && f.c(5)->start == 130 && f.c(5)->in == 530);
        CHECK_EQ(f.c(3)->start, 160);
        CHECK_EQ(f.project.undoStack()->count(), 1);
        f.project.undoStack()->undo();
        CHECK_EQ(f.dump(), original);
    }
    {
        // Over all of 2 and into 3: 2 and its sound are gone, 3 is shortened at its start
        Over f;
        drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 + f.frames(80), 60});
        CHECK(!f.c(2) && !f.c(5));
        CHECK_EQ(f.c(1)->end(), 180);
        CHECK(f.c(3)->start == 180 && f.c(3)->in == 1020);
        CHECK(f.c(6)->start == 180 && f.c(6)->in == 1020);
        CHECK_EQ(f.project.undoStack()->count(), 1);
    }
    {
        // Start of 3 dragged left over 2 into 1: the neighbours' ends go
        Over f;
        drag(f.tv, {f.x(160) + 2, 60}, {f.x(160) + 2 - f.frames(70), 60});
        CHECK(f.c(3)->start == 90 && f.c(3)->in == 930);
        CHECK(!f.c(2) && !f.c(5));
        CHECK_EQ(f.c(1)->end(), 90);
        CHECK_EQ(f.c(4)->end(), 90);
    }
    {
        // Close to the neighbour's end the edge snaps onto it (exactly covered: gone, nothing of it left)
        Over f;
        drag(f.tv, {f.x(100) - 2, 60}, {f.x(160) - 2 + 3, 60});
        CHECK(!f.c(2));
        CHECK_EQ(f.c(1)->end(), 160);
        CHECK_EQ(f.c(3)->start, 160);
    }
    {
        // The trim tool still ripples: 2 and 3 move right, nothing is overwritten
        Over f;
        f.tv.setTool(TimelineView::Tool::Trim);
        drag(f.tv, {f.x(100) - 6, 60}, {f.x(100) - 6 + f.frames(30), 60});
        CHECK_EQ(f.c(1)->end(), 130);
        CHECK(f.c(2) && f.c(2)->start == 130 && f.c(2)->in == 500);
        CHECK_EQ(f.c(3)->start, 190);
    }
    // By choice (Settings › Timeline: "Edge meets neighbour clip: stop") the edge stops at the neighbour
    QSettings().remove("timeline");
    CHECK(TimelineOptions::trimOverwrites());
    TimelineOptions::setTrimOverwrites(false);
    CHECK(!TimelineOptions::trimOverwrites());
    {
        // End of 1 dragged 30 frames into 2: stays at 100 (there is material: 1 could grow, but 2 is in the way)
        Over f;
        const QString original = f.dump();
        drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 + f.frames(30), 60});
        CHECK_EQ(f.dump(), original);
        CHECK_EQ(f.project.undoStack()->count(), 0);
        // Shortening still works, then growing up to the neighbour again (not past it)
        drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 - f.frames(20), 60});
        CHECK_EQ(f.c(1)->end(), 80);
        CHECK_EQ(f.c(4)->end(), 80);
        drag(f.tv, {f.x(80) - 2, 60}, {f.x(80) - 2 + f.frames(50), 60});
        CHECK_EQ(f.c(1)->end(), 100);
        CHECK_EQ(f.c(4)->end(), 100);
        CHECK(f.c(2) && f.c(2)->start == 100 && f.c(2)->in == 500 && f.c(2)->end() == 160);
    }
    {
        // Start of 3 dragged left over 2: stops at 2's end, nothing of 2 goes
        Over f;
        drag(f.tv, {f.x(160) + 2, 60}, {f.x(160) + 2 - f.frames(70), 60});
        CHECK_EQ(f.c(3)->start, 160);
        CHECK(f.c(2) && f.c(2)->end() == 160);
        CHECK(f.c(5) && f.c(5)->end() == 160);
    }
    QSettings().remove("timeline");
}

// Story sections as a band in the ruler (color of the kind), notes as marks below it; a section's edge drags (one
// undo step, not past the neighbor) instead of moving the playhead
// The magnetic main track by mouse (Editor::setMagneticMain, the desktop switch): a shorter V1 clip closes the gap,
// a V1 clip dragged along V1 reorders (nothing cut), a longer one pushes what follows; each drag one undo step
void testMagneticMain()
{
    struct Main : ToolFixture {
        Main()
        {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            auto at = [](int id, int start, int len, int in, int link) {
                Clip c = clip(id, start, len);
                c.in = in;
                c.out = in + len - 1;
                c.linkId = link;
                return c;
            };
            tl.video[0].clips << at(1, 0, 100, 0, 1) << at(2, 100, 60, 500, 2) << at(3, 160, 100, 1000, 3);
            tl.audio[0].clips << at(4, 0, 100, 0, 1) << at(5, 100, 60, 500, 2) << at(6, 160, 100, 1000, 3);
            project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 6, 3});
            project.undoStack()->clear();
            tv.setMagneticMain(true);
            QApplication::processEvents();
        }
        const Clip* c(int id) const { return TimelineOps::findClip(project.timeline(), id); }
    };
    Main f;
    CHECK(f.editor.magneticMain());
    // End of 1 dragged 30 frames left: 2 and 3 (with their sound) move up
    drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 - f.frames(30), 60});
    CHECK_EQ(f.c(1)->end(), 70);
    CHECK(f.c(2)->start == 70 && f.c(5)->start == 70 && f.c(3)->start == 130 && f.c(6)->start == 130);
    CHECK_EQ(f.project.undoStack()->index(), 1);
    // 1 dragged past the middle of 2: 2, 1, 3 - nothing cut
    drag(f.tv, {f.x(35), 60}, {f.x(35) + f.frames(80), 60});
    CHECK(f.c(2)->start == 0 && f.c(1)->start == 60 && f.c(3)->start == 130);
    CHECK(f.c(5)->start == 0 && f.c(4)->start == 60 && f.c(6)->start == 130);
    CHECK(f.c(1)->length() == 70 && f.c(2)->length() == 60 && f.c(3)->length() == 100);
    CHECK_EQ(f.project.undoStack()->index(), 2);
    // End of 1 dragged 20 frames right (edge meets clip: overwrite by default): 3 is pushed, not cut
    drag(f.tv, {f.x(130) - 2, 60}, {f.x(130) - 2 + f.frames(20), 60});
    CHECK_EQ(f.c(1)->end(), 150);
    CHECK(f.c(3)->start == 150 && f.c(3)->length() == 100 && f.c(6)->start == 150);
    CHECK_EQ(f.project.undoStack()->index(), 3);
    // Undo all three: as it was
    for (int i = 0; i < 3; ++i) f.project.undoStack()->undo();
    CHECK(f.c(1)->end() == 100 && f.c(2)->start == 100 && f.c(3)->start == 160);
    // Switch off: a shorter clip leaves its gap again
    f.tv.setMagneticMain(false);
    CHECK(!f.editor.magneticMain());
    drag(f.tv, {f.x(100) - 2, 60}, {f.x(100) - 2 - f.frames(30), 60});
    CHECK(f.c(1)->end() == 70 && f.c(2)->start == 100);
}

void testStoryBand()
{
    Fixture f;
    f.editor.addSection({StoryKind::Hook, "Kill", 0, 100});
    f.editor.addSection({StoryKind::Build, {}, 140, 200});
    const int note = f.editor.addNote(120, "schneller");
    QApplication::processEvents();
    const QImage shot = f.tv.grab().toImage();
    const QColor inHook = shot.pixelColor(f.x(50), 8), outside = shot.pixelColor(f.x(120), 8);
    CHECK(inHook != outside);
    CHECK(inHook.red() > inHook.blue()); // the hook's orange tint (Theme::primary)
    CHECK(shot.pixelColor(f.x(120), TimelineView::kRulerH - 10) != shot.pixelColor(f.x(125) + 4, TimelineView::kRulerH - 10));
    // Drag the hook's right edge from 100 to 130 frames
    QUndoStack* undo = f.project.undoStack();
    const int steps = undo->index();
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(100), 8}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(115), 8}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(130), 8}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(130), 8}, Qt::NoButton);
    const QVector<StorySection>& s = f.project.timeline().sections;
    if (CHECK_EQ(s.size(), 2)) CHECK(std::abs(s[0].to - 130) <= 1 && s[0].from == 0);
    CHECK_EQ(undo->index(), steps + 1);
    // A second drag is its own undo step; it stops before the next section (from 140)
    const int edge = f.project.timeline().sections[0].to;
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(edge), 8}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(135), 8}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(170), 8}, Qt::LeftButton); // would overlap: refused, 135 stays
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(170), 8}, Qt::NoButton);
    CHECK(std::abs(f.project.timeline().sections[0].to - 135) <= 1);
    CHECK_EQ(undo->index(), steps + 2);
    undo->undo();
    CHECK(std::abs(f.project.timeline().sections[0].to - 130) <= 1);
    undo->undo();
    CHECK_EQ(f.project.timeline().sections[0].to, 100);
    CHECK(f.editor.setNoteDone(note, true)); // the note is still there
    // Touching sections: the one the mouse is over is grabbed (the later one's left edge could never be)
    f.editor.removeSectionAt(150);
    f.editor.addSection({StoryKind::Build, {}, 100, 200});
    drag(f.tv, {f.x(100) + 2, 8}, {f.x(110) + 2, 8});
    const QVector<StorySection>& t = f.project.timeline().sections;
    if (CHECK_EQ(t.size(), 2)) {
        CHECK_EQ(t[0].to, 100); // the hook stays
        CHECK(std::abs(t[1].from - 110) <= 1);
    }
}

// Alt+wheel (the default zoom binding) at x, one notch in (or out with in = false)
// Click test round 2 (B, C): a group on V1+V2 dragged up a track - while dragging every member is drawn one row up,
// the one going to the track the drop makes in the room above the top row (the rows lie lower meanwhile); dragged
// down into the audio rows by its V1 clip, it says why it stays, as when grabbed by the upper clip
void testGroupDragPreview()
{
    Fixture f;
    if (!CHECK(f.editor.groupClips({1, 3}) > 0)) return;
    QImage frame;
    const auto paint = [&] { frame = f.tv.grab().toImage(); };
    const auto ghost = [&](int id) {
        for (const auto& [gid, r] : f.tv.ghostRects())
            if (gid == id) return r;
        return QRect();
    };
    const QPoint from{f.x(20), 120};
    mouse(f.tv, QEvent::MouseButtonPress, from, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(20), 90}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(20), 60}, Qt::LeftButton);
    paint();
    const QRect one = ghost(1), three = ghost(3);
    if (!CHECK(!one.isNull() && !three.isNull())) {
        mouse(f.tv, QEvent::MouseButtonRelease, {f.x(20), 60}, Qt::NoButton);
        return;
    }
    // Rows: room for V3 from y 30, V2 from 94, V1 from 158 - clip 3's ghost in the room, clip 1's on V2
    CHECK(three.top() >= 30 && three.bottom() < 94);
    CHECK(one.top() >= 94 && one.bottom() < 158);
    CHECK(!one.intersects(three));
    // Painted there: the ghost's middle is not the room's empty band further right
    const qreal dpr = frame.devicePixelRatio();
    const auto at = [&](QPoint p) { return frame.pixelColor(QPoint(int(p.x() * dpr), int(p.y() * dpr))); };
    CHECK(at(three.center()) != at(QPoint(f.tv.width() - 10, three.center().y())));
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(20), 60}, Qt::NoButton);
    TrackRef r1, r3;
    CHECK(TimelineOps::findClip(f.project.timeline(), 1, &r1) && TimelineOps::findClip(f.project.timeline(), 3, &r3));
    CHECK(r1.index == 1 && r3.index == 2);
    f.project.undoStack()->undo();
    // C: by the V1 clip down into the audio rows - the note, and the group stays on its tracks
    QStringList said;
    QObject::connect(&f.tv, &TimelineView::message, [&said](const QString& t) { said << t; });
    f.sel.clear();
    drag(f.tv, {f.x(20), 120}, {f.x(30), 180});
    if (!CHECK(said.size() == 1 && said.value(0).startsWith("Nicht tiefer"))) std::printf("       said %s\n", qPrintable(said.join(" | ")));
    CHECK(TimelineOps::findClip(f.project.timeline(), 1, &r1) && r1.kind == TrackKind::Video && r1.index == 0);
    said.clear();
    drag(f.tv, {f.x(95), 60}, {f.x(105), 120}); // by the upper clip (60..130 now) onto V1: the same note
    CHECK(said.size() == 1 && said.value(0).startsWith("Nicht tiefer"));
}

// The same drag grabbed by the group's top member (the usual way): pulled above the top row (over the ruler), the
// room for the new track appears and the drop makes it; a lone clip on the top track pulled up stays where it is
void testGroupDragFromTop()
{
    const auto ghost = [](const TimelineView& tv, int id) {
        for (const auto& [gid, r] : tv.ghostRects())
            if (gid == id) return r;
        return QRect();
    };
    {
        Fixture f;
        if (!CHECK(f.editor.groupClips({1, 3}) > 0)) return;
        const QPoint from{f.x(85), 60}; // clip 3 on V2 [50, 120)
        mouse(f.tv, QEvent::MouseButtonPress, from, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, {f.x(85), 45}, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, {f.x(85), 15}, Qt::LeftButton); // over the ruler
        (void)f.tv.grab();
        const QRect one = ghost(f.tv, 1), three = ghost(f.tv, 3);
        CHECK(!three.isNull() && three.top() >= 30 && three.bottom() < 94); // in the room "V3 (neu)"
        CHECK(!one.isNull() && one.top() >= 94 && one.bottom() < 158);     // on V2 (the rows lie lower)
        mouse(f.tv, QEvent::MouseMove, {f.x(85), 20}, Qt::LeftButton); // stays (no flicker back)
        (void)f.tv.grab();
        CHECK(ghost(f.tv, 3) == three);
        mouse(f.tv, QEvent::MouseButtonRelease, {f.x(85), 20}, Qt::NoButton);
        TrackRef r1, r3;
        CHECK(TimelineOps::findClip(f.project.timeline(), 1, &r1) && TimelineOps::findClip(f.project.timeline(), 3, &r3));
        CHECK(r1.index == 1 && r3.index == 2 && f.project.timeline().video.size() == 3);
        CHECK(TimelineOps::findClip(f.project.timeline(), 3)->start == 50); // only up, not in time
        // The rows are back where they were: V3 from 30 now (a real track), V2 94, V1 158 - and nothing shifted
        // while no drag runs
        f.project.undoStack()->undo();
        CHECK(f.project.timeline().video.size() == 2);
    }
    {
        Fixture f; // a lone clip on the top track: no new track, as before
        f.sel.set({3});
        mouse(f.tv, QEvent::MouseButtonPress, {f.x(85), 60}, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, {f.x(85), 45}, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseMove, {f.x(85), 15}, Qt::LeftButton);
        (void)f.tv.grab();
        const QRect three = ghost(f.tv, 3);
        CHECK(!three.isNull() && three.top() >= 30 && three.bottom() < 94); // on V2, the rows where they are
        mouse(f.tv, QEvent::MouseButtonRelease, {f.x(85), 15}, Qt::NoButton);
        TrackRef r3;
        CHECK(TimelineOps::findClip(f.project.timeline(), 3, &r3) && r3.index == 1);
        CHECK(f.project.timeline().video.size() == 2);
        CHECK_EQ(f.project.undoStack()->count(), 0); // nothing moved
    }
}

void testGroups()
{
    Fixture f;
    // Clip 1 (V1) and 3 (V2) are a group; 2 and 4 are in none
    if (!CHECK(f.editor.groupClips({1, 3}) > 0)) return;
    const auto click = [&](QPoint at, Qt::KeyboardModifiers mods = {}) {
        mouse(f.tv, QEvent::MouseButtonPress, at, Qt::LeftButton, mods);
        mouse(f.tv, QEvent::MouseButtonRelease, at, Qt::NoButton, mods);
    };
    click({f.x(20), 120});
    CHECK(f.sel.ids() == (QSet<int>{1, 3}));
    click({f.x(20), 120}, Qt::AltModifier); // Alt: only this clip of the group
    CHECK(f.sel.ids() == QSet<int>{1});
    click({f.x(180), 120}); // a clip in no group: itself
    CHECK(f.sel.ids() == QSet<int>{2});
    click({f.x(180), 120}, Qt::ControlModifier); // Ctrl toggles; on a group member: the whole group
    click({f.x(60), 60}, Qt::ControlModifier);
    CHECK(f.sel.ids() == (QSet<int>{1, 3}));
    // The frame touching only clip 3 selects its group
    click({f.x(130), 120});
    drag(f.tv, {f.x(130), 40}, {f.x(115), 50}); // from the empty V2 after it
    CHECK(f.sel.ids() == (QSet<int>{1, 3}));
    // Dragging one clip of the group moves the group
    drag(f.tv, {f.x(30), 120}, {f.x(50), 120});
    const Clip* one = TimelineOps::findClip(f.project.timeline(), 1);
    const Clip* three = TimelineOps::findClip(f.project.timeline(), 3);
    CHECK(one && three && one->start > 0 && three->start - 50 == one->start);
    const int threeStart = three ? three->start : 0, threeLength = three ? three->length() : 0;
    // An edge trims only the clip dragged
    const int end = one ? one->end() : 0;
    drag(f.tv, {f.x(end) - 2, 120}, {f.x(end - 10) - 2, 120});
    one = TimelineOps::findClip(f.project.timeline(), 1);
    three = TimelineOps::findClip(f.project.timeline(), 3);
    CHECK(one && one->end() < end);
    CHECK(three && three->start == threeStart && three->length() == threeLength);
    // Its identity (F1): the tooltip names the group and its size, the colour comes from a fixed palette by id
    const int g = one ? one->groupId : 0;
    CHECK(f.tv.groupToolTip(1).contains(f.editor.groupLabel(g)) && f.tv.groupToolTip(1).contains("2 Clips"));
    CHECK(f.tv.groupToolTip(2).isEmpty());
    CHECK(TimelineView::groupColor(1) != TimelineView::groupColor(2) && TimelineView::groupColor(1) == TimelineView::groupColor(9));
    // Neighbouring ids differ strongly in hue, none is the selection outline's orange (click test round 2, D)
    const auto hueGap = [](const QColor& a, const QColor& b) {
        const int d = std::abs(a.hsvHue() - b.hsvHue());
        return std::min(d, 360 - d);
    };
    for (int id = 1; id <= 8; ++id) {
        CHECK(hueGap(TimelineView::groupColor(id), TimelineView::groupColor(id + 1)) >= 60);
        CHECK(hueGap(TimelineView::groupColor(id), Theme::primary) >= 15);
    }
    // Dragged up a track as a whole (F3): V1 -> V2 and V2 -> a new V3, one step; back with undo
    const int tracks = int(f.project.timeline().video.size());
    drag(f.tv, {f.x(one ? one->start + 5 : 25), 120}, {f.x(one ? one->start + 5 : 25), 60});
    TrackRef r1, r3;
    CHECK(TimelineOps::findClip(f.project.timeline(), 1, &r1) && TimelineOps::findClip(f.project.timeline(), 3, &r3));
    CHECK(r1.index == 1 && r3.index == 2 && int(f.project.timeline().video.size()) == tracks + 1);
    f.project.undoStack()->undo();
    one = TimelineOps::findClip(f.project.timeline(), 1);
    CHECK(TimelineOps::findClip(f.project.timeline(), 1, &r1) && r1.index == 0);
    // Ungrouped: a click selects the one clip again
    f.editor.ungroupSelection();
    click({f.x(130), 120});
    click({f.x(one ? one->start + 5 : 25), 120});
    CHECK(f.sel.ids() == QSet<int>{1});
}

static void wheelZoom(TimelineView& tv, double x, bool in = true)
{
    const QPointF at(x, 60);
    QWheelEvent e(at, tv.mapToGlobal(at), QPoint(), QPoint(0, in ? 120 : -120), Qt::NoButton, Qt::AltModifier,
                  Qt::NoScrollPhase, false);
    QApplication::sendEvent(&tv, &e);
}

void testWheelZoomAnchor()
{
    Fixture f;
    const auto frameAt = [&](double x) {
        return f.tv.view().leftFrame + (x - TimelineView::kHeaderW) / f.tv.view().pxPerFrame;
    };
    const auto xOf = [&](double frame) {
        return TimelineView::kHeaderW + (frame - f.tv.view().leftFrame) * f.tv.view().pxPerFrame;
    };
    const double mouseX = TimelineView::kHeaderW + 400;
    CHECK(ZoomAnchor::mode() == ZoomAnchor::Mode::Mouse); // nothing stored: the mouse, as before the setting

    // Default: the frame under the mouse stays under it, the playhead moves on screen
    f.tv.setZoomAndScroll(2.0, 20, 0);
    f.tv.setPlayhead(150);
    const double underMouse = frameAt(mouseX), playheadX = xOf(150);
    wheelZoom(f.tv, mouseX);
    CHECK(f.tv.view().pxPerFrame > 2.0 * 1.1);
    CHECK(std::abs(frameAt(mouseX) - underMouse) < 1e-6);
    CHECK(std::abs(xOf(150) - playheadX) > 10);

    // Playhead: the red line keeps its x, the mouse's frame moves away
    ZoomAnchor::setMode(ZoomAnchor::Mode::Playhead);
    CHECK(ZoomAnchor::mode() == ZoomAnchor::Mode::Playhead);
    f.tv.setZoomAndScroll(2.0, 20, 0);
    wheelZoom(f.tv, mouseX);
    CHECK(f.tv.view().pxPerFrame > 2.0 * 1.1);
    CHECK(std::abs(xOf(150) - playheadX) < 1e-6);
    CHECK(std::abs(frameAt(mouseX) - underMouse) > 1);
    // Zooming out keeps it too (while the left edge does not reach frame 0)
    f.tv.setZoomAndScroll(2.0, 100, 0);
    const double playheadX2 = xOf(150);
    wheelZoom(f.tv, mouseX, false);
    CHECK(f.tv.view().pxPerFrame < 2.0 / 1.1);
    CHECK(std::abs(xOf(150) - playheadX2) < 1e-6);

    // Playhead scrolled out of view, left of the visible part: back to the mouse
    f.tv.setZoomAndScroll(2.0, 200, 0);
    CHECK(xOf(150) < TimelineView::kHeaderW);
    const double underMouse2 = frameAt(mouseX);
    wheelZoom(f.tv, mouseX);
    CHECK(f.tv.view().pxPerFrame > 2.0 * 1.1);
    CHECK(std::abs(frameAt(mouseX) - underMouse2) < 1e-6);
    // ... and right of it
    f.tv.setZoomAndScroll(2.0, 0, 0);
    f.tv.setPlayhead(2000);
    CHECK(xOf(2000) > f.tv.width());
    const double underMouse3 = frameAt(mouseX);
    wheelZoom(f.tv, mouseX);
    CHECK(f.tv.view().pxPerFrame > 2.0 * 1.1);
    CHECK(std::abs(frameAt(mouseX) - underMouse3) < 1e-6);

    ZoomAnchor::setMode(ZoomAnchor::Mode::Mouse);
    CHECK(ZoomAnchor::mode() == ZoomAnchor::Mode::Mouse);
}

// A wheel event with angle delta (dx, dy) and modifiers
static void wheel(TimelineView& tv, int dx, int dy, Qt::KeyboardModifiers mods = {})
{
    const QPointF at(TimelineView::kHeaderW + 300, 60);
    QWheelEvent e(at, tv.mapToGlobal(at), QPoint(), QPoint(dx, dy), Qt::NoButton, mods, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&tv, &e);
}

// A sideways touchpad swipe (or tilt wheel) pans the timeline sideways, not up/down (bug: x was fed into the
// upright wheel's binding = vertical scroll). Alt/Shift keep the binding (Qt turns an upright wheel sideways there)
void testWheelSideways()
{
    Fixture f;
    f.tv.resize(1200, 120); // short: room to scroll vertically
    f.tv.setZoomAndScroll(2.0, 200, 0);
    QSettings().remove("timeline");
    // Swipe: content follows to the right (left frame smaller), the vertical scroll stays
    wheel(f.tv, 120, 0);
    CHECK(f.tv.view().leftFrame < 200);
    CHECK_EQ(f.tv.view().scrollY, 0);
    const double left = f.tv.view().leftFrame;
    wheel(f.tv, -240, 0);
    CHECK(f.tv.view().leftFrame > left);
    CHECK_EQ(f.tv.view().scrollY, 0);
    // Mostly sideways with a little up/down (touchpad diagonal): still sideways
    const double left2 = f.tv.view().leftFrame;
    wheel(f.tv, -120, 20);
    CHECK(f.tv.view().leftFrame > left2);
    CHECK_EQ(f.tv.view().scrollY, 0);
    // An upright wheel without modifiers: vertical scroll (the default binding), left frame stays
    const double left3 = f.tv.view().leftFrame;
    wheel(f.tv, 0, -120);
    CHECK_EQ(f.tv.view().leftFrame, left3);
    CHECK(f.tv.view().scrollY > 0);
    // Alt with an x delta (Qt's swapped axes): still the Alt binding = zoom
    const double px = f.tv.view().pxPerFrame;
    wheel(f.tv, 120, 0, Qt::AltModifier);
    CHECK(f.tv.view().pxPerFrame > px * 1.1);
    // Shift with an x delta: the Shift binding = track height
    const int h = f.tv.view().videoTrackHeight;
    wheel(f.tv, 120, 0, Qt::ShiftModifier);
    CHECK(f.tv.view().videoTrackHeight > h);
    using A = WheelAction;
    const auto move = [](QPoint d, Qt::KeyboardModifiers mods, A bound) { return InputBindings::wheelMove(d, mods, bound); };
    CHECK(move({120, 0}, Qt::ControlModifier, A::ScrollHorizontal).action == A::ScrollHorizontal);
    CHECK(move({120, 0}, Qt::AltModifier, A::Zoom).action == A::Zoom);
    CHECK(move({60, 120}, {}, A::ScrollVertical).action == A::ScrollVertical);
    CHECK_EQ(move({60, 120}, {}, A::ScrollVertical).steps, 1.0);
    // A modifier bound to zoom (Kdenlive/CapCut wheel: Ctrl) keeps zooming on a diagonal swipe, on its larger axis
    CHECK(move({-120, 30}, Qt::ControlModifier, A::Zoom).action == A::Zoom);
    CHECK_EQ(move({-120, 30}, Qt::ControlModifier, A::Zoom).steps, -1.0);
    CHECK(move({120, 10}, Qt::ControlModifier, A::TrackHeight).action == A::TrackHeight);
    // Without a held modifier a sideways swipe pans even when the plain wheel zooms (Vegas wheel)
    CHECK(move({120, 10}, {}, A::Zoom).action == A::ScrollHorizontal);
    // End to end with the CapCut wheel: Ctrl + diagonal swipe zooms the timeline
    InputBindings::instance().applyWheelPreset("capcut");
    f.tv.setZoomAndScroll(2.0, 200, 0);
    wheel(f.tv, 120, 30, Qt::ControlModifier);
    CHECK(f.tv.view().pxPerFrame > 2.0 * 1.1);
    InputBindings::instance().applyWheelPreset("standard");
}

// A touchpad pinch (native gesture) at x: begin, the zoom steps, end
static void pinch(TimelineView& tv, double x, std::initializer_list<double> values)
{
    const QPointF at(x, 60);
    const auto send = [&](Qt::NativeGestureType type, double value) {
        QNativeGestureEvent e(type, QPointingDevice::primaryPointingDevice(), 2, at, at, tv.mapToGlobal(at), value,
                              QPointF());
        QApplication::sendEvent(&tv, &e);
        CHECK(e.isAccepted());
    };
    send(Qt::BeginNativeGesture, 0);
    for (double v : values) send(Qt::ZoomNativeGesture, v);
    send(Qt::EndNativeGesture, 0);
}

// Pinching on the touchpad zooms the timeline (QNativeGestureEvent): spreading in, closing out; anchored like the
// wheel zoom - the frame under the pointer stays by default, the visible playhead by choice (Settings › Timeline ›
// Zoom an); nothing else of the view or the model changes
void testPinchZoom()
{
    Fixture f;
    QSettings().remove("timeline");
    CHECK(ZoomAnchor::mode() == ZoomAnchor::Mode::Mouse);
    const auto frameAt = [&](double x) {
        return f.tv.view().leftFrame + (x - TimelineView::kHeaderW) / f.tv.view().pxPerFrame;
    };
    const auto xOf = [&](double frame) {
        return TimelineView::kHeaderW + (frame - f.tv.view().leftFrame) * f.tv.view().pxPerFrame;
    };
    const double x = TimelineView::kHeaderW + 400;
    const QString before = Check::dump(f.project.timeline());
    f.tv.setZoomAndScroll(2.0, 20, 0);
    f.tv.setPlayhead(150);
    const double under = frameAt(x), playheadX = xOf(150);
    pinch(f.tv, x, {0.1, 0.1, 0.05});
    CHECK(std::abs(f.tv.view().pxPerFrame - 2.0 * 1.1 * 1.1 * 1.05) < 1e-9);
    CHECK(std::abs(frameAt(x) - under) < 1e-6);
    CHECK(std::abs(xOf(150) - playheadX) > 10);
    // Closing the fingers zooms out
    const double px = f.tv.view().pxPerFrame;
    pinch(f.tv, x, {-0.2});
    CHECK(std::abs(f.tv.view().pxPerFrame - px * 0.8) < 1e-9);
    CHECK(std::abs(frameAt(x) - under) < 1e-6);
    // Anchored at the playhead by choice: the red line keeps its x
    ZoomAnchor::setMode(ZoomAnchor::Mode::Playhead);
    f.tv.setZoomAndScroll(2.0, 20, 0);
    pinch(f.tv, x, {0.25});
    CHECK(std::abs(f.tv.view().pxPerFrame - 2.5) < 1e-9);
    CHECK(std::abs(xOf(150) - playheadX) < 1e-6);
    ZoomAnchor::setMode(ZoomAnchor::Mode::Mouse);
    // Never past the limits
    pinch(f.tv, x, {5, 5, 5, 5, 5, 5});
    CHECK_EQ(f.tv.view().pxPerFrame, ViewState::kMaxPxPerFrame);
    CHECK_EQ(f.tv.playhead(), 150);
    CHECK_EQ(f.tv.view().scrollY, 0);
    CHECK_EQ(Check::dump(f.project.timeline()), before);
    QSettings().remove("timeline");
}

// A middle-button mouse event (press/move/release) at pt
static void middle(TimelineView& tv, QEvent::Type type, QPoint pt)
{
    const Qt::MouseButton b = type == QEvent::MouseMove ? Qt::NoButton : Qt::MiddleButton;
    const Qt::MouseButtons held = type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::MiddleButton;
    QMouseEvent e(type, pt, tv.mapToGlobal(pt), b, held, Qt::NoModifier);
    QApplication::sendEvent(&tv, &e);
}

// Dragging with the middle button pans the view sideways and up/down (TimelineOptions::middleDragPans, on by
// default); the model, the selection and the playhead stay; switched off it does nothing
void testMiddleDragPans()
{
    Fixture f;
    QSettings().remove("timeline");
    CHECK(TimelineOptions::middleDragPans());
    f.tv.resize(1200, 120); // short: room to scroll vertically
    f.tv.setZoomAndScroll(2.0, 200, 40);
    f.tv.setPlayhead(170);
    const QString before = Check::dump(f.project.timeline());
    const QPoint from(TimelineView::kHeaderW + 300, 60);
    middle(f.tv, QEvent::MouseButtonPress, from);
    middle(f.tv, QEvent::MouseMove, from + QPoint(50, 10));
    middle(f.tv, QEvent::MouseMove, from + QPoint(100, 20));
    // The content follows the pointer: 100 px right = 50 frames earlier at 2 px/frame, 20 px down = 20 px up
    CHECK(std::abs(f.tv.view().leftFrame - 150) < 1e-6);
    CHECK_EQ(f.tv.view().scrollY, 20);
    // While it pans, a left press waits (no rubber band, no selection)
    mouse(f.tv, QEvent::MouseButtonPress, from + QPoint(100, 20), Qt::LeftButton | Qt::MiddleButton);
    middle(f.tv, QEvent::MouseMove, from + QPoint(60, 20));
    CHECK(std::abs(f.tv.view().leftFrame - 170) < 1e-6);
    middle(f.tv, QEvent::MouseButtonRelease, from + QPoint(60, 20));
    // Released: moving on changes nothing
    mouse(f.tv, QEvent::MouseMove, from, Qt::NoButton);
    CHECK(std::abs(f.tv.view().leftFrame - 170) < 1e-6);
    CHECK_EQ(f.tv.view().scrollY, 20);
    CHECK_EQ(f.tv.playhead(), 170);
    CHECK(f.sel.ids().isEmpty());
    CHECK_EQ(Check::dump(f.project.timeline()), before);
    CHECK_EQ(f.project.undoStack()->count(), 0);
    // Not before the start of the timeline
    middle(f.tv, QEvent::MouseButtonPress, from);
    middle(f.tv, QEvent::MouseMove, from + QPoint(2000, 0));
    middle(f.tv, QEvent::MouseButtonRelease, from + QPoint(2000, 0));
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    // A lost release (a menu or a dialog took the mouse while the button was down): a move without the button ends
    // the pan instead of scrolling, and a left press works again
    {
        Fixture g;
        g.tv.setZoomAndScroll(2.0, 0, 0);
        const QPoint at(g.x(50), 120); // clip 1 on V1
        middle(g.tv, QEvent::MouseButtonPress, at);
        mouse(g.tv, QEvent::MouseMove, at + QPoint(-80, 0), Qt::NoButton);
        CHECK_EQ(g.tv.view().leftFrame, 0.0);
        mouse(g.tv, QEvent::MouseMove, at + QPoint(40, 0), Qt::NoButton);
        CHECK_EQ(g.tv.view().leftFrame, 0.0);
        mouse(g.tv, QEvent::MouseButtonPress, at, Qt::LeftButton);
        mouse(g.tv, QEvent::MouseButtonRelease, at, Qt::NoButton);
        CHECK(g.sel.ids().contains(1));
        // The same when the left press comes first after the lost release
        g.sel.clear();
        middle(g.tv, QEvent::MouseButtonPress, at);
        mouse(g.tv, QEvent::MouseButtonPress, at, Qt::LeftButton);
        mouse(g.tv, QEvent::MouseButtonRelease, at, Qt::NoButton);
        CHECK(g.sel.ids().contains(1));
        // Hidden mid-pan (a page switch): it ends
        g.sel.clear();
        middle(g.tv, QEvent::MouseButtonPress, at);
        g.tv.hide();
        g.tv.show();
        mouse(g.tv, QEvent::MouseMove, at + QPoint(-80, 0), Qt::MiddleButton);
        CHECK_EQ(g.tv.view().leftFrame, 0.0);
    }
    // Off: the middle button does nothing
    TimelineOptions::setMiddleDragPans(false);
    CHECK(!TimelineOptions::middleDragPans());
    f.tv.setZoomAndScroll(2.0, 200, 40);
    middle(f.tv, QEvent::MouseButtonPress, from);
    middle(f.tv, QEvent::MouseMove, from + QPoint(100, 20));
    middle(f.tv, QEvent::MouseButtonRelease, from + QPoint(100, 20));
    CHECK_EQ(f.tv.view().leftFrame, 200.0);
    CHECK_EQ(f.tv.view().scrollY, 40);
    QSettings().remove("timeline");
}

// Following the playhead while playing (TimelineOptions::follow): off by default (core rule); page turns and centre
// only while it plays and only for the playback; scrolling or zooming sideways ends it until the next start
void testFollowPlayback()
{
    using F = TimelineOptions::Follow;
    QSettings().remove("timeline");
    CHECK(TimelineOptions::follow() == F::Off);
    Fixture f;
    f.tv.setZoomAndScroll(2.0, 0, 0);
    const double vis = (f.tv.width() - TimelineView::kHeaderW) / 2.0; // 510 frames
    // Off: the playhead runs out of view, the view stays
    f.tv.setPlaying(1.0);
    for (int fr = 0; fr <= 1200; fr += 10) f.tv.setPlayhead(fr);
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    f.tv.setPlaying(0);

    // Page: nothing until it leaves the view, then the playhead stands at the left edge
    TimelineOptions::setFollow(F::Page);
    CHECK(TimelineOptions::follow() == F::Page);
    f.tv.setPlayhead(0);
    f.tv.setPlaying(1.0);
    for (int fr = 0; fr < int(vis); fr += 10) f.tv.setPlayhead(fr);
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    f.tv.setPlayhead(int(vis) + 2);
    CHECK_EQ(f.tv.view().leftFrame, double(int(vis) + 2));
    // A model change while it plays moves nothing (core rule)
    const double left = f.tv.view().leftFrame;
    f.editor.trimClip(2, TimelineOps::Edge::End, -20, true);
    QApplication::processEvents();
    CHECK_EQ(f.tv.view().leftFrame, left);
    // Not while dragging in the ruler (scrubbing): the seeks of the drag do not turn the page
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(left + 50), TimelineView::kRulerH / 2}, Qt::LeftButton);
    f.tv.setPlayhead(int(left + 2 * vis));
    CHECK_EQ(f.tv.view().leftFrame, left);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(left + 50), TimelineView::kRulerH / 2}, Qt::NoButton);
    // The user scrolls sideways while it plays: following stops until the next start
    f.tv.setLeftFrame(100);
    f.tv.setPlayhead(2000);
    CHECK_EQ(f.tv.view().leftFrame, 100.0);
    f.tv.setPlaying(0);
    f.tv.setPlayhead(100);
    f.tv.setPlaying(1.0);
    f.tv.setPlayhead(2000);
    CHECK_EQ(f.tv.view().leftFrame, 2000.0);
    // Zooming (wheel or keys) ends it too
    wheelZoom(f.tv, TimelineView::kHeaderW + 100);
    const double zoomedLeft = f.tv.view().leftFrame;
    f.tv.setPlayhead(9000);
    CHECK_EQ(f.tv.view().leftFrame, zoomedLeft);
    f.tv.setPlaying(0);
    // Reverse (J): leaving at the left edge puts the playhead at the right edge
    f.tv.setZoomAndScroll(2.0, 1000, 0);
    f.tv.setPlayhead(1100);
    f.tv.setPlaying(-1.0);
    f.tv.setPlayhead(990);
    CHECK(std::abs(f.tv.view().leftFrame - (990 - vis + 1)) < 1e-6);
    f.tv.setPlaying(0);

    // Centre: from the middle on the view runs under the playhead; the start stays at the left edge
    TimelineOptions::setFollow(F::Center);
    f.tv.setZoomAndScroll(2.0, 0, 0);
    f.tv.setPlayhead(0);
    f.tv.setPlaying(1.0);
    f.tv.setPlayhead(100);
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    f.tv.setPlayhead(1000);
    CHECK(std::abs(f.tv.view().leftFrame - (1000 - vis / 2)) < 1e-6);
    f.tv.setPlayhead(1010);
    CHECK(std::abs(f.tv.view().leftFrame - (1010 - vis / 2)) < 1e-6);
    // Paused: no following (a seek while paused moves nothing)
    f.tv.setPlaying(0);
    const double paused = f.tv.view().leftFrame;
    f.tv.setPlayhead(5000);
    CHECK_EQ(f.tv.view().leftFrame, paused);
    // The choice is read at the start: switched off while paused, the next start does not follow
    TimelineOptions::setFollow(F::Off);
    CHECK(!QSettings().contains("timeline/followPlayback"));
    f.tv.setPlaying(1.0);
    f.tv.setPlayhead(9000);
    CHECK_EQ(f.tv.view().leftFrame, paused);
    f.tv.setPlaying(0);
}

// A click into the tracks sets the playhead only by choice (TimelineOptions::clickSetsPlayhead): on an empty spot
// and on a clip, framed like a ruler click; a drag stays a rubber band / move; the gap is still picked
void testClickSetsPlayhead()
{
    QSettings().remove("timeline");
    CHECK(!TimelineOptions::clickSetsPlayhead());
    Fixture f;
    QStringList log;
    QObject::connect(&f.tv, &TimelineView::playheadMoveStarted, [&] { log << "start"; });
    QObject::connect(&f.tv, &TimelineView::seekRequested, [&](int frame) { log << QString("seek %1").arg(frame); });
    QObject::connect(&f.tv, &TimelineView::playheadMoveFinished, [&] { log << "finish"; });
    f.tv.setZoomAndScroll(2.0, 0, 0);
    const auto click = [&](int frame, int y) {
        mouse(f.tv, QEvent::MouseButtonPress, {f.x(frame), y}, Qt::LeftButton);
        mouse(f.tv, QEvent::MouseButtonRelease, {f.x(frame), y}, Qt::NoButton);
    };
    // Default: only select
    click(30, 120);
    CHECK(f.sel.ids().contains(1));
    click(130, 120);
    CHECK(log.isEmpty());
    // By choice: an empty spot (the gap is picked as before) and a clip (selected) set the playhead
    TimelineOptions::setClickSetsPlayhead(true);
    CHECK(TimelineOptions::clickSetsPlayhead());
    click(130, 120);
    CHECK(log == QStringList({"start", "seek 130", "finish"}));
    CHECK(f.tv.hasGap());
    log.clear();
    click(30, 120);
    CHECK(log == QStringList({"start", "seek 30", "finish"}));
    CHECK(f.sel.ids().contains(1));
    log.clear();
    // Drags: the rubber band selects, a clip moves - no playhead move
    drag(f.tv, {f.x(130), 40}, {f.x(95), 120});
    CHECK(f.sel.ids() == (QSet<int>{1, 3}));
    drag(f.tv, {f.x(160), 120}, {f.x(180), 120});
    CHECK_EQ(f.project.timeline().video[0].clips[1].start, 170);
    CHECK(log.isEmpty());
    // Core rule: zoom and scroll stay
    CHECK_EQ(f.tv.view().leftFrame, 0.0);
    CHECK_EQ(f.tv.view().pxPerFrame, 2.0);
    TimelineOptions::setClickSetsPlayhead(false);
    CHECK(!QSettings().contains("timeline/clickSetsPlayhead"));
}

// Snapping: remembered on/off (a new timeline starts with the stored state), targets and reach by choice
// (TimelineOptions::snapTargets/snapReach); the defaults snap to clip edges and the playhead within 8 px, as before
void testSnapOptions()
{
    QSettings().remove("timeline");
    CHECK(TimelineOptions::snapping());
    {
        TimelineOptions::setSnapping(false);
        Fixture f;
        CHECK(!f.tv.snapping());
        TimelineOptions::setSnapping(true);
        CHECK(!QSettings().contains("timeline/snapping"));
        Fixture g;
        CHECK(g.tv.snapping());
    }
    // Clip 2 (150..250 on V1) dragged by `frames` at 2 px per frame: where it starts afterwards (then undone)
    const auto moved = [](Fixture& f, int frames) {
        drag(f.tv, {f.x(200), 120}, {f.x(200 + frames), 120});
        const int start = f.project.timeline().video[0].clips[1].start;
        f.project.undoStack()->undo();
        return start;
    };
    Fixture f;
    f.tv.setZoomAndScroll(2.0, 0, 0);
    f.editor.toggleMarker(300);
    f.editor.setMarks(20, 299); // Out = 299: the range ends at 300
    // Default: neither the marker nor the range's end catch the clip's end at 297/298
    CHECK_EQ(moved(f, 48), 198);
    // Markers by choice: the end lands on the marker
    TimelineOptions::setSnapTargets(TimelineOptions::kDefaultSnapTargets | TimelineOptions::SnapMarkers);
    CHECK_EQ(moved(f, 48), 200);
    // In/Out by choice (without markers): the end of the range
    TimelineOptions::setSnapTargets(TimelineOptions::kDefaultSnapTargets | TimelineOptions::SnapInOut);
    CHECK_EQ(moved(f, 48), 200);
    // The playhead (a default target) catches it; without it, not
    TimelineOptions::setSnapTargets(TimelineOptions::kDefaultSnapTargets);
    f.tv.setPlayhead(300);
    CHECK_EQ(moved(f, 48), 200);
    TimelineOptions::setSnapTargets(TimelineOptions::SnapClipEdges);
    CHECK_EQ(moved(f, 48), 198);
    // Reach: 3 frames = 6 px away snaps with medium (8 px) and large, not with small (4 px)
    TimelineOptions::setSnapTargets(TimelineOptions::kDefaultSnapTargets);
    CHECK_EQ(moved(f, 47), 200);
    TimelineOptions::setSnapReach(TimelineOptions::SnapReach::Small);
    CHECK(TimelineOptions::snapPixels() == 4);
    CHECK_EQ(moved(f, 47), 197);
    TimelineOptions::setSnapReach(TimelineOptions::SnapReach::Large);
    CHECK_EQ(moved(f, 47), 200);
    TimelineOptions::setSnapReach(TimelineOptions::SnapReach::Medium);
    CHECK(QSettings().allKeys().filter("timeline/").isEmpty());
}

// Pictures on video clips (TimelineOptions::thumbnails): where the tiles go for each choice
void testThumbnailTiles()
{
    using TH = TimelineOptions::Thumbnails;
    QSettings().remove("timeline");
    CHECK(TimelineOptions::thumbnails() == TH::Filmstrip);
    // A 200-frame clip at x 300, 2 px per frame (400 px), tiles 50 px wide (25 frames), view 180..1200
    const auto tiles = [](TH mode, double clipX = 300, double left = 180) {
        return TimelineView::thumbnailTiles(mode, clipX, 200, 2.0, 50, left, 1200);
    };
    const QVector<QPair<double, int>> strip = tiles(TH::Filmstrip);
    CHECK(strip.size() >= 8);
    CHECK(strip.first() == (QPair<double, int>{0.0, 0}));
    CHECK(strip[1] == (QPair<double, int>{50.0, 25}));
    // Only what is visible: the clip's start scrolled out to the left skips the first tiles
    CHECK(tiles(TH::Filmstrip, 100).first().first >= 50);
    CHECK(tiles(TH::Start) == (QVector<QPair<double, int>>{{0.0, 0}}));
    CHECK(tiles(TH::StartEnd) == (QVector<QPair<double, int>>{{0.0, 0}, {350.0, 199}}));
    // Too short for two: only the first
    CHECK_EQ(TimelineView::thumbnailTiles(TH::StartEnd, 300, 40, 2.0, 50, 180, 1200).size(), 1);
    CHECK(tiles(TH::None).isEmpty());
    for (TH m : {TH::Start, TH::StartEnd, TH::None, TH::Filmstrip}) {
        TimelineOptions::setThumbnails(m);
        CHECK(TimelineOptions::thumbnails() == m);
    }
    CHECK(!QSettings().contains("timeline/thumbnails"));
}

// Waveforms (TimelineOptions::waveShape/waveScale): the height of a peak in dB (as before) or linear, the column
// mirrored around the middle (as before) or from the bottom
void testWaveformStyle()
{
    using TimelineOptions::waveHeight, TimelineOptions::waveLine;
    using WSh = TimelineOptions::WaveShape;
    using WSc = TimelineOptions::WaveScale;
    QSettings().remove("timeline");
    CHECK(TimelineOptions::waveShape() == WSh::Mirrored && TimelineOptions::waveScale() == WSc::Db);
    // dB: full scale = 1, -24 dB (peak ~16) = about half, 0 = nothing; the clip's gain on top
    CHECK(std::abs(waveHeight(255, 0, WSc::Db) - 1.0) < 1e-9);
    CHECK(std::abs(waveHeight(16, 0, WSc::Db) - 0.5) < 0.02);
    CHECK_EQ(waveHeight(0, 0, WSc::Db), 0.0);
    CHECK(std::abs(waveHeight(255, -24, WSc::Db) - 0.5) < 1e-9);
    // Linear: the amplitude, -6 dB of gain halves it
    CHECK(std::abs(waveHeight(128, 0, WSc::Linear) - 128 / 255.0) < 1e-9);
    CHECK(std::abs(waveHeight(16, 0, WSc::Linear) - 16 / 255.0) < 1e-9);
    CHECK(std::abs(waveHeight(255, -6.0206, WSc::Linear) - 0.5) < 1e-3);
    CHECK(waveHeight(255, 12, WSc::Linear) <= 1.0);
    // Columns in a body 100..163 (64 high): mirrored around 132, from the bottom up to 162
    const QRect body(0, 100, 50, 64);
    CHECK(waveLine(7, 0.5, body, WSh::Mirrored) == QLine(7, 132 - 15, 7, 132 + 15));
    CHECK(waveLine(7, 0.5, body, WSh::Bottom) == QLine(7, 162 - 31, 7, 162));
    CHECK(waveLine(7, 1.0, body, WSh::Bottom).y1() >= body.top());
    CHECK_EQ(waveLine(7, 0.001, body, WSh::Bottom).dy(), 1); // at least a pixel
    TimelineOptions::setWaveShape(WSh::Bottom);
    TimelineOptions::setWaveScale(WSc::Linear);
    CHECK(TimelineOptions::waveShape() == WSh::Bottom && TimelineOptions::waveScale() == WSc::Linear);
    TimelineOptions::setWaveShape(WSh::Mirrored);
    TimelineOptions::setWaveScale(WSc::Db);
    CHECK(QSettings().allKeys().filter("timeline/").isEmpty());
}

void testPlayheadMoveRule()
{
    using PlayheadMove::Mode, PlayheadMove::Source, PlayheadMove::playsAfter;
    for (Source s : {Source::Timeline, Source::ViewerBar, Source::Key})
        for (bool was : {false, true}) {
            CHECK_EQ(playsAfter(Mode::Continue, s, was), was);
            CHECK(!playsAfter(Mode::Stop, s, was));
            CHECK(playsAfter(Mode::Play, s, was));
        }
    // Standard = the behaviour before the setting: the timeline plays on, the viewer's bar and keys stop
    CHECK(playsAfter(Mode::Standard, Source::Timeline, true));
    CHECK(!playsAfter(Mode::Standard, Source::Timeline, false));
    CHECK(!playsAfter(Mode::Standard, Source::ViewerBar, true));
    CHECK(!playsAfter(Mode::Standard, Source::Key, true));
    // Stored: nothing = Standard, each choice comes back; Standard removes the key again
    QSettings().remove("timeline/afterPlayheadMove");
    CHECK(PlayheadMove::mode() == Mode::Standard);
    for (Mode m : {Mode::Continue, Mode::Stop, Mode::Play, Mode::Standard}) {
        PlayheadMove::setMode(m);
        CHECK(PlayheadMove::mode() == m);
    }
    CHECK(!QSettings().contains("timeline/afterPlayheadMove"));
}

void testPlayheadMoveSignals()
{
    Fixture f;
    QStringList log;
    QObject::connect(&f.tv, &TimelineView::playheadMoveStarted, [&] { log << "start"; });
    QObject::connect(&f.tv, &TimelineView::seekRequested, [&](int frame) {
        log << QString("seek %1").arg(frame);
        f.tv.setPlayhead(frame);
    });
    QObject::connect(&f.tv, &TimelineView::playheadMoveFinished, [&] { log << "finish"; });
    f.tv.setZoomAndScroll(2.0, 0, 0);
    const ViewState before = f.tv.view();
    const int y = TimelineView::kRulerH / 2;

    // A drag in the ruler: started before the first seek, finished once on release (not during the drag)
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(20), y}, Qt::LeftButton);
    CHECK(log == QStringList({"start", "seek 20"}));
    mouse(f.tv, QEvent::MouseMove, {f.x(40), y}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseMove, {f.x(60), y}, Qt::LeftButton);
    CHECK(log == QStringList({"start", "seek 20", "seek 40", "seek 60"}));
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(60), y}, Qt::NoButton);
    CHECK(log == QStringList({"start", "seek 20", "seek 40", "seek 60", "finish"}));
    CHECK_EQ(f.tv.playhead(), 60);
    // A click: the same three steps
    log.clear();
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(90), y}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(90), y}, Qt::NoButton);
    CHECK(log == QStringList({"start", "seek 90", "finish"}));
    // With an In/Out range: a click on its grip (no drag) still moves the playhead, framed the same way
    f.editor.setMarks(100, 199);
    QApplication::processEvents();
    log.clear();
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(150), TimelineView::kRulerH - 2}, Qt::LeftButton);
    CHECK(log.isEmpty()); // the grip took the press: the playhead moves on release (a click, no drag)
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(150), TimelineView::kRulerH - 2}, Qt::NoButton);
    CHECK(log == QStringList({"start", "seek 150", "finish"}));
    log.clear();
    // A click into a track (not the ruler) is no playhead move
    mouse(f.tv, QEvent::MouseButtonPress, {f.x(30), 120}, Qt::LeftButton);
    mouse(f.tv, QEvent::MouseButtonRelease, {f.x(30), 120}, Qt::NoButton);
    CHECK(log.isEmpty());
    // Core rule: none of it changed zoom or scroll
    CHECK_EQ(f.tv.view().pxPerFrame, before.pxPerFrame);
    CHECK_EQ(f.tv.view().leftFrame, before.leftFrame);
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("timeline_mouse");
    I18n::install("de");
    Theme::apply(app);
    testRubber();
    testGap();
    testLeadGap();
    testAutoScroll();
    testTrackMove();
    testSelectFromPlayhead();
    testEditPoints();
    testSlipSlideTools();
    testSplitEdit();
    testTrimOverwrite();
    testMagneticMain();
    testStoryBand();
    testGroups();
    testGroupDragPreview();
    testGroupDragFromTop();
    testWheelZoomAnchor();
    testWheelSideways();
    testMiddleDragPans();
    testPinchZoom();
    testFollowPlayback();
    testClickSetsPlayhead();
    testSnapOptions();
    testThumbnailTiles();
    testWaveformStyle();
    testPlayheadMoveRule();
    testPlayheadMoveSignals();
    return Check::result();
}
