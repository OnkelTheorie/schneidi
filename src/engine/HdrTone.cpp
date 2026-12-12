// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/HdrTone.h"
#include "engine/video/Compose.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

namespace HdrTone {

namespace {

// AVColorTransferCharacteristic numbers (libavutil/pixfmt.h; fixed by ITU-T H.273)
constexpr int kTrcSmpte2084 = 16;
constexpr int kTrcAribStdB67 = 18;

// HLG (BT.2100)
constexpr double kHlgA = 0.17883277, kHlgB = 0.28466892, kHlgC = 0.55991073;
constexpr double kHlgGamma = 1.2; // system gamma for a 1000-nit display
// PQ (ST 2084)
constexpr double kPqM1 = 2610.0 / 16384, kPqM2 = 2523.0 / 4096 * 128;
constexpr double kPqC1 = 3424.0 / 4096, kPqC2 = 2413.0 / 4096 * 32, kPqC3 = 2392.0 / 4096 * 32;

// Relative display light (1 = reference white, source primaries) -> tone mapped linear BT.709 0..1
// T = double (the exact function) or float (the per-pixel way: enough for 8-bit results, twice as fast)
template <typename T>
void mapLinear(const Tone& tone, T rgb[3])
{
    if (tone.bt2020) {
        const T r = rgb[0], g = rgb[1], b = rgb[2];
        for (int i = 0; i < 3; ++i) rgb[i] = T(kToRec709[i][0]) * r + T(kToRec709[i][1]) * g + T(kToRec709[i][2]) * b;
    }
    toneMapRec709(rgb);
}

// Signal -> relative display light, the exact way
void decode(const Tone& tone, const float in[3], double rgb[3])
{
    if (tone.transfer == Transfer::Pq) {
        for (int i = 0; i < 3; ++i) rgb[i] = pqEotf(in[i]) / kReferenceWhite;
        return;
    }
    double e[3];
    for (int i = 0; i < 3; ++i) e[i] = hlgInverseOetf(in[i]);
    const double* w = tone.bt2020 ? kLuma2020 : kLuma709;
    const double ys = w[0] * e[0] + w[1] * e[1] + w[2] * e[2];
    const double k = ys > 0 ? kPeak * std::pow(ys, kHlgGamma - 1) / kReferenceWhite : 0.0;
    for (int i = 0; i < 3; ++i) rgb[i] = e[i] * k;
}

struct RootTables {
    std::array<float, kRootSteps + 1> hlgOotf{}; // sqrt(Ys) -> peak/white * Ys^(gamma-1)
    std::array<float, kRootSteps + 1> encode{};  // sqrt(linear) -> code value 0..1 (BT.1886 inverse)
};

const RootTables& rootTables()
{
    static std::once_flag once;
    static std::unique_ptr<RootTables> made;
    std::call_once(once, [&] {
        auto rt = std::make_unique<RootTables>();
        for (int i = 0; i <= kRootSteps; ++i) {
            const double u = double(i) / kRootSteps, x = u * u;
            rt->hlgOotf[i] = float(x > 0 ? kPeak * std::pow(x, kHlgGamma - 1) / kReferenceWhite : 0.0);
            rt->encode[i] = float(std::pow(x, 1.0 / kDisplayGamma));
        }
        made = std::move(rt);
    });
    return *made;
}

const std::vector<float>& decode16Table(Transfer t)
{
    static std::once_flag once[2];
    static std::vector<float> made[2];
    const int k = t == Transfer::Pq ? 1 : 0;
    std::call_once(once[k], [&] {
        std::vector<float> dec(65536);
        for (int v = 0; v < 65536; ++v) {
            const double s = v / 65535.0;
            dec[v] = float(k == 1 ? pqEotf(s) / kReferenceWhite : hlgInverseOetf(s));
        }
        made[k] = std::move(dec);
    });
    return made[k];
}

// One pixel through the tables: signal as 16-bit codes -> 8-bit SDR
inline void pixel(const Tone& tone, const std::vector<float>& dec, const RootTables& rt, const uint16_t s[3],
                  uint8_t o[3])
{
    float rgb[3] = {dec[s[0]], dec[s[1]], dec[s[2]]};
    if (tone.transfer == Transfer::Hlg) {
        const double* w = tone.bt2020 ? kLuma2020 : kLuma709;
        const float ys = float(w[0]) * rgb[0] + float(w[1]) * rgb[1] + float(w[2]) * rgb[2];
        const float k = lookupRoot(rt.hlgOotf, ys);
        for (float& c : rgb) c *= k;
    }
    mapLinear(tone, rgb);
    for (int i = 0; i < 3; ++i) o[i] = uint8_t(lookupRoot(rt.encode, rgb[i]) * 255 + 0.5f);
}

int threadRows(int width, int height, int threads)
{
    if (threads == 1) return height;
    const int rows = std::max(1, 65536 / std::max(1, width)); // ~64k pixels per job at least
    if (threads > 1) return std::max(rows, (height + threads - 1) / threads);
    return rows;
}

} // namespace

double hlgInverseOetf(double v)
{
    v = std::clamp(v, 0.0, 1.0);
    return v <= 0.5 ? v * v / 3.0 : (std::exp((v - kHlgC) / kHlgA) + kHlgB) / 12.0;
}

double pqEotf(double v)
{
    v = std::clamp(v, 0.0, 1.0);
    const double p = std::pow(v, 1.0 / kPqM2);
    return 10000.0 * std::pow(std::max(p - kPqC1, 0.0) / (kPqC2 - kPqC3 * p), 1.0 / kPqM1);
}

const std::array<float, kRootSteps + 1>& encodeBt1886Table() { return rootTables().encode; }

const std::array<float, kRootSteps + 1>& hlgOotfTable() { return rootTables().hlgOotf; }

Transfer ofColorTrc(int colorTrc)
{
    if (colorTrc == kTrcAribStdB67) return Transfer::Hlg;
    if (colorTrc == kTrcSmpte2084) return Transfer::Pq;
    return Transfer::None;
}

const char* name(Transfer t)
{
    switch (t) {
    case Transfer::Hlg: return "HLG";
    case Transfer::Pq: return "PQ";
    default: return "";
    }
}

void toSdr(const Tone& tone, const float in[3], float out[3])
{
    if (!tone.active()) {
        for (int i = 0; i < 3; ++i) out[i] = in[i];
        return;
    }
    double rgb[3];
    decode(tone, in, rgb);
    mapLinear(tone, rgb);
    for (int i = 0; i < 3; ++i) out[i] = float(std::pow(rgb[i], 1.0 / kDisplayGamma));
}

void toSdrRgba64(const Tone& tone, const uint16_t* in, int inStride, uint8_t* out, int outStride, int width, int height,
                 int threads)
{
    if (!tone.active() || width <= 0 || height <= 0) return;
    const std::vector<float>& dec = decode16Table(tone.transfer);
    const RootTables& rt = rootTables();
    Compose::forRows(height, threadRows(width, height, threads), [&](int first, int last) {
        for (int y = first; y < last; ++y) {
            const uint16_t* s = reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(in) + size_t(y) * inStride);
            uint8_t* o = out + size_t(y) * outStride;
            for (int x = 0; x < width; ++x, s += 4, o += 4) {
                pixel(tone, dec, rt, s, o);
                o[3] = uint8_t((s[3] + 128) / 257);
            }
        }
    });
}

