// SPDX-License-Identifier: AGPL-3.0-only
// Timeline view: story sections and notes of the timeline (0.17 package "story"). Sections are a band in the upper
// part of the ruler (color by kind, from the theme), their edges can be dragged; notes are marks at the bottom of the
// ruler (open: bright, done: faint), the text in the tooltip. Right-click in the ruler: section here (by kind),
// remove the section, a note here, tick off or remove a note. Everything goes through the Editor (one undo step each).
#include "app/Theme.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Story.h"
#include "core/Timecode.h"
#include "ui/timeline/TimelineOptions.h"
#include "core/TimelineOps.h"
#include "core/TimelineStory.h"
#include "ui/timeline/TimelineColors.h"
#include "ui/timeline/TimelineView.h"

#include "ui/SlotText.h"

#include <QHelpEvent>
#include <QNativeGestureEvent>
#include <QInputDialog>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QToolTip>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kEdgePx = 4;  // grab distance of a section edge
constexpr int kNotePx = 5;  // half width of a note mark

const char* kindLabel(StoryKind k)
{
    switch (k) {
    case StoryKind::Hook: return N_("Hook");
    case StoryKind::Build: return N_("Aufbau");
    case StoryKind::Question: return N_("Frage");
    case StoryKind::Turn: return N_("Wendung");
    case StoryKind::Resolution: return N_("Auflösung");
    case StoryKind::Cta: return N_("Aufruf");
    case StoryKind::Free: break;
    }
    return N_("Frei");
}

} // namespace

void TimelineView::drawStory(QPainter& p)
{
    const Timeline& tl = m_editor->project()->timeline();
    for (const StorySection& s : tl.sections) {
        const double x0 = std::max<double>(kHeaderW, frameToX(s.from)), x1 = std::min<double>(width(), frameToX(s.to));
        if (x1 <= x0) continue;
        const QColor c = TimelineColors::kindColor(s.kind);
        p.fillRect(QRectF(x0, kSectionTop, x1 - x0, kSectionBottom - kSectionTop), Theme::alpha(c, 55));
        p.fillRect(QRectF(x0, kSectionBottom - 2, x1 - x0, 2), c);
        p.fillRect(QRectF(frameToX(s.from), kSectionTop, 1, kSectionBottom - kSectionTop), c);
    }
    for (const TimelineNote& n : tl.notes) {
        const double x = frameToX(n.at);
        if (x < kHeaderW - kNotePx || x > width() + kNotePx) continue;
        QPainterPath mark; // a small speech bubble
        mark.addRoundedRect(QRectF(x - kNotePx, kRulerH - 13, 2 * kNotePx, 7), 2, 2);
        mark.moveTo(x - 2, kRulerH - 6);
        mark.lineTo(x, kRulerH - 2);
        mark.lineTo(x + 2, kRulerH - 6);
        p.fillPath(mark, n.done ? Theme::textFaint : Theme::meterMid);
    }
}

int TimelineView::sectionAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kSectionTop || pos.y() >= kSectionBottom) return -1;
    return Story::at(m_editor->project()->timeline().sections, int(std::floor(xToFrame(pos.x()))));
}

int TimelineView::sectionEdgeAt(const QPoint& pos, bool* left) const
{
    if (pos.x() < kHeaderW || pos.y() < kSectionTop || pos.y() >= kSectionBottom) return -1;
    const QVector<StorySection>& sections = m_editor->project()->timeline().sections;
    int best = -1;
    double dist = kEdgePx + 1;
    // Two sections that touch share an edge: the one the mouse is over is grabbed (its left edge, or the right one)
    const int over = Story::at(sections, int(std::floor(xToFrame(pos.x()))));
    for (int i = 0; i < sections.size(); ++i)
        for (const bool l : {true, false}) {
            const double d = std::abs(frameToX(l ? sections[i].from : sections[i].to) - pos.x());
            if (d < dist || (d == dist && i == over)) {
                dist = d;
                best = i;
                if (left) *left = l;
            }
        }
    return best;
}

int TimelineView::markerAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() >= kRulerH) return -1;
    int best = -1;
    double nearest = 7; // px
    for (int m : m_editor->project()->timeline().markers)
        if (const double d = std::abs(frameToX(m) - pos.x()); d < nearest) {
            nearest = d;
            best = m;
        }
    return best;
}

int TimelineView::noteAt(const QPoint& pos) const
{
    if (pos.x() < kHeaderW || pos.y() < kSectionBottom || pos.y() >= kRulerH) return 0;
    for (const TimelineNote& n : m_editor->project()->timeline().notes)
        if (std::abs(frameToX(n.at) - pos.x()) <= kNotePx) return n.id;
    return 0;
}

