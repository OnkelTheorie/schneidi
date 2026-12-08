// SPDX-License-Identifier: AGPL-3.0-only
// Cleaning up the proxy folder (engine/ProxyCleanup): which proxy files go and why – the original is gone, changed,
// used by no open or recent project, made at another size, a half-written leftover, a proxy without a note (older
// version) – and which stay: the open project's proxies (never deleted), those of recent projects, the file being
// written, and anything in the folder that is not a proxy. A dry run (plan) deletes nothing; apply deletes exactly
// the plan and reports the bytes. The proxy's note names its original; deleting a proxy deletes its note too.
// The dialog: Cancel deletes nothing, confirming deletes the plan, nothing to do is said. Needs no ffmpeg: a proxy's
// name only depends on path, size and modification time of its original.
// ProxyManager's own deleting: a removal the system refuses at first (Windows: a decoder still holds the file; here a
// read-only folder) tells the decoders to let go (releaseProxyFile), counts the proxy as gone meanwhile and deletes it
// on the retry - or keeps it and says why when it stays blocked, and leaves a proxy made anew meanwhile alone. Removing
// or canceling a proxy being made (stopCurrent) stops its ffmpeg, deletes the half-written file and goes on with the
// next one; a cancel while the source is still probed never starts ffmpeg (these parts need ffmpeg for a test video and
// use a shell script as the fake ffmpeg, Unix only).
#include "check.h"

#include "app/ProxyCleanupDialog.h"
#include "core/CompGraph.h"
#include "core/ProjectFile.h"
#include "engine/ProxyCleanup.h"
#include "engine/ProxyManager.h"
#include "engine/picture/CompCutout.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <functional>
#include <utility>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {

void writeFile(const QString& path, qint64 bytes)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    f.write(QByteArray(int(bytes), 'x'));
}

// A finished proxy of `original` (bytes big) with its note, as ProxyManager leaves it
QString makeProxy(const QString& original, qint64 bytes, int maxSize = ProxyManager::kMaxSize)
{
    const QString proxy = ProxyManager::proxyPath(original);
    writeFile(proxy, bytes);
    ProxyCleanup::writeNote(proxy, original, maxSize);
    return proxy;
}

const ProxyCleanup::Item* find(const ProxyCleanup::Plan& p, const QString& file)
{
    for (const ProxyCleanup::Item& it : p.items)
        if (it.file == QFileInfo(file).absoluteFilePath()) return &it;
    return nullptr;
}

Clip clip(int id, const QString& path)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.out = 24;
    return c;
}