void toSdrRgba8(const Tone& tone, uint8_t* rgba, int width, int height, int threads, bool bgra, int stride)
{
    if (!tone.active() || width <= 0 || height <= 0) return;
    const std::vector<float>& dec = decode16Table(tone.transfer);
    const RootTables& rt = rootTables();
    if (stride <= 0) stride = width * 4;
    const int r = bgra ? 2 : 0, b = bgra ? 0 : 2;
    Compose::forRows(height, threadRows(width, height, threads), [&](int first, int last) {
        for (int y = first; y < last; ++y) {
            uint8_t* p = rgba + size_t(y) * stride;
            for (int x = 0; x < width; ++x, p += 4) {
                const uint16_t s[3] = {uint16_t(p[r] * 257), uint16_t(p[1] * 257), uint16_t(p[b] * 257)};
                uint8_t o[3];
                pixel(tone, dec, rt, s, o);
                p[r] = o[0], p[1] = o[1], p[b] = o[2];
            }
        }
    });
}

Tone ofFrame(int colorTrc, int colorPrimaries, int colorSpace)
{
    // AVCOL_PRI_BT2020 = 9, AVCOL_PRI_UNSPECIFIED = 2, AVCOL_SPC_BT709 = 1: unstated primaries are BT.2020 unless BT.709 is
    return {ofColorTrc(colorTrc), colorPrimaries == 9 || (colorPrimaries == 2 && colorSpace != 1)};
}

} // namespace HdrTone
