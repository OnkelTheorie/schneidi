// SPDX-License-Identifier: AGPL-3.0-only
// Scrolling titles (0.27, TitleStyle::scroll, core/ScrollTitle.h): the position over time as a pure function (first
// frame fully below, last frame fully out, hold = the last block stops in the middle; a longer clip moves slower),
// lines split into columns, the rendered roll moving by the expected amount per frame with sub-pixel steps (the
// text's centre of mass moves by the same fraction every frame, no whole-pixel stutter), a crawl along the bottom,
// a 200-line text (tiles: a middle frame right, fast), the edit op `title` with scroll, `info`, the project file round
// trip (unset = not written, unknown = still) and the built-in credits (Editor::addCredits).
// SCHNEIDI_PICTURE_DUMP=<folder>: saves the rendered pictures there to look at.
#include "render_check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/ScrollTitle.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "ui/Inspector.h"

#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QVBoxLayout>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QTest>
#include <QElapsedTimer>
#include <QFile>
#include <QFont>
#include <QFontMetricsF>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <clocale>
#include <cmath>

#define CHECK_NEAR(a, b, tol) CHECK(std::abs(double(a) - double(b)) <= (tol))

namespace {

const ProjectFormat kFormat{640, 360, {25, 1}};

Clip titleClip(const TitleStyle& st, int length)
{
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Title;
    c.out = length - 1;
    c.title = st;
    return c;
}

QImage render(const Clip& c, int frame, const QString& name)
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    const QImage img = Check::renderFrame(tl, kFormat, frame, {}, true);
    if (const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP"); !dump.isEmpty() && !img.isNull())
        img.save(QString("%1/scroll-%2-%3.png").arg(dump, name).arg(frame));
    return img;
}

// The middle row of the lowest band of rows with content
double lowestBand(const QImage& rgba)
{
    const QImage img = rgba.convertToFormat(QImage::Format_RGBA8888);
    int bottom = -1, top = -1;
    for (int y = img.height() - 1; y >= 0; --y) {
        bool any = false;
        for (int x = 0; x < img.width() && !any; ++x) any = img.constScanLine(y)[4 * x + 3] > 0;
        if (any && bottom < 0) bottom = y;
        if (!any && bottom >= 0) {
            top = y + 1;
            break;
        }
    }
    return bottom < 0 ? -1 : (std::max(0, top) + bottom) / 2.0;
}

// Sum of alpha per row
QVector<double> rowProfile(const QImage& rgba)
{
    const QImage img = rgba.convertToFormat(QImage::Format_RGBA8888);
    QVector<double> p(img.height(), 0);
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x) p[y] += img.constScanLine(y)[4 * x + 3];
    return p;
}

// Alpha-weighted centre of the picture's content and its total alpha
struct Mass {
    double x = 0, y = 0, sum = 0;
};
Mass massOf(const QImage& rgba)
{
    Mass m;
    const QImage img = rgba.convertToFormat(QImage::Format_RGBA8888);
    for (int y = 0; y < img.height(); ++y) {
        const uchar* row = img.constScanLine(y);
        for (int x = 0; x < img.width(); ++x) {
            const double a = row[4 * x + 3];
            m.x += a * x;
            m.y += a * y;
            m.sum += a;
        }
    }
    if (m.sum > 0) m.x /= m.sum, m.y /= m.sum;
    return m;
}

TitleStyle roll(const QString& text)
{
    TitleStyle st;
    st.text = text;
    st.size = 40;
    st.bold = true;
    st.scroll = TitleScroll::Roll;
    return st;
}

