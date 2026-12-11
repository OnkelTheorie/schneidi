// SPDX-License-Identifier: AGPL-3.0-only
// Paste Attributes (Alt+V) like DaVinci "Paste Attributes", see Editor.h
#include "core/Editor.h"

#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QUndoStack>
#include <optional>

namespace {

constexpr const char* kGrade = "grade"; // effect of the Color page (EffectRegistry)

// The source's keyframes for clip c: they are stored as source frames (Clip::in + clip frame), so they move by the
// difference of the in points - a zoom at the start of the source clip is at the start of c too, not behind its end
KeyTrack keysFor(const Clip& c, const Clip& src, const KeyTrack& keys)
{
    KeyTrack out = keys;
    for (Keyframe& k : out) k.frame += c.in - src.in;
    return out;
}

void copyKeys(Clip& c, const Clip& src, std::initializer_list<AnimParam> params)
{
    for (AnimParam p : params) {
        if (src.keys.contains(p)) c.keys[p] = keysFor(c, src, src.keys[p]);
        else c.keys.remove(p);
    }
}

void copyKeyRange(Clip& c, const Clip& src, AnimParam first, AnimParam last)
{
    for (int p = int(first); p <= int(last); ++p) copyKeys(c, src, {AnimParam(p)});
}

// Dynamic parameter of the grade (its windows, core/GradeWindows)
bool isGradeParam(AnimParam p)
{
    QString effectId;
    return Keys::effectParamOf(p, &effectId, nullptr) && effectId == QLatin1String(kGrade);
}

std::optional<EffectInstance> gradeOf(const Clip& c, int* index = nullptr)
{
    for (int i = 0; i < c.effects.size(); ++i)
        if (c.effects[i].effectId == kGrade) {
            if (index) *index = i;
            return c.effects[i];
        }
    return std::nullopt;
}

// Take over the effects without the color grade; the clip's own grade stays (at the source's position or at the end)
void pasteEffects(Clip& c, const Clip& src)
{
    const auto own = gradeOf(c);
    QVector<EffectInstance> out;
    bool placed = false;
    for (const EffectInstance& e : src.effects) {
        if (e.effectId != kGrade) out << e;
        else if (own) {
            out << *own;
            placed = true;
        }
    }
    if (own && !placed) out << *own;
    c.effects = out;
    copyKeyRange(c, src, AnimParam::FxBrightness, AnimParam::FxBlur);
    // dynamic effect parameters (frei0r) follow their effects; those of the grade (windows) stay with the grade
    const auto other = [](AnimParam p) { return Keys::isEffectParam(p) && !isGradeParam(p); };
    c.keys.removeIf([&](const auto& it) { return other(it.key()); });
    for (auto it = src.keys.cbegin(); it != src.keys.cend(); ++it)
        if (other(it.key())) c.keys.insert(it.key(), keysFor(c, src, it.value()));
}

// Take over or remove the color grade (Color page) including LUT; other effects stay
void pasteColor(Clip& c, const Clip& src)
{
    int at = -1;
    gradeOf(c, &at);
    if (at >= 0) c.effects.removeAt(at);
    if (const auto g = gradeOf(src)) c.effects.insert(at >= 0 ? at : c.effects.size(), *g);
    copyKeyRange(c, src, AnimParam::GradeLiftY, AnimParam::GradeExposure);
    c.keys.removeIf([](const auto& it) { return isGradeParam(it.key()); }); // windows
    for (auto it = src.keys.cbegin(); it != src.keys.cend(); ++it)
        if (isGradeParam(it.key())) c.keys.insert(it.key(), keysFor(c, src, it.value()));
    c.curveKeys.clear();
    for (auto it = src.curveKeys.cbegin(); it != src.curveKeys.cend(); ++it) {
        CurveKeyTrack track = it.value();
        for (CurveKeyframe& k : track) k.frame += c.in - src.in;
        c.curveKeys.insert(it.key(), track);
    }
}

} // namespace

const Clip* Editor::clipboardSource(const QVector<ClipboardItem>& items, TrackKind kind)
{
    const Clip* best = nullptr; // earliest start
    for (const auto& it : items)
        if (it.ref.kind == kind && (!best || it.clip.start < best->start)) best = &it.clip;
    return best;
}

int Editor::pasteAttributesAvailable() const
{
    const Clip* v = clipboardSource(m_clipboard, TrackKind::Video);
    const Clip* a = clipboardSource(m_clipboard, TrackKind::Audio);
    int attrs = 0;
    if (v) attrs |= AttrVideoMask | AttrFades;
    if (a) attrs |= AttrAudioMask | AttrFades;
    if ((v && !v->isTitle()) || a) attrs |= AttrSpeed;
    return attrs;
}

