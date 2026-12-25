// SPDX-License-Identifier: AGPL-3.0-only
// Export with several threads: frames in parallel (except with stabilize border "keep"; the own Green Screen keyer runs
// in parallel too), same result as with one thread.
// Prints the render times (1 thread / all threads) so that the gain can be measured afterwards.

#include "render_check.h"

#include "core/EffectRegistry.h"
#include "core/SystemMemory.h"
#include "engine/Exporter.h"
#include "engine/ClipFormat.h"
#include "engine/video/Reader.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <clocale>
#include <cstring>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
}
#include "process_cpu.h"

namespace {

QString g_media;
ProjectFormat kFmt{1920, 1080, {25, 1}};
constexpr int kFrames = 100;

Clip effectClip(bool chromakey)
{
    Clip c;
    c.id = 1;
    c.mediaPath = g_media;
    c.in = 0;
    c.out = kFrames - 1;
    EffectRegistry::add(c, "color");
    EffectRegistry::instance(c, "color")->params["saturation"] = 40.0;
    EffectRegistry::add(c, "blur");
    if (chromakey) EffectRegistry::add(c, "chromakey");
    return c;
}

Timeline one(const Clip& c)
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    return tl;
}

void testParallelFrames()
{
    const Timeline plain = one(effectClip(false));
    CHECK_EQ(Exporter::parallelFrames(plain, 0), Exporter::availableThreads());
    CHECK_EQ(Exporter::parallelFrames(plain, 3), 3);
    CHECK_EQ(Exporter::parallelFrames(one(effectClip(true)), 3), 3); // own keyer: thread-safe
    // Stabilization with border "keep" needs the frames in order (the other borders do not)
    Clip st = effectClip(false);
    EffectRegistry::add(st, "stabilize");
    CHECK_EQ(Exporter::parallelFrames(one(st), 4), 4);
    EffectRegistry::instance(st, "stabilize")->params["border"] = QString("keep");
    CHECK_EQ(Exporter::parallelFrames(one(st), 4), 1);
}

