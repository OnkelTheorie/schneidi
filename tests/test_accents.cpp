// SPDX-License-Identifier: AGPL-3.0-only
// Accents on hits (core/Accents, Editor::addAccents, op 'accent'): a zoom punch, an exposure flash, a position shake
// and their mixes are ordinary keyframes on top of the clip's values, close hits add up, the curve between the
// written keyframes is the accent's own shape; the clips under the times are found without a list, one undo step;
// op 'keyframe' takes param zoom (both axes) and `info` shows matching zoom tracks once; `effects` lists the presets;
// a burst of hits gets a flash at most every 0.5 s.
#include "check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Accents.h"
#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr double kFps = 25;
const QSizeF kFrame(1080, 1920);

bool near(double a, double b, double eps = 1e-6) { return std::abs(a - b) <= eps; }

Clip clip(int length = 100)
{
    Clip c;
    c.id = 1;
    c.mediaPath = "/x/a.mp4";
    c.in = 20; // keyframes count from the source: a clip that does not start at the file start
    c.out = c.in + length - 1;
    return c;
}

void testPunch()
{
    // 25 fps: rises one frame before the hit, peaks on it, lands after 0.25 s = 6 frames (Ease In = slow landing)
    Clip c = clip();
    const Accents::Amounts punch = Accents::find("punch")->amounts;
    CHECK_EQ(Accents::apply(c, {30}, punch, kFps, kFrame), 1);
    for (AnimParam p : {AnimParam::ZoomX, AnimParam::ZoomY}) {
        CHECK_EQ(Keys::keyTimes(c, {p}), (QVector<int>{29, 30, 36}));
        CHECK(near(Keys::valueAt(c, p, 29), 1.0));
        CHECK(near(Keys::valueAt(c, p, 30), 1.15));
        CHECK(near(Keys::valueAt(c, p, 36), 1.0));
        CHECK(Keys::keyAt(c, p, 36)->ease == KeyEase::EaseIn);
        CHECK(Keys::keyAt(c, p, 30)->ease == KeyEase::Linear);
    }
    // Between the keyframes: falls fast, lands slowly (1 - sin), as the accent's envelope says
    CHECK(near(Keys::valueAt(c, AnimParam::ZoomX, 33), 1 + 0.15 * (1 - std::sin(0.5 * M_PI / 2)), 1e-3));
    CHECK(Keys::valueAt(c, AnimParam::ZoomX, 31) - 1 > (Keys::valueAt(c, AnimParam::ZoomX, 35) - 1) * 3);
    // Outside the hit nothing changed
    CHECK(near(Keys::valueAt(c, AnimParam::ZoomX, 0), 1.0) && near(Keys::valueAt(c, AnimParam::ZoomX, 99), 1.0));

    // On top of the clip's zoom: 2 -> 2.3; strength scales; a hit outside the clip is left out
    Clip z = clip();
    z.transform.zoomX = z.transform.zoomY = 2;
    CHECK_EQ(Accents::apply(z, {50, 150, -3}, punch.scaled(2), kFps, kFrame), 1);
    CHECK(near(Keys::valueAt(z, AnimParam::ZoomY, 50), 2 * 1.3));
    CHECK(near(Keys::valueAt(z, AnimParam::ZoomY, 10), 2.0));

    // An animated zoom keeps its course around the hit (1 -> 2 over the clip)
    Clip a = clip();
    Keys::setKey(a, AnimParam::ZoomX, 0, 1);
    Keys::setKey(a, AnimParam::ZoomX, 99, 2);
    Accents::apply(a, {50}, punch, kFps, kFrame);
    CHECK(near(Keys::valueAt(a, AnimParam::ZoomX, 50), (1 + 50.0 / 99) * 1.15, 1e-6));
    CHECK(near(Keys::valueAt(a, AnimParam::ZoomX, 80), 1 + 80.0 / 99, 1e-6));
    CHECK(near(Keys::valueAt(a, AnimParam::ZoomX, 99), 2.0));

    // Close hits add up: the second lands on the first one's fall (u = 2/6 -> 1 - sin(30°) = 0.5)
    Clip two = clip();
    Accents::apply(two, {10, 12}, punch, kFps, kFrame);
    CHECK(near(Keys::valueAt(two, AnimParam::ZoomX, 12), 1 + 0.15 * 1.5, 1e-6));
    CHECK(near(Keys::valueAt(two, AnimParam::ZoomX, 18), 1.0));

    // A hit on the first frame peaks there; one near the end is cut at the clip's last frame (still falling)
    Clip edge = clip(20);
    Accents::apply(edge, {0, 17}, punch, kFps, kFrame);
    CHECK(near(Keys::valueAt(edge, AnimParam::ZoomX, 0), 1.15));
    CHECK(Keys::keyAt(edge, AnimParam::ZoomX, 19));
    CHECK(Keys::valueAt(edge, AnimParam::ZoomX, 19) > 1.0);
    CHECK(Keys::keyTimes(edge, {AnimParam::ZoomX}).last() == 19);
}

