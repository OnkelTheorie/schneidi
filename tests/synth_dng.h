// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Self-contained synthetic TIFF/DNG writer for unit tests (no external fixtures required).
// Supports CFA (32803) and LinearRaw (34892, 3 samples/pixel), 12-bit packed and 16-bit uncompressed,
// little-endian (II) and big-endian (MM), flat IFD0 or SubIFD layout, optional embedded JPEG previews,
// and all calibration/crop/orientation tags exercised by DngMeta and RawDevelop.

#include <QBuffer>
#include <QByteArray>
#include <QFile>
#include <QImage>
#include <QString>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace SynthDng {

struct PreviewSpec {
    QImage image;               // rendered preview encoded to JPEG
    uint32_t subfileType = 1;   // 1 = reduced-res preview, 0x10001 = alternate preview
    uint16_t orientation = 0;   // 0 = omit tag on preview IFD (inherit IFD0)
    int quality = 95;
};

// How a lossless JPEG (SOF3) chunk is written. Cameras lay the samples of a strip/tile out as one continuous stream
// whose JPEG width/components need not match the TIFF's (CFA: mostly half width x 2 components; Mavic 3: 2 rows per line)
struct LosslessSpec {
    int predictor = 1;       // 1..7
    int restartInterval = 0; // MCUs between RSTn markers, 0 = none
    int components = 0;      // 0 = samples per pixel
    int width = 0;           // samples per line and component, 0 = the chunk's own width
};

// Minimal SOF3 encoder: one fixed Huffman table (all 17 categories as 5-bit codes), point transform 0
inline QByteArray encodeLosslessJpeg(const uint16_t* s, int w, int h, int nc, int precision, int predictor = 1,
                                     int restartInterval = 0)
{
    QByteArray o;
    auto u8 = [&](int v) { o.append(char(v & 0xFF)); };
    auto u16 = [&](int v) { u8(v >> 8); u8(v); };
    u16(0xFFD8);
    u16(0xFFC4); u16(2 + 17 + 17); u8(0);
    for (int len = 1; len <= 16; ++len) u8(len == 5 ? 17 : 0);
    for (int v = 0; v <= 16; ++v) u8(v);
    u16(0xFFC3); u16(8 + 3 * nc); u8(precision); u16(h); u16(w); u8(nc);
    for (int c = 0; c < nc; ++c) { u8(c + 1); u8(0x11); u8(0); }
    if (restartInterval) { u16(0xFFDD); u16(4); u16(restartInterval); }
    u16(0xFFDA); u16(6 + 2 * nc); u8(nc);
    for (int c = 0; c < nc; ++c) { u8(c + 1); u8(0); }
    u8(predictor); u8(0); u8(0);

    uint32_t acc = 0;
    int bits = 0;
    auto put = [&](uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) {
            acc = acc << 1 | ((v >> i) & 1u);
            if (++bits == 8) {
                u8(int(acc));
                if ((acc & 0xFF) == 0xFF) u8(0);
                acc = 0;
                bits = 0;
            }
        }
    };
    auto flush = [&] { while (bits) put(1, 1); };
    const size_t line = size_t(w) * size_t(nc);
    int left = restartInterval, rst = 0, fromX = 0;
    bool first = true;
    for (int y = 0; y < h; ++y, first = false) {
        fromX = 0;
        for (int x = 0; x < w; ++x) {
            if (restartInterval && left == 0) {
                flush();
                u16(0xFFD0 + (rst++ & 7));
                left = restartInterval;
                first = true;
                fromX = x;
            }
            for (int c = 0; c < nc; ++c) {
                const uint16_t* p = s + size_t(y) * line + size_t(x) * size_t(nc) + size_t(c);
                int pred;
                if (first) pred = x == fromX ? 1 << (precision - 1) : p[-nc];
                else if (x == 0) pred = *(p - line);
                else {
                    const int a = p[-nc], b = *(p - line), d = *(p - line - nc);
                    const int all[8] = {0, a, b, d, a + b - d, a + ((b - d) >> 1), b + ((a - d) >> 1), (a + b) >> 1};
                    pred = all[predictor];
                }
                const int diff = int16_t(uint16_t(*p - pred)); // modulo 2^16
                int cat = 0;
                while (cat < 16 && (std::abs(diff) >> cat)) ++cat;
                put(uint32_t(cat), 5);
                if (cat && cat < 16) put(uint32_t(diff < 0 ? diff + (1 << cat) - 1 : diff), cat);
            }
            --left;
        }
    }
    flush();
    u16(0xFFD9);
    return o;
}

