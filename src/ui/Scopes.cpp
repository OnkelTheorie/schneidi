// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/Scopes.h"

#include "app/Theme.h"

#include <algorithm>
#include <cmath>

namespace Scopes {

namespace {
constexpr double kWr = 0.2126, kWg = 0.7152, kWb = 0.0722; // BT.709

// Integer luma weights (sum 65536) for the inner loop
constexpr int kIr = 13933, kIg = 46871, kIb = 4732;
static_assert(kIr + kIg + kIb == 65536);

// Colour difference scale for 8-bit values: cb = (b - y) / 1.8556 / 255 -> cell = 128 + cb * 255
constexpr double kCb = 1.0 / 1.8556, kCr = 1.0 / 1.5748;

inline int lumaFast(int r, int g, int b) { return (kIr * r + kIg * g + kIb * b + 32768) >> 16; }

inline int cell(double v, int size = kVectorSize)
{
    return std::clamp(int(std::floor(size * 0.5 + v * (size - 1))), 0, size - 1);
}

// Trace pixel: colour with brightness i (premultiplied ARGB)
inline QRgb tracePixel(const QColor& c, double i)
{
    const int a = std::clamp(int(i * 255 + 0.5), 0, 255);
    return qRgba(c.red() * a / 255, c.green() * a / 255, c.blue() * a / 255, a);
}
} // namespace

int luma(int r, int g, int b) { return lumaFast(r, g, b); }

void chroma(double r, double g, double b, double* cb, double* cr)
{
    const double y = kWr * r + kWg * g + kWb * b;
    *cb = (b - y) * kCb;
    *cr = (r - y) * kCr;
}

QPoint vectorCell(double cb, double cr, int size)
{
    return {cell(cb, size), size - 1 - cell(cr, size)};
}

AnalysisSize analysisSizeFor(Type type, QSize plotPx, double zoom)
{
    const int w = std::max(0, plotPx.width());
    const int h = std::max(0, plotPx.height());
    const double z = std::clamp(zoom, kMinZoom, kMaxZoom);
    switch (type) {
    case Type::Waveform:
    case Type::Overlay:
        if (w > 720) return {kMaxAnalysisColumns, kMaxAnalysisRows, kVectorSize};
        if (w > 520) return {640, 360, kVectorSize};
        return {480, 270, kVectorSize};
    case Type::Parade: {
        // Parade draws 3 panels side by side: 480 columns per channel is already 1440 px wide
        const int perPanel = (w + 2) / 3;
        if (perPanel > 520) return {640, 360, kVectorSize};
        return {480, 270, kVectorSize};
    }
    case Type::Vectorscope: {
        const int effective = int(std::lround(std::min(w, h) * z));
        if (effective > 720) return {kMaxAnalysisColumns, kMaxAnalysisRows, kMaxVectorSize};
        if (effective > 320) return {640, 360, kMaxVectorSize};
        return {480, 270, kVectorSize};
    }
    case Type::Histogram:
        return {480, 270, kVectorSize};
    }
    return {};
}

QVector<GraticuleTick> graticuleTicks(double vMin, double vMax)
{
    const double span = std::clamp(vMax - vMin, 1e-6, 1.0);
    const double zoom = 1.0 / span;
    int majorStep = 256;
    if (zoom >= 6.0) majorStep = 32;
    else if (zoom >= 3.0) majorStep = 64;
    else if (zoom >= 1.5) majorStep = 128;
    const int minorStep = majorStep / 2;

    QVector<GraticuleTick> out;
    for (int v = 0; v <= kMaxLevel + 1; v += minorStep) {
        const int level = std::min(v, kMaxLevel);
        const double t = double(level) / kMaxLevel;
        const double norm = (t - vMin) / span;
        // Tolerance includes boundary ticks like 512 (512/1023 ≈ 0.5005) at exact 2x [0, 0.5]
        if (norm < -0.005 || norm > 1.005) continue;
        const bool major = (v % majorStep == 0) || level == kMaxLevel;
        out.append({level, std::clamp(norm, 0.0, 1.0), major});
    }
    return out;
}

double intensity(quint32 count, double reference)
{
    if (count == 0) return 0;
    reference = std::max(reference, 1.0);
    return std::min(1.0, 0.22 + 0.78 * std::log1p(double(count)) / std::log1p(reference));
}

Data compute(const QImage& frame, int maxColumns, int maxRows, int vectorSize)
{
    Data d;
    if (frame.isNull() || frame.width() <= 0 || frame.height() <= 0) return d;
    QImage img = frame;
    bool bytesRgba = false; // RGBA8888 byte order, else 0xAARRGGBB words
    switch (img.format()) {
    case QImage::Format_RGBA8888:
    case QImage::Format_RGBX8888:
    case QImage::Format_RGBA8888_Premultiplied:
        bytesRgba = true;
        break;
    case QImage::Format_RGB32:
    case QImage::Format_ARGB32:
    case QImage::Format_ARGB32_Premultiplied:
        break;
    default:
        img = img.convertToFormat(QImage::Format_RGB32);
    }
    const int vs = std::clamp(vectorSize, kVectorSize, kMaxVectorSize);
    const int stepX = std::max(1, (img.width() + maxColumns - 1) / std::max(1, maxColumns));
    const int stepY = std::max(1, (img.height() + maxRows - 1) / std::max(1, maxRows));
    d.columns = (img.width() + stepX - 1) / stepX;
    d.rows = (img.height() + stepY - 1) / stepY;
    d.samples = d.columns * d.rows;
    d.vectorSize = vs;
    d.luma.fill(0, d.columns * kLevels);
    for (auto& ch : d.rgb) ch.fill(0, d.columns * kLevels);
    d.vector.fill(0, vs * vs);

    quint32* wl = d.luma.data();
    quint32* wr = d.rgb[0].data();
    quint32* wg = d.rgb[1].data();
    quint32* wb = d.rgb[2].data();
    quint32* vec = d.vector.data();
    // Vectorscope cells per 8-bit difference (b - y), (r - y) for the default 256 grid; for higher-res grids use
    // sub-integer luma (Q8) so smooth chroma gradients have no striping gaps.
    std::array<int, 511> cbCell, crCell;
    const bool highResVec = vs > kVectorSize;
    if (!highResVec) {
        for (int i = 0; i < 511; ++i) {
            cbCell[i] = cell((i - 255) / 255.0 * kCb, vs);
            crCell[i] = vs - 1 - cell((i - 255) / 255.0 * kCr, vs);
        }
    }
    const qint64 cbMul = qint64(std::llround(kCb * (vs - 1) * 65536.0 / (255.0 * 256.0)));
    const qint64 crMul = qint64(std::llround(kCr * (vs - 1) * 65536.0 / (255.0 * 256.0)));
    const qint64 half = qint64(vs) << 15; // (vs / 2) * 65536
    for (int y = 0, row = 0; y < img.height(); y += stepY, ++row) {
        const uchar* line = img.constScanLine(y);
        for (int x = 0, col = 0; x < img.width(); x += stepX, ++col) {
            int r, g, b;
            if (bytesRgba) {
                const uchar* p = line + x * 4;
                r = p[0];
                g = p[1];
                b = p[2];
            } else {
                const QRgb p = reinterpret_cast<const QRgb*>(line)[x];
                r = qRed(p);
                g = qGreen(p);
                b = qBlue(p);
            }
            int l;
            int vx, vy;
            if (highResVec) {
                const int y8 = (kIr * r + kIg * g + kIb * b + 128) >> 8;
                l = (y8 + 128) >> 8;
                vx = std::clamp(int((half + qint64((b << 8) - y8) * cbMul) >> 16), 0, vs - 1);
                vy = vs - 1 - std::clamp(int((half + qint64((r << 8) - y8) * crMul) >> 16), 0, vs - 1);
            } else {
                l = lumaFast(r, g, b);
                vx = cbCell[b - l + 255];
                vy = crCell[r - l + 255];
            }
            const int base = col * kLevels;
            ++wl[base + l];
            ++wr[base + r];
            ++wg[base + g];
            ++wb[base + b];
            ++d.hist[0][r];
            ++d.hist[1][g];
            ++d.hist[2][b];
            ++d.hist[3][l];
            ++vec[vy * vs + vx];
        }
    }
    return d;
}

QImage trace(const Data& d, Type type)
{
    if (d.isEmpty() || type == Type::Histogram) return {};
    if (type == Type::Vectorscope) {
        const int vs = d.vectorSize > 0 ? d.vectorSize : kVectorSize;
        QImage img(vs, vs, QImage::Format_ARGB32_Premultiplied);
        // A cell "full" at 0.2 % of all samples at 256x256, scaled with cell area for larger grids
        const double areaScale = double(kVectorSize * kVectorSize) / double(vs * vs);
        const double ref = std::max(4.0, d.samples * 0.002 * areaScale);
        for (int y = 0; y < vs; ++y) {
            QRgb* line = reinterpret_cast<QRgb*>(img.scanLine(y));
            for (int x = 0; x < vs; ++x)
                line[x] = tracePixel(Theme::scopeTrace, intensity(d.vector[y * vs + x], ref));
        }
        return img;
    }
    if (type == Type::Overlay) {
        QImage img(d.columns, kLevels, QImage::Format_ARGB32_Premultiplied);
        const double ref = std::max(2.0, d.rows * 0.1);
        for (int level = 0; level < kLevels; ++level) {
            QRgb* line = reinterpret_cast<QRgb*>(img.scanLine(kLevels - 1 - level));
            for (int x = 0; x < d.columns; ++x) {
                // Premultiplied: channel value = brightness, alpha = strongest channel (drawn with Plus)
                const int c[3] = {int(intensity(d.rgb[0][x * kLevels + level], ref) * 255 + 0.5),
                                  int(intensity(d.rgb[1][x * kLevels + level], ref) * 255 + 0.5),
                                  int(intensity(d.rgb[2][x * kLevels + level], ref) * 255 + 0.5)};
                line[x] = qRgba(c[0], c[1], c[2], std::max({c[0], c[1], c[2]}));
            }
        }
        return img;
    }
    const int panels = type == Type::Parade ? 3 : 1;
    QImage img(d.columns * panels, kLevels, QImage::Format_ARGB32_Premultiplied);
    // A cell "full" when a tenth of the column hits it
    const double ref = std::max(2.0, d.rows * 0.1);
    for (int p = 0; p < panels; ++p) {
        const QVector<quint32>& src = type == Type::Parade ? d.rgb[p] : d.luma;
        const QColor& color = type == Type::Waveform ? Theme::scopeTrace
                              : p == 0              ? Theme::scopeRed
                              : p == 1              ? Theme::scopeGreen
                                                    : Theme::scopeBlue;
        for (int level = 0; level < kLevels; ++level) {
            QRgb* line = reinterpret_cast<QRgb*>(img.scanLine(kLevels - 1 - level)) + p * d.columns;
            for (int x = 0; x < d.columns; ++x) line[x] = tracePixel(color, intensity(src[x * kLevels + level], ref));
        }
    }
    return img;
}

} // namespace Scopes
