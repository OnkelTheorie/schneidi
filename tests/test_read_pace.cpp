// SPDX-License-Identifier: AGPL-3.0-only
// The speed limit for reading media in (engine/ReadPace): the budget's arithmetic, one limit for waveform and filmstrip
// together and for the proxy's ffmpeg, only network drives unless told otherwise, nothing else slowed down, a change
// and quitting take effect at once.
#include "check.h"

#include "engine/Background.h"
#include "engine/FilmstripStore.h"
#include "engine/MediaCache.h"
#include "engine/NetworkDrive.h"
#include "engine/ProxyManager.h"
#include "engine/ReadPace.h"
#include "engine/video/Thumbnails.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>

#include <functional>

namespace {

bool waitFor(const std::function<bool()>& done, int ms = 20000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        if (done()) return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return done();
}

void budget()
{
    ReadPace::Budget b;
    CHECK_EQ(b.take(1'000'000, 0, 8), 1'000'000); // 1 MB at 8 Mbit/s: a second
    CHECK_EQ(b.take(500'000, 250'000, 8), 1'250'000); // another reader a quarter second later stands behind the first
    CHECK_EQ(b.take(1'000'000, 9'000'000, 80), 100'000); // idle time is not saved up
    CHECK_EQ(b.take(1'000'000, 9'000'000, 0), 0);
    // An hour of 32 KB reads of four readers: the sum keeps to the limit
    ReadPace::Budget shared;
    qint64 now = 0, bytes = 0;
    qint64 free[4] = {0, 0, 0, 0};
    while (now < 3'600'000'000LL) {
        int next = 0;
        for (int i = 1; i < 4; ++i)
            if (free[i] < free[next]) next = i;
        now = std::max(now, free[next]);
        bytes += 32768;
        free[next] = now + shared.take(32768, now, 50);
    }
    const double mbit = double(bytes) * 8 / double(now);
    Check::report(mbit > 49.9 && mbit < 50.1, "four readers, 50 Mbit/s", __FILE__, __LINE__, QString::number(mbit));
}

void settings()
{
    CHECK(ReadPace::limit() == ReadPace::Limit{}); // off by default, network drives only
    CHECK(!ReadPace::covers(true) && !ReadPace::covers(false));
    ReadPace::saveLimit({50, false});
    CHECK(ReadPace::covers(true) && !ReadPace::covers(false));
    CHECK_EQ(QSettings().value("performance/readLimitMbit").toInt(), 50);
    ReadPace::saveLimit({50, true});
    CHECK(ReadPace::covers(false) && QSettings().value("performance/readLimitEveryDrive").toBool());
    ReadPace::saveLimit({});
}

const ProjectFormat kFormat{640, 360, {25, 1}};

// Milliseconds until waveform and whole filmstrip of `film` are there (caches emptied before)
qint64 readIn(const QString& film)
{
    QDir(FilmstripStore::folder()).removeRecursively();
    QDir(FilmstripStore::folder() + "/../peaks").removeRecursively();
    QElapsedTimer t;
    t.start();
    MediaCache cache;
    cache.setFormat(kFormat);
    cache.thumbnail(film, 0);
    const QString strip = FilmstripStore::file(film, kFormat.rate, QSize(160, 90));
    CHECK(waitFor([&] {
        const auto w = cache.waveform(film);
        return w && w->complete && QFile::exists(strip);
    }));
    return t.elapsed();
}

void sharedLimit(const QString& film)
{
    const qint64 size = QFileInfo(film).size();
    ReadPace::setLimit({});
    const qint64 open = readIn(film);
    // Matroska: both passes read the whole file. A rate at which the two together take about two seconds
    const int mbit = std::max(1, int(2 * size * 8 / 2'000'000));
    const double expected = double(2 * size) * 8 / mbit / 1000;
    ReadPace::setLimit({mbit, false});
    const qint64 ownDisk = readIn(film); // network drives only: this one is none
    ReadPace::setLimit({mbit, true});
    const qint64 limited = readIn(film);
    std::printf("%lld KB read twice: %lld ms without a limit, own disk %lld ms; %d Mbit/s: %lld ms (expected %.0f)\n",
                size / 1024, open, ownDisk, mbit, limited, expected);
    CHECK(open < 1000 && ownDisk < 1000);
    CHECK(limited > expected * 0.85 && limited < expected * 1.4 + 300);

    // Somebody else's reads (preview, export, a still) are not slowed down, whatever the limit
    ReadPace::setLimit({1, true});
    QElapsedTimer t;
    t.start();
    int pictures = 0;
    Video::keyFrames(film, {QSize(160, 90), 1}, [&](double, const QImage&) { return ++pictures > 0; });
    CHECK(pictures > 5);
    CHECK(t.elapsed() < 1000);
    ReadPace::setLimit({});
}

void atOnce(const QString& film)
{
    // Quitting while both passes wait for a very low limit
    ReadPace::setLimit({1, true});
    qint64 closing = 0;
    {
        QDir(FilmstripStore::folder()).removeRecursively();
        QDir(FilmstripStore::folder() + "/../peaks").removeRecursively();
        auto cache = std::make_unique<MediaCache>();
        cache->setFormat(kFormat);
        cache->thumbnail(film, 0);
        cache->waveform(film);
        waitFor([] { return false; }, 300);
        QElapsedTimer t;
        t.start();
        cache.reset();
        closing = t.elapsed();
    }
    CHECK(closing < 300);
    CHECK(!QFile::exists(FilmstripStore::file(film, kFormat.rate, QSize(160, 90))));
    // ... nothing half-read was stored as a waveform either: the next cache decodes it
    ReadPace::setLimit({});
    {
        MediaCache cache;
        cache.setFormat(kFormat);
        CHECK(waitFor([&] {
            const auto w = cache.waveform(film);
            return w && w->complete;
        }));
        CHECK_EQ(cache.waveDecodes(), 1);
    }

    // Taking the limit away while it is reading
    ReadPace::setLimit({1, true});
    QDir(FilmstripStore::folder()).removeRecursively();
    MediaCache cache;
    cache.setFormat(kFormat);
    cache.thumbnail(film, 0);
    waitFor([] { return false; }, 300);
    const QString strip = FilmstripStore::file(film, kFormat.rate, QSize(160, 90));
    CHECK(!QFile::exists(strip));
    ReadPace::setLimit({});
    QElapsedTimer t;
    t.start();
    CHECK(waitFor([&] { return QFile::exists(strip); }));
    CHECK(t.elapsed() < 1000);
    std::printf("closing at 1 Mbit/s: %lld ms, limit taken away: done after %lld ms\n", closing, t.elapsed());
}

// The proxy's ffmpeg: a real one, reading a film on a "network drive"
void proxy(const QString& film)
{
    ProxyManager::setEncoder(ProxyManager::Encoder::Software);
    const auto make = [&](const std::function<void()>& meanwhile) {
        QFile::remove(ProxyManager::proxyPath(film));
        ProxyManager pm;
        QElapsedTimer t;
        t.start();
        pm.generate({film});
        if (meanwhile) meanwhile();
        CHECK(waitFor([&] { return pm.hasProxy(film); }, 60000));
        return t.elapsed();
    };
    ReadPace::setLimit({});
    const qint64 open = make({});
    // So that the reading alone takes 2 s longer than the whole job did
    const double seconds = double(open) / 1000 + 2;
    const int mbit = std::max(1, int(double(QFileInfo(film).size()) * 8 / 1e6 / seconds));
    const double expected = double(QFileInfo(film).size()) * 8 / mbit / 1000;
    ReadPace::setLimit({mbit, false});
    const qint64 ownDisk = make({});
    NetworkDrive::pretendForTest(QFileInfo(film).absolutePath());
    const qint64 limited = make({});
    std::printf("proxy: %lld ms without a limit, own disk %lld ms; %d Mbit/s: %lld ms (reading alone %.0f)\n", open, ownDisk,
                mbit, limited, expected);
    if (Background::bytesReadBy(QProcess()) == -1) CHECK(true); // not running: no number
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
    CHECK(limited > expected * 0.8);
    CHECK(double(ownDisk) < expected * 0.8);
    // Taken away while it waits: goes on at once; canceled while it waits: gone at once
    ReadPace::setLimit({1, false});
    CHECK(make([] {
        waitFor([] { return false; }, 1500);
        ReadPace::setLimit({});
    }) < 1500 + 3 * open + 1500);
    ReadPace::setLimit({1, false});
    {
        QFile::remove(ProxyManager::proxyPath(film));
        ProxyManager pm;
        pm.generate({film});
        waitFor([] { return false; }, 1500);
        CHECK(!pm.hasProxy(film));
        QElapsedTimer t;
        t.start();
        pm.cancelAll();
        CHECK(t.elapsed() < 500);
    }
#endif
    ReadPace::setLimit({});
    NetworkDrive::pretendForTest({});
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("read-pace");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    Check::initEngine();

    budget();
    settings();
    QTemporaryDir dir;
    // Under two minutes (one pass, no coarse one before it), sound and picture interleaved
    const QString film = Check::makeMedia(dir.filePath("film.mkv"),
                                          {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25,noise=alls=10:allf=t", "-f", "lavfi",
                                           "-i", "sine=frequency=440", "-t", "20", "-c:v", "libx264", "-preset", "ultrafast", "-g",
                                           "25", "-pix_fmt", "yuv420p", "-c:a", "aac"});
    if (!CHECK(!film.isEmpty())) return Check::result();
    sharedLimit(film);
    atOnce(film);
    proxy(film);
    return Check::result();
}
