// SPDX-License-Identifier: AGPL-3.0-only
// Background work at the bottom right of the page bar (ui/BackgroundJobs) and the proxies' batch progress
// (ui/ProxyProgress).
// ProxyBatch on made-up queues: count, overall fraction (finished files plus the running one's share), files that
// leave without a proxy drop out of the batch, a new batch starts at zero. BackgroundJobs alone: shown while a job
// runs, the first running job's text and percent, "+1" for a second job, ✕ calls the job's cancel, the done text stays
// for the hold time and then the indicator hides. In the app with tiny synthetic clips and the real ProxyManager
// (ffmpeg): the indicator shows "Proxy 1/3 – …" while pending, the tooltip names the waiting files, the Media Pool's
// thin bar shows too; after the last file "Proxies done", then it hides; ✕ cancels the queue.
// Failed proxies never block: no message box (a batch of failures opened one per file), the status bar names it, the
// indicator keeps one "proxies failed" entry (count) whose tooltip has each file with ffmpeg's last lines, until its ✕;
// a file whose proxy is made after all leaves it, another project clears it.
// An original replaced while its proxy is made: the batch goes on (shown, with its ✕) until the proxy of the new file is there.
// BACKGROUND_JOBS_DUMP=<folder>: pictures of the page bar and the pool header; BACKGROUND_JOBS_LANG=ru (another
// language), BACKGROUND_JOBS_FONT=1.25 (larger font) to check that the texts fit.

#include "check.h"

#include "app/MainWindow.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "engine/Engine.h"
#include "engine/FileStamp.h"
#include "engine/FilmstripStore.h"
#include "engine/MediaCache.h"
#include "engine/ProxyManager.h"
#include "engine/RenderCache.h"
#include "ui/BackgroundJobs.h"
#include "ui/ElidedLabel.h"
#include "ui/MediaPool.h"
#include "ui/ProxyProgress.h"
#include "ui/ReadingStatus.h"
#include "ui/timeline/TimelineView.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QTimer>
#include <QProgressBar>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <clocale>
#include <cmath>

