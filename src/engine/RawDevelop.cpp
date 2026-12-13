// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/RawDevelop.h"

#include "engine/HdrTone.h"
#include "engine/LosslessJpeg.h"
#include "engine/video/Compose.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

namespace RawDevelop {

namespace {

constexpr uint64_t kMaxRawFileBytes = 512ull * 1024 * 1024;
constexpr uint32_t kMaxTileDim = 65536;

// CIE XYZ reference white points (Y = 1.0)
constexpr double kD50Xyz[3] = {0.96422, 1.00000, 0.82521};
constexpr double kD65Xyz[3] = {0.95047, 1.00000, 1.08883};
constexpr double kD50Xy[2] = {0.3457, 0.3585};
constexpr double kD65Xy[2] = {0.3127, 0.3290};

using Mat3 = std::array<double, 9>;
using Vec3 = std::array<double, 3>;

// Bradford chromatic adaptation cone-response matrix and its inverse (DNG 1.4 spec Chapter 6)
constexpr Mat3 kBradford = {
     0.8951,  0.2664, -0.1614,
    -0.7502,  1.7135,  0.0367,
     0.0389, -0.0685,  1.0296,
};

// CIE XYZ (D65) -> linear Rec.709 / sRGB (IEC 61966-2-1 / ITU-R BT.709)
constexpr Mat3 kXyzD65ToRec709 = {
     3.2404542, -1.5371385, -0.4985314,
    -0.9692660,  1.8760108,  0.0415560,
     0.0556434, -0.2040259,  1.0572252,
};

constexpr Mat3 kIdentity = {1, 0, 0, 0, 1, 0, 0, 0, 1};

Vec3 mul(const Mat3& m, const Vec3& v)
{
    return {
        m[0] * v[0] + m[1] * v[1] + m[2] * v[2],
        m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
        m[6] * v[0] + m[7] * v[1] + m[8] * v[2],
    };
}

Mat3 mul(const Mat3& a, const Mat3& b)
{
    Mat3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[size_t(i * 3 + j)] = a[size_t(i * 3 + 0)] * b[size_t(0 * 3 + j)]
                                 + a[size_t(i * 3 + 1)] * b[size_t(1 * 3 + j)]
                                 + a[size_t(i * 3 + 2)] * b[size_t(2 * 3 + j)];
    return r;
}

bool invert3(const Mat3& m, Mat3& inv)
{
    const double c00 = m[4] * m[8] - m[5] * m[7];
    const double c01 = -(m[3] * m[8] - m[5] * m[6]);
    const double c02 = m[3] * m[7] - m[4] * m[6];
    const double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    if (!std::isfinite(det) || std::abs(det) < 1e-12) return false;
    const double id = 1.0 / det;
    inv[0] = c00 * id;
    inv[1] = -(m[1] * m[8] - m[2] * m[7]) * id;
    inv[2] = (m[1] * m[5] - m[2] * m[4]) * id;
    inv[3] = c01 * id;
    inv[4] = (m[0] * m[8] - m[2] * m[6]) * id;
    inv[5] = -(m[0] * m[5] - m[2] * m[3]) * id;
    inv[6] = c02 * id;
    inv[7] = -(m[0] * m[7] - m[1] * m[6]) * id;
    inv[8] = (m[0] * m[4] - m[1] * m[3]) * id;
    for (double v : inv)
        if (!std::isfinite(v)) return false;
    return true;
}

bool allFinite(const Mat3& m)
{
    for (double v : m)
        if (!std::isfinite(v)) return false;
    return true;
}

// Bradford chromatic adaptation matrix from source white XYZ to destination white XYZ
Mat3 bradfordAdapt(const Vec3& srcWhite, const Vec3& dstWhite)
{
    Mat3 bfdInv{};
    if (!invert3(kBradford, bfdInv)) return kIdentity;
    const Vec3 srcCone = mul(kBradford, srcWhite);
    const Vec3 dstCone = mul(kBradford, dstWhite);
    for (int i = 0; i < 3; ++i)
        if (std::abs(srcCone[size_t(i)]) < 1e-12) return kIdentity;
    const Mat3 scale = {
        dstCone[0] / srcCone[0], 0, 0,
        0, dstCone[1] / srcCone[1], 0,
        0, 0, dstCone[2] / srcCone[2],
    };
    return mul(bfdInv, mul(scale, kBradford));
}

Mat3 xyzD50ToRec709()
{
    static const Mat3 m = mul(kXyzD65ToRec709, bradfordAdapt({kD50Xyz[0], kD50Xyz[1], kD50Xyz[2]},
                                                            {kD65Xyz[0], kD65Xyz[1], kD65Xyz[2]}));
    return m;
}

// EXIF LightSource / DNG CalibrationIlluminant code -> correlated colour temperature (Kelvin), 0 if unknown
double illuminantTemp(uint16_t code)
{
    switch (code) {
    case 1: return 5500.0;  // Daylight
    case 2: return 4200.0;  // Fluorescent
    case 3: return 2856.0;  // Tungsten
    case 4: return 5500.0;  // Flash
    case 9: return 5500.0;  // Fine weather
    case 10: return 6500.0; // Cloudy weather
    case 11: return 7500.0; // Shade
    case 12: return 6400.0; // Daylight fluorescent
    case 13: return 5000.0; // Day white fluorescent
    case 14: return 4200.0; // Cool white fluorescent
    case 15: return 3450.0; // White fluorescent
    case 16: return 2950.0; // Warm white fluorescent
    case 17: return 2856.0; // Standard light A
    case 18: return 4874.0; // Standard light B
    case 19: return 6774.0; // Standard light C
    case 20: return 5503.0; // D55
    case 21: return 6504.0; // D65
    case 22: return 7504.0; // D75
    case 23: return 5003.0; // D50
    case 24: return 3200.0; // ISO studio tungsten
    default: return 0.0;
    }
}

Vec3 xyToXyz(double x, double y)
{
    y = std::max(y, 1e-6);
    return {x / y, 1.0, (1.0 - x - y) / y};
}

std::array<double, 2> xyzToXy(const Vec3& xyz)
{
    const double s = xyz[0] + xyz[1] + xyz[2];
    if (!std::isfinite(s) || std::abs(s) < 1e-12) return {kD50Xy[0], kD50Xy[1]};
    return {std::clamp(xyz[0] / s, 0.01, 0.99), std::clamp(xyz[1] / s, 0.01, 0.99)};
}

// McCamy's cubic approximation from CIE (x, y) to CCT (Kelvin), clamped to valid photographic range
double xyToCct(double x, double y)
{
    const double denom = 0.1858 - y;
    if (std::abs(denom) < 1e-6) return 5003.0;
    const double n = (x - 0.3320) / denom;
    const double cct = ((449.0 * n + 3525.0) * n + 6823.3) * n + 5520.33;
    return std::isfinite(cct) ? std::clamp(cct, 1500.0, 25000.0) : 5003.0;
}

// Interpolates two calibration matrices linearly in inverse temperature (1/CCT) per DNG 1.4 spec Chapter 6
Mat3 interpolateByCct(const Mat3& m1, bool has2, const Mat3& m2, double t1, double t2, double cct)
{
    if (!has2 || t1 <= 0.0 || t2 <= 0.0 || std::abs(t1 - t2) < 1.0) return m1;
    const double invT = 1.0 / std::clamp(cct, 1500.0, 25000.0);
    const double inv1 = 1.0 / t1;
    const double inv2 = 1.0 / t2;
    const double g = std::clamp((invT - inv2) / (inv1 - inv2), 0.0, 1.0);
    Mat3 out{};
    for (size_t i = 0; i < 9; ++i) out[i] = g * m1[i] + (1.0 - g) * m2[i];
    return out;
}

// Tone of a photo: linear luminance with the exposure applied -> display luminance. Monotone, 0 -> 0, peak -> 1.
// 1. Sensor white (peak = 2^BaselineExposure) becomes 1.0, also for the negative exposures most cameras write:
//    identity up to a knee, above it a rational curve that leaves the knee with slope 1.
// 2. The S-curve every camera applies, on the code value c = luminance^(1/2.4): c^a / (c^a + m * (1 - c)^a).
//    a and m are fitted to the camera JPEGs of seven DNGs (Apple, DJI, Google, Pentax, Ricoh); 18 % grey -> code 161.
double photoTone(double y, double peak)
{
    if (y <= 0.0) return 0.0;
    if (y >= peak) return 1.0;
    const double knee = peak >= 1.0 ? 0.6 : 0.25 * peak;
    if (y > knee) {
        const double slope = (peak - knee) / (1.0 - knee);
        const double x = (y - knee) / (peak - knee);
        y = knee + (1.0 - knee) * (x * slope / (1.0 + (slope - 1.0) * x));
    }
    constexpr double a = 1.45, m = 0.55;
    const double c = std::min(1.0, std::pow(y, 1.0 / HdrTone::kDisplayGamma));
    const double up = std::pow(c, a);
    return std::pow(up / (up + m * std::pow(1.0 - c, a)), HdrTone::kDisplayGamma);
}

// Camera JPEGs are 1.2 .. 1.6 times more colourful than the plain matrix on the same DNGs; more than this pushes
// already strong colours (candle light, deep sky) out of gamut
constexpr double kPhotoSaturation = 1.25;

struct ColorPlan {
    std::array<float, 3> wbGain{1.0f, 1.0f, 1.0f};       // normalized so min(wbGain) == 1.0 (clip ceiling = 1.0)
    float mat[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; // WB camera RGB -> linear Rec.709 * 2^BaselineExposure
    // photoTone(y) / y over sqrt(y / peak), read with HdrTone::lookupRoot
    std::array<float, HdrTone::kRootSteps + 1> toneGain{};
    float invPeak = 1.0f;
};

// Derives white-balance gains and the combined WB-camera -> linear Rec.709 matrix (including BaselineExposure).
// Highlight protection: wbGain is normalized by max(cameraNeutral) so min(wbGain) == 1.0; clamping each WB-scaled
// channel to [0, 1] caps all channels at the white-balanced minimum so clipped highlights stay neutral white.
ColorPlan buildColorPlan(const DngMeta::Info& info)
{
    ColorPlan plan;
    const double t1 = illuminantTemp(info.calibrationIlluminant1);
    const double t2 = illuminantTemp(info.calibrationIlluminant2);

    Mat3 ab = kIdentity;
    if (info.hasAnalogBalance) {
        bool ok = true;
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(info.analogBalance[size_t(i)]) || info.analogBalance[size_t(i)] <= 1e-6) ok = false;
        if (ok) ab = {info.analogBalance[0], 0, 0, 0, info.analogBalance[1], 0, 0, 0, info.analogBalance[2]};
    }

