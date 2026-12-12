// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Which Qt image format a picture file is opened with: QImageReader reader(path, StillFormat::of(path)).
//
// DNG photos go to our own developer (engine/DngImagePlugin) by a name nobody else has: the desktop's image plugins
// (KDE's kimg_raw with LibRaw) claim "dng" as well and come first, and a project would look different from computer to
// computer. Every other file: empty, Qt decides.

#include <QByteArray>
#include <QImageReader>
#include <QString>

namespace StillFormat {

inline constexpr char kDng[] = "schneidi-dng";

inline QByteArray of(const QString& path)
{
    return path.endsWith(QLatin1String(".dng"), Qt::CaseInsensitive) ? QByteArray(kDng) : QByteArray();
}

// As QImageReader::imageFormat(path): empty if no picture can be read from the file
inline QByteArray detect(const QString& path)
{
    const QByteArray own = of(path);
    if (own.isEmpty()) return QImageReader::imageFormat(path);
    return QImageReader(path, own).canRead() ? own : QByteArray();
}

} // namespace StillFormat
