// SPDX-License-Identifier: AGPL-3.0-only
// Edit op cut_pauses (0.25, the recipe "talk"): the pauses where every chosen track is quiet, and optionally filler
// words, cut out with ripple over all tracks in one undo step. Measuring per track (core/PauseCut decides), cached per
// track content in engine/AnalysisCache; live the measuring runs here in schneidi-cli (preparePauses), the app cuts.
#include "cli/AnalysisDetail.h"
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "cli/Live.h"
#include "core/Conversation.h"
#include "core/I18n.h"
#include "core/Multicam.h"
#include "core/PauseCut.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"
#include "core/Transcript.h"
#include "core/TranscriptCut.h"
#include "engine/AnalysisCache.h"
#include "engine/AudioAnalysis.h"
#include "engine/FileStamp.h"
#include "engine/MeasureMemo.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QFileInfo>
#include <QJsonDocument>

#include <algorithm>
#include <climits>
#include <cmath>

namespace Cli::detail {

namespace {

constexpr int kPeaksVersion = 1; // raise when the per-track peaks are measured differently

double r2(double v) { return std::round(v * 100) / 100; }
double r1(double v) { return std::round(v * 10) / 10; }

// The audio tracks to listen to: `tracks`, else the voice tracks (when there is more to hear), else every audible
// track with clips
QVector<int> chosenTracks(Session& s, const Timeline& tl, const QJsonObject& op)
{
    if (op.contains("tracks")) {
        const QJsonValue v = op.value("tracks");
        QStringList names;
        if (v.isArray())
            for (const QJsonValue& x : v.toArray()) names << x.toVariant().toString();
        else names << v.toVariant().toString();
        const QVector<int> out = audioTracksOf(s.project, tl, names.join(','));
        if (out.isEmpty()) fail("BAD_ARGUMENT", "tracks: the audio tracks to listen to (\"A1,A2\" or names)");
        return out;
    }
    QVector<int> out = Transcript::voiceTracks(tl, [&s](const Clip& c) {
        const MediaInfo* m = c.mediaPath.isEmpty() ? nullptr : s.project.mediaInfo(c.mediaPath);
        return m && m->audioStreamCount() > 1 ? m->audioStreamName(c.audioStream) : QString();
    });
    if (out.isEmpty())
        for (int i = 0; i < tl.audio.size(); ++i)
            if (!tl.audio[i].muted && !tl.audio[i].clips.isEmpty()) out << i;
    if (out.isEmpty()) fail("NO_AUDIO", "the timeline has no audible sound clips to find pauses in");
    return out;
}

// The cache entry of one track's peaks: the track alone (everything else of the timeline that changes its sound -
// master, format - included, other tracks' clips left out) and every file's size and time
AnalysisCache::Key peaksKey(const ProjectFormat& f, const Timeline& alone, int track)
{
    const Track& t = alone.audio[track];
    if (t.clips.isEmpty()) return {};
    QJsonArray stamps;
    for (const Clip& c : t.clips) {
        if (c.kind == ClipKind::Compound || c.kind == ClipKind::Multicam) return {}; // nested content is not in the key
        if (c.mediaPath.isEmpty()) continue;
        const FileStamp::Stamp st = FileStamp::now(c.mediaPath);
        stamps << QJsonArray{c.mediaPath, double(st.size), double(st.modified)};
    }
    ProjectData d;
    d.format = f;
    d.timeline = alone;
    const QByteArray hash = QCryptographicHash::hash(ProjectFile::toJson(d, {}), QCryptographicHash::Sha1).toHex();
    const QString file = t.clips.first().mediaPath;
    if (file.isEmpty()) return {};
    return AnalysisCache::key("pause-peaks", file, QJsonObject{{"track", QString::fromLatin1(hash)}, {"files", stamps}},
                              kPeaksVersion);
}

struct TrackPeaks {
    int track = 0;
    std::vector<float> peaks; // timeline frames from 0
    bool cached = false;
};

// One track's sample peak per frame, the others muted
TrackPeaks measureTrack(const ProjectFormat& f, const Timeline& render, int track,
                        const std::function<void(double)>& report)
{
    Timeline alone = render;
    for (Track& v : alone.video) v.clips.clear();
    alone.subtitles.clear();
    alone.markers.clear();
    alone.notes.clear();
    alone.sections.clear();
    alone.markIn = alone.markOut = -1;
    for (int i = 0; i < alone.audio.size(); ++i) {
        if (i != track) alone.audio[i].clips.clear();
        alone.audio[i].muted = i != track;
        alone.audio[i].solo = false;
    }
    TrackPeaks out;
    out.track = track;
    const int end = TimelineOps::endFrame(alone);
    if (end <= 0) return out;
    const AnalysisCache::Key key = peaksKey(f, alone, track);
    if (key.valid())
        if (const auto hit = AnalysisCache::get(key)) {
            out.peaks = AnalysisCache::unpackFloats(hit->value("peaks"));
            if (int(out.peaks.size()) == end) {
                out.cached = true;
                return out;
            }
        }
    const auto peaks = AudioAnalysis::timelineFramePeaks(f, alone, 0, end, goOn(report));
    failIfCanceled();
    if (!peaks) fail("DECODE_FAILED", QString("could not mix the sound of A%1").arg(track + 1));
    out.peaks = *peaks;
    if (key.valid()) AnalysisCache::put(key, QJsonObject{{"peaks", AnalysisCache::pack(out.peaks)}});
    return out;
}

struct Analysis {
    QVector<PauseCut::Range> ranges;
    QVector<int> tracks;
    QVector<double> thresholds;
    int cached = 0;
    bool fillers = false;
    int fillerWords = -1; // words looked at for fillers; 0 = no transcript
    QString fingerprint;  // of the timeline measured (live: the app checks it is still the same)
    QStringList notes;    // hissing microphones, a pad too long for min_pause
    QStringList noisy;    // tracks quiet in less than 2 % of their frames ("A2 (floor -31.0 dBFS)")
    // With two speakers or more (a microphone each): who they are, their turns, the multicam clip they are seen in
    QJsonArray speakers;  // [{name, track?, angle?, picture, talk_s, share, turns, longest_s}]
    QJsonArray turns;     // [{from, to, speaker}] (timeline frames, speaker = index into speakers)
    QJsonObject multicam; // {sequence, segments:[[start, end, angle], ...]} (its picture on the timeline)
};

// The edited timeline as it is (format included): what the measuring saw
QString timelineFingerprint(Session& s)
{
    ProjectData d;
    d.format = s.format();
    d.timeline = s.project.timeline();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(ProjectFile::toJson(d, {}));
    // And the files heard: a plan may run a day later, by then another take may lie under the same name
    const MeasureMemo::Files files = MeasureMemo::filesOf(s.project.renderTimeline());
    QStringList paths = files.keys();
    paths.sort();
    for (const QString& path : std::as_const(paths))
        hash.addData(path.toUtf8() + '\n' + QByteArray::number(files[path].first) + ' ' + QByteArray::number(files[path].second) + '\n');
    return QString::fromLatin1(hash.result().toHex());
}

// What analyse() reads of the media pool: the words, and the streams' names (voice tracks)
QByteArray transcriptsFingerprint(const Session& s)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    for (const MediaInfo& m : s.project.media()) {
        hash.addData(m.path.toUtf8());
        for (const AudioStreamInfo& a : m.audioStreams) hash.addData(a.title.toUtf8() + '\n');
        for (const MediaTranscript& t : m.transcripts) {
            hash.addData(QByteArray::number(t.audioStream) + t.language.toUtf8());
            for (const TranscriptWord& w : t.words)
                hash.addData(QByteArray::number(w.from) + '-' + QByteArray::number(w.to) + w.text.toUtf8());
        }
    }
    return hash.result().toHex();
}

QJsonObject analysisJson(const Analysis& a)
{
    QJsonArray ranges, tracks;
    for (const PauseCut::Range& r : a.ranges) {
        QJsonArray tr;
        for (int t : r.tracks) tr << t;
        QJsonObject o{{"from", r.from}, {"to", r.to}, {"kind", PauseCut::kindId(r.kind)}, {"tracks", tr}};
        if (!r.text.isEmpty()) o["text"] = r.text;
        if (r.quiet > 0) o["quiet"] = r.quiet;
        if (r.before >= 0) o["before"] = r.before;
        if (r.after >= 0) o["after"] = r.after;
        if (r.turn) o["turn"] = true;
        ranges << o;
    }
    for (int i = 0; i < a.tracks.size(); ++i) tracks << QJsonObject{{"track", a.tracks[i]}, {"threshold_db", a.thresholds.value(i)}};
    return {{"ranges", ranges}, {"tracks", tracks}, {"cached", a.cached}, {"fillers", a.fillers},
            {"filler_words", a.fillerWords}, {"fingerprint", a.fingerprint},
            {"notes", QJsonArray::fromStringList(a.notes)}, {"noisy", QJsonArray::fromStringList(a.noisy)},
            {"speakers", a.speakers}, {"turns", a.turns}, {"multicam", a.multicam}};
}

Analysis analysisFromJson(const QJsonObject& o)
{
    Analysis a;
    for (const QJsonValue& v : o.value("ranges").toArray()) {
        const QJsonObject r = v.toObject();
        PauseCut::Range x;
        x.from = r.value("from").toInt();
        x.to = r.value("to").toInt();
        x.kind = r.value("kind").toString() == "filler" ? PauseCut::Kind::Filler : PauseCut::Kind::Pause;
        for (const QJsonValue& t : r.value("tracks").toArray()) x.tracks << t.toInt();
        x.text = r.value("text").toString();
        x.quiet = r.value("quiet").toInt();
        x.before = r.value("before").toInt(-1);
        x.after = r.value("after").toInt(-1);
        x.turn = r.value("turn").toBool();
        a.ranges << x;
    }
    for (const QJsonValue& v : o.value("tracks").toArray()) {
        a.tracks << v.toObject().value("track").toInt();
        a.thresholds << v.toObject().value("threshold_db").toDouble();
    }
    a.cached = o.value("cached").toInt();
    a.fillers = o.value("fillers").toBool();
    a.fillerWords = o.value("filler_words").toInt(-1);
    a.fingerprint = o.value("fingerprint").toString();
    for (const QJsonValue& v : o.value("notes").toArray()) a.notes << v.toString();
    for (const QJsonValue& v : o.value("noisy").toArray()) a.noisy << v.toString();
    a.speakers = o.value("speakers").toArray();
    a.turns = o.value("turns").toArray();
    a.multicam = o.value("multicam").toObject();
    return a;
}

int framesOf(Session& s, const QJsonObject& op, const char* key, double fallbackS)
{
    if (!op.contains(key)) return int(std::lround(fallbackS * s.format().rate.fps()));
    const int v = parseTime(op.value(key), s.format(), key);
    if (v < 0) fail("BAD_ARGUMENT", QString("'%1' must not be negative").arg(key));
    return v;
}


// ---------- the speakers of a conversation ----------

constexpr double kMinTurnS = 2.0; // a turn holds the floor at least this long (shorter: "mhm", a laugh - the turn before)

struct Speakers {
    QStringList names;
    QVector<int> tracks;  // the timeline audio track of each (-1: an angle's microphone inside the multicam clip)
    QVector<int> angles;  // the multicam angle each is seen in (-1: none)
    QVector<bool> picture; // that angle has a picture
    QVector<std::vector<float>> peaks; // per frame of the conversation (frame lo = index 0)
    QVector<double> thresholds;        // dBFS
    bool fromAngles = false;
};

// The multicam clip the conversation is seen in: the sequence of the multicam clips on the top-most video track that
// has any (nullptr: none)
const Sequence* pictureMulticam(const Project& p, const Timeline& tl, int* track = nullptr)
{
    for (int i = tl.video.size() - 1; i >= 0; --i)
        for (const Clip& c : tl.video[i].clips)
            if (c.isMulticam() && p.sequence(c.sequenceId) && p.sequence(c.sequenceId)->multicam) {
                if (track) *track = i;
                return p.sequence(c.sequenceId);
            }
    return nullptr;
}

// The angles with sound of the one multicam clip on a track (at least two, else none)
QVector<int> soundAngles(const Project& p, const Track& t, const Sequence** out)
{
    int seq = -1;
    for (const Clip& c : t.clips)
        if (c.isMulticam()) {
            if (seq >= 0 && seq != c.sequenceId) return {}; // two multicam clips: not one conversation's microphones
            seq = c.sequenceId;
        }
    const Sequence* q = seq >= 0 ? p.sequence(seq) : nullptr;
    if (!q) return {};
    QVector<int> angles;
    for (int a = 0; a < q->angles.size(); ++a)
        if (!q->angles[a].audioTracks.isEmpty()) angles << a;
    if (angles.size() < 2) return {};
    *out = q;
    return angles;
}

// The conversation as one multicam clip on a track (its sound plays one angle; each person's microphone is an angle of
// its own): every angle with sound is a speaker, its level on the timeline's frames [lo, hi); nothing added when not
void angleSpeakers(Session& s, const Track& t, int lo, int hi, std::optional<double> fixedDb, Speakers& sp,
                   const std::function<void(double)>& report)
{
    const Sequence* q = nullptr;
    const QVector<int> angles = soundAngles(s.project, t, &q);
    if (angles.isEmpty()) return;
    for (int k = 0; k < angles.size(); ++k) {
        const int a = angles[k];
        const int n = int(angles.size());
        const auto peaks = AudioAnalysis::tracksFramePeaks(s.format(), q->timeline, q->angles[a].audioTracks,
                                                           goOn([&report, k, n](double x) {
                                                               if (report) report((k + x) / n);
                                                           }));
        failIfCanceled();
        if (!peaks) fail("DECODE_FAILED", QString("could not read the sound of angle %1 of the multicam clip").arg(a + 1));
        std::vector<float> part(size_t(hi - lo), 0.f);
        for (const Clip& c : t.clips) {
            if (!c.isMulticam() || c.sequenceId != q->id || !c.enabled) continue;
            for (int f = std::max(lo, c.start); f < std::min(hi, c.end()); ++f) {
                const int sf = Multicam::sequenceFrame(c, f);
                if (sf >= 0 && size_t(sf) < peaks->size()) part[size_t(f - lo)] = (*peaks)[size_t(sf)];
            }
        }
        sp.names << (q->angles[a].name.isEmpty() ? QString("Angle %1").arg(a + 1) : q->angles[a].name);
        sp.tracks << -1;
        sp.angles << a;
        sp.picture << Multicam::angleHas(*q, a, TrackKind::Video);
        sp.thresholds << (fixedDb ? *fixedDb : PauseCut::autoThreshold(part).db);
        sp.peaks << std::move(part);
    }
    sp.fromAngles = true;
}

// A voice track's angle in the multicam clip `q`: the one whose recordings (sound or picture) are the track's files
int angleOfTrack(const Sequence& q, const Track& t)
{
    QStringList files;
    for (const Clip& c : t.clips)
        if (!c.isNested() && !c.mediaPath.isEmpty()) files << c.mediaPath;
    for (int a = 0; a < q.angles.size(); ++a) {
        QVector<const Track*> parts;
        if (q.angles[a].videoTrack >= 0 && q.angles[a].videoTrack < q.timeline.video.size())
            parts << &q.timeline.video[q.angles[a].videoTrack];
        for (int i : q.angles[a].audioTracks)
            if (i >= 0 && i < q.timeline.audio.size()) parts << &q.timeline.audio[i];
        for (const Track* p : parts)
            for (const Clip& c : p->clips)
                if (files.contains(c.mediaPath)) return a;
    }
    return -1;
}

// The name of a voice track's speaker: the track's own name, else its angle's, else the recording's file name
QString speakerName(const Timeline& tl, int track, const Sequence* q, int angle)
{
    if (!tl.audio[track].name.trimmed().isEmpty()) return tl.audio[track].name.trimmed();
    if (q && angle >= 0 && !q->angles[angle].name.isEmpty()) return q->angles[angle].name;
    for (const Clip& c : tl.audio[track].clips)
        if (!c.mediaPath.isEmpty()) return QFileInfo(c.mediaPath).completeBaseName();
    return QString("A%1").arg(track + 1);
}

// Measuring: the quiet of every chosen track, the pauses where all are quiet, the fillers
Analysis analyse(Session& s, const QJsonObject& op, const std::function<void(double)>& report)
{
    const Timeline& tl = s.project.timeline();
    const ProjectFormat f = s.format();
    Analysis a;
    a.tracks = chosenTracks(s, tl, op);
    a.fingerprint = timelineFingerprint(s);
    const int minPause = std::max(1, framesOf(s, op, "min_pause", 0.6));
    const int pad = framesOf(s, op, "pad", 0.15);
    const int turnGap = op.contains("turn_gap") ? framesOf(s, op, "turn_gap", 0) : -1;
    if (minPause < 2 * pad + 1)
        a.notes << QString("min_pause (%1 frames) is shorter than both pads (2 x %2) and a frame: only pauses of at least "
                           "%3 frames can be cut").arg(minPause).arg(pad).arg(2 * pad + 1);
    std::optional<double> fixedDb;
    if (op.contains("threshold")) {
        const QJsonValue t = op.value("threshold");
        if (t.isDouble()) fixedDb = t.toDouble();
        else if (t.toString().trimmed().toLower() != "auto") {
            bool ok = false;
            const double db = t.toString().trimmed().remove("db", Qt::CaseInsensitive).toDouble(&ok);
            if (!ok) fail("BAD_ARGUMENT", "threshold: 'auto' or a level in dBFS like -40");
            fixedDb = db;
        }
        if (fixedDb && (*fixedDb > 0 || *fixedDb < -120)) fail("BAD_ARGUMENT", "threshold: a level in dBFS from -120 to 0");
    }
    // Where the conversation is: from the first to the last sound clip of the chosen tracks (a picture before or after
    // it is no pause)
    int lo = INT_MAX, hi = 0;
    for (int t : a.tracks)
        for (const Clip& c : tl.audio[t].clips) {
            lo = std::min(lo, c.start);
            hi = std::max(hi, c.end());
        }
    if (hi <= lo) fail("NO_AUDIO", "the chosen tracks have no sound clips");
    // Only where a chosen track has an enabled clip: a picture between the parts (B-roll, a title) is no pause
    std::vector<bool> present(size_t(hi - lo), false);
    for (int t : a.tracks)
        for (const Clip& c : tl.audio[t].clips)
            if (c.enabled)
                for (int k = std::max(lo, c.start); k < std::min(hi, c.end()); ++k) present[size_t(k - lo)] = true;
    const Timeline render = s.project.renderTimeline();
    QVector<std::vector<bool>> quiet;
    QVector<std::vector<float>> peaks;
    for (int i = 0; i < a.tracks.size(); ++i) {
        const int n = int(a.tracks.size());
        TrackPeaks p = measureTrack(f, render, a.tracks[i], [&report, i, n](double x) {
            if (report) report((i + x) / n);
        });
        if (p.cached) ++a.cached;
        // The conversation's range only, frame `lo` = index 0
        std::vector<float> part(size_t(hi - lo), 0.f);
        for (int k = lo; k < hi && size_t(k) < p.peaks.size(); ++k) part[size_t(k - lo)] = p.peaks[size_t(k)];
        const QString name = QString("A%1").arg(a.tracks[i] + 1);
        double db = 0;
        if (fixedDb) {
            db = *fixedDb;
            if (PauseCut::quietShare(part, db) < PauseCut::kNoisyQuietShare)
                a.noisy << QString("%1 (floor %2 dBFS)").arg(name).arg(r1(PauseCut::noiseFloorDb(part)));
        } else {
            const PauseCut::Threshold t = PauseCut::autoThreshold(part);
            db = t.db;
            if (t.raised)
                a.notes << QString("%1 hisses (noise floor %2 dBFS): its threshold was raised to %3 dBFS; give threshold "
                                   "(dBFS) to set it yourself").arg(name).arg(r1(t.floorDb)).arg(r1(t.db));
            if (t.quietShare < PauseCut::kNoisyQuietShare) a.noisy << QString("%1 (floor %2 dBFS)").arg(name).arg(r1(t.floorDb));
        }
        a.thresholds << r1(db);
        quiet << PauseCut::quietFrames(part, db, hi - lo);
        peaks << std::move(part);
    }
    // The speakers: one microphone each - the chosen voice tracks, or the angles of the multicam clip that is the one
    // voice track (its sound plays one angle; each person's microphone is an angle's sound). A pause is where NOBODY
    // talks: their quiet counts too
    Speakers sp;
    if (a.tracks.size() == 1) angleSpeakers(s, tl.audio[a.tracks.first()], lo, hi, fixedDb, sp, {});
    const Sequence* picture = pictureMulticam(s.project, tl);
    if (sp.fromAngles) {
        for (int i = 0; i < sp.peaks.size(); ++i) quiet << PauseCut::quietFrames(sp.peaks[i], sp.thresholds[i], hi - lo);
    } else if (a.tracks.size() >= 2) {
        for (int i = 0; i < a.tracks.size(); ++i) {
            const int angle = picture ? angleOfTrack(*picture, tl.audio[a.tracks[i]]) : -1;
            sp.names << speakerName(tl, a.tracks[i], picture, angle);
            sp.tracks << a.tracks[i];
            sp.angles << angle;
            sp.picture << (angle >= 0 && Multicam::angleHas(*picture, angle, TrackKind::Video));
            sp.peaks << peaks[i];
            sp.thresholds << a.thresholds[i];
        }
    }
    std::vector<int> who;
    if (sp.names.size() >= 2) who = Conversation::whoFromLevels(sp.peaks, sp.thresholds, hi - lo);
    QVector<PauseCut::Range> pauses = PauseCut::pauses(quiet, a.tracks, minPause, pad, &present,
                                                       who.empty() ? nullptr : &who, turnGap);
    if (!who.empty()) {
        const double fps = f.rate.fps();
        const QVector<Conversation::Turn> turns = Conversation::turns(who, int(std::lround(kMinTurnS * fps)));
        const QVector<Conversation::Share> shares = Conversation::shares(who, turns, int(sp.names.size()));
        for (int i = 0; i < sp.names.size(); ++i) {
            QJsonObject o{{"name", sp.names[i]}, {"picture", sp.picture[i]}, {"talk_s", r1(shares[i].frames / fps)},
                          {"share", r2(shares[i].share)}, {"turns", shares[i].turns},
                          {"longest_s", r1(shares[i].longest / fps)}, {"threshold_db", r1(sp.thresholds[i])}};
            if (sp.tracks[i] >= 0) o["track"] = QString("A%1").arg(sp.tracks[i] + 1);
            if (sp.angles[i] >= 0) o["angle"] = sp.angles[i] + 1;
            a.speakers << o;
        }
        for (const Conversation::Turn& t : turns) a.turns << QJsonObject{{"from", t.from + lo}, {"to", t.to + lo}, {"speaker", t.speaker}, {"speech", t.speech}};
        // The multicam clip the speakers are seen in: its segments on the top-most video track that has it
        int vt = -1;
        if (const Sequence* q = pictureMulticam(s.project, tl, &vt); q && std::any_of(sp.angles.begin(), sp.angles.end(), [](int x) { return x >= 0; })) {
            QJsonArray segs;
            for (const Clip& c : tl.video[vt].clips)
                if (c.isMulticam() && c.sequenceId == q->id && c.enabled) segs << QJsonArray{c.start, c.end(), c.angle};
            // The angles the speakers are in belong to this clip (angle speakers: the one on the voice track)
            const Sequence* heard = nullptr;
            if (!sp.fromAngles || (soundAngles(s.project, tl.audio[a.tracks.first()], &heard), heard == q))
                a.multicam = QJsonObject{{"sequence", q->id}, {"segments", segs}};
        }
    }
    QVector<PauseCut::Range> fillers;
    a.fillers = op.value("fillers").toBool();
    if (a.fillers) {
        QVector<TranscriptCut::Word> words = TranscriptCut::timelineWords(tl, s.project.media(), f.rate.fps());
        words.erase(std::remove_if(words.begin(), words.end(), [&](const TranscriptCut::Word& w) {
                        return !a.tracks.contains(w.track) || w.from < lo || w.from >= hi;
                    }),
                    words.end());
        a.fillerWords = int(words.size());
        for (TranscriptCut::Word& w : words) { // into the measured range's frames
            w.from -= lo;
            w.to -= lo;
            w.spokenTo -= lo;
        }
        fillers = PauseCut::fillers(words, peaks, a.thresholds, a.tracks);
    }
    a.ranges = PauseCut::combined(pauses, fillers);
    for (PauseCut::Range& r : a.ranges) {
        r.from += lo;
        r.to += lo;
    }
    return a;
}

QJsonArray trackNames(const QVector<int>& tracks)
{
    QJsonArray out;
    for (int t : tracks) out << QString("A%1").arg(t + 1);
    return out;
}

// A locked track keeps its content where it is while the others move up: everything on it after the first cut would
// slip out of sync (the same rule as closing a gap in the timeline)
void failLocked(const Timeline& tl, const QVector<PauseCut::Range>& ranges, const ProjectFormat& f)
{
    int first = INT_MAX;
    for (const PauseCut::Range& r : ranges) first = std::min(first, r.from);
    const auto locked = [&](const QString& track) {
        fail("TRACK_LOCKED", QString("%1 is locked and has content after the first cut at %2 - unlock it, else it "
                                     "would slip out of sync with the tracks that move up")
                                 .arg(track, tc(first, f)));
    };
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size(); ++i) {
            const Track& t = tl.tracks(k)[i];
            if (t.locked && std::any_of(t.clips.begin(), t.clips.end(), [&](const Clip& c) { return c.end() > first; }))
                locked(QString("%1%2").arg(k == TrackKind::Video ? "V" : "A").arg(i + 1));
        }
    for (int i = 0; i < tl.subtitles.size(); ++i) {
        const SubtitleTrack& t = tl.subtitles[i];
        if (t.locked && std::any_of(t.cues.begin(), t.cues.end(), [&](const SubtitleCue& c) { return c.end > first; }))
            locked(QString("ST%1").arg(i + 1));
    }
}

