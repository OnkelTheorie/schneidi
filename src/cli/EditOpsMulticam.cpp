// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli multicam (docs/archiv/plan-0.8.md): edit operations to make multicam clips from synced recordings, set
// source markers, cut/switch angles (one or a whole list), flatten, resync and rename angles, all through the
// Editor like the app; plus the `sync` command that measures the offsets of files by their sound. Angles are
// 1-based here (like the grid and the keys 1-9), 0-based in the model.
#include "cli/AnalysisDetail.h"
#include "cli/CommandsDetail.h"

#include "core/Multicam.h"
#include "core/SpeakerCuts.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/ClipFormat.h"
#include "engine/SoundSync.h"

#include <QFileInfo>
#include <QJsonArray>

#include <algorithm>
#include <tuple>
#include <climits>
#include <cmath>

namespace Cli::detail {

QString syncMethodName(Multicam::SyncMethod m)
{
    switch (m) {
    case Multicam::SyncMethod::Sound: return "sound";
    case Multicam::SyncMethod::Marker: return "marker";
    case Multicam::SyncMethod::InPoint: return "in";
    case Multicam::SyncMethod::Start: return "start";
    }
    return {};
}

QJsonArray multicamAnglesJson(const Sequence& s, const QVector<Multicam::Angle>* sync)
{
    QJsonArray angles;
    for (int i = 0; i < s.angles.size(); ++i) {
        const MulticamAngle& a = s.angles[i];
        // The recordings of the angle: its picture track, else its first sound track (one clip per file, unless
        // it was split inside the multicam clip). start = where frame 0 of the file lies in the multicam clip.
        const Track* t = a.videoTrack >= 0 && a.videoTrack < s.timeline.video.size() ? &s.timeline.video[a.videoTrack]
                         : !a.audioTracks.isEmpty() && a.audioTracks.first() < s.timeline.audio.size()
                             ? &s.timeline.audio[a.audioTracks.first()]
                             : nullptr;
        QJsonArray files;
        QString lastPath;
        int lastStart = INT_MIN;
        int fileIndex = 0;
        for (const Clip& c : t ? t->clips : QVector<Clip>{}) {
            const int start = c.start - c.in;
            if (c.mediaPath == lastPath && start == lastStart) continue;
            lastPath = c.mediaPath;
            lastStart = start;
            QJsonObject f{{"path", c.mediaPath}, {"start", start}};
            // How it was synced: known in the answer of the edit that made the multicam clip
            if (sync && i < sync->size()) {
                const QVector<Multicam::FilePlacement>& placed = (*sync)[i].files;
                for (int k = fileIndex; k < placed.size(); ++k)
                    if (placed[k].path == c.mediaPath) {
                        f["synced"] = placed[k].synced;
                        f["via"] = syncMethodName(placed[k].via);
                        if (placed[k].via == Multicam::SyncMethod::Sound)
                            f["confidence"] = std::round(placed[k].confidence * 1000) / 1000;
                        fileIndex = k + 1;
                        break;
                    }
            }
            files << f;
        }
        QJsonObject o{{"angle", i + 1}, {"name", a.name}, {"files", files}};
        if (a.videoTrack < 0) o["video"] = false; // sound only (e.g. the caster)
        if (a.audioTracks.isEmpty()) o["audio"] = false;
        angles << o;
    }
    return angles;
}

namespace {

using Multicam::Mode;
using Multicam::SyncMethod;

// ---------- parsing ----------

const QStringList kMulticamAngleKeys{"name", "files"};
const QStringList kAngleCutKeys{"at", "angle"};

// The recordings of a multicam op: files (one angle each) or angles [{name?, files}]; absolute paths
QVector<Multicam::Source> sourcesOf(const QJsonObject& op)
{
    QVector<Multicam::Source> out;
    const auto paths = [](const QJsonValue& v, const QString& what) {
        if (!v.isArray()) fail("BAD_ARGUMENT", what + ": 'files' must be a list of media files");
        QStringList list;
        for (const QJsonValue& f : v.toArray()) {
            if (!f.isString() || f.toString().trimmed().isEmpty()) fail("BAD_ARGUMENT", what + ": files are paths");
            list << absolute(f.toString());
        }
        if (list.isEmpty()) fail("BAD_ARGUMENT", what + ": 'files' is empty");
        return list;
    };
    if (op.contains("angles")) {
        const QJsonArray angles = op.value("angles").toArray();
        if (angles.isEmpty()) fail("BAD_ARGUMENT", "'angles' must be a non-empty list of {name?, files}");
        for (int i = 0; i < angles.size(); ++i) {
            const QString where = QString("angles[%1]").arg(i);
            if (!angles[i].isObject()) fail("BAD_ARGUMENT", where + ": must be an object {name?, files}");
            const QJsonObject a = angles[i].toObject();
            checkObjectKeys(a, kMulticamAngleKeys, where);
            const QString what = QString("angle %1").arg(i + 1);
            if (!a.contains("files")) fail("BAD_ARGUMENT", what + ": missing 'files' (the recording, several = split recording)");
            out << Multicam::Source{a.value("name").toString(), paths(a.value("files"), what)};
        }
    } else if (op.contains("files")) {
        for (const QString& f : paths(op.value("files"), "multicam")) out << Multicam::Source{{}, {f}};
    } else {
        fail("BAD_ARGUMENT", "missing 'files' (one recording per angle) or 'angles' ([{name?, files}])");
    }
    return out;
}

SyncMethod syncOf(const QJsonObject& op)
{
    const QString v = op.value("sync").toString("sound");
    const int i = QStringList{"sound", "marker", "in", "start"}.indexOf(v);
    if (i < 0) fail("BAD_ARGUMENT", "sync must be sound (default), marker, in or start, got '" + v + "'");
    return SyncMethod(i);
}

int streamOf(const QJsonObject& op)
{
    if (!op.contains("stream")) return 0;
    const QJsonValue v = op.value("stream");
    if (!v.isDouble() || v.toDouble() < 0 || v.toDouble() != std::floor(v.toDouble()))
        fail("BAD_ARGUMENT", "'stream' must be an audio stream number >= 0 (0 = first; `probe` lists them)");
    return v.toInt();
}

QVector<SoundSync::Input> soundInputs(const QVector<Multicam::Source>& sources, int stream)
{
    QVector<SoundSync::Input> in;
    for (const Multicam::Source& src : sources)
        for (const QString& f : src.files) in << SoundSync::Input{f, stream};
    return in;
}

QJsonArray matchesJson(const QVector<AudioSync::Match>& list)
{
    QJsonArray out;
    for (const AudioSync::Match& m : list)
        out << QJsonObject{{"found", m.found}, {"offset_s", m.offsetS}, {"confidence", m.confidence},
                           {"drift_ms", m.driftMs}, {"via", m.via}};
    return out;
}

QVector<AudioSync::Match> matchesFrom(const QJsonArray& list)
{
    QVector<AudioSync::Match> out;
    for (const QJsonValue& v : list) {
        AudioSync::Match m;
        m.found = v["found"].toBool();
        m.offsetS = v["offset_s"].toDouble();
        m.confidence = v["confidence"].toDouble();
        m.driftMs = v["drift_ms"].toDouble();
        m.via = v["via"].toInt(-1);
        out << m;
    }
    return out;
}

SoundSync::Progress progressOf(Context* ctx)
{
    if (!ctx || !ctx->progress) return {};
    return [ctx](double p) {
        ctx->progress(p);
        return true;
    };
}

// Multicam sequence of the op: `timeline` (id or name) or `clip` (a segment of it)
const Sequence& multicamOf(Session& s, const QJsonObject& op)
{
    int id = 0;
    if (op.contains("timeline")) id = s.sequenceOf(op.value("timeline"));
    else if (op.contains("clip")) {
        const Clip& c = clipOf(s, op);
        if (!c.isMulticam()) fail("BAD_ARGUMENT", QString("clip %1 is not a multicam clip").arg(c.id));
        id = c.sequenceId;
    } else {
        fail("BAD_ARGUMENT", "missing 'timeline' (id or name of the multicam clip) or 'clip' (a segment of it)");
    }
    const Sequence* q = s.project.sequence(id);
    if (!q || !q->multicam) fail("BAD_ARGUMENT", QString("timeline '%1' is not a multicam clip").arg(s.project.sequenceName(id)));
    return *q;
}

// The reference recording of a multicam clip (first file of angle 1): offsets of all angles count from its start
QString referenceOf(const Sequence& q)
{
    if (q.angles.isEmpty()) return {};
    const MulticamAngle& a = q.angles.first();
    QVector<const Track*> tracks;
    if (a.videoTrack >= 0 && a.videoTrack < q.timeline.video.size()) tracks << &q.timeline.video[a.videoTrack];
    for (int t : a.audioTracks)
        if (t >= 0 && t < q.timeline.audio.size()) tracks << &q.timeline.audio[t];
    for (const Track* t : tracks)
        if (!t->clips.isEmpty()) return t->clips.first().mediaPath;
    return {};
}

// Files of add_angle: the recording, several = split after a restart
QStringList angleFiles(const QJsonObject& op)
{
    QStringList out;
    const QJsonValue v = op.value("files");
    for (const QJsonValue& f : v.isArray() ? v.toArray() : QJsonArray{v}) {
        if (!f.isString() || f.toString().trimmed().isEmpty()) fail("BAD_ARGUMENT", "add_angle: 'files' are paths");
        out << absolute(f.toString());
    }
    if (out.isEmpty()) fail("BAD_ARGUMENT", "add_angle: missing 'files' (the new recording)");
    return out;
}

QString angleList(const Sequence& q)
{
    QStringList names;
    for (int i = 0; i < q.angles.size(); ++i) names << QString("%1 %2").arg(i + 1).arg(q.angles[i].name);
    return names.join(", ");
}

// Angle by number (1-based) or name -> index in Sequence::angles
int angleOf(const Sequence& q, const QJsonValue& v)
{
    const int n = q.angles.size();
    if (v.isString()) {
        const QString name = v.toString().trimmed();
        for (int i = 0; i < n; ++i)
            if (q.angles[i].name.compare(name, Qt::CaseInsensitive) == 0) return i;
        bool ok = false;
        const int number = name.toInt(&ok);
        if (!ok)
            fail("BAD_ARGUMENT", QString("no angle '%1' in multicam clip '%2' (angles: %3)").arg(name, q.name, angleList(q)));
        return angleOf(q, number);
    }
    if (!v.isDouble()) fail("BAD_ARGUMENT", "missing 'angle' (number from 1 or name)");
    const double d = v.toDouble();
    if (d < 1 || d > n || d != std::floor(d))
        fail("BAD_ARGUMENT", QString("angle must be 1..%1: multicam clip '%2' has %1 angle(s) (%3), got %4")
                                 .arg(n).arg(q.name, angleList(q)).arg(d));
    return int(d) - 1;
}

Mode modeOf(const QJsonObject& op)
{
    const QString v = op.value("mode").toString("both");
    const int i = QStringList{"both", "video", "audio"}.indexOf(v);
    if (i < 0) fail("BAD_ARGUMENT", "mode must be both (default: picture and sound), video or audio, got '" + v + "'");
    return Mode(i);
}

// Signed time: frames, "-12", "1.5s", "-0.5s", timecode
int signedTime(Session& s, const QJsonValue& v, const char* what)
{
    if (v.isDouble()) {
        if (v.toDouble() != std::floor(v.toDouble())) fail("BAD_ARGUMENT", QString("'%1' must be whole frames").arg(what));
        return v.toInt();
    }
    const QString str = v.toString().trimmed();
    if (str.isEmpty()) fail("BAD_ARGUMENT", QString("missing '%1'").arg(what));
    if (str.startsWith('-')) return -parseTime(str.mid(1), s.format(), what);
    return parseTime(str, s.format(), what);
}

// ---------- targets of cuts ----------

// Which multicam segments a cut acts on: `clip` given = the segments of its multicam clip on its track, otherwise
// what the app's keys act on (Multicam::clipAt: top-most picture, else sound)
struct CutTarget {
    bool fixed = false;
    TrackRef ref;
    int sequenceId = 0;
};

CutTarget cutTargetOf(Session& s, const QJsonObject& op)
{
    CutTarget t;
    if (!op.contains("clip")) return t;
    const Clip& c = clipOf(s, op);
    if (!c.isMulticam()) fail("BAD_ARGUMENT", QString("clip %1 is not a multicam clip").arg(c.id));
    TimelineOps::findClip(s.project.timeline(), c.id, &t.ref);
    t.fixed = true;
    t.sequenceId = c.sequenceId;
    return t;
}

// The multicam sequence cut at `frame`; selects the segment for the editor when the target is fixed
const Sequence& sequenceAt(Session& s, const CutTarget& t, int frame)
{
    const Timeline& tl = s.project.timeline();
    const Clip* seg = nullptr;
    if (t.fixed) {
        for (const Clip& c : tl.track(t.ref).clips)
            if (c.isMulticam() && c.sequenceId == t.sequenceId && c.start <= frame && frame < c.end()) seg = &c;
        if (!seg) fail("NOT_FOUND", QString("the multicam clip on %1 does not cover %2").arg(trackName(t.ref), tc(frame, s.format())));
        s.selection.set({seg->id});
    } else {
        seg = Multicam::clipAt(tl, frame);
        if (!seg) fail("NOT_FOUND", QString("no multicam clip at %1 (place one with {op:'multicam', …, at})").arg(tc(frame, s.format())));
        s.selection.clear();
    }
    const Sequence* q = s.project.sequence(seg->sequenceId);
    if (!q) fail("NOT_FOUND", "the multicam clip's content is missing");
    return *q;
}

void checkAngleMode(const Sequence& q, int angle, Mode mode)
{
    if (mode == Mode::Video && !Multicam::angleHas(q, angle, TrackKind::Video))
        fail("BAD_ARGUMENT", QString("angle %1 (%2) has no picture").arg(angle + 1).arg(q.angles[angle].name));
    if (mode == Mode::Audio && !Multicam::angleHas(q, angle, TrackKind::Audio))
        fail("BAD_ARGUMENT", QString("angle %1 (%2) has no sound").arg(angle + 1).arg(q.angles[angle].name));
}

bool applyCut(Session& s, const CutTarget& t, int frame, int angle, Mode mode, bool cut, bool noteUnchanged = true)
{
    const QString name = sequenceAt(s, t, frame).angles.value(angle).name;
    const bool changed = cut ? s.editor.multicamCut(frame, angle, mode) : s.editor.multicamSwitch(frame, angle, mode);
    if (!changed && noteUnchanged)
        s.notes << QString("%1: already angle %2 (%3), nothing changed").arg(tc(frame, s.format())).arg(angle + 1).arg(name);
    s.selection.clear();
    return changed;
}

// ---------- ops ----------

void opMulticam(Session& s, const QJsonObject& op)
{
    const QVector<Multicam::Source> sources = sourcesOf(op);
    const SyncMethod method = syncOf(op);
    const int stream = streamOf(op);
    const QString name = op.value("name").toString().trimmed();
    for (const Sequence& q : s.project.sequences())
        if (!name.isEmpty() && q.name.compare(name, Qt::CaseInsensitive) == 0)
            fail("EXISTS", QString("there is a timeline '%1' already (id %2)").arg(q.name, QString::number(q.id)));
    for (const Multicam::Source& src : sources)
        for (const QString& f : src.files) s.media(f); // imported into the Media Pool (fails if unreadable)

    QVector<AudioSync::Match> sound;
    if (method == SyncMethod::Sound) {
        // Live: schneidi-cli measured it already (withSoundSync), the app does not decode for minutes
        sound = op.contains("_sound") ? matchesFrom(op.value("_sound").toArray())
                                      : SoundSync::align(soundInputs(sources, stream));
    }
    const QVector<Multicam::Angle> angles = Multicam::resolve(s.project, sources, method, sound);
    const int id = s.editor.createMulticamClip(name, angles);
    if (!id) fail("FAILED", "none of the files can be used for a multicam clip (stills or no picture and sound)");
    s.multicamSync.insert(id, angles);

    // Tell which recordings are not in sync (placed at the start of their angle / after the previous file)
    const char* why = method == SyncMethod::Sound    ? "its sound did not match and there are no source markers"
                      : method == SyncMethod::Marker ? "no source marker in it or in the reference"
                                                     : "a later file of a split recording";
    int index = 0;
    for (int i = 0; i < angles.size(); ++i)
        for (const Multicam::FilePlacement& f : angles[i].files) {
            const AudioSync::Match m = sound.value(index++);
            if (!f.synced)
                s.notes << QString("angle %1 (%2): %3 is not synced (%4); placed %5. Fix with multicam_nudge or "
                                   "source markers")
                               .arg(i + 1)
                               .arg(angles[i].name, QFileInfo(f.path).fileName(), why,
                                    f.offset == 0 ? "at the start" : "right after the previous file");
            else if (m.found && f.via == SyncMethod::Sound && std::abs(m.driftMs) * s.project.frameRate() >= 500)
                s.notes << QString("angle %1 (%2): %3 drifts by %4 ms over the shared part (different clocks); "
                                   "not corrected")
                               .arg(i + 1)
                               .arg(angles[i].name, QFileInfo(f.path).fileName())
                               .arg(std::lround(m.driftMs));
        }
    if (op.contains("at") && !s.editor.addSequenceAt(id, timeOf(s, op, "at"), parseTrack(op.value("track"))))
        fail("FAILED", "cannot place the multicam clip there (locked track?)");
}

void opSourceMarker(Session& s, const QJsonObject& op)
{
    if (!op.contains("media")) fail("BAD_ARGUMENT", "missing 'media' (file in the Media Pool)");
    const MediaInfo m = s.media(op.value("media").toString());
    if (!op.contains("at")) fail("BAD_ARGUMENT", "missing 'at' (source time in the file)");
    const int at = parseTime(op.value("at"), s.format(), "at");
    if (at >= m.length) fail("BAD_ARGUMENT", QString("'at' is after the end of %1 (%2 frames)").arg(m.path, QString::number(m.length)));
    const bool remove = op.value("remove").toBool();
    if (m.markers.contains(at) != remove) return; // already as wanted
    s.editor.toggleSourceMarker(m.path, at);
}

void opAngle(Session& s, const QJsonObject& op)
{
    const int at = timeOf(s, op, "at");
    const Mode mode = modeOf(op);
    const CutTarget t = cutTargetOf(s, op);
    const Sequence& q = sequenceAt(s, t, at);
    const int angle = angleOf(q, op.value("angle"));
    checkAngleMode(q, angle, mode);
    applyCut(s, t, at, angle, mode, op.value("cut").toBool(true));
}

void opAngleCuts(Session& s, const QJsonObject& op)
{
    const Mode mode = modeOf(op);
    const CutTarget t = cutTargetOf(s, op);
    const QJsonArray list = op.value("cuts").toArray();
    if (list.isEmpty()) fail("BAD_ARGUMENT", "'cuts' must be a non-empty list of [at, angle] or {at, angle}");
    struct Cut {
        int index, at, angle;
    };
    QVector<Cut> cuts;
    // All checked first: a bad cut applies none of them
    for (int i = 0; i < list.size(); ++i) {
        const QString where = QString("cuts[%1]").arg(i);
        if (list[i].isObject()) checkObjectKeys(list[i].toObject(), kAngleCutKeys, where);
        try {
            QJsonObject c;
            if (list[i].isArray() && list[i].toArray().size() == 2) c = {{"at", list[i][0]}, {"angle", list[i][1]}};
            else if (list[i].isObject() && list[i].toObject().contains("at") && list[i].toObject().contains("angle"))
                c = list[i].toObject();
            else fail("BAD_ARGUMENT", "a cut is [at, angle] or {at, angle}");
            const int at = timeValue(s, c.value("at"), where + ".at");
            const Sequence& q = sequenceAt(s, t, at);
            const int angle = angleOf(q, c.value("angle"));
            checkAngleMode(q, angle, mode);
            cuts << Cut{i, at, angle};
        } catch (const Error& e) {
            throw Error{e.code, QString("cut %1: %2").arg(i).arg(e.message)};
        }
    }
    std::stable_sort(cuts.begin(), cuts.end(), [](const Cut& a, const Cut& b) { return a.at < b.at; });
    for (int i = 1; i < cuts.size(); ++i)
        if (cuts[i].at == cuts[i - 1].at)
            fail("BAD_ARGUMENT", QString("cut %1 and cut %2 are both at %3")
                                     .arg(cuts[i - 1].index).arg(cuts[i].index).arg(tc(cuts[i].at, s.format())));
    for (const Cut& c : cuts) applyCut(s, t, c.at, c.angle, mode, true);
}

void opFlatten(Session& s, const QJsonObject& op)
{
    QVector<int> ids;
    if (op.contains("clips") || op.contains("clip")) {
        ids = clipIds(s, op);
    } else { // all multicam clips of the timeline
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : s.project.timeline().tracks(k))
                for (const Clip& c : t.clips)
                    if (c.isMulticam()) ids << c.id;
    }
    if (!s.editor.flattenMulticamClips(ids)) fail("FAILED", "none of the clips is a multicam clip (or they are on locked tracks)");
}

void opMulticamNudge(Session& s, const QJsonObject& op)
{
    const Sequence& q = multicamOf(s, op);
    const int seq = q.id;
    const int angle = angleOf(q, op.value("angle"));
    if (!op.contains("by")) fail("BAD_ARGUMENT", "missing 'by' (frames or seconds, negative = earlier)");
    const int by = signedTime(s, op.value("by"), "by");
    const auto firstStart = [&] {
        const Sequence* x = s.project.sequence(seq);
        const MulticamAngle& a = x->angles[angle];
        int first = INT_MAX;
        QVector<const Track*> tracks;
        if (a.videoTrack >= 0 && a.videoTrack < x->timeline.video.size()) tracks << &x->timeline.video[a.videoTrack];
        for (int i : a.audioTracks)
            if (i >= 0 && i < x->timeline.audio.size()) tracks << &x->timeline.audio[i];
        for (const Track* t : tracks)
            for (const Clip& c : t->clips) first = std::min(first, c.start);
        return first;
    };
    const int before = firstStart();
    {
        const Sequence* x = s.project.sequence(seq);
        const MulticamAngle& a = x->angles[angle];
        qint64 last = 0;
        const auto ends = [&](const Track& t) {
            for (const Clip& c : t.clips) last = std::max<qint64>(last, c.end());
        };
        if (a.videoTrack >= 0 && a.videoTrack < x->timeline.video.size()) ends(x->timeline.video[a.videoTrack]);
        for (int i : a.audioTracks)
            if (i >= 0 && i < x->timeline.audio.size()) ends(x->timeline.audio[i]);
        checkFrameLimit(last + by, "multicam_nudge: the angle");
    }
    s.editor.nudgeMulticamAngle(seq, angle, by);
    if (const int moved = firstStart() - before; before != INT_MAX && moved != by)
        s.notes << QString("angle %1 moved by %2 frame(s) only: it cannot start before the multicam clip").arg(angle + 1).arg(moved);
}

void opAddAngle(Session& s, const QJsonObject& op)
{
    const Sequence& q = multicamOf(s, op);
    const int seq = q.id;
    const QStringList files = angleFiles(op);
    for (const QString& f : files) s.media(f); // imported into the Media Pool (fails if unreadable)
    const QString name = op.value("name").toString().trimmed();
    Multicam::Angle angle{name, {}};
    if (op.contains("offset")) {
        // Placed by hand: the first file `offset` after the reference's start, the others right after each other
        qint64 at = signedTime(s, op.value("offset"), "offset");
        for (const QString& f : files) {
            checkFrameLimit(at + s.media(f).length, "add_angle");
            angle.files << Multicam::FilePlacement{f, int(at), true, SyncMethod::Start};
            at += s.media(f).length;
        }
    } else {
        const QString reference = referenceOf(q);
        if (reference.isEmpty()) fail("FAILED", "the multicam clip has no reference recording to sync to; give 'offset'");
        const QVector<Multicam::Source> sources{{{}, {reference}}, {name, files}};
        const QVector<AudioSync::Match> sound = op.contains("_sound")
                                                    ? matchesFrom(op.value("_sound").toArray())
                                                    : SoundSync::align(soundInputs(sources, streamOf(op)));
        angle = Multicam::resolve(s.project, sources, SyncMethod::Sound, sound).value(1);
        angle.name = name;
        for (const Multicam::FilePlacement& f : angle.files)
            if (!f.synced)
                s.notes << QString("%1 is not synced (its sound did not match the reference %2); placed %3. Fix with "
                                   "multicam_nudge or give 'offset' (from `sync`)")
                               .arg(QFileInfo(f.path).fileName(), QFileInfo(reference).fileName(),
                                    f.offset == 0 ? "at the start" : "right after the previous file");
    }
    const int index = s.editor.addMulticamAngle(seq, angle);
    if (index < 0) fail("FAILED", "none of the files can be used for an angle (stills, or no picture and sound)");
    s.notes << QString("added angle %1 (%2)").arg(index + 1).arg(s.project.sequence(seq)->angles.value(index).name);
}

// ---------- multicam by speaker ----------

// The multicam clip speaker_cuts acts on: `clip`'s, else the one at `from` (default: the first one in time), on the
// kind of track the mode cuts
const Clip& speakerTarget(Session& s, const QJsonObject& op)
{
    const Timeline& tl = s.project.timeline();
    if (op.contains("clip")) {
        const Clip& c = clipOf(s, op);
        if (!c.isMulticam()) fail("BAD_ARGUMENT", QString("clip %1 is not a multicam clip").arg(c.id));
        return c;
    }
    // On the kind of track the mode cuts (video, the default, and both: picture; audio: sound) when there is one: an
    // audio part that starts earlier (J-cut) does not cover the picture's frames. At `from` the clip there, else the
    // first multicam clip in time
    const bool audioFirst = op.contains("mode") && modeOf(op) == Mode::Audio;
    const auto kinds = audioFirst ? std::initializer_list<TrackKind>{TrackKind::Audio, TrackKind::Video}
                                  : std::initializer_list<TrackKind>{TrackKind::Video, TrackKind::Audio};
    if (op.contains("from")) {
        const int from = timeOf(s, op, "from");
        for (TrackKind k : kinds)
            for (const Track& t : tl.tracks(k))
                for (const Clip& c : t.clips)
                    if (c.isMulticam() && c.start <= from && from < c.end()) return c;
    }
    const Clip* first = nullptr;
    for (TrackKind k : kinds) {
        for (const Track& t : tl.tracks(k))
            for (const Clip& c : t.clips)
                if (c.isMulticam() && (!first || c.start < first->start)) first = &c;
        if (first) break;
    }
    if (!first) fail("NOT_FOUND", "no multicam clip in this timeline (make one with {op:'multicam', …})");
    return *first;
}

SpeakerCuts::Params speakerParams(Session& s, const QJsonObject& op, const Sequence& q)
{
    SpeakerCuts::Params p;
    p.fps = s.format().rate.fps();
    if (op.contains("wide")) p.wide = angleOf(q, op.value("wide"));
    if (op.contains("min_shot")) p.minShotS = spanOf(s, op, "min_shot") / p.fps;
    if (op.contains("margin_db")) p.marginDb = numberOf(op, "margin_db", 0, 30);
    if (op.contains("above_db")) p.aboveFloorDb = numberOf(op, "above_db", 1, 40);
    return p;
}

// Who speaks when, in frames of the multicam sequence: from each angle's own sound tracks (an angle without sound is
// only the wide shot). Decodes the recordings: schneidi-cli does it before the edit goes to the app (withSoundSync)
QJsonArray speakerDecision(Session& s, const QJsonObject& op, Context* ctx)
{
    const Clip& target = speakerTarget(s, op);
    const Sequence* q = s.project.sequence(target.sequenceId);
    if (!q) fail("NOT_FOUND", "the multicam clip's content is missing");
    const SpeakerCuts::Params p = speakerParams(s, op, *q);
    std::vector<std::vector<float>> levels(q->angles.size());
    int totalSound = 0;
    for (const MulticamAngle& a : q->angles)
        if (!a.audioTracks.isEmpty()) ++totalSound;
    int withSound = 0, doneSound = 0;
    for (int a = 0; a < q->angles.size(); ++a) {
        if (q->angles[a].audioTracks.isEmpty()) continue;
        const auto cb = goOn([ctx, doneSound, totalSound](double x) {
            if (ctx && ctx->progress && totalSound > 0) ctx->progress((doneSound + x) / totalSound);
        });
        const auto peaks = AudioAnalysis::tracksFramePeaks(s.format(), q->timeline, q->angles[a].audioTracks, cb);
        failIfCanceled();
        if (!peaks) fail("FAILED", QString("the sound of angle %1 (%2) cannot be read").arg(a + 1).arg(q->angles[a].name));
        levels[a] = *peaks;
        if (!peaks->empty()) ++withSound;
        ++doneSound;
    }
    if (withSound < 2)
        fail("BAD_ARGUMENT", QString("speaker_cuts needs a microphone per person: at least two angles with sound of their "
                                     "own (angles: %1)")
                                 .arg(angleList(*q)));
    size_t frames = 0;
    for (const auto& l : levels) frames = std::max(frames, l.size());
    for (auto& l : levels)
        if (!l.empty()) l.resize(frames, 0.0f);
    QJsonArray out;
    for (const SpeakerCuts::Cut& c : SpeakerCuts::decide(levels, p)) out << QJsonArray{c.frame, c.angle};
    return out;
}

void opSpeakerCuts(Session& s, const QJsonObject& op)
{
    const Mode mode = op.contains("mode") ? modeOf(op) : Mode::Video; // the sound is not cut to the speaker
    const Clip& target = speakerTarget(s, op);
    CutTarget t;
    t.fixed = true;
    t.sequenceId = target.sequenceId;
    TimelineOps::findClip(s.project.timeline(), target.id, &t.ref);
    const Sequence* q = s.project.sequence(target.sequenceId);
    if (!q) fail("NOT_FOUND", "the multicam clip's content is missing");
    if (op.contains("wide")) checkAngleMode(*q, angleOf(*q, op.value("wide")), mode);
    const QJsonArray decided = op.contains("_decided") ? op.value("_decided").toArray() : speakerDecision(s, op, s.ctx);
    // Background prepare (app dialog): only compute and return the decision, nothing edited here
    if (op.value("_prepare").toBool()) {
        s.notes << QJsonObject{{"speaker_cuts_decided", decided}};
        return;
    }
    if (decided.isEmpty()) {
        s.notes << "speaker_cuts: no voice found above the microphones' room noise; nothing cut (above_db lower?)";
        return;
    }
    const int from = op.contains("from") ? timeOf(s, op, "from") : INT_MIN;
    const int to = op.contains("to") ? timeOf(s, op, "to") : INT_MAX;
    // The multicam clip's segments on its track: each shows a stretch of the sequence; a decision lands where it shows
    struct Seg {
        int start, end, in;
    };
    QVector<Seg> segs;
    for (const Clip& c : s.project.timeline().track(t.ref).clips)
        if (c.isMulticam() && c.sequenceId == t.sequenceId) segs << Seg{c.start, c.end(), c.in};
    struct Shot {
        int frame, angle, seg;
        bool operator<(const Shot& o) const { return std::tie(frame, angle) < std::tie(o.frame, o.angle); }
    };
    QVector<Shot> cuts;
    // `to` inside the clip: the angle there now comes back at `to` (a cut changes everything right of it). On the
    // target and the parts linked to it, each on its own track (an L-cut's sound runs on past the picture), per kind
    // the mode cuts: with mode both, picture and sound may show different angles there
    struct Restore {
        CutTarget target;
        Mode mode;
        int angle;
    };
    QVector<Restore> restore;
    if (to != INT_MAX) {
        const Timeline& tl = s.project.timeline();
        // The piece on the target's track at `to` and its linked parts (an earlier cut gave right pieces new links)
        QVector<int> group;
        for (const Clip& c : tl.track(t.ref).clips)
            if (c.isMulticam() && c.sequenceId == t.sequenceId && c.start <= to && to < c.end()) group = TimelineOps::linkedGroup(tl, c.id);
        if (group.isEmpty()) group = TimelineOps::linkedGroup(tl, target.id); // an L-cut's tail past the picture
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
            if ((k == TrackKind::Video && mode == Mode::Audio) || (k == TrackKind::Audio && mode == Mode::Video)) continue;
            for (int ti = 0; ti < tl.tracks(k).size(); ++ti)
                for (const Clip& c : tl.tracks(k)[ti].clips) {
                    const bool ours = c.sequenceId == t.sequenceId && (group.contains(c.id) || TrackRef{k, ti} == t.ref);
                    if (c.isMulticam() && ours && c.start < to && to < c.end()) {
                        CutTarget rt = t;
                        rt.ref = TrackRef{k, ti};
                        restore << Restore{rt, k == TrackKind::Video ? Mode::Video : Mode::Audio, c.angle};
                    }
                }
        }
    }
    // An angle the mode cannot show (mode video: a microphone without camera) keeps the shot before
    const auto showable = [&](int angle) {
        return mode == Mode::Both || Multicam::angleHas(*q, angle, mode == Mode::Video ? TrackKind::Video : TrackKind::Audio);
    };
    for (int gi = 0; gi < segs.size(); ++gi) {
        const Seg& g = segs[gi];
        const int a = std::max(g.start, from), b = std::min(g.end, to);
        if (a >= b) continue;
        for (int i = 0; i < decided.size(); ++i) {
            const int f0 = decided[i][0].toInt(), angle = decided[i][1].toInt();
            const int f1 = i + 1 < decided.size() ? decided[i + 1][0].toInt() : INT_MAX;
            // The decision's stretch [f0, f1) in timeline frames of this segment
            const qint64 t0 = qint64(g.start) + f0 - g.in, t1 = f1 == INT_MAX ? qint64(INT_MAX) : qint64(g.start) + f1 - g.in;
            const qint64 lo = std::max<qint64>(t0, a), hi = std::min<qint64>(t1, b);
            if (lo >= hi || angle < 0 || angle >= q->angles.size() || !showable(angle)) continue;
            cuts << Shot{int(lo), angle, gi};
        }
    }
    std::sort(cuts.begin(), cuts.end());
    // One entry per frame; within a segment the same angle twice in a row (an angle the mode cannot show was skipped)
    // is one shot. Each segment's first entry stays: a later segment may show another angle now
    QVector<Shot> shotList;
    for (const Shot& c : cuts) {
        if (!shotList.isEmpty() && c.frame == shotList.last().frame) continue;
        if (!shotList.isEmpty() && c.seg == shotList.last().seg && c.angle == shotList.last().angle) continue;
        shotList << c;
    }
    QVector<int> shots(q->angles.size(), 0);
    int made = 0;
    for (const Shot& c : shotList) {
        // Already showing it (the start, mostly): a shot all the same, no note. Editor::multicamCut decides per part
        applyCut(s, t, c.frame, c.angle, mode, true, false);
        ++shots[c.angle];
        ++made;
    }
    for (const Restore& r : restore) applyCut(s, r.target, to, r.angle, r.mode, true, false);
    QStringList per;
    for (int a = 0; a < shots.size(); ++a)
        if (shots[a] > 0) per << QString("%1 %2×").arg(q->angles[a].name).arg(shots[a]);
    s.notes << QString("speaker_cuts: %1 shots (%2)%3")
                   .arg(made)
                   .arg(per.join(", "), mode == Mode::Video ? ", picture only: the sound keeps its angle" : QString());
}