// Automatic threads against the RAM available: unchanged on a normal machine, fewer on a small board
void testMemoryThreads()
{
    constexpr qint64 MB = 1024 * 1024;
    const QSize hd(1920, 1080), vertical(1080, 1920), uhd(3840, 2160);
    // Unknown memory: every processor
    CHECK_EQ(Exporter::automaticThreads(12, uhd, 0).threads, 12);
    CHECK(!Exporter::automaticThreads(12, uhd, 0).lowMemory);
    // Decoders: about 20 pictures of the file's size each (1.5 bytes per pixel)
    const qint64 hdSource = 1920LL * 1080 * 3 / 2 * 20, uhdSource = 3840LL * 2160 * 3 / 2 * 20;
    // A machine with 4 GB (about 2.5 GB free) or more: 1080p and 4K keep all threads
    for (qint64 free : {2500 * MB, 12000 * MB}) {
        for (QSize size : {hd, vertical})
            for (int cores : {4, 8, 12, 16}) {
                CHECK_EQ(Exporter::automaticThreads(cores, size, free, hdSource).threads, cores);
                CHECK(!Exporter::automaticThreads(cores, size, free, 2 * hdSource).lowMemory);
            }
        CHECK_EQ(Exporter::automaticThreads(4, uhd, free, uhdSource).threads, 4);
        CHECK_EQ(Exporter::automaticThreads(8, uhd, free).threads, 8);
    }
    CHECK_EQ(Exporter::automaticThreads(12, uhd, 12000 * MB, 2 * uhdSource).threads, 12);
    // Raspberry Pi Zero 2 W (415 MB, about 280 MB available) with a 1080x1920 short of one 1080p recording: 2 of 4;
    // a second decoder (picture-in-picture of another file) leaves room for one
    const Exporter::ThreadChoice pi = Exporter::automaticThreads(4, vertical, 280 * MB, hdSource);
    CHECK_EQ(pi.threads, 2);
    CHECK(pi.lowMemory);
    CHECK_EQ(Exporter::automaticThreads(4, vertical, 280 * MB, 2 * hdSource).threads, 1);
    // 720p there has room for more; nearly nothing free still renders with one
    CHECK(Exporter::automaticThreads(4, QSize(1280, 720), 280 * MB, 1280LL * 720 * 3 / 2 * 20).threads > 2);
    CHECK_EQ(Exporter::automaticThreads(4, vertical, 50 * MB).threads, 1);
    CHECK(Exporter::automaticThreads(4, vertical, 50 * MB).lowMemory);
    CHECK(!Exporter::automaticThreads(1, vertical, 50 * MB).lowMemory); // one processor: nothing was lowered

    // x264's lookahead against the RAM: 8K on a machine with 11 GB free (40 frames = 4 GB) short, 4K and 1080p
    // there not; a 4 GB machine (2.5 GB free) shortens it at 4K, not at 1080p
    CHECK(Exporter::shortLookahead(QSize(7680, 4320), 11000 * MB));
    CHECK(!Exporter::shortLookahead(uhd, 11000 * MB));
    CHECK(!Exporter::shortLookahead(hd, 11000 * MB));
    CHECK(Exporter::shortLookahead(uhd, 2500 * MB));
    CHECK(!Exporter::shortLookahead(hd, 2500 * MB));
    CHECK(!Exporter::shortLookahead(QSize(7680, 4320), 0)); // unknown: no limit
    // Shorter encoder lookahead then
    CHECK(Exporter::lowMemoryOptions("libx264").contains({QByteArray("rc-lookahead"), QByteArray("10")}));
    CHECK(Exporter::lowMemoryOptions("libx265").contains({QByteArray("x265-params"), QByteArray("rc-lookahead=10")}));
    CHECK(Exporter::lowMemoryOptions("libsvtav1").isEmpty());
    // x264's lookahead with 6 to 11 threads: two threads instead of the one all others wait for
    const QVector<QPair<QByteArray, QByteArray>> two{{QByteArray("x264-params"), QByteArray("lookahead-threads=2")}};
    CHECK(Exporter::lookaheadOptions("libx264", "medium", 6) == two);
    CHECK(Exporter::lookaheadOptions("libx264", "medium", 11) == two);
    CHECK(Exporter::lookaheadOptions("libx264", "medium", 5).isEmpty());
    CHECK(Exporter::lookaheadOptions("libx264", "medium", 12).isEmpty()); // x264 takes two itself
    CHECK(Exporter::lookaheadOptions("libx264", "veryfast", 10).isEmpty()); // ... or more
    CHECK(Exporter::lookaheadOptions("libx265", "medium", 10).isEmpty());

    // What the decoders hold at once
    const auto sizeOf = [](const QString& path) {
        return path == "uhd.mp4" ? QSize(3840, 2160) : path == "still.png" ? QSize() : QSize(1920, 1080);
    };
    auto clip = [](int id, const QString& file, int start, int in, int length) {
        Clip c;
        c.id = id;
        c.mediaPath = file;
        c.start = start;
        c.in = in;
        c.out = in + length - 1;
        return c;
    };
    Timeline tl;
    tl.video.resize(3);
    tl.video[0].clips << clip(1, "a.mp4", 0, 100, 50) << clip(2, "b.mp4", 50, 0, 50); // one after the other
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 0, 100, sizeOf), hdSource);
    // The same file at the same position on another track (a kill-feed layer): the same decoder
    tl.video[1].clips << clip(3, "a.mp4", 0, 100, 50);
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 0, 100, sizeOf), hdSource);
    // At another position (picture-in-picture 30 frames later): a decoder of its own
    tl.video[1].clips[0].in = 130;
    tl.video[1].clips[0].out = 179;
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 0, 100, sizeOf), 2 * hdSource);
    // A 4K file over both; stills, disabled clips, hidden tracks and what lies outside the range count nothing
    tl.video[2].clips << clip(4, "uhd.mp4", 40, 0, 20);
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 0, 100, sizeOf), 2 * hdSource + uhdSource);
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 60, 100, sizeOf), hdSource);
    tl.video[2].clips[0].enabled = false;
    tl.video[1].hidden = true;
    tl.video[2].clips << clip(5, "still.png", 0, 0, 100);
    CHECK_EQ(Exporter::decodedSourceBytes(tl, 0, 100, sizeOf), hdSource);

    // Software decoders keep about 3 pictures more per thread, hardware ones none: two 8K H.264 sources (software:
    // NVDEC takes no H.264 above 4096) in a dissolve, rendered to 1080p with 4.9 GB free on 10 processors. The
    // 20-picture term alone left all 10 threads, which peaked at 4.7-5 GB in a 5 GB cap; 6 threads measured 3.5 GB
    const QSize uhd8k(7680, 4320);
    const qint64 picture8k = 7680LL * 4320 * 3 / 2;
    // One recording cut in two with a 1 s dissolve at the cut (the file goes on across it): the right side gets a
    // decoder of its own over the dissolve
    Timeline dissolve;
    dissolve.video.resize(1);
    dissolve.video[0].clips << clip(1, "a8k.mp4", 0, 0, 150) << clip(2, "a8k.mp4", 150, 150, 150);
    dissolve.video[0].clips[0].transOut = 30;
    dissolve.video[0].clips[1].transIn = 30;
    const auto size8k = [&](const QString&) { return uhd8k; };
    const auto hardware = [](const QString&) { return QSize(); };
    CHECK_EQ(Exporter::sourceBytesPerThread(dissolve, 0, 300, size8k), 2 * 3 * picture8k);
    CHECK_EQ(Exporter::sourceBytesPerThread(dissolve, 0, 300, hardware), qint64(0));
    CHECK_EQ(Exporter::sourceBytesPerThread(dissolve, 0, 100, size8k), 3 * picture8k); // one decoder there
    // Without the dissolve a cut in one recording keeps one decoder
    Timeline cut = dissolve;
    cut.video[0].clips[0].transOut = cut.video[0].clips[1].transIn = 0;
    CHECK_EQ(Exporter::decodedSourceBytes(cut, 0, 300, size8k), 20 * picture8k);
    const qint64 fixed8k = Exporter::decodedSourceBytes(dissolve, 0, 300, size8k);
    CHECK_EQ(fixed8k, 2 * 20 * picture8k);
    const Exporter::ThreadChoice soft8k =
        Exporter::automaticThreads(10, hd, 4900 * MB, fixed8k, Exporter::sourceBytesPerThread(dissolve, 0, 300, size8k));
    CHECK(soft8k.threads >= 4 && soft8k.threads <= 6);
    CHECK(soft8k.lowMemory);
    // The same with hardware decoders (8K HEVC on NVDEC: measured 2.7 GB with 10 threads): all threads
    CHECK_EQ(Exporter::automaticThreads(10, hd, 4900 * MB, fixed8k, 0).threads, 10);
    // 1080p sources decoded in software on a normal machine: all threads; the Pi keeps its 2
    CHECK_EQ(Exporter::automaticThreads(10, hd, 11000 * MB, 2 * hdSource, 2 * 3 * 1920LL * 1080 * 3 / 2).threads, 10);
    CHECK_EQ(Exporter::automaticThreads(4, vertical, 280 * MB, hdSource, 3 * 1920LL * 1080 * 3 / 2).threads, 2);

    // What decodes on the graphics card: never H.264 above 4096, AV1, other codecs, small pictures, or with
    // hardware decoding off
    auto par = [](AVCodecID id, int w, int h, AVPixelFormat f) {
        AVCodecParameters* p = avcodec_parameters_alloc();
        p->codec_type = AVMEDIA_TYPE_VIDEO;
        p->codec_id = id;
        p->width = w;
        p->height = h;
        p->format = f;
        return std::unique_ptr<AVCodecParameters, void (*)(AVCodecParameters*)>(
            p, [](AVCodecParameters* x) { avcodec_parameters_free(&x); });
    };
    CHECK(!Video::likelyHardware(par(AV_CODEC_ID_H264, 7680, 4320, AV_PIX_FMT_YUV420P).get()));
    CHECK(!Video::likelyHardware(par(AV_CODEC_ID_AV1, 7680, 4320, AV_PIX_FMT_YUV420P).get()));
    CHECK(!Video::likelyHardware(par(AV_CODEC_ID_PRORES, 7680, 4320, AV_PIX_FMT_YUV422P10LE).get()));
    CHECK(!Video::likelyHardware(par(AV_CODEC_ID_HEVC, 640, 360, AV_PIX_FMT_YUV420P).get()));
    CHECK(!Video::likelyHardware(nullptr));
    qputenv("SCHNEIDI_HWDEC", "off");
    CHECK(!Video::likelyHardware(par(AV_CODEC_ID_HEVC, 7680, 4320, AV_PIX_FMT_YUV420P).get()));
    qunsetenv("SCHNEIDI_HWDEC");

    // /proc/meminfo as Linux writes it
    const SystemMemory::Info info = SystemMemory::parseMeminfo("MemTotal:         425364 kB\nMemFree:           87212 kB\n"
                                                               "MemAvailable:     286720 kB\nBuffers:            1234 kB\n");
    CHECK_EQ(info.total, qint64(425364) * 1024);
    CHECK_EQ(info.available, qint64(286720) * 1024);
    CHECK_EQ(SystemMemory::parseMeminfo("garbage\n").available, qint64(0));
    // The real machine: something known on the systems schneidi runs on
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
    CHECK(SystemMemory::read().total > 0);
    CHECK(SystemMemory::read().available > 0);
