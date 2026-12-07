// SPDX-License-Identifier: AGPL-3.0-only
// Collect a project with its media (core/ProjectCollect, CLI `collect`): two files of the same name from different
// folders, a LUT, a picture and a title font collected into a folder; the copy opens with the originals and the folder
// itself moved away, its media found and `info` the same but for the paths; a second collect into the same place gets
// a numbered folder; only used pool items unless `all`; the ZIP variant unpacked and opened; an unreadable file reported
// and the rest collected; dry_run copies nothing; a cancel leaves nothing behind.

#include "check.h"

#include "app/CollectDialog.h"

#include "cli/Commands.h"
#include "core/AppPaths.h"
#include "core/I18n.h"
#include "core/ProjectCollect.h"
#include "core/ProjectFile.h"
#include "core/ProjectRefs.h"
#include "core/Zip.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QThread>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <algorithm>
#include <functional>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return Cli::execute(*cmd, Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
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

// `info` of a project as text with the given paths replaced (old -> new), the project's own path left out
QString infoText(const QString& project, const QHash<QString, QString>& replace = {})
{
    QJsonObject o = run("info", {{"project", project}});
    o.remove("project");
    o.remove("file");
    QString text = QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Indented));
    // Longest first: "/a/clip.mp4" inside "/a/clip.mp4.lut" never matters here, but keep it exact
    QStringList keys = replace.keys();
    std::sort(keys.begin(), keys.end(), [](const QString& a, const QString& b) { return a.size() > b.size(); });
    for (const QString& k : keys) text.replace(k, replace.value(k));
    return text;
}

void printFirstDifference(const QString& a, const QString& b)
{
    const QStringList x = a.split('\n'), y = b.split('\n');
    for (int i = 0; i < std::min(x.size(), y.size()); ++i)
        if (x[i] != y[i]) {
            std::printf("       line %d:\n         %s\n         %s\n", i + 1, qPrintable(x[i]), qPrintable(y[i]));
            return;
        }
}

// Every file path the project names that is not inside `dir` (a collected project unpacked there names none)
QStringList pathsOutside(ProjectData d, const QString& dir)
{
    QStringList out;
    ProjectRefs::forEach(d, [&](QString& path, ProjectRefs::Kind kind) {
        if (kind != ProjectRefs::Kind::WatchFolder && !path.startsWith(dir + '/')) out << path;
    });
    return out;
}

// Runs events until `done` (or `ms` passed)
bool waitFor(const std::function<bool()>& done, int ms = 10000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return done();
}

