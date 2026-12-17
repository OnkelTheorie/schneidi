// SPDX-License-Identifier: AGPL-3.0-only
// Timeline: drawing (ruler, tracks, clips, filmstrips, waveforms, headers, playhead).
#include "ui/timeline/TimelineView.h"
#include "ui/timeline/TimelineOptions.h"

#include "core/Automation.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/EffectFolders.h"
#include "core/I18n.h"
#include "core/EffectRegistry.h"
#include "core/CompGraph.h"
#include "core/CompTrack.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "core/Project.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "core/Voiceover.h"
#include "engine/GradedThumbs.h"
#include "engine/MediaCache.h"
#include "ui/EffectsLibrary.h"
#include "ui/MediaPool.h"
#include "ui/Viewer.h"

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
#include <QPainter>

#include <chrono>
#include <QPainterPath>
#include <QDateTime>
#include <QTimer>
#include <QWheelEvent>
#include <array>
#include <tuple>
#include <cmath>
#include "ui/timeline/TimelineViewDetail.h"

using namespace TimelineViewDetail;

QString TimelineView::timeText(int frames) const
{
    return TimelineOptions::formatTime(frames, m_editor->project()->frameRate(), m_timeFormat);
}

void TimelineView::paintEvent(QPaintEvent*)
{
    // The paint's cost (updateSliding spaces the slides of a playing centre-mode view by it)
    struct Cost {
        TimelineView* v;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Cost()
        {
            v->m_lastPaintNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            v->m_paintMs = v->m_paintMs == 0 ? ms : 0.8 * v->m_paintMs + 0.2 * ms;
        }
    } cost{this};
    m_timeFormat = TimelineOptions::timeFormat(); // once per paint (timeText)
    m_thumbnails = TimelineOptions::thumbnails();
    m_waveShape = TimelineOptions::waveShape();
    m_waveScale = TimelineOptions::waveScale();
    if (m_renaming && m_nameSub >= 0) { // subtitle track
        std::optional<SubRow> row;
        for (const SubRow& r : subRows())
            if (r.index == m_nameSub) row = r;
        if (row) {
            const QRect g = subNameRect(*row).adjusted(-3, 0, 0, 0);
            if (m_nameEdit->geometry() != g) m_nameEdit->setGeometry(g);
        } else {
            finishRename(false);
        }
    } else if (m_renaming) { // name field follows the row (scrolling, track height)
        if (const auto row = rowFor(m_nameRef)) {
            const QRect g = nameRect(*row).adjusted(-3, 0, 0, 0);
            if (m_nameEdit->geometry() != g) m_nameEdit->setGeometry(g);
        } else {
            finishRename(false);
        }
    }
    // The centre mode: whatever moved the view (a zoom around the fingers, the wheel), the playhead stays in the middle
    if (m_center) m_view.leftFrame = centreLeft();
    QPainter p(this);
    p.fillRect(rect(), Theme::timelineBg);
    drawTracks(p);
    drawSubtitleTracks(p);
    drawHeaders(p);
    drawSubtitleHeaders(p);
    drawTrackDrop(p);
    drawRubber(p);
    drawRuler(p);
    if (const int lead = leadGap()) { // empty start: hatched across the lanes (black in the video)
        const int x0 = std::max(kHeaderW, int(std::lround(frameToX(0))));
        const int x1 = int(std::lround(frameToX(lead)));
        if (x1 > x0) {
            QColor hatch = Theme::primary;
            hatch.setAlpha(110);
            p.fillRect(QRect(x0, kRulerH, x1 - x0, height() - kRulerH), QBrush(hatch, Qt::BDiagPattern));
        }
    }
    if (m_gap.on) // the picked gap: Delete closes it
        for (const Row& row : rows())
            if (row.ref == m_gap.ref) {
                const int x0 = std::max(kHeaderW, int(std::lround(frameToX(m_gap.from))));
                const int x1 = int(std::lround(frameToX(m_gap.to)));
                if (x1 > x0) {
                    const QRect r(x0, row.y + 1, x1 - x0, row.h - row.lane - 2);
                    QColor fill = Theme::primary;
                    fill.setAlpha(55);
                    p.fillRect(r, fill);
                    p.setPen(QPen(Theme::primary, 1));
                    p.setBrush(Qt::NoBrush);
                    p.drawRect(r.adjusted(0, 0, -1, -1));
                }
            }
    drawTouchSelection(p);
    drawReorder(p);
    drawPlayhead(p);
    drawAiArrows(p);
}

