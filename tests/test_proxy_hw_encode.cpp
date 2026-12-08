// SPDX-License-Identifier: AGPL-3.0-only
// Hardware-encoded proxies: pure ffmpeg argument assembly per encoder (NVENC, QSV, VAAPI, AMF) and quality level,
// software setting and session fallback always yielding software (libx264/libopenh264), alpha staying VP9,
// HardwareEncoders::proxyHardwareEncoder priority + session broken tracking, SettingsDialog "Proxy-Encoder",
// programEncoders retry-on-failure, and end-to-end ProxyManager fallback when a hardware encoder fails.
#include "check.h"

#include "app/AiSettings.h"
#include "app/SettingsDialog.h"
#include "core/I18n.h"
#include "engine/HardwareEncoders.h"
#include "engine/ProxyManager.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSettings>
#include <QTemporaryDir>

namespace {

using Q = ProxyManager::Quality;
using E = ProxyManager::Encoder;

// Value of an output option (after "-i") in an ffmpeg argument list, empty if absent
QString outputOpt(const QStringList& args, const QString& flag)
{
    const qsizetype in = args.indexOf("-i");
    const qsizetype from = in >= 0 ? in + 2 : 0;
    const qsizetype idx = args.indexOf(flag, from);
    return idx >= 0 && idx + 1 < args.size() ? args.at(idx + 1) : QString();
}

ProxyManager::ProxySpec baseSpec(Q q = Q::Small)
{
    ProxyManager::ProxySpec s;
    s.original = QStringLiteral("/media/clip.mp4");
    s.output = QStringLiteral("/cache/proxy.part.mp4");
    s.maxSize = ProxyManager::maxSizeOf(q);
    s.width = 3840;
    s.height = 2160;
    s.rateNum = 25;
    s.rateDen = 1;
    s.colorspace = 709;
    return s;
}

void testArgumentAssembly()
{
    const QString swCodec = HardwareEncoders::builtIn("libx264") ? QStringLiteral("libx264")
                                                                 : QStringLiteral("libopenh264");

    // --- NVENC: Small/Medium/Large -> cq 24, Full -> cq 22, preset p4, rc vbr, yuv420p ---
    {
        auto s = baseSpec(Q::Small);
        s.hardwareCodec = QStringLiteral("h264_nvenc");
        const QStringList small = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(small, "-c:v"), QString("h264_nvenc"));
        CHECK_EQ(outputOpt(small, "-preset"), QString("p4"));
        CHECK_EQ(outputOpt(small, "-rc"), QString("vbr"));
        CHECK_EQ(outputOpt(small, "-cq"), QString("27"));
        CHECK_EQ(outputOpt(small, "-b:v"), QString("0"));
        CHECK_EQ(outputOpt(small, "-pix_fmt"), QString("yuv420p"));
        CHECK_EQ(outputOpt(small, "-g"), QString("10"));
        CHECK_EQ(outputOpt(small, "-bf"), QString("0"));
        CHECK_EQ(outputOpt(small, "-colorspace"), QString("bt709"));
        CHECK_EQ(outputOpt(small, "-color_primaries"), QString("bt709"));
        CHECK_EQ(outputOpt(small, "-color_trc"), QString("bt709"));
        CHECK_EQ(outputOpt(small, "-color_range"), QString("tv"));
        CHECK_EQ(outputOpt(small, "-c:a"), QString("aac"));
        CHECK_EQ(outputOpt(small, "-fps_mode"), QString("cfr"));
        CHECK(!small.contains("-vaapi_device"));
        CHECK(!outputOpt(small, "-vf").contains("hwupload"));

        s.maxSize = ProxyManager::maxSizeOf(Q::Large);
        const QStringList large = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(large, "-c:v"), QString("h264_nvenc"));
        CHECK_EQ(outputOpt(large, "-cq"), QString("27"));
        CHECK(outputOpt(large, "-vf").contains("1920"));

