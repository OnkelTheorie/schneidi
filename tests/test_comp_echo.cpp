// SPDX-License-Identifier: AGPL-3.0-only
// Compositing node `echo` (engine/picture/CompNodesEcho.cpp) and reading an input at other times (NodeCtx::inputAt,
// Comp::Env::clipPictureAt / history in CompEval, the renderer's clip picture at another clip frame).
// - a moving disc: N copies at the right earlier positions with falling opacity, the current disc on top, unchanged
// - count 0 = the input unchanged; before the clip's start no copies; tint strongest on the oldest copy; shift per copy
// - preview scale 0.25 works (copies at the scaled places); the same time gives the same picture; a frame made with
//   the history of the frames before equals one made fresh (and the history spares the earlier pictures)
// - through the renderer: a moving shape title, export = preview for one frame, a fresh renderer = one that played
//   up to the frame; a video clip with speed 2 (copies k * delay of output time back = 2x the file frames) and at a
//   cut no copy from the clip before (the source has those frames, the clip does not)
// - 1080x1920 timing (printed)
#include "render_check.h"

#include "core/CompGraph.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/TimelineOps.h"
#include "engine/picture/CompEval.h"
#include "engine/FileStamp.h"
#include "engine/MemoryRelease.h"
#include "engine/ColorGrade.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/gpu/Gpu.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QDateTime>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <vector>

using namespace Picture::Comp;

namespace {

constexpr double kFps = 25;
// The disc's centre in project pixels at clip frame t (moves 12 px per frame to the right), radius 8
double discX(double t) { return 20 + 12 * t; }
constexpr double kDiscY = 48, kRadius = 8;
const QSize kSize(320, 96);

Buf discAt(QSize size, double scale, double t, const QColor& fill = Qt::white)
{
    Buf b(Buf::Rgba, size.width(), size.height());
    const double cx = discX(std::floor(t + 1e-6)) * scale, cy = kDiscY * scale, r = kRadius * scale;
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) {
            if (std::hypot(x + 0.5 - cx, y + 0.5 - cy) > r) continue;
            uint8_t* p = b.data() + (size_t(y) * b.w + x) * 4;
            p[0] = uint8_t(fill.red()), p[1] = uint8_t(fill.green()), p[2] = uint8_t(fill.blue()), p[3] = 255;
        }
    return b;
}

EffectInstance echoGraph(const QVariantMap& values)
{
    EffectInstance e;
    e.effectId = ::Comp::kEffectId;
    CompGraph g;
    g.nodes << CompNode{1, "clip", QPointF()} << CompNode{2, "echo", QPointF()};
    g.links << CompLink{1, 2, "src"};
    g.out = 2;
    ::Comp::setGraph(e, g);
    for (auto it = values.cbegin(); it != values.cend(); ++it) e.params.insert("n2." + it.key(), it.value());
    return e;
}

// Evaluates the graph at clip frame t with the moving disc as the clip's picture; *asked counts earlier pictures made
struct Runner {
    QSize size = kSize;
    double scale = 1;
    Cache* history = nullptr;
    int asked = 0;
    bool run(const EffectInstance& e, double t, Buf* out, Stats* stats = nullptr)
    {
        Env env;
        env.t = t;
        env.frameNo = int64_t(t);
        env.size = size;
        env.scale = scale;
        env.fps = kFps;
        const Buf now = discAt(size, scale, t);
        env.clipPicture = [&]() -> const Buf* { return &now; };
        env.clipPictureAt = [&](double when, Buf* pic) {
            if (when < 0) return false;
            ++asked;
            *pic = discAt(size, scale, when);
            return true;
        };
        env.history = history;
        if (history) env.historyKey = [] { return uint64_t(42); };
        return evaluate(e, env, nullptr, out, stats);
    }
};

const uint8_t* px(const Buf& b, int x, int y) { return b.data() + (size_t(y) * b.w + x) * 4; }
int alphaAt(const Buf& b, double x, double y) { return px(b, int(x), int(y))[3]; }

bool near(int v, int want, int tol, const char* what)
{
    if (std::abs(v - want) <= tol) return true;
    std::printf("       %s = %d, expected %d (+-%d)\n", what, v, want, tol);
    return false;
}

