// SPDX-License-Identifier: AGPL-3.0-only
// The recipe talk knows the speakers (0.27): one microphone per person (voice tracks, or the angles of a multicam
// clip). Pure parts (core/Conversation, PauseCut with speakers): who talks per frame with bleed, turns, shares,
// cutaway rules (long turns only, never near a turn's edges, to the listener), shots, frames through the cut, the
// label hook; a pause only where nobody talks, a turn change keeps its gap. Then `direct recipe:talk` on synthetic
// two-microphone material: without multicam only pauses (turn gaps kept, shares as notes, no cutaways), with a
// multicam clip whose angles are the microphones the picture follows the speaker with a cutaway to the listener in a
// long monologue, the sound stays on one angle, and in the app the apply is one undo step.
#include "cli/Commands.h"
#include "cli/Live.h"
#include "core/Conversation.h"
#include "core/LiveHost.h"
#include "core/PauseCut.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"

#include "check.h"
#include "synth_sounds.h"

#include <QDir>
#include <QEventLoop>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTimer>
#include <QUndoStack>

#include <cmath>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return Cli::execute(*cmd, Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("       %s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return {{"error", e.code}, {"message", e.message}};
    }
}

class FakeApp : public LiveHost {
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

QStringList noteKeys(const QJsonObject& session)
{
    QStringList keys;
    for (const QJsonValue& n : session["notes"].toArray()) keys << n["key"].toString();
    return keys;
}

void pureParts()
{
    using namespace Conversation;
    // Who talks: the loudest against its own threshold; the other microphone's bleed (20 dB lower) never wins
    {
        std::vector<float> a(30, 0.001f), b(30, 0.001f);
        for (int f = 0; f < 10; ++f) a[size_t(f)] = 0.3f, b[size_t(f)] = 0.03f;
        for (int f = 10; f < 20; ++f) b[size_t(f)] = 0.3f, a[size_t(f)] = 0.03f;
        const std::vector<int> who = whoFromLevels({a, b}, {-40, -40}, 30);
        CHECK_EQ(who[5], 0);
        CHECK_EQ(who[15], 1);
        CHECK_EQ(who[25], -1);
        // A noisy microphone (threshold -25 dB) with the same level as a clean one (-45 dB): the clean one is further above
        const std::vector<int> noisy = whoFromLevels({std::vector<float>(5, 0.1f), std::vector<float>(5, 0.1f)}, {-25, -45}, 5);
        CHECK_EQ(noisy[0], 1);
    }
    // The hook for a speaker model: labelled spans give the same list
    {
        const std::vector<int> who = whoFromLabels({{0, 10, 1}, {20, 30, 0}, {25, 40, 1}}, 35);
        CHECK_EQ(who[5], 1);
        CHECK_EQ(who[15], -1);
        CHECK_EQ(who[22], 0);
        CHECK_EQ(who[34], 1);
        CHECK_EQ(int(who.size()), 35);
    }
    // Turns: a short interjection joins the turn before, nobody's frames too; a short first run the one after
    {
        std::vector<int> who;
        who.insert(who.end(), 100, 0);
        who.insert(who.end(), 10, 1);
        who.insert(who.end(), 100, 0);
        who.insert(who.end(), 20, -1);
        who.insert(who.end(), 100, 1);
        const QVector<Turn> t = turns(who, 50);
        if (CHECK_EQ(t.size(), 2)) {
            CHECK(t[0] == (Turn{0, 230, 0, 200})); // speech: its 200 frames, not the 20 of nobody or B's 10
            CHECK(t[1] == (Turn{230, 330, 1, 100}));
        }
        const QVector<Share> sh = shares(who, t, 2);
        CHECK_EQ(sh[0].frames, 200);
        CHECK_EQ(sh[1].frames, 110);
        CHECK_EQ(sh[0].turns, 1);
        CHECK_EQ(sh[1].longest, 100);
        CHECK_EQ(sh[0].longest, 200); // speech, not the 230 frames of the turn
        CHECK(std::abs(sh[0].share - 200.0 / 310) < 1e-9);
        std::vector<int> late(10, 1);
        late.insert(late.end(), 100, 0);
        const QVector<Turn> l = turns(late, 50);
        if (CHECK_EQ(l.size(), 1)) CHECK(l[0] == (Turn{0, 110, 0, 100}));
        CHECK(turns(std::vector<int>(50, -1), 10).isEmpty());
    }
    // Cutaways: long turns only, floor(length / every) of them, never within `edge` of the turn's start or end, to
    // the speaker of the turn before (else after); none without a listener that can be shown
    {
        CutawayParams p;
        p.every = 200;
        p.length = 38;
        p.edge = 50;
        const QVector<Turn> t{{0, 500, 0}, {500, 600, 1}, {600, 900, 0}};
        const QVector<Cutaway> c = cutaways(t, {true, true}, p);
        int inFirst = 0, inLast = 0;
        for (const Cutaway& x : c) {
            CHECK_EQ(x.to - x.from, 38);
            CHECK(x.speaker == 0 && x.listener == 1);
            const Turn& turn = x.from < 500 ? t[0] : t[2];
            CHECK(x.from >= turn.from + p.edge);
            CHECK(x.to <= turn.to - p.edge);
            CHECK(!(x.from < 600 && x.to > 500)); // never in the listener's own (short) turn
            (x.from < 500 ? inFirst : inLast)++;
        }
        CHECK_EQ(inFirst, 2); // 500 frames: 2
        CHECK_EQ(inLast, 1);  // 300 frames: 1
        CHECK(cutaways(t, {true, false}, p).isEmpty()); // the listener has no picture
        // A turn just over `every` whose edges leave no room: none
        p.edge = 100;
        CHECK(cutaways({{0, 220, 0}, {220, 300, 1}}, {true, true}, p).isEmpty());
        p.every = 0;
        CHECK(cutaways(t, {true, true}, p).isEmpty());
        // Only in speech (review 29.11.): a turn of 150 frames of speech + 250 of trailing silence is no monologue;
        // a long one never gets a cutaway in a pause inside it or in its trailing silence
        p.every = 200;
        p.edge = 50;
        CHECK(cutaways({{0, 400, 0}, {400, 500, 1}}, {true, true}, p, {{150, 400}}).isEmpty());
        const QVector<QPair<int, int>> quiet{{280, 330}, {600, 800}};
        const QVector<Cutaway> sp = cutaways({{0, 800, 0}, {800, 900, 1}}, {true, true}, p, quiet);
        CHECK_EQ(sp.size(), 2); // 550 frames of speech
        for (const Cutaway& x : sp) {
            CHECK(x.from >= 50 && x.to <= 600 - 50);
            for (const auto& q : quiet) CHECK(!(x.from < q.second && q.first < x.to));
        }
    }
    // Shots: a speaker without a picture keeps the shot before; each a little before the voice, the first at start
    {
        const QVector<Turn> t{{10, 100, 0}, {100, 200, 1}, {200, 300, 0}, {300, 400, 2}};
        const QVector<Shot> s = shots(t, {true, false, true}, 5, 0); // B has no picture: A stays through B's turn
        if (CHECK_EQ(s.size(), 2)) {
            CHECK(s[0] == (Shot{0, 0}));
            CHECK(s[1] == (Shot{295, 2}));
        }
        const QVector<Shot> all = shots(t, {true, true, true}, 5, 0);
        if (CHECK_EQ(all.size(), 4)) {
            CHECK(all[1] == (Shot{95, 1}));
            CHECK(all[3] == (Shot{295, 2}));
        }
    }
    // Frames through the cut
    {
        const QVector<QPair<int, int>> removed{{30, 40}, {10, 20}};
        CHECK_EQ(afterCut(5, removed), 5);
        CHECK_EQ(afterCut(15, removed), 10);
        CHECK_EQ(afterCut(25, removed), 15);
        CHECK_EQ(afterCut(35, removed), 20);
        CHECK_EQ(afterCut(45, removed), 25);
    }
    // PauseCut with speakers: a pause only where nobody talks; a turn change keeps turnGap, the same speaker the pads
    {
        const int n = 300;
        std::vector<bool> qa(n, false), qb(n, false);
        std::vector<int> who(n, -1);
        for (int f = 0; f < 100; ++f) who[size_t(f)] = 0, qb[size_t(f)] = true;          // A talks
        for (int f = 100; f < 150; ++f) qa[size_t(f)] = qb[size_t(f)] = true;           // nobody
        for (int f = 150; f < 220; ++f) who[size_t(f)] = 1, qa[size_t(f)] = true;       // B talks, A quiet
        for (int f = 220; f < 260; ++f) qa[size_t(f)] = qb[size_t(f)] = true;           // nobody
        for (int f = 260; f < n; ++f) who[size_t(f)] = 1, qa[size_t(f)] = true;         // B again
        const QVector<PauseCut::Range> r = PauseCut::pauses({qa, qb}, {0, 1}, 15, 4, nullptr, &who, 10);
        if (CHECK_EQ(r.size(), 2)) {
            CHECK_EQ(r[0].from, 105); // 10 frames of the turn change stay, half on each side
            CHECK_EQ(r[0].to, 145);
            CHECK(r[0].turn && r[0].before == 0 && r[0].after == 1);
            CHECK_EQ(r[1].from, 224); // within B's turn: the pads
            CHECK_EQ(r[1].to, 256);
            CHECK(!r[1].turn && r[1].before == 1 && r[1].after == 1);
        }
        // turnGap < 0: named, but cut like any pause
        const QVector<PauseCut::Range> plain = PauseCut::pauses({qa, qb}, {0, 1}, 15, 4, nullptr, &who, -1);
        if (CHECK_EQ(plain.size(), 2)) {
            CHECK(plain[0].turn);
            CHECK_EQ(plain[0].from, 104);
        }
        // Without speakers as before
        const QVector<PauseCut::Range> none = PauseCut::pauses({qa, qb}, {0, 1}, 15, 4);
        if (CHECK_EQ(none.size(), 2)) CHECK(!none[0].turn && none[0].before < 0);
    }
}

// Two microphones (each hears the other 20 dB lower): A 0.3-3.5 s, B 4.7-8.0 and 9.3-11.0 s; nobody 3.5-4.7 (a turn
// change) and 8.0-9.3 (B thinking)
QString twoMics(const QString& dir)
{
    const int rate = 48000;
    Synth::Builder va(rate, 12.0, 21), vb(rate, 12.0, 22);
    Synth::speech(va, 0.3, 3.2);
    Synth::speech(vb, 4.7, 3.3, 180);
    Synth::speech(vb, 9.3, 1.7, 180);
    Synth::Builder ma(rate, 12.0, 23), mb(rate, 12.0, 24);
    ma.floor();
    mb.floor();
    for (size_t i = 0; i < ma.s.size(); ++i) {
        ma.s[i] += va.s[i] + 0.1f * vb.s[i];
        mb.s[i] += vb.s[i] + 0.1f * va.s[i];
    }
    const QString a = QDir(dir).filePath("anna.wav"), b = QDir(dir).filePath("ben.wav");
    Synth::writeWav(a, ma.s, rate);
    Synth::writeWav(b, mb.s, rate);
    const QString project = QDir(dir).filePath("talk.schneidi");
    run("new", {{"project", project}, {"width", 320}, {"height", 180}, {"fps", 25}});
    run("edit", {{"project", project},
                 {"ops", QJsonArray{QJsonObject{{"op", "place"}, {"media", a}, {"at", 0}, {"track", "A1"}},
                                    QJsonObject{{"op", "place"}, {"media", b}, {"at", 0}, {"track", "A2"}}}}});
    return project;
}

void withoutMulticam(const QString& dir)
{
    const QString talk = twoMics(dir);
    const QJsonObject r = run("direct", {{"recipe", "talk"}, {"project", talk},
                                         {"options", QJsonObject{{"fillers", true}, {"tracks", "A1,A2"}}}});
    const QJsonObject s = r["session"].toObject();
    const QJsonArray list = s["suggestions"].toArray();
    bool turn = false, inB = false;
    for (const QJsonValue& v : list) {
        const double from = v["from_s"].toDouble(), to = v["to_s"].toDouble();
        CHECK(v["kind"].toString() != "cutaway");
        // Nobody's pause only: never inside B's answer (A is quiet there)
        if (from < 7.4 && to > 4.9) inB = true;
        if (from > 2.9 && to < 4.9) {
            turn = true;
            if (CHECK_EQ(v["reason"]["key"].toString(), QString("turn_pause"))) {
                CHECK_EQ(v["reason"]["values"]["from"].toString(), QString("anna"));
                CHECK_EQ(v["reason"]["values"]["to"].toString(), QString("ben"));
                // 0.4 s of the turn change stay (not the 2 x 0.15 s pads)
                CHECK(std::abs(v["reason"]["values"]["gap"].toDouble() - 0.4) < 0.05);
                CHECK(v["labels"].toArray().contains("turn"));
            }
        }
        if (from > 7.2 && to < 9.5) {
            CHECK_EQ(v["reason"]["key"].toString(), QString("pause")); // B goes on: the pads
            CHECK(std::abs(v["reason"]["values"]["s"].toDouble() - v["reason"]["values"]["cut"].toDouble() - 0.3) < 0.05);
        }
    }
    CHECK(turn);
    CHECK(!inB);
    if (!turn || inB) std::printf("       %s\n", QJsonDocument(list).toJson().constData());
    // Per speaker: share and turns as fixed note keys; no multicam: no picture notes, works without whisper
    const QStringList keys = noteKeys(s);
    CHECK_EQ(keys.count("speaker_share"), 2);
    CHECK(!keys.contains("follow_speaker") && !keys.contains("no_speaker_angles"));
    CHECK(keys.contains("no_transcript_fillers"));
    for (const QJsonValue& n : s["notes"].toArray())
        if (n["key"].toString() == "speaker_share" && n["values"]["name"].toString() == "ben") {
            CHECK_EQ(n["values"]["n"].toInt(), 1); // one turn (the pause inside it is no turn change)
            CHECK(n["values"]["share"].toInt() > 50);
        }
    // turn_gap_s false: a turn change is cut like any pause
    const QJsonObject plain = run("direct", {{"recipe", "talk"}, {"project", talk},
                                             {"options", QJsonObject{{"turn_gap_s", false}, {"tracks", "A1,A2"}}}});
    for (const QJsonValue& v : plain["session"]["suggestions"].toArray())
        if (v["from_s"].toDouble() > 2.9 && v["to_s"].toDouble() < 4.9)
            CHECK(std::abs(v["reason"]["values"]["gap"].toDouble() - 0.3) < 0.05);
    CHECK_EQ(run("direct", {{"recipe", "talk"}, {"project", talk}, {"options", QJsonObject{{"turn_gap_s", "soon"}}}})["error"].toString(),
             QString("BAD_ARGUMENT"));
    // Apply: one edit, the copy shorter by what was cut, no camera cuts
    const double before = run("info", {{"project", talk}, {"summary", true}})["timeline"].toObject()["length_s"].toDouble();
    const QJsonObject cut = run("direct", {{"session", s["id"]}, {"apply", QJsonObject{{"on", "all"}}}});
    CHECK(!cut.contains("error"));
    CHECK(!cut.contains("camera"));
    const double after = run("info", {{"project", talk}, {"timeline", cut["timeline"]}, {"summary", true}})["timeline"].toObject()["length_s"].toDouble();
    CHECK(std::abs(before - after - cut["removed_s"].toDouble()) < 0.1);
}

// Two cameras, each with its person's microphone (sine voices, the other one 20 dB lower): A 0.5-13 s (a monologue),
// B 14.2-19 s, A 20-24 s
QString multicamTalk(const QString& dir)
{
    const auto voice = [](double hz, const QString& when) {
        return QString("0.4*sin(2*PI*%1*t)*(%2)+0.003*(random(0)-0.5)").arg(hz).arg(when);
    };
    const QString onA = "between(t,0.5,13)+between(t,20,24)", onB = "between(t,14.2,19)";
    const auto make = [&](const QString& path, const QString& color, const QString& expr) {
        return Check::makeMedia(path, {"-f", "lavfi", "-i", QString("color=%1:size=160x90:rate=25:duration=25").arg(color),
                                       "-f", "lavfi", "-i", QString("aevalsrc='%1':s=48000:d=25").arg(expr), "-c:v",
                                       "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "pcm_s16le",
                                       "-shortest"});
    };
    const QString va = make(QDir(dir).filePath("camA.mkv"), "red", voice(300, onA) + "+" + voice(450, onB).replace("0.4*", "0.04*"));
    const QString vb = make(QDir(dir).filePath("camB.mkv"), "blue", voice(450, onB) + "+" + voice(300, onA).replace("0.4*", "0.04*"));
    if (va.isEmpty() || vb.isEmpty()) return {};
    const QString project = QDir(dir).filePath("cams.schneidi");
    run("new", {{"project", project}, {"fps", 25}});
    run("edit", {{"project", project},
                 {"ops", QJsonArray{QJsonObject{{"op", "multicam"}, {"name", "Talk"}, {"sync", "start"},
                                                {"files", QJsonArray{va, vb}}, {"at", 0}}}}});
    return project;
}

void withMulticam(const QString& dir)
{
    const QString talk = multicamTalk(dir);
    if (!CHECK(!talk.isEmpty())) return;
    const QJsonObject r = run("direct", {{"recipe", "talk"}, {"project", talk}});
    const QJsonObject s = r["session"].toObject();
    const QStringList keys = noteKeys(s);
    CHECK_EQ(keys.count("speaker_share"), 2); // the angles' microphones are the speakers
    CHECK(keys.contains("follow_speaker"));
    int cutaways = 0, turns = 0;
    for (const QJsonValue& v : s["suggestions"].toArray()) {
        const double from = v["from_s"].toDouble(), to = v["to_s"].toDouble();
        if (v["kind"].toString() == "cutaway") {
            ++cutaways;
            CHECK_EQ(v["reason"]["key"].toString(), QString("cutaway"));
            CHECK_EQ(v["reason"]["values"]["name"].toString(), QString("camB"));
            CHECK_EQ(v["reason"]["values"]["speaker"].toString(), QString("camA"));
            // In A's monologue, never in its first or last 2 s, 1.5 s long
            CHECK(from >= 0.5 + 2.0 - 0.1 && to <= 14.2 - 2.0 + 0.1);
            CHECK(std::abs(to - from - 1.5) < 0.05);
        } else {
            CHECK(!(from < 12.8 && to > 0.7));  // A talks
            CHECK(!(from < 18.8 && to > 14.4)); // B talks
            turns += v["reason"]["key"].toString() == "turn_pause";
        }
    }
    CHECK_EQ(cutaways, 1);
    CHECK_EQ(turns, 2);
    // Without cutaways or without following: none of them
    const QJsonObject off = run("direct", {{"recipe", "talk"}, {"project", talk}, {"options", QJsonObject{{"cutaway_s", 0}}}});
    for (const QJsonValue& v : off["session"]["suggestions"].toArray()) CHECK(v["kind"].toString() != "cutaway");

    // Apply: the picture follows the speaker (A, cutaway B, A, B, A), the sound stays on one angle
    const QJsonObject cut = run("direct", {{"session", s["id"]}, {"apply", QJsonObject{{"on", "all"}}}});
    if (!CHECK(!cut.contains("error"))) return;
    CHECK_EQ(cut["camera"]["cutaways"].toInt(), 1);
    ProjectData d;
    QString error;
    CHECK(ProjectFile::load(talk, &d, &error));
    const Timeline* tl = nullptr;
    for (const Sequence& q : d.sequences)
        if (q.name == cut["timeline"].toString()) tl = &q.timeline;
    if (!tl && d.timeline.video.size() > 0) tl = &d.timeline; // the open one
    if (!CHECK(tl)) return;
    QVector<int> angles;
    QVector<int> starts;
    for (const Clip& c : tl->video.value(0).clips)
        if (c.isMulticam() && (angles.isEmpty() || angles.last() != c.angle)) {
            angles << c.angle;
            starts << c.start;
        }
    if (!CHECK(angles == (QVector<int>{0, 1, 0, 1, 0}))) {
        QStringList shots;
        for (int i = 0; i < angles.size(); ++i) shots << QString("%1@%2").arg(angles[i]).arg(starts[i]);
        std::printf("       shots: %s\n", qPrintable(shots.join(", ")));
    }
    QSet<int> soundAngles;
    for (const Clip& c : tl->audio.value(0).clips)
        if (c.isMulticam()) soundAngles.insert(c.angle);
    CHECK_EQ(soundAngles.size(), 1);

    // ---- Review 29.11. (Neon): camera cuts after the pauses are cut, on crafted sessions (the timeline is the same)
    {
        const double fps = 25;
        QVector<QPair<int, int>> removed;
        QJsonArray pausesOnly;
        for (const QJsonValue& v : s["suggestions"].toArray())
            if (v["kind"].toString() != "cutaway") {
                pausesOnly << v;
                removed << qMakePair(int(std::lround(v["from_s"].toDouble() * fps)), int(std::lround(v["to_s"].toDouble() * fps)));
            }
        const QJsonArray shotList = s["options"]["_shots"].toArray();
        if (!CHECK(shotList.size() >= 2)) return;
        const int fb = shotList[1].toArray()[0].toInt(); // B's shot, before the cut
        CHECK_EQ(shotList[1].toArray()[1].toInt(), 1);
        const auto crafted = [&](const QJsonArray& extra, const QJsonObject& cutawayAngles, const QJsonValue& segments) {
            QJsonObject x = s;
            QJsonArray list = pausesOnly;
            for (const QJsonValue& v : extra) list << v;
            x["suggestions"] = list;
            x["order"] = QJsonArray{};
            QJsonObject o = x["options"].toObject();
            o["_cutaways"] = cutawayAngles;
            if (!segments.isNull()) o["_segments"] = segments;
            x["options"] = o;
            return x;
        };
        const auto cutaway = [](int n, double from, double to) {
            return QJsonObject{{"n", n}, {"kind", "cutaway"}, {"file", "@timeline"}, {"from_s", from}, {"to_s", to},
                               {"reason", QJsonObject{{"key", "cutaway"}}}, {"on", true}};
        };
        // The angle the picture shows at a frame of the applied timeline
        const auto angleAt = [&](const QString& timeline, int frame) {
            ProjectData pd;
            QString e;
            ProjectFile::load(talk, &pd, &e);
            const Timeline* t = &pd.timeline;
            for (const Sequence& q : pd.sequences)
                if (q.name == timeline) t = &q.timeline;
            for (const Clip& c : t->video.value(0).clips)
                if (c.isMulticam() && c.start <= frame && frame < c.end()) return c.angle;
            return -1;
        };
        // (1) A cutaway ending at the clip's end (its trailing silence cut): its return cut would be at the end of the
        // segment, outside it - the apply failed with NOT_FOUND. Now the segment ends the cutaway
        {
            const QJsonObject r1 = run("direct", {{"session", crafted({cutaway(900, 22.0, 25.0)}, {{"900", QJsonArray{1, 0}}}, {})},
                                                  {"apply", QJsonObject{{"on", "all"}}}});
            CHECK(!r1.contains("error"));
            CHECK_EQ(r1["camera"]["cutaways"].toInt(), 1);
        }
        // (2) A cutaway whose return cut lands on B's shot: the speaker's shot wins (it showed A for B's turn)
        {
            const QJsonObject r2 = run("direct", {{"session", crafted({cutaway(901, (fb - 50) / fps, fb / fps)}, {{"901", QJsonArray{1, 0}}}, {})},
                                                  {"apply", QJsonObject{{"on", "all"}}}});
            if (CHECK(!r2.contains("error"))) {
                const int b = Conversation::afterCut(fb, removed);
                CHECK_EQ(angleAt(r2["timeline"].toString(), b + 10), 1);
                CHECK_EQ(angleAt(r2["timeline"].toString(), b + 40), 1); // B's turn shows B (it was A from b + 20 on)
                CHECK_EQ(angleAt(r2["timeline"].toString(), b - 10), 1); // the cutaway before it
            }
        }
        // (3) B's shot (0.2 s before the voice) in a gap right before a segment: at the segment's start, not dropped
        {
            const QJsonArray segs{QJsonArray{0, fb - 2, 0}, QJsonArray{fb + 3, 625, 0}};
            const QJsonObject r3 = run("direct", {{"session", crafted({}, {}, segs)}, {"apply", QJsonObject{{"on", "all"}}}});
            if (CHECK(!r3.contains("error"))) {
                const int start = Conversation::afterCut(fb + 3, removed);
                CHECK_EQ(angleAt(r3["timeline"].toString(), start + 5), 1);
                CHECK_EQ(angleAt(r3["timeline"].toString(), start - 3), 0);
            }
        }
    }

    // In the app as the Direct page does it: suggest in the background, apply = ONE undo step, undo takes it all back
    FakeApp w;
    w.path = talk;
    ProjectData fresh;
    CHECK(ProjectFile::load(talk, &fresh, &error));
    w.project.load(fresh);
    QJsonObject reply;
    QEventLoop loop;
    Cli::Live::runInBackground("direct", {{"recipe", "talk"}, {"project", Cli::Live::AppProject}, {"timeline", "@current"}}, {},
                               [&](const QJsonObject& x) { reply = x; loop.quit(); }, &w);
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    loop.exec();
    if (!CHECK(reply["ok"].toBool())) {
        std::printf("       %s\n", QJsonDocument(reply).toJson().constData());
        return;
    }
    const QJsonObject live = reply["result"].toObject()["session"].toObject();
    CHECK(!w.project.isModified());
    const int steps = w.project.undoStack()->count();
    const int timelines = int(w.project.sequences().size());
    const QJsonObject applied = Cli::Live::runForUser(&w, "direct", {{"session", live}, {"apply", QJsonObject{{"on", "all"}}}},
                                                      "Regie: Übernehmen");
    if (!CHECK(applied["ok"].toBool())) std::printf("       %s\n", QJsonDocument(applied).toJson().constData());
    CHECK_EQ(w.project.undoStack()->count(), steps + 1);
    CHECK_EQ(applied["result"]["camera"]["cutaways"].toInt(), 1);
    w.project.undoStack()->undo();
    CHECK_EQ(int(w.project.sequences().size()), timelines);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("talk_speakers");
    Check::initEngine();
    pureParts();
    QTemporaryDir dir;
    withoutMulticam(dir.path());
    if (Check::haveFfmpeg()) withMulticam(dir.path());
    return Check::result();
}
