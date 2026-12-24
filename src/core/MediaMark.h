// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What tells a media file's content from another one's under the same name: its size and a hash of samples of it (at most
// 256 KB read). Neither path nor time are in it, so a moved, copied or collected file keeps its mark.

#include "core/Types.h"

#include <QString>

namespace MediaMark {

QString of(const QString& path); // empty = not there or not readable
// Drops the beat grids whose file has another content now (true = there were some). A file that is missing or cannot be
// read, and a grid without a mark, prove nothing: kept
bool dropStaleBeats(MediaInfo& m);

} // namespace MediaMark