#endif
    // A simulated machine simulated: SCHNEIDI_TOTAL_MB lowers the RAM, a cgroup limit above it and what is available
    qputenv("SCHNEIDI_TOTAL_MB", "415");
    const SystemMemory::Info simulated = SystemMemory::read();
    CHECK_EQ(simulated.total, qint64(415) << 20);
    CHECK(simulated.limit == 0 || simulated.limit <= (qint64(415) << 20));
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
    CHECK(simulated.available > 0 && simulated.available <= (qint64(415) << 20));
#endif
    qputenv("SCHNEIDI_AVAILABLE_MB", "100"); // what is free on top
    CHECK_EQ(SystemMemory::read().available, qint64(100) << 20);
    qunsetenv("SCHNEIDI_AVAILABLE_MB");
    qunsetenv("SCHNEIDI_TOTAL_MB");
}

// A memory cap of the process's control group (container, systemd scope) counts, not only the machine's free RAM:
// an 8K render in a 5 GB scope on a machine with 11 GB free chose 9 threads and was killed by the cap
void testCgroupRoom(const QString& dir)
{
    constexpr qint64 MB = 1024 * 1024;
    auto put = [&](const QString& rel, const QByteArray& text) {
        QDir().mkpath(QFileInfo(dir + "/cg" + rel).path());
        QFile f(dir + "/cg" + rel);
        if (f.open(QIODevice::WriteOnly)) f.write(text);
    };
    const QString root = dir + "/cg";
    const QByteArray self = "0::/user.slice/app.slice/run-1.scope\n";
    // No limit files at all (no cgroup v2, or no memory controller): unknown
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), qint64(0));
    // "max" everywhere: no limit
    put("/user.slice/memory.max", "max\n");
    put("/user.slice/app.slice/run-1.scope/memory.max", "max\n");
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), qint64(0));
    // The scope: 5 GB cap, 1 GB used of which 200 MB is droppable file cache -> 4.2 GB room
    put("/user.slice/app.slice/run-1.scope/memory.max", QByteArray::number(5120 * MB) + "\n");
    put("/user.slice/app.slice/run-1.scope/memory.current", QByteArray::number(1024 * MB) + "\n");
    put("/user.slice/app.slice/run-1.scope/memory.stat", "anon 1\nfile 2\ninactive_file " + QByteArray::number(200 * MB) + "\n");
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), 4296 * MB);
    // A parent with less room wins (memory.high counts like a limit: above it the kernel throttles and reclaims)
    put("/user.slice/memory.high", QByteArray::number(3000 * MB) + "\n");
    put("/user.slice/memory.current", QByteArray::number(2000 * MB) + "\n");
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), 1000 * MB);
    // The smallest limit (MemoryRelease::underPressure: the whole a cgroup's room is measured against)
    qint64 limit = -1;
    SystemMemory::cgroupRoom(self, root, &limit);
    CHECK_EQ(limit, 3000 * MB);
    put("/user.slice/memory.high", "max\n");
    // A file just read or written sits on the active list: droppable too, as MemAvailable counts it (300 MB active +
    // 200 MB inactive of the 1 GB used -> 5120 - 524)
    const QString scope = "/user.slice/app.slice/run-1.scope";
    const auto stat = [&](qint64 active, qint64 inactive) {
        put(scope + "/memory.stat", "anon 1\nfile 2\nactive_file " + QByteArray::number(active) + "\ninactive_file "
                                        + QByteArray::number(inactive) + "\nfile_dirty 0\n");
    };
    stat(300 * MB, 200 * MB);
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), 4596 * MB);
    // memory.high lowered below memory.current (a tool that tightens a slice while it runs): what the cache does not
    // cover is the room's limit - 800 MB high, 1 GB used of which 500 MB cache -> 276 MB
    put(scope + "/memory.high", QByteArray::number(800 * MB) + "\n");
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), 276 * MB);
    // ... and above it without any cache: no room (1 byte, not 0 = "no limit"), the render takes one thread
    stat(0, 0);
    CHECK_EQ(SystemMemory::cgroupRoom(self, root), qint64(1));
    CHECK_EQ(Exporter::automaticThreads(10, QSize(1920, 1080), SystemMemory::cgroupRoom(self, root)).threads, 1);
    put(scope + "/memory.high", "max\n");
    stat(0, 200 * MB);
    // cgroup v1 without its files, or garbage: unknown, never a path outside the mount
    CHECK_EQ(SystemMemory::cgroupRoom("12:memory:/user.slice\n", root), qint64(0));
    CHECK_EQ(SystemMemory::cgroupRoom("12:memory:/../../etc\n", root), qint64(0));
    CHECK_EQ(SystemMemory::cgroupRoom("0::/../../etc\n", root), qint64(0));
    CHECK_EQ(SystemMemory::cgroupRoom("", root), qint64(0));
    // cgroup v1 (older distributions, Docker on them): the memory controller's own tree at <root>/memory, its
    // "unlimited" a huge number; usage and the total_* cache count the children too
    {
        const QString v1 = dir + "/cg1";
        auto put1 = [&](const QString& rel, const QByteArray& text) {
            QDir().mkpath(QFileInfo(v1 + "/memory" + rel).path());
            QFile f(v1 + "/memory" + rel);
            if (f.open(QIODevice::WriteOnly)) f.write(text);
        };
        const QByteArray self1 = "12:pids:/docker/abc\n7:cpu,memory:/docker/abc\n1:name=systemd:/docker/abc\n";
        put1("/memory.limit_in_bytes", "9223372036854771712\n"); // the root: unlimited
        put1("/docker/abc/memory.limit_in_bytes", "9223372036854771712\n");
        CHECK_EQ(SystemMemory::cgroupRoom(self1, v1), qint64(0));
        // 2 GB cap, 1.5 GB used of which 300+200 MB file cache (the hierarchical total_* lines, not the group's own)
        put1("/docker/abc/memory.limit_in_bytes", QByteArray::number(2048 * MB) + "\n");
        put1("/docker/abc/memory.usage_in_bytes", QByteArray::number(1536 * MB) + "\n");
        put1("/docker/abc/memory.stat", "cache 1\nactive_file " + QByteArray::number(10 * MB) + "\ninactive_file "
                                            + QByteArray::number(10 * MB) + "\ntotal_active_file "
                                            + QByteArray::number(300 * MB) + "\ntotal_inactive_file "
                                            + QByteArray::number(200 * MB) + "\n");
        qint64 limit1 = -1;
        CHECK_EQ(SystemMemory::cgroupRoom(self1, v1, &limit1), 1012 * MB);
        CHECK_EQ(limit1, 2048 * MB);
        // An older kernel without the total_* lines: the group's own
        put1("/docker/abc/memory.stat", "active_file " + QByteArray::number(100 * MB) + "\n");
        CHECK_EQ(SystemMemory::cgroupRoom(self1, v1), 612 * MB);
        // Inside the container the mount's root is the container's group (its path from /proc/self/cgroup is not
        // there): the walk up reaches the root's limit
        put1("/memory.limit_in_bytes", QByteArray::number(1024 * MB) + "\n");
        put1("/memory.usage_in_bytes", QByteArray::number(24 * MB) + "\n");
        CHECK_EQ(SystemMemory::cgroupRoom("5:memory:/docker/other\n", v1), 1000 * MB);
        // Hybrid: a v2 line (no memory files in that tree) next to the v1 memory controller
        CHECK_EQ(SystemMemory::cgroupRoom("0::/user.slice\n5:memory:/docker/other\n", v1), 1000 * MB);
    }
    // The 8K case of the 5 GB scope with 4.2 GB room: a handful of threads instead of all
    put("/user.slice/memory.high", "max\n");
    const Exporter::ThreadChoice uhd8k =
        Exporter::automaticThreads(10, QSize(7680, 4320), SystemMemory::cgroupRoom(self, root));
    CHECK(uhd8k.lowMemory);
    CHECK(uhd8k.threads <= 4);
}

