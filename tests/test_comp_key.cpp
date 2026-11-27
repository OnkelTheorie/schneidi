// SPDX-License-Identifier: AGPL-3.0-only
// Keyer nodes of the compositing graph (0.19, engine/picture/CompNodesKey.cpp), through the single-node runner:
// - key chroma on a synthetic figure on green (also shaded green): background alpha 0, figure 255 and unchanged,
//   a soft edge in between, no green fringe left; bit-identical to the effect "chromakey" with the same values (1080p,
//   so the node's bands of rows on several threads are covered)
// - key luma on a gray ramp: exactly at the thresholds (hard), the soft ramp, invert
// - matte_tune: grow/shrink by N pixels (measured, also scaled), holes closed by clip white, haze cleared by clip
//   black, softened edge, despill takes out the fringe a key without spill left, a mask stays a mask, defaults change
//   nothing
// - speed: ms per 1080p frame (printed)
#include "render_check.h"

#include "core/CompGraph.h"
#include "core/EffectRegistry.h"
#include "engine/VideoEffects.h"
#include "engine/picture/CompEval.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/gpu/CompGpu.h"

#include <QElapsedTimer>
#include <algorithm>
#include <cmath>
#include <cstring>

using Picture::Comp::Buf;
using Picture::Comp::RunOptions;
using Picture::Comp::runNode;

namespace {

const QColor kSkin(224, 172, 140);
const QColor kScreen(40, 230, 50); // the green screen; in shade 63 % of it

void setPx(Buf& b, int x, int y, int r, int g, int bl, int a = 255)
{
    uint8_t* p = b.data() + (size_t(y) * b.w + x) * 4;
    p[0] = uint8_t(r), p[1] = uint8_t(g), p[2] = uint8_t(bl), p[3] = uint8_t(a);
}
const uint8_t* px(const Buf& b, int x, int y) { return b.data() + (size_t(y) * b.w + x) * b.channels(); }

// A disc of skin (radius r) in the middle of a green screen, its edge blended into the green over `edge` pixels
// (the green spill a real edge has); the left quarter of the green in shade
Buf figureOnGreen(int w, int h, double r, double edge)
{
    Buf b(Buf::Rgba, w, h);
    const double cx = w / 2.0, cy = h / 2.0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const bool shade = x < w / 4;
            const int rr = shade ? 25 : 40, gr = shade ? 145 : 230, br = shade ? 32 : 50;
            const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
            const double f = std::clamp((r - d) / edge, 0.0, 1.0); // 1 = figure
            setPx(b, x, y, int(std::lround(rr + (kSkin.red() - rr) * f)), int(std::lround(gr + (kSkin.green() - gr) * f)),
                  int(std::lround(br + (kSkin.blue() - br) * f)));
        }
    return b;
}

RunOptions sized(const Buf& b, double scale = 1)
{
    RunOptions o;
    o.size = QSize(b.w, b.h);
    o.scale = scale;
    return o;
}

void testChroma()
{
    const Buf src = figureOnGreen(320, 180, 50, 8);
    Buf out;
    if (!CHECK(runNode("key", {{"color", kScreen}}, {{"src", src}}, sized(src), &out))) return;
    CHECK(out.kind == Buf::Rgba && out.w == 320 && out.h == 180);
    CHECK_EQ(int(px(out, 5, 5)[3]), 0);     // green
    CHECK_EQ(int(px(out, 300, 170)[3]), 0); // green
    CHECK_EQ(int(px(out, 10, 90)[3]), 0);   // shaded green
    const uint8_t* c = px(out, 160, 90);    // figure: opaque, color kept
    CHECK_EQ(int(c[3]), 255);
    CHECK(std::abs(c[0] - kSkin.red()) <= 2 && std::abs(c[1] - kSkin.green()) <= 2 && std::abs(c[2] - kSkin.blue()) <= 2);
    // Soft edge: alpha between 0 and 255 somewhere along the radius, rising inward; no green fringe there
    int soft = 0, fringe = 0, lastA = 0;
    bool monotone = true;
    for (int x = 160 + 60; x >= 160 + 40; --x) {
        const uint8_t* p = px(out, x, 90);
        if (p[3] > 0 && p[3] < 255) ++soft;
        if (p[3] > 8 && p[1] > std::max(p[0], p[2]) + 6) ++fringe;
        if (p[3] + 1 < lastA) monotone = false;
        lastA = p[3];
    }
    CHECK(soft >= 2);
    CHECK(monotone);
    CHECK_EQ(fringe, 0);
    // Inverted: the green solid, the figure transparent (a mask of the key color, e.g. to blur only the screen)
    Buf inv;
    if (CHECK(runNode("key", {{"color", kScreen}, {"invert", true}}, {{"src", src}}, sized(src), &inv))) {
        CHECK_EQ(int(px(inv, 5, 5)[3]), 255);
        CHECK_EQ(int(px(inv, 160, 90)[3]), 0);
        for (int x = 160 + 60; x >= 160 + 40; --x) CHECK_EQ(int(px(inv, x, 90)[3]), 255 - int(px(out, x, 90)[3]));
    }
    // No key node input = nothing
    CHECK(!runNode("key", {}, {}, sized(src), &out));
}

