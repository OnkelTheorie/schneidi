// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/timeline/TimelineView.h"
#include "ui/timeline/TimelineOptions.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/EffectFolders.h"
#include "core/I18n.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "engine/MediaCache.h"
#include "ui/EffectsLibrary.h"
#include "ui/MediaPool.h"
#include "ui/Viewer.h"
#include "ui/touch/Touch.h"
#include "ui/touch/TouchGestures.h"

#include <QDragEnterEvent>
#include <QFileInfo>
#include <QLineEdit>
#include <QMimeData>
#include <QMouseEvent>
#include <QUrl>

#include <chrono>
#include <QContextMenuEvent>
#include <QCursor>
#include <QHash>
#include <QInputDialog>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QDateTime>
#include <QApplication>
#include <QTimer>
#include <QToolButton>
#include <QWheelEvent>
#include <array>
#include <tuple>
#include <cmath>
#include "ui/timeline/TimelineViewDetail.h"

using namespace TimelineViewDetail;

void TimelineView::markAiChanges(const AiMarks& marks)
{
    if (!m_aiStyle.on) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (int id : marks.added) m_aiClips.insert(id, {now, true});
    for (int id : marks.changed) m_aiClips.insert(id, {now, false});
    for (const AiMarks::Ghost& g : marks.removed) m_aiGhosts << AiGhostMark{g, now};
    if (aiMarkCount()) m_aiTimer->start();
    update();
}

void TimelineView::setAiMarkStyle(const AiMarkStyle& style)
{
    m_aiStyle = style;
    m_aiStyle.durationMs = std::max(1, style.durationMs);
    if (!style.on) {
        m_aiClips.clear();
        m_aiGhosts.clear();
    }
    update();
}

double TimelineView::aiStrength(qint64 start) const
{
    return std::clamp(1.0 - double(QDateTime::currentMSecsSinceEpoch() - start) / m_aiStyle.durationMs, 0.0, 1.0);
}

QVector<TimelineView::AiArrow> TimelineView::aiArrows() const
{
    const Timeline& tl = m_editor->project()->timeline();
    const QRect view(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH);
    QVector<AiArrow> out;
    const auto add = [&](const QRect& r, double strength) {
        if (strength <= 0 || r.intersects(view)) return;
        Qt::Edge edge = r.right() < view.left() ? Qt::LeftEdge
                        : r.left() > view.right() ? Qt::RightEdge
                        : r.bottom() < view.top() ? Qt::TopEdge
                                                  : Qt::BottomEdge;
        // 7 px in from the edges; a view narrower than 14 px: its middle (std::clamp needs lo <= hi)
        const auto inside = [](int v, int lo, int hi) { return lo <= hi ? std::clamp(v, lo, hi) : (lo + hi) / 2; };
        const QPoint at(inside(r.center().x(), view.left() + 7, view.right() - 7),
                        inside(r.center().y(), view.top() + 7, view.bottom() - 7));
        for (AiArrow& a : out) // one arrow per spot
            if (a.edge == edge && (a.at - at).manhattanLength() < 10) {
                a.strength = std::max(a.strength, strength);
                return;
            }
        out << AiArrow{at, edge, strength};
    };
    for (auto it = m_aiClips.begin(); it != m_aiClips.end(); ++it) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(tl, it.key(), &ref);
        const auto row = c ? rowFor(ref) : std::nullopt;
        if (row) add(clipRect(*row, *c), aiStrength(it->start));
    }
    for (const AiGhostMark& g : m_aiGhosts)
        if (const auto row = rowFor(g.ghost.track))
            add(QRect(QPoint(int(frameToX(g.ghost.start)), row->y + 1),
                      QPoint(int(frameToX(g.ghost.end)) - 1, row->y + row->h - row->lane - 3)),
                aiStrength(g.start));
    return out;
}

void TimelineView::revealRange(int from, int to, std::optional<TrackRef> track)
{
    const double x0 = frameToX(from), x1 = frameToX(std::max(from + 1, to));
    if (x1 < kHeaderW || x0 > width()) // keep the zoom, the range a bit right of the left edge
        setLeftFrame(from - visibleFrames() * 0.1);
    if (!track) return;
    if (const auto row = rowFor(*track); row && (row->y < kRulerH || row->y + row->h > height()))
        setScrollY(m_view.scrollY + row->y - kRulerH - (viewportHeight() - row->h) / 2);
}

TimelineView::TimelineView(Editor* editor, QWidget* parent) : QWidget(parent), m_editor(editor)
{
    setMouseTracking(true);
    setAcceptDrops(true);
    setMinimumHeight(160);
    setFocusPolicy(Qt::ClickFocus);
    // Fingers: one = the mouse code below (larger grab zones), two = pinch zoom + scroll, long press = context menu
    if (Touch::modeActive()) { // touch mode: rows a finger hits (the wheel and a pinch on the headers still change them)
        m_view.videoTrackHeight = 84;
        m_view.audioTrackHeight = 68;
    }
    auto* touch = m_gestures = new TouchGestures(this);
    touch->onPinch = [this](const QPointF& from, const QPointF& to, double scale) { pinchView(from, to, scale); };
    touch->onPinchEnd = [this] {
        const bool heights = m_pinch == Pinch::AudioHeight || m_pinch == Pinch::VideoHeight;
        m_pinch = Pinch::None;
        if (heights) emit trackHeightsChanged();
    };
    touch->onCancel = [this] { cancelTouchDrag(); };
    touch->setMomentum(TouchGestures::Momentum::Low); // (setMomentum: the setting)
    touch->setAxisLock(true);                         // a sideways swipe moves along the time only
    m_aiTimer = new QTimer(this);
    m_aiTimer->setInterval(40);
    connect(m_aiTimer, &QTimer::timeout, this, [this] {
        for (auto it = m_aiClips.begin(); it != m_aiClips.end();)
            it = aiStrength(it->start) <= 0 ? m_aiClips.erase(it) : std::next(it);
        m_aiGhosts.removeIf([this](const AiGhostMark& g) { return aiStrength(g.start) <= 0; });
        if (!aiMarkCount()) m_aiTimer->stop();
        update();
    });
    m_autoScroll = new QTimer(this);
    m_autoScroll->setInterval(30);
    connect(m_autoScroll, &QTimer::timeout, this, &TimelineView::autoScrollStep);

    // Project changed -> just redraw. The ViewState stays untouched (core rule).
    connect(editor->project(), &Project::timelineChanged, this, [this] {
        // Trim preview is based on the old timeline (different track count possible, e.g. Ctrl+Z while dragging):
        // discard, the next mouse move recomputes it
        m_trimPreview.reset();
        update();
        emit viewChanged(); // only so that the scrollbar may get more room
    });
    // Any other selection (clips, edit points, keyframes) drops a picked gap: Delete then means that
    connect(editor->selection(), &Selection::changed, this, [this] {
        if (m_gap.on && !m_pickingGap) m_gap = {};
        update();
    });
    // The timeline changed (an undo, an AI edit): the gap stays picked only while it is still exactly there (locking
    // another track, as the refusal note suggests, keeps it); another timeline or project drops it
    connect(editor->project(), &Project::timelineChanged, this, [this] {
        if (!m_gap.on) return;
        const GapPick now = gapAt(m_gap.ref, m_gap.from);
        if (!now.on || now.from != m_gap.from || now.to != m_gap.to) m_gap = {};
        update();
    });
    for (auto signal : {&Project::currentSequenceChanged, &Project::loaded})
        connect(editor->project(), signal, this, [this] { m_gap = {}; });
    // An empty start (the first clip not at 0, e.g. after an import or a cut at the front): a button on it closes it
    m_leadGapBtn = new QToolButton(this);
    m_leadGapBtn->setObjectName("timeline_close_lead_gap");
    m_leadGapBtn->setText(T("Lücke schließen"));
    m_leadGapBtn->setToolTip(T("Am Anfang der Timeline ist nichts – das Video wäre dort schwarz. Klick: alles rückt an den Anfang"));
    m_leadGapBtn->setCursor(Qt::PointingHandCursor);
    m_leadGapBtn->hide();
    connect(m_leadGapBtn, &QToolButton::clicked, this, [this] { closeLeadGap(); });
    connect(this, &TimelineView::viewChanged, this, &TimelineView::updateLeadGap);
    connect(editor, &Editor::targetTracksChanged, this, qOverload<>(&QWidget::update));
    // Clip color/flags changed in the Media Pool -> redraw clips
    connect(editor->project(), &Project::poolChanged, this, qOverload<>(&QWidget::update));
}

