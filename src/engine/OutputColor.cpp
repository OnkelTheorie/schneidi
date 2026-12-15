// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/OutputColor.h"
#include "engine/ColorTransform.h"
#include "engine/HdrTone.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace OutputColor {

namespace {

// Luma weights (Kr, Kb) of a standard; false = unknown
bool weights(int colorspace, double& kr, double& kb)
{
    switch (colorspace) {
    case 601:
    case 170:
    case 470:
    case 624: kr = 0.299, kb = 0.114; return true;
    case 240: kr = 0.212, kb = 0.087; return true;
    case 709: kr = 0.2126, kb = 0.0722; return true;
    case 2020: kr = 0.2627, kb = 0.0593; return true;
    default: return false;
    }
}

} // namespace

// ---- RGBA -> encoder picture ----

bool targetOf(int avPixelFormat, Target& t)
{
    switch (static_cast<AVPixelFormat>(avPixelFormat)) {
    case AV_PIX_FMT_YUV420P: t.layout = Layout::Yuv420, t.bits = 8; return true;
    case AV_PIX_FMT_YUVJ420P: t.layout = Layout::Yuv420, t.bits = 8, t.fullRange = true; return true;
    case AV_PIX_FMT_YUV422P: t.layout = Layout::Yuv422, t.bits = 8; return true;
    case AV_PIX_FMT_YUVJ422P: t.layout = Layout::Yuv422, t.bits = 8, t.fullRange = true; return true;
    case AV_PIX_FMT_YUV444P: t.layout = Layout::Yuv444, t.bits = 8; return true;
    case AV_PIX_FMT_YUVJ444P: t.layout = Layout::Yuv444, t.bits = 8, t.fullRange = true; return true;
    case AV_PIX_FMT_YUV420P10LE: t.layout = Layout::Yuv420, t.bits = 10; return true;
    case AV_PIX_FMT_YUV422P10LE: t.layout = Layout::Yuv422, t.bits = 10; return true;
    case AV_PIX_FMT_YUV444P10LE: t.layout = Layout::Yuv444, t.bits = 10; return true;
    case AV_PIX_FMT_NV12: t.layout = Layout::Nv12, t.bits = 8; return true;
    case AV_PIX_FMT_P010LE: t.layout = Layout::Nv12, t.bits = 10, t.msb = true; return true;
    case AV_PIX_FMT_RGB24: t.layout = Layout::Rgb24; return true;
    case AV_PIX_FMT_RGBA: t.layout = Layout::Rgba; return true;
    default: return false;
    }
}

