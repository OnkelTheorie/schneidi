// SPDX-License-Identifier: AGPL-3.0-only
// Test TimelineOps basic cases (pure functions on the model): overwriting (placeClip/clearRange), splitting,
// ripple delete, insert gap, trimming (normal, trimToPlayhead, and trim mode ripple/roll/slip/slide), moving,
// effective transitions at edges, fade/transition curves
#include "check.h"
#include "timeline_guard.h"

#include "core/Editor.h"
#include "core/GradeWindows.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>
#include <QUndoStack>
#include <random>

using namespace TimelineOps;
using Check::dump;

namespace {

// Clip from file name (path /x/<name>.mp4), position [start, start+len), source from in
Clip mk(int id, const char* name, int start, int len, int in = 0, int link = 0)
{
    Clip c;
    c.id = id;
    c.mediaPath = QString("/x/%1.mp4").arg(name);
    c.start = start;
    c.in = in;
    c.out = in + len - 1;
    c.linkId = link;
    return c;
}

Timeline tracks(int video, int audio)
{
    Timeline tl;
    ensureTracks(tl, TrackKind::Video, video);
    ensureTracks(tl, TrackKind::Audio, audio);
    return tl;
}

// All files are 200 frames long, titles unlimited
const SourceLength kSrc = [](const Clip& c) { return c.isTitle() ? 0 : 200; };

struct Ids {
    int next = 100;
    IdGen gen() { return [this] { return ++next; }; }
};

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("timelineops");

    // --- placeClip / clearRange (overwriting, nothing moves up)
    {
        Ids ids;
        Track t;
        placeClip(t, mk(1, "a", 0, 100), ids.gen(), 25);
        CHECK_EQ(t.clips.size(), 1);
        // into the middle: a is split, right part new ID and provisional link (-old, see resolvePendingLinks),
        // transition/fade at the cut edges gone
        t.clips[0].linkId = 7;
        t.clips[0].transIn = t.clips[0].transOut = 10;
        t.clips[0].fadeIn = t.clips[0].fadeOut = 5;
        placeClip(t, mk(2, "b", 40, 20), ids.gen(), 25);
        Timeline tl = tracks(1, 0);
        tl.video[0] = t;
        CHECK_EQ(dump(tl), QString("V1: a[0-40|0-39] b[40-60|0-19] a[60-100|60-99]"));
        CHECK_TIMELINE(tl);
        CHECK(t.clips[0].id == 1 && t.clips[2].id == 101 && t.clips[2].linkId == -7 && t.clips[0].linkId == 7);
        {
            Timeline pending = tl;
            int next = 20;
            resolvePendingLinks(pending, [&] { return next++; });
            CHECK_EQ(pending.video[0].clips[2].linkId, 20);
            CHECK_EQ(pending.video[0].clips[0].linkId, 7);
        }
        CHECK(t.clips[0].transIn == 10 && t.clips[0].transOut == 0 && t.clips[0].fadeIn == 5 && t.clips[0].fadeOut == 0);
        CHECK(t.clips[2].transIn == 0 && t.clips[2].transOut == 10 && t.clips[2].fadeIn == 0 && t.clips[2].fadeOut == 5);
        // Cut off end and start, remove completely covered clip
        clearRange(tl.video[0], 30, 70, ids.gen(), 25);
        CHECK_EQ(dump(tl), QString("V1: a[0-30|0-29] a[70-100|70-99]"));
        CHECK_TIMELINE(tl);
        clearRange(tl.video[0], 60, 60, ids.gen(), 25); // empty range: nothing
        clearRange(tl.video[0], 0, 30, ids.gen(), 25);
        CHECK_EQ(dump(tl), QString("V1: a[70-100|70-99]"));
        CHECK_TIMELINE(tl);
        placeClip(tl.video[0], mk(3, "c", 60, 50), ids.gen(), 25); // covers a entirely
        CHECK_EQ(dump(tl), QString("V1: c[60-110|0-49]"));
        CHECK_TIMELINE(tl);
        CHECK(removeClip(tl, 3) && !removeClip(tl, 3) && tl.video[0].clips.isEmpty());
    }

    // --- Review 2026-11-25 (F3): two pieces cut out of one linked clip in the same edit (a paste or move of two clips
    // over it) - each piece gets its own link, picture and sound of a piece share one; no two clips of a track share one
    {
        const auto linkOf = [](const Timeline& tl, TrackKind k, int i) { return tl.tracks(k)[0].clips.value(i).linkId; };
        // Both tracks cut twice (the pasted clips have sound)
        for (bool withSound : {true, false}) {
            Ids ids;
            Timeline tl = tracks(1, 1);
            tl.video[0].clips << mk(1, "x", 0, 300, 0, 7);
            tl.audio[0].clips << mk(2, "x", 0, 300, 0, 7);
            placeClip(tl.video[0], mk(3, "b", 50, 20), ids.gen(), 25);
            if (withSound) placeClip(tl.audio[0], mk(4, "b", 50, 20), ids.gen(), 25);
            placeClip(tl.video[0], mk(5, "c", 150, 20), ids.gen(), 25);
            if (withSound) placeClip(tl.audio[0], mk(6, "c", 150, 20), ids.gen(), 25);
            int next = 20;
            resolvePendingLinks(tl, [&] { return next++; });
            CHECK_TIMELINE(tl);
            // V1: x[0-50] b x[70-150] c x[170-300]
            const int l0 = linkOf(tl, TrackKind::Video, 0), l2 = linkOf(tl, TrackKind::Video, 2),
                      l4 = linkOf(tl, TrackKind::Video, 4);
            CHECK_EQ(l0, 7);
            CHECK(l2 > 0 && l4 > 0 && l2 != 7 && l4 != 7 && l2 != l4);
            if (withSound) {
                CHECK_EQ(linkOf(tl, TrackKind::Audio, 0), l0);
                CHECK_EQ(linkOf(tl, TrackKind::Audio, 2), l2);
                CHECK_EQ(linkOf(tl, TrackKind::Audio, 4), l4);
            } else {
                CHECK_EQ(tl.audio[0].clips.size(), 1); // (the uncut sound stays with the left piece)
                CHECK_EQ(linkOf(tl, TrackKind::Audio, 0), 7);
            }
        }
    }

