// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// CPU input color space transforms: source transfer decode -> linear -> 3x3 primaries matrix to Rec.709 ->
// HdrTone shoulder (for HDR and scene-referred camera logs) or luminance-preserving gamut desaturation (for SDR
// display spaces) -> BT.1886 inverse encode.
//
// Performance: per-pixel loops use precomputed decode tables (65536 entries for 16-bit, 256 entries for 8-bit) and
// HdrTone's sqrt-indexed encode table (zero per-pixel pow/exp/log), parallelized over rows with Compose::forRows.
// Identity cases (Auto SDR, Unchanged, Rec.709) are detected by isIdentity() so callers stay on the fast path.

#include "core/ColorSpace.h"
#include "engine/HdrTone.h"

#include <array>
#include <cstdint>

namespace ColorTransform {

enum class Transfer : uint8_t {
    Bt1886 = 0,    // ITU-R BT.1886 display gamma 2.4 (Rec.709 / Rec.601 / Rec.2020 SDR)
    Srgb,          // IEC 61966-2-1 (sRGB, Display P3)
    Hlg,           // ITU-R BT.2100 HLG OETF / inverse OETF (scene light 0..1)
    Pq,            // SMPTE ST 2084 / BT.2100 PQ (normalized 0..1 <-> 0..10000 nits / 10000)
    AppleLog,      // Apple Log Profile (Sept 2023)
    SonySLog3,     // Sony S-Log3 (Technical Summary v1.1)
    PanasonicVLog, // Panasonic V-Log (Reference Manual Rev. 1.0)
    ArriLogC3,     // ARRI LogC3 EI 800 (ALEXA SUP 3.x+)
};

enum class Primaries : uint8_t {
    Rec709 = 0,     // ITU-R BT.709 / sRGB (D65)
    Rec601Ntsc,     // SMPTE 170M / BT.601 525-line (D65)
    Rec601Pal,      // BT.470BG / BT.601 625-line (D65)
    DisplayP3,      // SMPTE EG 432-1 Display P3 (D65)
    Rec2020,        // ITU-R BT.2020 / BT.2100 / Apple Log (D65)
    SGamut3Cine,    // Sony S-Gamut3.Cine (D65)
    VGamut,         // Panasonic V-Gamut (D65)
    ArriWideGamut3, // ARRI Wide Gamut 3 (D65)
};

// Transfer decode (signal code value -> linear) and encode (linear -> signal code value).
// PQ operates on normalized luminance [0, 1] where 1.0 = 10000 nits.
// HLG operates on scene light E in [0, 1] (OETF / inverse OETF, without OOTF).
// Camera logs operate on scene-referred linear reflection where 0.18 = 18% mid-grey.
double decodeTransfer(Transfer t, double v);
double encodeTransfer(Transfer t, double x);

// 3x3 row-major matrix converting linear RGB in `p` to linear Rec.709 (all supported primaries share D65).
using Matrix3x3 = std::array<std::array<double, 3>, 3>;
Matrix3x3 toRec709Matrix(Primaries p);
// 3x3 row-major matrix converting linear Rec.709 RGB to linear RGB in `p` (SMPTE RP 177 exact inverse; row sums = 1).
Matrix3x3 fromRec709Matrix(Primaries p);

// Components of an explicit InputColorSpace (Auto / Unchanged return Bt1886 + Rec709).
Transfer transferOf(InputColorSpace space);
Primaries primariesOf(InputColorSpace space);

// True if `space` is an explicit non-identity input transform (everything except Auto, Unchanged, Rec.709).
bool isExplicitTransform(InputColorSpace space);

// True if the clip takes the untouched identity fast path:
// Auto with SDR stream, Unchanged, or Rec.709 (working space is Rec.709).
bool isIdentity(InputColorSpace space, const HdrTone::Tone& streamTone = {});

// Exact double-precision reference conversion: source signal R'G'B' [0, 1] -> working space BT.709 R'G'B' [0, 1].
// Auto delegates to HdrTone::toSdr(streamTone, ...); Unchanged and Rec.709 copy in -> out untouched.
void toRec709(InputColorSpace space, const float in[3], float out[3], const HdrTone::Tone& streamTone = {});

// Table-accelerated row conversion: RGBA64 (16-bit native endian, as swscale AV_PIX_FMT_RGBA64) -> RGBA8.
// Auto HDR and Rec.2020 HLG/PQ delegate to HdrTone::toSdrRgba64 for bit-identical output.
void toRec709Rgba64(InputColorSpace space, const uint16_t* in, int inStride, uint8_t* out, int outStride, int width,
                    int height, int threads = 0, const HdrTone::Tone& streamTone = {});

// Table-accelerated in-place RGBA8 conversion (256-entry decode table; for 8-bit stills, thumbnails, scrub frames).
// bgra: blue first (QImage::Format_RGB32/ARGB32 on little-endian); stride 0 = width * 4.
// Identity spaces are a no-op.
void toRec709Rgba8(InputColorSpace space, uint8_t* rgba, int width, int height, int threads = 0, bool bgra = false,
                   int stride = 0, const HdrTone::Tone& streamTone = {});

} // namespace ColorTransform