namespace {

// Fixed-point RGB -> Y'CbCr coefficients for code values of `bits` bits. Y = (yr R + yg G + yb B + yOff) >> kS,
// Cb = (br R + bg G + bb B + cOff) >> kS (same for Cr); R, G, B are 8-bit (sums of n pixels: the offsets are times n)
struct Coeffs {
    static constexpr int kS = 16;
    int yr, yg, yb, br, bg, bb, rr, rg, rb;
    int64_t yOff, cOff;
};

Coeffs coeffs(int colorspace, int bits, bool fullRange)
{
    double kr, kb;
    if (!weights(colorspace, kr, kb)) weights(709, kr, kb);
    const double kg = 1 - kr - kb;
    const double scale = double(1 << (bits - 8));
    const double ly = (fullRange ? 255.0 : 219.0) / 255.0 * scale, lc = (fullRange ? 255.0 : 224.0) / 255.0 * scale;
    const double one = 1 << Coeffs::kS;
    Coeffs c;
    c.yr = int(std::lround(kr * ly * one));
    c.yg = int(std::lround(kg * ly * one));
    c.yb = int(std::lround(kb * ly * one));
    // Pb = (B - Y) / (2 (1 - Kb)), Pr = (R - Y) / (2 (1 - Kr))
    c.br = int(std::lround(-kr / (2 * (1 - kb)) * lc * one));
    c.bg = int(std::lround(-kg / (2 * (1 - kb)) * lc * one));
    c.bb = int(std::lround(0.5 * lc * one));
    c.rr = int(std::lround(0.5 * lc * one));
    c.rg = int(std::lround(-kg / (2 * (1 - kr)) * lc * one));
    c.rb = int(std::lround(-kb / (2 * (1 - kr)) * lc * one));
    c.yOff = int64_t(std::lround((fullRange ? 0 : 16) * scale * one)) + (int64_t(1) << (Coeffs::kS - 1));
    c.cOff = int64_t(std::lround(128 * scale * one)) + (int64_t(1) << (Coeffs::kS - 1));
    return c;
}

template <typename T>
void put(uint8_t* row, int x, int v, int max, int shift)
{
    reinterpret_cast<T*>(row)[x] = T(std::clamp(v, 0, max) << shift);
}

// One pass over rows [y0, y1) for planar / semi-planar YUV of 8 or 16-bit words. sx, sy: chroma subsampling (1 or 2)
template <typename T>
void yuvRows(const uint8_t* rgba, int width, int stride, const Target& t, const Coeffs& c, int sx, int sy, int y0, int y1)
{
    const int max = (1 << t.bits) - 1, shift = t.msb ? 16 - t.bits : 0;
    const bool nv = t.layout == Layout::Nv12;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* s = rgba + size_t(y) * stride;
        uint8_t* yr = t.planes[0] + size_t(y) * t.strides[0];
        for (int x = 0; x < width; ++x, s += 4)
            put<T>(yr, x, int((c.yr * s[0] + c.yg * s[1] + c.yb * s[2] + c.yOff) >> Coeffs::kS), max, shift);
        if (y % sy) continue;
        const uint8_t* a = rgba + size_t(y) * stride;
        const uint8_t* b = sy == 2 ? rgba + size_t(std::min(y + 1, y1 - 1)) * stride : a;
        const int cy = y / sy, n = sx * sy;
        uint8_t* cb = t.planes[1] + size_t(cy) * t.strides[1];
        uint8_t* cr = nv ? nullptr : t.planes[2] + size_t(cy) * t.strides[2];
        const int64_t off = c.cOff * n; // offset and rounding term, times the n pixels summed
        for (int x = 0, cx = 0; x < width; x += sx, ++cx) {
            int r = 0, g = 0, bl = 0;
            for (int dx = 0; dx < sx; ++dx) {
                const uint8_t* p = a + 4 * (x + dx);
                const uint8_t* q = b + 4 * (x + dx);
                r += p[0];
                g += p[1];
                bl += p[2];
                if (sy == 2) r += q[0], g += q[1], bl += q[2];
            }
            const int vb = int((c.br * int64_t(r) + c.bg * int64_t(g) + c.bb * int64_t(bl) + off) / n >> Coeffs::kS);
            const int vr = int((c.rr * int64_t(r) + c.rg * int64_t(g) + c.rb * int64_t(bl) + off) / n >> Coeffs::kS);
            if (nv) {
                put<T>(cb, 2 * cx, vb, max, shift);
                put<T>(cb, 2 * cx + 1, vr, max, shift);
            } else {
                put<T>(cb, cx, vb, max, shift);
                put<T>(cr, cx, vr, max, shift);
            }
        }
    }
}

// ---- Output color space conversion tables (BT.1886 Rec.709 -> Rec.2020 SDR / HLG / PQ) ----
// Zero per-pixel pow/exp/log: BT.1886 decode uses 256/65536-entry tables; BT.2020 encode uses sqrt / 4th-root /
// 8th-root tables with linear interpolation (within << 1 code value at 10 bit across the full range).

constexpr double kHlgSystemGamma = 1.2; // BT.2100 nominal 1000-nit display (matches HdrTone)
constexpr int kSteps = HdrTone::kRootSteps;

struct OutputTables {
    std::array<float, 256> decode8{};
    std::vector<float> decode16;
    float to2020[3][3]{};
    // PQ inverse EOTF over linear BT.2020 in [0, 1] (where 1.0 = kReferenceWhite = 203 nits), indexed by x^(1/4)
    std::array<float, kSteps + 1> pqEncode{};
    // HLG inverse OOTF numerator: (kReferenceWhite / kPeak)^(1/gamma) * w^(2/3) for w = Y_2020^(1/8) in [0, 1].
    // Dividing by Y_2020^(1/4) yields (203/1000)^(1/1.2) * Y_2020^(1/12 - 1/4) = (203/1000)^(1/1.2) * Y_2020^(-1/6),
    // which maps display light E_2020 (1.0 = 203 nits) to HLG scene light without a singularity in the table.
    std::array<float, kSteps + 1> hlgInvOotfNum{};
    // HLG OETF over scene light E in [0, 1], indexed by sqrt(E) (exact in the linear-in-sqrt segment E <= 1/12)
    std::array<float, kSteps + 1> hlgOetf{};
};

