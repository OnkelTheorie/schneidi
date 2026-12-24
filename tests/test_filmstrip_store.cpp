// SPDX-License-Identifier: AGPL-3.0-only
// Filmstrips kept on disk (engine/FilmstripStore): a project opened again shows its key frames without reading the
// film again (bytes really read are counted), a changed film is read anew, a damaged or cut off strip file and an
// interrupted pass count as nothing stored, the folder stays under its size limit (oldest first). On a network drive
// only spread key frames are read; a film still being copied in is read again with growing pauses.
#include "check.h"

#include "engine/FileStamp.h"
#include "engine/FilmstripStore.h"
#include "engine/MediaCache.h"
#include "engine/NetworkDrive.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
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

const FrameRate kRate{kFps, 1};
const QSize kBox(160, 90); // the tile size of a 16:9 project

QImage plain(int i)
{
    QImage img(kBox, QImage::Format_RGB32);
    img.fill(QColor::fromHsv(i * 37 % 360, 200, 220));
    return img;
}

bool similar(const QImage& a, const QImage& b)
{
    if (a.isNull() || a.size() != b.size()) return false;
    const QColor x = a.pixelColor(80, 45), y = b.pixelColor(80, 45);
    return std::abs(x.red() - y.red()) + std::abs(x.green() - y.green()) + std::abs(x.blue() - y.blue()) < 24;
}

QString writeStrip(const QString& name, int pictures, qint64 maxBytes = FilmstripStore::kMaxBytes)
{
    const QString file = FilmstripStore::folder() + "/" + name + ".strip";
    FilmstripStore::Writer w(file);
    for (int i = 0; i < pictures; ++i) w.add(i * 50, i * 2.0, plain(i));
    CHECK(w.commit(maxBytes));
    return file;
}

