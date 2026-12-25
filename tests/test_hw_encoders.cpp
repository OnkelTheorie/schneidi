// SPDX-License-Identifier: AGPL-3.0-only
// Hardware video encoders (Deliver): encoder choice in the render settings JSON (old files = software), choosing the
// encoder (Auto, not available -> software), a real render with every hardware encoder that works on this computer
// (skipped when there is none) and the fallback to software when a hardware encoder does not work.

#include "check.h"

#include "core/RenderJob.h"
#include "engine/Exporter.h"
#include "engine/HardwareEncoders.h"
#include "engine/RenderQueue.h"
#include "engine/video/Hardware.h"
#include "core/Project.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QEventLoop>
#include <QJsonDocument>
#include <QLabel>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTimer>
#include <clocale>

namespace {

const ProjectFormat kFmt{640, 360, {25, 1}};
constexpr int kFrames = 50; // 2 s
QString g_media;

Timeline timeline()
{
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(1);
    Clip c;
    c.id = 1;
    c.mediaPath = g_media;
    c.out = kFrames - 1;
    c.linkId = 1;
    tl.video[0].clips << c;
    c.id = 2;
    tl.audio[0].clips << c;
    return tl;
}

struct Result {
    bool ok = false;
    QString codec, note;
};

Result render(const ExportSettings& s, const Timeline& tl = timeline())
{
    Exporter ex;
    QEventLoop loop;
    Result r;
    QString message;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString& msg) {
        r.ok = success;
        message = msg;
        loop.quit();
    });
    QString error;
    if (!CHECK(ex.start(tl, s, &error))) {
        std::printf("       %s\n", qPrintable(error));
        return r;
    }
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    loop.exec();
    if (!r.ok) std::printf("       %s: %s\n", qPrintable(s.path), qPrintable(message.isEmpty() ? "timeout" : message));
    r.codec = ex.usedCodec();
    r.note = ex.note();
    return r;
}

QJsonObject videoStream(const QString& path)
{
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-select_streams", "v:0", "-show_streams", "-of", "json", path});
    p.waitForFinished(30000);
    return QJsonDocument::fromJson(p.readAllStandardOutput()).object().value("streams").toArray().first().toObject();
}

// Loudest sample of the file's sound in dB (ffmpeg volumedetect), -100 without sound
double maxVolume(const QString& path)
{
    QProcess p;
    p.start("ffmpeg", {"-hide_banner", "-nostats", "-i", path, "-af", "volumedetect", "-f", "null", "-"});
    p.waitForFinished(60000);
    const QRegularExpressionMatch m =
        QRegularExpression("max_volume: (-?[0-9.]+) dB").match(QString::fromUtf8(p.readAllStandardError()));
    return m.hasMatch() ? m.captured(1).toDouble() : -100;
}

RenderJob job(const QString& path, const QString& format, VideoEncoder encoder, int quality = 0)
{
    RenderJob j;
    j.id = 1;
    j.path = path;
    j.settings.format = format;
    j.settings.encoder = encoder;
    j.settings.quality = quality;
    j.settings.smartRender = false; // compares encoder output (smart render would copy the source)
    return j;
}

