// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli command layer without media decoding: argument checks, edit operations on a saved project,
// dry run, errors leave the file untouched
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "cli/Guide.h"
#include "cli/Mcp.h"
#include "core/Project.h"
#include "core/EffectRegistry.h"
#include <QSettings>
#include "core/ProjectFile.h"
#include "core/RenderJob.h"
#include "core/TimelineOps.h"
#include "engine/ClipFormat.h"
#include "engine/Exporter.h"

#include <QLockFile>

#include "check.h"
#include <QDir>

#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <QFile>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <utility>

using Check::dump;

namespace {

QString g_path;

// `edit` answers with the whole timeline here (the tests look at it; the short default answer: testEditAnswer)
const QJsonObject run(const QString& name, const QJsonObject& raw0)
{
    QJsonObject raw = raw0;
    if (name == "edit" && !raw.contains("full")) raw["full"] = true;
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        qWarning().noquote() << "unexpected error" << e.code << e.message;
        throw;
    }
}

QString errorOf(const QString& name, const QJsonObject& raw)
{
    try {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        return e.code;
    }
    return "none";
}

QString messageOf(const QString& name, const QJsonObject& raw)
{
    try {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        return e.code + ": " + e.message;
    }
    return "none";
}

QJsonObject edit(const char* ops, bool dry = false)
{
    return run("edit", {{"project", g_path}, {"ops", QString(ops)}, {"dry_run", dry}});
}

QString saved()
{
    ProjectData d;
    QString error;
    ProjectFile::load(g_path, &d, &error);
    return dump(d.timeline);
}

// The media file of the test project as the edits resolve "/x/a.mp4" (on Windows with the current drive)
QString fakeMedia() { return QFileInfo("/x/a.mp4").absoluteFilePath(); }

// Project with one 100-frame media file (not on disk: edits only need its length) on V1/A1
void writeProject()
{
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({fakeMedia(), "a.mp4", 100, true, true, false});
    p.edit("setup", [&](Timeline& tl) {
        Clip v; v.id = p.newClipId(); v.mediaPath = fakeMedia(); v.out = 99; v.linkId = p.newLinkId();
        Clip a = v; a.id = p.newClipId();
        tl.video[0].clips << v;
        tl.audio[0].clips << a;
    });
    QString error;
    CHECK(ProjectFile::save(p.data(), g_path, &error));
}

} // namespace

