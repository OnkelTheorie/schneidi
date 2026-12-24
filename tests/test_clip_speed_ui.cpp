// SPDX-License-Identifier: AGPL-3.0-only
// Clip speed in the UI: the dialog (Ctrl+R) takes a typed number at once, without a click into the field first, and
// the Inspector has the speed of the selected clip on its Video and Audio page (one undo step per change; the other
// selected clips keep their own direction).
#include "check.h"

#include "app/ClipSpeedDialog.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "ui/Inspector.h"
#include "ui/ScrubField.h"

#include <QApplication>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QTest>
#include <QToolButton>

#include <cmath>

namespace {

void dialogTakesTypingAtOnce()
{
    ClipSpeedDialog dlg(Editor::Retime{}, 100, 60);
    dlg.show();
    dlg.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&dlg));
    QWidget* focus = dlg.focusWidget();
    if (!CHECK(focus)) return;
    for (const char c : {'5', '0'}) QTest::keyClick(focus, c);
    QTest::keyClick(focus, Qt::Key_Return);
    CHECK(std::abs(dlg.retime().speed - 0.5) < 1e-9);
    CHECK(dlg.result() == QDialog::Accepted);
}

// Two places after the comma: 131 to 125 BPM is 95.42 %; 95.4 % is 33 ms late after two and a half minutes
void dialogKeepsHundredths()
{
    ClipSpeedDialog dlg(Editor::Retime{}, 100, 60);
    auto* percent = dlg.findChild<QDoubleSpinBox*>("SpeedPercent");
    if (!CHECK(percent)) return;
    percent->setValue(95.42);
    CHECK(std::abs(dlg.retime().speed - 0.9542) < 1e-9);
}

struct Fixture {
    Project project;
    Selection sel;
    Editor editor{&project, &sel};
    Clip song, back;

    Fixture()
    {
        project.addMedia(MediaInfo{"/x/song.mp3", "song.mp3", 5000, false, true, false});
        Timeline tl;
        tl.video.resize(1);
        tl.audio.resize(1);
        song.id = project.newClipId();
        song.mediaPath = "/x/song.mp3";
        song.in = 100;
        song.out = 199;
        back = song;
        back.id = project.newClipId();
        back.start = 1000;
        back.reverse = true;
        back.keepPitch = false;
        tl.audio[0].clips << song << back;
        project.load(ProjectData{ProjectFormat{}, 0, project.media(), {}, tl, back.id, 0});
    }
    const Clip& clip(int id) const { return *TimelineOps::findClip(project.timeline(), id); }
};

ScrubField* shownField(Inspector& insp)
{
    for (QLineEdit* e : insp.findChildren<QLineEdit*>("inspector_speed"))
        if (e->isVisible()) return dynamic_cast<ScrubField*>(e);
    return nullptr;
}

void type(ScrubField* field, const char* text)
{
    QTest::mouseClick(field, Qt::LeftButton);
    QTest::keyClicks(field, text);
    QTest::keyClick(field, Qt::Key_Return);
}

void inspectorChangesSpeed()
{
    Fixture f;
    Inspector insp(&f.editor);
    insp.show();
    f.sel.set({f.song.id});
    QApplication::processEvents();
    ScrubField* field = shownField(insp);
    if (!CHECK(field)) return;
    CHECK(field->value() == 100);

    type(field, "50");
    CHECK(f.clip(f.song.id).speed == 0.5);
    CHECK(f.clip(f.song.id).length() == 200);
    f.project.undoStack()->undo(); // one step
    CHECK(f.clip(f.song.id).speed == 1.0);
    CHECK(f.clip(f.song.id).length() == 100);
    CHECK(field->value() == 100);

    // A click without a new number changes nothing, also where the field rounds (1/3 shows as 33.33 %)
    f.editor.setClipSpeed({f.song.id}, {1.0 / 3}, true);
    const int steps = f.project.undoStack()->index();
    QTest::mouseClick(field, Qt::LeftButton);
    QTest::keyClick(field, Qt::Key_Return);
    CHECK(f.clip(f.song.id).speed == 1.0 / 3);
    CHECK(f.project.undoStack()->index() == steps);
}

