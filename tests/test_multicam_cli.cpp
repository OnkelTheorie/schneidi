// SPDX-License-Identifier: AGPL-3.0-only
// Multicam in schneidi-cli / MCP (docs/archiv/plan-0.8.md): edit ops multicam (sync start/in/marker/sound),
// source_marker, angle (cut/switch, by number or name, modes), angle_cuts (a list of switch points at once, e.g. from
// an AI that found the kills per POV), flatten, multicam_nudge, angle_name; info/timelines show angles; the sync
// command measures offsets of files without a project. Errors name the op/cut and save nothing.
#include "cli/Commands.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/SpeakerCuts.h"

#include "check.h"

#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTemporaryDir>
#include <QtEndian>

#include <cmath>

namespace {

QString g_path;

// `edit` answers with the whole timeline here (the tests look at the new clips in it)
QJsonObject run(const QString& name, const QJsonObject& raw0)
{
    QJsonObject raw = raw0;
    if (name == "edit") raw["full"] = true;
    const Cli::Command* cmd = Cli::find(name);
    if (!cmd) {
        qWarning() << "no command" << name;
        return {};
    }
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        qWarning().noquote() << "unexpected error" << e.code << e.message;
        return {{"error", e.code}, {"message", e.message}};
    }
}

QString errorOf(const QString& name, const QJsonObject& raw, QString* message = nullptr)
{
    try {
        const Cli::Command* cmd = Cli::find(name);
        if (!cmd) return "NO_COMMAND";
        Cli::Context ctx;
        cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (message) *message = e.message;
        return e.code;
    }
    return "none";
}

QJsonObject edit(const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); }
QString editError(const QString& ops, QString* message = nullptr)
{
    return errorOf("edit", {{"project", g_path}, {"ops", ops}}, message);
}

ProjectData saved()
{
    ProjectData d;
    QString error;
    ProjectFile::load(g_path, &d, &error);
    return d;
}

// Video track 1 of the saved project as "M<angle>[start-end]" (multicam) or the file's base name
QString v1()
{
    QString s;
    for (const Clip& c : saved().timeline.video.value(0).clips)
        s += QString("%1%2[%3-%4]")
                 .arg(s.isEmpty() ? "" : " ")
                 .arg(c.isMulticam() ? QString("M%1").arg(c.angle + 1) : QFileInfo(c.mediaPath).baseName())
                 .arg(c.start)
                 .arg(c.end());
    return s;
}

// Empty project with three POVs (not on disk: the ops here need only their lengths) and two markers. Stored absolute
// like the CLI makes the ops' paths (Windows: with the drive)
void writeProject()
{
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({Check::absPath("/x/pov1.mp4"), "pov1.mp4", 1000, true, true, false});
    p.addMedia({Check::absPath("/x/pov2.mp4"), "pov2.mp4", 1000, true, true, false});
    p.addMedia({Check::absPath("/x/pov3.mp4"), "pov3.mp4", 800, true, true, false});
    QString error;
    CHECK(ProjectFile::save(p.data(), g_path, &error));
}

QJsonObject multicamTimeline(const QJsonObject& result)
{
    for (const QJsonValue& t : result.value("timelines").toArray())
        if (t["multicam"].toBool()) return t.toObject();
    return {};
}

// ---- Creating ----

void testMulticamOpStartSyncCreatesAndPlaces()
{
    writeProject();
    const QJsonObject r = edit(R"([{"op":"multicam","name":"Match","sync":"start",
                                   "files":["/x/pov1.mp4","/x/pov2.mp4","/x/pov3.mp4"],"at":"2s"}])");
    CHECK_EQ(v1(), QString("M1[50-1050]"));
    const QJsonObject clip = r["timeline"]["tracks"][0]["clips"][0].toObject();
    CHECK_EQ(clip["kind"].toString(), QString("multicam"));
    CHECK_EQ(clip["angle"].toInt(), 1); // 1-based like the grid and the keys
    CHECK_EQ(clip["angle_name"].toString(), QString("pov1"));
    const QJsonObject mc = multicamTimeline(r);
    CHECK_EQ(mc["name"].toString(), QString("Match"));
    CHECK_EQ(clip["multicam"].toInt(), mc["id"].toInt());
    const QJsonArray angles = mc["angles"].toArray();
    if (!CHECK_EQ(angles.size(), 3)) return;
    CHECK_EQ(angles[2]["angle"].toInt(), 3);
    CHECK_EQ(angles[2]["files"][0]["path"].toString(), Check::absPath("/x/pov3.mp4"));
    CHECK_EQ(angles[2]["files"][0]["start"].toInt(), 0);
    // Not placed without `at`; a second multicam clip numbered on
    const QJsonObject r2 = edit(R"([{"op":"multicam","sync":"start","angles":[{"name":"A","files":["/x/pov1.mp4"]},
                                                                            {"name":"B","files":["/x/pov2.mp4"]}]}])");
    CHECK_EQ(v1(), QString("M1[50-1050]"));
    int multicams = 0;
    for (const QJsonValue& t : r2["timelines"].toArray()) multicams += t["multicam"].toBool();
    CHECK_EQ(multicams, 2);
}

