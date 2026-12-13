// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/ColorTransform.h"
#include "engine/video/Compose.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

namespace ColorTransform {

namespace {

// --- Published transfer constants ---

// ITU-R BT.2100-2 HLG
constexpr double kHlgA = 0.17883277;
constexpr double kHlgB = 0.28466892;
constexpr double kHlgC = 0.55991073;

// SMPTE ST 2084 / ITU-R BT.2100-2 PQ
constexpr double kPqM1 = 2610.0 / 16384.0;
constexpr double kPqM2 = 2523.0 / 4096.0 * 128.0;
constexpr double kPqC1 = 3424.0 / 4096.0;
constexpr double kPqC2 = 2413.0 / 4096.0 * 32.0;
constexpr double kPqC3 = 2392.0 / 4096.0 * 32.0;

// Apple Log Profile White Paper (September 2023)
constexpr double kAppleR0 = -0.05641088;
constexpr double kAppleRt = 0.01;
constexpr double kAppleC = 47.28711236;
constexpr double kAppleBeta = 0.00964052;
constexpr double kAppleGamma = 0.08550479;
constexpr double kAppleDelta = 0.69336945;
constexpr double kApplePt = kAppleC * (kAppleRt - kAppleR0) * (kAppleRt - kAppleR0);

// Sony Technical Summary for S-Gamut3.Cine/S-Log3 and S-Gamut3/S-Log3 (v1.1)
constexpr double kSlog3Cut = 0.01125000;
constexpr double kSlog3CutCode = 171.2102946929;

// Panasonic V-Log/V-Gamut Reference Manual (Rev. 1.0, 2014)
constexpr double kVlogCut1 = 0.01;
constexpr double kVlogCut2 = 0.181;
constexpr double kVlogB = 0.00873;
constexpr double kVlogC = 0.241514;
constexpr double kVlogD = 0.598206;

// ARRI ALEXA Log C Curve Usage in VFX (March 2017), EI 800 (SUP 3.x and later)
constexpr double kLogC3Cut = 0.010591;
constexpr double kLogC3A = 5.555556;
constexpr double kLogC3B = 0.052272;
constexpr double kLogC3C = 0.247190;
constexpr double kLogC3D = 0.385537;
constexpr double kLogC3E = 5.367655;
constexpr double kLogC3F = 0.092809;
constexpr double kLogC3CutCode = kLogC3E * kLogC3Cut + kLogC3F;

// --- CIE xy primaries & SMPTE RP 177 matrix derivation ---
// All supported spaces share the CIE D65 white point (0.3127, 0.3290), so chromatic adaptation is identity.
constexpr double kD65X = 0.3127;
constexpr double kD65Y = 0.3290;

Matrix3x3 invert3x3(const Matrix3x3& m)
{
    const double a = m[0][0], b = m[0][1], c = m[0][2];
    const double d = m[1][0], e = m[1][1], f = m[1][2];
    const double g = m[2][0], h = m[2][1], i = m[2][2];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    return {{
        {(e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det},
        {(f * g - d * i) / det, (a * i - c * g) / det, (c * d - a * f) / det},
        {(d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det},
    }};
}

Matrix3x3 multiply3x3(const Matrix3x3& a, const Matrix3x3& b)
{
    Matrix3x3 out{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
    return out;
}

// SMPTE RP 177-1993: RGB -> CIE XYZ matrix from CIE (x, y) primaries and white point
Matrix3x3 rgbToXyz(double rx, double ry, double gx, double gy, double bx, double by, double wx = kD65X,
                   double wy = kD65Y)
{
    const Matrix3x3 p = {{
        {rx / ry, gx / gy, bx / by},
        {1.0, 1.0, 1.0},
        {(1.0 - rx - ry) / ry, (1.0 - gx - gy) / gy, (1.0 - bx - by) / by},
    }};
    const Matrix3x3 inv = invert3x3(p);
    const double w[3] = {wx / wy, 1.0, (1.0 - wx - wy) / wy};
    double s[3]{};
    for (int r = 0; r < 3; ++r) s[r] = inv[r][0] * w[0] + inv[r][1] * w[1] + inv[r][2] * w[2];
    Matrix3x3 m{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) m[r][c] = p[r][c] * s[c];
    return m;
}

Matrix3x3 primariesToRec709(double rx, double ry, double gx, double gy, double bx, double by)
{
    // ITU-R BT.709-6 / IEC 61966-2-1 primaries, D65 white
    static const Matrix3x3 kXyzToRec709 = invert3x3(rgbToXyz(0.64, 0.33, 0.30, 0.60, 0.15, 0.06));
    return multiply3x3(kXyzToRec709, rgbToXyz(rx, ry, gx, gy, bx, by));
}

// Precomputed per-space lookup tables for fast row conversion (no per-pixel pow/exp/log)
struct SpaceTables {
    std::vector<float> decode16; // 65536 entries: 16-bit code -> linear (>= 0)
    std::array<float, 256> decode8{};
    float matrix[3][3]{};
    bool identityMatrix = false;
    bool toneMap = false;
};

constexpr size_t kSpaceCount = 14;

const SpaceTables& tablesFor(InputColorSpace space)
{
    static std::array<std::once_flag, kSpaceCount> once;
    static std::array<std::unique_ptr<SpaceTables>, kSpaceCount> made;
    const size_t idx = std::min(size_t(space), kSpaceCount - 1);
    std::call_once(once[idx], [&] {
        auto tb = std::make_unique<SpaceTables>();
        const Transfer tr = transferOf(space);
        const Primaries pr = primariesOf(space);
        tb->decode16.resize(65536);
        for (int v = 0; v < 65536; ++v)
            tb->decode16[v] = float(std::max(0.0, decodeTransfer(tr, v / 65535.0)));
        for (int v = 0; v < 256; ++v)
            tb->decode8[v] = float(std::max(0.0, decodeTransfer(tr, v / 255.0)));
        const Matrix3x3 m = toRec709Matrix(pr);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) tb->matrix[r][c] = float(m[r][c]);
        tb->identityMatrix = (pr == Primaries::Rec709);
        tb->toneMap = ColorSpace::isHdrOrLog(space);
        made[idx] = std::move(tb);
    });
    return *made[idx];
}

inline void finishPixel(const SpaceTables& tb, const std::array<float, HdrTone::kRootSteps + 1>& enc, float rgb[3],
                        uint8_t o[3])
{
    if (!tb.identityMatrix) {
        const float r = rgb[0], g = rgb[1], b = rgb[2];
        rgb[0] = tb.matrix[0][0] * r + tb.matrix[0][1] * g + tb.matrix[0][2] * b;
        rgb[1] = tb.matrix[1][0] * r + tb.matrix[1][1] * g + tb.matrix[1][2] * b;
        rgb[2] = tb.matrix[2][0] * r + tb.matrix[2][1] * g + tb.matrix[2][2] * b;
    }
    if (tb.toneMap) HdrTone::toneMapRec709(rgb);
    else HdrTone::gamutMapRec709(rgb);
    for (int i = 0; i < 3; ++i) o[i] = uint8_t(HdrTone::lookupRoot(enc, rgb[i]) * 255.0f + 0.5f);
}

int threadRows(int width, int height, int threads)
{
    if (threads == 1) return height;
    const int rows = std::max(1, 65536 / std::max(1, width));
    if (threads > 1) return std::max(rows, (height + threads - 1) / threads);
    return rows;
}

} // namespace

double decodeTransfer(Transfer t, double v)
{
    switch (t) {
    case Transfer::Bt1886:
        // ITU-R BT.1886 display EOTF (gamma 2.4)
        return std::pow(std::clamp(v, 0.0, 1.0), HdrTone::kDisplayGamma);
    case Transfer::Srgb: {
        // IEC 61966-2-1 sRGB EOTF (also used by Display P3)
        const double c = std::clamp(v, 0.0, 1.0);
        return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    }
    case Transfer::Hlg:
        // ITU-R BT.2100-2 HLG inverse OETF
        return HdrTone::hlgInverseOetf(v);
    case Transfer::Pq:
        // SMPTE ST 2084 / ITU-R BT.2100-2 PQ EOTF normalized to [0, 1] (1.0 = 10000 nits)
        return HdrTone::pqEotf(v) / 10000.0;
    case Transfer::AppleLog:
        // Apple Log Profile White Paper (Sept 2023), inverse equation
        if (v < kApplePt) return v <= 0.0 ? kAppleR0 : std::sqrt(v / kAppleC) + kAppleR0;
        return std::pow(2.0, (v - kAppleDelta) / kAppleGamma) - kAppleBeta;
    case Transfer::SonySLog3: {
        // Sony Technical Summary for S-Gamut3.Cine/S-Log3 v1.1, S-Log3 -> reflection
        const double code = v * 1023.0;
        if (code >= kSlog3CutCode) return std::pow(10.0, (code - 420.0) / 261.5) * (0.18 + 0.01) - 0.01;
        return (code - 95.0) * kSlog3Cut / (kSlog3CutCode - 95.0);
    }
    case Transfer::PanasonicVLog:
        // Panasonic V-Log/V-Gamut Reference Manual Rev. 1.0, V-Log -> linear reflection
        return v < kVlogCut2 ? (v - 0.125) / 5.6 : std::pow(10.0, (v - kVlogD) / kVlogC) - kVlogB;
    case Transfer::ArriLogC3:
        // ARRI ALEXA Log C Curve Usage in VFX (March 2017), EI 800 inverse
        return v > kLogC3CutCode ? (std::pow(10.0, (v - kLogC3D) / kLogC3C) - kLogC3B) / kLogC3A
                                 : (v - kLogC3F) / kLogC3E;
    }
    return v;
}

double encodeTransfer(Transfer t, double x)
{
    switch (t) {
    case Transfer::Bt1886:
        return std::pow(std::clamp(x, 0.0, 1.0), 1.0 / HdrTone::kDisplayGamma);
    case Transfer::Srgb: {
        const double c = std::clamp(x, 0.0, 1.0);
        return c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
    }
    case Transfer::Hlg: {
        const double e = std::clamp(x, 0.0, 1.0);
        return e <= 1.0 / 12.0 ? std::sqrt(3.0 * e) : kHlgA * std::log(12.0 * e - kHlgB) + kHlgC;
    }
    case Transfer::Pq: {
        const double y = std::pow(std::clamp(x, 0.0, 1.0), kPqM1);
        return std::pow((kPqC1 + kPqC2 * y) / (1.0 + kPqC3 * y), kPqM2);
    }
    case Transfer::AppleLog:
        if (x < kAppleR0) return 0.0;
        if (x < kAppleRt) return kAppleC * (x - kAppleR0) * (x - kAppleR0);
        return kAppleGamma * std::log2(x + kAppleBeta) + kAppleDelta;
    case Transfer::SonySLog3:
        if (x >= kSlog3Cut) return (420.0 + std::log10((x + 0.01) / (0.18 + 0.01)) * 261.5) / 1023.0;
        return (x * (kSlog3CutCode - 95.0) / kSlog3Cut + 95.0) / 1023.0;
    case Transfer::PanasonicVLog:
        return x < kVlogCut1 ? 5.6 * x + 0.125 : kVlogC * std::log10(x + kVlogB) + kVlogD;
    case Transfer::ArriLogC3:
        return x > kLogC3Cut ? kLogC3C * std::log10(kLogC3A * x + kLogC3B) + kLogC3D : kLogC3E * x + kLogC3F;
    }
    return x;
}

Matrix3x3 toRec709Matrix(Primaries p)
{
    switch (p) {
    case Primaries::Rec709:
        return {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    case Primaries::Rec601Ntsc: {
        // ITU-R BT.601-7 525-line / SMPTE 170M (SMPTE RP 145), D65
        static const Matrix3x3 m = primariesToRec709(0.630, 0.340, 0.310, 0.595, 0.155, 0.070);
        return m;
    }
    case Primaries::Rec601Pal: {
        // ITU-R BT.601-7 625-line / BT.470BG (EBU), D65
        static const Matrix3x3 m = primariesToRec709(0.640, 0.330, 0.290, 0.600, 0.150, 0.060);
        return m;
    }
    case Primaries::DisplayP3: {
        // SMPTE EG 432-1 (Display P3), D65
        static const Matrix3x3 m = primariesToRec709(0.680, 0.320, 0.265, 0.690, 0.150, 0.060);
        return m;
    }
    case Primaries::Rec2020:
        // Exact HdrTone BT.2020 -> BT.709 matrix so HDR output stays bit-identical
        return {{{HdrTone::kToRec709[0][0], HdrTone::kToRec709[0][1], HdrTone::kToRec709[0][2]},
                 {HdrTone::kToRec709[1][0], HdrTone::kToRec709[1][1], HdrTone::kToRec709[1][2]},
                 {HdrTone::kToRec709[2][0], HdrTone::kToRec709[2][1], HdrTone::kToRec709[2][2]}}};
    case Primaries::SGamut3Cine: {
        // Sony S-Gamut3.Cine (Technical Summary v1.1), D65
        static const Matrix3x3 m = primariesToRec709(0.7660, 0.2750, 0.2250, 0.8000, 0.0890, -0.0870);
        return m;
    }
    case Primaries::VGamut: {
        // Panasonic V-Gamut (Reference Manual Rev. 1.0), D65
        static const Matrix3x3 m = primariesToRec709(0.730, 0.280, 0.165, 0.840, 0.100, -0.030);
        return m;
    }
    case Primaries::ArriWideGamut3: {
        // ARRI Wide Gamut 3 (ARRI Log C Usage in VFX, March 2017), D65
        static const Matrix3x3 m = primariesToRec709(0.6840, 0.3130, 0.2210, 0.8480, 0.0861, -0.1020);
        return m;
    }
    }
    return {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
}

Matrix3x3 fromRec709Matrix(Primaries p)
{
    if (p == Primaries::Rec709) return {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    if (p == Primaries::Rec2020) {
        // Exact SMPTE RP 177 derivation from ITU-R BT.2020 primaries (0.708, 0.292; 0.170, 0.797; 0.131, 0.046; D65)
        // so rows sum to 1.0 to machine precision (neutral grey stays exact grey) and match ITU-R BT.2087 Table 3.
        static const Matrix3x3 m = invert3x3(primariesToRec709(0.708, 0.292, 0.170, 0.797, 0.131, 0.046));
        return m;
    }
    return invert3x3(toRec709Matrix(p));
}

Transfer transferOf(InputColorSpace space)
{
    switch (space) {
    case InputColorSpace::Srgb:
    case InputColorSpace::DisplayP3: return Transfer::Srgb;
    case InputColorSpace::Rec2020Hlg: return Transfer::Hlg;
    case InputColorSpace::Rec2020Pq: return Transfer::Pq;
    case InputColorSpace::AppleLog: return Transfer::AppleLog;
    case InputColorSpace::SonySLog3: return Transfer::SonySLog3;
    case InputColorSpace::PanasonicVLog: return Transfer::PanasonicVLog;
    case InputColorSpace::ArriLogC3: return Transfer::ArriLogC3;
    default: return Transfer::Bt1886;
    }
}

Primaries primariesOf(InputColorSpace space)
{
    switch (space) {
    case InputColorSpace::Rec601Ntsc: return Primaries::Rec601Ntsc;
    case InputColorSpace::Rec601Pal: return Primaries::Rec601Pal;
    case InputColorSpace::DisplayP3: return Primaries::DisplayP3;
    case InputColorSpace::Rec2020Sdr:
    case InputColorSpace::Rec2020Hlg:
    case InputColorSpace::Rec2020Pq:
    case InputColorSpace::AppleLog: return Primaries::Rec2020;
    case InputColorSpace::SonySLog3: return Primaries::SGamut3Cine;
    case InputColorSpace::PanasonicVLog: return Primaries::VGamut;
    case InputColorSpace::ArriLogC3: return Primaries::ArriWideGamut3;
    default: return Primaries::Rec709;
    }
}

bool isExplicitTransform(InputColorSpace space)
{
    return space != InputColorSpace::Auto && space != InputColorSpace::Unchanged && space != InputColorSpace::Rec709;
}

bool isIdentity(InputColorSpace space, const HdrTone::Tone& streamTone)
{
    if (space == InputColorSpace::Unchanged || space == InputColorSpace::Rec709) return true;
    if (space == InputColorSpace::Auto) return !streamTone.active();
    return false;
}

void toRec709(InputColorSpace space, const float in[3], float out[3], const HdrTone::Tone& streamTone)
{
    if (space == InputColorSpace::Auto) {
        HdrTone::toSdr(streamTone, in, out);
        return;
    }
    if (space == InputColorSpace::Unchanged || space == InputColorSpace::Rec709) {
        for (int i = 0; i < 3; ++i) out[i] = in[i];
        return;
    }
    if (space == InputColorSpace::Rec2020Hlg) {
        HdrTone::toSdr({HdrTone::Transfer::Hlg, true}, in, out);
        return;
    }
    if (space == InputColorSpace::Rec2020Pq) {
        HdrTone::toSdr({HdrTone::Transfer::Pq, true}, in, out);
        return;
    }
    const Transfer tr = transferOf(space);
    const Primaries pr = primariesOf(space);
    double rgb[3];
    for (int i = 0; i < 3; ++i) rgb[i] = std::max(0.0, decodeTransfer(tr, in[i]));
    if (pr != Primaries::Rec709) {
        const Matrix3x3 m = toRec709Matrix(pr);
        const double r = rgb[0], g = rgb[1], b = rgb[2];
        for (int i = 0; i < 3; ++i) rgb[i] = m[i][0] * r + m[i][1] * g + m[i][2] * b;
    }
    if (ColorSpace::isHdrOrLog(space)) HdrTone::toneMapRec709(rgb);
    else HdrTone::gamutMapRec709(rgb);
    for (int i = 0; i < 3; ++i) out[i] = float(std::pow(rgb[i], 1.0 / HdrTone::kDisplayGamma));
}

void toRec709Rgba64(InputColorSpace space, const uint16_t* in, int inStride, uint8_t* out, int outStride, int width,
                    int height, int threads, const HdrTone::Tone& streamTone)
{
    if (width <= 0 || height <= 0) return;
    if (space == InputColorSpace::Auto) {
        if (streamTone.active()) {
            HdrTone::toSdrRgba64(streamTone, in, inStride, out, outStride, width, height, threads);
            return;
        }
    } else if (space == InputColorSpace::Rec2020Hlg) {
        HdrTone::toSdrRgba64({HdrTone::Transfer::Hlg, true}, in, inStride, out, outStride, width, height, threads);
        return;
    } else if (space == InputColorSpace::Rec2020Pq) {
        HdrTone::toSdrRgba64({HdrTone::Transfer::Pq, true}, in, inStride, out, outStride, width, height, threads);
        return;
    }
    if (isIdentity(space, streamTone)) {
        Compose::forRows(height, threadRows(width, height, threads), [&](int first, int last) {
            for (int y = first; y < last; ++y) {
                const uint16_t* s =
                    reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(in) + size_t(y) * inStride);
                uint8_t* o = out + size_t(y) * outStride;
                for (int x = 0; x < width; ++x, s += 4, o += 4)
                    for (int c = 0; c < 4; ++c) o[c] = uint8_t((s[c] + 128) / 257);
            }
        });
        return;
    }
    const SpaceTables& tb = tablesFor(space);
    const auto& enc = HdrTone::encodeBt1886Table();
    Compose::forRows(height, threadRows(width, height, threads), [&](int first, int last) {
        for (int y = first; y < last; ++y) {
            const uint16_t* s =
                reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(in) + size_t(y) * inStride);
            uint8_t* o = out + size_t(y) * outStride;
            for (int x = 0; x < width; ++x, s += 4, o += 4) {
                float rgb[3] = {tb.decode16[s[0]], tb.decode16[s[1]], tb.decode16[s[2]]};
                finishPixel(tb, enc, rgb, o);
                o[3] = uint8_t((s[3] + 128) / 257);
            }
        }
    });
}

void toRec709Rgba8(InputColorSpace space, uint8_t* rgba, int width, int height, int threads, bool bgra, int stride,
                   const HdrTone::Tone& streamTone)
{
    if (width <= 0 || height <= 0) return;
    if (space == InputColorSpace::Auto) {
        if (streamTone.active())
            HdrTone::toSdrRgba8(streamTone, rgba, width, height, threads, bgra, stride);
        return;
    }
    if (space == InputColorSpace::Rec2020Hlg) {
        HdrTone::toSdrRgba8({HdrTone::Transfer::Hlg, true}, rgba, width, height, threads, bgra, stride);
        return;
    }
    if (space == InputColorSpace::Rec2020Pq) {
        HdrTone::toSdrRgba8({HdrTone::Transfer::Pq, true}, rgba, width, height, threads, bgra, stride);
        return;
    }
    if (isIdentity(space, streamTone)) return;
    const SpaceTables& tb = tablesFor(space);
    const auto& enc = HdrTone::encodeBt1886Table();
    if (stride <= 0) stride = width * 4;
    const int r = bgra ? 2 : 0, b = bgra ? 0 : 2;
    Compose::forRows(height, threadRows(width, height, threads), [&](int first, int last) {
        for (int y = first; y < last; ++y) {
            uint8_t* p = rgba + size_t(y) * stride;
            for (int x = 0; x < width; ++x, p += 4) {
                float rgb[3] = {tb.decode8[p[r]], tb.decode8[p[1]], tb.decode8[p[b]]};
                uint8_t o[3];
                finishPixel(tb, enc, rgb, o);
                p[r] = o[0], p[1] = o[1], p[b] = o[2];
            }
        }
    });
}

} // namespace ColorTransform
