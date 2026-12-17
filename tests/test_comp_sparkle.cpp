// SPDX-License-Identifier: AGPL-3.0-only
// Compositing node `sparkle` (engine/picture/CompNodesStyle.cpp): glowing dots and 4-pointed star twinkles around a
// cut-out (the sparkle look of dance edits), computed from the time alone (no state across frames).
// - deterministic: the same time and seed give the same picture, another time or seed another one
// - around outline: particles only near the shape's edge (nothing far outside, nothing deep inside with rise 0);
//   with rise they drift upwards, never far below the shape
// - output "sparkles": alpha only where particles are; the picture output is the input wherever there are none
// - a quarter-size preview still shows particles
// - a star is brighter at its centre than towards its tips, and its arms reach further than its diagonals
// - count 0 = input unchanged; a mask input works; an empty picture gives nothing (outline) or sparkles (frame)
// - review fixes: the picture's border is no outline (sizes not divisible by the grid), a tight src.area gives the
//   same sparkles, a small spread keeps the particle count, a shape moved by 4 px moves the sparkles only a little,
//   a higher count keeps every particle of the lower one in place
// - 1080p timing (printed)
#include "render_check.h"

#include "engine/picture/CompNodes.h"

#include <QElapsedTimer>

#include <cmath>
#include <cstdio>
#include <cstring>

using Picture::Comp::Buf;
using Picture::Comp::RunOptions;
using Picture::Comp::runNode;

namespace {

const uint8_t* px(const Buf& b, int x, int y) { return b.data() + (size_t(y) * b.w + x) * b.channels(); }

Buf disc(Buf::Kind kind, int w, int h, double r, const QColor& fill = QColor(30, 80, 220))
{
    Buf b(kind, w, h);
    const double cx = w / 2.0, cy = h / 2.0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            if (std::hypot(x + 0.5 - cx, y + 0.5 - cy) > r) continue;
            uint8_t* p = b.data() + (size_t(y) * w + x) * b.channels();
            if (kind == Buf::Mask) {
                p[0] = 255;
            } else {
                p[0] = uint8_t(fill.red()), p[1] = uint8_t(fill.green()), p[2] = uint8_t(fill.blue()), p[3] = 255;
            }
        }
    return b;
}

RunOptions at(const Buf& b, double t = 0)
{
    RunOptions o;
    o.size = QSize(b.w, b.h);
    o.t = t;
    o.fps = 25;
    return o;
}

bool same(const Buf& a, const Buf& b) { return a.px == b.px; }

int litPixels(const Buf& b)
{
    int n = 0;
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) n += px(b, x, y)[3] > 0;
    return n;
}

void testDeterministic()
{
    const Buf src = disc(Buf::Rgba, 300, 300, 70);
    Buf a, a2, b, s2;
    CHECK(runNode("sparkle", {}, {{"src", src}}, at(src, 10), &a));
    CHECK(runNode("sparkle", {}, {{"src", src}}, at(src, 10), &a2));
    CHECK(runNode("sparkle", {}, {{"src", src}}, at(src, 16), &b));
    CHECK(runNode("sparkle", {{"seed", 7.0}}, {{"src", src}}, at(src, 10), &s2));
    CHECK(a.kind == Buf::Rgba && a.w == 300 && a.h == 300);
    CHECK(same(a, a2)); // the same time: the same picture
    CHECK(!same(a, b)); // another time: the particles moved
    CHECK(!same(a, s2)); // another seed: other particles
    CHECK(!same(a, src)); // something was drawn
    // The subject's centre stays as it was (particles only near the edge)
    const uint8_t* c = px(a, 150, 150);
    CHECK(c[0] == 30 && c[1] == 80 && c[2] == 220 && c[3] == 255);
}