void TimelineView::drawRuler(QPainter& p)
{
    const int fps = m_editor->project()->fps();
    p.fillRect(QRect(0, 0, width(), kRulerH), Theme::ruler);
    p.setPen(Theme::border);
    p.drawLine(0, kRulerH - 1, width(), kRulerH - 1);

    // Choose the label spacing so that there are at least ~100 px between them
    const int candidates[] = {1, 2, 5, 10, fps, 2 * fps, 5 * fps, 10 * fps, 15 * fps, 30 * fps, 60 * fps,
                              120 * fps, 300 * fps, 600 * fps, 900 * fps, 1800 * fps, 3600 * fps, 7200 * fps};
    int major = candidates[std::size(candidates) - 1];
    for (int c : candidates) {
        if (c * m_view.pxPerFrame >= 100) {
            major = c;
            break;
        }
    }
    int minor = major % 5 == 0 ? major / 5 : (major % 2 == 0 ? major / 2 : major);
    if (minor * m_view.pxPerFrame < 6) minor = major;

    p.save();
    p.setClipRect(kHeaderW, 0, width() - kHeaderW, kRulerH);
    const int first = std::max(0, int(m_view.leftFrame) / minor * minor); // (the centre mode shows room before 0)
    const int last = int(xToFrame(width())) + minor;
    QFont f = font();
    f.setPointSizeF(7.5);
    p.setFont(f);
    for (int fr = first; fr <= last; fr += minor) {
        const int x = int(frameToX(fr));
        const bool isMajor = fr % major == 0;
        p.setPen(isMajor ? Theme::textDim : Theme::textFaint);
        p.drawLine(x, kRulerH - (isMajor ? 12 : 5), x, kRulerH - 1);
        if (isMajor) {
            p.setPen(Theme::textDim);
            // The centred mode (phones): short seconds "00:07" when the marks are a second or more apart
            const QString text = m_center && major >= fps
                                     ? QString("%1:%2").arg(fr / fps / 60, 2, 10, QChar('0')).arg(fr / fps % 60, 2, 10, QChar('0'))
                                     : timeText(fr);
            p.drawText(x + 3, 12, text);
        }
    }
    // Render cache (like DaVinci): red = still to be rendered, blue = done
    for (const CacheSpan& c : m_cacheSpans) {
        const double x0 = frameToX(c.start), x1 = frameToX(c.end);
        if (x1 < kHeaderW || x0 > width()) continue;
        const double xd = x0 + (x1 - x0) * std::clamp(c.done, 0.0, 1.0);
        p.fillRect(QRectF(x0, 0, xd - x0, 3), Theme::cacheReady);
        p.fillRect(QRectF(xd, 0, x1 - xd, 3), Theme::cacheMissing);
    }
    drawMarks(p); // In/Out range with its handles (TimelineMarks.cpp)
    drawStory(p); // story sections and notes (TimelineStory.cpp)
    // Markers (M) as small flags like in DaVinci (secondary color); a named one (a chapter of the export) with its
    // name beside the flag, as far as there is room up to the next marker
    p.setRenderHint(QPainter::Antialiasing);
    const Timeline& marked = m_editor->project()->timeline();
    QFont nameFont = font();
    nameFont.setPointSizeF(7);
    const QFontMetrics nameMetrics(nameFont);
    for (int i = 0; i < marked.markers.size(); ++i) {
        const int m = marked.markers[i];
        const double x = frameToX(m);
        const double next = i + 1 < marked.markers.size() ? frameToX(marked.markers[i + 1]) : width() + 400.0;
        if (next < kHeaderW - 8 || x > width() + 8) continue;
        if (const QString name = TimelineOps::markerName(marked, m); !name.isEmpty() && next - x > 24) {
            const QString shown = nameMetrics.elidedText(name, Qt::ElideRight, int(std::min(160.0, next - x - 14)));
            const QRectF box(x + 6, kRulerH - 14, nameMetrics.horizontalAdvance(shown) + 6, 10);
            p.setPen(Qt::NoPen);
            p.setBrush(Theme::secondary);
            p.drawRoundedRect(box, 2, 2);
            p.setFont(nameFont);
            p.setPen(Theme::readableOn(Theme::secondary));
            p.drawText(box.adjusted(3, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, shown);
        }
        if (x < kHeaderW - 8) continue;
        QPainterPath flag;
        flag.moveTo(x - 5, kRulerH - 14);
        flag.lineTo(x + 5, kRulerH - 14);
        flag.lineTo(x + 5, kRulerH - 7);
        flag.lineTo(x, kRulerH - 2);
        flag.lineTo(x - 5, kRulerH - 7);
        flag.closeSubpath();
        p.fillPath(flag, Theme::secondary);
    }
    p.restore();

    // Top left corner: current timecode as in DaVinci, in the recessed field
    p.fillRect(QRect(0, 0, kHeaderW, kRulerH), Theme::panelHeader);
    if (compactHeaders()) { // no room for it (phone): the viewer shows the time right above
        p.setPen(Theme::border);
        p.drawLine(kHeaderW - 1, 0, kHeaderW - 1, height());
        return;
    }
    const QRect tcBox(4, 4, kHeaderW - 9, kRulerH - 8);
    p.fillRect(tcBox, Theme::well);
    p.setPen(Theme::border);
    p.drawRect(tcBox.adjusted(0, 0, -1, -1));
    QFont tf = font();
    tf.setPointSizeF(11);
    tf.setFamily("monospace");
    p.setFont(tf);
    p.setPen(Theme::text);
    p.drawText(tcBox.adjusted(5, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, timeText(m_playhead));
    p.setPen(Theme::border);
    p.drawLine(kHeaderW - 1, 0, kHeaderW - 1, height());
}

void TimelineView::drawTracks(QPainter& p)
{
    // Trim mode: draw the timeline as it looks after release
    const bool trimEdit = m_drag == Drag::TrimEdit && m_trimPreview;
    // Edge drag: likewise (the clip may overwrite its neighbor)
    const bool trimEdge = m_drag == Drag::Trim && m_trimPreview;
    const Timeline& tl = trimEdit || trimEdge ? *m_trimPreview : m_editor->project()->timeline();
    const auto& sel = m_editor->selection()->ids();
    const QSet<int> dragSet(m_dragIds.begin(), m_dragIds.end());
    // also while subtitles are dragged: the selected clips move along
    const bool moving = m_drag == Drag::Move || (m_drag == Drag::CueMove && !m_dragIds.isEmpty());

    p.save();
    p.setClipRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH);

    const auto allRows = rows();
    for (const Row& row : allRows) {
        const bool alt = row.ref.index % 2;
        p.fillRect(QRect(kHeaderW, row.y, width() - kHeaderW, row.h), alt ? Theme::trackBgAlt : Theme::trackBg);
        p.setPen(Theme::border);
        p.drawLine(kHeaderW, row.y + row.h - 1, width(), row.y + row.h - 1);

        const Track& track = tl.track(row.ref);
        p.setOpacity(track.muted || track.hidden ? 0.4 : 1.0);
        QSet<int> hidden; // hide transitions of clips that are currently being dragged/trimmed
        if (moving) hidden = dragSet;
        if (m_drag == Drag::Trim) {
            hidden = QSet<int>(m_trimIds.begin(), m_trimIds.end());
            bool affected = false; // the trimmed clip's track: a neighbor may be cut, its transitions too
            for (const Clip& c : track.clips) affected |= hidden.contains(c.id);
            if (affected)
                for (const Clip& o : track.clips) hidden.insert(o.id);
        }
        if (trimEdit) {
            // Track may change -> hide transitions (ripple moves all unlocked tracks)
            bool affected = m_trimEdit.kind == TimelineOps::TrimKind::Ripple && !track.locked;
            for (const Clip& c : track.clips)
                affected |= m_trimEdit.ids.contains(c.id) || m_trimEdit.rightIds.contains(c.id);
            if (affected)
                for (const Clip& o : track.clips) hidden.insert(o.id);
        }
        QVector<TimelineOps::TransitionSpan> audioSpans; // Waveform follows the crossfades
        if (row.ref.kind == TrackKind::Audio)
            for (const auto& s : m_editor->transitions(row.ref))
                if (!hidden.contains(s.leftId) && !hidden.contains(s.rightId)) audioSpans << s;
        for (Clip c : track.clips) {
            if (moving && dragSet.contains(c.id)) continue; // is drawn shifted below
            if (m_drag == Drag::Trim && !trimEdge && m_trimIds.contains(c.id)) {
                if (m_trim.edge == TimelineOps::Edge::Start) {
                    c.start += m_trimDelta;
                    c.in += m_trimDelta;
                } else {
                    c.out += m_trimDelta;
                }
            }
            if (m_drag == Drag::Volume && c.id == m_volClipId) {
                c.volumeDb = m_volDb;
                // animated: shift the whole curve (preview like on release)
                for (Keyframe& k : c.keys[AnimParam::Volume])
                    k.value = std::clamp(k.value + m_volDb - m_volStartDb, kMinVolumeDb, kMaxVolumeDb);
                if (c.keys.value(AnimParam::Volume).isEmpty()) c.keys.remove(AnimParam::Volume);
            }
            const QRect r = clipRect(row, c);
            if (r.right() < kHeaderW || r.left() > width()) continue;
            drawClip(p, r, c, row.ref.kind, sel.contains(c.id), false, audioSpans, clipColor(m_editor->project(), c, &track));
            if (row.keyLane && m_keyLanes.contains(c.id)) drawKeyLane(p, row, c);
            if (row.curve && curveParam(c)) drawCurveLane(p, row, c);
        }
        drawTransitions(p, row, hidden);
        // Track automation (Studio page): a thin line of what the track plays (fader + curve, or knob + pan curve when
        // the header menu shows Pan) across the row, also between the clips; edited on the Studio page, shown here so
        // ripple edits never move it unseen
        if (row.ref.kind == TrackKind::Audio && row.h - row.lane > kClipBarH + 12) drawTrackAutomation(p, row, track);
        if (track.locked) { // locked: darkened and hatched like DaVinci
            p.setOpacity(1.0);
            const QRect area(kHeaderW, row.y, width() - kHeaderW, row.h - 1);
            p.fillRect(area, QColor(0, 0, 0, 90));
            p.fillRect(area, QBrush(QColor(255, 255, 255, 30), Qt::BDiagPattern));
        }
    }

    p.setOpacity(1.0);
    drawAiGhosts(p);
    if (m_liveTake) drawLiveTake(p);

    // Moved clips at the target position
    m_ghostRects.clear();
    if (moving) {
        // The tracks the drop will make above the top one: a marked row each (the rows lie lower meanwhile)
        if (m_dragNewVideo > 0 && !tl.video.isEmpty())
            if (const auto top = rowFor({TrackKind::Video, int(tl.video.size()) - 1}))
                for (int k = 1; k <= m_dragNewVideo; ++k) {
                    const QRect band(0, top->y - k * top->h, width(), top->h);
                    p.fillRect(band, QColor(Theme::primary.red(), Theme::primary.green(), Theme::primary.blue(), 28));
                } // (their headers: drawHeaders)
        for (int id : m_dragIds) {
            TrackRef ref;
            const Clip* c = TimelineOps::findClip(tl, id, &ref);
            if (!c) continue;
            ref.index += m_dragTrackDelta;
            auto row = rowFor(ref);
            if (!row && ref.kind == TrackKind::Audio && !allRows.isEmpty()) { // track is created on release
                const Row& last = allRows.last();
                const int extra = ref.index - int(tl.audio.size());
                row = Row{ref, last.y + last.h + extra * audioRowHeight(), audioRowHeight()};
            }
            // A video track above the top one (a group over several tracks moved up): made on release, drawn above
            // the top row (at most up to the ruler)
            if (!row && ref.kind == TrackKind::Video && !tl.video.isEmpty())
                if (const auto top = rowFor({TrackKind::Video, int(tl.video.size()) - 1})) {
                    const int extra = ref.index - (int(tl.video.size()) - 1);
                    row = Row{ref, top->y - extra * top->h, top->h}; // (rows() leaves that room: m_dragNewVideo)
                }
            if (!row) continue;
            Clip moved = *c;
            TimelineOps::shiftFine(moved, m_dragFine);
            const QRect r(QPoint(int(frameToX(moved.pos())), row->y + 1),
                          QPoint(int(frameToX(moved.endPos())) - 1, row->y + row->h - row->lane - 3));
            const QColor col = clipColor(m_editor->project(), *c, ref.index < tl.tracks(ref.kind).size() ? &tl.track(ref) : nullptr);
            drawClip(p, r, moved, ref.kind, true, true, {}, col);
            m_ghostRects << qMakePair(id, r);
        }
    }

    // Preview when dragging in: video onto V[n], audio onto A[n]
    if (m_dropFrame >= 0 && !m_dropItems.isEmpty()) {
        // Track idx (further audio streams below); missing audio tracks are created below the last one
        auto ghostRow = [&](TrackKind kind, int idx) -> std::optional<Row> {
            if (auto r = rowFor({kind, idx})) return isLocked(*r) ? std::nullopt : r; // a locked track gets nothing
            if (kind == TrackKind::Audio && !allRows.isEmpty()) {
                const Row& last = allRows.last();
                const int missing = std::max(0, idx - int(tl.audio.size()));
                return Row{{kind, idx}, last.y + last.h + missing * audioRowHeight(), audioRowHeight()};
            }
            return std::nullopt;
        };
        const auto vRow = ghostRow(TrackKind::Video, m_dropTrack);
        int start = m_dropFrame;
        for (const DropItem& it : m_dropItems) {
            const int x1 = int(frameToX(start)), x2 = int(frameToX(start + it.length));
            // Shift/Ctrl or the "leave out sound" setting: the picture or the sound only (Editor::placeParts)
            MediaInfo parts = it.info;
            parts.hasVideo = it.video;
            const PlaceParts take = m_editor->placeParts(parts, m_dropParts);
            if (it.video && vRow && take != PlaceParts::Sound)
                p.fillRect(QRect(x1, vRow->y + 1, x2 - x1, vRow->h - 3), Theme::alpha(Theme::videoClip, 150));
            // The same tracks the drop takes (Editor::addMediaAt); a file without probe info: its target track
            QVector<int> tracks;
            if (take == PlaceParts::Picture) {
                // no sound
            } else if (it.info.hasAudio) {
                MediaInfo m = it.info;
                m.length = it.length;
                tracks = m_editor->dropStreamTracks(tl, m, m_dropTrack, start);
            } else if (it.audio >= 1) {
                tracks = {m_dropTrack};
            }
            for (int a : tracks)
                if (const auto aRow = a >= 0 ? ghostRow(TrackKind::Audio, a) : std::nullopt)
                    p.fillRect(QRect(x1, aRow->y + 1, x2 - x1, aRow->h - 3), Theme::alpha(Theme::audioClip, 150));
            start += it.length;
        }
        p.setPen(QPen(Theme::primary, 1, Qt::DashLine));
        const int x = int(frameToX(m_dropFrame));
        p.drawLine(x, kRulerH, x, height());
    }

    // Dragging in an effect sound: where its moment lands (its peak, its end for a riser, its attack for a hit)
    if (m_soundDropFrame >= 0) {
        p.setPen(QPen(Theme::warning, 1, Qt::DashLine));
        const int x = int(frameToX(m_soundDropFrame));
        p.drawLine(x, kRulerH, x, height());
    }

    // Dragging in a transition: show the position of the new transition at the cut
    if (m_transDrop) {
        if (const auto row = rowFor(m_transDrop->ref)) {
            const QRect r = transitionRect(*row, m_transDrop->span);
            const QColor edge = m_transDrop->trim ? Theme::warning : Theme::primary; // red: clips get trimmed
            QColor fill = edge;
            fill.setAlpha(110);
            p.fillRect(r, fill);
            p.setPen(QPen(edge, 2));
            p.drawRect(r.adjusted(1, 1, -1, -1));
            const int x = int(frameToX(m_transDrop->span.cut));
            p.drawLine(x, row->y, x, row->y + row->h - 2);
        }
    }

    // Dragging in a filter: outline the target clip
    if (m_fxDropClip) {
        TrackRef ref;
        if (const Clip* c = TimelineOps::findClip(tl, m_fxDropClip, &ref))
            if (const auto row = rowFor(ref)) {
                const QRect r(int(frameToX(c->pos())), row->y, int(frameToX(c->endPos()) - frameToX(c->pos())),
                              row->h - row->lane - 1);
                p.setPen(QPen(Theme::primary, 2));
                p.setBrush(Qt::NoBrush);
                p.drawRect(r.adjusted(1, 1, -1, -1));
            }
    }

    // Selected edit point (V/U): bracket on the selected side resp. on both (roll), with partners
    if (const EditPoint ep = m_editor->selection()->editPoint(); !ep.isNull()) {
        auto bracket = [&](int id, bool end) {
            for (int pid : m_editor->withLinked({id})) {
                TrackRef ref;
                const Clip* c = TimelineOps::findClip(tl, pid, &ref);
                const auto row = c ? rowFor(ref) : std::nullopt;
                if (!row) continue;
                const QRect r = clipRect(*row, *c);
                const int w = std::min(4, std::max(1, r.width() / 2));
                p.fillRect(end ? QRect(r.right() - w + 1, r.top(), w, r.height()) : QRect(r.left(), r.top(), w, r.height()),
                           Theme::primary);
            }
        };
        if (ep.leftId && ep.side <= 0) bracket(ep.leftId, true);
        if (ep.rightId && ep.side >= 0) bracket(ep.rightId, false);
    }

    // Trimming: mark edge + show offset (like DaVinci)
    if (m_drag == Drag::Trim) { // the clip before the drag (tl may be the preview, already trimmed)
        if (const Clip* c = TimelineOps::findClip(m_editor->project()->timeline(), m_trim.clipId)) {
            const int edgeFrame = m_trim.edge == TimelineOps::Edge::Start ? c->start + m_trimDelta : c->end() + m_trimDelta;
            const int x = int(frameToX(edgeFrame));
            p.setPen(QPen(Theme::primary, 1));
            p.drawLine(x, kRulerH, x, height());
            drawLabel(p, QPoint(x + 8, kRulerH + 6),
                      (m_trimDelta >= 0 ? "+" : "") + timeText(m_trimDelta));
        }
    }

    // Trim mode: mark moved edge resp. clip + show offset
    if (trimEdit) {
        using TimelineOps::TrimKind;
        TrackRef ref;
        if (const Clip* c = TimelineOps::findClip(tl, m_trimHit.clipId, &ref)) {
            const bool start = m_trimHit.edge == TimelineOps::Edge::Start;
            int frame = c->start;
            if (m_trimHit.kind == TrimKind::Roll || (m_trimHit.kind == TrimKind::Ripple && !start))
                frame = start ? c->start : c->end();
            const int x = int(frameToX(frame));
            p.setPen(QPen(Theme::primary, 1));
            if (m_trimHit.kind == TrimKind::Slip || m_trimHit.kind == TrimKind::Slide) {
                if (const auto row = rowFor(ref)) p.drawRect(clipRect(*row, *c).adjusted(0, 0, -1, -1));
            } else {
                p.drawLine(x, kRulerH, x, height());
            }
            drawLabel(p, QPoint(x + 8, kRulerH + 6),
                      (m_trimEditDelta >= 0 ? "+" : "") + timeText(m_trimEditDelta));
        }
    }

    // Dragging volume: show the current value at the line
    if (m_drag == Drag::Volume) {
        TrackRef ref;
        if (const Clip* c = TimelineOps::findClip(tl, m_volClipId, &ref)) {
            if (const auto row = rowFor(ref)) {
                const QRect body = clipBodyRect(clipRect(*row, *c));
                const int y = volumeLineY(body, m_volDb);
                const int x = std::max(body.left(), kHeaderW) + 6;
                drawLabel(p, QPoint(x, y < body.top() + body.height() / 2 ? y + 4 : y - 22), formatVolumeDb(m_volDb));
            }
        }
    }

    // Blade preview
    if (m_tool == Tool::Blade && m_hoverFrame >= 0) {
        const int x = int(frameToX(m_hoverFrame));
        p.setPen(QPen(Theme::primary, 1));
        p.drawLine(x, kRulerH, x, height());
    }
    p.restore();
}

// Transition as a semi-transparent box over the cut (like DaVinci), diagonal shows the direction
void TimelineView::drawTransitions(QPainter& p, const Row& row, const QSet<int>& hiddenClips)
{
    const TransitionKey selKey = m_editor->selection()->transition();
    for (const auto& s : m_editor->transitions(row.ref)) {
        if (hiddenClips.contains(s.leftId) || hiddenClips.contains(s.rightId)) continue;
        const QRect r = transitionRect(row, s);
        if (r.right() < kHeaderW || r.left() > width() || r.width() < 2) continue;
        const bool selected = selKey == TransitionKey{s.leftId, s.rightId};
        p.save();
        p.setRenderHint(QPainter::Antialiasing);
        QPainterPath path;
        path.addRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
        p.fillPath(path, QColor(0xe6, 0xe6, 0xee, selected ? 130 : 95));
        p.setClipPath(path);
        p.setPen(QPen(QColor(0xff, 0xff, 0xff, 170), 1));
        if (s.rightId) p.drawLine(r.bottomLeft(), r.topRight());  // fade in
        if (s.leftId) p.drawLine(r.topLeft(), r.bottomRight());   // fade out
        // Hint the cut in the lower half: trimming happens there instead of selecting the transition
        if (s.isDissolve()) {
            const int cx = int(frameToX(s.cut));
            p.setPen(QPen(QColor(0x10, 0x10, 0x10, 160), 1, Qt::DashLine));
            p.drawLine(cx, r.top() + r.height() / 2, cx, r.bottom());
        }
        if (r.width() > 80 && r.height() > 14) {
            QFont f = font();
            f.setPointSizeF(7);
            p.setFont(f);
            p.setPen(QColor(0x10, 0x10, 0x10));
            const QString name = row.ref.kind != TrackKind::Video ? QString(audioCurveInfo(s.style.audio).name)
                                 : s.style.isLuma()                 ? EffectFolders::displayName(s.style.luma)
                                                                    : T(transitionTypeInfo(s.style.type).name);
            const QRect tr = r.adjusted(4, 0, -4, 0);
            p.drawText(tr, Qt::AlignTop | Qt::AlignHCenter, p.fontMetrics().elidedText(name, Qt::ElideRight, tr.width()));
        }
        p.setClipping(false);
        p.setPen(selected ? QPen(Theme::clipSelected, m_fingerPans ? 3.5 : 2) : QPen(QColor(0xff, 0xff, 0xff, 200), 1));
        p.drawPath(path);
        p.restore();
    }
    // Dragging length: show the value
    if (m_drag == Drag::TransitionLength) {
        for (const auto& s : m_editor->transitions(row.ref)) {
            if (s.leftId != m_transSpan.leftId || s.rightId != m_transSpan.rightId) continue;
            const QRect r = transitionRect(row, s);
            drawLabel(p, QPoint(std::max(r.left(), kHeaderW) + 4, r.top() + 4),
                      timeText(s.length()));
        }
    }
}

// Keyframe lane under the clip: one diamond per keyframe time (all parameters together, like DaVinci's
// merged track); selected ones orange, while dragging at the new position
void TimelineView::drawKeyLane(QPainter& p, const Row& row, const Clip& c)
{
    const QRect lane = laneRect(row, c);
    if (lane.right() < kHeaderW || lane.left() > width()) return;
    const Selection* sel = m_editor->selection();
    const bool mine = sel->keyClip() == c.id && sel->keyParam() < 0;
    p.save();
    p.fillRect(lane, Theme::lane);
    p.setPen(Theme::control);
    p.drawRect(lane.adjusted(0, 0, -1, -1));
    p.setClipRect(lane.adjusted(-6, 0, 6, 0), Qt::IntersectClip);
    // Where a tracker of the clip's compositing graph lost its point (gaps its followers do not bridge): red strokes
    // along the lane's bottom (core/CompTrack.h)
    if (const EffectInstance* e = EffectRegistry::instance(c, Comp::kEffectId)) {
        CompGraph g;
        if (Comp::graphOf(*e, &g))
            for (const CompNode& n : g.nodes) {
                if (n.type != QLatin1String(Comp::kTrackerType)) continue;
                for (const Comp::TrackGap& gap : Comp::trackGaps(c, n.id)) {
                    if (gap.bridged()) continue;
                    const double x0 = frameToX(c.pos() + gap.from), x1 = frameToX(c.pos() + std::min(gap.to + 1, c.length()));
                    p.fillRect(QRectF(x0, lane.bottom() - 3, std::max(2.0, x1 - x0), 3), Theme::warning);
                }
            }
    }
    p.setRenderHint(QPainter::Antialiasing);
    const double y = lane.center().y() + 0.5;
    // selected last, so they lie above others while dragging
    for (bool pass : {false, true})
        for (int t : Keys::keyTimes(c)) {
            if (t < 0 || t >= c.length()) continue;
            const bool selected = mine && sel->keyTimes().contains(t);
            if (selected != pass) continue;
            const int shown = t + (selected && m_drag == Drag::Keyframe ? m_keyDelta : 0);
            p.setPen(QPen(QColor(0, 0, 0, 180), 1));
            p.setBrush(selected ? Theme::primary : Theme::secondary);
            drawDiamond(p, frameToX(c.pos() + shown), y, 4.5);
        }
    p.restore();
    if (m_drag == Drag::Keyframe && m_keyDragClip == c.id && m_keyDelta != 0 && !sel->keyTimes().isEmpty()) {
        const int t = *std::min_element(sel->keyTimes().begin(), sel->keyTimes().end()) + m_keyDelta;
        drawLabel(p, QPoint(int(frameToX(c.pos() + t)) + 8, lane.top() - 22),
                  (m_keyDelta > 0 ? "+" : "") + timeText(m_keyDelta));
    }
}

void TimelineView::drawClip(QPainter& p, const QRect& r, const Clip& c, TrackKind kind, bool selected, bool ghost,
                            const QVector<TimelineOps::TransitionSpan>& spans, const QColor& color)
{
    QColor base = TimelineColors::clipBaseColor(c, kind, color); // disabled (D): gray
    if (ghost) base.setAlpha(200);
    const QColor body = base.darker(135);

    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
    p.fillPath(path, body);

    // Title bar with file name
    const int barH = std::min(kClipBarH, r.height());
    p.save();
    p.setClipPath(path);
    p.fillRect(QRect(r.left(), r.top(), r.width(), barH), base);
    const QRect bodyRect = clipBodyRect(r);
    if (bodyRect.height() > 4) { // also while dragging: waveform/images move along (like DaVinci)
        p.setRenderHint(QPainter::Antialiasing, false);
        if (c.isCompound()) drawCompoundBody(p, bodyRect, base);
        else if (c.isAdjustment()) drawAdjustmentBody(p, bodyRect, base);
        else if (kind == TrackKind::Video && !c.isGenerated()) drawFilmstrip(p, bodyRect, c); // Title: color only
        else if (kind == TrackKind::Audio) drawWaveform(p, bodyRect, c, spans, color);
        // Disabled (D): pictures and waveform dimmed with a hatch, so it reads "off" at a glance (the gray bar alone
        // was missed next to a selection's outline)
        if (!c.enabled) {
            p.fillRect(bodyRect, QColor(0, 0, 0, 150));
            p.setBrush(QBrush(QColor(255, 255, 255, 40), Qt::BDiagPattern));
            p.setPen(Qt::NoPen);
            p.drawRect(bodyRect);
        }
        p.setRenderHint(QPainter::Antialiasing);
    }
    // Volume line like in DaVinci (for dragging up/down)
    if (!ghost && kind == TrackKind::Audio && bodyRect.height() >= 6) {
        const bool active = c.id == m_hoverVolClip || (m_drag == Drag::Volume && c.id == m_volClipId);
        p.setRenderHint(QPainter::Antialiasing, false);
        if (Keys::animated(c, AnimParam::Volume)) {
            // Keyframes: line follows the curve (only the visible part, every 2 px)
            QPolygonF curve;
            const int x0 = std::max(bodyRect.left(), kHeaderW), x1 = std::min(bodyRect.right(), width());
            const double clipX = frameToX(c.pos());
            for (int x = x0; x <= x1 + 1; x += 2) {
                const int xx = std::min(x, x1);
                curve << QPointF(xx, volumeLineY(bodyRect, volumeAt(c, (xx - clipX) / m_view.pxPerFrame)));
            }
            p.setRenderHint(QPainter::Antialiasing);
            p.setPen(QPen(QColor(0, 0, 0, 140), 1));
            p.drawPolyline(curve.translated(0, active ? 2 : 1));
            p.setPen(QPen(active ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xff, 0xff, 190), active ? 2 : 1));
            p.drawPolyline(curve);
        } else {
            const int y = volumeLineY(bodyRect, c.volumeDb);
            p.setPen(QPen(QColor(0, 0, 0, 140), 1)); // shadow so the line stays readable on the waveform
            p.drawLine(bodyRect.left(), y + (active ? 2 : 1), bodyRect.right(), y + (active ? 2 : 1));
            p.setPen(QPen(active ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xff, 0xff, 190), active ? 2 : 1));
            p.drawLine(bodyRect.left(), y, bodyRect.right(), y);
        }
        p.setRenderHint(QPainter::Antialiasing);
    }
    // Fade areas like DaVinci: area above the curve darkened, curve from the bottom to the level.
    // Video: straight ramp (opacity linear), audio: sine curve on the volume line (like the engine)
    if (!ghost && (c.fadeIn > 0 || c.fadeOut > 0)) {
        const int top = r.top() + barH, bottom = r.bottom();
        const int fi = std::min(c.fadeIn, c.length()), fo = std::min(c.fadeOut, c.length() - fi);
        const bool audio = kind == TrackKind::Audio && bodyRect.height() >= 6;
        auto ramp = [&](double x0, double x1, bool in) {
            QPolygonF curve; // from left to right
            if (audio) {
                const double clipX = frameToX(c.pos());
                const int steps = std::clamp(int(x1 - x0) / 2, 2, 64);
                for (int i = 0; i <= steps; ++i) {
                    const double x = x0 + (x1 - x0) * i / steps;
                    // edge pixels lie exactly on 0 resp. 1 so that the curve starts at the bottom
                    const double t = in ? (x - clipX) / m_view.pxPerFrame
                                        : c.length() - (x1 - x) / m_view.pxPerFrame;
                    const double g = TimelineOps::audioFadeGain(c, std::clamp(t, 0.0, double(c.length())));
                    const double db = g > 0.001 ? volumeAt(c, t) + 20.0 * std::log10(g) : kMinVolumeDb;
                    curve << QPointF(x, volumeLineY(bodyRect, db));
                }
            } else if (in) {
                curve << QPointF(x0, bottom) << QPointF(x1, top);
            } else {
                curve << QPointF(x0, top) << QPointF(x1, bottom);
            }
            QPolygonF shade;
            shade << QPointF(x0, top) << QPointF(x1, top);
            for (int i = curve.size() - 1; i >= 0; --i) shade << curve[i];
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 150));
            p.drawPolygon(shade);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(0xff, 0xff, 0xff, audio ? 220 : 170), 1));
            p.drawPolyline(curve);
        };
        if (fi > 0) ramp(r.left(), r.left() + fi * m_view.pxPerFrame, true);
        if (fo > 0) ramp(r.right() + 1 - fo * m_view.pxPerFrame, r.right() + 1, false);
        p.setBrush(Qt::NoBrush);
    }
    p.restore();

    // "fx" on the right in the title bar like DaVinci if the clip has effects (the Color page correction does not count)
    const bool hasFx = std::any_of(c.effects.begin(), c.effects.end(), [](const EffectInstance& e) {
        const EffectDescriptor* d = EffectRegistry::find(e.effectId);
        return d && e.effectId != QLatin1String("grade") && (d->library || e.enabled);
    });
    int fxW = 0;
    if (hasFx && r.width() > 44 && barH >= 10) {
        QFont f = font();
        f.setPointSizeF(6.5);
        f.setItalic(true);
        f.setBold(true);
        p.setFont(f);
        fxW = QFontMetrics(f).horizontalAdvance("fx") + 6;
        const QRect fx(r.right() - fxW - 2, r.top() + 2, fxW, std::max(8, barH - 4));
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 110));
        p.drawRoundedRect(fx, 2, 2);
        p.setBrush(Qt::NoBrush);
        p.setPen(QColor(0xf0, 0xf0, 0xf0));
        p.drawText(fx, Qt::AlignCenter, "fx");
        fxW += 4;
    }
    // Clip group (Ctrl+G): a stripe along the bottom and a small badge of two overlapping frames before "fx", both in
    // the group's colour (which clips belong together at a glance; the tooltip names the group)
    if (c.groupId && r.height() >= 12 && r.width() > 6) {
        // Inside the selection outline (2 px), a dark line above it: it stays visible on a selected clip too
        const QRect stripe(r.left() + 2, r.bottom() - 4, r.width() - 4, 3);
        p.fillRect(stripe.adjusted(0, -1, 0, -stripe.height()), QColor(0, 0, 0, 150));
        p.fillRect(stripe, groupColor(c.groupId));
    }
    if (c.groupId && r.width() > 44 + fxW && barH >= 10) {
        const int h = std::max(8, barH - 4), w = h + 4;
        const QRect g(r.right() - fxW - w - 2, r.top() + 2, w, h);
        p.setPen(Qt::NoPen);
        p.setBrush(groupColor(c.groupId).darker(115));
        p.drawRoundedRect(g, 2, 2);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(0xf0, 0xf0, 0xf0), 1));
        const int side = std::max(3, h / 2 - 1);
        const QPoint at(g.left() + (w - side - 3) / 2, g.top() + (h - side - 3) / 2);
        p.drawRect(QRect(at, QSize(side, side)));
        p.drawRect(QRect(at + QPoint(3, 3), QSize(side, side)));
        fxW += w + 4;
    }

    // Flags of the Media Pool clip at the front of the title bar (like DaVinci)
    int flagW = 0;
    if (!c.isTitle() && r.width() > 40 && barH >= 10) {
        if (const MediaInfo* m = m_editor->project()->mediaInfo(c.mediaPath)) {
            const int fs = std::min(barH - 4, 11);
            int x = std::max(r.left(), kHeaderW) + 4;
            for (const QString& id : m->flags) {
                const FlagColorInfo* fi = flagColorInfo(id);
                if (!fi || x + fs > r.right() - fxW - 20) continue;
                MediaPool::drawFlag(p, QRectF(x, r.top() + (barH - fs) / 2.0, fs, fs), QColor::fromRgba(fi->rgb));
                x += fs + 1;
                flagW += fs + 1;
            }
        }
    }

    // Template placeholder (ClipSlot): a badge with its label at the front of the title bar, in the marker colour
    if (c.slot.isSet() && r.width() > 30 && barH >= 10) {
        QFont f = font();
        f.setPointSizeF(6.5);
        f.setBold(true);
        p.setFont(f);
        const QFontMetrics fm(f);
        const int x = std::max(r.left(), kHeaderW) + 3 + flagW;
        const int room = r.right() - fxW - 6 - x;
        const QString label = c.slot.label.isEmpty() ? c.slot.id : c.slot.label;
        const QString text = fm.elidedText(QStringLiteral("◇ ") + label, Qt::ElideRight, std::min(room, 140));
        if (room > 14 && !text.isEmpty()) {
            const int w = fm.horizontalAdvance(text) + 8;
            const QRect badge(x, r.top() + 2, w, std::max(8, barH - 4));
            p.setPen(Qt::NoPen);
            p.setBrush(Theme::secondary);
            p.drawRoundedRect(badge, 2, 2);
            p.setBrush(Qt::NoBrush);
            p.setPen(Theme::readableOn(Theme::secondary));
            p.drawText(badge, Qt::AlignCenter, text);
            flagW += w + 3;
        }
    }

    if (r.width() > 24 && (m_showNames || m_showDurations)) {
        QFont f = font();
        f.setPointSizeF(7.5);
        p.setFont(f);
        const QFontMetrics fm(f);
        QRect textRect(std::max(r.left(), kHeaderW) + 5 + flagW, r.top(), r.right() - 3 - fxW - std::max(r.left(), kHeaderW) - 5 - flagW, barH);
        // Duration on the right (before "fx"), only if it fits entirely; the name takes the rest
        if (m_showDurations) {
            const QString dur = timeText(c.length());
            const int w = fm.horizontalAdvance(dur);
            if (w + 6 <= textRect.width()) {
                p.setPen(QColor(0xf0, 0xf0, 0xf0, 170));
                p.drawText(textRect, Qt::AlignVCenter | Qt::AlignRight, dur);
                textRect.setRight(textRect.right() - w - 8);
            }
        }
        if (m_showNames && textRect.width() > 4) {
            p.setPen(QColor(0xf0, 0xf0, 0xf0));
            p.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(clipLabel(m_editor->project(), c, kind), Qt::ElideRight, textRect.width()));
        }
    }

    if (!ghost && m_retimeClips.contains(c.id)) drawRetime(p, r, c);

    p.setPen(selected ? QPen(Theme::clipSelected, m_fingerPans ? 3.5 : 2) : QPen(QColor(0, 0, 0, 120), 1));
    p.drawPath(path);
    // Placeholder: dashed outline inside the border (the selection stays visible around it); the clip a Media Pool
    // file is dragged onto (drag-fill) gets a filled highlight
    if (c.slot.isSet() && !ghost) {
        const bool target = c.id == m_slotDropClip;
        if (target) p.fillPath(path, Theme::alpha(Theme::secondary, 70));
        QPen dash(Theme::secondary, target ? 2 : 1, Qt::DashLine);
        p.setPen(dash);
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(r).adjusted(2.5, 2.5, -2.5, -2.5), 2, 2);
    }
    // Changed by an AI (live connection): fades out; new = filled, edited = a strong outline only
    if (const auto mark = m_aiClips.constFind(c.id); !ghost && mark != m_aiClips.cend()) {
        if (const double left = aiStrength(mark->start); left > 0) {
            QColor glow = m_aiStyle.color;
            if (mark->added || !m_aiStyle.distinguish) {
                glow.setAlphaF(0.45 * left);
                p.fillPath(path, glow);
            }
            glow.setAlphaF(left);
            p.setPen(QPen(glow, mark->added || !m_aiStyle.distinguish ? 2 : 3));
            p.drawPath(path);
        }
    }

    // Time ranges of compositing nodes (bars at the bottom, TimelineNodes.cpp)
    if (!ghost && kind == TrackKind::Video) drawNodeBars(p, r, c);

    // Keyframe icon bottom right (like DaVinci): click opens the keyframe lane
    if (!ghost && r.width() >= 40 && r.height() >= 24 && Keys::hasKeys(c)) {
        const QRectF k = keyIconRect(r);
        const bool open = m_keyLanes.contains(c.id);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(QColor(0, 0, 0, 170), 1));
        p.setBrush(open ? Theme::primary : Theme::secondary);
        drawDiamond(p, k.center().x(), k.center().y(), k.width() / 2);
        p.setBrush(Qt::NoBrush);
        if (r.width() >= 56) drawCurveIcon(p, r, m_curves.contains(c.id));
    }

    // Fade handles (white grips at the top corners), only under the mouse (a finger: on the selected clip) resp.
    // while dragging
    const bool fading = m_drag == Drag::Fade && m_fade.clipId == c.id;
    if (!ghost && r.width() >= 24 && m_tool == Tool::Select && (fadeHandlesShown(c.id) || fading)) {
        p.setPen(QPen(QColor(0, 0, 0, 160), 1));
        p.setBrush(QColor(0xf4, 0xf4, 0xf4));
        for (auto edge : {TimelineOps::Edge::Start, TimelineOps::Edge::End})
            p.drawRoundedRect(QRectF(fadeHandleRect(r, c, edge)).adjusted(0.5, 0.5, -0.5, -0.5), 1.5, 1.5);
        if (fading) {
            const int frames = m_fade.edge == TimelineOps::Edge::Start ? c.fadeIn : c.fadeOut;
            const QRect hr = fadeHandleRect(r, c, m_fade.edge);
            p.restore();
            drawLabel(p, QPoint(hr.left(), r.top() + 14), timeText(frames));
            return;
        }
    }
    p.restore();
}

