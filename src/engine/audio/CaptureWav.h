// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <QByteArray>
#include <QtEndian>
#include <cstring>
#include <limits>

namespace Audio::CaptureWav {

// Reserve the ds64 chunk at the start of every take. Promoting RIFF to RF64 can
// then update just the header, including the periodic crash-recovery checkpoint.
inline constexpr int headerBytes = 80;

inline QByteArray header(int rate, int channels, quint64 dataBytes)
{
    const quint64 riffBytes = headerBytes - 8 + dataBytes + (dataBytes & 1);
    constexpr quint32 sentinel = std::numeric_limits<quint32>::max();
    const bool rf64 = riffBytes >= sentinel;
    QByteArray h(headerBytes, '\0');
    auto u32 = [&](int at, quint32 v) { qToLittleEndian(v, h.data() + at); };
    auto u16 = [&](int at, quint16 v) { qToLittleEndian(v, h.data() + at); };
    std::memcpy(h.data(), rf64 ? "RF64" : "RIFF", 4);
    u32(4, rf64 ? sentinel : quint32(riffBytes));
    std::memcpy(h.data() + 8, "WAVE", 4);
    std::memcpy(h.data() + 12, rf64 ? "ds64" : "JUNK", 4);
    u32(16, 28);
    const int block = channels * 3;
    if (rf64) {
        qToLittleEndian(riffBytes, h.data() + 20);
        qToLittleEndian(dataBytes, h.data() + 28);
        qToLittleEndian(dataBytes / block, h.data() + 36);
    }
    std::memcpy(h.data() + 48, "fmt ", 4);
    u32(52, 16);
    u16(56, 1); // PCM
    u16(58, quint16(channels));
    u32(60, quint32(rate));
    u32(64, quint32(rate * block));
    u16(68, quint16(block));
    u16(70, 24);
    std::memcpy(h.data() + 72, "data", 4);
    u32(76, rf64 ? sentinel : quint32(dataBytes));
    return h;
}

} // namespace Audio::CaptureWav