void testNearOutline()
{
    const int w = 400, h = 400, R = 60;
    const double cx = w / 2.0, cy = h / 2.0;
    const Buf src = disc(Buf::Rgba, w, h, R);
    // rise 0: every particle stays within spread + outward drift + star size of the edge, on both sides
    const double spread = 20, size = 5;
    const double reach = spread * 1.6 + size * 2.5 * 1.3 + 12; // spread, drift, a star's arm, the band's cells
    int lit = 0, farOut = 0, deepIn = 0;
    for (int t = 0; t < 60; t += 6) {
        Buf f;
        if (!CHECK(runNode("sparkle", {{"rise", 0.0}, {"spread", spread}, {"size", size}, {"output", "sparkles"}},
                           {{"src", src}}, at(src, t), &f)))
            return;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                if (!px(f, x, y)[3]) continue;
                ++lit;
                const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy) - R;
                farOut += d > reach;
                deepIn += d < -reach;
            }
    }
    CHECK(lit > 200);
    CHECK_EQ(farOut, 0);
    CHECK_EQ(deepIn, 0);
    // With rise: they drift up, so nothing far below the shape
    int below = 0, above = 0;
    for (int t = 0; t < 60; t += 6) {
        Buf f;
        if (!CHECK(runNode("sparkle", {{"rise", 80.0}, {"spread", spread}, {"size", size}, {"output", "sparkles"}},
                           {{"src", src}}, at(src, t), &f)))
            return;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                if (!px(f, x, y)[3]) continue;
                below += y > cy + R + reach;
                above += y < cy - R - reach;
            }
    }
    CHECK_EQ(below, 0);
    CHECK(above > 0);
    // around frame: anywhere in the picture, also far from the shape
    int farFrame = 0;
    for (int t = 0; t < 30; t += 6) {
        Buf f;
        if (!CHECK(runNode("sparkle", {{"around", "frame"}, {"output", "sparkles"}}, {{"src", src}}, at(src, t), &f)))
            return;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                farFrame += px(f, x, y)[3] && std::hypot(x + 0.5 - cx, y + 0.5 - cy) - R > reach;
    }
    CHECK(farFrame > 0);
    // around area: also deep inside the shape (rise 0)
    int inArea = 0;
    for (int t = 0; t < 60; t += 6) {
        Buf f;
        if (!CHECK(runNode("sparkle", {{"around", "area"}, {"rise", 0.0}, {"output", "sparkles"}}, {{"src", src}},
                           at(src, t), &f)))
            return;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                inArea += px(f, x, y)[3] && std::hypot(x + 0.5 - cx, y + 0.5 - cy) < R - reach * 0.5;
    }
    CHECK(inArea > 0);
}

void testOutputs()
{
    const int w = 260, h = 260;
    const Buf src = disc(Buf::Rgba, w, h, 60);
    for (int t : {3, 20, 41}) {
        Buf only, pic;
        if (!CHECK(runNode("sparkle", {{"output", "sparkles"}, {"rise", 0.0}}, {{"src", src}}, at(src, t), &only)))
            return;
        if (!CHECK(runNode("sparkle", {{"rise", 0.0}}, {{"src", src}}, at(src, t), &pic))) return;
        // Only the sparkles: transparent at the subject's centre and in most of the picture
        CHECK_EQ(int(px(only, w / 2, h / 2)[3]), 0);
        const int lit = litPixels(only);
        CHECK(lit > 0 && lit < w * h / 4);
        // The picture output is the input wherever there is no sparkle, and changed where there is a bright one
        int mismatch = 0, changed = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const uint8_t a = px(only, x, y)[3];
                if (!a) mismatch += std::memcmp(px(pic, x, y), px(src, x, y), 4) != 0;
                else if (a > 128) changed += std::memcmp(px(pic, x, y), px(src, x, y), 4) != 0;
            }
        CHECK_EQ(mismatch, 0);
        CHECK(changed > 0);
    }
    // A mask works as input (gives the sparkles alone)
    const Buf mask = disc(Buf::Mask, w, h, 60);
    Buf fromMask;
    if (CHECK(runNode("sparkle", {{"rise", 0.0}}, {{"src", mask}}, at(mask, 5), &fromMask))) {
        CHECK(fromMask.kind == Buf::Rgba);
        CHECK(litPixels(fromMask) > 0);
        CHECK_EQ(int(px(fromMask, w / 2, h / 2)[3]), 0);
    }
    // Count 0: the input unchanged
    Buf off;
    if (CHECK(runNode("sparkle", {{"count", 0.0}}, {{"src", src}}, at(src, 5), &off))) CHECK(same(off, src));
    // An empty picture: nothing around an outline that is not there, but sparkles over the whole frame
    const Buf empty(Buf::Rgba, w, h);
    Buf none, frame;
    if (CHECK(runNode("sparkle", {}, {{"src", empty}}, at(empty, 5), &none))) CHECK_EQ(litPixels(none), 0);
    if (CHECK(runNode("sparkle", {{"around", "frame"}}, {{"src", empty}}, at(empty, 5), &frame)))
        CHECK(litPixels(frame) > 0);
}

