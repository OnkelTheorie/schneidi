// SPDX-License-Identifier: AGPL-3.0-only
// Compound clips and nested timelines (DaVinci "New Compound Clip", "Decompose in Place",
// dragging a timeline from the Media Pool into another timeline)
#include "core/Editor.h"

#include "core/Automation.h"
#include "core/CompGraph.h"
#include "core/EditorDetail.h"
#include "core/EffectRegistry.h"
#include "core/I18n.h"
#include "core/Multicam.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Shapes.h"

#include <QSet>
#include <algorithm>

void EditorDetail::takeOuter(Clip& x, const Clip& outer, int sourceShift, bool atStart, bool atEnd, int outerShift,
                             double fps)
{
    if (outer.transform != ClipTransform{}) x.transform = outer.transform;
    for (const EffectInstance& e : outer.effects) {
        x.effects.removeIf([&](const EffectInstance& o) { return o.effectId == e.effectId; });
        x.effects << e;
    }
    x.volumeDb = outer.volumeDb <= kMinVolumeDb || x.volumeDb <= kMinVolumeDb
                     ? kMinVolumeDb
                     : std::clamp(outer.volumeDb + x.volumeDb, kMinVolumeDb, kMaxVolumeDb);
    if (outer.pan != 0) x.pan = outer.pan;
    if (outer.subframe != 0) x.subframe = outer.subframe;
    if (atStart && (outer.transIn > 0 || outer.fadeIn > 0)) {
        x.transIn = outer.transIn;
        x.transInAlone = outer.transInAlone;
        x.transInStyle = outer.transInStyle;
        x.fadeIn = outer.fadeIn;
    }
    if (atEnd && (outer.transOut > 0 || outer.fadeOut > 0)) {
        x.transOut = outer.transOut;
        x.transOutAlone = outer.transOutAlone;
        x.transOutStyle = outer.transOutStyle;
        x.fadeOut = outer.fadeOut;
    }
    for (auto it = outer.keys.begin(); it != outer.keys.end(); ++it) {
        KeyTrack k = it.value();
        for (Keyframe& f : k) f.frame += sourceShift;
        x.keys[it.key()] = k;
    }
    if (EffectRegistry::has(outer, Comp::kEffectId)) Comp::followHead(x, outerShift, fps); // now outer's graph
}

namespace {

Timeline* timelineOf(QVector<Sequence>& list, int id)
{
    for (Sequence& s : list)
        if (s.id == id) return &s.timeline;
    return nullptr;
}

bool hasClips(const QVector<Track>& tracks)
{
    return std::any_of(tracks.begin(), tracks.end(), [](const Track& t) { return !t.clips.isEmpty(); });
}

bool neutralBus(const Track& t)
{
    return !t.muted && t.volumeDb == 0 && t.pan == 0 && !t.hasSurroundPan()
           && t.eq == TrackEq{} && t.dynamics == TrackDynamics{} && t.volumeAuto.isEmpty() && t.panAuto.isEmpty();
}

// The graph of "comp from selection": inner video tracks first..last laid on each other bottom up by normal merges
// (exactly how a timeline lays its tracks), every track a "clip" node with its index
EffectInstance compOfTracks(const QVector<int>& tracks)
{
    EffectInstance e;
    e.effectId = Comp::kEffectId;
    CompGraph g;
    int prev = 0;
    double x = 0;
    for (int i = 0; i < tracks.size(); ++i, x += 220) {
        const int clip = g.nextId();
        g.nodes << CompNode{clip, QStringLiteral("clip"), QPointF(x, 120.0 * i)};
        e.params.insert(CompGraph::paramKey(clip, QStringLiteral("track")), tracks[i]);
        if (prev == 0) {
            prev = clip;
            continue;
        }
        const int merge = g.nextId();
        g.nodes << CompNode{merge, QStringLiteral("merge"), QPointF(x + 110, 120.0 * i - 60)};
        g.links << CompLink{prev, merge, QStringLiteral("bg")} << CompLink{clip, merge, QStringLiteral("fg")};
        prev = merge;
    }
    g.out = prev;
    Comp::setGraph(e, g);
    return e;
}

} // namespace

int Editor::createCompoundClip(const QString& name) { return createCompound(name, false); }

int Editor::compFrom(const QString& name)
{
    // Only with a video clip in the selection (a graph of sound alone means nothing)
    const QVector<int> ids = withFollowers(clipIdsOf(m_selection->ids()));
    const bool video = std::any_of(ids.begin(), ids.end(), [&](int id) {
        TrackRef ref;
        return TimelineOps::findClip(m_project->timeline(), id, &ref) && ref.kind == TrackKind::Video;
    });
    return video ? createCompound(name, true) : 0;
}