void TimelineView::setMediaCache(MediaCache* cache)
{
    m_cache = cache;
    // New images/waveforms ready -> redraw (Qt merges several update() calls)
    connect(cache, &MediaCache::updated, this, qOverload<>(&QWidget::update));
}

// ---------- Geometry ----------

double TimelineView::frameToX(double frame) const
{
    return kHeaderW + (frame - m_view.leftFrame) * m_view.pxPerFrame;
}

double TimelineView::xToFrame(double x) const
{
    return m_view.leftFrame + (x - kHeaderW) / m_view.pxPerFrame;
}

int TimelineView::visibleFrames() const
{
    return int(std::ceil((width() - kHeaderW) / m_view.pxPerFrame));
}

int TimelineView::scrollRangeFrames() const
{
    // There is always room behind the last clip, and the range never gets smaller
    // than the current position -> nothing gets pushed back.
    const int vis = visibleFrames();
    const int end = TimelineOps::endFrame(m_editor->project()->timeline());
    return std::max(end, int(m_view.leftFrame) + vis) + vis * 2;
}

int TimelineView::contentHeight() const
{
    // from the rows, so that expanded keyframe lanes count too
    const auto all = rows();
    if (all.isEmpty()) return 0;
    return all.last().y + all.last().h - (kRulerH - m_view.scrollY);
}

QVector<TimelineView::Row> TimelineView::rows() const
{
    const Timeline& tl = m_editor->project()->timeline();
    QVector<Row> out;
    int y = kRulerH - m_view.scrollY + subtitlesHeight(); // subtitle tracks lie above
    y += m_dragNewVideo * m_view.videoTrackHeight;          // room for the tracks a move drag would make
    // Track gets taller while a clip on it has its keyframe lane resp. curve editor expanded
    auto row = [&](TrackRef ref, int y, int h) {
        Row r{ref, y, h};
        for (const Clip& c : tl.track(ref).clips) {
            if (m_keyLanes.contains(c.id) && Keys::hasKeys(c)) r.keyLane = kLaneH;
            if (curveParam(c)) r.curve = kCurveH;
        }
        r.lane = r.keyLane + r.curve;
        r.h += r.lane;
        return r;
    };
    for (int i = tl.video.size() - 1; i >= 0; --i) { // V1 at the bottom, like in DaVinci
        out << row({TrackKind::Video, i}, y, m_view.videoTrackHeight);
        y += out.last().h;
    }
    y += kSeparator;
    const int audioH = audioRowHeight();
    for (int i = 0; i < tl.audio.size(); ++i) {
        out << row({TrackKind::Audio, i}, y, audioH);
        y += out.last().h;
    }
    return out;
}

void TimelineView::setTrackHeights(int video, int audio)
{
    m_view.videoTrackHeight = video;
    m_view.audioTrackHeight = audio;
    setScrollY(m_view.scrollY); // (heights changed: scroll range, redraw)
}

void TimelineView::setFitAudioRows(bool on)
{
    if (m_fitAudio == on) return;
    m_fitAudio = on;
    setScrollY(m_view.scrollY); // (heights changed: scroll range, redraw)
}

void TimelineView::setFitAudioLanes(int lanes)
{
    lanes = std::max(0, lanes);
    if (m_fitLanes == lanes) return;
    m_fitLanes = lanes;
    if (m_fitAudio) setScrollY(m_view.scrollY); // (heights changed: scroll range, redraw)
}

int TimelineView::mainTrackBottom() const
{
    if (const auto r = rowFor({TrackKind::Video, 0})) return std::max(kRulerH, r->y + r->h);
    return kRulerH;
}

int TimelineView::heightFor(int audioRows) const
{
    const Timeline& tl = m_editor->project()->timeline();
    const int audio = std::min(audioRows, int(tl.audio.size()));
    return kRulerH + subtitlesHeight() + int(tl.video.size()) * m_view.videoTrackHeight + kSeparator
           + audio * audioRowHeight() + 2;
}

int TimelineView::audioRowHeight() const
{
    const Timeline& tl = m_editor->project()->timeline();
    const int n = int(tl.audio.size());
    if (!m_fitAudio || n <= 2) return m_view.audioTrackHeight;
    const int lanes = m_fitLanes > 0 ? m_fitLanes : viewportHeight();
    const int share = (lanes - subtitlesHeight()) / 2 / n;
    return std::clamp(share, kFitAudioMin, std::max(kFitAudioMin, m_view.audioTrackHeight));
}

std::optional<TimelineView::Row> TimelineView::rowAt(int y) const
{
    for (const Row& r : rows())
        if (y >= r.y && y < r.y + r.h) return r;
    return std::nullopt;
}

std::optional<TimelineView::Row> TimelineView::rowFor(TrackRef ref) const
{
    for (const Row& r : rows())
        if (r.ref == ref) return r;
    return std::nullopt;
}

int TimelineView::clipAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return 0;
    const auto row = rowAt(pos.y());
    if (!row || isLocked(*row)) return 0;
    const double f = xToFrame(pos.x());
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips)
        if (f >= c.start && f < c.end()) return c.id;
    return 0;
}

