// SPDX-License-Identifier: AGPL-3.0-only
// Custom effects (0.19): FFmpeg filter chain ("ffmpeg_filter") and shader ("shader").
// Filter: pixels change as the chain says (negate inverts, hue=s=0 is gray, fade follows the clip time), forbidden
// filters/options and broken chains are refused at edit time with the reason, the comp node "fx" runs it too, the
// project file keeps chain, shader code, values and keyframes. Shader: a compile error comes back with its line
// (needs qsb; the pixels on the card are tested by test_custom_shader). Sizes in a chain are project pixels: the
// preview at half size shows what the export shows scaled down (pixelize, crop, drawbox), as the own scanlines and noise.
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/CodeTrust.h"
#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/CustomEffects.h"
#include "engine/picture/Renderer.h"

#include "check.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUuid>

#include <atomic>
#include <clocale>
#include <thread>
#include <vector>

namespace PC = Picture::Custom;

namespace {

QString g_project;
bool g_quiet = false;

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (!g_quiet) std::printf("       unexpected error %s: %s\n", qPrintable(e.code), qPrintable(e.message));
        throw;
    }
}

QString messageOf(const QString& name, const QJsonObject& raw)
{
    g_quiet = true;
    try {
        run(name, raw);
    } catch (const Cli::Error& e) {
        g_quiet = false;
        return e.code + ": " + e.message;
    }
    g_quiet = false;
    return "none";
}

QJsonObject edit(const QJsonArray& ops) { return run("edit", {{"project", g_project}, {"ops", ops}}); }
QString editError(const QJsonArray& ops) { return messageOf("edit", {{"project", g_project}, {"ops", ops}}); }

ProjectData load()
{
    ProjectData d;
    ProjectFile::load(g_project, &d, nullptr);
    return d;
}

// A gradient picture (every channel different, opaque)
std::vector<uint8_t> gradient(int w, int h)
{
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &px[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(x * 255 / std::max(1, w - 1));
            p[1] = uint8_t(y * 255 / std::max(1, h - 1));
            p[2] = uint8_t((x + y) & 255);
            p[3] = 255;
        }
    return px;
}

