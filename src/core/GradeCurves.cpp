// SPDX-License-Identifier: AGPL-3.0-only
#include "core/GradeCurves.h"

#include "core/EffectRegistry.h"
#include "core/Keyframes.h"

#include <algorithm>
#include <cmath>

namespace GradeCurves {

namespace {

struct Name { Kind kind; const char* key; const char* cli; };
constexpr Name kNames[] = {
    {Kind::Y, "curveY", "y"},           {Kind::R, "curveR", "r"},           {Kind::G, "curveG", "g"},
    {Kind::B, "curveB", "b"},           {Kind::HueHue, "hueHue", "hue_hue"}, {Kind::HueSat, "hueSat", "hue_sat"},
    {Kind::LumSat, "lumSat", "lum_sat"},
};

// Tangents of a monotone cubic (Fritsch-Carlson) through xs/ys (strictly increasing xs, at least 2 points)
std::vector<double> tangents(const std::vector<double>& xs, const std::vector<double>& ys)
{
    const size_t n = xs.size();
    std::vector<double> d(n - 1), m(n);
    for (size_t i = 0; i + 1 < n; ++i) d[i] = (ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]);
    m[0] = d[0];
    m[n - 1] = d[n - 2];
    for (size_t i = 1; i + 1 < n; ++i) m[i] = d[i - 1] * d[i] <= 0 ? 0.0 : (d[i - 1] + d[i]) / 2;
    for (size_t i = 0; i + 1 < n; ++i) {
        if (d[i] == 0) {
            m[i] = m[i + 1] = 0;
            continue;
        }
        const double a = m[i] / d[i], b = m[i + 1] / d[i];
        const double s = a * a + b * b;
        if (s > 9) {
            const double t = 3 / std::sqrt(s);
            m[i] = t * a * d[i];
            m[i + 1] = t * b * d[i];
        }
    }
    return m;
}

// Fritsch-Carlson on a closed curve (hue): slopes and tangents wrap around, so the segment across red has the same
// tangents on both of its ends (no seam at hue 0 = 1). xs strictly increasing within one turn, at least 2 points
std::vector<double> cyclicTangents(const std::vector<double>& xs, const std::vector<double>& ys)
{
    const size_t n = xs.size();
    std::vector<double> d(n), m(n);
    for (size_t i = 0; i < n; ++i) {
        const size_t j = (i + 1) % n;
        const double dx = j ? xs[j] - xs[i] : xs[0] + 1 - xs[i];
        d[i] = (ys[j] - ys[i]) / dx;
    }
    for (size_t i = 0; i < n; ++i) {
        const double a = d[(i + n - 1) % n], b = d[i];
        m[i] = a * b <= 0 ? 0.0 : (a + b) / 2;
    }
    for (size_t i = 0; i < n; ++i) {
        const size_t j = (i + 1) % n;
        if (d[i] == 0) {
            m[i] = m[j] = 0;
            continue;
        }
        const double a = m[i] / d[i], b = m[j] / d[i];
        const double s = a * a + b * b;
        if (s > 9) {
            const double t = 3 / std::sqrt(s);
            m[i] = t * a * d[i];
            m[j] = t * b * d[i];
        }
    }
    return m;
}

double hermite(const std::vector<double>& xs, const std::vector<double>& ys, const std::vector<double>& m, double x)
{
    const size_t i = size_t(std::upper_bound(xs.begin(), xs.end(), x) - xs.begin());
    const size_t k = std::clamp<size_t>(i, 1, xs.size() - 1) - 1; // xs[k] <= x < xs[k + 1]
    const double h = xs[k + 1] - xs[k], t = (x - xs[k]) / h;
    const double t2 = t * t, t3 = t2 * t;
    return (2 * t3 - 3 * t2 + 1) * ys[k] + (t3 - 2 * t2 + t) * h * m[k] + (-2 * t3 + 3 * t2) * ys[k + 1]
           + (t3 - t2) * h * m[k + 1];
}

// The curve prepared for evaluation: knots (hue curves with the neighbours of the wrap) and their tangents
struct Spline {
    std::vector<double> xs, ys, m;
    bool constant = false;
    double value = 0;

