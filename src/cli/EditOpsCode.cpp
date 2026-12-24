// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli edit operation for code clips (0.30): op 'code' places a clip whose picture a small script draws
// (engine/picture/CodeScene.h) or changes one: script, parameter values, pictures, seed. The script is tried before the
// edit is done: an error comes back with its line. What `info` shows of a code clip is codeJson.
#include "cli/CommandsDetail.h"
#include "cli/Live.h"

#include "core/CodeTiming.h"
#include "core/CodeTrust.h"
#include "core/TimelineOps.h"
#include "engine/picture/CodeScene.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <functional>

namespace Cli::detail {

namespace {

using namespace Picture;

QJsonArray paramsJson(const QVector<CodeScene::Param>& params, const QMap<QString, QVariant>& values)
{
    QJsonArray out;
    for (const CodeScene::Param& p : params) {
        QJsonObject o{{"name", p.name}, {"type", p.type}, {"default", QJsonValue::fromVariant(p.value)}};
        if (!p.label.isEmpty()) o["label"] = p.label;
        if (p.max > p.min) {
            o["min"] = p.min;
            o["max"] = p.max;
        }
        if (values.contains(p.name)) o["value"] = QJsonValue::fromVariant(values.value(p.name));
        out << o;
    }
    return out;
}

void setValues(CodeStyle& code, const QJsonObject& values, const QVector<CodeScene::Param>& params, bool known)
{
    for (auto it = values.begin(); it != values.end(); ++it) {
        const QJsonValue v = it.value();
        if (v.isNull()) { // back to the script's default
            code.values.remove(it.key());
            continue;
        }
        if (!v.isDouble() && !v.isString() && !v.isBool()) fail("BAD_ARGUMENT", QString("values.%1 must be a number, text, color or bool").arg(it.key()));
        if (known) {
            const auto p = std::find_if(params.cbegin(), params.cend(), [&](const CodeScene::Param& q) { return q.name == it.key(); });
            if (p == params.cend()) {
                QStringList names;
                for (const CodeScene::Param& q : params) names << q.name;
                fail("BAD_ARGUMENT", names.isEmpty() ? QString("values.%1: the script declares no params (const params = {%1: …})").arg(it.key())
                                                     : QString("values.%1: the script has no such param, only: %2").arg(it.key(), names.join(", ")));
            }
            const bool fits = p->type == "number" ? v.isDouble() : p->type == "bool" ? v.isBool() : v.isString();
            if (!fits) fail("BAD_ARGUMENT", QString("values.%1 must be a %2").arg(it.key(), p->type));
            if (p->type == "color") colorOf(v, "values." + it.key());
            if (p->type == "number" && p->max > p->min && (v.toDouble() < p->min || v.toDouble() > p->max))
                fail("BAD_ARGUMENT", QString("values.%1 must be %2..%3").arg(it.key()).arg(p->min).arg(p->max));
        }
        code.values[it.key()] = v.toVariant();
    }
}

// The words and beats the script will find: the clip as the op places it, on a copy of the timeline
CodeTimesRef timesAt(Session& s, const CodeStyle& code, const Clip* old, int start, int frames)
{
    Timeline tl = s.project.timeline();
    Clip c;
    if (old) c = *old;
    c.kind = ClipKind::Title;
    c.title.kind = TitleKind::Code;
    c.title.code = code;
    c.id = -1;
    c.start = start;
    c.out = c.in + frames - 1;
    if (old)
        for (Track& t : tl.video) t.clips.removeIf([&](const Clip& x) { return x.id == old->id; });
    tl.video << Track{TrackKind::Video};
    tl.video.last().clips << c;
    return CodeTiming::timesOf(tl, s.project.media(), s.format().rate.fps(), c.id);
}

// How many there are (never the words themselves: they are other people's text), and how to get them
void noteTimes(QJsonObject& note, const CodeStyle& code)
{
    const int words = int(code.times.data->words.size()), beats = int(code.times.data->beats.size());
    note["words"] = words;
    note["beats"] = beats;
    static const QRegularExpression usesWords("\\.words\\b|\\bsince\\s*\\("), usesBeats("\\.beats\\b|\\bpulse\\s*\\(");
    if (words == 0 && code.source.contains(usesWords))
        note["words_hint"] = "no word times under this clip: run `transcribe` with source = the project, apply:true and captions:\"karaoke\" "
                             "(or readable:true), the script then has them without another edit (not wanted in the picture: op track, ST1, enabled:false)";
    if (beats == 0 && code.source.contains(usesBeats))
        note["beats_hint"] = "no beats under this clip: run `beats` with file = the song's file (the whole file, no from/to), then "
                             "this op again with only clip";
}

void opCode(Session& s, const QJsonObject& op)
{
    if (!CodeScene::available())
        fail("NOT_AVAILABLE", "this build of schneidi has no script engine (built without Qt6Qml): code clips cannot be drawn here");
    const bool created = !op.contains("clip");
    if (op.contains("code") && op.contains("file")) fail("BAD_ARGUMENT", "give code (the script itself) or file (a .js file), not both");
    const ProjectFormat f = s.format();
    CodeStyle code;
    if (!created) {
        const Clip& c = clipOf(s, op);
        if (!c.isTitle() || !c.title.isCode()) fail("BAD_ARGUMENT", QString("clip %1 is not a code clip").arg(c.id));
        code = c.title.code;
    }
    if (op.contains("code")) {
        if (!op.value("code").isString()) fail("BAD_ARGUMENT", "code is the script as text");
        code.source = op.value("code").toString();
    } else if (op.contains("file")) {
        const QString path = absolute(op.value("file").toString());
        QFile file(path);
        if (!QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly)) fail("NOT_FOUND", QString("script file not found: '%1'").arg(op.value("file").toString()));
        if (file.size() > 500000) fail("BAD_ARGUMENT", "the script file is larger than 500 KB");
        code.source = QString::fromUtf8(file.readAll()).replace("\r\n", "\n");
    } else if (created) {
        fail("BAD_ARGUMENT", "a new code clip needs code: \"function draw(ctx, t, w, h, input) { … }\" (guide topic code)");
    }
    if (code.source.trimmed().isEmpty()) fail("BAD_ARGUMENT", "code is empty");
    if (op.contains("seed")) code.seed = int(numberOf(op, "seed", -1e9, 1e9));
    if (op.contains("images")) {
        if (!op.value("images").isObject()) fail("BAD_ARGUMENT", "images is {name: picture file}, the names drawImage uses");
        const QJsonObject images = op.value("images").toObject();
        for (auto it = images.begin(); it != images.end(); ++it) {
            if (it.value().isNull()) {
                code.images.remove(it.key());
                continue;
            }
            const QString path = it.value().toString().isEmpty() ? QString() : absolute(it.value().toString());
            if (path.isEmpty() || !QFileInfo(path).isFile())
                fail("NOT_FOUND", QString("images.%1: picture file not found: '%2'").arg(it.key(), it.value().toString()));
            code.images[it.key()] = path;
        }
    }
    int at = -1, length = 0;
    if (op.contains("at") || op.contains("from")) at = timeOf(s, op, op.contains("at") ? "at" : "from");
    if (op.contains("duration")) length = timeOf(s, op, "duration");
    if (op.contains("until")) {
        length = timeOf(s, op, "until") - (at >= 0 ? at : created ? 0 : clipOf(s, op).start);
        if (length <= 0) fail("BAD_ARGUMENT", "until must lie after from/at");
    }
    if ((op.contains("duration") || op.contains("until")) && length <= 0) fail("BAD_ARGUMENT", "duration must be at least one frame");
    TrackRef ref;
    if (!created) {
        if (op.contains("track")) fail("BAD_ARGUMENT", "track is for a new code clip; op 'move' puts clip on another track");
        const Timeline& tl = s.project.timeline();
        TimelineOps::findClip(tl, clipOf(s, op).id, &ref);
        if (tl.tracks(ref.kind)[ref.index].locked) fail("FAILED", trackName(ref) + " is locked");
    }
    keepBeats(s.project, true);
    const Clip* old = created ? nullptr : &clipOf(s, op);
    const int frames = length > 0 ? length : old ? old->length() : 5 * s.project.fps();
    checkFrameLimit(qint64(at >= 0 ? at : old ? old->start : 0) + frames, "code clip");