const OutputTables& outputTables()
{
    static std::once_flag once;
    static std::unique_ptr<OutputTables> made;
    std::call_once(once, [&] {
        auto tb = std::make_unique<OutputTables>();
        for (int v = 0; v < 256; ++v)
            tb->decode8[size_t(v)] = float(ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, v / 255.0));
        tb->decode16.resize(65536);
        for (int v = 0; v < 65536; ++v)
            tb->decode16[size_t(v)] =
                float(ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, v / 65535.0));
        const ColorTransform::Matrix3x3 m = ColorTransform::fromRec709Matrix(ColorTransform::Primaries::Rec2020);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) tb->to2020[r][c] = float(m[r][c]);
        const double whiteScale = HdrTone::kReferenceWhite / 10000.0;
        const double hlgWhite = std::pow(HdrTone::kReferenceWhite / HdrTone::kPeak, 1.0 / kHlgSystemGamma);
        for (int i = 0; i <= kSteps; ++i) {
            const double u = double(i) / kSteps;
            const double u2 = u * u;
            const double u4 = u2 * u2;
            tb->pqEncode[size_t(i)] =
                float(ColorTransform::encodeTransfer(ColorTransform::Transfer::Pq, u4 * whiteScale));
            tb->hlgInvOotfNum[size_t(i)] = float(hlgWhite * std::pow(u, 2.0 / 3.0));
            tb->hlgOetf[size_t(i)] = float(ColorTransform::encodeTransfer(ColorTransform::Transfer::Hlg, u2));
        }
        made = std::move(tb);
    });
    return *made;
}

inline float lookupTable(const std::array<float, kSteps + 1>& t, float u)
{
    const float pos = std::clamp(u, 0.0f, 1.0f) * float(kSteps);
    const int i = std::min(int(pos), kSteps - 1);
    const float f = pos - float(i);
    return t[size_t(i)] + (t[size_t(i + 1)] - t[size_t(i)]) * f;
}

inline void convertPixel(const OutputTables& tb, const std::array<float, kSteps + 1>& bt1886, OutputColorSpace space,
                         float r709, float g709, float b709, bool grey, float out[3])
{
    float r2020, g2020, b2020;
    if (grey) {
        r2020 = g2020 = b2020 = r709;
    } else {
        r2020 = std::clamp(tb.to2020[0][0] * r709 + tb.to2020[0][1] * g709 + tb.to2020[0][2] * b709, 0.0f, 1.0f);
        g2020 = std::clamp(tb.to2020[1][0] * r709 + tb.to2020[1][1] * g709 + tb.to2020[1][2] * b709, 0.0f, 1.0f);
        b2020 = std::clamp(tb.to2020[2][0] * r709 + tb.to2020[2][1] * g709 + tb.to2020[2][2] * b709, 0.0f, 1.0f);
    }
    if (space == OutputColorSpace::Rec2020) {
        out[0] = HdrTone::lookupRoot(bt1886, r2020);
        out[1] = HdrTone::lookupRoot(bt1886, g2020);
        out[2] = HdrTone::lookupRoot(bt1886, b2020);
    } else if (space == OutputColorSpace::Pq) {
        out[0] = lookupTable(tb.pqEncode, std::sqrt(std::sqrt(r2020)));
        out[1] = lookupTable(tb.pqEncode, std::sqrt(std::sqrt(g2020)));
        out[2] = lookupTable(tb.pqEncode, std::sqrt(std::sqrt(b2020)));
    } else { // OutputColorSpace::Hlg
        const float y2020 = float(HdrTone::kLuma2020[0]) * r2020 + float(HdrTone::kLuma2020[1]) * g2020
                            + float(HdrTone::kLuma2020[2]) * b2020;
        if (y2020 <= 0.0f) {
            out[0] = out[1] = out[2] = 0.0f;
            return;
        }
        const float s2 = std::sqrt(std::sqrt(y2020));
        const float s3 = std::sqrt(s2);
        const float k = lookupTable(tb.hlgInvOotfNum, s3) / s2;
        out[0] = HdrTone::lookupRoot(tb.hlgOetf, r2020 * k);
        out[1] = HdrTone::lookupRoot(tb.hlgOetf, g2020 * k);
        out[2] = HdrTone::lookupRoot(tb.hlgOetf, b2020 * k);
    }
}

struct FloatCoeffs {
    float yr, yg, yb, yOff;
    float br, bg, bb, rr, rg, rb, cOff;
};

