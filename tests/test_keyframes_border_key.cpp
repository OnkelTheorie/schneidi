// SPDX-License-Identifier: AGPL-3.0-only
// Keyframes for border (title/shape outline), background (title box + video blurred fill), and green screen (chromakey):
// - mid-frame interpolation (value + rendered pixels on CPU) for every new animatable parameter
// - CPU == GPU parity for animated chromakey (Renderer + CompGpu key.frag) and animated blur fill (skipped if no GPU)
// - project file round-trip: old projects load unchanged, static clips write unchanged (version 4), animated round-trips
// - CLI `keyframe` op accepts all new param names, `info` / `effects` / `help` list them, unknown & static params rejected
// - Inspector keyframe diamond buttons exist and toggle/edit keyframes with correct 0..1 <-> 0..100% scaling
#include "render_check.h"

#include "app/Theme.h"
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/CompGraph.h"
#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/picture/CompEval.h"
#include "engine/picture/gpu/CompGpu.h"
#include "engine/picture/gpu/Gpu.h"
#include "ui/Inspector.h"
#include "ui/ScrubField.h"

#include <QApplication>
#include <QColor>
#include <QGridLayout>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QToolButton>

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>

namespace {

const ProjectFormat kFmt{320, 180, {25, 1}};
const ProjectFormat kTall{180, 320, {25, 1}};

bool near(double a, double b, double eps = 1e-6) { return std::abs(a - b) <= eps; }

QJsonObject runCli(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString cliError(const QString& name, const QJsonObject& raw)
{
    try {
        runCli(name, raw);
        return {};
    } catch (const Cli::Error& e) {
        return e.code + ": " + e.message;
    }
}

QImage render(const Timeline& tl, const ProjectFormat& fmt, int frame, bool gpu = false, bool* usedGpu = nullptr)
{
    Picture::Options o;
    o.format = fmt;
    o.mode = Picture::Mode::Export;
    o.gpu = gpu;
    Picture::Renderer r(tl, o);
    const Picture::Frame f = r.render(frame);
    if (usedGpu) *usedGpu = f.gpu();
    return f.toImage().convertToFormat(QImage::Format_RGBA8888);
}

// Synthetic 320x180 green-screen test image:
// - pure green background (0, 220, 0)
// - top-left quadrant (x 10..90, y 10..70): paler/olive green (90, 210, 60) -> keyed only at higher distance
// - center square (x 120..200, y 50..130): magenta foreground (210, 40, 200)
// - fringe strip right of center (x 200..215, y 50..130): green-tinted gray (120, 180, 120) -> spill/softness test
// - far-right interior green patch (x 250..300, y 50..130): medium-green object (90, 175, 90) -> spill_range / spill_edge test
QString makeGreenScreenStill(const QString& path)
{
    QImage img(320, 180, QImage::Format_RGBA8888);
    img.fill(QColor(0, 220, 0));
    for (int y = 0; y < 180; ++y)
        for (int x = 0; x < 320; ++x) {
            if (x >= 10 && x < 90 && y >= 10 && y < 70) img.setPixelColor(x, y, QColor(90, 210, 60));
            else if (x >= 120 && x < 200 && y >= 50 && y < 130) img.setPixelColor(x, y, QColor(210, 40, 200));
            else if (x >= 200 && x < 215 && y >= 50 && y < 130) img.setPixelColor(x, y, QColor(120, 180, 120));
            else if (x >= 250 && x < 300 && y >= 50 && y < 130) img.setPixelColor(x, y, QColor(90, 175, 90));
        }
    CHECK(img.save(path));
    return path;
}

QString makeSolidStill(const QString& path, const QColor& col, int w = 320, int h = 180)
{
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(col);
    CHECK(img.save(path));
    return path;
}

// 16:9 image with high-contrast vertical stripes in top/bottom bands (good for blur & dim visibility)
QString makeStripedStill(const QString& path)
{
    QImage img(320, 180, QImage::Format_RGBA8888);
    for (int y = 0; y < 180; ++y)
        for (int x = 0; x < 320; ++x)
            img.setPixelColor(x, y, ((x / 8) % 2 == 0) ? QColor(230, 230, 230) : QColor(40, 40, 40));
    CHECK(img.save(path));
    return path;
}

void testTitleBorderAndBackgroundCpu()
{
    std::printf("1. Title border (outline) & background (box) keyframes (CPU)\n");
    // Text title with animated outline width, outline color (RGB + alpha), box padding, box color (RGB + alpha)
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Title;
    c.in = 10; // non-zero in to verify source-frame storage
    c.out = 30;
    c.title.text = "HI";
    c.title.size = 72;
    c.title.bold = true;
    c.title.color = Qt::white;
    c.title.outlineOn = true;
    c.title.boxOn = true;

    Keys::setKey(c, AnimParam::TitleOutlineWidth, 0, 0.0);
    Keys::setKey(c, AnimParam::TitleOutlineWidth, 20, 20.0);
    Keys::setKey(c, AnimParam::TitleOutlineColor, 0, Keys::fromColor(QColor(255, 0, 0, 0)));
    Keys::setKey(c, AnimParam::TitleOutlineColor, 20, Keys::fromColor(QColor(0, 0, 255, 255)));
    Keys::setKey(c, AnimParam::TitleBoxPad, 0, 0.0);
    Keys::setKey(c, AnimParam::TitleBoxPad, 20, 40.0);
    Keys::setKey(c, AnimParam::TitleBoxColor, 0, Keys::fromColor(QColor(255, 0, 0, 0)));
    Keys::setKey(c, AnimParam::TitleBoxColor, 20, Keys::fromColor(QColor(0, 255, 0, 255)));

    // Mid-frame (t = 10) interpolation values
    CHECK(near(Keys::valueAt(c, AnimParam::TitleOutlineWidth, 10), 10.0));
    const QColor midOl = Keys::toColor(Keys::valueAt(c, AnimParam::TitleOutlineColor, 10));
    CHECK(std::abs(midOl.red() - 128) <= 1 && midOl.green() == 0 && std::abs(midOl.blue() - 128) <= 1
          && std::abs(midOl.alpha() - 128) <= 1);
    CHECK(near(Keys::valueAt(c, AnimParam::TitleBoxPad, 10), 20.0));
    const QColor midBox = Keys::toColor(Keys::valueAt(c, AnimParam::TitleBoxColor, 10));
    CHECK(std::abs(midBox.red() - 128) <= 1 && std::abs(midBox.green() - 128) <= 1 && midBox.blue() == 0
          && std::abs(midBox.alpha() - 128) <= 1);

    // Render test: outline width grows 0 -> 10 -> 20 (solid red outline, no box)
    {
        Clip t = c;
        t.title.boxOn = false;
        t.keys.clear();
        t.title.outlineColor = QColor(255, 0, 0, 255);
        Keys::setKey(t, AnimParam::TitleOutlineWidth, 0, 0.0);
        Keys::setKey(t, AnimParam::TitleOutlineWidth, 20, 16.0);
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << t;
        auto redPixels = [&](int f) {
            const QImage img = render(tl, kFmt, f);
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor p = img.pixelColor(x, y);
                    if (p.red() > 180 && p.green() < 60 && p.blue() < 60) ++n;
                }
            return n;
        };
        const int r0 = redPixels(0), r10 = redPixels(10), r20 = redPixels(20);
        CHECK(r0 == 0 && r10 > 200 && r20 > r10 + 200);
    }

    // Render test: outline color + opacity animates from transparent red -> mid purple -> opaque blue
    {
        Clip t = c;
        t.title.boxOn = false;
        t.keys.clear();
        t.title.outlineWidth = 10.0;
        Keys::setKey(t, AnimParam::TitleOutlineColor, 0, Keys::fromColor(QColor(255, 0, 0, 0)));
        Keys::setKey(t, AnimParam::TitleOutlineColor, 20, Keys::fromColor(QColor(0, 0, 255, 255)));
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << t;
        auto blueExcess = [&](int f) {
            const QImage img = render(tl, kFmt, f);
            long s = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor p = img.pixelColor(x, y);
                    s += std::max(0, p.blue() - p.green()); // white/gray text has B == G -> 0
                }
            return s;
        };
        const long b0 = blueExcess(0), b10 = blueExcess(10), b20 = blueExcess(20);
        CHECK(b0 == 0 && b10 > 5000 && b20 > b10 * 2);
    }

