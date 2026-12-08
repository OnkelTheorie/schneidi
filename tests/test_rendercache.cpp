// SPDX-License-Identifier: AGPL-3.0-only
// Test render cache (engine/RenderCache): key changes exactly for changes that affect the picture;
// mode Off/Smart/User; rendering (with/without alpha) gives the same picture as the live preview; the builder
// reads the cache file only with ClipCache (preview), never export and still; background rendering via sync();
// size limit (trimDir).
#include "render_check.h"

#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/Exporter.h"
#include "engine/ClipFormat.h"
#include "engine/RenderCache.h"
#include "engine/picture/MediaStills.h"
#include "engine/picture/Renderer.h"

#include <QApplication>
#include <QDateTime>
#include <QSettings>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUndoStack>
#include <clocale>
#include <cstring>

namespace {

QString g_media;
const ProjectFormat kFmt{640, 360, {25, 1}};

Clip baseClip()
{
    Clip c;
    c.id = 1;
    c.mediaPath = g_media;
    c.in = 10;
    c.out = 39; // 30 Frames
    return c;
}

Timeline one(const Clip& c)
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    return tl;
}

// Frame `pos` of a media file, RGBA with its transparency
QImage grab(const QString& file, int pos)
{
    return Check::renderFrame(Picture::mediaTimeline(file), kFmt, pos, {}, true);
}

// Render timeline; cache: preview renderer with render cache
QImage render(const Timeline& tl, int pos, const std::function<QString(const Clip&)>& cache = {})
{
    Picture::Options o;
    o.format = kFmt;
    o.mode = cache ? Picture::Mode::Preview : Picture::Mode::Export;
    if (cache) {
        o.renderCache = cache;
        o.subtitles = false;
    }
    Picture::Renderer r(tl, o);
    return r.render(pos).toImage();
}

// Mean deviation (0..255) of the RGB channels
double diff(const QImage& a, const QImage& b)
{
    if (a.size() != b.size() || a.isNull()) return 999;
    double s = 0;
    for (int y = 0; y < a.height(); y += 2)
        for (int x = 0; x < a.width(); x += 2) {
            const QColor p = a.pixelColor(x, y), q = b.pixelColor(x, y);
            s += std::abs(p.red() - q.red()) + std::abs(p.green() - q.green()) + std::abs(p.blue() - q.blue());
        }
    return s / (3.0 * (a.width() / 2) * (a.height() / 2));
}

bool isRed(const QImage& img)
{
    const QColor c = img.pixelColor(img.width() / 2, img.height() / 2);
    return c.red() > 200 && c.green() < 60 && c.blue() < 60;
}

// Size limit: oldest files (modification time = last use) go first, kept keys never, other files untouched
void testTrim(const QString& base)
{
    const QString dir = base + "/trim";
    QDir().mkpath(dir);
    const QDateTime now = QDateTime::currentDateTime();
    auto make = [&](const QString& name, int kb, int ageMin) {
        QFile f(dir + "/" + name);
        f.open(QIODevice::WriteOnly);
        f.write(QByteArray(kb * 1024, 'x'));
        f.setFileTime(now.addSecs(-60 * ageMin), QFileDevice::FileModificationTime);
    };
    make("a.mov", 100, 40); // oldest
    make("b.mov", 100, 30); // old but kept (in use)
    make("c.mov", 100, 20);
    make("d.mov", 100, 10); // newest
    make("x.txt", 500, 50); // not a cache file
    CHECK_EQ(RenderCache::trimDir(dir, 0, {}), 0); // 0 = unlimited
    CHECK_EQ(RenderCache::trimDir(dir, 400 * 1024, {}), 0); // fits exactly
    CHECK_EQ(RenderCache::trimDir(dir, 250 * 1024, {"b"}), 2); // a and c go, b is kept
    CHECK(!QFile::exists(dir + "/a.mov"));
    CHECK(QFile::exists(dir + "/b.mov"));
    CHECK(!QFile::exists(dir + "/c.mov"));
    CHECK(QFile::exists(dir + "/d.mov"));
    CHECK(QFile::exists(dir + "/x.txt"));
    CHECK_EQ(RenderCache::trimDir(dir, 50 * 1024, {"b", "d"}), 0); // only kept files left
}

