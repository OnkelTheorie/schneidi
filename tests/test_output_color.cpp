// SPDX-License-Identifier: AGPL-3.0-only
// OutputColor::fromRgba (export: finished RGBA frames into the encoder's picture format in the render workers) against
// the Y'CbCr formula (ITU-R BT.601/709/2020, SMPTE 240M; limited and full range), for every layout targetOf() knows:
// yuv420p/422p/444p and their full-range "j" variants, 10-bit planar (low bits), NV12, P010 (10 bit in the high bits),
// RGB24, RGBA. Chroma of subsampled layouts = the mean of the pixels it covers; a picture split into row bands (the
// workers) = the picture in one go; unknown pixel formats are refused.

#include "check.h"

#include "core/ColorSpace.h"
#include "engine/ColorTransform.h"
#include "engine/HdrTone.h"
#include "engine/OutputColor.h"

extern "C" {
#include <libavutil/pixfmt.h>
}

#include <QCoreApplication>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

struct Ycc {
    double y, cb, cr;
};

void weights(int cs, double& kr, double& kb)
{
    switch (cs) {
    case 240: kr = 0.212, kb = 0.087; break;
    case 709: kr = 0.2126, kb = 0.0722; break;
    case 2020: kr = 0.2627, kb = 0.0593; break;
    default: kr = 0.299, kb = 0.114; break; // 601 family
    }
}

// R'G'B' 0..255 -> Y'CbCr code values of `bits` bits (exact, unrounded)
Ycc encode(double r, double g, double b, int cs, int bits, bool full)
{
    double kr, kb;
    weights(cs, kr, kb);
    r /= 255, g /= 255, b /= 255;
    const double y = kr * r + (1 - kr - kb) * g + kb * b;
    const double pb = (b - y) / (2 * (1 - kb)), pr = (r - y) / (2 * (1 - kr));
    const double s = double(1 << (bits - 8));
    if (full) return {s * 255 * y, s * (128 + 255 * pb), s * (128 + 255 * pr)};
    return {s * (16 + 219 * y), s * (128 + 224 * pb), s * (128 + 224 * pr)};
}

struct Format {
    const char* name;
    int av;
    OutputColor::Layout layout;
    int bits;
    bool msb, full;
};

const Format kFormats[] = {
    {"yuv420p", AV_PIX_FMT_YUV420P, OutputColor::Layout::Yuv420, 8, false, false},
    {"yuvj420p", AV_PIX_FMT_YUVJ420P, OutputColor::Layout::Yuv420, 8, false, true},
    {"yuv422p", AV_PIX_FMT_YUV422P, OutputColor::Layout::Yuv422, 8, false, false},
    {"yuvj422p", AV_PIX_FMT_YUVJ422P, OutputColor::Layout::Yuv422, 8, false, true},
    {"yuv444p", AV_PIX_FMT_YUV444P, OutputColor::Layout::Yuv444, 8, false, false},
    {"yuvj444p", AV_PIX_FMT_YUVJ444P, OutputColor::Layout::Yuv444, 8, false, true},
    {"yuv420p10le", AV_PIX_FMT_YUV420P10LE, OutputColor::Layout::Yuv420, 10, false, false},
    {"yuv422p10le", AV_PIX_FMT_YUV422P10LE, OutputColor::Layout::Yuv422, 10, false, false},
    {"yuv444p10le", AV_PIX_FMT_YUV444P10LE, OutputColor::Layout::Yuv444, 10, false, false},
    {"nv12", AV_PIX_FMT_NV12, OutputColor::Layout::Nv12, 8, false, false},
    {"p010le", AV_PIX_FMT_P010LE, OutputColor::Layout::Nv12, 10, true, false},
};

// A converted picture with its planes (sizes from the layout)
struct Planes {
    int w = 0, h = 0, cw = 0, ch = 0, bytes = 1;
    bool nv = false;
    std::vector<uint8_t> p[3];
    OutputColor::Target target;

