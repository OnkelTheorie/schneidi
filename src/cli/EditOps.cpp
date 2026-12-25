// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: the operations of the `edit` command (one JSON object each, applied through the Editor like in the app)
#include "cli/CommandsDetail.h"
#include "cli/ToolText.h"

#include "core/CodeTrust.h"
#include "core/EffectRegistry.h"
#include "core/PathKey.h"
#include "core/Presets.h"
#include "core/Retime.h"
#include "core/StreamPresets.h"
#include "core/Subtitles.h"
#include "core/TimelineOps.h"
#include "engine/picture/CustomEffects.h"

#include <QColor>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Cli::detail {

QString clipIdsHint(const Timeline& tl)
{
    constexpr int kMax = 40;
    QStringList tracks;
    int shown = 0, total = 0;
    const auto add = [&](const QVector<Track>& list, TrackKind kind) {
        for (int i = 0; i < list.size(); ++i) {
            QStringList ids;
            for (const Clip& c : list[i].clips) {
                ++total;
                if (shown < kMax) {
                    ids << QString::number(c.id);
                    ++shown;
                }
            }
            if (!ids.isEmpty()) tracks << trackShortName({kind, i}) + " " + ids.join(", ");
        }
    };
    add(tl.video, TrackKind::Video);
    add(tl.audio, TrackKind::Audio);
    if (total == 0) return "the timeline has no clips yet (add some with op place)";
    QString text = "clips here: " + tracks.join("; ");
    if (total > shown) text += QString(" … (%1 more, `info` lists all)").arg(total - shown);
    return text;
}

// A clip id written as text: "7", and the ways a small model copies them from a hint or a listing ("V1 13" from
// "clips here: V1 13", "13 (V1)", "clip 13", 30.11.) - the number, with a note; else not a number
static int clipIdText(Session& s, const QString& text, bool* ok)
{
    const QString t = text.trimmed();
    int id = t.toInt(ok);
    if (*ok) return id;
    static const QRegularExpression forms(
        R"(^(?:clip\s*)?(?:[VvAaSs]\d+\s*[:,]?\s+)?(?:clip\s*)?(\d+)(?:\s*\([^)]*\))?$)",
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch m = forms.match(t);
    if (!m.hasMatch()) return 0;
    id = m.captured(1).toInt(ok);
    if (*ok) s.notes << QString("clip id \"%1\" read as %2").arg(t).arg(id);
    return id;
}

const Clip& clipOf(Session& s, const QJsonObject& op, const char* key)
{
    QJsonValue v = op.value(key);
    // A list of one under 'clips' (the key of ops for several; gemma4 sent trim clips:[1]): that clip, with a note
    if (v.isUndefined() && QString(key) == "clip" && op.value("clips").isArray()) {
        const QJsonArray list = op.value("clips").toArray();
        if (list.size() != 1)
            fail("BAD_ARGUMENT", QString("%1 takes one clip: 'clip' (a clip id); for several clips one op each")
                                     .arg(op.value("op").toString()));
        v = list.first();
        s.notes << QString("%1: clips:[%2] read as clip:%2")
                       .arg(op.value("op").toString())
                       .arg(v.toVariant().toString());
    }
    if (v.isUndefined()) fail("BAD_ARGUMENT", QString("missing '%1' (clip id)").arg(key));
    bool number = v.isDouble();
    const int id = number ? v.toInt() : clipIdText(s, v.toString(), &number); // "7" is 7
    if (!number)
        fail("BAD_ARGUMENT",
             QString("'%1': %2 is no clip id (a number, as `info` lists them)").arg(key, v.toVariant().toString()));
    const Clip* c = TimelineOps::findClip(s.project.timeline(), id);
    if (!c) fail("NOT_FOUND", QString("no clip with id %1 (%2)").arg(id).arg(clipIdsHint(s.project.timeline())));
    return *c;
}

// A value as JSON for an error message, at most 40 characters
static QString jsonSnippet(const QJsonValue& v)
{
    const QString j = QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
    return j.size() > 40 ? j.left(40) + "..." : j;
}

// Clip ids of `clips` (or `clip`); cues = subtitle ids allowed too (delete, move)
QVector<int> clipIds(Session& s, const QJsonObject& op, bool cues)
{
    QVector<int> ids;
    const QJsonValue v = op.value("clips");
    // clips:"all" or clips:"3" (12-B9: read as id 0): a list of ids is wanted; one number is that one clip
    if (!v.isUndefined() && !v.isArray() && !v.isDouble())
        fail("BAD_ARGUMENT", QString("'clips' must be a list of clip ids (numbers, as `info` lists them), not %1")
                                 .arg(jsonSnippet(v)));
    // (QJsonArray{undefined} would hold a null: no 'clip' at all is an empty list)
    const QJsonArray arr = v.isArray()      ? v.toArray()
                           : v.isDouble()    ? QJsonArray{v}
                           : op.contains("clip") ? QJsonArray{op.value("clip")}
                                                 : QJsonArray{};
    for (const QJsonValue& x : arr) {
        bool number = x.isDouble();
        const int id = number ? x.toInt() : clipIdText(s, x.toString(), &number); // "7" is 7
        if (!number)
            fail("BAD_ARGUMENT", QString("%1 is no clip id (a number, as `info` lists them)")
                                     .arg(jsonSnippet(x)));
        if (!TimelineOps::findClip(s.project.timeline(), id) && !(cues && Subtitles::find(s.project.timeline(), id)))
            fail("NOT_FOUND", QString("no %1 with id %2 (%3)")
                                  .arg(cues ? "clip or subtitle" : "clip")
                                  .arg(id)
                                  .arg(clipIdsHint(s.project.timeline())));
        ids << id;
    }
    if (ids.isEmpty())
        fail("BAD_ARGUMENT", "missing 'clips' (list of clip ids; " + clipIdsHint(s.project.timeline()) + ")");
    // Linked partners (video + its audio) go along, like clicking a clip in the timeline; subtitles have none
    if (!op.value("linked").toBool(true)) return ids;
    QVector<int> clips, subtitles;
    for (int id : ids) (s.editor.isSubtitle(id) ? subtitles : clips) << id; // keeps the order ('move … to' uses the first)
    return s.editor.withLinked(clips) + subtitles;
}

bool groupFlag(const QJsonObject& op)
{
    if (!op.contains("group")) return false;
    const QJsonValue v = op.value("group");
    if (!v.isBool()) fail("BAD_ARGUMENT", "'group' must be true or false (true: the named clips' whole groups too)");
    return v.toBool();
}

QVector<int> withGroups(Session& s, const QJsonObject& op, const QVector<int>& ids, const QString& what)
{
    const bool whole = groupFlag(op);
    const Timeline& tl = s.project.timeline();
    QVector<int> clips;
    for (int id : ids)
        if (!s.editor.isSubtitle(id)) clips << id;
    const QVector<int> groups = TimelineOps::groupsOf(tl, clips);
    if (groups.isEmpty()) return ids;
    const auto list = [](const QVector<int>& v) {
        QJsonArray a;
        for (int id : v) a << id;
        return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact));
    };
    // Without group:true the op acts on what it named (and the links it chose): a sound clip named alone stays alone
    if (!whole) {
        s.notes << QString("%1: clips in groups %2 - only the named clips (and their links) were taken; group:true "
                           "takes the whole groups")
                       .arg(what, list(groups));
        return ids;
    }
    // The groups' clips on unlocked tracks (a locked one stays where it is), with the linked partners of all of them
    // unless linked:false: a sound clip named alone brings its own picture too, as a click on it in the app does
    QVector<int> members;
    for (int id : clips)
        for (int m : TimelineOps::groupOf(tl, id))
            if (!members.contains(m)) members << m;
    members = s.editor.editable(members);
    QVector<int> out = ids, along;
    for (int id : op.value("linked").toBool(true) ? s.editor.withLinked(clips + members) : members)
        if (!out.contains(id)) {
            out << id;
            along << id;
        }
    if (!along.isEmpty())
        s.notes << QString("%1: the clips' groups went along: %2 (ungroup dissolves a group)").arg(what, list(along));
    return out;
}

namespace {

// Timeline frame where clip c plays source frame `source` (file frames in the project rate, as `probe` with a
// project counts them); speed, reverse and speed ramps included. -1 = the clip does not play that frame.
int timelineAtSource(const Session& s, const Clip& c, int source)
{
    const MediaInfo* m = s.project.mediaInfo(c.mediaPath);
    const RetimeMap map(c, m ? m->length : 0);
    const int t = c.start + map.materialForPicture(source) - c.in; // first frame showing it
    return t >= c.start && t < c.end() ? t : -1;
}

QString sourceSpan(const Session& s, const Clip& c)
{
    const MediaInfo* m = s.project.mediaInfo(c.mediaPath);
    const RetimeMap map(c, m ? m->length : 0);
    const int a = map.pictureFrame(c.in), b = map.pictureFrame(c.out);
    return QString("clip %1 plays source %2..%3").arg(c.id).arg(tc(std::min(a, b), s.format()), tc(std::max(a, b) + 1, s.format()));
}

// A time given relative to a clip or to the source material instead of the timeline:
// {clip, offset?} (from the clip start), {clip, from_end} (back from its end), {clip, source} (where the clip plays
// this source time) or {media, source} (the first clip on the timeline that plays it). They are resolved when the op
// runs, so earlier ops that move clips (speed ramps, ripple) do not shift them.
int timeRef(Session& s, const QJsonObject& r, const QString& what)
{
    const ProjectFormat& f = s.format();
    if (r.contains("clip")) {
        checkObjectKeys(r, {"clip", "offset", "from_end", "source"}, what);
        const Clip& c = clipOf(s, r);
        if (r.contains("source")) {
            if (c.kind != ClipKind::Media) fail("BAD_ARGUMENT", QString("%1: clip %2 has no source material").arg(what).arg(c.id));
            const int t = timelineAtSource(s, c, parseTime(r["source"], f, what + ".source"));
            if (t < 0) fail("BAD_ARGUMENT", QString("%1: source time is not inside the clip (%2)").arg(what, sourceSpan(s, c)));
            return t;
        }
        // Inside the clip (its end included): beyond it the time would silently land in a neighbour or before 0
        const bool fromEnd = r.contains("from_end");
        const QString part = what + (fromEnd ? ".from_end" : ".offset");
        const int d = fromEnd || r.contains("offset") ? parseTime(r[fromEnd ? "from_end" : "offset"], f, part) : 0;
        if (d > c.length())
            fail("BAD_ARGUMENT", QString("%1 is %2, but clip %3 is only %4 long (%5 frames)")
                                     .arg(part, tc(d, f)).arg(c.id).arg(tc(c.length(), f)).arg(c.length()));
        return fromEnd ? c.end() - d : c.start + d;
    }
    if (r.contains("media")) {
        checkObjectKeys(r, {"media", "source"}, what);
        if (r.contains("source")) {
            const QString path = absolute(r["media"].toString());
            const int source = parseTime(r["source"], f, what + ".source");
            const Timeline& tl = s.project.timeline();
            QStringList used;
            int best = -1;
            for (const QVector<Track>* tracks : {&tl.video, &tl.audio})
                for (const Track& t : *tracks)
                    for (const Clip& c : t.clips) {
                        if (c.kind != ClipKind::Media || !PathKey::same(c.mediaPath, path)) continue;
                        const int at = timelineAtSource(s, c, source);
                        if (at >= 0 && (best < 0 || at < best)) best = at;
                        if (used.size() < 12) used << sourceSpan(s, c);
                    }
            if (best >= 0) return best;
            fail("BAD_ARGUMENT", used.isEmpty() ? QString("%1: %2 is not on the timeline").arg(what, path)
                                                : QString("%1: no clip plays that source time (%2)").arg(what, used.join("; ")));
        }
    } else {
        checkObjectKeys(r, kTimeRefKeys, what);
    }
    fail("BAD_ARGUMENT", QString("%1: a time object needs {clip, offset?|from_end|source} or {media, source}").arg(what));
}

thread_local QString g_currentOp;

struct CurrentOpScope {
    QString prev;
    explicit CurrentOpScope(const QString& name) : prev(std::move(g_currentOp)) { g_currentOp = name; }
    ~CurrentOpScope() { g_currentOp = std::move(prev); }
};

} // namespace

QString opDetailsSuffix()
{
    return g_currentOp.isEmpty() ? QString()
                                 : QString("; details: help {command:'edit', op:'%1'}").arg(g_currentOp);
}

QString unknownKeyHint(const QString& key, const QStringList& candidates)
{
    // The other usual name of a key this op/object has under its own name (transition duration -> length, time -> at)
    static const QMultiHash<QString, QString> usual{{"duration", "length"}, {"length", "duration"},
                                                    {"fade_in", "enter"},   {"fade_out", "exit"},
                                                    {"fade_in", "in"},      {"fade_out", "out"},
                                                    {"time", "at"},         {"frequency", "freq"},
                                                    {"gain", "gain_db"},    {"start", "from"},
                                                    {"end", "to"},          {"begin", "from"}};
    for (const QString& other : usual.values(key))
        if (candidates.contains(other)) return QString("use '%1'; ").arg(other);
    const QStringList close = ToolText::nearest(key, candidates, 1);
    return close.isEmpty() ? QString() : QString("use '%1'; ").arg(close.first());
}

void checkObjectKeys(const QJsonObject& obj, const QStringList& allowed, const QString& path,
                     const QStringList& extraAllowed, bool caseInsensitive)
{
    const auto matches = [&](const QString& k, const QStringList& list) {
        return caseInsensitive ? list.contains(k, Qt::CaseInsensitive) : list.contains(k);
    };
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (matches(it.key(), allowed) || matches(it.key(), extraAllowed)) continue;
        const QString hint = unknownKeyHint(it.key(), allowed);
        fail("BAD_ARGUMENT", QString("%1: unknown key '%2' (%3keys: %4%5)")
                                 .arg(path, it.key(), hint,
                                      allowed.isEmpty() ? QStringLiteral("none") : allowed.join(", "),
                                      opDetailsSuffix()));
    }
}

