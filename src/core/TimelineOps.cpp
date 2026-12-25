// SPDX-License-Identifier: AGPL-3.0-only
#include "core/TimelineOps.h"

#include "core/Automation.h"
#include "core/CompGraph.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Subtitles.h"

#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <algorithm>
#include <functional>
#include <climits>
#include <cmath>
#include <optional>

namespace {

void sortTrack(Track& t)
{
    std::sort(t.clips.begin(), t.clips.end(),
              [](const Clip& a, const Clip& b) { return a.start < b.start; });
}

} // namespace

namespace TimelineOps {

const Clip* findClip(const Timeline& tl, int clipId, TrackRef* where)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const QVector<Track>& tracks = tl.tracks(k);
        for (int i = 0; i < tracks.size(); ++i)
            for (const Clip& c : tracks[i].clips)
                if (c.id == clipId) {
                    if (where) *where = {k, i};
                    return &c;
                }
    }
    return nullptr;
}

Clip* findClip(Timeline& tl, int clipId, TrackRef* where)
{
    // Searched read-only: only the track of the clip is detached from copies of the timeline (undo snapshots)
    TrackRef ref;
    const Clip* c = findClip(std::as_const(tl), clipId, &ref);
    if (!c) return nullptr;
    const qsizetype index = c - std::as_const(tl).track(ref).clips.constData();
    if (where) *where = ref;
    return &tl.track(ref).clips[index];
}

bool isLocked(const Timeline& tl, int clipId)
{
    TrackRef ref;
    return findClip(tl, clipId, &ref) && tl.track(ref).locked;
}

QVector<int> unlocked(const Timeline& tl, const QVector<int>& clipIds)
{
    QVector<int> out;
    for (int id : clipIds)
        if (!isLocked(tl, id)) out << id;
    return out;
}

QVector<TrackRef> tracksOf(const Timeline& tl, const QVector<int>& clipIds)
{
    QVector<TrackRef> refs;
    for (int id : clipIds) {
        TrackRef ref;
        if (findClip(tl, id, &ref) && !refs.contains(ref)) refs << ref;
    }
    return refs;
}

void moveMarkers(Timeline& tl, const std::function<std::optional<int>(int)>& to)
{
    QVector<QPair<int, QString>> moved;
    moved.reserve(tl.markers.size());
    for (int m : std::as_const(tl.markers))
        if (const auto at = to(m)) moved.append({*at, tl.markerNames.value(m)});
    std::stable_sort(moved.begin(), moved.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    QVector<int> markers;
    QMap<int, QString> names;
    markers.reserve(moved.size());
    for (const auto& [at, name] : std::as_const(moved)) {
        if (markers.isEmpty() || markers.last() != at) markers << at;
        if (!name.isEmpty() && !names.contains(at)) names.insert(at, name);
    }
    if (markers != tl.markers) tl.markers = markers;
    if (names != tl.markerNames) tl.markerNames = names;
}

QString markerName(const Timeline& tl, int frame)
{
    return std::binary_search(tl.markers.cbegin(), tl.markers.cend(), frame) ? tl.markerNames.value(frame) : QString();
}

void rippleAnnotations(Timeline& tl, const QVector<QPair<int, int>>& shifts, const QVector<TrackRef>& moving,
                       MarkerCut markerCut)
{
    if ((tl.markers.isEmpty() && tl.notes.isEmpty() && tl.sections.isEmpty()) || shifts.isEmpty()) return;
    int first = INT_MAX; // first frame the ripple touches
    for (const auto& s : shifts) first = std::min(first, s.first + std::min(0, s.second));
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const auto& tracks = std::as_const(tl).tracks(k);
        for (int i = 0; i < tracks.size(); ++i)
            if (!moving.contains(TrackRef{k, i}))
                for (const Clip& c : tracks[i].clips)
                    if (c.end() > first) return; // content that stays: only part of the timeline moves
    }
    // Where a frame lands; one in time taken out lands on the cut point (cut, if given, says it was in there)
    const auto moved = [&](int at, bool* cut) {
        for (const auto& s : shifts)
            if (s.second < 0 && s.first + s.second < at && at < s.first) {
                at = s.first; // counts from the end of the time taken out
                if (cut) *cut = true;
            }
        int d = 0;
        for (const auto& s : shifts)
            if (s.first <= at) d += s.second;
        return std::max(0, at + d);
    };
    // A moment (marker, note) in time taken out: goes with the content (Delete) or lands on the cut point
    const auto point = [&](int at) -> std::optional<int> {
        bool cut = false;
        const int to = moved(at, &cut);
        if (cut && markerCut == MarkerCut::Delete) return std::nullopt;
        return to;
    };
    moveMarkers(tl, point);
    QVector<TimelineNote> notes;
    notes.reserve(tl.notes.size());
    for (TimelineNote n : std::as_const(tl.notes))
        if (const auto at = point(n.at)) {
            n.at = *at;
            notes << n;
        }
    std::stable_sort(notes.begin(), notes.end(), [](const TimelineNote& a, const TimelineNote& b) { return a.at < b.at; });
    if (notes != tl.notes) tl.notes = notes;
    // A section is a stretch of time: both edges move like moments that land on the cut point, so time taken out
    // shortens it (a section only in that time goes); time inserted at an edge joins the section that ends there
    QVector<StorySection> sections;
    sections.reserve(tl.sections.size());
    for (StorySection s : std::as_const(tl.sections)) {
        s.from = moved(s.from, nullptr);
        s.to = moved(s.to, nullptr);
        if (s.to > s.from) sections << s;
    }
    if (sections != tl.sections) tl.sections = sections;
}

bool rippleFits(const Track& t, const QVector<QPair<int, int>>& shifts)
{
    int prevEnd = 0;
    for (const Clip& c : t.clips) {
        int d = 0;
        for (const auto& s : shifts)
            if (s.first <= c.start) d += s.second;
        if (c.start + d < prevEnd) return false; // (the first one: not before frame 0)
        prevEnd = c.start + d + c.length();
    }
    return true;
}

void rippleTracks(Timeline& tl, const QVector<QPair<int, int>>& primary, const QVector<TrackRef>& skip,
                  const QVector<QPair<int, int>>* markerShifts, MarkerCut markerCut)
{
    if (primary.isEmpty()) return;
    QVector<TrackRef> moving = skip; // tracks that go along (for markers, notes and sections)
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        auto& tracks = tl.tracks(k);
        for (int i = 0; i < tracks.size(); ++i) {
            Track& t = tracks[i];
            if (t.locked || skip.contains(TrackRef{k, i})) continue;
            moving << TrackRef{k, i};
            const QVector<QPair<int, int>>& shifts = primary;
            if (t.clips.isEmpty()) {
                Automation::rippleTrack(t, shifts);
                continue;
            }
            QVector<Clip> moved = t.clips;
            bool changed = false;
            for (Clip& c : moved) {
                int d = 0;
                for (const auto& s : shifts)
                    if (s.first <= c.start) d += s.second;
                c.start += d;
                changed |= d != 0;
            }
            // Order stays; if anything overlaps, the track stays as it is (its automation too)
            bool ok = moved.first().start >= 0;
            for (int j = 1; ok && j < moved.size(); ++j) ok = moved[j].start >= moved[j - 1].end();
            if (!ok) {
                moving.removeLast();
                continue;
            }
            // The automation moves with the time even where no clip of the track moved (points after the last clip)
            Automation::rippleTrack(t, shifts);
            if (!changed) continue;
            // release a dissolve that has been pushed apart (otherwise it would turn into fade out and fade in)
            for (int j = 1; j < moved.size(); ++j)
                if (t.clips[j - 1].end() == t.clips[j].start && moved[j - 1].end() != moved[j].start
                    && isDissolve(t.clips[j - 1], t.clips[j])) {
                    moved[j - 1].transOut = 0;
                    moved[j].transIn = 0;
                }
            t.clips = moved;
        }
    }
    // Subtitle tracks move along the same way (locked ones stay put, like DaVinci)
    for (SubtitleTrack& st : tl.subtitles)
        if (!st.locked) Subtitles::ripple(st, primary);
    rippleAnnotations(tl, markerShifts ? *markerShifts : primary, moving, markerCut);
}

int rippleRoom(const Timeline& tl, int from, const QVector<TrackRef>& skip)
{
    int room = INT_MAX / 2;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const auto& tracks = tl.tracks(k);
        for (int i = 0; i < tracks.size(); ++i) {
            const Track& t = tracks[i];
            if (t.locked || skip.contains(TrackRef{k, i})) continue;
            int standEnd = 0, firstMoving = -1; // end of the clips that stay, start of the first moving one
            for (const Clip& c : t.clips) {
                if (c.start < from) standEnd = std::max(standEnd, c.end());
                else if (firstMoving < 0) firstMoving = c.start;
            }
            if (firstMoving >= 0) room = std::min(room, firstMoving - standEnd);
        }
    }
    return std::max(0, room); // subtitles do not limit: they are shortened (Subtitles::ripple)
}

