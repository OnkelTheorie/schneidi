// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: commands on projects (new, info, import, edit, backups, restore, render, effects) and the app
#include "cli/AnalysisDetail.h"
#include "cli/CommandsDetail.h"
#include "cli/Live.h"
#include "cli/Sandbox.h"

#include "core/Accents.h"
#include "core/AiMemory.h"
#include "core/ChannelLayout.h"
#include "core/Chapters.h"
#include "core/CodeTrust.h"
#include "core/CompRecipes.h"
#include "core/Editor.h"
#include "core/ExportCheck.h"
#include "core/Presets.h"
#include "core/SfxSynth.h"
#include "core/Shapes.h"
#include "core/StreamPresets.h"
#include "core/EffectFavorites.h"
#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/GradeWindows.h"
#include "core/LiveHost.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/RenderJob.h"
#include "core/Retime.h"
#include "core/ReviewSheet.h"
#include "core/Selection.h"
#include "core/StartTemplates.h"
#include "core/Subtitles.h"
#include "core/TargetSize.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/Engine.h"
#include "engine/ExportWriter.h"
#include "engine/Exporter.h"
#include "engine/HardwareEncoders.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/CustomEffects.h"
#include "engine/ClipFormat.h"
#include "engine/ProxyCleanup.h"
#include "engine/RenderQueue.h"
#include "engine/Snapshot.h"
#include "engine/Stabilizer.h"
#include "engine/picture/ReviewOverlay.h"

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <memory>

namespace Cli::detail {

namespace {

// trust_custom_code:true (render, edit, app open): the caller vouches for the project's custom code (filter chains,
// shaders; core/CodeTrust.h): it renders in this run and is remembered for the file. In the app the user decides:
// the TrustDialog asks (an AI may pass the flag because of text it read in a project); the command waits for it.
void trustCustomCode(Session& s, const QJsonObject& a)
{
    if (!a["trust_custom_code"].toBool()) return;
    const ProjectData data = s.project.data();
    if (CodeTrust::untrusted(data).isEmpty()) return;
    if (LiveHost* h = Live::host()) {
        if (!h->liveAskTrust(data, Live::isAppProject(s.path) ? h->liveProjectPath() : s.path))
            s.notes << "trust_custom_code: the user did not allow the custom code; it stays skipped";
        return;
    }
    if (Live::isAppProject(s.path)) { // the app's project outside the app: only the user there can trust it
        s.notes << "trust_custom_code: ask in the app instead (edit with trust_custom_code shows the user a dialog)";
        return;
    }
    const QStringList codes = CodeTrust::codes(data);
    CodeTrust::trust(codes);
    if (!s.path.isEmpty() && QFileInfo(s.path).isFile()) CodeTrust::remember(s.path, codes);
}

// The changes of an edit without the long effect parameters (shader code, filter chains): they were repeated for every
// changed clip (answers of 40 KB). `params` = inside an effect's params
QJsonValue shortParams(const QJsonValue& v, bool params = false)
{
    constexpr qsizetype kLong = 200;
    if (v.isString() && params && v.toString().size() > kLong)
        return QString("… (%1 characters; full:true shows it)").arg(v.toString().size());
    if (v.isArray()) {
        QJsonArray out;
        for (const QJsonValue& x : v.toArray()) out << shortParams(x, params);
        return out;
    }
    if (!v.isObject()) return v;
    QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) it.value() = shortParams(it.value(), params || it.key() == "params" || it.key() == "code");
    return o;
}

// A timeline as `info` with summary shows it: counts instead of the lists (the full JSON of a long timeline is big)
QJsonObject summarized(QJsonObject tl)
{
    QJsonArray tracks;
    int clips = 0;
    for (const QJsonValue& v : tl["tracks"].toArray()) {
        QJsonObject t = v.toObject();
        const int n = t["clips"].toArray().size();
        clips += n;
        t.remove("clips");
        t["clips"] = n;
        tracks << t;
    }
    tl["tracks"] = tracks;
    tl["clips"] = clips;
    tl["markers"] = tl["markers"].toArray().size();
    if (tl.contains("notes")) tl["notes"] = tl["notes"].toArray().size(); // story sections stay (a few, small)
    QJsonArray subs;
    for (const QJsonValue& v : tl["subtitles"].toArray()) {
        QJsonObject st = v.toObject();
        st["cues"] = st["cues"].toArray().size();
        st.remove("style");
        subs << st;
    }
    if (!subs.isEmpty()) tl["subtitles"] = subs;
    else tl.remove("subtitles");
    return tl;
}

// Every clip and subtitle of every timeline as `info` shows it, by timeline and id: what an edit changed
struct Shown {
    int sequence = 0;
    QJsonObject json;
};
QMap<QString, Shown> shownItems(const Project& p)
{
    QMap<QString, Shown> out;
    const ProjectFormat& f = p.format();
    for (const Sequence& q : p.sequences()) {
        const Timeline& tl = q.id == p.currentSequence() ? p.timeline() : q.timeline;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (int i = 0; i < tl.tracks(k).size(); ++i)
                for (const Clip& c : tl.tracks(k)[i].clips)
                    out.insert(QString("%1/c%2").arg(q.id).arg(c.id), {q.id, clipJson(p, c, {k, i})});
        for (int i = 0; i < tl.subtitles.size(); ++i)
            for (const SubtitleCue& c : tl.subtitles[i].cues) {
                QJsonObject co{{"id", c.id}, {"track", QString("ST%1").arg(i + 1)}, {"start", c.start},
                               {"end", c.end}, {"start_tc", tc(c.start, f)}, {"end_tc", tc(c.end, f)},
                               {"text", c.text}};
                if (const QJsonObject style = subtitleStyleOverrideJson(c.style); !style.isEmpty()) co["style"] = style;
                out.insert(QString("%1/s%2").arg(q.id).arg(c.id), {q.id, co});
            }
    }
    return out;
}

// What an edit added, changed and removed (clips and subtitles); an item of another timeline than `shown` names it.
// Long lists only with the place of each item (a `format` change touches every clip; `info` has the rest).
// A changed item: where it is (id, track, start, end) and the values that changed - keyframes as their count per
// parameter, a value that went back to its default as null (accents or a transform on 20 clips answered with every
// keyframe of every clip, 30-40 KB)
QJsonObject changedJson(const QJsonObject& before, const QJsonObject& after)
{
    QJsonObject j{{"id", after["id"]}, {"track", after["track"]}, {"start", after["start"]}, {"end", after["end"]}};
    for (auto it = after.begin(); it != after.end(); ++it) {
        if (j.contains(it.key()) || before.value(it.key()) == it.value()) continue;
        if (it.key() != "keyframes" || !it.value().isObject()) {
            j[it.key()] = it.value();
            continue;
        }
        QJsonObject counts;
        const QJsonObject keys = it.value().toObject();
        for (auto k = keys.begin(); k != keys.end(); ++k) counts[k.key()] = k.value().toArray().size();
        j["keyframes"] = counts;
    }
    for (auto it = before.begin(); it != before.end(); ++it)
        if (!after.contains(it.key())) j[it.key()] = QJsonValue::Null;
    return j;
}

// An effect's parameters at their defaults left out of an edit's answer (an accent's flash added a grade with all 22
// neutral values; `info` still shows every value, `effects` with the id the defaults)
QJsonObject withoutDefaultParams(QJsonObject clip)
{
    if (!clip["effects"].isArray()) return clip;
    QJsonArray fx = clip["effects"].toArray();
    for (QJsonValueRef v : fx) {
        QJsonObject eo = v.toObject();
        const EffectDescriptor* d = EffectRegistry::find(eo["effect"].toString());
        if (!d || !eo["params"].isObject()) continue;
        QJsonObject params = eo["params"].toObject();
        for (const QString& key : params.keys()) {
            const EffectParam* p = EffectRegistry::findParam(*d, key);
            if (!p || !p->defaultValue.isValid()) continue;
            const QJsonValue def = p->defaultValue.typeId() == QMetaType::QColor
                                       ? QJsonValue(p->defaultValue.value<QColor>().name())
                                       : QJsonValue::fromVariant(p->defaultValue);
            const QJsonValue now = params[key];
            if (now == def || (now.isDouble() && def.isDouble() && qFuzzyCompare(1 + now.toDouble(), 1 + def.toDouble())))
                params.remove(key);
        }
        if (params.isEmpty()) eo.remove("params");
        else eo["params"] = params;
        v = eo;
    }
    clip["effects"] = fx;
    return clip;
}

QJsonObject changesJson(const QMap<QString, Shown>& before, const QMap<QString, Shown>& after, int shown)
{
    QVector<Shown> added, changed, removed;
    for (auto it = after.begin(); it != after.end(); ++it) {
        const auto old = before.find(it.key());
        if (old == before.end()) added << it.value();
        else if (old.value().json != it.value().json)
            changed << Shown{it.value().sequence, changedJson(old.value().json, it.value().json)};
    }
    for (auto it = before.begin(); it != before.end(); ++it)
        if (!after.contains(it.key()))
            removed << Shown{it.value().sequence, {{"id", it.value().json["id"]}, {"track", it.value().json["track"]}}};
    // A clip added with linked partners (a file with 5 sound streams: 6 clips) repeated the same media, times and
    // names in each: a partner after the first comes as its id, track and what differs, same_as = the first one's id
    QHash<QString, QJsonObject> firstOfLink;
    const auto partnerOf = [&firstOfLink](const Shown& s) -> QJsonObject {
        const QJsonValue link = s.json["link"];
        if (!link.isDouble()) return s.json;
        const QString key = QString("%1/%2").arg(s.sequence).arg(link.toInt());
        const auto first = firstOfLink.constFind(key);
        if (first == firstOfLink.constEnd()) {
            firstOfLink.insert(key, s.json);
            return s.json;
        }
        QJsonObject j{{"id", s.json["id"]}, {"track", s.json["track"]}, {"same_as", (*first)["id"]}};
        for (auto it = s.json.begin(); it != s.json.end(); ++it)
            if (!j.contains(it.key()) && first->value(it.key()) != it.value()) j[it.key()] = it.value();
        for (auto it = first->begin(); it != first->end(); ++it)
            if (!s.json.contains(it.key())) j[it.key()] = QJsonValue::Null;
        return j;
    };
    const auto list = [shown](const QVector<Shown>& items, const std::function<QJsonObject(const Shown&)>& shape) {
        QJsonArray out;
        const bool brief = items.size() > 40;
        for (const Shown& s : items) {
            QJsonObject j = withoutDefaultParams(shape(s));
            if (brief) j = QJsonObject{{"id", j["id"]}, {"track", j["track"]}, {"start", s.json["start"]}, {"end", s.json["end"]}};
            if (s.sequence != shown) j["timeline"] = s.sequence;
            out << j;
        }
        return out;
    };
    QJsonObject o;
    const auto asIs = [](const Shown& s) { return s.json; };
    if (!added.isEmpty()) o["added"] = list(added, partnerOf);
    if (!changed.isEmpty()) o["changed"] = list(changed, asIs);
    if (!removed.isEmpty()) o["removed"] = list(removed, asIs);
    return o;
}

// The start template of a new project: id or name, a template file or another project; empty = the user's default
StartTemplate startTemplate(const QString& given)
{
    const QString key = given.trimmed();
    if (key.isEmpty()) return StartTemplates::defaultTemplate();
    if (key.endsWith(".json", Qt::CaseInsensitive)
        || key.endsWith("." + QString(ProjectFile::Extension), Qt::CaseInsensitive)) {
        const QString path = absolute(key);
        if (!QFileInfo::exists(path)) fail("NOT_FOUND", "template file not found: " + path);
        QString error;
        const std::optional<StartTemplate> t = StartTemplates::load(path, &error);
        if (!t) fail("BAD_ARGUMENT", QString("template %1: %2").arg(path, error));
        return *t;
    }
    if (const std::optional<StartTemplate> t = StartTemplates::find(key)) return *t;
    QStringList ids;
    for (const StartTemplate& t : StartTemplates::all()) ids << t.id;
    fail("NOT_FOUND", QString("no start template '%1' (there are: %2; or a template file)").arg(key, ids.join(", ")));
}

// A start template as `templates` shows it: the project `new` makes from it, as `info` shows a project
QJsonObject templateJson(const StartTemplate& t, const QString& defaultId)
{
    Project p;
    p.load(StartTemplates::apply(t));
    QJsonObject o{{"id", t.id}, {"name", t.displayName()}, {"built_in", t.builtIn}};
    if (const QString d = t.displayDescription(); !d.isEmpty()) o["description"] = d;
    if (t.id == defaultId) o["default"] = true;
    if (!t.builtIn && !Sandbox::active()) o["file"] = t.path;
    QJsonObject format = formatJson(p.format());
    format["fixed_resolution"] = p.fixedResolution();
    format["fixed_frame_rate"] = p.fixedFrameRate();
    o["format"] = format;
    const QJsonObject tl = summarized(timelineJson(p));
    QJsonArray tracks;
    for (const QJsonValue& v : tl["tracks"].toArray()) {
        QJsonObject track = v.toObject();
        track.remove("clips");
        tracks << track;
    }
    o["tracks"] = tracks;
    if (tl.contains("subtitles")) {
        QJsonArray subtitles;
        for (const QJsonValue& v : tl["subtitles"].toArray()) {
            QJsonObject st = v.toObject();
            st.remove("cues");
            subtitles << st;
        }
        o["subtitles"] = subtitles;
    }
    o["master"] = tl["master"];
    if (p.importPresets()) o["import_presets"] = importPresetsJson(*p.importPresets());
    return o;
}

} // namespace

// ---------- Commands ----------