// ---- copies at the earlier places, opacity falling, the current disc on top ----
void testCopies()
{
    std::printf("copies\n");
    // delay 0.08 s = 2 frames at 25 fps: copies at t-2, t-4, t-6 (24 px apart: no overlap)
    const EffectInstance e = echoGraph({{"count", 3}, {"delay", 0.08}, {"opacity", 0.6}, {"falloff", 0.5}});
    Runner r;
    Buf out;
    if (!CHECK(r.run(e, 20, &out))) return;
    CHECK(out.w == kSize.width() && out.h == kSize.height());
    // The current disc as it was (white, opaque)
    const uint8_t* c = px(out, int(discX(20)), int(kDiscY));
    CHECK(c[0] == 255 && c[1] == 255 && c[2] == 255 && c[3] == 255);
    // Copies: 0.6, 0.3, 0.15 of the disc's alpha, white
    CHECK(near(alphaAt(out, discX(18), kDiscY), 153, 1, "copy 1 alpha"));
    CHECK(near(alphaAt(out, discX(16), kDiscY), 77, 1, "copy 2 alpha"));
    CHECK(near(alphaAt(out, discX(14), kDiscY), 38, 1, "copy 3 alpha"));
    CHECK(px(out, int(discX(18)), int(kDiscY))[0] == 255);
    // No fourth copy, nothing between the copies
    CHECK(alphaAt(out, discX(12), kDiscY) == 0);
    CHECK(alphaAt(out, (discX(18) + discX(20)) / 2, kDiscY) == 0);
    CHECK(r.asked == 3);
    // Output "echoes": the copies without the current disc
    Buf echoes;
    Runner r2;
    const EffectInstance only = echoGraph({{"count", 3}, {"delay", 0.08}, {"opacity", 0.6}, {"falloff", 0.5}, {"output", "echoes"}});
    if (CHECK(r2.run(only, 20, &echoes))) {
        CHECK(alphaAt(echoes, discX(20), kDiscY) == 0);
        CHECK(near(alphaAt(echoes, discX(18), kDiscY), 153, 1, "echoes: copy 1 alpha"));
    }
}

// ---- count 0 = the input unchanged; before the clip's start no copies ----
void testCountZeroAndStart()
{
    std::printf("count 0, clip start\n");
    Runner r;
    Buf out;
    if (CHECK(r.run(echoGraph({{"count", 0}}), 20, &out))) {
        CHECK(out.px == discAt(kSize, 1, 20).px);
        CHECK(r.asked == 0);
    }
    // t = 3, copies 2 frames apart: t-2 = 1 exists, t-4 and t-6 are before the start
    Runner s;
    const EffectInstance e = echoGraph({{"count", 3}, {"delay", 0.08}, {"opacity", 0.6}, {"falloff", 0.5}});
    if (CHECK(s.run(e, 3, &out))) {
        CHECK(near(alphaAt(out, discX(1), kDiscY), 153, 1, "copy at frame 1"));
        CHECK(alphaAt(out, discX(-1), kDiscY) == 0);
        CHECK(alphaAt(out, discX(-3), kDiscY) == 0);
        CHECK(s.asked == 1);
    }
    // At the very first frame: only the disc
    Runner f;
    if (CHECK(f.run(e, 0, &out))) CHECK(out.px == discAt(kSize, 1, 0).px);
    // A delay below a frame: still one frame per copy (never the same frame twice)
    Runner d;
    if (CHECK(d.run(echoGraph({{"count", 2}, {"delay", 0.01}, {"opacity", 1.0}, {"falloff", 1.0}}), 10, &out))) {
        CHECK(alphaAt(out, discX(9), kDiscY) == 255);
        CHECK(alphaAt(out, discX(8), kDiscY) == 255);
    }
}

