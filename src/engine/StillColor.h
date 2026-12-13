// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Colour profiles of photos (embedded ICC): phones save Display P3, cameras often Adobe RGB, print files CMYK. Their
// values shown as if they were sRGB look washed out (or wrong); here they are converted to sRGB, which the picture
// engine takes as it is. Only for clips whose input color space is Auto: a space picked by hand speaks about the
// values as stored in the file.

#include <QImage>
#include <QString>

namespace StillColor {

// `image` as sRGB according to its embedded profile. Returned as it came (same pixels, no copy) without a profile,
// with one that means sRGB (also the many variants that differ by rounding only), with an HDR one (PQ, HLG: needs a
// tone curve, not a clipped conversion) and with one Qt cannot use.
QImage toSrgb(const QImage& image);

// Whether the file's picture was converted by its profile when the picture engine last loaded it (false: no, or not
// loaded yet). The timeline's tiles come from there: a tile of such a photo has its colours already
void noteConverted(const QString& file, bool converted);
bool wasConverted(const QString& file);

} // namespace StillColor
