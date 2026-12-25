// SPDX-License-Identifier: AGPL-3.0-only
// Test Media Pool: bins (create, rename, move, remove), clip colors, flags - undo, save/load,
// broken files (missing bins, cycles, unknown colors); Media Pool widget offscreen (bin switch, import into bin, a still's default length)
#include "check.h"

#include "core/EditDefaults.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "engine/Engine.h"
#include "engine/ProxyManager.h"
#include <QEventLoop>
#include <cmath>
#include <QImage>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QTimer>
#include <QFile>
#include <QDir>
#include "ui/MediaPool.h"
#include "ui/SearchHitDelegate.h"
#include "ui/MediaStorage.h"

#include <QApplication>
#include <QListWidget>
#include <QTreeWidget>
#include <QUndoStack>

namespace {

MediaInfo media(const QString& name)
{
    return MediaInfo{"/x/" + name, name, 100, true, true, false};
}

int binOf(const Project& p, const QString& name) { return p.mediaInfo("/x/" + name)->bin; }

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("mediapool");

    Project p;
    p.addMedia(media("a.mp4"));
    p.addMedia(media("b.mp4"));
    p.addMedia(media("c.mp4"));
    QUndoStack* undo = p.undoStack();

    // --- Create bins: default names "Bin 1", "Bin 2"; sub-bin; sorted by name
    const int b1 = p.addBin(0);
    const int b2 = p.addBin(0, "  Zeug  ");
    const int sub = p.addBin(b1, "Unter");
    CHECK_EQ(p.binName(b1), QString("Ordner 1"));
    CHECK_EQ(p.binName(b2), QString("Zeug"));
    CHECK_EQ(p.binName(0), QString("Master")); // German (source language) keeps the short name, not the key
    CHECK_EQ(p.childBins(0), (QVector<int>{b1, b2}));
    CHECK_EQ(p.childBins(b1), QVector<int>{sub});
    CHECK(p.binInside(sub, b1) && p.binInside(sub, 0) && !p.binInside(b1, sub));
    CHECK_EQ(p.binName(p.addBin(0)), QString("Ordner 2")); // first free number
    undo->undo();
    CHECK_EQ(p.bins().size(), 3);

    // --- Move clips, color, flags (one undo step each)
    int n = undo->index();
    p.moveMediaToBin({"/x/a.mp4", "/x/b.mp4"}, sub);
    CHECK(binOf(p, "a.mp4") == sub && binOf(p, "b.mp4") == sub && binOf(p, "c.mp4") == 0);
    p.setClipColor({"/x/a.mp4"}, "orange");
    p.setClipColor({"/x/b.mp4"}, "gibtsnicht"); // unknown: nothing
    p.setFlag({"/x/a.mp4", "/x/c.mp4"}, "red", true);
    p.setFlag({"/x/a.mp4"}, "blue", true); // order as in the color list: blue before red
    p.setFlag({"/x/a.mp4"}, "blue", true); // already set: no step
    CHECK_EQ(undo->index(), n + 4);
    CHECK_EQ(p.mediaInfo("/x/a.mp4")->clipColor, QString("orange"));
    CHECK(p.mediaInfo("/x/b.mp4")->clipColor.isEmpty());
    CHECK_EQ(p.mediaInfo("/x/a.mp4")->flags, (QStringList{"blue", "red"}));
    CHECK_EQ(p.mediaInfo("/x/c.mp4")->flags, QStringList{"red"});
    p.setFlag({"/x/a.mp4"}, "red", false);
    CHECK_EQ(p.mediaInfo("/x/a.mp4")->flags, QStringList{"blue"});
    p.clearFlags({"/x/a.mp4", "/x/c.mp4"});
    CHECK(p.mediaInfo("/x/a.mp4")->flags.isEmpty() && p.mediaInfo("/x/c.mp4")->flags.isEmpty());
    undo->undo();
    undo->undo();
    CHECK_EQ(p.mediaInfo("/x/a.mp4")->flags, (QStringList{"blue", "red"}));
    undo->redo();
    undo->redo();

    // --- Move bin: not into itself/below
    p.moveBin(b1, sub);
    CHECK_EQ(p.bin(b1)->parent, 0);
    p.moveBin(sub, b2);
    CHECK_EQ(p.bin(sub)->parent, b2);
    undo->undo();
    CHECK_EQ(p.bin(sub)->parent, b1);
    // Rename (empty = nothing)
    p.renameBin(b2, "Musik");
    p.renameBin(b2, "   ");
    CHECK_EQ(p.binName(b2), QString("Musik"));

