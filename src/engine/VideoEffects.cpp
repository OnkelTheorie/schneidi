// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/VideoEffects.h"

#include "engine/video/Blend.h"
#include "engine/video/Compose.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

namespace VideoEffects {

namespace {

constexpr double kPi = 3.14159265358979323846;
inline uint8_t byte(float v) { return uint8_t(std::clamp(v, 0.0f, 255.0f) + 0.5f); }
inline float smoothstep(float a, float b, float x)
{
    if (b <= a) return x < a ? 0.0f : 1.0f;
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// Rec. 709 luma and chroma (Cb, Cr) in 0..255 units
constexpr float kR = 0.2126f, kG = 0.7152f, kB = 0.0722f;
constexpr float kCb = 1.8556f, kCr = 1.5748f;

// Keyer geometry: chroma of the key, its squared length and the weight of "less saturated than the key"
struct KeyGeometry {
    float kb = 0, kr = 0, kk = 0;
    bool chroma = true; // false: the key is (almost) gray -> distance in RGB instead
    float rgb[3] = {0, 0, 0};
    explicit KeyGeometry(const QColor& c)
    {
        rgb[0] = float(c.red()), rgb[1] = float(c.green()), rgb[2] = float(c.blue());
        const float y = kR * rgb[0] + kG * rgb[1] + kB * rgb[2];
        kb = (rgb[2] - y) / kCb;
        kr = (rgb[0] - y) / kCr;
        kk = kb * kb + kr * kr;
        chroma = kk > 25.0f; // below ~5 levels of chroma there is no hue to key on
    }
    // Distance (see keyDistance) and the share of the key's chroma in the color (p, for the spill)
    float distance(float r, float g, float b, float* along) const
    {
        if (!chroma) {
            *along = 0;
            const float dr = r - rgb[0], dg = g - rgb[1], db = b - rgb[2];
            return std::sqrt(dr * dr + dg * dg + db * db) / 255.0f;
        }
        const float y = kR * r + kG * g + kB * b;
        return chromaDistance((b - y) / kCb, (r - y) / kCr, along);
    }
    float chromaDistance(float cb, float cr, float* along) const
    {
        const float p = (cb * kb + cr * kr) / kk;                          // along the key's hue (1 = as the key)
        const float q2 = std::max(0.0f, (cb * cb + cr * cr) / kk - p * p); // away from it (hue difference)
        const float less = 0.6f * std::max(0.0f, 1.0f - p);               // paler or darker than the key
        *along = p;
        return std::sqrt(q2 + less * less);
    }
};

// ---- Blur (three box blurs in a row approximate a Gaussian) on interleaved 8-bit channels (ch values per pixel;
// 16-bit for a premultiplied picture, see gaussian) ----

// Sums of 16-bit values times the 16-bit reciprocal need 64 bits
template <typename T>
using BoxSum = std::conditional_t<sizeof(T) == 1, uint32_t, uint64_t>;

// Box blur of radius r along the rows; the edge pixel repeats
template <typename T>
void boxRows(const T* src, T* dst, int w, int h, int ch, int r)
{
    using S = BoxSum<T>;
    constexpr S top = std::numeric_limits<T>::max();
    const int div = 2 * r + 1;
    const S inv = (65536u + S(div) / 2) / S(div);
    for (int y = 0; y < h; ++y) {
        const T* s = src + size_t(y) * w * ch;
        T* d = dst + size_t(y) * w * ch;
        for (int c = 0; c < ch; ++c) {
            S sum = 0;
            for (int i = -r; i <= r; ++i) sum += s[std::clamp(i, 0, w - 1) * ch + c];
            for (int x = 0; x < w; ++x) {
                d[x * ch + c] = T(std::min<S>(top, (sum * inv + 32768) >> 16));
                sum += s[std::min(x + r + 1, w - 1) * ch + c];
                sum -= s[std::max(x - r, 0) * ch + c];
            }
        }
    }
}

// Box blur of radius r along the columns: all columns of a row at once (contiguous memory, vectorizable); only the
// values i0..i1 of each row (of w * ch), so bands of columns can run on several threads with the same result
template <typename T>
void boxCols(const T* src, T* dst, int w, int h, int ch, int r, size_t i0 = 0, size_t i1 = SIZE_MAX)
{
    using S = BoxSum<T>;
    constexpr S top = std::numeric_limits<T>::max();
    const int div = 2 * r + 1;
    const S inv = (65536u + S(div) / 2) / S(div);
    const size_t line = size_t(w) * ch;
    i1 = std::min(i1, line);
    if (i1 <= i0) return;
    const size_t n = i1 - i0;
    std::vector<S> sum(n, 0);
    auto row = [&](int y) { return src + size_t(std::clamp(y, 0, h - 1)) * line + i0; };
    for (int k = -r; k <= r; ++k) {
        const T* s = row(k);
        for (size_t i = 0; i < n; ++i) sum[i] += s[i];
    }
    for (int y = 0; y < h; ++y) {
        T* d = dst + size_t(y) * line + i0;
        for (size_t i = 0; i < n; ++i) d[i] = T(std::min<S>(top, (sum[i] * inv + 32768) >> 16));
        const T* add = row(y + r + 1);
        const T* sub = row(y - r);
        for (size_t i = 0; i < n; ++i) sum[i] += S(add[i]) - sub[i];
    }
}

// Radii of three boxes with the same variance as a Gaussian of sigma (box of width 2r+1: variance r(r+1)/3)
void blurRadii(double sigma, int radii[3])
{
    const double target = sigma * sigma;
    const int r = std::max(1, int(std::floor((std::sqrt(1 + 4 * target) - 1) / 2)));
    radii[0] = radii[1] = radii[2] = r;
    for (int i = 0; i < 3; ++i) { // widen single boxes until the sum of the variances reaches the target
        double sum = 0;
        for (int k = 0; k < 3; ++k) sum += radii[k] * (radii[k] + 1) / 3.0;
        if (sum >= target) break;
        ++radii[i];
    }
}

// Gaussian blur with sigma (pixels) on interleaved channels. Large pictures in bands on Compose::forRows' threads
// (rows for the row pass, columns for the column pass): the same values as on one thread
template <typename T>
void blur(T* buf, int w, int h, int ch, double sigma)
{
    if (sigma < 0.5 || w <= 0 || h <= 0) return;
    int radii[3];
    blurRadii(sigma, radii);
    std::vector<T> tmp(size_t(w) * h * ch);
    const size_t line = size_t(w) * ch;
    // Bands of at least ~64 K values per job (smaller ones cost more to hand out than they save)
    const int minRows = std::max(1, int(65536 / std::max<size_t>(1, line)));
    constexpr size_t kColBand = 64; // values per column band (whole cache lines)
    const int colBands = int((line + kColBand - 1) / kColBand);
    const int minColBands = std::max(1, int(65536 / (kColBand * size_t(std::max(1, h)))));
    for (int rad : radii) {
        const int rr = std::min(rad, w), rc = std::min(rad, h);
        Compose::forRows(h, minRows, [&](int y0, int y1) {
            boxRows(buf + size_t(y0) * line, tmp.data() + size_t(y0) * line, w, y1 - y0, ch, rr);
        });
        Compose::forRows(colBands, minColBands, [&](int b0, int b1) {
            boxCols(tmp.data(), buf, w, h, ch, rc, size_t(b0) * kColBand, size_t(b1) * kColBand);
        });
    }
}

// Small fast hash (integer mixing, "lowbias32" constants by C. Wellons, public domain)
inline uint32_t mix(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

} // namespace

// ---- Green Screen ----

double keyDistance(const QColor& key, const QColor& pixel)
{
    float along = 0;
    return KeyGeometry(key).distance(float(pixel.red()), float(pixel.green()), float(pixel.blue()), &along);
}

namespace {

// Integer chroma of an 8-bit color (Rec. 709, 16-bit fixed point, -128..128): the coefficients of each row add up to 0
inline int chromaB(int r, int g, int b) { return (-7509 * r - 25259 * g + 32768 * b + 32768) >> 16; }
inline int chromaR(int r, int g, int b) { return (32768 * r - 29763 * g - 3005 * b + 32768) >> 16; }
constexpr int kChroma = 257; // table side: chroma -128..128

// What the key does to a color, by its chroma alone (the keyer ignores brightness): alpha and the change of the
// color that takes the spill out (the same for every brightness, since only the chroma moves), in steps of 2 levels.
// 4 bytes, so the table (264 KB) stays in the cache
struct KeyEntry {
    uint8_t alpha;
    int8_t dr, dg, db;
};

// Spill weight: full up to the end of the soft edge, falling to none at `end` and beyond - by default the distance of a
// pale gray (a yellow shirt keeps its yellow, a green fringe loses its green); a smaller spill range ends it closer to
// the key (green things in the picture that are no fringe keep their green)
inline float spillWeight(float d, float outer, float end) { return std::clamp((end - d) / std::max(0.05f, end - outer), 0.0f, 1.0f); }
inline int8_t halfStep(float v) { return int8_t(std::clamp(std::lround(v / 2), -128L, 127L)); }

struct KeyTable {
    QRgb color = 0;
    float inner = -1, outer = -1, spill = -1, range = -1;
    std::vector<KeyEntry> entries;
    void build(const KeyGeometry& g, float in, float out, float sp, float rg)
    {
        inner = in, outer = out, spill = sp, range = rg;
        const float end = outer + range * (1.0f - outer); // range 1: a pale gray (1), as before
        entries.resize(size_t(kChroma) * kChroma);
        for (int i = 0; i < kChroma; ++i)
            for (int j = 0; j < kChroma; ++j) {
                float p = 0;
                const float d = g.chromaDistance(float(i - 128), float(j - 128), &p);
                KeyEntry& e = entries[size_t(i) * kChroma + j];
                e.alpha = byte(255.0f * smoothstep(inner, outer, d));
                e.dr = e.dg = e.db = 0;
                if (spill > 0 && p > 0 && e.alpha > 0) {
                    const float f = spill * spillWeight(d, outer, end) * std::min(p, 1.0f);
                    const float dR = -kCr * f * g.kr, dB = -kCb * f * g.kb;
                    const float dG = -(kR * dR + kB * dB) / kG;
                    e.dr = halfStep(dR), e.dg = halfStep(dG), e.db = halfStep(dB);
                }
            }
    }
};

inline uint8_t clampByte(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

constexpr int32_t kEdtInf = 1 << 29; // larger than any squared band radius; 2 * kEdtInf still fits in int32

// Exact 1D squared Euclidean distance transform (Felzenszwalb-Huttenlocher):
// out[q] = min_p ((q - p)^2 + f[p]), treating f[p] >= kEdtInf as +infinity.
// v (size n) and z (size n + 1) are caller-owned scratch buffers reused across columns.
void edt1d(const int32_t* f, int32_t* out, int n, int* v, double* z)
{
    constexpr double kHuge = 1e30;
    int k = -1;
    for (int q = 0; q < n; ++q) {
        const int32_t fq = f[q];
        if (fq >= kEdtInf) continue;
        // An interior 0 of a run of 0s can never be closer to any y != q than its 0-neighbors; out[q] = 0 directly
        if (fq == 0 && q > 0 && f[q - 1] == 0 && q + 1 < n && f[q + 1] == 0) continue;
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -kHuge;
            z[1] = kHuge;
            continue;
        }
        double s = 0.0;
        for (;;) {
            const int p = v[k];
            // Intersection of (x - q)^2 + f[q] and (x - p)^2 + f[p]
            s = double(fq - f[p]) / double(2 * (q - p)) + 0.5 * double(q + p);
            if (s > z[k]) break;
            if (--k < 0) break;
        }
        ++k;
        v[k] = q;
        z[k] = k == 0 ? -kHuge : s;
        z[k + 1] = kHuge;
    }
    if (k < 0) {
        std::fill(out, out + n, kEdtInf);
        return;
    }
    int j = 0;
    for (int q = 0; q < n; ++q) {
        if (f[q] == 0) {
            out[q] = 0;
            continue;
        }
        while (z[j + 1] < double(q)) ++j;
        const int d = q - v[j];
        const int64_t d2 = int64_t(d) * d + f[v[j]];
        out[q] = d2 < kEdtInf ? int32_t(d2) : kEdtInf;
    }
}

} // namespace

void key(uint8_t* rgba, int width, int height, const KeyParams& p)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const KeyGeometry g(p.color);
    const float inner = float(std::clamp(p.tolerance, 0.0, 1.0));
    const float outer = inner + float(std::clamp(p.softness, 0.0, 1.0));
    const float spill = float(std::clamp(p.spill, 0.0, 1.0));
    const float range = float(std::clamp(p.spillRange, 0.0, 1.0));
    const float edge = float(std::clamp(p.spillEdge, 0.0, 1.0));
    const size_t n = size_t(width) * height;
    if (!g.chroma) { // (almost) gray key: distance in RGB, no spill
        for (size_t i = 0; i < n; ++i, rgba += 4) {
            float along = 0;
            const float a = smoothstep(inner, outer, g.distance(rgba[0], rgba[1], rgba[2], &along));
            rgba[3] = byte(rgba[3] * a);
        }
        return;
    }
    // Table over the chroma plane, built once per setting per thread (~0.5 ms); the pixel loop is integer only
    thread_local KeyTable table;
    if (table.color != p.color.rgb() || table.inner != inner || table.outer != outer || table.spill != spill
        || table.range != range) {
        table.color = p.color.rgb();
        table.build(g, inner, outer, spill, range);
    }
    const KeyEntry* entries = table.entries.data();
    if (edge <= 0.0f || spill <= 0.0f) {
        for (size_t i = 0; i < n; ++i, rgba += 4) { // without branches: same speed for every picture
            const int r = rgba[0], gr = rgba[1], b = rgba[2];
            const KeyEntry e = entries[(chromaB(r, gr, b) + 128) * kChroma + chromaR(r, gr, b) + 128];
            rgba[0] = clampByte(r + 2 * e.dr);
            rgba[1] = clampByte(gr + 2 * e.dg);
            rgba[2] = clampByte(b + 2 * e.db);
            rgba[3] = uint8_t((rgba[3] * e.alpha * 257 + 32896) >> 16); // a * alpha / 255, rounded
        }
        return;
    }
    // Edge-limited spill: two passes + exact separable EDT from keyed pixels (table alpha < 128).
    // rowDx packs 1D row distance (0..rCeil in bits 0..14) and a hasSpill flag (bit 15) so pass 2 skips pixels and
    // whole columns without spill delta; kept thread_local to avoid per-frame page faults on 1080p+ frames.
    const float radius = edge * 0.1f * float(std::min(width, height));
    const float r2 = radius * radius;
    const float rHalf = 0.5f * radius;
    const float rHalf2 = rHalf * rHalf;
    const int rCeil = std::min(32767, std::max(1, int(std::ceil(radius))));
    constexpr uint16_t kSpillBit = 0x8000u;
    constexpr uint16_t kDxMask = 0x7FFFu;
    thread_local std::vector<uint16_t> rowDx;
    if (rowDx.size() < n) rowDx.resize(n);
    uint16_t* dxBuf = rowDx.data();
    std::atomic_bool anyKeyed{false};
    std::atomic_bool anySpill{false};

    // Pass 1 (rows): alpha keying + exact 1D row distance to nearest keyed pixel (capped at rCeil)
    const int minRows = std::max(1, 32768 / std::max(1, width));
    Compose::forRows(height, minRows, [&](int y0, int y1) {
        bool foundKey = false, foundSpill = false;
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = rgba + size_t(y) * width * 4;
            uint16_t* drow = dxBuf + size_t(y) * width;
            int dx = rCeil;
            for (int x = 0; x < width; ++x) {
                uint8_t* px = row + size_t(x) * 4;
                const int r = px[0], gr = px[1], b = px[2];
                const KeyEntry e = entries[(chromaB(r, gr, b) + 128) * kChroma + chromaR(r, gr, b) + 128];
                px[3] = uint8_t((px[3] * e.alpha * 257 + 32896) >> 16); // a * alpha / 255, rounded
                if (e.alpha < 128) {
                    dx = 0;
                    foundKey = true;
                } else if (dx < rCeil) {
                    ++dx;
                }
                const uint16_t spillFlag = (e.dr | e.dg | e.db) != 0 ? kSpillBit : 0;
                if (spillFlag) foundSpill = true;
                drow[x] = uint16_t(dx) | spillFlag;
            }
            dx = rCeil;
            for (int x = width - 1; x >= 0; --x) {
                const uint16_t raw = drow[x];
                const int cur = raw & kDxMask;
                if (cur == 0) {
                    dx = 0;
                } else {
                    if (dx < rCeil) ++dx;
                    if (dx < cur) drow[x] = uint16_t(dx) | (raw & kSpillBit);
                }
            }
        }
        if (foundKey) anyKeyed.store(true, std::memory_order_relaxed);
        if (foundSpill) anySpill.store(true, std::memory_order_relaxed);
    });
    if (!anyKeyed.load(std::memory_order_relaxed) || !anySpill.load(std::memory_order_relaxed)) return;