void testKeys()
{
    const Clip c = baseClip();
    const QString k = RenderCache::key(c, kFmt);
    auto same = [&](const std::function<void(Clip&)>& fn) {
        Clip d = c;
        fn(d);
        return RenderCache::key(d, kFmt) == k;
    };
    // Does not affect the picture: position, ID, audio, fades, transitions, link, the marking itself
    CHECK(same([](Clip& d) { d.start = 500; }));
    CHECK(same([](Clip& d) { d.id = 7; }));
    CHECK(same([](Clip& d) { d.volumeDb = -6; d.pan = 30; d.keepPitch = false; }));
    CHECK(same([](Clip& d) { d.fadeIn = 5; d.fadeOut = 3; }));
    CHECK(same([](Clip& d) { d.transIn = 10; d.transOut = 10; }));
    CHECK(same([](Clip& d) { d.linkId = 3; }));
    CHECK(same([](Clip& d) { d.renderCache = true; }));
    CHECK(same([](Clip& d) { d.keys[AnimParam::Volume] = {{10, -3.0}, {20, 0.0}}; }));
    // Affects the picture: section, speed, effects, transform, keyframes
    CHECK(!same([](Clip& d) { d.in = 11; }));
    CHECK(!same([](Clip& d) { d.out = 40; }));
    CHECK(!same([](Clip& d) { d.speed = 0.5; }));
    CHECK(!same([](Clip& d) { d.reverse = true; }));
    CHECK(!same([](Clip& d) { d.freeze = true; }));
    CHECK(!same([](Clip& d) { EffectRegistry::add(d, "blur"); }));
    CHECK(!same([](Clip& d) { d.transform.zoomX = 1.5; }));
    CHECK(!same([](Clip& d) { d.keys[AnimParam::Opacity] = {{10, 100.0}, {30, 0.0}}; }));
    {
        Clip a = c, b = c;
        EffectRegistry::add(a, "blur");
        EffectRegistry::add(b, "blur");
        EffectRegistry::instance(b, "blur")->params["strength"] = 60.0;
        CHECK(RenderCache::key(a, kFmt) != RenderCache::key(b, kFmt)); // effect parameter
        EffectRegistry::instance(b, "blur")->params["strength"] = EffectRegistry::instance(a, "blur")->params.value("strength");
        EffectRegistry::instance(b, "blur")->enabled = false;
        CHECK(RenderCache::key(a, kFmt) != RenderCache::key(b, kFmt)); // effect off
    }
    {
        // Effect order: the same effects in another order render differently
        Clip a = c, b = c;
        for (const char* id : {"blur", "color"}) EffectRegistry::add(a, id);
        for (const char* id : {"color", "blur"}) EffectRegistry::add(b, id);
        CHECK(RenderCache::key(a, kFmt) != RenderCache::key(b, kFmt));
    }
    // Project format and changed source file
    CHECK(RenderCache::key(c, ProjectFormat{1280, 720, {25, 1}}) != k);
    CHECK(RenderCache::key(c, ProjectFormat{640, 360, {50, 1}}) != k);
    {
        QFile f(g_media);
        CHECK(f.open(QIODevice::ReadWrite));
        const QDateTime t = QFileInfo(g_media).lastModified();
        f.setFileTime(t.addSecs(-3600), QFileDevice::FileModificationTime);
        f.close();
        CHECK(RenderCache::key(c, kFmt) != k);
        QFile g(g_media);
        g.open(QIODevice::ReadWrite);
        g.setFileTime(t, QFileDevice::FileModificationTime);
        g.close();
        CHECK_EQ(RenderCache::key(c, kFmt), k);
    }
    {
        // A LUT file edited or replaced under the same name: the cached render is stale
        const QString lut = QFileInfo(g_media).dir().filePath("look.cube");
        QFile f(lut);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write("LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n");
        f.close();
        Clip a = c;
        EffectRegistry::add(a, "grade"); // the Color page grade carries the LUT
        EffectRegistry::instance(a, "grade")->params["lut"] = lut;
        const QString before = RenderCache::key(a, kFmt);
        CHECK_EQ(RenderCache::key(a, kFmt), before);
        CHECK(f.open(QIODevice::Append));
        f.write("# edited\n");
        f.close();
        CHECK(RenderCache::key(a, kFmt) != before);
    }

    // Mode: Off = never, User = only marked, Smart = additionally expensive; titles never
    Clip marked = c;
    marked.renderCache = true;
    Clip fx = c;
    EffectRegistry::add(fx, "blur");
    Clip fast = c;
    fast.speed = 2.0;
    Clip graded = c; // the grade runs live: no reason to cache the clip
    EffectRegistry::add(graded, "grade");
    Clip title;
    title.kind = ClipKind::Title;
    title.renderCache = true;
    title.out = 20;
    using M = RenderCache::Mode;
    CHECK(!RenderCache::wanted(marked, M::Off));
    CHECK(RenderCache::wanted(marked, M::User));
    CHECK(!RenderCache::wanted(c, M::User));
    CHECK(!RenderCache::wanted(fx, M::User));
    CHECK(RenderCache::wanted(fx, M::Smart));
    CHECK(RenderCache::wanted(fast, M::Smart));
    CHECK(!RenderCache::wanted(c, M::Smart));
    CHECK(!RenderCache::wanted(graded, M::Smart));
    CHECK(!RenderCache::isExpensive(graded));
    CHECK(RenderCache::wanted(marked, M::Smart));
    CHECK(!RenderCache::wanted(title, M::User));
    Clip off = marked;
    off.enabled = false;
    CHECK(!RenderCache::wanted(off, M::User));

    // Project file: marking is saved and loaded
    ProjectData data;
    data.timeline = one(marked);
    data.media << MediaInfo{g_media, "src.mp4"};
    ProjectData back;
    QString error;
    CHECK(ProjectFile::fromJson(ProjectFile::toJson(data, {}), {}, &back, &error));
    CHECK(!back.timeline.video.isEmpty() && !back.timeline.video[0].clips.isEmpty()
          && back.timeline.video[0].clips[0].renderCache);
}

