// SPDX-License-Identifier: AGPL-3.0-only
// The start of an export with many sources: each file is looked at once (Video::SourceFactsCache), the first pictures
// are encoded while the later files are still being opened, a cancel works at every moment of the start and leaves
// nothing behind, and a missing or broken file in the middle changes nothing for the others.

#include "check.h"

#include "engine/ExportWriter.h"
#include "engine/Exporter.h"
#include "engine/Parallel.h"
#include "engine/SmartRender.h"
#include "engine/picture/Renderer.h"
#include "engine/video/SourceFacts.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>

#include <atomic>
#include <thread>

namespace {

const ProjectFormat kFmt{320, 180, {25, 1}};
constexpr int kEach = 25; // frames per clip

// `count` clips one after the other, each of its own copy of a file: those of `other` cannot be copied (another codec)
Timeline timeline(const QString& dir, const QString& plain, const QString& other, int count)
{
    Timeline tl;
    tl.video.resize(1);
    for (int i = 0; i < count; ++i) {
        const QString file = dir + QStringLiteral("/src%1.mp4").arg(i, 2, 10, QChar('0'));
        QFile::copy(i % 3 == 2 ? other : plain, file);
        Clip c;
        c.id = i + 1;
        c.mediaPath = file;
        c.start = i * kEach;
        c.in = 5; // (not at a key frame: something to encode in front of each copied GOP)
        c.out = c.in + kEach - 1;
        tl.video[0].clips << c;
    }
    return tl;
}

ExportSettings settings(const QString& path)
{
    ExportSettings s;
    s.path = path;
    s.format = kFmt;
    s.preset = "ultrafast";
    s.audioCodec.clear();
    s.smartRender = true;
    s.threads = 2;
    return s;
}

struct Result {
    bool started = false, finished = false, ok = false;
    QString message;
};

Result run(const Timeline& tl, const ExportSettings& s, int cancelAfterMs = -1)
{
    Exporter ex;
    QEventLoop loop;
    Result r;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString& msg) {
        r.finished = true;
        r.ok = success;
        r.message = msg;
        loop.quit();
    });
    r.started = ex.start(tl, s, &r.message);
    if (!r.started) return r;
    if (cancelAfterMs >= 0) QTimer::singleShot(cancelAfterMs, &ex, [&] { ex.cancel(); });
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    if (!r.finished) loop.exec();
    return r;
}

int pictures(const QString& path)
{
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-count_frames", "-select_streams", "v:0", "-show_entries", "stream=nb_read_frames",
                        "-of", "csv=p=0", path});
    p.waitForFinished(60000);
    return p.readAllStandardOutput().trimmed().toInt();
}

void testFacts(const QString& plain, const QString& root)
{
    Video::SourceFactsCache cache;
    // Many threads want the same file at once: opened once
    std::atomic<int> good{0};
    Parallel::forEach(8, 8, nullptr, [&](int) { good += cache.of(plain)->ok; });
    CHECK_EQ(good.load(), 8);
    CHECK_EQ(cache.opened(), 1);
    CHECK_EQ(cache.of(plain)->info.width, kFmt.width);
    // Broken and missing: an answer too, asked once
    const QString broken = root + "/facts-broken.mp4";
    QFile f(broken);
    CHECK(f.open(QIODevice::WriteOnly) && f.write(QByteArray(5000, 'x')) > 0);
    f.close();
    cache.prepare({broken, root + "/none.mp4", broken, plain}, 4);
    CHECK_EQ(cache.opened(), 3);
    CHECK(!cache.of(broken)->ok && !cache.of(broken)->error.isEmpty());
    CHECK(!cache.of(root + "/none.mp4")->ok);
    CHECK_EQ(cache.opened(), 3);
    // Written anew
    CHECK(QFile::remove(broken) && QFile::copy(plain, broken));
    cache.forget(broken);
    CHECK(cache.of(broken)->ok);
    // current(): looks again only at a file written anew
    const int before = cache.opened();
    CHECK(cache.current(broken)->ok);
    CHECK_EQ(cache.opened(), before);
    CHECK(QFile::remove(broken) && f.open(QIODevice::WriteOnly) && f.write("gone") > 0);
    f.close();
    CHECK(cache.of(broken)->ok);
    CHECK(!cache.current(broken)->ok);
    CHECK(QFile::remove(broken) && QFile::copy(plain, broken));
    CHECK(cache.current(broken)->ok); // did not open the last time
    // Canceled: nothing is begun
    Video::SourceFactsCache other;
    const std::atomic<bool> cancel{true};
    other.prepare({plain, broken}, 2, &cancel);
    CHECK_EQ(other.opened(), 0);
}