    // Pass 2 (columns in cache-friendly strips): Felzenszwalb-Huttenlocher 1D EDT + weighted spill
    constexpr int kColStrip = 16; // 16 pixels = 32 bytes of rowDx / 64 bytes of RGBA per row
    const int colStrips = (width + kColStrip - 1) / kColStrip;
    const int minStrips = std::max(1, 32768 / std::max(1, kColStrip * height));
    Compose::forRows(colStrips, minStrips, [&](int s0, int s1) {
        const size_t h = size_t(height);
        thread_local std::vector<int32_t> colIn, colOut;
        thread_local std::vector<uint8_t> colSpill;
        thread_local std::vector<int> v;
        thread_local std::vector<double> z;
        if (colIn.size() < size_t(kColStrip) * h) {
            colIn.resize(size_t(kColStrip) * h);
            colOut.resize(size_t(kColStrip) * h);
            colSpill.resize(size_t(kColStrip) * h);
        }
        if (v.size() < h) v.resize(h);
        if (z.size() < h + 1) z.resize(h + 1);
        for (int strip = s0; strip < s1; ++strip) {
            const int x0 = strip * kColStrip;
            const int cols = std::min(kColStrip, width - x0);
            uint8_t colHasSpill[kColStrip] = {};
            uint8_t colHasFinite[kColStrip] = {};
            for (int y = 0; y < height; ++y) {
                const uint16_t* src = dxBuf + size_t(y) * width + x0;
                for (int c = 0; c < cols; ++c) {
                    const uint16_t raw = src[c];
                    const int dx = raw & kDxMask;
                    const int32_t f = dx < rCeil ? dx * dx : kEdtInf;
                    colIn[size_t(c) * h + y] = f;
                    const uint8_t sp = (raw & kSpillBit) ? 1 : 0;
                    colSpill[size_t(c) * h + y] = sp;
                    colHasSpill[c] |= sp;
                    colHasFinite[c] |= uint8_t(dx < rCeil);
                }
            }
            for (int c = 0; c < cols; ++c) {
                if (!colHasSpill[c] || !colHasFinite[c]) continue;
                edt1d(colIn.data() + size_t(c) * h, colOut.data() + size_t(c) * h, height, v.data(), z.data());
                const int32_t* dcol = colOut.data() + size_t(c) * h;
                const uint8_t* scol = colSpill.data() + size_t(c) * h;
                for (int y = 0; y < height; ++y) {
                    if (!scol[y]) continue;
                    const int32_t d2 = dcol[y];
                    if (d2 != 0 && float(d2) >= r2) continue;
                    uint8_t* px = rgba + (size_t(y) * width + x0 + c) * 4;
                    const int r0 = px[0], gr = px[1], b = px[2];
                    const KeyEntry e = entries[(chromaB(r0, gr, b) + 128) * kChroma + chromaR(r0, gr, b) + 128];
                    if (d2 == 0 || float(d2) <= rHalf2) {
                        px[0] = clampByte(r0 + 2 * e.dr);
                        px[1] = clampByte(gr + 2 * e.dg);
                        px[2] = clampByte(b + 2 * e.db);
                    } else {
                        const float w = 1.0f - smoothstep(rHalf, radius, std::sqrt(float(d2)));
                        px[0] = clampByte(r0 + int(std::lround(2.0f * e.dr * w)));
                        px[1] = clampByte(gr + int(std::lround(2.0f * e.dg * w)));
                        px[2] = clampByte(b + int(std::lround(2.0f * e.db * w)));
                    }
                }
            }
        }
    });
}

// ---- frei0r replacements ----

void glow(uint8_t* rgba, int width, int height, double amount, double strength, double threshold)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const int mixK = int(std::lround(std::clamp(strength, 0.0, 1.0) * 256)); // share of the screen result, 8 bits
    if (mixK == 0) return;
    // What glows: values above the threshold, stretched to 0..255 again (threshold 0 = the whole picture)
    uint8_t bright[256];
    const double t = std::clamp(threshold, 0.0, 0.99) * 255;
    for (int v = 0; v < 256; ++v) bright[v] = uint8_t(v <= t ? 0 : std::lround((v - t) * 255 / (255 - t)));
    const double sigma = std::clamp(amount, 0.0, 1.0) * height / 20.0;
    const size_t n = size_t(width) * height;
    // screen(a, b) = a + b - ab; mixed with a by k: a + k * (b - ab), b - ab >= 0
    auto screen = [mixK](int a, int b) { return uint8_t(a + ((b - (a * b + 127) / 255) * mixK + 128) / 256); };
    if (sigma < 1) { // no blur: the picture screened with itself
        for (size_t i = 0; i < n * 4; i += 4)
            for (int c = 0; c < 3; ++c) rgba[i + c] = screen(rgba[i + c], bright[rgba[i + c]]);
        return;
    }
    // The glow is soft anyway: blur a picture reduced by f (block means), enlarge it again bilinearly
    const int f = std::clamp(int(sigma / 3), 2, 16);
    const int sw = (width + f - 1) / f, sh = (height + f - 1) / f;
    std::vector<uint8_t> small(size_t(sw) * sh * 3);
    {
        std::vector<uint32_t> acc(size_t(sw) * 3);
        for (int by = 0; by < sh; ++by) {
            std::fill(acc.begin(), acc.end(), 0);
            const int y1 = std::min(height, (by + 1) * f);
            for (int y = by * f; y < y1; ++y) {
                const uint8_t* row = rgba + size_t(y) * width * 4;
                for (int x = 0; x < width; ++x)
                    for (int c = 0; c < 3; ++c) acc[size_t(x / f) * 3 + c] += bright[row[x * 4 + c]];
            }
            for (int bx = 0; bx < sw; ++bx) {
                const uint32_t count = uint32_t(std::min(width, (bx + 1) * f) - bx * f) * uint32_t(y1 - by * f);
                for (int c = 0; c < 3; ++c) small[(size_t(by) * sw + bx) * 3 + c] = uint8_t((acc[size_t(bx) * 3 + c] + count / 2) / count);
            }
        }
    }
    blur(small.data(), sw, sh, 3, sigma / f);
    // Bilinear: per output column the source column and weight (0..256); two horizontally enlarged source rows
    std::vector<int> x0(width), wx(width);
    for (int x = 0; x < width; ++x) {
        const double sx = std::clamp((x + 0.5) / f - 0.5, 0.0, double(sw - 1));
        x0[x] = std::min(int(sx), std::max(0, sw - 2));
        wx[x] = sw > 1 ? int(std::lround((sx - x0[x]) * 256)) : 0;
    }
    std::vector<uint16_t> rowA(size_t(width) * 3), rowB(size_t(width) * 3); // 8.8 fixed point
    int haveA = -1, haveB = -1;
    auto widen = [&](int sy, std::vector<uint16_t>& out) {
        const uint8_t* s = small.data() + size_t(sy) * sw * 3;
        const int next = sw > 1 ? 3 : 0;
        for (int x = 0; x < width; ++x) {
            const uint8_t* p = s + size_t(x0[x]) * 3;
            for (int c = 0; c < 3; ++c) out[size_t(x) * 3 + c] = uint16_t(p[c] * (256 - wx[x]) + p[c + next] * wx[x]);
        }
    };
    for (int y = 0; y < height; ++y) {
        const double sy = std::clamp((y + 0.5) / f - 0.5, 0.0, double(sh - 1));
        const int y0 = std::min(int(sy), std::max(0, sh - 2)), y1 = std::min(y0 + 1, sh - 1);
        const int wy = sh > 1 ? int(std::lround((sy - y0) * 256)) : 0;
        if (haveA != y0) {
            if (haveB == y0) std::swap(rowA, rowB), std::swap(haveA, haveB);
            else widen(y0, rowA), haveA = y0;
        }
        if (haveB != y1) widen(y1, rowB), haveB = y1;
        uint8_t* row = rgba + size_t(y) * width * 4;
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 3; ++c) {
                const size_t i = size_t(x) * 3 + c;
                const int b = int((uint32_t(rowA[i]) * uint32_t(256 - wy) + uint32_t(rowB[i]) * uint32_t(wy) + 32768) >> 16);
                row[x * 4 + c] = screen(row[x * 4 + c], b);
            }
    }
}

