// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/picture/HitTransitions.h"

#include "engine/picture/ParallelRows.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#define SCHNEIDI_HITS_SSE2 1
#include <emmintrin.h>
// AVX2 is compiled for its function only and picked at run time (GCC/Clang)
#if defined(__GNUC__)
#define SCHNEIDI_HITS_AVX2 1
#include <immintrin.h>
#endif
#endif

namespace Picture::Hits {

namespace {

// ---------- impact ----------

// The negatives have no colour: red would flash cyan
int negativeGrey(const uint8_t* p) { return 255 - ((54 * p[0] + 183 * p[1] + 19 * p[2] + 128) >> 8); }

// Both negatives at once with the contrast pushed, frames taking turns: the brighter one wins (both read as light on
// dark), or their difference (hard edges where they cross)
void impactOverlay(uint8_t* out, const uint8_t* a, const uint8_t* b, int w, int h, bool difference)
{
    const auto hard = [difference](int na, int nb) {
        const int v = difference ? std::abs(na - nb) : 255 - (255 - na) * (255 - nb) / 255;
        return std::clamp((v - 128) * 8 / 5 + (difference ? 150 : 112), 0, 255);
    };
    parallelRows(h, int64_t(w) * h, [=](int y0, int y1) {
        for (size_t p = size_t(y0) * w * 4; p < size_t(y1) * w * 4; p += 4) {
            const int aa = a[p + 3], ab = b[p + 3];
            const int both = aa * ab, onlyA = aa * (255 - ab), onlyB = ab * (255 - aa), sum = both + onlyA + onlyB;
            const int na = negativeGrey(a + p), nb = negativeGrey(b + p);
            const uint8_t v = sum ? uint8_t((hard(na, nb) * both + na * onlyA + nb * onlyB + sum / 2) / sum) : 0;
            out[p] = out[p + 1] = out[p + 2] = v;
            out[p + 3] = uint8_t((sum + 127) / 255);
        }
    });
}

void negative(uint8_t* out, const uint8_t* in, int w, int h)
{
    for (size_t p = 0, n = size_t(w) * h * 4; p < n; p += 4) {
        out[p] = out[p + 1] = out[p + 2] = in[p + 3] ? uint8_t(negativeGrey(in + p)) : 0;
        out[p + 3] = in[p + 3];
    }
}

// ---------- zoom, spin ----------

// Two pixels next to each other in one register weigh (256 - i, i) / 256
#if SCHNEIDI_HITS_SSE2
struct Weights {
    alignas(16) uint16_t w[256][8];
    Weights()
    {
        for (int i = 0; i < 256; ++i)
            for (int c = 0; c < 8; ++c) w[i][c] = uint16_t(c < 4 ? 256 - i : i);
    }
    __m128i operator[](int i) const { return _mm_load_si128(reinterpret_cast<const __m128i*>(w[i])); }
};
const Weights kWeights;
#endif

// The picture premultiplied, and halved again and again: long smears read a smaller one, a few samples do. A pixel is
// one number with 16 bits per channel, so a sample blends all four at once.
struct Pyramid {
    struct Level { int w = 0, h = 0; std::unique_ptr<uint64_t[]> px; };
    std::vector<Level> levels;

    static uint64_t half(uint64_t v) { return (v >> 8) & 0x00ff00ff00ff00ffull; }
    static constexpr uint64_t kRound = 0x0080008000800080ull;

    // A sample always reads 2 x 2 pixels, at the last column and row with weight 0: one row and one pixel more
    static Level makeLevel(int w, int h)
    {
        Level l{w, h, std::unique_ptr<uint64_t[]>(new uint64_t[size_t(w) * (h + 1) + 1])};
        std::fill_n(l.px.get() + size_t(w) * h, w + 1, uint64_t(0));
        return l;
    }