QStringList filesIn(const QString& dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) out << QDir(dir).relativeFilePath(it.next());
    out.sort();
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
    if (!Check::haveFfmpeg()) return Check::skip("no ffmpeg");
    const QString base = tmp.path();
    QDir().mkpath(base + "/a");
    QDir().mkpath(base + "/b");
    QDir().mkpath(base + "/looks");
    QDir().mkpath(base + "/proj");
    const QString clipA = Check::makeMedia(base + "/a/clip.mp4", {"-f", "lavfi", "-i", "testsrc=size=320x180:rate=25:d=2",
                                                                  "-f", "lavfi", "-i", "sine=f=440:d=2", "-shortest",
                                                                  "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac"});
    const QString clipB = Check::makeMedia(base + "/b/clip.mp4", {"-f", "lavfi", "-i", "color=c=red:size=320x180:rate=25:d=2",
                                                                  "-c:v", "libx264", "-pix_fmt", "yuv420p"});
    const QString unused = Check::makeMedia(base + "/a/unused.wav", {"-f", "lavfi", "-i", "sine=f=220:d=1"});
    if (!CHECK(!clipA.isEmpty() && !clipB.isEmpty() && !unused.isEmpty())) return Check::result();
    const QString photo = base + "/a/photo.png";
    {
        QImage img(64, 48, QImage::Format_RGB32);
        img.fill(Qt::blue);
        CHECK(img.save(photo));
    }
    const QString lut = base + "/looks/warm.cube";
    {
        QFile f(lut);
        f.open(QIODevice::WriteOnly);
        f.write("LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n");
    }
    const QString project = base + "/proj/trip.schneidi";
    run("new", {{"project", project}, {"fps", 25}, {"media", QJsonArray{clipA}}});
    run("import", {{"project", project}, {"files", QJsonArray{clipB, unused, photo}}});
    const QJsonObject edited =
        run("edit", {{"project", project},
                     {"ops", QString(R"([{"op":"append","media":"%1"},{"op":"append","media":"%2"},
                                         {"op":"append","media":"%3","duration":"2s"},
                                         {"op":"title","text":"Trip","at":0,"duration":"2s","track":"V2","font":"DejaVu Serif"}])")
                                 .arg(clipA, clipB, photo)}});
    CHECK(!edited.isEmpty());
    {
        ProjectData d = load(project);
        if (!CHECK(!d.timeline.video.isEmpty() && d.timeline.video[0].clips.size() == 3)) return Check::result();
        const int first = d.timeline.video[0].clips[0].id;
        CHECK(!run("edit", {{"project", project}, {"ops", QString(R"([{"op":"color","clips":[%1],"lut":"%2"}])").arg(first).arg(lut)}})
                   .isEmpty());
    }

    // ---- dry_run: size and count, nothing written ----
    const QString out = base + "/collected";
    const QJsonObject dry = run("collect", {{"project", project}, {"out", out}, {"dry_run", true}});
    CHECK_EQ(dry["files"].toInt(), 4); // two clips, the photo, the LUT (the unused sound stays out)
    CHECK(dry["mb"].toDouble() >= 0);
    CHECK_EQ(dry["pool_left_out"].toInt(), 1);
    CHECK(dry["fonts"].toArray().contains("DejaVu Serif"));
    CHECK(!QFileInfo::exists(out));

    // ---- Collect into a folder ----
    const QJsonObject r = run("collect", {{"project", project}, {"out", out}});
    CHECK_EQ(r["out"].toString(), out);
    CHECK_EQ(r["files"].toInt(), 4);
    CHECK(!r.contains("unreadable"));
    const QString collected = out + "/trip.schneidi";
    CHECK_EQ(r["project"].toString(), collected);
    CHECK_EQ(filesIn(out), (QStringList{"luts/warm.cube", "media/b/clip.mp4", "media/clip.mp4", "media/photo.png",
                                        "trip.schneidi"}));
    // No folder of this machine in the collected project: its paths are relative only (and the target's absolute
    // path never leaks into a project meant for someone else)
    {
        QFile f(collected);
        CHECK(f.open(QIODevice::ReadOnly));
        const QByteArray json = f.readAll();
        CHECK(!json.contains(base.toUtf8()));
        CHECK(json.contains("\"media/b/clip.mp4\""));
    }
    // No staging folder left next to it
    CHECK_EQ(QDir(base).entryList({"*.collecting"}, QDir::AllEntries | QDir::Hidden).size(), 0);
    // The equal names: the first clip (a/) keeps its place, b/'s goes into media/b/ - each copy has its own bytes
    CHECK_EQ(QFileInfo(out + "/media/clip.mp4").size(), QFileInfo(clipA).size());
    CHECK_EQ(QFileInfo(out + "/media/b/clip.mp4").size(), QFileInfo(clipB).size());

    // `info` equal but for the paths, also with the originals and the folder moved away (relative paths)
    QHash<QString, QString> moved{{clipA, out + "/media/clip.mp4"}, {clipB, out + "/media/b/clip.mp4"},
                                  {photo, out + "/media/photo.png"}, {lut, out + "/luts/warm.cube"}};
    // The unused sound left the pool: take it out of the original for the comparison
    {
        ProjectData d = load(project);
        QVector<MediaInfo> kept;
        for (const MediaInfo& m : d.media)
            if (m.path != unused) kept << m;
        d.media = kept;
        CHECK(ProjectFile::save(d, base + "/proj/trip-used.schneidi", nullptr));
    }
    // Where the copies will be once the folder moved too (the info of the original read while its files are there)
    const QString there = base + "/elsewhere/trip";
    QHash<QString, QString> toThere;
    for (auto it = moved.cbegin(); it != moved.cend(); ++it) toThere.insert(it.key(), QString(it.value()).replace(out, there));
    const QString beforeThere = infoText(base + "/proj/trip-used.schneidi", toThere);
    CHECK(QDir().rename(base + "/a", base + "/a-away"));
    CHECK(QDir().rename(base + "/b", base + "/b-away"));
    CHECK(QDir().rename(base + "/looks", base + "/looks-away"));
    QDir().mkpath(base + "/elsewhere");
    CHECK(QDir().rename(out, there));
    {
        const ProjectData d = load(there + "/trip.schneidi");
        CHECK(ProjectFile::missingMedia(d).isEmpty());
        bool lutFound = false;
        for (const Clip& c : d.timeline.video[0].clips)
            for (const EffectInstance& e : c.effects)
                for (const QVariant& v : e.params)
                    if (v.toString() == there + "/luts/warm.cube") lutFound = true;
        CHECK(lutFound);
    }
    const QString after = infoText(there + "/trip.schneidi");
    if (!CHECK(beforeThere == after)) printFirstDifference(beforeThere, after);
    CHECK(QDir().rename(base + "/a-away", base + "/a"));
    CHECK(QDir().rename(base + "/b-away", base + "/b"));
    CHECK(QDir().rename(base + "/looks-away", base + "/looks"));

    // ---- Never overwrites: the same target again gets a number; all = the unused pool item too ----
    QDir().mkpath(out); // taken by something else
    const QJsonObject again = run("collect", {{"project", project}, {"out", out}, {"all", true}});
    CHECK_EQ(again["out"].toString(), out + "-2");
    CHECK_EQ(again["files"].toInt(), 5);
    CHECK(QFileInfo::exists(out + "-2/media/unused.wav"));
    CHECK(QDir(out).isEmpty());
    // A name Windows cannot hold ("night: 1?.png" is fine on Linux): a portable one in the folder
    {
        const QString odd = base + "/a/night: 1?.png";
        QImage img(32, 32, QImage::Format_RGB32);
        img.fill(Qt::black);
        if (img.save(odd, "png")) {
            run("import", {{"project", project}, {"files", QJsonArray{odd}}});
            const QJsonObject p = run("collect", {{"project", project}, {"out", base + "/portable"}, {"all", true}});
            CHECK(QFileInfo::exists(base + "/portable/media/night_ 1_.png"));
            const ProjectData d = load(base + "/portable/trip.schneidi");
            bool found = false;
            for (const MediaInfo& m : d.media) found |= m.path == base + "/portable/media/night_ 1_.png";
            CHECK(found);
            run("edit", {{"project", project}, {"ops", QString(R"([{"op":"remove_media","media":"%1"}])").arg(odd)}});
        }
    }

    // ---- ZIP: unpacked elsewhere, the project opens with its media ----
    // A watch folder and a render job of this machine stay behind (review 27.11.: /home/… on the other computer)
    {
        ProjectData d = load(project);
        WatchFolder w;
        w.path = base;
        d.watchFolders << w;
        RenderJob j;
        j.path = base + "/out.mp4";
        d.renderQueue << j;
        QString err;
        CHECK(ProjectFile::save(d, project, &err));
    }
    const QJsonObject z = run("collect", {{"project", project}, {"out", base + "/trip.zip"}});
    CHECK(z["zip"].toBool());
    CHECK_EQ(z["out"].toString(), base + "/trip.zip");
    CHECK_EQ(z["project"].toString(), QString("trip/trip.schneidi"));
    {
        QString err;
        const auto entries = Zip::entries(base + "/trip.zip", &err);
        CHECK(entries && entries->size() == 5);
        const QString unpacked = base + "/unzipped";
        CHECK(Zip::extract(base + "/trip.zip", unpacked, {}, &err));
        const ProjectData d = load(unpacked + "/trip/trip.schneidi");
        CHECK(ProjectFile::missingMedia(d).isEmpty());
        CHECK_EQ(d.timeline.video[0].clips[1].mediaPath, unpacked + "/trip/media/b/clip.mp4");
        CHECK_EQ(pathsOutside(d, unpacked + "/trip"), QStringList());
        QFile f(unpacked + "/trip/trip.schneidi");
        CHECK(f.open(QIODevice::ReadOnly));
        CHECK(!f.readAll().contains(base.toUtf8())); // relative paths only in the ZIP's project too
        CHECK(d.watchFolders.isEmpty() && d.renderQueue.isEmpty());
        CHECK(!load(project).watchFolders.isEmpty()); // the original keeps them
    }
    // A relative path in a project file is relative to the project's folder, never to the working directory: a
    // file of the same name in the working directory is not taken
    {
        const QString cwdBefore = QDir::currentPath();
        QDir().mkpath(base + "/cwd/media/b");
        CHECK(QFile::copy(clipA, base + "/cwd/media/b/clip.mp4"));
        QDir::setCurrent(base + "/cwd");
        const ProjectData d = load(base + "/unzipped/trip/trip.schneidi");
        CHECK_EQ(d.timeline.video[0].clips[1].mediaPath, base + "/unzipped/trip/media/b/clip.mp4");
        QDir::setCurrent(cwdBefore);
        // Missing there too: an absolute path in the project's folder (offline), not a relative one
        CHECK(QDir().rename(base + "/unzipped/trip/media", base + "/unzipped/trip/media-away"));
        const ProjectData gone = load(base + "/unzipped/trip/trip.schneidi");
        CHECK_EQ(gone.timeline.video[0].clips[1].mediaPath, base + "/unzipped/trip/media/b/clip.mp4");
        CHECK(!ProjectFile::missingMedia(gone).isEmpty());
        CHECK(QDir().rename(base + "/unzipped/trip/media-away", base + "/unzipped/trip/media"));
    }
    // A folder named like the ZIP is there already (an older collect; here with the red clip under the first clip's
    // name): the ZIP takes a free name whose folder is free too (unpacked there it never mixes into that folder), and
    // target() says that the folder is what is taken
    {
        QDir().mkpath(base + "/again/media");
        CHECK(QFile::copy(clipB, base + "/again/media/clip.mp4"));
        const QJsonObject dry = run("collect", {{"project", project}, {"out", base + "/again.zip"}, {"dry_run", true}});
        CHECK_EQ(dry["out"].toString(), base + "/again-2.zip");
        const QJsonObject za = run("collect", {{"project", project}, {"out", base + "/again.zip"}});
        CHECK_EQ(za["out"].toString(), base + "/again-2.zip");
        CHECK_EQ(za["project"].toString(), QString("again-2/trip.schneidi"));
        QString err;
        const QString unpacked = base + "/unzipped-again";
        CHECK(Zip::extract(base + "/again-2.zip", unpacked, {}, &err));
        const ProjectData d = load(unpacked + "/again-2/trip.schneidi");
        CHECK(ProjectFile::missingMedia(d).isEmpty());
        CHECK_EQ(pathsOutside(d, unpacked + "/again-2"), QStringList());
        CHECK_EQ(d.timeline.video[0].clips[0].mediaPath, unpacked + "/again-2/media/clip.mp4");
        // The folder's name is the ZIP's, not the project's
        CHECK_EQ(ProjectCollect::zipFolderName(base + "/Trip (collected).zip"), QString("Trip (collected)"));
        CHECK_EQ(ProjectCollect::freeZipName(base + "/again.zip"), base + "/again-3.zip");
        const ProjectCollect::Target t = ProjectCollect::target(base + "/again", true);
        CHECK_EQ(t.path, base + "/again-3.zip");
        CHECK_EQ(t.taken, base + "/again"); // the folder, not a ZIP (none called again.zip exists)
        CHECK(!t.renamed);
        CHECK_EQ(ProjectCollect::target(base + "/again-2.zip", true).taken, base + "/again-2.zip");
        CHECK(ProjectCollect::target(base + "/fresh.zip", true).taken.isEmpty());
        CHECK_EQ(dry["taken"].toString(), base + "/again");
    }
    // Names Windows cannot hold: the ZIP's and the folder's own name made portable too (moved there, they must open)
    {
        const ProjectCollect::Target zt = ProjectCollect::target(base + "/odd: name?.zip", true);
        CHECK_EQ(zt.path, base + "/odd_ name_.zip");
        CHECK(zt.renamed);
        CHECK_EQ(ProjectCollect::target(base + "/odd <dir>", false).path, base + "/odd _dir_");
        const QJsonObject oz = run("collect", {{"project", project}, {"out", base + "/odd: name?.zip"}});
        CHECK_EQ(oz["out"].toString(), base + "/odd_ name_.zip");
        CHECK(!QFileInfo::exists(base + "/odd: name?.zip"));
    }
    // A target where nothing can be made: said before (target, dry_run), not only by the failure
    {
        const QString ro = base + "/readonly";
        QDir().mkpath(ro);
        if (QFile::setPermissions(ro, QFileDevice::ReadOwner | QFileDevice::ExeOwner) && !QFileInfo(ro).isWritable()) {
            CHECK_EQ(ProjectCollect::target(ro + "/x/y", false).notWritable, ro);
            const Cli::Command* cmd = Cli::find("collect");
            Cli::Context ctx;
            QString code;
            try {
                Cli::execute(*cmd, Cli::normalize(*cmd, {{"project", project}, {"out", ro + "/x"}, {"dry_run", true}}), ctx);
            } catch (const Cli::Error& e) {
                code = e.code;
            }
            CHECK_EQ(code, QString("WRITE_FAILED"));
        } else {
            std::printf("       (read-only folder not testable here: running as root)\n");
        }
        QFile::setPermissions(ro, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        CHECK(ProjectCollect::target(ro + "/x", false).notWritable.isEmpty());
    }
    // zip:true on a name without .zip
    const QJsonObject z2 = run("collect", {{"project", project}, {"out", base + "/trip"}, {"zip", true}});
    CHECK_EQ(z2["out"].toString(), base + "/trip-2.zip");

    // ---- An unreadable file: reported, the rest collected, the project keeps its old path ----
    if (QFile::setPermissions(photo, QFileDevice::Permissions{}) && !QFile(photo).open(QIODevice::ReadOnly)) {
        const QJsonObject u = run("collect", {{"project", project}, {"out", base + "/partial"}});
        CHECK_EQ(u["files"].toInt(), 3);
        CHECK(u["unreadable"].toArray().contains(photo));
        const ProjectData d = load(base + "/partial/trip.schneidi");
        CHECK_EQ(d.timeline.video[0].clips[2].mediaPath, photo);
        CHECK(QFileInfo::exists(base + "/partial/media/b/clip.mp4"));
        // ZIP likewise
        const QJsonObject uz = run("collect", {{"project", project}, {"out", base + "/partial.zip"}});
        CHECK(uz["unreadable"].toArray().contains(photo));
        CHECK_EQ(uz["files"].toInt(), 3);
        QFile::setPermissions(photo, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    } else {
        std::printf("       (unreadable file not testable here: running as root)\n");
        QFile::setPermissions(photo, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    }

    // ---- ZIP: a file that breaks off while it is packed (a drive gone) fails the collect: no ZIP with a part of it ----
    {
        const QString big = base + "/b/big.bin";
        {
            QFile f(big);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(300000, 'x'));
        }
        ProjectData d;
        MediaInfo m;
        m.path = big;
        m.name = "big.bin";
        d.media << m;
        ProjectCollect::Options o;
        o.zip = true;
        o.allPool = true;
        ProjectCollect::Result res;
        QString err, code;
        bool cut = false;
        const bool ok = ProjectCollect::collect(d, "broken", base + "/broken.zip", o, &res, &err, &code,
                                                [&](qint64 done, qint64) {
                                                    if (done > 0 && !cut) cut = QFile::resize(big, done); // after its first part
                                                    return true;
                                                });
        CHECK(cut);
        CHECK(!ok);
        CHECK_EQ(code, QString("READ_FAILED"));
        CHECK(err.contains(big));
        CHECK(!QFileInfo::exists(base + "/broken.zip"));
        CHECK_EQ(QDir(base).entryList({".broken*"}, QDir::AllEntries | QDir::Hidden).size(), 0);
        QFile::remove(big);
    }

    // A folder copy that ends early is reported as unreadable too; no truncated media is kept as a successful copy.
    {
        const QString big = base + "/b/shrinking.bin";
        {
            QFile f(big);
            CHECK(f.open(QIODevice::WriteOnly));
            CHECK_EQ(f.write(QByteArray(8 << 20, 'x')), qint64(8 << 20));
        }
        ProjectData d;
        MediaInfo m;
        m.path = big;
        d.media << m;
        ProjectCollect::Options o;
        o.allPool = true;
        ProjectCollect::Result res;
        QString err;
        bool cut = false;
        CHECK(ProjectCollect::collect(d, "partial", base + "/shrinking", o, &res, &err, nullptr,
                                      [&](qint64 done, qint64) {
                                          if (done > 0 && !cut) cut = QFile::resize(big, done);
                                          return true;
                                      }));
        CHECK(cut);
        CHECK_EQ(res.copied, 0);
        CHECK_EQ(res.bytes, qint64(0));
        CHECK_EQ(res.unreadable, QStringList{big});
        CHECK(!res.moved.contains(big));
        CHECK(!QFileInfo::exists(res.path + "/media/shrinking.bin"));
        CHECK_EQ(load(res.project).media.value(0).path, big);
        QFile::remove(big);
    }

    // ---- Cancel: nothing left behind (folder and ZIP) ----
    {
        const ProjectData d = load(project);
        for (bool zip : {false, true}) {
            ProjectCollect::Options o;
            o.zip = zip;
            ProjectCollect::Result res;
            QString err, code;
            int calls = 0;
            const bool ok = ProjectCollect::collect(d, "trip", base + "/canceled", o, &res, &err, &code,
                                                    [&](qint64, qint64) { return ++calls < 2; });
            CHECK(!ok);
            CHECK_EQ(code, QString("CANCELED"));
            CHECK(!QFileInfo::exists(base + "/canceled"));
            CHECK(!QFileInfo::exists(base + "/canceled.zip"));
            CHECK_EQ(QDir(base).entryList({".canceled*"}, QDir::AllEntries | QDir::Hidden).size(), 0);
        }
    }
    // ---- The dialog: files counted and the target looked at off the GUI thread, typing debounced, old answers dropped ----
    {
        const ProjectData d = load(project);
        CollectDialog dlg(d, "trip-dialog", base);
        auto* text = dlg.findChild<QLabel*>("collect_size");
        auto* path = dlg.findChild<QLineEdit*>("path");
        auto* box = dlg.findChild<QDialogButtonBox*>();
        if (CHECK(text && path && box)) {
            QPushButton* ok = box->button(QDialogButtonBox::Ok);
            const QString fresh = base + "/dialog-fresh", taken = base + "/again"; // "again" exists (above)
            const auto takenLine = [](const QString& name) {
                return T("%1 gibt es schon: der neue Ordner heißt %2.").arg(name, QString()).section(':', 0, 0) + ':';
            };
            path->setText(fresh);
            CHECK(!ok->isEnabled()); // nothing known yet for this text: never a Collect on a stale answer
            CHECK(waitFor([&] { return ok->isEnabled(); }));
            CHECK(text->text().contains(T("%1 Dateien, %2").arg(4).section(',', 0, 0)));
            CHECK(!text->text().contains(takenLine("dialog-fresh")));
            path->setText(taken);
            CHECK(!ok->isEnabled());
            CHECK(waitFor([&] { return ok->isEnabled(); }));
            CHECK(text->text().contains(takenLine("again")));
            // Two texts in a row: only the last one is looked at and shown
            path->setText(taken);
            path->setText(fresh);
            CHECK(waitFor([&] { return ok->isEnabled(); }));
            CHECK(!text->text().contains(takenLine("again")));
            CHECK_EQ(dlg.path(), fresh);
        }
    }

    // ---- Fonts: those of the titles and those the project's brand kit names (no files: to install there) ----
    {
        ProjectData d = load(project);
        BrandKit kit;
        kit.fonts = {"Brand Heading", " Sans", "Brand Body"};
        d.brand = kit;
        const QStringList fonts = ProjectCollect::plan(d).fonts;
        CHECK(fonts.contains("DejaVu Serif"));
        CHECK(fonts.contains("Brand Heading"));
        CHECK(fonts.contains("Brand Body"));
        CHECK(!fonts.contains("Sans") && !fonts.contains(" Sans"));
    }

    // ---- ZIP limits (no ZIP64), refused before anything is written: sizes given, no 4 GB file needed ----
    {
        QString code;
        CHECK(ProjectCollect::fitsZip(qint64(4000) << 20, 65533, &code));
        CHECK(!ProjectCollect::fitsZip(qint64(4) << 30, 10, &code));
        CHECK_EQ(code, QString("TOO_BIG"));
        CHECK(!ProjectCollect::fitsZip(1000, 65534, &code)); // with the project: reserved ZIP64 count 65535
        CHECK_EQ(code, QString("TOO_MANY_FILES"));
        // collect itself: 65534 (empty, unused) pool items with all:true
        const QString many = base + "/many";
        QDir().mkpath(many);
        ProjectData d;
        for (int i = 0; i < 65534; ++i) {
            const QString f = QString("%1/%2.png").arg(many).arg(i);
            QFile(f).open(QIODevice::WriteOnly);
            MediaInfo m;
            m.path = f;
            d.media << m;
        }
        ProjectCollect::Options o;
        o.zip = true;
        o.allPool = true;
        ProjectCollect::Result res;
        QString err;
        code.clear();
        CHECK(!ProjectCollect::collect(d, "many", base + "/many.zip", o, &res, &err, &code));
        CHECK_EQ(code, QString("TOO_MANY_FILES"));
        CHECK(!QFileInfo::exists(base + "/many.zip"));
        CHECK_EQ(QDir(base).entryList({".many*"}, QDir::AllEntries | QDir::Hidden).size(), 0);
        QDir(many).removeRecursively();
    }
    // Writer and reader agree at the count boundary; the reserved count is rejected before touching the destination.
    {
        const QString empty = base + "/empty.bin", zip = base + "/count-limit.zip";
        CHECK(QFile(empty).open(QIODevice::WriteOnly));
        QVector<Zip::Source> files;
        for (int i = 0; i < 65534; ++i) files << Zip::Source{QString::number(i), empty};
        QString err;
        CHECK(Zip::write(zip, files, &err));
        const auto entries = Zip::entries(zip, &err);
        CHECK(entries && entries->size() == 65534);
        const qint64 size = QFileInfo(zip).size();
        files << Zip::Source{"one-too-many", empty};
        CHECK(!Zip::write(zip, files, &err));
        CHECK_EQ(QFileInfo(zip).size(), size);
        CHECK(Zip::entries(zip, &err).has_value());
    }
    // zip:false and an out ending in .zip contradict each other
    {
        const Cli::Command* cmd = Cli::find("collect");
        Cli::Context ctx;
        QString code;
        try {
            Cli::execute(*cmd, Cli::normalize(*cmd, {{"project", project}, {"out", base + "/nozip.zip"}, {"zip", false}}), ctx);
        } catch (const Cli::Error& e) {
            code = e.code;
        }
        CHECK_EQ(code, QString("BAD_ARGUMENT"));
        CHECK(!QFileInfo::exists(base + "/nozip.zip"));
    }
    // freeName
    CHECK_EQ(ProjectCollect::freeName(base + "/nothing.zip", false), base + "/nothing.zip");
    CHECK_EQ(ProjectCollect::freeName(base + "/trip.zip", false), base + "/trip-3.zip");
    return Check::result();
}
