// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/DngMeta.h"

#include <QBuffer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QSet>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace DngMeta {

namespace {

// Safety limits against hostile or corrupted TIFF/DNG structures
constexpr int kMaxIfds = 64;
constexpr int kMaxSubIfdDepth = 8;
constexpr int kMaxEntriesPerIfd = 1024;
constexpr int kMaxSubIfdsPerTag = 16;
constexpr uint32_t kMaxChunkEntries = 65536;
constexpr uint64_t kMaxTagPayloadBytes = 256ull * 1024;
constexpr uint64_t kMaxPreviewBytes = 128ull * 1024 * 1024;

// TIFF / DNG tag identifiers
constexpr uint16_t kTagNewSubfileType = 0x00FE;
constexpr uint16_t kTagImageWidth = 0x0100;
constexpr uint16_t kTagImageLength = 0x0101;
constexpr uint16_t kTagBitsPerSample = 0x0102;
constexpr uint16_t kTagCompression = 0x0103;
constexpr uint16_t kTagPhotometric = 0x0106;
constexpr uint16_t kTagStripOffsets = 0x0111;
constexpr uint16_t kTagOrientation = 0x0112;
constexpr uint16_t kTagSamplesPerPixel = 0x0115;
constexpr uint16_t kTagRowsPerStrip = 0x0116;
constexpr uint16_t kTagStripByteCounts = 0x0117;
constexpr uint16_t kTagPlanarConfiguration = 0x011C;
constexpr uint16_t kTagTileWidth = 0x0142;
constexpr uint16_t kTagTileLength = 0x0143;
constexpr uint16_t kTagTileOffsets = 0x0144;
constexpr uint16_t kTagTileByteCounts = 0x0145;
constexpr uint16_t kTagSubIfds = 0x014A;
constexpr uint16_t kTagJpegInterchangeFormat = 0x0201;
constexpr uint16_t kTagJpegInterchangeFormatLength = 0x0202;
constexpr uint16_t kTagCfaRepeatPatternDim = 0x828D;
constexpr uint16_t kTagCfaPattern = 0x828E;
constexpr uint16_t kTagDngVersion = 0xC612;
constexpr uint16_t kTagLinearizationTable = 0xC618;
constexpr uint16_t kTagBlackLevelRepeatDim = 0xC619;
constexpr uint16_t kTagBlackLevel = 0xC61A;
constexpr uint16_t kTagWhiteLevel = 0xC61D;
constexpr uint16_t kTagDefaultCropOrigin = 0xC61F;
constexpr uint16_t kTagDefaultCropSize = 0xC620;
constexpr uint16_t kTagColorMatrix1 = 0xC621;
constexpr uint16_t kTagColorMatrix2 = 0xC622;
constexpr uint16_t kTagAnalogBalance = 0xC627;
constexpr uint16_t kTagAsShotNeutral = 0xC628;
constexpr uint16_t kTagAsShotWhiteXY = 0xC629;
constexpr uint16_t kTagBaselineExposure = 0xC62A;
constexpr uint16_t kTagCalibrationIlluminant1 = 0xC65A;
constexpr uint16_t kTagCalibrationIlluminant2 = 0xC65B;
constexpr uint16_t kTagActiveArea = 0xC68D;
constexpr uint16_t kTagForwardMatrix1 = 0xC714;
constexpr uint16_t kTagForwardMatrix2 = 0xC715;

// TIFF field types
constexpr uint16_t kTypeByte = 1;
constexpr uint16_t kTypeAscii = 2;
constexpr uint16_t kTypeShort = 3;
constexpr uint16_t kTypeLong = 4;
constexpr uint16_t kTypeRational = 5;
constexpr uint16_t kTypeSByte = 6;
constexpr uint16_t kTypeUndefined = 7;
constexpr uint16_t kTypeSShort = 8;
constexpr uint16_t kTypeSLong = 9;
constexpr uint16_t kTypeSRational = 10;
constexpr uint16_t kTypeFloat = 11;
constexpr uint16_t kTypeDouble = 12;
constexpr uint16_t kTypeIfd = 13;

uint32_t typeSize(uint16_t type)
{
    switch (type) {
    case kTypeByte:
    case kTypeAscii:
    case kTypeSByte:
    case kTypeUndefined: return 1;
    case kTypeShort:
    case kTypeSShort: return 2;
    case kTypeLong:
    case kTypeSLong:
    case kTypeFloat:
    case kTypeIfd: return 4;
    case kTypeRational:
    case kTypeSRational:
    case kTypeDouble: return 8;
    default: return 0;
    }
}

uint16_t readU16(const uint8_t* p, bool be)
{
    return be ? uint16_t((uint16_t(p[0]) << 8) | p[1]) : uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t readU32(const uint8_t* p, bool be)
{
    return be ? (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3])
              : uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint64_t readU64(const uint8_t* p, bool be)
{
    return be ? (uint64_t(readU32(p, true)) << 32) | readU32(p + 4, true)
              : uint64_t(readU32(p, false)) | (uint64_t(readU32(p + 4, false)) << 32);
}

// Random-access byte source: either an open QFile (seek/read, never loads the whole file) or a memory buffer
struct Source {
    QFile* file = nullptr;
    const uint8_t* mem = nullptr;
    uint64_t size = 0;

    bool readAt(uint64_t offset, uint64_t len, uint8_t* dst) const
    {
        if (len == 0) return true;
        if (offset > size || len > size - offset) return false;
        if (mem) {
            std::memcpy(dst, mem + offset, size_t(len));
            return true;
        }
        if (!file || offset > uint64_t(std::numeric_limits<qint64>::max())
            || len > uint64_t(std::numeric_limits<qint64>::max()))
            return false;
        if (!file->seek(qint64(offset))) return false;
        uint64_t got = 0;
        while (got < len) {
            const qint64 n = file->read(reinterpret_cast<char*>(dst + got), qint64(len - got));
            if (n <= 0) return false;
            got += uint64_t(n);
        }
        return true;
    }
};

struct RawEntry {
    uint16_t tag = 0;
    uint16_t type = 0;
    uint32_t count = 0;
    uint8_t inlineBytes[4] = {};
};

// Reads up to `maxCount` elements of `e` into `bytes` (returns element count read, 0 on error/bounds failure)
uint32_t readEntryPayload(const Source& src, bool be, const RawEntry& e, uint32_t maxCount, std::vector<uint8_t>& out)
{
    out.clear();
    const uint32_t elemSize = typeSize(e.type);
    if (elemSize == 0 || e.count == 0) return 0;
    const uint64_t fullBytes = uint64_t(e.count) * elemSize;
    const uint32_t take = std::min(e.count, maxCount);
    const uint64_t takeBytes = uint64_t(take) * elemSize;
    if (takeBytes > kMaxTagPayloadBytes) return 0;
    if (fullBytes <= 4) {
        // Inline values sit left-aligned in the 4-byte value/offset field in both byte orders
        out.assign(e.inlineBytes, e.inlineBytes + takeBytes);
        return take;
    }
    const uint64_t off = readU32(e.inlineBytes, be);
    if (off > src.size || fullBytes > src.size - off) return 0; // whole tag payload must lie inside the file
    out.resize(size_t(takeBytes));
    if (!src.readAt(off, takeBytes, out.data())) {
        out.clear();
        return 0;
    }
    return take;
}

bool decodeDouble(const uint8_t* p, uint16_t type, bool be, double& out)
{
    switch (type) {
    case kTypeByte: out = double(p[0]); return true;
    case kTypeSByte: out = double(int8_t(p[0])); return true;
    case kTypeShort: out = double(readU16(p, be)); return true;
    case kTypeSShort: out = double(int16_t(readU16(p, be))); return true;
    case kTypeLong:
    case kTypeIfd: out = double(readU32(p, be)); return true;
    case kTypeSLong: out = double(int32_t(readU32(p, be))); return true;
    case kTypeRational: {
        const uint32_t num = readU32(p, be);
        const uint32_t den = readU32(p + 4, be);
        if (den == 0) return false;
        out = double(num) / double(den);
        return std::isfinite(out);
    }
    case kTypeSRational: {
        const int32_t num = int32_t(readU32(p, be));
        const int32_t den = int32_t(readU32(p + 4, be));
        if (den == 0) return false;
        out = double(num) / double(den);
        return std::isfinite(out);
    }
    case kTypeFloat: {
        const uint32_t bits = readU32(p, be);
        float v = 0;
        std::memcpy(&v, &bits, sizeof v);
        out = double(v);
        return std::isfinite(out);
    }
    case kTypeDouble: {
        const uint64_t bits = readU64(p, be);
        double v = 0;
        std::memcpy(&v, &bits, sizeof v);
        out = v;
        return std::isfinite(out);
    }
    default: return false;
    }
}

uint32_t readDoubles(const Source& src, bool be, const RawEntry& e, uint32_t maxCount, double* dst)
{
    std::vector<uint8_t> buf;
    const uint32_t n = readEntryPayload(src, be, e, maxCount, buf);
    const uint32_t step = typeSize(e.type);
    if (n == 0 || step == 0) return 0;
    for (uint32_t i = 0; i < n; ++i)
        if (!decodeDouble(buf.data() + size_t(i) * step, e.type, be, dst[i])) return 0;
    return n;
}

uint32_t readUint32s(const Source& src, bool be, const RawEntry& e, uint32_t maxCount, std::vector<uint32_t>& dst)
{
    dst.clear();
    if (e.type != kTypeByte && e.type != kTypeShort && e.type != kTypeLong && e.type != kTypeIfd) return 0;
    std::vector<uint8_t> buf;
    const uint32_t n = readEntryPayload(src, be, e, maxCount, buf);
    if (n == 0) return 0;
    dst.resize(n);
    const uint32_t step = typeSize(e.type);
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* p = buf.data() + size_t(i) * step;
        dst[i] = step == 1 ? uint32_t(p[0]) : step == 2 ? uint32_t(readU16(p, be)) : readU32(p, be);
    }
    return n;
}

bool readHeader(const Source& src, bool& bigEndian, uint32_t& ifd0Offset)
{
    uint8_t hdr[8] = {};
    if (!src.readAt(0, 8, hdr)) return false;
    if (hdr[0] == 'I' && hdr[1] == 'I') bigEndian = false;
    else if (hdr[0] == 'M' && hdr[1] == 'M') bigEndian = true;
    else return false;
    if (readU16(hdr + 2, bigEndian) != 42) return false;
    ifd0Offset = readU32(hdr + 4, bigEndian);
    return ifd0Offset >= 8 && uint64_t(ifd0Offset) + 2 <= src.size;
}

// Reads the directory entries and next-IFD pointer of one IFD (capped by file size and kMaxEntriesPerIfd)
bool readIfdEntries(const Source& src, bool be, uint64_t offset, std::vector<RawEntry>& entries, uint32_t& nextIfd)
{
    entries.clear();
    nextIfd = 0;
    if (offset < 8 || offset > src.size || src.size - offset < 2) return false;
    uint8_t cntBytes[2] = {};
    if (!src.readAt(offset, 2, cntBytes)) return false;
    const uint32_t declared = readU16(cntBytes, be);
    const uint64_t avail = src.size - (offset + 2);
    const uint32_t maxPossible = uint32_t(std::min<uint64_t>(avail / 12, kMaxEntriesPerIfd));
    const uint32_t count = std::min(declared, maxPossible);
    if (count > 0) {
        std::vector<uint8_t> raw(size_t(count) * 12);
        if (!src.readAt(offset + 2, raw.size(), raw.data())) return false;
        entries.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* p = raw.data() + size_t(i) * 12;
            entries[i].tag = readU16(p, be);
            entries[i].type = readU16(p + 2, be);
            entries[i].count = readU32(p + 4, be);
            std::memcpy(entries[i].inlineBytes, p + 8, 4);
        }
    }
    // Only follow the next-IFD pointer when the full declared entry table fits inside the file
    const uint64_t nextPos = offset + 2 + uint64_t(declared) * 12;
    if (declared <= kMaxEntriesPerIfd && nextPos <= src.size && src.size - nextPos >= 4) {
        uint8_t nextBytes[4] = {};
        if (src.readAt(nextPos, 4, nextBytes)) nextIfd = readU32(nextBytes, be);
    }
    return true;
}

