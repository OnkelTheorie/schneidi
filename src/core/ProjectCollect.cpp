// SPDX-License-Identifier: AGPL-3.0-only
// Collect a project with its media, see ProjectCollect.h
#include "core/ProjectCollect.h"

#include "core/CodeTrust.h"
#include "core/EffectFolders.h"
#include "core/ProjectRefs.h"
#include "core/Zip.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

#include <algorithm>

namespace ProjectCollect {
namespace {

// The subfolder a file goes into by what it is for
QString folderOf(const QString& path, ProjectRefs::Kind kind)
{
    using K = ProjectRefs::Kind;
    switch (kind) {
    case K::EffectFile: return QStringLiteral("luts");
    case K::CompFile: return EffectFolders::isLutFile(path) ? QStringLiteral("luts") : QStringLiteral("media");
    case K::TitleTexture:
    case K::TransitionWipe: return QStringLiteral("images");
    case K::BrandFile: return QStringLiteral("brand");
    default: return QStringLiteral("media");
    }
}

// The files to collect in the order the project names them (each once, under the folder of its first use), and the
// Media Pool items to keep
struct Walk {
    QVector<QPair<QString, ProjectRefs::Kind>> files;
    QSet<QString> used; // everything but the pool
    int poolLeftOut = 0;
};

Walk walk(const ProjectData& d, bool allPool)
{
    Walk w;
    ProjectData copy = d; // forEach may change paths: walked on a copy
    QSet<QString> seen;
    QVector<QString> pool;
    ProjectRefs::forEach(copy, [&](QString& path, ProjectRefs::Kind kind) {
        if (kind == ProjectRefs::Kind::WatchFolder) return;
        if (kind == ProjectRefs::Kind::PoolMedia) {
            pool << path;
            return;
        }
        w.used.insert(path);
        if (!seen.contains(path)) {
            seen.insert(path);
            w.files.append({path, kind});
        }
    });
    for (const QString& p : std::as_const(pool)) {
        if (!allPool && !w.used.contains(p)) {
            ++w.poolLeftOut;
            continue;
        }
        if (!seen.contains(p)) {
            seen.insert(p);
            w.files.append({p, ProjectRefs::Kind::PoolMedia});
        }
    }
    return w;
}

QStringList fontsOf(const ProjectData& d)
{
    QSet<QString> out;
    const auto add = [&](const TitleStyle& t) {
        if (!t.font.isEmpty() && t.font != QLatin1String("Sans")) out.insert(t.font);
    };
    const auto scan = [&](const Timeline& tl) {
        for (const QVector<Track>* tracks : {&tl.video, &tl.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips)
                    if (c.isTitle() && (c.title.kind == TitleKind::Text || c.title.kind == TitleKind::Counter))
                        add(c.title);
        for (const SubtitleTrack& t : tl.subtitles) add(t.style);
    };
    scan(d.timeline);
    for (const Sequence& s : d.sequences)
        if (s.id != d.currentSequence) scan(s.timeline);
    // The project's brand kit names its heading and body fonts: titles made from it there need them too
    if (d.brand)
        for (const QString& font : d.brand->fonts)
            if (const QString f = font.trimmed(); !f.isEmpty() && f != QLatin1String("Sans")) out.insert(f);
    QStringList list(out.begin(), out.end());
    list.sort(Qt::CaseInsensitive);
    return list;
}

// A file name every system can hold (the folder moves to Windows too): no < > : " / \\ | ? * or control characters, no dot
// or space at the end, no device name (CON, nul.txt …)
QString portableName(const QString& name)
{
    QString out;
    for (const QChar ch : name)
        out += (ch.unicode() < 32 || QStringLiteral("<>:\"/\\|?*").contains(ch)) ? QChar('_') : ch;
    while (out.endsWith('.') || out.endsWith(' ')) out.chop(1);
    static const QStringList devices{"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5", "com6",
                                     "com7", "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7",
                                     "lpt8", "lpt9"};
    if (devices.contains(out.section('.', 0, 0).toLower())) out.prepend('_');
    return out.isEmpty() ? QStringLiteral("file") : out;
}

// Copies src to dst in chunks (progress after each), keeping its modification time; false + why
bool copyFile(const QString& src, const QString& dst, qint64* done, qint64 total,
              const std::function<bool(qint64, qint64)>& progress, bool* unreadable, bool* canceled, QString* why)
{
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly)) {
        *unreadable = true;
        return false;
    }
    const qint64 expected = in.size();
    qint64 copied = 0;
    QFile out(dst);
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *why = "cannot write " + dst + ": " + out.errorString();
        return false;
    }
    constexpr qint64 kChunk = 4 << 20;
    while (!in.atEnd()) {
        const QByteArray chunk = in.read(kChunk);
        if (chunk.isEmpty()) {
            if (in.error() != QFileDevice::NoError) { // a read error halfway (a bad sector, a drive gone)
                out.close();
                QFile::remove(dst);
                *unreadable = true;
                return false;
            }
            break;
        }
        if (out.write(chunk) != chunk.size()) {
            *why = "cannot write " + dst + ": " + out.errorString();
            return false;
        }
        copied += chunk.size();
        *done += chunk.size();
        if (progress && !progress(*done, total)) {
            *canceled = true;
            return false;
        }
    }
    if (in.error() != QFileDevice::NoError || copied < expected) {
        out.close();
        QFile::remove(dst);
        *unreadable = true;
        return false;
    }
    if (!out.flush()) {
        *why = "cannot write " + dst + ": " + out.errorString();
        return false;
    }
    if (const QDateTime t = QFileInfo(src).lastModified(); t.isValid())
        out.setFileTime(t, QFileDevice::FileModificationTime);
    return true;
}