// ---- tint: the oldest copy the most; add mode; shift per copy ----
void testTintModeShift()
{
    std::printf("tint, mode, shift\n");
    Runner r;
    Buf out;
    const EffectInstance e = echoGraph({{"count", 2},
                                        {"delay", 0.08},
                                        {"opacity", 1.0},
                                        {"falloff", 1.0},
                                        {"tint", QColor(255, 0, 0)},
                                        {"tint_amount", 1.0}});
    if (CHECK(r.run(e, 20, &out))) {
        const uint8_t* oldest = px(out, int(discX(16)), int(kDiscY));
        const uint8_t* newest = px(out, int(discX(18)), int(kDiscY));
        CHECK(oldest[0] == 255 && oldest[1] == 0 && oldest[2] == 0); // full tint
        CHECK(newest[0] == 255 && near(newest[1], 128, 1, "half tint green") && near(newest[2], 128, 1, "half tint blue"));
        CHECK(px(out, int(discX(20)), int(kDiscY))[1] == 255); // the current picture untinted
    }
    // A still disc, copies moved 30 px right per copy (project pixels)
    const EffectInstance shifted = echoGraph({{"count", 2}, {"delay", 0.04}, {"opacity", 1.0}, {"falloff", 0.5}, {"shift_x", 30.0}});
    Env env;
    env.t = 10;
    env.size = kSize;
    env.fps = kFps;
    const Buf still = discAt(kSize, 1, 0);
    env.clipPicture = [&]() -> const Buf* { return &still; };
    env.clipPictureAt = [&](double, Buf* pic) {
        *pic = still;
        return true;
    };
    if (CHECK(evaluate(shifted, env, nullptr, &out))) {
        CHECK(alphaAt(out, discX(0) + 30, kDiscY) == 255);
        CHECK(near(alphaAt(out, discX(0) + 60, kDiscY), 128, 1, "second shifted copy"));
    }
    // Add: two overlapping half-gray copies add up brighter than normal
    auto overlapping = [&](const char* mode) {
        Env v = env;
        const Buf gray = discAt(kSize, 1, 0, QColor(100, 100, 100));
        v.clipPicture = [&]() -> const Buf* { return &gray; };
        v.clipPictureAt = [&](double, Buf* pic) {
            *pic = gray;
            return true;
        };
        Buf o;
        evaluate(echoGraph({{"count", 2}, {"opacity", 1.0}, {"falloff", 1.0}, {"shift_x", 2.0}, {"mode", mode},
                            {"output", "echoes"}}),
                 v, nullptr, &o);
        return o.isNull() ? -1 : int(px(o, int(discX(0)) + 3, int(kDiscY))[0]);
    };
    const int normal = overlapping("normal"), add = overlapping("add"), screen = overlapping("screen");
    CHECK(normal == 100);
    CHECK(near(add, 200, 1, "add"));
    CHECK(screen > normal && screen < add);
}

// ---- preview scale 0.25 ----
void testPreviewScale()
{
    std::printf("preview scale\n");
    Runner r;
    r.size = QSize(80, 24);
    r.scale = 0.25;
    Buf out;
    const EffectInstance e = echoGraph({{"count", 2}, {"delay", 0.08}, {"opacity", 0.6}, {"falloff", 0.5}});
    if (!CHECK(r.run(e, 20, &out))) return;
    CHECK(out.w == 80 && out.h == 24);
    CHECK(alphaAt(out, discX(20) / 4, kDiscY / 4) == 255);
    CHECK(near(alphaAt(out, discX(18) / 4, kDiscY / 4), 153, 1, "preview copy 1"));
    CHECK(near(alphaAt(out, discX(16) / 4, kDiscY / 4), 77, 1, "preview copy 2"));
}

// ---- same time = same picture; history made by the frames before = a fresh frame ----
void testDeterministicAndHistory()
{
    std::printf("deterministic, history\n");
    const EffectInstance e = echoGraph({{"count", 4}, {"delay", 0.12}, {"opacity", 0.7}, {"falloff", 0.7},
                                        {"tint", QColor(0, 255, 200)}, {"tint_amount", 0.5}, {"mode", "screen"}});
    Runner a, b;
    Buf x, y;
    CHECK(a.run(e, 30, &x) && b.run(e, 30, &y) && x.px == y.px);
    // Played from frame 10 to 30 with a history: frame 30 the same as fresh, its earlier pictures all from the history
    Cache history(size_t(64) << 20);
    Runner played;
    played.history = &history;
    Buf last;
    for (int t = 10; t <= 30; ++t) {
        const int before = played.asked;
        if (!CHECK(played.run(e, t, &last))) return;
        if (t == 30) CHECK(played.asked == before); // copies at 27, 24, 21, 18: all made before
    }
    CHECK(last.px == x.px);
    CHECK(history.bytes() > 0);
}

// ---- through the renderer ----
const ProjectFormat kFormat{320, 180, {25, 1}};

// A white disc shape title (16 px) moving 6 px per frame from x = 40 (frame 0) to the right, at y = 90
Clip movingShape(int id, int start, int length)
{
    Clip c;
    c.id = id;
    c.kind = ClipKind::Title;
    c.title.kind = TitleKind::Shape;
    c.title.text.clear();
    c.title.color = QColor(255, 255, 255);
    c.title.shape.kind = ShapeKind::Ellipse;
    c.title.shape.width = c.title.shape.height = 16;
    c.start = start;
    c.out = length - 1;
    c.keys[AnimParam::TitlePosX] = {Keyframe{0, -120.0}, Keyframe{40, 120.0}};
    return c;
}

void withEcho(Clip& c, const QVariantMap& values)
{
    EffectRegistry::add(c, ::Comp::kEffectId);
    const EffectInstance g = echoGraph(values);
    *EffectRegistry::instance(c, ::Comp::kEffectId) = g;
}

QImage render(const Timeline& tl, int frame, Picture::Mode mode = Picture::Mode::Export)
{
    Picture::Options o;
    o.format = kFormat;
    o.mode = mode;
    Picture::Renderer r(tl, o);
    return r.render(frame).toImage();
}

