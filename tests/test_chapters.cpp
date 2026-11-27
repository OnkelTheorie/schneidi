// SPDX-License-Identifier: AGPL-3.0-only
// Chapters from named markers (0.27, core/Chapters.h): the chapters of a range (shifted, clipped, a chapter at 0),
// YouTube's text list and its rules, marker names following ripple edits and saved with the project, the render
// settings round trip, `check`'s soft warning, and real files: MP4 and MKV rendered by `render`, read back with
// ffprobe (whole timeline, a range, chapters off) plus the text list next to the file and the command's answer.

#include "check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Chapters.h"
#include "core/Editor.h"
#include "core/ExportCheck.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/RenderJob.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QLocale>
#include <QProcess>
#include <QPushButton>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUndoStack>
#include <clocale>

namespace {

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        Check::report(false, qPrintable(QString("%1: %2 %3").arg(name, e.code, e.message)), __FILE__, __LINE__);
        return {};
    }
}

Timeline named(const QVector<QPair<int, QString>>& marks)
{
    Timeline tl;
    for (const auto& [frame, name] : marks) {
        tl.markers << frame;
        if (!name.isEmpty()) tl.markerNames.insert(frame, name);
    }
    std::sort(tl.markers.begin(), tl.markers.end());
    return tl;
}

void testRanges()
{
    using Chapters::Chapter;
    // 25 fps: named markers at 10 s and 30 s, a plain one at 20 s (no chapter)
    const Timeline tl = named({{250, "Gameplay"}, {500, ""}, {750, "Ende"}});
    QVector<Chapter> c = Chapters::forRange(tl, 0, 1500, 25);
    CHECK_EQ(c.size(), 3);
    CHECK(c.value(0) == (Chapter{0, 10000, "Intro"})); // a chapter at 0 before the first marker
    CHECK(c.value(1) == (Chapter{10000, 30000, "Gameplay"}));
    CHECK(c.value(2) == (Chapter{30000, 60000, "Ende"}));
    CHECK_EQ(Chapters::youtubeText(c), QString("0:00 Intro\n0:10 Gameplay\n0:30 Ende"));
    CHECK(Chapters::youtubeProblems(c).isEmpty());
    CHECK(Chapters::hasNamed(tl));
    CHECK(!Chapters::hasNamed(tl, 300, 700)); // only the plain marker in there

    // A range from 16 s to 40 s: shifted; it starts inside "Gameplay", so the chapter at 0 is named after it
    c = Chapters::forRange(tl, 400, 1000, 25);
    CHECK_EQ(c.size(), 2);
    CHECK(c.value(0) == (Chapter{0, 14000, "Gameplay"}));
    CHECK(c.value(1) == (Chapter{14000, 24000, "Ende"}));
    CHECK_EQ(Chapters::youtubeProblems(c).size(), 1); // fewer than 3
    // A marker right at the range start is the first chapter itself; a range without named markers has none
    c = Chapters::forRange(tl, 250, 1500, 25);
    CHECK_EQ(c.size(), 2);
    CHECK_EQ(c.value(0).title, QString("Gameplay"));
    CHECK(Chapters::forRange(tl, 0, 200, 25).isEmpty());
    CHECK(Chapters::forRange(tl, 800, 1500, 25).isEmpty()); // only one before it: no chapter boundary inside

    // YouTube's rules: each chapter at least 10 s - the message names the short one
    const Timeline shortOne = named({{0, "Start"}, {100, "Kurz"}, {350, "Rest"}});
    c = Chapters::forRange(shortOne, 0, 1000, 25);
    CHECK_EQ(c.size(), 3);
    const QStringList problems = Chapters::youtubeProblems(c);
    CHECK_EQ(problems.size(), 1);
    CHECK(problems.value(0).contains("Start") && problems.value(0).contains("10 s")); // 4 s long
    // ... and in one line for the status line: the count of short ones, the details stay in youtubeProblems
    CHECK(Chapters::youtubeSummary(Chapters::forRange(tl, 0, 1500, 25)).isEmpty());
    CHECK(Chapters::youtubeSummary(c).contains("1") && !Chapters::youtubeSummary(c).contains('\n'));
    CHECK(Chapters::youtubeSummary(Chapters::forRange(tl, 400, 1000, 25)).contains("3")); // fewer than 3
    // Times: whole seconds; an hour or more with the hour on every line
    CHECK_EQ(Chapters::clock(65400, false), QString("1:05"));
    CHECK_EQ(Chapters::clock(3723000, true), QString("1:02:03"));
    const Timeline longOne = named({{0, "A"}, {25 * 1800, "B"}, {25 * 3700, "C"}});
    CHECK_EQ(Chapters::youtubeText(Chapters::forRange(longOne, 0, 25 * 4000, 25)),
             QString("0:00:00 A\n0:30:00 B\n1:01:40 C"));
    // A name typed with a line break stays on one line
    CHECK_EQ(Chapters::forRange(named({{0, "Teil\neins"}}), 0, 100, 25).value(0).title, QString("Teil eins"));
}