void testPositions()
{
    std::printf("positions\n");
    using ScrollTitle::position;
    // Roll in a 360-high picture, a 200-high block, 101 frames: 5.6 px per frame
    CHECK_NEAR(position(TitleScroll::Roll, false, 0, 101, 25, 200, 360, 0), 360, 1e-9); // just below
    CHECK_NEAR(position(TitleScroll::Roll, false, 100, 101, 25, 200, 360, 0), -200, 1e-9); // just above: out
    CHECK_NEAR(position(TitleScroll::Roll, false, 50, 101, 25, 200, 360, 0), 80, 1e-9);
    CHECK_NEAR(position(TitleScroll::Roll, false, 10.5, 101, 25, 200, 360, 0), 360 - 5.6 * 10.5, 1e-9); // sub-frame
    CHECK_NEAR(position(TitleScroll::Roll, false, 200, 101, 25, 200, 360, 0), -200, 1e-9);           // held in the clip
    CHECK_NEAR(ScrollTitle::speed(101, 200, 360), 5.6, 1e-9);
    CHECK(ScrollTitle::speed(201, 200, 360) < ScrollTitle::speed(101, 200, 360)); // longer = slower
    // Hold: 2 s at 25 fps = 50 frames (at most a third of the clip); stops at stopAt and stays
    CHECK_EQ(ScrollTitle::holdFrames(301, 25), 50);
    CHECK_EQ(ScrollTitle::holdFrames(61, 25), 20);
    CHECK_NEAR(position(TitleScroll::Roll, true, 0, 301, 25, 900, 360, -300), 360, 1e-9);
    CHECK_NEAR(position(TitleScroll::Roll, true, 250, 301, 25, 900, 360, -300), -300, 1e-9);
    CHECK_NEAR(position(TitleScroll::Roll, true, 300, 301, 25, 900, 360, -300), -300, 1e-9);
    CHECK_NEAR(position(TitleScroll::Roll, true, 125, 301, 25, 900, 360, -300), 30, 1e-9);
    // Crawl: from the right edge out to the left
    CHECK_NEAR(position(TitleScroll::Crawl, false, 0, 51, 25, 1000, 640, 0), 640, 1e-9);
    CHECK_NEAR(position(TitleScroll::Crawl, false, 50, 51, 25, 1000, 640, 0), -1000, 1e-9);
    CHECK_NEAR(position(TitleScroll::Crawl, true, 50, 51, 25, 1000, 640, 0), -1000, 1e-9); // hold is a roll's
    // Lines
    const ScrollTitle::Line tab = ScrollTitle::splitLine("Regie\tAnna Berg");
    CHECK(tab.columns && tab.left == "Regie" && tab.right == "Anna Berg");
    const ScrollTitle::Line dash = ScrollTitle::splitLine("Kamera - Ben - Zweit");
    CHECK(dash.columns && dash.left == "Kamera" && dash.right == "Ben - Zweit");
    CHECK(!ScrollTitle::splitLine("Danke-schön").columns);
    CHECK(ScrollTitle::splitLine("  ").blank());
    CHECK_EQ(ScrollTitle::lastBlockStart(ScrollTitle::rollLines("A\nB\n\nC\nD\n\n")), 3);
    CHECK_EQ(ScrollTitle::lastBlockStart(ScrollTitle::rollLines("A\nB")), 0);
    CHECK_EQ(ScrollTitle::crawlText("Eins\n\n Zwei \nDrei\tvier"), QString("Eins   •   Zwei   •   Drei vier"));
}

void testRollRender()
{
    std::printf("roll render\n");
    const Clip c = titleClip(roll("Erste Zeile\nZweite\nDritte"), 100);
    CHECK_EQ(massOf(render(c, 0, "roll")).sum, 0.0);  // first frame: below the picture
    CHECK_EQ(massOf(render(c, 99, "roll")).sum, 0.0); // last frame: out at the top
    // Frames where the block is wholly in the picture: the centre moves up by the same amount every frame, a
    // fraction of a pixel included (the speed here is not a whole number)
    QVector<double> ys;
    double total = 0;
    for (int f = 30; f <= 45; ++f) {
        const Mass m = massOf(render(c, f, "roll"));
        ys << m.y;
        total = std::max(total, m.sum);
    }
    QVector<double> steps;
    for (int i = 1; i < ys.size(); ++i) steps << ys[i - 1] - ys[i];
    double mean = 0, worst = 0;
    for (double s : steps) mean += s / steps.size();
    for (double s : steps) worst = std::max(worst, std::abs(s - mean));
    std::printf("       %.3f px per frame, steps off by at most %.3f px\n", mean, worst);
    CHECK(mean > 3 && mean < 8);
    CHECK(std::abs(mean - std::round(mean)) > 0.05); // a fractional speed …
    CHECK(worst < 0.06);                             // … still moved evenly (no 5, 6, 5, 6 stepping)
    // Columns: role right-aligned left of the middle, name left-aligned right of it, a gap between
    const QImage cols = render(titleClip(roll("Regie\tAnna"), 60), 30, "columns");
    const QImage img = cols.convertToFormat(QImage::Format_RGBA8888);
    int left = 0, right = 0, middle = 0;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x) {
            const int a = img.constScanLine(y)[4 * x + 3];
            if (a < 100) continue;
            if (x < 310) ++left;
            else if (x > 330) ++right;
            else ++middle;
        }
    std::printf("       columns: %d px left, %d right, %d in the gap\n", left, right, middle);
    CHECK(left > 100 && right > 100);
    CHECK_EQ(middle, 0);
    // Hold: the last block ("Danke") stops in the middle and stays
    TitleStyle held = roll("Eins\nZwei\nDrei\n\nDanke");
    held.scrollHold = true;
    const Clip h = titleClip(held, 150);
    const QImage end = render(h, 149, "hold"), before = render(h, 149 - 20, "hold");
    std::printf("       held: last line's middle at %.1f (picture middle 180)\n", lowestBand(end));
    CHECK_NEAR(lowestBand(end), 180, 4);
    CHECK(end == before);
}

