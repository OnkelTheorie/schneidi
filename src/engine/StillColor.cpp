// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/StillColor.h"

#include <QColorSpace>
#include <QMutex>
#include <QSet>

#include <algorithm>
#include <cstdlib>

namespace StillColor {

namespace {

constexpr int kSameWithin = 2; // code values: below that the profile is sRGB, written down differently

// True if the RGB profile changes colours visibly, tried on a grid over the whole cube with the greys in between
bool changesColors(const QColorSpace& from, const QColorSpace& srgb)
{
    constexpr int kSteps = 6;
    constexpr int kGreys = 64;
    QImage probe(kSteps * kSteps * kSteps + kGreys, 1, QImage::Format_RGB32);
    auto* px = reinterpret_cast<QRgb*>(probe.bits());
    for (int r = 0; r < kSteps; ++r)
        for (int g = 0; g < kSteps; ++g)
            for (int b = 0; b < kSteps; ++b) *px++ = qRgb(r * 51, g * 51, b * 51);
    for (int i = 0; i < kGreys; ++i) *px++ = qRgb(i * 4, i * 4, i * 4);
    probe.setColorSpace(from);
    const QImage after = probe.convertedToColorSpace(srgb);
    if (after.isNull()) return false;
    const auto* a = reinterpret_cast<const QRgb*>(probe.constBits());
    const QImage rgb = after.convertToFormat(QImage::Format_RGB32);
    const auto* b = reinterpret_cast<const QRgb*>(rgb.constBits());
    for (int i = 0; i < probe.width(); ++i)
        if (std::max({std::abs(qRed(a[i]) - qRed(b[i])), std::abs(qGreen(a[i]) - qGreen(b[i])),
                      std::abs(qBlue(a[i]) - qBlue(b[i]))})
            > kSameWithin)
            return true;
    return false;
}

QMutex g_mutex;
QSet<QString> g_converted;

} // namespace

void noteConverted(const QString& file, bool converted)
{
    QMutexLocker lock(&g_mutex);
    if (converted) g_converted.insert(file);
    else g_converted.remove(file);
}

bool wasConverted(const QString& file)
{
    QMutexLocker lock(&g_mutex);
    return g_converted.contains(file);
}

QImage toSrgb(const QImage& image)
{
    const QColorSpace from = image.colorSpace();
    if (image.isNull() || !from.isValid()) return image;
    const QColorSpace srgb(QColorSpace::SRgb);
    if (from == srgb) return image;
    bool rgb = true;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (from.transferFunction() == QColorSpace::TransferFunction::St2084
        || from.transferFunction() == QColorSpace::TransferFunction::Hlg)
        return image;
    rgb = from.colorModel() == QColorSpace::ColorModel::Rgb;
#endif
    if (rgb && !changesColors(from, srgb)) return image;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // Grey and CMYK pictures have to change their pixel format on the way
    const bool grey = image.format() == QImage::Format_Grayscale8 || image.format() == QImage::Format_Grayscale16;
    const QImage out = rgb && !grey ? image.convertedToColorSpace(srgb)
                                    : image.convertedToColorSpace(srgb, QImage::Format_RGBA8888);
#else
    const QImage out = image.convertedToColorSpace(srgb);
#endif
    return out.isNull() ? image : out;
}

} // namespace StillColor
