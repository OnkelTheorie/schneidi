// SPDX-License-Identifier: AGPL-3.0-only
// Single-frame DNG RAW developer tests (engine/RawDevelop): formula-derived expected values for every CFA phase &
// orientation, 18% grey, +1 EV shoulder, known ColorMatrix / ForwardMatrix / dual-illuminant interpolation, white
// balance & anti-magenta highlight clipping, odd ActiveArea/DefaultCrop offsets, strips vs tiles vs LinearRaw vs
// 12-bit LinearRaw vs Deflate (FFmpeg path), half-res 2x2 vs full-res, JPEG XL / X-Trans preview fallback, hostile
// and truncated files, plus 24 MP timing printout.
#include "check.h"
#include "synth_dng.h"

#include "engine/DngMeta.h"
#include "engine/HdrTone.h"
#include "engine/RawDevelop.h"

#include <QApplication>
#include <QColor>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#endif

namespace {

// Standard CIE XYZ (D65) -> linear Rec.709 matrix (used as ColorMatrix1 for an ideal Rec.709 camera:
// inv(CM1) * {1, 1, 1} = D65_XYZ, so Bradford D65->D50->D65 cancels and Camera->Rec.709 == Identity)
constexpr std::array<double, 9> kXyzD65ToRec709 = {
     3.2404542, -1.5371385, -0.4985314,
    -0.9692660,  1.8760108,  0.0415560,
     0.0556434, -0.2040259,  1.0572252,
};

// Standard CIE XYZ (D65) -> linear BT.2020 matrix (ITU-R BT.2020-2):
// inv(CM1) = M_BT2020_to_XYZ65, so Camera->Rec.709 == M_XYZ65_to_Rec709 * M_BT2020_to_XYZ65 == HdrTone::kToRec709
constexpr std::array<double, 9> kXyzD65ToBt2020 = {
     1.7166512, -0.3556708, -0.2533663,
    -0.6666844,  1.6164812,  0.0157685,
     0.0176399, -0.0427706,  0.9421031,
};

// Linear Rec.709 (D65) -> CIE XYZ (D50) (Bradford-adapted; exact ForwardMatrix for an ideal Rec.709 camera:
// FM * {1, 1, 1} == D50_XYZ = {0.96422, 1.00000, 0.82521})
constexpr std::array<double, 9> kRec709ToXyzD50 = {
    0.4360747, 0.3850649, 0.1430804,
    0.2225045, 0.7168786, 0.0606169,
    0.0139322, 0.0971045, 0.7141733,
};

int cfaColorAt(const std::array<uint8_t, 4>& pat, uint32_t x, uint32_t y)
{
    return pat[(y & 1u) * 2u + (x & 1u)];
}

uint16_t quantize(double norm, double bl, double wl)
{
    return uint16_t(std::clamp(std::llround(bl + norm * (wl - bl)), 0LL, 65535LL));
}

// Fills a CFA buffer with constant normalized RGB (r, g, b) in [0, 1] using black/white levels
std::vector<uint16_t> fillCfa(uint32_t w, uint32_t h, const std::array<uint8_t, 4>& pat,
                              const std::array<double, 3>& rgb, double bl = 0.0, double wl = 65535.0)
{
    std::vector<uint16_t> out(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            out[size_t(y) * w + x] = quantize(rgb[size_t(cfaColorAt(pat, x, y))], bl, wl);
    return out;
}

std::vector<uint16_t> fillLinear(uint32_t w, uint32_t h, const std::array<double, 3>& rgb,
                                 double bl = 0.0, double wl = 65535.0)
{
    std::vector<uint16_t> out(size_t(w) * h * 3);
    const uint16_t q[3] = {quantize(rgb[0], bl, wl), quantize(rgb[1], bl, wl), quantize(rgb[2], bl, wl)};
    for (size_t i = 0; i < size_t(w) * h; ++i) {
        out[i * 3 + 0] = q[0];
        out[i * 3 + 1] = q[1];
        out[i * 3 + 2] = q[2];
    }
    return out;
}

// Exact reference SDR code value (0..255) for linear Rec.709 RGB (exposure applied) through RawDevelop's tone:
// white at peak = 2^EV becomes 1.0 (identity up to a knee, then a rational curve), the photo S-curve on the luminance's
// code value, HdrTone::desaturateToGamut, BT.1886 gamma 2.4.
std::array<int, 3> expectedCode(double r, double g, double b, double peak = 1.0)
{
    double rgb[3] = {r, g, b};
    const double y = HdrTone::kLuma709[0] * rgb[0] + HdrTone::kLuma709[1] * rgb[1] + HdrTone::kLuma709[2] * rgb[2];
    double mapped = 0.0;
    if (y > 0.0) {
        const double knee = peak >= 1.0 ? 0.6 : 0.25 * peak;
        mapped = y;
        if (y >= peak) mapped = 1.0;
        else if (y > knee) {
            const double slope = (peak - knee) / (1.0 - knee);
            const double x = (y - knee) / (peak - knee);
            mapped = knee + (1.0 - knee) * (x * slope / (1.0 + (slope - 1.0) * x));
        }
        const double c = std::pow(mapped, 1.0 / 2.4);
        mapped = std::pow(std::pow(c, 1.45) / (std::pow(c, 1.45) + 0.55 * std::pow(1.0 - c, 1.45)), 2.4);
        for (double& v : rgb) v = (y + 1.25 * (v - y)) * mapped / y; // colours of a camera JPEG, luminance kept
    }
    HdrTone::desaturateToGamut(rgb, mapped);
    std::array<int, 3> out{};
    for (int i = 0; i < 3; ++i)
        out[size_t(i)] = int(std::lround(std::pow(std::clamp(rgb[i], 0.0, 1.0), 1.0 / HdrTone::kDisplayGamma) * 255.0));
    return out;
}

bool closeRgb(const QColor& c, int r, int g, int b, int tol = 1)
{
    return std::abs(c.red() - r) <= tol && std::abs(c.green() - g) <= tol && std::abs(c.blue() - b) <= tol;
}

int maxImageDiff(const QImage& a, const QImage& b)
{
    if (a.size() != b.size()) return 999;
    const QImage ia = a.convertToFormat(QImage::Format_RGBA8888);
    const QImage ib = b.convertToFormat(QImage::Format_RGBA8888);
    int worst = 0;
    for (int y = 0; y < ia.height(); ++y) {
        const uint8_t* pa = ia.constScanLine(y);
        const uint8_t* pb = ib.constScanLine(y);
        for (int x = 0; x < ia.width() * 4; ++x)
            worst = std::max(worst, std::abs(int(pa[x]) - int(pb[x])));
    }
    return worst;
}

// 1. Neutral grey stays strictly neutral for every 2x2 Bayer phase (RGGB/BGGR/GRBG/GBRG) and every EXIF orientation
//    1..8, and directional quadrants rotate/mirror to the exact expected corners.
//    Derivation: L = 0.50, EV = 0 -> code value 0.50^(1/2.4) = 0.749 -> S-curve -> 0.899 * 255 = 229.
void testNeutralAllPhasesAndOrientations()
{
    const std::array<std::array<uint8_t, 4>, 4> patterns = {{
        {0, 1, 1, 2}, // RGGB
        {2, 1, 1, 0}, // BGGR
        {1, 0, 2, 1}, // GRBG
        {1, 2, 0, 1}, // GBRG
    }};
    const auto exp50 = expectedCode(0.50, 0.50, 0.50);
    CHECK_EQ(exp50[0], 229);

    for (const auto& pat : patterns) {
        for (uint16_t orient = 1; orient <= 8; ++orient) {
            SynthDng::Spec s;
            s.width = 16;
            s.height = 12;
            s.cfaPattern = pat;
            s.orientation = orient;
            s.colorMatrix1 = kXyzD65ToRec709;
            s.asShotNeutral = {1.0, 1.0, 1.0};
            s.samples = fillCfa(s.width, s.height, pat, {0.50, 0.50, 0.50});

            const QByteArray bytes = SynthDng::build(s);
            const RawDevelop::Result res = RawDevelop::developFromMemory(bytes);
            if (!CHECK(res.ok())) continue;
            CHECK(res.method == RawDevelop::Method::DevelopedCfa);
            const QSize wantSize = (orient >= 5) ? QSize(12, 16) : QSize(16, 12);
            CHECK_EQ(res.image.size(), wantSize);

            // Check every pixel (including borders) stays neutral and within 1 code value of 229
            bool allNeutral = true;
            for (int y = 0; y < res.image.height(); ++y) {
                for (int x = 0; x < res.image.width(); ++x) {
                    const QColor c = res.image.pixelColor(x, y);
                    if (c.red() != c.green() || c.green() != c.blue() || std::abs(c.red() - 229) > 1)
                        allNeutral = false;
                }
            }
            CHECK(allNeutral);
        }
    }

    // Verify orientation 6 (90 deg CW): a red top-left quadrant in stored sensor coordinates lands top-right upright
    {
        SynthDng::Spec s;
        s.width = 20;
        s.height = 12;
        s.orientation = 6;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.samples.resize(size_t(s.width) * s.height);
        for (uint32_t y = 0; y < s.height; ++y) {
            for (uint32_t x = 0; x < s.width; ++x) {
                const bool top = y < s.height / 2;
                const bool left = x < s.width / 2;
                std::array<double, 3> rgb = {0.05, 0.05, 0.05};
                if (top && left) rgb = {0.50, 0.05, 0.05};       // Red -> rotates to top-right
                else if (top && !left) rgb = {0.05, 0.50, 0.05}; // Green -> rotates to bottom-right
                else if (!top && left) rgb = {0.05, 0.05, 0.50}; // Blue -> rotates to top-left
                else rgb = {0.40, 0.40, 0.05};                   // Yellow -> rotates to bottom-left
                s.samples[size_t(y) * s.width + x] = quantize(rgb[size_t(cfaColorAt(s.cfaPattern, x, y))], 0.0, 65535.0);
            }
        }
        const RawDevelop::Result res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            CHECK_EQ(res.image.size(), QSize(12, 20));
            const QColor tr = res.image.pixelColor(9, 4); // top-right = Red
            const QColor tl = res.image.pixelColor(2, 4); // top-left = Blue
            CHECK(tr.red() > tr.green() + 40 && tr.red() > tr.blue() + 40);
            CHECK(tl.blue() > tl.red() + 40 && tl.blue() > tl.green() + 40);
        }
    }
}

// 2. Photo tone: fixed code values for greys at several BaselineExposures (the formula is in expectedCode)
void testMidGreyAndExposureShoulder()
{
    struct Case {
        double linear;
        double ev;
        int expected;
    };
    const Case cases[] = {
        {0.18,  0.0, 161}, // mid grey where camera JPEGs have it
        {0.50,  0.0, 229},
        {1.00,  0.0, 255},
        {0.18, -1.0, 115},
        {1.00, -1.0, 255}, // a clipped sensor is white, however negative the exposure (cameras: -0.2 .. -0.75)
        {1.00, -0.5, 255},
        {0.18,  1.0, 209},
        {0.50,  1.0, 252},
        {1.00,  1.0, 255},
    };
    for (const Case& tc : cases) {
        const double scale = std::exp2(tc.ev);
        const auto ref = expectedCode(tc.linear * scale, tc.linear * scale, tc.linear * scale, scale);
        CHECK_EQ(ref[0], tc.expected);

        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.baselineExposure = tc.ev;
        s.samples = fillCfa(s.width, s.height, s.cfaPattern, {tc.linear, tc.linear, tc.linear});

        const RawDevelop::Result res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK_EQ(c.red(), c.green());
            CHECK_EQ(c.green(), c.blue());
            CHECK(closeRgb(c, tc.expected, tc.expected, tc.expected, 1));
        }
    }
}

