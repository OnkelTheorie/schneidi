// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// HDR -> SDR: pictures with an HDR transfer (HLG, PQ; mostly BT.2020 primaries, as phones record them) shown and
// exported as BT.709 SDR. Our own calculation (no zscale/libplacebo: the bundled LGPL FFmpeg has neither): the CPU
// applies it per pixel (Video::toRgba, 16-bit input, tables), the card in its layer shader (shaders/layer.frag
// hdrToSdr, the same steps in floating point; keep both alike). A 3D LUT was tried first: trilinear between 65 nodes
// it missed saturated colours by up to 120 code values (the SDR gamma is steep near black).
//
// Steps: signal -> display light in nits (HLG: inverse OETF + OOTF for a 1000-nit display, PQ: EOTF) -> BT.2020 to
// BT.709 primaries in linear light -> relative to HDR reference white (203 nits, BT.2408; HLG 75 % lands there) ->
// tone curve on the luminance (linear up to a knee, then a soft shoulder up to the peak) -> out-of-gamut colours
// pulled towards their luminance -> BT.1886 (gamma 2.4) inverse, the SDR display's code values.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace HdrTone {

enum class Transfer : uint8_t { None = 0, Hlg = 1, Pq = 2 };

// The HDR transfer of an AVColorTransferCharacteristic (Video::Info::colorTrc): ARIB STD-B67 -> Hlg, SMPTE ST 2084 ->
// Pq, anything else None (SDR)
Transfer ofColorTrc(int colorTrc);
// The tone of a stream or frame by its FFmpeg tags (color_trc, color_primaries, colorspace numbers); primaries not
// stated count as BT.2020 when the matrix is
struct Tone;
Tone ofFrame(int colorTrc, int colorPrimaries, int colorSpace);
// "HLG", "PQ" or empty (for probe/info/the Media Pool)
const char* name(Transfer t);

// The tone mapping of a source: transfer, and whether its primaries are BT.2020 (else BT.709 is assumed)
struct Tone {
    Transfer transfer = Transfer::None;
    bool bt2020 = true;
    bool active() const { return transfer != Transfer::None; }
    bool operator==(const Tone&) const = default;
};

inline constexpr double kReferenceWhite = 203; // nits: HDR reference white = SDR 100 %
inline constexpr double kPeak = 1000;          // nits: HLG's nominal display; PQ without metadata is assumed mastered so

// Shared tone-mapping, gamut-desaturation, and BT.1886 encode primitives (reused by engine/ColorTransform for camera
// logs and wide-gamut SDR spaces so every path shares the same curve, gamut handling, and tables).
inline constexpr double kGain = 0.6;
inline constexpr double kKnee = 0.45;
inline constexpr double kPeakRel = kPeak / kReferenceWhite * kGain;
inline constexpr double kSlope = (kPeakRel - kKnee) / (1.0 - kKnee);
inline constexpr double kDisplayGamma = 2.4; // BT.1886

inline constexpr double kLuma2020[3] = {0.2627, 0.6780, 0.0593};
inline constexpr double kLuma709[3] = {0.2126, 0.7152, 0.0722};

// BT.2020 -> BT.709 primaries, linear light (rows: R, G, B of BT.709)
inline constexpr double kToRec709[3][3] = {{1.660491, -0.587641, -0.072850},
                                           {-0.124550, 1.132900, -0.008349},
                                           {-0.018151, -0.100579, 1.118730}};

// Luminance shoulder curve: linear up to kKnee, then a rational shoulder reaching 1.0 at kPeakRel
inline double toneCurve(double y)
{
    if (y <= kKnee) return y;
    const double x = (y - kKnee) / (kPeakRel - kKnee);
    return kKnee + (1.0 - kKnee) * (x * kSlope / (1.0 + (kSlope - 1.0) * x));
}

