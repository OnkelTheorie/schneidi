// SPDX-License-Identifier: AGPL-3.0-only
// Ctrl+V overwrites nothing: without room on its own track a copied clip goes to the next free one (sound: below,
// picture: above), a new track when there is none. The CLI op `copy` still overwrites (Editor::paste without the flag).
#include "check.h"

#include "core/Editor.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>

namespace {

struct Fixture {
    Project project;
    Selection sel;
    Editor ed{&project, &sel};

    Fixture(int video, int audio)
    {
        project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 5000, true, true, false});
        Timeline tl;
        tl.video.resize(video);
        tl.audio.resize(audio);
        for (Track& t : tl.audio) t.kind = TrackKind::Audio;
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, 100, 100});
    }
    // A clip of `length` frames at `start`
    int put(TrackKind kind, int track, int start, int length, int link = 0)
    {
        Clip c;
        c.id = project.newClipId();
        c.mediaPath = "/x/a.mp4";
        c.start = start;
        c.out = length - 1;
        c.linkId = link;
        project.edit("put", [&](Timeline& tl) { tl.tracks(kind)[track].clips << c; });
        return c.id;
    }
    void copy(const QSet<int>& ids)
    {
        sel.set(ids);
        ed.copySelection();
    }
    const Timeline& tl() const { return project.timeline(); }
};

void sound()
{
    Fixture f(1, 2);
    const int song = f.put(TrackKind::Audio, 0, 0, 100);
    f.copy({song});
    // Room on its own track: there
    f.ed.paste(200, true);
    CHECK(f.tl().audio[0].clips.size() == 2 && f.tl().audio[1].clips.isEmpty());
    // Right behind a clip is room too
    f.ed.paste(100, true);
    CHECK(f.tl().audio[0].clips.size() == 3);
    // No room: the track below, nothing cut
    f.ed.paste(50, true);
    CHECK(f.tl().audio[0].clips.size() == 3 && f.tl().audio[0].clips[0].length() == 100);
    CHECK(f.tl().audio[1].clips.size() == 1 && f.tl().audio[1].clips[0].start == 50);
    CHECK(f.sel.ids() == QSet<int>{f.tl().audio[1].clips.value(0).id});
    // That one is full as well: a new track, one undo step
    f.ed.paste(60, true);
    if (CHECK(f.tl().audio.size() == 3)) CHECK(f.tl().audio[2].clips.size() == 1);
    f.project.undoStack()->undo();
    CHECK(f.tl().audio.size() == 2);
    // Without the flag (CLI op copy) as before
    f.ed.paste(50);
    CHECK(f.tl().audio.size() == 2 && f.tl().audio[0].clips[0].length() == 50);
}

// Never onto a locked track, nor onto a muted one (the pasted sound would be silent)
void skipsLockedAndMuted()
{
    Fixture f(1, 4);
    const int song = f.put(TrackKind::Audio, 0, 0, 100);
    f.project.edit("tracks", [](Timeline& tl) {
        tl.audio[1].locked = true;
        tl.audio[2].muted = true;
    });
    f.copy({song});
    f.ed.paste(50, true);
    CHECK(f.tl().audio[1].clips.isEmpty() && f.tl().audio[2].clips.isEmpty() && f.tl().audio[3].clips.size() == 1);
}

// While a track is soloed only soloed tracks are heard: a copy from it goes to such a one, a new track gets the solo too
void solo()
{
    Fixture f(1, 2);
    const int song = f.put(TrackKind::Audio, 0, 0, 100);
    f.project.edit("solo", [](Timeline& tl) { tl.audio[0].solo = true; });
    f.copy({song});
    f.ed.paste(50, true);
    CHECK(f.tl().audio[1].clips.isEmpty());
    if (CHECK(f.tl().audio.size() == 3)) CHECK(f.tl().audio[2].clips.size() == 1 && f.tl().audio[2].solo);
}

// Two tracks at once: both keep a track of their own, the one with room stays
void severalTracks()
{
    Fixture f(1, 2);
    const int a = f.put(TrackKind::Audio, 0, 0, 100), b = f.put(TrackKind::Audio, 1, 0, 100);
    f.put(TrackKind::Audio, 0, 300, 100);
    f.copy({a, b});
    f.ed.paste(300, true);
    CHECK(f.tl().audio[0].clips.size() == 2 && f.tl().audio[1].clips.size() == 2);
    if (CHECK(f.tl().audio.size() == 3)) CHECK(f.tl().audio[2].clips.size() == 1);
}

// Picture: one up, two layers keep their order; the linked sound finds its own place
void picture()
{
    Fixture f(2, 1);
    const int low = f.put(TrackKind::Video, 0, 0, 100, 1), high = f.put(TrackKind::Video, 1, 0, 50);
    const int sound = f.put(TrackKind::Audio, 0, 0, 100, 1);
    f.put(TrackKind::Video, 0, 200, 100); // under the copy: only V1 is taken there
    f.copy({low, high, sound});
    f.ed.paste(200, true);
    if (!CHECK(f.tl().video.size() == 3)) return;
    CHECK(f.tl().video[0].clips.size() == 2 && f.tl().video[1].clips.size() == 2 && f.tl().video[2].clips.size() == 1);
    CHECK(f.tl().video[2].clips.value(0).length() == 50); // the upper layer is still the upper one
    CHECK(f.tl().audio.size() == 1 && f.tl().audio[0].clips.size() == 2);
    CHECK(f.tl().video[1].clips.last().linkId && f.tl().video[1].clips.last().linkId == f.tl().audio[0].clips.last().linkId);
}

// The magnetic main track makes room itself: the copy stays on V1
void magnetic()
{
    Fixture f(1, 1);
    const int a = f.put(TrackKind::Video, 0, 0, 100);
    f.put(TrackKind::Video, 0, 100, 100);
    f.ed.setMagneticMain(true);
    f.copy({a});
    f.ed.paste(100, true);
    CHECK(f.tl().video.size() == 1 && f.tl().video[0].clips.size() == 3);
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    sound();
    skipsLockedAndMuted();
    solo();
    severalTracks();
    picture();
    magnetic();
    return Check::result();
}
