// SPDX-License-Identifier: AGPL-3.0-only
// Adjustment clips (ClipKind::Adjustment, "Einstellungsebene"): a clip without a picture of its own whose effects,
// transform, opacity and fades work on the picture of every video track below it during its range. Checked with
// synthetic stills: a grade over the tracks below (and nothing outside its range, nothing on tracks above), opacity
// 50 % = halfway, fade handles, a zoom of the composite, a disabled one, the preview (GPU path where a card is there)
// against the export, the project file round trip, Editor::addAdjustment's track, and the CLI op `adjustment` + `info`.
#include "render_check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/Editor.h"
#include "core/EffectRegistry.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/picture/gpu/Gpu.h"

#include <QApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <clocale>
#include <cmath>

namespace {

const ProjectFormat kFormat{320, 180, {25, 1}};
QString g_bands; // 320 x 180: four vertical bands of 80 px, red / green / blue / white
bool g_gpu = false; // the pixel checks run on the CPU path, then (with a card) once more on the GPU path

QImage render(const Timeline& tl, int frame)
{
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Export;
    o.gpu = g_gpu;
    Picture::Renderer r(tl, o);
    const Picture::Frame fr = r.render(frame);
    if (g_gpu && !fr.isNull() && !fr.gpu()) std::printf("       (frame %d on the CPU)\n", frame);
    const QImage img = fr.toImage();
    if (const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP"); !dump.isEmpty() && !img.isNull()) {
        static int n = 0;
        img.save(QString("%1/adjustment-%2.png").arg(dump).arg(n++, 3, 10, QChar('0')));
    }
    return img;
}

bool near(QRgb a, QRgb b, int tol)
{
    return std::abs(qRed(a) - qRed(b)) <= tol && std::abs(qGreen(a) - qGreen(b)) <= tol && std::abs(qBlue(a) - qBlue(b)) <= tol;
}
bool is(const QImage& img, int x, int y, QRgb want, int tol = 6)
{
    const bool ok = near(img.pixel(x, y), want, tol);
    if (!ok)
        std::printf("       pixel %d,%d = %s, expected %s\n", x, y, qPrintable(QColor(img.pixel(x, y)).name()),
                    qPrintable(QColor(want).name()));
    return ok;
}
bool gray(QRgb p, int tol = 3)
{
    return std::abs(qRed(p) - qGreen(p)) <= tol && std::abs(qGreen(p) - qBlue(p)) <= tol;
}

Clip media(int id, const QString& path, int start, int length)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.out = length - 1;
    return c;
}

Clip adjustment(int id, int start, int length)
{
    Clip c;
    c.id = id;
    c.kind = ClipKind::Adjustment;
    c.start = start;
    c.out = length - 1;
    return c;
}

// A grade with saturation 0: every colour becomes its gray
void desaturate(Clip& c)
{
    EffectRegistry::add(c, "grade");
    EffectRegistry::instance(c, "grade")->params["saturation"] = 0.0;
}

// A red square shape (60 x 60 in the middle) as a clip
Clip redSquare(int id, int start, int length)
{
    Clip c;
    c.id = id;
    c.kind = ClipKind::Title;
    c.title.kind = TitleKind::Shape;
    c.title.text.clear();
    c.title.color = QColor(255, 0, 0);
    c.title.shape.kind = ShapeKind::Rect;
    c.title.shape.width = c.title.shape.height = 60;
    c.start = start;
    c.out = length - 1;
    return c;
}

// V1 the bands (frames 0..39), V2 the adjustment clip (10..19), V3 optional
Timeline scene(const Clip& adj, QVector<Clip> top = {})
{
    Timeline tl = emptyTimeline();
    TimelineOps::ensureTracks(tl, TrackKind::Video, 3);
    tl.video[0].clips << media(1, g_bands, 0, 40);
    tl.video[1].clips << adj;
    tl.video[2].clips = std::move(top);
    return tl;
}

