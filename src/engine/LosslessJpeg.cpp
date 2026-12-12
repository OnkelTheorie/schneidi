// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/LosslessJpeg.h"

#include <array>

namespace LosslessJpeg {

namespace {

// Huffman table as a direct lookup over the next 16 bits: length << 8 | category; 0 = no such code
struct Huffman {
    std::vector<uint16_t> lookup;

    // counts: codes per length 1..16, values: the categories in code order. False: not a valid table
    bool build(const uint8_t counts[16], const uint8_t* values, size_t valueCount)
    {
        lookup.assign(65536, 0);
        uint32_t code = 0;
        size_t v = 0;
        for (int len = 1; len <= 16; ++len) {
            for (int i = 0; i < counts[len - 1]; ++i, ++v, ++code) {
                if (v >= valueCount || code >= (1u << len) || values[v] > 16) return false;
                const uint32_t first = code << (16 - len), n = 1u << (16 - len);
                for (uint32_t k = 0; k < n; ++k) lookup[first + k] = uint16_t((len << 8) | values[v]);
            }
            code <<= 1;
        }
        return v > 0;
    }
};

struct Component {
    int id = 0;
    int table = 0;
};

struct Header {
    int width = 0, height = 0, precision = 0;
    std::vector<Component> components;
    std::array<Huffman, 4> tables;
    uint32_t restartInterval = 0; // in MCUs (one sample of every component)
    int predictor = 0;
    int pointTransform = 0;
    size_t scan = 0; // first byte of the entropy-coded data
};

uint32_t be16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }

// Reads the markers up to SOS. wholeHeader false: only up to the frame header
bool readHeader(const uint8_t* d, size_t size, Header* h, bool wholeHeader)
{
    if (size < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    size_t p = 2;
    while (p + 4 <= size) {
        if (d[p] != 0xFF) return false;
        const uint8_t marker = d[p + 1];
        if (marker == 0xFF) { // fill byte
            ++p;
            continue;
        }
        const size_t len = be16(d + p + 2);
        const uint8_t* s = d + p + 4;
        if (len < 2 || len > size - p - 2) return false;
        const size_t n = len - 2;
        if (marker == 0xC3) {
            if (n < 6 || !h->components.empty()) return false;
            const int count = s[5];
            h->precision = s[0];
            h->height = int(be16(s + 1));
            h->width = int(be16(s + 3));
            if (h->precision < 2 || h->precision > 16 || h->width < 1 || h->height < 1 || count < 1 || count > 4
                || n < 6 + size_t(count) * 3)
                return false;
            for (int i = 0; i < count; ++i) {
                if (s[7 + i * 3] != 0x11) return false; // subsampled components: not in DNG
                h->components.push_back({s[6 + i * 3], 0});
            }
            if (!wholeHeader) return true;
        } else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            return false; // another process (baseline, progressive …)
        } else if (marker == 0xC4) {
            size_t q = 0;
            while (q < n) {
                if (n - q < 17) return false;
                const int slot = s[q] & 15;
                if (s[q] >> 4 || slot > 3) return false;
                size_t values = 0;
                for (int i = 0; i < 16; ++i) values += s[q + 1 + i];
                if (n - q - 17 < values) return false;
                if (wholeHeader && !h->tables[size_t(slot)].build(s + q + 1, s + q + 17, values)) return false;
                q += 17 + values;
            }
        } else if (marker == 0xDD) {
            if (n < 2) return false;
            h->restartInterval = be16(s);
        } else if (marker == 0xDA) {
            const size_t count = h->components.size();
            if (count == 0 || n < 4 + count * 2 || s[0] != count) return false;
            for (size_t i = 0; i < count; ++i) {
                if (s[1 + i * 2] != h->components[i].id) return false;
                const int slot = s[2 + i * 2] >> 4;
                if (slot > 3 || h->tables[size_t(slot)].lookup.empty()) return false;
                h->components[i].table = slot;
            }
            h->predictor = s[1 + count * 2];
            h->pointTransform = s[3 + count * 2] & 15;
            h->scan = p + 2 + len;
            return h->predictor >= 1 && h->predictor <= 7 && h->pointTransform < h->precision;
        }
        p += 2 + len;
    }
    return false;
}

// The entropy-coded bits, 0xFF00 unstuffed. Behind the data (or a marker) zeros follow; `missing` counts them
struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    uint64_t acc = 0;
    int have = 0;
    int missing = 0;

