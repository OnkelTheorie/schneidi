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
#include "engine/picture/CompNodes.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QTemporaryDir>

#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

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
    testTiming();
    return Check::result();
}