void testFlashShake()
{
    // Flash: the Color page exposure, the grade comes with it; on top of an existing exposure
    Clip c = clip();
    CHECK(!EffectRegistry::has(c, "grade"));
    Accents::apply(c, {40}, Accents::find("flash")->amounts, kFps, kFrame);
    CHECK(EffectRegistry::has(c, "grade"));
    CHECK(near(Keys::valueAt(c, AnimParam::GradeExposure, 40), 2.0));
    CHECK(near(Keys::valueAt(c, AnimParam::GradeExposure, 60), 0.0));
    Clip g = clip();
    EffectRegistry::add(g, "grade");
    Keys::setStaticValue(g, AnimParam::GradeExposure, 0.5);
    Accents::apply(g, {40}, Accents::find("flash")->amounts, kFps, kFrame);
    CHECK(near(Keys::valueAt(g, AnimParam::GradeExposure, 40), 2.5));
    CHECK(near(Keys::valueAt(g, AnimParam::GradeExposure, 70), 0.5));
    CHECK(!Keys::animated(g, AnimParam::ZoomX)); // a flash only

    // Shake: x/y jumps around the clip's position, the largest one 3 % of the shorter side, back at the end
    Clip s = clip();
    s.transform.posX = 100;
    Accents::apply(s, {20}, Accents::find("shake")->amounts, kFps, kFrame);
    CHECK(Keys::animated(s, AnimParam::PosX) && Keys::animated(s, AnimParam::PosY));
    double most = 0;
    for (int t = 0; t < 100; ++t) most = std::max(most, std::abs(Keys::valueAt(s, AnimParam::PosX, t) - 100));
    CHECK(near(most, 0.03 * 1080, 1e-6));
    CHECK(near(Keys::valueAt(s, AnimParam::PosX, 19), 100) && near(Keys::valueAt(s, AnimParam::PosX, 30), 100));
    CHECK(near(Keys::valueAt(s, AnimParam::PosY, 40), 0));
    // Same edit, same shake
    Clip s2 = clip();
    s2.transform.posX = 100;
    Accents::apply(s2, {20}, Accents::find("shake")->amounts, kFps, kFrame);
    CHECK(s2.keys == s.keys);

    // hit, big and drop are zoom punches only (users found flash and shake on kills too much, also mild ones);
    // flash and shake come only by name. Every preset does something and has a description for AIs
    for (const char* id : {"hit", "big", "drop"}) {
        Clip h = clip();
        Accents::apply(h, {20}, Accents::find(id)->amounts, kFps, kFrame);
        CHECK(Keys::animated(h, AnimParam::ZoomX));
        CHECK(!Keys::animated(h, AnimParam::GradeExposure) && !Keys::animated(h, AnimParam::PosX));
    }
    CHECK(Accents::find("big")->amounts.punch > Accents::find("hit")->amounts.punch);
    // All three parts at once (asked for by amounts)
    const Accents::Amounts all{0.12, 1.5, 0.02, 0.3};
    Clip h = clip();
    Accents::apply(h, {20}, all, kFps, kFrame);
    for (AnimParam p : {AnimParam::ZoomX, AnimParam::GradeExposure, AnimParam::PosX}) CHECK(Keys::animated(h, p));
    for (const Accents::Preset& p : Accents::presets()) CHECK(p.amounts.any() && *p.description && *p.name);
    CHECK(!Accents::find("nope"));

    // A burst of kills does not strobe: a flash at most every 0.5 s (13 frames), punch and shake on every hit
    CHECK_EQ(Accents::flashHits({40, 20, 25, 20, 35}, kFps), (QVector<int>{20, 35}));
    Clip burst = clip();
    CHECK_EQ(Accents::apply(burst, {20, 25, 35, 40}, all, kFps, kFrame), 4);
    CHECK_EQ(Keys::keyTimes(burst, {AnimParam::GradeExposure}), (QVector<int>{19, 20, 28, 34, 35, 43}));
    CHECK(near(Keys::valueAt(burst, AnimParam::GradeExposure, 35), 1.5));
    CHECK(Keys::valueAt(burst, AnimParam::GradeExposure, 25) < 1.5 * 0.5);
    for (int t : {20, 25, 35, 40}) CHECK(Keys::keyAt(burst, AnimParam::ZoomX, t) && Keys::keyAt(burst, AnimParam::PosX, t));
    // Hits outside the clip space its flashes too (a burst across a cut), but write nothing
    Clip after = clip();
    Accents::apply(after, {-5, 3, 30}, Accents::find("flash")->amounts, kFps, kFrame);
    CHECK_EQ(Keys::keyTimes(after, {AnimParam::GradeExposure}), (QVector<int>{29, 30, 35}));
}

