// SPDX-License-Identifier: AGPL-3.0-only
// DngMeta parser, embedded JPEG preview + EXIF orientation, hostile TIFF/DNG inputs, and FFmpeg tiff decoder
// contract verification for synthetic CFA 16-bit, CFA 12-bit, SubIFD CFA, and LinearRaw 16-bit DNGs.
#include "check.h"
#include "synth_dng.h"

#include "engine/DngMeta.h"
#include "engine/OpenMedia.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <QApplication>
#include <QColor>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

bool near(double a, double b, double eps = 1e-5)
{
    return std::abs(a - b) <= eps;
}

QImage quadrantImage(int w, int h)
{
    // Four distinct solid quadrants so every rotation/mirror is uniquely identifiable even after JPEG compression
    QImage img(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool right = x >= w / 2, bottom = y >= h / 2;
            const QColor c = !right && !bottom ? QColor(240, 20, 20)   // TL: red
                             : right && !bottom ? QColor(20, 220, 20)  // TR: green
                             : !right && bottom ? QColor(20, 40, 240)  // BL: blue
                                                : QColor(240, 230, 20); // BR: yellow
            img.setPixelColor(x, y, c);
        }
    }
    return img;
}

// Inverse of DngMeta::applyOrientation: produces the stored image that `applyOrientation(..., orient)` turns back upright
QImage inverseOrientation(const QImage& upright, uint16_t orient)
{
    switch (orient) {
    case 2: return DngMeta::applyOrientation(upright, 2); // self-inverse
    case 3: return DngMeta::applyOrientation(upright, 3); // self-inverse
    case 4: return DngMeta::applyOrientation(upright, 4); // self-inverse
    case 5: return DngMeta::applyOrientation(upright, 5); // self-inverse (transpose)
    case 6: return DngMeta::applyOrientation(upright, 8); // inverse of 90 CW is 270 CW
    case 7: return DngMeta::applyOrientation(upright, 7); // self-inverse (transverse)
    case 8: return DngMeta::applyOrientation(upright, 6); // inverse of 270 CW is 90 CW
    default: return upright;
    }
}

bool colorClose(QColor got, QColor want, int tol = 35)
{
    return std::abs(got.red() - want.red()) <= tol && std::abs(got.green() - want.green()) <= tol
           && std::abs(got.blue() - want.blue()) <= tol;
}

void testIsDng(const QString& dir)
{
    for (bool be : {false, true}) {
        SynthDng::Spec s;
        s.bigEndian = be;
        const QString p = dir + (be ? "/valid_be.dng" : "/valid_le.dng");
        CHECK(SynthDng::writeFile(p, s));
        CHECK(DngMeta::isDng(p));

        s.writeDngVersion = false;
        const QString plain = dir + (be ? "/plain_be.tiff" : "/plain_le.tiff");
        CHECK(SynthDng::writeFile(plain, s));
        CHECK(!DngMeta::isDng(plain));
        CHECK(!DngMeta::read(plain).has_value());
    }
    // Non-TIFF, empty, directory, missing
    const QString png = dir + "/not.png";
    QImage(8, 8, QImage::Format_RGB888).save(png, "PNG");
    CHECK(!DngMeta::isDng(png));
    CHECK(!DngMeta::isDng(dir));
    CHECK(!DngMeta::isDng(dir + "/missing.dng"));

    const QString empty = dir + "/empty.dng";
    {
        QFile f(empty);
        CHECK(f.open(QIODevice::WriteOnly));
    }
    CHECK(!DngMeta::isDng(empty));
}

