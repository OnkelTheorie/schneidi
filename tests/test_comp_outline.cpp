// SPDX-License-Identifier: AGPL-3.0-only
// Compositing nodes `outline` and `light_wrap` (engine/picture/CompNodesStyle.cpp):
// - outline on a synthetic disc: outside band pixels have the color at width +- 1 px (Euclidean circle),
//   inside / center variants, soft blur, scale, opacity 0 = input unchanged, odd size 333x197, Mask input
// - light_wrap: strength 0 = fg bit-identical, red bg makes fg's edge redder while center stays unchanged,
//   alpha channel bit-identical, normal and screen modes, GPU fallback
// - 1080p timing of outline (printed)
#include "render_check.h"

#include "core/CompGraph.h"
#include "engine/picture/CompEval.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/gpu/CompGpu.h"

#include <QElapsedTimer>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using Picture::Comp::Buf;
using Picture::Comp::RunOptions;
using Picture::Comp::runNode;

namespace {

void setPx(Buf& b, int x, int y, int r, int g, int bl, int a = 255)
{
    uint8_t* p = b.data() + (size_t(y) * b.w + x) * 4;
    p[0] = uint8_t(r), p[1] = uint8_t(g), p[2] = uint8_t(bl), p[3] = uint8_t(a);
}
const uint8_t* px(const Buf& b, int x, int y) { return b.data() + (size_t(y) * b.w + x) * b.channels(); }

RunOptions sized(const Buf& b, double scale = 1.0)
{
    RunOptions o;
    o.size = QSize(b.w, b.h);
    o.scale = scale;
    return o;
}

Buf discRgba(int w, int h, double r, const QColor& fill)
{
    Buf b(Buf::Rgba, w, h);
    const double cx = w / 2.0, cy = h / 2.0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (std::hypot(x + 0.5 - cx, y + 0.5 - cy) <= r)
                setPx(b, x, y, fill.red(), fill.green(), fill.blue(), 255);
    return b;
}

Buf discMask(int w, int h, double r)
{
    Buf b(Buf::Mask, w, h);
    const double cx = w / 2.0, cy = h / 2.0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (std::hypot(x + 0.5 - cx, y + 0.5 - cy) <= r) b.px[size_t(y) * w + x] = 255;
    return b;
}

bool nearColor(const uint8_t* p, const QColor& c, int minAlpha = 250)
{
    return std::abs(int(p[0]) - c.red()) <= 2 && std::abs(int(p[1]) - c.green()) <= 2
           && std::abs(int(p[2]) - c.blue()) <= 2 && p[3] >= minAlpha;
}

void testOutlineDisc()
{
    const int w = 240, h = 240;
    const int cx = w / 2, cy = h / 2;
    const double R = 50.0;
    const int bandW = 12;
    const QColor fill(30, 80, 220);
    const QColor green(20, 230, 40);
    const QColor yellow(250, 220, 30);
    const QColor magenta(240, 40, 200);
    const Buf src = discRgba(w, h, R, fill);

    // 1. Outside (default): band outside the disc has the outline color, exact width +- 1 px, disc untouched
    Buf out;
    if (!CHECK(runNode("outline", {{"width", double(bandW)}, {"color", green}}, {{"src", src}}, sized(src), &out)))
        return;
    CHECK(out.kind == Buf::Rgba && out.w == w && out.h == h);
    CHECK(nearColor(px(out, cx, cy), fill));          // center untouched
    CHECK(nearColor(px(out, cx + 45, cy), fill));     // inside near edge untouched
    CHECK(nearColor(px(out, cx + 52, cy), green));    // inside outside band
    CHECK(nearColor(px(out, cx + 60, cy), green));    // near outer border of band
    CHECK_EQ(int(px(out, cx + 64, cy)[3]), 0);        // outside band: transparent
    // Measure exact horizontal outer reach from the disc edge (cx + 50): must be width +- 1 px
    int lastOpaqueX = cx;
    for (int x = cx; x < w; ++x)
        if (px(out, x, cy)[3] >= 128) lastOpaqueX = x;
    const int measuredH = lastOpaqueX - (cx + int(R) - 1);
    CHECK(std::abs(measuredH - bandW) <= 1);
    // Exact Euclidean diagonal reach (45 deg): outer radius should be R + width +- 1 px (not a square!)
    int lastDiag = 0;
    for (int k = 0; k < 80; ++k)
        if (px(out, cx + k, cy + k)[3] >= 128) lastDiag = k;
    const double diagDist = std::hypot(double(lastDiag) + 0.5, double(lastDiag) + 0.5);
    CHECK(std::abs(diagDist - (R + bandW)) <= 1.5);

    // 2. Inside: band drawn inside the alpha edge over src, nothing outside the disc
    Buf inOut;
    if (CHECK(runNode("outline", {{"width", double(bandW)}, {"color", yellow}, {"position", "inside"}}, {{"src", src}},
                      sized(src), &inOut))) {
        CHECK(nearColor(px(inOut, cx, cy), fill));         // center untouched
        CHECK(nearColor(px(inOut, cx + 35, cy), fill));    // inside beyond band untouched
        CHECK(nearColor(px(inOut, cx + 42, cy), yellow));  // inside band
        CHECK(nearColor(px(inOut, cx + 49, cy), yellow));  // right at inner edge
        CHECK_EQ(int(px(inOut, cx + 51, cy)[3]), 0);       // outside disc stays transparent
    }

    // 3. Center: half width outside + half width inside
    Buf cenOut;
    if (CHECK(runNode("outline", {{"width", double(bandW)}, {"color", magenta}, {"position", "center"}}, {{"src", src}},
                      sized(src), &cenOut))) {
        CHECK(nearColor(px(cenOut, cx, cy), fill));         // center untouched
        CHECK(nearColor(px(cenOut, cx + 40, cy), fill));    // inside beyond half width untouched
        CHECK(nearColor(px(cenOut, cx + 46, cy), magenta)); // inner half of band
        CHECK(nearColor(px(cenOut, cx + 53, cy), magenta)); // outer half of band
        CHECK_EQ(int(px(cenOut, cx + 58, cy)[3]), 0);       // past half width outside: transparent
    }

    // 4. Soft blur: softens the outer edge beyond the hard band
    Buf softOut;
    if (CHECK(runNode("outline", {{"width", double(bandW)}, {"color", green}, {"soft", 8.0}}, {{"src", src}},
                      sized(src), &softOut))) {
        CHECK(nearColor(px(softOut, cx, cy), fill));
        int semi = 0;
        for (int x = cx + 55; x < cx + 75; ++x) {
            const int a = px(softOut, x, cy)[3];
            if (a > 0 && a < 255) ++semi;
        }
        CHECK(semi >= 3);
    }

    // 5. Scale: width 12 at scale 0.5 -> ~6 px band
    Buf halfOut;
    if (CHECK(runNode("outline", {{"width", double(bandW)}, {"color", green}}, {{"src", src}}, sized(src, 0.5),
                      &halfOut))) {
        CHECK(nearColor(px(halfOut, cx + 53, cy), green));
        CHECK_EQ(int(px(halfOut, cx + 59, cy)[3]), 0);
    }

    // 6. Opacity 0 and width 0 = input bit-identical
    Buf same;
    CHECK(runNode("outline", {{"width", 12.0}, {"opacity", 0.0}}, {{"src", src}}, sized(src), &same));
    CHECK(same.px == src.px);
    CHECK(runNode("outline", {{"width", 0.0}, {"opacity", 1.0}}, {{"src", src}}, sized(src), &same));
    CHECK(same.px == src.px);

    // 7. Missing input = nothing
    CHECK(!runNode("outline", {}, {}, sized(src), &out));
}

void testOutlineOddSizeAndMask()
{
    // Odd size not divisible by thread bands or column strips: 333 x 197
    const int w = 333, h = 197;
    const int cx = w / 2, cy = h / 2;
    const QColor fill(50, 120, 200);
    const QColor white(255, 255, 255);
    const Buf src = discRgba(w, h, 40.0, fill);
    Buf out;
    if (CHECK(runNode("outline", {{"width", 10.0}, {"color", white}, {"position", "outside"}}, {{"src", src}},
                      sized(src), &out))) {
        CHECK(nearColor(px(out, cx, cy), fill));
        CHECK(nearColor(px(out, cx + 45, cy), white));
        CHECK(nearColor(px(out, cx - 45, cy), white));
        CHECK_EQ(int(px(out, cx + 53, cy)[3]), 0);
        CHECK_EQ(int(px(out, 5, 5)[3]), 0);
    }
    if (CHECK(runNode("outline", {{"width", 10.0}, {"color", white}, {"position", "center"}}, {{"src", src}},
                      sized(src), &out))) {
        CHECK(nearColor(px(out, cx, cy), fill));
        CHECK(nearColor(px(out, cx + 42, cy), white));
        CHECK(nearColor(px(out, cx + 38, cy), white));
        CHECK_EQ(int(px(out, cx + 48, cy)[3]), 0);
    }

    // Mask input: outputs RGBA frame around the mask (interior transparent)
    const Buf mask = discMask(w, h, 40.0);
    const QColor red(240, 30, 30);
    Buf mOut;
    if (CHECK(runNode("outline", {{"width", 10.0}, {"color", red}, {"position", "outside"}}, {{"src", mask}},
                      sized(mask), &mOut))) {
        CHECK(mOut.kind == Buf::Rgba && mOut.w == w && mOut.h == h);
        CHECK_EQ(int(px(mOut, cx, cy)[3]), 0);          // interior of mask stays transparent
        CHECK(nearColor(px(mOut, cx + 45, cy), red));   // outside band has the color
        CHECK_EQ(int(px(mOut, cx + 53, cy)[3]), 0);     // outside the band is transparent
    }
    if (CHECK(runNode("outline", {{"width", 10.0}, {"color", red}, {"position", "inside"}}, {{"src", mask}},
                      sized(mask), &mOut))) {
        CHECK_EQ(int(px(mOut, cx, cy)[3]), 0);          // center transparent
        CHECK(nearColor(px(mOut, cx + 35, cy), red));   // inside band has the color
        CHECK_EQ(int(px(mOut, cx + 43, cy)[3]), 0);     // outside mask transparent
    }
    if (CHECK(runNode("outline", {{"width", 10.0}, {"color", red}, {"opacity", 0.0}}, {{"src", mask}}, sized(mask),
                      &mOut))) {
        bool allZero = true;
        for (uint8_t v : mOut.px)
            if (v != 0) {
                allZero = false;
                break;
            }
        CHECK(allZero);
    }
}

void testLightWrap()
{
    const int w = 320, h = 240;
    const int cx = w / 2, cy = h / 2;
    const double R = 60.0;
    const QColor fgGray(80, 80, 80);
    const Buf fg = discRgba(w, h, R, fgGray);
    Buf bg(Buf::Rgba, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) setPx(bg, x, y, 255, 20, 20, 255); // bright red background

    // 1. strength 0 = fg bit-identical
    Buf zeroOut;
    if (CHECK(runNode("light_wrap", {{"strength", 0.0}, {"width", 20.0}}, {{"fg", fg}, {"bg", bg}}, sized(fg),
                      &zeroOut))) {
        CHECK(zeroOut.px == fg.px);
    }

    // Missing bg = fg bit-identical; missing fg = nothing
    Buf noBg;
    CHECK(runNode("light_wrap", {{"strength", 0.8}}, {{"fg", fg}}, sized(fg), &noBg));
    CHECK(noBg.px == fg.px);
    CHECK(!runNode("light_wrap", {{"strength", 0.8}}, {{"bg", bg}}, sized(fg), &noBg));

    // 2. Screen mode (default): edge pixels of fg get redder, center does not change, alpha bit-identical
    Buf scrOut;
    if (CHECK(runNode("light_wrap", {{"width", 20.0}, {"strength", 0.8}, {"mode", "screen"}}, {{"fg", fg}, {"bg", bg}},
                      sized(fg), &scrOut))) {
        bool alphaSame = true;
        for (size_t i = 3; i < scrOut.px.size() && alphaSame; i += 4) alphaSame = scrOut.px[i] == fg.px[i];
        CHECK(alphaSame);
        const uint8_t* edge = px(scrOut, cx + 58, cy);
        const uint8_t* center = px(scrOut, cx, cy);
        CHECK(edge[0] > fgGray.red() + 30);      // edge got much redder
        CHECK(edge[0] > edge[1] + 25);           // red dominates green at the edge
        CHECK_EQ(int(center[0]), fgGray.red());  // center unchanged
        CHECK_EQ(int(center[1]), fgGray.green());
        CHECK_EQ(int(center[2]), fgGray.blue());
        CHECK_EQ(int(px(scrOut, 10, 10)[3]), 0); // outside fg stays transparent
    }

    // 3. Normal mode: mixes fg toward red bg at the edge, center unchanged, alpha unchanged
    Buf normOut;
    if (CHECK(runNode("light_wrap", {{"width", 20.0}, {"strength", 0.8}, {"mode", "normal"}}, {{"fg", fg}, {"bg", bg}},
                      sized(fg), &normOut))) {
        bool alphaSame = true;
        for (size_t i = 3; i < normOut.px.size() && alphaSame; i += 4) alphaSame = normOut.px[i] == fg.px[i];
        CHECK(alphaSame);
        const uint8_t* edge = px(normOut, cx + 58, cy);
        const uint8_t* center = px(normOut, cx, cy);
        CHECK(edge[0] > fgGray.red() + 30);
        CHECK(edge[1] < fgGray.green());         // normal mix pulls green toward bg's 20
        CHECK_EQ(int(center[0]), fgGray.red());
        CHECK_EQ(int(center[1]), fgGray.green());
        CHECK_EQ(int(center[2]), fgGray.blue());
    }
}

void testGpuFallback()
{
    const Buf src = discRgba(160, 90, 25.0, QColor(100, 100, 100));
    Picture::Comp::Env env;
    env.size = QSize(src.w, src.h);
    env.clipPicture = [&src]() { return &src; };

    auto make = [](const QString& type, bool twoInputs) {
        EffectInstance e;
        e.effectId = ::Comp::kEffectId;
        CompGraph g;
        g.nodes << CompNode{1, "clip", {}} << CompNode{2, "transform", {}} << CompNode{3, type, {}};
        if (twoInputs) {
            g.nodes << CompNode{4, "color", {}};
            g.links << CompLink{1, 2, "src"} << CompLink{2, 3, "fg"} << CompLink{4, 3, "bg"};
        } else {
            g.links << CompLink{1, 2, "src"} << CompLink{2, 3, "src"};
        }
        g.out = 3;
        QString err;
        CHECK(g.validate(Picture::Comp::kindInfo, &err));
        ::Comp::setGraph(e, g);
        return e;
    };

    QString why;
    CHECK(Picture::Gpu::planComp(make("outline", false), env, nullptr, &why) == nullptr);
    CHECK(why.contains("outline"));
    why.clear();
    CHECK(Picture::Gpu::planComp(make("light_wrap", true), env, nullptr, &why) == nullptr);
    CHECK(why.contains("light_wrap"));
}

void testTiming1080p()
{
    const Buf src = discRgba(1920, 1080, 320.0, QColor(80, 130, 210));
    Buf bg(Buf::Rgba, 1920, 1080);
    for (size_t i = 0; i < bg.px.size(); i += 4) {
        bg.px[i] = 240;
        bg.px[i + 1] = 80;
        bg.px[i + 2] = 40;
        bg.px[i + 3] = 255;
    }

    const auto ms = [&](const char* kind, const QVariantMap& v, const QHash<QString, Buf>& in) {
        Buf out;
        runNode(kind, v, in, sized(src), &out); // warm up thread_local buffers and thread pool
        QElapsedTimer t;
        t.start();
        constexpr int n = 10;
        for (int i = 0; i < n; ++i) runNode(kind, v, in, sized(src), &out);
        return t.nsecsElapsed() / 1e6 / n;
    };

    const QHash<QString, Buf> inSrc{{"src", src}};
    const QHash<QString, Buf> inWrap{{"fg", src}, {"bg", bg}};
    std::printf("1080p ms/frame (incl. runner buffer alloc):\n");
    std::printf("  outline outside (w=12)        %6.2f\n", ms("outline", {{"width", 12.0}}, inSrc));
    std::printf("  outline outside (w=12,soft=6) %6.2f\n", ms("outline", {{"width", 12.0}, {"soft", 6.0}}, inSrc));
    std::printf("  outline inside  (w=12)        %6.2f\n",
                ms("outline", {{"width", 12.0}, {"position", "inside"}}, inSrc));
    std::printf("  outline center  (w=12)        %6.2f\n",
                ms("outline", {{"width", 12.0}, {"position", "center"}}, inSrc));
    std::printf("  light_wrap      (w=20)        %6.2f\n", ms("light_wrap", {{"width", 20.0}}, inWrap));
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testOutlineDisc();
    testOutlineOddSizeAndMask();
    testLightWrap();
    testGpuFallback();
    testTiming1080p();
    return Check::result();
}
