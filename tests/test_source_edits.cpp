// SPDX-License-Identifier: AGPL-3.0-only
// Test of the source edits like DaVinci (F9 Insert, F10 Overwrite, F11 Replace, F12 Place on Top,
// Ripple Overwrite, Append), source in/out in the project file, and CLI ops place_on_top/ripple_overwrite/replace
// including error paths and preserved marks - without UI
#include "cli/Commands.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include "check.h"
#include "timeline_guard.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <cmath>
#include <tuple>

using SE = Editor::SourceEditMode;
using Check::dump;

// Comparison with names (output only on deviation)
static void check(const char* name, const QString& got, const QString& want)
{
    Check::report(got == want, name, __FILE__, __LINE__, QString("ist: %1\n       erwartet: %2").arg(got, want));
}

struct Fixture {
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed{&p, &sel};
    Fixture()
    {
        p.addMedia({"/x/a.mp4", "a.mp4", 100, true, true, false});
        p.addMedia({"/x/b.mp4", "b.mp4", 50, true, true, false});
        p.addMedia({"/x/m.wav", "m.wav", 30, false, true, false});
        p.edit("setup", [&](Timeline& tl) {
            Clip v; v.id = p.newClipId(); v.mediaPath = "/x/a.mp4"; v.start = 0; v.in = 0; v.out = 99; v.linkId = p.newLinkId();
            Clip a = v; a.id = p.newClipId();
            tl.video[0].clips << v;
            tl.audio[0].clips << a;
        });
    }
};

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("source-edits");
    {
        Fixture f;
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        const int end = f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 40);
        check("Insert", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: a[0-40|0-39] b[40-60|10-29] a[60-120|40-99]  V2:  A1: a[0-40|0-39] b[40-60|10-29] a[60-120|40-99]  A2: end=60");
        // linked: V1-b and A1-b same linkId, right parts of a likewise
        const Timeline& tl = f.p.timeline();
        const bool linked = tl.video[0].clips[1].linkId && tl.video[0].clips[1].linkId == tl.audio[0].clips[1].linkId
                            && tl.video[0].clips[2].linkId == tl.audio[0].clips[2].linkId
                            && tl.video[0].clips[2].linkId != tl.video[0].clips[0].linkId;
        check("Insert verknüpft", linked ? "ja" : "nein", "ja");
        f.p.undoStack()->undo();
        check("Insert Undo", dump(f.p.timeline()), "V1: a[0-100|0-99]  V2:  A1: a[0-100|0-99]  A2:");
    }
    {
        Fixture f;
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        const int end = f.ed.sourceEdit(SE::Overwrite, "/x/b.mp4", 0, 40);
        check("Overwrite", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: a[0-40|0-39] b[40-60|10-29] a[60-100|60-99]  V2:  A1: a[0-40|0-39] b[40-60|10-29] a[60-100|60-99]  A2: end=60");
    }
    {
        Fixture f; // timeline in+out limits the length, marks are consumed
        f.ed.setMarkIn(10);
        f.ed.setMarkOut(14);
        const int end = f.ed.sourceEdit(SE::Overwrite, "/x/b.mp4", 0, 70);
        check("Overwrite In/Out", dump(f.p.timeline()) + QString(" end=%1 marks=%2/%3").arg(end)
                  .arg(f.p.timeline().markIn).arg(f.p.timeline().markOut),
              "V1: a[0-10|0-9] b[10-15|0-4] a[15-100|15-99]  V2:  A1: a[0-10|0-9] b[10-15|0-4] a[15-100|15-99]  A2: end=15 marks=-1/-1");
    }
    {
        Fixture f; // timeline out only: backwards
        f.ed.setMarkOut(30);
        f.ed.setSourceMarkIn("/x/b.mp4", 5);
        f.ed.setSourceMarkOut("/x/b.mp4", 14);
        const int end = f.ed.sourceEdit(SE::Overwrite, "/x/b.mp4", 0, 70);
        check("Overwrite nur Out", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: a[0-21|0-20] b[21-31|5-14] a[31-100|31-99]  V2:  A1: a[0-21|0-20] b[21-31|5-14] a[31-100|31-99]  A2: end=31");
    }
    {
        Fixture f; // Replace: source playhead 30 coincides with timeline playhead 20
        const int end = f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 30, 20);
        check("Replace zu wenig Material", QString::number(end), "-1");
        f.ed.bladeAt(1, 30); // a 0..30 | 30..100
        const int end2 = f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 30, 20);
        check("Replace", dump(f.p.timeline()) + QString(" end=%1").arg(end2),
              "V1: b[0-30|10-39] a[30-100|30-99]  V2:  A1: b[0-30|10-39] a[30-100|30-99]  A2: end=20");
    }
    {
        Fixture f;
        const int end = f.ed.sourceEdit(SE::PlaceOnTop, "/x/b.mp4", 0, 20);
        check("Place on Top", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: a[0-100|0-99]  V2: b[20-70|0-49]  A1: a[0-100|0-99]  A2: b[20-70|0-49] end=70");
    }
    {
        Fixture f; // Ripple Overwrite: replace a (100) with b range (20), clip behind it moves up
        f.ed.sourceEdit(SE::AppendAtEnd, "/x/m.wav", 0, 0); // m.wav on A1 at 100..130
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        const int end = f.ed.sourceEdit(SE::RippleOverwrite, "/x/b.mp4", 0, 50);
        check("Ripple Overwrite", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: b[0-20|10-29]  V2:  A1: b[0-20|10-29] m[20-50|0-29]  A2: end=20");
    }
    {
        // Insert between a picture and its sound (the sound of an L-cut lies after the insert point, the picture
        // before it): picture and sound would come apart - refused like a ripple, nothing changes, no undo step
        Fixture f;
        f.p.edit("x", [&](Timeline& tl) {
            tl.video[0].clips[0].out = 39;                                // picture [0,40)
            tl.audio[0].clips[0].start = tl.audio[0].clips[0].in = 60;    // its sound [60,70), same place in the file
            tl.audio[0].clips[0].out = 69;
        });
        f.ed.takeNotice();
        const Timeline was = f.p.timeline();
        const int undo = f.p.undoStack()->index();
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        const int end = f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 50);
        check("Insert dazwischen", dump(f.p.timeline()), dump(was));
        Check::report(f.p.undoStack()->index() == undo && end == 50, "Insert dazwischen: kein Schritt", __FILE__, __LINE__);
        const Editor::Notice n = f.ed.takeNotice();
        Check::report(n.refused && !n.text.isEmpty(), "Insert dazwischen: Meldung", __FILE__, __LINE__, n.text);
        // No clip lies across anything here: the reason says the pair would move by different amounts
        Check::report(!n.text.contains("Schnittstelle") && !n.text.contains("nachgerückt"), "Insert dazwischen: Grund",
                      __FILE__, __LINE__, n.text);
        // After both: as before
        f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 80);
        Check::report(f.p.undoStack()->index() == undo + 1 && !f.ed.takeNotice().refused, "Insert danach", __FILE__,
                      __LINE__);
    }
    {
        // A recorder's sound (another file) linked to the picture, starting after the insert point: it goes with the
        // right piece and moves with it - no refusal
        Fixture f;
        f.p.addMedia({"/x/r.wav", "r.wav", 200, false, true, false});
        f.guard_p.allowSlip({2}); // made a recorder's sound
        f.p.edit("x", [&](Timeline& tl) {
            Clip r = tl.audio[0].clips[0];
            r.mediaPath = "/x/r.wav";
            r.start = 20;
            r.in = 0;
            r.out = 79;
            tl.audio[0].clips[0] = r;
        });
        f.ed.takeNotice();
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 10);
        const Editor::Notice n = f.ed.takeNotice();
        Check::report(!n.refused, "Insert vor dem Recorder-Ton: nicht abgelehnt", __FILE__, __LINE__, n.text);
        const Timeline& tl = f.p.timeline();
        const Clip* rec = nullptr;
        for (const Clip& c : tl.audio[0].clips)
            if (c.mediaPath == "/x/r.wav") rec = &c;
        Check::report(rec && rec->start == 40 && tl.video[0].clips.size() == 3 && rec->linkId == tl.video[0].clips[2].linkId,
                      "Insert vor dem Recorder-Ton: mit dem rechten Stück", __FILE__, __LINE__, dump(tl));
    }
    {
        Fixture f; // Insert audio only
        const int end = f.ed.sourceEdit(SE::Insert, "/x/m.wav", 0, 50);
        check("Insert Ton", dump(f.p.timeline()) + QString(" end=%1").arg(end),
              "V1: a[0-50|0-49] a[80-130|50-99]  V2:  A1: a[0-50|0-49] m[50-80|0-29] a[80-130|50-99]  A2: end=80");
    }
    {
        Fixture f; // Save/load of the source in/out
        f.ed.setSourceMarkIn("/x/b.mp4", 7);
        f.ed.setSourceMarkOut("/x/b.mp4", 3); // before in -> in is dropped
        ProjectData d;
        const QString ok0 = QString("%1/%2").arg(f.p.mediaInfo("/x/b.mp4")->markIn).arg(f.p.mediaInfo("/x/b.mp4")->markOut);
        check("Out vor In", ok0, "-1/3");
        f.ed.setSourceMarkIn("/x/b.mp4", 2);
        ProjectFile::fromJson(ProjectFile::toJson(f.p.data(), "/x/p.schneidi"), "/x/p.schneidi", &d, nullptr);
        QString got;
        for (const MediaInfo& m : d.media) got += QString("%1:%2/%3 ").arg(m.name).arg(m.markIn).arg(m.markOut);
        check("Speichern/Laden", got.trimmed(), "a.mp4:-1/-1 b.mp4:2/3 m.wav:-1/-1");
    }
    {   // Insert moves all unlocked tracks along (like DaVinci), locked ones stay
        Fixture f;
        f.p.edit("m", [&](Timeline& tl) {
            TimelineOps::ensureTracks(tl, TrackKind::Audio, 2);
            Clip m; m.id = f.p.newClipId(); m.mediaPath = "/x/m.wav"; m.start = 70; m.in = 0; m.out = 29;
            tl.audio[1].clips << m;
        });
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 40);
        check("Insert alle Spuren", dump(f.p.timeline()),
              "V1: a[0-40|0-39] b[40-60|10-29] a[60-120|40-99]  V2:  A1: a[0-40|0-39] b[40-60|10-29] a[60-120|40-99]  A2: m[90-120|0-29]");
        f.p.undoStack()->undo();
        f.ed.toggleTrackLock({TrackKind::Audio, 0});
        f.ed.sourceEdit(SE::Insert, "/x/b.mp4", 0, 40);
        check("Insert A1 gesperrt", dump(f.p.timeline()),
              "V1: a[0-40|0-39] b[40-60|10-29] a[60-120|40-99]  V2:  A1: a[0-100|0-99]  A2: m[90-120|0-29]");
        f.ed.toggleTrackLock({TrackKind::Video, 0});
        const int r = f.ed.sourceEdit(SE::Overwrite, "/x/b.mp4", 0, 0);
        check("Beide gesperrt -> nichts", QString::number(r), "-1");
    }
    {
        // Fit to Fill (Shift+F11): 20 source frames (10..29) onto 40 timeline frames (40..79) = 50 %, overwrites,
        // in/out in the converted material, marks consumed
        Fixture f;
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        f.ed.setMarkIn(40);
        f.ed.setMarkOut(79);
        const int end = f.ed.sourceEdit(SE::FitToFill, "/x/b.mp4", 0, 0);
        CHECK_EQ(end, 80);
        const Timeline& tl = f.p.timeline();
        check("FitToFill", dump(tl), "V1: a[0-40|0-39] b[40-80|20-59] a[80-100|80-99]  V2:  A1: a[0-40|0-39] b[40-80|20-59] a[80-100|80-99]  A2:");
        for (const Track* t : {&tl.video[0], &tl.audio[0]})
            CHECK(std::abs(t->clips[1].speed - 0.5) < 1e-9);
        CHECK(tl.markIn < 0 && tl.markOut < 0);
        f.p.undoStack()->undo();
        CHECK_EQ(f.p.timeline().markIn, 40); // one undo step, marks are back
    }
    {
        // Faster: 40 source frames onto 10 = 400 %; without timeline out or with too little material nothing
        Fixture f;
        f.ed.setSourceMarkIn("/x/b.mp4", 0);
        f.ed.setSourceMarkOut("/x/b.mp4", 39);
        f.ed.setMarkIn(0);
        CHECK_EQ(f.ed.sourceEdit(SE::FitToFill, "/x/b.mp4", 0, 0), -1);
        f.ed.setMarkOut(9);
        CHECK_EQ(f.ed.sourceEdit(SE::FitToFill, "/x/b.mp4", 0, 0), 10);
        const Clip& c = f.p.timeline().video[0].clips[0];
        CHECK(std::abs(c.speed - 4.0) < 1e-9);
        CHECK_EQ(c.in, 0);
        CHECK_EQ(c.length(), 10);
    }
    // Review 2026-11-25 (F4): a speed beyond 0.01..100 is clamped (the project file allows no more): the timeline range is
    // filled at the closest speed from the source in on; saving and loading keeps the clip as it was cut
    for (const auto& [mark, tIn, tOut, want] : {std::tuple{35999, 200, 319, Retime::kMaxSpeed}, // 300x: 100x
                                                std::tuple{1, 0, 999, Retime::kMinSpeed}}) {  // 0.002x: 0.01x
        Fixture f;
        f.p.addMedia({"/x/long.mp4", "long.mp4", 36000, true, true, false});
        f.ed.setSourceMarkIn("/x/long.mp4", 0);
        f.ed.setSourceMarkOut("/x/long.mp4", mark);
        f.ed.setMarkIn(tIn);
        f.ed.setMarkOut(tOut);
        CHECK_EQ(f.ed.sourceEdit(SE::FitToFill, "/x/long.mp4", 0, 0), tOut + 1);
        const Clip* c = nullptr;
        for (const Clip& x : f.p.timeline().video[0].clips)
            if (x.mediaPath == "/x/long.mp4") c = &x;
        if (!CHECK(c)) continue;
        CHECK_EQ(c->speed, want);
        CHECK_EQ(c->start, tIn);
        CHECK_EQ(c->length(), tOut - tIn + 1);
        CHECK_EQ(c->in, 0);
        ProjectData d;
        CHECK(ProjectFile::fromJson(ProjectFile::toJson(f.p.data(), "/x/p.schneidi"), "/x/p.schneidi", &d, nullptr));
        const Clip* back = TimelineOps::findClip(d.timeline, c->id);
        if (CHECK(back)) CHECK(back->speed == c->speed && back->in == c->in && back->out == c->out);
    }
    for (SE mode : {SE::Overwrite, SE::Insert}) {
        Fixture f; // directly behind a clip with fade out to black: the fade out stays (like DaVinci)
        f.p.edit("fade", [](Timeline& tl) { tl.video[0].clips[0].transOut = tl.audio[0].clips[0].transOut = 10; });
        f.ed.sourceEdit(mode, "/x/b.mp4", 0, 100);
        const Timeline& tl = f.p.timeline();
        check("Ausblenden bleibt neben neuem Clip", QString("%1/%2").arg(tl.video[0].clips[0].transOut).arg(tl.audio[0].clips[0].transOut),
              "10/10");
    }

    // --- Replace edge cases: empty space, source markIn as anchor, insufficient head/tail, partner track on V2/A2
    {
        Fixture f;
        f.ed.bladeAt(1, 30); // a[0-30] | a[30-100]
        const int undo0 = f.p.undoStack()->index();
        const QString before = dump(f.p.timeline());
        // Playhead on empty space past the end -> -1, nothing changes, no undo step
        CHECK_EQ(f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 10, 120), -1);
        CHECK_EQ(dump(f.p.timeline()), before);
        CHECK_EQ(f.p.undoStack()->index(), undo0);
        // Too little material before anchor (anchor 5 < playhead-start 20) or after (anchor 45 + 10 > 49)
        CHECK_EQ(f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 5, 20), -1);
        CHECK_EQ(f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 45, 20), -1);
        CHECK_EQ(f.p.undoStack()->index(), undo0);
        // Source markIn overrides srcPos as anchor: sIn = 25 - (20 - 0) = 5, len = 30 -> [5..34]
        f.ed.setSourceMarkIn("/x/b.mp4", 25);
        const int end = f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 0, 20);
        CHECK_EQ(end, 20);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: b[0-30|5-34] a[30-100|30-99]  V2:  A1: b[0-30|5-34] a[30-100|30-99]  A2:"));
        CHECK_EQ(f.p.undoStack()->index(), undo0 + 1);
        const Timeline& tl = f.p.timeline();
        CHECK(tl.video[0].clips[0].linkId != 0 && tl.video[0].clips[0].linkId == tl.audio[0].clips[0].linkId);
        f.p.undoStack()->undo();
        CHECK_EQ(dump(f.p.timeline()), before);
    }
    {
        // Replace on V2 with linked audio on A2 (partnerTracks picks the clip's own tracks)
        Fixture f;
        f.p.edit("v2", [&](Timeline& tl) {
            Clip v; v.id = f.p.newClipId(); v.mediaPath = "/x/a.mp4"; v.start = 10; v.in = 0; v.out = 19; v.linkId = f.p.newLinkId();
            Clip a = v; a.id = f.p.newClipId();
            tl.video[1].clips << v;
            tl.audio[1].clips << a;
        });
        f.ed.setTargetTracks(1, 0);
        const int undo0 = f.p.undoStack()->index();
        CHECK_EQ(f.ed.sourceEdit(SE::Replace, "/x/b.mp4", 15, 15), 15);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: a[0-100|0-99]  V2: b[10-30|10-29]  A1: a[0-100|0-99]  A2: b[10-30|10-29]"));
        CHECK_EQ(f.p.undoStack()->index(), undo0 + 1);
        f.p.undoStack()->undo();
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: a[0-100|0-99]  V2: a[10-30|0-19]  A1: a[0-100|0-99]  A2: a[10-30|0-19]"));
    }

    // --- PlaceOnTop edge cases: free V1, occupied V1+V2 -> V3, locked V2 skipped, timeline In/Out consumed + undo
    {
        Fixture f;
        // Free range on V1 (after frame 100): stays on V1/A1
        CHECK_EQ(f.ed.sourceEdit(SE::PlaceOnTop, "/x/b.mp4", 0, 110), 160);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: a[0-100|0-99] b[110-160|0-49]  V2:  A1: a[0-100|0-99] b[110-160|0-49]  A2:"));
        f.p.undoStack()->undo();
        // V2 locked, V1 occupied -> skips locked V2 and creates V3
        f.ed.toggleTrackLock({TrackKind::Video, 1});
        CHECK_EQ(f.ed.sourceEdit(SE::PlaceOnTop, "/x/b.mp4", 0, 10), 60);
        CHECK_EQ(f.p.timeline().video.size(), 3);
        CHECK(f.p.timeline().video[1].clips.isEmpty());
        CHECK_EQ(f.p.timeline().video[2].clips.size(), 1);
        CHECK_EQ(f.p.timeline().video[2].clips[0].start, 10);
        CHECK_EQ(f.p.timeline().audio[1].clips.size(), 1);
        f.p.undoStack()->undo();
        f.ed.toggleTrackLock({TrackKind::Video, 1});
        // Timeline In/Out limits length and is consumed; one undo step restores marks and removes clip
        f.ed.setMarkIn(20);
        f.ed.setMarkOut(34);
        const int undo0 = f.p.undoStack()->index();
        CHECK_EQ(f.ed.sourceEdit(SE::PlaceOnTop, "/x/b.mp4", 0, 80), 35);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: a[0-100|0-99]  V2: b[20-35|0-14]  A1: a[0-100|0-99]  A2: b[20-35|0-14]"));
        CHECK(f.p.timeline().markIn < 0 && f.p.timeline().markOut < 0);
        CHECK_EQ(f.p.undoStack()->index(), undo0 + 1);
        f.p.undoStack()->undo();
        CHECK_EQ(f.p.timeline().markIn, 20);
        CHECK_EQ(f.p.timeline().markOut, 34);
        CHECK(f.p.timeline().video[1].clips.isEmpty());
    }

    // --- RippleOverwrite: source longer and shorter than target clip, other tracks + subtitles follow, one undo step
    {
        Fixture f;
        f.ed.bladeAt(1, 30); // a[0-30] | a[30-100] on V1 & A1
        f.p.edit("extra", [&](Timeline& tl) {
            Clip ov; ov.id = f.p.newClipId(); ov.mediaPath = "/x/b.mp4"; ov.start = 50; ov.in = 0; ov.out = 19;
            tl.video[1].clips << ov;
            SubtitleTrack st;
            st.cues << SubtitleCue{f.p.newClipId(), 40, 60, "later"};
            tl.subtitles << st;
        });
        const QString before = dump(f.p.timeline());
        const int undo0 = f.p.undoStack()->index();
        // Empty space -> -1, no undo step
        CHECK_EQ(f.ed.sourceEdit(SE::RippleOverwrite, "/x/b.mp4", 0, 120), -1);
        CHECK_EQ(f.p.undoStack()->index(), undo0);
        // Longer source: b (50 frames) replaces a (30 frames) -> +20 ripple on trailing clips, V2, subtitles
        CHECK_EQ(f.ed.sourceEdit(SE::RippleOverwrite, "/x/b.mp4", 0, 10), 50);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: b[0-50|0-49] a[50-120|30-99]  V2: b[70-90|0-19]  A1: b[0-50|0-49] a[50-120|30-99]  A2:"));
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].start, 60);
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].end, 80);
        CHECK(f.p.timeline().video[0].clips[0].linkId != 0
              && f.p.timeline().video[0].clips[0].linkId == f.p.timeline().audio[0].clips[0].linkId);
        CHECK_EQ(f.p.undoStack()->index(), undo0 + 1);
        f.p.undoStack()->undo();
        CHECK_EQ(dump(f.p.timeline()), before);
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].start, 40);
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].end, 60);
        // Shorter source: b[10..19] (10 frames) replaces a (30 frames) -> -20 ripple
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 19);
        const int undo1 = f.p.undoStack()->index();
        CHECK_EQ(f.ed.sourceEdit(SE::RippleOverwrite, "/x/b.mp4", 0, 15), 10);
        CHECK_EQ(dump(f.p.timeline()),
                 QString("V1: b[0-10|10-19] a[10-80|30-99]  V2: b[30-50|0-19]  A1: b[0-10|10-19] a[10-80|30-99]  A2:"));
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].start, 20);
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].end, 40);
        CHECK(f.p.timeline().video[0].clips[0].linkId != 0
              && f.p.timeline().video[0].clips[0].linkId == f.p.timeline().audio[0].clips[0].linkId);
        CHECK_EQ(f.p.undoStack()->index(), undo1 + 1);
        f.p.undoStack()->undo();
        CHECK_EQ(dump(f.p.timeline()), before);
        CHECK_EQ(f.p.timeline().subtitles[0].cues[0].start, 40);
    }

    // --- CLI ops place_on_top, ripple_overwrite, replace + error path ("need a clip under `at`") & preserved marks
    {
        QTemporaryDir tmp;
        if (CHECK(tmp.isValid())) {
            const QString projPath = tmp.filePath("src_edits.schneidi");
            const QString aPath = Check::absPath("/x/a.mp4");
            const QString bPath = Check::absPath("/x/b.mp4");
            ProjectData d;
            d.format = ProjectFormat{1920, 1080, {25, 1}};
            MediaInfo ma{aPath, "a.mp4", 100, true, true, false};
            MediaInfo mb{bPath, "b.mp4", 50, true, true, false};
            mb.markIn = 7;
            mb.markOut = 21;
            d.media = {ma, mb};
            TimelineOps::ensureTracks(d.timeline, TrackKind::Video, 2);
            TimelineOps::ensureTracks(d.timeline, TrackKind::Audio, 2);
            Clip v1; v1.id = 1; v1.mediaPath = aPath; v1.start = 0; v1.in = 0; v1.out = 29; v1.linkId = 1;
            Clip a1 = v1; a1.id = 2;
            Clip v2; v2.id = 3; v2.mediaPath = aPath; v2.start = 30; v2.in = 30; v2.out = 99; v2.linkId = 2;
            Clip a2 = v2; a2.id = 4;
            d.timeline.video[0].clips << v1 << v2;
            d.timeline.audio[0].clips << a1 << a2;
            SubtitleTrack st;
            st.cues << SubtitleCue{5, 40, 60, "cue"};
            d.timeline.subtitles << st;
            d.timeline.markIn = 4;
            d.timeline.markOut = 18;
            d.lastClipId = 5;
            d.lastLinkId = 2;
            QString err;
            CHECK(ProjectFile::save(d, projPath, &err));

            const auto runEdit = [&](const QString& ops) {
                const Cli::Command* cmd = Cli::find("edit");
                Cli::Context ctx;
                return cmd->run(Cli::normalize(*cmd, {{"project", projPath}, {"ops", ops}, {"full", true}}), ctx);
            };
            const auto failEdit = [&](const QString& ops, QString* msgOut) -> QString {
                try {
                    const Cli::Command* cmd = Cli::find("edit");
                    Cli::Context ctx;
                    cmd->run(Cli::normalize(*cmd, {{"project", projPath}, {"ops", ops}}), ctx);
                } catch (const Cli::Error& e) {
                    if (msgOut) *msgOut = e.message;
                    return e.code;
                }
                return "none";
            };
            const auto load = [&] {
                ProjectData out;
                QString e;
                CHECK(ProjectFile::load(projPath, &out, &e));
                return out;
            };

            // place_on_top: puts b[10-30|5-24] on V2/A2 (first free track above V1/A1), preserves timeline & media marks
            runEdit(QString(R"([{"op":"place_on_top","media":"%1","at":10,"in":5,"out":25}])").arg(bPath));
            ProjectData after = load();
            CHECK_EQ(dump(after.timeline),
                     QString("V1: a[0-30|0-29] a[30-100|30-99]  V2: b[10-30|5-24]  A1: a[0-30|0-29] a[30-100|30-99]  A2: b[10-30|5-24]"));
            CHECK_EQ(after.timeline.markIn, 4);
            CHECK_EQ(after.timeline.markOut, 18);
            CHECK_EQ(after.media[1].markIn, 7);
            CHECK_EQ(after.media[1].markOut, 21);

            // ripple_overwrite with longer source (50 > 30 -> +20): trailing clip & subtitle shift right; marks stay
            runEdit(QString(R"([{"op":"ripple_overwrite","media":"%1","at":10,"in":0,"out":50}])").arg(bPath));
            after = load();
            CHECK_EQ(dump(after.timeline),
                     QString("V1: b[0-50|0-49] a[50-120|30-99]  V2: b[10-30|5-24]  A1: b[0-50|0-49] a[50-120|30-99]  A2: b[10-30|5-24]"));
            CHECK_EQ(after.timeline.subtitles[0].cues[0].start, 60);
            CHECK_EQ(after.timeline.subtitles[0].cues[0].end, 80);
            CHECK_EQ(after.timeline.markIn, 4);
            CHECK_EQ(after.timeline.markOut, 18);
            CHECK_EQ(after.media[1].markIn, 7);
            CHECK_EQ(after.media[1].markOut, 21);

            // ripple_overwrite with shorter source (15 < 50 -> -35): trailing clip & subtitle shift left
            runEdit(QString(R"([{"op":"ripple_overwrite","media":"%1","at":10,"in":10,"out":25}])").arg(bPath));
            after = load();
            CHECK_EQ(dump(after.timeline),
                     QString("V1: b[0-15|10-24] a[15-85|30-99]  V2: b[10-30|5-24]  A1: b[0-15|10-24] a[15-85|30-99]  A2: b[10-30|5-24]"));
            CHECK_EQ(after.timeline.subtitles[0].cues[0].start, 25);
            CHECK_EQ(after.timeline.subtitles[0].cues[0].end, 45);
            CHECK_EQ(after.timeline.markIn, 4);
            CHECK_EQ(after.timeline.markOut, 18);

            // Error path: at on empty space / empty track -> FAILED ("need a clip under `at`"), marks & timeline intact
            const QString snap = dump(after.timeline);
            QString msg;
            CHECK_EQ(failEdit(QString(R"([{"op":"ripple_overwrite","media":"%1","at":200,"in":0,"out":10}])").arg(bPath), &msg),
                     QString("FAILED"));
            CHECK(msg.contains("need a clip under"));
            CHECK_EQ(failEdit(QString(R"([{"op":"replace","media":"%1","at":5,"track":"V2","in":10,"out":30}])").arg(bPath), &msg),
                     QString("FAILED"));
            CHECK(msg.contains("need a clip under"));
            after = load();
            CHECK_EQ(dump(after.timeline), snap);
            CHECK_EQ(after.timeline.markIn, 4);
            CHECK_EQ(after.timeline.markOut, 18);
            CHECK_EQ(after.media[1].markIn, 7);
            CHECK_EQ(after.media[1].markOut, 21);
        }
    }
    return Check::result();
}