int lum(const QImage& img, int x, int y) { return qGray(img.pixel(x, y)); }

void testRenderer()
{
    std::printf("renderer: moving shape title\n");
    Clip c = movingShape(1, 0, 40);
    withEcho(c, {{"count", 3}, {"delay", 0.12}, {"opacity", 0.6}, {"falloff", 0.5}});
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << c;
    const QImage img = render(tl, 20);
    if (!CHECK(!img.isNull())) return;
    // Frame 20: disc at x = 160; copies at frames 17, 14, 11 = x 142, 124, 106 (over black)
    CHECK(lum(img, 160, 90) > 245);
    CHECK(near(lum(img, 142, 90), 153, 4, "copy 1"));
    CHECK(near(lum(img, 124, 90), 77, 4, "copy 2"));
    CHECK(near(lum(img, 106, 90), 38, 4, "copy 3"));
    CHECK(lum(img, 88, 90) < 3);
    // Frame 4: one copy (frame 1), none before the start
    const QImage early = render(tl, 4);
    CHECK(lum(early, 64, 90) > 245 && near(lum(early, 46, 90), 153, 4, "early copy") && lum(early, 28, 90) < 3);
    // Export = preview for one frame
    const QImage preview = render(tl, 20, Picture::Mode::Preview);
    CHECK(!preview.isNull() && preview.convertToFormat(QImage::Format_RGBA8888) == img.convertToFormat(QImage::Format_RGBA8888));
    // One renderer that played frames 5..20 (history) = a fresh one
    {
        Picture::Options o;
        o.format = kFormat;
        o.mode = Picture::Mode::Export;
        Picture::Renderer r(tl, o);
        QImage played;
        for (int f = 5; f <= 20; ++f) played = r.render(f).toImage();
        CHECK(played.convertToFormat(QImage::Format_RGBA8888) == img.convertToFormat(QImage::Format_RGBA8888));
        // An edit (the disc red) is no old picture from the history
        Timeline red = tl;
        red.video[0].clips[0].title.color = QColor(255, 0, 0);
        Picture::Renderer r2(red, o);
        for (int f = 18; f <= 20; ++f) played = r2.render(f).toImage();
        CHECK(qGreen(played.pixel(142, 90)) < 5 && qRed(played.pixel(142, 90)) > 140);
    }
}

