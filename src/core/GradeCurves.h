// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Curves of the Color page grade: tone curves (master Y, R, G, B: input -> output brightness) and the hue curves
// (hue vs hue, hue vs saturation, brightness vs saturation). Stored in the grade effect as text parameters
// ("curveY" = "0,0 0.4,0.5 1,1": x,y pairs in 0..1, C locale); keyframes live in Clip::curveKeys under the same keys
// (source frames like Clip::keys; between two keyframes their outputs are blended, never their point positions, since
// point counts may differ). The pixel work is in engine/ColorGrade; this is the shape: a monotone cubic through the
// points (no overshoot, so a curve never bends past its points), tone curves flat beyond their first and last point,
// hue curves wrapping around (0 = 1 = red).
// Hue curves: y = 0.5 is neutral (hue vs hue: +-0.5 = +-180 degrees; the saturation curves: y * 2 = factor).

#include "core/Types.h"

#include <QPointF>
#include <QString>
#include <QVector>
#include <memory>
#include <vector>

namespace GradeCurves {

using Points = QVector<QPointF>;

enum class Kind { Y, R, G, B, HueHue, HueSat, LumSat };
inline constexpr int kCount = 7;

// Parameter key in the grade effect ("curveY", "hueSat")
const char* key(Kind k);
bool fromKey(const QString& key, Kind* k);
// CLI/MCP name ("y", "r", "hue_sat")
const char* cliName(Kind k);
bool fromCliName(const QString& name, Kind* k);
// Hue curves wrap around (x = hue 0..1)
inline bool periodic(Kind k) { return k == Kind::HueHue || k == Kind::HueSat; }
inline bool tone(Kind k) { return k == Kind::Y || k == Kind::R || k == Kind::G || k == Kind::B; }
// Output of the untouched curve at x
inline double neutral(Kind k, double x) { return tone(k) ? x : 0.5; }

// Text form <-> points (sorted by x, clamped to 0..1, points closer than kMinGap in x merged; bad text = none)
Points parse(const QString& text);
QString format(const Points& points);
Points normalized(Points points);
inline constexpr double kMinGap = 0.004;

// Evaluated curve at a clip frame: either one point list (weight == 0) or the output blend of two (0 < weight < 1)
struct Blend {
    Points a, b;
    double weight = 0;
    bool blended() const { return weight > 0.0 && weight < 1.0; }
    bool operator==(const Blend&) const = default;
};

// The curve does nothing (no points, or every point on the neutral line)
bool isIdentity(const Points& points, Kind k);
bool isIdentity(const Blend& blend, Kind k);
// Curve value at x (0..1); identity: neutral(k, x). Prepares the curve each call: for many values use Shape
double eval(const Points& points, Kind k, double x);
double eval(const Blend& blend, Kind k, double x);
// A curve prepared once for many values (single curve or output blend of two)
class Shape {
public:
    Shape(const Points& points, Kind k);
    Shape(const Points& a, const Points& b, double weight, Kind k);
    Shape(const Blend& blend, Kind k);
    double operator()(double x) const;
    bool identity() const { return m_identity; }

private:
    struct Impl;
    Kind m_kind;
    bool m_identity;
    double m_weight = 0; // 0 = m_impl alone; 0 < m_weight < 1 = (1 - m_weight) * m_impl + m_weight * m_other
    std::shared_ptr<const Impl> m_impl;
    std::shared_ptr<const Impl> m_other;
};
// n + 1 samples over 0..1 (eval at i / n), for the pixel loops
std::vector<float> table(const Points& points, Kind k, int n);
std::vector<float> table(const Shape& shape, int n);
std::vector<float> table(const Blend& blend, Kind k, int n);

// Keyframes on Clip::curveKeys (pure functions, times are clip frames t, source frame Clip::in + t stored, like Keys)
Points staticPoints(const Clip& c, Kind k);
void setStaticPoints(Clip& c, Kind k, const Points& points);
bool animated(const Clip& c, Kind k);
bool anyAnimated(const Clip& c);
// Curve at clip frame t: holds before first / after last keyframe, blends outputs in between using keyframe easing
Blend at(const Clip& c, Kind k, double t);
// Editable point list for a blend: exact `a` when not blended, otherwise the blend evaluated at the union of both
// curves' knot x coordinates (for creating a keyframe or starting an edit between two keyframes)
Points sampled(const Blend& blend, Kind k);
const CurveKeyframe* keyAt(const Clip& c, Kind k, int t);
QVector<int> keyTimes(const Clip& c, Kind k);
void setKey(Clip& c, Kind k, int t, const Points& points); // sets or replaces (keeps ease)
void removeKey(Clip& c, Kind k, int t);                    // last one removed -> curve stays as static value
void setValue(Clip& c, Kind k, int t, const Points& points); // animated -> setKey at t, else static curve
void setEase(Clip& c, Kind k, int t, KeyEase ease);
void moveKey(Clip& c, Kind k, int from, int to);
void clear(Clip& c, Kind k); // all keyframes removed, static curve stays

} // namespace GradeCurves
