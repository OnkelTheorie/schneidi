// SPDX-License-Identifier: AGPL-3.0-only
// 4:3 game footage in 16:9 recordings: black bar detection (pillarbox, letterbox, a dark scene, a small overlay in the
// bar, a webcam in one bar, a dark video without bars), Auto-Reframe keeping to the picture between the bars
// (rendered: no black at the edges, the path stays inside), crop_bars with undo, the stretched-4:3 correction (Clip::pictureAspect: a stretched
// circle renders round in a 16:9 and a 4:3 timeline, crop keeps its share, project round trip) and the CLI ops.
// Follow-ups: thumbnails/Media Pool tiles/filmstrip geometry at the clip's shape, the file's shape for new clips
// (MediaInfo::pictureAspect, undo, round trip), the watch folder import preset (app and CLI), blurred sides.
#include "check.h"

#include "app/ClipSpeedDialog.h"
#include "app/WatchFoldersDialog.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/MediaAspect.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Reframe.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "core/WatchFolders.h"
#include "engine/BarDetect.h"
#include "engine/Engine.h"
#include "engine/ReframeAnalysis.h"
#include "engine/Snapshot.h"
#include "engine/video/Thumbnails.h"
#include "ui/Inspector.h"

#include <QElapsedTimer>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUndoStack>
#include <clocale>
#include <cmath>
#include <cstring>
#include <thread>

namespace {

bool near(double a, double b, double tol) { return std::abs(a - b) <= tol; }

// Project with one clip of `file` on V1 in a timeline of `size`
void setup(Project& p, const QString& file, int frames, QSize size)
{
    p.addMedia({file, QFileInfo(file).fileName(), frames, true, false, false});
    if (size != p.format().size()) p.setSequenceSize(p.currentSequence(), size);
    p.edit("setup", [&](Timeline& tl) {
        Clip v;
        v.id = p.newClipId();
        v.mediaPath = file;
        v.out = frames - 1;
        tl.video[0].clips << v;
    });
}

QImage render(Project& p, int frame)
{
    return Snapshot::Source::timeline(p.timelineFormat(), p.timeline())->frame(frame).convertToFormat(QImage::Format_RGB32);
}

// Columns at the left and right edges (and rows top/bottom) that are black all the way
int blackEdge(const QImage& img)
{
    const auto dark = [&](int x, int y) { return qGray(img.pixel(x, y)) < 24; };
    int n = 0;
    for (int x : {0, 1, img.width() - 2, img.width() - 1}) {
        bool all = true;
        for (int y = 0; y < img.height() && all; y += 4) all = dark(x, y);
        n += all;
    }
    for (int y : {0, 1, img.height() - 2, img.height() - 1}) {
        bool all = true;
        for (int x = 0; x < img.width() && all; x += 4) all = dark(x, y);
        n += all;
    }
    return n;
}

// Width / height of the dark blob (the circle) in a white picture
double blobAspect(const QImage& img, QRect* box = nullptr)
{
    int x0 = img.width(), x1 = -1, y0 = img.height(), y1 = -1;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x) {
            if (qGray(img.pixel(x, y)) >= 100) continue;
            // only inside the white picture: black bars beside it are no blob (white left and right of it)
            bool left = false, right = false;
            for (int k = x; k >= 0 && !left; --k) left = qGray(img.pixel(k, y)) > 200;
            for (int k = x; k < img.width() && !right; ++k) right = qGray(img.pixel(k, y)) > 200;
            if (!left || !right) continue;
            x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        }
    if (x1 < 0) return 0;
    if (box) *box = QRect(QPoint(x0, y0), QPoint(x1, y1));
    return double(x1 - x0 + 1) / (y1 - y0 + 1);
}

void testDetect(const QString& pillar, const QString& letter, const QString& darkPillar, const QString& overlay,
                const QString& dark, const QString& oneSided)
{
    QString error;
    const auto p = BarDetect::content(pillar, &error);
    if (CHECK(p.has_value())) {
        CHECK(near(p->x(), 0.125, 0.006));
        CHECK(near(p->width(), 0.75, 0.01));
        CHECK(near(p->y(), 0, 1e-6));
        CHECK(near(p->height(), 1, 1e-6));
        CHECK(BarDetect::hasBars(*p));
    }
    CHECK(BarDetect::cached(pillar).has_value()); // stored
    const auto l = BarDetect::content(letter);
    if (CHECK(l.has_value())) {
        CHECK(near(l->y(), 0.125, 0.008));
        CHECK(near(l->height(), 0.75, 0.016));
        CHECK(near(l->x(), 0, 1e-6));
    }
    // A dark scene (the game picture far darker than usual, bright only now and then) keeps its columns
    const auto d = BarDetect::content(darkPillar);
    if (CHECK(d.has_value())) {
        CHECK(near(d->x(), 0.125, 0.006));
        CHECK(near(d->width(), 0.75, 0.01));
    }
    // A small overlay inside the bar (a webcam corner, a logo) does not end the bar
    const auto o = BarDetect::content(overlay);
    if (CHECK(o.has_value())) CHECK(near(o->x(), 0.125, 0.006));
    // A bright object on a black ground staying on one side: no bars (they are centred)
    const auto j = BarDetect::content(oneSided);
    if (CHECK(j.has_value())) CHECK(!BarDetect::hasBars(*j));
    // Dark all through: nothing to tell bars from, the whole picture
    const auto z = BarDetect::content(dark);
    if (CHECK(z.has_value())) CHECK(!BarDetect::hasBars(*z));
    CHECK(!BarDetect::content("/does/not/exist.mp4", &error).has_value());
}