// Short fades at every new cut edge on the audio tracks: music or game sound cut mid-wave would click
void fadeCutEdges(Session& s, const QVector<QPair<int, int>>& merged)
{
    const double fps = s.format().rate.fps();
    const int n = std::clamp(int(std::lround(fps * 0.04)), 1, 2);
    QVector<int> points;
    int removed = 0;
    for (const auto& r : merged) {
        points << r.first - removed;
        removed += r.second - r.first;
    }
    s.project.edit(T("Pausen schneiden"), [&](Timeline& tl) {
        for (Track& t : tl.audio) {
            if (t.locked) continue;
            for (Clip& c : t.clips) {
                if (points.contains(c.start)) c.fadeIn = std::max(c.fadeIn, std::min(n, c.length()));
                if (points.contains(c.end())) c.fadeOut = std::max(c.fadeOut, std::min(n, c.length()));
            }
        }
    });
}

void opCutPauses(Session& s, const QJsonObject& op)
{
    const ProjectFormat f = s.format();
    const Timeline& tl = s.project.timeline();
    if (TimelineOps::endFrame(tl) <= 0) s.failEmpty();
    Analysis a;
    bool analysed = false;
    if (op.contains("ranges")) {
        // Only these (a choice of the ranges an earlier run listed): nothing is measured
        const QJsonArray list = op.value("ranges").toArray();
        if (list.isEmpty() && !op.value("ranges").isArray())
            fail("BAD_ARGUMENT", "ranges: [[from, to], ...] or [{from, to}, ...] (timeline times)");
        const QStringList passBack = kRangeExtraKeys + kPauseRangeExtraKeys;
        for (int i = 0; i < list.size(); ++i) {
            const QJsonValue& v = list[i];
            if (v.isObject()) checkObjectKeys(v.toObject(), kRangeKeys, QString("ranges[%1]").arg(i), passBack);
            // A pair, or an entry of the list an earlier run answered ({n, from, to, ...})
            QJsonValue rf, rt;
            if (!rangeEnds(v, &rf, &rt))
                fail("BAD_ARGUMENT", "ranges: each one is [from, to] or {from, to} (an entry of an earlier run's list)");
            PauseCut::Range r;
            r.from = parseTime(rf, f, "ranges");
            r.to = parseTime(rt, f, "ranges");
            if (r.to <= r.from) fail("BAD_ARGUMENT", QString("ranges: %1 must end after it starts").arg(tc(r.from, f)));
            a.ranges << r;
        }
        std::sort(a.ranges.begin(), a.ranges.end(), [](const PauseCut::Range& x, const PauseCut::Range& y) { return x.from < y.from; });
    } else if (op.contains("_pauses")) {
        a = analysisFromJson(op.value("_pauses").toObject()); // measured by schneidi-cli (preparePauses)
        analysed = true;
        if (a.fingerprint != timelineFingerprint(s))
            fail("PAUSES_STALE", "the timeline or one of its files changed since its pauses were measured: run cut_pauses again");
    } else if (Live::host() && !MeasureMemo::replaying()) {
        // Inside the app nothing is decoded (the user would wait): schneidi-cli measures before it sends the edit, or
        // the app itself on a copy (Live::rehearseEdit)
        fail("LIVE_NOT_PREPARED", "cut_pauses without ranges is measured by schneidi-cli first (preparePauses): send it "
                                  "as the first op of an edit through schneidi-cli or MCP, or give ranges");
    } else {
        // Not only the sound decides: track names (which one is a voice), clip ids and the words of the transcripts
        a = MeasureMemo::of("cut_pauses " + QJsonDocument(op).toJson(QJsonDocument::Compact) + timelineFingerprint(s).toLatin1()
                                + transcriptsFingerprint(s),
                            s.project.renderTimeline(), [&] { return analyse(s, op, {}); });
        analysed = true;
    }
    QJsonObject note;
    if (analysed) {
        QJsonArray tracks;
        for (int i = 0; i < a.tracks.size(); ++i)
            tracks << QJsonObject{{"track", QString("A%1").arg(a.tracks[i] + 1)}, {"threshold_db", a.thresholds.value(i)}};
        note["tracks"] = tracks;
        if (a.cached > 0) note["cached"] = a.cached;
        if (!a.notes.isEmpty()) note["notes"] = QJsonArray::fromStringList(a.notes);
        if (!a.speakers.isEmpty()) {
            note["speakers"] = a.speakers;
            note["turns"] = a.turns;
            if (!a.multicam.isEmpty()) note["multicam"] = a.multicam;
        }
    }
    QJsonArray list;
    int removed = 0;
    for (int i = 0; i < a.ranges.size(); ++i) {
        const PauseCut::Range& r = a.ranges[i];
        QJsonObject o{{"n", i + 1}, {"from", r.from}, {"to", r.to}, {"from_s", r2(seconds(r.from, f))},
                      {"to_s", r2(seconds(r.to, f))}, {"length_s", r2(seconds(r.to - r.from, f))}};
        if (r.quiet > 0) o["quiet_s"] = r2(seconds(r.quiet, f)); // the pause as heard, its pads included
        if (r.before >= 0 && r.before < a.speakers.size()) o["before"] = a.speakers[r.before].toObject()["name"];
        if (r.after >= 0 && r.after < a.speakers.size()) o["after"] = a.speakers[r.after].toObject()["name"];
        if (r.turn) o["turn"] = true;
        if (analysed) {
            o["kind"] = PauseCut::kindId(r.kind);
            o["tracks"] = trackNames(r.tracks);
        }
        if (!r.text.isEmpty()) o["text"] = r.text;
        list << o;
        removed += r.to - r.from;
    }
    note["ranges"] = list;
    note["cut"] = int(a.ranges.size());
    note["removed_s"] = r2(seconds(removed, f));
    if (a.fillers) note["filler_words"] = a.fillerWords;
    if (a.fillers && a.fillerWords == 0)
        note["fillers"] = "no transcript on these tracks: transcribe them first (transcribe verbatim:true writes the "
                          "fillers whisper otherwise leaves out); only pauses were cut";
    else if (a.fillers)
        note["fillers"] = "only fillers the transcript contains (transcribe verbatim:true writes more of them)";
    if (a.ranges.isEmpty()) {
        if (!analysed) note["note"] = "no ranges given";
        else if (!a.noisy.isEmpty()) {
            note["never_quiet"] = QJsonArray::fromStringList(a.noisy);
            note["note"] = QString("never quiet: %1 - its noise stays above the threshold, so no pause is common to all "
                                   "tracks; give threshold (dBFS, above that floor) or leave the track out with tracks")
                               .arg(a.noisy.join(", "));
        } else {
            note["note"] = "no pause long enough where every chosen track is quiet (try a shorter min_pause)";
        }
        s.notes << QJsonObject{{"cut_pauses", note}};
        return;
    }
    failLocked(tl, a.ranges, f);
    QVector<QPair<int, int>> pairs;
    for (const PauseCut::Range& r : a.ranges) pairs << qMakePair(r.from, r.to);
    // Tracks not listened to that had sound in the cut time (music, game sound): cut with the rest, said so
    if (analysed) {
        QStringList also;
        for (int i = 0; i < tl.audio.size(); ++i) {
            if (a.tracks.contains(i) || tl.audio[i].muted) continue;
            int n = 0;
            for (const auto& r : pairs)
                if (std::any_of(tl.audio[i].clips.begin(), tl.audio[i].clips.end(),
                                [&](const Clip& c) { return c.enabled && c.start < r.second && r.first < c.end(); }))
                    ++n;
            if (n > 0) also << QString("A%1 (%2 of the ranges)").arg(i + 1).arg(n);
        }
        if (!also.isEmpty())
            note["also_cut"] = QString("not listened to but cut with the rest: %1 - its sound jumps at those cuts "
                                       "(short fades soften them); leave it out of the cut by moving it to its own "
                                       "timeline, or add it to tracks").arg(also.join(", "));
    }
    const int before = TimelineOps::endFrame(tl);
    s.editor.deleteRanges(pairs, true, T("Pausen schneiden"), TimelineOps::MarkerCut::MoveToCut);
    fadeCutEdges(s, TranscriptCut::mergeRanges(pairs));
    note["length_before_s"] = r2(seconds(before, f));
    note["length_after_s"] = r2(seconds(TimelineOps::endFrame(s.project.timeline()), f));
    s.notes << QJsonObject{{"cut_pauses", note}};
}

} // namespace

