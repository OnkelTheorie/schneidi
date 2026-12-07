// SPDX-License-Identifier: AGPL-3.0-only
// Editor: subtitle tracks (part of Editor, own file for overview)
#include "core/Editor.h"

#include "core/Captions.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Subtitles.h"

#include <QSet>
#include <algorithm>
#include <climits>

namespace {

bool validTrack(const Timeline& tl, int index)
{
    return index >= 0 && index < tl.subtitles.size();
}

// Limits for an entry: end of the previous, start of the next (INT_MAX = none)
void neighbours(const SubtitleTrack& t, int id, int* lo, int* hi)
{
    *lo = 0;
    *hi = INT_MAX;
    for (int i = 0; i < t.cues.size(); ++i)
        if (t.cues[i].id == id) {
            if (i > 0) *lo = t.cues[i - 1].end;
            if (i + 1 < t.cues.size()) *hi = t.cues[i + 1].start;
        }
}

// The cues into a new track, each with a new id. Cues one after another (an SRT file, a transcript, an AI's list) are
// the track as they come; placing each (it sorts the whole track) took minutes for 100000 cues. Overlapping ones are
// placed one by one: a later cue covers an earlier one.
void placeAll(SubtitleTrack& t, const QVector<SubtitleCue>& cues, Project* p)
{
    bool apart = t.cues.isEmpty();
    int end = INT_MIN;
    for (const SubtitleCue& c : cues) {
        if (c.end <= c.start) continue; // place() drops it
        if (c.start < end) {
            apart = false;
            break;
        }
        end = c.end;
    }
    if (apart) {
        t.cues.reserve(cues.size());
        for (SubtitleCue c : cues) {
            c.id = p->newClipId();
            if (c.end > c.start) t.cues << c;
        }
        return;
    }
    for (SubtitleCue c : cues) {
        c.id = p->newClipId();
        Subtitles::place(t, c);
    }
    for (SubtitleCue& c : t.cues) // the right part of a cue that a later, overlapping one split
        if (c.id == 0) c.id = p->newClipId();
}

} // namespace

bool Editor::isSubtitle(int id) const
{
    return Subtitles::find(m_project->timeline(), id) != nullptr;
}

bool Editor::isSubtitleTrackLocked(int index) const
{
    const Timeline& tl = m_project->timeline();
    return validTrack(tl, index) && tl.subtitles[index].locked;
}

QVector<int> Editor::selectedSubtitles() const
{
    QVector<int> out;
    const Timeline& tl = m_project->timeline();
    for (int t = 0; t < tl.subtitles.size(); ++t)
        if (!tl.subtitles[t].locked)
            for (const SubtitleCue& c : tl.subtitles[t].cues)
                if (m_selection->contains(c.id)) out << c.id;
    return out;
}

int Editor::addSubtitleTrack()
{
    const Timeline& cur = m_project->timeline();
    const int index = cur.subtitles.size();
    const bool anyOn = std::any_of(cur.subtitles.begin(), cur.subtitles.end(), [](const SubtitleTrack& t) { return t.enabled; });
    m_project->edit(T("Untertitelspur hinzufügen"), [&](Timeline& tl) {
        SubtitleTrack t;
        t.style = Subtitles::defaultStyle(m_project->timelineFormat().size());
        t.enabled = !anyOn;
        tl.subtitles << t;
    });
    return index;
}

int Editor::addSubtitleTrack(const SubtitleTrack& track, const QString& undoText)
{
    const Timeline& cur = m_project->timeline();
    const int index = cur.subtitles.size();
    const bool anyOn = std::any_of(cur.subtitles.begin(), cur.subtitles.end(), [](const SubtitleTrack& t) { return t.enabled; });
    Project* p = m_project;
    m_project->edit(undoText.isEmpty() ? T("Untertitelspur hinzufügen") : undoText, [&](Timeline& tl) {
        SubtitleTrack t = track;
        t.name = track.name.simplified();
        t.enabled = !anyOn;
        t.locked = false;
        t.captionGroup = 0;
        t.cues.clear();
        placeAll(t, track.cues, p);
        tl.subtitles << t;
    });
    return index;
}

void Editor::removeSubtitleTrack(int index)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index) || cur.subtitles[index].locked) return; // locked like video/audio tracks
    QSet<int> ids;
    for (const SubtitleCue& c : cur.subtitles[index].cues) ids.insert(c.id);
    if (m_selection->ids().intersects(ids)) m_selection->set(m_selection->ids() - ids);
    if (m_selection->subtitleTrack() == index) m_selection->clear(); // a track behind it is followed (followSelectedTrack)
    m_project->edit(T("Untertitelspur löschen"), [&](Timeline& tl) { tl.subtitles.removeAt(index); });
}

