// SPDX-License-Identifier: AGPL-3.0-only
// Storyboard: pure timing logic (core/Storyboard) and CLI edit op `storyboard` (gapless picture story from a script).
#include "check.h"
#include "fake_piper.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "cli/Live.h"
#include "core/Captions.h"
#include "core/Ducking.h"
#include "core/ExportCheck.h"
#include "core/Keyframes.h"
#include "core/LiveHost.h"
#include "core/Loudness.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/Speech.h"
#include "core/Storyboard.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/Extensions.h"

#include <QDir>
#include <QRegularExpression>
#include <QSet>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>

#include <clocale>
#include <cmath>
#include <cstdio>

namespace {

TranscriptWord w(qint64 fromMs, qint64 toMs, const QString& text) { return {fromMs, toMs, text}; }

void writeSegmentedWav(const QString& path, int rate, const QVector<QPair<double, bool>>& segments)
{
    QByteArray pcm;
    for (const auto& [seconds, sound] : segments) {
        const int n = int(std::lround(seconds * rate));
        for (int i = 0; i < n; ++i) {
            const qint16 v = sound ? qint16(16000 * std::sin(2 * 3.14159265358979323846 * 440 * i / rate)) : 0;
            pcm.append(char(v & 0xff)).append(char((v >> 8) & 0xff));
        }
    }
    QByteArray h;
    const auto u32 = [&](quint32 v) { for (int i = 0; i < 4; ++i) h.append(char((v >> (8 * i)) & 0xff)); };
    const auto u16 = [&](quint16 v) { h.append(char(v & 0xff)).append(char(v >> 8)); };
    h += "RIFF";
    u32(quint32(36 + pcm.size()));
    h += "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(quint32(rate));
    u32(quint32(rate * 2));
    u16(2);
    u16(16);
    h += "data";
    u32(quint32(pcm.size()));
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) f.write(h + pcm);
}

Storyboard::Options makeOpts(FrameRate rate, int startFrame = 0, double pauseSec = 0.2, double tailSec = 0.5)
{
    Storyboard::Options o;
    o.startFrame = startFrame;
    o.rate = rate;
    o.defaultPauseFrames = int(std::lround(pauseSec * rate.fps()));
    o.tailFrames = int(std::lround(tailSec * rate.fps()));
    return o;
}

int fakeRuns(const QString& log)
{
    QFile f(log);
    if (!f.open(QIODevice::ReadOnly)) return 0;
    return int(f.readAll().count("--model"));
}

QJsonObject runCmd(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString editError(const QString& project, const QJsonArray& ops)
{
    try {
        runCmd("edit", {{"project", project}, {"ops", ops}});
        return {};
    } catch (const Cli::Error& e) {
        return e.code + ": " + e.message;
    }
}

QJsonObject findStoryboardNote(const QJsonObject& editReply)
{
    for (const QJsonValue& v : editReply.value("notes").toArray())
        if (v.isObject() && v.toObject().contains("storyboard")) return v.toObject().value("storyboard").toObject();
    return {};
}

class FakeLiveHost : public LiveHost {
public:
    Project project;
    Selection selection;
    QString path;
    Project* liveProject() override { return &project; }
    QString liveProjectPath() const override { return path; }
    Selection* liveSelection() override { return &selection; }
    int livePlayhead() const override { return 0; }
    bool livePlaying() const override { return false; }
    void liveSeek(int) override {}
    void livePlay(bool) override {}
    bool liveSave(const QString& to, QString* error) override
    {
        if (!to.isEmpty()) path = to;
        return ProjectFile::save(project.data(), path, error);
    }
    void liveGenerateProxies(const QStringList&) override {}
    QJsonObject liveProxyState(const QString&) const override { return {}; }
    void liveConnectionChanged(bool, const QString&) override {}
    void liveChanged(const LiveChange&) override {}
    void liveActivity(const LiveActivity&) override {}
    bool liveOpen(const QStringList&, bool, QString*) override { return true; }
};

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
    for (int i = 0; i + 1 < p.lines.size(); ++i)
        CHECK_EQ(p.lines[i].shots.last().endFrame, p.lines[i + 1].shots.first().startFrame);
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
    const QVector<TranscriptWord> words{
        w(200, 600, "Wait"), w(600, 900, "for"), w(900, 1500, "the"), w(1500, 2200, "boom!")};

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
        CHECK(std::abs(sp.offMs) <= 34);
        CHECK_EQ(sp.offMs, 0);
        Clip c;
        c.start = sp.startFrame;
        c.in = sp.materialIn;
        c.out = sp.materialOut;
        c.speed = sp.speed;
        const RetimeMap map(c, 300);
        CHECK_EQ(map.pictureFrame(c.in + (45 - c.start)), 90);
    }

    {
        Storyboard::ShotInput sText;
        sText.media = "hit.mp4";
        sText.mediaLength = 300;
        sText.actionFrame = 90;
        sText.onWord = Storyboard::WordRef::byText("BOOM");
        const Storyboard::Plan p1 = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {sText}}},
                                                     makeOpts(r30));
        CHECK(p1.ok && p1.lines[0].shots[0].materialIn == 45 && p1.lines[0].shots[0].offMs == 0);

        Storyboard::ShotInput sIdx;
        sIdx.media = "hit.mp4";
        sIdx.mediaLength = 300;
        sIdx.actionFrame = 90;
        sIdx.onWord = Storyboard::WordRef::byIndex(2);
        const Storyboard::Plan p2 = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {sIdx}}},
                                                     makeOpts(r30));
        CHECK(p2.ok && p2.lines[0].shots[0].word == "for" && p2.lines[0].shots[0].materialIn == 72
              && p2.lines[0].shots[0].offMs == 0);
    }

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

void testActionMissNotes()
{
    std::printf("pure: action miss notes (|off_ms| > 150, why, <=4 words within 80 ms, duplicate words, none)\n");
    const FrameRate r30{30, 1};

    // Within 150 ms: no note
    {
        const QVector<TranscriptWord> words{w(200, 600, "Wait"), w(600, 1200, "now")};
        Storyboard::ShotInput s;
        s.media = "ok.mp4";
        s.mediaLength = 300;
        s.actionFrame = 14; // 467 ms vs word "now" at 600 ms -> -133 ms (<= 150 ms)
        s.onWord = Storyboard::WordRef::byText("now");
        const Storyboard::Plan p = Storyboard::plan({{"Wait now", 60, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(std::abs(sp.offMs) <= 150);
            CHECK(sp.missNote.isEmpty());
            CHECK(sp.onSuggestions.isEmpty());
        }
    }

    // Clamped at start (clip starts too late): offMs = -1000, word "for" at 520 ms lands within 80 ms
    {
        const QVector<TranscriptWord> words{
            w(150, 480, "Wait"), w(520, 880, "for"), w(900, 1450, "the"), w(1500, 2200, "boom!")};
        Storyboard::ShotInput s;
        s.media = "early.mp4";
        s.mediaLength = 300;
        s.actionFrame = 15; // 500 ms -> earliest & latest reachable when targeting 1500 ms
        const Storyboard::Plan p = Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK_EQ(sp.offMs, -1000);
            CHECK(sp.missNote.contains("line 1"));
            CHECK(sp.missNote.contains("1000 ms"));
            CHECK(sp.missNote.contains("clip starts too late"));
            CHECK(sp.missNote.contains("\"Wait\"") && sp.missNote.contains("\"for\""));
            CHECK_EQ(sp.onSuggestions, QStringList({"\"Wait\"", "\"for\""}));
            // Re-planning with either suggested word actually lands within 80 ms
            for (const QString& wText : {QString("Wait"), QString("for")}) {
                s.onWord = Storyboard::WordRef::byText(wText);
                const Storyboard::Plan fixed =
                    Storyboard::plan({{"Wait for the boom!", 90, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
                CHECK(fixed.ok && std::abs(fixed.lines[0].shots[0].offMs) <= 80);
            }
        }
    }

    // Clamped at end (clip ends too early): media 120f (4.0s), slot 105f (3.5s), action at 114f (3.8s)
    // Reachable action timeline times: [3.3s, 3.8s]; word "end" at 3320 ms is within 80 ms
    {
        const QVector<TranscriptWord> words{
            w(200, 800, "Wait"), w(1500, 2200, "middle"), w(3320, 3450, "end")};
        Storyboard::ShotInput s;
        s.media = "late.mp4";
        s.mediaLength = 120;
        s.actionFrame = 114;
        s.onWord = Storyboard::WordRef::byText("middle");
        const Storyboard::Plan p = Storyboard::plan({{"Wait middle end", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK_EQ(sp.offMs, 1800);
            CHECK(sp.missNote.contains("line 1"));
            CHECK(sp.missNote.contains("1800 ms"));
            CHECK(sp.missNote.contains("clip ends too early"));
            CHECK(sp.missNote.contains("\"end\""));
            s.onWord = Storyboard::WordRef::byText("end");
            const Storyboard::Plan fixed =
                Storyboard::plan({{"Wait middle end", 90, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
            CHECK(fixed.ok && std::abs(fixed.lines[0].shots[0].offMs) <= 80);
        }
    }

    // At most 4 suggestions when many words land within 80 ms (media 180f, slot 105f, action 60f -> reachable [0..2.0s])
    {
        const QVector<TranscriptWord> words{
            w(200, 450, "one"),  w(500, 750, "two"),   w(800, 1050, "three"),
            w(1100, 1350, "four"), w(1400, 1650, "five"), w(1700, 1950, "six"), w(2600, 2900, "seven")};
        Storyboard::ShotInput s;
        s.media = "many.mp4";
        s.mediaLength = 180;
        s.actionFrame = 60; // 2.0 s -> max reachable 2.0 s, target "seven" at 2.6 s -> offMs = -600
        const Storyboard::Plan p = Storyboard::plan(
            {{"one two three four five six seven", 90, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK_EQ(sp.offMs, -600);
            CHECK_EQ(int(sp.onSuggestions.size()), 4);
            for (const QString& sug : sp.onSuggestions) CHECK(sp.missNote.contains(sug));
        }
    }

    // Duplicate word: "the" appears at word 1 (100 ms) and word 4 (1200 ms); only word 4 is reachable -> suggests 4
    {
        const QVector<TranscriptWord> words{
            w(100, 300, "the"), w(350, 600, "big"), w(650, 900, "dog"), w(1200, 1500, "the"), w(2400, 2800, "end")};
        Storyboard::ShotInput s;
        s.media = "dup.mp4";
        s.mediaLength = 110;
        s.actionFrame = 42; // 1.4 s; maxMatIn = 5 -> reachable [1.233 s, 1.400 s] -> only word 4 (1200 ms, 33 ms off)
        s.onWord = Storyboard::WordRef::byText("end");
        const Storyboard::Plan p = Storyboard::plan(
            {{"the big dog the end", 90, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(std::abs(sp.offMs) > 150);
            CHECK_EQ(sp.onSuggestions, QStringList({"4"}));
            CHECK(sp.missNote.contains("4"));
            s.onWord = Storyboard::WordRef::byIndex(4);
            const Storyboard::Plan fixed =
                Storyboard::plan({{"the big dog the end", 90, words, std::nullopt, std::nullopt, {s}}}, makeOpts(r30));
            CHECK(fixed.ok && std::abs(fixed.lines[0].shots[0].offMs) <= 80);
        }
    }

    // No word in the line lands within 80 ms
    {
        const QVector<TranscriptWord> words{w(600, 1200, "late"), w(1500, 2200, "words")};
        Storyboard::ShotInput s;
        s.media = "tiny.mp4";
        s.mediaLength = 300;
        s.actionFrame = 3; // 100 ms -> earliest word is 600 ms (500 ms away)
        const Storyboard::Plan p = Storyboard::plan({{"late words", 90, words, std::nullopt, std::nullopt, {s}}},
                                                    makeOpts(r30));
        if (CHECK(p.ok)) {
            const Storyboard::ShotPlan& sp = p.lines[0].shots[0];
            CHECK(sp.onSuggestions.isEmpty());
            CHECK(!sp.missNote.isEmpty());
            CHECK(sp.missNote.contains("no word"));
        }
    }
}

void testSfxPlanning()
{
    std::printf("pure: sfx timing (default action, explicit at:action/start, on word, errors)\n");
    const FrameRate r30{30, 1};
    const QVector<TranscriptWord> words{
        w(200, 600, "Wait"), w(600, 900, "for"), w(900, 1500, "the"), w(1500, 2200, "boom!")};

    // Line 1 has action on "boom!" (1.5s) -> default sfx lands on action (1.5s), explicit at:"start" lands at 0.0s,
    // explicit on:"for" lands at 0.6s.
    // Line 2 has no action (starts at 96 frames = 3.2s) -> default sfx lands at line start (3.2s).
    Storyboard::LineInput l1;
    l1.text = "Wait for the boom!";
    l1.speechFrames = 90;
    l1.words = words;
    Storyboard::ShotInput sh1;
    sh1.media = "hit.mp4";
    sh1.mediaLength = 300;
    sh1.actionFrame = 90;
    l1.shots = {sh1};
    l1.sfx << Storyboard::SfxInput{"impact", {}, Storyboard::SfxInput::At::Default, std::nullopt}
           << Storyboard::SfxInput{"whoosh", {}, Storyboard::SfxInput::At::Start, -6.0}
           << Storyboard::SfxInput{"click", Storyboard::WordRef::byText("for"), Storyboard::SfxInput::At::Default, std::nullopt};

    Storyboard::LineInput l2;
    l2.holdFrames = 60;
    l2.shots = {{"still.png", 150, true}};
    l2.sfx << Storyboard::SfxInput{"hit", {}, Storyboard::SfxInput::At::Default, std::nullopt};

    const Storyboard::Plan p = Storyboard::plan({l1, l2}, makeOpts(r30));
    if (!CHECK(p.ok)) {
        std::printf("       error: %s\n", qPrintable(p.error));
        return;
    }
    if (CHECK_EQ(int(p.sfx.size()), 4)) {
        CHECK_EQ(p.sfx[0].lineNumber, 1);
        CHECK_EQ(p.sfx[0].target, QString("action"));
        CHECK(std::abs(p.sfx[0].atSeconds - p.lines[0].shots[0].actionAtSeconds) < 1e-6);

        CHECK_EQ(p.sfx[1].lineNumber, 1);
        CHECK_EQ(p.sfx[1].target, QString("start"));
        CHECK(std::abs(p.sfx[1].atSeconds - 0.0) < 1e-6);
        CHECK(p.sfx[1].db.has_value() && std::abs(*p.sfx[1].db - (-6.0)) < 1e-6);

        CHECK_EQ(p.sfx[2].lineNumber, 1);
        CHECK_EQ(p.sfx[2].target, QString("for"));
        CHECK(std::abs(p.sfx[2].atSeconds - 0.6) < 0.001);

        CHECK_EQ(p.sfx[3].lineNumber, 2);
        CHECK_EQ(p.sfx[3].target, QString("start"));
        CHECK(std::abs(p.sfx[3].atSeconds - double(p.lines[1].fromFrame) / 30.0) < 1e-6);
    }

    // Error: at:"action" on a line with no action
    Storyboard::LineInput badAction = l2;
    badAction.sfx = {Storyboard::SfxInput{"hit", {}, Storyboard::SfxInput::At::Action, std::nullopt}};
    CHECK(!Storyboard::plan({badAction}, makeOpts(r30)).ok);

    // Error: both on and at
    Storyboard::LineInput badBoth = l1;
    badBoth.sfx = {Storyboard::SfxInput{"hit", Storyboard::WordRef::byText("for"), Storyboard::SfxInput::At::Start, std::nullopt}};
    CHECK(!Storyboard::plan({badBoth}, makeOpts(r30)).ok);

    // Error: missing word in sfx.on lists the line's words
    Storyboard::LineInput badWord = l1;
    badWord.sfx = {Storyboard::SfxInput{"hit", Storyboard::WordRef::byText("nope"), Storyboard::SfxInput::At::Default, std::nullopt}};
    const Storyboard::Plan pBad = Storyboard::plan({badWord}, makeOpts(r30));
    CHECK(!pBad.ok && pBad.error.contains("boom!"));
}

void testStressPlanning()
{
    std::printf("pure: lines[].stress resolution (text, duplicates, 1-based index, errors)\n");
    const FrameRate r30{30, 1};
    const QVector<TranscriptWord> words{
        w(100, 300, "No,"), w(350, 600, "wait,"), w(650, 900, "no!")};
    Storyboard::LineInput li;
    li.text = "No, wait, no!";
    li.speechFrames = 45;
    li.words = words;
    li.shots = {{"a.mp4", 200, false}};
    li.stress = {Storyboard::WordRef::byText("no")};
    const Storyboard::Plan p = Storyboard::plan({li}, makeOpts(r30));
    if (CHECK(p.ok)) {
        // Both occurrences of "no" matched (case & punctuation insensitive)
        CHECK_EQ(p.lines[0].stressedWords, (QVector<int>{0, 2}));
    }

    // By 1-based index
    li.stress = {Storyboard::WordRef::byIndex(2)};
    const Storyboard::Plan p2 = Storyboard::plan({li}, makeOpts(r30));
    if (CHECK(p2.ok)) CHECK_EQ(p2.lines[0].stressedWords, (QVector<int>{1}));

    // Unknown word fails and lists line words
    li.stress = {Storyboard::WordRef::byText("missing")};
    const Storyboard::Plan pBad = Storyboard::plan({li}, makeOpts(r30));
    CHECK(!pBad.ok && pBad.error.contains("wait,"));

    // Stress on silent beat fails
    Storyboard::LineInput silent;
    silent.holdFrames = 30;
    silent.shots = {{"still.png", 150, true}};
    silent.stress = {Storyboard::WordRef::byText("hi")};
    CHECK(!Storyboard::plan({silent}, makeOpts(r30)).ok);
}

void testMusicPlanning()
{
    std::printf("pure: music sections, hard stops, loopSlices, computeMusicGain, errors\n");
    const FrameRate r30{30, 1};
    QVector<Storyboard::LineInput> lines;
    for (int i = 0; i < 5; ++i) {
        Storyboard::LineInput li;
        li.holdFrames = 60; // 2s each -> [0,60), [60,120), [120,180), [180,240), [240,300)
        li.shots = {{"s.png", 150, true}};
        lines << li;
    }

    // Two sections with a deliberate stop on line 3: lines 1..2 lofi, line 3 silence, lines 4..5 hype
    QVector<Storyboard::MusicInput> mus;
    mus << Storyboard::MusicInput{1, 2, "lofi", {}, std::nullopt, 1}
        << Storyboard::MusicInput{4, std::nullopt, "hype", {}, std::nullopt, 2};
    const Storyboard::Plan p = Storyboard::plan(lines, makeOpts(r30), mus);
    if (CHECK(p.ok) && CHECK_EQ(int(p.music.size()), 2)) {
        CHECK_EQ(p.music[0].fromLine, 1);
        CHECK_EQ(p.music[0].toLine, 2);
        CHECK_EQ(p.music[0].fromFrame, 0);
        CHECK_EQ(p.music[0].toFrame, 120);
        CHECK_EQ(p.music[1].fromLine, 4);
        CHECK_EQ(p.music[1].toLine, 5);
        CHECK_EQ(p.music[1].fromFrame, 180);
        CHECK_EQ(p.music[1].toFrame, 300);
    }

    // Default to_line runs up to the next section
    QVector<Storyboard::MusicInput> adj;
    adj << Storyboard::MusicInput{1, std::nullopt, "lofi", {}, std::nullopt, 1}
        << Storyboard::MusicInput{3, std::nullopt, "funk", {}, std::nullopt, 1};
    const Storyboard::Plan pAdj = Storyboard::plan(lines, makeOpts(r30), adj);
    if (CHECK(pAdj.ok) && CHECK_EQ(int(pAdj.music.size()), 2)) {
        CHECK_EQ(pAdj.music[0].toLine, 2);
        CHECK_EQ(pAdj.music[0].toFrame, pAdj.music[1].fromFrame);
        CHECK_EQ(pAdj.music[1].toLine, 5);
    }

    // loopSlices: cut to length (1 slice) and looped (3 slices)
    const QVector<Storyboard::MediaSlice> cut = Storyboard::loopSlices(60, 100, 200);
    if (CHECK_EQ(int(cut.size()), 1)) {
        CHECK_EQ(cut[0].timelineStart, 60);
        CHECK_EQ(cut[0].materialIn, 0);
        CHECK_EQ(cut[0].materialOut, 39);
    }
    const QVector<Storyboard::MediaSlice> looped = Storyboard::loopSlices(10, 125, 50);
    if (CHECK_EQ(int(looped.size()), 3)) {
        CHECK_EQ(looped[0].timelineStart, 10);
        CHECK_EQ(looped[0].materialOut, 49);
        CHECK_EQ(looped[1].timelineStart, 60);
        CHECK_EQ(looped[1].materialOut, 49);
        CHECK_EQ(looped[2].timelineStart, 110);
        CHECK_EQ(looped[2].materialOut, 14); // 15 frames: 110..125
    }

    // computeMusicGain: targets 10 LU under voice while ducked (midpoint of 8..12 LU)
    const Storyboard::DuckGain g1 = Storyboard::computeMusicGain(-18.0, -16.0);
    CHECK(std::abs((-16.0 + g1.baseDb + g1.duckDb) - (-28.0)) < 0.2);
    CHECK(g1.duckDb < 0.0);
    const Storyboard::DuckGain g2 = Storyboard::computeMusicGain(-10.0, -22.0);
    CHECK(std::abs((-22.0 + g2.baseDb + g2.duckDb) - (-20.0)) < 0.2);

    // Validation errors: overlap, out of range, inverted range, both mood & media, neither
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{1, 3, "lofi", {}, std::nullopt, 1}, {3, 5, "hype", {}, std::nullopt, 1}}).ok);
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{0, 2, "lofi", {}, std::nullopt, 1}}).ok);
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{6, std::nullopt, "lofi", {}, std::nullopt, 1}}).ok);
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{3, 2, "lofi", {}, std::nullopt, 1}}).ok);
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{1, 2, "lofi", "a.wav", std::nullopt, 1}}).ok);
    CHECK(!Storyboard::plan(lines, makeOpts(r30), {{1, 2, {}, {}, std::nullopt, 1}}).ok);
}