void testCrawl()
{
    std::printf("crawl\n");
    TitleStyle st = roll("Eilmeldung: schneidi kann jetzt Laufschrift\nund noch mehr");
    st.scroll = TitleScroll::Crawl;
    st.size = 30;
    st.boxOn = true; // a band behind the line
    const Clip c = titleClip(st, 200);
    CHECK_EQ(massOf(render(c, 0, "crawl")).sum, 0.0);
    CHECK_EQ(massOf(render(c, 199, "crawl")).sum, 0.0);
    // A short line wholly in the picture: its centre moves left evenly, along the bottom
    TitleStyle shortLine = st;
    shortLine.text = "Eilmeldung";
    shortLine.boxOn = false;
    const Clip s = titleClip(shortLine, 120);
    QVector<double> xs;
    double y = 0;
    for (int f = 50; f <= 60; ++f) {
        const Mass m = massOf(render(s, f, "crawl-short"));
        xs << m.x;
        y = m.y;
    }
    double worst = 0;
    const double step = (xs.first() - xs.last()) / (xs.size() - 1);
    for (int i = 1; i < xs.size(); ++i) worst = std::max(worst, std::abs(xs[i - 1] - xs[i] - step));
    std::printf("       crawl: %.3f px per frame (steps off by %.3f), y %.1f\n", step, worst, y);
    CHECK(step > 3);
    CHECK(worst < 0.06);
    CHECK(y > 360 * 0.75);
}

// Keyframed position: a roll moves sideways by its X keyframes, a crawl up by its Y keyframes (as a still title), and a
// line wider than the picture moved sideways still reaches the edge (the strip keeps what the move brings in)
void testKeyframedPosition()
{
    std::printf("keyframed position\n");
    const auto keyed = [](Clip c, AnimParam p, double v) {
        c.keys[p] = KeyTrack{Keyframe{0, v}, Keyframe{c.length() - 1, v}};
        return c;
    };
    const Clip still = titleClip(roll("Mitte"), 100);
    const Mass a = massOf(render(still, 50, "key-still")), b = massOf(render(keyed(still, AnimParam::TitlePosX, 100), 50, "key-x"));
    std::printf("       roll x %.1f -> %.1f (y %.1f -> %.1f)\n", a.x, b.x, a.y, b.y);
    CHECK_NEAR(b.x - a.x, 100, 1);
    CHECK_NEAR(b.y, a.y, 0.5);
    TitleStyle line = roll("Eilmeldung");
    line.scroll = TitleScroll::Crawl;
    line.size = 30;
    const Clip crawl = titleClip(line, 120);
    const Mass c = massOf(render(crawl, 50, "key-crawl")), d = massOf(render(keyed(crawl, AnimParam::TitlePosY, 40), 50, "key-crawl-y"));
    std::printf("       crawl y %.1f -> %.1f\n", c.y, d.y);
    CHECK_NEAR(c.y - d.y, 40, 1);
    CHECK_NEAR(d.x, c.x, 0.5);
    // Wider than the picture, moved left by 150: still drawn up to the right edge
    const Clip wide = keyed(titleClip(roll(QString(60, QLatin1Char('W'))), 100), AnimParam::TitlePosX, -150);
    const QImage img = render(wide, 50, "key-wide").convertToFormat(QImage::Format_RGBA8888);
    int right = -1;
    for (int y = 0; y < img.height(); ++y)
        for (int x = img.width() - 1; x > right; --x)
            if (img.constScanLine(y)[4 * x + 3] > 0) right = x;
    std::printf("       wide line moved left: content up to x %d of %d\n", right, img.width());
    CHECK(right >= img.width() - 12);
}