void testJson()
{
    // New settings: Auto; saved with the choice
    RenderSettings s;
    CHECK(s.encoder == VideoEncoder::Auto);
    CHECK_EQ(s.toJson().value("encoder").toString(), QString("auto"));
    // Old files/presets without "encoder": software, so nothing changes for them
    CHECK(RenderSettings::fromJson(QJsonObject{{"format", "h264"}, {"quality", 1}}).encoder == VideoEncoder::Software);
    CHECK(RenderSettings::fromJson(QJsonObject{{"format", "h264"}, {"encoder", "bogus"}}).encoder == VideoEncoder::Software);
    for (VideoEncoder e : {VideoEncoder::Auto, VideoEncoder::Software, VideoEncoder::Nvenc, VideoEncoder::Vaapi, VideoEncoder::Qsv}) {
        s.encoder = e;
        const RenderSettings back = RenderSettings::fromJson(s.toJson());
        CHECK(back == s);
        CHECK(back.encoder == e);
        bool ok = false;
        CHECK(videoEncoderFromId(videoEncoderId(e), VideoEncoder::Software, &ok) == e && ok);
    }
    RenderSettings a, b;
    b.encoder = VideoEncoder::Software;
    CHECK(a != b); // the encoder counts for presets/undo
    bool ok = true;
    CHECK(videoEncoderFromId("NVENC", VideoEncoder::Auto, &ok) == VideoEncoder::Nvenc && ok);
    videoEncoderFromId("x", VideoEncoder::Auto, &ok);
    CHECK(!ok);

    // Queue: the encoder that rendered the job is kept
    RenderJob j = job("/x/a.mp4", "h265", VideoEncoder::Nvenc);
    j.status = RenderStatus::Done;
    j.encoderUsed = "hevc_nvenc";
    j.message = "note";
    const QVector<RenderJob> back = RenderQueueJson::fromJson(RenderQueueJson::toJson({j}));
    CHECK(back.size() == 1 && back[0] == j);
    CHECK_EQ(back.value(0).encoderUsed, QString("hevc_nvenc"));
    CHECK(back.value(0).settings.encoder == VideoEncoder::Nvenc);

    // Built-in presets: video ones pick the encoder automatically
    for (const RenderPreset& p : RenderPresets::builtins())
        if (p.settings.hasEncoderChoice()) CHECK(p.settings.encoder == VideoEncoder::Auto);
    // Summary names an explicit hardware encoder
    RenderSettings nv;
    nv.encoder = VideoEncoder::Nvenc;
    CHECK(nv.summary(QSize(1920, 1080)).contains("NVENC"));
    RenderSettings wav;
    wav.format = "wav";
    CHECK(!wav.hasEncoderChoice());
}

// FFmpeg's NVENC refusal (driver older than the NVENC API FFmpeg was built with) -> a clear hint, nothing else
void testDriverHint()
{
    using namespace HardwareEncoders;
    // As FFmpeg 7.1 with nv-codec-headers 13 printed it in the Windows VM with driver 560.94 (16.11.)
    const QString old = "[h264_nvenc @ 000001] Driver does not support the required nvenc API version. Required: 13.0 "
                        "Found: 12.2\r\n[h264_nvenc @ 000001] The minimum required Nvidia driver for nvenc is 570.0 or "
                        "newer\r\n[vost#0:0/h264_nvenc @ 000002] Error while opening encoder - maybe incorrect parameters";
    QString h = driverHint(old);
    CHECK(h.contains("NVENC") && h.contains("12.2") && h.contains("13.0") && h.contains("570.0"));
    // Only one of the two lines (other FFmpeg versions / log levels)
    h = driverHint("Driver does not support the required nvenc API version. Required: 12.0 Found: 11.1");
    CHECK(h.contains("11.1") && h.contains("12.0") && !h.contains("%"));
    h = driverHint("The minimum required Nvidia driver for nvenc is 522.25 or newer");
    CHECK(h.contains("522.25") && !h.contains("%"));
    // Other failures: no NVIDIA driver at all, a card without NVENC, Quick Sync on an AMD machine, empty output
    CHECK(driverHint("Cannot load nvEncodeAPI64.dll\nThe minimum required Nvidia driver for nvenc is").isEmpty());
    CHECK(driverHint("Cannot load libnvidia-encode.so.1").isEmpty());
    CHECK(driverHint("OpenEncodeSessionEx failed: no encode device (1): (no details)").isEmpty());
    CHECK(driverHint("Error creating a MFX session: -9.").isEmpty());
    CHECK(driverHint({}).isEmpty());
}

// The probe's reason reaches the render note (export dialog, CLI/MCP "encoder_note") and the dialog's hint
void testDriverHintChoice()
{
    using namespace HardwareEncoders;
    const QString reason = driverHint("Required: 13.0 Found: 12.2 nvenc API version. Required: 13.0 Found: 12.2");
    CHECK(!reason.isEmpty());
    fakeProbeForTests({}, reason);
    CHECK_EQ(unavailableReason(VideoEncoder::Nvenc), reason);
    CHECK(unavailableReason(VideoEncoder::Qsv).isEmpty() && unavailableReason(VideoEncoder::Software).isEmpty());
    Choice c = resolve(VideoEncoder::Nvenc, "h264");
    CHECK(c.codec == renderFormat("h264").videoCodec && c.note.contains(reason));
    c = resolve(VideoEncoder::Auto, "h265");
    CHECK(c.codec == renderFormat("h265").videoCodec && c.note.contains(reason));
    c = resolve(VideoEncoder::Qsv, "h264"); // another encoder: the old note
    CHECK(!c.note.isEmpty() && !c.note.contains(reason));
    // Another hardware encoder works: Auto takes it without a note
    fakeProbeForTests({"h264_qsv"}, reason);
    c = resolve(VideoEncoder::Auto, "h264");
    CHECK(c.codec == "h264_qsv" && c.note.isEmpty());
    // The export dialog shows the hint under the encoder
    fakeProbeForTests({}, reason);
    {
        Project project;
        DeliverPanel panel(&project);
        bool shown = false;
        for (QLabel* l : panel.findChildren<QLabel*>())
            if (l->text() == reason) shown = !l->isHidden();
        CHECK(shown);
    }
    resetForTests();
    available("h264"); // probe for real again: the next tests expect a finished probe
}