bool canCloseGap(const Timeline& tl, TrackRef on, int from, int to, bool allUnlocked, QString* why)
{
    from = std::max(0, from);
    if (to <= from || on.index < 0 || on.index >= tl.tracks(on.kind).size()) return false;
    if (allUnlocked) {
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (int i = 0; i < tl.tracks(k).size(); ++i)
                if (tl.tracks(k)[i].locked && !tl.tracks(k)[i].clips.isEmpty()) {
                    if (why)
                        *why = T("Die Spur %1 ist gesperrt – sie würde nicht mitrücken; entsperren, dann lässt sich "
                                 "die Lücke schließen")
                                   .arg(trackShortName({k, i}));
                    return false;
                }
        for (const SubtitleTrack& st : tl.subtitles)
            if (st.locked && !st.cues.isEmpty()) {
                if (why) *why = T("Eine Untertitelspur ist gesperrt – sie würde nicht mitrücken; entsperren, dann geht es");
                return false;
            }
    }
    if (tl.tracks(on.kind)[on.index].locked) { // the others would move, this one not: out of sync
        if (why) *why = T("Die Spur %1 ist gesperrt – entsperren, dann lässt sich die Lücke schließen").arg(trackShortName(on));
        return false;
    }
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const QVector<Track>& tracks = tl.tracks(k);
        for (int i = 0; i < tracks.size(); ++i) {
            if (tracks[i].locked) continue;
            for (const Clip& c : tracks[i].clips)
                if (c.start < to && c.end() > from) {
                    if (why)
                        *why = T("Auf %1 liegt in der Lücke etwas – die Spur sperren, dann lässt sich die Lücke schließen")
                                   .arg(trackShortName({k, i}));
                    return false;
                }
        }
    }
    for (const SubtitleTrack& st : tl.subtitles) {
        if (st.locked) continue;
        for (const SubtitleCue& cue : st.cues)
            if (cue.start < to && cue.end > from) {
                if (why) *why = T("In der Lücke liegt ein Untertitel – die Untertitelspur sperren, dann geht es");
                return false;
            }
    }
    // A clip that moves up but is linked to one that stays (its sound on a locked track) would come apart from it
    QSet<int> staying, moving;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k))
            for (const Clip& c : t.clips)
                if (c.linkId) (!t.locked && c.start >= to ? moving : staying).insert(c.linkId);
    if (staying.intersects(moving)) {
        if (why) *why = T("Hinter der Lücke liegt ein Clip, dessen Ton (oder Bild) auf einer gesperrten Spur liegt – er würde "
                          "auseinanderlaufen; die Spur entsperren");
        return false;
    }
    return true;
}

void closeGapRipple(Timeline& tl, int from, int to)
{
    from = std::max(0, from);
    if (to <= from) return;
    // Markers in the empty gap mark a moment, not content: they land on the cut point
    rippleTracks(tl, {{to, from - to}}, {}, nullptr, MarkerCut::MoveToCut);
}

void insertSubtitleGap(Timeline& tl, int frame, int length, const IdGen& newId)
{
    for (SubtitleTrack& st : tl.subtitles)
        if (!st.locked) Subtitles::insertGap(st, frame, length, newId);
}

QVector<int> linkedGroup(const Timeline& tl, int clipId)
{
    const Clip* c = findClip(tl, clipId);
    if (!c) return {};
    if (c->linkId == 0) return {clipId};
    QVector<int> ids;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            for (const auto& o : t.clips)
                if (o.linkId == c->linkId) ids << o.id;
    return ids;
}

QVector<int> groupOf(const Timeline& tl, int clipId)
{
    const Clip* c = findClip(tl, clipId);
    if (!c) return {};
    QVector<int> ids{clipId};
    if (c->groupId == 0) return ids;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            for (const auto& o : t.clips)
                if (o.groupId == c->groupId && o.id != clipId) ids << o.id;
    return ids;
}

QVector<int> groupsOf(const Timeline& tl, const QVector<int>& clipIds)
{
    QVector<int> out;
    for (int id : clipIds)
        if (const Clip* c = findClip(tl, id); c && c->groupId && !out.contains(c->groupId)) out << c->groupId;
    std::sort(out.begin(), out.end());
    return out;
}

int newGroupId(const Timeline& tl)
{
    int top = tl.groupNames.isEmpty() ? 0 : tl.groupNames.lastKey();
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            for (const auto& c : t.clips) top = std::max(top, c.groupId);
    return top + 1;
}

QString groupNameWithin(const QString& name)
{
    QString out = name.trimmed().left(kGroupNameMax);
    if (!out.isEmpty() && out.back().isHighSurrogate()) out.chop(1); // never half an emoji
    return out;
}

QString nextGroupName(const Timeline& tl, const QString& name)
{
    // A counter only when this function made it: "Intro 2" while a group "Intro" exists; "Round 16" stays whole
    QString base = name;
    static const QRegularExpression numbered(QStringLiteral("^(.*\\S) (\\d+)$"));
    const QList<QString> taken = tl.groupNames.values();
    if (const QRegularExpressionMatch m = numbered.match(name); m.hasMatch() && taken.contains(m.captured(1)))
        base = m.captured(1);
    for (int n = 2;; ++n) {
        const QString counter = QStringLiteral(" %1").arg(n);
        const QString out = groupNameWithin(base.left(kGroupNameMax - int(counter.size()))) + counter;
        if (!taken.contains(out)) return out;
    }
}

void dropLoneGroups(Timeline& tl)
{
    QHash<int, int> count; // group -> clips
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : std::as_const(tl).tracks(k))
            for (const auto& c : t.clips)
                if (c.groupId) ++count[c.groupId];
    if (std::any_of(count.cbegin(), count.cend(), [](int n) { return n < 2; }))
        changeClips(tl, [&](const Clip& c) { return c.groupId && count.value(c.groupId) < 2; },
                    [](Clip& c) { c.groupId = 0; });
    const QList<int> named = std::as_const(tl).groupNames.keys();
    for (int g : named)
        if (count.value(g) < 2) tl.groupNames.remove(g);
}

QVector<int> followGroups(const Timeline& before, Timeline& after, const QSet<int>& ignore)
{
    const auto grouped = [](const Timeline& tl) { // (most timelines have no group: nothing to build)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : tl.tracks(k))
                for (const Clip& c : t.clips)
                    if (c.groupId) return true;
        return false;
    };
    if (!grouped(after)) return {};
    struct Place {
        TrackRef ref;
        int start = 0, length = 0;
    };
    QHash<int, Place> was;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < before.tracks(k).size(); ++i)
            for (const Clip& c : before.tracks(k)[i].clips) was.insert(c.id, Place{{k, i}, c.start, c.length()});
    QMap<int, QVector<int>> groups; // group -> its clips in `after`
    QHash<int, QVector<int>> links;  // linkId -> clips in `after`
    QHash<int, Place> now;
    QHash<int, int> linkOf;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < after.tracks(k).size(); ++i)
            for (const Clip& c : std::as_const(after).tracks(k)[i].clips) {
                now.insert(c.id, Place{{k, i}, c.start, c.length()});
                if (c.groupId) groups[c.groupId] << c.id;
                if (c.linkId > 0) {
                    links[c.linkId] << c.id;
                    linkOf.insert(c.id, c.linkId);
                }
            }
    // The offset a clip only moved by (same track and length, not changed on purpose); nullopt = new, gone or changed
    const auto shiftOf = [&](int id) -> std::optional<int> {
        if (ignore.contains(id) || !was.contains(id) || !now.contains(id)) return std::nullopt;
        const Place& a = was[id];
        const Place& b = now[id];
        if (!(a.ref == b.ref) || a.length != b.length) return std::nullopt;
        return b.start - a.start;
    };
    const auto locked = [&](int id) { return after.track(now[id].ref).locked; };
    // 1. Per group the clips that should follow (with all their linked partners) and the offset
    struct Follow {
        int group = 0, d = 0;
        QVector<int> clips;
    };
    QVector<Follow> wanted;
    QSet<int> refused;
    QHash<int, int> claimed; // clip -> offset some group wants it moved by
    for (auto g = groups.cbegin(); g != groups.cend(); ++g) {
        QSet<int> offsets;
        QVector<TrackRef> driverTracks;
        int first = INT_MAX;
        for (int id : g.value())
            if (const std::optional<int> d = shiftOf(id); d && *d != 0) {
                offsets.insert(*d);
                first = std::min(first, was[id].start);
                if (!driverTracks.contains(now[id].ref)) driverTracks << now[id].ref;
            }
        if (offsets.size() != 1) continue; // nothing moved, or time taken out between the group's clips
        const int d = *offsets.cbegin();
        const int from = first + std::min(d, 0); // where the moved time begins
        Follow f{g.key(), d, {}};
        bool ok = true;
        // The group's clips that stayed after `from` - not on a track where the edit moved some of them itself (a V1
        // clip a reorder left in place stays there on purpose)
        for (int id : g.value()) {
            const std::optional<int> s = shiftOf(id);
            if (s && *s == 0 && was[id].start >= from && !driverTracks.contains(now[id].ref)) f.clips << id;
        }
        // Their linked partners go along wherever they start (a J-cut's sound before the moved time); one that cannot
        // (changed on purpose, moved otherwise) keeps the whole group in place: never picture apart from its sound
        for (qsizetype i = 0; i < f.clips.size() && ok; ++i)
            if (const int link = linkOf.value(f.clips[i]))
                for (int partner : links.value(link)) {
                    if (f.clips.contains(partner)) continue;
                    const std::optional<int> s = shiftOf(partner);
                    if (s && *s == d) continue; // moved with the drivers already
                    if (!s || *s != 0) ok = false;
                    else f.clips << partner;
                }
        if (f.clips.isEmpty()) continue;
        for (int id : std::as_const(f.clips))
            if (locked(id) || (claimed.contains(id) && claimed.value(id) != d)) ok = false;
        if (!ok) {
            refused.insert(f.group);
            continue;
        }
        for (int id : std::as_const(f.clips)) claimed.insert(id, d);
        wanted << f;
    }
    // 2. Room against where everything ends up: a group refused moves nothing, so the others are checked again
    QHash<int, int> moves; // clip -> offset
    for (bool changed = true; changed;) {
        changed = false;
        moves.clear();
        for (const Follow& f : std::as_const(wanted))
            for (int id : f.clips) moves.insert(id, f.d);
        for (qsizetype w = 0; w < wanted.size(); ++w) {
            const Follow& f = wanted[w];
            bool fits = true;
            for (int id : f.clips) {
                const Place& p = now[id];
                const int s = p.start + f.d, e = s + p.length;
                if (s < 0) fits = false;
                for (const Clip& o : std::as_const(after).track(p.ref).clips) {
                    if (o.id == id || !fits) continue;
                    const int os = o.start + moves.value(o.id);
                    if (os < e && s < os + o.length()) fits = false;
                }
                if (!fits) break;
            }
            if (!fits) {
                refused.insert(f.group);
                wanted.removeAt(w);
                changed = true;
                break;
            }
        }
    }
    if (!moves.isEmpty()) {
        QVector<TrackRef> touched;
        for (auto it = moves.cbegin(); it != moves.cend(); ++it)
            if (!touched.contains(now[it.key()].ref)) touched << now[it.key()].ref;
        changeClips(after, [&](const Clip& c) { return moves.contains(c.id); }, [&](Clip& c) { c.start += moves.value(c.id); });
        for (const TrackRef& r : touched) sortTrack(after.track(r));
    }
    QVector<int> out(refused.begin(), refused.end());
    std::sort(out.begin(), out.end());
    return out;
}

