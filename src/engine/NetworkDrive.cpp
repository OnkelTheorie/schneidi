// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/NetworkDrive.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMutex>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif !defined(Q_OS_LINUX)
#include <QStorageInfo>
#endif

namespace NetworkDrive {

namespace {

QMutex g_mutex;
QString g_pretend; // pretendForTest

// File systems whose files come over a network. "fuse" alone (a FUSE file system that does not say its kind) is not one:
// NTFS drives and encrypted folders come that way too
bool networkKind(const QByteArray& type)
{
    static const QList<QByteArray> kinds{"cifs", "smb3", "smbfs", "nfs", "nfs4", "afs", "ncpfs", "ceph", "glusterfs", "lustre",
                                         "beegfs", "davfs", "webdav", "afpfs", "9p", "fuse.sshfs", "fuse.rclone",
                                         "fuse.gvfsd-fuse", "fuse.kio-fuse", "fuse.smbnetfs", "fuse.davfs", "fuse.davfs2",
                                         "fuse.curlftpfs", "fuse.glusterfs", "fuse.ceph", "fuse.ceph-fuse", "fuse.s3fs",
                                         "fuse.juicefs"};
    return kinds.contains(type.toLower());
}

// mountinfo writes space, tab, newline and backslash as \040 \011 \012 \134
QByteArray unescaped(const QByteArray& s)
{
    QByteArray out;
    for (qsizetype i = 0; i < s.size(); ++i) {
        bool ok = false;
        const int code = s[i] == '\\' && i + 3 < s.size() ? s.mid(i + 1, 3).toInt(&ok, 8) : 0;
        if (ok) i += 3;
        out += ok ? char(code) : s[i];
    }
    return out;
}

bool below(const QString& path, const QString& folder)
{
    return path == folder || path.startsWith(folder.endsWith('/') ? folder : folder + '/');
}

bool bySystem(const QString& path)
{
#if defined(Q_OS_WIN)
    if (isUncPath(path)) return true;
    QString p = QDir::toNativeSeparators(path);
    if (p.startsWith(QLatin1String("\\\\?\\"))) p = p.mid(4);
    if (p.size() < 2 || p[1] != ':') return false;
    const wchar_t root[] = {wchar_t(p[0].unicode()), L':', L'\\', 0};
    return GetDriveTypeW(root) == DRIVE_REMOTE;
#elif defined(Q_OS_LINUX)
    QFile f(QStringLiteral("/proc/self/mountinfo")); // read afresh: a share can be mounted at any time
    return f.open(QIODevice::ReadOnly) && byMountTable(f.readAll(), path);
#else
    return networkKind(QStorageInfo(path).fileSystemType());
#endif
}

} // namespace

bool byMountTable(const QByteArray& mountinfo, const QString& path)
{
    // "36 35 98:0 /root /mount/point options [fields] - type source options"; a later line covers an earlier one
    qsizetype longest = -1;
    bool network = false;
    for (const QByteArray& line : mountinfo.split('\n')) {
        const qsizetype dash = line.indexOf(" - ");
        const QList<QByteArray> head = line.left(dash).split(' ');
        if (dash < 0 || head.size() < 5) continue;
        const QString point = QString::fromUtf8(unescaped(head[4]));
        if (point.size() < longest || !below(path, point)) continue;
        longest = point.size();
        network = networkKind(line.mid(dash + 3).split(' ').value(0));
    }
    return network;
}

bool isUncPath(const QString& path)
{
    QString p = path;
    p.replace('/', '\\');
    if (p.startsWith(QLatin1String("\\\\?\\UNC\\"), Qt::CaseInsensitive)) return true;
    return p.size() > 2 && p.startsWith(QLatin1String("\\\\")) && p[2] != '?' && p[2] != '.' && p[2] != '\\';
}

bool holds(const QString& path)
{
    const QFileInfo fi(path);
    const QString plain = QDir::cleanPath(fi.absoluteFilePath());
    {
        QMutexLocker lock(&g_mutex);
        if (!g_pretend.isEmpty() && below(plain, g_pretend)) return true;
    }
    if (bySystem(plain)) return true;
    // A link on the own disk to a file or folder on a share
    const QString target = fi.canonicalFilePath();
    return !target.isEmpty() && target != plain && bySystem(target);
}

void pretendForTest(const QString& folder)
{
    QMutexLocker lock(&g_mutex);
    g_pretend = folder;
}

} // namespace NetworkDrive