void testAllFieldsBothEndian(const QString& dir)
{
    for (bool be : {false, true}) {
        SynthDng::Spec s;
        s.bigEndian = be;
        s.subIfdLayout = true;
        s.subIfdType = be ? 13 : 4; // exercise both TIFF_LONG (4) and TIFF_IFD (13) SubIFDs tag types
        s.width = 48;
        s.height = 32;
        s.bitsPerSample = 12;
        s.cfaDim = {2, 2};
        s.cfaPattern = {0, 1, 1, 2}; // RGGB
        s.dngVersion = {1, 6, 0, 0};
        s.orientation = 6; // 90 CW -> displaySize transposed
        s.blackLevel = {256.0, 257.5, 258.0, 255.25};
        s.whiteLevel = {4095};
        s.linearizationTable = {0, 100, 500, 4095};
        s.asShotNeutral = std::array<double, 3>{0.48, 1.0, 0.62};
        s.asShotWhiteXY = std::array<double, 2>{0.3127, 0.3290};
        s.analogBalance = std::array<double, 3>{1.02, 1.0, 0.98};
        s.colorMatrix1 = std::array<double, 9>{0.8, -0.2, -0.05, -0.4, 1.2, 0.15, -0.05, 0.12, 0.65};
        s.colorMatrix2 = std::array<double, 9>{0.72, -0.18, -0.07, -0.35, 1.15, 0.18, -0.06, 0.14, 0.61};
        s.forwardMatrix1 = std::array<double, 9>{0.55, 0.30, 0.11, 0.25, 0.68, 0.07, 0.02, 0.10, 0.70};
        s.forwardMatrix2 = std::array<double, 9>{0.52, 0.32, 0.12, 0.23, 0.70, 0.07, 0.01, 0.09, 0.72};
        s.calibrationIlluminant1 = 17; // Standard Light A
        s.calibrationIlluminant2 = 21; // D65
        s.baselineExposure = -0.75;
        s.defaultCropOrigin = std::array<double, 2>{4.0, 2.0};
        s.defaultCropSize = std::array<double, 2>{40.0, 28.0};
        s.activeArea = std::array<uint32_t, 4>{2, 4, 30, 44};

        // Two embedded JPEG previews: small IFD0 (16x12) + larger SubIFD1 (40x28)
        QImage smallPrev(16, 12, QImage::Format_RGB888);
        smallPrev.fill(QColor(20, 40, 220));
        QImage bigPrev(40, 28, QImage::Format_RGB888);
        bigPrev.fill(QColor(20, 210, 40));
        s.previews = {{smallPrev, 1, 0, 90}, {bigPrev, 0x10001u, 0, 95}};

        const QString path = dir + (be ? "/all_be.dng" : "/all_le.dng");
        CHECK(SynthDng::writeFile(path, s));
        const std::optional<DngMeta::Info> info = DngMeta::read(path);
        if (!CHECK(info.has_value())) continue;

        CHECK(info->valid);
        CHECK_EQ(info->bigEndian, be);
        CHECK(info->dngVersion == std::array<uint8_t, 4>({1, 6, 0, 0}));
        CHECK_EQ(int(info->ifds.size()), 3);
        if (CHECK(info->raw() != nullptr)) {
            CHECK(info->raw()->isSubIfd);
            CHECK(info->raw()->isCfa());
            CHECK(!info->raw()->isLinearRaw());
            CHECK_EQ(info->raw()->width, 48u);
            CHECK_EQ(info->raw()->height, 32u);
            CHECK_EQ(info->raw()->bitDepth(), 12u);
            CHECK_EQ(info->raw()->samplesPerPixel, 1u);
            CHECK_EQ(info->raw()->compression, DngMeta::kCompressionNone);
            CHECK(!info->raw()->tiled);
            CHECK_EQ(info->raw()->chunkCount, 1u);
            CHECK_EQ(info->raw()->totalDataBytes, uint64_t(48 * 32 * 3 / 2));
        }
        CHECK(info->cfaPattern == DngMeta::CfaPattern::Rggb);
        CHECK(info->cfaDim == std::array<uint16_t, 2>({2, 2}));
        CHECK_EQ(info->blackLevelCount, 4);
        CHECK(info->blackLevelRepeatDim == std::array<uint16_t, 2>({2, 2}));
        for (int i = 0; i < 4; ++i) CHECK(near(info->blackLevel[size_t(i)], s.blackLevel[size_t(i)]));
        CHECK_EQ(info->whiteLevelCount, 1);
        CHECK(near(info->whiteLevel[0], 4095.0));
        CHECK(info->hasLinearizationTable);
        CHECK(info->hasAsShotNeutral);
        for (int i = 0; i < 3; ++i) CHECK(near(info->asShotNeutral[size_t(i)], (*s.asShotNeutral)[size_t(i)]));
        CHECK(info->hasAsShotWhiteXY);
        for (int i = 0; i < 2; ++i) CHECK(near(info->asShotWhiteXY[size_t(i)], (*s.asShotWhiteXY)[size_t(i)]));
        CHECK(info->hasAnalogBalance);
        for (int i = 0; i < 3; ++i) CHECK(near(info->analogBalance[size_t(i)], (*s.analogBalance)[size_t(i)]));
        CHECK(info->hasColorMatrix1 && info->hasColorMatrix2);
        CHECK(info->hasForwardMatrix1 && info->hasForwardMatrix2);
        for (int i = 0; i < 9; ++i) {
            CHECK(near(info->colorMatrix1[size_t(i)], (*s.colorMatrix1)[size_t(i)]));
            CHECK(near(info->colorMatrix2[size_t(i)], (*s.colorMatrix2)[size_t(i)]));
            CHECK(near(info->forwardMatrix1[size_t(i)], (*s.forwardMatrix1)[size_t(i)]));
            CHECK(near(info->forwardMatrix2[size_t(i)], (*s.forwardMatrix2)[size_t(i)]));
        }
        CHECK_EQ(info->calibrationIlluminant1, 17u);
        CHECK_EQ(info->calibrationIlluminant2, 21u);
        CHECK(info->hasBaselineExposure && near(info->baselineExposure, -0.75));
        CHECK_EQ(info->orientation, 6u);
        CHECK(info->hasDefaultCrop);
        CHECK(near(info->defaultCropOrigin[0], 4.0) && near(info->defaultCropOrigin[1], 2.0));
        CHECK(near(info->defaultCropSize[0], 40.0) && near(info->defaultCropSize[1], 28.0));
        CHECK(info->hasActiveArea);
        CHECK(info->activeArea == *s.activeArea);
        // Orientation 6 transposes defaultCropSize (40x28 -> 28x40)
        CHECK_EQ(info->displaySize(), QSize(28, 40));

        // Largest preview (40x28 green) must be picked over 16x12 blue
        CHECK_EQ(int(info->previews.size()), 2);
        if (CHECK(info->bestPreview() != nullptr)) {
            CHECK_EQ(info->bestPreview()->width, 40u);
            CHECK_EQ(info->bestPreview()->height, 28u);
        }
        const QImage prev = DngMeta::previewImage(path);
        if (CHECK(!prev.isNull())) {
            CHECK_EQ(prev.size(), QSize(28, 40)); // rotated 90 CW by orientation 6
            CHECK(colorClose(prev.pixelColor(14, 20), QColor(20, 210, 40)));
        }
    }
}