    auto validNeutral = [](const Vec3& n) {
        return std::isfinite(n[0]) && std::isfinite(n[1]) && std::isfinite(n[2])
            && n[0] > 1e-6 && n[1] > 1e-6 && n[2] > 1e-6;
    };

    Vec3 camNeutral = {1.0, 1.0, 1.0};
    std::array<double, 2> wbXy = {kD65Xy[0], kD65Xy[1]};

    if (info.hasAsShotNeutral && validNeutral(info.asShotNeutral)) {
        camNeutral = info.asShotNeutral;
        if (info.hasColorMatrix1 && allFinite(info.colorMatrix1)) {
            wbXy = {kD50Xy[0], kD50Xy[1]};
            constexpr int kMaxIter = 16;
            for (int iter = 0; iter < kMaxIter; ++iter) {
                const double cct = xyToCct(wbXy[0], wbXy[1]);
                const Mat3 cm = interpolateByCct(info.colorMatrix1, info.hasColorMatrix2 && allFinite(info.colorMatrix2),
                                                 info.colorMatrix2, t1, t2, cct);
                Mat3 camToXyz{};
                if (!invert3(mul(ab, cm), camToXyz)) break;
                const auto nextXy = xyzToXy(mul(camToXyz, camNeutral));
                const double diff = std::abs(nextXy[0] - wbXy[0]) + std::abs(nextXy[1] - wbXy[1]);
                wbXy = nextXy;
                if (diff < 1e-7) break;
            }
        }
    } else if (info.hasAsShotWhiteXY && std::isfinite(info.asShotWhiteXY[0]) && std::isfinite(info.asShotWhiteXY[1])
               && info.asShotWhiteXY[0] > 0.01 && info.asShotWhiteXY[1] > 0.01
               && info.asShotWhiteXY[0] + info.asShotWhiteXY[1] < 0.99) {
        wbXy = info.asShotWhiteXY;
        if (info.hasColorMatrix1 && allFinite(info.colorMatrix1)) {
            const double cct = xyToCct(wbXy[0], wbXy[1]);
            const Mat3 cm = interpolateByCct(info.colorMatrix1, info.hasColorMatrix2 && allFinite(info.colorMatrix2),
                                             info.colorMatrix2, t1, t2, cct);
            const Vec3 cand = mul(mul(ab, cm), xyToXyz(wbXy[0], wbXy[1]));
            if (validNeutral(cand)) camNeutral = cand;
        }
    } else if (info.hasColorMatrix1 && allFinite(info.colorMatrix1)) {
        // No AsShotNeutral / AsShotWhiteXY: treat (1, 1, 1) as camera neutral and solve its illuminant chromaticity
        wbXy = {kD50Xy[0], kD50Xy[1]};
        constexpr int kMaxIter = 16;
        for (int iter = 0; iter < kMaxIter; ++iter) {
            const double cct = xyToCct(wbXy[0], wbXy[1]);
            const Mat3 cm = interpolateByCct(info.colorMatrix1, info.hasColorMatrix2 && allFinite(info.colorMatrix2),
                                             info.colorMatrix2, t1, t2, cct);
            Mat3 camToXyz{};
            if (!invert3(mul(ab, cm), camToXyz)) break;
            const auto nextXy = xyzToXy(mul(camToXyz, camNeutral));
            const double diff = std::abs(nextXy[0] - wbXy[0]) + std::abs(nextXy[1] - wbXy[1]);
            wbXy = nextXy;
            if (diff < 1e-7) break;
        }
    }

    const double maxN = std::max({camNeutral[0], camNeutral[1], camNeutral[2]});
    const Vec3 refNeutral = {camNeutral[0] / maxN, camNeutral[1] / maxN, camNeutral[2] / maxN};
    for (int i = 0; i < 3; ++i)
        plan.wbGain[size_t(i)] = float(1.0 / refNeutral[size_t(i)]);

    const double cct = xyToCct(wbXy[0], wbXy[1]);
    Mat3 wbCamToRec709 = kIdentity;

    if (info.hasForwardMatrix1 && allFinite(info.forwardMatrix1)) {
        // ForwardMatrix maps WB-balanced camera RGB directly to CIE XYZ D50 (FM * {1,1,1} == D50_XYZ)
        const Mat3 fm = interpolateByCct(info.forwardMatrix1, info.hasForwardMatrix2 && allFinite(info.forwardMatrix2),
                                         info.forwardMatrix2, t1, t2, cct);
        const Mat3 cand = mul(xyzD50ToRec709(), fm);
        if (allFinite(cand)) wbCamToRec709 = cand;
    } else if (info.hasColorMatrix1 && allFinite(info.colorMatrix1)) {
        const Mat3 cm = interpolateByCct(info.colorMatrix1, info.hasColorMatrix2 && allFinite(info.colorMatrix2),
                                         info.colorMatrix2, t1, t2, cct);
        Mat3 camToXyz{};
        if (invert3(mul(ab, cm), camToXyz)) {
            const Vec3 wbXyz = xyToXyz(wbXy[0], wbXy[1]);
            const Mat3 adapt = bradfordAdapt(wbXyz, {kD50Xyz[0], kD50Xyz[1], kD50Xyz[2]});
            const Mat3 camToXyz50 = mul(adapt, camToXyz);
            const Mat3 diagRef = {refNeutral[0], 0, 0, 0, refNeutral[1], 0, 0, 0, refNeutral[2]};
            const Mat3 wbToXyz50 = mul(camToXyz50, diagRef);
            // Scale so WB white (1, 1, 1) has Y == 1.0 (D50 white), matching DNG SDK exposure normalization
            const Vec3 white50 = mul(wbToXyz50, Vec3{1.0, 1.0, 1.0});
            if (std::isfinite(white50[1]) && white50[1] > 1e-6) {
                Mat3 normXyz50 = wbToXyz50;
                for (double& v : normXyz50) v /= white50[1];
                const Mat3 cand = mul(xyzD50ToRec709(), normXyz50);
                if (allFinite(cand)) wbCamToRec709 = cand;
            }
        }
    }

    const double ev = (info.hasBaselineExposure && std::isfinite(info.baselineExposure))
                          ? std::clamp(info.baselineExposure, -16.0, 16.0)
                          : 0.0;
    const double expScale = std::exp2(ev);
    plan.invPeak = float(1.0 / expScale);
    for (int i = 1; i <= HdrTone::kRootSteps; ++i) { // [0] stays 0: the curve starts flat
        const double root = double(i) / HdrTone::kRootSteps;
        const double y = root * root * expScale;
        plan.toneGain[size_t(i)] = float(photoTone(y, expScale) / y);
    }
    // Saturation around the luminance: greys and luminance stay exactly the same
    const Mat3 plain = wbCamToRec709;
    for (int c = 0; c < 3; ++c) {
        double luma = 0.0;
        for (int r = 0; r < 3; ++r) luma += HdrTone::kLuma709[r] * plain[size_t(r * 3 + c)];
        for (int r = 0; r < 3; ++r)
            wbCamToRec709[size_t(r * 3 + c)] = luma + kPhotoSaturation * (plain[size_t(r * 3 + c)] - luma);
    }
    // Fold 1/65535 into the 3x3 matrix so demosaic and LinearRaw work directly on 0..65535 uint16_t samples
    // without an extra per-pixel float division.
    const double u16Scale = expScale / 65535.0;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            plan.mat[r][c] = float(wbCamToRec709[size_t(r * 3 + c)] * u16Scale);
    // Calibration values no camera writes (damaged or made up): finite as double, but infinite or NaN in the pixel loop's
    // floats. Then no colour conversion rather than a black or random picture
    const bool sane = std::all_of(wbCamToRec709.begin(), wbCamToRec709.end(),
                                  [](double v) { return std::isfinite(v) && std::abs(v) < 1e6; });
    if (!sane)
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) plan.mat[r][c] = r == c ? float(u16Scale) : 0.0f;
    return plan;
}

// Parity of Red pixels in a 2x2 RGB Bayer mosaic (in raw sensor coordinates after ActiveArea shift)
struct BayerOrigin {
    int rRow = 0;
    int rCol = 0;
};

bool bayerOriginOf(DngMeta::CfaPattern pat, BayerOrigin& out)
{
    switch (pat) {
    case DngMeta::CfaPattern::Rggb: out = {0, 0}; return true;
    case DngMeta::CfaPattern::Bggr: out = {1, 1}; return true;
    case DngMeta::CfaPattern::Grbg: out = {0, 1}; return true;
    case DngMeta::CfaPattern::Gbrg: out = {1, 0}; return true;
    default: return false;
    }
}

// Per DNG spec (and dcraw/LibRaw/rawspeed), CFAPattern and BlackLevelRepeatDim start at ActiveArea top-left,
// not at raw sensor origin (0, 0). Convert once to raw sensor coordinates here and use everywhere.
inline BayerOrigin shiftBayerToRaw(BayerOrigin activeBo, int actX, int actY)
{
    return {activeBo.rRow ^ (actY & 1), activeBo.rCol ^ (actX & 1)};
}

inline int posMod(int v, int m)
{
    const int r = v % m;
    return r < 0 ? r + m : r;
}

inline int cfaChannel(const BayerOrigin& bo, int x, int y)
{
    const bool rr = (y & 1) == bo.rRow;
    const bool rc = (x & 1) == bo.rCol;
    if (rr && rc) return 0;   // R
    if (!rr && !rc) return 2; // B
    return 1;                 // G
}

int threadRows(int width, int height, int threads)
{
    if (threads == 1) return height;
    const int rows = std::max(1, 65536 / std::max(1, width));
    if (threads > 1) return std::max(rows, (height + threads - 1) / threads);
    return rows;
}

// Unpacks `count` uncompressed integer samples of bit depth 8/10/12/14/16 into `dst`.
// Caller guarantees `src` has at least `(count * bps + 7) / 8` readable bytes.
void unpackBits(const uint8_t* src, size_t count, uint16_t bps, bool bigEndian, uint16_t* dst)
{
    if (bps == 16) {
        if (bigEndian) {
            for (size_t i = 0; i < count; ++i)
                dst[i] = uint16_t((uint16_t(src[2 * i]) << 8) | src[2 * i + 1]);
        } else {
            for (size_t i = 0; i < count; ++i)
                dst[i] = uint16_t(src[2 * i] | (uint16_t(src[2 * i + 1]) << 8));
        }
        return;
    }
    if (bps == 8) {
        for (size_t i = 0; i < count; ++i) dst[i] = src[i];
        return;
    }
    if (bps == 12) {
        size_t i = 0;
        const uint8_t* p = src;
        for (; i + 1 < count; i += 2, p += 3) {
            dst[i] = uint16_t((uint16_t(p[0]) << 4) | (p[1] >> 4));
            dst[i + 1] = uint16_t((uint16_t(p[1] & 0x0Fu) << 8) | p[2]);
        }
        if (i < count) dst[i] = uint16_t((uint16_t(p[0]) << 4) | (p[1] >> 4));
        return;
    }
    // 10-bit or 14-bit MSB-first packed stream (TIFF 6.0 / DNG)
    uint32_t acc = 0;
    int bits = 0;
    size_t pos = 0;
    const uint32_t mask = (1u << bps) - 1u;
    for (size_t i = 0; i < count; ++i) {
        while (bits < bps) {
            acc = (acc << 8) | src[pos++];
            bits += 8;
        }
        bits -= bps;
        dst[i] = uint16_t((acc >> bits) & mask);
    }
}

struct ByteSource {
    QFile* file = nullptr;
    const uint8_t* mem = nullptr;
    uint64_t size = 0;