int Editor::createCompound(const QString& name, bool comp)
{
    Project* p = m_project;
    const Timeline& cur = p->timeline();
    const QVector<int> ids = withFollowers(clipIdsOf(m_selection->ids())); // a kill feed copy goes in with its clip
    if (ids.isEmpty()) return 0;

    // Span and lowest/highest track per kind
    int from = INT_MAX, to = 0;
    int lo[2] = {INT_MAX, INT_MAX}, hi[2] = {-1, -1}; // [0] = Video, [1] = Audio
    for (int id : ids) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(cur, id, &ref);
        if (!c) continue;
        from = std::min(from, c->start);
        to = std::max(to, c->end());
        const int k = ref.kind == TrackKind::Video ? 0 : 1;
        lo[k] = std::min(lo[k], ref.index);
        hi[k] = std::max(hi[k], ref.index);
    }
    if (from >= to) return 0;

    QString n = name.trimmed();
    if (n.isEmpty()) { // like DaVinci "Compound Clip 1" ... (first free number)
        QSet<QString> used;
        for (const Sequence& s : p->sequences()) used.insert(s.name);
        for (int i = 1;; ++i) {
            n = T("Verbundclip %1").arg(i);
            if (!used.contains(n)) break;
        }
    }
    const int seqId = p->newSequenceId();
    const int parentId = p->currentSequence();
    QSet<int> selectIds;
    p->editSequences(comp ? T("Compositing aus Auswahl") : T("Verbundclip erstellen"), [&](QVector<Sequence>& list, int&) {
        Timeline* tl = timelineOf(list, parentId);
        if (!tl) return;
        const Timeline before = *tl;
        TimelineOps::detachTransitions(*tl, ids); // a dissolve to a clip outside is detached
        Timeline inner;
        for (int k = 0; k < 2; ++k) {
            const TrackKind kind = k == 0 ? TrackKind::Video : TrackKind::Audio;
            QVector<Track>& dst = inner.tracks(kind);
            const QVector<Track>& src = tl->tracks(kind);
            const int first = hi[k] < 0 ? 0 : lo[k], last = hi[k] < 0 ? 0 : hi[k];
            for (int i = first; i <= last; ++i) {
                Track t;
                t.kind = kind;
                if (i < src.size()) { // take over the track's name/color/mixer, clips only the selected ones
                    t = src[i];
                    t.clips.clear();
                    t.locked = false;
                    if (kind == TrackKind::Video) t.solo = false;
                    else if (from > 0) Automation::rippleTrack(t, {{from, -from}});
                    for (const Clip& c : src[i].clips) {
                        if (!ids.contains(c.id)) continue;
                        Clip x = c;
                        x.start -= from;
                        t.clips << x;
                    }
                    // A soloed track left empty inside would mute every other inner track for good
                    if (t.clips.isEmpty()) t.solo = false;
                }
                dst << t;
            }
            // at least two tracks per kind, like a new timeline
            while (dst.size() < 2) {
                Track t;
                t.kind = kind;
                dst << t;
            }
        }
        for (int id : ids) TimelineOps::removeClip(*tl, id);

        Clip c;
        c.kind = ClipKind::Compound;
        c.sequenceId = seqId;
        c.start = from;
        c.in = 0;
        c.out = to - from - 1;
        c.linkId = hi[0] >= 0 && hi[1] >= 0 ? p->newLinkId() : 0;
        auto newId = [p] { return p->newClipId(); };
        for (int k = 0; k < 2; ++k) {
            if (hi[k] < 0) continue;
            const TrackKind kind = k == 0 ? TrackKind::Video : TrackKind::Audio;
            const bool audio = kind == TrackKind::Audio;
            const bool solo = audio && std::any_of(inner.audio.cbegin(), inner.audio.cend(), [](const Track& t) {
                return t.solo && !t.clips.isEmpty();
            });
            // Lowest track from the selection on where the whole span is free and the track is not locked
            // (never overwrite other clips); otherwise a new track on top
            int target = lo[k];
            for (;; ++target) {
                if (target >= tl->tracks(kind).size()) {
                    TimelineOps::ensureTracks(*tl, kind, target + 1);
                    if (audio) tl->audio[target].solo = solo;
                    break;
                }
                const Track& t = tl->tracks(kind)[target];
                // A single track can keep mixing in its original place. If the
                // tracks mix inside the compound, route their sum through unity.
                const bool original = target == lo[k] && target == hi[k];
                if (audio && !original && (!neutralBus(t) || t.solo != solo)) continue;
                if (!t.locked && std::none_of(t.clips.begin(), t.clips.end(),
                                              [&](const Clip& x) { return x.start < to && x.end() > from; }))
                    break;
            }
            if (audio && target == lo[k] && target == hi[k]) {
                Track& source = inner.audio[0];
                Track plain;
                plain.kind = kind;
                plain.name = source.name;
                plain.color = source.color;
                plain.uid = source.uid;
                plain.clips = std::move(source.clips);
                source = std::move(plain);
            }
            Clip x = c;
            x.id = newId();
            if (comp && kind == TrackKind::Video) {
                QVector<int> tracks; // inner video tracks with clips, bottom up
                for (int i = 0; i < inner.video.size(); ++i)
                    if (!inner.video[i].clips.isEmpty()) tracks << i;
                x.effects << compOfTracks(tracks);
            }
            TimelineOps::placeClip(tl->tracks(kind)[target], x, newId, tl->frameRate);
            selectIds.insert(x.id);
        }
        // Neighbor of a removed clip (outside as well as inside): "standalone" no longer applies
        TimelineOps::keepFadesApart(before, *tl);
        TimelineOps::keepFadesApart(inner, inner);
        Sequence made{seqId, n, true, 0, inner};
        // Inside a timeline of its own resolution: the clips' pixel values refer to that one
        if (const Sequence* parent = p->sequence(p->currentSequence()); parent && parent->hasOwnSize())
            made.width = parent->width, made.height = parent->height;
        list << made;
    });
    if (!p->sequence(seqId)) return 0;
    m_selection->set(selectIds);
    return seqId;
}

