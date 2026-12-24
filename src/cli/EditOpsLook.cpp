// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli edit operations for the look of clips: Color page grade, Inspector transform/crop/opacity,
// keyframes of any animatable value and Paste Attributes. Same Editor/Keys functions as the app.
#include "cli/CommandsDetail.h"
#include "core/CompGraph.h"

#include "core/Accents.h"
#include "core/ColorSpace.h"
#include "core/EffectRegistry.h"
#include "core/GameHud.h"
#include "core/GradeCurves.h"
#include "core/GradeQualifier.h"
#include "core/GradeStills.h"
#include "core/Project.h"
#include "engine/Snapshot.h"
#include "core/GradeWindows.h"
#include "core/NameBlur.h"
#include "core/Keyframes.h"
#include "core/Reframe.h"
#include "core/TimelineOps.h"
#include "engine/BarDetect.h"
#include "engine/ColorGrade.h"
#include "engine/KillFeedLines.h"
#include "engine/ReframeAnalysis.h"
#include "engine/TextRegions.h"
#include "engine/Tracker.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QLocale>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <optional>

namespace Cli::detail {

namespace {

// Animatable values with names for people/AIs (the project file ids are camelCase); effect parameters use
// "<effect>.<key>" (e.g. "grade.liftY", "blur.strength")
struct NamedParam {
    const char* name;
    AnimParam param;
};
constexpr NamedParam kNamed[] = {
    {"zoom_x", AnimParam::ZoomX},           {"zoom_y", AnimParam::ZoomY},
    {"x", AnimParam::PosX},                 {"y", AnimParam::PosY},
    {"rotation", AnimParam::Rotation},      {"tilt_x", AnimParam::TiltX},
    {"tilt_y", AnimParam::TiltY},           {"fov", AnimParam::Fov},
    {"crop_left", AnimParam::CropLeft},
    {"crop_right", AnimParam::CropRight},   {"crop_top", AnimParam::CropTop},
    {"crop_bottom", AnimParam::CropBottom}, {"opacity", AnimParam::Opacity},
    {"title_size", AnimParam::TitleSize},       {"title_x", AnimParam::TitlePosX},
    {"title_y", AnimParam::TitlePosY},          {"title_color", AnimParam::TitleColor},
    {"title_outline_width", AnimParam::TitleOutlineWidth},
    {"title_outline_color", AnimParam::TitleOutlineColor},
    {"title_box_padding", AnimParam::TitleBoxPad},
    {"title_box_color", AnimParam::TitleBoxColor},
    {"fit_blur", AnimParam::FillBlur},          {"fit_dim", AnimParam::FillDim},
    {"volume", AnimParam::Volume},              {"pan", AnimParam::Pan},
    {"shape_width", AnimParam::ShapeWidth},     {"shape_height", AnimParam::ShapeHeight},
    {"shape_rotation", AnimParam::ShapeRotation}, {"shape_reveal", AnimParam::ShapeReveal},
};

constexpr const char* kEaseNames[] = {"linear", "ease_in", "ease_out", "ease_in_out", "bezier"};

// Clip frame (0 = first frame of the clip) of timeline frame `at`, kept inside the clip
int localFrame(const Clip& c, int at) { return std::clamp(at - c.start, 0, c.length() - 1); }

void clampToRange(AnimParam p, double* v)
{
    double lo = 0, hi = 0;
    Keys::range(p, &lo, &hi);
    if (lo < hi) *v = std::clamp(*v, lo, hi);
}

// A transform value without `at`: with keyframes it is the base of the curve, the whole curve moves so that the clip's
// first frame gets the value - zoom scaled (an accent's punch stays the same punch around the new zoom), the others
// shifted (a shake stays a shake around the new place); without keyframes the static value
void setBase(Clip& c, AnimParam p, double v)
{
    const bool animated = Keys::animated(c, p);
    // An accent on the first frame peaks there: its base is the value it lands on again, not the peak
    const double old = animated ? Keys::baseValue(c, p).value_or(Keys::valueAt(c, p, 0)) : 0;
    Keys::setStaticValue(c, p, v); // also with keyframes: the value without them, what `info` shows as transform
    if (!animated) return;
    const bool scale = (p == AnimParam::ZoomX || p == AnimParam::ZoomY) && std::abs(old) > 1e-9;
    for (Keyframe& k : c.keys[p]) {
        for (double* x : {&k.value, k.base ? &*k.base : nullptr}) {
            if (!x) continue;
            *x = scale ? *x * v / old : *x + v - old;
            clampToRange(p, x);
        }
    }
}

// Value of a JSON field for parameter p (colors as "#rrggbb")
double paramValue(AnimParam p, const QJsonValue& v, const QString& name)
{
    if (Keys::info(p).color) return Keys::fromColor(colorOf(v, name));
    if (!v.isDouble()) fail("BAD_ARGUMENT", QString("'%1' must be a number").arg(name));
    double d = v.toDouble();
    clampToRange(p, &d);
    return d;
}

QVector<int> withGrade(Session& s, const QVector<int>& ids)
{
    QVector<int> out;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(s.project.timeline(), id); c && EffectRegistry::has(*c, ColorGrade::EffectId))
            out << id;
    return out;
}

// ---------- color ----------

const QStringList kWheelKeys{"y", "r", "g", "b"};
const QStringList kCurveKeys{"y", "r", "g", "b", "hue_hue", "hue_sat", "lum_sat"};
const QStringList kKeyframeKeys{"at", "value", "ease", "remove", "move_to"};

// Parse a curve point list [[x, y], ...] in 0..1 ([] = neutral/straight)
GradeCurves::Points parseCurvePoints(const QJsonValue& v, const QString& label, bool allowNull = false)
{
    if (allowNull && v.isNull()) return {};
    if (!v.isArray()) fail("BAD_ARGUMENT", label + " is a list of [x, y] points (0..1), [] = straight");
    GradeCurves::Points points;
    for (const QJsonValue& p : v.toArray()) {
        const QJsonArray xy = p.toArray();
        if (xy.size() != 2 || !xy[0].isDouble() || !xy[1].isDouble())
            fail("BAD_ARGUMENT", label + ": every point is [x, y] with numbers 0..1");
        points << QPointF(xy[0].toDouble(), xy[1].toDouble());
    }
    return points;
}

QJsonArray curvePointsJson(const GradeCurves::Points& points)
{
    QJsonArray out;
    for (const QPointF& pt : points)
        out << QJsonArray{std::round(pt.x() * 10000) / 10000, std::round(pt.y() * 10000) / 10000};
    return out;
}

// Grade curve parameter name for op 'keyframe': "grade.curveY" / "grade.hueSat" or CLI short name "grade.y" / "grade.hue_sat"
bool curveParamOf(const QString& name, GradeCurves::Kind* kind)
{
    static const QString kPrefix = QStringLiteral("grade.");
    if (!name.startsWith(kPrefix)) return false;
    const QString key = name.mid(kPrefix.size());
    return GradeCurves::fromKey(key, kind) || GradeCurves::fromCliName(key, kind);
}

// lift/gamma/gain/offset: a number (master) or {y, r, g, b}
void wheel(const QJsonObject& op, const char* name, const AnimParam params[4], QVector<QPair<AnimParam, double>>* out)
{
    const QJsonValue v = op.value(name);
    if (v.isUndefined()) return;
    static const char* channels[] = {"y", "r", "g", "b"};
    const auto add = [&](int i, const QJsonValue& x) {
        out->append({params[i], paramValue(params[i], x, QString("%1.%2").arg(name, channels[i]))});
    };
    if (v.isDouble()) return add(0, v);
    if (!v.isObject()) fail("BAD_ARGUMENT", QString("'%1' must be a number (master) or {y, r, g, b}").arg(name));
    const QJsonObject o = v.toObject();
    checkObjectKeys(o, kWheelKeys, QString::fromLatin1(name), {}, true);
    for (auto it = o.begin(); it != o.end(); ++it) {
        const int i = int(std::find(std::begin(channels), std::end(channels), it.key().toLower()) - std::begin(channels));
        add(i, it.value());
    }
}

// Wheels and sliders of a grade op (lift, gamma, gain, offset, contrast, pivot, saturation, temperature, tint,
// exposure) for the parameters `list` in the order of ColorGrade::animParams(): the grade's own or a window's
QVector<QPair<AnimParam, double>> gradeValues(const QJsonObject& op, const QVector<AnimParam>& list)
{
    QVector<QPair<AnimParam, double>> values;
    wheel(op, "lift", &list[0], &values);
    wheel(op, "gamma", &list[4], &values);
    wheel(op, "gain", &list[8], &values);
    wheel(op, "offset", &list[12], &values);
    static const char* sliders[] = {"contrast", "pivot", "saturation", "temperature", "tint", "exposure"};
    for (int i = 0; i < 6; ++i)
        if (op.contains(sliders[i])) values.append({list[16 + i], paramValue(list[16 + i], op.value(sliders[i]), sliders[i])});
    return values;
}

void opColor(Session& s, const QJsonObject& op)
{
    const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "color corrections");
    Editor& ed = s.editor;
    const QJsonValue reset = op.value("reset");
    if (reset.isBool() && reset.toBool()) {
        ed.resetGrade(ids, {}, 0, "Reset grade");
    } else if (reset.isArray()) {
        // Single values back to their default (keyframed ones at `at`)
        QVector<AnimParam> params;
        QVector<GradeCurves::Kind> resetCurves;
        for (const QJsonValue& v : reset.toArray()) {
            const QString key = v.toString();
            GradeCurves::Kind ck;
            if (GradeCurves::fromKey(key, &ck) || GradeCurves::fromCliName(key, &ck)) {
                resetCurves << ck;
                continue;
            }
            const EffectDescriptor* d = EffectRegistry::find(ColorGrade::EffectId);
            const auto it = std::find_if(d->params.begin(), d->params.end(),
                                         [&](const EffectParam& p) { return p.key == key; });
            if (it == d->params.end() || it->anim == AnimParam::Count)
                fail("BAD_ARGUMENT", "reset names grade values like \"liftY\", \"gainR\", \"saturation\", \"curveY\", got " + key);
            params << it->anim;
        }
        for (int id : withGrade(s, ids)) {
            const Clip& c = *TimelineOps::findClip(s.project.timeline(), id);
            const int at = op.contains("at") ? timeOf(s, op, "at") : c.start;
            if (!params.isEmpty()) ed.resetGrade({id}, params, at, "Reset grade");
            for (GradeCurves::Kind ck : resetCurves) ed.setGradeCurve({id}, ck, {}, {}, at);
        }
    }

    const QVector<QPair<AnimParam, double>> values = gradeValues(op, ColorGrade::animParams());
    if (!values.isEmpty()) {
        // Keyframed values get a keyframe at `at` (default: each clip's start), like turning a wheel in the app
        for (int id : ids) {
            const Clip& c = *TimelineOps::findClip(s.project.timeline(), id);
            ed.setGradeValues({id}, values, op.contains("at") ? timeOf(s, op, "at") : c.start, "Color");
        }
    }
    if (op.contains("lut")) {
        const QString name = op.value("lut").toString();
        const QString path = name.isEmpty() ? QString() : findAsset(Asset::Lut, name);
        if (!path.isEmpty()) {
            QString error;
            if (!ColorGrade::parseLut(path, &error)) fail("BAD_ARGUMENT", "cannot read the LUT: " + error);
        }
        ed.setGradeLut(ids, path);
    }
    struct CurveArg {
        GradeCurves::Kind kind;
        GradeCurves::Points points;
        bool isNull = false;
    };
    QVector<CurveArg> parsedCurves;
    if (op.contains("curves")) {
        const QJsonValue v = op.value("curves");
        if (!v.isObject())
            fail("BAD_ARGUMENT", "curves is an object like {y: [[0,0],[0.5,0.6],[1,1]], hue_sat: [[0.1,0.5],[0.6,0.8]]}");
        const QJsonObject curves = v.toObject();
        for (auto it = curves.begin(); it != curves.end(); ++it) {
            GradeCurves::Kind kind;
            if (!GradeCurves::fromCliName(it.key(), &kind))
                fail("BAD_ARGUMENT", QString("curves: unknown curve '%1' (%2keys: %3%4)")
                                         .arg(it.key(), unknownKeyHint(it.key(), kCurveKeys), kCurveKeys.join(", "),
                                              opDetailsSuffix()));
            const GradeCurves::Points points = parseCurvePoints(it.value(), "curve " + it.key(), true);
            parsedCurves << CurveArg{kind, points, it.value().isNull()};
        }
    }
    if (op.contains("keyframe")) {
        const int at = timeOf(s, op, "at");
        const bool on = op.value("keyframe").toBool();
        // When only curves are given with keyframe:true/false, keyframe those curves without touching wheels/sliders
        if (parsedCurves.isEmpty() || !values.isEmpty())
            for (int id : ids) ed.setGradeKeyframe({id}, at, on);
        for (const CurveArg& ca : parsedCurves)
            ed.setGradeCurveKeyframe(ids, ca.kind, at, on,
                                     on && !ca.isNull ? std::optional(ca.points) : std::nullopt);
    } else if (!parsedCurves.isEmpty()) {
        for (const CurveArg& ca : parsedCurves)
            for (int id : ids) {
                const Clip& c = *TimelineOps::findClip(s.project.timeline(), id);
                ed.setGradeCurve({id}, ca.kind, ca.points, {}, op.contains("at") ? timeOf(s, op, "at") : c.start);
            }
    }
    if (op.contains("enabled")) ed.setGradeEnabled(ids, op.value("enabled").toBool());
}

