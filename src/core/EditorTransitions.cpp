// SPDX-License-Identifier: AGPL-3.0-only
// Editor: transitions.
#include "core/Editor.h"
#include "core/EditorDetail.h"
#include "core/EditDefaults.h"

#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/Presets.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Retime.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/TimelineOps.h"

#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <algorithm>

using EditorDetail::fitTransitions;

void EditorDetail::fitTransitions(Timeline& tl, const QSet<int>& clipIds, const TimelineOps::SourceLength& len)
{
    // Read-only first, written only where a value changes (undo snapshots share the untouched tracks)
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (qsizetype i = 0; i < std::as_const(tl).tracks(k).size(); ++i) {
            const Track& t = std::as_const(tl).tracks(k)[i];
            if (std::none_of(t.clips.cbegin(), t.clips.cend(), [&](const Clip& c) { return clipIds.contains(c.id); }))
                continue;
            QHash<int, int> in, out;
            for (const auto& s : TimelineOps::transitions(t, len)) {
                if (s.leftId) out[s.leftId] = s.length();
                if (s.rightId) in[s.rightId] = s.length();
            }
            QVector<qsizetype> changed;
            for (qsizetype j = 0; j < t.clips.size(); ++j) {
                const Clip& c = t.clips[j];
                if (clipIds.contains(c.id) && (c.transIn != in.value(c.id) || c.transOut != out.value(c.id))) changed << j;
            }
            for (qsizetype j : std::as_const(changed)) { // (writing may detach: `t` is not used from here on)
                Clip& c = tl.tracks(k)[i].clips[j];
                c.transIn = in.value(c.id);
                c.transOut = out.value(c.id);
            }
        }
}

namespace {

bool sameTransitions(const Timeline& a, const Timeline& b)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < a.tracks(k).size(); ++i)
            for (int j = 0; j < a.tracks(k)[i].clips.size(); ++j) {
                const Clip& x = a.tracks(k)[i].clips[j];
                const Clip& y = b.tracks(k)[i].clips[j];
                if (x.transIn != y.transIn || x.transOut != y.transOut || x.transInStyle != y.transInStyle
                    || x.transOutStyle != y.transOutStyle || x.transInAlone != y.transInAlone
                    || x.transOutAlone != y.transOutAlone)
                    return false;
            }
    return true;
}

// Centred on the cut a dissolve needs material on both sides; a clip that starts at the start of its recording (or
// ends at its end) has none on that side and the dissolve shrank to a frame. Then the alignment that gives the
// longest dissolve is taken (starting or ending at the cut), with `length` if it fits; an alignment the user chose
// stays. `tl` is fitted already, `wanted` the same before fitting.
void alignToMaterial(Timeline& tl, const Timeline& wanted, int leftId, int rightId, int length, const QSet<int>& touched,
                     const TimelineOps::SourceLength& sourceLength)
{
    TrackRef ref;
    const Clip* wl = TimelineOps::findClip(wanted, leftId, &ref);
    const Clip* wr = TimelineOps::findClip(wanted, rightId);
    if (!wl || !wr || wl->transOutStyle.align != TransitionAlign::Center) return;
    auto spanLength = [&](const Timeline& t) {
        for (const auto& s : TimelineOps::transitions(t.track(ref), sourceLength))
            if (s.leftId == leftId && s.rightId == rightId) return s.length();
        return 0;
    };
    int best = spanLength(tl);
    for (TransitionAlign align : {TransitionAlign::Start, TransitionAlign::End}) {
        if (best >= length) continue;
        Timeline t = tl;
        Clip* l = TimelineOps::findClip(t, leftId);
        Clip* r = TimelineOps::findClip(t, rightId);
        l->transOut = wl->transOut;
        r->transIn = wr->transIn;
        l->transOutStyle.align = r->transInStyle.align = align;
        fitTransitions(t, touched, sourceLength);
        if (const int n = spanLength(t); n > best) {
            best = n;
            tl = t;
        }
    }
}

} // namespace