struct Spec {
    LosslessSpec lossless; // used with compression 7
    bool bigEndian = false;
    bool subIfdLayout = false;  // true: IFD0 holds preview + global tags + SubIFDs -> Raw SubIFD
    uint16_t subIfdType = 4;    // 4 = TIFF LONG (accepted by FFmpeg tiff.c), 13 = TIFF IFD (Adobe TN1)
    bool linearRaw = false;     // false: Photometric 32803 (CFA, 1 spp); true: 34892 (LinearRaw, 3 spp)
    bool tiled = false;         // true: write raw image as tiles instead of a single strip
    uint32_t tileWidth = 16;
    uint32_t tileLength = 16;
    uint32_t rowsPerStrip = 0;  // 0 = single strip covering whole height; >0 = multi-strip

    uint32_t width = 16;
    uint32_t height = 16;
    uint16_t bitsPerSample = 16; // 8, 10, 12, 14, or 16
    uint16_t compression = 1;    // 1 = uncompressed, 7 = lossless JPEG, 8 / 32946 = Deflate (zlib), 52546 = JPEG XL tag test

    bool writeDngVersion = true;
    std::array<uint8_t, 4> dngVersion = {1, 4, 0, 0};
    uint16_t orientation = 1; // 1..8 (0 = omit)

    std::array<uint16_t, 2> cfaDim = {2, 2};
    std::array<uint8_t, 4> cfaPattern = {0, 1, 1, 2}; // RGGB

    std::vector<double> blackLevel;          // empty = omit; 1 or 4 entries
    std::vector<uint32_t> whiteLevel;        // empty = omit; 1..4 entries
    std::vector<uint16_t> linearizationTable; // empty = omit

    std::optional<std::array<double, 3>> asShotNeutral;
    std::optional<std::array<double, 2>> asShotWhiteXY;
    std::optional<std::array<double, 3>> analogBalance;
    std::optional<std::array<double, 9>> colorMatrix1;
    std::optional<std::array<double, 9>> colorMatrix2;
    std::optional<std::array<double, 9>> forwardMatrix1;
    std::optional<std::array<double, 9>> forwardMatrix2;
    uint16_t calibrationIlluminant1 = 0;
    uint16_t calibrationIlluminant2 = 0;
    std::optional<double> baselineExposure;

    std::optional<std::array<double, 2>> defaultCropOrigin;
    std::optional<std::array<double, 2>> defaultCropSize;
    std::optional<std::array<uint32_t, 4>> activeArea;

    std::vector<PreviewSpec> previews;
    // Raw sensor values: width * height * (linearRaw ? 3 : 1). Empty -> filled with zeros.
    std::vector<uint16_t> samples;
};

// Per DNG spec (and LibRaw/dcraw/rawspeed), CFAPattern and BlackLevelRepeatDim start at the top-left corner of
// ActiveArea (or (0, 0) when ActiveArea is omitted), not at raw sensor origin (0, 0).
inline int cfaColorAt(const Spec& s, uint32_t x, uint32_t y)
{
    const uint32_t actY = s.activeArea ? (*s.activeArea)[0] : 0u;
    const uint32_t actX = s.activeArea ? (*s.activeArea)[1] : 0u;
    return s.cfaPattern[((y - actY) & 1u) * 2u + ((x - actX) & 1u)];
}

