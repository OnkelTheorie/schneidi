// SPDX-License-Identifier: AGPL-3.0-only
// Background::endWithProgram (0.28.1): on Windows a child started by schneidi (ffmpeg for a proxy) ends when schneidi
// ends in any way. Before, a killed or crashed schneidi left the proxy ffmpeg reading a network drive at full speed.
#include "engine/Background.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QThread>
#include <QtTest>

#include <cstdio>
#include <cstring>

#if defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace {

// A child that lives long enough on its own (30 s) unless something ends it
void longChild(QProcess& p)
{
#if defined(Q_OS_WIN)
    p.start(QStringLiteral("ping"), {QStringLiteral("-n"), QStringLiteral("30"), QStringLiteral("127.0.0.1")});
#else
    p.start(QStringLiteral("sleep"), {QStringLiteral("30")});
#endif
}

bool processAlive(qint64 pid)
{
#if defined(Q_OS_WIN)
    const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, DWORD(pid));
    if (!h) return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    Q_UNUSED(pid);
    return false;
#endif
}

// "--helper": stands in for schneidi - starts a long child tied to it, prints the child's id, then waits to be killed
int helperMain()
{
    QProcess child;
    Background::lowerProcess(child); // the way ProxyManager starts ffmpeg
    longChild(child);
    if (!child.waitForStarted(5000)) return 2;
    std::printf("%lld\n", static_cast<long long>(child.processId()));
    std::fflush(stdout);
    QThread::sleep(60);
    return 0;
}

} // namespace

class TestEndWithProgram : public QObject {
    Q_OBJECT
private slots:
    void childIsInTheJob()
    {
#if !defined(Q_OS_WIN)
        QSKIP("job objects are Windows only (Linux: dieWithParent)");
#endif
        QProcess p;
        Background::endWithProgram(p);
        Background::endWithProgram(p); // twice: still fine
        longChild(p);
        QVERIFY(p.waitForStarted(5000));
        QVERIFY(Background::inProgramJob(p.processId()));
        p.kill();
        p.waitForFinished(5000);
        // the same QProcess started again is tied again
        longChild(p);
        QVERIFY(p.waitForStarted(5000));
        QVERIFY(Background::inProgramJob(p.processId()));
        p.kill();
        p.waitForFinished(5000);
    }

    void untiedChildIsNot()
    {
#if !defined(Q_OS_WIN)
        QSKIP("job objects are Windows only");
#endif
        QProcess p;
        longChild(p);
        QVERIFY(p.waitForStarted(5000));
        QVERIFY(!Background::inProgramJob(p.processId()));
        p.kill();
        p.waitForFinished(5000);
    }

    // The real case: the program is killed hard (task manager, crash) - its child must not live on
    void childDiesWhenProgramIsKilled()
    {
#if !defined(Q_OS_WIN)
        QSKIP("job objects are Windows only");
#endif
        QProcess helper;
        helper.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--helper")});
        QVERIFY(helper.waitForStarted(5000));
        QVERIFY(helper.waitForReadyRead(10000));
        const qint64 child = helper.readLine().trimmed().toLongLong();
        QVERIFY(child > 0);
        QVERIFY(processAlive(child));
        helper.kill(); // TerminateProcess: no chance to clean up
        QVERIFY(helper.waitForFinished(5000));
        QElapsedTimer t;
        t.start();
        while (processAlive(child) && t.elapsed() < 5000) QThread::msleep(50);
        QVERIFY2(!processAlive(child), "the child outlived the killed program");
    }
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--helper") == 0) return helperMain();
    TestEndWithProgram t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_end_with_program.moc"
