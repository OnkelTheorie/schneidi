// SPDX-License-Identifier: AGPL-3.0-only
#include "core/ExportCheck.h"

#include "core/Captions.h"
#include "core/Chapters.h"
#include "core/CompGraph.h"
#include "core/CompTrack.h"
#include "core/EffectRegistry.h"
#include "core/Generators.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Loudness.h"
#include "core/MediaAspect.h"
#include "core/PathKey.h"
#include "core/Reframe.h"
#include "core/Retime.h"
#include "core/Shapes.h"
#include "core/Drawing.h"
#include "core/TimelineOps.h"

#include <QDir>
#include <QFileInfo>
#include <QDateTime>
#include <QMutex>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QFont>
#include <QFontMetricsF>
#include <QRectF>
#include <QSet>

#include <algorithm>
#include <climits>
#include <cmath>

namespace ExportCheck {

namespace {

QString num(double v, int decimals = 1) { return QString::number(v, 'f', decimals).replace('.', I18n::decimalPoint()); }

Issue issue(Severity s, const char* check, const QString& message, int from = -1, int to = -1, int clip = 0)
{
    return {s, QString::fromLatin1(check), message, from, to, clip};
}

double area(const QRectF& r) { return r.isEmpty() ? 0.0 : r.width() * r.height(); }

QFontMetricsF metrics(const TitleStyle& s, double size)
{
    QFont font(s.fontFamily());
    font.setPixelSize(std::max(1, int(std::lround(size))));
    font.setBold(s.bold);
    font.setItalic(s.italic);
    return QFontMetricsF(font);
}

// Box and outline grow the visible block
QRectF grown(QRectF r, const TitleStyle& s)
{
    const double g = (s.boxOn ? std::max(0.0, s.boxPad) : 0.0) + (s.outlineOn ? std::max(0.0, s.outlineWidth) : 0.0);
    return r.adjusted(-g, -g, g, g);
}

// Text block of a title at clip frame t in project pixels, as the timeline builder draws it (titleCut: lines as wide
// as the widest, centred on the title position; then the clip's zoom around the picture centre and its position;
// rotation left out)
QRectF titleBlock(const Clip& c, double t, double W, double H)
{
    const TitleStyle& s = c.title;
    QRectF r;
    if (s.isProgress()) { // the whole bar (it fills up to there)
        r = Generators::progressTrack(s, W, H);
    } else if (s.isCode()) { // where its script draws is not known here: the whole picture
        r = QRectF(0, 0, W, H);
    } else if (s.isDrawing()) { // the strokes with their width, where they were drawn (a tracker left out)
        r = Drawing::bounds(Drawing::place(c, t, W, H));
    } else if (s.isShape()) { // the outline with stroke and shadow, where it was placed (a tracker left out)
        r = Shapes::bounds(s, Shapes::placed(s.shape, Shapes::placeAt(c, t, W, H), nullptr, 1.0));
    } else {
        const QFontMetricsF fm = metrics(s, std::max(1.0, Keys::valueAt(c, AnimParam::TitleSize, t)));
        const QStringList lines = (s.isCounter() ? Generators::counterWidest(s, fm) : s.text).split('\n');
        double w = 1;
        for (const QString& line : lines) w = std::max(w, fm.horizontalAdvance(line));
        const double h = fm.lineSpacing() * lines.size();
        const double cx = W / 2 + Keys::valueAt(c, AnimParam::TitlePosX, t);
        const double cy = H / 2 - Keys::valueAt(c, AnimParam::TitlePosY, t);
        r = grown(QRectF(cx - w / 2, cy - h / 2, w, h), s);
    }
    if (Keys::hasTransform(c)) {
        const double zx = Keys::valueAt(c, AnimParam::ZoomX, t), zy = Keys::valueAt(c, AnimParam::ZoomY, t);
        const double x = Keys::valueAt(c, AnimParam::PosX, t), y = Keys::valueAt(c, AnimParam::PosY, t);
        const auto map = [&](QPointF p) { return QPointF((W - W * zx) / 2 + x + p.x() * zx, (H - H * zy) / 2 - y + p.y() * zy); };
        r = QRectF(map(r.topLeft()), map(r.bottomRight())).normalized();
    }
    return r;
}

// Subtitle lines wrapped at 90 % of the picture width like the timeline builder (wrapSubtitle), block bottom posY
// above the picture's bottom edge
QRectF subtitleBlock(const TitleStyle& s, const QString& text, double W, double H)
{
    const double maxWidth = W * 0.9;
    const QFontMetricsF fm = metrics(s, std::max(1.0, s.size));
    int lines = 0;
    double w = 1;
    for (const QString& para : text.trimmed().split('\n')) {
        QString line;
        const auto flush = [&] {
            w = std::max(w, fm.horizontalAdvance(line));
            ++lines;
        };
        for (const QString& word : para.split(' ', Qt::SkipEmptyParts)) {
            const QString candidate = line.isEmpty() ? word : line + ' ' + word;
            if (!line.isEmpty() && fm.horizontalAdvance(candidate) > maxWidth) {
                flush();
                line = word;
            } else {
                line = candidate;
            }
        }
        flush();
    }
    const double h = fm.lineSpacing() * lines, bottom = std::clamp(H - s.posY, 1.0, H);
    return grown(QRectF(W / 2 + s.posX - w / 2, bottom - h, w, h), s);
}

// Word captions as the picture engine lays them out (Renderer::captionLayer): uppercase when set, lines at
// Captions::lineWidth with room for the highlighted word grown; word by word only the widest word (at the pop's
// overshoot)
QRectF captionBlock(const TitleStyle& s, const CaptionStyle& c, const QString& text, double W, double H)
{
    QStringList words = Captions::words(text);
    if (c.uppercase)
        for (QString& w : words) w = w.toUpper();
    const QFontMetricsF fm = metrics(s, std::max(1.0, s.size));
    QVector<double> widths;
    double widest = 0;
    for (const QString& w : words) widths << fm.horizontalAdvance(w), widest = std::max(widest, widths.last());
    double w = 1;
    int lines = 1;
    if (c.mode == CaptionMode::Word) {
        w = std::max(w, widest * 1.08);
    } else {
        const double grow = widest * (std::max(1.0, c.highlightScale) - 1), space = fm.horizontalAdvance(QLatin1Char(' '));
        const QVector<int> starts = Captions::lineStarts(widths, space, Captions::lineWidth(QSize(int(W), int(H))) - grow,
                                                         c.maxWordsPerLine);
        lines = std::max(1, int(starts.size()));
        for (int l = 0; l < starts.size(); ++l) {
            const int end = l + 1 < starts.size() ? starts[l + 1] : int(widths.size());
            double lw = 0;
            for (int i = starts[l]; i < end; ++i) lw += (i > starts[l] ? space : 0.0) + widths[i];
            w = std::max(w, lw + grow);
        }
    }
    const double h = fm.lineSpacing() * lines, bottom = std::clamp(H - s.posY, 1.0, H);
    return grown(QRectF(W / 2 + s.posX - w / 2, bottom - h, w, h), s);
}

enum class Zone { None, Bottom, Right, Top, Outside };

// The covered part of a text block and the zone that covers most of it
QPair<double, Zone> covered(const QRectF& r, double W, double H, const Options& o)
{
    const double total = area(r);
    if (total <= 0) return {0.0, Zone::None};
    const QRectF frame(0, 0, W, H);
    const double bottomY = H * (1 - o.safeBottom);
    const QVector<QPair<Zone, double>> parts{
        {Zone::Outside, total - area(r.intersected(frame))},
        {Zone::Bottom, area(r.intersected(QRectF(0, bottomY, W, H - bottomY)))},
        {Zone::Top, area(r.intersected(QRectF(0, 0, W, H * o.safeTop)))},
        {Zone::Right, area(r.intersected(QRectF(W * (1 - o.safeRight), H * o.safeRightFrom, W * o.safeRight,
                                                std::max(0.0, bottomY - H * o.safeRightFrom))))}};
    double sum = 0, best = 0;
    Zone zone = Zone::None;
    for (const auto& [z, a] : parts) {
        sum += a;
        if (a > best) {
            best = a;
            zone = z;
        }
    }
    return {std::min(1.0, sum / total), zone};
}

QString zoneMessage(Zone z, const QString& what, bool several = false)
{
    switch (z) {
    case Zone::Bottom:
        return (several ? T("%1 liegen unten, wo TikTok, Reels und Shorts Beschreibung und Knöpfe zeigen – höher setzen "
                            "(etwa 25–35 % über dem unteren Rand)")
                        : T("%1 liegt unten, wo TikTok, Reels und Shorts Beschreibung und Knöpfe zeigen – höher setzen "
                            "(etwa 25–35 % über dem unteren Rand)"))
            .arg(what);
    case Zone::Right:
        return (several ? T("%1 reichen rechts unter die Knöpfe von TikTok, Reels und Shorts – schmaler machen oder "
                            "weiter nach links setzen")
                        : T("%1 reicht rechts unter die Knöpfe von TikTok, Reels und Shorts – schmaler machen oder "
                            "weiter nach links setzen"))
            .arg(what);
    case Zone::Top:
        return (several ? T("%1 liegen oben unter der Leiste von TikTok, Reels und Shorts – tiefer setzen")
                        : T("%1 liegt oben unter der Leiste von TikTok, Reels und Shorts – tiefer setzen"))
            .arg(what);
    case Zone::Outside:
    case Zone::None: break;
    }
    return (several ? T("%1 ragen aus dem Bild") : T("%1 ragt aus dem Bild")).arg(what);
}

// "A1" or "A1 (Spielton)"
QString audioTrackLabel(const Timeline& tl, int i)
{
    const QString shortName = trackShortName(TrackRef{TrackKind::Audio, i});
    const QString name = tl.audio[i].name.trimmed();
    return name.isEmpty() || name.compare(shortName, Qt::CaseInsensitive) == 0 ? shortName
                                                                                : QString("%1 (%2)").arg(shortName, name);
}

bool covers(const Track& t, int frame)
{
    return std::any_of(t.clips.begin(), t.clips.end(),
                       [frame](const Clip& c) { return c.enabled && c.start <= frame && frame < c.end(); });
}

bool nameHas(const QString& name, std::initializer_list<const char*> words)
{
    const QString n = name.toLower();
    return std::any_of(words.begin(), words.end(), [&n](const char* w) { return n.contains(QString::fromUtf8(w)); });
}

bool isMusicTrackName(const QString& name)
{
    return nameHas(name, {"music", "musik", "musique", "música", "musica", "muzyk", "музык", "song", "bgm", "soundtrack"});
}

bool isSfxTrack(const Track& t) { return t.name.startsWith(QLatin1String("SFX"), Qt::CaseInsensitive); } // also "SFX 2" …

bool isMusicClip(const Track& t, const Clip& c)
{
    if (c.kind != ClipKind::Media || c.mediaPath.isEmpty()) return false;
    return isMusicTrackName(t.name) || QFileInfo(c.mediaPath).fileName().startsWith(QLatin1String("music-bed-"));
}

// A heard music clip plays both frames from - 1 and from (a loop seam or an overlap: the music does not stop there)
bool musicGoesOn(const Timeline& tl, int from)
{
    const bool solo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& t) { return t.solo; });
    for (const Track& t : tl.audio) {
        if (t.muted || (solo && !t.solo)) continue;
        for (const Clip& c : t.clips)
            if (c.enabled && c.start <= from - 1 && c.end() > from && isMusicClip(t, c)) return true;
    }
    return false;
}