    Spline(const Points& points, Kind k)
    {
        if (points.size() == 1) {
            constant = true;
            value = points[0].y();
            return;
        }
        if (periodic(k)) { // one turn before and after: the curve is smooth across red
            Points pts = points;
            if (pts.size() > 1 && pts.last().x() - pts.first().x() > 1 - kMinGap) pts.removeLast(); // 0 and 1 = same hue
            if (pts.size() == 1) {
                constant = true;
                value = pts[0].y();
                return;
            }
            // One closed curve: its own tangents, the neighbours of the wrap copied from them
            std::vector<double> px, py;
            for (const QPointF& p : pts) {
                px.push_back(p.x());
                py.push_back(p.y());
            }
            const std::vector<double> pm = cyclicTangents(px, py);
            const size_t n = px.size();
            xs.push_back(px[n - 1] - 1);
            ys.push_back(py[n - 1]);
            m.push_back(pm[n - 1]);
            for (size_t i = 0; i < n; ++i) {
                xs.push_back(px[i]);
                ys.push_back(py[i]);
                m.push_back(pm[i]);
            }
            xs.push_back(px[0] + 1);
            ys.push_back(py[0]);
            m.push_back(pm[0]);
            return;
        }
        for (const QPointF& p : points) {
            xs.push_back(p.x());
            ys.push_back(p.y());
        }
        m = tangents(xs, ys);
    }
    double operator()(Kind k, double x) const
    {
        if (constant) return value;
        if (!periodic(k)) {
            if (x <= xs.front()) return ys.front();
            if (x >= xs.back()) return ys.back();
        } else {
            x -= std::floor(x);
        }
        return hermite(xs, ys, m, x);
    }
};

} // namespace

const char* key(Kind k)
{
    for (const Name& n : kNames)
        if (n.kind == k) return n.key;
    return kNames[0].key;
}

bool fromKey(const QString& key, Kind* k)
{
    for (const Name& n : kNames)
        if (key == QLatin1String(n.key)) {
            *k = n.kind;
            return true;
        }
    return false;
}

const char* cliName(Kind k)
{
    for (const Name& n : kNames)
        if (n.kind == k) return n.cli;
    return kNames[0].cli;
}

bool fromCliName(const QString& name, Kind* k)
{
    for (const Name& n : kNames)
        if (name == QLatin1String(n.cli)) {
            *k = n.kind;
            return true;
        }
    return false;
}

Points normalized(Points points)
{
    for (QPointF& p : points) {
        p.setX(std::clamp(std::isfinite(p.x()) ? p.x() : 0.0, 0.0, 1.0));
        p.setY(std::clamp(std::isfinite(p.y()) ? p.y() : 0.0, 0.0, 1.0));
    }
    std::stable_sort(points.begin(), points.end(), [](const QPointF& a, const QPointF& b) { return a.x() < b.x(); });
    Points out;
    for (const QPointF& p : points) {
        if (!out.isEmpty() && p.x() - out.last().x() < kMinGap) {
            out.last() = p; // the later one wins (a point dragged onto another)
            continue;
        }
        out << p;
    }
    return out;
}

Points parse(const QString& text)
{
    Points out;
    for (const QString& pair : text.split(' ', Qt::SkipEmptyParts)) {
        const QStringList xy = pair.split(',');
        if (xy.size() != 2) return {};
        bool okx = false, oky = false;
        const double x = xy[0].toDouble(&okx), y = xy[1].toDouble(&oky);
        if (!okx || !oky) return {};
        out << QPointF(x, y);
    }
    return normalized(out);
}

QString format(const Points& points)
{
    QStringList parts;
    for (const QPointF& p : normalized(points))
        parts << QString::number(p.x(), 'g', 5) + ',' + QString::number(p.y(), 'g', 5);
    return parts.join(' ');
}

bool isIdentity(const Points& points, Kind k)
{
    if (points.isEmpty()) return true;
    if (tone(k)) { // the line y = x needs its ends there too (one point alone is a flat line)
        if (points.size() < 2) return false;
        return std::all_of(points.begin(), points.end(), [](const QPointF& p) { return std::abs(p.y() - p.x()) < 1e-6; })
               && points.first().x() < 1e-6 && points.last().x() > 1 - 1e-6;
    }
    return std::all_of(points.begin(), points.end(), [](const QPointF& p) { return std::abs(p.y() - 0.5) < 1e-6; });
}

bool isIdentity(const Blend& blend, Kind k)
{
    if (!blend.blended()) return isIdentity(blend.a, k);
    return isIdentity(blend.a, k) && isIdentity(blend.b, k);
}

double eval(const Points& points, Kind k, double x) { return Shape(points, k)(x); }

double eval(const Blend& blend, Kind k, double x) { return Shape(blend, k)(x); }

struct Shape::Impl : Spline {
    using Spline::Spline;
};