QVector<int> repeatedSound(const Timeline& tl, const QVector<int>& clipIds)
{
    const auto plain = [](const Clip& c) { return c.kind == ClipKind::Media && c.enabled && !c.isRetimed(); };
    QVector<int> out;
    for (const Track& track : tl.audio)
        for (const Clip& x : track.clips) {
            if (!clipIds.contains(x.id) || !plain(x) || x.mediaPath.isEmpty()) continue;
            // Parts of x that the same sound covers elsewhere (source frame = timeline frame - start + in on both)
            QVector<QPair<int, int>> spans;
            for (const Track& t : tl.audio) {
                if (t.muted) continue;
                for (const Clip& c : t.clips)
                    if (!clipIds.contains(c.id) && plain(c) && c.mediaPath == x.mediaPath
                        && c.audioStream == x.audioStream && c.start - c.in == x.start - x.in
                        && c.subframe == x.subframe && c.start < x.end() && c.end() > x.start)
                        spans << qMakePair(std::max(c.start, x.start), std::min(c.end(), x.end()));
            }
            std::sort(spans.begin(), spans.end());
            int covered = x.start;
            for (const auto& [from, to] : spans)
                if (from <= covered) covered = std::max(covered, to);
            if (covered >= x.end()) out << x.id;
        }
    return out;
}

namespace {

// After a cut gave the right pieces of link groups new links (old link -> new link): an uncut partner (on a track
// without a right piece) goes with the right piece it plays in sync with (same file and playback, same start - in,
// overlapping in time) - unless it is in sync with the left piece too (it lies under both, or only under the left
// one): then it stays, as before. A partner of another file (a recorder's sound to a camera's picture) goes with the
// piece it lies under more. The pieces: the clips of the link on the tracks that were cut.
void relinkUncut(Timeline& tl, const QHash<int, int>& rightLinks)
{
    const auto inSync = [](const Clip& a, const Clip& b) {
        return a.mediaPath == b.mediaPath && a.start - a.in == b.start - b.in && a.start < b.end() && b.start < a.end()
               && a.speed == b.speed && a.reverse == b.reverse && a.freeze == b.freeze && a.ramp == b.ramp;
    };
    QHash<int, int> relink; // clip id -> new link
    for (auto m = rightLinks.cbegin(); m != rightLinks.cend(); ++m) {
        const int oldLink = m.key(), newLink = m.value();
        QVector<const Clip*> right, left, partners;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : std::as_const(tl).tracks(k)) {
                const bool cut = std::any_of(t.clips.cbegin(), t.clips.cend(), [&](const Clip& c) { return c.linkId == newLink; });
                for (const Clip& c : t.clips) {
                    if (c.linkId == newLink) right << &c;
                    else if (c.linkId == oldLink) (cut ? left : partners) << &c;
                }
            }
        const auto overlap = [](const Clip* a, const QVector<const Clip*>& pieces) {
            int n = 0;
            for (const Clip* p : pieces) n += std::max(0, std::min(a->end(), p->end()) - std::max(a->start, p->start));
            return n;
        };
        for (const Clip* c : std::as_const(partners)) {
            if (!c->keepRegion.isEmpty()) continue; // kill feed copies follow their clip their own way (cutCopiesLikeBases)
            const auto sameFile = [&](const Clip* p) { return p->mediaPath == c->mediaPath; };
            const bool ofTheFile = std::any_of(right.cbegin(), right.cend(), sameFile)
                                   || std::any_of(left.cbegin(), left.cend(), sameFile);
            if (ofTheFile ? std::any_of(right.cbegin(), right.cend(), [&](const Clip* r) { return inSync(*c, *r); })
                                && std::none_of(left.cbegin(), left.cend(), [&](const Clip* l) { return inSync(*c, *l); })
                          // another file (camera + recorder): with the piece it lies under more
                          : overlap(c, right) > overlap(c, left))
                relink.insert(c->id, newLink);
        }
    }
    if (!relink.isEmpty())
        changeClips(tl, [&](const Clip& c) { return relink.contains(c.id); }, [&](Clip& c) { c.linkId = relink.value(c.id); });
}

} // namespace

void resolvePendingLinks(Timeline& tl, const IdGen& newLinkId)
{
    // The pieces of each provisional id. A clip cut twice in one edit (two clips pasted or moved over it) hands the
    // same provisional id to two pieces of its track: those become groups of their own - the track with the most
    // pieces sets the groups, a piece of another track joins the one it overlaps most (never a second piece of its
    // track in one group: then it gets a group of its own). Without such a track all pieces are one group, as before.
    struct Piece {
        int id;
        TrackRef ref;
        int start, end;
    };
    QHash<int, QVector<Piece>> pieces; // provisional id -> pieces (video tracks first, each track by start)
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        const auto& tracks = std::as_const(tl).tracks(k);
        for (int i = 0; i < tracks.size(); ++i)
            for (const Clip& c : tracks[i].clips)
                if (c.linkId < 0) pieces[c.linkId] << Piece{c.id, TrackRef{k, i}, c.start, c.end()};
    }
    if (pieces.isEmpty()) return;
    QHash<int, int> groupOf; // clip id -> group; 0 when left out
    int groupCount = 1;
    for (const QVector<Piece>& ps : std::as_const(pieces)) {
        TrackRef main = ps.first().ref;
        qsizetype most = 0;
        for (const Piece& p : ps)
            if (const auto n = std::count_if(ps.cbegin(), ps.cend(), [&](const Piece& q) { return q.ref == p.ref; }); n > most) {
                most = n;
                main = p.ref;
            }
        if (most <= 1) continue;
        QVector<QVector<const Piece*>> groups;
        for (const Piece& p : ps)
            if (p.ref == main) groups << QVector<const Piece*>{&p};
        for (const Piece& p : ps) {
            if (p.ref == main) continue;
            int best = 0, bestOverlap = INT_MIN; // (negative: the distance)
            for (int g = 0; g < groups.size(); ++g) {
                const Piece* r = groups[g].first();
                if (const int o = std::min(p.end, r->end) - std::max(p.start, r->start); o > bestOverlap) {
                    best = g;
                    bestOverlap = o;
                }
            }
            if (std::any_of(groups[best].cbegin(), groups[best].cend(), [&](const Piece* q) { return q->ref == p.ref; })) {
                best = int(groups.size());
                groups << QVector<const Piece*>{};
            }
            groups[best] << &p;
        }
        for (int g = 0; g < groups.size(); ++g)
            for (const Piece* p : std::as_const(groups[g])) groupOf.insert(p->id, g);
        groupCount = std::max(groupCount, int(groups.size()));
    }
    QHash<QPair<int, int>, int> map; // (provisional id, group) -> new link
    changeClips(tl, [](const Clip& c) { return c.linkId < 0; }, [&](Clip& c) {
        const auto key = qMakePair(c.linkId, groupOf.value(c.id, 0));
        if (!map.contains(key)) map[key] = newLinkId();
        c.linkId = map[key];
    });
    // The uncut partners, group by group (a partner goes with the first piece it plays in sync with)
    for (int g = 0; g < groupCount; ++g) {
        QHash<int, int> rightLinks;
        for (auto m = map.cbegin(); m != map.cend(); ++m)
            if (m.key().second == g) rightLinks.insert(-m.key().first, m.value());
        if (!rightLinks.isEmpty()) relinkUncut(tl, rightLinks);
    }
}

QVector<QPair<int, int>> linksApart(const Timeline& before, const Timeline& after, const QSet<int>& ignore)
{
    const auto playsLike = [](const Clip& a, const Clip& b) {
        return a.speed == b.speed && a.reverse == b.reverse && a.freeze == b.freeze && a.ramp == b.ramp;
    };
    const auto linked = [](const Timeline& tl) {
        QHash<int, Clip> m;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : tl.tracks(k))
                for (const Clip& c : t.clips)
                    if (c.linkId > 0) m.insert(c.id, c);
        return m;
    };
    const QHash<int, Clip> was = linked(before), now = linked(after);
    QHash<int, QVector<int>> groups; // link -> clips in both, same link, same playback
    for (auto it = now.cbegin(); it != now.cend(); ++it) {
        const auto old = was.constFind(it.key());
        if (old == was.cend() || ignore.contains(it.key()) || old->linkId != it->linkId || !playsLike(*old, *it)) continue;
        groups[it->linkId] << it.key();
    }
    QVector<QPair<int, int>> out;
    for (const QVector<int>& ids : std::as_const(groups))
        for (qsizetype i = 0; i < ids.size(); ++i)
            for (qsizetype j = i + 1; j < ids.size(); ++j) {
                const Clip &a0 = was[ids[i]], &b0 = was[ids[j]], &a1 = now[ids[i]], &b1 = now[ids[j]];
                if (!playsLike(a1, b1)) continue;
                const int d0 = (a0.start - a0.in) - (b0.start - b0.in), d1 = (a1.start - a1.in) - (b1.start - b1.in);
                const bool synced = a0.mediaPath == b0.mediaPath ? d0 == 0 : a0.start < b0.end() && b0.start < a0.end();
                if (synced && d0 != d1) out << qMakePair(std::min(ids[i], ids[j]), std::max(ids[i], ids[j]));
            }
    std::sort(out.begin(), out.end()); // (the hash's order changes per run: the message names the same pair each time)
    return out;
}

