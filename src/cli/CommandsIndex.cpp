// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli `index`: the material index (engine/MediaIndex) - build it, search it (core/IndexSearch), write
// descriptions and tags into it
#include "cli/AnalysisDetail.h"

#include "core/ContactSheet.h"
#include "core/PathKey.h"
#include "core/Retime.h"
#include "engine/MediaIndex.h"
#include "engine/Snapshot.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

#include <algorithm>
#include <cmath>

namespace Cli::detail {

namespace {

constexpr int kSheetTiles = 40; // shots shown to the AI at once (MCP)

double r2(double v) { return std::round(v * 100) / 100; }
double r3(double v) { return std::round(v * 1000) / 1000; }

QJsonObject shotJson(const MediaIndex::Shot& s, const QString& thumbFile)
{
    const MediaIndex::Quality& q = s.quality;
    QJsonObject quality{{"sharp", r2(q.sharp)}, {"bright", r2(q.bright)},     {"dark", q.dark},
                        {"overexposed", q.overexposed}, {"blurry", q.blurry}, {"motion", q.motion},
                        {"pan", q.pan},         {"face", q.face}};
    if (q.faces >= 0) quality["faces"] = q.faces; // only measured with the face model (extension "faces")
    if (q.faces > 0) quality["face_box"] = QJsonArray{r3(q.faceX), r3(q.faceY), r3(q.faceW), r3(q.faceH)};
    QJsonObject o{{"n", s.n}, {"from_s", r3(s.from)}, {"to_s", r3(s.to)}, {"thumb_s", r3(s.thumb)}, {"quality", quality}};
    if (!thumbFile.isEmpty()) o["thumb"] = thumbFile;
    if (!s.speech.isEmpty()) o["speech"] = s.speech;
    if (!s.events.isEmpty()) {
        QJsonArray ev;
        for (const AudioEvents::Event& e : s.events)
            ev << QJsonObject{{"kind", e.kind}, {"from_s", r3(e.from)}, {"to_s", r3(e.to)}, {"conf", r2(e.conf)}};
        o["events"] = ev;
    }
    if (!s.tags.isEmpty()) o["tags"] = QJsonArray::fromStringList(s.tags);
    if (!s.desc.isEmpty()) o["desc"] = s.desc;
    if (s.actionS) o["action_s"] = r3(*s.actionS);
    else if (s.motionPeakS) o["motion_peak_s"] = r3(*s.motionPeakS);
    if (!s.who.isEmpty()) o["who"] = QJsonArray::fromStringList(s.who);
    if (!s.where.isEmpty()) o["where"] = s.where;
    return o;
}

// The files to look at: 'files'/'file', else the project's media
struct Material {
    std::unique_ptr<Session> session;
    QStringList files;
};

Material materialOf(const QJsonObject& a)
{
    Material m;
    if (a.contains("project")) {
        m.session = std::make_unique<Session>(a["project"].toString());
        m.session->selectTimeline(a["timeline"]);
    }
    if (a.contains("file")) m.files << absolute(a["file"].toString());
    for (const QJsonValue& v : a["files"].toArray()) m.files << absolute(v.toString());
    if (m.files.isEmpty() && m.session)
        for (const MediaInfo& mi : m.session->project.media())
            if (mi.hasVideo || mi.hasAudio) m.files << mi.path;
    m.files.removeDuplicates();
    return m;
}

// The words of the project's transcripts of a file (all its audio streams)
void addProjectSpeech(const Material& m, MediaIndex::Entry& e)
{
    if (!m.session) return;
    const MediaInfo* mi = m.session->project.mediaInfo(e.file);
    if (!mi) return;
    for (const MediaTranscript& t : mi->transcripts) MediaIndex::addSpeech(e, t.words);
}

QVector<MediaIndex::Entry> entriesOf(const Material& m, bool refresh, bool measure, Context& ctx)
{
    QVector<MediaIndex::Entry> out;
    for (int i = 0; i < m.files.size(); ++i) {
        const QString& file = m.files[i];
        if (ctx.stage) ctx.stage(QFileInfo(file).fileName());
        std::optional<MediaIndex::Entry> e;
        if (!refresh) e = MediaIndex::cached(file);
        if (!e && measure) {
            if (!QFileInfo::exists(file)) fail("NOT_FOUND", "file not found: " + file);
            MediaIndex::Options o;
            o.refresh = refresh;
            const int n = int(m.files.size());
            o.progress = goOn([&ctx, i, n](double p) {
                if (ctx.progress) ctx.progress((i + p) / n);
            });
            QString error;
            e = MediaIndex::build(file, o, &error);
            failIfCanceled();
            if (!e) fail("DECODE_FAILED", error);
        }
        if (!e) continue;
        addProjectSpeech(m, *e);
        out << *e;
        if (ctx.progress) ctx.progress(double(i + 1) / m.files.size());
    }
    return out;
}

// Timeline frame where clip c plays source frame `source` (as EditOps' timeRef), -1 = not inside the clip
int timelineAt(const Project& p, const Clip& c, int source)
{
    const MediaInfo* m = p.mediaInfo(c.mediaPath);
    const RetimeMap map(c, m ? m->length : 0);
    const int t = c.start + map.materialForPicture(source) - c.in;
    return t >= c.start && t < c.end() ? t : -1;
}

// Where the source range [from, to) seconds of `file` plays on the edited timeline: per clip (video clips, or the
// audio clips of a sound-only file) the part of it that shows the range
QJsonArray placements(const Session& s, const QString& file, double from, double to)
{
    const ProjectFormat f = s.format();
    const Project& p = s.project;
    const Timeline& tl = p.timeline();
    const double fps = f.rate.fps();
    const int srcFrom = int(std::floor(from * fps + 1e-6)), srcTo = std::max(srcFrom + 1, int(std::ceil(to * fps - 1e-6)));
    QJsonArray out;
    for (TrackKind kind : {TrackKind::Video, TrackKind::Audio}) {
        const QVector<Track>& tracks = kind == TrackKind::Video ? tl.video : tl.audio;
        for (int ti = 0; ti < tracks.size(); ++ti)
            for (const Clip& c : tracks[ti].clips) {
                if (c.kind != ClipKind::Media || !PathKey::same(c.mediaPath, file)) continue;
                const MediaInfo* m = p.mediaInfo(c.mediaPath);
                const RetimeMap map(c, m ? m->length : 0);
                const int a = map.pictureFrame(c.in), b = map.pictureFrame(c.out);
                const int lo = std::max(srcFrom, std::min(a, b)), hi = std::min(srcTo, std::max(a, b) + 1);
                if (hi <= lo) continue;
                const int t0 = timelineAt(p, c, lo), t1 = timelineAt(p, c, hi - 1);
                if (t0 < 0 || t1 < 0) continue;
                QJsonObject o = range(std::min(t0, t1), std::max(t0, t1) + 1, f);
                o["clip"] = c.id;
                o["track"] = trackName({kind, ti});
                out << o;
            }
        if (!out.isEmpty()) break; // the picture's clips; their linked sound would only repeat them
    }
    return out;
}

// Looking for what happens (several pictures per shot) also needs the described shots whose action_s is still missing
bool isOpen(const MediaIndex::Shot& s, int frames) { return s.desc.isEmpty() || (frames > 1 && !s.actionS); }

// Shots as pictures (MCP: the AI looks and writes `annotate`): 1..5 evenly spread pictures per shot (not the very first
// or last frame), next to each other, labelled "<file#>.<shot> @<sec>s". kSheetTiles limits total pictures; shots that
// did not fit are counted in sheet_left and skipped with sheet_offset on the next call.
void addSheet(const QVector<MediaIndex::Entry>& entries, bool onlyOpen, int frames, int sheetOffset,
              Context& ctx, QJsonObject& result)
{
    QVector<QImage> images;
    QStringList labels;
    QJsonArray shown;
    int skipped = 0;
    int sheetLeft = 0;
    for (int fi = 0; fi < entries.size(); ++fi) {
        const MediaIndex::Entry& e = entries[fi];
        if (!e.video) continue;
        std::optional<MediaSource> ms;
        ProjectFormat f;
        std::unique_ptr<Snapshot::Source> snap;
        for (const MediaIndex::Shot& s : e.shots) {
            if (onlyOpen && !isOpen(s, frames)) continue;
            if (skipped < sheetOffset) {
                ++skipped;
                continue;
            }
            if (images.size() + frames > kSheetTiles) {
                ++sheetLeft;
                continue;
            }
            if (!snap) {
                try {
                    ms = openMedia({{"file", e.file}});
                } catch (const Error&) {
                    break;
                }
                f = pictureFormat(*ms);
                snap = Snapshot::Source::media(f, e.file);
            }
            QVector<QImage> shotImgs;
            QStringList shotLabels;
            QVector<double> shotTimes;
            const double fps = f.rate.fps();
            for (int k = 0; k < frames; ++k) {
                const double at = frames == 1 ? s.thumb : s.from + (k + 0.5) * (s.to - s.from) / frames;
                const int frame = std::clamp(int(std::lround(at * fps)), 0, std::max(0, ms->info.length - 1));
                const QImage img = snap->frame(frame, 320);
                if (img.isNull()) continue;
                shotImgs << img;
                shotLabels << QString("%1.%2 @%3s").arg(fi + 1).arg(s.n).arg(at, 0, 'f', 1);
                shotTimes << r3(at);
            }
            if (shotImgs.isEmpty()) continue;
            for (int k = 0; k < shotImgs.size(); ++k) {
                images << shotImgs[k];
                labels << shotLabels[k];
                shown << QJsonObject{{"label", shotLabels[k]}, {"file", e.file}, {"shot", s.n}, {"at_s", shotTimes[k]}};
            }
        }
    }
    if (sheetLeft > 0) result["sheet_left"] = sheetLeft;
    if (images.isEmpty()) return;
    // Keep all frames of a shot side by side on the same row when frames > 1
    const int cols = frames == 1 ? (images.size() > 16 ? 6 : 4)
                                 : std::min<int>(int(images.size()), std::max(1, 6 / frames) * frames);
    ctx.images << ContactSheet::compose(images, labels, cols);
    result["sheet"] = shown;
}

QJsonArray annotateAll(const QJsonArray& list, Context& ctx)
{
    static const QStringList kAllowed{"file", "shot", "desc", "tags", "action_s", "who", "where"};
    QJsonArray done;
    for (const QJsonValue& v : list) {
        if (!v.isObject()) fail("BAD_ARGUMENT", "annotate: each entry is {file, shot, desc?, tags?, action_s?, who?, where?}");
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it)
            if (!kAllowed.contains(it.key()))
                fail("BAD_ARGUMENT",
                     QString("annotate: unknown key '%1' (allowed: file, shot, desc, tags, action_s, who, where)").arg(it.key()));
        const QString file = absolute(o["file"].toString());
        if (file.isEmpty() || !o["shot"].isDouble()) fail("BAD_ARGUMENT", "annotate: each entry needs 'file' and 'shot'");
        if (!o.contains("desc") && !o.contains("tags") && !o.contains("action_s") && !o.contains("who")
            && !o.contains("where"))
            fail("BAD_ARGUMENT", "annotate: give at least one of 'desc', 'tags', 'action_s', 'who', 'where'");
        std::optional<MediaIndex::Entry> e = MediaIndex::cached(file);
        if (!e) {
            Material m;
            m.files << file;
            const QVector<MediaIndex::Entry> built = entriesOf(m, false, true, ctx);
            if (built.isEmpty()) fail("NOT_FOUND", "file not found: " + file);
            e = built.first();
        }
        MediaIndex::NotePatch patch;
        if (o.contains("desc")) {
            if (!o["desc"].isNull() && !o["desc"].isString()) fail("BAD_ARGUMENT", "annotate: desc must be text");
            patch.desc = o["desc"].toString();
        }
        if (o.contains("tags")) {
            QStringList t;
            const QJsonValue tv = o["tags"];
            if (tv.isNull()) {
            } else if (tv.isString()) {
                t = tv.toString().split(',', Qt::SkipEmptyParts);
            } else if (tv.isArray()) {
                for (const QJsonValue& x : tv.toArray()) t << x.toString();
            } else {
                fail("BAD_ARGUMENT", "annotate: tags must be a list of strings or comma-separated text");
            }
            patch.tags = t;
        }
        if (o.contains("action_s")) {
            const QJsonValue av = o["action_s"];
            if (av.isNull() || (av.isString() && av.toString().trimmed().isEmpty())) {
                patch.actionS = std::optional<double>{std::nullopt};
            } else if (av.isDouble() && std::isfinite(av.toDouble())) {
                patch.actionS = std::optional<double>{av.toDouble()};
            } else {
                fail("BAD_ARGUMENT", "annotate: action_s must be a number in seconds (or empty/null to clear)");
            }
        }
        if (o.contains("who")) {
            QStringList w;
            const QJsonValue wv = o["who"];
            if (wv.isNull()) {
            } else if (wv.isString()) {
                w = wv.toString().split(',', Qt::SkipEmptyParts);
            } else if (wv.isArray()) {
                for (const QJsonValue& x : wv.toArray()) {
                    if (!x.isString()) fail("BAD_ARGUMENT", "annotate: who entries must be strings");
                    w << x.toString();
                }
            } else {
                fail("BAD_ARGUMENT", "annotate: who must be a list of names (or empty to clear)");
            }
            patch.who = w;
        }
        if (o.contains("where")) {
            if (!o["where"].isNull() && !o["where"].isString()) fail("BAD_ARGUMENT", "annotate: where must be text");
            patch.where = o["where"].toString();
        }
        QString error;
        if (!MediaIndex::annotate(*e, o["shot"].toInt(), patch, &error)) fail("BAD_ARGUMENT", error);
        for (const MediaIndex::Shot& s : e->shots)
            if (s.n == o["shot"].toInt()) {
                QJsonObject out{{"file", file}, {"shot", s.n}, {"from_s", r3(s.from)}, {"to_s", r3(s.to)},
                                {"desc", s.desc}, {"tags", QJsonArray::fromStringList(s.tags)}};
                if (s.actionS) out["action_s"] = r3(*s.actionS);
                if (!s.who.isEmpty()) out["who"] = QJsonArray::fromStringList(s.who);
                if (!s.where.isEmpty()) out["where"] = s.where;
                done << out;
            }
    }
    return done;
}

} // namespace