QByteArray contents(const QString& file)
{
    QFile f(file);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void put(const QString& file, const QByteArray& data)
{
    QFile f(file);
    CHECK(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
}

void age(const QString& file, int days)
{
    QFile f(file);
    CHECK(f.open(QIODevice::ReadWrite)
          && f.setFileTime(QDateTime::currentDateTime().addDays(-days), QFileDevice::FileModificationTime));
}

void storeAlone()
{
    using FilmstripStore::Strip;
    const QString file = writeStrip("alone", 20);
    const auto strip = Strip::load(file);
    if (!CHECK(strip != nullptr)) return;
    CHECK_EQ(strip->frames().size(), 20);
    CHECK(strip->has(950) && !strip->has(951) && !strip->has(1000));
    for (int i : {0, 7, 19}) CHECK(similar(strip->picture(i * 50), plain(i)));
    CHECK(strip->picture(51).isNull());

    // Cut off anywhere, a byte wrong in the head, the index or the end mark, something else altogether: nothing stored
    const QByteArray good = contents(file);
    for (qsizetype keep : {qsizetype(0), qsizetype(5), qsizetype(30), good.size() / 2, good.size() - 1}) {
        put(file, good.left(keep));
        CHECK(Strip::load(file) == nullptr);
    }
    for (qsizetype at : {qsizetype(1), qsizetype(6), good.size() - 60, good.size() - 12, good.size() - 1}) {
        QByteArray bad = good;
        bad[at] = char(bad[at] ^ 0x41);
        put(file, bad);
        CHECK(Strip::load(file) == nullptr);
    }
    // A byte wrong in a picture: that picture is none, and the strip says so
    QByteArray bad = good;
    bad[100] = char(bad[100] ^ 0x41);
    put(file, bad);
    const auto damaged = Strip::load(file);
    if (CHECK(damaged != nullptr)) {
        CHECK(damaged->picture(0).isNull());
        CHECK(!damaged->pictures(1, [](int, const QImage&) { return true; }));
    }

    // Without commit nothing is left, not even a temporary file
    {
        FilmstripStore::Writer w(FilmstripStore::folder() + "/stopped.strip");
        w.add(0, 0, plain(0));
    }
    CHECK(QDir(FilmstripStore::folder()).entryList({"stopped*"}, QDir::Files).isEmpty());

    // Every frame a key frame (intra-only): about two a second are kept; one that comes again is left out
    {
        const QString intra = FilmstripStore::folder() + "/intra.strip";
        FilmstripStore::Writer w(intra);
        for (int f = 0; f < 250; ++f) w.add(f, f / 25.0, plain(f));
        w.add(100, 4.0, plain(0));
        CHECK(w.commit());
        const auto s = Strip::load(intra);
        CHECK(s && s->frames().size() >= 18 && s->frames().size() <= 24);
    }
}

void sizeLimit()
{
    QDir(FilmstripStore::folder()).removeRecursively();
    const QString a = writeStrip("a", 30), b = writeStrip("b", 30), c = writeStrip("c", 30);
    const qint64 one = QFileInfo(a).size();
    age(a, 2);
    age(b, 5);
    age(c, 3);
    const QString left = FilmstripStore::folder() + "/x.strip.AbCdEf", young = FilmstripStore::folder() + "/y.strip.AbCdEf";
    put(left, "left by a crash");
    age(left, 2);
    put(young, "being written by another schneidi");
    CHECK(FilmstripStore::Strip::load(b) != nullptr); // used today: no longer the oldest
    const QString d = writeStrip("d", 30, one * 3 + one / 2);
    CHECK(QFile::exists(a) && QFile::exists(b) && QFile::exists(d));
    CHECK(!QFile::exists(c)); // the one not used for longest
    CHECK(!QFile::exists(left) && QFile::exists(young));
    const QString e = writeStrip("e", 30, 10); // larger than the limit by itself: the newest one stays
    CHECK(QFile::exists(e) && !QFile::exists(d) && !QFile::exists(a));
}

void inTheCache(const QString& film)
{
    const QString file = FilmstripStore::file(film, kRate, kBox);
    CHECK(QFile::exists(file)); // from the openings before
    CHECK(file != FilmstripStore::file(film, {30, 1}, kBox) && file != FilmstripStore::file(film, kRate, {90, 160}));

    // A picture the memory cache does not hold comes from the disk: no exact frame, the film stays unread
    {
        MediaCache cache;
        cache.setFormat(ProjectFormat{640, 360, kRate});
        cache.thumbnail(film, 0);
        CHECK(waitFor([&] { return allThere(cache, film); }));
        waitFor([&] { return false; }, 50); // the index is in place right after the last picture
        cache.forgetPicturesForTest();
        const qint64 before = bytesRead();
        CHECK(cache.thumbnail(film, 100 * kFps, 4 * kFps).isNull());
        CHECK(waitFor([&] { return !cache.cachedThumbnail(film, 99 * kFps).isNull(); }));
        CHECK_EQ(cache.exactRequestsForTest(), 0);
        if (before >= 0) CHECK(bytesRead() - before < 200 * 1024);
        // The key frame is too far away for this zoom: the exact frame, as ever
        cache.thumbnail(film, 100 * kFps, 1);
        CHECK_EQ(cache.exactRequestsForTest(), 1);
    }

    // A damaged strip: the film is read again and the strip replaced
    const QByteArray good = contents(file);
    for (bool cutOff : {true, false}) {
        QByteArray bad = good.left(cutOff ? good.size() / 2 : good.size());
        if (!cutOff) bad[2000] = char(bad[2000] ^ 0x41); // inside a picture
        put(file, bad);
        openFilm(film);
        const auto again = FilmstripStore::Strip::load(file);
        CHECK(again && again->frames().size() == kKeys && again->pictures(1, [](int, const QImage&) { return true; }));
    }

    // Closed in the middle of the pass: nothing stored
    QFile::remove(file);
    {
        MediaCache cache;
        cache.setFormat(ProjectFormat{640, 360, kRate});
        cache.holdFinePassForTest(film, 10);
        cache.thumbnail(film, 0);
        CHECK(waitFor([&] { return !cache.cachedThumbnail(film, 27 * kFps).isNull(); }));
    }
    CHECK(QDir(FilmstripStore::folder()).entryList({QFileInfo(file).fileName() + "*"}, QDir::Files).isEmpty());

    // Paused for a clip asked for meanwhile, then gone on with: stored whole
    {
        const QString clip = film + ".clip.mp4";
        QFile::remove(clip);
        CHECK(QFile::copy(film, clip));
        MediaCache cache;
        cache.setFormat(ProjectFormat{640, 360, kRate});
        cache.holdFinePassForTest(film, 10);
        cache.thumbnail(film, 0);
        CHECK(waitFor([&] { return !cache.cachedThumbnail(film, 27 * kFps).isNull(); }));
        cache.thumbnail(clip, 0);
        CHECK(waitFor([&] { return !cache.cachedThumbnail(clip, 0).isNull(); }));
        cache.holdFinePassForTest({}, 0);
        CHECK(waitFor([&] { return QFile::exists(file); }));
        QFile::remove(clip);
    }
    const auto whole = FilmstripStore::Strip::load(file);
    CHECK(whole && whole->frames().size() == kKeys && whole->frames().last() == (kKeys - 1) * 3 * kFps);

    // Written to during the pass: what was read belongs to no film there is, nothing stored under either
    QFile::remove(file);
    {
        MediaCache cache;
        cache.setFormat(ProjectFormat{640, 360, kRate});
        cache.holdFinePassForTest(film, 10);
        cache.thumbnail(film, 0);
        CHECK(waitFor([&] { return !cache.cachedThumbnail(film, 27 * kFps).isNull(); }));
        QFile f(film);
        CHECK(f.open(QIODevice::Append) && f.write(QByteArray(1000, 0)) == 1000);
        f.close();
        cache.holdFinePassForTest({}, 0);
        CHECK(waitFor([&] { return allThere(cache, film); }));
    }
    CHECK(!QFile::exists(file));
    CHECK(FilmstripStore::file(film, kRate, kBox) != file && !QFile::exists(FilmstripStore::file(film, kRate, kBox)));
}

// A film on a network drive: key frames spread over it, never the whole film; the next opening reads nothing of it
void onNetworkDrive(const QString& film)
{
    const qint64 size = QFileInfo(film).size();
    QDir(FilmstripStore::folder()).removeRecursively();
    NetworkDrive::pretendForTest(QFileInfo(film).absolutePath());
    const auto open = [&](int& pictures) {
        const qint64 before = bytesRead();
        {
            MediaCache cache;
            cache.setFormat(ProjectFormat{640, 360, kRate});
            cache.thumbnail(film, 0);
            // Asked again at the far end until the pass is through: then an exact frame is asked for there
            CHECK(waitFor([&] {
                cache.thumbnail(film, 200 * kFps + 7, 1);
                return cache.exactRequestsForTest() > 0;
            }));
            pictures = 0;
            for (int i = 0; i < kKeys; ++i) pictures += !cache.cachedThumbnail(film, i * 3 * kFps).isNull();
        }
        return bytesRead() - before;
    };
    int first = 0, again = 0;
    const qint64 bytes = open(first), bytesAgain = open(again);
    std::printf("network drive: %d and %d pictures, %lld KB and %lld KB read\n", first, again, bytes / 1024, bytesAgain / 1024);
    CHECK(first >= 30 && first < 40);
    CHECK_EQ(again, first);
    if (bytes >= 0) CHECK(bytes < size / 2 && bytesAgain < size / 10);
    CHECK(QFile::exists(FilmstripStore::file(film, kRate, kBox, true)));
    CHECK(!QFile::exists(FilmstripStore::file(film, kRate, kBox))); // the whole strip is another file

    // The same film on the own disk: its whole pass as ever, the coarse strip does not stand in for it
    NetworkDrive::pretendForTest({});
    openFilm(film);
    CHECK(QFile::exists(FilmstripStore::file(film, kRate, kBox)));
}

void whichDrive()
{
    const QByteArray table = "22 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw\n"
                             "40 22 0:35 / /mnt/films rw shared:2 - cifs //nas/films rw\n"
                             "41 22 0:36 / /mnt/my\\040server rw - nfs4 nas:/x rw\n"
                             "42 40 8:1 / /mnt/films/usb rw - ext4 /dev/sda1 rw\n"
                             "43 22 0:50 / /home/u/remote rw - fuse.sshfs u@h:/ rw\n"
                             "44 22 8:17 / /mnt/win rw - fuseblk /dev/sdb1 rw\n"
                             "45 22 0:60 / /mnt/auto rw - autofs systemd-1 rw\n"
                             "46 45 0:61 / /mnt/auto rw - nfs nas:/a rw\n"
                             "a broken line\n";
    for (const char* p : {"/mnt/films/a.mkv", "/mnt/films", "/mnt/my server/a.mkv", "/home/u/remote/b/c.mp4", "/mnt/auto/x"})
        Check::report(NetworkDrive::byMountTable(table, p), "network drive", __FILE__, __LINE__, p);
    for (const char* p : {"/a.mkv", "/mnt/films2/a.mkv", "/mnt/films/usb/a.mkv", "/mnt/win/a.mkv", "/home/u/a.mkv"})
        Check::report(!NetworkDrive::byMountTable(table, p), "own disk", __FILE__, __LINE__, p);
    CHECK(!NetworkDrive::byMountTable({}, "/a"));
    for (const char* p : {"\\\\nas\\films\\a.mkv", "//nas/films/a.mkv", "\\\\?\\UNC\\nas\\films\\a.mkv"})
        Check::report(NetworkDrive::isUncPath(p), "UNC", __FILE__, __LINE__, p);
    for (const char* p : {"C:\\films\\a.mkv", "\\\\?\\C:\\a.mkv", "\\\\.\\pipe\\x", "/home/a", "///a", "//", ""})
        Check::report(!NetworkDrive::isUncPath(p), "no UNC", __FILE__, __LINE__, p);
    QTemporaryDir dir; // this machine's own folder
    CHECK(!NetworkDrive::holds(dir.filePath("a.mkv")));
}

// A film copied in for ten minutes, stalling for 4 s every 10 s (a slow server): how often it counts as changed, and is
// therefore read again
void copiedIn()
{
    FileStamp::forget();
    const QString film = "/copied/film.mkv";
    qint64 size = 1000, at = 0;
    const auto look = [&] { return FileStamp::lookForTest(film, {size, size}, at); };
    look();
    int counted = 0;
    for (int s = 1; s <= 600; ++s) {
        at = s * 1000;
        if (s % 14 < 10) size += 1000;
        counted += look();
    }
    std::printf("copied in over 10 minutes: counted as changed %d times\n", counted);
    CHECK(counted >= 1 && counted <= 4);
    // Done copying: counted once more, within a minute at most
    const qint64 end = at;
    int after = 0;
    while (at < end + 70000) {
        at += 1000;
        after += look();
    }
    CHECK_EQ(after, 1);

    // Rendered anew under its name, smaller or later: after two seconds as ever
    const auto countsAfter = [&](qint64 newSize) {
        size = newSize;
        const qint64 from = at += 1000;
        look();
        while (at < from + 90000) {
            at += 500;
            if (look()) return at - from;
        }
        return qint64(-1);
    };
    CHECK_EQ(countsAfter(500), 2000);
    CHECK_EQ(countsAfter(400), 2000);
    at += 10 * 60000;
    CHECK_EQ(countsAfter(900), 2000);
    CHECK_EQ(countsAfter(1900), 4000); // grew right after: perhaps still being written
    FileStamp::forget();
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
    copiedIn();
    whichDrive();
    storeAlone();
    sizeLimit();
    secondOpening(film);
    onNetworkDrive(film);
    inTheCache(film);
    return Check::result();
}
