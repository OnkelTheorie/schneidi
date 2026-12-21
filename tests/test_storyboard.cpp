// SPDX-License-Identifier: AGPL-3.0-only
// Storyboard: pure timing logic (core/Storyboard) and CLI edit op `storyboard` (gapless picture story from a script).
#include "check.h"
#include "core/Retime.h"
#include "core/Storyboard.h"

#include <QCoreApplication>

#include <cmath>
#include <cstdio>

namespace {

TranscriptWord w(qint64 fromMs, qint64 toMs, const QString& text) { return {fromMs, toMs, text}; }

Storyboard::Options makeOpts(FrameRate rate, int startFrame = 0, double pauseSec = 0.2, double tailSec = 0.5)
{
    Storyboard::Options o;
    o.startFrame = startFrame;
    o.rate = rate;
    o.defaultPauseFrames = int(std::lround(pauseSec * rate.fps()));
    o.tailFrames = int(std::lround(tailSec * rate.fps()));
    return o;
}

void testGaplessSlotsAndTail()
{
    std::printf("pure: gapless slots, pauses and tail\n");
    const FrameRate r30{30, 1};
    // 3 spoken lines at 30 fps:
    // Line 1: 60 frames speech + 6 frames default pause (0.2s) -> [0, 66)
    // Line 2: 45 frames speech + 24 frames custom pause (0.8s) -> [66, 135)
    // Line 3: 50 frames speech + 15 frames tail (0.5s) -> [135, 200)
    QVector<Storyboard::LineInput> lines;
    lines << Storyboard::LineInput{"First line.", 60, {w(100, 500, "First"), w(500, 1000, "line.")}, std::nullopt,
                                   std::nullopt, {{"a.mp4", 300, false}}}
          << Storyboard::LineInput{"Punch line!", 45, {w(100, 600, "Punch"), w(600, 1200, "line!")}, std::nullopt,
                                   24, {{"b.mp4", 300, false}}}
          << Storyboard::LineInput{"The end.", 50, {w(100, 500, "The"), w(500, 1100, "end.")}, std::nullopt,
                                   std::nullopt, {{"c.mp4", 300, false}}};

    const Storyboard::Plan p = Storyboard::plan(lines, makeOpts(r30));
    if (!CHECK(p.ok)) {
        std::printf("       error: %s\n", qPrintable(p.error));
        return;
    }
    CHECK_EQ(p.startFrame, 0);
    CHECK_EQ(p.endFrame, 200);
    if (!CHECK_EQ(int(p.lines.size()), 3)) return;
    CHECK_EQ(p.lines[0].fromFrame, 0);
    CHECK_EQ(p.lines[0].toFrame, 66);
    CHECK_EQ(p.lines[1].fromFrame, 66);
    CHECK_EQ(p.lines[1].toFrame, 135);
    CHECK_EQ(p.lines[2].fromFrame, 135);
    CHECK_EQ(p.lines[2].toFrame, 200);
    // Strict gapless abutment across every shot
    for (int i = 0; i + 1 < p.lines.size(); ++i)
        CHECK_EQ(p.lines[i].shots.last().endFrame, p.lines[i + 1].shots.first().startFrame);
    // Every shot has exact material length == slot length, speed 1.0
    for (const Storyboard::LinePlan& lp : p.lines)
        for (const Storyboard::ShotPlan& sp : lp.shots) {
            CHECK_EQ(sp.materialOut - sp.materialIn + 1, sp.endFrame - sp.startFrame);
            CHECK(std::abs(sp.speed - 1.0) < 1e-6);
        }
}

void testActionAlignmentAndMisses()
{
    std::printf("pure: action lands on word within one frame + too little before/after\n");
    const FrameRate r30{30, 1};
    // Line of 90 frames + 15 tail = 105 frames (3.5s) at 30 fps
    // Words: 1:"Wait" (200ms), 2:"for" (600ms), 3:"the" (900ms), 4:"boom!" (1500ms = frame 45)
    const QVector<TranscriptWord> words{
        w(200, 600, "Wait"), w(600, 900, "for"), w(900, 1500, "the"), w(1500, 2200, "boom!")};

    // 1) Plenty of footage before & after: action at 3.0s (frame 90) in a 10s (300 frame) clip
    // Default `on` = last word ("boom!" at 1.5s = frame 45). Expected materialIn = 90 - 45 = 45.
    {
        Storyboard::ShotInput s;
        s.media = "hit.mp4";
        s.mediaLength = 300;
        s.actionFrame = 90;
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (!CHECK(p.ok)) {
            std::printf("       error: %s\n", qPrintable(p.error));
            return;
        }
        const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
        CHECK(sp.hasAction);
        CHECK_EQ(sp.word, QString("boom!"));
        CHECK_EQ(sp.materialIn, 45);
        CHECK_EQ(sp.materialOut, 45 + 105 - 1);
        CHECK(std::abs(sp.offMs) <= 34); // within 1 frame (33.3 ms); actually 0 ms here
        CHECK_EQ(sp.offMs, 0);
        // Verify RetimeMap places actionFrame on the word's frame
        Clip c;
        c.start = sp.startFrame;
        c.in = sp.materialIn;
        c.out = sp.materialOut;
        c.speed = sp.speed;
        const RetimeMap map(c, 300);
        CHECK_EQ(map.pictureFrame(c.in + (45 - c.start)), 90);
    }

    // 2) `on` by word text (without punctuation, case-insensitive) and by 1-based number
    {
        Storyboard::ShotInput sText;
        sText.media = "hit.mp4";
        sText.mediaLength = 300;
        sText.actionFrame = 90;
        sText.onWord = Storyboard::WordRef::byText("BOOM"); // matches "boom!"
        const Storyboard::Plan p1 = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {sText}}},
                                                     makeOpts(r30));
        CHECK(p1.ok && p1.lines[0].shots[0].materialIn == 45 && p1.lines[0].shots[0].offMs == 0);

        Storyboard::ShotInput sIdx;
        sIdx.media = "hit.mp4";
        sIdx.mediaLength = 300;
        sIdx.actionFrame = 90;
        sIdx.onWord = Storyboard::WordRef::byIndex(2); // "for" at 600ms = frame 18 -> in = 90 - 18 = 72
        const Storyboard::Plan p2 = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {sIdx}}},
                                                     makeOpts(r30));
        CHECK(p2.ok && p2.lines[0].shots[0].word == "for" && p2.lines[0].shots[0].materialIn == 72
              && p2.lines[0].shots[0].offMs == 0);
    }

    // 3) Too little before action: action at 0.5s (frame 15), word at 1.5s (frame 45) -> clamps in=0, off_ms = -1000
    {
        Storyboard::ShotInput s;
        s.media = "early.mp4";
        s.mediaLength = 300;
        s.actionFrame = 15;
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK_EQ(sp.materialIn, 0);
            CHECK_EQ(sp.offMs, -1000);
            CHECK(std::abs(sp.actionAtSeconds - 0.5) < 0.01);
            CHECK(std::abs(sp.wordAtSeconds - 1.5) < 0.01);
        }
    }

    // 4) Too little after action: clip is 120 frames (4.0s), slot is 105 frames (3.5s), maxIn = 15.
    // Action at 3.8s (frame 114), word at 1.5s (frame 45) -> ideal in = 69, clamped to 15.
    // Action lands at 114 - 15 = frame 99 (3.3s), word at 1.5s -> off_ms = +1800
    {
        Storyboard::ShotInput s;
        s.media = "late.mp4";
        s.mediaLength = 120;
        s.actionFrame = 114;
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK_EQ(sp.materialIn, 15);
            CHECK_EQ(sp.materialOut, 119);
            CHECK_EQ(sp.offMs, 1800);
        }
    }

    // 5) `in` together with `action` -> error
    {
        Storyboard::ShotInput s;
        s.media = "hit.mp4";
        s.mediaLength = 300;
        s.inFrame = 10;
        s.actionFrame = 90;
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        CHECK(!p.ok);
    }

    // 6) Wrong word in `on` -> error listing the line's words
    {
        Storyboard::ShotInput s;
        s.media = "hit.mp4";
        s.mediaLength = 300;
        s.actionFrame = 90;
        s.onWord = Storyboard::WordRef::byText("missing");
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        CHECK(!p.ok);
        CHECK(p.error.contains("Wait") && p.error.contains("for") && p.error.contains("the") && p.error.contains("boom!"));
    }
}