void testLinearRawTiledAndCfaVariants(const QString& dir)
{
    // LinearRaw 16-bit 3-sample tiled DNG with no embedded preview
    {
        SynthDng::Spec s;
        s.linearRaw = true;
        s.tiled = true;
        s.tileWidth = 16;
        s.tileLength = 16;
        s.width = 32;
        s.height = 24;
        s.bitsPerSample = 16;
        s.blackLevel = {512.0, 513.0, 514.0};
        s.whiteLevel = {65000, 65100, 65200};
        const QString p = dir + "/linear_tiled.dng";
        CHECK(SynthDng::writeFile(p, s));
        const auto info = DngMeta::read(p);
        if (CHECK(info.has_value() && info->raw() != nullptr)) {
            CHECK(info->raw()->isLinearRaw());
            CHECK(!info->raw()->isCfa());
            CHECK_EQ(info->raw()->samplesPerPixel, 3u);
            CHECK_EQ(info->raw()->bitsPerSampleCount, 3);
            CHECK_EQ(info->raw()->bitDepth(), 16u);
            CHECK(info->raw()->tiled);
            CHECK_EQ(info->raw()->tileWidth, 16u);
            CHECK_EQ(info->raw()->tileLength, 16u);
            CHECK_EQ(info->raw()->chunkCount, 4u); // 2 x 2 tiles
            CHECK_EQ(info->blackLevelCount, 3);
            CHECK(near(info->blackLevel[0], 512.0) && near(info->blackLevel[1], 513.0) && near(info->blackLevel[2], 514.0));
            CHECK_EQ(info->whiteLevelCount, 3);
            CHECK(near(info->whiteLevel[0], 65000.0) && near(info->whiteLevel[1], 65100.0) && near(info->whiteLevel[2], 65200.0));
            CHECK(info->cfaPattern == DngMeta::CfaPattern::None);
            CHECK(info->previews.isEmpty());
            CHECK(info->bestPreview() == nullptr);
        }
        CHECK(DngMeta::previewImage(p).isNull());
    }

    // All 4 standard Bayer patterns
    struct PatCase { std::array<uint8_t, 4> bytes; DngMeta::CfaPattern expected; };
    for (const PatCase& c : {PatCase{{0, 1, 1, 2}, DngMeta::CfaPattern::Rggb},
                             PatCase{{2, 1, 1, 0}, DngMeta::CfaPattern::Bggr},
                             PatCase{{1, 0, 2, 1}, DngMeta::CfaPattern::Grbg},
                             PatCase{{1, 2, 0, 1}, DngMeta::CfaPattern::Gbrg}}) {
        SynthDng::Spec s;
        s.cfaPattern = c.bytes;
        const auto info = DngMeta::readFromMemory(SynthDng::build(s));
        CHECK(info.has_value() && info->cfaPattern == c.expected);
    }
}

void testPreviewOrientations(const QString& dir)
{
    const QImage upright = quadrantImage(48, 32);
    for (uint16_t orient = 1; orient <= 8; ++orient) {
        SynthDng::Spec s;
        s.subIfdLayout = true;
        s.orientation = orient;
        s.previews = {{inverseOrientation(upright, orient), 1, 0, 96}};
        const QString path = dir + QString("/orient_%1.dng").arg(orient);
        CHECK(SynthDng::writeFile(path, s));
        const QImage got = DngMeta::previewImage(path);
        if (!CHECK(!got.isNull())) continue;
        CHECK_EQ(got.size(), QSize(48, 32));
        CHECK(colorClose(got.pixelColor(10, 8), QColor(240, 20, 20)));   // TL red
        CHECK(colorClose(got.pixelColor(38, 8), QColor(20, 220, 20)));   // TR green
        CHECK(colorClose(got.pixelColor(10, 24), QColor(20, 40, 240)));  // BL blue
        CHECK(colorClose(got.pixelColor(38, 24), QColor(240, 230, 20))); // BR yellow
        if (orient == 6) {
            const QImage scaled = DngMeta::previewImage(path, QSize(24, 24));
            if (CHECK(!scaled.isNull())) CHECK_EQ(scaled.size(), QSize(24, 16));
        }
    }
}