// The node and the effect "chromakey" with the same values: the same bytes
void testChromaEqualsEffect()
{
    const Buf src = figureOnGreen(1920, 1080, 300, 12);
    const QVariantMap values{{"color", QColor(30, 220, 60)}, {"tolerance", 0.27}, {"softness", 0.31}, {"spill", 0.7},
                             {"spill_range", 0.45}};
    Buf node;
    if (!CHECK(runNode("key", values, {{"src", src}}, sized(src), &node))) return;
    std::vector<uint8_t> fx = src.px;
    VideoEffects::Params p;
    p.has = [](const char*) { return true; };
    p.num = [&](const char* k) {
        const QString key = QString::fromLatin1(k);
        return key == "1" ? 0.27 : key == "softness" ? 0.31 : key == "spill_range" ? 0.45 : 0.7;
    };
    p.color = [](const char*) { return QColor(30, 220, 60); };
    p.text = [](const char*) { return QString(); };
    CHECK(VideoEffects::apply("chromakey", fx.data(), 1920, 1080, p, 0));
    CHECK(node.px == fx);
    // Also when only the content rectangle of the input is worked on (outside it is transparent anyway)
    Buf framed = src;
    for (int y = 0; y < framed.h; ++y)
        for (int x = 0; x < framed.w; ++x)
            if (y < 100 || y >= 900) framed.data()[(size_t(y) * framed.w + x) * 4 + 3] = 0;
    framed.area = QRect(0, 100, 1920, 800);
    Buf nodeFramed;
    CHECK(runNode("key", values, {{"src", framed}}, sized(framed), &nodeFramed));
    CHECK(nodeFramed.area == framed.area);
    std::vector<uint8_t> fxFramed = framed.px;
    VideoEffects::apply("chromakey", fxFramed.data(), 1920, 1080, p, 0);
    bool same = true;
    for (int y = 100; y < 900 && same; ++y)
        same = std::memcmp(nodeFramed.data() + size_t(y) * 1920 * 4, fxFramed.data() + size_t(y) * 1920 * 4, 1920 * 4) == 0;
    CHECK(same);

    // Spill range: a greenish color well away from the key (an olive poster, distance ~0.5) loses its green with the
    // default range 1, keeps it with a short one; a fringe right at the soft edge is cleaned with both
    const QColor keyColor(6, 120, 54);
    const auto keyed = [&](QColor c, double range) {
        uint8_t px[4] = {uint8_t(c.red()), uint8_t(c.green()), uint8_t(c.blue()), 255};
        VideoEffects::KeyParams kp;
        kp.color = keyColor;
        kp.tolerance = 0.3;
        kp.softness = 0.1;
        kp.spill = 1;
        kp.spillRange = range;
        VideoEffects::key(px, 1, 1, kp);
        return QColor(px[0], px[1], px[2]);
    };
    const QColor poster(96, 128, 72);
    CHECK(keyed(poster, 1.0) != poster);
    CHECK_EQ(keyed(poster, 0.1), poster);
    const QColor fringe(70, 120, 80);
    CHECK(keyed(fringe, 0.1).green() < fringe.green());
}

// A ramp 0..255 from left to right (gray level = x)
Buf grayRamp()
{
    Buf b(Buf::Rgba, 256, 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 256; ++x) setPx(b, x, y, x, x, x);
    return b;
}

void testLuma()
{
    const Buf ramp = grayRamp();
    Buf out;
    QVariantMap v{{"mode", "luma"}, {"low", 0.4}, {"high", 0.8}, {"soft", 0.0}};
    if (!CHECK(runNode("key", v, {{"src", ramp}}, sized(ramp), &out))) return;
    // 0.4 * 255 = 102, 0.8 * 255 = 204: inside from 102 to 204, hard outside
    CHECK_EQ(int(px(out, 101, 1)[3]), 0);
    CHECK_EQ(int(px(out, 102, 1)[3]), 255);
    CHECK_EQ(int(px(out, 204, 1)[3]), 255);
    CHECK_EQ(int(px(out, 205, 1)[3]), 0);
    CHECK_EQ(int(px(out, 0, 0)[3]), 0);
    CHECK_EQ(int(px(out, 255, 0)[3]), 0);
    CHECK(px(out, 150, 2)[0] == 150 && px(out, 150, 2)[1] == 150); // color kept
    // Soft ramp of 0.1 below low: half way (0.35 = level 89.25) about half transparent, rising
    v["soft"] = 0.1;
    CHECK(runNode("key", v, {{"src", ramp}}, sized(ramp), &out));
    CHECK(std::abs(int(px(out, 89, 0)[3]) - 128) <= 8);
    CHECK_EQ(int(px(out, 76, 0)[3]), 0);  // below low - soft (76.5)
    CHECK_EQ(int(px(out, 102, 0)[3]), 255);
    CHECK(px(out, 95, 0)[3] > px(out, 85, 0)[3]);
    CHECK(std::abs(int(px(out, 217, 0)[3]) - 128) <= 8); // above high: 0.85 = level 216.75
    // Invert: the range becomes transparent
    v["soft"] = 0.0;
    v["invert"] = true;
    CHECK(runNode("key", v, {{"src", ramp}}, sized(ramp), &out));
    CHECK_EQ(int(px(out, 101, 1)[3]), 255);
    CHECK_EQ(int(px(out, 150, 1)[3]), 0);
    CHECK_EQ(int(px(out, 205, 1)[3]), 255);
}