bool isSpeechClip(const Clip& c, const QVector<MediaInfo>& media)
{
    if (c.kind != ClipKind::Media || c.mediaPath.isEmpty()) return false;
    const QFileInfo fi(c.mediaPath);
    const QString dir = fi.dir().dirName();
    if (fi.fileName().startsWith(QLatin1String("speech-")) && (dir.endsWith(QLatin1String("-tts")) || dir == QLatin1String("tts")))
        return true;
    for (const MediaInfo& m : media) {
        if (!PathKey::same(m.path, c.mediaPath)) continue;
        if (const MediaTranscript* tr = m.transcript(c.audioStream))
            return std::any_of(tr->words.begin(), tr->words.end(),
                               [](const TranscriptWord& w) { return !w.text.trimmed().isEmpty(); });
        break;
    }
    return false;
}

// Merged [from, to) ranges covered by visible picture inside [lo, hi)
QVector<QPair<int, int>> pictureCoverage(const Timeline& tl, int lo, int hi)
{
    QVector<QPair<int, int>> ranges;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips)
            if (c.enabled && !c.isAdjustment() && c.end() > lo && c.start < hi) ranges.append({std::max(lo, c.start), std::min(hi, c.end())});
    }
    std::sort(ranges.begin(), ranges.end());
    QVector<QPair<int, int>> merged;
    for (const auto& r : ranges) {
        if (!merged.isEmpty() && r.first <= merged.last().second) merged.last().second = std::max(merged.last().second, r.second);
        else merged.append(r);
    }
    return merged;
}

} // namespace

const char* severityId(Severity s)
{
    switch (s) {
    case Severity::Error: return "error";
    case Severity::Warning: return "warning";
    case Severity::Info: return "info";
    }
    return "info";
}

int soundEnd(int from, int to, const ProjectFormat& f, QVector<Issue>* issues)
{
    const int limit = int(std::min<double>(kMaxSoundHours * 3600 * f.rate.fps(), double(INT_MAX)));
    if (int64_t(to) - from <= limit) return to;
    const int end = from + limit;
    if (issues)
        *issues << issue(Severity::Warning, "sound_check_limited",
                         T("Ton nur in den ersten %1 Stunden geprüft: der Bereich ist %2 Stunden lang (ein Clip sehr "
                           "weit hinten auf der Zeitleiste?)")
                             .arg(num(kMaxSoundHours, 0), num((int64_t(to) - from) / f.rate.fps() / 3600, 0)),
                         end, to);
    return end;
}

QVector<Issue> length(int from, int to, const ProjectFormat& f, const Options& o)
{
    // Longer than the platform takes as a short (Options::platform)
    const double seconds = (to - from) / f.rate.fps();
    if (o.maxLengthS <= 0 || seconds <= o.maxLengthS + 0.5 / f.rate.fps()) return {};
    return {issue(Severity::Warning, "too_long",
                  T("Zu lang für %1: %2 s, höchstens %3 s").arg(o.platform, num(seconds), num(o.maxLengthS, 0)), from,
                  to)};
}

QVector<Issue> chapters(const Timeline& tl, int from, int to, const ProjectFormat& f)
{
    const QVector<Chapters::Chapter> list = Chapters::forRange(tl, from, to, f.rate.fps());
    if (list.isEmpty()) return {};
    const QStringList problems = Chapters::youtubeProblems(list);
    if (problems.isEmpty()) return {};
    return {issue(Severity::Info, "chapters_youtube",
                  T("Kapitel: YouTube zeigt sie so nicht an – %1").arg(problems.join(' ')), from, to)};
}

QVector<Issue> timeline(const Timeline& tl, int from, int to, const ProjectFormat& f, const Options& o)
{
    QVector<Issue> out;
    if (to <= from) return out;
    const double fps = f.rate.fps();

    out += length(from, to, f, o);
    // Vertical but no 9:16: the platforms for vertical video (TikTok, Reels, Shorts) add bars or crop
    if (const QSize want = verticalNot916(f); want.isValid())
        out << issue(Severity::Warning, "aspect",
                     T("%1×%2 ist kein 9:16: TikTok, Reels und Shorts zeigen dann Ränder oder schneiden ab – 9:16 wäre "
                       "%3×%4")
                         .arg(f.width)
                         .arg(f.height)
                         .arg(want.width())
                         .arg(want.height()),
                     from, to);
    // A shape following a tracker that is gone (clip deleted, node removed): it stays where it was drawn
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.isTitle() || !c.enabled || c.end() <= from || c.start >= to) continue;
            // A drawing that draws itself longer than its clip shows it: it ends half drawn
            if (const DrawingStyle& dr = c.title.drawing; c.title.isDrawing() && dr.reveal > 0 && !dr.strokes.isEmpty()
                && dr.reveal * fps > c.in + c.length() + 0.5)
                out << issue(Severity::Warning, "drawing_reveal_long",
                             T("Zeichnung malt sich %1 s lang auf, der Clip zeigt davon nur %2 s – sie endet halb gezeichnet")
                                 .arg(QString::number(dr.reveal, 'g', 3).replace('.', I18n::decimalPoint()))
                                 .arg(QString::number((c.in + c.length()) / fps, 'g', 3).replace('.', I18n::decimalPoint())),
                             std::max(from, c.start), std::min(to, c.end()), c.id);
            if (const ShapeStyle& sh = c.title.shape;
                (c.title.isShape() || c.title.isDrawing()) && sh.followClip > 0 && sh.followNode > 0) {
                const Clip* tracked = TimelineOps::findClip(tl, sh.followClip);
                const EffectInstance* e = tracked ? EffectRegistry::instance(*tracked, Comp::kEffectId) : nullptr;
                CompGraph g;
                if (!e || !Comp::graphOf(*e, &g) || !g.node(sh.followNode)
                    || g.node(sh.followNode)->type != QLatin1String(Comp::kTrackerType))
                    out << issue(Severity::Warning, "shape_follow_missing",
                                 (c.title.isDrawing()
                                      ? T("Zeichnung folgt einem Tracker, den es nicht mehr gibt (Clip %1, Knoten %2) – "
                                          "sie bleibt stehen")
                                      : T("Form „%1“ folgt einem Tracker, den es nicht mehr gibt (Clip %2, Knoten %3) – "
                                          "sie bleibt stehen").arg(c.title.firstLine()))
                                     .arg(sh.followClip)
                                     .arg(sh.followNode),
                                 std::max(from, c.start), std::min(to, c.end()), c.id);
            }
        }
    }

    // Media that are not where the project says (moved, deleted, other computer): renders as a placeholder
    QSet<QString> seen;
    for (const QVector<Track>* tracks : {&tl.video, &tl.audio})
        for (const Track& t : *tracks)
            for (const Clip& c : t.clips) {
                if (!c.enabled || c.kind != ClipKind::Media || c.mediaPath.isEmpty() || c.end() <= from || c.start >= to)
                    continue;
                if (seen.contains(c.mediaPath) || QFileInfo::exists(c.mediaPath)) continue;
                seen.insert(c.mediaPath);
                out << issue(Severity::Error, "offline", T("Datei fehlt: %1").arg(c.mediaPath), std::max(from, c.start),
                             std::min(to, c.end()));
            }

    // Effects this version does not have (frei0r plugins of older projects, ids of newer versions): kept in the
    // project, skipped when rendering
    QSet<QString> missing;
    const auto effects = [&](const Timeline& t, bool top) {
        for (const QVector<Track>* tracks : {&t.video, &t.audio})
            for (const Track& track : *tracks)
                for (const Clip& c : track.clips) {
                    if (!c.enabled || (top && (c.end() <= from || c.start >= to))) continue;
                    for (const EffectInstance& e : c.effects) {
                        if (!e.enabled || EffectRegistry::find(e.effectId) || missing.contains(e.effectId)) continue;
                        missing.insert(e.effectId);
                        out << issue(Severity::Warning, "missing_effect",
                                     T("Effekt „%1“ ist nicht verfügbar und wird übersprungen").arg(e.effectId),
                                     top ? std::max(from, c.start) : -1, top ? std::min(to, c.end()) : -1,
                                     top ? c.id : 0);
                    }
                }
    };
    effects(tl, true);
    if (tl.nested)
        for (const Timeline& n : *tl.nested) effects(n, false);

    // Frames without any picture: black in the video (a forgotten frame between two clips is the classic)
    const QVector<QPair<int, int>> covered = pictureCoverage(tl, from, to);
    if (covered.isEmpty()) {
        Issue i = issue(Severity::Warning, "black", T("Die Timeline hat kein Bild (nur Ton)"), from, to);
        for (const Track& t : tl.video)
            for (const Clip& c : t.clips)
                if (!t.hidden && !c.enabled && c.start < to && c.end() > from) {
                    if (!i.clip) i.clip = c.id;
                    i.clips << c.id;
                }
        if (i.clip) i.message = T("Kein Bild: die Videoclips sind ausgeschaltet (enable schaltet sie ein)");
        out << i;
    } else {
        int at = from;
        const auto gap = [&](int a, int b) {
            const int n = b - a;
            Issue i = issue(Severity::Warning, "black",
                            n == 1 ? T("Lücke: 1 Bild schwarz") : T("Lücke: %1 Bilder schwarz (%2 s)").arg(n).arg(num(n / fps)),
                            a, b);
            const bool between = a > from && b < to;
            // A switched-off picture there (disable on the clip or its linked sound): say which, it is the cause
            for (const Track& t : tl.video) {
                if (t.hidden) continue;
                for (const Clip& c : t.clips)
                    if (!c.enabled && c.start < b && c.end() > a) {
                        if (!i.clip) i.clip = c.id;
                        i.clips << c.id;
                    }
            }
            if (i.clips.size() == 1) {
                i.message += QStringLiteral(" – ") + T("Clip %1 ist ausgeschaltet (enable schaltet ihn ein)").arg(i.clip);
                i.clips.clear();
            } else if (!i.clips.isEmpty()) {
                QStringList ids;
                for (int id : i.clips) ids << QString::number(id);
                i.message += QStringLiteral(" – ") + T("Clips %1 sind ausgeschaltet (enable schaltet sie ein)").arg(ids.join(", "));
            } else if (between && n / fps >= 0.1 - 1e-6 && n / fps <= 0.5 + 1e-6) {
                // A short black beat may be meant; a frame or two is a slip
                i.severity = Severity::Info;
                i.message += QStringLiteral(" – ")
                             + T("in Ordnung, falls als schwarzer Takt gewollt – sonst die Lücke schließen");
            }
            out << i;
        };
        for (const auto& [a, b] : covered) {
            if (a > at) gap(at, a);
            at = b;
        }
        if (at < to) gap(at, to);
    }

    // Subtitles: readable long enough, not faster than people read, not cut off by the end (or orphaned past it)
    const bool atEnd = to >= TimelineOps::endFrame(tl);
    for (const SubtitleTrack& st : tl.subtitles) {
        if (!st.enabled) continue;
        for (const SubtitleCue& cue : st.cues) {
            if (cue.end <= from) continue;
            if (cue.start >= to) {
                if (atEnd)
                    out << issue(Severity::Warning, "subtitle_end",
                                 T("Untertitel liegt nach dem Ende: „%1“").arg(cue.text.simplified()),
                                 cue.start, cue.end, cue.id);
                continue;
            }
            const double seconds = cue.length() / fps;
            if (cue.end > to)
                out << issue(Severity::Warning, "subtitle_end",
                             T("Untertitel läuft über das Ende hinaus: „%1“").arg(cue.text.simplified()),
                             cue.start, cue.end, cue.id);
            // Word captions are read word by word as they are spoken: short cues and fast speech are fine there
            if (st.captions.mode != CaptionMode::Lines) continue;
            if (seconds < o.subtitleMinS)
                out << issue(Severity::Warning, "subtitle_short",
                             T("Untertitel zu kurz zum Lesen (%1 s): „%2“").arg(num(seconds), cue.text.simplified()),
                             cue.start, cue.end);
            QString letters = cue.text;
            letters.remove('\n');
            const double cps = seconds > 0 ? letters.trimmed().size() / seconds : 0;
            if (seconds >= o.subtitleMinS && cps > o.subtitleMaxCps)
                out << issue(Severity::Warning, "subtitle_fast",
                             T("Untertitel zu schnell (%1 Zeichen/s, höchstens %2): „%3“")
                                 .arg(num(cps, std::lround(cps) <= o.subtitleMaxCps ? 1 : 0), // 21.3 is no "21, at most 21"
                                      num(o.subtitleMaxCps, 0), cue.text.simplified()),
                             cue.start, cue.end);
        }
    }

    // Compositing graphs: nodes without effect, graphs too slow to play
    out += comp(tl, from, to, f);
    // Video/image clips on the lowest visible picture layer leaving black bars
    out += bars(tl, from, to, f);
    return out;
}