void testHostileInputs(const QString& dir)
{
    // 1. Truncated files at every byte length near header/IFDs and sampled lengths through EOF
    for (bool be : {false, true}) {
        SynthDng::Spec s;
        s.bigEndian = be;
        s.subIfdLayout = true;
        s.subIfdType = be ? 13 : 4; // exercise both TIFF_LONG (4) and TIFF_IFD (13) SubIFDs tag types
        s.blackLevel = {128.0};
        s.whiteLevel = {4095};
        s.colorMatrix1 = std::array<double, 9>{1, 0, 0, 0, 1, 0, 0, 0, 1};
        s.previews = {{quadrantImage(16, 16), 1, 0, 90}};
        const QByteArray full = SynthDng::build(s);
        for (qsizetype len = 0; len < full.size(); len += (len < 256 ? 1 : 19)) {
            const auto r = DngMeta::readFromMemory(full.left(len));
            if (len < 14) CHECK(!r.has_value());
            if (r.has_value()) CHECK(r->ifds.size() <= 64);
        }
        // Truncated on disk too: previewImage must return null cleanly when JPEG payload is cut off
        const QString trunc = dir + (be ? "/trunc_be.dng" : "/trunc_le.dng");
        QFile f(trunc);
        CHECK(f.open(QIODevice::WriteOnly) && f.write(full.left(full.size() / 2)) == full.size() / 2);
        f.close();
        (void)DngMeta::isDng(trunc);
        (void)DngMeta::previewImage(trunc);
    }

    // 2. IFD chain self-cycle: nextIfd == 8 (points back to IFD0)
    {
        QByteArray b("II", 2);
        SynthDng::detail::putU16(b, 42, false);
        SynthDng::detail::putU32(b, 8, false); // IFD0 at 8
        SynthDng::detail::putU16(b, 1, false); // 1 tag: DNGVersion
        SynthDng::detail::putU16(b, 0xC612, false);
        SynthDng::detail::putU16(b, 1, false);
        SynthDng::detail::putU32(b, 4, false);
        b.append("\x01\x04\x00\x00", 4);
        SynthDng::detail::putU32(b, 8, false); // cycle back to 8!
        const auto info = DngMeta::readFromMemory(b);
        CHECK(info.has_value() && info->ifds.size() == 1);
    }

    // 3. SubIFD self-cycle + wild offsets + huge counts + zero-denominator rationals
    {
        QByteArray b("II", 2);
        SynthDng::detail::putU16(b, 42, false);
        SynthDng::detail::putU32(b, 8, false);
        SynthDng::detail::putU16(b, 6, false);
        // Tag 1: SubIFDs -> offset 8 (self-cycle!)
        SynthDng::detail::putU16(b, 0x014A, false);
        SynthDng::detail::putU16(b, 13, false);
        SynthDng::detail::putU32(b, 1, false);
        SynthDng::detail::putU32(b, 8, false);
        // Tag 2: StripOffsets with huge count 0xFFFFFFFF (overflow test)
        SynthDng::detail::putU16(b, 0x0111, false);
        SynthDng::detail::putU16(b, 4, false);
        SynthDng::detail::putU32(b, 0xFFFFFFFFu, false);
        SynthDng::detail::putU32(b, 0xFFFFFFF0u, false);
        // Tag 3: DNGVersion
        SynthDng::detail::putU16(b, 0xC612, false);
        SynthDng::detail::putU16(b, 1, false);
        SynthDng::detail::putU32(b, 4, false);
        b.append("\x01\x04\x00\x00", 4);
        // Tag 4: ColorMatrix1 pointing far past EOF
        SynthDng::detail::putU16(b, 0xC621, false);
        SynthDng::detail::putU16(b, 10, false);
        SynthDng::detail::putU32(b, 9, false);
        SynthDng::detail::putU32(b, 0x7FFFFFFFu, false);
        // Tag 5: BaselineExposure with denominator == 0 (at offset 86)
        const uint32_t zeroRatOff = 8 + 2 + 6 * 12 + 4;
        SynthDng::detail::putU16(b, 0xC62A, false);
        SynthDng::detail::putU16(b, 10, false);
        SynthDng::detail::putU32(b, 1, false);
        SynthDng::detail::putU32(b, zeroRatOff, false);
        // Tag 6: LinearizationTable claiming huge size past EOF
        SynthDng::detail::putU16(b, 0xC618, false);
        SynthDng::detail::putU16(b, 3, false);
        SynthDng::detail::putU32(b, 0x10000000u, false);
        SynthDng::detail::putU32(b, 100, false);
        SynthDng::detail::putU32(b, 0, false); // next IFD = 0
        // Zero-denominator SRATIONAL: 5 / 0
        SynthDng::detail::putU32(b, 5, false);
        SynthDng::detail::putU32(b, 0, false);

        const auto info = DngMeta::readFromMemory(b);
        if (CHECK(info.has_value())) {
            CHECK_EQ(int(info->ifds.size()), 1);
            CHECK(!info->hasColorMatrix1);
            CHECK(!info->hasBaselineExposure);
            CHECK(!info->hasLinearizationTable);
        }
    }

    // 4. Bogus IFD0 entry count (65535) in a tiny 32-byte buffer
    {
        QByteArray b("MM", 2);
        SynthDng::detail::putU16(b, 42, true);
        SynthDng::detail::putU32(b, 8, true);
        SynthDng::detail::putU16(b, 0xFFFFu, true);
        b.append(22, '\x00');
        CHECK(!DngMeta::readFromMemory(b).has_value());
    }

    // 5. Two-node IFD chain cycle: IFD0 (offset 8) -> IFD1 (offset 26) -> IFD0 (offset 8)
    {
        QByteArray b("II", 2);
        SynthDng::detail::putU16(b, 42, false);
        SynthDng::detail::putU32(b, 8, false);
        // IFD0 at 8 (1 entry = 18 bytes -> ends at 26)
        SynthDng::detail::putU16(b, 1, false);
        SynthDng::detail::putU16(b, 0xC612, false);
        SynthDng::detail::putU16(b, 1, false);
        SynthDng::detail::putU32(b, 4, false);
        b.append("\x01\x04\x00\x00", 4);
        SynthDng::detail::putU32(b, 26, false);
        // IFD1 at 26 (1 entry -> cycles back to 8)
        SynthDng::detail::putU16(b, 1, false);
        SynthDng::detail::putU16(b, 0x0100, false);
        SynthDng::detail::putU16(b, 4, false);
        SynthDng::detail::putU32(b, 1, false);
        SynthDng::detail::putU32(b, 0xFFFFFFFFu, false); // absurd width: displaySize() must refuse it
        SynthDng::detail::putU32(b, 8, false);
        const auto info = DngMeta::readFromMemory(b);
        if (CHECK(info.has_value())) {
            CHECK_EQ(int(info->ifds.size()), 2);
            CHECK(!info->displaySize().isValid());
        }
    }

    // 6. Corrupt largest preview falls back to smaller valid JPEG preview
    {
        SynthDng::Spec s;
        s.subIfdLayout = true;
        QImage smallOk(16, 12, QImage::Format_RGB888);
        smallOk.fill(QColor(220, 30, 30));
        QImage bigCorrupt(48, 36, QImage::Format_RGB888);
        bigCorrupt.fill(QColor(30, 220, 30));
        s.previews = {{smallOk, 1, 0, 95}, {bigCorrupt, 0x10001u, 0, 95}};
        QByteArray bytes = SynthDng::build(s);
        const auto info = DngMeta::readFromMemory(bytes);
        if (CHECK(info.has_value() && info->bestPreview() != nullptr)) {
            // Keep SOI (FF D8) intact so parser accepts it as JPEG, but scramble the body so decoding fails
            const qsizetype body = qsizetype(info->bestPreview()->offset) + 2;
            const qsizetype len = qsizetype(info->bestPreview()->length) - 2;
            for (qsizetype i = 0; i < len; ++i) bytes[body + i] = char(0x00);
            const QString p = dir + "/corrupt_big_preview.dng";
            QFile f(p);
            CHECK(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size());
            f.close();
            const QImage img = DngMeta::previewImage(p);
            if (CHECK(!img.isNull())) {
                CHECK_EQ(img.size(), QSize(16, 12));
                CHECK(colorClose(img.pixelColor(8, 6), QColor(220, 30, 30)));
            }
        }
    }
}