void testSourceMarkerAndMarkerSync()
{
    writeProject();
    edit(R"([{"op":"source_marker","media":"/x/pov1.mp4","at":40},
             {"op":"source_marker","media":"/x/pov2.mp4","at":"0.4s"},
             {"op":"source_marker","media":"/x/pov2.mp4","at":500},
             {"op":"source_marker","media":"/x/pov2.mp4","at":500,"remove":true}])");
    const ProjectData d = saved();
    CHECK_EQ(d.media.value(0).markers, QVector<int>({40}));
    CHECK_EQ(d.media.value(1).markers, QVector<int>({10}));
    const QJsonObject info = run("info", {{"project", g_path}});
    CHECK_EQ(info["media"][1]["markers"].toArray().size(), 1);

    const QJsonObject r = edit(R"([{"op":"multicam","sync":"marker","angles":[{"name":"A","files":["/x/pov1.mp4"]},
                                   {"name":"B","files":["/x/pov2.mp4"]},{"name":"C","files":["/x/pov3.mp4"]}]}])");
    const QJsonArray angles = multicamTimeline(r)["angles"].toArray();
    if (!CHECK_EQ(angles.size(), 3)) return;
    CHECK_EQ(angles[0]["files"][0]["start"].toInt(), 0);
    CHECK_EQ(angles[1]["files"][0]["start"].toInt(), 30); // markers 40 and 10 line up
    CHECK(angles[1]["files"][0]["synced"].toBool());
    CHECK(!angles[2]["files"][0]["synced"].toBool());     // pov3 has no marker
    bool noted = false;
    for (const QJsonValue& n : r["notes"].toArray()) noted = noted || n.toString().contains("pov3");
    CHECK(noted); // the AI is told which angle is not synced

    CHECK_EQ(editError(R"([{"op":"source_marker","media":"/x/nope.mp4","at":1}])"), QString("NOT_FOUND"));
    CHECK_EQ(editError(R"([{"op":"source_marker","media":"/x/pov1.mp4","at":1000}])"), QString("BAD_ARGUMENT"));
}

// ---- Switching ----

void testAngleOpCutAndSwitch()
{
    writeProject();
    edit(R"([{"op":"multicam","sync":"start","at":0,"angles":[{"name":"Anna","files":["/x/pov1.mp4"]},
             {"name":"Ben","files":["/x/pov2.mp4"]},{"name":"Cem","files":["/x/pov3.mp4"]}]}])");
    edit(R"([{"op":"angle","at":300,"angle":2}])");
    CHECK_EQ(v1(), QString("M1[0-300] M2[300-1000]"));
    edit(R"([{"op":"angle","at":"16s","angle":"Cem"}])"); // by name, 16 s = frame 400
    CHECK_EQ(v1(), QString("M1[0-300] M2[300-400] M3[400-1000]"));
    edit(R"([{"op":"angle","at":350,"angle":1,"cut":false}])"); // switch the segment, no cut
    CHECK_EQ(v1(), QString("M1[0-300] M1[300-400] M3[400-1000]"));
    edit(R"([{"op":"angle","at":500,"angle":2,"mode":"video"}])");
    const ProjectData d = saved();
    CHECK_EQ(d.timeline.audio.value(0).clips.value(3).angle, 2); // the sound stayed Cem
    CHECK_EQ(d.timeline.video.value(0).clips.value(3).angle, 1);

    QString msg;
    CHECK_EQ(editError(R"([{"op":"angle","at":100,"angle":0}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"angle","at":100,"angle":9}])", &msg), QString("BAD_ARGUMENT"));
    CHECK(msg.contains("3")); // tells how many angles there are
    CHECK_EQ(editError(R"([{"op":"angle","at":100,"angle":"Dora"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"angle","at":100,"angle":1,"mode":"both_ways"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"angle","at":5000,"angle":1}])"), QString("NOT_FOUND")); // no multicam clip there
}

