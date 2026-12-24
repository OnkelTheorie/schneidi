// SPDX-License-Identifier: AGPL-3.0-only
#include "core/AiMemory.h"
#include "core/ProjectFile.h"

#include "core/Automation.h"
#include "core/AppPaths.h"
#include "core/CodeTrust.h"
#include "core/TitleLookJson.h"
#include "core/PathKey.h"
#include "core/ProjectRefs.h"
#include "core/Relink.h"

#include "core/Captions.h"
#include "core/CompGraph.h"
#include "core/Dynamics.h"
#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/Equalizer.h"
#include "core/GradeCurves.h"
#include "core/GradeWindows.h"
#include "core/Keyframes.h"
#include "core/MediaMark.h"
#include "core/Shapes.h"
#include "core/Drawing.h"
#include "core/MediaAspect.h"
#include "core/Retime.h"
#include "core/SfxSynth.h"
#include "core/TimelineOps.h"
#include "core/TimelineStory.h"

#include <QColor>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QDateTime>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <array>
#include <utility>
#include <cmath>

namespace {

// What reading a hand-edited file had to repair (fromJson collects it for its warning; nullptr = not collecting)
thread_local QStringList* t_repairs = nullptr;
thread_local bool t_textNumbers = false; // a number written as text ("119") was read

void repaired(const QString& what)
{
    if (t_repairs && !t_repairs->contains(what)) *t_repairs << what;
}

// ProjectData::missingAt: fromJson collects into t_missingOut, toJson reads t_missingIn (nullptr = none)
thread_local QHash<QString, QString>* t_missingOut = nullptr;
thread_local const QHash<QString, QString>* t_missingIn = nullptr;

// Reading: `abs` stays missing, its relative path pointed at `candidate` (remembered for the next save)
void stillMissing(const QString& abs, const QString& candidate)
{
    if (t_missingOut && !abs.isEmpty() && !candidate.isEmpty() && !t_missingOut->contains(abs))
        t_missingOut->insert(abs, candidate);
}

// Writing: a file's path relative to the project. A file still missing keeps the place its relative path pointed at
// when it was read (computed from the stale absolute path, a project moved before its media lost them for good:
// "../home/a/..." on Windows, "C:/x/..." on Linux)
QString relativePath(const QDir& projectDir, const QString& path)
{
    if (t_missingIn && !path.isEmpty())
        if (const auto it = t_missingIn->constFind(path); it != t_missingIn->cend() && !QFileInfo::exists(path))
            return projectDir.relativeFilePath(*it);
    return projectDir.relativeFilePath(path);
}

// Frame numbers and ids from the file (edited by hand or by an AI: may say anything) stay inside +-2^30, so that the
// sum of two (start + length, the next id) cannot overflow. A whole number written as text ("119") is that number
// (it was 0: a clip with "out":"119" became 1 frame long)
int intOf(const QJsonValue& v, int fallback = 0)
{
    constexpr int kLimit = 1 << 30;
    if (v.isString()) {
        bool ok = false;
        const double d = v.toString().trimmed().toDouble(&ok);
        if (ok && std::isfinite(d) && d == std::floor(d)) {
            t_textNumbers = true;
            return int(std::clamp(d, double(-kLimit), double(kLimit)));
        }
    }
    return std::clamp(v.toInt(fallback), -kLimit, kLimit);
}

// Milliseconds (transcript words), likewise: a double beyond qint64 would not even convert
qint64 msOf(const QJsonValue& v)
{
    constexpr double kLimit = double(qint64(1) << 50);
    return qint64(std::clamp(v.toDouble(), -kLimit, kLimit));
}

// Track EQ/compressor: only written when not the default; loading clamps the values (hand-edited files)
QJsonObject formatToJson(const ProjectFormat& f)
{
    QJsonObject o{{"width", f.width}, {"height", f.height}, {"fpsNum", f.rate.num}, {"fpsDen", f.rate.den}};
    if (f.audioChannels != 2) o["channels"] = f.audioChannels; // stereo projects stay as they were
    return o;
}

QJsonObject eqToJson(const TrackEq& eq)
{
    QJsonArray bands;
    for (const EqBand& b : eq.bands)
        bands << QJsonObject{{"on", b.on}, {"freq", b.freq}, {"gainDb", b.gainDb}, {"q", b.q}};
    return QJsonObject{{"on", eq.on}, {"bands", bands}};
}

TrackEq eqFromJson(const QJsonObject& o)
{
    TrackEq eq;
    eq.on = o.value("on").toBool();
    const QJsonArray bands = o.value("bands").toArray();
    for (int i = 0; i < std::min<int>(bands.size(), int(eq.bands.size())); ++i) {
        const QJsonObject b = bands[i].toObject();
        EqBand& band = eq.bands[size_t(i)];
        band.on = b.value("on").toBool(band.on);
        band.freq = b.value("freq").toDouble(band.freq);
        band.gainDb = b.value("gainDb").toDouble(band.gainDb);
        band.q = b.value("q").toDouble(band.q);
    }
    return Equalizer::clamped(eq);
}

QJsonObject dynamicsToJson(const TrackDynamics& d)
{
    return QJsonObject{{"on", d.on},           {"thresholdDb", d.thresholdDb}, {"ratio", d.ratio},
                       {"attackMs", d.attackMs}, {"releaseMs", d.releaseMs},     {"kneeDb", d.kneeDb},
                       {"makeupDb", d.makeupDb}};
}

TrackDynamics dynamicsFromJson(const QJsonObject& o)
{
    TrackDynamics d;
    d.on = o.value("on").toBool();
    d.thresholdDb = o.value("thresholdDb").toDouble(d.thresholdDb);
    d.ratio = o.value("ratio").toDouble(d.ratio);
    d.attackMs = o.value("attackMs").toDouble(d.attackMs);
    d.releaseMs = o.value("releaseMs").toDouble(d.releaseMs);
    d.kneeDb = o.value("kneeDb").toDouble(d.kneeDb);
    d.makeupDb = o.value("makeupDb").toDouble(d.makeupDb);
    return Compressor::clamped(d);
}

// Format versions. Raise only when an older schneidi would silently misread the new data (it then rejects the
// file); new optional fields need no new version (written only when set, read with a default).
//  1: first format (0.1, until 2026-09-30)
//  2: audio streams per file (clip "audioStream"). Older versions would play only stream 1 and lose the assignment.
//  3: crop measured on the clip's picture as it fits into the frame (0.12, convertCrop). Older versions would crop
//     pictures of another shape than the frame wrongly.
//  4: Color page window fill "pixelate" on a five times finer scale (0.14, convertPixelate). Older versions would
//     show far coarser blocks than set.
//  5: a timeline with its own resolution (sequence "width"/"height", 0.16). Older versions would show it at the
//     project's resolution with every position and title in the wrong place. Written only when a sequence has one:
//     projects without stay version 4 and keep opening in 0.14/0.15 (writtenVersion).
//  6: Color page windows 5 to 8 on a clip (GradeWindows::kMax 4 -> 8, 0.16, hiding player names). Older versions
//     keep the data but neither show nor render those windows: an export would show the names they hide. Written
//     only when a clip uses one of them (writtenVersion). Likewise the rest of 0.16 that 0.15 would open without a
//     word and show or export differently: a recording's own picture shape, a kept region, counter/progress titles,
//     push/whip transitions, in-between pictures in slow motion, word captions.
//  7: pictures tilted in depth (clip transform tiltX/tiltY, comp transform node tilt_x/tilt_y, 0.20). Older versions
//     would show and export them flat without a word. Written only when something is tilted (writtenVersion).
//  8: multichannel sound (0.23): a mix in 5.1/7.1 (format "channels") or clips that play only some channels of their
//     stream (clip "channels", a wireless microphone on channels 3/4). Older versions would mix stereo / play every
//     channel (the microphone twice). Written only when used (writtenVersion): stereo projects stay as they were.
//     Also track volume automation (track "volumeAuto", same 0.23 cycle, version 8 was not released without it):
//     older versions would play the fader alone - the music that was drawn down under the speech at full level.
//     And track pan automation (track "panAuto", same cycle): older versions would play the knob alone.
//  9: Color management and curve keyframes (0.29). Animatable Color page curves (clip "curveKeys"): older versions would
//     silently show and export the static (or untouched) curve instead of the animation. Per-clip input color space
//     (clip "inputColorSpace"): older versions would ignore it and render log or wide-gamut footage wrongly. Written only
//     when a clip or still has curve keyframes, or a clip uses a space other than Auto / Unchanged (writtenVersion).
// 10: code clips (title "kind":"code", 0.30). Older versions would read one as an empty text title: it draws nothing, and
//     the next save there drops the script. Written only when a timeline has one (writtenVersion).
//     Also hits as transitions (impact, zoom, spin, glitch: TransitionStyle::isHit; same 0.30 cycle, version 10 was not
//     released without them): older versions would show a dissolve, or nothing where the cut has no spare material.
//     And adjustment clips (clip "adjustment", same cycle): older versions read a clip without a source, show the
//     pictures below plain, and the next save there turns the clip into an ordinary one: the look is lost.
constexpr int kFormatVersion = 10;

bool usesVersion10(const Timeline& t)
{
    for (const Track& track : t.video)
        for (const Clip& c : track.clips)
            if (c.isAdjustment() || (c.isTitle() && c.title.isCode()) || (c.transIn > 0 && c.transInStyle.isHit())
                || (c.transOut > 0 && c.transOutStyle.isHit()))
                return true;
    return false;
}

bool usesVersion9(const Timeline& t)
{
    for (const Track& track : t.video)
        for (const Clip& c : track.clips)
            if (GradeCurves::anyAnimated(c) || ColorSpace::needsFormatV9(c.inputColorSpace)) return true;
    return false;
}

bool usesVersion8(const Timeline& t)
{
    for (const Track& track : t.audio)
        if (!track.volumeAuto.isEmpty() || !track.panAuto.isEmpty()) return true;
    for (const Track& track : t.audio)
        for (const Clip& c : track.clips)
            if (!c.sourceChannels.isEmpty()) return true;
    return false;
}

// Tilted in depth anywhere (a static value or a keyframe off 0): the clip transform or a comp transform node
bool usesTilt(const Clip& c)
{
    const auto off = [](double v) { return std::abs(v) > 1e-9; };
    for (AnimParam p : {AnimParam::TiltX, AnimParam::TiltY}) {
        if (off(Keys::staticValue(c, p))) return true;
        for (const Keyframe& k : c.keys.value(p))
            if (off(k.value)) return true;
    }
    const auto tiltKey = [](const QString& key) {
        return key.endsWith(QLatin1String(".tilt_x")) || key.endsWith(QLatin1String(".tilt_y"));
    };
    if (const EffectInstance* comp = EffectRegistry::instance(c, Comp::kEffectId)) {
        for (auto it = comp->params.cbegin(); it != comp->params.cend(); ++it)
            if (tiltKey(it.key()) && off(it.value().toDouble())) return true;
    }
    for (auto it = c.keys.cbegin(); it != c.keys.cend(); ++it) {
        QString effect, key;
        if (!Keys::effectParamOf(it.key(), &effect, &key) || effect != QLatin1String(Comp::kEffectId) || !tiltKey(key))
            continue;
        for (const Keyframe& k : it.value())
            if (off(k.value)) return true;
    }
    return false;
}

bool usesVersion7(const Timeline& t)
{
    for (const Track& track : t.video)
        for (const Clip& c : track.clips)
            if (usesTilt(c)) return true;
    return false;
}

bool usesVersion6(const Timeline& t)
{
    // Push/whip, or a wipe/luma with an ease curve (0.15 plays it linear)
    const auto slide = [](const TransitionStyle& s) { return s.isSlide() || s.ease != MotionEase::Linear; };
    for (const Track& track : t.video)
        for (const Clip& c : track.clips) {
            for (int n = 5; n <= GradeWindows::kMax; ++n)
                if (GradeWindows::exists(c, n)) return true;
            if (c.pictureAspect > 0 || !c.keepRegion.isEmpty() || c.interpolate != FrameInterp::Repeat
                || slide(c.transInStyle) || slide(c.transOutStyle))
                return true;
            if (c.kind == ClipKind::Title && c.title.kind != TitleKind::Text) return true;
        }
    for (const SubtitleTrack& st : t.subtitles)
        if (!Captions::toJson(st.captions).isEmpty()) return true;
    return false;
}

// The version a file is written with: the newest one only when it uses what needs it
int writtenVersion(const ProjectData& d)
{
    if (usesVersion10(d.timeline)
        || std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return usesVersion10(s.timeline); }))
        return 10;
    if (usesVersion9(d.timeline)
        || std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return usesVersion9(s.timeline); })
        || std::any_of(d.stills.begin(), d.stills.end(), [](const GradeStill& s) { return GradeCurves::anyAnimated(s.grade); }))
        return 9;
    if (d.format.audioChannels != 2 || usesVersion8(d.timeline)
        || std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return usesVersion8(s.timeline); }))
        return 8;
    if (usesVersion7(d.timeline)
        || std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return usesVersion7(s.timeline); }))
        return 7;
    if (usesVersion6(d.timeline)
        || std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return usesVersion6(s.timeline); })
        // A recording's picture shape on the pool entry or watch folder (its new clips): 0.15 would drop it
        || std::any_of(d.media.begin(), d.media.end(), [](const MediaInfo& m) { return m.pictureAspect > 0; })
        || std::any_of(d.watchFolders.begin(), d.watchFolders.end(), [](const WatchFolder& w) { return w.pictureAspect > 0; }))
        return 6;
    const bool ownSize = std::any_of(d.sequences.begin(), d.sequences.end(), [](const Sequence& s) { return s.hasOwnSize(); });
    return ownSize ? 5 : 4;
}

// Migrations: kMigrations[i] turns the JSON of version i + 1 into version i + 2 before the reader sees it. A step
// converts what the reader of the new version no longer understands (renamed/restructured fields); a new version
// without anything to convert gets an empty step. The reader itself keeps reading old optional fields with defaults.
using Migration = void (*)(QJsonObject& root);
const std::array<Migration, kFormatVersion - 1> kMigrations = {
    [](QJsonObject&) {}, // 1 -> 2: nothing to convert (clips without "audioStream" use stream 0)
    [](QJsonObject&) {}, // 2 -> 3: crop values are converted while reading (convertCrop needs the media's shape)
    [](QJsonObject&) {}, // 3 -> 4: pixelate amounts are converted while reading (convertPixelate, keyframes too)
    [](QJsonObject&) {}, // 4 -> 5: nothing to convert (sequences without "width"/"height" use the project's)
    [](QJsonObject&) {}, // 5 -> 6: nothing to convert (windows 5 to 8 are new)
    [](QJsonObject&) {}, // 6 -> 7: nothing to convert (tilt in depth is new)
    [](QJsonObject&) {}, // 7 -> 8: nothing to convert (a stereo mix and clips with all channels are the defaults)
    [](QJsonObject&) {}, // 8 -> 9: nothing to convert (no "curveKeys" = static curves, no "inputColorSpace" = Auto)
    [](QJsonObject&) {}, // 9 -> 10: nothing to convert (code clips and hits are new)
};

// Format 4: pixelate windows have a finer scale (GradeWindows::pixelBlock: amount 100 = 1/50 of the picture height,
// before 1/10). Amounts of older files are multiplied by 5 (static value and keyframes; the default 50 becomes 250),
// so their blocks stay exactly as large. Windows with another fill keep their amount: switching such a window to
// pixelate later uses the new scale.
void convertPixelate(Clip& c)
{
    for (int n : GradeWindows::list(c))
        if (GradeWindows::fillAt(c, n, 0).fill == GradeWindows::Fill::Pixelate) {
            const double k = GradeWindows::kOldPixelateFactor;
            Keys::convert(c, GradeWindows::param(n, "amount"), [k](double v) { return std::clamp(v, 0.0, 100.0) * k; }, k);
        }
}

