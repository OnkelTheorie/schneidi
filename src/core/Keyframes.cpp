// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Keyframes.h"

#include "core/EffectRegistry.h"
#include "core/GradeCurves.h"
#include "core/GradeWindows.h"
#include "core/I18n.h"

#include <QHash>
#include <QMap>
#include <QReadWriteLock>

#include <algorithm>
#include <cmath>
#include <deque>

namespace {

constexpr double kBig = 1e9;
constexpr Keys::ParamInfo kParams[] = {
    {AnimParam::ZoomX, "zoomX", false, N_("Zoom X"), 0, 100},
    {AnimParam::ZoomY, "zoomY", false, N_("Zoom Y"), 0, 100},
    {AnimParam::PosX, "posX", false, N_("Position X"), -kBig, kBig},
    {AnimParam::PosY, "posY", false, N_("Position Y"), -kBig, kBig},
    {AnimParam::Rotation, "rotation", false, N_("Rotation"), -kBig, kBig},
    {AnimParam::TiltX, "tiltX", false, N_("Kippen X"), -89, 89},
    {AnimParam::TiltY, "tiltY", false, N_("Kippen Y"), -89, 89},
    {AnimParam::Fov, "fov", false, N_("Perspektive"), 5, 120},
    {AnimParam::CropLeft, "cropLeft", false, N_("Beschneiden links"), 0, kBig},
    {AnimParam::CropRight, "cropRight", false, N_("Beschneiden rechts"), 0, kBig},
    {AnimParam::CropTop, "cropTop", false, N_("Beschneiden oben"), 0, kBig},
    {AnimParam::CropBottom, "cropBottom", false, N_("Beschneiden unten"), 0, kBig},
    {AnimParam::Opacity, "opacity", false, N_("Deckkraft"), 0, 100},
    {AnimParam::TitleSize, "titleSize", false, N_("Textgröße"), 1, 400},
    {AnimParam::TitlePosX, "titlePosX", false, N_("Text Position X"), -kBig, kBig},
    {AnimParam::TitlePosY, "titlePosY", false, N_("Text Position Y"), -kBig, kBig},
    {AnimParam::TitleColor, "titleColor", true, N_("Textfarbe"), 0, 0},
    {AnimParam::Volume, "volume", false, N_("Lautstärke"), kMinVolumeDb, kMaxVolumeDb},
    {AnimParam::Pan, "pan", false, "Pan", -100, 100},
    // Effect parameter: name and range from the EffectRegistry
    {AnimParam::FxBrightness, "fxBrightness", false, nullptr, 0, 0},
    {AnimParam::FxContrast, "fxContrast", false, nullptr, 0, 0},
    {AnimParam::FxSaturation, "fxSaturation", false, nullptr, 0, 0},
    {AnimParam::FxTemp, "fxTemp", false, nullptr, 0, 0},
    {AnimParam::FxTint, "fxTint", false, nullptr, 0, 0},
    {AnimParam::FxBlur, "fxBlur", false, nullptr, 0, 0},
    {AnimParam::GradeLiftY, "gradeLiftY", false, nullptr, 0, 0},
    {AnimParam::GradeLiftR, "gradeLiftR", false, nullptr, 0, 0},
    {AnimParam::GradeLiftG, "gradeLiftG", false, nullptr, 0, 0},
    {AnimParam::GradeLiftB, "gradeLiftB", false, nullptr, 0, 0},
    {AnimParam::GradeGammaY, "gradeGammaY", false, nullptr, 0, 0},
    {AnimParam::GradeGammaR, "gradeGammaR", false, nullptr, 0, 0},
    {AnimParam::GradeGammaG, "gradeGammaG", false, nullptr, 0, 0},
    {AnimParam::GradeGammaB, "gradeGammaB", false, nullptr, 0, 0},
    {AnimParam::GradeGainY, "gradeGainY", false, nullptr, 0, 0},
    {AnimParam::GradeGainR, "gradeGainR", false, nullptr, 0, 0},
    {AnimParam::GradeGainG, "gradeGainG", false, nullptr, 0, 0},
    {AnimParam::GradeGainB, "gradeGainB", false, nullptr, 0, 0},
    {AnimParam::GradeOffsetY, "gradeOffsetY", false, nullptr, 0, 0},
    {AnimParam::GradeOffsetR, "gradeOffsetR", false, nullptr, 0, 0},
    {AnimParam::GradeOffsetG, "gradeOffsetG", false, nullptr, 0, 0},
    {AnimParam::GradeOffsetB, "gradeOffsetB", false, nullptr, 0, 0},
    {AnimParam::GradeContrast, "gradeContrast", false, nullptr, 0, 0},
    {AnimParam::GradePivot, "gradePivot", false, nullptr, 0, 0},
    {AnimParam::GradeSaturation, "gradeSaturation", false, nullptr, 0, 0},
    {AnimParam::GradeTemp, "gradeTemp", false, nullptr, 0, 0},
    {AnimParam::GradeTint, "gradeTint", false, nullptr, 0, 0},
    {AnimParam::GradeExposure, "gradeExposure", false, nullptr, 0, 0},
    {AnimParam::ShapeWidth, "shapeWidth", false, N_("Form Breite"), 0, kBig},
    {AnimParam::ShapeHeight, "shapeHeight", false, N_("Form Höhe"), 0, kBig},
    {AnimParam::ShapeRotation, "shapeRotation", false, N_("Form Drehung"), -kBig, kBig},
    {AnimParam::ShapeReveal, "shapeReveal", false, N_("Rand gezeichnet"), 0, 100},
    {AnimParam::TitleOutlineWidth, "titleOutlineWidth", false, N_("Randbreite"), 0, 2000},
    {AnimParam::TitleOutlineColor, "titleOutlineColor", true, N_("Umrandungsfarbe"), 0, 0},
    {AnimParam::TitleBoxPad, "titleBoxPad", false, "", 0, 500},
    {AnimParam::TitleBoxColor, "titleBoxColor", true, N_("Hintergrundfarbe"), 0, 0},
    {AnimParam::FillBlur, "fillBlur", false, "", 0, 100},
    {AnimParam::FillDim, "fillDim", false, "", 0, 100},
};

// Dynamic effect parameters (Keys::effectParam): interned per "fx:<effect>:<key>". Read from render threads too
// (render filters call valueAt -> info), hence the lock; a deque keeps the ParamInfo addresses stable.
struct DynamicParam {
    QString effectId, key;
    QByteArray id;
    Keys::ParamInfo info;
};
struct DynamicTable {
    QReadWriteLock lock;
    std::deque<DynamicParam> list;
    QHash<QString, int> byId;
};
DynamicTable& dynamicTable()
{
    static DynamicTable t;
    return t;
}

bool slowStart(KeyEase e) { return e == KeyEase::EaseOut || e == KeyEase::EaseInOut; }
bool slowEnd(KeyEase e) { return e == KeyEase::EaseIn || e == KeyEase::EaseInOut; }
bool slowStart(const Keyframe& k) { return slowStart(k.ease); }
bool slowEnd(const Keyframe& k) { return slowEnd(k.ease); }

// Interpolation between two keyframes (u = 0..1): Ease Out at the first = start slowly, Ease In at the second = arrive slowly
double shape(KeyEase a, KeyEase b, double u)
{
    if (slowStart(a) && slowEnd(b)) return (1.0 - std::cos(u * M_PI)) / 2.0;
    if (slowStart(a)) return 1.0 - std::cos(u * M_PI / 2.0);
    if (slowEnd(b)) return std::sin(u * M_PI / 2.0);
    return u;
}
double shape(const Keyframe& a, const Keyframe& b, double u) { return shape(a.ease, b.ease, u); }

// Bezier section (at least one side Bezier): cubic curve through (0, a.value) .. (D, b.value) in frames/value.
// Sides without Bezier get a derived handle: Ease = flat, otherwise a third along the straight line
// (Linear-Linear thus gives exactly the straight line).
bool bezierSegment(const Keyframe& a, const Keyframe& b) { return a.ease == KeyEase::Bezier || b.ease == KeyEase::Bezier; }

// Shorten handle to the section length, slope stays
void clampHandle(double& dt, double& dv, double maxAbs)
{
    if (std::abs(dt) <= maxAbs || dt == 0) return;
    dv *= maxAbs / std::abs(dt);
    dt = dt > 0 ? maxAbs : -maxAbs;
}

struct Controls {
    double x1, y1, x2, y2; // x relative to a (frames), y = value
};

Controls controls(const Keyframe& a, const Keyframe& b)
{
    const double D = b.frame - a.frame;
    const double dv = b.value - a.value;
    Controls c{};
    if (a.ease == KeyEase::Bezier) {
        double dt = std::max(0.0, a.outDt), v = a.outDv;
        clampHandle(dt, v, D);
        c.x1 = dt;
        c.y1 = a.value + v;
    } else {
        c.x1 = D / 3;
        c.y1 = slowStart(a) ? a.value : a.value + dv / 3;
    }
    if (b.ease == KeyEase::Bezier) {
        double dt = std::min(0.0, b.inDt), v = b.inDv;
        clampHandle(dt, v, D);
        c.x2 = D + dt;
        c.y2 = b.value + v;
    } else {
        c.x2 = 2 * D / 3;
        c.y2 = slowEnd(b) ? b.value : b.value - dv / 3;
    }
    return c;
}

double cubic(double p0, double p1, double p2, double p3, double u)
{
    const double v = 1 - u;
    return v * v * v * p0 + 3 * v * v * u * p1 + 3 * v * u * u * p2 + u * u * u * p3;
}

// Curve parameter u at time x (frames after a). x(u) rises monotonically because both handles lie within the section.
double solveU(const Controls& c, double D, double x)
{
    if (x <= 0) return 0;
    if (x >= D) return 1;
    double lo = 0, hi = 1;
    for (int i = 0; i < 48; ++i) {
        const double mid = (lo + hi) / 2;
        (cubic(0, c.x1, c.x2, D, mid) < x ? lo : hi) = mid;
    }
    return (lo + hi) / 2;
}

double bezierValue(const Keyframe& a, const Keyframe& b, double x)
{
    const Controls c = controls(a, b);
    const double D = b.frame - a.frame;
    return cubic(a.value, c.y1, c.y2, b.value, solveU(c, D, x));
}

// Derived handle of a keyframe without Bezier (relative), matching controls()
void derivedHandle(const KeyTrack& k, int i, bool out, double* dt, double* dv)
{
    *dt = *dv = 0;
    const int j = out ? i + 1 : i - 1;
    if (j < 0 || j >= k.size()) return;
    const double D = std::abs(k[j].frame - k[i].frame);
    *dt = out ? D / 3 : -D / 3;
    const bool flat = out ? slowStart(k[i]) : slowEnd(k[i]);
    *dv = flat ? 0 : (k[j].value - k[i].value) / 3;
}

// Splitting in a Bezier section: split the curve at the new edges (de Casteljau) so that both parts
// follow exactly the old curve. l ends with the keyframe at leftEnd, r starts with the one at cut.
double mix(double a, double b, double w, bool color)
{
    if (!color) return a + (b - a) * w;
    const QColor ca = Keys::toColor(a), cb = Keys::toColor(b);
    auto ch = [w](int x, int y) { return std::clamp(int(std::lround(x + (y - x) * w)), 0, 255); };
    return Keys::fromColor(QColor(ch(ca.red(), cb.red()), ch(ca.green(), cb.green()), ch(ca.blue(), cb.blue()),
                                  ch(ca.alpha(), cb.alpha())));
}

bool inList(const QVector<AnimParam>& params, AnimParam p) { return params.isEmpty() || params.contains(p); }

void sortTrack(KeyTrack& k)
{
    std::sort(k.begin(), k.end(), [](const Keyframe& a, const Keyframe& b) { return a.frame < b.frame; });
}

} // namespace