// Filmstrip like in DaVinci: tiles from the clip start, each shows the frame at its position.
// The source frames are rounded to powers of two so that images are reused when zooming.
void TimelineView::updateTrimFrames(const Timeline& preview, const TimelineOps::TrimEdit& edit, int delta, bool plainTrim)
{
    const Project* project = m_editor->project();
    TrimFrames::View v = TrimFrames::compute(
        preview, edit, delta, [project](const QString& path) { return project->mediaInfo(path); },
        [project](const Clip& c) { return project->clipName(c); });
    if (v.isNull()) { // e.g. audio-only edit: keep the normal viewer
        endTrimFrames();
        return;
    }
    v.plainTrim = plainTrim;
    if (m_trimFramesShown && v == m_trimFrames) return;
    m_trimFrames = v;
    m_trimFramesShown = true;
    emit trimFramesChanged(v);
}

void TimelineView::endTrimFrames()
{
    if (!m_trimFramesShown) return;
    m_trimFramesShown = false;
    m_trimFrames = {};
    emit trimFramesEnded();
}

QVector<QPair<double, int>> TimelineView::thumbnailTiles(TimelineOptions::Thumbnails mode, double clipX, int clipFrames,
                                                         double pxPerFrame, int tileW, double left, double right)
{
    QVector<QPair<double, int>> tiles;
    using TM = TimelineOptions::Thumbnails;
    const double framesPerTile = tileW / pxPerFrame;
    if (mode == TM::Filmstrip) {
        const int first = std::max(0, int((left - clipX) / tileW));
        const int last = int((right - clipX) / tileW);
        for (int i = first; i <= last; ++i) tiles.append({i * double(tileW), int(i * framesPerTile)});
    } else if (mode != TM::None) {
        tiles.append({0.0, 0});
        const double clipW = clipFrames * pxPerFrame;
        if (mode == TM::StartEnd && clipW >= 2 * tileW) tiles.append({clipW - tileW, clipFrames - 1});
    }
    return tiles;
}