// Brighter sensor values never come out darker, for any exposure, up to white at the end
void testToneMonotone()
{
    for (const double ev : {-6.0, -0.75, -0.2, 0.0, 0.1, 1.3, 2.0, 6.0}) {
        SynthDng::Spec s;
        s.width = 1024;
        s.height = 2;
        s.linearRaw = true;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.baselineExposure = ev;
        for (uint32_t i = 0; i < s.width * s.height; ++i)
            for (int c = 0; c < 3; ++c) s.samples.push_back(uint16_t((i % s.width) * 65535u / (s.width - 1)));
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (!CHECK(res.ok())) continue;
        bool rising = true;
        for (int x = 1; x < 1024; ++x)
            if (qGreen(res.image.pixel(x, 0)) < qGreen(res.image.pixel(x - 1, 0))) rising = false;
        CHECK(rising);
        CHECK_EQ(qGreen(res.image.pixel(0, 0)), 0);
        CHECK_EQ(qGreen(res.image.pixel(1023, 0)), 255);
    }
}

// 3. Known non-identity ColorMatrix1 (BT.2020 sensor -> Rec.709), ForwardMatrix1 precedence, and dual-illuminant
//    1/CCT interpolation.
//    Derivation for ColorMatrix1 = M_XYZ65_to_BT2020, AsShotNeutral = {1, 1, 1}, cam = {0.30, 0.25, 0.15}:
//      CamToRec709 = M_XYZ65_to_Rec709 * inv(M_XYZ65_to_BT2020) = HdrTone::kToRec709
//      Rec709 linear:
//        R = 1.660491*0.30 - 0.587641*0.25 - 0.072850*0.15 = 0.340309
//        G = -0.124550*0.30 + 1.132900*0.25 - 0.008349*0.15 = 0.244608
//        B = -0.018151*0.30 - 0.100579*0.25 + 1.118730*0.15 = 0.137220
//      Luminance 0.2572 -> photo tone -> times 1.82 (expectedCode), then BT.1886: (214, 181, 129).
void testKnownColorMatrixAndDualIlluminant()
{
    const auto exp = expectedCode(0.340309, 0.244608, 0.137220);
    CHECK_EQ(exp[0], 214);
    CHECK_EQ(exp[1], 181);
    CHECK_EQ(exp[2], 129);

    // Test both Malvar and Bilinear on CFA, plus LinearRaw
    for (int mode = 0; mode < 3; ++mode) {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.linearRaw = (mode == 2);
        s.colorMatrix1 = kXyzD65ToBt2020;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.samples = s.linearRaw ? fillLinear(16, 16, {0.30, 0.25, 0.15})
                                : fillCfa(16, 16, s.cfaPattern, {0.30, 0.25, 0.15});
        RawDevelop::Options opt;
        opt.demosaic = (mode == 1) ? RawDevelop::Demosaic::Bilinear : RawDevelop::Demosaic::Malvar;
        const RawDevelop::Result res = RawDevelop::developFromMemory(SynthDng::build(s), opt);
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK(closeRgb(c, 214, 181, 129, 1));
        }
    }

    // ForwardMatrix1 takes precedence over ColorMatrix1: FM1 = Rec.709 -> XYZ D50 yields identity -> exact (131, 115, 90)
    // is NOT reached; instead input (0.30, 0.25, 0.15) stays (0.30, 0.25, 0.15) in Rec.709 -> codes (124, 115, 93)
    {
        const auto expId = expectedCode(0.30, 0.25, 0.15);
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.colorMatrix1 = kXyzD65ToBt2020; // ignored in favor of ForwardMatrix1
        s.forwardMatrix1 = kRec709ToXyzD50;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.samples = fillCfa(16, 16, s.cfaPattern, {0.30, 0.25, 0.15});
        const RawDevelop::Result res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok()))
            CHECK(closeRgb(res.image.pixelColor(8, 8), expId[0], expId[1], expId[2], 1));
    }

    // Dual illuminant: CM1 = StdA (2856 K, Rec.709 matrix) and CM2 = D65 (6504 K, BT.2020 matrix).
    // At D50 (5003 K, xy = 0.3457, 0.3585), 1/CCT interpolation blends CM1 and CM2, so the developed red channel
    // lies between the StdA-only and D65-only results.
    {
        SynthDng::Spec sA, sD50, sD65;
        auto setup = [&](SynthDng::Spec& sp, std::array<double, 2> xy) {
            sp.width = 16;
            sp.height = 16;
            sp.calibrationIlluminant1 = 17; // 2856 K
            sp.calibrationIlluminant2 = 21; // 6504 K
            sp.colorMatrix1 = kXyzD65ToRec709;
            sp.colorMatrix2 = kXyzD65ToBt2020;
            sp.asShotWhiteXY = xy;
            sp.samples = fillCfa(16, 16, sp.cfaPattern, {0.35, 0.25, 0.15});
        };
        setup(sA, {0.4476, 0.4074});   // StdA (~2856 K) -> weight 1.0 on CM1
        setup(sD50, {0.3457, 0.3585}); // D50  (~5003 K) -> interpolated
        setup(sD65, {0.3127, 0.3290}); // D65  (~6504 K) -> weight 1.0 on CM2
        const auto rA = RawDevelop::developFromMemory(SynthDng::build(sA));
        const auto r50 = RawDevelop::developFromMemory(SynthDng::build(sD50));
        const auto r65 = RawDevelop::developFromMemory(SynthDng::build(sD65));
        if (CHECK(rA.ok() && r50.ok() && r65.ok())) {
            const int redA = rA.image.pixelColor(8, 8).red();
            const int red50 = r50.image.pixelColor(8, 8).red();
            const int red65 = r65.image.pixelColor(8, 8).red();
            CHECK(redA != red65);
            const int lo = std::min(redA, red65);
            const int hi = std::max(redA, red65);
            CHECK(red50 >= lo && red50 <= hi);
        }
    }
}