void testNamesFollow()
{
    // A ripple that takes [50, 100) out of an empty timeline: the marker in there goes with its name, the later one
    // moves with its name
    Timeline tl = named({{10, "a"}, {80, "b"}, {200, "c"}});
    TimelineOps::rippleAnnotations(tl, {{100, -50}}, {});
    CHECK_EQ(tl.markers, (QVector<int>{10, 150}));
    CHECK_EQ(tl.markerNames.value(10), QString("a"));
    CHECK_EQ(tl.markerNames.value(150), QString("c"));
    CHECK_EQ(tl.markerNames.size(), 2);
    // Two landing on one frame: one marker, the first name that is not empty
    tl = named({{10, ""}, {20, "zwei"}, {30, "drei"}});
    TimelineOps::moveMarkers(tl, [](int m) { return std::optional<int>(m >= 20 ? 20 : m); });
    CHECK_EQ(tl.markers, (QVector<int>{10, 20}));
    CHECK_EQ(TimelineOps::markerName(tl, 20), QString("zwei"));
    CHECK_EQ(TimelineOps::markerName(tl, 10), QString());
    // A name without its marker counts as none
    tl.markerNames.insert(99, "verwaist");
    CHECK_EQ(TimelineOps::markerName(tl, 99), QString());
}

// The editor: a name sets the marker when there is none, one undo step each; M on a named marker takes the name along
// and undo brings both back; a still image has no scenes (refused before any analysis)
void testEditorMarks()
{
    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    QUndoStack* undo = project.undoStack();
    const int steps = undo->index();
    editor.setMarkerName(100, "  Gameplay ");
    CHECK_EQ(project.timeline().markers, (QVector<int>{100}));
    CHECK_EQ(TimelineOps::markerName(project.timeline(), 100), QString("Gameplay"));
    CHECK_EQ(undo->index(), steps + 1);
    editor.setMarkerName(100, "Gameplay"); // the same name: no step
    CHECK_EQ(undo->index(), steps + 1);
    editor.setMarkerName(100, "");
    CHECK_EQ(project.timeline().markers, (QVector<int>{100})); // the marker stays, without a name
    CHECK(TimelineOps::markerName(project.timeline(), 100).isEmpty());
    CHECK_EQ(undo->index(), steps + 2);
    undo->undo();
    CHECK_EQ(TimelineOps::markerName(project.timeline(), 100), QString("Gameplay"));
    editor.toggleMarker(100); // the marker goes with its name
    CHECK(project.timeline().markers.isEmpty());
    CHECK(project.timeline().markerNames.isEmpty());
    editor.toggleMarker(100); // a new marker there has no name
    CHECK(TimelineOps::markerName(project.timeline(), 100).isEmpty());
    undo->undo();
    undo->undo();
    CHECK_EQ(project.timeline().markers, (QVector<int>{100}));
    CHECK_EQ(TimelineOps::markerName(project.timeline(), 100), QString("Gameplay"));
    undo->undo();
    CHECK(project.timeline().markers.isEmpty());
    CHECK(project.timeline().markerNames.isEmpty());

    // A clip of a still image: no scenes, and why
    const QString still = "/x/logo.png"; // the file does not have to exist
    MediaInfo info{still, "logo.png", 125, true, false, true};
    info.isImage = true;
    project.addMedia(info);
    Timeline tl;
    tl.video.resize(1);
    Clip c;
    c.id = project.newClipId();
    c.mediaPath = still;
    c.out = 124;
    tl.video[0].clips << c;
    project.edit("clip", [&](Timeline& t) { t = tl; });
    QString why;
    CHECK(editor.fileTimesInClip(c.id, {2.0}, &why).isEmpty());
    CHECK(!why.isEmpty());
}