void testKeyMask()
{
    const auto* keyKind = Picture::Comp::find("key");
    if (!CHECK(keyKind)) return;
    CHECK_EQ(keyKind->inputs, QStringList({"src", "mask"}));

    // Green screen with a skin disc in the middle and a greenish stripe across the bottom (affected by spill removal)
    const int w = 320, h = 180;
    Buf src = figureOnGreen(w, h, 50, 8);
    const QColor greenish(96, 128, 72);
    for (int y = h - 20; y < h; ++y)
        for (int x = 0; x < w; ++x) setPx(src, x, y, greenish.red(), greenish.green(), greenish.blue(), 255);

    const QVariantMap chromaVals{{"color", kScreen}, {"tolerance", 0.3}, {"softness", 0.2}, {"spill", 1.0}, {"spill_range", 1.0}};
    Buf unmasked;
    if (!CHECK(runNode("key", chromaVals, {{"src", src}}, sized(src), &unmasked))) return;
    // Sanity: the greenish stripe really changes under unmasked spill removal
    CHECK(px(unmasked, 20, h - 10)[1] < greenish.green());

    // Full-white mask == unmasked bit-identical; full-black mask == src bit-identical
    Buf whiteMask(Buf::Mask, w, h);
    std::fill(whiteMask.px.begin(), whiteMask.px.end(), uint8_t(255));
    Buf blackMask(Buf::Mask, w, h);
    Buf out;
    CHECK(runNode("key", chromaVals, {{"src", src}, {"mask", whiteMask}}, sized(src), &out));
    CHECK(out.px == unmasked.px);
    CHECK(runNode("key", chromaVals, {{"src", src}, {"mask", blackMask}}, sized(src), &out));
    CHECK(out.px == src.px);

    // Mask: left (x < 120) = 255 (inside), middle (120..200) = linear soft ramp 255..0, right (x >= 200) = 0 (outside)
    Buf softMask(Buf::Mask, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t v = 0;
            if (x <= 120) v = 255;
            else if (x < 200) v = uint8_t(std::lround(255.0 * (200 - x) / 80.0));
            softMask.px[size_t(y) * w + x] = v;
        }

    if (!CHECK(runNode("key", chromaVals, {{"src", src}, {"mask", softMask}}, sized(src), &out))) return;
    // Inside mask: green keyed out, greenish stripe despilled (bit-identical to unmasked)
    CHECK_EQ(int(px(out, 20, 20)[3]), 0);
    CHECK(std::memcmp(px(out, 20, h - 10), px(unmasked, 20, h - 10), 4) == 0);
    // Outside mask: green stays fully opaque with original color, greenish stripe untouched (no spill removal)
    CHECK_EQ(int(px(out, 280, 20)[3]), 255);
    CHECK(std::memcmp(px(out, 280, 20), px(src, 280, 20), 4) == 0);
    CHECK_EQ(int(px(out, 280, h - 10)[3]), 255);
    CHECK(std::memcmp(px(out, 280, h - 10), px(src, 280, h - 10), 4) == 0);
    // Soft mask edge on green background (y = 20): alpha rises monotonically from 0 to 255, original green RGB kept
    int lastA = 0, softCount = 0;
    bool monoA = true;
    for (int x = 120; x <= 200; ++x) {
        const uint8_t* p = px(out, x, 20);
        const uint8_t* s = px(src, x, 20);
        if (p[3] < lastA) monoA = false;
        if (p[3] > 0 && p[3] < 255) ++softCount;
        CHECK(p[0] == s[0] && p[1] == s[1] && p[2] == s[2]);
        lastA = p[3];
    }
    CHECK(monoA);
    CHECK(softCount >= 10);
    CHECK(std::abs(int(px(out, 160, 20)[3]) - 127) <= 2); // midpoint of the ramp
    // Soft mask edge on greenish stripe (y = h - 10): green channel rises monotonically from despilled to original
    int lastG = px(unmasked, 120, h - 10)[1];
    bool monoG = true;
    for (int x = 120; x <= 200; ++x) {
        const int g = px(out, x, h - 10)[1];
        if (g < lastG) monoG = false;
        lastG = g;
    }
    CHECK(monoG);
    CHECK(px(out, 160, h - 10)[1] > px(unmasked, 160, h - 10)[1]);
    CHECK(px(out, 160, h - 10)[1] < greenish.green());

    // RGBA picture used as mask (uses its alpha channel): identical to Buf::Mask
    Buf rgbaMask(Buf::Rgba, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) setPx(rgbaMask, x, y, 10, 20, 30, softMask.px[size_t(y) * w + x]);
    Buf outRgbaMask;
    CHECK(runNode("key", chromaVals, {{"src", src}, {"mask", rgbaMask}}, sized(src), &outRgbaMask));
    CHECK(outRgbaMask.px == out.px);

    // Inverted chroma key with mask: inside inverted (green opaque, skin transparent), outside untouched
    QVariantMap invVals = chromaVals;
    invVals["invert"] = true;
    Buf invOut;
    if (CHECK(runNode("key", invVals, {{"src", src}, {"mask", softMask}}, sized(src), &invOut))) {
        CHECK_EQ(int(px(invOut, 20, 20)[3]), 255);    // green inside mask: kept opaque
        CHECK_EQ(int(px(invOut, 118, 90)[3]), 0);     // skin inside mask (disc reaches x 110..210): transparent
        CHECK_EQ(int(px(invOut, 202, 90)[3]), 255);   // skin outside mask: untouched
        CHECK_EQ(int(px(invOut, 280, 20)[3]), 255);   // green outside mask: untouched
        CHECK(std::memcmp(px(invOut, 280, 20), px(src, 280, 20), 4) == 0);
    }

    // Luma key with mask: inside keyed, outside untouched, soft edge blends
    const Buf ramp = grayRamp();
    Buf lumaMask(Buf::Mask, ramp.w, ramp.h);
    for (int x = 0; x < ramp.w; ++x) {
        lumaMask.px[size_t(0) * ramp.w + x] = 255; // row 0: inside
        lumaMask.px[size_t(1) * ramp.w + x] = 128; // row 1: half
        lumaMask.px[size_t(2) * ramp.w + x] = 0;   // row 2: outside
        lumaMask.px[size_t(3) * ramp.w + x] = 0;
    }
    const QVariantMap lumaVals{{"mode", "luma"}, {"low", 0.4}, {"high", 0.8}, {"soft", 0.0}};
    Buf lumaOut;
    if (CHECK(runNode("key", lumaVals, {{"src", ramp}, {"mask", lumaMask}}, sized(ramp), &lumaOut))) {
        // x = 50 is below low (0.4 -> 102): keyed out inside mask, half at mask=128, opaque outside
        CHECK_EQ(int(px(lumaOut, 50, 0)[3]), 0);
        CHECK(std::abs(int(px(lumaOut, 50, 1)[3]) - 127) <= 1);
        CHECK_EQ(int(px(lumaOut, 50, 2)[3]), 255);
        CHECK(std::memcmp(px(lumaOut, 50, 2), px(ramp, 50, 2), 4) == 0);
        // x = 150 is inside luma range: opaque everywhere
        CHECK_EQ(int(px(lumaOut, 150, 0)[3]), 255);
        CHECK_EQ(int(px(lumaOut, 150, 2)[3]), 255);
    }

    // Full graph evaluation & GPU fallback: unmasked key plans for GPU, masked key falls back to CPU
    auto makeGraph = [](bool withMask) {
        EffectInstance e;
        e.effectId = ::Comp::kEffectId;
        CompGraph g;
        g.nodes << CompNode{1, "clip", {}} << CompNode{2, "key", {}};
        g.links << CompLink{1, 2, "src"};
        if (withMask) {
            g.nodes << CompNode{3, "mask", {}};
            g.links << CompLink{3, 2, "mask"};
            e.params["n3.shape"] = "rect";
            e.params["n3.x"] = 0.25;
            e.params["n3.y"] = 0.5;
            e.params["n3.w"] = 0.5;
            e.params["n3.h"] = 1.0;
        }
        g.out = 2;
        QString err;
        CHECK(g.validate(Picture::Comp::kindInfo, &err));
        ::Comp::setGraph(e, g);
        e.params["n2.color"] = kScreen.name(QColor::HexArgb);
        return e;
    };
    Picture::Comp::Env env;
    env.size = QSize(w, h);
    env.clipPicture = [&src]() { return &src; };
    QString why;
    CHECK(Picture::Gpu::planComp(makeGraph(false), env, nullptr, &why) != nullptr);
    const EffectInstance maskedGraph = makeGraph(true);
    CHECK(Picture::Gpu::planComp(maskedGraph, env, nullptr, &why) == nullptr);
    CHECK(why.contains("masked key"));
    Buf evalOut;
    if (CHECK(Picture::Comp::evaluate(maskedGraph, env, nullptr, &evalOut))) {
        CHECK_EQ(int(px(evalOut, 20, 20)[3]), 0);     // left half: inside mask -> keyed
        CHECK_EQ(int(px(evalOut, 280, 20)[3]), 255);  // right half: outside mask -> untouched
        CHECK(std::memcmp(px(evalOut, 280, 20), px(src, 280, 20), 4) == 0);
    }
}