// The measurement takes the same pictures on every run, however busy the machine: copies of the dark pillar clip (each
// its own cache entry) measured by several threads at once all give the same rect, the 75 % of the picture. It used to
// take the newest picture the decoder had got to near each spot: a busy machine gave other pictures (a dark one
// instead of a bright one), 73.4 % in about one of eight runs.
void testDeterministic(const QString& dir, const QString& darkPillar)
{
    QStringList copies;
    for (int i = 0; i < 8; ++i) {
        const QString c = QDir(dir).filePath(QString("darkCopy%1.mp4").arg(i));
        QFile::remove(c);
        if (CHECK(QFile::copy(darkPillar, c))) copies << c;
    }
    std::vector<std::optional<QRectF>> rects(size_t(copies.size()));
    {
        std::vector<std::thread> threads;
        for (int i = 0; i < copies.size(); ++i)
            threads.emplace_back([&, i] { rects[size_t(i)] = BarDetect::content(copies[i]); });
        for (auto& t : threads) t.join();
    }
    for (const auto& r : rects)
        if (CHECK(r.has_value())) {
            CHECK(near(r->x(), 0.125, 0.006));
            CHECK(near(r->width(), 0.75, 0.01));
            CHECK(*r == *rects.front());
        }
}

// MPEG-TS seeks by bytes: a seek to a key frame's own time stamp may land on the next group (with B-frames), and a seek
// into a file's only group finds no key frame after it. A pillarboxed clip with a black start (the first picture says
// nothing) is still measured from pictures spread over it, with many key frames and with a single one.
void testTransportStream(const QString& dir)
{
    for (const int gop : {10, 1000}) {
        const QString ts = Check::makeMedia(
            QDir(dir).filePath(QString("pillar%1.ts").arg(gop)),
            QStringList{"-f", "lavfi", "-i", "testsrc2=s=480x360:r=25:d=4", "-vf",
                        "drawbox=color=black:t=fill:enable='lt(t,0.6)',pad=640:360:80:0:black", "-c:v", "libx264",
                        "-preset", "veryfast", "-bf", "3", "-g", QString::number(gop), "-pix_fmt", "yuv420p"});
        if (!CHECK(!ts.isEmpty())) continue;
        const auto r = BarDetect::content(ts);
        if (CHECK(r.has_value())) {
            CHECK(near(r->x(), 0.125, 0.006));
            CHECK(near(r->width(), 0.75, 0.01));
        }
        // Every spot gets its picture, the first one too (a single group: decoded from the start of the file, not on
        // from where the key frame search left it)
        int pictures = 0;
        const int n = Video::fixedPictures(ts, {0.3, 0.6, 0.9}, 6, 250, [&](const AVFrame*, int) { return ++pictures, true; });
        if (!CHECK_EQ(n, 3)) std::printf("       gop %d: %d pictures\n", gop, n);
        CHECK_EQ(pictures, n);
    }
}

// A webcam inside one of the bars (a compact picture in the black, the bar running on beyond it) does not end the bar:
// the content is still the game picture between the bars, whatever corner the webcam sits in
void testWebcam(const QString& dir, const QStringList& h264)
{
    struct Case {
        const char* name;
        bool pillar;
        const char* cam; // size of the webcam
        const char* at;  // its place in the 640x360 frame
    };
    const Case cases[] = {
        {"camTopLeft", true, "72x100", "x=0:y=0"},          // pillarbox, in the corner of the frame
        {"camBottomRight", true, "72x110", "x=564:y=246"},  // pillarbox, right bar, next to the picture
        {"camMidLeft", true, "80x120", "x=0:y=120"},        // pillarbox, filling the bar's width
        {"camLetterTop", false, "130x40", "x=0:y=2"},       // letterbox, top bar at the left
        {"camLetterBottom", false, "150x44", "x=480:y=316"} // letterbox, bottom bar at the right
    };
    for (const Case& c : cases) {
        const QString game = c.pillar ? "testsrc2=s=480x360:r=25:d=3" : "testsrc2=s=640x270:r=25:d=3";
        const QString pad = c.pillar ? "pad=640:360:80:0:black" : "pad=640:360:0:45:black";
        const QString file = Check::makeMedia(
            QDir(dir).filePath(QString(c.name) + ".mp4"),
            QStringList{"-f", "lavfi", "-i", game, "-f", "lavfi", "-i", QString("testsrc=s=%1:r=25:d=3").arg(c.cam),
                        "-filter_complex", QString("[0]%1[g];[g][1]overlay=%2").arg(pad, c.at)} + h264);
        if (!CHECK(!file.isEmpty())) continue;
        const auto r = BarDetect::content(file);
        if (!CHECK(r.has_value())) continue;
        if (c.pillar) {
            CHECK(near(r->x(), 0.125, 0.006));
            CHECK(near(r->width(), 0.75, 0.01));
            CHECK(near(r->height(), 1, 1e-6));
        } else {
            CHECK(near(r->y(), 0.125, 0.008));
            CHECK(near(r->height(), 0.75, 0.016));
            CHECK(near(r->width(), 1, 1e-6));
        }
    }
}