void filterOnPixels()
{
    const int w = 64, h = 48;
    // negate inverts every colour channel and keeps the alpha
    {
        const std::vector<uint8_t> src = gradient(w, h);
        std::vector<uint8_t> px = src;
        QString why;
        CHECK(PC::applyFilter("negate", px.data(), w, h, 0.0, &why));
        CHECK_EQ(why, QString());
        int wrong = 0;
        for (size_t i = 0; i < px.size(); i += 4)
            for (int c = 0; c < 4; ++c)
                if (px[i + c] != (c == 3 ? src[i + c] : 255 - src[i + c])) ++wrong;
        CHECK_EQ(wrong, 0);
    }
    // hue=s=0 makes it gray (r = g = b within rounding)
    {
        std::vector<uint8_t> px = gradient(w, h);
        CHECK(PC::applyFilter("hue=s=0", px.data(), w, h, 0.0));
        int colored = 0;
        for (size_t i = 0; i < px.size(); i += 4)
            if (std::abs(px[i] - px[i + 1]) > 3 || std::abs(px[i + 1] - px[i + 2]) > 3) ++colored;
        CHECK_EQ(colored, 0);
    }
    // Time: a fade in over the first second is black at t = 0 and the picture itself after it (the same cached
    // graph, asked for different times)
    {
        const std::vector<uint8_t> src = gradient(w, h);
        std::vector<uint8_t> a = src, b = src;
        CHECK(PC::applyFilter("fade=t=in:st=0:d=1", a.data(), w, h, 0.0));
        CHECK(PC::applyFilter("fade=t=in:st=0:d=1", b.data(), w, h, 2.0));
        int lit = 0, changed = 0;
        for (size_t i = 0; i < a.size(); i += 4) {
            if (a[i] > 2 || a[i + 1] > 2 || a[i + 2] > 2) ++lit;
            if (std::abs(b[i] - src[i]) > 2 || std::abs(b[i + 1] - src[i + 1]) > 2) ++changed;
        }
        CHECK_EQ(lit, 0);
        CHECK_EQ(changed, 0);
        // Back to the start after the fade was done (a seek): black again, not the picture (fade's state only goes
        // forward in a cached graph); a fade-out after its end and back before it: the picture again
        std::vector<uint8_t> back = src;
        CHECK(PC::applyFilter("fade=t=in:st=0:d=1", back.data(), w, h, 0.0));
        CHECK(back == a);
        std::vector<uint8_t> out = src, before = src;
        CHECK(PC::applyFilter("fade=t=out:st=1:d=1", out.data(), w, h, 3.0));
        CHECK(PC::applyFilter("fade=t=out:st=1:d=1", before.data(), w, h, 0.5));
        CHECK(before == src && out != src);
    }
    // A time inside a fade gives the same picture whether reached frame by frame, after a jump back from behind the
    // fade, or first thing on a fresh thread (a fresh cached graph): the fade goes by the clip time only
    {
        const char* chain = "fade=t=in:st=1:d=2";
        const std::vector<uint8_t> src = gradient(w, h);
        std::vector<uint8_t> forward = src;
        for (double t : {0.0, 0.5, 1.0, 1.5}) {
            std::vector<uint8_t> px = src;
            CHECK(PC::applyFilter(chain, px.data(), w, h, t));
        }
        CHECK(PC::applyFilter(chain, forward.data(), w, h, 2.0));
        std::vector<uint8_t> after = src, back = src, fresh = src;
        CHECK(PC::applyFilter(chain, after.data(), w, h, 3.5));
        CHECK(PC::applyFilter(chain, back.data(), w, h, 2.0));
        bool freshOk = false;
        std::thread([&] { freshOk = PC::applyFilter(chain, fresh.data(), w, h, 2.0); }).join();
        CHECK(freshOk);
        CHECK(forward != src && forward != std::vector<uint8_t>(src.size(), 0)); // half way: neither black nor full
        CHECK(back == forward);
        CHECK(fresh == forward);
        CHECK(after == src);
    }
    // fade's frame form counts the cached graph's frames, not the clip's: refused, the message names st and d
    for (const char* chain : {"fade=in:0:30", "fade=t=in:s=5:n=10", "fade=t=out:start_frame=3:nb_frames=4",
                              "fade=t=in:st=1", "fade=t=in:st=0:d=1:n=10", "fade=t=in:d=0"}) {
        QString why;
        std::vector<uint8_t> px = gradient(w, h);
        CHECK(!PC::applyFilter(chain, px.data(), w, h, 0.0, &why));
        if (!CHECK(why.contains("counts frames") && why.contains("st and d")))
            std::printf("       %s: %s\n", chain, qPrintable(why));
    }
    // Frame numbers in expressions count the cached graph's frames, not the clip's: refused (t is the time)
    for (const char* chain : {"hue=h=n*5", "rotate=a=n/50", "geq=lum='N':cb=128:cr=128", "crop=w=iw/2:x=n",
                              "hue=enable='gt(n,3)':s=0"}) {
        QString why;
        std::vector<uint8_t> px = gradient(w, h);
        CHECK(!PC::applyFilter(chain, px.data(), w, h, 0.0, &why));
        if (!CHECK(why.contains("frame number"))) std::printf("       %s: %s\n", chain, qPrintable(why));
    }
    for (const char* chain : {"hue=h=t*5", "rotate=a=t/2:c=none", "hue=enable='gt(t,3)':s=0"}) {
        QString why;
        std::vector<uint8_t> px = gradient(w, h);
        if (!CHECK(PC::applyFilter(chain, px.data(), w, h, 0.0, &why))) std::printf("       %s: %s\n", chain, qPrintable(why));
    }
    // A chain that changes the size is scaled back: the picture keeps its size
    {
        std::vector<uint8_t> px = gradient(w, h);
        CHECK(PC::applyFilter("crop=iw/2:ih/2:0:0", px.data(), w, h, 0.0));
        CHECK(px[size_t(h - 1) * w * 4 + (w - 1) * 4 + 0] < 140); // the top-left quarter fills the picture
    }
    // eq: brightness lifts a gray, contrast spreads it from the middle, saturation 0 makes it gray, and with
    // eval=frame an expression of t changes over time
    {
        auto gray = [&](const char* chain, double t, int value) {
            std::vector<uint8_t> px(size_t(w) * h * 4, uint8_t(value));
            for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
            QString why;
            if (!CHECK(PC::applyFilter(chain, px.data(), w, h, t, &why))) std::printf("       %s\n", qPrintable(why));
            return int(px[size_t(h / 2) * w * 4 + (w / 2) * 4 + 1]);
        };
        CHECK(gray("eq=brightness=0.2", 0.0, 100) > 140);
        CHECK(gray("eq=brightness=-0.2", 0.0, 100) < 60);
        CHECK(gray("eq=contrast=2", 0.0, 90) < 60);
        CHECK(gray("eq=contrast=2", 0.0, 170) > 200);
        CHECK(std::abs(gray("eq", 0.0, 100) - 100) <= 2);
        CHECK(gray("eq=gamma=2", 0.0, 64) > 100);
        CHECK(std::abs(gray("eq=gamma=2:gamma_weight=0", 0.0, 64) - 64) <= 3);
        const int early = gray("eq=brightness='0.2*t':eval=frame", 0.0, 100);
        const int late = gray("eq=brightness='0.2*t':eval=frame", 1.0, 100);
        CHECK(std::abs(early - 100) <= 3);
        CHECK(late > 140);
        CHECK(gray("eq=brightness='0.2*t*t':eval=frame", 1.0, 100) > 140); // each t is the time
        std::vector<uint8_t> px = gradient(w, h);
        CHECK(PC::applyFilter("eq=saturation=0", px.data(), w, h, 0.0));
        int colored = 0;
        for (size_t i = 0; i < px.size(); i += 4)
            if (std::abs(px[i] - px[i + 1]) > 3 || std::abs(px[i + 1] - px[i + 2]) > 3) ++colored;
        CHECK_EQ(colored, 0);
    }
    // An empty chain changes nothing
    {
        const std::vector<uint8_t> src = gradient(w, h);
        std::vector<uint8_t> px = src;
        CHECK(PC::applyFilter("  ", px.data(), w, h, 0.0));
        CHECK(px == src);
    }
}

