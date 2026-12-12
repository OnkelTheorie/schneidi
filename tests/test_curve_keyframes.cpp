// SPDX-License-Identifier: AGPL-3.0-only
// Color page curve keyframes (0.29): output blending (different point counts, easing, hold before/after, hue curves),
// project file round trip + format version 9, old files unchanged, rendering (CPU + GPU parity), ColorPanel UI, CLI ops.
#include "check.h"

#include "cli/Commands.h"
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
#include "engine/GradedThumbs.h"
#include "engine/picture/Renderer.h"
#include "ui/ColorPanel.h"
#include "ui/CurveEditor.h"

#include <QApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QToolButton>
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
            CHECK(std::abs(b.eval(K::Y, x) - GradeCurves::eval(curveA, K::Y, x)) < 1e-9);
    }
    // Hold after last keyframe
    {
        const GradeCurves::Blend b = GradeCurves::at(c, K::Y, 50);
        CHECK(!b.blended());
        for (double x : {0.0, 0.25, 0.5, 0.75, 1.0})
            CHECK(std::abs(b.eval(K::Y, x) - GradeCurves::eval(curveB, K::Y, x)) < 1e-9);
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
            CHECK(std::abs(b.eval(K::Y, x) - want) < 1e-9);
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
            CHECK(std::abs(b.eval(K::Y, x) - want) < 1e-9);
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
        CHECK(std::abs(mid.eval(K::HueSat, 0.5) - 0.7) < 1e-9);
        // At x = 0.2: mean of 0.5 and 0.5 = 0.5
        CHECK(std::abs(mid.eval(K::HueSat, 0.2) - 0.5) < 1e-9);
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
        CHECK(std::abs(rightB.eval(K::Y, 0.5) - GradeCurves::at(clips[0], K::Y, 20).eval(K::Y, 0.5)) < 1e-9);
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

void testRender(const QString& dir)
{
    const QString grayPath = dir + "/gray.png";
    {
        QImage img(64, 64, QImage::Format_RGB32);
        img.fill(QColor(128, 128, 128));
        CHECK(img.save(grayPath));
    }
    // Clip whose ONLY animation is a tone curve starting at identity (t=0) -> bright curve (t=20)
    Timeline tl;
    tl.video.resize(1);
    Clip c = videoClip(1, 0, 0, 29);
    c.mediaPath = grayPath;
    EffectRegistry::add(c, "grade");
    GradeCurves::setKey(c, K::Y, 0, {}); // identity at t=0
    GradeCurves::setKey(c, K::Y, 20, {{0.0, 0.0}, {0.5, 0.85}, {1.0, 1.0}});
    tl.video[0].clips << c;

    CHECK(ColorGrade::active(c)); // must be active even though frame 0 is identity
    CHECK(GradedThumbs::animated(c));
    CHECK(ColorGrade::at(c, 0).isNeutral());
    CHECK(!ColorGrade::at(c, 10).isNeutral());
    CHECK(!ColorGrade::at(c, 20).isNeutral());
    CHECK(ColorGrade::at(c, 10) != ColorGrade::at(c, 20));
    CHECK(GradedThumbs::specAt(c, 10).hash != GradedThumbs::specAt(c, 20).hash);

    Picture::Options o;
    o.format = ProjectFormat{64, 64, {25, 1}};
    o.mode = Picture::Mode::Export;
    o.gpu = false;
    Picture::Renderer rd(tl, o);
    const auto lumaAt = [&](int f) {
        const QImage img = rd.render(f).toImage().convertToFormat(QImage::Format_RGB32);
        return CHECK(!img.isNull()) ? img.pixelColor(32, 32).red() : -1;
    };
    const int v0 = lumaAt(0), v10 = lumaAt(10), v20 = lumaAt(20);
    CHECK(std::abs(v0 - 128) <= 2);
    CHECK(std::abs(v20 - 217) <= 3); // 0.85 * 255 ≈ 217
    CHECK(std::abs(v10 - (v0 + v20) / 2) <= 3); // exact midpoint blend of outputs

    // Hue curve (3D bakeMixed path): red picture animated from identity (t=0) to desaturated red (t=20)
    const QString redPath = dir + "/red.png";
    {
        QImage img(64, 64, QImage::Format_RGB32);
        img.fill(QColor(220, 40, 40));
        CHECK(img.save(redPath));
    }
    Timeline htl;
    htl.video.resize(1);
    Clip hc = videoClip(2, 0, 0, 29);
    hc.mediaPath = redPath;
    EffectRegistry::add(hc, "grade");
    GradeCurves::setKey(hc, K::HueSat, 0, {}); // neutral (0.5 -> 1x saturation)
    GradeCurves::setKey(hc, K::HueSat, 20, {{0.0, 0.0}, {0.33, 0.5}, {0.67, 0.5}}); // red -> gray
    htl.video[0].clips << hc;
    CHECK(ColorGrade::active(hc));
    CHECK(ColorGrade::at(hc, 10).curves.hasHueCurves());
    Picture::Renderer hrd(htl, o);
    const auto chromaAt = [&](int f) {
        const QImage img = hrd.render(f).toImage().convertToFormat(QImage::Format_RGB32);
        if (!CHECK(!img.isNull())) return -1;
        const QColor px = img.pixelColor(32, 32);
        return px.red() - px.green();
    };
    const int c0 = chromaAt(0), c10 = chromaAt(10), c20 = chromaAt(20);
    CHECK(c0 > 160);         // full red
    CHECK(c20 < 12);         // desaturated gray
    CHECK(c10 > 60 && c10 < 120); // midway between full red and gray (no stale bakeMixed table)
}

void testPanelUi()
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    p.addMedia({"/x/a.mp4", "a.mp4", 100, true, true, false});
    ed.addMediaAt({"/x/a.mp4"}, 0, 0);
    const int id = p.timeline().video[0].clips[0].id;
    const auto clip = [&] { return TimelineOps::findClip(p.timeline(), id); };

    ColorPanel panel(&ed);
    panel.resize(1000, 320);
    panel.setPlayhead(10);
    panel.show();
    panel.setPalette(ColorPanel::CurvesPalette, false);
    QApplication::processEvents();

    auto* curve = panel.findChild<CurveEditor*>("color_curve");
    auto* prev = panel.findChild<QToolButton*>("color_curve_key_prev");
    auto* diamond = panel.findChild<QToolButton*>("color_curve_key_diamond");
    auto* next = panel.findChild<QToolButton*>("color_curve_key_next");
    if (!CHECK(curve && prev && diamond && next)) return;

    CHECK_EQ(diamond->text(), QString("◇"));
    CHECK(!prev->isEnabled() && !next->isEnabled());

    // Click diamond at frame 10 -> adds keyframe (one undo step)
    const int u0 = p.undoStack()->index();
    diamond->click();
    CHECK_EQ(p.undoStack()->index(), u0 + 1);
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), QVector<int>{10});
    CHECK_EQ(diamond->text(), QString("◆"));

    // Drag curve up while on keyframe 10 -> modifies keyframe 10 in one undo step
    const auto dragMid = [&](double dyFrac) {
        const QPointF mid = curve->toWidget({0.5, ColorGrade::at(*clip(), 10).curves.blend(K::Y).eval(K::Y, 0.5)});
        QMouseEvent press(QEvent::MouseButtonPress, mid, curve->mapToGlobal(mid), Qt::LeftButton, Qt::LeftButton, {});
        QApplication::sendEvent(curve, &press);
        const QPointF end = mid - QPointF(0, curve->area().height() * dyFrac);
        QMouseEvent move(QEvent::MouseMove, end, curve->mapToGlobal(end), Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(curve, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, end, curve->mapToGlobal(end), Qt::LeftButton, Qt::NoButton, {});
        QApplication::sendEvent(curve, &release);
    };
    const int u1 = p.undoStack()->index();
    dragMid(0.25);
    CHECK_EQ(p.undoStack()->index(), u1 + 1);
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), QVector<int>{10});
    const double yAt10 = GradeCurves::at(*clip(), K::Y, 10).eval(K::Y, 0.5);
    CHECK(yAt10 > 0.65);

    // Move playhead to 30: off keyframe, prev enabled, next disabled; editing creates a keyframe at 30
    panel.setPlayhead(30);
    CHECK_EQ(diamond->text(), QString("◇"));
    CHECK(prev->isEnabled() && !next->isEnabled());
    {
        const QPointF mid = curve->toWidget({0.5, yAt10});
        QMouseEvent press(QEvent::MouseButtonPress, mid, curve->mapToGlobal(mid), Qt::LeftButton, Qt::LeftButton, {});
        QApplication::sendEvent(curve, &press);
        const QPointF end = mid + QPointF(0, curve->area().height() * 0.4);
        QMouseEvent move(QEvent::MouseMove, end, curve->mapToGlobal(end), Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(curve, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, end, curve->mapToGlobal(end), Qt::LeftButton, Qt::NoButton, {});
        QApplication::sendEvent(curve, &release);
    }
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), (QVector<int>{10, 30}));
    CHECK_EQ(diamond->text(), QString("◆"));
    const double yAt30 = GradeCurves::at(*clip(), K::Y, 30).eval(K::Y, 0.5);
    CHECK(yAt30 < 0.45);

    // Jump prev / next
    QSignalSpy seek(&panel, &ColorPanel::seekRequested);
    prev->click();
    if (CHECK_EQ(seek.size(), 1)) CHECK_EQ(seek.last().value(0).toInt(), 10);
    panel.setPlayhead(10);
    CHECK(!prev->isEnabled() && next->isEnabled());
    next->click();
    if (CHECK_EQ(seek.size(), 2)) CHECK_EQ(seek.last().value(0).toInt(), 30);

    // Midpoint (20): both arrows enabled, diamond adds blended keyframe and removes it again
    panel.setPlayhead(20);
    CHECK(prev->isEnabled() && next->isEnabled());
    CHECK_EQ(diamond->text(), QString("◇"));
    const int u2 = p.undoStack()->index();
    diamond->click();
    CHECK_EQ(p.undoStack()->index(), u2 + 1);
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), (QVector<int>{10, 20, 30}));
    CHECK_EQ(diamond->text(), QString("◆"));
    CHECK(std::abs(GradeCurves::at(*clip(), K::Y, 20).eval(K::Y, 0.5) - (yAt10 + yAt30) / 2) < 0.02);
    diamond->click();
    CHECK_EQ(p.undoStack()->index(), u2 + 2);
    CHECK_EQ(GradeCurves::keyTimes(*clip(), K::Y), (QVector<int>{10, 30}));
    CHECK_EQ(diamond->text(), QString("◇"));
}

