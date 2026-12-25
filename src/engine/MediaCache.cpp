// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/MediaCache.h"
#include "core/AppPaths.h"
#include "core/Slideshow.h"
#include "engine/picture/MediaStills.h"

#include "engine/ClipFormat.h"
#include "engine/ProxyManager.h"
#include "engine/audio/Reader.h"
#include "engine/Background.h"
#include "engine/FileStamp.h"
#include "engine/GradedThumbs.h"
#include "engine/NetworkDrive.h"
#include "engine/ReadPace.h"
#include "engine/video/Thumbnails.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

namespace {

constexpr size_t kMaxThumbJobs = 96;

// Coarse key frames for files of this length or more (a shorter one's key frame pass is quick)
constexpr double kCoarseMinSeconds = 120;

// Spots of the coarse pass over a file of `seconds`: one about every 20 s, 32 to 128; none for a short file
std::vector<double> coarseSpots(double seconds)
{
    if (!(seconds >= kCoarseMinSeconds)) return {};
    const int n = std::clamp(int(seconds / 20), 32, 128);
    std::vector<double> at(size_t(n), 0.0);
    for (int i = 0; i < n; ++i) at[size_t(i)] = seconds * i / n;
    return at;
}

// The same on a network drive, where the whole pass never follows: a short file gets its spots too, one a second up to
// 32. None without a length (a raw stream cannot seek either: its whole pass is the only way)
std::vector<double> coarseOnlySpots(double seconds)
{
    if (!(seconds > 0) || seconds >= kCoarseMinSeconds) return coarseSpots(seconds);
    const int n = std::clamp(int(std::ceil(seconds)), 1, 32);
    std::vector<double> at(size_t(n), 0.0);
    for (int i = 0; i < n; ++i) at[size_t(i)] = seconds * i / n;
    return at;
}

constexpr int kThumbCacheKB = 160 * 1024;

// A stored filmstrip: at most this many pictures are put into memory at once (~30 MB), spread over the file; the ones
// between come from the disk when a tile asks for them
constexpr int kStripPreload = 512;

QVector<QVector<quint8>> buildLevels(QVector<quint8> base)
{
    QVector<QVector<quint8>> levels;
    levels << std::move(base);
    while (levels.last().size() > 1) {
        const QVector<quint8>& prev = levels.last();
        QVector<quint8> next((prev.size() + 1) / 2);
        for (int i = 0; i < next.size(); ++i) {
            const int a = prev[2 * i];
            const int b = 2 * i + 1 < prev.size() ? prev[2 * i + 1] : 0;
            next[i] = quint8(std::max(a, b));
        }
        levels << std::move(next);
    }
    return levels;
}

QString peaksDir()
{
    const QString dir = AppPaths::writable(QStandardPaths::CacheLocation) + "/peaks";
    QDir().mkpath(dir);
    return dir;
}

QString fileId(const QString& path, const FrameRate& rate)
{
    const QFileInfo fi(path);
    return QString("%1|%2|%3|%4|%5")
        .arg(fi.absoluteFilePath())
        .arg(fi.size())
        .arg(fi.lastModified().toMSecsSinceEpoch())
        .arg(QString("%1/%2").arg(rate.num).arg(rate.den))
        .arg(Waveform::kBucketsPerFrame);
}

// Disk cache for unrouted waveforms: key from path, size and modification time. Further streams with a suffix so that
// existing waveforms (stream 0) stay valid; "own|": the sound as the own audio engine places it (entries without it
// came from the sound path before 0.10). Routed waveforms (0.23 multichannel: "c<channels>|" entries) are no longer
// written here but combined from the per-channel file (channelPeaksFile); their old files are simply never read.
QString waveCacheFile(const QString& path, int stream, const FrameRate& rate)
{
    const QString id = QStringLiteral("own|") + (stream > 0 ? QString("s%1|").arg(stream) : QString()) + fileId(path, rate);
    return peaksDir() + "/" + QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex() + ".peaks";
}

constexpr quint32 kWaveMagic = 0x53574631;    // "SWF1": one peak array (unrouted waveform)
constexpr quint32 kChannelMagic = 0x53574632; // "SWF2": per-channel peaks of a stream
constexpr qint32 kChannelVersion = 1;
constexpr int kMaxChannels = 256;

// Peak of a sample (0..1) as 0..255, as the s16 path did
quint8 peakValue(float peak) { return quint8(std::min(255, int(std::min(peak, 1.f) * 32767.f) >> 7)); }

bool loadWave(const QString& file, Waveform& w)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QDataStream in(&f);
    quint32 magic = 0;
    qint32 frames = 0;
    QByteArray data;
    in >> magic >> frames >> data;
    if (magic != kWaveMagic || in.status() != QDataStream::Ok
        || data.size() != frames * Waveform::kBucketsPerFrame)
        return false;
    w.levels = buildLevels(QVector<quint8>(data.begin(), data.end()));
    w.frames = frames;
    w.complete = true;
    return true;
}