    Pyramid(const uint8_t* rgba, int w, int h, int count)
    {
        levels.push_back(makeLevel(w, h));
        uint64_t* d = levels[0].px.get();
        parallelRows(h, int64_t(w) * h, [=](int y0, int y1) {
            size_t p = size_t(y0) * w;
            const size_t end = size_t(y1) * w;
            const auto one = [=](size_t i) {
                const uint8_t* q = rgba + i * 4;
                const uint32_t al = q[3];
                const auto pre = [al](uint32_t v) { return uint64_t(al == 255 ? v : (v * al + 127) / 255); };
                d[i] = pre(q[0]) | pre(q[1]) << 16 | pre(q[2]) << 32 | uint64_t(al) << 48;
            };
#if SCHNEIDI_HITS_SSE2
            const __m128i zero = _mm_setzero_si128(), alpha = _mm_set1_epi32(int(0xff000000u));
            for (; p + 4 <= end; p += 4) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rgba + p * 4));
                if (_mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(v, alpha), alpha)) == 0xffff) {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + p), _mm_unpacklo_epi8(v, zero));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + p + 2), _mm_unpackhi_epi8(v, zero));
                } else {
                    for (size_t i = p; i < p + 4; ++i) one(i);
                }
            }
#endif
            for (; p < end; ++p) one(p);
        });
        while (int(levels.size()) < count && std::min(levels.back().w, levels.back().h) >= 8) {
            const Level& up = levels.back();
            Level l = makeLevel((up.w + 1) / 2, (up.h + 1) / 2);
            parallelRows(l.h, int64_t(l.w) * l.h, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    const uint64_t* r0 = up.px.get() + size_t(2 * y) * up.w;
                    const uint64_t* r1 = up.px.get() + size_t(std::min(2 * y + 1, up.h - 1)) * up.w;
                    uint64_t* o = l.px.get() + size_t(y) * l.w;
                    for (int x = 0; x < l.w; ++x) {
                        const int x0 = 2 * x, x1 = std::min(x0 + 1, up.w - 1);
                        o[x] = ((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 0x0002000200020002ull) >> 2) & 0x00ff00ff00ff00ffull;
                    }
                }
            });
            levels.push_back(std::move(l));
        }
    }

    // Beyond its edges the picture goes on mirrored; v and the result in 1/256 pixels, the result from a pixel's centre
    static int mirror(int v, int n)
    {
        const int size = n * 256;
        if (v < 0 || v >= size) {
            v %= 2 * size;
            if (v < 0) v += 2 * size;
            if (v >= size) v = 2 * size - 1 - v;
        }
        return std::clamp(v - 128, 0, size - 256);
    }

    // The picture between four pixels, fx and fy as mirror() gives them
    static uint64_t between(const Level& l, int fx, int fy)
    {
        const uint64_t* q = l.px.get() + size_t(fy >> 8) * l.w + (fx >> 8);
#if SCHNEIDI_HITS_SSE2
        const __m128i wx = kWeights[fx & 255], round = _mm_set1_epi16(128);
        const __m128i top = _mm_mullo_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q)), wx);
        const __m128i bottom = _mm_mullo_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q + l.w)), wx);
        __m128i v = _mm_add_epi16(_mm_unpacklo_epi64(top, bottom), _mm_unpackhi_epi64(top, bottom));
        v = _mm_mullo_epi16(_mm_srli_epi16(_mm_add_epi16(v, round), 8), kWeights[fy & 255]);
        v = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(v, _mm_unpackhi_epi64(v, v)), round), 8);
        return uint64_t(_mm_cvtsi128_si64(v));
#else
        const uint64_t ax = uint64_t(fx & 255), ay = uint64_t(fy & 255);
        const uint64_t top = half(q[0] * (256 - ax) + q[1] * ax + kRound);
        const uint64_t bottom = half(q[l.w] * (256 - ax) + q[l.w + 1] * ax + kRound);
        return half(top * (256 - ay) + bottom * ay + kRound);
#endif
    }