int spanOf(Session& s, const QJsonObject& op, const char* key, int fallback)
{
    if (op.contains(key) && op[key].isObject())
        fail("BAD_ARGUMENT", QString("'%1' is a length or source time (frames, \"2s\", a timecode), not a timeline "
                                     "position like {clip, offset}").arg(key));
    return timeOf(s, op, key, fallback);
}

bool rangeEnds(const QJsonValue& r, QJsonValue* from, QJsonValue* to)
{
    if (r.isArray()) {
        if (r.toArray().size() != 2) return false;
        *from = r.toArray().at(0), *to = r.toArray().at(1);
        return true;
    }
    const QJsonObject o = r.toObject();
    if (o.contains("from") && o.contains("to")) {
        *from = o.value("from"), *to = o.value("to");
        return true;
    }
    if (o.contains("start") && o.contains("end")) { // as answers name ranges
        *from = o.value("start"), *to = o.value("end");
        return true;
    }
    return false;
}

int timeValue(Session& s, const QJsonValue& v, const QString& what)
{
    if (v.isObject()) return timeRef(s, v.toObject(), what);
    return parseTime(v, s.format(), what);
}

int timeOf(Session& s, const QJsonObject& op, const char* key, int fallback)
{
    if (!op.contains(key)) {
        if (fallback >= 0) return fallback;
        fail("BAD_ARGUMENT", QString("missing '%1'").arg(key));
    }
    return timeValue(s, op[key], QString::fromLatin1(key));
}

QVector<int> onTracks(Session& s, const QVector<int>& ids, TrackKind kind, const char* what)
{
    QVector<int> out;
    for (int id : ids)
        if (TrackRef r; TimelineOps::findClip(s.project.timeline(), id, &r) && r.kind == kind) out << id;
    if (out.isEmpty())
        fail("BAD_ARGUMENT", QString("%1 go on %2 clips; none of the clips is on a %2 track")
                                 .arg(what, kind == TrackKind::Video ? "video" : "audio"));
    return out;
}

QVector<int> clipsOn(Session& s, const QJsonObject& op, TrackKind kind, const char* what)
{
    QJsonObject alone = op;
    alone["linked"] = false;
    if (op.contains("linked")) // true: all partners, false: strictly the given clips
        return onTracks(s, clipIds(s, op.value("linked").toBool() ? op : alone), kind, what);
    const Timeline& tl = s.project.timeline();
    QVector<int> out;
    for (int id : clipIds(s, alone)) {
        TrackRef r;
        const QVector<int> ids = TimelineOps::findClip(tl, id, &r) && r.kind == kind ? QVector<int>{id}
                                                                                     : s.editor.withLinked({id});
        for (int x : ids)
            if (TrackRef xr; !out.contains(x) && TimelineOps::findClip(tl, x, &xr) && xr.kind == kind) out << x;
    }
    if (out.isEmpty())
        fail("BAD_ARGUMENT", QString("%1 go on %2 clips; none of the clips is on a %2 track")
                                 .arg(what, kind == TrackKind::Video ? "video" : "audio"));
    return out;
}

double numberOf(const QJsonObject& op, const char* key, double lo, double hi)
{
    const QJsonValue v = op.value(key);
    if (!v.isDouble()) fail("BAD_ARGUMENT", QString("'%1' must be a number").arg(key));
    const double d = v.toDouble();
    if (d < lo || d > hi) fail("BAD_ARGUMENT", QString("'%1' must be between %2 and %3, got %4").arg(key).arg(lo).arg(hi).arg(d));
    return d;
}

QColor colorOf(const QJsonValue& v, const QString& what)
{
    const QColor c(v.toString());
    if (!v.isString() || !c.isValid()) fail("BAD_ARGUMENT", what + " must be a color like \"#ff8800\" or \"#80000000\" (with alpha)");
    return c;
}

// "ST1" or 1 -> subtitle track index; missing = -1 (the visible track)
int parseSubtitleTrack(const QJsonValue& v)
{
    if (v.isUndefined() || v.isNull()) return -1;
    QString str = v.isDouble() ? QString::number(v.toInt()) : v.toString().trimmed().toUpper();
    if (str.startsWith("ST")) str = str.mid(2);
    bool ok = false;
    const int n = str.toInt(&ok);
    if (!ok || n < 1 || n > 99) fail("BAD_ARGUMENT", "subtitle track must look like ST1 or 1, got " + v.toVariant().toString());
    return n - 1;
}

void noteShortenedSource(Session& s, const QString& opName, const MediaInfo& m, int in, qint64 requestedOut, int usedOut)
{
    // One frame too many is no mistake: a length in seconds from a probe is rounded
    if (m.isImage || requestedOut <= qint64(usedOut) + 1) return;
    const qint64 asked = requestedOut - in;
    const int used = usedOut - in;
    const qint64 diff = asked - used;
    const ProjectFormat& f = s.format();
    const double askedS = std::round(double(asked) / f.rate.fps() * 1000) / 1000;
    // The names go in by themselves: a "%1" in a file name is no place holder
    s.notes << "warning: " + opName + ": " + QFileInfo(m.path).fileName()
                   + QString(" ends at frame %1 (%2 s), shorter than requested out %3 - asked %4 frames (%5 s), used %6 "
                             "frames (%7 s) (%8 frames shorter)")
                   .arg(m.length)
                   .arg(seconds(m.length, f))
                   .arg(requestedOut)
                   .arg(asked)
                   .arg(askedS)
                   .arg(used)
                   .arg(seconds(used, f))
                   .arg(diff);
}

namespace {

// Source range [in, out) of a media file: defaults to the whole file
void sourceRange(Session& s, const QJsonObject& op, const MediaInfo& m, int* in, int* out, const QString& opName)
{
    *in = spanOf(s, op, "in", 0);
    qint64 requestedEnd = op.contains("out") ? spanOf(s, op, "out") : m.length;
    if (op.contains("duration")) requestedEnd = qint64(*in) + spanOf(s, op, "duration");
    qint64 end = requestedEnd;
    if (!m.isImage) end = std::min<qint64>(end, m.length); // a still takes any length (its default: the still length)
    if (end > kMaxFrame)
        fail("BAD_ARGUMENT", QString("the source range ends at frame %1, beyond the limit of %2").arg(end).arg(kMaxFrame));
    *out = int(end);
    if (*in >= *out) fail("BAD_ARGUMENT", QString("empty source range %1..%2 (media has %3 frames)").arg(*in).arg(*out).arg(m.length));
    noteShortenedSource(s, opName, m, *in, requestedEnd, *out);
}

// The source range [in, out) placed at `at` must fit what a project file keeps: the clip's end on the timeline and its
// material in/out within kMaxFrame, its length at most kMaxLength (ProjectFile clamps longer ones on loading). Its
// in and length as Editor::placeSourceRange makes them (in/out clamped to the media, material frames at this speed; a
// still has none), in double: no overflow here
constexpr double kMaxLength = double(1 << 29);

void checkPlacedEnd(int at, int in, int out, double speed, const MediaInfo& m)
{
    if (m.isImage || speed <= 0) speed = 1.0;
    const double first = std::clamp<double>(in, 0, std::max(0, m.length - 1));
    const double last = m.isImage ? std::max<double>(out - 1, first) : std::clamp<double>(out - 1, first, std::max(0, m.length - 1));
    const auto material = [speed](double f) { return std::max(0.0, std::ceil(f / speed - 1e-6)); };
    const double sIn = material(first), len = std::max(1.0, material(last + 1) - sIn);
    const double end = double(std::max(0, at)) + len;
    if (len > kMaxLength)
        fail("BAD_ARGUMENT", QString("the clip would be %1 frames long, more than the limit of %2")
                                 .arg(len, 0, 'f', 0).arg(kMaxLength, 0, 'f', 0));
    if (end > double(kMaxFrame))
        fail("BAD_ARGUMENT", QString("the clip would end at frame %1, beyond the limit of %2").arg(end, 0, 'f', 0).arg(kMaxFrame));
    if (sIn + len - 1 > double(kMaxFrame)) // a very slow speed: material frames beyond what a project keeps
        fail("BAD_ARGUMENT", QString("at speed %1 the source range reaches material frame %2, beyond the limit of %3")
                                 .arg(speed).arg(sIn + len - 1, 0, 'f', 0).arg(kMaxFrame));
}

// JSON value -> effect parameter value (checked against the effect's description); picture: the size the effect will
// work on (a filter chain is tried on it)
QVariant effectValue(const EffectDescriptor& d, const QString& key, const QJsonValue& v, QSize picture,
                     const Project& project)
{
    const EffectParam* found = EffectRegistry::findParam(d, key); // stored key or readable alias
    if (!found) {
        QStringList keys;
        for (const EffectParam& p : d.params)
            if (!p.sparse) keys << p.name();
        fail("BAD_ARGUMENT", QString("effect %1 has no parameter '%2' (has: %3)").arg(d.id, key, keys.join(", ")));
    }
    const EffectParam& p = *found;
    switch (p.type) {
    case EffectParam::Double:
        if (!v.isDouble()) fail("BAD_ARGUMENT", QString("%1.%2 must be a number").arg(d.id, key));
        return std::clamp(v.toDouble(), p.min, p.max);
    case EffectParam::Bool:
        if (!v.isBool()) fail("BAD_ARGUMENT", QString("%1.%2 must be true or false").arg(d.id, key));
        return v.toBool();
    case EffectParam::Color: {
        const QColor c(v.toString());
        if (!c.isValid()) fail("BAD_ARGUMENT", QString("%1.%2 must be a color like \"#00ff00\"").arg(d.id, key));
        return c;
    }
    case EffectParam::Path: {
        const QString path = absolute(v.toString());
        if (!path.isEmpty() && !QFileInfo::exists(path)) fail("NOT_FOUND", "file not found: " + path);
        return path;
    }
    case EffectParam::Choice:
        if (!p.choices.contains(v.toString()))
            fail("BAD_ARGUMENT", QString("%1.%2 must be one of: %3").arg(d.id, key, p.choices.join(", ")));
        return v.toString();
    case EffectParam::Text: {
        if (!v.isString()) fail("BAD_ARGUMENT", QString("%1.%2 must be a text").arg(d.id, key));
        // The custom effects' code is checked here, so a bad chain or shader never reaches a render
        const QString text = v.toString();
        QString why;
        if (d.id == QLatin1String(Picture::Custom::kFilterId)) why = Picture::Custom::checkFilter(text, picture);
        else if (d.id == QLatin1String(Picture::Custom::kShaderId)) why = Picture::Custom::checkShader(text);
        if (!why.isEmpty()) fail("BAD_ARGUMENT", QString("%1.%2: %3").arg(d.id, key, why));
        // The caller's own code (core/CodeTrust.h); the project's untrusted code sent back stays untrusted
        if (Picture::Custom::isCustom(d.id)) CodeTrust::trustWritten(d.id, text, project.data());
        return text;
    }
    }
    return {};
}

} // namespace


namespace {

int endOf(Session& s) { return TimelineOps::endFrame(s.project.timeline()); }

// presets:false = every audio stream of the file is placed, the import presets of the app are left aside for this op
struct PresetsScope {
    Editor& editor;
    StreamPresets saved;
    PresetsScope(Session& s, const QJsonObject& op) : editor(s.editor), saved(s.editor.streamPresets())
    {
        // audio_streams: those streams as they are in the file (onlyStreams leaves out the others)
        if (!op.value("presets").toBool(true) || op.contains("audio_streams")) editor.setStreamPresets(StreamPresets::none());
    }
    ~PresetsScope() { editor.setStreamPresets(saved); }
};

// A recording with a Mix stream plus its single streams (OBS, game clip tools) placed with all of them playing in
// [from, to): everything is heard twice, too loud - say so with the Mix clips to turn off (the user's import presets
// or the game template mute the Mix; the default plays every stream)
void noteDoubledMix(Session& s, const MediaInfo& m, int from, int to)
{
    if (m.audioStreamCount() < 2) return;
    QJsonArray mixClips;
    QStringList singles;
    for (const Track& t : s.project.timeline().audio) {
        if (t.muted) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.mediaPath != m.path || c.end() <= from || c.start >= to) continue;
            const QString title = m.audioStreamName(c.audioStream);
            if (StreamPresets::isMixTitle(title)) mixClips << c.id;
            else if (!singles.contains(title)) singles << title;
        }
    }
    if (mixClips.isEmpty() || singles.isEmpty()) return;
    s.notes << QString("%1: its Mix stream plays together with its single streams (%2) - everything is heard twice; "
                       "{op:'disable', clips:%3} turns the Mix off (or `new` with template game mutes it on import)")
                   .arg(QFileInfo(m.path).fileName(), singles.join(", "),
                        QString::fromUtf8(QJsonDocument(mixClips).toJson(QJsonDocument::Compact)));
}

// What the timeline held before an op placed clips: its clip ids and how many audio tracks it had
struct Placing {
    QSet<int> ids;
    int audioTracks = 0;
    explicit Placing(const Timeline& tl) : audioTracks(int(tl.audio.size()))
    {
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : tl.tracks(k))
                for (const Clip& c : t.clips) ids << c.id;
    }
    bool isNew(const Clip& c) const { return !ids.contains(c.id); }
};