void halftone(uint8_t* rgba, int width, int height, double dot, double cyan, double magenta, double yellow)
{
    if (!rgba || width <= 0 || height <= 0) return;
    // Cell size relative to the picture height (same look in preview and export); at 1080 lines as the frei0r plugin
    // (dot 0.4 = 11.3 px, it used fixed pixels)
    const float cell = std::max(2.0f, float(std::clamp(dot, 0.0, 1.0) * height / 38.2));
    const double angles[3] = {cyan, magenta, yellow};
    // Per channel: the rotated grid of cells over the picture and the dot radius of every cell (pixels + 0.5, the
    // antialiased edge), from the ink at the cell's center (cyan = 1 - red …)
    struct Grid {
        float ca, sa;  // rotation
        float u0, v0;  // grid coordinate of the picture corner's cell row/column 0 (cell units)
        int cols, rows;
        std::vector<float> radius;
    } grids[3];
    for (int ch = 0; ch < 3; ++ch) {
        Grid& g = grids[ch];
        const double a = angles[ch] * 2 * kPi;
        g.ca = float(std::cos(a)), g.sa = float(std::sin(a));
        float umin = 1e9f, umax = -1e9f, vmin = 1e9f, vmax = -1e9f;
        for (const auto& [x, y] : {std::pair{0.0f, 0.0f}, {float(width), 0.0f}, {0.0f, float(height)},
                                   {float(width), float(height)}}) {
            const float u = (g.ca * x + g.sa * y) / cell, v = (-g.sa * x + g.ca * y) / cell;
            umin = std::min(umin, u), umax = std::max(umax, u), vmin = std::min(vmin, v), vmax = std::max(vmax, v);
        }
        g.u0 = std::floor(umin) - 1, g.v0 = std::floor(vmin) - 1;
        g.cols = int(std::ceil(umax) - g.u0) + 3, g.rows = int(std::ceil(vmax) - g.v0) + 3;
        g.radius.resize(size_t(g.cols) * g.rows);
        for (int j = 0; j < g.rows; ++j)
            for (int i = 0; i < g.cols; ++i) {
                const float cu = g.u0 + i + 0.5f, cv = g.v0 + j + 0.5f;
                const int sx = std::clamp(int(std::lround((g.ca * cu - g.sa * cv) * cell)), 0, width - 1);
                const int sy = std::clamp(int(std::lround((g.sa * cu + g.ca * cv) * cell)), 0, height - 1);
                const float ink = 1.0f - rgba[(size_t(sy) * width + sx) * 4 + ch] / 255.0f;
                // dot radius ~ ink: dots touch at half ink, full ink covers the cell
                g.radius[size_t(j) * g.cols + i] = ink * cell + 0.5f;
            }
    }
    // Draw every dot into an ink plane per channel: rows of the circle, the inside filled, the antialiased edge
    // pixels computed (coverage = radius + 0.5 - distance); overlapping dots take the larger ink
    const size_t n = size_t(width) * height;
    std::vector<uint8_t> ink(n * 3, 0);
    for (int ch = 0; ch < 3; ++ch) {
        const Grid& g = grids[ch];
        uint8_t* plane = ink.data() + n * ch;
        for (int j = 0; j < g.rows; ++j)
            for (int i = 0; i < g.cols; ++i) {
                const float R = g.radius[size_t(j) * g.cols + i]; // radius + 0.5
                if (R <= 0.5f) continue;                            // no ink
                const float cu = g.u0 + i + 0.5f, cv = g.v0 + j + 0.5f;
                const float cx = (g.ca * cu - g.sa * cv) * cell, cy = (g.sa * cu + g.ca * cv) * cell;
                const int ya = std::max(0, int(std::ceil(cy - R))), yb = std::min(height - 1, int(std::floor(cy + R)));
                for (int y = ya; y <= yb; ++y) {
                    const float dy = y - cy;
                    const float outer2 = R * R - dy * dy;
                    if (outer2 <= 0) continue;
                    const float xo = std::sqrt(outer2);
                    const float inner2 = R >= 1 ? (R - 1) * (R - 1) - dy * dy : -1;
                    const float xi = inner2 > 0 ? std::sqrt(inner2) : -1;
                    uint8_t* row = plane + size_t(y) * width;
                    const int xa = std::max(0, int(std::ceil(cx - xo))), xb = std::min(width - 1, int(std::floor(cx + xo)));
                    int ca = xb + 1, cb = xb; // full ink between ca and cb
                    if (xi >= 0) {
                        ca = std::max(xa, int(std::ceil(cx - xi)));
                        cb = std::min(xb, int(std::floor(cx + xi)));
                        if (ca <= cb) std::memset(row + ca, 255, size_t(cb - ca + 1));
                    }
                    auto edge = [&](int x) {
                        const float dx = x - cx;
                        const float cov = std::min(1.0f, R - std::sqrt(dx * dx + dy * dy));
                        if (cov > 0) row[x] = std::max(row[x], uint8_t(cov * 255.0f + 0.5f));
                    };
                    if (ca > cb) { // no full part in this row
                        for (int x = xa; x <= xb; ++x) edge(x);
                    } else {
                        for (int x = xa; x < ca; ++x) edge(x);
                        for (int x = cb + 1; x <= xb; ++x) edge(x);
                    }
                }
            }
    }
    for (size_t i = 0; i < n; ++i)
        for (int ch = 0; ch < 3; ++ch) // the dots are black in their channel, between them the picture stays
            rgba[i * 4 + ch] = uint8_t((rgba[i * 4 + ch] * (255 - ink[n * ch + i]) + 127) / 255);
}

