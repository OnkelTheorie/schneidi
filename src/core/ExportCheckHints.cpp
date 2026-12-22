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

constexpr double kAimHeight = 0.25; // a close-up aims this far down the moving area (head, chest)
constexpr int kListedShots = 8, kTitleLetters = 3;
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

// Can the template aim at this clip? Not over someone's own crop or rotation
bool plain(const Clip& c)
{
    const ClipTransform& tr = c.transform;
    return !Keys::hasCrop(c) && !tr.hasCrop() && !tr.hasTilt() && tr.transformOn && tr.rotation == 0
           && !Keys::animated(c, AnimParam::Rotation);
}

QJsonObject closeUp(const HintShot& s, const ProjectFormat& f)
{
    const double W = f.width, H = f.height;
    const double fit = std::min(W / s.source.width(), H / s.source.height());
    const double w = s.source.width() * fit * kCloseUp, h = s.source.height() * fit * kCloseUp;
    const double u = s.figure.center().x(), v = s.figure.y() + kAimHeight * s.figure.height();
    const double roomX = std::max(0.0, (w - W) / 2), roomY = std::max(0.0, (h - H) / 2);
    return {{"op", "transform"},
            {"clips", QJsonArray{s.clip.id}},
            {"zoom", kCloseUp},
            {"x", std::round(std::clamp(-(u - 0.5) * w, -roomX, roomX))},
            {"y", std::round(std::clamp((v - 0.5) * h, -roomY, roomY))},
            {"why", "framing_same: a starting value, check with frames before and after"}};
}

QString seconds(int frame, const ProjectFormat& f) { return QString::number(frame / f.rate.fps(), 'f', 2) + 's'; }

// Does the title stand on a picture for at least half its time? (If not, it is a card of its own: a chapter title.)
bool onPicture(const Timeline& tl, const Clip& title)
{
    QVector<std::pair<int, int>> spans;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips)
            if (c.enabled && c.kind == ClipKind::Media && c.start < title.end() && c.end() > title.start)
                spans << std::pair{std::max(c.start, title.start), std::min(c.end(), title.end())};
    }
    std::sort(spans.begin(), spans.end());
    int covered = 0, until = title.start;
    for (const auto& [a, b] : spans)
        if (b > std::max(a, until)) covered += b - std::max(a, until), until = b;
    return 2 * covered >= title.length();
}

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
    for (const HintShot& s : shots)
        area << (s.figure.width() * s.figure.height() < kMinFigure ? 0 : areaOfFigure(s, f));
    // The longest series of small figures; shots nothing is known about are passed over
    QVector<int> series, run;
    for (int i = 0; i < shots.size(); ++i) {
        if (area[i] >= kSmallFigure) run.clear();
        else if (area[i] > 0) run << i;
        if (run.size() > series.size()) series = run;
    }
    const int count = series.size();
    if (count < kSameShots) return std::nullopt;

    // The template: a clip without movement of its own, then the one whose figure shows largest (most to see in it)
    int best = -1;
    const auto rank = [&](int i) { return std::pair{!Keys::hasTransform(shots[i].clip), area[i]}; };
    for (int i : series)
        if (plain(shots[i].clip) && (best < 0 || rank(i) > rank(best))) best = i;
    QStringList named;
    for (int i : series.mid(0, kListedShots))
        named << QStringLiteral("%1 (%2)").arg(shots[i].clip.id).arg(seconds(shots[i].clip.start, f));
    if (count > kListedShots) named << QStringLiteral("…");
    Hint h{"framing_same",
           T("%1 Einstellungen zeigen die Figur gleich klein (Clips %2): mach 1–2 davon zur echten "
             "Nahaufnahme (Kopf, Brust, Hand, Waffe: Zoom 2–3, die Figur darf angeschnitten sein) und vielleicht eine "
             "deutlich weiter – such die Stelle zuerst in einem `frames`-Bild")
               .arg(count)
               .arg(named.join(QStringLiteral(", "))),
           {}};
    if (best >= 0) h.ops << closeUp(shots[best], f);
    return h;
}

std::optional<Hint> actionSilent(const QVector<HintMoment>& moments, const QVector<int>& soundStarts,
                                 double audibleShare, const ProjectFormat& f)
{
    if (audibleShare > kAudibleShare) return std::nullopt;
    const double fps = f.rate.fps();
    QVector<HintMoment> strong;
    for (const HintMoment& m : moments)
        if (m.known || (m.peak >= kStrongPeak && m.peak >= kBurst * m.typical && m.area <= kCameraArea)) strong << m;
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
    const int first = at.first(); // the known or strongest one
    std::sort(at.begin(), at.end());
    QStringList said;
    for (int x : at) said << seconds(x, f);
    return Hint{"action_silent",
                T("Starke Bewegung ohne Geräusch bei %1: sieh dir diese Bilder an – trifft, schießt oder landet dort "
                  "etwas, leg ein Geräusch darauf")
                    .arg(said.join(", ")),
                {QJsonObject{{"op", "sfx"},
                             {"at", QJsonArray{seconds(first, f)}},
                             {"kind", "hit"},
                             {"why", "action_silent: only if something hits, fires or lands there"}}}};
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
            if (c.enabled && c.kind == ClipKind::Title && c.title.text.trimmed().size() >= kTitleLetters && c.start < to
                && c.end() > from && onPicture(tl, c))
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
                    .arg(names.join(QStringLiteral(", "))),
                {}};
}

} // namespace ExportCheck