QString Editor::pasteAttributesSource() const
{
    const Clip* c = clipboardSource(m_clipboard, TrackKind::Video);
    if (!c) c = clipboardSource(m_clipboard, TrackKind::Audio);
    return c ? m_project->clipName(*c) : QString();
}

void Editor::pasteAttributes(int attrs)
{
    attrs &= pasteAttributesAvailable();
    const QVector<int> ids = editable(clipIdsOf(m_selection->ids()));
    if (!attrs || ids.isEmpty()) return;
    // Copy of the sources: the clipboard stays, but pointers should not stay attached to it
    const QVector<ClipboardItem> clipboard = clipboardHere(); // in this timeline's pixels
    const Clip* vsrc = clipboardSource(clipboard, TrackKind::Video);
    const Clip* asrc = clipboardSource(clipboard, TrackKind::Audio);
    // Fades and speed apply to both track kinds; if a source of this kind is missing, the value comes from the other one
    const Clip* vAny = vsrc ? vsrc : asrc;
    const Clip* aAny = asrc ? asrc : vsrc;

    QSet<int> audioIds;
    QVector<int> videoTargets, audioTargets;
    for (int id : ids) {
        TrackRef ref;
        if (!TimelineOps::findClip(m_project->timeline(), id, &ref)) continue;
        if (ref.kind == TrackKind::Audio) {
            audioIds.insert(id);
            audioTargets << id;
        } else {
            videoTargets << id;
        }
    }

    // No macro up front: beginMacro deletes the redo steps at once, also for a paste that changes nothing (the
    // values equal the clips'); the steps it made become one afterwards
    m_project->closeMerge();
    const int before = m_project->undoStack()->index();
    modifyClips(ids, T("Attribute einfügen"), [&](Clip& c) {
        const bool audio = audioIds.contains(c.id);
        if (const Clip* s = audio ? nullptr : vsrc) {
            ClipTransform& t = c.transform;
            const ClipTransform& st = s->transform;
            if (attrs & (AttrZoom | AttrPosition | AttrRotation)) t.transformOn = st.transformOn;
            if (attrs & AttrZoom) { // with the fill around the fitted picture: both decide how it fills the frame
                t.zoomX = st.zoomX;
                t.zoomY = st.zoomY;
                copyKeys(c, *s, {AnimParam::ZoomX, AnimParam::ZoomY});
                if (!c.isTitle()) {
                    t.fill = st.fill;
                    t.fillBlur = st.fillBlur;
                    t.fillDim = st.fillDim;
                    copyKeys(c, *s, {AnimParam::FillBlur, AnimParam::FillDim});
                }
            }
            if (attrs & AttrPosition) {
                t.posX = st.posX;
                t.posY = st.posY;
                copyKeys(c, *s, {AnimParam::PosX, AnimParam::PosY});
            }
            if (attrs & AttrRotation) {
                t.rotation = st.rotation;
                t.tiltX = st.tiltX; // tilt in depth goes with the rotation
                t.tiltY = st.tiltY;
                t.fov = st.fov;
                copyKeys(c, *s, {AnimParam::Rotation, AnimParam::TiltX, AnimParam::TiltY, AnimParam::Fov});
            }
            if (attrs & AttrCrop) {
                t.cropLeft = st.cropLeft;
                t.cropRight = st.cropRight;
                t.cropTop = st.cropTop;
                t.cropBottom = st.cropBottom;
                t.cropOn = st.cropOn;
                copyKeys(c, *s, {AnimParam::CropLeft, AnimParam::CropRight, AnimParam::CropTop, AnimParam::CropBottom});
            }
            if (attrs & AttrComposite) {
                t.opacity = st.opacity;
                t.compositeOn = st.compositeOn;
                copyKeys(c, *s, {AnimParam::Opacity});
            }
            if (attrs & AttrEffects) pasteEffects(c, *s);
            if (attrs & AttrColor) pasteColor(c, *s);
        }
        if (const Clip* s = audio ? asrc : nullptr) {
            if (attrs & AttrVolume) {
                c.volumeDb = s->volumeDb;
                copyKeys(c, *s, {AnimParam::Volume});
            }
            if (attrs & AttrPan) {
                c.pan = s->pan;
                copyKeys(c, *s, {AnimParam::Pan});
            }
            if (attrs & AttrAudioEffects) pasteEffects(c, *s);
        }
        if (const Clip* s = audio ? aAny : vAny; s && (attrs & AttrFades)) {
            c.fadeIn = std::min(s->fadeIn, c.length());
            c.fadeOut = std::min(s->fadeOut, c.length());
        }
    });
    if (attrs & AttrSpeed) { // length follows the speed, later clips move up (like DaVinci)
        auto retime = [](const Clip& s) { return Retime{s.speed, s.reverse, s.freeze, s.keepPitch, s.interpolate}; };
        if (!videoTargets.isEmpty() && vAny) setClipSpeed(videoTargets, retime(*vAny), true);
        if (!audioTargets.isEmpty() && aAny) setClipSpeed(audioTargets, retime(*aAny), true);
    }
    const QUndoStack* undo = m_project->undoStack();
    if (undo->index() > before + 1 || (undo->index() == before + 1 && undo->undoText() != T("Attribute einfügen")))
        m_project->combineSteps(before, T("Attribute einfügen"));
}

