// SPDX-License-Identifier: AGPL-3.0-only
// `render` measures the sound of the file it wrote (the encoder overshoots what `check` measures on the mix):
// true_peak_db and integrated_lufs in the answer equal `loudness` on the file, true_peak_hint says what to do above
// -1 dBTP and following it helps; audio only, lossless, a file without sound, and the measuring itself.
#include "check.h"

#include "cli/Commands.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <ctime>

namespace {

QJsonObject run(const QString& name, const QJsonObject& args)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, args), ctx);
    } catch (const Cli::Error& e) {
        std::printf("  %s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return {{"failed", e.code}};
    }
}

// Stereo WAV (16 bit, 48 kHz) of noise pushed into the ceiling: dense, clipped sound, which lossy codecs overshoot
// tail > 0: silence, but for the last two samples at this level
bool noiseWav(const QString& path, double seconds, double drive, double tail = 0)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const quint32 frames = quint32(seconds * 48000), bytes = frames * 4;
    QDataStream s(&f);
    s.setByteOrder(QDataStream::LittleEndian);
    f.write("RIFF");
    s << quint32(36 + bytes);
    f.write("WAVEfmt ");
    s << quint32(16) << quint16(1) << quint16(2) << quint32(48000) << quint32(48000 * 4) << quint16(4) << quint16(16);
    f.write("data");
    s << bytes;
    quint32 r = 1;
    for (quint32 i = 0; i < frames * 2; ++i) {
        r = r * 1664525u + 1013904223u;
        const double v = (double(r >> 8) / double(1 << 23) - 1.0) * drive;
        s << (tail > 0 ? qint16(i >= frames * 2 - 4 ? tail * 32768 : 0)
                       : qint16(std::lround(std::clamp(v, -1.0, 1.0) * 32000)));
    }
    return s.status() == QDataStream::Ok;
}

QString project(const QString& dir, const QString& name, const QString& wav, double volumeDb, bool limiter,
                const QString& second = {}) // one more file at the same time
{
    Project p;
    ProjectData d;
    d.format = {320, 180, {25, 1}};
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({wav, "noise.wav", 100, false, true, false});
    p.edit("setup", [&](Timeline& tl) {
        Clip c;
        c.id = p.newClipId();
        c.mediaPath = wav;
        c.out = 99; // 4 s
        c.volumeDb = volumeDb;
        tl.audio[0].clips << c;
        if (!second.isEmpty()) {
            TimelineOps::ensureTracks(tl, TrackKind::Audio, 2);
            c.id = p.newClipId();
            c.mediaPath = second;
            tl.audio[1].clips << c;
        }
        tl.masterLimiter = limiter;
    });
    const QString path = dir + "/" + name;
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    return path;
}

// The answer's hint applied as it stands: its list of ops, or a single one
bool applyHint(const QString& project, const QJsonObject& r)
{
    const QString hint = r["true_peak_hint"].toString();
    const bool list = hint.contains('[');
    const qsizetype open = hint.indexOf(list ? '[' : '{'), close = hint.lastIndexOf(list ? ']' : '}');
    if (open < 0 || close < open) return false;
    const QString ops = hint.mid(open, close - open + 1);
    return !run("edit", {{"project", project}, {"ops", list ? ops : "[" + ops + "]"}}).contains("failed");
}

// Renders over the limit, applies the hint and renders again: under it, and not by far
void checkHint(const char* what, const QString& project, const QJsonObject& args)
{
    QJsonObject r = run("render", args);
    const double over = r["true_peak_db"].toDouble(-99);
    CHECK(over > -1.0);
    CHECK(applyHint(project, r));
    r = run("render", args);
    std::printf("  %s: %.1f dBTP, after the hint %.1f\n", what, over, r["true_peak_db"].toDouble(-99));
    CHECK(r["true_peak_db"].isDouble() && r["true_peak_db"].toDouble() <= -1.0 && r["true_peak_db"].toDouble() > -8);
    CHECK(!r.contains("true_peak_hint"));
}