// "Kapitel kopieren" with many short chapters: one short status line (the form keeps its height), every reason in
// the tooltip, the seconds through the locale
void testCopySummary()
{
    Project project;
    Timeline tl = named({{100, "A"}, {200, "B"}, {300, "C"}, {400, "D"}, {500, "E"}});
    tl.video.resize(1);
    Clip c;
    c.id = project.newClipId();
    c.mediaPath = "/x/a.mp4";
    c.out = 1499;
    tl.video[0].clips << c;
    project.edit("clip", [&](Timeline& t) { t = tl; });
    DeliverPanel panel(&project);
    CHECK(panel.copyChapters());
    auto* status = panel.findChild<QLabel*>("renderStatus");
    if (!CHECK(status)) return;
    CHECK(status->text().startsWith("6")); // Intro + A..E
    CHECK(!status->text().contains('\n') && status->text().size() < 60);
    CHECK_EQ(status->toolTip().count('\n'), 4); // Intro, A, B, C, D are 4 s each; E is long
    CHECK(status->toolTip().contains(QLocale().toString(4.0, 'f', 1)));
}

// The chapter rows of the Deliver page: never the widest row of the form (on one line with the copy button they made
// the panel ~45 px wider); a format without chapters greys out the box (the text list still goes); a range inside a
// chapter with no named marker in it has no chapters - the boxes say so, like `render`'s note
int widestOtherRow(QFormLayout* form, const QSet<QWidget*>& skip)
{
    int widest = 0;
    for (int r = 0; r < form->rowCount(); ++r)
        for (auto role : {QFormLayout::FieldRole, QFormLayout::SpanningRole})
            if (QLayoutItem* item = form->itemAt(r, role); item && !skip.contains(item->widget()))
                widest = std::max(widest, item->minimumSize().width());
    return widest;
}