void testSpillEdge()
{
    const QColor keyColor(40, 230, 50);
    const QColor tinted(100, 140, 90);  // greenish gray subject touching the screen
    const QColor poster(96, 128, 72);   // green poster inside the subject, far from the screen

    // Synthetic scene: left half green background, right half tinted subject with a separate green poster far away
    auto makeScene = [&](int w, int h) {
        Buf b(Buf::Rgba, w, h);
        const int split = w / 2;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                QColor c = x < split ? keyColor : tinted;
                if (x >= w * 3 / 4 && x < w * 7 / 8 && y >= h / 4 && y < h * 3 / 4) c = poster;
                setPx(b, x, y, c.red(), c.green(), c.blue(), 255);
            }
        return b;
    };

    const int w = 600, h = 300; // shorter side 300 -> spill_edge 0.3 gives r = 9.0 px (0.5r = 4.5 px)
    const Buf src = makeScene(w, h);

    // 1. spill_edge == 0 is bit-identical to default (old output)
    //    softness = 0.1 (outer = 0.4): poster chroma distance ~0.47 stays fully opaque (alpha 255) yet inside spill range
    VideoEffects::KeyParams kpDef;
    kpDef.color = keyColor;
    kpDef.tolerance = 0.3;
    kpDef.softness = 0.1;
    kpDef.spill = 1.0;
    kpDef.spillRange = 1.0;
    std::vector<uint8_t> oldOut = src.px;
    VideoEffects::key(oldOut.data(), w, h, kpDef);

    VideoEffects::KeyParams kpZero = kpDef;
    kpZero.spillEdge = 0.0;
    std::vector<uint8_t> zeroOut = src.px;
    VideoEffects::key(zeroOut.data(), w, h, kpZero);
    CHECK(zeroOut == oldOut);

    // Sanity: with spill_edge = 0, BOTH the tinted edge and the distant poster lose green
    const int pxEdgeX = w / 2 + 1;
    const int pxPosterX = w * 13 / 16, pxPosterY = h / 2;
    CHECK(oldOut[(size_t(pxPosterY) * w + pxEdgeX) * 4 + 1] < tinted.green());
    CHECK(oldOut[(size_t(pxPosterY) * w + pxPosterX) * 4 + 1] < poster.green());

    // 2. spill_edge == 0.3: tinted edge near background is cleaned, distant poster keeps its exact color, alpha identical
    VideoEffects::KeyParams kpEdge = kpDef;
    kpEdge.spillEdge = 0.3;
    std::vector<uint8_t> edgeOut = src.px;
    VideoEffects::key(edgeOut.data(), w, h, kpEdge);

    bool alphaSame = true;
    for (size_t i = 3; i < edgeOut.size() && alphaSame; i += 4) alphaSame = edgeOut[i] == oldOut[i];
    CHECK(alphaSame);
    // Pixels right next to the background (d = 1..4 <= 0.5r = 4.5): full spill removal == spill_edge 0
    for (int d = 1; d <= 4; ++d)
        CHECK(std::memcmp(edgeOut.data() + (size_t(pxPosterY) * w + (w / 2 - 1 + d)) * 4,
                          oldOut.data() + (size_t(pxPosterY) * w + (w / 2 - 1 + d)) * 4, 4)
              == 0);
    // Transition band (d = 5..10): green channel rises monotonically from despilled back to original tinted gray
    int lastG = edgeOut[(size_t(pxPosterY) * w + (w / 2 + 3)) * 4 + 1];
    bool mono = true;
    for (int d = 5; d <= 10; ++d) {
        const int g = edgeOut[(size_t(pxPosterY) * w + (w / 2 - 1 + d)) * 4 + 1];
        if (g < lastG) mono = false;
        lastG = g;
    }
    CHECK(mono);
    CHECK_EQ(int(edgeOut[(size_t(pxPosterY) * w + (w / 2 - 1 + 9)) * 4 + 1]), tinted.green()); // d == r -> w == 0
    // Distant poster keeps every byte unchanged
    bool posterExact = true;
    for (int y = h / 4; y < h * 3 / 4 && posterExact; ++y)
        for (int x = w * 3 / 4; x < w * 7 / 8 && posterExact; ++x)
            posterExact = std::memcmp(edgeOut.data() + (size_t(y) * w + x) * 4, px(src, x, y), 4) == 0;
    CHECK(posterExact);

    // 3. Exact 2D Euclidean distance (single keyed pixel at (50, 50) in a 200x200 tinted image, r = 10.0)
    //    and incoming alpha < 128 on a non-keyed color does NOT count as keyed (table alpha is used)
    {
        const int s = 200;
        Buf dot(Buf::Rgba, s, s);
        for (int y = 0; y < s; ++y)
            for (int x = 0; x < s; ++x) setPx(dot, x, y, tinted.red(), tinted.green(), tinted.blue(), 255);
        setPx(dot, 50, 50, keyColor.red(), keyColor.green(), keyColor.blue(), 255);
        // Far away pixel with low incoming alpha but non-keyed color (table alpha = 255)
        setPx(dot, 150, 150, tinted.red(), tinted.green(), tinted.blue(), 20);
        VideoEffects::KeyParams kp = kpDef;
        kp.spillEdge = 0.5; // r = 0.5 * 0.1 * 200 = 10.0 px
        std::vector<uint8_t> out = dot.px;
        VideoEffects::key(out.data(), s, s, kp);
        auto greenAt = [&](int x, int y) { return int(out[(size_t(y) * s + x) * 4 + 1]); };
        CHECK(greenAt(57, 56) < tinted.green());     // hypot(7, 6) = 9.22 < 10 -> partially despilled
        CHECK_EQ(greenAt(58, 56), tinted.green());   // hypot(8, 6) = 10.0 == r -> untouched
        CHECK(greenAt(59, 50) < tinted.green());     // d = 9.0 < 10 -> partially despilled
        CHECK_EQ(greenAt(60, 50), tinted.green());   // d = 10.0 == r -> untouched
        CHECK_EQ(greenAt(150, 150), tinted.green()); // low incoming alpha did NOT seed EDT
        CHECK_EQ(greenAt(151, 150), tinted.green());
    }

    // 4. Node == clip effect bit-identical with spill_edge > 0 (plain, inverted, and with mask)
    const QVariantMap nodeVals{{"color", keyColor}, {"tolerance", 0.3}, {"softness", 0.1},
                               {"spill", 1.0},      {"spill_range", 1.0}, {"spill_edge", 0.3}};
    auto runClipEffect = [&](const Buf& in, double spillEdgeVal) {
        std::vector<uint8_t> fx = in.px;
        VideoEffects::Params p;
        p.has = [](const char*) { return true; };
        p.num = [&](const char* k) {
            const QString key = QString::fromLatin1(k);
            if (key == "1") return 0.3;
            if (key == "softness") return 0.1;
            if (key == "spill") return 1.0;
            if (key == "spill_range") return 1.0;
            if (key == "spill_edge") return spillEdgeVal;
            return 0.0;
        };
        p.color = [&](const char*) { return keyColor; };
        p.text = [](const char*) { return QString(); };
        CHECK(VideoEffects::apply("chromakey", fx.data(), in.w, in.h, p, 0));
        return fx;
    };

    const std::vector<uint8_t> fxEdge = runClipEffect(src, 0.3);
    CHECK(fxEdge == edgeOut);
    Buf nodeOut;
    if (CHECK(runNode("key", nodeVals, {{"src", src}}, sized(src), &nodeOut))) CHECK(nodeOut.px == fxEdge);

    // Inverted: RGB bit-identical to clip effect, alpha = src.a - fx.a
    QVariantMap invVals = nodeVals;
    invVals["invert"] = true;
    Buf nodeInv;
    if (CHECK(runNode("key", invVals, {{"src", src}}, sized(src), &nodeInv))) {
        std::vector<uint8_t> expectedInv = fxEdge;
        for (size_t i = 3; i < expectedInv.size(); i += 4) expectedInv[i] = uint8_t(src.px[i] - fxEdge[i]);
        CHECK(nodeInv.px == expectedInv);
    }

    // Mask input: white == effect, black == src, soft mask == mixByMask(effect, src, mask)
    Buf whiteMask(Buf::Mask, w, h);
    std::fill(whiteMask.px.begin(), whiteMask.px.end(), uint8_t(255));
    Buf blackMask(Buf::Mask, w, h);
    Buf softMask(Buf::Mask, w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            softMask.px[size_t(y) * w + x] = x < 200 ? 255 : x < 400 ? uint8_t((400 - x) * 255 / 200) : 0;

    Buf maskedOut;
    CHECK(runNode("key", nodeVals, {{"src", src}, {"mask", whiteMask}}, sized(src), &maskedOut));
    CHECK(maskedOut.px == fxEdge);
    CHECK(runNode("key", nodeVals, {{"src", src}, {"mask", blackMask}}, sized(src), &maskedOut));
    CHECK(maskedOut.px == src.px);
    if (CHECK(runNode("key", nodeVals, {{"src", src}, {"mask", softMask}}, sized(src), &maskedOut))) {
        Buf expected(Buf::Rgba, w, h);
        expected.px = fxEdge;
        Picture::Comp::mixByMask(expected, src, &softMask);
        CHECK(maskedOut.px == expected.px);
    }

    // 5. Picture size not divisible by thread bands or column strips (333 x 197)
    const Buf oddSrc = makeScene(333, 197);
    QVariantMap oddVals = nodeVals;
    oddVals["spill_edge"] = 0.35;
    const std::vector<uint8_t> oddFx = runClipEffect(oddSrc, 0.35);
    Buf oddNode;
    if (CHECK(runNode("key", oddVals, {{"src", oddSrc}}, sized(oddSrc), &oddNode))) {
        CHECK(oddNode.px == oddFx);
        // Edge pixel right next to split is cleaned, distant poster keeps exact color
        const int split = 333 / 2;
        CHECK(oddNode.px[(size_t(100) * 333 + split + 1) * 4 + 1] < tinted.green());
        const int pxX = 333 * 13 / 16, pxY = 197 / 2;
        CHECK(std::memcmp(px(oddNode, pxX, pxY), px(oddSrc, pxX, pxY), 4) == 0);
    }

    // 6. GPU fallback: chroma key with spill_edge > 0 falls back to CPU; spill_edge == 0 and luma key stay on GPU
    auto makeGraph = [&](const QString& mode, double spillEdgeVal) {
        EffectInstance e;
        e.effectId = ::Comp::kEffectId;
        CompGraph g;
        // Include a GPU-eligible node before key (transform identity) so planComp reports key's exact fallback reason
        g.nodes << CompNode{1, "clip", {}} << CompNode{3, "transform", {}} << CompNode{2, "key", {}};
        g.links << CompLink{1, 3, "src"} << CompLink{3, 2, "src"};
        g.out = 2;
        QString err;
        CHECK(g.validate(Picture::Comp::kindInfo, &err));
        ::Comp::setGraph(e, g);
        e.params["n2.mode"] = mode;
        e.params["n2.color"] = keyColor.name(QColor::HexArgb);
        e.params["n2.tolerance"] = 0.3;
        e.params["n2.softness"] = 0.1;
        e.params["n2.spill"] = 1.0;
        e.params["n2.spill_range"] = 1.0;
        e.params["n2.spill_edge"] = spillEdgeVal;
        return e;
    };
    Picture::Comp::Env env;
    env.size = QSize(w, h);
    env.clipPicture = [&src]() { return &src; };
    QString why;
    CHECK(Picture::Gpu::planComp(makeGraph("chroma", 0.0), env, nullptr, &why) != nullptr);
    const EffectInstance edgeGraph = makeGraph("chroma", 0.3);
    CHECK(Picture::Gpu::planComp(edgeGraph, env, nullptr, &why) == nullptr);
    CHECK(why.contains("spill_edge"));
    CHECK(Picture::Gpu::planComp(makeGraph("luma", 0.3), env, nullptr, &why) != nullptr);
    Buf evalOut;
    if (CHECK(Picture::Comp::evaluate(edgeGraph, env, nullptr, &evalOut))) CHECK(evalOut.px == fxEdge);
}