        s.maxSize = ProxyManager::maxSizeOf(Q::Full);
        const QStringList full = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(full, "-c:v"), QString("h264_nvenc"));
        CHECK_EQ(outputOpt(full, "-cq"), QString("25"));
    }

    // --- Quick Sync: nv12, preset fast, global_quality 25 / 23 ---
    {
        auto s = baseSpec(Q::Medium);
        s.hardwareCodec = QStringLiteral("h264_qsv");
        const QStringList med = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(med, "-c:v"), QString("h264_qsv"));
        CHECK_EQ(outputOpt(med, "-preset"), QString("fast"));
        CHECK_EQ(outputOpt(med, "-global_quality"), QString("25"));
        CHECK_EQ(outputOpt(med, "-b:v"), QString("0"));
        CHECK_EQ(outputOpt(med, "-pix_fmt"), QString("nv12"));
        CHECK_EQ(outputOpt(med, "-g"), QString("10"));
        CHECK_EQ(outputOpt(med, "-bf"), QString("0"));

        s.maxSize = ProxyManager::maxSizeOf(Q::Full);
        const QStringList full = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(full, "-global_quality"), QString("23"));
    }

    // --- VAAPI: -vaapi_device before -i, filter chain preserved before format=nv12,hwupload, no -pix_fmt ---
    {
        auto s = baseSpec(Q::Small);
        s.hardwareCodec = QStringLiteral("h264_vaapi");
        s.vaapiDevice = QStringLiteral("/dev/dri/renderD128");
        s.deinterlaceFilter = QStringLiteral("bwdif=mode=send_frame:parity=tff:deint=all");
        s.zeroOffset = 0.04;
        const QStringList args = ProxyManager::buildArguments(s);
        const qsizetype devIdx = args.indexOf("-vaapi_device");
        const qsizetype inIdx = args.indexOf("-i");
        CHECK(devIdx >= 0 && devIdx < inIdx);
        CHECK_EQ(args.at(devIdx + 1), QString("/dev/dri/renderD128"));
        CHECK_EQ(outputOpt(args, "-c:v"), QString("h264_vaapi"));
        CHECK_EQ(outputOpt(args, "-qp"), QString("25"));
        CHECK(outputOpt(args, "-pix_fmt").isEmpty());
        const QString vf = outputOpt(args, "-vf");
        CHECK(vf.startsWith("setpts=PTS-(0.040000)/TB,bwdif=mode=send_frame:parity=tff:deint=all,scale="));
        CHECK(vf.endsWith(",setsar=1,format=nv12,hwupload"));

        s.maxSize = ProxyManager::maxSizeOf(Q::Full);
        CHECK_EQ(outputOpt(ProxyManager::buildArguments(s), "-qp"), QString("23"));

        // Missing VAAPI device -> falls back cleanly to software
        s.vaapiDevice.clear();
        const QStringList noDev = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(noDev, "-c:v"), swCodec);
        CHECK(!noDev.contains("-vaapi_device"));
        CHECK(!outputOpt(noDev, "-vf").contains("hwupload"));
        CHECK_EQ(outputOpt(noDev, "-pix_fmt"), QString("yuv420p"));
    }

    // --- AMF (Windows AMD): nv12, rc cqp, qp_i/qp_p 25 / 23 ---
    {
        auto s = baseSpec(Q::Small);
        s.hardwareCodec = QStringLiteral("h264_amf");
        const QStringList small = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(small, "-c:v"), QString("h264_amf"));
        CHECK_EQ(outputOpt(small, "-quality"), QString("balanced"));
        CHECK_EQ(outputOpt(small, "-rc"), QString("cqp"));
        CHECK_EQ(outputOpt(small, "-qp_i"), QString("25"));
        CHECK_EQ(outputOpt(small, "-qp_p"), QString("25"));
        CHECK_EQ(outputOpt(small, "-pix_fmt"), QString("nv12"));

        s.maxSize = ProxyManager::maxSizeOf(Q::Full);
        const QStringList full = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(full, "-qp_i"), QString("23"));
        CHECK_EQ(outputOpt(full, "-qp_p"), QString("23"));
    }

    // --- Software choice always forces software (libx264 / libopenh264), regardless of available HW encoder ---
    for (const char* hw : {"h264_nvenc", "h264_qsv", "h264_vaapi", "h264_amf"}) {
        auto s = baseSpec(Q::Small);
        s.encoderMode = E::Software;
        s.hardwareCodec = QLatin1String(hw);
        s.vaapiDevice = QStringLiteral("/dev/dri/renderD128");
        const QStringList args = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(args, "-c:v"), swCodec);
        CHECK_EQ(outputOpt(args, "-pix_fmt"), QString("yuv420p"));
        CHECK(!args.contains("-vaapi_device"));
        CHECK(!outputOpt(args, "-vf").contains("hwupload"));
        if (swCodec == "libx264") CHECK_EQ(outputOpt(args, "-crf"), QString("23"));
    }

    // --- Session fallback (hardwareBroken = true) always forces software ---
    for (const char* hw : {"h264_nvenc", "h264_vaapi"}) {
        auto s = baseSpec(Q::Full);
        s.encoderMode = E::Auto;
        s.hardwareCodec = QLatin1String(hw);
        s.vaapiDevice = QStringLiteral("/dev/dri/renderD128");
        s.hardwareBroken = true;
        const QStringList args = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(args, "-c:v"), swCodec);
        CHECK_EQ(outputOpt(args, "-pix_fmt"), QString("yuv420p"));
        CHECK(!args.contains("-vaapi_device"));
        CHECK(!outputOpt(args, "-vf").contains("hwupload"));
        if (swCodec == "libx264") CHECK_EQ(outputOpt(args, "-crf"), QString("21"));
    }

    // --- Alpha proxies always stay VP9 (never hardware H.264) ---
    {
        auto s = baseSpec(Q::Small);
        s.alpha = true;
        s.decoder = QStringLiteral("libvpx-vp9");
        s.hardwareCodec = QStringLiteral("h264_vaapi");
        s.vaapiDevice = QStringLiteral("/dev/dri/renderD128");
        const QStringList args = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(args, "-c:v"), QString("libvpx-vp9"));
        CHECK_EQ(outputOpt(args, "-pix_fmt"), QString("yuva420p"));
        CHECK_EQ(outputOpt(args, "-f"), QString("webm"));
        CHECK(!args.contains("-vaapi_device"));
        CHECK(!outputOpt(args, "-vf").contains("hwupload"));
    }

    // --- HDR tags preserved with hardware encoder ---
    {
        auto s = baseSpec(Q::Small);
        s.colorspace = 2020;
        s.tone = {HdrTone::Transfer::Pq, true};
        s.hardwareCodec = QStringLiteral("h264_nvenc");
        const QStringList args = ProxyManager::buildArguments(s);
        CHECK_EQ(outputOpt(args, "-c:v"), QString("h264_nvenc"));
        CHECK_EQ(outputOpt(args, "-colorspace"), QString("bt2020nc"));
        CHECK_EQ(outputOpt(args, "-color_primaries"), QString("bt2020"));
        CHECK_EQ(outputOpt(args, "-color_trc"), QString("smpte2084"));
        CHECK_EQ(outputOpt(args, "-color_range"), QString("tv"));
    }

    // --- Unknown hardware codec name falls back to software ---
    {
        auto s = baseSpec(Q::Small);
        s.hardwareCodec = QStringLiteral("h264_nonexistent");
        CHECK_EQ(outputOpt(ProxyManager::buildArguments(s), "-c:v"), swCodec);
    }
}