void testEditor()
{
    // Without clips: every enabled clip with a picture on a visible video track under each time, one undo step
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    d.timeline.video.resize(3);
    p.load(d);
    p.edit("setup", [&](Timeline& tl) {
        Clip a = clip(50);
        a.id = 1;
        Clip b = clip(50);
        b.id = 2;
        b.start = 50;
        tl.video[0].clips << a << b;
        Clip t;
        t.id = 3;
        t.kind = ClipKind::Title;
        t.out = 99;
        tl.video[1].clips << t;
        Clip off = clip(50);
        off.id = 4;
        off.enabled = false;
        tl.video[2].clips << off;
    });
    Selection sel;
    Editor ed(&p, &sel);
    const int before = p.undoStack()->index();
    const QVector<int> landed = ed.addAccents({}, {10, 60, 300}, Accents::find("punch")->amounts, "Accent");
    CHECK_EQ(landed, (QVector<int>{10, 60}));
    CHECK_EQ(p.undoStack()->index(), before + 1);
    const auto find = [&](int id) { return *TimelineOps::findClip(p.timeline(), id); };
    CHECK(near(Keys::valueAt(find(1), AnimParam::ZoomX, 10), 1.15));
    CHECK(near(Keys::valueAt(find(2), AnimParam::ZoomX, 10), 1.15)); // timeline 60 = clip frame 10
    CHECK(!Keys::hasKeys(find(3)) && !Keys::hasKeys(find(4)));
    p.undoStack()->undo();
    CHECK(!Keys::hasKeys(find(1)) && !Keys::hasKeys(find(2)));
    // Given clips: only those (a title too, if asked for)
    CHECK_EQ(ed.addAccents({3}, {10, 60}, Accents::find("pulse")->amounts, "Accent"), (QVector<int>{10, 60}));
    CHECK(Keys::animated(find(3), AnimParam::ZoomX) && !Keys::hasKeys(find(1)));
    CHECK(ed.addAccents({2}, {10}, Accents::find("pulse")->amounts, "Accent").isEmpty());
    // A burst across the cut flashes once: the kill 7 frames later in the next clip gets punch and shake only
    CHECK_EQ(ed.addAccents({}, {45, 52}, Accents::Amounts{0.12, 1.5, 0.02, 0.3}, "Accent"), (QVector<int>{45, 52}));
    CHECK(Keys::animated(find(1), AnimParam::GradeExposure));
    CHECK(Keys::animated(find(2), AnimParam::ZoomX) && !Keys::animated(find(2), AnimParam::GradeExposure));
}

QString g_path;

const QJsonObject run(const QString& name, const QJsonObject& args)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, args), ctx);
}

QString errorOf(const QString& ops)
{
    try {
        run("edit", {{"project", g_path}, {"ops", ops}});
    } catch (const Cli::Error& e) {
        return e.code;
    }
    return "none";
}