void testReframe(const QString& pillar)
{
    // 9:16 short of a pillarboxed 4:3 game: the bars are cropped, the content fills the frame, the measured path
    // stays inside the content
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    setup(p, pillar, 75, QSize(1080, 1920));
    QVector<Clip> clips{p.timeline().video[0].clips[0]};
    QHash<QString, QRectF> contents;
    const auto paths = ReframeAnalysis::paths(clips, p.timelineFormat(), 0.5, [](const QString&) { return 75; }, nullptr,
                                              nullptr, nullptr, &contents);
    CHECK(contents.contains(pillar) && BarDetect::hasBars(contents.value(pillar)));
    CHECK_EQ(ed.reframeClips({}, Reframe::Mode::Auto, paths, contents), 1);
    const Clip& c = p.timeline().video[0].clips[0];
    const QSizeF fitted = MediaAspect::fit(MediaAspect::ofClip(c), QSizeF(1080, 1920));
    CHECK(near(c.transform.cropLeft, 0.125 * fitted.width(), 0.01 * fitted.width()));
    CHECK(near(c.transform.cropRight, 0.125 * fitted.width(), 0.01 * fitted.width()));
    // Zoom: the content (3/4 of the picture) fills the 9:16 height - the same as the whole picture would
    CHECK(near(c.transform.zoomX, 1920 / fitted.height(), 1e-6));
    // Every position keeps the visible window inside the content: |x| <= (content width * zoom - frame width) / 2
    const double limit = (0.75 * fitted.width() * c.transform.zoomX - 1080) / 2 + 0.5;
    CHECK(std::abs(c.transform.posX) <= limit);
    for (const Keyframe& k : c.keys.value(AnimParam::PosX)) CHECK(std::abs(k.value) <= limit);
    // Rendered: no black column or row at the edges (the subject moves along the left edge of the content)
    for (int f : {5, 35, 70}) CHECK_EQ(blackEdge(render(p, f)), 0);

    // 4:3 timeline, center mode: the content fills it exactly; without bars handling the bars show
    Project q;
    Editor eq(&q, &sel);
    setup(q, pillar, 75, QSize(1440, 1080));
    CHECK_EQ(eq.reframeClips({}, Reframe::Mode::Center, {}, contents), 1);
    CHECK_EQ(blackEdge(render(q, 10)), 0);
    q.undoStack()->undo();
    CHECK_EQ(eq.reframeClips({}, Reframe::Mode::Fit, {}, {}), 1);
    const QImage bars = render(q, 10);
    CHECK(qGray(bars.pixel(3, bars.height() / 2)) < 24); // without: fitted with its bars, they show left and right

    // Fit: the content fitted in (a 4:3 picture in 9:16 is as wide as the frame), the bars cropped
    Project r;
    Editor er(&r, &sel);
    setup(r, pillar, 75, QSize(1080, 1920));
    CHECK_EQ(er.reframeClips({}, Reframe::Mode::Fit, {}, contents), 1);
    const Clip& f = r.timeline().video[0].clips[0];
    CHECK(f.transform.fill == FitFill::Blur);
    const QSizeF fit = MediaAspect::fit(16.0 / 9, QSizeF(1080, 1920));
    CHECK(near(f.transform.zoomX * 0.75 * fit.width(), 1080, 1));
    CHECK(f.transform.cropLeft > 0);
}

void testCropBars(const QString& pillar)
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    setup(p, pillar, 75, QSize(1920, 1080));
    const int before = p.undoStack()->index();
    QHash<QString, QRectF> contents{{pillar, *BarDetect::content(pillar)}};
    CHECK_EQ(ed.cropBars({}, contents), 1);
    CHECK_EQ(p.undoStack()->index(), before + 1);
    const Clip& c = p.timeline().video[0].clips[0];
    CHECK(near(c.transform.cropLeft, 240, 12));
    CHECK(near(c.transform.cropRight, 240, 12));
    CHECK_EQ(c.transform.cropTop, 0.0);
    CHECK_EQ(ed.cropBars({}, contents), 0); // already
    CHECK_EQ(ed.cropBars({}, {{pillar, QRectF(0, 0, 1, 1)}}), 0); // no bars: nothing
    p.undoStack()->undo();
    CHECK_EQ(p.timeline().video[0].clips[0].transform.cropLeft, 0.0);
}