    // The caller's own code runs; someone else's sent back unchanged (or only its values set) stays unrun until trusted
    const bool given = op.contains("code") || op.contains("file");
    const bool trusted = given ? CodeTrust::trustWrittenScript(code.source, s.project.data()) : CodeTrust::isScriptTrusted(code.source);
    QVector<CodeScene::Param> params;
    if (trusted) {
        CodeScene::Outcome outcome;
        if (old) CodeScene::retry(old->id);
        params = CodeScene::params(code.source, &outcome);
        if (!outcome.ok) fail("BAD_ARGUMENT", "the script does not run: " + outcome.text());
        // Values of params a new script no longer has go
        for (const QString& name : code.values.keys())
            if (std::none_of(params.cbegin(), params.cend(), [&](const CodeScene::Param& p) { return p.name == name; })) code.values.remove(name);
    }
    if (op.contains("values")) {
        if (!op.value("values").isObject()) fail("BAD_ARGUMENT", "values is {param: value}, null = the script's default");
        setValues(code, op.value("values").toObject(), params, trusted);
    }
    QJsonObject note;
    CodeStyle tried = code;
    tried.times = timesAt(s, code, old, at >= 0 ? at : old ? old->start : 0, frames);
    if (trusted) {
        const double fps = f.rate.fps(), from = old ? old->in / fps : 0;
        const CodeScene::Report r = CodeScene::check(tried, f, from, frames / fps, CodeScene::readImages(code, true),
                                                       Live::host() ? CodeScene::kAppBudget : 0); // in the app its window waits
        if (!r.outcome.ok) fail("BAD_ARGUMENT", QString("the script fails at %1 s: %2").arg(r.at, 0, 'f', 2).arg(r.outcome.text()));
        note["ms_per_frame"] = std::round(r.msPerFrame * 10) / 10;
        if (!params.isEmpty()) note["params"] = paramsJson(params, code.values);
        if (r.tried < frames / fps) {
            note["tried_s"] = std::round(r.tried * 10) / 10;
            note["tried_hint"] = "the script is slow: only the clip's start up to there was tried, look at the rest with `frames` "
                                 "(ms_per_frame may be that of the first pictures, later ones can be faster)";
        }
        if (r.empty) note["warning"] = "nothing is drawn in any picture tried";
        QJsonArray still;
        for (const auto& [a, b] : r.still) still << QString("%1-%2s").arg(a, 0, 'f', 1).arg(b, 0, 'f', 1);
        if (!still.isEmpty() && !r.empty) {
            note["still"] = still;
            note["hint"] = "nothing changes there for more than a second: let something happen every 0.5-1 s (guide topic code)";
        }
    } else {
        note["untrusted"] = true;
        note["hint"] = "the script is someone else's and does not run until the user allows it (trust_custom_code)";
    }
    noteTimes(note, tried);