// Right-click "Render Cache Clip Output": only video clips (no titles/audio), one undo step, toggling
void testEditor()
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    p.addMedia({"/x/a.mp4", "a.mp4", 250, true, true, false});
    ed.addMediaAt({"/x/a.mp4"}, 0, 0);
    ed.addTitle(300);
    const Timeline& tl = p.timeline();
    if (!CHECK(tl.video.size() >= 1 && tl.video[0].clips.size() == 2 && tl.audio[0].clips.size() == 1)) return;
    const int v = tl.video[0].clips[0].id, t = tl.video[0].clips[1].id, a = tl.audio[0].clips[0].id;
    auto flag = [&](int id) { return TimelineOps::findClip(p.timeline(), id)->renderCache; };
    sel.set({a});
    CHECK_EQ(ed.selectionRenderCacheState(), -1);
    sel.set({v, a, t});
    CHECK_EQ(ed.selectionRenderCacheState(), 0);
    const int before = p.undoStack()->index();
    ed.toggleSelectionRenderCache();
    CHECK_EQ(p.undoStack()->index(), before + 1);
    CHECK(flag(v) && !flag(a) && !flag(t));
    CHECK_EQ(ed.selectionRenderCacheState(), 1);
    ed.toggleSelectionRenderCache();
    CHECK(!flag(v));
    p.undoStack()->undo();
    CHECK(flag(v));
    p.undoStack()->undo();
    CHECK(!flag(v));
}

