// SPDX-License-Identifier: AGPL-3.0-only
// Clip groups (Clip::groupId, Ctrl+G): grouping and ungrouping as one undo step each, a group of one clip being none,
// the selection a click makes (withGroups: the group with the members' linked partners), a split cutting a group into
// a left and a right group (an insert keeping it whole, clips on locked tracks staying in their group), paste giving
// the copies a group of their own, room tone pieces and kill feed copies in none, delete taking the group, compound
// clips keeping their inner groups apart, the project file (optional "group" and "groupNames": a file without groups
// is written as before) and the CLI ops group/ungroup with `info`, move/delete/copy/enable acting on the named clips
// and with group:true on their groups.
#include "check.h"
#include "core/Slideshow.h"
#include <QImage>
#include "timeline_guard.h"

#include "cli/Commands.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Reframe.h"
#include "core/RoomTone.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUndoStack>

#include <tuple>
#include <utility>

namespace {

Clip clip(int id, int start, int length, int link = 0)
{
    Clip c;
    c.id = id;
    c.mediaPath = "/x/a.mp4";
    c.start = start;
    c.in = 0;
    c.out = length - 1;
    c.linkId = link;
    return c;
}

// V1: 1 [0,100) 2 [150,250)  V2: 3 [50,120) title  A1: 4 [0,100) linked to 1
struct Fixture {
    Project project;
    TimelineGuard guard{project};
    Selection sel;
    Editor editor{&project, &sel};

    Fixture()
    {
        project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 3000, true, true, false});
        Timeline tl;
        tl.video.resize(2);
        tl.audio.resize(1);
        tl.video[0].clips << clip(1, 0, 100, 1) << clip(2, 150, 100);
        Clip title = clip(3, 50, 70);
        title.kind = ClipKind::Title;
        title.mediaPath.clear();
        tl.video[1].clips << title;
        tl.audio[0].clips << clip(4, 0, 100, 1);
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 4, 1});
        project.undoStack()->clear();
    }
    const Clip* c(int id) const { return TimelineOps::findClip(project.timeline(), id); }
    int group(int id) const { return c(id) ? c(id)->groupId : -1; }
    QSet<int> set(const QVector<int>& v) const { return QSet<int>(v.begin(), v.end()); }
};

void testGroupUngroup()
{
    Fixture f;
    QUndoStack* undo = f.project.undoStack();
    const int g = f.editor.groupClips({1, 3}, "Intro");
    if (!CHECK(g > 0)) return;
    CHECK_EQ(undo->count(), 1);
    CHECK(f.group(1) == g && f.group(3) == g && f.group(2) == 0 && f.group(4) == 0); // only the named clips
    CHECK_EQ(f.project.timeline().groupNames.value(g), QString("Intro"));
    // A click on any clip of the group selects the group and the members' linked partners; Alt-click is the caller's
    CHECK(f.set(f.editor.withGroups({3})) == (QSet<int>{1, 3, 4}));
    CHECK(f.set(f.editor.withGroups({2})) == QSet<int>{2});
    CHECK(f.set(TimelineOps::groupOf(f.project.timeline(), 3)) == (QSet<int>{1, 3}));
    // The same group again: no new step
    CHECK_EQ(f.editor.groupClips({3, 1}), g);
    CHECK_EQ(undo->count(), 1);
    // Undo / redo
    undo->undo();
    CHECK(f.group(1) == 0 && f.group(3) == 0 && f.project.timeline().groupNames.isEmpty());
    undo->redo();
    CHECK(f.group(1) == g && f.group(3) == g && f.project.timeline().groupNames.value(g) == "Intro");
    // Clip 3 into a new group with 2: the old group keeps one clip = none, its name goes
    const int h = f.editor.groupClips({2, 3});
    CHECK(h > 0 && h != g && f.group(2) == h && f.group(3) == h && f.group(1) == 0);
    CHECK(!f.project.timeline().groupNames.contains(g));
    // Menu state
    f.sel.set({2});
    CHECK(f.editor.selectionHasGroup() && !f.editor.canGroupSelection());
    f.sel.set({2, 3});
    CHECK(!f.editor.canGroupSelection()); // exactly that group already
    f.sel.set({1, 2, 3});
    CHECK(f.editor.canGroupSelection());
    // Ungroup: the whole group of a selected clip
    f.sel.set({2});
    f.editor.ungroupSelection();
    CHECK(f.group(2) == 0 && f.group(3) == 0);
    // One clip, subtitles or locked tracks are no group
    CHECK_EQ(f.editor.groupClips({1}), 0);
    f.editor.toggleTrackLock({TrackKind::Video, 1});
    CHECK_EQ(f.editor.groupClips({1, 3}), 0);
    CHECK_EQ(f.editor.ungroup({g, h}), 0);
}

// Clips on locked tracks (review 2026-11-26 M2) stay in their group: grouping all its other clips with more lets the
// group grow, ungroup leaves them grouped with the name, a cut through the group leaves them in the old group
void testLockedMembers()
{
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 3, 4}, "Intro");
        f.editor.toggleTrackLock({TrackKind::Audio, 0});
        f.sel.set({1, 3});
        CHECK(!f.editor.canGroupSelection()); // all of the group that can change
        f.sel.set({1, 2, 3});
        CHECK(f.editor.canGroupSelection());
        CHECK_EQ(f.editor.groupClips({1, 2, 3}), g);
        CHECK(f.group(1) == g && f.group(2) == g && f.group(3) == g && f.group(4) == g);
        CHECK_EQ(f.project.timeline().groupNames.value(g), QString("Intro"));
    }
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 2, 3, 4}, "Intro");
        f.editor.toggleTrackLock({TrackKind::Video, 1});
        f.editor.toggleTrackLock({TrackKind::Audio, 0});
        CHECK_EQ(f.editor.ungroup({g}), 1);
        CHECK(f.group(1) == 0 && f.group(2) == 0 && f.group(3) == g && f.group(4) == g);
        CHECK_EQ(f.project.timeline().groupNames.value(g), QString("Intro"));
    }
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 2, 3});
        f.editor.toggleTrackLock({TrackKind::Video, 1});
        f.editor.bladeAt(1, 40);
        const Timeline& tl = f.project.timeline();
        if (!CHECK_EQ(tl.video[0].clips.size(), 3)) return;
        const int right = tl.video[0].clips[1].id;
        CHECK(f.group(1) == g && f.group(3) == g); // 3 starts after the cut, but its track is locked
        CHECK(f.group(right) > 0 && f.group(right) != g && f.group(2) == f.group(right));
    }
}