bool Editor::decomposeCompoundClips(const QVector<int>& ids)
{
    Project* p = m_project;
    const Timeline& cur = p->timeline();
    QVector<int> compounds;
    for (int id : withLinked(ids))
        if (const Clip* c = TimelineOps::findClip(cur, id); c && c->isCompound() && p->sequence(c->sequenceId))
            compounds << id;
    if (compounds.isEmpty()) return false;

    QSet<int> selectIds;
    p->edit(T("Verbundclip auflösen"), [&](Timeline& tl) {
        auto newId = [p] { return p->newClipId(); };
        // Links inside are kept but get their own ids (per compound group)
        QHash<QPair<int, int>, int> links; // (group, old linkId) -> new
        QHash<QPair<int, int>, int> clipGroups; // (group, old groupId) -> new: clip groups inside stay groups here
        int nextGroup = TimelineOps::newGroupId(tl);
        // Groups: video and audio part of a compound clip; if one part is missing, the other brings both kinds along
        QSet<int> done;
        for (int id : compounds) {
            if (done.contains(id)) continue;
            QVector<int> group;
            for (int g : TimelineOps::linkedGroup(tl, id))
                if (compounds.contains(g)) group << g;
            if (group.isEmpty()) group << id;
            bool haveKind[2] = {false, false};
            QVector<QPair<Clip, TrackRef>> parts;
            for (int g : group) {
                TrackRef ref;
                if (const Clip* c = TimelineOps::findClip(tl, g, &ref)) {
                    parts.append({*c, ref});
                    haveKind[ref.kind == TrackKind::Video ? 0 : 1] = true;
                }
                done.insert(g);
            }
            // A partner of the same sequence that is not dissolved (linked selection off) stays in place and
            // brings its kind along itself -> no duplicate
            const Clip* first = TimelineOps::findClip(tl, group.first());
            for (int g : TimelineOps::linkedGroup(tl, group.first())) {
                TrackRef ref;
                const Clip* c = TimelineOps::findClip(tl, g, &ref);
                if (c && first && c->isCompound() && c->sequenceId == first->sequenceId)
                    haveKind[ref.kind == TrackKind::Video ? 0 : 1] = true;
            }
            for (const auto& part : parts) {
                const Clip& cc = part.first;
                const Timeline* inner = nullptr;
                Timeline scaled; // content of another resolution: its pixel values converted to this timeline's
                if (const Sequence* s = p->sequence(cc.sequenceId)) {
                    inner = &s->timeline;
                    const QSize from = p->sequenceFormat(s->id).size(), to = p->timelineFormat().size();
                    if (from != to) {
                        scaled = s->timeline;
                        scaleTimeline(scaled, from, to);
                        inner = &scaled;
                    }
                }
                if (!inner) continue;
                TimelineOps::removeClip(tl, cc.id);
                QVector<TrackKind> kinds{part.second.kind};
                const TrackKind other = part.second.kind == TrackKind::Video ? TrackKind::Audio : TrackKind::Video;
                if (!haveKind[other == TrackKind::Video ? 0 : 1]) kinds << other;
                const int offset = cc.start - cc.in;
                QHash<int, int> idMap; // inner id -> new id (a shape following a clip of the content follows it here)
                for (TrackKind kind : kinds) {
                    const QVector<Track>& src = inner->tracks(kind);
                    const int base = kind == part.second.kind ? part.second.index : 0;
                    int nextTrack = base; // inner tracks keep their order
                    for (int j = 0; j < src.size(); ++j) {
                        if (std::none_of(src[j].clips.begin(), src[j].clips.end(),
                                         [&](const Clip& n) { return n.end() > cc.in && n.start <= cc.out; }))
                            continue;
                        // As when creating: lowest track from nextTrack on that is free in the range and not locked
                        // (never overwrite clips on the tracks above, e.g. titles); otherwise a new track
                        int target = nextTrack;
                        for (;; ++target) {
                            if (target >= tl.tracks(kind).size()) break;
                            const Track& t = tl.tracks(kind)[target];
                            if (!t.locked && std::none_of(t.clips.begin(), t.clips.end(), [&](const Clip& x) {
                                    return x.start < cc.end() && x.end() > cc.start;
                                }))
                                break;
                        }
                        nextTrack = target + 1;
                        for (const Clip& n : src[j].clips) {
                            if (n.end() <= cc.in || n.start > cc.out) continue;
                            Clip x = n;
                            const bool atStart = x.start <= cc.in, atEnd = x.end() >= cc.out + 1;
                            if (x.start < cc.in) { // cut off at the front: pull the start along
                                const int d = cc.in - x.start;
                                x.start += d;
                                x.in += d;
                                Comp::followHead(x, d, tl.frameRate);
                                x.transIn = 0;
                                x.transInAlone = false;
                                x.fadeIn = 0;
                            }
                            if (x.end() > cc.out + 1) {
                                x.out -= x.end() - (cc.out + 1);
                                x.transOut = 0;
                                x.transOutAlone = false;
                                x.fadeOut = 0;
                            }
                            // What was set on the compound clip (grade, zoom, volume, fades at its edges ...) goes
                            // onto its content of the same kind
                            if (kind == part.second.kind)
                                EditorDetail::takeOuter(x, cc, x.in - x.start, atStart, atEnd, x.start - cc.in,
                                                        tl.frameRate);
                            x.start += offset;
                            x.id = newId();
                            idMap.insert(n.id, x.id);
                            if (x.linkId) {
                                const QPair<int, int> key{group.first(), n.linkId};
                                if (!links.contains(key)) links.insert(key, p->newLinkId());
                                x.linkId = links.value(key);
                            }
                            if (x.groupId) {
                                const QPair<int, int> key{group.first(), n.groupId};
                                if (!clipGroups.contains(key)) clipGroups.insert(key, nextGroup++);
                                x.groupId = clipGroups.value(key);
                            }
                            if (!cc.enabled) x.enabled = false;
                            TimelineOps::ensureTracks(tl, kind, target + 1);
                            TimelineOps::placeClip(tl.tracks(kind)[target], x, newId, tl.frameRate);
                            selectIds.insert(x.id);
                        }
                    }
                }
                Shapes::remapFollow(tl, idMap);
            }
        }
    });
    m_selection->set(selectIds);
    return true;
}

