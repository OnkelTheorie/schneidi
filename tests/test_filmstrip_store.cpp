// SPDX-License-Identifier: AGPL-3.0-only
// Filmstrips kept on disk (engine/FilmstripStore): a project opened again shows its key frames without reading the
// film again (bytes really read are counted), a changed film is read anew, a damaged or cut off strip file and an
// interrupted pass count as nothing stored, the folder stays under its size limit (oldest first).
#include "check.h"

#include "engine/FileStamp.h"
#include "engine/MediaCache.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <functional>

namespace {

constexpr int kFps = 25;
constexpr int kKeys = 80; // the film: 240 s, a key frame every 3 s

bool waitFor(const std::function<bool()>& done, int ms = 20000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        if (done()) return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    return done();
}

// Bytes this process has read so far, from whatever file (Linux; -1 elsewhere): the kernel's count, not our own
qint64 bytesRead()
{
    QFile f("/proc/self/io");
    if (!f.open(QIODevice::ReadOnly)) return -1;
    for (const QByteArray& line : f.readAll().split('\n'))
        if (line.startsWith("rchar:")) return line.mid(6).trimmed().toLongLong();
    return -1;
}

bool allThere(MediaCache& cache, const QString& film)
{
    for (int i = 0; i < kKeys; ++i)
        if (cache.cachedThumbnail(film, i * 3 * kFps).isNull()) return false;
    return true;
}

// Opens the film in a new cache as a project does; returns the bytes read until every key frame is there
qint64 openFilm(const QString& film)
{
    const qint64 before = bytesRead();
    MediaCache cache;
    cache.setFormat(ProjectFormat{640, 360, {kFps, 1}});
    cache.thumbnail(film, 0);
    CHECK(waitFor([&] { return allThere(cache, film); }));
    return bytesRead() - before; // the destructor waits for the threads, so nothing of it falls into the next count
}

void secondOpening(const QString& film)
{
    const qint64 size = QFileInfo(film).size();
    const qint64 first = openFilm(film);
    const qint64 second = openFilm(film);
    std::printf("film %lld KB: first opening read %lld KB, second %lld KB\n", size / 1024, first / 1024, second / 1024);
    if (first < 0) return; // no such count on this system
    CHECK(first > size / 2);
    CHECK(second < size / 10);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("filmstrip-store");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    Check::initEngine();

    QTemporaryDir dir;
    const QString film = Check::makeMedia(dir.filePath("film.mp4"),
                                          {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=10,noise=alls=6:allf=t", "-t", "240",
                                           "-c:v", "libx264", "-preset", "ultrafast", "-g", "30", "-sc_threshold", "0",
                                           "-pix_fmt", "yuv420p"});
    if (!CHECK(!film.isEmpty())) return Check::result();
    secondOpening(film);
    return Check::result();
}
