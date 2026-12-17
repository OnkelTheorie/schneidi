// SPDX-License-Identifier: AGPL-3.0-only
// Compositing node `aura` (engine/picture/CompNodesStyle.cpp): a glow that hugs the outline of a cut-out (the
// "power-up" look of dance and anime edits), with a bright core at the edge and flames that rise and flicker.
// - disc: the glow has the aura color next to the edge, a near-white core right at it, fades out with distance and
//   ends within reach; the disc itself stays as it was (src over the aura)
// - flicker 0: the same picture at every time, round (left = right = top); flicker > 0: moves with time, the same
//   time gives the same picture, and the flames reach further up than down
// - output "aura": only the glow, transparent where the subject is; a Mask input works; strength 0 = input unchanged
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

// Sum of the glow's alpha along a ray from the disc edge outwards (dx, dy = direction)
long reach(const Buf& b, int cx, int cy, int r0, int dx, int dy, int len)
{
    long s = 0;
    for (int k = 0; k < len; ++k) {
        const int x = cx + dx * (r0 + k), y = cy + dy * (r0 + k);
        if (x < 0 || y < 0 || x >= b.w || y >= b.h) break;
        s += px(b, x, y)[3];
    }
    return s;
}

void testCalmDisc()
{
    const int w = 300, h = 300, cx = 150, cy = 150, R = 60;
    const QColor fill(30, 80, 220), orange(255, 120, 20);
    const Buf src = disc(Buf::Rgba, w, h, R, fill);
    Buf out;
    if (!CHECK(runNode("aura", {{"color", orange}, {"width", 40.0}, {"core", 3.0}, {"flicker", 0.0}}, {{"src", src}},
                       at(src), &out)))
        return;
    CHECK(out.kind == Buf::Rgba && out.w == w && out.h == h);
    // The subject stays as it was
    const uint8_t* c = px(out, cx, cy);
    CHECK(c[0] == fill.red() && c[1] == fill.green() && c[2] == fill.blue() && c[3] == 255);
    // Right at the edge: the bright core (near white), a little further: the aura color, strong
    const uint8_t* core = px(out, cx + R + 1, cy);
    CHECK(core[3] > 200);
    CHECK(core[1] > 200 && core[2] > 150); // white-ish: green and blue high although the aura is orange
    const uint8_t* glow = px(out, cx + R + 10, cy);
    CHECK(glow[3] > 90);
    CHECK(glow[0] > 200 && glow[2] < 120); // orange
    // Fades with distance, gone beyond the reach
    CHECK(px(out, cx + R + 25, cy)[3] < glow[3]);
    CHECK_EQ(int(px(out, cx + R + 70, cy)[3]), 0);
    CHECK_EQ(int(px(out, 2, 2)[3]), 0);
    // Calm (flicker 0): round, and the same at another time
    // (the disc's centre lies between pixels 149 and 150: going left or up, start one pixel earlier)
    const long right = reach(out, cx, cy, R + 2, 1, 0, 50), left = reach(out, cx - 1, cy, R + 2, -1, 0, 50);
    const long up = reach(out, cx, cy - 1, R + 2, 0, -1, 50);
    CHECK(std::abs(right - left) <= right / 20);
    CHECK(std::abs(right - up) <= right / 20);
    Buf later;
    CHECK(runNode("aura", {{"color", orange}, {"width", 40.0}, {"core", 3.0}, {"flicker", 0.0}}, {{"src", src}},
                  at(src, 37), &later));
    CHECK(same(out, later));
}

void testFlames()
{
    const int w = 300, h = 300, cx = 150, cy = 150, R = 60;
    const Buf src = disc(Buf::Rgba, w, h, R);
    const QVariantMap fire{{"color", QColor(255, 110, 10)}, {"width", 40.0}, {"flicker", 1.0}};
    Buf a, a2, b;
    CHECK(runNode("aura", fire, {{"src", src}}, at(src, 10), &a));
    CHECK(runNode("aura", fire, {{"src", src}}, at(src, 10), &a2));
    CHECK(runNode("aura", fire, {{"src", src}}, at(src, 16), &b));
    CHECK(same(a, a2));  // the same time: the same picture
    CHECK(!same(a, b));  // another time: the flames moved
    // Flames rise: more glow above the subject than below it (summed over a few frames)
    long up = 0, down = 0;
    for (int t = 0; t < 50; t += 7) {
        Buf f;
        if (!CHECK(runNode("aura", fire, {{"src", src}}, at(src, t), &f))) return;
        for (int dx = -20; dx <= 20; dx += 5) {
            up += reach(f, cx + dx, cy, R + 2, 0, -1, 80);
            down += reach(f, cx + dx, cy, R + 2, 0, 1, 80);
        }
    }
    CHECK(up > down * 13 / 10);
}

