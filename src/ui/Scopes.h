// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <QImage>
#include <QPointF>
#include <QVector>
#include <array>

// Video scopes of the Color page (like DaVinci Resolve): Waveform (luma), RGB Parade, RGB Overlay (R/G/B waveform on top of each other), Vectorscope, Histogram.
// Pure computation without widgets, safe to run off the UI thread (QImage only, no fonts/painting of text).
// The frame is point-sampled down to at most maxColumns x maxRows pixels before analysis, so a 960x540 preview
// frame costs about a millisecond.
namespace Scopes {

enum class Type { Waveform, Parade, Vectorscope, Histogram, Overlay };

constexpr int kLevels = 256;     // vertical resolution of waveform/parade, bins of the histogram
constexpr int kVectorSize = 256; // default vectorscope grid (kVectorSize x kVectorSize)
constexpr int kMaxAnalysisColumns = 960;
constexpr int kMaxAnalysisRows = 540;
constexpr int kMaxVectorSize = 512;
constexpr int kMaxLevel = 1023;  // graticule labels in 10-bit code values like DaVinci
constexpr double kMinZoom = 1.0;
constexpr double kMaxZoom = 8.0;

struct AnalysisSize {
    int maxColumns = 480;
    int maxRows = 270;
    int vectorSize = kVectorSize;
    bool operator==(const AnalysisSize&) const = default;
};

// Target analysis resolution for a scope plot of plotPx physical pixels at zoom.
// Quantized into discrete steps so resizing does not re-analyse per pixel, and capped for playback speed.
AnalysisSize analysisSizeFor(Type type, QSize plotPx, double zoom = 1.0);

struct GraticuleTick {
    int level = 0;       // 10-bit code value 0..kMaxLevel
    double norm = 0.0;   // position in the visible range 0..1
    bool major = false;  // major grid line (gets a label)
};

// Grid lines and labels for a visible normalized value range [vMin, vMax] in [0, 1].
// Step size adapts to the zoom so zoomed views show finer 10-bit subdivisions.
QVector<GraticuleTick> graticuleTicks(double vMin, double vMax);

// BT.709 luma (full range 0..255) of an 8-bit RGB pixel, rounded
int luma(int r, int g, int b);
// BT.709 colour difference of an RGB colour (components 0..1): cb, cr in -0.5..0.5
void chroma(double r, double g, double b, double* cb, double* cr);
// Vectorscope cell of cb/cr (x = Cb to the right, y = Cr upwards -> row 0 = Cr +0.5)
QPoint vectorCell(double cb, double cr, int size = kVectorSize);

struct Data {
    int columns = 0;       // width of waveform/parade (= downsampled frame width)
    int rows = 0;          // sampled rows per column
    int samples = 0;       // analysed pixels (columns * rows)
    int vectorSize = kVectorSize; // side of vectorscope grid (kVectorSize or kMaxVectorSize)
    QVector<quint32> luma; // waveform: columns * kLevels, index x * kLevels + level
    std::array<QVector<quint32>, 3> rgb;              // parade R, G, B, same layout as luma
    QVector<quint32> vector;                          // vectorSize^2, index row * vectorSize + col
    std::array<std::array<quint32, kLevels>, 4> hist{}; // histogram R, G, B, Y

    bool isEmpty() const { return samples == 0; }
    quint32 wave(int x, int level) const { return luma.value(x * kLevels + level); }
    quint32 parade(int channel, int x, int level) const { return rgb[channel].value(x * kLevels + level); }
    quint32 vec(QPoint cell) const { return vector.value(cell.y() * vectorSize + cell.x()); }
};

Data compute(const QImage& frame, int maxColumns = 480, int maxRows = 270, int vectorSize = kVectorSize);

// Trace image (transparent background, premultiplied) in data resolution, scaled up by the widget:
// Waveform/Overlay columns x kLevels, Parade 3*columns x kLevels (R | G | B), Vectorscope kVectorSize^2.
// Level 0 is the bottom row. Histogram has no trace image (drawn as curves) -> null image.
QImage trace(const Data& d, Type type);

// Brightness 0..1 of a cell with count hits out of reference samples (logarithmic, single hits stay visible)
double intensity(quint32 count, double reference);

} // namespace Scopes
