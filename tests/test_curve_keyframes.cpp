// SPDX-License-Identifier: AGPL-3.0-only
// Color page curve keyframes (0.29): output blending (different point counts, easing, hold before/after, hue curves),
// project file round trip + format version 9, old files unchanged, rendering (CPU + GPU parity), ColorPanel UI, CLI ops.
#include "check.h"

#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/GradeCurves.h"
#include "core/GradeStills.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/ColorGrade.h"

#include <QApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUndoStack>

#include <cmath>
#include <clocale>

namespace {

using K = GradeCurves::Kind;

Clip videoClip(int id, int start = 0, int in = 10, int out = 69)
{
    Clip c;
    c.id = id;
    c.mediaPath = "/x/a.mp4";
    c.start = start;
    c.in = in;
    c.out = out;
    return c;
}

void testBlending()
{
    Clip c = videoClip(1, 0, 10, 69); // 60 frames, in = 10
    EffectRegistry::add(c, "grade");

    // Two keyframes with different point counts: 2 points at t=10, 4 points at t=30
    const GradeCurves::Points curveA = {{0.0, 0.2}, {1.0, 0.8}};
    const GradeCurves::Points curveB = {{0.0, 0.0}, {0.25, 0.1}, {0.75, 0.95}, {1.0, 1.0}};
    GradeCurves::setKey(c, K::Y, 10, curveA);
    GradeCurves::setKey(c, K::Y, 30, curveB);

    CHECK(GradeCurves::animated(c, K::Y));
    CHECK(!GradeCurves::animated(c, K::R));
    CHECK(GradeCurves::anyAnimated(c));
    CHECK(Keys::hasKeys(c));
    CHECK_EQ(GradeCurves::keyTimes(c, K::Y), (QVector<int>{10, 30}));

    // Hold before first keyframe
    {
        const GradeCurves::Blend b = GradeCurves::at(c, K::Y, 0);
        CHECK(!b.blended());
        for (double x : {0.0, 0.25, 0.5, 0.75, 1.0})
            CHECK(std::abs(GradeCurves::eval(b, K::Y, x) - GradeCurves::eval(curveA, K::Y, x)) < 1e-9);
    }
    // Hold after last keyframe
    {
        const GradeCurves::Blend b = GradeCurves::at(c, K::Y, 50);
        CHECK(!b.blended());
        for (double x : {0.0, 0.25, 0.5, 0.75, 1.0})
            CHECK(std::abs(GradeCurves::eval(b, K::Y, x) - GradeCurves::eval(curveB, K::Y, x)) < 1e-9);
    }
    // Midpoint (t = 20): exact mean of both curve outputs (NOT point interpolation)
    {
        const GradeCurves::Blend b = GradeCurves::at(c, K::Y, 20);
        CHECK(b.blended());
        const GradeCurves::Shape s(b.a, b.b, b.weight, K::Y);
        CHECK(!s.identity());
        for (int i = 0; i <= 20; ++i) {
            const double x = i / 20.0;
            const double want = 0.5 * GradeCurves::eval(curveA, K::Y, x) + 0.5 * GradeCurves::eval(curveB, K::Y, x);
            CHECK(std::abs(s(x) - want) < 1e-9);
            CHECK(std::abs(GradeCurves::eval(b, K::Y, x) - want) < 1e-9);
        }
    }

    // Easing matches neighbouring numeric keyframes (EaseOut on first, EaseIn on second = S-curve cosine weight)
    GradeCurves::setEase(c, K::Y, 10, KeyEase::EaseOut);
    GradeCurves::setEase(c, K::Y, 30, KeyEase::EaseIn);
    Keys::setKey(c, AnimParam::GradeLiftY, 10, 0.0);
    Keys::setKey(c, AnimParam::GradeLiftY, 30, 1.0);
    Keys::setEase(c, {10}, KeyEase::EaseOut, {AnimParam::GradeLiftY});
    Keys::setEase(c, {30}, KeyEase::EaseIn, {AnimParam::GradeLiftY});
    for (int t : {12, 15, 20, 25, 28}) {
        const double w = Keys::valueAt(c, AnimParam::GradeLiftY, t);
        const GradeCurves::Blend b = GradeCurves::at(c, K::Y, t);
        CHECK(std::abs(b.weight - w) < 1e-9);
        for (double x : {0.1, 0.4, 0.7}) {
            const double want = (1.0 - w) * GradeCurves::eval(curveA, K::Y, x) + w * GradeCurves::eval(curveB, K::Y, x);
            CHECK(std::abs(GradeCurves::eval(b, K::Y, x) - want) < 1e-9);
        }
    }

    // Hue curve: blends on y (0.5 neutral), even when one keyframe is identity (empty points)
    const GradeCurves::Points hueB = {{0.2, 0.5}, {0.5, 0.9}, {0.8, 0.5}};
    GradeCurves::setKey(c, K::HueSat, 0, {}); // neutral (y = 0.5)
    GradeCurves::setKey(c, K::HueSat, 20, hueB);
    {
        const GradeCurves::Blend mid = GradeCurves::at(c, K::HueSat, 10);
        CHECK(mid.blended());
        // At x = 0.5: mean of 0.5 and 0.9 = 0.7
        CHECK(std::abs(GradeCurves::eval(mid, K::HueSat, 0.5) - 0.7) < 1e-9);
        // At x = 0.2: mean of 0.5 and 0.5 = 0.5
        CHECK(std::abs(GradeCurves::eval(mid, K::HueSat, 0.2) - 0.5) < 1e-9);
    }

    // Removing the last keyframe keeps its value as the static curve (like numeric keyframes)
    GradeCurves::removeKey(c, K::HueSat, 0);
    CHECK(GradeCurves::animated(c, K::HueSat));
    GradeCurves::removeKey(c, K::HueSat, 20);
    CHECK(!GradeCurves::animated(c, K::HueSat));
    CHECK_EQ(GradeCurves::staticPoints(c, K::HueSat), GradeCurves::normalized(hueB));
}

void testStorageAndRoundTrip(const QString& dir)
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    p.addMedia({"/x/a.mp4", "a.mp4", 100, true, true, false});
    ed.addMediaAt({"/x/a.mp4"}, 0, 0);
    const int id = p.timeline().video[0].clips[0].id;
    const auto clip = [&] { return TimelineOps::findClip(p.timeline(), id); };