// audio_streams: [0, 3], "System Output" or "0,3" - only these audio streams of `m` stay of what the op just placed
// (a game clip's Discord, microphone and music left out in one go, t6s duel 18.11.); clips that were there before
// stay, and the audio tracks the op made for the streams left out go again
void onlyStreams(Session& s, const QJsonObject& op, const MediaInfo& m, const Placing& before)
{
    if (!op.contains("audio_streams") || !m.hasAudio) return;
    const QJsonValue v = op.value("audio_streams");
    QStringList spec;
    if (v.isArray())
        for (const QJsonValue& x : v.toArray()) spec << (x.isDouble() ? QString::number(x.toInt()) : x.toString());
    else
        spec << (v.isDouble() ? QString::number(v.toInt()) : v.toString());
    const QVector<int> keep = audioStreamsOf(m, spec.join(','));
    QSet<int> drop;
    for (const Track& t : s.project.timeline().audio)
        for (const Clip& c : t.clips)
            if (before.isNew(c) && c.mediaPath == m.path && !keep.contains(c.audioStream)) drop << c.id;
    if (drop.isEmpty()) return;
    s.selection.set(drop);
    s.editor.deleteSelection();
    s.selection.clear();
    for (int i = int(s.project.timeline().audio.size()) - 1; i >= before.audioTracks; --i) {
        const TrackRef r{TrackKind::Audio, i};
        if (s.project.timeline().audio[i].clips.isEmpty() && s.project.timeline().audio.size() > 1 && s.editor.canRemoveTrack(r))
            s.editor.removeTrack(r);
    }
}

// No track given and the file's only sound went past a muted template track (Editor::unmutedSoundTrack): say where
void noteMovedSound(Session& s, const QJsonObject& op, const MediaInfo& m, const Placing& before)
{
    const Timeline& tl = s.project.timeline();
    // The same condition as the redirect (one placed stream after the import presets)
    if (op.contains("track") || s.editor.streamPresets().placements(m).size() != 1 || tl.audio.isEmpty()
        || !tl.audio[0].muted)
        return;
    QStringList where;    // "A2 (0:00-0:04)" per new sound clip not on A1
    QStringList tracks;
    int total = 0;
    for (int i = 0; i < tl.audio.size(); ++i)
        for (const Clip& c : tl.audio[i].clips) {
            if (!before.isNew(c) || c.mediaPath != m.path) continue;
            ++total;
            if (i == 0) continue;
            where << QString("%1 %2-%3").arg(trackName({TrackKind::Audio, i}), tc(c.start, s.format()), tc(c.end(), s.format()));
            if (!tracks.contains(trackName({TrackKind::Audio, i}))) tracks << trackName({TrackKind::Audio, i});
        }
    if (where.isEmpty()) return;
    const QString name = tl.audio[0].name.trimmed();
    const QString a1 = "A1" + (name.isEmpty() ? QString() : " '" + name + "'");
    // One clip: where it went; several (a keep with ranges): which ones, the others stayed on A1 (over material)
    s.notes << (total == 1 || where.size() == total
                    ? QString("%1 has a single audio stream: its sound went onto %2, not onto the muted %3 (it would "
                              "be silent there)%4; track:'A1' places it there anyway")
                          .arg(QFileInfo(m.path).fileName(), tracks.join(", "), a1,
                               total > 1 ? " - every range" : QString())
                    : QString("%1 has a single audio stream: the sound of %2 of %3 ranges went onto an unmuted track "
                              "instead of the muted %4 (%5); the others lie on %4 (placed over material); "
                              "track:'A1' places all there")
                          .arg(QFileInfo(m.path).fileName())
                          .arg(where.size())
                          .arg(total)
                          .arg(a1, where.join(", ")));
}

// interpolate on the video clips of `m` an op just placed in [from, to) (slowest = its slowest speed)
void placedInterpolate(Session& s, const QJsonObject& op, const MediaInfo& m, int from, int to, double slowest)
{
    if (!op.contains("interpolate") && slowest >= 1) return;
    QVector<int> ids;
    for (const Track& t : s.project.timeline().video)
        for (const Clip& c : t.clips)
            if (c.mediaPath == m.path && c.start >= from && c.start < to) ids << c.id;
    if (!ids.isEmpty()) applyInterpolate(s, op, ids, slowest);
}

// video_only / audio_only: the picture or the sound of the file only (a file without that part: an error)
Editor::PlaceParts partsOf(const QJsonObject& op, const MediaInfo& m)
{
    const bool video = op.value("video_only").toBool(), audio = op.value("audio_only").toBool();
    if (video && audio) fail("BAD_ARGUMENT", "video_only and audio_only exclude each other");
    if (video && !m.hasVideo) fail("BAD_ARGUMENT", QFileInfo(m.path).fileName() + " has no picture for video_only");
    if (audio && !m.hasAudio) fail("BAD_ARGUMENT", QFileInfo(m.path).fileName() + " has no sound for audio_only");
    return video ? Editor::PlaceParts::Picture : audio ? Editor::PlaceParts::Sound : Editor::PlaceParts::Both;
}

// A given `at` 1-2 frames after a clip's end on the track the clip goes to: a gap that flashes black, from rounding
// seconds of retimed lengths (03-#2: keep ranges with speeds, the next `at` summed up by the AI). Closed with a note.
int closeTinyGap(Session& s, const QJsonObject& op, int at, int track, const QString& name)
{
    if (!op.contains("at") || op.value("audio_only").toBool()) return at;
    const Timeline& tl = s.project.timeline();
    const int index = track >= 0 ? track : 0;
    if (index >= tl.video.size()) return at;
    const Clip* before = nullptr;
    for (const Clip& c : tl.video[index].clips) {
        if (c.start < at && c.end() > at - 3 && c.end() <= at) before = &c;
        if (c.start < at && c.end() > at) return at; // `at` inside a clip: overwriting is asked for
    }
    if (!before || before->end() == at) return at;
    s.notes << QString("%1: at %2 lay %3 frame(s) after the end of clip %4 - placed at its end %5 (a gap that short "
                       "flashes black)")
                   .arg(name, tc(at, s.format()))
                   .arg(at - before->end())
                   .arg(before->id)
                   .arg(tc(before->end(), s.format()));
    return before->end();
}

// A retimed clip has whole frames and never shows a picture past `out`: depending on where `in` falls it can be more
// than half a frame shorter than the range / speed. Said with the `out` that gives the frame back (a cut meant for a
// beat ended one frame early without a word)
void noteRoundedLength(Session& s, const QString& opName, const MediaInfo& m, int in, int out, double speed, int len)
{
    if (m.isImage || speed == 1.0) return;
    const double exact = (out - in) / speed;
    if (exact - len < 0.5) return;
    QString more;
    for (int o = out + 1; o <= m.length && o <= out + int(std::ceil(speed)) + 1 && more.isEmpty(); ++o)
        if (RetimeMap::materialForPicture(o, speed) - RetimeMap::materialForPicture(in, speed) > len)
            more = QString("; out %1 makes it %2")
                       .arg(o)
                       .arg(RetimeMap::materialForPicture(o, speed) - RetimeMap::materialForPicture(in, speed));
    s.notes << QString("%1: %2 source frames at speed %3 are %4 frames (%5 rounded down: nothing past 'out' is shown)%6")
                   .arg(opName)
                   .arg(out - in)
                   .arg(speed)
                   .arg(len)
                   .arg(exact, 0, 'f', 2)
                   .arg(more);
}

void opPlace(Session& s, const QJsonObject& op, bool append)
{
    const PresetsScope presets(s, op);
    const MediaInfo m = s.media(op.value("media").toString());
    const QString opName = append ? QStringLiteral("append") : QStringLiteral("place");
    int in = 0, out = 0;
    sourceRange(s, op, m, &in, &out, opName);
    const int track = op.contains("track") ? parseTrack(op.value("track")) : -1; // -1: may pass a muted template track
    const int at = closeTinyGap(s, op, append ? timeOf(s, op, "at", endOf(s)) : timeOf(s, op, "at"), track, opName);
    const double speed = op.contains("speed") ? numberOf(op, "speed", Retime::kMinSpeed, Retime::kMaxSpeed) : 1.0;
    checkPlacedEnd(at, in, out, speed, m);
    const Placing before(s.project.timeline());
    const int len = s.editor.placeSourceRange(m.path, in, out - 1, at, track, speed, partsOf(op, m));
    if (len > 0) noteRoundedLength(s, opName, m, in, out, speed, len);
    onlyStreams(s, op, m, before);
    noteMovedSound(s, op, m, before);
    noteDoubledMix(s, m, at, at + len);
    placedInterpolate(s, op, m, at, at + len, speed);
}

const QStringList kKeepRangeKeys{"from", "to", "start", "end", "speed"};
// Tolerated read-only fields emitted by analysis producers so their output arrays can be fed straight back into
// keep.ranges and delete_range.ranges without stripping (built from the constants next to each producer)
const QStringList& keepRangeAnswerKeys()
{
    static const QStringList keys = kRangeExtraKeys + kHighlightCandidateExtraKeys + kPeaksRangeExtraKeys
                                    + kTranscribeRangeExtraKeys + kBeatBreakExtraKeys;
    return keys;
}
const QStringList& deleteRangeAnswerKeys()
{
    static const QStringList keys = kRangeExtraKeys + kTranscribeRangeExtraKeys + kPauseRangeExtraKeys
                                    + kHighlightCandidateExtraKeys + kPeaksRangeExtraKeys + kBeatBreakExtraKeys;
    return keys;
}
const QStringList kAlignGridKeys{"first", "every"};
const QStringList kAlignGridsKeys{"first", "every", "until", "beats", "bar_one", "bpm", "confidence"}; // a list of them: `beats` sections
const QStringList kReadableKeys{"lines", "line_chars", "cps", "min", "pause"};
const QStringList kSubWordKeys{"from", "to", "text"};
const QStringList kSubCueKeys{"from", "to", "text", "words"};

void opKeep(Session& s, const QJsonObject& op)
{
    const PresetsScope presets(s, op);
    const MediaInfo m = s.media(op.value("media").toString());
    const int track = op.contains("track") ? parseTrack(op.value("track")) : -1; // -1: may pass a muted template track
    int at = closeTinyGap(s, op, timeOf(s, op, "at", endOf(s)), track, "keep");
    const int start = at;
    const Placing before(s.project.timeline());
    const Editor::PlaceParts parts = partsOf(op, m);
    double slowest = 1;
    QJsonArray ranges = op.value("ranges").toArray();
    // One range written another way (small models): a flat pair, 'range', or from/to on the op itself
    const auto pair = [](const QJsonArray& a) { return a.size() == 2 && !a[0].isArray() && !a[0].isObject(); };
    QString other;
    if (pair(ranges)) other = "ranges:[from, to]";
    else if (ranges.isEmpty() && op.value("range").isArray()) other = "range";
    else if (ranges.isEmpty() && op.contains("from") && op.contains("to")) other = "from/to";
    if (!other.isEmpty()) {
        ranges = QJsonArray{other == "range"     ? op.value("range").toArray()
                            : other == "from/to" ? QJsonArray{op.value("from"), op.value("to")}
                                                 : ranges};
        s.notes << QString("keep: %1 read as ranges:[[from, to]] (one range; several: [[from, to], [from, to]])")
                       .arg(other);
    }
    if (ranges.isEmpty())
        fail("BAD_ARGUMENT", "missing 'ranges': the parts of the source to keep in order, e.g. "
                             "{\"op\":\"keep\",\"media\":\"/path/to/clip.mkv\",\"ranges\":[[\"2s\",\"5.5s\"],[\"10s\",\"12s\"]]}");
    for (int i = 0; i < ranges.size(); ++i) {
        const QJsonValue& r = ranges[i];
        const QJsonObject o = r.toObject();
        if (r.isObject()) checkObjectKeys(o, kKeepRangeKeys, QString("ranges[%1]").arg(i), keepRangeAnswerKeys());
        // "2s-5s", ["5s"] or {from} without to had no in/out: the whole file was placed, silently
        QJsonValue rf, rt;
        if (!rangeEnds(r, &rf, &rt))
            fail("BAD_ARGUMENT", QString("keep: %1 is no range - ranges are [from, to] pairs (or {from, to})")
                                     .arg(jsonSnippet(r)));
        QJsonObject sub{{"in", rf}, {"out", rt}};
        int in = 0, out = 0;
        sourceRange(s, sub, m, &in, &out, QStringLiteral("keep"));
        // speed: of this range, else of the whole op
        const QJsonObject sp = o.contains("speed") ? o : op;
        const double speed = sp.contains("speed") ? numberOf(sp, "speed", Retime::kMinSpeed, Retime::kMaxSpeed) : 1.0;
        checkPlacedEnd(at, in, out, speed, m);
        at += s.editor.placeSourceRange(m.path, in, out - 1, at, track, speed, parts);
        slowest = std::min(slowest, speed);
    }
    onlyStreams(s, op, m, before);
    noteMovedSound(s, op, m, before);
    noteDoubledMix(s, m, start, at);
    placedInterpolate(s, op, m, start, at, slowest);
}