void testRender(const QString& dir)
{
    // Clip with effect, speed and keyframes: cache file == live picture
    Clip c = baseClip();
    c.start = 20;
    c.speed = 0.5;
    EffectRegistry::add(c, "color");
    EffectRegistry::instance(c, "color")->params["saturation"] = -60.0;
    c.keys[AnimParam::FxBrightness] = {{10, -40.0}, {39, 40.0}};
    const QString file = dir + "/opaque.mov";
    QString error;
    CHECK(RenderCache::render(c, kFmt, file, &error));
    CHECK_EQ(error, QString());
    CHECK(QFileInfo::exists(file));
    CHECK(!QFileInfo::exists(file + ".part.mov"));

    {
        CHECK_EQ(Check::mediaLength(file, kFmt), c.length());
        const QImage img = grab(file, 5);
        CHECK(!img.isNull() && img.pixelColor(5, 5).alpha() == 255);
    }
    const Timeline tl = one(c);
    auto cache = [&](const Clip&) { return file; };
    for (int f : {20, 35, 49}) {
        const QImage live = render(tl, f), cached = render(tl, f, cache);
        const double d = diff(live, cached);
        CHECK(d < 2.5) || std::printf("       Frame %d: Abweichung %.2f\n", f, d);
    }

    // Zoomed out: edge transparent -> ProRes 4444 with alpha; on V2 over V1 same as live
    Clip z = baseClip();
    z.start = 0;
    z.transform.zoomX = z.transform.zoomY = 0.5;
    const QString alphaFile = dir + "/alpha.mov";
    CHECK(RenderCache::render(z, kFmt, alphaFile, &error));
    {
        const QImage img = grab(alphaFile, 3);
        CHECK(!img.isNull() && img.pixelColor(5, 5).alpha() == 0);
        CHECK(!img.isNull() && img.pixelColor(320, 180).alpha() == 255);
    }
    Timeline two;
    two.video.resize(2);
    Clip under = baseClip();
    under.id = 2;
    under.start = 0;
    under.in = 60;
    under.out = 89;
    two.video[0].clips << under;
    two.video[1].clips << z;
    const double d = diff(render(two, 3), render(two, 3, [&](const Clip& cl) { return cl.id == z.id ? alphaFile : QString(); }));
    CHECK(d < 2.5) || std::printf("       Alpha: Abweichung %.2f\n", d);

    Clip varying = baseClip();
    varying.in = 0;
    varying.out = 9;
    varying.mediaPath = Check::makeMedia(dir + "/keyed.mkv",
        {"-f", "lavfi", "-i", "color=red:s=640x360:r=25:d=0.4", "-vf",
         "drawbox=color=lime:t=fill:enable='eq(n,2)'", "-c:v", "ffv1"});
    EffectRegistry::add(varying, "chromakey");
    const QString keyed = dir + "/keyed.mov";
    if (CHECK(!varying.mediaPath.isEmpty()) && CHECK(RenderCache::render(varying, kFmt, keyed, &error))) {
        for (int pos : {0, 2, 5, 9}) {
            const QImage img = grab(keyed, pos);
            if (CHECK(!img.isNull())) CHECK_EQ(img.pixelColor(320, 180).alpha(), pos == 2 ? 0 : 255);
        }
    }

    // Cancel: no (half) file
    std::atomic<bool> cancel{true};
    const QString cancelled = dir + "/cancelled.mov";
    CHECK(!RenderCache::render(c, kFmt, cancelled, &error, &cancel));
    CHECK(!QFileInfo::exists(cancelled) && !QFileInfo::exists(cancelled + ".part.mov"));
}

