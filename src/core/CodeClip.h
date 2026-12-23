// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Code clips (0.30, TitleKind::Code) without pixels: the scene a new one starts with (drawing: engine/picture/CodeScene.h)

#include <QFile>
#include <QString>

namespace CodeClip {

// schneidi's own script: trusted in every project (core/CodeTrust.cpp)
inline QString starter()
{
    QFile f(QStringLiteral(":/codeclip/starter.js"));
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).replace(QLatin1String("\r\n"), QLatin1String("\n")) : QString();
}

} // namespace CodeClip