QJsonObject cmdNew(const QJsonObject& a, Context&)
{
    const QString path = absolute(a["project"].toString());
    if (!path.endsWith("." + QString(ProjectFile::Extension)))
        fail("BAD_ARGUMENT", QString("project file must end in .%1").arg(ProjectFile::Extension));
    const bool replaces = QFileInfo::exists(path);
    if (replaces && !a["overwrite"].toBool())
        fail("EXISTS", "project already exists (pass overwrite to replace it): " + path);
    // Not under the app's feet: it would keep its own state and save it over the new file
    const LiveHost* h = Live::host();
    if (replaces && ((h && QFileInfo(h->liveProjectPath()) == QFileInfo(path)) || (!h && Live::connectionFor(path))))
        fail("IN_USE", "the project is open in the schneidi app; close it there first: " + path);
    const StartTemplate t = startTemplate(a["template"].toString());
    ProjectData d = StartTemplates::apply(t);
    // What is not given comes from the first video file (frame rate, and the size unless width or height is given),
    // as the app offers for the first clip in an empty timeline: an AI once cut 60-fps gameplay in a 25-fps project.
    // A start template's fixed frame rate or resolution stays; no video (sound, stills only): the template's format
    QString formatFrom;
    const bool sizeGiven = a.contains("width") || a.contains("height");
    if ((!a.contains("fps") && !d.fixedFrameRate) || (!sizeGiven && !d.fixedResolution))
        for (const QJsonValue& v : a["media"].toArray()) {
            const ClipFormat cf = detectClipFormat(absolute(v.toString()));
            if (!cf.ok) continue;
            if (!a.contains("fps") && !d.fixedFrameRate && cf.suggested.num > 0) d.format.rate = cf.suggested;
            const int w = cf.width & ~1, h = cf.height & ~1;
            if (!sizeGiven && !d.fixedResolution && w >= 16 && h >= 16 && w <= 8192 && h <= 8192) {
                d.format.width = w;
                d.format.height = h;
            }
            formatFrom = absolute(v.toString());
            break;
        }
    d.format = parseFormat(a, d.format);
    Project p;
    p.load(d);
    for (const QJsonValue& v : a["media"].toArray()) {
        const MediaInfo info = Engine::probe(p.format(), v.toString());
        if (info.length <= 0 || (!info.hasVideo && !info.hasAudio)) fail("BAD_MEDIA", unreadableMessage(absolute(v.toString())));
        p.addMedia(info);
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    // Like every writing command under the write lock, also for a new file: two `new` (two direct/short applies)
    // to one free name take turns, and the later one sees the file the first one made instead of replacing it.
    // Replacing: the old state goes into the backups (`restore` brings it back)
    const std::unique_ptr<QLockFile> lock = ProjectFile::lock(path, ProjectFile::kCliLockWaitMs);
    if (!lock) fail("PROJECT_LOCKED", "the project is being saved by someone else (schneidi app?), try again: " + path);
    if (!replaces && QFileInfo::exists(path) && !a["overwrite"].toBool())
        fail("EXISTS", "project already exists (made meanwhile by another command?); pass overwrite to replace it: " + path);
    QString backup;
    if (QFileInfo::exists(path)) backup = ProjectFile::backup(path);
    QString error;
    if (!ProjectFile::save(p.data(), path, &error)) fail("SAVE_FAILED", error);
    QJsonObject o = projectJson(p, path);
    o["template"] = QJsonObject{{"id", t.id}, {"name", t.displayName()}};
    if (!formatFrom.isEmpty()) o["format_from"] = formatFrom; // the video whose frame rate/size the project took
    if (!backup.isEmpty()) o["backup"] = backup;
    QJsonArray notes;
    if (const QSize want = ExportCheck::verticalNot916(p.format()); want.isValid())
        notes << QString("%1x%2 is vertical but no 9:16: TikTok, Reels and Shorts add bars or crop; for them use %3x%4 "
                         "(1080x1920 is enough for most, 2160x3840 for \"4K vertical\")")
                     .arg(p.format().width)
                     .arg(p.format().height)
                     .arg(want.width())
                     .arg(want.height());
    // Not chosen: say which template it was (the user's default can be a game template with a muted Mix track)
    if (a["template"].toString().trimmed().isEmpty() && t.id != QLatin1String(StartTemplates::NeutralId)) {
        QStringList muted;
        for (int i = 0; i < p.timeline().audio.size(); ++i)
            if (p.timeline().audio[i].muted) {
                const QString n = p.timeline().audio[i].name.trimmed();
                muted << trackName({TrackKind::Audio, i}) + (n.isEmpty() ? QString() : " '" + n + "'");
            }
        QString note = QString("no template given: the user's default start template '%1' was used "
                           "(template:\"neutral\" for plain tracks, see `templates`)")
                           .arg(t.displayName());
        if (!muted.isEmpty())
            note += QString("; it has muted track(s) %1 (a file with a single audio stream goes onto an unmuted one)")
                        .arg(muted.join(", "));
        notes << note;
    }
    if (!notes.isEmpty()) o["notes"] = notes;
    return o;
}

QJsonObject cmdStartTemplates(const QJsonObject& a, Context&)
{
    const QString def = StartTemplates::defaultTemplate().id;
    if (!a["template"].toString().trimmed().isEmpty()) return templateJson(startTemplate(a["template"].toString()), def);
    QJsonArray list;
    for (const StartTemplate& t : StartTemplates::all()) list << templateJson(t, def);
    return {{"default", def}, {"templates", list}};
}

QJsonObject cmdInfo(const QJsonObject& a, Context&)
{
    Session s(a["project"].toString());
    s.selectTimeline(a["timeline"]);
    QJsonObject o = projectJson(s.project, s.path);
    if (s.live) o["app"] = s.app; // open in the app: what the user sees there
    QJsonArray notes = s.notes; // the file did not open as written
    if (const QString silent = silentMixNote(s.project.timeline()); !silent.isEmpty()) notes << silent;
    // The user's rules for this project (core/AiMemory.h); in a work folder no one can say whose they are
    if (const QString rules = s.project.aiRules(); !rules.isEmpty() && !Sandbox::active()) {
        if (const QString ok = AiMemory::projectRules(rules); !ok.isEmpty()) o["project_rules"] = ok;
        else notes << "this project brings rules for AIs the user has not accepted: they are not shown; the user can "
                      "look at them in the app (Workspace > Rules and Notes for the AI)";
    }
    if (!notes.isEmpty()) o["notes"] = notes;
    // Color page stills: id, label and the clip their grade came from (`frames` still:id shows one)
    if (!s.project.stills().isEmpty()) {
        QJsonArray stills;
        for (const GradeStill& st : s.project.stills())
            stills << QJsonObject{{"id", st.id}, {"label", st.label}, {"from_clip", st.grade.id}};
        o["stills"] = stills;
    }
    // Watch folders: how many, and the revision of the newest file they brought in (`watch` since)
    if (!s.project.watchFolders().isEmpty() || s.project.watchRevision() > 0)
        o["watch"] = QJsonObject{{"folders", int(s.project.watchFolders().size())}, {"revision", s.project.watchRevision()}};
    if (a["summary"].toBool()) {
        o["timeline"] = summarized(o["timeline"].toObject());
        o["media"] = o["media"].toArray().size();
    }
    return o;
}

QJsonObject cmdImport(const QJsonObject& a, Context&)
{
    Session s(a["project"].toString(), Session::Access::Write);
    if (!a.contains("files") && !a.contains("timeline_file")) fail("BAD_ARGUMENT", "give 'files' (media) or 'timeline_file'");
    QString firstVideo;
    for (const QJsonValue& v : a["files"].toArray()) {
        const bool known = s.project.mediaInfo(absolute(v.toString()));
        const MediaInfo& m = s.media(v.toString());
        if (!known && firstVideo.isEmpty() && m.hasVideo && !m.isImage) firstVideo = m.path;
    }
    const QJsonObject imported = a.contains("timeline_file") ? importTimeline(s, a) : QJsonObject();
    const QString backup = s.save();
    QJsonObject o = projectJson(s.project, s.path);
    o.remove("timeline");
    for (auto it = imported.begin(); it != imported.end(); ++it) o[it.key()] = it.value();
    if (!backup.isEmpty()) o["backup"] = backup;
    if (const QString note = frameRateNote(s.project, firstVideo); !note.isEmpty()) o["notes"] = QJsonArray{note};
    if (s.live) o["live"] = true;
    return o;
}

QString frameRateNote(const Project& p, const QString& video)
{
    // Material in another frame rate than the project, which can only change while every timeline is empty (an AI
    // once cut 60-fps gameplay in a 25-fps project). The first new video only: detecting runs ffprobe.
    if (video.isEmpty() || p.fixedFrameRate()) return {}; // fixed: the user's choice (start template)
    bool empty = TimelineOps::endFrame(p.timeline()) == 0;
    for (const Sequence& q : p.sequences())
        if (q.id != p.currentSequence()) empty = empty && TimelineOps::endFrame(q.timeline) == 0;
    if (!empty) return {};
    const ClipFormat cf = detectClipFormat(video);
    const double project = p.format().rate.fps();
    if (!cf.ok || std::abs(cf.rate.fps() - project) <= 0.01) return {};
    return QString("%1 has %2 fps%3, the project %4 fps: while the timeline is empty, the edit op `format` with fps %5 "
                   "matches the material (later it cannot change)")
        .arg(QFileInfo(video).fileName())
        .arg(std::round(cf.rate.fps() * 1000) / 1000)
        .arg(cf.variable ? " (variable frame rate)" : "")
        .arg(std::round(project * 1000) / 1000)
        .arg(std::round(cf.suggested.fps() * 1000) / 1000);
}

// A new plan id: p1, p2 … per folder, never given twice (a counter file; an old id never names a newer plan). The
// plan's file is created here exclusively (QFile::NewOnly), so two processes planning at the same moment cannot get
// the same id: the one that loses the race takes the next number
QString newPlanId(const QString& dir) { return newPlanId(dir, "p"); }

QString newPlanId(const QString& dir, const QString& prefix)
{
    // Plans keep their old counter file; other kinds count on their own ("next-d")
    QFile counter(QDir(dir).filePath(prefix == QLatin1String("p") ? QString("next") : "next-" + prefix));
    int next = 1;
    if (counter.open(QIODevice::ReadOnly)) next = std::max(1, counter.readAll().trimmed().toInt());
    counter.close();
    for (int tries = 0;; ++next, ++tries) {
        QFile plan(QDir(dir).filePath(QString("%1%2.json").arg(prefix).arg(next)));
        if (plan.open(QIODevice::WriteOnly | QIODevice::NewOnly)) break;
        if (!plan.exists() || tries > 100000) fail("SAVE_FAILED", "cannot write a plan into " + dir);
    }
    if (counter.open(QIODevice::WriteOnly | QIODevice::Truncate)) counter.write(QByteArray::number(next + 1));
    return QString("%1%2").arg(prefix).arg(next);
}

// Plans of a project live beside its backups (AppDataLocation, portable); a project in the app never saved has
// one folder for all of them (the project state in each plan tells them apart)
QString planDir(const QString& projectPath)
{
    if (projectPath.isEmpty()) return QDir(ProjectFile::backupDir({})).filePath("unsaved-plans");
    return QDir(ProjectFile::backupDir(projectPath)).filePath("plans");
}

namespace {

// ---------- Plans (edit plan:true, then plan_id + run or discard) ----------

constexpr int kPlanHours = 24; // a plan nobody ran or discarded is gone after this


// The project a plan is made on, as a fingerprint: a plan runs only on exactly that state. Not part of it: what does
// not change what the ops do (playhead, render queue, which timeline is open - the plan names its timeline, where
// the project file is).
// Inside the app the app's own project (a planning session there edits a copy of it).
QByteArray planBase(const Session& s, const QString& path)
{
    ProjectData d = Live::host() ? Live::host()->liveProject()->data() : s.project.data();
    d.playhead = 0;
    d.views.clear();     // UI state carried from the file (Project::data), as the playhead
    d.missingAt.clear(); // where missing files were expected when read: no part of the edit
    d.renderQueue.clear();
    d.currentSequence = -1; // every timeline in "sequences"
    d.timeline = emptyTimeline();
    d.direction = {}; // the Direct page's last session: UI state, an open plan stays valid
    d.automationWriteMode = AutoWriteMode::Touch; // Studio write mode preference: UI state, no part of the edit
    // Not the path either: a plan made while the project was never saved runs once it is saved under a name
    // (media paths are absolute in the file; relative ones against a fixed folder)
    Q_UNUSED(path);
    return QCryptographicHash::hash(ProjectFile::toJson(d, QDir::rootPath() + "plan.schneidi"), QCryptographicHash::Sha256).toHex();
}

// Removes plans older than kPlanHours; returns the ids of those left
QStringList prunePlans(const QString& dir)
{
    QStringList ids;
    const QDateTime limit = QDateTime::currentDateTimeUtc().addSecs(-kPlanHours * 3600);
    for (const QFileInfo& fi : QDir(dir).entryInfoList({"p*.json"}, QDir::Files, QDir::Name)) {
        if (fi.lastModified().toUTC() < limit) QFile::remove(fi.absoluteFilePath());
        else ids << fi.completeBaseName();
    }
    std::sort(ids.begin(), ids.end(), [](const QString& x, const QString& y) { return x.mid(1).toInt() < y.mid(1).toInt(); });
    return ids;
}

// The clip ids an op names: clip, clips, and {clip:id} inside it (a relative time)
QVector<int> clipRefs(const QJsonValue& v, const QString& key = {})
{
    QVector<int> out;
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) out += clipRefs(it.value(), it.key());
    } else if (v.isArray()) {
        for (const QJsonValue& x : v.toArray()) out += clipRefs(x, key);
    } else if (v.isDouble() && (key == "clip" || key == "clips")) {
        out << v.toInt();
    }
    return out;
}

// One line for a step: what it changes in numbers ("keep: 2 added, 1 changed")
QString stepSummary(const QString& op, const QJsonObject& changes)
{
    QStringList parts;
    if (const int n = changes["added"].toArray().size()) parts << QString("%1 added").arg(n);
    if (const int n = changes["changed"].toArray().size()) parts << QString("%1 changed").arg(n);
    if (const int n = changes["removed"].toArray().size()) parts << QString("%1 removed").arg(n);
    return op + ": " + (parts.isEmpty() ? QString("no clip or subtitle changes") : parts.join(", "));
}

// A project part without what `changes` lists already (clips, subtitle cues)
QJsonValue withoutClips(const QJsonValue& v)
{
    if (v.isArray()) {
        QJsonArray out;
        for (const QJsonValue& x : v.toArray()) out << withoutClips(x);
        return out;
    }
    if (!v.isObject()) return v;
    QJsonObject out;
    const QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it)
        if (it.key() != "clips" && it.key() != "cues") out[it.key()] = withoutClips(it.value());
    return out;
}

// The project as saved without what is no edit (playhead, id counters, which timeline is open): two of these differ
// when an op changed something
QJsonObject projectState(const Session& s)
{
    QJsonObject o = QJsonDocument::fromJson(ProjectFile::toJson(s.project.data(), s.path)).object();
    for (const char* k : {"app", "version", "playhead", "lastClipId", "lastLinkId", "currentSequence"}) o.remove(k);
    return o;
}

