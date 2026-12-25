// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What a file's picture stream is (Reader::open: size, frame rate, colour, length), read once and kept for all who ask:
// an export asked three times (smart render's colour vote, the writer's look at each file it may copy, the length of
// a transition's clips - there every picture worker on its own), each time 20-60 ms per file.

#include "engine/video/Reader.h"

#include <QString>
#include <QStringList>

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

namespace Video {

// Which file a path names right now, as the disk says it (FileStamp's stamp waits for a change to settle: too late here)
struct FileGeneration {
    qint64 size = -1, modified = 0, changed = 0; // ms; changed: also after a copy that keeps the date (not on
                                                 // Windows: Qt gives the modification time there)
    static FileGeneration of(const QString& path);
    bool operator==(const FileGeneration&) const = default;
};

struct SourceFacts {
    bool ok = false;
    QString error;    // !ok: why the file does not open
    Info info;        // ok only
    int codecId = 0;  // AVCodecID of the stream
    FileGeneration generation; // from before the file was opened
};

// Thread-safe. For the life of an export or a renderer: a file changed meanwhile keeps its facts until forget().
class SourceFactsCache {
public:
    // Opens the file at the first call (one decoder thread, no graphics card) and closes it again; a second caller
    // meanwhile waits for that one
    std::shared_ptr<const SourceFacts> of(const QString& path);
    // Opens those of `paths` not known yet, up to `threads` (at most kMostThreads) at once; returns when they are
    // known. cancel set: no further file is opened
    void prepare(const QStringList& paths, int threads, const std::atomic<bool>* cancel = nullptr);
    // of(), but a file written anew since the look at it, or one that did not open then, is looked at again
    std::shared_ptr<const SourceFacts> current(const QString& path);
    // The file was written anew: the next caller opens it again
    void forget(const QString& path);
    // Files opened so far
    int opened() const { return m_opened.load(); }

    static constexpr int kMostThreads = 6; // (each holds a few decoded pictures while it looks)

private:
    std::mutex m_mutex;
    std::condition_variable m_done;
    struct Entry {
        std::shared_ptr<const SourceFacts> facts; // nullptr = being opened
    };
    std::map<QString, std::shared_ptr<Entry>> m_entries;
    std::atomic<int> m_opened{0};
};

} // namespace Video
