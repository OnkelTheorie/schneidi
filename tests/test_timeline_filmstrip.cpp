// SPDX-License-Identifier: AGPL-3.0-only
// Timeline filmstrip pictures, drawn offscreen with the real MediaCache:
// - still images (a slideshow of 4:3 and portrait photos in a 16:9 project) fill their clip as one continuous strip,
//   without the black bars of the frame-fitted thumbnail between the tiles;
// - the second piece of a clip split at a hard cut (as scene detection does) shows only its own pictures: neither the
//   frame rounding of the zoom levels nor a key frame shortly before the cut may bring in the first scene.
// FILMSTRIP_DUMP=<dir> saves the drawn timelines (stills.png, split.png).
#include "check.h"

#include "app/Theme.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "engine/GradedThumbs.h"
#include "engine/MediaCache.h"
#include "ui/timeline/TimelineOptions.h"
#include "ui/timeline/TimelineView.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>
#include <QThread>
#include <clocale>
#include <cstdio>
#include <functional>

namespace {

struct Model {
    Project project;
    Selection sel;
    Editor editor{&project, &sel};
};

Clip clip(int id, int start, int in, int length, const QString& path)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = in;
    c.out = in + length - 1;
    return c;
}

// The view drawn once no new picture came for a while
QImage settledGrab(TimelineView& view, MediaCache& cache)
{
    int updates = 0;
    const QMetaObject::Connection conn = QObject::connect(&cache, &MediaCache::updated, &cache, [&] { ++updates; });
    QElapsedTimer total, quiet;
    total.start();
    quiet.start();
    int seen = -1;
    view.update();
    while (total.elapsed() < 60000) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        view.repaint(); // asks for the pictures still missing
        QThread::msleep(10);
        if (updates != seen) {
            seen = updates;
            quiet.restart();
        } else if (quiet.elapsed() > 1500 && cache.graded()->idle()) {
            break;
        }
    }
    QObject::disconnect(conn);
    return view.grab().toImage().convertToFormat(QImage::Format_RGB32);
}

int columnX(const TimelineView& view, double frame)
{
    return int(TimelineView::kHeaderW + (frame - view.view().leftFrame) * view.view().pxPerFrame);
}

// Pixels in [x0, x1) of the rows where `inside` holds somewhere in that range (the clip's picture rows) matching `what`
int countIn(const QImage& img, int x0, int x1, const std::function<bool(QRgb)>& inside, const std::function<bool(QRgb)>& what,
            int* rows = nullptr)
{
    int top = -1, bottom = -1;
    for (int y = 0; y < img.height(); ++y)
        for (int x = x0; x < x1; ++x)
            if (inside(img.pixel(x, y))) {
                if (top < 0) top = y;
                bottom = y;
                break;
            }
    if (rows) *rows = top < 0 ? 0 : bottom - top + 1;
    int n = 0;
    for (int y = top; y >= 0 && y <= bottom; ++y)
        for (int x = x0; x < x1; ++x)
            if (what(img.pixel(x, y))) ++n;
    return n;
}

bool near(QRgb p, int r, int g, int b) { return std::abs(qRed(p) - r) < 40 && std::abs(qGreen(p) - g) < 40 && std::abs(qBlue(p) - b) < 40; }

void testStills(const QString& dir, const QString& dump)
{
    // Photos without any black: two 4:3 (landscape), one portrait
    struct Photo {
        QSize size;
        QColor color;
    };
    const QVector<Photo> photos = {{{800, 600}, QColor(220, 120, 110)}, {{640, 480}, QColor(170, 90, 170)},
                                   {{480, 720}, QColor(90, 170, 110)}};
    QVector<MediaInfo> media;
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(1);
    for (int i = 0; i < photos.size(); ++i) {
        QImage img(photos[i].size, QImage::Format_RGB32);
        img.fill(photos[i].color);
        QPainter p(&img);
        p.fillRect(QRect(QPoint(0, 0), photos[i].size / 4), photos[i].color.lighter(130)); // not a flat colour
        p.end();
        const QString path = QDir(dir).filePath(QString("photo%1.%2").arg(i).arg(i == 1 ? "jpg" : "png"));
        CHECK(img.save(path));
        media << MediaInfo{path, QFileInfo(path).fileName(), 100, true, false, true};
        tl.video[0].clips << clip(i + 1, i * 100, 0, 100, path);
    }
    Model m;
    m.project.load(ProjectData{ProjectFormat{}, 0, media, {}, tl, 10, 0});
    MediaCache cache;
    TimelineView view(&m.editor);
    view.setMediaCache(&cache);
    view.resize(1400, 200);
    view.show();
    QApplication::processEvents();
    view.zoomToFit();
    const QImage shot = settledGrab(view, cache);
    if (!dump.isEmpty()) shot.save(QDir(dump).filePath("stills.png"));
    for (int i = 0; i < photos.size(); ++i) {
        const QColor c = photos[i].color;
        const auto photo = [c](QRgb p) { return near(p, c.red(), c.green(), c.blue()); };
        const auto black = [](QRgb p) { return qRed(p) < 10 && qGreen(p) < 10 && qBlue(p) < 10; };
        // Inside the clip, off its edges and the transition handles
        const int x0 = columnX(view, i * 100) + 6, x1 = columnX(view, i * 100 + 100) - 6;
        int rows = 0;
        const int blacks = countIn(shot, x0, x1, photo, black, &rows);
        std::printf("still %d: picture rows %d, black pixels between them %d\n", i, rows, blacks);
        CHECK(rows > 10);  // the photo is drawn
        CHECK_EQ(blacks, 0); // and only the photo: one continuous strip
    }
}