void cutCopiesLikeBases(const Timeline& before, Timeline& after, const IdGen& newId)
{
    const auto isCopy = [](const Clip& c) { return !c.keepRegion.isEmpty() && c.linkId > 0; };
    if (std::none_of(after.video.cbegin(), after.video.cend(), [&](const Track& t) {
            return std::any_of(t.clips.cbegin(), t.clips.cend(), isCopy);
        }))
        return;
    QHash<int, const Clip*> was, now;
    QHash<int, int> wasTrack, nowTrack;
    for (int i = 0; i < before.video.size(); ++i)
        for (const Clip& c : before.video[i].clips) was.insert(c.id, &c), wasTrack.insert(c.id, i);
    for (int i = 0; i < after.video.size(); ++i)
        for (const Clip& c : after.video[i].clips) now.insert(c.id, &c), nowTrack.insert(c.id, i);
    // Same file and the same part of it at the same place, played the same way (the copy's clip or a piece of it)
    const auto inSync = [](const Clip& x, const Clip& base) {
        return x.keepRegion.isEmpty() && x.mediaPath == base.mediaPath && x.start - x.in == base.start - base.in
               && x.speed == base.speed && x.reverse == base.reverse && x.freeze == base.freeze
               && x.freezeFrame == base.freezeFrame && x.ramp == base.ramp;
    };
    const auto sameTime = [](const Clip& a, const Clip& b) { return a.start == b.start && a.in == b.in && a.out == b.out; };
    QHash<int, QVector<Clip>> cut; // copy id -> its pieces (none: gone)
    for (int ti = 0; ti < after.video.size(); ++ti) {
        if (after.video[ti].locked) continue;
        for (const Clip& c : after.video[ti].clips) {
            const Clip* prev = was.value(c.id);
            if (!isCopy(c) || !prev || !sameTime(*prev, c)) continue; // new, or changed by the edit itself
            // Its clip before the edit: linked to it, in sync where they overlap
            const Clip* base = nullptr;
            for (const Track& t : before.video)
                for (const Clip& b : t.clips)
                    if (!base && b.linkId == c.linkId && inSync(b, c) && b.start < c.end() && b.end() > c.start) base = &b;
            if (!base) continue;
            const Clip* still = now.value(base->id);
            if (still && (sameTime(*still, *base) || !inSync(*still, *base) || still->linkId != base->linkId
                          || nowTrack.value(base->id) != wasTrack.value(base->id)))
                continue; // untouched, or moved/changed on purpose: not this kind of edit
            // Its track now, by uid: a track delete or reorder shifts the indices (gone: nothing was cut there)
            const int bt = wasTrack.value(base->id);
            const int at = followTrack(after.video, before.video[bt].uid.value, bt);
            if (at < 0) continue;
            // The pieces of the clip left in place on its track (clearRange: the right one with the provisional link)
            QVector<const Clip*> pieces;
            for (const Clip& x : after.video[at].clips)
                if ((x.id == base->id || !was.contains(x.id)) && inSync(x, *base) && x.start >= base->start
                    && x.end() <= base->end() && (x.linkId == base->linkId || x.linkId == -base->linkId))
                    pieces << &x;
            std::sort(pieces.begin(), pieces.end(), [](const Clip* a, const Clip* b) { return a->start < b->start; });
            QVector<Clip> out;
            bool kept = false;
            for (const Clip* x : pieces) {
                const int lo = std::max(x->start, c.start), hi = std::min(x->end(), c.end());
                if (hi <= lo) continue;
                Clip q = c;
                q.start = lo;
                q.in = c.in + (lo - c.start);
                q.out = q.in + (hi - lo) - 1;
                if (lo > c.start) q.transIn = 0, q.fadeIn = 0;
                if (hi < c.end()) q.transOut = 0, q.fadeOut = 0;
                Comp::followHead(q, lo - c.start, after.frameRate);
                q.linkId = x->linkId;
                kept = kept || x->id == base->id;
                q.id = x->id == base->id ? c.id : 0;
                out << q;
            }
            // The piece over the clip's own keeps the copy's id (else the first), the others get new ones
            if (!kept && !out.isEmpty()) out[0].id = c.id;
            for (Clip& q : out)
                if (!q.id) q.id = newId();
            cut.insert(c.id, out);
        }
    }
    if (cut.isEmpty()) return;
    for (Track& t : after.video) {
        if (std::none_of(t.clips.cbegin(), t.clips.cend(), [&](const Clip& c) { return cut.contains(c.id); })) continue;
        QVector<Clip> clips;
        for (const Clip& c : std::as_const(t.clips))
            if (cut.contains(c.id)) clips << cut.value(c.id);
            else clips << c;
        t.clips = clips;
        sortTrack(t);
    }
}

void clearRange(Track& track, int start, int end, const IdGen& newId, double fps)
{
    if (end <= start) return;
    // Nothing there: the track stays untouched (read-only, undo snapshots share its clips)
    const QVector<Clip>& clips = std::as_const(track.clips);
    if (std::none_of(clips.cbegin(), clips.cend(), [&](const Clip& c) { return c.end() > start && c.start < end; })) return;
    QVector<Clip> result;
    for (const Clip& c : clips) {
        if (c.end() <= start || c.start >= end) { // no overlap
            result << c;
            continue;
        }
        if (c.start < start && c.end() > end) { // range lies in the middle of the clip -> split
            Clip left = c;
            left.out = c.in + (start - c.start) - 1;
            left.transOut = 0;
            left.fadeOut = 0;
            Clip right = c;
            right.id = newId();
            right.linkId = c.linkId > 0 ? -c.linkId : c.linkId; // provisional, see resolvePendingLinks
            right.in = c.in + (end - c.start);
            right.start = end;
            right.transIn = 0;
            right.fadeIn = 0;
            Comp::followHead(right, end - c.start, fps);
            result << left << right;
        } else if (c.start < start) { // cut off the end
            Clip left = c;
            left.out = c.in + (start - c.start) - 1;
            left.transOut = 0;
            left.fadeOut = 0;
            result << left;
        } else if (c.end() > end) { // cut off the start
            Clip right = c;
            right.in = c.in + (end - c.start);
            right.start = end;
            right.transIn = 0;
            right.fadeIn = 0;
            Comp::followHead(right, end - c.start, fps);
            result << right;
        }
        // otherwise: completely covered -> gone
    }
    track.clips = result;
    sortTrack(track);
}

void placeClip(Track& track, const Clip& clip, const IdGen& newId, double fps)
{
    clearRange(track, clip.start, clip.end(), newId, fps);
    track.clips << clip;
    sortTrack(track);
}

bool removeClip(Timeline& tl, int clipId)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        for (auto& t : tl.tracks(k)) {
            for (int i = 0; i < t.clips.size(); ++i) {
                if (t.clips[i].id == clipId) {
                    t.clips.removeAt(i);
                    return true;
                }
            }
        }
    }
    return false;
}

void insertGap(Timeline& tl, const QVector<TrackRef>& tracks, int frame, int length,
               const IdGen& newClipId, const IdGen& newLinkId)
{
    if (length <= 0) return;
    QVector<int> spanning;
    for (const TrackRef& ref : tracks) {
        Track& t = tl.track(ref);
        for (const Clip& c : t.clips)
            if (c.start < frame && c.end() > frame) spanning << c.id;
        clearDissolveAt(t, frame); // the new clip goes right there
    }
    splitAt(tl, spanning, frame, newClipId, newLinkId);
    for (const TrackRef& ref : tracks) shiftFrom(tl.track(ref), frame, length);
}

void shiftFrom(Track& track, int frame, int delta)
{
    for (Clip& c : track.clips)
        if (c.start >= frame) c.start += delta;
    sortTrack(track);
    if (delta != 0) Automation::rippleTrack(track, {{frame, delta}});
}

void clearDissolveAt(Track& track, int frame)
{
    // Read first, written only where there is one (undo snapshots share the clips of the other tracks)
    for (qsizetype i = 0; i + 1 < track.clips.size(); ++i)
        if (const Clip& a = std::as_const(track.clips)[i]; a.end() == frame && isDissolve(a, std::as_const(track.clips)[i + 1])) {
            track.clips[i].transOut = 0;
            track.clips[i + 1].transIn = 0;
        }
}

QVector<int> splitAt(Timeline& tl, const QVector<int>& clipIds, int frame,
                     const IdGen& newClipId, const IdGen& newLinkId, bool cutGroups)
{
    QVector<int> created;
    QHash<int, int> linkMap; // old linkId -> new linkId of the right parts
    QHash<int, int> groupMap; // old groupId -> group of the right parts
    int nextGroup = 0;
    for (int id : clipIds) {
        TrackRef ref;
        Clip* c = findClip(tl, id, &ref);
        if (!c || frame <= c->start || frame >= c->end()) continue;
        const Clip original = *c;
        Clip right = *c;
        right.id = newClipId();
        right.in = c->in + (frame - c->start);
        right.start = frame;
        right.transIn = 0; // new cut without transition/fade
        right.fadeIn = 0;
        c->transOut = 0;
        c->fadeOut = 0;
        if (c->linkId) {
            if (!linkMap.contains(c->linkId)) linkMap[c->linkId] = newLinkId();
            right.linkId = linkMap[c->linkId];
        }
        if (c->groupId && cutGroups) {
            if (!nextGroup) nextGroup = newGroupId(tl);
            if (!groupMap.contains(c->groupId)) groupMap[c->groupId] = nextGroup++;
            right.groupId = groupMap[c->groupId];
        }
        c->out = c->in + (frame - c->start) - 1;
        Keys::split(original, *c, right); // split keyframes, interpolated value at the edge
        Comp::followHead(right, frame - original.start, tl.frameRate); // its graph's picture stays in place
        Track& t = tl.track(ref);
        t.clips << right;
        sortTrack(t);
        created << right.id;
    }
    relinkUncut(tl, linkMap); // a partner that starts after the cut plays with the right piece
    if (!groupMap.isEmpty()) {
        // The group's clips after the cut go with the right pieces (new ids are above all old ones: no right piece
        // matches an old group)
        QSet<int> later; // (a clip on a locked track stays as it is: in the old group)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : std::as_const(tl).tracks(k))
                if (!t.locked)
                    for (const Clip& c : t.clips)
                        if (c.start >= frame && groupMap.contains(c.groupId)) later.insert(c.id);
        changeClips(tl, [&](const Clip& c) { return later.contains(c.id); },
                    [&](Clip& c) { c.groupId = groupMap.value(c.groupId); });
        // The right group is named after the left one with the next free number ("Intro" -> "Intro 2", its own cut
        // later -> "Intro 3"): two groups of one name could not be told apart
        for (auto it = groupMap.cbegin(); it != groupMap.cend(); ++it)
            if (const QString name = tl.groupNames.value(it.key()); !name.isEmpty())
                tl.groupNames.insert(it.value(), nextGroupName(tl, name));
    }
    return created;
}