QJsonObject firstClip() { return run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0].toObject(); }

int marks(const Clip& c, AnimParam p)
{
    const KeyTrack k = c.keys.value(p);
    return int(std::count_if(k.begin(), k.end(), [](const Keyframe& x) { return x.accent; }));
}

// The mark of origin (Keyframe::accent): what an accent writes has it, the clip's own keyframes never get it, a change by
// hand takes it from that keyframe, moving the clip about does not
void testMark()
{
    const Accents::Amounts punch = Accents::find("punch")->amounts;
    constexpr AnimParam Z = AnimParam::ZoomX;
    Clip c = clip();
    Accents::apply(c, {0}, punch, kFps, kFrame); // peak on 0, landing on 6
    CHECK_EQ(c.keys[Z].size(), 2);
    CHECK_EQ(marks(c, Z), 2);
    CHECK(near(Keys::valueAt(c, Z, 0), 1.15) && near(Keys::baseValue(c, Z).value_or(-99), 1));
    // Trimmed or split inside the fade: still the value it lands on
    Clip cut = c;
    cut.in += 3;
    CHECK(Keys::valueAt(cut, Z, 0) > 1.001 && near(Keys::baseValue(cut, Z).value_or(-99), 1));
    // A second accent on top keeps the marks
    Accents::apply(c, {3}, punch, kFps, kFrame);
    CHECK_EQ(marks(c, Z), int(c.keys[Z].size()));
    CHECK(near(Keys::baseValue(c, Z).value_or(-99), 1));

    // By hand: the value, the ease or the time changed (the same value again is no change)
    const auto one = [&] {
        Clip x = clip();
        Accents::apply(x, {0}, punch, kFps, kFrame);
        return x;
    };
    Clip h = one();
    Keys::setKey(h, Z, 0, Keys::valueAt(h, Z, 0));
    CHECK_EQ(marks(h, Z), 2);
    Keys::setKey(h, Z, 0, 1.5);
    CHECK_EQ(marks(h, Z), 1);
    CHECK(near(Keys::baseValue(h, Z).value_or(-99), 1.5)); // the first frame is the user's now
    h = one();
    Keys::setEase(h, {6}, KeyEase::Linear, {Z});
    CHECK_EQ(marks(h, Z), 1);
    h = one();
    Keys::move(h, {6}, 4, {Z});
    CHECK_EQ(marks(h, Z), 1);
    h = one();
    Keys::setHandle(h.keys[Z], 1, false, -2, 0);
    CHECK_EQ(marks(h, Z), 1);
    h = one();
    Keys::setKey(h, Z, 50, 2); // the user's keyframe far behind the hit does not change what the hit rests on
    CHECK_EQ(marks(h, Z), 2);
    CHECK(near(Keys::baseValue(h, Z).value_or(-99), 1));

    // On the user's own curve: those keyframes stay the user's, also when a hit raises one
    Clip own = clip();
    Keys::setKey(own, Z, 0, 2);
    Keys::setKey(own, Z, 30, 1);
    Keys::setEase(own, {30}, KeyEase::EaseIn, {Z});
    CHECK(near(Keys::baseValue(own, Z).value_or(-99), 2)); // rests on the static value 1 later, but starts at 2
    Accents::apply(own, {30, 60}, punch, kFps, kFrame);
    CHECK(!Keys::keyAt(own, Z, 0)->accent); // no hit on it
    const Keyframe *raised = Keys::keyAt(own, Z, 30), *peak = Keys::keyAt(own, Z, 60);
    if (CHECK(raised && peak)) {
        CHECK(raised->accent && near(raised->value, 1.15) && raised->base == 1.0); // the user's, with the hit on top
        CHECK(peak->accent && near(peak->value, 1.15) && peak->base == 1.0);
    }
    CHECK(near(Keys::baseValue(own, Z).value_or(-99), 2));
    // Cut in the middle of a hit on a moving zoom: not certain, no guess - also for an accent on top of that
    Clip moving = clip();
    Keys::setKey(moving, Z, 0, 1);
    Keys::setKey(moving, Z, 90, 2);
    Accents::apply(moving, {30}, punch, kFps, kFrame);
    CHECK(near(Keys::baseValue(moving, Z, 30).value_or(-99), 1 + 30 / 90.0));
    CHECK(near(Keys::baseValue(moving, Z, 50).value_or(-99), Keys::valueAt(moving, Z, 50)));
    CHECK(!Keys::baseValue(moving, Z, 33));
    Accents::apply(moving, {33}, punch, kFps, kFrame);
    CHECK(Keys::keyAt(moving, Z, 33)->accent && !Keys::keyAt(moving, Z, 33)->base);
    // A new pixel size of the timeline takes the base along (Keys::convert, ProjectFormat)
    Clip px = clip();
    px.transform.posX = 100;
    Accents::apply(px, {5}, Accents::find("shake")->amounts, kFps, kFrame);
    Keys::convert(px, AnimParam::PosX, [](double v) { return v * 2; }, 2);
    CHECK(near(Keys::baseValue(px, AnimParam::PosX, 6).value_or(-99), 200));

    // A clip cut in the middle of a shake (no Ease In at all) and a hit whose landing the clip's end cuts off
    Clip s = clip();
    s.transform.posX = 100;
    Accents::apply(s, {0}, Accents::find("shake")->amounts, kFps, kFrame);
    s.in += 2;
    CHECK(!near(Keys::valueAt(s, AnimParam::PosX, 0), 100, 1));
    CHECK(near(Keys::baseValue(s, AnimParam::PosX).value_or(-99), 100));
    Clip shortOne = clip(4);
    Accents::apply(shortOne, {0}, punch, kFps, kFrame);
    CHECK(near(Keys::baseValue(shortOne, Z).value_or(-99), 1));
}