void testVideo(const QString& dir)
{
    if (!Check::haveFfmpeg()) {
        std::printf("renderer: video (skipped, no ffmpeg)\n");
        return;
    }
    std::printf("renderer: video, speed, cut\n");
    // A white 12 px box moving 4 px per file frame (left edge x = 4 n) on black, lossless
    const QString file = Check::makeMedia(
        dir + "/box.mkv", {"-f", "lavfi", "-i", "color=black:s=320x180:r=25:d=4", "-f", "lavfi", "-i",
                           "color=white:s=12x12:r=25:d=4", "-filter_complex", "[0][1]overlay=x='4*n':y=84:shortest=1",
                           "-c:v", "ffv1", "-pix_fmt", "yuv444p"});
    if (!CHECK(!file.isEmpty())) return;
    // Centre x of the box in file frame f (the decoder's frame f is the filter's n = f + 1: its first picture is n 1)
    auto box = [](int fileFrame) { return 4 * (fileFrame + 1) + 6; };
    // The video is opaque: copies added (black adds nothing), the echoes alone
    const QVariantMap values{{"count", 2}, {"delay", 0.12}, {"opacity", 1.0}, {"falloff", 1.0}, {"mode", "add"},
                             {"output", "echoes"}};
    Clip a;
    a.id = 1;
    a.mediaPath = file;
    a.out = 39;
    withEcho(a, values);
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << a;
    QImage img = render(tl, 20);
    if (!CHECK(!img.isNull())) return;
    if (!CHECK(lum(render([&] {
                              Timeline plain = tl;
                              plain.video[0].clips[0].effects.clear();
                              return plain;
                          }(),
                          20),
                   box(20), 90)
               > 240))
        return; // the box where the test expects it
    // Echoes only: copies of frames 17 and 14, not the current box
    CHECK(lum(img, box(17), 90) > 240 && lum(img, box(14), 90) > 240 && lum(img, box(20), 90) < 10);
    // Speed 2: clip frame t shows file frame 2t; copies 3 and 6 clip frames back = file frames 14 and 8 at t = 10
    Timeline fast = tl;
    fast.video[0].clips[0].speed = 2.0;
    fast.video[0].clips[0].out = 19;
    img = render(fast, 10);
    CHECK(lum(img, box(14), 90) > 240 && lum(img, box(8), 90) > 240 && lum(img, box(17), 90) < 10);
    // A cut at 20 (the right piece starts at file frame 20): at frame 22 no copy from the left piece
    Timeline cut = tl;
    Clip left = a, right = a;
    left.out = 19;
    right.id = 2;
    right.start = 20;
    right.in = 20;
    cut.video[0].clips = {left, right};
    img = render(cut, 22);
    CHECK(lum(img, box(19), 90) < 10 && lum(img, box(16), 90) < 10);
    // Frame 24 of the cut: one copy (clip frame 1 = file frame 21)
    img = render(cut, 24);
    CHECK(lum(img, box(21), 90) > 240 && lum(img, box(18), 90) < 10);
    // A dissolve at 20 over 12 frames (14..25): its second half shows the left piece past its last frame, from its handle.
    // Its copies go on with it - also those of moments after that last frame
    Timeline mix = cut;
    mix.video[0].clips[0].effects.clear(); // (which frames the dissolve shows)
    mix.video[0].clips[1].mediaPath = file;
    mix.video[0].clips[1].effects.clear();
    mix.video[0].clips[1].in = 60; // its own box far to the right
    mix.video[0].clips[1].out = 79;
    mix.video[0].clips[0].transOut = mix.video[0].clips[1].transIn = 12;
    const int leftNow = lum(render(mix, 23), box(23), 90);
    if (!CHECK(leftNow > 20 && leftNow < 240)) std::printf("       box of the left piece at 23: %d\n", leftNow);
    mix.video[0].clips[0].effects = left.effects;
    img = render(mix, 23); // copies of 20 (past the last frame, 19) and 17
    const int newest = lum(img, box(20), 90), older = lum(img, box(17), 90);
    if (!CHECK(older > 20 && std::abs(newest - older) < 8)) std::printf("       copies at 23: %d (frame 20), %d (frame 17)\n", newest, older);
    // Played through (history) = made fresh
    {
        Picture::Options o;
        o.format = kFormat;
        o.mode = Picture::Mode::Export;
        Picture::Renderer r(mix, o);
        QImage played;
        for (int f = 10; f <= 23; ++f) played = r.render(f).toImage();
        CHECK(played.convertToFormat(QImage::Format_RGBA8888) == img.convertToFormat(QImage::Format_RGBA8888));
    }
}


// ---- GPU path: a ranged node above the echo (out of its range now, inside it at the copies' times) ----
// clip(1); gradient(2) transparent at the top to red at the bottom; shadow(5) of it, white, 60 px up, range 0..1 s;
// echo(3) of the shadow, echoes only; merge(4) bg clip, fg echo. The merge goes on the card, the gradient, shadow and
// echo are evaluated on the CPU for it (a graph the card plans at frame t with the shadow out of its range)
void testGpuRanged(const QString& dir)
{
    std::printf("GPU path: ranged node above the echo\n");
    // A media clip (the card plans graphs of media clips, not of titles): a dark gray still
    QImage still(320, 180, QImage::Format_RGB32);
    still.fill(qRgb(20, 20, 20));
    const QString png = dir + "/still.png";
    if (!CHECK(still.save(png))) return;
    Clip c;
    c.id = 1;
    c.mediaPath = png;
    c.out = 39;
    EffectRegistry::add(c, ::Comp::kEffectId);
    EffectInstance& e = *EffectRegistry::instance(c, ::Comp::kEffectId);
    CompGraph g;
    g.nodes << CompNode{1, "clip", QPointF()} << CompNode{2, "gradient", QPointF()} << CompNode{3, "echo", QPointF()}
            << CompNode{4, "merge", QPointF()} << CompNode{5, "shadow", QPointF()};
    g.links << CompLink{2, 5, "src"} << CompLink{5, 3, "src"} << CompLink{1, 4, "bg"} << CompLink{3, 4, "fg"};
    g.out = 4;
    ::Comp::setGraph(e, g);
    e.params.insert("n2.c0", QColor::fromRgba(qRgba(255, 0, 0, 0)));
    e.params.insert("n2.c1", QColor(255, 0, 0));
    for (const auto& [k, v] : std::vector<std::pair<QString, QVariant>>{
             {"x", 0.0}, {"y", -60.0}, {"soft", 0.0}, {"color", QColor(255, 255, 255)}, {"opacity", 1.0},
             {"from", 0.0}, {"until", 1.0}})
        e.params.insert("n5." + k, v);
    for (const auto& [k, v] : std::vector<std::pair<QString, QVariant>>{
             {"count", 2}, {"delay", 0.12}, {"opacity", 1.0}, {"falloff", 1.0}, {"output", "echoes"}})
        e.params.insert("n3." + k, v);
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << c;
    // Frame 27 = 1.08 s: the shadow is out of its range, at its copies' times (frames 24, 21) inside it
    auto frameOf = [&](bool gpu, bool* onCard) {
        Picture::Options o;
        o.format = kFormat;
        o.mode = Picture::Mode::Export;
        o.gpu = gpu;
        Picture::Renderer r(tl, o);
        const Picture::Frame f = r.render(27);
        if (onCard) *onCard = f.gpu();
        return f.toImage();
    };
    const QImage cpu = frameOf(false, nullptr);
    // Near the top: the white shadow of the gradient 60 px lower (its copies), not the faint gradient alone
    const int shadowed = qBlue(cpu.pixel(10, 20));
    CHECK(shadowed > 60);
    if (!Picture::Gpu::Service::instance()) {
        std::printf("       (no graphics card: GPU half skipped)\n");
        return;
    }
    bool onCard = false;
    const QImage gpu = frameOf(true, &onCard);
    if (!onCard) std::printf("       (frame on the CPU)\n");
    if (!CHECK(std::abs(qBlue(gpu.pixel(10, 20)) - shadowed) <= 4))
        std::printf("       GPU %s, CPU %s\n", qPrintable(QColor(gpu.pixel(10, 20)).name()),
                    qPrintable(QColor(cpu.pixel(10, 20)).name()));
}

