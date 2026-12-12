// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Lightweight, bounds-checked TIFF/DNG metadata and embedded JPEG preview reader (0.29 package D).
//
// Why our own parser: FFmpeg's tiff decoder unpacks compressed raw strips/tiles (uncompressed, lossless JPEG,
// Deflate) but does not expose DNG colour calibration tags (AsShotNeutral, ColorMatrix1/2, ForwardMatrix1/2,
// BaselineExposure), crop/active-area boxes, SubIFD inventories, or embedded JPEG previews. Keeping the parser
// dependency-free avoids pulling in LibRaw/libtiff across AppImage, Windows, Flatpak and Android builds.
//
// Safety: reads only small header/IFD windows via seek/read (never buffers multi-megabyte raw files), enforces
// strict caps on IFD count, recursion depth, tag count and payload size, detects IFD cycles, and uses overflow-safe
// 64-bit bounds checks on every offset and length.

#include <QByteArray>
#include <QImage>
#include <QSize>
#include <QString>
#include <QVector>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace DngMeta {

// Standard TIFF / DNG PhotometricInterpretation (0x0106) values relevant to DNG stills
inline constexpr uint16_t kPhotometricRgb = 2;
inline constexpr uint16_t kPhotometricYCbCr = 6;
inline constexpr uint16_t kPhotometricCfa = 32803;
inline constexpr uint16_t kPhotometricLinearRaw = 34892;

// Standard TIFF / DNG Compression (0x0103) values
inline constexpr uint16_t kCompressionNone = 1;
inline constexpr uint16_t kCompressionOldJpeg = 6;
inline constexpr uint16_t kCompressionJpeg = 7;          // lossless JPEG (SOF3) for RAW, or baseline JPEG for previews
inline constexpr uint16_t kCompressionDeflate = 8;
inline constexpr uint16_t kCompressionAdobeDeflate = 32946;
inline constexpr uint16_t kCompressionLossyJpeg = 34892; // DNG 1.4 lossy JPEG
inline constexpr uint16_t kCompressionJpegXl = 52546;    // DNG 1.7 JPEG XL

// 2x2 RGB Bayer CFA arrangements (tag 0x828E with 0x828D == {2, 2})
enum class CfaPattern : uint8_t { None = 0, Rggb, Bggr, Grbg, Gbrg, Other };

// Summary of one IFD or SubIFD inside a DNG file
struct Ifd {
    uint64_t offset = 0;        // byte offset of this IFD in the file
    bool isSubIfd = false;
    uint32_t subfileType = 0;   // NewSubfileType (0x00FE): 0 = primary full-res, bit 0 (1) = reduced-res/preview
    bool hasSubfileType = false;
    uint32_t width = 0;         // ImageWidth (0x0100)
    uint32_t height = 0;        // ImageLength (0x0101)
    uint16_t samplesPerPixel = 1; // SamplesPerPixel (0x0115)
    std::array<uint16_t, 4> bitsPerSample{}; // BitsPerSample (0x0102)
    int bitsPerSampleCount = 0;
    uint16_t compression = kCompressionNone; // Compression (0x0103)
    uint16_t photometric = 0;                // PhotometricInterpretation (0x0106)
    uint16_t orientation = 0;                // Orientation (0x0112), 0 = absent in this IFD
    bool tiled = false;                      // true = TileWidth/TileLength/TileOffsets, false = strips
    uint32_t tileWidth = 0;                  // TileWidth (0x0142)
    uint32_t tileLength = 0;                 // TileLength (0x0143)
    uint32_t rowsPerStrip = 0;               // RowsPerStrip (0x0116)
    uint32_t chunkCount = 0;                 // number of strips or tiles
    uint64_t firstChunkOffset = 0;           // byte offset of strip/tile 0 (exact JPEG start for single-strip preview)
    uint64_t firstChunkLength = 0;           // byte count of strip/tile 0
    uint64_t totalDataBytes = 0;             // sum of strip/tile byte counts

    bool isCfa() const { return photometric == kPhotometricCfa; }
    bool isLinearRaw() const { return photometric == kPhotometricLinearRaw; }
    bool isRaw() const { return isCfa() || isLinearRaw(); }
    uint16_t bitDepth() const { return bitsPerSampleCount > 0 ? bitsPerSample[0] : 0; }
};

// An embedded single-strip rendered JPEG preview inside the DNG (usually NewSubfileType 1 or 0x10001)
struct Preview {
    int ifdIndex = -1;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    uint16_t orientation = 0; // 0 = inherit Info::orientation
    uint16_t compression = 0;
    uint16_t photometric = 0;
    uint32_t subfileType = 0;
};

struct Info {
    bool valid = false;
    bool bigEndian = false;
    std::array<uint8_t, 4> dngVersion{}; // DNGVersion (0xC612), e.g. {1, 4, 0, 0}

    QVector<Ifd> ifds;       // all discovered IFDs and SubIFDs
    int rawIfd = -1;         // index of primary RAW IFD (CFA or LinearRaw), -1 if none
    QVector<Preview> previews;
    int bestPreviewIndex = -1; // index into `previews` of the largest embedded JPEG preview, -1 if none