Shape::Shape(const Points& points, Kind k) : m_kind(k), m_identity(isIdentity(points, k))
{
    if (!m_identity) m_impl = std::make_shared<const Impl>(points, k);
}

Shape::Shape(const Points& a, const Points& b, double weight, Kind k) : m_kind(k), m_identity(true)
{
    const double w = std::clamp(weight, 0.0, 1.0);
    if (w <= 0.0) {
        m_identity = isIdentity(a, k);
        if (!m_identity) m_impl = std::make_shared<const Impl>(a, k);
        return;
    }
    if (w >= 1.0) {
        m_identity = isIdentity(b, k);
        if (!m_identity) m_impl = std::make_shared<const Impl>(b, k);
        return;
    }
    const bool idA = isIdentity(a, k), idB = isIdentity(b, k);
    m_identity = idA && idB;
    if (m_identity) return;
    m_weight = w;
    if (!idA) m_impl = std::make_shared<const Impl>(a, k);
    if (!idB) m_other = std::make_shared<const Impl>(b, k);
}

Shape::Shape(const Blend& blend, Kind k) : Shape(blend.a, blend.b, blend.weight, k) {}

double Shape::operator()(double x) const
{
    if (m_identity) return neutral(m_kind, x);
    if (m_weight <= 0.0) return std::clamp((*m_impl)(m_kind, x), 0.0, 1.0);
    const double va = m_impl ? std::clamp((*m_impl)(m_kind, x), 0.0, 1.0) : neutral(m_kind, x);
    const double vb = m_other ? std::clamp((*m_other)(m_kind, x), 0.0, 1.0) : neutral(m_kind, x);
    return std::clamp(va + (vb - va) * m_weight, 0.0, 1.0);
}

std::vector<float> table(const Shape& shape, int n)
{
    n = std::max(1, n);
    std::vector<float> out(size_t(n) + 1);
    for (int i = 0; i <= n; ++i) out[size_t(i)] = float(shape(double(i) / n));
    return out;
}

std::vector<float> table(const Points& points, Kind k, int n)
{
    return table(Shape(points, k), n);
}

std::vector<float> table(const Blend& blend, Kind k, int n)
{
    return table(Shape(blend, k), n);
}

namespace {

void sortCurveTrack(CurveKeyTrack& k)
{
    std::sort(k.begin(), k.end(), [](const CurveKeyframe& a, const CurveKeyframe& b) { return a.frame < b.frame; });
}

QString storedText(const Points& points, Kind k)
{
    const Points norm = normalized(points);
    return isIdentity(norm, k) ? QString() : format(norm);
}

} // namespace

Points staticPoints(const Clip& c, Kind k)
{
    const EffectInstance* e = EffectRegistry::instance(c, "grade");
    if (!e) return {};
    const auto it = e->params.constFind(QLatin1String(key(k)));
    return it != e->params.cend() ? parse(it->toString()) : Points{};
}

void setStaticPoints(Clip& c, Kind k, const Points& points)
{
    EffectInstance* e = EffectRegistry::instance(c, "grade");
    if (!e) return;
    const QString id = QLatin1String(key(k));
    const QString text = storedText(points, k);
    if (text.isEmpty()) e->params.remove(id); // straight: as never set
    else e->params[id] = text;
}

bool animated(const Clip& c, Kind k)
{
    const auto it = c.curveKeys.constFind(QLatin1String(key(k)));
    return it != c.curveKeys.cend() && !it->isEmpty();
}

bool anyAnimated(const Clip& c)
{
    for (const CurveKeyTrack& k : c.curveKeys)
        if (!k.isEmpty()) return true;
    return false;
}

Blend at(const Clip& c, Kind k, double t)
{
    const auto it = c.curveKeys.constFind(QLatin1String(key(k)));
    if (it == c.curveKeys.cend() || it->isEmpty()) return {staticPoints(c, k), {}, 0.0};
    const CurveKeyTrack& track = *it;
    const double s = c.in + t; // source frame
    if (s <= track.first().frame) return {parse(track.first().value), {}, 0.0};
    if (s >= track.last().frame) return {parse(track.last().value), {}, 0.0};
    const auto bIt = std::partition_point(track.cbegin() + 1, track.cend(),
                                          [s](const CurveKeyframe& kf) { return s > kf.frame; });
    if (bIt != track.cend()) {
        const CurveKeyframe& a = *(bIt - 1);
        const CurveKeyframe& b = *bIt;
        if (s == b.frame) return {parse(b.value), {}, 0.0};
        if (a.value == b.value) return {parse(a.value), {}, 0.0};
        const double u = (s - a.frame) / double(b.frame - a.frame);
        const double w = Keys::easeWeight(a.ease, b.ease, u);
        if (w <= 0.0) return {parse(a.value), {}, 0.0};
        if (w >= 1.0) return {parse(b.value), {}, 0.0};
        return {parse(a.value), parse(b.value), w};
    }
    return {parse(track.last().value), {}, 0.0};
}