// What else than clips and subtitles changed between two projectState()s, in words ("master", "tracks", …): an edit
// of the mixer answered changes:{} although it was applied (08-#4)
QJsonArray otherChanges(const QJsonObject& before, const QJsonObject& after)
{
    QStringList out;
    const auto add = [&](const QString& what) {
        if (!out.contains(what)) out << what;
    };
    const QJsonObject tb = before["timeline"].toObject(), ta = after["timeline"].toObject();
    QStringList keys = tb.keys() + ta.keys();
    keys.removeDuplicates();
    for (const QString& k : keys) {
        if (withoutClips(tb.value(k)) == withoutClips(ta.value(k))) continue;
        if (k.startsWith("master")) add("master");
        else if (k == "video" || k == "audio" || k == "subtitles") add("tracks");
        else if (k == "markers") add("markers");
        else if (k == "markIn" || k == "markOut") add("in/out marks");
        else add(k);
    }
    for (auto it = after.begin(); it != after.end(); ++it) {
        if (it.key() == "timeline" || withoutClips(before.value(it.key())) == withoutClips(it.value())) continue;
        if (it.key() == "media" || it.key() == "bins") add("media pool");
        else if (it.key() == "format" || it.key() == "fps") add("format");
        else if (it.key() == "sequences") add("timelines");
        else add(it.key());
    }
    for (auto it = before.begin(); it != before.end(); ++it)
        if (!after.contains(it.key())) add(it.key());
    std::sort(out.begin(), out.end());
    return QJsonArray::fromStringList(out);
}

// Applies `ops` in order (all or nothing) and answers like `edit`. steps (plan): what each op would change.
// numbers: the plan's step numbers of the ops (errors name them), empty = op indexes.
QJsonObject applyEdit(Session& s, const QJsonArray& ops, const QJsonObject& a, bool dry, QJsonArray* steps = nullptr,
                      const QVector<int>& numbers = {})
{
    s.dryRun = dry;
    if (!dry) trustCustomCode(s, a);
    std::optional<Project::MagnetHold> magnetHold;
    if (const Live::AppCopy* copy = Live::appCopy(); copy && copy->holdMagnet) magnetHold.emplace(&s.project);
    const QMap<QString, Shown> before = shownItems(s.project);
    const QJsonObject stateBefore = projectState(s);
    QJsonObject stateLast = stateBefore;
    // The "changed nothing" check serializes the project after each op: for the short edits a client writes, not for
    // the long generated ones (direct apply, fill) on a big project
    const bool noteUnchanged = ops.size() <= 40;
    QMap<QString, Shown> last = before;
    for (int i = 0; i < ops.size(); ++i) {
        try {
            if (!ops[i].isObject()) fail("BAD_ARGUMENT", "operation is not an object");
            s.opIndex = i;
            const qsizetype notes = s.notes.size();
            applyOp(s, ops[i].toObject());
            s.opIndex = -1;
            // An op that changed nothing says so (12-B8: split at 0, move before the start, delete_range past the
            // end answered ok with empty changes); the ops that know why have said it already in a note
            // Not for opening a timeline or the hidden ops (`_…`): those change nothing that is saved, on purpose
            const QString name = ops[i]["op"].toString();
            if (noteUnchanged && name != QLatin1String("timeline") && !name.startsWith('_')) {
                const QJsonObject now = projectState(s);
                if (now == stateLast && s.notes.size() == notes)
                    s.notes << (steps ? QString("step %1 (%2): changed nothing").arg(i + 1) // as plan.steps n
                                      : QString("op %1 (%2): changed nothing").arg(i)).arg(name);
                stateLast = now;
            }
        } catch (const Error& e) {
            if (!numbers.isEmpty())
                throw Error{e.code, QString("step %1 (%2): %3").arg(numbers.value(i)).arg(ops[i]["op"].toString(), e.message)};
            if (steps) // making a plan: the step numbers its answer gives (n, from 1)
                throw Error{e.code, QString("step %1 (%2): %3").arg(i + 1).arg(ops[i]["op"].toString(), e.message)};
            throw Error{e.code, QString("op %1 (%2): %3").arg(i).arg(ops[i]["op"].toString(), e.message)};
        }
        if (steps) {
            const QMap<QString, Shown> now = shownItems(s.project);
            const QJsonObject op = ops[i].toObject();
            QJsonObject changes = changesJson(last, now, s.project.currentSequence());
            if (!a["full"].toBool()) changes = shortParams(changes).toObject();
            QJsonObject step{{"n", i + 1}, {"op", op}, {"summary", stepSummary(op["op"].toString(), changes)},
                             {"changes", changes}};
            if (const QString why = op["why"].toString().trimmed(); !why.isEmpty()) step["why"] = why;
            *steps << step;
            last = now;
        }
    }
    keepBeats(s.project); // the music may have come after the code clip, its analysis after both
    // The timeline edited last (save() may switch back to the one the app opens): what changed and a summary; the
    // whole timeline only on request (an AI reads every answer: it was up to 56 KB per edit)
    const QJsonObject tl = timelineJson(s.project);
    QJsonObject o{{"project", s.path}, {"ops", ops.size()}, {"saved", !dry && !s.live},
                  {"timeline", a["full"].toBool() ? tl : summarized(tl)},
                  {"changes", changesJson(before, shownItems(s.project), s.project.currentSequence())}};
    if (!a["full"].toBool()) o["changes"] = shortParams(o["changes"]);
    if (const QJsonArray other = otherChanges(stateBefore, stateLast); !other.isEmpty()) {
        QJsonObject changes = o["changes"].toObject();
        changes["other"] = other; // what else changed: master, tracks, markers, media pool, format, timelines
        o["changes"] = changes;
    }
    if (s.live) o["live"] = true; // changed in the app (one undo step there), the user saves
    if (!s.notes.isEmpty()) o["notes"] = s.notes;
    if (!s.why.isEmpty()) { // the reasons the ops were given, by op index (a plan: by step number n)
        QJsonArray why = s.why;
        if (steps)
            for (QJsonValueRef v : why) {
                QJsonObject w = v.toObject();
                if (w.contains("index")) w["step"] = w.take("index").toInt() + 1;
                v = w;
            }
        o["why"] = why;
    }
    if (s.project.sequences().size() > 1) o["timelines"] = timelinesJson(s.project, s.multicamSync);
    if (!dry) {
        const QString backup = s.save();
        if (!backup.isEmpty()) o["backup"] = backup;
    }
    return o;
}

// edit plan_id + run|discard: runs the chosen steps of a plan as one edit (one undo step in the app) or drops it
QJsonObject runPlan(const QJsonObject& a)
{
    const QString id = a["plan_id"].toString().trimmed().toLower();
    const bool discard = a["discard"].toBool();
    if (a.contains("ops") || a["plan"].toBool())
        fail("BAD_ARGUMENT", "plan_id runs the plan's own ops: give run (step numbers or \"all\") or discard:true, "
                             "no 'ops' or 'plan'");
    if (!discard && !a.contains("run"))
        fail("BAD_ARGUMENT", "plan_id needs run:[step numbers] (or \"all\") or discard:true");
    if (discard && a.contains("run")) fail("BAD_ARGUMENT", "run or discard, not both");
    // dry_run: what running the steps would change, nothing saved, the plan stays (a test run changed the project)
    const bool dry = a["dry_run"].toBool();
    Session s(a["project"].toString(), discard || dry ? Session::Access::Read : Session::Access::Write);
    QString dir = planDir(s.path);
    QStringList ids = prunePlans(dir);
    static const QRegularExpression valid("^p[1-9][0-9]{0,8}$");
    // Made before the project was first saved: in the folder of unsaved projects (its base tells whether it fits)
    if (!s.path.isEmpty() && valid.match(id).hasMatch() && !QFileInfo::exists(QDir(dir).filePath(id + ".json"))
        && QFileInfo::exists(QDir(planDir({})).filePath(id + ".json"))) {
        dir = planDir({});
        ids = prunePlans(dir);
    }
    const QString file = QDir(dir).filePath(id + ".json");
    QFile f(file);
    if (!valid.match(id).hasMatch() || !f.open(QIODevice::ReadOnly))
        fail("NOT_FOUND", QString("no plan '%1' for this project (%2; a plan is gone once it was run or discarded, "
                                  "and after %3 h)")
                              .arg(a["plan_id"].toString(), ids.isEmpty() ? QString("it has none")
                                                                          : "it has: " + ids.join(", "))
                              .arg(kPlanHours));
    const QJsonObject plan = QJsonDocument::fromJson(f.readAll()).object();
    f.close();
    if (discard) {
        QFile::remove(file);
        return {{"project", s.path}, {"plan", QJsonObject{{"id", id}, {"discarded", true}}}};
    }
    if (planBase(s, s.path) != plan["base"].toString().toLatin1())
        fail("PLAN_STALE", QString("the project changed since plan %1 was made (an edit, the user's own changes or an "
                                   "undo); nothing was run - look at `info` and plan again (edit with plan:true)")
                               .arg(id));
    const QJsonArray all = plan["ops"].toArray();
    QVector<int> chosen;
    const QJsonValue run = a["run"];
    const bool everything = (run.isString() && run.toString().trimmed().toLower() == "all")
                            || (run.isArray() && run.toArray().size() == 1 && run.toArray()[0].toString().toLower() == "all");
    if (everything)
        for (int n = 1; n <= all.size(); ++n) chosen << n;
    else
        for (const QJsonValue& v : run.toArray()) {
            bool ok = v.isDouble();
            const int n = ok ? v.toInt() : v.toString().trimmed().toInt(&ok);
            if (!ok || n < 1 || n > all.size())
                fail("BAD_ARGUMENT", QString("plan %1 has steps 1 to %2, not '%3'").arg(id).arg(all.size()).arg(v.toVariant().toString()));
            if (!chosen.contains(n)) chosen << n;
        }
    if (chosen.isEmpty()) fail("BAD_ARGUMENT", "run: no step chosen (step numbers like [1,2,4] or \"all\")");
    std::sort(chosen.begin(), chosen.end()); // always in the plan's order
    QJsonArray ops;
    for (int n : chosen) ops << all[n - 1];
    // A step that works on a clip a step left out makes: the clip does not exist then, or (ids are handed out in
    // order) another one has its id - refused instead of changing the wrong clip
    const QJsonArray adds = plan["adds"].toArray();
    QHash<int, int> madeBy; // clip id -> the step that adds it
    for (int n = 1; n <= adds.size(); ++n)
        for (const QJsonValue& v : adds[n - 1].toArray()) madeBy.insert(v.toInt(), n);
    for (int k = 0; k < chosen.size(); ++k)
        for (int id : clipRefs(all[chosen[k] - 1].toObject())) {
            const int by = madeBy.value(id);
            if (by && !chosen.contains(by))
                fail("BAD_ARGUMENT", QString("step %1 works on clip %2 that step %3 makes: run step %3 too (or not %1)")
                                         .arg(chosen[k])
                                         .arg(id)
                                         .arg(by));
            // Keeping the creating step alone is insufficient: skipping an earlier creator
            // changes the ids allocated by it. Refuse this ambiguous partial plan instead of
            // silently applying the later operation to a different clip. Replanning just the
            // selected operations gives them a fresh, consistent set of ids.
            for (int earlier = 1; earlier < by; ++earlier)
                if (!chosen.contains(earlier) && !adds[earlier - 1].toArray().isEmpty())
                    fail("BAD_ARGUMENT", QString("step %1 works on clip %2 created by step %3, but skipping step %4 "
                                                 "can change its id: include step %4 or make a new plan for the selected steps")
                                             .arg(chosen[k]).arg(id).arg(by).arg(earlier));
        }
    if (const int seq = plan["timeline"].toInt(); s.project.sequence(seq)) s.selectTimeline(seq);
    QJsonObject o = applyEdit(s, ops, a, dry, nullptr, chosen);
    if (dry) {
        o["plan"] = QJsonObject{{"id", id}, {"dry_run", true}, {"would_run", QJsonArray::fromVariantList([&] {
                                     QVariantList l;
                                     for (int n : chosen) l << n;
                                     return l;
                                 }())}};
        return o;
    }
    QFile::remove(file); // done: the project is another one now
    if (o.contains("why")) { // by the plan's step numbers, not by the index among the steps run
        QJsonArray why;
        for (const QJsonValue& v : o["why"].toArray()) {
            QJsonObject w = v.toObject();
            if (w.contains("index")) w["step"] = chosen.value(w.take("index").toInt());
            why << w;
        }
        o["why"] = why;
    }
    QJsonArray ran, skipped;
    for (int n = 1; n <= all.size(); ++n) (chosen.contains(n) ? ran : skipped) << n;
    QJsonObject done{{"id", id}, {"ran", ran}};
    if (!skipped.isEmpty()) done["skipped"] = skipped;
    o["plan"] = done;
    return o;
}

} // namespace

QJsonArray opsAtPlayhead(const QJsonValue& given, int playhead)
{
    QJsonArray ops = given.isObject() ? QJsonArray{given} : given.toArray();
    for (int i = 0; i < ops.size(); ++i) {
        QJsonObject op = ops[i].toObject();
        const QString name = op.value("op").toString();
        unwrapOpKeys(op); // (an `at` inside 'params' is a place too)
        if ((name != "speak" && name != "storyboard" && name != "voiceover")
            || !(op.value("at").isUndefined() || op.value("at").isNull()))
            continue;
        op["at"] = playhead;
        ops[i] = op;
    }
    return ops;
}