// Events (kills) onto the beat: each clip's content slips until its event lies on the nearest target (a beat, a bar
// one); the cuts stay where they are. One event per clip, the first; then accents on where the events ended up
// (CS2 report 28.10.: cuts on the beat, the kills inside the clips beside it)
void opAlign(Session& s, const QJsonObject& op)
{
    const ProjectFormat& f = s.format();
    const Timeline& tl = s.project.timeline();
    const bool eventsArray = op.value("events").isArray();
    const QJsonArray events = eventsArray ? op.value("events").toArray() : QJsonArray{op.value("events")};
    if (events.isEmpty() || events.first().isUndefined())
        fail("BAD_ARGUMENT", "missing 'events': the moments to put on the beat, e.g. the hit_s of `highlights` as "
                             "[{media:'/path/clip.mkv', source:'7.67s'}]");
    // Targets: a list of times, or a grid {first, every} (the beat_phase and beat_period of `beats` on the project,
    // or its downbeats for bar ones)
    const QJsonValue to = op.value("to");
    QVector<int> list;
    double first = 0, every = 0, grids = 0; // grids: the shortest step of a list of grids
    if (to.isArray()) {
        const QJsonArray arr = to.toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QJsonObject g = arr[i].toObject();
            if (!g.contains("first")) {
                list << timeValue(s, arr[i], QString("to[%1]").arg(i));
                continue;
            }
            // A grid with an end, as the sections of `beats` are: its beats as times
            const QString what = QString("to[%1]").arg(i);
            checkObjectKeys(g, kAlignGridsKeys, what);
            const double fps = f.rate.fps();
            const auto secs = [&](const char* key) {
                const QJsonValue v = g.value(key);
                return v.isDouble() ? v.toDouble() : parseTime(v, f, what + "." + key) / fps;
            };
            if (!g.contains("every") || !g.contains("until"))
                fail("BAD_ARGUMENT", what + ": a grid in a list needs {first:<s>, every:<s>, until:<s>}, as the sections of `beats` are");
            const double from = secs("first") * fps, step = secs("every") * fps, until = secs("until") * fps;
            if (!(step >= 1) || !(from >= 0) || !(until > from) || until > double(kMaxFrame) || (until - from) / step > 100000)
                fail("BAD_ARGUMENT", what + ": first before until, every at least one frame");
            // As many as it says; else those before `until`, without one right before the first beat of the next grid
            // (where the beat jumps, the gap is half a beat too short for it)
            const double next = i + 1 < arr.size() && arr[i + 1].toObject().value("first").isDouble() ? arr[i + 1]["first"].toDouble() * fps : until + step;
            const double most = g.contains("beats") ? g.value("beats").toDouble() : 100000;
            for (int k = 0; k < most && from + k * step < until - 0.5; ++k)
                if (g.contains("beats") || from + k * step < next - 0.55 * step) list << int(std::lround(from + k * step));
            grids = grids > 0 ? std::min(grids, step) : step;
        }
        std::sort(list.begin(), list.end());
        if (list.isEmpty()) fail("BAD_ARGUMENT", "'to' is an empty list");
    } else if (to.isObject()) {
        const QJsonObject g = to.toObject();
        checkObjectKeys(g, kAlignGridKeys, "to");
        if (!g.contains("first") || !g.contains("every"))
            fail("BAD_ARGUMENT", "'to' is a list of times or a grid {first:<s>, every:<s>}: `beats` on the project (its "
                                 "music track) gives beat_phase.s/beat_period.s, or downbeats.s/every_s for bar ones");
        const double fps = f.rate.fps();
        const auto secs = [&](const char* key) {
            const QJsonValue v = g.value(key);
            // Seconds as `beats` gives them (beat_period.s = 0.34286) need more than whole frames
            if (v.isDouble()) return v.toDouble();
            return parseTime(v, f, QString("to.") + key) / fps;
        };
        first = secs("first") * fps;
        every = secs("every") * fps;
        if (every < 1) fail("BAD_ARGUMENT", "to.every must be at least one frame");
        // Unchecked seconds (every:1e12) made the casts to int below undefined
        if (!std::isfinite(first) || first < 0 || first > double(kMaxFrame))
            fail("BAD_ARGUMENT", "to.first must be a time from 0 up to the project's limit");
        if (!std::isfinite(every) || every > double(kMaxFrame))
            fail("BAD_ARGUMENT", "to.every must be a time up to the project's limit");
    } else {
        fail("BAD_ARGUMENT", "'to' is a list of times or a grid {first:<s>, every:<s>}: `beats` on the project (its "
                             "music track) gives beat_phase.s/beat_period.s, or downbeats.s/every_s for bar ones");
    }
    const auto nearest = [&](int t) {
        if (!list.isEmpty())
            return *std::min_element(list.begin(), list.end(), [t](int a, int b) { return std::abs(a - t) < std::abs(b - t); });
        return int(std::lround(first + std::round((t - first) / every) * every));
    };
    const int maxShift = op.contains("max_shift") ? timeOf(s, op, "max_shift")
                         : every > 0           ? int(std::ceil(every / 2))
                         : grids > 0           ? int(std::ceil(grids / 2))
                                               : int(std::lround(f.rate.fps()));

    // The clip that shows each event: the one named, the clip of that file playing it, else the top video clip there
    const auto clipAt = [&](const QJsonValue& v, int t) -> const Clip* {
        const QJsonObject r = v.toObject();
        if (r.contains("clip")) return &clipOf(s, r);
        const QString path = r.contains("media") ? absolute(r.value("media").toString()) : QString();
        for (const QVector<Track>* tracks : {&tl.video, &tl.audio})
            for (int i = tracks->size() - 1; i >= 0; --i) {
                const Track& track = (*tracks)[i];
                if (tracks == &tl.video && track.hidden) continue;
                for (const Clip& c : track.clips)
                    if (c.kind == ClipKind::Media && c.enabled && t >= c.start && t < c.end()
                        && (path.isEmpty() ? tracks == &tl.video : PathKey::same(c.mediaPath, path)))
                        return &c;
            }
        return nullptr;
    };
    QVector<int> done, landed;
    QJsonArray report;
    for (int i = 0; i < events.size(); ++i) {
        const QJsonValue& v = events[i];
        const int t = timeValue(s, v, eventsArray ? QString("events[%1]").arg(i) : QStringLiteral("events"));
        const Clip* c = clipAt(v, t);
        if (!c) fail("NOT_FOUND", QString("no media clip plays the event at %1").arg(tc(t, f)));
        const int id = c->id;
        QJsonObject r{{"event", tc(t, f)}, {"clip", id}};
        if (done.contains(id)) {
            // A second kill in the same clip moves with the first one
            r["note"] = "same clip as an earlier event: moved with it";
            report << r;
            continue;
        }
        done << id;
        const int target = nearest(t);
        if (std::abs(target - t) > maxShift) {
            r["note"] = QString("nearest target %1 is more than max_shift away: left alone").arg(tc(target, f));
            landed << t;
            report << r;
            continue;
        }
        // Slip: the content moves, the clip (and its linked sound) stays; less material at the edge = less shift
        const TimelineOps::TrimEdit e = s.editor.trimEdit(TimelineOps::TrimKind::Slip, id, TimelineOps::Edge::Start);
        const int want = t - target;
        const int got = e.isNull() || want == 0 ? 0 : s.editor.clampTrimEdit(e, want);
        if (got != 0) s.editor.applyTrimEdit(e, got);
        r["to"] = tc(t - got, f);
        r["shift_frames"] = -got;
        if (got != want) r["note"] = QString("not enough material in the file to slip it all the way (%1 frames off)").arg(want - got);
        landed << t - got;
        report << r;
    }
    s.notes << "align: " + QString::fromUtf8(QJsonDocument(report).toJson(QJsonDocument::Compact));
    // Accents on the events where they are now (accent:false = none)
    const QJsonValue accent = op.value("accent");
    if (accent.isUndefined() || accent.toBool(true) == false || accent.isNull()) return;
    QJsonObject a{{"op", "accent"}, {"preset", accent.isString() ? accent.toString() : "hit"}};
    QJsonArray at;
    for (int t : landed) at << t;
    a["at"] = at;
    if (op.contains("strength")) a["strength"] = op.value("strength");
    applyOp(s, a);
}

// The clips an op on whole clips acts on (delete, enable, disable): a picture takes its sound along (like a click in
// the timeline), a sound clip named alone goes alone (the unwanted streams of a recording in one op, the Mix of a game
// clip), its picture and the other streams stay; linked:true/false = all partners / exactly the given clips. Notes
// say which partners went along or stayed.
QVector<int> pictureTakesSound(Session& s, const QJsonObject& op, const QString& name)
{
    if (op.contains("linked")) return clipIds(s, op, true);
    QJsonObject alone = op;
    alone["linked"] = false;
    const Timeline& tl = s.project.timeline();
    const QVector<int> named = clipIds(s, alone, true);
    QVector<int> pictures, ids;
    for (int id : named) {
        TrackRef r;
        if (TimelineOps::findClip(tl, id, &r) && r.kind == TrackKind::Video) pictures << id;
        else ids << id;
    }
    ids = s.editor.withLinked(pictures) + ids;
    QJsonArray along, kept;
    for (int id : ids)
        if (!named.contains(id)) along << id;
    for (int id : s.editor.withLinked(ids))
        if (!ids.contains(id)) kept << id;
    const auto list = [](const QJsonArray& a) { return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact)); };
    if (!along.isEmpty())
        s.notes << QString("%1: the picture took its linked sound %2 along (linked:false = only the named clips)")
                       .arg(name, list(along));
    if (!kept.isEmpty())
        s.notes << QString("%1: only the named sound clips; their linked partners %2 stay (linked:true = them too)")
                       .arg(name, list(kept));
    return ids;
}

void opDelete(Session& s, const QJsonObject& op)
{
    // A ripple moves the partners' tracks too: they go along unless linked:false
    const QVector<int> ids = withGroups(s, op, op.value("ripple").toBool() ? clipIds(s, op, true)
                                                                           : pictureTakesSound(s, op, "delete"), "delete");
    s.selection.set(QSet<int>(ids.begin(), ids.end()));
    if (op.value("ripple").toBool()) s.editor.rippleDeleteSelection();
    else s.editor.deleteSelection();
}

// enable/disable: a picture with its sound, a sound clip alone (12-B1: disabling the Mix of a game clip turned the
// picture and every stream off); kill feed copies follow their clip
void opEnable(Session& s, const QJsonObject& op, bool on)
{
    QVector<int> ids;
    for (int id : withGroups(s, op, pictureTakesSound(s, op, on ? "enable" : "disable"), on ? "enable" : "disable"))
        if (s.editor.isSubtitle(id)) fail("BAD_ARGUMENT", QString("%1 is a subtitle: delete it or change its text").arg(id));
        else ids << id;
    s.editor.modifyClips(s.editor.withCopies(ids), on ? "Enable" : "Disable", [on](Clip& c) { c.enabled = on; });
}

void opMove(Session& s, const QJsonObject& op)
{
    const QJsonValue by = op.value("by");
    int delta = parseSignedTime(by, s.format(), "by");
    // Subtitle ids too: Editor::moveClips moves them along in time (clipIds puts them behind the clips); group:true
    // moves the clips' groups along
    const QVector<int> ids = withGroups(s, op, clipIds(s, op, true), "move");
    const Timeline& tl = s.project.timeline();
    if (op.contains("to")) {
        // 'to' places the first id given, a clip or a subtitle
        const QJsonValue v = op.value("clips");
        const int given = (v.isArray() ? v.toArray().first() : v.isDouble() ? v : op.value("clip")).toVariant().toInt();
        const SubtitleCue* cue = Subtitles::find(tl, given);
        delta = timeOf(s, op, "to") - (cue ? cue->start : clipOf(s, {{"clip", given}}).start);
    }
    qint64 lastEnd = 0;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(tl, id)) lastEnd = std::max<qint64>(lastEnd, c->end());
        else if (const SubtitleCue* q = Subtitles::find(tl, id)) lastEnd = std::max<qint64>(lastEnd, q->end);
    checkFrameLimit(lastEnd + delta, "move: the last clip");
    const int trackDelta = op.value("track_delta").toInt();
    // A whole group changes tracks as one or not at all (findings 2026-11-26 F3): a clamped track_delta or a locked
    // target track is refused, never answered with a move that left the tracks as they were
    const bool whole = groupFlag(op) && !TimelineOps::groupsOf(tl, ids).isEmpty();
    if (whole && trackDelta != 0) {
        const QVector<int> moving = s.editor.withCopies(s.editor.editable(ids));
        const int dt = s.editor.clampTrackDelta(moving, TrackKind::Video, trackDelta);
        if (dt != trackDelta)
            fail("BAD_ARGUMENT",
                 trackDelta < 0
                     ? QString("move: the group cannot move %1 tracks - its lowest clip would go below the first track "
                               "(at most %2 here); nothing moved")
                           .arg(trackDelta)
                           .arg(dt)
                     : QString("move: the group cannot move %1 tracks up - its lowest clip would go past the last "
                               "track (clips above it get new tracks, the lowest one does not; add_track makes more; "
                               "at most %2 here); nothing moved")
                           .arg(trackDelta)
                           .arg(dt));
        for (const TrackRef& r : TimelineOps::tracksOf(tl, moving))
            if (s.editor.isTrackLocked({r.kind, r.index + dt}))
                fail("BAD_ARGUMENT", QString("move: track %1 is locked - the group cannot move onto it; nothing moved")
                                         .arg(trackShortName({r.kind, r.index + dt})));
    }
    const Timeline before = tl; // (a group move that overwrites says so)
    TrackRef from;
    const Clip* first = TimelineOps::findClip(s.project.timeline(), ids.first(), &from);
    const int startBefore = first ? first->start : 0;
    s.editor.moveClips(ids, delta, TrackKind::Video, trackDelta);
    if (whole) {
        QJsonArray hit; // clips outside the move that it cut or removed
        const QSet<int> moved(ids.begin(), ids.end());
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : before.tracks(k))
                for (const Clip& c : t.clips) {
                    if (moved.contains(c.id)) continue;
                    const Clip* now = TimelineOps::findClip(s.project.timeline(), c.id);
                    if (!now || now->length() != c.length()) hit << c.id; // (moved up by the magnet: no hit)
                }
        if (!hit.isEmpty())
            s.notes << QString("move: the group overwrote clips %1 (cut or removed where it landed; undo brings them back)")
                           .arg(QString::fromUtf8(QJsonDocument(hit).toJson(QJsonDocument::Compact)));
    }
    // Less than asked (before the timeline start, past the first or last track): say so (12-B8)
    TrackRef to;
    const Clip* after = TimelineOps::findClip(s.project.timeline(), ids.first(), &to);
    if (!first || !after) return;
    const int moved = after->start - startBefore, movedTracks = to.index - from.index;
    if (moved != delta)
        s.notes << QString("move: moved by %1 of %2 frames (clips stop at the timeline start)")
                       .arg(moved).arg(delta);
    if (movedTracks != trackDelta)
        s.notes << QString("move: track_delta %1 of %2 (not below the first nor above the last track; add_track makes "
                           "more)")
                       .arg(movedTracks).arg(trackDelta);
}