void Editor::setSubtitleTrackEnabled(int index, bool on)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index) || cur.subtitles[index].enabled == on) return;
    m_project->edit(on ? T("Untertitelspur einblenden") : T("Untertitelspur ausblenden"), [&](Timeline& tl) {
        tl.subtitles[index].enabled = on; // several at once are fine (e.g. two speakers, see importSubtitles' stack)
    });
}

void Editor::toggleSubtitleTrackLock(int index)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index)) return;
    setTracksLocked({}, {index}, !cur.subtitles[index].locked);
}

void Editor::renameSubtitleTrack(int index, const QString& name)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index)) return;
    QString n = name.simplified();
    if (n == subtitleTrackDisplayName(SubtitleTrack{}, index)) n.clear();
    if (n == cur.subtitles[index].name) return;
    m_project->edit(T("Spur umbenennen"), [&](Timeline& tl) { tl.subtitles[index].name = n; });
}

void Editor::setSubtitleStyle(int index, const QString& text, const std::function<void(TitleStyle&)>& fn,
                              const QString& mergeKey)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index)) return;
    TitleStyle st = cur.subtitles[index].style;
    fn(st);
    if (st == cur.subtitles[index].style) return;
    m_project->edit(text, [&](Timeline& tl) { tl.subtitles[index].style = st; }, mergeKey);
}

void Editor::setSubtitleCueStyle(const QVector<int>& ids, const QString& text,
                                 const std::function<void(SubtitleStyleOverride&)>& fn, const QString& mergeKey)
{
    const Timeline& cur = m_project->timeline();
    QVector<int> targets;
    QSet<int> seen;
    bool changed = false;
    for (int id : ids) {
        if (seen.contains(id)) continue;
        seen.insert(id);
        int track = -1;
        const SubtitleCue* c = Subtitles::find(cur, id, &track);
        if (!c || cur.subtitles[track].locked) continue;
        SubtitleStyleOverride ov = c->style.value_or(SubtitleStyleOverride{});
        fn(ov);
        ov.dropSameAs(cur.subtitles[track].style);
        const std::optional<SubtitleStyleOverride> after =
            ov.isEmpty() ? std::nullopt : std::optional<SubtitleStyleOverride>(ov);
        if (after != c->style) changed = true;
        targets << id;
    }
    if (!changed) return;
    m_project->edit(
        text,
        [&](Timeline& tl) {
            for (int id : targets) {
                int track = -1;
                SubtitleCue* c = Subtitles::find(tl, id, &track);
                if (!c) continue;
                SubtitleStyleOverride ov = c->style.value_or(SubtitleStyleOverride{});
                fn(ov);
                ov.dropSameAs(tl.subtitles[track].style);
                c->style = ov.isEmpty() ? std::nullopt : std::optional<SubtitleStyleOverride>(ov);
            }
        },
        mergeKey);
}

void Editor::resetSubtitleCueStyle(const QVector<int>& ids)
{
    setSubtitleCueStyle(ids, T("Auf Spurstil zurücksetzen"), [](SubtitleStyleOverride& ov) { ov = {}; });
}

int Editor::addSubtitle(int frame, int track, const QString& text)
{
    frame = std::max(0, frame);
    const Timeline& cur = m_project->timeline();
    if (track < 0) {
        track = 0;
        for (int i = 0; i < cur.subtitles.size(); ++i)
            if (cur.subtitles[i].enabled) track = i;
    }
    const bool create = track >= cur.subtitles.size();
    if (create) track = cur.subtitles.size();
    if (!create && (cur.subtitles[track].locked || Subtitles::cueAt(cur.subtitles[track], frame) >= 0)) return 0;
    int end = frame + 3 * m_project->fps(); // like DaVinci: 3 s
    if (!create)
        for (const SubtitleCue& c : cur.subtitles[track].cues)
            if (c.start > frame) end = std::min(end, c.start);
    const bool anyOn = std::any_of(cur.subtitles.begin(), cur.subtitles.end(), [](const SubtitleTrack& t) { return t.enabled; });
    const int id = m_project->newClipId();
    m_project->edit(T("Untertitel hinzufügen"), [&](Timeline& tl) {
        while (tl.subtitles.size() <= track) {
            SubtitleTrack t;
            t.style = Subtitles::defaultStyle(m_project->timelineFormat().size());
            t.enabled = !anyOn;
            tl.subtitles << t;
        }
        Subtitles::place(tl.subtitles[track], SubtitleCue{id, frame, end, text.isNull() ? T("Untertitel") : text});
    });
    m_selection->set({id});
    return id;
}