QJsonObject cmdEdit(const QJsonObject& a, Context& ctx)
{
    if (a.contains("plan_id")) return runPlan(a);
    if (a.contains("run") || a.contains("discard"))
        fail("BAD_ARGUMENT", "run/discard belong to a plan: give plan_id (from the answer of edit with plan:true)");
    const bool plan = a["plan"].toBool();
    const bool dry = a["dry_run"].toBool() || plan;
    Session s(a["project"].toString(), dry ? Session::Access::Read : Session::Access::Write);
    s.ctx = &ctx;
    const QByteArray base = plan ? planBase(s, s.path) : QByteArray();
    s.selectTimeline(a["timeline"]);
    const int sequence = s.project.currentSequence();
    QJsonValue opsValue = a["ops"];
    if (opsValue.isObject()) opsValue = QJsonArray{opsValue};
    QJsonArray ops = opsValue.toArray();
    // What came, with an example: small models (Qwen 4B, 26.11.) sent edit without ops or with an empty list 8 times
    // and never learned from "must be a non-empty list"
    if (ops.isEmpty()) {
        static const QString example = R"(, e.g. ops:[{"op":"move","clips":[3],"to":"2s"}] (`help` with command edit and op all lists the ops))";
        const QString came = opsValue.isUndefined() || opsValue.isNull() ? QString("missing 'ops'")
                             : opsValue.isArray()                         ? QString("'ops' is an empty list")
                                                                          : QString("'ops' is %1, not a list")
                                                                                .arg(QString::fromUtf8(QJsonDocument(QJsonArray{opsValue})
                                                                                                           .toJson(QJsonDocument::Compact))
                                                                                         .mid(1)
                                                                                         .chopped(1)
                                                                                         .left(60));
        fail("BAD_ARGUMENT", came + ": edit needs a non-empty list of operations" + example);
    }
    // A plan keeps where the app's playhead is now: `speak`, `voiceover`, `storyboard` without `at` land there, not where the
    // playhead is when the user runs the plan (the playhead is not part of the plan's base)
    if (plan && s.app.contains("playhead")) ops = opsAtPlayhead(ops, s.app.value("playhead").toInt(0));
    QJsonArray steps;
    QJsonObject o = applyEdit(s, ops, a, dry, plan ? &steps : nullptr);
    if (!plan) return o;
    // A plan: nothing changed; the ops (as given, with their reasons) wait for the user's choice
    const QString dir = planDir(s.path);
    if (!QDir().mkpath(dir)) fail("SAVE_FAILED", "cannot write the plan into " + dir);
    prunePlans(dir);
    const QString id = newPlanId(dir);
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QJsonArray adds; // per step: the ids of the clips it adds (runPlan: a step on a clip of a step left out)
    for (const QJsonValue& st : steps) {
        QJsonArray ids;
        for (const QJsonValue& c : st["changes"]["added"].toArray())
            if (c["id"].isDouble()) ids << c["id"];
        adds << ids;
    }
    const QJsonObject stored{{"id", id},         {"created", now.toString(Qt::ISODate)}, {"project", s.path},
                             {"timeline", sequence}, {"base", QString::fromLatin1(base)},  {"ops", ops},
                             {"adds", adds}};
    QSaveFile f(QDir(dir).filePath(id + ".json")); // complete or not at all (a cut-off plan was read as broken later)
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(stored).toJson(QJsonDocument::Compact)) < 0 || !f.commit())
        fail("SAVE_FAILED", "cannot write the plan " + f.fileName());
    int added = 0, changed = 0, removed = 0;
    const QJsonObject total = o["changes"].toObject();
    added = total["added"].toArray().size();
    changed = total["changed"].toArray().size();
    removed = total["removed"].toArray().size();
    o["saved"] = false;
    o["plan"] = QJsonObject{
        {"id", id},
        {"steps", steps},
        {"summary", QString("%1 step(s): %2 added, %3 changed, %4 removed").arg(ops.size()).arg(added).arg(changed).arg(removed)},
        {"expires", now.addSecs(kPlanHours * 3600).toString(Qt::ISODate)},
        {"next", QString("nothing changed yet: run the steps with edit {plan_id:'%1', run:[1,2,…] or \"all\"} (one "
                         "edit, one undo step in the app), or edit {plan_id:'%1', discard:true}; the plan is void "
                         "once the project changes").arg(id)}};
    return o;
}

// Project file of `project` ("@app" or a file open in the app = the file the app saved it to); throws if the
// project in the app was never saved
QString projectFileOf(const QString& project)
{
    QString path = absolute(project);
    bool live = false;
    if (LiveHost* h = Live::host()) {
        path = h->liveProjectPath();
        live = true;
    } else if (Live::Connection* c = Live::connectionFor(path)) {
        path = Live::projectPath(c);
        live = true;
    }
    if (live && path.isEmpty())
        fail("NOT_SAVED", "the project in the schneidi app was never saved, so it has no backups yet");
    if (!QFileInfo::exists(path)) fail("NOT_FOUND", "project not found: " + path);
    return path;
}

// Backup copy by number from `backups` (1 = newest) or file
QString backupFile(const QString& path, const QJsonObject& a)
{
    const QStringList files = ProjectFile::backups(path);
    const QString which = a.contains("backup") ? a["backup"].toVariant().toString() : QString("1");
    bool isIndex = false;
    const int index = which.toInt(&isIndex);
    if (isIndex) {
        if (index < 1 || index > files.size())
            fail("NOT_FOUND", QString("no backup %1 (there are %2, see `backups`)").arg(index).arg(files.size()));
        return files[index - 1];
    }
    if (files.contains(which)) return which; // a file from `backups` (outside a server's work folder)
    const QString source = absolute(which);
    if (!QFileInfo::exists(source)) fail("NOT_FOUND", "backup not found: " + source);
    return source;
}

QJsonObject cmdBackups(const QJsonObject& a, Context&)
{
    const QString path = projectFileOf(a["project"].toString());
    QJsonArray list;
    const QStringList files = ProjectFile::backups(path);
    for (int i = 0; i < files.size(); ++i) {
        QJsonObject o{{"index", i + 1}, {"file", files[i]},
                      {"saved", QFileInfo(files[i]).lastModified().toString(Qt::ISODate)}};
        ProjectData d;
        if (ProjectFile::load(files[i], &d, nullptr)) {
            // Every timeline (it counted only the opened one: 0 clips right after `direct` made a new one)
            Project p;
            p.load(d);
            int clips = 0, longest = 0;
            QJsonArray timelines;
            for (const Sequence& q : p.sequences()) {
                int n = 0;
                for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
                    for (const Track& t : q.timeline.tracks(k)) n += t.clips.size();
                const int end = TimelineOps::endFrame(q.timeline);
                clips += n;
                longest = std::max(longest, end);
                QJsonObject to{{"name", q.name}, {"clips", n}, {"length_tc", tc(end, d.format)}};
                if (q.id == p.currentSequence()) to["open"] = true;
                timelines << to;
            }
            o["clips"] = clips;               // all timelines
            o["length_tc"] = tc(longest, d.format); // the longest one
            if (timelines.size() > 1) o["timelines"] = timelines;
        } else {
            o["unreadable"] = true;
        }
        list << o;
    }
    return {{"project", path}, {"backups", list}};
}

QJsonObject cmdRestore(const QJsonObject& a, Context&)
{
    // In the app: the backup replaces its timelines as one undo step, nothing is saved
    if (LiveHost* h = Live::host()) {
        const QString path = projectFileOf(a["project"].toString());
        const QString source = backupFile(path, a);
        ProjectData d;
        QString error;
        if (!ProjectFile::load(source, &d, &error)) fail("BAD_PROJECT", error);
        Project* p = h->liveProject();
        if (!(d.format == p->format()))
            fail("FORMAT_DIFFERS", "the backup has another project format (resolution/frame rate); close the project "
                                   "in the app and restore the file");
        Project restored;
        restored.load(d);
        for (const MediaInfo& m : restored.media()) p->addMedia(m);
        p->closeMerge();
        p->editSequences(T("KI: %1").arg("restore"), [&](QVector<Sequence>& seqs, int& current) {
            seqs = restored.sequences();
            current = restored.currentSequence();
        });
        p->closeMerge();
        QJsonObject o{{"project", path}, {"restored", source}, {"live", true}, {"timeline", timelineJson(*p)}};
        if (p->sequences().size() > 1) o["timelines"] = timelinesJson(*p); // the open one is only one of them
        return o;
    }
    const QString path = absolute(a["project"].toString());
    if (Live::isAppProject(path)) fail("NO_APP", "the schneidi app is not running");
    if (!QFileInfo::exists(path)) fail("NOT_FOUND", "project not found: " + path);
    const auto lock = ProjectFile::lock(path, ProjectFile::kCliLockWaitMs);
    if (!lock) fail("PROJECT_LOCKED", "the project is being saved by someone else (schneidi app?), try again: " + path);
    // Pick the copy before the current state goes into the backups (that shifts the numbers)
    const QString source = backupFile(path, a);
    ProjectData d;
    QString error;
    if (!ProjectFile::load(source, &d, &error)) fail("BAD_PROJECT", error);
    Sandbox::checkProject(d); // a work folder's rules as for any project saved there
    // Saved again (not copied): media paths relative to the project file stay right
    const QString backup = ProjectFile::backup(path);
    if (!ProjectFile::save(d, path, &error)) fail("SAVE_FAILED", error);
    Project p;
    p.load(d);
    QJsonObject o{{"project", path}, {"restored", source}, {"timeline", timelineJson(p)}};
    if (p.sequences().size() > 1) o["timelines"] = timelinesJson(p); // the open one is only one of them
    if (!backup.isEmpty()) o["backup"] = backup;
    return o;
}

namespace {

// File extensions a render format can write: of the usual ones for its kind, those whose container takes its codecs
// (the format's own first)
QStringList fittingExtensions(const RenderFormatInfo& f)
{
    static const QStringList video{"mp4", "mov", "mkv", "webm"};
    static const QStringList audio{"m4a", "mp3", "opus", "ogg", "wav", "aiff", "aif", "flac", "mka"};
    QStringList out{f.extension};
    for (const QString& ext : f.kind == RenderKind::Audio ? audio : video)
        if (!out.contains(ext)
            && ExportWriter::containerSurelyTakes("x." + ext, f.videoCodec, f.audioCodec, f.kind == RenderKind::Audio))
            out << ext;
    return out;
}

// The output file's extension must fit the format (the format decides the codecs, the extension the container):
// "out.webm" with the default h264 or "out.mp4" with wav would fail late or write an odd file
void checkExtension(const QString& out, const QString& formatId)
{
    if (formatId == "srt" || formatId == "vtt") { // subtitles only: the extension decides SRT or WebVTT
        if (QFileInfo(out).suffix().compare(formatId, Qt::CaseInsensitive) != 0)
            fail("BAD_ARGUMENT", QString("'.%1' does not fit format %2: use .%2").arg(QFileInfo(out).suffix(), formatId));
        return;
    }
    const RenderFormatInfo& f = renderFormat(formatId);
    if (f.kind != RenderKind::Video && f.kind != RenderKind::Audio) return; // GIF, image sequences: named by the format
    const QString ext = QFileInfo(out).suffix().toLower();
    const QStringList fits = fittingExtensions(f);
    // The common ones, or any other whose container surely takes the codecs (.m4v, .avi, .mxf, .aac …); for video
    // also one that does not refuse them (MPEG-TS takes H.264 without saying so). Sound stays strict: ogg/flac/opus
    // say nothing and refuse AAC at the header
    const bool sound = f.kind == RenderKind::Audio; // a sound format into .mp4/.mov: an odd file, refused
    if (fits.contains(ext) || ExportWriter::containerSurelyTakes(out, f.videoCodec, f.audioCodec, sound)) return;
    if (f.kind == RenderKind::Video && ExportWriter::containerTakes(out, {}, f.videoCodec, f.audioCodec)) return;
    QStringList formats; // formats that write this extension themselves (not the experimental s264: no nudge to it)
    for (const RenderFormatInfo& i : renderFormats())
        if (ext == QLatin1String(i.extension) && !ExportWriter::isOwnH264(i.videoCodec)
            && HardwareEncoders::formatAvailable(i.id))
            formats << i.id;
    QString message = QString("'.%1' does not fit format %2: use .%3").arg(ext, formatId, fits.join(", ."));
    if (!formats.isEmpty()) message += QString(" - or format %1 for .%2").arg(formats.join(" / "), ext);
    fail("BAD_ARGUMENT", message);
}

} // namespace

namespace {

// What to do about a finished file that is too loud (FinishedSound::tooLoud): ops for `edit` as they stand.
// timeline = the `timeline` argument of the render
QString truePeakHint(const FinishedSound& sound, const QJsonValue& timeline)
{
    if (!sound.mixMeasured)
        return QString("the finished file peaks at %1 dBTP, over the -1 dBTP limit%2. The mix could not be measured (missing "
                       "source files?), so there is no limiter value for it: relink them and render again")
            .arg(sound.truePeakDb, 0, 'f', 1)
            .arg(sound.truePeakDb > 0 ? QStringLiteral(" and over full scale (it can distort when played)") : QString());
    QJsonArray ops;
    if (!timeline.isUndefined() && !timeline.isNull()) ops << QJsonObject{{"op", "timeline"}, {"timeline", timeline}};
    ops << QJsonObject{{"op", "mixer"}, {"track", "master"}, {"limiter", true}, {"limiter_db", sound.ceilingDb}};
    return QString("the finished file peaks at %1 dBTP, over the -1 dBTP limit%2%3. Set the master limiter with `edit` "
                   "%4 and render again")
        .arg(sound.truePeakDb, 0, 'f', 1)
        .arg(sound.truePeakDb > 0 ? QStringLiteral(" and over full scale (it can distort when played)") : QString())
        .arg(sound.addedDb() >= 0.1 ? QString(": the mix peaks at %1, the encoder adds %2 dB (AAC, MP3 and Opus do)")
                                       .arg(sound.mixPeakDb, 0, 'f', 1).arg(sound.addedDb(), 0, 'f', 1)
                                 : QString())
        .arg(QString::fromUtf8(QJsonDocument(ops).toJson(QJsonDocument::Compact)));
}

} // namespace