// Edge under the mouse (only inside the clip, like in DaVinci). With narrow clips
// the grab area gets smaller so that the clip can still be moved.
std::optional<TimelineView::EdgeHit> TimelineView::edgeAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (!row || isLocked(*row)) return std::nullopt;
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips) {
        const double x1 = frameToX(c.pos()), x2 = frameToX(c.endPos());
        if (pos.x() < x1 || pos.x() >= x2) continue;
        const double grab = std::min<double>(edgeGrabPx(), (x2 - x1) / 3);
        if (pos.x() < x1 + grab) return EdgeHit{c.id, TimelineOps::Edge::Start};
        if (pos.x() >= x2 - grab) return EdgeHit{c.id, TimelineOps::Edge::End};
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<TimelineView::TrimHit> TimelineView::trimHitAt(const QPoint& pos) const
{
    using TimelineOps::Edge;
    using TimelineOps::TrimKind;
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (!row || isLocked(*row)) return std::nullopt;
    const auto& clips = m_editor->project()->timeline().track(row->ref).clips;
    for (int i = 0; i < clips.size(); ++i) {
        const Clip& c = clips[i];
        const QRect r = clipRect(*row, c);
        const double x1 = frameToX(c.pos()), x2 = frameToX(c.endPos());
        if (pos.x() < x1 || pos.x() >= x2 || pos.y() > r.bottom()) continue;
        // Slip/Slide tool: anywhere on the clip, edges and cuts included
        if (m_tool == Tool::Slip || m_tool == Tool::Slide)
            return TrimHit{m_tool == Tool::Slip ? TrimKind::Slip : TrimKind::Slide, c.id, Edge::End};
        // exactly at the cut of two adjacent clips: Roll
        const bool prevAdj = i > 0 && clips[i - 1].end() == c.start;
        const bool nextAdj = i + 1 < clips.size() && clips[i + 1].start == c.end();
        if (prevAdj && pos.x() < x1 + kRollPx) return TrimHit{TrimKind::Roll, c.id, Edge::Start};
        if (nextAdj && pos.x() >= x2 - kRollPx) return TrimHit{TrimKind::Roll, c.id, Edge::End};
        const double grab = std::min<double>(edgeGrabPx() + (prevAdj || nextAdj ? kRollPx : 0), (x2 - x1) / 3);
        if (pos.x() < x1 + grab) return TrimHit{TrimKind::Ripple, c.id, Edge::Start};
        if (pos.x() >= x2 - grab) return TrimHit{TrimKind::Ripple, c.id, Edge::End};
        const bool bar = pos.y() < r.top() + std::min(kClipBarH, r.height() / 2);
        return TrimHit{bar ? TrimKind::Slide : TrimKind::Slip, c.id, Edge::End};
    }
    // just left of a cut (mouse over the end of the left clip) is already captured above;
    // only empty space remains here
    return std::nullopt;
}

QRect TimelineView::clipArea(int clipId) const
{
    const Timeline& tl = m_editor->project()->timeline();
    for (const Row& row : rows()) {
        if (row.ref.index >= tl.tracks(row.ref.kind).size()) continue;
        for (const Clip& c : tl.track(row.ref).clips)
            if (c.id == clipId) return clipRect(row, c).intersected(QRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH));
    }
    return {};
}

int TimelineView::leadGap() const
{
    const Timeline& tl = m_editor->project()->timeline();
    int first = -1;
    const auto take = [&first](int at) { first = first < 0 ? at : std::min(first, at); };
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k))
            if (!t.clips.isEmpty()) take(t.clips.front().start); // (sorted by start)
    for (const SubtitleTrack& st : tl.subtitles)
        for (const SubtitleCue& cue : st.cues) take(cue.start);
    return std::max(0, first);
}

bool TimelineView::closeLeadGap()
{
    const int lead = leadGap();
    if (lead <= 0) return false;
    const Timeline& tl = m_editor->project()->timeline();
    TrackRef on{TrackKind::Video, -1}; // any unlocked track: everything after the gap moves
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size() && on.index < 0; ++i)
            if (!tl.tracks(k)[i].locked) on = {k, i};
    QString why;
    if (on.index < 0) why = T("Alle Spuren sind gesperrt – eine entsperren, dann lässt sich die Lücke schließen");
    else if (m_editor->closeGap(on, 0, lead, &why)) return true;
    if (!why.isEmpty()) emit message(why);
    return false;
}

void TimelineView::updateLeadGap()
{
    const int lead = leadGap();
    const int x0 = std::max(kHeaderW, int(std::lround(frameToX(0))));
    const int x1 = int(std::lround(frameToX(lead)));
    if (lead <= 0 || x1 <= kHeaderW || height() < kRulerH + 30) {
        m_leadGapBtn->hide();
        return;
    }
    // In the accent colour (a design change may have changed it since): a warning to act on, not a label
    const QColor accent = Theme::primary;
    m_leadGapBtn->setStyleSheet(QString("QToolButton { color: %1; background: %2; border: none; border-radius: 4px;"
                                        " padding: 3px 10px; font-weight: 600; } QToolButton:hover { background: %3; }")
                                    .arg(accent.lightness() > 150 ? "#111" : "#fff", accent.name(), accent.lighter(115).name()));
    m_leadGapBtn->adjustSize();
    // At the gap's left edge under the ruler; wider than a short gap: it reaches over the first clip a little
    m_leadGapBtn->move(std::min(x0 + 6, width() - m_leadGapBtn->width() - 4), kRulerH + 6);
    if (m_leadGapBtn->isHidden()) {
        m_leadGapBtn->show();
        m_leadGapBtn->raise();
    }
}

QRect TimelineView::trackArea(TrackRef track) const
{
    for (const Row& row : rows())
        if (row.ref == track)
            return QRect(kHeaderW, row.y, width() - kHeaderW, row.h).intersected(QRect(kHeaderW, kRulerH, width() - kHeaderW, height() - kRulerH));
    return {};
}

QRect TimelineView::clipRect(const Row& row, const Clip& c) const
{
    return QRect(QPoint(int(frameToX(c.pos())), row.y + 1),
                 QPoint(int(frameToX(c.endPos())) - 1, row.y + row.h - row.lane - 3));
}

QRect TimelineView::transitionRect(const Row& row, const TimelineOps::TransitionSpan& s) const
{
    return QRect(QPoint(int(frameToX(s.start)), row.y + 1),
                 QPoint(int(frameToX(s.end)) - 1, row.y + row.h - row.lane - 3));
}

// Transitions lie above the clip edges and take precedence when clicking (like DaVinci)
std::optional<TimelineView::TransitionHit> TimelineView::transitionAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (!row || isLocked(*row)) return std::nullopt;
    for (const auto& s : m_editor->transitions(row->ref)) {
        const QRect r = transitionRect(*row, s);
        if (pos.x() < r.left() || pos.x() > r.right()) continue;
        const int grab = std::min(edgeGrabPx(), r.width() / 3); // a finger's zone is larger
        int edge = 0;
        // Only the free edge is draggable: fade-in on the right, fade-out on the left, crossfade both
        if (s.leftId && pos.x() <= r.left() + grab) edge = -1;
        else if (s.rightId && pos.x() >= r.right() - grab) edge = 1;
        // Split the click area: at a clip edge the lower half belongs to trimming,
        // a non-draggable transition edge (clip side for fade-in/out) entirely
        if (edgeAt(pos) && (!edge || pos.y() >= row->y + row->h / 2)) return std::nullopt;
        return TransitionHit{row->ref, s, edge};
    }
    return std::nullopt;
}

QRect TimelineView::fadeHandleRect(const QRect& r, const Clip& c, TimelineOps::Edge edge) const
{
    const bool big = Touch::modeActive(); // touch mode: a grip a finger can see
    const int w = big ? 11 : 7, h = big ? 13 : 9;
    if (edge == TimelineOps::Edge::Start) {
        const int x = int(r.left() + c.fadeIn * m_view.pxPerFrame);
        return QRect(std::clamp(x - w / 2, r.left() + 1, std::max(r.left() + 1, r.right() - w)), r.top() + 1, w, h);
    }
    const int x = int(r.right() - c.fadeOut * m_view.pxPerFrame);
    return QRect(std::clamp(x - w / 2, r.left() + 1, std::max(r.left() + 1, r.right() - w)), r.top() + 1, w, h);
}