    // Render test: background box padding grows 0 -> 20 -> 40, and box color + opacity animates
    {
        Clip t = c;
        t.title.text = "HELLO";
        t.title.size = 48;
        t.title.outlineOn = false;
        t.keys.clear();
        t.title.boxColor = QColor(0, 0, 240, 255);
        Keys::setKey(t, AnimParam::TitleBoxPad, 0, 0.0);
        Keys::setKey(t, AnimParam::TitleBoxPad, 20, 40.0);
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << t;
        auto bluePixels = [&](int f) {
            const QImage img = render(tl, kFmt, f);
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor p = img.pixelColor(x, y);
                    if (p.blue() > 180 && p.red() < 60) ++n;
                }
            return n;
        };
        const int p0 = bluePixels(0), p10 = bluePixels(10), p20 = bluePixels(20);
        CHECK(p0 > 0 && p10 > p0 + 1000 && p20 > p10 + 1000);
    }
    {
        Clip t = c;
        t.title.outlineOn = false;
        t.keys.clear();
        t.title.boxPad = 24.0;
        Keys::setKey(t, AnimParam::TitleBoxColor, 0, Keys::fromColor(QColor(0, 200, 0, 0)));
        Keys::setKey(t, AnimParam::TitleBoxColor, 20, Keys::fromColor(QColor(0, 200, 0, 255)));
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << t;
        auto greenExcess = [&](int f) {
            const QImage img = render(tl, kFmt, f);
            long s = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor p = img.pixelColor(x, y);
                    s += std::max(0, p.green() - std::max(p.red(), p.blue()));
                }
            return s;
        };
        const long g0 = greenExcess(0), g10 = greenExcess(10), g20 = greenExcess(20);
        CHECK(g0 == 0 && g10 > 10000 && g20 > g10 + 10000);
    }

    // Shape title with animated outline width & color
    {
        Clip sh;
        sh.id = 2;
        sh.kind = ClipKind::Title;
        sh.out = 20;
        sh.title.kind = TitleKind::Shape;
        sh.title.shape.kind = ShapeKind::Rect;
        sh.title.shape.fill = ShapeFill::None;
        sh.title.shape.width = 100;
        sh.title.shape.height = 80;
        sh.title.outlineOn = true;
        Keys::setKey(sh, AnimParam::TitleOutlineWidth, 0, 2.0);
        Keys::setKey(sh, AnimParam::TitleOutlineWidth, 20, 20.0);
        Keys::setKey(sh, AnimParam::TitleOutlineColor, 0, Keys::fromColor(QColor(255, 0, 0, 255)));
        Keys::setKey(sh, AnimParam::TitleOutlineColor, 20, Keys::fromColor(QColor(0, 255, 0, 255)));
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << sh;
        auto nonBlack = [&](int f) {
            const QImage img = render(tl, kFmt, f);
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor p = img.pixelColor(x, y);
                    if (p.red() + p.green() + p.blue() > 80) ++n;
                }
            return n;
        };
        const int n0 = nonBlack(0), n10 = nonBlack(10), n20 = nonBlack(20);
        CHECK(n0 > 100 && n10 > n0 + 500 && n20 > n10 + 500);
    }

    // Progress bar title with animated box color
    {
        Clip bar;
        bar.id = 3;
        bar.kind = ClipKind::Title;
        bar.out = 20;
        bar.title.kind = TitleKind::Progress;
        bar.title.barTop = true;
        bar.title.barThickness = 20;
        bar.title.color = Qt::white;
        bar.title.boxOn = true;
        Keys::setKey(bar, AnimParam::TitleBoxColor, 0, Keys::fromColor(QColor(240, 0, 0, 255)));
        Keys::setKey(bar, AnimParam::TitleBoxColor, 20, Keys::fromColor(QColor(0, 0, 240, 255)));
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << bar;
        // Right end of the bar (unfilled track) at frame 0 is red, frame 10 is purple, frame 20 is filled or blue
        const QColor p0 = render(tl, kFmt, 0).pixelColor(300, 10);
        const QColor p10 = render(tl, kFmt, 10).pixelColor(300, 10);
        CHECK(p0.red() > 200 && p0.blue() < 20);
        CHECK(p10.red() > 90 && p10.red() < 160 && p10.blue() > 90 && p10.blue() < 160);
    }
}

