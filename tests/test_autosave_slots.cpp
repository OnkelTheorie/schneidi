// SPDX-License-Identifier: AGPL-3.0-only
// Backups remain distinct after the first nine slots, and a failed rename never destroys a backup.
#include "check.h"
#include "app/MainWindow.h"
#include "core/AppPaths.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "engine/Engine.h"
#include <QAbstractButton>
#include <QApplication>
#include <QDateTime>
#include <QLockFile>
#include <QMessageBox>
#include <QSettings>
#include <QTimer>
#include <memory>
#include <vector>

namespace {
struct Answerer {
    QTimer timer;
    Answerer()
    {
        timer.setInterval(10);
        QObject::connect(&timer, &QTimer::timeout, [] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                if (auto* yes = box->button(QMessageBox::Yes)) yes->click();
                else box->accept();
            }
        });
        timer.start();
    }
};

QByteArray bytes(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return f.readAll();
}
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    // isolateSettings already supplies a fresh per-run data folder. Qt's global test
    // mode on Linux would replace XDG_DATA_HOME with a shared .qttest folder instead.
    QCoreApplication::setOrganizationName("schneidi-tests");
    QCoreApplication::setApplicationName("schneidi-test-autosave-slots");
    qputenv("SCHNEIDI_SILENT_RESTORE", "0");
    const QString dir = AppPaths::writable(QStandardPaths::AppDataLocation);
    CHECK(QDir().mkpath(dir));
    QString error;
    {
        std::vector<std::unique_ptr<QLockFile>> occupied;
        for (int slot = 1; slot <= 9; ++slot) {
            auto lock = std::make_unique<QLockFile>(dir + QString("/autosave-%1.lock").arg(slot));
            CHECK(lock->tryLock(0));
            occupied.push_back(std::move(lock));
        }
        Engine a, b;
        if (!CHECK(a.init(&error)) || !CHECK(b.init(&error))) return Check::result();
        MainWindow first(&a), second(&b);
        first.editor()->toggleMarker(111);
        first.liveProject()->markModified();
        first.autosave();
        second.editor()->toggleMarker(222);
        second.liveProject()->markModified();
        second.autosave();
        const QStringList backups = QDir(dir).entryList({"autosave*.schneidi"}, QDir::Files);
        CHECK_EQ(backups.size(), 2);
        QSet<int> markers;
        for (const QString& name : backups) {
            ProjectData data;
            if (CHECK(ProjectFile::load(QDir(dir).filePath(name), &data, &error)))
                for (int marker : data.timeline.markers) markers.insert(marker);
        }
        CHECK(markers.contains(111));
        CHECK(markers.contains(222));
        QLockFile tenth(dir + "/autosave-10.lock"), eleventh(dir + "/autosave-11.lock");
        CHECK(!tenth.tryLock(0));
        CHECK(!eleventh.tryLock(0));
    }
    // A later window also finds orphaned backups beyond slot nine.
    {
        Engine engine;
        if (!CHECK(engine.init(&error))) return Check::result();
        MainWindow next(&engine);
        Answerer answer;
        CHECK(next.offerAutosaveRestore());
        const auto markers = next.liveProject()->timeline().markers;
        CHECK(markers.contains(111) || markers.contains(222));
    }
    for (const QString& name : QDir(dir).entryList({"autosave*"}, QDir::Files))
        CHECK(QFile::remove(QDir(dir).filePath(name)));
    // Occupy the old timestamp-only destination: a second broken backup in the same second must survive.
    const QByteArray recoverable("{\"recoverable_project_data\":\"keep these bytes\"");
    {
        const QDateTime now = QDateTime::currentDateTime();
        for (int seconds = 0; seconds < 30; ++seconds) {
            QFile old(dir + "/autosave-broken-" + now.addSecs(seconds).toString("yyyyMMdd-HHmmss") + ".schneidi");
            CHECK(old.open(QIODevice::WriteOnly));
            old.write("earlier broken backup");
        }
        const QString backup = dir + "/autosave.schneidi";
        QFile f(backup);
        CHECK(f.open(QIODevice::WriteOnly));
        CHECK_EQ(f.write(recoverable), recoverable.size());
        f.close();
        Engine engine;
        if (!CHECK(engine.init(&error))) return Check::result();
        MainWindow window(&engine);
        Answerer answer;
        CHECK(!window.offerAutosaveRestore());
        bool preserved = bytes(backup) == recoverable;
        for (const QString& name : QDir(dir).entryList({"autosave-broken-*.schneidi"}, QDir::Files))
            preserved = preserved || bytes(QDir(dir).filePath(name)) == recoverable;
        CHECK(preserved);
    }
    return Check::result();
}