QJsonObject cmdRender(const QJsonObject& a, Context& ctx)
{
    Session s(a["project"].toString());
    trustCustomCode(s, a);
    s.selectTimeline(a["timeline"]);
    // Review render (cli/RenderReview.cpp): a small fast video with the marks burned in, or one picture of the timeline
    const QString review = a["review"].toString();
    if (a.contains("review") && review != "video" && review != "sheet")
        fail("BAD_ARGUMENT", "review must be video (a small fast render with beats, cuts, hits, sections burned in) or "
                             "sheet (one PNG of the whole timeline)");
    const bool sheet = review == "sheet", reviewVideo = review == "video";
    RenderJob job;
    if (a.contains("preset")) {
        // Deliver presets of the app (built-in and the user's own), by name or id ("tiktok", "youtube-1080p")
        const QString name = a["preset"].toString();
        const std::optional<RenderPreset> p = RenderPresets::find(name);
        if (!p) {
            QStringList names;
            for (const RenderPreset& q : RenderPresets::all()) names << (q.id.isEmpty() ? q.name : q.id);
            fail("NOT_FOUND", QString("no preset '%1' (there are: %2)").arg(name, names.join(", ")));
        }
        job.settings = p->settings;
        // Chapters are about the timeline, not the format: a preset (also one saved before this rule) does not change
        // them - the `chapters` argument does
        job.settings.chapters = RenderSettings{}.chapters;
        job.settings.chaptersFile = RenderSettings{}.chaptersFile;
        job.settings.keepEmptyStart = RenderSettings{}.keepEmptyStart; // (the same: about the timeline)
        job.preset = p->name;
    }
    // Format ids are lower case ("H264" from an AI is h264)
    QString formatId =
        canonicalFormatId((a.contains("format") ? a["format"].toString() : job.settings.format).trimmed().toLower());
    // Nothing said: a sound file's extension names the format, and a timeline with only sound is no video
    if (!a.contains("format") && !a.contains("preset") && review.isEmpty()) {
        const QString ext = QFileInfo(a["out"].toString()).suffix().toLower();
        for (const RenderFormatInfo& i : renderFormats())
            if (i.kind == RenderKind::Audio && ext == QLatin1String(i.extension) && HardwareEncoders::formatAvailable(i.id)) {
                formatId = i.id;
                break;
            }
        const bool asksVideo = a.contains("max_mb") || a.contains("output_color") || a.contains("height");
        if (ext.isEmpty() && !asksVideo && TimelineOps::soundOnly(s.project.timeline()) && HardwareEncoders::formatAvailable("mp3")) {
            formatId = "mp3";
            s.notes << QStringLiteral("only sound on the timeline: format mp3");
        }
    }
    // Containers named as the format (an AI asked for "mp4"): their usual codec
    QString formatNote;
    if (const QString c = formatId; c == "mp4" || c == "webm") {
        formatId = c == "mp4" ? "h264" : "vp9";
        formatNote = QString("format %1 read as %2 (formats name the codec; %2 writes .%1)").arg(c, formatId);
    }
    const auto& formats = renderFormats();
    const bool srtOnly = formatId == "srt" || formatId == "vtt"; // only the subtitle files (SRT or WebVTT)
    if (!srtOnly && std::none_of(formats.begin(), formats.end(), [&](const RenderFormatInfo& i) { return formatId == i.id; })) {
        QStringList ids;
        for (const RenderFormatInfo& i : formats) ids << i.id;
        fail("BAD_ARGUMENT", "unknown format " + formatId + " (" + ids.join(", ") + ", srt)");
    }
    if (!formatNote.isEmpty()) s.notes << formatNote;
    if (const QSize want = ExportCheck::verticalNot916(s.format()); want.isValid())
        s.notes << QString("the project is %1x%2, vertical but no 9:16: TikTok, Reels and Shorts add bars or crop (9:16 "
                           "would be %3x%4: `edit` op format, or `new` with that size)")
                       .arg(s.format().width)
                       .arg(s.format().height)
                       .arg(want.width())
                       .arg(want.height());
    if (!srtOnly && !HardwareEncoders::formatAvailable(formatId)) {
        QStringList ids;
        for (const RenderFormatInfo& i : formats) // (not the experimental s264 as a suggestion)
            if (!ExportWriter::isOwnH264(i.videoCodec) && HardwareEncoders::formatAvailable(i.id)) ids << i.id;
        fail("BAD_ARGUMENT", "format " + formatId + " has no encoder in this build of FFmpeg (available: " + ids.join(", ")
                                  + ", srt)");
    }
    if (reviewVideo && (srtOnly || renderFormat(formatId).kind != RenderKind::Video))
        fail("BAD_ARGUMENT", "review video needs a video format (h264 default, h265, av1, vp9, prores …)");
    QString out = absolute(a["out"].toString());
    if (QFileInfo(out).suffix().isEmpty())
        out += "." + QString(sheet ? QStringLiteral("png") : srtOnly ? formatId : QString(renderFormat(formatId).extension));
    if (sheet) {
        if (!QStringList{"png", "jpg", "jpeg"}.contains(QFileInfo(out).suffix().toLower()))
            fail("BAD_ARGUMENT", "review sheet writes a picture: out must end in .png (or .jpg)");
    } else {
        checkExtension(out, formatId);
    }
    RenderSettings target = job.settings;
    if (!srtOnly) target.format = formatId;
    // Subtitles only write `out` itself (a preset's image-sequence format must not name another file here)
    if (QFileInfo::exists(sheet || srtOnly ? out : firstOutputFile(out, target)) && !a["overwrite"].toBool())
        fail("EXISTS", "output exists (pass overwrite to replace it): " + out);
    job.path = out;
    if (!srtOnly) job.settings.format = formatId;
    if (a.contains("output_color")) {
        const auto oc = ColorSpace::outputFromId(a["output_color"].toString());
        if (!oc) fail("BAD_ARGUMENT", "output_color must be auto, rec2020, hlg or pq");
        if (*oc != OutputColorSpace::Auto && (srtOnly || sheet || renderFormat(formatId).kind != RenderKind::Video))
            fail("BAD_ARGUMENT", "output_color needs a video format (not audio only, GIF, image sequence or subtitles)");
        if (ColorSpace::isHdr(*oc) && !renderFormat(formatId).isTenBit())
            fail("BAD_ARGUMENT",
                 QString("output_color %1 needs a 10-bit video format (h265-10, av1-10, prores, prores422, proreslt, "
                         "proresproxy, prores4444 or dnxhr-hqx)")
                     .arg(ColorSpace::id(*oc)));
        if (*oc != OutputColorSpace::Auto && reviewVideo)
            fail("BAD_ARGUMENT", "output_color is not for review renders (they are always Rec.709)");
        job.settings.outputColor = *oc;
    } else if (const OutputColorSpace oc = job.settings.outputColor; oc != OutputColorSpace::Auto) {
        // From the preset: another format or a review render may not take it - back to Auto, like the Deliver page
        const bool fits = !srtOnly && job.settings.canOutputColor()
                          && (!ColorSpace::isHdr(oc) || renderFormat(formatId).isTenBit());
        if (!fits || sheet || reviewVideo) {
            job.settings.outputColor = OutputColorSpace::Auto;
            if (!srtOnly && !sheet)
                s.notes << QString("output_color %1 of the preset not used: %2").arg(ColorSpace::id(oc),
                               reviewVideo ? QStringLiteral("review renders are always Rec.709")
                                           : QString("format %1 cannot carry it").arg(formatId));
        }
    }
    if (a.contains("quality")) {
        // A name or its number (older callers send 0-3)
        static const QStringList names{"high", "medium", "small", "web", "source"};
        const QString q = a["quality"].isDouble() ? QString::number(a["quality"].toDouble())
                                                  : a["quality"].toString().trimmed().toLower();
        bool number = false;
        const int n = q.toInt(&number);
        const int i = number ? n : int(names.indexOf(q));
        if (i < 0 || i > RenderSettings::kQualitySource)
            fail("BAD_ARGUMENT", "quality must be high, medium, small, web or source (or 0-4)");
        job.settings.quality = i;
    }
    // A file size limit (Discord, WhatsApp, mail): the video bit rate that fills it, the picture smaller when that rate
    // is too low for it (core/TargetSize); planned below when the range is known
    double maxMb = 0;
    if (a.contains("max_mb")) {
        maxMb = a["max_mb"].toVariant().toDouble();
        if (!(maxMb >= 0.1 && maxMb <= 100000))
            fail("BAD_ARGUMENT", "max_mb must be 0.1 to 100000 (MB = 1,000,000 bytes), e.g. 9 (Discord), 16 (WhatsApp), "
                                 "25 (mail)");
        if (srtOnly) fail("BAD_ARGUMENT", "max_mb needs a video format: srt/vtt write subtitle files only");
        if (const QString why = TargetSize::refusal(renderFormat(formatId)); !why.isEmpty())
            fail("BAD_ARGUMENT", "max_mb needs a video format with a bit rate: " + why);
        if (a.contains("quality")) fail("BAD_ARGUMENT", "quality and max_mb exclude each other: max_mb sets the bit rate");
        if (a.contains("review")) fail("BAD_ARGUMENT", "max_mb is not for review renders (they are small already)");
        job.settings.maxMb = maxMb;
    }
    // Review video: small (540 p) and the fastest encoder setting unless a size is given
    if (reviewVideo && !a.contains("height") && !a.contains("size")) {
        job.settings.shortSide = 540;
        job.settings.size = {};
    }
    if (a.contains("height")) {
        // Like size: a too small one gave an empty size, so the file had the timeline's size and the answer said 2x0
        const int h = a["height"].toInt();
        if (h < 16 || h > 8192) fail("BAD_ARGUMENT", "height (the shorter image edge) must be 16 to 8192");
        job.settings.shortSide = h;
        job.settings.size = {};
    }
    if (a.contains("size")) {
        const QStringList wh = a["size"].toString().toLower().split('x');
        const int w = wh.value(0).toInt(), h = wh.value(1).toInt();
        if (wh.size() != 2 || w < 16 || h < 16 || w > 8192 || h > 8192) fail("BAD_ARGUMENT", "size must look like 1080x1920");
        job.settings.size = QSize(w & ~1, h & ~1);
    }
    if (a.contains("fps")) {
        // 48/100/120 from a 120 fps project too (nearestExportRate stopped at 60); anything else is refused
        const FrameRate r = exportFrameRate(a["fps"].toDouble());
        job.settings.rateNum = r.num;
        job.settings.rateDen = r.den;
    }
    if (a.contains("channels")) {
        const QString c = a["channels"].toVariant().toString().trimmed().toLower(); // "5.1" or 6
        const int n = c == "project" ? 0 : ChannelLayout::parse(c);
        if (n == 0 && c != "project") fail("BAD_ARGUMENT", "channels must be stereo, 5.1, 7.1 or project");
        job.settings.audioChannels = n;
    }
    if (a.contains("audio_codec")) {
        const QString c = a["audio_codec"].toString().trimmed().toLower().remove('-'); // "ac3", "AC-3"
        if (c == "ac3") {
            if (!job.settings.audioFormatChoices().contains("ac3"))
                fail("BAD_ARGUMENT", "audio_codec ac3 needs an MP4 video format (h264, h265, av1, s264)");
            if (!HardwareEncoders::builtIn("ac3")) fail("BAD_ARGUMENT", "this build of FFmpeg has no AC-3 encoder");
            job.settings.audioFormat = "ac3";
        } else if (c.isEmpty() || c == "default" || c == "aac") {
            job.settings.audioFormat.clear();
        } else {
            fail("BAD_ARGUMENT", "audio_codec must be aac (the format's own, default) or ac3");
        }
    }
    if (a.contains("encoder")) {
        bool ok = false;
        job.settings.encoder = videoEncoderFromId(a["encoder"].toString(), VideoEncoder::Auto, &ok);
        if (!ok) fail("BAD_ARGUMENT", "encoder must be auto, software, nvenc, vaapi or qsv");
    }
    // s264's speed stage (ExportWriter reads the option "speed": 1 = fast)
    bool fastS264 = false;
    if (a.contains("speed")) {
        const QString sp = a["speed"].toString().trimmed().toLower();
        if (sp != QLatin1String("default") && sp != QLatin1String("fast")) fail("BAD_ARGUMENT", "speed must be default or fast");
        if (job.settings.format != QLatin1String("s264"))
            fail("BAD_ARGUMENT", "speed is a setting of format s264 (schneidi's H.264 encoder) only");
        fastS264 = sp == QLatin1String("fast");
    }
    // A render beside a game froze the PC (2026-10-28: all threads, 3.2 GB): the caller can keep it small
    int threads = 0;
    if (a.contains("threads")) {
        threads = a["threads"].toInt();
        if (threads < 1) fail("BAD_ARGUMENT", "threads must be 1 or more");
        threads = std::min(threads, Exporter::availableThreads());
    }
    if (a.contains("audio_bitrate")) job.settings.audioBitrateK = std::clamp(a["audio_bitrate"].toInt(), 32, 512);
    if (a.contains("subtitles")) {
        const int i = QStringList{"none", "burn", "srt", "vtt"}.indexOf(a["subtitles"].toString().trimmed().toLower());
        if (i < 0)
            fail("BAD_ARGUMENT", "subtitles must be none, burn (into the picture), srt or vtt (file next to the video)");
        job.settings.subtitles = i;
    }
    if (a.contains("embed_subtitles")) {
        job.settings.embedSubtitles = a["embed_subtitles"].toBool();
        if (job.settings.embedSubtitles && !job.settings.canEmbedSubtitles())
            fail("BAD_ARGUMENT", "embed_subtitles needs a video file (not audio only, GIF or images)");
    }
    if (a.contains("audio_tracks")) { // separate audio tracks: the mix, then each track as a stream of its own
        const QString v = a["audio_tracks"].toString().trimmed().toLower();
        if (v != "separate" && v != "mix") fail("BAD_ARGUMENT", "audio_tracks must be mix (one stream) or separate");
        job.settings.separateAudio = v == "separate";
        if (job.settings.separateAudio && !job.settings.canSeparateAudio(job.path))
            fail("BAD_ARGUMENT", "audio_tracks separate needs an MP4, MOV, MKV or WebM file (several sound streams)");
    }
    if (a.contains("chapters")) { // chapters from named markers: in the file (default), off, or also as a text list
        const QJsonValue v = a["chapters"];
        const QString c = v.isBool() ? (v.toBool() ? QStringLiteral("true") : QStringLiteral("false"))
                                     : v.toString().trimmed().toLower();
        if (QStringList{"true", "on", "yes", "1"}.contains(c)) {
            job.settings.chapters = true;
            job.settings.chaptersFile = false;
        } else if (QStringList{"false", "off", "no", "0", "none"}.contains(c)) {
            job.settings.chapters = job.settings.chaptersFile = false;
        } else if (c == "txt") {
            job.settings.chapters = job.settings.chaptersFile = true;
        } else {
            fail("BAD_ARGUMENT", "chapters must be true (in the file, the default), false or \"txt\" (also YouTube's "
                                 "list in <name>.chapters.txt)");
        }
    }
    job.size = job.settings.outputSize(s.project.timelineFormat().size());
    Timeline tl = s.project.renderTimeline();
    forgetCodeErrors(tl);
    // Tracks left out of this render only (a voice-over, a music bed): the project keeps its mixer
    for (const QJsonValue& v : a["mute_tracks"].toArray()) {
        TrackKind k = TrackKind::Video;
        const int index = parseTrack(v, &k);
        auto& tracks = tl.tracks(k);
        if (index >= tracks.size())
            fail("NOT_FOUND", QString("mute_tracks: there is no %1 (the timeline has V1-V%2 and A1-A%3)")
                                  .arg(trackName({k, index})).arg(tl.video.size()).arg(tl.audio.size()));
        if (k == TrackKind::Audio) tracks[index].muted = true;
        else tracks[index].hidden = true;
    }
    const int end = TimelineOps::endFrame(tl);
    if (end <= 0) s.failEmpty();
    if (a.contains("from") || a.contains("to")) {
        job.inOut = true;
        job.from = a.contains("from") ? parseTime(a["from"], s.format(), "from") : 0;
        job.to = (a.contains("to") ? parseTime(a["to"], s.format(), "to") : end) - 1;
        if (job.to < job.from) fail("BAD_ARGUMENT", "'to' must be after 'from'");
    }
    // The whole timeline starts at its first clip (or subtitle): an empty start before it is left out unless asked to
    // keep it (RenderQueue::skippedStart; exportSettings and sizePlan get tl too, so they take the same start)
    job.settings.keepEmptyStart = a["keep_empty_start"].toBool();
    const int skipped = RenderQueue::skippedStart(job, tl);
    const int rangeFrom = job.inOut ? job.from : skipped, rangeTo = job.inOut ? std::min(job.to + 1, end) : end;
    // Missing source files render as black picture and silence: refuse unless the caller wants that
    // (`check` says "File missing" too)
    if (!srtOnly) {
        const QStringList missing =
            Exporter::missingSources(tl, rangeFrom, rangeTo);
        if (!missing.isEmpty()) {
            if (!a["allow_missing"].toBool())
                fail("MISSING_MEDIA", QString("%1 source file%2 missing (would render black and silent; relink or "
                                              "pass allow_missing): %3")
                                          .arg(missing.size())
                                          .arg(missing.size() == 1 ? " is" : "s are")
                                          .arg(missing.join(", ")));
            s.notes << QString("rendered without missing files (black and silent there): %1").arg(missing.join(", "));
        }
    }
    // Subtitles not asked for: word captions (karaoke/word, made from `transcribe --captions`) exist only burned into
    // the picture, so they are burned by default; plain subtitle lines stay out (a platform shows its own), with a note
    if (!srtOnly && !sheet && !a.contains("subtitles") && job.settings.subtitles == RenderSettings::NoSubtitles
        && !job.settings.audioOnly()) {
        for (int i = 0; i < tl.subtitles.size(); ++i) {
            const SubtitleTrack& track = tl.subtitles[i];
            if (!track.enabled) continue;
            const auto cues = std::count_if(track.cues.begin(), track.cues.end(), [&](const SubtitleCue& c) {
                return c.end > rangeFrom && c.start < rangeTo;
            });
            if (cues == 0) continue;
            const QString name = subtitleTrackDisplayName(track, i);
            if (track.captions.mode != CaptionMode::Lines) {
                job.settings.subtitles = RenderSettings::BurnSubtitles;
                s.notes << QString("%1 word captions of '%2' burned in (subtitles 'none' leaves them out)").arg(cues).arg(name);
            } else {
                s.notes << QString("%1 subtitles of '%2' not burned in (subtitles 'burn' burns them, 'srt' writes a file "
                                   "next to the video)").arg(cues).arg(name);
            }
        }
    }
    QJsonObject reviewInfo;
    std::shared_ptr<const ReviewSheet::Data> marks;
    if (sheet || reviewVideo) {
        if (Exporter::readsFile(tl, out)) fail("BAD_ARGUMENT", "the output would overwrite a source file of the project");
        QElapsedTimer timer;
        timer.start();
        marks = reviewData(s, tl, end, a, ctx, sheet, &reviewInfo);
        if (sheet) {
            QJsonObject o = reviewSheetRender(s, tl, *marks, out, ctx);
            o["review"] = "sheet";
            o["render_s"] = std::round(timer.elapsed() / 100.0) / 10;
            for (auto it = reviewInfo.begin(); it != reviewInfo.end(); ++it) o[it.key()] = it.value();
            const QJsonObject numbers = reviewNumbers(*marks);
            for (auto it = numbers.begin(); it != numbers.end(); ++it) o[it.key()] = it.value();
            return o;
        }
    }
    if (srtOnly) {
        // Only the subtitle files (the visible track into out, every other one with entries next to it), times from
        // the range start
        const QVector<Subtitles::SrtFile> files = Subtitles::srtFiles(tl, out);
        if (files.isEmpty()) fail("EMPTY", "the timeline has no subtitles");
        if (const QString source = Exporter::overwrittenSource(tl, {}, out); !source.isEmpty())
            fail("BAD_ARGUMENT", "the output would overwrite a source file of the project: " + source);
        const int until = job.inOut ? job.to + 1 : -1;
        const auto written = [&](const Subtitles::SrtFile& srt) {
            const QVector<SubtitleCue> cues = Subtitles::cuesOf(tl, srt);
            return int(std::count_if(cues.begin(), cues.end(), [&](const SubtitleCue& c) {
                return !c.text.trimmed().isEmpty() && std::max(c.start, rangeFrom) < (until >= 0 ? std::min(c.end, until) : c.end);
            }));
        };
        if (std::none_of(files.begin(), files.end(), written)) fail("EMPTY", "no subtitles between from and to");
        QDir().mkpath(QFileInfo(out).absolutePath());
        QJsonArray more;
        for (const Subtitles::SrtFile& srt : files) {
            QFile f(srt.path);
            if (!f.open(QIODevice::WriteOnly)
                || f.write(Subtitles::toFile(srt.path, Subtitles::cuesOf(tl, srt), s.project.frameRate(), rangeFrom, until)) < 0)
                fail("WRITE_FAILED", "cannot write " + srt.path);
            if (srt.path != out) more << srt.path;
        }
        QJsonObject o{{"out", out}, {"format", formatId}, {"cues", written(files[0])}};
        if (skipped > 0) o["skipped_start_s"] = std::round(skipped / s.project.frameRate() * 1000) / 1000;
        if (!more.isEmpty()) o["srt_more"] = more; // the other subtitle tracks, next to out
        return o;
    }
    if (Exporter::readsFile(tl, out)) fail("BAD_ARGUMENT", "the output would overwrite a source file of the project");
    // The size limit's plan: rates and size for this range (the picture stays as asked when height/size is given, the
    // sound as asked when audio_bitrate is)
    TargetSize::Plan sizePlan;
    if (maxMb > 0) {
        sizePlan = RenderQueue::sizePlan(job, s.project, tl, !a.contains("height") && !a.contains("size"),
                                         a.contains("audio_bitrate"));
        if (!sizePlan.ok) fail("BAD_ARGUMENT", sizePlan.error);
    }
    QDir().mkpath(QFileInfo(out).absolutePath());

    std::unique_ptr<Exporter> exporter;
    bool ok = false;
    QString message;
    QElapsedTimer timer;
    timer.start();
    ExportSettings es = RenderQueue::exportSettings(job, s.project, tl);
    if (maxMb > 0) RenderQueue::applySizePlan(es, sizePlan);
    if (threads > 0) es.threads = threads;
    es.partId = ctx.partId;
    // Checked above, but another render to the same name may finish first: then this one must not replace it
    es.replace = a["overwrite"].toBool();
    if (marks) {
        // The marks drawn onto every frame after compositing; the timeline itself stays as it is
        es.overlay = Picture::reviewOverlay(marks);
        RenderQueue::makeReview(es);
        // No chapter list next to a review video (the app's review render writes none; the answer names none)
        es.chaptersPath.clear();
    }
    if (fastS264 && ExportWriter::isOwnH264(es.videoCodec)) es.codecOptions << QStringLiteral("speed=1"); // (not a review's H.264)
    const auto render = [&] {
        exporter = std::make_unique<Exporter>();
        Exporter& ex = *exporter;
        QEventLoop loop;
        QObject::connect(&ex, &Exporter::progress, &loop, [&ctx](int percent) {
            if (ctx.progress) ctx.progress(percent / 100.0);
        });
        QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString& msg) {
            ok = success;
            message = msg;
            loop.quit();
        });
        detail::failIfCanceled();
        QString error;
        if (!ex.start(tl, es, &error)) fail("RENDER_FAILED", error);
        // Canceled from outside (Ctrl+C, a background job of the app): the exporter stops and removes its part file
        QTimer poll;
        if (const std::atomic<bool>* stop = detail::cancelFlag()) {
            QObject::connect(&poll, &QTimer::timeout, &loop, [&ex, &poll, stop] {
                if (!stop->load()) return;
                poll.stop();
                ex.cancel(); // (also while it builds or analyses for stabilizing)
            });
            poll.start(50);
        }
        loop.exec();
        poll.stop();
        detail::failIfCanceled();
        if (!ok && !es.replace && job.settings.kind() != RenderKind::ImageSequence && QFileInfo::exists(out))
            fail("EXISTS", "output appeared while rendering (another render to the same file?); kept it, this render "
                           "is discarded (pass overwrite to replace it): " + out);
        if (!ok) fail("RENDER_FAILED", message.isEmpty() ? QString("rendering failed") : message);
    };
    render();
    // Over the size limit (an encoder lands a few percent off its average rate): once more, lower
    qint64 bytes = maxMb > 0 ? QFileInfo(out).size() : 0;
    const qint64 firstBytes = bytes;
    const int firstVideoK = es.targetBitrateK;
    if (maxMb > 0 && bytes > sizePlan.limitBytes) {
        es.targetBitrateK = TargetSize::retryVideoK(sizePlan, bytes);
        es.replace = true; // this render's own file
        render();
        bytes = QFileInfo(out).size();
    }
    Exporter& ex = *exporter;
    QJsonObject o{{"out", out}, {"format", formatId}, {"render_s", std::round(timer.elapsed() / 100.0) / 10}};
    // The empty start left out (seconds; the file starts at the first clip, its times are shifted by this)
    if (es.from > 0 && !job.inOut) o["skipped_start_s"] = std::round(es.from / s.project.frameRate() * 1000) / 1000;
    if (maxMb > 0) {
        const auto mb = [](qint64 b) { return std::round(b / TargetSize::kBytesPerMb * 100) / 100; };
        o["max_mb"] = maxMb;
        o["size_mb"] = mb(bytes);
        o["fits"] = bytes <= sizePlan.limitBytes;
        o["video_bitrate_k"] = es.targetBitrateK;
        if (sizePlan.audioK > 0) o["audio_bitrate_k"] = sizePlan.audioK;
        const FrameRate rate = es.rate.num > 0 ? es.rate : s.project.timelineFormat().rate;
        const double bpp = TargetSize::bitsPerPixel(es.targetBitrateK, es.size, rate.fps());
        o["bits_per_pixel"] = std::round(bpp * 1000) / 1000;
        if (firstBytes != bytes) {
            o["tries"] = 2;
            s.notes << QString("the first try came out at %1 MB (%2 kbit/s), over max_mb: rendered again at %3 kbit/s")
                           .arg(mb(firstBytes)).arg(firstVideoK).arg(es.targetBitrateK);
        }
        if (sizePlan.scaled)
            s.notes << QString("scaled down to %1x%2 to fit max_mb: %3 kbit/s were too few for %4x%5 (pass height or "
                               "size to keep a size)")
                           .arg(es.size.width()).arg(es.size.height()).arg(firstVideoK)
                           .arg(job.size.width()).arg(job.size.height());
        if (sizePlan.poor || bpp < sizePlan.floor)
            s.notes << QString("quality will be poor: %1 kbit/s for %2x%3 is %4 bit per pixel (about %5 looks clean) - "
                               "shorten the range, raise max_mb, lower fps or height, or use h265/av1")
                           .arg(es.targetBitrateK).arg(es.size.width()).arg(es.size.height())
                           .arg(bpp, 0, 'f', 3).arg(sizePlan.floor);
        if (bytes > sizePlan.limitBytes)
            s.notes << QString("still %1 MB over max_mb after a second try: render again with a lower max_mb")
                           .arg(mb(bytes - sizePlan.limitBytes));
    }
    if (a.contains("chapters") && job.settings.chapters && ex.chapters().isEmpty() && !srtOnly && !marks) {
        // Why: the format takes none (GIF, WAV, AVI …) while the range has named markers, or there are none
        if (!es.chapters && Chapters::hasNamed(tl, rangeFrom, rangeTo))
            s.notes << QString("no chapters in the file: %1 takes none (MP4, MOV, MKV, WebM, M4A do); chapters \"txt\" "
                               "writes YouTube's list next to it")
                           .arg(QFileInfo(out).suffix().toUpper());
        else if (Chapters::hasNamed(tl)) // as the app's Deliver page says it: one before the range alone is no list
            s.notes << QString("no chapters: no named marker inside the range (the one before it alone makes no "
                               "chapter list)");
        else
            s.notes << QString("no chapters: the timeline has no named markers in the range (edit op marker with name)");
    }
    if (!s.notes.isEmpty()) o["notes"] = s.notes;
    o["threads"] = ex.threads();
    if (ex.threadsLowMemory()) o["threads_reason"] = "low memory"; // fewer than the processors: little RAM free
    if (marks) {
        o["review"] = "video";
        o["size"] = QJsonArray{es.size.width(), es.size.height()};
        for (auto it = reviewInfo.begin(); it != reviewInfo.end(); ++it) o[it.key()] = it.value();
        const QJsonObject numbers = reviewNumbers(*marks);
        for (auto it = numbers.begin(); it != numbers.end(); ++it) o[it.key()] = it.value();
    }
    if (ex.ownSpeed() >= 0) o["s264_speed"] = ex.ownSpeed() > 0 ? "fast" : "default"; // the stage the encoder ran with
    if (!ex.usedCodec().isEmpty()) o["encoder"] = ex.usedCodec(); // video codec that wrote the file, e.g. h264_nvenc ("copy": smart render)
    if (job.settings.kind() == RenderKind::ImageSequence) {
        o["frames_dir"] = imageSequenceDir(out);
        o["pattern"] = QFileInfo(imageSequencePattern(out)).fileName();
    }
    if (!ex.note().isEmpty()) o["encoder_note"] = ex.note();
    if (es.outputColor != OutputColorSpace::Auto && !srtOnly && !marks)
        o["output_color"] = QString::fromLatin1(ColorSpace::id(es.outputColor));
    if (job.settings.hasAudio() && !srtOnly) o["channels"] = ex.audioChannels() == 1 ? QStringLiteral("mono") : ChannelLayout::name(ex.audioChannels());
    // The sound of the file as written: lossy encoders go over the peaks `check` measured on the mix. Only information:
    // when it cannot be measured (or is canceled now) the finished render still counts
    if (job.settings.hasAudio()) {
        const std::atomic<bool>* stop = detail::cancelFlag();
        const auto goOn = [stop](double) { return !stop || !stop->load(); };
        if (const auto sound = AudioAnalysis::finishedSound(out, s.format(), tl, rangeFrom, rangeTo, ex.audioChannels(), goOn, es.mediaLengths)) {
            o["true_peak_db"] = FinishedSound::shown(sound->truePeakDb);
            o["integrated_lufs"] = FinishedSound::shown(sound->integratedLufs);
            if (sound->tooLoud()) o["true_peak_hint"] = truePeakHint(*sound, a["timeline"]);
        }
    }
    if (job.settings.hasAudio() && !srtOnly && !job.settings.audioFormat.isEmpty()) o["audio_codec"] = job.settings.audioCodec();
    if (job.settings.sourceQuality() && !marks) {
        o["quality"] = "source";
        o["video_bitrate_k"] = ex.targetBitrateK(); // 0: no source bit rate known, rendered as "high"
    }
    // Free H.264/H.265 encoder because neither a graphics card encoder nor x264/x265 is there: how to get better
    if (const QString hint = HardwareEncoders::betterQualityHint(ex.usedCodec()); !hint.isEmpty()) {
        o["encoder_hint"] = hint;
        o["better_encoder"] = QJsonObject{{"extension", "x264"}, {"install", "schneidi-cli extensions --install x264"}};
    }
    if (!ex.skippedEffects().isEmpty()) {
        // Not in this version: the clip renders without it (the project keeps it; info marks it "available": false)
        QJsonArray skipped;
        for (const Picture::SkippedEffect& e : ex.skippedEffects()) {
            QJsonObject so{{"clip", e.clip}, {"effect", e.effect}, {"kind", e.video ? "video" : "audio"}};
            if (e.sequence >= 0) so["sequence"] = e.sequence;
            if (!e.reason.isEmpty()) so["reason"] = e.reason; // "untrusted": custom code not confirmed
            skipped << so;
        }
        o["skipped_effects"] = skipped;
    }
    // A code clip whose script failed shows a placeholder with the reason in the file (not: in the app's preview, which
    // may play meanwhile and waits less long)
    if (const QJsonArray errors = codeErrorsJson(tl, true); !errors.isEmpty()) {
        o["code_errors"] = errors;
        o["code_errors_hint"] = "the file is NOT right: where these code clips fail it shows a panel with the error instead of their "
                                "picture. Fix the scripts (op code) and render again";
    }
    if (!job.settings.audioOnly()) {
        o["width"] = es.size.width();
        o["height"] = es.size.height();
    }
    if (!job.preset.isEmpty()) o["preset"] = job.preset;
    // Chapters (named markers in the range): what the file got, YouTube's list and why YouTube would not show them
    if (!ex.chapters().isEmpty() && !srtOnly && !marks) {
        const QVector<Chapters::Chapter>& list = ex.chapters();
        const bool hours = list.last().endMs >= 3600 * 1000;
        QJsonArray chapters;
        for (const Chapters::Chapter& c : list)
            chapters << QJsonObject{{"s", std::round(c.startMs / 10.0) / 100}, {"time", Chapters::clock(c.startMs, hours)},
                                    {"title", c.title}};
        o["chapters"] = chapters;
        if (!es.chapters) o["chapters_in_file"] = false; // the text list only (a container without chapters)
        o["chapters_text"] = Chapters::youtubeText(list);
        if (const QStringList problems = Chapters::youtubeProblems(list); !problems.isEmpty())
            o["chapters_youtube"] = QJsonArray::fromStringList(problems);
        if (!es.chaptersPath.isEmpty()) o["chapters_txt"] = es.chaptersPath;
    }
    if (!es.subtitlePath.isEmpty()) {
        o["srt"] = es.subtitlePath;
        const QVector<Subtitles::SrtFile> files = Subtitles::srtFiles(tl, es.subtitlePath);
        if (files.size() > 1) { // the other subtitle tracks, next to it
            QJsonArray more;
            for (qsizetype i = 1; i < files.size(); ++i) more << files[i].path;
            o["srt_more"] = more;
        }
    }
    return o;
}