    bool readChunk(uint64_t offset, uint64_t len, std::vector<uint8_t>& buf, const uint8_t*& ptr) const
    {
        if (len == 0 || offset > size || len > size - offset) return false;
        if (mem) {
            ptr = mem + offset;
            return true;
        }
        if (!file || len > kMaxRawFileBytes || offset > uint64_t(std::numeric_limits<qint64>::max())
            || len > uint64_t(std::numeric_limits<qint64>::max()))
            return false;
        buf.resize(size_t(len));
        if (!file->seek(qint64(offset))) return false;
        uint64_t got = 0;
        while (got < len) {
            const qint64 n = file->read(reinterpret_cast<char*>(buf.data() + got), qint64(len - got));
            if (n <= 0) return false;
            got += uint64_t(n);
        }
        ptr = buf.data();
        return true;
    }
};

inline uint16_t toU16(float norm)
{
    return uint16_t(std::clamp(norm, 0.0f, 1.0f) * 65535.0f + 0.5f);
}

struct DecodedRaw {
    int width = 0;
    int height = 0;
    int channels = 0; // 1 = CFA Bayer, 3 = LinearRaw RGB
    BayerOrigin rawBo{}; // Bayer Red parity already shifted to raw sensor coordinates
    std::vector<uint16_t> samples; // WB-applied, anti-magenta clipped, scaled to 0..65535 (halves RAM vs float)
};

// Compression 7 holds either lossless (SOF3: raw data of nearly every camera) or lossy JPEG. The first chunk tells.
bool isLosslessJpeg(const ByteSource& src, const DngMeta::RawLayout& layout)
{
    if (layout.chunkOffsets.empty() || layout.chunkByteCounts.empty()) return false;
    constexpr uint64_t kHeader = 256 * 1024; // the frame header comes early, only tables and comments precede it
    std::vector<uint8_t> buf;
    const uint8_t* ptr = nullptr;
    const uint64_t len = std::min<uint64_t>(layout.chunkByteCounts[0], kHeader);
    return src.readChunk(layout.chunkOffsets[0], len, buf, ptr) && LosslessJpeg::isLossless(ptr, size_t(len));
}

// Our own path: uncompressed (8/10/12/14/16-bit, LE/BE) or lossless JPEG (`jpeg`) strips or tiles, applying
// LinearizationTable, BlackLevel, WhiteLevel, white balance, and anti-magenta highlight clipping in one pass.
bool decodeChunks(const ByteSource& src, const DngMeta::Info& info, const DngMeta::RawLayout& layout, bool jpeg,
                  const ColorPlan& plan, int actX, int actY, int threads, DecodedRaw& out)
{
    const DngMeta::Ifd* raw = info.raw();
    if (!raw || !withinPixelCap(raw->width, raw->height)) return false;
    if (layout.planarConfig != 1) return false;
    const uint16_t bps = raw->bitDepth();
    if (jpeg ? (bps < 8 || bps > 16) : (bps != 8 && bps != 10 && bps != 12 && bps != 14 && bps != 16)) return false;

    const bool isCfa = raw->isCfa();
    const bool isLin = raw->isLinearRaw();
    if (!isCfa && !isLin) return false;

    const int spp = int(raw->samplesPerPixel);
    if (isCfa && spp != 1) return false;
    if (isLin && spp != 3 && spp != 1) return false;

    BayerOrigin activeBo{};
    if (isCfa && !bayerOriginOf(info.cfaPattern, activeBo)) return false;
    const BayerOrigin bo = shiftBayerToRaw(activeBo, actX, actY);

    const int W = int(raw->width);
    const int H = int(raw->height);
    const auto& linTbl = layout.linearizationTable;
    double defaultWhite = double((1u << bps) - 1u);
    if (!linTbl.empty()) {
        const uint16_t tblMax = *std::max_element(linTbl.begin(), linTbl.end());
        if (tblMax > 0) defaultWhite = double(tblMax);
    }

    // Precompute black/white normalization parameters (fail cleanly on degenerate WL <= BL)
    const int blRepR = std::max<int>(1, info.blackLevelRepeatDim[0]);
    const int blRepC = std::max<int>(1, info.blackLevelRepeatDim[1]);
    double cfaBl[4] = {};
    float cfaScale[4] = {};
    float linBl[3] = {};
    float linScale[3] = {};
    if (isCfa) {
        const double wl = info.whiteLevelCount > 0 ? info.whiteLevel[0] : defaultWhite;
        for (int i = 0; i < 4; ++i) {
            const double bl = i < info.blackLevelCount ? info.blackLevel[size_t(i)]
                                                       : (info.blackLevelCount > 0 ? info.blackLevel[0] : 0.0);
            if (!std::isfinite(bl) || !std::isfinite(wl) || wl <= bl) return false;
            cfaBl[i] = bl;
            cfaScale[i] = float(1.0 / (wl - bl));
        }
    } else {
        for (int c = 0; c < 3; ++c) {
            const double bl = c < info.blackLevelCount ? info.blackLevel[size_t(c)]
                                                       : (info.blackLevelCount > 0 ? info.blackLevel[0] : 0.0);
            const double wl = c < info.whiteLevelCount ? info.whiteLevel[size_t(c)]
                                                       : (info.whiteLevelCount > 0 ? info.whiteLevel[0] : defaultWhite);
            if (!std::isfinite(bl) || !std::isfinite(wl) || wl <= bl) return false;
            linBl[c] = float(bl);
            linScale[c] = float(1.0 / (wl - bl));
        }
    }

    const size_t nChunks = std::min(layout.chunkOffsets.size(), layout.chunkByteCounts.size());
    if (nChunks == 0) return false;

    // Validate EVERY required strip/tile offset and byte count against the file BEFORE allocating the sample buffer
    // (a hostile ~1 KB file claiming 16000x16000 LinearRaw must be rejected with zero large allocation).
    // Lossless JPEG takes at least one bit per sample.
    auto chunkFits = [&](uint64_t off, uint64_t len, size_t samples, size_t packedBytes) -> bool {
        return len >= std::max<size_t>(1, jpeg ? samples / 8 : packedBytes) && len <= kMaxRawFileBytes && off <= src.size && len <= src.size - off;
    };

    uint32_t tileNx = 0, tileNy = 0, rps = 0, nStrips = 0;
    size_t tileRowSamples = 0, tileAlignedRowBytes = 0, tileTotalAligned = 0, tileTotalPacked = 0;
    size_t stripRowSamples = 0, stripAlignedRowBytes = 0;

    if (raw->tiled) {
        const uint32_t tw = raw->tileWidth;
        const uint32_t th = raw->tileLength;
        if (tw == 0 || th == 0 || tw > kMaxTileDim || th > kMaxTileDim || !withinPixelCap(tw, th))
            return false;
        tileNx = (raw->width + tw - 1) / tw;
        tileNy = (raw->height + th - 1) / th;
        const uint64_t needed = uint64_t(tileNx) * tileNy;
        if (needed == 0 || needed > nChunks) return false;
        tileRowSamples = size_t(tw) * size_t(spp);
        tileAlignedRowBytes = (tileRowSamples * bps + 7) / 8;
        tileTotalAligned = tileAlignedRowBytes * th;
        tileTotalPacked = (tileRowSamples * th * bps + 7) / 8;
        for (size_t idx = 0; idx < size_t(needed); ++idx)
            if (!chunkFits(layout.chunkOffsets[idx], layout.chunkByteCounts[idx], tileRowSamples * th, tileTotalPacked))
                return false;
    } else {
        rps = (raw->rowsPerStrip > 0 && raw->rowsPerStrip < raw->height) ? raw->rowsPerStrip : raw->height;
        nStrips = (raw->height + rps - 1) / rps;
        if (nStrips == 0 || nStrips > nChunks) return false;
        stripRowSamples = size_t(W) * size_t(spp);
        stripAlignedRowBytes = (stripRowSamples * bps + 7) / 8;
        for (uint32_t s = 0; s < nStrips; ++s) {
            const int y0 = int(s * rps);
            const int stripH = std::min<int>(int(rps), H - y0);
            const size_t totalPacked = (stripRowSamples * size_t(stripH) * bps + 7) / 8;
            if (!chunkFits(layout.chunkOffsets[s], layout.chunkByteCounts[s], stripRowSamples * size_t(stripH), totalPacked))
                return false;
        }
    }

    const int outCh = isCfa ? 1 : 3;
    out.width = W;
    out.height = H;
    out.channels = outCh;
    out.rawBo = bo;
    out.samples.resize(size_t(W) * H * size_t(outCh));

    const bool hasLin = !linTbl.empty();
    const size_t linMax = hasLin ? linTbl.size() - 1 : 0;

    auto convertRow = [&](const uint16_t* rowU16, int dstX, int dstY, int copyW) {
        if (isCfa) {
            uint16_t* dst = out.samples.data() + size_t(dstY) * W + dstX;
            const int rPhase = posMod(dstY - actY, blRepR) * blRepC;
            const float gainEven = plan.wbGain[size_t(cfaChannel(bo, dstX, dstY))];
            const float gainOdd = plan.wbGain[size_t(cfaChannel(bo, dstX + 1, dstY))];
            for (int i = 0; i < copyW; ++i) {
                uint16_t v = rowU16[i];
                if (hasLin) v = linTbl[std::min<size_t>(v, linMax)];
                const int bIdx = (rPhase + posMod(dstX + i - actX, blRepC)) & 3;
                const float norm = std::clamp((float(v) - float(cfaBl[bIdx])) * cfaScale[bIdx], 0.0f, 1.0f);
                const float g = (i & 1) ? gainOdd : gainEven;
                dst[i] = toU16(norm * g);
            }
        } else if (spp == 3) {
            uint16_t* dst = out.samples.data() + (size_t(dstY) * W + dstX) * 3;
            for (int i = 0; i < copyW; ++i) {
                for (int c = 0; c < 3; ++c) {
                    uint16_t v = rowU16[i * 3 + c];
                    if (hasLin) v = linTbl[std::min<size_t>(v, linMax)];
                    const float norm = std::clamp((float(v) - linBl[c]) * linScale[c], 0.0f, 1.0f);
                    dst[i * 3 + c] = toU16(norm * plan.wbGain[size_t(c)]);
                }
            }
        } else {
            // 1-sample monochrome LinearRaw
            uint16_t* dst = out.samples.data() + (size_t(dstY) * W + dstX) * 3;
            for (int i = 0; i < copyW; ++i) {
                uint16_t v = rowU16[i];
                if (hasLin) v = linTbl[std::min<size_t>(v, linMax)];
                const uint16_t q = toU16((float(v) - linBl[0]) * linScale[0]);
                dst[i * 3 + 0] = q;
                dst[i * 3 + 1] = q;
                dst[i * 3 + 2] = q;
            }
        }
    };

    if (jpeg) {
        // The samples of a chunk are one continuous stream whose JPEG width and components often differ from the TIFF's
        // (CFA: half width x 2; Mavic 3: two rows per JPEG line), so only the total counts. Edge tiles are full size, a
        // last strip may be. Chunks decode in parallel; a worker holds no more than one of them.
        const size_t rowSamples = raw->tiled ? tileRowSamples : stripRowSamples;
        const size_t fullRows = raw->tiled ? raw->tileLength : rps;
        const int count = int(raw->tiled ? tileNx * tileNy : nStrips);
        std::mutex fileLock;
        std::atomic<bool> failed{false};
        Compose::forRows(count, threads == 1 ? count : 1, [&](int first, int last) {
            std::vector<uint8_t> buf;
            for (int i = first; i < last && !failed; ++i) {
                const uint8_t* ptr = nullptr;
                const uint64_t len = layout.chunkByteCounts[size_t(i)];
                bool got;
                {
                    const std::lock_guard<std::mutex> lock(fileLock);
                    got = src.readChunk(layout.chunkOffsets[size_t(i)], len, buf, ptr);
                }
                const auto pic = got ? LosslessJpeg::decode(ptr, size_t(len), rowSamples * fullRows) : std::nullopt;
                const int x0 = raw->tiled ? int(uint32_t(i) % tileNx * raw->tileWidth) : 0;
                const int y0 = int(raw->tiled ? uint32_t(i) / tileNx * raw->tileLength : uint32_t(i) * rps);
                const int rows = std::min(int(fullRows), H - y0);
                if (!pic || pic->samples.size() < rowSamples * size_t(rows)) {
                    failed = true;
                    return;
                }
                const int copyW = raw->tiled ? std::min(int(raw->tileWidth), W - x0) : W;
                const auto convert = [&](int r0, int r1) {
                    for (int r = r0; r < r1; ++r) convertRow(pic->samples.data() + size_t(r) * rowSamples, x0, y0 + r, copyW);
                };
                if (count == 1) Compose::forRows(rows, threadRows(W, rows, threads), convert);
                else convert(0, rows);
            }
        });
        return !failed;
    }

    std::vector<uint8_t> chunkBuf;

    if (raw->tiled) {
        const uint32_t tw = raw->tileWidth;
        const uint32_t th = raw->tileLength;
        std::vector<uint16_t> tileU16;
        for (uint32_t ty = 0; ty < tileNy; ++ty) {
            for (uint32_t tx = 0; tx < tileNx; ++tx) {
                const size_t idx = size_t(ty) * tileNx + tx;
                const uint64_t off = layout.chunkOffsets[idx];
                const uint64_t len = layout.chunkByteCounts[idx];
                const uint8_t* ptr = nullptr;
                if (len < tileTotalPacked || !src.readChunk(off, len, chunkBuf, ptr)) return false;

                const int dstX = int(tx * tw);
                const int dstY0 = int(ty * th);
                const int copyW = std::min<int>(int(tw), W - dstX);
                const int copyH = std::min<int>(int(th), H - dstY0);

                if (len >= tileTotalAligned) {
                    tileU16.resize(tileRowSamples);
                    for (int r = 0; r < copyH; ++r) {
                        unpackBits(ptr + size_t(r) * tileAlignedRowBytes, tileRowSamples, bps, info.bigEndian, tileU16.data());
                        convertRow(tileU16.data(), dstX, dstY0 + r, copyW);
                    }
                } else {
                    tileU16.resize(tileRowSamples * th);
                    unpackBits(ptr, tileRowSamples * th, bps, info.bigEndian, tileU16.data());
                    for (int r = 0; r < copyH; ++r)
                        convertRow(tileU16.data() + size_t(r) * tileRowSamples, dstX, dstY0 + r, copyW);
                }
            }
        }
        return true;
    }

    // Strips
    for (uint32_t s = 0; s < nStrips; ++s) {
        const int y0 = int(s * rps);
        const int stripH = std::min<int>(int(rps), H - y0);
        const size_t totalAligned = stripAlignedRowBytes * size_t(stripH);
        const size_t totalPacked = (stripRowSamples * size_t(stripH) * bps + 7) / 8;

        const uint64_t off = layout.chunkOffsets[s];
        const uint64_t len = layout.chunkByteCounts[s];
        const uint8_t* ptr = nullptr;
        if (len < totalPacked || !src.readChunk(off, len, chunkBuf, ptr)) return false;

        if (len >= totalAligned) {
            // Parallelize across rows when this strip is large enough to benefit (e.g. single-strip 24 MP)
            Compose::forRows(stripH, threadRows(W, stripH, threads), [&](int r0, int r1) {
                std::vector<uint16_t> rowU16(stripRowSamples);
                for (int r = r0; r < r1; ++r) {
                    unpackBits(ptr + size_t(r) * stripAlignedRowBytes, stripRowSamples, bps, info.bigEndian, rowU16.data());
                    convertRow(rowU16.data(), 0, y0 + r, W);
                }
            });
        } else {
            std::vector<uint16_t> stripU16(stripRowSamples * size_t(stripH));
            unpackBits(ptr, stripRowSamples * size_t(stripH), bps, info.bigEndian, stripU16.data());
            for (int r = 0; r < stripH; ++r)
                convertRow(stripU16.data() + size_t(r) * stripRowSamples, 0, y0 + r, W);
        }
    }
    return true;
}

// FFmpeg 7.1's tiff decoder rejects SubIFDs (0x014A) with type TIFF_IFD (13) while accepting TIFF_LONG (4).
// Patching that 2-byte type field in place inside the AVPacket buffer lets SubIFD-based compressed DNGs decode cleanly.
void patchSubIfdsTypeForFfmpeg(uint8_t* p, uint64_t sz, bool be)
{
    if (!p || sz < 14) return;
    auto rd16 = [&](uint64_t o) -> uint16_t {
        return be ? uint16_t((uint16_t(p[o]) << 8) | p[o + 1]) : uint16_t(p[o] | (uint16_t(p[o + 1]) << 8));
    };
    auto rd32 = [&](uint64_t o) -> uint32_t {
        return be ? (uint32_t(p[o]) << 24) | (uint32_t(p[o + 1]) << 16) | (uint32_t(p[o + 2]) << 8) | p[o + 3]
                  : uint32_t(p[o]) | (uint32_t(p[o + 1]) << 8) | (uint32_t(p[o + 2]) << 16) | (uint32_t(p[o + 3]) << 24);
    };
    const uint64_t ifd0 = rd32(4);
    if (ifd0 < 8 || ifd0 + 2 > sz) return;
    const uint32_t count = std::min<uint32_t>(rd16(ifd0), 1024);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t e = ifd0 + 2 + uint64_t(i) * 12;
        if (e + 12 > sz) break;
        if (rd16(e) == 0x014A && rd16(e + 2) == 13) {
            if (be) {
                p[e + 2] = 0;
                p[e + 3] = 4;
            } else {
                p[e + 2] = 4;
                p[e + 3] = 0;
            }
            break;
        }
    }
}