void inspectorKeepsTheOthersDirection()
{
    Fixture f;
    Inspector insp(&f.editor);
    insp.show();
    f.sel.set({f.song.id, f.back.id});
    QApplication::processEvents();
    ScrubField* field = shownField(insp);
    if (!CHECK(field)) return;
    type(field, "200");
    CHECK(f.clip(f.song.id).speed == 2.0 && !f.clip(f.song.id).reverse && f.clip(f.song.id).keepPitch);
    CHECK(f.clip(f.back.id).speed == 2.0 && f.clip(f.back.id).reverse && !f.clip(f.back.id).keepPitch);
}

void inspectorKeepsPitchOrNot()
{
    Fixture f;
    Inspector insp(&f.editor);
    insp.show();
    f.sel.set({f.song.id});
    QApplication::processEvents();
    auto* pitch = insp.findChild<QCheckBox*>("inspector_keep_pitch");
    if (!CHECK(pitch)) return;
    CHECK(!pitch->isVisible()); // nothing to choose at 100 %
    type(shownField(insp), "80");
    CHECK(pitch->isVisible() && pitch->isChecked());
    pitch->click();
    CHECK(!f.clip(f.song.id).keepPitch);
    CHECK(f.clip(f.song.id).speed == 0.8);
}

// A selection with a clip that has a speed ramp: the ramp stays (one number would throw it away unasked)
void inspectorLeavesRampsAlone()
{
    Fixture f;
    f.editor.addSpeedPoint(f.back.id, f.clip(f.back.id).start + 40);
    f.editor.setSegmentSpeed(f.back.id, 1, 0.5);
    const auto ramp = f.clip(f.back.id).ramp;
    const int length = f.clip(f.back.id).length();
    if (!CHECK(!ramp.isEmpty())) return;
    Inspector insp(&f.editor);
    insp.show();
    f.sel.set({f.song.id, f.back.id});
    QApplication::processEvents();
    type(shownField(insp), "80");
    CHECK(f.clip(f.song.id).speed == 0.8);
    CHECK(f.clip(f.back.id).ramp == ramp && f.clip(f.back.id).length() == length);

    // Only ramped clips: nothing happens, no empty undo step
    const int steps = f.project.undoStack()->index();
    Editor::Retime r;
    r.speed = 0.8;
    r.speedOnly = true;
    f.editor.setClipSpeed({f.back.id}, r, true);
    CHECK(f.project.undoStack()->index() == steps);
}

// The arrow takes every selected clip back to 100 %, also when the first one already is
void inspectorResetsAll()
{
    Fixture f;
    Editor::Retime r;
    r.speed = 0.5;
    r.speedOnly = true;
    f.editor.setClipSpeed({f.back.id}, r, true);
    Inspector insp(&f.editor);
    insp.show();
    f.sel.set({f.song.id, f.back.id});
    QApplication::processEvents();
    ScrubField* field = shownField(insp);
    if (!CHECK(field)) return;
    CHECK(field->value() == 100);
    auto* reset = field->parentWidget()->findChild<QToolButton*>();
    if (!CHECK(reset)) return;
    reset->click();
    CHECK(f.clip(f.back.id).speed == 1.0);
    const int steps = f.project.undoStack()->index();
    reset->click(); // nothing left to do: no undo step
    CHECK(f.project.undoStack()->index() == steps);

    // Backwards at 100 %: the pitch stays by itself, no choice shown
    f.sel.set({f.back.id});
    QApplication::processEvents();
    auto* pitch = insp.findChild<QCheckBox*>("inspector_keep_pitch");
    CHECK(pitch && !pitch->isVisible());
}

} // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    dialogTakesTypingAtOnce();
    dialogKeepsHundredths();
    inspectorChangesSpeed();
    inspectorKeepsTheOthersDirection();
    inspectorKeepsPitchOrNot();
    inspectorLeavesRampsAlone();
    inspectorResetsAll();
    return Check::result();
}