void testBuilderUsesCacheOnlyForPreview(const QString& red)
{
    Clip c = baseClip();
    c.renderCache = true;
    const Timeline tl = one(c);
    CHECK(!isRed(render(tl, 5)));                                          // without ClipCache (export)
    CHECK(isRed(render(tl, 5, [&](const Clip&) { return red; })));         // preview with cache
    CHECK(!isRed(render(tl, 5, [&](const Clip&) { return QString(); }))); // no matching cache

    // Fades still act over the cache
    Clip f = c;
    f.fadeIn = 10;
    const QImage first = render(one(f), 0, [&](const Clip&) { return red; });
    CHECK(!first.isNull() && first.pixelColor(320, 180).red() < 40);

    // Transitions (range before the clip start) come from the original, the rest from the cache
    Clip a = baseClip();
    a.id = 5;
    a.in = 0;
    a.out = 29;
    Clip b = c;
    b.id = 6;
    b.start = 30;
    a.transOut = b.transIn = 10; // centered dissolve 25..35
    Timeline t2;
    t2.video.resize(1);
    t2.video[0].clips << a << b;
    auto cacheB = [&](const Clip& cl) { return cl.id == b.id ? red : QString(); };
    CHECK(!isRed(render(t2, 20, cacheB)));
    CHECK(isRed(render(t2, 45, cacheB)));

    // RenderCache::resolve: only in the matching mode and as long as the key matches
    RenderCache rc;
    rc.setFormat(kFmt);
    rc.setMode(RenderCache::Mode::User);
    QDir().mkpath(RenderCache::cacheDir());
    QFile::remove(rc.path(c));
    CHECK(QFile::copy(red, rc.path(c)));
    CHECK_EQ(rc.resolve(c), rc.path(c));
    Clip moved = c;
    moved.start = 100;
    CHECK_EQ(rc.resolve(moved), rc.path(c)); // Moving: cache stays valid
    Clip changed = c;
    changed.transform.rotation = 10;
    CHECK(rc.resolve(changed).isEmpty()); // changed: invalid
    Clip unmarked = c;
    unmarked.renderCache = false;
    CHECK(rc.resolve(unmarked).isEmpty());
    rc.setMode(RenderCache::Mode::Off);
    CHECK(rc.resolve(c).isEmpty());
    rc.setMode(RenderCache::Mode::User);
    const QVector<RenderCache::Span> spans = rc.spans(one(c) );
    CHECK(spans.size() == 1 && spans[0].start == c.start && spans[0].end == c.end() && spans[0].done == 1.0);
    CHECK(rc.spans(one(changed)).value(0).done == 0.0);

    // Export never reads from the cache (cache file is red)
    const QString out = QFileInfo(red).dir().filePath("export.mp4");
    Exporter ex;
    ExportSettings s;
    s.path = out;
    s.format = kFmt;
    s.crf = 30;
    s.preset = "ultrafast";
    QEventLoop loop;
    bool ok = false;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString&) {
        ok = success;
        loop.quit();
    });
    QString error;
    CHECK(ex.start(tl, s, &error));
    CHECK(Exporter::anyRunning());
    QTimer::singleShot(60000, &loop, &QEventLoop::quit);
    loop.exec();
    CHECK(ok);
    CHECK(!Exporter::anyRunning());
    CHECK(!isRed(grab(out, 5)));
    rc.clear();
    CHECK(!QFileInfo::exists(rc.path(c)));
}

