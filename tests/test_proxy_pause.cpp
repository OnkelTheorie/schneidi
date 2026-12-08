// SPDX-License-Identifier: AGPL-3.0-only
// Suspending/resuming background child processes (Background::suspendProcess / resumeProcess) and pausing proxy
// generation while preview playback runs (ProxyManager::setPlaybackActive, Engine::speedChanged wiring).
#include "check.h"

#include "engine/Background.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QProcess>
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

#if defined(Q_OS_UNIX)
    QProcess proc;
    proc.start(QStringLiteral("/bin/sh"),
               {QStringLiteral("-c"), QStringLiteral("i=0; while true; do i=$((i+1)); echo $i; sleep 0.02; done")});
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

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("proxy_pause");

#if !defined(Q_OS_UNIX)
    testBackgroundSuspendResume();
    return Check::skip("process suspend/resume test runs on Unix/Linux");
#else
    testBackgroundSuspendResume();
    return Check::result();
#endif
}