void testSelectionAndSessionBroken()
{
    HardwareEncoders::fakeProbeForTests({"h264_nvenc", "h264_qsv"});
    CHECK_EQ(HardwareEncoders::proxyHardwareEncoder(), QString("h264_nvenc"));
    CHECK(!HardwareEncoders::isProxyHardwareBroken("h264_nvenc"));

    HardwareEncoders::markProxyHardwareBroken("h264_nvenc");
    CHECK(HardwareEncoders::isProxyHardwareBroken("h264_nvenc"));
    CHECK_EQ(HardwareEncoders::proxyHardwareEncoder(), QString("h264_qsv"));

    HardwareEncoders::markProxyHardwareBroken("h264_qsv");
    CHECK(HardwareEncoders::proxyHardwareEncoder().isEmpty());

    HardwareEncoders::fakeProbeForTests({});
    CHECK(HardwareEncoders::proxyHardwareEncoder().isEmpty());

    HardwareEncoders::resetForTests();
    CHECK(!HardwareEncoders::isProxyHardwareBroken("h264_nvenc"));
}

void testSettingsAndDialog()
{
    QSettings().remove("proxy/encoder");
    CHECK(ProxyManager::encoder() == E::Auto);

    {
        SettingsDialog dlg(AiSettings{}, nullptr, true);
        auto* combo = dlg.findChild<QComboBox*>("proxy_encoder");
        if (CHECK(combo != nullptr)) {
            CHECK_EQ(combo->count(), 2);
            CHECK_EQ(combo->itemData(0).toInt(), int(E::Auto));
            CHECK_EQ(combo->itemData(1).toInt(), int(E::Software));
            CHECK_EQ(combo->itemText(0), T("Automatisch (Grafikkarte, wenn möglich)"));
            CHECK_EQ(combo->itemText(1), T("Nur Software (x264)"));
            CHECK(dlg.proxyEncoder() == E::Auto);
            combo->setCurrentIndex(1);
            CHECK(dlg.proxyEncoder() == E::Software);
        }
    }

    ProxyManager::setEncoder(E::Software);
    CHECK_EQ(QSettings().value("proxy/encoder").toString(), QString("software"));
    CHECK(ProxyManager::encoder() == E::Software);
    {
        SettingsDialog dlg(AiSettings{}, nullptr, true);
        CHECK(dlg.proxyEncoder() == E::Software);
    }

    ProxyManager::setEncoder(E::Auto);
    CHECK_EQ(QSettings().value("proxy/encoder").toString(), QString("auto"));
    CHECK(ProxyManager::encoder() == E::Auto);
    QSettings().remove("proxy/encoder");
}