// 4. White balance (AsShotNeutral & AsShotWhiteXY) and anti-magenta highlight clipping:
//    With AsShotNeutral = {0.5, 1.0, 0.75}, wbGain = max(n)/n = {2.0, 1.0, 1.3333}, clip ceiling = min(wbGain) = 1.0.
//    - Unclipped 18% neutral grey: raw = (0.09, 0.18, 0.135) -> WB = (0.18, 0.18, 0.18) -> code (161, 161, 161).
//    - Fully clipped highlight: raw = (1.0, 1.0, 1.0) -> WB = (2.0, 1.0, 1.333) -> clipped to 1.0 -> (1.0, 1.0, 1.0)
//      -> code (255, 255, 255), strictly neutral white (no magenta!).
//    - Partially clipped highlight: raw = (0.75, 1.0, 0.90) (G clipped at 1.0, R/B high) -> WB = (1.5, 1.0, 1.2)
//      -> clipped to 1.0 -> (1.0, 1.0, 1.0) -> code (255, 255, 255), strictly neutral white (no magenta!).
void testWhiteBalanceAndClippedHighlights()
{
    auto runWb = [](const std::array<double, 3>& rawRgb) {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {0.5, 1.0, 0.75};
        s.samples = fillCfa(16, 16, s.cfaPattern, rawRgb);
        return RawDevelop::developFromMemory(SynthDng::build(s));
    };

    // Unclipped neutral 18% grey
    {
        const auto res = runWb({0.09, 0.18, 0.135});
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK_EQ(c.red(), c.green());
            CHECK_EQ(c.green(), c.blue());
            CHECK(closeRgb(c, 161, 161, 161, 1));
        }
    }
    // Fully clipped sensor white (1.0, 1.0, 1.0) must stay neutral white (255), NOT magenta
    {
        const auto res = runWb({1.0, 1.0, 1.0});
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK_EQ(c.red(), c.green());
            CHECK_EQ(c.green(), c.blue());
            CHECK(closeRgb(c, 255, 255, 255, 1));
        }
    }
    // Partially clipped highlight (G saturated at 1.0, R=0.75, B=0.90) must also clip to neutral (255, 255, 255)
    {
        const auto res = runWb({0.75, 1.0, 0.90});
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK_EQ(c.red(), c.green());
            CHECK_EQ(c.green(), c.blue());
            CHECK(closeRgb(c, 255, 255, 255, 1));
        }
    }
    // AsShotWhiteXY (without AsShotNeutral): D65 white under Rec.709 CM1 -> neutral (0.18, 0.18, 0.18) stays 161
    {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotWhiteXY = {0.3127, 0.3290}; // D65
        s.samples = fillCfa(16, 16, s.cfaPattern, {0.18, 0.18, 0.18});
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK(closeRgb(c, 161, 161, 161, 1));
            CHECK(std::abs(c.red() - c.blue()) <= 1);
        }
    }
}