bool cfaFromPixFmt(AVPixelFormat fmt, DngMeta::CfaPattern& pat, bool& is16, bool& isBe)
{
    isBe = false;
    switch (fmt) {
    case AV_PIX_FMT_BAYER_RGGB16LE: pat = DngMeta::CfaPattern::Rggb; is16 = true;  isBe = false; return true;
    case AV_PIX_FMT_BAYER_RGGB16BE: pat = DngMeta::CfaPattern::Rggb; is16 = true;  isBe = true;  return true;
    case AV_PIX_FMT_BAYER_BGGR16LE: pat = DngMeta::CfaPattern::Bggr; is16 = true;  isBe = false; return true;
    case AV_PIX_FMT_BAYER_BGGR16BE: pat = DngMeta::CfaPattern::Bggr; is16 = true;  isBe = true;  return true;
    case AV_PIX_FMT_BAYER_GRBG16LE: pat = DngMeta::CfaPattern::Grbg; is16 = true;  isBe = false; return true;
    case AV_PIX_FMT_BAYER_GRBG16BE: pat = DngMeta::CfaPattern::Grbg; is16 = true;  isBe = true;  return true;
    case AV_PIX_FMT_BAYER_GBRG16LE: pat = DngMeta::CfaPattern::Gbrg; is16 = true;  isBe = false; return true;
    case AV_PIX_FMT_BAYER_GBRG16BE: pat = DngMeta::CfaPattern::Gbrg; is16 = true;  isBe = true;  return true;
    case AV_PIX_FMT_BAYER_RGGB8:    pat = DngMeta::CfaPattern::Rggb; is16 = false; return true;
    case AV_PIX_FMT_BAYER_BGGR8:    pat = DngMeta::CfaPattern::Bggr; is16 = false; return true;
    case AV_PIX_FMT_BAYER_GRBG8:    pat = DngMeta::CfaPattern::Grbg; is16 = false; return true;
    case AV_PIX_FMT_BAYER_GBRG8:    pat = DngMeta::CfaPattern::Gbrg; is16 = false; return true;
    default: return false;
    }
}

