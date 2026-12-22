// SPDX-License-Identifier: AGPL-3.0-only
// Impact hints of `check` (core/ExportCheck.h): every shot framed the same, strong moments without a sound, more text
// than the picture needs
#include "core/ExportCheck.h"

#include "core/I18n.h"
#include "core/Keyframes.h"

#include <QJsonArray>

#include <algorithm>
#include <cmath>

namespace ExportCheck {

namespace {

constexpr double kBoxInFrame = 0.92; // a zoomed figure keeps a little air
constexpr double kMaxStep = 1.8, kMinStep = 1.15; // a zoom step per op: less than kMinStep is not seen
constexpr int kMaxMoments = 3;
constexpr double kNearSound = 0.15, kMomentsApart = 1.5; // s (kMomentsApart: the spacing the sfx op keeps)
constexpr double kTextTime = 0.45, kTextShots = 0.5;
constexpr int kNamedTitles = 6, kTitleChars = 30;

// The whole source picture as it lies in the frame at clip frame t, in frame pixels (y down), before the crop
QRectF picture(const HintShot& s, const ProjectFormat& f, int t)
{
    const double W = f.width, H = f.height;
    const double fit = std::min(W / s.source.width(), H / s.source.height());
    const ClipTransform& tr = s.clip.transform;
    const auto at = [&](AnimParam p, double plain) {
        return tr.transformOn ? Keys::valueAt(s.clip, p, t) : plain;
    };
    const double w = s.source.width() * fit * at(AnimParam::ZoomX, 1);
    const double h = s.source.height() * fit * at(AnimParam::ZoomY, 1);
    return {(W - w) / 2 + at(AnimParam::PosX, 0), (H - h) / 2 - at(AnimParam::PosY, 0), w, h};
}

double areaOfFigure(const HintShot& s, const ProjectFormat& f)
{
    // Keyframes and accents count: the middle one of start, middle and end
    const int last = std::max(0, s.clip.length() - 1);
    double a[3];
    int k = 0;
    for (int t : {0, last / 2, last}) {
        const QRectF r = shownFigure(s, f, t);
        a[k++] = r.width() * r.height();
    }
    std::sort(a, a + 3);
    return a[1];
}

struct Closer {
    double step = 0; // zoom factor, 0 = none possible
    QJsonObject op;
};

Closer closer(const HintShot& s, const ProjectFormat& f)
{
    const Clip& c = s.clip;
    const ClipTransform& tr = c.transform;
    // Never over someone's own movement, crop or rotation
    if (Keys::hasTransform(c) || Keys::hasCrop(c) || tr.hasCrop() || tr.hasTilt() || !tr.transformOn || tr.rotation != 0)
        return {};
    const double W = f.width, H = f.height;
    const double fit = std::min(W / s.source.width(), H / s.source.height());
    const double upscale = fit * std::max(tr.zoomX, tr.zoomY);
    const QRectF now = picture(s, f, 0);
    double step = std::min({kMaxStep, std::max(kMaxUpscale, upscale * kSoftFactor) / upscale,
                            kBoxInFrame * W / (s.figure.width() * now.width()),
                            kBoxInFrame * H / (s.figure.height() * now.height())});
    step = std::floor(step * 100) / 100;
    if (step < kMinStep) return {};
    const double zx = std::round(tr.zoomX * step * 1000) / 1000, zy = std::round(tr.zoomY * step * 1000) / 1000;
    const double w = s.source.width() * fit * zx, h = s.source.height() * fit * zy;
    // The figure's middle into the frame's middle, the picture still covering what it covers
    const double roomX = std::max(0.0, (w - W) / 2), roomY = std::max(0.0, (h - H) / 2);
    const double x = std::clamp(-(s.figure.center().x() - 0.5) * w, -roomX, roomX);
    const double y = std::clamp((s.figure.center().y() - 0.5) * h, -roomY, roomY);
    QJsonObject op{{"op", "transform"}, {"clips", QJsonArray{c.id}}};
    if (zx == zy) op["zoom"] = zx;
    else op["zoom_x"] = zx, op["zoom_y"] = zy;
    op["x"] = std::trunc(x);
    op["y"] = std::trunc(y);
    return {step, op};
}

QString seconds(int frame, const ProjectFormat& f) { return QString::number(frame / f.rate.fps(), 'f', 2) + 's'; }

} // namespace

QRectF shownFigure(const HintShot& s, const ProjectFormat& f, int t)
{
    if (s.figure.isEmpty() || s.source.isEmpty() || f.width <= 0 || f.height <= 0) return {};
    const QRectF p = picture(s, f, t);
    const QRectF box(p.x() + s.figure.x() * p.width(), p.y() + s.figure.y() * p.height(), s.figure.width() * p.width(),
                     s.figure.height() * p.height());
    const QRectF seen = box.intersected(QRectF(0, 0, f.width, f.height));
    return {seen.x() / f.width, seen.y() / f.height, seen.width() / f.width, seen.height() / f.height};
}

std::optional<Hint> framingSame(const QVector<HintShot>& shots, const ProjectFormat& f)
{
    QVector<double> area;
    for (const HintShot& s : shots) area << areaOfFigure(s, f);
    // The longest series of small figures whose sizes (sides) stay within kSameSize
    int from = 0, count = 0;
    double low = 0, high = 0;
    for (int i = 0; i < shots.size(); ++i) {
        double lo = 1, hi = 0;
        int j = i;
        for (; j < shots.size() && area[j] > 0 && area[j] < kSmallFigure; ++j) {
            const double side = std::sqrt(area[j]);
            if (std::max(hi, side) > std::min(lo, side) * kSameSize) break;
            lo = std::min(lo, side), hi = std::max(hi, side);
        }
        if (j - i > count) from = i, count = j - i, low = lo, high = hi;
    }
    if (count < kSameShots) return std::nullopt;

    QVector<std::pair<int, Closer>> can;
    for (int i = from; i < from + count; ++i)
        if (const Closer c = closer(shots[i], f); c.step > 0) can << std::pair{i, c};
    std::stable_sort(can.begin(), can.end(), [](const auto& a, const auto& b) { return a.second.step > b.second.step; });
    Hint h{"framing_same", {}, {}};
    int first = -1;
    for (const auto& [i, c] : can) {
        if (h.ops.size() == 2) break;
        if (first >= 0 && std::abs(i - first) < 2) continue; // not two neighbours: the change is between them
        first = i;
        h.ops << c.op;
    }
    h.message = T("%1 Einstellungen in Folge ab %2 zeigen die Figur fast gleich klein (%3–%4 % der Bildseite): Größe "
                  "wechseln, 1–2 näher heran")
                    .arg(count)
                    .arg(seconds(shots[from].clip.start, f))
                    .arg(std::lround(low * 100))
                    .arg(std::lround(high * 100));
    return h;
}

std::optional<Hint> actionSilent(const QVector<HintMoment>& moments, const QVector<int>& soundStarts,
                                 double audibleShare, const ProjectFormat& f)
{
    if (audibleShare > kAudibleShare) return std::nullopt;
    const double fps = f.rate.fps();
    QVector<HintMoment> strong;
    for (const HintMoment& m : moments)
        if (m.known || (m.peak >= kStrongPeak && m.peak >= 2 * m.typical)) strong << m;
    std::stable_sort(strong.begin(), strong.end(), [](const HintMoment& a, const HintMoment& b) {
        return a.known != b.known ? a.known : a.peak > b.peak;
    });
    QVector<int> at;
    for (const HintMoment& m : strong) {
        if (at.size() == kMaxMoments) break;
        if (m.ownSound) continue;
        const bool heard = std::any_of(soundStarts.begin(), soundStarts.end(),
                                       [&](int s) { return std::abs(s - m.frame) <= kNearSound * fps; });
        const bool close = std::any_of(at.begin(), at.end(),
                                       [&](int s) { return std::abs(s - m.frame) < kMomentsApart * fps; });
        if (!heard && !close) at << m.frame;
    }
    if (at.isEmpty()) return std::nullopt;
    std::sort(at.begin(), at.end());
    QJsonArray times;
    QStringList said;
    for (int x : at) times << seconds(x, f), said << seconds(x, f);
    return Hint{"action_silent",
                T("Starke Bewegung ohne Geräusch bei %1: Treffer, Schuss oder Sturz hörbar machen")
                    .arg(said.join(", ")),
                {QJsonObject{{"op", "sfx"}, {"at", times}, {"kind", "hit"}}}};
}

QVector<Clip> mainShots(const Timeline& tl, int from, int to)
{
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        QVector<Clip> out;
        for (const Clip& c : t.clips)
            if (c.enabled && c.kind == ClipKind::Media && c.start < to && c.end() > from) out << c;
        if (out.isEmpty()) continue;
        std::sort(out.begin(), out.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
        return out;
    }
    return {};
}

std::optional<Hint> textMuch(const Timeline& tl, int from, int to, const ProjectFormat& f)
{
    QVector<Clip> titles;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips)
            if (c.enabled && c.kind == ClipKind::Title && !c.title.text.trimmed().isEmpty() && c.start < to
                && c.end() > from)
                titles << c;
    }
    if (titles.size() < 2 || to <= from) return std::nullopt; // one standing name or mark is no flood of text
    std::sort(titles.begin(), titles.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
    int shown = 0, until = from;
    for (const Clip& c : titles) {
        const int a = std::max(until, c.start), b = std::min(to, c.end());
        if (b > a) shown += b - a, until = b;
    }
    const double share = double(shown) / (to - from);
    const QVector<Clip> shots = mainShots(tl, from, to);
    const int moment = std::max(1, int(std::lround(0.25 * f.rate.fps()))); // a title running over a cut counts once
    int titled = 0;
    for (const Clip& s : shots)
        titled += std::any_of(titles.begin(), titles.end(), [&](const Clip& c) {
            return std::min(c.end(), s.end()) - std::max(c.start, s.start) >= std::min(moment, s.length());
        });
    const bool onShots = shots.size() >= kSameShots && titled > kTextShots * shots.size();
    if (share <= kTextTime && !onShots) return std::nullopt;

    QStringList names;
    for (const Clip& c : titles) {
        QString text = c.title.text.simplified();
        if (text.size() > kTitleChars) text = text.left(kTitleChars) + QStringLiteral("…");
        if (!names.contains(text)) names << text;
    }
    const int more = std::max(0, int(names.size()) - kNamedTitles);
    names = names.mid(0, kNamedTitles);
    if (more > 0) names << QStringLiteral("+%1").arg(more);
    return Hint{"text_much",
                T("Viel Text (%1 % der Zeit, %2 von %3 Einstellungen): „%4“ – streiche, was das Bild schon zeigt")
                    .arg(std::lround(share * 100))
                    .arg(titled)
                    .arg(shots.size())
                    .arg(names.join(QStringLiteral("“, „"))),
                {}};
}

} // namespace ExportCheck