// ---- a grade works on the tracks below during its range, nowhere else ----
void testGradeBelow()
{
    std::printf("grade below\n");
    Clip a = adjustment(2, 10, 10);
    desaturate(a);
    const Timeline tl = scene(a);
    const QImage before = render(tl, 5), first = render(tl, 10), inside = render(tl, 12), last = render(tl, 19),
                 after = render(tl, 20);
    if (!CHECK(!before.isNull() && !first.isNull() && !inside.isNull() && !after.isNull() && !last.isNull())) return;
    // Outside its range: the bands as they are
    CHECK(is(before, 40, 90, qRgb(255, 0, 0)));
    CHECK(is(before, 120, 90, qRgb(0, 255, 0)));
    CHECK(is(after, 40, 90, qRgb(255, 0, 0)));
    CHECK(is(after, 200, 90, qRgb(0, 0, 255)));
    // Inside (first, middle, last frame): every band gray, white stays white, red/green/blue are different grays
    for (const QImage* img : {&first, &inside, &last}) {
        for (int x : {40, 120, 200, 280}) CHECK(gray(img->pixel(x, 90)));
        CHECK(is(*img, 280, 90, qRgb(255, 255, 255), 4));
        CHECK(qGreen(img->pixel(120, 90)) > qRed(img->pixel(40, 90))); // green is the brighter gray
    }
    // Without any effect or transform it does nothing at all
    const Timeline plain = scene(adjustment(2, 10, 10));
    const QImage p = render(plain, 12);
    CHECK(is(p, 40, 90, qRgb(255, 0, 0), 0) && is(p, 120, 90, qRgb(0, 255, 0), 0));
    // Switched off: nothing either
    Clip off = a;
    off.enabled = false;
    CHECK(is(render(scene(off), 12), 40, 90, qRgb(255, 0, 0), 0));
    // A hidden track: nothing
    Timeline hidden = tl;
    hidden.video[1].hidden = true;
    CHECK(is(render(hidden, 12), 40, 90, qRgb(255, 0, 0), 0));
}

// ---- a track above it stays as it is ----
void testAboveUntouched()
{
    std::printf("above untouched\n");
    Clip a = adjustment(2, 10, 10);
    desaturate(a);
    const QImage img = render(scene(a, {redSquare(3, 0, 40)}), 12);
    if (!CHECK(!img.isNull())) return;
    CHECK(is(img, 160, 90, qRgb(255, 0, 0)));   // the red square on V3 over it: still red
    CHECK(gray(img.pixel(40, 90)));             // the red band on V1 below it: gray
    CHECK(gray(img.pixel(280, 20)));
    // The square under the adjustment clip (V1 bands, V2 square, V3 adjustment): gray too
    Timeline under = emptyTimeline();
    TimelineOps::ensureTracks(under, TrackKind::Video, 3);
    under.video[0].clips << media(1, g_bands, 0, 40);
    under.video[1].clips << redSquare(3, 0, 40);
    Clip b = adjustment(2, 10, 10);
    desaturate(b);
    under.video[2].clips << b;
    const QImage u = render(under, 12);
    CHECK(gray(u.pixel(160, 90)) && qRed(u.pixel(160, 90)) < 120);
}

// ---- opacity 50 % = halfway between the plain picture and the full effect; fade handles ramp it ----
void testOpacityAndFades()
{
    std::printf("opacity and fades\n");
    Clip a = adjustment(2, 10, 10);
    desaturate(a);
    const QImage full = render(scene(a), 12);
    const QImage plain = render(scene(adjustment(2, 10, 10)), 12);
    Clip half = a;
    half.transform.opacity = 50;
    const QImage h = render(scene(half), 12);
    if (!CHECK(!full.isNull() && !plain.isNull() && !h.isNull())) return;
    for (int x : {40, 120, 200}) {
        const QRgb p = plain.pixel(x, 90), f = full.pixel(x, 90);
        const QRgb want = qRgb((qRed(p) + qRed(f)) / 2, (qGreen(p) + qGreen(f)) / 2, (qBlue(p) + qBlue(f)) / 2);
        CHECK(is(h, x, 90, want, 3));
    }
    // A fade in over 10 frames: a little at its start, nearly all at its end
    Clip fading = adjustment(2, 10, 20);
    desaturate(fading);
    fading.fadeIn = 10;
    Timeline tl = scene(fading);
    const int r0 = qRed(render(tl, 10).pixel(40, 90)), r5 = qRed(render(tl, 15).pixel(40, 90)), r9 = qRed(render(tl, 25).pixel(40, 90));
    std::printf("       fade in: red %d -> %d -> %d\n", r0, r5, r9);
    CHECK(r0 > r5 && r5 > r9);
    CHECK(r0 > 200 && r9 < 80);
}