void testPreviewScale()
{
    const Buf small = disc(Buf::Rgba, 100, 100, 20);
    RunOptions o = at(small, 12);
    o.scale = 0.25;
    int lit = 0, maxA = 0;
    for (int t = 0; t < 40; t += 8) {
        o.t = t;
        Buf preview;
        if (!CHECK(runNode("sparkle", {{"output", "sparkles"}}, {{"src", small}}, o, &preview))) return;
        lit += litPixels(preview);
        for (int y = 0; y < preview.h; ++y)
            for (int x = 0; x < preview.w; ++x) maxA = std::max(maxA, int(px(preview, x, y)[3]));
    }
    CHECK(lit > 10);
    CHECK(maxA > 120);
}

void testStarShape()
{
    // One star at a time over an empty frame: find its centre (the brightest pixel), then compare
    const int w = 300, h = 300;
    const Buf empty(Buf::Rgba, w, h);
    int found = 0;
    for (int t = 0; t < 200 && found < 3; t += 3) {
        Buf f;
        if (!CHECK(runNode("sparkle", {{"around", "frame"}, {"count", 1.0}, {"life", 1.0}, {"star_share", 1.0},
                                       {"size", 8.0}, {"output", "sparkles"}},
                           {{"src", empty}}, at(empty, t), &f)))
            return;
        int bx = -1, by = -1, best = 0, lit = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int a = px(f, x, y)[3];
                lit += a > 0;
                if (a > best) best = a, bx = x, by = y;
            }
        // skip frames with two stars, a faint one or one too near the border
        // the centre: the middle of the brightest pixels (the brightest may be a small plateau)
        long sx = 0, sy = 0, n = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (px(f, x, y)[3] >= best - 1) sx += x, sy += y, ++n;
        bx = int(std::lround(double(sx) / n)), by = int(std::lround(double(sy) / n));
        if (best < 120 || bx < 40 || by < 40 || bx >= w - 40 || by >= h - 40 || lit > 900) continue;
        ++found;
        // arms are at least 0.55 * 2.5 * 8 = 11 px long
        const int c = px(f, bx, by)[3];
        CHECK(c > px(f, bx + 9, by)[3]);
        CHECK(c > px(f, bx - 9, by)[3]);
        CHECK(c > px(f, bx, by + 9)[3]);
        // a 4-pointed star: along an arm brighter than along the diagonal at the same distance
        CHECK(px(f, bx + 6, by)[3] > px(f, bx + 4, by + 4)[3]);
        CHECK(px(f, bx, by - 6)[3] > px(f, bx - 4, by - 4)[3]);
        // the centre is white-hot (the gold tint shows further out)
        CHECK(px(f, bx, by)[2] > 200);
    }
    CHECK(found >= 1);
}

long alphaSum(const Buf& b)
{
    long s = 0;
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) s += px(b, x, y)[3];
    return s;
}