    // --- splitAt: linked pairs stay linked (new common linkId on the right)
    {
        Ids ids;
        int link = 50;
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 10, 100, 20, 5);
        tl.audio[0].clips << mk(2, "a", 10, 100, 20, 5);
        tl.video[0].clips[0].transOut = 12;
        tl.video[0].clips[0].fadeIn = 4;
        const QVector<int> right = splitAt(tl, {1, 2}, 60, ids.gen(), [&] { return ++link; });
        CHECK_EQ(right.size(), 2);
        CHECK_EQ(dump(tl), QString("V1: a[10-60|20-69] a[60-110|70-119]  A1: a[10-60|20-69] a[60-110|70-119]"));
        CHECK_TIMELINE(tl);
        const Clip* v = findClip(tl, right[0]);
        const Clip* a = findClip(tl, right[1]);
        CHECK(v && a && v->linkId == 51 && a->linkId == 51 && findClip(tl, 1)->linkId == 5);
        CHECK(findClip(tl, 1)->transOut == 0 && findClip(tl, 1)->fadeIn == 4 && v->transOut == 12 && v->fadeIn == 0);
        CHECK_EQ(linkedGroup(tl, 1), (QVector<int>{1, 2}));
        // A sound that starts after the cut (L-cut, not split): goes with the right piece it plays in sync with
        {
            Timeline l = tracks(1, 1);
            l.video[0].clips << mk(1, "a", 0, 100, 0, 5);
            l.audio[0].clips << mk(2, "a", 60, 40, 60, 5);
            const QVector<int> r = splitAt(l, {1, 2}, 50, ids.gen(), [&] { return ++link; });
            CHECK_EQ(r.size(), 1);
            CHECK_EQ(findClip(l, 2)->linkId, findClip(l, r.value(0))->linkId);
            CHECK_EQ(findClip(l, 1)->linkId, 5);
        }
        // at the edge or outside: nothing
        CHECK(splitAt(tl, {1}, 10, ids.gen(), [&] { return ++link; }).isEmpty());
        CHECK(splitAt(tl, {1}, 60, ids.gen(), [&] { return ++link; }).isEmpty());
    }

    // --- rippleDelete: affected tracks move up, other unlocked ones too, locked ones stay
    {
        Timeline tl = tracks(2, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 30) << mk(3, "c", 100, 20);
        tl.audio[0].clips << mk(4, "m", 90, 10);
        tl.video[1].clips << mk(5, "t", 120, 10);
        tl.video[1].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(dump(tl), QString("V1: a[0-50|0-49] c[70-90|0-19]  V2: t[120-130|0-9]  A1: m[60-70|0-9]"));
        CHECK_TIMELINE(tl);
    }

    // --- rippleDelete on two tracks at different times (an unlinked clip each): every track moves up by all deleted
    // time, the affected ones too - otherwise V1 moved by its own gap only and the linked x on V1/A1 came apart
    {
        Timeline tl = tracks(1, 2);
        tl.video[0].clips << mk(1, "t", 0, 10) << mk(2, "x", 10, 10, 0, 5) << mk(3, "y", 50, 10, 0, 6);
        tl.audio[0].clips << mk(4, "x", 10, 10, 0, 5) << mk(5, "m", 30, 10) << mk(6, "y", 50, 10, 0, 6);
        tl.audio[1].clips << mk(7, "n", 60, 10);
        const Timeline before = tl;
        rippleDelete(tl, {1, 5});
        CHECK_EQ(dump(tl), QString("V1: x[0-10|0-9] y[30-40|0-9]  A1: x[0-10|0-9] y[30-40|0-9]  A2: n[40-50|0-9]"));
        CHECK_TIMELINE_SYNC(before, tl);
    }
    // A linked pair with an L-cut (the sound runs 20 frames longer) deleted with ripple: only the time free on both
    // tracks goes, the next pair stays in sync (y stayed at 100 with a 100-frame hole while its sound went to 0)
    {
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "x", 0, 100, 0, 1) << mk(2, "y", 100, 100, 0, 2);
        tl.audio[0].clips << mk(3, "x", 0, 120, 0, 1) << mk(4, "y", 120, 80, 20, 2);
        const Timeline before = tl;
        rippleDelete(tl, {1, 3});
        CHECK_EQ(dump(tl), QString("V1: y[0-100|0-99]  A1: y[20-100|20-99]"));
        CHECK_TIMELINE_SYNC(before, tl);
    }
    // Deleted time overlapping across tracks (V1 [0,50), A1 [40,120)): y on V1 lies in A1's deleted time, so only
    // [0,50) goes - y and its sound stay in sync
    {
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "x", 0, 50) << mk(2, "y", 50, 100, 0, 2);
        tl.audio[0].clips << mk(3, "m", 40, 80) << mk(4, "y", 120, 30, 70, 2);
        const Timeline before = tl;
        rippleDelete(tl, {1, 3});
        CHECK_EQ(dump(tl), QString("V1: y[0-100|0-99]  A1: y[70-100|70-99]"));
        CHECK_TIMELINE_SYNC(before, tl);
    }
    // A clip of an affected track lies across time deleted on another one (g on V1 in A1's [20,30)): only the part of
    // that time where nothing stays goes, every track the same - e and its sound f stay together
    {
        Timeline tl = tracks(1, 2);
        tl.video[0].clips << mk(1, "t", 0, 10) << mk(2, "g", 25, 10) << mk(3, "e", 40, 10, 0, 7);
        tl.audio[0].clips << mk(4, "b", 20, 10) << mk(5, "e", 40, 10, 0, 7);
        tl.audio[1].clips << mk(6, "n", 40, 10);
        const Timeline before = tl;
        rippleDelete(tl, {1, 4});
        CHECK_EQ(dump(tl), QString("V1: g[10-20|0-9] e[25-35|0-9]  A1: e[25-35|0-9]  A2: n[25-35|0-9]"));
        CHECK_TIMELINE_SYNC(before, tl);
    }

    // --- rippleDelete says how much time it took out: all of it, or less where a clip stays in the deleted time
    {
        Timeline tl = tracks(1, 2);
        tl.video[0].clips << mk(1, "b", 0, 50) << mk(2, "s", 50, 50);
        tl.audio[1].clips << mk(3, "s", 0, 50) << mk(4, "m", 50, 50);
        const RippleResult r = rippleDelete(tl, {1, 4}); // each covered by the clip staying on the other track
        CHECK(r.deleted == 100 && r.removed == 0);
        Timeline t2 = tracks(1, 0);
        t2.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50);
        const RippleResult r2 = rippleDelete(t2, {1});
        CHECK(r2.deleted == 50 && r2.removed == 50);
    }

    // --- The time meant to go of a linked group: its picture's time - also when its sound is shorter (a J-cut: the
    // next sound starts under it) or does not overlap it at all
    {
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "x", 0, 100, 0, 1) << mk(2, "y", 100, 100, 0, 2);
        tl.audio[0].clips << mk(3, "x", 0, 30, 0, 1) << mk(4, "y", 30, 170, 0, 2);
        const RippleResult r = rippleDelete(tl, {1, 3});
        CHECK(r.meant == 100 && r.meantRemoved == 30);
        Timeline t2 = tracks(1, 1);
        t2.video[0].clips << mk(1, "x", 0, 100, 0, 1);
        t2.audio[0].clips << mk(3, "x", 100, 100, 100, 1);
        const RippleResult r2 = rippleDelete(t2, {1, 3});
        CHECK_EQ(r2.meant, 100);
    }

    // --- linksApart: linked pairs in sync before and not after; on-purpose changes and other playback left out
    {
        Timeline a = tracks(1, 1);
        a.video[0].clips << mk(1, "x", 0, 100, 0, 5);
        a.audio[0].clips << mk(2, "x", 0, 100, 0, 5);
        Timeline b = a;
        b.audio[0].clips[0].start = 10;
        CHECK_EQ(linksApart(a, b).size(), 1);
        CHECK(linksApart(a, b, {2}).isEmpty());
        b.audio[0].clips[0].in = 10; // slipped along: still in sync
        CHECK(linksApart(a, b).isEmpty());
        Timeline c = a;
        c.audio[0].clips[0].start = 10;
        c.audio[0].clips[0].speed = 2; // plays otherwise
        CHECK(linksApart(a, c).isEmpty());
        Timeline apart = a; // apart before already: not this edit's doing
        apart.audio[0].clips[0].start = 30;
        Timeline more = apart;
        more.audio[0].clips[0].start = 40;
        CHECK(linksApart(apart, more).isEmpty());
    }

    // --- resolvePendingLinks: a range over a linked picture whose sound starts after it - the sound stays linked to the
    // right piece it plays in sync with (it went with the left piece and the right one had no partner)
    {
        Ids ids;
        int link = 50;
        const auto newLink = [&] { return ++link; };
        Timeline tl = tracks(1, 3);
        tl.video[0].clips << mk(1, "v", 1070, 400, 0, 5);
        tl.audio[0].clips << mk(2, "v", 1213, 257, 143, 5);  // starts after the range, in sync with v
        tl.audio[1].clips << mk(3, "v", 1213, 257, 143, 5);  // a second stream: the same
        tl.audio[2].clips << mk(4, "v", 1070, 400, 0, 5);    // under both pieces: stays with the left one
        clearRange(tl.video[0], 1078, 1137, ids.gen(), 25);
        resolvePendingLinks(tl, newLink);
        const Clip* left = findClip(tl, 1);
        const Clip* right = tl.video[0].clips.size() == 2 ? &tl.video[0].clips[1] : nullptr;
        if (CHECK(left && right)) {
            CHECK_EQ(left->linkId, 5);
            CHECK_EQ(right->linkId, 51);
            CHECK_EQ(findClip(tl, 2)->linkId, 51);
            CHECK_EQ(findClip(tl, 3)->linkId, 51);
            CHECK_EQ(findClip(tl, 4)->linkId, 5);
        }
        // Not in sync with the right piece (another part of the file): keeps the old link, as before
        Timeline t2 = tracks(1, 1);
        t2.video[0].clips << mk(1, "v", 1070, 400, 0, 5);
        t2.audio[0].clips << mk(2, "v", 1213, 257, 10, 5);
        clearRange(t2.video[0], 1078, 1137, ids.gen(), 25);
        resolvePendingLinks(t2, newLink);
        CHECK_EQ(findClip(t2, 2)->linkId, 5);
    }
    // A partner of another file (a recorder's sound to a camera's picture): with the piece it lies under more
    {
        Ids ids;
        int link = 70;
        Timeline tl = tracks(1, 2);
        tl.video[0].clips << mk(1, "cam", 0, 100, 0, 5);
        tl.audio[0].clips << mk(2, "rec", 20, 80, 0, 5);  // under the right piece only
        tl.audio[1].clips << mk(3, "rec2", 0, 50, 0, 5);  // more under the left piece
        clearRange(tl.video[0], 30, 40, ids.gen(), 25);
        resolvePendingLinks(tl, [&] { return ++link; });
        CHECK_EQ(findClip(tl, 2)->linkId, 71);
        CHECK_EQ(findClip(tl, 3)->linkId, 5);
    }
    // ... random ranges over linked pictures with sounds that start later (L/J offsets): an uncut sound in sync with
    // exactly one piece and under no other one ends up linked to that piece
    {
        std::mt19937 rng(11);
        const auto pick = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
        int bad = 0;
        for (int round = 0; round < 300; ++round) {
            Ids ids;
            int link = 100;
            Timeline tl = tracks(1, 2);
            const int vs = pick(0, 50), vl = pick(20, 200);
            tl.video[0].clips << mk(1, "v", vs, vl, 0, 5);
            for (int k = 0; k < 2; ++k) {
                const int as = vs + pick(0, vl - 1), al = pick(1, vs + vl - as);
                tl.audio[k].clips << mk(2 + k, "v", as, al, as - vs, 5);
            }
            const int from = pick(0, vs + vl), to = from + pick(1, 60);
            clearRange(tl.video[0], from, to, ids.gen(), 25);
            resolvePendingLinks(tl, [&] { return ++link; });
            for (int k = 0; k < 2; ++k) {
                const Clip& a = tl.audio[k].clips[0];
                QVector<const Clip*> under;
                for (const Clip& v : tl.video[0].clips)
                    if (v.start < a.end() && a.start < v.end()) under << &v;
                if (under.size() == 1 && a.linkId != under[0]->linkId && ++bad <= 3)
                    std::printf("       range [%d,%d): %s\n", from, to, qPrintable(TimelineCheck::dumpIds(tl)));
            }
        }
        CHECK_EQ(bad, 0);
    }

    // --- insertGap / shiftFrom / clearDissolveAt
    {
        Ids ids;
        int link = 0;
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 40) << mk(2, "b", 40, 60);
        tl.video[0].clips[0].transOut = 10;
        tl.video[0].clips[1].transIn = 10;
        tl.audio[0].clips << mk(3, "m", 20, 50);
        insertGap(tl, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}}, 40, 25, ids.gen(), [&] { return ++link; });
        CHECK_EQ(dump(tl), QString("V1: a[0-40|0-39] b[65-125|0-59]  A1: m[20-40|0-19] m[65-95|20-49]"));
        CHECK_TIMELINE(tl);
        CHECK(findClip(tl, 1)->transOut == 0 && findClip(tl, 2)->transIn == 0); // dissolve at the insert point gone
        shiftFrom(tl.video[0], 50, -5);
        CHECK_EQ(tl.video[0].clips[1].start, 60);
        tl.video[0].clips[0].transOut = 5;
        tl.video[0].clips[1].transIn = 5;
        clearDissolveAt(tl.video[0], 60); // no cut there: fade out/in stay
        CHECK(tl.video[0].clips[0].transOut == 5 && tl.video[0].clips[1].transIn == 5);
    }
    // Insert next to a standalone fade out/in (to black): stays, only dissolves at the cut are dropped
    {
        Ids ids;
        Timeline tl = tracks(1, 0);
        tl.video[0].clips << mk(1, "a", 0, 40) << mk(2, "b", 40, 60) << mk(3, "c", 100, 20);
        tl.video[0].clips[0].transOut = 10;
        tl.video[0].clips[1].transIn = 10;
        tl.video[0].clips[0].transOutAlone = tl.video[0].clips[1].transInAlone = true;
        tl.video[0].clips[1].transOut = 8; // dissolve b -> c
        tl.video[0].clips[2].transIn = 8;
        insertGap(tl, {{TrackKind::Video, 0}}, 40, 25, ids.gen(), [] { return 0; });
        CHECK(findClip(tl, 1)->transOut == 10 && findClip(tl, 2)->transIn == 10);
        insertGap(tl, {{TrackKind::Video, 0}}, 125, 5, ids.gen(), [] { return 0; });
        CHECK(findClip(tl, 2)->transOut == 0 && findClip(tl, 3)->transIn == 0);
    }

    // --- trimClips / clampTrim (no ripple): source material, neighbors, frame 0, at least 1 frame
    {
        Timeline tl = tracks(1, 0);
        tl.video[0].clips << mk(1, "a", 10, 50, 5) << mk(2, "b", 80, 50, 100);
        CHECK_EQ(clampTrim(tl, {1}, Edge::Start, -20, kSrc), -5);  // only 5 frames of material before
        CHECK_EQ(clampTrim(tl, {1}, Edge::End, 100, kSrc), 20);    // up to the neighbor b
        CHECK_EQ(clampTrim(tl, {1}, Edge::End, -100, kSrc), -49);  // at least 1 frame
        CHECK_EQ(clampTrim(tl, {2}, Edge::End, 100, kSrc), 50);    // file ends at 199
        CHECK_EQ(clampTrim(tl, {2}, Edge::Start, -100, kSrc), -20); // up to the end of a
        trimClips(tl, {1}, Edge::Start, -20, kSrc);
        trimClips(tl, {2}, Edge::End, 100, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[5-60|0-54] b[80-180|100-199]"));
        CHECK_TIMELINE(tl);
        // Title: any length, may trim before the "source"
        Clip title = mk(3, "t", 300, 10);
        title.kind = ClipKind::Title;
        tl.video[0].clips << title;
        CHECK_EQ(clampTrim(tl, {3}, Edge::Start, -50, kSrc), -50);
        CHECK_EQ(clampTrim(tl, {3}, Edge::End, 5000, kSrc), 5000);
        // Review 2026-11-25 (F2): a clip that reaches past its material (a nested timeline got shorter, a file was
        // relinked to a shorter one) is trimmed by what was asked when it gets shorter, never cut back to the
        // material in one step; it cannot grow
        Timeline past = tracks(1, 0);
        past.video[0].clips << mk(5, "p", 0, 300); // out 299, the file has 200 frames
        CHECK_EQ(clampTrim(past, {5}, Edge::End, -1, kSrc), -1);
        CHECK_EQ(clampTrim(past, {5}, Edge::End, 1, kSrc), 0);
        trimClips(past, {5}, Edge::End, -10, kSrc);
        CHECK_EQ(dump(past), QString("V1: p[0-290|0-289]"));
    }

    // --- Trim mode: Ripple, Roll, Slip, Slide
    {
        auto base = [] {
            Timeline tl = tracks(1, 1);
            tl.video[0].clips << mk(1, "a", 0, 50, 50) << mk(2, "b", 50, 50, 50) << mk(3, "c", 100, 50, 50);
            tl.audio[0].clips << mk(4, "m", 120, 20);
            return tl;
        };
        // Ripple end: later clips of the same and the other tracks move along
        Timeline tl = base();
        TrimEdit e{TrimKind::Ripple, {1}, {}, Edge::End};
        applyTrimEdit(tl, e, -10, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[0-40|50-89] b[40-90|50-99] c[90-140|50-99]  A1: m[110-130|0-19]"));
        CHECK_TIMELINE(tl);
        // Ripple start: clip stays put, content moves, rest moves up
        tl = base();
        e = TrimEdit{TrimKind::Ripple, {2}, {}, Edge::Start};
        applyTrimEdit(tl, e, 10, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[0-50|50-99] b[50-90|60-99] c[90-140|50-99]  A1: m[110-130|0-19]"));
        CHECK_TIMELINE(tl);
        // Ripple with two (linked) clips of the same track: the rear one moves along, nothing overlaps
        // (order of ids does not matter; before, the rear one stayed put and c slid under it)
        for (const QVector<int>& order : {QVector<int>{1, 2}, QVector<int>{2, 1}}) {
            tl = base();
            applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, order, {}, Edge::End}, -10, kSrc);
            CHECK_EQ(dump(tl), QString("V1: a[0-40|50-89] b[40-80|50-89] c[80-130|50-99]  A1: m[100-120|0-19]"));
            CHECK_TIMELINE(tl);
        }
        // Ripple shortening limited by room on the other track
        tl = base();
        tl.audio[0].clips = {mk(4, "m", 0, 45), mk(5, "n", 55, 10)};
        CHECK_EQ(clampTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -30, kSrc), -10);
        // Roll: cut a|b moves, total length stays; limited by material (b.in = 50, a has 100 frames after it)
        tl = base();
        e = TrimEdit{TrimKind::Roll, {1}, {2}, Edge::End};
        CHECK_EQ(clampTrimEdit(tl, e, -100, kSrc), -49);
        CHECK_EQ(clampTrimEdit(tl, e, 100, kSrc), 49);
        applyTrimEdit(tl, e, 20, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[0-70|50-119] b[70-100|70-99] c[100-150|50-99]  A1: m[120-140|0-19]"));
        CHECK_TIMELINE(tl);
        // Slip: position stays, content shifted (in >= 0, out <= 199)
        tl = base();
        e = TrimEdit{TrimKind::Slip, {2}, {}, Edge::End};
        CHECK_EQ(clampTrimEdit(tl, e, -80, kSrc), -50);
        CHECK_EQ(clampTrimEdit(tl, e, 200, kSrc), 100);
        applyTrimEdit(tl, e, 30, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[0-50|50-99] b[50-100|80-129] c[100-150|50-99]  A1: m[120-140|0-19]"));
        CHECK_TIMELINE(tl);
        // Keyframes stay where they are in the clip: stored as source frames they rode along with the content
        // (AI test run 2026-10-25: some ended up behind the clip's end)
        tl = base();
        Keys::setKey(tl.video[0].clips[1], AnimParam::Opacity, 0, 0);
        Keys::setKey(tl.video[0].clips[1], AnimParam::Opacity, 49, 100);
        applyTrimEdit(tl, e, 30, kSrc);
        CHECK_EQ(Keys::keyTimes(tl.video[0].clips[1]), QVector<int>({0, 49}));
        CHECK_EQ(Keys::valueAt(tl.video[0].clips[1], AnimParam::Opacity, 49), 100.0);
        applyTrimEdit(tl, e, -50, kSrc);
        CHECK_EQ(Keys::keyTimes(tl.video[0].clips[1]), QVector<int>({0, 49}));
        // ... except the place of a Color page window: it sits on the content (a tracked face) and moves with it;
        // its other keys (fill amount) stay in the clip like any animation
        tl = base();
        Clip& b = tl.video[0].clips[1];
        const AnimParam wx = GradeWindows::param(1, "x"), wAmount = GradeWindows::param(1, "amount");
        Keys::setKey(b, wx, 40, 20);
        Keys::setKey(b, wAmount, 40, 80);
        applyTrimEdit(tl, e, 30, kSrc);
        CHECK_EQ(Keys::keyTimes(tl.video[0].clips[1], {wx}), QVector<int>({10}));
        CHECK_EQ(Keys::valueAt(tl.video[0].clips[1], wx, 10), 20.0);
        CHECK_EQ(Keys::keyTimes(tl.video[0].clips[1], {wAmount}), QVector<int>({40}));
        // Slide: b moves, a gets longer, c shorter
        tl = base();
        e = TrimEdit{TrimKind::Slide, {2}, {}, Edge::End};
        applyTrimEdit(tl, e, 15, kSrc);
        CHECK_EQ(dump(tl), QString("V1: a[0-65|50-114] b[65-115|50-99] c[115-150|65-99]  A1: m[120-140|0-19]"));
        CHECK_TIMELINE(tl);
        CHECK_EQ(clampTrimEdit(base(), e, -100, kSrc), -49); // c may be 50 frames before its in, a only up to 1 frame
    }

    // --- moveClips: overwrites at the target, V1 -> V2 creates a missing track; not below V1
    {
        Ids ids;
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 60, 40);
        tl.audio[0].clips << mk(3, "a", 0, 50);
        moveClips(tl, {2}, -30, TrackKind::Video, 0, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-30|0-29] b[30-70|0-39]  A1: a[0-50|0-49]"));
        CHECK_TIMELINE(tl);
        CHECK_EQ(clampTrackDelta(tl, {1, 3}, TrackKind::Video, -1), 0);
        CHECK_EQ(clampTrackDelta(tl, {1, 3}, TrackKind::Video, 1), 0); // V2 does not exist (yet)
        CHECK_EQ(clampTrackDelta(tl, {1, 3}, TrackKind::Audio, 1), 0);
        tl.video << Track{};
        moveClips(tl, {1, 3}, 0, TrackKind::Video, 1, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: b[30-70|0-39]  V2: a[0-30|0-29]  A1:  A2: a[0-50|0-49]"));
        CHECK_TIMELINE(tl);
    }

    // --- Transitions at edges (effective length)
    {
        Timeline tl = tracks(1, 0);
        // a ends at 100 (source 0-99, 100 frames handle), b starts at 100 with in 50 (50 frames handle)
        tl.video[0].clips << mk(1, "a", 0, 100) << mk(2, "b", 100, 100, 50);
        tl.video[0].clips[0].transOut = 20;
        tl.video[0].clips[1].transIn = 20;
        auto spans = transitions(tl.video[0], kSrc);
        CHECK(spans.size() == 1 && spans[0].isDissolve() && spans[0].start == 90 && spans[0].end == 110
              && spans[0].cut == 100 && spans[0].leftId == 1 && spans[0].rightId == 2);
        // Start on Edit: entirely after the cut
        tl.video[0].clips[0].transOutStyle.align = TransitionAlign::Start;
        spans = transitions(tl.video[0], kSrc);
        CHECK(spans.size() == 1 && spans[0].start == 100 && spans[0].end == 120);
        // no handles before b (in 0): centered only 1 frame possible, End on Edit not at all
        tl.video[0].clips[0].transOutStyle.align = TransitionAlign::Center;
        tl.video[0].clips[1].in = 0;
        tl.video[0].clips[1].out = 99;
        spans = transitions(tl.video[0], kSrc);
        CHECK(spans.size() == 1 && spans[0].start == 100 && spans[0].end == 101);
        tl.video[0].clips[0].transOutStyle.align = TransitionAlign::End;
        CHECK(transitions(tl.video[0], kSrc).isEmpty());
        // Fade in/out (no neighbor at the edge), limited to the clip length
        tl = tracks(1, 0);
        tl.video[0].clips << mk(1, "a", 10, 30) << mk(2, "b", 50, 30);
        tl.video[0].clips[0].transIn = 12;
        tl.video[0].clips[0].transOut = 25; // only 18 frames fit after the fade in
        tl.video[0].clips[1].transIn = 8;
        spans = transitions(tl.video[0], kSrc);
        CHECK_EQ(spans.size(), 3);
        if (spans.size() == 3) {
            CHECK(spans[0].leftId == 0 && spans[0].rightId == 1 && spans[0].start == 10 && spans[0].end == 22);
            CHECK(spans[1].leftId == 1 && spans[1].rightId == 0 && spans[1].start == 22 && spans[1].end == 40);
            CHECK(spans[2].leftId == 0 && spans[2].rightId == 2 && spans[2].start == 50 && spans[2].end == 58);
        }
        // detachTransitions: only one side affected -> dissolve released
        tl = tracks(1, 0);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50, 50);
        tl.video[0].clips[0].transOut = tl.video[0].clips[1].transIn = 10;
        detachTransitions(tl, {1, 2});
        CHECK(tl.video[0].clips[0].transOut == 10);
        detachTransitions(tl, {2});
        CHECK(tl.video[0].clips[0].transOut == 0 && tl.video[0].clips[1].transIn == 0);
    }

    // --- Curves: fade handles and audio transitions
    {
        Clip c = mk(1, "a", 0, 100);
        c.fadeIn = 10;
        c.fadeOut = 20;
        CHECK(fadeRamp(c, 0) == 0.0 && fadeRamp(c, 5) == 0.5 && fadeRamp(c, 50) == 1.0 && fadeRamp(c, 99) == 0.0);
        CHECK(std::abs(audioFadeGain(c, 5) - std::sin(M_PI / 4)) < 1e-9);
        TransitionSpan s{1, 2, 100, 120, 110, {}};
        CHECK(audioTransitionGain(s, 2, 99) == 1.0 && audioTransitionGain(s, 3, 110) == 1.0);
        CHECK(audioTransitionGain(s, 2, 100) == 0.0);
        s.style.audio = AudioCurve::Zero; // 0 dB: linear, both sides add up to 1 (apart from 1 frame offset)
        CHECK(std::abs(audioTransitionGain(s, 2, 110) - 0.5) < 1e-9);
        CHECK(std::abs(audioTransitionGain(s, 1, 110) + audioTransitionGain(s, 2, 110) - 0.95) < 1e-9);
    }

    // --- Timeline markers follow ripple edits of the whole timeline
    {
        using M = QVector<int>;
        const M marks{10, 50, 60, 99, 100, 120, 200};
        auto three = [&] {
            Timeline tl = tracks(2, 1);
            tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50, 50) << mk(3, "c", 100, 50, 100);
            tl.markers = marks;
            return tl;
        };
        // Ripple delete: before stays, inside goes (the cut start stays), after moves up; equal ones merge
        Timeline tl = three();
        rippleDelete(tl, {2});
        CHECK_EQ(dump(tl).section("  ", 0, 0), QString("V1: a[0-50|0-49] c[50-100|100-149]"));
        CHECK_EQ(tl.markers, M({10, 50, 70, 150}));
        // Deleting the first clip: a marker at 0 stays, the rest moves by its length
        tl = three();
        tl.markers = {0, 25, 50};
        rippleDelete(tl, {1});
        CHECK_EQ(tl.markers, M({0}));
        // Two ranges at once (a and c, b stays): each range takes its markers, the offsets add up
        tl = three();
        tl.markers = {5, 50, 75, 110, 160};
        rippleDelete(tl, {1, 3});
        CHECK_EQ(tl.markers, M({0, 25, 60}));
        // A locked track with content after the cut: only part of the timeline moves -> the markers stay
        tl = three();
        tl.audio[0].clips << mk(9, "s", 0, 150);
        tl.audio[0].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(findClip(tl, 3)->start, 50);
        CHECK_EQ(tl.markers, marks);
        // ... content on the locked track only before the cut does not hold them
        tl = three();
        tl.audio[0].clips << mk(9, "s", 0, 40);
        tl.audio[0].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(tl.markers, M({10, 50, 70, 150}));
        // ... nor an empty locked track
        tl = three();
        tl.video[1].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(tl.markers, M({10, 50, 70, 150}));
        // An unlocked track that stays because it would overwrite: markers stay too
        tl = three();
        tl.video[1].clips << mk(7, "x", 0, 80) << mk(8, "y", 110, 20);
        rippleDelete(tl, {2});
        CHECK_EQ(findClip(tl, 8)->start, 110);
        CHECK_EQ(tl.markers, marks);

        // Ripple trim, end: the trimmed-off tail takes its markers, the rest moves
        tl = three();
        tl.markers = {40, 45, 49, 50, 70};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc);
        CHECK_EQ(findClip(tl, 2)->start, 40);
        CHECK_EQ(tl.markers, M({40, 60}));
        // ... longer: markers from the old end on move
        tl = three();
        tl.markers = {49, 50, 70};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, 10, kSrc);
        CHECK_EQ(tl.markers, M({49, 60, 80}));
        // Ripple trim, head: the trimmed-off head goes, the clip's rest keeps its marker on the same picture
        tl = three();
        tl.markers = {50, 55, 70, 100};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {2}, {}, Edge::Start}, 10, kSrc);
        CHECK_EQ(dump(tl).section("  ", 0, 0), QString("V1: a[0-50|0-49] b[50-90|60-99] c[90-140|100-149]"));
        CHECK_EQ(tl.markers, M({50, 60, 90}));
        // ... longer at the head: the clip's own markers move with its content
        tl = three();
        tl.markers = {49, 50, 70};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {2}, {}, Edge::Start}, -10, kSrc);
        CHECK_EQ(findClip(tl, 2)->in, 40);
        CHECK_EQ(tl.markers, M({49, 60, 80}));
        // Ripple trim with a locked track holding content later: markers stay
        tl = three();
        tl.markers = {45, 70};
        tl.audio[0].clips << mk(9, "s", 0, 150);
        tl.audio[0].locked = true;
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc);
        CHECK_EQ(tl.markers, M({45, 70}));

        // Taking out time by default (content removed: ripple delete, ranges): a marker in it goes, the rest moves up
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(3, "c", 80, 50);
        tl.markers = {50, 60, 80, 140};
        rippleTracks(tl, {{80, -30}}, {});
        CHECK_EQ(findClip(tl, 3)->start, 50);
        CHECK_EQ(tl.markers, M({50, 110}));
        // Closing an empty gap / a transition's trim (MarkerCut::MoveToCut): markers in the gap land on the cut point
        // and merge there, the rest moves up
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(3, "c", 80, 50);
        tl.markers = {20, 55, 60, 79, 80, 140};
        rippleTracks(tl, {{80, -30}}, {}, nullptr, MarkerCut::MoveToCut);
        CHECK_EQ(findClip(tl, 3)->start, 50);
        CHECK_EQ(tl.markers, M({20, 50, 110}));
        tl.markers = {55, 140};
        rippleAnnotations(tl, {{100, -20}, {60, -10}}, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}}, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({50, 110})); // each range to its own cut, the offsets add up
        // ... a locked track holding content later keeps them, as for every ripple
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(3, "c", 80, 50);
        tl.audio[0].clips << mk(9, "s", 0, 150);
        tl.audio[0].locked = true;
        tl.markers = {60, 140};
        rippleTracks(tl, {{80, -30}}, {}, nullptr, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({60, 140}));
        // Ripple trim with MoveToCut (a transition's trim): the trimmed-off tail's markers land on the new cut
        tl = three();
        tl.markers = {40, 45, 49, 50, 70};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({40, 60}));
        tl = three();
        tl.markers = {30, 45, 70};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({30, 40, 60}));
        // ... the head: the trimmed-off head's markers land on the clip's start
        tl = three();
        tl.markers = {50, 55, 70, 100};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {2}, {}, Edge::Start}, 10, kSrc, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({50, 60, 90}));
        tl = three();
        tl.markers = {52, 70, 100};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {2}, {}, Edge::Start}, 10, kSrc, MarkerCut::MoveToCut);
        CHECK_EQ(tl.markers, M({50, 60, 90}));

        // Insert (rippleAnnotations with the tracks that moved): from the insert point on, markers move
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 100);
        tl.markers = {49, 50, 60};
        Ids gen;
        insertGap(tl, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}}, 50, 20, gen.gen(), gen.gen());
        rippleAnnotations(tl, {{50, 20}}, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}});
        CHECK_EQ(tl.markers, M({49, 70, 80}));
        // ... a locked track with a clip across the insert point keeps them
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 100);
        tl.audio[0].clips << mk(2, "s", 0, 100);
        tl.audio[0].locked = true;
        tl.markers = {49, 50, 60};
        insertGap(tl, {{TrackKind::Video, 0}}, 50, 20, gen.gen(), gen.gen());
        rippleAnnotations(tl, {{50, 20}}, {{TrackKind::Video, 0}});
        CHECK_EQ(tl.markers, M({49, 50, 60}));
        // A moving ripple (ripple overwrite with a longer clip, retime) without markers: nothing to do
        tl = three();
        tl.markers.clear();
        rippleTracks(tl, {{100, 20}}, {});
        CHECK(tl.markers.isEmpty());
    }

    // Notes and story sections follow ripples by the markers' rules (rippleAnnotations, same code path)
    {
        using Sec = QVector<QPair<int, int>>;
        auto note = [](int id, int at) { return TimelineNote{id, at, QString("n%1").arg(id), false}; };
        auto notesAt = [](const Timeline& tl) {
            QVector<QPair<int, int>> out; // (id, at)
            for (const TimelineNote& n : tl.notes) out << qMakePair(n.id, n.at);
            return out;
        };
        auto secs = [](const Timeline& tl) {
            Sec out;
            for (const StorySection& s : tl.sections) out << qMakePair(s.from, s.to);
            return out;
        };
        auto three = [&] {
            Timeline tl = tracks(2, 1);
            tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50, 50) << mk(3, "c", 100, 50, 100);
            tl.notes = {note(1, 10), note(2, 50), note(3, 60), note(4, 99), note(5, 100), note(6, 140)};
            tl.sections = {StorySection{StoryKind::Hook, {}, 0, 60}, StorySection{StoryKind::Build, "mid", 60, 90},
                           StorySection{StoryKind::Resolution, {}, 90, 150}};
            return tl;
        };
        // Ripple delete (content removed): before stays, a note at the cut start stays, inside goes, after moves up;
        // sections get shorter, one only inside goes, one starting inside starts at the cut
        Timeline tl = three();
        rippleDelete(tl, {2});
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 10}, {2, 50}, {5, 50}, {6, 90}}));
        CHECK_EQ(secs(tl), (Sec{{0, 50}, {50, 100}}));
        CHECK(tl.sections[0].kind == StoryKind::Hook && tl.sections[1].kind == StoryKind::Resolution);
        CHECK_EQ(tl.notes[3].text, QString("n6"));
        // ... a section reaching over the cut gets shorter by the time taken out
        tl = three();
        tl.sections = {StorySection{StoryKind::Build, {}, 20, 120}};
        rippleDelete(tl, {2});
        CHECK_EQ(secs(tl), (Sec{{20, 70}}));
        // Deleting after everything: nothing changes (also not the order or the ids)
        tl = three();
        tl.video[0].clips << mk(4, "d", 150, 30, 150);
        const Timeline kept = tl;
        rippleDelete(tl, {4});
        CHECK(tl.notes == kept.notes && tl.sections == kept.sections);
        // Deleting before everything: all move up, the first section starts at 0
        tl = three();
        rippleDelete(tl, {1});
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{2, 0}, {3, 10}, {4, 49}, {5, 50}, {6, 90}}));
        CHECK_EQ(secs(tl), (Sec{{0, 10}, {10, 40}, {40, 100}}));
        // A locked track with content after the cut: notes and sections stay
        tl = three();
        tl.audio[0].clips << mk(9, "s", 0, 150);
        tl.audio[0].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(findClip(tl, 3)->start, 50);
        CHECK(tl.notes == three().notes && tl.sections == three().sections);
        // ... an empty locked track does not hold them
        tl = three();
        tl.video[1].locked = true;
        rippleDelete(tl, {2});
        CHECK_EQ(secs(tl), (Sec{{0, 50}, {50, 100}}));

        // Closing an empty gap (MoveToCut): notes in the gap land on the cut point (they keep their own, no merging),
        // sections shrink to the cut, one only in the gap goes
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(3, "c", 80, 50);
        tl.notes = {note(1, 20), note(2, 55), note(3, 79), note(4, 80), note(5, 140)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 55}, StorySection{StoryKind::Free, {}, 60, 70},
                       StorySection{StoryKind::Build, {}, 70, 130}};
        rippleTracks(tl, {{80, -30}}, {}, nullptr, MarkerCut::MoveToCut);
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 20}, {2, 50}, {3, 50}, {4, 50}, {5, 110}}));
        CHECK_EQ(secs(tl), (Sec{{0, 50}, {50, 100}}));
        // ... with a locked track holding content later: all stay
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(3, "c", 80, 50);
        tl.audio[0].clips << mk(9, "s", 0, 150);
        tl.audio[0].locked = true;
        tl.notes = {note(1, 60)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 100}};
        rippleTracks(tl, {{80, -30}}, {}, nullptr, MarkerCut::MoveToCut);
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 60}}));
        CHECK_EQ(secs(tl), (Sec{{0, 100}}));

        // Ripple trim, end: the trimmed-off tail takes its notes and shortens its section, the rest moves
        tl = three();
        tl.notes = {note(1, 45), note(2, 50), note(3, 70)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 50}, StorySection{StoryKind::Build, {}, 50, 150}};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc);
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{2, 40}, {3, 60}}));
        CHECK_EQ(secs(tl), (Sec{{0, 40}, {40, 140}}));
        // ... longer: the section that ends there grows with the clip
        tl = three();
        tl.notes = {note(1, 49), note(2, 50)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 50}, StorySection{StoryKind::Build, {}, 50, 150}};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, 10, kSrc);
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 49}, {2, 60}}));
        CHECK_EQ(secs(tl), (Sec{{0, 60}, {60, 160}}));
        // ... a transition's trim (MoveToCut): notes of the trimmed-off tail land on the new cut
        tl = three();
        tl.notes = {note(1, 45), note(2, 70)};
        applyTrimEdit(tl, TrimEdit{TrimKind::Ripple, {1}, {}, Edge::End}, -10, kSrc, MarkerCut::MoveToCut);
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 40}, {2, 60}}));

        // Insert: from the insert point on notes move; time inserted inside or at a section's end joins it
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 100);
        tl.notes = {note(1, 49), note(2, 50), note(3, 60)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 50}, StorySection{StoryKind::Build, {}, 50, 80},
                       StorySection{StoryKind::Resolution, {}, 80, 100}};
        Ids gen;
        insertGap(tl, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}}, 50, 20, gen.gen(), gen.gen());
        rippleAnnotations(tl, {{50, 20}}, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}});
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 49}, {2, 70}, {3, 80}}));
        CHECK_EQ(secs(tl), (Sec{{0, 70}, {70, 100}, {100, 120}}));
        // ... at 0 (an intro): everything moves back
        rippleAnnotations(tl, {{0, 30}}, {{TrackKind::Video, 0}, {TrackKind::Audio, 0}});
        CHECK_EQ(secs(tl), (Sec{{30, 100}, {100, 130}, {130, 150}}));
        // ... a locked track with a clip across the insert point keeps them
        tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 100);
        tl.audio[0].clips << mk(2, "s", 0, 100);
        tl.audio[0].locked = true;
        tl.notes = {note(1, 60)};
        tl.sections = {StorySection{StoryKind::Hook, {}, 0, 80}};
        insertGap(tl, {{TrackKind::Video, 0}}, 50, 20, gen.gen(), gen.gen());
        rippleAnnotations(tl, {{50, 20}}, {{TrackKind::Video, 0}});
        CHECK_EQ(notesAt(tl), (QVector<QPair<int, int>>{{1, 60}}));
        CHECK_EQ(secs(tl), (Sec{{0, 80}}));
    }

    // --- Editor::trimToPlayhead: boundaries/outside = no-op + no undo, middle trims linked partner, locked partner stays
    {
        Project p;
        TimelineGuard guard_p{p};
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia({"/x/a.mp4", "a.mp4", 200, true, true, false});
        int vId = 0, aId = 0;
        p.edit("setup", [&](Timeline& tl) {
            Clip v = mk(p.newClipId(), "a", 20, 80, 0, p.newLinkId()); // [20, 100)
            Clip a = v;
            a.id = p.newClipId();
            vId = v.id;
            aId = a.id;
            tl.video[0].clips << v;
            tl.audio[0].clips << a;
        });
        const QString baseDump = dump(p.timeline());
        const int undo0 = p.undoStack()->index();

        // First frame (start), end boundary, and outside -> nothing happens, no undo step
        for (int f : {10, 20, 100, 120}) {
            ed.trimToPlayhead(Edge::Start, f);
            ed.trimToPlayhead(Edge::End, f);
        }
        CHECK_EQ(dump(p.timeline()), baseDump);
        CHECK_EQ(p.undoStack()->index(), undo0);

        // Middle of clip without selection: trims both V1 and linked A1 in one undo step
        ed.trimToPlayhead(Edge::Start, 50);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[50-100|30-79]  V2:  A1: a[50-100|30-79]  A2:"));
        CHECK_EQ(p.undoStack()->index(), undo0 + 1);
        p.undoStack()->undo();
        CHECK_EQ(dump(p.timeline()), baseDump);

        // With only V1 selected: linked partner A1 follows via targetIds/withFollowers
        sel.set({vId});
        ed.trimToPlayhead(Edge::End, 60);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[20-60|0-39]  V2:  A1: a[20-60|0-39]  A2:"));
        CHECK_EQ(p.undoStack()->index(), undo0 + 1);
        p.undoStack()->undo();
        CHECK_EQ(dump(p.timeline()), baseDump);

        // Last frame (end - 1 = 99): Start leaves a 1-frame clip, End trims 1 frame off
        ed.trimToPlayhead(Edge::Start, 99);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[99-100|79-79]  V2:  A1: a[99-100|79-79]  A2:"));
        p.undoStack()->undo();
        ed.trimToPlayhead(Edge::End, 99);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[20-99|0-78]  V2:  A1: a[20-99|0-78]  A2:"));
        p.undoStack()->undo();

        // Partner on locked A1 stays untouched while V1 is trimmed (both with selection and without)
        ed.toggleTrackLock({TrackKind::Audio, 0});
        const int undoLocked = p.undoStack()->index();
        ed.trimToPlayhead(Edge::Start, 50);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[50-100|30-79]  V2:  A1: a[20-100|0-79]  A2:"));
        CHECK_EQ(p.undoStack()->index(), undoLocked + 1);
        sel.clear();
        ed.trimToPlayhead(Edge::End, 70);
        CHECK_EQ(dump(p.timeline()), QString("V1: a[50-70|30-49]  V2:  A1: a[20-100|0-79]  A2:"));
        CHECK_EQ(p.undoStack()->index(), undoLocked + 2);
        // Both tracks locked -> nothing happens, no undo step
        ed.toggleTrackLock({TrackKind::Video, 0});
        const int undoBoth = p.undoStack()->index();
        const QString bothDump = dump(p.timeline());
        ed.trimToPlayhead(Edge::Start, 60);
        ed.trimToPlayhead(Edge::End, 60);
        CHECK_EQ(dump(p.timeline()), bothDump);
        CHECK_EQ(p.undoStack()->index(), undoBoth);
        (void)aId;
    }

    // --- rippleRoom: how far the other tracks can move up from a frame (test gap 15)
    {
        // Nothing on the timeline limits: "unlimited" (INT_MAX / 2), never negative, no crash
        CHECK_EQ(rippleRoom(Timeline{}, 0, {}), INT_MAX / 2);
        CHECK_EQ(rippleRoom(tracks(2, 2), 50, {}), INT_MAX / 2);
        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 80, 40);
        tl.audio[0].clips << mk(3, "c", 0, 70) << mk(4, "d", 90, 40);
        // From 80: V1 has 30 frames of room (50..80), A1 only 20 (70..90) - the narrowest track decides
        CHECK_EQ(rippleRoom(tl, 80, {}), 20);
        // A frame inside the gap counts the same (the staying clips end, the first moving one starts)
        CHECK_EQ(rippleRoom(tl, 85, {{TrackKind::Video, 0}}), 20);
        // A skipped or locked track does not limit
        CHECK_EQ(rippleRoom(tl, 80, {{TrackKind::Audio, 0}}), 30);
        tl.audio[0].locked = true;
        CHECK_EQ(rippleRoom(tl, 80, {}), 30);
        tl.audio[0].locked = false;
        // From frame 0 everything moves and nothing stays: no room at all
        CHECK_EQ(rippleRoom(tl, 0, {}), 0);
        // Behind the end nothing moves: unlimited
        CHECK_EQ(rippleRoom(tl, 500, {}), INT_MAX / 2);
        // A staying clip that reaches over `from` counts with its end (b starts at 80, a now ends at 70)
        tl.video[0].clips[0].out = 69;
        CHECK_EQ(rippleRoom(tl, 60, {{TrackKind::Audio, 0}}), 10);
        // The first clip from `from` on limits, not a later one: b moved to 100 (room 70..100), a third clip at 160
        // would give 90 if it were taken instead
        tl.video[0].clips[1].start = 100;
        tl.video[0].clips << mk(5, "e", 160, 20);
        CHECK_EQ(rippleRoom(tl, 100, {{TrackKind::Audio, 0}}), 30);
        CHECK_EQ(rippleRoom(tl, 60, {{TrackKind::Audio, 0}}), 30);
        // Subtitles never limit (Subtitles::ripple shortens them)
        SubtitleTrack st;
        st.cues << SubtitleCue{50, 60, 140, "x"};
        tl.subtitles << st;
        CHECK_EQ(rippleRoom(tl, 100, {{TrackKind::Audio, 0}}), 30);
        // Single clip timeline at 10: from its start (or before it) the room is the empty 10 frames before it,
        // behind it unlimited
        Timeline one = tracks(1, 0);
        one.video[0].clips << mk(1, "a", 10, 40);
        CHECK_EQ(rippleRoom(one, 10, {}), 10);
        CHECK_EQ(rippleRoom(one, 0, {}), 10);
        CHECK_EQ(rippleRoom(one, 50, {}), INT_MAX / 2);
    }

    // --- canCloseGap: may the empty gap [from, to) on a track be closed by rippling (test gap 15)
    {
        const TrackRef v1{TrackKind::Video, 0}, a1{TrackKind::Audio, 0};
        // No such track / empty or reversed range: refused, no crash
        CHECK(!canCloseGap(Timeline{}, v1, 0, 10));
        CHECK(!canCloseGap(tracks(1, 0), {TrackKind::Video, 1}, 0, 10));
        CHECK(!canCloseGap(tracks(1, 0), {TrackKind::Video, -1}, 0, 10));
        CHECK(!canCloseGap(tracks(1, 0), v1, 10, 10));
        CHECK(!canCloseGap(tracks(1, 0), v1, 20, 10));
        CHECK(!canCloseGap(tracks(1, 0), v1, -10, 0)); // from clamped to 0: nothing left
        // An empty track has nothing in the way
        CHECK(canCloseGap(tracks(1, 0), v1, 0, 10, true));

        Timeline tl = tracks(1, 1);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 80, 40);
        tl.audio[0].clips << mk(3, "c", 0, 50) << mk(4, "d", 80, 40);
        QString why;
        CHECK(canCloseGap(tl, v1, 50, 80, false, &why));
        CHECK(why.isEmpty());
        // A gap behind the end is empty: nothing in the way (closing it moves nothing)
        CHECK(canCloseGap(tl, v1, 120, 300));
        // A clip in the range on any unlocked track: refused with a reason
        CHECK(!canCloseGap(tl, v1, 40, 80, false, &why));
        CHECK(!why.isEmpty());
        tl.audio[0].clips[0].out = 59; // c now reaches into the gap on A1
        why.clear();
        CHECK(!canCloseGap(tl, v1, 50, 80, false, &why));
        CHECK(!why.isEmpty());
        // A locked A1 does not move, so its clip in the gap does not block - unless every track has to move
        tl.audio[0].locked = true;
        CHECK(canCloseGap(tl, v1, 50, 80));
        why.clear();
        CHECK(!canCloseGap(tl, v1, 50, 80, true, &why));
        CHECK(!why.isEmpty());
        // The gap's own track locked: refused (the others would move, it would not)
        CHECK(!canCloseGap(tl, a1, 60, 80));
        tl.audio[0].locked = false;
        tl.audio[0].clips[0].out = 49;
        // A locked but empty track never blocks, also not with allUnlocked
        Timeline withEmpty = tl;
        ensureTracks(withEmpty, TrackKind::Video, 2);
        withEmpty.video[1].locked = true;
        CHECK(canCloseGap(withEmpty, v1, 50, 80, true));
        // Subtitle in the gap blocks; locked it does not move (fine) unless allUnlocked
        SubtitleTrack st;
        st.cues << SubtitleCue{50, 55, 65, "x"};
        tl.subtitles << st;
        why.clear();
        CHECK(!canCloseGap(tl, v1, 50, 80, false, &why));
        CHECK(!why.isEmpty());
        tl.subtitles[0].locked = true;
        CHECK(canCloseGap(tl, v1, 50, 80));
        CHECK(!canCloseGap(tl, v1, 50, 80, true));
        // A locked subtitle track without cues does not block
        tl.subtitles[0].cues.clear();
        CHECK(canCloseGap(tl, v1, 50, 80, true));
        tl.subtitles.clear();
        // A clip behind the gap linked to one that stays on a locked track would come apart: refused
        tl.video[0].clips[1].linkId = tl.audio[0].clips[1].linkId = 5;
        CHECK(canCloseGap(tl, v1, 50, 80, true));
        tl.audio[0].locked = true;
        why.clear();
        CHECK(!canCloseGap(tl, v1, 50, 80, false, &why));
        CHECK(!why.isEmpty());
        // ... and so would one linked to a clip that stays before the gap on an unlocked track
        tl.audio[0].locked = false;
        tl.audio[0].clips[1].linkId = 0;
        tl.audio[0].clips[0].linkId = 5;
        CHECK(!canCloseGap(tl, v1, 50, 80));
    }

    // --- insertSubtitleGap: insert on all unlocked subtitle tracks (test gap 15)
    {
        Ids ids;
        Timeline empty;
        insertSubtitleGap(empty, 10, 20, ids.gen()); // no subtitle tracks: nothing, no crash
        CHECK(empty.subtitles.isEmpty());
        CHECK_EQ(ids.next, 100);

        const auto cues = [](const SubtitleTrack& st) {
            QString s;
            for (const SubtitleCue& c : st.cues) s += QString("%1:%2[%3-%4] ").arg(c.id).arg(c.text).arg(c.start).arg(c.end);
            return s.trimmed();
        };
        Timeline tl;
        SubtitleTrack st;
        st.cues << SubtitleCue{1, 10, 30, "a"} << SubtitleCue{2, 40, 60, "b"};
        tl.subtitles << st << st;
        tl.subtitles[1].locked = true;
        const QString base = cues(st);
        // Zero or negative length, or a frame behind the last cue: nothing changes (no split, no new id)
        insertSubtitleGap(tl, 20, 0, ids.gen());
        insertSubtitleGap(tl, 20, -5, ids.gen());
        insertSubtitleGap(tl, 60, 15, ids.gen());
        insertSubtitleGap(tl, 500, 15, ids.gen());
        CHECK_EQ(cues(tl.subtitles[0]), base);
        CHECK_EQ(ids.next, 100);
        // Inside a cue: it is split (plain text stays on both halves, right half gets a new id), the rest moves
        insertSubtitleGap(tl, 20, 15, ids.gen());
        CHECK_EQ(cues(tl.subtitles[0]), QString("1:a[10-20] 101:a[35-45] 2:b[55-75]"));
        CHECK_EQ(cues(tl.subtitles[1]), base); // locked track stays
        // At a cue's start: no split, the cue moves whole; at a cue's end: the cue stays
        Timeline edge;
        edge.subtitles << st;
        insertSubtitleGap(edge, 40, 5, ids.gen());
        CHECK_EQ(cues(edge.subtitles[0]), QString("1:a[10-30] 2:b[45-65]"));
        insertSubtitleGap(edge, 30, 5, ids.gen());
        CHECK_EQ(cues(edge.subtitles[0]), QString("1:a[10-30] 2:b[50-70]"));
        // At frame 0 everything moves
        insertSubtitleGap(edge, 0, 10, ids.gen());
        CHECK_EQ(cues(edge.subtitles[0]), QString("1:a[20-40] 2:b[60-80]"));
        CHECK_EQ(ids.next, 101);
    }

    // --- dropLoneGroups: a group with one clip is none, names without clips go (test gap 15)
    {
        Timeline empty;
        empty.groupNames.insert(3, "Ghost");
        dropLoneGroups(empty);
        CHECK(empty.groupNames.isEmpty());
        Timeline none;
        dropLoneGroups(none); // nothing at all: no crash
        CHECK(none == Timeline{});

        Timeline tl = tracks(1, 2);
        tl.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50);
        tl.audio[0].clips << mk(3, "c", 0, 50) << mk(4, "d", 50, 50);
        tl.audio[1].clips << mk(5, "e", 0, 50);
        tl.video[0].clips[0].groupId = tl.video[0].clips[1].groupId = 1; // pair on one track
        tl.audio[0].clips[0].groupId = 2;                                // lone
        tl.audio[0].clips[1].groupId = 4;                                // across a locked track
        tl.audio[1].clips[0].groupId = 4;
        tl.audio[1].locked = true;
        tl.groupNames = {{1, "Pair"}, {2, "Lone"}, {4, "Locked"}, {9, "Ghost"}};
        dropLoneGroups(tl);
        CHECK_EQ(findClip(tl, 1)->groupId, 1);
        CHECK_EQ(findClip(tl, 2)->groupId, 1);
        CHECK_EQ(findClip(tl, 3)->groupId, 0);
        // A clip on a locked track still counts as a member (Editor keeps such a group's name, see Editor.cpp)
        CHECK_EQ(findClip(tl, 4)->groupId, 4);
        CHECK_EQ(findClip(tl, 5)->groupId, 4);
        CHECK(tl.groupNames == (QMap<int, QString>{{1, "Pair"}, {4, "Locked"}}));
        // Running it again changes nothing
        const Timeline once = tl;
        dropLoneGroups(tl);
        CHECK(tl == once);
        // Single clip timeline: its group is none
        Timeline one = tracks(1, 0);
        one.video[0].clips << mk(1, "a", 0, 50);
        one.video[0].clips[0].groupId = 7;
        one.groupNames.insert(7, "Solo");
        dropLoneGroups(one);
        CHECK_EQ(one.video[0].clips[0].groupId, 0);
        CHECK(one.groupNames.isEmpty());
    }

    // --- trimClipsOver: an edge may run over its neighbors, they are shortened or removed (test gap 15)
    {
        Ids ids;
        // Empty timeline, no ids, unknown id, delta 0: nothing happens, no crash
        Timeline empty;
        trimClipsOver(empty, {1}, Edge::End, 10, kSrc, ids.gen());
        CHECK(empty == Timeline{});
        Timeline base = tracks(1, 0);
        base.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50, 30);
        base.frameRate = 25; // a cut head keeps its comp graph in place (Comp::followHead needs the rate)
        const QString baseDump = QString("V1: a[0-50|0-49] b[50-100|30-79]");
        Timeline tl = base;
        trimClipsOver(tl, {}, Edge::End, 10, kSrc, ids.gen());
        trimClipsOver(tl, {99}, Edge::End, 10, kSrc, ids.gen());
        trimClipsOver(tl, {1}, Edge::End, 0, kSrc, ids.gen());
        trimClipsOver(tl, {1}, Edge::Start, 0, kSrc, ids.gen());
        CHECK_EQ(dump(tl), baseDump);
        // End over the neighbor's head: b loses its first 20 frames (in moves along), nothing moves up
        trimClipsOver(tl, {1}, Edge::End, 20, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-70|0-69] b[70-100|50-79]"));
        CHECK_TIMELINE(tl);
        // Start over the neighbor's tail
        tl = base;
        trimClipsOver(tl, {2}, Edge::Start, -20, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-30|0-29] b[30-100|10-79]"));
        // ... only as far as b's material reaches (in 30)
        tl = base;
        trimClipsOver(tl, {2}, Edge::Start, -100, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-20|0-19] b[20-100|0-79]"));
        // Over the whole neighbor: it is removed; past the source (200 frames) the trim stops at its end
        tl = base;
        trimClipsOver(tl, {1}, Edge::End, 60, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-110|0-109]"));
        tl = base;
        trimClipsOver(tl, {1}, Edge::End, 500, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-200|0-199]"));
        CHECK_TIMELINE(tl);
        // Shortening: at least 1 frame stays, the neighbor stays where it is (no ripple)
        tl = base;
        trimClipsOver(tl, {1}, Edge::End, -100, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-1|0-0] b[50-100|30-79]"));
        tl = base;
        trimClipsOver(tl, {2}, Edge::Start, 100, kSrc, ids.gen());
        CHECK_EQ(dump(tl), QString("V1: a[0-50|0-49] b[99-100|79-79]"));
        // Single clip: never before frame 0 (material would allow 50 more frames)
        Timeline one = tracks(1, 0);
        one.video[0].clips << mk(3, "c", 10, 40, 50);
        one.frameRate = 25; // a cut head keeps its comp graph in place (Comp::followHead needs the rate)
        trimClipsOver(one, {3}, Edge::Start, -100, kSrc, ids.gen());
        CHECK_EQ(dump(one), QString("V1: c[0-50|40-89]"));
        // Several clips: the most limited one decides for all (A1's copy has only 10 frames of material left)
        Timeline two = tracks(1, 1);
        two.frameRate = 25; // a cut head keeps its comp graph in place (Comp::followHead needs the rate)
        two.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50);
        two.audio[0].clips << mk(3, "a", 0, 50, 140) << mk(4, "b", 50, 50);
        trimClipsOver(two, {1, 3}, Edge::End, 50, kSrc, ids.gen());
        CHECK_EQ(dump(two), QString("V1: a[0-60|0-59] b[60-100|10-49]  A1: a[0-60|140-199] b[60-100|10-49]"));
        CHECK_EQ(ids.next, 100); // no piece was split off
        // A neighbor whose head is cut loses its side of a dissolve (clearRange); unpairBrokenDissolves then releases
        // the other side (Project::edit runs it after every edit), so it does not fade out over black
        tl = base;
        tl.video[0].clips[0].transOut = tl.video[0].clips[1].transIn = 10;
        const Timeline before = tl;
        trimClipsOver(tl, {1}, Edge::End, 20, kSrc, ids.gen());
        CHECK_EQ(findClip(tl, 2)->transIn, 0);
        CHECK_EQ(findClip(tl, 1)->transOut, 10);
        unpairBrokenDissolves(before, tl);
        CHECK_EQ(findClip(tl, 1)->transOut, 0);
    }

    // --- unpairBrokenDissolves: a dissolve side without its partner after an edit loses its transition (test gap 15)
    {
        Timeline none;
        unpairBrokenDissolves(Timeline{}, none); // nothing before, nothing after: no crash
        CHECK(none == Timeline{});

        // a fades in (first clip, no partner), a|b dissolve, c fades out (last clip); A1 has its own a|b dissolve
        Timeline before = tracks(1, 1);
        before.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 50, 50) << mk(3, "c", 100, 50);
        before.video[0].clips[0].transIn = 12;
        before.video[0].clips[0].transOut = before.video[0].clips[1].transIn = 10;
        before.video[0].clips[2].transOut = 8;
        before.audio[0].clips << mk(4, "a", 0, 50) << mk(5, "b", 50, 50);
        before.audio[0].clips[0].transOut = before.audio[0].clips[1].transIn = 10;

        // Nothing changed: nothing changes
        Timeline tl = before;
        unpairBrokenDissolves(before, tl);
        CHECK(tl == before);
        // Nothing before had a dissolve: after stays as it is (even with a broken looking pair)
        Timeline noDissolve = tracks(1, 0);
        noDissolve.video[0].clips << mk(1, "a", 0, 50);
        noDissolve.video[0].clips[0].transOut = 10;
        tl = noDissolve;
        unpairBrokenDissolves(noDissolve, tl);
        CHECK(tl == noDissolve);
        // Pushed apart (b and c moved 5 frames right): both sides of a|b go, the fades at the first and last clip
        // and the dissolve on A1 stay
        tl = before;
        tl.video[0].clips[1].start = 55;
        tl.video[0].clips[2].start = 105;
        unpairBrokenDissolves(before, tl);
        CHECK_EQ(findClip(tl, 1)->transOut, 0);
        CHECK_EQ(findClip(tl, 2)->transIn, 0);
        CHECK_EQ(findClip(tl, 1)->transIn, 12);
        CHECK_EQ(findClip(tl, 3)->transOut, 8);
        CHECK(findClip(tl, 4)->transOut == 10 && findClip(tl, 5)->transIn == 10);
        // Partner deleted (and the last clip too): the left side goes
        tl = before;
        tl.video[0].clips.remove(1, 2);
        unpairBrokenDissolves(before, tl);
        CHECK_EQ(findClip(tl, 1)->transOut, 0);
        CHECK_EQ(findClip(tl, 1)->transIn, 12);
        // Partner replaced by a new clip that forms a dissolve with it: stays (a still has a partner)
        tl = before;
        tl.video[0].clips[1].id = 9;
        unpairBrokenDissolves(before, tl);
        CHECK(findClip(tl, 1)->transOut == 10 && findClip(tl, 9)->transIn == 10);
        // A new clip (unknown before) is never touched, even without a partner
        tl = before;
        tl.video[0].clips[1].id = 9;
        tl.video[0].clips[1].start = 55;
        tl.video[0].clips[2].start = 105;
        unpairBrokenDissolves(before, tl);
        CHECK_EQ(findClip(tl, 1)->transOut, 0);
        CHECK_EQ(findClip(tl, 9)->transIn, 10);
        // A standalone fade out + fade in (not a dissolve) stays when pushed apart
        Timeline alone = before;
        alone.video[0].clips[0].transOutAlone = alone.video[0].clips[1].transInAlone = true;
        tl = alone;
        tl.video[0].clips[1].start = 55;
        tl.video[0].clips[2].start = 105;
        unpairBrokenDissolves(alone, tl);
        CHECK(findClip(tl, 1)->transOut == 10 && findClip(tl, 2)->transIn == 10);
        // A dissolve longer than both clips: kept while they touch, released when pushed apart
        Timeline longer = before;
        longer.video[0].clips[0].transOut = longer.video[0].clips[1].transIn = 500;
        tl = longer;
        unpairBrokenDissolves(longer, tl);
        CHECK(findClip(tl, 1)->transOut == 500 && findClip(tl, 2)->transIn == 500);
        tl.video[0].clips[1].start = 55;
        tl.video[0].clips[2].start = 105;
        unpairBrokenDissolves(longer, tl);
        CHECK(findClip(tl, 1)->transOut == 0 && findClip(tl, 2)->transIn == 0);
    }

    // --- keepFadesApart: a fade out and a fade in that bump together stay two fades (test gap 15)
    {
        Timeline none;
        keepFadesApart(Timeline{}, none); // no crash
        CHECK(none == Timeline{});

        // a fades out, gap, b fades in
        Timeline before = tracks(1, 0);
        before.video[0].clips << mk(1, "a", 0, 50) << mk(2, "b", 70, 50);
        before.video[0].clips[0].transOut = before.video[0].clips[1].transIn = 10;
        const auto flags = [](const Timeline& tl, int id) {
            const Clip* c = findClip(tl, id);
            return QString("%1%2").arg(c->transInAlone ? "I" : "-").arg(c->transOutAlone ? "O" : "-");
        };
        // Gap closed: both fades marked standalone, so they are not a dissolve
        Timeline tl = before;
        tl.video[0].clips[1].start = 50;
        keepFadesApart(before, tl);
        CHECK_EQ(flags(tl, 1), QString("-O"));
        CHECK_EQ(flags(tl, 2), QString("I-"));
        CHECK(!isDissolve(tl.video[0].clips[0], tl.video[0].clips[1]));
        // Run again with the bumped timeline as `before`: stays standalone
        const Timeline bumped = tl;
        keepFadesApart(bumped, tl);
        CHECK(tl == bumped);
        // Pulled apart again: the marks go (the edges no longer touch)
        tl.video[0].clips[1].start = 80;
        keepFadesApart(bumped, tl);
        CHECK_EQ(flags(tl, 1), QString("--"));
        CHECK_EQ(flags(tl, 2), QString("--"));
        // A dissolve that already was one stays one
        Timeline dissolve = before;
        dissolve.video[0].clips[1].start = 50;
        tl = dissolve;
        keepFadesApart(dissolve, tl);
        CHECK(tl == dissolve);
        CHECK(isDissolve(tl.video[0].clips[0], tl.video[0].clips[1]));
        // b had no fade in before and got one at the cut: a dissolve made on purpose, not standalone
        Timeline noFadeIn = before;
        noFadeIn.video[0].clips[1].transIn = 0;
        tl = before;
        tl.video[0].clips[1].start = 50;
        keepFadesApart(noFadeIn, tl);
        CHECK_EQ(flags(tl, 1), QString("--"));
        CHECK_EQ(flags(tl, 2), QString("--"));
        // A new clip (unknown before) bumping into a fade: a dissolve
        tl = before;
        tl.video[0].clips[1].start = 50;
        tl.video[0].clips[1].id = 9;
        keepFadesApart(before, tl);
        CHECK_EQ(flags(tl, 1), QString("--"));
        CHECK_EQ(flags(tl, 9), QString("--"));
        // One side standalone while touching: both sides are marked the same
        tl = dissolve;
        tl.video[0].clips[0].transOutAlone = true;
        keepFadesApart(dissolve, tl);
        CHECK_EQ(flags(tl, 1), QString("-O"));
        CHECK_EQ(flags(tl, 2), QString("I-"));
        // First clip's fade in and last clip's fade out are never standalone (no neighbor); single clip too
        tl = before;
        tl.video[0].clips[0].transIn = tl.video[0].clips[1].transOut = 10;
        tl.video[0].clips[0].transInAlone = tl.video[0].clips[1].transOutAlone = true;
        keepFadesApart(before, tl);
        CHECK_EQ(flags(tl, 1), QString("--"));
        CHECK_EQ(flags(tl, 2), QString("--"));
        Timeline one = tracks(1, 0);
        one.video[0].clips << mk(1, "a", 0, 50);
        one.video[0].clips[0].transIn = one.video[0].clips[0].transOut = 10;
        one.video[0].clips[0].transInAlone = one.video[0].clips[0].transOutAlone = true;
        Timeline oneAfter = one; // a separate `after`: the result must not depend on both being the same object
        keepFadesApart(one, oneAfter);
        CHECK_EQ(flags(oneAfter, 1), QString("--"));
        CHECK_EQ(oneAfter.video[0].clips[0].transIn, 10); // the fades themselves stay
        CHECK_EQ(flags(one, 1), QString("IO"));            // `before` is left alone
        // Fades longer than the clips bumped together: standalone the same way
        Timeline longer = before;
        longer.video[0].clips[0].transOut = longer.video[0].clips[1].transIn = 500;
        tl = longer;
        tl.video[0].clips[1].start = 50;
        keepFadesApart(longer, tl);
        CHECK_EQ(flags(tl, 1), QString("-O"));
        CHECK_EQ(flags(tl, 2), QString("I-"));
    }

    CHECK_EQ(endFrame(Timeline{}), 0);
    return Check::result();
}