namespace {

// The grain of project pixel `i` (row-major index in the project-scale picture), channel c: -3069..3069
inline void grain(uint32_t i, uint32_t seed, int u[3])
{
    const uint32_t h1 = mix(i * 2654435761U ^ seed), h2 = mix(h1 ^ 0x68e31da4U), h3 = mix(h2 ^ 0x1b873593U);
    for (int c = 0; c < 3; ++c) {
        const int sh = c * 10;
        u[c] = 2 * int(((h1 >> sh) & 1023) + ((h2 >> sh) & 1023) + ((h3 >> sh) & 1023)) - 3069;
    }
}

// The project pixels [from, to) one picture pixel p covers at `scale` picture pixels per project pixel (at least one)
inline void covered(int p, double scale, int& from, int& to)
{
    from = int(std::floor(p / scale + 1e-9));
    to = std::max(from + 1, int(std::floor((p + 1) / scale + 1e-9)));
}

} // namespace

void noise(uint8_t* rgba, int width, int height, double amount, uint32_t seed, double scale)
{
    if (!rgba || width <= 0 || height <= 0 || amount <= 0) return;
    // Sum of three uniform values per channel (close to a Gaussian, like film grain); standard deviation 125 levels
    // per 1.0 of amount, as the frei0r plugin. u = -3069..3069 (odd steps), up to ±375 * amount levels
    const int k = int(std::lround(std::clamp(amount, 0.0, 1.0) * 375.0 * 65536 / 3069));
    if (!(scale > 0) || std::abs(scale - 1.0) < 1e-6) { // one grain per pixel
        const size_t n = size_t(width) * height;
        for (size_t i = 0; i < n; ++i, rgba += 4) {
            int u[3];
            grain(uint32_t(i), seed, u);
            for (int c = 0; c < 3; ++c) rgba[c] = uint8_t(std::clamp(rgba[c] + ((u[c] * k + 32768) >> 16), 0, 255));
        }
        return;
    }
    // Grain of the project pixels: the picture's width in project pixels numbers them as at scale 1
    const int pw = std::max(1, int(std::lround(width / scale)));
    std::vector<int> x0(size_t(width) + 1), x1(size_t(width) + 1);
    for (int x = 0; x < width; ++x) covered(x, scale, x0[x], x1[x]);
    for (int y = 0; y < height; ++y) {
        int y0 = 0, y1 = 0;
        covered(y, scale, y0, y1);
        uint8_t* row = rgba + size_t(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            long sum[3] = {0, 0, 0};
            int n = 0;
            for (int py = y0; py < y1; ++py)
                for (int px = x0[x]; px < x1[x]; ++px, ++n) {
                    int u[3];
                    grain(uint32_t(int64_t(py) * pw + px), seed, u);
                    for (int c = 0; c < 3; ++c) sum[c] += u[c];
                }
            for (int c = 0; c < 3; ++c) {
                const int u = int(std::lround(double(sum[c]) / n));
                row[x * 4 + c] = uint8_t(std::clamp(row[x * 4 + c] + ((u * k + 32768) >> 16), 0, 255));
            }
        }
    }
}