namespace {

QString aspectText(double r)
{
    if (r <= 0 || !std::isfinite(r)) return {};
    static constexpr std::pair<int, int> kCommon[] = {
        {16, 9}, {9, 16}, {1, 1}, {4, 5}, {5, 4}, {4, 3}, {3, 4}, {21, 9}, {2, 3}, {3, 2}, {16, 10}, {10, 16}};
    for (const auto& [w, h] : kCommon)
        if (std::abs(r - double(w) / h) < 0.015 * r) return QString("%1:%2").arg(w).arg(h);
    return QString("%1:1").arg(num(r, 2));
}

constexpr double kBarTolerance = 0.02;

QRectF clipRectAt(const Clip& c, double aspect, QSizeF frame, int ct)
{
    if (frame.isEmpty()) return {};
    if (c.isTitle()) {
        const double W = frame.width(), H = frame.height();
        const auto p = Shapes::placeAt(c, ct, W, H);
        QRectF r(p.center.x() - p.w / 2.0, p.center.y() - p.h / 2.0, p.w, p.h);
        if (Keys::hasTransform(c)) {
            const double zx = Keys::valueAt(c, AnimParam::ZoomX, ct), zy = Keys::valueAt(c, AnimParam::ZoomY, ct);
            const double x = Keys::valueAt(c, AnimParam::PosX, ct), y = Keys::valueAt(c, AnimParam::PosY, ct);
            const auto map = [&](QPointF pt) {
                return QPointF((W - W * zx) / 2 + x + pt.x() * zx, (H - H * zy) / 2 - y + pt.y() * zy);
            };
            r = QRectF(map(r.topLeft()), map(r.bottomRight())).normalized();
        }
        return r;
    }
    if (c.transform.hasBlurFill()) return QRectF(0, 0, frame.width(), frame.height());
    if (aspect <= 0) return {};
    const QSizeF fitted = MediaAspect::fit(aspect, frame);
    const double zx = c.transform.transformOn ? std::abs(Keys::valueAt(c, AnimParam::ZoomX, ct)) : 1.0;
    const double zy = c.transform.transformOn ? std::abs(Keys::valueAt(c, AnimParam::ZoomY, ct)) : 1.0;
    const double px = c.transform.transformOn ? Keys::valueAt(c, AnimParam::PosX, ct) : 0.0;
    const double py = c.transform.transformOn ? Keys::valueAt(c, AnimParam::PosY, ct) : 0.0;
    const double cl = c.transform.cropOn ? std::max(0.0, Keys::valueAt(c, AnimParam::CropLeft, ct)) : 0.0;
    const double cr = c.transform.cropOn ? std::max(0.0, Keys::valueAt(c, AnimParam::CropRight, ct)) : 0.0;
    const double ctCrop = c.transform.cropOn ? std::max(0.0, Keys::valueAt(c, AnimParam::CropTop, ct)) : 0.0;
    const double cb = c.transform.cropOn ? std::max(0.0, Keys::valueAt(c, AnimParam::CropBottom, ct)) : 0.0;
    const double left = frame.width() / 2.0 + px + (-fitted.width() / 2.0 + cl) * zx;
    const double right = frame.width() / 2.0 + px + (fitted.width() / 2.0 - cr) * zx;
    const double top = frame.height() / 2.0 - py + (-fitted.height() / 2.0 + ctCrop) * zy;
    const double bottom = frame.height() / 2.0 - py + (fitted.height() / 2.0 - cb) * zy;
    return right > left && bottom > top ? QRectF(left, top, right - left, bottom - top) : QRectF();
}

// Area of the union of axis-aligned rectangles clipped to `bounds`
double unionArea(const QVector<QRectF>& rects, const QRectF& bounds)
{
    QVector<QRectF> clipped;
    clipped.reserve(rects.size());
    QVector<double> xs;
    xs.reserve(rects.size() * 2);
    for (const QRectF& r : rects) {
        const QRectF c = r.intersected(bounds);
        if (c.isEmpty()) continue;
        clipped << c;
        xs << c.left() << c.right();
    }
    if (clipped.isEmpty()) return 0.0;
    std::sort(xs.begin(), xs.end());
    double total = 0.0;
    QVector<QPair<double, double>> ys;
    ys.reserve(clipped.size());
    for (int i = 0; i + 1 < xs.size(); ++i) {
        const double x0 = xs[i], x1 = xs[i + 1];
        if (x1 - x0 <= 1e-9) continue;
        const double xm = 0.5 * (x0 + x1);
        ys.clear();
        for (const QRectF& c : clipped)
            if (c.left() < xm && c.right() > xm) ys.append({c.top(), c.bottom()});
        if (ys.isEmpty()) continue;
        std::sort(ys.begin(), ys.end());
        double dy = 0.0, curA = ys[0].first, curB = ys[0].second;
        for (int j = 1; j < ys.size(); ++j) {
            if (ys[j].first <= curB) curB = std::max(curB, ys[j].second);
            else {
                dy += curB - curA;
                curA = ys[j].first;
                curB = ys[j].second;
            }
        }
        dy += curB - curA;
        total += (x1 - x0) * dy;
    }
    return total;
}

bool clipFillsFrame(const Clip& c, double aspect, QSizeF frame, int tFrom, int tTo)
{
    if (frame.isEmpty()) return false;
    if (c.transform.hasBlurFill()) return true;
    if (aspect <= 0) return false;
    const double frameArea = frame.width() * frame.height();

    QVector<int> times{tFrom, tTo, tFrom + (tTo - tFrom) / 2};
    static const QVector<AnimParam> kParams{AnimParam::ZoomX,    AnimParam::ZoomY,    AnimParam::PosX,
                                            AnimParam::PosY,     AnimParam::CropLeft, AnimParam::CropRight,
                                            AnimParam::CropTop,  AnimParam::CropBottom};
    for (int t : Keys::keyTimes(c, kParams))
        if (t >= tFrom && t <= tTo) times << t;
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());

    const QRectF frameRect(0, 0, frame.width(), frame.height());
    for (int t : times) {
        const QRectF pic = clipRectAt(c, aspect, frame, t);
        if (1.0 - area(pic.intersected(frameRect)) / frameArea >= kBarTolerance) return false;
    }
    return true;
}

bool clipLeavesBars(const Clip& c, double aspect, QSizeF frame, int tFrom, int tTo)
{
    if (aspect <= 0 || frame.isEmpty()) return false;
    const double frameArea = frame.width() * frame.height();
    const QSizeF fitted = MediaAspect::fit(aspect, frame);
    // Ignore shape differences under 2 % of the frame
    if (1.0 - (fitted.width() * fitted.height()) / frameArea < kBarTolerance) return false;
    return !clipFillsFrame(c, aspect, frame, tFrom, tTo);
}

// Whether a media file's picture can let the clips below show through. Video: only containers that carry no alpha in
// practice count as opaque (ProRes 4444 in .mov, VP9 in .webm may; .mkv is a recording); pictures are read and looked at.
bool fileMayBeSeeThrough(const QString& path)
{
    static const QStringList kOpaque{"mp4", "m4v", "mts", "m2ts", "mkv", "avi", "mxf", "mpg", "mpeg", "wmv", "flv", "3gp", "jpg", "jpeg", "bmp"};
    const QFileInfo fi(path);
    if (kOpaque.contains(fi.suffix().toLower())) return false;
    static QMutex mutex;
    static QHash<QString, bool> cache;
    const QString key = QString("%1|%2|%3").arg(fi.absoluteFilePath()).arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch());
    {
        QMutexLocker lock(&mutex);
        if (const auto it = cache.constFind(key); it != cache.cend()) return *it;
    }
    bool seeThrough = true; // no readable picture (a video, a missing file): not known to be opaque
    QImage img = QImageReader(path).read();
    if (!img.isNull()) {
        seeThrough = false;
        if (img.hasAlphaChannel()) {
            img = img.convertToFormat(QImage::Format_ARGB32);
            for (int y = 0; y < img.height() && !seeThrough; ++y) {
                const auto* line = reinterpret_cast<const QRgb*>(img.constScanLine(y));
                seeThrough = std::any_of(line, line + img.width(), [](QRgb px) { return qAlpha(px) < 255; });
            }
        }
    }
    QMutexLocker lock(&mutex);
    cache.insert(key, seeThrough);
    return seeThrough;
}

bool clipEffectsOpaque(const Clip& b)
{
    if (b.isTitle() ? Keys::hasCrop(b) : fileMayBeSeeThrough(b.mediaPath)) return false; // a cropped title: cut away
    for (const EffectInstance& e : b.effects) {
        if (!e.enabled) continue;
        if (e.effectId == Comp::kEffectId || e.effectId == Shapes::kClipShapeEffect
            || e.effectId == QLatin1String("chromakey"))
            return false;
        if (const EffectDescriptor* d = EffectRegistry::find(e.effectId);
            d && d->category == EffectCategory::Keying)
            return false;
    }
    return true;
}

bool clipIsOpaque(const Clip& b, int tFrom, int tTo)
{
    if (!clipEffectsOpaque(b)) return false;
    if (b.transform.compositeOn) {
        if (Keys::animated(b, AnimParam::Opacity)) {
            QVector<int> times{tFrom, tTo, tFrom + (tTo - tFrom) / 2};
            for (int t : Keys::keyTimes(b, {AnimParam::Opacity}))
                if (t >= tFrom && t <= tTo) times << t;
            for (int t : times)
                if (Keys::valueAt(b, AnimParam::Opacity, t) < 99.5) return false;
        } else if (b.transform.opacity < 99.5) {
            return false;
        }
    }
    return true;
}