CfaPattern classifyCfa(const std::array<uint16_t, 2>& dim, const std::array<uint8_t, 4>& pat, bool present)
{
    if (!present) return CfaPattern::None;
    if (dim[0] != 2 || dim[1] != 2) return CfaPattern::Other;
    if (pat == std::array<uint8_t, 4>{0, 1, 1, 2}) return CfaPattern::Rggb;
    if (pat == std::array<uint8_t, 4>{2, 1, 1, 0}) return CfaPattern::Bggr;
    if (pat == std::array<uint8_t, 4>{1, 0, 2, 1}) return CfaPattern::Grbg;
    if (pat == std::array<uint8_t, 4>{1, 2, 0, 1}) return CfaPattern::Gbrg;
    return CfaPattern::Other;
}

// Per-IFD raw calibration tags so we can prefer the selected raw IFD and fall back to IFD0
struct IfdDngTags {
    bool hasDngVersion = false;
    std::array<uint8_t, 4> dngVersion{};

    bool hasCfaDim = false;
    std::array<uint16_t, 2> cfaDim{};
    bool hasCfaPattern = false;
    std::array<uint8_t, 4> cfaBytes{};

    bool hasBlackRepeat = false;
    std::array<uint16_t, 2> blackRepeat{1, 1};
    int blackCount = 0;
    std::array<double, 4> black{};
    int whiteCount = 0;
    std::array<double, 4> white{};
    bool hasLinTable = false;