void testSplitAtCut(const QString& dir, const QString& dump)
{
    // 3 s red, 3 s blue (25 fps, cut at frame 75); key frames at 0 and 2.8 s (frame 70) only: the key frame before the
    // cut is red and closer to it than a tile's frames apart
    const QString path = Check::makeMedia(
        QDir(dir).filePath("cuts.mp4"),
        {"-f", "lavfi", "-i", "color=c=red:size=320x180:rate=25:duration=3", "-f", "lavfi", "-i",
         "color=c=blue:size=320x180:rate=25:duration=3", "-filter_complex", "[0:v][1:v]concat=n=2:v=1:a=0", "-c:v",
         "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-x264-params", "keyint=1000:scenecut=0",
         "-force_key_frames", "0,2.8"});
    if (!CHECK(!path.isEmpty())) return;
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(1);
    tl.video[0].clips << clip(1, 0, 0, 75, path) << clip(2, 75, 75, 75, path); // split at the cut
    Model m;
    m.project.load(ProjectData{ProjectFormat{}, 0, {MediaInfo{path, "cuts.mp4", 150, true, false, false}}, {}, tl, 10, 0});
    MediaCache cache;
    TimelineView view(&m.editor);
    view.setMediaCache(&cache);
    view.resize(1400, 200);
    view.show();
    QApplication::processEvents();
    // Several zoom levels: the tiles' frames are rounded differently at each
    for (const double zoom : {1.0, 0.5, 0.25}) {
        view.zoomToFit();
        if (zoom != 1.0) view.zoomBy(zoom);
        const QImage shot = settledGrab(view, cache);
        if (!dump.isEmpty() && zoom == 1.0) shot.save(QDir(dump).filePath("split.png"));
        const auto red = [](QRgb p) { return qRed(p) > 200 && qGreen(p) < 50 && qBlue(p) < 50; };
        const auto blue = [](QRgb p) { return qBlue(p) > 200 && qRed(p) < 50 && qGreen(p) < 50; };
        const int a0 = columnX(view, 0) + 6, a1 = columnX(view, 75) - 6, b0 = columnX(view, 75) + 6,
                  b1 = std::min(columnX(view, 150) - 6, shot.width());
        int rowsA = 0, rowsB = 0;
        const int blueInA = countIn(shot, a0, a1, red, blue, &rowsA);
        const int redInB = countIn(shot, b0, b1, blue, red, &rowsB);
        std::printf("split, zoom %.2f: piece 1 rows %d with %d blue pixels, piece 2 rows %d with %d red pixels\n", zoom,
                    rowsA, blueInA, rowsB, redInB);
        CHECK(rowsA > 10);
        CHECK(rowsB > 10);
        CHECK_EQ(blueInA, 0);
        CHECK_EQ(redInB, 0);
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("timeline-filmstrip");
    std::setlocale(LC_NUMERIC, "C");
    Theme::apply(app);
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg fehlt");
    Check::initEngine();
    TimelineOptions::setThumbnails(TimelineOptions::Thumbnails::Filmstrip);
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString dump = qEnvironmentVariable("FILMSTRIP_DUMP");
    if (!dump.isEmpty()) QDir().mkpath(dump);
    testStills(tmp.path(), dump);
    testSplitAtCut(tmp.path(), dump);
    return Check::result();
}