    // CFA (applicable when raw()->isCfa())
    std::array<uint16_t, 2> cfaDim{};   // CFARepeatPatternDim (0x828D)
    std::array<uint8_t, 4> cfaBytes{};  // CFAPattern (0x828E), first 4 entries
    CfaPattern cfaPattern = CfaPattern::None;

    // Sensor levels and linearization
    std::array<uint16_t, 2> blackLevelRepeatDim{1, 1}; // BlackLevelRepeatDim (0xC619)
    std::array<double, 4> blackLevel{};                // BlackLevel (0xC61A)
    int blackLevelCount = 0;
    std::array<double, 4> whiteLevel{};                // WhiteLevel (0xC61D)
    int whiteLevelCount = 0;
    bool hasLinearizationTable = false;                // LinearizationTable (0xC618) present

    // Color calibration
    std::array<double, 3> asShotNeutral{1.0, 1.0, 1.0}; // AsShotNeutral (0xC628)
    bool hasAsShotNeutral = false;
    std::array<double, 2> asShotWhiteXY{};              // AsShotWhiteXY (0xC629)
    bool hasAsShotWhiteXY = false;
    std::array<double, 3> analogBalance{1.0, 1.0, 1.0}; // AnalogBalance (0xC627)
    bool hasAnalogBalance = false;
    std::array<double, 9> colorMatrix1{};               // ColorMatrix1 (0xC621), row-major 3x3
    bool hasColorMatrix1 = false;
    std::array<double, 9> colorMatrix2{};               // ColorMatrix2 (0xC622), row-major 3x3
    bool hasColorMatrix2 = false;
    std::array<double, 9> forwardMatrix1{};             // ForwardMatrix1 (0xC714), row-major 3x3
    bool hasForwardMatrix1 = false;
    std::array<double, 9> forwardMatrix2{};             // ForwardMatrix2 (0xC715), row-major 3x3
    bool hasForwardMatrix2 = false;
    uint16_t calibrationIlluminant1 = 0;                // CalibrationIlluminant1 (0xC65A)
    uint16_t calibrationIlluminant2 = 0;                // CalibrationIlluminant2 (0xC65B)
    double baselineExposure = 0.0;                      // BaselineExposure (0xC62A), in EV
    bool hasBaselineExposure = false;

    // Geometry and orientation
    uint16_t orientation = 1;                           // EXIF Orientation (0x0112), 1..8
    std::array<double, 2> defaultCropOrigin{};          // DefaultCropOrigin (0xC61F): {x, y}
    std::array<double, 2> defaultCropSize{};            // DefaultCropSize (0xC620): {w, h}
    bool hasDefaultCrop = false;
    std::array<uint32_t, 4> activeArea{};               // ActiveArea (0xC68D): {top, left, bottom, right}
    bool hasActiveArea = false;

    const Ifd* raw() const { return rawIfd >= 0 && rawIfd < ifds.size() ? &ifds[rawIfd] : nullptr; }
    const Preview* bestPreview() const
    {
        return bestPreviewIndex >= 0 && bestPreviewIndex < previews.size() ? &previews[bestPreviewIndex] : nullptr;
    }
    // Upright display dimensions (raw or crop or preview, transposed for orientations 5..8)
    QSize displaySize() const;
};

// Cheap check: valid TIFF header + DNGVersion (0xC612) tag in IFD0. Reads only header + IFD0.
bool isDng(const QString& path);

// Full DNG metadata parse from file (seek/read only) or memory buffer. nullopt if not a valid DNG.
std::optional<Info> read(const QString& path);
std::optional<Info> readFromMemory(const QByteArray& data);

// Applies EXIF orientation (1..8) to turn an image upright. Values outside 2..8 return `img` unchanged.
QImage applyOrientation(const QImage& img, uint16_t orientation);

// Decodes the largest embedded JPEG preview in `path` (or in-memory buffer), turned upright by the DNG's orientation.
// When `maxSize` is valid, scales down during JPEG decode to fit inside `maxSize` (preserving aspect ratio).
// Returns a null QImage if the file is not a DNG or carries no decodable JPEG preview.
QImage previewImage(const QString& path, const QSize& maxSize = {});
QImage previewImage(const QString& path, const Info& info, const QSize& maxSize = {});
QImage previewImageFromMemory(const QByteArray& data, const Info& info, const QSize& maxSize = {});

// On-demand chunk offsets/lengths and LinearizationTable for the primary RAW IFD (used by RawDevelop's uncompressed
// strip/tile unpacker so DngMeta::Info stays compact during metadata probing).
struct RawLayout {
    std::vector<uint32_t> chunkOffsets;
    std::vector<uint32_t> chunkByteCounts;
    std::vector<uint16_t> linearizationTable; // empty if absent
    uint16_t planarConfig = 1;                // PlanarConfiguration (0x011C): 1 = chunky, 2 = planar
};

bool readRawLayout(const QString& path, const Info& info, RawLayout& out);
bool readRawLayoutFromMemory(const QByteArray& data, const Info& info, RawLayout& out);

} // namespace DngMeta