// 60 chained IFDs, each naming StripOffsets 1000 times with the largest table that is read: reading every copy would
// go through ~15 GB
void testRepeatedTags()
{
    constexpr uint32_t kIfds = 60, kEntries = 1000, kTable = 65536;
    QByteArray b("II");
    SynthDng::detail::putU16(b, 42, false);
    SynthDng::detail::putU32(b, 8 + kTable * 4, false);
    b.append(QByteArray(qsizetype(kTable) * 4, '\1')); // the table, shared by all entries
    for (uint32_t i = 0; i < kIfds; ++i) {
        const uint32_t next = uint32_t(b.size()) + 2 + (kEntries + 1) * 12 + 4;
        SynthDng::detail::putU16(b, uint16_t(kEntries + 1), false);
        for (uint32_t e = 0; e <= kEntries; ++e) {
            const bool version = e == kEntries;
            SynthDng::detail::putU16(b, version ? 0xC612 : 0x0111, false);
            SynthDng::detail::putU16(b, version ? 1 : 4, false);
            SynthDng::detail::putU32(b, version ? 4 : kTable, false);
            SynthDng::detail::putU32(b, version ? 0x00000401 : 8, false);
        }
        SynthDng::detail::putU32(b, i + 1 < kIfds ? next : 0, false);
    }
    QElapsedTimer t;
    t.start();
    const auto info = DngMeta::readFromMemory(b);
    std::printf("repeated tags: %lld ms\n", (long long)t.elapsed());
    if (CHECK(info)) CHECK_EQ(int(info->ifds.size()), int(kIfds));
    CHECK(t.elapsed() < 1500);
}

struct FfmpegDecoded {
    bool ok = false;
    QString error;
    QString demuxer;
    QString pixFmt;
    int width = 0;
    int height = 0;
    AVPixelFormat fmt = AV_PIX_FMT_NONE;
    int sideDataCount = 0;
    bool hasDisplayMatrix = false;
    QString metadataSummary;
    std::vector<uint16_t> topRowU16; // first 8 sample values of row 0 (native endian)
    std::vector<uint16_t> row1U16;   // first 8 sample values of row 1 (native endian)
};

