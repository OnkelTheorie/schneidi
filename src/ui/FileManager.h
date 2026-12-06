// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <QString>
#include <QStringList>

// Media files outside schneidi: open a file with the program the system has for it, or show it in the file manager
// with the file selected (Windows Explorer, macOS Finder, on Linux the file manager over its D-Bus interface; where
// none answers, the folder is opened).
namespace FileManager {

void open(const QString& path);
void reveal(const QString& path);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
void revealWithLauncher(const QString& path, bool (*launch)(const QString&, const QStringList&));
#endif

} // namespace FileManager