void testBlurFillKeyframes(const QString& stripedPath)
{
    std::printf("2. Video blurred background (FitFill::Blur) keyframes (CPU)\n");
    Clip c;
    c.id = 1;
    c.mediaPath = stripedPath;
    c.out = 20;
    c.transform.fill = FitFill::Blur;
    Keys::setKey(c, AnimParam::FillBlur, 0, 0.0);
    Keys::setKey(c, AnimParam::FillBlur, 20, 80.0);
    Keys::setKey(c, AnimParam::FillDim, 0, 0.0);
    Keys::setKey(c, AnimParam::FillDim, 20, 80.0);

    CHECK(near(Keys::valueAt(c, AnimParam::FillBlur, 10), 40.0));
    CHECK(near(Keys::valueAt(c, AnimParam::FillDim, 10), 40.0));

    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    // Top bar (y = 20, well outside the centered 180x101 fitted picture in 180x320): dims monotonically 0 -> 10 -> 20
    auto topStats = [&](int f, double* meanOut, double* spreadOut) {
        const QImage img = render(tl, kTall, f);
        double sum = 0;
        int lo = 255, hi = 0, n = 0;
        for (int x = 10; x < 170; ++x) {
            const int v = img.pixelColor(x, 20).red();
            sum += v;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            ++n;
        }
        *meanOut = sum / std::max(1, n);
        *spreadOut = hi - lo;
    };
    double m0 = 0, m10 = 0, m20 = 0, s0 = 0, s10 = 0, s20 = 0;
    topStats(0, &m0, &s0);
    topStats(10, &m10, &s10);
    topStats(20, &m20, &s20);
    CHECK(m0 > m10 + 20 && m10 > m20 + 20); // FillDim darkens
    CHECK(s0 > s10 + 20 && s10 >= s20);     // FillBlur flattens stripe contrast
}