// Decodes a DNG file through libavformat (OpenMedia::input) + libavcodec (tiff) to observe FFmpeg's exact contract
FfmpegDecoded decodeWithFfmpeg(const QString& path)
{
    FfmpegDecoded out;
    AVFormatContext* fmt = nullptr;
    if (const int r = OpenMedia::input(&fmt, path.toUtf8().constData()); r < 0) {
        out.error = QString("open failed (%1)").arg(r);
        return out;
    }
    out.demuxer = fmt->iformat && fmt->iformat->name ? QString::fromLatin1(fmt->iformat->name) : QString("?");
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        out.error = "find_stream_info failed";
        return out;
    }
    const int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (v < 0) {
        avformat_close_input(&fmt);
        out.error = "no video stream";
        return out;
    }
    const AVCodecParameters* par = fmt->streams[v]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        out.error = "no decoder";
        return out;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(dec, par);
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        out.error = "avcodec_open2 failed";
        return out;
    }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == v) {
            if (avcodec_send_packet(dec, pkt) >= 0 && avcodec_receive_frame(dec, frame) >= 0) {
                out.ok = true;
                break;
            }
        }
        av_packet_unref(pkt);
    }
    if (!out.ok) {
        avcodec_send_packet(dec, nullptr);
        if (avcodec_receive_frame(dec, frame) >= 0) out.ok = true;
    }
    if (out.ok) {
        out.width = frame->width;
        out.height = frame->height;
        out.fmt = AVPixelFormat(frame->format);
        const char* name = av_get_pix_fmt_name(out.fmt);
        out.pixFmt = name ? QString::fromLatin1(name) : QString("unknown(%1)").arg(frame->format);
        out.sideDataCount = frame->nb_side_data;
        out.hasDisplayMatrix = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX) != nullptr;
        QStringList meta;
        for (const AVDictionaryEntry* e = nullptr; (e = av_dict_get(frame->metadata, "", e, AV_DICT_IGNORE_SUFFIX));)
            meta << QString("%1=%2").arg(QString::fromUtf8(e->key), QString::fromUtf8(e->value));
        out.metadataSummary = meta.join(", ");
        const bool isBe = out.pixFmt.endsWith("be");
        auto loadRow = [&](const uint8_t* row, int bytes) {
            const int take = std::min(8, bytes / 2);
            std::vector<uint16_t> vals(static_cast<size_t>(take));
            for (int i = 0; i < take; ++i) {
                const uint8_t lo = row[2 * i], hi = row[2 * i + 1];
                vals[size_t(i)] = isBe ? uint16_t((uint16_t(lo) << 8) | hi) : uint16_t(lo | (uint16_t(hi) << 8));
            }
            return vals;
        };
        out.topRowU16 = loadRow(frame->data[0], frame->linesize[0]);
        if (frame->height > 1) out.row1U16 = loadRow(frame->data[0] + frame->linesize[0], frame->linesize[0]);
    } else {
        out.error = "no frame decoded";
    }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return out;
}

// Decodes raw file bytes directly with libavcodec's tiff decoder (bypassing libavformat's tiff_pipe parser)
FfmpegDecoded decodeDirectAvcodec(const QString& path)
{
    FfmpegDecoded out;
    out.demuxer = "direct-avcodec";
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        out.error = "file open failed";
        return out;
    }
    const QByteArray bytes = f.readAll();
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_TIFF);
    if (!codec) {
        out.error = "no tiff decoder";
        return out;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        out.error = "avcodec_open2 failed";
        return out;
    }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (av_new_packet(pkt, int(bytes.size())) == 0) {
        std::memcpy(pkt->data, bytes.constData(), size_t(bytes.size()));
        if (avcodec_send_packet(dec, pkt) >= 0 && avcodec_receive_frame(dec, frame) >= 0) out.ok = true;
    }
    if (out.ok) {
        out.width = frame->width;
        out.height = frame->height;
        out.fmt = AVPixelFormat(frame->format);
        const char* name = av_get_pix_fmt_name(out.fmt);
        out.pixFmt = name ? QString::fromLatin1(name) : QString("unknown(%1)").arg(frame->format);
        out.sideDataCount = frame->nb_side_data;
        out.hasDisplayMatrix = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX) != nullptr;
        QStringList meta;
        for (const AVDictionaryEntry* e = nullptr; (e = av_dict_get(frame->metadata, "", e, AV_DICT_IGNORE_SUFFIX));)
            meta << QString("%1=%2").arg(QString::fromUtf8(e->key), QString::fromUtf8(e->value));
        out.metadataSummary = meta.join(", ");
        const bool isBe = out.pixFmt.endsWith("be");
        auto loadRow = [&](const uint8_t* row, int bytesPerRow) {
            const int take = std::min(8, bytesPerRow / 2);
            std::vector<uint16_t> vals(static_cast<size_t>(take));
            for (int i = 0; i < take; ++i) {
                const uint8_t lo = row[2 * i], hi = row[2 * i + 1];
                vals[size_t(i)] = isBe ? uint16_t((uint16_t(lo) << 8) | hi) : uint16_t(lo | (uint16_t(hi) << 8));
            }
            return vals;
        };
        out.topRowU16 = loadRow(frame->data[0], frame->linesize[0]);
        if (frame->height > 1) out.row1U16 = loadRow(frame->data[0] + frame->linesize[0], frame->linesize[0]);
    } else {
        out.error = "no frame decoded";
    }
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    return out;
}

void printContract(const char* label, const FfmpegDecoded& d)
{
    std::printf("FFmpeg contract [%s]: ok=%d demuxer=%s size=%dx%d pix_fmt=%s side_data=%d displaymatrix=%d meta=[%s] err=%s\n",
                label, int(d.ok), qPrintable(d.demuxer), d.width, d.height, qPrintable(d.pixFmt), d.sideDataCount,
                int(d.hasDisplayMatrix), qPrintable(d.metadataSummary), qPrintable(d.error));
    if (!d.topRowU16.empty()) {
        std::printf("  row0 u16:");
        for (uint16_t v : d.topRowU16) std::printf(" %u", unsigned(v));
        std::printf("\n");
    }
    if (!d.row1U16.empty()) {
        std::printf("  row1 u16:");
        for (uint16_t v : d.row1U16) std::printf(" %u", unsigned(v));
        std::printf("\n");
    }
    std::fflush(stdout);
}