namespace Keys {

AnimParam effectParam(const QString& effectId, const QString& key)
{
    const QString id = QStringLiteral("fx:%1:%2").arg(effectId, key);
    DynamicTable& t = dynamicTable();
    {
        QReadLocker lock(&t.lock);
        if (const auto it = t.byId.constFind(id); it != t.byId.cend()) return AnimParam(kEffectParamBase + *it);
    }
    QWriteLocker lock(&t.lock);
    if (const auto it = t.byId.constFind(id); it != t.byId.cend()) return AnimParam(kEffectParamBase + *it);
    const int n = int(t.list.size());
    const AnimParam p = AnimParam(kEffectParamBase + n);
    t.list.push_back(DynamicParam{effectId, key, id.toUtf8(), {}});
    DynamicParam& d = t.list.back();
    d.info = ParamInfo{p, d.id.constData(), false, nullptr, -kBig, kBig};
    t.byId.insert(id, n);
    return p;
}

bool effectParamOf(AnimParam p, QString* effectId, QString* key)
{
    if (!isEffectParam(p)) return false;
    DynamicTable& t = dynamicTable();
    QReadLocker lock(&t.lock);
    const size_t i = size_t(int(p) - kEffectParamBase);
    if (i >= t.list.size()) return false;
    if (effectId) *effectId = t.list[i].effectId;
    if (key) *key = t.list[i].key;
    return true;
}

const ParamInfo& info(AnimParam p)
{
    if (isEffectParam(p)) {
        DynamicTable& t = dynamicTable();
        QReadLocker lock(&t.lock);
        if (const size_t i = size_t(int(p) - kEffectParamBase); i < t.list.size()) return t.list[i].info;
        return kParams[0];
    }
    for (const auto& i : kParams)
        if (i.param == p) return i;
    return kParams[0];
}

bool fromId(const QString& id, AnimParam* p)
{
    if (id.startsWith(QLatin1String("fx:"))) { // "fx:<effect id>:<key>" (the key may contain ':')
        const qsizetype sep = id.indexOf(':', 3);
        if (sep <= 3 || sep + 1 >= id.size()) return false;
        *p = effectParam(id.mid(3, sep - 3), id.mid(sep + 1));
        return true;
    }
    for (const auto& i : kParams)
        if (id == QLatin1String(i.id)) {
            *p = i.param;
            return true;
        }
    return false;
}

QString label(AnimParam p)
{
    if (p == AnimParam::TitleBoxPad) return QStringLiteral("%1: %2").arg(T("Hintergrund"), T("Abstand"));
    if (p == AnimParam::FillBlur) return QStringLiteral("%1: %2").arg(T("Hintergrund"), T("Unschärfe"));
    if (p == AnimParam::FillDim) return QStringLiteral("%1: %2").arg(T("Hintergrund"), T("Abdunkeln"));
    const ParamInfo& i = info(p);
    if (i.name) return T(i.name);
    const EffectDescriptor* e = nullptr;
    const EffectParam* ep = nullptr;
    if (EffectRegistry::paramFor(p, &e, &ep)) return QStringLiteral("%1: %2").arg(e->name, ep->label);
    QString effectId, key;
    if (effectParamOf(p, &effectId, &key)) return QStringLiteral("%1: %2").arg(effectId, key); // plugin missing
    return QString::fromLatin1(i.id);
}

void range(AnimParam p, double* lo, double* hi)
{
    const ParamInfo& i = info(p);
    *lo = i.min;
    *hi = i.max;
    const EffectDescriptor* e = nullptr;
    const EffectParam* ep = nullptr;
    if (!i.name && EffectRegistry::paramFor(p, &e, &ep)) {
        *lo = ep->min;
        *hi = ep->max;
    }
}

double staticValue(const Clip& c, AnimParam p)
{
    const ClipTransform& t = c.transform;
    switch (p) {
    case AnimParam::ZoomX: return t.zoomX;
    case AnimParam::ZoomY: return t.zoomY;
    case AnimParam::PosX: return t.posX;
    case AnimParam::PosY: return t.posY;
    case AnimParam::Rotation: return t.rotation;
    case AnimParam::TiltX: return t.tiltX;
    case AnimParam::TiltY: return t.tiltY;
    case AnimParam::Fov: return t.fov;
    case AnimParam::CropLeft: return t.cropLeft;
    case AnimParam::CropRight: return t.cropRight;
    case AnimParam::CropTop: return t.cropTop;
    case AnimParam::CropBottom: return t.cropBottom;
    case AnimParam::Opacity: return t.opacity;
    case AnimParam::TitleSize: return c.title.size;
    case AnimParam::TitlePosX: return c.title.posX;
    case AnimParam::TitlePosY: return c.title.posY;
    case AnimParam::TitleColor: return fromColor(c.title.color);
    case AnimParam::TitleOutlineWidth: return c.title.outlineWidth;
    case AnimParam::TitleOutlineColor: return fromColor(c.title.outlineColor);
    case AnimParam::TitleBoxPad: return c.title.boxPad;
    case AnimParam::TitleBoxColor: return fromColor(c.title.boxColor);
    case AnimParam::FillBlur: return t.fillBlur;
    case AnimParam::FillDim: return t.fillDim;
    case AnimParam::ShapeWidth: return c.title.shape.width;
    case AnimParam::ShapeHeight: return c.title.shape.height;
    case AnimParam::ShapeRotation: return c.title.shape.rotation;
    case AnimParam::ShapeReveal: return c.title.shape.reveal;
    case AnimParam::Volume: return c.volumeDb;
    case AnimParam::Pan: return c.pan;
    default: break;
    }
    // Effect parameter: value is in the effect instance (if the effect is missing: default)
    QString effectId, key;
    if (effectParamOf(p, &effectId, &key)) return EffectRegistry::value(c, effectId, key).toDouble();
    const EffectDescriptor* e = nullptr;
    const EffectParam* ep = nullptr;
    if (EffectRegistry::paramFor(p, &e, &ep)) return EffectRegistry::value(c, e->id, ep->key).toDouble();
    return 0;
}

void setStaticValue(Clip& c, AnimParam p, double v)
{
    ClipTransform& t = c.transform;
    switch (p) {
    case AnimParam::ZoomX: t.zoomX = v; break;
    case AnimParam::ZoomY: t.zoomY = v; break;
    case AnimParam::PosX: t.posX = v; break;
    case AnimParam::PosY: t.posY = v; break;
    case AnimParam::Rotation: t.rotation = v; break;
    case AnimParam::TiltX: t.tiltX = v; break;
    case AnimParam::TiltY: t.tiltY = v; break;
    case AnimParam::Fov: t.fov = v; break;
    case AnimParam::CropLeft: t.cropLeft = v; break;
    case AnimParam::CropRight: t.cropRight = v; break;
    case AnimParam::CropTop: t.cropTop = v; break;
    case AnimParam::CropBottom: t.cropBottom = v; break;
    case AnimParam::Opacity: t.opacity = v; break;
    case AnimParam::TitleSize: c.title.size = v; break;
    case AnimParam::TitlePosX: c.title.posX = v; break;
    case AnimParam::TitlePosY: c.title.posY = v; break;
    case AnimParam::TitleColor: c.title.color = toColor(v); break;
    case AnimParam::TitleOutlineWidth: c.title.outlineWidth = v; break;
    case AnimParam::TitleOutlineColor: c.title.outlineColor = toColor(v); break;
    case AnimParam::TitleBoxPad: c.title.boxPad = v; break;
    case AnimParam::TitleBoxColor: c.title.boxColor = toColor(v); break;
    case AnimParam::FillBlur: t.fillBlur = v; break;
    case AnimParam::FillDim: t.fillDim = v; break;
    case AnimParam::ShapeWidth: c.title.shape.width = v; break;
    case AnimParam::ShapeHeight: c.title.shape.height = v; break;
    case AnimParam::ShapeRotation: c.title.shape.rotation = v; break;
    case AnimParam::ShapeReveal: c.title.shape.reveal = v; break;
    case AnimParam::Volume: c.volumeDb = v; break;
    case AnimParam::Pan: c.pan = v; break;
    default: {
        // Effect parameter: only write into an existing instance (if the effect is missing, there is nothing to change)
        QString effectId, key;
        if (effectParamOf(p, &effectId, &key)) {
            if (EffectInstance* inst = EffectRegistry::instance(c, effectId)) inst->params[key] = v;
            break;
        }
        const EffectDescriptor* e = nullptr;
        const EffectParam* ep = nullptr;
        if (EffectRegistry::paramFor(p, &e, &ep))
            if (EffectInstance* inst = EffectRegistry::instance(c, e->id)) inst->params[ep->key] = v;
        break;
    }
    }
}

bool animated(const Clip& c, AnimParam p)
{
    const auto it = c.keys.constFind(p);
    return it != c.keys.cend() && !it->isEmpty();
}

bool hasKeys(const Clip& c)
{
    for (const KeyTrack& k : c.keys)
        if (!k.isEmpty()) return true;
    for (const CurveKeyTrack& k : c.curveKeys)
        if (!k.isEmpty()) return true;
    return false;
}

double easeWeight(KeyEase a, KeyEase b, double u)
{
    if (a == KeyEase::Bezier) a = KeyEase::Linear;
    if (b == KeyEase::Bezier) b = KeyEase::Linear;
    return shape(a, b, u);
}

double valueAt(const Clip& c, AnimParam p, double t)
{
    const auto it = c.keys.constFind(p);
    if (it == c.keys.cend() || it->isEmpty()) return staticValue(c, p);
    const KeyTrack& k = *it;
    const double s = c.in + t; // source frame
    if (s <= k.first().frame) return k.first().value;
    if (s >= k.last().frame) return k.last().value;
    // The first key at or after s (binary search; keys are sorted by frame). k[0] < s < k.last() here, so it is one of
    // k[1..]; with several keys on one frame the first of them, as a linear search from the front would find
    const auto bIt = std::partition_point(k.cbegin() + 1, k.cend(), [s](const Keyframe& key) { return s > key.frame; });
    if (bIt != k.cend()) {
        const Keyframe& a = *(bIt - 1);
        const Keyframe& b = *bIt;
        if (s == b.frame) return b.value; // exactly (a + (b - a) misses it by a rounding error)
        const double u = (s - a.frame) / double(b.frame - a.frame);
        const bool color = info(p).color;
        if (bezierSegment(a, b) && !color) return bezierValue(a, b, s - a.frame);
        // Colors: Bezier sides like linear (handles have no color value)
        auto plain = [](Keyframe k) {
            if (k.ease == KeyEase::Bezier) k.ease = KeyEase::Linear;
            return k;
        };
        return mix(a.value, b.value, shape(plain(a), plain(b), u), color);
    }
    return k.last().value;
}

std::optional<double> baseValue(const Clip& c, AnimParam p, int t)
{
    const auto it = c.keys.constFind(p);
    if (it == c.keys.cend() || it->isEmpty()) return staticValue(c, p);
    const KeyTrack& k = *it;
    const auto base = [](const Keyframe& x) { return x.accent ? x.base : std::optional(x.value); };
    const int s = c.in + t;
    int i = 0; // the keyframe in force at t: the last one up to it, else the first one
    while (i + 1 < k.size() && k[i + 1].frame <= s) ++i;
    if (k[i].frame >= s || i + 1 == k.size()) return base(k[i]);
    // Between two: off the accents the curve itself, inside one the value both rest on. On top of an animation the
    // value in the middle of an accent cannot be told from the keyframes
    const Keyframe &a = k[i], &b = k[i + 1];
    if (!a.accent && !b.accent) return valueAt(c, p, t);
    const std::optional<double> x = base(a), y = base(b);
    const auto same = [](double u, double v) { return std::abs(u - v) < 1e-9; };
    if (!x || !y) return std::nullopt;
    if (same(a.value, *x) && same(b.value, *y)) return valueAt(c, p, t);
    return same(*x, *y) ? x : std::nullopt;
}

const Keyframe* keyAt(const Clip& c, AnimParam p, int t)
{
    const auto it = c.keys.constFind(p);
    if (it == c.keys.cend()) return nullptr;
    for (const Keyframe& k : *it)
        if (k.frame == c.in + t) return &k;
    return nullptr;
}

double setVolumeLevel(Clip& c, double db)
{
    KeyTrack& keys = c.keys[AnimParam::Volume];
    double top = kMinVolumeDb, low = kMaxVolumeDb;
    for (const Keyframe& k : keys) {
        top = std::max(top, k.value);
        low = std::min(low, k.value);
    }
    const double level = keys.isEmpty() || (top - low < 1e-9 && top < c.volumeDb) ? c.volumeDb : top;
    const double delta = db - level;
    for (Keyframe& k : keys) k.value = std::clamp(k.value + delta, kMinVolumeDb, kMaxVolumeDb);
    if (keys.isEmpty()) c.keys.remove(AnimParam::Volume);
    c.volumeDb = std::clamp(c.volumeDb + delta, kMinVolumeDb, kMaxVolumeDb);
    return delta;
}

void setKey(Clip& c, AnimParam p, int t, double v)
{
    KeyTrack& k = c.keys[p];
    for (Keyframe& x : k)
        if (x.frame == c.in + t) {
            if (x.value != v) x.setByHand();
            x.value = v;
            return;
        }
    k << Keyframe{c.in + t, v, KeyEase::Linear};
    sortTrack(k);
}

void removeKey(Clip& c, AnimParam p, int t)
{
    auto it = c.keys.find(p);
    if (it == c.keys.end()) return;
    const double v = valueAt(c, p, t);
    it->erase(std::remove_if(it->begin(), it->end(), [&](const Keyframe& k) { return k.frame == c.in + t; }), it->end());
    if (it->isEmpty()) {
        c.keys.erase(it);
        setStaticValue(c, p, v); // like DaVinci: the value stays
    }
}

void setValue(Clip& c, AnimParam p, int t, double v)
{
    if (animated(c, p)) setKey(c, p, t, v);
    else setStaticValue(c, p, v);
}

void clear(Clip& c, AnimParam p)
{
    c.keys.remove(p);
}

QVector<int> keyTimes(const Clip& c, const QVector<AnimParam>& params)
{
    QVector<int> out;
    for (auto it = c.keys.cbegin(); it != c.keys.cend(); ++it) {
        if (!inList(params, it.key())) continue;
        for (const Keyframe& k : *it) out << k.frame - c.in;
    }
    if (params.isEmpty())
        for (const CurveKeyTrack& track : c.curveKeys)
            for (const CurveKeyframe& k : track) out << k.frame - c.in;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool linearBetween(const Clip& c, AnimParam p, int t0, int t1)
{
    const auto it = c.keys.constFind(p);
    if (it == c.keys.cend() || it->size() < 2) return true;
    const KeyTrack& k = *it;
    const int s0 = c.in + t0, s1 = c.in + t1;
    for (int i = 1; i < k.size(); ++i) {
        const Keyframe& a = k[i - 1];
        const Keyframe& b = k[i];
        if (s1 <= a.frame || s0 >= b.frame) continue; // section does not touch this segment
        if (bezierSegment(a, b) && !info(p).color) {
            // Bezier: only a horizontal curve is certainly linear (otherwise compute frame by frame)
            const Controls ctl = controls(a, b);
            if (a.value == b.value && ctl.y1 == a.value && ctl.y2 == a.value) continue;
            return false;
        }
        if (a.value == b.value) continue;
        if (shape(a, b, 0.5) != 0.5) return false;
    }
    return true;
}

namespace {

template <typename Key>
QVector<Key> onePerFrameImpl(const QVector<Key>& mapped, const QVector<double>& exact)
{
    const auto at = [&](int i) { return i < exact.size() ? exact[i] : double(mapped[i].frame); };
    // Keys per frame, the one closest to it first
    QMap<int, QVector<int>> on;
    for (int i = 0; i < mapped.size(); ++i) on[mapped[i].frame] << i;
    for (QVector<int>& g : on)
        std::stable_sort(g.begin(), g.end(), [&](int a, int b) {
            return std::abs(at(a) - mapped[a].frame) < std::abs(at(b) - mapped[b].frame) - 1e-9;
        });
    QMap<int, Key> out;
    for (auto it = on.cbegin(); it != on.cend(); ++it) out.insert(it.key(), mapped[it.value().first()]);
    // The others onto the free frame next to it on their side (the one nearest to it): the curve keeps its shape
    for (auto it = on.cbegin(); it != on.cend(); ++it) {
        const int f = it.key();
        for (const int side : {-1, 1}) {
            int best = -1;
            for (int k = 1; k < it.value().size(); ++k) {
                const int i = it.value()[k];
                if ((at(i) - f) * side <= 0) continue;
                if (best < 0 || std::abs(at(i) - (f + side)) < std::abs(at(best) - (f + side))) best = i;
            }
            if (best >= 0 && !out.contains(f + side)) {
                Key kf = mapped[best];
                kf.frame = f + side;
                out.insert(kf.frame, kf);
            }
        }
    }
    return QVector<Key>(out.begin(), out.end());
}

} // namespace

KeyTrack onePerFrame(const KeyTrack& mapped, const QVector<double>& exact)
{
    return onePerFrameImpl(mapped, exact);
}

CurveKeyTrack onePerFrame(const CurveKeyTrack& mapped, const QVector<double>& exact)
{
    return onePerFrameImpl(mapped, exact);
}

void rescaleHandles(const KeyTrack& before, KeyTrack& after)
{
    const int n = std::min(before.size(), after.size());
    for (int i = 0; i < n; ++i) {
        if (after[i].ease != KeyEase::Bezier) continue;
        auto ratio = [&](int j) {
            const double o = before[j].frame - before[i].frame, nw = after[j].frame - after[i].frame;
            return o != 0 ? nw / o : 1.0;
        };
        const double rPrev = i > 0 ? ratio(i - 1) : i + 1 < n ? ratio(i + 1) : 1.0;
        const double rNext = i + 1 < n ? ratio(i + 1) : rPrev;
        // only the time stretches, the handle's value stays; reversed swaps in and out
        const double inDt = before[i].inDt * rPrev, inDv = before[i].inDv;
        const double outDt = before[i].outDt * rNext, outDv = before[i].outDv;
        const bool flip = rPrev < 0 || rNext < 0;
        after[i].inDt = flip ? outDt : inDt;
        after[i].inDv = flip ? outDv : inDv;
        after[i].outDt = flip ? inDt : outDt;
        after[i].outDv = flip ? inDv : outDv;
    }
}

void setEase(Clip& c, const QVector<int>& times, KeyEase ease, const QVector<AnimParam>& params)
{
    for (auto it = c.keys.begin(); it != c.keys.end(); ++it) {
        if (!inList(params, it.key())) continue;
        KeyTrack& k = *it;
        QVector<int> fresh; // newly Bezier: compute smooth handles once all interpolations are set
        for (int i = 0; i < k.size(); ++i)
            if (times.contains(k[i].frame - c.in)) {
                if (ease == KeyEase::Bezier && k[i].ease != KeyEase::Bezier) fresh << i;
                if (k[i].ease != ease) k[i].setByHand();
                k[i].ease = ease;
            }
        for (int i : fresh) autoHandles(k, i);
    }
    if (params.isEmpty()) {
        const KeyEase plain = ease == KeyEase::Bezier ? KeyEase::Linear : ease;
        for (CurveKeyTrack& k : c.curveKeys)
            for (CurveKeyframe& kf : k)
                if (times.contains(kf.frame - c.in)) kf.ease = plain;
    }
}

void autoHandles(KeyTrack& k, int i)
{
    if (i < 0 || i >= k.size()) return;
    Keyframe& key = k[i];
    key.setByHand();
    const Keyframe* prev = i > 0 ? &k[i - 1] : nullptr;
    const Keyframe* next = i + 1 < k.size() ? &k[i + 1] : nullptr;
    // Slope like Catmull-Rom; flat at peaks/valleys and at the ends (no overshoot)
    double slope = 0;
    if (prev && next && (key.value - prev->value) * (next->value - key.value) > 0)
        slope = (next->value - prev->value) / double(next->frame - prev->frame);
    const double inLen = prev ? (key.frame - prev->frame) / 3.0 : next ? (next->frame - key.frame) / 3.0 : 0;
    const double outLen = next ? (next->frame - key.frame) / 3.0 : inLen;
    key.inDt = -inLen;
    key.inDv = -inLen * slope;
    key.outDt = outLen;
    key.outDv = outLen * slope;
}

bool handle(const KeyTrack& k, int i, bool out, double* dt, double* dv)
{
    *dt = *dv = 0;
    if (i < 0 || i >= k.size()) return false;
    const int j = out ? i + 1 : i - 1;
    if (j < 0 || j >= k.size()) return false;
    const Keyframe& key = k[i];
    if (key.ease != KeyEase::Bezier) {
        derivedHandle(k, i, out, dt, dv);
        return true;
    }
    *dt = out ? std::max(0.0, key.outDt) : std::min(0.0, key.inDt);
    *dv = out ? key.outDv : key.inDv;
    clampHandle(*dt, *dv, std::abs(k[j].frame - key.frame));
    return true;
}

void setHandle(KeyTrack& k, int i, bool out, double dt, double dv, bool broken)
{
    if (i < 0 || i >= k.size()) return;
    Keyframe& key = k[i];
    key.setByHand();
    if (key.ease != KeyEase::Bezier) { // take over the previous shape of both sides as handles
        derivedHandle(k, i, false, &key.inDt, &key.inDv);
        derivedHandle(k, i, true, &key.outDt, &key.outDv);
        if (i == 0) {
            key.inDt = -key.outDt;
            key.inDv = -key.outDv;
        }
        if (i + 1 == k.size()) {
            key.outDt = -key.inDt;
            key.outDv = -key.inDv;
        }
        key.ease = KeyEase::Bezier;
    }
    dt = out ? std::max(0.0, dt) : std::min(0.0, dt);
    (out ? key.outDt : key.inDt) = dt;
    (out ? key.outDv : key.inDv) = dv;
    if (broken || dt == 0) return;
    // like DaVinci: handles stay on a line (same slope), the length of the other side stays
    const double slope = dv / dt;
    if (out) key.inDv = key.inDt * slope;
    else key.outDv = key.outDt * slope;
}

void removeAt(Clip& c, const QVector<int>& times, const QVector<AnimParam>& params)
{
    const QList<AnimParam> keys = c.keys.keys();
    for (AnimParam p : keys) {
        if (!inList(params, p)) continue;
        for (int t : times) removeKey(c, p, t);
    }
    if (params.isEmpty()) {
        const QList<QString> curveIds = c.curveKeys.keys();
        for (const QString& id : curveIds) {
            GradeCurves::Kind kind;
            if (!GradeCurves::fromKey(id, &kind)) continue;
            for (int t : times) GradeCurves::removeKey(c, kind, t);
        }
    }
}

void move(Clip& c, const QVector<int>& times, int delta, const QVector<AnimParam>& params)
{
    if (delta == 0) return;
    for (auto it = c.keys.begin(); it != c.keys.end(); ++it) {
        if (!params.isEmpty() && !params.contains(it.key())) continue;
        KeyTrack moved, kept;
        for (const Keyframe& k : *it) {
            if (times.contains(k.frame - c.in)) {
                Keyframe m = k;
                m.frame += delta;
                m.setByHand();
                moved << m;
            } else {
                kept << k;
            }
        }
        if (moved.isEmpty()) continue;
        // Moved keyframes win against those already at the target
        kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const Keyframe& k) {
            return std::any_of(moved.begin(), moved.end(), [&](const Keyframe& m) { return m.frame == k.frame; });
        }), kept.end());
        *it = kept + moved;
        sortTrack(*it);
    }
    if (params.isEmpty()) {
        for (auto it = c.curveKeys.begin(); it != c.curveKeys.end(); ++it) {
            CurveKeyTrack moved, kept;
            for (const CurveKeyframe& k : *it) {
                if (times.contains(k.frame - c.in)) {
                    CurveKeyframe m = k;
                    m.frame += delta;
                    moved << m;
                } else {
                    kept << k;
                }
            }
            if (moved.isEmpty()) continue;
            kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const CurveKeyframe& k) {
                return std::any_of(moved.begin(), moved.end(), [&](const CurveKeyframe& m) { return m.frame == k.frame; });
            }), kept.end());
            *it = kept + moved;
            std::sort(it->begin(), it->end(), [](const CurveKeyframe& a, const CurveKeyframe& b) { return a.frame < b.frame; });
        }
    }
}