// Extra read-only keys emitted by opCutPauses's note.ranges[] above beside from/to/kRangeExtraKeys
// (shared by opCutPauses and delete_range so a dry_run/plan answer can be passed straight back)
const QStringList kPauseRangeExtraKeys{"n", "kind", "length_s", "quiet_s", "tracks", "text", "before", "after", "turn"};

QJsonObject preparePauses(const QJsonObject& editArgs, Context& ctx)
{
    QJsonArray ops = editArgs.value("ops").isObject() ? QJsonArray{editArgs.value("ops")} : editArgs.value("ops").toArray();
    // Only a first op measures what the app shows now (a later one would see the edits before it: the app measures it)
    if (ops.isEmpty()) return editArgs;
    QJsonObject op = ops[0].toObject();
    if (op.value("op").toString() != "cut_pauses" || op.contains("ranges") || op.contains("_pauses")) return editArgs;
    // An error (unknown track, no sound …) is the answer as it is: the app never measures, so passing the op on
    // unmeasured only turned it into a misleading LIVE_NOT_PREPARED there (review 21.11.)
    Session s(editArgs.value("project").toString()); // a copy of what the app shows
    s.selectTimeline(editArgs.value("timeline"));
    if (ctx.stage) ctx.stage("cut_pauses");
    const Analysis a = analyse(s, op, ctx.progress);
    op["_pauses"] = analysisJson(a);
    ops[0] = op;
    QJsonObject out = editArgs;
    out["ops"] = ops;
    return out;
}