void testSlowDownAndTooShort()
{
    std::printf("pure: slow down only as needed, never below 0.7, too short error, images\n");
    const FrameRate r30{30, 1};
    // Single line: 85 frames speech + 15 tail = 100 frames (3.333s)
    const QVector<TranscriptWord> words{w(100, 1000, "Hello")};

    // Clip >= slot (100 frames): stays at 1.0x
    {
        const Storyboard::Plan p = Storyboard::plan(
            {{"Hello", 85, words, std::nullopt, std::nullopt, {{"a.mp4", 100, false}}}}, makeOpts(r30));
        CHECK(p.ok && std::abs(p.lines[0].shots[0].speed - 1.0) < 1e-6);
    }

    // Clip 80 frames for 100 frame slot -> slows down to 0.8x only (not 0.7x!)
    {
        const Storyboard::Plan p = Storyboard::plan(
            {{"Hello", 85, words, std::nullopt, std::nullopt, {{"a.mp4", 80, false}}}}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(std::abs(sp.speed - 0.8) < 1e-4);
            CHECK(sp.speed >= 0.7);
            CHECK_EQ(sp.materialIn, 0);
            CHECK_EQ(sp.materialOut, 99);
            Clip c;
            c.speed = sp.speed;
            CHECK(c.retimedLength(80) >= 100);
        }
    }

    // Exact 0.7x boundary: 70 frames for 100 frame slot -> speed == 0.7
    {
        const Storyboard::Plan p = Storyboard::plan(
            {{"Hello", 85, words, std::nullopt, std::nullopt, {{"a.mp4", 70, false}}}}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(sp.speed >= 0.7 - 1e-9 && sp.speed <= 0.7 + 1e-4);
            Clip c;
            c.speed = sp.speed;
            CHECK(c.retimedLength(70) >= 100);
        }
    }

    // Below 0.7x (69 frames for 100 frame slot, on line 2): error naming line 2, needed seconds and available seconds
    {
        QVector<Storyboard::LineInput> lines;
        lines << Storyboard::LineInput{"One", 30, {w(0, 500, "One")}, std::nullopt, std::nullopt, {{"ok.mp4", 120, false}}}
              << Storyboard::LineInput{"Two", 85, words, std::nullopt, std::nullopt, {{"short.mp4", 69, false}}};
        const Storyboard::Plan p = Storyboard::plan(lines, makeOpts(r30));
        CHECK(!p.ok);
        CHECK(p.error.contains("2"));      // 1-based line 2
        CHECK(p.error.contains("3.33"));   // 100 / 30 = 3.33 s needed
        CHECK(p.error.contains("2.30"));   // 69 / 30 = 2.30 s available
    }

    // Image takes any length (even 1000 frames) at 1.0x
    {
        Storyboard::LineInput li;
        li.holdFrames = 1000;
        li.shots = {{"photo.png", 150, true}};
        const Storyboard::Plan p = Storyboard::plan({li}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(std::abs(sp.speed - 1.0) < 1e-6);
            CHECK_EQ(sp.endFrame - sp.startFrame, 1000);
            CHECK_EQ(sp.materialIn, 0);
            CHECK_EQ(sp.materialOut, 999);
        }
    }
}