// Fade handles of the clips; a video clip's sound fades along unless linked:false. Sound alone does not take the
// picture with it (TikTok agent 28.10.: audio fades at every cut gave black frames there) unless linked:true
void opFade(Session& s, const QJsonObject& op)
{
    if (!op.contains("in") && !op.contains("out")) fail("BAD_ARGUMENT", "missing 'in' and/or 'out' (fade lengths)");
    QJsonObject sel = op;
    if (!op.contains("linked")) {
        bool video = false;
        QJsonObject named = op;
        named["linked"] = false;
        for (int id : clipIds(s, named)) {
            TrackRef where;
            if (TimelineOps::findClip(s.project.timeline(), id, &where) && where.kind == TrackKind::Video) video = true;
        }
        if (!video) sel["linked"] = false;
    }
    for (int id : clipIds(s, sel)) {
        if (s.editor.isSubtitle(id)) continue;
        if (op.contains("in")) s.editor.setClipFade(id, TimelineOps::Edge::Start, spanOf(s, op, "in"));
        if (op.contains("out")) s.editor.setClipFade(id, TimelineOps::Edge::End, spanOf(s, op, "out"));
    }
}

void opSubtitle(Session& s, const QJsonObject& op)
{
    // New cue at `at`, or (with id) change text/timing/style override of an existing one
    const bool hasStyle = op.contains("style");
    const QJsonValue styleVal = op.value("style");
    if (hasStyle && !styleVal.isNull() && !styleVal.isObject())
        fail("BAD_ARGUMENT", "style: must be an object (or null to reset)");
    const BrandKit kit = hasStyle && styleVal.isObject() ? s.project.effectiveBrand() : BrandKit{};
    if (hasStyle && styleVal.isObject()) { // validate style keys/values before mutating
        SubtitleStyleOverride probe;
        applySubtitleStyleOverride(probe, styleVal.toObject(), kit);
    }
    Editor& ed = s.editor;
    int id = op.value("id").toInt();
    if (id) {
        int track = -1;
        if (!Subtitles::find(s.project.timeline(), id, &track))
            fail("NOT_FOUND", QString("no subtitle with id %1").arg(id));
        if (s.project.timeline().subtitles[track].locked) // the editor leaves it alone: say so instead of "ok"
            fail("FAILED", QString("subtitle %1 is on a locked subtitle track (unlock it with {op:'track', track:'ST%2', "
                                   "lock:false})").arg(id).arg(track + 1));
        if (op.contains("text")) ed.setSubtitleText(id, op.value("text").toString());
    } else {
        if (!op.contains("text")) fail("BAD_ARGUMENT", "missing 'text'");
        id = ed.addSubtitle(timeOf(s, op, "at"), parseSubtitleTrack(op.value("track")), op.value("text").toString());
        if (!id) fail("FAILED", "a subtitle already starts there or the subtitle track is locked");
    }
    const SubtitleCue c = *Subtitles::find(s.project.timeline(), id);
    const int start = op.contains("at") ? timeOf(s, op, "at") : c.start;
    qint64 stop = op.contains("to") ? timeOf(s, op, "to") : qint64(start) + c.length();
    if (op.contains("duration")) stop = qint64(start) + timeOf(s, op, "duration");
    if (stop <= start) fail("BAD_ARGUMENT", "'to' must be after 'at'");
    checkFrameLimit(stop, "subtitle");
    if (start != c.start || stop != c.end) {
        ed.setSubtitleTiming(id, start, int(stop)); // stops at the neighbours
        // Cues never overlap: say where it stopped (a merge has to delete the next cue before it extends this one)
        const SubtitleCue* now = Subtitles::find(s.project.timeline(), id);
        if (now && (now->start != start || now->end != stop))
            s.notes << QString("subtitle %1 is %2-%3 instead of %4-%5: cues on a track do not overlap, it stops at its "
                               "neighbour (delete or move that one first)")
                           .arg(id)
                           .arg(now->start)
                           .arg(now->end)
                           .arg(start)
                           .arg(stop);
    }
    if (hasStyle) {
        if (styleVal.isNull()) {
            ed.resetSubtitleCueStyle({id});
        } else {
            const QJsonObject so = styleVal.toObject();
            ed.setSubtitleCueStyle({id}, "Subtitle style",
                                   [&](SubtitleStyleOverride& ov) { applySubtitleStyleOverride(ov, so, kit); });
        }
    }
}

// readable: true or {lines, line_chars, cps, min, pause} (Subtitles::ReadableRules); false/missing = as given
bool readableRules(const QJsonObject& op, Subtitles::ReadableRules* r)
{
    const QJsonValue v = op.value("readable");
    if (v.isUndefined() || v.isNull() || (v.isBool() && !v.toBool())) return false;
    if (!v.isBool() && !v.isObject()) fail("BAD_ARGUMENT", "readable must be true or {lines, line_chars, cps, min, pause}");
    const QJsonObject o = v.toObject();
    if (v.isObject()) checkObjectKeys(o, kReadableKeys, "readable");
    if (o.contains("lines")) r->lines = int(numberOf(o, "lines", 1, 4));
    if (o.contains("line_chars")) r->lineChars = int(numberOf(o, "line_chars", 10, 200));
    if (o.contains("cps")) r->cps = numberOf(o, "cps", 5, 60);
    if (o.contains("min")) r->minSeconds = numberOf(o, "min", 0, 10);
    if (o.contains("pause")) r->pause = numberOf(o, "pause", 0, 10);
    return true;
}

void opSubtitles(Session& s, const QJsonObject& op)
{
    // A whole new subtitle track: from an SRT file, a list of cues or of words; or an existing track regrouped
    QVector<SubtitleCue> cues;
    QString trackName = op.value("name").toString();
    // Cue length: given = regrouped to it; words without one: auto (short cues on a vertical timeline); readable
    // alone: normal (1-2 lines). The readable object changes single rules on top.
    const bool lengthGiven = op.contains("length");
    Subtitles::CueLength length = op.contains("words") ? Subtitles::CueLength::Auto : Subtitles::CueLength::Normal;
    if (lengthGiven && !Subtitles::parseCueLength(op.value("length").toString(), &length))
        fail("BAD_ARGUMENT", QString("length must be auto, normal, short or very_short (not '%1')")
                                 .arg(op.value("length").toVariant().toString()));
    length = Subtitles::resolve(length, s.format().size());
    Subtitles::ReadableRules rules = Subtitles::rulesFor(length);
    const bool readable = readableRules(op, &rules) || op.contains("words") || lengthGiven;
    const bool shortCues = length == Subtitles::CueLength::Short || length == Subtitles::CueLength::VeryShort;
    const double fps = s.format().rate.fps();
    if (op.contains("srt")) {
        const QString path = absolute(op.value("srt").toString());
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) fail("NOT_FOUND", "cannot read " + path);
        int skipped = 0;
        cues = Subtitles::parseSrt(f.readAll(), s.project.frameRate(), &skipped);
        if (skipped > 0)
            s.notes << QString("subtitles: %1 broken entr%2 in %3 skipped (no readable time line, times like "
                               "00:01:02,500 --> 00:01:04,000, or no text)")
                           .arg(skipped)
                           .arg(skipped == 1 ? "y" : "ies")
                           .arg(QFileInfo(path).fileName());
        if (trackName.isEmpty()) trackName = QFileInfo(path).completeBaseName();
    } else if (op.contains("words")) {
        // One cue per word with its time: grouped into readable cues below, the word times kept
        const QJsonArray arr = op.value("words").toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString where = QString("words[%1]").arg(i);
            if (!arr[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {from, to, text}");
            const QJsonObject o = arr[i].toObject();
            checkObjectKeys(o, kSubWordKeys, where, kRangeExtraKeys);
            if (!o.contains("from")) fail("BAD_ARGUMENT", QString("%1: missing 'from'").arg(where));
            if (!o.contains("to")) fail("BAD_ARGUMENT", QString("%1: missing 'to'").arg(where));
            const int from = timeValue(s, o.value("from"), where + ".from");
            const int to = std::max(from + 1, timeValue(s, o.value("to"), where + ".to"));
            const QString text = o.value("text").toString().simplified();
            if (text.isEmpty()) continue;
            SubtitleCue c{0, from, to, text};
            if (!text.contains(' ')) c.words = {CueWord{0, to - from}};
            cues << c;
        }
        std::sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) { return a.start < b.start; });
        for (int i = 1; i < cues.size(); ++i) // overlapping word times (whisper): each word ends where the next starts
            if (cues[i - 1].end > cues[i].start) {
                cues[i - 1].end = std::max(cues[i - 1].start + 1, cues[i].start);
                if (!cues[i - 1].words.isEmpty()) cues[i - 1].words[0].to = cues[i - 1].length();
            }
    } else if (op.contains("cues")) {
        const QJsonArray arr = op.value("cues").toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QString where = QString("cues[%1]").arg(i);
            if (!arr[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {from, to, text, words?}");
            const QJsonObject o = arr[i].toObject();
            checkObjectKeys(o, kSubCueKeys, where, kRangeExtraKeys);
            if (!o.contains("from")) fail("BAD_ARGUMENT", QString("%1: missing 'from'").arg(where));
            if (!o.contains("to")) fail("BAD_ARGUMENT", QString("%1: missing 'to'").arg(where));
            const int from = timeValue(s, o.value("from"), where + ".from");
            const int to = timeValue(s, o.value("to"), where + ".to");
            if (to <= from) fail("BAD_ARGUMENT", "cue 'to' must be after 'from'");
            SubtitleCue c{0, from, to, o.value("text").toString()};
            // Word times ([[from, to], …] timeline frames, one per word; `transcribe` readable gives them)
            const QJsonArray times = o.value("words").toArray();
            if (!times.isEmpty() && times.size() == c.text.simplified().split(' ', Qt::SkipEmptyParts).size())
                for (const QJsonValue& t : times) {
                    const int a = std::clamp(t[0].toInt() - from, 0, to - from - 1);
                    c.words << CueWord{a, std::clamp(t[1].toInt() - from, a + 1, to - from)};
                }
            cues << c;
        }
        std::sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) { return a.start < b.start; });
    } else if (op.contains("track")) {
        // An existing track regrouped in place
        if (!readable)
            fail("BAD_ARGUMENT", "with only 'track': give readable:true or length:'short' (…) to regroup that track's cues");
        const Timeline& tl = s.project.timeline();
        const int index = parseSubtitleTrack(op.value("track"));
        if (index < 0 || index >= tl.subtitles.size())
            fail("NOT_FOUND", QString("no subtitle track %1").arg(op.value("track").toVariant().toString()));
        const QVector<SubtitleCue> before = tl.subtitles[index].cues;
        if (before.isEmpty()) fail("BAD_ARGUMENT", "that subtitle track has no cues");
        if (tl.subtitles[index].locked) fail("FAILED", "the subtitle track is locked");
        const QVector<SubtitleCue> after = Subtitles::readable(before, fps, rules);
        if (after.isEmpty()) fail("BAD_ARGUMENT", "the cues of that subtitle track have no text: nothing to regroup");
        if (!s.editor.setSubtitleCues(index, after, shortCues ? "Short subtitles" : "Readable subtitles"))
            fail("FAILED", "the subtitle track could not be changed");
        // Word times: the cues' own where they have them (from `transcribe`), otherwise each cue's time shared by
        // the length of its words
        int timed = 0;
        for (const SubtitleCue& c : before)
            timed += !c.words.isEmpty() && c.words.size() == c.text.simplified().split(' ', Qt::SkipEmptyParts).size();
        s.notes << QString("ST%1: %2 cues regrouped into %3 %4 ones (%5)")
                       .arg(index + 1)
                       .arg(before.size())
                       .arg(after.size())
                       .arg(Subtitles::cueLengthKey(length).replace('_', ' '))
                       .arg(timed == before.size() ? QString("word times kept")
                            : timed == 0           ? QString("no word times stored: each cue's time shared by its words' length")
                                                   : QString("%1 of %2 cues had word times, the others shared by length")
                                                         .arg(timed)
                                                         .arg(before.size()));
        return;
    }
    if (cues.isEmpty())
        fail("BAD_ARGUMENT", "no cues (give 'srt' (file), 'cues' ([{from, to, text}, …]) or 'words' ([{from, to, text}, …]))");
    if (readable) cues = Subtitles::readable(cues, fps, rules);
    s.editor.importSubtitles(cues, trackName);
}

