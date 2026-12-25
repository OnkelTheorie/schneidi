// SPDX-License-Identifier: AGPL-3.0-only
// Export leaves out an empty start (RenderSettings::keepEmptyStart off, the default): a timeline whose first clip starts
// at 1 s exports from that clip - as long as its content, the first frame is the clip's first, the sound in sync (a
// click at a known spot), subtitles and chapters shifted along. Kept (the option on) = as before, black start; an In/Out
// range stays untouched. The size plan and the export check use the same start; the CLI's render has
// keep_empty_start and answers skipped_start_s; the Deliver page shows a note while it applies.
// The source shows its frame number as its brightness (frame n: luma 40 + 4 n), the click is a 40 ms tone at 0.8 s.

#include "check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/RenderJob.h"
#include "core/TimelineOps.h"
#include "engine/Exporter.h"
#include "engine/RenderQueue.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <clocale>
#include <cmath>
#include <cstdio>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {

const ProjectFormat kFmt{64, 64, {25, 1}};
constexpr int kFrames = 50; // the source: 2 s
constexpr int kStart = 25;  // the clip starts at 1 s

bool render(const Timeline& tl, const ExportSettings& s, QVector<Chapters::Chapter>* chapters = nullptr)
{
    Exporter ex;
    QEventLoop loop;
    bool ok = false;
    QString message;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString& msg) {
        ok = success;
        message = msg;
        loop.quit();
    });
    QString error;
    if (!ex.start(tl, s, &error)) {
        std::printf("       %s\n", qPrintable(error));
        return false;
    }
    QTimer::singleShot(60000, &loop, &QEventLoop::quit);
    loop.exec();
    if (!ok) std::printf("       %s: %s\n", qPrintable(s.path), qPrintable(message.isEmpty() ? "timeout" : message));
    if (chapters) *chapters = ex.chapters();
    return ok;
}

QByteArray decode(const QString& path, bool video)
{
    QProcess p;
    QStringList args{"-v", "error", "-i", path, "-map", video ? "0:v:0" : "0:a:0"};
    if (video) args << "-f" << "rawvideo" << "-pix_fmt" << "yuv420p";
    else args << "-f" << "s16le" << "-ac" << "1" << "-ar" << "48000";
    args << "-";
    p.start("ffmpeg", args);
    p.waitForFinished(60000);
    return p.readAllStandardOutput();
}

QVector<double> lumas(const QByteArray& yuv, int pixels)
{
    QVector<double> out;
    for (qsizetype at = 0; at + pixels * 3 / 2 <= yuv.size(); at += pixels * 3 / 2) {
        double sum = 0;
        for (int i = 0; i < pixels; ++i) sum += uint8_t(yuv[at + i]);
        out << sum / pixels;
    }
    return out;
}

qsizetype firstLoud(const QByteArray& pcm)
{
    const auto* s = reinterpret_cast<const int16_t*>(pcm.constData());
    for (qsizetype i = 0; i < pcm.size() / 2; ++i)
        if (std::abs(int(s[i])) > 8000) return i;
    return -1;
}

ProjectData makeProject(const QString& media)
{
    ProjectData d;
    d.format = kFmt;
    Timeline& tl = d.timeline;
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    TimelineOps::ensureTracks(tl, TrackKind::Audio, 1);
    Clip v;
    v.id = 1;
    v.mediaPath = media;
    v.start = kStart;
    v.in = 0;
    v.out = kFrames - 1;
    v.linkId = 1;
    Clip a = v;
    a.id = 2;
    tl.video[0].clips << v;
    tl.audio[0].clips << a;
    SubtitleTrack st;
    SubtitleCue cue;
    cue.id = 3;
    cue.start = 35; // 0.4 s into the exported file
    cue.end = 45;
    cue.text = "Hallo";
    st.cues << cue;
    tl.subtitles << st;
    tl.markers = {40};
    tl.markerNames.insert(40, "Mitte"); // a chapter at 0.6 s of the file
    d.lastClipId = 3;
    d.lastLinkId = 1;
    return d;
}

QStringList checksOf(const QJsonObject& result)
{
    QStringList out;
    for (const QJsonValue& v : result["issues"].toArray()) out << v["check"].toString();
    return out;
}

