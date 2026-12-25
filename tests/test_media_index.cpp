// SPDX-License-Identifier: AGPL-3.0-only
// Material index (engine/MediaIndex, core/IndexSearch, cli `index`): shots and quality values of a synthetic clip made
// of a sharp, a blurred, a dark, a bright, a panning and a skin-coloured shot; the second call comes from the cache
// (and a changed file is measured anew); annotate writes outside the cache and survives clearing it; search finds by
// tag, description, transcript and (stubbed) hearable event, also with German synonyms ("lacht" -> laughter,
// "dunkel"); hits in timeline time for trimmed clips; a file name with umlauts; the MCP description stays short.
#include "cli/Commands.h"
#include "core/IndexSearch.h"
#include "engine/FaceDetect.h"
#include "engine/MediaIndex.h"

#include "check.h"

#include <QDir>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QHash>
#include <QLockFile>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <cmath>
#include <cstdio>
#include <chrono>
#include <thread>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw, Cli::Context* given = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    if (!cmd) return {{"failed", "NO_COMMAND"}};
    Cli::Context own;
    Cli::Context& ctx = given ? *given : own;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("%s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return QJsonObject{{"failed", e.code}, {"error", e.message}};
    }
}

QJsonObject shotAt(const QJsonArray& shots, double at)
{
    for (const QJsonValue& v : shots) {
        const QJsonObject o = v.toObject();
        if (o["from_s"].toDouble() <= at && at < o["to_s"].toDouble()) return o;
    }
    return {};
}

