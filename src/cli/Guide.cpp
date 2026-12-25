// SPDX-License-Identifier: AGPL-3.0-only
#include "cli/Guide.h"

#include "core/AppPaths.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>

#include <memory>

namespace Cli::Guide {

namespace {

const QString kRoot = QStringLiteral(":/schneidi");
const QString kRecord = QStringLiteral(".schneidi-installed");

QString readResource(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    // A Windows checkout (core.autocrlf) builds the files in with CRLF: the front matter must still be found
    return QString::fromUtf8(f.readAll()).replace("\r\n", "\n");
}

} // namespace

QStringList topics()
{
    QStringList out;
    for (const QFileInfo& fi : QDir(kRoot + "/references").entryInfoList({"*.md"}, QDir::Files, QDir::Name))
        out << fi.completeBaseName();
    return out;
}

QString title(const QString& topic)
{
    const QString t = text(topic);
    const QString first = t.section('\n', 0, 0);
    return first.startsWith("# ") ? first.mid(2).trimmed() : topic;
}

QString text(const QString& topic)
{
    if (!topic.isEmpty()) {
        if (topic.contains('/') || topic.contains('\\') || topic.contains("..")) return {};
        return readResource(kRoot + "/references/" + topic + ".md");
    }
    QString t = readResource(kRoot + "/SKILL.md");
    // Front matter (name, description) is for skill loaders, not for reading
    if (t.startsWith("---\n")) {
        const qsizetype end = t.indexOf("\n---\n", 4);
        if (end > 0) t = t.mid(end + 5).trimmed() + '\n';
    }
    return t;
}

namespace {

// One writer per skill folder at a time: two MCP servers start together after an update (two Claude sessions, Code and
// Desktop) and would delete each other's half-written copy. In the cache folder like the project locks, not in the
// skills folder, where Claude would see it.
std::unique_ptr<QLockFile> lockSkill(const QString& dir)
{
    const QDir locks(QDir(AppPaths::writable(QStandardPaths::GenericCacheLocation)).filePath("schneidi/locks"));
    locks.mkpath(".");
    const QByteArray key = QCryptographicHash::hash(QFileInfo(dir).absoluteFilePath().toUtf8(), QCryptographicHash::Sha1);
    auto l = std::make_unique<QLockFile>(locks.filePath("skill-" + QString::fromLatin1(key.toHex().left(16)) + ".lock"));
    l->setStaleLockTime(0); // stale only when its process is gone
    if (!l->tryLock(15000)) return nullptr;
    return l;
}

// The folder itself is a link (a symlink, a junction on Windows) to one somewhere else, e.g. to a checkout of schneidi
bool isLink(const QString& dir)
{
    const QFileInfo fi(dir);
    return fi.isSymLink() || fi.isJunction();
}

// Takes the link away, never what it points to (QDir::removeRecursively on a link empties its target)
bool removeLink(const QString& link)
{
    return QFile::remove(link) || QDir().rmdir(link); // (Windows: a link to a folder goes like a folder)
}

QByteArray recordOf(const QString& dir)
{
    QFile f(QDir(dir).filePath(kRecord)); // closed on return: Windows renames no folder with an open file in it
    return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed() : QByteArray();
}

// Copies the folder with everything in it to a new one in schneidi's data folder - not beside the skill, where Claude
// would load it as a second one. Files behind links are copied too, linked folders are linked again. Empty = failed
QString backUp(const QString& dir)
{
    const QDir root(QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("skill-backups"));
    const QString name = QFileInfo(dir).fileName() + '-' + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
    QString to = root.filePath(name);
    for (int i = 2; QFileInfo::exists(to); ++i) to = root.filePath(name + '-' + QString::number(i));
    const QDir from(dir), target(to);
    bool ok = QDir().mkpath(to);
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (ok && it.hasNext()) {
        const QString src = it.next(), dst = target.filePath(from.relativeFilePath(src));
        const QFileInfo fi(src);
        if (!fi.exists()) continue; // a link to nothing
        if (fi.isDir()) ok = isLink(src) ? QFile::link(fi.canonicalFilePath(), dst) : QDir().mkpath(dst);
        else ok = QFile::copy(src, dst);
    }
    if (ok) return to;
    QDir(to).removeRecursively();
    return {};
}

// Something in the folder that skillHash() leaves out and that is not a file manager's leftover: hidden files and folders
// of the user, linked folders. They do not stop a refresh, but they go into the copy (backUp) before it
bool hasHiddenOwn(const QString& dir)
{
    static const QStringList leftovers{kRecord, ".DS_Store", ".directory", ".localized", "desktop.ini", "Thumbs.db"};
    const QDir root(dir);
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next(), rel = root.relativeFilePath(path);
        const QFileInfo fi(path);
        // (a folder hidden by Windows' attribute: skillHash() does not look into it, its files need not be hidden)
        if (fi.isDir() ? isLink(path) || (fi.isHidden() && !fi.fileName().startsWith('.'))
                       : (rel.startsWith('.') || rel.contains(QLatin1String("/.")) || fi.isHidden()) // (Windows: an attribute)
                             && !leftovers.contains(fi.fileName()) && !fi.fileName().startsWith("._"))
            return true;
    }
    return false;
}

// Writes the whole skill into a folder beside dir first and swaps it in: a failure halfway (disk full, a file held
// open on Windows) leaves the old copy as it was instead of half a skill. What the user may have written into the old
// folder (it is neither the program's text nor what its record says) is kept (backUp)
bool installUnlocked(const QString& dir, QString* error, QString* backup)
{
    const QString tag = QString::number(QCoreApplication::applicationPid());
    const QString staging = dir + ".new-" + tag, old = dir + ".old-" + tag;
    QDir(staging).removeRecursively();
    const QDir target(staging);
    auto fail = [&](const QString& what) {
        if (error) *error = what;
        QDir(staging).removeRecursively();
        return false;
    };
    QDirIterator it(kRoot, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString src = it.next();
        const QString rel = src.mid(kRoot.size() + 1);
        const QString dst = target.filePath(rel);
        QDir().mkpath(QFileInfo(dst).absolutePath());
        QFile in(src);
        QSaveFile out(dst);
        if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly) || out.write(in.readAll()) < 0
            || !out.commit())
            return fail("cannot write " + QDir::toNativeSeparators(QDir(dir).filePath(rel)));
    }
    QSaveFile record(target.filePath(kRecord));
    if (!record.open(QIODevice::WriteOnly) || record.write(skillHash(kRoot)) < 0 || !record.commit())
        return fail("cannot write " + QDir::toNativeSeparators(QDir(dir).filePath(kRecord)));
    const bool link = isLink(dir), had = link || QFileInfo(dir).isDir();
    QString kept;
    if (had && !link) {
        const QByteArray now = skillHash(dir);
        if (now.isEmpty() || (now != skillHash(kRoot) && now != recordOf(dir)) || hasHiddenOwn(dir)) {
            kept = backUp(dir);
            if (kept.isEmpty()) return fail("cannot keep a copy of " + QDir::toNativeSeparators(dir) + ", so it stays as it is");
        }
    }
    const auto notReplaced = [&] {
        if (!kept.isEmpty()) QDir(kept).removeRecursively(); // the original stays: a copy per try would pile up
        return fail("cannot replace " + QDir::toNativeSeparators(dir));
    };
    if (had && !QDir().rename(dir, old)) return notReplaced();
    if (!QDir().rename(staging, dir)) {
        if (had && !QDir().rename(old, dir)) kept.clear(); // (put the old one back; if that fails too, the copy stays)
        return notReplaced();
    }
    if (link) removeLink(old);
    else if (had) QDir(old).removeRecursively();
    if (backup) *backup = kept;
    return true;
}

} // namespace