void Editor::setSubtitleText(int id, const QString& text, const QString& mergeKey)
{
    int track = -1;
    const SubtitleCue* c = Subtitles::find(m_project->timeline(), id, &track);
    if (!c || c->text == text || isSubtitleTrackLocked(track)) return;
    m_project->edit(T("Untertiteltext"), [&](Timeline& tl) {
        if (SubtitleCue* cue = Subtitles::find(tl, id)) cue->text = text;
    }, mergeKey);
}

void Editor::setSubtitleTiming(int id, int start, int end)
{
    int track = -1;
    const Timeline& cur = m_project->timeline();
    const SubtitleCue* c = Subtitles::find(cur, id, &track);
    if (!c || isSubtitleTrackLocked(track)) return;
    int lo, hi;
    neighbours(cur.subtitles[track], id, &lo, &hi);
    start = std::clamp(start, lo, std::min(hi, INT_MAX - 1) - 1);
    end = std::clamp(end, start + 1, hi);
    if (start == c->start && end == c->end) return;
    if (end - start != c->end - c->start) { // an edge moved: word captions keep at least one word
        SubtitleCue test = *c;
        Captions::crop(test, start, end);
        if (Captions::lostAllWords(*c, test)) return;
    }
    m_project->edit(T("Untertitel-Zeiten"), [&](Timeline& tl) {
        if (SubtitleCue* cue = Subtitles::find(tl, id)) {
            // Moved as a whole: the words go along; otherwise an edge moved and the words stay where they are spoken
            if (end - start == cue->end - cue->start) cue->start = start, cue->end = end;
            else Captions::crop(*cue, start, end);
        }
    });
}

int Editor::clampSubtitleTrackDelta(const QVector<int>& ids, int trackDelta) const
{
    const Timeline& tl = m_project->timeline();
    for (int id : ids) {
        int t = -1;
        if (!Subtitles::find(tl, id, &t)) continue;
        trackDelta = std::clamp(trackDelta, -t, int(tl.subtitles.size()) - 1 - t);
    }
    return trackDelta;
}

void Editor::moveSubtitles(const QVector<int>& ids, int delta, int trackDelta)
{
    const Timeline& cur = m_project->timeline();
    QVector<int> cues;
    int minStart = INT_MAX;
    trackDelta = clampSubtitleTrackDelta(ids, trackDelta);
    for (int id : ids) {
        int t = -1;
        const SubtitleCue* c = Subtitles::find(cur, id, &t);
        if (!c || cur.subtitles[t].locked || (trackDelta && cur.subtitles[t + trackDelta].locked)) continue;
        cues << id;
        minStart = std::min(minStart, c->start);
    }
    if (cues.isEmpty()) return;
    // Clips of a mixed selection move along in time, on their own tracks
    QVector<int> clips = withCopies(editable(clipIdsOf(QSet<int>(ids.begin(), ids.end()))));
    for (int id : clips) minStart = std::min(minStart, TimelineOps::findClip(cur, id)->start);
    delta = std::max(delta, -minStart);
    if (delta == 0 && trackDelta == 0) return;
    if (delta == 0) clips.clear();
    Project* p = m_project;
    m_project->edit(clips.isEmpty() ? T("Untertitel verschieben") : T("Clips verschieben"), [&](Timeline& tl) {
        Subtitles::move(tl, cues, delta, trackDelta, [p] { return p->newClipId(); });
        if (clips.isEmpty()) return;
        TimelineOps::detachTransitions(tl, clips);
        TimelineOps::moveClips(tl, clips, delta, TrackKind::Video, 0, [p] { return p->newClipId(); });
    });
}

int Editor::clampSubtitleTrim(int id, TimelineOps::Edge edge, int delta) const
{
    int track = -1;
    const Timeline& tl = m_project->timeline();
    const SubtitleCue* c = Subtitles::find(tl, id, &track);
    if (!c) return 0;
    int lo, hi;
    neighbours(tl.subtitles[track], id, &lo, &hi);
    // Word captions: at least one word stays (trimming off all of them left an empty, invisible cue)
    if (edge == TimelineOps::Edge::Start)
        return std::clamp(delta, lo - c->start, std::min(c->length() - 1, Captions::maxStartDelta(*c)));
    const long long maxGrow = hi == INT_MAX ? INT_MAX / 2 : hi - c->end;
    return std::clamp<long long>(delta, std::max(1 - c->length(), Captions::minEndDelta(*c)), maxGrow);
}