// None of the files can be copied: the writer encodes from the first one on instead of looking at all of them before
void testEncodesWhileOpening(const QString& other, const QString& root)
{
    const QString dir = root + "/early";
    QDir().mkpath(dir);
    constexpr int kFiles = 40;
    const Timeline tl = timeline(dir, other, other, kFiles);
    Picture::Options po;
    po.format = kFmt;
    po.decoderThreads = 1;
    ExportWriter::Own own;
    own.renderer = std::make_shared<Picture::Renderer>(tl, po);
    own.size = QSize(kFmt.width, kFmt.height);
    own.rate = own.timelineRate = kFmt.rate;
    own.facts = std::make_shared<Video::SourceFactsCache>();
    ExportWriter::Settings s;
    s.path = dir + "/out.mp4";
    s.videoCodec = "libx264";
    s.pixFmt = "yuv420p";
    s.videoOptions = {{"preset", "ultrafast"}};
    s.length = kFiles * kEach;
    s.copy = SmartRender::spans(tl, 0, s.length, false);
    CHECK_EQ(int(s.copy.size()), kFiles);
    ExportWriter w(s, own);
    w.start();
    int openedAtFirst = -1;
    QElapsedTimer t;
    t.start();
    while (w.state() == ExportWriter::State::Running && t.elapsed() < 120000) {
        if (openedAtFirst < 0 && w.framesWritten() > 0) openedAtFirst = own.facts->opened();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    if (!CHECK(w.state() == ExportWriter::State::Done)) std::printf("       %s\n", qPrintable(w.error()));
    std::printf("       first picture encoded with %d of %d files opened\n", openedAtFirst, kFiles);
    CHECK(openedAtFirst > 0 && openedAtFirst < kFiles / 2);
    CHECK_EQ(own.facts->opened(), kFiles);
    CHECK_EQ(pictures(s.path), s.length);
}

// A file written anew between the look at it and its copy, now with another size: rendered, never copied as it is
void testReplacedMeanwhile(const QString& plain, const QString& root)
{
    const QString dir = root + "/replaced";
    QDir().mkpath(dir);
    const QString small = Check::makeMedia(dir + "/small.mp4", {"-f", "lavfi", "-i", "testsrc2=s=160x90:r=25:d=3", "-pix_fmt",
                                                                "yuv420p", "-g", "10", "-c:v", "libx264", "-bf", "0"});
    if (!CHECK(!small.isEmpty())) return;
    for (const bool replaced : {false, true}) {
        const Timeline tl = timeline(dir, plain, plain, 1);
        const QString file = tl.video[0].clips[0].mediaPath;
        Picture::Options po;
        po.format = kFmt;
        ExportWriter::Own own;
        own.renderer = std::make_shared<Picture::Renderer>(tl, po);
        own.size = QSize(kFmt.width, kFmt.height);
        own.rate = own.timelineRate = kFmt.rate;
        own.facts = std::make_shared<Video::SourceFactsCache>();
        CHECK(own.facts->of(file)->ok);
        if (replaced) CHECK(QFile::remove(file) && QFile::copy(small, file));
        ExportWriter::Settings s;
        s.path = dir + "/out.mp4";
        s.videoCodec = "libx264";
        s.pixFmt = "yuv420p";
        s.videoOptions = {{"preset", "ultrafast"}};
        s.length = kEach;
        s.copy = SmartRender::spans(tl, 0, s.length, false);
        ExportWriter w(s, own);
        w.start();
        QElapsedTimer t;
        t.start();
        while (w.state() == ExportWriter::State::Running && t.elapsed() < 60000)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!CHECK(w.state() == ExportWriter::State::Done)) std::printf("       %s\n", qPrintable(w.error()));
        CHECK_EQ(w.framesCopied() > 0, !replaced);
        QFile::remove(file);
    }
}