std::optional<TimelineView::EdgeHit> TimelineView::fadeHandleAt(const QPoint& pos) const
{
    if (m_tool != Tool::Select || pos.x() < kHeaderW || pos.y() < kRulerH) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (!row || isLocked(*row)) return std::nullopt;
    const int slack = Touch::handleSlackPx(m_touchPointer, 3); // a finger's zone reaches further around the grip
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips) {
        if (!fadeHandlesShown(c.id)) continue;
        const QRect r = clipRect(*row, c);
        if (r.width() < 24) continue; // too narrow: handles would hide trimming
        for (auto edge : {TimelineOps::Edge::Start, TimelineOps::Edge::End}) {
            QRect zone = fadeHandleRect(r, c, edge).adjusted(-slack, -2, slack, slack);
            if (slack > 3) zone &= r; // a finger's larger zone stays on its clip (the mouse's is as it always was)
            if (zone.contains(pos)) return EdgeHit{c.id, edge};
        }
    }
    return std::nullopt;
}

bool TimelineView::fadeHandlesShown(int clipId) const
{
    // Under the mouse; for a finger (no hover) on the selected clips: a tap shows them, the next touch grabs them
    return clipId == m_hoverClip || (m_touchPointer && m_editor->selection()->contains(clipId));
}

QRect TimelineView::keyIconRect(const QRect& r) const
{
    return QRect(r.right() - 13, r.bottom() - 12, 11, 11);
}

int TimelineView::keyIconAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return 0;
    const auto row = rowAt(pos.y());
    if (!row) return 0;
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips) {
        const QRect r = clipRect(*row, c);
        const int slack = Touch::handleSlackPx(m_touchPointer, 2); // a finger's zone is larger (inside the clip)
        if (r.width() >= 40 && r.height() >= 24 && Keys::hasKeys(c)
            && keyIconRect(r).adjusted(-slack, -slack, slack, slack).intersected(r).contains(pos))
            return c.id;
    }
    return 0;
}

QRect TimelineView::laneRect(const Row& row, const Clip& c) const
{
    const int top = keyLaneTop(row);
    return QRect(QPoint(int(frameToX(c.pos())), top), QPoint(int(frameToX(c.endPos())) - 1, top + row.keyLane - 2));
}

bool TimelineView::inLane(const QPoint& pos) const
{
    const auto row = rowAt(pos.y());
    return row && row->keyLane > 0 && pos.y() >= keyLaneTop(*row) && pos.y() < keyLaneTop(*row) + row->keyLane;
}

std::optional<TimelineView::KeyHit> TimelineView::keyframeAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || !inLane(pos)) return std::nullopt;
    const auto row = rowAt(pos.y());
    if (isLocked(*row)) return std::nullopt;
    std::optional<KeyHit> best;
    double bestDist = Touch::grabPx(m_touchPointer, kKeyGrabPx) + 1;
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips) {
        if (!m_keyLanes.contains(c.id)) continue;
        for (int t : Keys::keyTimes(c)) {
            if (t < 0 || t >= c.length()) continue; // outside the clip (after trimming) not grabbable
            const double d = std::abs(frameToX(c.pos() + t) - pos.x());
            if (d < bestDist) {
                bestDist = d;
                best = KeyHit{c.id, t};
            }
        }
    }
    return best;
}

int TimelineView::volumeLineAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kRulerH) return 0;
    const auto row = rowAt(pos.y());
    if (!row || row->ref.kind != TrackKind::Audio || isLocked(*row)) return 0;
    for (const Clip& c : m_editor->project()->timeline().track(row->ref).clips) {
        const QRect r = clipRect(*row, c);
        if (pos.x() < r.left() || pos.x() > r.right()) continue;
        const QRect body = clipBodyRect(r);
        if (body.height() < 6) return 0;
        const double db = volumeAt(c, (pos.x() - frameToX(c.pos())) / m_view.pxPerFrame);
        return std::abs(pos.y() - volumeLineY(body, db)) <= kVolumeGrabPx ? c.id : 0;
    }
    return 0;
}

void TimelineView::updateHoverCursor(const QPoint& pos)
{
    // The In/Out range's handles and its lower half (highlighted under the mouse)
    if (const MarkGrab g = markGrabAt(pos); g != m_markHover) {
        m_markHover = g;
        update(0, 0, width(), kRulerH);
    }
    if (m_markHover == MarkGrab::In || m_markHover == MarkGrab::Out) {
        setCursor(Qt::SizeHorCursor);
        return;
    }
    if (m_markHover == MarkGrab::Range) {
        setCursor(Qt::OpenHandCursor);
        return;
    }
    if (pos.y() < kRulerH && sectionEdgeAt(pos, nullptr) >= 0) { // a story section's edge can be dragged
        setCursor(Qt::SizeHorCursor);
        return;
    }
    if (subRowAt(pos.y())) {
        if (m_hoverClip || m_hoverVolClip) {
            m_hoverClip = m_hoverVolClip = 0;
            update();
        }
        setCursor(pos.x() >= kHeaderW && cueEdgeAt(pos) ? Qt::SizeHorCursor : Qt::ArrowCursor);
        return;
    }
    if (curveIconAt(pos)) {
        setCursor(Qt::PointingHandCursor);
        return;
    }
    if (const auto h = curveHitAt(pos)) {
        if (m_hoverClip) {
            m_hoverClip = 0;
            update();
        }
        setCursor(h->part == 2 ? Qt::PointingHandCursor : h->index >= 0 ? Qt::SizeAllCursor : Qt::ArrowCursor);
        return;
    }
    if (trimTool()) {
        if (keyIconAt(pos)) setCursor(Qt::PointingHandCursor);
        else if (keyframeAt(pos)) setCursor(Qt::SizeHorCursor);
        else if (const auto h = trimHitAt(pos)) setCursor(trimCursor(h->kind, h->edge));
        else setCursor(Qt::ArrowCursor);
        return;
    }
    const int hover = m_tool == Tool::Select && pos.x() >= kHeaderW && pos.y() >= kRulerH ? clipAt(pos) : 0;
    if (hover != m_hoverClip) {
        m_hoverClip = hover;
        update();
    }
    if (m_tool == Tool::Select)
        if (const auto h = retimeHitAt(pos); h && (h->point >= 0 || !edgeAt(pos))) {
            setCursor(h->point >= 0 ? Qt::SizeHorCursor : Qt::PointingHandCursor);
            return;
        }
    if (fadeHandleAt(pos) || (m_tool == Tool::Select && keyframeAt(pos))) {
        setCursor(Qt::SizeHorCursor);
        return;
    }
    if (m_tool == Tool::Select && keyIconAt(pos)) {
        setCursor(Qt::PointingHandCursor);
        return;
    }

    if (m_tool == Tool::Select) {
        if (const auto t = transitionAt(pos)) {
            if (m_hoverVolClip) {
                m_hoverVolClip = 0;
                update();
            }
            setCursor(t->edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
            return;
        }
    }
    setNodeHover(pos);
    if (const auto h = edgeAt(pos) ? std::nullopt : nodeBarAt(pos); h && !h->keyed) { // ends trim, the bar moves
        setCursor(h->part ? Qt::SizeHorCursor : Qt::OpenHandCursor);
        return;
    }
    const int vol = m_tool == Tool::Select && !edgeAt(pos) ? volumeLineAt(pos) : 0;
    if (vol != m_hoverVolClip) {
        m_hoverVolClip = vol;
        update();
    }
    if (m_tool != Tool::Select) return;
    setCursor(edgeAt(pos) ? Qt::SizeHorCursor : vol ? Qt::SizeVerCursor : Qt::ArrowCursor);
}

// ---------- Snapping ----------

QVector<int> TimelineView::snapPoints(const QSet<int>& exclude, bool withInOut) const
{
    // The user's targets (Settings › Timeline › Snapping); the start always counts
    const int targets = TimelineOptions::snapTargets();
    QVector<int> pts{0};
    if (targets & TimelineOptions::SnapPlayhead) pts << m_playhead;
    const Timeline& tl = m_editor->project()->timeline();
    if (targets & TimelineOptions::SnapClipEdges) {
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const auto& t : tl.tracks(k))
                for (const auto& c : t.clips)
                    if (!exclude.contains(c.id)) pts << c.start << c.end();
        for (const SubtitleTrack& t : tl.subtitles)
            for (const SubtitleCue& c : t.cues)
                if (!exclude.contains(c.id)) pts << c.start << c.end;
    }
    if (targets & TimelineOptions::SnapMarkers) pts += tl.markers;
    if (withInOut && (targets & TimelineOptions::SnapInOut)) {
        if (tl.markIn >= 0) pts << tl.markIn;
        if (tl.markOut >= 0) pts << tl.markOut + 1; // the end of the range (Out is its last frame)
    }
    return pts;
}