    bool hasAsShotNeutral = false;
    std::array<double, 3> asShotNeutral{1.0, 1.0, 1.0};
    bool hasAsShotWhiteXY = false;
    std::array<double, 2> asShotWhiteXY{};
    bool hasAnalogBalance = false;
    std::array<double, 3> analogBalance{1.0, 1.0, 1.0};
    bool hasColorMatrix1 = false;
    std::array<double, 9> colorMatrix1{};
    bool hasColorMatrix2 = false;
    std::array<double, 9> colorMatrix2{};
    bool hasForwardMatrix1 = false;
    std::array<double, 9> forwardMatrix1{};
    bool hasForwardMatrix2 = false;
    std::array<double, 9> forwardMatrix2{};
    uint16_t illum1 = 0;
    uint16_t illum2 = 0;
    bool hasBaselineExposure = false;
    double baselineExposure = 0.0;

    bool hasCropOrigin = false;
    std::array<double, 2> cropOrigin{};
    bool hasCropSize = false;
    std::array<double, 2> cropSize{};
    bool hasActiveArea = false;
    std::array<uint32_t, 4> activeArea{};
};

void parseOneIfd(const Source& src, bool be, uint64_t offset, bool isSubIfd, int depth, QSet<uint64_t>& visited,
                 QVector<Ifd>& ifds, QVector<IfdDngTags>& tagsPerIfd)
{
    if (depth > kMaxSubIfdDepth || ifds.size() >= kMaxIfds) return;
    if (offset < 8 || offset >= src.size || visited.contains(offset)) return;
    visited.insert(offset);

    std::vector<RawEntry> entries;
    uint32_t nextIfd = 0;
    if (!readIfdEntries(src, be, offset, entries, nextIfd)) return;

    Ifd ifd;
    ifd.offset = offset;
    ifd.isSubIfd = isSubIfd;
    IfdDngTags dt;

    std::vector<uint32_t> stripOffsets, stripCounts, tileOffsets, tileCounts, subIfdOffsets;
    uint64_t jpegInterchangeOff = 0, jpegInterchangeLen = 0;

    QSet<uint16_t> seen;
    for (const RawEntry& e : entries) {
        // TIFF allows a tag once per IFD. A hostile file repeats one with a big table to keep us reading for minutes
        if (seen.contains(e.tag)) continue;
        seen.insert(e.tag);
        std::vector<uint32_t> u32;
        switch (e.tag) {
        case kTagNewSubfileType:
            if (readUint32s(src, be, e, 1, u32) == 1) {
                ifd.subfileType = u32[0];
                ifd.hasSubfileType = true;
            }
            break;
        case kTagImageWidth:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.width = u32[0];
            break;
        case kTagImageLength:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.height = u32[0];
            break;
        case kTagBitsPerSample:
            if (const uint32_t n = readUint32s(src, be, e, 4, u32); n > 0) {
                ifd.bitsPerSampleCount = int(n);
                for (uint32_t i = 0; i < n; ++i) ifd.bitsPerSample[i] = uint16_t(u32[i]);
            }
            break;
        case kTagCompression:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.compression = uint16_t(u32[0]);
            break;
        case kTagPhotometric:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.photometric = uint16_t(u32[0]);
            break;
        case kTagOrientation:
            if (readUint32s(src, be, e, 1, u32) == 1 && u32[0] >= 1 && u32[0] <= 8)
                ifd.orientation = uint16_t(u32[0]);
            break;
        case kTagSamplesPerPixel:
            if (readUint32s(src, be, e, 1, u32) == 1 && u32[0] > 0 && u32[0] <= 64)
                ifd.samplesPerPixel = uint16_t(u32[0]);
            break;
        case kTagRowsPerStrip:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.rowsPerStrip = u32[0];
            break;
        case kTagStripOffsets:
            readUint32s(src, be, e, kMaxChunkEntries, stripOffsets);
            break;
        case kTagStripByteCounts:
            readUint32s(src, be, e, kMaxChunkEntries, stripCounts);
            break;
        case kTagTileWidth:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.tileWidth = u32[0];
            break;
        case kTagTileLength:
            if (readUint32s(src, be, e, 1, u32) == 1) ifd.tileLength = u32[0];
            break;
        case kTagTileOffsets:
            readUint32s(src, be, e, kMaxChunkEntries, tileOffsets);
            break;
        case kTagTileByteCounts:
            readUint32s(src, be, e, kMaxChunkEntries, tileCounts);
            break;
        case kTagJpegInterchangeFormat:
            if (readUint32s(src, be, e, 1, u32) == 1) jpegInterchangeOff = u32[0];
            break;
        case kTagJpegInterchangeFormatLength:
            if (readUint32s(src, be, e, 1, u32) == 1) jpegInterchangeLen = u32[0];
            break;
        case kTagSubIfds:
            readUint32s(src, be, e, kMaxSubIfdsPerTag, subIfdOffsets);
            break;
        case kTagDngVersion: {
            std::vector<uint8_t> b;
            if (e.type == kTypeByte && e.count == 4 && readEntryPayload(src, be, e, 4, b) == 4) {
                for (int i = 0; i < 4; ++i) dt.dngVersion[size_t(i)] = b[size_t(i)];
                dt.hasDngVersion = true;
            }
            break;
        }
        case kTagCfaRepeatPatternDim:
            if (readUint32s(src, be, e, 2, u32) == 2) {
                dt.cfaDim = {uint16_t(u32[0]), uint16_t(u32[1])};
                dt.hasCfaDim = true;
            }
            break;
        case kTagCfaPattern: {
            std::vector<uint8_t> b;
            if ((e.type == kTypeByte || e.type == kTypeUndefined) && e.count >= 4
                && readEntryPayload(src, be, e, 4, b) == 4) {
                for (int i = 0; i < 4; ++i) dt.cfaBytes[size_t(i)] = b[size_t(i)];
                dt.hasCfaPattern = true;
            }
            break;
        }
        case kTagLinearizationTable:
            // Only validate that the table's payload actually lies within the file
            if (e.count > 0 && typeSize(e.type) > 0) {
                const uint64_t bytes = uint64_t(e.count) * typeSize(e.type);
                if (bytes <= 4) {
                    dt.hasLinTable = true;
                } else {
                    const uint64_t off = readU32(e.inlineBytes, be);
                    if (off <= src.size && bytes <= src.size - off) dt.hasLinTable = true;
                }
            }
            break;
        case kTagBlackLevelRepeatDim:
            if (readUint32s(src, be, e, 2, u32) == 2 && u32[0] > 0 && u32[1] > 0) {
                dt.blackRepeat = {uint16_t(u32[0]), uint16_t(u32[1])};
                dt.hasBlackRepeat = true;
            }
            break;
        case kTagBlackLevel:
            if (const uint32_t n = readDoubles(src, be, e, 4, dt.black.data()); n > 0) dt.blackCount = int(n);
            break;
        case kTagWhiteLevel:
            if (const uint32_t n = readDoubles(src, be, e, 4, dt.white.data()); n > 0) dt.whiteCount = int(n);
            break;
        case kTagAsShotNeutral:
            if (readDoubles(src, be, e, 3, dt.asShotNeutral.data()) == 3) dt.hasAsShotNeutral = true;
            break;
        case kTagAsShotWhiteXY:
            if (readDoubles(src, be, e, 2, dt.asShotWhiteXY.data()) == 2) dt.hasAsShotWhiteXY = true;
            break;
        case kTagAnalogBalance:
            if (readDoubles(src, be, e, 3, dt.analogBalance.data()) == 3) dt.hasAnalogBalance = true;
            break;
        case kTagColorMatrix1:
            if (readDoubles(src, be, e, 9, dt.colorMatrix1.data()) == 9) dt.hasColorMatrix1 = true;
            break;
        case kTagColorMatrix2:
            if (readDoubles(src, be, e, 9, dt.colorMatrix2.data()) == 9) dt.hasColorMatrix2 = true;
            break;
        case kTagForwardMatrix1:
            if (readDoubles(src, be, e, 9, dt.forwardMatrix1.data()) == 9) dt.hasForwardMatrix1 = true;
            break;
        case kTagForwardMatrix2:
            if (readDoubles(src, be, e, 9, dt.forwardMatrix2.data()) == 9) dt.hasForwardMatrix2 = true;
            break;
        case kTagCalibrationIlluminant1:
            if (readUint32s(src, be, e, 1, u32) == 1) dt.illum1 = uint16_t(u32[0]);
            break;
        case kTagCalibrationIlluminant2:
            if (readUint32s(src, be, e, 1, u32) == 1) dt.illum2 = uint16_t(u32[0]);
            break;
        case kTagBaselineExposure:
            if (readDoubles(src, be, e, 1, &dt.baselineExposure) == 1) dt.hasBaselineExposure = true;
            break;
        case kTagDefaultCropOrigin:
            if (readDoubles(src, be, e, 2, dt.cropOrigin.data()) == 2) dt.hasCropOrigin = true;
            break;
        case kTagDefaultCropSize:
            if (readDoubles(src, be, e, 2, dt.cropSize.data()) == 2) dt.hasCropSize = true;
            break;
        case kTagActiveArea:
            if (readUint32s(src, be, e, 4, u32) == 4) {
                for (int i = 0; i < 4; ++i) dt.activeArea[size_t(i)] = u32[size_t(i)];
                dt.hasActiveArea = true;
            }
            break;
        default: break;
        }
    }

    // Summarise strip / tile layout (or old-style JPEG interchange offset/length)
    auto sumBytes = [](const std::vector<uint32_t>& counts) {
        uint64_t total = 0;
        for (uint32_t c : counts) total += c; // bounded by kMaxChunkEntries * UINT32_MAX: cannot overflow uint64_t
        return total;
    };
    if (!tileOffsets.empty() || ifd.tileWidth > 0 || ifd.tileLength > 0) {
        ifd.tiled = true;
        ifd.chunkCount = uint32_t(std::min(tileOffsets.size(), tileCounts.size()));
        if (ifd.chunkCount > 0) {
            ifd.firstChunkOffset = tileOffsets[0];
            ifd.firstChunkLength = tileCounts[0];
            ifd.totalDataBytes = sumBytes(tileCounts);
        }
    } else if (!stripOffsets.empty()) {
        ifd.tiled = false;
        ifd.chunkCount = uint32_t(std::min(stripOffsets.size(), stripCounts.size()));
        if (ifd.chunkCount > 0) {
            ifd.firstChunkOffset = stripOffsets[0];
            ifd.firstChunkLength = stripCounts[0];
            ifd.totalDataBytes = sumBytes(stripCounts);
        }
    } else if (jpegInterchangeOff > 0 && jpegInterchangeLen > 0) {
        ifd.tiled = false;
        ifd.chunkCount = 1;
        ifd.firstChunkOffset = jpegInterchangeOff;
        ifd.firstChunkLength = jpegInterchangeLen;
        ifd.totalDataBytes = jpegInterchangeLen;
    }

    ifds << ifd;
    tagsPerIfd << dt;

    // Descend into SubIFDs first, then follow the sibling IFD chain
    for (uint32_t subOff : subIfdOffsets)
        parseOneIfd(src, be, subOff, true, depth + 1, visited, ifds, tagsPerIfd);
    if (nextIfd >= 8)
        parseOneIfd(src, be, nextIfd, isSubIfd, depth, visited, ifds, tagsPerIfd);
}