// A render that leaves the threads to schneidi says when the memory lowered them; a number asked for stays
void testMemoryRender(const QString& dir)
{
    Timeline tl = one(effectClip(false));
    tl.video[0].clips[0].out = 9;
    auto run = [&](int threads, int* used, bool* low) {
        Exporter ex;
        ExportSettings s;
        s.path = dir + "/mem.mp4";
        s.format = kFmt;
        s.preset = "medium"; // looks 40 frames ahead
        s.threads = threads;
        QEventLoop loop;
        QObject::connect(&ex, &Exporter::finished, &loop, [&](bool, const QString&) { loop.quit(); });
        QString error;
        if (!CHECK(ex.start(tl, s, &error))) return;
        QTimer::singleShot(120000, &loop, &QEventLoop::quit);
        loop.exec();
        *used = ex.threads();
        *low = ex.threadsLowMemory();
    };
    // x264 writes its settings into the stream (SEI): the lookahead it used
    auto lookahead = [&](const QByteArray& key = "rc_lookahead=") {
        QFile f(dir + "/mem.mp4");
        if (!f.open(QIODevice::ReadOnly)) return QByteArray("no file");
        const QByteArray data = f.readAll();
        const qsizetype at = data.indexOf(key);
        return at < 0 ? QByteArray("none") : data.mid(at + key.size(), data.indexOf(' ', at + key.size()) - at - key.size());
    };
    // 240 MB, 1080p from a 1080p file: room for 2 threads (one decoder, the reserve)
    qputenv("SCHNEIDI_AVAILABLE_MB", "240");
    int used = 0;
    bool low = false;
    run(0, &used, &low);
    CHECK_EQ(used, std::min(2, Exporter::availableThreads()));
    CHECK_EQ(low, Exporter::availableThreads() > 2);
    const bool x264 = lookahead() != "none"; // the GPL-free build writes OpenH264
    if (low && x264) {
        CHECK_EQ(lookahead(), QByteArray("10"));
    }
    qputenv("SCHNEIDI_AVAILABLE_MB", "100");
    run(0, &used, &low);
    CHECK_EQ(used, 1);
    CHECK_EQ(low, Exporter::availableThreads() > 1);
    run(3, &used, &low);
    CHECK_EQ(used, 3);
    CHECK(!low);
    // Threads asked for stay, but the lookahead alone (40 frames of 1080p, ~250 MB) does not fit into 100 MB: short
    // (8K: a render with --threads 2 was killed in a 5 GB cap by x264's lookahead)
    if (x264) CHECK_EQ(lookahead(), QByteArray("10"));
    qputenv("SCHNEIDI_AVAILABLE_MB", "4000");
    run(3, &used, &low);
    if (x264) CHECK_EQ(lookahead(), QByteArray("40")); // room enough: the preset's own
    // 6 to 11 threads: two of them look ahead (the software export took 10.7 s instead of 6.2 s with one)
    if (Exporter::availableThreads() >= 6) {
        run(6, &used, &low);
        CHECK_EQ(used, 6);
        if (x264) CHECK_EQ(lookahead(" lookahead_threads="), QByteArray("2"));
    }
    // Automatic threads lowered by one (4K with 4 GB free on 12 processors gets 11): the preset's lookahead stays, a
    // shorter one would change the quality for a small saving; only a large cut (the Pi's 2 of 4 above) shortens it
    const int n = Exporter::availableThreads();
    if (n >= 4) {
        qputenv("SCHNEIDI_HWDEC", "off"); // the source decodes in software: 3 pictures per thread, as computed here
        const auto size = [](const QString&) { return QSize(1920, 1080); };
        const qint64 sources = Exporter::decodedSourceBytes(tl, 0, 10, size);
        const qint64 perThread = Exporter::sourceBytesPerThread(tl, 0, 10, size);
        int mb = 100;
        while (mb < 20000 && Exporter::automaticThreads(n, kFmt.size(), qint64(mb) << 20, sources, perThread).threads < n - 1)
            ++mb;
        // Few processors (CI: 4): one thread less already fits into so little that the lookahead alone would not
        // (shortLookahead, rightly short then) - more room while it still gives n - 1
        while (Exporter::shortLookahead(kFmt.size(), qint64(mb) << 20)
               && Exporter::automaticThreads(n, kFmt.size(), qint64(mb + 1) << 20, sources, perThread).threads == n - 1)
            ++mb;
        const bool lookaheadFits = !Exporter::shortLookahead(kFmt.size(), qint64(mb) << 20);
        CHECK(!Exporter::lowMemoryLookahead(n, Exporter::automaticThreads(n, kFmt.size(), qint64(mb) << 20, sources, perThread)));
        qputenv("SCHNEIDI_AVAILABLE_MB", QByteArray::number(mb));
        run(0, &used, &low);
        CHECK_EQ(used, n - 1);
        CHECK(low);
        if (x264 && lookaheadFits) CHECK_EQ(lookahead(), QByteArray("40"));
        // The same picture in MPEG-TS (no picture size before the stream analysis): its decoder counts the same
        CHECK(Exporter::automaticThreads(n, kFmt.size(), qint64(mb) << 20).threads > n - 1); // it does count here
        const QString ts = dir + "/src.ts";
        QFile::remove(ts);
        QProcess::execute("ffmpeg", {"-v", "error", "-y", "-i", g_media, "-c", "copy", "-f", "mpegts", ts});
        if (CHECK(QFileInfo::exists(ts))) {
            const QString mp4 = tl.video[0].clips[0].mediaPath;
            tl.video[0].clips[0].mediaPath = ts;
            run(0, &used, &low);
            CHECK_EQ(used, n - 1);
            tl.video[0].clips[0].mediaPath = mp4;
        }
        qunsetenv("SCHNEIDI_HWDEC");
    }
    CHECK(Exporter::lowMemoryLookahead(4, {2, true}));   // the Pi: 2 of 4
    CHECK(Exporter::lowMemoryLookahead(16, {7, true}));  // less than half
    CHECK(!Exporter::lowMemoryLookahead(12, {11, true})); // one less
    CHECK(!Exporter::lowMemoryLookahead(16, {8, true}));
    CHECK(!Exporter::lowMemoryLookahead(4, {2, false})); // not lowered for the RAM
    qunsetenv("SCHNEIDI_AVAILABLE_MB");
    run(0, &used, &low); // this machine, as it is
    CHECK_EQ(used, Exporter::availableThreads());
    CHECK(!low);
}