// Returns the correction so that one of the edges lands on a snap point (0 = no snap)
int TimelineView::snapDelta(const QVector<int>& edges, const QSet<int>& exclude, bool* hit) const
{
    if (hit) *hit = false;
    if (!m_snap) return 0;
    const double maxFrames = TimelineOptions::snapPixels() / m_view.pxPerFrame;
    int best = 0;
    double bestDist = maxFrames + 1;
    bool found = false;
    for (int p : snapPoints(exclude)) {
        for (int e : edges) {
            const double d = std::abs(p - e);
            if (d <= maxFrames && d < bestDist) {
                bestDist = d;
                best = p - e;
                found = true;
            }
        }
    }
    if (hit) *hit = found;
    // A clip moved or trimmed reaches a cut or the playhead: one short haptic tick (phones)
    if (m_drag == Drag::Move || m_drag == Drag::Trim) {
        if (found && !m_lastSnap) Touch::tick();
        m_lastSnap = found;
    }
    return best;
}

// ---------- View control (by the user only) ----------

void TimelineView::setCompactHeaders(bool on)
{
    kHeaderW = on ? kHeaderCompact : kHeaderWide;
    for (QWidget* w : QApplication::allWidgets())
        if (auto* view = qobject_cast<TimelineView*>(w)) {
            view->update();
            emit view->viewChanged(); // (what shows of the lanes changed: scrollbars, overview)
        }
}

void TimelineView::setFingerPans(bool on)
{
    m_fingerPans = on;
    if (!on) {
        if (m_reorder.on) finishReorder(false);
        m_gestures->panAt = nullptr;
        m_gestures->onPan = nullptr; // (TouchGestures checks it: a pan running now ends)
        m_gestures->onPanStart = nullptr;
        m_gestures->onHoldCue = nullptr;
        m_gestures->onLongPress = nullptr;
        return;
    }
    // Where one finger slides the view: "hold" mode (phones' editors) everywhere on the lanes, clips too, but the
    // selected clip's trim handles; "at once" mode only the empty lanes (a finger on a clip moves or trims it). Never
    // the headers (tap = menu, drag = reorder); the ruler only in the centred mode (there it scrubs)
    const auto onClip = [this](const QPointF& pos) {
        const QPoint p = pos.toPoint();
        const int zone = Touch::grabPx(true, kEdgeGrabPx);
        return clipAt(p) || clipAt(p + QPoint(zone, 0)) || clipAt(p - QPoint(zone, 0));
    };
    m_gestures->panAt = [this, onClip](const QPointF& pos) {
        if (pos.x() < kHeaderW) return false;
        if (pos.y() < kRulerH) return m_center;
        if (pos.y() < kRulerH + subtitlesHeight()) return false;
        return m_holdToMove ? !onSelectedHandle(pos) : !onClip(pos);
    };
    // A long press: on a clip it selects it (its tools are the clip bar; no menu), empty lanes keep their menu
    m_gestures->onLongPress = [this](const QPointF& pos) {
        if (m_reorder.on) {
            finishReorder(false);
            return true;
        }
        const int id = clipAt(pos.toPoint());
        if (!id) return false;
        const QVector<int> group = m_editor->withGroups({id}); // with its clip group, like a click
        m_editor->selection()->set(QSet<int>(group.begin(), group.end()));
        return true;
    };
    // User input: the view follows the finger (leftFrame, scrollY), the playhead stays (core rule kept)
    m_gestures->onPanStart = [this] {
        m_scrubRaw = m_view.leftFrame;
        m_scrubSnap = -1;
    };
    m_gestures->onPan = [this](const QPointF& delta) {
        if (m_center) {
            if (delta.x() != 0) centreScrub(delta.x());
            if (const int dy = int(std::lround(delta.y())); dy != 0) setScrollY(m_view.scrollY - dy);
            return;
        }
        const double left = m_view.leftFrame - delta.x() / m_view.pxPerFrame;
        if (left != m_view.leftFrame && (m_center || left >= 0 || m_view.leftFrame > 0)) setLeftFrame(std::max(m_center ? left : 0.0, left));
        if (const int dy = int(std::lround(delta.y())); dy != 0) setScrollY(m_view.scrollY - dy);
    };
    m_gestures->onHoldCue = [this](const QPointF& pos) {
        m_holdCue = pos;
        // The magnetic main track: a held clip on V1 shows the whole track as small pictures to reorder
        if (magneticMain() && m_holdToMove)
            if (const auto row = rowAt(int(pos.y())); row && row->ref.kind == TrackKind::Video && row->ref.index == 0
                                                      && !isLocked(*row))
                if (const int id = clipAt(pos.toPoint())) startReorder(pos, id);
        update();
        QTimer::singleShot(350, this, [this] {
            m_holdCue = {-1, -1};
            update();
        });
    };
}

void TimelineView::setMomentum(const QString& value)
{
    m_gestures->setMomentum(TouchGestures::momentumFromSetting(value));
}