QVector<QPair<int, int>> Editor::addTransitions(int frame, std::optional<TransitionStyle> style,
                                                std::optional<TrackKind> onlyKind, bool trimClips, int length,
                                                std::optional<TransitionAlign> align)
{
    const Timeline& cur = m_project->timeline();
    // Selected transition: only swap the style (alignment stays)
    if (const TransitionKey t = m_selection->transition(); style && !t.isNull()) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(cur, t.leftId ? t.leftId : t.rightId, &ref);
        if (c && (!onlyKind || ref.kind == *onlyKind)) {
            TransitionStyle s = t.leftId ? c->transOutStyle : c->transInStyle;
            s.choose(style->type);
            s.audio = style->audio;
            setTransitionStyle(t.leftId, t.rightId, s);
        }
        return {};
    }
    QVector<QPair<int, int>> lacking;
    const auto tl = withTransitions(frame, style, onlyKind, trimClips, &lacking, length, align);
    if (tl && !sameTransitions(cur, *tl))
        m_project->edit(T("Übergang hinzufügen"), [&](Timeline& t) { t = *tl; });
    return lacking;
}

QVector<QPair<int, int>> Editor::transitionsLackingHandles(int frame, std::optional<TransitionStyle> style,
                                                           std::optional<TrackKind> onlyKind) const
{
    if (style && !m_selection->transition().isNull()) return {}; // only swaps the style
    QVector<QPair<int, int>> lacking;
    withTransitions(frame, style, onlyKind, false, &lacking);
    return lacking;
}

std::optional<Timeline> Editor::withTransitions(int frame, std::optional<TransitionStyle> style,
                                                std::optional<TrackKind> onlyKind, bool trimClips,
                                                QVector<QPair<int, int>>* lacking, int wantedLength,
                                                std::optional<TransitionAlign> align) const
{
    const Timeline& cur = m_project->timeline();
    struct EdgeRef { int clipId; bool atEnd; };
    QVector<EdgeRef> edges;
    auto kindOk = [&](int clipId) {
        TrackRef ref;
        return !onlyKind || (TimelineOps::findClip(cur, clipId, &ref) && ref.kind == *onlyKind);
    };
    auto isLocked = [&](int clipId) { return TimelineOps::isLocked(cur, clipId); };
    if (!m_selection->isEmpty()) {
        for (int id : withFollowers(m_selection->ids().values().toVector()))
            if (kindOk(id)) edges << EdgeRef{id, false} << EdgeRef{id, true};
    } else {
        // Cut nearest to the playhead; all tracks with an edge exactly there
        const QVector<TrackKind> kinds = onlyKind ? QVector<TrackKind>{*onlyKind}
                                                  : QVector<TrackKind>{TrackKind::Video, TrackKind::Audio};
        int best = -1;
        for (TrackKind k : kinds)
            for (const auto& t : cur.tracks(k))
                for (const auto& c : t.clips)
                    for (int f : {c.start, c.end()})
                        if (!t.locked && (best < 0 || std::abs(f - frame) < std::abs(best - frame))) best = f;
        if (best < 0) return std::nullopt;
        for (TrackKind k : kinds)
            for (const auto& t : cur.tracks(k))
                for (const auto& c : t.clips) {
                    if (isLocked(c.id)) continue;
                    if (c.start == best) edges << EdgeRef{c.id, false};
                    if (c.end() == best) edges << EdgeRef{c.id, true};
                }
    }
    if (edges.isEmpty()) return std::nullopt;

    // Start from a copy and bring it to the fitting length
    Timeline tl = cur;
    // The wanted length, else 1 s or the user's (hits: their own)
    const auto lengthOf = [&](TransitionType type) {
        return wantedLength > 0 ? wantedLength : EditDefaults::transitionFrames(m_project->fps(), type);
    };
    QSet<int> touched;
    QVector<QPair<int, int>> cuts; // dissolves (clip ending | clip starting at the cut)
    for (const EdgeRef& e : edges) {
        TrackRef ref;
        Clip* c = TimelineOps::findClip(tl, e.clipId, &ref);
        if (!c) continue;
        auto& clips = tl.track(ref).clips;
        const int idx = int(c - clips.data());
        touched.insert(c->id);
        // New transitions start as Cross Dissolve (or with the chosen style), existing ones keep their style
        auto set = [&](int& len, TransitionStyle& s) {
            if (len <= 0) s = {};
            if (align) s.align = *align;
            if (style) {
                if (ref.kind == TrackKind::Video || !style->isHit()) s.choose(style->type); // (sound has no hits)
                s.audio = style->audio;
            }
            len = lengthOf(style ? style->type : s.type);
        };
        if (e.atEnd) {
            set(c->transOut, c->transOutStyle);
            if (idx + 1 < clips.size() && clips[idx + 1].start == c->end()) {
                set(clips[idx + 1].transIn, clips[idx + 1].transInStyle);
                c->transOutAlone = clips[idx + 1].transInAlone = false; // wanted at the cut: dissolve
                touched.insert(clips[idx + 1].id);
                if (!cuts.contains(qMakePair(c->id, clips[idx + 1].id))) cuts << qMakePair(c->id, clips[idx + 1].id);
            }
        } else {
            set(c->transIn, c->transInStyle);
            if (idx > 0 && clips[idx - 1].end() == c->start) {
                set(clips[idx - 1].transOut, clips[idx - 1].transOutStyle);
                c->transInAlone = clips[idx - 1].transOutAlone = false;
                touched.insert(clips[idx - 1].id);
                if (!cuts.contains(qMakePair(clips[idx - 1].id, c->id))) cuts << qMakePair(clips[idx - 1].id, c->id);
            }
        }
    }
    const Timeline wanted = tl; // before fitting (fitting sets the lengths of cuts without material to 0)
    fitTransitions(tl, touched, sourceLength());
    const auto wantedAt = [&](int leftId) {
        const Clip* c = TimelineOps::findClip(wanted, leftId);
        return c ? c->transOut : 0;
    };
    for (const auto& [l, r] : cuts) alignToMaterial(tl, wanted, l, r, wantedAt(l), touched, sourceLength());
    auto missing = [&] {
        QVector<QPair<int, int>> out;
        for (const auto& [l, r] : cuts) {
            TrackRef ref;
            if (!TimelineOps::findClip(tl, l, &ref)) continue;
            // A hit is a matter of the picture: a sound cut without material just stays a cut
            if (style && style->isHit() && ref.kind == TrackKind::Audio) continue;
            const auto spans = TimelineOps::transitions(tl.track(ref), sourceLength());
            if (std::none_of(spans.begin(), spans.end(), [&](const auto& s) { return s.leftId == l && s.rightId == r; }))
                out << qMakePair(l, r);
        }
        return out;
    };
    QVector<QPair<int, int>> miss = missing();
    if (trimClips && !miss.isEmpty()) {
        tl = wanted;
        for (const auto& [l, r] : miss)
            if (const Clip* c = TimelineOps::findClip(tl, l)) trimForTransition(tl, l, r, c->transOutStyle.align, wantedAt(l));
        fitTransitions(tl, touched, sourceLength());
        miss = missing();
    }
    // No material for the wanted one: a transition that was there stays
    for (const auto& [l, r] : miss) {
        const Clip* oldLeft = TimelineOps::findClip(cur, l);
        const Clip* oldRight = TimelineOps::findClip(cur, r);
        if (!oldLeft || !oldRight || oldLeft->transOut <= 0 || oldRight->transIn <= 0) continue;
        Clip* left = TimelineOps::findClip(tl, l);
        Clip* right = TimelineOps::findClip(tl, r);
        left->transOut = oldLeft->transOut;
        left->transOutStyle = oldLeft->transOutStyle;
        left->transOutAlone = oldLeft->transOutAlone;
        right->transIn = oldRight->transIn;
        right->transInStyle = oldRight->transInStyle;
        right->transInAlone = oldRight->transInAlone;
    }
    if (lacking) *lacking = miss;
    return tl;
}

