// SPDX-License-Identifier: AGPL-3.0-only
// Typewriter title animation (TitleAnim::Type): the characters appear one by one over the entry (or at type_speed
// characters per second), whole graphemes (an umlaut with a combining mark, an emoji sequence), each where it stands
// in the whole text (the line does not re-centre while typing); a blinking cursor after the last one while typing and
// for half a second after; the exit deletes backwards; after the animation bit-identical to a title without one;
// project file round trip and the CLI op `title` (enter 'type', type_speed, cursor).
// SCHNEIDI_PICTURE_DUMP=<folder>: saves the rendered pictures there to look at.
#include "render_check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Generators.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "engine/video/Text.h"

#include <QApplication>
#include <QImage>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <clocale>
#include <cmath>

#define CHECK_NEAR(a, b, tol) CHECK(std::abs(double(a) - double(b)) <= (tol))

namespace {

const ProjectFormat kFormat{640, 360, {25, 1}};

Clip titleClip(const TitleStyle& st)
{
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Title;
    c.out = 49; // 50 frames (2 s)
    c.title = st;
    return c;
}

QImage render(const Clip& c, int frame, const QString& name)
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    const QImage img = Check::renderFrame(tl, kFormat, frame).convertToFormat(QImage::Format_RGB32);
    if (const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP"); !dump.isEmpty() && !img.isNull())
        img.save(QString("%1/title-type-%2-%3.png").arg(dump, name).arg(frame));
    return img;
}

TitleStyle base()
{
    TitleStyle st;
    st.text = "HHHHHHHH";
    st.size = 60;
    st.bold = true;
    st.align = 0;
    st.color = Qt::white;
    return st;
}

TitleStyle typing(bool cursor = false)
{
    TitleStyle st = base();
    st.enter = TitleAnim::Type;
    st.enterLen = 0.4; // 10 frames
    st.typeCursor = cursor;
    return st;
}

QRect boxOf(const QImage& img, int threshold = 40)
{
    QRect r;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            if (qGreen(img.pixel(x, y)) > threshold) r |= QRect(x, y, 1, 1);
    return r;
}

// Bright pixels in columns [x0, x1)
int inkIn(const QImage& img, int x0, int x1)
{
    int n = 0;
    for (int y = 0; y < img.height(); ++y)
        for (int x = std::max(0, x0); x < std::min(img.width(), x1); ++x) n += qGreen(img.pixel(x, y)) > 40;
    return n;
}

void testCount()
{
    std::printf("count, timing\n");
    CHECK_EQ(Generators::typeCount("HHHHHHHH"), 8);
    CHECK_EQ(Generators::typeCount(QString::fromUtf8("ÄB")), 2);                    // decomposed umlaut
    CHECK_EQ(Generators::typeCount(QString::fromUtf8("Äb\n\xF0\x9F\x98\x80x")), 4); // line break not counted
    CHECK_EQ(Generators::typeCount(QString::fromUtf8("\xF0\x9F\x91\xA8‍\xF0\x9F\x91\xA9‍\xF0\x9F\x91\xA7")), 1);
    TitleStyle st = typing();
    CHECK_EQ(Generators::titleMotion(st, 0, 50, 25).typed, 0);
    CHECK_EQ(Generators::titleMotion(st, 5, 50, 25).typed, 4);
    CHECK(Generators::titleMotion(st, 10, 50, 25).still());
    CHECK(Generators::titleMotion(st, 0, 50, 25).opacity == 1);
    // type_speed wins over the length: 8 characters at 4 per second = 2 s = 50 frames
    st.typeSpeed = 4;
    CHECK_NEAR(Generators::typeFrames(st, false, 25), 50, 1e-9);
    CHECK_EQ(Generators::titleMotion(st, 25, 50, 25).typed, 4);
    // Cursor: blinks at 2 Hz while typing and half a second after, then gone
    TitleStyle cur = typing(true);
    CHECK(Generators::titleMotion(cur, 0, 50, 25).caret);
    CHECK(!Generators::titleMotion(cur, 7, 50, 25).caret);  // 0.28 s: the off half of the blink
    CHECK(Generators::titleMotion(cur, 13, 50, 25).caret);  // 0.52 s: typed, still blinking
    CHECK(Generators::titleMotion(cur, 13, 50, 25).typed < 0);
    CHECK(Generators::titleMotion(cur, 23, 50, 25).still()); // 0.92 s: more than 0.5 s after the typing
    // Exit: deleting backwards, nothing on the last frame
    TitleStyle out = base();
    out.exit = TitleAnim::Type;
    out.exitLen = 0.4;
    out.typeCursor = false;
    CHECK_EQ(Generators::titleMotion(out, 49, 50, 25).typed, 0);
    CHECK_EQ(Generators::titleMotion(out, 44, 50, 25).typed, 4);
    CHECK(Generators::titleMotion(out, 39, 50, 25).still());
    // A counter fades instead
    TitleStyle counter = typing();
    counter.kind = TitleKind::Counter;
    const Generators::TitleMotion cm = Generators::titleMotion(counter, 2, 50, 25);
    CHECK(cm.typed < 0 && cm.opacity < 1);
}

void testRender()
{
    std::printf("render\n");
    const QImage still = render(titleClip(base()), 30, "still");
    const QRect full = boxOf(still);
    if (!CHECK(full.width() > 200)) return;
    const Clip c = titleClip(typing());
    CHECK(boxOf(render(c, 0, "type")).isEmpty()); // nothing yet
    const QImage half = render(c, 5, "type");     // 4 of 8 shown
    const int mid = full.center().x();
    const int left = inkIn(half, full.left(), mid), right = inkIn(half, mid + 1, full.right() + 1);
    const int leftStill = inkIn(still, full.left(), mid);
    std::printf("       half: ink left %d (still %d), right %d\n", left, leftStill, right);
    CHECK(left > leftStill * 0.8);
    CHECK(right < leftStill * 0.1);
    // The typed part stands where it stands in the whole text (left edge unchanged)
    CHECK_NEAR(boxOf(half).left(), full.left(), 1);
    CHECK(render(c, 10, "type") == still); // all typed: the title without an animation
    // Centred: the typed letters do not move to the middle either
    TitleStyle centred = typing();
    centred.align = 1;
    TitleStyle centredStill = base();
    centredStill.align = 1;
    const QRect cfull = boxOf(render(titleClip(centredStill), 30, "cstill"));
    CHECK_NEAR(boxOf(render(titleClip(centred), 5, "ctype")).left(), cfull.left(), 1);
    // Outline and box: the box stands whole from the start, the outline only around typed letters
    TitleStyle boxed = typing();
    boxed.boxOn = true;
    boxed.outlineOn = true;
    TitleStyle boxedStill = base();
    boxedStill.boxOn = true;
    boxedStill.outlineOn = true;
    CHECK(render(titleClip(boxed), 10, "boxed") == render(titleClip(boxedStill), 10, "boxedstill"));
    // 3D letters type the same way: half typed, about half the ink, the left edge in place
    TitleStyle solid = typing();
    solid.look.solidOn = true;
    TitleStyle solidStill = base();
    solidStill.look.solidOn = true;
    const QImage s3 = render(titleClip(solidStill), 30, "3dstill"), h3 = render(titleClip(solid), 5, "3dtype");
    const QRect f3 = boxOf(s3);
    const int all3 = inkIn(s3, 0, 640), half3 = inkIn(h3, 0, 640);
    std::printf("       3D: ink %d of %d half typed\n", half3, all3);
    CHECK(half3 > all3 * 0.3 && half3 < all3 * 0.7);
    CHECK_NEAR(boxOf(h3).left(), f3.left(), 2);
    CHECK(render(titleClip(solid), 10, "3dtype") == s3);
}

void testCursor()
{
    std::printf("cursor\n");
    const Clip with = titleClip(typing(true)), without = titleClip(typing(false));
    const QImage c0 = render(with, 0, "cursor");
    const QRect bar = boxOf(c0);
    std::printf("       cursor at t=0: %d x %d at %d\n", bar.width(), bar.height(), bar.left());
    CHECK(!bar.isEmpty() && bar.width() <= 8 && bar.height() > 20);
    const QImage on = render(with, 5, "cursor"), off = render(without, 5, "nocursor");
    CHECK(on != off);
    const QRect typed = boxOf(off);
    CHECK(boxOf(on).right() > typed.right()); // right after the last letter
    CHECK(boxOf(on).right() < typed.right() + 20);
    CHECK(render(with, 7, "cursor") == render(without, 7, "nocursor")); // blinking: off
    CHECK(render(with, 23, "cursor") == render(titleClip(base()), 23, "still")); // gone after typing
}

void testGraphemes()
{
    std::printf("graphemes\n");
    // One of "Ä" (A + combining diaeresis) and "B": the whole Ä with its dots, exactly as "Ä" alone drawn there
    QImage a(300, 120, QImage::Format_RGBA8888), b(300, 120, QImage::Format_RGBA8888);
    a.fill(Qt::transparent);
    b.fill(Qt::transparent);
    Text::Params p;
    p.text = QString::fromUtf8("ÄB");
    p.area = QRectF(10, 10, 280, 100);
    p.font.setPixelSize(60);
    p.halign = 0;
    p.valign = 0;
    p.reveal = 1;
    Text::draw(a.bits(), a.width(), a.height(), p);
    Text::Params q = p;
    q.text = QString::fromUtf8("Ä");
    q.reveal = -1;
    Text::draw(b.bits(), b.width(), b.height(), q);
    CHECK(a == b);
    // Nothing typed, no cursor: nothing drawn
    QImage e(300, 120, QImage::Format_RGBA8888);
    e.fill(Qt::transparent);
    p.reveal = 0;
    Text::draw(e.bits(), e.width(), e.height(), p);
    bool empty = true;
    for (int y = 0; y < e.height(); ++y)
        for (int x = 0; x < e.width(); ++x) empty = empty && qAlpha(e.pixel(x, y)) == 0;
    CHECK(empty);
}

// A Text::Params block drawn alone onto a transparent picture
QImage drawText(const QString& text, int reveal, bool caret)
{
    QImage img(400, 360, QImage::Format_RGBA8888);
    img.fill(Qt::transparent);
    Text::Params p;
    p.text = text;
    p.area = QRectF(10, 10, 380, 340);
    p.font.setPixelSize(50);
    p.halign = 0;
    p.valign = 0;
    p.reveal = reveal;
    p.caret = caret;
    Text::draw(img.bits(), img.width(), img.height(), p);
    return img;
}

QRect inkOf(const QImage& img)
{
    QRect r;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            if (qAlpha(img.pixel(x, y)) > 40) r |= QRect(x, y, 1, 1);
    return r;
}

void testLines()
{
    std::printf("several lines\n");
    // "AB", an empty line, "CD", a trailing line break: 4 characters typed in reading order, each in its place
    const QString text = "AB\n\nCD\n";
    CHECK_EQ(Generators::typeCount(text), 4);
    CHECK(drawText(text, 2, false) == drawText("AB", -1, false));
    CHECK(drawText(text, 3, false) == drawText("AB\n\nC", -1, false));
    CHECK(drawText(text, 4, false) == drawText(text, -1, false));
    CHECK(drawText(text, 9, false) == drawText(text, -1, false)); // more than it has: all
    // The cursor: at the first line's start, after B (stays on that line until C comes), after C on the third line,
    // after D also when all is typed (the trailing line break is not typed)
    const QRect ab = inkOf(drawText("AB", -1, false)), c = inkOf(drawText("\n\nC", -1, false));
    const auto bar = [&](int reveal) {
        const QImage with = drawText(text, reveal, true), without = drawText(text, reveal, false);
        QRect r;
        for (int y = 0; y < with.height(); ++y)
            for (int x = 0; x < with.width(); ++x)
                if (qAlpha(with.pixel(x, y)) > 40 && qAlpha(without.pixel(x, y)) <= 40) r |= QRect(x, y, 1, 1);
        return r;
    };
    const QRect b0 = bar(0), b2 = bar(2), b3 = bar(3), b4 = bar(4), bAll = bar(-1);
    std::printf("       cursor: 0 at %d,%d; 2 at %d,%d; 3 at %d,%d; all at %d,%d\n", b0.left(), b0.top(), b2.left(),
                b2.top(), b3.left(), b3.top(), bAll.left(), bAll.top());
    CHECK(!b0.isEmpty() && b0.left() < ab.left() + 10 && b0.bottom() < ab.bottom() + 20);
    CHECK(b2.left() > ab.right() - 2 && b2.left() < ab.right() + 12);
    CHECK_NEAR(b2.center().y(), ab.center().y(), 8);
    CHECK(b3.center().y() > ab.bottom() + 40); // the third line
    CHECK(b3.left() > c.right() - 2 && b3.left() < c.right() + 12);
    CHECK(b4 == bAll);
    CHECK(bAll.center().y() > ab.bottom() + 40 && bAll.left() > b3.right()); // after D, not on the empty last line
    CHECK(bAll.bottom() < inkOf(drawText(text, -1, false)).bottom() + 20);
}

void testExitRendered()
{
    std::printf("exit, enter + exit on a short clip\n");
    // Deleting with the cursor: 5 frames before the end 4 of 8 left and the cursor on - the same picture as typing
    // in at frame 5 (4 typed, cursor on)
    TitleStyle out = base();
    out.exit = TitleAnim::Type;
    out.exitLen = 0.4;
    const Clip leaving = titleClip(out);
    CHECK(render(leaving, 44, "exit") == render(titleClip(typing(true)), 5, "cursor"));
    CHECK(render(leaving, 25, "exit") == render(titleClip(base()), 25, "still")); // before the cursor shows (0.5 s ahead)
    const QRect last = boxOf(render(leaving, 49, "exit"));
    CHECK(last.isEmpty() || last.width() <= 8); // nothing left (at most the cursor)
    // Entry and exit both typing on a clip of 10 frames: the fewer of the two
    TitleStyle both = typing();
    both.exit = TitleAnim::Type;
    both.exitLen = 0.4;
    CHECK_EQ(Generators::titleMotion(both, 4, 10, 25).typed, 3); // in: 3, out: 4
    CHECK_EQ(Generators::titleMotion(both, 7, 10, 25).typed, 1); // in: 5, out: 1
    Clip shortBoth = titleClip(both), shortIn = titleClip(typing()), shortOut = titleClip(both);
    shortBoth.out = shortIn.out = shortOut.out = 9;
    shortOut.title.enter = TitleAnim::None;
    CHECK(render(shortBoth, 4, "both") == render(shortIn, 4, "shortin"));
    CHECK(render(shortBoth, 7, "both") == render(shortOut, 7, "shortout"));
}

void testFixedBoxGradient()
{
    std::printf("box and gradient stay in place\n");
    TitleStyle boxed = typing(true);
    boxed.boxOn = true;
    boxed.boxColor = QColor(100, 100, 100);
    TitleStyle boxedStill = base();
    boxedStill.boxOn = true;
    boxedStill.boxColor = boxed.boxColor;
    const QRect full = boxOf(render(titleClip(boxedStill), 30, "boxstill"));
    for (int f : {0, 5, 7}) {
        const QRect r = boxOf(render(titleClip(boxed), f, "box"));
        std::printf("       box at frame %d: %d,%d %dx%d (still %d,%d %dx%d)\n", f, r.x(), r.y(), r.width(), r.height(),
                    full.x(), full.y(), full.width(), full.height());
        CHECK(r == full);
    }
    // A gradient across the text (yellow left, cyan right): the typed letters have the colours they have in the whole
    TitleStyle grad = typing();
    grad.look.fill = TitleFill::Gradient;
    grad.look.stops = {{0, QColor(255, 255, 0)}, {1, QColor(0, 255, 255)}}; // green for boxOf
    grad.look.gradAngle = 0;
    TitleStyle gradStill = base();
    gradStill.look = grad.look;
    const QImage still = render(titleClip(gradStill), 30, "gradstill");
    const QRect ink = boxOf(still, 20);
    for (int f : {0, 5}) {
        const QImage img = render(titleClip(grad), f, "grad");
        const int typedRight = f == 0 ? ink.left() : boxOf(img, 20).right();
        bool same = true;
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < typedRight - 2; ++x) same = same && img.pixel(x, y) == still.pixel(x, y);
        CHECK(same);
        if (f == 5) CHECK(typedRight > ink.left() + ink.width() / 3 && typedRight < ink.right() - ink.width() / 3);
    }
}