// A role, name or line too wide for the picture goes on over the next lines (words, then a long word's hyphens), in
// its column; the rendered roll stays inside the frame
void testWrap()
{
    std::printf("wrap\n");
    const auto width = [](const QString& t) { return 10.0 * t.size(); };
    CHECK_EQ(ScrollTitle::wrapText("Anna Berg", width, 200), QStringList{"Anna Berg"});
    CHECK_EQ(ScrollTitle::wrapText("Max Mustermann von und zu Hohenlohe", width, 150),
             (QStringList{"Max Mustermann", "von und zu", "Hohenlohe"}));
    CHECK_EQ(ScrollTitle::wrapText("Meyer-Schmidt-Wolfgang-Amadeus", width, 150),
             (QStringList{"Meyer-Schmidt-", "Wolfgang-", "Amadeus"}));
    CHECK_EQ(ScrollTitle::wrapText(QString(30, 'W'), width, 100), QStringList{QString(30, 'W')}); // nothing to break at
    const QVector<ScrollTitle::Line> wrapped =
        ScrollTitle::wrapLines(ScrollTitle::rollLines("Regie\tAnna Berg von Hohenlohe\n\nDanke an alle Zuschauer"), width,
                               100, 100, 150);
    if (CHECK_EQ(wrapped.size(), 6)) {
        CHECK(wrapped[0].columns && wrapped[0].left == "Regie" && wrapped[0].right == "Anna Berg");
        CHECK(wrapped[1].columns && wrapped[1].left.isEmpty() && wrapped[1].right == "von");
        CHECK(wrapped[2].columns && wrapped[2].left.isEmpty() && wrapped[2].right == "Hohenlohe");
        CHECK(wrapped[3].blank());
        CHECK(!wrapped[4].columns && wrapped[4].text == "Danke an alle" && wrapped[5].text == "Zuschauer");
    }
    CHECK_EQ(ScrollTitle::lastBlockStart(wrapped), 4);
    // Rendered: the long name ends inside the picture (5 % margin), over several rows
    const Clip c = titleClip(roll("Regie\tMax Mustermann-Schmidt Wolfgang Amadeus von und zu Hohenlohe-Waldenburg"), 100);
    const QImage img = render(c, 50, "wrap").convertToFormat(QImage::Format_RGBA8888);
    int right = -1, rows = 0;
    bool inRow = false;
    for (int y = 0; y < img.height(); ++y) {
        bool any = false;
        for (int x = 0; x < img.width(); ++x)
            if (img.constScanLine(y)[4 * x + 3] > 0) any = true, right = std::max(right, x);
        if (any && !inRow) ++rows;
        inRow = any;
    }
    std::printf("       long name: %d rows, content up to x %d of %d\n", rows, right, img.width());
    CHECK(right > 0 && right < img.width() - 20);
    CHECK(rows >= 3);
}

