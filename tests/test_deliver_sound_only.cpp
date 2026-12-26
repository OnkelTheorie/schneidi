// SPDX-License-Identifier: AGPL-3.0-only
// Deliver on a timeline with only sound (a mix of two songs) offers MP3 by itself, and the video settings again once
// there is a picture. What the user chose by hand stays.
#include "check.h"

#include "app/ProjectSettingsDialog.h"
#include "core/Editor.h"
#include "core/Project.h"
#include "core/RenderJob.h"
#include "core/Selection.h"
#include "engine/HardwareEncoders.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QComboBox>
#include <QTemporaryDir>

namespace {

Timeline songs()
{
    Timeline tl;
    tl.video.resize(1);
    tl.audio.resize(2);
    for (int i = 0; i < 2; ++i) {
        tl.audio[i].kind = TrackKind::Audio;
        Clip c;
        c.id = i + 1;
        c.mediaPath = "/x/song.mp3";
        c.out = 99;
        tl.audio[i].clips << c;
    }
    return tl;
}

void load(Project& p, const Timeline& tl)
{
    p.load(ProjectData{ProjectFormat{}, 0, p.media(), {}, tl, 100, 100});
}

// What the format box does when the user picks an entry
void pick(DeliverPanel& panel, const QString& id)
{
    auto* box = panel.findChild<QComboBox*>("renderFormat");
    box->setCurrentIndex(box->findData(id));
    emit box->activated(box->currentIndex());
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("deliver-sound-only");
    if (!HardwareEncoders::formatAvailable("mp3")) return 77; // an FFmpeg without LAME
    Project project;
    project.addMedia(MediaInfo{"/x/song.mp3", "song.mp3", 5000, false, true, false});
    Selection sel;
    Editor ed(&project, &sel);
    DeliverPanel panel(&project);
    const auto format = [&] { return panel.settings().format; };
    const auto show = [&] {
        panel.hide();
        panel.show();
        QApplication::processEvents();
    };
    const RenderSettings start = panel.settings();
    CHECK_EQ(start.format, QString("h264"));

    // Nothing on the timeline: the high frame rates can be chosen too (they ended at 60, a timeline of a 120 fps
    // recording was the only way to more)
    {
        auto* rate = panel.findChild<QComboBox*>("renderRate");
        for (const FrameRate& r : {FrameRate{48, 1}, FrameRate{60, 1}, FrameRate{100, 1}, FrameRate{120, 1}})
            CHECK(rate->findData(QSize(r.num, r.den)) > 0);
        rate->setCurrentIndex(std::max(0, rate->findData(QSize(120, 1))));
        CHECK_EQ(panel.settings().rateNum, 120);
        rate->setCurrentIndex(0);
        CHECK_EQ(nearestFrameRate(118).num, 60); // offered, never rounded to
        ProjectSettingsDialog dialog(ProjectFormat{}, false, nullptr);
        CHECK(dialog.findChild<QComboBox*>("projectRate")->findData(QSize(120, 1)) >= 0);
    }
    // Nothing on the timeline: as ever
    show();
    CHECK_EQ(format(), QString("h264"));
    // Two songs: MP3, already while the page is open
    load(project, songs());
    QApplication::processEvents();
    CHECK_EQ(format(), QString("mp3"));
    // A title comes in: the video settings of before
    ed.addTitle(0);
    QApplication::processEvents();
    CHECK_EQ(format(), QString("h264"));
    CHECK(panel.settings() == start);
    project.undoStack()->undo();
    QApplication::processEvents();
    CHECK_EQ(format(), QString("mp3"));

    // Chosen by hand: stays, whatever comes
    pick(panel, "wav");
    show();
    CHECK_EQ(format(), QString("wav"));
    ed.addTitle(0);
    show();
    CHECK_EQ(format(), QString("wav"));
    project.undoStack()->undo();

    // Another project with only sound: offered anew
    pick(panel, "h265");
    panel.setProjectFile("/x/other.schneidi", true);
    load(project, songs());
    show();
    CHECK_EQ(format(), QString("mp3"));
    // and a picture brings back H.265, the user's last choice
    ed.addTitle(0);
    show();
    CHECK_EQ(format(), QString("h265"));

    // A click on a box about the timeline while MP3 is offered survives the way back; so does the way back itself when
    // the window is rebuilt (language, theme): the new panel gets the settings and how they came about
    project.undoStack()->undo();
    panel.setProjectFile("/x/third.schneidi", true);
    show();
    CHECK_EQ(format(), QString("mp3"));
    RenderSettings kept = panel.settings();
    kept.keepEmptyStart = true;
    panel.setSettings(kept);
    DeliverPanel rebuilt(&project);
    rebuilt.setSettings(panel.settings());
    rebuilt.setFormatChoice(panel.formatChoice());
    ed.addTitle(0);
    rebuilt.show();
    QApplication::processEvents();
    CHECK_EQ(rebuilt.settings().format, QString("h265"));
    CHECK(rebuilt.settings().keepEmptyStart);
    return Check::result();
}