// 8 and 10 bit are tested and cached separately: a card without Main10 keeps its 8-bit H.265 encoder (N2), and the
// GPL-free build offers H.265 10 bit only with a Main10 card (kvazaar has no 10 bit, N3)
void testTenBit()
{
    using namespace HardwareEncoders;
    CHECK(tenBitFormat("h265-10") && tenBitFormat("av1-10") && !tenBitFormat("h265") && !tenBitFormat("h264"));
    CHECK(testArguments("hevc_nvenc", QSize(640, 360), 22, true).contains("p010le"));
    CHECK(!testArguments("hevc_nvenc", QSize(640, 360), 22).contains("p010le"));
    CHECK(testArguments("hevc_vaapi", QSize(640, 360), 22, true).contains("format=p010,hwupload"));
    // An 8-bit-only card (Maxwell, Intel before Kaby Lake, AMD Polaris): H.265 yes, H.265 10 bit no
    fakeProbeForTests({"hevc_nvenc", "h264_nvenc"});
    CHECK(available("h265").contains(VideoEncoder::Nvenc));
    CHECK(!available("h265-10").contains(VideoEncoder::Nvenc));
    Choice c = resolve(VideoEncoder::Nvenc, "h265-10");
    CHECK(c.codec != "hevc_nvenc" && !c.note.isEmpty());
    // A Main10 card offers both
    fakeProbeForTests({"hevc_nvenc", "hevc_nvenc:10", "hevc_qsv:10"});
    CHECK(available("h265-10") == (QVector<VideoEncoder>{VideoEncoder::Nvenc, VideoEncoder::Qsv}));
    CHECK(!available("h265").contains(VideoEncoder::Qsv));
    // A failed 10-bit export (at the probe size) blocks only the 10-bit use for the session
    remember("hevc_nvenc", QSize(640, 360), false, true);
    CHECK(cachedResult("hevc_nvenc", QSize(640, 360), true) < 0);
    CHECK(cachedResult("hevc_nvenc", QSize(640, 360)) > 0);
    CHECK(available("h265").contains(VideoEncoder::Nvenc) && !available("h265-10").contains(VideoEncoder::Nvenc));
    remember("hevc_nvenc", QSize(1920, 1080), false, true);
    CHECK(cachedResult("hevc_nvenc", QSize(1920, 1080)) == 0);

    // GPL-free build (libx265 hidden): kvazaar replaces H.265 8 bit only
    if (builtIn("libkvazaar") && HardwareEncoders::externalProgram("libx265").isEmpty()) {
        qputenv("SCHNEIDI_IGNORE_BUILTIN", "libx265");
        CHECK_EQ(softwareCodec("h265"), QString("libkvazaar"));
        CHECK(softwareCodec("h265-10").isEmpty());
        fakeProbeForTests({});
        CHECK(formatAvailable("h265") && !formatAvailable("h265-10"));
        fakeProbeForTests({"hevc_nvenc"}); // 8-bit card: still no 10 bit
        CHECK(!formatAvailable("h265-10"));
        fakeProbeForTests({"hevc_nvenc", "hevc_nvenc:10"}); // Main10 card: 10 bit through it, no software fallback
        CHECK(formatAvailable("h265-10"));
        c = resolve(VideoEncoder::Auto, "h265-10");
        CHECK(c.codec == "hevc_nvenc" && c.fallback.isEmpty());
        qunsetenv("SCHNEIDI_IGNORE_BUILTIN");
    } else {
        std::printf("übersprungen: GPL-freier Teil (kein libkvazaar in diesem FFmpeg)\n");
    }
    resetForTests();
    available("h264"); // probe for real again: the next tests expect a finished probe
}