void saveWave(const QString& file, const QVector<quint8>& base, int frames)
{
    QSaveFile f(file);
    if (!f.open(QIODevice::WriteOnly)) return;
    QDataStream out(&f);
    out << kWaveMagic << qint32(frames)
        << QByteArray(reinterpret_cast<const char*>(base.constData()), base.size());
    f.commit();
}

// Per-channel peaks: magic, version, channels, frames, then channel after channel (frames * kBucketsPerFrame each).
// Anything else (an SWF1 file, another version, a short file) is not read: the peaks are decoded again.
// Only the channels in `pick` are read (the others stay empty in `base`, which still has one entry per channel):
// a 32-channel recorder of 3 h would otherwise hold ~166 MB for the two channels a clip plays. `bytesRead` counts them.
bool loadChannelPeaks(const QString& file, const QVector<int>& pick, int& frames, QVector<QVector<quint8>>& base,
                      qint64* bytesRead = nullptr)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QDataStream in(&f);
    quint32 magic = 0;
    qint32 version = 0, channels = 0, count = 0;
    in >> magic >> version;
    if (magic != kChannelMagic || version != kChannelVersion) return false;
    in >> channels >> count;
    if (in.status() != QDataStream::Ok || channels < 1 || channels > kMaxChannels || count < 0) return false;
    // The QByteArray QDataStream wrote: its length (32 bit, or the 64-bit form past 4 GB), then the bytes
    quint32 shortSize = 0;
    in >> shortSize;
    qint64 size = shortSize;
    if (shortSize == 0xfffffffeu) {
        qint64 longSize = 0;
        in >> longSize;
        size = longSize;
    }
    const qint64 per = qint64(count) * Waveform::kBucketsPerFrame;
    const qint64 from = f.pos();
    if (in.status() != QDataStream::Ok || size != per * channels || f.size() < from + size) return false;
    base = QVector<QVector<quint8>>(channels);
    for (int i = 0; i < pick.size() && i < 2; ++i) { // combinePeaks uses the first two
        const int c = pick[i];
        if (c < 0 || c >= channels || !base[c].isEmpty() || per == 0) continue;
        if (!f.seek(from + per * c)) return false;
        const QByteArray data = f.read(per);
        if (data.size() != per) return false;
        base[c] = QVector<quint8>(data.begin(), data.end());
        if (bytesRead) *bytesRead += per;
    }
    frames = count;
    return true;
}

bool saveChannelPeaks(const QString& file, int frames, const QVector<QVector<quint8>>& base)
{
    QByteArray data;
    data.reserve(qsizetype(base.size()) * frames * Waveform::kBucketsPerFrame);
    for (const QVector<quint8>& ch : base) data.append(reinterpret_cast<const char*>(ch.constData()), ch.size());
    QSaveFile f(file);
    if (!f.open(QIODevice::WriteOnly)) return false;
    QDataStream out(&f);
    out << kChannelMagic << kChannelVersion << qint32(base.size()) << qint32(frames) << data;
    return f.commit();
}

// The waveform of the routed channels `pick` (Audio::Reader::Options::pick: the first two count; one alone plays in the
// middle at -3 dB each side, so its peak too) from per-channel peaks, frames [0, frames). A channel the stream lacks
// is silent.
QVector<quint8> combinePeaks(const QVector<QVector<quint8>>& base, int frames, QVector<int> pick)
{
    constexpr int N = Waveform::kBucketsPerFrame;
    if (pick.size() > 2) pick.resize(2);
    QVector<quint8> out(qsizetype(frames) * N, 0);
    const bool middle = pick.size() == 1;
    for (int ch : pick) {
        if (ch < 0 || ch >= base.size()) continue;
        const quint8* in = base[ch].constData();
        const qsizetype n = std::min<qsizetype>(out.size(), base[ch].size());
        for (qsizetype i = 0; i < n; ++i) {
            const int v = middle ? (in[i] * 46341 + 32768) >> 16 : in[i]; // 46341 / 65536 = 0.70711
            out[i] = quint8(std::max<int>(out[i], v));
        }
    }
    return out;
}

QSize thumbSize(const ProjectFormat& format)
{
    // In the project's aspect ratio, at least as large as a 16:9 tile
    // (the timeline crops the middle; so portrait is somewhat taller)
    const QSize s = format.size().scaled(MediaCache::kThumbHeight * 16 / 9, MediaCache::kThumbHeight, Qt::KeepAspectRatioByExpanding);
    return QSize(std::max(2, s.width()), std::max(2, s.height()));
}

// The path in a key: before "#<frame>" of a picture (thumbKey), before the \0 of a waveform (waveform())
QString thumbPath(const QString& key) { return key.left(key.lastIndexOf('#')); }
QString wavePath(const QString& key) { return key.section(QChar(0), 0, 0); }

} // namespace