void TimelineView::drawFilmstrip(QPainter& p, const QRect& body, const Clip& c)
{
    if (!m_cache || body.height() < 10 || m_thumbnails == TimelineOptions::Thumbnails::None) return;
    const MediaInfo* info = m_editor->project()->mediaInfo(c.mediaPath);
    const bool still = info && info->isImage;

    const int tileH = body.height();
    const int tileW = std::max(12, tileH * 16 / 9);
    const double clipX = frameToX(c.pos());
    const double framesPerTile = tileW / m_view.pxPerFrame;
    int step = 1;
    while (step * 2 <= framesPerTile) step *= 2;

    // Where tiles go (x from the clip's start, the clip frame they show): a filmstrip (default), only the first frame,
    // the first and the last (when the clip has room for both), none (Settings › Timeline, read once per paint)
    const QVector<QPair<double, int>> tiles = thumbnailTiles(m_thumbnails, clipX, c.length(), m_view.pxPerFrame, tileW,
                                                             kHeaderW, std::min(body.right(), width()));
    // Speed/speed ramp: tile shows the file frame that is played there
    const int fileLen = info ? info->length : 0;
    const std::optional<RetimeMap> map = c.isRetimed() && fileLen > 0 ? std::optional<RetimeMap>(RetimeMap(c, fileLen))
                                                                       : std::nullopt;
    const GradedThumbs::ClipGrade grade = m_cache->graded()->forClip(c); // Color page look (false = none)
    // Shown at another shape than the file's (a stretched 4:3 recording), or a still image: the file's own shape,
    // probed once and cached
    const double fileAspect = c.pictureAspect > 0 || still ? MediaAspect::of(c.mediaPath) : 0;
    // The file frames the clip shows: a tile never shows one outside them (rounded to the zoom level's grid or as the
    // key frame before it, the piece after a split at a scene cut showed the scene before the cut)
    int first = still ? 0 : c.in, last = still ? 0 : c.out;
    if (map && !still) {
        const int a = map->pictureFrame(c.freeze ? c.stillFrame() : c.in);
        const int b = map->pictureFrame(c.freeze ? c.stillFrame() : c.out);
        first = std::min(a, b);
        last = std::max(a, b);
    }
    for (const auto& [tileX, offset] : tiles) {
        if (clipX + tileX + tileW < kHeaderW || clipX + tileX > width()) continue; // out of view
        int src = still ? 0 : std::min(c.out, c.in + offset);
        if (map && !still)
            src = map->pictureFrame(c.freeze ? c.stillFrame() : src);
        QImage img = m_cache->thumbnail(c.mediaPath, std::clamp(src / step * step, first, last), step, first);
        // Not ready yet -> temporarily an image from a coarser level (of the clip's own frames)
        for (int s = step * 2; img.isNull() && s <= step * 64 && src / s * s >= first; s *= 2)
            img = m_cache->cachedThumbnail(c.mediaPath, src / s * s);
        if (img.isNull()) continue;
        if (grade) img = grade.image(img, std::min(c.length() - 1, offset) / step * step);

        const QRect target(int(clipX + tileX), body.top(), tileW, tileH);
        if (still && fileAspect > 0) {
            // A photo: the same picture on every tile, so they join into one strip only without the black bars the
            // thumbnail has around it (fitted into the project frame): its middle at the tile's shape, filling it
            const double shown = c.pictureAspect > 0 ? c.pictureAspect : fileAspect;
            QRectF from = MediaAspect::reshape(QSizeF(img.size()), fileAspect, shown).source;
            from = from.adjusted(1, 1, -1, -1) & QRectF(img.rect()); // not the scaled edge blended with the bars
            if (from.width() > 2 && from.height() > 2) {
                const double stretch = shown / (from.width() / from.height()); // shown width per thumbnail pixel
                const double want = double(tileW) / tileH;
                if (shown > want) {
                    const double w = from.height() * want / stretch;
                    from.adjust((from.width() - w) / 2, 0, -(from.width() - w) / 2, 0);
                } else {
                    const double h = from.width() * stretch / want;
                    from.adjust(0, (from.height() - h) / 2, 0, -(from.height() - h) / 2);
                }
                p.drawImage(target, img, from);
                continue;
            }
        }
        // Crop the tile's aspect ratio centered from the image
        QRectF source(img.rect());
        const double want = double(tileW) / tileH;
        if (source.width() / source.height() > want) {
            const double w = source.height() * want;
            source.adjust((source.width() - w) / 2, 0, -(source.width() - w) / 2, 0);
        } else {
            const double h = source.width() / want;
            source.adjust(0, (source.height() - h) / 2, 0, -(source.height() - h) / 2);
        }
        if (c.pictureAspect <= 0) {
            p.drawImage(target, img, source);
            continue;
        }
        // The picture where the viewer has it (the thumbnail is the file fitted into the frame), black around it
        const MediaAspect::Reshape r = MediaAspect::reshape(QSizeF(img.size()), fileAspect, c.pictureAspect);
        const double kx = target.width() / source.width(), ky = target.height() / source.height();
        const QRectF to(target.x() + (r.target.x() - source.x()) * kx, target.y() + (r.target.y() - source.y()) * ky,
                        r.target.width() * kx, r.target.height() * ky);
        p.fillRect(target, Qt::black);
        p.save();
        p.setClipRect(target, Qt::IntersectClip);
        p.drawImage(to, img, r.source);
        p.restore();
    }
}