void testFfmpegTiffContract(const QString& dir)
{
    // Build a 16x16 RGGB pattern with known distinct raw DN values (including BlackLevel and WhiteLevel)
    auto makeCfaSamples = [](uint16_t rVal, uint16_t g1Val, uint16_t g2Val, uint16_t bVal, int w, int h) {
        std::vector<uint16_t> s(size_t(w) * h, 0);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                s[size_t(y) * w + x] = (y % 2 == 0) ? (x % 2 == 0 ? rVal : g1Val) : (x % 2 == 0 ? g2Val : bVal);
        return s;
    };

    // 1. CFA 16-bit RGGB with BlackLevel=1024, WhiteLevel=60000
    // Observed FFmpeg 7.1 contract: outputs bayer_rggb16le, ALREADY applies BlackLevel & WhiteLevel and scales
    // linearly to [0, 65535]: round((raw - BL) / (WL - BL) * 65535). Newer FFmpeg (seen with 9.1) also attaches the
    // orientation as a display matrix; RawDevelop turns the picture itself and does not look at it (test_raw_develop: 1..8).
    {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 16;
        s.blackLevel = {1024.0};
        s.whiteLevel = {60000};
        s.samples = makeCfaSamples(1024, 10000, 30000, 60000, 16, 16);
        const QString p = dir + "/contract_cfa16.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeWithFfmpeg(p);
        printContract("CFA 16-bit (in: R=1024 G1=10000 G2=30000 B=60000, BL=1024 WL=60000)", d);
        CHECK(d.ok);
        CHECK_EQ(d.width, 16);
        CHECK_EQ(d.height, 16);
        CHECK_EQ(d.pixFmt, QString("bayer_rggb16le"));
        if (CHECK(d.topRowU16.size() >= 2 && d.row1U16.size() >= 2)) {
            CHECK_EQ(int(d.topRowU16[0]), 0);     // (1024-1024)/58976*65535
            CHECK_EQ(int(d.topRowU16[1]), 9974);  // (10000-1024)/58976*65535 = 9974.26
            CHECK_EQ(int(d.row1U16[0]), 32199);   // (30000-1024)/58976*65535 = 32198.61
            CHECK_EQ(int(d.row1U16[1]), 65535);   // (60000-1024)/58976*65535
        }
    }

    // 2. CFA 12-bit RGGB with BlackLevel=256, WhiteLevel=4095
    // Observed FFmpeg 7.1 contract: unpacks 12-bit MSB-first stream to bayer_rggb16le and rescales to [0, 65535].
    {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 12;
        s.blackLevel = {256.0};
        s.whiteLevel = {4095};
        s.samples = makeCfaSamples(256, 1024, 2048, 4095, 16, 16);
        const QString p = dir + "/contract_cfa12.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeWithFfmpeg(p);
        printContract("CFA 12-bit (in: R=256 G1=1024 G2=2048 B=4095, BL=256 WL=4095)", d);
        CHECK(d.ok);
        CHECK_EQ(d.width, 16);
        CHECK_EQ(d.height, 16);
        CHECK_EQ(d.pixFmt, QString("bayer_rggb16le"));
        if (CHECK(d.topRowU16.size() >= 2 && d.row1U16.size() >= 2)) {
            CHECK_EQ(int(d.topRowU16[0]), 0);     // (256-256)/3839*65535
            CHECK_EQ(int(d.topRowU16[1]), 13110); // (1024-256)/3839*65535 = 13110.42
            CHECK_EQ(int(d.row1U16[0]), 30591);   // (2048-256)/3839*65535 = 30590.98
            CHECK_EQ(int(d.row1U16[1]), 65535);   // (4095-256)/3839*65535
        }
    }

    // 3. CFA 16-bit in SubIFD layout (8x8 JPEG preview in IFD0, 32x24 CFA in SubIFD0) + Orientation 6
    // Uses TIFF_LONG (4) for SubIFDs; also checks whether tiff_pipe vs direct avcodec succeeds and handles Orientation.
    {
        SynthDng::Spec s;
        s.subIfdLayout = true;
        s.subIfdType = 4;
        s.width = 32;
        s.height = 24;
        s.bitsPerSample = 16;
        s.orientation = 6;
        s.blackLevel = {512.0};
        s.whiteLevel = {65535};
        s.samples = makeCfaSamples(512, 16384, 32768, 65535, 32, 24);
        const QString p = dir + "/contract_subifd_cfa16.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded viaPipe = decodeWithFfmpeg(p);
        printContract("SubIFD(LONG) CFA 16-bit + Orient=6 via tiff_pipe", viaPipe);
        const FfmpegDecoded direct = decodeDirectAvcodec(p);
        printContract("SubIFD(LONG) CFA 16-bit + Orient=6 direct avcodec", direct);
        CHECK(viaPipe.ok && direct.ok);
        // FFmpeg descends into the 32x24 SubIFD0 RAW (skipping IFD0's 8x8 JPEG) and does NOT rotate the pixels
        CHECK_EQ(direct.width, 32);
        CHECK_EQ(direct.height, 24);
        CHECK_EQ(direct.pixFmt, QString("bayer_rggb16le"));
        if (CHECK(direct.topRowU16.size() >= 2 && direct.row1U16.size() >= 2)) {
            CHECK_EQ(int(direct.topRowU16[0]), 0);
            CHECK_EQ(int(direct.topRowU16[1]), 15997);
            CHECK_EQ(int(direct.row1U16[0]), 32510);
            CHECK_EQ(int(direct.row1U16[1]), 65535);
        }
    }

    // 4. LinearRaw 16-bit 3-sample (phone ProRAW / Expert RAW style) with BlackLevel=1024, WhiteLevel=60000
    // Observed FFmpeg 7.1 contract: outputs rgb48le, ALREADY applies BlackLevel & WhiteLevel to [0, 65535].
    {
        SynthDng::Spec s;
        s.linearRaw = true;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 16;
        s.blackLevel = {1024.0};
        s.whiteLevel = {60000};
        s.samples.resize(16 * 16 * 3);
        for (size_t i = 0; i < 16 * 16; ++i) {
            s.samples[i * 3 + 0] = 1024;
            s.samples[i * 3 + 1] = 20000;
            s.samples[i * 3 + 2] = 60000;
        }
        const QString p = dir + "/contract_linear16.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeWithFfmpeg(p);
        printContract("LinearRaw 16-bit 3spp (in: R=1024 G=20000 B=60000, BL=1024 WL=60000)", d);
        CHECK(d.ok);
        CHECK_EQ(d.width, 16);
        CHECK_EQ(d.height, 16);
        CHECK_EQ(d.pixFmt, QString("rgb48le"));
        if (CHECK(d.topRowU16.size() >= 3)) {
            CHECK_EQ(int(d.topRowU16[0]), 0);     // (1024-1024)/58976*65535
            CHECK_EQ(int(d.topRowU16[1]), 21086); // (20000-1024)/58976*65535 = 21086.44
            CHECK_EQ(int(d.topRowU16[2]), 65535); // (60000-1024)/58976*65535
        }
    }

    // 5. CFA 16-bit 2x2 per-phase BlackLevel + CFA 12-bit without BL/WL + known FFmpeg 7.1 limits
    {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 16;
        s.blackLevel = {100.0, 200.0, 300.0, 400.0};
        s.whiteLevel = {65535};
        s.samples = makeCfaSamples(1000, 1000, 1000, 1000, 16, 16);
        const QString p = dir + "/contract_cfa16_bl2x2.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeDirectAvcodec(p);
        printContract("CFA 16-bit 2x2 BL={100,200,300,400} (in: all 1000)", d);
        CHECK(d.ok);
        if (CHECK(d.topRowU16.size() >= 2 && d.row1U16.size() >= 2)) {
            CHECK_EQ(int(d.topRowU16[0]), 901);
            CHECK_EQ(int(d.topRowU16[1]), 802);
            CHECK_EQ(int(d.row1U16[0]), 703);
            CHECK_EQ(int(d.row1U16[1]), 604);
        }
    }
    {
        SynthDng::Spec s;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 12;
        s.samples = makeCfaSamples(0, 1024, 2048, 4095, 16, 16);
        const QString p = dir + "/contract_cfa12_nolevels.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeDirectAvcodec(p);
        printContract("CFA 12-bit NO BL/WL (in: 0, 1024, 2048, 4095)", d);
        CHECK(d.ok);
        if (CHECK(d.topRowU16.size() >= 2 && d.row1U16.size() >= 2)) {
            CHECK_EQ(int(d.topRowU16[0]), 0);
            CHECK_EQ(int(d.topRowU16[1]), 16388); // 1024 * 65535 / 4095
            CHECK_EQ(int(d.row1U16[0]), 32776);   // 2048 * 65535 / 4095
            CHECK_EQ(int(d.row1U16[1]), 65535);
        }
    }
    {
        // Known FFmpeg 7.1 limitation: uncompressed tiled DNG is not implemented in libavcodec/tiff.c
        SynthDng::Spec s;
        s.tiled = true;
        s.tileWidth = 16;
        s.tileLength = 16;
        s.width = 32;
        s.height = 16;
        s.bitsPerSample = 16;
        s.samples = makeCfaSamples(1024, 10000, 30000, 60000, 32, 16);
        const QString p = dir + "/contract_cfa16_tiled.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeDirectAvcodec(p);
        printContract("CFA 16-bit tiled (FFmpeg 7.1 limit)", d);
        CHECK(!d.ok);
    }
    {
        // Known FFmpeg 7.1 limitation: uncompressed 12-bit 3-sample LinearRaw (bpp=36) is unsupported in tiff.c
        SynthDng::Spec s;
        s.linearRaw = true;
        s.width = 16;
        s.height = 16;
        s.bitsPerSample = 12;
        s.samples.assign(16 * 16 * 3, 2048);
        const QString p = dir + "/contract_linear12.dng";
        CHECK(SynthDng::writeFile(p, s));
        const FfmpegDecoded d = decodeDirectAvcodec(p);
        printContract("LinearRaw 12-bit 3spp (FFmpeg 7.1 limit)", d);
        CHECK(!d.ok);
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("dng_meta");

    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString dir = tmp.path();

    testIsDng(dir);
    testAllFieldsBothEndian(dir);
    testLinearRawTiledAndCfaVariants(dir);
    testPreviewOrientations(dir);
    testHostileInputs(dir);
    testRepeatedTags();
    testFfmpegTiffContract(dir);

    return Check::result();
}