bool near(double a, double b, double tol) { return std::abs(a - b) <= tol; }

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("render-loudness");
    QTemporaryDir dir;
    const QString wav = dir.filePath("noise.wav");
    if (!CHECK(dir.isValid()) || !CHECK(noiseWav(wav, 4, 3))) return Check::result();

    // The limiter holds the mix at -1.2 dBTP, AAC goes over it: the answer has the file's own peak and the hint
    const QString loud = project(dir.path(), "loud.schneidi", wav, 0, true);
    const QString mp4 = dir.filePath("loud.mp4");
    const QJsonObject args{{"project", loud}, {"out", mp4}, {"encoder", "software"}, {"audio_bitrate", 96}, {"overwrite", true}};
    QJsonObject r = run("render", args);
    CHECK(!r.contains("failed"));
    const double mix = run("loudness", {{"source", loud}})["loudness"].toObject()["true_peak_db"].toDouble();
    const QJsonObject file = run("loudness", {{"source", mp4}})["loudness"].toObject();
    CHECK(mix <= -1.0 && file["true_peak_db"].toDouble() > -1.0); // the material does overshoot
    if (CHECK(r["true_peak_db"].isDouble() && r["integrated_lufs"].isDouble())) {
        CHECK(near(r["true_peak_db"].toDouble(), file["true_peak_db"].toDouble(), 0.051));
        CHECK(near(r["integrated_lufs"].toDouble(), file["integrated_lufs"].toDouble(), 0.051));
    }
    const QString hint = r["true_peak_hint"].toString();
    std::printf("  mix %.1f dBTP, file %.1f, answer %.1f: %s\n", mix, file["true_peak_db"].toDouble(),
                r["true_peak_db"].toDouble(), qPrintable(hint));
    CHECK(hint.contains("-1 dBTP") && hint.contains("limiter_db"));
    checkHint("limiter on", loud, args);

    // Without the limiter: audio only, lossless and lossy
    const QString open2 = project(dir.path(), "open.schneidi", wav, 0, false);
    checkHint("limiter off, WAV", open2, {{"project", open2}, {"out", dir.filePath("open.wav")}, {"format", "wav"}, {"overwrite", true}});
    // The mix itself well under the limit, only the encoder goes over it: a usual ceiling would not touch the mix
    for (const bool limiter : {false, true}) {
        const QString low = project(dir.path(), limiter ? "low1.schneidi" : "low0.schneidi", wav, -8.5, limiter);
        const double before = run("loudness", {{"source", low}})["loudness"].toObject()["true_peak_db"].toDouble();
        CHECK(before < -2.0);
        checkHint("mix under the limit, AAC", low, {{"project", low}, {"out", dir.filePath("low.m4a")}, {"format", "aac"},
                                                    {"audio_bitrate", 96}, {"overwrite", true}});
    }
    // Another timeline than the open one: the hint's ops change that one
    {
        const QString two = project(dir.path(), "two.schneidi", wav, 0, false);
        run("edit", {{"project", two}, {"ops", R"([{"op":"duplicate_timeline","name":"Second","switch":false}])"}});
        const QJsonArray timelines = run("info", {{"project", two}})["timelines"].toArray();
        if (CHECK_EQ(timelines.size(), 2)) {
            QString other;
            for (const QJsonValue& t : timelines)
                if (!t["open"].toBool()) other = t["name"].toString();
            CHECK(!other.isEmpty());
            checkHint("another timeline", two, {{"project", two}, {"timeline", other}, {"out", dir.filePath("two.wav")},
                                                {"format", "wav"}, {"overwrite", true}});
        }
    }

    // A source is missing: the mix cannot be measured as a whole, the hint has no ops with a made-up ceiling
    {
        const QString gone = dir.filePath("gone.wav");
        const QString part = project(dir.path(), "part.schneidi", wav, 0, false, gone);
        r = run("render", {{"project", part}, {"out", dir.filePath("part.wav")}, {"format", "wav"}, {"allow_missing", true}});
        CHECK(r["true_peak_db"].toDouble(-99) > -1);
        CHECK(!r["true_peak_hint"].toString().isEmpty() && !r["true_peak_hint"].toString().contains("limiter_db"));
    }

    // Quiet sound: the value, no hint
    const QString quiet = project(dir.path(), "quiet.schneidi", wav, -20, true);
    r = run("render", {{"project", quiet}, {"out", dir.filePath("quiet.mp4")}, {"encoder", "software"}});
    CHECK(r["true_peak_db"].isDouble() && r["true_peak_db"].toDouble() < -10 && !r.contains("true_peak_hint"));

    // Nothing to measure: no keys, no failure
    r = run("render", {{"project", quiet}, {"out", dir.filePath("quiet.gif")}, {"format", "gif"}, {"to", "1s"}});
    CHECK(!r.contains("failed") && !r.contains("true_peak_db") && !r.contains("integrated_lufs"));

    // Measuring is cheap (processor time, so other programs do not count; the limit is far off for slow machines)
    const QString minute = dir.filePath("minute.wav"), aac = dir.filePath("minute.m4a");
    CHECK(noiseWav(minute, 60, 1));
    if (Check::haveFfmpeg() && !Check::makeMedia(aac, {"-i", minute, "-c:a", "aac", "-b:a", "192k"}).isEmpty()) {
        const std::clock_t t = std::clock();
        const auto l = AudioAnalysis::fileLoudness(aac);
        const double s = double(std::clock() - t) / CLOCKS_PER_SEC;
        std::printf("  60 s of stereo AAC measured in %.2f s of processor time\n", s);
        CHECK(l && l->truePeakDb > -3 && s < 10);
    }
    // The peak between the last samples counts (the filter runs out after them)
    const QString tail = dir.filePath("tail.wav");
    CHECK(noiseWav(tail, 1, 0, 0.8));
    const auto end = AudioAnalysis::fileLoudness(tail);
    if (CHECK(end)) CHECK(end->truePeakDb > -0.5);
    // A damaged file: no value rather than one of a part of it
    if (QFile f(aac); CHECK(f.open(QIODevice::ReadWrite)) && CHECK(f.size() > 200000)) {
        f.seek(f.size() / 2);
        f.write(QByteArray(20000, '\xff'));
        f.close();
        CHECK(!AudioAnalysis::fileLoudness(aac));
    }
    CHECK(!AudioAnalysis::fileLoudness(aac, 5) && !AudioAnalysis::fileLoudness(dir.filePath("none.mp4")));
    CHECK(!AudioAnalysis::fileLoudness(minute, 0, [](double p) { return p < 0.5; })); // canceled
    return Check::result();
}