void testSplit()
{
    Fixture f;
    const int g = f.editor.groupClips({1, 2, 3}, "Act");
    // The blade on clip 1 at 60 cuts the group's clips under it (1 and 3, 4 as 1's partner)
    f.editor.bladeAt(1, 60);
    const Timeline& tl = f.project.timeline();
    if (!CHECK_EQ(tl.video[0].clips.size(), 3) || !CHECK_EQ(tl.video[1].clips.size(), 2)) return;
    const int right1 = tl.video[0].clips[1].id, right3 = tl.video[1].clips[1].id;
    CHECK(tl.video[0].clips[1].start == 60 && tl.video[1].clips[1].start == 60);
    // Left pieces stay group g, the right pieces and clip 2 after the cut form another (with the name)
    const int r = f.group(right1);
    CHECK(f.group(1) == g && f.group(3) == g);
    CHECK(r > 0 && r != g && f.group(right3) == r && f.group(2) == r);
    // (F4: the right group gets the next free number - two groups of one name could not be told apart)
    CHECK(tl.groupNames.value(g) == "Act" && tl.groupNames.value(r) == "Act 2");
    CHECK(f.group(4) == 0 && f.group(tl.audio[0].clips[1].id) == 0); // the partner stays in no group
    // Without the group (Alt + blade): only that clip; its right piece and clip 2 become a group, the left one with 3'
    f.editor.bladeAt(right1, 80, false);
    CHECK_EQ(f.project.timeline().video[1].clips.size(), 2);
    const int piece = f.project.timeline().video[0].clips[2].id;
    CHECK(f.group(piece) > 0 && f.group(piece) == f.group(2) && f.group(right1) == f.group(right3) && f.group(right1) != f.group(2));
    CHECK_EQ(f.project.timeline().groupNames.value(f.group(piece)), QString("Act 3"));
    CHECK_EQ(f.project.timeline().groupNames.value(f.group(right1)), QString("Act 2"));
    CHECK_EQ(TimelineOps::nextGroupName(f.project.timeline(), "Act 3"), QString("Act 4"));
    CHECK_EQ(TimelineOps::nextGroupName(f.project.timeline(), "Outro"), QString("Outro 2"));
    // Undo brings the group back as it was
    f.project.undoStack()->undo();
    f.project.undoStack()->undo();
    CHECK(f.group(1) == g && f.group(2) == g && f.group(3) == g);
}

// What a group shows (findings 2026-11-26 F1): its name or "Gruppe N", its size, renaming as one undo step (empty =
// the plain label again, long names cut), the one group of a selection
void testNames()
{
    Fixture f;
    QUndoStack* undo = f.project.undoStack();
    const int g = f.editor.groupClips({1, 3});
    CHECK_EQ(f.editor.groupLabel(g), QString("Gruppe %1").arg(g));
    CHECK_EQ(f.editor.groupSize(g), 2);
    CHECK_EQ(f.editor.groupSize(0), 0);
    f.sel.set(f.set(f.editor.withGroups({1})));
    CHECK_EQ(f.editor.selectionGroup(), g);
    f.sel.set({1, 2}); // a clip in no group beside it: still that one group
    CHECK_EQ(f.editor.selectionGroup(), g);
    const int h = f.editor.groupClips({2, 4});
    f.sel.set({1, 2});
    CHECK_EQ(f.editor.selectionGroup(), 0); // two groups
    const int steps = undo->count();
    CHECK(f.editor.renameGroup(g, "  Intro "));
    CHECK_EQ(f.editor.groupLabel(g), QString("Intro"));
    CHECK_EQ(undo->count(), steps + 1);
    CHECK(!f.editor.renameGroup(g, "Intro")); // the same name: no step
    CHECK(!f.editor.renameGroup(99, "x"));     // no such group
    CHECK_EQ(undo->count(), steps + 1);
    CHECK(f.editor.renameGroup(h, QString(200, 'x')));
    CHECK_EQ(f.editor.groupLabel(h).size(), Editor::kGroupNameMax);
    CHECK(f.editor.renameGroup(g, ""));
    CHECK(!f.project.timeline().groupNames.contains(g));
    undo->undo();
    CHECK_EQ(f.editor.groupLabel(g), QString("Intro"));
}

// Cuts that only make room keep a group whole (review 2026-11-26 S4): an Insert edit into a grouped clip, splitAt
// without cutGroups (insertGap, the multicam angle cut); the story teaser's copies form a group of their own
void testInsertKeepsGroup()
{
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 3, 4});
        f.editor.setSourceMarkIn("/x/a.mp4", 0);
        f.editor.setSourceMarkOut("/x/a.mp4", 19);
        CHECK(f.editor.sourceEdit(Editor::SourceEditMode::Insert, "/x/a.mp4", 500, 50) >= 0);
        const Timeline& tl = f.project.timeline();
        if (!CHECK_EQ(tl.video[0].clips.size(), 4)) return; // 1 | new | 1's right piece | 2
        CHECK(tl.video[0].clips[0].groupId == g && tl.video[0].clips[1].groupId == 0
              && tl.video[0].clips[2].groupId == g);
        CHECK(f.group(3) == g && f.group(4) == g && f.group(2) == 0);
    }
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 3});
        Timeline tl = f.project.timeline();
        Project* p = &f.project;
        const QVector<int> right = TimelineOps::splitAt(tl, {1}, 40, [p] { return p->newClipId(); },
                                                        [p] { return p->newLinkId(); });
        if (!CHECK_EQ(right.size(), 1)) return;
        CHECK(TimelineOps::findClip(tl, right[0])->groupId == g && TimelineOps::findClip(tl, 3)->groupId == g);
    }
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 3, 4});
        if (!CHECK(f.editor.prependTeaser(60, 80))) return; // a piece of 1, 4 and 3
        int copies = 0, copyGroup = -1;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : f.project.timeline().tracks(k))
                for (const Clip& c : t.clips)
                    if (c.start < 20) {
                        ++copies;
                        if (copyGroup < 0) copyGroup = c.groupId;
                        CHECK_EQ(c.groupId, copyGroup);
                    }
        CHECK(copies == 3 && copyGroup > 0 && copyGroup != g);
        CHECK(f.group(1) == g && f.group(3) == g && f.group(4) == g);
    }
}