#if SCHNEIDI_HITS_AVX2
    // mirror() for one reflection at either edge; negative where the place is further out
    __attribute__((target("avx2"))) static __m256i fold8(__m256i v, int n)
    {
        v = _mm256_xor_si256(v, _mm256_srai_epi32(v, 31)); // -1 - v below 0
        v = _mm256_min_epi32(v, _mm256_sub_epi32(_mm256_set1_epi32(2 * n * 256 - 1), v));
        const __m256i inside = _mm256_max_epi32(_mm256_sub_epi32(v, _mm256_set1_epi32(128)), _mm256_setzero_si256());
        return _mm256_or_si256(_mm256_min_epi32(inside, _mm256_set1_epi32(n * 256 - 256)), _mm256_srai_epi32(v, 31));
    }

    // addLine() eight at a time; returns how many are done
    __attribute__((target("avx2"))) static int addLine8(const Level& l, float k, uint64_t* sum, int count, float dx, float x0,
                                                       float cx, float ox, float y0, float cy, float oy)
    {
        const __m256 vk = _mm256_set1_ps(k), vx0 = _mm256_set1_ps(x0), vcx = _mm256_set1_ps(cx), vox = _mm256_set1_ps(ox);
        const __m256 vy0 = _mm256_set1_ps(y0), vcy = _mm256_set1_ps(cy), voy = _mm256_set1_ps(oy);
        const __m256 eight = _mm256_set1_ps(8);
        const __m256i round = _mm256_set1_epi16(128);
        __m256 vd = _mm256_add_ps(_mm256_set1_ps(dx), _mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7));
        int i = 0;
        for (; i + 8 <= count; i += 8, vd = _mm256_add_ps(vd, eight)) {
            const __m256i px = _mm256_cvttps_epi32(
                _mm256_mul_ps(_mm256_add_ps(_mm256_add_ps(vx0, _mm256_mul_ps(vcx, vd)), vox), vk));
            const __m256i py = _mm256_cvttps_epi32(
                _mm256_mul_ps(_mm256_add_ps(_mm256_add_ps(vy0, _mm256_mul_ps(vcy, vd)), voy), vk));
            const __m256i mx = fold8(px, l.w), my = fold8(py, l.h);
            alignas(32) int fx[8], fy[8];
            _mm256_store_si256(reinterpret_cast<__m256i*>(fx), mx);
            _mm256_store_si256(reinterpret_cast<__m256i*>(fy), my);
            if (_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_or_si256(mx, my)))) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(fx), px);
                _mm256_store_si256(reinterpret_cast<__m256i*>(fy), py);
                for (int j = 0; j < 8; ++j) fx[j] = mirror(fx[j], l.w), fy[j] = mirror(fy[j], l.h);
            }
            // Two samples at once, one in each half of the registers
            __m256i two[4];
            for (int j = 0; j < 4; ++j) {
                const int a = 2 * j, b = a + 1;
                const uint64_t* qa = l.px.get() + size_t(fy[a] >> 8) * l.w + (fx[a] >> 8);
                const uint64_t* qb = l.px.get() + size_t(fy[b] >> 8) * l.w + (fx[b] >> 8);
                const auto* wa = kWeights.w;
                const __m256i wx = _mm256_loadu2_m128i(reinterpret_cast<const __m128i*>(wa[fx[b] & 255]),
                                                       reinterpret_cast<const __m128i*>(wa[fx[a] & 255]));
                const __m256i wy = _mm256_loadu2_m128i(reinterpret_cast<const __m128i*>(wa[fy[b] & 255]),
                                                       reinterpret_cast<const __m128i*>(wa[fy[a] & 255]));
                const __m256i top = _mm256_mullo_epi16(_mm256_loadu2_m128i(reinterpret_cast<const __m128i*>(qb),
                                                                           reinterpret_cast<const __m128i*>(qa)), wx);
                const __m256i bottom = _mm256_mullo_epi16(_mm256_loadu2_m128i(reinterpret_cast<const __m128i*>(qb + l.w),
                                                                              reinterpret_cast<const __m128i*>(qa + l.w)), wx);
                __m256i v = _mm256_add_epi16(_mm256_unpacklo_epi64(top, bottom), _mm256_unpackhi_epi64(top, bottom));
                v = _mm256_mullo_epi16(_mm256_srli_epi16(_mm256_add_epi16(v, round), 8), wy);
                v = _mm256_add_epi16(_mm256_add_epi16(v, _mm256_unpackhi_epi64(v, v)), round);
                two[j] = _mm256_srli_epi16(v, 8); // the sample in the lower number of each half
            }
            for (int j = 0; j < 2; ++j) {
                const __m256i v = _mm256_permute4x64_epi64(_mm256_unpacklo_epi64(two[2 * j], two[2 * j + 1]), 0xd8);
                __m256i* d = reinterpret_cast<__m256i*>(sum + i + 4 * j);
                _mm256_storeu_si256(d, _mm256_add_epi64(_mm256_loadu_si256(d), v));
            }
        }
        return i;
    }