void testProgramEncodersCache(const QString& dir)
{
#ifdef Q_OS_UNIX
    const QString marker = dir + "/enc-works", program = dir + "/fake-ffmpeg-enc";
    QFile f(program);
    if (!CHECK(f.open(QIODevice::WriteOnly))) return;
    f.write(QString("#!/bin/sh\n"
                    "[ -f '%1' ] || exit 1\n"
                    "echo ' V..... = Video'\n"
                    "echo ' ------'\n"
                    "echo ' V....D libx264              libx264 H.264 / AVC'\n"
                    "echo ' V....D h264_nvenc           NVIDIA NVENC H.264 encoder'\n")
                .arg(marker)
                .toUtf8());
    f.close();
    f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
    // Failed first listing must not poison the cache
    CHECK(HardwareEncoders::programEncoders(program).isEmpty());
    QFile(marker).open(QIODevice::WriteOnly);
    const QStringList encs = HardwareEncoders::programEncoders(program);
    CHECK(encs.contains("libx264"));
    CHECK(encs.contains("h264_nvenc"));
    CHECK(!encs.contains("="));
    CHECK(!encs.contains("------"));
#else
    Q_UNUSED(dir);
#endif
}

// End-to-end ProxyManager fallback: pretend an unavailable hardware encoder works, run a real ffmpeg proxy job,
// verify ProxyManager retries once with software, succeeds without emitting failed(), and marks the codec broken.
void testRuntimeFallback(const QString& dir)
{
    const QVector<VideoEncoder> working = HardwareEncoders::available("h264");
    QString broken;
    for (VideoEncoder e : {VideoEncoder::Nvenc, VideoEncoder::Qsv})
        if (!working.contains(e)) {
            broken = HardwareEncoders::codecName(e, "h264");
            break;
        }
    if (broken.isEmpty()) {
        std::printf("skipped: runtime hardware fallback (both NVENC and QSV work on this machine)\n");
        return;
    }
    const QString clip = Check::makeMedia(
        dir + "/fallback.mp4",
        {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=1", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p"});
    if (!CHECK(!clip.isEmpty())) return;

    HardwareEncoders::fakeProbeForTests({broken});
    CHECK_EQ(HardwareEncoders::proxyHardwareEncoder(), broken);
    ProxyManager::setEncoder(E::Auto);

    ProxyManager pm;
    QString error;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });
    pm.generate({clip});
    QElapsedTimer t;
    t.start();
    while (pm.isPending(clip) && t.elapsed() < 120000) QApplication::processEvents(QEventLoop::AllEvents, 50);
    QApplication::processEvents();

    CHECK(error.isEmpty());
    CHECK(pm.hasProxy(clip));
    CHECK(HardwareEncoders::isProxyHardwareBroken(broken));
    CHECK(HardwareEncoders::proxyHardwareEncoder().isEmpty());

    HardwareEncoders::resetForTests();
}