// 5. Odd ActiveArea (top, left, or both) and DefaultCropOrigin offsets:
//    Per DNG spec (and dcraw/LibRaw/rawspeed), CFAPattern and BlackLevelRepeatDim start at ActiveArea top-left,
//    NOT raw sensor (0, 0). Test all 4 Bayer patterns with odd top, odd left, and odd top+left ActiveArea on known
//    colour patches, 2x2 per-phase BlackLevel anchored at ActiveArea, half-res, and FFmpeg Deflate path.
void testOddCropOffsets()
{
    const std::array<std::array<uint8_t, 4>, 4> patterns = {{
        {0, 1, 1, 2}, // RGGB
        {2, 1, 1, 0}, // BGGR
        {1, 0, 2, 1}, // GRBG
        {1, 2, 0, 1}, // GBRG
    }};
    const std::array<std::array<uint32_t, 4>, 3> areas = {{
        {3, 0, 19, 20}, // odd top only
        {0, 3, 20, 21}, // odd left only
        {3, 3, 19, 21}, // both top and left odd
    }};
    const std::array<double, 3> patchRed = {0.45, 0.08, 0.05};
    const std::array<double, 3> patchBlue = {0.05, 0.08, 0.45};
    const auto expRed = expectedCode(patchRed[0], patchRed[1], patchRed[2]);
    const auto expBlue = expectedCode(patchBlue[0], patchBlue[1], patchBlue[2]);

    for (const auto& pat : patterns) {
        for (const auto& aa : areas) {
            SynthDng::Spec s;
            s.width = 24;
            s.height = 22;
            s.cfaPattern = pat;
            s.colorMatrix1 = kXyzD65ToRec709;
            s.asShotNeutral = {1.0, 1.0, 1.0};
            s.activeArea = aa;
            // Odd DefaultCropOrigin inside ActiveArea too, exercising both ActiveArea anchor and crop shift
            s.defaultCropOrigin = {1.0, 1.0};
            s.defaultCropSize = {12.0, 10.0};

            // Fill outside ActiveArea with 65535 (bright garbage); inside ActiveArea: left half Red, right half Blue
            // split at crop center (cropX + 6 = aa[1] + 7) so sampled pixels at ox=2 and ox=10 sit >= 3 px from the
            // edge (outside Malvar's 5x5 radius). Encoded with CFAPattern anchored at ActiveArea top-left.
            s.samples.assign(size_t(s.width) * s.height, 65535);
            const uint32_t midX = aa[1] + 7;
            for (uint32_t y = aa[0]; y < aa[2]; ++y) {
                for (uint32_t x = aa[1]; x < aa[3]; ++x) {
                    const auto& rgb = (x < midX) ? patchRed : patchBlue;
                    s.samples[size_t(y) * s.width + x] = quantize(rgb[size_t(SynthDng::cfaColorAt(s, x, y))], 0.0, 65535.0);
                }
            }

            const QByteArray bytes = SynthDng::build(s);
            const auto full = RawDevelop::developFromMemory(bytes);
            if (CHECK(full.ok())) {
                CHECK_EQ(full.image.size(), QSize(12, 10));
                CHECK(closeRgb(full.image.pixelColor(0, 0), expRed[0], expRed[1], expRed[2], 1));
                CHECK(closeRgb(full.image.pixelColor(2, 5), expRed[0], expRed[1], expRed[2], 1));
                CHECK(closeRgb(full.image.pixelColor(10, 5), expBlue[0], expBlue[1], expBlue[2], 1));
            }

            RawDevelop::Options halfOpt;
            halfOpt.maxSize = QSize(6, 5);
            const auto half = RawDevelop::developFromMemory(bytes, halfOpt);
            if (CHECK(half.ok())) {
                CHECK(half.halfRes);
                CHECK_EQ(half.image.size(), QSize(6, 5));
                CHECK(closeRgb(half.image.pixelColor(0, 2), expRed[0], expRed[1], expRed[2], 1));
                CHECK(closeRgb(half.image.pixelColor(5, 2), expBlue[0], expBlue[1], expBlue[2], 1));
            }
        }
    }

    // 2x2 per-phase BlackLevel anchored at odd ActiveArea = {3, 1, 19, 21}: uniform 50% neutral stays strictly neutral
    {
        SynthDng::Spec s;
        s.width = 24;
        s.height = 20;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.activeArea = {3, 1, 19, 21};
        const std::array<double, 4> bl = {1000.0, 2500.0, 4000.0, 6000.0};
        s.blackLevel = {bl[0], bl[1], bl[2], bl[3]};
        s.whiteLevel = {60000u};
        s.samples.assign(size_t(s.width) * s.height, 0);
        for (uint32_t y = 3; y < 19; ++y) {
            for (uint32_t x = 1; x < 21; ++x) {
                const uint32_t bi = ((y - 3) & 1u) * 2u + ((x - 1) & 1u);
                s.samples[size_t(y) * s.width + x] = quantize(0.50, bl[bi], 60000.0);
            }
        }
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            const QColor c = res.image.pixelColor(8, 8);
            CHECK_EQ(c.red(), c.green());
            CHECK_EQ(c.green(), c.blue());
            CHECK(closeRgb(c, 229, 229, 229, 1));
        }

        // Same odd ActiveArea + 2x2 BlackLevel + pure Red through FFmpeg Deflate path
        s.compression = 8;
        for (uint32_t y = 3; y < 19; ++y) {
            for (uint32_t x = 1; x < 21; ++x) {
                const uint32_t bi = ((y - 3) & 1u) * 2u + ((x - 1) & 1u);
                s.samples[size_t(y) * s.width + x] = quantize(patchRed[size_t(SynthDng::cfaColorAt(s, x, y))], bl[bi], 60000.0);
            }
        }
        const auto defRes = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(defRes.ok()))
            CHECK(closeRgb(defRes.image.pixelColor(8, 8), expRed[0], expRed[1], expRed[2], 1));
    }
}

// 6. Strips vs multi-strip vs tiles vs big-endian vs LinearRaw 16-bit vs 12-bit LinearRaw vs 10/14-bit CFA vs
//    LinearizationTable vs Deflate-compressed (FFmpeg tiff decoder path): all produce the same picture!
void testStripsTilesLinearRawBitDepthsAndDeflate(const QString& dir)
{
    constexpr uint32_t W = 32, H = 24;
    auto sceneRgb = [&](uint32_t x, uint32_t y) -> std::array<double, 3> {
        // 4 flat quadrants in camera-linear space (before WB):
        // With AsShotNeutral = {0.6, 1.0, 0.8}, neutral 0.25 grey has sensor (0.15, 0.25, 0.20)
        const bool top = y < H / 2;
        const bool left = x < W / 2;
        if (top && left) return {0.15, 0.25, 0.20};   // neutral 25% grey
        if (top && !left) return {0.30, 0.20, 0.10};  // warm orange
        if (!top && left) return {0.10, 0.22, 0.32};  // cool blue
        return {0.24, 0.40, 0.32};                    // neutral 40% grey
    };

    auto makeSpec = [&](bool tiled, uint32_t rps, bool be, bool linRaw, uint16_t bps, uint16_t comp,
                        double bl, double wl, bool useLinTbl = false) {
        SynthDng::Spec s;
        s.width = W;
        s.height = H;
        s.tiled = tiled;
        s.tileWidth = 16;
        s.tileLength = 16;
        s.rowsPerStrip = rps;
        s.bigEndian = be;
        s.linearRaw = linRaw;
        s.bitsPerSample = bps;
        s.compression = comp;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {0.6, 1.0, 0.8};
        if (bl > 0.0) s.blackLevel = {bl};
        if (wl > 0.0) s.whiteLevel = {uint32_t(wl)};

        const double effWl = wl > 0.0 ? wl : double((1u << bps) - 1u);
        if (useLinTbl) {
            // 12-bit input mapped linearly to 16-bit via LinearizationTable (x -> x * 16)
            s.linearizationTable.resize(4096);
            for (int i = 0; i < 4096; ++i) s.linearizationTable[size_t(i)] = uint16_t(i * 16);
            s.blackLevel = {512.0};
            s.whiteLevel = {60000u};
        }

        if (linRaw) {
            s.samples.resize(size_t(W) * H * 3);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const auto rgb = sceneRgb(x, y);
                    for (int c = 0; c < 3; ++c)
                        s.samples[(size_t(y) * W + x) * 3 + size_t(c)] = quantize(rgb[size_t(c)], bl, effWl);
                }
            }
        } else {
            s.samples.resize(size_t(W) * H);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const auto rgb = sceneRgb(x, y);
                    const double v = rgb[size_t(cfaColorAt(s.cfaPattern, x, y))];
                    if (useLinTbl) {
                        const double target16 = 512.0 + v * (60000.0 - 512.0);
                        s.samples[size_t(y) * W + x] = uint16_t(std::clamp(std::llround(target16 / 16.0), 0LL, 4095LL));
                    } else {
                        s.samples[size_t(y) * W + x] = quantize(v, bl, effWl);
                    }
                }
            }
        }
        return s;
    };

    // Reference: single-strip 16-bit LE uncompressed CFA with BL=512, WL=60000 (also tested from disk!)
    const QString refPath = dir + "/strip16.dng";
    CHECK(SynthDng::writeFile(refPath, makeSpec(false, 0, false, false, 16, 1, 512.0, 60000.0)));
    const auto ref = RawDevelop::develop(refPath);
    if (!CHECK(ref.ok())) return;
    CHECK(ref.method == RawDevelop::Method::DevelopedCfa);

    // Multi-strip (rowsPerStrip = 8): must be bit-identical (max diff == 0)
    const auto multiStrip = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 8, false, false, 16, 1, 512.0, 60000.0)));
    if (CHECK(multiStrip.ok())) CHECK_EQ(maxImageDiff(ref.image, multiStrip.image), 0);

    // Tiled 16x16 (uncompressed; FFmpeg rejects this, our unpacker handles it): must be bit-identical
    const auto tiled = RawDevelop::developFromMemory(SynthDng::build(makeSpec(true, 0, false, false, 16, 1, 512.0, 60000.0)));
    if (CHECK(tiled.ok())) CHECK_EQ(maxImageDiff(ref.image, tiled.image), 0);

    // Big-endian 16-bit uncompressed (FFmpeg 7.1 has a byte-swap bug here; our unpacker handles it): bit-identical
    const auto bigEnd = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, true, false, 16, 1, 512.0, 60000.0)));
    if (CHECK(bigEnd.ok())) CHECK_EQ(maxImageDiff(ref.image, bigEnd.image), 0);

    // 16-bit LinearRaw 3-sample: centers of all 4 quadrants match CFA within 1 code value
    const auto lin16 = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, true, 16, 1, 512.0, 60000.0)));
    if (CHECK(lin16.ok())) {
        CHECK(lin16.method == RawDevelop::Method::DevelopedLinearRaw);
        for (const QPoint pt : {QPoint(8, 6), QPoint(24, 6), QPoint(8, 18), QPoint(24, 18)}) {
            const QColor a = ref.image.pixelColor(pt);
            const QColor b = lin16.image.pixelColor(pt);
            CHECK(closeRgb(a, b.red(), b.green(), b.blue(), 1));
        }
    }

    // 12-bit 3-sample LinearRaw (phone DNG; FFmpeg rejects bpp=36, our unpacker handles it)
    const auto lin12 = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, true, 12, 1, 64.0, 4000.0)));
    if (CHECK(lin12.ok())) {
        CHECK(lin12.method == RawDevelop::Method::DevelopedLinearRaw);
        for (const QPoint pt : {QPoint(8, 6), QPoint(24, 6), QPoint(8, 18), QPoint(24, 18)}) {
            const QColor a = ref.image.pixelColor(pt);
            const QColor b = lin12.image.pixelColor(pt);
            CHECK(closeRgb(a, b.red(), b.green(), b.blue(), 1));
        }
    }

    // 10-bit and 14-bit uncompressed CFA + 12-bit with LinearizationTable -> all match ref within 1 code value
    const auto cfa10 = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, false, 10, 1, 16.0, 1000.0)));
    const auto cfa14 = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, false, 14, 1, 128.0, 16000.0)));
    const auto cfaLinTbl = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, false, 12, 1, 0.0, 0.0, true)));
    if (CHECK(cfa10.ok() && cfa14.ok() && cfaLinTbl.ok())) {
        for (const QPoint pt : {QPoint(8, 6), QPoint(24, 6), QPoint(8, 18), QPoint(24, 18)}) {
            const QColor r = ref.image.pixelColor(pt);
            CHECK(closeRgb(cfa10.image.pixelColor(pt), r.red(), r.green(), r.blue(), 1));
            CHECK(closeRgb(cfa14.image.pixelColor(pt), r.red(), r.green(), r.blue(), 1));
            CHECK(closeRgb(cfaLinTbl.image.pixelColor(pt), r.red(), r.green(), r.blue(), 1));
        }
    }

    // Deflate-compressed (compression = 8) CFA 16-bit with BL=512, WL=60000 and stark BL=10000, WL=50000:
    // goes through FFmpeg's tiff decoder (which skips dng_blit on Deflate, so RawDevelop applies BL/WL).
    const auto deflateRes = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, false, 16, 8, 512.0, 60000.0)));
    if (CHECK(deflateRes.ok())) {
        CHECK(deflateRes.method == RawDevelop::Method::DevelopedCfa);
        CHECK_EQ(maxImageDiff(ref.image, deflateRes.image), 0);
    }
    // Deflate-compressed (compression = 8) CFA 16-bit with SubIFD (type 13) read straight from disk into AVPacket:
    // exercises direct file->AVPacket read, in-place SubIFD type 13->4 patch, and BL/WL handling on Deflate.
    {
        SynthDng::Spec sDisk = makeSpec(false, 0, false, false, 16, 8, 512.0, 60000.0);
        sDisk.subIfdLayout = true;
        sDisk.subIfdType = 13; // TIFF_IFD -> patched in-place to 4 inside AVPacket
        const QString defPath = dir + "/deflate_subifd13.dng";
        CHECK(SynthDng::writeFile(defPath, sDisk));
        const auto defDisk = RawDevelop::develop(defPath);
        if (CHECK(defDisk.ok())) {
            CHECK(defDisk.method == RawDevelop::Method::DevelopedCfa);
            CHECK_EQ(maxImageDiff(ref.image, defDisk.image), 0);
        }
    }
    const auto deflateStark = RawDevelop::developFromMemory(SynthDng::build(makeSpec(false, 0, false, false, 16, 8, 10000.0, 50000.0)));
    if (CHECK(deflateStark.ok())) {
        CHECK(deflateStark.method == RawDevelop::Method::DevelopedCfa);
        CHECK(maxImageDiff(ref.image, deflateStark.image) <= 1);
    }
}