void opAngleName(Session& s, const QJsonObject& op)
{
    const Sequence& q = multicamOf(s, op);
    const int seq = q.id;
    const int angle = angleOf(q, op.value("angle"));
    if (!op.contains("name")) fail("BAD_ARGUMENT", "missing 'name' (empty = file name)");
    s.editor.renameMulticamAngle(seq, angle, op.value("name").toString());
}

} // namespace

QJsonObject withSoundSync(const QJsonObject& editArgs, Context& ctx)
{
    QJsonArray ops = editArgs.value("ops").isObject() ? QJsonArray{editArgs.value("ops")} : editArgs.value("ops").toArray();
    bool any = false;
    for (int i = 0; i < ops.size(); ++i) {
        QJsonObject op = ops[i].toObject();
        const QString name = op.value("op").toString();
        if (name == "speaker_cuts" && !op.contains("_decided")) {
            try {
                Session s(editArgs.value("project").toString());
                s.selectTimeline(editArgs.value("timeline"));
                op["_decided"] = speakerDecision(s, op, &ctx);
                ops[i] = op;
                any = true;
            } catch (const Error&) {
                // the op reports it where it runs
            }
            continue;
        }
        if ((name != "multicam" && name != "add_angle") || op.contains("_sound")) continue;
        try {
            if (name == "multicam") {
                if (syncOf(op) != SyncMethod::Sound) continue;
                const QVector<Multicam::Source> sources = sourcesOf(op);
                op["_sound"] = matchesJson(SoundSync::align(soundInputs(sources, streamOf(op)), {}, progressOf(&ctx)));
            } else {
                if (op.contains("offset")) continue;
                // The reference recording comes from the project (a copy of what the app shows)
                Session s(editArgs.value("project").toString());
                const QString reference = referenceOf(multicamOf(s, op));
                if (reference.isEmpty()) continue;
                const QVector<Multicam::Source> sources{{{}, {reference}}, {{}, angleFiles(op)}};
                op["_sound"] = matchesJson(SoundSync::align(soundInputs(sources, streamOf(op)), {}, progressOf(&ctx)));
            }
        } catch (const Error&) {
            continue; // the op reports it where it runs
        }
        ops[i] = op;
        any = true;
    }
    if (!any) return editArgs;
    QJsonObject out = editArgs;
    out["ops"] = ops;
    return out;
}