#endif

    // Adds a line of samples to sum[0..count): the i-th at (x0 + cx * (dx + i) + ox, y0 + cy * (dx + i) + oy) (pixels of
    // level 0, centres at .5)
    void addLine(uint64_t* sum, int count, int level, float dx, float x0, float cx, float ox, float y0, float cy, float oy) const
    {
        const Level& l = levels[size_t(level)];
        const float k = 256.0f / float(1 << level);
        int i = 0;
#if SCHNEIDI_HITS_AVX2
        static const bool avx2 = __builtin_cpu_supports("avx2");
        if (avx2) i = addLine8(l, k, sum, count, dx, x0, cx, ox, y0, cy, oy);
#endif
#if SCHNEIDI_HITS_SSE2
        const __m128 vk = _mm_set1_ps(k), vx0 = _mm_set1_ps(x0), vcx = _mm_set1_ps(cx), vox = _mm_set1_ps(ox);
        const __m128 vy0 = _mm_set1_ps(y0), vcy = _mm_set1_ps(cy), voy = _mm_set1_ps(oy), four = _mm_set1_ps(4);
        __m128 vd = _mm_add_ps(_mm_set1_ps(dx + float(i)), _mm_setr_ps(0, 1, 2, 3));
        // mirror() for one reflection at either edge; further out (rare) one by one
        const auto fold = [](__m128i v, int n, bool& far) {
            const __m128i last = _mm_set1_epi32(n * 256 - 1);
            v = _mm_xor_si128(v, _mm_srai_epi32(v, 31)); // -1 - v below 0
            const __m128i over = _mm_cmpgt_epi32(v, last);
            const __m128i back = _mm_sub_epi32(_mm_set1_epi32(2 * n * 256 - 1), v);
            v = _mm_or_si128(_mm_and_si128(over, back), _mm_andnot_si128(over, v));
            far = far || _mm_movemask_ps(_mm_castsi128_ps(v)) != 0;
            v = _mm_sub_epi32(v, _mm_set1_epi32(128));
            v = _mm_andnot_si128(_mm_srai_epi32(v, 31), v);
            const __m128i end = _mm_set1_epi32(n * 256 - 256), past = _mm_cmpgt_epi32(v, end);
            return _mm_or_si128(_mm_and_si128(past, end), _mm_andnot_si128(past, v));
        };
        for (; i + 4 <= count; i += 4, vd = _mm_add_ps(vd, four)) {
            const __m128i px = _mm_cvttps_epi32(_mm_mul_ps(_mm_add_ps(_mm_add_ps(vx0, _mm_mul_ps(vcx, vd)), vox), vk));
            const __m128i py = _mm_cvttps_epi32(_mm_mul_ps(_mm_add_ps(_mm_add_ps(vy0, _mm_mul_ps(vcy, vd)), voy), vk));
            bool far = false;
            alignas(16) int fx[4], fy[4];
            _mm_store_si128(reinterpret_cast<__m128i*>(fx), fold(px, l.w, far));
            _mm_store_si128(reinterpret_cast<__m128i*>(fy), fold(py, l.h, far));
            if (far) {
                _mm_store_si128(reinterpret_cast<__m128i*>(fx), px);
                _mm_store_si128(reinterpret_cast<__m128i*>(fy), py);
                for (int j = 0; j < 4; ++j) fx[j] = mirror(fx[j], l.w), fy[j] = mirror(fy[j], l.h);
            }
            for (int j = 0; j < 4; ++j) sum[i + j] += between(l, fx[j], fy[j]);
        }
#endif
        for (; i < count; ++i) {
            const float d = dx + float(i);
            sum[i] += between(l, mirror(int((x0 + cx * d + ox) * k), l.w), mirror(int((y0 + cy * d + oy) * k), l.h));
        }
    }
};

struct Pose {
    double zoom = 0; // log of the scale
    double turn = 0; // radians, clockwise
};