void scanlines(uint8_t* rgba, int width, int height, double scale)
{
    if (!rgba || width <= 0 || height <= 0) return;
    if (!(scale > 0) || std::abs(scale - 1.0) < 1e-6) { // every other pixel row
        for (int y = 1; y < height; y += 2) {
            uint8_t* row = rgba + size_t(y) * width * 4;
            for (int x = 0; x < width; ++x)
                for (int c = 0; c < 3; ++c) row[x * 4 + c] >>= 1;
        }
        return;
    }
    // Every other project row: a pixel row gets the share of odd project rows it covers at half brightness
    for (int y = 0; y < height; ++y) {
        const double top = y / scale, bottom = (y + 1) / scale;
        double dark = 0;
        for (int p = int(std::floor(top)); p < bottom; ++p)
            if (p % 2 == 1) dark += std::min<double>(bottom, p + 1) - std::max<double>(top, p);
        const double share = dark / (bottom - top);
        if (share <= 1e-6) continue;
        const int f = int(std::lround((1.0 - 0.5 * share) * 256)); // 128 = half: a full dark row is >> 1
        uint8_t* row = rgba + size_t(y) * width * 4;
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < 3; ++c) row[x * 4 + c] = uint8_t((row[x * 4 + c] * f) >> 8);
    }
}

