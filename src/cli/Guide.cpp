// SPDX-License-Identifier: AGPL-3.0-only
#include "cli/Guide.h"

#include "core/AppPaths.h"

#include <QCoreApplication>
#include <QCryptographicHash>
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

// Writes the whole skill into a folder beside dir first and swaps it in: a failure halfway (disk full, a file held
// open on Windows) leaves the old copy as it was instead of half a skill
bool installUnlocked(const QString& dir, QString* error)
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
    const bool had = QFileInfo(dir).isDir();
    if (had && !QDir().rename(dir, old)) return fail("cannot replace " + QDir::toNativeSeparators(dir));
    if (!QDir().rename(staging, dir)) {
        if (had) QDir().rename(old, dir); // put the old copy back
        return fail("cannot replace " + QDir::toNativeSeparators(dir));
    }
    if (had) QDir(old).removeRecursively();
    return true;
}

} // namespace

bool installSkill(const QString& dir, QString* error)
{
    QDir().mkpath(QFileInfo(dir).absolutePath());
    const auto lock = lockSkill(dir);
    if (!lock) {
        if (error) *error = "another schneidi is writing " + QDir::toNativeSeparators(dir) + " (try again)";
        return false;
    }
    return installUnlocked(dir, error);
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

SkillState refreshSkill(const QString& dir)
{
    const QDir target(dir);
    if (!QFileInfo(dir).isDir()) return SkillState::Missing;
    if (skillHash(dir) == skillHash(kRoot)) return SkillState::Current; // the usual case, without a lock
    const auto lock = lockSkill(dir);
    if (!lock) return SkillState::Failed; // another one is on it
    const QByteArray now = skillHash(dir); // again under the lock: the other one may have just refreshed it
    if (now == skillHash(kRoot)) return SkillState::Current;
    QFile recordFile(target.filePath(kRecord));
    const QByteArray record = recordFile.open(QIODevice::ReadOnly) ? recordFile.readAll().trimmed() : QByteArray();
    recordFile.close(); // Windows renames no folder with an open file in it (installUnlocked)
    if (!record.isEmpty()) {
        if (record != now) return SkillState::UserEdited; // changed since we wrote it: the user's now
    } else {
        // No record: installed by 0.29 or older, or not ours at all - ours names itself schneidi in its front matter
        QFile main(target.filePath("SKILL.md"));
        const QString head = main.open(QIODevice::ReadOnly) ? QString::fromUtf8(main.read(512)).replace("\r\n", "\n")
                                                            : QString();
        if (!head.startsWith("---\n") || !head.contains("\nname: schneidi\n")) return SkillState::Foreign;
    }
    QString error;
    return installUnlocked(dir, &error) ? SkillState::Refreshed : SkillState::Failed;
}

} // namespace Cli::Guide