void testChromaKeyKeyframesCpu(const QString& gsPath, const QString& bluePath)
{
    std::printf("3. Green screen (chromakey) keyframes (CPU)\n");
    const AnimParam pDist = Keys::effectParam("chromakey", "distance");
    const AnimParam pSoft = Keys::effectParam("chromakey", "softness");
    const AnimParam pSpill = Keys::effectParam("chromakey", "spill");
    const AnimParam pRange = Keys::effectParam("chromakey", "spill_range");
    const AnimParam pEdge = Keys::effectParam("chromakey", "spill_edge");

    auto makeTl = [&](const std::function<void(Clip&)>& setup) {
        Timeline tl;
        tl.video.resize(2);
        Clip bg;
        bg.id = 1;
        bg.mediaPath = bluePath;
        bg.out = 20;
        tl.video[0].clips << bg;
        Clip fg;
        fg.id = 2;
        fg.mediaPath = gsPath;
        fg.out = 20;
        EffectRegistry::add(fg, "chromakey");
        EffectRegistry::instance(fg, "chromakey")->params["color"] = QColor(0, 220, 0);
        setup(fg);
        tl.video[1].clips << fg;
        return tl;
    };

    // Mid-frame interpolation for all 5 numeric chromakey params
    {
        Clip c;
        c.out = 20;
        EffectRegistry::add(c, "chromakey");
        Keys::setKey(c, pDist, 0, 0.1);
        Keys::setKey(c, pDist, 20, 0.5);
        Keys::setKey(c, pSoft, 0, 0.0);
        Keys::setKey(c, pSoft, 20, 0.6);
        Keys::setKey(c, pSpill, 0, 0.0);
        Keys::setKey(c, pSpill, 20, 1.0);
        Keys::setKey(c, pRange, 0, 0.2);
        Keys::setKey(c, pRange, 20, 1.0);
        Keys::setKey(c, pEdge, 0, 0.0);
        Keys::setKey(c, pEdge, 20, 0.8);
        CHECK(near(Keys::valueAt(c, pDist, 10), 0.3));
        CHECK(near(Keys::valueAt(c, pSoft, 10), 0.3));
        CHECK(near(Keys::valueAt(c, pSpill, 10), 0.5));
        CHECK(near(Keys::valueAt(c, pRange, 10), 0.6));
        CHECK(near(Keys::valueAt(c, pEdge, 10), 0.4));
    }

    // Distance animated: 0.0 -> 0.5 (with softness 0)
    {
        const Timeline tl = makeTl([&](Clip& fg) {
            EffectRegistry::instance(fg, "chromakey")->params["softness"] = 0.0;
            EffectRegistry::instance(fg, "chromakey")->params["spill"] = 0.0;
            Keys::setKey(fg, pDist, 0, 0.0);
            Keys::setKey(fg, pDist, 20, 0.5);
        });
        const QImage f0 = render(tl, kFmt, 0);
        const QImage f10 = render(tl, kFmt, 10);
        const QImage f20 = render(tl, kFmt, 20);
        // Pure green corner (5, 160): still green at f0 (dist 0), keyed to blue at f10 (dist 0.25) & f20 (dist 0.5)
        CHECK(f0.pixelColor(5, 160).green() > 180 && f0.pixelColor(5, 160).blue() < 40);
        CHECK(f10.pixelColor(5, 160).blue() > 180);
        // Paler green patch (40, 40): opaque at f10 (dist 0.25), keyed to blue at f20 (dist 0.5)
        CHECK(f10.pixelColor(40, 40).green() > 150 && f10.pixelColor(40, 40).blue() < 100);
        CHECK(f20.pixelColor(40, 40).blue() > 180);
        // Magenta foreground (160, 90) stays intact on all frames
        CHECK(f20.pixelColor(160, 90).red() > 180 && f20.pixelColor(160, 90).blue() > 170);
    }

    // Softness animated: 0.0 -> 0.6 at distance 0.2 -> paler green (40, 40) blends progressively with blue background
    {
        const Timeline tl = makeTl([&](Clip& fg) {
            EffectRegistry::instance(fg, "chromakey")->params["distance"] = 0.2;
            EffectRegistry::instance(fg, "chromakey")->params["spill"] = 0.0;
            Keys::setKey(fg, pSoft, 0, 0.0);
            Keys::setKey(fg, pSoft, 20, 0.6);
        });
        const int b0 = render(tl, kFmt, 0).pixelColor(40, 40).blue();
        const int b10 = render(tl, kFmt, 10).pixelColor(40, 40).blue();
        const int b20 = render(tl, kFmt, 20).pixelColor(40, 40).blue();
        std::printf("   softness blue(40,40): f0=%d f10=%d f20=%d\n", b0, b10, b20);
        CHECK(b0 < 80 && b10 > b0 + 100 && b20 > b10 + 5);
    }

    // Spill animated: 0.0 -> 1.0 -> green-tinted fringe (207, 90) loses green monotonically
    {
        const Timeline tl = makeTl([&](Clip& fg) {
            EffectRegistry::instance(fg, "chromakey")->params["distance"] = 0.2;
            EffectRegistry::instance(fg, "chromakey")->params["softness"] = 0.0;
            Keys::setKey(fg, pSpill, 0, 0.0);
            Keys::setKey(fg, pSpill, 20, 1.0);
        });
        const int g0 = render(tl, kFmt, 0).pixelColor(207, 90).green();
        const int g10 = render(tl, kFmt, 10).pixelColor(207, 90).green();
        const int g20 = render(tl, kFmt, 20).pixelColor(207, 90).green();
        std::printf("   spill green(207,90): f0=%d f10=%d f20=%d\n", g0, g10, g20);
        CHECK(g0 > g10 + 4 && g10 > g20 + 4);
    }

    // Spill range animated: 0.05 -> 1.0 -> green-tinted object (275, 90) keeps more green at f0 than f20
    {
        const Timeline tl = makeTl([&](Clip& fg) {
            EffectRegistry::instance(fg, "chromakey")->params["distance"] = 0.2;
            EffectRegistry::instance(fg, "chromakey")->params["softness"] = 0.0;
            EffectRegistry::instance(fg, "chromakey")->params["spill"] = 1.0;
            Keys::setKey(fg, pRange, 0, 0.05);
            Keys::setKey(fg, pRange, 20, 1.0);
        });
        const int g0 = render(tl, kFmt, 0).pixelColor(275, 90).green();
        const int g10 = render(tl, kFmt, 10).pixelColor(275, 90).green();
        const int g20 = render(tl, kFmt, 20).pixelColor(275, 90).green();
        std::printf("   spill_range green(275,90): f0=%d f10=%d f20=%d\n", g0, g10, g20);
        CHECK(g0 > g10 + 5 && g10 >= g20);
    }

    // Spill edge animated: 0.0 (everywhere) -> 0.05 (tight band near keyed pixels)
    // Interior of green patch (275, 90) is 25 px from the keyed green edge (> 0.05 * 180 = 9 px): despilled at f0, kept at f20
    {
        const Timeline tl = makeTl([&](Clip& fg) {
            EffectRegistry::instance(fg, "chromakey")->params["distance"] = 0.2;
            EffectRegistry::instance(fg, "chromakey")->params["softness"] = 0.0;
            EffectRegistry::instance(fg, "chromakey")->params["spill"] = 1.0;
            EffectRegistry::instance(fg, "chromakey")->params["spill_range"] = 1.0;
            Keys::setKey(fg, pEdge, 0, 0.0);
            Keys::setKey(fg, pEdge, 20, 0.05);
        });
        const int g0 = render(tl, kFmt, 0).pixelColor(275, 90).green();
        const int g20 = render(tl, kFmt, 20).pixelColor(275, 90).green();
        std::printf("   spill_edge green(275,90): f0=%d f20=%d\n", g0, g20);
        CHECK(g20 >= g0 + 20);
    }
}