// Rough cost at 1920x1080 (printed, not checked: depends on the machine)
void filterTiming()
{
    const int w = 1920, h = 1080;
    std::vector<uint8_t> px = gradient(w, h);
    for (const char* chain : {"negate", "hue=s=0,edgedetect", "gblur=sigma=8",
                              "eq=brightness=0.05:contrast=1.2:saturation=1.2", "eq=brightness=0.05",
                              "eq=brightness='0.1*t':eval=frame"}) {
        PC::applyFilter(chain, px.data(), w, h, 0.0); // builds the graph
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 5; ++i) PC::applyFilter(chain, px.data(), w, h, i / 25.0);
        std::printf("filter %s 1920x1080: %.1f ms per frame\n", chain, t.nsecsElapsed() / 5e6);
    }
}

void filterChecks()
{
    auto refused = [](const char* chain, const char* expect) {
        const QString why = PC::checkFilter(QString::fromUtf8(chain));
        if (!CHECK(why.contains(QString::fromUtf8(expect), Qt::CaseInsensitive)))
            std::printf("       chain %s: %s\n", chain, qPrintable(why));
    };
    CHECK_EQ(PC::checkFilter("negate"), QString());
    CHECK_EQ(PC::checkFilter("hue=s=0,edgedetect"), QString());
    CHECK_EQ(PC::checkFilter("gblur=sigma=4,vignette"), QString());
    // Files, commands, other inputs: refused before any filter is made
    refused("movie=/etc/passwd", "not allowed");
    refused("negate,sendcmd=f=cmds.txt", "not allowed");
    refused("zmq", "not allowed");
    refused("subtitles=a.srt", "not allowed");
    refused("lut3d=file=a.cube", "not allowed");
    refused("curves=psfile=a.acv", "would use a file");
    refused("selectivecolor=psfile=a.asv", "would use a file");
    // Options by type and reviewed name: curves' plot writes a gnuplot file (a name without "file"), also when it
    // is reached by position; text options not reviewed and the generic ones other than enable are refused
    refused("curves=preset=vintage:plot=plot.txt", "would use a file");
    refused("curves=none:0/0:0/0:0/0:0/0:0/0:a.acv", "would use a file");
    refused("hue=s=0:threads=4", "no option 'threads'");
    refused("drawbox=box_source=x:enable=1,hue=s=0:extra_hw_frames=2", "no option 'extra_hw_frames'");
    // ... while the normal uses of curves and the other text options still work
    CHECK_EQ(PC::checkFilter("curves=preset=vintage"), QString());
    CHECK_EQ(PC::checkFilter("curves=vintage"), QString());
    CHECK_EQ(PC::checkFilter("curves=r='0/0 0.5/0.6 1/1':all='0/0.1 1/0.9'"), QString());
    CHECK_EQ(PC::checkFilter("hue=s=0:enable='between(t,0,1)'"), QString());
    CHECK_EQ(PC::checkFilter("drawbox=x=4:y=4:w=10:h=10:c=red@0.5:t=fill,rotate=a=PI/8:c=black"), QString());
    CHECK_EQ(PC::checkFilter("lutrgb=r=negval:g=val*0.5,convolution=0m='0 -1 0 -1 5 -1 0 -1 0'"), QString());
    CHECK_EQ(PC::checkFilter("scale=w=iw/2:h=-2:flags=bicubic,format=pix_fmts=gray,setsar=r=1"), QString());
    // Expressions that loop (an endless while() would hang the edit or a render thread for good) and pictures much
    // larger than the input are refused; a chain slower than its time budget too
    refused("geq=lum='while(1\\,1)'", "uses while()");
    refused("geq=lum='WHILE (1,1)':cb=128:cr=128", "uses while()");
    refused("geq=lum='st(0\\,X)+ld(0)':cb=128:cr=128", "uses st()");
    refused("hue=s=0:enable='while(1,1)'", "uses while()");
    refused("pad=w=16000:h=16000", "at most");
    refused("scale=w=iw*3:h=ih*3", "at most");
    CHECK_EQ(PC::checkFilter("transpose,pad=w=iw+20:h=ih+20"), QString());
    {
        QString slow = "negate";
        for (int i = 0; i < 40; ++i) slow += ",gblur=sigma=30:steps=6,geq=lum='taylor(sin(X),Y,9)':cb=128:cr=128";
        QElapsedTimer t;
        t.start();
        const QString why = PC::checkFilter(slow, {}, 1);
        if (!CHECK(why.contains("takes too long"))) std::printf("       %s\n", qPrintable(why));
        CHECK(t.elapsed() < 500); // the caller does not wait for the slow chain
        CHECK_EQ(PC::checkFilter(slow), QString()); // fine with the normal budget
    }
    // Tried at the picture's size: a fixed crop fits a 1080p clip but not the small fallback picture
    CHECK_EQ(PC::checkFilter("crop=1280:720", QSize(1920, 1080)), QString());
    CHECK(!PC::checkFilter("crop=1280:720").isEmpty());
    // Temporal noise keeps a random state per graph (preview and export would differ): only still noise
    refused("noise=alls=20:allf=t", "flag 't'");
    refused("noise=alls=20:allf=u+a", "flag 'a'");
    refused("noise=c0s=20:c0_flags=2", "flag '2'");
    CHECK_EQ(PC::checkFilter("noise=alls=20:allf=u+p"), QString());
    CHECK_EQ(PC::checkFilter("noise=c0s=10"), QString());
    // Not one linear chain
    refused("negate;hue=s=0", "one linear chain");
    refused("[in]negate[out]", "labels");
    // Unknown filter or option, bad value
    // A name not on the list is refused before FFmpeg parses it (a slim build cannot parse the arguments of a filter
    // it lacks): the same answer in every build, also with a positional argument
    refused("nosuchfilter", "filter 'nosuchfilter' is not allowed");
    refused("nosuchfilter=1", "filter 'nosuchfilter' is not allowed");
    refused("negate,nosuchfilter=a.srt:x", "filter 'nosuchfilter' is not allowed");
    refused("negate,'quoted,part'", "is not allowed");
    // FFmpeg's messages without its pointer prefixes ("[AVFilterGraph @ 0x…]")
    for (const char* bad : {"gblur=sigma=abc", "negate,,hue", "hue=h=1=2"}) {
        const QString why = PC::checkFilter(QString::fromUtf8(bad));
        if (!CHECK(!why.isEmpty() && !why.contains(" @ ") && !why.contains("0x")))
            std::printf("       chain %s: %s\n", bad, qPrintable(why));
    }
    refused("hue=bogus=1", "no option 'bogus'");
    CHECK(!PC::checkFilter("gblur=sigma=abc").isEmpty());
    // GPL-only filters are not on the list (the bundled FFmpeg has none)
    refused("boxblur=2", "not allowed");
    // eq (GPL in FFmpeg) is made of allowed filters: its numbers and expressions work, the usual refusals still apply
    CHECK(PC::allowedFilters().contains("eq"));
    CHECK_EQ(PC::checkFilter("eq=brightness=0.06:contrast=1.2:saturation=1.3:gamma=0.9"), QString());
    CHECK_EQ(PC::checkFilter("eq=1.1:0.05:1.2"), QString()); // positional, as in FFmpeg
    CHECK_EQ(PC::checkFilter("eq"), QString());
    CHECK_EQ(PC::checkFilter("eq=gamma_r=1.2:gamma_b=0.8:gamma_weight=0.5,negate"), QString());
    CHECK_EQ(PC::checkFilter("eq=brightness='0.1*sin(t)':eval=frame:enable='between(t,0,2)'"), QString());
    refused("eq=brightness='while(1,1)'", "uses 'while'");
    refused("eq=contrast='st(0,1)'", "uses 'st'");
    refused("eq=brightness='n/100'", "uses 'n'");
    // Only t, constants and pure functions: nothing of the filters eq is made of, no frame counters, no loops
    refused("eq=brightness='val/maxval'", "uses 'val'");
    refused("eq=brightness='pts*tb'", "uses 'pts'");
    refused("eq=contrast='root(t,1)':eval=frame", "uses 'root'");
    refused("eq=gamma='random(0)'", "uses 'random'");
    CHECK_EQ(PC::checkFilter("eq=brightness=1e-2:contrast='if(gt(PI,3),1.1,1)'"), QString());
    CHECK_EQ(PC::checkFilter("eq=saturation='1+0.5*sin(t)':eval=frame"), QString());
    // eq's own filter names cannot be taken, and labels/instance names on eq get the usual answers
    refused("lutrgb@eq0=r=val,eq=brightness=0.1", "kept for eq");
    refused("[a]eq=brightness=0.1", "no link labels");
    refused("eq@x=brightness=0.1", "no instance name");
    refused("eq=sharpness=1", "no option 'sharpness'");
    refused("eq=eval=sometimes", "eval is init or frame");
    refused("eq=brightness='0.1*t'", "add eval=frame");
    refused("eq=brightness=0.1,noise=alls=20:allf=t", "flag 't'");
    // A bad chain at render time: nothing drawn, no crash, the picture stays
    {
        std::vector<uint8_t> px = gradient(16, 16);
        const std::vector<uint8_t> src = px;
        QString why;
        CHECK(!PC::applyFilter("movie=x", px.data(), 16, 16, 0.0, &why));
        CHECK(!why.isEmpty());
        CHECK(px == src);
    }
}

