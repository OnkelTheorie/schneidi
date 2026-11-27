// SPDX-License-Identifier: AGPL-3.0-only
// Timeline: drag and drop from the media pool, file manager and effects library.
#include "ui/timeline/TimelineView.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/EffectFolders.h"
#include "core/I18n.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/MainTrack.h"
#include "core/Project.h"
#include "core/ScrollTitle.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/TemplateFill.h"
#include "core/TimelineOps.h"
#include "engine/MediaCache.h"
#include "ui/EffectsLibrary.h"
#include "ui/MediaPool.h"
#include "ui/SlotText.h"
#include "ui/Viewer.h"
#include "ui/comp/CompShared.h"

#include <QDragEnterEvent>
#include <QFileInfo>
#include <QLineEdit>
#include <QMimeData>
#include <QMouseEvent>
#include <QUrl>
#include <QContextMenuEvent>
#include <QHash>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QTimer>
#include <QWheelEvent>
#include <array>
#include <tuple>
#include <cmath>
#include "ui/timeline/TimelineViewDetail.h"

using namespace TimelineViewDetail;

// ---------- Drag & Drop (Media Pool or directly from the file manager) ----------

QStringList TimelineView::dropPaths(const QMimeData* mime) const
{
    if (mime->hasFormat(MediaPool::MimeType)) return {QString::fromUtf8(mime->data(MediaPool::MimeType))};
    QStringList paths;
    for (const QUrl& url : mime->urls())
        if (url.isLocalFile()) paths << url.toLocalFile();
    return paths;
}

bool TimelineView::dropRange(const QMimeData* mime, int* in, int* out)
{
    if (!mime->hasFormat(Viewer::RangeMimeType)) return false;
    const QStringList parts = QString::fromUtf8(mime->data(Viewer::RangeMimeType)).split(' ');
    if (parts.size() != 2) return false;
    *in = parts[0].toInt();
    *out = parts[1].toInt();
    return *out >= *in;
}

PlaceParts TimelineView::dropParts(const QMimeData* mime, Qt::KeyboardModifiers mods)
{
    const QByteArray handle = mime->data(Viewer::PartsMimeType);
    if (handle == "picture") return PlaceParts::Picture;
    if (handle == "sound") return PlaceParts::Sound;
    if (mods & Qt::ShiftModifier) return PlaceParts::Picture;
    if (mods & Qt::ControlModifier) return PlaceParts::Sound;
    return PlaceParts::Both;
}

int TimelineView::dropTrackAt(int y) const
{
    // V2 and A2 belong together -> index of the track under the mouse, whether video or audio
    const auto all = rows();
    for (const Row& r : all)
        if (y >= r.y && y < r.y + r.h) return r.ref.index;
    const Timeline& tl = m_editor->project()->timeline();
    if (!all.isEmpty() && y >= all.last().y + all.last().h) return tl.audio.size(); // below: new track
    return 0;
}

// Cut/clip edge for a transition under the mouse: nearest edge of the clip under the mouse
// (or up to 30 px beside it); left of the cut = End on Edit, right = Start on Edit, close = centered.
std::optional<TimelineView::TransitionDrop> TimelineView::transitionDropAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (!row || row->ref.kind != m_transDragKind || isLocked(*row)) return std::nullopt;
    const auto& clips = m_editor->project()->timeline().track(row->ref).clips;
    const double f = xToFrame(pos.x());
    std::optional<TransitionDrop> best;
    double bestDx = 0;
    for (int i = 0; i < clips.size(); ++i) {
        const Clip& c = clips[i];
        const bool over = f >= c.start && f < c.end();
        const int prev = i > 0 && clips[i - 1].end() == c.start ? clips[i - 1].id : 0;
        const int next = i + 1 < clips.size() && clips[i + 1].start == c.end() ? clips[i + 1].id : 0;
        for (const auto& [frame, left, right] : {std::tuple{c.start, prev, c.id}, std::tuple{c.end(), c.id, next}}) {
            const double dx = pos.x() - frameToX(frame);
            if (!over && std::abs(dx) > 30) continue;
            if (best && std::abs(dx) >= std::abs(bestDx)) continue;
            TransitionDrop d;
            d.ref = row->ref;
            d.leftId = left;
            d.rightId = right;
            bestDx = dx;
            best = d;
        }
    }
    if (!best) return std::nullopt;
    best->style = m_transDragStyle;
    if (best->leftId && best->rightId) {
        const double w = m_editor->project()->fps() * m_view.pxPerFrame; // default length 1 s
        const double zone = std::max(4.0, w / 6);
        best->style.align = std::abs(bestDx) <= zone ? TransitionAlign::Center
                            : bestDx < 0             ? TransitionAlign::End
                                                     : TransitionAlign::Start;
    }
    auto span = m_editor->previewTransitionAt(best->leftId, best->rightId, best->style);
    if (!span && best->leftId && best->rightId) { // no spare material: fits after trimming (asked on drop)
        span = m_editor->previewTransitionAt(best->leftId, best->rightId, best->style, true);
        best->trim = true;
    }
    if (!span) return std::nullopt;
    best->span = *span;
    return best;
}