void testProjectFile(const QString& dir)
{
    std::printf("project file\n");
    Project p;
    ProjectData d;
    d.format = kFormat;
    d.timeline.video.resize(1);
    p.load(d);
    p.edit("setup", [&](Timeline& tl) {
        Clip c = titleClip(base());
        c.id = p.newClipId();
        c.title.enter = TitleAnim::Type;
        c.title.exit = TitleAnim::Type;
        c.title.typeSpeed = 12;
        c.title.typeCursor = false;
        tl.video[0].clips << c;
    });
    const QString path = dir + "/t.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData back;
    CHECK(ProjectFile::load(path, &back, &error));
    CHECK(back.timeline == p.timeline());
    const QJsonObject title = ProjectFile::clipJson(p.timeline().video[0].clips[0]).value("title").toObject();
    CHECK_EQ(title.value("enter").toString(), QString("type"));
    CHECK_NEAR(title.value("typeSpeed").toDouble(), 12, 1e-9);
    CHECK(title.value("typeCursor") == QJsonValue(false));
    // Defaults and other animations: no new keys
    TitleStyle pop = base();
    pop.enter = TitleAnim::Pop;
    pop.typeSpeed = 12;
    const QJsonObject plain = ProjectFile::clipJson(titleClip(pop)).value("title").toObject();
    CHECK(!plain.contains("typeSpeed") && !plain.contains("typeCursor"));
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

TitleStyle savedTitle(int* id = nullptr)
{
    ProjectData d;
    QString error;
    ProjectFile::load(g_path, &d, &error);
    for (const Track& t : d.timeline.video)
        for (const Clip& c : t.clips)
            if (c.isTitle()) {
                if (id) *id = c.id;
                return c.title;
            }
    return {};
}

void testCli(const QString& dir)
{
    std::printf("cli\n");
    g_path = dir + "/cli.schneidi";
    {
        Project p;
        ProjectData d;
        d.format = kFormat;
        d.timeline.video.resize(1);
        p.load(d);
        QString error;
        CHECK(ProjectFile::save(p.data(), g_path, &error));
    }
    run("edit", {{"project", g_path}, {"ops", R"([{"op":"title","text":"6. August 1945","enter":{"type":"type","duration":"1.6s"}}])"}});
    int id = 0;
    TitleStyle t = savedTitle(&id);
    CHECK(t.enter == TitleAnim::Type);
    CHECK_NEAR(t.enterLen, 1.6, 1e-9);
    CHECK(t.typeCursor);
    CHECK(t.typeSpeed == 0);
    run("edit", {{"project", g_path}, {"ops", QString(R"([{"op":"title","clip":%1,"type_speed":14,"cursor":false,"exit":"type"}])").arg(id)}});
    t = savedTitle();
    CHECK_NEAR(t.typeSpeed, 14, 1e-9);
    CHECK(!t.typeCursor);
    CHECK(t.exit == TitleAnim::Type);
    const QByteArray info = QJsonDocument(run("info", {{"project", g_path}})).toJson(QJsonDocument::Compact);
    CHECK(info.contains(R"("type_speed":14)"));
    CHECK(info.contains(R"("cursor":false)"));
    CHECK_EQ(errorOf(QString(R"([{"op":"title","clip":%1,"type_speed":-1}])").arg(id)), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(QString(R"([{"op":"title","clip":%1,"cursor":"yes"}])").arg(id)), QString("BAD_ARGUMENT"));
    const QString help = QJsonDocument(run("help", {{"command", "edit"}, {"op", "title"}})).toJson();
    CHECK(help.contains("'type'"));
    CHECK(help.contains("type_speed"));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("title_typewriter");
    I18n::setLanguage("en");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    testCount();
    testRender();
    testCursor();
    testGraphemes();
    testLines();
    testExitRendered();
    testFixedBoxGradient();
    testProjectFile(tmp.path());
    testCli(tmp.path());
    return Check::result();
}