void testChoice()
{
    using namespace HardwareEncoders;
    CHECK_EQ(codecName(VideoEncoder::Nvenc, "h264"), QString("h264_nvenc"));
    CHECK_EQ(codecName(VideoEncoder::Vaapi, "h265"), QString("hevc_vaapi"));
    CHECK_EQ(codecName(VideoEncoder::Qsv, "h265"), QString("hevc_qsv"));
    CHECK_EQ(codecName(VideoEncoder::Software, "h265"), QString("libx265"));
    CHECK_EQ(codecName(VideoEncoder::Nvenc, "prores"), QString("prores_ks")); // no hardware encoder there
    CHECK(isHardwareCodec("hevc_qsv") && !isHardwareCodec("libx264") && !isHardwareCodec(""));
    // Quality levels map to different values of the encoder's own scale
    CHECK(codecOptions("h264_nvenc", 18) != codecOptions("h264_nvenc", 28));
    CHECK(codecOptions("libx264", 18).isEmpty());
#ifndef Q_OS_LINUX
    CHECK(vaapiDevice().isEmpty()); // VAAPI only on Linux
#endif

    // Software: no probe, no fallback
    Choice c = resolve(VideoEncoder::Software, "h264");
    CHECK(c.codec == "libx264" && c.fallback.isEmpty() && c.note.isEmpty());
    c = resolve(VideoEncoder::Auto, "wav");
    CHECK(c.codec.isEmpty() && c.fallback.isEmpty());
    // Auto: first working hardware encoder, else software (no note)
    for (const char* format : {"h264", "h265"}) {
        const QVector<VideoEncoder> list = available(format);
        c = resolve(VideoEncoder::Auto, format);
        // (a note only when no hardware encoder works and the NVIDIA driver is too old for NVENC)
        CHECK_EQ(c.note.isEmpty(), !list.isEmpty() || unavailableReason(VideoEncoder::Nvenc).isEmpty());
        if (list.isEmpty()) {
            CHECK(c.codec == renderFormat(format).videoCodec && c.fallback.isEmpty());
        } else {
            CHECK_EQ(c.codec, codecName(list.first(), format));
            CHECK_EQ(c.fallback, QString(renderFormat(format).videoCodec));
        }
        // A hardware encoder that does not work here: software with a note
        for (VideoEncoder e : {VideoEncoder::Nvenc, VideoEncoder::Vaapi, VideoEncoder::Qsv}) {
            c = resolve(e, format);
            if (list.contains(e)) CHECK(c.codec == codecName(e, format) && c.note.isEmpty());
            else CHECK(c.codec == renderFormat(format).videoCodec && !c.note.isEmpty());
        }
    }
    CHECK(probed());
    std::printf("Hardware encoders here: H.264 %d, H.265 %d\n", int(available("h264").size()), int(available("h265").size()));
}

void testRender(const QString& dir)
{
    int rendered = 0;
    for (const char* format : {"h264", "h265"}) {
        const QString expected = QLatin1String(format) == QLatin1String("h264") ? "h264" : "hevc";
        for (VideoEncoder e : HardwareEncoders::available(format)) {
            const QString codec = HardwareEncoders::codecName(e, format);
            // High and small quality: both play, small is smaller
            qint64 sizes[2] = {0, 0};
            for (int q : {0, 2}) {
                const QString path = QString("%1/%2-q%3.mp4").arg(dir, codec).arg(q);
                const ExportSettings s = RenderQueue::exportSettings(job(path, format, e, q), kFmt);
                CHECK_EQ(s.videoCodec, codec);
                const Result r = render(s);
                if (!CHECK(r.ok)) continue;
                CHECK_EQ(r.codec, codec);
                if (!CHECK(r.note.isEmpty())) std::printf("       %s\n", qPrintable(r.note));
                const QJsonObject v = videoStream(path);
                CHECK_EQ(v.value("codec_name").toString(), expected);
                CHECK_EQ(v.value("pix_fmt").toString(), QString("yuv420p"));
                CHECK(v.value("width").toInt() == 640 && v.value("height").toInt() == 360);
                CHECK_EQ(v.value("nb_frames").toString().toInt(), kFrames);
                sizes[q / 2] = QFileInfo(path).size();
                ++rendered;
            }
            if (sizes[0] && sizes[1] && !CHECK(sizes[1] < sizes[0]))
                std::printf("       %s: high %lld, small %lld bytes\n", qPrintable(codec), sizes[0], sizes[1]);
        }
    }
    if (!rendered) std::printf("übersprungen: Rendern mit Hardware-Encoder (keiner funktioniert hier)\n");
    else std::printf("Rendered %d files with hardware encoders\n", rendered);
}

