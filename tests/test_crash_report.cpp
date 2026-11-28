// SPDX-License-Identifier: AGPL-3.0-only
// Crash reports (app/CrashReport.h): a report of a test run (offscreen, --screenshot, --demo, --actions; an agent's
// package smoke test) stays in the folder but is never offered to the user; the user's own reports are. Only the
// header counts: the same words in the attached log do not make a report a test run's.
#include "check.h"

#include "app/CrashReport.h"

#include <QApplication>
#include <QDir>
#include <QFile>

namespace {

QString writeReport(const QString& name, const QByteArray& header, const QByteArray& rest = {})
{
    QDir().mkpath(CrashReport::directory());
    const QString path = QDir(CrashReport::directory()).filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return {};
    f.write("schneidi crash report\nVersion: 0.0.1 (test)\nStarted: 2026-11-25T22:11:04\n" + header
            + "Reason: SIGSEGV (invalid memory access)\n\nCall stack:\nschneidi(+0x1) [0x1]\n" + rest);
    return path;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("crash_report");
    QDir(CrashReport::directory()).removeRecursively();

    const QString user = writeReport("crash-20261125-221100.txt", {});
    const QString test = writeReport("crash-20261125-221104.txt", "Test run: yes\n");
    const QString logged = writeReport("crash-20261125-221110.txt", {},
                                       "\n--- log of the crashed run (schneidi.log) ---\nTest run: yes\n");
    // No call stack on some platforms: the header still ends at the reason
    const QString bare = QDir(CrashReport::directory()).filePath("crash-20261125-221120.txt");
    if (QFile f(bare); f.open(QIODevice::WriteOnly))
        f.write("schneidi crash report\nVersion: 0.0.1\nStarted: 2026-11-25T22:11:20\nReason: SIGSEGV\n\n"
                "(no call stack on this platform)\n\n--- log of the crashed run (schneidi.log) ---\nTest run: yes\n");
    CHECK(!CrashReport::isTestRun(bare));
    if (!CHECK(!user.isEmpty() && !test.isEmpty() && !logged.isEmpty())) return Check::result();

    CHECK(!CrashReport::isTestRun(user));
    CHECK(CrashReport::isTestRun(test));
    CHECK(!CrashReport::isTestRun(logged)); // only the header decides
    CHECK(!CrashReport::isTestRun(QDir(CrashReport::directory()).filePath("missing.txt")));

    const QStringList pending = CrashReport::pending();
    CHECK(pending.contains(user));
    CHECK(pending.contains(logged));
    Check::report(!pending.contains(test), "a test run's report is not offered", __FILE__, __LINE__, pending.join(", "));
    return Check::result();
}