constexpr double kNear = 0.95, kFar = 0.55; // log scale at the cut: 2.6 times as large, 0.58 times as large
constexpr double kTurn = 80 * std::numbers::pi / 180;
constexpr double kTurnZoom = 0.25;          // a turning picture comes closer: less of the mirrored surroundings

// Where the picture is `away` (0 = in place, 1 = at the cut); the old one leaves in the direction the new one arrives
Pose poseAt(const TransitionStyle& st, bool old, double away)
{
    Pose p;
    if (st.isZoom()) {
        const bool nearer = (st.type == TransitionType::ZoomIn) == old;
        p.zoom = away * (nearer ? kNear : -kFar);
    } else {
        const bool clockwise = (st.type == TransitionType::SpinRight) == old;
        p.turn = away * (clockwise ? kTurn : -kTurn);
        p.zoom = away * kTurnZoom;
    }
    return p;
}

constexpr int kSamples = 16, kSteps = 240;

int levelFor(double spacing)
{
    int level = 0;
    for (; spacing > std::numbers::sqrt2; spacing /= 2) ++level;
    return level;
}

// The scale and turn at step k of the shutter's time
Pose stepPose(const Smear& s, int k)
{
    const double t = (k + 0.5) / kSteps;
    return {s.zoom + s.dZoom * t, s.turn + s.dTurn * t};
}

void movePicture(uint8_t* out, const uint8_t* in, int w, int h, const TransitionStyle& st, const Moment& m)
{
    const Smear way = smearAt(st, m, w, h);
    const double smear = way.perPixel, widest = way.widest;
    const double longest = smear * std::hypot(w, h) / 2 / kSamples;
    struct Step { float c, s; }; // output -> picture around the middle
    std::vector<Step> steps(kSteps);
    for (int k = 0; k < kSteps; ++k) {
        const Pose p = stepPose(way, k);
        const double scale = std::exp(-p.zoom);
        steps[size_t(k)] = {float(scale * std::cos(p.turn)), float(scale * std::sin(p.turn))};
    }
    const Pyramid pyramid(in, w, h, way.levels);
    const int top = int(pyramid.levels.size()) - 1;
    // How a pixel is smeared depends only on the length of its path: rings around the middle with the same number of
    // samples and the same level, so a row is a few stretches and each of them a plain loop
    struct Ring { double end; int n, level; }; // paths up to `end`
    std::vector<Ring> rings;
    const auto ring = [&](double end, int n) {
        const double from = rings.empty() ? 0 : rings.back().end;
        if (end <= from) return;
        const int level = std::min(top, levelFor(std::max((from + end) / 2 / n, widest)));
        if (!rings.empty() && rings.back().n == n && rings.back().level == level) rings.back().end = end;
        else rings.push_back({end, n, level});
    };
    for (int n = 1; n <= kSamples; ++n) {
        const double last = n < kSamples ? 2.0 * n : std::max(2.0 * n, longest * kSamples) + 1;
        for (double spacing = std::numbers::sqrt2; spacing * n < last; spacing *= 2) ring(spacing * n, n);
        ring(last, n);
    }
    const auto rows = [&](int y0, int y1, std::vector<uint64_t>& sums) {
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = out + size_t(y) * w * 4;
            const float dy = float(y) + 0.5f - float(h) / 2;
            const auto offset = [w](int x) { return float(x) + 0.5f - float(w) / 2; };
            const auto ringAt = [&](int x) {
                const float dx = offset(x);
                const double path = smear * std::sqrt(double(dx * dx + dy * dy));
                size_t r = 0;
                while (r + 1 < rings.size() && path > rings[r].end) ++r;
                return r;
            };
            for (int x = 0; x < w;) {
                // Where the ring ends: the path gets shorter up to the middle of the row and longer after it
                const size_t r = ringAt(x);
                int same = x, other = x < w / 2 ? w / 2 : w;
                if (ringAt(other - 1) == r) same = other - 1;
                while (other - same > 1) {
                    const int mid = (same + other) / 2;
                    (ringAt(mid) == r ? same : other) = mid;
                }
                const int count = same + 1 - x, n = rings[r].n;
                std::fill_n(sums.begin(), count, uint64_t(0)); // (16 samples of 8 bits stay within 16)
                for (int k = 0; k < n; ++k) {
                    const Step& s = steps[size_t((2 * k + 1) * kSteps / (2 * n))];
                    pyramid.addLine(sums.data(), count, rings[r].level, offset(x), float(w) / 2, s.c, s.s * dy,
                                    float(h) / 2, -s.s, s.c * dy);
                }
                const uint32_t whole = uint32_t(n) * 255;
                const uint64_t inverse = (uint64_t(1) << 34) / whole + 1; // exact for all sums of 16 samples
                uint8_t* d = row + size_t(x) * 4;
                for (int i = 0; i < count; ++i, d += 4) {
                    const uint64_t sum = sums[size_t(i)];
                    const uint32_t alpha = uint32_t(sum >> 48);
                    for (int c = 0; c < 3; ++c) {
                        const uint32_t v = (uint32_t(sum >> (16 * c)) & 0xffff) * 255 + alpha / 2;
                        if (alpha == whole) d[c] = uint8_t((v * inverse) >> 34);
                        else d[c] = alpha == 0 ? 0 : uint8_t(std::min(255u, v / alpha));
                    }
                    d[3] = alpha == whole ? 255 : uint8_t((alpha * 255 + whole / 2) / whole);
                }
                x += count;
            }
        }
    };
    // In small portions, whoever is free takes the next: rows cost unequal time, and in the preview several frames are
    // made at once, so a fixed share waits for the thread that got no core
    constexpr int kPortion = 16;
    std::atomic<int> next{0};
    parallelRows((h + kPortion - 1) / kPortion, int64_t(w) * h * 8, [&](int, int) {
        std::vector<uint64_t> sums(static_cast<size_t>(w));
        for (int y = kPortion * next++; y < h; y = kPortion * next++) rows(y, std::min(h, y + kPortion), sums);
    });
}