    Planes(const Format& f, int width, int height, int colorspace)
    {
        w = width, h = height;
        bytes = f.bits > 8 ? 2 : 1;
        nv = f.layout == OutputColor::Layout::Nv12;
        cw = f.layout == OutputColor::Layout::Yuv444 ? w : w / 2;
        ch = f.layout == OutputColor::Layout::Yuv420 || nv ? h / 2 : h;
        CHECK(OutputColor::targetOf(f.av, target));
        CHECK(target.layout == f.layout && target.bits == f.bits && target.msb == f.msb && target.fullRange == f.full);
        target.colorspace = colorspace;
        p[0].assign(size_t(w) * h * bytes, 0xee);
        target.planes[0] = p[0].data();
        target.strides[0] = w * bytes;
        if (nv) {
            p[1].assign(size_t(cw) * 2 * ch * bytes, 0xee);
            target.planes[1] = p[1].data();
            target.strides[1] = cw * 2 * bytes;
        } else {
            for (int i : {1, 2}) {
                p[i].assign(size_t(cw) * ch * bytes, 0xee);
                target.planes[i] = p[i].data();
                target.strides[i] = cw * bytes;
            }
        }
    }
    int read(int plane, int index, int shift) const
    {
        const uint8_t* d = p[plane].data();
        return bytes == 2 ? (d[2 * index] | d[2 * index + 1] << 8) >> shift : d[index];
    }
    int y(int x, int yy, int shift) const { return read(0, yy * w + x, shift); }
    int cb(int cx, int cy, int shift) const { return nv ? read(1, cy * cw * 2 + 2 * cx, shift) : read(1, cy * cw + cx, shift); }
    int cr(int cx, int cy, int shift) const { return nv ? read(1, cy * cw * 2 + 2 * cx + 1, shift) : read(2, cy * cw + cx, shift); }
};

const std::array<std::array<int, 3>, 9> kColors{{{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}, {0, 0, 0},
                                                 {191, 191, 0}, {0, 191, 191}, {128, 128, 128}, {25, 13, 51}}};

// Every format, every standard: a picture of 2x2 blocks of one colour each -> every sample within rounding of the formula
void testFlatBlocks()
{
    const int w = 2 * int(kColors.size()), h = 4;
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto& c = kColors[size_t(x / 2)];
            uint8_t* p = &rgba[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(c[0]), p[1] = uint8_t(c[1]), p[2] = uint8_t(c[2]), p[3] = uint8_t(x * 40); // alpha ignored
        }
    for (const Format& f : kFormats)
        for (int cs : {601, 709, 2020, 240}) {
            Planes out(f, w, h, cs);
            OutputColor::fromRgba(rgba.data(), w, h, w * 4, out.target);
            const int shift = f.msb ? 6 : 0;
            // 10-bit low bits: nothing above bit 9; P010: the low 6 bits empty
            bool wordsOk = true;
            if (f.bits == 10)
                for (int i = 0; i < w * h; ++i) {
                    const int raw = out.read(0, i, 0);
                    wordsOk &= f.msb ? (raw & 63) == 0 : raw < 1024;
                }
            double worst = 0;
            const int sx = w / out.cw, sy = h / out.ch;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const auto& c = kColors[size_t(x / 2)];
                    const Ycc want = encode(c[0], c[1], c[2], cs, f.bits, f.full);
                    worst = std::max(worst, std::abs(out.y(x, y, shift) - want.y));
                    if (x % sx == 0 && y % sy == 0) {
                        const int max = (1 << f.bits) - 1;
                        worst = std::max(worst, std::abs(out.cb(x / sx, y / sy, shift) - std::clamp(want.cb, 0.0, double(max))));
                        worst = std::max(worst, std::abs(out.cr(x / sx, y / sy, shift) - std::clamp(want.cr, 0.0, double(max))));
                    }
                }
            // Fixed point: within rounding (0.5) plus a hair of the 16-bit coefficients
            if (!CHECK(worst <= 0.51 && wordsOk))
                std::printf("       %s, BT.%d: largest difference %.3f%s\n", f.name, cs, worst, wordsOk ? "" : ", bad words");
        }
}