void testFallback(const QString& dir)
{
    // A hardware encoder that does not work here: the test encode fails -> software, with a note (MLT itself would
    // crash on an encoder it cannot open, so this must never reach MLT)
    QString broken;
    for (VideoEncoder e : {VideoEncoder::Qsv, VideoEncoder::Vaapi, VideoEncoder::Nvenc})
        if (!HardwareEncoders::available("h264").contains(e)) broken = HardwareEncoders::codecName(e, "h264");
    if (broken.isEmpty()) {
        std::printf("übersprungen: Rückfall auf Software (alle Hardware-Encoder funktionieren hier)\n");
        return;
    }
    ExportSettings s = RenderQueue::exportSettings(job(dir + "/fallback.mp4", "h264", VideoEncoder::Software), kFmt);
    s.softwareCodec = s.videoCodec;
    s.videoCodec = broken;
    for (int round = 0; round < 2; ++round) { // second time: from the session cache, no test encode
        const Result r = render(s);
        CHECK(r.ok);
        CHECK_EQ(r.codec, QString("libx264"));
        CHECK(!r.note.isEmpty());
        CHECK_EQ(videoStream(s.path).value("codec_name").toString(), QString("h264"));
        CHECK(HardwareEncoders::cachedResult(broken, QSize(640, 360)) < 0);
    }
    // Smart render with a piece to encode (a gap of one frame): the hardware encoder fails at that piece, after the
    // sound of the copied frames was fetched. The software render fetches the sound again from the start (it was
    // silent: the sound source stayed paused where the first try stopped)
    Timeline gap = timeline();
    for (QVector<Track>* tracks : {&gap.video, &gap.audio}) {
        Clip c = (*tracks)[0].clips[0];
        c.id += 10;
        c.linkId = 2;
        c.start = kFrames + 1;
        (*tracks)[0].clips << c;
    }
    RenderJob smartJob = job(dir + "/fallback-smart.mp4", "h264", VideoEncoder::Software);
    smartJob.settings.smartRender = true;
    ExportSettings smart = RenderQueue::exportSettings(smartJob, kFmt);
    smart.softwareCodec = smart.videoCodec;
    smart.videoCodec = broken;
    const Result fallback = render(smart, gap);
    CHECK(fallback.ok);
    CHECK_EQ(fallback.codec, QString("libx264"));
    const double peak = maxVolume(smart.path);
    if (!CHECK(peak > -30)) std::printf("       loudest sample %.1f dB (%s)\n", peak, qPrintable(fallback.note));

    // Without a software codec to fall back to: fails cleanly
    s.softwareCodec.clear();
    s.path = dir + "/nofallback.mp4";
    Exporter ex;
    QEventLoop loop;
    bool ok = true;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString&) {
        ok = success;
        loop.quit();
    });
    QString error;
    if (ex.start(timeline(), s, &error)) {
        QTimer::singleShot(60000, &loop, &QEventLoop::quit);
        loop.exec();
    } else {
        ok = false;
        CHECK(!error.isEmpty());
    }
    CHECK(!ok);
    CHECK(!QFileInfo::exists(s.path));

    // Job asks for a hardware encoder that is not here: software, and the job keeps a note
    const ExportSettings viaJob = RenderQueue::exportSettings(
        job(dir + "/job.mp4", "h264", HardwareEncoders::encoderOfCodec(broken)), kFmt);
    CHECK_EQ(viaJob.videoCodec, QString("libx264"));
    CHECK(!viaJob.encoderNote.isEmpty());
    const Result r = render(viaJob);
    CHECK(r.ok && r.codec == "libx264" && !r.note.isEmpty());
}

void testCancelDuringCheck(const QString& dir)
{
    // Cancel while the test encode of a hardware encoder runs (new size -> not cached)
    const QVector<VideoEncoder> list = HardwareEncoders::available("h264");
    if (list.isEmpty()) return;
    ExportSettings s = RenderQueue::exportSettings(job(dir + "/cancel.mp4", "h264", list.first()), kFmt);
    s.size = QSize(320, 180);
    if (HardwareEncoders::cachedResult(s.videoCodec, s.size) != 0) return;
    Exporter ex;
    bool finished = false, ok = true;
    QObject::connect(&ex, &Exporter::finished, [&](bool success, const QString&) {
        finished = true;
        ok = success;
    });
    QString error;
    CHECK(ex.start(timeline(), s, &error));
    CHECK(ex.isRunning());
    ex.cancel();
    CHECK(finished && !ok);
    CHECK(!ex.isRunning());
    CHECK(!Exporter::anyRunning());
    CHECK(!QFileInfo::exists(s.path));
}