    // --- Remove bin: content and sub-bins move up one level; undo restores everything
    p.removeBin(b1);
    CHECK(!p.bin(b1) && p.bin(sub) && p.bin(sub)->parent == 0 && binOf(p, "a.mp4") == sub);
    p.removeBin(sub);
    CHECK(binOf(p, "a.mp4") == 0 && binOf(p, "b.mp4") == 0);
    undo->undo();
    undo->undo();
    CHECK(p.bin(b1) && p.bin(sub)->parent == b1 && binOf(p, "a.mp4") == sub);

    // --- Media imported later: undo of the organization leaves them alone; import into a missing bin -> Master
    MediaInfo d = media("d.mp4");
    d.bin = 999;
    p.addMedia(d);
    CHECK_EQ(binOf(p, "d.mp4"), 0);

    // --- Imported into a bin right after creating it (the import is not in the history): undo of the bin puts the
    //     file into Master, redo back into the bin (before: it stayed in Master); also over two levels of bins
    {
        Project q;
        QUndoStack* u = q.undoStack();
        const int bin = q.addBin(0, "Neu");
        MediaInfo e = media("e.mp4");
        e.bin = bin;
        q.addMedia(e);
        CHECK_EQ(binOf(q, "e.mp4"), bin);
        u->undo();
        CHECK(!q.bin(bin) && binOf(q, "e.mp4") == 0);
        u->redo();
        CHECK_EQ(binOf(q, "e.mp4"), bin);
        const int inner = q.addBin(bin, "Innen");
        MediaInfo f = media("f.mp4");
        f.bin = inner;
        q.addMedia(f);
        u->undo();
        u->undo();
        CHECK(binOf(q, "e.mp4") == 0 && binOf(q, "f.mp4") == 0);
        u->redo();
        CHECK(binOf(q, "e.mp4") == bin && binOf(q, "f.mp4") == 0);
        u->redo();
        CHECK(binOf(q, "e.mp4") == bin && binOf(q, "f.mp4") == inner);
        // Moved by hand while its bin was gone: stays where the user put it
        u->undo();
        q.moveMediaToBin({"/x/f.mp4"}, bin);
        CHECK_EQ(binOf(q, "f.mp4"), bin);
        u->undo();
        CHECK_EQ(binOf(q, "f.mp4"), 0); // where it was before the move
        u->redo();
        CHECK_EQ(binOf(q, "f.mp4"), bin);
        // A tour (history aside, the practice project and then the user's loaded): a bin removed by a step still on
        // the user's stack keeps its id to itself (load() recounted the ids and handed it out again)
        const int gone = q.addBin(0, "Weg");
        q.removeBin(gone);
        CHECK(!q.bin(gone));
        const ProjectData user = q.data();
        q.setHistoryAside(true);
        q.load(ProjectData{});
        q.load(user);
        q.setHistoryAside(false);
        const int next = q.addBin(0, "Danach");
        CHECK(next > gone);
        u->undo();
        u->undo(); // the removal taken back: the old bin, not the new one
        CHECK(q.bin(gone) && q.bin(gone)->name == QString("Weg") && !q.bin(next));
    }

    // --- Save -> load: everything the same, new bin ID after loading not duplicated
    {
        ProjectData data = p.data();
        QString err;
        ProjectData back;
        const QByteArray json = ProjectFile::toJson(data, "/x/p.schneidi");
        CHECK(ProjectFile::fromJson(json, "/x/p.schneidi", &back, &err));
        CHECK(back.bins == data.bins);
        for (int i = 0; i < data.media.size(); ++i)
            CHECK(back.media[i].bin == data.media[i].bin && back.media[i].clipColor == data.media[i].clipColor
                  && back.media[i].flags == data.media[i].flags);
        CHECK(ProjectFile::toJson(back, "/x/p.schneidi") == json);
        Project q;
        q.load(back);
        const int fresh = q.addBin(0);
        CHECK(fresh > b1 && fresh > b2 && fresh > sub);
        CHECK(!q.undoStack()->canRedo() && q.undoStack()->count() == 1);
    }