// ---------- stills (Color page) ----------

void opStill(Session& s, const QJsonObject& op)
{
    Editor& ed = s.editor;
    const auto exists = [&](int id) {
        const QVector<GradeStill>& list = s.project.stills();
        return std::any_of(list.begin(), list.end(), [id](const GradeStill& st) { return st.id == id; });
    };
    if (op.contains("remove")) {
        const int id = op.value("remove").toInt();
        if (!exists(id)) fail("NOT_FOUND", QString("no still %1 (see `info` stills)").arg(id));
        ed.removeGradeStill(id);
        return;
    }
    if (op.contains("apply")) {
        const int id = op.value("apply").toInt();
        if (!exists(id)) fail("NOT_FOUND", QString("no still %1 (see `info` stills)").arg(id));
        const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "the still's grade");
        if (!ed.applyGradeStill(id, ids)) fail("FAILED", "no video clip to apply the grade to");
        return;
    }
    if (!op.value("add").toBool()) fail("BAD_ARGUMENT", "give add:true (with clips, at?), apply:<still id> (with clips) or remove:<still id>");
    const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "a still");
    const Clip* c = TimelineOps::findClip(s.project.timeline(), ids.value(0));
    if (!c) fail("NOT_FOUND", "no video clip for the still");
    const ProjectFormat f = s.format();
    const int at = op.contains("at") ? std::clamp(timeOf(s, op, "at"), c->start, c->end() - 1) : c->start;
    // The frame as the viewer shows it (the whole timeline at that time), in the still's size
    const QImage picture = Snapshot::Source::timeline(f, s.project.renderTimeline())->frame(at, GradeStills::kMaxEdge);
    if (picture.isNull()) fail("DECODE_FAILED", QString("could not render frame %1").arg(at));
    const QString label = op.contains("label") ? op.value("label").toString()
                                               : s.project.clipName(*c) + "  " + tc(at, f);
    const int id = ed.addGradeStill(c->id, picture, label);
    s.notes << QString("still %1 added (grade of clip %2 at %3)").arg(id).arg(c->id).arg(tc(at, f));
}

// ---------- qualifier (selection by colour) ----------

void opQualifier(Session& s, const QJsonObject& op)
{
    const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "qualifiers");
    Editor& ed = s.editor;
    const auto clip = [&](int id) { return TimelineOps::findClip(s.project.timeline(), id); };
    if (op.value("remove").toBool()) {
        ed.removeGradeQualifier(ids);
        return;
    }
    const bool any = std::any_of(ids.begin(), ids.end(), [&](int id) { return GradeQualifier::exists(*clip(id)); });
    if (op.value("add").toBool() || op.contains("color") || !any) {
        if (!op.contains("color") && !any) {
            // With values of its own (hue: 240) the others still are those of skin tones: the limits not given
            const GradeQualifier::Range r;
            QStringList kept;
            for (const auto& [key, value] : {std::pair{"hue", r.hue}, std::pair{"hue_width", r.hueWidth},
                                             std::pair{"sat_low", r.satLow}, std::pair{"sat_high", r.satHigh},
                                             std::pair{"lum_low", r.lumLow}, std::pair{"lum_high", r.lumHigh}})
                if (!op.contains(key)) kept << QString("%1 %2").arg(key).arg(value);
            if (kept.size() == 6) {
                if (!op.value("add").toBool()) s.notes << "qualifier added (default range: skin tones; pick one with color)";
            } else if (!kept.isEmpty()) {
                s.notes << "qualifier added; not given, so from the default range (skin tones): " + kept.join(", ");
            }
        }
        ed.addGradeQualifier(ids);
    }
    for (const auto& [lo, hi] : {std::pair{"sat_low", "sat_high"}, std::pair{"lum_low", "lum_high"}})
        if (op.contains(lo) && op.contains(hi) && op.value(lo).toDouble() > op.value(hi).toDouble())
            fail("BAD_ARGUMENT", QString("%1 is above %2").arg(lo, hi));
    QVector<QPair<AnimParam, double>> values;
    if (op.contains("color")) { // a range around a colour, then single values on top
        const GradeQualifier::Range r = GradeQualifier::around(colorOf(op.value("color"), "color"));
        const double v[] = {r.hue, r.hueWidth, r.hueSoft, r.satLow, r.satHigh, r.satSoft, r.lumLow, r.lumHigh, r.lumSoft};
        for (int i = 0; i < GradeQualifier::rangeKeys().size(); ++i)
            values.append({GradeQualifier::param(GradeQualifier::rangeKeys()[i]), v[i]});
    }
    static const char* names[] = {"hue", "hue_width", "hue_soft", "sat_low", "sat_high", "sat_soft", "lum_low",
                                  "lum_high", "lum_soft"};
    for (int i = 0; i < 9; ++i)
        if (op.contains(names[i])) {
            const AnimParam p = GradeQualifier::param(GradeQualifier::rangeKeys()[i]);
            values.append({p, paramValue(p, op.value(names[i]), names[i])});
        }
    values += gradeValues(op, ColorGrade::qualifierParams());
    if (!values.isEmpty())
        for (int id : ids)
            ed.setGradeValues({id}, values, op.contains("at") ? timeOf(s, op, "at") : clip(id)->start, "Qualifier");
    if (op.contains("invert")) ed.setGradeQualifierInvert(ids, op.value("invert").toBool());
    if (op.contains("window")) {
        const double v = op.value("window").toDouble(-1);
        const int n = int(v);
        if (!op.value("window").isDouble() || v != n || n < 0 || n > GradeWindows::kMax)
            fail("BAD_ARGUMENT", QString("window is 0 (whole picture) or a window number 1..%1").arg(GradeWindows::kMax));
        if (n && std::none_of(ids.begin(), ids.end(), [&](int id) { return GradeWindows::exists(*clip(id), n); }))
            fail("NOT_FOUND", QString("no clip has window %1 (add one with op 'window')").arg(n));
        ed.setGradeQualifierWindow(ids, n);
    }
    if (op.contains("keyframe"))
        for (int id : ids) ed.setGradeKeyframe({id}, timeOf(s, op, "at"), op.value("keyframe").toBool(), GradeQualifier::kLayer);
}

// ---------- windows (shape masks of the grade) ----------

void opWindow(Session& s, const QJsonObject& op)
{
    const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "windows");
    Editor& ed = s.editor;
    const auto clip = [&](int id) { return TimelineOps::findClip(s.project.timeline(), id); };
    int n = 0;
    if (op.contains("window")) {
        n = op.value("window").toInt();
        if (n < 1 || n > GradeWindows::kMax) fail("BAD_ARGUMENT", QString("window is a number 1..%1").arg(GradeWindows::kMax));
    }
    if (op.contains("add")) {
        const QString shape = op.value("add").toString();
        GradeWindows::Shape sh;
        if (!GradeWindows::shapeFromId(shape, &sh)) fail("BAD_ARGUMENT", "add is \"rectangle\" or \"ellipse\"");
        for (int k = 1; k <= GradeWindows::kMax && !n; ++k) // first number free on all clips
            if (std::none_of(ids.begin(), ids.end(), [&](int id) { return GradeWindows::exists(*clip(id), k); })) n = k;
        if (!n) fail("BAD_ARGUMENT", QString("no free window on these clips (at most %1 per clip)").arg(GradeWindows::kMax));
        ed.addGradeWindow(ids, n, shape);
        s.notes << QString("window %1 added").arg(n);
    }
    if (!n) fail("BAD_ARGUMENT", QString("window (1..%1) is missing; add").arg(GradeWindows::kMax) + " a new one with add:'ellipse' or add:'rectangle'");
    QVector<int> with;
    for (int id : ids)
        if (GradeWindows::exists(*clip(id), n)) with << id;
    if (with.isEmpty()) fail("NOT_FOUND", QString("no clip has window %1 (add one with add)").arg(n));
    if (op.value("remove").toBool()) {
        ed.removeGradeWindow(with, n);
        return;
    }
    if (op.contains("shape")) {
        GradeWindows::Shape sh;
        if (!GradeWindows::shapeFromId(op.value("shape").toString(), &sh))
            fail("BAD_ARGUMENT", "shape is \"rectangle\" or \"ellipse\"");
        ed.setGradeWindowOption(with, n, "shape", op.value("shape").toString());
    }
    if (op.contains("invert")) ed.setGradeWindowOption(with, n, "invert", op.value("invert").toBool());
    if (op.contains("fill")) {
        GradeWindows::Fill f;
        if (!GradeWindows::fillFromId(op.value("fill").toString(), &f))
            fail("BAD_ARGUMENT", "fill is \"none\", \"blur\", \"pixelate\" or \"color\"");
        ed.setGradeWindowOption(with, n, "fill", op.value("fill").toString());
    }
    if (op.contains("color")) ed.setGradeWindowOption(with, n, "color", colorOf(op.value("color"), "color"));
    QVector<QPair<AnimParam, double>> values;
    for (const QString& k : GradeWindows::geometryKeys())
        if (op.contains(k)) {
            const AnimParam p = GradeWindows::param(n, k);
            values.append({p, paramValue(p, op.value(k), k)});
        }
    values += gradeValues(op, ColorGrade::windowParams(n));
    if (!values.isEmpty())
        for (int id : with)
            ed.setGradeValues({id}, values, op.contains("at") ? timeOf(s, op, "at") : clip(id)->start, "Window");
    if (op.contains("keyframe"))
        for (int id : with) ed.setGradeKeyframe({id}, timeOf(s, op, "at"), op.value("keyframe").toBool(), n);
}

void opTrack(Session& s, const QJsonObject& op)
{
    const QVector<int> ids = clipsOn(s, op, TrackKind::Video, "tracking");
    const int n = op.value("window").toInt();
    if (n < 1 || n > GradeWindows::kMax) fail("BAD_ARGUMENT", QString("window is a number 1..%1").arg(GradeWindows::kMax));
    for (int id : ids) {
        const Clip c = *TimelineOps::findClip(s.project.timeline(), id);
        if (!GradeWindows::exists(c, n)) fail("NOT_FOUND", QString("clip %1 has no window %2").arg(id).arg(n));
        const int from = op.contains("from") ? localFrame(c, timeOf(s, op, "from")) : 0;
        const int to = op.contains("to") ? localFrame(c, timeOf(s, op, "to")) : c.length() - 1;
        const Tracker::Result r = Tracker::trackWindow(s.format(), c, n, from, to);
        if (!r.error.isEmpty()) fail("BAD_ARGUMENT", r.error);
        s.editor.setGradeWindowPath(id, n, from, r.points);
        QString note = QString("clip %1 window %2: tracked %3 of %4 frames from %5")
                           .arg(id).arg(n).arg(r.points.size()).arg(std::abs(to - from))
                           .arg(tc(c.start + from, s.format()));
        if (r.lost)
            note += QString(", lost at %1 (the window stays there; look with `frames`, move it and track again from "
                            "there)").arg(tc(c.start + r.lostAt, s.format()));
        s.notes << note;
    }
}

// ---------- hide names ----------