void testPasteDelete()
{
    Fixture f;
    const int g = f.editor.groupClips({1, 3});
    const QVector<int> ids = f.editor.withGroups({1});
    f.sel.set(f.set(ids));
    f.editor.copySelection();
    f.editor.paste(400);
    const QSet<int> pasted = f.sel.ids();
    CHECK_EQ(pasted.size(), 3);
    int copyGroup = -1;
    bool same = true;
    for (int id : pasted) {
        if (TrackRef r; TimelineOps::findClip(f.project.timeline(), id, &r) && r.kind == TrackKind::Audio) {
            CHECK_EQ(f.group(id), 0); // the partner was in no group
            continue;
        }
        if (copyGroup < 0) copyGroup = f.group(id);
        same &= f.group(id) == copyGroup;
    }
    CHECK(same && copyGroup > 0 && copyGroup != g);
    CHECK(f.group(1) == g && f.group(3) == g);
    // Delete of the selected group (as a click selects it): all of it
    f.sel.set(f.set(f.editor.withGroups({3})));
    f.editor.deleteSelection();
    CHECK(!f.c(1) && !f.c(3) && !f.c(4) && f.c(2));
    f.project.undoStack()->undo();
    CHECK(f.group(1) == g && f.group(3) == g);
    // Only one clip of a group deleted (Alt-click): the other is in no group any more
    f.sel.set({3});
    f.editor.deleteSelection();
    CHECK_EQ(f.group(1), 0);
    // Moving the group: all of it by the same frames
    f.project.undoStack()->undo();
    f.editor.moveClips(f.editor.withGroups({1}), 30, TrackKind::Video, 0);
    CHECK(f.c(1)->start == 30 && f.c(3)->start == 80 && f.c(4)->start == 30 && f.c(2)->start == 150);
}

// Ripple delete and the magnetic main track (review 2026-11-26 S5): a selected group goes as one ripple, a group
// keeps its clips when others ripple or the magnet moves them; moving a group along V1 keeps its clips in step
void testRippleMagnetic()
{
    {
        Fixture f;
        const int h = f.editor.groupClips({2, 3});
        f.sel.set({1, 4}); // in no group: 2 moves up, the group stays a group
        f.editor.rippleDeleteSelection();
        CHECK(!f.c(1) && f.c(2) && f.c(2)->start == 50 && f.group(2) == h && f.group(3) == h);
        f.sel.set(f.set(f.editor.withGroups({3})));
        CHECK(f.sel.ids() == (QSet<int>{2, 3}));
        f.editor.rippleDeleteSelection();
        CHECK(!f.c(2) && !f.c(3));
        f.project.undoStack()->undo();
        CHECK(f.group(2) == h && f.group(3) == h);
    }
    {
        Fixture f;
        f.editor.setMagneticMain(true);
        const int g = f.editor.groupClips({1, 3, 4});
        f.editor.moveClips(f.editor.withGroups({1}), 200, TrackKind::Video, 0); // a reorder on V1: 2 first
        if (!CHECK(f.c(1) && f.c(3) && f.c(4))) return;
        CHECK(f.c(1)->start > f.c(2)->start);
        CHECK_EQ(f.c(3)->start - f.c(1)->start, 50); // the title on V2 moved as far as its group's V1 clip
        CHECK_EQ(f.c(4)->start, f.c(1)->start);
        CHECK(f.group(1) == g && f.group(3) == g && f.group(4) == g);
        const int before = f.c(1)->start;
        f.sel.set({2});
        f.editor.deleteSelection(); // the magnet closes the gap: the group moves up, still a group
        CHECK(f.c(1) && f.c(1)->start < before && f.group(1) == g && f.group(3) == g && f.group(4) == g);
    }
}

// A ripple or the magnet moving part of a group (findings 2026-11-26 F2): the group's other clips follow in the same
// undo step (TimelineOps::followGroups); where they cannot (onto another clip, before 0) they stay and a note says so.
// Two groups side by side: V1 a1 [0,100) a2 [100,200), V2 t1 [0,100) t2 [100,200); One = {a1, t1}, Two = {a2, t2}
struct SideBySide : Fixture {
    int one = 0, two = 0;
    SideBySide()
    {
        Timeline tl;
        tl.video.resize(2);
        tl.audio.resize(1);
        tl.video[0].clips << clip(1, 0, 100) << clip(2, 100, 100);
        for (int id : {3, 4}) {
            Clip t = clip(id, id == 3 ? 0 : 100, 100);
            t.kind = ClipKind::Title;
            t.mediaPath.clear();
            tl.video[1].clips << t;
        }
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 4, 1});
        project.undoStack()->clear();
        one = editor.groupClips({1, 3}, "One");
        two = editor.groupClips({2, 4}, "Two");
        project.undoStack()->clear();
    }
};

Clip title(int id, int start, int length)
{
    Clip t = clip(id, start, length);
    t.kind = ClipKind::Title;
    t.mediaPath.clear();
    return t;
}