// add_track inside a multicam timeline puts the track on top (the angle table points at the tracks): that one gets
// the name, not the angle track at 'at'
void testAddNamedTrackInMulticam()
{
    writeProject();
    const QJsonObject r = edit(R"([{"op":"multicam","name":"Match","sync":"start",
                                   "files":["/x/pov1.mp4","/x/pov2.mp4"]}])");
    const int id = multicamTimeline(r)["id"].toInt();
    edit(QString(R"([{"op":"timeline","timeline":%1},{"op":"add_track","kind":"audio","at":"A1","name":"Laser"}])")
             .arg(id).toUtf8().constData());
    bool found = false;
    for (const Sequence& q : saved().sequences)
        if (q.id == id && CHECK(q.timeline.audio.size() >= 2)) {
            found = true;
            CHECK_EQ(q.timeline.audio.last().name, QString("Laser"));
            CHECK(q.timeline.audio.first().name != "Laser");
        }
    CHECK(found);
}

void testAngleCutsList()
{
    writeProject();
    edit(R"([{"op":"multicam","sync":"start","at":0,"angles":[{"name":"Anna","files":["/x/pov1.mp4"]},
             {"name":"Ben","files":["/x/pov2.mp4"]},{"name":"Cem","files":["/x/pov3.mp4"]}]}])");
    // Unsorted, mixed forms: applied in time order
    const QJsonObject r = edit(R"([{"op":"angle_cuts","cuts":[[300,"Cem"],{"at":"4s","angle":2},[600,1]]}])");
    CHECK_EQ(v1(), QString("M1[0-100] M2[100-300] M3[300-600] M1[600-1000]"));
    CHECK(r.contains("backup")); // one save for the whole list
    // A bad cut names its index; nothing of the list is applied
    const QString before = v1();
    QString msg;
    CHECK_EQ(editError(R"([{"op":"angle_cuts","cuts":[[700,2],[800,7]]}])", &msg), QString("BAD_ARGUMENT"));
    CHECK(msg.contains("cut 1"));
    CHECK_EQ(editError(R"([{"op":"angle_cuts","cuts":[[700,2],[700,3]]}])", &msg), QString("BAD_ARGUMENT")); // same frame twice
    CHECK_EQ(editError(R"([{"op":"angle_cuts","cuts":[]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"angle_cuts","cuts":[[700]]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(v1(), before);
    // Video only, for one given multicam clip
    const int id = saved().timeline.video.value(0).clips.value(0).id;
    edit(QString(R"([{"op":"angle_cuts","clip":%1,"mode":"video","cuts":[[50,3]]}])").arg(id));
    CHECK_EQ(v1(), QString("M1[0-50] M3[50-100] M2[100-300] M3[300-600] M1[600-1000]"));
    CHECK_EQ(saved().timeline.audio.value(0).clips.value(1).angle, 0);
}

void testFlattenNudgeAndAngleName()
{
    writeProject();
    const QJsonObject r = edit(R"([{"op":"multicam","name":"M","sync":"start","at":0,
                                   "files":["/x/pov1.mp4","/x/pov2.mp4"]},{"op":"angle","at":300,"angle":2}])");
    const int seq = multicamTimeline(r)["id"].toInt();
    // Rename and resync from outside (by id or name of the multicam clip)
    edit(QString(R"([{"op":"angle_name","timeline":%1,"angle":2,"name":"Ben"},
                     {"op":"multicam_nudge","timeline":"M","angle":"Ben","by":5}])").arg(seq));
    const ProjectData d = saved();
    for (const Sequence& s : d.sequences)
        if (s.id == seq) {
            CHECK_EQ(s.angles.value(1).name, QString("Ben"));
            CHECK_EQ(s.timeline.video.value(1).clips.value(0).start, 5);
        }
    CHECK_EQ(editError(R"([{"op":"multicam_nudge","timeline":"M","angle":3,"by":5}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"angle_name","timeline":"Timeline 1","angle":1,"name":"x"}])"), QString("BAD_ARGUMENT"));
    // Add an angle by hand (offset to the reference); the segments in the timeline stay
    edit(R"([{"op":"add_angle","timeline":"M","files":["/x/pov3.mp4"],"name":"Cara","offset":"0.4s"}])");
    for (const Sequence& s : saved().sequences)
        if (s.id == seq) {
            CHECK_EQ(s.angles.size(), 3);
            CHECK_EQ(s.angles.value(2).name, QString("Cara"));
            const int track = s.angles.value(2).videoTrack;
            if (CHECK(track >= 0)) CHECK_EQ(s.timeline.video.value(track).clips.value(0).start, 10); // 0.4 s at 25 fps
        }
    CHECK_EQ(editError(R"([{"op":"add_angle","timeline":"M"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"add_angle","timeline":"Timeline 1","files":["/x/pov3.mp4"],"offset":0}])"),
             QString("BAD_ARGUMENT"));

    // Flatten: normal media clips of the angles
    const int second = saved().timeline.video.value(0).clips.value(1).id;
    edit(QString(R"([{"op":"flatten","clips":[%1]}])").arg(second));
    CHECK_EQ(v1(), QString("M1[0-300] pov2[300-1000]"));
    CHECK_EQ(editError(R"([{"op":"flatten","clips":[999]}])"), QString("NOT_FOUND"));
    const int first = saved().timeline.video.value(0).clips.value(1).id; // the flattened (media) clip
    CHECK_EQ(editError(QString(R"([{"op":"flatten","clips":[%1]}])").arg(first)), QString("FAILED"));
}