std::optional<QPair<int, int>> clipOpaqueTimeSpan(const Clip& b, const Track& track, int lo, int hi, double fps)
{
    if (!b.enabled || b.isAdjustment() || b.isNested() || b.end() <= lo || b.start >= hi) return std::nullopt;
    int opA = b.start + std::max(0, b.fadeIn);
    int opB = b.end() - std::max(0, b.fadeOut);
    if (b.transIn > 0) {
        const bool hasLeft = !b.transInAlone
                             && std::any_of(track.clips.begin(), track.clips.end(),
                                            [&](const Clip& o) { return o.enabled && o.id != b.id && o.end() == b.start; });
        if (!hasLeft) opA = std::max(opA, b.start + b.transIn);
    }
    if (b.transOut > 0) {
        const bool hasRight = !b.transOutAlone
                              && std::any_of(track.clips.begin(), track.clips.end(),
                                             [&](const Clip& o) { return o.enabled && o.id != b.id && o.start == b.end(); });
        if (!hasRight) opB = std::min(opB, b.end() - b.transOut);
    }
    // The entry/exit animation of a title (fade, pop, slide): not in its place or see-through meanwhile
    // (Generators::titleMotion's frames)
    const auto animated = [&](double seconds) { return int(std::max(1.0, std::round(seconds * (fps > 0 ? fps : 25)))); };
    if (b.isTitle() && b.title.enter != TitleAnim::None) opA = std::max(opA, b.start + animated(b.title.enterLen));
    if (b.isTitle() && b.title.exit != TitleAnim::None) opB = std::min(opB, b.end() - animated(b.title.exitLen));
    opA = std::max(lo, opA);
    opB = std::min(hi, opB);
    if (opB <= opA) return std::nullopt;
    return qMakePair(opA, opB);
}

std::optional<QPair<int, int>> opaqueFullFrameSpan(const Clip& b, const Track& track, int lo, int hi, QSizeF frame,
                                                   double fps, const std::function<double(const Clip&)>& aspectOf)
{
    const auto span = clipOpaqueTimeSpan(b, track, lo, hi, fps);
    if (!span) return std::nullopt;
    const auto [opA, opB] = *span;

    const int tFrom = std::max(0, opA - b.start);
    const int tTo = std::max(tFrom, opB - 1 - b.start);
    if (!clipIsOpaque(b, tFrom, tTo)) return std::nullopt;

    if (b.transform.transformOn) {
        if (std::abs(Keys::staticValue(b, AnimParam::Rotation)) > 0.01 || Keys::animated(b, AnimParam::Rotation)
            || b.transform.hasTilt() || Keys::animated(b, AnimParam::TiltX) || Keys::animated(b, AnimParam::TiltY))
            return std::nullopt;
    }

    const double W = frame.width(), H = frame.height();
    const QRectF frameRect(0, 0, W, H);
    if (b.isTitle()) {
        if (!b.title.isShape() || b.title.shape.kind != ShapeKind::Rect || b.title.shape.corner > 0.0
            || b.title.shape.feather > 0.0 || b.title.shape.fill != ShapeFill::Color || b.title.color.alpha() < 255
            || b.title.shape.readsBelow() || std::abs(Keys::staticValue(b, AnimParam::ShapeRotation)) > 0.01
            || Keys::animated(b, AnimParam::ShapeRotation))
            return std::nullopt;
        QVector<int> times{tFrom, tTo, tFrom + (tTo - tFrom) / 2};
        static const QVector<AnimParam> kShapeParams{AnimParam::ZoomX, AnimParam::ZoomY, AnimParam::PosX,
                                                     AnimParam::PosY,  AnimParam::ShapeWidth, AnimParam::ShapeHeight,
                                                     AnimParam::TitlePosX, AnimParam::TitlePosY};
        for (int t : Keys::keyTimes(b, kShapeParams))
            if (t >= tFrom && t <= tTo) times << t;
        for (int t : times)
            if (!titleBlock(b, t, W, H).contains(frameRect)) return std::nullopt;
        return qMakePair(opA, opB);
    }

    const double bAspect = aspectOf ? aspectOf(b) : MediaAspect::ofClip(b);
    if (!clipFillsFrame(b, bAspect, frame, tFrom, tTo)) return std::nullopt;
    return qMakePair(opA, opB);
}

QVector<QPair<int, int>> joined(QVector<QPair<int, int>> spans)
{
    std::sort(spans.begin(), spans.end());
    QVector<QPair<int, int>> out;
    for (const auto& r : spans) {
        if (!out.isEmpty() && r.first <= out.last().second) out.last().second = std::max(out.last().second, r.second);
        else out.append(r);
    }
    return out;
}

bool clipStaticCoverCandidate(const Clip& b)
{
    if (!clipEffectsOpaque(b)) return false;
    if (b.transform.compositeOn && !Keys::animated(b, AnimParam::Opacity) && b.transform.opacity < 99.5) return false;
    if (b.transform.transformOn) {
        if (!Keys::animated(b, AnimParam::Rotation) && std::abs(Keys::staticValue(b, AnimParam::Rotation)) > 0.01)
            return false;
        if (!Keys::animated(b, AnimParam::TiltX) && std::abs(Keys::staticValue(b, AnimParam::TiltX)) > 0.01)
            return false;
        if (!Keys::animated(b, AnimParam::TiltY) && std::abs(Keys::staticValue(b, AnimParam::TiltY)) > 0.01)
            return false;
    }
    if (b.isTitle()) {
        if (!b.title.isShape() || b.title.shape.kind != ShapeKind::Rect || b.title.shape.corner > 0.0
            || b.title.shape.feather > 0.0 || b.title.shape.fill != ShapeFill::Color || b.title.color.alpha() < 255
            || b.title.shape.readsBelow() || b.title.shape.followClip != 0)
            return false;
        if (!Keys::animated(b, AnimParam::ShapeRotation)
            && std::abs(Keys::staticValue(b, AnimParam::ShapeRotation)) > 0.01)
            return false;
    }
    return true;
}

bool clipOpaqueAt(const Clip& b, int ct)
{
    if (b.transform.compositeOn && Keys::animated(b, AnimParam::Opacity)
        && Keys::valueAt(b, AnimParam::Opacity, ct) < 99.5)
        return false;
    if (b.transform.transformOn) {
        if (Keys::animated(b, AnimParam::Rotation) && std::abs(Keys::valueAt(b, AnimParam::Rotation, ct)) > 0.01)
            return false;
        if (Keys::animated(b, AnimParam::TiltX) && std::abs(Keys::valueAt(b, AnimParam::TiltX, ct)) > 0.01)
            return false;
        if (Keys::animated(b, AnimParam::TiltY) && std::abs(Keys::valueAt(b, AnimParam::TiltY, ct)) > 0.01)
            return false;
    }
    if (b.isTitle() && Keys::animated(b, AnimParam::ShapeRotation)
        && std::abs(Keys::valueAt(b, AnimParam::ShapeRotation, ct)) > 0.01)
        return false;
    return true;
}

// Sub-intervals of [lo, hi) where the union of opaque, unrotated, unmasked pictures across all visible tracks does
// not cover the frame (split screen on V1..Vn covering the frame leaves none; a real gap or faded/rotated tile stays)
QVector<QPair<int, int>> frameUncoveredSpans(const Timeline& tl, int lo, int hi, QSizeF frame, double fps,
                                             const std::function<double(const Clip&)>& aspectOf)
{
    if (hi <= lo || frame.isEmpty()) return {};
    struct CoverClip {
        const Clip* clip = nullptr;
        int opA = 0, opB = 0;
        double aspect = 0;
    };
    QVector<CoverClip> candidates;
    for (int tk = 0; tk < tl.video.size(); ++tk) {
        if (tl.video[tk].hidden) continue;
        for (const Clip& b : tl.video[tk].clips) {
            const auto span = clipOpaqueTimeSpan(b, tl.video[tk], lo, hi, fps);
            if (!span || !clipStaticCoverCandidate(b)) continue;
            const double aspect = b.isTitle() ? 0.0 : (aspectOf ? aspectOf(b) : MediaAspect::ofClip(b));
            if (!b.isTitle() && !b.transform.hasBlurFill() && aspect <= 0) continue;
            candidates.append({&b, span->first, span->second, aspect});
        }
    }
    if (candidates.isEmpty()) return {{lo, hi}};

    static const QVector<AnimParam> kMediaParams{AnimParam::ZoomX,      AnimParam::ZoomY,     AnimParam::PosX,
                                                 AnimParam::PosY,       AnimParam::CropLeft,  AnimParam::CropRight,
                                                 AnimParam::CropTop,    AnimParam::CropBottom, AnimParam::Opacity,
                                                 AnimParam::Rotation,   AnimParam::TiltX,     AnimParam::TiltY};
    static const QVector<AnimParam> kShapeParams{AnimParam::ZoomX,      AnimParam::ZoomY,     AnimParam::PosX,
                                                 AnimParam::PosY,       AnimParam::ShapeWidth, AnimParam::ShapeHeight,
                                                 AnimParam::ShapeRotation, AnimParam::TitlePosX, AnimParam::TitlePosY,
                                                 AnimParam::Opacity,    AnimParam::Rotation,  AnimParam::TiltX,
                                                 AnimParam::TiltY};
    QVector<int> cuts{lo, hi};
    for (const CoverClip& cc : candidates) {
        cuts << cc.opA << cc.opB;
        const auto& params = cc.clip->isTitle() ? kShapeParams : kMediaParams;
        for (int kt : Keys::keyTimes(*cc.clip, params)) {
            const int t = cc.clip->start + kt;
            if (t > cc.opA && t < cc.opB) cuts << t;
        }
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    const QRectF frameRect(0, 0, frame.width(), frame.height());
    const double frameArea = frame.width() * frame.height();
    QVector<QPair<int, int>> uncovered;
    QVector<QRectF> rects;
    rects.reserve(candidates.size());
    for (int i = 0; i + 1 < cuts.size(); ++i) {
        const int sA = cuts[i], sB = cuts[i + 1];
        if (sB <= sA) continue;
        int samples[3] = {sA, sA + (sB - 1 - sA) / 2, sB - 1};
        int nSamples = 1;
        if (samples[1] != samples[0]) samples[nSamples++] = samples[1];
        if (samples[2] != samples[nSamples - 1]) samples[nSamples++] = samples[2];

        bool covered = true;
        for (int si = 0; si < nSamples; ++si) {
            const int t = samples[si];
            rects.clear();
            for (const CoverClip& cc : candidates) {
                if (t < cc.opA || t >= cc.opB) continue;
                const int ct = t - cc.clip->start;
                if (!clipOpaqueAt(*cc.clip, ct)) continue;
                const QRectF r = clipRectAt(*cc.clip, cc.aspect, frame, ct);
                if (!r.isEmpty()) rects << r;
            }
            if (1.0 - unionArea(rects, frameRect) / frameArea >= kBarTolerance) {
                covered = false;
                break;
            }
        }
        if (!covered) uncovered.append({sA, sB});
    }
    return joined(uncovered);
}

} // namespace

QVector<QPair<int, int>> hiddenAbove(const Timeline& tl, int track, int lo, int hi, const ProjectFormat& f,
                                     const std::function<double(const Clip&)>& aspectOf)
{
    QVector<QPair<int, int>> out;
    for (int t = track + 1; t < tl.video.size(); ++t) {
        if (tl.video[t].hidden) continue;
        for (const Clip& c : tl.video[t].clips)
            if (const auto span = opaqueFullFrameSpan(c, tl.video[t], lo, hi, QSizeF(f.width, f.height), f.rate.fps(), aspectOf))
                out.append(*span);
    }
    return joined(out);
}