QJsonObject cliRun(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString cliError(const QString& name, const QJsonObject& raw)
{
    try {
        cliRun(name, raw);
    } catch (const Cli::Error& e) {
        return e.code + ": " + e.message;
    }
    return "none";
}

QJsonObject jsonOp(const char* json) { return QJsonDocument::fromJson(json).object(); }

void testCli(const QString& dir)
{
    const QString still = dir + "/cli_gray.png";
    {
        QImage img(64, 64, QImage::Format_RGB32);
        img.fill(QColor(128, 128, 128));
        CHECK(img.save(still));
    }
    const QString project = dir + "/cli.schneidi";
    cliRun("new", {{"project", project}, {"width", 320}, {"height", 180}, {"fps", 25}, {"media", QJsonArray{still}}});
    cliRun("edit", {{"project", project}, {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", still}, {"duration", "2s"}}}}});
    ProjectData d;
    ProjectFile::load(project, &d, nullptr);
    if (!CHECK(!d.timeline.video.isEmpty() && !d.timeline.video[0].clips.isEmpty())) return;
    const int id = d.timeline.video[0].clips[0].id;
    const auto edit = [&](const QJsonObject& o) {
        QJsonObject x = o;
        x["clips"] = QJsonArray{id};
        return cliRun("edit", {{"project", project}, {"ops", QJsonArray{x}}});
    };
    const auto clipInfo = [&] {
        return cliRun("info", {{"project", project}}).value("timeline").toObject()["tracks"][0]["clips"][0].toObject();
    };
    const auto kfArr = [&](const char* name) {
        return clipInfo().value("keyframes").toObject().value(QLatin1String(name)).toArray();
    };

    // Static curve first: no keyframes reported
    edit(jsonOp(R"({"op":"color","curves":{"y":[[0,0],[0.5,0.7],[1,1]]}})"));
    CHECK(!clipInfo().contains("keyframes"));

    // op:'color' with curves + at + keyframe:true sets only curve keyframes (not 22 wheel/slider keyframes)
    edit(jsonOp(R"({"op":"color","curves":{"y":[[0,0],[0.5,0.7],[1,1]]},"at":0,"keyframe":true})"));
    {
        const QJsonObject kf = clipInfo().value("keyframes").toObject();
        CHECK(kf.contains("grade.curveY"));
        CHECK(!kf.contains("grade.liftY"));
        CHECK_EQ(kf.value("grade.curveY").toArray().size(), 1);
    }

    // Animated curve + op:'color' with curves + at sets a keyframe at `at` (like numeric wheels)
    edit(jsonOp(R"({"op":"color","curves":{"y":[[0,0],[0.5,0.3],[1,1]]},"at":20})"));
    // Snapshot midpoint via keyframe:true + null, then remove via keyframe:false
    edit(jsonOp(R"({"op":"color","curves":{"y":null},"at":10,"keyframe":true})"));
    CHECK_EQ(kfArr("grade.curveY").size(), 3);
    edit(jsonOp(R"({"op":"color","curves":{"y":null},"at":10,"keyframe":false})"));
    CHECK_EQ(kfArr("grade.curveY").size(), 2);

    // reset:["curveY"] resets the animated curve at `at`
    edit(jsonOp(R"({"op":"color","reset":["curveY"],"at":20})"));
    ProjectFile::load(project, &d, nullptr);
    CHECK(ColorGrade::at(d.timeline.video[0].clips[0], 20).curves.isIdentity(K::Y));

    // op:'keyframe' batch with different point counts + ease, snapshot, move_to, remove, clear
    edit(jsonOp(R"({"op":"keyframe","param":"grade.curveY","keys":[
        {"at":0,"value":[[0,0],[1,1]]},
        {"at":20,"value":[[0,0],[0.25,0.15],[0.75,0.85],[1,1]],"ease":"ease_in_out"}]})"));
    {
        const QJsonArray arr = kfArr("grade.curveY");
        if (CHECK_EQ(arr.size(), 2)) {
            CHECK_EQ(arr[0].toObject()["at"].toInt(), 0);
            CHECK_EQ(arr[1].toObject()["at"].toInt(), 20);
            CHECK_EQ(arr[1].toObject()["ease"].toString(), QString("ease_in_out"));
            CHECK_EQ(arr[1].toObject()["value"].toArray().size(), 4);
        }
    }
    // Omitted value snapshots blended curve; move_to moves it; remove removes it
    edit(jsonOp(R"({"op":"keyframe","param":"grade.curveY","at":10})"));
    CHECK_EQ(kfArr("grade.curveY").size(), 3);
    edit(jsonOp(R"({"op":"keyframe","param":"grade.curveY","at":10,"move_to":12})"));
    CHECK_EQ(kfArr("grade.curveY")[1].toObject()["at"].toInt(), 12);
    edit(jsonOp(R"({"op":"keyframe","param":"grade.curveY","at":12,"remove":true})"));
    CHECK_EQ(kfArr("grade.curveY").size(), 2);

    // op:'color' keyframe:false without curves removes curve keyframes at `at` too
    edit(jsonOp(R"({"op":"color","at":20,"keyframe":false})"));
    CHECK_EQ(kfArr("grade.curveY").size(), 1);

    // CLI short name alias in op:'keyframe' + clear:true
    edit(jsonOp(R"({"op":"keyframe","param":"grade.hue_sat","at":0,"value":[[0,0.5],[0.5,0.8]]})"));
    CHECK(clipInfo().value("keyframes").toObject().contains("grade.hueSat"));
    edit(jsonOp(R"({"op":"keyframe","param":"grade.hueSat","clear":true})"));
    CHECK(!clipInfo().value("keyframes").toObject().contains("grade.hueSat"));

    // Errors: out of bounds, missing keyframe for move_to, bad curve value
    auto errEdit = [&](const char* j) {
        QJsonObject x = jsonOp(j);
        x["clips"] = QJsonArray{id};
        return cliError("edit", {{"project", project}, {"ops", QJsonArray{x}}});
    };
    CHECK(errEdit(R"({"op":"keyframe","param":"grade.curveY","at":999,"value":[[0,0],[1,1]]})").startsWith("BAD_ARGUMENT"));
    CHECK(errEdit(R"({"op":"keyframe","param":"grade.curveY","at":15,"move_to":18})").startsWith("NOT_FOUND"));
    CHECK(errEdit(R"({"op":"keyframe","param":"grade.curveY","at":5,"value":[[0]]})").startsWith("BAD_ARGUMENT"));

    // Help text reflects animatable curves
    const QString colorHelp = QJsonDocument(cliRun("help", {{"command", "edit"}, {"op", "color"}})).toJson();
    CHECK(!colorHelp.contains("not animatable"));
    CHECK(colorHelp.contains("grade.curveY"));
    const QString kfHelp = QJsonDocument(cliRun("help", {{"command", "edit"}, {"op", "keyframe"}})).toJson();
    CHECK(kfHelp.contains("grade.curveY"));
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
    testPanelUi();
    testCli(tmp.path());
    Check::initEngine();
    testRender(tmp.path());
    return Check::result();
}