// Effect order ({op:'effect', clips, effect, move}): 'up'/'down' one place, 'first'/'last', or a place (1 = rendered
// first) among the movable effects of each clip; the fixed stages keep theirs
void opMoveEffect(Session& s, const QJsonObject& op, const QString& effectId, const EffectDescriptor* d)
{
    if (effectId.isEmpty()) fail("BAD_ARGUMENT", "missing 'effect' (id of the effect to move, as `info` lists it)");
    if (d && d->fixed)
        fail("BAD_ARGUMENT", QString("'%1' is a fixed stage and cannot be moved: stabilize, grade (Color page) and "
                                     "chromakey (Green Screen) always render first, in that order; denoise belongs "
                                     "to the audio clip. Only the other effects follow the clip's order")
                                 .arg(effectId));
    for (const char* other : {"params", "enabled", "remove", "preset"})
        if (op.contains(other))
            fail("BAD_ARGUMENT", QString("'move' only changes the order; put '%1' into its own effect op").arg(other));
    const QJsonValue v = op.value("move");
    const QString where = v.toString();
    const bool place = v.isDouble();
    if (place ? v.toDouble() != std::floor(v.toDouble()) || v.toDouble() < 1 || v.toDouble() > 1000
              : !QStringList{"up", "down", "first", "last"}.contains(where))
        fail("BAD_ARGUMENT", "'move' is 'up' (one place earlier), 'down' (one later), 'first', 'last' or a place "
                             "among the clip's movable effects (1 = rendered first)");
    const QVector<int> targets = d ? clipsOn(s, op, d->video ? TrackKind::Video : TrackKind::Audio,
                                             d->video ? "video effects" : "audio effects")
                                   : clipIds(s, op); // plugin missing here: any clip that has it
    const Timeline& tl = s.project.timeline();
    QVector<int> having;
    for (int id : targets)
        if (const Clip* c = TimelineOps::findClip(tl, id); c && EffectRegistry::has(*c, effectId)) having << id;
    if (having.isEmpty())
        fail("NOT_FOUND", QString("none of the clips has the effect '%1' (`info` lists the effects of each clip)")
                              .arg(effectId));
    bool moved = false;
    if (place) moved = s.editor.moveEffect(having, effectId, v.toInt() - 1);
    else if (where == "up" || where == "down") moved = s.editor.moveEffectBy(having, effectId, where == "up" ? -1 : 1);
    else moved = s.editor.moveEffect(having, effectId, where == "first" ? 0 : std::numeric_limits<int>::max());
    if (!moved) {
        s.notes << QString("'%1' is already at that place (or its track is locked): nothing changed").arg(effectId);
        return;
    }
    // The new order, so the next step needs no `info`
    QStringList orders;
    for (int id : having.mid(0, 8))
        if (const Clip* c = TimelineOps::findClip(s.project.timeline(), id))
            orders << QString("clip %1: %2").arg(id).arg(EffectRegistry::order(*c).join(", "));
    s.notes << "effect order now (rendered first to last, after the fixed stages): " + orders.join("; ")
                   + (having.size() > 8 ? QString("; … %1 more clips").arg(having.size() - 8) : QString());
}

// The answer to an effect id that does not exist: the closest ids and names, and for a blur the background fill (a
// local model asked for "Gaussian Blur" and "Vignette" to blur the bars of a vertical video and gave up)
QString unknownEffect(const QString& effectId)
{
    QStringList ids;
    QHash<QString, QString> byName;
    for (const EffectDescriptor& d : EffectRegistry::all()) {
        ids << d.id;
        byName.insert(d.name.toLower(), d.id);
        byName.insert(QString(d.name).replace(' ', '_').toLower(), d.id);
    }
    QStringList close = ToolText::nearest(effectId, ids);
    for (const QString& n : ToolText::nearest(effectId.toLower(), byName.keys()))
        if (!close.contains(byName.value(n))) close << byName.value(n);
    // "Gaussian Blur" is near no id by spelling: its words are
    for (const QString& word : effectId.toLower().split(QRegularExpression("[^a-z0-9]+"), Qt::SkipEmptyParts))
        if (word.size() >= 4 && ids.contains(word) && !close.contains(word)) close.prepend(word);
    QString msg = QString("no effect '%1'").arg(effectId);
    if (!close.isEmpty()) msg += " - did you mean " + close.mid(0, 3).join(", ") + "?";
    msg += " (see the `effects` command)";
    if (effectId.contains("blur", Qt::CaseInsensitive) || effectId.contains("vignet", Qt::CaseInsensitive)
        || effectId.contains("background", Qt::CaseInsensitive))
        msg += ". A blurred background around the whole picture (the bars above and below a 16:9 clip in a 9:16 "
               "timeline) is no effect: op transform with fit:'blur' and zoom 1 on the clip";
    return msg;
}

void opEffect(Session& s, const QJsonObject& op)
{
    const QString effectId = op.value("effect").toString();
    const EffectDescriptor* d = EffectRegistry::find(effectId);
    if (op.contains("move")) {
        opMoveEffect(s, op, effectId, d);
        return;
    }
    if (op.contains("preset")) {
        // Bundled look or Shotcut/Kdenlive preset from the effects folder: adds its effects with their values
        const QString path = findAsset(Asset::Preset, op.value("preset").toString());
        s.editor.addEffect(clipsOn(s, op, TrackKind::Video, "presets"), Presets::Prefix + path);
        return;
    }
    if (op.value("remove").toBool()) {
        s.editor.removeEffect(d ? clipsOn(s, op, d->video ? TrackKind::Video : TrackKind::Audio, "effects") : clipIds(s, op),
                              effectId);
        return;
    }
    if (!d && op.contains("enabled") && !op.contains("params")) {
        // Plugin missing here (an older project's frei0r/LADSPA effect): switching it off or on is fine on the clips that
        // have it (it stays skipped while rendering); adding it or setting values is not
        const Timeline& tl = s.project.timeline();
        QVector<int> having;
        for (int id : clipIds(s, op))
            if (const Clip* c = TimelineOps::findClip(tl, id); c && EffectRegistry::has(*c, effectId)) having << id;
        if (having.isEmpty())
            fail("NOT_FOUND", unknownEffect(effectId) + ", and none of the clips has it");
        const bool enabled = op.value("enabled").toBool();
        s.editor.modifyClips(having, effectId, [&](Clip& c) {
            if (EffectInstance* e = EffectRegistry::instance(c, effectId)) e->enabled = enabled;
        });
        return;
    }
    if (!d) fail("NOT_FOUND", unknownEffect(effectId));
    // video effects on video clips, audio effects (kind "audio" in `effects`) on audio clips
    const QVector<int> targets = clipsOn(s, op, d->video ? TrackKind::Video : TrackKind::Audio,
                                          d->video ? "video effects" : "audio effects");
    QVariantMap values;
    const QJsonObject params = op.value("params").toObject();
    for (auto it = params.begin(); it != params.end(); ++it) {
        const QVariant v = effectValue(*d, it.key(), it.value(), s.format().size(), s.project);
        // A number outside the parameter's range is set to its end: said, not silently (`effects` lists the ranges)
        if (it.value().isDouble() && v.typeId() == QMetaType::Double && v.toDouble() != it.value().toDouble())
            s.notes << QString("%1.%2 %3 is outside its range: set to %4 (`effects` lists the ranges)")
                           .arg(effectId, it.key()).arg(it.value().toDouble()).arg(v.toDouble());
        values[EffectRegistry::storedKey(effectId, it.key())] = v;
    }
    if (QString why; Picture::Custom::isCustom(effectId) && !Picture::Custom::canRender(effectId, &why))
        s.notes << QString("%1 is stored but skipped while rendering on this machine: %2").arg(effectId, why);
    s.editor.addEffect(targets, effectId); // clips that have it already keep it
    if (values.isEmpty() && !op.contains("enabled")) return;
    s.editor.modifyClips(targets, d->name, [&](Clip& c) {
        EffectInstance* e = EffectRegistry::instance(c, effectId);
        if (!e) return;
        for (auto it = values.begin(); it != values.end(); ++it) e->params[it.key()] = it.value();
        if (op.contains("enabled")) e->enabled = op.value("enabled").toBool();
    });
}

void opAddTrack(Session& s, const QJsonObject& op)
{
    const QString kind = op.value("kind").toString("video");
    if (kind != "video" && kind != "audio") fail("BAD_ARGUMENT", "kind must be 'video' or 'audio'");
    const TrackKind k = kind == "audio" ? TrackKind::Audio : TrackKind::Video;
    const int n = s.project.timeline().tracks(k).size();
    // default (also at: null): on top / at the bottom
    const int at = op.value("at").isUndefined() || op.value("at").isNull() ? n : parseTrack(op.value("at"));
    const int index = s.editor.addTrack(k, at);
    if (const QString name = op.value("name").toString().trimmed(); !name.isEmpty()) s.editor.renameTrack({k, index}, name);
}

void opRemoveTrack(Session& s, const QJsonObject& op)
{
    if (const QString st = op.value("track").toString().trimmed().toUpper(); st.startsWith("ST") && st.mid(2).toInt() > 0) {
        const int index = st.mid(2).toInt() - 1;
        if (index < 0 || index >= s.project.timeline().subtitles.size()) fail("NOT_FOUND", "no subtitle track " + st);
        if (s.project.timeline().subtitles[index].locked) fail("FAILED", "cannot remove subtitle track " + st + ": it is locked");
        s.editor.removeSubtitleTrack(index);
        return;
    }
    // Names are those of the timeline as it is now (after the ops before this one): removing A1 makes A2 the new
    // A1. Several tracks of one op (track:[…] or tracks:[…]) are all named before any goes, removed from the bottom
    // of the list up, so ["A1","A2","A5"] removes exactly those three
    QJsonArray given = op.value("tracks").toArray();
    if (given.isEmpty()) given = op.value("track").isArray() ? op.value("track").toArray() : QJsonArray{op.value("track")};
    QVector<TrackRef> refs;
    QVector<int> subs; // subtitle tracks (ST1 …) in the list: were looked up as track names, "no track 'ST1'"
    for (const QJsonValue& v : given) {
        if (const QString st = v.toString().trimmed().toUpper(); st.startsWith("ST") && st.mid(2).toInt() > 0) {
            const int index = st.mid(2).toInt() - 1;
            if (index >= s.project.timeline().subtitles.size()) fail("NOT_FOUND", "no subtitle track " + st);
            if (s.project.timeline().subtitles[index].locked)
                fail("FAILED", "cannot remove subtitle track " + st + ": it is locked");
            if (!subs.contains(index)) subs << index;
            continue;
        }
        TrackKind k = TrackKind::Video;
        const int index = parseTrackIn(s.project.timeline(), v, &k);
        if (!refs.contains(TrackRef{k, index})) refs << TrackRef{k, index};
    }
    const Timeline& tl = s.project.timeline();
    for (const TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const auto& tracks = tl.tracks(k);
        const int removing = int(std::count_if(refs.begin(), refs.end(), [&](const TrackRef& r) { return r.kind == k; }));
        for (const TrackRef& r : refs) {
            if (r.kind != k) continue;
            QString why;
            if (r.index >= tracks.size()) why = "there is no " + trackName(r);
            else if (tracks[r.index].locked) why = trackName(r) + " is locked";
            else if (removing >= tracks.size()) why = QString("a timeline keeps at least one %1 track").arg(k == TrackKind::Video ? "video" : "audio");
            else if (!s.editor.canRemoveTrack(r)) why = "the tracks of a multicam sequence stay";
            if (why.isEmpty()) continue;
            QStringList now;
            for (int i = 0; i < tracks.size(); ++i)
                now << trackName({k, i}) + (tracks[i].locked ? " (locked)" : "");
            fail("FAILED", QString("cannot remove %1: %2. %3 tracks now: %4 (names refer to the timeline as it is "
                                   "when the op runs: removing A1 makes A2 the new A1; remove several in one op with "
                                   "tracks:[\"A1\",\"A3\"])")
                               .arg(trackName(r), why, k == TrackKind::Video ? "Video" : "Audio", now.join(", ")));
        }
    }
    std::sort(refs.begin(), refs.end(), [](const TrackRef& a, const TrackRef& b) { return a.index > b.index; });
    for (const TrackRef& r : refs) s.editor.removeTrack(r);
    std::sort(subs.begin(), subs.end(), std::greater<int>()); // named before any goes, as the others
    for (int index : subs) s.editor.removeSubtitleTrack(index);
}

// Details of the ops that place source ranges (import presets, core/StreamPresets.h)
const char* const kPresetsDetails =
    "in/out are source times (out exclusive, default: the whole file), duration = out - in. speed (0.01..100, "
    "default 1): that source range retimed in one go, 0.5 = slow motion twice as long (keep: per range "
    "{from, to, speed} or for all; the next range follows the retimed length). interpolate (with speed below 1): what "
    "fills the time between two source frames, 'repeat' (default), 'blend' or 'flow' (smooth slow motion; as in "
    "op 'speed'). A still image takes any length (out:'20s' or duration:'20s'; default 5 s). "
    "track: V2 puts the picture on V2 and the sound from A2 on. Files with several audio streams (OBS) get one "
    "track per stream, named after it, and follow the user's import presets from the app (by default every stream "
    "plays; users can e.g. mute the Mix stream when its single streams are there, or set rules per stream title; "
    "presets:false places every stream as it is). A recording with a Mix stream plus its single streams then plays "
    "everything twice: turn off the Mix or the single streams with 'disable' (check with `loudness`). A stream never "
    "lands on a track named after another stream of the file: then the streams take free tracks with their names, "
    "or new tracks below. Sound that already plays there (a second copy of the same moment, e.g. picture-in-picture; "
    "a blurred background needs no copy: op 'transform' fit:'blur') comes in disabled: 'enable' turns it on. "
    "video_only:true places the picture without its sound (b-roll, a clip whose sound is not wanted), "
    "audio_only:true the sound without its picture; the file in the Media Pool keeps both. audio_streams: only "
    "these audio streams of the file, by number or name (e.g. [3] or ['System Output'] for a game recording's game "
    "sound without Discord, microphone and music; `probe` lists them), each as it is in the file";