// ---- a transform zooms the composite below ----
void testZoom()
{
    std::printf("zoom\n");
    Clip a = adjustment(2, 10, 10);
    a.transform.zoomX = a.transform.zoomY = 2;
    const QImage img = render(scene(a), 12);
    if (!CHECK(!img.isNull())) return;
    // x -> source 80 + x / 2: the left edge shows the green band, the right edge the blue one
    CHECK(is(img, 10, 90, qRgb(0, 255, 0)));
    CHECK(is(img, 310, 90, qRgb(0, 0, 255)));
    CHECK(is(img, 150, 90, qRgb(0, 255, 0)));
    // Outside its range: no zoom
    CHECK(is(render(scene(a), 25), 10, 90, qRgb(255, 0, 0)));
    // Zoomed out: what it leaves free is black
    a.transform.zoomX = a.transform.zoomY = 0.5;
    const QImage small = render(scene(a), 12);
    CHECK(is(small, 10, 10, qRgb(0, 0, 0)));
    CHECK(is(small, 100, 90, qRgb(255, 0, 0))); // 80 + 20 * 2 = the red band's middle at 40
    // A keyframed zoom (a punch): bigger at its key than after it
    Clip punch = adjustment(2, 10, 10);
    Keys::setKey(punch, AnimParam::ZoomX, 0, 2.0);
    Keys::setKey(punch, AnimParam::ZoomY, 0, 2.0);
    Keys::setKey(punch, AnimParam::ZoomX, 9, 1.0);
    Keys::setKey(punch, AnimParam::ZoomY, 9, 1.0);
    CHECK(is(render(scene(punch), 10), 10, 90, qRgb(0, 255, 0)));
    CHECK(is(render(scene(punch), 19), 10, 90, qRgb(255, 0, 0)));
}

// ---- the preview (GPU path where there is a card) shows what the export writes ----
void testPreviewEqualsExport()
{
    std::printf("preview = export\n");
    Clip a = adjustment(2, 10, 10);
    desaturate(a);
    EffectRegistry::instance(a, "grade")->params["exposure"] = 0.5;
    a.transform.zoomX = a.transform.zoomY = 1.3;
    a.transform.opacity = 80;
    const Timeline tl = scene(a, {redSquare(3, 0, 40)});
    Picture::Options e;
    e.format = kFormat;
    e.mode = Picture::Mode::Export;
    e.gpu = false; // the export's reference: the CPU path
    Picture::Options p = e;
    p.mode = Picture::Mode::Preview;
    p.gpu = true;
    Picture::Renderer exporter(tl, e), preview(tl, p);
    const bool card = Picture::Gpu::Service::instance() != nullptr;
    std::printf("       GPU: %s\n", card ? "yes" : "no (CPU preview)");
    for (int f : {5, 12}) {
        const Picture::Frame x = exporter.render(f), y = preview.render(f);
        if (!CHECK(!x.isNull() && !y.isNull() && x.width() == y.width() && x.height() == y.height())) continue;
        const QImage xi = x.toImage(), yi = y.toImage();
        double sum = 0;
        int most = 0;
        for (int yy = 0; yy < xi.height(); ++yy)
            for (int xx = 0; xx < xi.width(); ++xx) {
                const QRgb u = xi.pixel(xx, yy), v = yi.pixel(xx, yy);
                for (int d : {qRed(u) - qRed(v), qGreen(u) - qGreen(v), qBlue(u) - qBlue(v)}) {
                    sum += std::abs(d);
                    most = std::max(most, std::abs(d));
                }
            }
        const double mean = sum / (xi.width() * xi.height() * 3);
        std::printf("       frame %d: mean %.3f, max %d, preview on the %s\n", f, mean, most, y.gpu() ? "card" : "CPU");
        CHECK(mean < (y.gpu() ? 2.0 : 0.01));
        if (f == 12) { // the red band: mostly gray (80 % of the desaturated, brighter picture)
            const QRgb e = xi.pixel(40, 90);
            std::printf("       red band at 80 %%: %s (export)\n", qPrintable(QColor(e).name()));
            CHECK(qRed(e) < 230 && qGreen(e) > 40 && qGreen(e) == qBlue(e));
        }
    }
}