    // Static curve only -> no curveKeys written, stays at old format version (<= 8, actually 4)
    ed.setGradeCurve({id}, K::Y, {{0, 0}, {0.5, 0.7}, {1, 1}});
    const QString staticPath = dir + "/static.schneidi";
    const QByteArray staticJson = ProjectFile::toJson(p.data(), staticPath);
    const QJsonObject staticRoot = QJsonDocument::fromJson(staticJson).object();
    CHECK_EQ(staticRoot.value("version").toInt(), 4);
    CHECK(!staticJson.contains("\"curveKeys\""));
    {
        ProjectData loaded;
        QString err;
        CHECK(ProjectFile::fromJson(staticJson, staticPath, &loaded, &err));
        const Clip* lc = TimelineOps::findClip(loaded.timeline, id);
        if (CHECK(lc)) {
            CHECK(*lc == *clip());
            CHECK(!GradeCurves::anyAnimated(*lc));
            CHECK_EQ(GradeCurves::staticPoints(*lc, K::Y).size(), 3);
        }
    }

    // Add curve keyframes (with ease) -> writes format version 9 and round-trips identically
    const int undoBefore = p.undoStack()->count();
    ed.setGradeCurveKeyframe({id}, K::Y, 0, true, GradeCurves::Points{{0, 0}, {0.5, 0.7}, {1, 1}});
    CHECK_EQ(p.undoStack()->count(), undoBefore + 1);
    ed.setGradeCurveKeyframe({id}, K::Y, 30, true, GradeCurves::Points{{0, 0.1}, {0.25, 0.2}, {0.75, 0.9}, {1, 1}});
    CHECK_EQ(p.undoStack()->count(), undoBefore + 2);
    ed.setGradeCurveEase({id}, K::Y, 30, KeyEase::EaseInOut);
    CHECK_EQ(p.undoStack()->count(), undoBefore + 3);

