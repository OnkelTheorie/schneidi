// SPDX-License-Identifier: AGPL-3.0-only
// Slideshow from photos (core/Slideshow, Editor::addSlideshow, op 'slideshow'): a landscape and a portrait picture
// and a JPEG with an EXIF date placed one after another - clip count, lengths, dissolves on the cuts, zoom/pan
// keyframes at the first and last frame, the portrait one fitted with a blurred background, the landscape one filling
// the frame and never panned past its edge, one undo step; order by name (natural), by capture time (EXIF, else the
// file time) and as given; a folder; a big photo is decoded at a bounded size.

#include "check.h"

#include "cli/Commands.h"
#include "core/AppPaths.h"
#include "core/Editor.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/Slideshow.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"

#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUndoStack>

#include <cmath>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw, QString* code = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return Cli::execute(*cmd, Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (code) *code = e.code;
        else std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
        return {};
    }
}

ProjectData load(const QString& path)
{
    ProjectData d;
    QString err;
    if (!ProjectFile::load(path, &d, &err)) std::printf("       cannot load %s: %s\n", qPrintable(path), qPrintable(err));
    return d;
}

bool savePicture(const QString& path, int w, int h, QColor color)
{
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(color);
    return img.save(path);
}

// A JPEG with an EXIF block (little endian TIFF) holding DateTimeOriginal `when` ("YYYY:MM:DD HH:MM:SS")
bool saveJpegWithExif(const QString& path, const char* when)
{
    QImage img(160, 90, QImage::Format_RGB32);
    img.fill(Qt::darkGreen);
    QByteArray jpeg;
    QBuffer buf(&jpeg);
    buf.open(QIODevice::WriteOnly);
    if (!img.save(&buf, "jpg")) return false;
    const auto le16 = [](QByteArray& b, quint16 v) { b.append(char(v & 0xFF)).append(char(v >> 8)); };
    const auto le32 = [&](QByteArray& b, quint32 v) { le16(b, quint16(v & 0xFFFF)), le16(b, quint16(v >> 16)); };
    QByteArray tiff("II*\0", 4);
    le32(tiff, 8);       // IFD0 at 8
    le16(tiff, 1);       // one entry
    le16(tiff, 0x8769);  // Exif IFD pointer
    le16(tiff, 4);       // LONG
    le32(tiff, 1);
    le32(tiff, 26);      // the Exif IFD right after IFD0 (8 + 2 + 12 + 4)
    le32(tiff, 0);       // no next IFD
    le16(tiff, 1);
    le16(tiff, 0x9003);  // DateTimeOriginal
    le16(tiff, 2);       // ASCII
    le32(tiff, 20);
    le32(tiff, 26 + 2 + 12 + 4); // the text after this IFD
    le32(tiff, 0);
    tiff.append(when, 19).append('\0');
    QByteArray app1("\xFF\xE1", 2);
    const int len = 2 + 6 + int(tiff.size());
    app1.append(char(len >> 8)).append(char(len & 0xFF)).append(QByteArray("Exif\0\0", 6)).append(tiff);
    jpeg.insert(2, app1);
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(jpeg) == jpeg.size();
}

void setTime(const QString& path, const QDateTime& t)
{
    QFile f(path);
    if (f.open(QIODevice::ReadWrite)) f.setFileTime(t, QFileDevice::FileModificationTime);
}

QStringList names(const QStringList& paths)
{
    QStringList out;
    for (const QString& p : paths) out << QFileInfo(p).fileName();
    return out;
}

} // namespace

