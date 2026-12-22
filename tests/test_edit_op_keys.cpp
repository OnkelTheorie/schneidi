// SPDX-License-Identifier: AGPL-3.0-only
// Edit ops: unknown keys inside nested objects are rejected with the path and nearest-key hint,
// valid nested input and pass-back command outputs work, pass-through objects stay open,
// every documented key (incl. former moreKeys) is covered by help, and `help edit --op <name>` lists nested_keys.
#include "check.h"
#include "timeline_guard.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"

#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cstdio>

namespace {

QString g_path;

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString messageOf(const QString& name, const QJsonObject& raw)
{
    try {
        run(name, raw);
        return {};
    } catch (const Cli::Error& e) {
        return e.code + ": " + e.message;
    }
}

QString editError(const QJsonArray& ops)
{
    return messageOf("edit", {{"project", g_path}, {"ops", ops}});
}

bool editOk(const QJsonArray& ops, bool dryRun = true)
{
    QJsonObject args{{"project", g_path}, {"ops", ops}};
    if (dryRun) args["dry_run"] = true;
    try {
        const QJsonObject r = run("edit", args);
        return r.contains("changes") && r["saved"].toBool() == !dryRun && r["ops"].toInt() == ops.size();
    } catch (const Cli::Error& e) {
        std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
        return false;
    }
}

QString fakeMedia() { return QFileInfo("/x/a.mp4").absoluteFilePath(); }

void writeProject()
{
    Project p;
    ProjectData d;
    d.format.width = 320;
    d.format.height = 180;
    d.format.rate = FrameRate{25, 1};
    TimelineOps::ensureTracks(d.timeline, TrackKind::Video, 2);
    TimelineOps::ensureTracks(d.timeline, TrackKind::Audio, 2);
    p.load(d);
    p.addMedia({fakeMedia(), "a.mp4", 200, true, true, false});
    p.edit("setup", [&](Timeline& tl) {
        Clip v;
        v.id = p.newClipId();
        v.mediaPath = fakeMedia();
        v.start = 0;
        v.in = 0;
        v.out = 99;
        v.linkId = p.newLinkId();
        Clip a = v;
        a.id = p.newClipId();
        tl.video[0].clips << v;
        tl.audio[0].clips << a;
    });
    QString err;
    CHECK(ProjectFile::save(p.data(), g_path, &err));
}

QString saved()
{
    ProjectData d;
    QString err;
    CHECK(ProjectFile::load(g_path, &d, &err));
    CHECK_TIMELINE(d.timeline);
    return Check::dump(d.timeline);
}

void expectNestedError(const QJsonObject& op, const QString& pathPrefix, const QString& badKey,
                       const QString& suggestion = {})
{
    const QString msg = editError(QJsonArray{op});
    const QString want = pathPrefix + ": unknown key '" + badKey + "'";
    const QString details = QString("; details: help {command:'edit', op:'%1'}").arg(op["op"].toString());
    const bool ok = msg.startsWith("BAD_ARGUMENT") && msg.contains(want) && msg.contains(details)
                    && (suggestion.isEmpty() || msg.contains("use '" + suggestion + "'"));
    if (!CHECK(ok))
        std::printf("       expected '%s'%s + '%s', got: %s\n", qPrintable(want),
                    suggestion.isEmpty() ? "" : qPrintable(" + use '" + suggestion + "'"),
                    qPrintable(details), qPrintable(msg));
}

void expectMustBeObject(const QJsonObject& op, const QString& pathPrefix)
{
    const QString msg = editError(QJsonArray{op});
    const QString want = pathPrefix + ": must be an object";
    if (!CHECK(msg.startsWith("BAD_ARGUMENT") && msg.contains(want)))
        std::printf("       expected '%s', got: %s\n", qPrintable(want), qPrintable(msg));
}

QJsonObject opHelp(const QString& name)
{
    const QJsonObject r = run("help", {{"command", "edit"}, {"op", name}});
    return r["commands"][0]["ops"][0].toObject();
}

bool hasNestedKeys(const QJsonObject& helpObj, const QString& path, const QStringList& expected)
{
    const QJsonObject nested = helpObj["nested_keys"].toObject();
    if (!nested.contains(path)) return false;
    QStringList got;
    for (const QJsonValue& v : nested[path].toArray()) got << v.toString();
    for (const QString& k : expected)
        if (!got.contains(k)) return false;
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("edit_op_keys");
    QTemporaryDir dir;
    g_path = dir.filePath("t.schneidi");

    // ---- 1. Every non-private key in editOpKeys is documented in the op's help texts or global editRules ----
    {
        const QString rules = Cli::detail::editRules();
        CHECK(rules.contains("clip") && rules.contains("linked"));
        for (const Cli::detail::OpDef& d : Cli::detail::editOps()) {
            if (d.usage.isEmpty()) continue; // alias op (disable, replace, ...) or hidden internal op (_direction)
            const QString combined = d.usage + "\n" + d.summary + "\n" + d.details;
            for (const QString& key : Cli::detail::editOpKeys(d.name)) {
                if (key == "op" || key == "file" || key == "path" || key == "why" || key.startsWith('_')) continue;
                if (key == "clip" || key == "linked") continue; // global clipIds/clipsOn rules in editRules()
                if (!CHECK(combined.contains(key)))
                    std::printf("       op %s: key '%s' is not mentioned in usage/summary/details\n",
                                qPrintable(d.name), qPrintable(key));
            }
        }
        // Specific former moreKeys decisions: documented AND still accepted by editOpKeys()
        CHECK(opHelp("append")["usage"].toString().contains("at?"));
        CHECK(Cli::detail::editOpKeys("append").contains("at"));
        CHECK(opHelp("keep")["details"].toString().contains("range:") && opHelp("keep")["details"].toString().contains("from/to"));
        for (const char* k : {"range", "from", "to"}) CHECK(Cli::detail::editOpKeys("keep").contains(k));
        CHECK(opHelp("duck")["usage"].toString().contains("replace") && opHelp("duck")["details"].toString().contains("replace:false"));
        CHECK(Cli::detail::editOpKeys("duck").contains("replace"));
        CHECK(opHelp("clean_voice")["usage"].toString().contains("tracks"));
        CHECK(Cli::detail::editOpKeys("clean_voice").contains("tracks"));
        CHECK(opHelp("subtitles")["usage"].toString().contains("track?"));
        CHECK(Cli::detail::editOpKeys("subtitles").contains("track"));
        CHECK(opHelp("clip_shape")["usage"].toString().contains("remove?"));
        CHECK(Cli::detail::editOpKeys("clip_shape").contains("remove"));
        for (const char* k : {"remove", "recipe", "with", "save_recipe", "description", "replace"})
            CHECK(Cli::detail::editOpKeys("comp").contains(k));
        for (const char* opName : {"trim", "speed_ramp", "track_node", "cutout_node"})
            CHECK(Cli::detail::editOpKeys(opName).contains("clips"));
        // snap_to_beat accepts 'linked' (matching editRules()): honored for how:'move', clear error for roll/slip
        CHECK(Cli::detail::editOpKeys("snap_to_beat").contains("linked"));
        writeProject();
        const QString rollLinked = editError(QJsonArray{QJsonObject{
            {"op", "snap_to_beat"}, {"how", "roll"}, {"linked", false}}});
        CHECK(rollLinked.startsWith("BAD_ARGUMENT") && !rollLinked.contains("unknown key")
              && rollLinked.contains("how:'move'"));
        const QString moveLinked = editError(QJsonArray{QJsonObject{
            {"op", "snap_to_beat"}, {"how", "move"}, {"linked", false}}});
        CHECK(!moveLinked.contains("unknown key") && !moveLinked.contains("how:'move'"));
        const QString rollLinkedTrue = editError(QJsonArray{QJsonObject{
            {"op", "snap_to_beat"}, {"how", "roll"}, {"linked", true}}});
        CHECK(!rollLinkedTrue.contains("unknown key") && !rollLinkedTrue.contains("how:'move'"));
    }

    // ---- 2. Unknown nested keys rejected per op family with path and nearest-key hint ----
    {
        writeProject();
        const QString before = saved();

        // Cut / ranges / relative time objects
        expectNestedError({{"op", "keep"},
                           {"media", "/x/a.mp4"},
                           {"ranges", QJsonArray{QJsonArray{0, 10}, QJsonArray{20, 30},
                                                 QJsonObject{{"form", 40}, {"to", 50}}}}},
                          "ranges[2]", "form", "from");
        expectNestedError({{"op", "keep"},
                           {"media", "/x/a.mp4"},
                           {"ranges", QJsonArray{QJsonObject{{"from", 0}, {"to", 10}, {"spede", 2}}}}},
                          "ranges[0]", "spede", "speed");
        expectNestedError({{"op", "delete_range"},
                           {"ranges", QJsonArray{QJsonArray{0, 5}, QJsonObject{{"form", 10}, {"to", 20}}}}},
                          "ranges[1]", "form", "from");
        expectNestedError({{"op", "align"},
                           {"events", QJsonArray{QJsonObject{{"media", "/x/a.mp4"}, {"source", "1s"}}}},
                           {"to", QJsonObject{{"frist", 0}, {"every", 0.5}}}},
                          "to", "frist", "first");
        expectNestedError({{"op", "align"},
                           {"events", QJsonArray{QJsonObject{{"media", "/x/a.mp4"}, {"source", "1s"}},
                                                 QJsonObject{{"media", "/x/a.mp4"}, {"srce", "2s"}}}},
                           {"to", QJsonArray{10, 20}}},
                          "events[1]", "srce", "source");
        expectNestedError({{"op", "split"}, {"at", QJsonObject{{"clip", 1}, {"ofset", "1s"}}}},
                          "at", "ofset", "offset");

        // Subtitles & captions
        expectNestedError({{"op", "subtitle"},
                           {"text", "Hi"},
                           {"at", 0},
                           {"style", QJsonObject{{"colour", "#ff0000"}}}},
                          "style", "colour", "color");
        expectNestedError({{"op", "subtitles"},
                           {"cues", QJsonArray{QJsonObject{{"from", 0}, {"to", 10}, {"text", "A"}},
                                               QJsonObject{{"from", 20}, {"to", 30}, {"txet", "B"}}}}},
                          "cues[1]", "txet", "text");
        expectNestedError({{"op", "subtitles"},
                           {"words", QJsonArray{QJsonObject{{"from", 0}, {"to", 10}, {"text", "A"}, {"extra", 1}}}}},
                          "words[0]", "extra");
        expectNestedError({{"op", "subtitles"},
                           {"cues", QJsonArray{QJsonObject{{"from", 0}, {"to", 20}, {"text", "Hi"}}}},
                           {"readable", QJsonObject{{"lines", 2}, {"line_char", 40}}}},
                          "readable", "line_char", "line_chars");
        expectNestedError({{"op", "captions"},
                           {"words", QJsonArray{QJsonObject{{"from", 0}, {"to", 10}, {"text", "Hi"}, {"spaker", 1}}}}},
                          "words[0]", "spaker", "speaker");

        // Audio: mixer compressor & eq/bands, track_volume/track_pan points
        expectNestedError({{"op", "mixer"}, {"track", "A1"}, {"compressor", QJsonObject{{"thresh", -20}}}},
                          "compressor", "thresh", "threshold_db");
        expectNestedError({{"op", "mixer"}, {"track", "A1"}, {"eq", QJsonObject{{"enabled", true}}}},
                          "eq", "enabled");
        expectNestedError({{"op", "mixer"},
                           {"track", "A1"},
                           {"eq", QJsonObject{{"bands", QJsonArray{QJsonObject{{"band", 3}, {"frequency", 2500}}}}}}},
                          "eq.bands[0]", "frequency", "freq");
        expectNestedError({{"op", "track_volume"},
                           {"track", "A1"},
                           {"points", QJsonArray{QJsonObject{{"at", 0}, {"db", 0}},
                                                 QJsonObject{{"at", 10}, {"volume", -6}}}}},
                          "points[1]", "volume");
        expectNestedError({{"op", "track_pan"},
                           {"track", "A1"},
                           {"points", QJsonArray{QJsonObject{{"at", 0}, {"db", -50}}}}},
                          "points[0]", "db");

        // Edit: title look/anim/scroll, speed_ramp points, smart_bin rules/fps/date
        expectNestedError({{"op", "title"}, {"text", "Hi"}, {"shadow", QJsonObject{{"x", 4}, {"blur", 6}}}},
                          "shadow", "blur");
        expectNestedError({{"op", "title"},
                           {"text", "Hi"},
                           {"gradient", QJsonObject{{"stops", QJsonArray{"#ffffff", "#000000"}}, {"angl", 45}}}},
                          "gradient", "angl", "angle");
        expectNestedError({{"op", "title"},
                           {"text", "Hi"},
                           {"gradient", QJsonObject{{"stops", QJsonArray{QJsonObject{{"at", 0}, {"color", "#ffffff"}},
                                                                         QJsonObject{{"at", 1}, {"colour", "#000000"}}}}}}},
                          "gradient.stops[1]", "colour", "color");
        expectNestedError({{"op", "title"}, {"text", "Hi"}, {"enter", QJsonObject{{"type", "pop"}, {"length", "0.3s"}}}},
                          "enter", "length", "duration");
        expectNestedError({{"op", "title"}, {"text", "Hi"}, {"scroll", QJsonObject{{"type", "roll"}, {"pause", true}}}},
                          "scroll", "pause");
        expectNestedError({{"op", "title"}, {"text", "Hi"}, {"text3d", QJsonObject{{"depth", 20}, {"rotX", 10}}}},
                          "text3d", "rotX", "rot_x");
        expectNestedError({{"op", "speed_ramp"},
                           {"clip", 1},
                           {"points", QJsonArray{QJsonObject{{"at", 25}, {"speed", 2}, {"ease", "in"}}}}},
                          "points[0]", "ease");
        expectNestedError({{"op", "smart_bin"}, {"name", "S"}, {"rules", QJsonObject{{"colour", QJsonArray{"red"}}}}},
                          "rules", "colour", "color");
        expectNestedError({{"op", "smart_bin"},
                           {"name", "S"},
                           {"rules", QJsonObject{{"fps", QJsonObject{{"min", 30}, {"mxa", 60}}}}}},
                          "rules.fps", "mxa", "max");
        expectNestedError({{"op", "smart_bin"},
                           {"name", "S"},
                           {"rules", QJsonObject{{"date", QJsonObject{{"from", "2026-01-01"}, {"until", "2026-12-31"}}}}}},
                          "rules.date", "until");

        // Look: color wheels, color curves, keyframe keys
        expectNestedError({{"op", "color"}, {"clips", QJsonArray{1}}, {"lift", QJsonObject{{"q", 0.2}}}},
                          "lift", "q");
        {
            const QString msg = editError(QJsonArray{
                QJsonObject{{"op", "color"}, {"clips", QJsonArray{1}},
                            {"curves", QJsonObject{{"hue_stat", QJsonArray{QJsonArray{0, 0.5}, QJsonArray{1, 0.5}}}}}}});
            CHECK(msg.startsWith("BAD_ARGUMENT") && msg.contains("curves: unknown curve 'hue_stat'")
                  && msg.contains("use 'hue_sat'") && msg.contains("; details: help {command:'edit', op:'color'}"));
        }
        expectNestedError({{"op", "keyframe"},
                           {"clips", QJsonArray{1}},
                           {"param", "opacity"},
                           {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 100}},
                                               QJsonObject{{"time", 20}, {"value", 50}}}}},
                          "keys[1]", "time", "at");

        // Multicam: angles, angle_cuts
        expectNestedError({{"op", "multicam"},
                           {"angles", QJsonArray{QJsonObject{{"name", "Cam1"}, {"file", QJsonArray{"/x/a.mp4"}}}}}},
                          "angles[0]", "file", "files");
        expectNestedError({{"op", "angle_cuts"}, {"cuts", QJsonArray{QJsonObject{{"at", 10}, {"angl", 1}}}}},
                          "cuts[0]", "angl", "angle");

        // Compositing: comp graph / nodes / links, node add / link
        expectNestedError({{"op", "comp"},
                           {"clips", QJsonArray{1}},
                           {"graph", QJsonObject{{"nodes", QJsonArray{}}, {"edge", QJsonArray{}}}}},
                          "graph", "edge");
        expectNestedError({{"op", "comp"},
                           {"clips", QJsonArray{1}},
                           {"graph", QJsonObject{{"nodes", QJsonArray{QJsonObject{{"id", 1}, {"type", "clip"}, {"pos", 0}}}}}}},
                          "graph.nodes[0]", "pos");
        expectNestedError({{"op", "comp"},
                           {"clips", QJsonArray{1}},
                           {"graph",
                            QJsonObject{{"nodes", QJsonArray{QJsonObject{{"id", 1}, {"type", "clip"}},
                                                             QJsonObject{{"id", 2}, {"type", "blur"}}}},
                                        {"links", QJsonArray{QJsonObject{{"from", 1}, {"to", 2}, {"in", "src"}}}}}}},
                          "graph.links[0]", "in");
        expectNestedError({{"op", "node"}, {"clip", 1}, {"add", QJsonObject{{"type", "blur"}, {"param", QJsonObject{}}}}},
                          "add", "param", "params");

        // Shape & draw
        expectNestedError({{"op", "shape"}, {"stroke", QJsonObject{{"color", "#ffffff"}, {"size", 5}}}},
                          "stroke", "size");
        expectNestedError({{"op", "shape"}, {"shadow", QJsonObject{{"x", 4}, {"blur", 8}}}},
                          "shadow", "blur");
        expectNestedError({{"op", "shape"}, {"follow", QJsonObject{{"clip", 1}, {"nod", 2}}}},
                          "follow", "nod", "node");
        expectNestedError({{"op", "draw"},
                           {"strokes", QJsonArray{QJsonObject{{"points", QJsonArray{0.1, 0.1, 0.5, 0.5}},
                                                              {"colr", "#ffffff"}}}}},
                          "strokes[0]", "colr", "color");
        expectNestedError({{"op", "draw"},
                           {"strokes", QJsonArray{QJsonArray{0.1, 0.1, 0.5, 0.5}}},
                           {"follow", QJsonObject{{"clip", 1}, {"nod", 2}}}},
                          "follow", "nod", "node");

        // Template fill, cut_pauses & storyboard
        expectNestedError({{"op", "fill"}, {"slot", "clip1"}, {"value", QJsonObject{{"file", "/x/a.mp4"}, {"form", "1s"}}}},
                          "value", "form", "from");
        expectNestedError({{"op", "cut_pauses"},
                           {"ranges", QJsonArray{QJsonObject{{"form", 10}, {"to", 20}}}}},
                          "ranges[0]", "form", "from");
        expectNestedError({{"op", "storyboard"},
                           {"lines", QJsonArray{QJsonObject{{"text", "Hi"}, {"media", "/x/a.mp4"}, {"acton", "1s"}}}}},
                          "lines[0]", "acton", "action");
        expectNestedError({{"op", "storyboard"},
                           {"lines", QJsonArray{QJsonObject{{"text", "Hi there"},
                                                            {"shots", QJsonArray{QJsonObject{{"media", "/x/a.mp4"}, {"acton", "1s"}}}}}}}},
                          "lines[0].shots[0]", "acton", "action");
        expectNestedError({{"op", "storyboard"},
                           {"lines", QJsonArray{QJsonObject{{"text", "Hi"},
                                                            {"media", "/x/a.mp4"},
                                                            {"sfx", QJsonArray{QJsonObject{{"sond", "hit"}}}}}}}},
                          "lines[0].sfx[0]", "sond", "sound");
        expectNestedError({{"op", "storyboard"},
                           {"lines", QJsonArray{QJsonObject{{"text", "Hi"}, {"media", "/x/a.mp4"}}}},
                           {"music", QJsonArray{QJsonObject{{"from_line", 1}, {"mod", "lofi"}}}}},
                          "music[0]", "mod", "mood");

        // Uniform "<path>: must be an object" wording across nested checks
        expectMustBeObject({{"op", "subtitle"}, {"text", "Hi"}, {"at", 0}, {"style", 1}}, "style");
        expectMustBeObject({{"op", "subtitles"}, {"words", QJsonArray{1}}}, "words[0]");
        expectMustBeObject({{"op", "subtitles"}, {"cues", QJsonArray{1}}}, "cues[0]");
        expectMustBeObject({{"op", "mixer"}, {"track", "A1"}, {"eq", QJsonObject{{"bands", QJsonArray{1}}}}}, "eq.bands[0]");
        expectMustBeObject({{"op", "comp"}, {"clips", QJsonArray{1}}, {"graph", QJsonObject{{"nodes", QJsonArray{1}}}}}, "graph.nodes[0]");
        expectMustBeObject({{"op", "node"}, {"clip", 1}, {"add", 1}}, "add");
        expectMustBeObject({{"op", "captions"}, {"words", QJsonArray{1}}}, "words[0]");
        expectMustBeObject({{"op", "speed_ramp"}, {"clip", 1}, {"points", QJsonArray{1}}}, "points[0]");
        expectMustBeObject({{"op", "smart_bin"}, {"name", "S"}, {"rules", 1}}, "rules");
        expectMustBeObject({{"op", "smart_bin"}, {"name", "S"}, {"rules", QJsonObject{{"date", 1}}}}, "rules.date");
        expectMustBeObject({{"op", "keyframe"}, {"clips", QJsonArray{1}}, {"param", "opacity"}, {"keys", QJsonArray{1}}}, "keys[0]");
        expectMustBeObject({{"op", "multicam"}, {"angles", QJsonArray{1}}}, "angles[0]");

        // None of the failing ops modified the project
        CHECK_EQ(saved(), before);
    }

    // ---- 3. Valid nested input and pass-back command outputs still work ----
    {
        writeProject();
        // keep with {from, to, speed} and pass-back silence fields (from_s, to_s, from_tc, to_tc)
        CHECK(editOk({QJsonObject{{"op", "keep"},
                                  {"media", "/x/a.mp4"},
                                  {"ranges", QJsonArray{QJsonObject{{"from", 0}, {"to", 20}, {"speed", 2}},
                                                        QJsonObject{{"from", 30}, {"to", 50}, {"from_s", 1.2}, {"to_s", 2.0},
                                                                    {"from_tc", "00:00:01:05"}, {"to_tc", "00:00:02:00"}}}}}}));
        // delete_range with silence/transcribe pass-back fields
        CHECK(editOk({QJsonObject{{"op", "delete_range"},
                                  {"ranges", QJsonArray{QJsonObject{{"from", 10}, {"to", 20}, {"from_s", 0.4}, {"to_s", 0.8},
                                                                    {"text", "uh"}}}}}}));
        // cut_pauses with cut_pauses pass-back fields
        CHECK(editOk({QJsonObject{{"op", "cut_pauses"},
                                  {"ranges", QJsonArray{QJsonObject{{"n", 1}, {"kind", "pause"}, {"from", 10}, {"to", 20},
                                                                    {"from_s", 0.4}, {"to_s", 0.8}, {"length_s", 0.4}}}}}}));
        // subtitle with per-cue style override (and null reset)
        CHECK(editOk({QJsonObject{{"op", "subtitle"},
                                  {"text", "Styled"},
                                  {"at", 0},
                                  {"duration", 20},
                                  {"style", QJsonObject{{"color", "#ff0000"}, {"size", 60}, {"bold", true}, {"box", false}}}}}));
        // subtitles with cues, words, readable object
        CHECK(editOk({QJsonObject{{"op", "subtitles"},
                                  {"cues", QJsonArray{QJsonObject{{"from", 0}, {"to", 30}, {"text", "Hello world"},
                                                                  {"words", QJsonArray{QJsonArray{0, 15}, QJsonArray{15, 30}}}}}},
                                  {"readable", QJsonObject{{"lines", 2}, {"line_chars", 42}, {"cps", 17}, {"min", 0.8}, {"pause", 0.7}}}}}));
        // mixer compressor + eq + eq.bands
        CHECK(editOk({QJsonObject{{"op", "mixer"},
                                  {"track", "A1"},
                                  {"compressor", QJsonObject{{"on", true}, {"threshold_db", -18}, {"ratio", 4}}},
                                  {"eq", QJsonObject{{"on", true},
                                                     {"bands", QJsonArray{QJsonObject{{"band", 3}, {"freq", 2500}, {"gain_db", 2.5}, {"q", 1.2}}}}}}}}));
        // track_volume & track_pan points
        CHECK(editOk({QJsonObject{{"op", "track_volume"},
                                  {"track", "A1"},
                                  {"points", QJsonArray{QJsonObject{{"at", 0}, {"db", 0}}, QJsonObject{{"at", 25}, {"db", -6}}}}},
                      QJsonObject{{"op", "track_pan"},
                                  {"track", "A1"},
                                  {"points", QJsonArray{QJsonObject{{"at", 0}, {"pan", -50}}, QJsonObject{{"at", 25}, {"pan", 50}}}}}}));
        // title with gradient/stops, shadow, glow, enter, exit, scroll
        CHECK(editOk({QJsonObject{{"op", "title"},
                                  {"text", "Credits"},
                                  {"gradient", QJsonObject{{"stops", QJsonArray{QJsonObject{{"at", 0}, {"color", "#ffd200"}},
                                                                                QJsonObject{{"at", 1}, {"color", "#ff3c00"}}}},
                                                           {"angle", 90}}},
                                  {"shadow", QJsonObject{{"x", 4}, {"y", 4}, {"soft", 6}, {"color", "#000000"}, {"opacity", 0.6}}},
                                  {"glow", QJsonObject{{"radius", 12}, {"color", "#ffffff"}, {"strength", 0.5}}},
                                  {"enter", QJsonObject{{"type", "fade"}, {"duration", "0.3s"}}},
                                  {"exit", QJsonObject{{"type", "fade"}, {"duration", "0.2s"}}},
                                  {"scroll", QJsonObject{{"type", "roll"}, {"hold", true}}}}}));
        // speed_ramp points, smart_bin rules + fps/duration/date, color wheels + curves, keyframe keys
        CHECK(editOk({QJsonObject{{"op", "speed_ramp"},
                                  {"clip", 1},
                                  {"points", QJsonArray{QJsonObject{{"at", 25}, {"speed", 2.0}, {"smooth", 5}}}}},
                      QJsonObject{{"op", "smart_bin"},
                                  {"name", "Good"},
                                  {"rules", QJsonObject{{"kind", QJsonArray{"video"}},
                                                        {"fps", QJsonObject{{"min", 24}, {"max", 60}}},
                                                        {"duration", QJsonObject{{"min", 1}, {"max", 300}}},
                                                        {"date", QJsonObject{{"from", "2025-01-01"}, {"to", "2027-01-01"}}}}}},
                      QJsonObject{{"op", "color"},
                                  {"clips", QJsonArray{1}},
                                  {"lift", QJsonObject{{"y", 0.05}, {"r", 0.01}, {"g", 0.0}, {"b", -0.02}}},
                                  {"curves", QJsonObject{{"y", QJsonArray{QJsonArray{0, 0}, QJsonArray{1, 1}}}}}},
                      QJsonObject{{"op", "keyframe"},
                                  {"clips", QJsonArray{1}},
                                  {"param", "opacity"},
                                  {"keys", QJsonArray{QJsonObject{{"at", 0}, {"value", 100}, {"ease", "linear"}},
                                                      QJsonObject{{"at", 20}, {"value", 50}, {"ease", "ease_out"}}}}}}));
        // comp graph with object link, node add, shape stroke+shadow, draw strokes, relative time {clip, offset}
        CHECK(editOk({QJsonObject{{"op", "comp"},
                                  {"clips", QJsonArray{1}},
                                  {"graph",
                                   QJsonObject{{"nodes", QJsonArray{QJsonObject{{"id", 1}, {"type", "clip"}},
                                                                    QJsonObject{{"id", 2}, {"type", "blur"}, {"params", QJsonObject{{"radius", 8}}}}}},
                                               {"links", QJsonArray{QJsonObject{{"from", 1}, {"to", 2}, {"input", "src"}}}},
                                               {"out", 2}}}},
                      QJsonObject{{"op", "shape"},
                                  {"stroke", QJsonObject{{"color", "#ffffff"}, {"width", 6}}},
                                  {"shadow", QJsonObject{{"x", 3}, {"y", 3}, {"soft", 4}}}},
                      QJsonObject{{"op", "draw"},
                                  {"strokes", QJsonArray{QJsonObject{{"points", QJsonArray{0.1, 0.1, 0.5, 0.5}},
                                                                     {"color", "#ff0000"}, {"width", 6}, {"opacity", 80}}}}},
                      QJsonObject{{"op", "split"}, {"at", QJsonObject{{"clip", 1}, {"offset", "1s"}}}}}));
        // append with documented 'at'
        CHECK(editOk({QJsonObject{{"op", "append"}, {"media", "/x/a.mp4"}, {"in", 0}, {"out", 20}, {"at", 100}}}));
    }

    // ---- 4. Pass-through / dynamically-keyed objects stay open to their own registries ----
    {
        writeProject();
        // effect.params: effect-specific parameter keys pass through to EffectRegistry
        CHECK(editOk({QJsonObject{{"op", "effect"},
                                  {"clips", QJsonArray{1}},
                                  {"effect", "chromakey"},
                                  {"params", QJsonObject{{"color", "#00ff00"}, {"distance", 0.35}, {"softness", 0.1}}}}}));
        // node.add.params and node.params: node-type-specific keys (incl. fx e_<key>) pass through to nodeValues()
        CHECK(editOk({QJsonObject{{"op", "node"},
                                  {"clip", 1},
                                  {"add", QJsonObject{{"type", "blur"}, {"params", QJsonObject{{"radius", 12}}}}}},
                      QJsonObject{{"op", "node"},
                                  {"clip", 1},
                                  {"add", QJsonObject{{"type", "fx"}, {"params", QJsonObject{{"effect", "chromakey"}, {"e_distance", 0.4}}}}}}}));
        // comp.with: recipe-specific slot keys pass through to CompRecipes::apply()
        CHECK(editOk({QJsonObject{{"op", "comp"},
                                  {"clips", QJsonArray{1}},
                                  {"recipe", "spotlight"},
                                  {"with", QJsonObject{{"x", 0.5}, {"y", 0.5}, {"size", 0.3}}}}}));
    }

    // ---- 5. `help edit --op <name>` lists nested_keys for every op with nested objects ----
    {
        CHECK(hasNestedKeys(opHelp("keep"), "ranges[]", {"from", "to", "speed"}));
        CHECK(hasNestedKeys(opHelp("delete_range"), "ranges[]", {"from", "to"}));
        CHECK(hasNestedKeys(opHelp("align"), "events[]", {"clip", "offset", "from_end", "source", "media"}));
        CHECK(hasNestedKeys(opHelp("align"), "to", {"first", "every"}));
        CHECK(hasNestedKeys(opHelp("subtitle"), "style",
                            {"font", "size", "color", "bold", "italic", "align", "x", "y", "outline", "outline_color",
                             "outline_width", "box", "box_color", "box_padding"}));
        CHECK(hasNestedKeys(opHelp("subtitles"), "cues[]", {"from", "to", "text", "words"}));
        CHECK(hasNestedKeys(opHelp("subtitles"), "words[]", {"from", "to", "text"}));
        CHECK(hasNestedKeys(opHelp("subtitles"), "readable", {"lines", "line_chars", "cps", "min", "pause"}));
        CHECK(hasNestedKeys(opHelp("mixer"), "compressor", {"on", "threshold_db", "ratio", "attack_ms", "release_ms"}));
        CHECK(hasNestedKeys(opHelp("mixer"), "eq", {"on", "bands"}));
        CHECK(hasNestedKeys(opHelp("mixer"), "eq.bands[]", {"band", "on", "freq", "gain_db", "q"}));
        CHECK(hasNestedKeys(opHelp("track_volume"), "points[]", {"at", "db"}));
        CHECK(hasNestedKeys(opHelp("track_pan"), "points[]", {"at", "pan"}));
        CHECK(hasNestedKeys(opHelp("title"), "gradient", {"stops", "angle"}));
        CHECK(hasNestedKeys(opHelp("title"), "gradient.stops[]", {"at", "color"}));
        CHECK(hasNestedKeys(opHelp("title"), "shadow", {"on", "x", "y", "soft", "color", "opacity"}));
        CHECK(hasNestedKeys(opHelp("title"), "enter", {"type", "duration"}));
        CHECK(hasNestedKeys(opHelp("title"), "scroll", {"type", "hold"}));
        CHECK(hasNestedKeys(opHelp("captions"), "words[]", {"from", "to", "text", "speaker", "stress"}));
        CHECK(hasNestedKeys(opHelp("speed_ramp"), "points[]", {"at", "speed", "smooth"}));
        CHECK(hasNestedKeys(opHelp("smart_bin"), "rules", {"match", "words", "kind", "fps", "date"}));
        CHECK(hasNestedKeys(opHelp("smart_bin"), "rules.date", {"from", "to"}));
        CHECK(hasNestedKeys(opHelp("color"), "lift", {"y", "r", "g", "b"}));
        CHECK(hasNestedKeys(opHelp("color"), "curves", {"y", "r", "g", "b", "hue_hue", "hue_sat", "lum_sat"}));
        CHECK(hasNestedKeys(opHelp("keyframe"), "keys[]", {"at", "value", "ease", "remove", "move_to"}));
        CHECK(hasNestedKeys(opHelp("multicam"), "angles[]", {"name", "files"}));
        CHECK(hasNestedKeys(opHelp("angle_cuts"), "cuts[]", {"at", "angle"}));
        CHECK(hasNestedKeys(opHelp("comp"), "graph", {"nodes", "links", "out"}));
        CHECK(hasNestedKeys(opHelp("comp"), "graph.nodes[]", {"id", "type", "params", "x", "y"}));
        CHECK(hasNestedKeys(opHelp("comp"), "graph.links[]", {"from", "to", "input"}));
        CHECK(hasNestedKeys(opHelp("node"), "add", {"type", "params"}));
        CHECK(hasNestedKeys(opHelp("node"), "link", {"from", "to", "input"}));
        CHECK(hasNestedKeys(opHelp("shape"), "stroke", {"color", "width"}));
        CHECK(hasNestedKeys(opHelp("shape"), "shadow", {"on", "x", "y", "soft", "color", "opacity"}));
        CHECK(hasNestedKeys(opHelp("shape"), "follow", {"clip", "node"}));
        CHECK(hasNestedKeys(opHelp("draw"), "strokes[]", {"points", "color", "width", "opacity", "pressure"}));
        CHECK(hasNestedKeys(opHelp("draw"), "follow", {"clip", "node"}));
        CHECK(hasNestedKeys(opHelp("fill"), "value", {"file", "from", "to", "text"}));
        CHECK(hasNestedKeys(opHelp("cut_pauses"), "ranges[]", {"from", "to"}));
        CHECK(hasNestedKeys(opHelp("storyboard"), "lines[]", {"text", "voice", "audio", "media", "shots", "in", "action", "on", "pause", "hold", "sound", "sfx", "stress"}));
        CHECK(hasNestedKeys(opHelp("storyboard"), "lines[].shots[]", {"media", "from", "in", "action", "on", "sound"}));
        CHECK(hasNestedKeys(opHelp("storyboard"), "lines[].sfx[]", {"sound", "on", "at", "db"}));
        CHECK(hasNestedKeys(opHelp("storyboard"), "music[]", {"from_line", "to_line", "mood", "media", "db", "seed"}));
        CHECK(hasNestedKeys(opHelp("snap_to_beat"), "events[]", {"clip", "offset", "from_end", "source", "media"}));
    }

    // ---- 6. Real producer -> consumer round trips (silence, highlights, peaks, cut_pauses, transcribe helpers) ----
    {
        // Transcribe struct-to-JSON helpers (exact functions cmdTranscribe uses in AnalysisAudio.cpp)
        writeProject();
        ProjectFormat fmt;
        fmt.width = 320;
        fmt.height = 180;
        fmt.rate = FrameRate{25, 1};
        const QVector<TranscriptWord> rawWords{
            {0, 400, "Hello"}, {400, 900, "world"}, {1000, 1500, "today"}};
        QJsonArray wordsJson;
        for (const TranscriptWord& w : rawWords) wordsJson << Cli::detail::transcribeWordJson(w, 0, fmt);
        const SubtitleCue cue{0, 0, 38, "Hello world today", {{0, 10}, {10, 21}, {25, 36}}};
        const QJsonArray segmentsJson{Cli::detail::transcribeSegmentJson(cue, 200, fmt)};
        const QJsonArray applyCuesJson{Cli::detail::transcribeApplyCueJson(cue, 200)};
        // Feed transcribe words & segments unchanged into subtitles, captions, delete_range, keep
        CHECK(editOk({QJsonObject{{"op", "subtitles"}, {"words", wordsJson}}}));
        CHECK(editOk({QJsonObject{{"op", "subtitles"}, {"cues", segmentsJson}}}));
        CHECK(editOk({QJsonObject{{"op", "subtitles"}, {"cues", applyCuesJson}}}));
        CHECK(editOk({QJsonObject{{"op", "captions"}, {"words", wordsJson}}}));
        CHECK(editOk({QJsonObject{{"op", "delete_range"}, {"ranges", wordsJson}}}));
        CHECK(editOk({QJsonObject{{"op", "delete_range"}, {"ranges", segmentsJson}}}));
        CHECK(editOk({QJsonObject{{"op", "keep"}, {"media", "/x/a.mp4"}, {"ranges", segmentsJson}}}));

        // Synthetic audio round trips: silence, cut_pauses, highlights, peaks -> keep, delete_range, cut_pauses
        if (Check::haveFfmpeg()) {
            // 6 s pink noise: quiet baseline, 2 s silence at 2..4 s, two loud bursts at 0.7..1.0 s & 4.7..5.0 s
            const QString audio = Check::makeMedia(
                dir.filePath("rt.mka"),
                {"-f", "lavfi", "-i", "anoisesrc=color=pink:amplitude=0.05:duration=6:seed=7:sample_rate=48000",
                 "-af", "volume=enable='between(t,2,4)':volume=0,volume=enable='between(t,0.7,1.0)+between(t,4.7,5.0)':volume=12",
                 "-ac", "2", "-c:a", "flac"});
            if (CHECK(!audio.isEmpty())) {
                const QString rtProj = dir.filePath("rt.schneidi");
                run("new", {{"project", rtProj}});
                run("edit", {{"project", rtProj},
                             {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", audio}}}}});
                const auto rtOk = [&](const QJsonArray& ops) {
                    try {
                        const QJsonObject r = run("edit", {{"project", rtProj}, {"ops", ops}, {"dry_run", true}});
                        return r.contains("changes") && !r["saved"].toBool() && r["ops"].toInt() == ops.size();
                    } catch (const Cli::Error& e) {
                        std::printf("       round-trip error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
                        return false;
                    }
                };

                // silence (file & project) -> keep (sound) & delete_range (silence)
                const QJsonObject siFile = run("silence", {{"file", audio}, {"threshold_db", -45}});
                CHECK(!siFile["sound"].toArray().isEmpty());
                CHECK(!siFile["silence"].toArray().isEmpty());
                CHECK(rtOk({QJsonObject{{"op", "keep"}, {"media", audio}, {"ranges", siFile["sound"].toArray()}}}));
                const QJsonObject siProj = run("silence", {{"file", rtProj}, {"threshold_db", -45}});
                CHECK(!siProj["silence"].toArray().isEmpty());
                CHECK(rtOk({QJsonObject{{"op", "delete_range"}, {"ranges", siProj["silence"].toArray()}}}));

                // cut_pauses dry_run -> its note.ranges[] fed straight back into cut_pauses & delete_range
                const QJsonObject cpDry = run("edit", {{"project", rtProj}, {"dry_run", true},
                                                       {"ops", QJsonArray{QJsonObject{{"op", "cut_pauses"}, {"threshold", -45}}}}});
                QJsonArray pauseRanges;
                for (const QJsonValue& nv : cpDry["notes"].toArray())
                    if (nv.isObject() && nv.toObject().contains("cut_pauses"))
                        pauseRanges = nv.toObject()["cut_pauses"].toObject()["ranges"].toArray();
                CHECK(!pauseRanges.isEmpty());
                CHECK(rtOk({QJsonObject{{"op", "cut_pauses"}, {"ranges", pauseRanges}}}));
                CHECK(rtOk({QJsonObject{{"op", "delete_range"}, {"ranges", pauseRanges}}}));

                // highlights (sound-only, game:'none') -> keep (both keep[] and candidates[]) & delete_range (candidates[])
                const QJsonObject hl = run("highlights", {{"file", audio}, {"game", "none"}});
                CHECK(!hl["keep"].toArray().isEmpty());
                CHECK(!hl["candidates"].toArray().isEmpty());
                CHECK(rtOk({QJsonObject{{"op", "keep"}, {"media", audio}, {"ranges", hl["keep"].toArray()}}}));
                CHECK(rtOk({QJsonObject{{"op", "keep"}, {"media", audio}, {"ranges", hl["candidates"].toArray()}}}));
                CHECK(rtOk({QJsonObject{{"op", "delete_range"}, {"ranges", hl["candidates"].toArray()}}}));

                // peaks (group:'1s') -> groups[] fed straight into keep & delete_range
                const QJsonObject pk = run("peaks", {{"file", audio}, {"group", "1s"}});
                CHECK(!pk["groups"].toArray().isEmpty());
                CHECK(rtOk({QJsonObject{{"op", "keep"}, {"media", audio}, {"ranges", pk["groups"].toArray()}}}));
                CHECK(rtOk({QJsonObject{{"op", "delete_range"}, {"ranges", pk["groups"].toArray()}}}));
            }
        }
    }

    // Title: `outline` as a number is the width in pixels (it read as false and the outline stayed off)
    {
        QTemporaryDir dir;
        const QString project = dir.filePath("outline.schneidi");
        run("new", {{"project", project}});
        const auto title = [&project](const QJsonValue& outline) {
            return messageOf("edit", {{"project", project},
                                      {"ops", QJsonArray{QJsonObject{{"op", "title"}, {"text", "x"}, {"at", 0},
                                                                     {"duration", 25}, {"outline", outline}}}}});
        };
        CHECK_EQ(title(8), QString());
        const QString info = QString::fromUtf8(QJsonDocument(run("info", {{"project", project}})).toJson(QJsonDocument::Compact));
        CHECK(info.contains("\"outline\":true") && info.contains("\"outline_width\":8"));
        CHECK(title("thick").contains("outline"));
    }

    return Check::result();
}
