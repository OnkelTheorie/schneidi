// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/MeasureMemo.h"

#include <QDateTime>
#include <QFileInfo>
#include <QSet>

thread_local const MeasureMemo::Scope* MeasureMemo::t_scope = nullptr;

MeasureMemo::Scope::Scope(MeasureMemo* memo, Mode mode, const std::atomic<bool>* cancel)
    : m_memo(memo), m_mode(mode), m_cancel(cancel), m_old(t_scope)
{
    t_scope = this;
}

MeasureMemo::Scope::~Scope() { t_scope = m_old; }

bool MeasureMemo::canceled() { return t_scope && t_scope->m_cancel && t_scope->m_cancel->load(); }

void MeasureMemo::stopIfCanceled()
{
    if (canceled()) throw Canceled{};
}

namespace {

// An op that makes clips gives them other ids on the copy than in the app (ids of steps taken back are not used again)
bool sameClip(const Clip& a, const Clip& b)
{
    if (a.start != b.start || a.in != b.in || a.out != b.out || a.mediaPath != b.mediaPath) return false;
    if (a == b) return true;
    Clip c = b;
    c.id = a.id;
    c.linkId = a.linkId;
    c.groupId = a.groupId;
    return a == c;
}

bool sameTrack(const Track& a, const Track& b)
{
    if (a.clips.size() != b.clips.size()) return false;
    Track x = a, y = b;
    x.clips.clear();
    y.clips.clear();
    y.name = x.name;
    y.color = x.color;
    y.locked = x.locked;
    y.hidden = x.hidden;
    if (!(x == y)) return false;
    if (a.clips.constData() == b.clips.constData()) return true; // the same data
    for (qsizetype i = 0; i < a.clips.size(); ++i)
        if (!sameClip(a.clips[i], b.clips[i])) return false;
    return true;
}

// What is heard of a timeline: its audio tracks, the master and the compound clips and multicam angles on them.
// `nested` holds every timeline of the project (Project::renderTimeline): only those the sound reaches count, a new
// or changed one elsewhere does not
bool sameAudio(const Timeline& a, const Timeline& b, const NestedTimelines& inA, const NestedTimelines& inB, QSet<int>& seen)
{
    if (a.audio.size() != b.audio.size() || a.masterVolumeDb != b.masterVolumeDb || a.masterLimiter != b.masterLimiter
        || a.masterLimiterDb != b.masterLimiterDb || a.audioChannels != b.audioChannels || a.angles != b.angles)
        return false;
    for (qsizetype i = 0; i < a.audio.size(); ++i)
        if (!sameTrack(a.audio[i], b.audio[i])) return false;
    for (const Track& t : a.audio)
        for (const Clip& c : t.clips) {
            if (!c.isNested() || seen.contains(c.sequenceId)) continue;
            seen.insert(c.sequenceId);
            const auto x = inA.constFind(c.sequenceId), y = inB.constFind(c.sequenceId);
            if ((x == inA.constEnd()) != (y == inB.constEnd())) return false;
            if (x != inA.constEnd() && !sameAudio(*x, *y, inA, inB, seen)) return false;
        }
    return true;
}

} // namespace

bool MeasureMemo::sameSound(const Timeline& a, const Timeline& b)
{
    const NestedTimelines none;
    QSet<int> seen;
    return sameAudio(a, b, a.nested ? *a.nested : none, b.nested ? *b.nested : none, seen);
}

namespace {

// Read now, not FileStamp's settled stamp (as AnalysisCache): a file overwritten a moment ago counts
std::pair<qint64, qint64> stampOf(const QString& path)
{
    const QFileInfo f(path);
    return f.exists() ? std::pair(f.size(), f.lastModified().toMSecsSinceEpoch()) : std::pair(qint64(-1), qint64(0));
}

} // namespace

bool MeasureMemo::filesUnchanged() const
{
    Files seen;
    for (const Entry& e : m_entries)
        for (auto it = e.files.begin(); it != e.files.end(); ++it) {
            auto now = seen.constFind(it.key());
            if (now == seen.constEnd()) now = seen.insert(it.key(), stampOf(it.key()));
            if (*now != it.value()) return false;
        }
    return true;
}

MeasureMemo::Files MeasureMemo::filesOf(const Timeline& timeline)
{
    Files files;
    QSet<int> seen;
    const auto collect = [&](const auto& self, const Timeline& tl) -> void {
        for (const Track& t : tl.audio)
            for (const Clip& c : t.clips) {
                if (c.isNested()) {
                    if (!timeline.nested || seen.contains(c.sequenceId)) continue;
                    seen.insert(c.sequenceId);
                    if (const auto inner = timeline.nested->constFind(c.sequenceId); inner != timeline.nested->constEnd())
                        self(self, *inner);
                } else if (!c.mediaPath.isEmpty() && !files.contains(c.mediaPath)) {
                    files.insert(c.mediaPath, stampOf(c.mediaPath));
                }
            }
    };
    collect(collect, timeline);
    return files;
}

const std::any* MeasureMemo::find(const QByteArray& what, const Timeline& timeline) const
{
    for (const Entry& e : m_entries)
        if (e.what == what && sameSound(e.timeline, timeline) && e.files == filesOf(timeline)) return &e.value;
    return nullptr;
}

void MeasureMemo::add(const QByteArray& what, const Timeline& timeline, std::any value, Files files)
{
    Timeline sound;
    sound.audio = timeline.audio;
    sound.masterVolumeDb = timeline.masterVolumeDb;
    sound.masterLimiter = timeline.masterLimiter;
    sound.masterLimiterDb = timeline.masterLimiterDb;
    sound.audioChannels = timeline.audioChannels;
    sound.nested = timeline.nested;
    m_entries.push_back({what, std::move(sound), std::move(value), std::move(files)});
}