void noSync(uint8_t* rgba, int width, int height, double offset)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const int shift = int(std::clamp(offset, 0.0, 1.0) * height) % height;
    if (shift == 0) return;
    // The picture rolled up by `shift` lines, its top coming in again from the bottom (like the frei0r plugin)
    const size_t line = size_t(width) * 4;
    std::vector<uint8_t> top(rgba, rgba + size_t(shift) * line);
    std::memmove(rgba, rgba + size_t(shift) * line, size_t(height - shift) * line);
    std::memcpy(rgba + size_t(height - shift) * line, top.data(), top.size());
}

void gradient(uint8_t* rgba, int width, int height, const GradientParams& p)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const int mode = Blend::modeIndex(p.blend); // unknown or empty name: normal
    const float sx = float(p.startX * width), sy = float(p.startY * height);
    const float dx = float(p.endX * width) - sx, dy = float(p.endY * height) - sy;
    const float len2 = std::max(1e-6f, dx * dx + dy * dy);
    const float off = float(std::clamp(p.offset, 0.0, 0.999));
    // As in the frei0r plugin (old projects look the same): the end color and opacity sit at the start point
    const float c0[4] = {p.endColor.redF(), p.endColor.greenF(), p.endColor.blueF(), float(p.endOpacity)};
    const float c1[4] = {p.startColor.redF(), p.startColor.greenF(), p.startColor.blueF(), float(p.startOpacity)};
    for (int y = 0; y < height; ++y) {
        uint8_t* row = rgba + size_t(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            const float px = x - sx, py = y - sy;
            float t = p.radial ? std::sqrt((px * px + py * py) / len2) : (px * dx + py * dy) / len2;
            t = std::clamp((t - off) / (1 - off), 0.0f, 1.0f);
            float g[4];
            for (int c = 0; c < 4; ++c) g[c] = c0[c] + (c1[c] - c0[c]) * t;
            uint8_t* o = row + x * 4;
            const float a[3] = {o[0] / 255.0f, o[1] / 255.0f, o[2] / 255.0f};
            float out[3];
            if (mode == Blend::Saturate) { // saturate: only where the picture is not opaque
                const float share = std::min(g[3], 1.0f - o[3] / 255.0f);
                for (int c = 0; c < 3; ++c) out[c] = a[c] + g[c] * share;
                for (int c = 0; c < 3; ++c) o[c] = byte(out[c] * 255);
                continue;
            }
            Blend::pixel(mode, a, g, out);
            for (int c = 0; c < 3; ++c) o[c] = byte((a[c] + (out[c] - a[c]) * g[3]) * 255);
        }
    }
}

namespace {

// Minimum/maximum over 2r+1 neighbors along the rows of a plane, O(1) per pixel (van Herk / Gil-Werman: running
// extremes forward and backward within blocks of 2r+1)
void minMaxRows(uint8_t* plane, int w, int h, int r, bool grow)
{
    const int k = 2 * r + 1;
    const auto pick = [grow](uint8_t a, uint8_t b) { return grow ? std::max(a, b) : std::min(a, b); };
    const uint8_t pad = grow ? 0 : 255; // outside the picture: neutral for the operation
    std::vector<uint8_t> line(size_t(w) + 2 * r + k), fwd(line.size()), bwd(line.size());
    for (int y = 0; y < h; ++y) {
        uint8_t* row = plane + size_t(y) * w;
        std::fill(line.begin(), line.end(), pad);
        std::copy(row, row + w, line.begin() + r);
        const size_t n = line.size();
        for (size_t b0 = 0; b0 < n; b0 += size_t(k)) {
            const size_t b1 = std::min(n, b0 + size_t(k));
            fwd[b0] = line[b0];
            for (size_t i = b0 + 1; i < b1; ++i) fwd[i] = pick(fwd[i - 1], line[i]);
            bwd[b1 - 1] = line[b1 - 1];
            for (size_t i = b1 - 1; i > b0; --i) bwd[i - 1] = pick(bwd[i], line[i - 1]);
        }
        for (int x = 0; x < w; ++x) row[x] = pick(bwd[size_t(x)], fwd[size_t(x) + 2 * r]); // window x-r..x+r
    }
}

void transpose(const uint8_t* src, uint8_t* dst, int w, int h)
{
    constexpr int B = 32; // in tiles (cache)
    for (int y0 = 0; y0 < h; y0 += B)
        for (int x0 = 0; x0 < w; x0 += B)
            for (int y = y0; y < std::min(h, y0 + B); ++y)
                for (int x = x0; x < std::min(w, x0 + B); ++x) dst[size_t(x) * h + y] = src[size_t(y) * w + x];
}

// Square minimum (shrink) or maximum (grow) filter of radius r on a plane
void minMax(std::vector<uint8_t>& plane, int w, int h, int r, bool grow)
{
    std::vector<uint8_t> t(plane.size());
    minMaxRows(plane.data(), w, h, r, grow);
    transpose(plane.data(), t.data(), w, h);
    minMaxRows(t.data(), h, w, r, grow);
    transpose(t.data(), plane.data(), h, w);
}

} // namespace

void alphaOps(uint8_t* rgba, int width, int height, const AlphaParams& p)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const size_t n = size_t(width) * height;
    std::vector<uint8_t> in(n);
    for (size_t i = 0; i < n; ++i) in[i] = rgba[i * 4 + 3];
    std::vector<uint8_t> alpha = in;
    // Operation (ranges of the frei0r plugin's value: below 0.1 none, …); amount relative to the picture height
    const double op = p.operation;
    const int radius = std::max(1, int(std::lround(std::clamp(p.amount, 0.0, 1.0) * height / 72.0)));
    const auto soften = [&](double sigma) { blur(alpha.data(), width, height, 1, sigma); };
    if (op >= 0.1 && op < 0.25) { // shave: remove single pixels and thin hairs at the edge (opening by one pixel)
        minMax(alpha, width, height, 1, false);
        minMax(alpha, width, height, 1, true);
    } else if (op >= 0.25 && op < 0.35) {
        minMax(alpha, width, height, radius, false); // shrink hard
    } else if (op >= 0.35 && op < 0.5) {
        minMax(alpha, width, height, radius, false); // shrink soft
        soften(radius / 2.0);
    } else if (op >= 0.5 && op < 0.65) {
        minMax(alpha, width, height, radius, true); // grow hard
    } else if (op >= 0.65 && op < 0.75) {
        minMax(alpha, width, height, radius, true); // grow soft
        soften(radius / 2.0);
    } else if (op >= 0.75 && op < 0.9) { // threshold
        const int t = int(std::lround(std::clamp(p.threshold, 0.0, 1.0) * 255));
        for (uint8_t& a : alpha) a = a > t ? 255 : 0;
    } else if (op >= 0.9) {
        soften(radius); // blur
    }
    if (p.invert)
        for (uint8_t& a : alpha) a = uint8_t(255 - a);
    const std::vector<uint8_t>& shown = p.inputAlpha ? in : alpha;
    const double d = p.display;
    if (d < 0.1) { // the picture with the new alpha
        for (size_t i = 0; i < n; ++i) rgba[i * 4 + 3] = alpha[i];
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        uint8_t* o = rgba + i * 4;
        const uint8_t a = shown[i];
        if (d < 0.3) { // alpha as gray
            o[0] = o[1] = o[2] = a;
        } else if (d < 0.43) { // gray + red: the picture in gray, transparent parts red
            const int y = (o[0] * 54 + o[1] * 183 + o[2] * 19) >> 8;
            o[0] = uint8_t((y * a + 255 * (255 - a)) / 255);
            o[1] = o[2] = uint8_t(y * a / 255);
        } else { // selection on black / gray / white / checkers
            int bg;
            if (d < 0.57) bg = 0;
            else if (d < 0.71) bg = 128;
            else if (d < 0.9) bg = 255;
            else bg = ((i % width) / 16 + (i / width) / 16) % 2 ? 155 : 100;
            for (int c = 0; c < 3; ++c) o[c] = uint8_t((o[c] * a + bg * (255 - a)) / 255);
        }
        o[3] = 255;
    }
}