double g_cpuLoad = 0; // last render(): CPU time / run time = average number of processors busy

// Renders and returns the duration in ms (-1 = failed)
qint64 render(const Timeline& tl, const QString& path, int threads)
{
    Exporter ex;
    ExportSettings s;
    s.path = path;
    s.format = kFmt;
    s.crf = qEnvironmentVariableIsSet("SCHNEIDI_BENCH_CLIP") ? 20 : 23; // measurement: like the Deliver page (quality High, medium)
    s.preset = qEnvironmentVariableIsSet("SCHNEIDI_BENCH_CLIP") ? "medium" : "veryfast";
    s.threads = threads;
    QEventLoop loop;
    bool ok = false;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString&) {
        ok = success;
        loop.quit();
    });
    QElapsedTimer t;
    t.start();
    const double cpu0 = Check::cpuSeconds();
    QString error;
    if (!CHECK(ex.start(tl, s, &error))) return -1;
    QTimer::singleShot(900000, &loop, &QEventLoop::quit);
    loop.exec();
    g_cpuLoad = (Check::cpuSeconds() - cpu0) * 1000.0 / std::max<qint64>(1, t.elapsed());
    return CHECK(ok) ? t.elapsed() : -1;
}

QImage grab(const QString& path, int pos)
{
    return Check::mediaFrame(path, kFmt, pos);
}