void testFollowGroups()
{
    // A slideshow inserted on V1 before the groups (release review 30.11.): they move aside as a whole
    {
        SideBySide f;
        f.editor.setMagneticMain(true);
        QTemporaryDir dir;
        QStringList pictures;
        for (int i = 0; i < 2; ++i) {
            QImage img(64, 36, QImage::Format_RGB32);
            img.fill(i ? Qt::blue : Qt::red);
            pictures << dir.filePath(QString("p%1.png").arg(i));
            CHECK(img.save(pictures.last()));
            MediaInfo m;
            m.path = pictures.last();
            m.isImage = true;
            m.hasVideo = true;
            m.length = 100;
            f.project.addMedia(m);
        }
        Slideshow::Options o;
        o.eachSeconds = 2;
        o.transitionSeconds = 0;
        const QVector<int> made = f.editor.addSlideshow(pictures, 0, 0, o);
        if (CHECK(!made.isEmpty()) && CHECK(f.c(1) && f.c(2) && f.c(3) && f.c(4))) {
            const int total = f.c(1)->start; // the slideshow's length: 2 pictures of 2 s
            CHECK(total > 0);
            CHECK_EQ(f.c(2)->start, total + 100);
            CHECK_EQ(f.c(3)->start, total); // the titles went with their V1 clips
            CHECK_EQ(f.c(4)->start, total + 100);
            CHECK(f.group(1) == f.one && f.group(3) == f.one && f.group(2) == f.two && f.group(4) == f.two);
            f.project.undoStack()->undo(); // one step back: everything where it was
            CHECK(f.c(1)->start == 0 && f.c(3)->start == 0 && f.c(2)->start == 100 && f.c(4)->start == 100);
        }
    }
    // The magnet: group One deleted, Two moves up as one (its title too), one undo step
    {
        SideBySide f;
        f.editor.setMagneticMain(true);
        f.sel.set(f.set(f.editor.withGroups({1})));
        f.editor.deleteSelection();
        if (!CHECK(f.c(2) && f.c(4))) return;
        CHECK_EQ(f.c(2)->start, 0);
        CHECK_EQ(f.c(4)->start, 0);
        CHECK(f.group(2) == f.two && f.group(4) == f.two);
        CHECK_EQ(f.project.undoStack()->count(), 1);
        f.project.undoStack()->undo();
        CHECK(f.c(1) && f.c(3) && f.c(2)->start == 100 && f.c(4)->start == 100);
    }
    // The magnet, only One's V1 clip deleted (Alt-click): Two's title would land on One's title - it stays, told
    {
        SideBySide f;
        f.editor.setMagneticMain(true);
        f.editor.takeNotice();
        f.sel.set({1});
        f.editor.deleteSelection();
        if (!CHECK(f.c(2) && f.c(4))) return;
        CHECK_EQ(f.c(2)->start, 0);
        CHECK_EQ(f.c(4)->start, 100);
        // The result first, short; the reason after a line break (the status line's tooltip; click test round 2 A)
        const QString note = f.editor.takeNotice().text;
        CHECK(note.section('\n', 0, 0).contains("Two") && note.section('\n', 0, 0).size() <= 70);
        CHECK(note.contains('\n') && note.section('\n', 1).contains("gesperrten Spur"));
    }
    // The magnet, a reorder along V1: group Two dragged before One - One's V1 clip moves aside, its title goes with
    // it (before Two's title lands where it was); Alt-drag of a2 alone: One's title would land on Two's, it stays
    {
        SideBySide f;
        f.editor.setMagneticMain(true);
        f.editor.moveClips({2, 4}, -100, TrackKind::Video, 0);
        if (!CHECK(f.c(1) && f.c(2) && f.c(3) && f.c(4))) return;
        CHECK_EQ(f.c(2)->start, 0);
        CHECK_EQ(f.c(4)->start, 0);
        CHECK_EQ(f.c(1)->start, 100);
        CHECK_EQ(f.c(3)->start, 100);
        CHECK(f.group(1) == f.one && f.group(3) == f.one && f.group(2) == f.two && f.group(4) == f.two);
        CHECK_EQ(f.project.undoStack()->count(), 1);
        f.project.undoStack()->undo();
        f.editor.takeNotice();
        f.editor.moveClips({2}, -100, TrackKind::Video, 0);
        if (!CHECK(f.c(1) && f.c(2) && f.c(3) && f.c(4))) return;
        CHECK(f.c(2)->start == 0 && f.c(1)->start == 100 && f.c(3)->start == 0 && f.c(4)->start == 100);
        CHECK(f.editor.takeNotice().text.contains("One"));
    }
    // Ripple delete: V2 stays (its clip y would run into x there), Two's title follows a2 anyway, it has room
    // V1 a1 [0,100) a2 [100,200)  V2 x [30,50) y [120,140) t2 [160,200), Two = {a2, t2}
    {
        Fixture f;
        Timeline tl;
        tl.video.resize(2);
        tl.video[0].clips << clip(1, 0, 100) << clip(2, 100, 100);
        tl.video[1].clips << title(3, 30, 20) << title(5, 120, 20) << title(4, 160, 40);
        f.project.load(ProjectData{ProjectFormat{}, 0, f.project.media(), {}, tl, 5, 1});
        const int two = f.editor.groupClips({2, 4});
        f.project.undoStack()->clear();
        f.sel.set({1});
        f.editor.rippleDeleteSelection();
        if (!CHECK(f.c(2) && f.c(4) && f.c(5))) return;
        CHECK_EQ(f.c(2)->start, 0);
        CHECK_EQ(f.c(5)->start, 120); // the track stayed
        CHECK_EQ(f.c(4)->start, 60);  // the group's title followed
        CHECK(f.group(2) == two && f.group(4) == two);
        CHECK_EQ(f.project.undoStack()->count(), 1);
        f.project.undoStack()->undo();
        CHECK(f.c(1) && f.c(2)->start == 100 && f.c(4)->start == 160);
    }
    // A ripple between two clips of one group on the same track is no tear: the first stays where it is
    {
        Fixture f;
        const int g = f.editor.groupClips({1, 2}); // V1 [0,100) and [150,250)
        f.editor.deleteRanges({{110, 140}}, true, "x");
        CHECK(f.c(1)->start == 0 && f.c(2)->start == 120 && f.group(1) == g && f.group(2) == g);
    }
    // Speed with "move following clips": a sped up, b moves up, V2 stays (y would run into x), b's title follows
    // V1 a [0,100) b [100,200)  V2 x [30,90) y [100,110) tb [160,200), {b, tb}
    {
        Fixture f;
        Timeline tl;
        tl.video.resize(2);
        tl.video[0].clips << clip(1, 0, 100) << clip(2, 100, 100);
        tl.video[1].clips << title(3, 30, 60) << title(5, 100, 10) << title(4, 160, 40);
        f.project.load(ProjectData{ProjectFormat{}, 0, f.project.media(), {}, tl, 5, 1});
        const int g = f.editor.groupClips({2, 4});
        f.project.undoStack()->clear();
        f.editor.setClipSpeed({1}, Editor::Retime{2.0, false, false, true}, true);
        if (!CHECK(f.c(1) && f.c(2) && f.c(4))) return;
        CHECK_EQ(f.c(1)->length(), 50);
        CHECK_EQ(f.c(2)->start, 50);
        CHECK_EQ(f.c(5)->start, 100);
        CHECK_EQ(f.c(4)->start, 110);
        CHECK(f.group(2) == g && f.group(4) == g);
        CHECK_EQ(f.project.undoStack()->count(), 1);
        // Without ripple nothing moves
        f.project.undoStack()->undo();
        f.editor.setClipSpeed({1}, Editor::Retime{2.0, false, false, true}, false);
        CHECK(f.c(2)->start == 100 && f.c(4)->start == 160);
    }
    // followGroups itself: before frame 0 refused; locked tracks and clips changed on purpose stay
    {
        Timeline before;
        before.video.resize(2);
        before.video[0].clips << clip(1, 50, 50);
        before.video[1].clips << title(2, 60, 20);
        before.video[0].clips[0].groupId = before.video[1].clips[0].groupId = 1;
        Timeline after = before;
        after.video[0].clips[0].start = 0; // moved left by 50
        Timeline a = after;
        CHECK(TimelineOps::followGroups(before, a).isEmpty());
        CHECK_EQ(a.video[1].clips[0].start, 10);
        a = after;
        CHECK(TimelineOps::followGroups(before, a, {1}).isEmpty()); // the move was the user's: nothing follows
        CHECK_EQ(a.video[1].clips[0].start, 60);
        a = after;
        a.video[1].locked = true; // the follower cannot move: the group stays as it is, said
        CHECK_EQ(TimelineOps::followGroups(before, a), QVector<int>{1});
        CHECK_EQ(a.video[1].clips[0].start, 60);
        Timeline b = before, c = after;
        b.video[1].clips[0].start = 20; // the title before the V1 clip and before the moved time: not a follower
        c.video[1].clips[0].start = 20;
        b.video[0].clips[0].start = 50; // the V1 clip moved left by 10 only: the moved time begins at 40, after it
        c.video[0].clips[0].start = 40;
        CHECK(TimelineOps::followGroups(b, c).isEmpty());
        CHECK_EQ(c.video[1].clips[0].start, 20);
        b.video[1].clips[0].start = c.video[1].clips[0].start = 10; // [10,30) after moving left by 100 would be < 0
        b.video[0].clips[0].start = 100;
        c.video[0].clips[0].start = 0;
        b.video[1].clips[0].start = c.video[1].clips[0].start = 50;
        CHECK_EQ(TimelineOps::followGroups(b, c), QVector<int>{1});
        CHECK_EQ(c.video[1].clips[0].start, 50);
    }
}

