// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The key frame pictures of a file's filmstrip (engine/MediaCache) on disk, like its waveform: the key frame pass reads
// the whole film (GB, from a network share at full speed), once per film is enough.
//
// One file per film, project frame rate and picture size: the pictures as JPEG one after another (~4 KB each, two hours
// of film ~15 MB), then the index, then a fixed end mark. It appears under its name only when the pass has got to the
// film's end (QSaveFile), so an interrupted pass leaves nothing; a file without a sound index is ignored. The pictures
// are read one by one when asked for, not kept in memory.

#include "core/ProjectFormat.h"

#include <QImage>
#include <QSaveFile>
#include <QSize>
#include <QString>
#include <QVector>

#include <functional>
#include <memory>

class QFile;

namespace FilmstripStore {

constexpr qint64 kMaxBytes = 512LL << 20; // the folder's limit: the files not used for longest go first

// Where the filmstrip of `path` as it is on the disk now (size, modification time) belongs. Looks at the file: not on
// the UI thread. coarse: the key frames spread over it alone (network drives), a file of its own: never taken for the
// whole strip
QString file(const QString& path, const FrameRate& rate, const QSize& box, bool coarse = false);
QString folder();

class Strip {
public:
    // nullptr: none stored, damaged or cut off
    static std::shared_ptr<const Strip> load(const QString& file);

    const QVector<int>& frames() const { return m_frames; } // project frames of the key frames, ascending
    bool has(int frame) const;
    QImage picture(int frame) const; // from the disk; null: not in it, or the file is gone or damaged by now
    // Every `step`th picture; returning false stops. false: a picture was damaged
    bool pictures(int step, const std::function<bool(int frame, const QImage&)>& onPicture) const;

private:
    struct Entry {
        qint64 at = 0;
        qint32 size = 0;
        quint16 sum = 0;
    };
    QImage read(QFile& f, qsizetype i) const;
    QString m_file;
    QVector<int> m_frames;
    QVector<Entry> m_entries;
};

// Writes a strip picture by picture; without commit() nothing is kept
class Writer {
public:
    explicit Writer(const QString& file);
    // In ascending order: a frame at or before the last one is left out (a pass going on starts at its last key frame).
    // Pictures closer than about half a second are thinned out (every frame of an intra-only file is a key frame).
    void add(int frame, double seconds, const QImage& img);
    // The finished strip, at once under its name; removes the oldest files above `maxBytes`
    bool commit(qint64 maxBytes = kMaxBytes);
    QString file() const { return m_out.fileName(); }

private:
    QSaveFile m_out;
    bool m_ok = false;
    double m_lastSeconds = 0;
    QVector<int> m_frames;
    QByteArray m_index;
};

} // namespace FilmstripStore