void testSlowDownAndTooShort()
{
    std::printf("pure: slow down only as needed, never below 0.7, too short error, images\n");
    const FrameRate r30{30, 1};
    const QVector<TranscriptWord> words{w(100, 1000, "Hello")};

    {
        const Storyboard::Plan p = Storyboard::plan(
            {{"Hello", 85, words, std::nullopt, std::nullopt, {{"a.mp4", 100, false}}}}, makeOpts(r30));
        CHECK(p.ok && std::abs(p.lines[0].shots[0].speed - 1.0) < 1e-6);
    }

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

    {
        QVector<Storyboard::LineInput> lines;
        lines << Storyboard::LineInput{"One", 30, {w(0, 500, "One")}, std::nullopt, std::nullopt, {{"ok.mp4", 120, false}}}
              << Storyboard::LineInput{"Two", 85, words, std::nullopt, std::nullopt, {{"short.mp4", 69, false}}};
        const Storyboard::Plan p = Storyboard::plan(lines, makeOpts(r30));
        CHECK(!p.ok);
        CHECK(p.error.contains("2"));
        CHECK(p.error.contains("3.33"));
        CHECK(p.error.contains("2.30"));
    }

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
    CHECK_EQ(p.lines[1].shots[1].materialIn, 45);
    CHECK_EQ(p.lines[1].shots[1].offMs, 0);
    CHECK_EQ(p.lines[1].shots[1].word, QString("jump!"));

    Storyboard::ShotInput bad = s1;
    bad.fromWord = {};
    const Storyboard::Plan pBad = Storyboard::plan({{"Open the door and jump!", 90, words, std::nullopt, std::nullopt, {s0, bad}}},
                                                   makeOpts(r30));
    CHECK(!pBad.ok);
}

void testVoiceTrimAndMaxGap()
{
    std::printf("pure: recording lead/tail trim (40 ms) and max_gap shortening\n");
    const double fps = 30.0;

    // Helper: build 10 ms levels vector from alternating (ms, audible) pairs
    const auto makeLevels = [](const QVector<QPair<int, bool>>& segs) {
        QVector<double> out;
        for (const auto& [ms, loud] : segs)
            for (int k = 0; k < ms / 10; ++k) out << (loud ? -10.0 : -120.0);
        return out;
    };

    // 1. Lead-in & tail trim (keep 40 ms), no max_gap
    {
        // 500 ms quiet + 1000 ms loud + 500 ms quiet = 2000 ms (60 frames at 30 fps)
        const QVector<double> lv = makeLevels({{500, false}, {1000, true}, {500, false}});
        const QVector<TranscriptWord> srcWords{w(550, 950, "Hello"), w(1000, 1450, "world")};
        const Storyboard::VoiceEditResult res = Storyboard::editVoiceRange(
            "rec.wav", 60, lv, 10, 0, 2000, fps, true, 0, "Hello world", srcWords, true);
        if (CHECK_EQ(int(res.clips.size()), 1)) {
            CHECK_EQ(res.clips[0].startFrame, 0);
            // 460 ms -> frame 14, 1540 ms -> frame 46 (inclusive out = 45) -> length 32 frames (~1067 ms)
            CHECK(std::abs(res.clips[0].materialIn - 14) <= 1);
            CHECK(std::abs(res.clips[0].materialOut - 45) <= 1);
            CHECK_EQ(res.clips[0].fadeIn, 0);
            CHECK_EQ(res.clips[0].fadeOut, 0);
            CHECK_EQ(res.totalFrames, res.clips[0].materialOut - res.clips[0].materialIn + 1);
        }
        if (CHECK_EQ(int(res.words.size()), 2)) {
            // Shifted earlier by ~460 ms (frame-aligned ~467 ms)
            CHECK(std::abs(res.words[0].from - 83) <= 20);
            CHECK(std::abs(res.words[1].from - 533) <= 20);
        }
    }

    // 2. max_gap = 400 ms shortens a 1500 ms internal pause into 2 clips with short fades
    {
        // 300 quiet + 800 loud + 1500 quiet + 700 loud + 300 quiet = 3600 ms (108 frames at 30 fps)
        const QVector<double> lv = makeLevels({{300, false}, {800, true}, {1500, false}, {700, true}, {300, false}});
        const QVector<TranscriptWord> srcWords{w(350, 1050, "First"), w(2650, 3250, "second")};
        const Storyboard::VoiceEditResult res = Storyboard::editVoiceRange(
            "rec.wav", 108, lv, 10, 0, 3600, fps, true, 400, "First second", srcWords, true);
        if (CHECK_EQ(int(res.clips.size()), 2)) {
            CHECK_EQ(res.clips[0].startFrame, 0);
            const int len0 = res.clips[0].materialOut - res.clips[0].materialIn + 1;
            const int len1 = res.clips[1].materialOut - res.clips[1].materialIn + 1;
            CHECK_EQ(res.clips[1].startFrame, len0); // back-to-back, no gap
            CHECK_EQ(res.totalFrames, len0 + len1);
            // Cut is in the quiet stretch: clip 0 ends around 1300 ms (frame 39), clip 1 starts around 2400 ms (frame 72)
            CHECK(res.clips[0].materialOut >= 33 && res.clips[0].materialOut <= 42);
            CHECK(res.clips[1].materialIn >= 68 && res.clips[1].materialIn <= 78);
            // Short fades on the internal cut so nothing clicks
            CHECK(res.clips[0].fadeOut > 0);
            CHECK(res.clips[1].fadeIn > 0);
            // Total shortened length: ~40 + 800 + 400 + 700 + 40 = 1980 ms (~59 frames)
            CHECK(std::abs(res.totalMs - 1980) <= 60);
        }
        if (CHECK_EQ(int(res.words.size()), 2)) {
            // Word 2 moved earlier by ~1100 ms (from 2650 - 260 = 2390 ms down to ~1290 ms)
            CHECK(std::abs(res.words[0].from - 90) <= 30);
            CHECK(std::abs(res.words[1].from - 1290) <= 45);
        }
    }

    {
        const auto lv = makeLevels({{810, true}, {780, false}, {810, true}});
        const auto res = Storyboard::editVoiceRange("rec.wav", 60, lv, 10, 0, 2400, 25, true, 10,
            "hello world", {w(300, 810, "hello"), w(1590, 2100, "world")}, true);
        if (CHECK_EQ(res.clips.size(), 2)) {
            CHECK_EQ(res.clips[0].materialOut, 20);
            CHECK_EQ(res.clips[1].materialIn, 39);
            CHECK_EQ(res.clips[0].fadeOut, 0);
            CHECK_EQ(res.clips[1].fadeIn, 0);
        }
    }

    // 3. Internal gap <= max_gap is NOT cut
    {
        const QVector<double> lv = makeLevels({{200, false}, {600, true}, {250, false}, {600, true}, {200, false}});
        const Storyboard::VoiceEditResult res = Storyboard::editVoiceRange(
            "rec.wav", 56, lv, 10, 0, 1850, fps, true, 400, "One two", {}, false);
        CHECK_EQ(int(res.clips.size()), 1);
        CHECK_EQ(res.clips[0].fadeIn, 0);
        CHECK_EQ(res.clips[0].fadeOut, 0);
    }

    // 4. Two long internal gaps -> 3 back-to-back clips, each internal cut faded
    {
        const QVector<double> lv = makeLevels(
            {{100, false}, {500, true}, {1000, false}, {500, true}, {1200, false}, {500, true}, {100, false}});
        const Storyboard::VoiceEditResult res = Storyboard::editVoiceRange(
            "rec.wav", 117, lv, 10, 0, 3900, fps, true, 300, "One two three", {}, false);
        if (CHECK_EQ(int(res.clips.size()), 3)) {
            CHECK(res.clips[0].fadeOut > 0);
            CHECK(res.clips[1].fadeIn > 0 && res.clips[1].fadeOut > 0);
            CHECK(res.clips[2].fadeIn > 0);
            CHECK(res.totalMs < 2400);
        }
    }
}

void testSpeechRate()
{
    std::printf("pure: per-line speech_rate (syllables/s, ignores pause, silent beat omitted)\n");
    const FrameRate r30{30, 1};
    // Spoken line with words spanning 1.0 s ("Hello world" = 3 syllables) + 2.0 s pause after -> 3.0 syl/s
    Storyboard::LineInput l1;
    l1.text = "Hello world";
    l1.speechFrames = 45; // 1.5 s file with lead/tail
    l1.words = {w(100, 600, "Hello"), w(600, 1100, "world")}; // 1.0 s spoken span
    l1.pauseFrames = 60; // 2.0 s pause must not dilute speech_rate
    l1.shots = {{"a.mp4", 300, false}};

    // Spoken line without words (fallback to speechFrames / fps): "Geschwindigkeit" = 4 syl / 1.0 s = 4.0
    Storyboard::LineInput l2;
    l2.text = "Geschwindigkeit";
    l2.speechFrames = 30;
    l2.shots = {{"b.mp4", 300, false}};

    // Silent beat -> speechRate == 0
    Storyboard::LineInput l3;
    l3.holdFrames = 60;
    l3.shots = {{"c.png", 150, true}};

    const Storyboard::Plan p = Storyboard::plan({l1, l2, l3}, makeOpts(r30));
    if (CHECK(p.ok) && CHECK_EQ(int(p.lines.size()), 3)) {
        CHECK(std::abs(p.lines[0].speechRate - 3.0) < 0.01);
        CHECK(std::abs(p.lines[1].speechRate - 4.0) < 0.01);
        CHECK_EQ(p.lines[2].speechRate, 0.0);
    }
    // An apostrophe does not split a word
    CHECK_EQ(Speech::countSyllables("don't"), 1);
    CHECK_EQ(Speech::countSyllables(QString::fromUtf8("geht\u2019s")), 1);
}