// mean deviation per channel (0..255), sample
double diff(const QImage& a, const QImage& b)
{
    if (a.size() != b.size() || a.isNull()) return 255;
    double sum = 0;
    int n = 0;
    for (int y = 0; y < a.height(); y += 7)
        for (int x = 0; x < a.width(); x += 7) {
            const QRgb p = a.pixel(x, y), q = b.pixel(x, y);
            sum += std::abs(qRed(p) - qRed(q)) + std::abs(qGreen(p) - qGreen(q)) + std::abs(qBlue(p) - qBlue(q));
            n += 3;
        }
    return sum / n;
}

void testRender(const QString& dir)
{
    const Timeline tl = one(effectClip(false));
    const QString single = dir + "/one.mp4", all = dir + "/all.mp4";
    const qint64 t1 = render(tl, single, 1);
    const qint64 tn = render(tl, all, 0);
    std::printf("Export 1080p, %d Bilder, Farbkorrektur + Unschärfe: 1 Thread %lld ms, alle (%d) %lld ms\n", kFrames,
                t1, Exporter::availableThreads(), tn);
    // same images in the same order (parallel must not swap anything)
    for (int pos : {0, 37, kFrames - 1}) {
        const double d = diff(grab(single, pos), grab(all, pos));
        if (!CHECK(d < 2.0)) std::printf("       Bild %d: Abweichung %.2f\n", pos, d);
    }
    CHECK_EQ(Check::mediaLength(all, kFmt), kFrames);

    // Green Screen: frames in parallel, the same pictures as with one thread
    Timeline key = one(effectClip(true));
    key.video[0].clips[0].out = 24;
    const qint64 tk1 = render(key, dir + "/key1.mp4", 1);
    const qint64 tk = render(key, dir + "/key.mp4", 0);
    std::printf("Export mit Green Screen (25 Bilder): 1 Thread %lld ms, alle %lld ms\n", tk1, tk);
    for (int pos : {0, 12, 24}) CHECK(diff(grab(dir + "/key1.mp4", pos), grab(dir + "/key.mp4", pos)) < 2.0);
}