// ---------- glitch ----------

// 0..1 from a few numbers, the same everywhere (no random generator: a frame never depends on another one)
double noise(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t x = a * 0x9e3779b1u ^ b * 0x85ebca77u ^ c * 0xc2b2ae3du;
    x = (x ^ (x >> 15)) * 0x2c1b3c6du;
    x = (x ^ (x >> 12)) * 0x297a2d39u;
    return double(x ^ (x >> 15)) / 4294967296.0;
}

void glitch(uint8_t* out, const uint8_t* a, const uint8_t* b, int w, int h, const Moment& m)
{
    const bool old = m.beforeCut();
    // A new pattern 30 times a second at most; strongest at the cut
    const int hold = std::max(1, int(std::lround(m.fps / 30)));
    const int fromCut = old ? (m.cut - 1 - m.i) / hold : (m.i - m.cut) / hold;
    const int side = std::max(1, (old ? m.cut : m.len - m.cut) / hold);
    const double power = std::clamp(1.0 - double(fromCut) / side, 0.15, 1.0);
    const uint32_t tick = uint32_t(old ? 100 + fromCut : 200 + fromCut);

    const uint8_t* own = old ? a : b;
    const uint8_t* other = old ? b : nullptr;
    if (!own) own = other;
    if (!own) {
        std::memset(out, 0, size_t(w) * h * 4);
        return;
    }
    // Strips in shares of the height: the same tear at every size
    double top = 0;
    for (uint32_t strip = 0; top < 1; ++strip) {
        const double r = noise(tick, strip, 1);
        const double bottom = std::min(1.0, top + 0.012 + 0.16 * r * r);
        const int y0 = int(std::lround(top * h)), y1 = int(std::lround(bottom * h));
        const bool torn = noise(tick, strip, 2) < 0.25 + 0.5 * power;
        const double shift = torn ? (noise(tick, strip, 3) * 2 - 1) * 0.22 * power : 0;
        const double split = (torn ? 0.012 + 0.03 * noise(tick, strip, 4) : 0.008) * power;
        const uint8_t* src = other && torn && noise(tick, strip, 5) < 0.35 * power ? other : own;
        const int move = int(std::lround(shift * w)), apart = int(std::lround(split * w));
        const auto start = [w](int by) { return ((-by % w) + w) % w; };
        for (int y = y0; y < y1; ++y) {
            const uint8_t* s = src + size_t(y) * w * 4;
            uint8_t* d = out + size_t(y) * w * 4;
            int red = start(move + apart), green = start(move), blue = start(move - apart); // torn off here, on there
            for (int x = 0; x < w; ++x, d += 4) {
                const uint8_t* r = s + size_t(red) * 4;
                const uint8_t* g = s + size_t(green) * 4;
                const uint8_t* b = s + size_t(blue) * 4;
                if (++red == w) red = 0;
                if (++green == w) green = 0;
                if (++blue == w) blue = 0;
                const int al = std::max({r[3], g[3], b[3]});
                if (al == 255 && (r[3] & g[3] & b[3]) == 255) {
                    d[0] = r[0], d[1] = g[1], d[2] = b[2];
                } else {
                    d[0] = al ? uint8_t(r[0] * r[3] / al) : 0;
                    d[1] = al ? uint8_t(g[1] * g[3] / al) : 0;
                    d[2] = al ? uint8_t(b[2] * b[3] / al) : 0;
                }
                d[3] = uint8_t(al);
            }
        }
        top = bottom;
    }
}

} // namespace

