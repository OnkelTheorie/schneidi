// SPDX-License-Identifier: AGPL-3.0-only
// Inspector: section "Speed" on the Video and Audio page (the full choice is the dialog, Ctrl+R).
#include "ui/Inspector.h"

#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/TimelineOps.h"
#include "ui/InspectorDetail.h"
#include "ui/ScrubField.h"

#include <QCheckBox>
#include <QGridLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QToolButton>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace {

// As the field shows it: a click into it without a new number is no change (1/3 shows as 33.33 %)
bool shownAs(double speed, double percent) { return std::lround(speed * 10000) == std::lround(percent * 100); }

} // namespace

void Inspector::buildSpeedSection(QVBoxLayout* page, TrackKind kind)
{
    Section s = addSection(page, kind, T("Geschwindigkeit"), {});
    auto* field = new ScrubField(1, 10000, 0.5, 2);
    field->setObjectName("inspector_speed");
    field->setSuffix(" %");
    field->setShrinkable(true);
    field->setToolTip(T("100 % = wie aufgenommen, weniger = langsamer. Nachfolgende Clips rücken mit. Rückwärts, Standbild "
                        "und ohne Nachrücken: Rechtsklick auf den Clip › Clip-Geschwindigkeit ändern…"));
    const auto setSpeed = [this, kind](double percent) {
        Editor::Retime r;
        r.speed = percent / 100;
        r.speedOnly = true;
        m_editor->setClipSpeed(selectedIds(kind), r, true);
        refresh(); // nothing changed (a locked track): the field shows the clip's speed again
    };
    // The clip's length and the clips after it change with the speed: applied once, when the drag or the typing ends.
    // Until then no refresh (playback, an analysis) puts the old number back
    const auto changing = std::make_shared<bool>(false);
    field->onChange = [changing](double) { *changing = true; };
    field->onFinish = [this, kind, field, changing, setSpeed] {
        if (!std::exchange(*changing, false)) return;
        if (const Clip* c = primary(kind); c && !shownAs(c->speed, field->value())) setSpeed(field->value());
    };
    s.grid->addWidget(rowLabel(T("Geschwindigkeit")), s.rows, 0);
    s.grid->addWidget(field, s.rows, 1, Qt::AlignRight);
    s.grid->addWidget(resetButton([this, kind, setSpeed] {
        const QVector<int> ids = selectedIds(kind); // each clip, not only the one shown
        if (std::any_of(ids.begin(), ids.end(), [this](int id) {
                const Clip* c = TimelineOps::findClip(m_editor->project()->timeline(), id);
                return c && !c->freeze && c->ramp.isEmpty() && c->speed != 1.0;
            }))
            setSpeed(100);
    }), s.rows, 2);
    ++s.rows;

    QCheckBox* pitch = nullptr;
    if (kind == TrackKind::Audio) {
        pitch = new QCheckBox(T("Tonhöhe halten"));
        pitch->setObjectName("inspector_keep_pitch");
        pitch->setFocusPolicy(Qt::NoFocus);
        connect(pitch, &QCheckBox::toggled, this, [this, kind](bool on) {
            apply(kind, {}, T("Tonhöhe halten"), [on](Clip& c) { c.keepPitch = on; });
        });
        s.grid->addWidget(pitch, s.rows, 1);
        ++s.rows;
    }
    m_refreshers << [this, kind, field, changing, pitch, s] {
        const Clip* c = primary(kind);
        // A speed ramp has no single speed; its points are in the timeline
        const bool show = c && m_editor->canRetime(c->id) && c->ramp.isEmpty();
        s.header->setVisible(show);
        s.body->setVisible(show && !s.body->property("collapsed").toBool());
        if (!show) return;
        if (!*changing) field->setValue(c->speed * 100);
        if (!pitch) return;
        const QSignalBlocker b(pitch);
        pitch->setChecked(c->keepPitch);
        pitch->setVisible(c->speed != 1.0); // at 100 % there is nothing to keep
    };
}