FloatCoeffs floatCoeffs(int colorspace, int bits, bool fullRange)
{
    double kr, kb;
    if (!weights(colorspace, kr, kb)) weights(709, kr, kb);
    const double kg = 1.0 - kr - kb;
    const double scale = double(1 << (bits - 8));
    const double ly = (fullRange ? 255.0 : 219.0) * scale;
    const double lc = (fullRange ? 255.0 : 224.0) * scale;
    FloatCoeffs c;
    c.yr = float(kr * ly);
    c.yg = float(kg * ly);
    c.yb = float(kb * ly);
    c.yOff = float((fullRange ? 0.0 : 16.0) * scale);
    c.br = float(-kr / (2.0 * (1.0 - kb)) * lc);
    c.bg = float(-kg / (2.0 * (1.0 - kb)) * lc);
    c.bb = float(0.5 * lc);
    c.rr = float(0.5 * lc);
    c.rg = float(-kg / (2.0 * (1.0 - kr)) * lc);
    c.rb = float(-kb / (2.0 * (1.0 - kr)) * lc);
    c.cOff = float(128.0 * scale);
    return c;
}

template <typename OutWord, typename ConvertRow>
void yuvRowsFloat(int width, const Target& t, const FloatCoeffs& c, int sx, int sy, int y0, int y1,
                  ConvertRow&& convertRow)
{
    const int max = (1 << t.bits) - 1, shift = t.msb ? 16 - t.bits : 0;
    const bool nv = t.layout == Layout::Nv12;
    std::vector<float> row0(size_t(width) * 3);
    std::vector<float> row1(sy == 2 ? size_t(width) * 3 : 0);

    const auto writeLuma = [&](int y, const float* rgb) {
        uint8_t* yr = t.planes[0] + size_t(y) * t.strides[0];
        for (int x = 0; x < width; ++x, rgb += 3)
            put<OutWord>(yr, x, int(std::floor(c.yr * rgb[0] + c.yg * rgb[1] + c.yb * rgb[2] + c.yOff + 0.5f)), max,
                         shift);
    };
    const auto writeChroma = [&](int cy, const float* a, const float* b) {
        uint8_t* cb = t.planes[1] + size_t(cy) * t.strides[1];
        uint8_t* cr = nv ? nullptr : t.planes[2] + size_t(cy) * t.strides[2];
        const float invN = 1.0f / float(sx * sy);
        for (int x = 0, cx = 0; x < width; x += sx, ++cx) {
            float r = 0.0f, g = 0.0f, bl = 0.0f;
            for (int dx = 0; dx < sx; ++dx) {
                const float* p = a + 3 * (x + dx);
                r += p[0], g += p[1], bl += p[2];
                if (sy == 2) {
                    const float* q = b + 3 * (x + dx);
                    r += q[0], g += q[1], bl += q[2];
                }
            }
            r *= invN, g *= invN, bl *= invN;
            const int vb = int(std::floor(c.br * r + c.bg * g + c.bb * bl + c.cOff + 0.5f));
            const int vr = int(std::floor(c.rr * r + c.rg * g + c.rb * bl + c.cOff + 0.5f));
            if (nv) {
                put<OutWord>(cb, 2 * cx, vb, max, shift);
                put<OutWord>(cb, 2 * cx + 1, vr, max, shift);
            } else {
                put<OutWord>(cb, cx, vb, max, shift);
                put<OutWord>(cr, cx, vr, max, shift);
            }
        }
    };

    for (int y = y0; y < y1;) {
        if (sy == 2 && (y & 1)) {
            convertRow(y, row0.data());
            writeLuma(y, row0.data());
            ++y;
            continue;
        }
        convertRow(y, row0.data());
        writeLuma(y, row0.data());
        const float* rB = row0.data();
        if (sy == 2 && y + 1 < y1) {
            convertRow(y + 1, row1.data());
            writeLuma(y + 1, row1.data());
            rB = row1.data();
        }
        writeChroma(y / sy, row0.data(), rB);
        y += (sy == 2 && y + 1 < y1) ? 2 : 1;
    }
}