// Background: sync() renders marked clips after a short rest, a change invalidates -> again
void testBackground()
{
    RenderCache rc;
    rc.setFormat(kFmt);
    rc.setMode(RenderCache::Mode::User);
    rc.clear();
    Clip c = baseClip();
    c.renderCache = true;
    EffectRegistry::add(c, "blur");
    auto waitFor = [&](const std::function<bool()>& done, int ms) {
        QElapsedTimer t;
        t.start();
        while (!done() && t.elapsed() < ms) {
            QEventLoop loop;
            QTimer::singleShot(50, &loop, &QEventLoop::quit);
            loop.exec();
        }
        return done();
    };
    int changed = 0;
    QObject::connect(&rc, &RenderCache::cacheChanged, [&] { ++changed; });
    rc.sync(one(c));
    CHECK(rc.resolve(c).isEmpty());
    CHECK_EQ(rc.pendingCount(), 1);
    // File is created in the render thread, cacheChanged comes afterwards in the UI thread -> wait for both
    CHECK(waitFor([&] { return !rc.resolve(c).isEmpty() && changed >= 1; }, 60000));
    CHECK_EQ(rc.pendingCount(), 0);

    // Paused during playback
    Clip d = c;
    d.speed = 2.0;
    rc.setPlaying(true);
    rc.sync(one(d));
    CHECK(rc.resolve(d).isEmpty()); // changed -> invalid
    waitFor([] { return false; }, 2500);
    CHECK(rc.isRendering());
    CHECK(rc.resolve(d).isEmpty());
    rc.setPlaying(false);
    CHECK(waitFor([&] { return !rc.resolve(d).isEmpty(); }, 60000));

    // Marking removed while rendering -> cancelled, nothing left behind
    Clip e = c;
    e.in = 0;
    rc.sync(one(e));
    waitFor([&] { return rc.isRendering(); }, 5000);
    Clip unmarked = e;
    unmarked.renderCache = false;
    rc.sync(one(unmarked));
    CHECK(!rc.isRendering());
    CHECK(!QFileInfo::exists(rc.path(e)));
    const QStringList parts = QDir(RenderCache::cacheDir()).entryList({"*.part.mov"});
    CHECK(parts.isEmpty());

    // Canceled right as it ends (an edit while the window was busy): the finished render waits in the event queue when
    // sync() cancels it; it must do nothing then (it used the deleted thread: crash), the finished file stays
    Clip f = c;
    f.in = 5;
    rc.sync(one(f));
    CHECK(waitFor([&] { return rc.isRendering(); }, 5000));
    QElapsedTimer rendering; // no events meanwhile: the result of the thread stays queued
    rendering.start();
    while (!QFileInfo::exists(rc.path(f)) && rendering.elapsed() < 60000) QThread::msleep(20);
    CHECK(QFileInfo::exists(rc.path(f)));
    QThread::msleep(300); // the thread has ended
    Clip g = f;
    g.renderCache = false;
    rc.sync(one(g));
    CHECK(!rc.isRendering());
    waitFor([] { return false; }, 500);
    CHECK(!rc.isRendering());
    CHECK(QFileInfo::exists(rc.path(f))); // rendered all the way: kept (the marking may come back by undo)
    rc.clear();

    // Paused by the user (the ✕ of its background job): rendering stops, what waits is forgotten, and it stays so
    // while the timeline wants only what was paused - moving the clip, syncing again. A changed clip resumes.
    Clip h = c;
    h.in = 2;
    Clip h2 = h;
    h2.id = 2;
    h2.start = 40;
    h2.in = 3;
    Timeline two = one(h);
    two.video[0].clips << h2;
    rc.sync(two);
    CHECK(waitFor([&] { return rc.isRendering(); }, 5000));
    CHECK_EQ(rc.currentName(), QFileInfo(g_media).fileName());
    CHECK_EQ(rc.pendingNames(), QStringList{QFileInfo(g_media).fileName()}); // h2 waits
    rc.pauseUntilChange();
    CHECK(rc.isPaused());
    CHECK(!rc.isRendering());
    CHECK_EQ(rc.pendingCount(), 0);
    CHECK(QDir(RenderCache::cacheDir()).entryList({"*.part.mov"}).isEmpty());
    Timeline moved = two;
    moved.video[0].clips[1].start = 60; // moving needs no new render
    rc.sync(moved);
    waitFor([] { return false; }, 2500); // longer than the rest before rendering
    CHECK(rc.isPaused());
    CHECK(!rc.isRendering());
    CHECK(rc.resolve(h).isEmpty());
    const QVector<RenderCache::Span> waiting = rc.spans(moved);
    CHECK(waiting.size() == 2 && waiting[0].done == 0 && waiting[0].name == QFileInfo(g_media).fileName());
    // Changed: resumes - the changed clip and the ones paused before
    Timeline changedTl = moved;
    changedTl.video[0].clips[1].in = 4;
    rc.sync(changedTl);
    CHECK(!rc.isPaused());
    CHECK_EQ(rc.pendingCount(), 2);
    CHECK(waitFor([&] { return !rc.resolve(h).isEmpty() && !rc.resolve(changedTl.video[0].clips[1]).isEmpty(); }, 60000));
    // Nothing waits any more: no longer paused (the state said "paused" with all rendered)
    rc.pauseUntilChange();
    CHECK(rc.isPaused());
    rc.sync(changedTl);
    CHECK(!rc.isPaused());
    // Clearing, resume() and another mode end a pause as well
    Timeline third = changedTl;
    third.video[0].clips[1].in = 5;
    rc.sync(third);
    rc.pauseUntilChange();
    rc.clear();
    CHECK(!rc.isPaused());
    rc.pauseUntilChange();
    rc.resume();
    CHECK(!rc.isPaused());
    rc.sync(third);
    CHECK(rc.pendingCount() > 0);
    rc.pauseUntilChange();
    CHECK(rc.isPaused());
    rc.setMode(RenderCache::Mode::Smart);
    CHECK(!rc.isPaused());
    rc.clear();
}