void opBlurNames(Session& s, const QJsonObject& op)
{
    QVector<int> ids;
    const Timeline& tl = s.project.timeline();
    if (op.contains("clips") || op.contains("clip")) {
        ids = clipsOn(s, op, TrackKind::Video, "hiding names");
    } else {
        int only = -1;
        if (op.contains("track")) {
            TrackKind kind = TrackKind::Video;
            only = parseTrack(op.value("track"), &kind);
            if (kind != TrackKind::Video || only >= tl.video.size()) fail("BAD_ARGUMENT", "track must be a video track (V1, V2 …)");
        }
        for (int t = 0; t < tl.video.size(); ++t)
            if (only < 0 || t == only)
                for (const Clip& c : tl.video[t].clips)
                    if (!c.isTitle() && !c.isNested()) ids << c.id;
        if (ids.isEmpty()) fail("NOT_FOUND", "no video clips to look at");
    }
    // The kill feed copies above reframed clips show the same names
    ids = s.editor.withKeptCopies(ids);
    NameBlur::Template tpl = NameBlur::Template::All;
    if (op.contains("template") && !NameBlur::templateFromId(op.value("template").toString(), &tpl))
        fail("BAD_ARGUMENT", "template is " + NameBlur::templateIds().join(", "));
    const QString style = op.value("style").toString("blur");
    if (style != "blur" && style != "pixelate") fail("BAD_ARGUMENT", "style is \"blur\" or \"pixelate\"");
    const double strength = op.contains("strength") ? numberOf(op, "strength", 1, 100) : (style == "blur" ? 60 : 100);
    QHash<int, QVector<NameBlur::Mask>> masks;
    QHash<int, int> left; // per clip: texts without a free window (their names stay visible)
    QStringList notes;
    for (int id : ids) {
        const Clip c = *TimelineOps::findClip(tl, id);
        const TextRegions::Result r = TextRegions::analyze(s.format(), c);
        if (!r.error.isEmpty()) fail("BAD_ARGUMENT", QString("clip %1: %2").arg(id).arg(r.error));
        NameBlur::Options o;
        o.maxMasks = GradeWindows::kMax - GradeWindows::list(c).size();
        o.samplesPerSecond = s.format().rate.fps() / TextRegions::sampleStep(s.format().rate);
        o.screen = TextRegions::screenOf(s.format(), c);
        int dropped = 0;
        const QVector<NameBlur::Mask> m = NameBlur::plan(r.samples, tpl, c.length(), o, &dropped);
        masks[id] = m;
        left[id] = dropped;
        QStringList zones;
        for (const NameBlur::Mask& x : m) zones << x.zone;
        QString note = QString("clip %1: %2 mask(s)").arg(id).arg(m.size());
        if (!m.isEmpty()) note += " (" + zones.join(", ") + ")";
        if (!o.screen.isDefault())
            note += QString(", HUD of a %1:1 game screen at x %2-%3 %, y %4-%5 % of the frame")
                        .arg(o.screen.aspect, 0, 'f', 2)
                        .arg(o.screen.content.left() * 100, 0, 'f', 1)
                        .arg(o.screen.content.right() * 100, 0, 'f', 1)
                        .arg(o.screen.content.top() * 100, 0, 'f', 1)
                        .arg(o.screen.content.bottom() * 100, 0, 'f', 1);
        notes << note;
    }
    const QHash<int, QVector<int>> added = s.editor.blurNames(masks, style, strength);
    const QVector<int> open = s.editor.editable(ids);
    for (QString& n : notes) {
        const int id = n.section(' ', 1, 1).chopped(1).toInt();
        QStringList numbers;
        for (int w : added.value(id)) numbers << QString::number(w);
        if (!numbers.isEmpty()) n += ", windows " + numbers.join(", ");
        int found = 0;
        for (const NameBlur::Mask& m : masks[id]) found += !m.keys.isEmpty();
        // On a locked track (a kill feed copy above its clip): left as it is, like every edit leaves it
        if (!open.contains(id)) {
            if (found + left.value(id) > 0)
                n += QString(", track locked: %1 text(s) left out, they stay visible (unlock it to hide them)")
                         .arg(found + left.value(id));
            continue;
        }
        // windows taken in between (masks beyond the free numbers) count like those plan() left out
        const int out = left.value(id) - int(added.value(id).size()) + found;
        if (out > 0) n += QString(", %1 text(s) left out: no free window, they stay visible").arg(out);
    }
    for (const QString& n : notes) s.notes << n;
}

// ---------- reframe ----------

// Per file of the clips the picture between black bars (engine/BarDetect; the whole picture if unreadable)
QHash<QString, QRectF> barContents(const QVector<Clip>& clips)
{
    QHash<QString, QRectF> out;
    for (const Clip& c : clips)
        if (Reframe::canReframe(c) && !out.contains(c.mediaPath))
            out.insert(c.mediaPath, BarDetect::content(c.mediaPath).value_or(QRectF(0, 0, 1, 1)));
    return out;
}

QString contentText(const QRectF& r)
{
    const auto pct = [](double v) { return QString::number(std::round(v * 1000) / 10) + "%"; };
    return QString("content x %1 y %2 w %3 h %4").arg(pct(r.x()), pct(r.y()), pct(r.width()), pct(r.height()));
}


void opReframe(Session& s, const QJsonObject& op)
{
    QVector<int> ids;
    if (op.contains("clips") || op.contains("clip")) {
        ids = clipsOn(s, op, TrackKind::Video, "reframing");
    } else if (op.contains("track")) {
        TrackKind kind = TrackKind::Video;
        const int index = parseTrack(op.value("track"), &kind);
        const Timeline& tl = s.project.timeline();
        if (kind != TrackKind::Video || index >= tl.video.size()) fail("BAD_ARGUMENT", "track must be a video track (V1, V2 …)");
        for (const Clip& c : tl.video[index].clips) ids << c.id;
        if (ids.isEmpty()) fail("NOT_FOUND", "that track has no clips");
    }
    reframeClips(s, ids, op);
}

// The video clips of clips/clip/track, or all of the timeline (empty)
QVector<int> videoClipsOf(Session& s, const QJsonObject& op, const char* what)
{
    QVector<int> ids;
    if (op.contains("clips") || op.contains("clip")) {
        ids = clipsOn(s, op, TrackKind::Video, what);
    } else if (op.contains("track")) {
        TrackKind kind = TrackKind::Video;
        const int index = parseTrack(op.value("track"), &kind);
        const Timeline& tl = s.project.timeline();
        if (kind != TrackKind::Video || index >= tl.video.size()) fail("BAD_ARGUMENT", "track must be a video track (V1, V2 …)");
        for (const Clip& c : tl.video[index].clips) ids << c.id;
        if (ids.isEmpty()) fail("NOT_FOUND", "that track has no clips");
    }
    return ids;
}

void opCropBars(Session& s, const QJsonObject& op)
{
    const QVector<int> targets = s.editor.reframeTargets(videoClipsOf(s, op, "cropping"));
    if (targets.isEmpty()) fail("NOT_FOUND", "no video clip (titles, compound and multicam clips are left out)");
    QVector<Clip> clips;
    for (int id : targets) clips << *TimelineOps::findClip(s.project.timeline(), id);
    const QHash<QString, QRectF> contents = barContents(clips);
    const int n = s.editor.cropBars(targets, contents);
    QStringList found;
    for (auto it = contents.cbegin(); it != contents.cend(); ++it)
        found << QFileInfo(it.key()).fileName() + ": "
                     + (BarDetect::hasBars(*it) ? contentText(*it) : QStringLiteral("no black bars"));
    s.notes << QString("cropped the black bars of %1 of %2 clip(s); %3").arg(n).arg(targets.size()).arg(found.join("; "));
}

} // namespace

double pictureAspectOf(const QJsonValue& v)
{
    if (v.isDouble()) {
        const double aspect = v.toDouble();
        if (aspect < 0.1 || aspect > 10) fail("BAD_ARGUMENT", "aspect must be between 0.1 and 10 (width / height)");
        return aspect;
    }
    const QString a = v.toString().trimmed().toLower();
    if (a == "file" || a == "auto" || a == "none") return 0;
    const QStringList wh = a.split(':');
    bool ok1 = false, ok2 = false;
    const double w = wh.size() == 2 ? wh[0].toDouble(&ok1) : 0, h = wh.size() == 2 ? wh[1].toDouble(&ok2) : 0;
    // "nan:1" reads as numbers: NaN passes every comparison, so ask for the range itself
    if (!ok1 || !ok2 || !(w > 0 && h > 0 && w / h >= 0.1 && w / h <= 10))
        fail("BAD_ARGUMENT", "aspect must be like '4:3', a number (width / height) or 'file' (the file's own shape)");
    return w / h;
}