void ensureTracks(Timeline& tl, TrackKind kind, int count)
{
    auto& tracks = tl.tracks(kind);
    while (tracks.size() < count) {
        Track t;
        t.kind = kind; // name empty = default ("Video 3" etc.)
        tracks << t;
    }
}

RippleResult rippleDelete(Timeline& tl, const QVector<int>& clipIds)
{
    // Deleted ranges of all tracks combined
    const QVector<TrackRef> edited = tracksOf(tl, clipIds);
    QVector<QPair<int, int>> ranges;
    struct Span { int start, end, link; bool picture; };
    QVector<Span> spans; // the deleted clips (before)
    for (int id : clipIds) {
        TrackRef ref;
        if (const Clip* c = findClip(tl, id, &ref)) {
            ranges << qMakePair(c->start, c->end());
            spans << Span{c->start, c->end(), c->linkId, ref.kind == TrackKind::Video};
        }
    }
    std::sort(ranges.begin(), ranges.end());
    QVector<QPair<int, int>> merged;
    for (const auto& r : ranges) {
        if (!merged.isEmpty() && r.first <= merged.last().second) merged.last().second = std::max(merged.last().second, r.second);
        else merged << r;
    }
    // What stays on the affected tracks
    QVector<QVector<Clip>> kept;
    QVector<QPair<int, int>> covered; // [start, end) of the clips that stay, all affected tracks
    for (const TrackRef& ref : edited) {
        QVector<Clip> rest;
        for (const Clip& c : std::as_const(tl).track(ref).clips)
            if (!clipIds.contains(c.id)) {
                rest << c;
                covered << qMakePair(c.start, c.end());
            }
        kept << rest;
    }
    std::sort(covered.begin(), covered.end());
    // The time taken out: the deleted time where nothing stays on any affected track. Every track moves up by it
    // together (the others in rippleTracks): each affected track by only its own gaps took linked clips apart (two
    // clips deleted on different tracks at different times), and taking out time where a clip stays on another
    // affected track (an L-cut: the sound of the deleted clip under the next picture) moved that clip against its
    // sound. Nothing on the affected tracks lies in that time, so none of their clips can run into another.
    QVector<QPair<int, int>> shifts; // (end of the time taken out, minus its length)
    for (const auto& r : merged) {
        int from = r.first;
        for (const auto& c : std::as_const(covered)) {
            if (c.second <= from || c.first >= r.second) continue;
            if (c.first > from) shifts << qMakePair(c.first, from - c.first);
            from = std::max(from, c.second);
            if (from >= r.second) break;
        }
        if (from < r.second) shifts << qMakePair(r.second, from - r.second);
    }
    // Only the affected tracks are written here (undo snapshots share the rest)
    for (qsizetype i = 0; i < edited.size(); ++i) {
        QVector<Clip>& rest = kept[i];
        for (Clip& c : rest) {
            int d = 0;
            for (const auto& s : std::as_const(shifts))
                if (s.first <= c.start) d += s.second;
            c.start += d;
        }
        Track& t = tl.track(edited[i]);
        t.clips = rest;
        sortTrack(t);
        Automation::rippleTrack(t, shifts);
    }
    rippleTracks(tl, shifts, edited);
    RippleResult result;
    for (const auto& r : std::as_const(merged)) result.deleted += r.second - r.first;
    for (const auto& s : std::as_const(shifts)) result.removed -= s.second;
    // The time meant to go: of a linked group with a picture the picture's time (its sound's own J/L tail under the
    // next clip is no loss, a shorter sound does not make it less), of other clips their time; how much of it went
    QSet<int> withPicture;
    for (const Span& span : std::as_const(spans))
        if (span.link > 0 && span.picture) withPicture.insert(span.link);
    QVector<QPair<int, int>> meant;
    for (const Span& span : std::as_const(spans))
        if (span.picture || span.link <= 0 || !withPicture.contains(span.link)) meant << qMakePair(span.start, span.end);
    std::sort(meant.begin(), meant.end());
    QVector<QPair<int, int>> meantMerged;
    for (const auto& r : std::as_const(meant)) {
        if (!meantMerged.isEmpty() && r.first <= meantMerged.last().second)
            meantMerged.last().second = std::max(meantMerged.last().second, r.second);
        else meantMerged << r;
    }
    for (const auto& m : std::as_const(meantMerged)) {
        result.meant += m.second - m.first;
        for (const auto& s : std::as_const(shifts)) // the time taken out: [end - length, end)
            result.meantRemoved += std::max(0, std::min(m.second, s.first) - std::max(m.first, s.first + s.second));
    }
    return result;
}

int clampTrackDelta(const Timeline& tl, const QVector<int>& clipIds, TrackKind anchorKind, int trackDelta)
{
    int lowest = INT_MAX; // the lowest clip of the anchor kind
    for (int id : clipIds) {
        TrackRef ref;
        if (!findClip(tl, id, &ref)) continue;
        trackDelta = std::max(trackDelta, -ref.index);
        if (ref.kind == anchorKind) lowest = std::min(lowest, ref.index);
    }
    if (lowest != INT_MAX) trackDelta = std::min(trackDelta, int(tl.tracks(anchorKind).size()) - 1 - lowest);
    return trackDelta;
}

void shiftFine(Clip& c, int fine)
{
    const qint64 total = std::clamp(qint64(c.start) * 100 + c.subframe + fine,
                                    qint64(0), qint64(INT_MAX) * 100 + 99);
    c.start = int(total / 100);
    c.subframe = int(total % 100);
}

void moveClips(Timeline& tl, const QVector<int>& clipIds, int deltaFrames,
               TrackKind anchorKind, int trackDelta, const IdGen& newId)
{
    moveClips(tl, clipIds, [deltaFrames](const Clip& c) { return c.start + deltaFrames; },
              anchorKind, trackDelta, newId);
}

void moveClips(Timeline& tl, const QVector<int>& clipIds, const std::function<int(const Clip&)>& targetStart,
               TrackKind anchorKind, int trackDelta, const IdGen& newId)
{
    trackDelta = clampTrackDelta(tl, clipIds, anchorKind, trackDelta);
    struct Moving { Clip clip; TrackRef target; };
    QVector<Moving> moving;
    for (int id : clipIds) {
        TrackRef ref;
        const Clip* c = findClip(tl, id, &ref);
        if (!c) continue;
        Moving m{*c, ref};
        m.clip.start = std::max(0, targetStart(*c));
        m.target.index = ref.index + trackDelta;
        moving << m;
    }
    // remove all first, then place anew -> clips of the selection do not overwrite each other
    for (const auto& m : moving) {
        removeClip(tl, m.clip.id);
        ensureTracks(tl, m.target.kind, m.target.index + 1);
    }
    for (const auto& m : moving) placeClip(tl.track(m.target), m.clip, newId, tl.frameRate);
}

int clampTrim(const Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
              const SourceLength& sourceLength, bool overwrite)
{
    for (int id : clipIds) {
        TrackRef ref;
        const Clip* c = findClip(tl, id, &ref);
        if (!c) continue;
        const auto& clips = tl.track(ref).clips;
        const int idx = int(c - clips.constData());
        if (edge == Edge::Start) {
            const int prevEnd = idx > 0 && !overwrite ? clips[idx - 1].end() : 0;
            if (!c->isGenerated()) delta = std::max(delta, -c->in); // not before the start of the material
            delta = std::max(delta, prevEnd - c->start);  // not into the left neighbor (nor before frame 0)
            delta = std::min(delta, c->length() - 1);     // at least 1 frame
        } else {
            const int len = sourceLength ? sourceLength(*c) : 0;
            // Not past the end of the material - only growth is limited: a clip that already reaches past it (a
            // nested timeline got shorter, a file was relinked to a shorter one) shortens by what was asked
            if (len > 0 && delta > 0) delta = std::min(delta, std::max(0, len - 1 - c->out));
            if (idx + 1 < clips.size() && !overwrite) delta = std::min(delta, clips[idx + 1].start - c->end());
            delta = std::max(delta, 1 - c->length());
        }
    }
    return delta;
}

void trimClips(Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
               const SourceLength& sourceLength)
{
    delta = clampTrim(tl, clipIds, edge, delta, sourceLength);
    if (delta == 0) return;
    for (int id : clipIds) {
        Clip* c = findClip(tl, id);
        if (!c) continue;
        if (edge == Edge::Start) {
            c->start += delta;
            c->in += delta;
            Comp::followHead(*c, delta, tl.frameRate);
        } else {
            c->out += delta;
        }
    }
}