QVector<Issue> bars(const Timeline& tl, int from, int to, const ProjectFormat& f,
                    const std::function<double(const Clip&)>& aspectOf)
{
    QVector<Issue> out;
    if (to <= from || f.width <= 0 || f.height <= 0) return out;
    const QSizeF frame(f.width, f.height);
    const double W = f.width, H = f.height;
    const double fps = f.rate.fps();

    // Intervals of [lo, hi) not covered by a visible picture below (tracks 0..trackIdx-1)
    // and not completely hidden by an opaque full-frame clip above (tracks trackIdx+1..end)
    const auto uncovered = [&](int trackIdx, int lo, int hi) {
        QVector<QPair<int, int>> covered;
        for (int tj = 0; tj < trackIdx; ++tj) {
            if (tl.video[tj].hidden) continue;
            for (const Clip& b : tl.video[tj].clips) {
                if (!b.enabled || b.isAdjustment() || b.end() <= lo || b.start >= hi) continue;
                if (Keys::hasOpacity(b) && !Keys::animated(b, AnimParam::Opacity) && b.transform.opacity <= 0) continue;
                if (b.isTitle()) {
                    // Only a full-frame solid shape fills the frame below; ordinary text/shapes do not
                    if (!b.title.isShape() || b.title.shape.fill != ShapeFill::Color
                        || !titleBlock(b, 0, W, H).contains(QRectF(0, 0, W, H)))
                        continue;
                }
                covered.append({std::max(lo, b.start), std::min(hi, b.end())});
            }
        }
        covered += hiddenAbove(tl, trackIdx, lo, hi, f, aspectOf);
        QVector<QPair<int, int>> free;
        int at = lo;
        for (const auto& [a, b] : joined(covered)) {
            if (a > at) free.append({at, a});
            at = std::max(at, b);
        }
        if (at < hi) free.append({at, hi});
        return free;
    };

    struct BarSeg {
        int from = 0, to = 0;
        int clip = 0;
        QString media;
        double aspect = 0;
    };
    QVector<BarSeg> segs;
    for (int ti = 0; ti < tl.video.size(); ++ti) {
        if (tl.video[ti].hidden) continue;
        for (const Clip& c : tl.video[ti].clips) {
            if (!c.enabled || !Reframe::canReframe(c) || c.end() <= from || c.start >= to) continue;
            if (Keys::hasOpacity(c) && !Keys::animated(c, AnimParam::Opacity) && c.transform.opacity <= 0) continue;
            const double aspect = aspectOf ? aspectOf(c) : MediaAspect::ofClip(c);
            if (aspect <= 0) continue;
            const int a = std::max(from, c.start), b = std::min(to, c.end());
            for (const auto& [ua, ub] : uncovered(ti, a, b)) {
                const int tFrom = std::max(0, ua - c.start);
                const int tTo = std::max(tFrom, ub - 1 - c.start);
                if (!clipLeavesBars(c, aspect, frame, tFrom, tTo)) continue;
                for (const auto& [ba, bb] : frameUncoveredSpans(tl, ua, ub, frame, fps, aspectOf))
                    segs.append({ba, bb, c.id, c.mediaPath, aspect});
            }
        }
    }
    std::stable_sort(segs.begin(), segs.end(), [](const BarSeg& x, const BarSeg& y) { return x.from < y.from; });

    const QString frameShape =
        QString("%1 (%2×%3)").arg(aspectText(W / H)).arg(f.width).arg(f.height);
    for (int i = 0; i < segs.size();) {
        int runFrom = segs[i].from, runTo = segs[i].to;
        const QString media = segs[i].media;
        const double aspect = segs[i].aspect;
        QVector<int> ids{segs[i].clip};
        int j = i + 1;
        while (j < segs.size() && segs[j].from == runTo && PathKey::same(segs[j].media, media)
               && std::abs(segs[j].aspect - aspect) <= 0.01 * aspect) {
            runTo = segs[j].to;
            if (!ids.contains(segs[j].clip)) ids << segs[j].clip;
            ++j;
        }
        const QString file = QFileInfo(media).fileName().isEmpty() ? media : QFileInfo(media).fileName();
        Issue is = issue(Severity::Warning, "bars",
                         T("%1 (%2) lässt im %3-Bild schwarze Balken (%4–%5 s) – mit reframe füllen oder transform "
                           "fit:'blur'")
                             .arg(file, aspectText(aspect), frameShape, num(runFrom / fps), num(runTo / fps)),
                         runFrom, runTo, ids.first());
        if (ids.size() > 1) is.clips = ids;
        out << is;
        i = j;
    }
    return out;
}

QVector<QPair<int, int>> silentStretches(const std::vector<float>& framePeaks, int offset, double thresholdDb,
                                         int minFrames)
{
    const float limit = float(std::pow(10.0, thresholdDb / 20));
    QVector<QPair<int, int>> out;
    const int n = int(framePeaks.size());
    for (int i = 0; i < n;) {
        if (framePeaks[size_t(i)] >= limit) {
            ++i;
            continue;
        }
        int j = i;
        while (j < n && framePeaks[size_t(j)] < limit) ++j;
        if (j - i >= minFrames) out.append({offset + i, offset + j});
        i = j;
    }
    return out;
}

SoundFix soundFix(const QVector<Issue>& sound, double integratedLufs, const Timeline& tl, const Options& o)
{
    const auto has = [&sound](const char* check) {
        return std::any_of(sound.begin(), sound.end(), [check](const Issue& i) { return i.check == check; });
    };
    SoundFix fix;
    // A little under the allowed true peak (kDefaultLimiterDb): a ceiling right at it ends at -1.0 dBTP after the
    // encoder, which is on the edge of the check
    constexpr double margin = 0.2;
    fix.ceiling = std::min(tl.masterLimiterDb, std::round((o.maxTruePeakDb - margin) * 10) / 10);
    // On at the allowed peak or below; a peak above it although the limiter is on: its ceiling goes down a little
    const bool limiterOn = tl.masterLimiter && tl.masterLimiterDb <= o.maxTruePeakDb
                           && !(has("true_peak") && tl.masterLimiterDb > fix.ceiling + 0.01);
    // Loudness: the master fader by the difference to the target (as far as it goes); up = the limiter catches the
    // peaks that grow with it
    double volume = tl.masterVolumeDb;
    if (has("loudness"))
        volume = std::clamp(tl.masterVolumeDb + (o.targetLufs - integratedLufs), kMinVolumeDb, kMaxVolumeDb);
    const bool louder = volume > tl.masterVolumeDb + 0.05, quieter = volume < tl.masterVolumeDb - 0.05;
    fix.limiter = !limiterOn && (has("clipping") || has("true_peak") || louder);
    fix.level = louder || quieter;
    fix.volumeDb = std::round(volume * 10) / 10;
    fix.change = fix.volumeDb - tl.masterVolumeDb;
    return fix;
}

void apply(const SoundFix& fix, Timeline& tl)
{
    if (fix.limiter) {
        tl.masterLimiter = true;
        tl.masterLimiterDb = fix.ceiling;
    }
    if (fix.level) tl.masterVolumeDb = fix.volumeDb;
}

Fix planFix(const QVector<Issue>& issues, const Timeline& tl, int from, int to,
            const IsStill& isStill, double integratedLufs, const Options& o)
{
    Fix fix;
    if (integratedLufs > LoudnessMeter::kSilence) fix.sound = soundFix(issues, integratedLufs, tl, o);

    // 1. Gaps between clips on V1 inside [from, to): prefer ripple; extend only an unlinked still image before the gap
    if (!tl.video.isEmpty() && !tl.video[0].hidden && !tl.video[0].locked) {
        QVector<QPair<int, int>> gaps;
        for (const Issue& i : issues) {
            // A short gap reported only as a hint may be meant (a black beat): never closed unasked
            if (i.check != QLatin1String("black") || i.severity == Severity::Info || i.clip != 0 || !i.clips.isEmpty())
                continue;
            if (i.from < from || i.to > to || i.to <= i.from) continue;
            const QPair<int, int> span{i.from, i.to};
            if (!gaps.contains(span)) gaps << span;
        }
        std::sort(gaps.begin(), gaps.end());
        const Track& main = tl.video[0];
        for (const auto& [gapFrom, gapTo] : gaps) {
            const Clip* before = nullptr;
            const Clip* after = nullptr;
            bool blocked = false;
            for (const Clip& c : main.clips) {
                if (c.start < gapTo && c.end() > gapFrom) {
                    blocked = true;
                    break;
                }
                if (c.enabled && c.end() == gapFrom) before = &c;
                if (c.enabled && c.start == gapTo) after = &c;
            }
            if (blocked || !before || !after) continue;
            const int delta = gapTo - gapFrom;
            const bool unlinkedStill = before->kind == ClipKind::Media && isStill && isStill(before->mediaPath)
                                       && TimelineOps::linkedGroup(tl, before->id).size() == 1;
            if (unlinkedStill && TimelineOps::clampTrim(tl, {before->id}, TimelineOps::Edge::End, delta, {}, false) == delta) {
                fix.gaps << GapFix{gapFrom, gapTo, true, before->id};
            } else if (TimelineOps::canCloseGap(tl, {TrackKind::Video, 0}, gapFrom, gapTo, true)) {
                fix.gaps << GapFix{gapFrom, gapTo, false, 0};
            }
        }
    }

    // 2. Subtitle cues running past the timeline end (shorten) or starting at/after it (remove).
    //    Skipped for sub-range checks (to < timeline end) so cues belonging to later parts of the video are never cut.
    if (to >= TimelineOps::endFrame(tl)) {
        QSet<QPair<int, int>> seenCues;
        for (const Issue& i : issues) {
            if (i.check != QLatin1String("subtitle_end")) continue;
            for (int ti = 0; ti < tl.subtitles.size(); ++ti) {
                const SubtitleTrack& st = tl.subtitles[ti];
                if (!st.enabled || st.locked) continue;
                bool matched = false;
                for (int ci = 0; ci < st.cues.size(); ++ci) {
                    const SubtitleCue& cue = st.cues[ci];
                    const bool hit = i.clip > 0 ? cue.id == i.clip : (cue.start == i.from && cue.end == i.to);
                    if (!hit) continue;
                    matched = true;
                    if (seenCues.contains({ti, ci})) break;
                    if (cue.start >= to) {
                        seenCues.insert({ti, ci});
                        fix.subtitles << SubtitleFix{ti, cue.id, cue.start, cue.end, 0, true};
                    } else if (cue.end > to) {
                        SubtitleCue test = cue;
                        Captions::crop(test, cue.start, to);
                        const bool remove = Captions::lostAllWords(cue, test);
                        seenCues.insert({ti, ci});
                        fix.subtitles << SubtitleFix{ti, cue.id, cue.start, cue.end, remove ? 0 : to, remove};
                    }
                    break;
                }
                if (matched) break;
            }
        }
    }

    // 3. Music tracks covering speech/game sound (under_music / music_loud) -> lower track fader
    QMap<int, double> dropByTrack;
    for (const Issue& i : issues) {
        if (i.check != QLatin1String("under_music") && i.check != QLatin1String("music_loud")) continue;
        const double drop = i.dropDb > 0 ? i.dropDb : kDefaultMusicDropDb;
        QVector<int> tracks = i.tracks;
        if (tracks.isEmpty())
            for (int ti = 0; ti < tl.audio.size(); ++ti)
                if (soundRole(tl, ti, [](const QString&) { return false; }) == SoundRole::Music) tracks << ti;
        for (int ti : tracks)
            if (ti >= 0 && ti < tl.audio.size() && !tl.audio[ti].muted)
                dropByTrack[ti] = std::max(dropByTrack.value(ti, 0.0), drop);
    }
    for (auto it = dropByTrack.cbegin(); it != dropByTrack.cend(); ++it) {
        const double before = tl.audio[it.key()].volumeDb;
        if (before <= kMinVolumeDb) continue; // already muted
        double target = std::min(before, std::clamp(before - it.value(), kMinVolumeDb + 1.0, kMaxVolumeDb));
        target = std::round(target * 10) / 10;
        const double change = target - before;
        if (change < -0.05) fix.music << MusicFix{it.key(), target, change};
    }

    return fix;
}