// Review 2026-11-26 round 2 (findings 1, 2, 6): groups side by side follow whatever their ids' order; a follower's
// linked partner that cannot follow keeps the whole group in place (with the note); a V1 clip the pack left where it
// was is no follower
void testFollowReview()
{
    // Two groups side by side, both move right by 50 (room made at 0) - and left, with the ids the other way round
    const auto sideBySide = [](int leftGroup, int rightGroup) {
        Timeline tl;
        tl.video.resize(2);
        tl.video[0].clips << clip(1, 0, 100) << clip(2, 100, 100);
        tl.video[1].clips << title(3, 0, 100) << title(4, 100, 100);
        tl.video[0].clips[0].groupId = tl.video[1].clips[0].groupId = leftGroup;
        tl.video[0].clips[1].groupId = tl.video[1].clips[1].groupId = rightGroup;
        return tl;
    };
    for (const auto& [left, right, d] : {std::tuple{1, 2, 50}, std::tuple{2, 1, 50}, std::tuple{1, 2, -50}, std::tuple{2, 1, -50}}) {
        Timeline before = sideBySide(left, right);
        if (d < 0)
            for (Track& t : before.video)
                for (Clip& c : t.clips) c.start += 50; // room on the left to close
        Timeline after = before;
        for (Clip& c : after.video[0].clips) c.start += d; // V1 moved, V2 left behind
        const QVector<int> refused = TimelineOps::followGroups(before, after);
        if (!CHECK(refused.isEmpty())) std::printf("       ids %d/%d, d %d: refused %d\n", left, right, d, int(refused.size()));
        CHECK_EQ(after.video[1].clips[0].start, after.video[0].clips[0].start);
        CHECK_EQ(after.video[1].clips[1].start, after.video[0].clips[1].start);
    }
    // A J-cut: cutaway D linked to its sound S, which starts 10 before the moved time - S follows with D
    // V1 C [200,300)  V2 D [205,300)  A2 S [195,300) linked to D; group {C, D, S}; C moves right by 50
    {
        Timeline before;
        before.video.resize(2);
        before.audio.resize(2);
        before.video[0].clips << clip(1, 200, 100);
        before.video[1].clips << clip(2, 205, 95, 7);
        before.audio[1].clips << clip(3, 195, 105, 7);
        for (Track* t : {&before.video[0], &before.video[1], &before.audio[1]}) t->clips[0].groupId = 1;
        Timeline after = before;
        after.video[0].clips[0].start = 250;
        CHECK(TimelineOps::followGroups(before, after).isEmpty());
        CHECK_EQ(after.video[1].clips[0].start, 255);
        CHECK_EQ(after.audio[1].clips[0].start, 245); // in step with its picture
        // Its sound on a locked track: the group stays as the ripple left it, said
        after = before;
        after.video[0].clips[0].start = 250;
        after.audio[1].locked = true;
        CHECK_EQ(TimelineOps::followGroups(before, after), QVector<int>{1});
        CHECK_EQ(after.video[1].clips[0].start, 205);
        CHECK_EQ(after.audio[1].clips[0].start, 195);
    }
    // A reorder along V1: A B X C D, group {A, C, T over A}; X dragged before A: A and B move right by 100, C stays
    // (the pack left it there) - T follows A, C is no follower
    {
        Timeline before;
        before.video.resize(2);
        before.video[0].clips << clip(1, 100, 100) << clip(2, 200, 100) << clip(5, 300, 100) << clip(3, 400, 100)
                              << clip(6, 500, 100);
        before.video[1].clips << title(4, 100, 100);
        before.video[0].clips[0].groupId = before.video[0].clips[3].groupId = before.video[1].clips[0].groupId = 1;
        Timeline after = before;
        after.video[0].clips[2].start = 100; // X
        after.video[0].clips[0].start = 200; // A
        after.video[0].clips[1].start = 300; // B
        std::sort(after.video[0].clips.begin(), after.video[0].clips.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
        CHECK(TimelineOps::followGroups(before, after, {5}).isEmpty());
        CHECK_EQ(after.video[1].clips[0].start, 200);
        const Clip* c = TimelineOps::findClip(after, 3);
        CHECK(c && c->start == 400);
    }
    // Room against everyone's final place also between groups: two groups whose followers swap into each other's
    // old place, the second's driver moved more - its follower is refused, the first one follows
}

// A cut's right group: the name with a counter this code adds - a number that is part of the name stays
void testSplitNames()
{
    Timeline tl;
    CHECK_EQ(TimelineOps::nextGroupName(tl, "Round 16"), QString("Round 16 2"));
    CHECK_EQ(TimelineOps::nextGroupName(tl, "Highlights 2026"), QString("Highlights 2026 2"));
    tl.groupNames.insert(1, "Intro");
    tl.groupNames.insert(2, "Intro 2");
    CHECK_EQ(TimelineOps::nextGroupName(tl, "Intro"), QString("Intro 3"));
    CHECK_EQ(TimelineOps::nextGroupName(tl, "Intro 2"), QString("Intro 3")); // made by a cut of "Intro": counts on
    tl.groupNames.insert(3, "Round 16");
    CHECK_EQ(TimelineOps::nextGroupName(tl, "Round 16"), QString("Round 16 2")); // no "Round" group: 16 is the name's
    const QString longName(60, 'x');
    CHECK(TimelineOps::nextGroupName(tl, longName).size() <= 60);
    CHECK(TimelineOps::nextGroupName(tl, longName).endsWith(" 2"));
    // An emoji across the limit goes whole, not half (review 11)
    const QString emoji = QString(59, 'x') + QString::fromUtf8("\xF0\x9F\x8E\xAC"); // 59 + a surrogate pair
    CHECK_EQ(TimelineOps::groupNameWithin(emoji), QString(59, 'x'));
}

// Typing that its own undo took back leaves no step (click test round 2, H: a merged step whose end is its start
// was an undo without any effect)
void testNoEmptyStep()
{
    Fixture f;
    QUndoStack* undo = f.project.undoStack();
    const int steps = undo->count();
    f.project.edit("Titeltext", [](Timeline& tl) { tl.markIn = 5; }, "typing");
    CHECK_EQ(undo->count(), steps + 1);
    f.project.edit("Titeltext", [](Timeline& tl) { tl.markIn = 7; }, "typing");
    CHECK_EQ(undo->count(), steps + 1);
    f.project.edit("Titeltext", [](Timeline& tl) { tl.markIn = -1; }, "typing"); // back to the start
    CHECK_EQ(undo->count(), steps);
    CHECK_EQ(f.project.timeline().markIn, -1);
}

void testCompound()
{
    Fixture f;
    f.editor.groupClips({1, 3});
    f.editor.groupClips({2, 4});
    // Clips 1 and 3 into a compound clip, decomposed again: still a group, but not the one of 2 and 4
    f.sel.set({1, 3, 4});
    const int seq = f.editor.createCompoundClip("C");
    if (!CHECK(seq > 0)) return;
    CHECK_EQ(f.group(2), 0); // 4 left with 1: group {2, 4} lost its other clip
    QVector<int> compound;
    for (const Track& t : f.project.timeline().video)
        for (const Clip& c : t.clips)
            if (c.isCompound()) compound << c.id;
    if (!CHECK_EQ(compound.size(), 1)) return;
    f.editor.groupClips({compound[0], 2});
    const int outer = f.group(2);
    CHECK(f.editor.decomposeCompoundClips(compound));
    QHash<int, int> count; // group -> clips
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : f.project.timeline().tracks(k))
            for (const Clip& c : t.clips)
                if (c.groupId) ++count[c.groupId];
    CHECK_EQ(count.size(), 1); // the inner group of 1 and 3; the outer one (compound + 2) went with the compound
    CHECK(!count.contains(outer) && count.value(count.keys().value(0)) == 2);
}

