// SPDX-License-Identifier: AGPL-3.0-only
#include "cli/Guide.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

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

bool installSkill(const QString& dir, QString* error)
{
    QDir target(dir);
    if (target.exists() && !target.removeRecursively()) {
        if (error) *error = "cannot replace " + QDir::toNativeSeparators(dir);
        return false;
    }
    QDirIterator it(kRoot, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString src = it.next();
        const QString dst = target.filePath(src.mid(kRoot.size() + 1));
        QDir().mkpath(QFileInfo(dst).absolutePath());
        QFile in(src);
        QSaveFile out(dst);
        if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly) || out.write(in.readAll()) < 0
            || !out.commit()) {
            if (error) *error = "cannot write " + QDir::toNativeSeparators(dst);
            return false;
        }
    }
    QSaveFile record(target.filePath(kRecord));
    if (!record.open(QIODevice::WriteOnly) || record.write(skillHash(kRoot)) < 0 || !record.commit()) {
        if (error) *error = "cannot write " + QDir::toNativeSeparators(target.filePath(kRecord));
        return false;
    }
    return true;
}

QByteArray skillHash(const QString& dir)
{
    const QDir root(dir);
    QStringList files;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext())
        if (const QString rel = root.relativeFilePath(it.next()); rel != kRecord) files << rel;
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
    const QByteArray now = skillHash(dir);
    if (now == skillHash(kRoot)) return SkillState::Current;
    QFile recordFile(target.filePath(kRecord));
    const QByteArray record = recordFile.open(QIODevice::ReadOnly) ? recordFile.readAll().trimmed() : QByteArray();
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
    return installSkill(dir, &error) ? SkillState::Refreshed : SkillState::Failed;
}

} // namespace Cli::Guide