void apply(const Fix& fix, Timeline& tl)
{
    // 1. Subtitles first (before any gap ripple shifts frame positions)
    for (const SubtitleFix& sf : fix.subtitles) {
        if (sf.track < 0 || sf.track >= tl.subtitles.size() || tl.subtitles[sf.track].locked) continue;
        QVector<SubtitleCue>& cues = tl.subtitles[sf.track].cues;
        for (int i = 0; i < cues.size(); ++i) {
            const bool hit = sf.cueId > 0 ? cues[i].id == sf.cueId : (cues[i].start == sf.from && cues[i].end == sf.to);
            if (!hit) continue;
            if (sf.remove) cues.removeAt(i);
            else Captions::crop(cues[i], cues[i].start, sf.newEnd);
            break;
        }
    }

    // 2. Gaps from right to left so earlier gap frames stay valid while later ones ripple
    for (auto it = fix.gaps.crbegin(); it != fix.gaps.crend(); ++it) {
        const GapFix& g = *it;
        if (g.extend) {
            TrackRef where;
            if (TimelineOps::findClip(tl, g.clip, &where) && where.kind == TrackKind::Video
                && !tl.video[where.index].locked && TimelineOps::linkedGroup(tl, g.clip).size() == 1)
                TimelineOps::trimClips(tl, {g.clip}, TimelineOps::Edge::End, g.to - g.from, {});
        } else if (TimelineOps::canCloseGap(tl, {TrackKind::Video, 0}, g.from, g.to, true)) {
            TimelineOps::closeGapRipple(tl, g.from, g.to);
        }
    }

    // 3. Music track faders
    for (const MusicFix& m : fix.music)
        if (m.track >= 0 && m.track < tl.audio.size()) tl.audio[m.track].volumeDb = m.volumeDb;

    // 4. Master limiter and level
    apply(fix.sound, tl);
}

QVector<Issue> sound(const std::vector<float>& framePeaks, int offset, double integratedLufs, double truePeakDb,
                     const ProjectFormat& f, const Options& o, bool limiter)
{
    QVector<Issue> out;
    const int n = int(framePeaks.size());
    const double fps = f.rate.fps();
    const QVector<QPair<int, int>> silent = silentStretches(framePeaks, offset, o.silenceDb, 1);
    if (n == 0 || integratedLufs <= LoudnessMeter::kSilence
        || (silent.size() == 1 && silent[0].first == offset && silent[0].second == offset + n)) {
        out << issue(Severity::Warning, "no_sound", T("Das Video hat keinen Ton"));
        return out;
    }

    // Judged as shown (0.1 dB): -0.96 dBTP reads "-1.0", and "-1.0 is above -1.0" is no finding (01: a limiter at
    // -1.2 and the encoder's overshoot)
    const double peakShown = std::round(truePeakDb * 10) / 10;
    if (peakShown > 0)
        out << issue(Severity::Error, "clipping",
                     (limiter ? T("Übersteuert: True Peak %1 dBTP (über 0 dB verzerrt)")
                              : T("Übersteuert: True Peak %1 dBTP (über 0 dB verzerrt) – Limiter im Mischpult einschalten "
                                  "oder leiser mischen"))
                         .arg(num(truePeakDb)));
    else if (peakShown > o.maxTruePeakDb + 1e-9)
        out << issue(Severity::Warning, "true_peak",
                     (limiter ? T("True Peak %1 dBTP liegt über %2 dBTP (Codecs können übersteuern)")
                              : T("True Peak %1 dBTP liegt über %2 dBTP (Codecs können übersteuern) – Limiter im "
                                  "Mischpult einschalten"))
                         .arg(num(truePeakDb), num(o.maxTruePeakDb)));
    if (std::abs(integratedLufs - o.targetLufs) > o.toleranceLu)
        out << issue(Severity::Warning, "loudness",
                     T("Lautheit %1 LUFS, Ziel %2 LUFS (%3)")
                         .arg(num(integratedLufs), num(o.targetLufs),
                              integratedLufs < o.targetLufs ? T("zu leise") : T("zu laut")));

    // Silence: at the end it looks like a forgotten tail, at the start and inside it may be intended
    const int endMin = int(std::lround(o.silenceEndS * fps)), middleMin = int(std::lround(o.silenceMiddleS * fps));
    for (const auto& [a, b] : silent) {
        const double seconds = (b - a) / fps;
        if (b == offset + n && b - a > endMin)
            out << issue(Severity::Warning, "silence_end", T("%1 s Stille am Ende").arg(num(seconds)), a, b);
        else if (a == offset && b - a > endMin)
            out << issue(Severity::Info, "silence_start", T("%1 s Stille am Anfang").arg(num(seconds)), a, b);
        else if (a != offset && b != offset + n && b - a > middleMin)
            out << issue(Severity::Info, "silence", T("%1 s Stille").arg(num(seconds)), a, b);
    }
    return out;
}

QVector<Issue> audioHoles(const Timeline& tl, const std::vector<float>& framePeaks, int offset, const ProjectFormat& f,
                          const QVector<MediaInfo>& media)
{
    QVector<Issue> out;
    const double fps = f.rate.fps();
    const float hole = float(std::pow(10.0, kHoleDb / 20)), edge = float(std::pow(10.0, kHoleEdgeDb / 20));
    // At least 25 ms (a frame at 25 fps, two at 60: a partly silent frame at a fade is no hole)
    const int n = int(framePeaks.size()), maxLen = int(std::lround(kMaxHoleS * fps)),
              minLen = std::max(1, int(std::lround(0.025 * fps))),
              minSpeechPause = std::max(1, int(std::lround(kSpeechPauseInfoS * fps))),
              maxMusicStop = int(std::lround(kMusicStopMaxS * fps));
    const bool solo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& t) { return t.solo; });
    const auto heard = [&](const Track& t) { return !t.muted && (!solo || t.solo); };
    for (int i = 1; i < n;) {
        if (framePeaks[size_t(i)] >= hole) {
            ++i;
            continue;
        }
        int j = i;
        while (j < n && framePeaks[size_t(j)] < hole) ++j;
        const int a = offset + i, b = offset + j;
        // Sound within 50 ms on both sides (an effect's release - a denoiser, a reverb - may ring a frame on)
        const int near = std::max(1, int(std::lround(0.05 * fps)));
        bool before = false, after = false;
        for (int k = std::max(0, i - near); k < i; ++k) before = before || framePeaks[size_t(k)] >= edge;
        for (int k = j; k < std::min(n, j + near); ++k) after = after || framePeaks[size_t(k)] >= edge;
        const bool loudAround = before && after;
        i = j;
        if (!loudAround || b - a < minLen) continue;
        // At an edit: a frame no clip plays (a gap), or a clip edge within a frame of the hole
        bool gap = false;
        int edgeClip = 0;
        for (int fr = a; fr < b && !gap; ++fr)
            gap = std::none_of(tl.audio.begin(), tl.audio.end(), [&](const Track& t) { return heard(t) && covers(t, fr); });
        for (const Track& t : tl.audio) {
            if (!heard(t) || isSfxTrack(t)) continue;
            for (const Clip& c : t.clips)
                if (c.enabled && !edgeClip && ((c.end() >= a - 1 && c.end() <= b + 1) || (c.start >= a - 1 && c.start <= b + 1)))
                    edgeClip = c.id;
        }
        if (!gap && !edgeClip) continue;
        // Wanted pause between two spoken lines, or deliberate music stop/entry while picture goes on
        int leftClips = 0, rightClips = 0;
        bool leftAllSpeech = true, rightAllSpeech = true;
        bool leftAllSpeechOrMusic = true, rightAllSpeechOrMusic = true;
        bool musicEndsAtA = false, musicStartsAtB = false;
        for (const Track& t : tl.audio) {
            if (!heard(t) || isSfxTrack(t)) continue;
            for (const Clip& c : t.clips) {
                if (!c.enabled) continue;
                const bool speech = isSpeechClip(c, media);
                const bool music = isMusicClip(t, c);
                if (c.start < a && c.end() > a - near) {
                    ++leftClips;
                    leftAllSpeech = leftAllSpeech && speech;
                    leftAllSpeechOrMusic = leftAllSpeechOrMusic && (speech || music);
                    if (music && std::abs(c.end() - a) <= 1) musicEndsAtA = true;
                }
                if (c.start < b + near && c.end() > b) {
                    ++rightClips;
                    rightAllSpeech = rightAllSpeech && speech;
                    rightAllSpeechOrMusic = rightAllSpeechOrMusic && (speech || music);
                    if (music && std::abs(c.start - b) <= 1) musicStartsAtB = true;
                }
            }
        }
        // A part of one take cut out (forward, nothing between): the short quiet at that cut is the pads `cut_pauses` leaves
        bool cutPause = !gap && b - a <= int(std::lround(kCutPauseMaxS * fps));
        if (cutPause) {
            cutPause = false;
            int cut = -1; // the one place where clips meet there: another edge near it is a slip on another track
            for (const Track& t : tl.audio) {
                if (!heard(t) || isSfxTrack(t)) continue;
                for (const Clip& l : t.clips)
                    for (const Clip& c : t.clips)
                        if (l.enabled && c.enabled && l.kind == ClipKind::Media && c.kind == ClipKind::Media
                            && l.end() == c.start && c.start >= a && c.start <= b && c.in > l.out + 1
                            && l.speed == c.speed && !l.reverse && !c.reverse && l.audioStream == c.audioStream
                            && PathKey::same(l.mediaPath, c.mediaPath))
                            cut = c.start;
            }
            cutPause = cut >= 0;
            const auto elsewhere = [&](int edge) { return edge >= a - 1 && edge <= b + 1 && edge != cut; };
            for (const Track& t : tl.audio)
                for (const Clip& c : t.clips)
                    if (heard(t) && !isSfxTrack(t) && c.enabled && (elsewhere(c.start) || elsewhere(c.end()))) cutPause = false;
        }
        if (cutPause) continue;
        const QVector<QPair<int, int>> pic = pictureCoverage(tl, a, b);
        const bool pictureContinuous = pic.size() == 1 && pic[0].first <= a && pic[0].second >= b;
        const bool speechPause = leftClips > 0 && rightClips > 0 && leftAllSpeech && rightAllSpeech && pictureContinuous;
        musicEndsAtA = musicEndsAtA && !musicGoesOn(tl, a + 1);
        musicStartsAtB = musicStartsAtB && !musicGoesOn(tl, b - 1);
        // A piece taken out of one file whose rest stayed in step (a stop cut into a song on any track): wanted, a
        // slip of placing moves the rest. A few frames are none
        bool pieceOut = gap && b - a >= int(std::lround(kCutOutMinS * fps));
        if (pieceOut) {
            pieceOut = false;
            for (const Track& t : tl.audio) {
                if (!heard(t)) continue;
                for (const Clip& l : t.clips)
                    for (const Clip& c : t.clips)
                        pieceOut = pieceOut
                                   || (l.enabled && c.enabled && l.kind == ClipKind::Media && c.kind == ClipKind::Media
                                       && std::abs(l.end() - a) <= 1 && std::abs(c.start - b) <= 1
                                       && l.start - l.in == c.start - c.in && l.speed == c.speed
                                       && l.reverse == c.reverse && l.audioStream == c.audioStream
                                       && PathKey::same(l.mediaPath, c.mediaPath));
            }
        }
        const bool musicStop = pictureContinuous && (b - a <= maxMusicStop)
                               && (pieceOut || (musicEndsAtA && leftAllSpeechOrMusic)
                                   || (musicStartsAtB && leftClips > 0 && leftAllSpeechOrMusic && rightAllSpeechOrMusic));
        const QString s = num((b - a) / fps, 2);
        if (speechPause) {
            if (b - a < minSpeechPause) continue;
            out << issue(Severity::Info, "audio_hole", T("Pause in der Sprache (%1 s)").arg(s), a, b, gap ? 0 : edgeClip);
            continue;
        }
        if (musicStop) {
            if (b - a < minSpeechPause) continue;
            out << issue(Severity::Info, "audio_hole", T("Musikpause (%1 s)").arg(s), a, b, gap ? 0 : edgeClip);
            continue;
        }
        if (b - a > maxLen) continue;
        out << issue(Severity::Warning, "audio_hole",
                     gap ? T("Ton bricht %1 s ab: Lücke zwischen den Clips der Tonspuren – schließen (delete_range from %2 "
                             "to %3)")
                               .arg(s)
                               .arg(a)
                               .arg(b)
                         : T("Ton bricht %1 s ab an einem Schnitt: der Clip hat dort keinen Ton – herausschneiden "
                             "(delete_range from %2 to %3)")
                               .arg(s)
                               .arg(a)
                               .arg(b),
                     a, b, gap ? 0 : edgeClip);
    }
    return out;
}