void testBorderIsNoEdge()
{
    // Sizes that are not a multiple of any grid cell: the last column / row of cells reaches past the picture
    const int w = 203, h = 197;
    Buf full(Buf::Rgba, w, h);
    for (size_t i = 0; i < size_t(w) * h; ++i) full.data()[i * 4] = 200, full.data()[i * 4 + 3] = 255;
    // A wide block standing on the bottom edge (a dancer cut off by the frame)
    Buf standing(Buf::Rgba, w, h);
    for (int y = 80; y < h; ++y)
        for (int x = 20; x < 183; ++x) standing.data()[(size_t(y) * w + x) * 4 + 3] = 255;
    for (int t = 0; t < 60; t += 5) {
        for (double spread : {25.0, 28.0, 10.0}) {
            Buf f, g;
            const QVariantMap v{{"spread", spread}, {"rise", 0.0}, {"output", "sparkles"}};
            if (!CHECK(runNode("sparkle", v, {{"src", full}}, at(full, t), &f))) return;
            if (!CHECK_EQ(litPixels(f), 0)) std::printf("       full frame, spread %g, t %d\n", spread, t);
            if (!CHECK(runNode("sparkle", v, {{"src", standing}}, at(standing, t), &g))) return;
            int bottom = 0;
            for (int y = h - 12; y < h; ++y)
                for (int x = 90; x <= 112; ++x) bottom += px(g, x, y)[3] > 0;
            if (!CHECK_EQ(bottom, 0)) std::printf("       standing block, spread %g, t %d\n", spread, t);
        }
    }
}

void testTightArea()
{
    // A picture that says where its content is gives the same sparkles as one that does not
    Buf loose = disc(Buf::Rgba, 301, 299, 60);
    Buf tight = loose;
    tight.area = QRect(150 - 62, 149 - 62, 125, 125);
    for (int t : {4, 19, 33}) {
        Buf a, b;
        if (!CHECK(runNode("sparkle", {{"output", "sparkles"}}, {{"src", loose}}, at(loose, t), &a))) return;
        if (!CHECK(runNode("sparkle", {{"output", "sparkles"}}, {{"src", tight}}, at(tight, t), &b))) return;
        CHECK(same(a, b));
        CHECK(litPixels(a) > 0);
    }
}

void testSmallSpread()
{
    // About as many particles with spread 0 or 5 as with 25 (none dropped because the band is thin)
    const Buf src = disc(Buf::Rgba, 400, 400, 150);
    long sums[3] = {0, 0, 0};
    const double spreads[3] = {0, 5, 25};
    for (int i = 0; i < 3; ++i)
        for (int t = 0; t < 100; t += 4) {
            Buf f;
            if (!CHECK(runNode("sparkle", {{"spread", spreads[i]}, {"rise", 0.0}, {"output", "sparkles"}},
                               {{"src", src}}, at(src, t), &f)))
                return;
            sums[i] += alphaSum(f);
        }
    std::printf("  alpha sums spread 0 / 5 / 25: %ld / %ld / %ld\n", sums[0], sums[1], sums[2]);
    CHECK(sums[0] > sums[2] * 6 / 10 && sums[0] < sums[2] * 16 / 10);
    CHECK(sums[1] > sums[2] * 6 / 10 && sums[1] < sums[2] * 16 / 10);
}

// Share of the bright particle cores of `b` that have a bright pixel of `a` within `radius`
double matched(const Buf& a, const Buf& b, int radius)
{
    long cores = 0, found = 0;
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) {
            if (px(b, x, y)[3] < 160) continue;
            ++cores;
            bool hit = false;
            for (int dy = -radius; dy <= radius && !hit; ++dy)
                for (int dx = -radius; dx <= radius && !hit; ++dx) {
                    const int xx = x + dx, yy = y + dy;
                    hit = xx >= 0 && yy >= 0 && xx < a.w && yy < a.h && px(a, xx, yy)[3] >= 120;
                }
            found += hit;
        }
    return cores ? double(found) / cores : 1.0;
}