void testDeliverRows(const QString& lang)
{
    I18n::switchTo(lang);
    Project project;
    Timeline tl = named({{250, "Gameplay"}, {1000, "Ende"}});
    tl.video.resize(1);
    Clip c;
    c.id = project.newClipId();
    c.mediaPath = "/x/a.mp4";
    c.out = 1499;
    tl.video[0].clips << c;
    project.edit("clip", [&](Timeline& t) { t = tl; });
    DeliverPanel panel(&project);
    auto* chapters = panel.findChild<QCheckBox*>("renderChapters");
    auto* file = panel.findChild<QCheckBox*>("renderChaptersFile");
    auto* copy = panel.findChild<QPushButton*>("renderCopyChapters");
    auto* row = panel.findChild<QWidget*>("renderChaptersRow");
    auto* copyRow = panel.findChild<QWidget*>("renderCopyChaptersRow");
    auto* format = panel.findChild<QComboBox*>("renderFormat");
    QFormLayout* form = nullptr;
    for (QFormLayout* f : panel.findChildren<QFormLayout*>())
        if (f->indexOf(row) >= 0) form = f;
    if (!CHECK(chapters && file && copy && row && copyRow && format && form)) return;
    panel.ensurePolished();
    const int other = widestOtherRow(form, {row, copyRow});
    CHECK(row->minimumSizeHint().width() <= other);
    CHECK(copyRow->minimumSizeHint().width() <= other);
    CHECK(chapters->isEnabled() && copy->isEnabled());

    // GIF: no chapters in the file - the box greyed out and unchecked with the reason (the choice kept: the text
    // list and the copy button stay); back to MP4 it is checked again. A box the user unchecked stays so
    const int mp4 = format->currentIndex();
    format->setCurrentIndex(format->findData("gif"));
    CHECK(!chapters->isEnabled() && !chapters->isChecked() && !chapters->toolTip().isEmpty());
    CHECK(file->isEnabled() && copy->isEnabled());
    CHECK(panel.settings().chapters);
    format->setCurrentIndex(mp4);
    CHECK(chapters->isEnabled() && chapters->isChecked());
    chapters->click();
    format->setCurrentIndex(format->findData("gif"));
    format->setCurrentIndex(mp4);
    CHECK(!chapters->isChecked() && !panel.settings().chapters);
    chapters->click();
    CHECK(chapters->isChecked() && panel.settings().chapters);

    // In/Out 20 s - 35 s: inside "Gameplay", no named marker in it - no chapters, as the export and `render` see it
    project.edit("marks", [](Timeline& t) {
        t.markIn = 500;
        t.markOut = 874;
    });
    const QString reason = T("Keine Kapitelliste: im Bereich liegt kein benannter Marker.");
    auto* note = panel.findChild<QLabel*>("renderChaptersNote");
    CHECK(!chapters->isEnabled() && !chapters->isChecked() && !copy->isEnabled() && !file->isEnabled());
    CHECK_EQ(chapters->toolTip(), reason);
    CHECK_EQ(file->toolTip(), reason);
    if (CHECK(note)) CHECK(note->isVisibleTo(&panel) && note->text() == reason); // visible, not only in tooltips
    CHECK(panel.settings().chapters); // the choice stays
    CHECK(!panel.copyChapters());
    if (auto* status = panel.findChild<QLabel*>("renderStatus"))
        CHECK_EQ(status->text(), T("Keine Kapitelliste: im Bereich liegt kein benannter Marker."));
    // The page's minimum width: the same with the chapter rows, the note and a long status line as without them
    // (the round-2 click test measured the window; the panel is this page's part of it)
    if (auto* status = panel.findChild<QLabel*>("renderStatus"))
        status->setText(QString(T("Keine Kapitelliste: im Bereich liegt kein benannter Marker.")).repeated(3));
    const auto minWidth = [&panel] {
        // (layout items cache their widgets' sizes: every one asked again)
        for (QWidget* w : panel.findChildren<QWidget*>()) w->updateGeometry();
        for (QLayout* l : panel.findChildren<QLayout*>()) l->invalidate();
        QApplication::processEvents();
        QApplication::processEvents();
        return panel.minimumSizeHint().width();
    };
    const int with = minWidth();
    for (QWidget* w : {row, copyRow, static_cast<QWidget*>(note)})
        if (w) w->hide();
    if (auto* status = panel.findChild<QLabel*>("renderStatus")) status->clear();
    CHECK_EQ(with, minWidth());
    for (QWidget* w : {row, copyRow, static_cast<QWidget*>(note)})
        if (w) w->show();
    // The whole timeline again: its chapters
    panel.findChild<QComboBox*>("renderRange")->setCurrentIndex(0);
    CHECK(chapters->isEnabled() && chapters->isChecked() && copy->isEnabled());
    if (note) CHECK(!note->isVisibleTo(&panel));
    CHECK(panel.copyChapters());
    I18n::switchTo("de");
}