bool Editor::trimForTransition(Timeline& tl, int leftId, int rightId, TransitionAlign align, int length) const
{
    using namespace TimelineOps;
    TrackRef ref;
    const Clip* l = findClip(tl, leftId, &ref);
    const Clip* r = findClip(tl, rightId);
    if (!l || !r || l->end() != r->start || tl.track(ref).locked) return false;
    const SourceLength len = sourceLength();
    const int srcLen = len ? len(*l) : 0;
    const int handleOut = srcLen > 0 ? srcLen - 1 - l->out : INT_MAX / 2;
    const int handleIn = (len ? len(*r) : 0) > 0 ? r->in : INT_MAX / 2; // still: any
    // Shorter if the clips are too short for the full length
    for (; length > 0; --length) {
        const int before = align == TransitionAlign::Start ? 0 : align == TransitionAlign::End ? length : length / 2;
        const int after = length - before;
        const int dl = std::max(0, after - handleOut), dr = std::max(0, before - handleIn);
        if (l->length() - dl < std::max(1, before) || r->length() - dr < std::max(1, after)) continue;
        Timeline t = tl;
        QSet<int> trimmed; // the clips trimmed (and their partners): their own links may change, nobody else's
        // The trim makes room for the transition, no content is cut: markers on the trimmed piece go to the cut
        if (dl > 0) {
            const TrimEdit e = trimEdit(TrimKind::Ripple, leftId, Edge::End);
            if (TimelineOps::clampTrimEdit(t, e, -dl, len) != -dl) return false;
            TimelineOps::applyTrimEdit(t, e, -dl, len, TimelineOps::MarkerCut::MoveToCut);
            trimmed.unite(QSet<int>(e.ids.begin(), e.ids.end()));
        }
        if (dr > 0) {
            const TrimEdit e = trimEdit(TrimKind::Ripple, rightId, Edge::Start);
            if (TimelineOps::clampTrimEdit(t, e, dr, len) != dr) return false;
            TimelineOps::applyTrimEdit(t, e, dr, len, TimelineOps::MarkerCut::MoveToCut);
            trimmed.unite(QSet<int>(e.ids.begin(), e.ids.end()));
        }
        // Like a ripple trim by hand (allowedTrimEdit): a ripple that takes a linked picture and sound of another
        // clip apart is refused (a V2/A2 pair moved by different amounts, review 18.11.)
        if (!linksRefusal(tl, t, trimmed, nullptr).isEmpty()) return false;
        tl = t;
        return true;
    }
    return false;
}