bool startsWithJpegSoi(const Source& src, uint64_t offset, uint64_t length)
{
    if (length < 4 || offset > src.size || length > src.size - offset) return false;
    uint8_t magic[2] = {};
    return src.readAt(offset, 2, magic) && magic[0] == 0xFF && magic[1] == 0xD8;
}

std::optional<Info> parseSource(const Source& src)
{
    bool be = false;
    uint32_t ifd0Offset = 0;
    if (!readHeader(src, be, ifd0Offset)) return std::nullopt;

    QSet<uint64_t> visited;
    QVector<Ifd> ifds;
    QVector<IfdDngTags> tagsPerIfd;
    parseOneIfd(src, be, ifd0Offset, false, 0, visited, ifds, tagsPerIfd);
    if (ifds.isEmpty() || !tagsPerIfd[0].hasDngVersion) return std::nullopt;

    Info info;
    info.valid = true;
    info.bigEndian = be;
    info.dngVersion = tagsPerIfd[0].dngVersion;
    info.ifds = std::move(ifds);

    // Pick the primary RAW IFD: full-resolution (NewSubfileType bit 0 == 0) CFA or LinearRaw, largest pixel area wins
    int bestRaw = -1;
    bool bestRawPrimary = false;
    uint64_t bestRawArea = 0;
    for (int i = 0; i < info.ifds.size(); ++i) {
        const Ifd& f = info.ifds[i];
        if (!f.isRaw() || f.width == 0 || f.height == 0) continue;
        const bool primary = !f.hasSubfileType || (f.subfileType & 1u) == 0;
        const uint64_t area = uint64_t(f.width) * uint64_t(f.height);
        if (bestRaw < 0 || (primary && !bestRawPrimary) || (primary == bestRawPrimary && area > bestRawArea)) {
            bestRaw = i;
            bestRawPrimary = primary;
            bestRawArea = area;
        }
    }
    info.rawIfd = bestRaw;

    // Collect embedded single-strip rendered JPEG previews (never raw CFA/LinearRaw streams)
    uint64_t bestPrevArea = 0;
    uint64_t bestPrevLen = 0;
    for (int i = 0; i < info.ifds.size(); ++i) {
        const Ifd& f = info.ifds[i];
        if (f.isRaw() || f.tiled || f.chunkCount != 1 || f.width == 0 || f.height == 0) continue;
        if (f.compression != kCompressionJpeg && f.compression != kCompressionOldJpeg) continue;
        if (f.photometric != kPhotometricYCbCr && f.photometric != kPhotometricRgb) continue;
        if (!startsWithJpegSoi(src, f.firstChunkOffset, f.firstChunkLength)) continue;
        Preview p;
        p.ifdIndex = i;
        p.width = f.width;
        p.height = f.height;
        p.offset = f.firstChunkOffset;
        p.length = f.firstChunkLength;
        p.orientation = f.orientation;
        p.compression = f.compression;
        p.photometric = f.photometric;
        p.subfileType = f.subfileType;
        const uint64_t area = uint64_t(p.width) * uint64_t(p.height);
        const int idx = int(info.previews.size());
        info.previews << p;
        if (info.bestPreviewIndex < 0 || area > bestPrevArea || (area == bestPrevArea && p.length > bestPrevLen)) {
            info.bestPreviewIndex = idx;
            bestPrevArea = area;
            bestPrevLen = p.length;
        }
    }

    // Merge tags: global calibration from IFD0 (fallback raw IFD), image-specific raw tags from raw IFD (fallback IFD0)
    const IfdDngTags& g = tagsPerIfd[0];
    const IfdDngTags& r = info.rawIfd >= 0 ? tagsPerIfd[info.rawIfd] : tagsPerIfd[0];

    auto pickGlobal = [&](auto pred, auto apply) {
        if (pred(g)) apply(g);
        else if (pred(r)) apply(r);
    };
    auto pickRaw = [&](auto pred, auto apply) {
        if (pred(r)) apply(r);
        else if (pred(g)) apply(g);
    };

    pickRaw([](const IfdDngTags& t) { return t.hasCfaDim; }, [&](const IfdDngTags& t) { info.cfaDim = t.cfaDim; });
    bool hasCfaPat = false;
    pickRaw([](const IfdDngTags& t) { return t.hasCfaPattern; }, [&](const IfdDngTags& t) {
        info.cfaBytes = t.cfaBytes;
        hasCfaPat = true;
    });
    info.cfaPattern = classifyCfa(info.cfaDim, info.cfaBytes, hasCfaPat);

    pickRaw([](const IfdDngTags& t) { return t.hasBlackRepeat; },
            [&](const IfdDngTags& t) { info.blackLevelRepeatDim = t.blackRepeat; });
    pickRaw([](const IfdDngTags& t) { return t.blackCount > 0; }, [&](const IfdDngTags& t) {
        info.blackLevel = t.black;
        info.blackLevelCount = t.blackCount;
    });
    pickRaw([](const IfdDngTags& t) { return t.whiteCount > 0; }, [&](const IfdDngTags& t) {
        info.whiteLevel = t.white;
        info.whiteLevelCount = t.whiteCount;
    });
    info.hasLinearizationTable = r.hasLinTable || g.hasLinTable;

    pickRaw([](const IfdDngTags& t) { return t.hasCropOrigin && t.hasCropSize; }, [&](const IfdDngTags& t) {
        info.defaultCropOrigin = t.cropOrigin;
        info.defaultCropSize = t.cropSize;
        info.hasDefaultCrop = true;
    });
    pickRaw([](const IfdDngTags& t) { return t.hasActiveArea; }, [&](const IfdDngTags& t) {
        info.activeArea = t.activeArea;
        info.hasActiveArea = true;
    });

    pickGlobal([](const IfdDngTags& t) { return t.hasAsShotNeutral; }, [&](const IfdDngTags& t) {
        info.asShotNeutral = t.asShotNeutral;
        info.hasAsShotNeutral = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasAsShotWhiteXY; }, [&](const IfdDngTags& t) {
        info.asShotWhiteXY = t.asShotWhiteXY;
        info.hasAsShotWhiteXY = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasAnalogBalance; }, [&](const IfdDngTags& t) {
        info.analogBalance = t.analogBalance;
        info.hasAnalogBalance = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasColorMatrix1; }, [&](const IfdDngTags& t) {
        info.colorMatrix1 = t.colorMatrix1;
        info.hasColorMatrix1 = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasColorMatrix2; }, [&](const IfdDngTags& t) {
        info.colorMatrix2 = t.colorMatrix2;
        info.hasColorMatrix2 = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasForwardMatrix1; }, [&](const IfdDngTags& t) {
        info.forwardMatrix1 = t.forwardMatrix1;
        info.hasForwardMatrix1 = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.hasForwardMatrix2; }, [&](const IfdDngTags& t) {
        info.forwardMatrix2 = t.forwardMatrix2;
        info.hasForwardMatrix2 = true;
    });
    pickGlobal([](const IfdDngTags& t) { return t.illum1 != 0; },
               [&](const IfdDngTags& t) { info.calibrationIlluminant1 = t.illum1; });
    pickGlobal([](const IfdDngTags& t) { return t.illum2 != 0; },
               [&](const IfdDngTags& t) { info.calibrationIlluminant2 = t.illum2; });
    pickGlobal([](const IfdDngTags& t) { return t.hasBaselineExposure; }, [&](const IfdDngTags& t) {
        info.baselineExposure = t.baselineExposure;
        info.hasBaselineExposure = true;
    });

    // DNG spec: IFD0 orientation governs the whole file; fall back to raw IFD if IFD0 omits it
    if (info.ifds[0].orientation >= 1 && info.ifds[0].orientation <= 8)
        info.orientation = info.ifds[0].orientation;
    else if (info.rawIfd >= 0 && info.ifds[info.rawIfd].orientation >= 1 && info.ifds[info.rawIfd].orientation <= 8)
        info.orientation = info.ifds[info.rawIfd].orientation;
    else
        info.orientation = 1;

    return info;
}