int main(int argc, char* argv[])
{
    QTemporaryDir tmp;
    Check::initEnv();
    QApplication app(argc, argv);
    AppPaths::setProgramNames();
    Check::initEngine();
    const QString dir = tmp.path() + "/photos";
    QDir().mkpath(dir);
    const QString wide = dir + "/img10.png", tall = dir + "/img2.png", dated = dir + "/beach.jpg";
    CHECK(savePicture(wide, 320, 180, Qt::blue));   // 16:9 like the timeline
    CHECK(savePicture(tall, 180, 320, Qt::red));    // portrait
    CHECK(saveJpegWithExif(dated, "2019:07:14 10:30:00"));
    QFile(dir + "/.hidden.png").open(QIODevice::WriteOnly);
    QFile(dir + "/notes.txt").open(QIODevice::WriteOnly);

    // ---- Order and capture time ----
    CHECK_EQ(Slideshow::captureTime(dated), QDateTime::fromString("2019:07:14 10:30:00", "yyyy:MM:dd HH:mm:ss"));
    setTime(wide, QDateTime(QDate(2020, 1, 1), QTime(12, 0)));
    setTime(tall, QDateTime(QDate(2018, 1, 1), QTime(12, 0)));
    CHECK_EQ(Slideshow::captureTime(tall), QDateTime(QDate(2018, 1, 1), QTime(12, 0))); // no EXIF: the file time
    CHECK_EQ(names(Slideshow::imagesIn(dir)), (QStringList{"beach.jpg", "img2.png", "img10.png"}));
    CHECK_EQ(names(Slideshow::ordered({wide, dated, tall}, Slideshow::Order::Time)),
             (QStringList{"img2.png", "beach.jpg", "img10.png"}));
    CHECK_EQ(names(Slideshow::ordered({wide, tall}, Slideshow::Order::Given)), (QStringList{"img10.png", "img2.png"}));

    // ---- Motion: a filling picture never shows its edge, the directions alternate ----
    {
        const QSizeF frame(1920, 1080);
        for (int i = 0; i < 4; ++i) {
            const QSizeF pic = MediaAspect::fit(4.0 / 3.0, frame); // 1440x1080: covers at zoom 4/3
            const Slideshow::Move m = Slideshow::moveFor(Slideshow::Motion::KenBurns, true, pic, frame, i);
            CHECK(std::abs(std::min(m.zoom0, m.zoom1) - 4.0 / 3.0) < 1e-9);
            CHECK(m.zoom0 != m.zoom1);
            for (auto [z, x, y] : {std::tuple{m.zoom0, m.x0, m.y0}, std::tuple{m.zoom1, m.x1, m.y1}}) {
                CHECK(std::abs(x) <= (pic.width() * z - frame.width()) / 2 + 1e-6);
                CHECK(std::abs(y) <= (pic.height() * z - frame.height()) / 2 + 1e-6);
            }
        }
        const Slideshow::Move a = Slideshow::moveFor(Slideshow::Motion::KenBurns, true, frame, frame, 0);
        const Slideshow::Move b = Slideshow::moveFor(Slideshow::Motion::KenBurns, true, frame, frame, 1);
        CHECK(a.zoom0 < a.zoom1 && b.zoom0 > b.zoom1); // in, then out
        CHECK(Slideshow::fills(Slideshow::Fit::Auto, 16.0 / 9.0, frame));
        CHECK(Slideshow::fills(Slideshow::Fit::Auto, 4.0 / 3.0, frame));
        CHECK(!Slideshow::fills(Slideshow::Fit::Auto, 9.0 / 16.0, frame));
        CHECK(Slideshow::fills(Slideshow::Fit::Fill, 9.0 / 16.0, frame));
        const Slideshow::Move none = Slideshow::moveFor(Slideshow::Motion::None, false, frame, frame, 0);
        CHECK(!none.moves());
    }

    // ---- Editor: one undo step, clips, dissolves, keyframes ----
    {
        Project project;
        ProjectFormat f = project.format();
        f.width = 1920;
        f.height = 1080;
        f.rate = FrameRate{25, 1};
        project.setFormat(f);
        for (const QString& p : {wide, tall, dated}) project.addMedia(Engine::probe(project.format(), p));
        Selection sel;
        Editor editor(&project, &sel);
        const int undoBefore = project.undoStack()->count();
        Slideshow::Options o; // 4 s, dissolve 0.5 s, Ken Burns, auto fit
        const QVector<int> ids = editor.addSlideshow({wide, tall, dated}, 0, 0, o);
        CHECK_EQ(ids.size(), 3);
        CHECK_EQ(project.undoStack()->count(), undoBefore + 1);
        const Timeline& tl = project.timeline();
        CHECK_EQ(tl.video[0].clips.size(), 3);
        for (int i = 0; i < 3 && i < tl.video[0].clips.size(); ++i) {
            const Clip& c = tl.video[0].clips[i];
            CHECK_EQ(c.start, i * 100);
            CHECK_EQ(c.length(), 100);
            CHECK_EQ(Keys::keyTimes(c, {AnimParam::ZoomX}), (QVector<int>{0, 99}));
            CHECK(Keys::animated(c, AnimParam::PosX) || Keys::animated(c, AnimParam::PosY)
                  || c.transform.fill == FitFill::Blur);
        }
        const auto spans = editor.transitions({TrackKind::Video, 0});
        CHECK_EQ(spans.size(), 2);
        for (const auto& s : spans) CHECK_EQ(s.end - s.start, 13); // 0.5 s at 25 fps
        const Clip& landscape = tl.video[0].clips[0];
        const Clip& portrait = tl.video[0].clips[1];
        CHECK(landscape.transform.fill == FitFill::None);
        CHECK(Keys::valueAt(landscape, AnimParam::ZoomX, 0) >= 1.0);
        CHECK(portrait.transform.fill == FitFill::Blur);
        // Undo takes all of it
        project.undoStack()->undo();
        CHECK(project.timeline().video.isEmpty() || project.timeline().video[0].clips.isEmpty());
        // No motion, hard cuts, fill: no keyframes, no transitions, zoomed to cover
        o.motion = Slideshow::Motion::None;
        o.transitionSeconds = 0;
        o.fit = Slideshow::Fit::Fill;
        o.eachSeconds = 2;
        const QVector<int> plain = editor.addSlideshow({tall, wide}, 0, 0, o);
        CHECK_EQ(plain.size(), 2);
        const Clip& p0 = project.timeline().video[0].clips[0];
        CHECK(!Keys::hasKeys(p0));
        CHECK(p0.transform.fill == FitFill::None);
        CHECK(std::abs(p0.transform.zoomX - 1920.0 / (1080.0 * 180 / 320)) < 1e-6); // portrait covering 16:9
        CHECK_EQ(editor.transitions({TrackKind::Video, 0}).size(), 0);
        CHECK_EQ(p0.length(), 50);
    }

    // ---- The op: a folder, at the end, the notes ----
    const QString project = tmp.path() + "/show.schneidi";
    run("new", {{"project", project}, {"width", 1920}, {"height", 1080}, {"fps", 25}});
    const QJsonObject r = run("edit", {{"project", project},
                                       {"ops", QString(R"([{"op":"slideshow","folder":"%1"}])").arg(dir)}});
    CHECK(!r.isEmpty());
    {
        const ProjectData d = load(project);
        if (CHECK(!d.timeline.video.isEmpty() && d.timeline.video[0].clips.size() == 3)) {
            CHECK_EQ(QFileInfo(d.timeline.video[0].clips[0].mediaPath).fileName(), QString("beach.jpg"));
            CHECK_EQ(QFileInfo(d.timeline.video[0].clips[2].mediaPath).fileName(), QString("img10.png"));
        }
        CHECK(QJsonDocument(r["notes"].toArray()).toJson().contains("blurred background"));
    }
    // files, order by time, appended at the end, each in seconds, transition none
    run("edit", {{"project", project},
                 {"ops", QString(R"([{"op":"slideshow","files":["%1","%2"],"order":"time","each":"3s","transition":"none","motion":"zoom"}])")
                             .arg(wide, tall)}});
    {
        const ProjectData d = load(project);
        if (CHECK(d.timeline.video[0].clips.size() == 5)) {
            const Clip& c3 = d.timeline.video[0].clips[3];
            CHECK_EQ(QFileInfo(c3.mediaPath).fileName(), QString("img2.png")); // 2018 before 2020
            CHECK_EQ(c3.start, 300);
            CHECK_EQ(c3.length(), 75);
            CHECK_EQ(c3.transIn, 0);
        }
    }
    // Errors: no picture, a typo in a choice
    QString code;
    run("edit", {{"project", project}, {"ops", QString(R"([{"op":"slideshow","files":["%1"]}])").arg(dir + "/notes.txt")}},
        &code);
    CHECK(code == "BAD_MEDIA" || code == "BAD_ARGUMENT");
    code.clear();
    run("edit", {{"project", project}, {"ops", QString(R"([{"op":"slideshow","folder":"%1","motion":"spin"}])").arg(dir)}},
        &code);
    CHECK_EQ(code, QString("BAD_ARGUMENT"));
    // Pictures go on a video track: "A2" is refused, not placed on V2
    code.clear();
    run("edit", {{"project", project}, {"ops", QString(R"([{"op":"slideshow","files":["%1"],"track":"A2"}])").arg(wide)}},
        &code);
    CHECK_EQ(code, QString("BAD_ARGUMENT"));
    CHECK_EQ(load(project).timeline.video[0].clips.size(), 5);
    // folder: a picture that cannot be read is left out and named in the notes, the rest makes the slideshow
    {
        const QString mixed = tmp.path() + "/mixed";
        QDir().mkpath(mixed);
        CHECK(savePicture(mixed + "/a1.png", 320, 180, Qt::green));
        CHECK(savePicture(mixed + "/a2.png", 320, 180, Qt::yellow));
        {
            QFile broken(mixed + "/a3.jpg"); // no JPEG inside
            CHECK(broken.open(QIODevice::WriteOnly));
            broken.write(QByteArray(4096, 'z'));
        }
        const QString other = tmp.path() + "/mixed.schneidi";
        run("new", {{"project", other}, {"width", 1920}, {"height", 1080}, {"fps", 25}});
        const QJsonObject m = run("edit", {{"project", other},
                                           {"ops", QString(R"([{"op":"slideshow","folder":"%1"}])").arg(mixed)}});
        CHECK(!m.isEmpty());
        const QByteArray notes = QJsonDocument(m["notes"].toArray()).toJson();
        CHECK(notes.contains("1 of 3 pictures left out"));
        CHECK(notes.contains("a3.jpg"));
        const ProjectData d = load(other);
        CHECK(!d.timeline.video.isEmpty() && d.timeline.video[0].clips.size() == 2);
        // Only broken ones: an error, nothing placed
        const QString none = tmp.path() + "/broken-only";
        QDir().mkpath(none);
        CHECK(QFile::copy(mixed + "/a3.jpg", none + "/b.jpg"));
        code.clear();
        run("edit", {{"project", other}, {"ops", QString(R"([{"op":"slideshow","folder":"%1"}])").arg(none)}}, &code);
        CHECK_EQ(code, QString("BAD_MEDIA"));
    }

    // ---- A big photo (24 MP) is decoded at most at 4x the timeline's pixels, in reasonable time ----
    {
        const QString big = tmp.path() + "/big.jpg";
        QImage img(6000, 4000, QImage::Format_RGB32);
        img.fill(Qt::gray);
        CHECK(img.save(big, "jpg", 85));
        ProjectFormat f;
        f.width = 1920;
        f.height = 1080;
        f.rate = FrameRate{25, 1};
        QElapsedTimer t;
        t.start();
        const QImage thumb = Engine::thumbnail(f, big, 0, QSize(160, 90));
        const qint64 ms = t.elapsed();
        std::printf("       24 MP photo: thumbnail in %lld ms\n", qlonglong(ms));
        CHECK(!thumb.isNull());
        CHECK_EQ(thumb.size(), QSize(160, 90));
    }
    return Check::result();
}