template <typename ConvertRow>
void dispatchConverted(int width, const Target& t, int y0, int y1, ConvertRow&& convertRow)
{
    if (t.layout == Layout::Rgb24 || t.layout == Layout::Rgba) {
        const bool alpha = t.layout == Layout::Rgba;
        std::vector<float> row(size_t(width) * 3);
        for (int y = y0; y < y1; ++y) {
            convertRow(y, row.data());
            uint8_t* d = t.planes[0] + size_t(y) * t.strides[0];
            const float* rgb = row.data();
            const int step = alpha ? 4 : 3;
            for (int x = 0; x < width; ++x, rgb += 3, d += step) {
                d[0] = uint8_t(std::clamp(int(std::floor(rgb[0] * 255.0f + 0.5f)), 0, 255));
                d[1] = uint8_t(std::clamp(int(std::floor(rgb[1] * 255.0f + 0.5f)), 0, 255));
                d[2] = uint8_t(std::clamp(int(std::floor(rgb[2] * 255.0f + 0.5f)), 0, 255));
                if (alpha) d[3] = 255;
            }
        }
        return;
    }
    const int cs = t.space != OutputColorSpace::Auto ? 2020 : t.colorspace;
    const FloatCoeffs c = floatCoeffs(cs, t.bits, t.fullRange);
    const int sx = t.layout == Layout::Yuv444 ? 1 : 2;
    const int sy = t.layout == Layout::Yuv420 || t.layout == Layout::Nv12 ? 2 : 1;
    if (t.bits > 8) yuvRowsFloat<uint16_t>(width, t, c, sx, sy, y0, y1, convertRow);
    else yuvRowsFloat<uint8_t>(width, t, c, sx, sy, y0, y1, convertRow);
}

} // namespace

void fromRgba(const uint8_t* rgba, int width, int height, int stride, const Target& t, int rowBegin, int rowEnd)
{
    const int y0 = std::clamp(rowBegin, 0, height), y1 = rowEnd < 0 ? height : std::clamp(rowEnd, y0, height);
    if (width <= 0 || y0 >= y1) return;
    if (t.space != OutputColorSpace::Auto) {
        const OutputTables& tb = outputTables();
        const auto& bt1886 = HdrTone::encodeBt1886Table();
        dispatchConverted(width, t, y0, y1, [&](int y, float* out) {
            const uint8_t* s = rgba + size_t(y) * stride;
            for (int x = 0; x < width; ++x, s += 4, out += 3) {
                const bool grey = s[0] == s[1] && s[1] == s[2];
                convertPixel(tb, bt1886, t.space, tb.decode8[s[0]], tb.decode8[s[1]], tb.decode8[s[2]], grey, out);
            }
        });
        return;
    }
    if (t.layout == Layout::Rgb24 || t.layout == Layout::Rgba) {
        const bool alpha = t.layout == Layout::Rgba;
        for (int y = y0; y < y1; ++y) {
            const uint8_t* s = rgba + size_t(y) * stride;
            uint8_t* d = t.planes[0] + size_t(y) * t.strides[0];
            if (alpha) {
                std::memcpy(d, s, size_t(width) * 4);
                continue;
            }
            for (int x = 0; x < width; ++x, s += 4, d += 3) d[0] = s[0], d[1] = s[1], d[2] = s[2];
        }
        return;
    }
    const Coeffs c = coeffs(t.colorspace, t.bits, t.fullRange);
    const int sx = t.layout == Layout::Yuv444 ? 1 : 2;
    const int sy = t.layout == Layout::Yuv420 || t.layout == Layout::Nv12 ? 2 : 1;
    if (t.bits > 8) yuvRows<uint16_t>(rgba, width, stride, t, c, sx, sy, y0, y1);
    else yuvRows<uint8_t>(rgba, width, stride, t, c, sx, sy, y0, y1);
}

void fromRgba16(const uint16_t* rgba, int width, int height, int stride, const Target& t, int rowBegin, int rowEnd)
{
    const int y0 = std::clamp(rowBegin, 0, height), y1 = rowEnd < 0 ? height : std::clamp(rowEnd, y0, height);
    if (width <= 0 || y0 >= y1) return;
    if (t.space != OutputColorSpace::Auto) {
        const OutputTables& tb = outputTables();
        const auto& bt1886 = HdrTone::encodeBt1886Table();
        dispatchConverted(width, t, y0, y1, [&](int y, float* out) {
            const auto* s =
                reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(rgba) + size_t(y) * stride);
            for (int x = 0; x < width; ++x, s += 4, out += 3) {
                const bool grey = s[0] == s[1] && s[1] == s[2];
                convertPixel(tb, bt1886, t.space, tb.decode16[s[0]], tb.decode16[s[1]], tb.decode16[s[2]], grey, out);
            }
        });
        return;
    }
    constexpr float kInv16 = 1.0f / 65535.0f;
    dispatchConverted(width, t, y0, y1, [&](int y, float* out) {
        const auto* s = reinterpret_cast<const uint16_t*>(reinterpret_cast<const uint8_t*>(rgba) + size_t(y) * stride);
        for (int x = 0; x < width; ++x, s += 4, out += 3) {
            out[0] = float(s[0]) * kInv16;
            out[1] = float(s[1]) * kInv16;
            out[2] = float(s[2]) * kInv16;
        }
    });
}

} // namespace OutputColor