QJsonObject cmdSync(const QJsonObject& a, Context& ctx)
{
    const QJsonArray list = a["files"].toArray();
    if (list.size() < 2) fail("BAD_ARGUMENT", "give at least two 'files' (the first is the reference)");
    QVector<SoundSync::Input> in;
    int stream = 0;
    if (a.contains("stream")) {
        stream = a["stream"].toInt();
        if (stream < 0) fail("BAD_ARGUMENT", "'stream' must be >= 0 (0 = first audio stream)");
    }
    for (const QJsonValue& v : list) {
        const QString path = absolute(v.toString());
        if (!QFileInfo::exists(path)) fail("NOT_FOUND", "file not found: " + path);
        in << SoundSync::Input{path, stream};
    }
    // Frames count in the project's frame rate, else in the reference file's own
    double fps = 25;
    if (a.contains("project")) {
        Session s(a["project"].toString());
        fps = s.format().rate.fps();
    } else if (const ClipFormat cf = detectClipFormat(in.first().path); cf.ok) {
        fps = cf.suggested.fps();
    }
    AudioSync::Options options;
    if (a.contains("max_offset_s")) options.maxOffsetS = std::max(0.0, a["max_offset_s"].toDouble());
    const QVector<AudioSync::Match> matches = SoundSync::align(in, options, progressOf(&ctx));
    if (matches.size() != in.size()) fail("FAILED", "sync was canceled");
    QJsonArray files;
    for (int i = 0; i < in.size(); ++i) {
        const AudioSync::Match& m = matches[i];
        QJsonObject o{{"path", in[i].path}, {"found", m.found}};
        if (m.found) {
            o["offset_s"] = std::round(m.offsetS * 10000) / 10000;
            o["offset_frames"] = int(std::lround(m.offsetS * fps));
            o["confidence"] = std::round(m.confidence * 1000) / 1000;
            o["drift_ms"] = std::round(m.driftMs * 10) / 10;
            if (m.via > 0 && m.via < in.size()) o["via"] = in[m.via].path; // matched over another file (chain)
        }
        files << o;
    }
    return {{"reference", in.first().path}, {"fps", std::round(fps * 1000) / 1000}, {"files", files}};
}