// ---- an effect the card does not make (blur): the preview frame goes the CPU way, the same as the export ----
void testPreviewCpuFallback()
{
    std::printf("preview, blur on the CPU\n");
    Clip a = adjustment(2, 10, 10);
    EffectRegistry::add(a, "blur");
    const Timeline tl = scene(a);
    Picture::Options e;
    e.format = kFormat;
    e.mode = Picture::Mode::Export;
    e.gpu = false;
    Picture::Options p = e;
    p.mode = Picture::Mode::Preview;
    p.gpu = true;
    Picture::Renderer exporter(tl, e), preview(tl, p);
    const Picture::Frame x = exporter.render(12), y = preview.render(12);
    if (!CHECK(!x.isNull() && !y.isNull())) return;
    CHECK(!y.gpu());
    CHECK(x.toImage() == y.toImage());
    // blurred: the edge between the red and green band is soft
    const QRgb edge = x.toImage().pixel(80, 90);
    CHECK(qRed(edge) > 40 && qGreen(edge) > 40);
    // Outside its range the preview stays on the card
    if (Picture::Gpu::Service::instance()) CHECK(preview.render(5).gpu());
}

// ---- project file: round trip, the file's form ----
void testProjectFile(const QString& dir)
{
    std::printf("project file\n");
    Project p;
    ProjectData d;
    d.timeline = scene(adjustment(2, 10, 10));
    d.format = kFormat;
    p.load(d);
    p.edit("look", [&](Timeline& tl) {
        Clip& a = tl.video[1].clips[0];
        desaturate(a);
        a.transform.opacity = 70;
        a.fadeOut = 4;
        Keys::setKey(a, AnimParam::ZoomX, 2, 1.5);
    });
    const QString path = dir + "/adjustment.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData back;
    CHECK(ProjectFile::load(path, &back, &error));
    CHECK(back.timeline == p.timeline());
    const Clip* c = TimelineOps::findClip(back.timeline, 2);
    CHECK(c && c->isAdjustment() && c->mediaPath.isEmpty() && c->transform.opacity == 70);
    CHECK(c && EffectRegistry::has(*c, "grade"));
    // In the file: "adjustment": true and no media reference (an older version reads a clip without a source, which
    // draws nothing: the tracks below show as they are)
    const QJsonObject j = ProjectFile::clipJson(*c);
    CHECK(j.value("adjustment").toBool());
    CHECK(!j.contains("media") && !j.contains("title") && !j.contains("sequence"));
    CHECK(back.media.size() == p.data().media.size()); // no stray media entry for it
}

// ---- Editor::addAdjustment: above every clip in its range, selected, one undo step ----
void testEditor()
{
    std::printf("editor\n");
    Project p;
    ProjectData d;
    d.timeline = emptyTimeline();
    TimelineOps::ensureTracks(d.timeline, TrackKind::Video, 2);
    d.format = kFormat;
    p.load(d);
    p.edit("setup", [&](Timeline& tl) {
        tl.video[0].clips << media(p.newClipId(), g_bands, 0, 100);
        tl.video[1].clips << media(p.newClipId(), g_bands, 20, 10);
    });
    Selection sel;
    Editor editor(&p, &sel);
    const int steps = p.undoStack()->count();
    editor.addAdjustment(10, -1, 30);
    CHECK_EQ(p.undoStack()->count(), steps + 1);
    if (!CHECK(sel.ids().size() == 1)) return;
    TrackRef ref;
    const Clip* c = TimelineOps::findClip(p.timeline(), *sel.ids().begin(), &ref);
    CHECK(c && c->isAdjustment() && c->start == 10 && c->length() == 30);
    CHECK(ref.kind == TrackKind::Video && ref.index == 2); // above V2's clip in that range
    CHECK(c && c->displayName() == T("Einstellungsebene"));
    CHECK_EQ(I18n::translate("en", "Einstellungsebene"), QString("Adjustment Layer"));
    // Its start trims past its own "material" (no source): longer to the left like a title
    const int id = c->id;
    CHECK_EQ(TimelineOps::clampTrim(p.timeline(), {id}, TimelineOps::Edge::Start, -5, {}), -5);
    Timeline tl = p.timeline();
    TimelineOps::trimClips(tl, {id}, TimelineOps::Edge::Start, -5, {});
    const Clip* trimmed = TimelineOps::findClip(tl, id);
    CHECK(trimmed && trimmed->start == 5 && trimmed->length() == 35);
}