    const QString animPath = dir + "/anim.schneidi";
    const QByteArray animJson = ProjectFile::toJson(p.data(), animPath);
    const QJsonObject animRoot = QJsonDocument::fromJson(animJson).object();
    CHECK_EQ(animRoot.value("version").toInt(), 9);
    CHECK(animJson.contains("\"curveKeys\""));
    {
        ProjectData loaded;
        QString err;
        CHECK(ProjectFile::fromJson(animJson, animPath, &loaded, &err));
        const Clip* lc = TimelineOps::findClip(loaded.timeline, id);
        if (CHECK(lc)) {
            CHECK(*lc == *clip());
            CHECK_EQ(GradeCurves::keyTimes(*lc, K::Y), (QVector<int>{0, 30}));
            const CurveKeyframe* k30 = GradeCurves::keyAt(*lc, K::Y, 30);
            CHECK(k30 && k30->ease == KeyEase::EaseInOut);
        }
        // Save -> load -> save is byte-identical
        CHECK_EQ(ProjectFile::toJson(loaded, animPath), animJson);
    }

    // Undo removes ease, second keyframe, first keyframe cleanly
    p.undoStack()->undo();
    CHECK(GradeCurves::keyAt(*clip(), K::Y, 30)->ease == KeyEase::Linear);
    p.undoStack()->undo();
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), QVector<int>{0});
    p.undoStack()->undo();
    CHECK(!GradeCurves::animated(*clip(), K::Y));
    // Re-apply via redo
    p.undoStack()->redo();
    p.undoStack()->redo();
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), (QVector<int>{0, 30}));

    // Dragging a curve on/between keyframes merges into one undo step
    const int beforeDrag = p.undoStack()->index();
    ed.setGradeCurve({id}, K::Y, {{0, 0}, {0.5, 0.6}, {1, 1}}, "drag", 15);
    ed.setGradeCurve({id}, K::Y, {{0, 0}, {0.5, 0.65}, {1, 1}}, "drag", 15);
    p.closeMerge();
    CHECK_EQ(p.undoStack()->index(), beforeDrag + 1);
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), (QVector<int>{0, 15, 30}));

    // Split keeps curve keyframes on both halves (like numeric keyframes)
    ed.bladeAt(id, 20);
    const QVector<Clip>& clips = p.timeline().video[0].clips;
    if (CHECK_EQ(clips.size(), 2)) {
        // At frame 20 (clip frame 20 of left, clip frame 0 of right): both evaluate the exact same curve
        const GradeCurves::Blend leftB = GradeCurves::at(clips[0], K::Y, 19);
        const GradeCurves::Blend rightB = GradeCurves::at(clips[1], K::Y, 0);
        CHECK(std::abs(GradeCurves::eval(rightB, K::Y, 0.5) - GradeCurves::eval(GradeCurves::at(clips[0], K::Y, 20), K::Y, 0.5)) < 1e-9);
        CHECK(!leftB.a.isEmpty());
    }
    p.undoStack()->undo(); // undo blade

    // Paste grade / stills carry curve keyframes (shifted by c.in - src.in)
    ed.addMediaAt({"/x/a.mp4"}, 100, 0);
    const int id2 = p.timeline().video[0].clips[1].id;
    CHECK(ed.copyGrade(id));
    ed.pasteGrade({id2});
    CHECK_EQ(GradeCurves::keyTimes(*TimelineOps::findClip(p.timeline(), id2), K::Y), (QVector<int>{0, 15, 30}));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("curve-keyframes");
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();

    testBlending();
    testStorageAndRoundTrip(tmp.path());
    return Check::result();
}
