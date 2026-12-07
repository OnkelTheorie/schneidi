// SPDX-License-Identifier: AGPL-3.0-only
// Test project file: save a project with all features -> load -> save gives the same file, and
// all values come back unchanged (also fields that would be lost on the first save).
// Also: moved project folder (relative paths), invalid/too new files, save error paths, content fingerprints.
#include "check.h"
#include "timeline_guard.h"

#include "core/EffectRegistry.h"
#include "core/Interchange.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Retime.h"
#include "core/I18n.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"

#include <climits>
#include <cstdio>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

// Field-by-field comparison (prints the first difference), so values that are not saved at all stand out too
QString diffClip(const Clip& a, const Clip& b)
{
#define D(f) if (!(a.f == b.f)) return QString("Clip %1: " #f).arg(a.id)
    D(id); D(kind); D(mediaPath); D(start); D(in); D(out); D(linkId); D(volumeDb); D(pan); D(enabled);
    D(transIn); D(transOut); D(fadeIn); D(fadeOut); D(effects); D(keys); D(speed); D(reverse); D(freeze); D(freezeFrame); D(keepPitch);
    if (a.transIn > 0) D(transInStyle);
    if (a.transOut > 0) D(transOutStyle);
    D(transform.zoomX); D(transform.zoomY); D(transform.posX); D(transform.posY); D(transform.rotation);
    D(transform.cropLeft); D(transform.cropRight); D(transform.cropTop); D(transform.cropBottom);
    D(transform.opacity); D(transform.transformOn); D(transform.cropOn); D(transform.compositeOn);
    if (a.isTitle()) {
        D(title.text); D(title.font); D(title.size); D(title.color); D(title.bold); D(title.italic); D(title.align);
        D(title.posX); D(title.posY); D(title.outlineOn); D(title.outlineColor); D(title.outlineWidth);
        D(title.boxOn); D(title.boxColor); D(title.boxPad);
    }
#undef D
    return {};
}

QString diffData(const ProjectData& a, const ProjectData& b)
{
    if (a.format != b.format) return "format";
    if (a.playhead != b.playhead) return "playhead";
    if (a.views != b.views) return "views";
    if (a.lastClipId != b.lastClipId || a.lastLinkId != b.lastLinkId) return "lastClipId/lastLinkId";
    if (a.media.size() != b.media.size()) return "media.size";
    for (int i = 0; i < a.media.size(); ++i) {
        const MediaInfo &x = a.media[i], &y = b.media[i];
        if (x.path != y.path || x.name != y.name || x.length != y.length || x.hasVideo != y.hasVideo
            || x.hasAudio != y.hasAudio || x.isImage != y.isImage || x.markIn != y.markIn || x.markOut != y.markOut)
            return "media " + x.name;
    }
    const Timeline &s = a.timeline, &t = b.timeline;
    if (s.markers != t.markers || s.markIn != t.markIn || s.markOut != t.markOut || s.masterVolumeDb != t.masterVolumeDb)
        return "timeline (Marker/In/Out/Master)";
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        if (s.tracks(k).size() != t.tracks(k).size()) return "Spuranzahl";
        for (int i = 0; i < s.tracks(k).size(); ++i) {
            const Track &x = s.tracks(k)[i], &y = t.tracks(k)[i];
            const QString n = trackShortName({k, i});
            if (x.kind != y.kind || x.name != y.name || x.color != y.color || x.locked != y.locked || x.muted != y.muted
                || x.hidden != y.hidden || x.volumeDb != y.volumeDb || x.pan != y.pan || x.solo != y.solo)
                return "Spur " + n;
            if (x.clips.size() != y.clips.size()) return "Clipanzahl " + n;
            for (int j = 0; j < x.clips.size(); ++j)
                if (QString d = diffClip(x.clips[j], y.clips[j]); !d.isEmpty()) return n + " " + d;
        }
    }
    return {};
}

Clip mk(int id, const QString& path, int start, int in, int out, int link = 0)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = in;
    c.out = out;
    c.linkId = link;
    return c;
}

// Project with as many features as possible (values deliberately awkward so that rounding stands out)
ProjectData fullProject(const QString& dir)
{
    const QString a = dir + "/medien/a.mp4", b = dir + "/medien/b.mov", m = dir + "/medien/musik.wav",
                  still = dir + "/medien/bild.png";
    ProjectData d;
    d.format.width = 1080;
    d.format.height = 1920;
    d.format.rate = {30000, 1001};
    d.playhead = 1234;
    d.views = {SavedView{0, 2.5, 120.5, 30, 1234}, SavedView{7, 0.25, 0, 0, 50}}; // zoom per timeline
    d.media = {MediaInfo{a, "a.mp4", 500, true, true, false, 10, 200},
               MediaInfo{b, "b.mov", 300, true, true, false, -1, 99},
               MediaInfo{m, "musik.wav", 900, false, true, false, 5, -1},
               MediaInfo{still, "bild.png", 0, true, false, true}};

    Timeline& tl = d.timeline;
    TimelineOps::ensureTracks(tl, TrackKind::Video, 3);
    TimelineOps::ensureTracks(tl, TrackKind::Audio, 3);

    // V1: a | b with dissolve (wipe with border/softness, Start on Edit), fades, transform, effects, keyframes
    Clip v1 = mk(1, a, 0, 10, 209, 1);
    v1.transIn = 13;
    v1.transInStyle.type = TransitionType::DipToColor;
    v1.transInStyle.color = QColor("#336699");
    v1.transOut = 25;
    v1.transOutStyle.type = TransitionType::WipeLeft;
    v1.transOutStyle.align = TransitionAlign::Start;
    v1.transOutStyle.softness = 37.5;
    v1.transOutStyle.border = 4.25;
    v1.transOutStyle.borderColor = QColor("#ff8800");
    v1.fadeIn = 7;
    v1.transform.zoomX = 1.37;
    v1.transform.zoomY = 0.81;
    v1.transform.posX = -120.5;
    v1.transform.posY = 33.25;
    v1.transform.rotation = 12.345;
    v1.transform.cropLeft = 10;
    v1.transform.cropBottom = 22.5;
    v1.transform.opacity = 64.2;
    v1.transform.cropOn = false;
    EffectRegistry::add(v1, "color");
    EffectRegistry::instance(v1, "color")->params["temperature"] = 42.5;
    EffectRegistry::instance(v1, "color")->params["saturation"] = -17.0;
    EffectRegistry::add(v1, "blur");
    v1.effects[1].enabled = false;
    Keys::setKey(v1, AnimParam::Opacity, 10, 0);
    Keys::setKey(v1, AnimParam::Opacity, 40, 100);
    Keys::setKey(v1, AnimParam::PosX, 20, -300.75);
    Keys::setKey(v1, AnimParam::PosX, 90, 300);
    Keys::setKey(v1, AnimParam::FxTemp, 50, -80);
    Keys::setKey(v1, AnimParam::FxTemp, 120, 80);
    Keys::setEase(v1, {40}, KeyEase::EaseInOut);
    Keys::setEase(v1, {90}, KeyEase::EaseOut);
    Keys::setKey(v1, AnimParam::ZoomX, 5, 1.0);
    Keys::setKey(v1, AnimParam::ZoomX, 60, 2.5);
    Keys::setEase(v1, {5}, KeyEase::Bezier, {AnimParam::ZoomX});
    Keys::setHandle(v1.keys[AnimParam::ZoomX], 0, true, 12.25, 0.875, true); // Bezier handles
    Clip v2 = mk(2, b, 200, 50, 149, 2);
    v2.transIn = 25;
    v2.transInStyle = v1.transOutStyle;
    v2.fadeOut = 30;
    v2.speed = 0.5;
    v2.keepPitch = false;
    Clip frozen = mk(3, b, 400, 20, 79);
    frozen.freeze = true;
    frozen.freezeFrame = 30;
    frozen.enabled = false;
    Clip rev = mk(4, a, 500, 0, 99);
    rev.reverse = true;
    rev.speed = 2.0;
    Clip img = mk(5, still, 620, 0, 124);
    img.transform.transformOn = false; // only switch changed, values neutral
    tl.video[0].clips << v1 << v2 << frozen << rev << img;

    // V2: title with all style values, keyframes on size/color, fade out via color
    Clip t = mk(6, {}, 30, -20, 129);
    t.kind = ClipKind::Title;
    t.title.text = "Zeile 1\nZeile \"2\" – äöü ß";
    t.title.font = "DejaVu Serif";
    t.title.size = 96.5;
    t.title.color = QColor(250, 200, 10, 180);
    t.title.bold = true;
    t.title.italic = true;
    t.title.align = 2;
    t.title.posX = -400;
    t.title.posY = 512.25;
    t.title.outlineOn = true;
    t.title.outlineColor = QColor("#102030");
    t.title.outlineWidth = 6.5;
    t.title.boxOn = true;
    t.title.boxColor = QColor(0, 0, 0, 90);
    t.title.boxPad = 31;
    t.transOut = 15;
    t.transOutStyle.type = TransitionType::CrossDissolve;
    t.transOutStyle.align = TransitionAlign::End;
    Keys::setKey(t, AnimParam::TitleSize, 0, 40);
    Keys::setKey(t, AnimParam::TitleSize, 60, 120);
    Keys::setKey(t, AnimParam::TitleColor, 10, Keys::fromColor(QColor(255, 0, 0, 200)));
    Keys::setKey(t, AnimParam::TitleColor, 80, Keys::fromColor(QColor(0, 0, 255)));
    EffectRegistry::add(t, "blur");
    EffectRegistry::instance(t, "blur")->params["strength"] = 12.75;
    tl.video[1].clips << t;
    tl.video[1].name = "Titel & Grafik";
    tl.video[1].color = "violet";
    tl.video[1].locked = true;
    tl.video[2].hidden = true;
    tl.video[2].color = "orange";

    // A1: partner of v1/v2 with volume, pan, keyframes, audio transition
    Clip a1 = mk(11, a, 0, 10, 209, 1);
    a1.volumeDb = -7.5;
    a1.pan = 33.3;
    a1.transOut = 25;
    a1.transOutStyle.audio = AudioCurve::Minus3dB;
    Keys::setKey(a1, AnimParam::Volume, 0, -60);
    Keys::setKey(a1, AnimParam::Volume, 24, 0);
    Keys::setKey(a1, AnimParam::Pan, 100, -50);
    Clip a2 = mk(12, b, 200, 50, 149, 2);
    a2.transIn = 25;
    a2.transInStyle.audio = AudioCurve::Minus3dB;
    a2.speed = 0.5;
    a2.keepPitch = false;
    tl.audio[0].clips << a1 << a2;
    tl.audio[0].muted = true;
    tl.audio[0].volumeDb = -3.25;
    tl.audio[0].pan = -20;
    // A2: music, locked, named, solo, with fades
    Clip mu = mk(21, m, 0, 5, 804);
    mu.fadeIn = 50;
    mu.fadeOut = 75;
    mu.transIn = 20;
    mu.transInStyle.audio = AudioCurve::Zero;
    tl.audio[1].clips << mu;
    tl.audio[1].name = "Musik";
    tl.audio[1].color = "green";
    tl.audio[1].locked = true;
    tl.audio[1].solo = true;
    tl.audio[2].name = "Leer";

    tl.markers = {0, 77, 300, 1500};
    tl.markIn = 25;
    tl.markOut = 777;
    tl.masterVolumeDb = -1.5;
    d.lastClipId = 40;
    d.lastLinkId = 9;
    return d;
}

} // namespace

