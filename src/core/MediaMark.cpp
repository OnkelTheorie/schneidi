// SPDX-License-Identifier: AGPL-3.0-only
#include "core/MediaMark.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

#include <algorithm>

namespace MediaMark {

QString of(const QString& path)
{
    constexpr qint64 kPieces = 16, kPiece = 16384; // spread over the file, its start and end among them
    QFile f(path);
    if (!QFileInfo(path).isFile() || !f.open(QIODevice::ReadOnly)) return {};
    const qint64 size = f.size();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    const bool whole = size <= kPieces * kPiece;
    for (qint64 i = 0; i < (whole ? 1 : kPieces); ++i) {
        const qint64 at = whole ? 0 : (size - kPiece) / (kPieces - 1) * i + (i == kPieces - 1 ? (size - kPiece) % (kPieces - 1) : 0);
        const qint64 want = whole ? size : kPiece;
        if (!f.seek(at)) return {};
        const QByteArray bytes = f.read(want);
        if (bytes.size() != want) return {};
        hash.addData(bytes);
    }
    return QString::number(size) + QLatin1Char('-') + QString::fromLatin1(hash.result().toHex());
}

bool dropStaleBeats(MediaInfo& m)
{
    if (std::all_of(m.beats.cbegin(), m.beats.cend(), [](const MediaBeats& b) { return b.file.isEmpty(); })) return false;
    const QString now = of(m.path);
    return !now.isEmpty() && m.beats.removeIf([&](const MediaBeats& b) { return !b.file.isEmpty() && b.file != now; }) > 0;
}

} // namespace MediaMark