void testCpuVsGpu(const QString& gsPath, const QString& bluePath, const QString& stripedPath)
{
    std::printf("4. CPU == GPU for animated key & blur fill\n");
    QString why;
    const bool force = qgetenv("SCHNEIDI_GPU") == "1";
    std::unique_ptr<Picture::Gpu::Context> ctx = Picture::Gpu::Context::create(&why, force);
    if (!ctx) {
        std::printf("   skipped (no GPU device: %s)\n", qPrintable(why));
        return;
    }

    // 4a. CompGpu key.frag shader vs CompEval CPU with animated key parameters at mid frame
    if (ctx->compSupported()) {
        QImage gs(gsPath);
        gs = gs.convertToFormat(QImage::Format_RGBA8888);
        Picture::Comp::Buf clipBuf(Picture::Comp::Buf::Rgba, gs.width(), gs.height());
        std::memcpy(clipBuf.data(), gs.constBits(), size_t(gs.width()) * gs.height() * 4);

        EffectInstance compFx;
        compFx.effectId = Comp::kEffectId;
        CompGraph g;
        g.nodes << CompNode{1, "clip", QPointF()} << CompNode{2, "key", QPointF()};
        g.links << CompLink{1, 2, "src"};
        g.out = 2;
        Comp::setGraph(compFx, g);
        compFx.params["n2.color"] = QColor(0, 220, 0);

        Clip c;
        c.id = 1;
        c.out = 20;
        c.effects << compFx;
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.tolerance"), 0, 0.1);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.tolerance"), 20, 0.5);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.softness"), 0, 0.0);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.softness"), 20, 0.4);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.spill"), 0, 0.0);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.spill"), 20, 1.0);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.spill_range"), 0, 0.2);
        Keys::setKey(c, Keys::effectParam(Comp::kEffectId, "n2.spill_range"), 20, 1.0);

        Picture::Comp::Env env;
        env.t = 10.0;
        env.size = gs.size();
        env.clip = &c;
        env.clipPicture = [&clipBuf]() { return &clipBuf; };

        Picture::Comp::Buf cpuOut;
        CHECK(Picture::Comp::evaluate(compFx, env, nullptr, &cpuOut));
        QString planWhy;
        const Picture::Gpu::CompPlanPtr plan = Picture::Gpu::planComp(compFx, env, nullptr, &planWhy);
        if (CHECK(plan != nullptr)) {
            std::vector<uint8_t> gpuOut(size_t(gs.width()) * gs.height() * 4);
            std::vector<Picture::Gpu::TexturePtr> keep;
            ctx->begin();
            Picture::Gpu::TexturePtr tex = Picture::Gpu::runComp(*ctx, *plan, &keep);
            Picture::Gpu::TexturePtr canvas = ctx->target(gs.size());
            if (tex && canvas) {
                ctx->draw(*canvas, {tex.get(), {}, 1.0, nullptr, {}});
                ctx->readRgba(*canvas, gpuOut.data());
            }
            ctx->finish();
            int maxColor = 0, maxAlpha = 0;
            for (size_t i = 0; i < gpuOut.size(); i += 4) {
                const int ac = cpuOut.data()[i + 3], ag = gpuOut[i + 3];
                maxAlpha = std::max(maxAlpha, std::abs(ac - ag));
                for (int ch = 0; ch < 3; ++ch) { // premultiplied (as test_comp_gpu.cpp)
                    const int pc = (cpuOut.data()[i + ch] * ac + 127) / 255;
                    const int pg = (gpuOut[i + ch] * ag + 127) / 255;
                    maxColor = std::max(maxColor, std::abs(pc - pg));
                }
            }
            std::printf("   CompGpu key.frag mid-frame maxColor=%d maxAlpha=%d\n", maxColor, maxAlpha);
            CHECK(maxColor <= 2 && maxAlpha <= 2);
        }
    }

    // 4b. Picture::Renderer CPU vs GPU for animated chromakey effect and animated FitFill::Blur
    ctx.reset();
    if (!Picture::Gpu::enabled()) {
        std::printf("   Renderer GPU path disabled (SCHNEIDI_GPU=0); CompGpu check done\n");
        return;
    }
    auto sameFrame = [](const char* label, const Timeline& tl, const ProjectFormat& fmt, int frame) {
        bool usedGpu = false;
        const QImage cpu = render(tl, fmt, frame, false);
        const QImage gpu = render(tl, fmt, frame, true, &usedGpu);
        CHECK(!cpu.isNull() && !gpu.isNull() && cpu.size() == gpu.size());
        CHECK(usedGpu);
        double sum = 0;
        int maxDiff = 0;
        const size_t n = size_t(cpu.width()) * cpu.height() * 4;
        for (size_t i = 0; i < n; ++i) {
            const int d = std::abs(int(cpu.constBits()[i]) - int(gpu.constBits()[i]));
            sum += d;
            maxDiff = std::max(maxDiff, d);
        }
        const double mean = n ? sum / n : 0;
        std::printf("   Renderer %-24s f%d mean %.3f max %d\n", label, frame, mean, maxDiff);
        CHECK(mean <= 1.0 && maxDiff <= 8);
    };

    // Animated chromakey clip over blue background
    {
        Timeline tl;
        tl.video.resize(2);
        Clip bg;
        bg.id = 1;
        bg.mediaPath = bluePath;
        bg.out = 20;
        tl.video[0].clips << bg;
        Clip fg;
        fg.id = 2;
        fg.mediaPath = gsPath;
        fg.out = 20;
        EffectRegistry::add(fg, "chromakey");
        EffectRegistry::instance(fg, "chromakey")->params["color"] = QColor(0, 220, 0);
        Keys::setKey(fg, Keys::effectParam("chromakey", "distance"), 0, 0.1);
        Keys::setKey(fg, Keys::effectParam("chromakey", "distance"), 20, 0.5);
        Keys::setKey(fg, Keys::effectParam("chromakey", "softness"), 0, 0.0);
        Keys::setKey(fg, Keys::effectParam("chromakey", "softness"), 20, 0.4);
        Keys::setKey(fg, Keys::effectParam("chromakey", "spill"), 0, 0.2);
        Keys::setKey(fg, Keys::effectParam("chromakey", "spill"), 20, 1.0);
        tl.video[1].clips << fg;
        sameFrame("chromakey animated", tl, kFmt, 10);
    }

    // Animated blur fill (FitFill::Blur)
    {
        Timeline tl;
        tl.video.resize(1);
        Clip c;
        c.id = 1;
        c.mediaPath = stripedPath;
        c.out = 20;
        c.transform.fill = FitFill::Blur;
        Keys::setKey(c, AnimParam::FillBlur, 0, 10.0);
        Keys::setKey(c, AnimParam::FillBlur, 20, 80.0);
        Keys::setKey(c, AnimParam::FillDim, 0, 0.0);
        Keys::setKey(c, AnimParam::FillDim, 20, 70.0);
        tl.video[0].clips << c;
        sameFrame("blur fill animated", tl, kTall, 10);
    }
}