// Decodes compressed raw (Deflate, lossy JPEG; lossless JPEG has its own path, see decodeChunks) through FFmpeg's libavcodec tiff decoder.
// Reads straight into a single AVPacket (patching SubIFDs type 13->4 in place) to avoid duplicating multi-MB files.
// Contract (verified by test_dng_meta & test_raw_develop):
// - Lossy JPEG / DNG paths through dng_decode_*: FFmpeg ALREADY applies LinearizationTable, BlackLevel,
//   and WhiteLevel and scales samples linearly to 0..65535 -- NEVER apply them a second time.
// - Deflate (8 / 32946): FFmpeg 7.1's tiff_unpack_strip skips dng_blit and returns raw unscaled sensor samples,
//   so we apply LinearizationTable (if present) and BlackLevel/WhiteLevel ourselves.
bool decodeWithFfmpeg(const QString& path, const QByteArray* mem, const DngMeta::Info& info, const ColorPlan& plan,
                      int actX, int actY, int threads, DecodedRaw& out)
{
    const DngMeta::Ifd* raw = info.raw();
    if (!raw || !withinPixelCap(raw->width, raw->height)) return false;

    const bool applyLevels = (raw->compression == DngMeta::kCompressionDeflate
                              || raw->compression == DngMeta::kCompressionAdobeDeflate);
    std::vector<uint16_t> linTbl;
    double cfaBl[4] = {}, linBl[3] = {};
    float cfaScale[4] = {}, linScale[3] = {};
    const int blRepR = std::max<int>(1, info.blackLevelRepeatDim[0]);
    const int blRepC = std::max<int>(1, info.blackLevelRepeatDim[1]);

    if (applyLevels) {
        if (info.hasLinearizationTable) {
            DngMeta::RawLayout lay;
            const bool gotLay = mem ? DngMeta::readRawLayoutFromMemory(*mem, info, lay)
                                    : DngMeta::readRawLayout(path, info, lay);
            if (gotLay) linTbl = std::move(lay.linearizationTable);
        }
        const uint16_t bps = raw->bitDepth() > 0 ? raw->bitDepth() : 16;
        double defaultWhite = double((1u << std::min<uint16_t>(bps, 16)) - 1u);
        if (!linTbl.empty()) {
            const uint16_t tblMax = *std::max_element(linTbl.begin(), linTbl.end());
            if (tblMax > 0) defaultWhite = double(tblMax);
        }
        if (raw->isCfa()) {
            const double wl = info.whiteLevelCount > 0 ? info.whiteLevel[0] : defaultWhite;
            for (int i = 0; i < 4; ++i) {
                const double bl = i < info.blackLevelCount ? info.blackLevel[size_t(i)]
                                                           : (info.blackLevelCount > 0 ? info.blackLevel[0] : 0.0);
                if (!std::isfinite(bl) || !std::isfinite(wl) || wl <= bl) return false;
                cfaBl[i] = bl;
                cfaScale[i] = float(1.0 / (wl - bl));
            }
        } else {
            for (int c = 0; c < 3; ++c) {
                const double bl = c < info.blackLevelCount ? info.blackLevel[size_t(c)]
                                                           : (info.blackLevelCount > 0 ? info.blackLevel[0] : 0.0);
                const double wl = c < info.whiteLevelCount ? info.whiteLevel[size_t(c)]
                                                           : (info.whiteLevelCount > 0 ? info.whiteLevel[0] : defaultWhite);
                if (!std::isfinite(bl) || !std::isfinite(wl) || wl <= bl) return false;
                linBl[c] = bl;
                linScale[c] = float(1.0 / (wl - bl));
            }
        }
    }
    const bool hasLin = !linTbl.empty();
    const size_t linMax = hasLin ? linTbl.size() - 1 : 0;

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_TIFF);
    if (!codec) return false;

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!pkt || !frame) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        return false;
    }

    // Load file bytes directly into the AVPacket once (no intermediate QByteArray copies)
    bool loaded = false;
    if (mem) {
        const uint64_t sz = uint64_t(mem->size());
        if (sz > 0 && sz <= kMaxRawFileBytes && sz <= uint64_t(INT_MAX) && av_new_packet(pkt, int(sz)) == 0) {
            std::memcpy(pkt->data, mem->constData(), size_t(sz));
            loaded = true;
        }
    } else {
        const QFileInfo fi(path);
        const qint64 fsz = fi.isFile() ? fi.size() : 0;
        if (fsz > 0 && uint64_t(fsz) <= kMaxRawFileBytes && fsz <= INT_MAX) {
            QFile f(path);
            if (f.open(QIODevice::ReadOnly) && av_new_packet(pkt, int(fsz)) == 0) {
                qint64 got = 0;
                while (got < fsz) {
                    const qint64 n = f.read(reinterpret_cast<char*>(pkt->data + got), fsz - got);
                    if (n <= 0) break;
                    got += n;
                }
                loaded = (got == fsz);
            }
        }
    }
    // Deflate reaches 1032:1 at most, JPEG less: a small file claiming a huge picture is refused before FFmpeg and we take
    // gigabytes for it (the uncompressed and lossless paths check their byte counts as well)
    if (loaded) {
        const uint64_t bits = raw->width * uint64_t(raw->height) * std::max<uint64_t>(1, raw->samplesPerPixel)
                              * std::max<uint64_t>(1, raw->bitDepth());
        // The picture's own bytes count, not padding or a preview beside them
        uint64_t data = uint64_t(pkt->size);
        if (raw->totalDataBytes > 0) data = std::min<uint64_t>(data, raw->totalDataBytes);
        loaded = bits / 8 / 1040 <= data;
    }
    if (!loaded) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        return false;
    }

    patchSubIfdsTypeForFfmpeg(pkt->data, uint64_t(pkt->size), info.bigEndian);

    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (!dec) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        return false;
    }
    if (threads > 0) dec->thread_count = threads;
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        return false;
    }

    bool gotFrame = false;
    if (avcodec_send_packet(dec, pkt) >= 0) {
        if (avcodec_receive_frame(dec, frame) >= 0) gotFrame = true;
        else if (avcodec_send_packet(dec, nullptr) >= 0 && avcodec_receive_frame(dec, frame) >= 0) gotFrame = true;
    }

    bool ok = false;
    if (gotFrame && frame->width > 0 && frame->height > 0 && withinPixelCap(uint64_t(frame->width), uint64_t(frame->height))) {
        const int W = frame->width;
        const int H = frame->height;
        const auto fmt = AVPixelFormat(frame->format);
        DngMeta::CfaPattern cfaPat = DngMeta::CfaPattern::None;
        bool is16 = false, isBe = false;

        if (raw->isCfa() && cfaFromPixFmt(fmt, cfaPat, is16, isBe)) {
            // Confirm FFmpeg decoded the full-res raw IFD rather than an IFD0 preview
            if (W == int(raw->width) && H == int(raw->height)) {
                BayerOrigin activeBo{};
                if (bayerOriginOf(cfaPat, activeBo)) {
                    // FFmpeg's Bayer pixel format comes straight from the CFAPattern tag unshifted: apply ActiveArea shift
                    const BayerOrigin bo = shiftBayerToRaw(activeBo, actX, actY);
                    out.width = W;
                    out.height = H;
                    out.channels = 1;
                    out.rawBo = bo;
                    out.samples.resize(size_t(W) * H);
                    const float invMax = is16 ? (1.0f / 65535.0f) : (1.0f / 255.0f);
                    Compose::forRows(H, threadRows(W, H, threads), [&](int r0, int r1) {
                        for (int y = r0; y < r1; ++y) {
                            const uint8_t* srcRow = frame->data[0] + size_t(y) * size_t(frame->linesize[0]);
                            uint16_t* dstRow = out.samples.data() + size_t(y) * W;
                            const float g0 = plan.wbGain[size_t(cfaChannel(bo, 0, y))];
                            const float g1 = plan.wbGain[size_t(cfaChannel(bo, 1, y))];
                            const int rPhase = posMod(y - actY, blRepR) * blRepC;
                            if (is16) {
                                for (int x = 0; x < W; ++x) {
                                    uint16_t s = isBe ? uint16_t((uint16_t(srcRow[2 * x]) << 8) | srcRow[2 * x + 1])
                                                      : uint16_t(srcRow[2 * x] | (uint16_t(srcRow[2 * x + 1]) << 8));
                                    float norm;
                                    if (applyLevels) {
                                        if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                        const int bIdx = (rPhase + posMod(x - actX, blRepC)) & 3;
                                        norm = std::clamp((float(s) - float(cfaBl[bIdx])) * cfaScale[bIdx], 0.0f, 1.0f);
                                    } else {
                                        norm = float(s) * invMax;
                                    }
                                    dstRow[x] = toU16(norm * ((x & 1) ? g1 : g0));
                                }
                            } else {
                                for (int x = 0; x < W; ++x) {
                                    uint16_t s = srcRow[x];
                                    float norm;
                                    if (applyLevels) {
                                        if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                        const int bIdx = (rPhase + posMod(x - actX, blRepC)) & 3;
                                        norm = std::clamp((float(s) - float(cfaBl[bIdx])) * cfaScale[bIdx], 0.0f, 1.0f);
                                    } else {
                                        norm = float(s) * invMax;
                                    }
                                    dstRow[x] = toU16(norm * ((x & 1) ? g1 : g0));
                                }
                            }
                        }
                    });
                    ok = true;
                }
            }
        } else if (raw->isLinearRaw() && W == int(raw->width) && H == int(raw->height)) {
            const bool rgb48 = (fmt == AV_PIX_FMT_RGB48LE || fmt == AV_PIX_FMT_RGB48BE);
            const bool rgb24 = (fmt == AV_PIX_FMT_RGB24);
            const bool gray16 = (fmt == AV_PIX_FMT_GRAY16LE || fmt == AV_PIX_FMT_GRAY16BE);
            const bool gray8 = (fmt == AV_PIX_FMT_GRAY8);
            if (rgb48 || rgb24 || gray16 || gray8) {
                isBe = (fmt == AV_PIX_FMT_RGB48BE || fmt == AV_PIX_FMT_GRAY16BE);
                const float invMax = (rgb48 || gray16) ? (1.0f / 65535.0f) : (1.0f / 255.0f);
                out.width = W;
                out.height = H;
                out.channels = 3;
                out.rawBo = {};
                out.samples.resize(size_t(W) * H * 3);
                Compose::forRows(H, threadRows(W, H, threads), [&](int r0, int r1) {
                    for (int y = r0; y < r1; ++y) {
                        const uint8_t* srcRow = frame->data[0] + size_t(y) * size_t(frame->linesize[0]);
                        uint16_t* dstRow = out.samples.data() + size_t(y) * W * 3;
                        if (rgb48) {
                            for (int x = 0; x < W; ++x) {
                                for (int c = 0; c < 3; ++c) {
                                    const uint8_t* p = srcRow + (x * 3 + c) * 2;
                                    uint16_t s = isBe ? uint16_t((uint16_t(p[0]) << 8) | p[1])
                                                      : uint16_t(p[0] | (uint16_t(p[1]) << 8));
                                    float norm;
                                    if (applyLevels) {
                                        if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                        norm = std::clamp((float(s) - float(linBl[c])) * linScale[c], 0.0f, 1.0f);
                                    } else {
                                        norm = float(s) * invMax;
                                    }
                                    dstRow[x * 3 + c] = toU16(norm * plan.wbGain[size_t(c)]);
                                }
                            }
                        } else if (rgb24) {
                            for (int x = 0; x < W; ++x)
                                for (int c = 0; c < 3; ++c) {
                                    uint16_t s = srcRow[x * 3 + c];
                                    float norm;
                                    if (applyLevels) {
                                        if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                        norm = std::clamp((float(s) - float(linBl[c])) * linScale[c], 0.0f, 1.0f);
                                    } else {
                                        norm = float(s) * invMax;
                                    }
                                    dstRow[x * 3 + c] = toU16(norm * plan.wbGain[size_t(c)]);
                                }
                        } else if (gray16) {
                            for (int x = 0; x < W; ++x) {
                                uint16_t s = isBe ? uint16_t((uint16_t(srcRow[2 * x]) << 8) | srcRow[2 * x + 1])
                                                  : uint16_t(srcRow[2 * x] | (uint16_t(srcRow[2 * x + 1]) << 8));
                                float v;
                                if (applyLevels) {
                                    if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                    v = (float(s) - float(linBl[0])) * linScale[0];
                                } else {
                                    v = float(s) * invMax;
                                }
                                const uint16_t q = toU16(v);
                                dstRow[x * 3 + 0] = dstRow[x * 3 + 1] = dstRow[x * 3 + 2] = q;
                            }
                        } else {
                            for (int x = 0; x < W; ++x) {
                                uint16_t s = srcRow[x];
                                float v;
                                if (applyLevels) {
                                    if (hasLin) s = linTbl[std::min<size_t>(s, linMax)];
                                    v = (float(s) - float(linBl[0])) * linScale[0];
                                } else {
                                    v = float(s) * invMax;
                                }
                                const uint16_t q = toU16(v);
                                dstRow[x * 3 + 0] = dstRow[x * 3 + 1] = dstRow[x * 3 + 2] = q;
                            }
                        }
                    }
                });
                ok = true;
            }
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    return ok;
}

// Mirror coordinate inside [lo, hi] preserving Bayer parity at borders (falls back to clamp for < 3 px)
inline int mirrorCoord(int v, int lo, int hi)
{
    if (v < lo) v = lo + (lo - v);
    else if (v > hi) v = hi - (v - hi);
    return std::clamp(v, lo, hi);
}

// Matrix -> photo tone on the luminance -> HdrTone::desaturateToGamut -> BT.1886 encode LUT -> RGBA8888
inline void finishPixel(const ColorPlan& plan, const std::array<float, HdrTone::kRootSteps + 1>& enc,
                        float r, float g, float b, uint8_t* dst)
{
    float rgb[3] = {
        plan.mat[0][0] * r + plan.mat[0][1] * g + plan.mat[0][2] * b,
        plan.mat[1][0] * r + plan.mat[1][1] * g + plan.mat[1][2] * b,
        plan.mat[2][0] * r + plan.mat[2][1] * g + plan.mat[2][2] * b,
    };
    const float y = float(HdrTone::kLuma709[0]) * rgb[0] + float(HdrTone::kLuma709[1]) * rgb[1]
                  + float(HdrTone::kLuma709[2]) * rgb[2];
    if (!(y > 0.0f)) { // (NaN too)
        dst[0] = dst[1] = dst[2] = 0;
        dst[3] = 255;
        return;
    }
    const float gain = HdrTone::lookupRoot(plan.toneGain, y * plan.invPeak);
    const float mapped = y * gain;
    rgb[0] *= gain;
    rgb[1] *= gain;
    rgb[2] *= gain;
    HdrTone::desaturateToGamut(rgb, mapped);
    dst[0] = uint8_t(HdrTone::lookupRoot(enc, rgb[0]) * 255.0f + 0.5f);
    dst[1] = uint8_t(HdrTone::lookupRoot(enc, rgb[1]) * 255.0f + 0.5f);
    dst[2] = uint8_t(HdrTone::lookupRoot(enc, rgb[2]) * 255.0f + 0.5f);
    dst[3] = 255;
}

struct CropBox {
    int actX = 0, actY = 0, actW = 0, actH = 0;
    int cropX = 0, cropY = 0, cropW = 0, cropH = 0;
};

CropBox computeCropBox(const DngMeta::Info& info, int rawW, int rawH)
{
    CropBox b{0, 0, rawW, rawH, 0, 0, rawW, rawH};
    if (info.hasActiveArea) {
        const uint32_t top = info.activeArea[0], left = info.activeArea[1];
        const uint32_t bot = info.activeArea[2], right = info.activeArea[3];
        if (left < right && top < bot && right <= uint32_t(rawW) && bot <= uint32_t(rawH)) {
            b.actX = int(left);
            b.actY = int(top);
            b.actW = int(right - left);
            b.actH = int(bot - top);
            b.cropX = b.actX;
            b.cropY = b.actY;
            b.cropW = b.actW;
            b.cropH = b.actH;
        }
    }
    if (info.hasDefaultCrop) {
        const double oxD = info.defaultCropOrigin[0], oyD = info.defaultCropOrigin[1];
        const double cwD = info.defaultCropSize[0], chD = info.defaultCropSize[1];
        if (std::isfinite(oxD) && std::isfinite(oyD) && std::isfinite(cwD) && std::isfinite(chD)) {
            // Clamp as double: a value beyond int must not wrap around (or be undefined) on conversion
            auto toInt = [](double v) { return int(std::lround(std::clamp(v, 0.0, 1e9))); };
            const int ox = toInt(oxD), oy = toInt(oyD), cw = toInt(cwD), ch = toInt(chD);
            if (cw > 0 && ch > 0 && ox < b.actW && oy < b.actH) {
                b.cropX = b.actX + ox;
                b.cropY = b.actY + oy;
                b.cropW = std::min(cw, b.actW - ox);
                b.cropH = std::min(ch, b.actH - oy);
            }
        }
    }
    return b;
}

bool shouldUseHalfRes(int cropW, int cropH, uint16_t orientation, const QSize& maxSize)
{
    if (!maxSize.isValid() || maxSize.isEmpty()) return false;
    const int halfW = cropW / 2;
    const int halfH = cropH / 2;
    if (halfW < 1 || halfH < 1) return false;
    const bool swapped = orientation >= 5 && orientation <= 8;
    const QSize uprightFull = swapped ? QSize(cropH, cropW) : QSize(cropW, cropH);
    if (uprightFull.width() <= maxSize.width() && uprightFull.height() <= maxSize.height()) return false;
    const QSize target = uprightFull.scaled(maxSize, Qt::KeepAspectRatio);
    const QSize uprightHalf = swapped ? QSize(halfH, halfW) : QSize(halfW, halfH);
    return uprightHalf.width() >= target.width() && uprightHalf.height() >= target.height();
}

// Half-resolution 2x2 superpixel Bayer path: each 2x2 block contains 1 R, 2 G, 1 B even for odd crop offsets
QImage developCfaHalfRes(const DecodedRaw& raw, const CropBox& box, const BayerOrigin& bo, const ColorPlan& plan,
                         int threads)
{
    const int outW = box.cropW / 2;
    const int outH = box.cropH / 2;
    if (outW <= 0 || outH <= 0) return {};
    QImage img(outW, outH, QImage::Format_RGBA8888);
    if (img.isNull()) return {};

    const int W = raw.width;
    const uint16_t* s = raw.samples.data();
    const auto& enc = HdrTone::encodeBt1886Table();

    // Determine R, G1, G2, B positions within every 2x2 quad starting at (cropX + 2*x, cropY + 2*y)
    const bool rTop = (box.cropY & 1) == bo.rRow;
    const bool rLeft = (box.cropX & 1) == bo.rCol;
    // Quad offsets in row0/row1: q00 = row0[0], q01 = row0[1], q10 = row1[0], q11 = row1[1]
    const int rIdx = (rTop ? 0 : 2) + (rLeft ? 0 : 1);
    const int bIdx = 3 - rIdx;
    const int g1Idx = (rTop ? 0 : 2) + (rLeft ? 1 : 0);
    const int g2Idx = (rTop ? 2 : 0) + (rLeft ? 0 : 1);

    Compose::forRows(outH, threadRows(outW, outH, threads), [&](int y0, int y1) {
        for (int oy = y0; oy < y1; ++oy) {
            const int sy = box.cropY + oy * 2;
            const uint16_t* row0 = s + size_t(sy) * W + box.cropX;
            const uint16_t* row1 = s + size_t(sy + 1) * W + box.cropX;
            uint8_t* dst = img.scanLine(oy);
            for (int ox = 0; ox < outW; ++ox, row0 += 2, row1 += 2, dst += 4) {
                const float q[4] = {float(row0[0]), float(row0[1]), float(row1[0]), float(row1[1])};
                const float r = q[rIdx];
                const float g = 0.5f * (q[g1Idx] + q[g2Idx]);
                const float b = q[bIdx];
                finishPixel(plan, enc, r, g, b, dst);
            }
        }
    });
    return img;
}

// Full-resolution Bayer demosaic (Bilinear or Malvar-He-Cutler) fused with matrix + photo tone + BT.1886 encode
QImage developCfaFull(const DecodedRaw& raw, const CropBox& box, const BayerOrigin& bo, const ColorPlan& plan,
                      Demosaic method, int threads)
{
    const int outW = box.cropW;
    const int outH = box.cropH;
    if (outW <= 0 || outH <= 0) return {};
    QImage img(outW, outH, QImage::Format_RGBA8888);
    if (img.isNull()) return {};

    const int W = raw.width;
    const uint16_t* s = raw.samples.data();
    const auto& enc = HdrTone::encodeBt1886Table();
    const int xLo = box.actX, xHi = box.actX + box.actW - 1;
    const int yLo = box.actY, yHi = box.actY + box.actH - 1;

    auto at = [&](int sx, int sy) -> float {
        return float(s[size_t(mirrorCoord(sy, yLo, yHi)) * W + mirrorCoord(sx, xLo, xHi)]);
    };

    auto demosaicOneBorder = [&](int sx, int sy, float& r, float& g, float& b) {
        const bool rr = (sy & 1) == bo.rRow;
        const bool rc = (sx & 1) == bo.rCol;
        const float c = at(sx, sy);
        if (method == Demosaic::Bilinear) {
            if (rr && rc) {
                r = c;
                g = 0.25f * (at(sx, sy - 1) + at(sx, sy + 1) + at(sx - 1, sy) + at(sx + 1, sy));
                b = 0.25f * (at(sx - 1, sy - 1) + at(sx + 1, sy - 1) + at(sx - 1, sy + 1) + at(sx + 1, sy + 1));
            } else if (!rr && !rc) {
                b = c;
                g = 0.25f * (at(sx, sy - 1) + at(sx, sy + 1) + at(sx - 1, sy) + at(sx + 1, sy));
                r = 0.25f * (at(sx - 1, sy - 1) + at(sx + 1, sy - 1) + at(sx - 1, sy + 1) + at(sx + 1, sy + 1));
            } else if (rr) {
                g = c;
                r = 0.5f * (at(sx - 1, sy) + at(sx + 1, sy));
                b = 0.5f * (at(sx, sy - 1) + at(sx, sy + 1));
            } else {
                g = c;
                r = 0.5f * (at(sx, sy - 1) + at(sx, sy + 1));
                b = 0.5f * (at(sx - 1, sy) + at(sx + 1, sy));
            }
            return;
        }
        // Malvar-He-Cutler (2004) 5x5 gradient-corrected linear demosaicing
        const float n = at(sx, sy - 1), so = at(sx, sy + 1), w = at(sx - 1, sy), e = at(sx + 1, sy);
        const float n2 = at(sx, sy - 2), s2 = at(sx, sy + 2), w2 = at(sx - 2, sy), e2 = at(sx + 2, sy);
        const float nw = at(sx - 1, sy - 1), ne = at(sx + 1, sy - 1), sw = at(sx - 1, sy + 1), se = at(sx + 1, sy + 1);
        if (rr && rc) {
            r = c;
            g = (4.0f * c + 2.0f * (n + so + w + e) - (n2 + s2 + w2 + e2)) * 0.125f;
            b = (6.0f * c + 2.0f * (nw + ne + sw + se) - 1.5f * (n2 + s2 + w2 + e2)) * 0.125f;
        } else if (!rr && !rc) {
            b = c;
            g = (4.0f * c + 2.0f * (n + so + w + e) - (n2 + s2 + w2 + e2)) * 0.125f;
            r = (6.0f * c + 2.0f * (nw + ne + sw + se) - 1.5f * (n2 + s2 + w2 + e2)) * 0.125f;
        } else if (rr) {
            g = c;
            const float diag = nw + ne + sw + se;
            r = (5.0f * c + 4.0f * (w + e) - (diag + w2 + e2) + 0.5f * (n2 + s2)) * 0.125f;
            b = (5.0f * c + 4.0f * (n + so) - (diag + n2 + s2) + 0.5f * (w2 + e2)) * 0.125f;
        } else {
            g = c;
            const float diag = nw + ne + sw + se;
            r = (5.0f * c + 4.0f * (n + so) - (diag + n2 + s2) + 0.5f * (w2 + e2)) * 0.125f;
            b = (5.0f * c + 4.0f * (w + e) - (diag + w2 + e2) + 0.5f * (n2 + s2)) * 0.125f;
        }
        r = std::clamp(r, 0.0f, 65535.0f);
        g = std::clamp(g, 0.0f, 65535.0f);
        b = std::clamp(b, 0.0f, 65535.0f);
    };

    const int margin = (method == Demosaic::Malvar) ? 2 : 1;
    const int oxInner0 = std::clamp(xLo + margin - box.cropX, 0, outW);
    const int oxInner1 = std::clamp(xHi - margin + 1 - box.cropX, oxInner0, outW);

    Compose::forRows(outH, threadRows(outW, outH, threads), [&](int y0, int y1) {
        for (int oy = y0; oy < y1; ++oy) {
            const int sy = box.cropY + oy;
            uint8_t* dstRow = img.scanLine(oy);
            const bool innerRow = (sy >= yLo + margin && sy <= yHi - margin && oxInner0 < oxInner1);

            if (!innerRow) {
                for (int ox = 0; ox < outW; ++ox) {
                    float r, g, b;
                    demosaicOneBorder(box.cropX + ox, sy, r, g, b);
                    finishPixel(plan, enc, r, g, b, dstRow + ox * 4);
                }
                continue;
            }

            // Left border
            for (int ox = 0; ox < oxInner0; ++ox) {
                float r, g, b;
                demosaicOneBorder(box.cropX + ox, sy, r, g, b);
                finishPixel(plan, enc, r, g, b, dstRow + ox * 4);
            }

            // Interior fast path: no bounds checks, 2-pixel unrolled pairs so column parity is constant
            int ox = oxInner0;
            if (((box.cropX + ox) & 1) != bo.rCol) {
                float r, g, b;
                demosaicOneBorder(box.cropX + ox, sy, r, g, b);
                finishPixel(plan, enc, r, g, b, dstRow + ox * 4);
                ++ox;
            }

            const bool isRRow = (sy & 1) == bo.rRow;
            const int sxStart = box.cropX + ox;
            const uint16_t* r0 = s + size_t(sy) * W + sxStart;
            const uint16_t* rM1 = r0 - W;
            const uint16_t* rP1 = r0 + W;
            uint8_t* dst = dstRow + ox * 4;

            if (method == Demosaic::Bilinear) {
                if (isRRow) {
                    for (; ox + 1 < oxInner1; ox += 2, r0 += 2, rM1 += 2, rP1 += 2, dst += 8) {
                        // Pixel 0: R
                        const float rA = float(r0[0]);
                        const float gA = 0.25f * float(int(rM1[0]) + rP1[0] + r0[-1] + r0[1]);
                        const float bA = 0.25f * float(int(rM1[-1]) + rM1[1] + rP1[-1] + rP1[1]);
                        finishPixel(plan, enc, rA, gA, bA, dst);
                        // Pixel 1: G on R row
                        const float rB = 0.5f * float(int(r0[0]) + r0[2]);
                        const float gB = float(r0[1]);
                        const float bB = 0.5f * float(int(rM1[1]) + rP1[1]);
                        finishPixel(plan, enc, rB, gB, bB, dst + 4);
                    }
                } else {
                    for (; ox + 1 < oxInner1; ox += 2, r0 += 2, rM1 += 2, rP1 += 2, dst += 8) {
                        // Pixel 0: G on B row
                        const float rA = 0.5f * float(int(rM1[0]) + rP1[0]);
                        const float gA = float(r0[0]);
                        const float bA = 0.5f * float(int(r0[-1]) + r0[1]);
                        finishPixel(plan, enc, rA, gA, bA, dst);
                        // Pixel 1: B
                        const float rB = 0.25f * float(int(rM1[0]) + rM1[2] + rP1[0] + rP1[2]);
                        const float gB = 0.25f * float(int(rM1[1]) + rP1[1] + r0[0] + r0[2]);
                        const float bB = float(r0[1]);
                        finishPixel(plan, enc, rB, gB, bB, dst + 4);
                    }
                }
            } else {
                const uint16_t* rM2 = r0 - 2 * W;
                const uint16_t* rP2 = r0 + 2 * W;
                if (isRRow) {
                    for (; ox + 1 < oxInner1; ox += 2, r0 += 2, rM1 += 2, rP1 += 2, rM2 += 2, rP2 += 2, dst += 8) {
                        // Pixel 0: R
                        const float c0 = float(r0[0]);
                        const float card2_0 = float(int(rM2[0]) + rP2[0] + r0[-2] + r0[2]);
                        const float rA = c0;
                        const float gA = std::clamp((4.0f * c0 + 2.0f * float(int(rM1[0]) + rP1[0] + r0[-1] + r0[1]) - card2_0) * 0.125f, 0.0f, 65535.0f);
                        const float bA = std::clamp((6.0f * c0 + 2.0f * float(int(rM1[-1]) + rM1[1] + rP1[-1] + rP1[1]) - 1.5f * card2_0) * 0.125f, 0.0f, 65535.0f);
                        finishPixel(plan, enc, rA, gA, bA, dst);
                        // Pixel 1: G on R row
                        const float c1 = float(r0[1]);
                        const float diag1 = float(int(rM1[0]) + rM1[2] + rP1[0] + rP1[2]);
                        const float lr2_1 = float(int(r0[-1]) + r0[3]);
                        const float ud2_1 = float(int(rM2[1]) + rP2[1]);
                        const float rB = std::clamp((5.0f * c1 + 4.0f * float(int(r0[0]) + r0[2]) - (diag1 + lr2_1) + 0.5f * ud2_1) * 0.125f, 0.0f, 65535.0f);
                        const float gB = c1;
                        const float bB = std::clamp((5.0f * c1 + 4.0f * float(int(rM1[1]) + rP1[1]) - (diag1 + ud2_1) + 0.5f * lr2_1) * 0.125f, 0.0f, 65535.0f);
                        finishPixel(plan, enc, rB, gB, bB, dst + 4);
                    }
                } else {
                    for (; ox + 1 < oxInner1; ox += 2, r0 += 2, rM1 += 2, rP1 += 2, rM2 += 2, rP2 += 2, dst += 8) {
                        // Pixel 0: G on B row
                        const float c0 = float(r0[0]);
                        const float diag0 = float(int(rM1[-1]) + rM1[1] + rP1[-1] + rP1[1]);
                        const float lr2_0 = float(int(r0[-2]) + r0[2]);
                        const float ud2_0 = float(int(rM2[0]) + rP2[0]);
                        const float rA = std::clamp((5.0f * c0 + 4.0f * float(int(rM1[0]) + rP1[0]) - (diag0 + ud2_0) + 0.5f * lr2_0) * 0.125f, 0.0f, 65535.0f);
                        const float gA = c0;
                        const float bA = std::clamp((5.0f * c0 + 4.0f * float(int(r0[-1]) + r0[1]) - (diag0 + lr2_0) + 0.5f * ud2_0) * 0.125f, 0.0f, 65535.0f);
                        finishPixel(plan, enc, rA, gA, bA, dst);
                        // Pixel 1: B
                        const float c1 = float(r0[1]);
                        const float card2_1 = float(int(rM2[1]) + rP2[1] + r0[-1] + r0[3]);
                        const float rB = std::clamp((6.0f * c1 + 2.0f * float(int(rM1[0]) + rM1[2] + rP1[0] + rP1[2]) - 1.5f * card2_1) * 0.125f, 0.0f, 65535.0f);
                        const float gB = std::clamp((4.0f * c1 + 2.0f * float(int(rM1[1]) + rP1[1] + r0[0] + r0[2]) - card2_1) * 0.125f, 0.0f, 65535.0f);
                        const float bB = c1;
                        finishPixel(plan, enc, rB, gB, bB, dst + 4);
                    }
                }
            }

            // Remaining interior pixel (if odd length) + right border
            for (; ox < outW; ++ox) {
                float r, g, b;
                demosaicOneBorder(box.cropX + ox, sy, r, g, b);
                finishPixel(plan, enc, r, g, b, dstRow + ox * 4);
            }
        }
    });
    return img;
}

QImage developLinearRaw(const DecodedRaw& raw, const CropBox& box, const ColorPlan& plan, bool halfRes, int threads)
{
    const int outW = halfRes ? (box.cropW / 2) : box.cropW;
    const int outH = halfRes ? (box.cropH / 2) : box.cropH;
    if (outW <= 0 || outH <= 0) return {};
    QImage img(outW, outH, QImage::Format_RGBA8888);
    if (img.isNull()) return {};

    const int W = raw.width;
    const uint16_t* s = raw.samples.data();
    const auto& enc = HdrTone::encodeBt1886Table();

    Compose::forRows(outH, threadRows(outW, outH, threads), [&](int y0, int y1) {
        if (halfRes) {
            for (int oy = y0; oy < y1; ++oy) {
                const int sy = box.cropY + oy * 2;
                const uint16_t* row0 = s + (size_t(sy) * W + box.cropX) * 3;
                const uint16_t* row1 = s + (size_t(sy + 1) * W + box.cropX) * 3;
                uint8_t* dst = img.scanLine(oy);
                for (int ox = 0; ox < outW; ++ox, row0 += 6, row1 += 6, dst += 4) {
                    const float r = 0.25f * float(int(row0[0]) + row0[3] + row1[0] + row1[3]);
                    const float g = 0.25f * float(int(row0[1]) + row0[4] + row1[1] + row1[4]);
                    const float b = 0.25f * float(int(row0[2]) + row0[5] + row1[2] + row1[5]);
                    finishPixel(plan, enc, r, g, b, dst);
                }
            }
        } else {
            for (int oy = y0; oy < y1; ++oy) {
                const int sy = box.cropY + oy;
                const uint16_t* row = s + (size_t(sy) * W + box.cropX) * 3;
                uint8_t* dst = img.scanLine(oy);
                for (int ox = 0; ox < outW; ++ox, row += 3, dst += 4)
                    finishPixel(plan, enc, float(row[0]), float(row[1]), float(row[2]), dst);
            }
        }
    });
    return img;
}

Result fallbackPreview(const QString& path, const QByteArray* mem, const DngMeta::Info& info, const Options& opt)
{
    QImage img = mem ? DngMeta::previewImageFromMemory(*mem, info, opt.maxSize)
                     : DngMeta::previewImage(path, info, opt.maxSize);
    if (img.isNull()) return {};
    if (!withinPixelCap(uint64_t(img.width()), uint64_t(img.height()))) return {};
    return {std::move(img), Method::FallbackPreview, false};
}

// What of the raw becomes the picture; nullopt: not developable (no raw, beyond the pixel cap -- checked before any
// buffer is allocated --, unknown CFA such as X-Trans 6x6, or unknown compression such as JPEG XL), use the preview
std::optional<CropBox> developableCrop(const DngMeta::Info& info)
{
    const DngMeta::Ifd* raw = info.raw();
    if (!info.valid || !raw || !withinPixelCap(raw->width, raw->height)) return std::nullopt;
    BayerOrigin bo{};
    if (raw->isCfa() ? (raw->samplesPerPixel != 1 || !bayerOriginOf(info.cfaPattern, bo))
                     : (!raw->isLinearRaw() || (raw->samplesPerPixel != 3 && raw->samplesPerPixel != 1)))
        return std::nullopt;
    switch (raw->compression) {
    case DngMeta::kCompressionNone:
    case DngMeta::kCompressionJpeg:
    case DngMeta::kCompressionDeflate:
    case DngMeta::kCompressionAdobeDeflate:
    case DngMeta::kCompressionLossyJpeg: break;
    default: return std::nullopt;
    }
    const CropBox box = computeCropBox(info, int(raw->width), int(raw->height));
    if (box.cropW <= 0 || box.cropH <= 0 || !withinPixelCap(uint64_t(box.cropW), uint64_t(box.cropH))) return std::nullopt;
    return box;
}

Result developImpl(const QString& path, const QByteArray* mem, const DngMeta::Info& info, const Options& opt)
{
    if (!info.valid) return {};
    const std::optional<CropBox> crop = developableCrop(info);
    if (!crop) return fallbackPreview(path, mem, info, opt);
    const CropBox& box = *crop;
    const DngMeta::Ifd* raw = info.raw();
    const uint16_t comp = raw->compression;
    const bool canUnpack = (comp == DngMeta::kCompressionNone);

    const ColorPlan plan = buildColorPlan(info);
    DecodedRaw decoded;
    bool ok = false;

    bool viaFfmpeg = !canUnpack;
    if (canUnpack || comp == DngMeta::kCompressionJpeg) {
        DngMeta::RawLayout layout;
        QFile file(path);
        ByteSource src;
        if (mem) src = {nullptr, reinterpret_cast<const uint8_t*>(mem->constData()), uint64_t(mem->size())};
        else if (QFileInfo(path).isFile() && file.open(QIODevice::ReadOnly)) src = {&file, nullptr, uint64_t(file.size())};
        if (src.size > 0
            && (mem ? DngMeta::readRawLayoutFromMemory(*mem, info, layout) : DngMeta::readRawLayout(path, info, layout))) {
            const bool jpeg = !canUnpack && isLosslessJpeg(src, layout);
            if (jpeg) viaFfmpeg = false; // also when it fails: FFmpeg refuses these files or shifts their mosaic
            if (canUnpack || jpeg)
                ok = decodeChunks(src, info, layout, jpeg, plan, box.actX, box.actY, opt.threads, decoded);
        }
    }
    if (viaFfmpeg) ok = decodeWithFfmpeg(path, mem, info, plan, box.actX, box.actY, opt.threads, decoded);

    if (!ok) return fallbackPreview(path, mem, info, opt);

    const bool halfRes = shouldUseHalfRes(box.cropW, box.cropH, info.orientation, opt.maxSize);
    QImage img;
    Method method = Method::Failed;
    if (decoded.channels == 1) {
        img = halfRes ? developCfaHalfRes(decoded, box, decoded.rawBo, plan, opt.threads)
                      : developCfaFull(decoded, box, decoded.rawBo, plan, opt.demosaic, opt.threads);
        method = Method::DevelopedCfa;
    } else {
        img = developLinearRaw(decoded, box, plan, halfRes, opt.threads);
        method = Method::DevelopedLinearRaw;
    }
    if (img.isNull()) return fallbackPreview(path, mem, info, opt);

    img = DngMeta::applyOrientation(img, info.orientation);
    if (opt.maxSize.isValid() && !opt.maxSize.isEmpty()
        && (img.width() > opt.maxSize.width() || img.height() > opt.maxSize.height())) {
        img = img.scaled(opt.maxSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    if (img.isNull()) return {};
    return {std::move(img), method, halfRes};
}

} // namespace

bool withinPixelCap(uint64_t width, uint64_t height)
{
    if (width == 0 || height == 0 || width > 1000000 || height > 1000000) return false;
    return double(width + 128) * double(height + 128) < double(INT_MAX / 8);
}

QSize pictureSize(const DngMeta::Info& info)
{
    QSize size;
    uint16_t orientation = info.orientation;
    if (const std::optional<CropBox> box = developableCrop(info)) {
        size = QSize(box->cropW, box->cropH);
    } else if (const DngMeta::Preview* p = info.valid ? info.bestPreview() : nullptr; p && withinPixelCap(p->width, p->height)) {
        size = QSize(int(p->width), int(p->height));
        if (p->orientation >= 1 && p->orientation <= 8) orientation = p->orientation;
    }
    return size.isValid() && orientation >= 5 && orientation <= 8 ? size.transposed() : size;
}

Result develop(const QString& path, const DngMeta::Info& info, const Options& opt)
{
    return developImpl(path, nullptr, info, opt);
}

Result develop(const QString& path, const Options& opt)
{
    const std::optional<DngMeta::Info> info = DngMeta::read(path);
    return info ? developImpl(path, nullptr, *info, opt) : Result{};
}

Result developFromMemory(const QByteArray& bytes, const DngMeta::Info& info, const Options& opt)
{
    return developImpl({}, &bytes, info, opt);
}

Result developFromMemory(const QByteArray& bytes, const Options& opt)
{
    const std::optional<DngMeta::Info> info = DngMeta::readFromMemory(bytes);
    return info ? developImpl({}, &bytes, *info, opt) : Result{};
}

} // namespace RawDevelop
