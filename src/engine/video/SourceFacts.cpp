// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/video/SourceFacts.h"

#include "engine/Parallel.h"

#include <QDateTime>
#include <QFileInfo>
#include <QTimeZone>

extern "C" {
#include <libavformat/avformat.h>
}

namespace Video {

FileGeneration FileGeneration::of(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.exists()) return {};
    const auto ms = [&](QFile::FileTime t) { return fi.fileTime(t, QTimeZone::UTC).toMSecsSinceEpoch(); };
    return {fi.size(), ms(QFile::FileModificationTime), ms(QFile::FileMetadataChangeTime)};
}

std::shared_ptr<const SourceFacts> SourceFactsCache::of(const QString& path)
{
    std::shared_ptr<Entry> entry;
    {
        std::unique_lock lock(m_mutex);
        if (const auto it = m_entries.find(path); it != m_entries.end()) {
            entry = it->second; // (its own: forget() may take it out of the map meanwhile)
            m_done.wait(lock, [&] { return entry->facts != nullptr; });
            return entry->facts;
        }
        entry = std::make_shared<Entry>();
        m_entries.emplace(path, entry);
    }
    auto facts = std::make_shared<SourceFacts>();
    facts->generation = FileGeneration::of(path); // first: written anew while it is read, it counts as another file
    Reader::Options o;
    o.threads = 1;
    o.hardware = false;
    m_opened.fetch_add(1);
    if (const auto reader = Reader::open(path, o, &facts->error)) {
        facts->ok = true;
        facts->info = reader->info();
        facts->codecId = reader->container()->streams[facts->info.index]->codecpar->codec_id;
    }
    {
        std::lock_guard lock(m_mutex);
        entry->facts = facts;
    }
    m_done.notify_all();
    return facts;
}

std::shared_ptr<const SourceFacts> SourceFactsCache::current(const QString& path)
{
    const auto facts = of(path);
    if (facts->ok && facts->generation == FileGeneration::of(path)) return facts;
    {
        std::lock_guard lock(m_mutex); // (not when another caller has done so meanwhile)
        if (const auto it = m_entries.find(path); it != m_entries.end() && it->second->facts == facts) m_entries.erase(it);
    }
    return of(path);
}

void SourceFactsCache::prepare(const QStringList& paths, int threads, const std::atomic<bool>* cancel)
{
    QStringList todo;
    {
        std::lock_guard lock(m_mutex);
        for (const QString& p : paths)
            if (!m_entries.contains(p) && !todo.contains(p)) todo << p;
    }
    Parallel::forEach(int(todo.size()), std::min(threads, kMostThreads), cancel, [&](int i) { of(todo.at(i)); });
}

void SourceFactsCache::forget(const QString& path)
{
    std::lock_guard lock(m_mutex);
    m_entries.erase(path);
}

} // namespace Video