// ---- By effect id ----

namespace {

enum class Kind { Key, Glow, Halftone, Noise, Scanlines, NoSync, Gradient, Alpha };
struct Entry {
    const char* id;
    Kind kind;
};
constexpr Entry kEntries[] = {
    {"chromakey", Kind::Key},
    {"frei0r.glow", Kind::Glow},
    {"frei0r.colorhalftone", Kind::Halftone},
    {"frei0r.rgbnoise", Kind::Noise},
    {"frei0r.scanline0r", Kind::Scanlines},
    {"frei0r.nosync0r", Kind::NoSync},
    {"frei0r.cairogradient", Kind::Gradient},
    {"frei0r.alpha0ps_alpha0ps", Kind::Alpha},
};

const Entry* entry(const QString& id)
{
    for (const Entry& e : kEntries)
        if (id == QLatin1String(e.id)) return &e;
    return nullptr;
}

} // namespace

bool apply(const QString& effectId, uint8_t* img, int w, int h, const Params& params, int64_t frameNo, double scale)
{
    const Entry* e = entry(effectId);
    if (!e) return false;
    struct Get {
        const Params& p;
        double num(const char* name, double def) const { return p.has && p.has(name) ? p.num(name) : def; }
        bool flag(const char* name, bool def) const { return p.has && p.has(name) ? p.num(name) > 0.5 : def; }
        QColor color(const char* name, const QColor& def) const { return p.has && p.has(name) ? p.color(name) : def; }
        QString text(const char* name, const char* def) const
        {
            return p.has && p.has(name) ? p.text(name) : QString::fromUtf8(def);
        }
    } c{params};
    switch (e->kind) {
    case Kind::Key: {
        KeyParams p;
        p.color = c.color("0", p.color);
        p.tolerance = c.num("1", p.tolerance);
        p.softness = c.num("softness", p.softness);
        p.spill = c.num("spill", p.spill);
        p.spillRange = c.num("spill_range", p.spillRange);
        p.spillEdge = c.num("spill_edge", p.spillEdge);
        key(img, w, h, p);
        break;
    }
    case Kind::Glow: glow(img, w, h, c.num("0", 0), c.num("strength", 1.0), c.num("threshold", 0.0)); break;
    case Kind::Halftone: halftone(img, w, h, c.num("0", 0.4), c.num("1", 0.3), c.num("2", 0.45), c.num("3", 0.25)); break;
    case Kind::Noise:
        // a new pattern every frame, the same one for the same frame (preview = export)
        noise(img, w, h, c.num("0", 0.2), mix(uint32_t(frameNo) * 0x9e3779b9U + 1), scale);
        break;
    case Kind::Scanlines: scanlines(img, w, h, scale); break;
    case Kind::NoSync: noSync(img, w, h, c.num("0", 0)); break;
    case Kind::Gradient: {
        GradientParams p;
        p.radial = c.text("0", "gradient_linear") == QLatin1String("gradient_radial");
        p.startColor = c.color("1", p.startColor);
        p.startOpacity = c.num("2", p.startOpacity);
        p.endColor = c.color("3", p.endColor);
        p.endOpacity = c.num("4", p.endOpacity);
        p.startX = c.num("5", p.startX);
        p.startY = c.num("6", p.startY);
        p.endX = c.num("7", p.endX);
        p.endY = c.num("8", p.endY);
        p.offset = c.num("9", p.offset);
        p.blend = c.text("10", "normal");
        gradient(img, w, h, p);
        break;
    }
    case Kind::Alpha: {
        AlphaParams p;
        p.display = c.num("0", p.display);
        p.inputAlpha = c.flag("1", p.inputAlpha);
        p.operation = c.num("2", p.operation);
        p.threshold = c.num("3", p.threshold);
        p.amount = c.num("4", p.amount);
        p.invert = c.flag("5", p.invert);
        alphaOps(img, w, h, p);
        break;
    }
    }
    return true;
}

void gaussian(uint8_t* rgba, int w, int h, double sigma)
{
    if (sigma < 0.5 || w <= 0 || h <= 0) return;
    const size_t n = size_t(w) * h;
    bool opaque = true;
    for (size_t i = 0; i < n && opaque; ++i) opaque = rgba[i * 4 + 3] == 255;
    if (opaque) {
        blur(rgba, w, h, 4, sigma);
        return;
    }
    // With transparency: blurred premultiplied (16 bit, so faint edges keep their colour), then straight again.
    // Straight, the colour of transparent pixels (black for a title's background) bled into the soft edge.
    std::vector<uint16_t> pm(n * 4);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = rgba + i * 4;
        const unsigned a = p[3];
        for (int c = 0; c < 3; ++c) pm[i * 4 + c] = uint16_t((p[c] * a * 257 + 127) / 255);
        pm[i * 4 + 3] = uint16_t(a * 257);
    }
    blur(pm.data(), w, h, 4, sigma);
    for (size_t i = 0; i < n; ++i) {
        uint8_t* p = rgba + i * 4;
        const unsigned a = pm[i * 4 + 3];
        const uint8_t a8 = uint8_t((a + 128) / 257);
        for (int c = 0; c < 3; ++c)
            p[c] = a8 ? uint8_t(std::min(255u, (pm[i * 4 + c] * 255u + a / 2) / std::max(1u, a))) : 0;
        p[3] = a8;
    }
}

void gaussianPlane(uint16_t* plane, int w, int h, double sigma)
{
    if (plane) blur(plane, w, h, 1, sigma);
}

bool isOwn(const QString& effectId) { return entry(effectId) != nullptr; }