MediaCache::MediaCache(QObject* parent) : QObject(parent)
{
    m_thumbs.setMaxCost(kThumbCacheKB);
    m_graded = new GradedThumbs(this);
    connect(m_graded, &GradedThumbs::updated, this, &MediaCache::updated);
    // A media file overwritten under its name (seen by any reader, any thread): drop it all on the UI thread
    m_stampObserver = FileStamp::addObserver([this](const QString& path) {
        QMetaObject::invokeMethod(this, [this, path] { invalidateFile(path); }, Qt::QueuedConnection);
    });
    m_thumbThread = QThread::create([this] {
        Background::lowerThisThread(Background::Level::Low);
        thumbLoop();
    });
    m_stripThread = QThread::create([this] {
        Background::lowerThisThread(Background::Level::Low); // also the decoder threads it starts (inherit the nice value)
        stripLoop();
    });
    m_waveThread = QThread::create([this] {
        Background::lowerThisThread(Background::Level::Lowest);
        waveLoop();
    });
    m_thumbThread->start(QThread::LowPriority);
    m_stripThread->start(QThread::LowPriority);
    m_waveThread->start(QThread::LowestPriority);
}

MediaCache::~MediaCache()
{
    FileStamp::removeObserver(m_stampObserver);
    {
        QMutexLocker lock(&m_mutex);
        m_quit = true;
    }
    m_thumbCond.wakeAll();
    m_stripCond.wakeAll();
    m_waveCond.wakeAll();
    ReadPace::wake(); // a reader waiting for the speed limit ends
    m_thumbThread->wait();
    m_stripThread->wait();
    m_waveThread->wait();
    delete m_thumbThread;
    delete m_stripThread;
    delete m_waveThread;
}

QString MediaCache::thumbKey(const QString& path, int frame)
{
    return path + '#' + QString::number(frame);
}

QImage MediaCache::cachedThumbnail(const QString& path, int frame)
{
    QMutexLocker lock(&m_mutex);
    if (const QImage* img = m_thumbs.object(thumbKey(path, frame))) return *img;
    return {};
}

QImage MediaCache::thumbnail(const QString& path, int frame, int tolerance, int earliest)
{
    FileStamp::lookLater(path); // an overwritten file is noticed (throttled, on a pool thread: no stat here)
    QMutexLocker lock(&m_mutex);
    if (const QImage* img = m_thumbs.object(thumbKey(path, frame))) return *img;

    auto it = m_keys.find(path);
    if (it == m_keys.end()) { // first look at the file -> start the keyframe pass
        it = m_keys.insert(path, {});
        if (Slideshow::isImageFile(path)) {
            // A photo has no key frames to look for: its tile comes from the picture engine, as the preview's picture
            // does (FFmpeg reads a JPEG without its colour profile and a camera raw without our developer)
            it->done = it->failed = true;
        } else {
            m_stripJobs.push_back(path);
            m_stripCond.wakeOne();
        }
    }
    const KeyIndex& ki = *it;
    const auto next = std::upper_bound(ki.frames.cbegin(), ki.frames.cend(), frame);
    QImage approx;
    bool enough = false;
    if (next != ki.frames.cbegin() && *(next - 1) >= earliest) {
        const int key = *(next - 1);
        const bool close = frame - key < tolerance; // error smaller than the tile spacing -> not visible
        if (const QImage* img = m_thumbs.object(thumbKey(path, key))) {
            approx = *img;
            enough = close;
        } else if (ki.stored && ki.stored->has(key)) {
            if (close) {
                queueThumb(path, key, false); // its picture is on disk: the film is not read
                enough = true;
            }
            // Until then an earlier one near it
            auto before = next - 1;
            for (int n = 0; n < 32 && approx.isNull() && before != ki.frames.cbegin() && *(before - 1) >= earliest; ++n)
                if (const QImage* img = m_thumbs.object(thumbKey(path, *--before))) approx = *img;
        }
    }
    // Exact frame only if the keyframe pass in file order has already passed this spot (or failed): ahead of it a
    // coarse key frame stands in, the pass brings the ones between
    const bool passed = ki.done || frame < ki.passedFrame;
    if (!enough && (ki.failed || passed)) queueThumb(path, frame);
    return approx;
}

void MediaCache::queueThumb(const QString& path, int frame, bool exact)
{
    const QString key = thumbKey(path, frame);
    if (m_thumbPending.contains(key)) return;
    m_thumbPending.insert(key);
    if (exact) ++m_exactRequests;
    m_thumbJobs.push_front({path, frame});
    // Discard old requests (e.g. from spots one has long scrolled past)
    while (m_thumbJobs.size() > kMaxThumbJobs) {
        m_thumbPending.remove(thumbKey(m_thumbJobs.back().path, m_thumbJobs.back().frame));
        m_thumbJobs.pop_back();
    }
    m_thumbCond.wakeOne();
}

void MediaCache::holdFinePassForTest(const QString& path, int after)
{
    {
        QMutexLocker lock(&m_mutex);
        m_holdPath = path;
        m_holdAfter = after;
    }
    m_stripCond.wakeAll();
}

void MediaCache::forgetPicturesForTest()
{
    QMutexLocker lock(&m_mutex);
    m_thumbs.clear();
}