QImage previewImageFromSource(const Source& src, const Info& info, const QSize& maxSize)
{
    if (!info.valid || info.previews.isEmpty()) return {};

    // Try previews from largest pixel area down, so a damaged full-size preview can still fall back to a smaller one
    QVector<int> order(info.previews.size());
    for (int i = 0; i < info.previews.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        const Preview& pa = info.previews[a];
        const Preview& pb = info.previews[b];
        const uint64_t aa = uint64_t(pa.width) * pa.height;
        const uint64_t ab = uint64_t(pb.width) * pb.height;
        return aa != ab ? aa > ab : pa.length > pb.length;
    });

    for (int idx : order) {
        const Preview& prev = info.previews[idx];
        if (prev.length == 0 || prev.length > kMaxPreviewBytes) continue;
        QByteArray jpeg(qsizetype(prev.length), Qt::Uninitialized);
        if (!src.readAt(prev.offset, prev.length, reinterpret_cast<uint8_t*>(jpeg.data()))) continue;

        QBuffer buf(&jpeg);
        if (!buf.open(QIODevice::ReadOnly)) continue;
        QImageReader reader(&buf, "jpeg");
        // Apply the DNG's own orientation tag below rather than any EXIF inside the embedded JPEG (no double rotation)
        reader.setAutoTransform(false);
        const uint16_t orient = prev.orientation >= 1 && prev.orientation <= 8 ? prev.orientation : info.orientation;
        if (maxSize.isValid() && !maxSize.isEmpty()) {
            const QSize stored = reader.size();
            if (stored.isValid() && !stored.isEmpty()) {
                const bool swapped = orient >= 5 && orient <= 8;
                const QSize upright = swapped ? stored.transposed() : stored;
                if (upright.width() > maxSize.width() || upright.height() > maxSize.height()) {
                    const QSize fit = upright.scaled(maxSize, Qt::KeepAspectRatio).expandedTo({1, 1});
                    reader.setScaledSize(swapped ? fit.transposed() : fit);
                }
            }
        }
        const QImage decoded = reader.read();
        if (decoded.isNull()) continue;
        return applyOrientation(decoded, orient);
    }
    return {};
}