// Format 3: crop values are timeline pixels on the clip's picture fitted into the frame (ClipTransform). Up to format 2
// the engine measured them on the frame: without a transform from the frame's edges (letterbox bars included), with
// one as a share of the frame size laid onto the picture (x of the width, y of the height). For a picture shaped like
// the frame all three agree; other clips get values that crop as before (a linear crop animation that crossed the
// edge of a letterbox bar gets a keyframe there, ease curves change a little). Shape unknown (offline): left as it is
// and marked (Clip::cropOnFrame, saved), so that a later open or relink with the file there still converts it.

// Linear keyframe sections of `k` that cross one of the levels get a keyframe there (nearest frame), so that
// clamping the values afterwards keeps the course: before, values beyond the level simply had no effect
void addCrossings(KeyTrack& k, std::initializer_list<double> levels)
{
    KeyTrack out;
    for (int i = 0; i < k.size(); ++i) {
        out << k[i];
        if (i + 1 >= k.size() || k[i].ease != KeyEase::Linear || k[i + 1].ease != KeyEase::Linear) continue;
        const Keyframe& a = k[i];
        const Keyframe& b = k[i + 1];
        QVector<Keyframe> between;
        for (double level : levels) {
            if ((a.value - level) * (b.value - level) >= 0) continue; // not crossing (or touching at a key)
            const int f = int(std::lround(a.frame + (level - a.value) / (b.value - a.value) * (b.frame - a.frame)));
            if (f <= a.frame || f >= b.frame) continue;
            Keyframe x;
            x.frame = f;
            x.value = level;
            between << x;
        }
        std::sort(between.begin(), between.end(), [](const Keyframe& x, const Keyframe& y) { return x.frame < y.frame; });
        for (const Keyframe& x : between)
            if (out.last().frame < x.frame) out << x;
    }
    k = out;
}

void convertCrop(Clip& c, QSizeF frame)
{
    constexpr AnimParam crops[] = {AnimParam::CropLeft, AnimParam::CropRight, AnimParam::CropTop, AnimParam::CropBottom};
    if (c.kind != ClipKind::Media) return; // titles, compound and multicam clips fill the frame
    c.cropOnFrame = false;
    if (std::none_of(std::begin(crops), std::end(crops),
                     [&](AnimParam p) { return Keys::staticValue(c, p) != 0 || Keys::animated(c, p); }))
        return;
    const double aspect = MediaAspect::ofClip(c);
    if (aspect <= 0) { // offline: try again when the file is there
        c.cropOnFrame = true;
        return;
    }
    const QSizeF fit = MediaAspect::fit(aspect, frame);
    if (std::abs(fit.width() - frame.width()) < 0.01 && std::abs(fit.height() - frame.height()) < 0.01) return;
    const bool transformed = Keys::hasTransform(c); // decided the old way of measuring
    for (AnimParam p : crops) {
        const bool x = p == AnimParam::CropLeft || p == AnimParam::CropRight;
        const double frameLen = x ? frame.width() : frame.height(), pictureLen = x ? fit.width() : fit.height();
        if (transformed) {
            const double k = pictureLen / frameLen;
            Keys::convert(c, p, [k](double v) { return v * k; }, k);
        } else {
            const double bar = (frameLen - pictureLen) / 2;
            if (c.keys.contains(p)) addCrossings(c.keys[p], {bar, bar + pictureLen});
            Keys::convert(c, p, [=](double v) { return std::clamp(v - bar, 0.0, pictureLen); }, 1.0);
        }
    }
}

void migrate(QJsonObject& root)
{
    for (int v = std::max(1, root.value("version").toInt(1)); v < kFormatVersion; ++v) kMigrations[size_t(v - 1)](root);
    root["version"] = kFormatVersion;
}

QJsonObject transformToJson(const ClipTransform& t)
{
    QJsonObject o{
        {"zoomX", t.zoomX},         {"zoomY", t.zoomY},         {"posX", t.posX},
        {"posY", t.posY},           {"rotation", t.rotation},   {"cropLeft", t.cropLeft},
        {"cropRight", t.cropRight}, {"cropTop", t.cropTop},     {"cropBottom", t.cropBottom},
        {"opacity", t.opacity},     {"transformOn", t.transformOn}, {"cropOn", t.cropOn},
        {"compositeOn", t.compositeOn},
    };
    // Fill around the fitted picture (0.12): written only when not the default, older projects stay as they were
    const ClipTransform def;
    if (t.fill != def.fill)
        for (const FitFillInfo& f : kFitFills)
            if (f.fill == t.fill) o["fill"] = f.id;
    if (t.fillBlur != def.fillBlur) o["fillBlur"] = t.fillBlur;
    if (t.fillDim != def.fillDim) o["fillDim"] = t.fillDim;
    // Tilt in depth (0.20): likewise only when set (missing = flat)
    if (t.tiltX != def.tiltX) o["tiltX"] = t.tiltX;
    if (t.tiltY != def.tiltY) o["tiltY"] = t.tiltY;
    if (t.fov != def.fov) o["fov"] = t.fov;
    return o;
}

ClipTransform transformFromJson(const QJsonObject& o)
{
    ClipTransform t;
    t.zoomX = o.value("zoomX").toDouble(t.zoomX);
    t.zoomY = o.value("zoomY").toDouble(t.zoomY);
    t.posX = o.value("posX").toDouble(t.posX);
    t.posY = o.value("posY").toDouble(t.posY);
    t.rotation = o.value("rotation").toDouble(t.rotation);
    t.cropLeft = o.value("cropLeft").toDouble(t.cropLeft);
    t.cropRight = o.value("cropRight").toDouble(t.cropRight);
    t.cropTop = o.value("cropTop").toDouble(t.cropTop);
    t.cropBottom = o.value("cropBottom").toDouble(t.cropBottom);
    t.opacity = o.value("opacity").toDouble(t.opacity);
    t.transformOn = o.value("transformOn").toBool(t.transformOn);
    t.cropOn = o.value("cropOn").toBool(t.cropOn);
    t.compositeOn = o.value("compositeOn").toBool(t.compositeOn);
    for (const FitFillInfo& f : kFitFills) // unknown (newer) fills: none
        if (o.value("fill").toString() == QLatin1String(f.id)) t.fill = f.fill;
    t.fillBlur = o.value("fillBlur").toDouble(t.fillBlur);
    t.fillDim = o.value("fillDim").toDouble(t.fillDim);
    t.tiltX = o.value("tiltX").toDouble(t.tiltX);
    t.tiltY = o.value("tiltY").toDouble(t.tiltY);
    t.fov = o.value("fov").toDouble(t.fov);
    return t;
}

// Counter/progress fields only for those kinds (and only when not the default): text titles keep their old shape
void generatorToJson(QJsonObject& o, const TitleStyle& t)
{
    if (t.kind == TitleKind::Text) return;
    const TitleStyle d;
    for (const auto& k : kTitleKinds)
        if (k.kind == t.kind) o["kind"] = k.id;
    if (t.isCounter()) {
        o["countFrom"] = t.countFrom;
        o["countTo"] = t.countTo;
        if (t.decimals != d.decimals) o["decimals"] = t.decimals;
        if (!t.prefix.isEmpty()) o["prefix"] = t.prefix;
        if (!t.suffix.isEmpty()) o["suffix"] = t.suffix;
        if (t.grouping != d.grouping) o["grouping"] = t.grouping;
        o["numbers"] = numberStyleInfo(t.numbers).id;
        if (t.countEase != d.countEase) o["countEase"] = motionEaseInfo(t.countEase).id;
    } else if (t.isShape()) {
        // Shape (0.22): its own group; an older version reads the title as an empty text (it draws nothing)
        const ShapeStyle& sh = t.shape;
        const ShapeStyle sd;
        QJsonObject so{{"kind", Shapes::kindId(sh.kind)}, {"width", sh.width}, {"height", sh.height}};
        if (sh.rotation != sd.rotation) so["rotation"] = sh.rotation;
        if (sh.corner != sd.corner) so["corner"] = sh.corner;
        if (sh.points != sd.points) so["points"] = sh.points;
        if (sh.inner != sd.inner) so["inner"] = sh.inner;
        if (sh.fill != sd.fill) so["fill"] = Shapes::fillId(sh.fill);
        if (sh.amount != sd.amount) so["amount"] = sh.amount;
        if (sh.feather != sd.feather) so["feather"] = sh.feather;
        if (sh.spotlight != sd.spotlight) so["spotlight"] = sh.spotlight;
        if (sh.reveal != sd.reveal) so["reveal"] = sh.reveal;
        if (sh.followClip > 0 && sh.followNode > 0) {
            so["followClip"] = sh.followClip;
            so["followNode"] = sh.followNode;
        }
        o["shape"] = so;
    } else if (t.isDrawing()) {
        // Drawing (0.22): its strokes; an older version reads the title as an empty text (it draws nothing)
        QJsonObject dj = Drawing::toJson(t.drawing);
        if (t.shape.followClip > 0 && t.shape.followNode > 0) {
            dj["followClip"] = t.shape.followClip;
            dj["followNode"] = t.shape.followNode;
        }
        o["drawing"] = dj;
    } else if (t.isCode()) {
        QJsonObject co{{"source", t.code.source}};
        if (t.code.seed != d.code.seed) co["seed"] = t.code.seed;
        if (!t.code.values.isEmpty()) co["values"] = QJsonObject::fromVariantMap(t.code.values);
        QJsonObject images; // clipToJson adds the paths relative to the project
        for (auto it = t.code.images.cbegin(); it != t.code.images.cend(); ++it) images[it.key()] = QJsonObject{{"path", it.value()}};
        if (!images.isEmpty()) co["images"] = images;
        o["code"] = co;
    } else {
        o["span"] = t.span == ProgressSpan::Clip ? "clip" : "timeline";
        o["barTop"] = t.barTop;
        o["barThickness"] = t.barThickness;
        if (t.barMargin != d.barMargin) o["barMargin"] = t.barMargin;
        if (t.barRound != d.barRound) o["barRound"] = t.barRound;
    }
}

MotionEase easeFromJson(const QJsonValue& v, MotionEase def)
{
    for (const auto& e : kMotionEases)
        if (v.toString() == QLatin1String(e.id)) return e.ease;
    return def;
}

QJsonObject titleToJson(const TitleStyle& t)
{
    QJsonObject o{
        {"text", t.text},     {"font", t.font},       {"size", t.size},
        {"color", t.color.name(QColor::HexArgb)},     {"bold", t.bold},
        {"italic", t.italic}, {"align", t.align},     {"posX", t.posX},
        {"posY", t.posY},     {"outlineOn", t.outlineOn},
        {"outlineColor", t.outlineColor.name(QColor::HexArgb)}, {"outlineWidth", t.outlineWidth},
        {"boxOn", t.boxOn},   {"boxColor", t.boxColor.name(QColor::HexArgb)}, {"boxPad", t.boxPad},
    };
    generatorToJson(o, t);
    // Brand kit references (0.18, only when set; older versions ignore them and keep the stored values)
    if (t.colorRef) o["colorRef"] = t.colorRef;
    if (t.outlineRef) o["outlineRef"] = t.outlineRef;
    if (t.boxRef) o["boxRef"] = t.boxRef;
    if (t.fontRef) o["fontRef"] = t.fontRef;
    // Fill, edge, shadow, glow (0.19, only when set; older versions draw the title plain)
    TitleLookJson::write(o, t.look);
    // Entry/exit animation (0.19, only when set; older versions show the title still)
    const TitleStyle d;
    for (const auto& a : kTitleAnims) {
        if (t.enter != TitleAnim::None && a.anim == t.enter) o["enter"] = a.id;
        if (t.exit != TitleAnim::None && a.anim == t.exit) o["exit"] = a.id;
    }
    if (t.enter != TitleAnim::None && t.enterLen != d.enterLen) o["enterLen"] = t.enterLen;
    if (t.exit != TitleAnim::None && t.exitLen != d.exitLen) o["exitLen"] = t.exitLen;
    // Typewriter speed and cursor (only with a typewriter animation and when not the default)
    if (t.enter == TitleAnim::Type || t.exit == TitleAnim::Type) {
        if (t.typeSpeed != d.typeSpeed) o["typeSpeed"] = t.typeSpeed;
        if (t.typeCursor != d.typeCursor) o["typeCursor"] = t.typeCursor;
    }
    // Scrolling text (0.27, only when set; older versions show the text still)
    for (const auto& sc : kTitleScrolls)
        if (t.scroll != TitleScroll::None && sc.scroll == t.scroll) o["scroll"] = sc.id;
    if (t.scroll != TitleScroll::None && t.scrollHold) o["scrollHold"] = true;
    return o;
}