// ---- Keyer and matte operations of the compositing nodes ----

void lumaKey(uint8_t* rgba, int width, int height, const LumaKeyParams& p)
{
    if (!rgba || width <= 0 || height <= 0) return;
    // Alpha per luma level (8-bit table, so the pixel loop stays integer only)
    const float low = float(std::clamp(p.low, 0.0, 1.0)), high = float(std::clamp(p.high, 0.0, 1.0));
    const float soft = float(std::clamp(p.soft, 0.0, 1.0));
    constexpr float eps = 1e-6f; // a level exactly at a threshold counts as inside
    uint8_t table[256];
    for (int v = 0; v < 256; ++v) {
        const float y = v / 255.0f;
        float a;
        if (y >= low - eps && y <= high + eps) a = 1;
        else if (soft <= 0) a = 0;
        else if (y < low) a = 1 - smoothstep(0, soft, low - y);
        else a = 1 - smoothstep(0, soft, y - high);
        if (high < low) a = 0; // empty range
        if (p.invert) a = 1 - a;
        table[v] = byte(255.0f * a);
    }
    const size_t n = size_t(width) * height;
    for (size_t i = 0; i < n; ++i, rgba += 4) {
        const int y = (rgba[0] * 54 + rgba[1] * 183 + rgba[2] * 19) >> 8; // Rec. 709 luma, weights add up to 256
        rgba[3] = uint8_t((rgba[3] * table[y] * 257 + 32896) >> 16);   // a * alpha / 255, rounded
    }
}

void matteMinMaxRows(uint8_t* plane, int width, int rows, int radius, bool grow)
{
    if (!plane || width <= 0 || rows <= 0 || radius <= 0) return;
    minMaxRows(plane, width, rows, radius, grow);
}

bool matteBlurRadii(double sigma, int radii[3])
{
    if (sigma < 0.5) return false;
    blurRadii(sigma, radii);
    return true;
}

void matteBoxRows(const uint8_t* src, uint8_t* dst, int width, int rows, int radius)
{
    if (src && dst && width > 0 && rows > 0) boxRows(src, dst, width, rows, 1, std::min(radius, width));
}

void matteBoxCols(const uint8_t* src, uint8_t* dst, int width, int height, int x0, int x1, int radius)
{
    // boxCols on the columns x0..x1 only (same sums and rounding, so the bands together give blur()'s picture)
    x0 = std::max(0, x0), x1 = std::min(width, x1);
    if (!src || !dst || x1 <= x0 || height <= 0) return;
    const int r = std::min(radius, height);
    const int n = x1 - x0;
    const int div = 2 * r + 1;
    const uint32_t inv = (65536u + uint32_t(div) / 2) / uint32_t(div);
    std::vector<uint32_t> sum(size_t(n), 0);
    const auto row = [&](int y) { return src + size_t(std::clamp(y, 0, height - 1)) * width + x0; };
    for (int k = -r; k <= r; ++k) {
        const uint8_t* s = row(k);
        for (int i = 0; i < n; ++i) sum[size_t(i)] += s[i];
    }
    for (int y = 0; y < height; ++y) {
        uint8_t* d = dst + size_t(y) * width + x0;
        for (int i = 0; i < n; ++i) d[i] = uint8_t(std::min<uint32_t>(255, (sum[size_t(i)] * inv + 32768) >> 16));
        const uint8_t* add = row(y + r + 1);
        const uint8_t* sub = row(y - r);
        for (int i = 0; i < n; ++i) sum[size_t(i)] += uint32_t(add[i]) - sub[i];
    }
}

namespace {

// Change of a color by its chroma that takes the key's tint out (steps of 2 levels, as the keyer's spill)
struct DespillTable {
    QRgb color = 0;
    float amount = -1;
    std::vector<KeyEntry> entries;
    void build(const KeyGeometry& g, float a)
    {
        amount = a;
        entries.resize(size_t(kChroma) * kChroma);
        for (int i = 0; i < kChroma; ++i)
            for (int j = 0; j < kChroma; ++j) {
                float p = 0;
                g.chromaDistance(float(i - 128), float(j - 128), &p);
                KeyEntry& e = entries[size_t(i) * kChroma + j];
                e.alpha = 255;
                e.dr = e.dg = e.db = 0;
                if (p > 0) { // the whole share along the key's hue, brightness kept
                    const float f = a * p;
                    const float dR = -kCr * f * g.kr, dB = -kCb * f * g.kb;
                    const float dG = -(kR * dR + kB * dB) / kG;
                    e.dr = halfStep(dR), e.dg = halfStep(dG), e.db = halfStep(dB);
                }
            }
    }
};

} // namespace

void despill(uint8_t* rgba, int width, int height, const QColor& keyColor, double amount)
{
    if (!rgba || width <= 0 || height <= 0) return;
    const float a = float(std::clamp(amount, 0.0, 1.0));
    const KeyGeometry g(keyColor);
    if (a <= 0 || !g.chroma) return;
    thread_local DespillTable table;
    if (table.color != keyColor.rgb() || table.amount != a) {
        table.color = keyColor.rgb();
        table.build(g, a);
    }
    const KeyEntry* entries = table.entries.data();
    const size_t n = size_t(width) * height;
    for (size_t i = 0; i < n; ++i, rgba += 4) {
        const int r = rgba[0], gr = rgba[1], b = rgba[2];
        const KeyEntry e = entries[(chromaB(r, gr, b) + 128) * kChroma + chromaR(r, gr, b) + 128];
        rgba[0] = clampByte(r + 2 * e.dr);
        rgba[1] = clampByte(gr + 2 * e.dg);
        rgba[2] = clampByte(b + 2 * e.db);
    }
}

// ---- For the GPU path of the compositing nodes ----

bool keyTable(const KeyParams& p, uint8_t* out)
{
    static_assert(keyTableSide == kChroma && sizeof(KeyEntry) == 4);
    const KeyGeometry g(p.color);
    if (!g.chroma || !out) return false;
    const float inner = float(std::clamp(p.tolerance, 0.0, 1.0));
    const float outer = inner + float(std::clamp(p.softness, 0.0, 1.0));
    KeyTable table;
    table.build(g, inner, outer, float(std::clamp(p.spill, 0.0, 1.0)), float(std::clamp(p.spillRange, 0.0, 1.0)));
    std::memcpy(out, table.entries.data(), table.entries.size() * sizeof(KeyEntry));
    return true;
}

void lumaKeyTable(const LumaKeyParams& p, uint8_t out[256])
{
    // lumaKey() on the gray levels, opaque: luma of (v, v, v) is v, the alpha then the table entry itself
    uint8_t px[256 * 4];
    for (int v = 0; v < 256; ++v) px[v * 4] = px[v * 4 + 1] = px[v * 4 + 2] = uint8_t(v), px[v * 4 + 3] = 255;
    lumaKey(px, 256, 1, p);
    for (int v = 0; v < 256; ++v) out[v] = px[v * 4 + 3];
}

} // namespace VideoEffects