// Reference values by hand for the common case (yuv420p BT.709 limited): white, black, 75 % bars as encoders know them
void testKnownValues()
{
    const int w = 2, h = 2;
    auto one = [&](int r, int g, int b, const Format& f, int cs) {
        std::vector<uint8_t> rgba(size_t(w) * h * 4);
        for (size_t i = 0; i < rgba.size(); i += 4) rgba[i] = uint8_t(r), rgba[i + 1] = uint8_t(g), rgba[i + 2] = uint8_t(b);
        Planes out(f, w, h, cs);
        OutputColor::fromRgba(rgba.data(), w, h, w * 4, out.target);
        const int shift = f.msb ? 6 : 0;
        return std::array<int, 3>{out.y(0, 0, shift), out.cb(0, 0, shift), out.cr(0, 0, shift)};
    };
    const Format& yuv420 = kFormats[0];
    const Format& yuvj420 = kFormats[1];
    const Format& p10 = kFormats[6];
    CHECK((one(255, 255, 255, yuv420, 709) == std::array<int, 3>{235, 128, 128}));
    CHECK((one(0, 0, 0, yuv420, 709) == std::array<int, 3>{16, 128, 128}));
    CHECK((one(0, 0, 0, yuvj420, 709) == std::array<int, 3>{0, 128, 128}));
    CHECK((one(255, 255, 255, yuvj420, 709) == std::array<int, 3>{255, 128, 128}));
    CHECK((one(255, 255, 255, p10, 709) == std::array<int, 3>{940, 512, 512}));
    CHECK((one(0, 0, 0, p10, 709) == std::array<int, 3>{64, 512, 512}));
    // 100 % red: BT.709 Y 63, Cb 102, Cr 240; BT.601 Y 81, Cb 90, Cr 240
    CHECK((one(255, 0, 0, yuv420, 709) == std::array<int, 3>{63, 102, 240}));
    CHECK((one(255, 0, 0, yuv420, 601) == std::array<int, 3>{81, 90, 240}));
    // P010 = the same values as 10-bit planar, shifted up
    CHECK((one(255, 0, 0, kFormats[10], 709) == one(255, 0, 0, p10, 709)));
    // The 601 family (170M, 470BG, 624) is one matrix; an unknown standard falls back to 709
    CHECK((one(10, 200, 90, yuv420, 170) == one(10, 200, 90, yuv420, 601)));
    CHECK((one(10, 200, 90, yuv420, 470) == one(10, 200, 90, yuv420, 601)));
    CHECK((one(10, 200, 90, yuv420, 999) == one(10, 200, 90, yuv420, 709)));
}

// Chroma of a subsampled layout is the mean of its pixels: a 2x2 block of black and white -> mid gray chroma of the
// mean colour (here neutral: 128), the luma per pixel; a red/blue pair -> the mean of their chroma
void testChromaMean()
{
    const int w = 2, h = 2;
    std::vector<uint8_t> rgba(size_t(w) * h * 4, 0);
    auto set = [&](int x, int y, int r, int g, int b) {
        uint8_t* p = &rgba[(size_t(y) * w + x) * 4];
        p[0] = uint8_t(r), p[1] = uint8_t(g), p[2] = uint8_t(b);
    };
    set(0, 0, 255, 0, 0);
    set(1, 0, 0, 0, 255);
    set(0, 1, 255, 0, 0);
    set(1, 1, 0, 0, 255);
    for (const Format& f : kFormats) {
        if (f.layout == OutputColor::Layout::Yuv444) continue;
        Planes out(f, w, h, 709);
        OutputColor::fromRgba(rgba.data(), w, h, w * 4, out.target);
        const int shift = f.msb ? 6 : 0;
        const Ycc red = encode(255, 0, 0, 709, f.bits, f.full), blue = encode(0, 0, 255, 709, f.bits, f.full);
        const double cb = (red.cb + blue.cb) / 2, cr = (red.cr + blue.cr) / 2;
        const bool ok = std::abs(out.cb(0, 0, shift) - cb) <= 0.51 && std::abs(out.cr(0, 0, shift) - cr) <= 0.51
            && std::abs(out.y(0, 0, shift) - red.y) <= 0.51 && std::abs(out.y(1, 0, shift) - blue.y) <= 0.51;
        if (!CHECK(ok))
            std::printf("       %s: Cb %d (want %.2f), Cr %d (want %.2f)\n", f.name, out.cb(0, 0, shift), cb,
                        out.cr(0, 0, shift), cr);
    }
}