void addPauseOps(QVector<OpDef>& ops)
{
    ops << OpDef{"cut_pauses",
                 "{op:'cut_pauses', tracks?, min_pause?:'0.6s', pad?:'0.15s', turn_gap?, fillers?:false, "
                 "threshold?:'auto', ranges?:[[from, to], ...]}",
                 "a conversation without pauses: cut out where every chosen track is quiet (and filler words), with "
                 "ripple over all tracks so they stay in sync (one undo step)",
                 "tracks = the audio tracks to listen to (\"A1,A2\" or names; default: the voice tracks when there is "
                 "music or game sound too, else every audible track with clips). A pause counts only where EVERY one "
                 "of them is quiet at least min_pause long; pad of quiet stays at both ends of it (min_pause and pad of `silence`: 0.5s and 0.1s). Each track is "
                 "measured alone against its own threshold (threshold 'auto': its noise floor - 10th percentile of "
                 "its frames' peaks - plus 8 dB, between -60 and -35 dBFS, so a noisy microphone does not hold up "
                 "every cut; a microphone with a floor above -43 dBFS that would be quiet in under 2 % of its frames "
                 "gets floor + 4 dB, the notes say so; a number = that level in dBFS for all). Only between the first "
                 "and the last sound clip of those tracks, and only where one of them has an enabled clip (a picture "
                 "between two parts - B-roll, a title - is never cut). Speakers: each chosen track is one person's microphone; one "
                 "chosen track that is a multicam clip whose angles have their own sound = each such angle is a "
                 "person (their microphones' quiet counts too: a pause is where NOBODY talks). With two or more, per "
                 "frame the one clearly talking (loudest against their own threshold, so the other microphone's bleed "
                 "does not count); a pause between two different speakers is a turn change: turn_gap (seconds, e.g. "
                 "'0.4s'; default none = cut like any pause) of its quiet stays, half before and half after the cut, "
                 "instead of a pad at each end. fillers:true also cuts hesitation sounds (äh, ähm, uh, um, euh, eee …) of the "
                 "transcripts while the other tracks are quiet - only as good as the transcript: whisper leaves most "
                 "of them out, transcribe with verbatim:true first (the transcript's language decides what is a filler; "
                 "answers like \"mhm\" stay). Without ranges the op measures and cuts everything "
                 "it finds; ranges = cut exactly these (timeline times: [from, to] pairs or the {n, from, to, ...} "
                 "entries an earlier run listed, as they are - leave out the ones to keep). Markers in a pause move to the cut, subtitles follow, every new sound edge gets a "
                 "1-2 frame fade (no clicks); a track not listened to that is cut too is named in also_cut. A locked "
                 "track (video, audio, subtitles) with content after the first cut = error TRACK_LOCKED. Live in the "
                 "app schneidi-cli measures first; a timeline changed meanwhile = PAUSES_STALE. The answer's notes give cut_pauses {ranges:[{n, kind:'pause'|"
                 "'filler', from, to, from_s, to_s, length_s, quiet_s?, tracks, text?, before?, after?, turn?}] (timeline frames "
                 "before the cut; before/after = the speakers around a pause, turn = they differ), cut, removed_s, "
                 "tracks:[{track, threshold_db}], speakers?:[{name, track?, angle?, picture, talk_s, share, turns, "
                 "longest_s}] (two or more; a turn = at least 2 s of one speaker), turns?:[{from, to, speaker, speech}] (speech = frames heard, without the silence in it), "
                 "multicam?:{sequence, segments}, length_before_s, length_after_s}. To look first: "
                 "dry_run:true or plan:true.",
                 opCutPauses, {"_pauses"}, {{"ranges[]", kRangeKeys}}};
}

} // namespace Cli::detail