// Pulls out-of-gamut linear BT.709 colours toward their luminance `luma` (which stays preserved) and clamps to [0, 1]
template <typename T>
inline void desaturateToGamut(T rgb[3], T luma)
{
    if (luma <= 0) {
        rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    if (luma >= 1) {
        rgb[0] = rgb[1] = rgb[2] = 1;
        return;
    }
    const T lo = std::min({rgb[0], rgb[1], rgb[2]});
    if (lo < 0) {
        const T t = luma / (luma - lo);
        for (int i = 0; i < 3; ++i) rgb[i] = luma + (rgb[i] - luma) * t;
    }
    const T hi = std::max({rgb[0], rgb[1], rgb[2]});
    if (hi > 1) {
        const T t = (1 - luma) / (hi - luma);
        for (int i = 0; i < 3; ++i) rgb[i] = luma + (rgb[i] - luma) * t;
    }
    for (int i = 0; i < 3; ++i) rgb[i] = std::clamp(rgb[i], T(0), T(1));
}

// Tone-maps relative linear BT.709 light (1 = reference white) to SDR linear BT.709 [0, 1]
template <typename T>
inline void toneMapRec709(T rgb[3])
{
    for (int i = 0; i < 3; ++i) rgb[i] *= T(kGain);
    const T y = T(kLuma709[0]) * rgb[0] + T(kLuma709[1]) * rgb[1] + T(kLuma709[2]) * rgb[2];
    if (y <= 0) {
        rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    const T mapped = T(toneCurve(y));
    const T k = mapped / y;
    for (int i = 0; i < 3; ++i) rgb[i] *= k;
    desaturateToGamut(rgb, mapped);
}

// Gamut-maps display-referred linear BT.709 light (no tone shoulder) into [0, 1] preserving luminance
template <typename T>
inline void gamutMapRec709(T rgb[3])
{
    const T y = T(kLuma709[0]) * rgb[0] + T(kLuma709[1]) * rgb[1] + T(kLuma709[2]) * rgb[2];
    desaturateToGamut(rgb, y);
}

inline constexpr int kRootSteps = 4096; // tables over sqrt(x) for x in 0..1 (fine near black)

inline float lookupRoot(const std::array<float, kRootSteps + 1>& t, float x)
{
    const float u = x > 0.0f ? std::sqrt(std::min(x, 1.0f)) * kRootSteps : 0.0f; // (NaN: 0, never an index beside the table)
    const int i = std::min(int(u), kRootSteps - 1);
    const float f = u - float(i);
    return t[i] + (t[i + 1] - t[i]) * f;
}

// Shared precomputed sqrt-indexed tables and exact HDR transfer functions
const std::array<float, kRootSteps + 1>& encodeBt1886Table();
const std::array<float, kRootSteps + 1>& hlgOotfTable();
double hlgInverseOetf(double v);
double pqEotf(double v); // signal 0..1 -> nits 0..10000

// One colour: signal R'G'B' 0..1 (after the Y'CbCr matrix, in the source's primaries) -> SDR BT.709 R'G'B' 0..1
void toSdr(const Tone& tone, const float in[3], float out[3]);

// Rows of RGBA64 (16 bits per channel, native endianness, as swscale's AV_PIX_FMT_RGBA64) -> RGBA8, alpha scaled.
// Tables are made once per transfer; threads by Compose::forRows (`threads` 0 = a few for big pictures).
void toSdrRgba64(const Tone& tone, const uint16_t* in, int inStride, uint8_t* out, int outStride, int width, int height,
                 int threads = 0);

// The same on an RGBA8 picture in place (8-bit signal, coarser; used where only 8 bits are at hand: stills of a
// thumbnail path, a picture the CPU made from an 8-bit proxy)
// bgra: blue first (QImage::Format_RGB32/ARGB32 on little-endian machines, AV_PIX_FMT_RGB32); stride 0 = width * 4
void toSdrRgba8(const Tone& tone, uint8_t* rgba, int width, int height, int threads = 0, bool bgra = false,
                int stride = 0);

} // namespace HdrTone