// Measurement with a real file (not part of the normal test run):
//   SCHNEIDI_BENCH_CLIP=<file> [SCHNEIDI_BENCH_CORES=1,0] [SCHNEIDI_BENCH_FPS=60] test_export_threads
// Clip entirely on V1 + A1 (cut without effects) and once more with color correction
int bench(const QString& clip)
{
    kFmt = ProjectFormat{1920, 1080, {qEnvironmentVariableIntValue("SCHNEIDI_BENCH_FPS") > 0
                                          ? qEnvironmentVariableIntValue("SCHNEIDI_BENCH_FPS") : 60, 1}};
    const int length = Check::mediaLength(clip, kFmt);
    if (!CHECK(length > 0)) return Check::result();
    Clip c;
    c.id = 1;
    c.mediaPath = clip;
    c.out = length - 1;
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(1);
    tl.video[0].clips << c;
    c.id = 2;
    tl.audio[0].clips << c;
    Timeline graded = tl;
    EffectRegistry::add(graded.video[0].clips[0], "color");
    EffectRegistry::instance(graded.video[0].clips[0], "color")->params["saturation"] = 40.0;
    QTemporaryDir tmp;
    const QStringList threadList = qEnvironmentVariable("SCHNEIDI_BENCH_THREADS", qEnvironmentVariable("SCHNEIDI_BENCH_CORES", "1,0")).split(',');
    for (const auto& [name, t] : {std::pair<const char*, const Timeline*>{"Schnitt", &tl}, {"Farbkorrektur", &graded}})
        for (const QString& n : threadList) {
            const qint64 ms = render(*t, tmp.filePath("bench.mp4"), n.toInt());
            std::printf("%s, %d Bilder, Threads %s: %lld ms (%.1f Bilder/s), im Mittel %.1f Prozessoren belegt\n", name, c.out + 1,
                        n == "0" ? qPrintable(QString("alle (%1)").arg(Exporter::availableThreads())) : qPrintable(n), ms,
                        ms > 0 ? (c.out + 1) * 1000.0 / ms : 0.0, g_cpuLoad);
            std::fflush(stdout);
        }
    return Check::result();
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("export_threads");
    if (qEnvironmentVariableIsSet("SCHNEIDI_BENCH_CLIP")) {
        Check::initEngine();
        std::setlocale(LC_NUMERIC, "C");
        return bench(qEnvironmentVariable("SCHNEIDI_BENCH_CLIP"));
    }
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    g_media = Check::makeMedia(tmp.filePath("src.mp4"),
                               {"-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=25:duration=4", "-c:v", "libx264",
                                "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!g_media.isEmpty())) return Check::result();

    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    testParallelFrames();
    testMemoryThreads();
    testCgroupRoom(tmp.path());
    testMemoryRender(tmp.path());
    testRender(tmp.path());
    return Check::result();
}