    void fill()
    {
        while (have <= 48) {
            uint32_t b = 0;
            if (p < end && (*p != 0xFF || (p + 1 < end && p[1] == 0))) {
                b = *p;
                p += b == 0xFF ? 2 : 1;
            } else {
                missing += 8;
            }
            acc = acc << 8 | b;
            have += 8;
        }
    }
    uint32_t peek16() const { return uint32_t(acc >> (have - 16)) & 0xFFFF; }
    uint32_t take(int n)
    {
        have -= n;
        return uint32_t(acc >> have) & ((1u << n) - 1);
    }
    bool overrun() const { return missing > have; } // zeros from behind the end were used

    // To the data behind the next RSTn marker
    bool restart()
    {
        acc = 0;
        have = missing = 0;
        while (p + 1 < end && !(p[0] == 0xFF && p[1] != 0 && p[1] != 0xFF)) ++p;
        if (p + 1 >= end || p[1] < 0xD0 || p[1] > 0xD7) return false;
        p += 2;
        return true;
    }
};

// One difference; false = no such code
inline bool readDiff(Bits& bits, const Huffman& table, int* diff)
{
    bits.fill(); // 49 bits or more: enough for a code (16) and its value (16)
    const uint16_t e = table.lookup[bits.peek16()];
    if (!e) return false;
    bits.have -= e >> 8;
    const int cat = e & 255;
    if (cat == 0) *diff = 0;
    else if (cat == 16) *diff = 32768; // no extra bits (T.81 H.1.2.2)
    else {
        const int v = int(bits.take(cat));
        *diff = v < (1 << (cat - 1)) ? v - (1 << cat) + 1 : v;
    }
    return true;
}

} // namespace

bool isLossless(const uint8_t* data, size_t size)
{
    Header h;
    return readHeader(data, size, &h, false);
}

std::optional<Picture> decode(const uint8_t* data, size_t size, size_t maxSamples)
{
    Header h;
    if (!readHeader(data, size, &h, true)) return std::nullopt;
    const size_t nc = h.components.size(), line = size_t(h.width) * nc;
    if (line > maxSamples / size_t(h.height)) return std::nullopt;
    // Every sample takes at least one bit: a tiny stream cannot claim a huge picture
    if (line * size_t(h.height) / 8 > size - h.scan) return std::nullopt;

    Picture pic{h.width, h.height, int(nc), h.precision, {}};
    pic.samples.resize(line * size_t(h.height));
    const Huffman* table[4] = {};
    for (size_t c = 0; c < nc; ++c) table[c] = &h.tables[size_t(h.components[c].table)];

    Bits bits{data + h.scan, data + size};
    const int start = 1 << (h.precision - h.pointTransform - 1);
    const int pt = h.pointTransform, predictor = h.predictor;
    uint32_t left = h.restartInterval; // MCUs to the next restart marker
    bool first = true;                 // the line starts the scan or a restart interval: predicted from the left only
    for (int y = 0; y < h.height; ++y) {
        uint16_t* row = pic.samples.data() + size_t(y) * line;
        const uint16_t* up = y > 0 ? row - line : nullptr;
        int fromX = 0; // where the current interval starts in this line
        for (int x = 0; x < h.width; ++x) {
            if (h.restartInterval && left == 0) {
                if (!bits.restart()) return std::nullopt;
                left = h.restartInterval;
                first = true;
                fromX = x;
            }
            for (size_t c = 0; c < nc; ++c) {
                int diff = 0;
                if (!readDiff(bits, *table[c], &diff)) return std::nullopt;
                const size_t i = size_t(x) * nc + c;
                int pred;
                if (first) {
                    pred = x == fromX ? start : row[i - nc];
                } else if (x == 0) {
                    pred = up[i];
                } else {
                    const int a = row[i - nc], b = up[i], d = up[i - nc];
                    switch (predictor) {
                    case 1: pred = a; break;
                    case 2: pred = b; break;
                    case 3: pred = d; break;
                    case 4: pred = a + b - d; break;
                    case 5: pred = a + ((b - d) >> 1); break;
                    case 6: pred = b + ((a - d) >> 1); break;
                    default: pred = (a + b) >> 1; break;
                    }
                }
                row[i] = uint16_t(pred + diff); // modulo 2^16
            }
            if (h.restartInterval) --left;
        }
        first = false;
        if (bits.overrun()) return std::nullopt;
    }
    if (pt)
        for (uint16_t& s : pic.samples) s = uint16_t(s << pt);
    return pic;
}

} // namespace LosslessJpeg