// Mean absolute difference per channel (0..255)
double difference(const QImage& a, const QImage& b)
{
    if (a.size() != b.size() || a.isNull()) return 255;
    const QImage x = a.convertToFormat(QImage::Format_RGB32), y = b.convertToFormat(QImage::Format_RGB32);
    double sum = 0;
    for (int j = 0; j < x.height(); ++j) {
        const auto* p = reinterpret_cast<const QRgb*>(x.constScanLine(j));
        const auto* q = reinterpret_cast<const QRgb*>(y.constScanLine(j));
        for (int i = 0; i < x.width(); ++i)
            sum += std::abs(qRed(p[i]) - qRed(q[i])) + std::abs(qGreen(p[i]) - qGreen(q[i]))
                   + std::abs(qBlue(p[i]) - qBlue(q[i]));
    }
    return sum / (3.0 * x.width() * x.height());
}

// A clip with one effect rendered at the project size (export) and at half size (preview): the preview must be the
// export scaled down. Returns {preview vs export scaled down, preview vs the clip without the effect scaled down}.
std::pair<double, double> previewVsExport(const QString& still, const QString& effect, const QVariantMap& params)
{
    Clip c;
    c.id = 1;
    c.mediaPath = still;
    c.start = 0;
    c.in = 0;
    c.out = 24;
    Timeline plain;
    plain.video.resize(1);
    plain.video[0].clips = {c};
    EffectRegistry::add(c, effect);
    for (EffectInstance& e : c.effects)
        if (e.effectId == effect) e.params = params;
    Timeline tl = plain;
    tl.video[0].clips = {c};
    ProjectFormat f;
    f.width = 640;
    f.height = 360;
    f.rate = FrameRate{25, 1};
    Picture::Options o;
    o.format = f;
    o.gpu = false;
    o.mode = Picture::Mode::Export;
    const QSize half(320, 180);
    const QImage full = Picture::Renderer(tl, o).render(3).toImage().scaled(half, Qt::IgnoreAspectRatio,
                                                                                Qt::SmoothTransformation);
    const QImage none = Picture::Renderer(plain, o).render(3).toImage().scaled(half, Qt::IgnoreAspectRatio,
                                                                                   Qt::SmoothTransformation);
    o.mode = Picture::Mode::Preview;
    o.output = half;
    const QImage preview = Picture::Renderer(tl, o).render(3).toImage();
    return {difference(preview, full), difference(preview, none)};
}