TitleStyle titleFromJson(const QJsonObject& o)
{
    TitleStyle t;
    auto color = [&](const char* key, const QColor& def) {
        const QColor c(o.value(key).toString());
        return c.isValid() ? c : def;
    };
    t.text = o.value("text").toString(t.text);
    t.font = o.value("font").toString(t.font);
    t.size = o.value("size").toDouble(t.size);
    t.color = color("color", t.color);
    t.bold = o.value("bold").toBool(t.bold);
    t.italic = o.value("italic").toBool(t.italic);
    t.align = std::clamp(o.value("align").toInt(t.align), 0, 2);
    t.posX = o.value("posX").toDouble(t.posX);
    t.posY = o.value("posY").toDouble(t.posY);
    t.outlineOn = o.value("outlineOn").toBool(t.outlineOn);
    t.outlineColor = color("outlineColor", t.outlineColor);
    t.outlineWidth = o.value("outlineWidth").toDouble(t.outlineWidth);
    t.boxOn = o.value("boxOn").toBool(t.boxOn);
    t.boxColor = color("boxColor", t.boxColor);
    t.boxPad = o.value("boxPad").toDouble(t.boxPad);
    for (const auto& k : kTitleKinds) // unknown (newer) kinds: text
        if (o.value("kind").toString() == QLatin1String(k.id)) t.kind = k.kind;
    t.countFrom = o.value("countFrom").toDouble(t.countFrom);
    t.countTo = o.value("countTo").toDouble(t.countTo);
    t.decimals = std::clamp(o.value("decimals").toInt(t.decimals), 0, 6);
    t.prefix = o.value("prefix").toString();
    t.suffix = o.value("suffix").toString();
    t.grouping = o.value("grouping").toBool(t.grouping);
    for (const auto& n : kNumberStyles)
        if (o.value("numbers").toString() == QLatin1String(n.id)) t.numbers = n.style;
    t.countEase = easeFromJson(o.value("countEase"), t.countEase);
    if (o.value("span").toString() == "clip") t.span = ProgressSpan::Clip;
    t.barTop = o.value("barTop").toBool(t.barTop);
    t.barThickness = std::clamp(o.value("barThickness").toDouble(t.barThickness), 1.0, 10000.0);
    t.barMargin = std::clamp(o.value("barMargin").toDouble(t.barMargin), 0.0, 10000.0);
    t.barRound = o.value("barRound").toBool(t.barRound);
    if (const QJsonObject so = o.value("shape").toObject(); !so.isEmpty()) {
        ShapeStyle& sh = t.shape;
        Shapes::kindFromId(so.value("kind").toString(), &sh.kind); // unknown (newer) kind: ellipse
        sh.width = std::clamp(so.value("width").toDouble(sh.width), 0.0, 1e6);
        sh.height = std::clamp(so.value("height").toDouble(sh.height), 0.0, 1e6);
        sh.rotation = so.value("rotation").toDouble(sh.rotation);
        sh.corner = std::clamp(so.value("corner").toDouble(sh.corner), 0.0, 1e6);
        sh.points = std::clamp(so.value("points").toInt(sh.points), 3, 32);
        sh.inner = std::clamp(so.value("inner").toDouble(sh.inner), 0.05, 1.0);
        Shapes::fillFromId(so.value("fill").toString(), &sh.fill); // unknown (newer) fill: colour
        sh.amount = std::clamp(so.value("amount").toDouble(sh.amount), 0.0, 100.0);
        sh.feather = std::clamp(so.value("feather").toDouble(sh.feather), 0.0, 1e4);
        sh.spotlight = std::clamp(so.value("spotlight").toDouble(sh.spotlight), 0.0, 100.0);
        sh.reveal = std::clamp(so.value("reveal").toDouble(sh.reveal), 0.0, 100.0);
        sh.followClip = std::max(0, so.value("followClip").toInt());
        sh.followNode = std::max(0, so.value("followNode").toInt());
    }
    if (const QJsonObject dj = o.value("drawing").toObject(); t.isDrawing() && !dj.isEmpty()) {
        t.drawing = Drawing::fromJson(dj);
        t.shape.followClip = std::max(0, dj.value("followClip").toInt());
        t.shape.followNode = std::max(0, dj.value("followNode").toInt());
    }
    if (const QJsonObject co = o.value("code").toObject(); t.isCode() && !co.isEmpty()) {
        t.code.source = co.value("source").toString();
        t.code.seed = co.value("seed").toInt(t.code.seed);
        const QJsonObject values = co.value("values").toObject();
        for (auto it = values.begin(); it != values.end(); ++it) // numbers, texts and switches only
            if (it.value().isDouble() || it.value().isString() || it.value().isBool()) t.code.values[it.key()] = it.value().toVariant();
        const QJsonObject images = co.value("images").toObject();
        for (auto it = images.begin(); it != images.end(); ++it) t.code.images[it.key()] = it.value().toObject().value("path").toString();
    }
    t.colorRef = std::clamp(o.value("colorRef").toInt(), 0, BrandKit::kMaxColors);
    t.outlineRef = std::clamp(o.value("outlineRef").toInt(), 0, BrandKit::kMaxColors);
    t.boxRef = std::clamp(o.value("boxRef").toInt(), 0, BrandKit::kMaxColors);
    t.fontRef = std::clamp(o.value("fontRef").toInt(), 0, BrandKit::kMaxFonts);
    TitleLookJson::read(o, t.look, true);
    for (const auto& a : kTitleAnims) { // unknown (newer) animations: none
        if (o.value("enter").toString() == QLatin1String(a.id)) t.enter = a.anim;
        if (o.value("exit").toString() == QLatin1String(a.id)) t.exit = a.anim;
    }
    t.enterLen = std::clamp(o.value("enterLen").toDouble(t.enterLen), 0.01, 3.0); // the range of op and Inspector
    t.exitLen = std::clamp(o.value("exitLen").toDouble(t.exitLen), 0.01, 3.0);
    t.typeSpeed = std::clamp(o.value("typeSpeed").toDouble(t.typeSpeed), 0.0, 1000.0); // 0 = over the length
    t.typeCursor = o.value("typeCursor").toBool(t.typeCursor);
    for (const auto& sc : kTitleScrolls) // unknown (newer) kinds of motion: still
        if (o.value("scroll").toString() == QLatin1String(sc.id)) t.scroll = sc.scroll;
    t.scrollHold = t.scroll != TitleScroll::None && o.value("scrollHold").toBool();
    return t;
}

QJsonObject subtitleStyleOverrideToJson(const SubtitleStyleOverride& ov)
{
    QJsonObject o;
    if (ov.font) o["font"] = *ov.font;
    if (ov.size) o["size"] = *ov.size;
    if (ov.color) o["color"] = ov.color->name(QColor::HexArgb);
    if (ov.bold) o["bold"] = *ov.bold;
    if (ov.italic) o["italic"] = *ov.italic;
    if (ov.align) o["align"] = *ov.align;
    if (ov.posX) o["posX"] = *ov.posX;
    if (ov.posY) o["posY"] = *ov.posY;
    if (ov.outlineOn) o["outlineOn"] = *ov.outlineOn;
    if (ov.outlineColor) o["outlineColor"] = ov.outlineColor->name(QColor::HexArgb);
    if (ov.outlineWidth) o["outlineWidth"] = *ov.outlineWidth;
    if (ov.boxOn) o["boxOn"] = *ov.boxOn;
    if (ov.boxColor) o["boxColor"] = ov.boxColor->name(QColor::HexArgb);
    if (ov.boxPad) o["boxPad"] = *ov.boxPad;
    return o;
}

std::optional<SubtitleStyleOverride> subtitleStyleOverrideFromJson(const QJsonObject& o)
{
    if (o.isEmpty()) return std::nullopt;
    SubtitleStyleOverride ov;
    auto optNum = [&](const char* key, double lo, double hi, std::optional<double>& dst) {
        if (!o.contains(key)) return;
        const double v = o.value(key).toDouble(std::numeric_limits<double>::quiet_NaN());
        if (std::isfinite(v)) dst = std::clamp(v, lo, hi);
    };
    auto optColor = [&](const char* key, std::optional<QColor>& dst) {
        if (!o.contains(key)) return;
        const QColor c(o.value(key).toString());
        if (c.isValid()) dst = c;
    };
    if (o.contains("font") && o.value("font").isString()) ov.font = o.value("font").toString();
    optNum("size", 1.0, 1000.0, ov.size);
    optColor("color", ov.color);
    if (o.contains("bold") && o.value("bold").isBool()) ov.bold = o.value("bold").toBool();
    if (o.contains("italic") && o.value("italic").isBool()) ov.italic = o.value("italic").toBool();
    if (o.contains("align")) ov.align = std::clamp(intOf(o.value("align"), 1), 0, 2);
    optNum("posX", -10000.0, 10000.0, ov.posX);
    optNum("posY", -10000.0, 10000.0, ov.posY);
    if (o.contains("outlineOn") && o.value("outlineOn").isBool()) ov.outlineOn = o.value("outlineOn").toBool();
    optColor("outlineColor", ov.outlineColor);
    optNum("outlineWidth", 0.0, 200.0, ov.outlineWidth);
    if (o.contains("boxOn") && o.value("boxOn").isBool()) ov.boxOn = o.value("boxOn").toBool();
    optColor("boxColor", ov.boxColor);
    optNum("boxPad", 0.0, 500.0, ov.boxPad);
    return ov.isEmpty() ? std::nullopt : std::optional<SubtitleStyleOverride>(ov);
}

// Gradient image: absolute, own files additionally relative to the project file (like LUTs)
QJsonObject transitionStyleToJson(const TransitionStyle& s, const QDir& projectDir)
{
    static const char* aligns[] = {"center", "start", "end"};
    QJsonObject o{{"type", transitionTypeInfo(s.type).id}, {"align", aligns[int(s.align)]}};
    const TransitionStyle d;
    if (s.color != d.color) o["color"] = s.color.name(QColor::HexRgb);
    if (s.softness != d.softness) o["softness"] = s.softness;
    if (s.border != d.border) o["border"] = s.border;
    if (s.borderColor != d.borderColor) o["borderColor"] = s.borderColor.name(QColor::HexRgb);
    if (s.audio != d.audio) o["audioCurve"] = audioCurveInfo(s.audio).id;
    if (!s.luma.isEmpty()) {
        o["luma"] = s.luma;
        if (!EffectFolders::isBuiltin(s.luma)) o["lumaRel"] = relativePath(projectDir, s.luma);
    }
    if (s.invert) o["invert"] = true;
    if (s.ease != d.ease) o["ease"] = motionEaseInfo(s.ease).id;
    if (s.blur != d.blur) o["blur"] = s.blur;
    return o;
}

struct ReadPaths {
    QDir dir;
    bool preferBundled;
    QString file(const QString& path, const QString& rel) const
    {
        return preferBundled ? PathKey::bundledFile(dir, rel, path) : path;
    }
};

void resolvePicture(QString& path, const QString& rel, const ReadPaths& paths)
{
    if (path.isEmpty()) return;
    path = paths.file(path, rel);
    if (QFileInfo::exists(path)) return;
    const QString candidate = rel.isEmpty() ? QString() : QDir::cleanPath(paths.dir.absoluteFilePath(rel));
    if (!candidate.isEmpty() && QFileInfo::exists(candidate)) path = candidate;
    else stillMissing(path, candidate);
}

// The picture files of a title: its texture and what a code clip draws
void resolveTexture(TitleStyle& style, const QJsonObject& json, const ReadPaths& paths)
{
    resolvePicture(style.look.texture, json.value("texture").toObject().value("rel").toString(), paths);
    const QJsonObject images = json.value("code").toObject().value("images").toObject();
    for (auto it = style.code.images.begin(); it != style.code.images.end(); ++it)
        resolvePicture(it.value(), images.value(it.key()).toObject().value("rel").toString(), paths);
}

TransitionStyle transitionStyleFromJson(const QJsonObject& o, const ReadPaths& paths)
{
    TransitionStyle s;
    auto color = [&](const char* key, const QColor& def) {
        const QColor c(o.value(key).toString());
        return c.isValid() ? c : def;
    };
    const QString type = o.value("type").toString();
    for (const auto& i : kTransitionTypes)
        if (type == i.id) s.type = i.type;
    s.color = color("color", s.color);
    // older files: fade through black/white as separate styles
    if (type == "dip_black" || type == "dip_white") {
        s.type = TransitionType::DipToColor;
        s.color = type == "dip_black" ? Qt::black : Qt::white;
    }
    const QString align = o.value("align").toString();
    if (align == "start") s.align = TransitionAlign::Start;
    else if (align == "end") s.align = TransitionAlign::End;
    s.softness = std::clamp(o.value("softness").toDouble(s.softness), 0.0, 100.0);
    s.border = std::max(0.0, o.value("border").toDouble(s.border));
    s.borderColor = color("borderColor", s.borderColor);
    const QString curve = o.value("audioCurve").toString();
    for (const auto& i : kAudioCurves)
        if (curve == i.id) s.audio = i.curve;
    s.luma = paths.file(o.value("luma").toString(), o.value("lumaRel").toString());
    s.invert = o.value("invert").toBool();
    s.ease = easeFromJson(o.value("ease"), s.ease);
    s.blur = std::clamp(o.value("blur").toDouble(s.blur), 0.0, 100.0);
    // Image missing: relative to the project file, then look for a file of the same name in the own Transitions folder
    if (!s.luma.isEmpty() && !EffectFolders::isBuiltin(s.luma) && !QFileInfo::exists(s.luma)) {
        const QString rel = o.value("lumaRel").toString();
        const QString candidate = rel.isEmpty() ? QString() : QDir::cleanPath(paths.dir.absoluteFilePath(rel));
        if (!candidate.isEmpty() && QFileInfo::exists(candidate)) s.luma = candidate;
        else if (const QString found =
                     EffectFolders::findUserTransition(QString(s.luma).replace('\\', '/').section('/', -1));
                 !found.isEmpty())
            s.luma = found;
        else stillMissing(s.luma, candidate);
    }
    return s;
}

// Keyframes: {"zoomX": [[source frame, value], [frame, value, "easeIn"], ...], ...}; interpolation only if not linear.
// Bezier: [frame, value, "bezier", in dt, in dv, out dt, out dv] (older versions read that as linear)
// On an accent (Keyframe::accent): then "accent" and its base (left out when unknown), the interpolation always third. Older
// versions ignore it (and leave it out when saving). A file without it, also one of an older version with accents in
// it: every keyframe counts as set by hand.
const QLatin1String kAccentMark("accent");
const char* const kEaseIds[] = {"linear", "easeIn", "easeOut", "easeInOut", "bezier"}; // Index = KeyEase

QJsonObject keysToJson(const Clip& c)
{
    QJsonObject o;
    for (auto it = c.keys.cbegin(); it != c.keys.cend(); ++it) {
        if (it->isEmpty()) continue;
        QJsonArray list;
        for (const Keyframe& k : *it) {
            QJsonArray e{k.frame, k.value};
            if (k.ease != KeyEase::Linear || k.accent) e << kEaseIds[int(k.ease)];
            if (k.ease == KeyEase::Bezier) e << k.inDt << k.inDv << k.outDt << k.outDv;
            if (k.accent) e << kAccentMark;
            if (k.accent && k.base) e << *k.base;
            list << e;
        }
        o[Keys::info(it.key()).id] = list;
    }
    return o;
}

void keysFromJson(Clip& c, const QJsonObject& o)
{
    for (auto it = o.begin(); it != o.end(); ++it) {
        AnimParam p;
        if (!Keys::fromId(it.key(), &p)) continue; // unknown (newer version) -> ignore
        KeyTrack track;
        for (const QJsonValue& v : it.value().toArray()) {
            const QJsonArray e = v.toArray();
            if (e.size() < 2) continue;
            Keyframe k{intOf(e.at(0)), e.at(1).toDouble(), KeyEase::Linear};
            const QString ease = e.at(2).toString();
            for (int i = 0; i < 5; ++i)
                if (ease == QLatin1String(kEaseIds[i])) k.ease = KeyEase(i);
            if (k.ease == KeyEase::Bezier) {
                k.inDt = std::min(0.0, e.at(3).toDouble());
                k.inDv = e.at(4).toDouble();
                k.outDt = std::max(0.0, e.at(5).toDouble());
                k.outDv = e.at(6).toDouble();
            }
            const int mark = k.ease == KeyEase::Bezier ? 7 : 3;
            k.accent = e.at(mark).toString() == kAccentMark;
            if (k.accent && e.at(mark + 1).isDouble()) k.base = e.at(mark + 1).toDouble();
            track << k;
        }
        std::sort(track.begin(), track.end(), [](const Keyframe& a, const Keyframe& b) { return a.frame < b.frame; });
        if (!track.isEmpty()) c.keys.insert(p, track);
    }
}

// Curve keyframes: {"curveY": [[source frame, "0,0 0.5,0.7 1,1"], [frame, "", "easeInOut"]], ...}; ease omitted when linear
QJsonObject curveKeysToJson(const Clip& c)
{
    QJsonObject o;
    for (auto it = c.curveKeys.cbegin(); it != c.curveKeys.cend(); ++it) {
        if (it->isEmpty()) continue;
        QJsonArray list;
        for (const CurveKeyframe& k : *it) {
            QJsonArray e{k.frame, k.value};
            if (k.ease != KeyEase::Linear && k.ease != KeyEase::Bezier) e << kEaseIds[int(k.ease)];
            list << e;
        }
        o[it.key()] = list;
    }
    return o;
}

void curveKeysFromJson(Clip& c, const QJsonObject& o)
{
    for (auto it = o.begin(); it != o.end(); ++it) {
        GradeCurves::Kind kind;
        if (!GradeCurves::fromKey(it.key(), &kind)) continue; // unknown (newer version) -> ignore
        CurveKeyTrack track;
        for (const QJsonValue& v : it.value().toArray()) {
            const QJsonArray e = v.toArray();
            if (e.size() < 2) continue;
            const GradeCurves::Points pts = GradeCurves::parse(e.at(1).toString());
            const QString text = GradeCurves::isIdentity(pts, kind) ? QString() : GradeCurves::format(pts);
            CurveKeyframe k{intOf(e.at(0)), text, KeyEase::Linear};
            const QString ease = e.at(2).toString();
            for (int i = 0; i < 4; ++i) // Bezier -> Linear
                if (ease == QLatin1String(kEaseIds[i])) k.ease = KeyEase(i);
            track << k;
        }
        std::sort(track.begin(), track.end(),
                  [](const CurveKeyframe& a, const CurveKeyframe& b) { return a.frame < b.frame; });
        if (!track.isEmpty()) c.curveKeys.insert(it.key(), track);
    }
}