Points sampled(const Blend& blend, Kind k)
{
    if (!blend.blended()) return blend.a;
    const Shape s(blend, k);
    if (s.identity()) return {};
    QVector<double> xs;
    xs.reserve(blend.a.size() + blend.b.size() + 2);
    for (const QPointF& p : blend.a) xs << p.x();
    for (const QPointF& p : blend.b) xs << p.x();
    if (tone(k) && (blend.a.isEmpty() || blend.b.isEmpty())) xs << 0.0 << 1.0;
    std::sort(xs.begin(), xs.end());
    Points out;
    for (double x : xs) {
        if (!out.isEmpty() && x - out.last().x() < kMinGap) continue;
        out << QPointF(x, s(x));
    }
    return normalized(out);
}

const CurveKeyframe* keyAt(const Clip& c, Kind k, int t)
{
    const auto it = c.curveKeys.constFind(QLatin1String(key(k)));
    if (it == c.curveKeys.cend()) return nullptr;
    for (const CurveKeyframe& kf : *it)
        if (kf.frame == c.in + t) return &kf;
    return nullptr;
}

QVector<int> keyTimes(const Clip& c, Kind k)
{
    QVector<int> out;
    const auto it = c.curveKeys.constFind(QLatin1String(key(k)));
    if (it == c.curveKeys.cend()) return out;
    for (const CurveKeyframe& kf : *it) out << kf.frame - c.in;
    return out;
}

void setKey(Clip& c, Kind k, int t, const Points& points)
{
    const QString text = storedText(points, k);
    CurveKeyTrack& track = c.curveKeys[QLatin1String(key(k))];
    for (CurveKeyframe& kf : track)
        if (kf.frame == c.in + t) {
            kf.value = text;
            return;
        }
    track << CurveKeyframe{c.in + t, text, KeyEase::Linear};
    sortCurveTrack(track);
}

void removeKey(Clip& c, Kind k, int t)
{
    const QString id = QLatin1String(key(k));
    auto it = c.curveKeys.find(id);
    if (it == c.curveKeys.end()) return;
    const Points kept = sampled(at(c, k, t), k);
    it->erase(std::remove_if(it->begin(), it->end(), [&](const CurveKeyframe& kf) { return kf.frame == c.in + t; }),
              it->end());
    if (it->isEmpty()) {
        c.curveKeys.erase(it);
        setStaticPoints(c, k, kept); // like Keys::removeKey: the value stays
    }
}

void setValue(Clip& c, Kind k, int t, const Points& points)
{
    if (animated(c, k)) setKey(c, k, t, points);
    else setStaticPoints(c, k, points);
}

void setEase(Clip& c, Kind k, int t, KeyEase ease)
{
    auto it = c.curveKeys.find(QLatin1String(key(k)));
    if (it == c.curveKeys.end()) return;
    const KeyEase plain = ease == KeyEase::Bezier ? KeyEase::Linear : ease;
    for (CurveKeyframe& kf : *it)
        if (kf.frame == c.in + t) {
            kf.ease = plain;
            return;
        }
}

void moveKey(Clip& c, Kind k, int from, int to)
{
    if (from == to) return;
    auto it = c.curveKeys.find(QLatin1String(key(k)));
    if (it == c.curveKeys.end()) return;
    const int srcFrame = c.in + from, dstFrame = c.in + to;
    auto found = std::find_if(it->begin(), it->end(), [&](const CurveKeyframe& kf) { return kf.frame == srcFrame; });
    if (found == it->end()) return;
    CurveKeyframe moved = *found;
    moved.frame = dstFrame;
    it->erase(std::remove_if(it->begin(), it->end(),
                             [&](const CurveKeyframe& kf) { return kf.frame == srcFrame || kf.frame == dstFrame; }),
              it->end());
    *it << moved;
    sortCurveTrack(*it);
}

void clear(Clip& c, Kind k)
{
    c.curveKeys.remove(QLatin1String(key(k)));
}

} // namespace GradeCurves