void testOutputsAndMask()
{
    const int w = 200, h = 160, R = 40;
    const Buf src = disc(Buf::Rgba, w, h, R);
    // Only the aura: the subject's place is transparent
    Buf only;
    if (CHECK(runNode("aura", {{"output", "aura"}, {"flicker", 0.0}}, {{"src", src}}, at(src), &only))) {
        CHECK_EQ(int(px(only, w / 2, h / 2)[3]), 0);
        CHECK(px(only, w / 2 + R + 4, h / 2)[3] > 60);
    }
    // A mask works as input (gives the aura, there is no picture to lay over it)
    const Buf mask = disc(Buf::Mask, w, h, R);
    Buf fromMask;
    if (CHECK(runNode("aura", {{"flicker", 0.0}}, {{"src", mask}}, at(mask), &fromMask))) {
        CHECK(fromMask.kind == Buf::Rgba);
        CHECK(px(fromMask, w / 2 + R + 4, h / 2)[3] > 60);
    }
    // Strength 0: the input unchanged
    Buf off;
    if (CHECK(runNode("aura", {{"strength", 0.0}}, {{"src", src}}, at(src), &off))) CHECK(same(off, src));
    // An empty picture: nothing, no crash
    const Buf empty(Buf::Rgba, w, h);
    Buf none;
    if (CHECK(runNode("aura", {}, {{"src", empty}}, at(empty), &none))) CHECK_EQ(int(px(none, 5, 5)[3]), 0);
}

// Review findings: a soft edge gets no seam, nothing is cut off at the edge of the computed area, small preview sizes
// still glow
void testEdgesAndScale()
{
    const int w = 260, h = 260, cx = 130, cy = 130, R = 50;
    // A cut-out with a soft (half transparent) rim: right outside the solid part the result is opaque, no see-through seam
    Buf soft(Buf::Rgba, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
            uint8_t* p = soft.data() + (size_t(y) * w + x) * 4;
            if (d <= R) p[0] = 30, p[1] = 80, p[2] = 220, p[3] = 255;
            else if (d <= R + 3) p[0] = 30, p[1] = 80, p[2] = 220, p[3] = 128;
        }
    Buf out;
    if (CHECK(runNode("aura", {{"flicker", 0.0}, {"core", 4.0}}, {{"src", soft}}, at(soft), &out)))
        for (int d = R + 1; d <= R + 2; ++d) CHECK(px(out, cx + d, cy)[3] >= 245);
    // Along a ray the glow fades smoothly to nothing - no step where the computed area ends (flames sideways, a big
    // core without a halo)
    const Buf src = disc(Buf::Rgba, w, h, R);
    for (const QVariantMap& v : {QVariantMap{{"width", 40.0}, {"flicker", 1.0}, {"size", 20.0}},
                                 QVariantMap{{"width", 0.0}, {"core", 25.0}, {"flicker", 0.0}}}) {
        Buf f;
        if (!CHECK(runNode("aura", v, {{"src", src}}, at(src, 3), &f))) continue;
        for (int dir : {1, -1}) {
            // the last pixel before the glow ends is faint, not a cut-off wall
            int k = R + 2;
            while (k < 128 && px(f, cx + dir * k, cy)[3]) ++k;
            CHECK(k < 128);
            CHECK(int(px(f, cx + dir * (k - 1), cy)[3]) < 25);
        }
    }
    // A quarter-size preview: still a glow (the blur must not fall away below its smallest step)
    const Buf small = disc(Buf::Rgba, 80, 80, 15);
    RunOptions o = at(small);
    o.scale = 0.25;
    Buf preview;
    if (CHECK(runNode("aura", {{"width", 16.0}, {"core", 0.0}, {"flicker", 0.0}}, {{"src", small}}, o, &preview)))
        CHECK(px(preview, 40 + 15 + 2, 40)[3] > 40);
}

void testTiming1080p()
{
    const Buf src = disc(Buf::Rgba, 1080, 1920, 300);
    Buf out;
    QElapsedTimer t;
    t.start();
    const int n = 5;
    for (int i = 0; i < n; ++i) runNode("aura", {{"width", 60.0}, {"flicker", 0.8}}, {{"src", src}}, at(src, i), &out);
    std::printf("  aura 1080x1920, width 60, flicker: %.1f ms per frame\n", double(t.elapsed()) / n);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testCalmDisc();
    testFlames();
    testOutputsAndMask();
    testEdgesAndScale();
    testTiming1080p();
    return Check::result();
}