QVector<OpDef> makeOps()
{
    QVector<OpDef> ops{
        {"append", "{op:'append', media, at?, in?, out?|duration?, speed?, interpolate?, track?, presets?, video_only?, audio_only?, audio_streams?}",
         "put a source range at the end of the timeline (or at `at`, overwriting there like 'place')", kPresetsDetails,
         [](Session& s, const QJsonObject& op) { opPlace(s, op, true); }},
        {"place", "{op:'place', media, at, in?, out?|duration?, speed?, interpolate?, track?, presets?, video_only?, audio_only?, audio_streams?}",
         "overwrite at a position", kPresetsDetails,
         [](Session& s, const QJsonObject& op) { opPlace(s, op, false); }},
        {"keep", "{op:'keep', media, ranges:[[from,to]|{from,to,speed?},...], at?, speed?, interpolate?, track?, presets?, video_only?, audio_only?, audio_streams?}",
         "put several source ranges one after another (e.g. the 'sound' ranges of `silence`)",
         QString::fromLatin1(kPresetsDetails)
             + " For a single range, range:[from, to] or from/to on the op are also accepted as shorthand for "
               "ranges:[[from, to]] (with a note); each range object accepts {from, to, speed?} (or {start, end}).",
         opKeep,
         {"range", "from", "to"}, // one range written another way (small models)
         {{"ranges[]", kKeepRangeKeys}}},
        {"align", "{op:'align', events:[times], to:[times]|{first, every}|sections of `beats`, max_shift?, accent?, strength?}",
         "put events (kills) on the beat: each clip's content slips until its event lies on the nearest target",
         "events = the moments, best the hit_s of `highlights` as {media:'/path/clip.mkv', source:'7.67s'} (or "
         "{clip, source}, or timeline times: the top video clip there). to = target times, or a grid {first, every} in "
         "seconds: run `beats` on the project (tracks: the music track) and pass beat_phase.s / beat_period.s for "
         "beats, downbeats.s / downbeats.every_s for bar ones; where its answer has sections (the song's beat jumps), pass "
         "that list as `to` as it is. The cuts stay where they are, only which part of the "
         "file plays moves (with the linked sound); one event per clip (the first, a second kill there moves along). "
         "max_shift (default half a beat of the grid, 1 s for a list): farther targets leave the event alone. Not "
         "enough material at the clip's edge: it slips as far as it can (the answer's notes say so). accent: a preset "
         "('hit', 'drop', …; true = hit) puts accents on the events where they ended up, strength scales them",
         opAlign, {}, {{"events[]", kTimeRefKeys}, {"to", kAlignGridKeys}, {"to[]", kTimeRefKeys + kAlignGridsKeys}}},
        {"split", "{op:'split', at, clip?, group?}",
         "cut all clips under `at` (or one clip with its linked partners; group:true: its group's clips under `at` "
         "too)",
         {},
         [](Session& s, const QJsonObject& op) {
             const int at = timeOf(s, op, "at");
             const bool group = groupFlag(op); // (a wrong type fails before anything is cut)
             // A cut at a clip's edge or outside the clips changes nothing: say so (12-B8)
             const auto across = [at](const Clip& c) { return c.start < at && at < c.end(); };
             bool any = false;
             if (op.contains("clip")) {
                 any = across(clipOf(s, op));
             } else {
                 const Timeline& tl = s.project.timeline();
                 for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
                     for (const Track& t : tl.tracks(k))
                         for (const Clip& c : t.clips) any = any || across(c);
             }
             if (!any) {
                 s.notes << QString("split: no clip runs across %1 (a cut at a clip's edge or outside the clips "
                                    "changes nothing)")
                                .arg(tc(at, s.format()));
                 return;
             }
             if (op.contains("clip")) s.editor.bladeAt(clipOf(s, op).id, at, group);
             else s.editor.splitAtPlayhead(at); // no selection: every clip under `at`
         }},
        {"delete", "{op:'delete', clips:[ids], ripple?:false, group?}", "clips or subtitles",
         "A video clip takes its linked sound along; sound clips named alone go alone (the picture and the other "
         "streams stay, linked). linked:true = all partners, false = exactly the given clips. ripple:true closes the "
         "gap and takes the partners along unless linked:false; only the deleted time free on all affected tracks is "
         "taken out (a note says when less), and a ripple that would take linked picture and sound apart (an unlocked "
         "track that cannot follow, e.g. a clip lies across the cut) fails with OUT_OF_SYNC (also speed, trim with "
         "ripple, insert); a partner on a locked track stays on purpose (a note says how far apart).",
         opDelete, kClipKeys},
        {"delete_range", "{op:'delete_range', from, to, ripple?:true, gap?:false} or {op:'delete_range', ranges:[[from,to] | {from,to},...]}",
         "remove time ranges on all tracks; `ranges` are all timeline times before the cut, [from, to] pairs or "
         "{from, to, ...} objects as answers list them (the 'silence' ranges of `silence` on the project, words of "
         "`transcribe` with words:true), applied together",
         "gap:true closes empty gaps on all tracks like the app's close-gap: refuses when any locked track has content "
         "or anything lies inside a gap, and moves markers inside the empty gap to the cut point instead of deleting them.",
         [](Session& s, const QJsonObject& op) {
             QVector<QPair<int, int>> ranges;
             if (op.contains("ranges")) {
                 const QJsonArray arr = op.value("ranges").toArray();
                 for (int i = 0; i < arr.size(); ++i) {
                     const QJsonValue& v = arr[i];
                     const QString where = QString("ranges[%1]").arg(i);
                     if (v.isObject()) checkObjectKeys(v.toObject(), kRangeKeys, where, deleteRangeAnswerKeys());
                     QJsonValue rf, rt;
                     if (!rangeEnds(v, &rf, &rt))
                         fail("BAD_ARGUMENT", QString("delete_range: %1 is no range - ranges are [from, to] pairs or "
                                                      "{from, to} objects (as silence and transcribe list them)")
                                                  .arg(jsonSnippet(v)));
                     ranges << qMakePair(timeValue(s, rf, where + ".from"), timeValue(s, rt, where + ".to"));
                 }
                 if (ranges.isEmpty()) fail("BAD_ARGUMENT", "'ranges' is empty");
             } else {
                 ranges << qMakePair(timeOf(s, op, "from"), timeOf(s, op, "to"));
             }
             for (const auto& r : ranges)
                 if (r.second <= r.first) fail("BAD_ARGUMENT", "'to' must be after 'from'");
             if (op.value("gap").toBool()) {
                 if (op.contains("ripple") && !op.value("ripple").toBool())
                     fail("BAD_ARGUMENT", "delete_range with gap:true always ripples");
                 QString why;
                 if (!s.editor.closeGaps(ranges, &why))
                     fail("FAILED", why.isEmpty() ? QStringLiteral("cannot close gap") : why);
                 return;
             }
             const bool ripple = op.value("ripple").toBool(true);
             s.editor.deleteRanges(ranges, ripple, ripple ? "Delete ranges with ripple" : "Delete ranges");
         },
         {}, {{"ranges[]", kRangeKeys}}},
        {"move", "{op:'move', clips, by|to, track_delta?, group?}",
         "clips may hold subtitle ids too (they move in time only); 'to' places the first id given",
         "track_delta: clips above the lowest one may get new tracks; with group:true a track_delta that cannot be "
         "done whole (below the first track, the lowest clip past the last one, a locked target track) fails "
         "instead of moving less, and a group move that cuts or removes other clips names them in a note.",
         opMove,
         kClipKeys},
        {"fade", "{op:'fade', clips, in?, out?, linked?}", "fade handles (video: to the track below/black, audio: volume); "
         "a video clip's sound fades along unless linked:false; sound alone fades without its picture unless linked:true",
         {}, opFade, kClipKeys},
        {"enable", "{op:'enable'|'disable', clips, linked?, group?}",
         "switch clips on or off (an off clip is not seen or heard)",
         "A video clip takes its linked sound along; sound clips named alone go alone (the Mix stream of a game "
         "clip off while its picture and the single streams play on). linked:true = all partners, false = exactly "
         "the given clips. A disabled picture leaves black (or the track below) where it was.",
         [](Session& s, const QJsonObject& op) { opEnable(s, op, true); },
         kClipKeys},
        {"disable", {}, {}, {},
         [](Session& s, const QJsonObject& op) { opEnable(s, op, false); },
         kClipKeys},
        {"clear", "{op:'clear'}", "empty the timeline", {},
         [](Session& s, const QJsonObject&) { s.editor.deleteRange(0, std::max(1, endOf(s)), false); }},
        {"subtitle", "{op:'subtitle', text, at, to?|duration?, track?:'ST1', style?}",
         "add a subtitle (default 3s, stops before the next one), or {op:'subtitle', id, text?, at?, to?, style?} change one",
         "style: optional per-cue override {font, size, color, bold, italic, align (left|center|right), x, y, outline, "
         "outline_color, outline_width, box, box_color, box_padding} (unset fields follow the track style; field:null "
         "clears one field; style:null resets to the track style).",
         opSubtitle, {}, {{"style", kStyleKeys}}},
        {"subtitles", "{op:'subtitles', srt?:file, cues?:[{from, to, text, words?}], words?:[{from, to, text}], track?, readable?, length?, name?}",
         "new subtitle track from an SRT file, cues or words (or regroup an existing `track`)",
         "readable:true regroups the cues into ones people can read (what `check` wants): at most 2 lines of 42 "
         "characters, split evenly at a phrase end, a new cue at a sentence end once slow enough, never across a "
         "pause > 0.7 s, each at least 0.8 s and at most ~17 characters per second where the next cue leaves room; "
         "{lines, line_chars, cps, min (seconds), pause (seconds)} changes those. words = the 'words' list of "
         "`transcribe` with words:true (timeline frames): always grouped readably, the word times kept; a cue may carry "
         "its own words:[[from, to], …] (one per word, timeline frames). Overlapping cues are cut apart first. "
         "{op:'subtitles', track:'ST1', readable:true} regroups an existing track in place (one undo step). "
         "length: 'normal' (the 1-2 lines above), 'short' (one line of at most 25 characters / 6 words, about one "
         "short sentence or less, for TikTok/Shorts/Reels: split at sentence ends, then commas and conjunctions, never "
         "inside a word, each word keeps its time, none under 0.5 s unless the speech is), 'very_short' (2-3 words, at "
         "most 16 characters) or 'auto' (short on a vertical timeline, else normal); giving it regroups the cues. "
         "Default: auto with words, normal with readable. {op:'subtitles', track:'ST1', length:'short'} re-splits an "
         "existing track into short cues: with the word times its cues carry (from `transcribe`), otherwise each "
         "cue's time is shared by the length of its words. "
         "`transcribe` with apply:true and readable:true does it in one call.",
         opSubtitles, {}, {{"cues[]", kSubCueKeys}, {"words[]", kSubWordKeys}, {"readable", kReadableKeys}}},
        {"effect", "{op:'effect', clips, effect, params?:{key: value}, enabled?, remove?} or {op:'effect', clips, preset} "
                   "or {op:'effect', clips, effect, move:'up'|'down'|'first'|'last'|place}",
         "add/set/remove an effect (ids and parameters: `effects`); preset = effect preset from `effects` (bundled looks: 'edit' = LUT + light glow; 'ink' = black and white print + orange accent, on an adjustment clip over the whole edit; its shader.p3 = BPM flashes inverted strips on the beats); move = "
         "change the order the clip's effects render in",
         "Effects render in the order `info` lists them (a new one comes last), which matters: blur then pixelate "
         "gives soft blocks, pixelate then blur a smooth picture. move:'up' renders the effect one place "
         "earlier, 'down' one later, 'first'/'last', or a number = its place among the clip's movable effects (1 = "
         "rendered first). It works per clip on every given clip that has the effect. Fixed stages cannot move and "
         "always render before the others: stabilize, then grade (Color page), then chromakey (Green Screen, so "
         "effects work on the keyed picture); denoise and voiceclean are per audio clip. "
         "Own effects when schneidi lacks one: ffmpeg_filter with params.chain = an FFmpeg filter chain "
         "('hue=s=0,edgedetect'; one linear chain of the allowed filters, `effects effect:'ffmpeg_filter'` lists "
         "them; expressions see t = clip seconds; sizes in it are project pixels: the chain gets the clip's "
         "picture at its project size in the preview and every export), shader with params.code = GLSL defining vec4 effect(vec2 uv) "
         "(pixel(uv), time, resolution, p1..p8, color1/2; `effects effect:'shader'`; drawn on the graphics card only, "
         "skipped without one). Both are checked when set and refused with the reason (shader: the compiler's line). "
         "Not possible with them: compute it outside (ffmpeg, Python) and place the result as a clip. "
         "chromakey (Green Screen): color = the background's color, distance = tolerance 0..1 (how far from it still "
         "becomes transparent; gray is at ~0.6, skin ~0.75), softness = soft edge, spill = removes the key color's "
         "fringe near the edge (1 = fully), spill_range = how far from the key color spill is removed (1 = everywhere), "
         "spill_edge = limit spill removal to a band around keyed pixels (0 = everywhere, 0.3 = 3 % of shorter side). "
         "color_matrix: 3x3 matrix (rr..bb, -4..4, default identity) + RGB offset (offset_r/g/b, -1..1, default 0) in "
         "linear light (BT.1886); alpha unchanged; all 12 params take keyframes. "
         "No effect blurs faces by itself: a `window` with fill 'blur', "
         "`track_window` makes it follow the face; player names in game clips: `blur_names`. "
         "Video effects go on video clips, audio effects (kind 'audio' in `effects`, e.g. denoise) on audio clips. "
         "An effect `info` marks \"available\": false (a plugin of an older project) can still be switched with "
         "enabled, moved or removed on the clips that have it, but not added or set. "
         "stabilize needs an analysis pass of the clip: the app runs it in the background (the clip plays "
         "unstabilized until then), `render` runs missing analyses before it encodes. Changing shakiness/accuracy "
         "means a new analysis; smoothing, zoom and border do not. Not possible for speed ramps, freeze frames, "
         "titles and compound clips. denoise (noise reduction for voice recordings, ~11 ms delay): reduction = how far "
         "the noise is lowered in dB (default 12), track = measure the noise in the recording (default true), floor "
         "= fixed noise level in dBFS used when track is false. voiceclean (\"Stimme säubern\", ~57 ms delay, compensated): "
         "see the op clean_voice for its parameters amount, gate, clicks, shape, room.",
         opEffect, kClipKeys},
        {"add_track", "{op:'add_track', kind:'video'|'audio', at?, name?}", "new track (default: above/below the others)",
         {}, opAddTrack},
        {"remove_track", "{op:'remove_track', track} or {op:'remove_track', tracks:[…]}",
         "remove tracks with their clips (V1/A2 or a track's name like 'Mix'; not the last one of a kind; ST1 … = "
         "subtitle tracks, also in tracks:[…])",
         "Track names are those of the timeline when the op runs: after removing A1 the old A2 is A1, so a second op "
         "{track:'A5'} means the track that was A6. Several tracks in ONE op (tracks:['A1','A2','A5'] or "
         "track:[…]) are all named as they are before it and removed together.",
         opRemoveTrack},
    };
    addTimelineOps(ops);
    addLookOps(ops);
    addAudioOps(ops);
    addEditOps(ops);
    addSlideshowOps(ops);
    addMulticamOps(ops);
    addStoryOps(ops);
    addMusicOps(ops);
    addSfxOps(ops);
    addTalkOps(ops);
    addStoryboardOps(ops);
    addCompOps(ops);
    addCutoutOps(ops);
    addShapeOps(ops);
    addDrawOps(ops);
    addCodeOps(ops);
    addTemplateOps(ops);
    addPauseOps(ops);
    addMusicBedOps(ops);
    addDirectOps(ops);
    return ops;
}

} // namespace