void MediaCache::setFormat(const ProjectFormat& format)
{
    {
        QMutexLocker lock(&m_mutex);
        if (format.samePicture(m_format)) { // only the mix's channels: thumbnails and waveforms stay
            m_format = format;
            return;
        }
        m_format = format;
        ++m_generation;
        m_thumbs.clear();
        m_thumbJobs.clear();
        m_thumbPending.clear();
        m_keys.clear();
        m_stripJobs.clear();
        m_fineJobs.clear();
        m_waves.clear();
        m_waveJobs.clear();
        m_waveRequested.clear();
    }
    ReadPace::wake(); // the reads for the old format end
    m_graded->clear();
    emit updated();
}

void MediaCache::forget(const std::function<bool(const QString& path)>& which)
{
    const auto ofThumb = [&](const QString& k) { return which(thumbPath(k)); };
    const auto ofWave = [&](const QString& k) { return which(wavePath(k)); };
    const QList<QString> thumbs = m_thumbs.keys();
    for (const QString& k : thumbs)
        if (ofThumb(k)) m_thumbs.remove(k);
    std::erase_if(m_thumbJobs, [&](const ThumbJob& j) { return which(j.path); });
    m_thumbPending.removeIf([&](const QString& k) { return ofThumb(k); });
    m_keys.removeIf([&](const auto& it) { return which(it.key()); });
    std::erase_if(m_stripJobs, which);
    std::erase_if(m_fineJobs, which);
    m_waves.removeIf([&](const auto& it) { return ofWave(it.key()); });
    std::erase_if(m_waveJobs, ofWave);
    m_waveRequested.removeIf([&](const QString& k) { return ofWave(k); });
}

void MediaCache::invalidateFile(const QString& path)
{
    {
        QMutexLocker lock(&m_mutex);
        ++m_fileGeneration[path]; // results of it under way are dropped
        forget([&](const QString& p) { return p == path; });
    }
    ReadPace::wake();
    emit updated(); // the timeline asks again
}

void MediaCache::keepOnly(const QSet<QString>& paths)
{
    const auto gone = [&](const QString& p) { return !paths.contains(p); };
    {
        QMutexLocker lock(&m_mutex);
        // Whatever is under way was asked for first: it stands in one of these
        QSet<QString> known;
        for (auto it = m_keys.cbegin(); it != m_keys.cend(); ++it) known << it.key();
        for (const QString& k : std::as_const(m_waveRequested)) known << wavePath(k);
        for (const QString& k : std::as_const(m_thumbPending)) known << thumbPath(k);
        for (const QString& p : std::as_const(known))
            if (gone(p)) ++m_fileGeneration[p];
        forget(gone);
    }
    ReadPace::wake();
}

std::shared_ptr<const Waveform> MediaCache::waveform(const QString& path, int stream, const QVector<int>& channels)
{
    // Key: path, for further streams with an appended number (\0 does not occur in paths), for routed channels also
    // "|<channels>" ("|2,3")
    QStringList picked;
    for (int c : channels) picked << QString::number(c);
    QString key = path;
    if (stream > 0 || !picked.isEmpty()) key += QChar(0) + QString::number(stream);
    if (!picked.isEmpty()) key += '|' + picked.join(',');
    FileStamp::lookLater(path); // as thumbnail()
    QMutexLocker lock(&m_mutex);
    if (!m_waveRequested.contains(key)) {
        m_waveRequested.insert(key);
        m_waveJobs.push_back(key);
        m_waveCond.wakeOne();
    }
    return m_waves.value(key);
}

void MediaCache::thumbLoop()
{
    int generation = -1;
    // Keeps its sources open (opening a file is more expensive than seeking)
    std::unique_ptr<Picture::MediaStills> own;

    for (;;) {
        ThumbJob job;
        ProjectFormat format;
        int gen = 0, fileGen = 0;
        std::shared_ptr<const FilmstripStore::Strip> stored;
        {
            QMutexLocker lock(&m_mutex);
            while (!m_quit && m_thumbJobs.empty()) m_thumbCond.wait(&m_mutex);
            if (m_quit) return;
            job = m_thumbJobs.front();
            m_thumbJobs.pop_front();
            format = m_format;
            gen = m_generation;
            fileGen = m_fileGeneration.value(job.path);
            if (const auto it = m_keys.constFind(job.path); it != m_keys.cend()) stored = it->stored;
        }
        Background::yieldToForeground();
        if (gen != generation) { // new project format
            own = std::make_unique<Picture::MediaStills>(format, &ProxyManager::decodeSource, 8);
            generation = gen;
        }

        QImage img;
        if (stored) img = stored->picture(job.frame); // a key frame the memory cache dropped
        if (img.isNull()) img = own->frame(job.path, job.frame, thumbSize(format));
        if (!img.isNull()) img = img.convertToFormat(QImage::Format_RGB32); // faster to draw

        {
            QMutexLocker lock(&m_mutex);
            if (stale(gen, job.path, fileGen)) continue; // new format or file in the meantime
            const QString key = thumbKey(job.path, job.frame);
            m_thumbPending.remove(key);
            if (!img.isNull()) m_thumbs.insert(key, new QImage(img), int(img.sizeInBytes() / 1024) + 1);
        }
        if (!img.isNull()) emit updated();
    }
}