// The Inspector's text field: in a roll, Tab types a tab (a line splits into role and name), in any other motion it
// goes to the next field; Shift+Tab always leaves the field
void testTabInText()
{
    std::printf("tab in the text field\n");
    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    Timeline tl;
    tl.video.resize(1);
    Clip rolled = titleClip(roll("Regie"), 100);
    rolled.id = project.newClipId();
    Clip plain = rolled;
    plain.id = project.newClipId();
    plain.start = 200;
    plain.title.scroll = TitleScroll::None;
    tl.video[0].clips << rolled << plain;
    project.load(ProjectData{ProjectFormat{}, 0, {}, {}, tl, rolled.id, 0});
    // (a field before the Inspector that takes keyboard focus: where Tab and Shift+Tab can go)
    QWidget window;
    auto* layout = new QVBoxLayout(&window);
    auto* before = new QLineEdit;
    layout->addWidget(before);
    auto* inspPtr = new Inspector(&editor);
    layout->addWidget(inspPtr);
    Inspector& insp = *inspPtr;
    window.resize(380, 900);
    window.show();
    window.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&window));
    const auto textOf = [&](int id) {
        for (const Clip& c : project.timeline().video[0].clips)
            if (c.id == id) return c.title.text;
        return QString();
    };
    const auto field = [&](int id) {
        sel.set({id});
        for (int i = 0; i < 3; ++i) {
            QTest::qWait(20);
            QApplication::processEvents();
        }
        auto* edit = insp.findChild<QPlainTextEdit*>("titleText");
        if (edit) {
            edit->setFocus();
            edit->moveCursor(QTextCursor::End);
            QApplication::processEvents();
        }
        return edit;
    };
    if (auto* edit = field(rolled.id); CHECK(edit && edit->hasFocus())) {
        CHECK(!edit->tabChangesFocus());
        QTest::keyClick(edit, Qt::Key_Tab);
        QTest::keyClicks(edit, "Anna");
        CHECK_EQ(textOf(rolled.id), QString("Regie\tAnna"));
        CHECK(edit->hasFocus());
        QTest::keyClick(edit, Qt::Key_Backtab);
        CHECK(!edit->hasFocus());
        CHECK_EQ(textOf(rolled.id), QString("Regie\tAnna"));
        // A word with nothing to break at, wider than the picture: a note under the field (gone again when it fits)
        auto* note = insp.findChild<QLabel*>("titleTooWide");
        if (CHECK(note)) {
            CHECK(!note->isVisibleTo(&window));
            edit->setPlainText("Regie\t" + QString(80, QLatin1Char('W')));
            QApplication::processEvents();
            CHECK(note->isVisibleTo(&window));
            edit->setPlainText("Regie\tAnna Berg von und zu Hohenlohe-Waldenburg-Schillingsfürst und noch viel mehr");
            QApplication::processEvents();
            CHECK(!note->isVisibleTo(&window)); // (long, but it wraps)
        }
    }
    if (auto* edit = field(plain.id); CHECK(edit && edit->hasFocus())) {
        CHECK(edit->tabChangesFocus());
        QTest::keyClick(edit, Qt::Key_Tab);
        CHECK(!edit->hasFocus());
        CHECK_EQ(textOf(plain.id), QString("Regie"));
    }
}