// A mask with a filled rectangle; width/height of the 255 run through its middle
Buf rectMask(int w, int h, QRect r)
{
    Buf b(Buf::Mask, w, h);
    for (int y = r.top(); y <= r.bottom(); ++y) std::memset(b.data() + size_t(y) * w + r.left(), 255, size_t(r.width()));
    return b;
}
int runX(const Buf& b, int y)
{
    int n = 0;
    for (int x = 0; x < b.w; ++x) n += px(b, x, y)[b.channels() - 1] == 255;
    return n;
}
int runY(const Buf& b, int x)
{
    int n = 0;
    for (int y = 0; y < b.h; ++y) n += px(b, x, y)[b.channels() - 1] == 255;
    return n;
}

void testGrowShrink()
{
    const Buf mask = rectMask(200, 120, QRect(60, 40, 80, 40));
    Buf out;
    if (!CHECK(runNode("matte_tune", {{"grow", 5.0}}, {{"src", mask}}, sized(mask), &out))) return;
    CHECK(out.kind == Buf::Mask); // a mask stays a mask
    CHECK_EQ(runX(out, 60), 90);
    CHECK_EQ(runY(out, 100), 50);
    CHECK_EQ(int(px(out, 55, 60)[0]), 255);
    CHECK_EQ(int(px(out, 54, 60)[0]), 0);
    CHECK(runNode("matte_tune", {{"grow", -5.0}}, {{"src", mask}}, sized(mask), &out));
    CHECK_EQ(runX(out, 60), 70);
    CHECK_EQ(runY(out, 100), 30);
    // Project pixels times the output scale: grow 4 at half size = 2 pixels
    CHECK(runNode("matte_tune", {{"grow", 4.0}}, {{"src", mask}}, sized(mask, 0.5), &out));
    CHECK_EQ(runX(out, 60), 84);
    // On the alpha of a picture: the color stays, only the alpha grows
    Buf pic(Buf::Rgba, 200, 120);
    for (int y = 0; y < 120; ++y)
        for (int x = 0; x < 200; ++x) setPx(pic, x, y, 10, 20, 30, px(mask, x, y)[0]);
    CHECK(runNode("matte_tune", {{"grow", 3.0}}, {{"src", pic}}, sized(pic), &out));
    CHECK(out.kind == Buf::Rgba);
    CHECK_EQ(runX(out, 60), 86);
    CHECK(px(out, 58, 60)[0] == 10 && px(out, 58, 60)[2] == 30);
}