// The mark goes through the project file, split, speed change and undo; in the file older versions read the same curve
void testMarkKept(const QString& dir)
{
    constexpr AnimParam Z = AnimParam::ZoomX;
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({"/x/a.mp4", "a.mp4", 200, true, false, false});
    Selection sel;
    Editor ed(&p, &sel);
    int id = 0;
    p.edit("setup", [&](Timeline& tl) {
        Clip v;
        v.id = id = p.newClipId();
        v.mediaPath = "/x/a.mp4";
        v.out = 99;
        tl.video[0].clips << v;
    });
    Accents::Amounts both = Accents::find("punch")->amounts;
    both.shake = 0.03;
    ed.addAccents({id}, {0, 40}, both, "Accent");
    const auto first = [&]() -> const Clip& { return p.timeline().video[0].clips[0]; };
    const int zoomMarks = marks(first(), Z), shakeMarks = marks(first(), AnimParam::PosX);
    CHECK_EQ(zoomMarks, 5);
    CHECK(shakeMarks > 5);

    const QString path = dir + "/mark.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData back;
    CHECK(ProjectFile::load(path, &back, &error));
    CHECK(back.timeline.video[0].clips[0].keys == first().keys);
    // As text: [frame, value, ease, "accent", base] - the ease stays third, where every version looks for it, also when linear
    QFile f(path);
    CHECK(f.open(QIODevice::ReadOnly));
    const QByteArray text = f.readAll().simplified().replace(" ", "");
    CHECK(text.contains("\"easeIn\",\"accent\",1]") && text.contains("\"linear\",\"accent\",1]"));
    f.close();

    // Speed: every keyframe at its new place with its mark; undo gives back exactly the track from before
    const KeyTrack before = first().keys[Z];
    Editor::Retime twice;
    twice.speed = 2;
    ed.setClipSpeed({id}, twice, true);
    const KeyTrack fast = first().keys[Z];
    if (CHECK_EQ(fast.size(), before.size()))
        for (int i = 0; i < fast.size(); ++i) {
            Keyframe want = before[i];
            want.frame = fast[i].frame;
            CHECK(std::abs(fast[i].frame - before[i].frame / 2.0) <= 1); // (neighbours on one frame move apart by one)
            CHECK(fast[i] == want && fast[i].accent);
        }
    CHECK(fast.last().frame < before.last().frame);
    p.undoStack()->undo();
    CHECK(first().keys[Z] == before);
    // Copy and paste
    sel.set({id});
    ed.copySelection();
    ed.paste(200);
    const Clip* pasted = nullptr;
    for (const Clip& c : p.timeline().video[0].clips)
        if (c.id != id) pasted = &c;
    if (CHECK(pasted)) CHECK(pasted->keys == first().keys);
    p.undoStack()->undo();
    ed.bladeAt(id, 2);
    if (CHECK_EQ(p.timeline().video[0].clips.size(), 2)) {
        const Clip& right = p.timeline().video[0].clips[1];
        CHECK_EQ(marks(right, Z), zoomMarks);
        CHECK(near(Keys::baseValue(right, Z).value_or(-99), 1));
    }
}

