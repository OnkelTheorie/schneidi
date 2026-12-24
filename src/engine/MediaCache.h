// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Thumbnails (filmstrips) and waveforms for the timeline.
// Computed asynchronously in own threads, the UI only queries and
// is notified via updated() when something new is ready.
//
// Filmstrips fast: one pass per file that only decodes the keyframes (engine/video/Thumbnails, inside the program: no
// process per file; one image per keyframe, ~20 ms instead of ~150–700 ms for an exactly sought 4K frame). One file at a
// time. Exact frames are only loaded afterwards if the keyframe is further away than the tile spacing (zoomed in far).
// Coarse first: a file of 2 minutes or more first gets 32 to 128 key frames spread over its length (Video::keyFramesAt,
// a seek each), so a film zoomed out shows a picture on every tile at once instead of filling in from the left over its
// whole pass. Every newly asked file gets that (or, when short, its whole pass) before the long passes run; a long pass
// pauses for a file asked for meanwhile and goes on where it stopped.
// A film on a network drive (engine/NetworkDrive) gets the coarse key frames only, a short one too: its whole pass would
// pull the film over the network. Zoomed in, the visible tiles ask for their exact frames.
// A finished pass is kept on disk (engine/FilmstripStore): the next opening takes the pictures from there and does not
// read the film again, nor does a picture the memory cache has dropped.

#include "core/ProjectFormat.h"
#include "engine/FilmstripStore.h"

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVector>
#include <QWaitCondition>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>

class GradedThumbs;
class QThread;

struct Waveform {
    static constexpr int kBucketsPerFrame = 8;
    // levels[0]: one peak value (0..255) per bucket, levels[k]: 2 buckets combined each
    QVector<QVector<quint8>> levels;
    int frames = 0;     // this many frames are already computed
    bool complete = false;
};

class MediaCache : public QObject {
    Q_OBJECT
public:
    static constexpr int kThumbHeight = 90;

    explicit MediaCache(QObject* parent = nullptr);
    ~MediaCache() override;

    // Returns the image for (file, source frame) if already computed; otherwise it is requested.
    // Until then the image of the previous keyframe comes (or an empty one). tolerance: by this many frames the
    // keyframe may lie before the wanted frame without the exact frame being computed. earliest: a keyframe before
    // it is never used, not even for a moment (the clip starts there: e.g. a piece split at a scene cut must not show
    // the scene before it); -1 = any.
    QImage thumbnail(const QString& path, int frame, int tolerance = 1, int earliest = -1);
    // Only look up, request nothing (for substitute images from coarser levels)
    QImage cachedThumbnail(const QString& path, int frame);

    // Waveform (possibly still incomplete) or nullptr; requests it if needed. stream: audio stream of the file (0 =
    // first); channels: only these channels of it (Clip::sourceChannels, channel routing; empty = all), the peaks of
    // exactly what the clip plays (one channel = in the middle, -3 dB). Routed waveforms are combined from the peaks
    // of every channel of the stream, decoded once per stream and kept on disk: all routings of a stream share them.
    // Unrouted: the stream as the mixer reads it in stereo (its own cache file, as before 0.23).
    std::shared_ptr<const Waveform> waveform(const QString& path, int stream = 0, const QVector<int>& channels = {});

    // Streams decoded for waveforms so far (tests: two routings of one stream decode it once)
    int waveDecodes() const { return m_waveDecodes.load(); }
    // Bytes of per-channel peaks read from disk for routed waveforms (tests: only the routed channels are read)
    qint64 channelBytesRead() const { return m_channelBytesRead.load(); }
    // Disk cache file of the per-channel peaks of a stream (tests: an old or damaged file there is rebuilt)
    static QString channelPeaksFile(const QString& path, int stream, const FrameRate& rate);

    // Files whose sound or pictures are being read in right now (not what comes from the disk cache); readingChanged tells
    struct Reading {
        QString path;
        bool waveform = false, filmstrip = false;
    };
    QVector<Reading> reading();

    // Project settings changed: frames count in the new frame rate, images in the new aspect ratio
    // -> discard everything computed (waveforms on disk are separated by frame rate)
    void setFormat(const ProjectFormat& format);

    // Drops what was computed of `path` (overwritten under its name: FileStamp tells); its pictures come again
    void invalidateFile(const QString& path);