// ---- CLI: op adjustment, then a look on it, info names its kind ----
QString g_path;
QJsonObject run(const QString& name, QJsonObject raw)
{
    if (name == "edit") raw["full"] = true;
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}
QJsonObject edit(const QString& ops) { return run("edit", {{"project", g_path}, {"ops", ops}}); }
ProjectData saved()
{
    ProjectData d;
    QString error;
    ProjectFile::load(g_path, &d, &error);
    return d;
}

void testCli(const QString& dir)
{
    std::printf("cli\n");
    g_path = dir + "/cli.schneidi";
    {
        Project p;
        ProjectData d;
        d.timeline = emptyTimeline();
        d.format = kFormat;
        p.load(d);
        p.addMedia({g_bands, "bands.png", 25, false, false, true});
        p.edit("setup", [&](Timeline& tl) { tl.video[0].clips << media(p.newClipId(), g_bands, 0, 50); });
        QString error;
        CHECK(ProjectFile::save(p.data(), g_path, &error));
    }
    QJsonObject r = edit(R"([{"op":"adjustment","at":"0.4s","duration":"0.4s"}])");
    CHECK(r.value("changes").toObject().value("added").toArray().size() == 1);
    int id = 0;
    for (const QJsonValue& n : r.value("notes").toArray())
        if (n.toObject().contains("adjustment")) id = n.toObject().value("adjustment").toInt();
    if (!CHECK(id > 0)) {
        std::printf("       %s\n", QJsonDocument(r).toJson(QJsonDocument::Compact).constData());
        return;
    }
    ProjectData d = saved();
    TrackRef ref;
    const Clip* a = TimelineOps::findClip(d.timeline, id, &ref);
    CHECK(a && a->isAdjustment() && a->start == 10 && a->length() == 10);
    CHECK(ref.kind == TrackKind::Video && ref.index == 1);
    // A look on it with the ordinary clip op: the picture below turns gray in its range only
    edit(QString(R"([{"op":"color","clips":[%1],"saturation":0}])").arg(id));
    d = saved();
    const QImage in = render(d.timeline, 12), out = render(d.timeline, 25);
    CHECK(!in.isNull() && gray(in.pixel(40, 90)));
    CHECK(!out.isNull() && is(out, 40, 90, qRgb(255, 0, 0)));
    // info: kind adjustment
    const QJsonObject info = run("info", {{"project", g_path}});
    QString kind;
    for (const QJsonValue& t : info.value("timeline").toObject().value("tracks").toArray())
        for (const QJsonValue& c : t.toObject().value("clips").toArray())
            if (c.toObject().value("id").toInt() == id) kind = c.toObject().value("kind").toString();
    CHECK_EQ(kind, QString("adjustment"));
    // On a given track: there, overwriting only its range
    edit(R"([{"op":"adjustment","at":"1s","duration":"0.2s","track":"V3"}])");
    d = saved();
    CHECK(d.timeline.video.size() >= 3 && d.timeline.video[2].clips.size() == 1 && d.timeline.video[2].clips[0].isAdjustment());
    // help
    const QJsonObject help = run("help", {{"command", "edit"}, {"op", "adjustment"}});
    CHECK(QJsonDocument(help).toJson().contains("adjustment layer"));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("adjustment_clip");
    I18n::setLanguage("en");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    QImage bands(320, 180, QImage::Format_RGB32);
    const QRgb colours[4] = {qRgb(255, 0, 0), qRgb(0, 255, 0), qRgb(0, 0, 255), qRgb(255, 255, 255)};
    for (int y = 0; y < 180; ++y)
        for (int x = 0; x < 320; ++x) bands.setPixel(x, y, colours[x / 80]);
    g_bands = tmp.filePath("bands.png");
    bands.save(g_bands);
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    for (const bool gpu : {false, true}) {
        if (gpu && !Picture::Gpu::Service::instance()) break;
        g_gpu = gpu;
        std::printf("---- %s path\n", gpu ? "GPU" : "CPU");
        testGradeBelow();
        testAboveUntouched();
        testOpacityAndFades();
        testZoom();
    }
    g_gpu = false;
    testPreviewEqualsExport();
    testPreviewCpuFallback();
    testProjectFile(tmp.path());
    testEditor();
    testCli(tmp.path());
    return Check::result();
}