void testProjectRoundTrip(const QString& tmpDir)
{
    std::printf("5. Project file round-trip (old -> new -> same, static unchanged)\n");
    // 5a. Old fixture with static chromakey loads unchanged and re-saves stably at version 4
    {
        const QString oldFile = Check::testData() + "/projects/v1-0.1.schneidi";
        ProjectData d;
        QString err;
        if (CHECK(ProjectFile::load(oldFile, &d, &err))) {
            const Clip* keyClip = TimelineOps::findClip(d.timeline, 5);
            if (CHECK(keyClip && keyClip->effects.size() == 1)) {
                CHECK_EQ(keyClip->effects[0].effectId, QString("chromakey"));
                CHECK(near(EffectRegistry::value(*keyClip, "chromakey", "distance").toDouble(), 0.25));
                CHECK(!Keys::hasKeys(*keyClip));
            }
            const QString savedPath = tmpDir + "/v1-saved.schneidi";
            const QByteArray json1 = ProjectFile::toJson(d, savedPath);
            CHECK_EQ(QJsonDocument::fromJson(json1).object().value("version").toInt(), 4);
            ProjectData reloaded;
            CHECK(ProjectFile::fromJson(json1, savedPath, &reloaded, &err));
            CHECK_EQ(ProjectFile::toJson(reloaded, savedPath), json1);
        }
    }

    // 5b. Unanimated clips with outline/box/fill/chromakey write no keys and stay version 4
    {
        ProjectData d;
        d.timeline.video.resize(1);
        Clip title;
        title.id = 1;
        title.kind = ClipKind::Title;
        title.out = 49;
        title.title.outlineOn = true;
        title.title.outlineWidth = 6.0;
        title.title.outlineColor = QColor(255, 10, 20, 200);
        title.title.boxOn = true;
        title.title.boxPad = 15.0;
        title.title.boxColor = QColor(10, 20, 30, 180);
        Clip video;
        video.id = 2;
        video.mediaPath = "/x/a.mp4";
        video.start = 50;
        video.out = 49;
        video.transform.fill = FitFill::Blur;
        video.transform.fillBlur = 50;
        video.transform.fillDim = 30;
        EffectRegistry::add(video, "chromakey");
        d.timeline.video[0].clips << title << video;
        d.lastClipId = 2;

        const QString path = tmpDir + "/static.schneidi";
        const QByteArray raw = ProjectFile::toJson(d, path);
        const QJsonObject root = QJsonDocument::fromJson(raw).object();
        CHECK_EQ(root.value("version").toInt(), 4);
        for (const QJsonValue& cv : root["timeline"]["video"][0]["clips"].toArray())
            CHECK(!cv.toObject().contains("keys"));
    }

    // 5c. Animated clips with all 11 new params round-trip identically + scaleTimeline scales pixel keys
    {
        ProjectData d;
        d.format = ProjectFormat{1920, 1080, {25, 1}};
        d.timeline.video.resize(1);
        Clip title;
        title.id = 1;
        title.kind = ClipKind::Title;
        title.out = 49;
        title.title.outlineOn = true;
        title.title.boxOn = true;
        Keys::setKey(title, AnimParam::TitleOutlineWidth, 0, 2.0);
        Keys::setKey(title, AnimParam::TitleOutlineWidth, 20, 14.0);
        Keys::setKey(title, AnimParam::TitleOutlineColor, 0, Keys::fromColor(QColor(255, 0, 0, 80)));
        Keys::setKey(title, AnimParam::TitleOutlineColor, 20, Keys::fromColor(QColor(0, 255, 0, 255)));
        Keys::setKey(title, AnimParam::TitleBoxPad, 0, 10.0);
        Keys::setKey(title, AnimParam::TitleBoxPad, 20, 40.0);
        Keys::setKey(title, AnimParam::TitleBoxColor, 0, Keys::fromColor(QColor(0, 0, 0, 100)));
        Keys::setKey(title, AnimParam::TitleBoxColor, 20, Keys::fromColor(QColor(20, 40, 60, 220)));

        Clip video;
        video.id = 2;
        video.mediaPath = "/x/a.mp4";
        video.start = 50;
        video.out = 49;
        video.transform.fill = FitFill::Blur;
        EffectRegistry::add(video, "chromakey");
        Keys::setKey(video, AnimParam::FillBlur, 0, 20.0);
        Keys::setKey(video, AnimParam::FillBlur, 20, 90.0);
        Keys::setKey(video, AnimParam::FillDim, 0, 10.0);
        Keys::setKey(video, AnimParam::FillDim, 20, 60.0);
        for (const char* k : {"distance", "softness", "spill", "spill_range", "spill_edge"}) {
            const AnimParam p = Keys::effectParam("chromakey", k);
            Keys::setKey(video, p, 0, 0.1);
            Keys::setKey(video, p, 20, 0.9);
        }
        d.timeline.video[0].clips << title << video;
        d.lastClipId = 2;

        const QString path = tmpDir + "/animated.schneidi";
        QString err;
        CHECK(ProjectFile::save(d, path, &err));
        ProjectData loaded;
        CHECK(ProjectFile::load(path, &loaded, &err));
        CHECK(loaded.timeline == d.timeline);
        CHECK_EQ(ProjectFile::toJson(loaded, path), ProjectFile::toJson(d, path));

        // Resolution change (1080p -> 4K = 2x): pixel-valued title outline width & box pad keyframes scale 2x
        Timeline scaled = loaded.timeline;
        scaleTimeline(scaled, QSize(1920, 1080), QSize(3840, 2160));
        const Clip* st = TimelineOps::findClip(scaled, 1);
        CHECK(st && near(Keys::valueAt(*st, AnimParam::TitleOutlineWidth, 20), 28.0));
        CHECK(st && near(Keys::valueAt(*st, AnimParam::TitleBoxPad, 20), 80.0));
    }
}