// The project pointing at the copies (`moved`), its pool without what nothing uses (unless allPool)
ProjectData redirected(const ProjectData& d, const QHash<QString, QString>& moved, const QSet<QString>& keepPool)
{
    ProjectData c = d;
    QVector<MediaInfo> kept;
    for (const MediaInfo& m : c.media)
        if (keepPool.contains(m.path)) kept << m;
    c.media = kept;
    ProjectRefs::forEach(c, [&](QString& path, ProjectRefs::Kind kind) {
        if (kind != ProjectRefs::Kind::WatchFolder) path = moved.value(path, path);
    });
    for (auto it = c.missingAt.begin(); it != c.missingAt.end();)
        it = moved.contains(it.key()) ? c.missingAt.erase(it) : std::next(it);
    // Folders of this machine stay behind (review 27.11.): watch folders and the render queue's targets would point
    // at /home/… or C:/… on the other computer (the original project keeps both)
    c.watchFolders.clear();
    c.renderQueue.clear();
    return c;
}

} // namespace

QString freeName(const QString& path, bool folder)
{
    if (!QFileInfo::exists(path)) return path;
    const QFileInfo fi(path);
    const QString base = folder ? fi.fileName() : fi.completeBaseName();
    const QString suffix = folder || fi.suffix().isEmpty() ? QString() : "." + fi.suffix();
    for (int n = 2;; ++n) {
        const QString candidate = fi.dir().filePath(QString("%1-%2%3").arg(base).arg(n).arg(suffix));
        if (!QFileInfo::exists(candidate)) return candidate;
    }
}