void testMovingShape()
{
    // A shape that moves by 4 px: every sparkle stays within a few pixels (no particle jumps across the figure)
    const int w = 360, h = 360;
    Buf a(Buf::Rgba, w, h), b(Buf::Rgba, w, h);
    // a body with an arm; in b the whole body moves right by 4 px and the arm lifts (the shape's box changes)
    auto body = [&](Buf& buf, int shift, int armTop) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool torso = std::hypot(x + 0.5 - 180 - shift, y + 0.5 - 200) < 80;
                const bool arm = x >= 240 + shift && x < 300 + shift && y >= armTop && y < 200;
                if (torso || arm) buf.data()[(size_t(y) * w + x) * 4 + 3] = 255;
            }
    };
    body(a, 0, 150);
    body(b, 4, 150);
    Buf c(Buf::Rgba, w, h);
    body(c, 0, 60); // only the arm lifts
    double worst = 1, worstArm = 1;
    for (int t : {7, 22, 38}) {
        Buf fa, fb, fc;
        const QVariantMap v{{"output", "sparkles"}, {"rise", 0.0}};
        if (!CHECK(runNode("sparkle", v, {{"src", a}}, at(a, t), &fa))) return;
        if (!CHECK(runNode("sparkle", v, {{"src", b}}, at(b, t), &fb))) return;
        if (!CHECK(runNode("sparkle", v, {{"src", c}}, at(c, t), &fc))) return;
        worst = std::min(worst, matched(fa, fb, 12));
        // Sparkles on the left side of the body (far from the arm) stay exactly where they were
        Buf leftA = fa, leftC = fc;
        for (Buf* l : {&leftA, &leftC})
            for (int y = 0; y < h; ++y)
                for (int x = 150; x < w; ++x) l->data()[(size_t(y) * w + x) * 4 + 3] = 0;
        worstArm = std::min(worstArm, matched(leftA, leftC, 3));
    }
    std::printf("  moved 4 px: %.2f of the sparkles within 12 px; arm lifted: %.2f of the left ones in place\n", worst,
                worstArm);
    CHECK(worst > 0.9);
    CHECK(worstArm > 0.9);
}

void testCountRamp()
{
    // More per second only adds particles: every one of count 40 stays where it was
    const Buf src = disc(Buf::Rgba, 300, 300, 70);
    for (int t : {6, 25, 47}) {
        Buf lo, hi;
        if (!CHECK(runNode("sparkle", {{"count", 40.0}, {"output", "sparkles"}}, {{"src", src}}, at(src, t), &lo)))
            return;
        if (!CHECK(runNode("sparkle", {{"count", 80.0}, {"output", "sparkles"}}, {{"src", src}}, at(src, t), &hi)))
            return;
        int lost = 0, more = 0;
        for (int y = 0; y < 300; ++y)
            for (int x = 0; x < 300; ++x) {
                const int l = px(lo, x, y)[3], m = px(hi, x, y)[3];
                lost += m + 2 < l;
                more += m > l + 2;
            }
        CHECK_EQ(lost, 0);
        CHECK(more > 0);
    }
}

void testTiming1080p()
{
    const Buf src = disc(Buf::Rgba, 1080, 1920, 300);
    Buf out;
    QElapsedTimer t;
    t.start();
    const int n = 10;
    for (int i = 0; i < n; ++i) runNode("sparkle", {}, {{"src", src}}, at(src, i * 3), &out);
    std::printf("  sparkle 1080x1920, defaults: %.1f ms per frame\n", double(t.elapsed()) / n);
    t.restart();
    for (int i = 0; i < n; ++i)
        runNode("sparkle", {{"count", 200.0}, {"size", 10.0}}, {{"src", src}}, at(src, i * 3), &out);
    std::printf("  sparkle 1080x1920, count 200, size 10: %.1f ms per frame\n", double(t.elapsed()) / n);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testDeterministic();
    testNearOutline();
    testOutputs();
    testPreviewScale();
    testStarShape();
    testBorderIsNoEdge();
    testTightArea();
    testSmallSpread();
    testMovingShape();
    testCountRamp();
    testTiming1080p();
    return Check::result();
}
