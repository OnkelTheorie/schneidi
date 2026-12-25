// SPDX-License-Identifier: AGPL-3.0-only
// A dissolve dropped onto a cut where one clip has no material beyond it (the right clip starts at the start of its
// recording, or the left one ends at its end): it is aligned to the side that has material and keeps its full
// length instead of shrinking to a frame. Centred where both sides have material. The same for a transition added at
// the cut nearest to the playhead (Editor::addTransitions: the "add transition" action, a transition double-clicked in
// the effects panel, the CLI op 'transition'), which still made it 1 frame.
// TimelineOps::transitionsAt (the renderer, per frame) gives exactly the spans of transitions() at a frame and asks
// for source lengths only around it (each can open a file: a project with many dissolves waited for all of them).
#include "check.h"
#include "core/EditDefaults.h"

#include <cmath>
#include "timeline_guard.h"

#include "core/Editor.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>

namespace {

Clip mk(int id, int start, int in, int len)
{
    Clip c;
    c.id = id;
    c.start = start;
    c.in = in;
    c.out = in + len - 1;
    c.mediaPath = "/x/a.mp4";
    return c;
}

TimelineOps::TransitionSpan spanOf(const Project& p)
{
    for (const auto& s : TimelineOps::transitions(p.timeline().video[0], [](const Clip&) { return 1000; }))
        if (s.leftId == 1 && s.rightId == 2) return s;
    return {};
}

void setup(Project& p, int leftIn, int rightIn)
{
    p.reset();
    p.addMedia({"/x/a.mp4", "a.mp4", 1000, true, true, false});
    p.edit("x", [&](Timeline& tl) { tl.video[0].clips = {mk(1, 0, leftIn, 100), mk(2, 100, rightIn, 100)}; });
}

} // namespace