// 7. Half-resolution 2x2 superpixel path vs full-res: flat patches agree within 1 code value
void testHalfResVsFullRes()
{
    constexpr uint32_t W = 64, H = 48;
    SynthDng::Spec s;
    s.width = W;
    s.height = H;
    s.colorMatrix1 = kXyzD65ToRec709;
    s.asShotNeutral = {1.0, 1.0, 1.0};
    s.samples.resize(size_t(W) * H);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            std::array<double, 3> rgb = {0.18, 0.18, 0.18};
            if (y < H / 2 && x >= W / 2) rgb = {0.45, 0.22, 0.10};
            else if (y >= H / 2 && x < W / 2) rgb = {0.10, 0.30, 0.50};
            else if (y >= H / 2 && x >= W / 2) rgb = {0.70, 0.70, 0.70};
            s.samples[size_t(y) * W + x] = quantize(rgb[size_t(cfaColorAt(s.cfaPattern, x, y))], 0.0, 65535.0);
        }
    }
    const QByteArray bytes = SynthDng::build(s);
    const auto full = RawDevelop::developFromMemory(bytes);
    RawDevelop::Options halfOpt;
    halfOpt.maxSize = QSize(32, 24);
    const auto half = RawDevelop::developFromMemory(bytes, halfOpt);

    if (CHECK(full.ok() && half.ok())) {
        CHECK(!full.halfRes);
        CHECK(half.halfRes);
        CHECK_EQ(full.image.size(), QSize(64, 48));
        CHECK_EQ(half.image.size(), QSize(32, 24));
        for (const QPoint pt : {QPoint(8, 6), QPoint(24, 6), QPoint(8, 18), QPoint(24, 18)}) {
            const QColor cf = full.image.pixelColor(pt.x() * 2, pt.y() * 2);
            const QColor ch = half.image.pixelColor(pt);
            CHECK(closeRgb(ch, cf.red(), cf.green(), cf.blue(), 1));
        }
    }
}

// 8. Fallback to embedded JPEG preview for JPEG XL (compression 52546) and unsupported CFA (X-Trans 6x6)
void testFallbackPreviewForJpegXlAndUnknownCfa(const QString& dir)
{
    auto makePreviewImg = [] {
        QImage img(48, 32, QImage::Format_RGB888);
        img.fill(QColor(210, 40, 40)); // solid red top-left / whole preview
        for (int y = 0; y < 32; ++y)
            for (int x = 24; x < 48; ++x)
                img.setPixelColor(x, y, QColor(40, 200, 40)); // green right half
        return img;
    };

    // JPEG XL compression (52546) with embedded preview + orientation 6 (90 deg CW -> 32x48 upright)
    {
        SynthDng::Spec s;
        s.subIfdLayout = true;
        s.width = 64;
        s.height = 48;
        s.compression = DngMeta::kCompressionJpegXl;
        s.orientation = 6;
        s.previews = {{makePreviewImg(), 1, 0, 95}};
        const QString p = dir + "/jxl_fallback.dng";
        CHECK(SynthDng::writeFile(p, s));

        const auto res = RawDevelop::develop(p);
        if (CHECK(res.ok())) {
            CHECK(res.method == RawDevelop::Method::FallbackPreview);
            CHECK_EQ(res.image.size(), QSize(32, 48));
            // Red left half rotates 90 deg CW -> top half; green right half -> bottom half
            const QColor top = res.image.pixelColor(16, 10);
            const QColor bot = res.image.pixelColor(16, 38);
            CHECK(top.red() > 160 && top.green() < 90);
            CHECK(bot.green() > 150 && bot.red() < 90);
        }
    }

    // X-Trans 6x6 CFA with preview -> FallbackPreview
    {
        SynthDng::Spec s;
        s.subIfdLayout = true;
        s.width = 24;
        s.height = 24;
        s.cfaDim = {6, 6};
        s.previews = {{makePreviewImg(), 1, 0, 95}};
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            CHECK(res.method == RawDevelop::Method::FallbackPreview);
            CHECK_EQ(res.image.size(), QSize(48, 32));
        }
    }

    // JPEG XL compression with NO preview -> Method::Failed
    {
        SynthDng::Spec s;
        s.subIfdLayout = false;
        s.width = 16;
        s.height = 16;
        s.compression = DngMeta::kCompressionJpegXl;
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        CHECK(!res.ok());
        CHECK(res.method == RawDevelop::Method::Failed);
    }
}

