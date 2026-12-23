// SPDX-License-Identifier: AGPL-3.0-only
// `overview` (cli/AnalysisOverview.cpp): windows on whole seconds (a short rest joins the last one), sound level and
// silent share, motion, cuts and brightness of a file (a cut from a moving test picture to black silence), the
// clips and sound of a project, several files.
#include "cli/AnalysisDetail.h"
#include "cli/Commands.h"
#include "cli/Mcp.h"
#include "engine/AnalysisCache.h"

#include "check.h"

#include <QDirIterator>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <algorithm>
#include <limits>
#include <vector>

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("overview");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg missing");
    Check::initEngine();
    QTemporaryDir dir;
    qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
    // 4 s moving test picture with a tone, then 4 s black and silent (one cut at 4 s)
    const QString media = Check::makeMedia(
        dir.filePath("a.mp4"),
        {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=4", "-f", "lavfi", "-i", "color=c=black:s=320x180:r=25:d=4",
         "-f", "lavfi", "-i", "sine=f=440:d=4", "-f", "lavfi", "-i", "anullsrc=r=48000:cl=mono:d=4", "-filter_complex",
         "[0][2][1][3]concat=n=2:v=1:a=1[v][a]", "-map", "[v]", "-map", "[a]", "-c:v", "libx264", "-pix_fmt", "yuv420p",
         "-c:a", "aac"});
    if (!CHECK(!media.isEmpty())) return Check::result();
    const auto run = [](const QString& name, const QJsonObject& raw) {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        try {
            return cmd->run(Cli::normalize(*cmd, raw), ctx);
        } catch (const Cli::Error& e) {
            std::printf("%s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
            return QJsonObject{{"failed", e.code}};
        }
    };

    QJsonObject r = run("overview", {{"file", media}, {"window", "2s"}, {"numbers", true}});
    QJsonArray w = r["windows"].toArray();
    if (CHECK_EQ(w.size(), 4)) {
        CHECK(std::as_const(w)[0]["motion"].toInt() > 0);
        CHECK(std::as_const(w)[0]["brightness"].toInt() > 20);
        CHECK(std::as_const(w)[0]["silent_percent"].toInt() < 5);
        CHECK(std::as_const(w)[0]["sound_db"].toInt() > -30);
        CHECK_EQ(std::as_const(w)[2]["cuts"].toInt(), 1); // 4 s
        CHECK_EQ(std::as_const(w)[3]["motion"].toInt(), 0);
        CHECK(std::as_const(w)[3]["brightness"].toInt() < 8);
        CHECK_EQ(std::as_const(w)[3]["silent_percent"].toInt(), 100);
    }
    const QStringList lines = r["text"].toString().split('\n');
    if (CHECK_EQ(lines.size(), 4)) {
        CHECK(lines[0].startsWith("0:00-0:02  sound "));
        CHECK(lines[3].contains("silent"));
        CHECK(lines[3].contains("black"));
    }
    // Default window: about 1/20 of 8 s = whole seconds; a rest of 0.5 s joins the last window
    r = run("overview", {{"file", media}});
    CHECK_EQ(r["window_s"].toDouble(), 1.0);
    CHECK(!r.contains("windows")); // the text says it (the numbers doubled the answer)
    CHECK_EQ(r["text"].toString().split('\n').size(), 8);
    r = run("overview", {{"file", media}, {"numbers", true}});
    CHECK_EQ(r["windows"].toArray().size(), 8);
    r = run("overview", {{"file", media}, {"window", "3s"}, {"numbers", true}});
    w = r["windows"].toArray();
    if (CHECK_EQ(w.size(), 3)) CHECK_EQ(std::as_const(w)[2]["to"].toInt(), 200); // 6..8 s, not 6..9
    r = run("overview", {{"file", media}, {"window", "2.5s"}, {"numbers", true}});
    CHECK_EQ(r["windows"].toArray().size(), 3); // 7.5..8 s (0.5 s) joins 5..7.5

    // A project: which clips, how loud
    const QString project = dir.filePath("p.schneidi");
    run("new", {{"project", project}, {"width", 320}, {"height", 180}, {"media", QJsonArray{media}}});
    run("edit", {{"project", project}, {"ops", QString(R"([{"op":"place","media":"%1","at":0}])").arg(media)}});
    r = run("overview", {{"file", project}, {"window", "4s"}, {"numbers", true}});
    w = r["windows"].toArray();
    if (CHECK_EQ(w.size(), 2)) {
        CHECK_EQ(std::as_const(w)[0]["clips"].toArray().size(), 1);
        CHECK(r["text"].toString().contains("a.mp4"));
        CHECK_EQ(std::as_const(w)[1]["silent_percent"].toInt(), 100);
    }
    // Several files: one overview each
    r = run("overview", {{"files", QJsonArray{media, media}}, {"window", "4s"}});
    CHECK_EQ(r["files"].toArray().size(), 2);
    CHECK_EQ(run("overview", {{"file", project}, {"window", 0}})["failed"].toString(), QString("BAD_ARGUMENT"));

    // Time range (from / to) on a media file: seconds, MM:SS, timecode, frames, open-ended, clamped past end
    {
        r = run("overview", {{"file", media}, {"from", "2s"}, {"to", "6s"}, {"window", "2s"}, {"numbers", true}});
        CHECK(!r.contains("failed"));
        CHECK_EQ(r.value("range")["from"].toInt(), 50);
        CHECK_EQ(r.value("range")["to"].toInt(), 150);
        w = r["windows"].toArray();
        if (CHECK_EQ(w.size(), 2)) {
            CHECK_EQ(std::as_const(w)[0]["from"].toInt(), 50);
            CHECK_EQ(std::as_const(w)[0]["to"].toInt(), 100);
            CHECK(std::as_const(w)[0]["motion"].toInt() > 0);
            CHECK(std::as_const(w)[0]["silent_percent"].toInt() < 5);
            CHECK_EQ(std::as_const(w)[1]["from"].toInt(), 100);
            CHECK_EQ(std::as_const(w)[1]["to"].toInt(), 150);
            CHECK_EQ(std::as_const(w)[1]["cuts"].toInt(), 1);
            CHECK_EQ(std::as_const(w)[1]["silent_percent"].toInt(), 100);
        }
        const QStringList rlines = r["text"].toString().split('\n');
        if (CHECK_EQ(rlines.size(), 2)) {
            CHECK(rlines[0].startsWith("0:02-0:04  "));
            CHECK(rlines[1].startsWith("0:04-0:06  "));
        }

        // MM:SS and open-ended `from` only -> covers [4s, 8s), all silent & black
        r = run("overview", {{"file", media}, {"from", "0:04"}, {"numbers", true}});
        CHECK_EQ(r.value("range")["from"].toInt(), 100);
        CHECK_EQ(r.value("range")["to"].toInt(), 200);
        if (CHECK_EQ(r["windows"].toArray().size(), 4))
            CHECK_EQ(r["windows"].toArray()[0].toObject()["silent_percent"].toInt(), 100);

        // Timecode and open-ended `to` only -> covers [0, 4s), all loud & moving
        r = run("overview", {{"file", media}, {"to", "00:00:04:00"}, {"numbers", true}});
        CHECK_EQ(r.value("range")["from"].toInt(), 0);
        CHECK_EQ(r.value("range")["to"].toInt(), 100);
        if (CHECK_EQ(r["windows"].toArray().size(), 4))
            CHECK(r["windows"].toArray()[0].toObject()["silent_percent"].toInt() < 5);

        // Frames and `to` past end -> clamped to file length
        r = run("overview", {{"file", media}, {"from", 150}, {"to", 999}, {"window", "2s"}, {"numbers", true}});
        CHECK_EQ(r.value("range")["from"].toInt(), 150);
        CHECK_EQ(r.value("range")["to"].toInt(), 200);
        CHECK_EQ(r["windows"].toArray().size(), 1);

        // Invalid range -> BAD_ARGUMENT
        CHECK_EQ(run("overview", {{"file", media}, {"from", "5s"}, {"to", "3s"}})["failed"].toString(),
                 QString("BAD_ARGUMENT"));
        CHECK_EQ(run("overview", {{"file", media}, {"from", "10s"}})["failed"].toString(), QString("BAD_ARGUMENT"));
    }

    // A range reads only the pictures of the range, and says the same about them as the whole file does. 24 s with a
    // cut every 4 s (the file is long enough to be decoded in several stretches at once), B-frames, long GOPs
    {
        const QString film = Check::makeMedia(
            dir.filePath("film.mp4"),
            {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=24", "-vf", "negate=enable='gte(mod(t,8),4)'", "-c:v",
             "libx264", "-g", "50", "-bf", "3", "-pix_fmt", "yuv420p"});
        if (!CHECK(!film.isEmpty())) return Check::result();
        // Pictures measured so far, by the entries of the analysis cache
        const auto measured = [] {
            qint64 n = 0;
            QDirIterator it(AnalysisCache::folder() + "/picture-scores", {"*.json"}, QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                QFile f(it.next());
                if (!f.open(QIODevice::ReadOnly)) continue;
                const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
                n += (o.contains("count") ? o : o["result"].toObject())["count"].toInteger();
            }
            return n;
        };
        const qint64 before = measured();
        CHECK(before > 0);
        // 12 s = a cut: its score needs the two pictures before the range
        const QJsonObject part = run("overview", {{"file", film}, {"from", "12s"}, {"to", "14s"}, {"window", 5}, {"numbers", true}});
        const qint64 read = measured() - before;
        Check::report(read >= 50 && read <= 60, "overview from/to: pictures measured", __FILE__, __LINE__,
                      QString("%1 for a range of 50").arg(read));
        const QJsonArray all = run("overview", {{"file", film}, {"window", 5}, {"numbers", true}})["windows"].toArray();
        const QJsonArray some = part["windows"].toArray();
        if (CHECK_EQ(all.size(), 120) && CHECK_EQ(some.size(), 10)) {
            for (int i = 0; i < 10; ++i) CHECK(some[i] == all[60 + i]);
            CHECK_EQ(some[0].toObject()["cuts"].toInt(), 1);
            CHECK(some[1].toObject()["motion"].toInt() > 0);
        }

        // The scores themselves are exactly those of the whole file, in every part: from the start, across the
        // stretches decoded at once, up to the end, behind it, and right after a picture that stood for 9 s
        const QString still = Check::makeMedia(
            dir.filePath("still.mkv"), {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=20", "-vf",
                                        "select='not(between(t,5.01,13.99))'", "-fps_mode", "vfr", "-c:v", "libx264", "-g",
                                        "50", "-bf", "3", "-pix_fmt", "yuv420p"});
        if (!CHECK(!still.isEmpty())) return Check::result();
        using Cli::detail::PictureScore;
        const double inf = std::numeric_limits<double>::infinity();
        for (const QString& file : {film, still}) {
            const Cli::detail::MediaSource m = Cli::detail::openMedia({{"file", file}});
            const QVector<QPair<double, double>> parts{{0, 3}, {3.98, 4.5}, {14, 15}, {2, 17}, {18.5, inf}, {30, 40}};
            // The parts first: with the whole file in the cache they would come from there
            QVector<std::vector<PictureScore>> got;
            for (const auto& [from, to] : parts) got << Cli::detail::pictureScores(m, 96, {}, from, to);
            const std::vector<PictureScore> whole = Cli::detail::pictureScores(m, 96, {});
            for (int k = 0; k < 2; ++k) { // measured, then out of the whole file's entry
                for (int i = 0; i < parts.size(); ++i) {
                    const auto [from, to] = parts[i];
                    std::vector<PictureScore> want;
                    for (const PictureScore& p : whole)
                        if (p.seconds >= from && p.seconds < to) want.push_back(p);
                    const std::vector<PictureScore> have = k ? Cli::detail::pictureScores(m, 96, {}, from, to) : got[i];
                    const bool same = std::equal(have.begin(), have.end(), want.begin(), want.end(),
                                                 [](const PictureScore& a, const PictureScore& b) {
                                                     return a.seconds == b.seconds && a.score == b.score && a.luma == b.luma;
                                                 });
                    Check::report(same && have.empty() == (i == 5), "scores of a part = those of the whole file", __FILE__,
                                  __LINE__, QString("%1 part %2: %3 pictures, expected %4")
                                                .arg(file).arg(i).arg(have.size()).arg(want.size()));
                }
            }
        }
    }

    // Time range on a project
    {
        r = run("overview", {{"file", project}, {"from", "4s"}, {"to", "8s"}, {"window", "2s"}, {"numbers", true}});
        CHECK(!r.contains("failed"));
        CHECK_EQ(r.value("range")["from"].toInt(), 100);
        CHECK_EQ(r.value("range")["to"].toInt(), 200);
        w = r["windows"].toArray();
        if (CHECK_EQ(w.size(), 2)) {
            CHECK_EQ(std::as_const(w)[0]["from"].toInt(), 100);
            CHECK_EQ(std::as_const(w)[0]["silent_percent"].toInt(), 100);
            CHECK_EQ(std::as_const(w)[1]["to"].toInt(), 200);
        }
        CHECK_EQ(run("overview", {{"file", project}, {"from", "6s"}, {"to", "4s"}})["failed"].toString(),
                 QString("BAD_ARGUMENT"));
    }

    // Help text documents `from` and `to`, and MCP callTool accepts them
    {
        const QJsonObject h = run("help", {{"command", "overview"}});
        const QJsonObject props = h["commands"].toArray()[0].toObject()["params"].toObject()["properties"].toObject();
        CHECK(props.contains("from"));
        CHECK(props.contains("to"));

        const QJsonObject mcpReply = Cli::Mcp::callTool(
            {{"name", "overview"},
             {"arguments", QJsonObject{{"file", media}, {"from", "2s"}, {"to", "6s"}, {"window", "2s"}, {"numbers", true}}}},
            {}, {});
        CHECK(!mcpReply["isError"].toBool());
        const QJsonObject mcpBody =
            QJsonDocument::fromJson(mcpReply["content"].toArray()[0].toObject()["text"].toString().toUtf8()).object();
        CHECK_EQ(mcpBody.value("range")["from"].toInt(), 50);
        CHECK_EQ(mcpBody.value("range")["to"].toInt(), 150);
    }
    return Check::result();
}