bool MediaCache::keepKeyFrame(const QString& path, int gen, int fileGen, int frame, double seconds, const QImage& img,
                              bool inOrder)
{
    if (m_quit || stale(gen, path, fileGen)) return false;
    KeyIndex& ki = m_keys[path];
    const auto pos = std::lower_bound(ki.frames.begin(), ki.frames.end(), frame);
    if (pos == ki.frames.end() || *pos != frame) ki.frames.insert(pos, frame);
    m_thumbs.insert(thumbKey(path, frame), new QImage(img), int(img.sizeInBytes() / 1024) + 1);
    if (inOrder && frame > ki.passedFrame) {
        ki.passedFrame = frame;
        ki.passedSeconds = seconds;
    }
    return true;
}

void MediaCache::setReading(QString& which, const QString& path)
{
    {
        QMutexLocker lock(&m_mutex);
        if (which == path) return;
        which = path;
    }
    emit readingChanged();
}

QVector<MediaCache::Reading> MediaCache::reading()
{
    QMutexLocker lock(&m_mutex);
    QVector<Reading> out;
    if (!m_stripReading.isEmpty()) out << Reading{m_stripReading, m_waveReading == m_stripReading, true};
    if (!m_waveReading.isEmpty() && m_waveReading != m_stripReading) out << Reading{m_waveReading, true, false};
    return out;
}

bool MediaCache::dropped(const QString& path, int gen, int fileGen)
{
    QMutexLocker lock(&m_mutex);
    return m_quit || stale(gen, path, fileGen);
}

bool MediaCache::loadStrip(const QString& path, const QString& file, int gen, int fileGen)
{
    const auto strip = FilmstripStore::Strip::load(file);
    if (!strip) return false;
    const auto frames = strip->frames();
    QElapsedTimer sinceUpdate;
    sinceUpdate.start();
    bool first = true;
    const bool sound = strip->pictures(int(frames.size() / kStripPreload) + 1, [&](int frame, const QImage& img) {
        {
            QMutexLocker lock(&m_mutex);
            if (!keepKeyFrame(path, gen, fileGen, frame, 0, img, false)) return false;
        }
        if (first || sinceUpdate.elapsed() >= 100) {
            emit updated();
            sinceUpdate.restart();
            first = false;
        }
        return true;
    });
    if (!sound) return false; // damaged: the film is read again, the new strip replaces this one
    {
        QMutexLocker lock(&m_mutex);
        if (m_quit || stale(gen, path, fileGen)) return true; // nothing more to do for this job
        KeyIndex& ki = m_keys[path];
        ki.frames = frames;
        ki.stored = strip;
        ki.done = true;
        ki.failed = frames.isEmpty();
    }
    emit updated();
    return true;
}