void testStretched(const QString& dir, const QString& stretched)
{
    // A circle of a 4:3 game stretched to 16:9: oval as the file is, round with pictureAspect 4:3
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    setup(p, stretched, 50, QSize(1920, 1080));
    QRect box;
    CHECK(near(blobAspect(render(p, 5), &box), 4.0 / 3, 0.05));
    const int before = p.undoStack()->index();
    CHECK_EQ(ed.setPictureAspect({}, 4.0 / 3), 1);
    CHECK_EQ(p.undoStack()->index(), before + 1);
    CHECK_EQ(ed.setPictureAspect({}, 4.0 / 3), 0); // already
    const QImage wide = render(p, 5);
    CHECK(near(blobAspect(wide, &box), 1.0, 0.03));
    CHECK(near(box.center().x(), 960, 6));
    CHECK(blackEdge(wide) >= 2); // pillarboxed: the 4:3 picture in the middle
    CHECK(near(MediaAspect::ofClip(p.timeline().video[0].clips[0]), 4.0 / 3, 1e-9));

    // In a 4:3 timeline it fills the frame, round
    Project q;
    Editor eq(&q, &sel);
    setup(q, stretched, 50, QSize(1440, 1080));
    eq.setPictureAspect({}, 4.0 / 3);
    const QImage four = render(q, 5);
    CHECK(near(blobAspect(four), 1.0, 0.03));
    CHECK_EQ(blackEdge(four), 0);

    // Crop keeps its share of the picture: 100 px of the 16:9-fitted 1920 are 75 px of the 1440 one
    p.undoStack()->undo();
    p.edit("crop", [](Timeline& tl) { tl.video[0].clips[0].transform.cropLeft = 100; });
    ed.setPictureAspect({}, 4.0 / 3);
    CHECK(near(p.timeline().video[0].clips[0].transform.cropLeft, 75, 1e-6));
    ed.setPictureAspect({}, 0); // the file's shape again
    CHECK(near(p.timeline().video[0].clips[0].transform.cropLeft, 100, 1e-6));
    CHECK_EQ(p.timeline().video[0].clips[0].pictureAspect, 0.0);

    // Project round trip
    ed.setPictureAspect({}, 4.0 / 3);
    const QString path = dir + "/stretched.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData d;
    CHECK(ProjectFile::load(path, &d, &error));
    Project back;
    back.load(d);
    CHECK(near(back.timeline().video[0].clips[0].pictureAspect, 4.0 / 3, 1e-9));
}