void trimClipsOver(Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
                   const SourceLength& sourceLength, const IdGen& newId)
{
    delta = clampTrim(tl, clipIds, edge, delta, sourceLength, true);
    if (delta == 0) return;
    for (int id : clipIds) {
        TrackRef ref;
        const Clip* c = findClip(tl, id, &ref);
        if (!c) continue;
        Clip trimmed = *c;
        if (edge == Edge::Start) {
            trimmed.start += delta;
            trimmed.in += delta;
            Comp::followHead(trimmed, delta, tl.frameRate);
        } else {
            trimmed.out += delta;
        }
        Track& track = tl.track(ref);
        track.clips.removeIf([id](const Clip& o) { return o.id == id; });
        placeClip(track, trimmed, newId, tl.frameRate); // overwrites what the longer clip covers now
    }
}

namespace {

// Neighbors of a clip on its track (nullptr = none)
struct Neighbors {
    const Clip* clip = nullptr;
    const Clip* prev = nullptr;
    const Clip* next = nullptr;
};
Neighbors neighbors(const Timeline& tl, int clipId)
{
    TrackRef ref;
    const Clip* c = findClip(tl, clipId, &ref);
    if (!c) return {};
    const auto& clips = tl.track(ref).clips;
    const int idx = int(c - clips.constData());
    return {c, idx > 0 ? &clips[idx - 1] : nullptr, idx + 1 < clips.size() ? &clips[idx + 1] : nullptr};
}

// Limits for "move start by d" (start and in move along) or "move end by d" (out moves)
void limitStart(const Clip& c, int& lo, int& hi)
{
    if (!c.isGenerated()) lo = std::max(lo, -c.in);
    hi = std::min(hi, c.length() - 1);
}
void limitEnd(const Clip& c, int& lo, int& hi, const SourceLength& sourceLength)
{
    const int len = sourceLength ? sourceLength(c) : 0;
    if (len > 0 && !c.isGenerated()) hi = std::min(hi, len - 1 - c.out);
    lo = std::max(lo, 1 - c.length());
}

} // namespace

namespace {
// A ripple head trim by delta: how the other tracks move (like the track with the most trimmed clips). atCut: from
// the cut on (the content moves - a sound effect on a kill inside the clip goes with it, duel 18.11.); atEnd: from
// each clip's old end (as before; a track where atCut would overlap)
void headTrimShifts(const Timeline& tl, const TrimEdit& e, int delta, QVector<QPair<int, int>>* atCut,
                    QVector<QPair<int, int>>* atEnd, QPair<int, int>* lead = nullptr)
{
    QMap<QPair<int, int>, QPair<QVector<QPair<int, int>>, QVector<QPair<int, int>>>> perTrack;
    for (int id : e.ids) {
        TrackRef ref;
        if (const Clip* c = findClip(tl, id, &ref)) {
            auto& [cut, end] = perTrack[qMakePair(int(ref.kind), ref.index)];
            cut << qMakePair(c->start + std::max(0, delta), -delta);
            end << qMakePair(c->end(), -delta);
        }
    }
    atCut->clear();
    atEnd->clear();
    for (auto it = perTrack.cbegin(); it != perTrack.cend(); ++it)
        if (it.value().first.size() > atCut->size()) {
            *atCut = it.value().first;
            *atEnd = it.value().second;
            if (lead) *lead = it.key();
        }
}

// Every unlocked track outside `skip` fits with `shifts` (rippleFits)
bool allFit(const Timeline& tl, const QVector<TrackRef>& skip, const QVector<QPair<int, int>>& shifts)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size(); ++i) {
            const Track& t = tl.tracks(k)[i];
            if (!t.locked && !skip.contains(TrackRef{k, i}) && !rippleFits(t, shifts)) return false;
        }
    return true;
}

// A head trim moves all other tracks from the cut when every one of them fits that way, else all of them from the
// old end (as before 0.24): one rule for every track, so a linked picture and sound on two tracks never move by
// different amounts (review 18.11.)
QVector<QPair<int, int>> headTrimRipple(const Timeline& tl, const TrimEdit& e, int delta, QPair<int, int>* lead = nullptr)
{
    QVector<QPair<int, int>> atCut, atEnd;
    headTrimShifts(tl, e, delta, &atCut, &atEnd, lead);
    return allFit(tl, tracksOf(tl, e.ids), atCut) ? atCut : atEnd;
}
} // namespace

int clampTrimEdit(const Timeline& tl, const TrimEdit& e, int delta, const SourceLength& sourceLength)
{
    int lo = INT_MIN / 2, hi = INT_MAX / 2;
    switch (e.kind) {
    case TrimKind::Ripple: {
        // Neighbors do not limit: the rest of the track moves along. The other tracks move along from the
        // (earliest) old end; shortening only as far as they have room.
        int from = INT_MAX;
        QMap<QPair<int, int>, int> perTrack; // several clips of one track: the rest moves by the sum
        for (int id : e.ids) {
            TrackRef ref;
            if (const Clip* c = findClip(tl, id, &ref)) {
                if (e.edge == Edge::Start) limitStart(*c, lo, hi);
                else limitEnd(*c, lo, hi, sourceLength);
                // (A head trim may move what lies over the clip after the cut instead, headTrimRipple)
                from = std::min(from, c->end());
                ++perTrack[qMakePair(int(ref.kind), ref.index)];
            }
        }
        if (from != INT_MAX && e.edge == Edge::Start && delta > 0) {
            // Head trim (headTrimRipple): the furthest shortening for which all other tracks fit from the cut, or
            // all of them from the old end. Each way alone moves further clips the further it goes, so each has a
            // last delta that fits: found by halving
            const QVector<TrackRef> skip = tracksOf(tl, e.ids);
            const auto furthest = [&](bool cut) {
                const auto fits = [&](int d) {
                    QVector<QPair<int, int>> atCut, atEnd;
                    headTrimShifts(tl, e, d, &atCut, &atEnd);
                    return allFit(tl, skip, cut ? atCut : atEnd);
                };
                const int top = std::min(delta, hi);
                if (fits(top)) return top;
                int ok = 0, no = top;
                while (no - ok > 1) {
                    const int mid = ok + (no - ok) / 2;
                    (fits(mid) ? ok : no) = mid;
                }
                return ok;
            };
            hi = std::min(hi, std::max(furthest(true), furthest(false)));
        } else if (from != INT_MAX) {
            int most = 1;
            for (int n : perTrack) most = std::max(most, n);
            const int room = rippleRoom(tl, from, tracksOf(tl, e.ids)) / most;
            if (e.edge == Edge::Start) hi = std::min(hi, room);
            else lo = std::max(lo, -room);
        }
        break;
    }
    case TrimKind::Roll:
        for (int id : e.ids) {
            const auto n = neighbors(tl, id);
            if (!n.clip) continue;
            limitEnd(*n.clip, lo, hi, sourceLength);
            if (n.next && !e.rightIds.contains(n.next->id)) hi = std::min(hi, n.next->start - n.clip->end());
        }
        for (int id : e.rightIds) {
            const auto n = neighbors(tl, id);
            if (!n.clip) continue;
            limitStart(*n.clip, lo, hi);
            // left partner limits via limitEnd, otherwise gap or frame 0
            if (!n.prev || !e.ids.contains(n.prev->id)) lo = std::max(lo, (n.prev ? n.prev->end() : 0) - n.clip->start);
        }
        break;
    case TrimKind::Slip:
        for (int id : e.ids)
            if (const Clip* c = findClip(tl, id); c && !c->isGenerated()) {
                lo = std::max(lo, -c->in);
                const int len = sourceLength ? sourceLength(*c) : 0;
                if (len > 0) hi = std::min(hi, len - 1 - c->out);
            }
        break;
    case TrimKind::Slide:
        for (int id : e.ids) {
            const auto n = neighbors(tl, id);
            if (!n.clip) continue;
            // adjacent neighbor is trimmed along, otherwise the gap limits
            if (n.prev && n.prev->end() == n.clip->start && !e.ids.contains(n.prev->id))
                limitEnd(*n.prev, lo, hi, sourceLength);
            else if (!n.prev || !e.ids.contains(n.prev->id))
                lo = std::max(lo, (n.prev ? n.prev->end() : 0) - n.clip->start);
            if (n.next && n.next->start == n.clip->end() && !e.ids.contains(n.next->id))
                limitStart(*n.next, lo, hi);
            else if (n.next && !e.ids.contains(n.next->id))
                hi = std::min(hi, n.next->start - n.clip->end());
        }
        break;
    }
    if (lo > hi) return 0;
    return std::clamp(delta, std::min(lo, 0), std::max(hi, 0));
}