void testClip()
{
    // Figure alpha 255 with half-transparent holes (a shirt close to the key color), haze of 20 in the background
    Buf pic(Buf::Rgba, 120, 80);
    for (int y = 0; y < 80; ++y)
        for (int x = 0; x < 120; ++x) {
            int a = 20;
            if (x >= 30 && x < 90 && y >= 20 && y < 60) a = ((x / 6 + y / 6) % 3 == 0) ? 160 : 255;
            setPx(pic, x, y, 200, 150, 120, a);
        }
    Buf out;
    if (!CHECK(runNode("matte_tune", {{"white", 0.6}, {"black", 0.1}}, {{"src", pic}}, sized(pic), &out))) return;
    int holes = 0, haze = 0;
    for (int y = 0; y < 80; ++y)
        for (int x = 0; x < 120; ++x) {
            const int a = px(out, x, y)[3];
            if (x >= 30 && x < 90 && y >= 20 && y < 60) holes += a != 255;
            else haze += a != 0;
        }
    CHECK_EQ(holes, 0);
    CHECK_EQ(haze, 0);
    // Without clip white the holes stay
    CHECK(runNode("matte_tune", {{"black", 0.1}}, {{"src", pic}}, sized(pic), &out));
    CHECK(px(out, 30, 24)[3] < 255);
    // In between: a linear stretch (a = 0.35 between black 0.1 and white 0.6 -> 0.5)
    Buf mid(Buf::Mask, 4, 4);
    std::fill(mid.px.begin(), mid.px.end(), uint8_t(89)); // 0.349
    CHECK(runNode("matte_tune", {{"white", 0.6}, {"black", 0.1}}, {{"src", mid}}, sized(mid), &out));
    CHECK(std::abs(int(px(out, 1, 1)[0]) - 127) <= 1);
}

