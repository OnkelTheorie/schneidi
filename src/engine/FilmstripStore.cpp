// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/FilmstripStore.h"
#include "core/AppPaths.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>

namespace FilmstripStore {

namespace {

constexpr quint32 kMagic = 0x53465331;   // "SFS1", first in the file
constexpr quint32 kEndMark = 0x53465345; // "SFSE", last in the file
constexpr qint32 kVersion = 1;           // other pictures or another layout: count up, old files are never read
constexpr int kHeadBytes = 8;            // magic, version
constexpr int kEntryBytes = 18;          // frame, position, size, checksum
constexpr int kEndBytes = 18;            // position of the index, number of pictures, its checksum, end mark
constexpr int kQuality = 85;
// A picture every half second is closer than the timeline needs them before it asks for exact frames; far beyond a
// normal film (many hours with a key frame every half second) they get sparser, so one film never fills the folder
constexpr double kMinSeconds = 0.45, kSparseSeconds = 4.5;
constexpr int kDensePictures = 16384;

void prune(const QString& keep, qint64 maxBytes)
{
    const QDateTime now = QDateTime::currentDateTime();
    qint64 total = 0;
    const QFileInfoList files = QDir(folder()).entryInfoList(QDir::Files, QDir::Time); // newest first
    for (const QFileInfo& fi : files) {
        // What a crash left of a strip being written (QSaveFile's own name); a young one may be another schneidi's
        const bool leftover = fi.suffix() != QLatin1String("strip");
        if (leftover && fi.lastModified().secsTo(now) < 24 * 3600) continue;
        total += fi.size();
        if (leftover || (total > maxBytes && fi.fileName() != QFileInfo(keep).fileName())) {
            if (QFile::remove(fi.absoluteFilePath())) total -= fi.size();
        }
    }
}

} // namespace

QString folder()
{
    const QString dir = AppPaths::writable(QStandardPaths::CacheLocation) + "/filmstrips";
    QDir().mkpath(dir);
    return dir;
}

QString file(const QString& path, const FrameRate& rate, const QSize& box, bool coarse)
{
    const QFileInfo fi(path);
    const QString id = QString("%1|%2|%3|%4/%5|%6x%7")
                           .arg(fi.size())
                           .arg(fi.lastModified().toMSecsSinceEpoch())
                           .arg(kVersion)
                           .arg(rate.num)
                           .arg(rate.den)
                           .arg(box.width())
                           .arg(box.height())
                       + (coarse ? "|coarse|" : "|") + fi.absoluteFilePath(); // last and not through arg(): a name may hold "%1"
    return folder() + "/" + QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex() + ".strip";
}

std::shared_ptr<const Strip> Strip::load(const QString& file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly) || f.size() < kHeadBytes + kEndBytes) return nullptr;
    QDataStream in(&f);
    quint32 magic = 0, endMark = 0;
    qint32 version = 0, count = 0;
    qint64 indexAt = 0;
    quint16 sum = 0;
    in >> magic >> version;
    if (magic != kMagic || version != kVersion || !f.seek(f.size() - kEndBytes)) return nullptr;
    in >> indexAt >> count >> sum >> endMark;
    if (in.status() != QDataStream::Ok || endMark != kEndMark || count < 0 || indexAt < kHeadBytes
        || indexAt + qint64(count) * kEntryBytes + kEndBytes != f.size() || !f.seek(indexAt))
        return nullptr;
    const QByteArray index = f.read(qint64(count) * kEntryBytes);
    if (index.size() != qint64(count) * kEntryBytes || qChecksum(index) != sum) return nullptr;
    auto strip = std::make_shared<Strip>();
    strip->m_file = file;
    strip->m_frames.reserve(count);
    strip->m_entries.reserve(count);
    QDataStream entries(index);
    for (int i = 0; i < count; ++i) {
        qint32 frame = 0;
        Entry e;
        entries >> frame >> e.at >> e.size >> e.sum;
        if (e.at < kHeadBytes || e.size <= 0 || e.at + e.size > indexAt) return nullptr;
        if (!strip->m_frames.isEmpty() && frame <= strip->m_frames.last()) return nullptr;
        strip->m_frames << frame;
        strip->m_entries << e;
    }
    f.close();
    // Used now: what is removed first is what was not used for longest (once a day is close enough)
    const QDateTime now = QDateTime::currentDateTime();
    if (QFileInfo(file).lastModified().secsTo(now) > 24 * 3600 && f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly))
        f.setFileTime(now, QFileDevice::FileModificationTime);
    return strip;
}

bool Strip::has(int frame) const { return std::binary_search(m_frames.cbegin(), m_frames.cend(), frame); }

QImage Strip::read(QFile& f, qsizetype i) const
{
    const Entry& e = m_entries[i];
    if (!f.seek(e.at)) return {};
    const QByteArray data = f.read(e.size);
    if (data.size() != e.size || qChecksum(data) != e.sum) return {};
    return QImage::fromData(data).convertToFormat(QImage::Format_RGB32);
}

QImage Strip::picture(int frame) const
{
    const auto it = std::lower_bound(m_frames.cbegin(), m_frames.cend(), frame);
    if (it == m_frames.cend() || *it != frame) return {};
    QFile f(m_file);
    return f.open(QIODevice::ReadOnly) ? read(f, it - m_frames.cbegin()) : QImage();
}

bool Strip::pictures(int step, const std::function<bool(int, const QImage&)>& onPicture) const
{
    QFile f(m_file);
    if (!f.open(QIODevice::ReadOnly)) return false;
    for (qsizetype i = 0; i < m_frames.size(); i += std::max(1, step)) {
        const QImage img = read(f, i);
        if (img.isNull()) return false;
        if (!onPicture(m_frames[i], img)) break;
    }
    return true;
}

Writer::Writer(const QString& file) : m_out(file)
{
    m_ok = m_out.open(QIODevice::WriteOnly);
    if (!m_ok) return;
    QDataStream out(&m_out);
    out << kMagic << kVersion;
}

void Writer::add(int frame, double seconds, const QImage& img)
{
    if (!m_ok) return;
    if (!m_frames.isEmpty()) {
        const double apart = m_frames.size() < kDensePictures ? kMinSeconds : kSparseSeconds;
        if (frame <= m_frames.last() || seconds - m_lastSeconds < apart) return;
    }
    QByteArray data;
    const auto encode = [&](const char* format, int quality) {
        data.clear();
        QBuffer buf(&data);
        buf.open(QIODevice::WriteOnly);
        return img.save(&buf, format, quality) && !data.isEmpty();
    };
    const qint64 at = m_out.pos();
    if ((!encode("JPG", kQuality) && !encode("PNG", -1)) // no JPEG plugin: PNG (larger, still works)
        || m_out.write(data) != data.size()) {
        m_ok = false; // disk full
        return;
    }
    m_frames << frame;
    m_lastSeconds = seconds;
    QDataStream index(&m_index, QIODevice::WriteOnly | QIODevice::Append);
    index << qint32(frame) << at << qint32(data.size()) << qChecksum(data);
}

bool Writer::commit(qint64 maxBytes)
{
    if (!m_ok) return false;
    const qint64 at = m_out.pos();
    m_ok = false; // nothing more goes in
    if (m_out.write(m_index) != m_index.size()) return false;
    QDataStream out(&m_out);
    out << at << qint32(m_frames.size()) << qChecksum(m_index) << kEndMark;
    if (out.status() != QDataStream::Ok || !m_out.commit()) return false;
    prune(m_out.fileName(), maxBytes);
    return true;
}

} // namespace FilmstripStore