namespace {
// LUTs, luma images and presets for `effects`: built-in ones by id, the user's by folder/name
// prefix: the Effects Library's data prefix of these entries ("lut:", "luma:", "preset:"), for the favourite mark
QJsonObject assetJson(const EffectFolders::LutEntry& e, const QString& prefix)
{
    const bool builtin = EffectFolders::isBuiltin(e.path);
    QJsonObject o{{"name", builtin ? EffectFolders::builtinId(e.path) : (e.group.isEmpty() ? e.name : e.group + "/" + e.name)},
                  {"label", builtin ? e.name : QFileInfo(e.path).fileName()}};
    if (const QString d = EffectFolders::builtinPresetDescription(e.path); !d.isEmpty()) o["description"] = d;
    if (EffectFavorites::isFavorite(EffectFavorites::key(prefix + e.path))) o["favorite"] = true;
    return o;
}

QJsonArray assetsJson(const QVector<EffectFolders::LutEntry>& list, const QString& prefix)
{
    QJsonArray out;
    for (const EffectFolders::LutEntry& e : list) out << assetJson(e, prefix);
    return out;
}

QJsonObject effectJson(const EffectDescriptor& d)
{
    QJsonObject o{{"effect", d.id}, {"name", d.name}, {"kind", d.video ? "video" : "audio"},
                  {"category", EffectRegistry::categoryId(d.category)}};
    if (EffectFavorites::isFavorite("fx:" + d.id)) o["favorite"] = true;
    return o;
}

// An Effects Library entry by its favourite key (core/EffectFavorites) as what the ops take; empty = no longer there
// or nothing the CLI applies (the paint tool)
QJsonObject libraryEntryJson(const QString& key)
{
    const int colon = int(key.indexOf(':'));
    const QString prefix = colon < 0 ? key : key.left(colon + 1), rest = colon < 0 ? QString() : key.mid(colon + 1);
    if (prefix == "fx:") {
        const EffectDescriptor* d = EffectRegistry::find(rest);
        if (!d) return {};
        QJsonObject o = effectJson(*d);
        o.remove("kind");
        o.remove("favorite");
        o["type"] = d->video ? "video_effect" : "audio_effect";
        return o;
    }
    if (prefix == "video:")
        for (const auto& t : kTransitionTypes)
            if (rest == QLatin1String(t.id)) return {{"type", "transition"}, {"transition", rest}};
    if (prefix == "audio:")
        for (const auto& c : kAudioCurves)
            if (rest == QLatin1String(c.id)) return {{"type", "audio_transition"}, {"curve", rest}};
    if (key == "title") return {{"type", "title"}, {"title", "text"}};
    if (key == "title:counter" || key == "title:progress") return {{"type", "title"}, {"title", rest}};
    if (prefix == "shape:") {
        ShapeKind k;
        if (Shapes::kindFromId(rest, &k)) return {{"type", "shape"}, {"shape", rest}};
    }
    if (prefix == "recipe:" && CompRecipes::find(recipeKey(rest))) return {{"type", "recipe"}, {"recipe", rest}};
    if (prefix == "lut:" || prefix == "luma:" || prefix == "preset:") {
        const QString path = EffectFavorites::filePath(key);
        const QVector<EffectFolders::LutEntry> list =
            prefix == "lut:"    ? EffectFolders::builtinLuts() + EffectFolders::userLuts()
            : prefix == "luma:" ? EffectFolders::builtinTransitions() + EffectFolders::userTransitions()
                                : EffectFolders::builtinPresets() + EffectFolders::userPresets();
        for (const EffectFolders::LutEntry& e : list)
            if (e.path == path) {
                QJsonObject o = assetJson(e, prefix);
                o.remove("favorite");
                o["type"] = prefix.chopped(1);
                return o;
            }
        return {};
    }
    if (prefix == "sound:") { // the fields of op 'sfx'
        QJsonObject o = QJsonDocument::fromJson(rest.toUtf8()).object();
        const QString kind = o["kind"].toString();
        if (kind.isEmpty()) return {};
        if (!SfxSynth::kindFrom(kind)) {
            const QString file = EffectFavorites::absolutePath(kind);
            if (!QFileInfo(file).isFile()) return {};
            o["kind"] = QDir::toNativeSeparators(file);
        }
        o["type"] = "sfx";
        return o;
    }
    return {};
}

QJsonArray libraryEntriesJson(const QStringList& keys)
{
    QJsonArray out;
    for (const QString& key : keys)
        if (QJsonObject o = libraryEntryJson(key); !o.isEmpty()) out << o;
    return out;
}
} // namespace