void TimelineView::centreScrub(double dx)
{
    // The centre mode: setLeftFrame scrubs (its limits are the timeline's start and end under the line). The finger's
    // own position runs on unsnapped (m_scrubRaw); a slow finger (not a glide) holds the line at a clip's start or end,
    // a mark or the in/out point it passes within a few px - with a haptic tick - and lets go once it is past them
    const double ppf = m_view.pxPerFrame;
    const double half = (width() - kHeaderW) / 2.0 / ppf;
    const int end = std::max(0, TimelineOps::endFrame(m_editor->project()->timeline()));
    m_scrubRaw = std::clamp(m_scrubRaw - dx / ppf, -half, end - half);
    const double under = m_scrubRaw + half;
    const bool slow = !m_gestures->gliding() && m_gestures->panSpeed() < 0.45;
    int snap = -1;
    if (slow) {
        const Timeline& tl = m_editor->project()->timeline();
        QVector<int> edges{0, end};
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const auto& t : tl.tracks(k))
                for (const auto& c : t.clips) edges << c.start << c.end();
        edges << tl.markers;
        if (tl.markIn >= 0) edges << tl.markIn;
        if (tl.markOut >= 0) edges << tl.markOut + 1;
        const double reach = 8.0 / ppf; // px of the finger's way the line holds at an edge
        double best = reach + 1;
        for (int e : edges)
            if (const double d = std::abs(e - under); d <= reach && d < best) {
                best = d;
                snap = e;
            }
    }
    if (snap >= 0 && snap != m_scrubSnap) Touch::tick();
    m_scrubSnap = snap;
    m_centreScrubbing = true; // the seek it asks for is the user scrubbing (sound while scrubbing)
    setLeftFrame(snap >= 0 ? snap - half : m_scrubRaw);
    m_centreScrubbing = false;
}

double TimelineView::centreLeft() const
{
    return m_playhead - (width() - kHeaderW) / 2.0 / m_view.pxPerFrame;
}

void TimelineView::setCenterPlayhead(bool on)
{
    if (m_center == on) return;
    m_center = on;
    if (on) m_view.leftFrame = centreLeft();
    else m_view.leftFrame = std::max(0.0, m_view.leftFrame);
    update();
    emit viewChanged();
}

void TimelineView::setLeftFrame(double frame)
{
    stopFollowing();
    if (m_center) {
        // Sliding the timeline under the fixed line = scrubbing: the frame under the line becomes the playhead
        const double half = (width() - kHeaderW) / 2.0 / m_view.pxPerFrame;
        const int end = std::max(0, TimelineOps::endFrame(m_editor->project()->timeline()));
        const int target = std::clamp(int(std::lround(frame + half)), 0, end);
        m_view.leftFrame = target - half;
        update();
        emit viewChanged();
        if (target != m_playhead) {
            m_playhead = target; // (at once: the engine's answer follows)
            emit playheadChanged(target);
            emit seekRequested(target);
        }
        return;
    }
    m_view.leftFrame = std::max(0.0, frame);
    update();
    emit viewChanged();
}

void TimelineView::setZoomAndScroll(double pxPerFrame, double leftFrame, int scrollY)
{
    stopFollowing();
    m_view.pxPerFrame = std::clamp(pxPerFrame, ViewState::kMinPxPerFrame, ViewState::kMaxPxPerFrame);
    m_view.leftFrame = m_center ? centreLeft() : std::max(0.0, leftFrame);
    setScrollY(scrollY); // limited to the height of the tracks, redraws, reports viewChanged
}

void TimelineView::setScrollY(int y)
{
    m_view.scrollY = std::clamp(y, 0, std::max(0, contentHeight() - viewportHeight()));
    update();
    emit viewChanged();
}

void TimelineView::zoomBy(double factor)
{
    stopFollowing();
    // Keyboard zoom: around the playhead if visible, otherwise around the center
    double anchorX = frameToX(m_playhead);
    if (anchorX < kHeaderW || anchorX > width()) anchorX = kHeaderW + (width() - kHeaderW) / 2.0;
    m_view.setZoomAround(m_view.pxPerFrame * factor, xToFrame(anchorX), anchorX - kHeaderW);
    if (m_center) m_view.leftFrame = centreLeft(); // (the line stays in the middle: before viewChanged goes out)
    update();
    emit viewChanged();
}

void TimelineView::pinchView(const QPointF& from, const QPointF& to, double scale)
{
    // Begun on the track headers: the height of that kind of track (video or audio) follows the fingers' spread for
    // the whole gesture; begun on the lanes: zoom and scroll
    if (m_pinch == Pinch::None) {
        const auto row = from.x() < kHeaderW && from.y() >= kRulerH ? rowAt(int(from.y())) : std::nullopt;
        m_pinch = !row ? Pinch::View : row->ref.kind == TrackKind::Audio ? Pinch::AudioHeight : Pinch::VideoHeight;
        if (m_pinch == Pinch::AudioHeight && m_fitAudio) { // the user's own height from now on, from what is shown
            m_view.audioTrackHeight = audioRowHeight();
            m_fitAudio = false;
        }
        if (row) m_pinchTrackH = m_pinch == Pinch::AudioHeight ? m_view.audioTrackHeight : m_view.videoTrackHeight;
    }
    if (m_pinch != Pinch::View) {
        int& h = m_pinch == Pinch::AudioHeight ? m_view.audioTrackHeight : m_view.videoTrackHeight;
        m_pinchTrackH = std::clamp(m_pinchTrackH * scale, 28.0, 220.0); // fractions add up over the gesture
        h = int(std::lround(m_pinchTrackH));
        setScrollY(m_view.scrollY); // height changed (scrollbar, redraw)
        return;
    }
    // The frame under the fingers' old centre goes to their new centre: zoom around the fingers and move with them
    const double ax = std::max<double>(from.x(), kHeaderW);
    const double bx = std::max<double>(to.x(), kHeaderW);
    m_view.setZoomAround(m_view.pxPerFrame * scale, xToFrame(ax), bx - kHeaderW);
    if (m_center) m_view.leftFrame = centreLeft();
    setScrollY(m_view.scrollY - int(std::lround(to.y() - from.y()))); // redraws, reports viewChanged
}

int TimelineView::edgeGrabPx() const
{
    return edgeGrabPxFor(m_touchPointer);
}

int TimelineView::edgeGrabPxFor(bool touch) const
{
    // The phone's trim handles of a selected clip: a finger's width to grab
    if (m_fingerPans && m_holdToMove && touch) return 24;
    return Touch::grabPx(touch, kEdgeGrabPx);
}

void TimelineView::setHoldToMove(bool hold)
{
    m_holdToMove = hold;
    update();
}

bool TimelineView::magneticMain() const
{
    return m_editor->magneticMain();
}

void TimelineView::setMagneticMain(bool on)
{
    m_editor->setMagneticMain(on);
    if (!on && m_reorder.on) finishReorder(false);
}

bool TimelineView::onSelectedHandle(const QPointF& pos) const
{
    const Timeline& tl = m_editor->project()->timeline();
    const QSet<int> sel = m_editor->selection()->ids();
    if (sel.isEmpty()) return false;
    for (const Row& row : rows())
        for (const Clip& c : tl.track(row.ref).clips) {
            if (!sel.contains(c.id)) continue;
            const QRect r = clipRect(row, c);
            if (pos.y() < r.top() || pos.y() > r.bottom()) continue;
            // Exactly where a finger's press trims (edgeAt, in the trim tools trimHitAt: inside the clip, at most a
            // third of it, the roll zone at a cut; Slip/Slide anywhere on it; never on a locked track). It was 24 px
            // on both sides of each edge: outside the clip the finger neither slid the view nor trimmed this clip
            const double x1 = frameToX(c.pos()), x2 = frameToX(c.endPos());
            if (pos.x() < x1 || pos.x() >= x2) continue;
            if (isLocked(row)) return false;
            if (m_tool == Tool::Slip || m_tool == Tool::Slide) return true;
            double grab = edgeGrabPxFor(true);
            if (m_tool == Tool::Trim) {
                const auto& clips = tl.track(row.ref).clips;
                const bool adjacent = std::any_of(clips.cbegin(), clips.cend(), [&c](const Clip& o) {
                    return o.end() == c.start || o.start == c.end();
                });
                if (adjacent) grab += kRollPx;
            }
            grab = std::min(grab, (x2 - x1) / 3);
            if (pos.x() < x1 + grab || pos.x() >= x2 - grab) return true;
            return false;
        }
    return false;
}