// Path parameter of an effect (e.g. LUT of the Color page) relative to the project file
QJsonObject pathParamsRelative(const EffectInstance& e, const QDir& projectDir)
{
    QJsonObject rel;
    // Compositing graph: the files of its nodes (Comp::fileKeys: media, LUT, texture) by their full key "n<id>.<key>"
    if (e.effectId == QLatin1String(Comp::kEffectId)) {
        EffectInstance copy = e; // forEachFile may change values; this only reads them
        Comp::forEachFile(copy, [&](const QString& key, QString& path) {
            if (!EffectFolders::isBuiltin(path)) rel[key] = relativePath(projectDir, path);
        });
        return rel;
    }
    if (const EffectDescriptor* d = EffectRegistry::find(e.effectId))
        for (const EffectParam& p : d->params) {
            const QString path = e.params.value(p.key).toString();
            if (p.type == EffectParam::Path && !path.isEmpty() && !EffectFolders::isBuiltin(path))
                rel[p.key] = relativePath(projectDir, path);
        }
    return rel;
}

// As with media: absolute path missing -> try relative to the project file (folder moved), for LUTs then
// a file of the same name in the own LUTs folder (project from another machine, e.g. Linux <-> Windows)
void resolvePathParams(EffectInstance& e, const QJsonObject& rel, const ReadPaths& paths)
{
    if (e.effectId == QLatin1String(Comp::kEffectId)) {
        Comp::forEachFile(e, [&](const QString& key, QString& path) {
            if (EffectFolders::isBuiltin(path)) return;
            path = paths.file(path, rel.value(key).toString());
            if (QFileInfo::exists(path)) return;
            if (const QString r = rel.value(key).toString(); !r.isEmpty()) {
                const QString candidate = QDir::cleanPath(paths.dir.absoluteFilePath(r));
                if (QFileInfo::exists(candidate)) {
                    path = candidate;
                    return;
                }
                stillMissing(path, candidate);
            }
            if (EffectFolders::isLutFile(path)) // a grade node's LUT, as with the grade effect
                if (const QString found = EffectFolders::findUserLut(QString(path).replace('\\', '/').section('/', -1));
                    !found.isEmpty())
                    path = found;
        });
        return;
    }
    const EffectDescriptor* d = EffectRegistry::find(e.effectId);
    if (!d) return;
    for (const EffectParam& p : d->params) {
        const QString abs = e.params.value(p.key).toString();
        if (p.type != EffectParam::Path || abs.isEmpty() || EffectFolders::isBuiltin(abs)) continue;
        const QString bundled = paths.file(abs, rel.value(p.key).toString());
        if (bundled != abs) {
            e.params[p.key] = bundled;
            continue;
        }
        if (QFileInfo::exists(abs)) continue;
        if (rel.contains(p.key)) {
            const QString candidate = QDir::cleanPath(paths.dir.absoluteFilePath(rel.value(p.key).toString()));
            if (QFileInfo::exists(candidate)) {
                e.params[p.key] = candidate;
                continue;
            }
            stillMissing(abs, candidate);
        }
        if (EffectFolders::isLutFile(abs)) // file name also from Windows paths ("C:\...\look.cube")
            if (const QString found = EffectFolders::findUserLut(QString(abs).replace('\\', '/').section('/', -1));
                !found.isEmpty())
                e.params[p.key] = found;
    }
}

// JSON has no colors: bring values back to the registry's type (color as QColor, checkbox as bool), otherwise a
// loaded clip would count as changed (undo, render cache). Unknown effects stay as read.
void normalizeParams(EffectInstance& e)
{
    // Compositing graph: back into its own storage form (JSON makes every number a double or a long)
    if (e.effectId == QLatin1String(Comp::kEffectId)) {
        if (CompGraph g; Comp::graphOf(e, &g)) Comp::setGraph(e, g);
        return;
    }
    const EffectDescriptor* d = EffectRegistry::find(e.effectId);
    if (!d) return;
    for (const EffectParam& p : d->params) {
        auto it = e.params.find(p.key);
        if (it == e.params.end()) continue;
        switch (p.type) {
        case EffectParam::Color: *it = QColor(it->toString()); break;
        case EffectParam::Bool: *it = it->toBool(); break;
        case EffectParam::Double: *it = it->toDouble(); break;
        case EffectParam::Choice:
        case EffectParam::Path:
        case EffectParam::Text: *it = it->toString(); break;
        }
    }
}

// Placeholder of a template clip (0.18): only values other than the default; older versions ignore "slot"
QJsonObject writeSlot(const ClipSlot& s)
{
    const ClipSlot def;
    QJsonObject o{{"id", s.id}};
    if (!s.label.isEmpty()) o["label"] = s.label;
    if (s.kind != def.kind) o["kind"] = kSlotKindIds[int(s.kind)];
    if (s.length != def.length) o["length"] = kSlotLengthIds[int(s.length)];
    if (s.minLen > 0) o["minLen"] = s.minLen;
    if (s.maxLen > 0) o["maxLen"] = s.maxLen;
    if (s.fit != def.fit) o["fit"] = kSlotFitIds[int(s.fit)];
    if (s.reframe != def.reframe) o["reframe"] = s.reframe;
    if (s.maxChars > 0) o["maxChars"] = s.maxChars;
    if (s.shrink != def.shrink) o["shrink"] = s.shrink;
    if (s.fitMusic != def.fitMusic) o["fitMusic"] = s.fitMusic;
    if (s.snapCuts != def.snapCuts) o["snapCuts"] = s.snapCuts;
    if (!s.hint.isEmpty()) o["hint"] = s.hint;
    if (s.nominalLen > 0) o["nominalLen"] = s.nominalLen;
    if (s.ownSpeed > 0) o["ownSpeed"] = s.ownSpeed;
    return o;
}

ClipSlot readSlot(const QJsonObject& o)
{
    ClipSlot s;
    s.id = o.value("id").toString().trimmed();
    if (s.id.isEmpty()) return {};
    s.label = o.value("label").toString();
    slotEnumFromId(kSlotKindIds, o.value("kind").toString(), &s.kind); // unknown (newer) kind: clip
    slotEnumFromId(kSlotLengthIds, o.value("length").toString(), &s.length);
    slotEnumFromId(kSlotFitIds, o.value("fit").toString(), &s.fit);
    s.minLen = std::max(0, intOf(o.value("minLen")));
    s.maxLen = std::max(0, intOf(o.value("maxLen")));
    if (s.maxLen > 0 && s.minLen > s.maxLen) std::swap(s.minLen, s.maxLen);
    s.reframe = o.value("reframe").toBool(true);
    s.maxChars = std::max(0, intOf(o.value("maxChars")));
    s.shrink = o.value("shrink").toBool(true);
    s.fitMusic = o.value("fitMusic").toBool(true);
    s.snapCuts = o.value("snapCuts").toBool(false);
    s.hint = o.value("hint").toString();
    s.nominalLen = std::max(0, intOf(o.value("nominalLen")));
    if (const double v = o.value("ownSpeed").toDouble(0); v > 0)
        s.ownSpeed = std::clamp(v, Retime::kMinSpeed, Retime::kMaxSpeed);
    return s;
}

// Clips refer to the media list by index -> path appears only once in the file
QJsonObject clipToJson(const Clip& c, int mediaIndex, const QDir& projectDir)
{
    QJsonObject o{{"id", c.id}, {"start", c.start}, {"in", c.in}, {"out", c.out}};
    if (c.isTitle()) { // titles have no media reference (a texture picture is a path of its own)
        QJsonObject title = titleToJson(c.title);
        if (!c.title.look.texture.isEmpty()) {
            QJsonObject tex = title.value("texture").toObject();
            tex["rel"] = relativePath(projectDir, c.title.look.texture);
            title["texture"] = tex;
        }
        if (!c.title.code.images.isEmpty() && c.title.isCode()) {
            QJsonObject code = title.value("code").toObject(), images = code.value("images").toObject();
            for (auto it = c.title.code.images.cbegin(); it != c.title.code.images.cend(); ++it)
                images[it.key()] = QJsonObject{{"path", it.value()}, {"rel", relativePath(projectDir, it.value())}};
            code["images"] = images;
            title["code"] = code;
        }
        o["title"] = title;
    }
    else if (c.isAdjustment()) o["adjustment"] = true; // adjustment clip: no media
    else if (c.isCompound()) o["sequence"] = c.sequenceId; // compound clip: reference to the sequence
    else if (c.isMulticam()) { // multicam segment: sequence + angle shown
        o["multicam"] = c.sequenceId;
        if (c.angle != 0) o["angle"] = c.angle;
    } else o["media"] = mediaIndex;
    if (c.linkId) o["link"] = c.linkId;
    if (c.groupId) o["group"] = c.groupId; // clip group (0.27, optional): older versions drop the grouping only
    if (c.volumeDb != 0.0) o["volumeDb"] = c.volumeDb;
    if (c.pan != 0.0) o["pan"] = c.pan;
    if (c.audioStream != 0) o["audioStream"] = c.audioStream;
    if (!c.sourceChannels.isEmpty()) {
        QJsonArray channels;
        for (int ch : c.sourceChannels) channels << ch;
        o["channels"] = channels;
    }
    if (c.subframe != 0) o["subframe"] = c.subframe;
    if (c.cropOnFrame) o["cropOnFrame"] = true; // optional: crop not converted to format 3 yet (convertCrop)
    if (!c.enabled) o["enabled"] = false;
    if (c.transIn > 0) o["transIn"] = c.transIn; // transitions (frames); missing = none
    if (c.transOut > 0) o["transOut"] = c.transOut;
    if (c.transInAlone) o["transInAlone"] = true;
    if (c.transOutAlone) o["transOutAlone"] = true;
    if (c.transIn > 0 && c.transInStyle != TransitionStyle{})
        o["transInStyle"] = transitionStyleToJson(c.transInStyle, projectDir);
    if (c.transOut > 0 && c.transOutStyle != TransitionStyle{})
        o["transOutStyle"] = transitionStyleToJson(c.transOutStyle, projectDir);
    if (c.fadeIn > 0) o["fadeIn"] = c.fadeIn; // fade handles (frames)
    if (c.fadeOut > 0) o["fadeOut"] = c.fadeOut;
    if (c.speed != 1.0) o["speed"] = c.speed;
    if (c.reverse) o["reverse"] = true;
    if (c.freeze) o["freeze"] = true;
    if (c.freeze && c.freezeFrame >= 0) o["freezeFrame"] = c.freezeFrame;
    if (!c.keepPitch) o["keepPitch"] = false;
    if (c.interpolate != FrameInterp::Repeat) o["interpolate"] = QString(frameInterpId(c.interpolate));
    if (!c.ramp.isEmpty()) { // Speed Ramp: [{source, speed, smooth}]
        QJsonArray ramp;
        for (const SpeedPoint& p : c.ramp) {
            QJsonObject j{{"source", p.source}, {"speed", p.speed}};
            if (p.smooth > 0) j["smooth"] = p.smooth;
            ramp.append(j);
        }
        o["ramp"] = ramp;
    }
    if (c.renderCache) o["renderCache"] = true;
    if (c.pictureAspect > 0) o["pictureAspect"] = c.pictureAspect; // optional: a stretched recording shown at its shape
    if (c.inputColorSpace != InputColorSpace::Auto)
        o["inputColorSpace"] = QString::fromLatin1(ColorSpace::id(c.inputColorSpace));
    if (c.inputColorSpace == InputColorSpace::Unchanged)
        o["hdrToSdr"] = false; // kept so 0.28 still reads Unchanged as hdrToSdr off
    if (!c.keepRegion.isEmpty()) o["keepRegion"] = c.keepRegion; // optional: a kept region above a reframed clip
    if (c.transform != ClipTransform{}) o["transform"] = transformToJson(c.transform); // any value or switch changed
    if (!c.effects.isEmpty()) {
        QJsonArray fx;
        for (const EffectInstance& e : c.effects) {
            QJsonObject eo{{"id", e.effectId}, {"enabled", e.enabled}, {"params", QJsonObject::fromVariantMap(e.params)}};
            // File paths (LUT) additionally relative to the project file, like media
            const QJsonObject rel = pathParamsRelative(e, projectDir);
            if (!rel.isEmpty()) eo["relPaths"] = rel;
            fx << eo;
        }
        o["effects"] = fx;
    }
    if (const QJsonObject k = keysToJson(c); !k.isEmpty()) o["keys"] = k;
    if (const QJsonObject ck = curveKeysToJson(c); !ck.isEmpty()) o["curveKeys"] = ck;
    if (c.slot.isSet()) o["slot"] = writeSlot(c.slot); // optional: a template's placeholder
    return o;
}