bool TimelineView::confirmTrimForTransition(QWidget* parent)
{
    QMessageBox box(QMessageBox::Question, T("Zu wenig Material"),
                    T("Die Clips haben am Schnitt kein Material übrig für den Übergang.\n"
                      "Clips kürzen, damit er passt? (Die Timeline wird dadurch kürzer.)"),
                    QMessageBox::NoButton, parent);
    QPushButton* trim = box.addButton(T("Clips kürzen"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(trim);
    box.exec();
    return box.clickedButton() == trim;
}

int TimelineView::fxDropClipAt(const QPoint& pos) const
{
    const auto row = rowAt(pos.y());
    // Video filters on video clips, Audio FX on audio clips
    return row && row->ref.kind == Editor::effectKind(m_fxDragging) && !m_editor->isTrackLocked(row->ref) ? clipAt(pos)
                                                                                                          : 0;
}

void TimelineView::dragEnterEvent(QDragEnterEvent* e)
{
    if (e->mimeData()->hasFormat(EffectsLibrary::SoundMimeType)) {
        m_soundDragging = e->mimeData()->data(EffectsLibrary::SoundMimeType);
        m_soundDropFrame = -1;
        e->acceptProposedAction();
        return;
    }
    if (e->mimeData()->hasFormat(EffectsLibrary::EffectMimeType)) {
        m_fxDragging = QString::fromUtf8(e->mimeData()->data(EffectsLibrary::EffectMimeType));
        m_fxDropClip = 0;
        e->acceptProposedAction();
        return;
    }
    if (e->mimeData()->hasFormat(EffectsLibrary::MimeType)) {
        m_transDragging = EffectsLibrary::parseTransition(e->mimeData()->data(EffectsLibrary::MimeType),
                                                          &m_transDragKind, &m_transDragStyle);
        if (m_transDragging) e->acceptProposedAction();
        return;
    }
    const QStringList paths = dropPaths(e->mimeData());
    if (paths.isEmpty()) return;
    m_dropItems.clear();
    m_dropFile.clear();
    m_slotDropClip = 0;
    for (const QString& path : paths) {
        if (MediaPool::isTitleItem(path)) { // Title from the Media Pool/Effects Library: 5 s, video only
            int length = 5 * m_editor->project()->fps();
            // A progress bar spans the whole timeline (Editor::addTitle)
            if (path == MediaPool::ProgressItem)
                if (const int end = TimelineOps::endFrame(m_editor->project()->timeline()); end > 0) length = end;
            if (path == MediaPool::CreditsItem) length = ScrollTitle::kCreditsSeconds * m_editor->project()->fps();
            m_dropItems << DropItem{length, true, 0};
            continue;
        }
        if (const int seq = MediaPool::sequenceOfItem(path)) { // Timeline/compound clip from the Media Pool
            const Project* project = m_editor->project();
            const Sequence* s = project->sequence(seq);
            if (!s || !project->canNest(seq, project->currentSequence())) continue; // never into itself
            auto has = [](const QVector<Track>& tracks) {
                return std::any_of(tracks.begin(), tracks.end(), [](const Track& t) { return !t.clips.isEmpty(); });
            };
            const int len = TimelineOps::endFrame(s->timeline);
            if (len > 0) m_dropItems << DropItem{len, has(s->timeline.video), has(s->timeline.audio) ? 1 : 0};
            continue;
        }
        MediaInfo info;
        if (const MediaInfo* known = m_editor->project()->mediaInfo(path)) info = *known;
        else if (m_probe) info = m_probe(path);
        int in = 0, out = 0;
        if (dropRange(e->mimeData(), &in, &out)) info.length = out - in + 1; // Source In/Out from the Viewer
        if (info.length > 0 && (info.hasVideo || info.hasAudio)) {
            m_dropItems << DropItem{info.length, info.hasVideo,
                                    int(m_editor->streamPresets().placements(info).size()), info};
            if (paths.size() == 1) m_dropFile = path;
        }
    }
    if (m_dropItems.isEmpty()) return;
    // Always a copy: Shift/Ctrl pick the parts here, not a move (a move would take the item out of the Media Pool list)
    e->setDropAction(Qt::CopyAction);
    e->accept();
}

void TimelineView::dragMoveEvent(QDragMoveEvent* e)
{
    if (!m_soundDragging.isEmpty()) {
        int frame = std::max(0, int(std::lround(xToFrame(e->position().toPoint().x()))));
        frame += snapDelta({frame, frame}, {});
        m_soundDropFrame = std::max(0, frame);
        e->acceptProposedAction();
        update();
        return;
    }
    if (!m_fxDragging.isEmpty()) {
        m_fxDropClip = fxDropClipAt(e->position().toPoint());
        if (m_fxDropClip) e->acceptProposedAction();
        else e->ignore();
        update();
        return;
    }
    if (m_transDragging) {
        m_transDrop = transitionDropAt(e->position().toPoint());
        if (m_transDrop) e->acceptProposedAction();
        else e->ignore();
        update();
        return;
    }
    if (m_dropItems.isEmpty()) return;
    // Over a template placeholder: it gets filled (no drop preview)
    m_slotDropClip = slotDropClipAt(e->position().toPoint(), e->modifiers());
    if (m_slotDropClip) {
        m_dropFrame = -1;
        e->setDropAction(Qt::CopyAction); // see dragEnterEvent
        e->accept();
        update();
        return;
    }
    int total = 0;
    for (const DropItem& it : m_dropItems) total += it.length;
    const QPoint pos = e->position().toPoint();
    int frame = std::max(0, int(std::lround(xToFrame(pos.x()))));
    frame += snapDelta({frame, frame + total}, {});
    m_dropFrame = std::max(0, frame);
    m_dropTrack = dropTrackAt(pos.y());
    m_dropParts = dropParts(e->mimeData(), e->modifiers());
    // The magnetic main track: a picture dropped onto V1 goes in at the nearest cut (Editor::addMediaAt), shown there
    if (const Timeline& tl = m_editor->project()->timeline();
        m_editor->magnetActive() && m_dropTrack == 0 && !tl.video.isEmpty() && m_dropParts != PlaceParts::Sound)
        m_dropFrame = MainTrack::insertPoint(tl.video[0], m_dropFrame);
    e->setDropAction(Qt::CopyAction); // see dragEnterEvent
    e->accept();
    update();
}

void TimelineView::dragLeaveEvent(QDragLeaveEvent*)
{
    m_dropFrame = -1;
    m_dropItems.clear();
    m_dropFile.clear();
    m_slotDropClip = 0;
    m_transDragging = false;
    m_transDrop.reset();
    m_fxDragging.clear();
    m_fxDropClip = 0;
    m_soundDragging.clear();
    m_soundDropFrame = -1;
    update();
}

void TimelineView::dropEvent(QDropEvent* e)
{
    if (!m_soundDragging.isEmpty()) {
        const QByteArray sound = m_soundDragging;
        const int frame = m_soundDropFrame;
        m_soundDragging.clear();
        m_soundDropFrame = -1;
        update();
        if (frame >= 0) {
            e->acceptProposedAction();
            emit soundDropRequested(sound, frame);
        }
        return;
    }
    if (!m_fxDragging.isEmpty()) {
        // Like DaVinci: only onto the clip under the mouse (even if others are selected)
        if (const int id = fxDropClipAt(e->position().toPoint())) {
            if (CompUi::isRecipe(m_fxDragging)) // a compositing recipe: its graph onto that clip (one undo step)
                emit recipeDropped(id, m_fxDragging.mid(int(qstrlen(CompUi::kRecipePrefix))));
            else m_editor->addEffect({id}, m_fxDragging);
            e->acceptProposedAction();
        }
        m_fxDragging.clear();
        m_fxDropClip = 0;
        update();
        return;
    }
    if (m_transDragging) {
        const auto d = transitionDropAt(e->position().toPoint());
        m_transDragging = false;
        m_transDrop.reset();
        update();
        if (d) {
            e->acceptProposedAction();
            if (!d->trim || confirmTrimForTransition(this)) m_editor->addTransitionAt(d->leftId, d->rightId, d->style, d->trim);
        }
        return;
    }
    if (const int slotClip = m_dropItems.isEmpty() ? 0 : slotDropClipAt(e->position().toPoint(), e->modifiers())) {
        m_slotDropClip = 0;
        m_dropFrame = -1;
        m_dropItems.clear();
        e->setDropAction(Qt::CopyAction); // see dragEnterEvent
        e->accept();
        fillSlotFromDrop(slotClip, e->mimeData());
        m_dropFile.clear();
        update();
        return;
    }
    m_slotDropClip = 0;
    int in = 0, out = 0;
    const QStringList paths = dropPaths(e->mimeData());
    const PlaceParts parts = dropParts(e->mimeData(), e->modifiers());
    if (m_dropFrame >= 0 && paths.size() == 1 && dropRange(e->mimeData(), &in, &out))
        emit rangeDropRequested(paths.first(), in, out, m_dropFrame, m_dropTrack, parts);
    else if (m_dropFrame >= 0)
        emit dropRequested(paths, m_dropFrame, m_dropTrack, parts);
    m_dropFrame = -1;
    m_dropItems.clear();
    e->setDropAction(Qt::CopyAction); // see dragEnterEvent
    e->accept();
    update();
}

// ---------- Drag-fill: a Media Pool file onto a template placeholder ----------

int TimelineView::slotDropClipAt(const QPoint& pos, Qt::KeyboardModifiers mods) const
{
    if (m_dropFile.isEmpty() || (mods & Qt::AltModifier)) return 0; // Alt: drop as always
    const int id = clipAt(pos);
    if (!id) return 0;
    const Timeline& tl = m_editor->project()->timeline();
    const Clip* c = TimelineOps::findClip(tl, id);
    if (!c) return 0;
    // Only a placeholder that can take the file (not a text one, no song for a picture): else it drops as always
    const auto takes = [this](const Clip& slotClip) {
        return !m_dropItems.isEmpty() && TemplateFill::canFill(slotClip.slot.kind, m_dropItems.first().info).isEmpty();
    };
    if (c->slot.isSet()) return takes(*c) ? id : 0;
    // Linked audio of a clip placeholder: the placeholder is its video
    if (c->linkId)
        for (const Track& t : tl.video)
            for (const Clip& v : t.clips)
                if (v.linkId == c->linkId && v.slot.isSet()) return takes(v) ? v.id : 0;
    return 0;
}

void TimelineView::fillSlotFromDrop(int clipId, const QMimeData* mime)
{
    const Clip* c = TimelineOps::findClip(m_editor->project()->timeline(), clipId);
    if (!c || m_dropFile.isEmpty()) return;
    const ClipSlot slot = c->slot;
    TemplateFill::Value value = TemplateFill::Value::ofFile(m_dropFile);
    if (int in = 0, out = 0; dropRange(mime, &in, &out)) { // Source In/Out from the Viewer
        value.from = in;
        value.to = out + 1;
    }
    // What the Media Pool knows (or the drop preview's probe); beats and reframe analyses are not run here:
    // music is trimmed with a fade-out, other shapes are reframed to the center
    TemplateFill::Context ctx;
    ctx.probe = [this](const QString& path) -> std::optional<MediaInfo> {
        if (const MediaInfo* known = m_editor->project()->mediaInfo(path)) return *known;
        if (!m_probe) return std::nullopt;
        MediaInfo info = m_probe(path);
        if (info.length <= 0) return std::nullopt;
        info.path = path;
        return info;
    };
    const TemplateFill::Report report = m_editor->fillSlot(slot.id, value, ctx);
    emit slotFilled(SlotText::report(report, slot.label.isEmpty() ? slot.id : slot.label), report.ok());
}
