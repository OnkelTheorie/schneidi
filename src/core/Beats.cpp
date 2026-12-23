// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Beats.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <tuple>
#include <utility>

namespace Beats {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kValueTime = 0.5; // a value's time: its middle (an attack lands in the value it falls into)

double valueTime(int i) { return (i + kValueTime) / kRate; }
double dB(double meanSquare) { return 10 * std::log10(meanSquare + 1e-12); }

// RBJ cookbook biquads, normalized
void design(double* c, double f, double q, int rate, bool high)
{
    const double w = 2 * kPi * f / rate, cw = std::cos(w), alpha = std::sin(w) / (2 * q), a0 = 1 + alpha;
    const double b0 = high ? (1 + cw) / 2 : (1 - cw) / 2;
    c[0] = b0 / a0;
    c[1] = (high ? -(1 + cw) : 1 - cw) / a0;
    c[2] = b0 / a0;
    c[3] = -2 * cw / a0;
    c[4] = (1 - alpha) / a0;
}

// An onset with its time (seconds), only where the onsets rise above their local mean
struct Hit {
    double t, w;
};

// Onsets above their local mean (+-0.4 s): the attacks stand out of a dense texture, a steady hiss does not count
std::vector<double> attacks(const std::vector<float>& onset)
{
    const int n = int(onset.size()), h = int(0.4 * kRate);
    std::vector<double> prefix(size_t(n) + 1, 0.0), x(size_t(n), 0.0);
    for (int i = 0; i < n; ++i) prefix[size_t(i) + 1] = prefix[size_t(i)] + onset[size_t(i)];
    for (int i = 0; i < n; ++i) {
        const int a = std::max(0, i - h), b = std::min(n, i + h + 1);
        x[size_t(i)] = std::max(0.0, onset[size_t(i)] - (prefix[size_t(b)] - prefix[size_t(a)]) / (b - a));
    }
    return x;
}

// r[L] = mean of x[i] * x[i + L], L = 0..maxLag
std::vector<double> autocorrelation(const std::vector<double>& x, int maxLag)
{
    const int n = int(x.size());
    std::vector<double> r(size_t(maxLag) + 1, 0.0);
    for (int L = 0; L <= maxLag && L < n; ++L) {
        double s = 0;
        for (int i = 0; i + L < n; ++i) s += x[size_t(i)] * x[size_t(i + L)];
        r[size_t(L)] = s / (n - L);
    }
    return r;
}

double at(const std::vector<double>& r, double lag)
{
    if (lag < 0 || lag >= double(r.size() - 1)) return 0;
    const int i = int(lag);
    const double f = lag - i;
    return r[size_t(i)] * (1 - f) + r[size_t(i) + 1] * f;
}

// Sub-bin position of a peak at i in a circular (or plain) histogram: parabola through the neighbours
double refine(const std::vector<double>& h, int i, bool circular)
{
    const int n = int(h.size());
    if (!circular && (i <= 0 || i >= n - 1)) return i;
    const double y0 = h[size_t((i - 1 + n) % n)], y1 = h[size_t(i)], y2 = h[size_t((i + 1) % n)];
    const double d = y0 - 2 * y1 + y2;
    if (d >= 0) return i;
    return i + std::clamp(0.5 * (y0 - y2) / d, -0.5, 0.5);
}

// The hits folded onto period p: histogram of their phase in bins of about `bin` seconds, smoothed circularly with a
// triangle of half width `smooth` seconds. Bin j is centred on phase (j + 0.5) * p / size.
std::vector<double> fold(const std::vector<Hit>& hits, double p, double bin, double smooth)
{
    const int n = std::max(8, int(std::lround(p / bin)));
    std::vector<double> h(size_t(n), 0.0);
    for (const Hit& x : hits) {
        const double ph = std::fmod(x.t, p) / p;
        h[size_t(std::min(n - 1, int(ph * n)))] += x.w;
    }
    const int k = std::max(0, int(std::lround(smooth / (p / n))));
    if (k == 0) return h;
    std::vector<double> out(size_t(n), 0.0);
    const double norm = double(k + 1) * (k + 1);
    for (int j = 0; j < n; ++j)
        for (int d = -k; d <= k; ++d) out[size_t(j)] += h[size_t((j + d + n) % n)] * (k + 1 - std::abs(d)) / norm;
    return out;
}

double peakOf(const std::vector<double>& h) { return *std::max_element(h.begin(), h.end()); }

double median(std::vector<double> v)
{
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

double percentile(std::vector<double> v, double q)
{
    if (v.empty()) return 0;
    const size_t i = std::min(v.size() - 1, size_t(q * double(v.size())));
    std::nth_element(v.begin(), v.begin() + i, v.end());
    return v[i];
}

// How strong the onsets half a period after the strongest ones are, relative to them (above the histogram's
// median): about 1 = every second beat of a beat twice as fast is as strong, about 0 = only the strongest count
double halfRatio(const std::vector<Hit>& hits, double p)
{
    const std::vector<double> h = fold(hits, p, 0.0025, 0.008);
    const int n = int(h.size());
    const int top = int(std::max_element(h.begin(), h.end()) - h.begin());
    const double base = median(h), peak = h[size_t(top)] - base;
    if (peak <= 0) return 0;
    double half = 0;
    for (int d = -3; d <= 3; ++d) half = std::max(half, h[size_t((top + n / 2 + d + n) % n)]);
    return std::max(0.0, half - base) / peak;
}

// Period (seconds) from the autocorrelation: the best of four multiples summed, then refined over the peaks at all
// multiples up to the end of r
double coarsePeriod(const std::vector<double>& r, const Options& o)
{
    const double lo = 60.0 * kRate / o.maxBpm, hi = 60.0 * kRate / o.minBpm;
    double best = -1, lag = 0;
    for (double L = lo; L <= hi; L += 0.05) {
        double s = 0;
        for (int k = 1; k <= 4; ++k) s += at(r, k * L);
        if (s > best) {
            best = s;
            lag = L;
        }
    }
    // Peaks near k * lag: least squares through the origin (a peak at a far multiple pins the period finely)
    double sxy = 0, sxx = 0;
    for (int k = 1; (k + 0.5) * lag < double(r.size()) - 2; ++k) {
        const int c = int(std::lround(k * lag)), w = 3;
        int top = c;
        for (int i = std::max(1, c - w); i <= std::min(int(r.size()) - 2, c + w); ++i)
            if (r[size_t(i)] > r[size_t(top)]) top = i;
        if (top == c - w || top == c + w) continue; // no peak there, only a slope
        const double pos = refine(r, top, false);
        sxy += k * pos;
        sxx += double(k) * k;
    }
    return (sxx > 0 ? sxy / sxx : lag) / kRate;
}

// The period near p whose fold over the whole signal is sharpest (a fixed grid: a period off by 0.01 % drifts by a
// beat over a few minutes, so this pins it down)
double finePeriod(const std::vector<Hit>& hits, double p, double duration)
{
    // Steps small enough that the drift over the signal changes by less than ~3 ms per step
    const double step = std::clamp(0.003 / std::max(1.0, duration), 2e-6, 1e-4);
    double best = -1, out = p;
    for (double s = -0.004; s <= 0.004; s += step) {
        const double q = p * (1 + s);
        const double v = peakOf(fold(hits, q, 0.0025, 0.008));
        if (v > best) {
            best = v;
            out = q;
        }
    }
    return out;
}

// Phase of the beats of period p: the peak of both folds together (an off-beat with a sharp attack does not win over a
// louder beat); with `near` >= 0 the peak within a tenth of a beat of that phase
double phaseOf(const std::vector<Hit>& hits, const std::vector<Hit>& loud, double p, double near = -1)
{
    std::vector<double> h = fold(hits, p, 0.001, 0.006);
    const std::vector<double> hl = fold(loud, p, 0.001, 0.006);
    const double mh = peakOf(h), ml = peakOf(hl);
    for (size_t j = 0; j < h.size() && j < hl.size(); ++j) h[j] = h[j] / mh + (ml > 0 ? hl[j] / ml : 0);
    int top = int(std::max_element(h.begin(), h.end()) - h.begin());
    if (near >= 0) {
        const int n = int(h.size()), at = int(near / p * n), reach = n / 10;
        top = (at % n + n) % n;
        for (int d = -reach; d <= reach; ++d)
            if (const int j = ((at + d) % n + n) % n; h[size_t(j)] > h[size_t(top)]) top = j;
    }
    const double pos = refine(h, top, true);
    return std::fmod((pos + 0.5) * p / double(h.size()) + p, p);
}

// 0..1: how much of the onsets sit on one grid of period p
double sharpness(const std::vector<Hit>& hits, double p)
{
    const std::vector<double> c = fold(hits, p, 0.0025, 0.008);
    const double peak = peakOf(c), mean = std::accumulate(c.begin(), c.end(), 0.0) / double(c.size());
    return peak + mean > 0 ? std::clamp((peak - mean) / (peak + mean), 0.0, 1.0) : 0.0;
}

// Octaves of a period: twice as fast when every second beat of it is about as loud as the others (Tekk: a kick on
// every beat), half as fast when those are much quieter (an off-beat bass or hi-hat, however sharp its attack)
double octave(const std::vector<Hit>& loud, double p, const Options& o)
{
    bool faster = false;
    while (60.0 / (p / 2) <= o.maxBpm * 1.001 && halfRatio(loud, p) >= 0.5) {
        p /= 2;
        faster = true;
    }
    if (!faster && 60.0 / (2 * p) >= o.minBpm * 0.999 && halfRatio(loud, 2 * p) < 0.3) p *= 2;
    return p;
}

// Changes of the sound between the `w` units before u and the `w` units from u on, summed over the features (a
// pattern that repeats every w units does not count), only where they peak
std::vector<double> novelty(const std::vector<const std::vector<double>*>& features, int w)
{
    const int n = features.empty() ? 0 : int(features[0]->size());
    std::vector<double> nov(size_t(n), 0.0);
    for (const std::vector<double>* f : features) {
        std::vector<double> prefix(size_t(n) + 1, 0.0);
        for (int i = 0; i < n; ++i) prefix[size_t(i) + 1] = prefix[size_t(i)] + (*f)[size_t(i)];
        for (int u = w; u + w <= n; ++u) {
            const double after = prefix[size_t(u + w)] - prefix[size_t(u)];
            const double before = prefix[size_t(u)] - prefix[size_t(u - w)];
            nov[size_t(u)] += std::abs(after - before) / w;
        }
    }
    std::vector<double> peaks(size_t(n), 0.0);
    for (int u = 1; u + 1 < n; ++u)
        if (nov[size_t(u)] > 0 && nov[size_t(u)] >= nov[size_t(u - 1)] && nov[size_t(u)] > nov[size_t(u + 1)])
            peaks[size_t(u)] = nov[size_t(u)];
    return peaks;
}

// Levels in dB with a floor (silence must not count as a huge change)
std::vector<double> floored(std::vector<double> v, double range)
{
    if (v.empty()) return v;
    const double top = *std::max_element(v.begin(), v.end());
    for (double& x : v) x = std::max(x, top - range);
    return v;
}

// Sum of `v` per residue of the index modulo m
std::vector<double> perResidue(const std::vector<double>& v, int m)
{
    std::vector<double> s(size_t(m), 0.0);
    for (size_t i = 0; i < v.size(); ++i) s[i % size_t(m)] += v[i];
    return s;
}

// Best residue and how clearly it wins over the second best (0..1)
std::pair<int, double> bestResidue(const std::vector<double>& s)
{
    const int best = int(std::max_element(s.begin(), s.end()) - s.begin());
    double second = 0;
    for (int i = 0; i < int(s.size()); ++i)
        if (i != best) second = std::max(second, s[size_t(i)]);
    return {best, s[size_t(best)] > 0 ? std::clamp(1 - second / s[size_t(best)], 0.0, 1.0) : 0.0};
}

// ---- Sections: where the beat jumps or changes its tempo ----

// Beats at `at` + m * period
struct Line {
    double period = 0, at = 0;
    double next(double t) const { return at + std::ceil((t - at) / period - 1e-9) * period; } // the first one from t on
    double off(double t) const { return t - at - std::round((t - at) / period) * period; }     // from the nearest one
};
// A line and the seconds [from, to) it holds
struct Span {
    double from = 0, to = 0;
    Line line;
};

constexpr double kJump = 26;    // what a jump costs the path, in beat strengths (a clear beat brings 4 to 8, a missing one -2)
constexpr double kStep = 1.5;   // a tempo step of kTempoStep
constexpr double kTempoStep = 0.0025;
constexpr int kTempoSteps = 14; // each way: 3.5 %
constexpr double kStraight = 0.03; // seconds a line may miss the beats it holds
constexpr int kLeastBeats = 12; // of a section
constexpr double kClear = 2;    // mean strength of the beats of a section at least (beats: 2.5 to 8, random attacks: below 1.7)

// How strong a beat at each value would be: attacks of any loudness and rises of the level, each against its mean over
// the seconds around, above what is expected of any place (0)
std::vector<float> strength(const std::vector<double>& x, const std::vector<double>& rise)
{
    const int n = int(x.size()), h = 4 * kRate;
    std::vector<float> out(size_t(n), 0.f);
    for (const std::vector<double>* v : {&x, &rise}) {
        std::vector<double> prefix(size_t(n) + 1, 0.0);
        for (int i = 0; i < n; ++i) prefix[size_t(i) + 1] = prefix[size_t(i)] + (*v)[size_t(i)];
        const double floor = 0.15 * prefix.back() / n + 1e-15;
        for (int i = 0; i < n; ++i) {
            const int a = std::max(0, i - h), b = std::min(n, i + h + 1);
            double s = 0;
            for (int d = -2; d <= 2; ++d)
                if (i + d >= 0 && i + d < n) s += (*v)[size_t(i + d)] * (3 - std::abs(d));
            s /= 9 * std::max(floor, (prefix[size_t(b)] - prefix[size_t(a)]) / (b - a));
            out[size_t(i)] += float(std::min(s, 5.0) - 1);
        }
    }
    return out;
}

float strengthAt(const std::vector<float>& y, double t)
{
    const int i = int(t * kRate);
    return i >= 0 && i < int(y.size()) ? y[size_t(i)] : -2.f;
}

// The path of the beat through the song: per piece of time `cell` one of many lines (a phase of 5 ms steps at a tempo
// near one of `periods`), the strengths of its beats summed. A step to the next tempo keeps the beat where it is; a
// jump goes to any line. Returned: runs without a jump, as the times of their beats
std::vector<std::vector<double>> follow(const std::vector<float>& y, const std::vector<double>& periods, double cell)
{
    struct Tempo {
        double period;
        int first, count, down, up; // states; tempos next to it (-1 = none)
    };
    std::vector<Tempo> tempos;
    std::vector<int> tempoOf;
    for (double p : periods) {
        const int steps = tempos.empty() ? kTempoSteps : kTempoSteps / 3; // (a drift is followed around the song's tempo only)
        for (int j = -steps; j <= steps; ++j) {
            const double q = p * (1 + j * kTempoStep);
            const int count = std::max(1, int(std::lround(q * kRate))), me = int(tempos.size());
            tempos.push_back({q, int(tempoOf.size()), count, j > -steps ? me - 1 : -1, j < steps ? me + 1 : -1});
            tempoOf.insert(tempoOf.end(), size_t(count), me);
        }
    }
    const int states = int(tempoOf.size()), cells = int(double(y.size()) / kRate / cell);
    const auto line = [&](int s) {
        const Tempo& t = tempos[size_t(tempoOf[size_t(s)])];
        return Line{t.period, (s - t.first + kValueTime) / kRate};
    };
    // The state of tempo t whose beat lies at `beat`
    const auto stateAt = [&](const Tempo& t, double beat) {
        const double in = beat - std::floor(beat / t.period) * t.period;
        return t.first + std::min(t.count - 1, int(in * kRate));
    };
    std::vector<float> now(size_t(states), 0.f), before;
    std::vector<unsigned char> came(size_t(states) * size_t(cells), 0); // 0 = same line, 1/2 = slower/faster one, 3 = jump
    std::vector<int> bestAt(size_t(cells), 0);
    for (int c = 0; c < cells; ++c) {
        before = now;
        const int best = int(std::max_element(before.begin(), before.end()) - before.begin());
        bestAt[size_t(c)] = best;
        const float jump = before[size_t(best)] - float(kJump);
        const double t0 = c * cell, t1 = t0 + cell;
        for (const Tempo& t : tempos) {
            const float weight = float(t.period / cell);
            const double base = std::floor(t0 / t.period) * t.period;
            const Tempo *down = t.down >= 0 ? &tempos[size_t(t.down)] : nullptr, *up = t.up >= 0 ? &tempos[size_t(t.up)] : nullptr;
            int d = 0, u = 0; // states next to this one: one 5 ms step on with every phase
            bool passed = true;
            for (int i = 0; i < t.count; ++i) {
                const int s = t.first + i;
                double beat = base + (i + kValueTime) / kRate;
                const bool early = beat < t0;
                if (early) beat += t.period;
                if (i == 0 || early != passed) {
                    if (down) d = stateAt(*down, beat);
                    if (up) u = stateAt(*up, beat);
                } else {
                    if (down && ++d == down->first + down->count) d = down->first;
                    if (up && ++u == up->first + up->count) u = up->first;
                }
                passed = early;
                float v = before[size_t(s)];
                unsigned char how = 0;
                if (c > 0) {
                    if (down && before[size_t(d)] - float(kStep) > v) v = before[size_t(d)] - float(kStep), how = 1;
                    if (up && before[size_t(u)] - float(kStep) > v) v = before[size_t(u)] - float(kStep), how = 2;
                    if (jump > v) v = jump, how = 3;
                }
                for (double b = beat; b < t1; b += t.period) v += strengthAt(y, b) * weight;
                now[size_t(s)] = v;
                came[size_t(c) * size_t(states) + size_t(s)] = how;
            }
        }
    }
    // Back from the best end
    std::vector<std::vector<double>> runs;
    if (cells == 0) return runs;
    int s = int(std::max_element(now.begin(), now.end()) - now.begin());
    std::vector<double> times;
    for (int c = cells - 1; c >= 0; --c) {
        const Line l = line(s);
        const double t0 = c * cell, beat = l.next(t0);
        std::vector<double> in;
        for (double b = beat; b < t0 + cell; b += l.period) in.push_back(b);
        for (auto it = in.rbegin(); it != in.rend(); ++it)
            if (times.empty() || times.back() - *it > 0.5 * l.period) times.push_back(*it); // (a beat on the edge of two cells)
        const int how = came[size_t(c) * size_t(states) + size_t(s)];
        const Tempo& t = tempos[size_t(tempoOf[size_t(s)])];
        if (how == 3 || c == 0) {
            std::reverse(times.begin(), times.end());
            runs.push_back(std::move(times));
            times.clear();
            s = bestAt[size_t(c)];
        } else if (how > 0) {
            s = stateAt(tempos[size_t(how == 1 ? t.down : t.up)], beat);
        }
    }
    std::reverse(runs.begin(), runs.end());
    return runs;
}

// Straight lines through the beats of a run, each as long as it holds them within `tolerance`
void straighten(const std::vector<double>& run, double period, std::vector<Span>& out)
{
    // Beats numbered (a gap at the edge of two cells counts as the beats it is long)
    std::vector<double> at, no;
    double k = 0;
    for (double t : run) {
        if (!at.empty()) k += std::max(1.0, std::round((t - at.back()) / period));
        at.push_back(t);
        no.push_back(k);
    }
    const int n = int(at.size());
    const auto fit = [&](int a, int b, Line* l) { // least squares over [a, b): the worst beat
        double mk = 0, mt = 0, skt = 0, skk = 0;
        for (int i = a; i < b; ++i) mk += no[size_t(i)], mt += at[size_t(i)];
        mk /= b - a, mt /= b - a;
        for (int i = a; i < b; ++i) {
            skt += (no[size_t(i)] - mk) * (at[size_t(i)] - mt);
            skk += (no[size_t(i)] - mk) * (no[size_t(i)] - mk);
        }
        const double q = skk > 0 ? skt / skk : period;
        *l = {q, mt - mk * q};
        double worst = 0;
        for (int i = a; i < b; ++i) worst = std::max(worst, std::abs(at[size_t(i)] - (l->at + no[size_t(i)] * q)));
        return worst;
    };
    for (int a = 0; a < n;) {
        // The longest piece from a on: doubling steps, then halving ones
        Line l{period, at[size_t(a)]}, tried;
        int good = std::min(n, a + kLeastBeats), step = kLeastBeats;
        fit(a, good, &l);
        while (step > 0 && good < n) {
            const int to = std::min(n, good + step);
            if (fit(a, to, &tried) <= kStraight * 0.7) good = to, l = tried, step *= 2;
            else if (step /= 2; step > 0 && step < 4) break;
        }
        if (n - good < kLeastBeats && good < n) { // a short rest: with this piece, or half and half
            if (fit(a, n, &tried) <= kStraight) good = n, l = tried;
            else if (n - a >= 2 * kLeastBeats) good = a + (n - a) / 2, fit(a, good, &l);
            else good = n, l = tried;
        }
        out.push_back({at[size_t(a)], good < n ? at[size_t(good)] : at[size_t(n) - 1] + period, l});
        a = good;
    }
}

// Attacks per frequency band on the phases of a line's beats, for comparing two stretches
constexpr int kProfileBands = AudioSync::kBands + 1, kPhases = 24;
using Profile = std::vector<double>; // kProfileBands * kPhases

struct Bands {
    std::vector<float> rise[kProfileBands]; // rises of the amplitude
    explicit Bands(const Values& v, int n)
    {
        for (int b = 0; b < kProfileBands; ++b) {
            std::vector<float>& out = rise[b];
            out.assign(size_t(n), 0.f);
            const auto level = [&](int i) {
                return std::sqrt(b == 0 ? v.bass[size_t(i)] : v.bands[size_t(i) * AudioSync::kBands + size_t(b) - 1]);
            };
            float a = 0, c = 0, d = 0;
            for (int i = 0; i < n; ++i) {
                const float now = level(i);
                if (i >= 3) out[size_t(i)] = std::max(0.f, now - (a + c + d) / 3);
                a = c, c = d, d = now;
            }
        }
    }
    Profile profile(const Line& l, double from, double to) const
    {
        Profile p(size_t(kProfileBands * kPhases), 0.0);
        const int a = std::max(0, int(from * kRate)), e = std::min(int(rise[0].size()), int(to * kRate));
        for (int b = 0; b < kProfileBands; ++b) {
            double* h = &p[size_t(b * kPhases)];
            for (int i = a; i < e; ++i) {
                const double ph = (valueTime(i) - l.at) / l.period;
                h[std::min(kPhases - 1, int((ph - std::floor(ph)) * kPhases))] += rise[b][size_t(i)];
            }
            // Per beat, above the usual of the band there
            const double base = median(std::vector<double>(h, h + kPhases)), beats = std::max(1.0, (to - from) / l.period);
            for (int i = 0; i < kPhases; ++i) h[i] = std::max(0.0, h[i] - 1.3 * base) / beats;
        }
        return p;
    }
};

// Did the sound move with the beat? `a` and `b`: the profiles before and after, each on its own line; `shift`: phases
// the new line lies after the old one. Per band: how much of its attacks after the jump lie where the old line had none,
// less how much of them the new line has none for (1 = all of it, 0 = both know them: hi-hats on the eighths). Attacks
// that only stop say nothing. The sum of the bands, or 0 where too few moved or only the bass did (one may set in on
// the off-beat while the kick is out)
double moved(const Profile& a, const Profile& b, int shift, const double song[kProfileBands])
{
    int yes = 0, no = 0;
    double sum = 0, above = 0;
    for (int f = 0; f < kProfileBands; ++f) {
        const double *x = &a[size_t(f * kPhases)], *y = &b[size_t(f * kPhases)];
        const double sx = std::accumulate(x, x + kPhases, 0.0), sy = std::accumulate(y, y + kPhases, 0.0);
        if (sy < 0.15 * song[f] || sx < 0.15 * song[f]) continue; // the band hardly plays on one side
        const double gain = sy > sx ? sx / sy : 1;
        const auto unknown = [&](int by) {
            double u = 0;
            for (int i = 0; i < kPhases; ++i) {
                const int at = ((i + by) % kPhases + kPhases) % kPhases;
                double known = 0;
                for (int d = -1; d <= 1; ++d) known = std::max(known, x[(at + d + kPhases) % kPhases]);
                u += std::max(0.0, y[i] * gain - known);
            }
            return u / (sy * gain);
        };
        const double gained = unknown(shift) - unknown(0);
        sum += gained;
        if (f >= 2) above = std::max(above, gained);
        if (gained > 0.25) ++yes;
        if (gained < -0.25) ++no;
    }
    return yes >= 2 && above >= 0.12 && yes >= 3 * no ? std::max(0.0, sum) : 0;
}

// The song's stretches with a grid each, in time order; one (or none) = the grid `base` holds the song
std::vector<Span> findSpans(const Values& v, const std::vector<double>& x, const std::vector<Hit>& hits, const std::vector<Hit>& loud,
                            const std::vector<float>& y, const Line& base, const Options& o)
{
    const int n = int(x.size());
    const double duration = double(n) / kRate;
    const auto sumOn = [&](const Line& l, double from, double to) {
        double s = 0;
        for (double t = l.next(from); t < to; t += l.period) s += strengthAt(y, t);
        return s;
    };
    const auto meanOn = [&](const Line& l, double from, double to) { return sumOn(l, from, to) / std::max(1.0, (to - from) / l.period); };
    const auto part = [](const std::vector<Hit>& all, double from, double to) {
        const auto before = [](const Hit& h, double t) { return h.t < t; };
        return std::vector<Hit>(std::lower_bound(all.begin(), all.end(), from, before), std::lower_bound(all.begin(), all.end(), to, before));
    };

    // The tempo of a stretch: 0 = none that is clear, or one of `known`. Of its octaves the one next to `like`
    const auto tempoOf = [&](double from, double to, const std::vector<double>& known, double clear, double like) {
        const std::vector<double> cut(x.begin() + int(from * kRate), x.begin() + std::min(n, int(to * kRate)));
        const std::vector<Hit> h = part(hits, from, to), l = part(loud, from, to);
        if (h.size() < 8 || l.size() < 8) return 0.0;
        const int lag = std::min(int(cut.size()) - 1, std::max(int(std::ceil(4 * 60.0 * kRate / o.minBpm)) + 4, 4 * kRate));
        double q = octave(l, finePeriod(h, coarsePeriod(autocorrelation(cut, lag), o), to - from), o);
        double strong = meanOn({q, phaseOf(h, l, q)}, from, to);
        for (const double k : {0.5, 2.0}) { // (where it holds the beats too)
            if (60 / (q * k) < o.minBpm * 0.999 || 60 / (q * k) > o.maxBpm * 1.001) continue;
            if (std::abs(std::log(q * k / like)) >= std::abs(std::log(q / like))) continue;
            if (const double other = meanOn({q * k, phaseOf(h, l, q * k)}, from, to); other > 0.85 * strong) {
                q *= k, strong = other;
                break;
            }
        }
        for (double p : known) // (half or double: the same beats counted another way, a feel and no change of the tempo)
            for (double k : {1.0, 2.0, 0.5})
                if (std::abs(q / (p * k) - 1) < kTempoSteps * kTempoStep) return 0.0;
        return strong >= clear ? q : 0.0;
    };

    // A tempo 3:2 or 2:3 of the song's never leaves a stretch weak: every second beat still falls on one. Taken only when
    // some 12 s are clearly on the one and others as clearly on the other; a tempo misread as 2/3 is that everywhere,
    // a syncopated part is not. 0 = none
    const auto threeToTwo = [&] {
        const double w = 8, hop = 4;
        const auto best = [&](double q, int a, int b) { // the mean strength of the best phase
            const int bins = std::max(1, int(std::lround(q * kRate)));
            std::vector<float> sum(size_t(bins), 0.f);
            const double turn = 1 / (q * kRate);
            double place = turn / 2; // (the middle of a value: a period of whole values stays in its bins)
            for (int i = a; i < b; ++i, place += turn) {
                if (place >= 1) place -= 1;
                sum[size_t(std::min(bins - 1, int(place * bins)))] += y[size_t(i)];
            }
            return double(*std::max_element(sum.begin(), sum.end())) / std::max(1.0, (b - a) * turn);
        };
        for (const double k : {2.0 / 3, 1.5}) {
            const double q = base.period * k;
            if (60 / q > o.maxBpm * 1.001 || 60 / q < o.minBpm * 0.999) continue;
            int mine = 0, others = 0, mineMost = 0, othersMost = 0;
            double from = 0;
            for (double t = 0; t + w <= duration; t += hop) {
                const int a = int(t * kRate), b = std::min(n, int((t + w) * kRate));
                double own = 0, other = 0;
                for (int d = -3; d <= 3; ++d) {
                    own = std::max(own, best(base.period * (1 + 0.01 * d), a, b));
                    other = std::max(other, best(q * (1 + 0.01 * d), a, b));
                }
                mine = own > other + 1.5 && own > kClear ? mine + 1 : 0;
                others = other > own + 1.5 && other > kClear ? others + 1 : 0;
                mineMost = std::max(mineMost, mine);
                if (others > othersMost) othersMost = others, from = t - (others - 1) * hop;
            }
            if (mineMost < 2 || othersMost < 2) continue;
            const double found = tempoOf(from, std::min(duration, from + w + std::min(othersMost - 1, 8) * hop), {base.period}, kClear, q);
            if (found > 0 && std::abs(found / q - 1) < kTempoSteps * kTempoStep) return found;
        }
        return 0.0;
    };

    // The path; stretches it finds no beat in may have a tempo of their own (another song): looked for there, then again
    std::vector<double> periods{base.period};
    if (const double other = threeToTwo(); other > 0) periods.push_back(other);
    std::vector<Span> spans;
    std::vector<std::pair<double, double>> tried;
    double budget = 100 + duration / 2; // for looking at stretches (the cost grows with the square of their seconds)
    for (int round = 0; round < 4; ++round) {
        const std::vector<std::vector<double>> runs = follow(y, periods, base.period);
        spans.clear();
        for (const std::vector<double>& run : runs) {
            if (run.empty()) continue;
            const double step = run.size() > 1 ? median([&] {
                std::vector<double> d;
                for (size_t i = 1; i < run.size(); ++i) d.push_back(run[i] - run[i - 1]);
                return d;
            }()) : base.period;
            straighten(run, step, spans);
        }
        // Weak: windows of 8 s whose beats are far below the song's usual
        std::vector<double> window;
        const double w = 8, hop = 2;
        for (double t = 0; t + w <= duration; t += hop) {
            double sum = 0, count = 0;
            for (const Span& s : spans) {
                const double a = std::max(t, s.from), b = std::min(t + w, s.to);
                if (b > a) sum += sumOn(s.line, a, b), count += (b - a) / s.line.period;
            }
            window.push_back(count > 0 ? sum / count : 0);
        }
        const double limit = std::max(1.0, 0.4 * percentile(window, 0.8));
        std::vector<std::pair<double, double>> weak, pieces;
        double from = -1, to = -1;
        for (size_t i = 0; i <= window.size(); ++i) {
            if (i < window.size() && window[i] < limit) {
                if (from < 0) from = double(i) * hop;
                to = double(i) * hop + w;
            } else if (from >= 0) {
                weak.push_back({from, to});
                from = -1;
            }
        }
        if (weak.empty() || round == 3) break;
        // The tempo there, or that of a part (a stretch may reach into the next song, or start with a long intro); the
        // longest stretch first, each part once
        std::stable_sort(weak.begin(), weak.end(), [](const auto& a, const auto& b) { return a.second - a.first > b.second - b.first; });
        for (const auto& [a, b] : weak) {
            pieces.push_back({a, std::min(b, a + 40)});
            const double part = std::clamp((b - a) / 2, 0.75 * w, 20.0);
            for (double t = a; t + part <= b + 1e-9 && part < b - a; t += part) pieces.push_back({t, t + part});
        }
        double found = 0;
        for (const auto& piece : pieces) {
            const double cost = (piece.second - piece.first) * (piece.second - piece.first) / 20;
            if (budget < cost) continue;
            if (std::find(tried.begin(), tried.end(), piece) != tried.end()) continue;
            tried.push_back(piece);
            budget -= cost;
            if ((found = tempoOf(piece.first, piece.second, periods, 1.5 * limit, base.period)) > 0) break;
        }
        if (found <= 0) break;
        periods.push_back(found);
    }
    if (spans.empty()) return spans;

    // Each line pinned down on the attacks it holds; the song's own period where it does as well
    const auto pin = [&](Span& s) {
        const std::vector<Hit> h = part(hits, s.from, s.to), l = part(loud, s.from, s.to);
        if (h.size() < 8 || l.size() < 8) return;
        const double length = s.to - s.from, middle = (s.from + s.to) / 2;
        double q = s.line.period;
        const double near = s.line.next(middle);
        const double step = std::max(0.003 / length, 2e-6);
        double best = -1;
        for (double d = -0.03 / length; d <= 0.03 / length; d += step) {
            const double p = s.line.period * (1 + d);
            if (const double sharp = peakOf(fold(h, p, 0.0025, 0.008)); sharp > best) best = sharp, q = p;
        }
        // Not where that loses beats: a piece of a drift is sharpest where it lasts longest on one tempo
        double held = sumOn(s.line, s.from, s.to);
        for (const double p : {q, base.period}) { // (the song's own period even if it holds a little less)
            if (std::abs(p / s.line.period - 1) * length > 0.03) continue;
            const Line line{p, near - Line{p, phaseOf(h, l, p, std::fmod(near, p))}.off(near)};
            if (const double sum = sumOn(line, s.from, s.to); sum >= held * (p == base.period ? 0.93 : 0.98)) held = std::max(held, sum), s.line = line;
        }
    };
    for (Span& s : spans) pin(s);

    // Neighbours that are one line after all, or whose jump the sound does not show: joined
    const Bands bands(v, n);
    double song[kProfileBands] = {};
    for (const Span& s : spans) {
        const Profile p = bands.profile(s.line, s.from, s.to);
        for (int f = 0; f < kProfileBands; ++f)
            song[f] = std::max(song[f], std::accumulate(p.begin() + f * kPhases, p.begin() + (f + 1) * kPhases, 0.0));
    }
    const auto same = [&](const Span& a, const Span& b, const Line& l) { // does l hold both?
        double worst = 0;
        for (const Span* s : {&a, &b}) {
            if (std::abs(l.period / s->line.period - 1) > kTempoSteps * kTempoStep) return false; // (3:2 meets on every second beat)
            for (double t : {s->from, (s->from + s->to) / 2, s->to}) worst = std::max(worst, std::abs(l.off(s->line.next(t))));
        }
        return worst <= kStraight;
    };
    std::vector<std::optional<double>> sureAt(spans.size()); // of the jump after span i, kept while its spans stay
    const auto join = [&](size_t i, const Line& l) {
        sureAt.erase(sureAt.begin() + long(i));
        for (size_t j = i < 2 ? 0 : i - 2; j < std::min(sureAt.size(), i + 2); ++j) sureAt[j].reset();
        spans[i].to = spans[i + 1].to;
        spans[i].line = l;
        spans.erase(spans.begin() + long(i) + 1);
        pin(spans[i]);
    };
    // The line for two stretches that are one: the song's, where one of them has it, else the one that holds more
    const auto better = [&](const Span& a, const Span& b) {
        for (const Span* s : {&a, &b})
            if (std::abs(base.off(s->line.next(s->from))) < kStraight && std::abs(base.off(s->line.next(s->to))) < kStraight) return base;
        return sumOn(a.line, a.from, a.to) >= sumOn(b.line, b.from, b.to) ? a.line : b.line;
    };
    for (bool again = true; again && spans.size() > 1;) {
        again = false;
        for (size_t i = 0; i + 1 < spans.size() && !again; ++i) {
            const Span &a = spans[i], &b = spans[i + 1];
            for (const Line& l : {base, a.line, b.line})
                if (!again && same(a, b, l)) join(i, l), again = true;
        }
        if (again) continue;
        // Jumps, the least certain one first
        int worst = -1;
        double least = 0;
        for (size_t i = 0; i + 1 < spans.size(); ++i) {
            if (sureAt[i]) {
                if (*sureAt[i] < 1 && (worst < 0 || *sureAt[i] < least)) worst = int(i), least = *sureAt[i];
                continue;
            }
            const Span &a = spans[i], &b = spans[i + 1];
            const double ratio = b.line.period / a.line.period, at = b.from;
            const double jump = a.line.off(b.line.next(at)) / a.line.period; // beats, -0.5 .. 0.5
            const double own = meanOn(b.line, b.from, b.to), ownA = meanOn(a.line, a.from, a.to);
            double sure = 0; // from 1 on it stays
            if (std::min((a.to - a.from) / a.line.period, (b.to - b.from) / b.line.period) < kLeastBeats) {
                sure = -1;
            } else if (std::min(own, ownA) < kClear) {
                sure = 0;
            } else if (std::abs(ratio - 1) > kTempoSteps * kTempoStep) { // another tempo: does it hold the beats much better?
                const double old = meanOn(a.line, b.from, b.to), newA = meanOn(b.line, a.from, a.to);
                sure = own > old + 1 && ownA > newA + 1 ? 9 : 0;
            } else if (std::abs(jump) * a.line.period < kStraight) { // the beat goes on, a little faster or slower
                sure = 9;
            } else {
                const double reach = 64 * a.line.period; // (the sound around the jump, not the whole song)
                const double sum = moved(bands.profile(a.line, std::max(a.from, a.to - reach), a.to), bands.profile(b.line, b.from, std::min(b.to, b.from + reach)),
                                         int(std::lround(jump * kPhases)), song);
                // A stretch between two of the same line: only when the whole sound moved
                const auto back = [&](size_t before, size_t after) {
                    const Span &p = spans[before], &q = spans[after];
                    return std::abs(p.line.off(q.line.next(q.from))) < 2 * kStraight;
                };
                const bool between = (i > 0 && back(i - 1, i + 1)) || (i + 2 < spans.size() && back(i, i + 2));
                sure = sum / (between ? 1.5 : 1.2);
            }
            sureAt[i] = sure;
            if (sure < 1 && (worst < 0 || sure < least)) worst = int(i), least = sure;
        }
        if (worst >= 0) {
            join(size_t(worst), better(spans[size_t(worst)], spans[size_t(worst) + 1]));
            again = true;
        }
    }
    if (spans.size() < 2) return spans;

    // Where one line gives way to the next: most beats on both sides, and over a pause the first beat after it
    for (size_t i = 0; i + 1 < spans.size(); ++i) {
        Span &a = spans[i], &b = spans[i + 1];
        if (const double t = b.line.next(b.from - b.line.period / 2); std::abs(a.line.off(t)) < kStraight) { // it only drifts
            a.to = b.from = t;
            continue;
        }
        const double from = std::max(a.from + 4 * a.line.period, b.from - 24 * a.line.period);
        const double to = std::min(b.to - 4 * b.line.period, b.from + 24 * b.line.period);
        const auto clear = [&](double t) { return std::max(0.0, double(strengthAt(y, t)) - 0.5); };
        double sum = 0, best = -1e9, at = b.from;
        for (double t = b.line.next(from); t < to; t += b.line.period) sum += clear(t);
        double ta = a.line.next(from);
        for (double t = b.line.next(from); t < to; t += b.line.period) { // b from its beat t on
            for (; ta < t - 0.55 * a.line.period; ta += a.line.period) sum += clear(ta);
            if (sum >= best - 1e-6) best = std::max(best, sum), at = t;
            sum -= clear(t);
        }
        a.to = b.from = at;
    }
    return spans;
}

// The first `n` beats of the grid taken away
void cutFront(Result& r, int n)
{
    r.beats -= n;
    if (r.sections.empty()) {
        r.phase += n * r.period;
        return;
    }
    while (r.sections.size() > 1 && n >= r.sections[1].first) {
        const int gone = r.sections[1].first;
        r.sections.erase(r.sections.begin());
        for (Section& s : r.sections) s.first -= gone;
        n -= gone;
    }
    r.sections[0].phase += n * r.sections[0].period;
    for (size_t i = 1; i < r.sections.size(); ++i) r.sections[i].first -= n;
}

// The first section's values are the song's; a single one is no section
void leadBySections(Result& r)
{
    while (r.sections.size() > 1 && r.sections.back().first >= r.beats) r.sections.pop_back();
    if (r.sections.empty()) return;
    const Section& s = r.sections[0];
    r.period = s.period;
    r.phase = s.phase;
    r.bpm = 60.0 / s.period;
    r.confidence = s.confidence;
    if (r.sections.size() == 1) r.sections.clear();
}

} // namespace

// ---- Features ----

double Features::Biquad::run(double x)
{
    const double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1;
    x1 = x;
    y2 = y1;
    y1 = y;
    return y;
}

Features::Features(int sampleRate) : m_rate(std::max(1, sampleRate)), m_onsets(m_rate, true)
{
    m_next = (m_rate + kRate - 1) / kRate;
    // 4th order Butterworth low pass at 120 Hz (kick and bass), 2nd order high pass at 5 kHz (hi-hats, cymbals)
    const double q[2] = {0.5412, 1.3066};
    for (int i = 0; i < 2; ++i) {
        double c[5];
        design(c, std::min(120.0, 0.4 * m_rate), q[i], m_rate, false);
        m_bass[i].b0 = c[0], m_bass[i].b1 = c[1], m_bass[i].b2 = c[2], m_bass[i].a1 = c[3], m_bass[i].a2 = c[4];
    }
    double c[5];
    design(c, std::min(5000.0, 0.4 * m_rate), 0.7071, m_rate, true);
    m_high.b0 = c[0], m_high.b1 = c[1], m_high.b2 = c[2], m_high.a1 = c[3], m_high.a2 = c[4];
}

void Features::add(const float* mono, int samples)
{
    m_onsets.add(mono, samples);
    for (int i = 0; i < samples; ++i) {
        if (m_pos >= m_next) { // value k covers the samples n with floor(n * kRate / rate) == k, as the envelope
            finishValue();
            ++m_value;
            m_next = ((m_value + 1) * m_rate + kRate - 1) / kRate;
        }
        const double x = mono[i];
        const double bass = m_bass[1].run(m_bass[0].run(x)), high = m_high.run(x);
        m_energy += x * x;
        m_bassEnergy += bass * bass;
        m_highEnergy += high * high;
        ++m_count;
        ++m_pos;
    }
}

void Features::finishValue()
{
    if (m_count == 0) return;
    m_out.energy.push_back(float(m_energy / m_count));
    m_out.bass.push_back(float(m_bassEnergy / m_count));
    m_out.high.push_back(float(m_highEnergy / m_count));
    m_energy = m_bassEnergy = m_highEnergy = 0;
    m_count = 0;
}

Values Features::take()
{
    finishValue();
    Values out = std::move(m_out);
    out.bands = m_onsets.takeBands();
    out.onset = m_onsets.take();
    const size_t n = std::min({out.onset.size(), out.energy.size(), out.bass.size(), out.high.size()});
    out.onset.resize(n);
    out.energy.resize(n);
    out.bass.resize(n);
    out.high.resize(n);
    out.bands.resize(n * size_t(AudioSync::kBands));
    *this = Features(m_rate);
    return out;
}

// ---- The grid ----

namespace {

int sectionBeats(const Result& r, int s)
{
    return (s + 1 < int(r.sections.size()) ? r.sections[size_t(s) + 1].first : r.beats) - r.sections[size_t(s)].first;
}

// Bar ones of a section. The last one does not count where the next section's follows within a beat
int barOnes(const Result& r, int s)
{
    const Section& x = r.sections[size_t(s)];
    const int end = x.first + sectionBeats(r, s);
    if (s + 1 == int(r.sections.size())) return std::max(0, (end - x.downbeat) / 4); // whole bars only
    const int n = std::max(0, (end - x.downbeat + 3) / 4);
    return n > 0 && r.sections[size_t(s) + 1].downbeat - (x.downbeat + 4 * (n - 1)) < 2 ? n - 1 : n;
}

} // namespace

int sectionOf(const Result& r, double k)
{
    int s = 0;
    while (s + 1 < int(r.sections.size()) && k >= r.sections[size_t(s) + 1].first) ++s;
    return s;
}

double beatTime(const Result& r, double k)
{
    if (r.sections.empty()) return r.phase + k * r.period;
    const Section& s = r.sections[size_t(sectionOf(r, k))];
    return s.phase + (k - s.first) * s.period;
}

int nearestBeat(const Result& r, double t)
{
    if (r.sections.empty()) return r.period > 0 ? int(std::lround((t - r.phase) / r.period)) : 0;
    size_t i = 0;
    while (i + 1 < r.sections.size() && t >= r.sections[i + 1].phase) ++i;
    const Section& s = r.sections[i];
    const int k = s.first + int(std::lround((t - s.phase) / s.period));
    if (i + 1 == r.sections.size()) return k;
    // Between the last beat of a section and the first of the next one
    const Section& next = r.sections[i + 1];
    const int last = std::min(k, next.first - 1);
    return std::abs(next.phase - t) < std::abs(beatTime(r, last) - t) ? next.first : last;
}

int beatInBar(const Result& r, int k)
{
    const int one = r.sections.empty() ? r.downbeat : r.sections[size_t(sectionOf(r, k))].downbeat;
    return ((k - one) % 4 + 4) % 4;
}

int bars(const Result& r) { return int(r.barEnergyDb.size()); }

int barBeat(const Result& r, int b)
{
    if (r.sections.empty()) return r.downbeat + 4 * b;
    const int last = int(r.sections.size()) - 1;
    for (int s = 0; s < last; ++s) {
        const int n = barOnes(r, s);
        if (b < n) return r.sections[size_t(s)].downbeat + 4 * b;
        b -= n;
    }
    return r.sections[size_t(last)].downbeat + 4 * b;
}

int barAt(const Result& r, int k)
{
    if (r.sections.empty()) return int(std::floor((k - r.downbeat) / 4.0));
    int bar = -1;
    for (int s = 0; s < int(r.sections.size()) && k >= r.sections[size_t(s)].downbeat; ++s) {
        const int before = bar;
        bar += std::min(barOnes(r, s), (k - r.sections[size_t(s)].downbeat) / 4 + 1);
        if (s + 1 == int(r.sections.size())) bar = before + (k - r.sections[size_t(s)].downbeat) / 4 + 1;
    }
    return bar;
}

bool phraseStart(const Result& r, int b)
{
    if (b == 0) return true;
    int from = r.phraseOffset;
    if (!r.sections.empty()) {
        const int s = sectionOf(r, barBeat(r, b));
        from = r.sections[size_t(s)].phraseBar;
        if (b > 0 && s > 0 && barBeat(r, b) == r.sections[size_t(s)].downbeat) return true;
    }
    return b >= from && (b - from) % std::max(1, r.phraseBars) == 0;
}

double sectionEnd(const Result& r, int section)
{
    return section + 1 < int(r.sections.size()) ? r.sections[size_t(section) + 1].phase : beatTime(r, r.beats);
}

// ---- Analysis ----

Result analyze(const Values& v, const Options& o)
{
    Result r;
    const int n = int(std::min({v.onset.size(), v.energy.size(), v.bass.size(), v.high.size()}));
    const double duration = double(n) / kRate;
    if (duration < 4 * 60.0 / o.minBpm) return r; // not even four beats of the slowest tempo

    // Tempo: log onsets (every attack counts, however loud) for the period; rises of the linear energy (the loud
    // attacks: kick, snare) for the octave and the phase
    const std::vector<double> x = attacks(v.onset);
    std::vector<Hit> hits, loud;
    for (int i = 0; i < n; ++i) {
        if (x[size_t(i)] > 0) hits.push_back({valueTime(i), x[size_t(i)]});
        if (i >= 3) {
            const size_t j = size_t(i);
            const double before = (double(v.energy[j - 1]) + v.energy[j - 2] + v.energy[j - 3]) / 3;
            if (const double rise = v.energy[j] - before; rise > 0) loud.push_back({valueTime(i), rise});
        }
    }
    if (hits.size() < 8 || loud.size() < 8) return r;
    std::vector<double> rises(size_t(n), 0.0);
    for (const Hit& h : loud) rises[size_t(h.t * kRate)] = h.w;
    const int maxLag = std::min(n - 1, std::max(int(std::ceil(4 * 60.0 * kRate / o.minBpm)) + 4, 4 * kRate));
    const std::vector<double> ac = autocorrelation(x, maxLag);
    double p = finePeriod(hits, coarsePeriod(ac, o), duration);

    p = octave(loud, p, o);
    r.period = p;
    r.bpm = 60.0 / p;

    r.phase = phaseOf(hits, loud, p);
    r.confidence = sharpness(hits, p);
    r.beats = std::max(0, int(std::floor((duration - r.phase) / p + 1e-9)));
    r.found = true;
    if (r.beats < 8) return r;

    // Where the song leaves that grid: its sections
    const std::vector<float> y = strength(x, rises);
    if (int(v.bands.size()) >= n * AudioSync::kBands) {
        const std::vector<Span> spans = findSpans(v, x, hits, loud, y, {p, r.phase}, o);
        if (spans.size() > 1) {
            int k = 0;
            for (size_t i = 0; i < spans.size(); ++i) {
                const Span& g = spans[i];
                Section s;
                s.first = k;
                s.period = g.line.period;
                s.phase = i == 0 ? g.line.next(0) : g.from;
                const double end = i + 1 < spans.size() ? spans[i + 1].from : duration;
                const auto before = [](const Hit& h, double t) { return h.t < t; };
                s.confidence = sharpness({std::lower_bound(hits.begin(), hits.end(), s.phase, before), std::lower_bound(hits.begin(), hits.end(), end, before)}, s.period);
                k += i + 1 < spans.size() ? int(std::ceil((end - 0.55 * s.period - s.phase) / s.period - 1e-6))
                                          : std::max(0, int(std::floor((end - s.phase) / s.period + 1e-9)));
                r.sections.push_back(s);
            }
            r.beats = k;
            leadBySections(r);
        }
    }

    // Per beat: level of the whole sound, the bass and the highs (dB), and the bass attack at the beat (kick)
    std::vector<double> pe(size_t(n) + 1, 0.0), pb(size_t(n) + 1, 0.0), ph(size_t(n) + 1, 0.0);
    for (int i = 0; i < n; ++i) {
        pe[size_t(i) + 1] = pe[size_t(i)] + v.energy[size_t(i)];
        pb[size_t(i) + 1] = pb[size_t(i)] + v.bass[size_t(i)];
        ph[size_t(i) + 1] = ph[size_t(i)] + v.high[size_t(i)];
    }
    const auto index = [n](double t) { return std::clamp(int(std::lround(t * kRate - kValueTime)), 0, n); };
    const auto mean = [](const std::vector<double>& prefix, int a, int b) {
        return b > a ? (prefix[size_t(b)] - prefix[size_t(a)]) / (b - a) : 0.0;
    };
    std::vector<double> energy, bass, high, kick, energyLin, bassLin;
    const auto perBeat = [&] {
        const size_t nb = size_t(r.beats);
        for (std::vector<double>* f : {&energy, &bass, &high, &kick, &energyLin, &bassLin}) f->assign(nb, 0.0);
        for (int k = 0; k < r.beats; ++k) {
            const int a = index(beatTime(r, k)), b = index(beatTime(r, k + 1));
            energyLin[size_t(k)] = mean(pe, a, b);
            bassLin[size_t(k)] = mean(pb, a, b);
            energy[size_t(k)] = dB(energyLin[size_t(k)]);
            bass[size_t(k)] = dB(bassLin[size_t(k)]);
            high[size_t(k)] = dB(mean(ph, a, b));
            const int w = int(0.05 * kRate);
            kick[size_t(k)] = std::max(0.0, dB(mean(pb, a, std::min(n, a + w))) - dB(mean(pb, std::max(0, a - w), a)));
        }
    };
    perBeat();
    // The grid where there is sound: silent beats before and after the song are left out (the first beat is where
    // the song starts, an empty end is no break)
    {
        const double top = *std::max_element(energy.begin(), energy.end());
        int first = 0, last = r.beats;
        while (first < last && energy[size_t(first)] < top - 60) ++first;
        while (last > first && energy[size_t(last) - 1] < top - 60) --last;
        if (first > 0 || last < r.beats) {
            r.beats = last;
            cutFront(r, first);
            leadBySections(r);
            if (r.beats < 8) return r;
            perBeat();
        }
    }
    const int beats = r.beats;
    const size_t nb = size_t(beats);

    // Bars: the beat (of four) where the sound changes most from one bar to the next, the kick as a weaker cue
    const std::vector<double> fe = floored(energy, 50), fb = floored(bass, 50), fh = floored(high, 50);
    {
        const std::vector<double> nov = novelty({&fe, &fb, &fh}, 4);
        const auto barOne = [&](int from, int to) {
            const auto cut = [&](const std::vector<double>& f) { return std::vector<double>(f.begin() + from, f.begin() + to); };
            std::vector<double> s = perResidue(cut(nov), 4), a = perResidue(cut(kick), 4);
            const double ns = std::accumulate(s.begin(), s.end(), 0.0), na = std::accumulate(a.begin(), a.end(), 0.0);
            for (int j = 0; j < 4; ++j)
                s[size_t(j)] = (ns > 0 ? s[size_t(j)] / ns : 0.25) + 0.25 * (na > 0 ? a[size_t(j)] / na : 0.25);
            return bestResidue(s);
        };
        if (r.sections.empty()) {
            std::tie(r.downbeat, r.downbeatConfidence) = barOne(0, beats);
        } else {
            for (size_t i = 0; i < r.sections.size(); ++i) {
                Section& s = r.sections[i];
                const auto [best, clear] = barOne(s.first, i + 1 < r.sections.size() ? r.sections[i + 1].first : beats);
                s.downbeat = s.first + best;
                if (i == 0) r.downbeat = best, r.downbeatConfidence = clear;
            }
        }
    }

    // Per whole bar from the first bar one
    int bars = 0;
    if (r.sections.empty()) bars = (beats - r.downbeat) / 4;
    else
        for (int s = 0; s < int(r.sections.size()); ++s) bars += barOnes(r, s);
    std::vector<double> barHigh;
    for (int b = 0; b < bars; ++b) {
        const int a = index(beatTime(r, barBeat(r, b))), e = index(beatTime(r, barBeat(r, b + 1)));
        r.barEnergyDb.push_back(dB(mean(pe, a, e)));
        r.barBassDb.push_back(dB(mean(pb, a, e)));
        barHigh.push_back(dB(mean(ph, a, e)));
    }

    // Phrases: the same one level up, four bars (eight when every second 4-bar boundary hardly changes anything)
    if (bars >= 8) {
        const std::vector<double> be = floored(r.barEnergyDb, 50), bb = floored(r.barBassDb, 50);
        const std::vector<double> bh = floored(barHigh, 50);
        // Changes from one bar to the next and between two-bar halves (each counts the same)
        std::vector<double> nov(be.size(), 0.0);
        for (int w : {1, 2}) {
            const std::vector<double> part = novelty({&be, &bb, &bh}, w);
            const double sum = std::accumulate(part.begin(), part.end(), 0.0);
            for (size_t i = 0; i < nov.size() && sum > 0; ++i) nov[i] += part[i] / sum;
        }
        // Per section (one for a song on one grid), then eight bars or four for all
        const size_t parts = std::max<size_t>(1, r.sections.size());
        std::vector<int> from(parts + 1, 0), offset(parts, 0);
        for (size_t i = 0; i < parts; ++i) from[i + 1] = r.sections.empty() ? bars : from[i] + barOnes(r, int(i));
        std::vector<std::vector<double>> eight(parts);
        double weak = 0, strong = 0;
        for (size_t i = 0; i < parts; ++i) {
            const std::vector<double> part(nov.begin() + from[i], nov.begin() + from[i + 1]);
            const auto [q, clear] = bestResidue(perResidue(part, 4));
            offset[i] = q;
            if (i == 0) r.phraseConfidence = clear;
            eight[i] = perResidue(part, 8);
            const double a = eight[i][size_t(q)], b = eight[i][size_t(q + 4)];
            weak += std::min(a, b), strong += std::max(a, b);
        }
        if (bars >= 16 && strong > 0 && weak < 0.35 * strong) {
            r.phraseBars = 8;
            for (size_t i = 0; i < parts; ++i)
                if (eight[i][size_t(offset[i])] < eight[i][size_t(offset[i]) + 4]) offset[i] += 4;
        }
        r.phraseOffset = offset[0];
        for (size_t i = 0; i < r.sections.size(); ++i) r.sections[i].phraseBar = from[i] + offset[i];
    }

    // Breaks: beats whose bass is far below the song's usual bass (the louder quarter), or the whole sound far
    // below its usual level; runs of at least a bar, gaps of up to two beats closed
    const double usualBass = percentile(bass, 0.75), usualEnergy = percentile(energy, 0.75);
    std::vector<char> quiet(nb);
    for (int k = 0; k < beats; ++k)
        quiet[size_t(k)] = bass[size_t(k)] < usualBass - 12 || energy[size_t(k)] < usualEnergy - 10;
    std::vector<std::pair<int, int>> runs;
    for (int k = 0; k < beats;) {
        if (!quiet[size_t(k)]) {
            ++k;
            continue;
        }
        int e = k;
        while (e < beats && quiet[size_t(e)]) ++e;
        if (!runs.empty() && k - runs.back().second <= 2) runs.back().second = e;
        else runs.push_back({k, e});
        k = e;
    }
    const auto levelDb = [](const std::vector<double>& lin, int a, int b) {
        a = std::max(0, a);
        b = std::min(int(lin.size()), b);
        if (b <= a) return -120.0;
        return dB(std::accumulate(lin.begin() + a, lin.begin() + b, 0.0) / (b - a));
    };
    for (const auto& [a, b] : runs) {
        if (b - a < 4) continue;
        Break br;
        br.from = a;
        br.to = b;
        br.bassDb = levelDb(bassLin, a, b) - usualBass;
        br.energyDb = levelDb(energyLin, a, b) - usualEnergy;
        br.atStart = a == 0;
        br.atEnd = b >= beats;
        r.breaks.push_back(br);
    }

    // Drops: where a break ends and the sound comes back (at least a bar of it), by the jump of bass and level and the
    // length of the break; a return that stays far below the usual bass and the end of an intro count less
    for (int i = 0; i < int(r.breaks.size()); ++i) {
        const Break& br = r.breaks[size_t(i)];
        if (br.atEnd || beats - br.to < 4) continue;
        Drop d;
        d.beat = br.to;
        d.breakIndex = i;
        d.breakS = r.sections.empty() ? (br.to - br.from) * p : beatTime(r, br.to) - beatTime(r, br.from);
        d.bassJumpDb = levelDb(bassLin, d.beat, d.beat + 8) - levelDb(bassLin, std::max(br.from, d.beat - 8), d.beat);
        d.energyJumpDb =
            levelDb(energyLin, d.beat, d.beat + 8) - levelDb(energyLin, std::max(br.from, d.beat - 8), d.beat);
        const double back = levelDb(bassLin, d.beat, d.beat + 8) - usualBass;
        d.score = std::max(0.0, d.bassJumpDb) / 12 + std::max(0.0, d.energyJumpDb) / 6 + 0.5 * std::log2(1 + d.breakS / 2);
        if (back < -20) d.score *= 0.5;
        if (br.atStart) d.score *= 0.8;
        r.drops.push_back(d);
    }
    std::stable_sort(r.drops.begin(), r.drops.end(), [](const Drop& a, const Drop& b) { return a.score > b.score; });

    // Stretches without a beat: 16 beats and more whose strengths on the grid are far below the song's
    {
        std::vector<double> on(nb), around(nb, 0.0);
        for (int k = 0; k < beats; ++k) on[size_t(k)] = strengthAt(y, beatTime(r, k));
        const int w = 16;
        std::vector<double> prefix(nb + 1, 0.0);
        for (size_t k = 0; k < nb; ++k) prefix[k + 1] = prefix[k] + on[k];
        for (int k = 0; k + w <= beats; ++k) around[size_t(k)] = (prefix[size_t(k + w)] - prefix[size_t(k)]) / w;
        const double limit = std::max(0.3, 0.1 * percentile({around.begin(), around.begin() + std::max(1, beats - w + 1)}, 0.8));
        for (int k = 0; k + w <= beats; ++k) {
            if (around[size_t(k)] >= limit) continue;
            int a = k, b = k + w;
            while (b < beats && around[size_t(b - w + 1)] < limit) ++b;
            k = b - w;
            while (a < b && on[size_t(a)] > 2 * limit) ++a; // the beats at its edges
            while (b > a && on[size_t(b) - 1] > 2 * limit) --b;
            if (b - a < w - 4) continue;
            if (const double from = beatTime(r, a); !r.noBeat.empty() && r.noBeat.back().to >= from) r.noBeat.back().to = std::max(r.noBeat.back().to, beatTime(r, b));
            else r.noBeat.push_back({from, beatTime(r, b)});
        }
    }
    return r;
}

std::vector<double> snapToGrid(const std::vector<double>& times, const Result& r, double maxShift)
{
    std::vector<double> out = times;
    if (!r.found || !(r.period > 0) || !(maxShift >= 0)) return out;
    for (double& t : out) {
        const double beat = beatTime(r, nearestBeat(r, t));
        if (std::abs(beat - t) <= maxShift + 1e-9) t = beat;
    }
    return out;
}

bool fitToTimes(Result& r, const std::vector<double>& times, double tolerance)
{
    if (!r.found || !(r.period > 0) || !r.sections.empty() || times.size() < 6) return false;
    const auto share = [&](double period, double phase) {
        const auto on = std::count_if(times.begin(), times.end(), [&](double t) {
            return std::abs(t - phase - std::round((t - phase) / period) * period) <= tolerance;
        });
        return double(on) / double(times.size());
    };
    const double now = share(r.period, r.phase);
    double best = now, period = r.period, phase = r.phase;
    // The slower one first: the finer grid must be clearly better still (it holds more times by chance)
    for (const double factor : {2.0 / 3, 0.5}) {
        const double p = r.period * factor;
        if (60.0 / p > Options{}.maxBpm * 1.001) continue;
        for (const double start : {r.phase, r.phase + r.period})
            if (const double s = share(p, start); s > best + 0.05) {
                best = s;
                period = p;
                phase = start;
            }
    }
    if (best < 0.8 || best - now < 0.3) return false;
    const double one = beatTime(r, r.downbeat), end = beatTime(r, r.beats);
    phase -= std::floor((phase - r.phase) / period + 1e-6) * period;
    r.period = period;
    r.phase = phase;
    r.bpm = 60.0 / period;
    r.beats = std::max(0, int(std::floor((end - phase) / period + 1e-6)));
    r.downbeat = ((int(std::lround((one - phase) / period)) % 4) + 4) % 4;
    r.barEnergyDb.clear();
    r.barBassDb.clear();
    r.breaks.clear();
    r.drops.clear();
    return true;
}

} // namespace Beats