// A roll too fast to read (more than ScrollTitle::kMaxLinesPerSecond): a note under the text field with the length that
// reads well; the length itself stays. 300 lines in 15 s: note; 20 lines in 15 s: none
void testFastNote()
{
    std::printf("too fast to read\n");
    QStringList many, few;
    for (int i = 0; i < 300; ++i) many << QString("Rolle %1\tName %1").arg(i);
    for (int i = 0; i < 20; ++i) few << QString("Rolle %1\tName %1").arg(i);
    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    Timeline tl;
    tl.video.resize(1);
    TitleStyle st = roll(many.join('\n'));
    st.size = 49;
    Clip fast = titleClip(st, 15 * 25);
    fast.id = project.newClipId();
    Clip calm = fast;
    calm.id = project.newClipId();
    calm.start = 1000;
    calm.title.text = few.join('\n');
    tl.video[0].clips << fast << calm;
    project.load(ProjectData{ProjectFormat{1920, 1080, {25, 1}}, 0, {}, {}, tl, fast.id, 0});
    Inspector insp(&editor);
    insp.resize(380, 900);
    insp.show();
    const auto note = [&](int id) {
        sel.set({id});
        for (int i = 0; i < 3; ++i) {
            QTest::qWait(20);
            QApplication::processEvents();
        }
        return insp.findChild<QLabel*>("titleTooFast");
    };
    if (QLabel* n = note(fast.id); CHECK(n)) {
        std::printf("       300 lines in 15 s: %s\n", qPrintable(n->text()));
        CHECK(n->isVisibleTo(&insp));
        CHECK(n->text().contains("300 Zeilen") && n->text().contains("15 s"));
        // About 2.5 lines per second through the picture: 2 to 3 minutes for these 300 lines
        CHECK(n->text().contains(QRegularExpression("etwa 2:\\d\\d min")));
        if (const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP"); !dump.isEmpty())
            insp.grab().save(dump + "/inspector-too-fast.png");
    }
    if (QLabel* n = note(calm.id); CHECK(n)) CHECK(!n->isVisibleTo(&insp));
    // Pure: the speed and the length for a rate
    CHECK_NEAR(ScrollTitle::linesPerSecond(false, 101, 25, 900, 100, 0, 50), (1000 / 50.0) / 4.0, 1e-9);
    CHECK_EQ(ScrollTitle::lengthFor(false, 25, 900, 100, 0, 50, 5), 101);
    // Held: only the moving part counts (2 s standing at the end)
    CHECK_NEAR(ScrollTitle::linesPerSecond(true, 151, 25, 900, 100, -400, 50), (500 / 50.0) / 4.0, 1e-9);
    CHECK_EQ(ScrollTitle::lengthFor(true, 25, 900, 100, -400, 50, 2.5), 151);
}

void testLongText()
{
    std::printf("200 lines\n");
    QStringList lines;
    for (int i = 0; i < 200; ++i) lines << QString("Rolle %1\tName %1").arg(i);
    const Clip c = titleClip(roll(lines.join('\n')), 1000);
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Export;
    o.transparent = true;
    Picture::Renderer r(tl, o);
    QElapsedTimer timer;
    timer.start();
    QVector<QImage> frames;
    for (int f = 500; f < 520; ++f) {
        frames << r.render(f).toImage();
        CHECK(massOf(frames.last()).sum > 1000);
    }
    const double perFrame = timer.elapsed() / 20.0;
    // Ten frames later the rows are where they were, moved up by ten steps: (picture + block + pads) / (length - 1)
    QFont font(TitleStyle().fontFamily());
    font.setPixelSize(40);
    font.setBold(true);
    const QFontMetricsF fm(font);
    const double extent = 199 * fm.lineSpacing() + fm.height() + 4; // two pixels of pad before and after
    const double expected = 10 * (360 + extent) / 999;
    const QVector<double> a = rowProfile(frames[0]), b = rowProfile(frames[10]);
    int best = 0;
    double bestError = 1e300;
    for (int shift = 0; shift < 200; ++shift) {
        double e = 0;
        for (int y = 0; y + shift < a.size(); ++y) e += std::abs(b[y] - a[y + shift]);
        e /= std::max<qsizetype>(1, a.size() - shift);
        if (e < bestError) bestError = e, best = shift;
    }
    std::printf("       %.1f ms per frame; moved %d px in 10 frames (expected %.1f)\n", perFrame, best, expected);
    CHECK(perFrame < 250);
    CHECK_NEAR(best, expected, 1.5);
}

QString g_path;

QJsonObject run(const QString& name, QJsonObject raw)
{
    if (name == "edit") raw["full"] = true;
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString errorOf(const QString& ops)
{
    try {
        run("edit", {{"project", g_path}, {"ops", ops}});
    } catch (const Cli::Error& e) {
        return e.code;
    }
    return "none";
}

Clip savedTitle()
{
    ProjectData d;
    QString error;
    ProjectFile::load(g_path, &d, &error);
    for (const Track& t : d.timeline.video)
        for (const Clip& c : t.clips)
            if (c.isTitle()) return c;
    return {};
}

void testProjectFileAndCli(const QString& dir)
{
    std::printf("project file, cli\n");
    TitleStyle st = roll("A\tB");
    st.scrollHold = true;
    QJsonObject o = ProjectFile::clipJson(titleClip(st, 50)).value("title").toObject();
    CHECK_EQ(o.value("scroll").toString(), QString("roll"));
    CHECK(o.value("scrollHold").toBool());
    const QJsonObject plain = ProjectFile::clipJson(titleClip(TitleStyle(), 50)).value("title").toObject();
    CHECK(!plain.contains("scroll") && !plain.contains("scrollHold"));
    g_path = dir + "/scroll.schneidi";
    {
        Project p;
        ProjectData d;
        d.format = kFormat;
        d.timeline.video.resize(1);
        p.load(d);
        p.edit("setup", [&](Timeline& tl) {
            Clip c = titleClip(st, 50);
            c.id = p.newClipId();
            tl.video[0].clips << c;
        });
        QString error;
        CHECK(ProjectFile::save(p.data(), g_path, &error));
        ProjectData back;
        CHECK(ProjectFile::load(g_path, &back, &error));
        CHECK(back.timeline == p.timeline());
        CHECK(back.timeline.video[0].clips[0].title.scroll == TitleScroll::Roll);
        CHECK(!back.timeline.video[0].clips[0].title.outlineOn); // a saved roll without an outline gains none
        // A kind of motion a newer version knows: still
        QFile f(g_path);
        CHECK(f.open(QIODevice::ReadOnly));
        QByteArray json = f.readAll();
        f.close();
        json.replace("\"scroll\": \"roll\"", "\"scroll\": \"spiral\"");
        ProjectData spoiled;
        if (CHECK(ProjectFile::fromJson(json, g_path, &spoiled, &error)))
            CHECK(spoiled.timeline.video[0].clips[0].title.scroll == TitleScroll::None);
    }
    {
        Project p;
        ProjectData d;
        d.format = kFormat;
        d.timeline.video.resize(1);
        p.load(d);
        QString error;
        CHECK(ProjectFile::save(p.data(), g_path, &error));
    }
    run("edit", {{"project", g_path}, {"ops", R"([{"op":"title","text":"Credits\n\nRegie\tAnna","scroll":"roll","duration":"10s"}])"}});
    Clip t = savedTitle();
    CHECK(t.title.scroll == TitleScroll::Roll && !t.title.scrollHold);
    CHECK(t.title.outlineOn && t.title.outlineWidth > 0); // a new roll: the thin outline (op title creating it)
    CHECK_EQ(t.length(), 250);
    const QString id = QString::number(t.id);
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"title","clip":%1,"scroll":{"hold":true}}])").arg(id)}});
    CHECK(savedTitle().title.scrollHold);
    const QByteArray info = QJsonDocument(run("info", {{"project", g_path}})).toJson(QJsonDocument::Compact);
    CHECK(info.contains(R"("scroll":{"hold":true,"type":"roll"})"));
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"title","clip":%1,"scroll":"crawl"}])").arg(id)}});
    CHECK(savedTitle().title.scroll == TitleScroll::Crawl);
    CHECK(!savedTitle().title.scrollHold); // the roll's hold does not stay with a crawl
    CHECK(!QJsonDocument(run("info", {{"project", g_path}})).toJson(QJsonDocument::Compact).contains(R"("hold":true)"));
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"title","clip":%1,"scroll":"none"}])").arg(id)}});
    // An existing plain title made a roll keeps its look; a new one with its own outline setting keeps that
    run("edit", {{"project", g_path}, {"ops", R"([{"op":"title","text":"Plain","at":"20s","duration":"2s"}])"}});
    {
        ProjectData d;
        QString error;
        ProjectFile::load(g_path, &d, &error);
        int plainId = 0;
        for (const Clip& c : d.timeline.video[0].clips)
            if (c.isTitle() && c.title.text == "Plain") plainId = c.id;
        if (CHECK(plainId > 0)) {
            run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"title","clip":%1,"scroll":"roll"}])").arg(plainId)}});
            ProjectFile::load(g_path, &d, &error);
            for (const Clip& c : d.timeline.video[0].clips)
                if (c.id == plainId) CHECK(c.title.scroll == TitleScroll::Roll && !c.title.outlineOn);
        }
        run("edit", {{"project", g_path}, {"ops", R"([{"op":"title","text":"Own","at":"30s","duration":"2s","scroll":"crawl","outline":false}])"}});
        ProjectFile::load(g_path, &d, &error);
        for (const Clip& c : d.timeline.video[0].clips)
            if (c.isTitle() && c.title.text == "Own") CHECK(c.title.scroll == TitleScroll::Crawl && !c.title.outlineOn);
    }
    CHECK(savedTitle().title.scroll == TitleScroll::None && !savedTitle().title.scrollHold);
    CHECK_EQ(errorOf(QString(R"([{"op":"title","clip":%1,"scroll":"spiral"}])").arg(id)), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(QString(R"([{"op":"title","clip":%1,"scroll":{"hold":true}}])").arg(id)), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(QString(R"([{"op":"title","clip":%1,"scroll":"roll","text3d":true}])").arg(id)), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(R"([{"op":"title","kind":"counter","scroll":"roll"}])"), QString("BAD_ARGUMENT"));
    const QString help = QJsonDocument(run("help", {{"command", "edit"}, {"op", "title"}})).toJson();
    CHECK(help.contains("crawl") && help.contains("hold"));
}