Clip clipFromJson(const QJsonObject& o, const QVector<MediaInfo>& media, const ReadPaths& paths)
{
    Clip c;
    c.id = intOf(o.value("id"));
    if (o.contains("title")) {
        c.kind = ClipKind::Title;
        c.title = titleFromJson(o.value("title").toObject());
        resolveTexture(c.title, o.value("title").toObject(), paths);
    } else if (o.value("adjustment").toBool()) {
        c.kind = ClipKind::Adjustment;
    } else if (o.contains("sequence")) {
        c.kind = ClipKind::Compound;
        c.sequenceId = intOf(o.value("sequence"));
    } else if (o.contains("multicam")) {
        c.kind = ClipKind::Multicam;
        c.sequenceId = intOf(o.value("multicam"));
        c.angle = std::max(0, o.value("angle").toInt());
    }
    const MediaInfo* source = nullptr;
    if (c.kind == ClipKind::Media) {
        const int index = intOf(o.value("media"), -1);
        if (index >= 0 && index < media.size()) source = &media[index];
        else repaired(T("Clip %1 verweist auf Medium %2, das es im Projekt nicht gibt: er hat keine Quelle (schwarz und "
                        "stumm)").arg(c.id).arg(index));
        if (source) c.mediaPath = source->path;
    }
    c.start = intOf(o.value("start"));
    if (c.start < 0) repaired(T("Clip %1 begann vor dem Anfang (%2): auf 0 gesetzt").arg(c.id).arg(c.start));
    c.start = std::max(0, c.start);
    c.in = intOf(o.value("in"));
    // File edited by hand: at least 1 frame long, at most 2^29 (in -2^30 and out 2^30 made length() and end() overflow)
    const int out = intOf(o.value("out"));
    c.out = std::clamp(out, c.in, c.in + (1 << 29) - 1);
    if (out < c.in) repaired(T("Clip %1 endete vor seinem Anfang in der Quelle (in %2, out %3): 1 Bild lang").arg(c.id).arg(c.in).arg(out));
    c.linkId = intOf(o.value("link"));
    c.groupId = std::max(0, intOf(o.value("group")));
    c.volumeDb = o.value("volumeDb").toDouble(0.0);
    c.pan = o.value("pan").toDouble(0.0);
    c.audioStream = std::max(0, o.value("audioStream").toInt());
    for (const QJsonValue& v : o.value("channels").toArray()) // at most two, each 0..63
        if (const int ch = v.toInt(-1); ch >= 0 && ch < 64 && c.sourceChannels.size() < 2) c.sourceChannels << ch;
    c.subframe = std::clamp(o.value("subframe").toInt(), 0, 99);
    c.cropOnFrame = c.kind == ClipKind::Media && o.value("cropOnFrame").toBool();
    c.enabled = o.value("enabled").toBool(true);
    c.transIn = std::max(0, intOf(o.value("transIn")));
    c.transOut = std::max(0, intOf(o.value("transOut")));
    c.transInAlone = c.transIn > 0 && o.value("transInAlone").toBool();
    c.transOutAlone = c.transOut > 0 && o.value("transOutAlone").toBool();
    c.transInStyle = transitionStyleFromJson(o.value("transInStyle").toObject(), paths);
    c.transOutStyle = transitionStyleFromJson(o.value("transOutStyle").toObject(), paths);
    c.fadeIn = std::max(0, intOf(o.value("fadeIn")));
    c.fadeOut = std::max(0, intOf(o.value("fadeOut")));
    c.speed = o.value("speed").toDouble(1.0);
    if (c.speed <= 0) {
        repaired(T("Clip %1 hatte Tempo %2: auf 1 gesetzt (rückwärts: \"reverse\")").arg(c.id).arg(c.speed));
        c.speed = 1.0;
    }
    c.speed = std::clamp(c.speed, Retime::kMinSpeed, Retime::kMaxSpeed); // as the editor allows (1e-9 overflowed lengths)
    c.reverse = o.value("reverse").toBool();
    c.freeze = o.value("freeze").toBool();
    // Older files without freezeFrame: pin the frame = `in` on loading (splitting/trimming shifts `in` later); a frame
    // before the file's start (edited by hand) is its first one - a negative one is not saved and came back as `in`
    c.freezeFrame = c.freeze ? std::max(0, intOf(o.value("freezeFrame"), c.in)) : -1;
    c.keepPitch = o.value("keepPitch").toBool(true);
    frameInterpFromId(o.value("interpolate").toString(), &c.interpolate); // unknown (newer) mode: repeat
    for (const QJsonValue& v : o.value("ramp").toArray()) {
        const QJsonObject j = v.toObject();
        SpeedPoint p;
        p.source = std::clamp(j.value("source").toDouble(), 0.0, double(1 << 30)); // file length unknown here
        p.speed = j.value("speed").toDouble(1.0);
        p.smooth = j.value("smooth").toInt();
        c.ramp << p;
    }
    Retime::normalize(c.ramp, 0); // discard broken values (file length unknown here)
    // Not past the end of its file (out 100000 of a 120 frame file made a 55 min clip); a still image has any length.
    // Only plain clips: a retimed one's out is not a file frame alone
    if (source && source->length > 0 && !source->isImage && !c.isRetimed() && c.out >= source->length) {
        const int last = std::max(c.in, source->length - 1);
        repaired(T("Clip %1 reichte über das Ende seiner Datei hinaus (out %2, die Datei hat %3 Bilder): gekürzt")
                     .arg(c.id).arg(c.out).arg(source->length));
        c.out = last;
    }
    c.renderCache = o.value("renderCache").toBool();
    if (c.kind == ClipKind::Media) c.pictureAspect = std::clamp(o.value("pictureAspect").toDouble(0), 0.0, 10.0);
    if (c.kind == ClipKind::Media) c.keepRegion = o.value("keepRegion").toString();
    if (o.contains("inputColorSpace"))
        c.inputColorSpace = ColorSpace::fromId(o.value("inputColorSpace").toString()).value_or(InputColorSpace::Auto);
    else if (!o.value("hdrToSdr").toBool(true))
        c.inputColorSpace = InputColorSpace::Unchanged;
    if (o.contains("transform")) c.transform = transformFromJson(o.value("transform").toObject());
    for (const QJsonValue& v : o.value("effects").toArray()) {
        const QJsonObject e = v.toObject();
        EffectInstance inst{e.value("id").toString(), e.value("params").toObject().toVariantMap(),
                            e.value("enabled").toBool(true)};
        resolvePathParams(inst, e.value("relPaths").toObject(), paths);
        normalizeParams(inst);
        c.effects << inst;
    }
    keysFromJson(c, o.value("keys").toObject()); // missing in older files
    curveKeysFromJson(c, o.value("curveKeys").toObject()); // format 9 (missing in older files)
    if (o.value("slot").isObject()) c.slot = readSlot(o.value("slot").toObject());
    return c;
}

QString resolvePath(const QJsonObject& m, const ReadPaths& paths)
{
    const QString abs = paths.file(m.value("path").toString(), m.value("relPath").toString());
    if (QFileInfo::exists(abs)) return abs;
    const QString rel = m.value("relPath").toString();
    if (!rel.isEmpty()) {
        const QString candidate = QDir::cleanPath(paths.dir.absoluteFilePath(rel));
        if (QFileInfo::exists(candidate)) return candidate;
        stillMissing(abs, candidate);
    }
    return abs; // stays offline until relinked
}

} // namespace