// ---- the history follows what the picture depends on: grade bypass, qualifier view, a LUT file overwritten ----
bool writeLut(const QString& path, bool toRed, int second)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    QByteArray d("LUT_3D_SIZE 2\n");
    for (int b = 0; b < 2; ++b)
        for (int g = 0; g < 2; ++g)
            for (int r = 0; r < 2; ++r)
                d += toRed ? QByteArray("1 0 0\n")
                           : QByteArray::number(r) + " " + QByteArray::number(g) + " " + QByteArray::number(b) + "\n";
    f.write(d);
    f.close();
    const QDateTime when = QDateTime::fromSecsSinceEpoch(1'700'000'000 + second);
    return f.open(QIODevice::ReadWrite) && f.setFileTime(when, QFileDevice::FileModificationTime);
}

void testHistoryKey(const QString& dir)
{
    std::printf("history: grade bypass, LUT overwritten\n");
    // A white disc graded green (red and blue gain 0)
    Clip c = movingShape(1, 0, 40);
    EffectRegistry::add(c, "grade");
    Keys::setStaticValue(c, AnimParam::GradeGainR, 0.0);
    Keys::setStaticValue(c, AnimParam::GradeGainB, 0.0);
    withEcho(c, {{"count", 2}, {"delay", 0.12}, {"opacity", 1.0}, {"falloff", 1.0}});
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << c;
    auto bypass = std::make_shared<std::atomic<bool>>(false);
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Preview;
    o.gpu = false;
    o.gradeBypass = bypass;
    {
        Picture::Renderer r(tl, o);
        QImage img;
        for (int f = 10; f <= 20; ++f) img = r.render(f).toImage();
        // graded: the copy at frame 17 (x 142) is green, not white
        const bool graded = qRed(img.pixel(142, 90)) < 40 && qGreen(img.pixel(142, 90)) > 200;
        if (!CHECK(graded)) std::printf("       graded copy %s\n", qPrintable(QColor(img.pixel(142, 90)).name()));
        bypass->store(true);
        img = r.render(21).toImage(); // copies at 18, 15: made graded before, now bypassed
        CHECK(qRed(img.pixel(148, 90)) > 240 && qBlue(img.pixel(148, 90)) > 240);
        CHECK(qRed(img.pixel(130, 90)) > 240 && qBlue(img.pixel(130, 90)) > 240);
    }
    // A LUT on the clip, overwritten under the same name
    FileStamp::setSettleMsForTest(50);
    const QString lut = dir + "/echo.cube";
    if (!CHECK(writeLut(lut, false, 0))) return;
    auto settle = [&] {
        FileStamp::now(lut);
        QThread::msleep(100);
        FileStamp::now(lut);
        ColorGrade::revalidateLuts();
    };
    settle();
    Clip l = movingShape(1, 0, 40);
    EffectRegistry::add(l, "grade");
    EffectRegistry::instance(l, "grade")->params["lut"] = lut;
    withEcho(l, {{"count", 2}, {"delay", 0.12}, {"opacity", 1.0}, {"falloff", 1.0}});
    Timeline lt = emptyTimeline();
    TimelineOps::ensureTracks(lt, TrackKind::Video, 1);
    lt.video[0].clips << l;
    o.gradeBypass.reset();
    Picture::Renderer r(lt, o);
    QImage img;
    for (int f = 10; f <= 20; ++f) img = r.render(f).toImage();
    CHECK(qBlue(img.pixel(142, 90)) > 240); // identity: white copies
    if (!CHECK(writeLut(lut, true, 10))) return;
    settle();
    img = r.render(21).toImage(); // copies at 18, 15 through the new LUT: red
    if (!CHECK(qRed(img.pixel(148, 90)) > 240 && qBlue(img.pixel(148, 90)) < 15))
        std::printf("       copy after the new LUT %s\n", qPrintable(QColor(img.pixel(148, 90)).name()));
    FileStamp::forget();
}

