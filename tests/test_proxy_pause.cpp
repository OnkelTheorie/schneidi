// SPDX-License-Identifier: AGPL-3.0-only
// Suspending/resuming background child processes (Background::suspendProcess / resumeProcess) and pausing proxy
// generation while preview playback runs (ProxyManager::setPlaybackActive, Engine::speedChanged wiring, status text).
#include "check.h"

#include "core/I18n.h"
#include "engine/Background.h"
#include "engine/Engine.h"
#include "engine/HardwareEncoders.h"
#include "engine/ProxyManager.h"
#include "ui/ProxyProgress.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

namespace {

void testBackgroundSuspendResume()
{
    // Safe no-op on a process that is not running
    {
        QProcess idle;
        Background::suspendProcess(idle);
        Background::resumeProcess(idle);
        CHECK_EQ(idle.state(), QProcess::NotRunning);
    }

#if defined(Q_OS_UNIX) || defined(Q_OS_WIN)
    QProcess proc;
#if defined(Q_OS_WIN)
    // NtSuspendProcess (the colleague's platform): a cmd counting loop as the busy child
    proc.setProgram(QStringLiteral("cmd.exe"));
    proc.setNativeArguments(QStringLiteral("/c \"for /L %i in (1,1,100000000) do @echo %i\""));
    proc.start();
#else
    proc.start(QStringLiteral("/bin/sh"),
               {QStringLiteral("-c"), QStringLiteral("i=0; while true; do i=$((i+1)); echo $i; sleep 0.02; done")});
#endif
    if (!CHECK(proc.waitForStarted(5000))) return;

    // Wait until the child has produced at least one line so we know it is actively running
    QByteArray initial;
    QElapsedTimer t;
    t.start();
    while (initial.isEmpty() && t.elapsed() < 3000) {
        proc.waitForReadyRead(50);
        initial += proc.readAllStandardOutput();
    }
    if (!CHECK(!initial.isEmpty())) {
        proc.kill();
        proc.waitForFinished(1000);
        return;
    }

    // Suspend: after draining any line already in flight, output must stop advancing
    Background::suspendProcess(proc);
    QTest::qWait(60);
    proc.readAllStandardOutput(); // drain anything emitted right before SIGSTOP took effect
    QTest::qWait(220);
    const QByteArray whileSuspended = proc.readAllStandardOutput();
    CHECK(whileSuspended.isEmpty());

    // Resume: output must advance again promptly
    Background::resumeProcess(proc);
    QByteArray afterResume;
    t.restart();
    while (afterResume.count('\n') < 2 && t.elapsed() < 2000) {
        proc.waitForReadyRead(50);
        afterResume += proc.readAllStandardOutput();
    }
    CHECK(afterResume.count('\n') >= 2);

    // Clean up and verify no-op after exit
    proc.kill();
    CHECK(proc.waitForFinished(2000));
    Background::suspendProcess(proc);
    Background::resumeProcess(proc);
#endif
}

#if defined(Q_OS_UNIX)
// Scoped fake "ffmpeg" first in PATH (Bundle::tool finds it there)
struct FakeFfmpeg {
    QByteArray oldPath;
    FakeFfmpeg(const QString& dir, const QByteArray& body)
    {
        QDir().mkpath(dir);
        QFile f(dir + "/ffmpeg");
        if (CHECK(f.open(QIODevice::WriteOnly))) {
            f.write("#!/bin/sh\n" + body);
            f.close();
            f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
        }
        oldPath = qgetenv("PATH");
        qputenv("PATH", dir.toUtf8() + ':' + oldPath);
    }
    ~FakeFfmpeg() { qputenv("PATH", oldPath); }
};

bool waitFor(int timeoutMs, const std::function<bool()>& pred)
{
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < timeoutMs) QApplication::processEvents(QEventLoop::AllEvents, 20);
    QApplication::processEvents();
    return pred();
}

// Fake ffmpeg script that ticks progress for a 5 s clip: `steps` steps of 25 ms each, optionally touching `marker`
QByteArray tickingFfmpeg(int steps, const QString& marker = {})
{
    QByteArray body;
    if (!marker.isEmpty()) body += "touch '" + marker.toUtf8() + "'\n";
    body += "for last; do :; done\n";
    body += "i=0\n";
    body += "while [ \"$i\" -lt " + QByteArray::number(steps) + " ]; do\n";
    body += "  i=$((i + 1))\n";
    body += "  echo \"out_time_us=$((i * 5000000 / " + QByteArray::number(steps) + "))\"\n";
    body += "  sleep 0.025\n";
    body += "done\n";
    body += "printf proxy > \"$last\"\n";
    body += "exit 0\n";
    return body;
}