const QVector<OpDef>& editOps()
{
    static const QVector<OpDef> ops = makeOps();
    return ops;
}

namespace {

// Splits at `sep` outside brackets, braces and quotes
QStringList splitTop(QStringView text, QChar sep)
{
    QStringList out;
    int depth = 0;
    QChar quote;
    qsizetype from = 0;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        if (!quote.isNull()) {
            if (c == quote) quote = QChar();
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '[' || c == '{') {
            ++depth;
        } else if (c == ']' || c == '}') {
            --depth;
        } else if (c == sep && depth == 0) {
            out << text.mid(from, i - from).toString();
            from = i + 1;
        }
    }
    out << text.mid(from).toString();
    return out;
}

// The name a part starts with ("in?", "'audio'", "\"at\":4"); *rest = what follows it. Empty: no name
QString leadingName(const QString& part, QString* rest)
{
    const QString t = part.trimmed();
    qsizetype i = 0;
    const QChar quote = !t.isEmpty() && (t[0] == '\'' || t[0] == '"') ? t[0] : QChar();
    if (!quote.isNull()) ++i;
    const qsizetype start = i;
    if (i >= t.size() || !(t[i].isLetter() || t[i] == '_')) return {};
    while (i < t.size() && (t[i].isLetterOrNumber() || t[i] == '_')) ++i;
    const QString name = t.mid(start, i - start);
    if (!quote.isNull()) {
        if (i >= t.size() || t[i] != quote) return {};
        ++i;
    }
    *rest = t.mid(i).trimmed();
    return name;
}

} // namespace

QVector<OpObject> opObjects(const QString& text)
{
    QVector<OpObject> out;
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] != '{') continue;
        // The matching brace (quotes inside the object count as strings)
        qsizetype end = i + 1;
        int depth = 1;
        QChar quote;
        for (; end < text.size() && depth > 0; ++end) {
            const QChar c = text[end];
            if (!quote.isNull()) {
                if (c == quote) quote = QChar();
            } else if (c == '\'' || c == '"') {
                quote = c;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}') {
                --depth;
            }
        }
        if (depth > 0) break;
        OpObject o;
        for (const QString& element : splitTop(QStringView(text).mid(i + 1, end - i - 2), ',')) {
            // "out?|duration?" = two keys; a value ("kind:'video'|'audio'", "move:'up'|…|place") goes on until a
            // part names a key with a value of its own ("at:[times]|markers:true")
            const QStringList parts = splitTop(element, '|');
            QString rest;
            if (leadingName(parts.first(), &rest) == QLatin1String("op") && rest.startsWith(':')) {
                for (int p = 0; p < parts.size(); ++p) {
                    QString n = (p == 0 ? rest.mid(1) : parts[p]).trimmed();
                    if (n.size() >= 2 && (n[0] == '\'' || n[0] == '"')) n = n.mid(1, n.size() - 2);
                    if (!n.isEmpty()) o.ops << n;
                }
                continue;
            }
            bool inValue = false;
            for (const QString& part : parts) {
                const QString key = leadingName(part, &rest);
                if (rest.startsWith('?')) rest = rest.mid(1).trimmed();
                if (key.isEmpty() || !(rest.isEmpty() || rest.startsWith(':'))) {
                    inValue = true;
                    continue;
                }
                if (rest.isEmpty() && inValue) continue;
                if (!o.keys.contains(key)) o.keys << key;
                inValue = rest.startsWith(':');
            }
        }
        out << o;
        i = end - 1;
    }
    return out;
}

QStringList editOpKeys(const QString& name)
{
    static const QHash<QString, QStringList> all = [] {
        QHash<QString, QStringList> keys;
        const auto add = [&](const QString& op, const QStringList& more) {
            QStringList& k = keys[op];
            for (const QString& key : more)
                if (!k.contains(key)) k << key;
        };
        for (const OpDef& d : editOps()) add(d.name, {"op"});
        for (const OpDef& d : editOps()) {
            // An object of the usage without op ("… or {…, clear:true}") is this op's; the others name their ops
            for (const OpObject& o : opObjects(d.usage))
                for (const QString& op : o.ops.isEmpty() ? QStringList{d.name} : o.ops) add(op, o.keys);
            for (const QString& text : {d.summary, d.details})
                for (const OpObject& o : opObjects(text))
                    for (const QString& op : o.ops) add(op, o.keys);
            add(d.name, d.moreKeys);
        }
        // Every op takes a reason (applyOp)
        for (QStringList& k : keys) k << "why";
        // The dispatcher takes the file under the names of other commands as 'media'
        for (QStringList& k : keys)
            if (k.contains("media")) k << "file" << "path";
        return keys;
    }();
    return all.value(name);
}

QStringList unwrapOpKeys(QJsonObject& op)
{
    const QStringList keys = editOpKeys(op.value("op").toString());
    QStringList read;
    for (const char* wrapper : {"keys", "params", "args", "arguments", "options"}) {
        const QString w = QString::fromLatin1(wrapper);
        if (keys.contains(w) || !op.value(w).isObject()) continue;
        const QJsonObject inner = op.take(w).toObject();
        for (auto it = inner.begin(); it != inner.end(); ++it)
            if (!op.contains(it.key())) op.insert(it.key(), it.value());
        read << w;
    }
    return read;
}

void applyOp(Session& s, const QJsonObject& given)
{
    QJsonObject op = given;
    const QString name = op.value("op").toString();
    const auto def = std::find_if(editOps().begin(), editOps().end(), [&](const OpDef& d) { return d.name == name; });
    if (!given.contains("op") || (name.isEmpty() && !given.value("op").isString()))
        fail("BAD_ARGUMENT", "missing 'op' (the operation's name, e.g. {op:'trim', clip, edge, by}; `help edit` lists them)");
    if (def == editOps().end()) {
        // The op meant (a typing error, another word: "add_title", "cut"), else the groups of the tool description
        QStringList names;
        for (const OpDef& d : editOps()) names << d.name;
        const QStringList close = ToolText::nearest(name, names);
        fail("BAD_ARGUMENT",
             close.isEmpty()
                 ? QString("unknown op '%1' (the ops by group are in the edit tool's 'ops' description; all of them: "
                           "help {command:'edit'})").arg(name)
                 : QString("unknown op '%1' - did you mean %2? (keys of an op: help {command:'edit', op:'%3'})")
                       .arg(name, "'" + close.join("', '") + "'", close.first()));
    }
    const QStringList keys = editOpKeys(name);
    // The keys inside 'keys' ({op:'transform', keys:{fit:'blur'}}): a local model read the tool text's "{op:'name',
    // keys}" as one key (30.11.); the op's own keys win
    // ... and in 'params', 'args' or 'options' the same (it put transform's fit into params, as effect has them)
    for (const QString& w : unwrapOpKeys(op))
        s.notes << QString("%1: the keys inside '%2' read as the op's own keys").arg(name, w);
    // A key the op does not read was dropped without a word ("star" for "start"): the op ran and did something else
    for (auto it = op.begin(); it != op.end(); ++it)
        if (!keys.contains(it.key())) {
            QStringList shown = keys;
            for (const char* k : {"op", "file", "path", "why"}) shown.removeAll(k); // why: every op (editHelp)
            shown.erase(std::remove_if(shown.begin(), shown.end(), [](const QString& k) { return k.startsWith('_'); }),
                        shown.end());
            fail("BAD_ARGUMENT", QString("unknown key '%1' (%2keys: %3; details: help {command:'edit', op:'%4'})")
                                     .arg(it.key(), unknownKeyHint(it.key(), shown),
                                          shown.isEmpty() ? "none" : shown.join(", "), name));
        }
    // The reason for the op (any op, free text): not evaluated, echoed in the edit's answer; the op never sees it
    if (op.contains("why")) {
        const QJsonValue why = op.take("why");
        if (!why.isString() && !why.isNull()) fail("BAD_ARGUMENT", "'why' must be a text (the reason for the op)");
        if (!why.toString().trimmed().isEmpty()) {
            QJsonObject w{{"op", name}, {"why", why.toString()}};
            if (s.opIndex >= 0) w["index"] = s.opIndex;
            s.why << w;
        }
    }
    // The file under the name other commands give it ("file", "path"; only op code has its own 'file'): taken as 'media'
    if (!op.contains("media") && name != QLatin1String("code"))
        for (const char* alias : {"file", "path"})
            if (op.value(alias).isString()) {
                op["media"] = op.value(alias);
                s.notes << QString("%1: '%2' read as 'media' (the name of the file key in edit ops)").arg(name, alias);
                break;
            }
    // track:'V99' made 97 empty video and audio tracks up to it (12-B6): a new track comes at most one past the last
    if (const QJsonValue t = op.value("track"); t.isDouble() || t.isString()) {
        static const QRegularExpression form("^([VA]?)(\\d+)$", QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch m = form.match(t.isDouble() ? QString::number(t.toInt()) : t.toString().trimmed());
        if (m.hasMatch()) {
            const Timeline& tl = s.project.timeline();
            const QString letter = m.captured(1).toUpper();
            const int n = m.captured(2).toInt();
            const int have = letter == "A" ? int(tl.audio.size())
                           : letter == "V" ? int(tl.video.size())
                                           : int(std::max(tl.video.size(), tl.audio.size()));
            if (n > have + 1)
                fail("BAD_ARGUMENT",
                     QString("track %1: the timeline has %2 %3 track(s); a new one comes at most one past the last (%4%5)")
                         .arg(t.isDouble() ? QString::number(t.toInt()) : t.toString())
                         .arg(have)
                         .arg(letter == "A" ? "audio" : "video")
                         .arg(letter.isEmpty() ? "" : letter)
                         .arg(have + 1));
        }
    }
    s.selection.clear();
    s.editor.takeNotice(); // (one from an earlier op is not this one's)
    const CurrentOpScope opScope(name);
    def->run(s, op);
    // The editor refused (a ripple would take linked clips apart) or did not do all of it: an error the AI can act on,
    // resp. a note
    if (Editor::Notice n = s.editor.takeNotice(); !n.text.isEmpty()) {
        n.text.replace('\n', QStringLiteral(" – ")); // (a status line's short line and its tooltip: one note)
        if (n.refused) fail("OUT_OF_SYNC", QString("%1: %2").arg(name, n.text));
        s.notes << QString("%1: %2").arg(name, n.text);
    }
}

QString editRules()
{
    return QStringLiteral(
        "List of operations, applied in order, saved once (nothing is saved if one fails). Times: frames "
        "(integer), \"4.5s\", timecode \"HH:MM:SS:FF\" (frames below the frame rate) or clock time \"MM:SS\" "
        "/ \"HH:MM:SS.sss\"; ranges are half-open [from, to). A timeline position (at, to, "
        "from, cue times …) can also be relative, resolved when the op runs so earlier ops that move clips do "
        "not shift it: {clip:id, offset?} (from the clip start), {clip:id, from_end}, {clip:id, source} (where "
        "the clip plays that source time; speed and ramps included) or {media:file, source} (first clip that "
        "plays it); source times in seconds (\"12.4s\") are safest. Lengths and source times (fade in/out, length, "
        "in/out of a file) take no such object. Tracks: \"V1\", \"A2\" (a "
        "media clip goes to V<n> and A<n>). Clip ids come from `info` and change when clips are split "
        "(ops taking `clips` also accept one id as `clip`). A clip an earlier op of the same call makes has the id "
        "that a dry_run of the same ops lists. "
        "Linked audio/video partners are included unless linked:false; ops for one kind of clip (effect, color, "
        "transform, volume, keyframe …) take only the given clips of that kind, a clip of the other kind "
        "stands for its linked partners (linked:true = all partners, false = only the given ones). Subtitle ids work with 'delete' too. "
        "Every op takes why:'<reason>' (free text, e.g. 'hook: the loudest kill first'): not evaluated, the "
        "answer lists it under 'why' with the op's index. "
        "`help` with command 'edit' and op '<name>' has the details of an op.");
}

QString editHelp()
{
    QStringList lines;
    for (const OpDef& d : editOps()) {
        if (d.usage.isEmpty()) continue;
        lines << (d.summary.isEmpty() ? d.usage : d.usage + " " + d.summary);
    }
    return editRules() + " Operations: " + lines.join("; ") + ".";
}

QJsonArray editOpsHelp()
{
    QJsonArray list;
    for (const OpDef& d : editOps()) {
        if (d.usage.isEmpty()) continue;
        QJsonObject o{{"op", d.name}, {"usage", d.usage}};
        if (!d.summary.isEmpty()) o["summary"] = d.summary;
        if (!d.details.isEmpty()) o["details"] = d.details;
        if (!d.nestedKeys.isEmpty()) {
            QJsonObject nested;
            for (const NestedKeys& n : d.nestedKeys) nested[n.path] = QJsonArray::fromStringList(n.keys);
            o["nested_keys"] = nested;
        }
        list << o;
    }
    return list;
}

} // namespace Cli::detail