// Random tracks (gaps, chains of dissolves, fades, short handles, stills): transitionsAt == transitions() at that frame
void testTransitionsAt()
{
    std::srand(7);
    int asked = 0, askedAll = 0;
    for (int round = 0; round < 300; ++round) {
        Track t;
        int at = std::rand() % 20;
        const int n = 1 + std::rand() % 30;
        for (int i = 0; i < n; ++i) {
            Clip c = mk(i + 1, at, std::rand() % 40, 5 + std::rand() % 60);
            c.mediaPath = QString("/x/%1.mp4").arg(std::rand() % 8);
            if (std::rand() % 3) c.transIn = 1 + std::rand() % 40;
            if (std::rand() % 3) c.transOut = 1 + std::rand() % 40;
            if (std::rand() % 9 == 0) c.transInAlone = true;
            if (std::rand() % 4 == 0) c.transOutStyle.align = TransitionAlign(std::rand() % 3);
            t.clips << c;
            at = c.end() + (std::rand() % 4 == 0 ? std::rand() % 30 : 0); // mostly cut to cut
        }
        const auto length = [](const Clip& c) { return c.mediaPath.endsWith("7.mp4") ? 0 : c.out + 1 + c.id % 13; };
        int counted = 0;
        const QVector<TimelineOps::TransitionSpan> all = TimelineOps::transitions(t, [&](const Clip& c) {
            ++counted;
            return length(c);
        });
        askedAll += counted;
        for (int f = -2; f <= at + 2; ++f) {
            QVector<TimelineOps::TransitionSpan> want;
            for (const auto& s : all)
                if (f >= s.start && f < s.end) want << s;
            int n = 0;
            const QVector<TimelineOps::TransitionSpan> got = TimelineOps::transitionsAt(t, f, [&](const Clip& c) {
                ++n;
                return length(c);
            });
            asked += n;
            bool same = got.size() == want.size();
            for (qsizetype i = 0; same && i < got.size(); ++i)
                same = got[i].leftId == want[i].leftId && got[i].rightId == want[i].rightId
                       && got[i].start == want[i].start && got[i].end == want[i].end && got[i].cut == want[i].cut;
            if (!CHECK(same)) {
                std::printf("       round %d, frame %d: %lld spans, want %lld\n", round, f,
                            static_cast<long long>(got.size()), static_cast<long long>(want.size()));
                return;
            }
            // The same over a stretch of frames
            const int last = f + std::rand() % 40;
            want.clear();
            for (const auto& s : all)
                if (last >= s.start && f < s.end) want << s;
            const QVector<TimelineOps::TransitionSpan> in = TimelineOps::transitionsIn(t, f, last, length);
            same = in.size() == want.size();
            for (qsizetype i = 0; same && i < in.size(); ++i)
                same = in[i].leftId == want[i].leftId && in[i].rightId == want[i].rightId
                       && in[i].start == want[i].start && in[i].end == want[i].end;
            if (!CHECK(same)) {
                std::printf("       round %d, frames %d to %d\n", round, f, last);
                return;
            }
        }
    }
    std::printf("       transitionsAt: %d lengths asked over all frames (transitions(): ~%d per call)\n",
                asked, askedAll / 300);
    // A long chain-free track: one frame asks for a handful of lengths, not one per dissolve
    Track t;
    int at = 0;
    for (int i = 0; i < 200; ++i) {
        Clip c = mk(i + 1, at, 10, 50);
        c.transIn = c.transOut = 10;
        if (i % 2) c.transInAlone = true; // pairs of dissolves, no long chain
        t.clips << c;
        at = c.end();
    }
    int n = 0;
    TimelineOps::transitionsAt(t, 5000, [&](const Clip&) {
        ++n;
        return 1000;
    });
    CHECK(n > 0 && n <= 6);
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    const int full = std::max(1, p.fps());
    testTransitionsAt();

    // Both sides have material: centred, full length
    setup(p, 100, 300);
    CHECK(ed.addTransitionAt(1, 2, {}));
    CHECK_EQ(spanOf(p).length(), full);
    CHECK(TimelineOps::findClip(p.timeline(), 1)->transOutStyle.align == TransitionAlign::Center);

    // The right clip starts at the start of its recording: starts at the cut, full length (was 1 frame)
    setup(p, 100, 0);
    CHECK(ed.addTransitionAt(1, 2, {}));
    CHECK_EQ(spanOf(p).length(), full);
    CHECK_EQ(spanOf(p).start, 100);
    CHECK(TimelineOps::findClip(p.timeline(), 2)->transInStyle.align == TransitionAlign::Start);

    // The left clip ends at the end of its recording: ends at the cut
    setup(p, 900, 300);
    CHECK(ed.addTransitionAt(1, 2, {}));
    CHECK_EQ(spanOf(p).length(), full);
    CHECK_EQ(spanOf(p).end, 100);
    CHECK(TimelineOps::findClip(p.timeline(), 1)->transOutStyle.align == TransitionAlign::End);

    // An alignment the user chose is kept (only the default centred one moves): "start at the cut" with only 10
    // frames after the left clip stays a 10-frame dissolve starting at the cut, although ending at it would be longer
    setup(p, 890, 300);
    TransitionStyle start;
    start.align = TransitionAlign::Start;
    CHECK(ed.addTransitionAt(1, 2, start));
    CHECK(TimelineOps::findClip(p.timeline(), 1)->transOutStyle.align == TransitionAlign::Start);
    CHECK_EQ(spanOf(p).length(), 10);

    // Added at the cut nearest to the playhead: the same (was 1 frame)
    setup(p, 100, 0);
    TransitionStyle iris;
    iris.type = TransitionType::Luma;
    iris.luma = ":/lumas/kreis";
    ed.addTransitions(98, iris);
    CHECK_EQ(spanOf(p).length(), full);
    CHECK_EQ(spanOf(p).start, 100);
    setup(p, 900, 300);
    ed.addTransitions(103, std::nullopt);
    CHECK_EQ(spanOf(p).length(), full);
    CHECK_EQ(spanOf(p).end, 100);
    setup(p, 100, 300); // both sides: centred
    ed.addTransitions(100, std::nullopt);
    CHECK_EQ(spanOf(p).length(), full);
    CHECK(TimelineOps::findClip(p.timeline(), 1)->transOutStyle.align == TransitionAlign::Center);

    // The default length is the user's choice (EditDefaults, Settings › Timeline): half a second here; a given
    // length wins; back to 1 s
    EditDefaults::setTransitionSeconds(0.5);
    const int half = EditDefaults::transitionFrames(p.fps());
    CHECK_EQ(half, int(std::lround(p.fps() * 0.5)));
    setup(p, 100, 300);
    CHECK(ed.addTransitionAt(1, 2, {}));
    CHECK_EQ(spanOf(p).length(), half);
    setup(p, 100, 300);
    ed.addTransitions(100, std::nullopt);
    CHECK_EQ(spanOf(p).length(), half);
    setup(p, 100, 300);
    ed.addTransitions(100, std::nullopt, {}, false, 10);
    CHECK_EQ(spanOf(p).length(), 10);
    EditDefaults::setTransitionSeconds(0); // invalid: back to the default
    CHECK_EQ(EditDefaults::transitionSeconds(), EditDefaults::kTransitionSeconds);
    CHECK_EQ(EditDefaults::transitionFrames(p.fps()), full);

    // Hits (impact, zoom, spin, glitch) change the picture on the cut: full length and centred between clips without
    // any spare material, with their own short default length
    for (TransitionType t : {TransitionType::Impact, TransitionType::ZoomIn, TransitionType::SpinLeft, TransitionType::Glitch}) {
        TransitionStyle hit;
        hit.choose(t);
        const int own = EditDefaults::transitionFrames(p.fps(), t);
        CHECK(own >= 4 && own <= p.fps() / 2);
        setup(p, 900, 0);
        CHECK(ed.transitionsLackingHandles(100, hit).isEmpty());
        CHECK(ed.addTransitionAt(1, 2, hit));
        CHECK_EQ(spanOf(p).length(), own);
        CHECK_EQ(spanOf(p).start, 100 - own / 2);
        CHECK(spanOf(p).style == hit);
        setup(p, 900, 0);
        CHECK(ed.addTransitions(100, hit).isEmpty());
        CHECK_EQ(spanOf(p).length(), own);
        CHECK(spanOf(p).style == hit);
        // A dissolve instead needs material: it does not fit, the hit stays
        CHECK(!ed.setTransitionStyle(1, 2, {}));
        CHECK(spanOf(p).style == hit);
        CHECK_EQ(spanOf(p).length(), own);
        // With material the length follows the kind, both ways
        setup(p, 100, 300);
        CHECK(ed.addTransitionAt(1, 2, {}));
        CHECK(ed.setTransitionStyle(1, 2, hit));
        CHECK_EQ(spanOf(p).length(), own);
        CHECK(ed.setTransitionStyle(1, 2, {}));
        CHECK_EQ(spanOf(p).length(), full);
    }
    // Sound has no hits: a cut between two audio clips keeps its crossfade and needs its material
    setup(p, 900, 0);
    p.edit("audio", [](Timeline& tl) {
        tl.audio.resize(1);
        tl.audio[0].kind = TrackKind::Audio;
        tl.audio[0].clips = tl.video[0].clips;
        for (Clip& c : tl.audio[0].clips) c.id += 10;
    });
    TransitionStyle impact;
    impact.type = TransitionType::Impact;
    CHECK(ed.transitionsLackingHandles(100, impact).isEmpty());
    ed.addTransitions(100, impact);
    CHECK_EQ(spanOf(p).length(), EditDefaults::transitionFrames(p.fps(), TransitionType::Impact));
    for (const Clip& c : p.timeline().audio[0].clips) {
        CHECK_EQ(c.transIn + c.transOut, 0);
        CHECK(!c.transInStyle.isHit() && !c.transOutStyle.isHit());
    }
    // A dissolve over picture and sound where only the sound has the material: the hit on the picture stays
    p.edit("audio material", [](Timeline& tl) {
        for (Clip& c : tl.audio[0].clips) c.in = 300, c.out = 300 + 99;
    });
    const auto before = spanOf(p);
    CHECK(!ed.addTransitions(100, TransitionStyle{}).isEmpty());
    CHECK(spanOf(p).style == impact);
    CHECK_EQ(spanOf(p).length(), before.length());
    CHECK(p.timeline().audio[0].clips[0].transOut > 0);
    // From one hit to another a length set by hand stays, the default follows the kind
    setup(p, 900, 0);
    TransitionStyle zoom;
    zoom.choose(TransitionType::ZoomIn);
    CHECK(ed.addTransitionAt(1, 2, zoom));
    ed.setTransitionLength(1, 2, 14);
    zoom.type = TransitionType::ZoomOut;
    CHECK(ed.setTransitionStyle(1, 2, zoom));
    CHECK_EQ(spanOf(p).length(), 14);
    setup(p, 900, 0);
    CHECK(ed.addTransitionAt(1, 2, zoom));
    CHECK(ed.setTransitionStyle(1, 2, impact));
    CHECK_EQ(spanOf(p).length(), EditDefaults::transitionFrames(p.fps(), TransitionType::Impact));
    return Check::result();
}