bool fitsZip(qint64 bytes, qint64 files, QString* code, QString* why)
{
    // Every file and the whole archive below 4 GiB, room left for headers and the project
    constexpr qint64 kLimit = 0xFFFFFFFFLL - (64ll << 20);
    // Entries: the files and the project, below the ZIP64 sentinel.
    if (bytes >= kLimit) {
        if (code) *code = QStringLiteral("TOO_BIG");
        if (why)
            *why = QString("%1 MB of media do not fit into a ZIP (4 GiB at most): collect into a folder").arg(bytes >> 20);
        return false;
    }
    if (files >= Zip::kMaxEntries) {
        if (code) *code = QStringLiteral("TOO_MANY_FILES");
        if (why) *why = QString("%1 files do not fit into a ZIP (%2 at most): collect into a folder")
                            .arg(files).arg(Zip::kMaxEntries - 1);
        return false;
    }
    return true;
}

QString zipFolderName(const QString& zipPath)
{
    return portableName(QFileInfo(zipPath).completeBaseName());
}

QString freeZipName(const QString& path)
{
    const QFileInfo fi(path);
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix().isEmpty() ? QString() : "." + fi.suffix();
    const auto taken = [&](const QString& zip) {
        return QFileInfo::exists(zip) || QFileInfo::exists(fi.dir().filePath(zipFolderName(zip)));
    };
    if (!taken(path)) return path;
    for (int n = 2;; ++n) {
        const QString candidate = fi.dir().filePath(QString("%1-%2%3").arg(base).arg(n).arg(suffix));
        if (!taken(candidate)) return candidate;
    }
}

Target target(const QString& outArg, bool zip)
{
    Target t;
    if (outArg.trimmed().isEmpty()) return t;
    QString out = QDir::cleanPath(QFileInfo(outArg).absoluteFilePath());
    if (zip && QFileInfo(out).suffix().compare("zip", Qt::CaseInsensitive) != 0) out += ".zip";
    // The folder (or ZIP) moves to other systems too: its own name portable like every name inside
    const QFileInfo fi(out);
    const QString wanted = fi.fileName();
    const QString portable = zip ? portableName(fi.completeBaseName()) + "." + fi.suffix() : portableName(wanted);
    if (portable != wanted) {
        t.renamed = true;
        out = fi.dir().filePath(portable);
    }
    t.path = zip ? freeZipName(out) : freeName(out, true);
    if (t.path != out) t.taken = QFileInfo::exists(out) ? out : QFileInfo(out).dir().filePath(zipFolderName(out));
    // Can anything be made there? The nearest folder that exists (the rest is made on the way)
    QString existing = QFileInfo(out).absolutePath();
    while (!QFileInfo::exists(existing) && QFileInfo(existing).absolutePath() != existing)
        existing = QFileInfo(existing).absolutePath();
    if (const QFileInfo e(existing); e.exists() && (!e.isDir() || !e.isWritable())) t.notWritable = existing;
    return t;
}