// 9. Hostile & truncated inputs: zero sizes, 1x1, 2x2, huge dimensions capped before allocation, truncated strips/tiles,
//    degenerate WhiteLevel <= BlackLevel
void testHostileAndTruncatedInputs()
{
    // Pixel cap matches MediaProbe::decodableStill: (w + 128) * (h + 128) < INT_MAX / 8 (~268.4 MP)
    CHECK(!RawDevelop::withinPixelCap(0, 100));
    CHECK(!RawDevelop::withinPixelCap(100, 0));
    CHECK(RawDevelop::withinPixelCap(1, 1));
    CHECK(RawDevelop::withinPixelCap(6000, 4000));      // 24 MP -> allowed
    CHECK(RawDevelop::withinPixelCap(12000, 8000));     // 96 MP -> allowed
    CHECK(!RawDevelop::withinPixelCap(16384, 16384));   // (16512)^2 = 272.6M >= INT_MAX/8 -> refused
    CHECK(!RawDevelop::withinPixelCap(100000, 100000)); // refused before allocation

    // Crafted DNG claiming 20000x20000 raw (exceeds cap) with tiny file body and no preview -> fails immediately
    {
        QByteArray b("II", 2);
        SynthDng::detail::putU16(b, 42, false);
        SynthDng::detail::putU32(b, 8, false);
        const uint16_t nTags = 8;
        SynthDng::detail::putU16(b, nTags, false);
        auto putTag = [&](uint16_t id, uint16_t type, uint32_t cnt, uint32_t val) {
            SynthDng::detail::putU16(b, id, false);
            SynthDng::detail::putU16(b, type, false);
            SynthDng::detail::putU32(b, cnt, false);
            SynthDng::detail::putU32(b, val, false);
        };
        putTag(0x0100, 4, 1, 20000);       // ImageWidth
        putTag(0x0101, 4, 1, 20000);       // ImageLength
        putTag(0x0102, 3, 1, 16);          // BitsPerSample
        putTag(0x0103, 3, 1, 1);           // Compression = none
        putTag(0x0106, 3, 1, 32803);       // Photometric = CFA
        putTag(0x0111, 4, 1, 200);         // StripOffsets
        putTag(0x0117, 4, 1, 800000000u);  // StripByteCounts
        putTag(0xC612, 1, 4, 0x00000401u); // DNGVersion 1.4.0.0
        SynthDng::detail::putU32(b, 0, false);

        const auto info = DngMeta::readFromMemory(b);
        if (CHECK(info.has_value())) {
            const auto res = RawDevelop::developFromMemory(b, *info);
            CHECK(!res.ok());
            CHECK(res.method == RawDevelop::Method::Failed);
        }
    }

    // ~200-byte DNG claiming 16000x16000 LinearRaw (within pixel cap: 256 MP -> 1.5..3 GB if allocated naively!):
    // decodeUncompressed must validate strip/tile offsets & lengths against the file BEFORE allocating the sample buffer.
    {
        QByteArray b("II", 2);
        SynthDng::detail::putU16(b, 42, false);
        SynthDng::detail::putU32(b, 8, false);
        const uint16_t nTags = 9;
        SynthDng::detail::putU16(b, nTags, false);
        auto putTag = [&](uint16_t id, uint16_t type, uint32_t cnt, uint32_t val) {
            SynthDng::detail::putU16(b, id, false);
            SynthDng::detail::putU16(b, type, false);
            SynthDng::detail::putU32(b, cnt, false);
            SynthDng::detail::putU32(b, val, false);
        };
        const uint32_t bpsOff = 8 + 2 + nTags * 12 + 4;
        putTag(0x0100, 4, 1, 16000);          // ImageWidth
        putTag(0x0101, 4, 1, 16000);          // ImageLength
        putTag(0x0102, 3, 3, bpsOff);         // BitsPerSample = {16, 16, 16}
        putTag(0x0103, 3, 1, 1);              // Compression = none
        putTag(0x0106, 3, 1, 34892);          // Photometric = LinearRaw
        putTag(0x0111, 4, 1, bpsOff + 8);     // StripOffsets
        putTag(0x0115, 3, 1, 3);              // SamplesPerPixel = 3
        putTag(0x0117, 4, 1, 1536000000u);    // StripByteCounts (far past EOF of this ~200 B buffer)
        putTag(0xC612, 1, 4, 0x00000401u);    // DNGVersion 1.4.0.0
        SynthDng::detail::putU32(b, 0, false);
        SynthDng::detail::putU16(b, 16, false);
        SynthDng::detail::putU16(b, 16, false);
        SynthDng::detail::putU16(b, 16, false);

        CHECK(RawDevelop::withinPixelCap(16000, 16000));
        const auto info = DngMeta::readFromMemory(b);
        if (CHECK(info.has_value())) {
#ifdef __linux__
            rusage before{}, after{};
            getrusage(RUSAGE_SELF, &before);
#endif
            QElapsedTimer t;
            t.start();
            const auto res = RawDevelop::developFromMemory(b, *info);
            const qint64 ms = t.elapsed();
            CHECK(!res.ok());
            CHECK(res.method == RawDevelop::Method::Failed);
            CHECK(ms < 100);
#ifdef __linux__
            getrusage(RUSAGE_SELF, &after);
            // Peak RSS delta must stay tiny (no ~1.5-3 GB sample buffer allocation)
            CHECK(after.ru_maxrss - before.ru_maxrss < 64 * 1024);
#endif
        }
    }

    // Zero dimensions in Info -> fails cleanly
    {
        SynthDng::Spec s;
        s.width = 0;
        s.height = 16;
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        CHECK(!res.ok());
    }

    // 1x1 CFA (Malvar & Bilinear) and 1x1 LinearRaw: no OOB, valid 1x1 neutral pixel
    for (int mode = 0; mode < 3; ++mode) {
        SynthDng::Spec s;
        s.width = 1;
        s.height = 1;
        s.linearRaw = (mode == 2);
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.samples = s.linearRaw ? fillLinear(1, 1, {0.50, 0.50, 0.50})
                                : fillCfa(1, 1, s.cfaPattern, {0.50, 0.50, 0.50});
        RawDevelop::Options opt;
        opt.demosaic = (mode == 1) ? RawDevelop::Demosaic::Bilinear : RawDevelop::Demosaic::Malvar;
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s), opt);
        if (CHECK(res.ok())) {
            CHECK_EQ(res.image.size(), QSize(1, 1));
            CHECK(closeRgb(res.image.pixelColor(0, 0), 229, 229, 229, 1));
        }
    }

    // 2x2 CFA -> valid 2x2 neutral image
    {
        SynthDng::Spec s;
        s.width = 2;
        s.height = 2;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {1.0, 1.0, 1.0};
        s.samples = fillCfa(2, 2, s.cfaPattern, {0.50, 0.50, 0.50});
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        if (CHECK(res.ok())) {
            CHECK_EQ(res.image.size(), QSize(2, 2));
            CHECK(closeRgb(res.image.pixelColor(1, 1), 229, 229, 229, 1));
        }
    }

    // Degenerate WhiteLevel <= BlackLevel -> refuses cleanly without divide-by-zero
    {
        SynthDng::Spec s;
        s.width = 8;
        s.height = 8;
        s.blackLevel = {1000.0};
        s.whiteLevel = {1000};
        s.samples.assign(64, 1000);
        const auto res = RawDevelop::developFromMemory(SynthDng::build(s));
        CHECK(!res.ok());
    }

    // Truncated files at various lengths (uncompressed strip, tiled, Deflate): never crash, fail cleanly
    {
        SynthDng::Spec sStrip;
        sStrip.width = 16;
        sStrip.height = 16;
        sStrip.samples = fillCfa(16, 16, sStrip.cfaPattern, {0.30, 0.30, 0.30});
        const QByteArray fullStrip = SynthDng::build(sStrip);
        for (int cut : {0, 8, 64, int(fullStrip.size() / 2), int(fullStrip.size() - 10)}) {
            const auto res = RawDevelop::developFromMemory(fullStrip.left(cut));
            CHECK(!res.ok());
        }

        SynthDng::Spec sTile = sStrip;
        sTile.tiled = true;
        sTile.tileWidth = 8;
        sTile.tileLength = 8;
        const QByteArray fullTile = SynthDng::build(sTile);
        const auto resTile = RawDevelop::developFromMemory(fullTile.left(fullTile.size() - 20));
        CHECK(!resTile.ok());

        SynthDng::Spec sDeflate = sStrip;
        sDeflate.compression = 8;
        const QByteArray fullDef = SynthDng::build(sDeflate);
        const auto resDef = RawDevelop::developFromMemory(fullDef.left(fullDef.size() - 16));
        CHECK(!resDef.ok());
    }
}