void testPanel()
{
    // Deliver page: Auto, Software and the hardware encoders that work here (probe already done)
    Project p;
    DeliverPanel panel(&p);
    panel.show(); // offscreen
    auto* encoder = panel.findChild<QComboBox*>("renderEncoder");
    if (!CHECK(encoder)) return;
    const QVector<VideoEncoder> list = HardwareEncoders::available("h264");
    CHECK_EQ(encoder->count(), 2 + int(list.size()));
    for (int i = 0; i < list.size(); ++i) CHECK(VideoEncoder(encoder->itemData(2 + i).toInt()) == list[i]);
    CHECK(VideoEncoder(encoder->currentData().toInt()) == VideoEncoder::Auto);
    if (const QByteArray dump = qgetenv("HWENC_DUMP"); !dump.isEmpty()) {
        std::printf("%s\n", qPrintable(encoder->itemText(0)));
        panel.grab().save(QString::fromLocal8Bit(dump));
    }
}

// Whether opening CUDA is worth a try, on made-up /sys and /proc trees (16 s of cuInit() with the driver installed and the
// card given to a virtual machine)
void testNvidiaCard()
{
#if defined(Q_OS_LINUX) && defined(__x86_64__)
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return;
    int n = 0;
    struct Device {
        QByteArray vendor, kind;
        QString driver;
    };
    const auto found = [&](const QVector<Device>& devices, const QString& extra = {}) {
        const QDir root(tmp.filePath(QString::number(n++)));
        CHECK(root.mkpath("sys/bus/pci/devices"));
        int slot = 0;
        for (const Device& d : devices) {
            const QString dir = root.filePath(QStringLiteral("sys/bus/pci/devices/0000:0%1:00.0").arg(slot++));
            CHECK(root.mkpath(dir));
            for (const auto& [name, value] : {std::pair{"vendor", d.vendor}, std::pair{"class", d.kind}}) {
                QFile f(dir + '/' + name);
                if (!value.isEmpty()) CHECK(f.open(QIODevice::WriteOnly) && f.write(value + "\n") > 0);
            }
            if (d.driver.isEmpty()) continue;
            CHECK(root.mkpath("sys/bus/pci/drivers/" + d.driver));
            CHECK(QFile::link("../../drivers/" + d.driver, dir + "/driver"));
        }
        if (!extra.isEmpty()) CHECK(root.mkpath(extra));
        return Video::Hardware::mayHaveNvidiaCard(root.path());
    };
    const Device intel{"0x8086", "0x030000", "i915"}, sound{"0x10de", "0x040300", "snd_hda_intel"};
    CHECK(found({intel, {"0x10de", "0x030000", "nvidia"}, sound}));
    CHECK(found({intel, {"0x10de", "0x030200", ""}})); // a 3D controller, its driver not loaded yet
    CHECK(found({{"0x10de", "0x030000", "vfio-pci"}, {"0x10de", "0x030000", "nvidia"}})); // one of two given away
    CHECK(!found({intel}));
    CHECK(!found({intel, sound}));
    CHECK(!found({intel, {"0x10de", "0x030000", "vfio-pci"}, {"0x10de", "0x040300", "vfio-pci"}}));
    CHECK(found({})); // nothing to see: cannot tell
    CHECK(found({intel, {"", "", ""}})); // a device whose vendor cannot be read (container): cannot tell either
    CHECK(found({intel}, "dev/dxg")); // WSL
    CHECK(found({intel}, "proc/driver/nvidia/gpus/0000:01:00.0"));
    CHECK(!found({intel}, "proc/driver/nvidia/gpus"));
#endif
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("hw_encoders");
    testJson();
    testDriverHint();
    testNvidiaCard();
    if (!Check::haveFfmpeg() || QStandardPaths::findExecutable("ffprobe").isEmpty())
        return Check::skip("ffmpeg/ffprobe nicht gefunden");
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    testChoice();
    testDriverHintChoice();
    testTenBit();
    testPanel();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    g_media = Check::makeMedia(tmp.filePath("src.mp4"),
                               {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=2", "-f", "lavfi", "-i",
                                "sine=frequency=440:duration=2", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                                "-shortest"});
    if (!CHECK(!g_media.isEmpty())) return Check::result();
    testRender(tmp.path());
    testFallback(tmp.path());
    testCancelDuringCheck(tmp.path());
    return Check::result();
}