    // Another project was opened, it uses these files: reading the others in ends at once and what was computed of them
    // is dropped (finished ones come back from the disk). Files both projects use stay, a pass under way goes on
    void keepOnly(const QSet<QString>& paths);

    // Tests: the key frame pass of `path` waits after `after` pictures until released (empty path = none, release);
    // how many exact frames (read from the film, not from its stored strip) were requested so far
    void holdFinePassForTest(const QString& path, int after);
    void forgetPicturesForTest(); // as if the memory cache had dropped them all
    int exactRequestsForTest() const { return m_exactRequests.load(); }

    // Filmstrip tiles with each clip's Color page grade (engine/GradedThumbs); its updates come as updated()
    GradedThumbs* graded() const { return m_graded; }

signals:
    void updated(); // queued from the worker threads
    void readingChanged(); // likewise

private:
    struct ThumbJob {
        QString path;
        int frame;
    };
    struct KeyIndex {
        QVector<int> frames; // source frames of the already decoded keyframes (ascending; coarse ones too)
        // The pass in file order has reported every key frame before this frame (coarse key frames say nothing about
        // what lies between them): exact frames are asked for only behind it, ahead of it the pass brings the key frames
        int passedFrame = -1;
        double passedSeconds = 0; // the time of that key frame: where a paused pass goes on
        bool done = false;
        std::shared_ptr<const FilmstripStore::Strip> stored; // its pictures on disk (once the pass is done)
        bool failed = false; // no key frame pictures (no video, unreadable) -> exact frames only
    };
    static QString thumbKey(const QString& path, int frame);
    void forget(const std::function<bool(const QString& path)>& which); // everything of these files (m_mutex held)
    void queueThumb(const QString& path, int frame, bool exact = true); // exact: from the film, not its stored strip
    void thumbLoop();
    void stripLoop();
    // The filmstrip of `path` from the disk into the index and the cache; false: none there
    bool loadStrip(const QString& path, const QString& file, int gen, int fileGen);
    // A key frame picture into the index and the cache (m_mutex held); inOrder: from the pass in file order. false: the
    // result is stale (quit, new format or file)
    bool keepKeyFrame(const QString& path, int gen, int fileGen, int frame, double seconds, const QImage& img, bool inOrder);
    void waveLoop();
    // Is the job of `path` begun at these generations no longer wanted? Takes m_mutex (ReadPace::Scope's question)
    bool dropped(const QString& path, int gen, int fileGen);

    QMutex m_mutex;
    QWaitCondition m_thumbCond;
    QWaitCondition m_waveCond;
    bool m_quit = false;
    ProjectFormat m_format;
    int m_generation = 0; // counts format changes; older results from the threads are discarded
    QHash<QString, int> m_fileGeneration; // per file: counts invalidateFile(); older results of it are discarded
    bool stale(int gen, const QString& path, int fileGen) const // m_mutex held
    {
        return gen != m_generation || fileGen != m_fileGeneration.value(path);
    }

    QCache<QString, QImage> m_thumbs;
    std::deque<ThumbJob> m_thumbJobs; // front = newest request (processed first)
    QSet<QString> m_thumbPending;

    QHash<QString, KeyIndex> m_keys;
    std::deque<QString> m_stripJobs; // newly asked files: coarse key frames (a short file: its whole pass) first
    std::deque<QString> m_fineJobs;  // then the whole key frame pass of the long ones
    QWaitCondition m_stripCond;

    QString m_holdPath; // holdFinePassForTest
    int m_holdAfter = 0;
    std::atomic<int> m_exactRequests{0};

    std::atomic<int> m_waveDecodes{0};
    std::atomic<qint64> m_channelBytesRead{0};
    // The routed waveform's thread part: per-channel peaks from disk (only the routed channels) or a decode, then combined
    void routedWave(const QString& key, const QString& path, int stream, const QVector<int>& pick,
                    const ProjectFormat& format, int gen, int fileGen);

    QString m_waveReading, m_stripReading; // the files the threads read now (empty: none)
    void setReading(QString& which, const QString& path);

    QHash<QString, std::shared_ptr<const Waveform>> m_waves;
    std::deque<QString> m_waveJobs;
    QSet<QString> m_waveRequested;

    QThread* m_thumbThread = nullptr;
    QThread* m_stripThread = nullptr;
    QThread* m_waveThread = nullptr;
    GradedThumbs* m_graded = nullptr;
    int m_stampObserver = 0;
};