std::optional<Timeline> Editor::withTransitionAt(int leftId, int rightId, const TransitionStyle& style, bool trimClips,
                                                 TrackRef* where) const
{
    Timeline tl = m_project->timeline();
    TrackRef lRef, rRef;
    Clip* l = leftId ? TimelineOps::findClip(tl, leftId, &lRef) : nullptr;
    Clip* r = rightId ? TimelineOps::findClip(tl, rightId, &rRef) : nullptr;
    if ((leftId && !l) || (rightId && !r) || (!l && !r)) return std::nullopt;
    if ((l && tl.track(lRef).locked) || (r && tl.track(rRef).locked)) return std::nullopt; // locked track
    if (l && r && (!(lRef == rRef) || l->end() != r->start)) return std::nullopt; // no common cut
    if (style.isHit() && (l ? lRef : rRef).kind == TrackKind::Audio) return std::nullopt; // sound has no hits
    const int length = EditDefaults::transitionFrames(m_project->fps(), style.type); // 1 s by default (or the user's choice)
    if (l) l->transOut = length, l->transOutStyle = style;
    if (r) r->transIn = length, r->transInStyle = style;
    if (l && r) l->transOutAlone = r->transInAlone = false; // dragged onto the cut: dissolve
    if (where) *where = l ? lRef : rRef;
    QSet<int> touched{leftId, rightId};
    touched.remove(0);
    const Timeline wanted = tl; // before fitting (fitting sets the lengths of a cut without material to 0)
    fitTransitions(tl, touched, sourceLength());
    if (l && r) alignToMaterial(tl, wanted, leftId, rightId, length, touched, sourceLength());
    if (trimClips && l && r) {
        const auto spans = TimelineOps::transitions(tl.track(lRef), sourceLength());
        if (std::none_of(spans.begin(), spans.end(), [&](const auto& s) { return s.leftId == leftId && s.rightId == rightId; })) {
            Timeline trimmed = wanted;
            if (trimForTransition(trimmed, leftId, rightId, style.align, length)) {
                tl = trimmed;
                fitTransitions(tl, touched, sourceLength());
            }
        }
    }
    return tl;
}

bool Editor::addTransitionAt(int leftId, int rightId, const TransitionStyle& style, bool trimClips)
{
    TrackRef ref;
    const auto tl = withTransitionAt(leftId, rightId, style, trimClips, &ref);
    if (!tl) return false;
    const auto spans = TimelineOps::transitions(tl->track(ref), sourceLength());
    if (std::none_of(spans.begin(), spans.end(), [&](const auto& s) { return s.leftId == leftId && s.rightId == rightId; }))
        return false;
    if (!sameTransitions(m_project->timeline(), *tl))
        m_project->edit(T("Übergang hinzufügen"), [&](Timeline& t) { t = *tl; });
    return true;
}