// ---- export renders frames on several threads at once: the same pictures as one after another ----
void testParallel(const QString& dir)
{
    if (!Check::haveFfmpeg()) return;
    std::printf("renderer: parallel frames = one after another\n");
    // Long GOP (key frame every 50): a decoder asked out of order has to seek
    const QString file = Check::makeMedia(
        dir + "/gop.mp4", {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=6", "-c:v", "mpeg4", "-q:v", "3", "-g", "50",
                           "-bf", "0"});
    if (!CHECK(!file.isEmpty())) return;
    Clip a;
    a.id = 1;
    a.mediaPath = file;
    a.out = 149;
    withEcho(a, {{"count", 4}, {"delay", 0.08}, {"opacity", 0.7}, {"falloff", 0.7}, {"mode", "screen"},
                 {"shift_x", 6.0}});
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << a;
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Export;
    o.gpu = false;
    const int from = 20, n = 60, threads = 4;
    std::vector<QImage> one(n), many(n);
    {
        Picture::Renderer r(tl, o);
        for (int i = 0; i < n; ++i) one[size_t(i)] = r.render(from + i).toImage();
    }
    o.parallelFrames = threads;
    {
        Picture::Renderer r(tl, o);
        std::atomic<int> next{0};
        std::vector<std::thread> pool;
        for (int k = 0; k < threads; ++k)
            pool.emplace_back([&] {
                for (int i; (i = next.fetch_add(1)) < n;) many[size_t(i)] = r.render(from + i).toImage();
            });
        for (std::thread& t : pool) t.join();
    }
    int differ = 0;
    for (int i = 0; i < n; ++i) differ += one[size_t(i)].isNull() || one[size_t(i)] != many[size_t(i)];
    if (!CHECK(differ == 0)) std::printf("       %d of %d frames differ\n", differ, n);
}

// ---- memory: trim keeps the history while the echo plays on, drops it without the echo or under pressure ----
void testHistoryTrim()
{
    std::printf("history: trim\n");
    Clip c = movingShape(1, 0, 40);
    withEcho(c, {{"count", 3}, {"delay", 0.12}});
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << c;
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Preview;
    o.gpu = false;
    Picture::Renderer r(tl, o);
    for (int f = 5; f <= 12; ++f) r.render(f);
    CHECK(r.stats().echoHistoryBytes > 0);
    r.trim(12);
    CHECK(r.stats().echoHistoryBytes > 0); // still playing: kept
    // The echo taken off the clip: its pictures go
    Timeline plain = tl;
    plain.video[0].clips[0].effects.clear();
    r.update(plain);
    r.trim(12);
    CHECK(r.stats().echoHistoryBytes == 0);
    // Back, played, then the system runs short of memory
    r.update(tl);
    for (int f = 5; f <= 12; ++f) r.render(f);
    CHECK(r.stats().echoHistoryBytes > 0);
    MemoryRelease::setPressureForTests(1);
    r.trim(12);
    MemoryRelease::setPressureForTests(-1);
    CHECK(r.stats().echoHistoryBytes == 0);
}