void MediaCache::stripLoop()
{
    // The strips being written, by file: a paused pass goes on with its own
    struct Writing {
        int gen = 0, fileGen = 0;
        std::unique_ptr<FilmstripStore::Writer> writer;
    };
    std::map<QString, Writing> writing;
    // Decoder threads: independent key frames decode in parallel; more would only hold more pictures in memory
    const int threads = std::clamp(QThread::idealThreadCount() / 2, 1, 4);
    for (;;) {
        QString path;
        ProjectFormat format;
        int gen = 0, fileGen = 0;
        bool fresh = false; // newly asked (coarse key frames first), else the whole pass of a long file
        double from = 0;    // where that pass goes on
        {
            QMutexLocker lock(&m_mutex);
            while (!m_quit && m_stripJobs.empty() && m_fineJobs.empty()) m_stripCond.wait(&m_mutex);
            if (m_quit) return;
            fresh = !m_stripJobs.empty();
            std::deque<QString>& jobs = fresh ? m_stripJobs : m_fineJobs;
            path = jobs.front();
            jobs.pop_front();
            format = m_format;
            gen = m_generation;
            fileGen = m_fileGeneration.value(path);
            if (!fresh) from = m_keys.value(path).passedSeconds;
            std::erase_if(writing, [&](const auto& w) { return stale(w.second.gen, w.first, w.second.fileGen); });
        }
        Background::yieldToForeground();
        const double fps = format.rate.fps();
        const auto frameOf = [fps](double seconds) { return std::max(0, int(std::lround(seconds * fps))); };
        const QString source = ProxyManager::decodeSource(path);
        // Only key frames, upright, square pixels, fitted into the project format centered with black borders like the timeline
        const QSize box = thumbSize(format);
        QElapsedTimer sinceUpdate;
        sinceUpdate.start();
        int count = 0;
        // The first picture at once, then at most ten times a second (each update repaints the timeline)
        const auto shown = [&] {
            if (count++ == 0 || sinceUpdate.elapsed() >= 100) {
                emit updated();
                sinceUpdate.restart();
            }
            Background::yieldToForeground();
        };
        bool aborted = false;

        const QString stripFile = FilmstripStore::file(path, format.rate, box); // of the film as it is now
        const bool network = NetworkDrive::holds(source);
        const ReadPace::Scope pace(network, [&] { return dropped(path, gen, fileGen); });
        const auto readingEnds = qScopeGuard([this] { setReading(m_stripReading, {}); });
        if (fresh) {
            if (loadStrip(path, stripFile, gen, fileGen)) continue;
            const bool coarseOnly = network;
            const QString coarseFile = coarseOnly ? FilmstripStore::file(path, format.rate, box, true) : QString();
            if (coarseOnly && loadStrip(path, coarseFile, gen, fileGen)) continue;
            setReading(m_stripReading, path);
            std::unique_ptr<FilmstripStore::Writer> coarse;
            if (coarseOnly) coarse = std::make_unique<FilmstripStore::Writer>(coarseFile);
            bool complete = false;
            // A long file: key frames spread over it first (a short one: nothing read, its whole pass right away)
            Video::keyFramesAt(source, coarseOnly ? coarseOnlySpots : coarseSpots,
                               {.box = box, .threads = threads, .complete = &complete}, [&](double seconds, const QImage& img) {
                {
                    QMutexLocker lock(&m_mutex);
                    if (!keepKeyFrame(path, gen, fileGen, frameOf(seconds), seconds, img, false)) {
                        aborted = true;
                        return false;
                    }
                }
                if (coarse) coarse->add(frameOf(seconds), seconds, img);
                shown();
                return true;
            });
            if (aborted) continue;
            if (count > 0 && coarseOnly) {
                std::shared_ptr<const FilmstripStore::Strip> stored;
                if (complete && !FileStamp::changing(path) && FilmstripStore::file(path, format.rate, box, true) == coarseFile
                    && coarse->commit())
                    stored = FilmstripStore::Strip::load(coarseFile);
                {
                    QMutexLocker lock(&m_mutex);
                    if (stale(gen, path, fileGen)) continue;
                    KeyIndex& ki = m_keys[path];
                    ki.stored = stored;
                    ki.done = true;
                }
                emit updated();
                continue;
            }
            if (count > 0) {
                emit updated();
                // Its whole pass after the other newly asked files' first pictures
                QMutexLocker lock(&m_mutex);
                if (!stale(gen, path, fileGen)) m_fineJobs.push_back(path);
                continue;
            }
        }

        setReading(m_stripReading, path);
        if (from <= 0) writing[path] = {gen, fileGen, std::make_unique<FilmstripStore::Writer>(stripFile)};
        const auto strip = writing.find(path);
        bool paused = false, complete = false;
        const int found = Video::keyFrames(source, {.box = box, .threads = threads, .from = from, .complete = &complete},
                                           [&](double seconds, const QImage& img) {
            {
                QMutexLocker lock(&m_mutex);
                if (!keepKeyFrame(path, gen, fileGen, frameOf(seconds), seconds, img, true)) {
                    aborted = true;
                    return false;
                }
                while (!m_quit && !stale(gen, path, fileGen) && !m_holdPath.isEmpty() && path == m_holdPath
                       && count + 1 >= m_holdAfter && (fresh || m_stripJobs.empty()))
                    m_stripCond.wait(&m_mutex);
                // A long pass makes way for a file asked for meanwhile and goes on here afterwards
                if (!fresh && !m_stripJobs.empty() && !m_quit && !stale(gen, path, fileGen)) {
                    m_fineJobs.push_front(path);
                    paused = true;
                    return false;
                }
            }
            if (strip != writing.end()) strip->second.writer->add(frameOf(seconds), seconds, img);
            shown();
            return true;
        });
        if (paused) {
            emit updated();
            continue;
        }
        std::shared_ptr<const FilmstripStore::Strip> stored;
        if (strip != writing.end()) {
            // Only a whole pass over a film that is still the one it began with and that nobody is writing to
            if (!aborted && complete && found >= 0 && !FileStamp::changing(path)
                && FilmstripStore::file(path, format.rate, box) == stripFile && strip->second.writer->file() == stripFile
                && strip->second.writer->commit())
                stored = FilmstripStore::Strip::load(stripFile);
            writing.erase(strip);
        }
        if (aborted) continue;
        {
            QMutexLocker lock(&m_mutex);
            if (stale(gen, path, fileGen)) continue;
            KeyIndex& ki = m_keys[path];
            ki.done = true;
            ki.stored = stored;
            ki.failed = ki.frames.isEmpty(); // no video / unreadable -> exact frames through the decoder
        }
        emit updated();
    }
}