void testProxySuspendResume(const QString& dir, const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    FakeFfmpeg fake(dir + "/fake-suspend", tickingFfmpeg(40));

    ProxyManager pm;
    ProxyProgress* progress = ProxyProgress::of(&pm);
    QString error;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });

    pm.generate({clip});
    if (!CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) return;

    // Playback starts -> running ffmpeg is suspended, progress freezes, status text notes the pause
    pm.setPlaybackActive(true);
    CHECK(pm.isPaused());
    CHECK(progress->text().contains(T("pausiert")));

    QTest::qWait(80);
    QApplication::processEvents();
    const int frozenPct = pm.progressOf(clip);
    CHECK(frozenPct > 0 && frozenPct < 100);

    QTest::qWait(300);
    QApplication::processEvents();
    CHECK_EQ(pm.progressOf(clip), frozenPct);
    CHECK(pm.isPending(clip));
    CHECK(!pm.hasProxy(clip));

    // Playback stops -> ffmpeg resumes promptly and finishes the proxy
    pm.setPlaybackActive(false);
    CHECK(!pm.isPaused());
    CHECK(!progress->text().contains(T("pausiert")));

    CHECK(waitFor(10000, [&] { return !pm.isPending(clip); }));
    CHECK(error.isEmpty());
    CHECK(pm.hasProxy(clip));
}

void testDeferredLaunchWhilePlaying(const QString& dir, const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    const QString marker = dir + "/deferred-started";
    FakeFfmpeg fake(dir + "/fake-deferred", tickingFfmpeg(10, marker));

    ProxyManager pm;
    ProxyProgress* progress = ProxyProgress::of(&pm);
    pm.setPlaybackActive(true);
    pm.generate({clip});

    // Wait for probe thread to finish and park the launch while playback is active
    CHECK(waitFor(5000, [&] { return pm.isPaused(); }));
    QTest::qWait(150);
    QApplication::processEvents();
    CHECK(!QFileInfo::exists(marker)); // ffmpeg did not even start while playback was active
    CHECK(pm.isPending(clip));
    CHECK(!pm.hasProxy(clip));
    CHECK(progress->text().contains(T("pausiert")));

    // Stop playback -> ffmpeg launches and finishes
    pm.setPlaybackActive(false);
    CHECK(!pm.isPaused());
    CHECK(waitFor(10000, [&] { return !pm.isPending(clip); }));
    CHECK(QFileInfo::exists(marker));
    CHECK(pm.hasProxy(clip));
}

void testCancelAndDestroyWhileSuspended(const QString& dir, const QString& clip, const QString& clip2)
{
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    FakeFfmpeg fake(dir + "/fake-cancel", tickingFfmpeg(400));

    // cancel() while suspended must terminate promptly (no 3 s waitForFinished timeout)
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        pm.generate({clip});
        if (CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) {
            pm.setPlaybackActive(true);
            CHECK(pm.isPaused());
            QElapsedTimer t;
            t.start();
            pm.cancel({clip});
            CHECK(t.elapsed() < 1500);
            CHECK(!pm.isPending(clip));
            CHECK(!pm.hasProxy(clip));
            CHECK(!pm.isPaused());
        }
    }

    // cancelAll() while suspended with multiple queued items
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        pm.generate({clip, clip2});
        if (CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) {
            pm.setPlaybackActive(true);
            CHECK(pm.isPaused());
            QElapsedTimer t;
            t.start();
            pm.cancelAll();
            CHECK(t.elapsed() < 1500);
            CHECK_EQ(pm.pendingCount(), 0);
            CHECK(!pm.isPaused());
        }
    }

    // remove() while suspended
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        pm.generate({clip});
        if (CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) {
            pm.setPlaybackActive(true);
            CHECK(pm.isPaused());
            QElapsedTimer t;
            t.start();
            pm.remove({clip});
            CHECK(t.elapsed() < 1500);
            CHECK(!pm.isPending(clip));
            CHECK(!pm.isPaused());
        }
    }

    // Destructor while suspended must not hang
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        QElapsedTimer t;
        {
            ProxyManager pm;
            pm.generate({clip});
            if (CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) {
                pm.setPlaybackActive(true);
                CHECK(pm.isPaused());
                t.start();
            }
        }
        if (t.isValid()) CHECK(t.elapsed() < 1500);
    }
}

void testShortTapsAndIdempotency(const QString& dir, const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    FakeFfmpeg fake(dir + "/fake-taps", tickingFfmpeg(25));

    ProxyManager pm;
    QString error;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });
    pm.generate({clip});
    if (!CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) return;

    // Duplicate calls and short 0.15 s taps must not leave the process stuck suspended
    pm.setPlaybackActive(true);
    pm.setPlaybackActive(true);
    QTest::qWait(150);
    pm.setPlaybackActive(false);
    pm.setPlaybackActive(false);
    QTest::qWait(60);
    pm.setPlaybackActive(true);
    QTest::qWait(150);
    pm.setPlaybackActive(false);

    CHECK(waitFor(10000, [&] { return !pm.isPending(clip); }));
    CHECK(error.isEmpty());
    CHECK(pm.hasProxy(clip));
}