namespace detail {

inline void putU16(QByteArray& b, uint16_t v, bool be)
{
    if (be) b.append(char((v >> 8) & 0xFF)).append(char(v & 0xFF));
    else b.append(char(v & 0xFF)).append(char((v >> 8) & 0xFF));
}

inline void putU32(QByteArray& b, uint32_t v, bool be)
{
    if (be) {
        b.append(char((v >> 24) & 0xFF)).append(char((v >> 16) & 0xFF))
            .append(char((v >> 8) & 0xFF)).append(char(v & 0xFF));
    } else {
        b.append(char(v & 0xFF)).append(char((v >> 8) & 0xFF))
            .append(char((v >> 16) & 0xFF)).append(char((v >> 24) & 0xFF));
    }
}

inline void patchU32(QByteArray& b, qsizetype pos, uint32_t v, bool be)
{
    if (be) {
        b[pos + 0] = char((v >> 24) & 0xFF);
        b[pos + 1] = char((v >> 16) & 0xFF);
        b[pos + 2] = char((v >> 8) & 0xFF);
        b[pos + 3] = char(v & 0xFF);
    } else {
        b[pos + 0] = char(v & 0xFF);
        b[pos + 1] = char((v >> 8) & 0xFF);
        b[pos + 2] = char((v >> 16) & 0xFF);
        b[pos + 3] = char((v >> 24) & 0xFF);
    }
}

struct Tag {
    uint16_t id = 0;
    uint16_t type = 0;
    uint32_t count = 0;
    QByteArray payload;
};

inline Tag makeBytes(uint16_t id, const uint8_t* data, uint32_t count)
{
    return {id, 1, count, QByteArray(reinterpret_cast<const char*>(data), qsizetype(count))};
}

inline Tag makeShorts(uint16_t id, const std::vector<uint16_t>& vals, bool be)
{
    QByteArray p;
    for (uint16_t v : vals) putU16(p, v, be);
    return {id, 3, uint32_t(vals.size()), p};
}

inline Tag makeLongs(uint16_t id, const std::vector<uint32_t>& vals, bool be, uint16_t type = 4)
{
    QByteArray p;
    for (uint32_t v : vals) putU32(p, v, be);
    return {id, type, uint32_t(vals.size()), p};
}

inline Tag makeRationals(uint16_t id, const double* vals, uint32_t count, bool be)
{
    QByteArray p;
    for (uint32_t i = 0; i < count; ++i) {
        const double v = std::max(0.0, vals[i]);
        const uint32_t den = (v > 2000.0) ? 1000u : 1000000u;
        const uint32_t num = uint32_t(std::min<double>(std::llround(v * den), double(UINT32_MAX)));
        putU32(p, num, be);
        putU32(p, den, be);
    }
    return {id, 5, count, p};
}

inline Tag makeSRationals(uint16_t id, const double* vals, uint32_t count, bool be)
{
    QByteArray p;
    for (uint32_t i = 0; i < count; ++i) {
        const double v = vals[i];
        const int32_t den = (std::abs(v) > 1000.0) ? 1000 : 1000000;
        const int32_t num = int32_t(std::llround(v * den));
        putU32(p, uint32_t(num), be);
        putU32(p, uint32_t(den), be);
    }
    return {id, 10, count, p};
}

inline QByteArray encodeJpeg(const QImage& img, int quality)
{
    QByteArray jpeg;
    QBuffer buf(&jpeg);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPEG", quality);
    return jpeg;
}

inline QByteArray packSamples(const uint16_t* data, size_t count, uint16_t bits, bool be)
{
    QByteArray out;
    if (bits == 8) {
        out.reserve(qsizetype(count));
        for (size_t i = 0; i < count; ++i) out.append(char(data[i] & 0xFFu));
        return out;
    }
    if (bits == 12) {
        // TIFF 6.0 / DNG 12-bit packing: MSB-first stream (2 samples = 3 bytes)
        out.reserve(qsizetype((count * 3 + 1) / 2));
        for (size_t i = 0; i < count; i += 2) {
            const uint16_t a = data[i] & 0x0FFFu;
            const uint16_t b = (i + 1 < count) ? (data[i + 1] & 0x0FFFu) : 0u;
            out.append(char((a >> 4) & 0xFF));
            out.append(char(((a & 0x0F) << 4) | ((b >> 8) & 0x0F)));
            if (i + 1 < count) out.append(char(b & 0xFF));
        }
        return out;
    }
    if (bits == 10 || bits == 14) {
        // TIFF 6.0 / DNG MSB-first packed stream
        out.reserve(qsizetype((count * bits + 7) / 8));
        uint32_t acc = 0;
        int nbits = 0;
        const uint32_t mask = (1u << bits) - 1u;
        for (size_t i = 0; i < count; ++i) {
            acc = (acc << bits) | (data[i] & mask);
            nbits += bits;
            while (nbits >= 8) {
                nbits -= 8;
                out.append(char((acc >> nbits) & 0xFFu));
            }
        }
        if (nbits > 0) out.append(char((acc << (8 - nbits)) & 0xFFu));
        return out;
    }
    out.reserve(qsizetype(count * 2));
    for (size_t i = 0; i < count; ++i) putU16(out, data[i], be);
    return out;
}

inline QByteArray encodeChunk(const QByteArray& rawPacked, uint16_t compression)
{
    if (compression == 8 || compression == 32946) {
        // qCompress writes a 4-byte big-endian length header followed by a standard RFC 1950 zlib stream
        const QByteArray z = qCompress(rawPacked);
        return z.size() > 4 ? z.mid(4) : rawPacked;
    }
    return rawPacked;
}

inline QByteArray encodeSamples(const Spec& s, const uint16_t* data, size_t count, uint32_t chunkWidth)
{
    if (s.compression != 7)
        return encodeChunk(packSamples(data, count, s.bitsPerSample, s.bigEndian), s.compression);
    const int nc = s.lossless.components > 0 ? s.lossless.components : (s.linearRaw ? 3 : 1);
    const int w = s.lossless.width > 0 ? s.lossless.width : int(chunkWidth) * (s.linearRaw ? 3 : 1) / nc;
    return encodeLosslessJpeg(data, w, int(count / size_t(w * nc)), nc, s.bitsPerSample, s.lossless.predictor,
                              s.lossless.restartInterval);
}

struct WrittenIfd {
    uint32_t offset = 0;
    qsizetype nextIfdPos = -1;
    qsizetype subIfdsDataPos = -1; // file offset of the SubIFDs uint32 array (if present)
};

// Appends one sorted IFD + its out-of-line tag payloads to `buf`. Returns positions for linking nextIfd/SubIFDs.
inline WrittenIfd writeIfd(QByteArray& buf, std::vector<Tag> tags, bool be)
{
    if (buf.size() & 1) buf.append('\0'); // word-align IFD start
    std::sort(tags.begin(), tags.end(), [](const Tag& a, const Tag& b) { return a.id < b.id; });

    WrittenIfd res;
    res.offset = uint32_t(buf.size());
    putU16(buf, uint16_t(tags.size()), be);

    struct OutOfLine {
        uint16_t id;
        qsizetype offsetFieldPos;
        QByteArray payload;
    };
    std::vector<OutOfLine> deferred;

    for (const Tag& t : tags) {
        putU16(buf, t.id, be);
        putU16(buf, t.type, be);
        putU32(buf, t.count, be);
        const qsizetype valPos = buf.size();
        if (t.payload.size() <= 4) {
            buf.append(t.payload);
            for (qsizetype pad = t.payload.size(); pad < 4; ++pad) buf.append('\0');
            if (t.id == 0x014A) res.subIfdsDataPos = valPos;
        } else {
            putU32(buf, 0, be);
            deferred.push_back({t.id, valPos, t.payload});
        }
    }
    res.nextIfdPos = buf.size();
    putU32(buf, 0, be); // next IFD offset (patched by caller if chained)

    for (const OutOfLine& d : deferred) {
        if (buf.size() & 1) buf.append('\0');
        const uint32_t dataOff = uint32_t(buf.size());
        patchU32(buf, d.offsetFieldPos, dataOff, be);
        if (d.id == 0x014A) res.subIfdsDataPos = qsizetype(dataOff);
        buf.append(d.payload);
    }
    return res;
}

inline void addGlobalTags(std::vector<Tag>& tags, const Spec& s)
{
    const bool be = s.bigEndian;
    if (s.writeDngVersion) tags.push_back(makeBytes(0xC612, s.dngVersion.data(), 4));
    if (s.orientation >= 1 && s.orientation <= 8) tags.push_back(makeShorts(0x0112, {s.orientation}, be));
    if (s.colorMatrix1) tags.push_back(makeSRationals(0xC621, s.colorMatrix1->data(), 9, be));
    if (s.colorMatrix2) tags.push_back(makeSRationals(0xC622, s.colorMatrix2->data(), 9, be));
    if (s.analogBalance) tags.push_back(makeRationals(0xC627, s.analogBalance->data(), 3, be));
    if (s.asShotNeutral) tags.push_back(makeRationals(0xC628, s.asShotNeutral->data(), 3, be));
    if (s.asShotWhiteXY) tags.push_back(makeRationals(0xC629, s.asShotWhiteXY->data(), 2, be));
    if (s.baselineExposure) {
        const double v = *s.baselineExposure;
        tags.push_back(makeSRationals(0xC62A, &v, 1, be));
    }
    if (s.calibrationIlluminant1) tags.push_back(makeShorts(0xC65A, {s.calibrationIlluminant1}, be));
    if (s.calibrationIlluminant2) tags.push_back(makeShorts(0xC65B, {s.calibrationIlluminant2}, be));
    if (s.forwardMatrix1) tags.push_back(makeSRationals(0xC714, s.forwardMatrix1->data(), 9, be));
    if (s.forwardMatrix2) tags.push_back(makeSRationals(0xC715, s.forwardMatrix2->data(), 9, be));
}

inline std::vector<Tag> makeRawTags(const Spec& s, QByteArray& buf)
{
    const bool be = s.bigEndian;
    const uint16_t spp = s.linearRaw ? 3 : 1;
    const size_t expected = size_t(s.width) * s.height * spp;
    std::vector<uint16_t> data = s.samples;
    if (data.size() < expected) data.resize(expected, 0);

    std::vector<Tag> tags;
    tags.push_back(makeLongs(0x00FE, {0}, be)); // NewSubfileType = 0 (full-res primary)
    tags.push_back(makeLongs(0x0100, {s.width}, be));
    tags.push_back(makeLongs(0x0101, {s.height}, be));
    tags.push_back(makeShorts(0x0102, std::vector<uint16_t>(spp, s.bitsPerSample), be));
    tags.push_back(makeShorts(0x0103, {s.compression}, be));
    tags.push_back(makeShorts(0x0106, {uint16_t(s.linearRaw ? 34892 : 32803)}, be));
    tags.push_back(makeShorts(0x0115, {spp}, be));

    if (s.tiled) {
        const uint32_t tw = std::max<uint32_t>(1, s.tileWidth);
        const uint32_t th = std::max<uint32_t>(1, s.tileLength);
        const uint32_t nx = (s.width + tw - 1) / tw;
        const uint32_t ny = (s.height + th - 1) / th;
        std::vector<uint32_t> offsets, counts;
        for (uint32_t ty = 0; ty < ny; ++ty) {
            for (uint32_t tx = 0; tx < nx; ++tx) {
                std::vector<uint16_t> tile(size_t(tw) * th * spp, 0);
                for (uint32_t y = 0; y < th; ++y) {
                    const uint32_t sy = ty * th + y;
                    if (sy >= s.height) continue;
                    for (uint32_t x = 0; x < tw; ++x) {
                        const uint32_t sx = tx * tw + x;
                        if (sx >= s.width) continue;
                        for (uint16_t c = 0; c < spp; ++c)
                            tile[(size_t(y) * tw + x) * spp + c] = data[(size_t(sy) * s.width + sx) * spp + c];
                    }
                }
                const QByteArray packed = encodeSamples(s, tile.data(), tile.size(), tw);
                if (buf.size() & 1) buf.append('\0');
                offsets.push_back(uint32_t(buf.size()));
                counts.push_back(uint32_t(packed.size()));
                buf.append(packed);
            }
        }
        tags.push_back(makeLongs(0x0142, {tw}, be));
        tags.push_back(makeLongs(0x0143, {th}, be));
        tags.push_back(makeLongs(0x0144, offsets, be));
        tags.push_back(makeLongs(0x0145, counts, be));
    } else {
        const uint32_t rps = (s.rowsPerStrip > 0 && s.rowsPerStrip < s.height) ? s.rowsPerStrip : s.height;
        const uint32_t nStrips = s.height > 0 ? (s.height + rps - 1) / rps : 1;
        std::vector<uint32_t> offsets, counts;
        for (uint32_t st = 0; st < nStrips; ++st) {
            const uint32_t y0 = st * rps;
            const uint32_t sh = s.height > y0 ? std::min(rps, s.height - y0) : 0;
            const size_t stripSamples = size_t(s.width) * sh * spp;
            const QByteArray packed = encodeSamples(
                s, data.data() + size_t(y0) * s.width * spp, stripSamples, s.width);
            if (buf.size() & 1) buf.append('\0');
            offsets.push_back(uint32_t(buf.size()));
            counts.push_back(uint32_t(packed.size()));
            buf.append(packed);
        }
        tags.push_back(makeLongs(0x0111, offsets, be));
        tags.push_back(makeLongs(0x0116, {rps}, be));
        tags.push_back(makeLongs(0x0117, counts, be));
    }

    if (!s.linearRaw) {
        tags.push_back(makeShorts(0x828D, {s.cfaDim[0], s.cfaDim[1]}, be));
        const uint32_t patLen = std::max<uint32_t>(4, uint32_t(s.cfaDim[0]) * s.cfaDim[1]);
        std::vector<uint8_t> pat(patLen, 1);
        for (uint32_t i = 0; i < std::min<uint32_t>(4, patLen); ++i) pat[i] = s.cfaPattern[i];
        tags.push_back(makeBytes(0x828E, pat.data(), patLen));
    }
    if (!s.linearizationTable.empty())
        tags.push_back(makeShorts(0xC618, s.linearizationTable, be));
    if (!s.blackLevel.empty()) {
        if (s.blackLevel.size() == 4) tags.push_back(makeShorts(0xC619, {2, 2}, be));
        tags.push_back(makeRationals(0xC61A, s.blackLevel.data(), uint32_t(s.blackLevel.size()), be));
    }
    if (!s.whiteLevel.empty())
        tags.push_back(makeLongs(0xC61D, s.whiteLevel, be));
    if (s.defaultCropOrigin)
        tags.push_back(makeRationals(0xC61F, s.defaultCropOrigin->data(), 2, be));
    if (s.defaultCropSize)
        tags.push_back(makeRationals(0xC620, s.defaultCropSize->data(), 2, be));
    if (s.activeArea)
        tags.push_back(makeLongs(0xC68D, {(*s.activeArea)[0], (*s.activeArea)[1], (*s.activeArea)[2], (*s.activeArea)[3]}, be));
    return tags;
}

inline std::vector<Tag> makePreviewTags(const PreviewSpec& p, bool be, QByteArray& buf)
{
    const QByteArray jpeg = encodeJpeg(p.image, p.quality);
    if (buf.size() & 1) buf.append('\0');
    const uint32_t off = uint32_t(buf.size());
    buf.append(jpeg);
    std::vector<Tag> tags;
    tags.push_back(makeLongs(0x00FE, {p.subfileType}, be));
    tags.push_back(makeLongs(0x0100, {uint32_t(p.image.width())}, be));
    tags.push_back(makeLongs(0x0101, {uint32_t(p.image.height())}, be));
    tags.push_back(makeShorts(0x0102, {8, 8, 8}, be));
    tags.push_back(makeShorts(0x0103, {7}, be)); // JPEG compression
    tags.push_back(makeShorts(0x0106, {6}, be)); // YCbCr photometric
    tags.push_back(makeLongs(0x0111, {off}, be));
    if (p.orientation >= 1 && p.orientation <= 8) tags.push_back(makeShorts(0x0112, {p.orientation}, be));
    tags.push_back(makeShorts(0x0115, {3}, be));
    tags.push_back(makeLongs(0x0116, {uint32_t(p.image.height())}, be));
    tags.push_back(makeLongs(0x0117, {uint32_t(jpeg.size())}, be));
    return tags;
}

} // namespace detail