QJsonObject cmdEffects(const QJsonObject& a, Context&)
{
    const QString kind = a["kind"].toString();
    if (kind == "sfx")
        return {{"sounds", sfxSounds()}, {"folder", EffectFolders::soundDir()},
                {"note", "built-in sounds are schneidi's own (synthesized, variants by seed); own: files in the folder"}};
    if (kind == "music")
        return {{"moods", musicBedMoods()},
                {"note", "music beds of schneidi's own (edit op 'music_bed'): computed, no samples, free to use; "
                         "the beat grid is known (snap_to_beat, beats need no analysis). bpm and key are the mood's "
                         "defaults (chord_beats: how long a chord lasts); seed picks another progression, patterns and "
                         "tune"}};
    if (kind == "nodes")
        return {{"nodes", compNodeKindsJson()},
                {"note", "node kinds of the compositing graph (edit ops 'comp', 'node'): inputs take the picture of "
                         "another node ([from, to, input]); numbers are positions/sizes 0..1 of the picture (size "
                         "relative to its width), pixel amounts in project pixels; every number can get keyframes "
                         "as param 'comp.n<id>.<key>'"}};
    if (kind == "recipes") {
        QString err, code;
        if (a.contains("export")) { // a recipe as ZIP
            if (!a.contains("to")) fail("BAD_ARGUMENT", "export: give 'to' (the .zip file)");
            int files = 0;
            if (!CompRecipes::exportZip(recipeKey(a["export"].toString()), a["to"].toString(), a["replace"].toBool(), &err, &code, &files))
                fail(code, err);
            return {{"exported", a["export"].toString()}, {"zip", QDir::toNativeSeparators(a["to"].toString())}, {"files", files}};
        }
        if (a.contains("import")) {
            Sandbox::checkLibraryWrite("recipes import");
            const std::optional<CompRecipe> r = CompRecipes::importZip(a["import"].toString(), a["replace"].toBool(), &err, &code);
            if (!r) fail(code, err);
            return {{"imported", r->id}, {"name", r->name}, {"folder", QDir::toNativeSeparators(r->dir)},
                    {"slots", recipeSlotsJson(*r)}};
        }
        if (a.contains("remove")) {
            Sandbox::checkLibraryWrite("recipes remove");
            if (!CompRecipes::remove(a["remove"].toString(), &err, &code)) fail(code, err);
            return {{"removed", a["remove"].toString()}};
        }
        return {{"recipes", recipesJson()}, {"folder", QDir::toNativeSeparators(CompRecipes::dir())},
                {"note", "ready compositing graphs: edit op {op:'comp', clips, recipe:'<recipe>', with:{<slot>: value}} "
                         "(missing slots keep the recipe's values; '<node id>.<key>' sets any node value). Own recipes: "
                         "{op:'comp', clips:[id], save_recipe:'name'}; share them with export/to and import"}};
    }
    if (a.contains("export") || a.contains("import") || a.contains("remove"))
        fail("BAD_ARGUMENT", "export, import and remove belong to kind:'recipes'");
    if (!kind.isEmpty() && kind != "effects" && kind != "luts" && kind != "transitions")
        fail("BAD_ARGUMENT", "kind: 'effects', 'luts', 'transitions', 'sfx', 'music', 'nodes' or 'recipes' (or leave it out)");
    // The user's favourites and recently used entries of the Effects Library (marked in the app), as the ops take them
    if (a["favorites"].toBool())
        return {{"favorites", libraryEntriesJson(EffectFavorites::favorites())},
                {"recent", libraryEntriesJson(EffectFavorites::recent())},
                {"note", "marked by the user in the app's Effects Library (right click › favourite, key F); recent = "
                         "last applied there, newest first"}};
    const QString only = a["effect"].toString();
    EffectCategory category = EffectCategory::None;
    if (const QString c = a["category"].toString(); !c.isEmpty() && !EffectRegistry::categoryFromId(c, &category)) {
        QStringList ids;
        for (const EffectCategoryInfo& i : kEffectCategories) ids << QString::fromLatin1(i.id);
        fail("BAD_ARGUMENT", "category: one of " + ids.join(", "));
    }
    QJsonArray list;
    for (const EffectDescriptor& d : EffectRegistry::all()) {
        if (!only.isEmpty() && d.id != only) continue;
        if (category != EffectCategory::None && d.category != category) continue;
        QJsonObject o = effectJson(d);
        if (d.id == "grade")
            o["note"] = "the Color page grade (lift/gamma/gain/offset, LUT); windows (shape masks) via the `window` op";
        if (d.id == "chromakey")
            o["note"] = "own keyer (chroma distance, soft edge, spill suppression); fixed stage after the grade; "
                        "distance, softness, spill, spill_range and spill_edge take keyframes";
        if (d.id == QLatin1String("color_matrix"))
            o["note"] = "3x3 matrix (rr..bb, -4..4, identity default) + RGB offset (offset_r/g/b, -1..1) in linear light "
                        "(BT.1886 decode -> matrix + offset -> clamp -> encode); alpha unchanged; all 12 params take keyframes";
        if (d.id == Stabilizer::EffectId)
            o["note"] = "needs an analysis pass (background in the app, before encoding in `render`)";
        // Custom effects (0.19): what the code may use, and whether this machine renders them
        if (Picture::Custom::isCustom(d.id)) {
            QString why;
            if (!Picture::Custom::canRender(d.id, &why)) o["unavailable"] = why;
            if (d.id == QLatin1String(Picture::Custom::kFilterId))
                o["note"] = "params.chain = an FFmpeg filter chain on the clip's picture (one linear chain, filters "
                            "separated by ','; expressions see t = clip seconds; the size stays). Sizes in the chain are project "
                            "pixels: the chain sees the clip's picture at its size in the project (a 1920x1080 clip "
                            "in a 1080p project: 1920x1080) in the preview and in every export size, so "
                            "pixelize=w=24 or crop=1280:720 look the same everywhere. Checked when set: "
                            "bad chains and forbidden filters are refused with the reason";
            else
                o["note"] = "params.code = " + Picture::Custom::shaderHelp()
                            + ". Compiled when set (errors come back with line numbers); drawn on the graphics card "
                              "only: without one it is skipped (check/render say so). p1..p8 take keyframes";
            if (!only.isEmpty() && d.id == QLatin1String(Picture::Custom::kFilterId))
                o["allowed_filters"] = QJsonArray::fromStringList(Picture::Custom::allowedFilters());
        }
        if (only.isEmpty()) {
            QJsonArray keys;
            for (const EffectParam& p : d.params)
                if (!p.sparse) keys << p.name(); // grade windows: `help edit --op window`
            o["params"] = keys;
        } else {
            static const char* types[] = {"number", "color", "path", "boolean", "choice", "text"};
            QJsonArray params;
            for (const EffectParam& p : d.params) {
                if (p.sparse) continue;
                QJsonObject po{{"key", p.name()}, {"label", p.label}, {"type", types[p.type]}};
                if (!p.alias.isEmpty()) po["stored_as"] = p.key; // the project file's key (also accepted)
                if (p.type == EffectParam::Double) {
                    po["min"] = p.min;
                    po["max"] = p.max;
                }
                if (p.type == EffectParam::Choice) po["choices"] = QJsonArray::fromStringList(p.choices);
                if (p.anim != AnimParam::Count) po["animatable"] = true;
                if (p.analysis) po["analysis"] = true; // changing it means a new analysis pass
                po["default"] = p.type == EffectParam::Color ? QJsonValue(p.defaultValue.value<QColor>().name())
                                                             : QJsonValue::fromVariant(p.defaultValue);
                if (!p.description.isEmpty()) po["description"] = p.description;
                params << po;
            }
            o["params"] = params;
            if (!d.description.isEmpty()) o["description"] = d.description;
        }
        list << o;
    }
    if (list.isEmpty() && !only.isEmpty()) fail("NOT_FOUND", "no effect " + only);
    if (!only.isEmpty() || category != EffectCategory::None || kind == "effects") return {{"effects", list}};
    const QJsonArray luts = assetsJson(EffectFolders::builtinLuts() + EffectFolders::userLuts(), EffectFolders::LutPrefix);
    if (kind == "luts") return {{"luts", luts}};
    QJsonArray types;
    for (const auto& t : kTransitionTypes) types << t.id;
    const QJsonArray lumas =
        assetsJson(EffectFolders::builtinTransitions() + EffectFolders::userTransitions(), "luma:");
    if (kind == "transitions") return {{"transition_types", types}, {"lumas", lumas}};
    // Accents on hits (op 'accent'): what each preset does, so a model picks one instead of writing keyframes
    QJsonArray accents;
    for (const Accents::Preset& p : Accents::presets())
        accents << QJsonObject{{"preset", p.id}, {"description", p.description}};
    // What only the compositing graph does (blend modes, masks, tracking …): named here too, or an AI that reads this
    // list alone takes it for missing
    QJsonArray nodes;
    for (const Picture::Comp::NodeType& n : Picture::Comp::all()) nodes << n.id;
    const Picture::Comp::NodeType* merge = Picture::Comp::find("merge");
    const EffectParam* mode = merge ? merge->param("mode") : nullptr;
    const QJsonObject compositing{
        {"nodes", nodes},
        {"blend_modes", QJsonArray::fromStringList(mode ? mode->choices : QStringList())},
        {"note", "node kinds of the edit ops 'comp' and 'node' (inputs and values: kind:'nodes'; ready graphs: "
                 "kind:'recipes'); blend_modes = value 'mode' of node 'merge'"}};
    return {{"effects", list},
            {"compositing", compositing},
            {"luts", luts},
            {"transition_types", types},
            {"lumas", lumas},
            {"presets", assetsJson(EffectFolders::builtinPresets() + EffectFolders::userPresets(), Presets::Prefix)},
            {"accents", accents},
            {"sounds", sfxSounds()}};
}