void testCliAndHelp(const QString& tmpDir, const QString& gsPath)
{
    std::printf("6. CLI keyframe op, effects, help & rejections\n");
    const QString proj = tmpDir + "/cli.schneidi";
    runCli("new", {{"project", proj}});
    runCli("edit", {{"project", proj},
                    {"ops", QJsonArray{
                                QJsonObject{{"op", "append"}, {"media", gsPath}, {"duration", 50}},
                                QJsonObject{{"op", "title"}, {"text", "Border"}, {"at", 0}, {"duration", 50}},
                            }}});
    const QJsonObject info0 = runCli("info", {{"project", proj}});
    const int videoId = info0["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
    const int titleId = info0["timeline"]["tracks"][1]["clips"][0]["id"].toInt();
    CHECK(videoId > 0 && titleId > 0);

    // Apply keyframes to all 11 new params via CLI `keyframe` op
    const QJsonArray ops{
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{titleId}}, {"param", "title_outline_width"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 2}}, QJsonObject{{"at", 20}, {"value", 12}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{titleId}}, {"param", "title_outline_color"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", "#80ff0000"}}, QJsonObject{{"at", 20}, {"value", "#ff0000ff"}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{titleId}}, {"param", "title_box_padding"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 5}}, QJsonObject{{"at", 20}, {"value", 35}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{titleId}}, {"param", "title_box_color"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", "#40000000"}}, QJsonObject{{"at", 20}, {"value", "#ff00ff00"}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "fit_blur"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 10}}, QJsonObject{{"at", 20}, {"value", 80}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "fit_dim"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0}}, QJsonObject{{"at", 20}, {"value", 60}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "chromakey.distance"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0.1}}, QJsonObject{{"at", 20}, {"value", 0.5}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "chromakey.softness"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0.05}}, QJsonObject{{"at", 20}, {"value", 0.45}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "chromakey.spill"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0.2}}, QJsonObject{{"at", 20}, {"value", 0.9}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "chromakey.spill_range"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0.3}}, QJsonObject{{"at", 20}, {"value", 1.0}}}}},
        QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}}, {"param", "chromakey.spill_edge"},
                    {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 0.0}}, QJsonObject{{"at", 20}, {"value", 0.4}}}}},
    };
    runCli("edit", {{"project", proj}, {"ops", ops}});

    const QJsonObject info = runCli("info", {{"project", proj}});
    const QJsonObject vKeys = info["timeline"]["tracks"][0]["clips"][0]["keyframes"].toObject();
    const QJsonObject tKeys = info["timeline"]["tracks"][1]["clips"][0]["keyframes"].toObject();
    for (const char* k : {"title_outline_width", "title_outline_color", "title_box_padding", "title_box_color"})
        CHECK_EQ(tKeys[k].toArray().size(), 2);
    CHECK_EQ(tKeys["title_outline_color"][0]["value"].toString(), QString("#80ff0000"));
    CHECK_EQ(tKeys["title_box_color"][1]["value"].toString(), QString("#ff00ff00"));
    for (const char* k : {"fit_blur", "fit_dim", "chromakey.distance", "chromakey.softness", "chromakey.spill",
                          "chromakey.spill_range", "chromakey.spill_edge"})
        CHECK_EQ(vKeys[k].toArray().size(), 2);
    CHECK(near(vKeys["chromakey.distance"][1]["value"].toDouble(), 0.5));
    CHECK(near(vKeys["chromakey.spill_range"][0]["value"].toDouble(), 0.3));

    // `effects effect:'chromakey'` marks all 5 numeric params animatable, color static
    const QJsonObject fx = runCli("effects", {{"effect", "chromakey"}})["effects"][0].toObject();
    CHECK(fx["note"].toString().contains("keyframes"));
    const QJsonArray params = fx["params"].toArray();
    int animCount = 0;
    bool colorStatic = false;
    for (const QJsonValue& pv : params) {
        const QJsonObject po = pv.toObject();
        if (po["key"].toString() == "color") colorStatic = !po.contains("animatable");
        else if (po["animatable"].toBool()) ++animCount;
    }
    CHECK_EQ(animCount, 5);
    CHECK(colorStatic);

    // `help edit op:'keyframe'` documents the new params
    const QString kfDetails = runCli("help", {{"command", "edit"}, {"op", "keyframe"}})["commands"][0]["ops"][0]["details"].toString();
    for (const char* p : {"title_outline_width", "title_outline_color", "title_box_padding", "title_box_color",
                          "fit_blur", "fit_dim", "chromakey.distance", "chromakey.softness", "chromakey.spill",
                          "chromakey.spill_range", "chromakey.spill_edge"})
        CHECK(kfDetails.contains(p));

    // Unknown and non-animatable params still rejected
    CHECK(cliError("edit", {{"project", proj},
                            {"ops", QJsonArray{QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}},
                                                           {"param", "does_not_exist"}, {"at", 5}, {"value", 1}}}}})
              .startsWith("BAD_ARGUMENT"));
    CHECK(cliError("edit", {{"project", proj},
                            {"ops", QJsonArray{QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}},
                                                           {"param", "chromakey.nope"}, {"at", 5}, {"value", 0.5}}}}})
              .startsWith("BAD_ARGUMENT"));
    CHECK(cliError("edit", {{"project", proj},
                            {"ops", QJsonArray{QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{videoId}},
                                                           {"param", "chromakey.color"}, {"at", 5}, {"value", "#00ff00"}}}}})
              .startsWith("BAD_ARGUMENT"));
}