void applyTrimEdit(Timeline& tl, const TrimEdit& e, int delta, const SourceLength& sourceLength, MarkerCut markerCut)
{
    delta = clampTrimEdit(tl, e, delta, sourceLength);
    if (delta == 0) return;
    switch (e.kind) {
    case TrimKind::Ripple: {
        // per track: clips from the old end of the trimmed clip on move by its length change,
        // the other unlocked tracks likewise
        const QVector<TrackRef> edited = tracksOf(tl, e.ids);
        const int shift = e.edge == Edge::Start ? -delta : delta;
        // Other tracks move like the track with the most trimmed clips (per clip from its old end),
        // otherwise they drift apart with several clips on one track
        QVector<QPair<int, int>> shifts;
        QPair<int, int> lead; // the track the others follow
        if (e.edge == Edge::Start) {
            shifts = headTrimRipple(tl, e, delta, &lead);
        } else {
            QMap<QPair<int, int>, QVector<QPair<int, int>>> perTrack; // (kind, index) -> (old end, offset)
            for (int id : e.ids) {
                TrackRef ref;
                if (const Clip* c = findClip(tl, id, &ref)) perTrack[qMakePair(int(ref.kind), ref.index)] << qMakePair(c->end(), shift);
            }
            for (auto it = perTrack.cbegin(); it != perTrack.cend(); ++it)
                if (it.value().size() > shifts.size()) {
                    shifts = it.value();
                    lead = it.key();
                }
        }
        // Automation of the trimmed tracks: the time trimmed off goes (head: at the clip's start, where its content
        // moves from), time added comes in there
        QMap<QPair<int, int>, QVector<QPair<int, int>>> autoShifts;
        for (int id : e.ids) {
            TrackRef ref;
            if (const Clip* c = findClip(tl, id, &ref)) {
                auto& list = autoShifts[qMakePair(int(ref.kind), ref.index)];
                if (e.edge == Edge::End) list << qMakePair(c->end(), delta);
                else if (delta > 0) list << qMakePair(c->start + delta, -delta);
                else list << qMakePair(c->start, -delta);
            }
        }
        for (auto it = autoShifts.cbegin(); it != autoShifts.cend(); ++it) {
            Track& t = tl.track(TrackRef{TrackKind(it.key().first), it.key().second});
            Automation::rippleTrack(t, it.value());
        }
        for (int id : e.ids) {
            TrackRef ref;
            Clip* c = findClip(tl, id, &ref);
            if (!c) continue;
            const int oldEnd = c->end();
            if (e.edge == Edge::Start) {
                c->in += delta; // the clip stays, its content moves: like a head trim for the graph
                Comp::followHead(*c, delta, tl.frameRate);
            } else {
                c->out += delta;
            }
            // further trimmed clips of the same track move too (otherwise, depending on the order, a gap remains
            // or the rest slides under them)
            for (Clip& o : tl.track(ref).clips)
                if (o.id != id && o.start >= oldEnd) o.start += shift;
        }
        // Markers follow the content of the lead track's trimmed clips (head: from the clip's start, like its
        // automation), so a marker on the trimmed-off part goes and one on the rest stays on its picture
        const QVector<QPair<int, int>> markerShifts = autoShifts.value(lead);
        if (!shifts.isEmpty())
            rippleTracks(tl, shifts, edited, &markerShifts, markerCut);
        break;
    }
    case TrimKind::Roll:
        for (int id : e.ids)
            if (Clip* c = findClip(tl, id)) c->out += delta;
        for (int id : e.rightIds)
            if (Clip* c = findClip(tl, id)) {
                c->start += delta;
                c->in += delta;
                Comp::followHead(*c, delta, tl.frameRate);
            }
        break;
    case TrimKind::Slip:
        // Only which source frames play changes: keyframes stay where they are in the clip (stored as source frames,
        // they used to move with the content, some out of the clip)
        for (int id : e.ids)
            if (Clip* c = findClip(tl, id); c && !c->isGenerated()) {
                c->in += delta;
                c->out += delta;
                Keys::shiftWithIn(*c, delta);
            }
        break;
    case TrimKind::Slide: {
        // remember neighbors first (pointers stay valid, nothing is inserted/removed)
        QVector<int> prevs, nexts;
        for (int id : e.ids) {
            const auto n = neighbors(tl, id);
            if (!n.clip) continue;
            if (n.prev && n.prev->end() == n.clip->start && !e.ids.contains(n.prev->id)) prevs << n.prev->id;
            if (n.next && n.next->start == n.clip->end() && !e.ids.contains(n.next->id)) nexts << n.next->id;
        }
        for (int id : prevs)
            if (Clip* c = findClip(tl, id)) c->out += delta;
        for (int id : nexts)
            if (Clip* c = findClip(tl, id)) {
                c->start += delta;
                c->in += delta;
                Comp::followHead(*c, delta, tl.frameRate);
            }
        for (int id : e.ids)
            if (Clip* c = findClip(tl, id)) c->start += delta;
        break;
    }
    }
}

namespace {

// The spans of clips [from, to) of a track, as if the track held only those clips
QVector<TransitionSpan> transitionsOf(const QVector<Clip>& clips, qsizetype from, qsizetype to,
                                      const SourceLength& sourceLength)
{
    QVector<TransitionSpan> spans;
    // Portion of the start that a transition already occupies (dissolve + fade out fit in the clip)
    int usedIn = 0;
    for (qsizetype i = from; i < to; ++i) {
        const Clip& c = clips[i];
        const Clip* prev = i > from ? &clips[i - 1] : nullptr;
        const Clip* next = i + 1 < to ? &clips[i + 1] : nullptr;
        const bool dissolveIn = prev && isDissolve(*prev, c);
        if (!dissolveIn) usedIn = 0; // otherwise already set at the predecessor
        if (c.transIn > 0 && !dissolveIn) { // fade in
            usedIn = std::min(c.transIn, c.length());
            spans << TransitionSpan{0, c.id, c.start, c.start + usedIn, c.start, c.transInStyle};
        }
        if (c.transOut <= 0) continue;
        const int room = c.length() - usedIn;
        if (next && isDissolve(c, *next)) {
            // Dissolve around the cut (a hit shows each clip on its own side of it: no handles needed)
            const bool handles = sourceLength && !c.transOutStyle.isHit();
            const int srcLen = handles ? sourceLength(c) : 0;
            const int handleOut = srcLen > 0 ? srcLen - 1 - c.out : INT_MAX / 2;
            const int nextSrcLen = handles ? sourceLength(*next) : 0;
            const int handleIn = nextSrcLen > 0 ? next->in : INT_MAX / 2; // still: any
            // l1 frames before the cut (needs material before next->in), l2 after (needs material after c.out)
            const TransitionAlign align = c.transOutStyle.align;
            auto before = [align](int len) {
                return align == TransitionAlign::Start ? 0 : align == TransitionAlign::End ? len : len / 2;
            };
            int len = std::min(c.transOut, next->transIn);
            for (; len > 0; --len) {
                const int l1 = before(len), l2 = len - l1;
                if (l2 <= handleOut && l1 <= handleIn && l1 <= room && l2 <= next->length()) break;
            }
            if (len > 0) {
                const int l1 = before(len), l2 = len - l1;
                spans << TransitionSpan{c.id, next->id, c.end() - l1, c.end() + l2, c.end(), c.transOutStyle};
                usedIn = l2;
            } else {
                usedIn = 0;
            }
            continue; // start of the next clip is thereby done (dissolveIn)
        }
        const int len = std::min(c.transOut, room); // fade out
        if (len > 0) spans << TransitionSpan{c.id, 0, c.end() - len, c.end(), c.end(), c.transOutStyle};
    }
    return spans;
}

} // namespace

QVector<TransitionSpan> transitions(const Track& track, const SourceLength& sourceLength)
{
    return transitionsOf(track.clips, 0, track.clips.size(), sourceLength);
}

QVector<TransitionSpan> transitionsAt(const Track& track, int frame, const SourceLength& sourceLength)
{
    return transitionsIn(track, frame, frame, sourceLength);
}

QVector<TransitionSpan> transitionsIn(const Track& track, int first, int last, const SourceLength& sourceLength)
{
    const QVector<Clip>& clips = track.clips;
    // A clip's spans lie within it, a dissolve's up to the end of the next clip: only clips starting at or before
    // `last`, and of those starting at or before `first` only the last one and the one before it, can have a span there
    const auto startingBy = [&](int frame) {
        return std::upper_bound(clips.begin(), clips.end(), frame, [](int f, const Clip& c) { return f < c.start; })
               - clips.begin() - 1;
    };
    const qsizetype end = startingBy(last);
    if (end < 0) return {};
    // A clip's transitions depend on the dissolves into it: from the start of that chain on (where nothing comes in,
    // the whole track's walk starts afresh too). The clip after `end` is there as its partner; its own spans start
    // after the frames and are dropped below.
    qsizetype from = std::max<qsizetype>(0, startingBy(first) - 1);
    while (from > 0 && isDissolve(clips[from - 1], clips[from])) --from;
    QVector<TransitionSpan> spans = transitionsOf(clips, from, std::min(clips.size(), end + 2), sourceLength);
    spans.removeIf([first, last](const TransitionSpan& s) { return last < s.start || first >= s.end; });
    return spans;
}

double fadeRamp(const Clip& c, double t)
{
    const int length = c.length();
    const int fi = std::min(c.fadeIn, length);
    const int fo = std::min(c.fadeOut, length - fi);
    double g = 1.0;
    if (fi > 0 && t < fi) g = std::min(g, t / fi);
    if (fo > 0 && t >= length - fo) g = std::min(g, (length - 1 - t) / fo);
    return std::clamp(g, 0.0, 1.0);
}

double audioFadeGain(const Clip& c, double t)
{
    return std::sin(fadeRamp(c, t) * M_PI / 2);
}

double audioTransitionGain(const TransitionSpan& s, int clipId, double frame)
{
    if (frame < s.start || frame >= s.end || (clipId != s.leftId && clipId != s.rightId)) return 1.0;
    const int len = std::max(1, s.length());
    const double i = frame - s.start;
    // like the engine: fade in i/len, fade out (len-1-i)/len
    const double t = std::clamp(clipId == s.rightId ? i / len : (len - 1 - i) / len, 0.0, 1.0);
    // Curve like DaVinci (also applies to fading in/out to silence): +3 dB = equal power (sine),
    // 0 dB = linear (levels add up to 1), -3 dB = t^1.5 (middle -9 dB per side)
    switch (s.style.audio) {
    case AudioCurve::Zero: return t;
    case AudioCurve::Minus3dB: return t * std::sqrt(t);
    default: return std::sin(t * M_PI / 2);
    }
}

bool isDissolve(const Clip& a, const Clip& b)
{
    return a.end() == b.start && a.transOut > 0 && b.transIn > 0 && !a.transOutAlone && !b.transInAlone;
}

void detachTransitions(Timeline& tl, const QVector<int>& clipIds)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (auto& t : tl.tracks(k))
            for (int i = 0; i + 1 < t.clips.size(); ++i) {
                Clip& a = t.clips[i];
                Clip& b = t.clips[i + 1];
                if (!isDissolve(a, b)) continue;
                if (clipIds.contains(a.id) == clipIds.contains(b.id)) continue;
                a.transOut = 0;
                b.transIn = 0;
            }
}