int Editor::selectedCompoundSequence() const
{
    for (int id : m_selection->ids())
        if (const Clip* c = TimelineOps::findClip(m_project->timeline(), id); c && c->isCompound())
            return c->sequenceId;
    return 0;
}

bool Editor::addSequenceAt(int sequenceId, int frame, int track)
{
    Project* p = m_project;
    const Sequence* s = p->sequence(sequenceId);
    if (!s || !p->canNest(sequenceId, p->currentSequence())) return false;
    const int len = TimelineOps::endFrame(s->timeline);
    if (len <= 0) return false;
    const int idx = std::max(0, track);
    const bool video = hasClips(s->timeline.video) && !isTrackLocked({TrackKind::Video, idx});
    const bool audio = hasClips(s->timeline.audio) && !isTrackLocked({TrackKind::Audio, idx});
    if (!video && !audio) return false;
    QSet<int> selectIds;
    p->edit(T("Einfügen: %1").arg(s->name), [&](Timeline& tl) {
        auto newId = [p] { return p->newClipId(); };
        Clip c;
        c.kind = s->multicam ? ClipKind::Multicam : ClipKind::Compound;
        c.sequenceId = sequenceId;
        c.start = std::max(0, frame);
        c.in = 0;
        c.out = len - 1;
        c.linkId = video && audio ? p->newLinkId() : 0;
        if (s->multicam) // first angle with a picture, for picture and sound
            for (int i = 0; i < s->angles.size(); ++i)
                if (Multicam::angleHas(*s, i, TrackKind::Video)) {
                    c.angle = i;
                    break;
                }
        for (TrackKind kind : {TrackKind::Video, TrackKind::Audio}) {
            if (kind == TrackKind::Video ? !video : !audio) continue;
            TimelineOps::ensureTracks(tl, kind, idx + 1);
            Clip x = c;
            x.id = newId();
            TimelineOps::placeClip(tl.tracks(kind)[idx], x, newId, tl.frameRate);
            selectIds.insert(x.id);
        }
    });
    m_selection->set(selectIds);
    return true;
}