// Kill feed copies (review 2026-11-26 M1): a copy made of a grouped clip is in no group, and grouping leaves copies
// out (they follow their clip)
void testCopiesNoGroup()
{
    Fixture f;
    const int g = f.editor.groupClips({1, 3});
    Reframe::Keep keep;
    keep.id = "killfeed";
    keep.region = QRectF(0.7, 0.05, 0.28, 0.2);
    const Clip copy = Reframe::keepCopy(*f.c(1), keep, 16.0 / 9.0, QSizeF(1080, 1920));
    CHECK(g > 0 && copy.groupId == 0 && !copy.keepRegion.isEmpty());
    f.project.edit("copy", [&](Timeline& tl) {
        Clip k = copy;
        k.id = 50;
        tl.video.resize(3);
        tl.video[2].clips << k;
    });
    CHECK_EQ(f.editor.groupClips({50, 2}), 0); // the copy and one clip: no group of two
    f.sel.set({50, 2});
    CHECK(!f.editor.canGroupSelection());
    const int h = f.editor.groupClips({50, 2, 3});
    CHECK(h > 0 && f.group(50) == 0 && f.group(2) == h && f.group(3) == h);
}

// Room tone (review 2026-11-26 S3): the pieces copy the take's sound, not its clip group
void testRoomTone()
{
    Fixture f;
    const int g = f.editor.groupClips({1, 3, 4});
    if (!CHECK(g > 0)) return;
    RoomTone::Fill fill;
    fill.take = *f.c(4); // the sound of clip 1, in group g with its picture
    if (!CHECK_EQ(fill.take.groupId, g)) return;
    fill.from = 100;
    fill.to = 150;
    fill.quietIn = 10;
    fill.quietLength = 20;
    QVector<int> pieces;
    Project* p = &f.project;
    p->edit("room tone", [&](Timeline& tl) {
        pieces = RoomTone::fill(tl, 0, fill, 3000, [p] { return p->newClipId(); });
    });
    if (!CHECK(!pieces.isEmpty())) return;
    for (int id : pieces) CHECK_EQ(f.group(id), 0);
    CHECK(f.group(1) == g && f.group(3) == g && f.group(4) == g);
}

void testFile()
{
    Fixture f;
    const QByteArray plain = ProjectFile::toJson(f.project.data(), "/x/p.schneidi");
    CHECK(!plain.contains("\"group\"") && !plain.contains("groupNames"));
    const int g = f.editor.groupClips({1, 3}, "Intro");
    const QByteArray json = ProjectFile::toJson(f.project.data(), "/x/p.schneidi");
    CHECK(json.contains("\"group\"") && json.contains("groupNames"));
    // Same format version as without groups (older versions only drop the grouping)
    CHECK_EQ(QJsonDocument::fromJson(json)["version"].toInt(), QJsonDocument::fromJson(plain)["version"].toInt());
    ProjectData d;
    QString error;
    if (!CHECK(ProjectFile::fromJson(json, "/x/p.schneidi", &d, &error))) return;
    const Clip* a = TimelineOps::findClip(d.timeline, 1);
    const Clip* b = TimelineOps::findClip(d.timeline, 3);
    CHECK(a && b && a->groupId == g && b->groupId == g);
    CHECK_EQ(d.timeline.groupNames.value(g), QString("Intro"));
    // A file edited by hand: a group of one clip, a name without clips, a negative id
    QJsonObject root = QJsonDocument::fromJson(json).object();
    QString text = QString::fromUtf8(QJsonDocument(root).toJson());
    text.replace(QString("\"group\": %1").arg(g), "\"group\": 7"); // the name stays at g: a name without clips
    ProjectData e;
    if (!CHECK(ProjectFile::fromJson(text.toUtf8(), "/x/p.schneidi", &e, &error))) return;
    CHECK(TimelineOps::findClip(e.timeline, 1)->groupId == 7 && TimelineOps::findClip(e.timeline, 3)->groupId == 7);
    CHECK(e.timeline.groupNames.isEmpty());
    QString lone = QString::fromUtf8(QJsonDocument(root).toJson());
    lone.replace(QString("\"group\": %1,").arg(g), "\"group\": -3,");
    ProjectData l;
    if (!CHECK(ProjectFile::fromJson(lone.toUtf8(), "/x/p.schneidi", &l, &error))) return;
    for (int id : {1, 3}) CHECK_EQ(TimelineOps::findClip(l.timeline, id)->groupId, 0);
    CHECK(l.timeline.groupNames.isEmpty());
}

// ---------- CLI ----------

QString g_project;

QJsonObject run(const QString& name, const QJsonObject& raw, QString* error = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (error) *error = e.code + ": " + e.message;
        else std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
        return {};
    }
}