void convert(Clip& c, AnimParam p, const std::function<double(double)>& f, double slope)
{
    setStaticValue(c, p, f(staticValue(c, p)));
    const auto it = c.keys.find(p);
    if (it == c.keys.end()) return;
    for (Keyframe& k : *it) {
        k.value = f(k.value);
        if (k.base) k.base = f(*k.base);
        k.inDv *= slope;
        k.outDv *= slope;
    }
}

void shiftWithIn(Clip& c, int delta)
{
    if (delta == 0) return;
    for (auto it = c.keys.begin(); it != c.keys.end(); ++it)
        if (!GradeWindows::followsContent(it.key()))
            for (Keyframe& k : *it) k.frame += delta; // order and distances stay, handles are relative
    for (CurveKeyTrack& track : c.curveKeys)
        for (CurveKeyframe& k : track) k.frame += delta;
}

void split(const Clip& original, Clip& left, Clip& right)
{
    // Like DaVinci: both parts keep all keyframes (source frames stay the same). Keys outside a part
    // are invisible but still determine the course -> curve of any shape exactly as before, and when
    // a part is dragged back out the animation is there again (as after trimming).
    left.keys = original.keys;
    right.keys = original.keys;
    left.curveKeys = original.curveKeys;
    right.curveKeys = original.curveKeys;
}

bool hasTransform(const Clip& c)
{
    if (!c.transform.transformOn) return false;
    if (c.transform.hasTransform()) return true;
    for (AnimParam p : {AnimParam::ZoomX, AnimParam::ZoomY, AnimParam::PosX, AnimParam::PosY, AnimParam::Rotation,
                        AnimParam::TiltX, AnimParam::TiltY})
        if (animated(c, p)) return true;
    return false;
}

bool hasTilt(const Clip& c)
{
    if (!c.transform.transformOn) return false;
    return c.transform.hasTilt() || animated(c, AnimParam::TiltX) || animated(c, AnimParam::TiltY);
}

bool hasCrop(const Clip& c)
{
    if (!c.transform.cropOn) return false;
    if (c.transform.hasCrop()) return true;
    for (AnimParam p : {AnimParam::CropLeft, AnimParam::CropRight, AnimParam::CropTop, AnimParam::CropBottom})
        if (animated(c, p)) return true;
    return false;
}

bool hasOpacity(const Clip& c)
{
    return c.transform.compositeOn && (c.transform.hasOpacity() || animated(c, AnimParam::Opacity));
}

} // namespace Keys