// Review 22.12.2026, finding 9: `transform` without `at` took any Ease In keyframe on the static value for the landing
// of an accent and scaled a hand-made curve by the wrong factor
void testOwnEaseIn(int id)
{
    const auto ops = [&](const QString& list) {
        run("edit", {{"project", g_path}, {"ops", QString(list).replace("%1", QString::number(id))}});
    };
    const auto zoomAt = [](int i) {
        const QJsonObject c = firstClip();
        return c["keyframes"]["zoom"][i]["value"].toDouble();
    };
    const QString clear = R"({"op":"keyframe","clips":[%1],"param":"zoom","clear":true},{"op":"transform","clips":[%1],"zoom":1})";
    ops("[" + clear + R"(,{"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"at":0,"value":2},
        {"at":30,"value":1,"ease":"ease_in"}]},{"op":"transform","clips":[%1],"zoom":1.5}])");
    CHECK(near(zoomAt(0), 1.5, 1e-4)); // the first frame gets the value (was 3)
    CHECK(near(zoomAt(1), 0.75, 1e-4));
    // The peak of an accent on the first frame set by hand: from then on it is the user's first frame
    ops("[" + clear + R"(,{"op":"accent","at":0,"clips":[%1]},{"op":"keyframe","clips":[%1],"param":"zoom","at":0,"value":1.2},
        {"op":"transform","clips":[%1],"zoom":2.4}])");
    CHECK(near(zoomAt(0), 2.4, 1e-4));
    CHECK(near(zoomAt(1), 2.0, 1e-4));

    // An accent on top of the user's own animation (outside review of the mark, 1): it rests on 2, not on the static 1.
    // The first keyframe of the user's is at 30, so the clip shows 2 up to there
    ops("[" + clear + R"(,{"op":"keyframe","clips":[%1],"param":"zoom","at":30,"value":2},
        {"op":"accent","at":0,"clips":[%1],"preset":"punch"},{"op":"transform","clips":[%1],"zoom":3}])");
    CHECK(near(zoomAt(0), 3.45, 1e-4));
    CHECK(near(zoomAt(1), 3.0, 1e-4));
    CHECK(near(zoomAt(2), 3.0, 1e-4));
    // The same with the user's keyframe deleted again: the accent still rests on 2
    ops("[" + clear + R"(,{"op":"keyframe","clips":[%1],"param":"zoom","at":30,"value":2},
        {"op":"accent","at":0,"clips":[%1],"preset":"punch"},
        {"op":"keyframe","clips":[%1],"param":"zoom","at":30,"remove":true},{"op":"transform","clips":[%1],"zoom":3}])");
    CHECK(near(zoomAt(0), 3.45, 1e-4));
    CHECK(near(zoomAt(1), 3.0, 1e-4));
    // The user's keyframe raised by the accent itself
    ops("[" + clear + R"(,{"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"at":0,"value":2},{"at":30,"value":1}]},
        {"op":"accent","at":0,"clips":[%1],"preset":"punch"},{"op":"transform","clips":[%1],"zoom":4}])");
    CHECK(near(zoomAt(0), 4.6, 1e-4));
    // The clip starts in the middle of an accent on a moving zoom: refused with what to do, nothing changed
    const int end = firstClip()["end"].toInt();
    ops("[" + clear + R"(,{"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"at":0,"value":1},{"at":90,"value":2}]},
        {"op":"accent","at":30,"clips":[%1],"preset":"punch"},{"op":"split","clip":%1,"at":33}])");
    {
        const QJsonObject i = run("info", {{"project", g_path}});
        const QJsonArray clips = i["timeline"]["tracks"][0]["clips"].toArray();
        const int right = clips.at(1).toObject()["id"].toInt();
        CHECK_EQ(errorOf(QString(R"([{"op":"transform","clips":[%1],"zoom":3}])").arg(right)), QString("BAD_ARGUMENT"));
        ops(QString(R"([{"op":"delete","clips":[%1]},{"op":"trim","clip":%2,"edge":"end","to":100}])").arg(right).arg(id));
        CHECK_EQ(firstClip()["end"].toInt(), end);
    }
    // Setting the ease a landing has already changes nothing, so the mark stays (2: 1.2 came back as 1.2000000000000002)
    ops("[" + clear + R"(,{"op":"transform","clips":[%1],"zoom":1.2},{"op":"accent","at":[0,40],"clips":[%1],"preset":"punch","punch":2},
        {"op":"keyframe","clips":[%1],"param":"zoom","at":6,"ease":"ease_in"},{"op":"transform","clips":[%1],"zoom":2.4}])");
    CHECK(near(zoomAt(0), 7.2, 1e-4));
    CHECK(near(zoomAt(1), 2.4, 1e-4));
    ops("[" + clear + "]");
}