void projectScale(const QString& dir)
{
    // A picture with detail at every scale: a gradient with a fine checker over it, mid gray around the middle
    QImage img(640, 360, QImage::Format_RGB32);
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x) {
            const int checker = ((x / 8 + y / 8) & 1) ? 40 : 0;
            img.setPixel(x, y, qRgb(60 + x * 120 / 640 + checker, 70 + y * 110 / 360 + checker, 128));
        }
    const QString still = dir + "/detail.png";
    if (!CHECK(img.save(still))) return;
    // Chains with pixel sizes: as large in the preview as in the export (crop=480:270 used to fail on the 320x180
    // preview picture: the preview showed the clip uncropped)
    for (const QString chain : {QStringLiteral("pixelize=w=40:h=40"), QStringLiteral("crop=480:270"),
                                QStringLiteral("drawbox=x=100:y=60:w=200:h=100:color=red:t=fill"),
                                QStringLiteral("gblur=sigma=12")}) {
        CodeTrust::trust("ffmpeg_filter", chain);
        const auto [same, changed] = previewVsExport(still, PC::kFilterId, {{PC::kChainKey, chain}});
        std::printf("%s: preview vs export %.2f (vs no effect %.2f)\n", qPrintable(chain), same, changed);
        CHECK(same < 3.5); // scaled twice (to project size and back): soft edges differ a little
        CHECK(changed > 3 * same);
    }
    // Own effects with a pixel pitch: scanlines every other project line, noise with project-pixel grain
    {
        const auto [same, changed] = previewVsExport(still, "frei0r.scanline0r", {});
        std::printf("scanlines: preview vs export %.2f (vs no effect %.2f)\n", same, changed);
        CHECK(same < 1.0);
        CHECK(changed > 3 * same);
    }
    {
        const auto [same, changed] = previewVsExport(still, "frei0r.rgbnoise", {{"0", 0.3}});
        std::printf("noise: preview vs export %.2f (vs no effect %.2f)\n", same, changed);
        CHECK(same < 2.5);
        CHECK(changed > 2 * same);
    }
}