// Backup copies: old state lands in the backup folder, same state not twice, only the newest remain
void testBackups(const QString& dir)
{
    QDir(ProjectFile::backupDir({})).removeRecursively(); // test mode path, leftovers of earlier runs
    const QString path = dir + "/backup-test.schneidi";
    CHECK(ProjectFile::backup(path).isEmpty()); // never saved yet
    ProjectData d;
    QString err;
    QStringList states;
    for (int i = 0; i < 6; ++i) {
        d.playhead = i;
        const QString copy = ProjectFile::backup(path, 4);
        CHECK_EQ(copy.isEmpty(), i == 0);
        CHECK(ProjectFile::save(d, path, &err));
        QFile f(path);
        CHECK(f.open(QIODevice::ReadOnly));
        states << f.readAll();
    }
    CHECK(ProjectFile::backup(path, 4).isEmpty() == false); // state 5 is not backed up yet
    CHECK(ProjectFile::backup(path, 4).isEmpty());          // now it is -> no duplicate
    const QDir bdir(ProjectFile::backupDir(path));
    const QStringList files = bdir.entryList({"*.schneidi"}, QDir::Files, QDir::Name);
    CHECK_EQ(files.size(), 4);
    // The four newest states 2..5 in chronological order
    for (int i = 0; i < files.size() && i < 4; ++i) {
        QFile f(bdir.filePath(files[i]));
        CHECK(f.open(QIODevice::ReadOnly));
        // The state byte for byte, with the project it is a copy of as the first key
        const QByteArray copy = f.readAll(), state = states[2 + i].toUtf8();
        CHECK(copy.startsWith("{\"backupOf\":"));
        CHECK(copy.contains(QFileInfo(path).absoluteFilePath().toUtf8()));
        CHECK(copy.endsWith(state.mid(state.indexOf('{') + 1)));
    }
    // A collected project stores its paths relative ("media/a.mp4"): a backup copy of it still finds them beside the
    // project, not in the backups folder (review 27.11.: offline media, and `restore` saved the wrong paths)
    {
        const QString rel = dir + "/collected/rel.schneidi";
        QDir().mkpath(dir + "/collected/media");
        ProjectData r;
        MediaInfo m;
        m.path = dir + "/collected/media/a.mp4";
        m.name = "a.mp4";
        r.media << m;
        CHECK(ProjectFile::save(r, rel, &err));
        QFile f(rel);
        CHECK(f.open(QIODevice::ReadOnly));
        QByteArray json = f.readAll();
        f.close();
        json.replace((QDir(dir).absolutePath() + "/collected/").toUtf8(), QByteArray());
        CHECK(json.contains("\"media/a.mp4\""));
        CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(json) == json.size());
        f.close();
        const QString copy = ProjectFile::backup(rel);
        if (CHECK(!copy.isEmpty())) {
            ProjectData back;
            CHECK(ProjectFile::load(copy, &back, &err));
            if (CHECK_EQ(back.media.size(), 1))
                CHECK_EQ(back.media[0].path, QDir::cleanPath(QDir(dir).absolutePath() + "/collected/media/a.mp4"));
        }
    }
    // Clock change (autumn: clock jumps back) -> new copy has an "earlier" name; it stays anyway,
    // the oldest is cleared away
    {
        QFile late(bdir.filePath("2099-01-01 00-00-00-000.schneidi")); // name "from the future", content old
        CHECK(late.open(QIODevice::WriteOnly) && late.write("alt") == 3);
        late.flush();
        CHECK(late.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
        late.close();
        d.playhead = 99;
        CHECK(ProjectFile::save(d, path, &err));
        CHECK(!ProjectFile::backup(path, 4).isEmpty());
        CHECK(!QFileInfo::exists(bdir.filePath("2099-01-01 00-00-00-000.schneidi"))); // oldest by time
        CHECK_EQ(bdir.entryList({"*.schneidi"}, QDir::Files).size(), 4);
    }
#ifdef Q_OS_UNIX
    // A device among the backups (or named as the project): it was read until memory ran out (`backups`, every
    // save compares with the newest copy). A link is no backup copy; reading stops at 256 MB.
    if (QFileInfo::exists("/dev/zero")) {
        const QString link = bdir.filePath("2100-01-01 00-00-00-000.schneidi");
        if (CHECK(QFile::link("/dev/zero", link))) {
            CHECK_EQ(ProjectFile::backups(path).size(), qsizetype(4));
            CHECK(!ProjectFile::backups(path).contains(link));
            d.playhead = 100;
            CHECK(ProjectFile::save(d, path, &err));
            CHECK(!ProjectFile::backup(path, 4).isEmpty());
            QFile::remove(link);
        }
        ProjectData z;
        CHECK(!ProjectFile::load("/dev/zero", &z, &err) && !err.isEmpty());
    }
#endif
    // project of the same name in another folder: own backup folder
    CHECK(ProjectFile::backupDir(path) != ProjectFile::backupDir(dir + "/medien/backup-test.schneidi"));
    QDir(ProjectFile::backupDir({})).removeRecursively();
}