namespace ProjectFile {

QJsonObject slotToJson(const ClipSlot& slot) { return writeSlot(slot); }
ClipSlot slotFromJson(const QJsonObject& o) { return readSlot(o); }

QJsonObject clipJson(const Clip& c)
{
    QJsonObject o = clipToJson(c, -1, QDir::root()); // fixed reference -> relPaths stable (cache key)
    if (!c.isGenerated() && !c.isNested()) o["media"] = c.mediaPath;
    return o;
}

QByteArray toJson(const ProjectData& data, const QString& projectPath)
{
    const QDir projectDir = QFileInfo(projectPath).absoluteDir();
    struct Missing { // relativePath() keeps the places of files still missing
        const QHash<QString, QString>* before = t_missingIn;
        explicit Missing(const QHash<QString, QString>* in) { t_missingIn = in; }
        ~Missing() { t_missingIn = before; }
    } missing(&data.missingAt);
    QHash<QString, int> index;
    QJsonArray media;
    for (const MediaInfo& m : data.media) {
        index[m.path] = media.size();
        QJsonObject o{{"path", m.path}, {"relPath", relativePath(projectDir, m.path)},
                      {"name", m.name}, {"length", m.length}, {"hasVideo", m.hasVideo},
                      {"hasAudio", m.hasAudio}, {"isImage", m.isImage}};
        if (m.markIn >= 0) o["markIn"] = m.markIn; // source in/out (optional, absent in old files)
        if (m.markOut >= 0) o["markOut"] = m.markOut;
        if (!m.markers.isEmpty()) { // source markers (optional)
            QJsonArray markers;
            for (int f : m.markers) markers << f;
            o["markers"] = markers;
        }
        if (m.bin != 0) o["bin"] = m.bin; // Media Pool organization (optional, absent in old files)
        if (!m.clipColor.isEmpty()) o["clipColor"] = m.clipColor;
        if (!m.flags.isEmpty()) o["flags"] = QJsonArray::fromStringList(m.flags);
        if (m.pictureAspect > 0) o["pictureAspect"] = m.pictureAspect; // optional: shape of its new clips
        if (!m.hdr.isEmpty()) o["hdr"] = m.hdr;                         // optional: HDR transfer ("HLG", "PQ")
        // optional: the file's size as it is now (else as last seen), so a moved file is told from another of its name
        if (const QFileInfo fi(m.path); fi.isFile() && fi.size() > 0) o["size"] = fi.size();
        else if (m.fileSize > 0) o["size"] = m.fileSize;
        if (!m.audioStreams.isEmpty()) {
            QJsonArray streams;
            for (const AudioStreamInfo& a : m.audioStreams) {
                QJsonObject so{{"channels", a.channels}};
                if (!a.title.isEmpty()) so["title"] = a.title;
                if (!a.playable) so["playable"] = false; // absent = playable (older files)
                streams << so;
            }
            o["audioStreams"] = streams;
        }
        if (!m.transcripts.isEmpty()) { // words compact as [from ms, to ms, text]
            QJsonArray list;
            for (const MediaTranscript& t : m.transcripts) {
                QJsonArray words;
                for (const TranscriptWord& w : t.words) words << QJsonArray{double(w.from), double(w.to), w.text};
                list << QJsonObject{{"stream", t.audioStream}, {"language", t.language}, {"words", words}};
            }
            o["transcripts"] = list;
        }
        if (!m.beats.isEmpty()) { // optional (0.30): an older version ignores it
            QJsonArray list;
            for (const MediaBeats& b : m.beats) {
                QJsonObject grid{{"stream", b.audioStream}, {"period", b.period}, {"phase", b.phase}, {"count", b.count}, {"downbeat", b.downbeat}};
                if (!b.sections.isEmpty()) { // compact as [first beat, period, phase, downbeat]
                    QJsonArray sections;
                    for (const BeatSection& s : b.sections) sections << QJsonArray{s.first, s.period, s.phase, s.downbeat};
                    grid["sections"] = sections;
                }
                if (!b.file.isEmpty()) grid["file"] = b.file;
                list << grid;
            }
            o["beats"] = list;
        }
        media << o;
    }

    auto tracks = [&](const QVector<Track>& list, TrackKind kind) {
        QJsonArray arr;
        for (const Track& t : list) {
            QJsonArray clips;
            for (const Clip& c : t.clips) {
                if (c.isGenerated() || c.isNested()) {
                    clips << clipToJson(c, -1, projectDir);
                    continue;
                }
                if (!index.contains(c.mediaPath)) { // should not happen, but lose nothing
                    index[c.mediaPath] = media.size();
                    media << QJsonObject{{"path", c.mediaPath}, {"relPath", relativePath(projectDir, c.mediaPath)},
                                         {"name", QFileInfo(c.mediaPath).fileName()}, {"notInPool", true}};
                }
                clips << clipToJson(c, index.value(c.mediaPath), projectDir);
            }
            // "name" = abbreviation (older versions display it), own name in "label"
            QJsonObject o{{"name", trackShortName({kind, int(arr.size())})}, {"clips", clips}};
            if (!t.name.isEmpty()) o["label"] = t.name;
            if (!t.color.isEmpty()) o["color"] = t.color;
            if (t.locked) o["locked"] = true;
            if (t.muted) o["muted"] = true;
            if (t.hidden) o["hidden"] = true;
            if (t.volumeDb != 0.0) o["volumeDb"] = t.volumeDb;
            if (t.pan != 0.0) o["pan"] = t.pan;
            if (t.solo) o["solo"] = true;
            if (t.eq != TrackEq{}) o["eq"] = eqToJson(t.eq);
            if (t.dynamics != TrackDynamics{}) o["dynamics"] = dynamicsToJson(t.dynamics);
            if (t.panDepth != 0.0) o["panDepth"] = t.panDepth;
            if (t.panCenter != 0.0) o["panCenter"] = t.panCenter;
            if (t.lfeDb > kMinVolumeDb) o["lfeDb"] = t.lfeDb;
            if (!t.volumeAuto.isEmpty()) o["volumeAuto"] = Automation::toJson(t.volumeAuto);
            if (!t.panAuto.isEmpty()) o["panAuto"] = Automation::toJson(t.panAuto);
            arr << o;
        }
        return arr;
    };
    auto timelineJson = [&](const Timeline& timeline) {
        QJsonArray subtitles; // subtitle tracks (optional, absent in old files)
        for (const SubtitleTrack& t : timeline.subtitles) {
            QJsonArray cues;
            for (const SubtitleCue& c : t.cues) {
                QJsonObject co{{"id", c.id}, {"start", c.start}, {"end", c.end}, {"text", c.text}};
                if (!c.words.isEmpty()) { // word captions: compact as [from, to] (optional 3rd element: stress)
                    QJsonArray words;
                    for (const CueWord& w : c.words) {
                        QJsonArray wa{w.from, w.to};
                        if (w.stress) wa << true;
                        words << wa;
                    }
                    co["words"] = words;
                }
                if (c.hasStyle()) co["style"] = subtitleStyleOverrideToJson(*c.style);
                cues << co;
            }
            QJsonObject style = titleToJson(t.style);
            if (!t.style.look.texture.isEmpty()) {
                QJsonObject tex = style.value("texture").toObject();
                tex["rel"] = relativePath(projectDir, t.style.look.texture);
                style["texture"] = tex;
            }
            style.remove("text");
            QJsonObject o{{"style", style}, {"cues", cues}};
            if (!t.name.isEmpty()) o["label"] = t.name;
            if (!t.enabled) o["enabled"] = false;
            if (t.locked) o["locked"] = true;
            if (t.captionGroup > 0) o["caption_group"] = t.captionGroup;
            if (const QJsonObject captions = Captions::toJson(t.captions); !captions.isEmpty()) o["captions"] = captions;
            subtitles << o;
        }
        QJsonArray markers;
        for (int m : timeline.markers) markers << m;
        QJsonObject o{{"video", tracks(timeline.video, TrackKind::Video)},
                      {"audio", tracks(timeline.audio, TrackKind::Audio)}, {"markers", markers},
                      {"markIn", timeline.markIn}, {"markOut", timeline.markOut},
                      {"masterVolumeDb", timeline.masterVolumeDb}, {"masterLimiter", timeline.masterLimiter},
                      {"masterLimiterDb", timeline.masterLimiterDb}};
        if (!subtitles.isEmpty()) o["subtitles"] = subtitles;
        // Story sections and notes (0.17, optional): older versions keep the cut and only drop them
        if (!timeline.sections.isEmpty()) o["sections"] = TimelineStory::sectionsToJson(timeline.sections);
        if (!timeline.notes.isEmpty()) o["notes"] = TimelineStory::notesToJson(timeline.notes);
        // Marker names (0.27, optional: frame -> name, only of markers there): older versions keep the markers
        QJsonObject markerNames;
        for (auto it = timeline.markerNames.cbegin(); it != timeline.markerNames.cend(); ++it)
            if (!it.value().isEmpty() && std::binary_search(timeline.markers.cbegin(), timeline.markers.cend(), it.key()))
                markerNames[QString::number(it.key())] = it.value();
        if (!markerNames.isEmpty()) o["markerNames"] = markerNames;
        // Names of clip groups (0.27, optional; the groups themselves are the clips' "group")
        if (!timeline.groupNames.isEmpty()) {
            QJsonObject names;
            for (auto it = timeline.groupNames.cbegin(); it != timeline.groupNames.cend(); ++it)
                names[QString::number(it.key())] = it.value();
            o["groupNames"] = names;
        }
        return o;
    };

    // Write all timelines first: clips with files outside the Media Pool extend the media list in the process
    const QJsonObject current = timelineJson(data.timeline);
    // Further timelines and compound clips (optional, absent in old files); the opened one is in "timeline"
    QJsonArray seqs;
    for (const Sequence& s : data.sequences) {
        QJsonObject o{{"id", s.id}, {"name", s.name}};
        if (s.compound) o["compound"] = true;
        if (s.multicam) { // angles: name, video track (-1 = none), audio tracks
            QJsonArray angles;
            for (const MulticamAngle& a : s.angles) {
                QJsonArray audio;
                for (int t : a.audioTracks) audio << t;
                angles << QJsonObject{{"name", a.name}, {"video", a.videoTrack}, {"audio", audio}};
            }
            o["multicam"] = true;
            o["angles"] = angles;
        }
        if (s.bin != 0) o["bin"] = s.bin;
        if (s.hasOwnSize()) o["width"] = s.width, o["height"] = s.height;
        if (s.id != data.currentSequence) o["timeline"] = timelineJson(s.timeline);
        seqs << o;
    }
    QJsonArray bins;
    for (const MediaBin& b : data.bins) bins << QJsonObject{{"id", b.id}, {"parent", b.parent}, {"name", b.name}};

    QJsonObject root{
        {"app", "schneidi"},       {"version", writtenVersion(data)},
        {"fps", data.format.rate.timebase()}, // for older versions
        {"format", formatToJson(data.format)},
        {"playhead", data.playhead}, {"lastClipId", data.lastClipId}, {"lastLinkId", data.lastLinkId},
        {"media", media},           {"bins", bins},
        {"timeline", current}, // opened timeline (older versions read only this one)
    };
    // Smart bins (optional, 0.27; older versions ignore them): saved searches, the rules in op smart_bin's form
    if (!data.smartBins.isEmpty()) {
        QJsonArray smart;
        for (const SmartBin& b : data.smartBins)
            smart << QJsonObject{{"id", b.id}, {"name", b.name}, {"rules", SmartBins::toJson(b.rules)}};
        root["smartBins"] = smart;
    }
    if (!data.views.isEmpty()) { // how each timeline was shown (optional; older versions ignore it)
        QJsonArray views;
        for (const SavedView& v : data.views)
            if (v.pxPerFrame > 0)
                views << QJsonObject{{"sequence", v.sequence}, {"pxPerFrame", v.pxPerFrame}, {"leftFrame", v.leftFrame},
                                     {"scrollY", v.scrollY}, {"playhead", v.playhead}};
        if (!views.isEmpty()) root["views"] = views;
    }
    if (!seqs.isEmpty()) {
        root["sequences"] = seqs;
        root["currentSequence"] = data.currentSequence;
    }
    // Optional: only when a deleted sequence had a higher id than the ones there (older versions ignore it)
    if (std::all_of(data.sequences.begin(), data.sequences.end(), [&](const Sequence& s) { return s.id < data.lastSequenceId; })
        && data.lastSequenceId > std::max(1, data.currentSequence))
        root["lastSequenceId"] = data.lastSequenceId;
    if (!data.renderQueue.isEmpty()) root["renderQueue"] = RenderQueueJson::toJson(data.renderQueue);
    if (data.fixedResolution || data.fixedFrameRate) { // optional, absent in old files
        QJsonObject fixed;
        if (data.fixedResolution) fixed["resolution"] = true;
        if (data.fixedFrameRate) fixed["frameRate"] = true;
        root["fixedFormat"] = fixed;
    }
    if (data.importPresets) root["importPresets"] = data.importPresets->toJson(); // optional
    // The project's own brand kit (optional, 0.18; older versions ignore it): files also relative to the project
    if (data.brand) root["brand"] = Brand::toJson(*data.brand, &projectDir);
    if (!data.aiRules.isEmpty()) root["aiRules"] = data.aiRules; // optional, 0.30; older versions ignore it
    // Color page stills (optional, 0.24; older versions ignore them): picture as JPEG in base64, grade as a clip
    if (!data.stills.isEmpty()) {
        QJsonArray stills;
        for (const GradeStill& st : data.stills)
            stills << QJsonObject{{"id", st.id},
                                  {"label", st.label},
                                  {"image", QString::fromLatin1(st.image.toBase64())},
                                  {"grade", clipToJson(st.grade, -1, projectDir)}};
        root["stills"] = stills;
    }
    if (!data.direction.isEmpty()) root["direction"] = data.direction; // optional, 0.25; older versions ignore it
    if (data.automationWriteMode == AutoWriteMode::Latch) root["automationWriteMode"] = QStringLiteral("latch");
    // Watch folders (optional, absent in old files; older versions ignore them): folder also relative to the project
    // like media, so a project moved together with its recording folder keeps watching it
    if (!data.watchFolders.isEmpty()) {
        QJsonArray watches;
        for (const WatchFolder& w : data.watchFolders) {
            QJsonObject o{{"path", w.path}, {"relPath", relativePath(projectDir, w.path)},
                          {"types", QJsonArray::fromStringList(WatchFolders::typeNames(w))}};
            if (w.subfolders) o["subfolders"] = true;
            if (w.bin != 0) o["bin"] = w.bin;
            if (w.pictureAspect > 0) o["pictureAspect"] = w.pictureAspect; // optional, older versions ignore it
            if (w.since.isValid()) o["since"] = w.since.toUTC().toString(Qt::ISODateWithMs);
            if (!w.ignored.isEmpty()) o["ignored"] = QJsonArray::fromStringList(w.ignored);
            watches << o;
        }
        root["watchFolders"] = watches;
    }
    if (data.watchRevision > 0) {
        QJsonArray files;
        for (const WatchArrival& a : data.watchLog)
            files << QJsonObject{{"revision", a.revision}, {"path", a.path}, {"folder", a.folder},
                                 {"time", a.time.toUTC().toString(Qt::ISODateWithMs)}};
        root["watchLog"] = QJsonObject{{"revision", data.watchRevision}, {"files", files}};
    }
    if (data.templateInfo) { // optional: a content template's description (older versions ignore it)
        const TemplateInfo& t = *data.templateInfo;
        QJsonObject o{{"name", t.name}};
        if (!t.description.isEmpty()) o["description"] = t.description;
        if (!t.tags.isEmpty()) o["tags"] = QJsonArray::fromStringList(t.tags);
        if (!t.aspect.isEmpty()) o["aspect"] = t.aspect;
        root["templateInfo"] = o;
    }
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

bool fromJson(const QByteArray& json, const QString& projectPath, ProjectData* data, QString* error, QString* warning, bool preferBundledFiles)
{
    if (warning) warning->clear();
    // What had to be repaired (values edited by hand), said in the warning
    QStringList repairs;
    struct Collect {
        QStringList* before;
        bool textBefore;
        explicit Collect(QStringList* list) : before(t_repairs), textBefore(t_textNumbers)
        {
            t_repairs = list;
            t_textNumbers = false;
        }
        ~Collect()
        {
            t_repairs = before;
            t_textNumbers = textBefore;
        }
    } collect(&repairs);
    QHash<QString, QString> missingAt; // ProjectData::missingAt
    struct Missing {
        QHash<QString, QString>* before = t_missingOut;
        explicit Missing(QHash<QString, QString>* out) { t_missingOut = out; }
        ~Missing() { t_missingOut = before; }
    } missing(&missingAt);
    QJsonParseError pe;
    QJsonDocument doc = QJsonDocument::fromJson(json, &pe);
    // A file saved by an editor that wrote umlauts as Latin-1 (or with one damaged byte) did not open at all: the
    // bytes that are no UTF-8 become U+FFFD, everything else stays
    bool replaced = false;
    if (pe.error == QJsonParseError::IllegalUTF8String) {
        doc = QJsonDocument::fromJson(QString::fromUtf8(json).toUtf8(), &pe);
        replaced = true;
    }
    QJsonObject root = doc.object();
    if (pe.error != QJsonParseError::NoError || root.value("app").toString() != "schneidi") {
        if (error) *error = T("Keine gültige schneidi-Projektdatei.");
        if (error && pe.error != QJsonParseError::NoError) {
            // Where the JSON breaks (a hand edit): line and column, counted from 1
            const QByteArray head = json.left(pe.offset);
            const int line = int(head.count('\n')) + 1;
            const int column = int(pe.offset - (head.lastIndexOf('\n') + 1)) + 1;
            *error += " " + T("JSON-Fehler in Zeile %1, Spalte %2: %3").arg(line).arg(column).arg(pe.errorString());
        }
        return false;
    }
    if (root.value("version").toInt() > kFormatVersion) {
        if (error) *error = T("Die Projektdatei stammt aus einer neueren schneidi-Version.");
        return false;
    }
    const int fileVersion = std::max(1, root.value("version").toInt(1));
    migrate(root);

    // A backup copy (backup()) names the project it was made of: paths stored relative (a collected project) are
    // relative to that project's folder, not to the backups folder the copy lies in (all media were offline there,
    // and `restore` saved those wrong paths into the project)
    const QString backupOf = root.value("backupOf").toString();
    const bool projectBackup = !preferBundledFiles && !backupOf.isEmpty() && QDir::isAbsolutePath(backupOf);
    const QDir projectDir = QFileInfo(projectBackup ? backupOf : projectPath).absoluteDir();
    const ReadPaths paths{projectDir, preferBundledFiles};
    ProjectData d;
    // Project settings; older files know only "fps" (integer) and were always 1920 x 1080
    const QJsonObject fmt = root.value("format").toObject();
    d.format.width = fmt.value("width").toInt(1920);
    d.format.height = fmt.value("height").toInt(1080);
    d.format.rate.num = fmt.value("fpsNum").toInt(root.value("fps").toInt(25));
    d.format.rate.den = fmt.value("fpsDen").toInt(1);
    d.format.audioChannels = fmt.value("channels").toInt(2); // withinLimits: 2, 6 or 8
    {
        const ProjectFormat given = d.format;
        d.format = withinLimits(d.format);
        if (given.width != d.format.width || given.height != d.format.height)
            repaired(T("Bildgröße %1 x %2 gibt es nicht: %3 x %4")
                         .arg(given.width).arg(given.height).arg(d.format.width).arg(d.format.height));
        if (given.rate.num != d.format.rate.num || given.rate.den != d.format.rate.den)
            repaired(T("Bildrate %1/%2 gibt es nicht: %3 fps").arg(given.rate.num).arg(given.rate.den).arg(d.format.rate.fps()));
    }
    d.playhead = intOf(root.value("playhead"));
    for (const QJsonValue& v : root.value("views").toArray()) {
        const QJsonObject o = v.toObject();
        SavedView s;
        s.sequence = intOf(o.value("sequence"));
        s.pxPerFrame = o.value("pxPerFrame").toDouble();
        s.leftFrame = std::max(0.0, o.value("leftFrame").toDouble());
        s.scrollY = std::max(0, intOf(o.value("scrollY")));
        s.playhead = std::max(0, intOf(o.value("playhead")));
        if (s.pxPerFrame > 0 && std::isfinite(s.pxPerFrame) && std::isfinite(s.leftFrame)) d.views << s;
    }
    d.lastClipId = intOf(root.value("lastClipId"));
    d.lastLinkId = intOf(root.value("lastLinkId"));
    d.lastSequenceId = std::max(0, intOf(root.value("lastSequenceId")));
    // All entries resolve the clip references; "notInPool" (file only in the timeline) does not go into the Media Pool
    QVector<MediaInfo> allMedia;
    for (const QJsonValue& v : root.value("media").toArray()) {
        const QJsonObject o = v.toObject();
        MediaInfo m;
        m.path = resolvePath(o, paths);
        m.name = o.value("name").toString(fileNameAnyOs(m.path));
        m.length = intOf(o.value("length"));
        m.hasVideo = o.value("hasVideo").toBool();
        m.hasAudio = o.value("hasAudio").toBool();
        m.isImage = o.value("isImage").toBool();
        m.markIn = intOf(o.value("markIn"), -1);
        m.markOut = intOf(o.value("markOut"), -1);
        for (const QJsonValue& f : o.value("markers").toArray())
            if (intOf(f, -1) >= 0 && !m.markers.contains(intOf(f))) m.markers << intOf(f);
        std::sort(m.markers.begin(), m.markers.end());
        m.bin = std::max(0, o.value("bin").toInt()); // missing bins are set to Master by Project::load
        if (trackColorInfo(o.value("clipColor").toString())) m.clipColor = o.value("clipColor").toString();
        for (const QJsonValue& f : o.value("flags").toArray())
            if (flagColorInfo(f.toString()) && !m.flags.contains(f.toString())) m.flags << f.toString();
        if (m.hasVideo) m.pictureAspect = std::clamp(o.value("pictureAspect").toDouble(0), 0.0, 10.0);
        if (m.hasVideo && (o.value("hdr") == "HLG" || o.value("hdr") == "PQ")) m.hdr = o.value("hdr").toString();
        m.fileSize = std::max<qint64>(0, qint64(o.value("size").toDouble()));
        if (m.hasAudio) // missing in older files -> audioStreamCount() assumes 1 stream
            for (const QJsonValue& a : o.value("audioStreams").toArray())
                m.audioStreams << AudioStreamInfo{std::max(1, a.toObject().value("channels").toInt(2)),
                                                  a.toObject().value("title").toString(),
                                                  a.toObject().value("playable").toBool(true)};
        for (const QJsonValue& v : o.value("transcripts").toArray()) {
            const QJsonObject to = v.toObject();
            MediaTranscript t;
            t.audioStream = std::max(0, to.value("stream").toInt());
            t.language = to.value("language").toString();
            for (const QJsonValue& w : to.value("words").toArray()) {
                const QJsonArray a = w.toArray();
                if (a.size() >= 3) t.words << TranscriptWord{msOf(a[0]), msOf(a[1]), a[2].toString()};
            }
            if (!t.words.isEmpty() && !m.transcript(t.audioStream)) m.transcripts << t;
        }
        for (const QJsonValue& v : o.value("beats").toArray()) {
            const QJsonObject bo = v.toObject();
            MediaBeats b{std::max(0, bo.value("stream").toInt()), bo.value("period").toDouble(), bo.value("phase").toDouble(),
                               bo.value("count").toInt(), (bo.value("downbeat").toInt() % 4 + 4) % 4};
            const auto sane = [](double period, double phase) { return period >= 0.05 && period <= 10 && std::abs(phase) < 1e6; };
            for (const QJsonValue& sv : bo.value("sections").toArray()) { // rising, from beat 0 on; else the first grid alone
                const QJsonArray a = sv.toArray();
                const BeatSection s{a.at(0).toInt(-1), a.at(1).toDouble(), a.at(2).toDouble(), std::max(0, a.at(3).toInt())};
                const bool next = b.sections.isEmpty() ? s.first == 0 : s.first > b.sections.last().first && s.phase > b.sections.last().phase;
                if (!next || !sane(s.period, s.phase) || s.first >= b.count || b.sections.size() >= 10000) {
                    b.sections.clear();
                    break;
                }
                b.sections << s;
            }
            if (b.sections.size() == 1) b.sections.clear(); // one grid: the fields before
            b.file = bo.value("file").toString();
            if (sane(b.period, b.phase) && b.count > 0 && b.count <= 1000000 && !m.beatsOf(b.audioStream))
                m.beats << b;
        }
        allMedia << m;
        if (!o.value("notInPool").toBool()) d.media << m;
    }
    for (const QJsonValue& v : root.value("bins").toArray()) {
        const QJsonObject o = v.toObject();
        const MediaBin b{intOf(o.value("id")), std::max(0, intOf(o.value("parent"))), o.value("name").toString()};
        if (b.id <= 0 || b.name.isEmpty()) continue;
        if (std::any_of(d.bins.cbegin(), d.bins.cend(), [&](const MediaBin& x) { return x.id == b.id; })) continue;
        d.bins << b;
    }
    for (const QJsonValue& v : root.value("smartBins").toArray()) { // rules a newer version knows are left out
        const QJsonObject o = v.toObject();
        SmartBin b{intOf(o.value("id")), o.value("name").toString().trimmed(), {}};
        if (b.id <= 0 || b.name.isEmpty()) continue;
        if (std::any_of(d.smartBins.cbegin(), d.smartBins.cend(), [&](const SmartBin& x) { return x.id == b.id; })) continue;
        SmartBins::fromJson(o.value("rules").toObject(), &b.rules, false);
        d.smartBins << b;
    }

    auto tracks = [&](const QJsonArray& arr, TrackKind kind) {
        QVector<Track> list;
        for (const QJsonValue& v : arr) {
            const QJsonObject o = v.toObject();
            Track t;
            t.kind = kind;
            t.name = o.value("label").toString(); // older files: only abbreviation in "name" -> default name
            if (trackColorInfo(o.value("color").toString())) t.color = o.value("color").toString();
            t.locked = o.value("locked").toBool();
            t.muted = o.value("muted").toBool();
            t.hidden = o.value("hidden").toBool();
            t.volumeDb = o.value("volumeDb").toDouble(0.0);
            t.pan = o.value("pan").toDouble(0.0);
            t.solo = o.value("solo").toBool();
            if (o.contains("eq")) t.eq = eqFromJson(o.value("eq").toObject());
            if (o.contains("dynamics")) t.dynamics = dynamicsFromJson(o.value("dynamics").toObject());
            t.panDepth = std::clamp(o.value("panDepth").toDouble(0.0), 0.0, 100.0);
            t.panCenter = std::clamp(o.value("panCenter").toDouble(0.0), 0.0, 100.0);
            t.lfeDb = std::clamp(o.value("lfeDb").toDouble(kMinVolumeDb), kMinVolumeDb, kMaxVolumeDb);
            if (kind == TrackKind::Audio) {
                t.volumeAuto = Automation::fromJson(o.value("volumeAuto").toArray());
                t.panAuto = Automation::fromJson(o.value("panAuto").toArray(), AutoTarget::Pan);
            }
            for (const QJsonValue& cv : o.value("clips").toArray()) {
                Clip c = clipFromJson(cv.toObject(), allMedia, paths);
                if ((fileVersion < 3 || c.cropOnFrame) && kind == TrackKind::Video)
                    convertCrop(c, QSizeF(d.format.width, d.format.height));
                if (fileVersion < 4) convertPixelate(c);
                d.lastClipId = std::max(d.lastClipId, c.id);
                d.lastLinkId = std::max(d.lastLinkId, c.linkId);
                t.clips << c;
            }
            // stable: of two clips at the same place (a broken file), the first one in the file stays (see below)
            std::stable_sort(t.clips.begin(), t.clips.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
            list << t;
        }
        return list;
    };
    // audioMoves (multicam): audio track -> new track an overlapping clip moved to (the angles hear it there too)
    auto readTimeline = [&](const QJsonObject& tl, bool multicam, QVector<QPair<int, int>>* audioMoves) {
        Timeline timeline;
        timeline.video = tracks(tl.value("video").toArray(), TrackKind::Video);
        timeline.audio = tracks(tl.value("audio").toArray(), TrackKind::Audio);
        for (const QJsonValue& v : tl.value("subtitles").toArray()) {
            const QJsonObject o = v.toObject();
            SubtitleTrack t;
            t.name = o.value("label").toString();
            t.enabled = o.value("enabled").toBool(true);
            t.locked = o.value("locked").toBool();
            t.captionGroup = std::max(0, o.value("caption_group").toInt());
            t.captions = Captions::fromJson(o.value("captions").toObject());
            if (o.contains("style")) {
                QJsonObject style = o.value("style").toObject();
                style["text"] = QString(); // style without text
                // missing values: subtitle default instead of title default
                const TitleStyle base = subtitleBaseStyle();
                const QJsonObject def = titleToJson(base);
                for (auto it = def.begin(); it != def.end(); ++it)
                    if (!style.contains(it.key())) style[it.key()] = it.value();
                t.style = titleFromJson(style);
                resolveTexture(t.style, style, paths);
            }
            for (const QJsonValue& cv : o.value("cues").toArray()) {
                const QJsonObject c = cv.toObject();
                SubtitleCue cue{intOf(c.value("id")), std::max(0, intOf(c.value("start"))), intOf(c.value("end")),
                                c.value("text").toString()};
                if (cue.end <= cue.start) continue;
                // Word times inside the cue (start + word time overflowed for times near 2^30)
                for (const QJsonValue& wv : c.value("words").toArray()) {
                    const QJsonArray w = wv.toArray();
                    const int from = std::clamp(intOf(w.at(0)), 0, cue.length() - 1);
                    const bool stress = w.size() >= 3 && w.at(2).toBool();
                    cue.words << CueWord{from, std::clamp(intOf(w.at(1)), from + 1, cue.length()), stress};
                }
                if (c.value("style").isObject()) cue.style = subtitleStyleOverrideFromJson(c.value("style").toObject());
                t.cues << cue;
            }
            std::sort(t.cues.begin(), t.cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) { return a.start < b.start; });
            timeline.subtitles << t;
        }
        // Clips lying over each other on a track (a hand-edited or AI-written file; edits never make them): the later
        // one moves to the first track above where its place is free and that plays the same way (not locked; muted,
        // hidden, solo, volume, pan, surround pan, EQ, dynamics like its own), otherwise to a new one on top with the settings of
        // its own (not locked); in a multicam clip always to a new one, or one made here for the same track (the
        // angles point at tracks: another track is another camera; an angle hearing the track hears the new one too).
        // At the same time - nothing is lost, and its linked partner, moved the same way, stays in sync.
        for (QVector<Track>* list : {&timeline.video, &timeline.audio}) {
            QHash<qsizetype, qsizetype> made; // track made here -> the track its clips came from
            for (qsizetype i = 0; i < list->size(); ++i) {
                QVector<Clip> keep, over;
                for (const Clip& c : std::as_const((*list)[i].clips))
                    (!keep.isEmpty() && c.start < keep.last().end() ? over : keep) << c;
                if (over.isEmpty()) continue;
                (*list)[i].clips = keep;
                for (const Clip& c : std::as_const(over)) {
                    const Track& own = std::as_const(*list)[i];
                    const auto room = [&](qsizetype j) {
                        const Track& t = std::as_const(*list)[j];
                        return (!multicam || made.value(j, -1) == i) && !t.locked && t.muted == own.muted
                               && t.hidden == own.hidden
                               && t.solo == own.solo && t.volumeDb == own.volumeDb && t.volumeAuto == own.volumeAuto && t.panAuto == own.panAuto && t.pan == own.pan && t.eq == own.eq
                               && t.dynamics == own.dynamics && t.panDepth == own.panDepth
                               && t.panCenter == own.panCenter && t.lfeDb == own.lfeDb
                               && std::none_of(t.clips.cbegin(), t.clips.cend(),
                                               [&](const Clip& o) { return o.start < c.end() && c.start < o.end(); });
                    };
                    qsizetype j = i + 1;
                    while (j < list->size() && !room(j)) ++j;
                    if (j == list->size()) {
                        Track t = own; // plays like the clip's own track; name empty = default ("Audio 3" etc.)
                        t.name.clear();
                        t.color.clear();
                        t.locked = false;
                        t.clips.clear();
                        t.uid = TrackUid{}; // a new track, not a second handle on `own`
                        *list << t;
                        made.insert(j, i);
                        if (audioMoves && list == &timeline.audio) *audioMoves << qMakePair(int(i), int(j));
                    }
                    QVector<Clip>& clips = (*list)[j].clips;
                    clips.insert(std::upper_bound(clips.begin(), clips.end(), c.start,
                                                  [](int start, const Clip& o) { return start < o.start; }),
                                 c);
                }
            }
        }
        // ids unique across clips and subtitles; missing/duplicate ones (hand edits) get a new one (-1 here: the new
        // ids are given once every timeline is read, above all ids of the project - one given here could be taken by
        // a clip of a timeline read later)
        QSet<int> usedIds;
        for (QVector<Track>* list : {&timeline.video, &timeline.audio})
            for (qsizetype i = 0; i < list->size(); ++i)
                for (qsizetype j = 0; j < (*list)[i].clips.size(); ++j) {
                    const int id = std::as_const(*list)[i].clips[j].id;
                    if (id <= 0 || usedIds.contains(id)) (*list)[i].clips[j].id = -1;
                    else usedIds.insert(id);
                }
        for (SubtitleTrack& t : timeline.subtitles)
            for (SubtitleCue& c : t.cues) {
                if (c.id <= 0 || usedIds.contains(c.id)) {
                    c.id = -1;
                    continue;
                }
                usedIds.insert(c.id);
                d.lastClipId = std::max(d.lastClipId, c.id);
            }
        for (const QJsonValue& v : tl.value("markers").toArray()) timeline.markers << intOf(v);
        timeline.masterVolumeDb = tl.value("masterVolumeDb").toDouble(0.0);
        timeline.masterLimiter = tl.value("masterLimiter").toBool(false);
        timeline.masterLimiterDb = std::clamp(tl.value("masterLimiterDb").toDouble(kDefaultLimiterDb), -24.0, 0.0);
        std::sort(timeline.markers.begin(), timeline.markers.end());
        const QJsonObject markerNames = tl.value("markerNames").toObject();
        for (auto it = markerNames.begin(); it != markerNames.end(); ++it) {
            bool ok = false;
            const int frame = it.key().toInt(&ok);
            const QString name = it.value().toString().trimmed();
            if (ok && !name.isEmpty() && std::binary_search(timeline.markers.cbegin(), timeline.markers.cend(), frame))
                timeline.markerNames.insert(frame, name);
        }
        timeline.markIn = intOf(tl.value("markIn"), -1);
        timeline.markOut = intOf(tl.value("markOut"), -1);
        timeline.sections = TimelineStory::sectionsFromJson(tl.value("sections").toArray());
        timeline.notes = TimelineStory::notesFromJson(tl.value("notes").toArray());
        const QJsonObject groupNames = tl.value("groupNames").toObject();
        for (auto it = groupNames.begin(); it != groupNames.end(); ++it)
            if (const int g = it.key().toInt(); g > 0 && !it.value().toString().isEmpty()) timeline.groupNames.insert(g, it.value().toString());
        TimelineOps::dropLoneGroups(timeline); // a file edited by hand: a group of one clip is none
        return timeline;
    };
    // The open timeline (saved apart from the list) may be a multicam clip
    const bool currentMulticam = [&] {
        for (const QJsonValue& v : root.value("sequences").toArray())
            if (intOf(v.toObject().value("id")) == intOf(root.value("currentSequence")))
                return v.toObject().value("multicam").toBool();
        return false;
    }();
    QVector<QPair<int, int>> currentAudioMoves;
    d.timeline = readTimeline(root.value("timeline").toObject(), currentMulticam, &currentAudioMoves);
    // An angle that hears audio track `from` hears the track a clip of it moved to as well
    const auto hearMoved = [](QVector<MulticamAngle>& angles, const QVector<QPair<int, int>>& moves) {
        for (const auto& [from, to] : moves)
            for (MulticamAngle& a : angles)
                if (a.audioTracks.contains(from) && !a.audioTracks.contains(to)) a.audioTracks << to;
    };
    for (const QJsonValue& v : root.value("sequences").toArray()) {
        const QJsonObject o = v.toObject();
        Sequence seq;
        seq.id = intOf(o.value("id"));
        seq.name = o.value("name").toString();
        seq.compound = o.value("compound").toBool();
        seq.multicam = o.value("multicam").toBool();
        for (const QJsonValue& av : o.value("angles").toArray()) {
            const QJsonObject a = av.toObject();
            MulticamAngle angle{a.value("name").toString(), a.value("video").toInt(-1), {}};
            for (const QJsonValue& t : a.value("audio").toArray()) angle.audioTracks << t.toInt(-1);
            seq.angles << angle;
        }
        seq.bin = std::max(0, o.value("bin").toInt());
        seq.width = std::max(0, o.value("width").toInt()); // limits: Project::load
        seq.height = std::max(0, o.value("height").toInt());
        if (seq.id <= 0) continue;
        QVector<QPair<int, int>> audioMoves;
        if (o.contains("timeline")) seq.timeline = readTimeline(o.value("timeline").toObject(), seq.multicam, &audioMoves);
        if (seq.id == intOf(root.value("currentSequence"))) audioMoves += currentAudioMoves; // its timeline is `timeline`
        if (seq.multicam) hearMoved(seq.angles, audioMoves);
        d.sequences << seq;
    }
    // The new ids for missing/duplicate ones (marked -1 by readTimeline): after every id of the project
    const auto giveIds = [&](Timeline& tl) {
        for (QVector<Track>* list : {&tl.video, &tl.audio})
            for (Track& t : *list)
                for (Clip& c : t.clips)
                    if (c.id < 0) c.id = ++d.lastClipId;
        for (SubtitleTrack& t : tl.subtitles)
            for (SubtitleCue& c : t.cues)
                if (c.id < 0) c.id = ++d.lastClipId;
    };
    giveIds(d.timeline);
    for (Sequence& seq : d.sequences) giveIds(seq.timeline);
    d.currentSequence = intOf(root.value("currentSequence"));
    d.renderQueue = RenderQueueJson::fromJson(root.value("renderQueue").toArray());
    const QJsonObject fixed = root.value("fixedFormat").toObject();
    d.fixedResolution = fixed.value("resolution").toBool();
    d.fixedFrameRate = fixed.value("frameRate").toBool();
    if (root.value("importPresets").isObject())
        d.importPresets = StreamPresets::fromJson(root.value("importPresets").toObject());
    if (root.value("brand").isObject()) d.brand = Brand::fromJson(root.value("brand").toObject(), &projectDir, preferBundledFiles);
    d.aiRules = root.value("aiRules").toString().left(AiMemory::kMaxFile).trimmed();
    d.direction = root.value("direction").toObject(); // absent: none
    d.automationWriteMode = root.value("automationWriteMode").toString() == QLatin1String("latch")
                                ? AutoWriteMode::Latch
                                : AutoWriteMode::Touch;
    for (const QJsonValue& v : root.value("stills").toArray()) {
        const QJsonObject o = v.toObject();
        GradeStill st;
        st.id = o.value("id").toInt();
        st.label = o.value("label").toString();
        st.image = QByteArray::fromBase64(o.value("image").toString().toLatin1());
        // Only its grade and placement: it has no media by design ("media": -1), nothing of it is repaired or said
        // (review 21.11.: "Clip verweist auf Medium -1" on every open)
        if (o.value("grade").isObject()) {
            QStringList* const collecting = std::exchange(t_repairs, nullptr);
            st.grade = clipFromJson(o.value("grade").toObject(), {}, paths);
            t_repairs = collecting;
        }
        if (st.id > 0) d.stills << st; // without a picture too (a live snapshot leaves them out)
    }
    for (const QJsonValue& v : root.value("watchFolders").toArray()) {
        const QJsonObject o = v.toObject();
        WatchFolder w;
        w.path = resolvePath(o, {projectDir, false});
        if (w.path.isEmpty() || WatchFolders::indexOf(d.watchFolders, w.path) >= 0) continue;
        w.subfolders = o.value("subfolders").toBool();
        // Kinds of a newer version are left out; a watch with none this version knows is no watch here
        QStringList types;
        for (const QJsonValue& t : o.value("types").toArray())
            if (WatchFolder known; WatchFolders::setTypes(known, {t.toString()})) types << t.toString();
        if (o.contains("types") && !WatchFolders::setTypes(w, types)) continue;
        w.bin = std::max(0, o.value("bin").toInt()); // a missing bin is set to Master by Project::load
        w.pictureAspect = std::clamp(o.value("pictureAspect").toDouble(0), 0.0, 10.0);
        w.since = QDateTime::fromString(o.value("since").toString(), Qt::ISODateWithMs);
        for (const QJsonValue& f : o.value("ignored").toArray())
            if (!f.toString().isEmpty()) w.ignored << f.toString();
        d.watchFolders << w;
    }
    const QJsonObject watchLog = root.value("watchLog").toObject();
    d.watchRevision = std::max(0, intOf(watchLog.value("revision"))); // the next arrival adds 1
    for (const QJsonValue& v : watchLog.value("files").toArray()) {
        const QJsonObject o = v.toObject();
        const WatchArrival a{intOf(o.value("revision")), o.value("path").toString(), o.value("folder").toString(),
                             QDateTime::fromString(o.value("time").toString(), Qt::ISODateWithMs)};
        if (a.revision > 0 && a.revision <= d.watchRevision && !a.path.isEmpty()) d.watchLog << a;
    }
    std::sort(d.watchLog.begin(), d.watchLog.end(),
              [](const WatchArrival& a, const WatchArrival& b) { return a.revision < b.revision; });
    if (d.watchLog.size() > WatchFolders::kLogSize) d.watchLog.remove(0, d.watchLog.size() - WatchFolders::kLogSize);

    if (root.value("templateInfo").isObject()) {
        const QJsonObject o = root.value("templateInfo").toObject();
        TemplateInfo t;
        t.name = o.value("name").toString();
        t.description = o.value("description").toString();
        for (const QJsonValue& v : o.value("tags").toArray())
            if (const QString tag = v.toString().trimmed(); !tag.isEmpty() && !t.tags.contains(tag)) t.tags << tag;
        t.aspect = o.value("aspect").toString();
        d.templateInfo = t;
    }

    // A path stored relative ("media/a.mp4": a collected project, core/ProjectCollect.h, writes no absolute paths of
    // the machine it was made on) is relative to the project file, never to the working directory. Absolute paths of
    // any system ("C:/…" on Linux, "//server/…") stay as they are.
    if (!projectPath.isEmpty()) {
        const auto relativeHere = [](const QString& p) {
            const bool windows = (p.size() > 2 && p[0].isLetter() && p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
                                 || p.startsWith("\\\\") || p.startsWith("//");
            return !p.isEmpty() && !windows && !p.startsWith(':') && QDir::isRelativePath(p);
        };
        const auto here = [&](const QString& p) { return QDir::cleanPath(projectDir.absoluteFilePath(p)); };
        ProjectRefs::forEach(d, [&](QString& path, ProjectRefs::Kind) {
            if (relativeHere(path)) path = here(path);
        });
        QHash<QString, QString> keyed;
        for (auto it = missingAt.cbegin(); it != missingAt.cend(); ++it)
            keyed.insert(relativeHere(it.key()) ? here(it.key()) : it.key(), it.value());
        missingAt = keyed;
    }
    d.missingAt = missingAt;
    for (MediaInfo& m : d.media)
        if (MediaMark::dropStaleBeats(m))
            repaired(T("„%1“ ist jetzt eine andere Datei: ihr alter Takt wurde entfernt").arg(fileNameAnyOs(m.path)));
    *data = d;
    // Told, not silent: media paths with such characters point nowhere, and the next save keeps the replacement
    if (replaced && warning)
        *warning = T("Einige Zeichen der Projektdatei waren kein gültiges UTF-8 (z. B. Umlaute, die ein anderes Programm "
                     "anders gespeichert hat) und wurden durch „�“ ersetzt. Medien mit solchen Namen fehlen dann. "
                     "Speichern behält die Ersetzung; die Datei, wie sie war, bleibt als Sicherungskopie.");
    // Values a hand edit got wrong, repaired on reading: said too (the first few; the next save keeps the repair)
    if (t_textNumbers) repaired(T("Zahlen als Text („119“) wurden als Zahlen gelesen"));
    if (!repairs.isEmpty() && warning) {
        constexpr int kShown = 5;
        QStringList shown = repairs.mid(0, kShown);
        if (repairs.size() > kShown) shown << T("und %1 weitere").arg(repairs.size() - kShown);
        const QString text = T("Die Projektdatei wurde beim Lesen repariert: %1").arg(shown.join("; "));
        *warning = warning->isEmpty() ? text : *warning + " " + text;
    }
    return true;
}

bool save(const ProjectData& data, const QString& path, QString* error)
{
    // QSaveFile: write completely first, then rename -> never half a project file
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(toJson(data, path)) < 0 || !f.commit()) {
        if (error) *error = f.errorString();
        return false;
    }
    // Custom code all trusted in this run (written or confirmed by the user): remembered for this file, so it renders
    // when the file is opened again (core/CodeTrust.h). Untrusted code keeps the file unremembered.
    if (const QStringList codes = CodeTrust::codes(data);
        !codes.isEmpty() && CodeTrust::allTrusted(codes) && !CodeTrust::remembered(path, codes))
        CodeTrust::remember(path, codes);
    return true;
}

QString backupDir(const QString& projectPath)
{
    const QString root = QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("backups");
    if (projectPath.isEmpty()) return root;
    // Name + short hash of the path: projects of the same name in different folders do not get mixed up. The path
    // as a key (core/PathKey: one folder for "c:/x" and "C:/X" on Windows)
    const QFileInfo fi(projectPath);
    const auto hashOf = [](const QString& s) {
        return QString::fromLatin1(QCryptographicHash::hash(s.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
    };
    const QString dir = QDir(root).filePath(fi.completeBaseName() + "-" + hashOf(PathKey::of(projectPath)));
    // Folders made before the key folded the case (Windows): keep using them
    if (PathKey::kFoldCase && !QFileInfo::exists(dir)) {
        const QString old = QDir(root).filePath(fi.completeBaseName() + "-" + hashOf(fi.absoluteFilePath()));
        if (QFileInfo::exists(old)) return old;
    }
    return dir;
}

namespace {
// Backup copies old -> new. By modification time, not by name: the name carries local time, and at the
// autumn clock change (03:00 -> 02:00) new copies sorted before the old ones -> the newest were deleted
QStringList backupsOldestFirst(const QDir& dir)
{
    // Only the copies saved here: a link (to a device, to another file) is none of them
    QFileInfoList list = dir.entryInfoList({QString("*.%1").arg(Extension)}, QDir::Files | QDir::NoSymLinks);
    std::sort(list.begin(), list.end(), [](const QFileInfo& a, const QFileInfo& b) {
        const qint64 ta = a.lastModified().toMSecsSinceEpoch(), tb = b.lastModified().toMSecsSinceEpoch();
        return ta != tb ? ta < tb : a.fileName() < b.fileName();
    });
    QStringList names;
    for (const QFileInfo& fi : list) names << fi.fileName();
    return names;
}
} // namespace

QStringList backups(const QString& projectPath)
{
    const QDir dir(backupDir(projectPath));
    QStringList out;
    const QStringList names = backupsOldestFirst(dir);
    for (auto it = names.rbegin(); it != names.rend(); ++it) out << dir.filePath(*it);
    return out;
}

QString backup(const QString& projectPath, int keep)
{
    QFile current(projectPath);
    if (!current.open(QIODevice::ReadOnly)) return {}; // never saved yet
    QByteArray bytes = current.readAll();
    // Which project it is a copy of, as the first key (fromJson resolves relative paths against that project's
    // folder); the rest stays byte for byte. A file that is no JSON object is copied as it is.
    if (const qsizetype brace = bytes.indexOf('{');
        brace >= 0 && bytes.left(brace).trimmed().isEmpty() && !bytes.mid(brace + 1).trimmed().startsWith('}')
        && !bytes.contains("\"backupOf\"")) {
        const QByteArray name = QJsonDocument(QJsonArray{QFileInfo(projectPath).absoluteFilePath()}).toJson(QJsonDocument::Compact);
        bytes.insert(brace + 1, "\"backupOf\":" + name.mid(1, name.size() - 2) + ",");
    }
    const QDir dir(backupDir(projectPath));
    if (!QDir().mkpath(dir.path())) return {};
    QStringList existing = backupsOldestFirst(dir);
    if (!existing.isEmpty()) {
        QFile newest(dir.filePath(existing.last()));
        if (newest.open(QIODevice::ReadOnly) && newest.readAll() == bytes) return {};
    }
    // Timestamp without colons (Windows), with milliseconds: names sort chronologically
    QString target;
    for (QDateTime t = QDateTime::currentDateTime(); target.isEmpty() || QFileInfo::exists(target); t = t.addMSecs(1))
        target = dir.filePath(QString("%1.%2").arg(t.toString("yyyy-MM-dd HH-mm-ss-zzz"), Extension));
    // QSaveFile: a copy cut short (disk full) never lands - it would count as the newest and push out a good
    // one; old copies are only cleared away once the new one is complete
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit()) return {};
    existing = backupsOldestFirst(dir);
    for (int i = 0; i + keep < existing.size(); ++i) QFile::remove(dir.filePath(existing[i]));
    return target;
}

std::unique_ptr<QLockFile> lock(const QString& projectPath, int timeoutMs)
{
    // In the user's cache folder, not the temp folder: TMPDIR differs between programs of the same user (an AI
    // agent's sandbox, a shell in a container setup, the app started from the desktop) and two lock folders mean
    // no lock. (A lock beside the project would also hold across users and computers, see docs.)
    const QDir dir(QDir(AppPaths::writable(QStandardPaths::GenericCacheLocation)).filePath("schneidi/locks"));
    dir.mkpath(".");
    // One lock per FILE, not per spelling of its path: through a symlinked folder (~/Videos -> another disk) the
    // same project must get the same lock, or two writers each take their own and one's changes are lost. A file
    // not there yet: its folder resolved, the name as given.
    const QFileInfo fi(projectPath);
    QString real = fi.canonicalFilePath();
    if (real.isEmpty()) {
        const QString folder = QFileInfo(fi.absolutePath()).canonicalFilePath();
        real = folder.isEmpty() ? fi.absoluteFilePath() : QDir(folder).filePath(fi.fileName());
    }
    const QByteArray hash = QCryptographicHash::hash(PathKey::of(real).toUtf8(), QCryptographicHash::Sha1).toHex();
    auto l = std::make_unique<QLockFile>(dir.filePath(QString::fromLatin1(hash.left(16)) + ".lock"));
    // Stale only when its process is gone, never by age: a CLI write session holds the lock from loading to
    // saving, often longer than Qt's default 30 s. (Qt's own file lock keeps a held lock today, this does not
    // rely on it.)
    l->setStaleLockTime(0);
    if (!l->tryLock(timeoutMs)) return nullptr;
    return l;
}

QByteArray fingerprint(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1);
}

namespace {

// Every reference to an old path to its new one: clips' media here (an offline crop is converted once its file is
// known), every other file the project names by the one list (core/ProjectRefs: pool, compositing nodes, title
// textures, transition wipes, effect files, brand kit)
void redirect(ProjectData* data, const QHash<QString, QString>& moved)
{
    auto relinkTimeline = [&](Timeline& tl) {
        for (QVector<Track>* list : {&tl.video, &tl.audio})
            for (Track& t : *list)
                for (Clip& c : t.clips)
                    if (moved.contains(c.mediaPath)) {
                        c.mediaPath = moved.value(c.mediaPath);
                        // Crop of an old project opened while the file was offline: now its shape is known
                        if (c.cropOnFrame) convertCrop(c, QSizeF(data->format.width, data->format.height));
                    }
    };
    relinkTimeline(data->timeline);
    for (Sequence& s : data->sequences) relinkTimeline(s.timeline);
    ProjectRefs::forEach(*data, [&](QString& path, ProjectRefs::Kind kind) {
        if (kind != ProjectRefs::Kind::ClipMedia && kind != ProjectRefs::Kind::WatchFolder && moved.contains(path))
            path = moved.value(path);
    });
}

// Built-in effect sounds (op 'sfx') live in the cache: made again when they are missing (core/SfxSynth)
void restoreBuiltinSounds(ProjectData* data)
{
    QHash<QString, QString> moved;
    for (const QString& p : missingMedia(*data))
        if (const QString now = SfxSynth::restoreCachedFile(p); !now.isEmpty()) moved.insert(p, now);
    if (!moved.isEmpty()) redirect(data, moved);
}

} // namespace

bool load(const QString& path, ProjectData* data, QString* error, QString* warning, bool preferBundledFiles)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = f.errorString();
        return false;
    }
    // At most 256 MB (a project with 100000 clips has 6): a device or an endless pipe named as the project or lying
    // among its backups (/dev/zero) was read until memory ran out
    constexpr qint64 kMaxBytes = 256ll << 20;
    const QByteArray bytes = f.read(kMaxBytes + 1);
    if (bytes.size() > kMaxBytes) {
        if (error) *error = T("Keine gültige schneidi-Projektdatei."); // (more than any project)
        return false;
    }
    if (!fromJson(bytes, path, data, error, warning, preferBundledFiles)) return false;
    restoreBuiltinSounds(data);
    CodeTrust::admit(path, CodeTrust::codes(*data)); // custom code of a file the user trusted renders again
    return true;
}