bool readRawLayoutFromSource(const Source& src, const Info& info, RawLayout& out)
{
    out = {};
    const Ifd* raw = info.raw();
    if (!info.valid || !raw || raw->offset < 8 || raw->offset >= src.size) return false;

    std::vector<RawEntry> entries;
    uint32_t nextIfd = 0;
    if (!readIfdEntries(src, info.bigEndian, raw->offset, entries, nextIfd)) return false;

    std::vector<uint32_t> stripOff, stripLen, tileOff, tileLen, linU32;
    QSet<uint16_t> seen;
    for (const RawEntry& e : entries) {
        if (seen.contains(e.tag)) continue;
        seen.insert(e.tag);
        std::vector<uint32_t> u32;
        switch (e.tag) {
        case kTagStripOffsets:
            readUint32s(src, info.bigEndian, e, kMaxChunkEntries, stripOff);
            break;
        case kTagStripByteCounts:
            readUint32s(src, info.bigEndian, e, kMaxChunkEntries, stripLen);
            break;
        case kTagTileOffsets:
            readUint32s(src, info.bigEndian, e, kMaxChunkEntries, tileOff);
            break;
        case kTagTileByteCounts:
            readUint32s(src, info.bigEndian, e, kMaxChunkEntries, tileLen);
            break;
        case kTagPlanarConfiguration:
            if (readUint32s(src, info.bigEndian, e, 1, u32) == 1) out.planarConfig = uint16_t(u32[0]);
            break;
        case kTagLinearizationTable:
            readUint32s(src, info.bigEndian, e, kMaxChunkEntries, linU32);
            break;
        default: break;
        }
    }

    if (raw->tiled) {
        out.chunkOffsets = std::move(tileOff);
        out.chunkByteCounts = std::move(tileLen);
    } else {
        out.chunkOffsets = std::move(stripOff);
        out.chunkByteCounts = std::move(stripLen);
    }

    if (linU32.empty() && info.hasLinearizationTable && !info.ifds.isEmpty() && info.rawIfd != 0) {
        std::vector<RawEntry> ifd0Entries;
        uint32_t dummy = 0;
        if (readIfdEntries(src, info.bigEndian, info.ifds[0].offset, ifd0Entries, dummy)) {
            for (const RawEntry& e : ifd0Entries) {
                if (e.tag == kTagLinearizationTable) {
                    readUint32s(src, info.bigEndian, e, kMaxChunkEntries, linU32);
                    break;
                }
            }
        }
    }
    if (!linU32.empty()) {
        out.linearizationTable.resize(linU32.size());
        for (size_t i = 0; i < linU32.size(); ++i)
            out.linearizationTable[i] = uint16_t(std::min<uint32_t>(linU32[i], 65535u));
    }
    return !out.chunkOffsets.empty() && out.chunkOffsets.size() == out.chunkByteCounts.size();
}

} // namespace