void testCli(const QString& dir, const QString& pillar, const QString& stretched)
{
    const QString path = dir + "/cli.schneidi";
    {
        Project p;
        setup(p, pillar, 75, QSize(1920, 1080));
        p.addMedia({stretched, "stretched.mp4", 50, true, false, false});
        p.edit("more", [&](Timeline& tl) {
            Clip v;
            v.id = p.newClipId();
            v.mediaPath = stretched;
            v.start = 75;
            v.out = 49;
            tl.video[0].clips << v;
        });
        QString error;
        CHECK(ProjectFile::save(p.data(), path, &error));
    }
    auto run = [&](const QString& name, const QJsonObject& args) -> const QJsonObject {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        return cmd->run(Cli::normalize(*cmd, args), ctx);
    };
    auto errorOf = [&](const QString& ops) {
        try {
            run("edit", {{"project", path}, {"ops", ops}});
        } catch (const Cli::Error& e) {
            return e.code;
        }
        return QString("none");
    };
    auto clip = [&](int i) {
        ProjectData d;
        QString error;
        ProjectFile::load(path, &d, &error);
        Project q;
        q.load(d);
        return q.timeline().video[0].clips.value(i);
    };
    int source = 0;
    {
        ProjectData d;
        QString error;
        ProjectFile::load(path, &d, &error);
        Project q;
        q.load(d);
        source = q.currentSequence();
    }
    const QJsonObject probe = run("probe", {{"file", pillar}, {"bars", true}});
    CHECK(probe.value("black_bars").toBool());
    CHECK(near(probe.value("content").toObject().value("x").toDouble(), 12.5, 0.6));
    // check: in a 9:16 copy (fitted, bars not cropped) the bars show; after crop_bars they do not
    const auto barsFound = [&](const QString& timeline) {
        const QJsonObject c = run("check", {{"source", path}, {"timeline", timeline}, {"sound", false}});
        int n = 0;
        for (const QJsonValue& i : c.value("issues").toArray()) n += i.toObject().value("check").toString() == "black_bars";
        return n;
    };
    run("edit", {{"project", path}, {"ops", "[{\"op\":\"new_timeline\",\"name\":\"Tall\",\"from\":"
                                                + QString::number(source) + ",\"aspect\":\"9:16\",\"switch\":false}]"}});
    CHECK_EQ(barsFound("Tall"), 1); // the pillarboxed clip, not the stretched one (no bars)
    CHECK_EQ(barsFound(QString::number(source)), 0); // a plain 16:9 edit keeps them as recorded
    {
        // Two copies without a name get different ones (timeline:"<name>" must find each)
        const QString op = "{\"op\":\"new_timeline\",\"from\":" + QString::number(source) + ",\"aspect\":\"1:1\",\"switch\":false}";
        run("edit", {{"project", path}, {"ops", "[" + op + "," + op + "]"}});
        ProjectData d;
        QString err;
        QStringList names;
        if (CHECK(ProjectFile::load(path, &d, &err)))
            for (const Sequence& q : d.sequences)
                if (q.name.contains("1:1")) names << q.name;
        CHECK_EQ(names.size(), 2);
        if (names.size() == 2) CHECK(names[0] != names[1]);
    }
    run("edit", {{"project", path}, {"ops", "[{\"op\":\"timeline\",\"timeline\":\"Tall\"},{\"op\":\"crop_bars\"},"
                                            "{\"op\":\"timeline\",\"timeline\":" + QString::number(source) + "}]"}});
    CHECK_EQ(barsFound("Tall"), 0);
    const QJsonObject r = run("edit", {{"project", path}, {"ops", "[{\"op\":\"crop_bars\"}]"}});
    CHECK(r.value("notes").toArray().first().toString().contains("cropped the black bars of 1 of 2"));
    CHECK(clip(0).transform.cropLeft > 200);
    CHECK_EQ(clip(1).transform.cropLeft, 0.0); // no bars
    run("edit", {{"project", path}, {"ops", "[{\"op\":\"picture_aspect\",\"clips\":[" + QString::number(clip(1).id) + "],\"aspect\":\"4:3\"}]"}});
    CHECK(near(clip(1).pictureAspect, 4.0 / 3, 1e-9));
    {
        const QJsonObject info = run("info", {{"project", path}});
        CHECK(QJsonDocument(info).toJson(QJsonDocument::Compact).contains("\"picture_aspect\":1.3333"));
    }
    run("edit", {{"project", path}, {"ops", "[{\"op\":\"picture_aspect\",\"aspect\":\"file\"}]"}});
    CHECK_EQ(clip(1).pictureAspect, 0.0);
    CHECK_EQ(errorOf("[{\"op\":\"picture_aspect\",\"aspect\":\"wide\"}]"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("[{\"op\":\"picture_aspect\",\"aspect\":50}]"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf("[{\"op\":\"picture_aspect\",\"aspect\":\"nan:1\"}]"), QString("BAD_ARGUMENT")); // no shape
    CHECK_EQ(errorOf("[{\"op\":\"picture_aspect\",\"aspect\":\"inf:1\"}]"), QString("BAD_ARGUMENT"));
    // reframe: bars cropped by default; bars:false leaves the crop
    run("edit", {{"project", path}, {"ops", "[{\"op\":\"transform\",\"clips\":[" + QString::number(clip(0).id)
                                                + "],\"crop_left\":0,\"crop_right\":0},{\"op\":\"new_timeline\","
                                                  "\"from\":" + QString::number(source) + ",\"aspect\":\"9:16\",\"reframe\":\"center\",\"bars\":false}]"}});
    CHECK_EQ(clip(0).transform.cropLeft, 0.0); // the copy is open now
    const QJsonObject s = run("edit", {{"project", path}, {"ops", "[{\"op\":\"reframe\",\"mode\":\"center\"}]"}});
    bool noted = false;
    for (const QJsonValue& n : s.value("notes").toArray()) noted = noted || n.toString().contains("black bars cropped");
    CHECK(noted);
}

// Thumbnails (Media Pool tiles, timeline posters) and the filmstrip show the picture at the clip's / file's shape
void testThumbnails(const QString& stretched)
{
    ProjectFormat f;
    f.width = 1920;
    f.height = 1080;
    const QSize tile(320, 180);
    // As the file is: the oval fills the 16:9 tile
    const QImage plain = Engine::thumbnail(f, stretched, 5, tile, true).convertToFormat(QImage::Format_RGB32);
    CHECK_EQ(plain.size(), tile);
    CHECK(near(blobAspect(plain), 4.0 / 3, 0.06));
    CHECK_EQ(blackEdge(plain), 0);
    // Unstretched: round, a 4:3 picture in the middle of the tile (own shape and timeline shape alike)
    for (bool own : {true, false}) {
        const QImage round = Engine::thumbnail(f, stretched, 5, tile, own, 4.0 / 3).convertToFormat(QImage::Format_RGB32);
        CHECK_EQ(round.size(), tile);
        QRect box;
        CHECK(near(blobAspect(round, &box), 1.0, 0.06));
        CHECK(near(box.center().x(), 160, 3));
        CHECK(blackEdge(round) >= 2);
    }

    // Filmstrip geometry: the 16:9 picture filling a 16:9 thumbnail goes to the middle 4:3 of it
    const MediaAspect::Reshape r = MediaAspect::reshape(QSizeF(160, 90), 16.0 / 9, 4.0 / 3);
    CHECK_EQ(r.source, QRectF(0, 0, 160, 90));
    CHECK_EQ(r.target, QRectF(20, 0, 120, 90));
    // A 16:9 file in a 4:3 frame (letterboxed in the thumbnail) shown at 4:3 fills it
    const MediaAspect::Reshape s = MediaAspect::reshape(QSizeF(120, 90), 16.0 / 9, 4.0 / 3);
    CHECK_EQ(s.source, QRectF(0, 11.25, 120, 67.5));
    CHECK_EQ(s.target, QRectF(0, 0, 120, 90));
    // Unknown shape of the file: it fills the frame
    CHECK_EQ(MediaAspect::reshape(QSizeF(160, 90), 0, 4.0 / 3).source, QRectF(0, 0, 160, 90));
}

// The file's shape for its new clips (Media Pool "Unstretch 4:3", the watch folder preset), blurred sides
void testMediaShape(const QString& dir, const QString& stretched)
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    setup(p, stretched, 50, QSize(1920, 1080));
    const int before = p.undoStack()->index();
    p.setMediaPictureAspect({stretched}, 4.0 / 3);
    CHECK_EQ(p.undoStack()->index(), before + 1);
    CHECK(near(p.mediaInfo(stretched)->pictureAspect, 4.0 / 3, 1e-9));
    CHECK_EQ(p.timeline().video[0].clips[0].pictureAspect, 0.0); // clips already placed keep theirs
    // New clips take it: source edits and drops
    ed.placeSourceRange(stretched, 0, 9, 100, 0);
    ed.addMediaAt({stretched}, 200, 0);
    int taken = 0;
    for (const Clip& c : p.timeline().video[0].clips) taken += c.start >= 100 && near(c.pictureAspect, 4.0 / 3, 1e-9);
    CHECK_EQ(taken, 2);
    // Undo takes it back from the file; round trip
    const int placed = p.undoStack()->index();
    p.undoStack()->setIndex(before);
    CHECK_EQ(p.mediaInfo(stretched)->pictureAspect, 0.0);
    p.undoStack()->setIndex(placed);
    CHECK(near(p.mediaInfo(stretched)->pictureAspect, 4.0 / 3, 1e-9));
    const QString path = dir + "/mediashape.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData d;
    CHECK(ProjectFile::load(path, &d, &error));
    if (CHECK_EQ(d.media.size(), 1)) CHECK(near(d.media[0].pictureAspect, 4.0 / 3, 1e-9));

    // Blurred sides together with the shape: one undo step; the plain shape without them
    const int u = p.undoStack()->index();
    const int first = p.timeline().video[0].clips[0].id;
    CHECK_EQ(ed.setPictureAspect({first}, 4.0 / 3, FitFill::Blur), 1);
    CHECK_EQ(p.undoStack()->index(), u + 1);
    CHECK(p.timeline().video[0].clips[0].transform.fill == FitFill::Blur);
    CHECK_EQ(ed.setPictureAspect({first}, 4.0 / 3, FitFill::Blur), 0); // already
    const QImage blurred = render(p, 5);
    CHECK_EQ(blackEdge(blurred), 0); // the sides are the blurred picture, no black
    CHECK_EQ(ed.setPictureAspect({first}, 4.0 / 3, FitFill::None), 1);
    CHECK(p.timeline().video[0].clips[0].transform.fill == FitFill::None);
    CHECK(blackEdge(render(p, 5)) >= 2);

    // Watch folder preset: its videos come in at 4:3, another folder's (default) at their own shape
    Project w;
    WatchFolder stretch;
    stretch.path = dir + "/stretchrec";
    stretch.pictureAspect = 4.0 / 3;
    WatchFolder plain;
    plain.path = dir + "/plainrec";
    w.setWatchFolders({stretch, plain});
    MediaInfo a{stretch.path + "/a.mp4", "a.mp4", 50, true, true, false};
    MediaInfo b{plain.path + "/b.mp4", "b.mp4", 50, true, true, false};
    MediaInfo s{stretch.path + "/still.png", "still.png", 1, true, false, true};
    w.addWatchedMedia({{a, stretch.path}, {b, plain.path}, {s, stretch.path}});
    CHECK(near(w.mediaInfo(a.path)->pictureAspect, 4.0 / 3, 1e-9));
    CHECK_EQ(w.mediaInfo(b.path)->pictureAspect, 0.0);
    CHECK_EQ(w.mediaInfo(s.path)->pictureAspect, 0.0); // a still keeps its shape
    const QString wpath = dir + "/watchshape.schneidi";
    CHECK(ProjectFile::save(w.data(), wpath, &error));
    ProjectData wd;
    CHECK(ProjectFile::load(wpath, &wd, &error));
    if (CHECK_EQ(wd.watchFolders.size(), 2)) {
        CHECK(near(wd.watchFolders[0].pictureAspect, 4.0 / 3, 1e-9));
        CHECK_EQ(wd.watchFolders[1].pictureAspect, 0.0);
    }
}

// CLI: watch add picture_aspect, the arrival and its clips; op media picture_aspect
void testWatchCli(const QString& dir, const QString& stretched)
{
    auto run = [&](const QString& name, const QJsonObject& args) -> const QJsonObject {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        return cmd->run(Cli::normalize(*cmd, args), ctx);
    };
    const QString project = dir + "/watchcli.schneidi";
    const QString folder = dir + "/clipi";
    QDir().mkpath(folder);
    QFile::copy(stretched, folder + "/rec.mp4");
    run("new", {{"project", project}});
    QJsonObject r = run("watch", {{"project", project}, {"add", folder}, {"picture_aspect", "4:3"}, {"existing", true}});
    if (CHECK_EQ(r["folders"].toArray().size(), 1))
        CHECK(near(r["folders"].toArray()[0].toObject()["picture_aspect"].toDouble(), 1.3333, 1e-6));
    try {
        run("watch", {{"project", project}, {"add", folder}, {"picture_aspect", "wide"}});
        CHECK(false);
    } catch (const Cli::Error& e) {
        CHECK_EQ(e.code, QString("BAD_ARGUMENT"));
    }
    r = run("watch", {{"project", project}, {"settle_s", 0}});
    if (CHECK_EQ(r["new"].toArray().size(), 1))
        CHECK(near(r["new"].toArray()[0].toObject()["picture_aspect"].toDouble(), 1.3333, 1e-6));
    run("edit", {{"project", project}, {"ops", "[{\"op\":\"place\",\"media\":\"" + folder + "/rec.mp4\",\"at\":0}]"}});
    const auto clips = [&] {
        ProjectData d;
        ProjectFile::load(project, &d, nullptr);
        Project q;
        q.load(d);
        return q.timeline().video.value(0).clips;
    };
    if (CHECK_EQ(clips().size(), 1)) CHECK(near(clips()[0].pictureAspect, 4.0 / 3, 1e-9));
    // Media op: back to the file's shape for new clips (the placed one keeps its own)
    r = run("edit", {{"project", project}, {"ops", "[{\"op\":\"media\",\"media\":\"" + folder + "/rec.mp4\",\"picture_aspect\":\"file\"}]"}});
    const QJsonObject info = run("info", {{"project", project}});
    CHECK(!QJsonDocument(info["media"].toArray()).toJson(QJsonDocument::Compact).contains("picture_aspect"));
    run("edit", {{"project", project}, {"ops", "[{\"op\":\"place\",\"media\":\"" + folder + "/rec.mp4\",\"at\":100}]"}});
    if (CHECK_EQ(clips().size(), 2)) {
        CHECK(near(clips()[0].pictureAspect, 4.0 / 3, 1e-9));
        CHECK_EQ(clips()[1].pictureAspect, 0.0);
    }
}

// The new controls show whole in German and English (a cut-off combo box text, a label running into its field);
// GAME43_SHOT=<folder> also saves the speed dialog, the Inspector's picture shape row and the watch folder dialog
void testLayout(const QString& stretched)
{
    const QString shot = qEnvironmentVariable("GAME43_SHOT");
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    setup(p, stretched, 50, QSize(1920, 1080));
    ed.setPictureAspect({}, 4.0 / 3, FitFill::Blur);
    for (const char* lang : {"de", "en", "es", "fr", "pl", "ru"}) {
        I18n::install(lang);
        ClipSpeedDialog normal({1.0, false, false, true, FrameInterp::Flow}, 100, 25, nullptr);
        if (auto* interp = normal.findChild<QComboBox*>("FrameInterp"); CHECK(interp))
            CHECK(!interp->isEnabled()); // only matters in slow motion
        if (std::strcmp(lang, "de") == 0) {
            // An exact speed the fields round (1/3 = 33.3 %) stays exact when only a check box changes, and typing
            // 20 fps in 60 fps gives exactly 1/3 too (the length with ripple would change by rounding)
            ClipSpeedDialog third({1.0 / 3, false, false, false, FrameInterp::Repeat}, 600, 60, nullptr);
            for (QCheckBox* box : third.findChildren<QCheckBox*>())
                if (box->text() == T("Rückwärts")) box->setChecked(true);
            CHECK_EQ(third.retime().speed, 1.0 / 3);
            CHECK(third.retime().reverse);
            const QList<QDoubleSpinBox*> fields = third.findChildren<QDoubleSpinBox*>();
            if (CHECK_EQ(fields.size(), 2)) {
                fields[0]->setValue(50);
                CHECK_EQ(third.retime().speed, 0.5);
                fields[1]->setValue(20);
                CHECK_EQ(third.retime().speed, 20.0 / 60);
            }
        }
        ClipSpeedDialog speed({0.5, false, false, true, FrameInterp::Flow}, 100, 25, nullptr);
        speed.show();
        QCoreApplication::processEvents();
        if (auto* interp = speed.findChild<QComboBox*>("FrameInterp"); CHECK(interp) && CHECK(interp->isEnabled()))
            Check::report(interp->width() >= interp->sizeHint().width(), "speed dialog: in-between pictures cut off",
                          __FILE__, __LINE__, QString("%1: %2 < %3").arg(lang).arg(interp->width()).arg(interp->sizeHint().width()));
        if (!shot.isEmpty()) speed.grab().save(QString("%1/speed-%2.png").arg(shot, lang));

        Inspector insp(&ed);
        insp.resize(380, 1250);
        sel.set({p.timeline().video[0].clips[0].id});
        insp.show();
        QCoreApplication::processEvents();
        if (auto* shape = insp.findChild<QComboBox*>("PictureAspect"); CHECK(shape)) {
            CHECK_EQ(shape->currentIndex(), 2); // 4:3 with blurred sides
            // The layout may need one more round of events after the first (seen on CI: 144 of 166 px, full width right after)
            QElapsedTimer settle;
            settle.start();
            while (shape->width() < shape->sizeHint().width() && settle.elapsed() < 2000) QCoreApplication::processEvents();
            // Every entry fits the box: the layout gives it at least its size hint, which covers the longest entry
            // with the style's arrow and frame (a fixed allowance for them failed on fonts and styles where they are
            // narrower)
            Check::report(shape->width() >= shape->sizeHint().width(), "picture shape entry cut off", __FILE__, __LINE__,
                          QString("%1: %2 < %3").arg(lang).arg(shape->width()).arg(shape->sizeHint().width()));
            for (int k = 0; k < shape->count(); ++k)
                Check::report(shape->fontMetrics().horizontalAdvance(shape->itemText(k)) < shape->sizeHint().width(),
                              "picture shape entry wider than the box's size hint", __FILE__, __LINE__,
                              QString("%1: %2").arg(lang, shape->itemText(k)));
            if (!shot.isEmpty()) {
                QWidget* row = shape->parentWidget();
                row->grab().save(QString("%1/inspector-shape-%2.png").arg(shot, lang));
            }
        }

        WatchFolder n;
        n.path = QDir::tempPath();
        n.pictureAspect = 4.0 / 3;
        WatchFolderDialog add(p, n, true);
        add.show();
        QCoreApplication::processEvents();
        if (auto* box = add.findChild<QCheckBox*>("watchStretched"); CHECK(box)) {
            CHECK(box->isChecked());
            Check::report(box->width() >= box->sizeHint().width(), "watch folder: picture shape box cut off", __FILE__,
                          __LINE__, QString("%1: %2 < %3").arg(lang).arg(box->width()).arg(box->sizeHint().width()));
        }
        CHECK(near(add.folder().pictureAspect, 4.0 / 3, 1e-9));
        if (!shot.isEmpty()) add.grab().save(QString("%1/watch-add-%2.png").arg(shot, lang));
    }
    I18n::install("de");
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("game43");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    const QStringList h264{"-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"};
    // Game picture 480x360 (4:3) in a 640x360 frame; a bright square runs along the left edge of the content
    const QStringList game{"-f", "lavfi", "-i", "testsrc2=s=480x360:r=25:d=3", "-f", "lavfi", "-i",
                           "color=c=white:s=40x40:r=25:d=3"};
    const QString pillar = Check::makeMedia(
        tmp.filePath("pillar.mp4"),
        game + QStringList{"-filter_complex", "[0][1]overlay=x=4:y='20+100*t',pad=640:360:80:0:black"} + h264);
    const QString letter = Check::makeMedia(
        tmp.filePath("letter.mp4"),
        QStringList{"-f", "lavfi", "-i", "testsrc2=s=640x270:r=25:d=3", "-vf", "pad=640:360:0:45:black"} + h264);
    // Dark scene: the picture at a fifth of its brightness, a bright moment only in the middle second
    const QString darkPillar = Check::makeMedia(
        tmp.filePath("dark.mp4"),
        QStringList{"-f", "lavfi", "-i", "testsrc2=s=480x360:r=25:d=3", "-vf",
                    "eq=brightness='if(between(t,1,2),0,-0.42)':eval=frame,pad=640:360:80:0:black"} + h264);
    const QString overlay = Check::makeMedia(
        tmp.filePath("overlay.mp4"),
        QStringList{"-f", "lavfi", "-i", "testsrc2=s=480x360:r=25:d=3", "-vf",
                    "pad=640:360:80:0:black,drawbox=x=10:y=10:w=10:h=10:color=white:t=fill"} + h264);
    const QString dark = Check::makeMedia(
        tmp.filePath("allDark.mp4"), QStringList{"-f", "lavfi", "-i", "color=c=0x0a0a0a:s=640x360:r=25:d=2"} + h264);
    // A circle of a 4:3 picture stretched to 16:9 (as a recorder set to stretch does)
    const QString stretched = Check::makeMedia(
        tmp.filePath("stretched.mp4"),
        QStringList{"-f", "lavfi", "-i", "color=c=white:s=480x360:r=25:d=2", "-vf",
                    "geq=lum='if(lt(hypot(X-240,Y-180),100),0,255)':cb=128:cr=128,scale=640:360,setsar=1"} + h264);
    if (!CHECK(!pillar.isEmpty() && !letter.isEmpty() && !darkPillar.isEmpty() && !overlay.isEmpty() && !dark.isEmpty()
               && !stretched.isEmpty()))
        return Check::result();
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    const QString oneSided = Check::makeMedia(
        tmp.filePath("oneSided.mp4"),
        QStringList{"-f", "lavfi", "-i", "color=c=black:s=320x180:r=25:d=4", "-f", "lavfi", "-i",
                    "color=c=white:s=40x40:r=25:d=4", "-filter_complex", "[0][1]overlay=x='if(lt(t,2),20,200)':y=30"} + h264);
    testDetect(pillar, letter, darkPillar, overlay, dark, oneSided);
    {
        // A dark picture with a vignette (dark blue, its edges at gray 14-30 over a fifth of the width on each side,
        // a moving bright patch in the middle): the edges brighten towards the middle, no bars to crop
        const QString vignette = Check::makeMedia(
            tmp.filePath("vignette.mp4"),
            QStringList{"-f", "lavfi", "-i", "color=c=0x1c2a70:s=640x360:r=25:d=3", "-f", "lavfi", "-i",
                        "color=c=0x30c0a0:s=160x160:r=25:d=3", "-filter_complex",
                        "[0][1]overlay=x='240+60*sin(t*2)':y=100,vignette=angle=PI/5"} + h264);
        const auto v = BarDetect::content(vignette);
        if (CHECK(v.has_value())) CHECK(!BarDetect::hasBars(*v));
    }
    testDeterministic(tmp.path(), darkPillar);
    testTransportStream(tmp.path());
    testWebcam(tmp.path(), h264);
    testReframe(pillar);
    testCropBars(pillar);
    testStretched(tmp.path(), stretched);
    testCli(tmp.path(), pillar, stretched);
    testThumbnails(stretched);
    testMediaShape(tmp.path(), stretched);
    testWatchCli(tmp.path(), stretched);
    testLayout(stretched);
    return Check::result();
}