void testSilentBeatAndTwoShots()
{
    std::printf("pure: silent beat + two shots in one line\n");
    const FrameRate r30{30, 1};
    // Line 1: silent beat, hold = 60 frames (2.0s) -> [0, 60) (no extra default pause!)
    // Line 2: spoken "Open the door and jump!", 90 frames + 15 tail = 105 frames -> [60, 165)
    //   Shot 0: a.mp4 from line start (frame 60) until "and" (1000ms -> frame 90) -> [60, 90)
    //   Shot 1: b.mp4 from "and" (frame 90) to line end (frame 165) -> [90, 165), action at 2.0s (frame 60) on "jump!" (1500ms -> frame 105)
    const QVector<TranscriptWord> words{
        w(100, 400, "Open"), w(400, 600, "the"), w(600, 1000, "door"), w(1000, 1500, "and"), w(1500, 2200, "jump!")};

    Storyboard::LineInput silent;
    silent.holdFrames = 60;
    silent.shots = {{"intro.png", 150, true}};

    Storyboard::ShotInput s0;
    s0.media = "a.mp4";
    s0.mediaLength = 200;

    Storyboard::ShotInput s1;
    s1.media = "b.mp4";
    s1.mediaLength = 300;
    s1.fromWord = Storyboard::WordRef::byText("and");
    s1.actionFrame = 60;
    s1.onWord = Storyboard::WordRef::byText("jump");

    Storyboard::LineInput spoken{"Open the door and jump!", 90, words, std::nullopt, std::nullopt, {s0, s1}};

    const Storyboard::Plan p = Storyboard::plan({silent, spoken}, makeOpts(r30));
    if (!CHECK(p.ok)) {
        std::printf("       error: %s\n", qPrintable(p.error));
        return;
    }
    if (!CHECK_EQ(int(p.lines.size()), 2)) return;
    CHECK_EQ(p.lines[0].fromFrame, 0);
    CHECK_EQ(p.lines[0].toFrame, 60);
    CHECK_EQ(p.lines[0].speechFrames, 0);
    CHECK_EQ(p.lines[1].fromFrame, 60);
    CHECK_EQ(p.lines[1].toFrame, 165);
    if (!CHECK_EQ(int(p.lines[1].shots.size()), 2)) return;
    CHECK_EQ(p.lines[1].shots[0].startFrame, 60);
    CHECK_EQ(p.lines[1].shots[0].endFrame, 90);
    CHECK_EQ(p.lines[1].shots[1].startFrame, 90);
    CHECK_EQ(p.lines[1].shots[1].endFrame, 165);
    // Word "jump!" at 60 + 45 = frame 105 (15 frames after shot 1 starts at 90). actionFrame 60 -> in = 60 - 15 = 45
    CHECK_EQ(p.lines[1].shots[1].materialIn, 45);
    CHECK_EQ(p.lines[1].shots[1].offMs, 0);
    CHECK_EQ(p.lines[1].shots[1].word, QString("jump!"));

    // Second shot without `from` -> error
    Storyboard::ShotInput bad = s1;
    bad.fromWord = {};
    const Storyboard::Plan pBad = Storyboard::plan({{"Open the door and jump!", 90, words, std::nullopt, std::nullopt, {s0, bad}}},
                                                   makeOpts(r30));
    CHECK(!pBad.ok);
}