QString TimelineView::storyToolTip(const QPoint& pos) const
{
    const Timeline& tl = m_editor->project()->timeline();
    const int fps = m_editor->project()->fps();
    if (const int id = noteAt(pos))
        for (const TimelineNote& n : tl.notes)
            if (n.id == id)
                return (n.done ? T("Notiz (erledigt)") : T("Notiz")) + QString(" %1: %2").arg(TimelineOptions::formatTime(n.at, m_editor->project()->frameRate()), n.text);
    if (const int m = markerAt(pos); m >= 0 && pos.y() >= kSectionBottom)
        if (const QString name = TimelineOps::markerName(tl, m); !name.isEmpty())
            return T("Marker %1: %2 (Kapitel beim Export)").arg(TimelineOptions::formatTime(m, m_editor->project()->frameRate()), name);
    if (const int i = sectionAt(pos); i >= 0) {
        const StorySection& s = tl.sections[i];
        QString t = T(kindLabel(s.kind));
        if (!s.name.isEmpty()) t += " – " + s.name;
        return t + QString(" (%1 – %2)").arg(TimelineOptions::formatTime(s.from, m_editor->project()->frameRate()), TimelineOptions::formatTime(s.to, m_editor->project()->frameRate()));
    }
    return {};
}

QColor TimelineView::groupColor(int groupId)
{
    // Eight hues, neighbouring ids far apart (cool and warm in turn), none the orange of the selection outline, all
    // dark enough for the white badge glyph
    static const QRgb palette[] = {0x3d7be0, 0xc9a227, 0x3a9f57, 0xc4479c, 0x22a3bf, 0xd24545, 0x8a5bd8, 0x86a12c};
    constexpr int n = int(sizeof(palette) / sizeof(palette[0]));
    return QColor(palette[(std::max(1, groupId) - 1) % n]);
}

QString TimelineView::groupToolTip(int clipId) const
{
    const Clip* c = TimelineOps::findClip(m_editor->project()->timeline(), clipId);
    if (!c || !c->groupId) return {};
    // Counted like the Inspector's "(+N)": a picture with its linked sound is one clip
    QSet<int> clips;
    for (int id : TimelineOps::groupOf(m_editor->project()->timeline(), clipId))
        if (const Clip* m = TimelineOps::findClip(m_editor->project()->timeline(), id)) clips.insert(m->linkId > 0 ? -m->linkId : m->id);
    return T("Gruppe „%1“ · %2 Clips · Klick wählt die Gruppe, Alt-Klick nur diesen Clip")
        .arg(m_editor->groupLabel(c->groupId))
        .arg(clips.size());
}

bool TimelineView::event(QEvent* e)
{
    if (e->type() == QEvent::ToolTip) {
        const auto* help = static_cast<QHelpEvent*>(e);
        QString tip = renderCacheToolTip(help->pos()); // the bar at the top of the ruler
        if (tip.isEmpty()) tip = storyToolTip(help->pos());
        if (tip.isEmpty()) tip = marksToolTip(markGrabAt(help->pos())); // In/Out: timecode and length
        if (tip.isEmpty()) tip = nodeBarToolTip(help->pos()); // a compositing node's time range
        if (help->pos().x() < kHeaderW)
            if (const auto row = rowAt(help->pos().y()); row && micButton(*row).contains(help->pos()))
                tip = T("Aufnahmebereit: die Aufnahmetaste nimmt auf dieser Spur auf (Rechtsklick: Eingang wählen)");
        // A template placeholder: its label, hint and rules
        if (tip.isEmpty() && help->pos().x() >= kHeaderW && help->pos().y() >= kRulerH)
            if (const int id = clipAt(help->pos()))
                if (const Clip* c = TimelineOps::findClip(m_editor->project()->timeline(), id); c && c->slot.isSet())
                    tip = SlotText::tooltip(c->slot, m_editor->project()->format().rate.fps());
        // A grouped clip: its group (after a placeholder's text)
        if (help->pos().x() >= kHeaderW && help->pos().y() >= kRulerH)
            if (const QString group = groupToolTip(clipAt(help->pos())); !group.isEmpty())
                tip = tip.isEmpty() ? group : tip + "\n" + group;
        if (!tip.isEmpty()) QToolTip::showText(help->globalPos(), tip, this);
        else QToolTip::hideText();
        return true;
    }
    if (e->type() == QEvent::NativeGesture && nativeGesture(static_cast<QNativeGestureEvent*>(e))) return true;
    return QWidget::event(e);
}