// The dialog (Playback › Clean Up Proxy Media…, Media Pool): says what goes and how much, lists each file with why and
// its size; Cancel deletes nothing, the button with the size deletes exactly that, nothing to do is said.
// PROXY_CLEANUP_DUMP=<png>: picture of the dialog.
void testDialog(const QString& folder)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    QDir().mkpath(ProxyManager::cacheDir());
    QSettings().setValue("recentProjects", QStringList{});
    auto original = [&](const QString& name) {
        const QString p = folder + "/" + name;
        writeFile(p, 100);
        return p;
    };
    const QString kept = original("dialog-open.mp4");
    const QString a = original("dialog-a.mp4"), b = original("dialog-b.mp4");
    const QString keptProxy = makeProxy(kept, 2000);
    const QString pa = makeProxy(a, 3 * 1024 * 1024);
    const QString pb = makeProxy(b, 1024 * 1024);
    QFile::remove(b); // its original is gone
    qint64 expected = 0;
    for (const QString& f : {pa, pb}) expected += QFileInfo(f).size() + QFileInfo(ProxyCleanup::notePath(f)).size();
    ProjectData open;
    open.media << MediaInfo{kept, "dialog-open.mp4", 25, true, true, false};
    const auto getOpen = [&open] { return open; }; // the open project as it is now (a copy, like the app's)
    ProxyManager pm;

    QString text;
    QStringList rows; // "file|reason|size"
    bool shown = false;
    // while: runs inside the dialog before answering (the project changing while it is open)
    auto answer = [&](const char* button, std::function<void()> whileOpen = {}) {
        shown = false;
        rows.clear();
        QTimer::singleShot(300, [&, button, whileOpen] {
            QWidget* w = QApplication::activeModalWidget();
            if (!w) return;
            shown = true;
            if (auto* box = qobject_cast<QMessageBox*>(w)) { // nothing to do
                text = box->text();
                for (QAbstractButton* b : box->buttons()) return b->click();
            }
            auto* dialog = qobject_cast<QDialog*>(w);
            if (auto* summary = w->findChild<QLabel*>("summary")) text = summary->text();
            if (auto* list = w->findChild<QTreeWidget*>("items"))
                for (int i = 0; i < list->topLevelItemCount(); ++i) {
                    const QTreeWidgetItem* it = list->topLevelItem(i);
                    rows << it->text(0) + "|" + it->text(1) + "|" + it->text(2);
                }
            static bool dumped = false; // the first one (two files listed)
            if (const QByteArray dump = qgetenv("PROXY_CLEANUP_DUMP"); !dump.isEmpty() && !std::exchange(dumped, true)) {
                QApplication::processEvents();
                w->grab().save(QString::fromLocal8Bit(dump));
            }
            if (whileOpen) whileOpen();
            if (auto* free = w->findChild<QPushButton*>("free"); free && qstrcmp(button, "free") == 0) free->click();
            else if (dialog) dialog->reject();
        });
    };
    answer("cancel");
    CHECK_EQ(ProxyCleanupDialog::run(nullptr, getOpen, &pm), 0);
    CHECK(shown);
    std::printf("       %s\n       %s\n", qPrintable(text), qPrintable(rows.join("\n       ")));
    CHECK(text.startsWith("2 von 3"));
    CHECK(text.contains(ProxyCleanup::sizeText(expected)));
    if (CHECK_EQ(rows.size(), 2)) { // largest first
        CHECK(rows[0].startsWith("dialog-a.mp4|" + ProxyCleanup::reasonText(ProxyCleanup::Reason::Unused) + "|"));
        CHECK(rows[1].startsWith("dialog-b.mp4|" + ProxyCleanup::reasonText(ProxyCleanup::Reason::Missing) + "|"));
        CHECK(rows[0].endsWith(ProxyCleanup::sizeText(QFileInfo(pa).size() + QFileInfo(ProxyCleanup::notePath(pa)).size())));
    }
    CHECK(QFileInfo::exists(pa) && QFileInfo::exists(pb)); // canceled: nothing deleted

    // The project takes dialog-a.mp4 while the dialog is open (an AI session imports it): its proxy stays
    answer("free", [&] { open.media << MediaInfo{a, "dialog-a.mp4", 25, true, true, false}; });
    CHECK_EQ(ProxyCleanupDialog::run(nullptr, getOpen, &pm),
             QFileInfo(pb).size() + QFileInfo(ProxyCleanup::notePath(pb)).size());
    CHECK(QFileInfo::exists(pa) && !QFileInfo::exists(pb));
    open.media.removeLast();

    answer("free");
    CHECK_EQ(ProxyCleanupDialog::run(nullptr, getOpen, &pm), QFileInfo(pa).size() + QFileInfo(ProxyCleanup::notePath(pa)).size());
    CHECK(!QFileInfo::exists(pa) && !QFileInfo::exists(pb));
    CHECK(QFileInfo::exists(keptProxy));

    // Nothing left to do: says so
    answer("cancel");
    CHECK_EQ(ProxyCleanupDialog::run(nullptr, getOpen, &pm), 0);
    CHECK(shown);
    CHECK(text.startsWith("Nichts aufzuräumen"));

    // A cutout analysis committed while the dialog is open (a node names it now): it stays; its autosave keeps
    // another one; an unused one goes
    {
        QDir().mkpath(Picture::Comp::cutoutCacheDir());
        const auto matte = [](const QString& id) {
            writeFile(Picture::Comp::cutoutCachePath(id), 4096);
            return Picture::Comp::cutoutCachePath(id);
        };
        const QString fresh = matte("dialogfresh"), saved = matte("dialogsaved"), stale = matte("dialogstale");
        const auto withCutout = [&](const QString& id) {
            ProjectData d;
            Clip c = clip(1, kept);
            EffectInstance e;
            e.effectId = Comp::kEffectId;
            CompGraph g;
            g.nodes << CompNode{1, "clip", {}} << CompNode{2, "cutout", {}};
            g.links << CompLink{1, 2, "src"};
            g.out = 2;
            Comp::setGraph(e, g);
            e.params[CompGraph::paramKey(2, "cache")] = id;
            c.effects << e;
            d.timeline.video << Track{};
            d.timeline.video[0].clips << c;
            return d;
        };
        const QString autosave = folder + "/autosave.schneidi";
        CHECK(ProjectFile::save(withCutout("dialogsaved"), autosave, nullptr));
        answer("free", [&] { open.timeline = withCutout("dialogfresh").timeline; });
        CHECK(ProxyCleanupDialog::run(nullptr, getOpen, &pm, {autosave}) > 0);
        CHECK(QFileInfo::exists(fresh));
        CHECK(QFileInfo::exists(saved));
        CHECK(!QFileInfo::exists(stale));
        QFile::remove(fresh);
        QFile::remove(saved);
    }
}