// A project moved before its media (copied to another machine, the media folder still on its way): a save while the
// files are missing keeps the relative paths as read, so the media found next to the project later are linked again.
// Computed from the stale absolute path they pointed back to the old folder ("../a/media/x.mp4"; across OSes
// "../home/a/..." or "C:/x/...") and the project lost its media for good.
void testMovedBeforeMedia(const QString& root)
{
    const QString a = root + "/moved-a", b = root + "/moved-b", hold = root + "/moved-hold";
    QDir().mkpath(a + "/media");
    QDir().mkpath(a + "/rec");
    QDir().mkpath(b);
    QFile x(a + "/media/x.mp4");
    CHECK(x.open(QIODevice::WriteOnly) && x.write("x") == 1);
    x.close();
    ProjectData d;
    d.media << MediaInfo{a + "/media/x.mp4", "x.mp4", 50, true, true};
    d.timeline.video.resize(1);
    d.timeline.audio.resize(1);
    d.timeline.video[0].clips << mk(1, a + "/media/x.mp4", 0, 0, 49);
    WatchFolder w;
    w.path = a + "/rec";
    d.watchFolders << w;
    QString err;
    CHECK(ProjectFile::save(d, a + "/p.schneidi", &err));
    CHECK(QFile::copy(a + "/p.schneidi", b + "/p.schneidi"));
    CHECK(QDir().rename(a, hold)); // the old place is gone; the media are not next to the copy yet

    ProjectData loaded;
    CHECK(ProjectFile::load(b + "/p.schneidi", &loaded, &err));
    CHECK_EQ(ProjectFile::missingMedia(loaded).size(), 1);
    Project p;
    p.load(loaded);
    CHECK(ProjectFile::save(p.data(), b + "/p.schneidi", &err)); // any save while missing (a CLI edit saves at once)
    const QJsonObject o = QJsonDocument::fromJson([&] {
        QFile f(b + "/p.schneidi");
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }()).object();
    CHECK_EQ(o["media"].toArray()[0].toObject()["relPath"].toString(), QString("media/x.mp4"));
    CHECK_EQ(o["watchFolders"].toArray()[0].toObject()["relPath"].toString(), QString("rec"));

    CHECK(QDir().rename(hold + "/media", b + "/media")); // the media arrive next to the project
    CHECK(QDir().rename(hold + "/rec", b + "/rec"));
    ProjectData again;
    CHECK(ProjectFile::load(b + "/p.schneidi", &again, &err));
    CHECK(ProjectFile::missingMedia(again).isEmpty());
    CHECK_EQ(again.media.value(0).path, b + "/media/x.mp4");
    CHECK_EQ(again.timeline.video.value(0).clips.value(0).mediaPath, b + "/media/x.mp4");
    CHECK_EQ(again.watchFolders.value(0).path, b + "/rec");
    // Found again, the path is computed from the file as always
    CHECK(ProjectFile::save(again, root + "/p-elsewhere.schneidi", &err));
    QFile f(root + "/p-elsewhere.schneidi");
    CHECK(f.open(QIODevice::ReadOnly));
    CHECK(f.readAll().contains("\"relPath\": \"moved-b/media/x.mp4\""));
}

// A CLI/MCP edit of a closed project loads it into a Project and saves Project::data(): the saved views (zoom, scroll,
// playhead per timeline) and the playhead stay as they were (they were dropped: the app opened zoomed to fit at 0)
void testViewsKept(const QString& dir)
{
    ProjectData d;
    d.timeline.video.resize(1);
    d.timeline.audio.resize(1);
    Sequence seq;
    seq.id = 1;
    seq.name = "Timeline 1";
    seq.timeline = d.timeline;
    d.sequences << seq;
    d.currentSequence = 1;
    d.playhead = 123;
    d.views << SavedView{1, 2.5, 40, 12, 123} << SavedView{7, 1.5, 0, 0, 5}; // 7: a timeline that is gone
    const QString path = dir + "/views.schneidi";
    QString err;
    CHECK(ProjectFile::save(d, path, &err));
    ProjectData loaded;
    CHECK(ProjectFile::load(path, &loaded, &err));
    Project p;
    p.load(loaded);
    const ProjectData back = p.data();
    CHECK_EQ(back.playhead, 123);
    if (CHECK_EQ(back.views.size(), 1)) CHECK(back.views[0] == (SavedView{1, 2.5, 40, 12, 123}));
}