inline QByteArray build(const Spec& s)
{
    const bool be = s.bigEndian;
    QByteArray buf;
    buf.append(be ? "MM" : "II", 2);
    detail::putU16(buf, 42, be);
    const qsizetype ifd0PtrPos = buf.size();
    detail::putU32(buf, 0, be);

    if (!s.subIfdLayout) {
        // Flat layout: IFD0 is the RAW image + global tags; any previews sit in SubIFDs of IFD0
        std::vector<detail::Tag> ifd0Tags = detail::makeRawTags(s, buf);
        detail::addGlobalTags(ifd0Tags, s);
        const size_t nPrev = s.previews.size();
        if (nPrev > 0)
            ifd0Tags.push_back(detail::makeLongs(0x014A, std::vector<uint32_t>(nPrev, 0), be, s.subIfdType));
        const detail::WrittenIfd ifd0 = detail::writeIfd(buf, std::move(ifd0Tags), be);
        detail::patchU32(buf, ifd0PtrPos, ifd0.offset, be);

        for (size_t i = 0; i < nPrev; ++i) {
            std::vector<detail::Tag> pTags = detail::makePreviewTags(s.previews[i], be, buf);
            const detail::WrittenIfd pIfd = detail::writeIfd(buf, std::move(pTags), be);
            detail::patchU32(buf, ifd0.subIfdsDataPos + qsizetype(i) * 4, pIfd.offset, be);
        }
        return buf;
    }

    // Standard DNG SubIFD layout: IFD0 holds the first preview (or an 8x8 black placeholder) + global tags + SubIFDs
    PreviewSpec thumb;
    size_t extraPreviewStart = 0;
    if (!s.previews.empty()) {
        thumb = s.previews[0];
        extraPreviewStart = 1;
    } else {
        thumb.image = QImage(8, 8, QImage::Format_RGB888);
        thumb.image.fill(Qt::black);
        thumb.subfileType = 1;
    }
    std::vector<detail::Tag> ifd0Tags = detail::makePreviewTags(thumb, be, buf);
    // Avoid duplicate Orientation tag if thumb also carried one
    if (thumb.orientation >= 1 && thumb.orientation <= 8 && s.orientation >= 1 && s.orientation <= 8)
        ifd0Tags.erase(std::remove_if(ifd0Tags.begin(), ifd0Tags.end(), [](const detail::Tag& t) { return t.id == 0x0112; }),
                       ifd0Tags.end());
    detail::addGlobalTags(ifd0Tags, s);
    const size_t nSubs = 1 + (s.previews.size() - extraPreviewStart);
    ifd0Tags.push_back(detail::makeLongs(0x014A, std::vector<uint32_t>(nSubs, 0), be, s.subIfdType));
    const detail::WrittenIfd ifd0 = detail::writeIfd(buf, std::move(ifd0Tags), be);
    detail::patchU32(buf, ifd0PtrPos, ifd0.offset, be);

    // SubIFD 0: full-resolution RAW
    std::vector<detail::Tag> rawTags = detail::makeRawTags(s, buf);
    const detail::WrittenIfd rawIfd = detail::writeIfd(buf, std::move(rawTags), be);
    detail::patchU32(buf, ifd0.subIfdsDataPos, rawIfd.offset, be);

    // Additional SubIFDs: further previews (e.g. a larger full-size JPEG preview)
    for (size_t i = extraPreviewStart; i < s.previews.size(); ++i) {
        std::vector<detail::Tag> pTags = detail::makePreviewTags(s.previews[i], be, buf);
        const detail::WrittenIfd pIfd = detail::writeIfd(buf, std::move(pTags), be);
        const size_t subSlot = 1 + (i - extraPreviewStart);
        detail::patchU32(buf, ifd0.subIfdsDataPos + qsizetype(subSlot) * 4, pIfd.offset, be);
    }
    return buf;
}

inline bool writeFile(const QString& path, const Spec& s)
{
    const QByteArray bytes = build(s);
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

} // namespace SynthDng