void MediaCache::waveLoop()
{
    constexpr int N = Waveform::kBucketsPerFrame;

    for (;;) {
        QString key, path, channels; // channels: routed ones of the stream, "2,3" (empty = all)
        int stream = 0;
        ProjectFormat format;
        int gen = 0, fileGen = 0;
        {
            QMutexLocker lock(&m_mutex);
            while (!m_quit && m_waveJobs.empty()) m_waveCond.wait(&m_mutex);
            if (m_quit) return;
            lock.unlock();
            Background::yieldToForeground();
            lock.relock();
            if (m_quit || m_waveJobs.empty()) continue;
            key = path = m_waveJobs.front();
            m_waveJobs.pop_front();
            if (const int z = key.indexOf(QChar(0)); z >= 0) {
                path = key.left(z);
                const QString rest = key.mid(z + 1);
                stream = rest.section('|', 0, 0).toInt();
                channels = rest.section('|', 1);
            }
            format = m_format;
            gen = m_generation;
            fileGen = m_fileGeneration.value(path);
        }
        const ReadPace::Scope pace(NetworkDrive::holds(path), [&] { return dropped(path, gen, fileGen); });
        const auto readingEnds = qScopeGuard([this] { setReading(m_waveReading, {}); });
        if (!channels.isEmpty()) {
            QVector<int> pick;
            for (const QString& c : channels.split(',', Qt::SkipEmptyParts)) pick << c.toInt();
            routedWave(key, path, stream, pick, format, gen, fileGen);
            {
                QMutexLocker lock(&m_mutex);
                if (m_quit) return;
            }
            continue;
        }
        // Waveform counts frames in the project frame rate
        auto publish = [&](std::shared_ptr<const Waveform> w) {
            {
                QMutexLocker lock(&m_mutex);
                if (stale(gen, path, fileGen)) return; // new format or file in the meantime
                m_waves.insert(key, std::move(w));
            }
            emit updated();
        };

        const QString cacheFile = waveCacheFile(path, stream, format.rate);
        {
            auto w = std::make_shared<Waveform>();
            if (loadWave(cacheFile, *w)) {
                publish(w);
                continue;
            }
        }

        setReading(m_waveReading, path);
        // Peaks of frame i: fills peaks[0..N) with 0..255; false = no sound for it
        int length = 0;
        std::function<bool(int, quint8*)> framePeaks;
        // The stream as the mixer reads it (stereo, 48 kHz), frame i = samples of timeline frame i
        std::unique_ptr<Audio::Reader> reader;
        std::vector<float> buf[2];
        int64_t bufFrom = 0, bufTo = 0;
        {
            constexpr int kRate = 48000;
            reader = Audio::Reader::open(path, stream, Audio::Reader::Options{kRate, 2});
            if (reader) ++m_waveDecodes;
            const FrameRate fps = format.rate;
            const auto frameStart = [fps](int64_t f) {
                const int64_t n = f * kRate * fps.den;
                return (2 * n + fps.num) / (2 * int64_t(fps.num)); // = Audio::Mixer::frameStart (f >= 0)
            };
            if (reader)
                length = int(std::ceil(double(std::max<int64_t>(0, reader->info().end)) * fps.num / (double(kRate) * fps.den)));
            framePeaks = [&, frameStart](int i, quint8* peaks) {
                const int64_t a = frameStart(i), b = frameStart(i + 1);
                if (b > bufTo) { // read about a second ahead
                    bufFrom = a;
                    bufTo = std::max(b, frameStart(i + 25));
                    float* out[2];
                    for (int c = 0; c < 2; ++c) {
                        buf[c].resize(size_t(bufTo - bufFrom));
                        out[c] = buf[c].data();
                    }
                    reader->read(bufFrom, int(bufTo - bufFrom), out);
                }
                const int samples = int(b - a);
                for (int k = 0; k < N; ++k) {
                    const int s0 = samples * k / N, s1 = samples * (k + 1) / N;
                    float peak = 0.f;
                    for (int c = 0; c < 2; ++c)
                        for (int s = s0; s < s1; ++s) peak = std::max(peak, std::abs(buf[c][size_t(a - bufFrom + s)]));
                    peaks[k] = peakValue(peak);
                }
                return true;
            };
        }
        if (length <= 0) {
            auto w = std::make_shared<Waveform>();
            w->complete = true;
            publish(w);
            continue;
        }

        QVector<quint8> base(length * N, 0);
        QElapsedTimer sincePublish;
        sincePublish.start();
        bool aborted = false;
        for (int i = 0; i < length; ++i) {
            if (i % 256 == 0) {
                QMutexLocker lock(&m_mutex);
                if (m_quit || stale(gen, path, fileGen)) {
                    aborted = true;
                    break;
                }
            }
            if (!framePeaks(i, base.data() + i * N)) continue;

            // Show intermediate states so that long files do not stay empty forever
            if (sincePublish.elapsed() > 700) {
                auto w = std::make_shared<Waveform>();
                w->levels = buildLevels(base);
                w->frames = i + 1;
                publish(w);
                sincePublish.restart();
            }
        }
        if (aborted) {
            QMutexLocker lock(&m_mutex);
            if (m_quit) return;
            continue; // format change: result no longer applies
        }

        // Not wanted any more: the last reads may have ended early, silence in the peaks
        if (dropped(path, gen, fileGen)) continue;
        auto w = std::make_shared<Waveform>();
        w->levels = buildLevels(base);
        w->frames = length;
        w->complete = true;
        publish(w);
        // A read failed (a network share gone): there may be silence where there is sound. Shown, but read anew next time
        if (reader->stats().readErrors == 0) saveWave(cacheFile, base, length);
    }
}