void TimelineView::drawWaveform(QPainter& p, const QRect& body, const Clip& c,
                                const QVector<TimelineOps::TransitionSpan>& spans, const QColor& color)
{
    if (!m_cache) return;
    const auto wave = m_cache->waveform(c.mediaPath, c.audioStream, c.sourceChannels);
    if (!wave || wave->levels.isEmpty()) return;

    constexpr int N = Waveform::kBucketsPerFrame;
    // Choose a level at which only 1-2 values per pixel have to be combined
    const double bucketsPerPx = N / m_view.pxPerFrame;
    int level = 0;
    while (level + 1 < wave->levels.size() && (1 << (level + 1)) <= bucketsPerPx) ++level;
    const QVector<quint8>& lv = wave->levels[level];
    const double scale = double(N) / (1 << level); // buckets of this level per frame
    const int available = int(std::min<double>(lv.size(), std::ceil(wave->frames * scale)));
    const int clipEnd = int(std::min<double>(available, (c.out + 1) * scale));

    const bool volAnim = Keys::animated(c, AnimParam::Volume);
    if ((c.volumeDb <= kMinVolumeDb && !volAnim) || c.freeze) return; // muted (also still image) -> flat
    // Speed/speed ramp: pixel shows the file's audio that is played there
    const MediaInfo* info = m_editor->project()->mediaInfo(c.mediaPath);
    const int fileLen = info && info->length > 0 ? info->length : int(wave->frames);
    const std::optional<RetimeMap> map = c.isRetimed() ? std::optional<RetimeMap>(RetimeMap(c, fileLen)) : std::nullopt;
    // Transitions affecting this clip (crossfade/fade-in/out)
    QVector<TimelineOps::TransitionSpan> own;
    for (const auto& s : spans)
        if (s.leftId == c.id || s.rightId == c.id) own << s;
    const bool fades = c.fadeIn > 0 || c.fadeOut > 0 || !own.isEmpty();
    const double clipX = frameToX(c.pos());
    const int x0 = std::max(body.left(), kHeaderW);
    const int x1 = std::min(body.right(), width() - 1);
    // Mirrored or from the bottom, dB (-48..0) or linear: the user's choice (read at the paint's start)

    QVector<QLine> lines;
    lines.reserve(x1 - x0 + 1);
    for (int x = x0; x <= x1; ++x) {
        double f0 = c.in + (x - clipX) / m_view.pxPerFrame;
        double f1 = f0 + 1 / m_view.pxPerFrame;
        int end = clipEnd;
        if (map) {
            if (f0 >= c.out + 1) continue;
            f0 = map->fileFrameAt(f0);
            f1 = map->fileFrameAt(f1);
            if (f0 > f1) std::swap(f0, f1); // backwards
            end = available;
        }
        const int b0 = int(std::floor(f0 * scale));
        const int b1 = std::min(end, std::max(b0 + 1, int(std::ceil(f1 * scale))));
        int peak = 0;
        for (int b = std::max(0, b0); b < b1; ++b) peak = std::max<int>(peak, lv[b]);
        if (peak == 0) continue;
        // Waveform follows clip volume, fade handles and transitions (dB scale below)
        double db = volAnim ? volumeAt(c, (x + 0.5 - clipX) / m_view.pxPerFrame) : c.volumeDb;
        if (db <= kMinVolumeDb) continue;
        if (fades) {
            const double t = (x + 0.5 - clipX) / m_view.pxPerFrame; // center of the pixel, from the clip start
            double g = TimelineOps::audioFadeGain(c, t);
            for (const auto& s : own) g *= TimelineOps::audioTransitionGain(s, c.id, c.start + t);
            if (g <= 0.001) continue;
            db += 20.0 * std::log10(g);
        }
        const double v = TimelineOptions::waveHeight(peak, db, m_waveScale);
        if (v <= 0) continue;
        lines << TimelineOptions::waveLine(x, v, body, m_waveShape);
    }
    // Default light green; with own track color a light tone of it
    QColor pen(0xc8, 0xf0, 0xcf, 210);
    if (color.isValid()) pen = QColor::fromHsvF(color.hsvHueF(), color.hsvSaturationF() * 0.25f, 0.94, 210 / 255.0);
    p.setPen(pen);
    p.drawLines(lines);
}