void testSoftAndDefaults()
{
    const Buf mask = rectMask(200, 120, QRect(60, 40, 80, 40));
    Buf out;
    if (!CHECK(runNode("matte_tune", {{"soft", 3.0}}, {{"src", mask}}, sized(mask), &out))) return;
    const int edge = px(out, 60, 60)[0], inside = px(out, 100, 60)[0], outside = px(out, 40, 60)[0];
    CHECK(edge > 60 && edge < 200);
    CHECK_EQ(inside, 255);
    CHECK_EQ(outside, 0);
    // The same bytes as alphaOps' grow hard / blur (radius = amount * height / 72; 720 rows: amount 0.5 = 5 px), so
    // the bands of rows and columns on threads add up to the one-thread filter
    Buf pic(Buf::Rgba, 300, 720);
    for (int y = 0; y < pic.h; ++y)
        for (int x = 0; x < pic.w; ++x) {
            const bool in = std::hypot(x - 150.0, y - 360.0) < 90 || (x > 20 && x < 40 && y % 50 < 30);
            setPx(pic, x, y, x % 256, y % 256, 99, in ? 255 : (x * 7 + y * 3) % 40);
        }
    const auto viaAlphaOps = [&](double op) {
        Buf b = pic;
        VideoEffects::AlphaParams a;
        a.operation = op;
        a.amount = 0.5;
        VideoEffects::alphaOps(b.data(), b.w, b.h, a);
        return b.px;
    };
    CHECK(runNode("matte_tune", {{"soft", 5.0}}, {{"src", pic}}, sized(pic), &out));
    CHECK(out.px == viaAlphaOps(1.0));
    CHECK(runNode("matte_tune", {{"grow", 5.0}}, {{"src", pic}}, sized(pic), &out));
    CHECK(out.px == viaAlphaOps(0.6));
    CHECK(runNode("matte_tune", {{"grow", -5.0}}, {{"src", pic}}, sized(pic), &out));
    CHECK(out.px == viaAlphaOps(0.3));
    CHECK(runNode("matte_tune", {{"grow", 5.0}, {"soft", 2.5}}, {{"src", pic}}, sized(pic), &out));
    CHECK(out.px == viaAlphaOps(0.7));
    // Defaults: nothing changes (mask and picture)
    CHECK(runNode("matte_tune", {}, {{"src", mask}}, sized(mask), &out));
    CHECK(out.px == mask.px);
    const Buf fig = figureOnGreen(160, 90, 30, 6);
    CHECK(runNode("matte_tune", {}, {{"src", fig}}, sized(fig), &out));
    CHECK(out.px == fig.px);
}