bool installSkill(const QString& dir, QString* error, QString* backup)
{
    QDir().mkpath(QFileInfo(dir).absolutePath());
    const auto lock = lockSkill(dir);
    if (!lock) {
        if (error) *error = "another schneidi is writing " + QDir::toNativeSeparators(dir) + " (try again)";
        return false;
    }
    return installUnlocked(dir, error, backup);
}

bool removeSkill(const QString& dir)
{
    if (isLink(dir)) return removeLink(dir);
    return !QFileInfo(dir).isDir() || QDir(dir).removeRecursively();
}

QByteArray skillHash(const QString& dir)
{
    const QDir root(dir);
    QStringList files;
    // Hidden files (.DS_Store, the record) do not count: a file manager's leftovers must not stop the refresh. By name:
    // for Windows a leading dot hides nothing
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        if (const QString rel = root.relativeFilePath(it.next()); !rel.startsWith('.') && !rel.contains(QLatin1String("/."))) files << rel;
    files.sort();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    for (const QString& rel : files) {
        QFile f(root.filePath(rel));
        if (!f.open(QIODevice::ReadOnly)) return {};
        const QByteArray data = f.readAll();
        // name and length before the content: moving text from one file into the next changes the hash too
        hash.addData(rel.toUtf8() + '\n' + QByteArray::number(data.size()) + '\n');
        hash.addData(data);
    }
    return hash.result().toHex();
}

SkillState refreshSkill(const QString& dir, QString* backup)
{
    const QDir target(dir);
    if (!QFileInfo(dir).isDir()) return SkillState::Missing;
    if (isLink(dir)) return SkillState::Linked; // the user's own set-up: a checkout, a folder shared by several programs
    if (skillHash(dir) == skillHash(kRoot)) return SkillState::Current; // the usual case, without a lock
    const auto lock = lockSkill(dir);
    if (!lock) return SkillState::Failed; // another one is on it
    const QByteArray now = skillHash(dir); // again under the lock: the other one may have just refreshed it
    if (now == skillHash(kRoot)) return SkillState::Current;
    const QByteArray record = recordOf(dir);
    if (!record.isEmpty()) {
        if (record != now) return SkillState::UserEdited; // changed since we wrote it: the user's now
    } else {
        // No record: installed by 0.29 or older, or not ours at all - ours names itself schneidi in its front matter
        QFile main(target.filePath("SKILL.md"));
        const QString head = main.open(QIODevice::ReadOnly) ? QString::fromUtf8(main.read(512)).replace("\r\n", "\n")
                                                            : QString();
        main.close(); // Windows renames no folder with an open file in it (installUnlocked)
        if (!head.startsWith("---\n") || !head.contains("\nname: schneidi\n")) return SkillState::Foreign;
    }
    QString error;
    return installUnlocked(dir, &error, backup) ? SkillState::Refreshed : SkillState::Failed;
}

} // namespace Cli::Guide