QSize Info::displaySize() const
{
    constexpr uint32_t kMaxDim = 1000000;
    QSize s;
    if (hasDefaultCrop && defaultCropSize[0] >= 1.0 && defaultCropSize[1] >= 1.0
        && defaultCropSize[0] <= double(kMaxDim) && defaultCropSize[1] <= double(kMaxDim)) {
        s = QSize(int(std::lround(defaultCropSize[0])), int(std::lround(defaultCropSize[1])));
    } else if (const Ifd* r = raw(); r && r->width > 0 && r->height > 0 && r->width <= kMaxDim && r->height <= kMaxDim) {
        s = QSize(int(r->width), int(r->height));
    } else if (const Preview* p = bestPreview(); p && p->width > 0 && p->height > 0 && p->width <= kMaxDim && p->height <= kMaxDim) {
        s = QSize(int(p->width), int(p->height));
    }
    if (s.isValid() && orientation >= 5 && orientation <= 8) s.transpose();
    return s;
}

bool isDng(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.size() < 14) return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const Source src{&f, nullptr, uint64_t(f.size())};
    bool be = false;
    uint32_t ifd0Offset = 0;
    if (!readHeader(src, be, ifd0Offset)) return false;
    std::vector<RawEntry> entries;
    uint32_t nextIfd = 0;
    if (!readIfdEntries(src, be, ifd0Offset, entries, nextIfd)) return false;
    for (const RawEntry& e : entries)
        if (e.tag == kTagDngVersion && e.type == kTypeByte && e.count == 4) return true;
    return false;
}