// Testlücke 9 (Dec 2026): lowering the limit trims at once, oldest first, but never a file the timeline uses; 0 means
// no limit; the limit is saved
void testLimit()
{
    QSettings().remove("playback/renderCacheLimit");
    RenderCache rc;
    rc.setFormat(kFmt);
    rc.setMode(RenderCache::Mode::User);
    rc.clear();
    const QString dir = RenderCache::cacheDir();
    QDir().mkpath(dir);
    const QByteArray mb(1024 * 1024, 'x');
    const auto put = [&](const QString& path, int minutesAgo) {
        QFile f(path);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write(mb);
        f.close();
        CHECK(f.open(QIODevice::ReadWrite));
        CHECK(f.setFileTime(QDateTime::currentDateTime().addSecs(-60 * minutesAgo), QFileDevice::FileModificationTime));
    };
    Clip used = baseClip();
    used.renderCache = true;
    EffectRegistry::add(used, "blur");
    put(rc.path(used), 300); // the oldest of all, but the timeline uses it
    put(dir + "/old.mov", 200);
    put(dir + "/middle.mov", 100);
    put(dir + "/new.mov", 10);
    rc.sync(one(used)); // done already: nothing to render, the file is in use
    CHECK_EQ(rc.pendingCount(), 0);
    CHECK_EQ(rc.usedBytes(), 4LL * mb.size());

    int changed = 0;
    QObject::connect(&rc, &RenderCache::cacheChanged, [&] { ++changed; });
    rc.setLimit(0); // unlimited: nothing goes
    CHECK_EQ(rc.limit(), 0);
    CHECK_EQ(rc.usedBytes(), 4LL * mb.size());
    rc.setLimit(2LL * mb.size() + 10); // room for two: the two oldest unused ones go
    CHECK(QFileInfo::exists(rc.path(used)));
    CHECK(!QFileInfo::exists(dir + "/old.mov"));
    CHECK(!QFileInfo::exists(dir + "/middle.mov"));
    CHECK(QFileInfo::exists(dir + "/new.mov"));
    CHECK_EQ(rc.usedBytes(), 2LL * mb.size());
    CHECK(changed >= 1);
    CHECK_EQ(QSettings().value("playback/renderCacheLimit").toLongLong(), 2LL * mb.size() + 10);
    rc.setLimit(1); // below what is in use: the used file stays even then
    CHECK(QFileInfo::exists(rc.path(used)));
    CHECK(!QFileInfo::exists(dir + "/new.mov"));
    { // a new instance reads the saved limit
        RenderCache again;
        CHECK_EQ(again.limit(), 1);
    }
    QSettings().remove("playback/renderCacheLimit");
    rc.clear();
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("rendercache");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    g_media = Check::makeMedia(tmp.filePath("src.mp4"),
                               {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=4", "-vf",
                                "scale=out_color_matrix=bt709", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt",
                                "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709"});
    const QString red = Check::makeMedia(tmp.filePath("red.mov"),
                                         {"-f", "lavfi", "-i", "color=c=red:size=640x360:rate=25:duration=4",
                                          "-c:v", "prores_ks", "-profile:v", "1"});
    if (!CHECK(!g_media.isEmpty() && !red.isEmpty())) return Check::result();

    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    testTrim(tmp.path());
    testKeys();
    testEditor();
    testRender(tmp.path());
    testBuilderUsesCacheOnlyForPreview(red);
    testBackground();
    testLimit();
    return Check::result();
}
