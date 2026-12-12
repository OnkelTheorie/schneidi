// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Single-frame camera RAW (DNG) developer: raw sensor samples -> upright Rec.709 working-space QImage.
//
// Pipeline:
//   1. Decode raw samples:
//      - Uncompressed strips/tiles (8/10/12/14/16-bit, II/MM, CFA or LinearRaw): bounds-checked own unpacker,
//        applying LinearizationTable (if present) and BlackLevel/WhiteLevel -> camera linear [0, 1].
//      - Lossless JPEG (compression 7 with SOF3, nearly every camera): own LosslessJpeg, then the same as above.
//      - Deflate, lossy JPEG: FFmpeg's libavcodec tiff decoder (which, except for Deflate, already applies LinearizationTable and BlackLevel/WhiteLevel and scales to 0..65535;
//        never applied twice).
//      - Unsupported compression (JPEG XL 52546, refused lossy JPEG) or unsupported CFA (e.g. X-Trans):
//        fall back to DngMeta::previewImage and report Method::FallbackPreview.
//   2. White balance (AsShotNeutral, else AsShotWhiteXY, else (1, 1, 1)) with anti-magenta highlight clipping
//      (each WB-scaled channel clipped to the white-balanced minimum = 1.0 after normalizing gains by max(neutral)).
//   3. ActiveArea / DefaultCrop preserving exact CFA phase for odd crop offsets.
//   4. Demosaic (CFA only): half-resolution 2x2 superpixel when maxSize permits, else Malvar-He-Cutler (default)
//      or Bilinear; LinearRaw (3-sample or monochrome) skips demosaicing.
//   5. Camera -> XYZ D50 -> Bradford -> linear Rec.709 (ForwardMatrix or inverted ColorMatrix, dual illuminant
//      interpolated in 1/CCT) scaled by BaselineExposure (2^EV).
//   6. Photo tone on the luminance: sensor white -> 255 for any BaselineExposure, then an S-curve fitted to camera
//      JPEGs (photoTone in the .cpp) + HdrTone::desaturateToGamut + BT.1886 encode table.
//   7. EXIF orientation 1..8 applied post-demosaic.

#include "engine/DngMeta.h"

#include <QByteArray>
#include <QImage>
#include <QSize>
#include <QString>

#include <cstdint>

namespace RawDevelop {

enum class Demosaic : uint8_t {
    Bilinear = 0,
    Malvar, // Malvar-He-Cutler (2004) 5x5 gradient-corrected linear demosaicing (default)
};

// Which path produced Result::image, so callers / UI can distinguish full RAW development from preview fallback.
enum class Method : uint8_t {
    Failed = 0,
    DevelopedCfa,       // CFA Bayer raw developed through our pipeline
    DevelopedLinearRaw, // LinearRaw (3-sample or monochrome) developed through our pipeline
    FallbackPreview,    // Undecodable raw (e.g. JPEG XL, unknown CFA) fell back to embedded JPEG preview
};

struct Options {
    QSize maxSize{};                      // Optional upright max size; enables half-res 2x2 path when it covers maxSize
    Demosaic demosaic = Demosaic::Malvar;
    int threads = 0;                      // 0 = Compose::forRows default pool, 1 = single-threaded
};

struct Result {
    QImage image;
    Method method = Method::Failed;
    bool halfRes = false;                 // true if the half-resolution 2x2 path was taken
    bool ok() const { return method != Method::Failed && !image.isNull(); }
};

// Same pixel-count ceiling as MediaProbe's decodableStill: (w + 128) * (h + 128) < INT_MAX / 8 (~268 MP).
bool withinPixelCap(uint64_t width, uint64_t height);

// Upright size of the picture develop() returns without a maxSize, from the header alone (a raw we cannot develop: the
// embedded preview's). Invalid: no picture at all. A damaged file can still come out as its (smaller) preview.
QSize pictureSize(const DngMeta::Info& info);

// Develops a single DNG photo from disk using pre-parsed `info` (or reading metadata if omitted).
Result develop(const QString& path, const DngMeta::Info& info, const Options& opt = {});
Result develop(const QString& path, const Options& opt = {});

// Develops a single DNG photo from an in-memory buffer.
Result developFromMemory(const QByteArray& bytes, const DngMeta::Info& info, const Options& opt = {});
Result developFromMemory(const QByteArray& bytes, const Options& opt = {});

} // namespace RawDevelop
