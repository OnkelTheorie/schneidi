// SPDX-License-Identifier: AGPL-3.0-only
// Proxy quality (Settings › General › Proxy media): the longer edge of a proxy per level (Small 540p, the default,
// Medium 720p, Large 1080p, Full = the original's size, never enlarged), stored for all projects; another level means
// other proxy files (the old ones stay, cleaning up calls them "other size"); a proxy being made when the level
// changes is made again at the new size; the main window offers to make the project's old proxies again; the viewer
// says "Proxy 540p" while its picture comes from proxy files and nothing while it plays originals.
// A level stored by another process (the app, while a schneidi-cli/MCP runs) counts after reloadQuality: proxies started
// afterwards are made at it, the one being made keeps the size it started at (and its name).
#include "check.h"

#include "app/MainWindow.h"
#include "engine/Engine.h"
#include "engine/HardwareEncoders.h"
#include "engine/ProxyCleanup.h"
#include "engine/ProxyManager.h"
#include "engine/video/Reader.h"
#include "ui/Viewer.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QMessageBox>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <clocale>
#include <cmath>

extern "C" {
#include <libavcodec/defs.h>
#include <libavutil/frame.h>
}

namespace {

using Q = ProxyManager::Quality;

QSize pictureSize(const QString& path)
{
    const std::unique_ptr<Video::Reader> r = Video::Reader::open(path, {});
    return r ? QSize(r->info().width, r->info().height) : QSize();
}

// Waits until `pm` has nothing pending for `original` (at most 2 minutes)
void waitDone(ProxyManager& pm, const QString& original)
{
    QElapsedTimer t;
    t.start();
    while (pm.isPending(original) && t.elapsed() < 120000) QApplication::processEvents(QEventLoop::AllEvents, 50);
    QApplication::processEvents();
}

void testLevels()
{
    CHECK(ProxyManager::quality() == Q::Small); // the default
    CHECK_EQ(ProxyManager::maxSize(), ProxyManager::kMaxSize);
    CHECK_EQ(ProxyManager::maxSizeOf(Q::Small), 960);
    CHECK_EQ(ProxyManager::maxSizeOf(Q::Medium), 1280);
    CHECK_EQ(ProxyManager::maxSizeOf(Q::Large), 1920);
    CHECK(ProxyManager::maxSizeOf(Q::Full) >= 16384);
    CHECK_EQ(ProxyManager::qualityLabel(Q::Small), QString("540p"));
    CHECK_EQ(ProxyManager::qualityLabel(Q::Large), QString("1080p"));

    // Each level its own file; the default path is the current level's
    const QString f = QDir::temp().filePath("schneidi-proxy-quality-name.mp4");
    QStringList names;
    for (Q q : {Q::Small, Q::Medium, Q::Large, Q::Full}) names << ProxyManager::proxyPath(f, ProxyManager::maxSizeOf(q));
    names.removeDuplicates();
    CHECK_EQ(names.size(), 4);
    CHECK_EQ(ProxyManager::proxyPath(f), ProxyManager::proxyPath(f, 960));

    // Encoder: x264 a bit better at full resolution, OpenH264 (GPL-free build) more bits for bigger proxies
    const QStringList small = HardwareEncoders::proxyVideoArguments(QSize(960, 540), false);
    const QStringList full = HardwareEncoders::proxyVideoArguments(QSize(3840, 2160), true);
    if (small.contains("libx264")) {
        CHECK_EQ(small.at(small.indexOf("-crf") + 1), QString("23"));
        CHECK_EQ(full.at(full.indexOf("-crf") + 1), QString("21"));
    } else {
        CHECK_EQ(small.at(small.indexOf("-b:v") + 1), QString("6M"));
        CHECK_EQ(full.at(full.indexOf("-b:v") + 1), QString("100M"));
        const QStringList hd = HardwareEncoders::proxyVideoArguments(QSize(1280, 720), false);
        CHECK_EQ(hd.at(hd.indexOf("-b:v") + 1), QString("11M"));
    }
}

// Real proxies of a 1440p clip at every level: the longer edge follows the level, never above the original
void testSizes(const QString& dir)
{
    const QString original = Check::makeMedia(dir + "/qhd.mp4", {"-f", "lavfi", "-i", "testsrc2=size=2560x1440:rate=25:duration=1",
                                                                 "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!original.isEmpty())) return;
    ProxyManager pm;
    QString message;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { message = m; });
    int qualitySignals = 0;
    QObject::connect(&pm, &ProxyManager::qualityChanged, [&] { ++qualitySignals; });
    const QList<std::pair<Q, QSize>> want{{Q::Small, {960, 540}}, {Q::Medium, {1280, 720}},
                                           {Q::Large, {1920, 1080}}, {Q::Full, {2560, 1440}}};
    for (const auto& [q, size] : want) {
        pm.setQuality(q);
        CHECK(ProxyManager::quality() == q);
        CHECK(!pm.hasProxy(original)); // the other levels' files do not count
        pm.generate({original});
        waitDone(pm, original);
        if (!message.isEmpty()) std::printf("proxy failed: %s\n", qPrintable(message));
        CHECK(pm.hasProxy(original));
        CHECK_EQ(pictureSize(ProxyManager::proxyPath(original)), size);
    }
    CHECK_EQ(qualitySignals, 3); // Small was already set: no signal for it
    CHECK_EQ(QSettings().value("proxy/quality").toString(), QString("full"));

    // All four files are there; withProxy finds the files of a level
    for (const auto& [q, size] : want)
        CHECK_EQ(ProxyManager::withProxy({original, original, dir + "/none.mp4"}, ProxyManager::maxSizeOf(q)),
                 QStringList{original});

    // Cleaning up: at level Large, the other levels' proxies are "other size", Large's is the project's (kept)
    pm.setQuality(Q::Large);
    const ProxyCleanup::Plan plan = ProxyCleanup::plan({original});
    int otherSize = 0;
    for (const ProxyCleanup::Item& it : plan.items) {
        if (it.file.endsWith(".json")) continue;
        CHECK(it.reason == ProxyCleanup::Reason::OtherSize);
        CHECK(it.file != QFileInfo(ProxyManager::proxyPath(original)).absoluteFilePath());
        ++otherSize;
    }
    CHECK_EQ(otherSize, 3);
    CHECK_EQ(plan.kept, 1);

    // Another process (the app) set Medium meanwhile; this one (a long-running schneidi-cli/MCP) still has Large
    // cached: cleaning up follows the stored level - it keeps the 720p proxy and calls the 1080p one "other size"
    {
        QSettings().setValue("proxy/quality", "medium");
        const ProxyCleanup::Plan p2 = ProxyCleanup::plan({original});
        CHECK_EQ(p2.kept, 1);
        for (const ProxyCleanup::Item& it : p2.items)
            CHECK(it.file != QFileInfo(ProxyManager::proxyPath(original, 1280)).absoluteFilePath());
        CHECK(ProxyManager::quality() == Q::Medium);
        pm.setQuality(Q::Large);
    }

    // Switching back while a proxy is being made for the new level: the one of the old level is there, nothing is made
    // again (it would overwrite a good proxy)
    {
        pm.setQuality(Q::Medium);
        pm.remove({original});
        pm.setQuality(Q::Small);
        const QDateTime before = QFileInfo(ProxyManager::proxyPath(original, 960)).lastModified();
        pm.setQuality(Q::Medium);
        pm.generate({original});
        CHECK(pm.isPending(original));
        pm.setQuality(Q::Small);
        CHECK(!pm.isPending(original));
        CHECK_EQ(QFileInfo(ProxyManager::proxyPath(original, 960)).lastModified(), before);
    }

    // Changing the level while a proxy is being made: it is made again at the new size (not the old size under the
    // new name)
    pm.remove({original});
    pm.setQuality(Q::Small);
    pm.remove({original});
    pm.generate({original});
    CHECK(pm.isPending(original));
    pm.setQuality(Q::Medium);
    CHECK(pm.isPending(original));
    waitDone(pm, original);
    CHECK(pm.hasProxy(original));
    CHECK_EQ(pictureSize(ProxyManager::proxyPath(original)), QSize(1280, 720));
    CHECK(!QFileInfo::exists(ProxyManager::proxyPath(original, 960)));
    pm.setQuality(Q::Small);
}

// An interlaced original (x264 with interlaced coding, top field first): each frame's top field black, the bottom one
// white, swapping every frame. Scaled as one picture without deinterlacing, every proxy frame came out an even gray
// (the fields blended); deinterlaced, each frame is one field's picture - black or white
void testInterlaced(const QString& dir)
{
    const QString original = Check::makeMedia(
        dir + "/interlaced.mp4",
        {"-f", "lavfi", "-i",
         "color=c=black:size=1920x1080:rate=50:duration=1,format=yuv420p,"
         "geq=lum='if(eq(mod(N\\,4)\\,1)+eq(mod(N\\,4)\\,2)\\,235\\,16)':cb=128:cr=128,"
         "tinterlace=mode=interleave_top,setfield=tff",
         "-flags", "+ilme+ildct", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!original.isEmpty())) return;
    if (const auto r = Video::Reader::open(original, {}); CHECK(r)) CHECK(r->info().fieldOrder >= 2); // AV_FIELD_TT..
    ProxyManager pm;
    pm.setQuality(Q::Small);
    QString message;
    QObject::connect(&pm, &ProxyManager::failed, [&](const QString&, const QString& m) { message = m; });
    pm.generate({original});
    waitDone(pm, original);
    if (!message.isEmpty()) std::printf("proxy failed: %s\n", qPrintable(message));
    if (!CHECK(pm.hasProxy(original))) return;
    const std::unique_ptr<Video::Reader> proxy = Video::Reader::open(ProxyManager::proxyPath(original), {});
    if (!CHECK(proxy)) return;
    int blended = 0, frames = 0;
    for (int i = 0; i < 20; ++i) {
        const std::shared_ptr<const Video::Picture> pic = proxy->picture(i);
        if (!pic || !pic->frame) break;
        const AVFrame* f = pic->frame;
        double sum = 0;
        int n = 0;
        for (int y = f->height / 4; y < f->height * 3 / 4; ++y)
            for (int x = f->width / 4; x < f->width * 3 / 4; x += 4, ++n) sum += f->data[0][size_t(y) * f->linesize[0] + x];
        const double mean = n ? sum / n : 0;
        if (std::abs(mean - 125) < 60) ++blended;
        ++frames;
    }
    std::printf("interlaced original: %d of %d proxy frames with blended fields\n", blended, frames);
    CHECK(frames >= 10);
    CHECK_EQ(blended, 0);
}

// The deinterlacer gets the field shown first (parity tff/bff) as the decoder flags the pictures, else as the stream
// states it; a progressive source gets none. A bottom-first H.264 in MP4 states TT (the parser's guess) - only the
// decoded pictures say bottom first; in MKV the ffmpeg program writes BT (FFmpeg's "bottom first")
void testDeinterlaceArguments(const QString& dir)
{
    const auto make = [&](const QString& name, const QString& field) {
        QString chain = "color=c=gray:size=352x288:rate=25:duration=0.4,format=yuv420p";
        QStringList flags;
        if (!field.isEmpty()) {
            chain += ",tinterlace=mode=interleave_" + QString(field == "tff" ? "top" : "bottom") + ",setfield=" + field;
            flags << "-flags" << "+ilme+ildct";
        }
        return Check::makeMedia(dir + "/" + name,
                                QStringList{"-f", "lavfi", "-i", chain} + flags
                                    + QStringList{"-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    };
    const QString progressive = make("progressive.mp4", {}), tff = make("tff.mkv", "tff"), bff = make("bff.mkv", "bff"),
                  bffMp4 = make("bff.mp4", "bff");
    if (!CHECK(!progressive.isEmpty() && !tff.isEmpty() && !bff.isEmpty() && !bffMp4.isEmpty())) return;
    const auto filter = [](const QString& original) {
        const QStringList args = ProxyManager::proxyArguments(original, ProxyManager::kMaxSize);
        const qsizetype vf = args.indexOf("-vf");
        return vf >= 0 && vf + 1 < args.size() ? args[vf + 1] : QString("<no -vf>");
    };
    const QString p = filter(progressive), t = filter(tff), b = filter(bff), b4 = filter(bffMp4);
    std::printf("proxy filters: progressive '%s'\n  tff '%s'\n  bff '%s'\n  bff mp4 '%s'\n", qPrintable(p.left(50)),
                qPrintable(t.left(50)), qPrintable(b.left(50)), qPrintable(b4.left(50)));
    CHECK(!p.contains("bwdif") && !p.contains("yadif"));
    if (const auto r = Video::Reader::open(bff, {}); CHECK(r)) CHECK_EQ(r->info().fieldOrder, int(AV_FIELD_BT));
    if (const auto r = Video::Reader::open(tff, {}); CHECK(r)) CHECK_EQ(r->info().fieldOrder, int(AV_FIELD_TB));
    if (!t.contains("bwdif") && !t.contains("yadif")) {
        std::printf("  (the ffmpeg program has no deinterlacer: parity not checked)\n");
        return;
    }
    CHECK(t.contains("parity=tff"));
    CHECK(b.contains("parity=bff"));
    CHECK(b4.contains("parity=bff"));
}

// The filters of an ffmpeg program are kept only when listing them worked: a failed or timed-out `ffmpeg -filters`
// (a scanner holding the file, a slow first start) left an empty list for the program's life - no deinterlacing
void testProgramFiltersRetry(const QString& dir)
{
#ifdef Q_OS_UNIX
    const QString marker = dir + "/ffmpeg-works", program = dir + "/fake-ffmpeg";
    QFile f(program);
    if (!CHECK(f.open(QIODevice::WriteOnly))) return;
    f.write(QString("#!/bin/sh\n[ -f '%1' ] || exit 1\necho ' TSC bwdif             V->V       Deinterlace the input image.'\n")
                .arg(marker)
                .toUtf8());
    f.close();
    f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
    CHECK(ProxyManager::programFilters(program).isEmpty());
    QFile(marker).open(QIODevice::WriteOnly);
    CHECK(ProxyManager::programFilters(program).contains("bwdif"));
#else
    Q_UNUSED(dir);
#endif
}

QString modeText(Viewer* viewer)
{
    QApplication::processEvents(); // showsProxyChanged is queued
    QApplication::processEvents();
    const auto* label = viewer->findChild<QLabel*>("PanelTitle");
    return label ? label->text() : QString();
}

// The main window: the viewer says when it plays a proxy; another level offers to make the old proxies again
void testMainWindow(const QString& dir)
{
    const QString a = Check::makeMedia(dir + "/a.mp4", {"-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=25:duration=2",
                                                        "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!a.isEmpty())) return;
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 950);
    w.show();
    w.importFiles({a}, true);
    ProxyManager* proxies = engine.proxies();
    proxies->remove({a});
    auto* viewer = w.findChild<Viewer*>();
    if (!CHECK(viewer)) return;

    engine.showSource(a);
    QApplication::processEvents();
    CHECK(!engine.showsProxy());
    CHECK(!modeText(viewer).contains("Proxy"));

    proxies->generate({a});
    waitDone(*proxies, a);
    CHECK(proxies->hasProxy(a));
    engine.showSource(a); // the source view resolves its file when it opens it
    CHECK(engine.showsProxy());
    CHECK(modeText(viewer).contains("Proxy 540p"));

    // "Use proxy media" off: the original plays, no note (the source view reopens its file by itself)
    proxies->setEnabled(false);
    CHECK(!engine.showsProxy());
    CHECK(!modeText(viewer).contains("Proxy"));
    proxies->setEnabled(true);

    // The proxy of a file only in the Media Pool deleted while the source view shows it: the original at once (the
    // app resolves only the timeline's files again, the engine updates the source view's file itself)
    {
        const QString b = Check::makeMedia(dir + "/pool-only.mp4", {"-f", "lavfi", "-i",
                                           "testsrc2=size=1920x1080:rate=25:duration=1", "-c:v", "libx264", "-preset",
                                           "ultrafast", "-pix_fmt", "yuv420p"});
        if (CHECK(!b.isEmpty())) {
            w.importFiles({b});
            proxies->generate({b});
            waitDone(*proxies, b);
            engine.showSource(b);
            CHECK(engine.showsProxy());
            proxies->remove({b});
            QApplication::processEvents();
            // Windows removes no file a decoder has open: ProxyManager lets go of it and tries again after 0.3 s
            QElapsedTimer waited;
            waited.start();
            while (QFileInfo::exists(ProxyManager::proxyPath(b)) && waited.elapsed() < 3000)
                QApplication::processEvents(QEventLoop::AllEvents, 50);
            CHECK(!QFileInfo::exists(ProxyManager::proxyPath(b)));
            CHECK(!engine.showsProxy());
            CHECK(!modeText(viewer).contains("Proxy"));
            engine.showSource(a);
            CHECK(engine.showsProxy());
        }
    }

    // Level Medium: asked whether to make the one old proxy again; yes makes it at 720p
    QString asked;
    QTimer::singleShot(0, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        asked = box->text();
        box->button(QMessageBox::Yes)->click();
    });
    w.setProxyQuality(Q::Medium);
    CHECK(asked.contains("Eine Datei"));
    CHECK(asked.contains("720p"));
    CHECK(proxies->isPending(a));
    // Meanwhile the source view plays the original (it does not keep reading the 540p file under a "720p" note)
    CHECK(!engine.showsProxy());
    CHECK(!modeText(viewer).contains("Proxy"));
    waitDone(*proxies, a);
    CHECK_EQ(pictureSize(ProxyManager::proxyPath(a)), QSize(1280, 720));
    engine.showSource(a);
    CHECK(modeText(viewer).contains("Proxy 720p"));

    // Back to Small: the 540p proxy is still there - nothing to ask, the source view takes it at once
    asked.clear();
    QTimer::singleShot(0, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        asked = box->text();
        box->button(QMessageBox::No)->click();
    });
    w.setProxyQuality(Q::Small);
    QApplication::processEvents();
    CHECK(asked.isEmpty());
    CHECK(!proxies->isPending(a));
    CHECK(engine.showsProxy());
    CHECK(modeText(viewer).contains("Proxy 540p"));
    w.close();
}


#ifdef Q_OS_UNIX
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

// Another process stored another level: this one keeps its cached level until reloadQuality; then the next proxy is
// made at the new size, while the one being made finishes at (and under the name of) the size it started at
void testReloadQuality(const QString& dir)
{
    const QStringList video{"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264",
                            "-preset", "ultrafast", "-pix_fmt", "yuv420p"};
    const QString first = Check::makeMedia(dir + "/reload-first.mp4", video);
    const QString second = Check::makeMedia(dir + "/reload-second.mp4", video);
    if (!CHECK(!first.isEmpty() && !second.isEmpty())) return;
    QDir(ProxyManager::cacheDir()).removeRecursively();
    // The software encoder and the default level again, even when a failed check returns early
    struct Restore {
        Restore() { QSettings().setValue("proxy/encoder", "software"); }
        ~Restore()
        {
            QSettings().remove("proxy/encoder");
            QSettings().setValue("proxy/quality", "small");
            ProxyManager::reloadQuality();
        }
    } restore;
    // Logs each encoding call; the first file runs until the test changed the level (the trigger file; at most ~10 s)
    const QString log = dir + "/reload-calls.txt";
    const QString trigger = dir + "/reload-go";
    QFile::remove(trigger);
    FakeFfmpeg fake(dir + "/fake-reload",
                    "case \"$*\" in *-filters*) exit 0;; esac\n"
                    "echo \"$*\" >> '" + log.toUtf8() + "'\n"
                    "for last; do :; done\n"
                    "case \"$*\" in\n"
                    "  *reload-first.mp4*) i=0; while [ ! -e '" + trigger.toUtf8() + "' ] && [ \"$i\" -lt 400 ]; do "
                    "i=$((i + 1)); echo \"out_time_us=$((i * 2000))\"; sleep 0.025; done;;\n"
                    "esac\n"
                    "printf proxy > \"$last\"\n"
                    "exit 0\n");

    ProxyManager pm;
    pm.setQuality(Q::Small);
    int qualitySignals = 0;
    QObject::connect(&pm, &ProxyManager::qualityChanged, [&] { ++qualitySignals; });

    // Stored behind this process' back: the cached level stays until it is read again
    QSettings().setValue("proxy/quality", "large");
    CHECK(ProxyManager::quality() == Q::Small);
    ProxyManager::reloadQuality();
    CHECK(ProxyManager::quality() == Q::Large);
    CHECK_EQ(ProxyManager::maxSize(), 1920);
    QSettings().setValue("proxy/quality", "small");
    ProxyManager::reloadQuality();
    CHECK(ProxyManager::quality() == Q::Small);

    pm.generate({first, second});
    QElapsedTimer t;
    t.start();
    while (pm.progressOf(first) <= 0 && t.elapsed() < 5000) QApplication::processEvents(QEventLoop::AllEvents, 20);
    if (!CHECK(pm.progressOf(first) > 0)) return;
    QSettings().setValue("proxy/quality", "medium");
    ProxyManager::reloadQuality();
    CHECK(ProxyManager::quality() == Q::Medium);
    CHECK_EQ(pm.current(), first); // not started again (unlike setQuality in this process)
    if (QFile go(trigger); go.open(QIODevice::WriteOnly)) go.close(); // the first proxy may finish now
    waitDone(pm, second);
    waitDone(pm, first);

    QStringList calls;
    if (QFile f(log); f.open(QIODevice::ReadOnly | QIODevice::Text))
        calls = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
    if (CHECK_EQ(calls.size(), 2)) {
        CHECK(calls[0].contains("reload-first.mp4") && calls[0].contains("min(1,960/"));
        CHECK(calls[1].contains("reload-second.mp4") && calls[1].contains("min(1,1280/"));
    }
    CHECK(QFileInfo::exists(ProxyManager::proxyPath(first, 960)));   // the size it was made at
    CHECK(!QFileInfo::exists(ProxyManager::proxyPath(first, 1280)));
    CHECK(QFileInfo::exists(ProxyManager::proxyPath(second, 1280)));
    CHECK(!pm.hasProxy(first)); // not at the level stored now
    CHECK(pm.hasProxy(second));
    CHECK_EQ(qualitySignals, 0); // only setQuality says so
}
#endif

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("proxy_quality");
    QSettings().remove("proxy/quality");
    QDir(ProxyManager::cacheDir()).removeRecursively(); // test paths (QStandardPaths test mode)
    testLevels();
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    Check::initEngine();
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testSizes(tmp.path());
    testMainWindow(tmp.path());
    testInterlaced(tmp.path());
    testDeinterlaceArguments(tmp.path());
    testProgramFiltersRetry(tmp.path());
#ifdef Q_OS_UNIX
    testReloadQuality(tmp.path()); // a shell script as the fake ffmpeg
#endif
    QSettings().remove("proxy/quality");
    QDir(ProxyManager::cacheDir()).removeRecursively();
    return Check::result();
}