// Row bands (the export splits a frame over threads) = the whole picture at once; odd sizes of noise
void testBands()
{
    const int w = 64, h = 38;
    std::vector<uint8_t> rgba(size_t(w) * (h + 1) * 4); // stride wider than the row: one pixel of padding
    const int stride = (w + 1) * 4;
    uint32_t s = 12345;
    for (uint8_t& v : rgba) v = uint8_t((s = s * 1103515245 + 12345) >> 16);
    for (const Format& f : kFormats) {
        Planes whole(f, w, h, 709), bands(f, w, h, 709);
        OutputColor::fromRgba(rgba.data(), w, h, stride, whole.target);
        for (int y0 = 0; y0 < h; y0 += 10) OutputColor::fromRgba(rgba.data(), w, h, stride, bands.target, y0, y0 + 10);
        bool same = true;
        for (int i = 0; i < 3; ++i) same &= whole.p[i] == bands.p[i];
        if (!CHECK(same)) std::printf("       %s: bands differ from one pass\n", f.name);
        // nothing left unwritten
        bool written = true;
        for (int i = 0; i < 3; ++i)
            if (!whole.p[i].empty()) written &= !std::all_of(whole.p[i].begin(), whole.p[i].begin() + 4, [](uint8_t v) { return v == 0xee; });
        CHECK(written);
    }
}

void testPacked()
{
    const int w = 3, h = 2;
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (size_t i = 0; i < rgba.size(); ++i) rgba[i] = uint8_t(i * 11 + 3);
    OutputColor::Target rgb, rgbaT;
    CHECK(OutputColor::targetOf(AV_PIX_FMT_RGB24, rgb) && rgb.layout == OutputColor::Layout::Rgb24);
    CHECK(OutputColor::targetOf(AV_PIX_FMT_RGBA, rgbaT) && rgbaT.layout == OutputColor::Layout::Rgba);
    std::vector<uint8_t> a(size_t(w) * h * 3), b(rgba.size());
    rgb.planes[0] = a.data();
    rgb.strides[0] = w * 3;
    rgbaT.planes[0] = b.data();
    rgbaT.strides[0] = w * 4;
    OutputColor::fromRgba(rgba.data(), w, h, w * 4, rgb);
    OutputColor::fromRgba(rgba.data(), w, h, w * 4, rgbaT);
    bool same = b == rgba;
    for (int i = 0; i < w * h; ++i) same &= std::memcmp(&a[size_t(i) * 3], &rgba[size_t(i) * 4], 3) == 0;
    CHECK(same);
    // Not one of the layouts: the caller converts another way
    OutputColor::Target t;
    CHECK(!OutputColor::targetOf(AV_PIX_FMT_YUYV422, t));
    CHECK(!OutputColor::targetOf(AV_PIX_FMT_GBRP, t));
}