// The edit's answer (notes) with the timeline as `info` shows it afterwards
QJsonObject edit(const QJsonArray& ops, QString* error = nullptr)
{
    QJsonObject r = run("edit", {{"project", g_project}, {"ops", ops}}, error);
    r["timeline"] = run("info", {{"project", g_project}}).value("timeline");
    return r;
}

QJsonObject clipIn(const QJsonObject& r, int id)
{
    for (const QJsonValue& t : std::as_const(r)["timeline"]["tracks"].toArray())
        for (const QJsonValue& c : t["clips"].toArray())
            if (c["id"].toInt() == id) return c.toObject();
    return {};
}

QString notesOf(const QJsonObject& r) { return QString::fromUtf8(QJsonDocument(r.value("notes").toArray()).toJson()); }

void testCli(const QString& dir)
{
    g_project = dir + "/groups.schneidi";
    run("new", {{"project", g_project}, {"width", 320}, {"height", 180}, {"fps", 25}});
    QJsonObject r = edit({QJsonObject{{"op", "title"}, {"text", "A"}, {"at", 0}, {"duration", 50}, {"track", "V1"}},
                          QJsonObject{{"op", "title"}, {"text", "B"}, {"at", 100}, {"duration", 50}, {"track", "V1"}},
                          QJsonObject{{"op", "title"}, {"text", "C"}, {"at", 0}, {"duration", 50}, {"track", "V2"}}});
    QVector<int> ids;
    for (const QJsonValue& t : std::as_const(r)["timeline"]["tracks"].toArray())
        for (const QJsonValue& c : t["clips"].toArray()) ids << c["id"].toInt();
    if (!CHECK_EQ(ids.size(), 3)) return;
    const int a = ids[0], b = ids[1], c = ids[2];
    QString error;
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a}}}}, &error);
    CHECK(error.startsWith("BAD_ARGUMENT"));
    r = edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a, c}}, {"name", "Intro"}}});
    const int g = clipIn(r, a).value("group").toInt();
    CHECK(g > 0 && clipIn(r, c).value("group").toInt() == g && !clipIn(r, b).contains("group"));
    const QJsonArray groups = std::as_const(r)["timeline"]["groups"].toArray();
    CHECK(groups.size() == 1 && groups[0]["id"].toInt() == g && groups[0]["name"].toString() == "Intro"
          && groups[0]["clips"].toArray() == (QJsonArray{std::min(a, c), std::max(a, c)}));
    // move: only the named clip unless group:true (a note says the clip is grouped / which clips went along)
    r = edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 10}}});
    CHECK(clipIn(r, a).value("start").toInt() == 10 && clipIn(r, c).value("start").toInt() == 0);
    CHECK(notesOf(r).contains("group:true"));
    r = edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 190}, {"group", true}}});
    CHECK(clipIn(r, a).value("start").toInt() == 200 && clipIn(r, c).value("start").toInt() == 190);
    CHECK(notesOf(r).contains("groups went along"));
    r = edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{c}}, {"by", 10}}});
    CHECK(clipIn(r, a).value("start").toInt() == 200 && clipIn(r, c).value("start").toInt() == 200);
    // disable: the named clip, or the whole group with group:true
    r = edit({QJsonObject{{"op", "disable"}, {"clips", QJsonArray{c}}}});
    CHECK(clipIn(r, a).value("enabled").toBool(true) && !clipIn(r, c).value("enabled").toBool(true));
    r = edit({QJsonObject{{"op", "disable"}, {"clips", QJsonArray{c}}, {"group", true}}});
    CHECK(!clipIn(r, a).value("enabled").toBool(true) && !clipIn(r, c).value("enabled").toBool(true)
          && !clipIn(r, b).contains("enabled"));
    // copy with group:true: the copies are a group of their own
    r = edit({QJsonObject{{"op", "copy"}, {"clips", QJsonArray{a}}, {"at", 400}, {"group", true}}});
    const QJsonArray after = std::as_const(r)["timeline"]["groups"].toArray();
    CHECK(after.size() == 2 && after[0]["clips"].toArray().size() == 2 && after[1]["clips"].toArray().size() == 2);
    // ungroup by group id, then by clip; nothing left to ungroup = done with a note (F5); a group id that is none,
    // clips and group ids together: refused
    edit({QJsonObject{{"op", "ungroup"}, {"group", 99}}}, &error);
    CHECK(error.startsWith("NOT_FOUND") && error.contains("no such group"));
    error.clear();
    edit({QJsonObject{{"op", "ungroup"}, {"group", g}, {"clips", QJsonArray{a}}}}, &error);
    CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("not both"));
    error.clear();
    r = edit({QJsonObject{{"op", "ungroup"}, {"group", g}}});
    CHECK(!clipIn(r, a).contains("group") && std::as_const(r)["timeline"]["groups"].toArray().size() == 1);
    const int copy = std::as_const(r)["timeline"]["groups"][0]["clips"][0].toInt();
    r = edit({QJsonObject{{"op", "ungroup"}, {"clips", QJsonArray{copy}}}});
    CHECK(!std::as_const(r)["timeline"].toObject().contains("groups"));
    r = edit({QJsonObject{{"op", "ungroup"}, {"clips", QJsonArray{copy}}}}, &error);
    CHECK(error.isEmpty() && notesOf(r).contains("nothing changed"));
    error.clear(); // ungroup takes no `linked` (review 2026-11-26 M4): refused, not ignored
    edit({QJsonObject{{"op", "ungroup"}, {"clips", QJsonArray{copy}}, {"linked", true}}}, &error);
    CHECK(!error.isEmpty() && error.contains("linked"));
    // delete: one grouped clip alone, with group:true the group (also as a ripple delete)
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a, b}}}});
    r = edit({QJsonObject{{"op", "delete"}, {"clips", QJsonArray{b}}}});
    CHECK(!clipIn(r, a).isEmpty() && clipIn(r, b).isEmpty());
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a, c}}}});
    r = edit({QJsonObject{{"op", "delete"}, {"clips", QJsonArray{a}}, {"group", true}, {"ripple", true}}});
    CHECK(clipIn(r, a).isEmpty() && clipIn(r, c).isEmpty());
    CHECK_EQ(clipIn(r, copy).value("start").toInt(), 350); // [200, 250) went on both tracks
    // group: a wrong type is refused like elsewhere (F6), a name longer than the app takes too (F7)
    for (const QJsonValue& v : {QJsonValue("yes"), QJsonValue(QJsonValue::Null), QJsonValue(1)}) {
        error.clear();
        edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{copy}}, {"by", 1}, {"group", v}}}, &error);
        CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("true or false"));
    }
    error.clear();
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{copy, c}}, {"name", QString(Editor::kGroupNameMax + 1, 'n')}}},
         &error);
    CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("at most"));
    // help: both ops are described
    const QJsonObject help = run("help", {{"command", "edit"}, {"op", "group"}});
    CHECK(QString::fromUtf8(QJsonDocument(help).toJson()).contains("cuts the group in two"));
}