QString MediaCache::channelPeaksFile(const QString& path, int stream, const FrameRate& rate)
{
    const QString id = QString("own|chan%1|s%2|").arg(kChannelVersion).arg(stream) + fileId(path, rate);
    return peaksDir() + "/" + QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex() + ".peaks";
}

void MediaCache::routedWave(const QString& key, const QString& path, int stream, const QVector<int>& pick,
                            const ProjectFormat& format, int gen, int fileGen)
{
    constexpr int N = Waveform::kBucketsPerFrame;
    auto publish = [&](const QVector<QVector<quint8>>& base, int frames, bool complete) {
        auto w = std::make_shared<Waveform>();
        w->levels = buildLevels(combinePeaks(base, frames, pick)); // reads only the picked channels
        w->frames = frames;
        w->complete = complete;
        {
            QMutexLocker lock(&m_mutex);
            if (stale(gen, path, fileGen)) return false; // new format or file in the meantime
            m_waves.insert(key, std::move(w));
        }
        emit updated();
        return true;
    };

    // The per-channel peaks live on disk only (one file per stream): another routing of the stream reads its own
    // channels from there (cheap) instead of all channels of the stream staying in memory
    const QString cacheFile = channelPeaksFile(path, stream, format.rate);
    {
        int frames = 0;
        QVector<QVector<quint8>> loaded;
        qint64 bytes = 0;
        if (loadChannelPeaks(cacheFile, pick, frames, loaded, &bytes)) {
            m_channelBytesRead += bytes;
            publish(loaded, frames, true);
            return;
        }
    }

    setReading(m_waveReading, path);
    // Every channel of the stream as it comes (48 kHz), frame i = samples of timeline frame i (as the stereo path)
    constexpr int kRate = 48000;
    const std::unique_ptr<Audio::Reader> reader = Audio::Reader::open(path, stream, Audio::Reader::Options{kRate, 0});
    if (!reader) {
        publish({}, 0, true);
        return;
    }
    ++m_waveDecodes;
    const FrameRate fps = format.rate;
    const auto frameStart = [fps](int64_t f) {
        const int64_t n = f * kRate * fps.den;
        return (2 * n + fps.num) / (2 * int64_t(fps.num)); // = Audio::Mixer::frameStart (f >= 0)
    };
    const int length =
        int(std::ceil(double(std::max<int64_t>(0, reader->info().end)) * fps.num / (double(kRate) * fps.den)));
    // The reader decides its channel count at the first decoded frame (= the stream's): room for any count it may
    // write, the channels past the stream's own go to a scratch buffer
    const int chans = std::clamp(reader->info().sourceChannels, 1, kMaxChannels);
    QVector<QVector<quint8>> base(chans, QVector<quint8>(qsizetype(std::max(0, length)) * N, 0));
    if (length <= 0) {
        publish(base, 0, true);
        return;
    }
    std::vector<std::vector<float>> buf(static_cast<size_t>(chans));
    std::vector<float> scratch;
    std::vector<float*> out(size_t(std::max(chans, kMaxChannels)));
    int64_t bufFrom = 0, bufTo = 0;
    QElapsedTimer sincePublish;
    sincePublish.start();
    for (int i = 0; i < length; ++i) {
        if (i % 256 == 0) {
            QMutexLocker lock(&m_mutex);
            if (m_quit || stale(gen, path, fileGen)) return; // format change or quit: the result no longer applies
        }
        const int64_t a = frameStart(i), b = frameStart(i + 1);
        if (b > bufTo) { // read about a second ahead
            bufFrom = a;
            bufTo = std::max(b, frameStart(i + 25));
            const size_t n = size_t(bufTo - bufFrom);
            scratch.resize(n);
            for (size_t c = 0; c < out.size(); ++c) {
                if (c < buf.size()) {
                    buf[c].assign(n, 0.f);
                    out[c] = buf[c].data();
                } else {
                    out[c] = scratch.data();
                }
            }
            reader->read(bufFrom, int(n), out.data());
        }
        const int samples = int(b - a);
        for (int c = 0; c < chans; ++c) {
            const float* src = buf[size_t(c)].data() + (a - bufFrom);
            quint8* peaks = base[c].data() + qsizetype(i) * N;
            for (int k = 0; k < N; ++k) {
                const int s0 = samples * k / N, s1 = samples * (k + 1) / N;
                float peak = 0.f;
                for (int s = s0; s < s1; ++s) peak = std::max(peak, std::abs(src[s]));
                peaks[k] = peakValue(peak);
            }
        }
        // Intermediate states so that long files do not stay empty forever
        if (sincePublish.elapsed() > 700) {
            publish(base, i + 1, false);
            sincePublish.restart();
        }
    }
    if (dropped(path, gen, fileGen)) return; // the last reads may have ended early, silence in the peaks
    // Saved for the other routings of the stream (and later sessions); the decoded channels are freed on return.
    // Without a writable cache another routing decodes again.
    // After a failed read there may be silence where there is sound: not saved.
    if (publish(base, length, true) && reader->stats().readErrors == 0) saveChannelPeaks(cacheFile, length, base);
}