// Exact double-precision reference: BT.1886 decode -> BT.709->BT.2020 primaries -> target transfer encode -> BT.2020 Y'CbCr
Ycc exactOutput(double r, double g, double b, OutputColorSpace space, int bits, bool full)
{
    double lin[3] = {
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, r),
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, g),
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, b),
    };
    const auto m = ColorTransform::fromRec709Matrix(ColorTransform::Primaries::Rec2020);
    double c2020[3] = {
        std::clamp(m[0][0] * lin[0] + m[0][1] * lin[1] + m[0][2] * lin[2], 0.0, 1.0),
        std::clamp(m[1][0] * lin[0] + m[1][1] * lin[1] + m[1][2] * lin[2], 0.0, 1.0),
        std::clamp(m[2][0] * lin[0] + m[2][1] * lin[1] + m[2][2] * lin[2], 0.0, 1.0),
    };
    double enc[3] = {};
    if (space == OutputColorSpace::Rec2020) {
        for (int i = 0; i < 3; ++i) enc[i] = ColorTransform::encodeTransfer(ColorTransform::Transfer::Bt1886, c2020[i]);
    } else if (space == OutputColorSpace::Pq) {
        for (int i = 0; i < 3; ++i)
            enc[i] = ColorTransform::encodeTransfer(ColorTransform::Transfer::Pq,
                                                    c2020[i] * (HdrTone::kReferenceWhite / 10000.0));
    } else { // Hlg: inverse OOTF for 1000-nit display (gamma 1.2) -> HLG OETF
        constexpr double kGamma = 1.2;
        double fd[3];
        for (int i = 0; i < 3; ++i) fd[i] = c2020[i] * (HdrTone::kReferenceWhite / HdrTone::kPeak);
        const double yd = HdrTone::kLuma2020[0] * fd[0] + HdrTone::kLuma2020[1] * fd[1] + HdrTone::kLuma2020[2] * fd[2];
        const double k = yd > 0.0 ? std::pow(yd, 1.0 / kGamma - 1.0) : 0.0;
        for (int i = 0; i < 3; ++i)
            enc[i] = ColorTransform::encodeTransfer(ColorTransform::Transfer::Hlg, std::clamp(fd[i] * k, 0.0, 1.0));
    }
    return encode(enc[0] * 255.0, enc[1] * 255.0, enc[2] * 255.0, 2020, bits, full);
}

void testOutputColorIds()
{
    const auto& all = ColorSpace::allOutputs();
    CHECK_EQ(int(all.size()), 4);
    for (const ColorSpace::OutputInfo& info : all) {
        const auto parsed = ColorSpace::outputFromId(QString::fromLatin1(info.id));
        CHECK(parsed.has_value() && *parsed == info.space);
        CHECK_EQ(QByteArray(ColorSpace::id(info.space)), QByteArray(info.id));
        CHECK(!ColorSpace::label(info.space).isEmpty());
    }
    CHECK(!ColorSpace::outputFromId(QStringLiteral("unknown")).has_value());
    CHECK(!ColorSpace::outputFromId(QStringLiteral("")).has_value());
    CHECK(!ColorSpace::isHdr(OutputColorSpace::Auto));
    CHECK(!ColorSpace::isHdr(OutputColorSpace::Rec2020));
    CHECK(ColorSpace::isHdr(OutputColorSpace::Hlg));
    CHECK(ColorSpace::isHdr(OutputColorSpace::Pq));
}