Smear smearAt(const TransitionStyle& st, const Moment& m, int w, int h)
{
    const bool old = m.beforeCut();
    // Speed: the first half of an in/in_out curve before the cut, the second half of an out/in_out one after it.
    // Gentler than Generators::ease: of its cube the first two of five frames stand still
    const bool eased = st.ease == MotionEase::InOut || st.ease == (old ? MotionEase::In : MotionEase::Out);
    const auto away = [&](double frame) {
        const double x = std::clamp(old ? frame / m.cut : (m.len - frame) / (m.len - m.cut), 0.0, 1.5);
        return eased ? std::pow(x, 2.2) : x;
    };
    // The shutter is open around the middle of the frame: at 50 % for 1.4 frames, at 100 % for twice that. Longer for
    // the picture that is far away: it moves less, and the smear hides that its surroundings are mirrored
    const bool far = st.isZoom() && (st.type == TransitionType::ZoomIn) != old;
    const double open = (far ? 2.4 : 1.4) * std::clamp(st.blur, 0.0, 100.0) / 100;
    const Pose p0 = poseAt(st, old, away(m.i + 0.5 - open)), p1 = poseAt(st, old, away(m.i + 0.5 + open));
    Smear s{p0.zoom, p0.turn, p1.zoom - p0.zoom, p1.turn - p0.turn};
    s.widest = std::max(std::exp(-stepPose(s, 0).zoom), std::exp(-stepPose(s, kSteps - 1).zoom));
    s.perPixel = std::hypot(s.dZoom, s.dTurn) * s.widest;
    const int needed = levelFor(std::max(s.perPixel * std::hypot(w, h) / 2 / kSamples, s.widest)) + 1;
    for (; s.levels < needed && std::min(w, h) >= 8; ++s.levels) w = (w + 1) / 2, h = (h + 1) / 2;
    return s;
}

bool showsOld(const TransitionStyle&, const Moment& m) { return m.beforeCut(); }

bool showsNew(const TransitionStyle& st, const Moment& m)
{
    return !m.beforeCut() || st.type == TransitionType::Impact || st.type == TransitionType::Glitch;
}

void render(uint8_t* out, const uint8_t* a, const uint8_t* b, int w, int h, const TransitionStyle& st, const Moment& m)
{
    const uint8_t* own = m.beforeCut() ? a : b;
    const size_t bytes = size_t(w) * h * 4;
    if (st.type == TransitionType::Glitch) {
        glitch(out, a, b, w, h, m);
    } else if (st.type == TransitionType::Impact) {
        const bool settled = !m.beforeCut() && m.i - m.cut >= std::max(1, (m.len - m.cut) / 2);
        if (m.beforeCut() && a && b) impactOverlay(out, a, b, w, h, (m.cut - m.i) % 2 == 0);
        else if (!own && !(own = a ? a : b)) std::memset(out, 0, bytes);
        else if (settled) std::memcpy(out, own, bytes);
        else negative(out, own, w, h);
    } else if (own) {
        movePicture(out, own, w, h, st, m);
    } else {
        std::memset(out, 0, bytes);
    }
}

} // namespace Picture::Hits