// A file written over in place while the writer has it open already (opened ahead, a long clip encodes before it).
// MPEG-TS: read by time, without an index that would give the new content away
void testOverwrittenWhileOpen(const QString& root)
{
    const QString dir = root + "/inplace";
    QDir().mkpath(dir);
    constexpr int kLong = 3000;
    const auto video = [&](const QString& name, const QString& size, int seconds, const QStringList& codec) {
        return Check::makeMedia(dir + '/' + name,
                                QStringList{"-f", "lavfi", "-i", QStringLiteral("testsrc2=s=%1:r=25:d=%2").arg(size).arg(seconds),
                                            "-pix_fmt", "yuv420p", "-g", "10", "-colorspace", "bt709", "-color_primaries",
                                            "bt709", "-color_trc", "bt709"} + codec);
    };
    const QStringList h264{"-c:v", "libx264", "-preset", "ultrafast", "-bf", "0"};
    const QString first = video("long.mp4", "320x180", kLong / 25 + 1, {"-c:v", "mpeg4", "-q:v", "4"});
    const QString file = video("clip.ts", "320x180", 20, h264), small = video("small.ts", "160x90", 20, h264);
    if (!CHECK(!first.isEmpty() && !file.isEmpty() && !small.isEmpty())) return;
    QFile in(small);
    if (!CHECK(in.open(QIODevice::ReadOnly))) return;
    const QByteArray fresh = in.readAll();
    Timeline tl;
    tl.video.resize(1);
    Clip a;
    a.id = 1;
    a.mediaPath = first;
    a.out = kLong - 1;
    Clip b;
    b.id = 2;
    b.mediaPath = file;
    b.start = kLong;
    b.in = 300; // far behind what the opening left in the read buffer
    b.out = b.in + 2 * kEach - 1;
    tl.video[0].clips = {a, b};
    for (const bool overwritten : {false, true}) {
        Picture::Options po;
        po.format = kFmt;
        ExportWriter::Own own;
        own.renderer = std::make_shared<Picture::Renderer>(tl, po);
        own.size = QSize(kFmt.width, kFmt.height);
        own.rate = own.timelineRate = kFmt.rate;
        own.facts = std::make_shared<Video::SourceFactsCache>();
        ExportWriter::Settings s;
        s.path = dir + "/out.mp4";
        s.videoCodec = "libx264";
        s.pixFmt = "yuv420p";
        s.videoOptions = {{"preset", "ultrafast"}};
        s.length = kLong + 2 * kEach;
        s.copy = SmartRender::spans(tl, 0, s.length, false);
        CHECK_EQ(int(s.copy.size()), 2);
        ExportWriter w(s, own);
        w.start();
        QElapsedTimer t;
        t.start();
        while (own.facts->opened() < 2 && t.elapsed() < 20000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(150)); // the look is over, the file open for its copy
        if (overwritten) {
            CHECK(w.framesWritten() < kLong); // else the test came too late
            QFile out(file);
            CHECK(out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(fresh) == fresh.size());
        }
        while (w.state() == ExportWriter::State::Running && t.elapsed() < 120000)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!CHECK(w.state() == ExportWriter::State::Done)) std::printf("       %s\n", qPrintable(w.error()));
        CHECK_EQ(w.framesCopied() > 0, !overwritten);
    }
}

void testCancelAnywhere(const Timeline& tl, const QString& root)
{
    const QString dir = root + "/cancel";
    QDir().mkpath(dir);
    int canceled = 0;
    for (const int ms : {0, 1, 3, 6, 10, 15, 25, 40, 60, 90, 130, 200, 300}) {
        const Result r = run(tl, settings(dir + "/out.mp4"), ms);
        if (!CHECK(r.started && r.finished)) std::printf("       canceled after %d ms\n", ms);
        if (r.ok) QFile::remove(dir + "/out.mp4"); // done before the cancel
        else ++canceled;
        const QStringList left = QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
        if (!CHECK(left.isEmpty())) std::printf("       after %d ms: %s\n", ms, qPrintable(left.join(' ')));
    }
    CHECK(canceled >= 5);
}

void testBrokenInTheMiddle(Timeline tl, const QString& root)
{
    const QString broken = root + "/broken.mp4", cut = root + "/cut.mp4";
    QFile f(broken);
    CHECK(f.open(QIODevice::WriteOnly) && f.write(QByteArray(20000, 'x')) > 0);
    f.close();
    QFile whole(tl.video[0].clips[4].mediaPath), part(cut);
    CHECK(whole.open(QIODevice::ReadOnly) && part.open(QIODevice::WriteOnly) && part.write(whole.read(whole.size() / 3)) > 0);
    part.close();
    tl.video[0].clips[4].mediaPath = broken;
    tl.video[0].clips[5].mediaPath = cut;
    tl.video[0].clips[6].mediaPath = root + "/missing.mp4";
    const int length = int(tl.video[0].clips.size()) * kEach;
    for (const bool smart : {true, false}) {
        ExportSettings s = settings(root + (smart ? "/broken-smart.mp4" : "/broken-plain.mp4"));
        s.smartRender = smart;
        const Result r = run(tl, s);
        std::printf("       %s: %s %s\n", smart ? "smart" : "plain", r.ok ? "written" : "failed", qPrintable(r.message));
        CHECK(r.ok); // (a lost source is shown as such in the picture, the export goes on)
        CHECK_EQ(pictures(s.path), length);
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("test_export_start");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg not found");
    QTemporaryDir tmp;
    const QString root = tmp.path();
    const QStringList source{"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=3", "-pix_fmt", "yuv420p", "-g", "10",
                             "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709"};
    const QString plain = Check::makeMedia(root + "/plain.mp4", source + QStringList{"-c:v", "libx264", "-bf", "0"});
    const QString other = Check::makeMedia(root + "/other.mp4", source + QStringList{"-c:v", "mpeg4", "-q:v", "4"});
    if (!CHECK(!plain.isEmpty() && !other.isEmpty())) return Check::result();
    testFacts(plain, root);
    testEncodesWhileOpening(other, root);
    testReplacedMeanwhile(plain, root);
    testOverwrittenWhileOpen(root);
    QDir().mkpath(root + "/mixed");
    const Timeline mixed = timeline(root + "/mixed", plain, other, 12);
    testCancelAnywhere(mixed, root);
    testBrokenInTheMiddle(mixed, root);
    return Check::result();
}