int runTests(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("cli");
    QTemporaryDir dir;
    g_path = dir.filePath("t.schneidi");

    // Every edit op name exists once (a second "track" once hid the track settings op)
    {
        QStringList names;
        for (const Cli::detail::OpDef& op : Cli::detail::editOps()) {
            if (!CHECK(!names.contains(op.name))) std::printf("       op %s twice\n", qPrintable(op.name));
            names << op.name;
        }
    }

    // Unknown keys of an op are errors that name the key and the ones the op takes (an AI's {"op":"trim","star":…}
    // did nothing without a word). The keys come from the op's usage/details and its moreKeys, so docs and check
    // cannot drift: every key the docs (usage, details, the guide) write for an op is one it takes
    {
        using Cli::detail::OpObject;
        const QVector<OpObject> parsed = Cli::detail::opObjects(
            "x {op:'a'|'b', clips, in?, out?|duration?, kind:'video'|'audio', move:'up'|'last'|place, "
            "at:[times]|markers:true, to:[t]|{first, every}, list:[{n, m}], <style>, …} or {…, clear:true} "
            R"(and {"op":"c","at":"4s","ranges":[["1s","2s"]]})");
        if (CHECK_EQ(parsed.size(), 3)) {
            CHECK(parsed[0].ops == (QStringList{"a", "b"}));
            CHECK(parsed[0].keys == (QStringList{"clips", "in", "out", "duration", "kind", "move", "at", "markers", "to", "list"}));
            CHECK(parsed[1].ops.isEmpty() && parsed[1].keys == QStringList{"clear"});
            CHECK(parsed[2].ops == QStringList{"c"} && parsed[2].keys == (QStringList{"at", "ranges"}));
        }
        // Every op takes keys (an op without usage gets those of the usage that names it, like 'disable')
        for (const Cli::detail::OpDef& d : Cli::detail::editOps()) {
            const QStringList keys = Cli::detail::editOpKeys(d.name);
            if (!CHECK(keys.contains("op") && (keys.size() > 1 || d.name == "clear")))
                std::printf("       op %s: keys %s\n", qPrintable(d.name), qPrintable(keys.join(",")));
        }
        QStringList texts{Cli::detail::editHelp(), Cli::Guide::text()};
        for (const QString& t : Cli::Guide::topics()) texts << Cli::Guide::text(t);
        // The rule packs (taste, kept out of the guide) write ops too
        const QDir packs(Check::buildPath("SCHNEIDI_SOURCE_DIR") + "/rulepacks");
        for (const QString& name : packs.entryList({"*.md"}, QDir::Files)) {
            QFile f(packs.filePath(name));
            if (CHECK(f.open(QIODevice::ReadOnly))) texts << QString::fromUtf8(f.readAll()).replace("\r\n", "\n");
        }
        for (const Cli::detail::OpDef& d : Cli::detail::editOps()) texts << d.usage << d.summary << d.details;
        int checked = 0;
        for (const QString& text : texts)
            for (const OpObject& o : Cli::detail::opObjects(text))
                for (const QString& op : o.ops) {
                    const QStringList keys = Cli::detail::editOpKeys(op);
                    if (!CHECK(!keys.isEmpty())) std::printf("       docs name an op '%s' that does not exist\n", qPrintable(op));
                    for (const QString& k : o.keys)
                        if (!CHECK(keys.isEmpty() || keys.contains(k)))
                            std::printf("       docs write key '%s' for op '%s', which rejects it\n", qPrintable(k), qPrintable(op));
                    ++checked;
                }
        CHECK(checked > 100);
        // The guide's JSON examples are among them
        CHECK(Cli::Guide::text("social").contains(R"("op":"transform")"));

        writeProject();
        const QString before = saved();
        const auto message = [&](const QString& op) {
            return messageOf("edit", {{"project", g_path}, {"ops", "[" + op + "]"}});
        };
        const QString trim = message(R"({"op":"trim","clip":1,"star":5})");
        CHECK(trim.startsWith("BAD_ARGUMENT: op 0 (trim): unknown key 'star' (keys: clip, edge, by, to, mode, overwrite, clips;"));
        for (const char* op : {R"({"op":"split","at":10,"clips":[1]})", R"({"op":"transform","clips":[1],"zom":2})",
                               R"({"op":"volume","clips":[2],"db":-3,"gain":2})",
                               R"({"op":"append","media":"/x/a.mp4","lenght":5})",
                               R"({"op":"mixer","track":"master","volume":-3})", R"({"op":"new_timeline","nmae":"x"})",
                               R"({"op":"multicam","files":["/x/a.mp4"],"synch":"marker"})",
                               R"({"op":"link","clips":[1,2],"linked":false})", R"({"op":"clear","all":true})",
                               R"({"op":"disable","clips":[1],"enabled":false})",
                               R"({"op":"title","text":"Hi","colour":"#ffffff"})"}) {
            const QString msg = message(op);
            if (!CHECK(msg.startsWith("BAD_ARGUMENT") && msg.contains("unknown key")))
                std::printf("       %s: %s\n", op, qPrintable(msg));
        }
        CHECK_EQ(saved(), before);
        // Every key an op takes passes the check (whatever the op then says about the values); the file aliases too
        for (const Cli::detail::OpDef& d : Cli::detail::editOps()) {
            QJsonObject op;
            for (const QString& k : Cli::detail::editOpKeys(d.name)) op[k] = QJsonValue::Null;
            op["op"] = d.name;
            const QString msg = messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", QJsonArray{op}}});
            if (!CHECK(!msg.contains("unknown key"))) std::printf("       %s\n", qPrintable(msg));
        }
        CHECK(!messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", R"([{"op":"append","file":"/x/a.mp4","duration":5}])"}})
                   .contains("unknown key"));
        CHECK_EQ(saved(), before);
    }

    // Arguments: types, unknown and missing parameters
    CHECK_EQ(errorOf("info", {}), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("info", {{"project", g_path}, {"bogus", 1}}), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("info", {{"project", dir.filePath("missing.schneidi")}}), QString("NOT_FOUND"));
    // Names of another command's parameter (`file` vs `source`, `output` for `out`): taken when unambiguous; an
    // unknown one names the right ones
    {
        const Cli::Command* frames = Cli::find("frames");
        const QJsonObject n = Cli::normalize(*frames, {{"file", g_path}, {"at", QJsonArray{0}}});
        CHECK(n.contains("source") && !n.contains("file"));
        // A decimal comma in seconds is no list separator; a list of ids or times still splits
        const auto at = [&](const char* text) {
            return Cli::normalize(*frames, {{"source", g_path}, {"at", text}})["at"].toArray();
        };
        CHECK(at("6,95s") == (QJsonArray{"6.95s"}));
        CHECK(at("1,5s, 3s,2,25s") == (QJsonArray{"1.5s", "3s", "2.25s"}));
        CHECK(at("6,95") == (QJsonArray{"6", "95"}));
        CHECK(at("10, 20s") == (QJsonArray{"10", "20s"}));
        // One number is a one-element list (loudness clips:12 measured the whole mix); broken JSON is an error
        CHECK(Cli::normalize(*frames, {{"source", g_path}, {"at", 12}})["at"].toArray() == (QJsonArray{12}));
        for (const QJsonValue& bad : {QJsonValue("[1,2"), QJsonValue(true), QJsonValue(QJsonObject{{"at", 1}})}) {
            QString code;
            try {
                Cli::normalize(*frames, {{"source", g_path}, {"at", bad}});
            } catch (const Cli::Error& e) {
                code = e.code;
            }
            CHECK_EQ(code, QString("BAD_ARGUMENT"));
        }
        CHECK(at("[1, \"2s\"]") == (QJsonArray{1, "2s"}));
        // Numbers as text: no thousands separators ("1,500" was 1500); a lone comma is a decimal comma
        {
            const Cli::Command* newCmd = Cli::find("new");
            const auto fps = [&](const char* text) {
                return Cli::normalize(*newCmd, {{"project", g_path}, {"fps", text}})["fps"].toDouble();
            };
            CHECK_EQ(fps("1,5"), 1.5);
            CHECK_EQ(fps("1,50"), 1.5);
            CHECK_EQ(fps("1,5000"), 1.5);
            // One comma and three digits: 1500 in English, 1.5 in German - refused with both spellings to choose
            for (const char* amb : {"1,500", "-12,250", "100,000"}) {
                QString msg;
                try {
                    Cli::normalize(*newCmd, {{"project", g_path}, {"fps", amb}});
                } catch (const Cli::Error& e) {
                    msg = e.code + ": " + e.message;
                }
                Check::report(msg.startsWith("BAD_ARGUMENT") && msg.contains("ambiguous") && msg.contains("fps"),
                              qPrintable(msg), __FILE__, __LINE__);
            }
            CHECK_EQ(fps("29.97"), 29.97);
            CHECK_EQ(fps("25"), 25.0);
            for (const char* bad : {"1,500.5", "1,000,000", "1.5.5", "nan"}) {
                QString code;
                try {
                    Cli::normalize(*newCmd, {{"project", g_path}, {"fps", bad}});
                } catch (const Cli::Error& e) {
                    code = e.code;
                }
                CHECK_EQ(code, QString("BAD_ARGUMENT"));
            }
        }
        CHECK_EQ(Cli::detail::parseTime(QJsonValue("6,95s"), ProjectFormat{}, "at"), int(std::lround(6.95 * ProjectFormat{}.rate.fps())));
        // Audio tracks by plain number as documented ("2" = A2; was "no audio track 2"); V2 stays refused
        {
            Project tp;
            Timeline tl;
            tl.audio.resize(3);
            CHECK(Cli::detail::audioTracksOf(tp, tl, "2") == (QVector<int>{1}));
            CHECK(Cli::detail::audioTracksOf(tp, tl, "A3,1") == (QVector<int>{2, 0}));
            QString code;
            try {
                Cli::detail::audioTracksOf(tp, tl, "V2");
            } catch (const Cli::Error& e) {
                code = e.code;
            }
            CHECK_EQ(code, QString("BAD_ARGUMENT"));
        }
        // A file name with a comma stays one path in a comma-separated string; other pieces still split
        {
            const QString comma = dir.filePath("clip, take 2.mp4");
            QFile f(comma);
            CHECK(f.open(QIODevice::WriteOnly));
            f.close();
            const Cli::Command* probeCmd = Cli::find("probe");
            const auto files = [&](const QString& text) {
                return Cli::normalize(*probeCmd, {{"files", text}})["files"].toArray();
            };
            CHECK(files(comma) == (QJsonArray{comma}));
            CHECK(files(g_path + "," + comma) == (QJsonArray{g_path, comma}));
            CHECK(files(comma + ", " + g_path) == (QJsonArray{comma, g_path}));
            CHECK(files(dir.filePath("a.mp4") + "," + dir.filePath("b.mp4")).size() == 2); // missing files: split
            CHECK(Cli::normalize(*probeCmd, {{"files", QJsonArray{comma}}})["files"].toArray() == (QJsonArray{comma}));
        }
        const Cli::Command* loudness = Cli::find("loudness");
        CHECK(Cli::normalize(*loudness, {{"project", g_path}}).contains("source"));
        const Cli::Command* render = Cli::find("render");
        CHECK(Cli::normalize(*render, {{"project", g_path}, {"output", dir.filePath("x.mp4")}}).contains("out"));
        const Cli::Command* probe = Cli::find("probe");
        CHECK(Cli::normalize(*probe, {{"source", g_path}}).contains("file"));
        QString message;
        try {
            Cli::normalize(*frames, {{"source", g_path}, {"file", g_path}}); // both: no guess
        } catch (const Cli::Error& e) {
            message = e.message;
        }
        CHECK(message.contains("'file'") && message.contains("source") && message.contains("sheet"));
        // A whole number given with a fraction (audio_stream 1.5) or out of range was silently 0 (the first stream):
        // refused like "1.5" as text; 2.0 and 1e3 are whole numbers
        const Cli::Command* overview = Cli::find("overview");
        const auto integerCode = [&](const QJsonValue& v) {
            try {
                return QString::number(Cli::normalize(*overview, {{"file", g_path}, {"audio_stream", v}})["audio_stream"].toInt());
            } catch (const Cli::Error& e) {
                return e.code;
            }
        };
        CHECK_EQ(integerCode(1.5), QString("BAD_ARGUMENT"));
        CHECK_EQ(integerCode("1.5"), QString("BAD_ARGUMENT"));
        CHECK_EQ(integerCode(-0.5), QString("BAD_ARGUMENT"));
        CHECK_EQ(integerCode(3e9), QString("BAD_ARGUMENT"));
        CHECK_EQ(integerCode(2.0), QString("2"));
        CHECK_EQ(integerCode(1e3), QString("1000"));
        CHECK_EQ(integerCode(-1), QString("-1"));
        CHECK_EQ(integerCode("2"), QString("2"));
        // "--target_lufs nan" reads as a number but is none: refused (check left out its loudness test silently)
        const Cli::Command* check = Cli::find("check");
        for (const char* bad : {"nan", "inf", "-inf"}) {
            QString code;
            try {
                Cli::normalize(*check, {{"source", g_path}, {"target_lufs", bad}});
            } catch (const Cli::Error& e) {
                code = e.code;
            }
            CHECK_EQ(code, QString("BAD_ARGUMENT"));
        }
        CHECK_EQ(Cli::normalize(*check, {{"source", g_path}, {"target_lufs", "-16"}})["target_lufs"].toDouble(), -16.0);
        // A list where a string is due became "" silently (brand colors wiped, tracks:['A2'] measured the whole
        // mix): joined into the comma list; objects and nested lists are refused
        {
            const auto tracks = [&](const QJsonValue& v) {
                try {
                    return Cli::normalize(*loudness, {{"source", g_path}, {"tracks", v}})["tracks"].toString();
                } catch (const Cli::Error& e) {
                    return e.code;
                }
            };
            CHECK_EQ(tracks(QJsonArray{"A2"}), QString("A2"));
            CHECK_EQ(tracks(QJsonArray{"A2", "Mikrofon"}), QString("A2,Mikrofon"));
            CHECK_EQ(tracks(QJsonArray{2, 3}), QString("2,3"));
            CHECK_EQ(tracks("A3"), QString("A3"));
            CHECK_EQ(tracks(QJsonObject{{"track", "A2"}}), QString("BAD_ARGUMENT"));
            CHECK_EQ(tracks(QJsonArray{QJsonArray{"A2"}}), QString("BAD_ARGUMENT"));
            CHECK_EQ(tracks(QJsonArray{QJsonObject{}}), QString("BAD_ARGUMENT"));
        }
    }
    // Times beyond int: an error, not an undefined cast
    {
        const ProjectFormat fmt;
        auto timeError = [&](const QJsonValue& v) {
            try {
                Cli::detail::parseTime(v, fmt, "at");
            } catch (const Cli::Error& e) {
                return e.code;
            }
            return QString("none");
        };
        CHECK_EQ(Cli::detail::parseTime(QJsonValue(250), fmt, "at"), 250);
        CHECK_EQ(Cli::detail::parseTime(QJsonValue("4.5s"), fmt, "at"), int(std::lround(4.5 * fmt.rate.fps())));
        CHECK_EQ(timeError(QJsonValue(1e12)), QString("BAD_ARGUMENT"));
        CHECK_EQ(timeError(QJsonValue("1e10s")), QString("BAD_ARGUMENT"));
        // Times with colons (25 fps): timecode with frames, clock time, decimal seconds - never guessed into frames
        const auto at = [&](const char* t) { return Cli::detail::parseTime(QJsonValue(t), fmt, "at"); };
        CHECK_EQ(at("00:00:04:20"), 120);
        CHECK_EQ(at("00:00:04;20"), 120);
        CHECK_EQ(at("01:00:00:00"), 90000);
        CHECK_EQ(at("00:01:02.5"), 1563); // 62.5 s, not 1:02 + 5 frames
        CHECK_EQ(at("00:00:04.500"), 113);
        CHECK_EQ(at("1:30"), 2250); // minutes:seconds
        CHECK_EQ(at("1:02.5"), 1563);
        CHECK_EQ(at("00:01:30"), 2250); // hours:minutes:seconds
        CHECK_EQ(at("90:00"), 135000); // 90 minutes
        // 29.97: "HH:MM:SS;FF" is drop-frame timecode (1 h = 107892 frames), ':' stays non-drop
        {
            ProjectFormat ntsc;
            ntsc.rate = FrameRate{30000, 1001};
            const auto atN = [&](const char* t) { return Cli::detail::parseTime(QJsonValue(t), ntsc, "at"); };
            CHECK_EQ(atN("01:00:00;00"), 107892);
            CHECK_EQ(atN("00:10:00;00"), 17982);
            CHECK_EQ(atN("00:01:00;02"), 1800);
            CHECK_EQ(atN("01:00:00:00"), 108000);
            // Beyond 100000 hours dropFrameNumber gives -1: an error, not frame -1
            QString code;
            try {
                atN("100001:00:00;00");
            } catch (const Cli::Error& e) {
                code = e.code + e.message;
            }
            CHECK(code.startsWith("BAD_ARGUMENT") && code.contains("too long"));
        }
        for (const char* bad : {"00:00:04:50", "00:00:04:25", "00:61:00:00", "1:75", "00:00:04:20.5", "1:2:3:4:5",
                                "1;30", "00:00;04:20", "1:", ":30", "1:3a", "1:30.", "00:00:04;20;1"})
            CHECK_EQ(timeError(QJsonValue(bad)), QString("BAD_ARGUMENT"));
        QString frameMessage;
        try {
            at("00:00:04:50");
        } catch (const Cli::Error& e) {
            frameMessage = e.message;
        }
        CHECK(frameMessage.contains("frame 50") && frameMessage.contains("25 frames"));
        // A number with a fraction (a small model's seconds): the error says how to write it
        for (const QJsonValue& v : {QJsonValue(6.95), QJsonValue("6.95")}) {
            QString message;
            try {
                Cli::detail::parseTime(v, fmt, "by");
            } catch (const Cli::Error& e) {
                message = e.message;
            }
            CHECK(message.contains("\"6.95s\"") && message.contains("whole numbers"));
        }
    }
    // Without a command: every command in short (name and first sentence) and where the details are - not ~80 KB of
    // parameters at a terminal; --all: everything
    const QJsonObject help = run("help", {});
    CHECK_EQ(help["commands"].toArray().size(), int(Cli::commands().size()));
    CHECK(help.contains("usage") && help.contains("more") && !help.contains("servers"));
    CHECK(!help["commands"][0].toObject().contains("params"));
    CHECK(QJsonDocument(help).toJson(QJsonDocument::Compact).size() < 10000);
    for (const QJsonValue& c : help["commands"].toArray()) { // an abbreviation does not end the first sentence
        const QString summary = c["summary"].toString();
        for (const char* abbr : {"e.g.", "i.e.", "etc.", "vs."})
            if (!CHECK(!summary.endsWith(QLatin1String(abbr)))) std::printf("       %s\n", qPrintable(summary));
    }
    const QJsonObject all = run("help", {{"all", true}});
    CHECK_EQ(all["commands"].toArray().size(), int(Cli::commands().size()));
    CHECK(all.contains("servers") && all.contains("usage") && all["commands"][0].toObject().contains("params"));
    // One command: only that (the MCP/HTTP server options were 2.5 KB of every `help edit --op …` answer)
    const QJsonObject one = run("help", {{"command", "watch"}});
    CHECK(one["commands"].toArray().size() == 1 && !one.contains("servers") && !one.contains("usage"));

    // The lists the guide names can be asked for alone
    {
        const QJsonObject luts = run("effects", {{"kind", "luts"}});
        CHECK(!luts["luts"].toArray().isEmpty() && !luts.contains("effects"));
        const QJsonObject tr = run("effects", {{"kind", "transitions"}});
        CHECK(!tr["transition_types"].toArray().isEmpty() && tr.contains("lumas") && !tr.contains("luts"));
        const QJsonObject fx = run("effects", {{"kind", "effects"}});
        CHECK(!fx["effects"].toArray().isEmpty() && !fx.contains("luts"));
    }

    writeProject();
    const QString start = "V1: a[0-100|0-99]  V2:  A1: a[0-100|0-99]  A2:";
    CHECK_EQ(saved(), start);

    // Times as frames, seconds (25 fps) and timecode; ripple delete of a range on all tracks
    edit(R"([{"op":"delete_range","from":"0.4s","to":"00:00:00:20"}])");
    CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-90|20-99]  V2:  A1: a[0-10|0-9] a[10-90|20-99]  A2:"));

    // Dry run: result shown, file unchanged
    const QJsonObject dry = edit(R"([{"op":"split","at":50}])", true);
    CHECK(!dry["saved"].toBool());
    CHECK_EQ(dry["timeline"]["tracks"][0]["clips"].toArray().size(), 3);
    CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-90|20-99]  V2:  A1: a[0-10|0-9] a[10-90|20-99]  A2:"));

    // testEditAnswer: by default an edit answers with what changed (new clips with their ids, as `info` shows them)
    // and the timeline as a summary - an AI reads every answer
    {
        const auto answer = [](const char* ops) {
            return run("edit", {{"project", g_path}, {"ops", QString(ops)}, {"dry_run", true}, {"full", false}});
        };
        QJsonObject r = answer(R"([{"op":"split","at":50}])");
        const QJsonObject changes = r["changes"].toObject();
        const QJsonArray added = changes["added"].toArray(), changed = changes["changed"].toArray();
        CHECK_EQ(added.size(), 2); // the right halves on V1 and A1
        CHECK_EQ(changed.size(), 2);
        CHECK(!changes.contains("removed"));
        CHECK_EQ(added[0].toObject().value("start").toInt(), 50);
        CHECK(added[0].toObject().value("id").toInt() > 0);
        CHECK(!added[0].toObject().contains("timeline")); // only items of another timeline name it
        CHECK_EQ(changed[0].toObject().value("end").toInt(), 50);
        CHECK(!changed[0].toObject().contains("media")); // changed clips: their place and what changed
        CHECK(changed[0].toObject().contains("src_out"));
        const QJsonObject tl = r["timeline"].toObject();
        CHECK_EQ(tl["tracks"].toArray().at(0).toObject().value("clips").toInt(), 3);
        CHECK_EQ(tl["clips"].toInt(), 6);
        CHECK(tl["master"].isObject());
        const qsizetype compact = QJsonDocument(r).toJson(QJsonDocument::Compact).size();
        const qsizetype full = QJsonDocument(edit(R"([{"op":"split","at":50}])", true)).toJson(QJsonDocument::Compact).size();
        CHECK(compact < full);
        // Removed: ids and tracks; subtitles count like clips
        const int first = changed[0].toObject().value("id").toInt();
        r = answer(QString(R"([{"op":"delete","clips":[%1]},{"op":"subtitle","text":"Hi","at":5}])").arg(first).toUtf8().constData());
        const QJsonArray removed = r["changes"].toObject().value("removed").toArray();
        CHECK_EQ(removed.size(), 2); // with its linked partner
        CHECK(removed.at(0).toObject().value("id").toInt() == first || removed.at(1).toObject().value("id").toInt() == first);
        bool cue = false;
        for (const QJsonValue& v : r["changes"].toObject().value("added").toArray())
            cue |= v.toObject().value("track").toString() == "ST1" && v.toObject().value("text").toString() == "Hi";
        CHECK(cue);
        CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-90|20-99]  V2:  A1: a[0-10|0-9] a[10-90|20-99]  A2:"));
    }

    // In the app's own chat a command without a project works on "@app" - not `new` (it makes a file)
    {
        qputenv("SCHNEIDI_LIVE_SERVER", "test");
        QJsonObject args{{"summary", true}};
        CHECK(Cli::defaultToAppProject(*Cli::find("info"), args) && args["project"] == "@app");
        QJsonObject path{{"path", "/x/p.schneidi"}}; // under another name: normalize takes it
        CHECK(!Cli::defaultToAppProject(*Cli::find("info"), path));
        QJsonObject fresh{{"template", "vertical"}};
        CHECK(!Cli::defaultToAppProject(*Cli::find("new"), fresh) && !fresh.contains("project"));
        qunsetenv("SCHNEIDI_LIVE_SERVER");
        QJsonObject outside{{"summary", true}};
        CHECK(!Cli::defaultToAppProject(*Cli::find("info"), outside));
    }

    // An analysis without a file (small models in the app's chat): the error lists the project's media to copy
    CHECK(messageOf("highlights", {{"project", g_path}}).contains("; the media of the project: " + fakeMedia()));

    // A tool that is an op of edit (small models call "new_timeline"): the error has the call to make; others list the tools
    {
        const auto message = [](const QString& tool, const QJsonObject& args) {
            const QJsonObject r = Cli::Mcp::callTool({{"name", tool}, {"arguments", args}}, {}, {});
            return QJsonDocument::fromJson(r["content"][0]["text"].toString().toUtf8())["error"]["message"].toString();
        };
        const QString op = message("new_timeline", {{"project", "/x/p.schneidi"}, {"name", "Kills"}});
        CHECK(op.contains("an op of the edit tool"));
        CHECK(op.contains(R"({"ops":[{"name":"Kills","op":"new_timeline"}],"project":"/x/p.schneidi"})"));
        const QString other = message("cut_all", {});
        CHECK(other.startsWith("unknown tool cut_all (tools: ") && other.contains("edit") && other.contains("highlights"));
    }

    // No media file: the error says what 'media' is; "file"/"path" (other commands' names) are taken as 'media'
    CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"place","at":0}])"}}).contains("'media' is the file"));
    {
        const QJsonObject r = run("edit", {{"project", g_path}, {"ops", R"([{"op":"append","file":"/x/a.mp4","in":0,"out":5}])"},
                                           {"dry_run", true}});
        bool aliased = false;
        for (const QJsonValue& n : r["notes"].toArray()) aliased |= n.toString().contains("'file' read as 'media'");
        CHECK(aliased && r["changes"].toObject().contains("added"));
        CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-90|20-99]  V2:  A1: a[0-10|0-9] a[10-90|20-99]  A2:"));
    }

    // A failing op saves nothing (also not the ops before it)
    CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"split","at":50},{"op":"trim","clip":999}])"}}),
             QString("NOT_FOUND"));
    CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-90|20-99]  V2:  A1: a[0-10|0-9] a[10-90|20-99]  A2:"));

    // Several ranges at once, all in times before the cut (words of `transcribe`)
    edit(R"([{"op":"delete_range","ranges":[[60,70],[5,8]]}])");
    CHECK_EQ(saved(), QString("V1: a[0-5|0-4] a[5-7|8-9] a[7-57|20-69] a[57-77|80-99]  V2:  "
                              "A1: a[0-5|0-4] a[5-7|8-9] a[7-57|20-69] a[57-77|80-99]  A2:"));

    // Clear, then cut a source range list one after another (jump cut), title on top, delete with linked audio
    edit(R"([{"op":"clear"},
             {"op":"keep","media":"/x/a.mp4","ranges":[[0,10],[30,40],{"from":"2s","to":"3s"}]},
             {"op":"title","text":"Hi","at":5,"duration":10}])");
    CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-20|30-39] a[20-45|50-74]  V2: T[5-15|0-9]  "
                              "A1: a[0-10|0-9] a[10-20|30-39] a[20-45|50-74]  A2:"));
    // One clip under 'clips' (gemma4: trim clips:[1]) is that clip, with a note; several: one op each; "7" is 7
    {
        const int first = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
        const QJsonObject list = run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"trim","clips":[%1],"edge":"end","to":5}])").arg(first)},
                                              {"dry_run", true}});
        CHECK(!list["changes"]["changed"].toArray().isEmpty() && list["notes"][0].toString().contains("read as clip:"));
        const QJsonObject text = run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"trim","clip":"%1","edge":"end","to":5}])").arg(first)},
                                              {"dry_run", true}});
        CHECK(!text["changes"]["changed"].toArray().isEmpty());
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"trim","clips":[1,2],"edge":"end","to":5}])"}})
                  .contains("trim takes one clip: 'clip'"));
    }
    // Edits that change nothing or less than asked say so instead of an empty answer (12-B8, 03-#1); other changes
    // than clips are listed (a mixer op answered changes:{}, 08-#4); clear errors for a missing op, clips:"all",
    // at:true and a track far past the last (V99 made 97 empty tracks, 12-B6)
    {
        const QString before = saved();
        const auto notes = [](const char* op) {
            const QJsonObject r = run("edit", {{"project", g_path}, {"ops", QString("[%1]").arg(op)}, {"dry_run", true}});
            QStringList out;
            for (const QJsonValue& n : r["notes"].toArray()) out << n.toString();
            return out.join(" | ");
        };
        const int first = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
        const auto with = [first](const char* op) { return QString(op).arg(first); };
        CHECK(notes(R"({"op":"split","at":0})").startsWith("split: no clip runs across"));
        CHECK(notes(R"({"op":"split","at":999999})").startsWith("split: no clip runs across"));
        CHECK(notes(qPrintable(with(R"({"op":"move","clips":[%1],"by":-1000})"))).startsWith("move: moved by 0 of -1000"));
        CHECK(notes(qPrintable(with(R"({"op":"move","clips":[%1],"track_delta":-3})"))).contains("track_delta 0 of -3"));
        CHECK(notes(qPrintable(with(R"({"op":"trim","clip":%1,"edge":"start","by":-50})")))
                  .contains("start moved 0 of -50 frames: the file has no more material before the clip"));
        CHECK(notes(R"({"op":"delete_range","from":5000,"to":6000})") == "op 0 (delete_range): changed nothing");
        const QJsonObject mixer = run("edit", {{"project", g_path}, {"dry_run", true},
                                               {"ops", R"([{"op":"mixer","track":"master","volume_db":-3}])"}});
        CHECK(mixer["changes"]["other"].toArray() == QJsonArray{"master"} && !mixer.contains("notes"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"clips":[1]}])"}}).contains("missing 'op'"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"disable","clips":"all"}])"}})
                  .contains("'clips' must be a list of clip ids"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"split","at":true}])"}})
                  .contains("at: true is not a time"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"append","media":"/x/a.mp4","track":"V99"}])"}})
                  .contains("a new one comes at most one past the last"));
        CHECK(run("edit", {{"project", g_path}, {"dry_run", true},
                           {"ops", R"([{"op":"append","media":"/x/a.mp4","track":"V3"}])"}})["changes"]["added"].toArray().size() == 2);
        // A 1-2 frame gap after a clip (rounded seconds of retimed lengths, 03-#2) is closed with a note
        const QJsonObject gap = run("edit", {{"project", g_path}, {"dry_run", true},
                                             {"ops", R"([{"op":"keep","media":"/x/a.mp4","ranges":[[0,10]],"at":46}])"}});
        CHECK(gap["notes"][0].toString().contains("at 00:00:01:21 lay 1 frame(s) after the end of clip"));
        CHECK_EQ(gap["changes"]["added"][0]["start"].toInt(), 45);
        CHECK_EQ(saved(), before);
    }
    // align with a huge grid (every:1e12 seconds): refused, the casts to int were undefined
    for (const char* grid : {R"({"first":0,"every":1e12})", R"({"first":1e15,"every":1})", R"({"first":-1,"every":1})"})
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"align","events":[{"media":"/x/a.mp4","source":10}],"to":%1}])").arg(grid)}})
                  .contains("(align): to."));
    // keep with one range written another way (small models): taken with a note; no range at all: a whole example
    for (const char* op : {R"({"op":"keep","media":"/x/a.mp4","ranges":[0,10]})", R"({"op":"keep","media":"/x/a.mp4","range":[0,10]})",
                            R"({"op":"keep","media":"/x/a.mp4","from":0,"to":10})"}) {
        const QJsonObject r = run("edit", {{"project", g_path}, {"ops", QString("[%1]").arg(op)}, {"dry_run", true}});
        CHECK_EQ(r["changes"]["added"].toArray().size(), 2); // V1 and A1
        CHECK(r["notes"][0].toString().contains("read as ranges:[[from, to]]"));
    }
    CHECK(run("edit", {{"project", g_path}, {"ops", R"([{"op":"keep","media":"/x/a.mp4","ranges":[{"start":0,"end":10}]}])"},
                       {"dry_run", true}})["changes"]["added"].toArray().size() == 2);
    CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"keep","media":"/x/a.mp4"}])"}})
              .contains(R"("ranges":[["2s","5.5s"],["10s","12s"]])"));
    // A range that is no pair ("2s-5s", ["5s"], {from} without to) placed the whole file, silently: refused
    for (const char* ranges : {R"(["0-10","20-30","40-45"])", R"([["5"]])", R"([{"from":5}])", R"([{"start":5}])",
                               R"([[0,10],[20,30,40]])"}) {
        const QString msg = messageOf(
            "edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keep","media":"/x/a.mp4","ranges":%1}])").arg(ranges)}});
        Check::report(msg.startsWith("BAD_ARGUMENT") && msg.contains("is no range"), qPrintable(msg), __FILE__, __LINE__);
    }
    const QJsonObject info = run("info", {{"project", g_path}});
    const int secondId = info["timeline"]["tracks"][0]["clips"][1]["id"].toInt();
    edit(QString(R"([{"op":"delete","clips":[%1],"ripple":true}])").arg(secondId).toUtf8().constData());
    CHECK_EQ(saved(), QString("V1: a[0-10|0-9] a[10-35|50-74]  V2: T[5-15|0-9]  A1: a[0-10|0-9] a[10-35|50-74]  A2:"));

    // Unknown op and bad time report the op index
    try {
        edit(R"([{"op":"marker","at":3},{"op":"split","at":"x"}])");
        CHECK(false);
    } catch (const Cli::Error& e) {
        CHECK(e.message.startsWith("op 1 (split)"));
    }

    // Subtitles (list and single cue), an effect with checked parameters, tracks
    edit(R"([{"op":"subtitles","cues":[{"from":0,"to":10,"text":"One"},{"from":20,"to":"1s","text":"Two"}],"name":"AI"},
             {"op":"subtitle","text":"Three","at":30,"duration":100},
             {"op":"add_track","kind":"audio"},
             {"op":"add_track","kind":"audio","name":"Laser"},
             {"op":"remove_track","track":"V2"},
             {"op":"remove_track","track":"Laser"},
             {"op":"add_track","kind":"audio","at":null,"name":"Last"}])");
    {
        const QJsonArray all = run("info", {{"project", g_path}})["timeline"].toObject()["tracks"].toArray();
        CHECK_EQ(all.last().toObject()["name"].toString(), QString("Last"));
    }
    edit(R"([{"op":"remove_track","track":"Last"}])");
    QJsonObject tl = run("info", {{"project", g_path}})["timeline"].toObject();
    const QJsonArray cues = tl["subtitles"][0]["cues"].toArray();
    CHECK_EQ(tl["subtitles"][0]["name"].toString(), QString("AI"));
    CHECK_EQ(cues.size(), 3);
    CHECK_EQ(cues[1]["end"].toInt(), 25);
    CHECK_EQ(cues[2]["end"].toInt(), 130);
    // A cue stretched over the next one stops at it, and the answer says so (an AI merging two cues extended the
    // first before deleting the second and saw nothing happen)
    const QJsonObject stretched = run("edit", {{"project", g_path}, {"dry_run", true},
                                               {"ops", QString(R"([{"op":"subtitle","id":%1,"to":28}])").arg(cues[0]["id"].toInt())}});
    CHECK(stretched["notes"].toArray().at(0).toString().contains("is 0-20 instead of 0-28"));
    CHECK(!run("edit", {{"project", g_path}, {"dry_run", true},
                        {"ops", QString(R"([{"op":"subtitle","id":%1,"to":15}])").arg(cues[0]["id"].toInt())}})
               .contains("notes"));
    CHECK_EQ(tl["tracks"].toArray().size(), 4); // V1, A1, A2, A3
    const int firstId = tl["tracks"][0]["clips"][0]["id"].toInt();
    CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"effect","clips":[%1],"effect":"blur",
             "params":{"radius":3}}])").arg(firstId)}}), QString("BAD_ARGUMENT"));
    edit(QString(R"([{"op":"effect","clips":[%1],"effect":"blur","params":{"strength":500}},
                     {"op":"delete","clips":[%2]},
                     {"op":"subtitle","id":%3,"text":"Two!"}])")
             .arg(firstId).arg(cues[0]["id"].toInt()).arg(cues[1]["id"].toInt()).toUtf8().constData());
    tl = run("info", {{"project", g_path}})["timeline"].toObject();
    CHECK_EQ(tl["tracks"][0]["clips"][0]["effects"][0]["params"]["strength"].toDouble(), 100.0); // clamped
    // ... and the answer says so (review 25.11.: it answered ok, the agent believed 500 was set)
    CHECK(QJsonDocument(run("edit", {{"project", g_path}, {"dry_run", true},
                                     {"ops", QString(R"([{"op":"effect","clips":[%1],"effect":"blur","params":{"strength":500}}])")
                                                 .arg(firstId)}})["notes"].toArray())
              .toJson().contains("blur.strength 500 is outside its range: set to 100"));
    CHECK_EQ(tl["subtitles"][0]["cues"].toArray().size(), 2);
    CHECK_EQ(tl["subtitles"][0]["cues"][0]["text"].toString(), QString("Two!"));
    // Per-cue style override on op `subtitle`: create with style, update, clear single field, reset with style:null;
    // `info` and edit answers show only the override fields (normal cues have no `style` key)
    {
        CHECK(!tl["subtitles"][0]["cues"][0].toObject().contains("style"));
        const QString sp = dir.filePath("sub-style.schneidi");
        run("new", {{"project", sp}});
        const QJsonObject added = run("edit", {{"project", sp},
                                               {"ops", R"([{"op":"subtitle","text":"Plain","at":0,"duration":30},
                                                            {"op":"subtitle","text":"Styled","at":50,"duration":50,
                                                             "style":{"color":"#ff0000","size":72,"bold":true,"y":180,"box":false}}])"}});
        const QJsonArray addedList = added["changes"]["added"].toArray();
        CHECK_EQ(addedList.size(), 2);
        CHECK(!addedList[0].toObject().contains("style"));
        const QJsonObject addedCue = addedList[1].toObject();
        CHECK_EQ(addedCue["style"]["color"].toString(), QString("#ff0000"));
        CHECK_EQ(addedCue["style"]["size"].toDouble(), 72.0);
        CHECK(addedCue["style"]["bold"].toBool());
        CHECK_EQ(addedCue["style"]["y"].toDouble(), 180.0);
        CHECK(!addedCue["style"]["box"].toBool());
        CHECK(!addedCue["style"].toObject().contains("italic")); // unset fields omitted
        const int sid = addedCue["id"].toInt();
        const QJsonObject info1 = run("info", {{"project", sp}})["timeline"]["subtitles"][0].toObject();
        CHECK(!info1["cues"][0].toObject().contains("style"));
        const QJsonObject infoCue = info1["cues"][1].toObject();
        CHECK_EQ(infoCue["id"].toInt(), sid);
        CHECK_EQ(infoCue["style"]["color"].toString(), QString("#ff0000"));
        CHECK_EQ(infoCue["style"]["size"].toDouble(), 72.0);
        // Partial update + clear one field (null)
        const QJsonObject upd = run("edit", {{"project", sp},
                                             {"ops", QString(R"([{"op":"subtitle","id":%1,"style":{"italic":true,"bold":null}}])").arg(sid)}});
        const QJsonObject chg = upd["changes"]["changed"][0].toObject()["style"].toObject();
        CHECK(chg["italic"].toBool() && !chg.contains("bold") && chg["color"].toString() == "#ff0000");
        // Reset whole override with style:null -> answer reports style:null and `info` omits `style`
        const QJsonObject rst = run("edit", {{"project", sp},
                                             {"ops", QString(R"([{"op":"subtitle","id":%1,"style":null}])").arg(sid)}});
        CHECK(rst["changes"]["changed"][0].toObject()["style"].isNull());
        const QJsonObject info2 = run("info", {{"project", sp}})["timeline"]["subtitles"][0].toObject();
        CHECK(!info2["cues"][1].toObject().contains("style"));
        // A cue on a locked track: an error, not "ok" with nothing changed
        run("edit", {{"project", sp}, {"ops", R"([{"op":"track","track":"ST1","lock":true}])"}});
        const QString locked = messageOf("edit", {{"project", sp},
                                                  {"ops", QString(R"([{"op":"subtitle","id":%1,"style":{"bold":true}}])").arg(sid)}});
        CHECK(locked.contains("locked"));
        const QString lockedText = messageOf("edit", {{"project", sp},
                                                      {"ops", QString(R"([{"op":"subtitle","id":%1,"text":"New"}])").arg(sid)}});
        CHECK(lockedText.contains("locked"));
    }
    // Without ops / an empty list: says what came and shows an example (Qwen 4B repeated it 8 times, 26.11.)
    {
        const QString missing = messageOf("edit", {{"project", g_path}, {"dry_run", true}});
        CHECK(missing.contains("BAD_ARGUMENT: missing 'ops'"));
        CHECK(missing.contains(R"(ops:[{"op":"move")"));
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", QJsonArray{}}}).contains("'ops' is an empty list"));
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", 5}}).contains("'ops' is 5, not a list"));
        // An unknown clip id: the ids there are, per track (models guessed 1 and 3)
        const QString unknown = messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                                   {"ops", R"([{"op":"move","clips":[99999],"to":0}])"}});
        CHECK(unknown.contains("no clip or subtitle with id 99999 (clips here: V1 " + QString::number(firstId)));
        // An unknown effect preset names the ones there are (a 9B model guessed 'game', 26.11.)
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                 {"ops", QString(R"([{"op":"effect","clips":[%1],"preset":"game"}])").arg(firstId)}})
                  .contains("There are: edit"));
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                 {"ops", R"([{"op":"trim","clip":99999}])"}})
                  .contains("no clip with id 99999 (clips here: V1 " + QString::number(firstId)));
    }
    // move takes subtitle ids too (its comment said so, it answered "no clip with id"); 'to' places the first id given
    {
        const int cue = tl["subtitles"][0]["cues"].toArray().last()["id"].toInt();
        const QJsonObject moved = run("edit", {{"project", g_path}, {"dry_run", true},
                                               {"ops", QString(R"([{"op":"move","clips":[%1],"to":5000}])").arg(cue)}});
        int start = -1;
        for (const QJsonValue& c : moved["timeline"]["subtitles"][0]["cues"].toArray())
            if (c["id"].toInt() == cue) start = c["start"].toInt();
        CHECK_EQ(start, 5000);
    }

    // Restore = undo of the last edit (and restore again = redo)
    run("restore", {{"project", g_path}});
    tl = run("info", {{"project", g_path}})["timeline"].toObject();
    CHECK(!tl["tracks"][0]["clips"][0].toObject().contains("effects"));
    CHECK_EQ(tl["subtitles"][0]["cues"].toArray().size(), 3);
    run("restore", {{"project", g_path}});
    tl = run("info", {{"project", g_path}})["timeline"].toObject();
    CHECK_EQ(tl["subtitles"][0]["cues"].toArray().size(), 2);
    CHECK_EQ(errorOf("restore", {{"project", g_path}, {"backup", "999"}}), QString("NOT_FOUND"));
    // Several timelines, the open one empty: backups count the clips of all of them and list them, restore answers
    // with every timeline (both said 0 clips / only the open one right after `direct` made a new timeline)
    {
        const QString multi = dir.filePath("multi.schneidi");
        QFile::copy(g_path, multi); // (clips on its open timeline)
        run("edit", {{"project", multi}, {"ops", R"([{"op":"new_timeline","name":"Empty"}])"}});
        run("edit", {{"project", multi}, {"ops", R"([{"op":"mixer","track":"master","volume_db":-3}])"}});
        const QJsonObject newest = run("backups", {{"project", multi}})["backups"][0].toObject();
        CHECK(newest["clips"].toInt() >= 1);
        CHECK_EQ(newest["timelines"].toArray().size(), 2);
        const QJsonObject r = run("restore", {{"project", multi}});
        CHECK_EQ(r["timelines"].toArray().size(), 2);
    }

    // Someone else (the app, other AI edits) saving: writing commands wait up to 30 s - ten edits at once on a busy
    // machine take turns longer than 5 s -, then give up; reading works
    {
        auto held = ProjectFile::lock(g_path, 0);
        CHECK(held != nullptr);
        std::thread release([&held] {
            std::this_thread::sleep_for(std::chrono::seconds(8));
            held.reset();
        });
        QElapsedTimer waited;
        waited.start();
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"marker","at":1}])"}}), QString("none"));
        release.join();
        CHECK(waited.elapsed() >= 7000);
        held = ProjectFile::lock(g_path, 0);
        CHECK(held != nullptr);
        waited.restart();
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"marker","at":1}])"}}), QString("PROJECT_LOCKED"));
        CHECK(waited.elapsed() >= ProjectFile::kCliLockWaitMs - 1000);
        CHECK_EQ(errorOf("info", {{"project", g_path}}), QString("none"));
    }
    // A writer that did not wait for the lock (another TMPDIR: a sandboxed app, a container) changed the file while
    // this command ran: nothing is saved over its change
    {
        QFile f(g_path);
        CHECK(f.open(QIODevice::ReadOnly));
        const QByteArray before = f.readAll();
        f.close();
        QString code;
        {
            Cli::detail::Session s(g_path, Cli::detail::Session::Access::Write);
            QJsonObject other = QJsonDocument::fromJson(before).object();
            other["changedBy"] = "someone else";
            CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(other).toJson());
            f.close();
            try {
                s.save();
            } catch (const Cli::Error& e) {
                code = e.code;
            }
        }
        CHECK_EQ(code, QString("PROJECT_CHANGED"));
        CHECK(f.open(QIODevice::ReadOnly));
        CHECK(f.readAll().contains("someone else"));
        f.close();
        CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(before);
        f.close();
        {
            Cli::detail::Session s(g_path, Cli::detail::Session::Access::Write);
            CHECK_EQ(errorOf("info", {{"project", g_path}}), QString("none"));
            s.save(); // unchanged since loading: saved
        }
    }

    // Several timelines: a new one gets edited by the following ops, the app keeps opening the old one;
    // `timeline` selects one for edit/info, place_timeline nests it, compound/decompose
    {
        const QJsonObject r = edit(R"([{"op":"new_timeline","name":"Short"},
                                       {"op":"append","media":"/x/a.mp4","in":0,"out":20}])");
        CHECK_EQ(std::as_const(r)["timeline"]["name"].toString(), QString("Short"));
        CHECK_EQ(r["timelines"].toArray().size(), 2);
        ProjectData d;
        ProjectFile::load(g_path, &d, nullptr);
        CHECK_EQ(d.currentSequence, 1); // still the first one
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"new_timeline","name":"short"}])"}}),
                 QString("EXISTS"));
        CHECK_EQ(errorOf("info", {{"project", g_path}, {"timeline", "Nope"}}), QString("NOT_FOUND"));
        QJsonObject other = run("info", {{"project", g_path}, {"timeline", "short"}})["timeline"].toObject();
        CHECK_EQ(other["length"].toInt(), 20);
        const int shortId = other["id"].toInt();
        // The open timeline empty, the cut in the new one: `check` and `render` name both (an AI got "the timeline is
        // empty" and had to guess that the file still opens Timeline 1)
        const QString emptyOpen = g_path + ".empty.schneidi";
        QFile::remove(emptyOpen);
        QFile::copy(g_path, emptyOpen);
        run("edit", {{"project", emptyOpen}, {"ops", R"([{"op":"clear"}])"}});
        const QString empty = messageOf("check", {{"project", emptyOpen}});
        CHECK(empty.startsWith("EMPTY: the timeline 1 ") && empty.contains(QString("%1 \"Short\"").arg(shortId)));
        CHECK(messageOf("render", {{"project", emptyOpen}, {"out", g_path + ".mp4"}}).contains("pass 'timeline'"));

        edit(R"([{"op":"clear"},{"op":"place_timeline","timeline":"Short","at":0}])");
        QJsonObject tl = run("info", {{"project", g_path}})["timeline"].toObject();
        CHECK_EQ(tl["tracks"][0]["clips"][0]["kind"].toString(), QString("compound"));
        CHECK_EQ(tl["length"].toInt(), 20);
        // the nested timeline cannot go
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"remove_timeline","timeline":%1}])").arg(shortId)}}),
                 QString("FAILED"));
        const int nested = tl["tracks"][0]["clips"][0]["id"].toInt();
        edit(QString(R"([{"op":"decompose","clips":[%1]},{"op":"remove_timeline","timeline":%2},
                         {"op":"split","at":10}])").arg(nested).arg(shortId).toUtf8().constData());
        tl = run("info", {{"project", g_path}})["timeline"].toObject();
        CHECK_EQ(tl["tracks"][0]["clips"].toArray().size(), 2);
        CHECK_EQ(tl["tracks"][0]["clips"][0]["kind"].toString(), QString("media"));
        const int a = tl["tracks"][0]["clips"][0]["id"].toInt(), b = tl["tracks"][0]["clips"][1]["id"].toInt();
        const QJsonObject c = edit(QString(R"([{"op":"compound","clips":[%1,%2],"name":"Both"}])").arg(a).arg(b).toUtf8().constData());
        CHECK_EQ(c["timeline"]["tracks"][0]["clips"].toArray().size(), 1);
        CHECK_EQ(c["timelines"][1]["name"].toString(), QString("Both"));
        CHECK(c["timelines"][1]["compound"].toBool());
        // Edit inside the compound clip, open it next time in the app
        edit(R"([{"op":"timeline","timeline":"Both","open":true},{"op":"marker","at":2}])");
        ProjectFile::load(g_path, &d, nullptr);
        CHECK_EQ(d.timeline.markers, QVector<int>{2});
        edit(R"([{"op":"duplicate_timeline","name":"Copy","switch":true},{"op":"rename_timeline","name":"Copy 2"}])");
        CHECK_EQ(run("info", {{"project", g_path}})["timelines"].toArray().size(), 3);
        CHECK_EQ(run("info", {{"project", g_path}, {"timeline", "Copy 2"}})["timeline"].toObject()["markers"].toArray().at(0).toInt(), 2);
    }

    // Look: grade (wheels, sliders, reset), transform, keyframes (times = timeline frames), copy attributes
    {
        edit(R"([{"op":"timeline","timeline":1,"open":true},{"op":"clear"},
                 {"op":"append","media":"/x/a.mp4","in":0,"out":40},{"op":"append","media":"/x/a.mp4","in":50,"out":90}])");
        QJsonObject tl = run("info", {{"project", g_path}})["timeline"].toObject();
        const int v1 = tl["tracks"][0]["clips"][0]["id"].toInt(), v2 = tl["tracks"][0]["clips"][1]["id"].toInt();
        int a1 = 0, a1Track = 0;
        for (int i = 0; i < tl["tracks"].toArray().size(); ++i)
            if (tl["tracks"][i]["track"].toString() == "A1") {
                a1 = tl["tracks"][i]["clips"][0]["id"].toInt();
                a1Track = i;
            }
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"color","clips":[%1],"lift":{"q":1}}])").arg(v1)}}),
                 QString("BAD_ARGUMENT"));
        edit(QString(R"([{"op":"color","clips":[%1],"gain":{"y":1.2,"b":0.9},"saturation":70,"temperature":9000},
                         {"op":"transform","clips":[%1],"zoom":1.5,"x":100,"opacity":80},
                         {"op":"keyframe","clips":[%1],"param":"opacity","keys":[{"at":5,"value":0},{"at":30,"value":100,"ease":"ease_in"}]},
                         {"op":"keyframe","clips":[%1],"param":"grade.liftY","at":10,"value":0.1},
                         {"op":"keyframe","clips":[%2],"param":"volume","at":20,"value":-6}])")
                 .arg(v1).arg(a1).toUtf8().constData());
        const auto firstClip = [] { return run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0].toObject(); };
        const QJsonObject c = firstClip();
        const QJsonObject grade = c["effects"][0]["params"].toObject();
        CHECK_EQ(c["effects"][0]["effect"].toString(), QString("grade"));
        CHECK_EQ(grade["gainY"].toDouble(), 1.2);
        CHECK_EQ(grade["gainB"].toDouble(), 0.9);
        CHECK_EQ(grade["temperature"].toDouble(), 4000.0); // clamped
        CHECK_EQ(c["transform"]["zoom_x"].toDouble(), 1.5);
        CHECK_EQ(c["transform"]["x"].toDouble(), 100.0);
        const QJsonArray op = c["keyframes"]["opacity"].toArray();
        CHECK_EQ(op.size(), 2);
        CHECK_EQ(op[1]["at"].toInt(), 30);
        CHECK_EQ(op[1]["ease"].toString(), QString("ease_in"));
        CHECK_EQ(c["keyframes"]["grade.liftY"][0]["value"].toDouble(), 0.1);
        CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["tracks"][a1Track]["clips"][0]["keyframes"]["volume"][0]["value"].toDouble(), -6.0);
        // Keyframed opacity: transform sets a keyframe at `at` instead of the static value
        edit(QString(R"([{"op":"transform","clips":[%1],"opacity":50,"at":20},
                         {"op":"keyframe","clips":[%1],"param":"opacity","at":5,"remove":true},
                         {"op":"color","clips":[%1],"reset":["gainY"]}])").arg(v1).toUtf8().constData());
        const QJsonObject c2 = firstClip();
        CHECK_EQ(c2["keyframes"]["opacity"].toArray().size(), 2);
        CHECK_EQ(c2["keyframes"]["opacity"][0]["at"].toInt(), 20);
        CHECK_EQ(c2["effects"][0]["params"]["gainY"].toDouble(), 1.0);
        // Move a keyframe (value and ease stay); Inspector section switches (values stay, `info` shows them off)
        edit(QString(R"([{"op":"keyframe","clips":[%1],"param":"opacity","at":20,"move_to":25},
                         {"op":"transform","clips":[%1],"transform_on":false,"opacity_on":false}])").arg(v1).toUtf8().constData());
        const QJsonObject c3 = firstClip();
        CHECK_EQ(c3["keyframes"]["opacity"][0]["at"].toInt(), 25);
        CHECK_EQ(c3["keyframes"]["opacity"][0]["value"].toDouble(), 50.0);
        CHECK_EQ(c3["transform"]["transform_on"].toBool(true), false);
        CHECK_EQ(c3["transform"]["opacity_on"].toBool(true), false);
        CHECK(!c3["transform"].toObject().contains("crop_on"));
        CHECK_EQ(c3["transform"]["zoom_x"].toDouble(), 1.5);
        edit(QString(R"([{"op":"transform","clips":[%1],"transform_on":true,"opacity_on":true}])").arg(v1).toUtf8().constData());
        CHECK(!firstClip()["transform"].toObject().contains("transform_on"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"opacity","at":3,"move_to":9}])").arg(v1)}}),
                 QString("NOT_FOUND"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"transform","clips":[%1],"crop_on":1}])").arg(v1)}}),
                 QString("BAD_ARGUMENT"));
        // Copy the grade (only) to the second clip, then remove the first one's grade
        edit(QString(R"([{"op":"copy_attributes","from":%1,"clips":[%2],"attributes":["color"]},
                         {"op":"color","clips":[%1],"reset":true}])").arg(v1).arg(v2).toUtf8().constData());
        tl = run("info", {{"project", g_path}})["timeline"].toObject();
        CHECK(!tl["tracks"][0]["clips"][0].toObject().contains("effects"));
        CHECK_EQ(tl["tracks"][0]["clips"][1]["effects"][0]["params"]["saturation"].toDouble(), 70.0);
        CHECK(!tl["tracks"][0]["clips"][1].toObject().contains("transform"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"blur.nope","at":1}])").arg(v1)}}),
                 QString("BAD_ARGUMENT"));
        // Keyframe times outside the clip (AI run 2026-10-28: zoom keys at "0s"/"2s" on a later clip all landed on
        // its first frame, one key, no zoom) and unknown keys are errors that say how; the clip's end is its last frame
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"at":0,"value":1},{"at":20,"value":1.5}]}])").arg(v2)}})
                  .contains("offset"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","keyframes":[{"at":45,"value":1}]}])").arg(v2)}})
                  .contains("unknown key 'keyframes'"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom","keys":[{"time":45,"value":1}]}])").arg(v2)}})
                  .contains("unknown key 'time'"));
        {
            const QJsonObject r = run("edit", {{"project", g_path}, {"dry_run", true}, {"ops", QString(R"([{"op":"keyframe","clips":[%1],"param":"zoom",
                "keys":[{"at":{"clip":%1,"offset":0},"value":1},{"at":{"clip":%1,"offset":"0.4s"},"value":1.5},{"at":80,"value":2}]}])").arg(v2)}});
            const QJsonArray zoom = std::as_const(r)["timeline"]["tracks"][0]["clips"][1]["keyframes"]["zoom"].toArray();
            if (CHECK_EQ(zoom.size(), 3)) {
                CHECK_EQ(zoom[1]["at"].toInt(), 50);
                CHECK_EQ(zoom[2]["at"].toInt(), 79);
            }
            // Several clips, one time: the clip it is in gets the key, the other one is left alone with a note
            const QJsonObject both = run("edit", {{"project", g_path}, {"dry_run", true}, {"ops", QString(R"([{"op":"keyframe","clips":[%1,%2],"param":"x","at":45,"value":10}])").arg(v1).arg(v2)}});
            CHECK(both["notes"][0].toString().contains("left alone"));
        }

        // Windows: add (first free number), shape/fill/correction, keyframes, listed apart in `info`, remove
        const QJsonObject added = run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"window","clips":[%1],"add":"rectangle",
            "x":70,"width":20,"fill":"pixelate","amount":30,"saturation":0}])").arg(v1)}});
        CHECK(added["notes"].toArray().contains(QJsonValue("window 1 added")));
        edit(QString(R"([{"op":"window","clips":[%1],"add":"ellipse","invert":true,"exposure":-1},
                         {"op":"keyframe","clips":[%1],"param":"grade.w1.x","keys":[{"at":0,"value":20},{"at":20,"value":80}]}])")
                 .arg(v1).toUtf8().constData());
        const QJsonObject w = firstClip();
        const QJsonArray wins = w["effects"][0]["windows"].toArray();
        CHECK_EQ(wins.size(), 2);
        CHECK_EQ(wins[0]["window"].toInt(), 1);
        CHECK_EQ(wins[0]["shape"].toString(), QString("rectangle"));
        CHECK_EQ(wins[0]["fill"].toString(), QString("pixelate"));
        CHECK_EQ(wins[0]["amount"].toDouble(), 30.0);
        // The help gives the pixelate scale (100 = 1/50 of the height, fine enough to keep blocks over a name)
        CHECK(QString(QJsonDocument(run("help", {{"command", "edit"}, {"op", "window"}})).toJson())
                  .contains("amount 100 = 1/50 of the picture height"));
        CHECK_EQ(wins[0]["saturation"].toDouble(), 0.0);
        CHECK_EQ(wins[0]["width"].toDouble(), 20.0);
        CHECK_EQ(wins[1]["shape"].toString(), QString("ellipse"));
        CHECK_EQ(wins[1]["invert"].toBool(), true);
        CHECK(!w["effects"][0]["params"].toObject().contains("w1.x"));
        CHECK_EQ(w["keyframes"]["grade.w1.x"][1]["value"].toDouble(), 80.0);
        // A keyframed value gets a keyframe at `at`
        edit(QString(R"([{"op":"window","clips":[%1],"window":1,"x":50,"at":10}])").arg(v1).toUtf8().constData());
        const QJsonObject wk = firstClip();
        CHECK_EQ(wk["keyframes"]["grade.w1.x"].toArray().size(), 3);
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"window","clips":[%1],"window":3,"x":1}])").arg(v1)}}),
                 QString("NOT_FOUND"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"window","clips":[%1],"window":1,"fill":"smear"}])").arg(v1)}}),
                 QString("BAD_ARGUMENT"));
        edit(QString(R"([{"op":"window","clips":[%1],"window":1,"remove":true}])").arg(v1).toUtf8().constData());
        const QJsonObject w2 = firstClip();
        CHECK_EQ(w2["effects"][0]["windows"].toArray().size(), 1);
        CHECK_EQ(w2["effects"][0]["windows"][0]["window"].toInt(), 2);
        CHECK(!w2["keyframes"].toObject().contains("grade.w1.x"));
        edit(QString(R"([{"op":"window","clips":[%1],"window":2,"remove":true}])").arg(v1).toUtf8().constData());
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"track_window","clips":[%1],"window":1}])").arg(v1)}}),
                 QString("NOT_FOUND"));
    }

    // Edit page: trim modes, transitions, title style, tracks, link, speed ramp, markers, media pool, copy, insert
    {
        const auto ids = [] {
            const QJsonArray clips = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"].toArray();
            QVector<int> out;
            for (const QJsonValue& c : clips) out << c["id"].toInt();
            return out;
        };
        const auto v1 = [] { return saved().section("  ", 0, 0); };
        const auto ed = [](const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); };
        ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":40},{"op":"append","media":"/x/a.mp4","in":50,"out":90}])");
        CHECK_EQ(v1(), QString("V1: a[0-40|0-39] a[40-80|50-89]"));
        QVector<int> c = ids();
        ed(QString(R"([{"op":"trim","clip":%1,"edge":"end","by":-5,"mode":"roll"}])").arg(c[0]));
        CHECK_EQ(v1(), QString("V1: a[0-35|0-34] a[35-80|45-89]"));
        ed(QString(R"([{"op":"trim","clip":%1,"by":3,"mode":"slip"}])").arg(c[1]));
        CHECK_EQ(v1(), QString("V1: a[0-35|0-34] a[35-80|48-92]"));
        ed(QString(R"([{"op":"trim","clip":%1,"edge":"end","by":-10,"mode":"ripple"}])").arg(c[0]));
        CHECK_EQ(v1(), QString("V1: a[0-25|0-24] a[25-70|48-92]"));
        ed(QString(R"([{"op":"trim","clip":%1,"edge":"end","to":10}])").arg(c[0]));
        CHECK_EQ(v1(), QString("V1: a[0-10|0-9] a[25-70|48-92]"));
        ed(QString(R"([{"op":"move","clips":[%1],"to":10}])").arg(c[1]));
        // Transition: dip to color, 10 frames, at the cut; then remove
        QJsonObject r = ed(R"([{"op":"transition","at":11,"type":"dip_color","color":"#ffffff","length":10,"kind":"video"}])");
        QJsonObject left = std::as_const(r)["timeline"]["tracks"][0]["clips"][0].toObject();
        CHECK_EQ(std::as_const(left)["transition_out"].toInt(), 10);
        CHECK_EQ(std::as_const(left)["transition_out_style"]["type"].toString(), QString("dip_color"));
        CHECK_EQ(std::as_const(left)["transition_out_style"]["color"].toString(), QString("#ffffff"));
        CHECK(!std::as_const(r)["timeline"]["tracks"][2]["clips"][0].toObject().contains("transition_out")); // video only
        r = ed(R"([{"op":"transition","at":10,"remove":true}])");
        CHECK(!std::as_const(r)["timeline"]["tracks"][0]["clips"][0].toObject().contains("transition_out"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":10,"type":"zoom"}])"}}), QString("BAD_ARGUMENT"));
        // Validation (12-B7): the type before the material, length 0 or longer than a clip, `at` far from a cut
        // (it faded the timeline start in), duration for length; a title ending at the cut does not fade out
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":10,"type":"zoom","length":2}])"}})
                  .contains("type must be cross_dissolve"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":10,"length":0}])"}})
                  .contains("length must be at least 1 frame"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":10,"length":500,"trim":true}])"}})
                  .contains("length 500 frames is longer than clip"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":30}])"}}).contains("no cut at"));
        CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"transition","at":10,"duration":4}])"}})
                  .contains("use 'length'"));
        {
            const QJsonObject d = run("edit", {{"project", g_path}, {"dry_run", true},
                                               {"ops", R"([{"op":"title","text":"T","at":0,"duration":10,"track":"V2"},
                                                           {"op":"transition","at":10,"length":4,"trim":true}])"}});
            bool dissolve = false, titleFade = false;
            for (const QJsonValue& t : d["timeline"]["tracks"].toArray())
                for (const QJsonValue& x : t["clips"].toArray()) {
                    if (t["track"] == "V1" && x["transition_out"].toInt() == 4) dissolve = true;
                    if (t["track"] == "V2" && x.toObject().contains("transition_out")) titleFade = true;
                }
            CHECK(dissolve && !titleFade);
        }
        // Title with style, then change it
        r = ed(R"([{"op":"title","text":"Hello
World","at":0,"duration":20,"track":"V2","color":"#ff0000","bold":true,"box":true,"y":-300,"align":"left"}])");
        QJsonObject title = std::as_const(r)["timeline"]["tracks"][1]["clips"][0].toObject();
        CHECK_EQ(std::as_const(title)["style"]["color"].toString(), QString("#ff0000"));
        CHECK_EQ(std::as_const(title)["style"]["align"].toString(), QString("left"));
        CHECK_EQ(std::as_const(title)["end"].toInt(), 20);
        r = ed(QString(R"([{"op":"title","clip":%1,"text":"Bye","size":120}])").arg(std::as_const(title)["id"].toInt()));
        title = std::as_const(r)["timeline"]["tracks"][1]["clips"][0].toObject();
        CHECK_EQ(std::as_const(title)["text"].toString(), QString("Bye"));
        CHECK_EQ(std::as_const(title)["style"]["size"].toDouble(), 120.0);
        CHECK(std::as_const(title)["style"]["bold"].toBool());
        // Tracks: name, color, lock (locked tracks are left alone by later ops); subtitle track style
        r = ed(R"([{"op":"track","track":"V2","name":"Titles","color":"teal","lock":true},
                   {"op":"add_subtitle_track","name":"DE"},{"op":"track","track":"ST2","size":60,"box":false},
                   {"op":"mixer","track":"A1","pan":-50}])");
        CHECK_EQ(std::as_const(r)["timeline"]["tracks"][1]["name"].toString(), QString("Titles"));
        CHECK(std::as_const(r)["timeline"]["tracks"][1]["locked"].toBool());
        const QJsonArray subs = std::as_const(r)["timeline"]["subtitles"].toArray();
        CHECK_EQ(subs.last()["name"].toString(), QString("DE"));
        CHECK_EQ(subs.last()["style"]["size"].toDouble(), 60.0);
        CHECK(!subs.last()["style"]["box"].toBool());
        // add_subtitle_track copy_from: copies cues (with fresh ids) and style; original stays untouched
        {
            const int srcIdx = int(subs.size());
            ed(QString(R"([{"op":"subtitle","track":"ST%1","at":10,"to":40,"text":"Hallo Welt"},
                           {"op":"subtitle","track":"ST%1","at":50,"to":90,"text":"Wie geht's?"}])")
                   .arg(srcIdx));
            const QJsonObject copied =
                ed(QString(R"json([{"op":"add_subtitle_track","copy_from":"ST%1","name":"DE (Englisch)"}])json").arg(srcIdx));
            const QJsonArray after = copied["timeline"]["subtitles"].toArray();
            if (CHECK_EQ(int(after.size()), srcIdx + 1)) {
                const QJsonObject orig = after[srcIdx - 1].toObject();
                const QJsonObject copy = after[srcIdx].toObject();
                CHECK_EQ(copy["name"].toString(), QString("DE (Englisch)"));
                CHECK_EQ(copy["style"]["size"].toDouble(), 60.0);
                CHECK(!copy["style"]["box"].toBool());
                const QJsonArray origCues = orig["cues"].toArray(), copyCues = copy["cues"].toArray();
                if (CHECK_EQ(int(copyCues.size()), 2)) {
                    CHECK_EQ(copyCues[0]["start"].toInt(), 10);
                    CHECK_EQ(copyCues[0]["end"].toInt(), 40);
                    CHECK_EQ(copyCues[0]["text"].toString(), QString("Hallo Welt"));
                    CHECK(copyCues[0]["id"].toInt() != origCues[0]["id"].toInt());
                    CHECK_EQ(copyCues[1]["start"].toInt(), 50);
                    CHECK_EQ(copyCues[1]["end"].toInt(), 90);
                    CHECK_EQ(copyCues[1]["text"].toString(), QString("Wie geht's?"));
                    // Updating translated cue text on the copy leaves the original untouched
                    const QJsonObject updated =
                        ed(QString(R"([{"op":"subtitle","id":%1,"text":"Hello world"}])").arg(copyCues[0]["id"].toInt()));
                    const QJsonArray now = updated["timeline"]["subtitles"].toArray();
                    CHECK_EQ(now[srcIdx - 1]["cues"][0]["text"].toString(), QString("Hallo Welt"));
                    CHECK_EQ(now[srcIdx]["cues"][0]["text"].toString(), QString("Hello world"));
                }
            }
            CHECK(messageOf("edit", {{"project", g_path}, {"ops", R"([{"op":"add_subtitle_track","copy_from":"ST99"}])"}})
                      .startsWith("NOT_FOUND"));
            ed(QString(R"([{"op":"remove_track","track":"ST%1"}])").arg(srcIdx + 1));
        }
        ed(QString(R"([{"op":"track","track":"V2","lock":false},{"op":"remove_track","track":"ST%1"}])").arg(subs.size()));
        CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["subtitles"].toArray().size(), int(subs.size()) - 1);
        // move_to and lock together: the moved track is locked, not the one that slid into its place
        {
            const QJsonObject moved = run("edit", {{"project", g_path}, {"dry_run", true},
                                                   {"ops", R"([{"op":"track","track":"V1","move_to":"V2","lock":true}])"}});
            const QJsonArray tracks = moved["timeline"]["tracks"].toArray();
            CHECK_EQ(tracks[0]["name"].toString(), QString("Titles"));
            CHECK(!tracks[0]["locked"].toBool());
            CHECK(tracks[1]["name"].toString() != QString("Titles"));
            CHECK(tracks[1]["locked"].toBool());
        }
        // trim/move 'by' as 2.5 (meant: seconds) or true did nothing and answered ok: refused like other times
        for (const char* op : {R"({"op":"trim","clip":%1,"by":2.5})", R"({"op":"trim","clip":%1,"by":true})",
                               R"({"op":"move","clips":[%1],"by":-1.5})"}) {
            const QString msg = messageOf("edit", {{"project", g_path}, {"ops", QString("[%1]").arg(QString(op).arg(ids()[0]))}});
            Check::report(msg.startsWith("BAD_ARGUMENT") && msg.contains("by"), qPrintable(msg), __FILE__, __LINE__);
        }
        // Unlink: moving the video leaves the audio
        c = ids();
        ed(QString(R"([{"op":"unlink","clips":[%1]},{"op":"move","clips":[%1],"by":5}])").arg(c[0]));
        CHECK_EQ(v1(), QString("V1: a[5-15|0-9] a[15-55|53-92]")); // overwrites the start of the next clip
        CHECK(saved().contains("A1: a[0-10|0-9]"));
        // Speed ramp: 2x from frame 30 on (the rest of the clip gets shorter)
        r = ed(QString(R"([{"op":"speed_ramp","clip":%1,"points":[{"at":30,"speed":2}]}])").arg(c[1]));
        const QJsonObject ramped = std::as_const(r)["timeline"]["tracks"][0]["clips"][1].toObject();
        CHECK_EQ(std::as_const(ramped)["speed_ramp"][0]["at"].toInt(), 30);
        CHECK_EQ(std::as_const(ramped)["end"].toInt(), 30 + 13); // 25 frames at 2x
        {
            // `at` means the clip as it is now (03-#4: the old points went first, the same frame meant another
            // picture): 35 shows the file 5 * 2 frames after the point, which lies at 40 without the ramp
            const auto ramp = [&](const QString& points) {
                const QJsonObject d = run("edit", {{"project", g_path}, {"dry_run", true},
                                                   {"ops", QString(R"([{"op":"speed_ramp","clip":%1,"points":%2}])").arg(c[1]).arg(points)}});
                for (const QJsonValue& x : d["timeline"]["tracks"][0]["clips"].toArray())
                    if (x["id"].toInt() == c[1]) return x.toObject();
                return QJsonObject{};
            };
            CHECK_EQ(ramp(R"([{"at":30,"speed":2}])")["speed_ramp"][0]["at"].toInt(), 30);
            CHECK_EQ(ramp(R"([{"at":35,"speed":2}])")["speed_ramp"][0]["at"].toInt(), 40);
            // A point at the clip's first frame = the speed from the start (03-#3: "not inside the clip")
            const int start = std::as_const(ramped)["start"].toInt();
            const QJsonObject fromStart = ramp(QString(R"([{"at":%1,"speed":2},{"at":%2,"speed":1}])").arg(start).arg(start + 10));
            CHECK_EQ(fromStart["speed"].toDouble(), 2.0);
            CHECK_EQ(fromStart["speed_ramp"].toArray().size(), 1);
        }
        ed(QString(R"([{"op":"speed_ramp","clip":%1,"clear":true},{"op":"speed","clips":[%1],"freeze":true,"ripple":false}])").arg(c[1]));
        CHECK(run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][1]["freeze"].toBool());
        // Markers and In/Out; Media Pool organisation
        r = ed(R"([{"op":"marker","at":1,"remove":true},{"op":"marker","at":7},{"op":"marks","in":2,"out":12},
                   {"op":"media","media":"/x/a.mp4","bin":"Interviews/Day 1","color":"orange","flags":["red"],"in":5}])");
        CHECK_EQ(std::as_const(r)["timeline"]["markers"].toArray(), QJsonArray{7});
        CHECK_EQ(std::as_const(r)["timeline"]["mark_out"].toInt(), 12);
        const QJsonObject media = run("info", {{"project", g_path}})["media"][0].toObject();
        CHECK_EQ(std::as_const(media)["bin"].toString(), QString("Interviews/Day 1"));
        // Bins: rename, move to the top level, remove (the media move up, nothing is deleted)
        ed(R"([{"op":"bin","bin":"interviews/day 1","rename":"Monday"},{"op":"bin","bin":"Archive"},
               {"op":"bin","bin":"Interviews/Monday","into":"Archive"}])");
        CHECK_EQ(run("info", {{"project", g_path}})["media"][0]["bin"].toString(), QString("Archive/Monday"));
        ed(R"([{"op":"bin","bin":"Archive/Monday","remove":true}])");
        CHECK_EQ(run("info", {{"project", g_path}})["media"][0]["bin"].toString(), QString("Archive"));
        // "Master" alone is the root bin, not a new sub-bin of that name (as in watch folders)
        ed(R"([{"op":"bin","bin":"Archive","into":"master"},{"op":"media","media":"/x/a.mp4","bin":"Master"}])");
        CHECK(!run("info", {{"project", g_path}})["media"][0].toObject().contains("bin"));
        ed(R"([{"op":"media","media":"/x/a.mp4","bin":"Archive"}])");
        CHECK_EQ(run("info", {{"project", g_path}})["media"][0]["bin"].toString(), QString("Archive")); // still top level
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"bin","bin":"Master","rename":"Root"}])"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"bin","bin":"Nope","remove":true}])"}}), QString("NOT_FOUND"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"bin","bin":"Archive","into":"Archive/Sub"}])"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(std::as_const(media)["color"].toString(), QString("orange"));
        CHECK_EQ(std::as_const(media)["mark_in"].toInt(), 5);
        // Copy and insert (insert moves the later clips; source marks of the media stay)
        ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":10}])");
        c = ids();
        ed(QString(R"([{"op":"copy","clips":[%1],"at":20},{"op":"insert","media":"/x/a.mp4","at":5,"in":50,"out":53}])").arg(c[0]));
        CHECK_EQ(v1(), QString("V1: a[0-5|0-4] a[5-8|50-52] a[8-13|5-9] a[23-33|0-9]"));
        CHECK_EQ(run("info", {{"project", g_path}})["media"][0]["mark_in"].toInt(), 5);
        CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["mark_in"].toInt(), 2);
        ed(R"([{"op":"replace","media":"/x/a.mp4","at":6,"in":60},{"op":"fit_to_fill","media":"/x/a.mp4","at":40,"to":45,"in":0,"out":10}])");
        CHECK(v1().startsWith("V1: a[0-5|0-4] a[5-8|59-61] "));
        const QJsonObject fit = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"].toArray().last().toObject();
        CHECK_EQ(fit["start"].toInt(), 40);
        CHECK_EQ(fit["end"].toInt(), 45);
        CHECK_EQ(fit["speed"].toDouble(), 2.0);
    }

    // place/append with video_only (the sound left out) or audio_only; the media keep both
    {
        const auto ed = [](const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); };
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":0,"out":10,"video_only":true}])");
        CHECK_EQ(saved().section("  ", 0, 0), QString("V1: a[0-10|0-9]"));
        CHECK(!saved().contains("A1: a"));
        ed(R"([{"op":"append","media":"/x/a.mp4","in":0,"out":10,"audio_only":true}])");
        CHECK(saved().contains("A1: a[10-20|0-9]"));
        CHECK_EQ(saved().section("  ", 0, 0), QString("V1: a[0-10|0-9]")); // no picture at 10
        CHECK_EQ(errorOf("edit", {{"project", g_path},
                                  {"ops", R"([{"op":"place","media":"/x/a.mp4","at":0,"video_only":true,"audio_only":true}])"}}),
                 QString("BAD_ARGUMENT"));

        // place/append/keep with out or duration past the end of the source (100 frames): warns with asked and used length
        {
            const auto notesText = [](const QJsonObject& r) {
                QStringList out;
                for (const QJsonValue& v : r["notes"].toArray()) out << v.toString();
                return out.join('\n');
            };
            // Exact end (out: 100) -> no shortening warning
            QJsonObject ok = ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":20,"out":100}])");
            CHECK(!notesText(ok).contains("shorter"));

            // out past end (in: 20, out: 104 -> asked 84 frames, used 80 frames)
            QJsonObject r = ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":20,"out":104}])");
            CHECK_EQ(saved().section("  ", 0, 0), QString("V1: a[0-80|20-99]"));
            const QString n = notesText(r);
            CHECK(n.contains("place"));
            CHECK(n.contains("84"));
            CHECK(n.contains("80"));
            CHECK(n.contains("shorter"));

            // duration past end -> same warning
            QJsonObject rd = ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":20,"duration":84}])");
            const QString nd = notesText(rd);
            CHECK(nd.contains("84") && nd.contains("80") && nd.contains("shorter"));

            // append and keep past end -> also warn
            QJsonObject ra = ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":50,"out":120}])");
            CHECK(notesText(ra).contains("append") && notesText(ra).contains("70") && notesText(ra).contains("50"));
            QJsonObject rk = ed(R"([{"op":"clear"},{"op":"keep","media":"/x/a.mp4","ranges":[[50,120]]}])");
            CHECK(notesText(rk).contains("keep") && notesText(rk).contains("70") && notesText(rk).contains("50"));

            const auto v1 = [] { return saved().section("  ", 0, 0); };
            // The one shortening warning of the answer, "" = none
            const auto shortened = [](const QJsonObject& o) {
                QStringList out;
                for (const QJsonValue& v : o["notes"].toArray())
                    if (v.toString().contains("shorter than requested")) out << v.toString();
                return out.join('\n');
            };
            // One frame too many is rounding (a length in seconds from a probe): no warning, two frames are told
            for (const char* op : {R"({"op":"place","media":"/x/a.mp4","at":0,"in":20,"out":101})",
                                   R"({"op":"append","media":"/x/a.mp4","in":20,"duration":81})",
                                   R"({"op":"keep","media":"/x/a.mp4","ranges":[[20,101]]})",
                                   R"({"op":"insert","media":"/x/a.mp4","at":0,"in":20,"out":101})"}) {
                CHECK_EQ(shortened(ed(QString(R"([{"op":"clear"},%1])").arg(op))), QString());
                CHECK_EQ(saved().section("  ", 0, 0), QString("V1: a[0-80|20-99]"));
            }
            CHECK(shortened(ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":20,"out":102}])"))
                      .contains("asked 82 frames (3.28 s), used 80 frames (3.2 s) (2 frames shorter)"));

            // Source edits past the end: the rest of the file is used, and the note names the op and both lengths
            const auto text = [](const char* op) {
                return QString("warning: %1: a.mp4 ends at frame 100 (4 s), shorter than requested out 120 - asked 70 "
                               "frames (2.8 s), used 50 frames (2 s) (20 frames shorter)").arg(op);
            };
            CHECK_EQ(shortened(ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":10},
                                      {"op":"insert","media":"/x/a.mp4","at":5,"in":50,"out":120}])")), text("insert"));
            CHECK_EQ(v1(), QString("V1: a[0-5|0-4] a[5-55|50-99] a[55-60|5-9]"));
            CHECK_EQ(shortened(ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":30},
                                      {"op":"append","media":"/x/a.mp4","in":0,"out":10},
                                      {"op":"ripple_overwrite","media":"/x/a.mp4","at":10,"in":50,"out":120}])")),
                     text("ripple_overwrite"));
            CHECK_EQ(v1(), QString("V1: a[0-50|50-99] a[50-60|0-9]"));
            // replace keeps the length of the clip there, whatever `out` says: nothing was shortened
            CHECK_EQ(shortened(ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":30},
                                      {"op":"replace","media":"/x/a.mp4","at":0,"in":50,"out":120}])")), QString());
            CHECK_EQ(v1(), QString("V1: a[0-30|50-79]"));
            CHECK_EQ(shortened(ed(R"([{"op":"clear"},
                                      {"op":"fit_to_fill","media":"/x/a.mp4","at":0,"to":25,"in":50,"out":120}])")), text("fit_to_fill"));
            const QJsonArray filled = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"].toArray();
            if (CHECK_EQ(filled.size(), 1)) {
                CHECK_EQ(filled[0].toObject()["end"].toInt(), 25);
                CHECK_EQ(filled[0].toObject()["speed"].toDouble(), 2.0); // the 50 frames there are, not the 70 asked
            }
            CHECK_EQ(errorOf("edit", {{"project", g_path},
                                      {"ops", R"([{"op":"insert","media":"/x/a.mp4","at":0,"in":100,"out":120}])"}}),
                     QString("BAD_ARGUMENT"));

            // in at/past end -> still BAD_ARGUMENT
            CHECK_EQ(errorOf("edit", {{"project", g_path},
                                      {"ops", R"([{"op":"place","media":"/x/a.mp4","at":0,"in":100,"out":120}])"}}),
                     QString("BAD_ARGUMENT"));
        }
    }

    // Titles with a duration, slip with keyframes (AI test runs 2026-10-25)
    {
        const auto ed = [](const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); };
        const auto track = [](int i) { return saved().section("  ", i, i); };
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":40,"in":0,"out":30,"track":"V2"}])");
        CHECK_EQ(track(1), QString("V2: a[40-70|0-29]"));
        // Only [at, at + duration) changes: the title was placed with 5 s first, which overwrote the clip after it
        ed(R"([{"op":"title","text":"Frei.","at":25,"duration":15,"track":"V2"}])");
        CHECK_EQ(track(1), QString("V2: T[25-40|0-14] a[40-70|0-29]"));
        // Without a track: above the clips in its own range (none on V2 before frame 25), not in 5 s
        ed(R"([{"op":"title","text":"Low","at":0,"duration":20}])");
        CHECK_EQ(track(0), QString("V1: T[0-20|0-19]"));
        // A new duration keeps the start: longer overwrites only the added range, shorter frees the end
        const auto clipsOf = [](int i) { return run("info", {{"project", g_path}})["timeline"]["tracks"][i]["clips"].toArray(); };
        const int title = clipsOf(1)[0].toObject()["id"].toInt();
        ed(QString(R"([{"op":"title","clip":%1,"duration":20}])").arg(title));
        CHECK_EQ(track(1), QString("V2: T[25-45|0-19] a[45-70|5-29]"));
        ed(QString(R"([{"op":"title","clip":%1,"duration":5,"text":"F"}])").arg(title));
        CHECK_EQ(track(1), QString("V2: T[25-30|0-4] a[45-70|5-29]"));
        CHECK_EQ(clipsOf(1)[0].toObject()["text"].toString(), QString("F"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"title","at":0,"duration":0}])"}}), QString("BAD_ARGUMENT"));
        // Slip shows other source frames; the keyframes stay where they are in the clip (they moved with the content
        // before, some out of the clip)
        const int a = clipsOf(1)[1].toObject()["id"].toInt();
        ed(QString(R"([{"op":"keyframe","clips":[%1],"param":"opacity","keys":[{"at":45,"value":0},{"at":69,"value":100}]},
                      {"op":"trim","clip":%1,"mode":"slip","by":5}])").arg(a));
        const QJsonObject slipped = clipsOf(1)[1].toObject();
        CHECK_EQ(slipped["src_in"].toInt(), 10);
        const QJsonArray keys = slipped["keyframes"]["opacity"].toArray();
        if (CHECK_EQ(keys.size(), 2)) {
            CHECK_EQ(keys[0]["at"].toInt(), 45);
            CHECK_EQ(keys[1]["at"].toInt(), 69);
        }
        // The help says what slip does with keyframes and what crop values mean
        const QJsonObject help = run("help", {{"command", "edit"}, {"op", "trim,transform"}});
        const QString text = QJsonDocument(help).toJson();
        CHECK(text.contains("keyframes stay where they are in the clip"));
        CHECK(text.contains("windows (x, y, size, rotation) moves with the content"));
        CHECK(text.contains("timeline pixels on that fitted picture"));
        // ... and that cropping leaves the rest in place, with the formula to center it (test_crop renders it)
        CHECK(text.contains("Cropping never moves what is left"));
        CHECK(text.contains("x = -zoom * (crop_left - crop_right) / 2"));
        // Ops that share a text (append, place, keep: the source range, presets) tell it once per answer
        {
            const QJsonArray two = run("help", {{"op", "append,keep"}})["commands"][0]["ops"].toArray();
            const QString shared = "Files with several audio streams (OBS)";
            if (CHECK_EQ(two.size(), 2)) {
                CHECK(two[0]["details"].toString().contains(shared));
                CHECK(!two[1]["details"].toString().contains(shared));
                CHECK(two[1]["details"].toString().startsWith("As the details of 'append'"));
                CHECK(two[1]["details"].toString().contains("shorthand for ranges"));
            }
            CHECK(run("help", {{"op", "keep"}})["commands"][0]["ops"][0]["details"].toString().contains(shared));
            CHECK_EQ(QJsonDocument(run("help", {{"op", "all"}})).toJson().count(shared.toUtf8()), qsizetype(1));
        }
        // An op asked without a command is an edit op (a local model asked help {op:'effect'}, 30.11.)
        CHECK_EQ(run("help", {{"op", "transform"}})["commands"][0]["ops"][0]["op"].toString(), QString("transform"));
        // A value of an op asked as an op: its op, and a hint that says so
        const QJsonObject master = run("help", {{"op", "master"}})["commands"][0].toObject();
        CHECK_EQ(master["ops"][0]["op"].toString(), QString("mixer"));
        CHECK(master["hint"].toString().contains("'master' is no op") && master["hint"].toString().contains("mixer"));
        CHECK(!run("help", {{"op", "mixer"}})["commands"][0].toObject().contains("hint"));
        // A value of another key is no op: 'audio' showed add_track (kind:'video'|'audio') without a word (blind test
        // 23.12.); it names the ops that are meant instead
        CHECK_EQ(errorOf("help", {{"command", "edit"}, {"op", "audio"}}), QString("NOT_FOUND"));
        CHECK(messageOf("help", {{"command", "edit"}, {"op", "audio"}}).contains("op 'volume'"));
        CHECK_EQ(errorOf("help", {{"command", "edit"}, {"op", "video"}}), QString("NOT_FOUND"));
        // Some known, some not: the answer says which one it left out
        CHECK(run("help", {{"op", "trim,audio"}})["commands"][0]["hint"].toString().contains("'audio' is no op"));
        // Several commands (or ops) in one call: all of them
        const auto namesOf = [](const QJsonObject& r) {
            QStringList out;
            for (const QJsonValue& c : r["commands"].toArray()) out << c["name"].toString();
            return out;
        };
        CHECK_EQ(namesOf(run("help", {{"command", "render,frames"}})), QStringList({"render", "frames"}));
        const QJsonObject mixed = run("help", {{"command", "edit sfx frames"}});
        CHECK_EQ(namesOf(mixed), QStringList({"frames", "edit"}));
        CHECK_EQ(mixed["commands"][1]["ops"][0]["op"].toString(), QString("sfx"));
        CHECK_EQ(errorOf("help", {{"command", "render,nope"}}), QString("NOT_FOUND"));
        // An unknown effect names the close ones, and a blur the background fill
        const QString blur = messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                                {"ops", R"([{"op":"effect","clips":[1],"effect":"Gaussian Blur"}])"}});
        CHECK(blur.contains("did you mean blur"));
        CHECK(blur.contains("fit:'blur'"));
        CHECK(!messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                  {"ops", R"([{"op":"effect","clips":[1],"effect":"sharpenn"}])"}})
                   .contains("fit:'blur'"));
        // The op's keys wrapped in 'keys' are read as its own (a local model took "{op:'name', keys}" literally)
        const int first = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
        const QJsonObject wrapped = run("edit", {{"project", g_path}, {"dry_run", true},
                                                 {"ops", QString(R"([{"op":"transform","keys":{"clips":[%1],"opacity":50}}])")
                                                             .arg(first)}});
        CHECK(QJsonDocument(wrapped).toJson().contains("the keys inside 'keys' read as the op's own keys"));
        CHECK(QJsonDocument(run("edit", {{"project", g_path}, {"dry_run", true},
                                         {"ops", QString(R"([{"op":"transform","clips":[%1],"params":{"opacity":50}}])")
                                                     .arg(first)}}))
                  .toJson().contains("the keys inside 'params' read as the op's own keys"));
        // ... for real: the inner keys apply, the op's own win, an unknown key inside still fails
        run("edit", {{"project", g_path},
                     {"ops", QString(R"([{"op":"transform","opacity":40,"keys":{"clips":[%1],"opacity":50,"rotation":10}}])")
                                 .arg(first)}});
        const QJsonObject tf = [&] {
            for (const QJsonValue& t : run("info", {{"project", g_path}})["timeline"]["tracks"].toArray())
                for (const QJsonValue& c : t["clips"].toArray())
                    if (c["id"].toInt() == first) return c["transform"].toObject();
            return QJsonObject{};
        }();
        CHECK_EQ(tf["opacity"].toDouble(), 40.0);
        CHECK_EQ(tf["rotation"].toDouble(), 10.0);
        run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"transform","clips":[%1],"reset":true}])").arg(first)}});
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"dry_run", true},
                                  {"ops", QString(R"([{"op":"transform","keys":{"clips":[%1],"opacty":5}}])").arg(first)}}),
                 QString("BAD_ARGUMENT"));
        // Clip ids copied as text from a hint or a listing ("V1 13", "13 (V1)", "clip 13"): the number, with a note
        for (const QString& form : {QString("V1 %1"), QString("%1 (V1)"), QString("clip %1")}) {
            const QJsonObject r = run("edit", {{"project", g_path}, {"dry_run", true},
                                               {"ops", QJsonArray{QJsonObject{{"op", "transform"},
                                                                              {"clips", QJsonArray{form.arg(first)}},
                                                                              {"opacity", 5}}}}});
            if (!CHECK(QJsonDocument(r).toJson().contains("read as " + QByteArray::number(first))))
                std::printf("       %s: %s\n", qPrintable(form), QJsonDocument(r).toJson().constData());
        }
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                 {"ops", R"([{"op":"transform","clips":["V1 and 2"],"opacity":5}])"}})
                  .contains("is no clip id"));
        // A timeline's name as an analysis source says how to give a timeline
        CHECK(messageOf("silence", {{"source", "Short"}}).contains("timeline:'Short'"));
        // A language that is no code fails before whisper runs ("detect" counts as auto: it printed its usage)
        const QString lang = messageOf("transcribe", {{"source", g_path}, {"language", "english please"}});
        if (!CHECK(lang.contains("language is a language code like en or de"))) std::printf("       %s\n", qPrintable(lang));
        // An explicit null is no clip id (only a missing clip/clips is "missing")
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true},
                                 {"ops", QString(R"([{"op":"transform","clips":[%1,null],"opacity":5}])").arg(first)}})
                  .contains("null is no clip id"));
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", R"([{"op":"transform","clip":null,"opacity":5}])"}})
                  .contains("null is no clip id"));
        // No clips at all: the error names the clips there are (it asked the user for ids instead); a fill without
        // clips is for the timeline's picture clips
        CHECK(messageOf("edit", {{"project", g_path}, {"dry_run", true}, {"ops", R"([{"op":"transform","opacity":5}])"}})
                  .contains("missing 'clips' (list of clip ids; clips here: V1 "));
        CHECK(QJsonDocument(run("edit", {{"project", g_path}, {"dry_run", true}, {"ops", R"([{"op":"transform","fit":"blur"}])"}}))
                  .toJson().contains("fit for the timeline's picture clips"));
    }

    // CS2 report 28.10.: speed at place/keep, src_in in file frames, sound fades alone, kills onto the beat
    {
        const auto ed = [](const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); };
        const auto track = [](int i) { return saved().section("  ", i, i); };
        const auto clipsOf = [](int i) { return run("info", {{"project", g_path}})["timeline"]["tracks"][i]["clips"].toArray(); };
        // place with speed: source 10..30 at half speed takes 40 frames (in/out of a retimed clip are material
        // frames, file frame / speed); the answer names the file frames
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":10,"out":30,"speed":0.5}])");
        CHECK_EQ(track(0), QString("V1: a[0-40|20-59]"));
        QJsonObject slow = clipsOf(0)[0].toObject();
        CHECK_EQ(slow["speed"].toDouble(), 0.5);
        CHECK_EQ(slow["src_in"].toInt(), 10);
        CHECK_EQ(slow["src_out"].toInt(), 30);
        // keep: per range or for all; the next range follows the retimed length
        // A retimed length that is rounded down by more than half a frame is told, with the `out` that gives the frame
        // back (cuts on a beat ended one frame early: blind test 23.12.); a length that comes out even is not
        const auto roundedNote = [](const QJsonObject& r) {
            for (const QJsonValue& v : r["notes"].toArray())
                if (v.toString().contains("rounded down")) return v.toString();
            return QString();
        };
        CHECK(roundedNote(ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":4,"out":36,"speed":1.3}])"))
                  .contains("24 frames (24.62 rounded down: nothing past 'out' is shown); out 37 makes it 25"));
        CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["length"].toInt(), 24);
        CHECK_EQ(roundedNote(ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":4,"out":37,"speed":1.3}])")), QString());
        CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["length"].toInt(), 25);
        CHECK_EQ(roundedNote(ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":10,"out":30,"speed":2}])")), QString());
        // A frozen clip keeps its length: a single frame stays one, and the note says how to stretch it
        {
            const QJsonObject one = ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":10,"out":11}])");
            const int id = one["changes"]["added"][0]["id"].toInt();
            const auto stretch = [](const QJsonObject& r) {
                for (const QJsonValue& v : r["notes"].toArray())
                    if (v.toString().contains("keeps the clip's length")) return v.toString();
                return QString();
            };
            CHECK(stretch(ed(QString(R"([{"op":"speed","clips":[%1],"freeze":true}])").arg(id))).contains("{op:'trim', clip:"));
            ed(QString(R"([{"op":"trim","clip":%1,"edge":"end","to":40}])").arg(id));
            CHECK_EQ(run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0]["end"].toInt(), 40);
            CHECK_EQ(stretch(ed(QString(R"([{"op":"speed","clips":[%1],"freeze":true}])").arg(id))), QString());
        }
        ed(R"([{"op":"clear"},{"op":"keep","media":"/x/a.mp4","ranges":[[0,10],{"from":20,"to":40,"speed":2}]}])");
        CHECK_EQ(track(0), QString("V1: a[0-10|0-9] a[10-20|10-19]"));
        CHECK_EQ(clipsOf(0)[1].toObject()["src_in"].toInt(), 20);
        CHECK_EQ(clipsOf(0)[1].toObject()["src_out"].toInt(), 40);
        // speed without ripple keeps the first file frame (the answer said 20 for 40 before: material frames)
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":40,"out":60}])");
        int v = clipsOf(0)[0].toObject()["id"].toInt();
        ed(QString(R"([{"op":"speed","clips":[%1],"speed":2,"ripple":false}])").arg(v));
        CHECK_EQ(clipsOf(0)[0].toObject()["src_in"].toInt(), 40);
        CHECK_EQ(clipsOf(0)[0].toObject()["src_out"].toInt(), 80);
        // Slow motion: a strong slowdown without interpolate gets a hint; interpolate sets the in-between pictures
        // (picture and sound clip alike, info shows it), an unknown mode is an error
        QJsonObject hinted = ed(QString(R"([{"op":"speed","clips":[%1],"speed":0.25}])").arg(v));
        CHECK(hinted["notes"][0].toString().contains("interpolate:'flow'"));
        ed(QString(R"([{"op":"speed","clips":[%1],"interpolate":"flow"}])").arg(v));
        CHECK_EQ(clipsOf(0)[0].toObject()["interpolate"].toString(), QString("flow"));
        CHECK_EQ(clipsOf(0)[0].toObject()["speed"].toDouble(), 0.25);
        hinted = ed(QString(R"([{"op":"speed","clips":[%1],"speed":0.3}])").arg(v));
        if (!CHECK(!hinted.contains("notes"))) std::printf("       %s\n", QJsonDocument(hinted["notes"].toArray()).toJson().constData()); // flow already on
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"speed","clips":[%1],"interpolate":"smooth"}])").arg(v)}}),
                 QString("BAD_ARGUMENT"));
        ed(QString(R"([{"op":"speed","clips":[%1],"interpolate":"repeat"}])").arg(v));
        CHECK(!clipsOf(0)[0].toObject().contains("interpolate"));
        // place/keep take interpolate too, and give the hint without it
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":10,"out":30,"speed":0.25,"interpolate":"blend"}])");
        CHECK_EQ(clipsOf(0)[0].toObject()["interpolate"].toString(), QString("blend"));
        hinted = ed(R"([{"op":"clear"},{"op":"keep","media":"/x/a.mp4","ranges":[[0,10],{"from":20,"to":30,"speed":0.3}]}])");
        CHECK(hinted["notes"][0].toString().contains("interpolate:'flow'"));
        ed(R"([{"op":"clear"},{"op":"keep","media":"/x/a.mp4","ranges":[[0,10],{"from":20,"to":30,"speed":0.3}],"interpolate":"flow"}])");
        CHECK_EQ(clipsOf(0)[1].toObject()["interpolate"].toString(), QString("flow"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"append","media":"/x/a.mp4","speed":0.5,"interpolate":"smooth"}])"}}),
                 QString("BAD_ARGUMENT"));
        // Picture and sound both named: the speed applies once (TikTok agent: 63 -> 5 frames)
        ed(R"([{"op":"clear"},{"op":"place","media":"/x/a.mp4","at":0,"in":0,"out":40}])");
        v = clipsOf(0)[0].toObject()["id"].toInt();
        int a = clipsOf(2)[0].toObject()["id"].toInt();
        ed(QString(R"([{"op":"speed","clips":[%1,%2],"speed":2}])").arg(v).arg(a));
        CHECK_EQ(clipsOf(0)[0].toObject()["end"].toInt(), 20);
        CHECK_EQ(clipsOf(2)[0].toObject()["end"].toInt(), 20);
        // A sound fade leaves the picture alone (black frames at every cut before); a picture fade takes its sound
        ed(QString(R"([{"op":"fade","clips":[%1],"in":5}])").arg(a));
        CHECK(!clipsOf(0)[0].toObject().contains("fade_in"));
        CHECK_EQ(clipsOf(2)[0].toObject()["fade_in"].toInt(), 5);
        ed(QString(R"([{"op":"fade","clips":[%1],"out":4}])").arg(v));
        CHECK_EQ(clipsOf(0)[0].toObject()["fade_out"].toInt(), 4);
        CHECK_EQ(clipsOf(2)[0].toObject()["fade_out"].toInt(), 4);
        ed(QString(R"([{"op":"fade","clips":[%1],"in":3,"linked":true}])").arg(a));
        CHECK_EQ(clipsOf(0)[0].toObject()["fade_in"].toInt(), 3);
        // align: kills at source 18 (timeline 8) and 63 (timeline 33) onto a grid every 10 frames: the content
        // slips, the cuts stay; accents land on the beats
        ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":10,"out":30},{"op":"append","media":"/x/a.mp4","in":50,"out":70}])");
        const double fps = run("info", {{"project", g_path}})["format"]["fps"].toDouble();
        QJsonObject r = ed(QString(R"([{"op":"align","events":[{"media":"/x/a.mp4","source":18},{"media":"/x/a.mp4","source":63}],
                                       "to":{"first":0,"every":%1},"accent":"hit"}])").arg(10 / fps, 0, 'g', 17));
        CHECK_EQ(track(0), QString("V1: a[0-20|8-27] a[20-40|53-72]"));
        CHECK(QJsonDocument(r).toJson().contains("align: "));
        CHECK(clipsOf(0)[0].toObject()["keyframes"].toObject().contains("zoom"));
        // A list of targets, max_shift: 37 is 7 frames from 30 -> left alone with max_shift 5
        r = ed(R"([{"op":"align","events":[{"media":"/x/a.mp4","source":70}],"to":[30],"max_shift":5}])");
        CHECK_EQ(track(0), QString("V1: a[0-20|8-27] a[20-40|53-72]"));
        CHECK(QJsonDocument(r).toJson().contains("more than max_shift away"));
        // Not enough material: slips as far as the file allows
        ed(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":2,"out":22}])");
        ed(R"([{"op":"align","events":[{"media":"/x/a.mp4","source":10}],"to":[15]}])");
        CHECK_EQ(track(0), QString("V1: a[0-20|0-19]"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"align","events":[5]}])"}}), QString("BAD_ARGUMENT"));
    }

    // Overlapping titles (AI test run 2026-10-28): on one track the second overwrites the first like `place` and the
    // notes say so; without a track both stay visible on their own tracks
    {
        const auto ed = [](const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); };
        const auto track = [](int i) { return saved().section("  ", i, i); };
        ed(R"([{"op":"clear"},{"op":"title","text":"One","at":10,"duration":40,"track":"V1"}])");
        QJsonObject r = ed(R"([{"op":"title","text":"Two","at":30,"duration":40,"track":"V1"}])");
        CHECK_EQ(track(0), QString("V1: T[10-30|0-19] T[30-70|0-39]"));
        QString notes = QJsonDocument(r["notes"].toArray()).toJson();
        CHECK(notes.contains("overwrote title \\\"One\\\""));
        CHECK(notes.contains("it is now [10-30)"));
        CHECK(notes.contains("leave out `track`"));
        // Covered completely: removed, and the notes say so
        r = ed(R"([{"op":"title","text":"Three","at":0,"duration":80,"track":"V1"}])");
        CHECK_EQ(track(0), QString("V1: T[0-80|0-79]"));
        notes = QJsonDocument(r["notes"].toArray()).toJson();
        CHECK(notes.contains("it was removed"));
        // Inside a longer title: that one is split, its rest continues as a new clip
        r = ed(R"([{"op":"title","text":"Four","at":20,"duration":10,"track":"V1"}])");
        CHECK_EQ(track(0), QString("V1: T[0-20|0-19] T[20-30|0-9] T[30-80|30-79]"));
        notes = QJsonDocument(r["notes"].toArray()).toJson();
        CHECK(notes.contains("continues as clip"));
        // Without a track: a free track above, both titles show
        ed(R"([{"op":"clear"}])");
        r = ed(R"([{"op":"title","text":"A","at":10,"duration":40},{"op":"title","text":"B","at":30,"duration":40}])");
        CHECK_EQ(track(0), QString("V1: T[10-50|0-39]"));
        CHECK_EQ(track(1), QString("V2: T[30-70|0-39]"));
        CHECK(!r.contains("notes"));
        // Lengthening a title over another one on its track says so too
        const int a = run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
        ed(R"([{"op":"title","text":"C","at":60,"duration":10,"track":"V1"}])");
        r = ed(QString(R"([{"op":"title","clip":%1,"duration":55}])").arg(a));
        CHECK_EQ(track(0), QString("V1: T[10-65|0-54] T[65-70|5-9]"));
        CHECK(QJsonDocument(r["notes"].toArray()).toJson().contains("it is now [65-70)"));
    }

    // Project format (resolution scales positions, frame rate locked while clips exist), LUT by name, SRT export
    {
        const QJsonObject r = run("edit", {{"project", g_path}, {"ops", R"([{"op":"clear"},
            {"op":"append","media":"/x/a.mp4","in":0,"out":20},
            {"op":"subtitle","text":"Hi","at":0,"duration":10}])"}});
        const int id = std::as_const(r)["timeline"]["tracks"][0]["clips"][0]["id"].toInt();
        run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"transform","clips":[%1],"x":100},
            {"op":"color","clips":[%1],"lut":"teal-orange"},{"op":"format","width":960,"height":540}])").arg(id)}});
        const QJsonObject info = run("info", {{"project", g_path}});
        CHECK_EQ(info["format"]["width"].toInt(), 960);
        CHECK_EQ(info["timeline"]["tracks"][0]["clips"][0]["transform"]["x"].toDouble(), 50.0);
        CHECK(info["timeline"]["tracks"][0]["clips"][0]["effects"][0]["params"]["lut"].toString().endsWith("teal-orange.cube"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", R"([{"op":"format","fps":30}])"}}), QString("FAILED"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"color","clips":[%1],"lut":"nope"}])").arg(id)}}),
                 QString("NOT_FOUND"));
        const QString srt = dir.filePath("subs.srt");
        // A long effect parameter (filter chain, shader code) is not repeated per changed clip, unless full is asked
        {
            const QString chain = "eq=contrast=1.0," + QString("eq=contrast=1.0,").repeated(30) + "null";
            const QString ops = QString(R"([{"op":"effect","clips":[%1],"effect":"ffmpeg_filter","params":{"chain":"%2"}}])")
                                    .arg(id).arg(chain);
            const auto changed = [&](bool full) {
                return QString::fromUtf8(QJsonDocument(run("edit", {{"project", g_path}, {"ops", ops}, {"full", full},
                                                                     {"dry_run", true}})["changes"].toObject()).toJson());
            };
            CHECK(!changed(false).contains(chain) && changed(false).contains("characters; full:true shows it"));
            CHECK(changed(true).contains(chain));
        }
        CHECK(run("render", {{"project", g_path}, {"out", srt}, {"format", "srt"}})["cues"].toInt() >= 1); // visible track
        // At the command line the output file may stand behind the project (no --out); not both
        {
            const auto render = [&](const QStringList& args) {
                QProcess p;
                p.start(Check::cliPath(), QStringList{"render", g_path} + args);
                p.waitForFinished(60000);
                return QJsonDocument::fromJson(p.readAllStandardOutput()).object();
            };
            const QString second = dir.filePath("positional.srt");
            const QJsonObject r = render({second, "--format", "srt"});
            CHECK(r["cues"].toInt() >= 1 && QFileInfo::exists(second));
            CHECK_EQ(render({"--out", second, dir.filePath("other.srt")})["error"].toObject().value("code").toString(), QString("USAGE"));
            // Several files as separate arguments: the message names the way that works
            for (const char* name : {"index", "overview", "scenes"}) {
                QProcess p;
                p.start(Check::cliPath(), {name, "a.mp4", "b.mp4"});
                p.waitForFinished(60000);
                const QString message = QJsonDocument::fromJson(p.readAllStandardOutput())["error"]["message"].toString();
                CHECK(message.contains("b.mp4") && message.contains("--files"));
            }
            // `help a b` as separate words; an action given as a word names the option it is
            const auto cli = [](const QStringList& args) {
                QProcess p;
                p.start(Check::cliPath(), args);
                p.waitForFinished(60000);
                return QJsonDocument::fromJson(p.readAllStandardOutput()).object();
            };
            CHECK_EQ(cli({"help", "render", "frames"})["commands"].toArray().size(), 2);
            CHECK_EQ(cli({"help", "edit", "sfx"})["commands"][0]["ops"][0]["op"].toString(), QString("sfx"));
            for (const QStringList& args : {QStringList{"extensions", "--action", "install", "whisper"},
                                            QStringList{"extensions", "--action", "install"},
                                            QStringList{"extensions", "install", "whisper"}}) {
                const QString message = cli(args)["error"].toObject()["message"].toString();
                if (!CHECK(message.contains("--install"))) std::printf("       %s\n", qPrintable(message));
            }
        }
        QFile f(srt);
        CHECK(f.open(QIODevice::ReadOnly) && f.readAll().contains("Hi"));
        CHECK_EQ(errorOf("render", {{"project", g_path}, {"out", dir.filePath("x.mp4")}, {"preset", "Nope"}}), QString("NOT_FOUND"));
        // A missing source file (/x/a.mp4) would render black and silent: refused naming it, unless allow_missing.
        // Plain subtitle lines are left out with a note; word captions are burned by default
        {
            const QString mp = dir.filePath("miss.schneidi");
            QFile::copy(g_path, mp);
            const QString miss = messageOf("render", {{"project", mp}, {"out", dir.filePath("miss.mp4")}});
            CHECK(miss.contains("/x/a.mp4") && miss.contains("allow_missing"));
            CHECK_EQ(errorOf("render", {{"project", mp}, {"out", dir.filePath("miss.mp4")}}), QString("MISSING_MEDIA"));
            CHECK(!QFileInfo::exists(dir.filePath("miss.mp4")));
            const QJsonObject r = run("render", {{"project", mp}, {"out", dir.filePath("miss.mp4")}, {"allow_missing", true},
                                                 {"height", 180}, {"to", 10}});
            const QByteArray notes = QJsonDocument(r["notes"].toArray()).toJson();
            CHECK(notes.contains("/x/a.mp4"));
            CHECK(notes.contains("1 subtitles of") && notes.contains("not burned in"));
            run("edit", {{"project", mp}, {"ops", R"([{"op":"captions","words":[{"from":0,"to":5,"text":"hi"}]}])"}});
            const QJsonObject w = run("render", {{"project", mp}, {"out", dir.filePath("words.mp4")}, {"allow_missing", true},
                                                 {"height", 180}, {"to", 10}});
            CHECK(QJsonDocument(w["notes"].toArray()).toJson().contains("word captions of"));
            const QJsonObject none = run("render", {{"project", mp}, {"out", dir.filePath("none.mp4")}, {"allow_missing", true},
                                                    {"height", 180}, {"to", 10}, {"subtitles", "none"}});
            CHECK(!QJsonDocument(none["notes"].toArray()).toJson().contains("captions"));
        }
        // Frame rate of an empty project: media lengths follow
        const QString empty = dir.filePath("empty.schneidi");
        run("new", {{"project", empty}});
        run("edit", {{"project", empty}, {"ops", R"([{"op":"format","fps":50}])"}});
        CHECK_EQ(run("info", {{"project", empty}})["format"]["fps"].toDouble(), 50.0);
        // Replacing it: the old state goes into the backups (restore brings it back), not while someone saves
        CHECK_EQ(errorOf("new", {{"project", empty}}), QString("EXISTS"));
        {
            const auto held = ProjectFile::lock(empty, 0);
            CHECK_EQ(errorOf("new", {{"project", empty}, {"overwrite", true}}), QString("PROJECT_LOCKED"));
        }
        CHECK_EQ(run("info", {{"project", empty}})["format"]["fps"].toDouble(), 50.0);
        const QJsonObject replaced = run("new", {{"project", empty}, {"overwrite", true}});
        CHECK(!replaced["backup"].toString().isEmpty());
        CHECK_EQ(run("info", {{"project", empty}})["format"]["fps"].toDouble(), 25.0);
        run("restore", {{"project", empty}});
        CHECK_EQ(run("info", {{"project", empty}})["format"]["fps"].toDouble(), 50.0);

        // A timeline of its own resolution: a 9:16 short next to the 16:9 edit, the project and the edit stay
        const QString shorts = dir.filePath("shorts.schneidi");
        run("new", {{"project", shorts}});
        run("edit", {{"project", shorts},
                     {"ops", R"([{"op":"title","text":"Edit","at":0,"duration":10,"x":480},
                                 {"op":"new_timeline","name":"Short","aspect":"9:16"},
                                 {"op":"new_timeline","name":"Square"}])"}});
        const QJsonObject shortInfo = run("info", {{"project", shorts}, {"timeline", "Short"}});
        CHECK_EQ(shortInfo["format"]["width"].toInt(), 1920); // the project's
        CHECK_EQ(shortInfo["timeline"]["width"].toInt(), 1080);
        CHECK_EQ(shortInfo["timeline"]["height"].toInt(), 1920);
        auto listed = [&](const QString& name) {
            for (const QJsonValue& t : run("info", {{"project", shorts}})["timelines"].toArray())
                if (t["name"].toString() == name) return t.toObject();
            return QJsonObject();
        };
        CHECK_EQ(listed("Short")["width"].toInt(), 1080);
        CHECK(!listed("Square").contains("width")); // the project's
        // format with timeline: only that one (its pixel values scaled); aspect:'project' takes it back
        run("edit", {{"project", shorts}, {"ops", R"([{"op":"format","timeline":"Timeline 1","width":1080,"height":1080}])"}});
        const QJsonObject mainInfo = run("info", {{"project", shorts}, {"timeline", "Timeline 1"}});
        CHECK_EQ(mainInfo["format"]["width"].toInt(), 1920);
        CHECK_EQ(mainInfo["timeline"]["width"].toInt(), 1080);
        CHECK_EQ(mainInfo["timeline"]["height"].toInt(), 1080);
        double titleX = -1;
        for (const QJsonValue& t : mainInfo["timeline"]["tracks"].toArray())
            for (const QJsonValue& c : t["clips"].toArray())
                if (c["kind"].toString() == "title") titleX = c["style"]["x"].toDouble(-1);
        CHECK(std::abs(titleX - 270) < 0.5); // 480 of 1920 -> 270 of 1080
        CHECK_EQ(listed("Square").contains("width"), false);
        run("edit", {{"project", shorts}, {"ops", R"([{"op":"format","timeline":"Timeline 1","aspect":"project"}])"}});
        CHECK(!listed("Timeline 1").contains("width"));
        // Without timeline: the project's - the short keeps its own size
        run("edit", {{"project", shorts}, {"ops", R"([{"op":"format","width":1280,"height":720}])"}});
        CHECK_EQ(run("info", {{"project", shorts}})["format"]["width"].toInt(), 1280);
        CHECK_EQ(listed("Short")["width"].toInt(), 1080);
        // Only one side (as `format` always took it): the other stays
        run("edit", {{"project", shorts}, {"ops", R"([{"op":"format","height":800}])"}});
        const QJsonObject only = run("info", {{"project", shorts}})["format"].toObject();
        CHECK_EQ(only["width"].toInt(), 1280);
        CHECK_EQ(only["height"].toInt(), 800);
        run("edit", {{"project", shorts}, {"ops", R"([{"op":"format","timeline":"Short","width":1200}])"}});
        CHECK_EQ(listed("Short")["width"].toInt(), 1200);
        CHECK_EQ(listed("Short")["height"].toInt(), 1920);
        CHECK_EQ(errorOf("edit", {{"project", shorts}, {"ops", R"([{"op":"new_timeline","name":"Half","width":1200}])"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("edit", {{"project", shorts}, {"ops", R"([{"op":"format","timeline":"Short","fps":30}])"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("edit", {{"project", shorts}, {"ops", R"([{"op":"format","timeline":"Short","aspect":"3:1"}])"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("edit", {{"project", shorts}, {"ops", R"([{"op":"format","aspect":"project"}])"}}),
                 QString("BAD_ARGUMENT"));
    }

    // Audio effect (noise reduction) on audio clips only; stabilization with a choice parameter; `effects` kinds
    {
        writeProject();
        const QJsonObject tl = run("info", {{"project", g_path}})["timeline"].toObject();
        const int video = tl["tracks"][0]["clips"][0]["id"].toInt();
        int audio = 0;
        for (const QJsonValue& t : tl["tracks"].toArray())
            if (t["track"].toString() == "A1" && !t["clips"].toArray().isEmpty()) audio = t["clips"][0]["id"].toInt();
        CHECK(audio > 0);
        CHECK_EQ(errorOf("edit", {{"project", g_path},
                                  {"ops", QString(R"([{"op":"effect","clips":[%1],"linked":false,"effect":"denoise"}])").arg(video)}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"effect","clips":[%1],"effect":"stabilize",
                 "params":{"border":"wobbly"}}])").arg(video)}}), QString("BAD_ARGUMENT"));
        edit(QString(R"([{"op":"effect","clips":[%1],"effect":"denoise","params":{"reduction":20,"track":false}},
                         {"op":"effect","clips":[%2],"effect":"stabilize","params":{"smoothing":30,"border":"black"}}])")
                 .arg(audio).arg(video).toUtf8().constData());
        ProjectData d;
        QString error;
        CHECK(ProjectFile::load(g_path, &d, &error));
        const Clip* a = TimelineOps::findClip(d.timeline, audio);
        const Clip* v = TimelineOps::findClip(d.timeline, video);
        CHECK(a && EffectRegistry::value(*a, "denoise", "reduction").toDouble() == 20.0
              && !EffectRegistry::value(*a, "denoise", "track").toBool());
        CHECK(v && EffectRegistry::value(*v, "stabilize", "border").toString() == "black"
              && EffectRegistry::value(*v, "stabilize", "smoothing").toDouble() == 30.0);
        const QJsonArray fx = run("effects", {})["effects"].toArray();
        auto kindOf = [&](const QString& id) {
            for (const QJsonValue& e : fx)
                if (e["effect"].toString() == id) return e["kind"].toString();
            return QString();
        };
        CHECK_EQ(kindOf("denoise"), QString("audio"));
        CHECK_EQ(kindOf("stabilize"), QString("video"));
        // Every effect names its category (what it is for); `category` lists only those, an unknown one is refused
        for (const QJsonValue& e : fx)
            Check::report(!e["category"].toString().isEmpty(), "effect has a category", __FILE__, __LINE__, e["effect"].toString());
        const QJsonObject colorOnly = run("effects", {{"category", "color"}});
        QStringList colorIds;
        for (const QJsonValue& e : colorOnly["effects"].toArray()) {
            CHECK_EQ(e["category"].toString(), QString("color"));
            colorIds << e["effect"].toString();
        }
        CHECK(colorIds.contains("color") && colorIds.contains("grade") && !colorIds.contains("blur"));
        CHECK(!colorOnly.contains("luts"));
        CHECK_EQ(run("effects", {{"category", "voice"}})["effects"][0]["effect"].toString(), QString("voiceclean"));
        CHECK_EQ(errorOf("effects", {{"category", "loud"}}), QString("BAD_ARGUMENT"));
        // Favourites of the app's Effects Library: marked in the full list, `favorites` lists them (and recently used)
        // as the ops take them, entries that are gone are left out
        QSettings().setValue("effects/favorites", QStringList{"fx:blur", "video:cross_dissolve", "shape:arrow", "fx:gone",
                                                               "lut:@/LUTs/gone.cube", "recipe:pip_frame"});
        QSettings().setValue("effects/recent", QStringList{"title:counter", "fx:denoise"});
        bool blurFavorite = false, colorFavorite = true;
        for (const QJsonValue& e : run("effects", {})["effects"].toArray()) {
            if (e["effect"].toString() == "blur") blurFavorite = e["favorite"].toBool();
            if (e["effect"].toString() == "color") colorFavorite = e["favorite"].toBool();
        }
        CHECK(blurFavorite && !colorFavorite);
        const QJsonObject favs = run("effects", {{"favorites", true}});
        const QJsonArray fl = favs["favorites"].toArray();
        CHECK_EQ(fl.size(), 4);
        if (fl.size() == 4) {
            CHECK(fl[0]["type"].toString() == "video_effect" && fl[0]["effect"].toString() == "blur"
                  && fl[0]["category"].toString() == "blur");
            CHECK(fl[1]["type"].toString() == "transition" && fl[1]["transition"].toString() == "cross_dissolve");
            CHECK(fl[2]["type"].toString() == "shape" && fl[2]["shape"].toString() == "arrow");
            CHECK(fl[3]["type"].toString() == "recipe" && fl[3]["recipe"].toString() == "pip_frame");
        }
        const QJsonArray rl = favs["recent"].toArray();
        CHECK(rl.size() == 2 && rl[0]["title"].toString() == "counter" && rl[1]["effect"].toString() == "denoise");
        QSettings().remove("effects/favorites");
        QSettings().remove("effects/recent");
        const QJsonArray params = run("effects", {{"effect", "stabilize"}})["effects"][0]["params"].toArray();
        bool analysis = false;
        for (const QJsonValue& p : params)
            if (p["key"].toString() == "shakiness") analysis = p["analysis"].toBool();
        CHECK(analysis);
    }

    // Timeline markers follow ripple ops of the CLI (insert, ripple delete, ripple trim) like the app
    {
        const auto markers = [](const QJsonObject& r) {
            QVector<int> out;
            for (const QJsonValue& v : std::as_const(r)["timeline"]["markers"].toArray()) out << v.toInt();
            return out;
        };
        const auto clipsOfV1 = [] {
            QVector<int> out;
            for (const QJsonValue& c : run("info", {{"project", g_path}})["timeline"]["tracks"][0]["clips"].toArray())
                out << c["id"].toInt();
            return out;
        };
        QJsonObject r = edit(R"([{"op":"clear"},{"op":"append","media":"/x/a.mp4","in":0,"out":50},
                                 {"op":"append","media":"/x/a.mp4","in":50,"out":90},
                                 {"op":"marker","at":10},{"op":"marker","at":40},{"op":"marker","at":45},
                                 {"op":"marker","at":60}])");
        CHECK_EQ(markers(r), QVector<int>({10, 40, 45, 60}));
        r = edit(R"([{"op":"insert","media":"/x/a.mp4","at":20,"in":0,"out":10}])"); // 10 frames at 20
        CHECK_EQ(markers(r), QVector<int>({10, 50, 55, 70}));
        const QVector<int> ids = clipsOfV1();
        r = edit(QString(R"([{"op":"trim","clip":%1,"edge":"end","by":-5,"mode":"ripple"}])").arg(ids[2]).toUtf8().constData());
        CHECK_EQ(markers(r), QVector<int>({10, 50, 55, 65})); // [55, 60) trimmed off, 55 = the cut stays
        r = edit(QString(R"([{"op":"delete","clips":[%1],"ripple":true}])").arg(ids.last()).toUtf8().constData());
        CHECK_EQ(markers(r), QVector<int>({10, 50, 55})); // the last clip [55, 95) takes 65, the one at its start stays
    }

    // --- With real media (ffmpeg): loudness of a file and of the mix, normalize, mixer
    if (!Check::haveFfmpeg()) return Check::result();
    Check::initEngine();
    // Several audio streams (game recording: game, Discord …): ops for audio clips change only the given stream's
    // clip, the video clip stands for all of them, linked:true takes all partners too
    {
        const QString multi = Check::makeMedia(dir.filePath("streams.mkv"),
                                               {"-f", "lavfi", "-i", "color=c=gray:s=320x240:r=25:d=2", "-f", "lavfi", "-i",
                                                "sine=f=440:d=2", "-f", "lavfi", "-i", "sine=f=660:d=2", "-map", "0",
                                                "-map", "1", "-map", "2", "-c:v", "libx264", "-c:a", "aac"});
        if (CHECK(!multi.isEmpty())) {
            const QString proj = dir.filePath("streams.schneidi");
            run("new", {{"project", proj}});
            const QJsonObject placed = run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(multi)}});
            CHECK(!placed.contains("notes")); // two streams, no Mix among them
            QHash<QString, int> ids; // track -> its clip
            for (const QJsonValue& t : run("info", {{"project", proj}})["timeline"]["tracks"].toArray())
                if (!t["clips"].toArray().isEmpty()) ids[t["track"].toString()] = t["clips"][0]["id"].toInt();
            if (CHECK(ids.contains("V1") && ids.contains("A1") && ids.contains("A2"))) {
                run("edit", {{"project", proj},
                             {"ops", QString(R"([{"op":"volume","clips":[%1],"db":6},
                                                 {"op":"effect","clips":[%1],"effect":"denoise"},
                                                 {"op":"effect","clips":[%2],"effect":"stabilize"}])")
                                         .arg(ids["A2"]).arg(ids["V1"])}});
                ProjectData d;
                QString error;
                CHECK(ProjectFile::load(proj, &d, &error));
                const Clip* a1 = TimelineOps::findClip(d.timeline, ids["A1"]);
                const Clip* a2 = TimelineOps::findClip(d.timeline, ids["A2"]);
                CHECK(a1 && a1->volumeDb == 0.0 && !EffectRegistry::has(*a1, "denoise"));
                CHECK(a2 && a2->volumeDb == 6.0 && EffectRegistry::has(*a2, "denoise"));
                run("edit", {{"project", proj},
                             {"ops", QString(R"([{"op":"effect","clips":[%1],"effect":"denoise","remove":true},
                                                 {"op":"volume","clips":[%2],"db":-3,"linked":true}])")
                                         .arg(ids["V1"]).arg(ids["A2"])}});
                CHECK(ProjectFile::load(proj, &d, &error));
                a1 = TimelineOps::findClip(d.timeline, ids["A1"]);
                a2 = TimelineOps::findClip(d.timeline, ids["A2"]);
                CHECK(a1 && a1->volumeDb == -3.0 && a2 && a2->volumeDb == -3.0);
                CHECK(a2 && !EffectRegistry::has(*a2, "denoise"));
            }
        }
    }
    // A recording with a Mix stream next to its single streams (OBS, clip tools): placed with every stream playing,
    // the answer says that everything is heard twice and which clips turn the Mix off; the game template mutes it
    // (an AI cut a 9:16 short from such a clip in the vertical template, measured -14 LUFS and never noticed)
    {
        const QString mixed = Check::makeMedia(
            dir.filePath("mixed.mkv"),
            {"-f", "lavfi", "-i", "color=c=gray:s=320x240:r=25:d=2", "-f", "lavfi", "-i", "sine=f=440:d=2", "-f", "lavfi",
             "-i", "sine=f=660:d=2", "-f", "lavfi", "-i", "sine=f=880:d=2", "-map", "0", "-map", "1", "-map", "2", "-map", "3",
             "-c:v", "libx264", "-c:a", "aac", "-metadata:s:a:0", "title=Mix", "-metadata:s:a:1", "title=Game",
             "-metadata:s:a:2", "title=Mic"});
        if (CHECK(!mixed.isEmpty())) {
            const QString proj = dir.filePath("mixed.schneidi");
            run("new", {{"project", proj}, {"template", "vertical"}});
            const QJsonObject r = run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"keep","media":"%1","ranges":[[0,10],[20,30]]}])").arg(mixed)}});
            const QString note = r["notes"].toArray().at(0).toString();
            int mixA = 0, mixB = 0;
            for (const QJsonValue& c : r["changes"]["added"].toArray())
                if (c["track"].toString() == "A1") (mixA ? mixB : mixA) = c["id"].toInt();
            if (!CHECK(note.contains("mixed.mkv: its Mix stream plays together with its single streams (Game, Mic)")
                       && note.contains(QString("{op:'disable', clips:[%1,%2]}").arg(std::min(mixA, mixB)).arg(std::max(mixA, mixB)))))
                std::printf("       note: %s\n", qPrintable(note));
            // Following the hint turns exactly the Mix off: the picture and the single streams play on (12-B1: the
            // whole link group went off, black and silent); a picture takes its sound along, with a note
            const QJsonObject off = run("edit", {{"project", proj},
                                                 {"ops", QString(R"([{"op":"disable","clips":[%1,%2]}])").arg(mixA).arg(mixB)}});
            int enabled = 0, disabled = 0;
            for (const QJsonValue& t : run("info", {{"project", proj}})["timeline"]["tracks"].toArray())
                for (const QJsonValue& c : t["clips"].toArray()) {
                    const bool isMix = c["id"].toInt() == mixA || c["id"].toInt() == mixB;
                    const bool on = c["enabled"].toBool(true);
                    if (!CHECK(on != isMix)) std::printf("       clip %d on %s: enabled %d\n", c["id"].toInt(), qPrintable(t["track"].toString()), on);
                    (on ? enabled : disabled)++;
                }
            CHECK_EQ(disabled, 2);
            CHECK(enabled >= 6);
            CHECK(off["notes"].toArray().at(0).toString().startsWith("disable: only the named sound clips"));
            int picture = 0;
            for (const QJsonValue& c : r["changes"]["added"].toArray())
                if (c["track"].toString() == "V1" && !picture) picture = c["id"].toInt();
            const QJsonObject on = run("edit", {{"project", proj},
                                                {"ops", QString(R"([{"op":"disable","clips":[%1]}])").arg(picture)}});
            CHECK(on["notes"].toArray().at(0).toString().startsWith("disable: the picture took its linked sound ["));
            const QJsonObject help = run("help", {{"command", "edit"}, {"op", "disable"}});
            CHECK(help["commands"].toArray().at(0)["ops"].toArray().at(0)["op"].toString() == "enable");
            const QString gameProj = dir.filePath("mixed-game.schneidi");
            run("new", {{"project", gameProj}, {"template", "game"}});
            CHECK(!run("edit", {{"project", gameProj}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(mixed)}}).contains("notes"));
        }
    }
    // `new` with media: frame rate and size from the first video (sound and stills first do not count), what is
    // given or fixed by the start template stays; without video the template's 25 fps
    {
        const QString sound = Check::makeMedia(dir.filePath("first.wav"), {"-f", "lavfi", "-i", "sine=f=440:d=1"});
        const QString sixty = Check::makeMedia(dir.filePath("sixty.mp4"),
                                               {"-f", "lavfi", "-i", "testsrc2=s=640x360:r=60:d=1", "-c:v", "libx264",
                                                "-pix_fmt", "yuv420p"});
        if (CHECK(!sound.isEmpty() && !sixty.isEmpty())) {
            const QString proj = dir.filePath("from-media.schneidi");
            const QJsonObject r = run("new", {{"project", proj}, {"media", QJsonArray{sound, sixty}}});
            CHECK_EQ(r["format"]["fps"].toDouble(), 60.0);
            CHECK_EQ(r["format"]["width"].toInt(), 640);
            CHECK_EQ(r["format"]["height"].toInt(), 360);
            CHECK_EQ(r["format_from"].toString(), sixty);
            // The media lengths count in that rate (1 s = 60 frames)
            bool counted = false;
            for (const QJsonValue& m : r["media"].toArray())
                if (m["path"].toString() == sixty) counted = CHECK_EQ(m["frames"].toInt(), 60);
            CHECK(counted);
            const QJsonObject given = run("new", {{"project", proj}, {"overwrite", true}, {"media", QJsonArray{sixty}},
                                                  {"fps", 30}, {"width", 1280}, {"height", 720}});
            CHECK_EQ(given["format"]["fps"].toDouble(), 30.0);
            CHECK_EQ(given["format"]["width"].toInt(), 1280);
            const QJsonObject vertical = run("new", {{"project", proj}, {"overwrite", true}, {"media", QJsonArray{sixty}},
                                                     {"template", "vertical"}});
            CHECK_EQ(vertical["format"]["fps"].toDouble(), 60.0); // its frame rate comes from the material
            CHECK_EQ(vertical["format"]["width"].toInt(), 1080);   // its size is fixed
            CHECK_EQ(vertical["format"]["height"].toInt(), 1920);
            const QJsonObject soundOnly = run("new", {{"project", proj}, {"overwrite", true}, {"media", QJsonArray{sound}}});
            CHECK_EQ(soundOnly["format"]["fps"].toDouble(), 25.0);
            CHECK_EQ(soundOnly["format"]["width"].toInt(), 1920);
            CHECK(!soundOnly.contains("format_from"));
        }
    }
    {
        const QString noise = Check::makeMedia(dir.filePath("noise.wav"),
                                               {"-f", "lavfi", "-i", "anoisesrc=color=pink:amplitude=0.2:duration=6:seed=3:sample_rate=48000",
                                                "-ac", "2", "-c:a", "pcm_s16le"});
        const QString proj = dir.filePath("audio.schneidi");
        run("new", {{"project", proj}});
        const QJsonObject file = run("loudness", {{"source", noise}})["loudness"].toObject();
        const double fileLufs = file["integrated_lufs"].toDouble();
        CHECK(fileLufs < -10 && fileLufs > -40);
        CHECK(file["true_peak_db"].toDouble() >= file["sample_peak_db"].toDouble());
        run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(noise)}});
        const auto mix = [&] { return run("loudness", {{"source", proj}})["loudness"]["integrated_lufs"].toDouble(); };
        CHECK(std::abs(mix() - fileLufs) < 0.3);
        const int clip = run("info", {{"project", proj}})["timeline"]["tracks"][2]["clips"][0]["id"].toInt();
        run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"normalize","clips":[%1],"mode":"lufs","target":-20}])").arg(clip)}});
        CHECK(std::abs(mix() + 20) < 0.3);
        run("edit", {{"project", proj}, {"ops", R"([{"op":"mixer","track":"master","volume_db":-6}])"}});
        CHECK(std::abs(mix() + 26) < 0.3);
        run("edit", {{"project", proj}, {"ops", R"([{"op":"mixer","track":"A1","mute":true}])"}});
        CHECK(mix() < -100);
        // info shows what the header/mixer ops set (also in the summary), the master always
        {
            const QString sp = dir.filePath("state.schneidi");
            run("new", {{"project", sp}});
            run("edit", {{"project", sp}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(noise)}});
            QJsonObject master = run("info", {{"project", sp}, {"summary", true}})["timeline"]["master"].toObject();
            CHECK_EQ(master["volume_db"].toDouble(), 0.0);
            CHECK(master.contains("limiter") && !master["limiter"].toBool());
            CHECK_EQ(master["limiter_db"].toDouble(), -1.2); // kDefaultLimiterDb: a little under check's -1 dBTP
            run("edit", {{"project", sp}, {"ops", R"([{"op":"mixer","track":"A1","mute":true},
                {"op":"mixer","track":"A2","solo":true},{"op":"track","track":"V2","hidden":true,"lock":true},
                {"op":"mixer","track":"master","volume_db":-3,"limiter":true,"limiter_db":-2}])"}});
            for (const bool summary : {true, false}) {
                const QJsonObject tl = run("info", {{"project", sp}, {"summary", summary}})["timeline"].toObject();
                const QJsonArray tracks = tl["tracks"].toArray(); // V1, V2, A1, A2
                CHECK(!tracks[0].toObject().contains("hidden") && !tracks[0].toObject().contains("muted")); // defaults
                CHECK(tracks[1]["hidden"].toBool() && tracks[1]["locked"].toBool());
                CHECK(tracks[2]["muted"].toBool() && !tracks[2].toObject().contains("solo"));
                CHECK(tracks[3]["solo"].toBool() && !tracks[3].toObject().contains("muted"));
                master = tl["master"].toObject();
                CHECK_EQ(master["volume_db"].toDouble(), -3.0);
                CHECK(master["limiter"].toBool());
                CHECK_EQ(master["limiter_db"].toDouble(), -2.0);
            }
            run("edit", {{"project", sp}, {"ops", R"([{"op":"mixer","track":"master","limiter":false}])"}});
            master = run("info", {{"project", sp}, {"summary", true}})["timeline"]["master"].toObject();
            CHECK(master.contains("limiter") && !master["limiter"].toBool());
            CHECK_EQ(master["limiter_db"].toDouble(), -2.0); // the ceiling stays for the next time
        }
        const QJsonObject perClip = run("loudness", {{"source", proj}, {"clips", QJsonArray{clip}}});
        CHECK(std::abs(perClip["clips"][0]["loudness"]["integrated_lufs"].toDouble() - fileLufs) < 0.3);
        // Loudness up to the top: the answer warns about the true peak
        {
            const QString hot = Check::makeMedia(dir.filePath("hot.wav"),
                                                 {"-f", "lavfi", "-i", "anoisesrc=color=pink:amplitude=0.9:duration=3:seed=3:sample_rate=48000",
                                                  "-ac", "2", "-c:a", "pcm_s16le"});
            const QString hp = dir.filePath("hot.schneidi");
            run("new", {{"project", hp}});
            run("edit", {{"project", hp}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(hot)}});
            const int id = run("info", {{"project", hp}})["timeline"]["tracks"][2]["clips"][0]["id"].toInt();
            const QJsonObject loud = run("edit", {{"project", hp}, {"ops", QString(R"([{"op":"normalize","clips":[%1],"mode":"lufs","target":-6}])").arg(id)}});
            CHECK(QJsonDocument(loud["notes"].toArray()).toJson().contains("dBTP"));
        }
        // Normalize beyond the clip's +12 dB: allow_track_gain puts the rest on the track, the other clip stays
        {
            const QString faint = Check::makeMedia(dir.filePath("faint.wav"),
                                                   {"-f", "lavfi", "-i", "anoisesrc=color=pink:amplitude=0.004:duration=3:seed=3:sample_rate=48000",
                                                    "-ac", "2", "-c:a", "pcm_s16le"});
            const QString tp = dir.filePath("track.schneidi");
            run("new", {{"project", tp}});
            run("edit", {{"project", tp}, {"ops", QString(R"([{"op":"append","media":"%1"},{"op":"append","media":"%2"}])").arg(faint, noise)}});
            const QJsonArray clips = run("info", {{"project", tp}})["timeline"]["tracks"][2]["clips"].toArray();
            const int quiet = clips[0]["id"].toInt(), other = clips[1]["id"].toInt();
            const auto part = [&](const char* from, const char* to) {
                return run("loudness", {{"source", tp}, {"from", from}, {"to", to}})["loudness"]["integrated_lufs"].toDouble();
            };
            const double otherBefore = part("3s", "6s");
            const double faintLufs = run("loudness", {{"source", tp}, {"clips", QJsonArray{quiet}}})["clips"][0]["loudness"]["integrated_lufs"].toDouble();
            const double target = faintLufs + 18; // 6 dB more than the clip volume can give
            // relative (several voice clips evened out together): the same note, not silently 6 dB short (an AI
            // normalized a whispering interview to -16 and only the master fader showed it)
            const QJsonObject rel = run("edit", {{"project", tp}, {"dry_run", true}, {"ops", QString(R"([{"op":"normalize","clips":[%1],"mode":"lufs","target":%2,"relative":true}])").arg(quiet).arg(target)}});
            const QString relNote = rel["notes"].toArray().at(0).toString();
            if (!CHECK(relNote.contains("clip volume ends at +12 dB: they stay 6.0 dB under the target")
                       || relNote.contains("they stay 5.9 dB") || relNote.contains("they stay 6.1 dB")))
                std::printf("       note: %s\n", qPrintable(relNote));
            const QJsonObject r = run("edit", {{"project", tp}, {"ops", QString(R"([{"op":"normalize","clips":[%1],"mode":"lufs","target":%2,"allow_track_gain":true}])").arg(quiet).arg(target)}});
            CHECK(QJsonDocument(r["notes"].toArray()).toJson().contains("allow_track_gain"));
            const QJsonObject track = run("info", {{"project", tp}})["timeline"]["tracks"][2].toObject();
            CHECK(std::abs(track["volume_db"].toDouble() - 6) < 0.2);
            if (!CHECK(std::abs(part("0s", "3s") - target) < 0.3)) std::printf("       quiet %.2f, want %.2f\n", part("0s", "3s"), target);
            CHECK(std::abs(part("3s", "6s") - otherBefore) < 0.2);
            CHECK_EQ(track["clips"][1]["id"].toInt(), other);
        }
        // Silence of the timeline sound: timeline frames, tracks by number or by audio stream name
        {
            const QString gap = Check::makeMedia(dir.filePath("gap.mka"),
                                                 {"-f", "lavfi", "-i", "anoisesrc=color=pink:amplitude=0.3:duration=6:seed=3:sample_rate=48000",
                                                  "-af", "volume=enable='between(t,2,4)':volume=0", "-ac", "2", "-c:a", "flac",
                                                  "-metadata:s:a:0", "title=Mikro"});
            const QString gp = dir.filePath("gap.schneidi");
            run("new", {{"project", gp}});
            run("edit", {{"project", gp}, {"ops", QString(R"([{"op":"append","media":"%1"},{"op":"append","media":"%1"}])").arg(gap)}});
            const int fps = int(std::lround(run("info", {{"project", gp}})["format"]["fps"].toDouble()));
            const QJsonObject si = run("silence", {{"file", gp}, {"tracks", "mikro"}, {"from", "6s"}});
            const QJsonArray pauses = si["silence"].toArray();
            CHECK_EQ(pauses.size(), 1); // only the one in the second clip (from 6s on)
            CHECK(std::abs(pauses[0]["from"].toInt() - 8 * fps) <= fps / 5 + 1);
            CHECK(std::abs(pauses[0]["to"].toInt() - 10 * fps) <= fps / 5 + 1);
            CHECK_EQ(run("silence", {{"file", gp}, {"tracks", "A1"}})["silence"].toArray().size(), 2);
            CHECK_EQ(errorOf("silence", {{"file", gp}, {"tracks", "Discord"}}), QString("BAD_ARGUMENT"));
            // The answer's ranges go straight back (review 25.11.): delete_range takes silence's {from, to, ...}
            // objects, cut_pauses the entries of a list ({n, from, to}); [from, to] pairs as before
            const QString gp2 = dir.filePath("gap2.schneidi");
            QFile::copy(gp, gp2);
            const auto lengthOf = [&](const QString& p) {
                return run("info", {{"project", p}, {"summary", true}})["timeline"]["length_s"].toDouble();
            };
            const double before = lengthOf(gp);
            const QJsonArray all = run("silence", {{"file", gp}, {"tracks", "A1"}})["silence"].toArray();
            run("edit", {{"project", gp}, {"ops", QJsonArray{QJsonObject{{"op", "delete_range"}, {"ranges", all}}}}});
            double removed = 0; // the two pauses of 2 s less the pads silence leaves
            for (const QJsonValue& v : all) removed += v["to_s"].toDouble() - v["from_s"].toDouble();
            CHECK(all.size() == 2 && removed > 3);
            if (!CHECK(std::abs(lengthOf(gp) - (before - removed)) < 0.1))
                std::printf("       %.3f -> %.3f, ranges %s\n", before, lengthOf(gp), QJsonDocument(all).toJson(QJsonDocument::Compact).constData());
            QJsonArray entries;
            for (const QJsonValue& v : all)
                entries << QJsonObject{{"n", entries.size() + 1}, {"from", v["from"]}, {"to", v["to"]}, {"kind", "pause"}};
            run("edit", {{"project", gp2}, {"ops", QJsonArray{QJsonObject{{"op", "cut_pauses"}, {"ranges", entries}}}}});
            if (!CHECK(std::abs(lengthOf(gp2) - (before - removed)) < 0.1)) std::printf("       cut_pauses: %.3f\n", lengthOf(gp2));
            CHECK(messageOf("edit", {{"project", gp2}, {"ops", R"([{"op":"delete_range","ranges":[{"from":1}]}])"}})
                      .contains("{from, to}"));
        }
        // Render with a preset (audio only) and a range
        run("edit", {{"project", proj}, {"ops", R"([{"op":"mixer","track":"A1","mute":false}])"}});
        QString wavPreset; // name in the test's UI language
        for (const RenderPreset& p : RenderPresets::builtins())
            if (p.settings.format == "wav") wavPreset = p.name;
        const QJsonObject rendered = run("render", {{"project", proj}, {"out", dir.filePath("out")}, {"preset", wavPreset.toUpper()},
                                                    {"from", 0}, {"to", "2s"}});
        CHECK(rendered["out"].toString().endsWith(".wav"));
        CHECK_EQ(rendered["preset"].toString(), wavPreset);
        CHECK(QFileInfo(rendered["out"].toString()).size() > 100000);
        // A track left out of one render only (AI run 2026-10-28 muted the voice in the mixer, rendered, unmuted)
        {
            const QJsonObject silent = run("render", {{"project", proj}, {"out", dir.filePath("nonoise.wav")}, {"format", "wav"},
                                                      {"to", "2s"}, {"mute_tracks", "A1"}});
            const double lufs = run("loudness", {{"source", silent["out"].toString()}})["loudness"]["integrated_lufs"].toDouble();
            CHECK(lufs < -100);
            CHECK(mix() > -100); // the project's A1 still plays
            CHECK(messageOf("render", {{"project", proj}, {"out", dir.filePath("x.wav")}, {"format", "wav"},
                                       {"mute_tracks", QJsonArray{"A9"}}})
                      .contains("there is no A9"));
        }
        // The extension must fit the format (it decides the container): refused at once, naming the ones that fit
        {
            const QString webm = messageOf("render", {{"project", proj}, {"out", dir.filePath("x.webm")}});
            CHECK(webm.contains("'.webm' does not fit format h264") && webm.contains(".mp4") && webm.contains(".mov")
                  && webm.contains("format vp9"));
            // A sound file's extension names the format by itself
            const QJsonObject wav = run("render", {{"project", proj}, {"out", dir.filePath("x.wav")}, {"to", "1s"}});
            CHECK_EQ(wav["format"].toString(), QString("wav"));
            CHECK(QFileInfo(dir.filePath("x.wav")).size() > 1000);
            CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("x.txt")}}), QString("BAD_ARGUMENT"));
            const QString mp4 = messageOf("render", {{"project", proj}, {"out", dir.filePath("x.mp4")}, {"format", "wav"}});
            CHECK(mp4.contains("does not fit format wav: use .wav"));
            CHECK(!mp4.contains(".mp4,") && !mp4.contains(".mov"));
            CHECK(!QFileInfo::exists(dir.filePath("x.webm")) && !QFileInfo::exists(dir.filePath("x.txt")));
            // Other containers of the format are fine
            CHECK(QFileInfo(run("render", {{"project", proj}, {"out", dir.filePath("x.mkv")}, {"height", 180},
                                           {"to", "1s"}})["out"].toString()).size() > 1000);
        }
        // Effects this version does not have (frei0r/LADSPA plugins of a project from before 0.15): render without them
        // and say so (clip, effect, picture or sound); info marks them like the inspector's "not available"
        {
            const QString old = dir.filePath("old-plugins.schneidi");
            run("new", {{"project", old}, {"media", QJsonArray{dir.filePath("x.mkv")}}});
            run("edit", {{"project", old}, {"ops", QString(R"([{"op":"append","media":"%1"}])").arg(dir.filePath("x.mkv"))}});
            ProjectData d;
            QString error;
            CHECK(ProjectFile::load(old, &d, &error));
            Timeline& tl = d.timeline; // the open timeline
            int videoClip = 0, audioClip = 0;
            const auto first = [](QVector<Track>& tracks) -> Clip* {
                for (Track& t : tracks)
                    if (!t.clips.isEmpty()) return &t.clips[0];
                return nullptr;
            };
            if (CHECK(first(tl.video) && first(tl.audio))) {
                Clip& v = *first(tl.video);
                Clip& au = *first(tl.audio);
                v.effects << EffectInstance{"frei0r.retired", {{"0", 0.5}}, true};
                au.effects << EffectInstance{"ladspa.1408", {}, true};
                au.effects << EffectInstance{"ladspa.off", {}, false}; // switched off: nothing to skip
                videoClip = v.id;
                audioClip = au.id;
            }
            CHECK(ProjectFile::save(d, old, &error));
            const QJsonObject r = run("render", {{"project", old}, {"out", dir.filePath("old.mp4")}, {"height", 180},
                                                 {"to", "1s"}});
            const QJsonArray skipped = r["skipped_effects"].toArray();
            if (!CHECK_EQ(skipped.size(), qsizetype(2))) std::printf("       %s\n", QJsonDocument(skipped).toJson().constData());
            else {
                CHECK_EQ(skipped[0].toObject(), (QJsonObject{{"clip", videoClip}, {"effect", "frei0r.retired"}, {"kind", "video"}}));
                CHECK_EQ(skipped[1].toObject(), (QJsonObject{{"clip", audioClip}, {"effect", "ladspa.1408"}, {"kind", "audio"}}));
            }
            // Only sound written: only the sound's effects
            const QJsonArray soundOnly = run("render", {{"project", old}, {"out", dir.filePath("old.wav")},
                                                        {"format", "wav"}, {"to", "1s"}})["skipped_effects"].toArray();
            CHECK(soundOnly.size() == 1 && soundOnly[0]["effect"].toString() == "ladspa.1408");
            CHECK(!run("render", {{"project", proj}, {"out", dir.filePath("new.wav")}, {"format", "wav"}, {"to", "1s"}})
                       .contains("skipped_effects"));
            int marked = 0, effects = 0;
            for (const QJsonValue& t : run("info", {{"project", old}})["timeline"]["tracks"].toArray())
                for (const QJsonValue& c : t["clips"].toArray())
                    for (const QJsonValue& e : c["effects"].toArray()) {
                        ++effects;
                        if (e.toObject().contains("available")) {
                            ++marked;
                            CHECK(e["effect"].toString().contains('.') && e["available"] == false);
                        }
                    }
            CHECK_EQ(marked, 3);
            CHECK(effects >= 3);
            // Such an effect can be switched off (then nothing is skipped for it), not added or set
            run("edit", {{"project", old}, {"ops", QString(R"([{"op":"effect","clips":[%1],"effect":"frei0r.retired",)"
                                                           R"("enabled":false}])").arg(videoClip)}});
            const QJsonArray after = run("render", {{"project", old}, {"out", dir.filePath("old2.mp4")}, {"height", 180},
                                                    {"to", "1s"}})["skipped_effects"].toArray();
            CHECK(after.size() == 1 && after[0]["effect"].toString() == "ladspa.1408");
            // A muted track plays nothing: nothing of it is skipped
            CHECK(!run("render", {{"project", old}, {"out", dir.filePath("old3.wav")}, {"format", "wav"}, {"to", "1s"},
                                  {"mute_tracks", QJsonArray{"A1"}}})
                       .contains("skipped_effects"));
            CHECK_EQ(errorOf("edit", {{"project", old}, {"ops", QString(R"([{"op":"effect","clips":[%1],)"
                                                                        R"("effect":"frei0r.retired","params":{"0":1}}])").arg(videoClip)}}),
                     QString("NOT_FOUND"));
            CHECK_EQ(errorOf("edit", {{"project", old}, {"ops", QString(R"([{"op":"effect","clips":[%1],)"
                                                                        R"("effect":"frei0r.nowhere","enabled":false}])").arg(videoClip)}}),
                     QString("NOT_FOUND"));
        }
        // Video encoder: the answer says which one wrote the file
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("x.mp4")}, {"encoder", "gpu"}}),
                 QString("BAD_ARGUMENT"));
        const QJsonObject sw = run("render", {{"project", proj}, {"out", dir.filePath("sw.mp4")}, {"encoder", "software"},
                                              {"height", 180}, {"to", "1s"}, {"threads", 2}});
        CHECK_EQ(sw["encoder"].toString(), QString("libx264"));
        CHECK(!sw.contains("encoder_note"));
        // Threads for one render (a render beside a game froze the PC): capped to the machine, at least 1
        CHECK_EQ(sw["threads"].toInt(), std::min(2, Exporter::availableThreads()));
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("t.mp4")}, {"threads", 0}}), QString("BAD_ARGUMENT"));
        const QJsonObject autoEnc = run("render", {{"project", proj}, {"out", dir.filePath("auto.mp4")}, {"height", 180},
                                                   {"to", "1s"}});
        CHECK(autoEnc["encoder"].toString().startsWith("h264_") || autoEnc["encoder"].toString() == "libx264");
        // Output height: too small is refused (it gave a 1920x1080 file and the answer said 2x0); an odd one is
        // rounded down to even and the long side follows it, the answer says the file's size
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("h1.mp4")}, {"height", 1}, {"to", "1s"}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("h0.mp4")}, {"height", 9000}, {"to", "1s"}}),
                 QString("BAD_ARGUMENT"));
        {
            const QJsonObject odd = run("render", {{"project", proj}, {"out", dir.filePath("h181.mp4")}, {"height", 181},
                                                   {"to", "1s"}, {"encoder", "software"}});
            CHECK_EQ(odd["width"].toInt(), 320);
            CHECK_EQ(odd["height"].toInt(), 180);
            const QJsonObject pf = run("probe", {{"file", odd["out"].toString()}});
            CHECK_EQ(pf["width"].toInt(), 320);
            CHECK_EQ(pf["height"].toInt(), 180);
        }
        // probe says the file's own size, not the even one a project of it gets; a file URL is its local path
        {
            const QString oddFile = Check::makeMedia(dir.filePath("odd 641.mkv"), {"-f", "lavfi", "-i", "color=c=red:s=641x359:d=0.2:r=25",
                                                                                     "-c:v", "ffv1"});
            const QJsonObject pf = run("probe", {{"file", QUrl::fromLocalFile(oddFile).toString()}});
            CHECK_EQ(pf["file"].toString(), oddFile);
            CHECK_EQ(pf["width"].toInt(), 641);
            CHECK_EQ(pf["height"].toInt(), 359);
        }
        // Scopes of a mid-grey frame: luma in the middle, nothing clipped, no cast
        const QString grey = Check::makeMedia(dir.filePath("grey.mp4"),
                                              {"-f", "lavfi", "-i", "color=c=0x808080:s=320x180:d=1:r=25", "-c:v", "libx264",
                                               "-pix_fmt", "yuv420p"});
        const QJsonObject sc = run("scopes", {{"source", grey}, {"out", dir.filePath("scopes.png")}, {"types", "waveform,histogram"}});
        const QJsonObject st = sc["stats"].toObject();
        CHECK(std::abs(st["luma_mean"].toInt() - 512) < 25);
        CHECK_EQ(st["white_clipped_pct"].toDouble(), 0.0);
        CHECK(std::abs(st["cast"]["red"].toDouble()) < 2);
        CHECK(QImage(dir.filePath("scopes.png")).width() == 960);
        CHECK_EQ(errorOf("scopes", {{"source", grey}, {"types", "rainbow"}}), QString("BAD_ARGUMENT"));
        // Import into an empty project of another frame rate: a note how to match it; the same rate: nothing to say
        const QString fifty = Check::makeMedia(dir.filePath("fifty.mp4"),
                                               {"-f", "lavfi", "-i", "color=c=gray:s=320x180:d=1:r=50", "-c:v", "libx264",
                                                "-pix_fmt", "yuv420p"});
        const QString rateProject = dir.filePath("rate.schneidi");
        run("new", {{"project", rateProject}});
        const QJsonObject other = run("import", {{"project", rateProject}, {"files", QJsonArray{fifty}}});
        CHECK(other["notes"].toArray().at(0).toString().contains("`format` with fps 50"));
        CHECK(!run("import", {{"project", rateProject}, {"files", QJsonArray{grey}}}).contains("notes"));
    }
    // 0.7.1 additions: help for single ops, info summary, relative times, frames crop/sources, probe of several
    // files, peaks, region events, ducking, linked fades, mixer target_lufs
    {
        const QJsonObject h = run("help", {{"command", "edit"}, {"op", "speed_ramp,marker"}});
        CHECK_EQ(h["commands"][0]["ops"].toArray().size(), 2);
        CHECK_EQ(errorOf("help", {{"command", "edit"}, {"op", "nope"}}), QString("NOT_FOUND"));

        // Tone bursts at 2-3 s and 6-7 s over a picture with a white box appearing top right at 4 s
        const QString clip = Check::makeMedia(
            dir.filePath("bursts.mp4"),
            {"-f", "lavfi", "-i", "color=c=0x303030:s=320x180:d=10:r=25,drawbox=x=240:y=10:w=60:h=30:c=white:t=fill:enable='gte(t,4)'",
             "-f", "lavfi", "-i", "aevalsrc='if(between(t,2,3)+between(t,6,7),0.5*sin(2*PI*440*t),0)':d=10:s=48000",
             "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
        const QString music = Check::makeMedia(dir.filePath("music.wav"), {"-f", "lavfi", "-i", "sine=frequency=300:duration=10"});
        const QString proj = dir.filePath("new.schneidi");
        run("new", {{"project", proj}, {"fps", 25}, {"width", 320}, {"height", 180}, {"overwrite", true}});
        const auto ed = [&](const QString& ops) { return run("edit", {{"project", proj}, {"ops", ops}}); };
        ed(QString("[{\"op\":\"append\",\"media\":\"%1\",\"in\":\"1s\"},{\"op\":\"append\",\"media\":\"%1\"},"
                   "{\"op\":\"place\",\"media\":\"%2\",\"at\":0,\"track\":\"A2\"}]").arg(clip, music));
        const QJsonObject sum = run("info", {{"project", proj}, {"summary", true}});
        CHECK_EQ(sum["timeline"]["clips"].toInt(), 5);
        CHECK(sum["timeline"]["tracks"][0]["clips"].isDouble());
        CHECK(sum["media"].isDouble());

        // Relative times: source 3 s of the first clip (in = 1 s) sits at 2 s; a speed ramp before it does not
        // shift a marker given by source time
        QJsonObject r = ed("[{\"op\":\"marker\",\"at\":{\"clip\":1,\"source\":\"3s\"}},{\"op\":\"marker\",\"at\":{\"clip\":3,\"offset\":10}},"
                           "{\"op\":\"marker\",\"at\":{\"clip\":3,\"from_end\":5}}]");
        QJsonArray markers = std::as_const(r)["timeline"]["markers"].toArray();
        CHECK_EQ(markers.size(), 3);
        CHECK_EQ(markers.at(0).toInt(), 50);
        CHECK_EQ(markers.at(1).toInt(), 235);
        CHECK_EQ(markers.at(2).toInt(), 470);
        r = ed(QString("[{\"op\":\"speed_ramp\",\"clip\":1,\"points\":[{\"at\":{\"clip\":1,\"source\":\"2s\"},\"speed\":0.5}]},"
                       "{\"op\":\"marker\",\"at\":{\"media\":\"%1\",\"source\":\"8s\"}}]").arg(clip));
        markers = std::as_const(r)["timeline"]["markers"].toArray();
        // The first clip that plays source 8 s: clip 1 (in 1 s, half speed from source 2 s): 25 + 150 * 2 = 325
        CHECK(markers.contains(QJsonValue(325)));

        CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", "[{\"op\":\"marker\",\"at\":{\"clip\":1}}]"}}), QString("none"));
        CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", "[{\"op\":\"marker\",\"at\":{\"clip\":3,\"source\":\"20s\"}}]"}}),
                 QString("BAD_ARGUMENT"));
        // Beyond the clip (10 s long): an error, not a time in the neighbour or before 0; its end is fine
        for (const char* at : {"{\"clip\":3,\"offset\":\"11s\"}", "{\"clip\":3,\"from_end\":\"20s\"}"})
            CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", QString("[{\"op\":\"marker\",\"at\":%1}]").arg(at)}}),
                     QString("BAD_ARGUMENT"));
        CHECK(messageOf("edit", {{"project", proj}, {"ops", "[{\"op\":\"marker\",\"at\":{\"clip\":3,\"offset\":300}}]"}})
                  .contains("only 00:00:10:00 long"));
        CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", "[{\"op\":\"marker\",\"at\":{\"clip\":3,\"from_end\":\"10s\"}}]"}, {"dry_run", true}}),
                 QString("none"));

        // frames: crop of the box region and two sources on one sheet
        Cli::Context ctx;
        ctx.mcp = true;
        const Cli::Command* frames = Cli::find("frames");
        const QJsonObject fr = frames->run(Cli::normalize(*frames, {{"source", clip}, {"at", QJsonArray{"5s"}}, {"crop", "240,10,60,30"}}), ctx);
        CHECK_EQ(fr["frames"].toArray().size(), 1);