// Lossless JPEG chunks (compression 7, our own decoder): pixel-identical to the same sensor data stored uncompressed,
// for every layout cameras use; a damaged chunk gives the preview or a failure, never a partly filled picture
void testLosslessJpeg(const QString& dir)
{
    auto noisy = [](bool linear, uint16_t bits) {
        SynthDng::Spec s;
        s.width = 50; // not a multiple of the tile: edge tiles are written full size
        s.height = 38;
        s.linearRaw = linear;
        s.bitsPerSample = bits;
        s.colorMatrix1 = kXyzD65ToRec709;
        s.asShotNeutral = {0.6, 1.0, 0.8};
        const double top = double((1u << bits) - 1u);
        s.blackLevel = {std::floor(top / 64)};
        s.whiteLevel = {uint32_t(top * 0.95)};
        s.samples.resize(size_t(s.width) * s.height * (linear ? 3 : 1));
        uint32_t r = 12345;
        for (size_t i = 0; i < s.samples.size(); ++i) {
            r = r * 1664525u + 1013904223u;
            s.samples[i] = uint16_t((double(i % 977) / 977.0 * 0.8 + double(r >> 24) / 255.0 * 0.2) * top);
        }
        return s;
    };
    struct Case {
        const char* name;
        bool linear;
        uint16_t bits;
        bool tiled;
        uint32_t tw, th, rps;
        SynthDng::LosslessSpec jpeg;
    };
    const Case cases[] = {
        {"CFA, one strip", false, 14, false, 0, 0, 0, {1, 0, 1, 0}},
        {"CFA, half width x 2 (last strip shorter)", false, 14, false, 0, 0, 16, {6, 0, 2, 0}},
        {"CFA, tiles, half width x 2", false, 12, true, 16, 16, 0, {1, 0, 2, 0}},
        {"CFA, two rows per JPEG line (Mavic 3)", false, 12, true, 32, 16, 0, {1, 0, 1, 64}},
        {"CFA, 16 bit, restart markers", false, 16, true, 16, 16, 0, {4, 5, 2, 0}},
        {"LinearRaw, tiles x 3 (ProRAW)", true, 12, true, 16, 16, 0, {7, 0, 3, 0}},
        {"LinearRaw, strips x 3", true, 14, false, 0, 0, 10, {5, 0, 3, 0}},
        {"LinearRaw, reflowed to 2 components", true, 12, true, 16, 16, 0, {2, 0, 2, 24}},
    };
    for (const Case& c : cases) {
        SynthDng::Spec s = noisy(c.linear, c.bits);
        s.activeArea = {1, 1, s.height, s.width}; // shifted pattern: what FFmpeg got wrong
        s.tiled = c.tiled;
        s.tileWidth = c.tw;
        s.tileLength = c.th;
        s.rowsPerStrip = c.rps;
        s.lossless = c.jpeg;
        const auto ref = RawDevelop::developFromMemory(SynthDng::build(s));
        s.compression = 7;
        const QByteArray bytes = SynthDng::build(s);
        const auto res = RawDevelop::developFromMemory(bytes);
        const bool ok = CHECK(ref.ok() && res.ok()) && CHECK(res.method == ref.method) && CHECK(res.image == ref.image);
        if (!ok) std::printf("  ^ %s\n", c.name);

        const QString path = dir + "/lossless.dng"; // from disk: workers share one file handle
        CHECK(SynthDng::writeFile(path, s));
        CHECK(RawDevelop::develop(path).image == ref.image);
        RawDevelop::Options one;
        one.threads = 1;
        CHECK(RawDevelop::develop(path, one).image == ref.image);
    }

    // One damaged tile: the whole raw is refused
    SynthDng::Spec s = noisy(false, 12);
    s.tiled = true;
    s.compression = 7;
    const QByteArray good = SynthDng::build(s);
    QImage thumb(24, 16, QImage::Format_RGB888);
    thumb.fill(QColor(210, 40, 40));
    SynthDng::Spec withPreview = s;
    withPreview.subIfdLayout = true;
    withPreview.previews = {{thumb, 1, 0, 95}};
    const QByteArray goodPreview = SynthDng::build(withPreview);
    for (const bool preview : {false, true}) {
        const QByteArray file = preview ? goodPreview : good;
        const auto info = DngMeta::readFromMemory(file);
        DngMeta::RawLayout lay;
        if (!CHECK(info && DngMeta::readRawLayoutFromMemory(file, *info, lay)) || !CHECK(lay.chunkOffsets.size() > 5)) return;
        QByteArray bad = file;
        for (uint32_t i = lay.chunkByteCounts[5] / 2; i < lay.chunkByteCounts[5]; ++i)
            bad[qsizetype(lay.chunkOffsets[5] + i)] = '\xFF';
        CHECK(RawDevelop::developFromMemory(file).method == RawDevelop::Method::DevelopedCfa);
        CHECK(RawDevelop::developFromMemory(bad).method
              == (preview ? RawDevelop::Method::FallbackPreview : RawDevelop::Method::Failed));
    }

    // Right TIFF size, JPEG frame too small for the tile
    SynthDng::Spec small = noisy(false, 12);
    small.compression = 7;
    small.lossless.width = 45; // 50 * 38 samples do not divide: the last ones are missing
    CHECK(!RawDevelop::developFromMemory(SynthDng::build(small)).ok());
}