void testMulticamErrors()
{
    writeProject();
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"start","files":["/x/nope.mp4"]}])"), QString("NOT_FOUND"));
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"start","files":[]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"start"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"clapper","files":["/x/pov1.mp4"]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"start","stream":-1,"files":["/x/pov1.mp4"]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(editError(R"([{"op":"multicam","sync":"start","angles":[{"name":"A"}]}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(saved().sequences.size(), 1);
    // The edit help describes every new op
    for (const char* op : {"multicam", "angle", "angle_cuts", "flatten", "multicam_nudge", "angle_name", "source_marker"})
        CHECK_EQ(errorOf("help", {{"command", "edit"}, {"op", op}}), QString("none"));
    CHECK(Cli::find("sync"));
}

// ---- Sound (decoding) ----

uint32_t hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

// Mono WAV with short noise bursts (each burst its own sound, same in every file) at the given times
bool burstWav(const QString& path, double length, const QVector<QPair<double, int>>& bursts, int seed)
{
    const int rate = 48000;
    std::vector<qint16> pcm(size_t(length * rate));
    for (size_t i = 0; i < pcm.size(); ++i) {
        double s = 0.005 * (double(hash(uint32_t(seed) * 977u + uint32_t(i))) / 2147483648.0 - 1.0);
        for (const auto& [t, kind] : bursts) {
            const double d = double(i) / rate - t;
            if (d >= 0 && d < 0.2)
                s += 0.5 * std::exp(-d / 0.04) * (double(hash(uint32_t(kind) * 7919u + uint32_t(d * rate))) / 2147483648.0 - 1.0);
        }
        pcm[i] = qint16(std::clamp(s, -1.0, 1.0) * 32767);
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const quint32 data = quint32(pcm.size() * 2);
    auto le32 = [&](quint32 v) { char b[4]; qToLittleEndian(v, b); f.write(b, 4); };
    auto le16 = [&](quint16 v) { char b[2]; qToLittleEndian(v, b); f.write(b, 2); };
    f.write("RIFF"); le32(36 + data); f.write("WAVEfmt "); le32(16); le16(1); le16(1); le32(rate); le32(rate * 2);
    le16(2); le16(16); f.write("data"); le32(data);
    for (qint16 v : pcm) le16(quint16(v));
    return true;
}

void testSyncCommandAndSoundSync(const QString& dir)
{
    if (!Check::haveFfmpeg()) return;
    // Shared bursts (round start, spike …) about 1.3 s apart, irregularly (a repeating pattern would be periodic
    // sound, which is "not found" on purpose); B started 1.6 s after A and has its own bursts too
    QVector<QPair<double, int>> shared, a, b;
    for (int k = 0; k < 14; ++k) shared << qMakePair(1.0 + 1.3 * k + 0.4 * (double(hash(uint32_t(k) + 99u)) / 4294967296.0), k + 1);
    for (const auto& [t, kind] : shared) {
        a << qMakePair(t, kind);
        if (t - 1.6 > 0) b << qMakePair(t - 1.6, kind);
    }
    for (int k = 0; k < 10; ++k) b << qMakePair(0.4 + 1.1 * k, 500 + k);
    const QString wa = dir + "/a.wav", wb = dir + "/b.wav";
    if (!CHECK(burstWav(wa, 20, a, 1) && burstWav(wb, 16, b, 2))) return;
    const QString va = Check::makeMedia(dir + "/povA.mp4", {"-f", "lavfi", "-i", "color=red:size=160x90:rate=25:duration=20", "-i", wa,
                                                            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                                                            "-c:a", "aac", "-shortest"});
    const QString vb = Check::makeMedia(dir + "/povB.mkv", {"-f", "lavfi", "-i", "color=blue:size=160x90:rate=25:duration=16", "-i", wb,
                                                            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                                                            "-c:a", "pcm_s16le", "-shortest"});
    const QString vc = Check::makeMedia(dir + "/mute.mp4", {"-f", "lavfi", "-i", "color=lime:size=160x90:rate=25:duration=5",
                                                            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!va.isEmpty() && !vb.isEmpty() && !vc.isEmpty())) return;

    const QJsonObject s = run("sync", {{"files", QJsonArray{va, vb, vc}}});
    const QJsonArray files = s["files"].toArray();
    CHECK_EQ(s["reference"].toString(), va);
    if (!CHECK_EQ(files.size(), 3)) return;
    CHECK(files[1]["found"].toBool());
    CHECK(std::abs(files[1]["offset_s"].toDouble() - 1.6) < 0.02);
    CHECK_EQ(files[1]["offset_frames"].toInt(), 40);
    CHECK(files[1]["confidence"].toDouble() > 0);
    CHECK(!files[2]["found"].toBool());
    CHECK_EQ(errorOf("sync", {{"files", QJsonArray{va}}}), QString("BAD_ARGUMENT")); // needs two files
    CHECK_EQ(errorOf("sync", {{"files", QJsonArray{va, dir + "/missing.mp4"}}}), QString("NOT_FOUND"));

    // multicam with sound sync imports the files and places B 40 frames after A; the silent file is reported
    QTemporaryDir pdir;
    g_path = pdir.filePath("sound.schneidi");
    CHECK(run("new", {{"project", g_path}}).contains("project"));
    const QJsonObject r = run("edit", {{"project", g_path},
                                       {"ops", QString(R"([{"op":"multicam","files":["%1","%2","%3"],"at":0}])").arg(va, vb, vc)}});
    const QJsonArray angles = multicamTimeline(r)["angles"].toArray();
    if (!CHECK_EQ(angles.size(), 3)) return;
    CHECK_EQ(angles[1]["files"][0]["start"].toInt() - angles[0]["files"][0]["start"].toInt(), 40);
    CHECK_EQ(angles[1]["files"][0]["via"].toString(), QString("sound"));
    CHECK(!angles[2]["files"][0]["synced"].toBool());
    bool noted = false;
    for (const QJsonValue& n : r["notes"].toArray()) noted = noted || n.toString().contains("mute.mp4");
    CHECK(noted);
}

} // namespace

// Multicam by speaker (0.27): the decision on levels alone, then the op on two recordings with a microphone each
void testSpeakerCuts(const QString& dir)
{
    // ---- decide: A speaks 0.5-5 s, B 5-10 s (A's voice is heard 18 dB lower in B's microphone), A again from
    // 10 s with a 0.6 s interjection of B at 12 s (shorter than a shot: no cut), both at once from 15 s ----
    {
        const double fps = 25;
        const int n = 20 * 25;
        std::vector<std::vector<float>> lv(3);
        lv[0].assign(n, 0.003f);
        lv[1].assign(n, 0.003f);
        // lv[2]: the wide camera has no sound of its own
        const auto on = [&](double t, double a, double b) { return t >= a && t < b; };
        for (int f = 0; f < n; ++f) {
            const double t = f / fps;
            const bool a = on(t, 0.5, 5) || on(t, 10, 20), b = on(t, 5, 10) || on(t, 12, 12.6) || on(t, 15, 20);
            if (a) lv[0][f] = 0.5f, lv[1][f] = std::max(lv[1][f], 0.06f);
            if (b) lv[1][f] = 0.5f, lv[0][f] = std::max(lv[0][f], 0.06f);
        }
        SpeakerCuts::Params p;
        p.fps = fps;
        QVector<SpeakerCuts::Cut> cuts = SpeakerCuts::decide(lv, p);
        // Without a wide angle: A, B (5 s less the 0.2 s lead), A; the interjection and "both" stay with A or B
        if (CHECK(cuts.size() >= 3)) {
            CHECK(cuts[0].frame == 0 && cuts[0].angle == 0);
            CHECK_EQ(cuts[1].angle, 1);
            CHECK(std::abs(cuts[1].frame - (125 - 5)) <= 3);
            CHECK_EQ(cuts[2].angle, 0);
            CHECK(std::abs(cuts[2].frame - (250 - 5)) <= 3);
        }
        for (int i = 1; i < cuts.size(); ++i) CHECK(cuts[i].frame - cuts[i - 1].frame >= 2 * 25 - 3); // min shot
        // With the wide angle: it takes "both at once"; the 0.5 s before A starts is too short for a wide shot
        p.wide = 2;
        cuts = SpeakerCuts::decide(lv, p);
        if (CHECK(!cuts.isEmpty())) {
            CHECK_EQ(cuts.first().angle, 0);
            CHECK_EQ(cuts.last().angle, 2);
            CHECK(std::abs(cuts.last().frame - (375 - 5)) <= 3);
        }
        // Nobody speaks: no cuts
        CHECK(SpeakerCuts::decide({std::vector<float>(n, 0.003f), std::vector<float>(n, 0.003f)}, {}).isEmpty());
        // ... also with a wide angle (it once cut the whole clip to the wide shot)
        SpeakerCuts::Params wideOnly;
        wideOnly.wide = 2;
        CHECK(SpeakerCuts::decide({std::vector<float>(n, 0.003f), std::vector<float>(n, 0.003f), {}}, wideOnly).isEmpty());
        // One person talks 90 % of the time: still found (the room floor is not their own voice)
        {
            const int m = 60 * 25;
            std::vector<float> guest(m, 0.003f), host(m, 0.003f);
            for (int f = 0; f < m; ++f) (f < 54 * 25 ? guest : host)[f] = f % 3 ? 0.4f : 0.3f;
            for (int f = 0; f < 54 * 25; ++f) host[f] = std::max(host[f], 0.02f); // the guest heard on the host's mic
            SpeakerCuts::Params pg;
            pg.fps = 25;
            const QVector<SpeakerCuts::Cut> monologue = SpeakerCuts::decide({guest, host}, pg);
            if (CHECK_EQ(monologue.size(), 2)) {
                CHECK_EQ(monologue[0].angle, 0);
                CHECK_EQ(monologue[1].angle, 1);
            }
        }
        // min_shot holds at 24 fps too (a block is 2 frames there, not 2.4)
        {
            const int m = 20 * 24;
            std::vector<float> a(m, 0.003f), b(m, 0.003f);
            for (int f = 0; f < m; ++f) ((f / 40) % 2 ? b : a)[f] = 0.4f; // a turn every 40 frames = 1.67 s
            SpeakerCuts::Params p24;
            p24.fps = 24;
            const QVector<SpeakerCuts::Cut> fast = SpeakerCuts::decide({a, b}, p24);
            CHECK_EQ(fast.size(), 1); // every turn shorter than 2 s: one shot
            // Turns of 2.5 s (60 frames) are cut, each at least min_shot apart
            std::vector<float> c(m, 0.003f), d(m, 0.003f);
            for (int f = 0; f < m; ++f) ((f / 60) % 2 ? d : c)[f] = 0.4f;
            const QVector<SpeakerCuts::Cut> turns = SpeakerCuts::decide({c, d}, p24);
            CHECK(turns.size() >= 6);
            for (int i = 1; i < turns.size(); ++i) CHECK(turns[i].frame - turns[i - 1].frame >= 48 - 5);
        }
        // Noise-gated microphones: exact zeros between turns are their room, the voices are still found
        {
            const int m = 40 * 25;
            std::vector<float> a(m, 0.0f), b(m, 0.0f);
            for (int f = 0; f < m; ++f) ((f / 250) % 2 ? b : a)[f] = f % 2 ? 0.35f : 0.15f;
            SpeakerCuts::Params pg;
            pg.fps = 25;
            const QVector<SpeakerCuts::Cut> gated = SpeakerCuts::decide({a, b}, pg);
            if (CHECK_EQ(gated.size(), 4)) CHECK(gated[0].angle == 0 && gated[1].angle == 1 && gated[2].angle == 0);
        }
        // An angle with a 30 s gap of zeros between its files, next to an ungated mic: its bleed does not win
        {
            const int m = 300 * 25;
            std::vector<float> a(m, 0.0018f), b(m, 0.0018f); // room about -55 dB
            for (int f = 0; f < m; ++f) {
                const bool gap = f >= 100 * 25 && f < 130 * 25, aTurn = (f / (20 * 25)) % 2 == 0;
                if (gap) a[f] = 0.0f;
                if (aTurn && !gap) a[f] = 0.18f, b[f] = 0.0056f; // A -15 dB, its bleed on B -45 dB
                if (!aTurn) b[f] = 0.18f, a[f] = gap ? 0.0f : 0.0056f;
            }
            SpeakerCuts::Params pg;
            pg.fps = 25;
            const QVector<SpeakerCuts::Cut> gap = SpeakerCuts::decide({a, b}, pg);
            int bShots = 0;
            for (const SpeakerCuts::Cut& c : gap) bShots += c.angle == 1;
            CHECK(bShots >= 6); // B is shown in its turns (7 turns of 20 s), not drowned by A's bleed
        }
        // A recording that starts 4 s late (zero there): its floor is its room, not the digital silence
        {
            const int m = 60 * 25;
            std::vector<float> a(m, 0.003f), b(m, 0.003f);
            for (int f = 0; f < 4 * 25; ++f) a[f] = 0.0f;
            for (int f = 0; f < m; ++f) {
                const bool bTalks = f < 20 * 25 || f >= 40 * 25;
                (bTalks ? b : a)[f] = 0.2f;
                if (f >= 4 * 25) (bTalks ? a : b)[f] = std::max((bTalks ? a : b)[f], 0.006f); // bleed
            }
            SpeakerCuts::Params ps;
            ps.fps = 25;
            const QVector<SpeakerCuts::Cut> late = SpeakerCuts::decide({a, b}, ps);
            if (CHECK_EQ(late.size(), 3)) CHECK(late[0].angle == 1 && late[1].angle == 0 && late[2].angle == 1);
        }
    }

    // ---- the op: two recordings in sync (start), each with its person's microphone ----
    if (!Check::haveFfmpeg()) return;
    const auto voice = [](double hz, const QString& when) {
        return QString("0.4*sin(2*PI*%1*t)*(%2)+0.003*(random(0)-0.5)").arg(hz).arg(when);
    };
    const QString onA = "between(t,0.5,5)+between(t,10,14)", onB = "between(t,5,10)";
    const auto make = [&](const QString& path, const QString& color, const QString& expr) {
        return Check::makeMedia(path, {"-f", "lavfi", "-i", QString("color=%1:size=160x90:rate=25:duration=15").arg(color),
                                       "-f", "lavfi", "-i", QString("aevalsrc='%1':s=48000:d=15").arg(expr), "-c:v",
                                       "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "pcm_s16le",
                                       "-shortest"});
    };
    // Each microphone hears the other person 20 dB lower
    const QString va = make(dir + "/talkA.mkv", "red", voice(300, onA) + "+" + voice(450, onB).replace("0.4*", "0.04*"));
    const QString vb = make(dir + "/talkB.mkv", "blue", voice(450, onB) + "+" + voice(300, onA).replace("0.4*", "0.04*"));
    if (!CHECK(!va.isEmpty() && !vb.isEmpty())) return;
    QTemporaryDir pdir;
    g_path = pdir.filePath("talk.schneidi");
    CHECK(run("new", {{"project", g_path}, {"fps", 25}}).contains("project"));
    edit(QString(R"([{"op":"multicam","name":"Talk","sync":"start","files":["%1","%2"],"at":0}])").arg(va, vb));
    const QJsonObject r = edit(R"([{"op":"speaker_cuts"}])");
    CHECK(QJsonDocument(r["notes"].toArray()).toJson().contains("speaker_cuts: 3 shots"));
    const QString shots = v1();
    std::printf("       speaker_cuts: %s\n", qPrintable(shots));
    // A at 0, B a little before 5 s (125), A a little before 10 s (250): the 0.2 s lead, a few frames of smoothing
    const ProjectData d = saved();
    QVector<QPair<int, int>> got;
    for (const Clip& c : d.timeline.video.value(0).clips)
        if (c.isMulticam()) got << QPair<int, int>{c.start, c.angle};
    if (CHECK_EQ(got.size(), 3)) {
        CHECK(got[0] == (QPair<int, int>{0, 0}));
        CHECK(got[1].second == 1 && std::abs(got[1].first - 120) <= 4);
        CHECK(got[2].second == 0 && std::abs(got[2].first - 245) <= 4);
    }
    // The sound stays on one angle (mode video: the audio segments are cut too but keep their angle)
    QSet<int> audioAngles;
    for (const Clip& c : d.timeline.audio.value(0).clips)
        if (c.isMulticam()) audioAngles.insert(c.angle);
    CHECK_EQ(audioAngles.size(), 1);
    // An unknown wide angle is refused
    QString message;
    CHECK_EQ(editError(R"([{"op":"speaker_cuts","wide":"Talk-9"}])", &message), QString("BAD_ARGUMENT"));

    // Only from 4 s to 8 s: B from ~4.8 s, and at 8 s the angle that was there (A) comes back; after 8 s nothing changes
    QTemporaryDir rdir;
    g_path = rdir.filePath("range.schneidi");
    CHECK(run("new", {{"project", g_path}, {"fps", 25}}).contains("project"));
    edit(QString(R"([{"op":"multicam","name":"Talk","sync":"start","files":["%1","%2"],"at":0}])").arg(va, vb));
    edit(R"([{"op":"speaker_cuts","from":"4s","to":"8s"}])");
    QVector<QPair<int, int>> ranged;
    for (const Clip& c : saved().timeline.video.value(0).clips)
        if (c.isMulticam()) ranged << QPair<int, int>{c.start, c.angle};
    if (!CHECK_EQ(ranged.size(), 3)) std::printf("       ranged: %s\n", qPrintable(v1()));
    else {
        CHECK(ranged[0] == (QPair<int, int>{0, 0}));
        CHECK(ranged[1].second == 1 && std::abs(ranged[1].first - 120) <= 4);
        CHECK(ranged[2] == (QPair<int, int>{200, 0}));
    }

    // mode both on an already cut clip, only 4 s to 8 s: picture and sound get A there, and at 8 s both come back to
    // B (the right pieces of the first run have new links; the sound once kept A after 8 s)
    {
        QTemporaryDir bdir;
        const QString keep = g_path;
        g_path = bdir.filePath("both.schneidi");
        CHECK(run("new", {{"project", g_path}, {"fps", 25}}).contains("project"));
        edit(QString(R"([{"op":"multicam","name":"Talk","sync":"start","files":["%1","%2"],"at":0}])").arg(va, vb));
        edit(R"([{"op":"speaker_cuts","mode":"both"}])");
        edit(R"([{"op":"speaker_cuts","mode":"both","min_shot":"20s","from":"4s","to":"8s"}])");
        const ProjectData bd = saved();
        const auto angleAt = [](const Track& t, int f) {
            for (const Clip& c : t.clips)
                if (c.isMulticam() && c.start <= f && f < c.end()) return c.angle;
            return -1;
        };
        CHECK_EQ(angleAt(bd.timeline.video.value(0), 150), 0);
        CHECK_EQ(angleAt(bd.timeline.audio.value(0), 150), 0);
        CHECK_EQ(angleAt(bd.timeline.video.value(0), 210), 1);
        CHECK_EQ(angleAt(bd.timeline.audio.value(0), 210), 1);
        g_path = keep;
    }

    // Run again with a long min_shot (one shot: A all through): every segment of the first run goes back to A
    edit(R"([{"op":"speaker_cuts","min_shot":"20s"}])");
    {
        QSet<int> angles;
        for (const Clip& c : saved().timeline.video.value(0).clips)
            if (c.isMulticam()) angles.insert(c.angle);
        if (!CHECK(angles == QSet<int>{0})) std::printf("       rerun: %s\n", qPrintable(v1()));
    }

    // mode audio: the sound follows the speaker (A, B, A), the picture stays
    QTemporaryDir adir;
    g_path = adir.filePath("audio.schneidi");
    CHECK(run("new", {{"project", g_path}, {"fps", 25}}).contains("project"));
    edit(QString(R"([{"op":"multicam","name":"Talk","sync":"start","files":["%1","%2"],"at":0}])").arg(va, vb));
    edit(R"([{"op":"speaker_cuts","mode":"audio"}])");
    {
        const ProjectData ad = saved();
        QVector<int> soundAngles, pictureAngles;
        for (const Clip& c : ad.timeline.audio.value(0).clips)
            if (c.isMulticam()) soundAngles << c.angle;
        for (const Clip& c : ad.timeline.video.value(0).clips)
            if (c.isMulticam()) pictureAngles << c.angle;
        CHECK(soundAngles == (QVector<int>{0, 1, 0}));
        CHECK(QSet<int>(pictureAngles.begin(), pictureAngles.end()).size() == 1);
    }
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("multicam-cli");
    QTemporaryDir dir;
    g_path = dir.filePath("t.schneidi");

    testMulticamOpStartSyncCreatesAndPlaces();
    testSourceMarkerAndMarkerSync();
    testAngleOpCutAndSwitch();
    testAddNamedTrackInMulticam();
    testAngleCutsList();
    testFlattenNudgeAndAngleName();
    testMulticamErrors();
    Check::initEngine();
    testSyncCommandAndSoundSync(dir.path());
    testSpeakerCuts(dir.path());
    return Check::result();
}
