// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/MeasureMemo.h"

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

// Compound clips and multicam angles by their content (a change inside one is a change of the sound)
bool sameNested(const std::shared_ptr<const NestedTimelines>& a, const std::shared_ptr<const NestedTimelines>& b)
{
    if (a == b) return true;
    const NestedTimelines none;
    const NestedTimelines &x = a ? *a : none, &y = b ? *b : none;
    if (x.size() != y.size()) return false;
    for (auto it = x.begin(); it != x.end(); ++it) {
        const auto other = y.constFind(it.key());
        if (other == y.constEnd() || !(it.value() == other.value()) || it.value().angles != other.value().angles) return false;
    }
    return true;
}

} // namespace

bool MeasureMemo::sameSound(const Timeline& a, const Timeline& b)
{
    if (a.audio.size() != b.audio.size() || a.masterVolumeDb != b.masterVolumeDb || a.masterLimiter != b.masterLimiter
        || a.masterLimiterDb != b.masterLimiterDb || a.audioChannels != b.audioChannels)
        return false;
    for (qsizetype i = 0; i < a.audio.size(); ++i)
        if (!sameTrack(a.audio[i], b.audio[i])) return false;
    return sameNested(a.nested, b.nested);
}

const std::any* MeasureMemo::find(const QByteArray& what, const Timeline& timeline) const
{
    for (const Entry& e : m_entries)
        if (e.what == what && sameSound(e.timeline, timeline)) return &e.value;
    return nullptr;
}

void MeasureMemo::add(const QByteArray& what, const Timeline& timeline, std::any value)
{
    Timeline sound;
    sound.audio = timeline.audio;
    sound.masterVolumeDb = timeline.masterVolumeDb;
    sound.masterLimiter = timeline.masterLimiter;
    sound.masterLimiterDb = timeline.masterLimiterDb;
    sound.audioChannels = timeline.audioChannels;
    sound.nested = timeline.nested;
    m_entries.push_back({what, std::move(sound), std::move(value)});
}