void addMulticamOps(QVector<OpDef>& ops)
{
    ops << OpDef{"multicam", "{op:'multicam', files|angles, sync?:'sound', name?, stream?, at?, track?}",
                 "multicam clip from recordings of the same event (one angle per camera/POV), synced; at = also "
                 "place it in this timeline",
                 "files:[paths] = one angle per file; angles:[{name?, files:[paths]}] = several files for a recording "
                 "split after a restart (each synced on its own, gaps stay black/silent). Angle names default to the "
                 "file name; name = the multicam clip's name (default \"Multicam-Clip N\"). sync: sound (default: by the "
                 "shared sounds like round start, announcements; stream = audio stream used for it, default 0), marker "
                 "(first source markers on top of each other, set them with source_marker), in (source In points) or "
                 "start. The reference is the first file of the first angle; a file the sound does not find falls back "
                 "to source markers, else to the start of its angle (a note names it). The multicam clip is a timeline "
                 "(`info` timelines: multicam, angles with each file's start and how it was synced). Its segments in a "
                 "timeline show one angle each (clip kind 'multicam', angle 1-based); cut with 'angle'/'angle_cuts'.",
                 opMulticam, {"_sound"}, {{"angles[]", kMulticamAngleKeys}}} // withSoundSync: measured by schneidi-cli for the app
        << OpDef{"source_marker", "{op:'source_marker', media, at, remove?}",
                 "source marker in a media file (M in the source viewer), for sync:'marker'",
                 "at = source time in the file (frames in the project rate or \"12.4s\"); remove:true removes the marker "
                 "there. `info` lists them per media file (markers).",
                 opSourceMarker}
        << OpDef{"angle", "{op:'angle', at, angle, cut?:true, mode?:'both', clip?}",
                 "cut the multicam clip at `at` to an angle (like keys 1-9), or cut:false = switch the segment there "
                 "(Alt+1-9)",
                 "angle = number from 1 or the angle's name. mode: both (picture and sound), video or audio (the other "
                 "part is cut too but keeps its angle). Acts on the top-most multicam clip at `at` (picture, else "
                 "sound), or on the multicam clip of segment `clip` on its track. A cut on an existing edit only "
                 "switches.",
                 opAngle}
        << OpDef{"angle_cuts", "{op:'angle_cuts', cuts:[[at, angle], …], mode?, clip?}",
                 "many angle cuts at once (e.g. switch to the POV of each kill), applied in time order",
                 "cuts: [at, angle] or {at, angle} in any order, angle = number from 1 or name. All are checked first: "
                 "a bad cut (its index is named) or two cuts at the same time apply none of them. mode and clip as in "
                 "'angle'.",
                 opAngleCuts, {}, {{"cuts[]", kAngleCutKeys}}}
        << OpDef{"speaker_cuts", "{op:'speaker_cuts', clip?, wide?, min_shot?, margin_db?, above_db?, from?, to?, mode?}",
                 "multicam by speaker: cut to the angle whose microphone has the voice (one microphone per person)",
                 "Needs at least two angles with sound of their own (each person's microphone on their angle). Per moment "
                 "the voice clearly above its microphone's room noise (above_db, default 10) and louder than the others "
                 "pick up of it; several at once (within margin_db, default 6) = the wide angle (wide: number or name; "
                 "none = the loudest). A shot stays at least min_shot (default \"2s\"); each cut comes 0.2 s before the "
                 "voice. mode: video (default: picture only, the sound keeps its angle; to hear every microphone at once put "
                 "the recordings' sound on tracks of their own), both or audio. Acts on "
                 "`clip`'s multicam clip, else the one at `from` (default: the first), within [from, to). Every cut is "
                 "in this one undo step; dry_run or plan shows them first.",
                 opSpeakerCuts, {"_decided", "_prepare"}} // withSoundSync / app background prepare
        << OpDef{"flatten", "{op:'flatten', clips?}",
                 "replace multicam segments by normal clips of their angle (default: all in this timeline)",
                 "Keeps transform, effects, volume and fades of the segments; moves up to a free track where one is "
                 "taken; gaps of a recording stay empty.",
                 opFlatten, kClipKeys}
        << OpDef{"multicam_nudge", "{op:'multicam_nudge', timeline|clip, angle, by}",
                 "resync: move an angle inside the multicam clip by frames or seconds (negative = earlier)",
                 "timeline = id or name of the multicam clip, or clip = a segment of it. The angle cannot start before "
                 "the multicam clip.",
                 opMulticamNudge}
        << OpDef{"add_angle", "{op:'add_angle', timeline|clip, files, name?, offset?, stream?}",
                 "add an angle (another camera/POV) to an existing multicam clip, synced to it by sound",
                 "timeline = id or name of the multicam clip, or clip = a segment of it. files = the recording "
                 "(several = split after a restart). Synced by the sound against the reference (first file of angle "
                 "1; stream = audio stream used, default 0), or placed by hand: offset = where its first file starts "
                 "relative to the reference's start (frames or seconds, negative = earlier; `sync` with the reference "
                 "first gives it), later files right after each other. The part before the multicam clip's start is "
                 "cut off. name defaults to the file name. Segments in timelines are not changed: cut to the new angle "
                 "with 'angle'.",
                 opAddAngle, {"_sound"}}
        << OpDef{"angle_name", "{op:'angle_name', timeline|clip, angle, name}",
                 "rename an angle of a multicam clip (empty = file name)", {}, opAngleName};
}

} // namespace Cli::detail