void Editor::trimSubtitle(int id, TimelineOps::Edge edge, int delta)
{
    int track = -1;
    const SubtitleCue* c = Subtitles::find(m_project->timeline(), id, &track);
    if (!c || isSubtitleTrackLocked(track)) return;
    delta = clampSubtitleTrim(id, edge, delta);
    if (delta == 0) return;
    m_project->edit(T("Untertitel trimmen"), [&](Timeline& tl) {
        if (SubtitleCue* cue = Subtitles::find(tl, id)) {
            // The words stay where they are spoken; trimmed-off words leave the text
            if (edge == TimelineOps::Edge::Start) Captions::crop(*cue, cue->start + delta, cue->end);
            else Captions::crop(*cue, cue->start, cue->end + delta);
        }
    });
}

int Editor::importSubtitles(const QVector<SubtitleCue>& cues, const QString& name, int stack)
{
    if (cues.isEmpty()) return -1;
    const Timeline& cur = m_project->timeline();
    const int index = cur.subtitles.size();
    const bool anyOn = std::any_of(cur.subtitles.begin(), cur.subtitles.end(), [](const SubtitleTrack& t) { return t.enabled; });
    Project* p = m_project;
    m_project->edit(T("Untertitel importieren"), [&](Timeline& tl) {
        SubtitleTrack t;
        t.name = name.simplified();
        t.style = Subtitles::defaultStyle(p->timelineFormat().size());
        t.enabled = !anyOn || stack >= 0;
        if (stack > 0) t.style.posY += stack * (t.style.size * 1.3 + 2 * t.style.boxPad + 8); // one line higher each
        placeAll(t, cues, p);
        tl.subtitles << t;
    });
    return index;
}

int Editor::addCaptions(const QVector<SubtitleCue>& cues, const QString& name, const CaptionStyle& captions)
{
    if (cues.isEmpty()) return -1;
    const int index = m_project->timeline().subtitles.size();
    Project* p = m_project;
    m_project->edit(T("Wort-Untertitel"), [&](Timeline& tl) {
        SubtitleTrack t;
        t.name = name.simplified();
        t.style = Captions::defaultStyle(p->timelineFormat().size(), captions.mode);
        t.captions = captions;
        for (SubtitleTrack& other : tl.subtitles) other.enabled = false; // one visible track
        placeAll(t, cues, p);
        tl.subtitles << t;
    });
    return index;
}

int Editor::addCaptionTracks(const QVector<SubtitleTrack>& tracks)
{
    if (std::all_of(tracks.begin(), tracks.end(), [](const SubtitleTrack& t) { return t.cues.isEmpty(); })) return -1;
    const int index = m_project->timeline().subtitles.size();
    Project* p = m_project;
    m_project->edit(T("Wort-Untertitel"), [&](Timeline& tl) {
        // Made together: one group (their SRT is one file); a number no track of the timeline has
        int group = 1;
        for (const SubtitleTrack& other : tl.subtitles) group = std::max(group, other.captionGroup + 1);
        for (SubtitleTrack& other : tl.subtitles) other.enabled = false; // the new ones are what is shown
        for (const SubtitleTrack& given : tracks) {
            if (given.cues.isEmpty()) continue;
            SubtitleTrack t = given;
            t.captionGroup = group;
            t.name = given.name.simplified();
            t.enabled = true;
            t.cues.clear();
            placeAll(t, given.cues, p);
            tl.subtitles << t;
        }
    });
    return index;
}

bool Editor::setSubtitleCues(int index, const QVector<SubtitleCue>& cues, const QString& text)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index) || cur.subtitles[index].locked || cues.isEmpty()) return false;
    Project* p = m_project;
    const QSet<int> gone = [&] {
        QSet<int> ids;
        for (const SubtitleCue& c : cur.subtitles[index].cues) ids << c.id;
        return ids;
    }();
    m_project->edit(text, [&](Timeline& tl) {
        SubtitleTrack& t = tl.subtitles[index];
        t.cues.clear();
        placeAll(t, cues, p);
    });
    if (m_selection) {
        QSet<int> keep = m_selection->ids();
        keep.subtract(gone);
        if (keep != m_selection->ids()) m_selection->set(keep);
    }
    return true;
}

void Editor::setSubtitleCaptions(int index, const CaptionStyle& captions, const QString& mergeKey)
{
    const Timeline& cur = m_project->timeline();
    if (!validTrack(cur, index) || cur.subtitles[index].captions == captions) return;
    m_project->edit(T("Wort-Untertitel"), [&](Timeline& tl) { tl.subtitles[index].captions = captions; }, mergeKey);
}