void TimelineView::drawHeaders(QPainter& p)
{
    const Timeline& tl = m_editor->project()->timeline();
    p.save();
    p.setClipRect(0, kRulerH, kHeaderW, height() - kRulerH);
    p.fillRect(QRect(0, kRulerH, kHeaderW, height() - kRulerH), Theme::window);
    // The tracks a move drag will make above the top one (m_dragNewVideo): a header saying so
    if (m_dragNewVideo > 0 && !tl.video.isEmpty())
        if (const auto top = rowFor({TrackKind::Video, int(tl.video.size()) - 1}))
            for (int k = 1; k <= m_dragNewVideo; ++k) {
                const QRect r(0, top->y - k * top->h, kHeaderW - 1, top->h - 1);
                p.fillRect(r, QColor(Theme::primary.red(), Theme::primary.green(), Theme::primary.blue(), 40));
                p.setPen(Theme::text);
                p.drawText(r.adjusted(10, 0, -6, 0), Qt::AlignLeft | Qt::AlignVCenter,
                           T("V%1 (neu)").arg(int(tl.video.size()) + k));
            }
    for (const Row& row : rows()) {
        const Track& t = tl.track(row.ref);
        const QRect r(0, row.y, kHeaderW - 1, row.h - 1);
        p.fillRect(r, Theme::trackHeader);
        // colored tag on the left as in DaVinci (track color)
        const QColor col = trackColor(t);
        p.fillRect(QRect(0, row.y, 3, row.h - 1),
                   col.isValid() ? col : row.ref.kind == TrackKind::Video ? Theme::videoClip : Theme::audioClip);
        // Label in the box, next to it the name (like DaVinci "V1  Video 1")
        QFont f = font();
        f.setBold(true);
        f.setPointSizeF(8);
        p.setFont(f);
        // Target track for F9/F10 … (DaVinci Destination Control): box outlined in orange (not filled, as in
        // DaVinci), click selects the track
        const QRect shortBox = shortNameRect(row);
        const bool target = row.ref.index == (row.ref.kind == TrackKind::Video ? m_editor->targetVideoTrack()
                                                                                 : m_editor->targetAudioTrack());
        p.setBrush(Qt::NoBrush);
        p.setPen(target ? Theme::primary : Theme::textFaint);
        p.drawRect(shortBox.adjusted(0, 0, -1, -1));
        p.setPen(Theme::text);
        p.drawText(shortBox, Qt::AlignCenter, trackShortName(row.ref));
        const bool compact = compactHeaders(); // phone: short name, eye/mute, small marks; the rest in the menu
        if (!compact && !(m_nameEdit && m_nameEdit->isVisible() && m_nameRef == row.ref)) {
            f.setBold(false);
            f.setPointSizeF(8.5);
            p.setFont(f);
            const QRect nr = nameRect(row);
            p.drawText(nr, Qt::AlignVCenter | Qt::AlignLeft,
                       QFontMetrics(f).elidedText(trackDisplayName(t, row.ref), Qt::ElideRight, nr.width()));
        }
        f.setBold(false);
        f.setPointSizeF(7.5);
        p.setFont(f);
        p.setPen(Theme::textDim);
        if (!compact)
            p.drawText(r.adjusted(10, 0, -6, -6), Qt::AlignBottom | Qt::AlignLeft,
                       (t.clips.size() == 1 ? T("1 Clip") : T("%1 Clips").arg(t.clips.size())));

        // Button: video = eye (hide), audio = M (mute)
        const QRect b = headerButton(row);
        const bool active = row.ref.kind == TrackKind::Video ? t.hidden : t.muted;
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        const QColor on = row.ref.kind == TrackKind::Video ? Theme::primary : Theme::warning;
        p.setBrush(active ? on : Theme::control);
        p.drawRoundedRect(b, 3, 3);
        p.setPen(active ? Theme::readableOn(on) : Theme::text);
        f.setBold(true);
        p.setFont(f);
        p.drawText(b, Qt::AlignCenter, row.ref.kind == TrackKind::Video ? (t.hidden ? "⊘" : "◉") : "M");
        if (compact) { // only what is on: locked, armed for a voice-over (small, below)
            const QRect mark(6, row.y + 28, 18, 14);
            if (t.locked && mark.bottom() < row.y + row.h) drawLock(p, mark, Theme::primary);
            if (row.ref.kind == TrackKind::Audio && row.ref.index == m_armedTrack && mark.bottom() < row.y + row.h)
                drawMic(p, mark.translated(22, 0), Theme::recording);
            p.setRenderHint(QPainter::Antialiasing, false);
            continue;
        }
        // Lock: locked = bright on orange
        const QRect lb = lockButton(row);
        p.setPen(Qt::NoPen);
        p.setBrush(t.locked ? Theme::primary : Theme::control);
        p.drawRoundedRect(lb, 3, 3);
        drawLock(p, lb, t.locked ? Theme::onPrimary : Theme::textDim);
        // Voice-over mic: armed = red; while it records the lit one is the track that records. Armed: the input
        // level as a thin meter at the bottom right
        if (row.ref.kind == TrackKind::Audio) {
            const QRect mb = micButton(row);
            const bool armed = row.ref.index == m_armedTrack;
            p.setPen(Qt::NoPen);
            p.setBrush(armed ? Theme::recording : Theme::control);
            p.drawRoundedRect(mb, 3, 3);
            drawMic(p, mb, armed ? Theme::readableOn(Theme::recording) : Theme::textDim);
            if (armed) {
                const QRect meter(mb.left(), row.y + row.h - 12, kHeaderW - 10 - mb.left(), 5);
                if (meter.top() > mb.bottom() + 2) {
                    p.setRenderHint(QPainter::Antialiasing, false);
                    p.fillRect(meter, Theme::well);
                    constexpr float floor = -60.f;
                    const double level = std::clamp((m_inputDb - floor) / -floor, 0.f, 1.f);
                    const QColor c = m_inputDb > -3.f ? Theme::meterHigh : m_inputDb > -12.f ? Theme::meterMid : Theme::meterLow;
                    p.fillRect(QRectF(meter.left(), meter.top(), level * meter.width(), meter.height()), c);
                }
            }
        }
        p.setRenderHint(QPainter::Antialiasing, false);
    }
    // A take that gets a new track: that track's header as a ghost below the others
    if (m_liveTake) {
        const Timeline& now = m_editor->project()->timeline();
        if (const auto row = liveTakeRow(); row && m_liveTrack >= now.audio.size()) {
            const QRect r(0, row->y, kHeaderW - 1, row->h - 1);
            p.fillRect(r, Theme::alpha(Theme::recording, 40));
            p.setPen(QPen(Theme::recording, 1, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawRect(r.adjusted(0, 0, -1, -1));
            QFont f = font();
            f.setPointSizeF(8.5);
            p.setFont(f);
            p.setPen(Theme::text);
            p.drawText(r.adjusted(10, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                       trackShortName({TrackKind::Audio, m_liveTrack}) + "  " + T("Neue Spur"));
        }
    }
    p.restore();
}

std::optional<TimelineView::Row> TimelineView::liveTakeRow() const
{
    if (!m_liveTake || m_liveTrack < 0) return std::nullopt;
    if (auto r = rowFor({TrackKind::Audio, m_liveTrack})) return r;
    const auto all = rows();
    if (all.isEmpty()) return std::nullopt;
    const Row& last = all.last();
    const int missing = std::max(0, m_liveTrack - int(m_editor->project()->timeline().audio.size()));
    return Row{{TrackKind::Audio, m_liveTrack}, last.y + last.h + missing * audioRowHeight(),
               audioRowHeight()};
}

// The take while it is recorded: a red clip from the playhead to where the input has got, its waveform from the
// blocks that came in (Voiceover::LiveTake)
void TimelineView::drawLiveTake(QPainter& p)
{
    const auto row = liveTakeRow();
    if (!row || m_liveTake->lengthFrames() <= 0) return;
    const double from = m_liveTake->start(), end = m_liveTake->end();
    const int x0 = int(frameToX(from)), x1 = std::max(x0 + 1, int(frameToX(end)));
    if (x1 < kHeaderW || x0 > width()) return;
    const QRect r(QPoint(x0, row->y + 1), QPoint(x1 - 1, row->y + row->h - row->lane - 3));
    p.save();
    p.setClipRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH);
    p.fillRect(r, Theme::alpha(Theme::recording, 170));
    p.setPen(QPen(Theme::recording, 1));
    p.setBrush(Qt::NoBrush);
    p.drawRect(r.adjusted(0, 0, -1, -1));
    // Waveform: one line per pixel column, the loudest block in it
    const int top = r.top() + 14, bottom = r.bottom() - 2;
    const int mid = (top + bottom) / 2, half = std::max(1, (bottom - top) / 2);
    QVector<QLine> lines;
    const int c0 = std::max(r.left(), kHeaderW), c1 = std::min(r.right(), width());
    for (int x = c0; x <= c1; ++x) {
        const float v = m_liveTake->peak(std::max(from, xToFrame(x)), std::min(end, xToFrame(x + 1)));
        if (v <= 0) continue;
        const int h = std::max(1, int(std::sqrt(v) * half)); // like a level meter: quiet speech stays visible
        lines << QLine(x, mid - h, x, mid + h);
    }
    p.setPen(Theme::alpha(Theme::readableOn(Theme::recording), 220));
    p.drawLines(lines);
    QFont f = font();
    f.setPointSizeF(7.5);
    f.setBold(true);
    p.setFont(f);
    p.drawText(QRect(std::max(r.left(), kHeaderW) + 4, r.top() + 1, std::max(0, r.width() - 6), 13),
               Qt::AlignLeft | Qt::AlignVCenter, "● " + T("Aufnahme"));
    p.restore();
}

void TimelineView::drawLabel(QPainter& p, const QPoint& topLeft, const QString& text)
{
    QFont f = font();
    f.setPointSizeF(8);
    p.setFont(f);
    const QRect box = QFontMetrics(f).boundingRect(text).adjusted(-5, -3, 5, 3);
    const QRect placed = box.translated(topLeft.x() - box.left(), topLeft.y() - box.top());
    p.fillRect(placed, Theme::alpha(Theme::well, 225));
    p.setPen(Theme::text);
    p.drawText(placed, Qt::AlignCenter, text);
}

void TimelineView::drawTrackDrop(QPainter& p)
{
    if (m_drag != Drag::TrackMove) return;
    // Orange area follows the mouse and marks the target track (without insertion line)
    const auto row = rowFor({m_trackDragRef.kind, m_trackDropTo >= 0 ? m_trackDropTo : m_trackDragRef.index});
    if (!row) return;
    p.save();
    p.setClipRect(0, kRulerH, width(), height() - kRulerH);
    p.fillRect(QRect(0, row->y, width(), row->h), Theme::alpha(Theme::primary, 40));
    p.restore();
}

void TimelineView::drawRubber(QPainter& p)
{
    if (m_drag != Drag::Rubber) return;
    const QRect r = QRect(m_pressPos, m_rubberPos).normalized();
    if (r.width() < kDragStartPx && r.height() < kDragStartPx) return;
    p.save();
    p.setClipRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH);
    p.setPen(QPen(Theme::primary, 1));
    p.setBrush(Theme::alpha(Theme::primary, 35));
    p.drawRect(r.adjusted(0, 0, -1, -1));
    p.restore();
}

void TimelineView::drawPlayhead(QPainter& p)
{
    if (m_center) {
        // A thin line in the text color, fixed in the lanes' middle; at the ruler's left the time "00:07 / 00:32"
        const int x = int(std::lround(frameToX(m_playhead)));
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(Theme::text, 2, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(x, kRulerH - 6, x, height() - 2);
        const int fps = std::max(1, m_editor->project()->fps());
        const auto mmss = [fps](int f) {
            const int sec = std::max(0, f) / fps;
            return QString("%1:%2").arg(sec / 60, 2, 10, QChar('0')).arg(sec % 60, 2, 10, QChar('0'));
        };
        const QString now = mmss(m_playhead), total = " / " + mmss(TimelineOps::endFrame(m_editor->project()->timeline()));
        QFont f = font();
        f.setPixelSize(11);
        f.setBold(true);
        const QFontMetrics fm(f);
        QFont g = f;
        g.setBold(false);
        const int w = fm.horizontalAdvance(now) + QFontMetrics(g).horizontalAdvance(total) + 12;
        const QRect box(kHeaderW, 0, w, kRulerH - 1);
        p.fillRect(box, Theme::ruler);
        p.setFont(f);
        p.setPen(Theme::text);
        p.drawText(box.adjusted(6, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, now);
        p.setFont(g);
        p.setPen(Theme::textDim);
        p.drawText(box.adjusted(6 + fm.horizontalAdvance(now), 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, total);
        return;
    }
    const int x = int(frameToX(m_playhead));
    if (x < kHeaderW || x > width()) return;
    p.setPen(QPen(Theme::playhead, 1));
    p.drawLine(x, kRulerH - 8, x, height());
    // handle in the ruler
    QPolygon handle;
    handle << QPoint(x - 6, kRulerH - 14) << QPoint(x + 6, kRulerH - 14) << QPoint(x + 6, kRulerH - 8)
           << QPoint(x, kRulerH - 2) << QPoint(x - 6, kRulerH - 8);
    p.setRenderHint(QPainter::Antialiasing);
    p.setBrush(Theme::playhead);
    p.setPen(Qt::NoPen);
    p.drawPolygon(handle);
}

// Clips an AI deleted: a hatched, dashed "ghost" at the old place that fades out (inside the track area clip)
void TimelineView::drawAiGhosts(QPainter& p)
{
    for (const AiGhostMark& g : std::as_const(m_aiGhosts)) {
        const double left = aiStrength(g.start);
        const auto row = rowFor(g.ghost.track);
        if (left <= 0 || !row) continue;
        const QRect r(QPoint(int(frameToX(g.ghost.start)), row->y + 1),
                      QPoint(int(frameToX(g.ghost.end)) - 1, row->y + row->h - row->lane - 3));
        if (r.right() < kHeaderW || r.left() > width()) continue;
        QColor c = m_aiStyle.color;
        c.setAlphaF(0.5 * left);
        p.fillRect(r, QBrush(c, Qt::BDiagPattern));
        c.setAlphaF(left);
        p.setPen(QPen(c, 2, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRect(r.adjusted(1, 1, -1, -1));
    }
}

// Lit changes outside the visible area: a small triangle at the edge pointing there (the view does not move)
void TimelineView::drawAiArrows(QPainter& p)
{
    const QVector<AiArrow> arrows = aiArrows();
    if (arrows.isEmpty()) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    for (const AiArrow& a : arrows) {
        const QPointF c = a.at;
        constexpr double s = 7; // half size
        QPolygonF tri;
        switch (a.edge) {
        case Qt::LeftEdge: tri << c + QPointF(-s, 0) << c + QPointF(s, -s) << c + QPointF(s, s); break;
        case Qt::RightEdge: tri << c + QPointF(s, 0) << c + QPointF(-s, -s) << c + QPointF(-s, s); break;
        case Qt::TopEdge: tri << c + QPointF(0, -s) << c + QPointF(-s, s) << c + QPointF(s, s); break;
        case Qt::BottomEdge: tri << c + QPointF(0, s) << c + QPointF(-s, -s) << c + QPointF(s, -s); break;
        }
        QColor fill = m_aiStyle.color;
        fill.setAlphaF(std::max(0.25, a.strength));
        p.setPen(QPen(QColor(0, 0, 0, int(160 * a.strength)), 1));
        p.setBrush(fill);
        p.drawPolygon(tri);
    }
    p.restore();
}

// Track automation line on an audio lane (display only, colour language of the Studio page: Theme::secondary).
// Volume: only with a volume curve, on the clips' volume scale. Pan: a faint centre line, the pan heard (knob + curve)
// with top = right, bottom = left; without a pan curve the knob as a dashed line (like the Studio page's flat line).
void TimelineView::drawTrackAutomation(QPainter& p, const Row& row, const Track& track)
{
    const AutoTarget target = autoShown(row.ref.index);
    const AutoCurve& curve = track.automation(target);
    if (target == AutoTarget::Volume && curve.isEmpty()) return;
    const QRect body(kHeaderW, row.y + 1 + kClipBarH, width() - kHeaderW, row.h - row.lane - 4 - kClipBarH);
    const auto yOf = [&](double v) {
        return target == AutoTarget::Pan ? double(panLineY(body, v)) : double(volumeLineY(body, v));
    };
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    if (target == AutoTarget::Pan) {
        const int mid = panLineY(body, 0);
        p.setPen(QPen(Theme::alpha(Theme::secondary, 70), 1, Qt::DotLine));
        p.drawLine(QPointF(kHeaderW, mid + 0.5), QPointF(width(), mid + 0.5));
    }
    QPolygonF line;
    for (int x = kHeaderW; x < width(); x += 2)
        line << QPointF(x, yOf(Automation::heardAt(track, target, std::max(0.0, xToFrame(x)))));
    if (curve.isEmpty()) p.setPen(QPen(Theme::alpha(Theme::secondary, 140), 1.0, Qt::DashLine));
    else p.setPen(QPen(Theme::alpha(Theme::secondary, 200), 1.2));
    p.drawPolyline(line);
    p.restore();
}

// Phones: the selected clip framed in the text color with a trim handle at each end (a finger's width to grab)
void TimelineView::drawTouchSelection(QPainter& p)
{
    if (!m_fingerPans || !m_holdToMove || m_reorder.on) return;
    const QSet<int> sel = m_editor->selection()->ids();
    if (sel.isEmpty()) return;
    const Timeline& tl = m_editor->project()->timeline();
    p.save();
    p.setClipRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH);
    p.setRenderHint(QPainter::Antialiasing);
    for (const Row& row : rows())
        for (const Clip& c : tl.track(row.ref).clips) {
            if (!sel.contains(c.id)) continue;
            const QRect r = clipRect(row, c);
            if (r.right() < kHeaderW || r.left() > width()) continue;
            p.setPen(QPen(Theme::text, 2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(r).adjusted(1, 1, -1, -1), 3, 3);
            const int hw = 12;
            for (const QRect h : {QRect(r.left(), r.top(), hw, r.height()), QRect(r.right() - hw + 1, r.top(), hw, r.height())}) {
                p.setPen(Qt::NoPen);
                p.setBrush(Theme::text);
                p.drawRoundedRect(h, 3, 3);
                p.setPen(QPen(Theme::window, 2, Qt::SolidLine, Qt::RoundCap));
                const int cx = h.center().x(), half = std::min(8, h.height() / 4);
                p.drawLine(cx, h.center().y() - half, cx, h.center().y() + half);
            }
        }
    p.restore();
}

// The magnetic main track while a clip is held: its clips as small pictures in a row, the held one under the finger,
// the others making room where it would land
void TimelineView::drawReorder(QPainter& p)
{
    if (!m_reorder.on) return;
    const auto row = rowFor({TrackKind::Video, 0});
    if (!row) return;
    const Timeline& tl = m_editor->project()->timeline();
    p.save();
    const QRect lane(kHeaderW, row->y, width() - kHeaderW, row->h - row->lane);
    p.setClipRect(lane);
    p.fillRect(lane, Theme::trackBg);
    p.setRenderHint(QPainter::Antialiasing);
    const int tw = m_reorder.tw, th = std::max(20, lane.height() - 10), gap = 4;
    const auto tile = [&](const Clip& c, double x, bool held) {
        const QRectF r(x, lane.top() + (lane.height() - th) / 2.0, tw, th);
        QImage img = m_cache ? m_cache->cachedThumbnail(c.mediaPath, c.in) : QImage();
        if (img.isNull() && m_cache) img = m_cache->thumbnail(c.mediaPath, c.in, 1);
        QPainterPath clip;
        clip.addRoundedRect(r, 4, 4);
        p.save();
        p.setClipPath(clip, Qt::IntersectClip);
        p.fillRect(r, clipColor(m_editor->project(), c, &tl.video[0]));
        if (!img.isNull()) {
            const QSize s = img.size().scaled(r.size().toSize(), Qt::KeepAspectRatioByExpanding);
            p.drawImage(QRectF(r.center().x() - s.width() / 2.0, r.center().y() - s.height() / 2.0, s.width(), s.height()), img);
        }
        p.restore();
        if (held) {
            p.setPen(QPen(Theme::text, 2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(r.adjusted(-1, -1, 1, 1), 4, 4);
        }
    };
    int slot = 0;
    for (int id : m_reorder.order) {
        if (id == m_reorder.id) continue;
        if (slot == m_reorder.to) ++slot; // the room where the held one lands
        if (const Clip* c = TimelineOps::findClip(tl, id)) tile(*c, m_reorder.base + slot * (tw + gap), false);
        ++slot;
    }
    if (const Clip* c = TimelineOps::findClip(tl, m_reorder.id)) tile(*c, m_reorder.fingerX - tw / 2.0, true);
    p.restore();
}