// Crop values beyond int: ignored, not wrapped around into a valid-looking crop
void testCropOutOfRange()
{
    SynthDng::Spec s;
    s.colorMatrix1 = kXyzD65ToRec709;
    s.samples = fillCfa(16, 16, s.cfaPattern, {0.5, 0.5, 0.5});
    const QByteArray bytes = SynthDng::build(s);
    auto info = DngMeta::readFromMemory(bytes);
    if (!CHECK(info.has_value())) return;
    info->hasDefaultCrop = true;
    struct Crop { double x, y, w, h; QSize expected; };
    for (const Crop& c : {Crop{4294967296.0, 0, 8, 8, {16, 16}}, Crop{0, 0, 4294967304.0, 8, {16, 8}},
                          Crop{1e300, 1e300, 8, 8, {16, 16}}, Crop{0, 0, 1e300, 1e300, {16, 16}},
                          Crop{-1e300, 0, 8, 8, {8, 8}}, Crop{4, 4, 8, 8, {8, 8}}}) {
        info->defaultCropOrigin = {c.x, c.y};
        info->defaultCropSize = {c.w, c.h};
        CHECK_EQ(RawDevelop::developFromMemory(bytes, *info).image.size(), c.expected);
    }
}

// 10. 24 MP (6000x4000) synthetic develop timing (printed, NOT checked per spec)
void testBenchmark24Mp()
{
    constexpr uint32_t W = 6000, H = 4000;
    SynthDng::Spec s;
    s.width = W;
    s.height = H;
    s.colorMatrix1 = kXyzD65ToRec709;
    s.asShotNeutral = {0.6, 1.0, 0.8};
    s.samples.resize(size_t(W) * H);
    // Neutral 18% grey sensor readings under AsShotNeutral = {0.6, 1.0, 0.8}
    const uint16_t rowEven[2] = {quantize(0.18 * 0.6, 0.0, 65535.0), quantize(0.18 * 1.0, 0.0, 65535.0)};
    const uint16_t rowOdd[2] = {quantize(0.18 * 1.0, 0.0, 65535.0), quantize(0.18 * 0.8, 0.0, 65535.0)};
    for (uint32_t y = 0; y < H; ++y) {
        uint16_t* dst = s.samples.data() + size_t(y) * W;
        const uint16_t a = (y & 1u) ? rowOdd[0] : rowEven[0];
        const uint16_t b = (y & 1u) ? rowOdd[1] : rowEven[1];
        for (uint32_t x = 0; x < W; x += 2) {
            dst[x] = a;
            dst[x + 1] = b;
        }
    }
    const QByteArray bytes = SynthDng::build(s);
    const auto info = DngMeta::readFromMemory(bytes);
    if (!CHECK(info.has_value())) return;

    QElapsedTimer tFull;
    tFull.start();
    const auto full = RawDevelop::developFromMemory(bytes, *info);
    const qint64 fullMs = tFull.elapsed();

    RawDevelop::Options halfOpt;
    halfOpt.maxSize = QSize(3000, 2000);
    QElapsedTimer tHalf;
    tHalf.start();
    const auto half = RawDevelop::developFromMemory(bytes, *info, halfOpt);
    const qint64 halfMs = tHalf.elapsed();

    std::printf("RawDevelop 24 MP (6000x4000): full Malvar = %lld ms, half-res 2x2 = %lld ms\n",
                (long long)fullMs, (long long)halfMs);
    std::fflush(stdout);

    if (CHECK(full.ok())) {
        CHECK_EQ(full.image.size(), QSize(6000, 4000));
        CHECK(closeRgb(full.image.pixelColor(3000, 2000), 161, 161, 161, 1));
    }
    if (CHECK(half.ok())) {
        CHECK(half.halfRes);
        CHECK_EQ(half.image.size(), QSize(3000, 2000));
        CHECK(closeRgb(half.image.pixelColor(1500, 1000), 161, 161, 161, 1));
    }
}

// Calibration values no camera writes: finite as double, infinite or NaN once multiplied as float. NaN as a table index
// read gigabytes beside the table (crash)
void testAbsurdCalibration()
{
    SynthDng::Spec s;
    s.width = 64;
    s.height = 48;
    s.samples.assign(size_t(s.width) * s.height, 20000);
    s.colorMatrix1 = kXyzD65ToRec709;
    const QByteArray bytes = SynthDng::build(s);
    const auto good = DngMeta::readFromMemory(bytes);
    if (!CHECK(good.has_value())) return;
    const QImage normal = RawDevelop::developFromMemory(bytes, *good).image;
    CHECK(!normal.isNull());
    for (const double huge : {1e34, 1e36, 1e40, 1e300, -1e40}) {
        DngMeta::Info info = *good;
        info.hasForwardMatrix1 = true;
        info.forwardMatrix1 = {huge, 0, 0, 0, huge, 0, 0, 0, huge};
        info.hasBaselineExposure = true;
        info.baselineExposure = 16;
        const auto r = RawDevelop::developFromMemory(bytes, info);
        CHECK_EQ(r.image.size(), normal.size()); // some picture, no crash
        info = *good;
        info.colorMatrix1 = {1 / huge, 0, 0, 0, 1 / huge, 0, 0, 0, 1 / huge};
        CHECK_EQ(RawDevelop::developFromMemory(bytes, info).image.size(), normal.size());
    }
    // The table lookup itself takes any number
    const auto& table = HdrTone::encodeBt1886Table();
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    CHECK_EQ(HdrTone::lookupRoot(table, nan), table.front());
    CHECK_EQ(HdrTone::lookupRoot(table, -inf), table.front());
    CHECK_EQ(HdrTone::lookupRoot(table, inf), table.back());
}

// A few KB of Deflate data that claim a 256 MP picture: refused before the memory for it is taken
void testDeflateBomb()
{
#ifdef __linux__
    SynthDng::Spec s;
    s.width = 64;
    s.height = 48;
    s.compression = 8;
    s.samples.assign(size_t(s.width) * s.height, 20000);
    QByteArray bytes = SynthDng::build(s);
    CHECK(RawDevelop::developFromMemory(bytes).ok());
    int patched = 0;
    for (qsizetype i = 0; i + 12 <= bytes.size(); ++i) { // directory entries: tag, type, count 1, value (little-endian)
        auto* p = reinterpret_cast<uint8_t*>(bytes.data() + i);
        const unsigned tag = p[0] | p[1] << 8, type = p[2] | p[3] << 8, count = p[4] | p[5] << 8 | p[6] << 16 | p[7] << 24;
        const unsigned value = p[8] | p[9] << 8;
        if ((tag != 0x100 && tag != 0x101 && tag != 0x116) || (type != 3 && type != 4) || count != 1 || (value != 64 && value != 48))
            continue;
        p[8] = 16000 & 255, p[9] = 16000 >> 8;
        ++patched;
    }
    CHECK(patched >= 2);
    bytes.append(QByteArray(4 << 20, 'x')); // padding must not make the claim believable
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    const auto r = RawDevelop::developFromMemory(bytes);
    getrusage(RUSAGE_SELF, &after);
    std::printf("deflate bomb: %ld MB more at the peak, method %d\n", (after.ru_maxrss - before.ru_maxrss) / 1024, int(r.method));
    CHECK((after.ru_maxrss - before.ru_maxrss) / 1024 < 100);
    CHECK(!r.ok());
#endif
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("raw_develop");

    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString dir = tmp.path();

    testNeutralAllPhasesAndOrientations();
    testMidGreyAndExposureShoulder();
    testToneMonotone();
    testKnownColorMatrixAndDualIlluminant();
    testWhiteBalanceAndClippedHighlights();
    testOddCropOffsets();
    testStripsTilesLinearRawBitDepthsAndDeflate(dir);
    testHalfResVsFullRes();
    testFallbackPreviewForJpegXlAndUnknownCfa(dir);
    testHostileAndTruncatedInputs();
    testLosslessJpeg(dir);
    testCropOutOfRange();
    testAbsurdCalibration();
    testDeflateBomb();
    testBenchmark24Mp();

    return Check::result();
}