void testSingleAudioSplit()
{
    std::printf("pure: single audio split by script (ScriptAlign) and by pauses (without whisper)\n");
    const auto makeLevels = [](const QVector<QPair<int, bool>>& segs) {
        QVector<double> out;
        for (const auto& [ms, loud] : segs)
            for (int k = 0; k < ms / 10; ++k) out << (loud ? -10.0 : -120.0);
        return out;
    };

    // 1. ScriptAlign split: 3 lines with quiet stretches between them, fuzzy whisper typo, cuts in middle of quiet stretch
    {
        // 200 quiet + 900 line1 + 800 quiet + 1000 line2 + 600 quiet + 900 line3 + 200 quiet = 4600 ms
        const QVector<double> lv = makeLevels(
            {{200, false}, {900, true}, {800, false}, {1000, true}, {600, false}, {900, true}, {200, false}});
        const QVector<TranscriptWord> measured{
            w(220, 480, "First"),  w(500, 750, "line"),  w(780, 1080, "opens."),
            w(1920, 2250, "second"), w(2280, 2560, "beatt"), w(2600, 2880, "hits"),
            w(3520, 3800, "Third"), w(3830, 4080, "ends"), w(4100, 4380, "it.")
        };
        const QVector<Storyboard::SpokenLineRef> lines{
            {1, "First line opens."},
            {3, "Second beat hits!"}, // line 2 could be a silent beat
            {4, "Third ends it."}
        };
        const Storyboard::AudioSplitResult res = Storyboard::splitAudioByScript(lines, measured, lv, 10, 4600);
        if (CHECK(res.ok) && CHECK_EQ(int(res.lines.size()), 3)) {
            CHECK_EQ(res.lines[0].fromMs, qint64(0));
            // Cut 1 in middle of [1100..1900] -> ~1500 ms (never inside any word!)
            CHECK(res.lines[0].toMs >= 1450 && res.lines[0].toMs <= 1550);
            CHECK_EQ(res.lines[1].fromMs, res.lines[0].toMs);
            // Cut 2 in middle of [2900..3500] -> ~3200 ms
            CHECK(res.lines[1].toMs >= 3150 && res.lines[1].toMs <= 3250);
            CHECK_EQ(res.lines[2].fromMs, res.lines[1].toMs);
            CHECK_EQ(res.lines[2].toMs, qint64(4600));
            // Each line got its exact 3 measured words
            CHECK_EQ(int(res.lines[0].words.size()), 3);
            CHECK_EQ(int(res.lines[1].words.size()), 3);
            CHECK_EQ(int(res.lines[2].words.size()), 3);
        }

        // A line's first word heard as something else still belongs to that line
        QVector<TranscriptWord> misheard = measured;
        misheard[3].text = "banana";
        const Storyboard::AudioSplitResult mis = Storyboard::splitAudioByScript(
            {{1, "First line opens."}, {2, "Second beat hits here."}},
            {measured[0], measured[1], measured[2], misheard[3], measured[4], measured[5], w(2900, 3000, "here")},
            lv, 10, 4600);
        if (CHECK(mis.ok)) CHECK_EQ(int(mis.lines[1].words.size()), 4);

        // Stretched whisper word.to == nextWord.from still cuts strictly in quiet stretch, never inside a word
        QVector<TranscriptWord> stretched = measured;
        stretched[2].to = stretched[3].from; // 1080 -> 1920
        stretched[5].to = stretched[6].from; // 2880 -> 3520
        const Storyboard::AudioSplitResult resSt = Storyboard::splitAudioByScript(lines, stretched, lv, 10, 4600);
        if (CHECK(resSt.ok) && CHECK_EQ(int(resSt.lines.size()), 3)) {
            CHECK(resSt.lines[0].toMs >= 1080 && resSt.lines[0].toMs <= 1920);
            CHECK(resSt.lines[1].toMs >= 2880 && resSt.lines[1].toMs <= 3520);
        }

        // Missing line text -> error with line number, its text, and what was heard there
        const QVector<Storyboard::SpokenLineRef> missingLines{
            {1, "First line opens."},
            {2, "Completely absent sentence."},
            {3, "Third ends it."}
        };
        const Storyboard::AudioSplitResult miss = Storyboard::splitAudioByScript(missingLines, measured, lv, 10, 4600);
        CHECK(!miss.ok);
        CHECK(miss.error.contains("2"));
        CHECK(miss.error.contains("Completely absent sentence."));
        CHECK(miss.error.contains("second") || miss.error.contains("beatt"));
    }

    // 2. Duplicate short lines matched in order
    {
        const QVector<TranscriptWord> dupWords{
            w(100, 400, "Stop."), w(900, 1200, "Middle"), w(1250, 1500, "part."), w(2100, 2400, "Stop.")};
        const QVector<Storyboard::SpokenLineRef> dupLines{
            {1, "Stop."}, {2, "Middle part."}, {3, "Stop."}};
        const Storyboard::AudioSplitResult res = Storyboard::splitAudioByScript(dupLines, dupWords, {}, 10, 2600);
        if (CHECK(res.ok) && CHECK_EQ(int(res.lines.size()), 3)) {
            CHECK(res.lines[0].toMs >= 400 && res.lines[0].toMs <= 900);
            CHECK(res.lines[1].toMs >= 1500 && res.lines[1].toMs <= 2100);
        }
    }

    // 3. Pause-based split without whisper: clear longest pauses succeed; ambiguous or too few fail with advice
    {
        // 3 lines: two 900 ms inter-line pauses + one 200 ms intra-line pause inside line 2 -> CLEAR!
        const QVector<double> lvClear = makeLevels(
            {{200, false}, {800, true}, {900, false}, {400, true}, {200, false}, {400, true}, {850, false}, {800, true}, {200, false}});
        const Storyboard::AudioSplitResult ok = Storyboard::splitAudioByPauses(lvClear, 10, 4750, 3);
        if (CHECK(ok.ok) && CHECK_EQ(int(ok.lines.size()), 3)) {
            // Cut 1 at middle of [1000..1900] = 1450 ms
            CHECK(std::abs(ok.lines[0].toMs - 1450) <= 20);
            // Cut 2 at middle of [2900..3750] = 3325 ms
            CHECK(std::abs(ok.lines[1].toMs - 3325) <= 20);
            CHECK_EQ(ok.lines[2].toMs, qint64(4750));
        }

        // Single spoken line -> 0 splits needed -> succeeds
        const Storyboard::AudioSplitResult one = Storyboard::splitAudioByPauses(lvClear, 10, 4750, 1);
        CHECK(one.ok && one.lines.size() == 1 && one.lines[0].fromMs == 0 && one.lines[0].toMs == 4750);

        // Ambiguous: 3 equal 600 ms pauses for 3 lines (need 2, not clearly longer than the 3rd) -> ERROR
        const QVector<double> lvAmb = makeLevels(
            {{100, false}, {500, true}, {600, false}, {500, true}, {600, false}, {500, true}, {600, false}, {500, true}, {100, false}});
        const Storyboard::AudioSplitResult amb = Storyboard::splitAudioByPauses(lvAmb, 10, 4000, 3);
        CHECK(!amb.ok);
        CHECK(amb.error.contains("whisper", Qt::CaseInsensitive));
        CHECK(amb.error.contains("audio", Qt::CaseInsensitive));

        // Too few pauses: only 1 pause for 3 lines -> ERROR
        const QVector<double> lvFew = makeLevels({{100, false}, {800, true}, {800, false}, {800, true}, {100, false}});
        const Storyboard::AudioSplitResult few = Storyboard::splitAudioByPauses(lvFew, 10, 2600, 3);
        CHECK(!few.ok);
        CHECK(few.error.contains("whisper", Qt::CaseInsensitive));
        CHECK(few.error.contains("audio", Qt::CaseInsensitive));
    }
}