void downgradeMusicStops(QVector<Issue>& issues, const Timeline& tl, const ProjectFormat& f, const QVector<MediaInfo>& media)
{
    const double fps = f.rate.fps();
    const int maxMusicStop = int(std::lround(kMusicStopMaxS * fps));
    const int near = std::max(1, int(std::lround(0.05 * fps)));
    const bool solo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& t) { return t.solo; });
    const auto heard = [&](const Track& t) { return !t.muted && (!solo || t.solo); };
    for (Issue& is : issues) {
        if (is.severity != Severity::Warning || is.check != QLatin1String("silence_end")) continue;
        if (is.from < 0 || is.to <= is.from || is.to - is.from > maxMusicStop) continue;
        const QVector<QPair<int, int>> pic = pictureCoverage(tl, is.from, is.to);
        const bool pictureContinuous = pic.size() == 1 && pic[0].first <= is.from && pic[0].second >= is.to;
        if (!pictureContinuous) continue;
        bool musicEndsAtStart = false;
        bool leftAllSpeechOrMusic = true;
        for (const Track& t : tl.audio) {
            if (!heard(t)) continue;
            for (const Clip& c : t.clips) {
                if (!c.enabled) continue;
                if (c.start < is.from && c.end() > is.from - near) {
                    const bool speech = isSpeechClip(c, media);
                    const bool music = isMusicClip(t, c);
                    leftAllSpeechOrMusic = leftAllSpeechOrMusic && (speech || music);
                    if (music && std::abs(c.end() - is.from) <= 1) musicEndsAtStart = true;
                }
            }
        }
        if (musicEndsAtStart && leftAllSpeechOrMusic && !musicGoesOn(tl, is.from + 1)) is.severity = Severity::Info;
    }
}

bool isVertical(const ProjectFormat& f) { return f.width > 0 && f.height > 0 && double(f.width) / f.height <= 0.63; }

QSize verticalNot916(const ProjectFormat& f)
{
    if (!isVertical(f)) return {};
    const double ratio = double(f.width) / f.height, want = 9.0 / 16.0;
    if (std::abs(ratio - want) <= 0.02 * want) return {};
    return {f.width, int(std::lround(f.width * 16.0 / 9.0 / 2)) * 2};
}

QVector<Issue> layout(const Timeline& tl, int from, int to, const ProjectFormat& f, const Options& o)
{
    QVector<Issue> out;
    // Text cut off at the picture's edges, in any format: more than kMaxOutside of its letters outside the picture
    // (11: a 9:16 title 10 % wider than the picture passed, under the 20 % the platforms' zones need). Other formats
    // look at that only, and only at text and counters (a shape may slide out on purpose).
    constexpr double kMaxOutside = 0.005;
    const bool vertical = isVertical(f);
    if (to <= from || f.width <= 0 || f.height <= 0) return out;
    const double W = f.width, H = f.height;
    // Titles of one track in the same zone (a counter x1 ... x16, captions) are one finding, not one per title
    struct Found {
        int track;
        Zone zone;
        int from, to, clip;
        QString text;
        bool shape = false; // a shape title (0.22): named as one
    };
    QVector<Found> found;
    for (int ti = 0; ti < tl.video.size(); ++ti) {
        const Track& t = tl.video[ti];
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.isTitle() || !c.enabled || c.end() <= from || c.start >= to) continue;
            if (c.title.kind == TitleKind::Text && c.title.text.trimmed().isEmpty()) continue;
            if (c.title.scrolls()) continue; // credits and crawls pass through every zone on purpose
            if (c.title.isDrawing() && c.title.drawing.strokes.isEmpty()) continue;
            if (c.title.isCode()) continue; // draws anywhere, usually with a background of its own
            // A shape that shows nothing of its own (blur, pixelate or no fill, no stroke) covers nothing to read
            if (c.title.isShape() && c.title.shape.kind != ShapeKind::Line && c.title.shape.fill != ShapeFill::Color
                && !c.title.outlineOn)
                continue;
            // A shape over the whole frame is a background (a colour matte, op 'solid'): nothing on it to cover
            if (c.title.isShape() && titleBlock(c, 0, W, H).contains(QRectF(0, 0, W, H))) continue;
            if (Keys::hasOpacity(c) && !Keys::animated(c, AnimParam::Opacity) && c.transform.opacity <= 0) continue;
            const bool text = c.title.kind == TitleKind::Text || c.title.isCounter();
            if (!vertical && !text) continue;
            if (c.title.isProgress()) {
                // A thin bar along the top edge is the usual place (the apps' top row is text over the picture);
                // at the bottom the apps draw their own progress bar, the caption and the buttons over it
                const QRectF r = titleBlock(c, 0, W, H);
                const double bottomY = H * (1 - o.safeBottom);
                if (area(r) > 0 && area(r.intersected(QRectF(0, bottomY, W, H - bottomY))) / area(r) >= o.safeMaxCovered)
                    out << issue(Severity::Warning, "safe_area",
                                 T("Fortschrittsbalken liegt unten, wo TikTok, Reels und Shorts ihre eigene Leiste, "
                                   "die Beschreibung und Knöpfe zeigen – an den oberen Rand setzen"),
                                 std::max(from, c.start), std::min(to, c.end()), c.id);
                continue;
            }
            // Animated titles move: look at up to 24 moments of the visible part. A title sliding in from outside
            // for a moment is intended: it counts from half a second on (or the whole title, when shorter).
            const int a = std::max(from, c.start), b = std::min(to, c.end());
            const int step = std::max(1, (b - a) / 24);
            int first = -1, last = -1, bad = 0;
            QVector<int> zones(5, 0);
            for (int fr = a; fr < b; fr += step) {
                const QRectF block = titleBlock(c, fr - c.start, W, H);
                const auto [part, zone] = covered(block, W, H, o);
                // The letters themselves (the box and the outline may touch the edge)
                const double g = (c.title.boxOn ? std::max(0.0, c.title.boxPad) : 0.0)
                                 + (c.title.outlineOn ? std::max(0.0, c.title.outlineWidth) : 0.0);
                const QRectF letters = block.adjusted(g, g, -g, -g);
                const double outside =
                    area(letters) > 0 ? 1 - area(letters.intersected(QRectF(0, 0, W, H))) / area(letters) : 0;
                const bool cut = text && outside > kMaxOutside;
                if (!cut && (!vertical || part < o.safeMaxCovered)) continue;
                if (first < 0) first = fr;
                last = fr;
                bad += std::min(step, b - fr);
                ++zones[int(cut ? Zone::Outside : zone)];
            }
            if (first < 0 || bad < std::min(b - a, int(std::lround(0.5 * f.rate.fps())))) continue;
            const Zone zone = Zone(std::max_element(zones.begin(), zones.end()) - zones.begin());
            const QString name = c.title.kind == TitleKind::Text ? c.title.text.simplified() : c.title.firstLine();
            found.append({ti, zone, first, std::min(b, last + step), c.id, name, c.title.isShape()});
        }
    }
    for (int i = 0; i < found.size(); ++i) {
        const Found& f0 = found[i];
        if (f0.clip == 0) continue; // taken into an earlier group
        QVector<Found> group{f0};
        for (int j = i + 1; j < found.size(); ++j)
            if (found[j].clip && found[j].track == f0.track && found[j].zone == f0.zone) {
                group.append(found[j]);
                found[j].clip = 0;
            }
        std::sort(group.begin(), group.end(), [](const Found& a, const Found& b) { return a.from < b.from; });
        if (group.size() == 1) {
            out << issue(Severity::Warning, "safe_area",
                         zoneMessage(f0.zone, (f0.shape ? T("Form „%1“") : T("Titel „%1“")).arg(f0.text)), f0.from,
                         f0.to, f0.clip);
            continue;
        }
        Issue is = issue(Severity::Warning, "safe_area",
                         zoneMessage(f0.zone,
                                     T("%1 Titel („%2“ … „%3“)")
                                         .arg(group.size())
                                         .arg(group.first().text, group.last().text),
                                     true),
                         group.first().from, group.last().to, group.first().clip);
        for (const Found& g : group) is.clips << g.clip;
        out << is;
    }
    // Subtitles: the track style places every cue; one issue per track from its first covered cue on
    for (int i = 0; vertical && i < tl.subtitles.size(); ++i) {
        const SubtitleTrack& st = tl.subtitles[i];
        if (!st.enabled) continue;
        int first = -1, last = -1;
        QVector<int> zones(5, 0);
        for (const SubtitleCue& cue : st.cues) {
            if (cue.end <= from || cue.start >= to || cue.text.trimmed().isEmpty()) continue;
            const TitleStyle cueStyle = cue.effectiveStyle(st.style);
            const QRectF block = st.captions.mode == CaptionMode::Lines ? subtitleBlock(cueStyle, cue.text, W, H)
                                                                        : captionBlock(cueStyle, st.captions, cue.text, W, H);
            const auto [part, zone] = covered(block, W, H, o);
            if (part < o.safeMaxCovered) continue;
            if (first < 0) first = std::max(from, cue.start);
            last = std::min(to, cue.end);
            ++zones[int(zone)];
        }
        if (first < 0) continue;
        const Zone zone = Zone(std::max_element(zones.begin(), zones.end()) - zones.begin());
        out << issue(Severity::Warning, "subtitle_safe_area", zoneMessage(zone, subtitleTrackDisplayName(st, i)), first,
                     last);
    }
    return out;
}

bool wantsHook(int from, int to, const ProjectFormat& f, const Options& o)
{
    const double fps = f.rate.fps();
    const double length = (to - from) / fps;
    return isVertical(f) && (from == 0 || o.rangeIsVideo) && to > from && length <= o.hookMaxS && length >= o.hookS / 2;
}

QVector<int> hookFrames(int from, int to, const ProjectFormat& f, const Options& o)
{
    QVector<int> out;
    const double fps = f.rate.fps();
    for (int k = 0; k * 0.1 <= o.hookS + 1e-9; ++k) {
        const int fr = from + int(std::lround(k * 0.1 * fps));
        if (fr >= to) break;
        if (out.isEmpty() || fr != out.last()) out << fr;
    }
    return out;
}

QVector<Issue> hook(double motion, int from, int to, const ProjectFormat& f, const Options& o)
{
    if (motion >= o.hookMinMotion) return {};
    const int end = std::min(to, from + int(std::lround(o.hookS * f.rate.fps())));
    return {issue(Severity::Info, "slow_hook",
                  T("Langsamer Einstieg: in der ersten Sekunde bewegt sich kaum etwas (Bewegung %1) – mit dem "
                    "stärksten Moment beginnen")
                      .arg(num(motion)),
                  from, end)};
}