std::optional<TimelineOps::TransitionSpan> Editor::previewTransitionAt(int leftId, int rightId,
                                                                       const TransitionStyle& style, bool trimClips) const
{
    TrackRef ref;
    const auto tl = withTransitionAt(leftId, rightId, style, trimClips, &ref);
    if (!tl) return std::nullopt;
    for (const auto& s : TimelineOps::transitions(tl->track(ref), sourceLength()))
        if (s.leftId == leftId && s.rightId == rightId) return s;
    return std::nullopt; // does not fit (no handles)
}

void Editor::removeTransition(int leftId, int rightId)
{
    const Clip* l = TimelineOps::findClip(m_project->timeline(), leftId);
    const Clip* r = TimelineOps::findClip(m_project->timeline(), rightId);
    if (!(l && l->transOut) && !(r && r->transIn)) return;
    if (TimelineOps::isLocked(m_project->timeline(), leftId ? leftId : rightId)) return;
    m_project->edit(T("Übergang löschen"), [&](Timeline& tl) {
        if (Clip* l = TimelineOps::findClip(tl, leftId)) l->transOut = 0, l->transOutStyle = {};
        if (Clip* r = TimelineOps::findClip(tl, rightId)) r->transIn = 0, r->transInStyle = {};
    });
}

bool Editor::setTransitionStyle(int leftId, int rightId, const TransitionStyle& style, const QString& mergeKey)
{
    Timeline tl = m_project->timeline();
    TrackRef ref;
    Clip* l = TimelineOps::findClip(tl, leftId, &ref);
    Clip* r = TimelineOps::findClip(tl, rightId, l ? nullptr : &ref);
    if ((!l && !r) || TimelineOps::isLocked(tl, leftId ? leftId : rightId)) return false;
    const TransitionStyle old = l ? l->transOutStyle : r->transInStyle;
    const bool had = (!l || l->transOut > 0) && (!r || r->transIn > 0);
    TransitionStyle st = style;
    if (st.isHit() && ref.kind == TrackKind::Audio) st.type = old.type; // sound has no hits
    if (l) l->transOutStyle = st;
    if (r) r->transInStyle = st;
    // To a hit or away from one: the length made for the new kind (a second of flashes, a dissolve of 4 frames).
    // Between two hits only the default length changes, one set by hand stays
    const int length = EditDefaults::transitionFrames(m_project->fps(), st.type);
    const bool byHand = st.isHit() && old.isHit()
                        && (l ? l->transOut : r->transIn) != EditDefaults::transitionFrames(m_project->fps(), old.type);
    const bool otherLength = had && st.type != old.type && (st.isHit() || old.isHit()) && !byHand;
    if (otherLength) {
        if (l) l->transOut = length;
        if (r) r->transIn = length;
    }
    // Different alignment needs different handles -> shorten length if necessary
    const Timeline wanted = tl;
    fitTransitions(tl, {leftId, rightId}, sourceLength());
    if (otherLength && l && r) alignToMaterial(tl, wanted, leftId, rightId, length, {leftId, rightId}, sourceLength());
    const Clip* left = TimelineOps::findClip(std::as_const(tl), leftId);
    if (had && l && r && left && left->transOut <= 0) { // no material for it: the transition stays as it is
        tell(T("Die Clips haben am Schnitt kein Material übrig für den Übergang."), true);
        return false;
    }
    if (sameTransitions(m_project->timeline(), tl)) return true;
    m_project->edit(T("Übergang ändern"), [&](Timeline& t) { t = tl; }, mergeKey);
    return true;
}

void Editor::setTransitionLength(int leftId, int rightId, int length, const QString& mergeKey)
{
    Timeline tl = m_project->timeline();
    Clip* l = TimelineOps::findClip(tl, leftId);
    Clip* r = TimelineOps::findClip(tl, rightId);
    if ((!l && !r) || TimelineOps::isLocked(tl, leftId ? leftId : rightId)) return;
    length = std::max(1, length);
    if (l) l->transOut = length;
    if (r) r->transIn = length;
    fitTransitions(tl, {leftId, rightId}, sourceLength());
    if (sameTransitions(m_project->timeline(), tl)) return;
    m_project->edit(T("Übergangslänge"), [&](Timeline& t) { t = tl; }, mergeKey);
}

QVector<TimelineOps::TransitionSpan> Editor::transitions(TrackRef ref) const
{
    const Timeline& tl = m_project->timeline();
    if (ref.index < 0 || ref.index >= tl.tracks(ref.kind).size()) return {};
    return TimelineOps::transitions(tl.track(ref), sourceLength());
}