void TimelineView::startReorder(const QPointF& pos, int clipId)
{
    const Timeline& tl = m_editor->project()->timeline();
    if (tl.video.isEmpty()) return;
    QVector<const Clip*> clips;
    for (const Clip& c : tl.video[0].clips) clips << &c;
    std::stable_sort(clips.begin(), clips.end(), [](const Clip* a, const Clip* b) { return a->start < b->start; });
    m_reorder = {};
    for (const Clip* c : clips) m_reorder.order << c->id;
    m_reorder.from = m_reorder.to = int(m_reorder.order.indexOf(clipId));
    if (m_reorder.from < 0) return;
    const auto row = rowFor({TrackKind::Video, 0});
    const int h = row ? row->h - row->lane - 10 : 40;
    m_reorder.tw = std::clamp(h * 16 / 9, 40, 72);
    m_reorder.id = clipId;
    m_reorder.fingerX = pos.x();
    m_reorder.base = pos.x() - m_reorder.from * (m_reorder.tw + 4) - m_reorder.tw / 2.0;
    m_reorder.on = true;
    m_editor->selection()->set(withLinked(clipId)); // (as a tap: the clip with its sound)
    update();
}

QSet<int> TimelineView::withLinked(int id) const
{
    const Timeline& tl = m_editor->project()->timeline();
    QSet<int> ids{id};
    if (const Clip* c = TimelineOps::findClip(tl, id); c && c->linkId)
        for (const auto* tracks : {&tl.video, &tl.audio})
            for (const Track& t : *tracks)
                for (const Clip& o : t.clips)
                    if (o.linkId == c->linkId) ids.insert(o.id);
    return ids;
}

void TimelineView::cancelTouchDrag()
{
    // A cancelled touch (the system took it: a call, a gesture of its own): nothing it began is applied
    // (every kind of drag: the mouse release that follows must find nothing to apply)
    if (m_reorder.on) finishReorder(false);
    switch (m_drag) {
    case Drag::None:
    case Drag::Scrub: // only the playhead: its release still ends the move (playheadMoveFinished)
        update();
        return;
    case Drag::Trim:
    case Drag::TrimEdit:
        m_trimPreview.reset();
        endTrimFrames();
        break;
    case Drag::Fade:
    case Drag::TransitionLength:
    case Drag::CurvePoint:
    case Drag::CurveHandle:
    case Drag::SectionEdge:
    case Drag::Marks: { // these edit while dragging (merged into one step): taken back
        QUndoStack* undo = m_editor->project()->undoStack();
        m_editor->project()->closeMerge();
        while (undo->index() > m_pressUndo && undo->canUndo()) undo->undo();
        if (m_drag == Drag::CurvePoint || m_drag == Drag::CurveHandle) curveRelease();
        if (m_drag == Drag::Marks) {
            m_markGrab = MarkGrab::None;
            m_markMoved = m_markRight = false;
        }
        m_sectionDrag = -1;
        break;
    }
    case Drag::Rubber:
        m_editor->selection()->set(m_rubberBase); // as before the frame was drawn
        m_rubberBase.clear();
        break;
    case Drag::NodeRange:
        m_nodeDrag = {};
        m_nodeFirst = m_nodeStartFirst;
        m_nodeEnd = m_nodeStartEnd;
        break;
    default: // the others apply on the release only
        break;
    }
    m_autoScroll->stop();
    m_drag = Drag::None;
    m_dragIds.clear();
    m_trimIds.clear();
    m_dragFine = m_trimDelta = m_dragTrackDelta = m_dragNewVideo = 0;
    m_ghostRects.clear();
    m_trimEditDelta = m_rampDelta = m_keyDelta = 0;
    m_cueIds.clear();
    m_cueDelta = m_cueTrackDelta = 0;
    m_trackDropTo = -1;
    update();
}

double TimelineView::reorderEdgeSpeed() const
{
    const int n = int(m_reorder.order.size());
    const double row = n * (m_reorder.tw + 4.0) - 4;
    const double most = kHeaderW + 4.0, least = width() - 4.0 - row;
    constexpr double kZone = 48, kFastest = 14; // px from the edge; px per 16 ms step right at the edge
    const double x = m_reorder.fingerX;
    if (x < kHeaderW + kZone && m_reorder.base < most) // tiles hidden at the left: the row moves right
        return kFastest * std::clamp((kHeaderW + kZone - x) / kZone, 0.15, 1.0);
    if (x > width() - kZone && m_reorder.base > least) // hidden at the right: it moves left
        return -kFastest * std::clamp((x - (width() - kZone)) / kZone, 0.15, 1.0);
    return 0;
}

void TimelineView::reorderFollowFinger()
{
    const int n = int(m_reorder.order.size());
    const double slot = m_reorder.tw + 4;
    m_reorder.to = std::clamp(int(std::lround((m_reorder.fingerX - m_reorder.tw / 2.0 - m_reorder.base) / slot)), 0, n - 1);
    update();
}

void TimelineView::finishReorder(bool apply)
{
    if (!m_reorder.on) return;
    m_reorder.on = false;
    if (m_reorderScroll) m_reorderScroll->stop();
    if (apply) {
        QVector<int> order = m_reorder.order;
        order.removeAll(m_reorder.id);
        order.insert(std::clamp(m_reorder.to, 0, int(order.size())), m_reorder.id);
        m_editor->reorderMain(order, {m_reorder.id}, T("Clip umsortieren"));
    }
    update();
}

void TimelineView::zoomToFit()
{
    stopFollowing();
    const int fps = m_editor->project()->fps();
    const int end = std::max(TimelineOps::endFrame(m_editor->project()->timeline()), fps * 10);
    m_view.pxPerFrame = std::clamp((width() - kHeaderW - 40) / double(end), ViewState::kMinPxPerFrame,
                                   ViewState::kMaxPxPerFrame);
    m_view.leftFrame = m_center ? centreLeft() : 0;
    update();
    emit viewChanged();
}

void TimelineView::setPlayhead(int frame)
{
    if (frame == m_playhead) return;
    m_playhead = frame;
    if (m_center) { // the timeline slides under the fixed line (playback too: every frame, no paging)
        m_view.leftFrame = centreLeft();
        emit viewChanged();
        updateSliding();
        emit playheadChanged(frame);
        return;
    } else if (m_following && m_playSpeed != 0 && m_drag == Drag::None) {
        // No automatic scrolling along, except by the user's choice while it plays (not while dragging in the ruler)
        followPlayhead(frame);
    }
    update();
    emit playheadChanged(frame);
}