namespace {
// ids of the clips whose end (outSide) or start lies in a dissolve
void dissolveSides(const Timeline& tl, QSet<int>& outSide, QSet<int>& inSide)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k))
            for (int i = 0; i + 1 < t.clips.size(); ++i) {
                const Clip& a = t.clips[i];
                const Clip& b = t.clips[i + 1];
                if (!isDissolve(a, b)) continue;
                outSide.insert(a.id);
                inSide.insert(b.id);
            }
}
} // namespace

void unpairBrokenDissolves(const Timeline& before, Timeline& after)
{
    QSet<int> outBefore, inBefore, outAfter, inAfter;
    dissolveSides(before, outBefore, inBefore);
    if (outBefore.isEmpty()) return;
    dissolveSides(after, outAfter, inAfter);
    const auto brokenOut = [&](const Clip& c) { return c.transOut > 0 && outBefore.contains(c.id) && !outAfter.contains(c.id); };
    const auto brokenIn = [&](const Clip& c) { return c.transIn > 0 && inBefore.contains(c.id) && !inAfter.contains(c.id); };
    changeClips(after, [&](const Clip& c) { return brokenOut(c) || brokenIn(c); }, [&](Clip& c) {
        if (brokenOut(c)) c.transOut = 0;
        if (brokenIn(c)) c.transIn = 0;
    });
}

void forgetSlotLengths(const Timeline& before, Timeline& after)
{
    // The ids of a slot instance: the clips of the same slot that touch each other on a track
    const auto instance = [](const QVector<Clip>& cs, int i, QSet<int>& ids) {
        int lo = i, hi = i;
        while (lo > 0 && cs[lo - 1].slot.id == cs[i].slot.id && cs[lo - 1].end() == cs[lo].start) --lo;
        while (hi + 1 < cs.size() && cs[hi + 1].slot.id == cs[i].slot.id && cs[hi].end() == cs[hi + 1].start) ++hi;
        for (int k = lo; k <= hi; ++k) ids.insert(cs[k].id);
    };
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        QVector<Track>& tracks = after.tracks(k);
        for (int ti = 0; ti < tracks.size(); ++ti) {
            // Read first, written only where needed (unchanged tracks stay shared with the undo snapshot)
            const QVector<Clip>& cs = std::as_const(tracks)[ti].clips;
            QSet<int> ids; // the instance as it is now and as it was (a trimmed part may not touch the others anymore)
            for (int i = 0; i < cs.size(); ++i) {
                const Clip& c = cs[i];
                if (c.slot.nominalLen <= 0 || ids.contains(c.id)) continue;
                TrackRef ref;
                const Clip* b = findClip(before, c.id, &ref);
                if (b && b->length() == c.length()) continue;
                instance(cs, i, ids);
                if (b) {
                    const QVector<Clip>& bs = before.tracks(ref.kind)[ref.index].clips;
                    for (int j = 0; j < bs.size(); ++j)
                        if (bs[j].id == c.id) instance(bs, j, ids);
                }
            }
            if (ids.isEmpty()) continue;
            for (Clip& c : tracks[ti].clips)
                if (c.slot.nominalLen > 0 && ids.contains(c.id)) c.slot.nominalLen = 0;
        }
    }
}

void keepFadesApart(const Timeline& before, Timeline& after)
{
    // Clips that were already adjacent with a transition at the same edge before (right clip id per left one)
    QHash<int, int> touchedBefore;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : before.tracks(k))
            for (int i = 0; i + 1 < t.clips.size(); ++i) {
                const Clip& a = t.clips[i];
                const Clip& b = t.clips[i + 1];
                if (a.end() == b.start && a.transOut > 0 && b.transIn > 0) touchedBefore.insert(a.id, b.id);
            }
    // The flags are worked out on the side and only changed clips are written (unchanged tracks stay shared with
    // the undo snapshot)
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        QVector<Track>& tracks = after.tracks(k);
        for (int ti = 0; ti < tracks.size(); ++ti) {
            const QVector<Clip>& cs = std::as_const(tracks)[ti].clips;
            const int n = int(cs.size());
            QVector<char> outAlone(n), inAlone(n);
            for (int i = 0; i < n; ++i) {
                outAlone[i] = cs[i].transOutAlone;
                inAlone[i] = cs[i].transInAlone;
            }
            for (int i = 0; i < n; ++i) {
                const Clip& a = cs[i];
                const Clip* b = i + 1 < n ? &cs[i + 1] : nullptr;
                const bool touching = b && a.end() == b->start && a.transOut > 0 && b->transIn > 0;
                if (!touching) {
                    outAlone[i] = false;
                    if (b) inAlone[i + 1] = false;
                    continue;
                }
                if (outAlone[i] || inAlone[i + 1]) { // stays standalone (mark both sides the same)
                    outAlone[i] = inAlone[i + 1] = true;
                    continue;
                }
                if (touchedBefore.value(a.id) == b->id) continue; // was already a dissolve or deliberately made one
                // Newly bumped together: only leave standalone if both transitions were already there before
                const Clip* a0 = findClip(before, a.id);
                const Clip* b0 = findClip(before, b->id);
                if (a0 && b0 && a0->transOut > 0 && b0->transIn > 0) outAlone[i] = inAlone[i + 1] = true;
            }
            // First clip of each track: a fade in without predecessor is never marked standalone
            if (n > 0) inAlone[0] = false;
            for (int i = 0; i < n; ++i) {
                const Clip& c = std::as_const(tracks)[ti].clips[i];
                if (c.transOutAlone == bool(outAlone[i]) && c.transInAlone == bool(inAlone[i])) continue;
                Clip& m = tracks[ti].clips[i];
                m.transOutAlone = outAlone[i];
                m.transInAlone = inAlone[i];
            }
        }
    }
}

bool onlyDisabledAt(const Timeline& tl, int frame)
{
    bool off = false;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (frame < c.start || frame >= c.end() || c.isAdjustment()) continue;
            if (c.enabled) return false;
            off = true;
        }
        if (!off) continue;
        // In a dissolve with a disabled clip the other one shows across the whole span. (Its real length may be shorter
        // than without the files' lengths: then no note where one could be.)
        for (const TransitionSpan& s : transitionsAt(t, frame, [](const Clip&) { return 0; }))
            for (const int id : {s.leftId, s.rightId})
                for (const Clip& c : t.clips)
                    if (s.isDissolve() && c.id == id && c.enabled && !c.isAdjustment()) return false;
    }
    return off;
}

int endFrame(const Timeline& tl)
{
    int end = 0;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            if (!t.clips.isEmpty()) end = std::max(end, t.clips.last().end());
    return end;
}

bool soundOnly(const Timeline& tl)
{
    const auto filled = [](const Track& t) { return !t.clips.isEmpty(); };
    return std::any_of(tl.audio.cbegin(), tl.audio.cend(), filled)
           && std::none_of(tl.video.cbegin(), tl.video.cend(), filled)
           && std::all_of(tl.subtitles.cbegin(), tl.subtitles.cend(),
                          [](const SubtitleTrack& t) { return t.cues.isEmpty(); });
}

bool sameSound(const Timeline& a, const Timeline& b)
{
    QSet<int> seen;
    const std::function<bool(const Timeline&, const Timeline&)> same = [&](const Timeline& x, const Timeline& y) {
        if (x.audio != y.audio || x.masterVolumeDb != y.masterVolumeDb || x.audioChannels != y.audioChannels
            || x.angles != y.angles)
            return false;
        for (const Track& t : x.audio)
            for (const Clip& c : t.clips) {
                if (!c.isNested() || seen.contains(c.sequenceId)) continue;
                seen.insert(c.sequenceId);
                const bool inA = a.nested && a.nested->contains(c.sequenceId), inB = b.nested && b.nested->contains(c.sequenceId);
                if (inA != inB) return false;
                if (inA && !same(*a.nested->constFind(c.sequenceId), *b.nested->constFind(c.sequenceId))) return false;
            }
        return true;
    };
    return same(a, b);
}

int leadGap(const Timeline& tl, bool playingOnly)
{
    int first = -1;
    const auto take = [&first](int at) { first = first < 0 ? at : std::min(first, at); };
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k)) {
            if (playingOnly && (k == TrackKind::Video ? t.hidden : t.muted)) continue;
            for (const Clip& c : t.clips) // (sorted by start)
                if (!playingOnly || (c.enabled && !c.isAdjustment())) { // (an adjustment clip alone shows nothing)
                    take(c.start);
                    break;
                }
        }
    for (const SubtitleTrack& st : tl.subtitles)
        if (!st.cues.isEmpty() && (!playingOnly || st.enabled)) take(st.cues.front().start);
    return std::max(0, first);
}

bool sameNested(const Timeline& a, const Timeline& b)
{
    if (a.nested == b.nested) return true;
    if (!a.nested || !b.nested || *a.nested != *b.nested) return false;
    for (auto it = a.nested->cbegin(); it != a.nested->cend(); ++it)
        if (const Timeline other = b.nested->value(it.key()); it->angles != other.angles || it->frameSize != other.frameSize)
            return false; // a sequence's own resolution changed: fitted in anew even when its clips stayed the same
    return true;
}

bool usesMediaOnVideo(const Timeline& tl, const QString& path)
{
    for (const auto& t : tl.video)
        for (const Clip& c : t.clips) {
            if (c.mediaPath == path) return true;
            if (c.isTitle() && c.title.look.texture == path) return true; // a title's texture picture
            if (c.isTitle() && c.title.code.images.values().contains(path)) return true; // a picture a code clip draws
            for (const EffectInstance& e : c.effects) // a file a compositing node reads
                if (e.effectId == QLatin1String(Comp::kEffectId) && Comp::mediaPaths(e).contains(path)) return true;
        }
    return false;
}

int followTrack(const QVector<Track>& tracks, quint64 uid, int index)
{
    if (index >= 0 && index < tracks.size() && tracks[index].uid.value == uid) return index;
    for (int i = 0; i < tracks.size(); ++i)
        if (tracks[i].uid.value == uid) return i;
    return -1;
}

} // namespace TimelineOps