void testDespill()
{
    // Key without spill: the edge keeps its green fringe; matte_tune despill takes it out, the skin stays
    const Buf src = figureOnGreen(320, 180, 50, 8);
    Buf keyed, clean;
    if (!CHECK(runNode("key", {{"spill", 0.0}, {"color", kScreen}}, {{"src", src}}, sized(src), &keyed))) return;
    const auto fringeCount = [](const Buf& b) {
        int n = 0;
        for (int x = 160 + 40; x <= 160 + 60; ++x) {
            const uint8_t* p = px(b, x, 90);
            n += p[3] > 8 && p[1] > std::max(p[0], p[2]) + 6;
        }
        return n;
    };
    CHECK(fringeCount(keyed) > 0);
    CHECK(runNode("matte_tune", {{"despill", 1.0}, {"color", kScreen}}, {{"src", keyed}}, sized(keyed), &clean));
    CHECK_EQ(fringeCount(clean), 0);
    const uint8_t* c = px(clean, 160, 90);
    CHECK(std::abs(c[0] - kSkin.red()) <= 2 && std::abs(c[1] - kSkin.green()) <= 2 && std::abs(c[2] - kSkin.blue()) <= 2);
    // Alpha untouched by despill
    bool alphaSame = true;
    for (size_t i = 3; i < keyed.px.size() && alphaSame; i += 4) alphaSame = keyed.px[i] == clean.px[i];
    CHECK(alphaSame);
}

void testSpeed()
{
    const Buf src = figureOnGreen(1920, 1080, 300, 12);
    const QHash<QString, Buf> in{{"src", src}};
    const auto ms = [&](const char* kind, const QVariantMap& v) {
        Buf out;
        runNode(kind, v, in, sized(src), &out); // warm (tables, threads)
        QElapsedTimer t;
        t.start();
        constexpr int n = 10;
        for (int i = 0; i < n; ++i) runNode(kind, v, in, sized(src), &out);
        return t.nsecsElapsed() / 1e6 / n;
    };
    const auto msSingle = [&](const std::function<void(uint8_t*)>& fn) {
        std::vector<uint8_t> img = src.px;
        fn(img.data());
        QElapsedTimer t;
        t.start();
        constexpr int n = 10;
        for (int i = 0; i < n; ++i) {
            std::memcpy(img.data(), src.data(), img.size());
            fn(img.data());
        }
        return t.nsecsElapsed() / 1e6 / n;
    };
    std::printf("1080p ms/frame (node with forRows | one thread, incl. copy):\n");
    std::printf("  copy only (matte_tune defaults; runner allocates fresh buffers, the engine pools) %6.2f\n",
                ms("matte_tune", {}));
    std::printf("  key chroma      %6.2f | %6.2f\n", ms("key", {}),
                msSingle([](uint8_t* p) { VideoEffects::key(p, 1920, 1080, {}); }));
    std::printf("  key spill_edge  %6.2f | %6.2f\n", ms("key", {{"color", kScreen}, {"spill_edge", 0.3}}),
                msSingle([](uint8_t* p) {
                    VideoEffects::KeyParams kp;
                    kp.color = kScreen;
                    kp.spillEdge = 0.3;
                    VideoEffects::key(p, 1920, 1080, kp);
                }));
    std::printf("  key luma        %6.2f | %6.2f\n", ms("key", {{"mode", "luma"}}),
                msSingle([](uint8_t* p) { VideoEffects::lumaKey(p, 1920, 1080, {}); }));
    std::printf("  matte_tune clip %6.2f\n", ms("matte_tune", {{"white", 0.8}, {"black", 0.1}}));
    std::printf("  matte_tune grow3 %6.2f\n", ms("matte_tune", {{"grow", 3.0}}));
    std::printf("  matte_tune soft2 %6.2f\n", ms("matte_tune", {{"soft", 2.0}}));
    std::printf("  matte_tune grow3 soft2 %6.2f | alphaOps grow soft (one thread) %6.2f\n",
                ms("matte_tune", {{"grow", 3.0}, {"soft", 2.0}}), msSingle([](uint8_t* p) {
                    VideoEffects::AlphaParams a;
                    a.operation = 0.7;
                    a.amount = 0.2;
                    VideoEffects::alphaOps(p, 1920, 1080, a);
                }));
    std::printf("  matte_tune despill %6.2f | %6.2f\n", ms("matte_tune", {{"despill", 1.0}}),
                msSingle([](uint8_t* p) { VideoEffects::despill(p, 1920, 1080, QColor(0, 255, 0), 1.0); }));
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testChroma();
    testChromaEqualsEffect();
    testLuma();
    testKeyMask();
    testSpillEdge();
    testGrowShrink();
    testClip();
    testSoftAndDefaults();
    testDespill();
    testSpeed();
    return Check::result();
}