QStringList blackAtStart(const QJsonObject& result)
{
    QStringList out;
    for (const QJsonValue& v : result["issues"].toArray())
        if (v["check"].toString() == "black") out << v["message"].toString();
    return out;
}

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("       %s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
        return {};
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("skip_empty_start");
    std::setlocale(LC_NUMERIC, "C");

    // --- Settings: off by default (the empty start is left out), saved only when kept, not part of a preset's output
    {
        RenderSettings s;
        CHECK(!s.keepEmptyStart);
        CHECK(!s.toJson().contains("keepEmptyStart"));
        s.keepEmptyStart = true;
        CHECK_EQ(s.toJson().value("keepEmptyStart").toBool(), true);
        CHECK(RenderSettings::fromJson(s.toJson()).keepEmptyStart);
        CHECK(!RenderSettings::fromJson(QJsonObject{}).keepEmptyStart); // older files: left out (the new default)
    }

    // --- The empty start of a timeline: the first clip or subtitle (TimelineOps::leadGap, like the hatched start)
    {
        const ProjectData d = makeProject("/x/a.mkv");
        CHECK_EQ(TimelineOps::leadGap(d.timeline), kStart);
        Timeline tl = d.timeline;
        tl.subtitles[0].cues[0].start = 10;
        CHECK_EQ(TimelineOps::leadGap(tl), 10); // a subtitle before the first clip is not cut off
        CHECK_EQ(TimelineOps::leadGap(Timeline{}), 0);
        // Export counts only what is seen or heard: a disabled clip, a hidden or muted track, a disabled subtitle
        // track at 0 does not keep the black start (the timeline's hatching still counts them)
        Timeline off = d.timeline;
        Clip early;
        early.id = 900;
        early.start = 0;
        early.out = 5;
        early.enabled = false;
        off.video[0].clips.prepend(early);
        CHECK_EQ(TimelineOps::leadGap(off), 0);
        CHECK_EQ(TimelineOps::leadGap(off, true), kStart);
        off.video[0].clips[0].enabled = true;
        off.video[0].hidden = true;
        CHECK_EQ(TimelineOps::leadGap(off, true) > 0, true);
        // An adjustment clip alone shows nothing
        Timeline look = d.timeline;
        Clip layer;
        layer.id = 901;
        layer.kind = ClipKind::Adjustment;
        layer.out = kStart + 20;
        Track above;
        above.clips = {layer};
        look.video.append(above);
        CHECK_EQ(TimelineOps::leadGap(look), 0);
        CHECK_EQ(TimelineOps::leadGap(look, true), kStart);
        Timeline subs = d.timeline;
        subs.subtitles[0].cues[0].start = 0;
        subs.subtitles[0].enabled = false;
        CHECK_EQ(TimelineOps::leadGap(subs), 0);
        CHECK_EQ(TimelineOps::leadGap(subs, true), kStart);
    }

    // --- Range of a job: whole timeline from the first clip; kept = from 0; In/Out untouched
    {
        Project p;
        p.load(makeProject("/x/a.mkv"));
        const Timeline tl = p.renderTimeline();
        RenderJob job;
        job.path = "/tmp/out.mkv";
        job.settings.format = "h264";
        job.settings.encoder = VideoEncoder::Software;
        CHECK_EQ(RenderQueue::skippedStart(job, tl), kStart);
        CHECK_EQ(RenderQueue::range(job, tl), (std::pair<int, int>(kStart, kStart + kFrames)));
        CHECK_EQ(RenderQueue::exportSettings(job, p).from, kStart);
        job.settings.keepEmptyStart = true;
        CHECK_EQ(RenderQueue::skippedStart(job, tl), 0);
        CHECK_EQ(RenderQueue::range(job, tl), (std::pair<int, int>(0, kStart + kFrames)));
        CHECK_EQ(RenderQueue::exportSettings(job, p).from, 0);
        job.settings.keepEmptyStart = false;
        job.inOut = true;
        job.from = 10;
        job.to = 59;
        CHECK_EQ(RenderQueue::skippedStart(job, tl), 0);
        CHECK_EQ(RenderQueue::exportSettings(job, p).from, 10);
        CHECK_EQ(RenderQueue::range(job, tl), (std::pair<int, int>(10, 60)));
        // The size limit plans for the length that is exported
        job.inOut = false;
        job.settings.maxMb = 5;
        CHECK(std::abs(RenderQueue::sizePlan(job, p).seconds - 2.0) < 1e-6);
        job.settings.keepEmptyStart = true;
        CHECK(std::abs(RenderQueue::sizePlan(job, p).seconds - 3.0) < 1e-6);
    }

    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    if (!avcodec_find_encoder_by_name("ffv1")) {
        std::printf("skipped: no ffv1 encoder in this FFmpeg\n");
        return Check::result();
    }
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString media =
        Check::makeMedia(tmp.filePath("count.mkv"),
                         {"-f", "lavfi", "-i", "nullsrc=s=64x64:r=25:d=2,format=yuv420p,geq=lum='40+4*N':cb=128:cr=128",
                          "-f", "lavfi", "-i", "aevalsrc='0.9*sin(2*PI*1000*t)*between(t,0.8,0.84)':s=48000:d=2",
                          "-c:v", "ffv1", "-c:a", "pcm_s16le", "-color_range", "tv", "-colorspace", "bt709",
                          "-color_primaries", "bt709", "-color_trc", "bt709"});
    if (!CHECK(!media.isEmpty())) return Check::result();
    Check::initEngine();

    Project p;
    p.load(makeProject(media));
    // --- Export through the queue's settings (lossless here): picture, sound, subtitles and chapters from the clip
    const auto exportJob = [&](const QString& name, bool keep, int* frames, double* clickS, QString* srt,
                               QVector<Chapters::Chapter>* chapters, double* firstLuma) {
        RenderJob job;
        job.path = tmp.filePath(name + ".mkv");
        job.settings.format = "h264";
        job.settings.encoder = VideoEncoder::Software;
        job.settings.subtitles = RenderSettings::SrtFile;
        job.settings.keepEmptyStart = keep;
        ExportSettings s = RenderQueue::exportSettings(job, p);
        s.videoCodec = "ffv1";
        s.softwareCodec.clear();
        s.pixFmt = "yuv420p";
        s.crf = 0;
        s.audioCodec = "pcm_s16le";
        s.smartRender = false;
        if (!CHECK(render(p.renderTimeline(), s, chapters))) return;
        const QVector<double> y = lumas(decode(s.path, true), kFmt.width * kFmt.height);
        *frames = int(y.size());
        *firstLuma = y.isEmpty() ? -1 : y.first();
        const qsizetype at = firstLoud(decode(s.path, false));
        *clickS = at < 0 ? -1 : double(at) / 48000;
        QFile f(s.subtitlePath);
        if (f.open(QIODevice::ReadOnly)) *srt = QString::fromUtf8(f.readAll());
    };
    {
        int frames = 0;
        double click = 0, luma = 0;
        QString srt;
        QVector<Chapters::Chapter> chapters;
        exportJob("skipped", false, &frames, &click, &srt, &chapters, &luma);
        CHECK_EQ(frames, kFrames);                          // as long as the content
        if (!CHECK(std::abs(luma - 40) < 1.5)) std::printf("       first frame luma %.1f\n", luma); // the clip's first
        if (!CHECK(std::abs(click - 0.8) < 0.002)) std::printf("       click at %.4f s\n", click);   // in sync
        if (!CHECK(srt.contains("00:00:00,400 --> 00:00:00,800"))) std::printf("       srt: %s\n", qPrintable(srt));
        bool mid = false;
        for (const Chapters::Chapter& c : chapters) mid = mid || (c.title == "Mitte" && c.startMs == 600);
        CHECK(mid);

        exportJob("kept", true, &frames, &click, &srt, &chapters, &luma);
        CHECK_EQ(frames, kStart + kFrames); // as before: the black start stays
        CHECK(luma < 20);
        if (!CHECK(std::abs(click - 1.8) < 0.002)) std::printf("       kept: click at %.4f s\n", click);
        CHECK(srt.contains("00:00:01,400 --> 00:00:01,800"));
    }

    // --- CLI: render (default leaves it out, keep_empty_start keeps it), the answer's skipped_start_s; check
    const QString projectPath = tmp.filePath("p.schneidi");
    {
        QString error;
        if (!CHECK(ProjectFile::save(p.data(), projectPath, &error))) std::printf("       %s\n", qPrintable(error));
        QJsonObject r = run("render", {{"project", projectPath}, {"out", tmp.filePath("cli.wav")}, {"format", "wav"}});
        CHECK(std::abs(r["skipped_start_s"].toDouble() - 1.0) < 1e-6);
        QByteArray pcm = decode(tmp.filePath("cli.wav"), false);
        CHECK(std::abs(pcm.size() / 2 / 48000.0 - 2.0) < 0.01);
        CHECK(std::abs(firstLoud(pcm) / 48000.0 - 0.8) < 0.002);
        r = run("render", {{"project", projectPath}, {"out", tmp.filePath("cli-kept.wav")}, {"keep_empty_start", true}, {"format", "wav"}});
        CHECK(!r.isEmpty() && !r.contains("skipped_start_s"));
        pcm = decode(tmp.filePath("cli-kept.wav"), false);
        CHECK(std::abs(pcm.size() / 2 / 48000.0 - 3.0) < 0.01);
        // An explicit range is left as it is
        r = run("render", {{"project", projectPath}, {"out", tmp.filePath("cli-range.wav")}, {"from", 0}, {"to", 50}, {"format", "wav"}});
        CHECK(!r.isEmpty() && !r.contains("skipped_start_s"));
        CHECK(std::abs(decode(tmp.filePath("cli-range.wav"), false).size() / 2 / 48000.0 - 2.0) < 0.01);
        // Only the subtitle file: shifted like the video's
        run("render", {{"project", projectPath}, {"out", tmp.filePath("cli.srt")}, {"format", "srt"}});
        QFile f(tmp.filePath("cli.srt"));
        CHECK(f.open(QIODevice::ReadOnly) && QString::fromUtf8(f.readAll()).contains("00:00:00,400 --> 00:00:00,800"));

        // The export check: no black start when it is left out, the warning as before when it is kept
        r = run("check", {{"source", projectPath}, {"sound", false}});
        if (!CHECK(blackAtStart(r).isEmpty())) std::printf("       %s\n", qPrintable(blackAtStart(r).join(" | ")));
        CHECK(std::abs(r["skipped_start_s"].toDouble() - 1.0) < 1e-6);
        r = run("check", {{"source", projectPath}, {"sound", false}, {"keep_empty_start", true}});
        CHECK(!blackAtStart(r).isEmpty());
        CHECK(!r.contains("skipped_start_s"));
        CHECK(checksOf(r).contains("black"));
    }

    // --- CLI: a render that leaves tracks out (mute_tracks) starts at the first clip of what it renders - music from 0 s
    // left out, the rest from 1 s: file, subtitles, size plan and the measured sound all from there
    {
        ProjectData d = makeProject(media);
        Track music = d.timeline.audio[0];
        music.clips[0].id = 10;
        music.clips[0].linkId = 0;
        music.clips[0].start = 0;
        d.timeline.audio.prepend(music);
        const QString withMusic = tmp.filePath("music.schneidi");
        QString error;
        CHECK(ProjectFile::save(d, withMusic, &error));
        const QJsonArray mute{"A1"};
        QJsonObject r = run("render", {{"project", withMusic}, {"out", tmp.filePath("all.wav")}, {"format", "wav"}});
        CHECK(!r.isEmpty() && !r.contains("skipped_start_s")); // with the music: from 0 s
        r = run("render", {{"project", withMusic}, {"out", tmp.filePath("muted.wav")}, {"format", "wav"}, {"mute_tracks", mute}});
        CHECK(std::abs(r["skipped_start_s"].toDouble() - 1.0) < 1e-6);
        const QByteArray pcm = decode(tmp.filePath("muted.wav"), false);
        if (!CHECK(std::abs(pcm.size() / 2 / 48000.0 - 2.0) < 0.01)) std::printf("       %.2f s\n", pcm.size() / 2 / 48000.0);
        CHECK(std::abs(firstLoud(pcm) / 48000.0 - 0.8) < 0.002);
        // A video with a size limit and subtitles beside it = the same render of the project without the music (large
        // enough that the limit sets its bit rate, not the most a small picture gets)
        constexpr int kHeight = 256;
        const QJsonObject limited{{"format", "h264"}, {"encoder", "software"}, {"max_mb", 0.1}, {"height", kHeight}, {"subtitles", "srt"}};
        const auto limitedRender = [&](const QString& project, const QString& name, const QJsonArray& muted) {
            QJsonObject a = limited;
            a["project"] = project;
            a["out"] = tmp.filePath(name + ".mp4");
            if (!muted.isEmpty()) a["mute_tracks"] = muted;
            return run("render", a);
        };
        const QJsonObject without = limitedRender(projectPath, "without", {}), muted = limitedRender(withMusic, "muted", mute);
        CHECK(without["video_bitrate_k"].toInt() > 0);
        CHECK_EQ(muted["video_bitrate_k"].toInt(), without["video_bitrate_k"].toInt());
        CHECK_EQ(muted["integrated_lufs"].toDouble(), without["integrated_lufs"].toDouble());
        CHECK_EQ(lumas(decode(tmp.filePath("muted.mp4"), true), kHeight * kHeight).size(), kFrames);
        QFile srt(tmp.filePath("muted.srt"));
        CHECK(srt.open(QIODevice::ReadOnly) && QString::fromUtf8(srt.readAll()).contains("00:00:00,400 --> 00:00:00,800"));
        // Only the subtitle file: the same times
        run("render", {{"project", withMusic}, {"out", tmp.filePath("only.srt")}, {"format", "srt"}, {"mute_tracks", mute}});
        QFile only(tmp.filePath("only.srt"));
        CHECK(only.open(QIODevice::ReadOnly) && QString::fromUtf8(only.readAll()).contains("00:00:00,400 --> 00:00:00,800"));
        // The other way round: kept or a range of its own, nothing is skipped
        r = run("render", {{"project", withMusic}, {"out", tmp.filePath("muted-kept.wav")}, {"format", "wav"},
                           {"mute_tracks", mute}, {"keep_empty_start", true}});
        CHECK(!r.isEmpty() && !r.contains("skipped_start_s"));
        CHECK(std::abs(decode(tmp.filePath("muted-kept.wav"), false).size() / 2 / 48000.0 - 3.0) < 0.01);
    }

    // --- Deliver page: the note while it applies, the box keeps the start, In/Out leaves it alone
    {
        DeliverPanel deliver(&p);
        deliver.resize(500, 900);
        deliver.show();
        auto* box = deliver.findChild<QCheckBox*>("renderSkipEmptyStart");
        auto* note = deliver.findChild<QLabel*>("renderEmptyStartNote");
        auto* range = deliver.findChild<QComboBox*>("renderRange");
        if (CHECK(box && note && range)) {
            CHECK(box->isChecked());
            CHECK(!deliver.settings().keepEmptyStart);
            CHECK(note->isVisible());
            CHECK(note->text().contains(T("Der leere Anfang (%1 s) wird weggelassen.").arg(QString("1") + I18n::decimalPoint() + "0")));
            box->setChecked(false);
            CHECK(deliver.settings().keepEmptyStart);
            CHECK(!note->text().contains(T("wird weggelassen")));
            box->setChecked(true);
            // A preset keeps the choice (it is about the timeline, not the format)
            box->setChecked(false);
            deliver.selectPreset(0);
            CHECK(deliver.settings().keepEmptyStart);
            box->setChecked(true);
            // In/Out chosen: the range is the user's, no note
            p.edit("marks", [](Timeline& tl) {
                tl.markIn = 30;
                tl.markOut = 60;
            });
            CHECK_EQ(range->currentIndex(), 1);
            CHECK(!note->isVisible());
            CHECK(!box->isEnabled());
            p.edit("marks", [](Timeline& tl) { tl.markIn = tl.markOut = -1; });
            CHECK_EQ(range->currentIndex(), 0);
            CHECK(note->isVisible());
            // Nothing empty at the start: no note
            p.edit("move", [](Timeline& tl) {
                tl.video[0].clips[0].start = tl.audio[0].clips[0].start = 0;
                tl.subtitles[0].cues[0].start = 5;
            });
            CHECK(!note->isVisible());
        }
    }
    return Check::result();
}