void searchOnly()
{
    // core/IndexSearch alone: synonyms, part words, filler words, events narrow the hit
    QVector<IndexSearch::Shot> shots(4);
    shots[0] = {"a.mp4", 1, 0, 4, "ruhige Totale vom Laden", {"totale", "laden"}, {}, {}, 0.2};
    shots[1] = {"a.mp4", 2, 4, 9, {}, {}, "und dann sind wir zur Ladentheke gegangen", {}, 4.0};
    shots[2] = {"b.mp4", 1, 0, 6, {}, {}, {}, {{"laughter", 2.5, 3.4, 0.8}}, 3.0};
    shots[3] = {"b.mp4", 2, 6, 9, {}, {}, {}, {}, 2.0};
    shots[3].dark = true;
    CHECK_EQ(IndexSearch::queryWords("Wo lacht er?"), QStringList{"lacht"});
    auto hits = IndexSearch::search("wo lacht er", shots);
    if (CHECK_EQ(hits.size(), 1)) {
        CHECK_EQ(hits[0].file, QString("b.mp4"));
        CHECK(std::abs(hits[0].from - 2.5) < 1e-9 && std::abs(hits[0].to - 3.4) < 1e-9); // the event, not the shot
        CHECK(hits[0].why.contains("event laughter 0.80"));
    }
    hits = IndexSearch::search("Gelächter", shots);
    CHECK(hits.size() == 1 && hits[0].file == "b.mp4");
    hits = IndexSearch::search("laughing", shots);
    CHECK(hits.size() == 1 && hits[0].file == "b.mp4");
    hits = IndexSearch::search("ruhige Totale vom Laden", shots);
    if (CHECK(hits.size() >= 2)) {
        CHECK_EQ(hits[0].n, 1); // all three words in tags/desc, quality calm too
        CHECK(hits[0].why.contains("tag 'totale'"));
        CHECK_EQ(hits[1].n, 2); // "Ladentheke" in the speech: part word
        CHECK(hits[1].why.contains("speech"));
    }
    hits = IndexSearch::search("wide shot", shots); // English for "Totale"
    CHECK(!hits.isEmpty() && hits[0].n == 1 && hits[0].file == "a.mp4");
    hits = IndexSearch::search("dunkel", shots);
    CHECK(hits.size() == 1 && hits[0].file == "b.mp4" && hits[0].n == 2 && hits[0].why == "quality dark");
    CHECK(IndexSearch::search("Applaus", shots).isEmpty());

    // who and where: weight like tags, reason fields who/where; a name in the query prefers shots with that person
    QVector<IndexSearch::Shot> people(3);
    people[0] = {"p.mp4", 1, 0, 4, "Anna redet im Laden", {"anna"}, {}, {}, 1.0};
    people[1] = {"p.mp4", 2, 4, 8, "ruhiger Blick", {}, {}, {}, 0.5};
    people[1].who = {"Anna Müller", "Ben"};
    people[1].where = "Küche";
    people[2] = {"p.mp4", 3, 8, 12, "Blick nach draußen", {}, {}, {}, 1.0};
    people[2].where = "Laden";
    hits = IndexSearch::search("Anna", people);
    if (CHECK_EQ(hits.size(), 2)) {
        CHECK_EQ(hits[0].n, 2); // person in `who` preferred over tag/desc mention
        CHECK(hits[0].why.contains("who 'anna'"));
        CHECK_EQ(hits[0].reasons[0].field, QString("who"));
    }
    hits = IndexSearch::search("Küche", people);
    if (CHECK_EQ(hits.size(), 1)) {
        CHECK_EQ(hits[0].n, 2);
        CHECK(hits[0].why.contains("where 'kuche'"));
        CHECK_EQ(hits[0].reasons[0].field, QString("where"));
    }
    hits = IndexSearch::search("shop", people); // English synonym finds where:"Laden"
    CHECK(!hits.isEmpty() && hits[0].n == 3 && hits[0].reasons[0].field == "where");
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("media_index");
    searchOnly();
    // The cache key names how the audio events are made: installing or updating the audio-events model (YAMNet)
    // measures anew instead of keeping the heuristic events (pure part: a real model needs the ONNX Runtime extension)
    CHECK_EQ(AudioEvents::wayKey({}), QString("heuristic"));
    CHECK(AudioEvents::wayKey("/m/yamnet.onnx").startsWith("yamnet|"));
    CHECK(MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey({}))
          != MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey("/m/yamnet.onnx")));
    // ... and how faces are found (YuNet, extension "faces"); without the face model the key stays as it was
    CHECK_EQ(MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey({}), FaceDetect::wayKey({})),
             MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey({})));
    CHECK(MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey({}), "yunet|/m/yunet.onnx|1|2")
          != MediaIndex::cacheKey("/x/a.mp4", AudioEvents::wayKey({})));
    qunsetenv("SCHNEIDI_YUNET"); // no face model here (tests/test_face_detect has it): the skin hint only
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg missing");
    Check::initEngine();
    QTemporaryDir dir;
    qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
    QDir(MediaIndex::cacheDir()).removeRecursively();
    QDir(MediaIndex::notesDir()).removeRecursively();
    CHECK(!MediaIndex::notesDir().startsWith(MediaIndex::cacheDir())); // written text is not cache

    // Six shots of 2 s each, every one different enough from the one before for a cut: sharp still, blurred,
    // dark, bright, a pan, a skin-coloured area. Umlauts in the name (index key on Windows).
    const QString base = "testsrc=s=1280x720:r=25:d=2";
    const QString crop = "crop=640:360:0:0";
    const QString media = Check::makeMedia(
        dir.filePath("Läden ü.mp4"),
        {"-f", "lavfi", "-i", base, "-f", "lavfi", "-i", base, "-f", "lavfi", "-i", base, "-f", "lavfi", "-i", base,
         "-f", "lavfi", "-i", base, "-f", "lavfi", "-i", base, "-f", "lavfi", "-i", "sine=f=440:d=12", "-filter_complex",
         QString("[0]%1[s0];[1]%1,negate,gblur=sigma=10[s1];[2]%1,lutyuv=y=val*0.12[s2];"
                 "[3]%1,negate,lutyuv=y=215+val*0.15[s3];[4]crop=640:360:'t*120':0[s4];"
                 "[5]%1,negate,drawbox=x=160:y=80:w=320:h=200:color=0xE0AC69:t=fill[s5];"
                 "[s0][s1][s2][s3][s4][s5]concat=n=6:v=1:a=0[v]")
             .arg(crop),
         "-map", "[v]", "-map", "6:a", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
    if (!CHECK(!media.isEmpty())) return Check::result();

    // Stubbed hearable events (engine/AudioEvents comes from package C): a laugh in the bright shot
    int eventCalls = 0;
    MediaIndex::setEventSource([&eventCalls](const QString&) {
        ++eventCalls;
        return QVector<AudioEvents::Event>{{"laughter", 6.4, 7.2, 0.8}, {"applause", 10.5, 11.5, 0.6}};
    });

    QElapsedTimer timer;
    timer.start();
    QJsonObject r = run("index", {{"files", QJsonArray{media}}});
    const qint64 firstMs = timer.elapsed();
    const QJsonArray mediaList = r["media"].toArray();
    if (!CHECK_EQ(mediaList.size(), 1)) return Check::result();
    CHECK_EQ(r["cached"].toBool(true), false);
    const QJsonArray shots = mediaList[0].toObject()["shots"].toArray();
    for (const QJsonValue& v : shots)
        std::printf("shot %s\n", QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact).constData());
    CHECK_EQ(shots.size(), 6);
    if (shots.size() == 6) {
        for (int i = 0; i < 6; ++i) CHECK(std::abs(shots[i].toObject()["from_s"].toDouble() - 2.0 * i) < 0.1);
        const auto q = [&](int i) { return shots[i].toObject()["quality"].toObject(); };
        CHECK(!q(0)["blurry"].toBool() && q(0)["sharp"].toDouble() > 0.6);
        CHECK(q(0)["motion"].toDouble() < 1.0 && !q(0)["pan"].toBool());
        CHECK(q(1)["blurry"].toBool() && q(1)["sharp"].toDouble() < q(0)["sharp"].toDouble());
        CHECK(q(2)["dark"].toBool() && !q(0)["dark"].toBool());
        CHECK(q(3)["overexposed"].toBool() && !q(3)["dark"].toBool());
        CHECK(q(4)["pan"].toBool() && q(4)["motion"].toDouble() > 2.0);
        CHECK_EQ(q(5)["face"].toString(), QString("likely"));
        CHECK(q(0)["face"].toString() != QLatin1String("likely"));
        for (int i = 0; i < 6; ++i) CHECK(!q(i).contains("faces") && !q(i).contains("face_box")); // not measured
        CHECK(shots[3].toObject()["events"].toArray().size() == 1);
        CHECK(!shots[0].toObject().contains("events"));
    }
    CHECK(r["note"].toString().contains("annotate"));
    // What `check` asks for its jump cuts: a shot starts at 4 s, none inside the first shot
    CHECK(MediaIndex::shotStartsIn(media, 3.0, 5.0));
    CHECK(!MediaIndex::shotStartsIn(media, 0.5, 1.5));
    CHECK(!MediaIndex::shotStartsIn(dir.filePath("never indexed.mp4"), 0, 100));

    // Second call: from the cache, no new measurement and no events asked again
    timer.restart();
    r = run("index", {{"files", QJsonArray{media}}});
    const qint64 secondMs = timer.elapsed();
    std::printf("first %lld ms, cached %lld ms\n", static_cast<long long>(firstMs), static_cast<long long>(secondMs));
    CHECK(r["cached"].toBool());
    CHECK_EQ(eventCalls, 1);
    CHECK(secondMs * 20 < std::max<qint64>(firstMs, 100)); // < 5 %
    MediaIndex::clearMemoryCache();
    r = run("index", {{"files", QJsonArray{media}}});
    CHECK(r["cached"].toBool()); // from disk
    CHECK_EQ(eventCalls, 1);

    // MCP: the undescribed shots come as a sheet to look at (frames=1 default, labelled with seconds)
    Cli::Context mcp;
    mcp.mcp = true;
    r = run("index", {{"file", media}}, &mcp);
    CHECK_EQ(mcp.images.size(), 1);
    CHECK_EQ(r["sheet"].toArray().size(), 6);
    if (r["sheet"].toArray().size() == 6) {
        const QString lbl = r["sheet"].toArray()[0].toObject()["label"].toString();
        CHECK(lbl.startsWith("1.1 @") && lbl.endsWith("s"));
    }

    // Sheet with frames:3: 3 pictures per shot, evenly spread (not first/last frame), next to each other, labelled with seconds
    {
        Cli::Context mcp3;
        mcp3.mcp = true;
        const QJsonObject r3 = run("index", {{"file", media}, {"frames", 3}}, &mcp3);
        CHECK_EQ(mcp3.images.size(), 1);
        if (mcp3.images.size() == 1) {
            // 6 shots * 3 frames = 18 tiles, laid out 2 shots (6 tiles) per row -> 3 rows, frames of each shot side by side
            CHECK_EQ(mcp3.images[0].width(), 6 * 320);
            CHECK_EQ(mcp3.images[0].height(), 3 * 180);
        }
        const QJsonArray tiles = r3["sheet"].toArray();
        CHECK_EQ(tiles.size(), 18);
        CHECK_EQ(r3["sheet_left"].toInt(), 0);
        if (tiles.size() == 18) {
            for (int si = 0; si < 6; ++si) {
                const double fromS = shots[si].toObject()["from_s"].toDouble();
                const double toS = shots[si].toObject()["to_s"].toDouble();
                double prevAt = fromS;
                for (int k = 0; k < 3; ++k) {
                    const QJsonObject tile = tiles[si * 3 + k].toObject();
                    CHECK_EQ(tile["shot"].toInt(), si + 1);
                    const QString lbl = tile["label"].toString();
                    CHECK(lbl.startsWith(QString("1.%1 @").arg(si + 1)) && lbl.endsWith("s"));
                    const double at = tile["at_s"].toDouble();
                    CHECK(at > prevAt && at < toS);
                    prevAt = at;
                }
            }
        }
        // Invalid frames rejected
        CHECK_EQ(run("index", {{"file", media}, {"frames", 0}}, &mcp3)["failed"].toString(), QString("BAD_ARGUMENT"));
        CHECK_EQ(run("index", {{"file", media}, {"frames", 6}}, &mcp3)["failed"].toString(), QString("BAD_ARGUMENT"));
    }

    // annotate -> query finds it by tag and description; synonyms in both languages; an event via "lacht"
    r = run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 1}, {"desc", "ruhige Totale vom Laden"},
                                                          {"tags", QJsonArray{"totale", "laden"}}},
                                              QJsonObject{{"file", media}, {"shot", 5}, {"tags", "auto, straße"}}}}});
    CHECK_EQ(r["annotated"].toArray().size(), 2);
    CHECK(QFileInfo::exists(MediaIndex::notesDir()));
    // Shot 1 is described, but nobody said when its action happens: one picture per shot leaves it out, several show it
    {
        Cli::Context one, many;
        one.mcp = many.mcp = true;
        CHECK_EQ(run("index", {{"file", media}}, &one)["sheet"].toArray().size(), 5);
        CHECK_EQ(run("index", {{"file", media}, {"frames", 2}}, &many)["sheet"].toArray().size(), 12);
    }
    const auto hitsOf = [&](const QString& query, const QJsonObject& more = {}) {
        QJsonObject a{{"files", QJsonArray{media}}, {"query", query}};
        for (auto it = more.begin(); it != more.end(); ++it) a[it.key()] = it.value();
        return run("index", a)["hits"].toArray();
    };
    QJsonArray hits = hitsOf("ruhige Totale vom Laden");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 1);
    hits = hitsOf("Straße");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 5 && hits[0].toObject()["why"].toString().startsWith("tag"));
    hits = hitsOf("wo lacht er");
    if (CHECK(!hits.isEmpty())) {
        CHECK_EQ(hits[0].toObject()["shot"].toInt(), 4);
        CHECK(std::abs(hits[0].toObject()["from_s"].toDouble() - 6.4) < 1e-6);
        CHECK(hits[0].toObject()["why"].toString().contains("laughter"));
    }
    hits = hitsOf("Applaus");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 6);
    hits = hitsOf("dunkel");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 3);
    hits = hitsOf("Kameraschwenk"); // part word: "schwenk"
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 5);
    hits = hitsOf("unscharf");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 2);

    // Clearing the cache keeps what was written (measured again, the notes go back onto the same shots)
    QDir(MediaIndex::cacheDir()).removeRecursively();
    MediaIndex::clearMemoryCache();
    hits = hitsOf("Totale");
    CHECK(!hits.isEmpty() && hits[0].toObject()["shot"].toInt() == 1);
    CHECK_EQ(eventCalls, 2); // measured anew
    // A changed file (new modification time) is measured anew too
    QFile touch(media);
    if (touch.open(QIODevice::ReadWrite)) {
        touch.setFileTime(QDateTime::currentDateTime().addSecs(5), QFileDevice::FileModificationTime);
        touch.close();
    }
    MediaIndex::clearMemoryCache();
    r = run("index", {{"files", QJsonArray{media}}});
    CHECK(!r["cached"].toBool(true));
    CHECK_EQ(eventCalls, 3);

    // A moved project folder (or another drive letter): the notes follow the file by its name, size and first MB
    {
        const QString moved = dir.filePath("moved/") + QFileInfo(media).fileName();
        QDir().mkpath(QFileInfo(moved).absolutePath());
        CHECK(QFile::copy(media, moved));
        const int reads = MediaIndex::contentReadCount();
        CHECK_EQ(MediaIndex::notes(moved).size(), 2);
        CHECK_EQ(MediaIndex::contentReadCount(), reads + 1);
        CHECK_EQ(MediaIndex::notes(moved).size(), 2); // remembered: not read again
        CHECK_EQ(MediaIndex::contentReadCount(), reads + 1);
        // A file without a stored copy of its name and size is not read at all (a search asks for every pool file)
        const QString stranger = dir.filePath("moved/stranger.mp4");
        CHECK(QFile::copy(media, stranger));
        CHECK(MediaIndex::notes(stranger).isEmpty());
        CHECK_EQ(MediaIndex::contentReadCount(), reads + 1);
        const QJsonArray found = run("index", {{"files", QJsonArray{moved}}, {"query", "ruhige Totale"}})["hits"].toArray();
        CHECK(!found.isEmpty() && found[0].toObject()["shot"].toInt() == 1);
        // Same name, other content: not the same file
        const QString other = dir.filePath("other/") + QFileInfo(media).fileName();
        QDir().mkpath(QFileInfo(other).absolutePath());
        QFile o(other);
        if (CHECK(o.open(QIODevice::WriteOnly))) o.write(QByteArray(int(QFileInfo(media).size()), 'x'));
        o.close();
        CHECK(MediaIndex::notes(other).isEmpty());
    }

    // Project: transcript words become the shots' speech; hits in timeline time where the trimmed clips play
    const QString project = dir.filePath("p.schneidi");
    CHECK(!run("new", {{"project", project}, {"template", "neutral"}, {"fps", 25}, {"media", QJsonArray{media}}})
               .contains("failed"));
    // source 4-6 s (dark shot) at 0, source 8-10 s (pan) at 2 s; the blurred shot is not on the timeline
    CHECK(!run("edit", {{"project", project},
                        {"ops", QJsonArray{QJsonObject{{"op", "keep"}, {"media", media},
                                                       {"ranges", QJsonArray{QJsonArray{"4s", "6s"}, QJsonArray{"8s", "10s"}}}}}}})
               .contains("failed"));
    {
        QFile f(project);
        CHECK(f.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        QJsonArray list = o["media"].toArray();
        for (int i = 0; i < list.size(); ++i) {
            QJsonObject m = list[i].toObject();
            m["transcripts"] = QJsonArray{QJsonObject{
                {"stream", 0}, {"language", "de"},
                {"words", QJsonArray{QJsonArray{8300, 8700, "wir"}, QJsonArray{8700, 9200, "fahren"}, QJsonArray{9200, 9800, "Fahrrad"}}}}};
            list[i] = m;
        }
        o["media"] = list;
        CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(o).toJson());
    }
    hits = run("index", {{"project", project}, {"query", "Fahrrad"}})["hits"].toArray();
    if (CHECK_EQ(hits.size(), 1)) {
        const QJsonObject h = hits[0].toObject();
        CHECK_EQ(h["shot"].toInt(), 5);
        CHECK(h["why"].toString().startsWith("speech"));
        const QJsonArray at = h["timeline"].toArray();
        if (CHECK_EQ(at.size(), 1)) { // the video clip, not its linked sound again
            CHECK_EQ(at[0].toObject()["from"].toInt(), 50); // source 8 s plays at 2 s
            CHECK_EQ(at[0].toObject()["to"].toInt(), 100);
            CHECK_EQ(at[0].toObject()["track"].toString(), QString("V1"));
        }
    }
    hits = run("index", {{"project", project}, {"query", "dunkel"}})["hits"].toArray();
    if (CHECK(!hits.isEmpty())) {
        const QJsonArray at = hits[0].toObject()["timeline"].toArray();
        CHECK(at.size() == 1 && at[0].toObject()["from"].toInt() == 0 && at[0].toObject()["to"].toInt() == 50);
    }
    hits = run("index", {{"project", project}, {"query", "unscharf"}})["hits"].toArray();
    CHECK(!hits.isEmpty() && !hits[0].toObject().contains("timeline")); // not on the timeline

    // Thumbnails of two files with the same name in different folders: each has its own (they overwrote each other)
    {
        QDir().mkpath(dir.filePath("b"));
        const QString twin = dir.filePath("b/Läden ü.mp4");
        CHECK(QFile::copy(media, twin));
        const QJsonArray both = run("index", {{"files", QJsonArray{media, twin}}, {"thumbs", dir.filePath("thumbs")}})["media"].toArray();
        if (CHECK_EQ(both.size(), 2)) {
            const QString a = both[0]["shots"][0]["thumb"].toString(), b = both[1]["shots"][0]["thumb"].toString();
            CHECK(!a.isEmpty() && !b.isEmpty() && a != b);
            CHECK(QFileInfo::exists(a) && QFileInfo::exists(b));
        }
    }

    // Words, not letters: "lacht" is no "flache Landschaft", "Stille" is silence and not every calm shot
    {
        IndexSearch::Shot flat;
        flat.file = "/x/a.mp4";
        flat.n = 1;
        flat.to = 2;
        flat.motion = 3;
        flat.desc = "flache Landschaft";
        IndexSearch::Shot calm = flat;
        calm.n = 2;
        calm.desc = "Totale";
        calm.motion = 0.2;
        IndexSearch::Shot laugh = flat;
        laugh.n = 3;
        laugh.desc = "sie lacht laut";
        IndexSearch::Shot roof = flat;
        roof.n = 4;
        roof.desc = "Kameraschwenk";
        const QVector<IndexSearch::Shot> shots{flat, calm, laugh, roof};
        const QVector<IndexSearch::Hit> l = IndexSearch::search("wo lacht sie", shots);
        if (CHECK_EQ(l.size(), 1)) CHECK_EQ(l[0].n, 3);
        CHECK(IndexSearch::search("Stille", shots).isEmpty());
        const QVector<IndexSearch::Hit> pan = IndexSearch::search("Schwenk", shots); // a compound's head still counts
        if (CHECK_EQ(pan.size(), 1)) CHECK_EQ(pan[0].n, 4);
    }

    // Shot facts: action_s, who, where; partial annotate; empty value clears; range error; old notes format round-trip;
    // query by person & place (preferring shots with that person)
    {
        // Range error: action_s outside shot's [from, to] fails and names the shot's range
        const QJsonObject badHigh =
            run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 1}, {"action_s", 5.5}}}}});
        CHECK_EQ(badHigh["failed"].toString(), QString("BAD_ARGUMENT"));
        CHECK(badHigh["error"].toString().contains("0") && badHigh["error"].toString().contains("2"));
        const QJsonObject badLow =
            run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 2}, {"action_s", 0.5}}}}});
        CHECK_EQ(badLow["failed"].toString(), QString("BAD_ARGUMENT"));
        CHECK(badLow["error"].toString().contains("2") && badLow["error"].toString().contains("4"));

        // Write action_s, who, where onto shot 2; shot 3 gets "Anna" only in desc/tags to verify person preference
        const QJsonObject ann = run(
            "index",
            {{"annotate", QJsonArray{
                              QJsonObject{{"file", media}, {"shot", 2}, {"desc", "Anna öffnet die Tür"},
                                          {"action_s", 2.8}, {"who", QJsonArray{"Anna", "Ben"}}, {"where", "Küche"}},
                              QJsonObject{{"file", media}, {"shot", 3}, {"desc", "Anna im Flur"},
                                          {"tags", QJsonArray{"anna", "flur"}}}}}});
        if (CHECK_EQ(ann["annotated"].toArray().size(), 2)) {
            const QJsonObject a2 = ann["annotated"].toArray().at(0).toObject();
            CHECK(std::abs(a2["action_s"].toDouble() - 2.8) < 1e-6);
            CHECK_EQ(a2["who"].toArray().size(), 2);
            CHECK_EQ(a2["where"].toString(), QString("Küche"));
        }

        // Listed per shot in `index` answer (and survives cache clear)
        MediaIndex::clearMemoryCache();
        const QJsonArray reloaded = run("index", {{"file", media}})["media"].toArray()[0].toObject()["shots"].toArray();
        const QJsonObject rs2 = reloaded[1].toObject();
        CHECK(std::abs(rs2["action_s"].toDouble() - 2.8) < 1e-6);
        CHECK_EQ(rs2["who"].toArray().size(), 2);
        CHECK_EQ(rs2["where"].toString(), QString("Küche"));

        // Query by person: prefers shot 2 (who: ["Anna"]) over shot 3 (desc/tags "Anna"), reason field 'who'
        const QJsonArray personHits = hitsOf("Anna");
        if (CHECK(personHits.size() >= 2)) {
            CHECK_EQ(personHits[0].toObject()["shot"].toInt(), 2);
            CHECK(personHits[0].toObject()["why"].toString().contains("who 'anna'"));
        }
        // Query by place: reason field 'where'
        const QJsonArray placeHits = hitsOf("Küche");
        if (CHECK(!placeHits.isEmpty())) {
            CHECK_EQ(placeHits[0].toObject()["shot"].toInt(), 2);
            CHECK(placeHits[0].toObject()["why"].toString().contains("where 'kuche'"));
        }

        // Partial annotate: updating only `where` keeps desc, action_s, who intact
        run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 2}, {"where", "Garten"}}}}});
        const QJsonObject afterPartial =
            run("index", {{"file", media}})["media"].toArray()[0].toObject()["shots"].toArray()[1].toObject();
        CHECK_EQ(afterPartial["desc"].toString(), QString("Anna öffnet die Tür"));
        CHECK(std::abs(afterPartial["action_s"].toDouble() - 2.8) < 1e-6);
        CHECK_EQ(afterPartial["who"].toArray().size(), 2);
        CHECK_EQ(afterPartial["where"].toString(), QString("Garten"));

        // Empty value clears the field without touching the others
        run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 2}, {"action_s", ""}}}}});
        const QJsonObject afterClearAction =
            run("index", {{"file", media}})["media"].toArray()[0].toObject()["shots"].toArray()[1].toObject();
        CHECK(!afterClearAction.contains("action_s"));
        CHECK_EQ(afterClearAction["where"].toString(), QString("Garten"));
        CHECK_EQ(afterClearAction["who"].toArray().size(), 2);

        run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 2}, {"who", QJsonArray{}}, {"where", ""}}}}});
        const QJsonObject afterClearBoth =
            run("index", {{"file", media}})["media"].toArray()[0].toObject()["shots"].toArray()[1].toObject();
        CHECK(!afterClearBoth.contains("who"));
        CHECK(!afterClearBoth.contains("where"));
        CHECK_EQ(afterClearBoth["desc"].toString(), QString("Anna öffnet die Tür"));

        // Old notes file format (only shot, from, to, desc, tags) still loads cleanly
        const QString legacyClip = dir.filePath("legacy_notes.mp4");
        CHECK(QFile::copy(media, legacyClip));
        run("index", {{"annotate", QJsonArray{QJsonObject{{"file", legacyClip}, {"shot", 1},
                                                          {"desc", "Altformat"}, {"tags", QJsonArray{"alt"}}}}}});
        // Rewrite every notes file for legacyClip in the old schema (no action_s/who/where keys)
        for (const QFileInfo& fi : QDir(MediaIndex::notesDir()).entryInfoList({"*.json"}, QDir::Files)) {
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly)) continue;
            QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
            f.close();
            if (obj["file"].toString() != legacyClip) continue;
            QJsonArray stripped;
            for (const QJsonValue& nv : obj["notes"].toArray()) {
                const QJsonObject no = nv.toObject();
                stripped << QJsonObject{{"shot", no["shot"]}, {"from", no["from"]}, {"to", no["to"]},
                                        {"desc", no["desc"]}, {"tags", no["tags"]}};
            }
            obj["notes"] = stripped;
            CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
        }
        MediaIndex::clearMemoryCache();
        const QJsonObject legacyShot =
            run("index", {{"file", legacyClip}})["media"].toArray()[0].toObject()["shots"].toArray()[0].toObject();
        CHECK_EQ(legacyShot["desc"].toString(), QString("Altformat"));
        CHECK_EQ(legacyShot["tags"].toArray().size(), 1);
        CHECK(!legacyShot.contains("action_s") && !legacyShot.contains("who") && !legacyShot.contains("where"));
    }

    // motion_peak_s: generated clip that is still for 3 s and then moves -> peak >= 3.0 s; hidden once action_s is set
    {
        const QString motionClip = Check::makeMedia(
            dir.filePath("still_then_move.mp4"),
            {"-f", "lavfi", "-i", "color=c=0x202020:s=320x180:r=25:d=6", "-f", "lavfi", "-i",
             "color=c=white:s=100x100:r=25:d=6", "-filter_complex",
             "[0][1]overlay=x='10+max(0,t-3)*60':y=40:shortest=1[v]", "-map", "[v]", "-c:v", "libx264", "-pix_fmt",
             "yuv420p"});
        if (CHECK(!motionClip.isEmpty())) {
            const QJsonArray mShots = run("index", {{"file", motionClip}})["media"].toArray()[0].toObject()["shots"].toArray();
            if (CHECK_EQ(mShots.size(), 1)) {
                const QJsonObject s0 = mShots[0].toObject();
                CHECK(s0.contains("motion_peak_s"));
                const double peak = s0["motion_peak_s"].toDouble(-1);
                std::printf("still_then_move motion_peak_s=%.3f\n", peak);
                CHECK(peak >= 3.0 && peak <= 6.0);
                // Survives disk cache reload
                MediaIndex::clearMemoryCache();
                const QJsonObject s0Cached =
                    run("index", {{"file", motionClip}})["media"].toArray()[0].toObject()["shots"].toArray()[0].toObject();
                CHECK(std::abs(s0Cached["motion_peak_s"].toDouble(-1) - peak) < 1e-6);
                // Once action_s is set, motion_peak_s (the hint) is replaced by action_s
                run("index", {{"annotate", QJsonArray{QJsonObject{{"file", motionClip}, {"shot", 1}, {"action_s", 3.5}}}}});
                const QJsonObject s0Act =
                    run("index", {{"file", motionClip}})["media"].toArray()[0].toObject()["shots"].toArray()[0].toObject();
                CHECK(std::abs(s0Act["action_s"].toDouble() - 3.5) < 1e-6);
                CHECK(!s0Act.contains("motion_peak_s"));
                // Clearing action_s brings the measured hint back
                run("index", {{"annotate", QJsonArray{QJsonObject{{"file", motionClip}, {"shot", 1}, {"action_s", QJsonValue::Null}}}}});
                const QJsonObject s0Back =
                    run("index", {{"file", motionClip}})["media"].toArray()[0].toObject()["shots"].toArray()[0].toObject();
                CHECK(!s0Back.contains("action_s") && s0Back.contains("motion_peak_s"));
            }
        }
    }

    // Overflow past kSheetTiles (40): 3 undescribed copies * 6 shots = 18 shots; with frames:3 only 13 shots (39 tiles)
    // fit, sheet_left == 5, and sheet_offset:13 shows the remaining 5 shots (15 tiles)
    {
        const QString copy1 = dir.filePath("sheet_copy1.mp4");
        const QString copy2 = dir.filePath("sheet_copy2.mp4");
        const QString copy3 = dir.filePath("sheet_copy3.mp4");
        CHECK(QFile::copy(media, copy1));
        CHECK(QFile::copy(media, copy2));
        CHECK(QFile::copy(media, copy3));
        Cli::Context mcpPage1;
        mcpPage1.mcp = true;
        const QJsonObject p1 = run("index", {{"files", QJsonArray{copy1, copy2, copy3}}, {"frames", 3}}, &mcpPage1);
        CHECK_EQ(mcpPage1.images.size(), 1);
        CHECK_EQ(p1["sheet"].toArray().size(), 39);
        CHECK_EQ(p1["sheet_left"].toInt(), 5);
        Cli::Context mcpPage2;
        mcpPage2.mcp = true;
        const QJsonObject p2 =
            run("index", {{"files", QJsonArray{copy1, copy2, copy3}}, {"frames", 3}, {"sheet_offset", 13}}, &mcpPage2);
        CHECK_EQ(mcpPage2.images.size(), 1);
        CHECK_EQ(p2["sheet"].toArray().size(), 15);
        CHECK_EQ(p2["sheet_left"].toInt(), 0);
        // The first tile of page 2 is the 14th shot (file 3, shot 2)
        if (!p2["sheet"].toArray().isEmpty()) {
            const QJsonObject first2 = p2["sheet"].toArray()[0].toObject();
            CHECK_EQ(first2["file"].toString(), copy3);
            CHECK_EQ(first2["shot"].toInt(), 2);
        }
    }

    // Errors: an unknown shot, a missing file
    CHECK_EQ(run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 40}, {"desc", "x"}}}}})["failed"].toString(),
             QString("BAD_ARGUMENT"));
    CHECK_EQ(run("index", {{"file", dir.filePath("nope.mp4")}})["failed"].toString(), QString("NOT_FOUND"));

    // The MCP description stays short (every tool costs the AI context)
    const Cli::Command* cmd = Cli::find("index");
    if (CHECK(cmd)) {
        std::printf("index description %lld chars\n", static_cast<long long>(cmd->summary.size()));
        CHECK(cmd->summary.size() < 700);
        CHECK(cmd->params.size() <= 12);
        CHECK(cmd->summary.contains("motion_peak_s") && cmd->summary.contains("a hint, not the action"));
    }
    // YAMNet installed but failing on a file (the heuristics answered): the entry is found again, measured once
    {
        const QString clip = Check::makeMedia(dir.filePath("yamnet-fails.wav"), {"-f", "lavfi", "-i", "sine=f=500:d=3"});
        if (CHECK(!clip.isEmpty())) {
            MediaIndex::setWaysForTests(AudioEvents::wayKey("/m/yamnet.onnx"), AudioEvents::wayKey({}));
            const int before = eventCalls;
            CHECK(MediaIndex::build(clip, {}).has_value());
            CHECK_EQ(eventCalls, before + 1);
            CHECK(MediaIndex::cached(clip).has_value()); // in memory
            MediaIndex::clearMemoryCache();
            CHECK(MediaIndex::cached(clip).has_value()); // and on disk
            CHECK(MediaIndex::build(clip, {}).has_value());
            CHECK_EQ(eventCalls, before + 1); // not measured again
            // A heuristic entry made before YAMNet was installed is no answer of YAMNet: measured anew
            const QString older = Check::makeMedia(dir.filePath("before-yamnet.wav"), {"-f", "lavfi", "-i", "sine=f=600:d=3"});
            MediaIndex::setWaysForTests(AudioEvents::wayKey({}), {});
            CHECK(MediaIndex::build(older, {}).has_value());
            MediaIndex::setWaysForTests(AudioEvents::wayKey("/m/yamnet.onnx"), {});
            MediaIndex::clearMemoryCache();
            CHECK(!MediaIndex::cached(older).has_value());
            MediaIndex::setWaysForTests({}, {});
        }
    }
    MediaIndex::setEventSource({});

    // Cancelled (the app closes while the Media Pool builds the index): a sound-only file stops too, nothing is
    // cached (the audio part never asked, closing the app waited for the whole file)
    {
        const QString podcast = Check::makeMedia(dir.filePath("podcast.wav"), {"-f", "lavfi", "-i", "sine=f=300:d=60"});
        if (CHECK(!podcast.isEmpty())) {
            MediaIndex::Options o;
            int asked = 0;
            o.progress = [&asked](double) {
                ++asked;
                return false;
            };
            QString error;
            CHECK(!MediaIndex::build(podcast, o, &error).has_value());
            CHECK(asked > 0);
            CHECK(!MediaIndex::cached(podcast).has_value());
            CHECK(MediaIndex::build(podcast).has_value()); // not cancelled: built
        }
    }
    // Another schneidi writing shot notes at the same moment (two AIs describing shots): it read the notes, is busy,
    // writes back its version - this one waits for it, or the later writer drops the other's note
    {
        QDir().mkpath(MediaIndex::notesDir());
        QLockFile other(QDir(MediaIndex::notesDir()).filePath(".notes.lock"));
        other.setStaleLockTime(0);
        CHECK(other.tryLock(0));
        std::thread writer([&] {
            QHash<QString, QByteArray> read;
            for (const QFileInfo& fi : QDir(MediaIndex::notesDir()).entryInfoList({"*.json"}, QDir::Files)) {
                QFile f(fi.absoluteFilePath());
                if (f.open(QIODevice::ReadOnly)) read[fi.absoluteFilePath()] = f.readAll();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            for (auto it = read.cbegin(); it != read.cend(); ++it) {
                QFile f(it.key());
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(it.value());
            }
            other.unlock();
        });
        const QJsonObject r = run("index", {{"annotate", QJsonArray{QJsonObject{{"file", media}, {"shot", 1}, {"desc", "waited"}}}}});
        writer.join();
        CHECK_EQ(r["annotated"].toArray().size(), 1);
        bool kept = false;
        for (const MediaIndex::Note& n : MediaIndex::notes(media)) kept = kept || n.desc == "waited";
        CHECK(kept);
    }
    return Check::result();
}