void testFrameRates30And2997()
{
    std::printf("pure: frame rates 30 and 29.97\n");
    for (const FrameRate& rate : {FrameRate{30, 1}, FrameRate{30000, 1001}}) {
        const double fps = rate.fps();
        QVector<Storyboard::LineInput> lines;
        for (int i = 0; i < 4; ++i) {
            Storyboard::ShotInput sh;
            sh.media = QString("c%1.mp4").arg(i);
            sh.mediaLength = 400;
            if (i == 3) sh.actionFrame = int(std::lround(3.0 * fps));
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
        for (int i = 0; i + 1 < p.lines.size(); ++i) CHECK_EQ(p.lines[i].toFrame, p.lines[i + 1].fromFrame);
        const Storyboard::ShotPlan& sp = p.lines[3].shots[0];
        const double oneFrameMs = 1000.0 / fps;
        if (!CHECK(std::abs(sp.offMs) < oneFrameMs))
            std::printf("       fps %.3f offMs=%d (one frame %.2f ms)\n", fps, sp.offMs, oneFrameMs);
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

void writeBlankProject(const QString& path, FrameRate rate = {30, 1})
{
    ProjectData d;
    d.format = {320, 180, rate};
    d.timeline.video.resize(1);
    d.timeline.audio.resize(1);
    QFile f(path);
    CHECK(f.open(QIODevice::WriteOnly));
    f.write(ProjectFile::toJson(d, path));
    f.close();
}

void testCliStoryboardOp(const QString& dir, const QString& voice, const QString& log)
{
    std::printf("op: six generated clips -> gapless, picture-only, sound:true, occupied, wrong word, captions, undo, prepareSpeech, plan\n");
    if (!Check::haveFfmpeg()) return;

    // Generate six short 5-second video clips with both picture and audio
    QStringList clips;
    for (int i = 0; i < 6; ++i) {
        const QString p = Check::makeMedia(
            QDir(dir).filePath(QString("clip%1.mp4").arg(i + 1)),
            {"-f", "lavfi", "-i", QString("color=c=#%1%2%3:s=320x180:r=30:d=5").arg(30 + i * 30, 2, 16, QChar('0'))
                                      .arg(80 + i * 20, 2, 16, QChar('0')).arg(140 - i * 15, 2, 16, QChar('0')),
             "-f", "lavfi", "-i", QString("sine=frequency=%1:duration=5").arg(300 + i * 50),
             "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
        if (!CHECK(!p.isEmpty())) return;
        clips << p;
    }
    // Also a still image for silent beat / image test
    const QString stillPath = QDir(dir).filePath("card.png");
    QImage img(320, 180, QImage::Format_RGB32);
    img.fill(Qt::darkBlue);
    CHECK(img.save(stillPath));

    const QStringList texts{
        "First sentence opens the story.",
        "Second beat builds the tension.",
        "Third moment drops the hammer!",
        "Fourth cut shows the reaction.",
        "Fifth line turns the whole thing.",
        "Sixth line lands the ending."
    };

    // ---- 1. Six lines with six generated clips: gapless V1, picture-only by default, captions track, notes ----
    const QString proj1 = QDir(dir).filePath("story6.schneidi");
    writeBlankProject(proj1);
    QJsonArray lines6;
    for (int i = 0; i < 6; ++i) {
        QJsonObject l{{"text", texts[i]}, {"media", clips[i]}};
        if (i == 2) {
            l["action"] = "2.5s";
            l["on"] = "hammer";
            l["pause"] = 0.6;
        }
        lines6 << l;
    }
    const QJsonObject op6{{"op", "storyboard"}, {"lines", lines6}, {"voice", voice}, {"captions", "karaoke"}, {"max_words", 3}};
    QJsonObject res = runCmd("edit", {{"project", proj1}, {"ops", QJsonArray{op6}}});
    const QJsonObject sbNote = findStoryboardNote(res);
    CHECK(sbNote.value("length_s").toDouble() > 8.0);
    // The lines as one text to test the story on a reader, and that the voice is a stand-in
    {
        QStringList told;
        for (const QJsonValue& l : lines6) told << l.toObject().value("text").toString();
        const QJsonObject st = sbNote.value("story_test").toObject();
        CHECK_EQ(st.value("text").toString(), told.join(' '));
        CHECK(st.value("ask").toString().contains("why"));
        CHECK(sbNote.value("voice_note").toString().contains("lines[].audio"));
    }
    const QJsonArray noteLines = sbNote.value("lines").toArray();
    if (CHECK_EQ(int(noteLines.size()), 6)) {
        CHECK_EQ(noteLines[0].toObject().value("n").toInt(), 1);
        CHECK_EQ(noteLines[2].toObject().value("n").toInt(), 3);
        const QJsonObject shot2 = noteLines[2].toObject().value("shots").toArray().first().toObject();
        CHECK_EQ(shot2.value("word").toString(), QString("hammer!"));
        CHECK(std::abs(shot2.value("off_ms").toInt()) <= 34); // within 1 frame at 30 fps
    }

    // Load saved project and verify zero black frame ranges on V1, picture-only default, one voice track, one captions track
    {
        ProjectData back;
        QString err;
        if (!CHECK(ProjectFile::load(proj1, &back, &err))) return;
        const Timeline& tl = back.timeline;
        if (!CHECK(tl.video.size() >= 1) || !CHECK_EQ(int(tl.video[0].clips.size()), 6)) return;
        CHECK_EQ(tl.video[0].clips.first().start, 0);
        for (int i = 0; i + 1 < tl.video[0].clips.size(); ++i)
            CHECK_EQ(tl.video[0].clips[i].end(), tl.video[0].clips[i + 1].start);
        const int vEnd = tl.video[0].clips.last().end();
        const int tlEnd = TimelineOps::endFrame(tl);
        CHECK_EQ(vEnd, tlEnd); // picture runs all the way to the end (incl. tail)

        // ExportCheck must report ZERO "black" issues
        Project p;
        p.load(back);
        const QVector<ExportCheck::Issue> issues = ExportCheck::timeline(p.renderTimeline(), 0, tlEnd, p.format());
        int blackIssues = 0;
        for (const ExportCheck::Issue& is : issues)
            if (is.check == QLatin1String("black")) ++blackIssues;
        CHECK_EQ(blackIssues, 0);

        // Picture-only by default: ONLY the 6 voice clips on A1, NO clip audio from clips[0..5] anywhere
        CHECK_EQ(int(tl.audio.size()), 1);
        CHECK_EQ(int(tl.audio[0].clips.size()), 6);
        for (const Clip& ac : tl.audio[0].clips) {
            CHECK(!clips.contains(ac.mediaPath));
            CHECK(ac.mediaPath.endsWith(".wav"));
        }
        // Piper's silence before and after (the fake one: 0.2 s each) is trimmed to 40 ms, like a recording's
        const Clip& first = tl.audio[0].clips.first();
        CHECK(first.in >= 4 && first.in <= 6);
        CHECK(std::abs(first.length() - int(std::lround((0.06 * texts[0].size() + 0.08) * 30))) <= 2);
        if (CHECK_EQ(int(tl.subtitles.size()), 1)) CHECK(tl.subtitles[0].cues.first().start <= 3);
        // ONE subtitle track covering all 6 lines
        if (CHECK_EQ(int(tl.subtitles.size()), 1)) {
            const SubtitleTrack& st = tl.subtitles[0];
            CHECK(st.captions.mode == CaptionMode::Karaoke);
            CHECK(st.cues.size() >= 6);
            CHECK(st.cues.last().end <= vEnd + 1);
        }
    }

    // The help says that an sfx takes 'on' or 'at', not both
    CHECK(QJsonDocument(runCmd("help", {{"command", "edit"}, {"op", "storyboard"}})).toJson().contains("'on' or 'at'"));

    // Piper words that whisper heard differently ("whisper-span": spread over the span, not measured) protect no
    // pause: max_gap cuts it, as in a recording
    {
        const QString proj = QDir(dir).filePath("span.schneidi");
        const QJsonObject op{{"op", "storyboard"}, {"voice", voice}, {"captions", "word"}, {"max_gap", 0.3},
                             {"lines", QJsonArray{QJsonObject{{"text", "Before the gap and after."}, {"media", clips[0]}}}}};
        writeBlankProject(proj);
        runCmd("edit", {{"project", proj}, {"ops", QJsonArray{op}}});
        const QDir tts(Speech::folder(proj));
        const QStringList wavs = tts.entryList({"*before*.wav"}, QDir::Files);
        const QStringList sidecars = tts.entryList({"*before*.json"}, QDir::Files);
        if (CHECK_EQ(int(wavs.size()), 1) && CHECK_EQ(int(sidecars.size()), 1)) {
            writeSegmentedWav(tts.filePath(wavs[0]), 22050, {{0.2, false}, {0.8, true}, {1.5, false}, {0.8, true}, {0.2, false}});
            QJsonArray words;
            const QStringList said{"Before", "the", "gap", "and", "after."};
            for (int i = 0; i < said.size(); ++i)
                words << QJsonObject{{"from", 200 + i * 620}, {"to", 200 + (i + 1) * 620}, {"text", said[i]}};
            QFile f(tts.filePath(sidecars[0]));
            CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(QJsonObject{{"source", "whisper-span"}, {"words", words}}).toJson());
            f.close();
            writeBlankProject(proj);
            runCmd("edit", {{"project", proj}, {"ops", QJsonArray{op}}});
            ProjectData back;
            CHECK(ProjectFile::load(proj, &back, nullptr));
            CHECK_EQ(int(back.timeline.audio[0].clips.size()), 2);
        }
    }

    // ---- 2. Occupied track refused with NOTHING changed ----
    {
        ProjectData beforeData;
        CHECK(ProjectFile::load(proj1, &beforeData, nullptr));
        const QString beforeDump = Check::dump(beforeData.timeline);
        const QString errMsg = editError(proj1, {QJsonObject{{"op", "storyboard"},
                                                             {"lines", QJsonArray{QJsonObject{{"text", "Clash."}, {"media", clips[0]}}}},
                                                             {"voice", voice}}});
        CHECK(errMsg.startsWith("FAILED"));
        ProjectData afterData;
        CHECK(ProjectFile::load(proj1, &afterData, nullptr));
        CHECK_EQ(Check::dump(afterData.timeline), beforeDump);
    }

    // ---- 3. Wrong word in `on` lists the line's words; `in` + `action` refused; bad nested key refused ----
    {
        const QString projErr = QDir(dir).filePath("err.schneidi");
        writeBlankProject(projErr);
        const QString badOn = editError(projErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Alpha beta gamma."}, {"media", clips[0]}, {"action", "2s"}, {"on", "delta"}}}}}});
        CHECK(badOn.startsWith("BAD_ARGUMENT"));
        CHECK(badOn.contains("Alpha") && badOn.contains("beta") && badOn.contains("gamma."));

        const QString bothInAction = editError(projErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Alpha beta."}, {"media", clips[0]}, {"in", "1s"}, {"action", "2s"}}}}}});
        CHECK(bothInAction.startsWith("BAD_ARGUMENT"));

        const QString badNested = editError(projErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Alpha."}, {"media", clips[0]}, {"bogus_key", 1}}}}}});
        CHECK(badNested.startsWith("BAD_ARGUMENT") && badNested.contains("lines[0]: unknown key 'bogus_key'"));
    }

    // ---- 4. sound:true keeps clip's own audio on another track without overwriting voice ----
    {
        const QString projSound = QDir(dir).filePath("sound.schneidi");
        writeBlankProject(projSound);
        QJsonArray lines;
        lines << QJsonObject{{"text", "Quiet picture."}, {"media", clips[0]}}
              << QJsonObject{{"text", "Loud clip audio!"}, {"media", clips[1]}, {"sound", true}}
              << QJsonObject{{"hold", "1.5s"}, {"media", stillPath}};
        runCmd("edit", {{"project", projSound}, {"ops", QJsonArray{QJsonObject{{"op", "storyboard"}, {"lines", lines}, {"voice", voice}}}}});
        ProjectData back;
        CHECK(ProjectFile::load(projSound, &back, nullptr));
        const Timeline& tl = back.timeline;
        CHECK_EQ(int(tl.video[0].clips.size()), 3);
        // A1 = 2 voice clips; A2 = 1 clip audio from clips[1]
        if (CHECK(tl.audio.size() >= 2)) {
            CHECK_EQ(int(tl.audio[0].clips.size()), 2);
            CHECK_EQ(int(tl.audio[1].clips.size()), 1);
            CHECK_EQ(tl.audio[1].clips[0].mediaPath, clips[1]);
            CHECK_EQ(tl.audio[1].clips[0].start, tl.video[0].clips[1].start);
            CHECK_EQ(tl.audio[1].clips[0].end(), tl.video[0].clips[1].end());
        }
    }

    // ---- 5. One undo step (in-app LiveHost with unlimited undo stack, including captions) ----
    {
        FakeLiveHost host;
        ProjectData init;
        init.format = {320, 180, {30, 1}};
        init.timeline = emptyTimeline();
        host.project.load(init);
        host.path = QDir(dir).filePath("live.schneidi");
        Cli::Live::ScopedHost guard(&host);
        const int undoBefore = host.project.undoStack()->index();
        const QJsonObject opLive{
            {"op", "storyboard"},
            {"voice", voice},
            {"captions", "word"},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Line one."}, {"media", clips[0]}},
                QJsonObject{{"text", "Line two with sound."}, {"media", clips[1]}, {"sound", true}},
                QJsonObject{{"text", "Line three."}, {"shots", QJsonArray{
                    QJsonObject{{"media", clips[2]}},
                    QJsonObject{{"from", 2}, {"media", clips[3]}, {"action", "2s"}, {"on", 2}}
                }}}
            }}
        };
        runCmd("edit", {{"project", "@app"}, {"ops", QJsonArray{opLive}}});
        CHECK_EQ(host.project.undoStack()->index(), undoBefore + 1);
        CHECK_EQ(int(host.project.timeline().video[0].clips.size()), 4); // 1 + 1 + 2 shots
        CHECK_EQ(int(host.project.timeline().subtitles.size()), 1);

        // One single undo restores the completely empty timeline
        host.project.undoStack()->undo();
        CHECK(host.project.timeline().video[0].clips.isEmpty());
        for (const Track& a : host.project.timeline().audio) CHECK(a.clips.isEmpty());
        CHECK(host.project.timeline().subtitles.isEmpty());

        // Redo restores everything
        host.project.undoStack()->redo();
        CHECK_EQ(int(host.project.timeline().video[0].clips.size()), 4);
        CHECK_EQ(int(host.project.timeline().subtitles.size()), 1);
    }

    // ---- 6. dry_run & plan + prepareSpeech (0 new piper runs after prepareSpeech) ----
    {
        const QString projPlan = QDir(dir).filePath("plan.schneidi");
        writeBlankProject(projPlan);
        const QJsonObject opPlan{
            {"op", "storyboard"},
            {"voice", voice},
            {"captions", "lines"},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Planned opening line."}, {"media", clips[0]}},
                QJsonObject{{"text", "Planned closing line."}, {"media", clips[1]}, {"action", "2s"}}
            }}
        };
        // prepareSpeech synthesizes & caches all lines beforehand
        QDir(Speech::folder(projPlan)).removeRecursively();
        QFile::remove(log);
        Cli::Context prepCtx;
        const QJsonObject prepared =
            Cli::detail::prepareSpeech(QJsonObject{{"project", projPlan}, {"ops", QJsonArray{opPlan}}}, prepCtx);
        CHECK_EQ(fakeRuns(log), 2);
        CHECK_EQ(prepared.value("ops").toArray().first().toObject().value("voice").toString(), voice);

        // dry_run: 0 new piper calls, project stays empty
        const QJsonObject dryRes = runCmd("edit", {{"project", projPlan}, {"ops", prepared.value("ops")}, {"dry_run", true}});
        CHECK_EQ(fakeRuns(log), 2);
        CHECK(!dryRes.value("saved").toBool());
        CHECK(!findStoryboardNote(dryRes).isEmpty());
        {
            ProjectData checkEmpty;
            CHECK(ProjectFile::load(projPlan, &checkEmpty, nullptr));
            CHECK(checkEmpty.timeline.video[0].clips.isEmpty());
        }

        // plan:true then plan_id + run:"all": 0 new piper calls, then saved
        const QJsonObject planRes = runCmd("edit", {{"project", projPlan}, {"ops", prepared.value("ops")}, {"plan", true}});
        CHECK_EQ(fakeRuns(log), 2);
        const QString planId = planRes.value("plan").toObject().value("id").toString();
        CHECK(!planId.isEmpty());
        runCmd("edit", {{"project", projPlan}, {"plan_id", planId}, {"run", "all"}});
        CHECK_EQ(fakeRuns(log), 2);
        ProjectData back;
        CHECK(ProjectFile::load(projPlan, &back, nullptr));
        CHECK_EQ(int(back.timeline.video[0].clips.size()), 2);
        CHECK_EQ(int(back.timeline.subtitles.size()), 1);
    }

    // ---- 7. Plain-text note emitted when |off_ms| > 150 ----
    {
        const QString projMiss = QDir(dir).filePath("miss.schneidi");
        writeBlankProject(projMiss);
        const QJsonObject opMiss{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{
                QJsonObject{{"text", "One two three four five."},
                            {"media", clips[0]},
                            {"action", "0.2s"},
                            {"on", "five"}}
            }}
        };
        const QJsonObject missRes = runCmd("edit", {{"project", projMiss}, {"ops", QJsonArray{opMiss}}});
        QString plainNote;
        for (const QJsonValue& nv : missRes.value("notes").toArray())
            if (nv.isString() && nv.toString().contains("line 1")) plainNote = nv.toString();
        CHECK(!plainNote.isEmpty());
        CHECK(plainNote.contains("clip starts too late"));
        CHECK(plainNote.contains("ms"));
    }

    // ---- 8. Part 1: per-line voices (lines[].voice + op voice default, errors, one voice track, prepareSpeech) ----
    {
        const QString voiceB = QDir(dir).filePath("de_DE-char-medium.onnx");
        QFile(voiceB).open(QIODevice::WriteOnly);
        QFile(voiceB + ".json").open(QIODevice::WriteOnly);

        const QString projV = QDir(dir).filePath("voices.schneidi");
        writeBlankProject(projV);
        QFile::remove(log);
        const QJsonObject opVoices{
            {"op", "storyboard"},
            {"voice", voice},
            {"captions", "karaoke"},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Narrator opens."}, {"media", clips[0]}},
                QJsonObject{{"text", "Character replies!"}, {"media", clips[1]}, {"voice", voiceB}},
                QJsonObject{{"text", "Narrator closes."}, {"media", clips[2]}}
            }}
        };
        runCmd("edit", {{"project", projV}, {"ops", QJsonArray{opVoices}}});
        QFile lf(log);
        CHECK(lf.open(QIODevice::ReadOnly));
        const QString logText = QString::fromUtf8(lf.readAll());
        lf.close(); // Windows removes no open file
#ifdef Q_OS_WIN
        // piper gets short (8.3) names there: two different ones
        QSet<QString> models;
        static const QRegularExpression model("--model\\W+(.+?)\\W+--");
        for (auto it = model.globalMatch(logText); it.hasNext();) models << it.next().captured(1);
        if (!CHECK_EQ(models.size(), 2)) std::printf("       %s\n", qPrintable(logText.left(600)));
#else
        CHECK(logText.contains(voice));
        CHECK(logText.contains(voiceB));
#endif

        ProjectData back;
        CHECK(ProjectFile::load(projV, &back, nullptr));
        // All three spoken lines share ONE voice track
        if (CHECK_EQ(int(back.timeline.audio.size()), 1)) {
            CHECK_EQ(int(back.timeline.audio[0].clips.size()), 3);
            const QString p0 = back.timeline.audio[0].clips[0].mediaPath;
            const QString p1 = back.timeline.audio[0].clips[1].mediaPath;
            CHECK(p0 != p1);
            Project p;
            p.load(back);
            const MediaInfo* m0 = p.mediaInfo(p0);
            const MediaInfo* m1 = p.mediaInfo(p1);
            if (CHECK(m0 && !m0->transcripts.isEmpty())) CHECK_EQ(m0->transcripts.first().language, QString("en"));
            if (CHECK(m1 && !m1->transcripts.isEmpty())) CHECK_EQ(m1->transcripts.first().language, QString("de"));
        }

        // No op-level voice at all: every spoken line provides its own voice
        const QString projNoDefault = QDir(dir).filePath("voices_nodef.schneidi");
        writeBlankProject(projNoDefault);
        const QJsonObject opNoDefault{
            {"op", "storyboard"},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Voice A speaks."}, {"media", clips[0]}, {"voice", voice}},
                QJsonObject{{"text", "Voice B speaks."}, {"media", clips[1]}, {"voice", voiceB}}
            }}
        };
        runCmd("edit", {{"project", projNoDefault}, {"ops", QJsonArray{opNoDefault}}});
        ProjectData back2;
        CHECK(ProjectFile::load(projNoDefault, &back2, nullptr));
        CHECK_EQ(int(back2.timeline.audio.size()), 1);
        CHECK_EQ(int(back2.timeline.audio[0].clips.size()), 2);

        // prepareSpeech pre-synthesizes per-line voices -> 0 new piper calls when edit runs
        const QString projPrep = QDir(dir).filePath("voices_prep.schneidi");
        writeBlankProject(projPrep);
        QDir(Speech::folder(projPrep)).removeRecursively();
        QFile::remove(log);
        Cli::Context prepCtx;
        const QJsonObject prepared =
            Cli::detail::prepareSpeech(QJsonObject{{"project", projPrep}, {"ops", QJsonArray{opNoDefault}}}, prepCtx);
        CHECK_EQ(fakeRuns(log), 2);
        runCmd("edit", {{"project", projPrep}, {"ops", prepared.value("ops")}});
        CHECK_EQ(fakeRuns(log), 2);

        // Errors: missing/uninstalled line voice -> NOT_INSTALLED, nothing placed; voice on silent beat -> BAD_ARGUMENT
        const QString projBad = QDir(dir).filePath("voices_bad.schneidi");
        writeBlankProject(projBad);
        const QString missingErr = editError(projBad, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Fine line."}, {"media", clips[0]}},
                QJsonObject{{"text", "Bad voice."}, {"media", clips[1]}, {"voice", "nonexistent_voice_xyz"}}
            }}
        }});
        CHECK(missingErr.startsWith("NOT_INSTALLED"));
        ProjectData stillEmpty;
        CHECK(ProjectFile::load(projBad, &stillEmpty, nullptr));
        CHECK(stillEmpty.timeline.video[0].clips.isEmpty());
        CHECK(stillEmpty.timeline.audio[0].clips.isEmpty());

        const QString silentVoiceErr = editError(projBad, {QJsonObject{
            {"op", "storyboard"},
            {"lines", QJsonArray{QJsonObject{{"hold", "1s"}, {"media", stillPath}, {"voice", voice}}}}
        }});
        CHECK(silentVoiceErr.startsWith("BAD_ARGUMENT"));

        const QString typeErr = editError(projBad, {QJsonObject{
            {"op", "storyboard"},
            {"lines", QJsonArray{QJsonObject{{"text", "Hi."}, {"media", clips[0]}, {"voice", 42}}}}
        }});
        CHECK(typeErr.startsWith("BAD_ARGUMENT"));
    }

    // ---- sfx that cannot be heard, a third overflow track, muted music track, very short music section ----
    {
        const auto trackNames = [](const ProjectData& d) {
            QStringList names;
            for (const Track& t : d.timeline.audio) names << t.name;
            return names;
        };
        const auto op = [&](const QJsonObject& line) {
            return QJsonObject{{"op", "storyboard"}, {"voice", voice}, {"lines", QJsonArray{line}}};
        };

        const QString projRiser = QDir(dir).filePath("riser.schneidi");
        writeBlankProject(projRiser);
        const QJsonObject resRiser = runCmd("edit", {{"project", projRiser},
            {"ops", QJsonArray{op({{"text", "Right away."}, {"media", clips[0]},
                                   {"sfx", QJsonArray{QJsonObject{{"sound", "riser"}}}}})}}});
        ProjectData backRiser;
        CHECK(ProjectFile::load(projRiser, &backRiser, nullptr));
        CHECK(!trackNames(backRiser).contains("SFX"));
        CHECK(QJsonDocument(resRiser.value("notes").toArray()).toJson().contains("line 1: sfx 'riser'"));

        const QString projThree = QDir(dir).filePath("three.schneidi");
        writeBlankProject(projThree);
        const QJsonObject hit{{"sound", "hit"}};
        runCmd("edit", {{"project", projThree},
            {"ops", QJsonArray{op({{"text", "Three at once."}, {"media", clips[0]}, {"sfx", QJsonArray{hit, hit, hit}}})}}});
        ProjectData backThree;
        CHECK(ProjectFile::load(projThree, &backThree, nullptr));
        CHECK(trackNames(backThree).contains("SFX 2"));
        CHECK(trackNames(backThree).contains("SFX 3"));

        // A hot file under 400 ms cannot be measured over the section: levelled by the file, never left at 0 dB
        const QString hot = Check::makeMedia(QDir(dir).filePath("hot.wav"),
            {"-f", "lavfi", "-i", "aevalsrc=0.99*sin(2*PI*300*t):d=5", "-c:a", "pcm_s16le"});
        const QString tiny = Check::makeMedia(QDir(dir).filePath("tiny.wav"),
            {"-f", "lavfi", "-i", "aevalsrc=0.99*sin(2*PI*300*t):d=0.2", "-c:a", "pcm_s16le"});
        for (const QString& file : {hot, tiny}) {
            const QString projShort = QDir(dir).filePath("short_music.schneidi");
            writeBlankProject(projShort);
            const QJsonObject res = runCmd("edit", {{"project", projShort}, {"ops", QJsonArray{QJsonObject{
                {"op", "storyboard"}, {"voice", voice},
                {"lines", QJsonArray{QJsonObject{{"text", "Hello there."}, {"media", clips[0]}},
                                     QJsonObject{{"hold", "0.3s"}, {"media", clips[1]}}}},
                {"music", QJsonArray{QJsonObject{{"from_line", 2}, {"media", file}}}}}}}});
            const QJsonArray mus = findStoryboardNote(res).value("music").toArray();
            if (CHECK_EQ(int(mus.size()), 1)) CHECK(mus[0].toObject().value("gain_db").toDouble() < -3.0);
        }

        std::printf("op: music keeps shot sound\n");
        const QString projSound = QDir(dir).filePath("music_sound.schneidi");
        ProjectData sound;
        sound.format = {320, 180, {30, 1}};
        sound.timeline.video.resize(1);
        sound.timeline.audio.resize(2);
        sound.timeline.audio[1].name = "Music";
        CHECK(ProjectFile::save(sound, projSound, nullptr));
        runCmd("edit", {{"project", projSound}, {"ops", QJsonArray{QJsonObject{
            {"op", "storyboard"}, {"voice", voice}, {"voice_track", "A1"},
            {"lines", QJsonArray{QJsonObject{{"text", "Hello there."}, {"media", clips[0]}, {"sound", true}}}},
            {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"media", hot}}}}}}}});
        CHECK(ProjectFile::load(projSound, &sound, nullptr));
        QStringList sources;
        for (const Track& t : sound.timeline.audio)
            for (const Clip& c : t.clips) sources << c.mediaPath;
        CHECK(sources.contains(clips[0]));
        CHECK(sources.contains(hot));

        // A muted music track is never reused: the new music would not be heard
        const QString projMuted = QDir(dir).filePath("muted_music.schneidi");
        {
            ProjectData d;
            d.format = {320, 180, {30, 1}};
            d.timeline.video.resize(1);
            d.timeline.audio.resize(2);
            d.timeline.audio[1].name = "Music";
            d.timeline.audio[1].muted = true;
            QFile f(projMuted);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write(ProjectFile::toJson(d, projMuted));
        }
        runCmd("edit", {{"project", projMuted}, {"ops", QJsonArray{QJsonObject{
            {"op", "storyboard"}, {"voice", voice}, {"voice_track", "A1"},
            {"lines", QJsonArray{QJsonObject{{"text", "Hello there."}, {"media", clips[0]}}}},
            {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"media", hot}}}}}}}});
        ProjectData backMuted;
        CHECK(ProjectFile::load(projMuted, &backMuted, nullptr));
        CHECK(backMuted.timeline.audio[1].clips.isEmpty());
    }

    // ---- 9. Part 2 + 5: lines[].sfx (built-in + jingle file reused across lines -> 1 media entry, own SFX track, notes, 1 undo) ----
    {
        const QString jingle = Check::makeMedia(
            QDir(dir).filePath("jingle.wav"),
            {"-f", "lavfi", "-i", "sine=frequency=880:duration=0.4", "-c:a", "pcm_s16le"});
        if (!CHECK(!jingle.isEmpty())) return;

        const QString projSfx = QDir(dir).filePath("sfx.schneidi");
        writeBlankProject(projSfx);
        const QJsonObject opSfx{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Wait for the impact!"}, {"media", clips[0]}, {"action", "2.5s"}, {"on", "impact"},
                            {"sfx", QJsonArray{QJsonObject{{"sound", "hit"}, {"db", -6}}}}},
                QJsonObject{{"text", "Recurring jingle number one."}, {"media", clips[1]},
                            {"sfx", QJsonArray{QJsonObject{{"sound", jingle}, {"on", "jingle"}}}}},
                QJsonObject{{"text", "Recurring jingle number two."}, {"media", clips[2]},
                            {"sfx", QJsonArray{QJsonObject{{"sound", jingle}, {"at", "start"}}}}},
                QJsonObject{{"hold", "1.5s"}, {"media", stillPath},
                            {"sfx", QJsonArray{QJsonObject{{"sound", jingle}}}}}
            }}
        };
        const QJsonObject resSfx = runCmd("edit", {{"project", projSfx}, {"ops", QJsonArray{opSfx}}});
        const QJsonObject sbSfx = findStoryboardNote(resSfx);
        const QJsonArray sfxNotes = sbSfx.value("sfx").toArray();
        if (CHECK_EQ(int(sfxNotes.size()), 4)) {
            CHECK_EQ(sfxNotes[0].toObject().value("line").toInt(), 1);
            CHECK_EQ(sfxNotes[0].toObject().value("target").toString(), QString("action"));
            CHECK_EQ(sfxNotes[1].toObject().value("line").toInt(), 2);
            CHECK_EQ(sfxNotes[1].toObject().value("target").toString(), QString("jingle"));
            CHECK_EQ(sfxNotes[2].toObject().value("line").toInt(), 3);
            CHECK_EQ(sfxNotes[2].toObject().value("target").toString(), QString("start"));
            CHECK_EQ(sfxNotes[3].toObject().value("line").toInt(), 4);
        }

        ProjectData back;
        CHECK(ProjectFile::load(projSfx, &back, nullptr));
        // Own SFX track named "SFX" with all 4 SFX clips
        int sfxTrackIdx = -1;
        for (int i = 0; i < back.timeline.audio.size(); ++i)
            if (back.timeline.audio[i].name == QLatin1String("SFX")) sfxTrackIdx = i;
        if (CHECK(sfxTrackIdx >= 0)) {
            CHECK_EQ(int(back.timeline.audio[sfxTrackIdx].clips.size()), 4);
        }
        // Requirement 5: jingle placed 3 times MUST reuse ONE media entry in Media Pool
        int jinglePoolEntries = 0;
        for (const MediaInfo& m : back.media)
            if (QFileInfo(m.path).fileName() == QLatin1String("jingle.wav")) ++jinglePoolEntries;
        CHECK_EQ(jinglePoolEntries, 1);

        // Zero black frames (no SFX extends past picture end)
        const int vEnd = back.timeline.video[0].clips.last().end();
        CHECK_EQ(TimelineOps::endFrame(back.timeline), vEnd);

        // One undo step removes SFX track and clips too
        {
            FakeLiveHost host;
            ProjectData init;
            init.format = {320, 180, {30, 1}};
            init.timeline = emptyTimeline();
            host.project.load(init);
            host.path = QDir(dir).filePath("live_sfx.schneidi");
            Cli::Live::ScopedHost guard(&host);
            const int undoBefore = host.project.undoStack()->index();
            runCmd("edit", {{"project", "@app"}, {"ops", QJsonArray{opSfx}}});
            CHECK_EQ(host.project.undoStack()->index(), undoBefore + 1);
            host.project.undoStack()->undo();
            CHECK(host.project.timeline().video[0].clips.isEmpty());
            for (const Track& a : host.project.timeline().audio) CHECK(a.clips.isEmpty());
        }

        // Validation errors leave project completely untouched
        const QString projSfxErr = QDir(dir).filePath("sfx_err.schneidi");
        writeBlankProject(projSfxErr);
        const QString badSound = editError(projSfxErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Hi."}, {"media", clips[0]},
                                             {"sfx", QJsonArray{QJsonObject{{"sound", "no_such_sfx_xyz"}}}}}}}
        }});
        CHECK(badSound.startsWith("NOT_FOUND"));
        const QString badKey = editError(projSfxErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Hi."}, {"media", clips[0]},
                                             {"sfx", QJsonArray{QJsonObject{{"sound", "hit"}, {"bogus", 1}}}}}}}
        }});
        CHECK(badKey.startsWith("BAD_ARGUMENT") && badKey.contains("lines[0].sfx[0]: unknown key 'bogus'"));
        ProjectData stillEmpty;
        CHECK(ProjectFile::load(projSfxErr, &stillEmpty, nullptr));
        CHECK(stillEmpty.timeline.video[0].clips.isEmpty());
        CHECK(stillEmpty.media.isEmpty());
    }

    // ---- 10. Part 3: lines[].stress stands out in captions + errors before placement ----
    {
        const QString projStress = QDir(dir).filePath("stress.schneidi");
        writeBlankProject(projStress);
        const QJsonObject opStress{
            {"op", "storyboard"},
            {"voice", voice},
            {"captions", "karaoke"},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Drop the hammer now!"}, {"media", clips[0]}, {"stress", QJsonArray{"hammer"}}},
                QJsonObject{{"text", "Wait for it."}, {"media", clips[1]}, {"stress", QJsonArray{1, 3}}}
            }}
        };
        runCmd("edit", {{"project", projStress}, {"ops", QJsonArray{opStress}}});
        ProjectData back;
        CHECK(ProjectFile::load(projStress, &back, nullptr));
        if (CHECK_EQ(int(back.timeline.subtitles.size()), 1)) {
            QStringList stressedTexts;
            for (const SubtitleCue& cue : back.timeline.subtitles[0].cues) {
                const QStringList ws = Captions::words(cue.text);
                for (int i = 0; i < ws.size() && i < cue.words.size(); ++i)
                    if (cue.words[i].stress) stressedTexts << ws[i];
            }
            CHECK_EQ(stressedTexts, (QStringList{"hammer", "Wait", "it."}));
        }

        std::printf("op: cached voice keeps corrections\n");
        const QString wav = back.timeline.audio[0].clips.first().mediaPath;
        const MediaTranscript corrected{0, "en", {w(100, 450, "Corrected")}};
        for (MediaInfo& m : back.media)
            if (m.path == wav) m.transcripts = {corrected};
        CHECK(ProjectFile::save(back, projStress, nullptr));
        QJsonObject repeat = opStress;
        repeat["at"] = "10s";
        runCmd("edit", {{"project", projStress}, {"ops", QJsonArray{repeat}}});
        CHECK(ProjectFile::load(projStress, &back, nullptr));
        Project reused;
        reused.load(back);
        const MediaInfo* cached = reused.mediaInfo(wav);
        CHECK(cached && cached->transcript(0) && *cached->transcript(0) == corrected);

        // Unknown stress word fails before placing anything
        const QString projStressErr = QDir(dir).filePath("stress_err.schneidi");
        writeBlankProject(projStressErr);
        const QString err = editError(projStressErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"captions", "karaoke"},
            {"lines", QJsonArray{QJsonObject{{"text", "Hello world."}, {"media", clips[0]}, {"stress", QJsonArray{"nope"}}}}}
        }});
        CHECK(err.startsWith("BAD_ARGUMENT") && err.contains("Hello"));
        ProjectData empty;
        CHECK(ProjectFile::load(projStressErr, &empty, nullptr));
        CHECK(empty.timeline.video[0].clips.isEmpty());
    }

    // ---- 11. Part 4: music sections (mood + hard stop + media loop/cut + MEASURED 8..12 LU under voice + 1 undo) ----
    {
        auto measureTrackInRanges = [](const ProjectFormat& fmt, const Timeline& tl, int trackIdx,
                                       const Ducking::Ranges& ranges) -> double {
            Timeline solo = tl;
            solo.masterLimiter = false;
            solo.masterVolumeDb = 0.0;
            for (int k = 0; k < solo.audio.size(); ++k) {
                solo.audio[k].muted = (k != trackIdx);
                solo.audio[k].solo = false;
            }
            LoudnessMeter meter;
            for (const auto& [rFrom, rTo] : ranges) {
                if (rTo <= rFrom) continue;
                AudioAnalysis::timelineSound(fmt, solo, rFrom, rTo,
                                             [&](const float* pcm, int samples, int ch, int rate) {
                                                 if (pcm) meter.addPlanar(pcm, samples, ch, rate);
                                             }, {}, 0);
            }
            return meter.integrated();
        };

        // A: Two mood sections separated by a hard silence stop on line 3
        const QString projMus = QDir(dir).filePath("music.schneidi");
        writeBlankProject(projMus);
        const QJsonObject opMus{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{
                QJsonObject{{"text", "Everything looked completely normal at first."}, {"media", clips[0]}},
                QJsonObject{{"text", "Then the meter started climbing fast."}, {"media", clips[1]}},
                QJsonObject{{"text", "And suddenly everything went quiet."}, {"media", clips[2]}, {"pause", 0.5}},
                QJsonObject{{"text", "Now the whole game flips upside down!"}, {"media", clips[3]}}
            }},
            {"music", QJsonArray{
                QJsonObject{{"from_line", 1}, {"to_line", 2}, {"mood", "lofi"}},
                QJsonObject{{"from_line", 4}, {"mood", "hype"}, {"seed", 2}}
            }}
        };
        const QJsonObject resMus = runCmd("edit", {{"project", projMus}, {"ops", QJsonArray{opMus}}});
        const QJsonObject sbMus = findStoryboardNote(resMus);
        const QJsonArray musNotes = sbMus.value("music").toArray();
        if (CHECK_EQ(int(musNotes.size()), 2)) {
            CHECK_EQ(musNotes[0].toObject().value("from_line").toInt(), 1);
            CHECK_EQ(musNotes[0].toObject().value("to_line").toInt(), 2);
            CHECK_EQ(musNotes[0].toObject().value("mood").toString(), QString("lofi"));
            CHECK_EQ(musNotes[1].toObject().value("from_line").toInt(), 4);
            CHECK_EQ(musNotes[1].toObject().value("to_line").toInt(), 4);
            CHECK_EQ(musNotes[1].toObject().value("mood").toString(), QString("hype"));
        }

        ProjectData back;
        CHECK(ProjectFile::load(projMus, &back, nullptr));
        const Timeline& tl = back.timeline;
        int musicTrack = -1;
        for (int k = 0; k < tl.audio.size(); ++k)
            if (tl.audio[k].name == T("Musik") || tl.audio[k].name == QLatin1String("Musik")) musicTrack = k;
        if (CHECK(musicTrack >= 0) && CHECK_EQ(int(tl.audio[musicTrack].clips.size()), 2)) {
            const Clip& mc0 = tl.audio[musicTrack].clips[0];
            const Clip& mc1 = tl.audio[musicTrack].clips[1];
            // Section 1: picture start of line 1 to picture end of line 2
            CHECK_EQ(mc0.start, tl.video[0].clips[0].start);
            CHECK_EQ(mc0.end(), tl.video[0].clips[1].end());
            // Hard stop: line 3 has complete silence on the music track
            CHECK_EQ(mc1.start, tl.video[0].clips[3].start);
            CHECK_EQ(mc1.end(), tl.video[0].clips[3].end());
            CHECK(mc0.end() < mc1.start);
            // Both music clips are ducked (have volume keyframes)
            CHECK(Keys::animated(mc0, AnimParam::Volume));
            CHECK(Keys::animated(mc1, AnimParam::Volume));

            // MEASURE actual loudness while somebody speaks in BOTH sections: must sit 8..12 LU under voice!
            Project proj;
            proj.load(back);
            const Timeline rt = proj.renderTimeline();
            const Ducking::Params dp = Ducking::defaults(back.format.rate.fps());
            const auto allSpoken = AudioAnalysis::soundRanges(back.format, rt, {0}, dp);
            if (CHECK(allSpoken.has_value() && !allSpoken->isEmpty())) {
                for (const Clip* mc : {&mc0, &mc1}) {
                    Ducking::Ranges secSpoken;
                    for (const auto& [a, b] : *allSpoken) {
                        const int lo = std::max(a, mc->start), hi = std::min(b, mc->end());
                        if (hi > lo) secSpoken << qMakePair(lo, hi);
                    }
                    const double vLufs = measureTrackInRanges(back.format, rt, 0, secSpoken);
                    const double mLufs = measureTrackInRanges(back.format, rt, musicTrack, secSpoken);
                    const double diff = vLufs - mLufs;
                    if (!CHECK(diff >= 8.0 && diff <= 12.0))
                        std::printf("       music section [%d..%d): voice=%.2f LUFS, music=%.2f LUFS, diff=%.2f LU (want 8..12)\n",
                                    mc->start, mc->end(), vLufs, mLufs, diff);
                }
            }
        }

        // B: Media file looped (when shorter than section) and cut to length (when longer), reusing 1 media pool entry
        const QString shortLoop = Check::makeMedia(
            QDir(dir).filePath("loop_music.wav"),
            {"-f", "lavfi", "-i", "sine=frequency=220:duration=1.5", "-c:a", "pcm_s16le"});
        if (!CHECK(!shortLoop.isEmpty())) return;
        const QString projLoop = QDir(dir).filePath("music_loop.schneidi");
        writeBlankProject(projLoop);
        const QJsonObject opLoop{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{
                QJsonObject{{"text", "This section is much longer than one and a half seconds."}, {"media", clips[0]}},
                QJsonObject{{"hold", "0.8s"}, {"media", stillPath}}
            }},
            {"music", QJsonArray{
                QJsonObject{{"from_line", 1}, {"to_line", 1}, {"media", shortLoop}},
                QJsonObject{{"from_line", 2}, {"to_line", 2}, {"media", shortLoop}}
            }}
        };
        runCmd("edit", {{"project", projLoop}, {"ops", QJsonArray{opLoop}}});
        ProjectData backLoop;
        CHECK(ProjectFile::load(projLoop, &backLoop, nullptr));
        int loopPoolEntries = 0;
        for (const MediaInfo& m : backLoop.media)
            if (QFileInfo(m.path).fileName() == QLatin1String("loop_music.wav")) ++loopPoolEntries;
        CHECK_EQ(loopPoolEntries, 1);
        int mTr = -1;
        for (int k = 0; k < backLoop.timeline.audio.size(); ++k)
            if (backLoop.timeline.audio[k].name == T("Musik") || backLoop.timeline.audio[k].name == QLatin1String("Musik")) mTr = k;
        if (CHECK(mTr >= 0)) {
            const QVector<Clip>& mcs = backLoop.timeline.audio[mTr].clips;
            CHECK(mcs.size() >= 3); // >= 2 looped slices for line 1 + 1 cut slice for line 2
            CHECK_EQ(mcs.first().start, backLoop.timeline.video[0].clips[0].start);
            CHECK_EQ(mcs.last().end(), backLoop.timeline.video[0].clips[1].end());
            // Measured loudness on looped media during line 1 speech is also 8..12 LU under voice
            Project proj;
            proj.load(backLoop);
            const Timeline rt = proj.renderTimeline();
            const Ducking::Params dp = Ducking::defaults(backLoop.format.rate.fps());
            const auto spoken = AudioAnalysis::soundRanges(backLoop.format, rt, {0}, dp);
            if (CHECK(spoken.has_value() && !spoken->isEmpty())) {
                Ducking::Ranges line1Spoken;
                for (const auto& [a, b] : *spoken) {
                    const int lo = std::max(a, backLoop.timeline.video[0].clips[0].start);
                    const int hi = std::min(b, backLoop.timeline.video[0].clips[0].end());
                    if (hi > lo) line1Spoken << qMakePair(lo, hi);
                }
                const double vLufs = measureTrackInRanges(backLoop.format, rt, 0, line1Spoken);
                const double mLufs = measureTrackInRanges(backLoop.format, rt, mTr, line1Spoken);
                const double diff = vLufs - mLufs;
                if (!CHECK(diff >= 8.0 && diff <= 12.0))
                    std::printf("       looped media: voice=%.2f LUFS, music=%.2f LUFS, diff=%.2f LU (want 8..12)\n",
                                vLufs, mLufs, diff);
            }
        }

        // C: One undo step removes music too
        {
            FakeLiveHost host;
            ProjectData init;
            init.format = {320, 180, {30, 1}};
            init.timeline = emptyTimeline();
            host.project.load(init);
            host.path = QDir(dir).filePath("live_music.schneidi");
            Cli::Live::ScopedHost guard(&host);
            const int undoBefore = host.project.undoStack()->index();
            runCmd("edit", {{"project", "@app"}, {"ops", QJsonArray{opMus}}});
            CHECK_EQ(host.project.undoStack()->index(), undoBefore + 1);
            host.project.undoStack()->undo();
            CHECK(host.project.timeline().video[0].clips.isEmpty());
            for (const Track& a : host.project.timeline().audio) CHECK(a.clips.isEmpty());
        }

        // D: Validation errors before placing anything
        const QString projMusErr = QDir(dir).filePath("music_err.schneidi");
        writeBlankProject(projMusErr);
        const QString badMood = editError(projMusErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "Hi."}, {"media", clips[0]}}}},
            {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"mood", "polka"}}}}
        }});
        CHECK(badMood.startsWith("BAD_ARGUMENT"));
        const QString badOverlap = editError(projMusErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"media", clips[0]}},
                                 QJsonObject{{"text", "Two."}, {"media", clips[1]}}}},
            {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"to_line", 2}, {"mood", "lofi"}},
                                 QJsonObject{{"from_line", 2}, {"mood", "hype"}}}}
        }});
        CHECK(badOverlap.startsWith("BAD_ARGUMENT"));
        const QString badSeed = editError(projMusErr, {QJsonObject{
            {"op", "storyboard"},
            {"voice", voice},
            {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"media", clips[0]}}}},
            {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"media", shortLoop}, {"seed", 2}}}}
        }});
        CHECK(badSeed.startsWith("BAD_ARGUMENT"));
        ProjectData stillEmpty;
        CHECK(ProjectFile::load(projMusErr, &stillEmpty, nullptr));
        CHECK(stillEmpty.timeline.video[0].clips.isEmpty());
        CHECK(stillEmpty.media.isEmpty());

        // E: End-to-end `check` on storyboard with deliberate music stop (silent beat at turn + music stop):
        // must NOT warn about audio_hole or silence_end
        {
            const QString projCheck = QDir(dir).filePath("music_check.schneidi");
            writeBlankProject(projCheck);
            const QJsonObject opCheck{
                {"op", "storyboard"},
                {"voice", voice},
                {"lines", QJsonArray{
                    QJsonObject{{"text", "Build up the suspense."}, {"media", clips[0]}},
                    QJsonObject{{"hold", "0.8s"}, {"media", stillPath}},
                    QJsonObject{{"text", "And back with energy!"}, {"media", clips[1]}}
                }},
                {"music", QJsonArray{
                    QJsonObject{{"from_line", 1}, {"to_line", 1}, {"mood", "lofi"}},
                    QJsonObject{{"from_line", 3}, {"to_line", 3}, {"mood", "hype"}}
                }}
            };
            runCmd("edit", {{"project", projCheck}, {"ops", QJsonArray{opCheck}}});
            const QJsonObject chk = runCmd("check", {{"source", projCheck}});
            for (const QJsonValue& iv : chk.value("issues").toArray()) {
                const QJsonObject io = iv.toObject();
                const QString id = io.value("check").toString();
                const QString sev = io.value("severity").toString();
                if (sev == QLatin1String("warning"))
                    CHECK(id != QLatin1String("audio_hole") && id != QLatin1String("silence_end"));
            }
        }
    }

    {
        std::printf("op: video recording supplies only voice\n");
        const QString proj = QDir(dir).filePath("video_voice.schneidi");
        writeBlankProject(proj);
        const QJsonObject line{{"audio", clips[0]}, {"text", "Hello"}, {"media", stillPath}};
        runCmd("edit", {{"project", proj}, {"ops", QJsonArray{QJsonObject{
            {"op", "storyboard"}, {"lines", QJsonArray{line}}}}}});
        ProjectData d;
        CHECK(ProjectFile::load(proj, &d, nullptr));
        if (CHECK_EQ(d.timeline.video[0].clips.size(), 1))
            CHECK_EQ(d.timeline.video[0].clips.first().mediaPath, stillPath);
        if (CHECK_EQ(d.timeline.audio[0].clips.size(), 1))
            CHECK_EQ(d.timeline.audio[0].clips.first().mediaPath, clips[0]);
    }

    // ---- 12. K5 Part 1: lines[].audio (estimate, injected whisper, no text, errors, mixed with Piper, untouched file) ----
    {
        std::printf("op: K5 Part 1 - lines[].audio (estimate, injected words, no text, errors, mixed with Piper)\n");
        const QString rec1 = QDir(dir).filePath("rec_line1.wav");
        const QString rec2 = QDir(dir).filePath("rec_line2.wav");
        writeWav(rec1, 22050, 0.2, 1.6); // 2.0 s total, speech 200..1800 ms
        writeWav(rec2, 22050, 0.2, 1.8); // 2.2 s total, speech 200..2000 ms
        const QByteArray rec1Before = [&] { QFile f(rec1); f.open(QIODevice::ReadOnly); return f.readAll(); }();

        // A: All lines use lines[].audio -> NO Piper called at all (works even when SCHNEIDI_PIPER is unset!)
        {
            const QByteArray savedPiper = qgetenv("SCHNEIDI_PIPER");
            qunsetenv("SCHNEIDI_PIPER");
            QFile::remove(log);

            const QString projRec = QDir(dir).filePath("rec_only.schneidi");
            writeBlankProject(projRec);
            const QJsonObject opRec{
                {"op", "storyboard"},
                {"captions", "karaoke"},
                {"lines", QJsonArray{
                    QJsonObject{{"audio", rec1}, {"text", "Wait for the boom!"}, {"media", clips[0]},
                                {"action", "2.5s"}, {"on", "boom"},
                                {"sfx", QJsonArray{QJsonObject{{"sound", "hit"}}}},
                                {"stress", QJsonArray{"boom"}}},
                    QJsonObject{{"audio", rec2}, {"text", "Now watch this."}, {"media", clips[1]}}
                }}
            };
            const QJsonObject resRec = runCmd("edit", {{"project", projRec}, {"ops", QJsonArray{opRec}}});
            CHECK_EQ(fakeRuns(log), 0); // Piper never ran!

            // Original recording untouched, no sidecar .words.json created beside it
            const QByteArray rec1After = [&] { QFile f(rec1); f.open(QIODevice::ReadOnly); return f.readAll(); }();
            CHECK_EQ(rec1After, rec1Before);
            CHECK(!QFileInfo::exists(rec1 + ".words.json"));

            ProjectData back;
            CHECK(ProjectFile::load(projRec, &back, nullptr));
            if (CHECK(back.timeline.audio.size() >= 1)) {
                CHECK_EQ(int(back.timeline.audio[0].clips.size()), 2);
                CHECK_EQ(back.timeline.audio[0].clips[0].mediaPath, rec1);
                CHECK_EQ(back.timeline.audio[0].clips[1].mediaPath, rec2);
            }
            CHECK_EQ(int(back.timeline.video[0].clips.size()), 2);
            CHECK_EQ(int(back.timeline.subtitles.size()), 1);

            const QJsonObject sbRec = findStoryboardNote(resRec);
            const QJsonArray nLines = sbRec.value("lines").toArray();
            if (CHECK_EQ(int(nLines.size()), 2)) {
                CHECK_EQ(nLines[0].toObject().value("said").toString(), QString("Wait for the boom!"));
                const QJsonObject sh0 = nLines[0].toObject().value("shots").toArray().first().toObject();
                CHECK_EQ(sh0.value("word").toString(), QString("boom!"));
                CHECK(std::abs(sh0.value("off_ms").toInt()) <= 34);
            }

            // `check` must not report a false audio_hole warning on the pause between recorded lines
            const QJsonObject chk = runCmd("check", {{"source", projRec}});
            for (const QJsonValue& iv : chk.value("issues").toArray()) {
                const QJsonObject io = iv.toObject();
                if (io.value("severity").toString() == QLatin1String("warning"))
                    CHECK(io.value("check").toString() != QLatin1String("audio_hole"));
            }

            qputenv("SCHNEIDI_PIPER", savedPiper);
        }

        // B: Injected whisper words: with text (uses written spelling + measured times) and without text (transcript IS text)
        {
            const QString projInj = QDir(dir).filePath("rec_injected.schneidi");
            writeBlankProject(projInj);
            const QJsonObject injected{
                {rec1, QJsonObject{{"language", "en"},
                                   {"words", QJsonArray{
                                       QJsonArray{250, 550, "wait"},
                                       QJsonArray{600, 850, "for"},
                                       QJsonArray{900, 1100, "the"},
                                       QJsonArray{1300, 1750, "boom"}
                                   }}}},
                {rec2, QJsonObject{{"language", "en"},
                                   {"words", QJsonArray{
                                       QJsonArray{220, 700, "Spoken"},
                                       QJsonArray{750, 1400, "transcript."}
                                   }}}}
            };
            const QJsonObject opInj{
                {"op", "storyboard"},
                {"captions", "karaoke"},
                {"_transcripts", injected},
                {"lines", QJsonArray{
                    QJsonObject{{"audio", rec1}, {"text", "Wait for the BOOM!"}, {"media", clips[0]},
                                {"action", "2.5s"}, {"on", "boom"}},
                    QJsonObject{{"audio", rec2}, {"media", clips[1]}} // no `text` -> uses transcript!
                }}
            };
            const QJsonObject resInj = runCmd("edit", {{"project", projInj}, {"ops", QJsonArray{opInj}}});
            const QJsonArray nLines = findStoryboardNote(resInj).value("lines").toArray();
            if (CHECK_EQ(int(nLines.size()), 2)) {
                CHECK_EQ(nLines[0].toObject().value("said").toString(), QString("Wait for the BOOM!"));
                CHECK_EQ(nLines[1].toObject().value("said").toString(), QString("Spoken transcript."));
            }
            ProjectData back;
            CHECK(ProjectFile::load(projInj, &back, nullptr));
            if (CHECK_EQ(int(back.timeline.subtitles.size()), 1)) {
                QString allCaptionText;
                for (const SubtitleCue& c : back.timeline.subtitles[0].cues) allCaptionText += c.text + " ";
                CHECK(allCaptionText.contains("BOOM!"));
                CHECK(allCaptionText.contains("Spoken") && allCaptionText.contains("transcript."));
            }
        }

        // C: Mixed lines (line 1 recording, line 2 Piper, line 3 silent beat) + one undo step
        {
            QFile::remove(log);
            const QString projMix = QDir(dir).filePath("rec_mixed.schneidi");
            writeBlankProject(projMix);
            const QJsonObject opMix{
                {"op", "storyboard"},
                {"voice", voice},
                {"captions", "word"},
                {"lines", QJsonArray{
                    QJsonObject{{"audio", rec1}, {"text", "Recorded opening."}, {"media", clips[0]}},
                    QJsonObject{{"text", "Piper middle line."}, {"media", clips[1]}},
                    QJsonObject{{"hold", "1s"}, {"media", stillPath}}
                }}
            };
            runCmd("edit", {{"project", projMix}, {"ops", QJsonArray{opMix}}});
            CHECK_EQ(fakeRuns(log), 1); // Piper ran ONLY for line 2!
            ProjectData back;
            CHECK(ProjectFile::load(projMix, &back, nullptr));
            CHECK_EQ(int(back.timeline.video[0].clips.size()), 3);
            if (CHECK_EQ(int(back.timeline.audio.size()), 1)) {
                CHECK_EQ(int(back.timeline.audio[0].clips.size()), 2);
                CHECK_EQ(back.timeline.audio[0].clips[0].mediaPath, rec1);
                CHECK(back.timeline.audio[0].clips[1].mediaPath.contains("speech-"));
            }

            // One undo step in LiveHost
            FakeLiveHost host;
            ProjectData init;
            init.format = {320, 180, {30, 1}};
            init.timeline = emptyTimeline();
            host.project.load(init);
            host.path = QDir(dir).filePath("live_rec.schneidi");
            Cli::Live::ScopedHost guard(&host);
            const int undoBefore = host.project.undoStack()->index();
            runCmd("edit", {{"project", "@app"}, {"ops", QJsonArray{opMix}}});
            CHECK_EQ(host.project.undoStack()->index(), undoBefore + 1);
            host.project.undoStack()->undo();
            CHECK(host.project.timeline().video[0].clips.isEmpty());
            for (const Track& a : host.project.timeline().audio) CHECK(a.clips.isEmpty());
            CHECK(host.project.timeline().subtitles.isEmpty());
        }

        // D: Validation errors (nothing placed): no text & no whisper, audio + voice, audio + speed, missing file
        {
            const QString projErr = QDir(dir).filePath("rec_err.schneidi");
            writeBlankProject(projErr);

            // Without text and without whisper -> clear error naming the line
            const QString noTextErr = editError(projErr, {QJsonObject{
                {"op", "storyboard"},
                {"lines", QJsonArray{
                    QJsonObject{{"audio", rec1}, {"text", "Has text."}, {"media", clips[0]}},
                    QJsonObject{{"audio", rec2}, {"media", clips[1]}}
                }}
            }});
            CHECK(!noTextErr.isEmpty());
            CHECK(noTextErr.contains("2")); // names line 2

            // audio + voice on the same line -> error
            const QString voiceConflict = editError(projErr, {QJsonObject{
                {"op", "storyboard"},
                {"lines", QJsonArray{QJsonObject{{"audio", rec1}, {"text", "Hi."}, {"voice", voice}, {"media", clips[0]}}}}
            }});
            CHECK(voiceConflict.startsWith("BAD_ARGUMENT") && voiceConflict.contains("audio") && voiceConflict.contains("voice"));

            // audio + speed on the same line -> error
            const QString speedConflict = editError(projErr, {QJsonObject{
                {"op", "storyboard"},
                {"lines", QJsonArray{QJsonObject{{"audio", rec1}, {"text", "Hi."}, {"speed", 1.2}, {"media", clips[0]}}}}
            }});
            CHECK(speedConflict.startsWith("BAD_ARGUMENT") && speedConflict.contains("audio") && speedConflict.contains("speed"));

            // Non-existent audio file -> NOT_FOUND
            const QString missingAudio = editError(projErr, {QJsonObject{
                {"op", "storyboard"},
                {"lines", QJsonArray{QJsonObject{{"audio", QDir(dir).filePath("does_not_exist.wav")},
                                                 {"text", "Hi."}, {"media", clips[0]}}}}
            }});
            CHECK(missingAudio.startsWith("NOT_FOUND"));

            // Nothing was placed or imported on any error
            ProjectData stillEmpty;
            CHECK(ProjectFile::load(projErr, &stillEmpty, nullptr));
            CHECK(stillEmpty.timeline.video[0].clips.isEmpty());
            CHECK(stillEmpty.timeline.audio[0].clips.isEmpty());
            CHECK(stillEmpty.media.isEmpty());
        }
    }

    // ---- 13. K5 Part 3: lead/tail trim (40 ms) + max_gap shortening in CLI op ----
    {
        std::printf("op: K5 Part 3 - recording lead/tail trim (40 ms) and max_gap shortening\n");
        // A: Lead-in/tail silence (0.6s each) always trimmed to ~40 ms even without max_gap
        const QString padded = QDir(dir).filePath("padded.wav");
        writeSegmentedWav(padded, 22050, {{0.6, false}, {1.2, true}, {0.6, false}}); // 2.4 s = 72 frames at 30 fps
        const QString projTrim = QDir(dir).filePath("trim_only.schneidi");
        writeBlankProject(projTrim);
        runCmd("edit", {{"project", projTrim},
                        {"ops", QJsonArray{QJsonObject{
                            {"op", "storyboard"},
                            {"lines", QJsonArray{QJsonObject{{"audio", padded}, {"text", "Trimmed cleanly."}, {"media", clips[0]}}}}
                        }}}});
        {
            ProjectData back;
            CHECK(ProjectFile::load(projTrim, &back, nullptr));
            if (CHECK_EQ(int(back.timeline.audio[0].clips.size()), 1)) {
                const Clip& vc = back.timeline.audio[0].clips[0];
                // Trimmed from 72 frames (~2.4s) to ~38 frames (~1.28s = 1.2s + 2*0.04s)
                CHECK(vc.in >= 14 && vc.in <= 19);
                CHECK(vc.length() >= 35 && vc.length() <= 43);
            }
        }

        // B: max_gap shortens a 1.5 s internal pause to 0.3 s -> 2 clips with fades; action, sfx, captions follow!
        const QString gapped = QDir(dir).filePath("gapped.wav");
        // 0.4s lead + 0.8s speech1 + 1.5s gap + 0.8s speech2 + 0.4s tail = 3.9s (117 frames at 30 fps)
        writeSegmentedWav(gapped, 22050, {{0.4, false}, {0.8, true}, {1.5, false}, {0.8, true}, {0.4, false}});
        const QString projGap = QDir(dir).filePath("max_gap.schneidi");
        writeBlankProject(projGap);
        const QJsonObject injected{
            {gapped, QJsonObject{{"language", "en"},
                                 {"words", QJsonArray{
                                     QJsonArray{450, 1150, "Before"},
                                     QJsonArray{2750, 3450, "boom!"}
                                 }}}}
        };
        const QJsonObject opGap{
            {"op", "storyboard"},
            {"max_gap", 0.3},
            {"captions", "karaoke"},
            {"_transcripts", injected},
            {"lines", QJsonArray{QJsonObject{
                {"audio", gapped},
                {"text", "Before boom!"},
                {"media", clips[0]},
                {"action", "2.5s"},
                {"on", "boom"},
                {"sfx", QJsonArray{QJsonObject{{"sound", "hit"}, {"on", "boom"}}}}
            }}}
        };
        const QJsonObject resGap = runCmd("edit", {{"project", projGap}, {"ops", QJsonArray{opGap}}});
        const QJsonObject sbGap = findStoryboardNote(resGap);
        const QJsonObject line0 = sbGap.value("lines").toArray().first().toObject();
        const QJsonObject shot0 = line0.value("shots").toArray().first().toObject();
        // Original "boom!" was at 2.75 s (2.39 s after lead trim); after cutting 1.2 s of the 1.5 s gap, it lands ~1.19 s!
        const double boomAtS = shot0.value("word_at_s").toDouble();
        CHECK(boomAtS > 0.9 && boomAtS < 1.5);
        CHECK(std::abs(shot0.value("off_ms").toInt()) <= 34);
        // SFX on "boom" follows the exact shortened word time
        const QJsonObject sfx0 = sbGap.value("sfx").toArray().first().toObject();
        CHECK(std::abs(sfx0.value("at_s").toDouble() - boomAtS) < 0.05);

        ProjectData backGap;
        CHECK(ProjectFile::load(projGap, &backGap, nullptr));
        // Voice track has 2 clips from ONE media pool entry, back-to-back, with short fades on the internal cut
        int gappedPoolEntries = 0;
        for (const MediaInfo& m : backGap.media)
            if (QFileInfo(m.path).fileName() == QLatin1String("gapped.wav")) ++gappedPoolEntries;
        CHECK_EQ(gappedPoolEntries, 1);
        if (CHECK_EQ(int(backGap.timeline.audio[0].clips.size()), 2)) {
            const Clip& c0 = backGap.timeline.audio[0].clips[0];
            const Clip& c1 = backGap.timeline.audio[0].clips[1];
            CHECK_EQ(c0.end(), c1.start);
            CHECK(c0.fadeOut > 0);
            CHECK(c1.fadeIn > 0);
            CHECK(c1.end() < 75); // shortened well below original 117 frames!
        }
        // Captions follow shortened timing
        if (CHECK_EQ(int(backGap.timeline.subtitles.size()), 1)) {
            CHECK(backGap.timeline.subtitles[0].cues.last().end <= backGap.timeline.video[0].clips[0].end() + 1);
        }

        // Invalid max_gap <= 0 refused with nothing changed
        const QString projBadGap = QDir(dir).filePath("bad_gap.schneidi");
        writeBlankProject(projBadGap);
        CHECK(editError(projBadGap, {QJsonObject{
            {"op", "storyboard"},
            {"max_gap", -0.2},
            {"lines", QJsonArray{QJsonObject{{"audio", padded}, {"text", "Hi."}, {"media", clips[0]}}}}
        }}).startsWith("BAD_ARGUMENT"));
    }

    // ---- 14. K5 Part 4: per-line speech_rate in storyboard notes (plain number, no target/warning, omitted on silent beat) ----
    {
        std::printf("op: K5 Part 4 - per-line speech_rate in notes\n");
        const QString projRate = QDir(dir).filePath("speech_rate.schneidi");
        writeBlankProject(projRate);
        const QString recRate = QDir(dir).filePath("rec_rate.wav");
        writeSegmentedWav(recRate, 22050, {{0.1, false}, {2.0, true}, {0.1, false}});
        const QJsonObject opRate{
            {"op", "storyboard"},
            {"lines", QJsonArray{
                QJsonObject{{"audio", recRate}, {"text", "Überraschung für schöne Häuser!"}, {"media", clips[0]}},
                QJsonObject{{"hold", "1s"}, {"media", stillPath}}
            }}
        };
        const QJsonObject resRate = runCmd("edit", {{"project", projRate}, {"ops", QJsonArray{opRate}}});
        const QJsonObject sbRate = findStoryboardNote(resRate);
        const QJsonArray nLines = sbRate.value("lines").toArray();
        if (CHECK_EQ(int(nLines.size()), 2)) {
            const QJsonObject l0 = nLines[0].toObject();
            CHECK(l0.value("speech_rate").isDouble());
            // 9 syllables over ~2.0 s -> ~4.5 syllables/s
            const double sr = l0.value("speech_rate").toDouble();
            CHECK(sr > 3.5 && sr < 5.5);
            // Silent beat has no speech_rate
            CHECK(!nLines[1].toObject().contains("speech_rate"));
        }
        // No target or warning about speech rate anywhere in notes
        for (const QJsonValue& nv : resRate.value("notes").toArray())
            if (nv.isString()) CHECK(!nv.toString().contains("speech_rate") && !nv.toString().contains("syllable"));
    }

    // ---- 15. K5 Part 2: op key `audio` (one recording for all spoken lines, ScriptAlign + pause fallback, 1 media entry) ----
    {
        std::printf("op: K5 Part 2 - op key audio (script split, pause split, missing line error, 1 media entry, 1 undo)\n");
        // Single recording with 3 spoken lines separated by clear 1.0 s pauses + 0.2 s intra-line pause in line 2
        // 0.3 lead + 0.9 L1 + 1.0 pause + (0.45 + 0.2 + 0.45) L2 + 1.0 pause + 0.9 L3 + 0.3 tail = 5.5 s
        const QString fullRec = QDir(dir).filePath("full_story.wav");
        writeSegmentedWav(fullRec, 22050, {
            {0.3, false}, {0.9, true}, {1.0, false},
            {0.45, true}, {0.2, false}, {0.45, true},
            {1.0, false}, {0.9, true}, {0.3, false}
        });
        const QByteArray fullBefore = [&] { QFile f(fullRec); f.open(QIODevice::ReadOnly); return f.readAll(); }();

        // A: Op `audio` with injected whisper words + silent beat in between + action, captions, sfx, stress, 1 media entry
        {
            const QString projFull = QDir(dir).filePath("full_script.schneidi");
            writeBlankProject(projFull);
            const QJsonObject injected{
                {fullRec, QJsonObject{{"language", "en"},
                                      {"words", QJsonArray{
                                          QJsonArray{320, 620, "Opening"}, QJsonArray{650, 1150, "line."},
                                          QJsonArray{2220, 2600, "Wait"}, QJsonArray{2870, 3250, "boom!"},
                                          QJsonArray{4320, 4700, "Final"}, QJsonArray{4730, 5150, "beat."}
                                      }}}}
            };
            const QJsonObject opFull{
                {"op", "storyboard"},
                {"audio", fullRec},
                {"captions", "karaoke"},
                {"_transcripts", injected},
                {"lines", QJsonArray{
                    QJsonObject{{"text", "Opening line."}, {"media", clips[0]}},
                    QJsonObject{{"hold", "0.8s"}, {"media", stillPath}},
                    QJsonObject{{"text", "Wait boom!"}, {"media", clips[1]}, {"action", "2.5s"}, {"on", "boom"},
                                {"sfx", QJsonArray{QJsonObject{{"sound", "hit"}}}},
                                {"stress", QJsonArray{"boom"}}},
                    QJsonObject{{"text", "Final beat."}, {"media", clips[2]}}
                }}
            };
            const QJsonObject resFull = runCmd("edit", {{"project", projFull}, {"ops", QJsonArray{opFull}}});
            const QJsonObject sbFull = findStoryboardNote(resFull);
            const QJsonArray nLines = sbFull.value("lines").toArray();
            if (CHECK_EQ(int(nLines.size()), 4)) {
                CHECK(nLines[0].toObject().value("speech_rate").toDouble() > 0.0);
                CHECK(!nLines[1].toObject().contains("speech_rate")); // silent beat
                const QJsonObject sh2 = nLines[2].toObject().value("shots").toArray().first().toObject();
                CHECK_EQ(sh2.value("word").toString(), QString("boom!"));
                CHECK(std::abs(sh2.value("off_ms").toInt()) <= 34);
            }

            // Original recording untouched, no sidecar .words.json
            const QByteArray fullAfter = [&] { QFile f(fullRec); f.open(QIODevice::ReadOnly); return f.readAll(); }();
            CHECK_EQ(fullAfter, fullBefore);
            CHECK(!QFileInfo::exists(fullRec + ".words.json"));

            ProjectData back;
            CHECK(ProjectFile::load(projFull, &back, nullptr));
            // Exactly ONE media pool entry for full_story.wav (no new audio files created)
            int poolCount = 0;
            for (const MediaInfo& m : back.media)
                if (QFileInfo(m.path).fileName() == QLatin1String("full_story.wav")) ++poolCount;
            CHECK_EQ(poolCount, 1);

            // 3 voice clips on A1, all referencing fullRec with strictly ascending non-overlapping in/out source ranges
            if (CHECK_EQ(int(back.timeline.audio[0].clips.size()), 3)) {
                const Clip& v0 = back.timeline.audio[0].clips[0];
                const Clip& v1 = back.timeline.audio[0].clips[1];
                const Clip& v2 = back.timeline.audio[0].clips[2];
                CHECK_EQ(v0.mediaPath, fullRec);
                CHECK_EQ(v1.mediaPath, fullRec);
                CHECK_EQ(v2.mediaPath, fullRec);
                CHECK(v0.out < v1.in && v1.out < v2.in);
                // Line 2 is a silent beat (24 frames = 0.8s) -> gap between v0 and v1 includes line 2
                CHECK(v1.start >= back.timeline.video[0].clips[2].start);
            }

            // `check` must report no false audio_hole warnings
            const QJsonObject chk = runCmd("check", {{"source", projFull}});
            for (const QJsonValue& iv : chk.value("issues").toArray()) {
                const QJsonObject io = iv.toObject();
                if (io.value("severity").toString() == QLatin1String("warning"))
                    CHECK(io.value("check").toString() != QLatin1String("audio_hole"));
            }

            // One undo step restores empty timeline
            FakeLiveHost host;
            ProjectData init;
            init.format = {320, 180, {30, 1}};
            init.timeline = emptyTimeline();
            host.project.load(init);
            host.path = QDir(dir).filePath("live_full.schneidi");
            Cli::Live::ScopedHost guard(&host);
            const int undoBefore = host.project.undoStack()->index();
            runCmd("edit", {{"project", "@app"}, {"ops", QJsonArray{opFull}}});
            CHECK_EQ(host.project.undoStack()->index(), undoBefore + 1);
            host.project.undoStack()->undo();
            CHECK(host.project.timeline().video[0].clips.isEmpty());
            for (const Track& a : host.project.timeline().audio) CHECK(a.clips.isEmpty());
        }

        // B: Op `audio` WITHOUT whisper: clear pauses succeed; ambiguous pauses fail with clear instructions
        {
            const QString projPause = QDir(dir).filePath("full_pause.schneidi");
            writeBlankProject(projPause);
            const QJsonObject opPause{
                {"op", "storyboard"},
                {"audio", fullRec},
                {"captions", "word"},
                {"lines", QJsonArray{
                    QJsonObject{{"text", "Opening line."}, {"media", clips[0]}},
                    QJsonObject{{"text", "Middle line here."}, {"media", clips[1]}},
                    QJsonObject{{"text", "Final beat."}, {"media", clips[2]}}
                }}
            };
            runCmd("edit", {{"project", projPause}, {"ops", QJsonArray{opPause}}});
            ProjectData back;
            CHECK(ProjectFile::load(projPause, &back, nullptr));
            if (CHECK_EQ(int(back.timeline.audio[0].clips.size()), 3)) {
                CHECK(back.timeline.audio[0].clips[0].out < back.timeline.audio[0].clips[1].in);
                CHECK(back.timeline.audio[0].clips[1].out < back.timeline.audio[0].clips[2].in);
            }

            // Ambiguous pauses (3 equal 0.7 s pauses for 3 lines) -> error saying what to do, nothing placed
            const QString ambRec = QDir(dir).filePath("amb_story.wav");
            writeSegmentedWav(ambRec, 22050, {
                {0.2, false}, {0.6, true}, {0.7, false}, {0.6, true}, {0.7, false}, {0.6, true}, {0.7, false}, {0.6, true}, {0.2, false}
            });
            const QString projAmb = QDir(dir).filePath("full_amb.schneidi");
            writeBlankProject(projAmb);
            const QString ambErr = editError(projAmb, {QJsonObject{
                {"op", "storyboard"},
                {"audio", ambRec},
                {"lines", QJsonArray{
                    QJsonObject{{"text", "One."}, {"media", clips[0]}},
                    QJsonObject{{"text", "Two."}, {"media", clips[1]}},
                    QJsonObject{{"text", "Three."}, {"media", clips[2]}}
                }}
            }});
            CHECK(!ambErr.isEmpty());
            CHECK(ambErr.contains("whisper", Qt::CaseInsensitive) && ambErr.contains("audio", Qt::CaseInsensitive));
            ProjectData ambEmpty;
            CHECK(ProjectFile::load(projAmb, &ambEmpty, nullptr));
            CHECK(ambEmpty.timeline.video[0].clips.isEmpty());
            CHECK(ambEmpty.media.isEmpty());
        }

        // C: Missing line text with op `audio` + injected words -> error naming line, its text, and what was heard
        {
            const QString projMissLine = QDir(dir).filePath("full_miss.schneidi");
            writeBlankProject(projMissLine);
            const QJsonObject injected{
                {fullRec, QJsonObject{{"language", "en"},
                                      {"words", QJsonArray{
                                          QJsonArray{320, 620, "Opening"}, QJsonArray{650, 1150, "line."},
                                          QJsonArray{2220, 2600, "Something"}, QJsonArray{2870, 3250, "else!"}
                                      }}}}
            };
            const QString missErr = editError(projMissLine, {QJsonObject{
                {"op", "storyboard"},
                {"audio", fullRec},
                {"_transcripts", injected},
                {"lines", QJsonArray{
                    QJsonObject{{"text", "Opening line."}, {"media", clips[0]}},
                    QJsonObject{{"text", "Totally missing words."}, {"media", clips[1]}}
                }}
            }});
            CHECK(!missErr.isEmpty());
            CHECK(missErr.contains("2"));
            CHECK(missErr.contains("Totally missing words."));
            CHECK(missErr.contains("Something"));
        }

        // D: Validation conflicts with op `audio`
        {
            const QString projConf = QDir(dir).filePath("full_conf.schneidi");
            writeBlankProject(projConf);
            CHECK(editError(projConf, {QJsonObject{
                {"op", "storyboard"}, {"audio", fullRec}, {"voice", voice},
                {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"media", clips[0]}}}}
            }}).startsWith("BAD_ARGUMENT"));
            CHECK(editError(projConf, {QJsonObject{
                {"op", "storyboard"}, {"audio", fullRec}, {"speed", 1.2},
                {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"media", clips[0]}}}}
            }}).startsWith("BAD_ARGUMENT"));
            CHECK(editError(projConf, {QJsonObject{
                {"op", "storyboard"}, {"audio", fullRec},
                {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"audio", fullRec}, {"media", clips[0]}}}}
            }}).startsWith("BAD_ARGUMENT"));
            CHECK(editError(projConf, {QJsonObject{
                {"op", "storyboard"}, {"audio", fullRec},
                {"lines", QJsonArray{QJsonObject{{"text", "One."}, {"voice", voice}, {"media", clips[0]}}}}
            }}).startsWith("BAD_ARGUMENT"));
            CHECK(editError(projConf, {QJsonObject{
                {"op", "storyboard"}, {"audio", fullRec},
                {"lines", QJsonArray{QJsonObject{{"hold", "1s"}, {"media", stillPath}}}}
            }}).startsWith("BAD_ARGUMENT"));
            ProjectData confEmpty;
            CHECK(ProjectFile::load(projConf, &confEmpty, nullptr));
            CHECK(confEmpty.timeline.video[0].clips.isEmpty());
            CHECK(confEmpty.media.isEmpty());
        }
    }
    {
        std::printf("op: split past EOF keeps existing audio\n");
        const QString rec = QDir(dir).filePath("short.wav");
        writeSegmentedWav(rec, 22050, {{1.0, true}});
        const QString proj = QDir(dir).filePath("short.schneidi");
        writeBlankProject(proj, {25, 1});
        runCmd("import", {{"project", proj}, {"files", QJsonArray{rec}}});
        ProjectData d;
        CHECK(ProjectFile::load(proj, &d, nullptr));
        for (MediaInfo& m : d.media)
            if (m.path == rec) m.transcripts = {{0, "en", {w(600, 1000, "alpha"), w(1000, 1200, "beta")}}};
        Clip keep;
        keep.id = 42;
        keep.mediaPath = rec;
        keep.start = 26;
        keep.out = 23;
        d.timeline.audio[0].clips << keep;
        CHECK(ProjectFile::save(d, proj, nullptr));
        const QJsonObject op{{"op", "storyboard"}, {"audio", rec}, {"pause", 0}, {"tail", 0}, {"voice_track", "A1"},
                             {"lines", QJsonArray{QJsonObject{{"text", "alpha"}, {"media", stillPath}},
                                                  QJsonObject{{"text", "beta"}, {"media", stillPath}}}}};
        const QString error = editError(proj, {op});
        CHECK(!error.isEmpty());
        CHECK(ProjectFile::load(proj, &d, nullptr));
        CHECK_EQ(d.timeline.audio[0].clips.last().id, keep.id);
    }

    // ---- An existing transcript of a recording is the user's: used, never overwritten ----
    {
        std::printf("op: recording with an existing transcript keeps it\n");
        const QString rec = QDir(dir).filePath("rec_keep.wav");
        writeSegmentedWav(rec, 22050, {{0.2, false}, {1.0, true}, {0.2, false}});
        const QString proj = QDir(dir).filePath("rec_keep.schneidi");
        writeBlankProject(proj);
        runCmd("import", {{"project", proj}, {"files", QJsonArray{rec}}});
        ProjectData d;
        CHECK(ProjectFile::load(proj, &d, nullptr));
        const MediaTranscript mine{0, "en", {w(250, 600, "Helo"), w(650, 1100, "wrld")}};
        for (MediaInfo& m : d.media)
            if (m.path == rec) m.transcripts = {mine};
        CHECK(ProjectFile::save(d, proj, nullptr));
        const QJsonObject injected{
            {rec, QJsonObject{{"language", "en"}, {"words", QJsonArray{QJsonArray{300, 900, "other"}}}}}};
        runCmd("edit", {{"project", proj},
                        {"ops", QJsonArray{QJsonObject{
                             {"op", "storyboard"}, {"_transcripts", injected},
                             {"lines", QJsonArray{QJsonObject{{"audio", rec}, {"text", "Hello world."},
                                                              {"media", clips[0]}}}}}}}});
        ProjectData after;
        CHECK(ProjectFile::load(proj, &after, nullptr));
        bool found = false;
        for (const MediaInfo& m : after.media)
            if (m.path == rec) found = m.transcript(0) && *m.transcript(0) == mine;
        CHECK(found);
    }

    {
        std::printf("op: repeat estimated max_gap\n");
        const QString rec = QDir(dir).filePath("repeat.wav");
        writeSegmentedWav(rec, 22050, {{0.8, true}, {1.6, false}, {0.8, true}});
        const QJsonObject line{{"audio", rec}, {"text", "hello world"}, {"media", stillPath}};
        for (const FrameRate rate : {FrameRate{30, 1}, FrameRate{30000, 1001}}) {
            const QString proj = QDir(dir).filePath(QString("repeat_%1.schneidi").arg(rate.fps()));
            writeBlankProject(proj, rate);
            QJsonObject op{{"op", "storyboard"}, {"lines", QJsonArray{line}}, {"max_gap", 0.4}, {"tail", 0}};
            runCmd("edit", {{"project", proj}, {"ops", QJsonArray{op}}});
            op["at"] = 150;
            runCmd("edit", {{"project", proj}, {"ops", QJsonArray{op}}});
            ProjectData d;
            CHECK(ProjectFile::load(proj, &d, nullptr));
            const auto& shots = d.timeline.video[0].clips;
            if (CHECK_EQ(shots.size(), 2)) {
                CHECK_EQ(shots.first().length(), rate.fps() == 30 ? 60 : 61);
                CHECK_EQ(shots.last().length(), shots.first().length());
            }
        }
    }

    // ---- max_gap with a measured transcript whose word count differs from the script ----
    {
        std::printf("op: max_gap with a different word count in the transcript\n");
        const QString rec = QDir(dir).filePath("rec_count.wav");
        writeSegmentedWav(rec, 22050, {{0.2, false}, {1.0, true}, {1.3, false}, {0.8, true}, {0.2, false}});
        const QString proj = QDir(dir).filePath("rec_count.schneidi");
        writeBlankProject(proj);
        const QJsonObject injected{
            {rec, QJsonObject{{"language", "en"},
                              {"words", QJsonArray{QJsonArray{200, 600, "one"}, QJsonArray{700, 1200, "two"},
                                                   QJsonArray{2500, 3300, "threefour"}}}}}};
        runCmd("edit", {{"project", proj},
                        {"ops", QJsonArray{QJsonObject{
                             {"op", "storyboard"}, {"_transcripts", injected}, {"max_gap", 0.3},
                             {"lines", QJsonArray{QJsonObject{{"audio", rec}, {"text", "One two three four."},
                                                              {"media", clips[0]}}}}}}}});
        ProjectData after;
        CHECK(ProjectFile::load(proj, &after, nullptr));
        if (CHECK(!after.timeline.audio.isEmpty())) CHECK_EQ(int(after.timeline.audio[0].clips.size()), 2);
    }

    {
        std::printf("op: fractional trim aligns shots and captions\n");
        const QString rec = QDir(dir).filePath("fractional.wav");
        writeSegmentedWav(rec, 48000, {{0.16, false}, {0.84, true}});
        const QString proj = QDir(dir).filePath("fractional.schneidi");
        writeBlankProject(proj, {30000, 1001});
        const QJsonArray words{QJsonArray{160, 350, "Hello"}, QJsonArray{350, 800, "world"}};
        const QJsonObject injected{{rec, QJsonObject{{"language", "en"}, {"words", words}}}};
        const QJsonArray shots{QJsonObject{{"media", clips[0]}}, QJsonObject{{"from", 2}, {"media", clips[1]}}};
        const QJsonObject line{{"audio", rec}, {"shots", shots}};
        runCmd("edit", {{"project", proj}, {"ops", QJsonArray{QJsonObject{
            {"op", "storyboard"}, {"_transcripts", injected}, {"captions", "karaoke"}, {"lines", QJsonArray{line}}}}}});
        ProjectData d;
        CHECK(ProjectFile::load(proj, &d, nullptr));
        CHECK_EQ(d.timeline.audio[0].clips.first().in, 4);
        CHECK_EQ(d.timeline.video[0].clips.last().start, 6);
        const SubtitleCue& cue = d.timeline.subtitles.first().cues.first();
        if (CHECK_EQ(cue.words.size(), 2)) CHECK_EQ(cue.start + cue.words[1].from, 6);
    }

    // ---- Pause split + max_gap: the words stored on the recording are in the file's time ----
    {
        std::printf("op: stored estimated words stay in source time after max_gap\n");
        const QString rec = QDir(dir).filePath("rec_src.wav");
        writeSegmentedWav(rec, 22050, {{0.2, false}, {0.8, true}, {1.5, false}, {0.8, true},
                                       {2.6, false}, {0.8, true}, {0.2, false}});
        const QString proj = QDir(dir).filePath("rec_src.schneidi");
        writeBlankProject(proj);
        runCmd("edit", {{"project", proj},
                        {"ops", QJsonArray{QJsonObject{
                             {"op", "storyboard"}, {"audio", rec}, {"max_gap", 0.3},
                             {"lines", QJsonArray{
                                  QJsonObject{{"text", "one two three four"}, {"media", clips[0]}},
                                  QJsonObject{{"text", "five"}, {"media", clips[1]}}}}}}}});
        ProjectData after;
        CHECK(ProjectFile::load(proj, &after, nullptr));
        bool checked = false;
        for (const MediaInfo& m : after.media) {
            if (m.path != rec || !m.transcript(0) || m.transcript(0)->words.size() != 5) continue;
            checked = true;
            const QVector<TranscriptWord>& words = m.transcript(0)->words;
            CHECK(words[3].to >= 3100); // line 1 ends at 3300 ms in the file
            CHECK(words[4].from >= 5700);
        }
        CHECK(checked);
    }

}

} // namespace