QStringList missingEffects(const ProjectData& data)
{
    QSet<QString> out;
    auto scan = [&](const Timeline& tl) {
        for (const auto* tracks : {&tl.video, &tl.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips)
                    for (const EffectInstance& e : c.effects)
                        if (!EffectRegistry::find(e.effectId)) out << e.effectId;
    };
    scan(data.timeline);
    for (const Sequence& s : data.sequences) scan(s.timeline);
    QStringList list(out.begin(), out.end());
    list.sort();
    return list;
}

QStringList missingMedia(const ProjectData& data)
{
    QStringList missing;
    for (const MediaInfo& m : data.media)
        if (!QFileInfo::exists(m.path)) missing << m.path;
    return missing;
}

QSet<QString> usedFiles(const ProjectData& data)
{
    // Everything that renders or plays reads its files through the one list (core/ProjectRefs); brand kit files count
    // as used (an intro is no less needed for being outside the timelines)
    QSet<QString> used;
    ProjectData copy = data; // forEach may change paths: walked on a copy
    ProjectRefs::forEach(copy, [&](QString& path, ProjectRefs::Kind kind) {
        if (kind != ProjectRefs::Kind::PoolMedia && kind != ProjectRefs::Kind::WatchFolder) used.insert(path);
    });
    return used;
}

QStringList unusedMedia(const ProjectData& data)
{
    const QSet<QString> used = usedFiles(data);
    QStringList out;
    for (const MediaInfo& m : data.media)
        if (!used.contains(m.path)) out << m.path;
    return out;
}

void applyRelink(ProjectData* data, const QHash<QString, QString>& moved, const QHash<QString, MediaInfo>& probed)
{
    if (moved.isEmpty()) return;
    redirect(data, moved);
    // The files found may have other streams than the ones lost: the media list learns them, routing to channels
    // a stream lacks now is dropped
    QHash<QString, int> media; // new path -> its entry
    for (int i = 0; i < data->media.size(); ++i) media.insert(data->media[i].path, i);
    QSet<QString> fitted;
    for (const QString& now : moved) {
        const auto it = media.constFind(now);
        if (it == media.cend()) continue;
        MediaInfo& m = data->media[*it];
        if (const qint64 size = QFileInfo(now).size(); size > 0) m.fileSize = size;
        const auto p = probed.constFind(now);
        if (p == probed.cend() || !p->hasAudio) continue; // not probed, unreadable or no sound: nothing known to fit to
        m.hasAudio = true;
        m.audioStreams = p->audioStreams;
        fitted.insert(now);
    }
    const auto fit = [&](Timeline& tl) {
        for (Track& t : tl.audio)
            for (Clip& c : t.clips)
                if (fitted.contains(c.mediaPath)) {
                    const MediaInfo& m = data->media[media.value(c.mediaPath)];
                    // A stream the file found does not have (a camera file's second stream, found as a file with
                    // one): its first stream, else the clip would play silence
                    if (c.audioStream >= m.audioStreamCount()) c.audioStream = 0;
                    fitSourceChannels(c, m);
                }
    };
    fit(data->timeline);
    for (Sequence& s : data->sequences) fit(s.timeline);
}

int relink(ProjectData* data, const QString& searchDir, const std::function<MediaInfo(const QString&)>& probe)
{
    QVector<MediaInfo> missing;
    QSet<QString> taken;
    for (const MediaInfo& m : data->media) {
        taken.insert(m.path);
        if (!QFileInfo::exists(m.path)) missing << m;
    }
    if (missing.isEmpty()) return 0;
    const Relink::Result found = Relink::search(missing, taken, {Relink::Root{searchDir, Relink::kFolderDepth}},
                                                Relink::Mode::Folder, Relink::kFolderLimits, probe);
    applyRelink(data, found.moved, found.probed);
    return found.moved.size();
}

int relinkNear(ProjectData* data, const std::function<MediaInfo(const QString&)>& probe)
{
    QVector<MediaInfo> missing;
    QSet<QString> taken;
    QStringList paths;
    for (const MediaInfo& m : data->media) {
        taken.insert(m.path);
        if (!QFileInfo::exists(m.path)) {
            missing << m;
            paths << m.path;
        }
    }
    if (missing.isEmpty()) return 0;
    const Relink::Result found = Relink::search(missing, taken, Relink::nearRoots(paths), Relink::Mode::Near,
                                                Relink::kNearLimits, probe);
    applyRelink(data, found.moved, found.probed);
    return found.moved.size();
}

QString fileNameAnyOs(const QString& path)
{
    const qsizetype sep = std::max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
    return path.mid(sep + 1);
}

} // namespace ProjectFile