bool Editor::copyGrade(int clipId)
{
    TrackRef ref;
    const Clip* c = TimelineOps::findClip(m_project->timeline(), clipId, &ref);
    if (!c || ref.kind != TrackKind::Video) return false;
    m_gradeClipboard = *c;
    return true;
}

void Editor::pasteGrade(const QVector<int>& ids)
{
    if (!m_gradeClipboard) return;
    const Clip src = *m_gradeClipboard;
    const Timeline& tl = m_project->timeline();
    QVector<int> targets;
    for (int id : editable(ids)) {
        TrackRef ref;
        if (id != src.id && TimelineOps::findClip(tl, id, &ref) && ref.kind == TrackKind::Video) targets << id;
    }
    if (!targets.isEmpty()) modifyGrade(targets, T("Farbkorrektur einfügen"), [&](Clip& c) { pasteColor(c, src); });
}

int Editor::addGradeStill(int clipId, const QImage& picture, const QString& label)
{
    TrackRef ref;
    const Clip* c = TimelineOps::findClip(m_project->timeline(), clipId, &ref);
    if (!c || ref.kind != TrackKind::Video || picture.isNull()) return 0;
    QVector<GradeStill> stills = m_project->stills();
    const int id = GradeStills::nextId(stills);
    const GradeStill made = GradeStills::make(id, label, picture, *c);
    if (made.image.isEmpty()) return 0;
    stills << made;
    while (stills.size() > GradeStills::kMaxCount) stills.removeFirst();
    m_project->setStills(stills, T("Standbild aufnehmen"));
    return id;
}

bool Editor::applyGradeStill(int stillId, const QVector<int>& ids)
{
    const QVector<GradeStill>& stills = m_project->stills();
    const auto it = std::find_if(stills.begin(), stills.end(), [&](const GradeStill& s) { return s.id == stillId; });
    if (it == stills.end()) return false;
    const Clip src = it->grade;
    const Timeline& tl = m_project->timeline();
    QVector<int> targets;
    for (int id : editable(ids)) {
        TrackRef ref;
        if (TimelineOps::findClip(tl, id, &ref) && ref.kind == TrackKind::Video) targets << id;
    }
    if (targets.isEmpty()) return false;
    modifyGrade(targets, T("Farbkorrektur vom Standbild"), [&](Clip& c) { pasteColor(c, src); });
    return true;
}

void Editor::removeGradeStill(int stillId)
{
    QVector<GradeStill> stills = m_project->stills();
    stills.removeIf([&](const GradeStill& s) { return s.id == stillId; });
    m_project->setStills(stills, T("Standbild löschen"));
}

bool Editor::applyGradeFromPrevious(int clipId, int back)
{
    const Timeline& tl = m_project->timeline();
    struct Item {
        int start, track;
        const Clip* clip;
    };
    QVector<Item> order;
    for (int t = 0; t < tl.video.size(); ++t)
        for (const Clip& c : tl.video[t].clips) order << Item{c.start, t, &c};
    // Timeline order like DaVinci's clip strip: by start, at the same start the lower track first
    std::sort(order.begin(), order.end(),
              [](const Item& a, const Item& b) { return a.start != b.start ? a.start < b.start : a.track < b.track; });
    const auto it = std::find_if(order.begin(), order.end(), [&](const Item& i) { return i.clip->id == clipId; });
    if (it == order.end() || it - order.begin() < back || back < 1) return false;
    if (editable({clipId}).isEmpty()) return false;
    const Clip src = *(it - back)->clip;
    modifyGrade({clipId}, T("Farbkorrektur vom vorigen Clip"), [&](Clip& c) { pasteColor(c, src); });
    return true;
}