void testCli(const QString& dir)
{
    g_path = dir + "/a.schneidi";
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({"/x/a.mp4", "a.mp4", 200, true, false, false});
    int id = 0;
    p.edit("setup", [&](Timeline& tl) {
        Clip v;
        v.id = id = p.newClipId();
        v.mediaPath = "/x/a.mp4";
        v.out = 99;
        tl.video[0].clips << v;
        tl.markers = {70, 150};
    });
    QString error;
    CHECK(ProjectFile::save(p.data(), g_path, &error));

    // A list of times (seconds or frames), the default preset is the kill hit
    const QJsonObject r = run("edit", {{"project", g_path}, {"ops", R"([{"op":"accent","at":["1s",50,"20s"]}])"}});
    bool noted = false;
    for (const QJsonValue& n : r["notes"].toArray()) noted |= n.toString().contains("accent 'hit' at 2 of 3 times");
    CHECK(noted);
    // The answer counts the keyframes of a changed clip (all of them for 20 clips were 30-40 KB)
    const QJsonArray changed = r["changes"]["changed"].toArray();
    if (CHECK(!changed.isEmpty())) {
        const QJsonObject counts = changed[0].toObject().value("keyframes").toObject();
        CHECK(counts.value("zoom").isDouble() && counts.value("zoom").toInt() >= 3);
        CHECK(!changed[0].toObject().contains("media"));
    }
    QJsonObject c = firstClip();
    const QJsonObject keys = std::as_const(c)["keyframes"].toObject();
    CHECK(keys.contains("zoom") && !keys.contains("zoom_x") && !keys.contains("zoom_y")); // both axes alike: one
    CHECK(!keys.contains("grade.exposure") && !keys.contains("x") && !keys.contains("y")); // hit: no flash, no shake
    CHECK_EQ(keys["zoom"][1]["at"].toInt(), 25);
    CHECK(near(keys["zoom"][1]["value"].toDouble(), 1.07, 1e-4));
    {
        // A zoom (or place) set afterwards without `at` moves the whole curve: the punch stays a punch around it
        const int first = std::as_const(c)["id"].toInt();
        run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"transform","clips":[%1],"zoom":2,"x":100}])")
                                                      .arg(first)}});
        const QJsonObject after = firstClip();
        const QJsonObject moved = after["keyframes"].toObject();
        CHECK(near(moved["zoom"][0]["value"].toDouble(), 2.0, 1e-4));
        CHECK(near(moved["zoom"][1]["value"].toDouble(), 2.14, 1e-4));
        CHECK_EQ(moved["zoom"].toArray().size(), keys["zoom"].toArray().size()); // no extra keyframe
        CHECK(!moved.contains("x") && near(after["transform"]["x"].toDouble(), 100, 1e-4)); // no shake keys to move
        CHECK(near(after["transform"]["zoom_x"].toDouble(), 2.0, 1e-4)); // the value without keyframes follows
        run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"transform","clips":[%1],"zoom":1,"x":0}])")
                                                      .arg(first)}});
    }

    // An accent on the clip's first frame: the new zoom is still the rest value, the punch sits on top of it
    // (the first frame's value was taken as the base: the clip rested below the zoom set, black borders)
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","clear":true},
        {"op":"accent","at":0,"clips":[%1]},{"op":"transform","clips":[%1],"zoom":1}])").arg(id)}});
    {
        const QJsonObject hit = firstClip();
        const QJsonArray k = hit["keyframes"]["zoom"].toArray();
        CHECK_EQ(k.size(), 2);
        CHECK(near(k[0]["value"].toDouble(), 1.07, 1e-4));
        CHECK(near(k[1]["value"].toDouble(), 1.0, 1e-4));
    }

    testOwnEaseIn(id);

    // Markers, strength, length, one part set directly
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","clear":true},
        {"op":"accent","markers":true,"clips":[%1],"preset":"punch","strength":2,"length":"0.4s","flash":0}])").arg(id)}});
    c = firstClip();
    const QJsonArray zoom = std::as_const(c)["keyframes"]["zoom"].toArray();
    CHECK_EQ(zoom.size(), 3); // marker 150 is behind the clip
    CHECK_EQ(zoom[1]["at"].toInt(), 70);
    CHECK(near(zoom[1]["value"].toDouble(), 1.3, 1e-4));
    CHECK_EQ(zoom[2]["at"].toInt(), 80);
    CHECK_EQ(zoom[2]["ease"].toString(), QString("ease_in"));

    // Errors: unknown preset, no time, nothing under the times, nothing to do
    CHECK_EQ(errorOf(R"([{"op":"accent","at":10,"preset":"wobble"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(R"([{"op":"accent","preset":"punch"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(R"([{"op":"accent","at":"30s"}])"), QString("NOT_FOUND"));
    CHECK_EQ(errorOf(R"([{"op":"accent","at":10,"preset":"punch","punch":0}])"), QString("BAD_ARGUMENT"));

    // op 'keyframe' with zoom sets both axes; different axes show apart in `info`
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","clear":true},
        {"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"at":0,"value":1},{"at":40,"value":2,"ease":"ease_out"}]}])").arg(id)}});
    c = firstClip();
    CHECK_EQ(std::as_const(c)["keyframes"]["zoom"].toArray().size(), 2);
    CHECK_EQ(std::as_const(c)["keyframes"]["zoom"][1]["ease"].toString(), QString("ease_out"));
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom_y","at":40,"value":3},
        {"op":"keyframe","clips":[%1],"param":"zoom","at":0,"move_to":5}])").arg(id)}});
    c = firstClip();
    CHECK(!std::as_const(c)["keyframes"].toObject().contains("zoom"));
    CHECK_EQ(std::as_const(c)["keyframes"]["zoom_y"][1]["value"].toDouble(), 3.0);
    CHECK_EQ(std::as_const(c)["keyframes"]["zoom_x"][0]["at"].toInt(), 5);
    CHECK_EQ(std::as_const(c)["keyframes"]["zoom_y"][0]["at"].toInt(), 5);

    // The answer says when a burst got fewer flashes
    const QJsonObject b = run("edit", {{"project", g_path}, {"ops", R"([{"op":"accent","at":[10,13],"flash":1}])"}});
    bool thinned = false;
    for (const QJsonValue& n : b["notes"].toArray()) thinned |= n.toString().contains("the flash on 1 of them");
    CHECK(thinned);

    // `effects` lists the presets with what they do; the op help points to them
    const QJsonArray accents = run("effects", {})["accents"].toArray();
    CHECK_EQ(accents.size(), Accents::presets().size());
    CHECK_EQ(accents[0]["preset"].toString(), QString("punch"));
    CHECK(!accents[0]["description"].toString().isEmpty());
    bool helped = false;
    for (const QJsonValue& v : Cli::detail::editOpsHelp()) helped |= v["op"].toString() == "accent";
    CHECK(helped);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("accents");
    testPunch();
    testFlashShake();
    testEditor();
    QTemporaryDir dir;
    if (!CHECK(dir.isValid())) return Check::result();
    testMark();
    testMarkKept(dir.path());
    testCli(dir.path());
    return Check::result();
}