#ifdef Q_OS_UNIX
// A fake "ffmpeg" first in PATH (Bundle::tool finds it there): writes a shell script, returns the old PATH
QByteArray useFakeFfmpeg(const QString& dir, const QByteArray& body)
{
    QDir().mkpath(dir);
    QFile f(dir + "/ffmpeg");
    if (!CHECK(f.open(QIODevice::WriteOnly))) return {};
    f.write("#!/bin/sh\n" + body);
    f.close();
    f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
    const QByteArray old = qgetenv("PATH");
    qputenv("PATH", dir.toUtf8() + ':' + old);
    return old;
}

// Runs one proxy job to its end, returns the failed() message (empty = success)
QString runProxyJob(const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager pm;
    QString error;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });
    pm.generate({clip});
    QElapsedTimer t;
    t.start();
    while (pm.isPending(clip) && t.elapsed() < 60000) QApplication::processEvents(QEventLoop::AllEvents, 50);
    QApplication::processEvents();
    return error;
}
#endif

// A hardware proxy run that fails is only blamed on the hardware encoder when the software retry of the same file
// works: a file that fails both ways (damaged source, full disk) must not switch the GPU off for the session
void testFallbackBlamesHardwareOnlyWhenSoftwareWorks(const QString& dir)
{
#ifdef Q_OS_UNIX
    const QString clip = Check::makeMedia(
        dir + "/blame.mp4",
        {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p"});
    if (!CHECK(!clip.isEmpty())) return;
    ProxyManager::setEncoder(E::Auto);

    // Every run fails (hardware and software): the hardware encoder stays usable
    {
        HardwareEncoders::fakeProbeForTests({"h264_nvenc"});
        const QByteArray oldPath = useFakeFfmpeg(dir + "/fail-all", "echo 'Invalid data found' >&2\nexit 1\n");
        const QString error = runProxyJob(clip);
        qputenv("PATH", oldPath);
        CHECK(!error.isEmpty());
        CHECK(!HardwareEncoders::isProxyHardwareBroken("h264_nvenc"));
        CHECK_EQ(HardwareEncoders::proxyHardwareEncoder(), QString("h264_nvenc"));
    }
    // Only the hardware run fails, software works: now the hardware encoder is off for the session
    {
        HardwareEncoders::fakeProbeForTests({"h264_nvenc"});
        const QByteArray oldPath = useFakeFfmpeg(dir + "/fail-hw",
                                                 "case \"$*\" in *h264_nvenc*) exit 1;; esac\n"
                                                 "for last; do :; done\nprintf proxy > \"$last\"\nexit 0\n");
        const QString error = runProxyJob(clip);
        qputenv("PATH", oldPath);
        CHECK(error.isEmpty());
        CHECK(HardwareEncoders::isProxyHardwareBroken("h264_nvenc"));
    }
    HardwareEncoders::resetForTests();
    QDir(ProxyManager::cacheDir()).removeRecursively();
#else
    Q_UNUSED(dir);
#endif
}

// ffmpeg cannot list its encoders (timed out behind a virus scanner, crashed): "unknown", not "none" - the hardware
// test encodes still run (as before the listing existed)
void testProbeWhenListingFails(const QString& dir)
{
#ifdef Q_OS_UNIX
    // Listing fails, every test encode works
    const QByteArray oldPath = useFakeFfmpeg(dir + "/no-list", "case \"$*\" in *-encoders*) exit 1;; esac\nexit 0\n");
    HardwareEncoders::resetForTests();
    const QVector<VideoEncoder> found = HardwareEncoders::available("h264");
    qputenv("PATH", oldPath);
    CHECK(found.contains(VideoEncoder::Nvenc));
    HardwareEncoders::resetForTests();
#else
    Q_UNUSED(dir);
#endif
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("proxy_hw_encode");
    I18n::install("de");
    QSettings().remove("proxy/encoder");
    QDir(ProxyManager::cacheDir()).removeRecursively();

    testArgumentAssembly();
    testSelectionAndSessionBroken();
    testSettingsAndDialog();

    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testProgramEncodersCache(tmp.path());

    if (Check::haveFfmpeg()) {
        Check::initEngine();
        testRuntimeFallback(tmp.path());
        testFallbackBlamesHardwareOnlyWhenSoftwareWorks(tmp.path());
        testProbeWhenListingFails(tmp.path());
    }

    QSettings().remove("proxy/encoder");
    QDir(ProxyManager::cacheDir()).removeRecursively();
    return Check::result();
}
