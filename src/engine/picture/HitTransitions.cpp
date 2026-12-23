// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/picture/HitTransitions.h"

#include "engine/picture/ParallelRows.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <vector>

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

// The picture premultiplied, and halved again and again: long smears read a smaller one, a few samples do. A pixel is
// one number with 16 bits per channel, so a sample blends all four at once.
struct Pyramid {
    struct Level { int w = 0, h = 0; std::vector<uint64_t> px; };
    std::vector<Level> levels;

    static uint64_t half(uint64_t v) { return (v >> 8) & 0x00ff00ff00ff00ffull; }
    static constexpr uint64_t kRound = 0x0080008000800080ull;

    Pyramid(const uint8_t* rgba, int w, int h, int count)
    {
        levels.resize(1);
        levels[0].w = w;
        levels[0].h = h;
        levels[0].px.resize(size_t(w) * h);
        uint64_t* d = levels[0].px.data();
        parallelRows(h, int64_t(w) * h, [=](int y0, int y1) {
            for (size_t p = size_t(y0) * w; p < size_t(y1) * w; ++p) {
                const uint8_t* q = rgba + p * 4;
                const uint32_t al = q[3];
                const auto pre = [al](uint32_t v) { return uint64_t(al == 255 ? v : (v * al + 127) / 255); };
                d[p] = pre(q[0]) | pre(q[1]) << 16 | pre(q[2]) << 32 | uint64_t(al) << 48;
            }
        });
        while (int(levels.size()) < count && std::min(levels.back().w, levels.back().h) >= 8) {
            const Level& up = levels.back();
            Level l;
            l.w = (up.w + 1) / 2;
            l.h = (up.h + 1) / 2;
            l.px.resize(size_t(l.w) * l.h);
            for (int y = 0; y < l.h; ++y) {
                const uint64_t* r0 = up.px.data() + size_t(2 * y) * up.w;
                const uint64_t* r1 = up.px.data() + size_t(std::min(2 * y + 1, up.h - 1)) * up.w;
                for (int x = 0; x < l.w; ++x) {
                    const int x0 = 2 * x, x1 = std::min(x0 + 1, up.w - 1);
                    l.px[size_t(y) * l.w + x] =
                        ((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 0x0002000200020002ull) >> 2) & 0x00ff00ff00ff00ffull;
                }
            }
            levels.push_back(std::move(l));
        }
    }

    // The picture at (x, y) (pixels of level 0, centres at .5); beyond its edges it goes on mirrored
    uint64_t at(float x, float y, int level) const
    {
        const Level& l = levels[size_t(level)];
        const float k = 256.0f / float(1 << level);
        const auto mirror = [](int v, int n) { // in 1/256 pixels
            const int size = n * 256;
            if (v < 0 || v >= size) {
                v %= 2 * size;
                if (v < 0) v += 2 * size;
                if (v >= size) v = 2 * size - 1 - v;
            }
            return std::clamp(v - 128, 0, size - 256);
        };
        const int fx = mirror(int(x * k), l.w), fy = mirror(int(y * k), l.h);
        const uint64_t ax = uint64_t(fx & 255), ay = uint64_t(fy & 255);
        const uint64_t* q = l.px.data() + size_t(fy >> 8) * l.w + (fx >> 8);
        const size_t dx = ax ? 1 : 0, dy = ay ? size_t(l.w) : 0; // (whole pixels: the last one has no neighbour)
        const uint64_t top = half(q[0] * (256 - ax) + q[dx] * ax + kRound);
        const uint64_t bottom = half(q[dy] * (256 - ax) + q[dy + dx] * ax + kRound);
        return half(top * (256 - ay) + bottom * ay + kRound);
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

void movePicture(uint8_t* out, const uint8_t* in, int w, int h, const TransitionStyle& st, const Moment& m)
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

    constexpr int kSamples = 16, kSteps = 240;
    struct Step { float c, s; }; // output -> picture around the middle
    std::vector<Step> steps(kSteps);
    double widest = 0;
    for (int k = 0; k < kSteps; ++k) {
        const double t = (k + 0.5) / kSteps;
        const double scale = std::exp(-(p0.zoom + (p1.zoom - p0.zoom) * t)), turn = p0.turn + (p1.turn - p0.turn) * t;
        steps[size_t(k)] = {float(scale * std::cos(turn)), float(scale * std::sin(turn))};
        widest = std::max(widest, scale);
    }
    // How far a point moves in the picture, per pixel of distance from the middle
    const double smear = std::hypot(p1.zoom - p0.zoom, p1.turn - p0.turn) * widest;
    const double longest = smear * std::hypot(w, h) / 2 / kSamples;
    const auto levelFor = [](double spacing) {
        int level = 0;
        for (; spacing > std::numbers::sqrt2; spacing /= 2) ++level;
        return level;
    };
    const Pyramid pyramid(in, w, h, levelFor(std::max(longest, widest)) + 1);
    const int top = int(pyramid.levels.size()) - 1;
    parallelRows(h, int64_t(w) * h * 8, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            uint8_t* d = out + size_t(y) * w * 4;
            const float dy = float(y) + 0.5f - float(h) / 2;
            for (int x = 0; x < w; ++x, d += 4) {
                const float dx = float(x) + 0.5f - float(w) / 2;
                const double path = smear * std::sqrt(double(dx * dx + dy * dy));
                const int n = std::clamp(int(std::ceil(path / 2)), 1, kSamples);
                const int level = std::min(top, levelFor(std::max(path / n, widest)));
                uint64_t sum = 0; // (16 samples of 8 bits stay within 16)
                for (int k = 0; k < n; ++k) {
                    const Step& s = steps[size_t((2 * k + 1) * kSteps / (2 * n))];
                    sum += pyramid.at(float(w) / 2 + s.c * dx + s.s * dy, float(h) / 2 - s.s * dx + s.c * dy, level);
                }
                const uint32_t alpha = uint32_t(sum >> 48), whole = uint32_t(n) * 255;
                for (int c = 0; c < 3; ++c) {
                    const uint32_t v = uint32_t(sum >> (16 * c)) & 0xffff;
                    d[c] = alpha == 0 ? 0 : uint8_t(std::min(255u, (v * 255 + alpha / 2) / alpha));
                }
                d[3] = uint8_t((alpha * 255 + whole / 2) / whole);
            }
        }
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