void testHardwareRetryWithPlaybackPause(const QString& dir, const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager::setEncoder(ProxyManager::Encoder::Auto);
    HardwareEncoders::fakeProbeForTests({QStringLiteral("h264_nvenc")});
    const QString swMarker = dir + "/hw-retry-sw-started";
    FakeFfmpeg fake(dir + "/fake-hw-retry",
                    "case \"$*\" in\n"
                    "  *h264_nvenc*)\n"
                    "    echo 'out_time_us=100000'\n"
                    "    sleep 0.15\n"
                    "    exit 1\n"
                    "    ;;\n"
                    "esac\n"
                    "touch '" + swMarker.toUtf8() + "'\n"
                    "for last; do :; done\n"
                    "printf proxy > \"$last\"\n"
                    "exit 0\n");

    ProxyManager pm;
    QString error;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });
    pm.generate({clip});
    if (!CHECK(waitFor(5000, [&] { return pm.progressOf(clip) > 0; }))) {
        HardwareEncoders::resetForTests();
        return;
    }

    // Suspend while the hardware attempt is running, then resume: hardware fails, software retry succeeds and marks HW broken
    pm.setPlaybackActive(true);
    CHECK(pm.isPaused());
    QTest::qWait(250);
    QApplication::processEvents();
    CHECK(!QFileInfo::exists(swMarker)); // HW attempt was suspended, did not fail yet

    pm.setPlaybackActive(false);
    CHECK(waitFor(10000, [&] { return !pm.isPending(clip); }));
    CHECK(error.isEmpty());
    CHECK(QFileInfo::exists(swMarker));
    CHECK(pm.hasProxy(clip));
    CHECK(HardwareEncoders::isProxyHardwareBroken(QStringLiteral("h264_nvenc")));

    HardwareEncoders::resetForTests();
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
}

void testEngineSpeedWiring(const QString& dir, const QString& clip)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    FakeFfmpeg fake(dir + "/fake-engine", tickingFfmpeg(40));

    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    Timeline tl;
    tl.video.resize(1);
    Clip c;
    c.id = 1;
    c.mediaPath = clip;
    c.in = 0;
    c.out = 124; // 5 s at 25 fps
    tl.video[0].clips << c;
    engine.updateTimeline(tl);
    engine.showTimeline(0);

    ProxyManager* pm = engine.proxies();
    pm->generate({clip});
    if (!CHECK(waitFor(5000, [&] { return pm->progressOf(clip) > 0; }))) return;

    // Engine::play() -> speedChanged(!= 0) -> ProxyManager suspends ffmpeg
    engine.play();
    QApplication::processEvents();
    CHECK(engine.speed() != 0.0);
    CHECK(pm->isPaused());

    QTest::qWait(80);
    QApplication::processEvents();
    const int frozenPct = pm->progressOf(clip);
    QTest::qWait(250);
    QApplication::processEvents();
    CHECK_EQ(pm->progressOf(clip), frozenPct);

    // Engine::pause() -> speedChanged(0) -> ProxyManager resumes ffmpeg and finishes
    engine.pause();
    QApplication::processEvents();
    CHECK_EQ(engine.speed(), 0.0);
    CHECK(!pm->isPaused());
    CHECK(waitFor(10000, [&] { return !pm->isPending(clip); }));
    CHECK(pm->hasProxy(clip));
}
#endif

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("proxy_pause");
    I18n::install("de");
    QSettings().remove("proxy/encoder");
    QDir(ProxyManager::cacheDir()).removeRecursively();

#if !defined(Q_OS_UNIX)
    testBackgroundSuspendResume(); // the proxy cases below use a shell script as a fake ffmpeg
    return Check::result();
#else
    testBackgroundSuspendResume();

    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    Check::initEngine();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();

    const QString clip = Check::makeMedia(
        tmp.path() + "/clip.mp4",
        {"-f", "lavfi", "-i", "testsrc2=size=160x90:rate=25:duration=5", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p"});
    const QString clip2 = Check::makeMedia(
        tmp.path() + "/clip2.mp4",
        {"-f", "lavfi", "-i", "testsrc2=size=160x90:rate=25:duration=5", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p"});
    if (!CHECK(!clip.isEmpty() && !clip2.isEmpty())) return Check::result();

    testProxySuspendResume(tmp.path(), clip);
    testDeferredLaunchWhilePlaying(tmp.path(), clip);
    testCancelAndDestroyWhileSuspended(tmp.path(), clip, clip2);
    testShortTapsAndIdempotency(tmp.path(), clip);
    testHardwareRetryWithPlaybackPause(tmp.path(), clip);
    testEngineSpeedWiring(tmp.path(), clip);

    QSettings().remove("proxy/encoder");
    QDir(ProxyManager::cacheDir()).removeRecursively();
    return Check::result();
#endif
}