// split (review 2026-11-26 S2): with `clip` only that clip (and its partners); group:true cuts the group's clips under
// `at` too, which makes two groups
void testCliSplit(const QString& dir)
{
    g_project = dir + "/split.schneidi";
    run("new", {{"project", g_project}, {"width", 320}, {"height", 180}, {"fps", 25}});
    QJsonObject r = edit({QJsonObject{{"op", "title"}, {"text", "A"}, {"at", 0}, {"duration", 50}, {"track", "V1"}},
                          QJsonObject{{"op", "title"}, {"text", "C"}, {"at", 0}, {"duration", 50}, {"track", "V2"}}});
    const auto clipsOn = [](const QJsonObject& r, int track) {
        return std::as_const(r)["timeline"]["tracks"][track]["clips"].toArray();
    };
    if (!CHECK_EQ(clipsOn(r, 0).size(), 1) || !CHECK_EQ(clipsOn(r, 1).size(), 1)) return;
    const int a = clipsOn(r, 0).at(0).toObject().value("id").toInt();
    const int c = clipsOn(r, 1).at(0).toObject().value("id").toInt();
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a, c}}}});
    r = edit({QJsonObject{{"op", "split"}, {"clip", a}, {"at", 25}}});
    CHECK_EQ(clipsOn(r, 0).size(), 2);
    CHECK_EQ(clipsOn(r, 1).size(), 1); // the group's other clip stays whole
    CHECK(clipIn(r, a).value("group").toInt() > 0 && clipIn(r, c).value("group") == clipIn(r, a).value("group"));
    r = edit({QJsonObject{{"op", "split"}, {"clip", c}, {"at", 10}, {"group", true}}});
    CHECK_EQ(clipsOn(r, 0).size(), 3);
    CHECK_EQ(clipsOn(r, 1).size(), 2);
    CHECK_EQ(std::as_const(r)["timeline"]["groups"].toArray().size(), 2); // before and after the cut
}

// Groups over tracks in the CLI (F3, F7): a group on V1 and V2 moves up one track as a whole (V3 is made), down below
// V1 is refused, so is a locked target track; a group move that overwrites says so; grouping names clips left out
// on a locked track
void testCliTracks(const QString& dir)
{
    g_project = dir + "/tracks.schneidi";
    run("new", {{"project", g_project}, {"width", 320}, {"height", 180}, {"fps", 25}});
    QJsonObject r = edit({QJsonObject{{"op", "title"}, {"text", "A"}, {"at", 0}, {"duration", 50}, {"track", "V1"}},
                          QJsonObject{{"op", "title"}, {"text", "C"}, {"at", 0}, {"duration", 50}, {"track", "V2"}},
                          QJsonObject{{"op", "title"}, {"text", "D"}, {"at", 200}, {"duration", 50}, {"track", "V2"}}});
    const auto idOn = [](const QJsonObject& r, int track, int i) {
        return std::as_const(r)["timeline"]["tracks"][track]["clips"][i]["id"].toInt();
    };
    const int a = idOn(r, 0, 0), c = idOn(r, 1, 0), d = idOn(r, 1, 1);
    edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{a, c}}}});
    QString error;
    edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 0}, {"track_delta", -1}, {"group", true}}}, &error);
    CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("below the first track"));
    error.clear();
    r = edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 0}, {"track_delta", 1}, {"group", true}}}, &error);
    if (!CHECK(error.isEmpty())) return;
    const QJsonArray tracks = std::as_const(r)["timeline"]["tracks"].toArray();
    QHash<int, QString> on; // clip -> track name
    for (const QJsonValue& t : tracks)
        for (const QJsonValue& x : t["clips"].toArray()) on.insert(x["id"].toInt(), t["track"].toString());
    CHECK(on.value(a) == "V2" && on.value(c) == "V3" && on.value(d) == "V2");
    CHECK(!notesOf(r).contains("track_delta"));
    // Further up: its lowest clip is on the last track now - refused with that reason (review 5)
    edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 0}, {"track_delta", 2}, {"group", true}}}, &error);
    CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("past the last track") && error.contains("add_track"));
    error.clear();
    // Back down onto D's time: it overwrites D, and says so
    r = edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 200}, {"track_delta", 0}, {"group", true}}});
    CHECK(notesOf(r).contains("overwrote clips [" + QString::number(d) + "]"));
    // A locked target track: refused, nothing moved
    edit({QJsonObject{{"op", "track"}, {"track", "V1"}, {"lock", true}}});
    edit({QJsonObject{{"op", "move"}, {"clips", QJsonArray{a}}, {"by", 0}, {"track_delta", -1}, {"group", true}}}, &error);
    CHECK(error.startsWith("BAD_ARGUMENT") && error.contains("locked"));
    error.clear();
    // Grouping a clip on a locked track: left out, named
    r = edit({QJsonObject{{"op", "title"}, {"text", "E"}, {"at", 600}, {"duration", 50}, {"track", "V2"}}});
    edit({QJsonObject{{"op", "track"}, {"track", "V1"}, {"lock", false}}});
    r = edit({QJsonObject{{"op", "title"}, {"text", "F"}, {"at", 600}, {"duration", 50}, {"track", "V1"}}});
    int e = 0, fId = 0;
    for (const QJsonValue& t : std::as_const(r)["timeline"]["tracks"].toArray())
        for (const QJsonValue& x : t["clips"].toArray())
            if (x["start"].toInt() == 600) (t["track"].toString() == "V1" ? fId : e) = x["id"].toInt();
    if (!CHECK(e && fId)) return;
    edit({QJsonObject{{"op", "track"}, {"track", "V1"}, {"lock", true}}});
    r = edit({QJsonObject{{"op", "group"}, {"clips", QJsonArray{e, fId, a}}}});
    if (!CHECK(notesOf(r).contains("locked tracks and were left out")))
        std::printf("       notes %s\n", qPrintable(notesOf(r)));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("groups");
    testGroupUngroup();
    testSplit();
    testNames();
    testLockedMembers();
    testInsertKeepsGroup();
    testPasteDelete();
    testRippleMagnetic();
    testFollowGroups();
    testFollowReview();
    testNoEmptyStep();
    testSplitNames();
    testCompound();
    testRoomTone();
    testCopiesNoGroup();
    testFile();
    QTemporaryDir dir;
    testCli(dir.path());
    testCliSplit(dir.path());
    testCliTracks(dir.path());
    return Check::result();
}