void testFrameRates30And2997()
{
    std::printf("pure: frame rates 30 and 29.97\n");
    for (const FrameRate& rate : {FrameRate{30, 1}, FrameRate{30000, 1001}}) {
        const double fps = rate.fps();
        // 4 spoken lines, action on last word of line 4 (around ~10s into timeline where 30 vs 29.97 differ by ~10 ms)
        QVector<Storyboard::LineInput> lines;
        for (int i = 0; i < 4; ++i) {
            Storyboard::ShotInput sh;
            sh.media = QString("c%1.mp4").arg(i);
            sh.mediaLength = 400;
            if (i == 3) sh.actionFrame = int(std::lround(3.0 * fps)); // 3.0s into clip
            const QVector<TranscriptWord> words{w(200, 900, "Line"), w(900, 1600, "number"),
                                                w(1600, 2300, QString::number(i + 1))};
            lines << Storyboard::LineInput{QString("Line number %1").arg(i + 1), int(std::lround(2.5 * fps)), words,
                                           std::nullopt, std::nullopt, {sh}};
        }
        const Storyboard::Plan p = Storyboard::plan(lines, makeOpts(rate));
        if (!CHECK(p.ok)) {
            std::printf("       fps %.3f error: %s\n", fps, qPrintable(p.error));
            continue;
        }
        // Gapless across all 4 lines
        for (int i = 0; i + 1 < p.lines.size(); ++i) CHECK_EQ(p.lines[i].toFrame, p.lines[i + 1].fromFrame);
        const Storyboard::ShotPlan& sp = p.lines[3].shots[0];
        const double oneFrameMs = 1000.0 / fps;
        if (!CHECK(std::abs(sp.offMs) < oneFrameMs))
            std::printf("       fps %.3f offMs=%d (one frame %.2f ms)\n", fps, sp.offMs, oneFrameMs);
        // Verify RetimeMap places actionFrame within 1 frame of the word's frame
        Clip c;
        c.start = sp.startFrame;
        c.in = sp.materialIn;
        c.out = sp.materialOut;
        c.speed = sp.speed;
        const RetimeMap map(c, 400);
        const int wordFrame = int(std::lround(sp.wordAtSeconds * fps));
        const int shown = map.pictureFrame(c.in + (wordFrame - c.start));
        CHECK(std::abs(shown - int(std::lround(3.0 * fps))) <= 1);
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testGaplessSlotsAndTail();
    testActionAlignmentAndMisses();
    testSlowDownAndTooShort();
    testSilentBeatAndTwoShots();
    testFrameRates30And2997();
    return Check::result();
}