    // --- Broken file: bin with missing parent bin, parent cycle, duplicate ID, unknown color/flags
    {
        ProjectData data;
        QString err;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,
            "media":[{"path":"/x/a.mp4","name":"a.mp4","length":10,"hasVideo":true,"bin":7,"clipColor":"quatsch",
                      "flags":["red","red","nix","blue"]},
                     {"path":"/x/b.mp4","name":"b.mp4","length":10,"hasVideo":true,"bin":2}],
            "bins":[{"id":2,"parent":3,"name":"A"},{"id":3,"parent":2,"name":"B"},{"id":3,"parent":0,"name":"doppelt"},
                    {"id":4,"parent":42,"name":"Waise"},{"id":0,"parent":0,"name":"Master?"},{"id":5,"name":""}],
            "timeline":{"video":[],"audio":[]}})", "/x/p.schneidi", &data, &err));
        Project q;
        q.load(data);
        CHECK_EQ(q.bins().size(), 3);
        CHECK(q.bin(4) && q.bin(4)->parent == 0);
        CHECK(!q.binInside(q.bin(2)->parent, 2) || q.bin(2)->parent == 0); // cycle broken up
        CHECK(q.binInside(2, 0) && q.binInside(3, 0));
        CHECK_EQ(q.mediaInfo("/x/a.mp4")->bin, 0); // bin 7 does not exist
        CHECK(q.mediaInfo("/x/a.mp4")->clipColor.isEmpty());
        CHECK_EQ(q.mediaInfo("/x/a.mp4")->flags, (QStringList{"red", "blue"}));
        CHECK_EQ(q.mediaInfo("/x/b.mp4")->bin, 2);
        // old file without bins: everything in Master, file stays without new fields
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,
            "media":[{"path":"/x/a.mp4","name":"a.mp4","length":10,"hasVideo":true}],"timeline":{"video":[],"audio":[]}})",
                                    "/x/p.schneidi", &data, &err));
        CHECK(data.bins.isEmpty() && data.media[0].bin == 0);
        const QByteArray json = ProjectFile::toJson(data, "/x/p.schneidi");
        CHECK(!json.contains("\"bin\"") && !json.contains("clipColor") && !json.contains("flags"));
    }

    // --- Broken file: 20000 nested bins (a hand-written or generated file) open in moments, not in minutes; a loop
    // with a tail into it is broken up where it is entered
    {
        ProjectData data;
        for (int i = 1; i <= 20000; ++i) data.bins << MediaBin{i, i - 1, QString("b%1").arg(i)};
        data.bins << MediaBin{30001, 30002, "x"} << MediaBin{30002, 30003, "y"} << MediaBin{30003, 30001, "z"}
                  << MediaBin{30004, 30002, "tail"};
        data.timeline.video << Track{};
        QElapsedTimer t;
        t.start();
        Project q;
        q.load(data);
        CHECK(t.elapsed() < 5000);
        CHECK_EQ(q.bins().size(), 20004);
        CHECK(q.binInside(20000, 1) && q.bin(1)->parent == 0);
        CHECK_EQ(q.bin(30001)->parent, 0);
        CHECK_EQ(q.bin(30004)->parent, 30002);
        CHECK(q.binInside(30004, 0) && q.binInside(30002, 0) && q.binInside(30003, 0));
    }

    // --- Widget: bins in the list, switching bins shows only its clips, undo updates the view
    {
        Engine engine;
        MediaPool pool(&p, &engine);
        pool.setSaveSettings(false);
        pool.resize(600, 300);
        pool.show();
        app.processEvents();
        auto* tree = pool.findChild<QTreeWidget*>();
        auto* list = pool.findChild<QListWidget*>();
        if (!CHECK(tree && list)) return Check::result();
        int items = 0;
        for (QTreeWidgetItemIterator it(tree); *it; ++it) ++items;
        CHECK_EQ(items, 1 + int(p.bins().size()) + 1 + int(SmartBins::builtIns().size())); // + "Smart Bins" and the built-in ones
        CHECK_EQ(list->count(), 2 + 1 + 2); // Master: Text and Form + Timeline 1 + c, d
        pool.setCurrentBin(sub);
        app.processEvents();
        CHECK_EQ(list->count(), 2); // a, b
        CHECK_EQ(tree->currentItem()->data(0, Qt::UserRole).toInt(), sub);
        // Side buttons (nav_back / nav_forward): the bins shown before, like a browser; clicking a bin counts too
        CHECK(pool.goBack());
        CHECK_EQ(pool.currentBin(), 0);
        CHECK(!pool.goBack());
        CHECK(pool.goForward());
        CHECK_EQ(pool.currentBin(), sub);
        CHECK(!pool.goForward());
        tree->setCurrentItem(tree->topLevelItem(0)); // the Master, by click
        CHECK_EQ(pool.currentBin(), 0);
        CHECK(pool.goBack());
        CHECK_EQ(pool.currentBin(), sub);
        CHECK_EQ(tree->currentItem()->data(0, Qt::UserRole).toInt(), sub);
        CHECK(pool.goForward());
        CHECK_EQ(pool.currentBin(), 0);
        pool.setCurrentBin(sub);
        CHECK(!pool.goForward()); // a new step drops the way forward
        app.processEvents();
        p.moveMediaToBin({"/x/b.mp4"}, 0);
        app.processEvents();
        CHECK_EQ(list->count(), 1);
        undo->undo();
        app.processEvents();
        CHECK_EQ(list->count(), 2);
        // Search: in Master also sub-bins, without title entry; case does not matter; empty = normal again
        pool.setCurrentBin(0);
        pool.setSearch("A.MP4");
        CHECK_EQ(list->count(), 1);
        CHECK_EQ(list->item(0)->data(Qt::UserRole).toString(), QString("/x/a.mp4"));
        pool.setSearch(".mp4");
        CHECK_EQ(list->count(), 4);
        pool.setCurrentBin(sub);
        CHECK_EQ(list->count(), 4); // the search looks into the whole project
        pool.setSearchThisBinOnly(true); // only the open bin (and its sub-bins)
        CHECK_EQ(list->count(), 2);
        pool.setSearch("zzz");
        CHECK_EQ(list->count(), 0);
        pool.setSearch("");
        CHECK_EQ(list->count(), 2);
        pool.setSearchThisBinOnly(false);
        // Current bin is removed (undo of creating): view jumps to Master
        const int tmpBin = p.addBin(0, "Weg");
        pool.setCurrentBin(tmpBin);
        undo->undo();
        app.processEvents();
        CHECK_EQ(pool.currentBin(), 0);
        CHECK(!pool.grab().isNull());
        // A still imported: as long as the default for new stills (5 s, or the user's choice via EditDefaults);
        // one imported before keeps its length
        QTemporaryDir pics;
        QImage pic(32, 18, QImage::Format_RGB32);
        pic.fill(Qt::red);
        const QString first = QDir(pics.path()).filePath("first.png"), second = QDir(pics.path()).filePath("second.png");
        CHECK(pic.save(first) && pic.save(second));
        pool.importFiles({first});
        const MediaInfo* m1 = p.mediaInfo(first);
        if (CHECK(m1 && m1->isImage)) CHECK_EQ(m1->length, 5 * p.fps());
        EditDefaults::setStillSeconds(2.5);
        pool.importFiles({second});
        const MediaInfo* m2 = p.mediaInfo(second);
        if (CHECK(m2)) CHECK_EQ(m2->length, int(std::lround(2.5 * p.fps())));
        if (CHECK(p.mediaInfo(first))) CHECK_EQ(p.mediaInfo(first)->length, 5 * p.fps());
        EditDefaults::setStillSeconds(EditDefaults::kStillSeconds);
    }

    // --- Folder including subfolders as bins (Media Storage/drop): empty and media-less folders without bin, one undo step
    if (Check::haveFfmpeg()) {
        QTemporaryDir tmp;
        QDir root(tmp.path());
        root.mkpath("Dreh/Tag1");
        root.mkpath("Dreh/Leer");
        root.mkpath("Dreh/NurText");
        QFile txt(root.filePath("Dreh/NurText/notiz.txt"));
        txt.open(QIODevice::WriteOnly);
        txt.write("x");
        txt.close();
        const QStringList clipArgs{"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264",
                                   "-preset", "ultrafast", "-pix_fmt", "yuv420p"};
        const QString a = Check::makeMedia(root.filePath("Dreh/a.mp4"), clipArgs);
        const QString b = Check::makeMedia(root.filePath("Dreh/Tag1/b.mp4"), clipArgs);
        if (CHECK(!a.isEmpty() && !b.isEmpty())) {
            Project q;
            Engine engine;
            QString err;
            if (!engine.init(&err)) return Check::skip(qPrintable("MLT: " + err));
            MediaPool pool(&q, &engine);
            pool.setSaveSettings(false);
            const int before = q.undoStack()->count();
            pool.importFolder(root.filePath("Dreh"));
            CHECK_EQ(q.undoStack()->count(), before + 1);
            CHECK_EQ(int(q.bins().size()), 2);
            const MediaInfo* ma = q.mediaInfo(QFileInfo(a).absoluteFilePath());
            const MediaInfo* mb = q.mediaInfo(QFileInfo(b).absoluteFilePath());
            if (CHECK(ma && mb)) {
                CHECK_EQ(q.binName(ma->bin), QString("Dreh"));
                CHECK_EQ(q.binName(mb->bin), QString("Tag1"));
                CHECK_EQ(q.bin(mb->bin)->parent, ma->bin);
                CHECK_EQ(q.bin(ma->bin)->parent, 0);
            }
            q.undoStack()->undo();
            CHECK(q.bins().isEmpty());
            // Folder without anything usable (only text, empty subfolders): no empty undo step, no change
            const int idx = q.undoStack()->index();
            for (const char* sub : {"Dreh/NurText", "Dreh/Leer"}) {
                pool.importFolder(root.filePath(sub));
                CHECK_EQ(q.undoStack()->index(), idx);
            }
            root.mkpath("Leer2/Unten");
            pool.importFolder(root.filePath("Leer2"));
            CHECK_EQ(q.undoStack()->index(), idx);
            CHECK(q.bins().isEmpty());
        }
    }

    // --- Media Storage: thumbnails of what is shown come first. Scrolled to the end right away, the clips at the
    // bottom get theirs while the ones above (out of view) still wait.
    if (Check::haveFfmpeg()) {
        QTemporaryDir tmp;
        const QString first = Check::makeMedia(tmp.filePath("clip00.mp4"),
                                               {"-f", "lavfi", "-i", "testsrc2=size=160x90:rate=10:duration=1.5", "-c:v", "libx264"});
        constexpr int kClips = 40;
        for (int i = 1; i < kClips; ++i) QFile::copy(first, tmp.filePath(QString("clip%1.mp4").arg(i, 2, 10, QChar('0'))));
        MediaStorage storage;
        storage.setPersistent(false);
        storage.resize(500, 300);
        storage.show();
        storage.setFolder(tmp.path());
        auto* list = storage.findChild<QListWidget*>();
        if (CHECK(list) && CHECK_EQ(list->count(), kClips)) {
            list->scrollToBottom();
            QVector<qint64> before;
            for (int i = 0; i < kClips; ++i) before << list->item(i)->icon().cacheKey();
            QListWidgetItem* last = list->item(kClips - 1);
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                if (last->icon().cacheKey() != before.last()) loop.quit();
            });
            poll.start(20);
            QTimer::singleShot(60000, &loop, &QEventLoop::quit); // under load it takes long; quits as soon as it is there
            loop.exec();
            CHECK(last->icon().cacheKey() != before.last()); // the last one got its thumbnail
            // Out of view at the top, still without one. Some may have been under way before the scroll: at most one
            // per worker of the thumbnail pool (read from the pool itself, not worked out from the cores: the test ran
            // in cgroups with other core counts than the formula assumed) - and they are the first ones (the view was
            // at the top then). Every other one at the top waits.
            const auto* pool = storage.findChild<QThreadPool*>();
            const int workers = pool ? pool->maxThreadCount() : 1;
            int loaded = 0, beyond = 0;
            for (int i = 0; i < 10; ++i)
                if (list->item(i)->icon().cacheKey() != before[i]) {
                    ++loaded;
                    if (i >= workers) ++beyond;
                }
            CHECK(loaded <= workers);
            CHECK_EQ(beyond, 0);
        }
    }

    // --- Proxy: another schneidi on the same cache (a second window) making the same proxy at this moment writes
    // its own part file: this one does not write into it, both end up with one whole proxy
    if (Check::haveFfmpeg()) {
        QTemporaryDir tmp;
        const QString a = Check::makeMedia(tmp.filePath("same.mp4"),
                                           {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264"});
        if (CHECK(!a.isEmpty())) {
            QDir().mkpath(ProxyManager::cacheDir());
            const QString others = ProxyManager::proxyPath(a).chopped(4) + ".part.mp4";
            QFile f(others);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write("the other window's proxy so far");
            f.close();
            ProxyManager pm;
            pm.generate({a});
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                if (!pm.isPending(a)) loop.quit();
            });
            poll.start(50);
            QTimer::singleShot(60000, &loop, &QEventLoop::quit);
            loop.exec();
            CHECK(pm.hasProxy(a));
            CHECK(f.open(QIODevice::ReadOnly));
            CHECK_EQ(f.readAll(), QByteArray("the other window's proxy so far"));
            f.close();
            QFile::remove(others);
            CHECK(QDir(ProxyManager::cacheDir()).entryList({"*.part.mp4"}, QDir::Files).isEmpty());
        }
    }

    // --- Proxy: does not start ffmpeg (broken file at the front of PATH), reports that instead of waiting forever
    if (Check::haveFfmpeg()) {
        QTemporaryDir tmp;
        const QString a = Check::makeMedia(tmp.filePath("a.mp4"),
                                           {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264"});
        const QString bin = tmp.filePath("bin");
        QDir().mkpath(bin);
#ifdef Q_OS_WIN
        QFile fake(QDir(bin).filePath("ffmpeg.exe"));
#else
        QFile fake(QDir(bin).filePath("ffmpeg"));
#endif
        if (CHECK(!a.isEmpty() && fake.open(QIODevice::WriteOnly))) {
            fake.write("\x7f" "ELF kaputt");
            fake.close();
            fake.setPermissions(fake.permissions() | QFileDevice::ExeOwner);
            const QByteArray path = qgetenv("PATH");
            qputenv("PATH", QDir::toNativeSeparators(bin).toUtf8() + QDir::listSeparator().toLatin1() + path);
            ProxyManager pm;
            QString message;
            QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { message = m; });
            pm.generate({a});
            QEventLoop loop;
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
                if (!pm.isPending(a)) loop.quit();
            });
            poll.start(50);
            QTimer::singleShot(20000, &loop, &QEventLoop::quit);
            loop.exec();
            CHECK(!pm.isPending(a));
            CHECK(!message.isEmpty());
            CHECK(!pm.hasProxy(a));
            qputenv("PATH", path);
        }
    }
    // Media Pool thumbnails show a clip in its own shape: a landscape clip fills its 16:9 tile also in a 9:16 project
    // (it used to be letterboxed into 9:16 and that again into the tile), a portrait clip stands in the middle
    if (Check::haveFfmpeg()) {
        QTemporaryDir tmp;
        const QString wide = Check::makeMedia(tmp.filePath("wide.mp4"), {"-f", "lavfi", "-i", "color=c=red:size=320x180:rate=25:duration=1",
                                                                       "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        const QString tall = Check::makeMedia(tmp.filePath("tall.mp4"), {"-f", "lavfi", "-i", "color=c=red:size=180x320:rate=25:duration=1",
                                                                       "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        Engine engine;
        QString err;
        if (CHECK(!wide.isEmpty() && !tall.isEmpty()) && CHECK(engine.init(&err))) {
            ProjectFormat vertical;
            vertical.width = 1080;
            vertical.height = 1920;
            const QSize tile(144, 81);
            const auto red = [](const QImage& img, int x, int y) { return QColor(img.pixel(x, y)).red() > 150; };
            const QImage own = Engine::thumbnail(vertical, wide, 0, tile, true);
            if (CHECK_EQ(own.size(), tile)) {
                CHECK(red(own, 3, 40) && red(own, 140, 40) && red(own, 72, 3) && red(own, 72, 78)); // fills it
            }
            const QImage project = Engine::thumbnail(vertical, wide, 0, tile); // as the 9:16 timeline shows it
            if (CHECK_EQ(project.size(), tile)) CHECK(!red(project, 3, 40) && !red(project, 72, 10) && red(project, 72, 40));
            const QImage portrait = Engine::thumbnail(vertical, tall, 0, tile, true);
            if (CHECK_EQ(portrait.size(), tile)) CHECK(!red(portrait, 3, 40) && red(portrait, 72, 3) && red(portrait, 72, 78));
            // The pool asks for them like that
            Project q;
            q.setFormat(vertical);
            q.addMedia(Engine::probe(vertical, wide));
            MediaPool pool(&q, &engine);
            pool.setSaveSettings(false);
            pool.resize(600, 300);
            pool.show();
            auto* list = pool.findChild<QListWidget*>();
            QListWidgetItem* item = nullptr;
            for (int i = 0; list && i < list->count(); ++i)
                if (list->item(i)->data(Qt::UserRole).toString() == wide) item = list->item(i);
            if (CHECK(item)) {
                QElapsedTimer t;
                t.start();
                QImage icon;
                while (t.elapsed() < 10000) {
                    app.processEvents();
                    icon = item->icon().pixmap(tile).toImage();
                    if (!icon.isNull() && red(icon, 72, 20)) break;
                    QThread::msleep(20);
                }
                CHECK(!icon.isNull() && red(icon, 3, 30) && red(icon, 140, 30));
            }
            // A 9:16 timeline next to the 16:9 edit uses the tile's whole height: its landscape clip zoomed to fill
            // the short (as "copy as 9:16" reframes it) shows as the short shows it, not as a sliver letterboxed into
            // the 9:16 shape (46 x 26 px of a 144 x 81 tile); a portrait clip stands in the middle the same way
            Project s;
            s.addMedia(Engine::probe(s.format(), wide));
            s.addMedia(Engine::probe(s.format(), tall));
            const int reframed = s.addTimeline("Short", 0, QSize(1080, 1920));
            const int portraitShort = s.addTimeline("Portrait", 0, QSize(1080, 1920));
            Timeline zoomed;
            zoomed.video.resize(1);
            Clip c;
            c.id = 1;
            c.mediaPath = wide;
            c.out = 20;
            c.transform.zoomX = c.transform.zoomY = (16.0 / 9.0) / (9.0 / 16.0); // fills the 9:16 frame
            zoomed.video[0].clips << c;
            s.setTimeline(reframed, zoomed);
            Timeline upright = zoomed;
            upright.video[0].clips[0].mediaPath = tall;
            upright.video[0].clips[0].transform = {};
            s.setTimeline(portraitShort, upright);
            MediaPool shorts(&s, &engine);
            shorts.setSaveSettings(false);
            shorts.resize(600, 300);
            shorts.show();
            auto* shortList = shorts.findChild<QListWidget*>();
            const auto iconOf = [&](int id) {
                for (int i = 0; shortList && i < shortList->count(); ++i)
                    if (shortList->item(i)->data(Qt::UserRole).toString() == MediaPool::sequenceItem(id))
                        return shortList->item(i)->icon().pixmap(tile).toImage();
                return QImage();
            };
            // Rows of the tile's middle column with picture in it (the type badge sits at the top left)
            const auto redRows = [&](const QImage& img) {
                int n = 0;
                for (int y = 0; !img.isNull() && y < img.height(); ++y) n += red(img, 72, y);
                return n;
            };
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 15000 && (redRows(iconOf(reframed)) < 70 || redRows(iconOf(portraitShort)) < 70)) {
                app.processEvents();
                QThread::msleep(20);
            }
            const QImage zoomedIcon = iconOf(reframed), uprightIcon = iconOf(portraitShort);
            std::printf("9:16 timelines in the pool: reframed %d of %d rows, portrait %d\n", redRows(zoomedIcon),
                        tile.height(), redRows(uprightIcon));
            CHECK(redRows(zoomedIcon) >= 70); // ~ the tile's height
            CHECK(redRows(uprightIcon) >= 70);
            CHECK(!red(zoomedIcon, 140, 40)); // still in the short's shape: black at the sides
        }
    }

    // New frame rate (empty timelines): lengths, source in/out and source markers counted anew; a file that cannot
    // be read again is scaled
    {
        Project q;
        MediaInfo m = media("c.mp4"); // /x/c.mp4 does not exist
        m.length = 100;
        m.markIn = 10;
        m.markOut = 50;
        m.markers = {20, 99};
        q.addMedia(m);
        ProjectFormat f = q.format();
        const FrameRate old = f.rate;
        f.rate = FrameRate{50, 1};
        q.setFormat(f);
        q.recountMedia(old, [](const QString&) { return 0; });
        const MediaInfo* r = q.mediaInfo("/x/c.mp4");
        if (CHECK(r)) {
            CHECK_EQ(r->length, 200);
            CHECK_EQ(r->markIn, 20);
            CHECK_EQ(r->markOut, 100);
            CHECK_EQ(r->markers, (QVector<int>{40, 198}));
        }
        // A still with its own length (Settings › Timeline: 1.5 s = 75 at 50 fps) that exists on disk: rescaled to
        // 150 at 100 fps, not the probe's fresh 5 s (500); a video that exists takes the probe's length
        QTemporaryDir dir;
        const QString png = QDir(dir.path()).filePath("still.png"), mp4 = QDir(dir.path()).filePath("v.mp4");
        QImage(8, 8, QImage::Format_RGB32).save(png);
        QFile video(mp4);
        CHECK(video.open(QIODevice::WriteOnly) && video.write("x") == 1);
        video.close();
        q.addMedia(MediaInfo{png, "still.png", 75, true, false, true});
        q.addMedia(MediaInfo{mp4, "v.mp4", 75, true, false, false});
        const FrameRate fifty = q.format().rate;
        f.rate = FrameRate{100, 1};
        q.setFormat(f);
        q.recountMedia(fifty, [](const QString&) { return 500; });
        if (const MediaInfo* st = q.mediaInfo(png); CHECK(st)) CHECK_EQ(st->length, 150);
        if (const MediaInfo* v = q.mediaInfo(mp4); CHECK(v)) CHECK_EQ(v->length, 500);
    }
    // --- Timelines show their resolution in the tool tip: their own (a 9:16 short) or the project's
    {
        Project q;
        Engine engine;
        MediaPool pool(&q, &engine);
        pool.setSaveSettings(false);
        pool.resize(600, 300);
        pool.show();
        const int edit = q.currentSequence();
        const int shortId = q.addTimeline("Short", 0, QSize(1080, 1920));
        app.processEvents();
        auto* list = pool.findChild<QListWidget*>();
        auto tipOf = [&](int id) {
            for (int i = 0; list && i < list->count(); ++i)
                if (list->item(i)->data(Qt::UserRole).toString() == MediaPool::sequenceItem(id))
                    return list->item(i)->toolTip();
            return QString();
        };
        CHECK(tipOf(shortId).contains("1080 × 1920") && tipOf(shortId).contains("Eigene Auflösung"));
        CHECK(tipOf(edit).contains("1920 × 1080") && tipOf(edit).contains("Projekteinstellungen"));
        q.setSequenceSize(shortId, {1080, 1080});
        app.processEvents();
        CHECK(tipOf(shortId).contains("1080 × 1080"));
        q.setFormat({1280, 720, q.format().rate});
        app.processEvents();
        CHECK(tipOf(edit).contains("1280 × 720"));
        // A narrow pool cuts long names in the middle (the number and the extension stay); the tool tip has all of it
        const int longId = q.addTimeline("Sommerurlaub an der Nordsee, Fassung für die Familie 3");
        app.processEvents();
        if (CHECK(list)) CHECK_EQ(list->textElideMode(), Qt::ElideMiddle);
        const QString tile = "Sommerurlaub an der Nordsee Tag 03 Strandspaziergang.mp4\n00:20";
        const QFontMetrics metrics(list ? list->font() : QFont());
        const QStringList lines = SearchHitDelegate::fitLines(tile, metrics, 150).split(QChar::LineSeparator);
        if (CHECK_EQ(lines.size(), 2)) {
            CHECK(lines[0].startsWith("Som") && lines[0].endsWith("mp4") && lines[0].contains(QChar(0x2026)));
            CHECK_EQ(lines[1], QString("00:20"));
        }
        CHECK(tipOf(longId).startsWith("Sommerurlaub an der Nordsee, Fassung für die Familie 3\n"));
    }
    // The root bin's name follows the UI language (it is not stored in the project, id 0 is fixed). It has its own
    // key, not the mixer's "Master" bus (zh "总输出" = main output): a language without its translation yet shows
    // English, never the bus word
    {
        Project q;
        I18n::install("zh");
        CHECK_EQ(q.binName(0), I18n::translate("zh", "Master-Ordner"));
        CHECK(q.binName(0) != I18n::translate("zh", "Master"));
        CHECK(q.isRootBinPath("master") && q.isRootBinPath(" Master/") && q.isRootBinPath(q.binName(0)));
        CHECK(!q.isRootBinPath("") && !q.isRootBinPath("Master/Clips") && !q.isRootBinPath("Clips"));
    }
    return Check::result();
}