void testOutputSpacesExact()
{
    // Broad palette: primaries, secondaries, greys, near-black, midtones, saturated mixes
    std::vector<std::array<int, 3>> palette(kColors.begin(), kColors.end());
    for (int v : {1, 2, 5, 16, 32, 64, 96, 128, 160, 192, 224, 250, 254}) palette.push_back({v, v, v});
    uint32_t rng = 98765;
    for (int i = 0; i < 64; ++i) {
        auto next = [&] { return int(((rng = rng * 1103515245u + 12345u) >> 16) & 0xff); };
        palette.push_back({next(), next(), next()});
    }
    const int w = 2 * int(palette.size()), h = 2;
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    std::vector<uint16_t> rgba16(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto& c = palette[size_t(x / 2)];
            uint8_t* p = &rgba[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(c[0]), p[1] = uint8_t(c[1]), p[2] = uint8_t(c[2]), p[3] = 255;
            uint16_t* q = &rgba16[(size_t(y) * w + x) * 4];
            q[0] = uint16_t(c[0] * 257), q[1] = uint16_t(c[1] * 257), q[2] = uint16_t(c[2] * 257), q[3] = 65535;
        }
    // 10-bit formats: all three non-Auto spaces within 1 code value of the exact double formula (both 8-bit and 16-bit input)
    const Format tenBitFormats[] = {kFormats[6], kFormats[7], kFormats[8], kFormats[10]};
    for (OutputColorSpace sp : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
        for (const Format& f : tenBitFormats) {
            for (bool sixteen : {false, true}) {
                Planes out(f, w, h, 2020);
                out.target.space = sp;
                if (sixteen) OutputColor::fromRgba16(rgba16.data(), w, h, w * 8, out.target);
                else OutputColor::fromRgba(rgba.data(), w, h, w * 4, out.target);
                const int shift = f.msb ? 6 : 0;
                const int sx = w / out.cw, sy = h / out.ch;
                double worst = 0;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const auto& c = palette[size_t(x / 2)];
                        const Ycc want = exactOutput(c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, sp, f.bits, f.full);
                        worst = std::max(worst, std::abs(out.y(x, y, shift) - want.y));
                        if (x % sx == 0 && y % sy == 0) {
                            worst = std::max(worst, std::abs(out.cb(x / sx, y / sy, shift) - want.cb));
                            worst = std::max(worst, std::abs(out.cr(x / sx, y / sy, shift) - want.cr));
                        }
                    }
                if (!CHECK(worst <= 1.0))
                    std::printf("       %s (%s, %s): worst diff %.3f (> 1.0)\n", ColorSpace::id(sp), f.name,
                                sixteen ? "16-bit" : "8-bit", worst);
            }
        }
    }
    // 8-bit Rec.2020 SDR within 1 code value as well
    for (const Format& f : {kFormats[0], kFormats[9]}) {
        Planes out(f, w, h, 2020);
        out.target.space = OutputColorSpace::Rec2020;
        OutputColor::fromRgba(rgba.data(), w, h, w * 4, out.target);
        const int sx = w / out.cw, sy = h / out.ch;
        double worst = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const auto& c = palette[size_t(x / 2)];
                const Ycc want = exactOutput(c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, OutputColorSpace::Rec2020, 8, false);
                worst = std::max(worst, std::abs(out.y(x, y, 0) - want.y));
                if (x % sx == 0 && y % sy == 0) {
                    worst = std::max(worst, std::abs(out.cb(x / sx, y / sy, 0) - want.cb));
                    worst = std::max(worst, std::abs(out.cr(x / sx, y / sy, 0) - want.cr));
                }
            }
        CHECK(worst <= 1.0);
    }
    // Fine 16-bit near-black values (sub-8-bit steps) through fromRgba16 stay within 1 code value at 10 bit
    {
        const int nw = 64, nh = 2;
        std::vector<uint16_t> dark(size_t(nw) * nh * 4);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                const uint16_t v = uint16_t((x / 2) * 32); // 0..992 in 16-bit (~0..3.9 in 8-bit)
                uint16_t* q = &dark[(size_t(y) * nw + x) * 4];
                q[0] = v, q[1] = uint16_t(v / 2), q[2] = uint16_t(v * 2), q[3] = 65535;
            }
        for (OutputColorSpace sp : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
            Planes out(kFormats[6], nw, nh, 2020);
            out.target.space = sp;
            OutputColor::fromRgba16(dark.data(), nw, nh, nw * 8, out.target);
            double worst = 0;
            for (int x = 0; x < nw; x += 2) {
                const uint16_t* q = &dark[size_t(x) * 4];
                const Ycc want = exactOutput(q[0] / 65535.0, q[1] / 65535.0, q[2] / 65535.0, sp, 10, false);
                worst = std::max(worst, std::abs(out.y(x, 0, 0) - want.y));
                worst = std::max(worst, std::abs(out.cb(x / 2, 0, 0) - want.cb));
                worst = std::max(worst, std::abs(out.cr(x / 2, 0, 0) - want.cr));
            }
            if (!CHECK(worst <= 1.0))
                std::printf("       dark 16-bit %s: worst diff %.3f\n", ColorSpace::id(sp), worst);
        }
    }
}