bool waitFor(int timeoutMs, const std::function<bool()>& pred)
{
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < timeoutMs) QApplication::processEvents(QEventLoop::AllEvents, 20);
    QApplication::processEvents();
    return pred();
}

#ifdef Q_OS_UNIX
// The cache folder made read-only: deleting a proxy in it fails like a file a Windows decoder still holds open.
// Unlocked again on destruction (or by hand: the decoders let go)
struct LockedFolder {
    QString dir;
    QFileDevice::Permissions was;
    explicit LockedFolder(const QString& d) : dir(d), was(QFileInfo(d).permissions())
    {
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    }
    ~LockedFolder() { unlock(); }
    void unlock() { QFile::setPermissions(dir, was); }
    // Root (a container) deletes in read-only folders anyway: nothing to simulate then
    bool blocks() const
    {
        const QString probe = dir + "/lock-probe";
        QFile::setPermissions(dir, was);
        writeFile(probe, 1);
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        if (QFile::remove(probe)) return false;
        QFile::setPermissions(dir, was);
        QFile::remove(probe); // no leftover in the cache folder
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        return true;
    }
};

// A removal blocked at first: the proxy counts as gone right away (the preview reads the original and does not open
// the proxy again), the decoders are told to let go, and the retry deletes proxy and note
void testBlockedRemoval(const QString& folder)
{
    QDir(ProxyManager::cacheDir()).removeRecursively();
    QDir().mkpath(ProxyManager::cacheDir());
    const QString original = folder + "/blocked.mp4";
    writeFile(original, 100);

    // Released by the decoders: the retry deletes it
    {
        const QString proxy = makeProxy(original, 2000);
        ProxyManager pm;
        LockedFolder lock(ProxyManager::cacheDir());
        if (!lock.blocks()) {
            std::printf("       blocked removal: skipped (deleting in a read-only folder works here, root?)\n");
            return;
        }
        QStringList released;
        QObject::connect(&pm, &ProxyManager::releaseProxyFile, [&](const QString& path) {
            released << path;
            lock.unlock(); // the engine's decoders closed the file
        });
        QSignalSpy changed(&pm, &ProxyManager::proxyChanged);
        QSignalSpy failed(&pm, &ProxyManager::failed);
        CHECK(pm.hasProxy(original));
        pm.remove({original});
        CHECK_EQ(released, QStringList{proxy}); // right away
        CHECK(QFileInfo::exists(proxy));       // still blocked
        CHECK(!pm.hasProxy(original));
        CHECK_EQ(pm.resolve(original), original);
        CHECK_EQ(changed.count(), 1); // the preview resolves to the original now
        CHECK(waitFor(3000, [&] { return !QFileInfo::exists(proxy); }));
        CHECK(waitFor(1000, [&] { return changed.count() == 2; }));
        CHECK_EQ(released, (QStringList{proxy, proxy})); // again right before the retry
        CHECK(!QFileInfo::exists(ProxyCleanup::notePath(proxy)));
        CHECK_EQ(failed.count(), 0);
        CHECK(!pm.hasProxy(original));
        // A later removal of the gone proxy is quiet
        pm.remove({original});
        CHECK_EQ(released.size(), 2);
        CHECK_EQ(failed.count(), 0);
    }

    // Still blocked on the retry: kept with its note, said why, used again
    {
        const QString proxy = makeProxy(original, 2000);
        ProxyManager pm;
        LockedFolder lock(ProxyManager::cacheDir());
        int released = 0;
        QObject::connect(&pm, &ProxyManager::releaseProxyFile, [&](const QString&) { ++released; });
        QString why;
        QObject::connect(&pm, &ProxyManager::failed, [&](const QString& p, const QString& m) {
            if (p == original) why = m;
        });
        pm.remove({original, original}); // twice: the second waits for the first one's retry
        CHECK_EQ(released, 1);
        CHECK(!pm.hasProxy(original));
        CHECK(waitFor(3000, [&] { return !why.isEmpty(); }));
        CHECK_EQ(released, 2); // once more before the one retry
        CHECK(QFileInfo::exists(proxy));
        CHECK(QFileInfo::exists(ProxyCleanup::notePath(proxy)));
        CHECK(pm.hasProxy(original));
        lock.unlock();
        pm.remove({original});
        CHECK(!QFileInfo::exists(proxy));
    }

    // A new proxy was made while the retry waited (another file under the same name): the retry leaves it alone
    {
        const QString proxy = makeProxy(original, 2000);
        ProxyManager pm;
        LockedFolder lock(ProxyManager::cacheDir());
        bool remade = false;
        QObject::connect(&pm, &ProxyManager::releaseProxyFile, [&](const QString&) {
            if (std::exchange(remade, true)) return;
            lock.unlock();
            writeFile(proxy, 3000); // another schneidi made it again meanwhile
        });
        QSignalSpy failed(&pm, &ProxyManager::failed);
        QSignalSpy changed(&pm, &ProxyManager::proxyChanged);
        pm.remove({original});
        CHECK(waitFor(3000, [&] { return changed.count() == 2; }));
        QTest::qWait(100);
        CHECK(QFileInfo::exists(proxy));
        CHECK_EQ(QFileInfo(proxy).size(), 3000);
        CHECK(pm.hasProxy(original)); // resolved again: the new proxy is used
        CHECK_EQ(failed.count(), 0);
        pm.remove({original});
    }
    QFile::remove(original);
}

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

