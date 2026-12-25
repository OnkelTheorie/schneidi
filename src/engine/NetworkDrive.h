// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Does a file lie on a network drive (SMB, NFS, sshfs, a UNC path, a mapped drive letter)? Background reading is
// gentler there: only spread key frames for a filmstrip, and the speed limit (engine/ReadPace) covers these by default.

#include <QByteArray>
#include <QString>

namespace NetworkDrive {

// Worker threads only: following a symbolic link asks the drive, and a share that is gone can hang for a minute.
// The drive kind itself comes from the system's own table (Linux: mountinfo, Windows: the drive letter), without a word
// to the server.
bool holds(const QString& path);

// The parts holds() is made of (tests)
// `path` (absolute) by a Linux mount table (/proc/self/mountinfo): the kind of the innermost mount it lies in
bool byMountTable(const QByteArray& mountinfo, const QString& path);
// \\server\share\…, //server/share/…, \\?\UNC\…; not \\?\C:\… or \\.\…
bool isUncPath(const QString& path);

// Tests: everything below `folder` counts as a network drive (empty: nothing extra)
void pretendForTest(const QString& folder);

} // namespace NetworkDrive