// The write lock: an old lock of a running holder stays taken (a long CLI session), the lock of a process
// that is gone is taken over
void testLock(const QString& dir)
{
    const QString path = dir + "/lock-test.schneidi";
    {
        const auto held = ProjectFile::lock(path, 0);
        if (!CHECK(held)) return;
        {
            QFile f(held->fileName()); // Windows: the holder keeps it closed for writing; age stays as is
            if (f.open(QIODevice::ReadWrite))
                CHECK(f.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
        }
        CHECK(!ProjectFile::lock(path, 0)); // one hour old, but its holder still runs
        CHECK(QFileInfo::exists(held->fileName()));
    }
    // Left behind by a crashed process: free. The lock as QLockFile writes it here (host and app name exactly as it
    // spells them - on Windows the host name's case differs from QSysInfo's), only another process id
    QString lockFile;
    QList<QByteArray> lines;
    {
        const auto l = ProjectFile::lock(path, 0);
        if (!CHECK(l)) return;
        lockFile = l->fileName();
        qint64 pid = 0;
        QString host, app;
        CHECK(l->getLockInfo(&pid, &host, &app));
        CHECK_EQ(pid, QCoreApplication::applicationPid());
        QFile f(lockFile);
        if (f.open(QIODevice::ReadOnly)) lines = f.readAll().split('\n');
        if (!CHECK(!lines.isEmpty() && lines[0] == QByteArray::number(pid))) return;
    }
    {
        lines[0] = QByteArray::number(0x7ffffff0);
        QFile f(lockFile);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write(lines.join('\n'));
    }
    CHECK(ProjectFile::lock(path, 0) != nullptr);

    // One lock per file, not per spelling of its path: the project reached through a symlinked folder
    // (~/Videos -> another disk), saved there while saved here, must find the same lock taken
    const QString real = dir + "/lock-real", link = dir + "/lock-link";
    QDir().mkpath(real);
    if (QFile::link(real, link) && QFileInfo(link).isSymLink()) {
        const auto held = ProjectFile::lock(real + "/p.schneidi", 0);
        CHECK(held);
        CHECK(!ProjectFile::lock(link + "/p.schneidi", 0)); // the file not there yet: its folder resolved
        QFile f(real + "/p.schneidi");
        CHECK(f.open(QIODevice::WriteOnly));
        f.close();
        CHECK(!ProjectFile::lock(link + "/p.schneidi", 0));
        CHECK(!ProjectFile::lock(dir + "/lock-real/../lock-link/p.schneidi", 0));
    } else {
        std::printf("  (no symlinks here: lock through a linked folder not checked)\n");
    }

    // ... and not per temp folder: a program with another TMPDIR (an AI agent's sandbox) finds it taken as well
    {
        const auto held = ProjectFile::lock(path, 0);
        CHECK(held);
        const QString otherTemp = dir + "/other-temp";
        QDir().mkpath(otherTemp);
        QHash<QByteArray, QByteArray> before;
        for (const char* var : {"TMPDIR", "TMP", "TEMP"}) {
            before[var] = qgetenv(var);
            qputenv(var, otherTemp.toLocal8Bit());
        }
        CHECK_EQ(QDir::tempPath(), QDir(otherTemp).absolutePath());
        CHECK(!ProjectFile::lock(path, 0));
        for (auto it = before.cbegin(); it != before.cend(); ++it)
            if (it.value().isEmpty()) qunsetenv(it.key().constData());
            else qputenv(it.key().constData(), it.value());
    }
}

// Save error paths: unwritable destination (missing folder, target is a folder, read-only folder) returns false with an
// error message, leaves an existing file byte-identical and leaves no temporary files behind.
void testSaveErrors(const QString& root)
{
    const QString base = root + "/save-errors";
    QDir().mkpath(base);
    ProjectData d;
    d.playhead = 42;
    QString err;

    // 1. Parent folder does not exist (QSaveFile::open fails)
    const QString missing = base + "/no-such-dir/p.schneidi";
    CHECK(!ProjectFile::save(d, missing, &err));
    CHECK(!err.isEmpty());
    CHECK(!QFileInfo::exists(missing));
    CHECK(!ProjectFile::save(d, missing, nullptr)); // null error pointer is safe

    // 2. Target path is an existing directory (QSaveFile opens and writes temp file, commit fails -> no temp leftovers)
    const QString dirTarget = base + "/dir-case";
    const QString asDir = dirTarget + "/p.schneidi";
    CHECK(QDir().mkpath(asDir));
    err.clear();
    CHECK(!ProjectFile::save(d, asDir, &err));
    CHECK(!err.isEmpty());
    CHECK(QFileInfo(asDir).isDir());
    CHECK(QDir(dirTarget).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());

    // 3. Read-only folder with an existing saved file: existing file stays byte-identical, no temp/lock leftovers
    const QString roDir = base + "/readonly";
    CHECK(QDir().mkpath(roDir));
    const QString existing = roDir + "/p.schneidi";
    CHECK(ProjectFile::save(d, existing, &err));
    QFile orig(existing);
    CHECK(orig.open(QIODevice::ReadOnly));
    const QByteArray beforeBytes = orig.readAll();
    orig.close();
    const QByteArray beforeFp = ProjectFile::fingerprint(existing);
    CHECK(!beforeBytes.isEmpty() && !beforeFp.isEmpty());

#ifdef Q_OS_UNIX
    const auto roPerms = QFileDevice::ReadOwner | QFileDevice::ExeOwner | QFileDevice::ReadGroup | QFileDevice::ExeGroup
                         | QFileDevice::ReadOther | QFileDevice::ExeOther;
    const auto rwPerms = roPerms | QFileDevice::WriteOwner;
    CHECK(QFile::setPermissions(roDir, roPerms));
    if (!QFileInfo(roDir).isWritable()) { // root ignores chmod
        ProjectData changed = d;
        changed.playhead = 999;
        err.clear();
        CHECK(!ProjectFile::save(changed, existing, &err));
        CHECK(!err.isEmpty());
        QFile after(existing);
        CHECK(after.open(QIODevice::ReadOnly));
        CHECK_EQ(after.readAll(), beforeBytes);
        after.close();
        CHECK_EQ(ProjectFile::fingerprint(existing), beforeFp);
        CHECK_EQ(QDir(roDir).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{"p.schneidi"});
    }
    CHECK(QFile::setPermissions(roDir, rwPerms));
#endif
}

// Content fingerprint: empty when unreadable, stable for equal content, changes on own save or external modification
void testFingerprint(const QString& root)
{
    const QString base = root + "/fingerprint";
    CHECK(QDir().mkpath(base));

    // Missing file is unreadable -> empty fingerprint
    CHECK(ProjectFile::fingerprint(base + "/missing.schneidi").isEmpty());

    // An existing empty file is readable and yields a non-empty hash (distinct from unreadable)
    const QString emptyFile = base + "/empty.schneidi";
    {
        QFile f(emptyFile);
        CHECK(f.open(QIODevice::WriteOnly));
    }
    CHECK(!ProjectFile::fingerprint(emptyFile).isEmpty());

    // Equal content -> equal fingerprint; repeated calls are identical
    ProjectData d;
    d.playhead = 10;
    const QString p1 = base + "/a.schneidi", p2 = base + "/b.schneidi";
    QString err;
    CHECK(ProjectFile::save(d, p1, &err));
    CHECK(ProjectFile::save(d, p2, &err));
    const QByteArray loadedFp = ProjectFile::fingerprint(p1);
    CHECK(!loadedFp.isEmpty());
    CHECK_EQ(ProjectFile::fingerprint(p1), loadedFp);
    CHECK_EQ(ProjectFile::fingerprint(p2), loadedFp);

    // Own save with changed state -> different fingerprint (distinguishable from last-loaded state)
    d.playhead = 20;
    CHECK(ProjectFile::save(d, p1, &err));
    const QByteArray ownSaveFp = ProjectFile::fingerprint(p1);
    CHECK(!ownSaveFp.isEmpty() && ownSaveFp != loadedFp);

    // External modification (same file length: 20 -> 21) -> different fingerprint again
    ProjectData external = d;
    external.playhead = 21;
    CHECK(ProjectFile::save(external, p1, &err));
    const QByteArray extFp = ProjectFile::fingerprint(p1);
    CHECK(!extFp.isEmpty() && extFp != ownSaveFp && extFp != loadedFp);

    // Saving the original state again reproduces the original content fingerprint
    d.playhead = 10;
    CHECK(ProjectFile::save(d, p1, &err));
    CHECK_EQ(ProjectFile::fingerprint(p1), loadedFp);

#ifdef Q_OS_UNIX
    // Unreadable file (no read permission) -> empty fingerprint
    const QString noRead = base + "/noread.schneidi";
    CHECK(ProjectFile::save(d, noRead, &err));
    CHECK(QFile::setPermissions(noRead, QFileDevice::Permissions{}));
    if (!QFileInfo(noRead).isReadable()) CHECK(ProjectFile::fingerprint(noRead).isEmpty());
    CHECK(QFile::setPermissions(noRead, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
#endif
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("projectfile");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString dir = tmp.filePath("projekt");
    QDir().mkpath(dir + "/medien");
    for (const char* f : {"a.mp4", "b.mov", "musik.wav", "bild.png"}) {
        QFile file(dir + "/medien/" + f);
        CHECK(file.open(QIODevice::WriteOnly)); // empty placeholders: project file only checks whether they exist
    }

    testBackups(dir);
    testLock(dir);
    testSaveErrors(tmp.path());
    testFingerprint(tmp.path());
    testMovedBeforeMedia(tmp.path());
    testViewsKept(dir);

    // --- Save -> load -> save identical, all values equal
    const ProjectData orig = fullProject(dir);
    const QString path = dir + "/schnitt.schneidi";
    QString err;
    CHECK(ProjectFile::save(orig, path, &err));
    ProjectData loaded;
    CHECK(ProjectFile::load(path, &loaded, &err));
    CHECK_EQ(diffData(loaded, orig), QString());
    const QString path2 = dir + "/schnitt2.schneidi";
    CHECK(ProjectFile::save(loaded, path2, &err));
    QFile f1(path), f2(path2);
    CHECK(f1.open(QIODevice::ReadOnly) && f2.open(QIODevice::ReadOnly));
    const QByteArray json1 = f1.readAll(), json2 = f2.readAll();
    f1.close(); // Windows: a folder with open files cannot be renamed below
    f2.close();
    CHECK(!json1.isEmpty() && json1 == json2);
    // Directly via toJson/fromJson likewise (third round)
    ProjectData again;
    CHECK(ProjectFile::fromJson(json2, path, &again, &err));
    CHECK_EQ(diffData(again, orig), QString());
    CHECK(ProjectFile::toJson(again, path) == json1);
    CHECK(ProjectFile::missingMedia(loaded).isEmpty());

    // --- Clip whose file is not in the Media Pool: is kept, second save identical
    {
        ProjectData d = orig;
        d.timeline.video[2].clips << mk(30, dir + "/medien/extra.mp4", 0, 0, 49);
        const QByteArray j1 = ProjectFile::toJson(d, path);
        ProjectData back;
        CHECK(ProjectFile::fromJson(j1, path, &back, &err));
        const Clip* c = TimelineOps::findClip(back.timeline, 30);
        CHECK(c && c->mediaPath == dir + "/medien/extra.mp4" && c->length() == 50);
        CHECK(ProjectFile::toJson(back, path) == j1);
    }

    // --- Project folder moved: media found again via the relative path
    {
        const QString moved = tmp.filePath("verschoben");
        CHECK(QDir().rename(dir, moved));
        ProjectData d;
        CHECK(ProjectFile::load(moved + "/schnitt.schneidi", &d, &err));
        CHECK_EQ(d.media.value(0).path, moved + "/medien/a.mp4");
        const Clip* c = TimelineOps::findClip(d.timeline, 21);
        CHECK(c && c->mediaPath == moved + "/medien/musik.wav");
        CHECK(ProjectFile::missingMedia(d).isEmpty());
        // Media gone: stay offline (old path), relink finds them in another folder
        const QString elsewhere = tmp.filePath("anderswo/tief");
        QDir().mkpath(elsewhere);
        CHECK(QDir().rename(moved + "/medien", elsewhere + "/medien"));
        CHECK(ProjectFile::load(moved + "/schnitt.schneidi", &d, &err));
        CHECK_EQ(ProjectFile::missingMedia(d).size(), 4);
        CHECK_EQ(ProjectFile::relink(&d, tmp.filePath("anderswo")), 4);
        c = TimelineOps::findClip(d.timeline, 1);
        CHECK(c && c->mediaPath == elsewhere + "/medien/a.mp4" && ProjectFile::missingMedia(d).isEmpty());
    }

    // --- Project from the other system (Linux <-> Windows): file name from foreign paths, relink finds the media
    {
        CHECK_EQ(ProjectFile::fileNameAnyOs("/home/nutzer/Videos/a.mp4"), QString("a.mp4"));
        CHECK_EQ(ProjectFile::fileNameAnyOs("C:\\Users\\nutzer\\Videos\\Clip 1.mov"), QString("Clip 1.mov"));
        CHECK_EQ(ProjectFile::fileNameAnyOs("C:/Users/nutzer/Übung ä.mp4"), QString("Übung ä.mp4"));
        CHECK_EQ(ProjectFile::fileNameAnyOs("a.mp4"), QString("a.mp4"));
        ProjectData d;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[
            {"path":"/home/nutzer/Videos/a.mp4","length":100,"hasVideo":true},
            {"path":"C:\\Users\\nutzer\\Videos\\b.mov","length":100,"hasVideo":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":1,"start":0,"in":0,"out":9}]}],"audio":[]}})",
                                    tmp.filePath("fremd.schneidi"), &d, &err));
        CHECK(d.media.size() == 2 && d.media[0].name == "a.mp4" && d.media[1].name == "b.mov");
        CHECK_EQ(ProjectFile::missingMedia(d).size(), 2);
        CHECK_EQ(ProjectFile::relink(&d, tmp.filePath("anderswo")), 2);
        CHECK(ProjectFile::missingMedia(d).isEmpty());
        const Clip* c = TimelineOps::findClip(d.timeline, 1);
        CHECK(c && QFileInfo(c->mediaPath).fileName() == "b.mov");
    }

    // --- Values edited by hand: repaired on reading and said in the warning (it was silent); a clip is not longer than
    // its file, numbers written as text count, broken JSON says where
    {
        ProjectData d;
        QString warning;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"format":{"width":0,"height":360,"fpsNum":0},
            "media":[{"path":"/weg/a.mp4","length":120,"hasVideo":true},{"path":"/weg/p.png","length":1,"hasVideo":true,"isImage":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":100000},
                                           {"id":2,"media":0,"start":"200","in":0,"out":"59"},
                                           {"id":3,"media":0,"start":-5,"in":50,"out":10,"speed":0},
                                           {"id":4,"media":99,"start":400,"in":0,"out":9},
                                           {"id":5,"media":1,"start":500,"in":0,"out":299}]}],"audio":[]}})",
                                    tmp.filePath("hand.schneidi"), &d, &err, &warning));
        const Clip* c1 = TimelineOps::findClip(d.timeline, 1);
        CHECK(c1 && c1->out == 119);
        const Clip* c2 = TimelineOps::findClip(d.timeline, 2);
        CHECK(c2 && c2->start == 200 && c2->out == 59);
        const Clip* c5 = TimelineOps::findClip(d.timeline, 5);
        CHECK(c5 && c5->out == 299); // a still image has any length
        // (in the test's language: the values each repair names)
        const QString head = T("Die Projektdatei wurde beim Lesen repariert: %1").arg(QString());
        CHECK(warning.startsWith(head));
        for (const char* part : {"100000", "120", "in 50, out 10", "-5", "0 x 360", "0/1", "16 x 360"})
            if (!CHECK(warning.contains(part))) std::printf("       missing '%s' in: %s\n", part, qPrintable(warning));
        CHECK(warning.contains(T("und %1 weitere").arg(3))); // 8 repairs, the first 5 named
        QString noMedia;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[{"path":"/weg/a.mp4","length":120,"hasVideo":true}],
            "timeline":{"video":[{"clips":[{"id":7,"media":99,"start":0,"in":0,"out":9}]}],"audio":[]}})",
                                    tmp.filePath("nomedia.schneidi"), &d, &err, &noMedia));
        CHECK(noMedia.contains("7") && noMedia.contains("99"));
        QString clean;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[{"path":"/weg/a.mp4","length":120,"hasVideo":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":119}]}],"audio":[]}})",
                                    tmp.filePath("clean.schneidi"), &d, &err, &clean));
        CHECK(clean.isEmpty());
        CHECK(!ProjectFile::fromJson("{\"app\":\"schneidi\",\n\"media\":[}", tmp.filePath("broken.schneidi"), &d, &err));
        CHECK(err.contains("2") && err.contains("JSON"));
    }

    // --- Media no timeline uses (left in the Media Pool): the open dialog says so (MainWindow::applyLoaded). A file of
    // another timeline or a title's texture counts as used
    {
        ProjectData d;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[
            {"path":"/weg/a.mp4","length":100,"hasVideo":true},
            {"path":"/weg/b.mp4","length":100,"hasVideo":true},
            {"path":"/weg/c.mp4","length":100,"hasVideo":true},
            {"path":"/weg/d.png","length":1,"hasVideo":true,"isImage":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":9}]}],"audio":[]}})",
                                    tmp.filePath("pool.schneidi"), &d, &err));
        CHECK_EQ(ProjectFile::unusedMedia(d), QStringList({"/weg/b.mp4", "/weg/c.mp4", "/weg/d.png"}));
        Sequence other;
        other.id = 99;
        other.timeline.video.resize(1);
        other.timeline.video[0].clips << mk(5, "/weg/b.mp4", 0, 0, 9);
        Clip title;
        title.id = 6;
        title.kind = ClipKind::Title;
        title.title.look.texture = "/weg/d.png";
        other.timeline.video[0].clips << title;
        d.sequences << other;
        CHECK_EQ(ProjectFile::unusedMedia(d), QStringList({"/weg/c.mp4"}));
        CHECK_EQ(ProjectFile::missingMedia(d).size(), 4); // missing all the same
        // A transition's wipe picture and a brand kit file are used too (core/ProjectRefs: one list of every path)
        d.media << d.media[2] << d.media[2];
        d.media[4].path = "/weg/wipe.png";
        d.media[5].path = "/weg/logo.png";
        d.timeline.video[0].clips[0].transOutStyle.luma = "/weg/wipe.png";
        BrandKit kit;
        kit.logo = "/weg/logo.png";
        d.brand = kit;
        // ... and a Color page still's LUT (only its grade is kept)
        d.media << d.media[2];
        d.media[6].path = "/weg/look.cube";
        GradeStill still;
        CHECK(EffectRegistry::add(still.grade, "grade"));
        EffectRegistry::instance(still.grade, "grade")->params["lut"] = "/weg/look.cube";
        d.stills << still;
        CHECK_EQ(ProjectFile::unusedMedia(d), QStringList({"/weg/c.mp4"}));
        // ... and relink finds the wipe picture and the LUT again (they pointed at the old paths before)
        const QString found = tmp.filePath("wischen");
        QDir().mkpath(found);
        for (const char* name : {"/wipe.png", "/look.cube"}) {
            QFile f(found + name);
            CHECK(f.open(QIODevice::WriteOnly));
        }
        CHECK_EQ(ProjectFile::relink(&d, found), 2);
        CHECK_EQ(d.timeline.video[0].clips[0].transOutStyle.luma, found + "/wipe.png");
        CHECK_EQ(EffectRegistry::instance(d.stills[0].grade, "grade")->params.value("lut").toString(), found + "/look.cube");
    }

    // --- Older file: freeze frame without freezeFrame shows `in` - also after splitting (shifts `in` of the right part)
    {
        ProjectData d;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[{"path":"/x/a.mp4","length":100,"hasVideo":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":40,"out":79,"freeze":true}]}],"audio":[]}})",
                                    tmp.filePath("alt.schneidi"), &d, &err));
        int next = 1, link = 0;
        const QVector<int> right = TimelineOps::splitAt(d.timeline, {1}, 20, [&] { return ++next; }, [&] { return ++link; });
        const Clip* r = right.isEmpty() ? nullptr : TimelineOps::findClip(d.timeline, right[0]);
        CHECK(r && r->stillFrame() == 40);
    }

    // --- File broken by hand: out < in or negative start are corrected
    {
        ProjectData d;
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[{"path":"/x/a.mp4","length":100,"hasVideo":true}],
            "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":-5,"in":40,"out":10}]}],"audio":[]}})",
                                    tmp.filePath("kaputt.schneidi"), &d, &err));
        const Clip* c = TimelineOps::findClip(d.timeline, 1);
        CHECK(c && c->start == 0 && c->out >= c->in && c->length() >= 1);
    }

    // --- Camera files of the same name (camA/C0001.MP4, camB/C0001.MP4): each finds its own, nothing twice
    {
        const QString root = tmp.filePath("karte");
        for (const char* cam : {"camA", "camB"}) {
            QDir().mkpath(root + "/neu/" + cam);
            QFile f(root + "/neu/" + cam + "/C0001.MP4");
            CHECK(f.open(QIODevice::WriteOnly));
        }
        auto project = [&](const QString& a, const QString& b) {
            ProjectData d;
            QString e;
            CHECK(ProjectFile::fromJson(QString(R"({"app":"schneidi","version":2,"media":[
                {"path":"%1","length":10,"hasVideo":true},{"path":"%2","length":10,"hasVideo":true}],
                "timeline":{"video":[],"audio":[]}})").arg(a, b).toUtf8(), tmp.filePath("k.schneidi"), &d, &e));
            return d;
        };
        ProjectData d = project("/alt/camA/C0001.MP4", "/alt/camB/C0001.MP4");
        CHECK_EQ(ProjectFile::relink(&d, root), 2);
        CHECK_EQ(d.media.value(0).path, root + "/neu/camA/C0001.MP4");
        CHECK_EQ(d.media.value(1).path, root + "/neu/camB/C0001.MP4");
        // Folder names no longer match: do not guess, both stay offline
        d = project("/alt/x/C0001.MP4", "/alt/y/C0001.MP4");
        CHECK_EQ(ProjectFile::relink(&d, root), 0);
        CHECK_EQ(ProjectFile::missingMedia(d).size(), 2);
        // only one file of this name searched: the best match
        d = project("/alt/camB/C0001.MP4", "/alt/andere.mp4");
        CHECK_EQ(ProjectFile::relink(&d, root), 1);
        CHECK_EQ(d.media.value(0).path, root + "/neu/camB/C0001.MP4");
        // ... two found that fit it just as well: do not pick one by the folder order, it stays offline
        d = project("/alt/z/C0001.MP4", "/alt/andere.mp4");
        CHECK_EQ(ProjectFile::relink(&d, root), 0);
        CHECK_EQ(d.media.value(0).path, QString("/alt/z/C0001.MP4"));
        // ... a single one found: taken even with other folders
        QDir().mkpath(root + "/neu/camC");
        QFile single(root + "/neu/camC/C0002.MP4");
        CHECK(single.open(QIODevice::WriteOnly));
        single.close();
        d = project("/alt/z/C0002.MP4", "/alt/andere.mp4");
        CHECK_EQ(ProjectFile::relink(&d, root), 1);
        CHECK_EQ(d.media.value(0).path, root + "/neu/camC/C0002.MP4");
    }

    // --- Invalid files
    {
        ProjectData d;
        CHECK(!ProjectFile::fromJson("kein json", path, &d, &err) && !err.isEmpty());
        CHECK(!ProjectFile::fromJson(R"({"app":"anders","version":1})", path, &d, &err));
        CHECK(!ProjectFile::fromJson(R"({"app":"schneidi","version":999})", path, &d, &err));
        CHECK(!ProjectFile::load(tmp.filePath("gibtsnicht.schneidi"), &d, &err));
        // old file without format/keyframes/track names: default values
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"fps":30,
            "media":[{"path":"/x/a.mp4","name":"a.mp4","length":100,"hasVideo":true}],
            "timeline":{"video":[{"name":"V1","clips":[{"id":3,"media":0,"start":5,"in":0,"out":9,
                "transOut":10,"transOutStyle":{"type":"dip_white"}}]}],"audio":[]}})",
                                    path, &d, &err));
        CHECK(d.format.width == 1920 && d.format.height == 1080 && d.format.rate == FrameRate{30, 1});
        CHECK(d.lastClipId == 3 && d.timeline.video.size() == 1 && d.timeline.video[0].name.isEmpty());
        CHECK(d.timeline.markIn == -1 && d.media[0].markIn == -1);
        const Clip& c = d.timeline.video[0].clips[0];
        CHECK(c.transOutStyle.type == TransitionType::DipToColor && c.transOutStyle.color == QColor(Qt::white));
    }

    // --- Broken files (edited by hand or by an AI; found by fuzzing, tests/fuzz): opened as a valid project, and
    // saving it again gives the same file
    {
        // Opened like the app does; the saved file of the opened project
        const auto opened = [&](const QByteArray& json, Project& p) {
            ProjectData d;
            if (!ProjectFile::fromJson(json, path, &d, &err)) return QByteArray();
            p.load(d);
            return ProjectFile::toJson(p.data(), path);
        };
        const auto stable = [&](const QByteArray& json) {
            Project a, b;
            const QByteArray once = opened(json, a);
            return !once.isEmpty() && opened(once, b) == once;
        };
        // Only compound and multicam clips (a multicam one without "compound"): one of them is a normal timeline
        {
            const QByteArray json = R"({"app":"schneidi","currentSequence":1,"sequences":[{"compound":true,"id":1},
                                        {"id":3,"multicam":true}]})";
            Project p;
            CHECK(!opened(json, p).isEmpty());
            CHECK(p.sequence(1) && !p.sequence(1)->compound && !p.sequence(1)->multicam);
            CHECK(p.sequence(3) && p.sequence(3)->compound && p.sequence(3)->multicam);
            CHECK(stable(json));
            // The open one is the multicam clip: it becomes a normal timeline
            CHECK(!opened(R"({"app":"schneidi","currentSequence":3,"sequences":[{"id":3,"multicam":true}]})", p).isEmpty());
            CHECK(p.sequence(3) && !p.sequence(3)->compound && !p.sequence(3)->multicam);
        }
        // Saved by an editor that wrote an umlaut as Latin-1 (no UTF-8): it opens, that byte becomes U+FFFD
        {
            Project p;
            const QByteArray json = "{\"app\":\"schneidi\",\"media\":[{\"name\":\"M\xfcller.mp4\",\"path\":\"/m/a.mp4\","
                                    "\"hasVideo\":true,\"length\":50}]}";
            CHECK(!opened(json, p).isEmpty());
            if (CHECK_EQ(int(p.media().size()), 1)) {
                CHECK_EQ(p.media()[0].name, QString("M\uFFFDller.mp4"));
                CHECK_EQ(p.media()[0].path, QString("/m/a.mp4"));
            }
            CHECK(stable(json));
            // ... and says so (app: a notice, CLI: a note in info/edit); a clean file has no warning
            ProjectData d;
            QString error, warning = "x";
            CHECK(ProjectFile::fromJson(json, "/m/p.schneidi", &d, &error, &warning));
            CHECK(warning.contains("UTF-8"));
            CHECK(ProjectFile::fromJson(R"({"app":"schneidi"})", "/m/p.schneidi", &d, &error, &warning));
            CHECK(warning.isEmpty());
        }
        // A frame rate or size no program makes (2^31 fps overflowed the EDL timecodes): brought inside the limits,
        // a rate the app does not offer but other programs do (48 fps) stays
        {
            Project p;
            const QByteArray json = R"({"app":"schneidi","format":{"width":0,"height":100000,"fpsNum":2147483647}})";
            CHECK(!opened(json, p).isEmpty());
            CHECK(p.format().width == kMinFrameSize && p.format().height == kMaxFrameSize);
            CHECK(p.format().rate.fps() >= 1 && p.format().rate.fps() <= 1000);
            CHECK(stable(json));
            Interchange::Sequence seq = Interchange::fromTimeline(p, p.sequences().first().id);
            CHECK(Interchange::write(seq, Interchange::Format::Edl).contains("FCM:"));
            for (const char* rate : {R"("fpsNum":1,"fpsDen":1000)", R"("fpsNum":-25)", R"("fpsNum":25,"fpsDen":0)"}) {
                CHECK(!opened(QByteArray(R"({"app":"schneidi","format":{)") + rate + "}}", p).isEmpty());
                CHECK(p.format().rate.fps() >= 1 && p.format().rate.fps() <= 1000);
            }
            CHECK(!opened(R"({"app":"schneidi","format":{"fpsNum":48,"fpsDen":1}})", p).isEmpty());
            CHECK(p.format().rate == (FrameRate{48, 1}));
        }
        // Frame numbers and ids near 2^31 (start + fade, the id of the next clip overflowed): kept inside +-2^30
        {
            Project p;
            const QByteArray start = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "length":300}],"timeline":{"video":[{"clips":[{"id":1,"media":0,"start":2147483647,"in":0,"out":10,
                "fadeIn":5}]}]}})";
            CHECK(!opened(start, p).isEmpty());
            if (CHECK(!p.timeline().video.isEmpty() && p.timeline().video[0].clips.size() == 1))
                CHECK_EQ(p.timeline().video[0].clips[0].start, 1 << 30);
            CHECK(stable(start));
            const QByteArray id = R"({"app":"schneidi","timeline":{"video":[{"clips":[{"id":2147483647,"title":{"text":"x"},
                "start":0,"in":0,"out":10}]}],"subtitles":[{"cues":[{"start":0,"end":10,"text":"a"}]}]}})";
            CHECK(!opened(id, p).isEmpty());
            if (CHECK(p.timeline().subtitles.size() == 1 && p.timeline().subtitles[0].cues.size() == 1))
                CHECK(p.timeline().subtitles[0].cues[0].id > p.timeline().video[0].clips[0].id);
            CHECK(stable(id));
            // A clip from -2^30 to 2^30 (length() and end() overflowed int), one at the slowest speed of a file
            // 2^30 frames long (its length overflowed), speeds and ramp points no editor makes, word times near 2^30
            const QByteArray wide = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "length":1073741824}],"timeline":{"video":[{"clips":[
                {"id":1,"media":0,"start":0,"in":-1073741824,"out":1073741824},
                {"id":2,"media":0,"start":1073741824,"in":0,"out":1073741823,"speed":1e-9}]},{"clips":[
                {"id":3,"media":0,"start":0,"in":0,"out":9,"speed":1e300,"ramp":[{"source":1e300,"speed":2}]}]}],
                "subtitles":[{"cues":[{"start":-1073741824,"end":10,"text":"a b","words":[[1073741824,1073741824],[0,1]]}]}]}})";
            CHECK(!opened(wide, p).isEmpty());
            for (const Track& t : p.timeline().video)
                for (const Clip& c : t.clips) {
                    CHECK(qint64(c.start) + qint64(c.out) - c.in + 1 <= INT_MAX);
                    CHECK(c.speed >= Retime::kMinSpeed && c.speed <= Retime::kMaxSpeed);
                    for (const SpeedPoint& sp : c.ramp) CHECK(sp.source <= double(1 << 30));
                    const qint64 retimed = c.retimedLength(1 << 30);
                    CHECK(retimed >= 1 && retimed <= (1 << 30));
                }
            for (const SubtitleTrack& t : p.timeline().subtitles)
                for (const SubtitleCue& c : t.cues) {
                    CHECK(c.start >= 0);
                    for (const CueWord& w : c.words) CHECK(w.from >= 0 && w.to <= c.length());
                }
            CHECK(stable(wide));
            // A transcript word at 10^60 ms (no qint64)
            const QByteArray words = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasAudio":true,
                "length":300,"transcripts":[{"words":[[1e60,900,"x"]]}]}]})";
            CHECK(!opened(words, p).isEmpty());
            if (CHECK(p.media().size() == 1 && p.media()[0].transcripts.size() == 1))
                CHECK(p.media()[0].transcripts[0].words.value(0).from == qint64(1) << 50);
        }
        // Clips with the same id or none, clips lying over each other on a track (edited by hand or by an AI): every
        // clip gets an id of its own - above every id of the project, also those of timelines read later (a cue's new
        // id once could be one of them) - and one lying over another moves to the first free track above at the same
        // time (nothing is lost, its partner moves the same way and stays in sync)
        {
            Project p;
            const QByteArray json = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"timeline":{
                "video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":99,"link":1},
                                   {"id":1,"media":0,"start":50,"in":0,"out":99,"link":2},
                                   {"media":0,"start":200,"in":0,"out":9}]}],
                "audio":[{"clips":[{"id":2,"media":0,"start":0,"in":0,"out":99,"link":1},
                                   {"id":2,"media":0,"start":50,"in":0,"out":99,"link":2}]}],
                "subtitles":[{"cues":[{"id":2,"start":0,"end":10,"text":"a"}]}]},
                "sequences":[{"id":7,"name":"B","timeline":{"video":[{"clips":[{"id":3,"media":0,"start":0,"in":0,"out":9}]}]}}],
                "lastClipId":2})";
            CHECK(!opened(json, p).isEmpty());
            QSet<int> ids;
            int clips = 0;
            for (const Sequence& s : p.sequences()) {
                CHECK_TIMELINE(s.timeline);
                for (const auto* tracks : {&s.timeline.video, &s.timeline.audio})
                    for (const Track& t : *tracks)
                        for (const Clip& c : t.clips) {
                            CHECK(!ids.contains(c.id));
                            ids.insert(c.id);
                            ++clips;
                        }
                for (const SubtitleTrack& t : s.timeline.subtitles)
                    for (const SubtitleCue& c : t.cues) CHECK(!ids.contains(c.id)), ids.insert(c.id);
            }
            CHECK_EQ(clips, 6);
            const Timeline& tl = p.timeline();
            CHECK_EQ(Check::dump(tl), QString("V1: a[0-100|0-99] a[200-210|0-9]  V2: a[50-150|0-99]  A1: a[0-100|0-99]  "
                                              "A2: a[50-150|0-99]"));
            if (CHECK(tl.video.size() == 2 && tl.audio.size() == 2)) {
                CHECK_EQ(tl.video[0].clips[0].id, 1); // the first one keeps its id
                CHECK_EQ(tl.video[1].clips.value(0).linkId, tl.audio[1].clips.value(0).linkId);
            }
            // New ids come after every id there was: a new clip does not take one either
            const int next = p.newClipId();
            CHECK(next > *std::max_element(ids.cbegin(), ids.cend()));
            CHECK(stable(json));
        }
        // ... not onto a track that plays otherwise (muted, other volume, locked) - a new track with the settings of its
        // own; in a multicam clip always a new track (the angles point at tracks: another one is another camera)
        {
            Project p;
            const QByteArray json = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"timeline":{"video":[{"clips":[]}],
                "audio":[{"volumeDb":-6,"clips":[{"id":1,"media":0,"start":0,"in":0,"out":99},
                                                 {"id":2,"media":0,"start":50,"in":0,"out":99}]},
                         {"muted":true,"clips":[]},{"locked":true,"clips":[]},{"volumeDb":-3,"clips":[]}]}})";
            CHECK(!opened(json, p).isEmpty());
            const Timeline& tl = p.timeline();
            CHECK_TIMELINE(tl);
            if (CHECK_EQ(int(tl.audio.size()), 5)) {
                CHECK_EQ(Check::dump(tl), QString("V1:  A1: a[0-100|0-99]  A2:  A3:  A4:  A5: a[50-150|0-99]"));
                CHECK_EQ(tl.audio[4].volumeDb, -6.0);
                CHECK(!tl.audio[4].muted && !tl.audio[4].locked);
            }
            // A track above that plays the same way is taken
            const QByteArray same = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":99},
                {"id":2,"media":0,"start":50,"in":0,"out":99}]},{"clips":[]}],"audio":[{"clips":[]}]}})";
            CHECK(!opened(same, p).isEmpty());
            CHECK_EQ(Check::dump(p.timeline()), QString("V1: a[0-100|0-99]  V2: a[50-150|0-99]  A1:"));
            // ... but not one whose surround panner (depth, centre, LFE) differs
            const QByteArray surround = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"timeline":{"video":[{"clips":[]}],
                "audio":[{"panDepth":50,"panCenter":30,"lfeDb":-6,"clips":[{"id":1,"media":0,"start":0,"in":0,"out":99},
                                                 {"id":2,"media":0,"start":50,"in":0,"out":99}]},{"clips":[]}]}})";
            CHECK(!opened(surround, p).isEmpty());
            CHECK_EQ(Check::dump(p.timeline()), QString("V1:  A1: a[0-100|0-99]  A2:  A3: a[50-150|0-99]"));
            if (CHECK_EQ(int(p.timeline().audio.size()), 3))
                CHECK(p.timeline().audio[2].panDepth == 50 && p.timeline().audio[2].lfeDb == -6);
            // Multicam: V2 is the second camera - the clip goes to a new track
            const QByteArray multicam = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"currentSequence":1,"sequences":[{"id":1,"name":"T"},
                {"id":2,"multicam":true,"angles":[{"name":"A","video":0,"audio":[]},{"name":"B","video":1,"audio":[]}],
                 "timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":0,"out":99},
                 {"id":2,"media":0,"start":50,"in":0,"out":99}]},{"clips":[]}],"audio":[{"clips":[]}]}}]})";
            CHECK(!opened(multicam, p).isEmpty());
            if (const Sequence* m = p.sequence(2); CHECK(m)) {
                CHECK_TIMELINE(m->timeline);
                CHECK_EQ(Check::dump(m->timeline), QString("V1: a[0-100|0-99]  V2:  V3: a[50-150|0-99]  A1:"));
            }
        }
        // Multicam: overlapping sound moved to a new track stays audible in the angle that heard its track; a second
        // one goes onto that same new track; a new track is never locked (even from a locked one)
        {
            Project p;
            const QByteArray json = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "hasAudio":true,"length":300}],"currentSequence":1,"sequences":[{"id":1,"name":"T"},
                {"id":2,"multicam":true,"angles":[{"name":"A","video":0,"audio":[0]},{"name":"B","video":1,"audio":[1]}],
                 "timeline":{"video":[{"clips":[]},{"clips":[]}],"audio":[{"locked":true,"clips":[
                 {"id":1,"media":0,"start":0,"in":0,"out":99},{"id":2,"media":0,"start":10,"in":0,"out":9},
                 {"id":3,"media":0,"start":30,"in":0,"out":9}]},{"clips":[]}]}}]})";
            CHECK(!opened(json, p).isEmpty());
            if (const Sequence* m = p.sequence(2); CHECK(m)) {
                CHECK_TIMELINE(m->timeline);
                CHECK_EQ(Check::dump(m->timeline), QString("V1:  V2:  A1: a[0-100|0-99]  A2:  A3: a[10-20|0-9] a[30-40|0-9]"));
                if (CHECK_EQ(int(m->angles.size()), 2)) {
                    CHECK_EQ(m->angles[0].audioTracks, (QVector<int>{0, 2}));
                    CHECK_EQ(m->angles[1].audioTracks, (QVector<int>{1}));
                }
                if (CHECK_EQ(int(m->timeline.audio.size()), 3)) CHECK(!m->timeline.audio[2].locked);
            }
        }
        // A still frame before the file's start: its first frame (was saved without it and came back as `in`)
        {
            Project p;
            const QByteArray json = R"({"app":"schneidi","media":[{"name":"a.mp4","path":"/m/a.mp4","hasVideo":true,
                "length":300}],"timeline":{"video":[{"clips":[{"id":1,"media":0,"start":0,"in":5,"out":10,"freeze":true,
                "freezeFrame":-20}]}]}})";
            CHECK(!opened(json, p).isEmpty());
            if (CHECK(!p.timeline().video.isEmpty() && p.timeline().video[0].clips.size() == 1))
                CHECK_EQ(p.timeline().video[0].clips[0].freezeFrame, 0);
            CHECK(stable(json));
        }
        // Automation write mode: default (Touch) is omitted so old projects stay unchanged; only Latch is written
        // (without bumping format version) and round-trips through ProjectFile and Project; unknown values and Off
        // fall back to Touch. Switching mode marks modified only when the saved mode actually changes (no undo step).
        {
            const QString path = tmp.filePath("write-mode.schneidi");
            QString err;
            Project p;
            p.reset();
            CHECK(!p.isModified());
            CHECK(p.automationWriteMode() == AutoWriteMode::Touch);
            const QByteArray touchJson = ProjectFile::toJson(p.data(), path);
            const QJsonObject touchObj = QJsonDocument::fromJson(touchJson).object();
            CHECK(!touchObj.contains("automationWriteMode"));
            const int baseVersion = touchObj.value("version").toInt();

            // Setting the already-active default does not mark the project modified
            p.setAutomationWriteMode(AutoWriteMode::Touch);
            CHECK(!p.isModified());
            // Setting Off normalizes to Touch (writing on/off is session-only, never saved)
            p.setAutomationWriteMode(AutoWriteMode::Off);
            CHECK(p.automationWriteMode() == AutoWriteMode::Touch);
            CHECK(!p.isModified());

            // Switching to Latch marks modified (no undo step) and saves "latch" without bumping version
            const int undoBefore = p.undoStack()->count();
            p.setAutomationWriteMode(AutoWriteMode::Latch);
            CHECK(p.automationWriteMode() == AutoWriteMode::Latch);
            CHECK(p.isModified());
            CHECK_EQ(p.undoStack()->count(), undoBefore);
            const QByteArray latchJson = ProjectFile::toJson(p.data(), path);
            const QJsonObject latchObj = QJsonDocument::fromJson(latchJson).object();
            CHECK_EQ(latchObj.value("automationWriteMode").toString(), QString("latch"));
            CHECK_EQ(latchObj.value("version").toInt(), baseVersion);
            ProjectData loaded;
            CHECK(ProjectFile::fromJson(latchJson, path, &loaded, &err));
            CHECK(loaded.automationWriteMode == AutoWriteMode::Latch);
            Project p2;
            p2.load(loaded);
            CHECK(!p2.isModified());
            CHECK(p2.automationWriteMode() == AutoWriteMode::Latch);
            CHECK(ProjectFile::toJson(p2.data(), path) == latchJson);

            // Back to default Touch: key omitted again
            p.setAutomationWriteMode(AutoWriteMode::Touch);
            CHECK(!QJsonDocument::fromJson(ProjectFile::toJson(p.data(), path)).object().contains("automationWriteMode"));
            // Old file without the key and unknown value both load as Touch
            ProjectData oldFile, bad;
            CHECK(ProjectFile::fromJson(R"({"app":"schneidi"})", path, &oldFile, &err));
            CHECK(oldFile.automationWriteMode == AutoWriteMode::Touch);
            CHECK(ProjectFile::fromJson(R"({"app":"schneidi","automationWriteMode":"future"})", path, &bad, &err));
            CHECK(bad.automationWriteMode == AutoWriteMode::Touch);
        }
    }
    return Check::result();
}