    int id = 0;
    if (created) {
        const int track = op.contains("track") ? parseTrack(op.value("track")) : -1;
        const QHash<int, Clip> before = clipsIn(s, track, std::max(0, at), std::max(0, at) + frames);
        s.selection.clear();
        s.editor.addTitle(std::max(0, at), track, length, TitleKind::Code, [&](Clip& c) { c.title.code = code; });
        if (s.selection.ids().isEmpty()) fail("FAILED", "could not place the code clip (locked track?)");
        id = *s.selection.ids().begin();
        noteOverwritten(s, id, before);
    } else {
        id = old->id;
        const QHash<int, Clip> before = clipsIn(s, ref.index, at >= 0 ? at : old->start, (at >= 0 ? at : old->start) + frames);
        // Each step overwrites what it covers: shorter first, longer once it is at its place
        const int start = old->start, was = old->length(); // (`old` is gone after the first edit)
        if (length > 0 && length < was) s.editor.setTitleLength(id, length);
        if (at >= 0 && at != start) s.editor.moveClips({id}, at - start, TrackKind::Video, 0);
        if (length > was) s.editor.setTitleLength(id, length);
        s.editor.modifyClips({id}, "Code clip", [&](Clip& c) { c.title.code = code; });
        noteOverwritten(s, id, before);
    }
    note["code"] = id;
    s.notes << note;
}

} // namespace

QJsonObject codeJson(const TitleStyle& t)
{
    QJsonObject o{{"code", t.code.source}};
    if (t.code.seed != 1) o["seed"] = t.code.seed;
    if (!t.code.values.isEmpty()) o["values"] = QJsonObject::fromVariantMap(t.code.values);
    QJsonObject images;
    for (auto it = t.code.images.cbegin(); it != t.code.images.cend(); ++it) images[it.key()] = it.value();
    if (!images.isEmpty()) o["images"] = images;
    if (!Picture::CodeScene::available()) {
        o["available"] = false;
        return o;
    }
    if (!CodeTrust::isScriptTrusted(t.code.source)) {
        o["untrusted"] = true;
        return o;
    }
    Picture::CodeScene::Outcome outcome;
    const QVector<Picture::CodeScene::Param> params = Picture::CodeScene::params(t.code.source, &outcome);
    if (!outcome.ok) o["error"] = outcome.text();
    else if (!params.isEmpty()) o["params"] = paramsJson(params, t.code.values);
    return o;
}