// The software encoder for one test, reset even when a failed check returns early (no leak into later runs)
struct SoftwareEncoder {
    SoftwareEncoder() { QSettings().setValue("proxy/encoder", "software"); }
    ~SoftwareEncoder() { QSettings().remove("proxy/encoder"); }
};

QStringList partFiles()
{
    return QDir(ProxyManager::cacheDir()).entryList({"*.part.mp4"}, QDir::Files);
}

// Stopping the proxy being made (stopCurrent): by remove, cancel, before ffmpeg started and on destruction
void testStopRunning(const QString& folder, const QString& slow, const QString& fast)
{
    const SoftwareEncoder software;
    const QString started = folder + "/stop-started";
    // Writes its part file at once, then takes ~10 s for `slow`; `fast` is done right away. Logs each encoding start
    FakeFfmpeg fake(folder + "/fake-stop",
                    "case \"$*\" in *-filters*) exit 0;; esac\n"
                    "echo x >> '" + started.toUtf8() + "'\n"
                    "for last; do :; done\n"
                    "printf part > \"$last\"\n"
                    "case \"$*\" in\n"
                    "  *slow.mp4*) i=0; while [ \"$i\" -lt 400 ]; do i=$((i + 1)); "
                    "echo \"out_time_us=$((i * 12500))\"; sleep 0.025; done;;\n"
                    "esac\n"
                    "printf proxy > \"$last\"\n"
                    "exit 0\n");
    auto starts = [&] {
        QFile f(started);
        return f.open(QIODevice::ReadOnly) ? int(f.readAll().count('\n')) : 0;
    };

    // remove() while it is made: ffmpeg stops, the half-written file goes, the next one is made
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        QSignalSpy queue(&pm, &ProxyManager::queueChanged);
        QSignalSpy changed(&pm, &ProxyManager::proxyChanged);
        QString error;
        QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { error = m; });
        pm.generate({slow, fast});
        if (!CHECK(waitFor(5000, [&] { return pm.progressOf(slow) > 0; }))) return;
        const QString part = pm.writing();
        CHECK(QFileInfo::exists(part));
        CHECK_EQ(pm.current(), slow);
        queue.clear();
        changed.clear();
        pm.remove({slow});
        CHECK(!QFileInfo::exists(part));
        CHECK(!pm.isPending(slow));
        CHECK_EQ(pm.progressOf(slow), -1);
        CHECK(queue.count() >= 1); // the status display updates
        bool slowChanged = false;
        for (const QList<QVariant>& args : changed) slowChanged |= args.value(0).toString() == slow;
        CHECK(slowChanged);
        CHECK_EQ(pm.current(), fast); // the next one goes on
        CHECK(waitFor(10000, [&] { return pm.pendingCount() == 0; }));
        CHECK(pm.hasProxy(fast));
        CHECK(!pm.hasProxy(slow));
        CHECK(!QFileInfo::exists(ProxyManager::proxyPath(slow)));
        CHECK(partFiles().isEmpty());
        CHECK(error.isEmpty());
    }

    // cancel() while it is made: the same, nothing left in the folder
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        pm.generate({slow});
        if (!CHECK(waitFor(5000, [&] { return pm.progressOf(slow) > 0; }))) return;
        CHECK_EQ(partFiles().size(), 1);
        pm.cancel({slow});
        CHECK(pm.writing().isEmpty());
        CHECK_EQ(pm.pendingCount(), 0);
        CHECK(partFiles().isEmpty());
        CHECK(!pm.hasProxy(slow));
    }

    // Canceled while its source is still probed: ffmpeg never starts (the probe's result expires)
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        ProxyManager pm;
        const int before = starts();
        pm.generate({fast});
        CHECK(pm.isPending(fast));
        pm.cancel({fast});
        CHECK(!pm.isPending(fast));
        // Until the probe thread is done (its result arrived and expired), not just a while: a slow probe would
        // otherwise still be running when the manager goes, and the expiry never be exercised
        CHECK(waitFor(5000, [&] {
            for (const QThread* t : pm.findChildren<QThread*>(Qt::FindDirectChildrenOnly))
                if (!t->isFinished()) return false;
            return true;
        }));
        QTest::qWait(200); // its queued result is handled; an ffmpeg started by mistake has logged itself by now
        CHECK_EQ(starts(), before);
        CHECK(!pm.hasProxy(fast));
        CHECK(partFiles().isEmpty());
    }

    // Destroyed while it is made (the app closes): no half-written file stays behind
    {
        QDir(ProxyManager::cacheDir()).removeRecursively();
        QString part;
        {
            ProxyManager pm;
            pm.generate({slow});
            if (CHECK(waitFor(5000, [&] { return pm.progressOf(slow) > 0; }))) part = pm.writing();
        }
        CHECK(!part.isEmpty() && !QFileInfo::exists(part));
        CHECK(partFiles().isEmpty());
    }
}
#endif

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("proxy_cleanup");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    QDir(ProxyManager::cacheDir()).removeRecursively(); // test paths (QStandardPaths test mode)
    QDir().mkpath(ProxyManager::cacheDir());
    const QString dir = ProxyManager::cacheDir();

    auto original = [&](const char* name, qint64 bytes = 1000) {
        const QString p = tmp.filePath(name);
        writeFile(p, bytes);
        return p;
    };
    const QString open = original("open.mp4");       // used by the open project
    const QString recent = original("recent.mp4");   // used by a recently opened project
    const QString unused = original("unused.mp4");   // there, but no project uses it
    const QString gone = original("gone.mp4");       // deleted after its proxy was made
    const QString changed = original("changed.mp4"); // changed after its proxy was made
    const QString small = original("small.mp4");     // proxy made at another size
    const QString busy = original("busy.mp4");       // its proxy is being written right now

    const QString openProxy = makeProxy(open, 5000);
    const QString recentProxy = makeProxy(recent, 4000);
    const QString unusedProxy = makeProxy(unused, 3000);
    const QString goneProxy = makeProxy(gone, 2500);
    QFile::remove(gone);
    const QString changedProxy = makeProxy(changed, 2000);
    writeFile(changed, 1500); // other size: maps to another proxy now
    const QString otherSizeProxy = makeProxy(small, 1800, ProxyManager::kMaxSize * 2);
    // Older version: no note, its original is unknown
    const QString noNote = ProxyManager::proxyPath(tmp.filePath("whatever.mp4"));
    writeFile(noNote, 1200);
    // Half-written files: one from a crash, one being written now, one of the open project's file (may be on its way)
    const QString crashPart = ProxyManager::proxyPath(unused).chopped(4) + ".1a2b3c4d.part.mp4";
    writeFile(crashPart, 700);
    const QString oldCrashPart = ProxyManager::proxyPath(unused).chopped(4) + ".part.mp4"; // name before 0.18
    writeFile(oldCrashPart, 650);
    const QString busyPart = ProxyManager::proxyPath(busy).chopped(4) + ".part.mp4";
    writeFile(busyPart, 600);
    const QString openPart = ProxyManager::proxyPath(open).chopped(4) + ".part.mp4";
    writeFile(openPart, 500);
    // A note whose proxy is gone
    const QString orphanNote = dir + "/" + QString(40, 'a') + ".json";
    writeFile(orphanNote, 50);
    // Not ours: never touched
    const QString foreign1 = dir + "/readme.txt", foreign2 = dir + "/my-own.mp4";
    writeFile(foreign1, 10);
    writeFile(foreign2, 10);

    // ---- Dry run
    const QStringList keep{open, recent};
    const ProxyCleanup::Plan plan = ProxyCleanup::plan(keep, {busyPart});
    std::printf("       plan: %d files, %lld bytes, kept %d (%lld bytes)\n", int(plan.items.size()), plan.bytes, plan.kept,
                plan.keptBytes);
    auto reasonOf = [&](const QString& f) { const auto* it = find(plan, f); return it ? int(it->reason) : -1; };
    CHECK_EQ(reasonOf(unusedProxy), int(ProxyCleanup::Reason::Unused));
    CHECK_EQ(reasonOf(goneProxy), int(ProxyCleanup::Reason::Missing));
    CHECK_EQ(reasonOf(changedProxy), int(ProxyCleanup::Reason::Changed));
    CHECK_EQ(reasonOf(otherSizeProxy), int(ProxyCleanup::Reason::OtherSize));
    CHECK_EQ(reasonOf(noNote), int(ProxyCleanup::Reason::Unknown));
    CHECK_EQ(reasonOf(crashPart), int(ProxyCleanup::Reason::Leftover));
    CHECK_EQ(reasonOf(oldCrashPart), int(ProxyCleanup::Reason::Leftover));
    CHECK_EQ(reasonOf(orphanNote), int(ProxyCleanup::Reason::Leftover));
    // Never: the open project's proxy (and its part), the recent project's, the one being written, foreign files
    for (const QString& f : {openProxy, openPart, recentProxy, busyPart, foreign1, foreign2,
                             ProxyCleanup::notePath(openProxy), ProxyCleanup::notePath(unusedProxy)})
        CHECK(!find(plan, f));
    CHECK_EQ(plan.items.size(), 8);
    CHECK_EQ(plan.kept, 2);
    if (const auto* it = find(plan, goneProxy)) {
        CHECK_EQ(it->original, QFileInfo(gone).absoluteFilePath());
        CHECK_EQ(it->bytes, 2500 + QFileInfo(ProxyCleanup::notePath(goneProxy)).size()); // with its note
    }
    qint64 sum = 0;
    for (const ProxyCleanup::Item& it : plan.items) sum += it.bytes;
    CHECK_EQ(plan.bytes, sum);
    CHECK(plan.items.first().bytes >= plan.items.last().bytes); // largest first
    CHECK(QFileInfo::exists(unusedProxy) && QFileInfo::exists(crashPart)); // a plan deletes nothing
    // Without the open project in `keep` its proxy would go: the caller always passes it (here: recent only)
    CHECK(find(ProxyCleanup::plan({recent}, {busyPart}), openProxy));

    // ---- Apply: exactly the plan
    const qint64 freed = ProxyCleanup::apply(plan, {busyPart});
    CHECK_EQ(freed, plan.bytes);
    for (const ProxyCleanup::Item& it : plan.items) CHECK(!QFileInfo::exists(it.file));
    CHECK(!QFileInfo::exists(ProxyCleanup::notePath(unusedProxy)));
    for (const QString& f : {openProxy, openPart, recentProxy, busyPart, foreign1, foreign2})
        CHECK(QFileInfo::exists(f));
    CHECK(QFileInfo::exists(ProxyCleanup::notePath(openProxy)));
    CHECK(QFileInfo::exists(open) && QFileInfo::exists(unused) && QFileInfo::exists(changed)); // originals stay
    const ProxyCleanup::Plan again = ProxyCleanup::plan(keep, {busyPart});
    CHECK(again.items.isEmpty());
    CHECK_EQ(again.kept, 2);
    // Needed by the time it is applied (the open project took the file meanwhile): apply skips it and its note
    {
        const QString p = makeProxy(unused, 300);
        const ProxyCleanup::Plan stale = ProxyCleanup::plan(keep, {busyPart});
        CHECK(find(stale, p));
        CHECK_EQ(stale.items.size(), 1);
        CHECK_EQ(ProxyCleanup::apply(stale, {busyPart}, QStringList(keep) << unused), 0);
        CHECK(QFileInfo::exists(p) && QFileInfo::exists(ProxyCleanup::notePath(p)));
        QFile::remove(p);
        QFile::remove(ProxyCleanup::notePath(p));
    }
    // Leftover written meanwhile (busy by now): skipped by apply
    {
        const QString part = ProxyManager::proxyPath(small).chopped(4) + ".part.mp4";
        writeFile(part, 100);
        const ProxyCleanup::Plan p = ProxyCleanup::plan(keep, {busyPart});
        CHECK(find(p, part));
        CHECK_EQ(p.items.size(), 1);
        CHECK_EQ(ProxyCleanup::apply(p, {part, busyPart}), 0);
        CHECK(QFileInfo::exists(part) && QFileInfo::exists(busyPart));
        QFile::remove(part);
    }
    // The proxy of an HDR source (its own name) while this process does not know the file is HDR (a recent project's
    // file, or before HdrScan): kept for a project that uses it, neither deleted as "changed"; unused: "unused"
    {
        const QStringList names = ProxyManager::proxyPathsAnyTone(small);
        CHECK(names.size() == 2 && names[0] == ProxyManager::proxyPath(small) && names[1] != names[0]);
        const QString hdr = names.value(1);
        writeFile(hdr, 400);
        ProxyCleanup::writeNote(hdr, small, ProxyManager::kMaxSize);
        const ProxyCleanup::Plan p = ProxyCleanup::plan(QStringList(keep) << small, {busyPart});
        CHECK(!find(p, hdr));
        CHECK_EQ(p.kept, 3);
        const ProxyCleanup::Plan unusedHdr = ProxyCleanup::plan(keep, {busyPart});
        const auto* it = find(unusedHdr, hdr);
        CHECK(it && it->reason == ProxyCleanup::Reason::Unused);
        CHECK_EQ(ProxyCleanup::apply(p, {busyPart}, QStringList(keep) << small), 0);
        CHECK(QFileInfo::exists(hdr));
        QFile::remove(hdr);
        QFile::remove(ProxyCleanup::notePath(hdr));
    }

    // ---- What a project uses: media pool and clips of every timeline, titles have no file
    ProjectData d;
    d.media << MediaInfo{open, "open.mp4", 25, true, true, false};
    d.timeline.video.resize(1);
    d.timeline.video[0].clips << clip(1, recent);
    Clip title;
    title.id = 2;
    title.kind = ClipKind::Title;
    d.timeline.video[0].clips << title;
    Sequence other;
    other.id = 7;
    other.timeline.audio.resize(1);
    other.timeline.audio[0].clips << clip(3, unused);
    d.sequences << other;
    const QStringList used = ProxyCleanup::projectMedia(d);
    CHECK_EQ(used.size(), 3);
    CHECK(used.contains(open) && used.contains(recent) && used.contains(unused));

    // ---- Recent projects (File › Recent): their media, read from disk; missing project files are skipped
    const QString projectFile = tmp.filePath("film.schneidi");
    QString error;
    CHECK(ProjectFile::save(d, projectFile, &error));
    QSettings().setValue("recentProjects", QStringList{projectFile, tmp.filePath("deleted.schneidi")});
    CHECK_EQ(ProxyCleanup::recentProjects().size(), 2);
    const QStringList recentMedia = ProxyCleanup::mediaOfProjects(ProxyCleanup::recentProjects());
    CHECK(recentMedia.contains(unused) && recentMedia.contains(recent) && recentMedia.contains(open));
    {
        // A proxy of a recent project's file stays
        const QString p = makeProxy(unused, 300);
        CHECK(!find(ProxyCleanup::plan(recentMedia), p));
        CHECK(find(ProxyCleanup::plan({open}), p));
        // Deleting a clip's proxy in the Media Pool takes its note along
        ProxyManager pm;
#ifdef Q_OS_WIN
        // A reader outside the engine can outlive the retry. Keep the note and report the failure.
        const HANDLE reader = CreateFileW(reinterpret_cast<LPCWSTR>(p.utf16()), GENERIC_READ, FILE_SHARE_READ,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (CHECK(reader != INVALID_HANDLE_VALUE)) {
            QEventLoop loop;
            bool failed = false;
            QObject::connect(&pm, &ProxyManager::failed, &loop, [&](const QString& path, const QString& why) {
                failed = path == unused && !why.isEmpty();
                loop.quit();
            });
            CHECK(pm.hasProxy(unused));
            pm.remove({unused, unused}); // twice: the second waits for the first one's retry
            // Until the retry the proxy counts as gone: playback reads the original, not the file being deleted
            CHECK(!pm.hasProxy(unused));
            CHECK_EQ(pm.resolve(unused), unused);
            QTimer::singleShot(3000, &loop, &QEventLoop::quit);
            loop.exec();
            CHECK(failed);
            CHECK(pm.hasProxy(unused)); // still there: used again
            CHECK(QFileInfo::exists(p));
            CHECK(QFileInfo::exists(ProxyCleanup::notePath(p)));
            CloseHandle(reader);
        }
#endif
        pm.remove({unused});
        CHECK(!QFileInfo::exists(p));
        CHECK(!QFileInfo::exists(ProxyCleanup::notePath(p)));
    }
    // Sizes in the UI language
    CHECK(!ProxyCleanup::sizeText(3LL * 1024 * 1024 * 1024 / 2).isEmpty());
    CHECK(ProxyCleanup::sizeText(3LL * 1024 * 1024 * 1024 / 2).contains("1"));
    CHECK_EQ(ProxyCleanup::sizeText(2000), QString("2 KB")); // a small note or leftover: not "0,0 MB"
    CHECK_EQ(ProxyCleanup::sizeText(0), QString("0 KB"));
    for (const auto r : {ProxyCleanup::Reason::Missing, ProxyCleanup::Reason::Changed, ProxyCleanup::Reason::OtherSize,
                         ProxyCleanup::Reason::Unused, ProxyCleanup::Reason::Unknown, ProxyCleanup::Reason::Leftover}) {
        CHECK(!ProxyCleanup::reasonText(r).isEmpty());
        CHECK(qstrlen(ProxyCleanup::reasonId(r)) > 0);
    }

    testDialog(tmp.path());
#ifdef Q_OS_UNIX
    testBlockedRemoval(tmp.path());
    if (Check::haveFfmpeg()) {
        Check::initEngine();
        const QStringList video{"-f", "lavfi", "-i", "testsrc2=size=160x90:rate=25:duration=5", "-c:v", "libx264",
                                "-preset", "ultrafast", "-pix_fmt", "yuv420p"};
        const QString slow = Check::makeMedia(tmp.filePath("slow.mp4"), video);
        const QString fast = Check::makeMedia(tmp.filePath("fast.mp4"), video);
        if (CHECK(!slow.isEmpty() && !fast.isEmpty())) testStopRunning(tmp.path(), slow, fast);
    } else {
        std::printf("       stopping a running proxy: skipped (no ffmpeg for the test video)\n");
    }
#endif
    QDir(ProxyManager::cacheDir()).removeRecursively();
    return Check::result();
}