void TimelineView::updateSliding()
{
    // A paint this cheap goes along with every frame (a computer: a few ms)
    constexpr double kCheapMs = 8;
    if (m_playSpeed == 0 || m_paintMs < kCheapMs) {
        update();
        return;
    }
    if (m_slidePending) return; // the scheduled repaint shows the newest position
    const qint64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count();
    const int every = int(std::min(2 * m_paintMs, 100.0));
    const int since = int((now - m_lastPaintNs) / 1000000);
    if (since >= every) {
        update();
        return;
    }
    m_slidePending = true;
    QTimer::singleShot(every - since, this, [this] {
        m_slidePending = false;
        if (m_center) m_view.leftFrame = centreLeft();
        update();
    });
}

void TimelineView::setPlaying(double speed)
{
    const bool started = m_playSpeed == 0 && speed != 0;
    m_playSpeed = speed;
    if (started) {
        m_followMode = int(TimelineOptions::follow());
        m_following = m_followMode != int(TimelineOptions::Follow::Off);
    } else if (speed == 0) {
        m_following = false;
        if (m_center) update(); // a spaced slide may have left the view a few frames behind
    }
}

void TimelineView::followPlayhead(int frame)
{
    const double vis = std::max(1.0, (width() - kHeaderW) / m_view.pxPerFrame);
    double left = m_view.leftFrame;
    if (TimelineOptions::Follow(m_followMode) == TimelineOptions::Follow::Center) left = frame - vis / 2;
    else if (frame < left || frame >= left + vis) // a page: the playhead at the edge it comes from
        left = m_playSpeed > 0 ? frame : frame - vis + 1;
    left = std::max(0.0, left);
    if (left == m_view.leftFrame) return;
    m_view.leftFrame = left; // not setLeftFrame: that is the user's scrolling and ends following
    emit viewChanged();
}

void TimelineView::setTool(Tool tool)
{
    if (tool == m_tool) return;
    m_tool = tool;
    setCursor(tool == Tool::Blade ? Qt::IBeamCursor : Qt::ArrowCursor);
    if (m_hoverClip) m_hoverClip = 0; // Fade handles only in the selection tool
    m_hoverFrame = -1;
    // Switched by key with the mouse over a clip: its cursor at once (slip/slide frame), not only after a move
    if (m_drag == Drag::None && underMouse()) updateHoverCursor(mapFromGlobal(QCursor::pos()));
    update();
    emit toolChanged(tool);
}

void TimelineView::setShowClipNames(bool on)
{
    m_showNames = on;
    update();
}

void TimelineView::setShowClipDurations(bool on)
{
    m_showDurations = on;
    update();
}

void TimelineView::setSnapping(bool on)
{
    if (on == m_snap) return;
    m_snap = on;
    emit snappingChanged(on);
}

// ---------- Drawing ----------

void TimelineView::setRenderCacheSpans(const QVector<CacheSpan>& spans, bool paused)
{
    m_cachePaused = paused; // only the tooltip reads it
    auto same = [](const CacheSpan& a, const CacheSpan& b) { return a.start == b.start && a.end == b.end && a.done == b.done; };
    if (spans.size() == m_cacheSpans.size() && std::equal(spans.begin(), spans.end(), m_cacheSpans.begin(), same)) {
        m_cacheSpans = spans; // names may differ
        return;
    }
    m_cacheSpans = spans;
    update(0, 0, width(), kRulerH);
}

QString TimelineView::renderCacheToolTip(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() > kCacheTipH) return {};
    const double frame = xToFrame(pos.x());
    for (const CacheSpan& c : m_cacheSpans) {
        if (frame < c.start || frame >= c.end) continue;
        QString state;
        if (c.done >= 1.0) state = T("fertig");
        else if (c.done > 0) state = T("%1 % gerendert").arg(int(c.done * 100));
        else state = m_cachePaused ? T("pausiert") : T("noch nicht gerendert");
        return T("Render-Cache: %1 – %2").arg(c.name, state) + "\n"
               + T("Blau = fertig vorgerendert, Rot = fehlt noch. Ausschalten: Wiedergabe › Render-Cache › Aus");
    }
    return {};
}

QRect TimelineView::headerButton(const Row& row) const
{
    // beside the short name; a low row (fitted audio rows) has it in its middle
    if (compactHeaders()) return QRect(kHeaderW - 26, row.y + std::clamp((row.h - row.lane - 18) / 2, 2, 6), 22, 18);
    return QRect(kHeaderW - 30, row.y + 6, 20, 16);
}

QRect TimelineView::lockButton(const Row& row) const
{
    if (compactHeaders()) return {}; // (the menu)
    return QRect(kHeaderW - 54, row.y + 6, 20, 16);
}

QRect TimelineView::micButton(const Row& row) const
{
    if (row.ref.kind != TrackKind::Audio || compactHeaders()) return {};
    return QRect(kHeaderW - 78, row.y + 6, 20, 16);
}

QRect TimelineView::micButtonRect(int track) const
{
    const auto row = rowFor({TrackKind::Audio, track});
    return row ? micButton(*row) : QRect();
}

void TimelineView::setVoiceoverState(int armedTrack, bool recording)
{
    if (armedTrack == m_armedTrack && recording == m_recordingVo) return;
    m_armedTrack = armedTrack;
    m_recordingVo = recording;
    m_inputDb = -100.f;
    update(0, kRulerH, kHeaderW, height() - kRulerH);
}

void TimelineView::setInputLevel(float db)
{
    const float next = std::max(db, m_inputDb - 1.5f); // ~45 dB/s fall at 30 updates per second (like the Mixer's)
    if (next == m_inputDb) return;
    m_inputDb = next;
    if (const auto row = rowFor({TrackKind::Audio, m_armedTrack})) update(0, row->y, kHeaderW, row->h);
}

void TimelineView::setLiveTake(const Voiceover::LiveTake* take, int track)
{
    m_liveTake = take;
    m_liveTrack = track;
    update();
}

QRect TimelineView::shortNameRect(const Row& row) const
{
    if (compactHeaders()) return QRect(6, row.y + std::clamp((row.h - row.lane - 16) / 2, 3, 7), 24, 16);
    return QRect(10, row.y + 6, 26, 16);
}

QRect TimelineView::nameRect(const Row& row) const
{
    if (compactHeaders()) return QRect(6, row.y + 26, kHeaderW - 10, 16); // (renaming from the menu: the field)
    const int left = 42;
    const int right = row.ref.kind == TrackKind::Audio ? micButton(row).left() : lockButton(row).left();
    return QRect(left, row.y + 5, right - 4 - left, 18);
}

bool TimelineView::isLocked(const Row& row) const
{
    return m_editor->isTrackLocked(row.ref);
}

int TimelineView::trackDropIndex(int y) const
{
    // Target track = track of the same type under the mouse (beyond above/below: the nearest)
    int to = -1, best = 1 << 30;
    for (const Row& r : rows()) {
        if (r.ref.kind != m_trackDragRef.kind) continue;
        const int d = y < r.y ? r.y - y : y >= r.y + r.h ? y - (r.y + r.h - 1) : 0;
        if (d < best) {
            best = d;
            to = r.ref.index;
        }
    }
    return to;
}

void TimelineView::resizeEvent(QResizeEvent*)
{
    if (m_center) m_view.leftFrame = centreLeft(); // (the lanes' middle moved)
    emit viewChanged();
}