namespace {

void opPictureAspect(Session& s, const QJsonObject& op)
{
    const QVector<int> targets = s.editor.reframeTargets(videoClipsOf(s, op, "picture aspect"));
    if (targets.isEmpty()) fail("NOT_FOUND", "no video clip (titles, compound and multicam clips are left out)");
    const double aspect = pictureAspectOf(op.value("aspect"));
    const int n = s.editor.setPictureAspect(targets, aspect);
    s.notes << (aspect > 0 ? QString("%1 clip(s) now show their picture at %2:1").arg(n).arg(std::round(aspect * 1000) / 1000)
                           : QString("%1 clip(s) show their file's own shape again").arg(n));
}

void opHdr(Session& s, const QJsonObject& op)
{
    QVector<int> targets = videoClipsOf(s, op, "input color space");
    if (!op.contains("clips") && !op.contains("clip") && !op.contains("track")) // none named: every video clip
        for (const Track& t : s.project.timeline().video)
            for (const Clip& c : t.clips) targets << c.id;
    if (targets.isEmpty()) fail("NOT_FOUND", "no video clip");
    const bool hasSpace = op.contains("input_color_space") || op.contains("space");
    const bool hasBool = op.contains("to_sdr") || op.contains("hdr_to_sdr");
    if (hasSpace && hasBool) fail("BAD_ARGUMENT", "give either input_color_space or to_sdr, not both");
    if (hasSpace) {
        const QJsonValue v = op.contains("input_color_space") ? op.value("input_color_space") : op.value("space");
        if (!v.isString()) fail("BAD_ARGUMENT", "input_color_space must be a string id");
        const auto parsed = ColorSpace::fromId(v.toString());
        if (!parsed) {
            QStringList valid;
            for (const ColorSpace::InputInfo& info : ColorSpace::allInputs()) valid << QString::fromLatin1(info.id);
            fail("BAD_ARGUMENT", QString("unknown input_color_space '%1' (valid: %2)").arg(v.toString(), valid.join(", ")));
        }
        const int n = s.editor.setInputColorSpace(targets, *parsed);
        s.notes << QString("%1 clip(s) set to input color space '%2'").arg(n).arg(ColorSpace::id(*parsed));
        return;
    }
    if (!hasBool) fail("BAD_ARGUMENT", "missing 'input_color_space' or 'to_sdr'");
    const QJsonValue v = op.contains("to_sdr") ? op.value("to_sdr") : op.value("hdr_to_sdr");
    if (!v.isBool()) fail("BAD_ARGUMENT", "to_sdr must be true or false");
    const bool on = v.toBool();
    const int n = s.editor.setHdrToSdr(targets, on);
    s.notes << (on ? QString("%1 clip(s) map HDR to SDR again").arg(n)
                   : QString("%1 clip(s) keep their HDR signal as it is").arg(n));
}

// ---------- transform ----------

void opTransform(Session& s, const QJsonObject& op)
{
    // A fill without clips is for the timeline's pictures, as reframe is (a local model asked for the blurred
    // background without naming clips and gave up at the error, 30.11.): every clip with a picture of its own on a
    // video track - not titles, shapes or the kept copy above a reframed clip
    QVector<int> ids;
    if (!op.contains("clips") && !op.contains("clip") && op.contains("fit")) {
        // The lowest unlocked video track with such clips: the picture, not a logo or a picture in picture above it
        QStringList named;
        const Timeline& tl = s.project.timeline();
        for (const Track& t : tl.video) {
            if (t.locked) continue;
            for (const Clip& c : t.clips)
                if (!c.isTitle() && c.keepRegion.isEmpty() && !c.mediaPath.isEmpty()) {
                    ids << c.id;
                    named << QString::number(c.id);
                }
            if (!ids.isEmpty()) break;
        }
        if (ids.isEmpty()) fail("BAD_ARGUMENT", "missing 'clips': the timeline has no clip with a picture for fit");
        s.notes << QString("transform: no clips named - fit for the timeline's picture clips %1").arg(named.join(", "));
    } else {
        ids = clipsOn(s, op, TrackKind::Video, "transforms");
    }
    using P = AnimParam;
    QVector<QPair<AnimParam, double>> values;
    if (op.contains("zoom")) {
        const double z = paramValue(P::ZoomX, op.value("zoom"), "zoom");
        values.append({P::ZoomX, z});
        values.append({P::ZoomY, z});
    }
    const QPair<const char*, P> fields[] = {{"zoom_x", P::ZoomX},         {"zoom_y", P::ZoomY},
                                            {"x", P::PosX},               {"y", P::PosY},
                                            {"rotation", P::Rotation},    {"tilt_x", P::TiltX},
                                            {"tilt_y", P::TiltY},         {"fov", P::Fov},
                                            {"crop_left", P::CropLeft},
                                            {"crop_right", P::CropRight}, {"crop_top", P::CropTop},
                                            {"crop_bottom", P::CropBottom}, {"opacity", P::Opacity}};
    for (const auto& [name, p] : fields)
        if (op.contains(name)) values.append({p, paramValue(p, op.value(name), name)});
    const bool reset = op.value("reset").toBool();
    // The Inspector's section switches: off keeps the values but does not apply them
    const QPair<const char*, bool ClipTransform::*> switches[] = {
        {"transform_on", &ClipTransform::transformOn}, {"crop_on", &ClipTransform::cropOn},
        {"opacity_on", &ClipTransform::compositeOn}};
    bool anySwitch = false;
    for (const auto& [name, member] : switches) {
        if (!op.contains(name)) continue;
        if (!op.value(name).isBool()) fail("BAD_ARGUMENT", QString("%1 must be true or false").arg(name));
        anySwitch = true;
    }
    // Fill around the fitted picture: 'blur' = a blurred copy of the same picture (titles fill the frame: skipped)
    std::optional<FitFill> fill;
    if (op.contains("fit")) {
        for (const FitFillInfo& f : kFitFills)
            if (op.value("fit").toString() == QLatin1String(f.id)) fill = f.fill;
        if (!fill) fail("BAD_ARGUMENT", "fit is 'blur' (a blurred copy of the picture around it) or 'none' (transparent)");
    }
    const std::optional<double> fillBlur = op.contains("fit_blur") ? std::optional(numberOf(op, "fit_blur", 0, 100))
                                                                   : std::nullopt;
    const std::optional<double> fillDim = op.contains("fit_dim") ? std::optional(numberOf(op, "fit_dim", 0, 100))
                                                                 : std::nullopt;
    const bool anyFill = fill || fillBlur || fillDim;
    // A blurred fill on the kept copy above a reframed clip (the kill feed, keep) would cover the whole frame: a local
    // model gave it to every video clip of a short (30.11.). The copy stays as it is when other clips are named too
    if (fill == FitFill::Blur) {
        const Timeline& tl = s.project.timeline();
        QStringList kept;
        QVector<int> rest;
        for (int id : ids) {
            const Clip* c = TimelineOps::findClip(tl, id);
            if (!c->keepRegion.isEmpty()) kept << QString::number(id);
            else rest << id;
        }
        if (!kept.isEmpty() && rest.isEmpty())
            fail("BAD_ARGUMENT", QString("clip %1 is the copy of a part kept readable above the picture (keep): a "
                                         "blurred fill would cover the whole frame; give fit:'blur' to the picture's "
                                         "clip below").arg(kept.join(", ")));
        if (!kept.isEmpty()) {
            ids = rest;
            s.notes << QString("transform: clip %1 left as it is - the copy of a part kept readable above the picture "
                               "(keep), a blurred fill would cover the whole frame").arg(kept.join(", "));
        }
    }
    if (anyFill) {
        const Timeline& tl = s.project.timeline();
        if (std::all_of(ids.begin(), ids.end(), [&](int id) { return TimelineOps::findClip(tl, id)->isTitle(); }))
            fail("BAD_ARGUMENT", "fit is for clips with a picture; titles fill the frame");
    }
    if (values.isEmpty() && !reset && !anySwitch && !anyFill)
        fail("BAD_ARGUMENT", "nothing to set (zoom, x, y, rotation, tilt_x, tilt_y, fov, crop_*, opacity, fit, fit_blur, fit_dim, *_on or reset)");
    const bool hasAt = op.contains("at");
    const int at = hasAt ? timeOf(s, op, "at") : 0;
    // The first frame in the middle of an accent on top of an animation: what the clip rests on there is not certain, and
    // a guess would scale the whole curve wrongly
    if (!hasAt && !reset)
        for (int id : ids)
            for (const auto& [p, v] : values)
                if (const Clip* c = TimelineOps::findClip(s.project.timeline(), id); !Keys::baseValue(*c, p))
                    fail("BAD_ARGUMENT", QString("clip %1 starts in the middle of an accent on an animated %2, so without "
                                                 "`at` it is not certain what the new value refers to: pass `at` (a "
                                                 "keyframe there), set the keyframes with op 'keyframe', or clear them "
                                                 "(op 'keyframe' clear:true) and redo the accent")
                                             .arg(id).arg(QString::fromLatin1(Keys::info(p).id)));
    s.editor.modifyClips(ids, "Transform", [&](Clip& c) {
        if (reset) {
            for (const auto& [name, p] : fields) Keys::clear(c, p);
            Keys::clear(c, P::FillBlur);
            Keys::clear(c, P::FillDim);
            c.transform = ClipTransform{};
        }
        for (const auto& [p, v] : values) {
            if (hasAt) Keys::setValue(c, p, localFrame(c, at), v);
            else setBase(c, p, v);
            if (p == AnimParam::TitleColor) c.title.colorRef = 0; // a colour given: fixed, no brand colour
        }
        for (const auto& [name, member] : switches)
            if (op.contains(name)) c.transform.*member = op.value(name).toBool();
        if (!c.isTitle()) {
            if (fill) c.transform.fill = *fill;
            if (fillBlur) {
                if (hasAt) Keys::setValue(c, P::FillBlur, localFrame(c, at), *fillBlur);
                else setBase(c, P::FillBlur, *fillBlur);
            }
            if (fillDim) {
                if (hasAt) Keys::setValue(c, P::FillDim, localFrame(c, at), *fillDim);
                else setBase(c, P::FillDim, *fillDim);
            }
        }
    });
}

// ---------- keyframes ----------

AnimParam parseParam(const QString& name)
{
    for (const NamedParam& n : kNamed)
        if (name == QLatin1String(n.name)) return n.param;
    int dot = name.indexOf('.');
    // Effect ids have dots too (frei0r.glow.blur), keys as well (grade.w1.x): the first prefix that is an effect
    for (int d = dot; d > 0 && !EffectRegistry::find(name.left(dot)); d = name.indexOf('.', d + 1))
        if (EffectRegistry::find(name.left(d))) dot = d;
    if (dot > 0) {
        const QString effectId = name.left(dot), key = name.mid(dot + 1);
        // A node value of the compositing graph: comp.n<id>.<key> (checked against the clips' graphs by the op)
        if (effectId == QLatin1String(::Comp::kEffectId)) {
            if (!CompGraph::splitParamKey(key, nullptr, nullptr))
                fail("BAD_ARGUMENT", QString("%1: a node value is comp.n<node id>.<key>, like comp.n3.opacity").arg(name));
            return Keys::effectParam(effectId, key);
        }
        const EffectDescriptor* d = EffectRegistry::find(effectId);
        if (!d) fail("NOT_FOUND", QString("no effect '%1' (see `effects`)").arg(effectId));
        if (const EffectParam* p = EffectRegistry::findParam(*d, key)) { // stored key or readable alias
            if (p->anim == AnimParam::Count) fail("BAD_ARGUMENT", QString("%1 cannot be animated").arg(name));
            return p->anim;
        }
        fail("BAD_ARGUMENT", QString("effect %1 has no parameter '%2'").arg(effectId, key));
    }
    QStringList names{"zoom"};
    for (const NamedParam& n : kNamed) names << n.name;
    fail("BAD_ARGUMENT", QString("unknown parameter '%1' (use %2 or <effect>.<key> like grade.liftY)").arg(name, names.join(", ")));
}

// "zoom" = zoom_x and zoom_y together (like the linked Zoom fields in the Inspector), otherwise one parameter
QVector<AnimParam> parseParams(const QString& name)
{
    if (name == QLatin1String("zoom")) return {AnimParam::ZoomX, AnimParam::ZoomY};
    return {parseParam(name)};
}

KeyEase parseEase(const QJsonValue& v)
{
    const QString s = v.toString();
    for (int i = 0; i < int(std::size(kEaseNames)) - 1; ++i) // bezier needs handles: not offered
        if (s == QLatin1String(kEaseNames[i])) return KeyEase(i);
    fail("BAD_ARGUMENT", "ease must be linear, ease_in, ease_out or ease_in_out");
}

void opCurveKeyframe(Session& s, const QJsonObject& op, GradeCurves::Kind kind)
{
    QVector<int> ids = clipsOn(s, op, TrackKind::Video, "these keyframes");
    if (op.value("clear").toBool()) {
        s.editor.modifyGrade(ids, "Remove keyframes", [&](Clip& c) { GradeCurves::clear(c, kind); });
        return;
    }
    QJsonArray keys = op.value("keys").toArray();
    const bool fromList = !keys.isEmpty();
    if (!fromList) {
        QJsonObject one{{"at", op.value("at")}};
        for (const char* k : {"value", "ease", "remove", "move_to"})
            if (op.contains(k)) one[k] = op.value(k);
        keys << one;
    }
    struct CurveKey {
        int at;
        std::optional<GradeCurves::Points> value;
        std::optional<KeyEase> ease;
        bool remove;
        std::optional<int> moveTo;
    };
    QVector<CurveKey> list;
    for (int i = 0; i < keys.size(); ++i) {
        const QString where = fromList ? QString("keys[%1]").arg(i) : QStringLiteral("keyframe");
        if (!keys[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {at, value?, ease?, remove?, move_to?}");
        const QJsonObject k = keys[i].toObject();
        checkObjectKeys(k, kKeyframeKeys, where);
        if (!k.contains("at")) fail("BAD_ARGUMENT", QString("%1: missing 'at'").arg(where));
        CurveKey key{timeValue(s, k.value("at"), fromList ? where + ".at" : QStringLiteral("at")), {}, {}, k.value("remove").toBool(), {}};
        if (k.contains("value") && !k.value("value").isNull())
            key.value = parseCurvePoints(k.value("value"), "value");
        if (k.contains("ease")) key.ease = parseEase(k.value("ease"));
        if (k.contains("move_to")) {
            key.moveTo = timeValue(s, k.value("move_to"), fromList ? where + ".move_to" : QStringLiteral("move_to"));
            for (int id : ids) {
                const Clip* c = TimelineOps::findClip(s.project.timeline(), id);
                if (c && !GradeCurves::keyAt(*c, kind, localFrame(*c, key.at)))
                    fail("NOT_FOUND", QString("clip %1 has no %2 keyframe at %3 to move")
                                          .arg(id).arg(op.value("param").toString(), tc(key.at, s.format())));
                if (c && (*key.moveTo < c->start || *key.moveTo >= c->end()))
                    fail("BAD_ARGUMENT", QString("move_to %1 is outside clip %2").arg(tc(*key.moveTo, s.format())).arg(id));
            }
        }
        list << key;
    }
    const Timeline& tl = s.project.timeline();
    const auto inside = [&](int id, int at) {
        const Clip* c = TimelineOps::findClip(tl, id);
        return c && at >= c->start && at <= c->end();
    };
    QVector<int> hit, missed;
    for (int id : ids) {
        if (std::all_of(list.begin(), list.end(), [&](const CurveKey& k) { return inside(id, k.at); })) hit << id;
        else missed << id;
    }
    if (!missed.isEmpty()) {
        QStringList where;
        for (int id : missed)
            if (const Clip* c = TimelineOps::findClip(tl, id))
                where << QString("clip %1 is %2-%3").arg(id).arg(tc(c->start, s.format()), tc(c->end(), s.format()));
        const QString why = QString("keyframe times are timeline frames inside the clip (%1); from the clip start: "
                                    "at:{clip:<id>, offset:\"2s\"}")
                                .arg(where.join(", "));
        if (hit.isEmpty() || std::any_of(missed.begin(), missed.end(), [&](int id) {
                return std::any_of(list.begin(), list.end(), [&](const CurveKey& k) { return inside(id, k.at); });
            }))
            fail("BAD_ARGUMENT", "a keyframe time is outside the clip: " + why);
        s.notes << "keyframe: left alone where no time falls inside: " + why;
        ids = hit;
    }
    s.editor.modifyGrade(ids, "Keyframe", [&](Clip& c) {
        EffectRegistry::add(c, ColorGrade::EffectId);
        for (const CurveKey& k : list) {
            const int t = localFrame(c, k.at);
            if (k.remove) {
                GradeCurves::removeKey(c, kind, t);
                continue;
            }
            if (k.moveTo) {
                GradeCurves::moveKey(c, kind, t, localFrame(c, *k.moveTo));
                continue;
            }
            const GradeCurves::Points pts = k.value ? *k.value : GradeCurves::sampled(GradeCurves::at(c, kind, t), kind);
            GradeCurves::setKey(c, kind, t, pts);
            if (k.ease) GradeCurves::setEase(c, kind, t, *k.ease);
        }
    });
}

void opKeyframe(Session& s, const QJsonObject& op)
{
    if (!op.contains("param")) fail("BAD_ARGUMENT", "keyframe: missing 'param' (zoom, x, y, opacity, … see `help edit --op keyframe`)");
    const QString name = op.value("param").toString();
    if (GradeCurves::Kind curveKind; curveParamOf(name, &curveKind)) {
        opCurveKeyframe(s, op, curveKind);
        return;
    }
    const QVector<AnimParam> params = parseParams(name);
    const AnimParam p = params.first(); // value checks: the parameters of "zoom" share their range
    const bool audioParam = p == AnimParam::Volume || p == AnimParam::Pan;
    QVector<int> ids = clipsOn(s, op, audioParam ? TrackKind::Audio : TrackKind::Video, "these keyframes");
    QString effectId;
    const EffectDescriptor* effect = nullptr;
    const EffectParam* ep = nullptr;
    if (EffectRegistry::paramFor(p, &effect, &ep)) effectId = effect->id;
    // A node value (comp.n3.size): the clips need that node; values are kept in its parameter's range
    double compLo = 0, compHi = 0;
    checkCompParam(s, ids, p, &compLo, &compHi);

    if (op.value("clear").toBool()) {
        s.editor.modifyClips(ids, "Remove keyframes", [&](Clip& c) {
            for (AnimParam q : params) Keys::clear(c, q);
        });
        return;
    }
    // Several keyframes at once: keys:[{at, value, ease?}, …]; one: at, value?, ease?, remove?
    QJsonArray keys = op.value("keys").toArray();
    const bool fromList = !keys.isEmpty();
    if (!fromList) {
        QJsonObject one{{"at", op.value("at")}};
        for (const char* k : {"value", "ease", "remove", "move_to"})
            if (op.contains(k)) one[k] = op.value(k);
        keys << one;
    }
    struct Key {
        int at;
        std::optional<double> value;
        std::optional<KeyEase> ease;
        bool remove;
        std::optional<int> moveTo; // timeline frame the keyframe at `at` moves to
    };
    QVector<Key> list;
    for (int i = 0; i < keys.size(); ++i) {
        const QString where = fromList ? QString("keys[%1]").arg(i) : QStringLiteral("keyframe");
        if (!keys[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {at, value?, ease?, remove?, move_to?}");
        const QJsonObject k = keys[i].toObject();
        checkObjectKeys(k, kKeyframeKeys, where);
        if (!k.contains("at")) fail("BAD_ARGUMENT", QString("%1: missing 'at'").arg(where));
        Key key{timeValue(s, k.value("at"), fromList ? where + ".at" : QStringLiteral("at")), {}, {}, k.value("remove").toBool(), {}};
        if (k.contains("value")) key.value = paramValue(p, k.value("value"), "value");
        if (key.value && compLo < compHi) key.value = std::clamp(*key.value, compLo, compHi);
        if (k.contains("ease")) key.ease = parseEase(k.value("ease"));
        if (k.contains("move_to")) {
            key.moveTo = timeValue(s, k.value("move_to"), fromList ? where + ".move_to" : QStringLiteral("move_to"));
            for (int id : ids) {
                const Clip* c = TimelineOps::findClip(s.project.timeline(), id);
                if (c && std::none_of(params.begin(), params.end(),
                                      [&](AnimParam q) { return Keys::keyAt(*c, q, localFrame(*c, key.at)); }))
                    fail("NOT_FOUND", QString("clip %1 has no %2 keyframe at %3 to move")
                                          .arg(id).arg(op.value("param").toString(), tc(key.at, s.format())));
                if (c && (*key.moveTo < c->start || *key.moveTo >= c->end()))
                    fail("BAD_ARGUMENT", QString("move_to %1 is outside clip %2").arg(tc(*key.moveTo, s.format())).arg(id));
            }
        }
        list << key;
    }
    // Times are timeline frames: a time outside a clip was pulled to its edge, so keys meant from the clip start
    // ("0s", "2s" on a clip at 6 s) all landed on its first frame - no animation, one key. The clip's end counts as its
    // last frame. A clip none of the times is in is left alone (one op for clips at different places); none at all
    // is an error
    const Timeline& tl = s.project.timeline();
    const auto inside = [&](int id, int at) {
        const Clip* c = TimelineOps::findClip(tl, id);
        return c && at >= c->start && at <= c->end();
    };
    QVector<int> hit, missed;
    for (int id : ids) {
        if (std::all_of(list.begin(), list.end(), [&](const Key& k) { return inside(id, k.at); })) hit << id;
        else missed << id;
    }
    if (!missed.isEmpty()) {
        QStringList where;
        for (int id : missed)
            if (const Clip* c = TimelineOps::findClip(tl, id))
                where << QString("clip %1 is %2-%3").arg(id).arg(tc(c->start, s.format()), tc(c->end(), s.format()));
        const QString why = QString("keyframe times are timeline frames inside the clip (%1); from the clip start: "
                                    "at:{clip:<id>, offset:\"2s\"}")
                                .arg(where.join(", "));
        if (hit.isEmpty() || std::any_of(missed.begin(), missed.end(), [&](int id) {
                return std::any_of(list.begin(), list.end(), [&](const Key& k) { return inside(id, k.at); });
            }))
            fail("BAD_ARGUMENT", "a keyframe time is outside the clip: " + why);
        s.notes << "keyframe: left alone where no time falls inside: " + why;
        ids = hit;
    }
    s.editor.modifyClips(ids, "Keyframe", [&](Clip& c) {
        if (!effectId.isEmpty() && !EffectRegistry::has(c, effectId)) EffectRegistry::add(c, effectId);
        for (const Key& k : list) {
            const int t = localFrame(c, k.at);
            if (k.remove) {
                for (AnimParam q : params) Keys::removeKey(c, q, t);
                continue;
            }
            if (k.moveTo) { // keeps value, ease and handles; a keyframe already at the target is replaced
                Keys::move(c, {t}, localFrame(c, *k.moveTo) - t, params);
                continue;
            }
            // Without a value: keyframe with the value the clip has there now (like clicking the diamond)
            for (AnimParam q : params) {
                if (q == AnimParam::TitleColor) c.title.colorRef = 0;
                if (q == AnimParam::TitleOutlineColor) c.title.outlineRef = 0;
                if (q == AnimParam::TitleBoxColor) c.title.boxRef = 0;
                if (q == AnimParam::TitleOutlineWidth || q == AnimParam::TitleOutlineColor) c.title.outlineOn = true;
                if (q == AnimParam::TitleBoxPad || q == AnimParam::TitleBoxColor) c.title.boxOn = true;
                Keys::setKey(c, q, t, k.value ? *k.value : Keys::valueAt(c, q, t));
            }
            if (k.ease) Keys::setEase(c, {t}, *k.ease, params);
        }
    });
}

// ---------- accent ----------

// Zoom punch / flash / shake on hits as keyframes (core/Accents.h), all times of one op in one go
void opAccent(Session& s, const QJsonObject& op)
{
    const QString id = op.value("preset").toString("hit");
    const Accents::Preset* preset = Accents::find(id);
    if (!preset) {
        QStringList ids;
        for (const Accents::Preset& p : Accents::presets()) ids << p.id;
        fail("BAD_ARGUMENT", QString("no accent preset '%1' (%2; `effects` lists them)").arg(id, ids.join(", ")));
    }
    Accents::Amounts a = preset->amounts;
    if (op.contains("punch")) a.punch = numberOf(op, "punch", -0.5, 2);
    if (op.contains("flash")) a.flash = numberOf(op, "flash", -4, 4);
    if (op.contains("shake")) a.shake = numberOf(op, "shake", 0, 0.25);
    if (op.contains("strength")) a = a.scaled(numberOf(op, "strength", 0, 5));
    if (op.contains("length")) {
        const int frames = spanOf(s, op, "length");
        if (frames <= 0) fail("BAD_ARGUMENT", "'length' must be longer than 0");
        a.length = seconds(frames, s.format());
    }
    if (!a.any()) fail("BAD_ARGUMENT", "nothing to do: punch, flash and shake are all 0");

    QVector<int> frames;
    const QJsonValue at = op.value("at");
    const bool atArray = at.isArray();
    const QJsonArray times = atArray ? at.toArray() : at.isUndefined() ? QJsonArray{} : QJsonArray{at};
    for (int i = 0; i < times.size(); ++i)
        frames << timeValue(s, times[i], atArray ? QString("at[%1]").arg(i) : QStringLiteral("at"));
    if (op.value("markers").toBool()) frames += s.project.timeline().markers;
    std::sort(frames.begin(), frames.end());
    frames.erase(std::unique(frames.begin(), frames.end()), frames.end());
    if (frames.isEmpty())
        fail("BAD_ARGUMENT", op.value("markers").toBool() ? "the timeline has no markers"
                                                           : "missing 'at' (a time or a list of times) or markers:true");

    const bool given = op.contains("clips") || op.contains("clip");
    const QVector<int> ids = given ? clipsOn(s, op, TrackKind::Video, "accents") : QVector<int>{};
    const QVector<int> landed = s.editor.addAccents(ids, frames, a, "Accent");
    if (landed.isEmpty())
        fail("NOT_FOUND", given ? "none of the times lies inside the given clips"
                                : "no video clip at those times (titles, disabled clips and hidden tracks are left out)");
    QString note = QString("accent '%1' at %2 of %3 times").arg(id).arg(landed.size()).arg(frames.size());
    QStringList missed;
    for (int f : frames)
        if (!landed.contains(f) && missed.size() < 8) missed << tc(f, s.format());
    if (!missed.isEmpty())
        note += QString("; no %1clip at %2").arg(given ? "given " : "video ", missed.join(", "));
    if (a.flash != 0) {
        const QVector<int> flashes = Accents::flashHits(frames, s.format().rate.fps());
        const auto lit = std::count_if(landed.begin(), landed.end(), [&](int f) { return flashes.contains(f); });
        if (lit < landed.size())
            note += QString("; the flash on %1 of them (at most one every %2 s, a burst would strobe)")
                        .arg(lit)
                        .arg(Accents::kFlashGap);
    }
    s.notes << note;
}

// ---------- copy_attributes ----------

void opCopyAttributes(Session& s, const QJsonObject& op)
{
    static const QPair<const char*, int> attrs[] = {
        {"zoom", Editor::AttrZoom},       {"position", Editor::AttrPosition}, {"rotation", Editor::AttrRotation},
        {"crop", Editor::AttrCrop},       {"opacity", Editor::AttrComposite}, {"color", Editor::AttrColor},
        {"speed", Editor::AttrSpeed},     {"volume", Editor::AttrVolume},     {"pan", Editor::AttrPan},
        {"fades", Editor::AttrFades},     {"effects", Editor::AttrEffects | Editor::AttrAudioEffects}};
    int mask = 0;
    const QJsonArray names = op.value("attributes").toArray();
    for (const QJsonValue& v : names) {
        const auto it = std::find_if(std::begin(attrs), std::end(attrs), [&](const auto& a) { return v.toString() == a.first; });
        if (it == std::end(attrs))
            fail("BAD_ARGUMENT", "attributes are zoom, position, rotation, crop, opacity, effects, color, speed, volume, pan, fades; got " + v.toString());
        mask |= it->second;
    }
    if (names.isEmpty()) mask = Editor::AttrVideoMask | Editor::AttrAudioMask | Editor::AttrFades;
    const QVector<int> from = clipIds(s, QJsonObject{{"clip", op.value("from")}, {"linked", op.value("linked")}});
    const QVector<int> to = clipIds(s, op);
    s.selection.set(QSet<int>(from.begin(), from.end()));
    s.editor.copySelection();
    s.selection.set(QSet<int>(to.begin(), to.end()));
    s.editor.pasteAttributes(mask & s.editor.pasteAttributesAvailable());
}

} // namespace

QString paramName(AnimParam p)
{
    for (const NamedParam& n : kNamed)
        if (n.param == p) return n.name;
    const EffectDescriptor* d = nullptr;
    const EffectParam* ep = nullptr;
    if (EffectRegistry::paramFor(p, &d, &ep)) return d->id + "." + ep->name();
    if (QString effectId, key; Keys::effectParamOf(p, &effectId, &key) && effectId == QLatin1String(::Comp::kEffectId))
        return effectId + "." + key; // comp.n3.size, as op 'keyframe' takes it
    return Keys::info(p).id;
}

QJsonObject keyframesJson(const Clip& c)
{
    QJsonObject o;
    // Zoom X and Y with the same keyframes (linked zoom, op 'keyframe' param zoom, accents) show once as "zoom"
    const KeyTrack zx = c.keys.value(AnimParam::ZoomX), zy = c.keys.value(AnimParam::ZoomY);
    const bool zoom = !zx.isEmpty() && zx == zy;
    for (auto it = c.keys.begin(); it != c.keys.end(); ++it) {
        if (it.value().isEmpty() || (zoom && it.key() == AnimParam::ZoomY)) continue;
        QJsonArray list;
        for (const Keyframe& k : it.value()) {
            QJsonObject ko{{"at", c.start + k.frame - c.in}};
            ko["value"] = Keys::info(it.key()).color ? QJsonValue(Keys::toColor(k.value).name(QColor::HexArgb))
                                                     : QJsonValue(std::round(k.value * 10000) / 10000);
            if (k.ease != KeyEase::Linear) ko["ease"] = kEaseNames[int(k.ease)];
            list << ko;
        }
        o[zoom && it.key() == AnimParam::ZoomX ? QStringLiteral("zoom") : paramName(it.key())] = list;
    }
    for (auto it = c.curveKeys.begin(); it != c.curveKeys.end(); ++it) {
        if (it.value().isEmpty()) continue;
        QJsonArray list;
        for (const CurveKeyframe& k : it.value()) {
            QJsonObject ko{{"at", c.start + k.frame - c.in}, {"value", curvePointsJson(GradeCurves::parse(k.value))}};
            if (k.ease != KeyEase::Linear) ko["ease"] = kEaseNames[int(k.ease)];
            list << ko;
        }
        o[QStringLiteral("grade.") + it.key()] = list;
    }
    return o;
}

// keep / game of a reframe op: what stays readable above the reframed picture
static Reframe::KeepChoice keepChoice(const QJsonObject& op)
{
    Reframe::KeepChoice c;
    if (op.contains("game")) {
        c.game = op.value("game").toString().trimmed().toLower();
        if (!GameHud::find(c.game)) {
            QStringList ids;
            for (const GameHud::Game& g : GameHud::games()) ids << g.id;
            fail("BAD_ARGUMENT", "game must be " + ids.join(", ") + " (or leave it out: from the folder or file name)");
        }
    }
    const QJsonValue v = op.value("keep");
    if (v.isUndefined() || v.isNull()) return c;
    if (v.isBool()) {
        c.kind = v.toBool() ? Reframe::KeepChoice::KillFeed : Reframe::KeepChoice::None;
        return c;
    }
    const QString k = v.toString().trimmed().toLower();
    if (k == "auto") return c;
    if (k == "none" || k == "off") c.kind = Reframe::KeepChoice::None;
    else if (k == "killfeed" || k == "kill_feed") c.kind = Reframe::KeepChoice::KillFeed;
    else {
        QVector<double> n;
        for (const QString& part : k.split(',')) {
            bool ok = false;
            n << QLocale::c().toDouble(part.trimmed(), &ok);
            if (!ok) n.clear();
            if (n.isEmpty()) break;
        }
        if (n.size() != 4 || std::any_of(n.begin(), n.end(), [](double x) { return !(x >= 0 && x <= 1); }) || n[2] < 0.01
            || n[3] < 0.01 || n[0] + n[2] > 1.0001 || n[1] + n[3] > 1.0001)
            fail("BAD_ARGUMENT", "keep must be auto, killfeed, none or a region \"x,y,w,h\" (fractions 0..1 of the "
                                 "picture, e.g. \"0.7,0.05,0.3,0.2\")");
        c.kind = Reframe::KeepChoice::Custom;
        c.region = QRectF(n[0], n[1], n[2], n[3]);
    }
    return c;
}

void reframeClips(Session& s, const QVector<int>& ids, const QJsonObject& op)
{
    Reframe::Mode mode = Reframe::Mode::Auto;
    if (op.contains("mode") && !Reframe::modeFromId(op.value("mode").toString(), &mode))
        fail("BAD_ARGUMENT", "mode must be auto, center or fit");
    const double smoothness = op.contains("smoothness") ? numberOf(op, "smoothness", 0, 1) : 0.5;
    const bool bars = op.value("bars").toBool(true);
    QVector<int> overlays; // a whole timeline leaves its overlays (a webcam picture on V2) where they are
    const QVector<int> targets = s.editor.reframeTargets(ids, &overlays);
    QStringList overlayIds;
    for (int id : overlays) overlayIds << QString::number(id);
    if (targets.isEmpty())
        fail("NOT_FOUND", overlays.isEmpty()
                              ? QString("no video clip to reframe (titles, compound and multicam clips are left out)")
                              : QString("no video clip to reframe: only overlays (clips %1, smaller pictures on tracks "
                                        "above V1); name them in clips:[…] to reframe them anyway")
                                    .arg(overlayIds.join(", ")));
    const ProjectFormat f = s.format();
    QHash<int, QVector<Reframe::Key>> paths;
    QVector<Clip> clips;
    for (int id : targets) clips << *TimelineOps::findClip(s.project.timeline(), id);
    QHash<QString, QRectF> contents;
    if (mode == Reframe::Mode::Auto) {
        QStringList errors;
        QVector<int> unsure;
        paths = ReframeAnalysis::paths(clips, f, smoothness, [&s](const QString& path) {
            const MediaInfo* m = s.project.mediaInfo(path);
            return m ? m->length : 0;
        }, &errors, nullptr, nullptr, bars ? &contents : nullptr, keepChoice(op).game, &unsure);
        for (const QString& e : errors) s.notes << "not measured, stays centered: " + e;
        if (!unsure.isEmpty()) {
            QStringList ids;
            for (int id : unsure) ids << QString::number(id);
            s.notes << QString("no subject found in clips %1 (e.g. the camera moves): left centred, it may be cut off - "
                               "look with `frames`, move with op transform x")
                           .arg(ids.join(", "));
        }
    } else if (bars) {
        contents = barContents(clips);
    }
    const Reframe::KeepChoice choice = keepChoice(op);
    QVector<int> noGame;
    const QHash<int, QVector<Reframe::Keep>> keeps = s.editor.reframeKeeps(targets, mode, contents, choice, &noGame);
    if (!noGame.isEmpty()) {
        QStringList clips, games;
        for (int id : noGame) clips << QString::number(id);
        for (const GameHud::Game& g : GameHud::games()) games << g.id;
        fail("BAD_ARGUMENT", QString("keep:'killfeed' needs the game (clips %1: not known from the folder or file name); "
                                     "give game (%2) or a region \"x,y,w,h\"")
                                 .arg(clips.join(", "), games.join(", ")));
    }
    // The kill feed copies follow the feed's lines (hidden while there are none), when they can be read
    QHash<int, QVector<Reframe::Keep>> fitted = keeps;
    {
        QStringList errors;
        const auto feeds = KillFeedLines::feeds(clips, f, mode, contents, choice, [&s](const QString& path) {
            const MediaInfo* m = s.project.mediaInfo(path);
            return m ? m->length : 0;
        }, &errors);
        for (const QString& e : errors) s.notes << "kill feed lines not read, the whole region is kept: " + e;
        KillFeedLines::attach(fitted, feeds);
    }
    s.editor.reframeClips(targets, mode, paths, contents, &fitted);
    if (!overlays.isEmpty())
        s.notes << QString("overlays not reframed, they keep their place and size in the frame: clips %1 (a smaller "
                           "picture on a track above V1, e.g. a webcam; name them in clips:[…] to reframe them anyway)")
                       .arg(overlayIds.join(", "));
    QStringList kept, followed, noLines, whole;
    for (int id : targets)
        for (const Reframe::Keep& k : fitted.value(id)) {
            const Reframe::FeedUse use = Reframe::feedUse(k.feed);
            if (use == Reframe::FeedUse::None) {
                noLines << QString::number(id);
                continue;
            }
            kept << QString("%1: %2 (%3)").arg(id).arg(k.id, GameHud::regionText(k.region));
            if (use == Reframe::FeedUse::Follow) followed << QString::number(id);
            else if (k.feed.measured) whole << QString::number(id);
        }
    if (!kept.isEmpty())
        s.notes << "kept readable at the top of the frame (a cropped copy of the clip on a track above, info "
                   "keep_region): " + kept.join(", ");
    if (!followed.isEmpty())
        s.notes << "the kill feed copy follows its lines (clips " + followed.join(", ")
                       + "): hidden while the feed is empty, as tall as its lines and as wide as the widest one";
    if (!noLines.isEmpty())
        s.notes << "no kill feed line in clips " + noLines.join(", ") + ": no kill feed copy for them";
    if (!whole.isEmpty())
        s.notes << QString("no kill feed line found in clips %1 over %2 s of footage or more (the game's HUD may have "
                           "another scale or layout): their copy keeps the whole kill feed region all the time")
                       .arg(whole.join(", "))
                       .arg(Reframe::kFeedFallback);
    QStringList cropped;
    for (auto it = contents.cbegin(); it != contents.cend(); ++it)
        if (BarDetect::hasBars(*it)) cropped << QFileInfo(it.key()).fileName() + " (" + contentText(*it) + ")";
    if (!cropped.isEmpty()) s.notes << "black bars cropped, the picture between them fills the frame: " + cropped.join(", ");
    QStringList moves;
    for (int id : targets) {
        const Clip* c = TimelineOps::findClip(s.project.timeline(), id);
        const int keys = c && c->keys.contains(AnimParam::PosX) ? int(c->keys[AnimParam::PosX].size())
                         : c && c->keys.contains(AnimParam::PosY) ? int(c->keys[AnimParam::PosY].size()) : 0;
        if (mode == Reframe::Mode::Auto) moves << QString("%1: %2").arg(id).arg(keys ? QString("%1 keys").arg(keys) : "still");
    }
    s.notes << QString("reframed %1 clip(s) to %2x%3 (%4)%5")
                   .arg(targets.size())
                   .arg(f.width)
                   .arg(f.height)
                   .arg(Reframe::modeId(mode))
                   .arg(moves.isEmpty() ? QString() : "; position keyframes per clip: " + moves.join(", "));
}

void prepareReframe(const QJsonObject& editArgs, Context& ctx)
{
    const QJsonArray ops = editArgs.value("ops").isObject() ? QJsonArray{editArgs.value("ops")} : editArgs.value("ops").toArray();
    QVector<Clip> clips;
    try {
        Session s(editArgs.value("project").toString()); // a copy of what the app shows
        int sequence = s.project.currentSequence();
        for (const QJsonValue& v : ops) {
            const QJsonObject op = v.toObject();
            const QString name = op.value("op").toString();
            if (name == "timeline") sequence = s.sequenceOf(op.value("timeline"));
            const bool reframe = name == "reframe" && op.value("mode").toString("auto") == "auto";
            const bool copy = name == "new_timeline" && op.value("reframe").toString() == "auto" && op.contains("from");
            if (!reframe && !copy) continue;
            const Sequence* q = s.project.sequence(copy ? s.sequenceOf(op.value("from")) : sequence);
            if (!q) continue;
            QSet<int> only;
            for (const QJsonValue& id : op.value("clips").toArray()) only.insert(id.toInt());
            if (op.contains("clip")) only.insert(op.value("clip").toInt());
            for (const Track& t : q->timeline.video)
                for (const Clip& c : t.clips)
                    if (Reframe::canReframe(c) && (only.isEmpty() || only.contains(c.id))) clips << c;
        }
        const FrameRate rate = s.project.format().rate;
        for (int i = 0; i < clips.size(); ++i) {
            const MediaInfo* m = s.project.mediaInfo(clips[i].mediaPath);
            if (auto n = ReframeAnalysis::need(clips[i], rate, m ? m->length : 0)) {
                if (const auto r = BarDetect::content(clips[i].mediaPath)) n->content = *r; // as reframe:bars (default)
                ReframeAnalysis::analyze(*n);
            }
            if (ctx.progress) ctx.progress(double(i + 1) / clips.size());
        }
    } catch (const Error&) {
        // the op reports it where it runs
    }
}

void addLookOps(QVector<OpDef>& ops)
{
    ops << OpDef{"color", "{op:'color', clips, lift?, gamma?, gain?, offset?, contrast?, pivot?, saturation?, "
                          "temperature?, tint?, exposure?, lut?, curves?, enabled?, reset?, at?, keyframe?}",
                 "Color page grade (primary wheels, LUT)",
                 "Wheels lift/gamma/gain/offset: a number (master) or {y, r, g, b}. Neutral: lift 0, gamma 0, gain 1, "
                 "offset 25 (ranges: lift/gamma -1..1, gain 0..4, offset 0..100). contrast 0..2 (1), pivot 0..1 "
                 "(0.435), saturation 0..100 (50), temperature -4000..4000 (0, + = warmer), tint -100..100 (0, + = "
                 "magenta), exposure -4..4 stops (0). lut: name from `effects` or a .cube/.3dl/.csp/Hald image file, \"\" removes it. "
                 "reset:true removes the whole grade, reset:[\"liftY\", …] sets single values back. Values that "
                 "have keyframes get one at `at` (default: clip start); keyframe:true/false with `at` sets/removes a "
                 "keyframe of every value there. Single grade values animate with {op:'keyframe', param:'grade.gainY'}. "
                 "curves: {y, r, g, b, hue_hue, hue_sat, lum_sat}, each a list of [x, y] points in 0..1 ([] = "
                 "straight). y/r/g/b map input to output brightness (after the wheels; master y first, then the "
                 "channel), smooth through the points and flat beyond the first and last; e.g. y [[0,0],[0.25,0.2],"
                 "[0.75,0.82],[1,1]] = an S curve (more contrast). The others work on the hue (x 0 = red, 1/3 green, "
                 "2/3 blue, wrapping) or the brightness (lum_sat): y 0.5 = unchanged; hue_sat/lum_sat y * 2 = "
                 "saturation factor (0 = gray), hue_hue (y - 0.5) * 360 = hue turn in degrees (HSV hue, brightness kept). "
                 "Curves are animatable: curves that have keyframes get one at `at` (default: clip start); curves with "
                 "`at` and keyframe:true/false set/remove keyframes of those curves (value null with keyframe:true keeps "
                 "the current curve there); or animate single curves with {op:'keyframe', param:'grade.curveY', …} "
                 "(between keyframes the two curves' outputs are blended, so point counts may differ).",
                 opColor, kClipKeys,
                 {{"lift", kWheelKeys}, {"gamma", kWheelKeys}, {"gain", kWheelKeys}, {"offset", kWheelKeys}, {"curves", kCurveKeys}}}
        << OpDef{"still", "{op:'still', clips?, add?, at?, label?, apply?, remove?}",
                 "Color page stills: keep a graded frame with its grade, apply that grade to other clips",
                 "add:true keeps the frame at `at` (timeline frame inside the first clip, default its start) as the "
                 "viewer shows it, together with that clip's whole grade (wheels, curves, qualifier, windows, LUT, "
                 "keyframes); the notes give its id. apply:<id> puts the still's grade onto `clips` (replacing "
                 "theirs) - to match shots: grade one, keep a still, apply it to the others. remove:<id> deletes "
                 "it. Stills are listed in `info` (stills) and stored in the project (at most 32). Look at one with "
                 "{frames, source:<project>, still:<id>}, next to the timeline at a time with at:[…].",
                 opStill, kClipKeys}
        << OpDef{"qualifier", "{op:'qualifier', clips, add?, remove?, color?, hue?, hue_width?, hue_soft?, sat_low?, "
                              "sat_high?, sat_soft?, lum_low?, lum_high?, lum_soft?, invert?, window?, lift?, gamma?, gain?, "
                              "offset?, contrast?, pivot?, saturation?, temperature?, tint?, exposure?, at?, keyframe?}",
                 "Color page qualifier: grade only the picked colours (skin, sky)",
                 "One per clip, part of its grade. It selects by colour: hue in degrees (0 red, 120 green, 240 blue) "
                 "within hue_width degrees around it (360 = every hue), fading over hue_soft degrees beyond; "
                 "saturation (chroma = max - min of R, G, B, in %) from sat_low to sat_high, brightness (luma %) "
                 "from lum_low to lum_high, each fading over its *_soft. The selection is taken after the wheels and "
                 "curves of the clip. color:\"#rrggbb\" sets a range around that colour (then single values on top). "
                 "Inside the selection its own correction applies (lift … exposure like op 'color', neutral by "
                 "default): e.g. {op:'qualifier', clips:[3], color:'#c8906c', saturation:40} = calmer skin. "
                 "invert:true = everything except the selection. window:n limits it to shape window n of the clip (op "
                 "'window'; its soft edge too; 0 = the whole picture again), e.g. only the face's skin. The first qualifier op on a clip adds it (default "
                 "range: skin tones); remove:true deletes it. Values that have keyframes get one at `at`; "
                 "keyframe:true/false sets/removes a keyframe of every qualifier value there; single values animate "
                 "with {op:'keyframe', param:'grade.q.hue'}. Look at the result with `frames`.",
                 opQualifier, kClipKeys,
                 {{"lift", kWheelKeys}, {"gamma", kWheelKeys}, {"gain", kWheelKeys}, {"offset", kWheelKeys}}}
        << OpDef{"window", "{op:'window', clips, window?, add?, remove?, shape?, x?, y?, width?, height?, rotation?, "
                           "softness?, invert?, fill?, amount?, color?, lift?, gamma?, gain?, offset?, contrast?, pivot?, "
                           "saturation?, temperature?, tint?, exposure?, at?, keyframe?}",
                 "Color page window (a shape mask): grade or hide part of the picture",
                 "Up to 8 windows per clip, part of its grade (copied, reset and switched off with it). add:'ellipse' "
                 "or 'rectangle' makes a new one (number = first free one, see notes; default centered, 40 x 40 %). "
                 "x/y = center in % of the picture width/height from the top left (50/50 = middle), width/height in % "
                 "of the picture width/height, rotation in degrees (counterclockwise), softness = soft edge outside the "
                 "shape in % of the picture height (default 5), invert:true = everything outside. Inside the window "
                 "its own correction applies (lift … exposure like op 'color', neutral by default) and a fill: none, "
                 "blur (amount 0..100 like the blur effect), pixelate (block size: amount 100 = 1/50 of the picture "
                 "height, 22 px in 1080p, which makes a ~200 x 30 px player name an unreadable row of blocks; 50 = "
                 "11 px; at least 2 px; projects from before 0.14 keep their coarser blocks as amounts above 100) "
                 "or color (color \"#rrggbb\", covers it). Hide a face or a name: fill:'blur' or 'pixelate'. "
                 "The picture is the clip before transform/crop. Values that have keyframes get one at `at` (default "
                 "clip start); keyframe:true/false with `at` sets/removes a keyframe of every window value there. "
                 "Animate single values with {op:'keyframe', param:'grade.w1.x'}. remove:true deletes the window.",
                 opWindow, kClipKeys,
                 {{"lift", kWheelKeys}, {"gamma", kWheelKeys}, {"gain", kWheelKeys}, {"offset", kWheelKeys}}}
        << OpDef{"track_window", "{op:'track_window', clips, window, from?, to?}",
                 "the window follows the object under it (tracker, position only)",
                 "Tracks what is inside window `window` from `from` to `to` (timeline frames inside the clip, default "
                 "clip start to clip end; to < from tracks backwards) and sets x/y keyframes of the window on every "
                 "frame (keyframes in that range are replaced). Place the window on the object at `from` first. "
                 "Stops where the picture no longer matches (see notes); move the window there and track again. Works "
                 "on the clip's picture before transform, speed changes included. Slow: ~10–40 frames per second.",
                 opTrack, kClipKeys}
        << OpDef{"blur_names", "{op:'blur_names', clips?, track?, template?:'all', style?:'blur', strength?}",
                 "hide player names: finds text in the picture and blurs/pixelates it over time (kill feed, chat, name tags)",
                 "Without clips/track: every video clip of the timeline. Finds text-like regions a few dozen times a second "
                 "(no OCR: what the text says is unknown) and makes rectangle windows (op 'window', fill blur or "
                 "pixelate) that grow, shrink and move with it; text that moves (name tags above heads) is followed. "
                 "template decides which text counts: cs2 (default CS2 HUD: names above the team avatars, kill feed, "
                 "chat, spectated player, weapons dropped by others, name tags in the view; not radar, money, health, ammo, "
                 "timer, round messages, crosshair, weapon list), valorant (kill feed, chat, name tags; not minimap, score "
                 "bar, abilities, ammo) or all (any text, default; also ammo and timers). The templates follow the game's "
                 "screen: black bars in the file (4:3 between bars) and a stretched 4:3 clip (picture_aspect) move the "
                 "HUD zones with it (notes say so). "
                 "style blur (default) or pixelate, strength 1..100 (blur default 60, pixelate 100 = 1/50 of the "
                 "picture height per block). Uses free windows of the clip (8 per clip; the notes say which); text that "
                 "found no free window is left out (see notes). Look with `frames` and remove false ones with "
                 "{op:'window', clips, window, remove:true}. Measuring takes about as long as playing the clip "
                 "(cached per file).",
                 opBlurNames, kClipKeys}
        << OpDef{"transform", "{op:'transform', clips, fit?:'none'|'blur', zoom?, zoom_x?, zoom_y?, x?, y?, rotation?, tilt_x?, tilt_y?, fov?, "
                              "crop_left?, crop_right?, crop_top?, crop_bottom?, opacity?, fit_blur?, fit_dim?, transform_on?, "
                              "crop_on?, opacity_on?, reset?, at?}",
                 "Inspector transform/crop/opacity of video clips; fit:'blur' = blurred background (9:16 from 16:9)",
                 "zoom 1 = the clip's picture fitted into the frame keeping its shape (a 1920x1080 clip in a "
                 "1080x1920 timeline is 1080x607.5 wide/high, centered, with transparent bars above and below); x/y "
                 "in pixels of the timeline from the center, y up; rotation in degrees, counterclockwise. tilt_x/tilt_y "
                 "tilt the picture in depth around the same point rotation turns around (its center after x/y), in "
                 "degrees -89..89: tilt_x about the horizontal axis (positive = the top goes away), tilt_y about the "
                 "vertical one (positive = the right side goes away); fov = the camera's field of view for it in "
                 "degrees 5..120 (default 40; small = flat, large = strong perspective). crop_* = "
                 "timeline pixels on that fitted picture at zoom 1, cut off the picture's own edges (not the frame's), "
                 "the same unit at every zoom and timeline shape: crop px = source px * fitted width / source width "
                 "(1920x1080 clip: * 1 in a 1920x1080 timeline, * 0.5625 in 1080x1920, * 0.5 in 960x540). Crop "
                 "applies before zoom/position/rotation, so at zoom 2 a crop of 100 hides 200 timeline pixels; the "
                 "cut area is transparent (tracks below show). Cropping never moves what is left: it stays where it "
                 "was in the picture, and x/y/zoom/rotation act on the whole picture around ITS center (not the "
                 "center of the part left). To center a cropped part, move by its distance from the picture center "
                 "times zoom: x = -zoom * (crop_left - crop_right) / 2, y = zoom * (crop_top - crop_bottom) / 2. "
                 "Example, a 9:16 timeline (1080x1920) with a 1920x1080 clip (fitted 1080x607.5, crop px = source px * "
                 "0.5625) showing only the facecam at source x 1440..1920, y 0..360, centered and full width: "
                 "crop_left 810, crop_bottom 405, zoom 4 (270 px left * 4 = 1080), x -1620, y -810. opacity 0..100. "
                 "fit:'blur' fills the frame around the fitted picture (bars, room left by zoom < 1, moves, rotation) "
                 "with a blurred copy of the same picture, enlarged to cover the frame: a vertical video from 16:9 "
                 "material on ONE track (one clip per scene, decoded once, plays smoothly), instead of a blurred second "
                 "copy on the track below. The copy shows the clip's whole (cropped) picture and does not zoom or move "
                 "with it; zoom 1.2-1.5 crops the edges of the sharp picture and keeps a HUD readable. fit_blur 0..100 "
                 "(default 70), fit_dim 0..100 = percent darker than the clip (default 20); "
                 "fit:'none' = transparent again (default). Opacity and fades act on the whole clip; titles do not "
                 "take it. reset:true sets all back first. "
                 "Values that have keyframes: with `at` a keyframe there; without `at` the whole curve follows (zoom "
                 "scaled, the others shifted by the difference at the clip start), so accents keep their shape around "
                 "a new zoom or place: the first frame gets the value, with an `accent` on it the value the accent "
                 "rests on (only while its keyframes are as the accent wrote them; "
                 "accents from projects of versions before 0.30 count as set by hand). transform_on/crop_on/opacity_on:false switch that "
                 "Inspector section off (its values and keyframes stay but do not apply, e.g. to compare), true on "
                 "again; `info` shows them when off.",
                 opTransform, kClipKeys}
        << OpDef{"reframe", "{op:'reframe', clips?, track?, mode?:'auto'|'center'|'fit', smoothness?:0.5, bars?:true, keep?:'auto', game?}",
                 "Auto-Reframe: clips fill this timeline's shape (16:9 footage in a 9:16 short) and follow their subject",
                 "Without clips/track: every video clip of the timeline (titles, compound and multicam clips are left "
                 "out, and overlays: a smaller picture on a track above V1 such as a webcam in a corner keeps its "
                 "place and size in the frame; name it in clips to reframe it anyway). mode auto (default) = zoom to fill + x/y keyframes that keep the subject in view: measures the "
                 "picture (motion, detail, faces/skin; a game's busy picture stays near the middle where the "
                 "crosshair is), the camera holds still inside a dead zone, moves eased without overshooting and "
                 "jumps only at scene cuts. Measuring takes roughly 5-10 s per minute of 1080p footage the first time "
                 "(cached per file). mode center = zoom to fill, middle of the picture, no keyframes; mode fit = the whole picture "
                 "fitted in with a blurred copy behind (fit:'blur'; also 9:16 footage in a 16:9 timeline). "
                 "smoothness 0..1 (default 0.5): 0 follows closely, 1 calm (bigger dead zone, slower moves). bars "
                 "(default true): black bars baked into the recording (a 4:3 game in a 16:9 video) are found, cropped, "
                 "and only the picture between them is measured and fills the frame - bars are never wanted in a "
                 "reframed short; false = the whole picture as it is. Replaces "
                 "the clips' zoom/x/y and their keyframes (rotation, other keyframes stay; the crop too unless bars "
                 "were found); fine-tune with "
                 "'transform'/'keyframe' and look with `frames`. keep: what stays readable above the reframed "
                 "picture, as a copy of the clip cropped to that region on a free track above, centred near the top "
                 "of the frame (below the platforms' buttons; picture in picture, same undo step). 'auto' (default) = "
                 "the kill feed of game footage when the reframe cuts the sides away (the game from game, or from the "
                 "folder or file name: cs2, valorant - as `highlights` knows them); 'killfeed' = that kill feed "
                 "always; a region \"x,y,w,h\" (fractions 0..1 of the whole picture) = that part; 'none' = nothing. "
                 "A CS2 kill feed copy follows the feed's lines (read 10 times a second): hidden while there are none, "
                 "as tall as the lines and as wide as the widest one (keyframes on opacity, crop and place); a clip "
                 "without any line gets no copy, unless it is 20 s of footage or longer (then the HUD probably looks "
                 "other than the analysis knows: the copy keeps the whole region, a note says so). "
                 "The copy is linked to its clip (`info` link) and follows it: move, trim, split, delete, speed go "
                 "for both; place or crop the copy itself with 'transform' on its id. "
                 "Reframing a clip again replaces its earlier copies (none removes them); `info` shows them with "
                 "keep_region. A 4:3 game between black bars: the game's region is taken inside the bars. For a whole short in one call: new_timeline with "
                 "from, aspect:'9:16' and reframe:'auto'.",
                 opReframe, kClipKeys}
        << OpDef{"crop_bars", "{op:'crop_bars', clips?, track?}",
                 "crop the black bars baked into recordings (a 4:3 game in a 16:9 video, a letterboxed film)",
                 "Without clips/track: every video clip of the timeline. Finds the bars per file (a dozen pictures "
                 "spread over it; a dark scene or a HUD does not count as a bar; cached) and sets the clips' crop to "
                 "the picture between them (crop keyframes removed); zoom and position stay - in a 4:3 timeline add "
                 "transform zoom, for a short use 'reframe' (it crops the bars itself). Files without bars are left "
                 "alone. `probe` shows what was found (content).",
                 opCropBars, kClipKeys}
        << OpDef{"picture_aspect", "{op:'picture_aspect', clips?, track?, aspect}",
                 "show a stretched recording at its true shape (4:3 game footage stretched to 16:9)",
                 "aspect: '4:3', a number (width / height) or 'file' (the file's own shape again, default of every "
                 "clip). Many players record a 4:3 game stretched to 16:9 (wide heads, oval circles); aspect:'4:3' "
                 "shows it in its true proportions in preview, export and reframe (in a 16:9 "
                 "timeline with room left and right, fill it with transform fit:'blur' or use a 4:3 timeline: "
                 "new_timeline aspect:'4:3'). Crop values keep their share of the picture. There is no reliable "
                 "automatic detection: set it when the footage looks stretched (`frames`).",
                 opPictureAspect, kClipKeys}
        << OpDef{"hdr", "{op:'hdr'|'input_color_space', clips?, track?, input_color_space?, to_sdr?}",
                 "clip input color space (Auto, Unchanged, Rec.709, sRGB, Rec.601, Display P3, Rec.2020, HLG, PQ, "
                 "Apple Log, S-Log3, V-Log, ARRI LogC3)",
                 "input_color_space: auto (default: 0.28 behaviour - HDR HLG/PQ mapped to SDR BT.709, SDR unchanged), "
                 "unchanged (no conversion at all, e.g. for an HDR/log LUT), rec709, srgb, rec601-ntsc, rec601-pal, "
                 "display-p3, rec2020, rec2020-hlg, rec2020-pq, apple-log, sony-slog3, panasonic-vlog, arri-logc3. "
                 "Legacy to_sdr (or hdr_to_sdr): true = auto, false = unchanged. `info` shows input_color_space on "
                 "clips that are not auto (and hdr_to_sdr:false for unchanged). An HDR video out: every clip in the "
                 "range unchanged (all HLG or all PQ) and a 10-bit format (render format h265-10, av1-10, prores) - "
                 "the file is tagged BT.2020 + PQ/HLG with the source's mastering display / MaxCLL; 8-bit formats stay "
                 "SDR-tagged (a note says so). Titles on top keep their SDR values (white = the HDR peak).",
                 opHdr, kClipKeys + QStringList{"hdr_to_sdr", "space"}}
        << OpDef{"input_color_space", {}, {}, {}, opHdr, kClipKeys + QStringList{"hdr_to_sdr", "space"}}
        << OpDef{"keyframe", "{op:'keyframe', clips, param, at, value?, ease?, remove?, move_to?} or {op:'keyframe', "
                             "clips, param, keys:[{at, value?, ease?, remove?, move_to?}, …]} or {op:'keyframe', clips, "
                             "param, clear:true}",
                 "animate a value",
                 "param: zoom (zoom_x and zoom_y together; `info` shows them as zoom while they match), zoom_x, "
                 "zoom_y, x, y, rotation, tilt_x, tilt_y, fov, crop_left, crop_right, crop_top, crop_bottom, opacity, "
                 "fit_blur (0..100, blurred background fill), fit_dim (0..100), title_size, title_x, title_y, "
                 "title_color (\"#rrggbb\" or \"#aarrggbb\"; a shape: its fill), title_outline_width (pixels), "
                 "title_outline_color (\"#rrggbb\" or \"#aarrggbb\"), title_box_padding (pixels), title_box_color "
                 "(\"#rrggbb\" or \"#aarrggbb\"), shape_width, shape_height, shape_rotation, shape_reveal (0..100, "
                 "the stroke drawing itself), volume (dB, audio clips), pan (-100..100, audio clips) or an effect "
                 "parameter \"<effect>.<key>\" (keys: `effects <id>`; e.g. chromakey.distance, chromakey.softness, "
                 "chromakey.spill, chromakey.spill_range, chromakey.spill_edge; grade values: grade.liftY, "
                 "grade.gainR, grade.saturation, …; grade curves: grade.curveY, grade.curveR, grade.curveG, "
                 "grade.curveB, grade.hueHue, grade.hueSat, grade.lumSat with value as a list of [x, y] points in "
                 "0..1, [] = straight). at = timeline frame inside the clip (its end counts as "
                 "its last frame; outside is an error - with several clips, ones no time falls in are left alone), or "
                 "{clip, offset} / {clip, source} (relative to the clip, stays right when clips move: "
                 "at:{clip:7, offset:\"2s\"} = 2 s after clip 7 starts). Without value "
                 "the keyframe keeps the current value there. ease (from this keyframe on): linear, ease_in, ease_out, "
                 "ease_in_out. Between keyframes the value is interpolated; with no keyframes left the static value "
                 "applies. Times in `info` keyframes are timeline frames. Units as in op 'transform' (crop_*: timeline "
                 "pixels on the fitted picture). move_to = move the keyframe at `at` to this time inside the clip "
                 "(value, ease and curve handles stay; one already there is replaced). For a zoom punch, flash or "
                 "shake on a hit use op 'accent' (one op for many times).",
                 opKeyframe, kClipKeys, {{"keys[]", kKeyframeKeys}}}
        << OpDef{"accent", "{op:'accent', at:[times]|markers:true, clips?, preset?, strength?, length?, punch?, flash?, "
                           "shake?}",
                 "zoom punch / flash / shake on hits (kills, beats, drops), written as keyframes",
                 "at = the hit times (one time or a list, e.g. bar ones from `beats`, or the hits of `highlights`: "
                 "its hit_s, not kill_s which comes a few frames later, as {media:file, source:'<hit_s>s'}); "
                 "markers:true adds the timeline markers. Without clips: every enabled video clip with a picture "
                 "under each time (no titles); clips: only these. preset (default hit; `effects` lists them): "
                 "punch (zoom +15 %, lands back in 0.25 s), flash (exposure +2 stops, 0.2 s; only when asked for), shake (position jumps "
                 "of up to 3 % of the frame, 0.25 s), hit (zoom punch 7 %, 0.3 s, no flash, no shake: a kill), big "
                 "(zoom punch 12 %, 0.35 s: the one big moment of a video, not every kill), drop "
                 "(zoom punch 18 %, 0.5 s: the music drop), pulse (zoom +5 %, 0.15 s: beats). strength scales "
                 "it (0.5 half, 2 double); length = how long it takes to fade (\"0.4s\"); punch (share: 0.15 = 15 % "
                 "bigger, negative = smaller), flash (stops, negative = darker) and shake (share of the frame's "
                 "shorter side) set one part directly, 0 leaves it out. The peak sits on the time, the rise starts "
                 "~30 ms before. Writes ordinary keyframes (zoom, grade.exposure, x, y) on top of what the clip has "
                 "there (a slow zoom keeps going) that add up for close hits; flashes keep 0.5 s apart (a burst of "
                 "kills would strobe), the hits in between get punch and shake only. Change or remove them with op "
                 "'keyframe'. Shake moves the picture: on a clip that just fills the frame the edge shows (zoom a "
                 "little, or fit:'blur'). Save the big accents for the big moments: the same one on every cut wears "
                 "off; pulse suits beats.",
                 opAccent, kClipKeys}
        << OpDef{"copy_attributes", "{op:'copy_attributes', from, clips, attributes?}",
                 "Paste Attributes: copy values of clip `from` to the clips",
                 "attributes (default all): zoom (with fit), position, rotation, crop, opacity, effects (video and audio), color "
                 "(grade), speed, volume, pan, fades. Keyframes come along.",
                 opCopyAttributes, kClipKeys};
}

} // namespace Cli::detail