// Presets carry no chapter choice: the panel saves the defaults, and `render preset:` ignores what an older saved
// preset says (here: chapters off and the text list on)
void testPresetsKeepChapters()
{
    Project project;
    DeliverPanel panel(&project);
    RenderSettings off = panel.settings(); // (no named markers here: the box is greyed out, the choice through setSettings)
    off.chapters = false;
    panel.setSettings(off);
    CHECK(!panel.settings().chapters);
    CHECK(panel.savePreset("Ohne Kapitel"));
    bool found = false;
    for (const RenderPreset& p : RenderPresets::loadUser())
        if (p.name == "Ohne Kapitel") {
            found = true;
            CHECK(p.settings.chapters && !p.settings.chaptersFile);
        }
    CHECK(found);
}

void testSettings()
{
    RenderSettings s;
    CHECK(s.chapters && !s.chaptersFile);           // on by default: only named markers make chapters
    CHECK(!s.toJson().contains("chapters"));        // the default is not written
    CHECK(RenderSettings::fromJson(QJsonObject{{"format", "h264"}}).chapters); // older files: on
    s.chapters = false;
    CHECK(RenderSettings::fromJson(s.toJson()) == s);
    CHECK(s != RenderSettings{});
    s.chapters = s.chaptersFile = true;
    CHECK(RenderSettings::fromJson(s.toJson()) == s);
    CHECK(s.toJson().value("chaptersFile").toBool());
    CHECK(s.canChapters());
    CHECK(s.canChapters("/x/a.mkv"));
    CHECK(!s.canChapters("/x/a.avi"));
    s.format = "gif";
    CHECK(!s.canChapters());
    s.format = "wav";
    CHECK(!s.canChapters());
    s.format = "aac"; // M4A: chapters for a podcast
    CHECK(s.canChapters());
    CHECK_EQ(chaptersFilePath("/x/y/video.mp4"), QString("/x/y/video.chapters.txt"));
}

void testCheck()
{
    const ProjectFormat f{640, 360, {25, 1}};
    CHECK(ExportCheck::chapters(named({{250, "A"}, {750, "B"}}), 0, 1500, f).isEmpty()); // with Intro: 3, each >= 10 s
    const QVector<ExportCheck::Issue> fine = ExportCheck::chapters(named({{0, "A"}, {250, "B"}, {750, "C"}}), 0, 1500, f);
    CHECK(fine.isEmpty());
    const QVector<ExportCheck::Issue> two = ExportCheck::chapters(named({{0, "A"}, {750, "B"}}), 0, 1500, f);
    if (CHECK_EQ(two.size(), 1)) {
        CHECK_EQ(two[0].check, QString("chapters_youtube"));
        CHECK(two[0].severity == ExportCheck::Severity::Info); // soft: the file has its chapters anyway
    }
    CHECK(ExportCheck::chapters(named({{100, ""}}), 0, 1500, f).isEmpty()); // no named marker: nothing to say
}

// ffprobe's chapters of a file: start seconds and titles
struct Probed {
    QVector<double> starts;
    QStringList titles;
};
Probed chaptersOf(const QString& path)
{
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-show_chapters", "-of", "json", path});
    p.waitForFinished(30000);
    Probed out;
    for (const QJsonValue& v : QJsonDocument::fromJson(p.readAllStandardOutput()).object().value("chapters").toArray()) {
        out.starts << v.toObject().value("start_time").toString().toDouble();
        out.titles << v.toObject().value("tags").toObject().value("title").toString();
    }
    return out;
}

bool near(double a, double b) { return std::abs(a - b) < 0.05; }