void testGreyAndWhiteAnchors()
{
    // Every 8-bit grey level stays strictly neutral (Cb = Cr = 512 in 10 bit, 128 in 8 bit)
    const int w = 512, h = 2;
    std::vector<uint8_t> grey(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t v = uint8_t(x / 2);
            uint8_t* p = &grey[(size_t(y) * w + x) * 4];
            p[0] = p[1] = p[2] = v, p[3] = 255;
        }
    for (OutputColorSpace sp : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
        Planes out(kFormats[6], w, h, 2020);
        out.target.space = sp;
        OutputColor::fromRgba(grey.data(), w, h, w * 4, out.target);
        bool neutral = true;
        for (int cx = 0; cx < w / 2; ++cx)
            neutral &= (out.cb(cx, 0, 0) == 512 && out.cr(cx, 0, 0) == 512);
        CHECK(neutral);
        // Black -> Y = 64
        CHECK_EQ(out.y(0, 0, 0), 64);
        // White (255, 255, 255): check reference anchors
        const int whiteY = out.y(w - 1, 0, 0);
        if (sp == OutputColorSpace::Rec2020) {
            CHECK_EQ(whiteY, 940);
        } else if (sp == OutputColorSpace::Pq) {
            // ST 2084 signal of 203 nits (~0.580689 -> limited 10-bit Y = 64 + 876 * 0.580689 = 572.68 -> 573)
            const double sig = ColorTransform::encodeTransfer(ColorTransform::Transfer::Pq, HdrTone::kReferenceWhite / 10000.0);
            const int want = int(std::lround(64.0 + 876.0 * sig));
            CHECK(std::abs(whiteY - want) <= 1);
            CHECK_EQ(whiteY, 573);
        } else { // HLG: 100 % SDR white lands on 75 % signal (limited 10-bit Y = 64 + 876 * 0.75 = 721)
            const double yNorm = (whiteY - 64.0) / 876.0;
            CHECK(std::abs(yNorm - 0.75) < 0.002);
            CHECK_EQ(whiteY, 721);
        }
    }
    // Row bands with non-Auto spaces match one pass bit-for-bit
    const int bw = 64, bh = 38;
    std::vector<uint8_t> noise(size_t(bw) * bh * 4);
    uint32_t s = 54321;
    for (uint8_t& v : noise) v = uint8_t((s = s * 1103515245u + 12345u) >> 16);
    for (OutputColorSpace sp : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
        Planes whole(kFormats[6], bw, bh, 2020), bands(kFormats[6], bw, bh, 2020);
        whole.target.space = bands.target.space = sp;
        OutputColor::fromRgba(noise.data(), bw, bh, bw * 4, whole.target);
        for (int y0 = 0; y0 < bh; y0 += 10)
            OutputColor::fromRgba(noise.data(), bw, bh, bw * 4, bands.target, y0, y0 + 10);
        CHECK(whole.p[0] == bands.p[0] && whole.p[1] == bands.p[1] && whole.p[2] == bands.p[2]);
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("output_color");
    testFlatBlocks();
    testKnownValues();
    testChromaMean();
    testBands();
    testPacked();
    testOutputColorIds();
    testOutputSpacesExact();
    testGreyAndWhiteAnchors();
    return Check::result();
}