std::optional<Info> read(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.size() < 14) return std::nullopt;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const Source src{&f, nullptr, uint64_t(f.size())};
    return parseSource(src);
}

std::optional<Info> readFromMemory(const QByteArray& data)
{
    if (data.size() < 14) return std::nullopt;
    const Source src{nullptr, reinterpret_cast<const uint8_t*>(data.constData()), uint64_t(data.size())};
    return parseSource(src);
}

QImage applyOrientation(const QImage& img, uint16_t orientation)
{
    if (img.isNull()) return {};
    switch (orientation) {
    case 2: return img.transformed(QTransform(-1, 0, 0, 1, 0, 0), Qt::FastTransformation);
    case 3: return img.transformed(QTransform().rotate(180), Qt::FastTransformation);
    case 4: return img.transformed(QTransform(1, 0, 0, -1, 0, 0), Qt::FastTransformation);
    case 5: return img.transformed(QTransform(0, 1, 1, 0, 0, 0), Qt::FastTransformation);
    case 6: return img.transformed(QTransform().rotate(90), Qt::FastTransformation);
    case 7: return img.transformed(QTransform(0, -1, -1, 0, 0, 0), Qt::FastTransformation);
    case 8: return img.transformed(QTransform().rotate(270), Qt::FastTransformation);
    default: return img;
    }
}

QImage previewImage(const QString& path, const QSize& maxSize)
{
    const std::optional<Info> info = read(path);
    return info ? previewImage(path, *info, maxSize) : QImage{};
}

QImage previewImage(const QString& path, const Info& info, const QSize& maxSize)
{
    if (!info.valid || info.previews.isEmpty()) return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const Source src{&f, nullptr, uint64_t(f.size())};
    return previewImageFromSource(src, info, maxSize);
}

QImage previewImageFromMemory(const QByteArray& data, const Info& info, const QSize& maxSize)
{
    if (!info.valid || info.previews.isEmpty() || data.isEmpty()) return {};
    const Source src{nullptr, reinterpret_cast<const uint8_t*>(data.constData()), uint64_t(data.size())};
    return previewImageFromSource(src, info, maxSize);
}

bool readRawLayout(const QString& path, const Info& info, RawLayout& out)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.size() < 14) return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const Source src{&f, nullptr, uint64_t(f.size())};
    return readRawLayoutFromSource(src, info, out);
}

bool readRawLayoutFromMemory(const QByteArray& data, const Info& info, RawLayout& out)
{
    if (data.size() < 14) return false;
    const Source src{nullptr, reinterpret_cast<const uint8_t*>(data.constData()), uint64_t(data.size())};
    return readRawLayoutFromSource(src, info, out);
}

} // namespace DngMeta