void fxNode()
{
    Picture::Comp::Buf src(Picture::Comp::Buf::Rgba, 32, 18);
    const std::vector<uint8_t> g = gradient(32, 18);
    src.px = g;
    Picture::Comp::RunOptions opt;
    opt.size = QSize(32, 18);
    Picture::Comp::Buf out;
    // Code nobody trusted passes the picture through (core/CodeTrust.h); trusted, it runs
    CHECK(Picture::Comp::runNode("fx", {{"effect", "ffmpeg_filter"}, {"e_chain", "negate"}}, {{"src", src}}, opt, &out));
    if (CHECK_EQ(out.px.size(), g.size())) CHECK_EQ(int(out.px[4 * 5]), int(g[4 * 5]));
    CodeTrust::trust("ffmpeg_filter", QStringLiteral("negate"));
    CHECK(Picture::Comp::runNode("fx", {{"effect", "ffmpeg_filter"}, {"e_chain", "negate"}}, {{"src", src}}, opt, &out));
    if (CHECK_EQ(out.px.size(), g.size())) CHECK_EQ(int(out.px[4 * 5]), 255 - g[4 * 5]);
    // The fx node with a custom effect is never cached as static (the chain may use the time)
    const Picture::Comp::NodeType* k = Picture::Comp::find("fx");
    if (CHECK(k)) CHECK(Picture::Comp::varies(*k, {{"effect", "ffmpeg_filter"}}));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C"); // as schneidi and schneidi-cli do: FFmpeg reads numbers with a dot
    Check::initApp("custom_effects");
    Check::initEngine();
    QTemporaryDir dir;

    CHECK(EffectRegistry::find("ffmpeg_filter") && EffectRegistry::find("shader"));
    const bool filters = PC::filterAvailable();
    if (filters) {
        filterOnPixels();
        filterChecks();
        filterTiming();
        fxNode();
        projectScale(dir.path());
    } else {
        std::printf("no libavfilter in this build: only the 'not available' answer is tested\n");
        CHECK(PC::checkFilter("negate").contains("not available"));
    }

    // Through the CLI: the effect on a green clip, the picture in `frames`, refusals with the reason
    const QString still = dir.filePath("green.png");
    {
        QImage img(320, 180, QImage::Format_RGB32);
        img.fill(QColor(0, 255, 0));
        CHECK(img.save(still));
    }
    g_project = dir.filePath("custom.schneidi");
    run("new", {{"project", g_project}, {"width", 320}, {"height", 180}, {"fps", 25}, {"media", QJsonArray{still}}});
    edit({QJsonObject{{"op", "append"}, {"media", still}, {"duration", "2s"}}});
    int clip = 0;
    {
        const ProjectData d = load();
        if (!CHECK(!d.timeline.video.isEmpty() && !d.timeline.video[0].clips.isEmpty())) return Check::result();
        clip = d.timeline.video[0].clips.first().id;
    }
    if (filters) {
        edit({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "ffmpeg_filter"},
                          {"params", QJsonObject{{"chain", "negate"}}}}});
        const QJsonObject r = run("frames", {{"source", g_project}, {"out", dir.filePath("f")}, {"width", 320}, {"at", QJsonArray{10}}});
        const QImage img(r["frames"].toArray().first().toObject()["file"].toString());
        if (CHECK(!img.isNull())) {
            const QColor c = img.pixelColor(160, 90);
            CHECK(c.red() > 250 && c.green() < 5 && c.blue() > 250); // green inverted = magenta
        }
        const QString bad = editError({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "ffmpeg_filter"},
                                                   {"params", QJsonObject{{"chain", "movie=/etc/passwd"}}}}});
        CHECK(bad.startsWith("BAD_ARGUMENT") && bad.contains("not allowed"));
        const QString badOpt = editError({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}},
                                                      {"effect", "ffmpeg_filter"},
                                                      {"params", QJsonObject{{"chain", "hue=bogus=2"}}}}});
        CHECK(badOpt.contains("no option 'bogus'"));
        // tried at the timeline's size (320x180): a fixed crop larger than the small fallback picture is fine
        CHECK_EQ(editError({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "ffmpeg_filter"},
                                        {"params", QJsonObject{{"chain", "crop=200:100"}}}}}),
                 QString("none"));
        edit({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "ffmpeg_filter"},
                          {"params", QJsonObject{{"chain", "negate"}}}}});
        // the refused chain did not replace the stored one
        const ProjectData d = load();
        const Clip* c = TimelineOps::findClip(d.timeline, clip);
        CHECK(c && EffectRegistry::value(*c, "ffmpeg_filter", "chain").toString() == "negate");
        // effects lists the allowed filters
        const QJsonObject e = run("effects", {{"effect", "ffmpeg_filter"}});
        CHECK(e["effects"].toArray().first().toObject()["allowed_filters"].toArray().contains(QJsonValue("negate")));
    }

    // Shader: the compile error comes back with the user's line; values and keyframes are stored
    QString noCompiler;
    const bool compiler = PC::shaderCompilerAvailable(&noCompiler);
    if (compiler) {
        CHECK_EQ(PC::checkShader("vec4 effect(vec2 uv) { return pixel(uv) * p1; }"), QString());
        const QString err = PC::checkShader("vec4 effect(vec2 uv)\n{\n    return pixel(uv) * undefinedThing;\n}");
        if (!CHECK(err.contains("undefinedThing") && err.contains("3"))) std::printf("       %s\n", qPrintable(err));
        CHECK(PC::checkShader("void main2() {}").contains("vec4 effect"));
        // Render threads asking for the same new shader at once start the compiler once
        {
            const QString fresh = QString("// %1\nvec4 effect(vec2 uv) { return pixel(uv).bgra; }").arg(QUuid::createUuid().toString());
            const int before = PC::shaderCompilerRuns();
            std::vector<std::thread> threads;
            std::atomic<int> ok{0};
            for (int i = 0; i < 6; ++i)
                threads.emplace_back([&] {
                    if (PC::checkShader(fresh).isEmpty()) ++ok;
                });
            for (std::thread& t : threads) t.join();
            CHECK_EQ(ok.load(), 6);
            CHECK_EQ(PC::shaderCompilerRuns() - before, 1);
        }
        // Normal code with helpers, #define/#if and bounded loops compiles
        const QString blur = "#define R 4\n#if R > 2\nconst float k = 1.0;\n#endif\n// a box blur, in comments: while #include\n"
                             "float w(in float x) { return x * k; }\n"
                             "vec4 effect(vec2 uv) {\n  vec4 s = vec4(0.0);\n"
                             "  for (int y = -4; y <= 4; ++y)\n    for (int x = -4; x <= 4; x++)\n"
                             "      s += pixel(uv + vec2(x, y) / resolution);\n  return s / w(81.0);\n}";
        if (!CHECK_EQ(PC::checkShader(blur), QString())) std::printf("       %s\n", qPrintable(PC::checkShader(blur)));
        // Refused before the compiler: files, features, own resources, loops that may not end
        auto refusedShader = [](const QString& body, const char* expect) {
            const QString why = PC::checkShader("vec4 effect(vec2 uv) { return pixel(uv); }\n" + body);
            if (!CHECK(why.contains(QString::fromUtf8(expect), Qt::CaseInsensitive)))
                std::printf("       %s: %s\n", qPrintable(body), qPrintable(why));
        };
        refusedShader("#extension GL_GOOGLE_include_directive : enable\n#include \"/etc/passwd\"\n", "no #extension");
        refusedShader("#include \"/etc/passwd\"\n", "no #include");
        refusedShader("#line 5\n", "no #line");
        refusedShader("#pragma optimize(off)\n", "no #pragma");
        refusedShader("  #  version 450\n", "no #version");
        refusedShader("#\\\ninclude \"x\"\n", "backslash");
        refusedShader("layout(std430, binding = 2) buffer B { float v[]; };\n", "'layout'");
        refusedShader("uniform sampler2D other;\n", "'uniform'");
        refusedShader("shared float s;\n", "'shared'");
        refusedShader("float f(image2D i) { return 0.0; }\n", "'image2D'");
        refusedShader("float f() { float x = 0.0; while (true) x += 1.0; return x; }\n", "no while");
        refusedShader("float f() { float x = 0.0; do { x += 1.0; } while (x > 0.0); return x; }\n", "no do");
        refusedShader("float f() { float x = 0.0; for (int i = 0; i < 1000; ++i) x += 1.0; return x; }\n", "1000 steps");
        refusedShader("float f() { float x = 0.0; for (float i = 0.0; i < 9.0; i += 1.0) x += 1.0; return x; }\n", "every loop");
        refusedShader("float f() { float x = 0.0; for (;;) x += 1.0; return x; }\n", "every loop");
        refusedShader("float f() { float x = 0.0; for (int i = 0; i < 9; ++i) { x += 1.0; i = 0; } return x; }\n", "changed in the loop");
        refusedShader("float f() { float x = 0.0; for (int i = 0; i < 9; ++i) { x += 1.0; i--; } return x; }\n", "changed in the loop");
        refusedShader("void z(inout int k) { k = 0; }\nfloat f() { for (int i = 0; i < 9; ++i) z(i); return 0.0; }\n", "'inout'");
        refusedShader("#define I i\nfloat f() { for (int i = 0; i < 9; ++i) I = 0; return 0.0; }\n", "macro");
        refusedShader("#define Z(a) a = 0\nfloat f() { for (int i = 0; i < 9; ++i) Z(i); return 0.0; }\n", "no =");
        refusedShader("#define P(a) a\nfloat f() { for (int i = 0; i < 9; ++i) P(i)++; return 0.0; }\n", "( … )");
        refusedShader("#define F for\nfloat f() { F (int i = 0; i < 9; ++i) {} return 0.0; }\n", "every loop");
        refusedShader("#define C(a, b) a ## b\n", "##");
        refusedShader("float f() { float x = 0.0; for (int a = 0; a < 64; ++a) for (int b = 0; b < 64; ++b) x += 1.0; "
                      "for (int c = 0; c < 2; ++c) x += 1.0; return x; }\n",
                      "4096");
        const QString bad = editError({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "shader"},
                                                   {"params", QJsonObject{{"code", "vec4 effect(vec2 uv) { return x; }"}}}}});
        CHECK(bad.startsWith("BAD_ARGUMENT") && bad.contains("shader.code"));
    } else {
        std::printf("no shader compiler (%s): compile checks skipped\n", qPrintable(noCompiler));
        CHECK(!PC::checkShader("vec4 effect(vec2 uv) { return pixel(uv); }").isEmpty());
    }
    const QString code = "vec4 effect(vec2 uv) { return mix(pixel(uv), color1, p1); }";
    QJsonObject params{{"p1", 0.25}, {"color1", "#ff0000"}};
    if (compiler) params["code"] = code;
    edit({QJsonObject{{"op", "effect"}, {"clips", QJsonArray{clip}}, {"effect", "shader"}, {"params", params}},
          QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{clip}}, {"param", "shader.p2"}, {"at", 0}, {"value", 1}},
          QJsonObject{{"op", "keyframe"}, {"clips", QJsonArray{clip}}, {"param", "shader.p2"}, {"at", 25}, {"value", 3}}});
    {
        // Round trip through the project file (edit saved it; load it again)
        const ProjectData d = load();
        const Clip* c = TimelineOps::findClip(d.timeline, clip);
        if (CHECK(c)) {
            if (filters) CHECK_EQ(EffectRegistry::value(*c, "ffmpeg_filter", "chain").toString(), QString("negate"));
            if (compiler) CHECK_EQ(EffectRegistry::value(*c, "shader", "code").toString(), code);
            CHECK_EQ(EffectRegistry::value(*c, "shader", "p1").toDouble(), 0.25);
            CHECK_EQ(EffectRegistry::value(*c, "shader", "color1").value<QColor>(), QColor(255, 0, 0));
            const AnimParam p2 = Keys::effectParam("shader", "p2");
            CHECK(Keys::animated(*c, p2));
            CHECK(std::abs(Keys::valueAt(*c, p2, 12.5) - 2.0) < 1e-6);
            // the shader comes after the filter (the clip's order)
            const QStringList order = EffectRegistry::order(*c);
            if (filters) CHECK(order.indexOf("ffmpeg_filter") >= 0 && order.indexOf("ffmpeg_filter") < order.indexOf("shader"));
        }
    }
    return Check::result();
}