QJsonObject cmdIndex(const QJsonObject& a, Context& ctx)
{
    QJsonObject result;
    if (a.contains("annotate")) {
        if (!a["annotate"].isArray()) fail("BAD_ARGUMENT", "annotate: a list of {file, shot, desc?, tags?}");
        result["annotated"] = annotateAll(a["annotate"].toArray(), ctx);
        if (!a.contains("query")) return result;
    }
    const int frames = a.contains("frames") ? a["frames"].toInt() : 1;
    if (frames < 1 || frames > 5) fail("BAD_ARGUMENT", "frames must be 1..5");
    const int sheetOffset = a.contains("sheet_offset") ? a["sheet_offset"].toInt() : 0;
    if (sheetOffset < 0) fail("BAD_ARGUMENT", "sheet_offset must be >= 0");
    const Material m = materialOf(a);
    if (m.files.isEmpty()) fail("BAD_ARGUMENT", "give 'files' (or 'file'), or a 'project' whose media to index");
    const bool refresh = a["refresh"].toBool();
    const QVector<MediaIndex::Entry> entries = entriesOf(m, refresh, true, ctx);

    if (a.contains("query")) {
        QVector<IndexSearch::Shot> shots;
        for (const MediaIndex::Entry& e : entries) shots += MediaIndex::searchable(e);
        const int top = a.contains("top") ? std::clamp(a["top"].toInt(), 1, 200) : 10;
        QJsonArray hits;
        for (const IndexSearch::Hit& h : IndexSearch::search(a["query"].toString(), shots, top)) {
            QJsonObject o{{"file", h.file}, {"shot", h.n}, {"from_s", r3(h.from)}, {"to_s", r3(h.to)},
                          {"score", h.score}, {"why", h.why}};
            if (m.session) {
                const QJsonArray at = placements(*m.session, h.file, h.from, h.to);
                if (!at.isEmpty()) o["timeline"] = at;
            }
            hits << o;
        }
        result["hits"] = hits;
        result["query_words"] = QJsonArray::fromStringList(IndexSearch::queryWords(a["query"].toString()));
        if (hits.isEmpty())
            result["note"] = "nothing found; descriptions and tags make shots findable (annotate)";
        return result;
    }

    const QString thumbs = a["thumbs"].toString();
    QJsonArray media;
    bool allCached = true;
    int undescribed = 0, open = 0;
    for (const MediaIndex::Entry& e : entries) {
        allCached = allCached && e.cached;
        std::unique_ptr<Snapshot::Source> snap;
        ProjectFormat f;
        int length = 0;
        if (!thumbs.isEmpty() && e.video) {
            const MediaSource ms = openMedia({{"file", e.file}});
            f = pictureFormat(ms);
            length = ms.info.length;
            snap = Snapshot::Source::media(f, e.file);
            QDir().mkpath(thumbs);
        }
        QJsonArray shots;
        for (const MediaIndex::Shot& s : e.shots) {
            QString thumbFile;
            if (snap) {
                const QImage img = snap->frame(std::clamp(int(std::lround(s.thumb * f.rate.fps())), 0, std::max(0, length - 1)), 320);
                // The name plus a short hash of the whole path: two "clip.mp4" from different folders (or clip.mp4 and
                // clip.mov) overwrote each other's pictures
                const QString tag = QString::fromLatin1(
                    QCryptographicHash::hash(e.file.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
                thumbFile = QDir(thumbs).absoluteFilePath(QString("%1_%2_shot%3.jpg")
                                                              .arg(QFileInfo(e.file).completeBaseName(), tag)
                                                              .arg(s.n, 3, 10, QChar('0')));
                if (img.isNull() || !img.save(thumbFile, "JPG", 85)) thumbFile.clear();
            }
            if (s.desc.isEmpty()) ++undescribed;
            if (e.video && isOpen(s, frames)) ++open;
            shots << shotJson(s, thumbFile);
        }
        media << QJsonObject{{"file", e.file}, {"duration_s", r3(e.duration)}, {"video", e.video}, {"shots", shots}};
    }
    result["media"] = media;
    result["cached"] = allCached;
    if (ctx.mcp && a["sheet"].toBool(true) && open) addSheet(entries, true, frames, sheetOffset, ctx, result);
    if (undescribed) {
        QString note = QString("%1 shots have no description yet: look at them (sheet, or `frames`) and write "
                               "{annotate:[{file, shot, desc, tags, action_s, who, where}]} - then `index` query finds them")
                           .arg(undescribed);
        if (const int left = result["sheet_left"].toInt(); left > 0)
            note += QString(" (%1 more did not fit on this sheet; pass sheet_offset:%2 or annotate these first)")
                        .arg(left)
                        .arg(sheetOffset + (result["sheet"].toArray().size() / frames));
        result["note"] = note;
    }
    return result;
}

} // namespace Cli::detail