void testInspectorControls()
{
    std::printf("7. Inspector keyframe diamond controls (offscreen)\n");
    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    project.addMedia(MediaInfo{"/x/a.mp4", "a.mp4", 100, true, false, false});
    Timeline tl;
    tl.video.resize(1);
    Clip v;
    v.id = project.newClipId();
    v.mediaPath = "/x/a.mp4";
    v.out = 49;
    v.transform.fill = FitFill::Blur;
    Clip t;
    t.id = project.newClipId();
    t.kind = ClipKind::Title;
    t.start = 50;
    t.out = 49;
    tl.video[0].clips << v << t;
    project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, t.id + 1, 0});

    Inspector insp(&editor);
    insp.ensureAllPages();
    insp.resize(380, 1200);
    insp.show();

    auto findDiamondOnRow = [](ScrubField* edit) -> QToolButton* {
        if (!edit || !edit->parentWidget()) return nullptr;
        auto* grid = qobject_cast<QGridLayout*>(edit->parentWidget()->layout());
        if (!grid) return nullptr;
        for (int r = 0; r < grid->rowCount(); ++r) {
            QLayoutItem* item = grid->itemAtPosition(r, 1);
            if (!item || !item->layout()) continue;
            bool match = false;
            for (int i = 0; i < item->layout()->count(); ++i)
                if (item->layout()->itemAt(i)->widget() == edit) match = true;
            if (!match) continue;
            QLayoutItem* kItem = grid->itemAtPosition(r, 3);
            if (!kItem || !kItem->widget()) return nullptr;
            for (QToolButton* b : kItem->widget()->findChildren<QToolButton*>())
                if (b->text() == "◇" || b->text() == "◆") return b;
        }
        return nullptr;
    };

    auto findScrub = [&insp](const char* name) -> ScrubField* {
        return dynamic_cast<ScrubField*>(insp.findChild<QLineEdit*>(name));
    };

    // Select video clip: check fillBlur, fillDim & all 5 chromakey sliders + diamonds
    sel.set({v.id});
    insp.setPlayhead(10);
    QApplication::processEvents();
    for (const char* name : {"inspector_fillBlur", "inspector_fillDim", "inspector_keyTolerance",
                             "inspector_keySoftness", "inspector_keySpill", "inspector_keySpillRange",
                             "inspector_keySpillEdge"}) {
        auto* f = findScrub(name);
        CHECK(f != nullptr);
        QToolButton* diamond = findDiamondOnRow(f);
        CHECK(diamond != nullptr);
    }
    // Click keyTolerance diamond -> sets keyframe at 0.3 (30%), edit to 45 -> updates keyframe to 0.45
    auto* tolField = findScrub("inspector_keyTolerance");
    QToolButton* tolDiamond = findDiamondOnRow(tolField);
    if (CHECK(tolField && tolDiamond)) {
        CHECK(near(tolField->value(), 30.0));
        tolDiamond->click();
        QApplication::processEvents();
        const Clip* now = TimelineOps::findClip(project.timeline(), v.id);
        const AnimParam pDist = Keys::effectParam("chromakey", "distance");
        CHECK(now && Keys::animated(*now, pDist));
        CHECK(near(Keys::valueAt(*now, pDist, 10), 0.3));
        CHECK(tolDiamond->text() == "◆");
        tolField->onChange(45.0);
        QApplication::processEvents();
        now = TimelineOps::findClip(project.timeline(), v.id);
        CHECK(now && near(Keys::valueAt(*now, pDist, 10), 0.45));
        CHECK(near(tolField->value(), 45.0));
    }

    // Select title clip: check Umrandung (width + color) & Hintergrund (pad + color) diamonds
    sel.set({t.id});
    insp.setPlayhead(60);
    QApplication::processEvents();
    for (const char* name : {"inspector_titleOutline", "inspector_titleBoxPad"}) {
        auto* f = findScrub(name);
        CHECK(f != nullptr);
        QToolButton* diamond = findDiamondOnRow(f);
        if (CHECK(diamond != nullptr)) {
            diamond->click();
            QApplication::processEvents();
            CHECK(diamond->text() == "◆");
        }
    }
    const Clip* tc = TimelineOps::findClip(project.timeline(), t.id);
    CHECK(tc && tc->title.outlineOn && tc->title.boxOn);
    CHECK(tc && Keys::animated(*tc, AnimParam::TitleOutlineWidth) && Keys::animated(*tc, AnimParam::TitleBoxPad));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("keyframes-border-key");
    I18n::install("de");
    Theme::apply(app);
    std::setlocale(LC_NUMERIC, "C");

    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString gsPath = makeGreenScreenStill(tmp.filePath("gs.png"));
    const QString bluePath = makeSolidStill(tmp.filePath("blue.png"), QColor(20, 40, 230));
    const QString stripedPath = makeStripedStill(tmp.filePath("stripes.png"));

    testTitleBorderAndBackgroundCpu();
    testBlurFillKeyframes(stripedPath);
    testChromaKeyKeyframesCpu(gsPath, bluePath);
    testCpuVsGpu(gsPath, bluePath, stripedPath);
    testProjectRoundTrip(tmp.path());
    testCliAndHelp(tmp.path(), gsPath);
    testInspectorControls();
    return Check::result();
}