SoundRole soundRole(const Timeline& tl, int track, const std::function<bool(const QString& path)>& hasPicture)
{
    const Track& t = tl.audio[track];
    const bool anySolo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& x) { return x.solo; });
    if (t.muted || (anySolo && !t.solo)) return SoundRole::Other;
    if (isMusicTrackName(t.name))
        return SoundRole::Music;
    if (nameHas(t.name, {"voice", "voz", "voix", "stimme", "sprache", "speech", "głos", "голос", "mic", "mikro",
                         "narrat", "kommentar", "comment", "dialog", "game", "spiel", "jeu", "juego", "gra", "игр", "sfx"}))
        return SoundRole::Events;
    bool any = false, picture = false;
    for (const Clip& c : t.clips) {
        if (!c.enabled) continue;
        any = true;
        if (c.isNested() || hasPicture(c.mediaPath)) picture = true;
    }
    if (!any) return SoundRole::Other;
    return picture ? SoundRole::Events : SoundRole::Undecided;
}

bool continuous(const Timeline& tl, int track, const std::vector<float>& framePeaks, int offset)
{
    std::vector<float> v;
    const int n = int(framePeaks.size());
    for (const Clip& c : tl.audio[track].clips) {
        if (!c.enabled) continue;
        for (int fr = std::max(offset, c.start); fr < std::min(offset + n, c.end()); ++fr) v.push_back(framePeaks[size_t(fr - offset)]);
    }
    if (v.size() < 10) return false;
    std::vector<float> sorted = v;
    const size_t p95 = sorted.size() * 95 / 100;
    std::nth_element(sorted.begin(), sorted.begin() + p95, sorted.end());
    const float loud = sorted[p95];
    if (loud <= 1e-5f) return false; // silent
    const float limit = loud * 0.0316f; // -30 dB
    const auto quiet = std::count_if(v.begin(), v.end(), [limit](float p) { return p < limit; });
    return size_t(quiet) <= v.size() / 10;
}

QVector<Issue> mix(const Timeline& tl, const QVector<TrackSound>& sounds, int from, const ProjectFormat& f,
                   const Options& o)
{
    QVector<Issue> out;
    const double fps = f.rate.fps();
    const double absGate = std::pow(10.0, (-70.0 + 0.691) / 10.0);
    size_t n = 0;
    QVector<const TrackSound*> musicSources;
    QVector<int> musicTracks;
    for (const TrackSound& s : sounds) {
        n = std::max(n, s.blocks.size());
        if (s.music) {
            musicSources << &s;
            musicTracks << s.track;
        }
    }
    if (musicTracks.isEmpty()) return out;
    std::vector<double> music(n, 0.0);
    for (const TrackSound* s : musicSources)
        for (size_t k = 0; k < s->blocks.size(); ++k) music[k] += s->blocks[k];
    // Block k covers [k, k + 4) tenths of a second from `from`; its middle decides which clips play in it
    const auto middle = [&](size_t k) { return from + int(std::lround((k * 0.1 + 0.2) * fps)); };
    const auto musicAt = [&](size_t k) {
        QVector<int> active;
        for (const TrackSound* ms : musicSources)
            if (k < ms->blocks.size() && ms->blocks[k] > absGate && covers(tl.audio[ms->track], middle(k)))
                active << ms->track;
        return active;
    };
    const auto musicPlays = [&](size_t k) { return !musicAt(k).isEmpty(); };
    // Only the music tracks that meaningfully contribute to the music power in [i, j] get named and lowered
    const auto activeMusicIn = [&](const std::vector<size_t>& both, size_t i, size_t j, QStringList* names) {
        QVector<QPair<int, double>> powers;
        double total = 0;
        for (const TrackSound* ms : musicSources) {
            double sum = 0;
            for (size_t x = i; x <= j; ++x) {
                const size_t k = both[x];
                if (k < ms->blocks.size() && ms->blocks[k] > absGate && covers(tl.audio[ms->track], middle(k)))
                    sum += ms->blocks[k];
            }
            if (sum > 0) {
                powers << qMakePair(ms->track, sum);
                total += sum;
            }
        }
        QVector<int> active;
        for (const auto& [tr, sum] : powers)
            if (sum >= 0.1 * total) {
                active << tr;
                if (names) *names << audioTrackLabel(tl, tr);
            }
        if (active.isEmpty())
            for (const auto& [tr, sum] : powers) {
                Q_UNUSED(sum);
                active << tr;
                if (names) *names << audioTrackLabel(tl, tr);
            }
        return active;
    };
    const auto db = [](double power) { return 10 * std::log10(std::max(power, 1e-30)); };
    for (const TrackSound& s : sounds) {
        if (s.music) continue;
        const std::vector<double>& e = s.blocks;
        std::vector<size_t> both; // both play here (the track's clip, even when quiet) and the music sounds
        for (size_t k = 0; k < e.size(); ++k)
            if (music[k] > absGate && covers(tl.audio[s.track], middle(k)) && musicPlays(k)) both.push_back(k);
        // Stretches of playing together (pauses up to 2 s bridged, split when the active music track set changes),
        // each judged on its own
        for (size_t i = 0; i < both.size();) {
            const QVector<int> mask = musicAt(both[i]);
            size_t j = i;
            while (j + 1 < both.size() && both[j + 1] - both[j] <= 20 && musicAt(both[j + 1]) == mask) ++j;
            std::vector<double> levels;
            for (size_t x = i; x <= j; ++x) levels.push_back(db(e[both[x]]));
            std::sort(levels.begin(), levels.end());
            // Its events: the loud moments (shots, words), the blocks within 10 LU of its 95th percentile - not
            // the mean, which sparse shots pull down to the quiet steps between them. Flat noise has none, a
            // silent track neither (its loud moments must pass the absolute gate of -70 LUFS).
            const double p95 = levels.empty() ? 0 : levels[levels.size() * 95 / 100];
            const bool events = levels.size() >= 10 && p95 > db(absGate) && p95 - levels[levels.size() / 2] >= 6;
            double ev = 0, mu = 0;
            int count = 0;
            for (size_t x = i; x <= j; ++x)
                if (db(e[both[x]]) >= p95 - 10) {
                    ev += e[both[x]];
                    mu += music[both[x]];
                    ++count;
                }
            const double under = count > 0 ? db(mu) - db(ev) : 0; // sums of the same blocks: the ratio of the means
            const bool longEnough = (both[j] - both[i]) * 0.1 + 0.4 >= o.musicLoudS;
            double over = 0;
            if (longEnough) {
                double all = 0, mus = 0;
                for (size_t x = i; x <= j; ++x) {
                    all += e[both[x]];
                    mus += music[both[x]];
                }
                over = db(mus) - db(all);
            }
            if (events && count >= 2 && under > o.underMusicLu) {
                QStringList activeNames;
                const QVector<int> active = activeMusicIn(both, i, j, &activeNames);
                const QString label = audioTrackLabel(tl, s.track);
                Issue is = issue(Severity::Warning, "under_music",
                                 T("%1 geht unter der Musik unter: %2 LU leiser als %3 – %1 lauter stellen oder die Musik "
                                   "absenken")
                                     .arg(label, num(under), activeNames.join(", ")),
                                 from + int(std::lround(both[i] * 0.1 * fps)),
                                 from + int(std::lround((both[j] * 0.1 + 0.4) * fps)));
                is.tracks = active;
                is.dropDb = std::ceil(std::max(under, longEnough ? over : under) + 7);
                out << is;
            } else if (events && longEnough && over > o.musicLoudLu) {
                // The music louder than the track as a whole (its quiet parts too) for a long stretch: no background
                QStringList activeNames;
                const QVector<int> active = activeMusicIn(both, i, j, &activeNames);
                const QString label = audioTrackLabel(tl, s.track);
                const double drop = std::ceil(over + 7);
                Issue is = issue(Severity::Warning, "music_loud",
                                 T("Die Musik ist lauter als %1: %2 LU darüber – %3 um etwa %4 dB absenken (Hintergrund: "
                                   "rund 7 LU unter %1) oder unter %1 ducken")
                                     .arg(label, num(over), activeNames.join(", "), num(drop, 0)),
                                 from + int(std::lround(both[i] * 0.1 * fps)),
                                 from + int(std::lround((both[j] * 0.1 + 0.4) * fps)));
                is.tracks = active;
                is.dropDb = drop;
                out << is;
            }
            i = j + 1;
        }
    }
    return out;
}

QVector<Issue> stutter(const Timeline& tl, int from, int to, const ProjectFormat& f,
                       const std::function<std::optional<Stutter::Scan>(const QString& path)>& scanOf,
                       const std::function<int(const QString& path)>& fileLength)
{
    QVector<Issue> out;
    const double fps = f.rate.fps();
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.kind != ClipKind::Media || c.freeze || c.mediaPath.isEmpty() || c.end() <= from
                || c.start >= to)
                continue;
            const std::optional<Stutter::Scan> scan = scanOf(c.mediaPath);
            if (!scan || scan->jumps.isEmpty()) continue;
            const RetimeMap map(c, fileLength(c.mediaPath));
            const int a = std::max(from, c.start), b = std::min(to, c.end());
            // Source seconds the visible part shows (reversed or ramped clips run through it differently)
            const auto sourceS = [&](int frame) { return map.fileFrameAt(c.in + (frame - c.start)) / fps; };
            const auto timelineAt = [&](double s) { return c.start + (map.materialAtFile(s * fps) - c.in); };
            const double s0 = sourceS(a), s1 = sourceS(b);
            for (const Stutter::Stretch& st : Stutter::stretches(Stutter::inRange(*scan, std::min(s0, s1), std::max(s0, s1)))) {
                // The picture stands still from the frame after the last good one to the next frame
                double t0 = timelineAt(st.from + scan->frameDuration), t1 = timelineAt(st.to);
                if (t0 > t1) std::swap(t0, t1);
                const int x0 = std::clamp(int(std::floor(t0)), a, b - 1), x1 = std::clamp(int(std::ceil(t1)), x0 + 1, b);
                const QString file = QFileInfo(c.mediaPath).fileName();
                const QString what = st.missing == 1 ? T("Ruckler in der Aufnahme: 1 Bild fehlt – %1").arg(file)
                                                     : T("Ruckler in der Aufnahme: %1 Bilder fehlen (%2 s) – %3")
                                                           .arg(st.missing)
                                                           .arg(num(st.missing * scan->frameDuration, 2), file);
                out << issue(Severity::Warning, "stutter", what, x0, x1, c.id);
            }
        }
    }
    return out;
}

int errors(const QVector<Issue>& issues)
{
    return int(std::count_if(issues.begin(), issues.end(), [](const Issue& i) { return i.severity == Severity::Error; }));
}

int warnings(const QVector<Issue>& issues)
{
    return int(std::count_if(issues.begin(), issues.end(), [](const Issue& i) { return i.severity == Severity::Warning; }));
}

QRectF overlayBlock(const Clip& c, double W, double H) { return titleBlock(c, 0, W, H); }

QRectF subtitleCueBlock(const SubtitleTrack& st, const QString& text, double W, double H)
{
    return st.captions.mode == CaptionMode::Lines ? subtitleBlock(st.style, text, W, H)
                                                  : captionBlock(st.style, st.captions, text, W, H);
}
QRectF overlayBlockAt(const Clip& c, double t, double W, double H) { return titleBlock(c, t, W, H); }

} // namespace ExportCheck