Plan plan(const ProjectData& d, const Options& o)
{
    Plan p;
    const Walk w = walk(d, o.allPool);
    p.poolLeftOut = w.poolLeftOut;
    p.fonts = fontsOf(d);
    QSet<QString> names; // lower case: one name on a case-insensitive file system (Windows, macOS)
    for (const auto& [path, kind] : w.files) {
        const QFileInfo fi(path);
        if (!fi.isFile()) {
            p.missing << path;
            continue;
        }
        // A second file of the same name goes into a subfolder named after its own folder ("media/b/clip.mp4"): its
        // name stays what the Media Pool shows; numbered only when that is taken too
        QString folder = folderOf(path, kind);
        const QFileInfo safe(portableName(fi.fileName()));
        QString fileName = safe.fileName();
        if (names.contains((folder + '/' + fileName).toLower())) {
            const QString parentName = portableName(fi.absoluteDir().dirName());
            if (!parentName.isEmpty() && parentName != QLatin1String("file")) folder += '/' + parentName;
        }
        for (int n = 2; names.contains((folder + '/' + fileName).toLower()); ++n)
            fileName = QString("%1-%2%3").arg(safe.completeBaseName()).arg(n).arg(safe.suffix().isEmpty() ? QString()
                                                                                                           : "." + safe.suffix());
        names.insert((folder + '/' + fileName).toLower());
        p.items.append({path, folder + '/' + fileName, fi.size()});
        p.bytes += fi.size();
    }
    std::sort(p.items.begin(), p.items.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
    return p;
}

bool collect(const ProjectData& d, const QString& name, const QString& outArg, const Options& o, Result* result,
             QString* error, QString* code, const std::function<bool(qint64, qint64)>& progress)
{
    QString staging; // removed on every failure
    const auto fail = [&](const char* c, const QString& why) {
        if (!staging.isEmpty()) {
            if (QFileInfo(staging).isDir()) QDir(staging).removeRecursively();
            else QFile::remove(staging);
        }
        if (error) *error = why;
        if (code) *code = QString::fromLatin1(c);
        return false;
    };
    if (outArg.trimmed().isEmpty()) return fail("BAD_ARGUMENT", "no folder to collect into");
    QString projectName = QFileInfo(name.trimmed()).fileName();
    if (projectName.endsWith("." + QString(ProjectFile::Extension), Qt::CaseInsensitive))
        projectName.chop(int(qstrlen(ProjectFile::Extension)) + 1);
    projectName = portableName(projectName);
    if (projectName.isEmpty()) projectName = QStringLiteral("Project");
    QString out = target(outArg, o.zip).path;
    const QDir parent = QFileInfo(out).absoluteDir();
    if (!QDir().mkpath(parent.absolutePath())) return fail("WRITE_FAILED", "cannot create " + parent.absolutePath());
    out = o.zip ? freeZipName(out) : freeName(out, true); // made just now: still free

    const Plan p = plan(d, o);
    Result r;
    r.missing = p.missing;
    r.fonts = p.fonts;
    r.poolLeftOut = p.poolLeftOut;
    QSet<QString> keepPool;
    {
        const Walk w = walk(d, o.allPool);
        for (const MediaInfo& m : d.media)
            if (o.allPool || w.used.contains(m.path)) keepPool.insert(m.path);
    }
    QHash<QString, QString> relative; // old path -> its copy relative to the collected project file
    const QString random = QUuid::createUuid().toString(QUuid::Id128).left(8);
    qint64 done = 0;
    if (progress && !progress(0, p.bytes)) return fail("CANCELED", "canceled");

    if (!o.zip) {
        staging = parent.filePath(QString(".%1.%2.collecting").arg(QFileInfo(out).fileName(), random));
        if (!QDir().mkpath(staging)) return fail("WRITE_FAILED", "cannot create a folder in " + parent.absolutePath());
        const QDir stage(staging);
        for (const Item& it : p.items) {
            const QString dst = stage.filePath(it.name);
            QDir().mkpath(QFileInfo(dst).absolutePath());
            bool unreadable = false, canceled = false;
            QString why;
            const qint64 before = done;
            if (!copyFile(it.source, dst, &done, p.bytes, progress, &unreadable, &canceled, &why)) {
                if (canceled) return fail("CANCELED", "canceled");
                if (!unreadable) return fail("WRITE_FAILED", why);
                r.unreadable << it.source;
                done = before + it.size; // the bar goes on past it
                if (progress && !progress(done, p.bytes)) return fail("CANCELED", "canceled");
                continue;
            }
            r.moved.insert(it.source, QDir(out).filePath(it.name));
            relative.insert(it.source, it.name);
            ++r.copied;
            r.bytes += it.size;
        }
        // Another collect may have taken the name meanwhile: a free one (the project's paths are relative to it)
        if (QFileInfo::exists(out)) {
            const QString again = freeName(out, true);
            for (QString& to : r.moved) to = QDir(again).filePath(QDir(out).relativeFilePath(to));
            out = again;
        }
        r.path = out;
        r.project = QDir(out).filePath(projectName + "." + ProjectFile::Extension);
        // Paths relative to the project file only ("media/a.mp4"): no folder of this machine is written into a
        // project meant for another one, and it opens wherever the folder goes
        const ProjectData collected = redirected(d, relative, keepPool);
        QSaveFile f(stage.filePath(projectName + "." + ProjectFile::Extension));
        const QByteArray json = ProjectFile::toJson(collected, r.project);
        if (!f.open(QIODevice::WriteOnly) || f.write(json) != json.size() || !f.commit())
            return fail("WRITE_FAILED", "cannot write the project: " + f.errorString());
        if (!QDir().rename(staging, out)) return fail("WRITE_FAILED", "cannot create " + out);
        staging.clear();
        // Custom code the user trusts here renders in the copy too (on this machine)
        if (const QStringList codes = CodeTrust::codes(collected); !codes.isEmpty() && CodeTrust::allTrusted(codes))
            CodeTrust::remember(r.project, codes);
    } else {
        // A ZIP without ZIP64: refused before anything is written
        if (QString c, why; !fitsZip(p.bytes, p.items.size(), &c, &why)) return fail(qPrintable(c), why);
        // The ZIP holds one folder named like the ZIP ("Trip (collected).zip" -> "Trip (collected)/"); the project's
        // paths are relative to it, so it opens wherever it is unpacked. freeZipName made sure no such folder is next
        // to the ZIP now: unpacking it there never mixes it into an older collect.
        const QString folder = zipFolderName(out);
        const QString root = parent.filePath(folder);
        QVector<Zip::Source> sources;
        for (const Item& it : p.items) {
            QFile probe(it.source); // unreadable ones are left out before anything is written
            if (!probe.open(QIODevice::ReadOnly)) {
                r.unreadable << it.source;
                continue;
            }
            sources.append({folder + '/' + it.name, it.source});
            r.moved.insert(it.source, QDir(root).filePath(it.name));
            relative.insert(it.source, it.name); // the project is in the same folder: relative paths only
            ++r.copied;
            r.bytes += it.size;
        }
        const ProjectData collected = redirected(d, relative, keepPool);
        staging = parent.filePath(QString(".%1.%2.collecting").arg(QFileInfo(out).fileName(), random));
        const QString projectTmp = staging + ".schneidi";
        {
            QFile f(projectTmp);
            const QByteArray json = ProjectFile::toJson(collected, QDir(root).filePath(projectName + "." + ProjectFile::Extension));
            if (!f.open(QIODevice::WriteOnly) || f.write(json) != json.size() || !f.flush()) {
                QFile::remove(projectTmp);
                return fail("WRITE_FAILED", "cannot write in " + parent.absolutePath());
            }
        }
        sources.prepend({folder + '/' + projectName + "." + ProjectFile::Extension, projectTmp});
        QString zipError, unreadable;
        bool canceled = false;
        const qint64 jsonSize = QFileInfo(projectTmp).size();
        const bool ok = Zip::write(staging, sources, &zipError, [&](quint64 written) {
            const qint64 media = std::max<qint64>(0, qint64(written) - jsonSize);
            if (progress && !progress(std::min(media, p.bytes), p.bytes)) {
                canceled = true;
                return false;
            }
            return true;
        }, &unreadable);
        QFile::remove(projectTmp);
        if (canceled) return fail("CANCELED", "canceled");
        // A file that broke off halfway: no ZIP with a part of it (the probe above found it readable)
        if (!ok && !unreadable.isEmpty()) return fail("READ_FAILED", zipError);
        if (!ok) return fail("WRITE_FAILED", zipError);
        if (QFileInfo::exists(out)) out = freeZipName(out); // another collect took the name meanwhile (folder stays)
        if (!QFile::rename(staging, out)) return fail("WRITE_FAILED", "cannot create " + out);
        staging.clear();
        r.path = out;
        r.project = folder + '/' + projectName + "." + ProjectFile::Extension;
    }
    if (progress) progress(p.bytes, p.bytes);
    if (result) *result = r;
    return true;
}

} // namespace ProjectCollect