QString codeClipError(const Clip& c, const ProjectFormat& f)
{
    const CodeScene::Images images = CodeScene::readImages(c.title.code, false); // gone: the render has no picture either
    const double fps = f.rate.fps();
    const CodeScene::Report r = CodeScene::check(c.title.code, f, c.in / fps, c.length() / fps, images);
    return r.outcome.ok ? QString() : r.outcome.text();
}

void forgetCodeErrors(const Timeline& tl)
{
    const auto scan = [](const Timeline& t) {
        for (const Track& track : t.video)
            for (const Clip& c : track.clips)
                if (c.isTitle() && c.title.isCode()) CodeScene::retry(c.id);
    };
    scan(tl);
    if (tl.nested)
        for (const Timeline& t : *tl.nested) scan(t);
}

QJsonArray codeErrorsJson(const Timeline& tl, bool file)
{
    QJsonArray out;
    QSet<int> seen; // the open timeline can be among the nested ones too
    const auto scan = [&](const Timeline& t) {
        for (const Track& track : t.video)
            for (const Clip& c : track.clips)
                if (c.isTitle() && c.title.isCode() && !seen.contains(c.id))
                    if (const Picture::CodeScene::Outcome o = file ? Picture::CodeScene::lastFileError(c.id)
                                                                   : Picture::CodeScene::lastError(c.id, c.title.code); !o.ok) {
                        seen << c.id;
                        out << QJsonObject{{"clip", c.id}, {"error", o.text()}};
                    }
    };
    scan(tl);
    if (tl.nested)
        for (const Timeline& t : *tl.nested) scan(t);
    return out;
}

void addCodeOps(QVector<OpDef>& ops)
{
    ops << OpDef{"code",
                 "{op:'code', code?|file?, clip?, at?|from?, duration?|until?, track?, values?, images?, seed?}",
                 "new clip whose picture a script draws (JavaScript, Canvas-2D commands: animated diagrams, cards, "
                 "counters, timelines, icons; 5s on a free track above) or with clip: change one. Read guide topic "
                 "'code' first: commands, helpers, four example scenes",
                 "code: the script as text (or file: a .js file) with function draw(ctx, t, w, h, input). It draws the "
                 "picture of the moment t (seconds since the clip's start) into w x h pixels of the timeline format; "
                 "every picture starts empty (transparent) and must depend on t alone: nothing is kept between "
                 "pictures. ctx = the usual Canvas-2D commands (paths, gradients, text, shadowBlur, clip, "
                 "globalCompositeOperation, drawImage). Helpers: clamp, lerp, progress(t, start, length), ease, "
                 "spring, random, noise. const params = {title: \"Hello\", count: {type:'number', default:3, min:1, "
                 "max:9}, tint: \"#ffcc00\", on: true} declares values the script reads as input.title …; values: "
                 "{title: \"Bye\"} sets them for this clip (null = back to the default), so one script serves several "
                 "clips. input.duration = the clip's end in seconds, input.fps, input.seed. "
                 "input.words [{text, start, end}] = the speech under the clip, input.beats [{t, strong}] = the music's "
                 "beats, in seconds of t, following the timeline (the note counts them: words, beats); since('word') = "
                 "seconds since it was said, pulse() = 1 on a beat, falling to 0. images: {logo: "
                 "\"/path/logo.png\"} = picture files for ctx.drawImage(\"logo\", x, y, w, h), ctx.imageSize(\"logo\") = {width, height} (null removes one); no other file and no network "
                 "is reachable. seed: another row of random()/noise(). The script is tried over the whole clip before "
                 "the edit is done: an error comes back with its line and nothing changes. The answer's note has "
                 "ms_per_frame, params, still = times in which nothing changes for over a second, and tried_s when a slow "
                 "script was tried only that far. Scale, move, "
                 "fade it like any title (transform, transition, fade). Look at it with `frames` (several times!). "
                 "`info` lists it under clip.code in the same form.",
                 opCode};
}

} // namespace Cli::detail