QString presetHelp()
{
    QStringList names;
    for (const RenderPreset& p : RenderPresets::all())
        names << (p.id.isEmpty() ? "'" + p.name + "'" : QString("%1 ('%2')").arg(p.id, p.name));
    return "Deliver preset of the app by id or name (other parameters override it): " + names.join(", ")
           + ". youtube-shorts / instagram-reels / tiktok (also 'shorts', 'reels'): 1080x1920 H.264 web quality, the "
             "timeline's frame rate up to 60 fps, AAC 48 kHz; run `check` with the same platform first (length "
             "limit, -14 LUFS, true peak)";
}

// The running app: state (playhead, selection …) and control (play, seek, select, undo, save, open, proxies, cleaning
// up proxy files)
QJsonObject cmdApp(const QJsonObject& a, Context&)
{
    LiveHost* h = Live::host();
    if (!h) fail("NO_APP", "the project is not open in the schneidi app (start it and open the project, or use \"@app\")");
    Project* p = h->liveProject();
    const QString action = a["action"].toString().trimmed().toLower();
    QJsonObject o;
    if (action == "state") {
    } else if (action == "seek") {
        if (!a.contains("at")) fail("BAD_ARGUMENT", "seek needs 'at' (a time)");
        h->liveSeek(parseTime(a["at"], p->format(), "at"));
    } else if (action == "play" || action == "stop") {
        if (a.contains("at")) h->liveSeek(parseTime(a["at"], p->format(), "at"));
        h->livePlay(action == "play");
    } else if (action == "select") {
        QSet<int> ids;
        for (const QJsonValue& v : a["clips"].toArray()) {
            const int id = v.toVariant().toInt();
            if (!TimelineOps::findClip(p->timeline(), id))
                fail("NOT_FOUND",
                     QString("no clip with id %1 in the open timeline (%2)").arg(id).arg(clipIdsHint(p->timeline())));
            ids.insert(id);
        }
        h->liveSelection()->set(ids);
    } else if (action == "page") {
        // The app's page (the bar at the bottom): a hidden page shows while it is the current one
        const QString page = a["page"].toString().trimmed().toLower();
        if (page.isEmpty()) fail("BAD_ARGUMENT", "page needs 'page': media, edit, comp, color, studio, direct or deliver");
        if (!h->liveShowPage(page))
            fail("BAD_ARGUMENT", "page: one of media, edit, comp, color, studio, direct, deliver (not '" + page + "')");
    } else if (action == "undo" || action == "redo") {
        QUndoStack* u = p->undoStack();
        const bool undo = action == "undo";
        if (undo ? !u->canUndo() : !u->canRedo()) fail("NOTHING_TO_DO", "nothing to " + action);
        o[undo ? "undone" : "redone"] = undo ? u->undoText() : u->redoText();
        undo ? u->undo() : u->redo();
    } else if (action == "save") {
        // A new file only for a project that was never saved (Save As of the user's project stays the user's)
        QString path;
        if (a.contains("path")) {
            path = absolute(a["path"].toString());
            if (QFileInfo(path).suffix() != ProjectFile::Extension) path += QString(".%1").arg(ProjectFile::Extension);
            const QString current = h->liveProjectPath();
            if (!current.isEmpty() && QFileInfo(path).absoluteFilePath() != QFileInfo(current).absoluteFilePath())
                fail("BAD_ARGUMENT", "the project already has a file (" + current
                                         + "); 'path' is only for a project that was never saved");
            if (current.isEmpty() && QFileInfo::exists(path)) fail("EXISTS", "there is a file already: " + path);
        }
        QString error;
        if (!h->liveSave(path, &error)) fail("SAVE_FAILED", error);
        o["saved"] = h->liveProjectPath();
    } else if (action == "proxies") {
        QStringList files;
        for (const QJsonValue& v : a["files"].toArray()) files << v.toString();
        if (files.isEmpty())
            for (const MediaInfo& m : p->media())
                if (m.hasVideo && !m.isImage) files << m.path;
        if (a["generate"].toBool(true)) h->liveGenerateProxies(files);
        QJsonArray list;
        for (const QString& f : files) {
            QJsonObject st = h->liveProxyState(f);
            st["file"] = f;
            list << st;
        }
        o["proxies"] = list;
    } else if (action == "render_cache") {
        // The preview's render cache (Playback > Render Cache): mode and/or pause until the next change
        const QString mode = a["mode"].toString().trimmed().toLower();
        if (!mode.isEmpty() && mode != "off" && mode != "smart" && mode != "user")
            fail("BAD_ARGUMENT", "render_cache: mode must be off, smart or user");
        if (mode.isEmpty() && !a.contains("pause"))
            fail("BAD_ARGUMENT", "render_cache needs 'mode' and/or 'pause' (true pauses, false resumes)");
        h->liveRenderCacheControl(mode, a["pause"].toBool());
    } else if (action == "clean_proxies") {
        // Proxy files neither the app's project (unsaved changes included) nor a recent project needs
        // (engine/ProxyCleanup): listed, deleted only with delete:true
        const QStringList keep =
            ProxyCleanup::projectMedia(p->data()) + ProxyCleanup::mediaOfProjects(ProxyCleanup::recentProjects());
        const QStringList busy{h->liveProxyWriting()};
        const ProxyCleanup::Plan plan = ProxyCleanup::plan(keep, busy);
        QJsonArray files;
        for (const ProxyCleanup::Item& it : plan.items) {
            QJsonObject f{{"file", it.file}, {"reason", ProxyCleanup::reasonId(it.reason)}, {"bytes", it.bytes}};
            if (!it.original.isEmpty()) f["original"] = it.original;
            files << f;
        }
        o["files"] = files;
        o["bytes"] = plan.bytes;
        o["kept"] = plan.kept;
        o["kept_bytes"] = plan.keptBytes;
        if (a["delete"].toBool()) o["freed_bytes"] = ProxyCleanup::apply(plan, busy);
        else o["dry_run"] = true;
    } else if (action == "settings" || action == "set") {
        // The app's command index (core/CommandIndex.h): the same search as its command palette (Ctrl+K)
        const QVector<CommandIndex::Entry> entries = h->liveCommands();
        const auto hitJson = [](const CommandIndex::Entry& e) {
            QJsonObject j{{"id", e.id}, {"name", e.name}, {"kind", CommandIndex::kindId(e.kind)}, {"where", e.where},
                          {"settable", e.settable}};
            if (!e.value.isEmpty()) j["value"] = e.value;
            if (e.kind == CommandIndex::Kind::Toggle) j["values"] = QJsonArray{"on", "off"};
            if (e.kind == CommandIndex::Kind::Choice) {
                QJsonArray values;
                for (const CommandIndex::Choice& c : e.choices) values << c.value;
                j["values"] = values;
            }
            if (e.kind == CommandIndex::Kind::Number) {
                j["min"] = e.min;
                j["max"] = e.max;
            }
            if (!e.enabled) j["enabled"] = false;
            return j;
        };
        const auto hitsJson = [&](const QVector<CommandIndex::Hit>& hits) {
            QJsonArray list;
            for (const CommandIndex::Hit& hit : hits) list << hitJson(entries[hit.index]);
            return list;
        };
        if (action == "settings") {
            const QString find = a["find"].toString().trimmed();
            if (find.isEmpty()) fail("BAD_ARGUMENT", "settings needs 'find': words of what to look for");
            o["hits"] = hitsJson(CommandIndex::search(entries, find, 5));
        } else {
            const QString id = a["id"].toString().trimmed();
            if (id.isEmpty()) fail("BAD_ARGUMENT", "set needs 'id' (from app action=settings find=...)");
            if (CommandIndex::find(entries, id) < 0) {
                QStringList near;
                for (const CommandIndex::Hit& hit : CommandIndex::nearest(entries, id, 5))
                    near << QString("%1 (%2)").arg(entries[hit.index].id, entries[hit.index].name);
                fail("NOT_FOUND", "no setting or command '" + id + "'"
                                      + (near.isEmpty() ? QString("; look with app action=settings find=...")
                                                        : "; nearest: " + near.join(", ")));
            }
            QJsonObject result;
            QString code, error;
            if (!h->liveSetCommand(id, a["value"].toVariant().toString(), &result, &code, &error))
                fail(code.isEmpty() ? QString("FAILED") : code, error);
            o["set"] = result;
        }
    } else if (action == "open") {
        // Like the user's `schneidi <file>`: a project file opens (never over unsaved changes), media come into the
        // pool and are selected, the window comes to the front
        QStringList projects, media;
        for (const QJsonValue& v : a["files"].toArray()) {
            const QString f = absolute(v.toString());
            if (!QFileInfo(f).isFile()) fail("NOT_FOUND", "no such file: " + f);
            (QFileInfo(f).suffix() == QLatin1String(ProjectFile::Extension) ? projects : media) << f;
        }
        if (projects.isEmpty() && media.isEmpty())
            fail("BAD_ARGUMENT", "open needs 'files': a .schneidi project and/or media files");
        if (projects.size() > 1) fail("BAD_ARGUMENT", "open takes one project file at a time");
        QString error;
        if (!projects.isEmpty()) {
            // trust_custom_code: the user is asked about its filter chains/shaders first (core/CodeTrust.h)
            ProjectData d;
            if (a["trust_custom_code"].toBool() && ProjectFile::load(projects.first(), &d, nullptr)
                && !h->liveAskTrust(d, projects.first()))
                o["notes"] = QJsonArray{"trust_custom_code: the user did not allow the custom code; it stays skipped"};
            if (!h->liveOpen(projects, false, &error)) fail("OPEN_FAILED", error);
            o["opened"] = h->liveProjectPath();
        }
        if (!media.isEmpty()) {
            {
                Session s(QString(Live::AppProject), Session::Access::Write);
                for (const QString& f : media) s.media(f); // into the pool; throws for a file that cannot be read
            }
            if (!h->liveOpen(media, false, &error)) fail("OPEN_FAILED", error);
            QJsonArray list;
            for (const QString& f : media) list << f;
            o["media"] = list;
        }
    } else {
        fail("BAD_ARGUMENT", "action must be state, seek, play, stop, select, page, undo, redo, save, open, proxies, "
                             "render_cache, clean_proxies, settings or set");
    }
    o["app"] = Live::appState(h);
    return o;
}

} // namespace Cli::detail