void testCredits()
{
    std::printf("built-in credits\n");
    Project p;
    ProjectData d;
    d.format = ProjectFormat{1920, 1080, {25, 1}};
    d.timeline.video.resize(1);
    p.load(d);
    Selection sel;
    Editor e(&p, &sel);
    e.addCredits(100);
    if (!CHECK(!sel.ids().isEmpty())) return;
    const Clip* c = TimelineOps::findClip(p.timeline(), *sel.ids().begin());
    if (!CHECK(c)) return;
    CHECK(c->title.scrolls() && c->title.scroll == TitleScroll::Roll);
    CHECK_EQ(c->length(), ScrollTitle::kCreditsSeconds * 25);
    CHECK_EQ(c->start, 100);
    CHECK(c->title.text.contains('\t'));
    // The roles in the UI language as roles: not the UI's "Split" (Schnitt) or "Direct" (the Regie page)
    CHECK(c->title.text.contains("Regie\tName") && c->title.text.contains("Schnitt\tName"));
    I18n::install("en");
    TitleStyle english;
    ScrollTitle::makeCredits(english, d.format);
    if (!CHECK(english.text.contains("Director\tName") && english.text.contains("Editor\tName")))
        std::printf("       credits text: %s\n", qPrintable(QString(english.text).replace('\t', "<tab>").replace('\n', "|")));
    CHECK(!english.text.contains("Split") && !english.text.contains("Direct\t"));
    I18n::install("de");
    // A new roll starts with a thin black outline (3.5 px at 1080p, scaled with the height): white letters read over a
    // bright picture. Over white: dark pixels around the letters; the same title without the outline has none
    CHECK(c->title.outlineOn && c->title.outlineColor == QColor(Qt::black));
    CHECK_NEAR(c->title.outlineWidth, 3.5, 1e-9);
    TitleStyle small;
    ScrollTitle::makeCredits(small, ProjectFormat{1280, 720, {25, 1}});
    CHECK_NEAR(small.outlineWidth, 2.5, 1e-9);
    {
        const ProjectFormat hd{1920, 1080, {25, 1}};
        Clip credits = *c;
        credits.start = 0;
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << credits;
        const int frame = credits.length() / 2;
        const QImage on = Check::renderFrame(tl, hd, frame, {}, true).convertToFormat(QImage::Format_RGBA8888);
        tl.video[0].clips[0].title.outlineOn = false;
        const QImage off = Check::renderFrame(tl, hd, frame, {}, true).convertToFormat(QImage::Format_RGBA8888);
        // Over white (premultiplied RGBA: over white = rgb + (255 - a))
        const auto overWhite = [](const QImage& img, int* dark, int* letters) {
            *dark = *letters = 0;
            const QImage pm = img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
            for (int y = 0; y < pm.height(); ++y) {
                const uchar* row = pm.constScanLine(y);
                for (int x = 0; x < pm.width(); ++x) {
                    const int a = row[4 * x + 3];
                    if (a < 128) continue;
                    const double lum = 0.2126 * (row[4 * x] + 255 - a) + 0.7152 * (row[4 * x + 1] + 255 - a)
                                       + 0.0722 * (row[4 * x + 2] + 255 - a);
                    if (lum < 60) ++*dark;
                    else if (lum > 230) ++*letters;
                }
            }
        };
        int darkOn = 0, lettersOn = 0, darkOff = 0, lettersOff = 0;
        overWhite(on, &darkOn, &lettersOn);
        overWhite(off, &darkOff, &lettersOff);
        std::printf("       new credits over white: %d dark outline px around %d letter px (without outline: %d dark)\n",
                    darkOn, lettersOn, darkOff);
        CHECK(lettersOn > 1000);
        CHECK(darkOn > lettersOn / 3); // a ring around every letter
        CHECK_EQ(darkOff, 0);
        if (const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP"); !dump.isEmpty()) on.save(dump + "/credits-new-default.png");
    }
    // 3D letters do not scroll
    TitleStyle s = c->title;
    s.look.solidOn = true;
    CHECK(!s.scrolls());
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("scroll_title");
    I18n::setLanguage("en");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    testPositions();
    testRollRender();
    testCrawl();
    testKeyframedPosition();
    testWrap();
    testTabInText();
    testFastNote();
    testLongText();
    testProjectFileAndCli(tmp.path());
    testCredits();
    return Check::result();
}