bool TimelineView::rulerMenu(const QPoint& pos, const QPoint& globalPos)
{
    if (pos.y() >= kRulerH || pos.x() < kHeaderW) return false;
    const Timeline& tl = m_editor->project()->timeline();
    const int frame = std::max(0, int(std::floor(xToFrame(pos.x()))));
    const int fps = std::max(1, m_editor->project()->fps());
    QMenu menu(this);
    addMarksActions(menu, frame); // In/Out here, remove (TimelineMarks.cpp)
    menu.addSeparator();
    const int section = Story::at(tl.sections, frame);
    if (section < 0) {
        // A new section from here: 2 s, up to the next section or the end of the timeline
        int to = frame + 2 * fps;
        for (const StorySection& s : tl.sections)
            if (s.from > frame) to = std::min(to, s.from);
        if (const int end = TimelineOps::endFrame(tl); end > frame) to = std::min(to, end);
        QMenu* add = menu.addMenu(T("Abschnitt hier"));
        for (const QString& name : TimelineStory::kindNames()) {
            const StoryKind kind = *TimelineStory::kindFromName(name);
            connect(add->addAction(T(kindLabel(kind))), &QAction::triggered, this,
                    [this, kind, frame, to] { m_editor->addSection(StorySection{kind, {}, frame, std::max(frame + 1, to)}); });
        }
    } else {
        connect(menu.addAction(T("Abschnitt entfernen")), &QAction::triggered, this,
                [this, frame] { m_editor->removeSectionAt(frame); });
    }
    menu.addSeparator();
    // Marker names: a named marker becomes a chapter of the export (core/Chapters.h)
    const int marker = markerAt(pos);
    const int at = marker >= 0 ? marker : frame;
    connect(menu.addAction(marker >= 0 ? T("Marker benennen…") : T("Marker mit Namen hier…")), &QAction::triggered, this,
            [this, at, marker] {
        bool ok = false;
        const QString old = marker >= 0 ? TimelineOps::markerName(m_editor->project()->timeline(), marker) : QString();
        const QString text = QInputDialog::getText(this, T("Marker benennen"),
                                                   T("Name des Markers bei %1 (wird beim Export ein Kapitel):")
                                                       .arg(TimelineOptions::formatTime(at, m_editor->project()->frameRate())),
                                                   QLineEdit::Normal, old, &ok);
        if (ok) m_editor->setMarkerName(at, text);
    });
    menu.addSeparator();
    if (const int id = noteAt(pos)) {
        bool done = false;
        for (const TimelineNote& n : tl.notes)
            if (n.id == id) done = n.done;
        connect(menu.addAction(done ? T("Notiz wieder offen") : T("Notiz erledigt")), &QAction::triggered, this,
                [this, id, done] { m_editor->setNoteDone(id, !done); });
        connect(menu.addAction(T("Notiz entfernen")), &QAction::triggered, this, [this, id] { m_editor->removeNote(id); });
    } else {
        connect(menu.addAction(T("Notiz hier…")), &QAction::triggered, this, [this, frame] {
            bool ok = false;
            const QString text = QInputDialog::getText(this, T("Notiz"), T("Notiz bei %1:").arg(TimelineOptions::formatTime(frame, m_editor->project()->frameRate())),
                                                       QLineEdit::Normal, {}, &ok);
            if (ok && !text.trimmed().isEmpty()) m_editor->addNote(frame, text.trimmed());
        });
    }
    menu.exec(globalPos);
    return true;
}

bool TimelineView::sectionPress(const QPoint& pos)
{
    bool left = false;
    const int i = sectionEdgeAt(pos, &left);
    if (i < 0) return false;
    m_sectionDrag = i;
    m_sectionLeft = left;
    static int drags = 0; // over all views: a new view must not merge into an older drag's undo step
    m_sectionDrags = ++drags;
    m_drag = Drag::SectionEdge;
    return true;
}

void TimelineView::sectionDrag(const QPoint& pos)
{
    const QVector<StorySection>& sections = m_editor->project()->timeline().sections;
    if (m_sectionDrag < 0 || m_sectionDrag >= sections.size()) return;
    const StorySection s = sections[m_sectionDrag];
    int frame = std::max(0, int(std::lround(xToFrame(pos.x()))));
    frame += snapDelta({frame}, {});
    if (m_sectionLeft) frame = std::min(frame, s.to - 1);
    else frame = std::max(frame, s.from + 1);
    // Up to the neighbor (sections do not overlap): a refused range keeps the last one
    m_editor->setSectionRange(m_sectionDrag, m_sectionLeft ? frame : s.from, m_sectionLeft ? s.to : frame,
                              QString("section-drag-%1").arg(m_sectionDrags));
}