#ifdef Q_OS_UNIX
        // A broken project whose media is a device: an image plugin asked whether /dev/zero is a picture read it
        // forever (frames, render and the app's preview hung)
        if (QFileInfo(QStringLiteral("/dev/zero")).exists()) {
            QFile f(proj);
            f.open(QIODevice::ReadOnly);
            QByteArray json = f.readAll();
            json.replace(clip.toUtf8(), "/dev/zero");
            const QString zero = dir.filePath("zero.schneidi");
            QFile z(zero);
            z.open(QIODevice::WriteOnly);
            z.write(json);
            z.close();
            Cli::Context zctx;
            zctx.mcp = true;
            QElapsedTimer zt;
            zt.start();
            try {
                frames->run(Cli::normalize(*frames, {{"source", zero}, {"at", QJsonArray{0}}}), zctx);
            } catch (const Cli::Error&) {
            }
            CHECK(zt.elapsed() < 20000);
        }
#endif
        if (CHECK(ctx.images.size() == 1)) {
            CHECK_EQ(ctx.images[0].width(), 60);
            CHECK(qGray(ctx.images[0].pixel(30, 15)) > 200); // the white box
        }
        Cli::Context ctx2;
        ctx2.mcp = true;
        const QJsonObject two = frames->run(
            Cli::normalize(*frames, {{"sources", QJsonArray{clip, clip}}, {"count", 2}, {"sheet", true}, {"crop", "0.5,0,0.5,0.5"}}), ctx2);
        CHECK_EQ(two["sources"].toArray().size(), 2);
        CHECK_EQ(ctx2.images.size(), 1);
        CHECK_EQ(errorOf("frames", {{"source", clip}, {"at", QJsonArray{0}}, {"crop", "1,2,3"}, {"out", dir.path()}}),
                 QString("BAD_ARGUMENT"));
        // Sound only: no picture to show (not a decoding error)
        CHECK_EQ(errorOf("frames", {{"source", dir.filePath("noise.wav")}, {"at", QJsonArray{0}}, {"out", dir.path()}}),
                 QString("NO_VIDEO"));
        // Contact sheet (0.10): fixed columns, tile width, a source with its own region and times
        Cli::Context ctx3;
        ctx3.mcp = true;
        const QJsonObject own = frames->run(
            Cli::normalize(*frames, {{"sources", QJsonArray{clip, QJsonObject{{"file", clip}, {"crop", "240,10,60,30"},
                                                                             {"at", QJsonArray{"5s", "6s", "7s"}}}}},
                                     {"count", 2}, {"sheet", true}, {"columns", 5}, {"tile_width", 200}}),
            ctx3);
        CHECK_EQ(own["sources"][0]["frames"].toArray().size(), 2);
        CHECK_EQ(own["sources"][1]["frames"].toArray().size(), 3); // own times replace 'count'
        CHECK_EQ(own["sheet_size"][0].toInt(), 5 * 200);           // 5 tiles of 200 px in one row
        if (CHECK(ctx3.images.size() == 1)) {
            const QImage& s = ctx3.images[0];
            // tile 4 = the cropped white box of the second source, scaled to the tile width (fitted into the cell)
            CHECK(qGray(s.pixel(3 * 200 + 100, s.height() / 2)) > 200);
        }
        CHECK_EQ(errorOf("frames", {{"sources", QJsonArray{QJsonObject{{"file", clip}, {"width", 10}}}}, {"at", QJsonArray{0}}}),
                 QString("BAD_ARGUMENT"));
        // A sheet named .png is a PNG (it was JPEG data under that name), any other name stays JPEG
        const auto magic = [](const QString& path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.read(4) : QByteArray();
        };
        run("frames", {{"source", clip}, {"count", 2}, {"sheet", true}, {"out", dir.filePath("sheet.png")}});
        CHECK_EQ(magic(dir.filePath("sheet.png")), QByteArray("\x89PNG"));
        run("frames", {{"source", clip}, {"count", 2}, {"sheet", true}, {"out", dir.filePath("sheet.jpg")}});
        CHECK(magic(dir.filePath("sheet.jpg")).startsWith("\xff\xd8"));
        // Folders on the way are made; a name without extension is a folder (a model wrote "C:/tmp/super_clip_check")
        run("frames", {{"source", clip}, {"count", 2}, {"sheet", true}, {"out", dir.filePath("new/check")}});
        CHECK(magic(dir.filePath("new/check/sheet.jpg")).startsWith("\xff\xd8"));
        run("frames", {{"source", clip}, {"count", 2}, {"sheet", true}, {"out", dir.filePath("more/s.png")}});
        CHECK_EQ(magic(dir.filePath("more/s.png")), QByteArray("\x89PNG"));

        const QJsonObject pr = run("probe", {{"files", QJsonArray{clip, dir.filePath("missing.mp4")}}});
        CHECK_EQ(pr["files"].toArray().size(), 2);
        CHECK(pr["files"][1].toObject().contains("error"));

        // peaks: the two bursts; region events: the box at 4 s
        const QJsonArray peaks = run("peaks", {{"file", clip}, {"threshold_db", -20}, {"min", "2s"}})["peaks"].toArray();
        if (CHECK_EQ(peaks.size(), 2)) {
            CHECK(std::abs(peaks[0]["s"].toDouble() - 2.5) < 0.6);
            CHECK(std::abs(peaks[1]["s"].toDouble() - 6.5) < 0.6);
        }
        const QJsonArray changes = run("scenes", {{"file", clip}, {"region", "0.7,0,0.3,0.3"}})["changes"].toArray();
        if (CHECK_EQ(changes.size(), 1)) CHECK(std::abs(changes[0]["s"].toDouble() - 4.0) < 0.3);
        // Looked at with a 9:16 project (an AI cutting a short passes it for the frame rate): the recording keeps its
        // own picture - a crop, a region and the scopes are parts of it, not of a letterboxed 9:16 frame (the crop of
        // the kill feed came out black)
        const QString tall = dir.filePath("tall.schneidi");
        CHECK(!QJsonDocument(run("new", {{"project", tall}, {"fps", 50}, {"width", 1080}, {"height", 1920}})["notes"].toArray())
                   .toJson()
                   .contains("9:16"));
        // A vertical size that is no 9:16: `new` says so with the 9:16 size (a 9B model made 2160x3600)
        CHECK(QJsonDocument(run("new", {{"project", dir.filePath("odd.schneidi")}, {"width", 2160}, {"height", 3600}})["notes"]
                                .toArray())
                  .toJson()
                  .contains("use 2160x3840"));
        Cli::Context ctxTall;
        ctxTall.mcp = true;
        const QJsonObject inTall = frames->run(
            Cli::normalize(*frames, {{"source", clip}, {"project", tall}, {"at", QJsonArray{"5s"}}, {"crop", "240,10,60,30"}}),
            ctxTall);
        CHECK_EQ(inTall["frames"][0]["frame"].toInt(), 250); // frames count in the project's rate
        if (CHECK(ctxTall.images.size() == 1)) {
            CHECK_EQ(ctxTall.images[0].width(), 60);
            CHECK(qGray(ctxTall.images[0].pixel(30, 15)) > 200); // the white box
        }
        Cli::Context ctxWide;
        ctxWide.mcp = true;
        frames->run(Cli::normalize(*frames, {{"source", clip}, {"project", tall}, {"at", QJsonArray{"5s"}}}), ctxWide);
        if (CHECK(ctxWide.images.size() == 1)) CHECK(ctxWide.images[0].width() > ctxWide.images[0].height());
        const QJsonArray tallChanges =
            run("scenes", {{"file", clip}, {"region", "240,10,60,30"}, {"project", tall}})["changes"].toArray();
        if (CHECK_EQ(tallChanges.size(), 1)) CHECK(std::abs(tallChanges[0]["s"].toDouble() - 4.0) < 0.3);
        const QJsonObject tallScopes =
            run("scopes", {{"source", clip}, {"project", tall}, {"at", "2s"}, {"out", dir.filePath("tall-scopes.png")}});
        CHECK_EQ(tallScopes["stats"]["black_clipped_pct"].toDouble(), 0.0); // no letterbox bars in the numbers
        // peaks group (0.10): each tone burst is one group
        const QJsonArray groups = run("peaks", {{"file", clip}, {"threshold_db", -20}, {"group", "1s"}})["groups"].toArray();
        if (CHECK_EQ(groups.size(), 2)) {
            // the loudest frame of the steady tone: anywhere in its first half (FFmpeg 7.1's AAC encoder made the
            // first frame the loudest, 9.1's another one)
            CHECK(groups[0]["from_s"].toDouble() > 1.9 && groups[0]["from_s"].toDouble() < 2.6);
            CHECK(groups[0]["to_s"].toDouble() < 3.2);
            CHECK(groups[0]["hits"].toInt() >= 2);
        }
        // peaks time range (from / to): seconds, MM:SS, timecode, frames, open-ended, clamped, file-relative times,
        // bad ranges, help and MCP
        {
            const QJsonObject second =
                run("peaks", {{"file", clip}, {"from", "4s"}, {"to", "9s"}, {"threshold_db", -20}, {"min", "2s"}});
            CHECK_EQ(second.value("range")["from"].toInt(), 100);
            CHECK_EQ(second.value("range")["to"].toInt(), 225);
            const QJsonArray sp = second["peaks"].toArray();
            if (CHECK_EQ(sp.size(), 1)) {
                CHECK(std::abs(sp[0]["s"].toDouble() - 6.5) < 0.6); // file time, not relative to from
                CHECK(sp[0]["frame"].toInt() >= 150 && sp[0]["frame"].toInt() <= 175);
            }
            const QJsonObject first =
                run("peaks", {{"file", clip}, {"to", "0:04"}, {"threshold_db", -20}, {"min", "2s"}});
            CHECK_EQ(first.value("range")["from"].toInt(), 0);
            CHECK_EQ(first.value("range")["to"].toInt(), 100);
            const QJsonArray fp = first["peaks"].toArray();
            if (CHECK_EQ(fp.size(), 1)) CHECK(std::abs(fp[0]["s"].toDouble() - 2.5) < 0.6);

            const QJsonObject tcRange =
                run("peaks", {{"file", clip}, {"from", "00:00:05:00"}, {"threshold_db", -20}, {"group", "1s"}});
            CHECK_EQ(tcRange.value("range")["from"].toInt(), 125);
            CHECK_EQ(tcRange.value("range")["to"].toInt(), 250);
            const QJsonArray tg = tcRange["groups"].toArray();
            if (CHECK_EQ(tg.size(), 1)) {
                CHECK(tg[0]["from_s"].toDouble() > 5.9 && tg[0]["from_s"].toDouble() < 6.6);
                CHECK(tg[0]["to_s"].toDouble() < 7.2);
            }

            const QJsonObject clamped =
                run("peaks", {{"file", clip}, {"from", 100}, {"to", 999}, {"threshold_db", -20}, {"min", "2s"}});
            CHECK_EQ(clamped.value("range")["from"].toInt(), 100);
            CHECK_EQ(clamped.value("range")["to"].toInt(), 250);
            CHECK_EQ(clamped["peaks"].toArray().size(), 1);

            CHECK_EQ(errorOf("peaks", {{"file", clip}, {"from", "5s"}, {"to", "3s"}}), QString("BAD_ARGUMENT"));
            CHECK_EQ(errorOf("peaks", {{"file", clip}, {"from", "15s"}}), QString("BAD_ARGUMENT"));

            const QJsonObject h = run("help", {{"command", "peaks"}});
            const QJsonObject props = h["commands"].toArray()[0].toObject()["params"].toObject()["properties"].toObject();
            CHECK(props.contains("from"));
            CHECK(props.contains("to"));

            const QJsonObject mcpReply = Cli::Mcp::callTool(
                {{"name", "peaks"},
                 {"arguments", QJsonObject{{"file", clip}, {"from", "4s"}, {"to", "9s"}, {"threshold_db", -20}, {"min", "2s"}}}},
                {}, {});
            CHECK(!mcpReply["isError"].toBool());
            const QJsonObject mcpBody =
                QJsonDocument::fromJson(mcpReply["content"].toArray()[0].toObject()["text"].toString().toUtf8()).object();
            CHECK_EQ(mcpBody.value("range")["from"].toInt(), 100);
            CHECK_EQ(mcpBody.value("range")["to"].toInt(), 225);
            if (CHECK_EQ(mcpBody["peaks"].toArray().size(), 1))
                CHECK(std::abs(mcpBody["peaks"].toArray()[0].toObject()["s"].toDouble() - 6.5) < 0.6);
        }
        // Colour events (0.10): a yellow mark that appears at 3 s and stays counts, a yellow flash at 6 s and a
        // white box do not
        const QString marks = Check::makeMedia(
            dir.filePath("marks.mp4"),
            {"-f", "lavfi", "-i",
             "color=c=0x303030:s=320x180:d=8:r=25,drawbox=x=250:y=20:w=30:h=12:c=0xe7e371:t=fill:enable='gte(t,3)',"
             "drawbox=x=200:y=50:w=60:h=30:c=0xe7e371:t=fill:enable='between(t,6,6.12)',"
             "drawbox=x=200:y=90:w=60:h=30:c=white:t=fill:enable='gte(t,5)'",
             "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        const QJsonObject colorEvents = run("scenes", {{"file", marks}, {"region", "0.5,0,0.5,0.8"}, {"color", "#e7e371"}});
        const QJsonArray appeared = colorEvents["changes"].toArray();
        if (CHECK_EQ(appeared.size(), 1)) {
            CHECK(std::abs(appeared[0]["s"].toDouble() - 3.0) < 0.15);
            CHECK_EQ(appeared[0]["kind"].toString(), QString("appear"));
        }
        CHECK(colorEvents["most_pct"].toDouble() > 0.5);
        CHECK_EQ(errorOf("scenes", {{"file", marks}, {"color", "#e7e371"}}), QString("BAD_ARGUMENT")); // no region
        // A semi-transparent kill feed line (CS2): an opaque inner outline and a see-through outer one that only
        // matches the colour on a dark background. The background turns light (3 s) and dark again (4.5 s): the same
        // line looking stronger is no new kill (it was counted again before); the second line at 6 s is
        const QString lineAt1 = "x=400:y=20:w=200:h=26:t=2:c=0xd01010:enable='gte(t,1)',"
                                "drawbox=x=398:y=18:w=204:h=30:t=2:c=0xd01010@0.5:enable='gte(t,1)'";
        const QString lineAt6 = "x=400:y=62:w=200:h=26:t=2:c=0xd01010:enable='gte(t,6)',"
                                "drawbox=x=398:y=60:w=204:h=30:t=2:c=0xd01010@0.5:enable='gte(t,6)'";
        const QString feed = Check::makeMedia(
            dir.filePath("feed.mkv"),
            {"-f", "lavfi", "-i",
             "color=c=0x202020:s=640x360:d=8:r=25,drawbox=x=0:y=0:w=iw:h=ih:c=0x8090b0:t=fill:enable='between(t,3,4.5)',"
             "drawbox=" + lineAt1 + ",drawbox=" + lineAt6,
             "-c:v", "ffv1", "-pix_fmt", "bgr0"});
        const QJsonObject feedArgs{{"file", feed}, {"region", "0.5,0,0.5,0.4"}, {"color", "#961414"}, {"tolerance", 60}};
        QJsonObject feedBoth = feedArgs;
        feedBoth["only"] = "both";
        const QJsonArray lines = run("scenes", feedBoth)["changes"].toArray();
        if (CHECK_EQ(lines.size(), 2)) {
            CHECK(std::abs(lines[0]["s"].toDouble() - 1.0) < 0.15);
            CHECK(std::abs(lines[1]["s"].toDouble() - 6.0) < 0.15);
            CHECK_EQ(lines[1]["kind"].toString(), QString("appear"));
        }
        int feedKills = 0;
        for (const QJsonValue& c : run("highlights", feedArgs)["candidates"].toArray()) feedKills += c["kills"].toInt();
        CHECK_EQ(feedKills, 2);
        // top: 'keep' holds only the best N too (it held every candidate: keep put all moments on the timeline)
        {
            QJsonObject topArgs = feedArgs;
            topArgs["top"] = 1;
            const QJsonObject all = run("highlights", feedArgs), one = run("highlights", topArgs);
            CHECK(all["keep"].toArray().size() >= 2);
            if (CHECK_EQ(one["candidates"].toArray().size(), 1) && CHECK_EQ(one["keep"].toArray().size(), 1)) {
                CHECK_EQ(one["keep"][0][0].toInt(), one["candidates"][0]["from"].toInt());
                CHECK_EQ(one["keep"][0][1].toInt(), one["candidates"][0]["to"].toInt());
            }
        }
        // highlights (0.10): the mark as a kill with lead-in/out; without a kill feed the two tone bursts
        const QJsonObject hl = run("highlights", {{"file", marks}, {"region", "0.5,0,0.5,0.8"}, {"color", "#e7e371"}});
        if (CHECK_EQ(hl["candidates"].toArray().size(), 1)) {
            const QJsonObject c = hl["candidates"][0].toObject();
            CHECK_EQ(c["kills"].toInt(), 1);
            CHECK(std::abs(c["from_s"].toDouble() - 1.0) < 0.15); // 2 s before the kill at 3 s
            CHECK(std::abs(c["to_s"].toDouble() - 4.0) < 0.15);   // 1 s after
            CHECK_EQ(hl["keep"].toArray().size(), 1);
        }
        // A banner in the kill feed's colour (Valorant's yellow "BUY PHASE") is no kill: listed apart
        const QString banner = Check::makeMedia(
            dir.filePath("banner.mp4"),
            {"-f", "lavfi", "-i",
             "color=c=0x303030:s=320x180:d=6:r=25,drawbox=x=250:y=20:w=30:h=12:c=0xe7e371:t=fill:enable='gte(t,2)',"
             "drawbox=x=170:y=60:w=140:h=60:c=0xe7e371:t=fill:enable='gte(t,4)'",
             "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        const QJsonObject hb = run("highlights", {{"file", banner}, {"region", "0.5,0,0.5,0.8"}, {"color", "#e7e371"}});
        int bannerKills = 0;
        for (const QJsonValue& c : hb["candidates"].toArray()) bannerKills += c["kills"].toInt();
        CHECK_EQ(bannerKills, 1);
        if (CHECK_EQ(hb["banners"].toArray().size(), 1)) CHECK(std::abs(hb["banners"][0].toDouble() - 4.0) < 0.15);
        // The hit behind a kill (CS2 report 28.10.: kill_s came ~0.27 s after the hit): shots at 1.5 s and 2.0 s, the
        // kill feed line slides in from 2.12 s (in three steps, each under the 1 % of a banner) and is whole at 2.32 s. kill_s = the line, hit_s =
        // the last shot before it
        const QString hitClip = Check::makeMedia(
            dir.filePath("hit.mkv"),
            {"-f", "lavfi", "-i",
             "color=c=0x202020:s=640x360:d=4:r=25,"
             "drawbox=x=400:y=20:w=20:h=14:c=0xd01010:t=fill:enable='gte(t,2.12)',"
             "drawbox=x=400:y=20:w=50:h=14:c=0xd01010:t=fill:enable='gte(t,2.24)',"
             "drawbox=x=400:y=20:w=120:h=14:c=0xd01010:t=fill:enable='gte(t,2.32)'",
             "-f", "lavfi", "-i",
             "aevalsrc='0.01*(random(0)-0.5)+if(between(t,1.5,1.55)+between(t,2,2.05),0.8*sin(2*PI*900*t),0)':s=48000:d=4",
             "-c:v", "ffv1", "-pix_fmt", "bgr0", "-c:a", "pcm_s16le", "-shortest"});
        const QJsonObject hh = run("highlights", {{"file", hitClip}, {"region", "0.5,0,0.5,0.4"}, {"color", "#d01010"}});
        if (CHECK_EQ(hh["candidates"].toArray().size(), 1)) {
            const QJsonObject c = hh["candidates"][0].toObject();
            CHECK_EQ(c["kills"].toInt(), 1);
            CHECK(std::abs(c["kill_s"][0].toDouble() - 2.32) < 0.1);
            CHECK(std::abs(c["hit_s"][0].toDouble() - 2.0) < 0.05);
            CHECK_EQ(c["hit_by"][0].toString(), QString("sound"));
        }
        CHECK(hh["kills_note"].toString().contains("hit_s"));
        // CS2 (game from the file name): the player's lines by their thin red frame (1 px, rows y and y+30, right edge
        // at x 1909), dark inside with white text. Two kills: line A at 1 s, line B at 5 s. Not kills: A taken away at
        // 3 s and shown again a slot lower at 3.5 s (the game reorders the feed when the player dies), a red sign
        // filling part of the feed from 2.5 s, the red tint of a hit over the whole picture 4-4.6 s, A going away at
        // 6 s and B moving up into its place. Counting the colour took the sign, the tint and A shown again for kills
        {
            const auto line = [](int y, const QString& when, const QVector<QPair<int, int>>& text) {
                QString s = QString("drawbox=x=1640:y=%1:w=270:h=31:c=0x181818:t=fill:enable='%2',"
                                    "drawbox=x=1640:y=%1:w=270:h=31:c=0xd8444a:t=1:enable='%2'")
                                .arg(y)
                                .arg(when);
                for (const auto& [x, w] : text)
                    s += QString(",drawbox=x=%1:y=%2:w=%3:h=12:c=white:t=fill:enable='%4'").arg(x).arg(y + 10).arg(w).arg(when);
                return s;
            };
            const QVector<QPair<int, int>> textA{{1700, 30}, {1760, 50}, {1840, 20}}, textB{{1690, 15}, {1730, 60}, {1820, 45}};
            const QString cs2 = Check::makeMedia(
                dir.filePath("cs2_feed.mkv"),
                {"-f", "lavfi", "-i",
                 "color=c=0x707070:s=1920x1080:d=8:r=25," + line(74, "between(t,1,2.99)", textA) + ","
                     + line(108, "between(t,3.5,5.99)", textA) + "," + line(142, "between(t,5,5.99)", textB) + ","
                     + line(108, "gte(t,6)", textB) + ",drawbox=x=1650:y=180:w=120:h=40:c=0xd8444a:t=fill:enable='gte(t,2.5)',"
                     + "drawbox=x=0:y=0:w=iw:h=ih:c=0xd02020@0.35:t=fill:enable='between(t,4,4.6)'",
                 "-c:v", "ffv1", "-pix_fmt", "bgr0"});
            const QJsonObject hc = run("highlights", {{"file", cs2}});
            CHECK_EQ(hc["game"].toString(), QString("cs2"));
            QVector<double> kills;
            for (const QJsonValue& c : hc["candidates"].toArray())
                for (const QJsonValue& k : c["kill_s"].toArray()) kills << k.toDouble();
            std::sort(kills.begin(), kills.end());
            if (CHECK_EQ(kills.size(), 2)) {
                CHECK(std::abs(kills[0] - 1.0) < 0.15);
                CHECK(std::abs(kills[1] - 5.0) < 0.15);
            }
            // A new line in the place of one that just went (the top slot, 0.5 s later; review 5.11.: a real kill at
            // 28.8 s in 10-21_20-17-49 was taken for the old line, hidden for a moment): another text, a kill
            const QString slot = Check::makeMedia(
                dir.filePath("cs2_sameslot.mkv"),
                {"-f", "lavfi", "-i",
                 "color=c=0x707070:s=1920x1080:d=6:r=25," + line(74, "between(t,1,2.99)", textA) + ","
                     + line(74, "gte(t,3.5)", textB),
                 "-c:v", "ffv1", "-pix_fmt", "bgr0"});
            QVector<double> slotKills;
            for (const QJsonValue& c : run("highlights", {{"file", slot}})["candidates"].toArray())
                for (const QJsonValue& k : c["kill_s"].toArray()) slotKills << k.toDouble();
            std::sort(slotKills.begin(), slotKills.end());
            if (CHECK_EQ(slotKills.size(), 2)) {
                CHECK(std::abs(slotKills[0] - 1.0) < 0.15);
                CHECK(std::abs(slotKills[1] - 3.5) < 0.15);
            }
            // ... and right away (report 9.11.: a new line where an old one just went was taken for the old one,
            // matched by its place only): another text in the same slot in the next frame is a new line
            const QString swap = Check::makeMedia(
                dir.filePath("cs2_swap.mkv"),
                {"-f", "lavfi", "-i",
                 "color=c=0x707070:s=1920x1080:d=6:r=25," + line(74, "between(t,1,2.99)", textA) + ","
                     + line(74, "gte(t,3)", textB),
                 "-c:v", "ffv1", "-pix_fmt", "bgr0"});
            QVector<double> swapKills;
            for (const QJsonValue& c : run("highlights", {{"file", swap}})["candidates"].toArray())
                for (const QJsonValue& k : c["kill_s"].toArray()) swapKills << k.toDouble();
            std::sort(swapKills.begin(), swapKills.end());
            if (CHECK_EQ(swapKills.size(), 2)) {
                CHECK(std::abs(swapKills[0] - 1.0) < 0.15);
                CHECK(std::abs(swapKills[1] - 3.0) < 0.15);
            }
            // Teamkills (review 9.11.: a teamkill counted as a kill): long lines "killer  weapon  victim" with the
            // names in team colours (T yellow, CT blue). A at 1 s: T kills CT, a kill. B at 1.6 s: T kills T, a
            // teamkill inside A's moment (lowers its score). C at 4 s: T kills T again, a teamkill on its own (no moment)
            const auto named = [](int y, const QString& when, const QString& killer, const QString& victim) {
                return QString("drawbox=x=1510:y=%1:w=400:h=31:c=0x181818:t=fill:enable='%2',"
                               "drawbox=x=1510:y=%1:w=400:h=31:c=0xd8444a:t=1:enable='%2',"
                               "drawbox=x=1530:y=%3:w=90:h=12:c=%4:t=fill:enable='%2',"
                               "drawbox=x=1680:y=%3:w=50:h=12:c=white:t=fill:enable='%2',"
                               "drawbox=x=1790:y=%3:w=100:h=12:c=%5:t=fill:enable='%2'")
                    .arg(y)
                    .arg(when)
                    .arg(y + 10)
                    .arg(killer, victim);
            };
            const QString t = "0xe8c060", ct = "0x70a0e8";
            const QString team = Check::makeMedia(
                dir.filePath("cs2_teamkill.mkv"),
                {"-f", "lavfi", "-i",
                 "color=c=0x707070:s=1920x1080:d=6:r=25," + named(74, "gte(t,1)", t, ct) + ","
                     + named(108, "gte(t,1.6)", t, t) + "," + named(142, "gte(t,4)", t, t),
                 "-c:v", "ffv1", "-pix_fmt", "bgr0"});
            const QJsonObject ht = run("highlights", {{"file", team}});
            if (CHECK_EQ(ht["candidates"].toArray().size(), 1)) {
                const QJsonObject c = ht["candidates"][0].toObject();
                CHECK_EQ(c["kills"].toInt(), 1);
                CHECK(std::abs(c["kill_s"][0].toDouble() - 1.0) < 0.15);
                CHECK_EQ(c["teamkills"].toInt(), 1);
                CHECK(std::abs(c["teamkill_s"][0].toDouble() - 1.6) < 0.15);
                CHECK(std::abs(c["score"].toDouble() - 5.0) < 0.01); // 10 for the kill, -5 for the teamkill
                CHECK(c["reasons"].toArray().contains(QJsonValue("Teamkill (not counted)")));
            }
            if (CHECK_EQ(ht["teamkills"].toArray().size(), 2)) {
                CHECK(std::abs(ht["teamkills"][0].toDouble() - 1.6) < 0.15);
                CHECK(std::abs(ht["teamkills"][1].toDouble() - 4.0) < 0.15);
            }
            CHECK(ht["teamkills_note"].isString());
            // Deathmatch: the player comes back in the other team's colours, every line is a kill (T kills T, then CT
            // kills CT)
            const QString dm = Check::makeMedia(
                dir.filePath("cs2_deathmatch.mkv"),
                {"-f", "lavfi", "-i",
                 "color=c=0x707070:s=1920x1080:d=5:r=25," + named(74, "gte(t,1)", t, t) + ","
                     + named(108, "gte(t,2.5)", ct, ct),
                 "-c:v", "ffv1", "-pix_fmt", "bgr0"});
            const QJsonObject hd = run("highlights", {{"file", dm}});
            int dmKills = 0;
            for (const QJsonValue& c : hd["candidates"].toArray()) dmKills += c["kills"].toInt();
            CHECK_EQ(dmKills, 2);
            CHECK(!hd.contains("teamkills"));
            // Assists (report 9.11.: "X + Onkel Theo -> Y" counted as the player's kill): the player's lines are
            // their kills and their assists, "killer + assister  weapon  victim" with a white "+". The player's name
            // (P: six thin bars) is the first one of their kills; a teammate (M: one stripe). A at 1 s: "P  weapon
            // V", a kill. B at 2.5 s: "P + M  weapon  V", a kill with an assist. C at 4 s: "M + P  weapon  V": M
            // killed, the player only assisted, no kill
            {
                const auto box = [](int x, int y, int w, int h, const QString& c, const QString& when) {
                    return QString(",drawbox=x=%1:y=%2:w=%3:h=%4:c=%5:t=fill:enable='%6'")
                        .arg(x).arg(y).arg(w).arg(h).arg(c, when);
                };
                const auto player = [&](int x, int y, const QString& when) {
                    QString s;
                    for (int k = 0; k < 6; ++k) s += box(x + 10 * k, y, 6, 12, t, when);
                    return s;
                };
                const auto mate = [&](int x, int y, const QString& when) { return box(x, y + 4, 60, 4, t, when); };
                const auto plus = [&](int x, int y, const QString& when) {
                    return box(x, y + 5, 8, 2, "white", when) + box(x + 3, y + 2, 2, 8, "white", when);
                };
                // A filled round icon after the name (a grenade): no "+"
                const auto disc = [&](int x, int y, const QString& when) {
                    return box(x + 3, y + 2, 2, 1, "white", when) + box(x + 2, y + 3, 4, 1, "white", when)
                           + box(x, y + 4, 8, 4, "white", when) + box(x + 2, y + 8, 4, 1, "white", when)
                           + box(x + 3, y + 9, 2, 1, "white", when);
                };
                const auto assistLine = [&](int y, const QString& when, int kind, int victimW = 100) {
                    const int ty = y + 10;
                    QString s = QString(",drawbox=x=1510:y=%1:w=400:h=31:c=0x181818:t=fill:enable='%2',"
                                        "drawbox=x=1510:y=%1:w=400:h=31:c=0xd8444a:t=1:enable='%2'")
                                    .arg(y)
                                    .arg(when);
                    if (kind == 0) s += player(1530, ty, when);
                    if (kind == 1) s += player(1530, ty, when) + plus(1598, ty, when) + mate(1612, ty, when);
                    if (kind == 2) s += mate(1530, ty, when) + plus(1598, ty, when) + player(1612, ty, when);
                    if (kind == 3) s += player(1530, ty, when) + disc(1598, ty, when);
                    return s + box(1700, ty, 50, 12, "white", when) + box(1790, ty, victimW, 12, ct, when);
                };
                const QString assists = Check::makeMedia(
                    dir.filePath("cs2_assist.mkv"),
                    {"-f", "lavfi", "-i",
                     "color=c=0x707070:s=1920x1080:d=6:r=25" + assistLine(74, "gte(t,1)", 0)
                         + assistLine(108, "gte(t,2.5)", 1) + assistLine(142, "gte(t,4)", 2),
                     "-c:v", "ffv1", "-pix_fmt", "bgr0"});
                const QJsonObject ha = run("highlights", {{"file", assists}});
                QVector<double> assistKills;
                for (const QJsonValue& c : ha["candidates"].toArray())
                    for (const QJsonValue& k : c["kill_s"].toArray()) assistKills << k.toDouble();
                std::sort(assistKills.begin(), assistKills.end());
                if (CHECK_EQ(assistKills.size(), 2)) {
                    CHECK(std::abs(assistKills[0] - 1.0) < 0.15);
                    CHECK(std::abs(assistKills[1] - 2.5) < 0.15);
                }
                if (CHECK_EQ(ha["assists"].toArray().size(), 1)) CHECK(std::abs(ha["assists"][0].toDouble() - 4.0) < 0.15);
                CHECK(ha["assists_note"].isString());
                const auto killsAndAssists = [&](const QString& name, const QString& lines) {
                    const QJsonObject h = run("highlights", {{"file", Check::makeMedia(dir.filePath(name),
                                                              {"-f", "lavfi", "-i", "color=c=0x707070:s=1920x1080:d=6:r=25" + lines,
                                                               "-c:v", "ffv1", "-pix_fmt", "bgr0"})}});
                    QVector<double> k;
                    for (const QJsonValue& c : h["candidates"].toArray())
                        for (const QJsonValue& x : c["kill_s"].toArray()) k << x.toDouble();
                    std::sort(k.begin(), k.end());
                    QVector<double> as;
                    for (const QJsonValue& x : h["assists"].toArray()) as << x.toDouble();
                    return std::make_pair(k, as);
                };
                // More assists than kills (review 11.11.): "M + P" twice and one "P + M" kill. The first name most
                // lines share is M's, but only the player can be first in a line without "+": with none of those
                // nothing tells the names apart, all three count (never the player's kill taken for an assist)
                {
                    const auto [k, as] = killsAndAssists("cs2_more_assists.mkv",
                                                         assistLine(74, "gte(t,1)", 2, 100) + assistLine(108, "gte(t,2.5)", 2, 80)
                                                             + assistLine(142, "gte(t,4)", 1, 90));
                    if (CHECK_EQ(k.size(), 3)) CHECK(std::abs(k[2] - 4.0) < 0.15);
                    CHECK(as.isEmpty());
                }
                // A round icon after the name (a grenade kill) is no "+": the player's two grenade kills tell their
                // name, the "M + P" line is an assist
                {
                    const auto [k, as] = killsAndAssists("cs2_grenade.mkv",
                                                         assistLine(74, "gte(t,1)", 3, 100) + assistLine(108, "gte(t,2.5)", 3, 80)
                                                             + assistLine(142, "gte(t,4)", 2, 90));
                    if (CHECK_EQ(k.size(), 2)) {
                        CHECK(std::abs(k[0] - 1.0) < 0.15);
                        CHECK(std::abs(k[1] - 2.5) < 0.15);
                    }
                    if (CHECK_EQ(as.size(), 1)) CHECK(std::abs(as[0] - 4.0) < 0.15);
                }
            }
        }
        // Without sound: the frame the line began to show
        if (const QJsonObject c = hl["candidates"][0].toObject(); CHECK(c["hit_s"].isArray())) {
            CHECK_EQ(c["hit_by"][0].toString(), QString("feed"));
            CHECK(c["hit_s"][0].toDouble() <= c["kill_s"][0].toDouble());
            CHECK(std::abs(c["hit_s"][0].toDouble() - 3.0) < 0.15);
        }
        const QJsonObject hs = run("highlights", {{"files", QJsonArray{clip, clip}}, {"top", 3}});
        CHECK_EQ(hs["files"][0]["candidates"].toArray().size(), 2);
        CHECK_EQ(hs["best"].toArray().size(), 3);
        CHECK(hs["best"][0]["file"].isString());
        CHECK_EQ(errorOf("highlights", {{"file", marks}}), QString("NO_AUDIO")); // neither sound nor a kill feed
        // Timeline exchange (0.10): export as FCP7 XML, import into a new project = the same clips
        const QJsonObject ex = run("export_timeline", {{"project", proj}, {"out", dir.filePath("cut.xml")}});
        CHECK(QFileInfo::exists(dir.filePath("cut.xml")));
        CHECK_EQ(errorOf("export_timeline", {{"project", proj}, {"out", dir.filePath("cut.xml")}}), QString("EXISTS"));
        run("new", {{"project", dir.filePath("imp.schneidi")}, {"overwrite", true}});
        const QJsonObject im = run("import", {{"project", dir.filePath("imp.schneidi")}, {"timeline_file", dir.filePath("cut.xml")}});
        CHECK(ex["clips"].toInt() > 0);
        CHECK_EQ(im["timeline"]["clips"].toInt(), ex["clips"].toInt());
        CHECK_EQ(errorOf("import", {{"project", dir.filePath("imp.schneidi")}, {"timeline_file", clip}}), QString("BAD_ARGUMENT"));

        // Ducking of the music under A1, fades of video + linked sound
        r = ed("[{\"op\":\"duck\",\"track\":\"A2\",\"under\":\"A1\",\"amount_db\":-10},{\"op\":\"fade\",\"clips\":[3],\"out\":\"1s\"}]");
        const QJsonArray mkeys = std::as_const(r)["timeline"]["tracks"][3]["clips"][0]["keyframes"]["volume"].toArray();
        CHECK(mkeys.size() >= 4);
        bool low = false;
        for (const QJsonValue& k : mkeys) low = low || std::abs(k["value"].toDouble() + 10) < 0.01;
        CHECK(low);
        CHECK_EQ(std::as_const(r)["timeline"]["tracks"][0]["clips"][1]["fade_out"].toInt(), 25);
        CHECK_EQ(std::as_const(r)["timeline"]["tracks"][2]["clips"][1]["fade_out"].toInt(), 25);

        // Master to a loudness target (no limiter: one measurement, exact)
        r = ed("[{\"op\":\"mixer\",\"track\":\"A2\",\"mute\":true},{\"op\":\"mixer\",\"track\":\"master\",\"target_lufs\":-20}]");
        const QJsonObject l = run("loudness", {{"source", proj}})["loudness"].toObject();
        CHECK(std::abs(l["integrated_lufs"].toDouble() + 20) < 0.5);
    }
    // A still takes the length asked for (AI run 2026-10-28: out 20.6s gave the 5 s still length), as when trimmed
    // in the app; a still with no length keeps the default
    {
        const QString still = Check::makeMedia(dir.filePath("bg.png"), {"-f", "lavfi", "-i", "color=c=blue:s=64x36", "-frames:v", "1"});
        const QString proj = dir.filePath("still.schneidi");
        run("new", {{"project", proj}, {"fps", 25}, {"width", 320}, {"height", 180}, {"overwrite", true}});
        const auto clipsOf = [&](const QJsonObject& r) { return r["timeline"]["tracks"][0]["clips"].toArray(); };
        QJsonObject r = run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"place","media":"%1","at":0,"out":"20.6s","track":"V1"},
                                                                          {"op":"append","media":"%1","duration":"8s"},
                                                                          {"op":"append","media":"%1"}])").arg(still)}, {"full", true}});
        const QJsonArray clips = clipsOf(r);
        if (CHECK_EQ(clips.size(), 3)) {
            CHECK_EQ(clips[0]["end"].toInt() - clips[0]["start"].toInt(), 515);
            CHECK_EQ(clips[1]["end"].toInt() - clips[1]["start"].toInt(), 200);
            const int stillLength = run("probe", {{"file", still}, {"project", proj}})["frames"].toInt();
            CHECK(stillLength > 0);
            CHECK_EQ(clips[2]["end"].toInt() - clips[2]["start"].toInt(), stillLength);
        }
    }
    // A still with 2 billion frames of position and length: the sums overflowed int (in + duration, at + length). Refused
    // beyond 2^30, the most a project file keeps (a longer clip came back cut on loading); the project stays as it was
    {
        const QString still = dir.filePath("bg.png");
        const QString proj = dir.filePath("still.schneidi");
        const QByteArray before = [&] { QFile f(proj); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
        CHECK(!before.isEmpty());
        for (const QString& ops : {QString(R"([{"op":"place","media":"%1","at":2000000000,"duration":2000000000,"track":"V1"}])"),
                                   QString(R"([{"op":"place","media":"%1","at":0,"in":2000000000,"duration":2000000000,"track":"V1"}])"),
                                   QString(R"([{"op":"place","media":"%1","at":2000000000,"duration":10,"track":"V1"}])"),
                                   QString(R"([{"op":"append","media":"%1","duration":2000000000}])"),
                                   QString(R"([{"op":"keep","media":"%1","at":1073741800,"ranges":[[0,10],[0,100]]}])"),
                                   // longer than 2^29 frames (a project file keeps no longer clip)
                                   QString(R"([{"op":"place","media":"%1","at":0,"duration":536870913,"track":"V3"}])"),
                                   // a still's in lies inside its few frames: in 600 million with 24 frames is a
                                   // clip of 600 million frames
                                   QString(R"([{"op":"place","media":"%1","at":0,"in":600000000,"duration":24,"track":"V3"}])")}) {
            CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", ops.arg(still)}}), QString("BAD_ARGUMENT"));
            QFile f(proj);
            CHECK(f.open(QIODevice::ReadOnly) && f.readAll() == before);
        }
        // Up to the limit it works and loads back the same
        const QJsonObject r = run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"place","media":"%1","at":1073741800,"duration":24,"track":"V2"}])").arg(still)}});
        const QJsonArray placed = r["timeline"]["tracks"][1]["clips"].toArray();
        if (CHECK_EQ(placed.size(), qsizetype(1))) {
            CHECK_EQ(placed[0]["start"].toInt(), 1073741800);
            CHECK_EQ(placed[0]["end"].toInt(), 1073741824);
            CHECK_EQ(run("info", {{"project", proj}})["timeline"]["tracks"][1]["clips"][0]["end"].toInt(), 1073741824);
        }
        run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"place","media":"%1","at":0,"duration":536870912,"track":"V3"}])").arg(still)}});
        CHECK_EQ(run("info", {{"project", proj}})["timeline"]["tracks"][2]["clips"][0]["end"].toInt(), 536870912);
        // The other ops that place or move by a time keep the same limit (a title at 1.5 billion came back at 2^30)
        {
            const int last = run("info", {{"project", proj}})["timeline"]["tracks"][1]["clips"][0]["id"].toInt();
            const QByteArray kept = [&] { QFile f(proj); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
            for (const char* op : {R"({"op":"title","text":"x","at":1500000000,"duration":10})",
                                   R"({"op":"title","text":"x","at":0,"duration":1500000000})",
                                   R"({"op":"subtitle","text":"x","at":2000000000})",
                                   R"({"op":"shape","kind":"star","at":1073741820,"duration":10})",
                                   R"({"op":"move","clips":[%1],"by":1})", R"({"op":"move","clips":[%1],"to":2000000000})",
                                   R"({"op":"copy","clips":[%1],"at":1073741810})"}) {
                const QString msg = messageOf("edit", {{"project", proj}, {"ops", QString("[%1]").arg(QString(op).arg(last))}});
                Check::report(msg.startsWith("BAD_ARGUMENT") && msg.contains("beyond the limit"), qPrintable(msg), __FILE__, __LINE__);
                QFile f(proj);
                CHECK(f.open(QIODevice::ReadOnly) && f.readAll() == kept);
            }
        }
    }
    // Subtitles only (format srt/vtt): the same checks as a video render - the extension must fit, and no subtitle
    // file may replace a source file of the project (it wrote SRT text over the clip with overwrite)
    {
        const QString clip = Check::makeMedia(dir.filePath("subsrc.mp4"), {"-f", "lavfi", "-i", "testsrc2=s=64x36:r=25:d=1",
                                                                           "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        const QString proj = dir.filePath("subs.schneidi");
        run("new", {{"project", proj}, {"fps", 25}, {"width", 320}, {"height", 180}, {"overwrite", true}});
        run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"append","media":"%1"},
            {"op":"subtitle","text":"Hi","at":0,"duration":10}])").arg(clip)}});
        const qint64 size = QFileInfo(clip).size();
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", clip}, {"format", "srt"}, {"overwrite", true}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", clip}, {"format", "vtt"}, {"overwrite", true}}),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(QFileInfo(clip).size(), size); // the clip is untouched
        // The extension must fit the format: SRT text in "x.mp4", WebVTT in "x.srt" are refused
        CHECK(messageOf("render", {{"project", proj}, {"out", dir.filePath("subx.mp4")}, {"format", "srt"}}).contains(".srt"));
        CHECK(!QFileInfo::exists(dir.filePath("subx.mp4")));
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("subx.srt")}, {"format", "vtt"}}),
                 QString("BAD_ARGUMENT"));
        CHECK(!QFileInfo::exists(dir.filePath("subx.srt")));
        // Fitting names still work (upper case too), a missing extension is added
        CHECK_EQ(run("render", {{"project", proj}, {"out", dir.filePath("subok.VTT")}, {"format", "vtt"}})["cues"].toInt(), 1);
        CHECK(run("render", {{"project", proj}, {"out", dir.filePath("subok2")}, {"format", "srt"}})["out"].toString()
                  .endsWith("subok2.srt"));
        // A range counts what it wrote; without a subtitle in it nothing is written
        CHECK_EQ(errorOf("render", {{"project", proj}, {"out", dir.filePath("none.srt")}, {"format", "srt"}, {"from", 12}, {"to", 20}}),
                 QString("EMPTY"));
        CHECK(!QFileInfo::exists(dir.filePath("none.srt")));
        const QString two = dir.filePath("part.schneidi"); // (a copy: the checks below count this project's cues)
        QFile::copy(proj, two);
        run("edit", {{"project", two}, {"ops", R"([{"op":"subtitle","text":"Later","at":15,"duration":5}])"}});
        CHECK_EQ(run("render", {{"project", two}, {"out", dir.filePath("part.srt")}, {"format", "srt"}, {"from", 12}, {"to", 20}})["cues"].toInt(), 1);
        // Round trip: schneidi's own WebVTT read back by op subtitles (the WEBVTT header took the first cue's place,
        // and &amp;/&lt; stayed escaped)
        run("edit", {{"project", proj}, {"ops", R"([{"op":"subtitles","name":"two","cues":[{"from":12,"to":18,"text":"A & <b> --> c"},
            {"from":19,"to":24,"text":"Zwei"}]}])"}});
        const QString vtt = dir.filePath("round.vtt");
        CHECK(run("render", {{"project", proj}, {"out", vtt}, {"format", "vtt"}})["cues"].toInt() >= 1);
        const QJsonObject back = run("edit", {{"project", proj}, {"ops", QString(R"([{"op":"subtitles","srt":"%1"}])").arg(vtt)}});
        CHECK(!back.contains("notes"));
        const QJsonArray subs = run("info", {{"project", proj}})["timeline"]["subtitles"].toArray();
        if (CHECK_EQ(subs.size(), qsizetype(3))) {
            const QJsonArray rc = subs[2]["cues"].toArray();
            // the file holds one of the two tracks (the main one): read back with the same cues
            bool same = false;
            for (int t = 0; t < 2 && !same; ++t) {
                const QJsonArray want = subs[t]["cues"].toArray();
                same = !rc.isEmpty() && rc.size() == want.size();
                for (int i = 0; same && i < rc.size(); ++i)
                    same = rc[i]["text"] == want[i]["text"] && rc[i]["start"] == want[i]["start"] && rc[i]["end"] == want[i]["end"];
            }
            CHECK(same);
        }
        // A broken SRT entry is reported, not silently dropped
        const QString bad = dir.filePath("bad.srt");
        {
            QFile f(bad);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("1\n00:00:00,000 --> 00:00:01,000\nok\n\n2\n00:00:xx --> 00:00:02,000\nbroken\n");
        }
        const QJsonObject withBad = run("edit", {{"project", proj}, {"dry_run", true}, {"ops", QString(R"([{"op":"subtitles","srt":"%1"}])").arg(bad)}});
        CHECK(withBad["notes"][0].toString().contains("1 broken entry"));
    }
    // Frame rates: standard ones and 48/100/120 as given; any other refused with the list (12 became 23.976 and 90
    // became 60 in silence)
    {
        const QString proj = dir.filePath("rates.schneidi");
        for (const double fps : {120.0, 100.0, 48.0, 29.97, 23.976, 59.94}) {
            const QJsonObject r = run("new", {{"project", proj}, {"fps", fps}, {"overwrite", true}});
            CHECK(std::abs(run("info", {{"project", proj}})["format"]["fps"].toDouble() - fps) < 0.01);
            (void)r;
        }
        for (const double fps : {12.0, 90.0, 47.0, 119.0}) {
            const QString msg = messageOf("new", {{"project", proj}, {"fps", fps}, {"overwrite", true}});
            Check::report(msg.contains("48, 50") && msg.contains("120"), qPrintable(msg), __FILE__, __LINE__);
        }
        run("new", {{"project", proj}, {"fps", 25}, {"overwrite", true}});
        run("edit", {{"project", proj}, {"ops", R"([{"op":"format","fps":100}])"}});
        CHECK_EQ(run("info", {{"project", proj}})["format"]["fps"].toDouble(), 100.0);
        CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", R"([{"op":"format","fps":90}])"}}), QString("BAD_ARGUMENT"));
        CHECK_EQ(run("info", {{"project", proj}})["format"]["fps"].toDouble(), 100.0);
        // Template and export rates: 48 stays 48 (was 50), a template's own rate stays itself
        CHECK(Cli::detail::templateFrameRate(48) == (FrameRate{48, 1}));
        CHECK(std::abs(Cli::detail::templateFrameRate(119.88).fps() - 119.88) < 0.001);
        CHECK(Cli::detail::exportFrameRate(12) == (FrameRate{12, 1}));
        CHECK(Cli::detail::exportFrameRate(120) == (FrameRate{120, 1}));
        CHECK(Cli::detail::exportFrameRate(59.94) == (FrameRate{60000, 1001}));
    }
    // An imported timeline's exact frame rate (119.88 from Premiere/FCP7, 12, 47.952) into an empty project: kept like
    // the app does (the format op refused it, so the import failed)
    {
        const QString proj = dir.filePath("hfr-import.schneidi");
        const auto importRate = [&](int timebase, bool ntsc) {
            const QString xml = dir.filePath(QString("hfr-%1-%2.xml").arg(timebase).arg(ntsc));
            QFile f(xml);
            if (!f.open(QIODevice::WriteOnly)) return QString("cannot write");
            f.write(QString("<xmeml version=\"4\"><sequence><name>hfr</name><rate><timebase>%1</timebase><ntsc>%2</ntsc>"
                            "</rate><media><video><format><samplecharacteristics><width>1280</width><height>720</height>"
                            "</samplecharacteristics></format></video></media></sequence></xmeml>")
                        .arg(timebase)
                        .arg(ntsc ? "TRUE" : "FALSE")
                        .toUtf8());
            f.close();
            run("new", {{"project", proj}, {"overwrite", true}});
            run("import", {{"project", proj}, {"timeline_file", xml}});
            const QJsonObject fmt = run("info", {{"project", proj}})["format"].toObject();
            return fmt["fps_label"].toString() + " " + QString::number(fmt["width"].toInt());
        };
        CHECK_EQ(importRate(120, true), QString("120000/1001 1280"));
        CHECK_EQ(importRate(12, false), QString("12/1 1280"));
        CHECK_EQ(importRate(48, true), QString("48000/1001 1280"));
        CHECK_EQ(importRate(90, false), QString("90/1 1280"));
        // `_rate` is no user key of its own: fps stays the checked one, both together are refused
        CHECK_EQ(errorOf("edit", {{"project", proj}, {"ops", R"([{"op":"format","fps":25,"_rate":{"num":12,"den":1}}])"}}),
                 QString("BAD_ARGUMENT"));
        // An EDL's frame rate as given (13 snapped to 12 or 23.976 in silence)
        const QString edl = dir.filePath("rate.edl");
        {
            QFile f(edl);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("TITLE: r\n\n001  AX       V     C        00:00:00:00 00:00:01:00 01:00:00:00 01:00:01:00\n");
        }
        CHECK(messageOf("import", {{"project", proj}, {"timeline_file", edl}, {"fps", 13}}).contains("120"));
    }
    // render --fps: 48/100/120 of a high frame rate project too (nearestExportRate stopped at 60: 120 rendered 60 and
    // 48 rendered 50), other rates refused; a platform preset (up to 60 fps) halves 120
    {
        const QString proj = dir.filePath("hfr-render.schneidi");
        const auto rateOf = [](const QString& file) {
            const ClipFormat cf = detectClipFormat(file);
            return QString("%1/%2").arg(cf.rate.num).arg(cf.rate.den);
        };
        for (const int fps : {120, 100}) {
            run("new", {{"project", proj}, {"fps", fps}, {"overwrite", true}});
            run("edit", {{"project", proj}, {"ops", R"([{"op":"title","text":"Hi","at":0,"duration":"1s"}])"}});
            const QString own = dir.filePath(QString("hfr-%1.mp4").arg(fps));
            run("render", {{"project", proj}, {"out", own}, {"height", 180}, {"to", "0.5s"}, {"overwrite", true}});
            CHECK_EQ(rateOf(own), QString("%1/1").arg(fps));
        }
        // the 100 fps project: --fps 100 and 48 as asked
        for (const int fps : {100, 48}) {
            const QString out = dir.filePath(QString("hfr-as-%1.mp4").arg(fps));
            run("render", {{"project", proj}, {"out", out}, {"height", 180}, {"to", "0.5s"}, {"fps", fps}, {"overwrite", true}});
            CHECK_EQ(rateOf(out), QString("%1/1").arg(fps));
        }
        run("new", {{"project", proj}, {"fps", 120}, {"overwrite", true}});
        run("edit", {{"project", proj}, {"ops", R"([{"op":"title","text":"Hi","at":0,"duration":"1s"}])"}});
        const QString as120 = dir.filePath("hfr-as-120.mp4");
        run("render", {{"project", proj}, {"out", as120}, {"height", 180}, {"to", "0.5s"}, {"fps", "120"}, {"overwrite", true}});
        CHECK_EQ(rateOf(as120), QString("120/1"));
        const QString tiktok = dir.filePath("hfr-tiktok.mp4");
        run("render", {{"project", proj}, {"out", tiktok}, {"preset", "tiktok"}, {"to", "0.3s"}, {"overwrite", true}});
        CHECK_EQ(rateOf(tiktok), QString("60/1"));
        const QString msg = messageOf("render", {{"project", proj}, {"out", dir.filePath("hfr-13.mp4")}, {"fps", 13}});
        Check::report(msg.contains("13") && msg.contains("120") && msg.contains("12,"), qPrintable(msg), __FILE__, __LINE__);
        // EDL has two frame digits: refused at 120 fps with the reason, FCP7 XML is written
        const QString edlMsg = messageOf("export_timeline", {{"project", proj}, {"out", dir.filePath("hfr.edl")}});
        Check::report(edlMsg.contains("99"), qPrintable(edlMsg), __FILE__, __LINE__);
        CHECK(!QFileInfo::exists(dir.filePath("hfr.edl")));
        run("export_timeline", {{"project", proj}, {"out", dir.filePath("hfr.xml")}});
        CHECK(QFileInfo::exists(dir.filePath("hfr.xml")));
    }
    // remove_track: names are those of the timeline when the op runs; several in one op are named before any goes;
    // the error names the tracks there are (AI run 2026-10-28 removed A1-A3, then "A5" failed without saying why)
    {
        const QString proj = dir.filePath("tracks.schneidi");
        run("new", {{"project", proj}, {"overwrite", true}});
        const auto ed = [&](const QString& ops) { return run("edit", {{"project", proj}, {"ops", ops}}); };
        ed(R"([{"op":"add_track","kind":"audio"},{"op":"add_track","kind":"audio"},{"op":"add_track","kind":"audio"},
               {"op":"add_track","kind":"audio"},{"op":"add_track","kind":"audio"}])");
        const auto audioTracks = [&] {
            int n = 0;
            for (const QJsonValue& t : run("info", {{"project", proj}})["timeline"]["tracks"].toArray())
                n += t["track"].toString().startsWith('A');
            return n;
        };
        const int before = audioTracks();
        CHECK(before >= 6);
        const QString msg = messageOf("edit", {{"project", proj}, {"ops", QString(R"([{"op":"remove_track","track":"A1"},{"op":"remove_track","track":"A%1"}])").arg(before)}});
        CHECK(msg.contains(QString("there is no A%1").arg(before)));
        CHECK(msg.contains(QString("Audio tracks now: A1, A2")));
        CHECK(msg.contains("tracks:["));
        ed(QString(R"([{"op":"remove_track","tracks":["A1","A2","A%1"]}])").arg(before));
        CHECK_EQ(audioTracks(), before - 3);
        CHECK(messageOf("edit", {{"project", proj}, {"ops", R"([{"op":"remove_track","tracks":["V1","V2"]}])"}})
                  .contains("a timeline keeps at least one video track"));
        // Subtitle tracks in the list too (review 25.11.: "ST1" in tracks:[…] was "no track 'ST1'")
        ed(R"([{"op":"add_subtitle_track","name":"DE"},{"op":"add_subtitle_track","name":"FR"}])");
        const auto subtitleTracks = [&] { return int(run("info", {{"project", proj}})["timeline"]["subtitles"].toArray().size()); };
        const int subs = subtitleTracks();
        CHECK(subs >= 2);
        ed(R"([{"op":"remove_track","tracks":["ST1","ST2","A1"]}])");
        CHECK_EQ(subtitleTracks(), subs - 2);
        CHECK_EQ(audioTracks(), before - 4);
    }
    // A project loaded from its file keeps no undo history: every op kept a snapshot of the whole timeline, so an
    // edit with a thousand appends took over a gigabyte and 3000 ran out of memory
    {
        Cli::detail::Session s(g_path, Cli::detail::Session::Access::Read);
        for (int i = 1; i <= 50; ++i) s.editor.toggleMarker(100000 + i);
        CHECK_EQ(s.project.timeline().markers.count(100050), qsizetype(1));
        CHECK(s.project.undoStack()->count() <= 1);
    }
    // Review 25.11. (x-toolhelp): what the help tells an agent is what the tools do
    {
        // silence on a project: timeline frames - delete_range, not keep (keep places source ranges of a file)
        const QString text = QJsonDocument(run("help", {{"command", "silence"}})).toJson();
        CHECK(text.contains("'silence' fits 'delete_range'"));
        CHECK(!text.contains("for a project they are timeline frames and 'sound' fits the 'keep'"));
        // Its defaults are not those of op cut_pauses: both say so
        CHECK(text.contains("default 0.1s; op cut_pauses: 0.15s") && text.contains("default 0.5s; op cut_pauses: 0.6s"));
        CHECK(QString(QJsonDocument(run("help", {{"op", "cut_pauses"}})).toJson()).contains("`silence`: 0.5s and 0.1s"));
    }
    // review_hits false from the command line (--review_hits false) is the switch, not invalid JSON
    {
        const Cli::Command* render = Cli::find("render");
        const QJsonObject n = Cli::normalize(*render, {{"project", g_path}, {"out", "x.mp4"}, {"review_hits", "false"}});
        CHECK(n["review_hits"].isBool() && !n["review_hits"].toBool());
    }
    // A clip made earlier in the same call: its id is the one a dry run of the same ops lists (editRules says so)
    {
        const QString pj = QFileInfo(g_path).absolutePath() + "/ids.schneidi";
        run("new", {{"project", pj}, {"fps", 25}, {"overwrite", true}});
        const QJsonObject first{{"op", "title"}, {"text", "one"}, {"at", 0}, {"duration", "2s"}};
        const QJsonObject dry = run("edit", {{"project", pj}, {"ops", QJsonArray{first}}, {"dry_run", true}});
        const int id = dry["changes"]["added"][0]["id"].toInt();
        CHECK(id > 0);
        const QJsonObject r = run("edit", {{"project", pj},
                                           {"ops", QJsonArray{first, QJsonObject{{"op", "move"}, {"clips", QJsonArray{id}}, {"to", "3s"}}}}});
        CHECK_EQ(r["changes"]["added"][0]["id"].toInt(), id);
        CHECK_EQ(r["changes"]["added"][0]["start"].toInt(), 75);
        CHECK(Cli::detail::editRules().contains("a dry_run of the same ops lists"));
    }
    // A plan names its steps by n (from 1) in notes and errors, as plan.steps and run do (were 0-based op indexes)
    {
        const QString pp = dir.filePath("plan-n.schneidi");
        run("new", {{"project", pp}, {"overwrite", true}});
        const QJsonObject plan = run("edit", {{"project", pp}, {"plan", true},
                                              {"ops", R"([{"op":"marker","at":"1s","why":"a"},{"op":"delete_range","from":5000,"to":6000,"why":"b"}])"}});
        const QString notes = QJsonDocument(plan["notes"].toArray()).toJson();
        if (!CHECK(notes.contains("step 2 (delete_range): changed nothing"))) std::printf("       %s\n", qPrintable(notes));
        CHECK_EQ(plan["why"][1]["step"].toInt(), 2);
        CHECK(messageOf("edit", {{"project", pp}, {"plan", true}, {"ops", R"([{"op":"marker","at":"1s"},{"op":"split","at":"x"}])"}})
                  .contains("step 2 (split)"));
        CHECK(messageOf("edit", {{"project", pp}, {"ops", R"([{"op":"marker","at":"1s"},{"op":"split","at":"x"}])"}})
                  .contains("op 1 (split)"));
    }
    // Relative positions {clip, offset} work for track_volume's points/from/to as the help promises; lengths and
    // source times (fade in, in/out) refuse them (they resolved to a timeline place used as a length)
    {
        const QString tone = Check::makeMedia(dir.filePath("rel-tone.wav"), {"-f", "lavfi", "-i", "sine=f=440:d=6"});
        const QString rp = dir.filePath("rel.schneidi");
        run("new", {{"project", rp}, {"overwrite", true}});
        run("edit", {{"project", rp}, {"ops", QString(R"([{"op":"append","media":"%1","track":"A1"}])").arg(tone)}});
        int id = -1;
        for (const QJsonValue& t : run("info", {{"project", rp}})["timeline"]["tracks"].toArray())
            if (t["track"].toString() == "A1" && !t["clips"].toArray().isEmpty()) id = t["clips"][0]["id"].toInt();
        if (CHECK(id >= 0)) {
            const QString ops = QString(R"([{"op":"track_volume","track":"A1","from":{"clip":%1,"offset":"1s"},"to":{"clip":%1,"offset":"3s"},
                                            "points":[{"at":{"clip":%1,"offset":"2s"},"db":-6}]}])").arg(id);
            CHECK_EQ(errorOf("edit", {{"project", rp}, {"ops", ops}}), QString("none"));
            CHECK(messageOf("edit", {{"project", rp}, {"ops", QString(R"([{"op":"fade","clips":[%1],"in":{"clip":%1}}])").arg(id)}})
                      .contains("'in' is a length or source time"));
        }
    }
    return Check::result();
}

// An error no check expected (on Windows: a path that resolves differently) is a failed check, not an abort
int main(int argc, char** argv)
{
    try {
        return runTests(argc, argv);
    } catch (const Cli::Error& e) {
        const QString what = QString("unexpected error %1: %2").arg(e.code, e.message);
        Check::report(false, qPrintable(what), __FILE__, __LINE__);
        return Check::result();
    }
}
