// SPDX-License-Identifier: AGPL-3.0-only
// From recordings to a finished short: the moments it picks (ShortPick), the Shorts/Reels/TikTok render presets
// (ids, frame rate up to 60), `check` with a platform (too_long), the limiter ceiling under the check's -1 dBTP, new
// timelines keeping the master limiter, `extensions` ready_for, and the `short` command end to end on a synthetic
// recording (no network: without whisper it renders without captions and says how to get them)
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/ExportCheck.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/RenderJob.h"
#include "core/ShortPick.h"

#include "check.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <cmath>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw, bool mcp = false)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    ctx.mcp = mcp; // as the AI's tool server calls it
    try {
        return Cli::execute(*cmd, Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("       %s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return {{"error", e.code}};
    }
}

bool near(double a, double b, double eps = 0.05) { return std::abs(a - b) <= eps; }

// The moments `short` picked, as "file from-to; …" (file names only): stored below for each case, so `short` on top
// of `direct` (0.25) is proven to pick what it picked before (closeMoments: to 0.6 s)
QString momentsText(const QJsonObject& r)
{
    QStringList parts;
    for (const QJsonValue& m : r["moments"].toArray())
        parts << QString("%1 %2-%3").arg(QFileInfo(m["file"].toString()).fileName()).arg(m["from_s"].toDouble()).arg(m["to_s"].toDouble());
    return parts.join("; ");
}

// The same moments: same files in the same order, each end at most 0.6 s off. A moment is placed by the loudest frame
// of a steady 0.6 s tone, and which frame that is depends on the AAC encoder's rounding (FFmpeg 7.1 and 9.1 differ by
// up to 0.3 s)
bool closeMoments(const QString& got, const QString& expected)
{
    const QStringList a = got.split("; "), b = expected.split("; ");
    if (a.size() != b.size()) return false;
    for (qsizetype i = 0; i < a.size(); ++i) {
        const qsizetype sa = a[i].lastIndexOf(' '), sb = b[i].lastIndexOf(' ');
        if (sa < 0 || sb < 0 || a[i].left(sa) != b[i].left(sb)) return false;
        const QStringList ra = a[i].mid(sa + 1).split('-'), rb = b[i].mid(sb + 1).split('-');
        if (ra.size() != 2 || rb.size() != 2) return false;
        for (int k = 0; k < 2; ++k)
            if (std::abs(ra[k].toDouble() - rb[k].toDouble()) > 0.6) return false;
    }
    return true;
}

bool sameMoments(const char* name, const QJsonObject& r, const QString& expected)
{
    const QString got = momentsText(r);
    if (closeMoments(got, expected)) return true;
    std::printf("       moments of %s: \"%s\" (expected \"%s\")\n", name, qPrintable(got), qPrintable(expected));
    return false;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("short");
    Check::initEngine();
    QTemporaryDir dir;

    // ---- ShortPick: best first within max, each padded to the minimum, widened to min, the end without candidates
    {
        using ShortPick::Moment;
        ShortPick::Options o; // 15..45 s, moments at least 6 s
        // Three 3 s kills in a 60 s recording: each grows to 6 s (more after than before), together 18 s
        QVector<Moment> c{{0, 10, 13, 5}, {0, 40, 43, 3}, {0, 25, 28, 4}};
        QVector<Moment> p = ShortPick::pick(c, {60}, o);
        if (CHECK_EQ(p.size(), 3)) {
            CHECK(near(p[0].from, 8.65) && near(p[0].to, 14.65)); // 1.35 s before, 1.65 s after
            CHECK(p[0].to - p[0].from >= 5.99 && p[1].from > p[0].to && p[2].from > p[1].to);
        }
        CHECK(ShortPick::total(p) >= 15 && ShortPick::total(p) <= 45);
        // One kill: widened to the minimum length (15 s), around it
        p = ShortPick::pick({{0, 30, 33, 1}}, {60}, o);
        if (CHECK_EQ(p.size(), 1)) CHECK(near(p[0].to - p[0].from, 15) && p[0].from < 30 && p[0].to > 33);
        // Too many: the best ones within 45 s, a weaker short one still fits after a long one did not
        p = ShortPick::pick({{0, 0, 20, 9}, {0, 50, 76, 8}, {0, 150, 153, 6}}, {200}, o);
        CHECK(ShortPick::total(p) <= 45.001);
        CHECK(std::any_of(p.begin(), p.end(), [](const Moment& m) { return m.from <= 0 && m.to >= 20; }));
        CHECK(!std::any_of(p.begin(), p.end(), [](const Moment& m) { return m.from >= 49 && m.to <= 77; }));
        CHECK(std::any_of(p.begin(), p.end(), [](const Moment& m) { return m.from >= 140; }));
        // Close moments of one file join (no 1 s jump); two files keep their order
        p = ShortPick::pick({{1, 5, 8, 2}, {0, 10, 16, 3}, {0, 17, 23, 1}}, {30, 30}, o);
        if (CHECK_EQ(p.size(), 2)) {
            CHECK(p[0].file == 0 && p[1].file == 1);
            CHECK(p[0].from <= 10 && p[0].to >= 23);
        }
        // Nothing found: the end of the recording, 30 s; a short recording: all of it
        p = ShortPick::pick({}, {100}, o);
        if (CHECK_EQ(p.size(), 1)) CHECK(near(p[0].from, 70) && near(p[0].to, 100));
        p = ShortPick::pick({{0, 2, 4, 1}}, {12}, o);
        if (CHECK_EQ(p.size(), 1)) CHECK(near(p[0].from, 0) && near(p[0].to, 12));
        // A kill at the very start: what does not fit before goes after
        p = ShortPick::pick({{0, 0, 3, 1}}, {60}, o);
        if (CHECK_EQ(p.size(), 1)) CHECK(near(p[0].from, 0) && near(p[0].to, 15));
        // Bounded (lo/hi, 25.11.): a kill's moment never grows before its lead-in - padding goes after it, as far as
        // hi allows (6 s after the last hit, or the player's death); the short stays shorter rather than padded
        Moment kill{0, 15.1, 18.6, 27};
        kill.lo = 15.1;
        kill.hi = 19.8; // died at 19.1
        p = ShortPick::pick({kill}, {30}, o);
        if (CHECK_EQ(p.size(), 1)) {
            CHECK(near(p[0].from, 15.1)); // was 9.99: 6.5 s of a wall before the action
            CHECK(near(p[0].to, 19.8));   // was 24.99: the death screen and 5 s of spectating
        }
        kill.hi = 28;
        p = ShortPick::pick({kill}, {30}, o);
        if (CHECK_EQ(p.size(), 1)) CHECK(near(p[0].from, 15.1) && near(p[0].to, 28));
        // Two bounded moments of two clips: each grows only within its own limits, together under min_s
        Moment other{1, 20.5, 25.9, 0.5};
        other.lo = 20.5;
        other.hi = 25.9;
        kill.hi = 19.8;
        p = ShortPick::pick({kill, other}, {30, 30}, o);
        if (CHECK_EQ(p.size(), 2)) CHECK(near(ShortPick::total(p), 4.7 + 5.4));
        // Joined moments keep the earlier lo and the later hi
        Moment a{0, 10, 12, 5}, b{0, 13, 15, 4};
        a.lo = 9.5, a.hi = 13;
        b.lo = 12.5, b.hi = 16;
        const QVector<Moment> j = ShortPick::joined({a, b}, 2);
        if (CHECK_EQ(j.size(), 1)) CHECK(near(j[0].lo, 9.5) && near(j[0].hi, 16));
        // ... but never across a death screen: the earlier one ends (hi) before the later one may begin (its lo, else
        // its from) - joined, the gap between them would show it
        Moment dead{0, 10, 12, 5}, next{0, 13.5, 15, 4};
        dead.hi = 12.3;
        dead.died = true;
        CHECK_EQ(ShortPick::joined({dead, next}, 2).size(), 2);
        next.lo = 13.2;
        CHECK_EQ(ShortPick::joined({dead, next}, 2).size(), 2);
        next.lo = 12.1; // it may begin before the earlier one's end: one stretch of game
        CHECK_EQ(ShortPick::joined({dead, next}, 2).size(), 1);
        // Two kills a little apart, no death between: one clip (each one's hi is only "a little after the last
        // hit", the next one's lo "shortly before its first" - two clips gave a jump cut under 2 s)
        Moment k1{0, 10, 12.5, 5}, k2{0, 13.5, 16, 4};
        k1.hi = 12.5, k2.lo = 13.5;
        const QVector<Moment> kills = ShortPick::joined({k1, k2}, 2);
        if (CHECK_EQ(kills.size(), 1)) CHECK(near(kills[0].hi, k2.hi) && !kills[0].died);
        // The died flag follows the hi of the moment reaching further
        Moment k3 = k2;
        k3.hi = 16, k3.died = true;
        const QVector<Moment> j3 = ShortPick::joined({k1, k3}, 2);
        if (CHECK_EQ(j3.size(), 1)) CHECK(j3[0].died && near(j3[0].hi, 16));
    }

    // ---- Presets for Shorts, Reels, TikTok
    {
        for (const char* key : {"tiktok", "TikTok", "shorts", "youtube-shorts", "YouTube Shorts", "reels",
                                "Instagram Reels"}) {
            const auto p = RenderPresets::find(key);
            if (!CHECK(p.has_value())) {
                std::printf("       no preset for %s\n", key);
                continue;
            }
            CHECK_EQ(p->settings.size, QSize(1080, 1920));
            CHECK_EQ(p->settings.format, QString("h264"));
            CHECK_EQ(p->settings.quality, RenderSettings::kQualityWeb);
            CHECK_EQ(p->settings.maxFps, 60);
            CHECK(!p->hint.isEmpty());
        }
        CHECK_EQ(RenderPresets::find("tiktok")->id, QString("tiktok"));
        CHECK_EQ(RenderPresets::find("shorts")->name, QString("YouTube Shorts"));
        CHECK_EQ(RenderPresets::find("phone")->settings.maxFps, 0); // the plain phone preset keeps any rate
        CHECK(RenderPresets::find("youtube-1080p").has_value() && RenderPresets::find("YouTube 1080p").has_value());
        CHECK(!RenderPresets::find("myspace").has_value());
        // Frame rate up to 60: faster timelines divided by a whole number, slower ones as they are
        RenderSettings s = RenderPresets::find("tiktok")->settings;
        CHECK((s.outputRate({120, 1}) == FrameRate{60, 1}));
        CHECK((s.outputRate({144, 1}) == FrameRate{48, 1}));
        CHECK((s.outputRate({100, 1}) == FrameRate{50, 1}));
        CHECK((s.outputRate({60000, 1001}) == FrameRate{60000, 1001}));
        CHECK((s.outputRate({30, 1}) == FrameRate{30, 1}));
        s.rateNum = 24; // a chosen rate wins
        CHECK((s.outputRate({120, 1}) == FrameRate{24, 1}));
        // Saved with the queue/own presets and back
        const RenderSettings back = RenderSettings::fromJson(RenderPresets::find("reels")->settings.toJson());
        CHECK(back == RenderPresets::find("reels")->settings);
        CHECK_EQ(back.maxFps, 60);
        CHECK(RenderSettings::fromJson(RenderPresets::find("phone")->settings.toJson()).maxFps == 0);
        // Platforms
        CHECK(shortPlatform("TIKTOK") && shortPlatform("TIKTOK")->maxSeconds == 600);
        CHECK(shortPlatform("shorts") && shortPlatform("shorts")->maxSeconds == 180);
        CHECK(shortPlatform("Instagram Reels") && QString(shortPlatform("reels")->id) == "instagram-reels");
        CHECK(!shortPlatform("vine"));
    }

    // ---- check: too long for the platform; the limiter fix sits a little under -1 dBTP
    {
        ProjectFormat f{1080, 1920, {30, 1}};
        ExportCheck::Options o;
        CHECK(ExportCheck::length(0, 30 * 600, f, o).isEmpty()); // no platform: no limit
        o.maxLengthS = 180;
        o.platform = "YouTube Shorts";
        CHECK(ExportCheck::length(0, 30 * 180, f, o).isEmpty());
        const QVector<ExportCheck::Issue> longer = ExportCheck::length(0, 30 * 181, f, o);
        if (CHECK_EQ(longer.size(), 1)) {
            CHECK_EQ(longer[0].check, QString("too_long"));
            CHECK(longer[0].message.contains("YouTube Shorts"));
        }
        const std::vector<float> peaks(300, 0.5f);
        Timeline mix;
        auto fix = ExportCheck::soundFix(ExportCheck::sound(peaks, 0, -14, -0.5, f), -14, mix);
        CHECK(fix.limiter && fix.ceiling == -1.2);
        CHECK_EQ(kDefaultLimiterDb, -1.2);
        // On at -1.0 (an older project) and still over -1 after the encoder: the ceiling goes down a little. The
        // peak is judged as shown (0.1 dB, check 30f1c923): -0.95 reads "-1.0" and is no finding, -0.9 is one
        mix.masterLimiter = true;
        mix.masterLimiterDb = -1.0;
        CHECK(!ExportCheck::soundFix(ExportCheck::sound(peaks, 0, -14, -0.95, f, {}, true), -14, mix).limiter);
        fix = ExportCheck::soundFix(ExportCheck::sound(peaks, 0, -14, -0.9, f, {}, true), -14, mix);
        CHECK(fix.limiter && fix.ceiling == -1.2);
        // On at -1.2 and the peak below -1: nothing to do
        mix.masterLimiterDb = -1.2;
        CHECK(!ExportCheck::soundFix(ExportCheck::sound(peaks, 0, -14, -1.1, f, {}, true), -14, mix).any());
    }

    // ---- New timelines keep the master limiter of the project (a start template's); `extensions` ready_for
    {
        const QString proj = dir.filePath("limiter.schneidi");
        run("new", {{"project", proj}, {"template", "game"}});
        run("edit", {{"project", proj}, {"ops", R"([{"op":"new_timeline","name":"Cut"}])"}});
        run("edit", {{"project", proj}, {"ops", R"([{"op":"new_timeline","name":"Tall","from":"Cut","aspect":"9:16"}])"}});
        for (const char* t : {"Cut", "Tall"}) {
            const QJsonObject master = run("info", {{"project", proj}, {"timeline", QString(t)}, {"summary", true}}).value("timeline").toObject().value("master").toObject();
            if (!CHECK(master["limiter"].toBool())) std::printf("       timeline %s without the limiter\n", t);
            CHECK(near(master["limiter_db"].toDouble(), -1.2, 1e-9));
        }
        const QJsonObject ext = run("extensions", {});
        CHECK(ext["ready_for"].isArray());
        CHECK(!ext["ready_for"].toArray().contains(QJsonValue("transcribe"))); // test paths: nothing installed
        // render / check name the presets and platforms they know
        const Cli::Command* render = Cli::find("render");
        bool presetIds = false;
        for (const Cli::Param& p : render->params)
            if (p.name == "preset") presetIds = p.help.contains("tiktok") && p.help.contains("youtube-shorts");
        CHECK(presetIds);
        CHECK(Cli::find("short") != nullptr);
    }

    // ---- `short` end to end: a 40 s "recording" with two loud moments, its folder named like a game's
    if (!Check::haveFfmpeg()) return Check::result();
    {
        QDir().mkpath(dir.filePath("clips/cs2"));
        const QString clip = Check::makeMedia(
            dir.filePath("clips/cs2/cs2_clip_test.mp4"),
            {"-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=40", "-f", "lavfi", "-i",
             "aevalsrc='0.02*sin(2*PI*220*t)+if(between(t,9,9.6),0.4*sin(2*PI*440*t),0)+if(between(t,29,29.6),0.9*sin(2*PI*440*t),0)':d=40:s=48000",
             "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
        if (!CHECK(!clip.isEmpty())) return Check::result();
        const QString out = dir.filePath("out/short.mp4");
        const QJsonObject r = run("short", {{"files", QJsonArray{clip}}, {"out", out}, {"game", "none"}});
        CHECK(!r.contains("error"));
        CHECK(sameMoments("default", r, "cs2_clip_test.mp4 28.07-35.57; cs2_clip_test.mp4 7.83-15.33"));
        CHECK(QFileInfo::exists(out));
        CHECK_EQ(r["out"].toString(), out);
        // A contact sheet of the video next to it (8 tiles), the answer's next says to look at it (25.11.)
        CHECK_EQ(r["sheet"].toString(), dir.filePath("out/short-sheet.jpg"));
        CHECK(QFileInfo(r["sheet"].toString()).size() > 1000);
        CHECK(r["next"].toString().contains("sheet"));
        // Loud moments start at most 1.5 s before their first peak (9 and 29 s) and grow only after it
        for (const QJsonValue& m : r["moments"].toArray()) {
            const double from = m["from_s"].toDouble();
            if (!CHECK((from >= 7.4 && from <= 9.4) || (from >= 27.4 && from <= 29.4))) std::printf("       from %.2f\n", from);
        }
        const double len = r["length_s"].toDouble();
        if (!CHECK(len >= 14.9 && len <= 45.1)) std::printf("       length %.2f s\n", len);
        CHECK_EQ(r["width"].toInt(), 1080);
        CHECK_EQ(r["height"].toInt(), 1920);
        CHECK_EQ(r["timeline"].toString(), QString("Short"));
        CHECK(r["threads"].toInt() >= 1); // the render's threads (threads_reason when little RAM lowered them)
        // Both loud moments are in it
        const QJsonArray moments = r["moments"].toArray();
        const auto covers = [&](double s) {
            return std::any_of(moments.begin(), moments.end(),
                               [s](const QJsonValue& m) { return m["from_s"].toDouble() <= s && m["to_s"].toDouble() >= s; });
        };
        CHECK(covers(9.3) && covers(29.3));
        // hook:'best' (default): the louder, later moment opens the short and is its hook section
        if (CHECK(!moments.isEmpty())) CHECK(moments[0]["from_s"].toDouble() <= 29.3 && moments[0]["to_s"].toDouble() >= 29.3);
        // No whisper here: no captions, a note with the install command (never installed)
        const QString notes = QJsonDocument(r["notes"].toArray()).toJson();
        CHECK(notes.contains("extensions --install whisper"));
        // The project next to the video holds the cut and the 9:16 short; the master limiter is on (check's fix or
        // the template), its ceiling under -1
        const QString proj = r["project"].toString();
        CHECK_EQ(QFileInfo(proj).absolutePath(), QFileInfo(out).absolutePath());
        const QJsonObject info = run("info", {{"project", proj}, {"timeline", "Short"}, {"summary", true}});
        CHECK_EQ(info["timeline"]["width"].toInt(), 1080);
        CHECK_EQ(info["timeline"]["height"].toInt(), 1920);
        {
            // The hook, then every other moment a section of its own: no time without a section (check story_gap),
            // and no call-to-action section asked for (a montage of moments, no planned story)
            const QJsonArray sections = info["timeline"]["sections"].toArray();
            if (CHECK_EQ(sections.size(), moments.size())) {
                CHECK_EQ(sections[0]["kind"].toString(), QString("hook"));
                CHECK_EQ(sections[0]["from"].toInt(), 0);
                const double hookLen = moments[0]["to_s"].toDouble() - moments[0]["from_s"].toDouble();
                CHECK(std::abs(sections[0]["to_s"].toDouble() - hookLen) < 0.1);
                for (int k = 1; k < sections.size(); ++k) {
                    CHECK_EQ(sections[k]["kind"].toString(), QString("free"));
                    CHECK_EQ(sections[k]["from"].toInt(), sections[k - 1]["to"].toInt());
                    CHECK(sections[k]["name"].toString().startsWith("cs2_clip_test "));
                }
                CHECK(std::abs(sections.last()["to_s"].toDouble() - len) < 0.1);
            }
            for (const QJsonValue& i : r["check"]["issues"].toArray()) {
                CHECK(i["check"].toString() != "story_gap");
                if (i["check"].toString() == "story_no_cta") CHECK(i.toObject().contains("from")); // the guess only
            }
            CHECK(!r.contains("unused")); // its one recording is in it
        }
        // The rendered file passes the platform check's sound part (true peak under -1 dBTP)
        const QJsonObject fileCheck = run("check", {{"source", out}, {"for", "shorts"}});
        bool peakOk = true;
        for (const QJsonValue& i : fileCheck["issues"].toArray())
            peakOk &= i["check"].toString() != "true_peak" && i["check"].toString() != "clipping";
        if (!CHECK(peakOk)) std::printf("       %s\n", QJsonDocument(fileCheck).toJson().constData());
        CHECK(fileCheck["sound"]["true_peak_db"].toDouble() <= -1.0);
        // Again: a new numbered file, the existing one is not replaced; a given out that exists needs overwrite
        const QJsonObject again = run("short", {{"files", QJsonArray{clip}}, {"captions", "off"}, {"max_s", 20}});
        CHECK_EQ(QFileInfo(again["out"].toString()).fileName(), QString("cs2_clip_test-short.mp4"));
        CHECK(again["length_s"].toDouble() <= 20.05);
        // A replay clip (cs2 by its folder, 40 s) without a kill: its end around its loudest moment there, not padded
        // before it (was the last 20 s)
        CHECK(sameMoments("again", again, "cs2_clip_test.mp4 28.07-40"));
        // hook:'chronological': the moments in the order they happened
        const QJsonObject inOrder = run("short", {{"files", QJsonArray{clip}}, {"captions", "off"}, {"game", "none"},
                                                  {"hook", "chronological"}});
        const QJsonArray ordered = inOrder["moments"].toArray();
        CHECK(sameMoments("chronological", inOrder, "cs2_clip_test.mp4 7.83-15.33; cs2_clip_test.mp4 28.07-35.57"));
        if (CHECK(ordered.size() >= 2)) CHECK(ordered[0]["from_s"].toDouble() < ordered[1]["from_s"].toDouble());
        CHECK_EQ(run("short", {{"files", QJsonArray{clip}}, {"hook", "loudest"}})["error"].toString(), QString("BAD_ARGUMENT"));
        // Effect sounds: none by default (sfx:'off', nothing on the cuts by itself); sfx:'mild' puts a soft whoosh on the
        // hard cut between the two moments, on its own track "SFX"
        const auto hasSfx = [&](const QJsonObject& made) {
            const QJsonObject i = run("info", {{"project", made["project"]}, {"timeline", made["timeline"]}});
            return QJsonDocument(i["timeline"]["tracks"].toArray()).toJson().contains("\"SFX\"");
        };
        CHECK(!hasSfx(r));
        CHECK(!hasSfx(inOrder));
        CHECK(!QJsonDocument(inOrder["done"].toArray()).toJson().contains("sfx"));
        const QJsonObject withSfx = run("short", {{"files", QJsonArray{clip}}, {"captions", "off"}, {"game", "none"},
                                                  {"hook", "chronological"}, {"sfx", "mild"}});
        CHECK(hasSfx(withSfx));
        CHECK(QJsonDocument(withSfx["done"].toArray()).toJson().contains("sfx mild: 1 sound"));
        CHECK_EQ(run("short", {{"files", QJsonArray{clip}}, {"sfx", "loud"}})["error"].toString(), QString("BAD_ARGUMENT"));
        CHECK(QJsonDocument(again["done"].toArray()).toJson().contains("kill feed of cs2")); // game from the folder
        CHECK_EQ(run("short", {{"files", QJsonArray{clip}}, {"out", out}})["error"].toString(), QString("EXISTS"));
        // The free project name taken between choosing it and `new` (another short of the same video): made by the
        // stage callback when `new` starts. The next free name is taken; the other file stays as it was
        {
            const QString taken = dir.filePath("out/race.schneidi");
            Cli::Context ctx;
            bool planted = false;
            ctx.stage = [&](const QString& stage) {
                if (stage != QLatin1String("new") || planted) return;
                planted = true;
                QFile f(taken);
                CHECK(f.open(QIODevice::WriteOnly));
                f.write("someone else's");
            };
            const Cli::Command* cmd = Cli::find("short");
            QJsonObject raced;
            try {
                raced = Cli::execute(*cmd, Cli::normalize(*cmd, {{"files", QJsonArray{clip}}, {"captions", "off"}, {"game", "none"},
                                                                 {"max_s", 20}, {"out", dir.filePath("out/race.mp4")}}), ctx);
            } catch (const Cli::Error& e) {
                std::printf("       short (race): %s %s\n", qPrintable(e.code), qPrintable(e.message));
            }
            CHECK(planted);
            CHECK_EQ(raced["project"].toString(), dir.filePath("out/race-2.schneidi"));
            QFile f(taken);
            CHECK(f.open(QIODevice::ReadOnly) && f.readAll() == "someone else's");
        }
        // An existing timeline as the cut
        const QJsonObject fromTimeline =
            run("short", {{"project", proj}, {"timeline", "Short-Schnitt"}, {"captions", "off"}, {"for", "tiktok"},
                          {"aspect", "1:1"}, {"out", dir.filePath("out/square.mp4")}});
        CHECK_EQ(fromTimeline["height"].toInt(), 1080);
        CHECK_EQ(fromTimeline["platform"].toString(), QString("TikTok"));
        CHECK_EQ(fromTimeline["timeline"].toString(), QString("Short 2"));
        // A timeline of the whole recording as it was added is no cut: its best moments are picked as for files (the
        // short was the whole recording, 30.11.)
        {
            const QString whole = dir.filePath("out/whole.schneidi");
            run("new", {{"project", whole}, {"media", QJsonArray{clip}}});
            run("edit", {{"project", whole}, {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", clip}}}}});
            const QJsonObject r = run("short", {{"project", whole}, {"captions", "off"}, {"game", "none"},
                                                {"out", dir.filePath("out/whole.mp4")}});
            CHECK(!r.contains("error"));
            CHECK(QJsonDocument(r["notes"].toArray()).toJson().contains("holds whole recordings as they were added, not cut yet"));
            CHECK(!r["moments"].toArray().isEmpty());
            // A bare out name goes next to the project, not into the current folder (a local model gave one, 30.11.)
            const QJsonObject bare = run("short", {{"project", whole}, {"captions", "off"}, {"game", "none"},
                                                   {"out", "bare-name.mp4"}}, true);
            CHECK_EQ(bare["out"].toString(), dir.filePath("out/bare-name.mp4"));
            // ... only a bare name and only for the AI: "./x" and "sub/x" keep the current folder (Neon review)
            CHECK(!Cli::normalize(*Cli::find("short"), {{"project", whole}, {"out", "./x.mp4"}}).contains("_relative_out"));
            CHECK(!Cli::normalize(*Cli::find("short"), {{"project", whole}, {"out", "sub/x.mp4"}}).contains("_relative_out"));
            CHECK(r["length_s"].toDouble() < run("probe", {{"file", clip}})["seconds"].toDouble() - 1);
            // Anything edited keeps the timeline as the cut (Neon review): the recordings only when untouched
            const QString png = dir.filePath("out/logo.png");
            QImage logo(64, 64, QImage::Format_RGB32);
            logo.fill(Qt::red);
            CHECK(logo.save(png));
            int n = 0;
            const auto recordings = [&](const QString& ops) {
                const QString copy = dir.filePath(QString("out/variant-%1.schneidi").arg(++n));
                run("new", {{"project", copy}, {"media", QJsonArray{clip, png}}});
                run("edit", {{"project", copy}, {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", clip}}}}});
                int id = 0;
                for (const QJsonValue& t : run("info", {{"project", copy}}).value("timeline").toObject().value("tracks").toArray())
                    if (t["track"].toString() == "V1" && !t["clips"].toArray().isEmpty()) id = t["clips"].toArray().first().toObject().value("id").toInt();
                int audio = 0;
                for (const QJsonValue& t : run("info", {{"project", copy}}).value("timeline").toObject().value("tracks").toArray())
                    if (t["track"].toString() == "A1" && !t["clips"].toArray().isEmpty()) audio = t["clips"].toArray().first().toObject().value("id").toInt();
                if (!ops.isEmpty()) {
                    const QJsonObject e = run("edit", {{"project", copy}, {"ops", QString(ops).replace("AID", QString::number(audio)).replace("ID", QString::number(id))}});
                    if (!CHECK(!e.contains("error"))) std::printf("       %s\n", QJsonDocument(e).toJson().constData());
                }
                return Cli::detail::wholeRecordings(run("info", {{"project", copy}}));
            };
            CHECK_EQ(recordings({}), QStringList{clip});
            CHECK(recordings(R"([{"op":"trim","clip":ID,"edge":"end","by":-30}])").isEmpty());
            CHECK(recordings(R"([{"op":"speed","clips":[ID],"speed":2}])").isEmpty());
            CHECK(recordings(R"([{"op":"disable","clips":[ID]}])").isEmpty());
            // ... but a disabled sound clip is as added (the game template brings the Mix stream in disabled, 30.11.)
            // ... a recording whose sound is all off was muted on purpose
            CHECK(recordings(R"([{"op":"disable","clips":[AID],"linked":false}])").isEmpty());
            // ... but the game template's disabled Mix stream beside the others is as added (30.11.)
            {
                const QString two = Check::makeMedia(
                    dir.filePath("clips/two-streams.mkv"),
                    {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=30:d=4", "-f", "lavfi", "-i", "sine=f=440:d=4", "-f",
                     "lavfi", "-i", "sine=f=660:d=4", "-map", "0", "-map", "1", "-map", "2", "-metadata:s:a:0",
                     "title=Mix", "-metadata:s:a:1", "title=Mikrofon", "-c:v", "libx264", "-pix_fmt", "yuv420p",
                     "-c:a", "aac"});
                const QString game = dir.filePath("out/game.schneidi");
                run("new", {{"project", game}, {"template", "game"}, {"media", QJsonArray{two}}});
                run("edit", {{"project", game}, {"ops", QJsonArray{QJsonObject{{"op", "append"}, {"media", two}}}}});
                const QJsonObject gi = run("info", {{"project", game}});
                bool mixOff = false;
                for (const QJsonValue& t : gi.value("timeline").toObject().value("tracks").toArray())
                    for (const QJsonValue& c : t["clips"].toArray()) mixOff |= c.toObject().contains("enabled");
                if (CHECK(mixOff)) CHECK_EQ(Cli::detail::wholeRecordings(gi), QStringList{two});
            }
            // A fill without clips: the lowest picture track only, not a logo above it (Neon review)
            {
                const QString copy = dir.filePath("out/overlay.schneidi");
                run("new", {{"project", copy}, {"media", QJsonArray{clip, png}}});
                run("edit", {{"project", copy}, {"ops", QString(R"([{"op":"append","media":"%1"},{"op":"place","media":"%2","at":0,"duration":60,"track":"V2"}])").arg(clip, png)}});
                run("edit", {{"project", copy}, {"ops", R"([{"op":"transform","fit":"blur"}])"}});
                QStringList filled;
                for (const QJsonValue& t : run("info", {{"project", copy}}).value("timeline").toObject().value("tracks").toArray())
                    for (const QJsonValue& c : t["clips"].toArray())
                        if (c.toObject().value("transform").toObject().value("fit").toString() == "blur")
                            filled << t["track"].toString();
                CHECK_EQ(filled, QStringList{"V1"});
            }
            CHECK(recordings(R"([{"op":"transform","clips":[ID],"zoom":1.2}])").isEmpty());
            CHECK(recordings(QString(R"([{"op":"place","media":"%1","at":0,"duration":60,"track":"V2"}])").arg(png)).isEmpty());
            // ... subtitles are no cut: the short makes its own captions (subtitles first, then a TikTok, 30.11.)
            CHECK_EQ(recordings(R"([{"op":"subtitle","text":"hi","at":0,"to":30}])"), QStringList{clip});
        }
        CHECK_EQ(run("short", {{"files", QJsonArray{clip}}, {"aspect", "16:9"}})["error"].toString(), QString("BAD_ARGUMENT"));
        // Recordings without a moment in the short, each with why: a quiet one (no moment found) and a copy of the
        // first whose moments did not fit after the first's best one (max_s 7)
        {
            const QString quiet = Check::makeMedia(
                dir.filePath("clips/quiet.mp4"),
                {"-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=12", "-f", "lavfi", "-i",
                 "aevalsrc='0.02*sin(2*PI*220*t)':d=12:s=48000", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a",
                 "aac", "-shortest"});
            const QString copy = dir.filePath("clips/cs2/cs2_clip_copy.mp4");
            CHECK(QFile::copy(clip, copy));
            const QJsonObject few = run("short", {{"files", QJsonArray{clip, copy, quiet}}, {"game", "none"},
                                                  {"captions", "off"}, {"min_s", 6}, {"max_s", 7},
                                                  {"out", dir.filePath("out/few.mp4")}});
            CHECK(!few.contains("error"));
            CHECK(sameMoments("few", few, "cs2_clip_test.mp4 28.07-34.07"));
            const QJsonArray unused = few["unused"].toArray();
            if (CHECK_EQ(unused.size(), 2)) {
                CHECK_EQ(unused[0]["file"].toString(), copy);
                CHECK_EQ(unused[0]["reason"].toString(), QString("length"));
                CHECK(unused[0]["candidates"].toInt() >= 1);
                CHECK_EQ(unused[1]["file"].toString(), quiet);
                CHECK_EQ(unused[1]["reason"].toString(), QString("no_moment"));
            } else {
                std::printf("       %s\n", QJsonDocument(few).toJson().constData());
            }
            const QString said = QJsonDocument(few["notes"].toArray()).toJson();
            CHECK(said.contains("quiet.mp4 not used: no loud moment found"));
            CHECK(said.contains("cs2_clip_copy.mp4 not used:"));
            CHECK(QJsonDocument(few["done"].toArray()).toJson().contains("in 2 of 3 recordings"));
        }
        // An existing project of another shape (9:16): the cut is in the recordings' shape as the help says (it got
        // the project's 9:16 before, the recording sat in bars and the reframe had nothing to do)
        const QString tall = dir.filePath("out/tall.schneidi");
        run("new", {{"project", tall}, {"template", "vertical"}});
        const QJsonObject inTall = run("short", {{"files", QJsonArray{clip}}, {"project", tall}, {"captions", "off"},
                                                 {"max_s", 15}, {"out", dir.filePath("out/tall.mp4")}});
        CHECK(!inTall.contains("error"));
        CHECK(sameMoments("tall", inTall, "cs2_clip_test.mp4 28.07-40"));
        const QJsonObject cut = run("info", {{"project", tall}, {"timeline", "Short-Schnitt"}, {"summary", true}});
        if (!CHECK_EQ(cut["timeline"]["width"].toInt() * 9, cut["timeline"]["height"].toInt() * 16))
            std::printf("       cut %d x %d\n", cut["timeline"]["width"].toInt(), cut["timeline"]["height"].toInt());
        CHECK_EQ(run("info", {{"project", tall}, {"summary", true}}).value("format").toObject().value("width").toInt(), 1080); // project stays
    }
    return Check::result();
}