int main(int argc, char** argv)
{
    if (qEnvironmentVariableIsSet("SCHNEIDI_FAKE_PIPER")) {
        QCoreApplication app(argc, argv);
        return fakePiper(app.arguments());
    }
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("storyboard");
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    QDir(Extensions::rootDir()).removeRecursively();

    testGaplessSlotsAndTail();
    testActionAlignmentAndMisses();
    testActionMissNotes();
    testSfxPlanning();
    testStressPlanning();
    testMusicPlanning();
    testSlowDownAndTooShort();
    testSilentBeatAndTwoShots();
    testVoiceTrimAndMaxGap();
    testSpeechRate();
    testSingleAudioSplit();
    testFrameRates30And2997();

    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString log = tmp.filePath("piper.log");
    qputenv("SCHNEIDI_PIPER", QCoreApplication::applicationFilePath().toUtf8());
    qputenv("SCHNEIDI_FAKE_PIPER", log.toUtf8());
    const QString voice = tmp.filePath("en_US-test-medium.onnx");
    QFile(voice).open(QIODevice::WriteOnly);
    QFile(voice + ".json").open(QIODevice::WriteOnly);
    qputenv("SCHNEIDI_TTS_WORDS", "estimate");

    testCliStoryboardOp(tmp.path(), voice, log);

    qunsetenv("SCHNEIDI_FAKE_PIPER");
    qunsetenv("SCHNEIDI_PIPER");
    QDir(Extensions::rootDir()).removeRecursively();
    return Check::result();
}