void testRender(const QString& dir)
{
    const QString media = Check::makeMedia(QDir(dir).filePath("src.mp4"),
                                           {"-f", "lavfi", "-i", "testsrc2=size=160x90:rate=25:duration=40", "-f", "lavfi",
                                            "-i", "sine=frequency=440:duration=40", "-c:v", "libx264", "-preset",
                                            "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
    if (!CHECK(!media.isEmpty())) return;
    const QString project = QDir(dir).filePath("p.schneidi");
    run("new", {{"project", project}, {"media", QJsonArray{media}}});
    run("edit", {{"project", project},
                 {"ops", QString(R"([{"op":"insert","media":"%1","at":0},{"op":"marker","at":"10s","name":"Gameplay"},
                                    {"op":"marker","at":"25s","name":"Ende"},{"op":"marker","at":"5s"}])")
                             .arg(media)}});
    const QJsonObject info = run("info", {{"project", project}});
    CHECK_EQ(info["timeline"].toObject()["marker_names"].toObject().size(), 2);
    // A name later and a name taken away (the marker stays, without one)
    run("edit", {{"project", project}, {"ops", R"([{"op":"marker","at":"5s","name":"Weg"},{"op":"marker","at":"5s","name":""}])"}});
    CHECK_EQ(run("info", {{"project", project}})["timeline"].toObject()["marker_names"].toObject().size(), 2);

    // MP4 with the text list: three chapters (Intro added at 0), the answer lists them
    const QString mp4 = QDir(dir).filePath("out.mp4");
    QJsonObject o = run("render", {{"project", project}, {"out", mp4}, {"chapters", "txt"}});
    const QJsonArray list = o["chapters"].toArray();
    CHECK_EQ(list.size(), 3);
    CHECK_EQ(list.at(1).toObject()["title"].toString(), QString("Gameplay"));
    CHECK_EQ(list.at(2).toObject()["time"].toString(), QString("0:25"));
    CHECK_EQ(o["chapters_text"].toString(), QString("0:00 Intro\n0:10 Gameplay\n0:25 Ende"));
    CHECK(!o.contains("chapters_youtube")); // 10 s, 15 s, 15 s: YouTube shows them
    CHECK_EQ(o["chapters_txt"].toString(), QDir(dir).filePath("out.chapters.txt"));
    {
        QFile txt(QDir(dir).filePath("out.chapters.txt"));
        CHECK(txt.open(QIODevice::ReadOnly));
        CHECK_EQ(QString::fromUtf8(txt.readAll()), QString("0:00 Intro\n0:10 Gameplay\n0:25 Ende\n"));
    }
    Probed p = chaptersOf(mp4);
    if (CHECK_EQ(p.starts.size(), 3)) {
        CHECK(near(p.starts[0], 0) && near(p.starts[1], 10) && near(p.starts[2], 25));
        CHECK_EQ(p.titles, (QStringList{"Intro", "Gameplay", "Ende"}));
    }
    // MKV
    const QString mkv = QDir(dir).filePath("out.mkv");
    o = run("render", {{"project", project}, {"out", mkv}});
    CHECK_EQ(o["chapters"].toArray().size(), 3);
    CHECK(!o.contains("chapters_txt"));
    p = chaptersOf(mkv);
    if (CHECK_EQ(p.starts.size(), 3)) CHECK(near(p.starts[1], 10) && near(p.starts[2], 25));
    CHECK_EQ(p.titles.value(2), QString("Ende"));
    // A range 12 s - 30 s: shifted, the first at 0 named after the chapter it starts in; YouTube wants 3
    const QString range = QDir(dir).filePath("range.mp4");
    o = run("render", {{"project", project}, {"out", range}, {"from", "12s"}, {"to", "30s"}});
    CHECK(o["chapters_youtube"].toArray().size() >= 1);
    p = chaptersOf(range);
    if (CHECK_EQ(p.starts.size(), 2)) {
        CHECK(near(p.starts[0], 0) && near(p.starts[1], 13));
        CHECK_EQ(p.titles, (QStringList{"Gameplay", "Ende"}));
    }
    // A range behind the timeline end (40 s) whose only named marker lies behind the end: the video renders, without
    // a list and with a note (it failed with "Keine Kapitel" when the range was not cut to the end)
    run("edit", {{"project", project}, {"ops", R"([{"op":"marker","at":"50s","name":"Danach"}])"}});
    const QString behind = QDir(dir).filePath("behind.mp4");
    o = run("render", {{"project", project}, {"out", behind}, {"from", "26s"}, {"to", "60s"}, {"chapters", "txt"}});
    CHECK(QFileInfo::exists(behind));
    CHECK(!o.contains("chapters") && !o.contains("chapters_txt"));
    CHECK(!QFileInfo::exists(QDir(dir).filePath("behind.chapters.txt")));
    CHECK(QJsonDocument(o["notes"].toArray()).toJson().contains("no chapters"));
    run("edit", {{"project", project}, {"ops", R"([{"op":"marker","at":"50s","remove":true}])"}});
    // A range inside "Ende" (from 25 s) without a named marker in it: no chapters, and the note says why (the app's
    // Deliver page greys the boxes out with the same reason)
    o = run("render", {{"project", project}, {"out", QDir(dir).filePath("inside.mp4")}, {"from", "27s"}, {"to", "31s"},
                       {"chapters", true}});
    CHECK(!o.contains("chapters"));
    CHECK(QJsonDocument(o["notes"].toArray()).toJson().contains("no named marker inside the range"));
    // A user preset saved before presets left chapters alone (chapters off, the text list on): ignored
    {
        RenderPreset old{"Alt mit Liste", {}, false};
        old.settings.format = "h264";
        old.settings.chapters = false;
        old.settings.chaptersFile = true;
        if (CHECK(RenderPresets::saveUser(RenderPresets::loadUser() << old))) {
            const QString viaPreset = QDir(dir).filePath("preset.mp4");
            o = run("render", {{"project", project}, {"out", viaPreset}, {"preset", "Alt mit Liste"}});
            CHECK_EQ(o["chapters"].toArray().size(), 3); // in the file, as by default
            CHECK(!o.contains("chapters_txt"));
            CHECK(!QFileInfo::exists(QDir(dir).filePath("preset.chapters.txt")));
            CHECK_EQ(chaptersOf(viaPreset).starts.size(), 3);
        }
    }
    // A format without chapters while there are named markers: the note says the format is the reason
    o = run("render", {{"project", project}, {"out", QDir(dir).filePath("sound.wav")}, {"format", "wav"}, {"chapters", true}});
    CHECK(QJsonDocument(o["notes"].toArray()).toJson().contains("takes none"));
    // The MCP schema takes the boolean the docs show, and "txt"
    if (const Cli::Command* render = Cli::find("render"))
        CHECK(Cli::inputSchema(*render)["properties"].toObject()["chapters"].toObject()["type"].toArray().contains("boolean"));

    // Off: none in the file, none in the answer
    const QString off = QDir(dir).filePath("off.mp4");
    o = run("render", {{"project", project}, {"out", off}, {"chapters", false}});
    CHECK(!o.contains("chapters"));
    CHECK(chaptersOf(off).starts.isEmpty());

    // check: three good chapters say nothing; a short fourth one a soft note (not when chapters are off)
    const auto has = [](const QJsonObject& r) {
        for (const QJsonValue& v : r["issues"].toArray())
            if (v.toObject()["check"].toString() == "chapters_youtube") return true;
        return false;
    };
    CHECK(!has(run("check", {{"source", project}, {"sound", false}})));
    run("edit", {{"project", project}, {"ops", R"([{"op":"marker","at":"30s","name":"Kurz"},{"op":"marker","at":"33s","name":"Schluss"}])"}});
    CHECK(has(run("check", {{"source", project}, {"sound", false}})));
    CHECK(!has(run("check", {{"source", project}, {"sound", false}, {"chapters", false}})));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("chapters");
    testRanges();
    testNamesFollow();
    testSettings();
    testCheck();
    testEditorMarks();
    testPresetsKeepChapters();
    testCopySummary();
    testDeliverRows("de");
    testDeliverRows("ru");
    if (!Check::haveFfmpeg() || QStandardPaths::findExecutable("ffprobe").isEmpty())
        return Check::skip("ffmpeg/ffprobe nicht gefunden");
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testRender(tmp.path());
    return Check::result();
}