void testTiming()
{
    const QSize size(1080, 1920);
    std::map<int, Buf> pics;
    auto pic = [&](double t) -> const Buf& {
        auto it = pics.find(int(t));
        if (it == pics.end()) {
            Buf b(Buf::Rgba, size.width(), size.height());
            // a 500 px person-sized block moving 20 px per frame
            const int x0 = 100 + int(t) * 20;
            for (int y = 600; y < 1600; ++y)
                for (int x = x0; x < std::min(size.width(), x0 + 400); ++x) {
                    uint8_t* p = b.data() + (size_t(y) * b.w + x) * 4;
                    p[0] = 200, p[1] = 120, p[2] = 90, p[3] = 255;
                }
            it = pics.emplace(int(t), std::move(b)).first;
        }
        return it->second;
    };
    for (int t = 0; t <= 30; ++t) pic(t);
    const EffectInstance e = echoGraph({{"count", 3}, {"delay", 0.1}, {"tint_amount", 0.5}});
    Cache history(size_t(256) << 20);
    auto frame = [&](int t, bool withHistory) {
        Env env;
        env.t = t;
        env.size = size;
        env.fps = 30;
        env.clipPicture = [&]() -> const Buf* { return &pic(t); };
        env.clipPictureAt = [&](double when, Buf* out) {
            if (when < 0) return false;
            *out = pic(when);
            return true;
        };
        if (withHistory) {
            env.history = &history;
            env.historyKey = [] { return uint64_t(7); };
        }
        Buf out;
        evaluate(e, env, nullptr, &out);
    };
    for (int t = 0; t < 10; ++t) frame(t, true); // warm
    QElapsedTimer timer;
    timer.start();
    for (int t = 10; t < 30; ++t) frame(t, true);
    std::printf("  echo 1080x1920, count 3, playing (history): %.1f ms per frame\n", double(timer.elapsed()) / 20);
    timer.restart();
    for (int t = 10; t < 20; ++t) frame(t, false);
    std::printf("  echo 1080x1920, count 3, cold (earlier pictures made again): %.1f ms per frame\n",
                double(timer.elapsed()) / 10);
}

} // namespace

// ---- an adjustment clip has no pictures of other times: its echo never depends on which frames were made before ----
void testAdjustment()
{
    std::printf("renderer: echo on an adjustment clip\n");
    Clip adj;
    adj.id = 2;
    adj.kind = ClipKind::Adjustment;
    adj.out = 39;
    withEcho(adj, {{"count", 3}, {"delay", 0.12}, {"opacity", 0.6}, {"falloff", 0.5}, {"output", "echoes"}});
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 2);
    tl.video[0].clips << movingShape(1, 0, 40);
    tl.video[1].clips << adj;
    Picture::Options o;
    o.format = kFormat;
    o.gpu = false;
    for (const Picture::Mode mode : {Picture::Mode::Export, Picture::Mode::Preview}) {
        o.mode = mode;
        const QImage alone = Picture::Renderer(tl, o).render(20).toImage();
        Picture::Renderer r(tl, o);
        QImage played;
        for (int f = 0; f <= 20; ++f) played = r.render(f).toImage();
        CHECK(!alone.isNull() && played == alone);
        CHECK(r.stats().echoHistoryBytes == 0);
    }
    CHECK(::Comp::echoWithoutCopies(adj));
    Clip disc = movingShape(1, 0, 40);
    withEcho(disc, {{"count", 3}});
    CHECK(!::Comp::echoWithoutCopies(disc));
    // The echo of a picture the graph makes itself (here a text) does have copies
    CompGraph g;
    g.nodes << CompNode{1, "text", QPointF()} << CompNode{2, "echo", QPointF()};
    g.links << CompLink{1, 2, "src"};
    g.out = 2;
    ::Comp::setGraph(*EffectRegistry::instance(adj, ::Comp::kEffectId), g);
    CHECK(!::Comp::echoWithoutCopies(adj));
}

// ---- an export keeps the pictures as far back as the echo reaches (where there is memory), the preview 256 MB ----
void testHistorySize()
{
    std::printf("history: size in an export\n");
    Clip c = movingShape(1, 0, 60);
    withEcho(c, {{"count", 1}, {"delay", 1.6}}); // 40 frames of 8.3 MB
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    tl.video[0].clips << c;
    Picture::Options o;
    o.format = ProjectFormat{1920, 1080, {25, 1}};
    o.gpu = false;
    const auto kept = [&](bool file, const char* availableMb) {
        qputenv("SCHNEIDI_AVAILABLE_MB", availableMb);
        o.file = file;
        Picture::Renderer r(tl, o);
        for (int f = 0; f < 45; ++f) r.render(f);
        qunsetenv("SCHNEIDI_AVAILABLE_MB");
        return double(r.stats().echoHistoryBytes) / (1 << 20);
    };
    CHECK(kept(true, "4000") > 40 * 7.9);
    CHECK(kept(true, "600") <= 256);
    CHECK(kept(false, "4000") <= 256);
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("comp_echo");
    std::setlocale(LC_NUMERIC, "C");
    Check::initEngine();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testCopies();
    testCountZeroAndStart();
    testTintModeShift();
    testPreviewScale();
    testDeterministicAndHistory();
    testRenderer();
    testVideo(tmp.path());
    testGpuRanged(tmp.path());
    testHistoryKey(tmp.path());
    testParallel(tmp.path());
    testHistoryTrim();
    testAdjustment();
    testHistorySize();
    testTiming();
    return Check::result();
}