namespace {

QString dumpDir() { return qEnvironmentVariable("BACKGROUND_JOBS_DUMP"); }

void dump(QWidget* w, const QString& name, QRect area = {})
{
    if (dumpDir().isEmpty()) return;
    QDir().mkpath(dumpDir());
    w->grab(area.isNull() ? QRect(QPoint(0, 0), QSize(-1, -1)) : area)
        .save(dumpDir() + "/" + name + "-" + qEnvironmentVariable("BACKGROUND_JOBS_LANG", "de") + ".png");
}

void settle()
{
    QTest::qWait(30);
    QApplication::processEvents();
}

bool near(double a, double b) { return std::abs(a - b) < 1e-9; }

void testBatch()
{
    ProxyBatch b;
    QSet<QString> made;
    const auto has = [&](const QString& p) { return made.contains(p); };
    CHECK(!b.active());
    CHECK(!b.update({"a", "b", "c"}, has));
    CHECK(b.active());
    CHECK_EQ(b.total(), 3);
    CHECK_EQ(b.done, 0);
    CHECK(near(b.fraction(0), 0.0));
    CHECK(near(b.fraction(50), 0.5 / 3));
    // More queued while it runs: the batch grows
    CHECK(!b.update({"a", "b", "c", "d"}, has));
    CHECK_EQ(b.total(), 4);
    // a finished, b canceled: b leaves the batch, a counts
    made.insert("a");
    CHECK(!b.update({"c", "d"}, has));
    CHECK_EQ(b.done, 1);
    CHECK_EQ(b.dropped, 1);
    CHECK_EQ(b.total(), 3);
    CHECK(near(b.fraction(34), (1 + 0.34) / 3));
    CHECK(near(b.fraction(250), 2.0 / 3)); // clamped
    made.insert("c");
    made.insert("d");
    CHECK(b.update({}, has)); // ended
    CHECK(!b.active());
    CHECK_EQ(b.done, 3);
    CHECK_EQ(b.dropped, 1);
    CHECK(!b.update({}, has)); // ends only once
    // A new batch starts at zero
    CHECK(!b.update({"e"}, has));
    CHECK_EQ(b.done, 0);
    CHECK_EQ(b.dropped, 0);
    CHECK_EQ(b.total(), 1);
}

// ElidedLabel at its own size hint shows its whole text (the hint was the integer advance, at which elidedText()
// could already cut: "Прокс…отовы" in the status bar)
void testElidedHint()
{
    for (const QString& text : {QString("Proxys fertig"), QString("Прокси готовы"), QString("Прокси 2/3 – clip-2.mp4 – 0 %"),
                                QString("Proxy 2/5 – clip.mp4 – 34 %")}) {
        ElidedLabel l(Qt::ElideMiddle);
        l.setFullText(text);
        CHECK_EQ(l.fontMetrics().elidedText(text, Qt::ElideMiddle, l.sizeHint().width()), text);
        CHECK_EQ(l.fontMetrics().elidedText(text, Qt::ElideRight, l.sizeHint().width()), text);
    }
}

void testIndicator()
{
    BackgroundJobs jobs;
    jobs.setHoldMs(80);
    jobs.resize(400, 24);
    CHECK(jobs.isHidden());
    int canceled = 0;
    BackgroundJobs::Job job;
    job.text = "Proxy 2/5 – clip.mp4 – 34 %";
    job.fraction = 0.268;
    job.toolTip = "Waiting:\n  b.mp4";
    job.cancel = [&] { ++canceled; };
    jobs.setJob("proxies", job);
    CHECK(!jobs.isHidden());
    CHECK_EQ(jobs.text(), job.text);
    CHECK_EQ(jobs.percent(), 27);
    CHECK(jobs.toolTip().contains("b.mp4"));
    auto* cancel = jobs.findChild<QToolButton*>("background_jobs_cancel");
    if (CHECK(cancel && !cancel->isHidden())) {
        cancel->click();
        CHECK_EQ(canceled, 1);
    }
    // A second job: the first stays in front, the other counted; both in the tooltip
    BackgroundJobs::Job other;
    other.text = "Transcript – 10 %";
    other.fraction = -1; // busy
    jobs.setJob("transcript", other);
    CHECK(jobs.text().startsWith(job.text));
    CHECK(jobs.text().contains(T("(+%1)").arg(1)));
    CHECK(jobs.toolTip().contains("Transcript"));
    // The first finishes: the running one comes to the front (busy bar: no percent)
    jobs.finishJob("proxies", T("Proxys fertig"));
    CHECK_EQ(jobs.text(), other.text);
    CHECK_EQ(jobs.percent(), -1);
    jobs.removeJob("transcript");
    CHECK_EQ(jobs.text(), T("Proxys fertig"));
    CHECK(cancel && cancel->isHidden());
    CHECK(!jobs.isHidden());
    QTest::qWait(150);
    CHECK(jobs.isHidden());
    CHECK(jobs.jobIds().isEmpty());
    // A job coming back during the hold time keeps it
    jobs.setJob("proxies", job);
    jobs.finishJob("proxies", "done");
    jobs.setJob("proxies", job);
    QTest::qWait(150);
    CHECK(!jobs.isHidden());
    CHECK_EQ(jobs.text(), job.text);
}

QStringList makeClips(const QString& dir, const QString& prefix, int n)
{
    QStringList out;
    for (int i = 0; i < n; ++i) {
        const QString f = Check::makeMedia(
            QString("%1/%2-%3.mp4").arg(dir, prefix).arg(i + 1),
            {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=1", "-c:v", "libx264", "-preset", "ultrafast",
             "-pix_fmt", "yuv420p"});
        if (!f.isEmpty()) out << f;
    }
    return out;
}

// Reading files in (ui/ReadingStatus): nothing for a short job, the file and what for once it takes a while, behind other
// jobs, gone afterwards
void testReading(const QString& dir)
{
    const QString film = Check::makeMedia(dir + "/reading film of a long day 2026-12-24.mkv",
                                          {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25,noise=alls=20:allf=t", "-t", "20",
                                           "-c:v", "libx264", "-preset", "ultrafast", "-g", "25", "-pix_fmt", "yuv420p"});
    if (!CHECK(!film.isEmpty())) return;
    const QSize size = QSize(480, 24);
    { // read in a moment: never shown
        BackgroundJobs jobs;
        MediaCache cache;
        new ReadingStatus(&cache, &jobs, 1000, 50);
        cache.thumbnail(film, 0);
        QElapsedTimer t;
        t.start();
        bool seen = false;
        while (t.elapsed() < 1400) {
            QTest::qWait(10);
            seen = seen || !jobs.jobIds().isEmpty();
        }
        CHECK(!seen);
        CHECK(!cache.cachedThumbnail(film, 0).isNull() && cache.reading().isEmpty());
    }
    QDir(FilmstripStore::folder()).removeRecursively();
    BackgroundJobs jobs;
    jobs.resize(size);
    MediaCache cache;
    new ReadingStatus(&cache, &jobs, 200, 50);
    cache.holdFinePassForTest(film, 3); // the pass stops in the middle
    cache.thumbnail(film, 0);
    QTest::qWait(60);
    CHECK(jobs.jobIds().isEmpty());
    CHECK(QTest::qWaitFor([&] { return jobs.hasJob("reading"); }, 5000));
    CHECK_EQ(jobs.text(), T("Liest %1 ein").arg(QStringLiteral("reading film \u2026") + "2026-12-24.mkv")); // a long name shortened ...
    CHECK(jobs.toolTip().contains(T("Liest %1 ein (Filmstreifen)").arg("reading film of a long day 2026-12-24.mkv"))); // ... whole here
    CHECK(jobs.findChild<QProgressBar*>()->isHidden());
    dump(&jobs, "reading");
    BackgroundJobs::Job other;
    other.text = "Proxy 1/1";
    other.fraction = 0.5;
    jobs.setJob("proxies", other);
    CHECK_EQ(jobs.text(), QString("Proxy 1/1")); // work with an amount goes first, no "+1" for the reading
    jobs.finishJob("proxies", "done");
    CHECK_EQ(jobs.text(), QString("done"));
    jobs.removeJob("proxies");
    CHECK(jobs.text().contains("reading film "));
    cache.holdFinePassForTest({}, 0);
    CHECK(QTest::qWaitFor([&] { return jobs.jobIds().isEmpty(); }, 5000));
    CHECK(jobs.isHidden());
}

void testApp(MainWindow& w, Engine& engine, const QString& dir)
{
    auto* jobs = w.findChild<BackgroundJobs*>();
    auto* pool = w.findChild<MediaPool*>();
    if (!CHECK(jobs && pool)) return;
    QWidget* bar = w.findChild<QWidget*>("PageBar"); // the bottom row (the status bar itself is hidden)
    if (!CHECK(bar && bar->isAncestorOf(jobs))) return;
    CHECK(jobs->isHidden());
    jobs->setHoldMs(300);
    ProxyManager* proxies = engine.proxies();
    ProxyProgress* progress = ProxyProgress::of(proxies);
    CHECK_EQ(ProxyProgress::of(proxies), progress); // one per manager
    auto* poolBar = pool->findChild<QProgressBar*>("pool_proxy_bar");
    if (!CHECK(poolBar)) return;
    CHECK(poolBar->isHidden());

    const QStringList clips = makeClips(dir, "clip", 3);
    if (!CHECK_EQ(clips.size(), 3)) return;
    w.importFiles(clips, true);
    settle();
    proxies->generate(clips);
    // At once: shown, the first of three, the others waiting in the tooltip
    CHECK(!jobs->isHidden());
    CHECK(jobs->text().startsWith(T("Proxy %1/%2 – %3 – %4 %").arg(1).arg(3).arg("clip-1.mp4").arg(0).section(" – ", 0, 1)));
    CHECK(jobs->toolTip().contains(T("Wartend:")));
    CHECK(jobs->toolTip().contains("clip-2.mp4") && jobs->toolTip().contains("clip-3.mp4"));
    CHECK(!jobs->toolTip().contains("clip-1.mp4\n")); // the running one is not waiting
    CHECK_EQ(jobs->percent(), 0);
    CHECK(!poolBar->isHidden());
    settle();
    dump(bar, "statusbar-running");
    // Counts up file by file, never backwards
    int lastPercent = 0;
    bool sawSecond = false;
    QElapsedTimer t;
    t.start();
    while (proxies->pendingCount() > 0 && t.elapsed() < 60000) {
        QTest::qWait(10);
        if (jobs->percent() >= 0) {
            CHECK(jobs->percent() >= lastPercent);
            lastPercent = jobs->percent();
        }
        if (!sawSecond && jobs->text().contains("2/3")) {
            sawSecond = true;
            CHECK(jobs->percent() >= 33);
            CHECK(poolBar->value() >= 333);
            dump(bar, "statusbar-second");
            dump(pool, "pool-second", QRect(0, 0, pool->width(), 60));
        }
    }
    CHECK_EQ(proxies->pendingCount(), 0);
    CHECK(sawSecond);
    for (const QString& c : clips) CHECK(proxies->hasProxy(c));
    // Done: says so, then hides; the pool's bar goes at once
    CHECK(!jobs->isHidden());
    CHECK_EQ(jobs->text(), T("Proxys fertig"));
    CHECK(poolBar->isHidden());
    settle();
    dump(bar, "statusbar-done");
    QTest::qWait(450);
    CHECK(jobs->isHidden());

    // Cancel with the ✕: everything waiting goes, "canceled", then hidden
    const QStringList more = makeClips(dir, "more", 3);
    if (!CHECK_EQ(more.size(), 3)) return;
    proxies->generate(more);
    CHECK(!jobs->isHidden());
    CHECK(jobs->text().contains("1/3"));
    auto* cancel = jobs->findChild<QToolButton*>("background_jobs_cancel");
    if (!CHECK(cancel && cancel->isVisible())) return;
    QTest::mouseClick(cancel, Qt::LeftButton);
    settle();
    CHECK_EQ(proxies->pendingCount(), 0);
    CHECK_EQ(jobs->text(), T("Proxy-Erzeugung abgebrochen"));
    CHECK(poolBar->isHidden());
    QTest::qWait(450);
    CHECK(jobs->isHidden());
    for (const QString& c : more) CHECK(!proxies->hasProxy(c));
}

// The original is replaced while its proxy is made: thrown away and made anew once the file holds still. Until then the
// file waits - the batch is not over, and the ✕ still cancels it
void testReplacedOriginal(MainWindow& w, Engine& engine, const QString& dir)
{
    auto* jobs = w.findChild<BackgroundJobs*>();
    auto* pool = w.findChild<MediaPool*>();
    if (!CHECK(jobs && pool)) return;
    auto* poolCancel = pool->findChild<QToolButton*>("pool_proxy_cancel");
    if (!CHECK(poolCancel)) return;
    ProxyManager* proxies = engine.proxies();
    ProxyProgress* progress = ProxyProgress::of(proxies);
    const QStringList clips = makeClips(dir, "replaced", 2);
    if (!CHECK_EQ(clips.size(), 2)) return;
    const auto replaceWhileMade = [&](const QString& clip) {
        proxies->setPlaybackActive(true); // its ffmpeg waits, so the file is replaced in time
        proxies->generate({clip});
        QFile f(clip);
        CHECK(f.open(QIODevice::ReadWrite)
              && f.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
        f.close();
        proxies->setPlaybackActive(false);
        QElapsedTimer t;
        t.start();
        while (!proxies->current().isEmpty() && t.elapsed() < 20000) QTest::qWait(5);
        return CHECK(proxies->current().isEmpty() && proxies->isPending(clip) && !proxies->hasProxy(clip));
    };
    QSignalSpy finished(progress, &ProxyProgress::finished);
    if (!replaceWhileMade(clips[0])) return;
    CHECK_EQ(proxies->pendingCount(), 1);
    CHECK_EQ(proxies->queued(), QStringList{clips[0]});
    CHECK_EQ(finished.count(), 0);
    CHECK(progress->active());
    CHECK(jobs->text().contains("1/1") && jobs->text().contains("replaced-1.mp4"));
    CHECK(!poolCancel->isHidden());
    QString poolText;
    for (const QLabel* l : pool->findChildren<QLabel*>())
        if (l->isVisible() && l->text().startsWith("Proxy: ")) poolText = l->text();
    CHECK_EQ(poolText, T("Proxy: %1 – %2 %").arg("replaced-1.mp4").arg(0));
    QElapsedTimer t;
    t.start();
    while (proxies->isPending(clips[0]) && t.elapsed() < 20000) QTest::qWait(10);
    CHECK(proxies->hasProxy(clips[0]));
    CHECK_EQ(proxies->pendingCount(), 0);
    CHECK_EQ(finished.count(), 1);
    CHECK_EQ(jobs->text(), T("Proxys fertig"));
    // Canceled while it waits: not made later
    if (!replaceWhileMade(clips[1])) return;
    auto* cancel = jobs->findChild<QToolButton*>("background_jobs_cancel");
    if (CHECK(cancel && cancel->isVisible())) QTest::mouseClick(cancel, Qt::LeftButton);
    CHECK_EQ(proxies->pendingCount(), 0);
    CHECK_EQ(jobs->text(), T("Proxy-Erzeugung abgebrochen"));
    CHECK(poolCancel->isHidden());
    QTest::qWait(FileStamp::kSettleMs + 300);
    CHECK(!proxies->isPending(clips[1]) && !proxies->hasProxy(clips[1]));
    CHECK(jobs->isHidden());
}

// Proxy errors: emitted as ProxyManager emits them (ffmpeg's tail), plus a real one (a file without video)
void testFailures(MainWindow& w, Engine& engine, const QString& dir)
{
    auto* jobs = w.findChild<BackgroundJobs*>();
    if (!CHECK(jobs)) return;
    ProxyManager* proxies = engine.proxies();
    // A message box would block right in the emit: closed by this timer, counted as a failure of the test
    int boxes = 0;
    QTimer closer;
    QObject::connect(&closer, &QTimer::timeout, [&] {
        for (QWidget* top : QApplication::topLevelWidgets())
            if (auto* box = qobject_cast<QMessageBox*>(top); box && box->isVisible()) {
                ++boxes;
                box->done(0);
            }
    });
    closer.start(20);
    for (int i = 1; i <= 3; ++i)
        emit proxies->failed(QString("%1/broken-%2.mp4").arg(dir).arg(i),
                             T("Proxy konnte nicht erzeugt werden:\n%1").arg(QString("[h264 @ 0x1] error %1 while decoding").arg(i)));
    settle();
    CHECK_EQ(boxes, 0);
    CHECK(w.statusBar()->currentMessage().contains("broken-3.mp4"));
    CHECK(jobs->hasJob("proxy_errors"));
    CHECK(!jobs->isHidden());
    CHECK_EQ(jobs->text(), T("%1 Proxys fehlgeschlagen").arg(3));
    CHECK(jobs->percent() < 0); // a message, no progress bar
    for (int i = 1; i <= 3; ++i) {
        CHECK(jobs->toolTip().contains(QString("broken-%1.mp4").arg(i)));
        CHECK(jobs->toolTip().contains(QString("error %1 while decoding").arg(i)));
    }
    // A real failure through the queue: sound only, no video
    const QString wav = Check::makeMedia(dir + "/sound.wav", {"-f", "lavfi", "-i", "sine=frequency=440:duration=1"});
    if (CHECK(!wav.isEmpty())) {
        proxies->generate({wav});
        QElapsedTimer t;
        t.start();
        while (proxies->pendingCount() > 0 && t.elapsed() < 20000) QTest::qWait(10);
        settle();
        CHECK_EQ(boxes, 0);
        CHECK(jobs->toolTip().contains("sound.wav"));
        CHECK_EQ(jobs->text(), T("%1 Proxys fehlgeschlagen").arg(4));
    }
    // Stays (no hold time) until dismissed with its ✕
    QTest::qWait(jobs->holdMs() + 150);
    CHECK(jobs->hasJob("proxy_errors"));
    auto* cancel = jobs->findChild<QToolButton*>("background_jobs_cancel");
    if (CHECK(cancel && cancel->isVisible())) {
        QTest::mouseClick(cancel, Qt::LeftButton);
        settle();
        CHECK(!jobs->hasJob("proxy_errors"));
        CHECK(jobs->isHidden());
    }
    // The next failure starts a new count
    emit proxies->failed(dir + "/again.mp4", "boom");
    settle();
    CHECK(jobs->hasJob("proxy_errors"));
    CHECK_EQ(jobs->text(), T("Proxy fehlgeschlagen: %1").arg("again.mp4"));
    CHECK(jobs->toolTip().contains("again.mp4"));
    // A failed file whose proxy is made after all (tried again) leaves the list
    const QString made = dir + "/clip-1.mp4"; // has its proxy from testApp
    if (CHECK(proxies->hasProxy(made))) {
        emit proxies->failed(made, "first try failed");
        settle();
        CHECK_EQ(jobs->text(), T("%1 Proxys fehlgeschlagen").arg(2));
        emit proxies->proxyChanged(made); // as when its proxy is finished
        settle();
        CHECK_EQ(jobs->text(), T("Proxy fehlgeschlagen: %1").arg("again.mp4"));
        CHECK(!jobs->toolTip().contains("clip-1.mp4"));
    }
    // Another project: its files, not the old ones' failures
    auto* project = w.findChild<Project*>();
    if (CHECK(project)) {
        project->reset();
        settle();
        CHECK(!jobs->hasJob("proxy_errors"));
        CHECK(ProxyProgress::of(proxies)->failures().isEmpty());
    }
    CHECK_EQ(boxes, 0);
}

} // namespace

// Render cache (Playback > Render Cache: Smart renders clips with effects ahead): a job while it renders ("Render-Cache
// – <clip> – 0 %", what it is and how to switch it off in the tooltip), the ruler bar names the clip and its state;
// the ✕ pauses it until the next change of a cached clip; the app's live state tells an AI the same
void testRenderCache(MainWindow& w, Engine& engine, const QString& dir)
{
    auto* jobs = w.findChild<BackgroundJobs*>();
    auto* view = w.findChild<TimelineView*>();
    if (!CHECK(jobs && view)) return;
    jobs->setHoldMs(300);
    QTest::qWait(450);
    CHECK(jobs->isHidden());
    const QStringList clips = makeClips(dir, "cache", 1);
    if (!CHECK_EQ(clips.size(), 1)) return;
    RenderCache* cache = engine.renderCache();
    cache->clear();
    cache->setPlaying(true); // holds the render at 0 % (it pauses while the preview plays)
    w.importFiles(clips, true);
    settle();
    int id = 0;
    for (const Track& t : w.liveProject()->timeline().video)
        for (const Clip& c : t.clips)
            if (c.mediaPath == clips[0]) id = c.id;
    if (!CHECK(id > 0)) return;
    w.editor()->addEffect({id}, "blur");
    cache->setMode(RenderCache::Mode::Smart);
    QElapsedTimer t;
    t.start();
    while (!cache->isRendering() && t.elapsed() < 10000) QTest::qWait(20);
    settle();
    if (!CHECK(cache->isRendering())) return;
    CHECK_EQ(jobs->text(), T("Render-Cache – %1 – %2 %").arg("cache-1.mp4").arg(0));
    CHECK(jobs->toolTip().contains(T("✕ pausiert bis zur nächsten Änderung. Ausschalten: Wiedergabe › Render-Cache › Aus")));
    auto* cancel = jobs->findChild<QToolButton*>("background_jobs_cancel");
    if (!CHECK(cancel && cancel->isVisible())) return;
    CHECK_EQ(cancel->toolTip(), T("Render-Cache pausieren (bis zur nächsten Änderung)"));
    QJsonObject live = w.liveRenderCache();
    CHECK_EQ(live["mode"].toString(), QString("smart"));
    CHECK_EQ(live["state"].toString(), QString("rendering"));
    CHECK_EQ(live["clip"].toString(), QString("cache-1.mp4"));
    // The bar at the top of the ruler: the clip and its state
    auto rulerTip = [view] {
        for (int x = 0; x < view->width(); x += 4)
            if (const QString tip = view->renderCacheToolTip(QPoint(x, 1)); !tip.isEmpty()) return tip;
        return QString();
    };
    CHECK(rulerTip().startsWith(T("Render-Cache: %1 – %2").arg("cache-1.mp4", T("noch nicht gerendert"))));
    CHECK(view->renderCacheToolTip(QPoint(view->width() / 2, 20)).isEmpty()); // below the bar: not its tooltip
    settle();
    dump(w.findChild<QWidget*>("PageBar"), "statusbar-render-cache");

    // ✕: paused until the next change
    QTest::mouseClick(cancel, Qt::LeftButton);
    settle();
    CHECK(cache->isPaused());
    CHECK(!cache->isRendering());
    CHECK_EQ(jobs->text(), T("Render-Cache pausiert bis zur nächsten Änderung"));
    CHECK(rulerTip().contains(T("pausiert")));
    CHECK_EQ(w.liveRenderCache()["state"].toString(), QString("paused"));
    cache->setPlaying(false);
    QTest::qWait(2500); // longer than the rest before rendering
    CHECK(cache->isPaused());
    CHECK(!cache->isRendering());
    CHECK(jobs->isHidden());

    // A change of the clip resumes; at the end "done"
    w.editor()->modifyClips({id}, "trim", [](Clip& c) { c.out -= 2; });
    bool done = false;
    t.restart();
    while (!done && t.elapsed() < 60000) {
        QTest::qWait(10);
        done = jobs->text() == T("Render-Cache fertig");
    }
    CHECK(done);
    CHECK(!cache->isPaused());
    CHECK_EQ(w.liveRenderCache()["state"].toString(), QString("idle"));
    CHECK_EQ(w.liveRenderCache()["cached"].toInt(), 1);
    CHECK(rulerTip().contains(T("fertig")));
    // An AI pauses it the same way and resumes it (pause:false)
    w.editor()->modifyClips({id}, "trim", [](Clip& c) { c.out -= 2; });
    t.restart();
    while (!cache->isRendering() && t.elapsed() < 10000) QTest::qWait(10);
    w.liveRenderCacheControl("", true);
    CHECK(cache->isPaused());
    CHECK_EQ(w.liveRenderCache()["state"].toString(), QString("paused"));
    w.liveRenderCacheControl("", false);
    CHECK(!cache->isPaused());
    CHECK(cache->pendingCount() > 0 || cache->isRendering());
    t.restart();
    while (w.liveRenderCache()["state"].toString() != "idle" && t.elapsed() < 60000) QTest::qWait(20);
    CHECK_EQ(w.liveRenderCache()["state"].toString(), QString("idle"));
    // ... and switches it off
    w.liveRenderCacheControl("off", false);
    CHECK(cache->mode() == RenderCache::Mode::Off);
    CHECK_EQ(w.liveRenderCache()["state"].toString(), QString("off"));
    cache->setMode(RenderCache::Mode::User);
    cache->clear();
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("background-jobs");
    I18n::install(qEnvironmentVariable("BACKGROUND_JOBS_LANG", "de"));
    if (const double scale = qEnvironmentVariable("BACKGROUND_JOBS_FONT").toDouble(); scale > 0) {
        QFont font = QApplication::font();
        font.setPointSizeF(font.pointSizeF() * scale);
        QApplication::setFont(font);
    }
    testBatch();
    testElidedHint();
    testIndicator();
    if (!Check::haveFfmpeg()) return Check::result();
    QTemporaryDir dir;
    testReading(dir.path());
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1366, 768);
    w.show();
    w.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&w));
    testApp(w, engine, dir.path());
    testReplacedOriginal(w, engine, dir.path());
    testFailures(w, engine, dir.path());
    testRenderCache(w, engine, dir.path());
    return Check::result();
}
