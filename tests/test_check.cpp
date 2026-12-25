// SPDX-License-Identifier: AGPL-3.0-only
// Check before export (core/ExportCheck.h, CLI/MCP `check`): gaps without picture (also from hidden tracks and
// disabled clips), offline media, subtitles too short/too fast/past the end; sound: no sound, clipping, true peak with
// and without the limiter advice, loudness off the target, silence at the end/start/inside, silentStretches,
// overlayBlockAt. Vertical videos: titles
// and subtitles where TikTok/Reels/Shorts cover them, the hook. Mix: which track is music, a track with events buried
// under the music (also not when the music is ducked, not for flat noise). Stutter (core/Stutter.h): jumps in the time
// stamps, stretches, clean parts, the clips that use them. Then the commands: the packet scan of real files (MP4 with
// B-frames, MKV, a clean file, disk cache), `probe` gaps, `highlights` stutter/clean, `check` on a small project and
// its render, on a project with a clip at frame 2^30 (sound measured at most a day), on a vertical project (buried game sound, title at the bottom, still start) against a normal 16:9 one
// (no new findings), and a clip over a stutter.
#include "cli/AnalysisDetail.h"
#include "cli/Commands.h"
#include "core/AppPaths.h"
#include "core/Captions.h"
#include "core/ExportCheck.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Stutter.h"
#include "core/Subtitles.h"
#include "engine/FrameGaps.h"
#include "engine/MotionScan.h"

#include "check.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QImage>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cmath>

namespace {

Clip clip(int id, int start, int length, const QString& media = {})
{
    Clip c;
    c.id = id;
    c.kind = media.isEmpty() ? ClipKind::Title : ClipKind::Media;
    c.mediaPath = media;
    c.start = start;
    c.out = length - 1;
    return c;
}

QStringList checks(const QVector<ExportCheck::Issue>& issues)
{
    QStringList out;
    for (const ExportCheck::Issue& i : issues) out << i.check;
    return out;
}

const ExportCheck::Issue* find(const QVector<ExportCheck::Issue>& issues, const QString& check)
{
    for (const ExportCheck::Issue& i : issues)
        if (i.check == check) return &i;
    return nullptr;
}

float lin(double db) { return float(std::pow(10.0, db / 20)); }
// Power of a 400 ms loudness block of this many LUFS (LoudnessMeter::blocks)
double power(double lufs) { return std::pow(10.0, (lufs + 0.691) / 10); }

// Impact hints on synthetic shots: a 1080x1920 frame, clips of 40 frames at 24 fps
ProjectFormat tall()
{
    ProjectFormat f;
    f.width = 1080;
    f.height = 1920;
    f.rate = FrameRate{24, 1};
    return f;
}
ExportCheck::HintShot shot(int id, const QRectF& figure, QSize source = QSize(1080, 1920))
{
    return {clip(id, (id - 1) * 40, 40, "/a.mp4"), figure, source};
}

void impactHints()
{
    const ProjectFormat f = tall();
    const QRectF small(0.3, 0.3, 0.4, 0.35), big(0.05, 0.05, 0.9, 0.9);
    // framing_same: 4 small figures of the same size in a row
    {
        QVector<ExportCheck::HintShot> s{shot(1, small), shot(2, small), shot(3, small)};
        CHECK(!ExportCheck::framingSame(s, f)); // three are no series
        s << shot(4, small);
        const auto h = ExportCheck::framingSame(s, f);
        if (CHECK(h.has_value())) {
            CHECK_EQ(h->check, QString("framing_same"));
            CHECK(!h->message.contains('\n'));
            for (int i = 1; i <= 4; ++i) CHECK(h->message.contains(QString("%1 (").arg(i))); // ids and times
            CHECK_EQ(h->ops.size(), 1); // one template, a real close-up to check with frames
            const QJsonObject op = h->ops.first();
            CHECK_EQ(op["op"].toString(), QString("transform"));
            CHECK_EQ(op["zoom"].toDouble(), 2.2);
            CHECK(op["why"].toString().contains("frames"));
        }
        // Aimed at the upper part of the moving area, the picture still covering the frame
        QVector<ExportCheck::HintShot> off;
        for (int i = 1; i <= 4; ++i) off << shot(i, QRectF(0.1, 0.2, 0.3, 0.4));
        const auto o = ExportCheck::framingSame(off, f);
        if (CHECK(o.has_value())) {
            // centre (0.25, 0.3) of a 1080x1920 picture zoomed 2.2
            CHECK_EQ(o->ops.first()["x"].toDouble(), 594.0);
            CHECK_EQ(o->ops.first()["y"].toDouble(), -845.0);
        }
        // Big figures and unknown ones are no series; two sizes taking turns, both small, are one
        CHECK(!ExportCheck::framingSame({shot(1, big), shot(2, big), shot(3, big), shot(4, big)}, f));
        // A shot nothing is known about (the figure holds still) neither counts nor ends the series; a big one ends it
        CHECK(!ExportCheck::framingSame({shot(1, small), shot(2, small), shot(3, {}), shot(4, small)}, f));
        const auto gap = ExportCheck::framingSame({shot(1, small), shot(2, small), shot(3, {}), shot(4, small), shot(5, small)}, f);
        CHECK(gap && gap->message.contains("5 (") && !gap->message.contains("3 ("));
        CHECK(!ExportCheck::framingSame({shot(1, small), shot(2, small), shot(3, big), shot(4, small), shot(5, small)}, f));
        const QRectF tiny(0.4, 0.4, 0.2, 0.15);
        CHECK(ExportCheck::framingSame({shot(1, small), shot(2, tiny), shot(3, small), shot(4, tiny)}, f).has_value());
        const QRectF mouth(0.45, 0.5, 0.12, 0.03); // all that moves in a still talking picture
        CHECK(!ExportCheck::framingSame({shot(1, mouth), shot(2, mouth), shot(3, mouth), shot(4, mouth)}, f));
        // A clip zoomed in by hand counts with what it shows; a cropped one is not the one to zoom
        QVector<ExportCheck::HintShot> zoomed = s;
        zoomed[1].clip.transform.zoomX = zoomed[1].clip.transform.zoomY = 2.2;
        CHECK(!ExportCheck::framingSame(zoomed, f));
        QVector<ExportCheck::HintShot> cropped = s;
        for (int i = 0; i < 3; ++i) cropped[i].clip.transform.cropLeft = 10;
        const auto ch = ExportCheck::framingSame(cropped, f);
        CHECK(ch && ch->ops.size() == 1 && ch->ops.first()["clips"].toArray().first().toInt() == 4);
    }
    // action_silent
    {
        const ExportCheck::HintMoment hit{48, 0.2, 0.03, false, false};
        const auto h = ExportCheck::actionSilent({hit}, {}, 0, f);
        if (CHECK(h.has_value())) {
            CHECK_EQ(h->ops.size(), 1);
            CHECK_EQ(h->ops.first()["op"].toString(), QString("sfx"));
            CHECK_EQ(h->ops.first()["at"].toArray().first().toString(), QString("2.00s"));
        }
        CHECK(!ExportCheck::actionSilent({hit}, {51}, 0, f));   // a sound 125 ms later
        CHECK(ExportCheck::actionSilent({hit}, {53}, 0, f).has_value());
        CHECK(!ExportCheck::actionSilent({hit}, {}, 0.5, f));   // heard recordings
        CHECK(!ExportCheck::actionSilent({{48, 0.2, 0.03, false, true}}, {}, 0, f)); // heard right there
        CHECK(!ExportCheck::actionSilent({{48, 0.012, 0.001, false, false}}, {}, 0, f)); // calm
        CHECK(!ExportCheck::actionSilent({{48, 0.2, 0.15, false, false}}, {}, 0, f));   // moving all along
        CHECK(ExportCheck::actionSilent({{48, 0.0, 0.0, true, false}}, {}, 0, f).has_value()); // known action
        QVector<ExportCheck::HintMoment> many;
        for (int i = 1; i <= 6; ++i) many << ExportCheck::HintMoment{i * 100, 0.05 + 0.01 * i, 0.01, false, false};
        const auto m = ExportCheck::actionSilent(many, {}, 0, f);
        if (CHECK(m.has_value())) {
            const QJsonArray at = m->ops.first()["at"].toArray();
            CHECK_EQ(at.size(), 1); // one template, at the strongest moment
            CHECK_EQ(at.first().toString(), QString("25.00s"));
            // the three strongest moments are named, in time order
            CHECK(m->message.contains("16.67s, 20.83s, 25.00s"));
        }
        // A known action goes first
        const auto k = ExportCheck::actionSilent({{100, 0.3, 0.01, false, false}, {200, 0.0, 0.0, true, false}}, {}, 0, f);
        if (CHECK(k.has_value())) CHECK_EQ(k->ops.first()["at"].toArray().first().toString(), QString("8.33s"));
        // Most of the frame moving is the camera, unless someone said what happens there
        ExportCheck::HintMoment pan{48, 0.3, 0.01, false, false};
        pan.area = 0.9;
        CHECK(!ExportCheck::actionSilent({pan}, {}, 0, f));
        pan.known = true;
        CHECK(ExportCheck::actionSilent({pan}, {}, 0, f).has_value());
    }
    // text_much
    {
        Timeline tl;
        tl.video.resize(2);
        for (int i = 0; i < 4; ++i) tl.video[0].clips << clip(i + 1, i * 100, 100, "/a.mp4");
        Clip t = clip(10, 0, 100);
        t.title.text = "ONE";
        tl.video[1].clips << t;
        CHECK(!ExportCheck::textMuch(tl, 0, 400, f)); // 25 % of the time, one shot of four
        t.id = 11;
        t.start = 200;
        t.title.text = "TWO\nLINES";
        tl.video[1].clips << t;
        const auto h = ExportCheck::textMuch(tl, 0, 400, f);
        if (CHECK(h.has_value())) { // 50 % of the time
            CHECK(h->ops.isEmpty());
            CHECK(h->message.contains("ONE") && h->message.contains("TWO LINES") && !h->message.contains('\n'));
        }
        // short titles on three of four shots
        tl.video[1].clips.clear();
        for (int i = 0; i < 3; ++i) {
            Clip c = clip(20 + i, i * 100, 30);
            c.title.text = QString("Text %1").arg(i);
            tl.video[1].clips << c;
        }
        CHECK(ExportCheck::textMuch(tl, 0, 400, f).has_value());
        tl.video[1].hidden = true;
        CHECK(!ExportCheck::textMuch(tl, 0, 400, f));
        tl.video[1].hidden = false;
        // "+1" and the like are no text to read
        for (Clip& c : tl.video[1].clips) c.title.text = "+1", c.out = 99;
        CHECK(!ExportCheck::textMuch(tl, 0, 400, f));
        // Chapter titles on an empty picture are not counted
        tl.video[0].clips = {clip(1, 100, 100, "/a.mp4"), clip(2, 300, 100, "/a.mp4")};
        tl.video[1].clips.clear();
        for (int start : {0, 200}) {
            Clip c = clip(30 + start, start, 100);
            c.title.text = "Chapter";
            tl.video[1].clips << c;
        }
        CHECK(!ExportCheck::textMuch(tl, 0, 400, f));
    }
}

QVector<int> clipsOf(const QVector<ExportCheck::Issue>& issues)
{
    QVector<int> out;
    for (const ExportCheck::Issue& i : issues) out << i.clip;
    return out;
}

Clip title(int id, int start, int length, const QString& text, double x, double y)
{
    Clip c = clip(id, start, length);
    c.title.text = text;
    c.title.posX = x;
    c.title.posY = y;
    return c;
}

QStringList checksOf(const QJsonObject& result)
{
    QStringList out;
    for (const QJsonValue& v : result["issues"].toArray()) out << v["check"].toString();
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("check");
    const ProjectFormat f; // 1920x1080, 25 fps

    // --- ExportCheck::silentStretches: threshold, minFrames, offset, empty input
    impactHints();
    {
        using Stretches = QVector<QPair<int, int>>;
        CHECK(ExportCheck::silentStretches({}, 0, -60, 1).isEmpty());
        CHECK(ExportCheck::silentStretches({}, 50, -60, 3).isEmpty());

        const std::vector<float> mid{1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        CHECK_EQ(ExportCheck::silentStretches(mid, 0, -60, 3), (Stretches{{1, 4}}));
        CHECK_EQ(ExportCheck::silentStretches(mid, 100, -60, 3), (Stretches{{101, 104}}));
        CHECK(ExportCheck::silentStretches(mid, 0, -60, 4).isEmpty());

        // Exact threshold value counts as audible (>= limit), just below counts as silent (< limit)
        const float lim = lin(-60);
        CHECK(ExportCheck::silentStretches({lim, lim, lim}, 0, -60, 1).isEmpty());
        CHECK_EQ(ExportCheck::silentStretches({lim * 0.99f, lim * 0.99f, lim * 0.99f}, 20, -60, 3), (Stretches{{20, 23}}));
        CHECK(ExportCheck::silentStretches({0.0f, lim, 0.0f}, 0, -60, 2).isEmpty());
        CHECK_EQ(ExportCheck::silentStretches({0.0f, lim, 0.0f}, 10, -60, 1), (Stretches{{10, 11}, {12, 13}}));

        // Multiple stretches (leading, short interior skipped, trailing) with non-zero offset
        const std::vector<float> multi{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK_EQ(ExportCheck::silentStretches(multi, 50, -60, 3), (Stretches{{50, 53}, {57, 61}}));
    }

    // --- ExportCheck::overlayBlockAt: matches overlayBlock at t=0, follows animated title/transform keyframes
    {
        Clip c = title(1, 0, 50, "HELLO", 0, 0);
        Keys::setKey(c, AnimParam::TitlePosX, 0, -100);
        Keys::setKey(c, AnimParam::TitlePosX, 20, 100);
        Keys::setKey(c, AnimParam::TitlePosY, 0, 0);
        Keys::setKey(c, AnimParam::TitlePosY, 20, 120);
        Keys::setKey(c, AnimParam::TitleSize, 0, 30);
        Keys::setKey(c, AnimParam::TitleSize, 20, 90);
        const QRectF r0 = ExportCheck::overlayBlockAt(c, 0, 1920, 1080);
        const QRectF r10 = ExportCheck::overlayBlockAt(c, 10, 1920, 1080);
        const QRectF r20 = ExportCheck::overlayBlockAt(c, 20, 1920, 1080);
        CHECK_EQ(r0, ExportCheck::overlayBlock(c, 1920, 1080));
        CHECK(std::abs(r0.center().x() - 860.0) < 1e-6);
        CHECK(std::abs(r10.center().x() - 960.0) < 1e-6);
        CHECK(std::abs(r20.center().x() - 1060.0) < 1e-6);
        CHECK(std::abs(r0.center().y() - 540.0) < 1e-6);
        CHECK(std::abs(r20.center().y() - 420.0) < 1e-6); // y down: +120 title Y moves up 120 px
        CHECK(r20.width() > r0.width() && r20.height() > r0.height());

        // Animated clip transform (ZoomX + PosX) applied on top of the title block
        Clip tr = title(2, 0, 50, "MOVE", 0, 0);
        tr.transform.transformOn = true;
        Keys::setKey(tr, AnimParam::ZoomX, 0, 1.0);
        Keys::setKey(tr, AnimParam::ZoomX, 10, 2.0);
        Keys::setKey(tr, AnimParam::PosX, 0, 0.0);
        Keys::setKey(tr, AnimParam::PosX, 10, 50.0);
        const QRectF t0 = ExportCheck::overlayBlockAt(tr, 0, 1920, 1080);
        const QRectF t10 = ExportCheck::overlayBlockAt(tr, 10, 1920, 1080);
        CHECK(std::abs(t10.width() - 2.0 * t0.width()) < 1e-6);
        CHECK(std::abs(t10.center().x() - (t0.center().x() + 50.0)) < 1e-6);
    }

    // --- Vertical but no 9:16 (2160x3600 from a 9B model asked for a 4K TikTok): a warning with the 9:16 size;
    // 9:16 itself, a few pixels off, 4:5 and landscape are fine
    {
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << clip(1, 0, 100);
        ProjectFormat odd;
        odd.width = 2160;
        odd.height = 3600;
        CHECK_EQ(ExportCheck::verticalNot916(odd), QSize(2160, 3840));
        if (const auto* a = find(ExportCheck::timeline(tl, 0, 100, odd), "aspect"); CHECK(a)) {
            CHECK(a->severity == ExportCheck::Severity::Warning);
            CHECK(a->message.contains("2160×3840"));
        }
        ProjectFormat phone; // 20:9 phone screen
        phone.width = 1080;
        phone.height = 2400;
        CHECK_EQ(ExportCheck::verticalNot916(phone), QSize(1080, 1920));
        for (const QSize ok : {QSize(1080, 1920), QSize(2160, 3840), QSize(1080, 1918), QSize(1080, 1350), QSize(1920, 1080)}) {
            ProjectFormat g;
            g.width = ok.width();
            g.height = ok.height();
            CHECK(!ExportCheck::verticalNot916(g).isValid());
            CHECK(!find(ExportCheck::timeline(tl, 0, 100, g), "aspect"));
        }
    }

    // --- Bars (frame shape mismatch): video/image on lowest visible picture layer leaving > 2% black
    {
        ProjectFormat v;
        v.width = 1080;
        v.height = 1920;
        v.rate = {25, 1};
        const auto aspectOf = [](const Clip& c) -> double {
            if (c.mediaPath.endsWith("wide.mp4") || c.mediaPath.endsWith("wide.png")) return 16.0 / 9.0;
            if (c.mediaPath.endsWith("other.mp4")) return 4.0 / 3.0;
            if (c.mediaPath.endsWith("almost.mp4")) return 1080.0 / 1900.0; // ~1.04% diff < 2%
            if (QFileInfo(c.mediaPath).fileName().startsWith("vert")) return 9.0 / 16.0;
            return 0.0;
        };

        // Single 16:9 clip in 9:16 frame -> warning with file, shapes, seconds
        {
            Timeline tl;
            tl.video.resize(1);
            tl.video[0].clips << clip(1, 25, 100, "/x/wide.mp4"); // 1.0..5.0 s
            const auto issues = ExportCheck::bars(tl, 0, 150, v, aspectOf);
            if (CHECK_EQ(checks(issues), QStringList({"bars"}))) {
                CHECK(issues[0].severity == ExportCheck::Severity::Warning);
                CHECK_EQ(issues[0].clip, 1);
                CHECK(issues[0].clips.isEmpty());
                CHECK_EQ(issues[0].from, 25);
                CHECK_EQ(issues[0].to, 125);
                CHECK(issues[0].message.contains("wide.mp4"));
                CHECK(issues[0].message.contains("16:9"));
                CHECK(issues[0].message.contains("9:16"));
                CHECK(issues[0].message.contains("1080×1920"));
                CHECK(issues[0].message.contains("1") && issues[0].message.contains("5"));
            }
        }

        // Ignore < 2% difference, matching shape, fit:'blur', zoom that fills
        {
            Timeline tl;
            tl.video.resize(1);
            Clip fitBlur = clip(1, 0, 50, "/x/wide.mp4");
            fitBlur.transform.fill = FitFill::Blur;
            Clip zoomed = clip(2, 50, 50, "/x/wide.mp4");
            zoomed.transform.zoomX = zoomed.transform.zoomY = 1920.0 / (1080.0 * 9.0 / 16.0); // 3.1605x
            Clip almost = clip(3, 100, 50, "/x/almost.mp4");
            Clip match = clip(4, 150, 50, "/x/vert.mp4");
            tl.video[0].clips << fitBlur << zoomed << almost << match;
            CHECK(ExportCheck::bars(tl, 0, 200, v, aspectOf).isEmpty());

            // Partially zoomed (1.5x) or fit:'blur' with transformOn == false still leaves bars
            tl.video[0].clips[0].transform.transformOn = false;
            tl.video[0].clips[1].transform.zoomX = tl.video[0].clips[1].transform.zoomY = 1.5;
            const auto partial = ExportCheck::bars(tl, 0, 200, v, aspectOf);
            if (CHECK_EQ(checks(partial), QStringList({"bars"}))) {
                // Neighbouring clips of same file merge into one run
                CHECK_EQ(partial[0].clip, 1);
                CHECK_EQ(partial[0].clips, QVector<int>({1, 2}));
                CHECK_EQ(partial[0].from, 0);
                CHECK_EQ(partial[0].to, 100);
            }
        }

        // One finding per run of neighbouring clips of same file; another file between splits runs
        {
            Timeline tl;
            tl.video.resize(1);
            tl.video[0].clips << clip(1, 0, 50, "/x/wide.mp4")
                              << clip(2, 50, 50, "/x/wide.mp4")
                              << clip(3, 100, 50, "/x/other.mp4")
                              << clip(4, 150, 50, "/x/wide.mp4");
            const auto issues = ExportCheck::bars(tl, 0, 200, v, aspectOf);
            if (CHECK_EQ(checks(issues), QStringList({"bars", "bars", "bars"}))) {
                CHECK_EQ(issues[0].clip, 1);
                CHECK_EQ(issues[0].clips, QVector<int>({1, 2}));
                CHECK_EQ(issues[0].from, 0);
                CHECK_EQ(issues[0].to, 100);
                CHECK_EQ(issues[1].clip, 3);
                CHECK(issues[1].clips.isEmpty());
                CHECK_EQ(issues[2].clip, 4);
                CHECK(issues[2].clips.isEmpty());
            }
        }

        // Not for titles, compound clips, adjustment clips, or overlays on V2 above a filled V1 picture;
        // still images on V1 and clips on V2 when V1 is empty/hidden ARE flagged
        {
            Timeline tl;
            tl.video.resize(2);
            Clip titleClip = title(1, 0, 50, "HI", 0, 0);
            Clip comp = clip(2, 50, 50);
            comp.kind = ClipKind::Compound;
            comp.sequenceId = 7;
            Clip adj = clip(3, 100, 50);
            adj.kind = ClipKind::Adjustment;
            Clip filled = clip(4, 150, 50, "/x/vert.mp4");
            Clip still = clip(5, 200, 50, "/x/wide.png");
            tl.video[0].clips << titleClip << comp << adj << filled << still;
            // Overlay on V2 over filled V1 -> ignored; V2 over empty V1 (250..300) -> flagged
            tl.video[1].clips << clip(6, 150, 50, "/x/wide.mp4") << clip(7, 250, 50, "/x/wide.mp4");
            const auto issues = ExportCheck::bars(tl, 0, 300, v, aspectOf);
            if (CHECK_EQ(checks(issues), QStringList({"bars", "bars"}))) {
                CHECK_EQ(issues[0].clip, 5);
                CHECK_EQ(issues[1].clip, 7);
            }
        }

        // Hidden by an opaque full-frame clip above it (K5 Part 5):
        // completely hidden -> no warning; partly hidden -> warned ONLY for the visible part(s);
        // semi-transparent / non-full-frame / keyed / faded / hidden upper clip -> still warned.
        {
            // 1. Completely hidden by opaque 9:16 clip on V2 -> no bars warning
            Timeline tl;
            tl.video.resize(2);
            tl.video[0].clips << clip(1, 0, 100, "/x/wide.mp4");
            tl.video[1].clips << clip(2, 0, 100, "/x/vert.mp4");
            CHECK(ExportCheck::bars(tl, 0, 100, v, aspectOf).isEmpty());

            // 2. Completely hidden by opaque fit:'blur' or zoomed 16:9 clip or solid full-frame rect on V2 -> no warning
            tl.video[1].clips[0] = clip(2, 0, 100, "/x/wide.mp4");
            tl.video[1].clips[0].transform.fill = FitFill::Blur;
            CHECK(ExportCheck::bars(tl, 0, 100, v, aspectOf).isEmpty());

            tl.video[1].clips[0].transform.fill = FitFill::None;
            tl.video[1].clips[0].transform.zoomX = tl.video[1].clips[0].transform.zoomY = 1920.0 / (1080.0 * 9.0 / 16.0);
            CHECK(ExportCheck::bars(tl, 0, 100, v, aspectOf).isEmpty());

            Clip solid = clip(3, 0, 100);
            solid.title.kind = TitleKind::Shape;
            solid.title.shape.kind = ShapeKind::Rect;
            solid.title.shape.fill = ShapeFill::Color;
            solid.title.shape.width = 1080;
            solid.title.shape.height = 1920;
            solid.title.color = Qt::black;
            tl.video[1].clips = {solid};
            CHECK(ExportCheck::bars(tl, 0, 100, v, aspectOf).isEmpty());

            // 3. Partly hidden in the middle [25, 75) -> warned ONLY for [0, 25) and [75, 100)
            tl.video[1].clips = {clip(2, 25, 50, "/x/vert.mp4")};
            const auto midHidden = ExportCheck::bars(tl, 0, 100, v, aspectOf);
            if (CHECK_EQ(checks(midHidden), QStringList({"bars", "bars"}))) {
                CHECK_EQ(midHidden[0].clip, 1);
                CHECK_EQ(midHidden[0].from, 0);
                CHECK_EQ(midHidden[0].to, 25);
                CHECK_EQ(midHidden[1].clip, 1);
                CHECK_EQ(midHidden[1].from, 75);
                CHECK_EQ(midHidden[1].to, 100);
            }

            // 4. Partly hidden at start [0, 60) -> warned ONLY for [60, 100)
            tl.video[1].clips = {clip(2, 0, 60, "/x/vert.mp4")};
            const auto startHidden = ExportCheck::bars(tl, 0, 100, v, aspectOf);
            if (CHECK_EQ(checks(startHidden), QStringList({"bars"}))) {
                CHECK_EQ(startHidden[0].clip, 1);
                CHECK_EQ(startHidden[0].from, 60);
                CHECK_EQ(startHidden[0].to, 100);
            }

            // 5. Full-frame clip on V2 with fadeIn=15, fadeOut=10 -> visible during fades [0, 15) and [90, 100)
            Clip faded = clip(2, 0, 100, "/x/vert.mp4");
            faded.fadeIn = 15;
            faded.fadeOut = 10;
            tl.video[1].clips = {faded};
            const auto fadedRes = ExportCheck::bars(tl, 0, 100, v, aspectOf);
            if (CHECK_EQ(checks(fadedRes), QStringList({"bars", "bars"}))) {
                CHECK_EQ(fadedRes[0].from, 0);
                CHECK_EQ(fadedRes[0].to, 15);
                CHECK_EQ(fadedRes[1].from, 90);
                CHECK_EQ(fadedRes[1].to, 100);
            }

            // 6. NOT hidden: semi-transparent, non-full-frame, PiP, keyed, rotated, text title, hidden track
            const auto stillFull = [&](const Clip& upper, bool hideTrack = false) {
                Timeline t;
                t.video.resize(2);
                t.video[0].clips << clip(1, 0, 100, "/x/wide.mp4");
                t.video[1].hidden = hideTrack;
                t.video[1].clips << upper;
                const auto res = ExportCheck::bars(t, 0, 100, v, aspectOf);
                return res.size() == 1 && res[0].check == "bars" && res[0].clip == 1
                       && res[0].from == 0 && res[0].to == 100;
            };
            Clip semi = clip(2, 0, 100, "/x/vert.mp4");
            semi.transform.opacity = 50;
            CHECK(stillFull(semi));

            Clip pip = clip(2, 0, 100, "/x/vert.mp4");
            pip.transform.zoomX = pip.transform.zoomY = 0.5;
            CHECK(stillFull(pip));

            Clip rotated = clip(2, 0, 100, "/x/vert.mp4");
            rotated.transform.rotation = 15;
            CHECK(stillFull(rotated));

            Clip keyed = clip(2, 0, 100, "/x/vert.mp4");
            keyed.effects << EffectInstance{"chromakey", {}, true};
            CHECK(stillFull(keyed));

            Clip shaped = clip(2, 0, 100, "/x/vert.mp4");
            shaped.effects << EffectInstance{"clip_shape", {}, true};
            CHECK(stillFull(shaped));

            Clip semiSolid = solid;
            semiSolid.title.color = QColor(0, 0, 0, 128);
            CHECK(stillFull(semiSolid));

            CHECK(stillFull(title(2, 0, 100, "HELLO", 0, 0)));
            CHECK(stillFull(clip(2, 0, 100, "/x/vert.mp4"), true)); // hidden track
            Clip disabled = clip(2, 0, 100, "/x/vert.mp4");
            disabled.enabled = false;
            CHECK(stillFull(disabled));
            // Pictures with see-through pixels (overlays) and video formats that can carry alpha hide nothing
            QTemporaryDir pics;
            QImage overlay(108, 192, QImage::Format_ARGB32);
            overlay.fill(Qt::transparent);
            const QString see = pics.filePath("vert_overlay.png"), solidPng = pics.filePath("vert_solid.png");
            CHECK(overlay.save(see));
            overlay.fill(QColor(10, 20, 30, 255));
            CHECK(overlay.save(solidPng));
            CHECK(stillFull(clip(2, 0, 100, see)));
            CHECK(!stillFull(clip(2, 0, 100, solidPng)));
            CHECK(stillFull(clip(2, 0, 100, "/x/vert.mov")));
            CHECK(stillFull(clip(2, 0, 100, "/x/vert.webm")));
            // A non-full-frame 16:9 clip on V2 does NOT hide V1's bars above/below it
            CHECK(stillFull(clip(2, 0, 100, "/x/wide.mp4")));

            // 7. Split screen across V1..V4: opaque pictures together covering the frame -> no bars warning
            {
                const double halfZoom = 960.0 / (1080.0 * 9.0 / 16.0); // height 607.5 -> 960 px
                auto halfClip = [&](int id, double posY, const QString& media = "/x/wide.mp4") {
                    Clip c = clip(id, 0, 100, media);
                    c.transform.zoomX = c.transform.zoomY = halfZoom;
                    c.transform.posY = posY;
                    return c;
                };
                // 2-way split (top [0, 960] + bottom [960, 1920]) -> covered
                Timeline split2;
                split2.video.resize(2);
                split2.video[0].clips << halfClip(1, 480);
                split2.video[1].clips << halfClip(2, -480);
                CHECK(ExportCheck::bars(split2, 0, 100, v, aspectOf).isEmpty());

                // 4-way quad split on V1..V4 (each cropped to half width and moved to its quadrant) -> covered
                auto quadClip = [&](int id, double posX, double posY, bool cropLeftSide) {
                    Clip c = clip(id, 0, 100, "/x/wide.mp4");
                    c.transform.zoomX = c.transform.zoomY = halfZoom;
                    // fitted width is 1080; at halfZoom, 540 px on screen = 540 / halfZoom = 341.71875 fitted px
                    const double cut = 1080.0 - 540.0 / halfZoom;
                    if (cropLeftSide) c.transform.cropLeft = cut;
                    else c.transform.cropRight = cut;
                    // centre of uncropped part shifts by +-cut/2 * halfZoom; place it at posX
                    c.transform.posX = posX + (cropLeftSide ? -cut / 2.0 : cut / 2.0) * halfZoom;
                    c.transform.posY = posY;
                    return c;
                };
                Timeline split4;
                split4.video.resize(4);
                split4.video[0].clips << quadClip(1, -270, 480, false);
                split4.video[1].clips << quadClip(2, 270, 480, true);
                split4.video[2].clips << quadClip(3, -270, -480, false);
                split4.video[3].clips << quadClip(4, 270, -480, true);
                CHECK(ExportCheck::bars(split4, 0, 100, v, aspectOf).isEmpty());

                // Real gap in 2-way split (120 px black band in the middle) -> still warns
                Timeline gap2 = split2;
                gap2.video[0].clips[0].transform.posY = 540;  // covers [0, 900]
                gap2.video[1].clips[0].transform.posY = -540; // covers [1020, 1920]
                CHECK_EQ(checks(ExportCheck::bars(gap2, 0, 100, v, aspectOf)), QStringList({"bars"}));

                // Missing quadrant in 4-way split (25% uncovered) -> still warns
                Timeline gap4 = split4;
                gap4.video[3].clips.clear();
                CHECK_EQ(checks(ExportCheck::bars(gap4, 0, 100, v, aspectOf)), QStringList({"bars"}));

                // Rotated, tilted, faded, masked, see-through or hidden clips do not count as covering
                auto checkNotCovered = [&](const Clip& v2Clip, bool hideTrack = false) {
                    Timeline t = split2;
                    t.video[1].hidden = hideTrack;
                    t.video[1].clips = {v2Clip};
                    const auto res = ExportCheck::bars(t, 0, 100, v, aspectOf);
                    return res.size() == 1 && res[0].check == "bars" && res[0].from == 0 && res[0].to == 100;
                };
                Clip rot = halfClip(2, -480);
                rot.transform.rotation = 10;
                CHECK(checkNotCovered(rot));

                Clip tilt = halfClip(2, -480);
                tilt.transform.tiltX = 10;
                CHECK(checkNotCovered(tilt));

                Clip op50 = halfClip(2, -480);
                op50.transform.opacity = 50;
                CHECK(checkNotCovered(op50));

                Clip mask = halfClip(2, -480);
                mask.effects << EffectInstance{"clip_shape", {}, true};
                CHECK(checkNotCovered(mask));

                Clip key = halfClip(2, -480);
                key.effects << EffectInstance{"chromakey", {}, true};
                CHECK(checkNotCovered(key));

                // See-through PNG and .mov do not count; solid opaque PNG does
                QImage wideAlpha(160, 90, QImage::Format_ARGB32);
                wideAlpha.fill(Qt::transparent);
                const QString wideSee = pics.filePath("wide_alpha.png");
                const QString wideSolid = pics.filePath("wide_solid.png");
                CHECK(wideAlpha.save(wideSee));
                wideAlpha.fill(QColor(20, 30, 40, 255));
                CHECK(wideAlpha.save(wideSolid));
                const auto aspectWithWide = [&](const Clip& c) -> double {
                    if (c.mediaPath.endsWith("wide_alpha.png") || c.mediaPath.endsWith("wide_solid.png")
                        || c.mediaPath.endsWith("wide.mov"))
                        return 16.0 / 9.0;
                    return aspectOf(c);
                };
                {
                    Timeline tSee = split2;
                    tSee.video[1].clips = {halfClip(2, -480, wideSee)};
                    CHECK_EQ(checks(ExportCheck::bars(tSee, 0, 100, v, aspectWithWide)), QStringList({"bars"}));

                    Timeline tMov = split2;
                    tMov.video[1].clips = {halfClip(2, -480, "/x/wide.mov")};
                    CHECK_EQ(checks(ExportCheck::bars(tMov, 0, 100, v, aspectWithWide)), QStringList({"bars"}));

                    Timeline tSolid = split2;
                    tSolid.video[1].clips = {halfClip(2, -480, wideSolid)};
                    CHECK(ExportCheck::bars(tSolid, 0, 100, v, aspectWithWide).isEmpty());
                }

                // Hidden track does not count
                CHECK(checkNotCovered(halfClip(2, -480), true));

                // V1 rotated does not count either
                {
                    Timeline tRot1 = split2;
                    tRot1.video[0].clips[0].transform.rotation = 10;
                    CHECK_EQ(checks(ExportCheck::bars(tRot1, 0, 100, v, aspectOf)), QStringList({"bars"}));
                }

                // Faded V2 (fadeIn=15, fadeOut=10) -> warns ONLY during fades [0, 15) and [90, 100)
                {
                    Timeline tFade = split2;
                    tFade.video[1].clips[0].fadeIn = 15;
                    tFade.video[1].clips[0].fadeOut = 10;
                    const auto res = ExportCheck::bars(tFade, 0, 100, v, aspectOf);
                    if (CHECK_EQ(checks(res), QStringList({"bars", "bars"}))) {
                        CHECK_EQ(res[0].from, 0);
                        CHECK_EQ(res[0].to, 15);
                        CHECK_EQ(res[1].from, 90);
                        CHECK_EQ(res[1].to, 100);
                    }
                }

                // A plain rectangle as the lower half covers; not where it is cropped or still fades/pops in or out
                {
                    Clip box = solid;
                    box.id = 2;
                    box.start = 0;
                    box.title.shape.height = 960;
                    box.title.posY = -480;
                    Timeline tBox = split2;
                    tBox.video[1].clips = {box};
                    CHECK(ExportCheck::bars(tBox, 0, 100, v, aspectOf).isEmpty());
                    // Zoomed and moved with the transform: the same half from a rectangle in the middle
                    Clip moved = box;
                    moved.title.posY = 0;
                    moved.title.shape.width = 540;
                    moved.title.shape.height = 480;
                    moved.transform.zoomX = moved.transform.zoomY = 2;
                    moved.transform.posY = -480;
                    tBox.video[1].clips = {moved};
                    CHECK(ExportCheck::bars(tBox, 0, 100, v, aspectOf).isEmpty());
                    moved.transform.posY = 480; // over the upper half: the lower one is empty
                    CHECK(checkNotCovered(moved));
                    Clip cut = box;
                    cut.transform.cropLeft = 200;
                    CHECK(checkNotCovered(cut));
                    Clip anim = box;
                    anim.title.enter = TitleAnim::Fade;
                    anim.title.enterLen = 10 / v.rate.fps();
                    anim.title.exit = TitleAnim::Pop;
                    anim.title.exitLen = 20 / v.rate.fps();
                    tBox.video[1].clips = {anim};
                    const auto res = ExportCheck::bars(tBox, 0, 100, v, aspectOf);
                    if (CHECK_EQ(checks(res), QStringList({"bars", "bars"}))) {
                        CHECK(res[0].from == 0 && res[0].to == 10);
                        CHECK(res[1].from == 80 && res[1].to == 100);
                    }
                }

                // Keyframes: seam moves together -> covered; V2 opens a gap at a middle keyframe -> warns
                {
                    Timeline tAnim = split2;
                    // Both zoomed to full height (3.1605x), cropped so seam moves from y=960 (t=0) to y=1200 (t=99)
                    const double fullZoom = 1920.0 / (1080.0 * 9.0 / 16.0);
                    tAnim.video[0].clips[0] = clip(1, 0, 100, "/x/wide.mp4");
                    tAnim.video[0].clips[0].transform.zoomX = tAnim.video[0].clips[0].transform.zoomY = fullZoom;
                    tAnim.video[1].clips[0] = clip(2, 0, 100, "/x/wide.mp4");
                    tAnim.video[1].clips[0].transform.zoomX = tAnim.video[1].clips[0].transform.zoomY = fullZoom;
                    // Fitted height is 607.5. Seam at y=960 -> cropBottom=303.75, cropTop=303.75.
                    // Seam at y=1200 -> cropBottom=(1920-1200)/fullZoom = 227.8125, cropTop=1200/fullZoom = 379.6875.
                    Keys::setKey(tAnim.video[0].clips[0], AnimParam::CropBottom, 0, 303.75);
                    Keys::setKey(tAnim.video[0].clips[0], AnimParam::CropBottom, 99, 227.8125);
                    Keys::setKey(tAnim.video[1].clips[0], AnimParam::CropTop, 0, 303.75);
                    Keys::setKey(tAnim.video[1].clips[0], AnimParam::CropTop, 99, 379.6875);
                    CHECK(ExportCheck::bars(tAnim, 0, 100, v, aspectOf).isEmpty());

                    // Gap opens at t=50 (V2 shifts down by 200 px) -> warns
                    Timeline tGapKey = split2;
                    Keys::setKey(tGapKey.video[1].clips[0], AnimParam::PosY, 0, -480);
                    Keys::setKey(tGapKey.video[1].clips[0], AnimParam::PosY, 50, -680);
                    Keys::setKey(tGapKey.video[1].clips[0], AnimParam::PosY, 99, -480);
                    CHECK(!ExportCheck::bars(tGapKey, 0, 100, v, aspectOf).isEmpty());
                }
            }
        }
    }

    // --- Picture: a forgotten frame between clips, a hidden track and a disabled clip do not count as picture
    {
        Timeline tl;
        tl.video.resize(2);
        tl.video[0].clips << clip(1, 0, 50) << clip(2, 51, 49);
        tl.video[1].hidden = true;
        tl.video[1].clips << clip(3, 50, 1); // would cover the gap, but the track is hidden
        auto issues = ExportCheck::timeline(tl, 0, 100, f);
        CHECK_EQ(checks(issues), QStringList({"black"}));
        if (const auto* gap = find(issues, "black")) {
            CHECK_EQ(gap->from, 50);
            CHECK_EQ(gap->to, 51);
            CHECK(gap->severity == ExportCheck::Severity::Warning);
        }
        // A short black beat between two clips may be meant (a hint); one or two frames and long gaps stay warnings
        for (const auto& [frames, info] : {std::pair{2, false}, {3, true}, {12, true}, {13, false}}) {
            Timeline beat;
            beat.video.resize(1);
            beat.video[0].clips << clip(1, 0, 40) << clip(2, 40 + frames, 60 - frames);
            const auto found = ExportCheck::timeline(beat, 0, 100, f);
            if (const auto* g = find(found, "black"); CHECK(g)) {
                CHECK(g->severity == (info ? ExportCheck::Severity::Info : ExportCheck::Severity::Warning));
                CHECK_EQ(g->message.contains("gewollt"), info);
                // ... says how to close it, and `check` fix leaves it alone
                if (info) CHECK(!g->message.contains("delete_range")); // the app shows this text too
                CHECK_EQ(ExportCheck::planFix(found, beat, 0, 100, {}, -1000).gaps.isEmpty(), info);
            }
        }
        tl.video[1].hidden = false;
        CHECK(ExportCheck::timeline(tl, 0, 100, f).isEmpty());
        tl.video[1].clips[0].enabled = false;
        CHECK_EQ(checks(ExportCheck::timeline(tl, 0, 100, f)), QStringList({"black"}));
        // ... and the gap names the disabled clip (disable on a linked sound took the picture with it, 12-B1)
        if (const auto* off = find(ExportCheck::timeline(tl, 0, 100, f), "black")) {
            CHECK_EQ(off->clip, 3);
            CHECK(off->message.contains("3"));
        }
        {
            Timeline dark;
            dark.video.resize(1);
            dark.video[0].clips << clip(7, 0, 100, "/x/a.mp4");
            dark.video[0].clips[0].enabled = false;
            const auto all = ExportCheck::timeline(dark, 0, 100, f);
            const auto* none = find(all, "black");
            CHECK(none && none->clip == 7 && none->clips == QVector<int>({7}));
        }
        // Black at the end of the range (sound goes on) and nothing outside the checked range
        CHECK_EQ(checks(ExportCheck::timeline(tl, 51, 120, f)), QStringList({"black"}));
        CHECK(ExportCheck::timeline(tl, 0, 50, f).isEmpty());
        // A timeline without any picture
        Timeline sound;
        sound.audio.resize(1);
        sound.audio[0].clips << clip(5, 0, 100, "/x/a.wav");
        CHECK(checks(ExportCheck::timeline(sound, 0, 100, f)).contains("black"));
    }

    // --- Offline media: an error, once per file, only clips in the range
    {
        Timeline tl;
        tl.video.resize(1);
        tl.audio.resize(1);
        tl.video[0].clips << clip(1, 0, 50, "/does/not/exist.mp4") << clip(2, 50, 50, "/does/not/exist.mp4");
        tl.audio[0].clips << clip(3, 0, 50, "/does/not/exist.mp4") << clip(4, 200, 10, "/other/missing.wav");
        const auto issues = ExportCheck::timeline(tl, 0, 100, f);
        CHECK_EQ(checks(issues), QStringList({"offline"}));
        CHECK_EQ(ExportCheck::errors(issues), 1);
    }

    // --- Effects this version does not have (frei0r plugins of old projects): a warning per effect id, the clip and
    // its range; disabled effects and clips outside the range do not count; in compound clips for the whole video
    {
        Timeline tl;
        tl.video.resize(1);
        Clip a = clip(1, 0, 50);
        a.effects << EffectInstance{"frei0r.gibtsnicht", {}, true} << EffectInstance{"color", {}, true};
        Clip b = clip(2, 50, 50);
        b.effects << EffectInstance{"frei0r.gibtsnicht", {}, true} << EffectInstance{"frei0r.aus", {}, false};
        Clip far = clip(3, 300, 10);
        far.effects << EffectInstance{"frei0r.weitweg", {}, true};
        tl.video[0].clips << a << b << far;
        auto issues = ExportCheck::timeline(tl, 0, 100, f);
        CHECK_EQ(checks(issues), QStringList({"missing_effect"}));
        if (const auto* m = find(issues, "missing_effect")) {
            CHECK(m->severity == ExportCheck::Severity::Warning);
            CHECK_EQ(m->clip, 1);
            CHECK_EQ(m->from, 0);
            CHECK_EQ(m->to, 50);
            CHECK(m->message.contains("frei0r.gibtsnicht"));
        }
        CHECK_EQ(ExportCheck::errors(issues), 0);
        Timeline inner;
        inner.video.resize(1);
        inner.video[0].clips << far;
        tl.video[0].clips.removeLast();
        auto nested = std::make_shared<NestedTimelines>();
        nested->insert(9, inner);
        tl.nested = nested;
        issues = ExportCheck::timeline(tl, 0, 100, f);
        CHECK_EQ(int(std::count_if(issues.begin(), issues.end(),
                                   [](const ExportCheck::Issue& i) { return i.check == "missing_effect"; })), 2);
    }

    // --- Subtitles: too short, too fast, past the end; disabled tracks are not exported
    {
        Timeline tl;
        tl.video.resize(1);
        tl.video[0].clips << clip(1, 0, 250);
        tl.subtitles.resize(1);
        tl.subtitles[0].cues << SubtitleCue{10, 0, 10, "Hi"}                                 // 0.4 s
                             << SubtitleCue{11, 25, 50, QString(40, 'x')}                     // 40 chars in 1 s
                             << SubtitleCue{12, 100, 150, "Fine to read"}
                             << SubtitleCue{13, 225, 300, "Cut off"};                          // past frame 250
        const auto issues = ExportCheck::timeline(tl, 0, 250, f);
        CHECK_EQ(checks(issues), QStringList({"subtitle_short", "subtitle_fast", "subtitle_end"}));
        // Word captions: read as spoken, only the end counts
        Timeline words = tl;
        words.subtitles[0].captions.mode = CaptionMode::Karaoke;
        CHECK_EQ(checks(ExportCheck::timeline(words, 0, 250, f)), QStringList({"subtitle_end"}));
        tl.subtitles[0].enabled = false;
        CHECK(ExportCheck::timeline(tl, 0, 250, f).isEmpty());
    }

    // --- Sound
    {
        const std::vector<float> normal(250, lin(-12));
        CHECK(ExportCheck::sound(normal, 0, -14.2, -2.0, f).isEmpty());
        // Off the target: too quiet / too loud, the tolerance holds
        CHECK_EQ(checks(ExportCheck::sound(normal, 0, -20, -6, f)), QStringList({"loudness"}));
        CHECK(ExportCheck::sound(normal, 0, -15.5, -2, f).isEmpty());
        ExportCheck::Options broadcast;
        broadcast.targetLufs = -23;
        CHECK(ExportCheck::sound(normal, 0, -23.4, -9, f, broadcast).isEmpty());
        // True peak: above 0 = error, above -1 = warning; advice for the limiter only when it is off
        auto issues = ExportCheck::sound(normal, 0, -14, 0.8, f);
        CHECK_EQ(checks(issues), QStringList({"clipping"}));
        CHECK_EQ(ExportCheck::errors(issues), 1);
        issues = ExportCheck::sound(normal, 0, -14, -0.5, f);
        CHECK_EQ(checks(issues), QStringList({"true_peak"}));
        const QString advice = issues[0].message;
        issues = ExportCheck::sound(normal, 0, -14, -0.5, f, {}, true);
        CHECK(issues[0].message.size() < advice.size());
        // Judged as shown: -0.96 reads -1.0, which is not above -1.0 (01: the limiter at -1.2, the encoder's overshoot)
        CHECK(ExportCheck::sound(normal, 0, -14, -0.96, f, {}, true).isEmpty());
        CHECK_EQ(checks(ExportCheck::sound(normal, 0, -14, -0.94, f, {}, true)), QStringList({"true_peak"}));
        CHECK_EQ(checks(ExportCheck::sound(normal, 0, -14, 0.04, f, {}, true)), QStringList({"true_peak"}));
        // The fix (Fix button, `check`'s "fix"). Too quiet with peaks near 0 (a colleague's Valorant clip: -17.1 LUFS,
        // -0.1 dBTP): fader up by the difference and the limiter at -1.2 (under the -1 limit); peaks only: the limiter; too loud with the
        // limiter already on: the fader down only; nothing off: no fix
        Timeline mix;
        auto fix = ExportCheck::soundFix(ExportCheck::sound(normal, 0, -17.1, -0.1, f), -17.1, mix);
        CHECK(fix.limiter && fix.ceiling == -1.2 && fix.level);
        CHECK(std::abs(fix.volumeDb - 3.1) < 1e-9 && std::abs(fix.change - 3.1) < 1e-9);
        fix = ExportCheck::soundFix(ExportCheck::sound(normal, 0, -14, -0.5, f), -14, mix);
        CHECK(fix.limiter && !fix.level);
        mix.masterLimiter = true;
        mix.masterVolumeDb = 2;
        fix = ExportCheck::soundFix(ExportCheck::sound(normal, 0, -10, -1.5, f, {}, true), -10, mix);
        CHECK(!fix.limiter && fix.level && std::abs(fix.volumeDb + 2) < 1e-9 && std::abs(fix.change + 4) < 1e-9);
        ExportCheck::apply(fix, mix);
        CHECK(mix.masterVolumeDb == -2 && mix.masterLimiter);
        CHECK(!ExportCheck::soundFix(ExportCheck::sound(normal, 0, -14.2, -2.0, f), -14.2, Timeline{}).any());
        // No sound at all
        CHECK_EQ(checks(ExportCheck::sound(std::vector<float>(250, 0.f), 0, -200, -200, f)), QStringList({"no_sound"}));
        CHECK_EQ(checks(ExportCheck::sound({}, 0, -200, -200, f)), QStringList({"no_sound"}));
        // Silence: 3 s at the end = warning, 3 s at the start = info, 6 s inside = info, 1 s inside = nothing
        std::vector<float> peaks(1000, lin(-12));
        for (int i = 0; i < 75; ++i) peaks[size_t(i)] = 0;               // start
        for (int i = 300; i < 450; ++i) peaks[size_t(i)] = 0;            // 6 s inside
        for (int i = 600; i < 625; ++i) peaks[size_t(i)] = lin(-70);     // 1 s inside
        for (int i = 925; i < 1000; ++i) peaks[size_t(i)] = 0;           // end
        issues = ExportCheck::sound(peaks, 100, -14, -3, f);
        CHECK_EQ(checks(issues), QStringList({"silence_start", "silence", "silence_end"}));
        if (const auto* end = find(issues, "silence_end")) {
            CHECK_EQ(end->from, 1025);
            CHECK_EQ(end->to, 1100);
            CHECK(end->severity == ExportCheck::Severity::Warning);
        }
        CHECK(find(issues, "silence_start")->severity == ExportCheck::Severity::Info);
    }
    // --- Sound that drops out at an edit (videotest 04): digital silence between two loud frames where a clip ends
    // and a gap follows = audio_hole; the same inside a clip (a pause that is digitally silent and not at an edit)
    // and a soft fade to silence are none
    {
        Timeline tl;
        tl.audio.resize(1);
        tl.audio[0].clips << clip(1, 0, 100, "/x/a.wav") << clip(2, 103, 97, "/x/b.wav"); // gap 100..103
        std::vector<float> peaks(200, lin(-20));
        for (int i = 98; i < 103; ++i) peaks[size_t(i)] = 0; // the recording's sound ends 2 frames early, then the gap
        auto holes = ExportCheck::audioHoles(tl, peaks, 0, f);
        if (CHECK_EQ(checks(holes), QStringList({"audio_hole"}))) {
            CHECK_EQ(holes[0].from, 98);
            CHECK_EQ(holes[0].to, 103);
            CHECK_EQ(holes[0].clip, 0); // a gap
            CHECK(holes[0].severity == ExportCheck::Severity::Warning);
        }
        // No gap, only the clip's sound ending early: named by the clip
        tl.audio[0].clips[1].start = 100;
        holes = ExportCheck::audioHoles(tl, peaks, 0, f);
        CHECK(holes.size() == 1 && holes[0].clip == 1);
        // A digitally silent pause inside a clip (a gated microphone) is no hole; one frame is none either
        std::vector<float> inside(200, lin(-20));
        for (int i = 40; i < 50; ++i) inside[size_t(i)] = 0;
        inside[150] = 0;
        CHECK(ExportCheck::audioHoles(tl, inside, 0, f).isEmpty());
        // A fade into the silence (quiet before it) and a long silence (over a second) are no holes
        std::vector<float> faded(200, lin(-20));
        for (int i = 90; i < 98; ++i) faded[size_t(i)] = lin(-60);
        for (int i = 98; i < 103; ++i) faded[size_t(i)] = 0;
        CHECK(ExportCheck::audioHoles(tl, faded, 0, f).isEmpty());
        std::vector<float> longer(200, lin(-20));
        for (int i = 70; i < 103; ++i) longer[size_t(i)] = 0;
        CHECK(ExportCheck::audioHoles(tl, longer, 0, f).isEmpty());

        // Wanted pause between two spoken lines (speak/storyboard TTS or transcribed media) with continuous picture:
        // ignored under 1.2 s, reported as info from 1.2 s on; without picture or with non-speech side stays warning
        {
            Timeline sp;
            sp.video.resize(1);
            sp.audio.resize(1);
            sp.video[0].clips << clip(10, 0, 200, "/x/bg.mp4");
            sp.audio[0].clips << clip(1, 0, 50, "/p/story-tts/speech-line1-abcdef0123456789.wav")
                              << clip(2, 64, 136, "/p/story-tts/speech-line2-abcdef0123456789.wav"); // 0.56 s gap
            std::vector<float> spPeaks(200, lin(-20));
            for (int i = 50; i < 64; ++i) spPeaks[size_t(i)] = 0;
            CHECK(ExportCheck::audioHoles(sp, spPeaks, 0, f).isEmpty()); // < 1.2 s -> no false alarm

            // 1.16 s (29 frames at 25 fps) -> still ignored; 1.20 s (30 frames) -> info
            sp.audio[0].clips[1].start = 79;
            std::vector<float> p29(200, lin(-20));
            for (int i = 50; i < 79; ++i) p29[size_t(i)] = 0;
            CHECK(ExportCheck::audioHoles(sp, p29, 0, f).isEmpty());

            sp.audio[0].clips[1].start = 80; // 1.20 s
            std::vector<float> p30(200, lin(-20));
            for (int i = 50; i < 80; ++i) p30[size_t(i)] = 0;
            auto pauseInfo = ExportCheck::audioHoles(sp, p30, 0, f);
            if (CHECK_EQ(checks(pauseInfo), QStringList({"audio_hole"}))) {
                CHECK(pauseInfo[0].severity == ExportCheck::Severity::Info);
                CHECK_EQ(pauseInfo[0].from, 50);
                CHECK_EQ(pauseInfo[0].to, 80);
                CHECK(pauseInfo[0].message.contains("1") && pauseInfo[0].message.contains("20"));
            }

            // 1.40 s pause -> info
            sp.audio[0].clips[1].start = 85;
            std::vector<float> p35(200, lin(-20));
            for (int i = 50; i < 85; ++i) p35[size_t(i)] = 0;
            pauseInfo = ExportCheck::audioHoles(sp, p35, 0, f);
            if (CHECK_EQ(checks(pauseInfo), QStringList({"audio_hole"}))) {
                CHECK(pauseInfo[0].severity == ExportCheck::Severity::Info);
                CHECK(pauseInfo[0].message.contains("1") && pauseInfo[0].message.contains("40"));
            }

            // Media with transcript (non-TTS): same rule (< 1.2 s silent, >= 1.2 s info)
            Timeline tr;
            tr.video.resize(1);
            tr.audio.resize(1);
            tr.video[0].clips << clip(10, 0, 200, "/x/bg.mp4");
            tr.audio[0].clips << clip(1, 0, 50, "/x/talk1.wav") << clip(2, 64, 136, "/x/talk2.wav");
            MediaInfo m1{"/x/talk1.wav", "talk1.wav", 200, false, true, false};
            m1.transcripts << MediaTranscript{0, "en", {{0, 500, "Hello"}}};
            MediaInfo m2{"/x/talk2.wav", "talk2.wav", 200, false, true, false};
            m2.transcripts << MediaTranscript{0, "en", {{0, 500, "world"}}};
            const QVector<MediaInfo> media{m1, m2};
            CHECK(ExportCheck::audioHoles(tr, spPeaks, 0, f, media).isEmpty());
            // SFX hit on an SFX track landing right at the end of a speech pause must not cause a false audio_hole warning
            Timeline trSfx = tr;
            Track sfxTr;
            sfxTr.kind = TrackKind::Audio;
            sfxTr.name = "SFX";
            sfxTr.clips << clip(9, 64, 15, "/x/hit.wav");
            trSfx.audio << sfxTr;
            CHECK(ExportCheck::audioHoles(trSfx, spPeaks, 0, f, media).isEmpty());
            tr.audio[0].clips[1].start = 85;
            pauseInfo = ExportCheck::audioHoles(tr, p35, 0, f, media);
            CHECK(pauseInfo.size() == 1 && pauseInfo[0].severity == ExportCheck::Severity::Info);

            // Without continuous picture through the gap -> stays warning!
            Timeline noPic = sp;
            noPic.audio[0].clips[1].start = 64;
            noPic.video[0].clips[0].out = 55; // picture ends inside the gap
            auto warn = ExportCheck::audioHoles(noPic, spPeaks, 0, f);
            CHECK(warn.size() == 1 && warn[0].severity == ExportCheck::Severity::Warning);

            // One side non-speech -> stays warning!
            Timeline mixed = sp;
            mixed.audio[0].clips[1].start = 64;
            mixed.audio[0].clips[1].mediaPath = "/x/sfx.wav";
            warn = ExportCheck::audioHoles(mixed, spPeaks, 0, f);
            CHECK(warn.size() == 1 && warn[0].severity == ExportCheck::Severity::Warning);
        }

        // Deliberate music stop (Addition 22.12.): silent stretch starting at the end of a music clip (or ending at
        // the start of one after speech/music) up to 4 s while picture goes on -> no warning (at most plain info);
        // real holes (clip sound missing, or picture not continuous) still warn!
        {
            const auto hasWarning = [](const QVector<ExportCheck::Issue>& list) {
                return std::any_of(list.begin(), list.end(),
                                   [](const ExportCheck::Issue& i) { return i.severity == ExportCheck::Severity::Warning; });
            };

            // 1. Music clip ends at 100, 0.8 s stop [100, 120), music clip 2 starts at 120, picture continuous -> no warning
            Timeline ms;
            ms.video.resize(1);
            ms.audio.resize(1);
            ms.audio[0].name = "Musik";
            ms.video[0].clips << clip(10, 0, 220, "/x/bg.mp4");
            ms.audio[0].clips << clip(1, 0, 100, "/x/song1.wav") << clip(2, 120, 220, "/x/song2.wav");
            std::vector<float> pShort(220, lin(-20));
            for (int i = 100; i < 120; ++i) pShort[size_t(i)] = 0;
            CHECK(!hasWarning(ExportCheck::audioHoles(ms, pShort, 0, f)));

            // 2. Music clip ends at 100, 2.4 s stop [100, 160) (<= 4 s), resumes at 160 -> no warning (at most info)
            ms.audio[0].clips[1].start = 160;
            std::vector<float> pMed(220, lin(-20));
            for (int i = 100; i < 160; ++i) pMed[size_t(i)] = 0;
            const auto medRes = ExportCheck::audioHoles(ms, pMed, 0, f);
            CHECK(!hasWarning(medRes));

            // 3. Generated music-bed file on an unnamed track -> same deliberate stop rule (no warning)
            Timeline bedTl = ms;
            bedTl.audio[0].name.clear();
            bedTl.audio[0].clips[0].mediaPath = "/p/story-music/music-bed-lofi-84bpm-eb-major-s1-144000smp-v3.wav";
            bedTl.audio[0].clips[1].start = 120;
            bedTl.audio[0].clips[1].mediaPath = "/p/story-music/music-bed-hype-128bpm-e-minor-s1-144000smp-v3.wav";
            CHECK(!hasWarning(ExportCheck::audioHoles(bedTl, pShort, 0, f)));

            // 4. Storyboard pattern: speech (A1) + music (A2) stop before turn, then speech + music resume -> no warning
            Timeline sb;
            sb.video.resize(1);
            sb.audio.resize(2);
            sb.audio[1].name = "Musik";
            sb.video[0].clips << clip(10, 0, 220, "/x/bg.mp4");
            sb.audio[0].clips << clip(1, 0, 95, "/p/story-tts/speech-a-1234.wav")
                              << clip(2, 115, 220, "/p/story-tts/speech-b-5678.wav");
            sb.audio[1].clips << clip(3, 0, 100, "/p/story-music/music-bed-lofi.wav")
                              << clip(4, 115, 220, "/p/story-music/music-bed-hype.wav");
            std::vector<float> pSb(220, lin(-20));
            for (int i = 100; i < 115; ++i) pSb[size_t(i)] = 0;
            CHECK(!hasWarning(ExportCheck::audioHoles(sb, pSb, 0, f)));

            // 5. Speech only on A1, then music starts alongside speech at 115 -> no warning
            Timeline sbStart = sb;
            sbStart.audio[1].clips = {clip(4, 115, 220, "/p/story-music/music-bed-hype.wav")};
            std::vector<float> pStart(220, lin(-20));
            for (int i = 95; i < 115; ++i) pStart[size_t(i)] = 0;
            CHECK(!hasWarning(ExportCheck::audioHoles(sbStart, pStart, 0, f)));

            // 6. Music clip ends 3.0 s before video end (<= 4 s) while picture goes on -> silence_end downgraded to Info
            Timeline endStop;
            endStop.video.resize(1);
            endStop.audio.resize(1);
            endStop.audio[0].name = "Musik";
            endStop.video[0].clips << clip(10, 0, 175, "/x/bg.mp4");
            endStop.audio[0].clips << clip(1, 0, 100, "/x/song.wav");
            std::vector<float> pEnd(175, lin(-20));
            for (int i = 100; i < 175; ++i) pEnd[size_t(i)] = 0; // 3.0 s silence at end
            auto endIssues = ExportCheck::sound(pEnd, 0, -14, -2, f);
            CHECK(hasWarning(endIssues)); // raw sound() emits silence_end warning
            ExportCheck::downgradeMusicStops(endIssues, endStop, f);
            CHECK(!hasWarning(endIssues)); // downgraded to Info for <= 4 s deliberate music stop

            // 7. Over 4 s silence after music at end (4.4 s) -> stays Warning!
            endStop.video[0].clips[0].out = 209;
            std::vector<float> pEndLong(210, lin(-20));
            for (int i = 100; i < 210; ++i) pEndLong[size_t(i)] = 0; // 4.4 s > 4.0 s
            auto endLongIssues = ExportCheck::sound(pEndLong, 0, -14, -2, f);
            ExportCheck::downgradeMusicStops(endLongIssues, endStop, f);
            CHECK(hasWarning(endLongIssues));

            // 8. Real holes STILL report Warning:
            // 8a. Music ends at 100, but picture ALSO has a black gap -> Warning!
            Timeline noPic = ms;
            noPic.audio[0].clips[1].start = 120;
            noPic.video[0].clips[0].out = 109;
            CHECK(hasWarning(ExportCheck::audioHoles(noPic, pShort, 0, f)));

            // 8b. Real clip-audio hole (camera audio cuts out at 100 alongside music) -> Warning!
            Timeline realHole = ms;
            realHole.audio[0].clips[1].start = 120;
            Track camAudio;
            camAudio.kind = TrackKind::Audio;
            camAudio.clips << clip(20, 0, 100, "/x/cam1.mp4") << clip(21, 120, 220, "/x/cam2.mp4");
            realHole.audio.prepend(camAudio);
            CHECK(hasWarning(ExportCheck::audioHoles(realHole, pShort, 0, f)));

            // 8c. Real hole on a voice track with no music and a missing non-speech/camera clip -> Warning!
            Timeline voiceHole;
            voiceHole.video.resize(1);
            voiceHole.audio.resize(1);
            voiceHole.video[0].clips << clip(10, 0, 220, "/x/bg.mp4");
            voiceHole.audio[0].clips << clip(1, 0, 100, "/x/cam1.mp4") << clip(2, 120, 220, "/x/cam2.mp4");
            CHECK(hasWarning(ExportCheck::audioHoles(voiceHole, pShort, 0, f)));

            // 8e. A pause taken out of one take (`cut_pauses` leaves 0.15 s of quiet at both ends): the short quiet at
            // that cut is the take's own, no matter what the file is called; a longer one, a cut to another file or
            // one that goes back in the take still warns
            {
                std::vector<float> pPad(220, lin(-20));
                for (int i = 96; i < 104; ++i) pPad[size_t(i)] = 0; // 0.32 s at 25 fps around the cut at 100
                Timeline take = voiceHole;
                take.audio[0].clips = {clip(1, 0, 100, "/x/take.mp4"), clip(2, 100, 120, "/x/take.mp4")};
                take.audio[0].clips[1].in = 150;
                take.audio[0].clips[1].out = 269;
                CHECK(ExportCheck::audioHoles(take, pPad, 0, f).isEmpty());
                Timeline other = take;
                other.audio[0].clips[1].mediaPath = "/x/other.mp4";
                CHECK(hasWarning(ExportCheck::audioHoles(other, pPad, 0, f)));
                Timeline back = take;
                back.audio[0].clips[1].in = 20;
                back.audio[0].clips[1].out = 139;
                CHECK(hasWarning(ExportCheck::audioHoles(back, pPad, 0, f)));
                Timeline split = take; // nothing cut out: the recording itself drops out there
                split.audio[0].clips[1].in = split.audio[0].clips[0].out + 1;
                split.audio[0].clips[1].out = split.audio[0].clips[1].in + 119;
                CHECK(hasWarning(ExportCheck::audioHoles(split, pPad, 0, f)));
                Timeline slip = take; // a slip on another track at the same place
                Track room;
                room.kind = TrackKind::Audio;
                room.clips << clip(30, 0, 96, "/x/room1.wav") << clip(31, 104, 116, "/x/room2.wav");
                slip.audio << room;
                CHECK(hasWarning(ExportCheck::audioHoles(slip, pPad, 0, f)));
                std::vector<float> pLong = pPad;
                for (int i = 90; i < 110; ++i) pLong[size_t(i)] = 0;
                CHECK(hasWarning(ExportCheck::audioHoles(take, pLong, 0, f)));
            }

            // 8d. A piece cut out of one file (the rest stays in step) while the picture goes on is a wanted stop, on
            // any track; a few frames, a file that does not go on in step or a gap in the picture too stay a Warning
            Timeline cutOut = voiceHole;
            cutOut.audio[0].clips = {clip(1, 0, 100, "/x/song.wav"), clip(2, 120, 100, "/x/song.wav")};
            cutOut.audio[0].clips[1].in = 120;
            cutOut.audio[0].clips[1].out = 219;
            CHECK(!hasWarning(ExportCheck::audioHoles(cutOut, pShort, 0, f)));
            Timeline slipped = cutOut;
            slipped.audio[0].clips[1].in = 100;
            slipped.audio[0].clips[1].out = 199;
            CHECK(hasWarning(ExportCheck::audioHoles(slipped, pShort, 0, f)));
            Timeline blackToo = cutOut;
            blackToo.video[0].clips[0].out = 109;
            CHECK(hasWarning(ExportCheck::audioHoles(blackToo, pShort, 0, f)));
            Timeline tiny = cutOut;
            tiny.audio[0].clips[1].start = 103;
            tiny.audio[0].clips[1].in = 103;
            tiny.audio[0].clips[1].out = 219;
            std::vector<float> pTiny(220, lin(-20));
            for (int i = 100; i < 103; ++i) pTiny[size_t(i)] = 0;
            CHECK(hasWarning(ExportCheck::audioHoles(tiny, pTiny, 0, f)));

            // 9. A loop seam is not the end of the music (the next slice goes on): a silent head / tail stays a warning
            Timeline seam = ms;
            seam.audio[0].clips = {clip(1, 0, 100, "/x/loop.wav"), clip(2, 100, 220, "/x/loop.wav")};
            CHECK(hasWarning(ExportCheck::audioHoles(seam, pShort, 0, f)));
            std::vector<float> pTail(220, lin(-20));
            for (int i = 85; i < 100; ++i) pTail[size_t(i)] = 0;
            CHECK(hasWarning(ExportCheck::audioHoles(seam, pTail, 0, f)));

            // 10. A camera clip in a folder that happens to end with "-music" is not music
            Timeline folder = voiceHole;
            folder.audio[0].clips[0].mediaPath = "/x/holiday-music/cam1.mp4";
            folder.audio[0].clips[1].mediaPath = "/x/holiday-music/cam2.mp4";
            CHECK(hasWarning(ExportCheck::audioHoles(folder, pShort, 0, f)));
        }
    }

    // --- Stutter: 60 fps with frames 61-89 missing (a jump of 0.5 s at 1 s), 2 at 2 s (3 frame durations) and one
    // at 3 s (exactly 2 frame durations: no jump)
    {
        std::vector<double> t;
        for (int i = 0; i < 240; ++i)
            if (!(i > 60 && i < 90) && i != 121 && i != 122 && i != 181) t.push_back(i / 60.0);
        std::reverse(t.begin(), t.end()); // any order
        const Stutter::Scan s = Stutter::fromTimestamps(t);
        CHECK(std::abs(s.frameDuration - 1 / 60.0) < 1e-9);
        CHECK_EQ(s.frames, int(t.size()));
        if (CHECK_EQ(s.jumps.size(), 2)) {
            CHECK(std::abs(s.jumps[0].at - 1.0) < 1e-9);
            CHECK(std::abs(s.jumps[0].length - 0.5) < 1e-9);
            CHECK_EQ(s.jumps[0].missing, 29);
            CHECK(std::abs(s.jumps[1].at - 2.0) < 1e-9);
            CHECK_EQ(s.jumps[1].missing, 2);
        }
        // Inside a range: not when the range ends on the last good frame or starts on the next one
        CHECK(Stutter::inRange(s, 0, 1.0).isEmpty());
        CHECK_EQ(Stutter::inRange(s, 0, 1.2).size(), 1);
        CHECK(Stutter::inRange(s, 1.5, 2.0).isEmpty());
        CHECK_EQ(Stutter::inRange(s, 1.2, 2.5).size(), 2);
        // Jumps 0.5 s apart are one stretch, with a shorter join two
        const auto both = Stutter::stretches(s.jumps);
        if (CHECK_EQ(both.size(), 1)) {
            CHECK_EQ(both[0].jumps, 2);
            CHECK_EQ(both[0].missing, 31);
            CHECK(std::abs(both[0].to - 2.05) < 1e-9);
            CHECK(std::abs(both[0].longest - 0.5) < 1e-9);
        }
        CHECK_EQ(Stutter::stretches(s.jumps, 0.4).size(), 2);
        // Clean parts of 0-3.5 s: up to the end of the last good frame before the stutter, from 0.1 s after it
        const auto pieces = Stutter::cleanPieces(s, 0, 3.5);
        if (CHECK_EQ(pieces.size(), 2)) {
            CHECK(std::abs(pieces[0].second - (1 + 1 / 60.0)) < 1e-9);
            CHECK(std::abs(pieces[1].first - 2.15) < 1e-9);
            CHECK(std::abs(pieces[1].second - 3.5) < 1e-9);
        }
        CHECK_EQ(Stutter::cleanPieces(s, 0, 1.9).size(), 1); // the 0.3 s after the jump are too short
        CHECK(Stutter::fromTimestamps({0.0, 0.04}).jumps.isEmpty());
        // From packets: a jump whose next frame repeats the picture (an empty P-frame of a static screen capture with a
        // variable frame rate, 05) is no stutter; one with a changed picture after it is, so is one with a key frame
        // after it unless the frames around it are empty too
        {
            const int px = 1920 * 1080; // empty frame <= 829 bytes
            std::vector<Stutter::Packet> p;
            for (int i = 0; i < 60; ++i) p.push_back({i / 60.0, 30000, i == 0});
            p.push_back({1.5, 246, false});       // after a jump of 0.5 s: unchanged
            for (int i = 1; i < 30; ++i) p.push_back({1.5 + i / 60.0, 246, false});
            p.push_back({2.5, 30000, false});     // after a jump: the picture changed (a game lag)
            for (int i = 1; i < 30; ++i) p.push_back({2.5 + i / 60.0, 246, false});
            p.push_back({3.5, 400000, true});     // key frame, empty frames around it
            p.push_back({3.5 + 1 / 60.0, 246, false});
            const Stutter::Scan seen = Stutter::fromPackets(p, px);
            if (CHECK_EQ(seen.jumps.size(), 1)) CHECK(std::abs(seen.jumps[0].end() - 2.5) < 1e-9);
            CHECK_EQ(Stutter::fromPackets(p, 0).jumps.size(), 3); // unknown size: all
        }

        // Clips over it: the timeline frames where the picture stands still, with the clip; not a clip that only
        // uses clean source, a frozen clip or a hidden track
        Stutter::Scan one = s;
        one.jumps.removeLast();
        Timeline tl;
        tl.video.resize(2);
        Clip over = clip(1, 100, 50, "/x/gap.mp4"); // source 0-2 s (25 fps)
        Clip clean = clip(2, 200, 25, "/x/gap.mp4");
        clean.in = 40; // source 1.6-2.6 s
        clean.out = 64;
        Clip frozen = over;
        frozen.id = 3;
        frozen.start = 300;
        frozen.freeze = true;
        tl.video[0].clips << over << clean << frozen;
        tl.video[1].hidden = true;
        tl.video[1].clips << clip(4, 0, 50, "/x/gap.mp4");
        const auto scanOf = [&](const QString& p) {
            return p == "/x/gap.mp4" ? std::optional<Stutter::Scan>(one) : std::nullopt;
        };
        const auto length = [](const QString&) { return 100; };
        auto issues = ExportCheck::stutter(tl, 0, 400, f, scanOf, length);
        if (CHECK_EQ(checks(issues), QStringList({"stutter"}))) {
            CHECK_EQ(issues[0].clip, 1);
            CHECK_EQ(issues[0].from, 125); // 1 s + one frame of 60 fps = frame 25.4 of the clip
            CHECK_EQ(issues[0].to, 138);   // the next frame at 1.5 s = 37.5
            CHECK(issues[0].message.contains("29"));
        }
        CHECK(ExportCheck::stutter(tl, 0, 120, f, scanOf, length).isEmpty()); // checked range before the stutter
        // Reversed: the same source frames show elsewhere on the timeline
        tl.video[0].clips[0].reverse = true; // file frames 99..50 = 3.96..2 s
        CHECK(ExportCheck::stutter(tl, 0, 160, f, scanOf, length).isEmpty());
        tl.video[0].clips[0].in = 50; // file frames 49..0 = 1.96..0 s
        tl.video[0].clips[0].out = 99;
        issues = ExportCheck::stutter(tl, 0, 160, f, scanOf, length);
        if (CHECK_EQ(checks(issues), QStringList({"stutter"}))) {
            CHECK_EQ(issues[0].from, 111); // 1.5 s = file frame 37.5 shows 11.5 frames after the clip start
            CHECK_EQ(issues[0].to, 124);
        }
    }

    // --- Layout of a vertical video: what TikTok, Reels and Shorts cover
    {
        ProjectFormat v;
        v.width = 1080;
        v.height = 1920;
        CHECK(ExportCheck::isVertical(v));
        CHECK(!ExportCheck::isVertical(f));
        ProjectFormat feed = v;
        feed.height = 1350; // 4:5 (feed) is no full-screen video
        CHECK(!ExportCheck::isVertical(feed));
        Timeline tl;
        tl.video.resize(2);
        tl.video[0].clips << clip(1, 0, 300, "/x/a.mp4");
        tl.video[1].clips << title(2, 0, 50, "HOOK", 0, 0)            // middle: fine
                          << title(3, 50, 50, "x16", 0, -700)         // the caption/buttons at the bottom
                          << title(4, 100, 50, "RIGHT", 380, 0)       // the button column
                          << title(5, 150, 50, "TOP", 0, 870)         // the bar at the top
                          << title(6, 200, 50, "UPPER THIRD", 0, 450) // fine
                          << title(7, 250, 50, "OUT", -700, 0);       // outside the picture
        // A title a little wider than the picture (cut at both edges, only ~10 % outside: under the 20 % of the zones,
        // 11) is found in any format; in 16:9 it fits
        {
            Timeline wide;
            wide.video.resize(2);
            wide.video[0].clips << clip(1, 0, 100, "/x/a.mp4");
            Clip t = title(2, 0, 100, "Der Abend in 25 Sekunden", 0, 500);
            t.title.bold = true;
            // Aim for a 1200 px title with the font actually available on this host.
            QFont font(t.title.fontFamily());
            font.setBold(true);
            font.setPixelSize(100);
            t.title.size = qRound(1200.0 * 100 / QFontMetricsF(font).horizontalAdvance(t.title.text));
            wide.video[1].clips << t;
            const QRectF block = ExportCheck::overlayBlock(t, 1080, 1920);
            if (CHECK(block.width() > 1080 && block.width() < 1080 / 0.8)) {
                const auto cut = ExportCheck::layout(wide, 0, 100, v);
                if (CHECK_EQ(checks(cut), QStringList({"safe_area"}))) CHECK_EQ(cut[0].clip, 2);
            }
            wide.video[1].clips[0].title.posY = 0;
            CHECK(ExportCheck::layout(wide, 0, 100, f).isEmpty());
            wide.video[1].clips[0].title.posX = 1500; // 16:9, half of it past the right edge
            CHECK_EQ(checks(ExportCheck::layout(wide, 0, 100, f)), QStringList({"safe_area"}));
        }
        auto issues = ExportCheck::layout(tl, 0, 300, v);
        CHECK_EQ(checks(issues), QStringList({"safe_area", "safe_area", "safe_area", "safe_area"}));
        CHECK_EQ(clipsOf(issues), QVector<int>({3, 4, 5, 7}));
        if (issues.size() == 4) {
            CHECK_EQ(issues[0].from, 50);
            CHECK_EQ(issues[0].to, 100);
            CHECK(issues[0].message.contains("x16"));
            QStringList advice; // each zone its own advice
            for (const ExportCheck::Issue& i : issues) advice << i.message.section("–", 1);
            advice.removeDuplicates();
            CHECK_EQ(advice.size(), 4);
        }
        // Lifted out of the bottom zone by the clip's transform; a title moving into it is reported from there on
        tl.video[1].clips[1].transform.posY = 600;
        CHECK_EQ(clipsOf(ExportCheck::layout(tl, 0, 300, v)), QVector<int>({4, 5, 7}));
        tl.video[1].clips[1].transform.posY = 0;
        Keys::setKey(tl.video[1].clips[1], AnimParam::TitlePosY, 0, 0);
        Keys::setKey(tl.video[1].clips[1], AnimParam::TitlePosY, 49, -900);
        issues = ExportCheck::layout(tl, 50, 100, v);
        if (CHECK_EQ(clipsOf(issues), QVector<int>({3}))) {
            CHECK(issues[0].from > 60);
            CHECK_EQ(issues[0].to, 100);
        }
        // A counter x1, x2, x3 at the bottom of one track: one finding for all of them, from the first to the last
        {
            Timeline counter;
            counter.video.resize(2);
            counter.video[0].clips << clip(1, 0, 300, "/x/a.mp4");
            counter.video[1].clips << title(12, 100, 50, "x2", 0, -700) << title(11, 0, 50, "x1", 0, -700)
                                   << title(13, 200, 50, "x3", 0, -700) << title(14, 250, 50, "TOP", 0, 910);
            const auto grouped = ExportCheck::layout(counter, 0, 300, v);
            if (CHECK_EQ(clipsOf(grouped), QVector<int>({11, 14}))) {
                CHECK_EQ(grouped[0].clips, QVector<int>({11, 12, 13}));
                CHECK_EQ(grouped[0].from, 0);
                CHECK_EQ(grouped[0].to, 250);
                CHECK(grouped[0].message.contains("3") && grouped[0].message.contains("x1")
                      && grouped[0].message.contains("x3"));
                CHECK(grouped[1].clips.isEmpty()); // alone in its zone
            }
        }
        // The same in 16:9: only the texts cut off by the picture's edge (x16 below it, TOP above it); outside the
        // checked range nothing
        const auto flat = ExportCheck::layout(tl, 0, 300, f);
        if (CHECK_EQ(clipsOf(flat), QVector<int>({3}))) CHECK_EQ(flat[0].clips, QVector<int>({3, 5}));
        CHECK(ExportCheck::layout(tl, 0, 50, v).isEmpty());
        // Subtitles: the default style of a vertical project sits in the bottom zone; a third up is fine
        Timeline subs;
        subs.subtitles.resize(1);
        subs.subtitles[0].style = Subtitles::defaultStyle(v.size());
        subs.subtitles[0].cues << SubtitleCue{20, 0, 50, "Hello there"} << SubtitleCue{21, 60, 100, "Second line"};
        issues = ExportCheck::layout(subs, 0, 100, v);
        if (CHECK_EQ(checks(issues), QStringList({"subtitle_safe_area"}))) {
            CHECK_EQ(issues[0].from, 0);
            CHECK_EQ(issues[0].to, 100);
        }
        subs.subtitles[0].style.posY = 1920 * 0.3;
        CHECK(ExportCheck::layout(subs, 0, 100, v).isEmpty());
        // Word captions count as drawn: in capitals and with the highlighted word grown the text is wider, so moved
        // towards the button column it reaches it earlier
        {
            Timeline caps;
            caps.subtitles.resize(1);
            caps.subtitles[0].style = Captions::defaultStyle(v.size());
            caps.subtitles[0].captions.mode = CaptionMode::Karaoke;
            caps.subtitles[0].cues << SubtitleCue{20, 0, 50, "make words"};
            const auto firstReported = [&](bool upper, double scale) {
                caps.subtitles[0].captions.uppercase = upper;
                caps.subtitles[0].captions.highlightScale = scale;
                for (int x = 0; x <= 540; x += 5) {
                    caps.subtitles[0].style.posX = x;
                    if (!ExportCheck::layout(caps, 0, 100, v).isEmpty()) return x;
                }
                return -1;
            };
            const int plain = firstReported(false, 1.0);
            CHECK(plain > 0);
            CHECK(firstReported(true, 1.0) < plain);
            CHECK(firstReported(false, 1.6) < plain);
        }

        // Hook: only vertical, from the start, up to 3 min; 11 frames 0.1 s apart; a still start is a hint
        CHECK(ExportCheck::wantsHook(0, 750, v));
        CHECK(!ExportCheck::wantsHook(0, 750, f));
        CHECK(!ExportCheck::wantsHook(25, 750, v));
        {
            ExportCheck::Options video; // the range is the video (an export without its empty start): checked from there
            video.rangeIsVideo = true;
            CHECK(ExportCheck::wantsHook(25, 775, v, video));
            CHECK(!ExportCheck::wantsHook(25, 775, f, video));
            CHECK(!ExportCheck::wantsHook(25, 25 + 25 * 200, v, video));
        }
        CHECK(!ExportCheck::wantsHook(0, 25 * 200, v));
        CHECK_EQ(ExportCheck::hookFrames(0, 750, v), QVector<int>({0, 3, 5, 8, 10, 13, 15, 18, 20, 23, 25}));
        CHECK_EQ(ExportCheck::hookFrames(0, 12, v).size(), 5);
        issues = ExportCheck::hook(0.4, 0, 750, v);
        if (CHECK_EQ(checks(issues), QStringList({"slow_hook"}))) {
            CHECK(issues[0].severity == ExportCheck::Severity::Info);
            CHECK_EQ(issues[0].to, 25);
        }
        CHECK(ExportCheck::hook(5, 0, 750, v).isEmpty());
    }

    // --- Mix: which track is music, a track with events buried under it
    {
        Timeline tl;
        tl.audio.resize(3);
        tl.audio[0].clips << clip(1, 0, 250, "/x/game.mp4");
        tl.audio[1].clips << clip(2, 0, 250, "/x/song.mp3");
        tl.audio[2].clips << clip(3, 0, 250, "/x/voice.wav");
        const auto picture = [](const QString& p) { return p.endsWith(".mp4"); };
        using ExportCheck::SoundRole;
        CHECK(ExportCheck::soundRole(tl, 0, picture) == SoundRole::Events);    // the sound of a recording
        CHECK(ExportCheck::soundRole(tl, 1, picture) == SoundRole::Undecided); // sound files only
        tl.audio[1].name = "Musik";
        tl.audio[2].name = "Mikrofon";
        CHECK(ExportCheck::soundRole(tl, 1, picture) == SoundRole::Music);
        CHECK(ExportCheck::soundRole(tl, 2, picture) == SoundRole::Events);
        tl.audio[0].name = "BGM";
        CHECK(ExportCheck::soundRole(tl, 0, picture) == SoundRole::Music); // the name wins
        tl.audio[0].name.clear();
        tl.audio[2].muted = true;
        CHECK(ExportCheck::soundRole(tl, 2, picture) == SoundRole::Other);
        tl.audio[1].solo = true;
        CHECK(ExportCheck::soundRole(tl, 0, picture) == SoundRole::Other);
        CHECK(ExportCheck::soundRole(tl, 1, picture) == SoundRole::Music);
        tl.audio[1].solo = false;
        // Without pauses = music, with pauses (speech) = not
        std::vector<float> song(250, lin(-8)), speech(250, lin(-10));
        for (size_t i = 0; i < speech.size(); i += 4) speech[i] = lin(-60);
        CHECK(ExportCheck::continuous(tl, 1, song, 0));
        CHECK(!ExportCheck::continuous(tl, 1, speech, 0));
        CHECK(!ExportCheck::continuous(tl, 1, std::vector<float>(250, 0.f), 0));

        // 10 s: music at -10 LUFS, game sound with shots at -36 and quiet steps at -50: the shots 26 LU under it
        const size_t blocks = 97;
        std::vector<double> music(blocks, power(-10)), game(blocks), loud(blocks), noise(blocks, power(-60));
        for (size_t k = 0; k < blocks; ++k) {
            game[k] = power(k % 5 == 0 ? -36 : -50);
            loud[k] = power(k % 5 == 0 ? -16 : -30);
        }
        const ExportCheck::TrackSound song0{1, true, music};
        auto issues = ExportCheck::mix(tl, {{0, false, game}, song0}, 0, f);
        if (CHECK_EQ(checks(issues), QStringList({"under_music"}))) {
            CHECK_EQ(issues[0].from, 0);
            CHECK(std::abs(issues[0].to - 250) <= 2);
            CHECK(issues[0].message.contains("26"));
            CHECK(issues[0].message.contains("A1"));
            CHECK(issues[0].message.contains("A2 (Musik)"));
        }
        // 6 LU under: audible, not buried - but the music (-10) is far louder than the game sound as a whole (shots
        // at -16, steps at -30: about -22.6): music_loud, with how much to lower it (12.6 + 7 -> about 20 dB)
        issues = ExportCheck::mix(tl, {{0, false, loud}, song0}, 0, f);
        if (CHECK_EQ(checks(issues), QStringList({"music_loud"}))) {
            CHECK(issues[0].message.contains("12"));
            CHECK(issues[0].message.contains("20"));
            CHECK(issues[0].message.contains("A2 (Musik)"));
            CHECK_EQ(issues[0].from, 0);
        }
        // The music 7 LU under the game sound: background, nothing to say; a stretch shorter than musicLoudS neither
        {
            std::vector<double> soft(blocks);
            for (size_t k = 0; k < blocks; ++k) soft[k] = power(-29.6);
            CHECK(ExportCheck::mix(tl, {{0, false, loud}, {1, true, soft}}, 0, f).isEmpty());
            ExportCheck::Options o;
            o.musicLoudS = 12;
            CHECK(ExportCheck::mix(tl, {{0, false, loud}, song0}, 0, f, o).isEmpty());
        }
        CHECK(ExportCheck::mix(tl, {{0, false, noise}, song0}, 0, f).isEmpty()); // no events
        CHECK(ExportCheck::mix(tl, {{0, false, game}, {1, false, music}}, 0, f).isEmpty()); // no music at all
        // The music ducked under the shots: fine, although it is loud in between
        std::vector<double> ducked = music;
        for (size_t k = 0; k < blocks; k += 5) ducked[k] = power(-40);
        CHECK(!checks(ExportCheck::mix(tl, {{0, false, game}, {1, true, ducked}}, 0, f)).contains("under_music"));
        // Music only in the first 4 s: the finding covers only that part
        tl.audio[1].clips[0].out = 99;
        issues = ExportCheck::mix(tl, {{0, false, game}, song0}, 0, f);
        if (CHECK_EQ(checks(issues), QStringList({"under_music"}))) CHECK(std::abs(issues[0].to - 100) <= 5);
    }

    // --- Timeline fixes (ExportCheck::planFix / apply): still extend vs video ripple, gap ripple, locked track refused,
    //     subtitle trimmed + removed (+ sub-range safety), music lowered (only active music tracks), combined undo step
    {
        // 1. Gaps: prefer RIPPLE for video clips (even with spare source handles, cut material never comes back);
        //    extend ONLY when the clip before the gap is an unlinked still image
        {
            const ExportCheck::IsStill isStill = [](const QString& p) { return p.endsWith(".png"); };
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            Clip v1 = clip(1, 0, 50, "/x/a.mp4");
            v1.linkId = 1;
            Clip v2 = clip(2, 70, 30, "/x/b.mp4");
            v2.linkId = 2;
            Clip a1 = clip(3, 0, 50, "/x/a.mp4");
            a1.linkId = 1;
            Clip a2 = clip(4, 70, 30, "/x/b.mp4");
            a2.linkId = 2;
            tl.video[0].clips << v1 << v2;
            tl.audio[0].clips << a1 << a2;
            const auto issues = ExportCheck::timeline(tl, 0, 100, f);
            const auto fix = ExportCheck::planFix(issues, tl, 0, 100, isStill);
            if (CHECK_EQ(fix.gaps.size(), 1)) {
                CHECK(!fix.gaps[0].extend); // video clip ripples instead of extending
                CHECK_EQ(fix.gaps[0].from, 50);
                CHECK_EQ(fix.gaps[0].to, 70);
            }
            ExportCheck::apply(fix, tl);
            CHECK_EQ(tl.video[0].clips[0].end(), 50);
            CHECK_EQ(tl.video[0].clips[1].start, 50);
            CHECK_EQ(tl.audio[0].clips[1].start, 50);
            CHECK(!checks(ExportCheck::timeline(tl, 0, 80, f)).contains("black"));

            // Unlinked still image before gap: extends to cover the gap
            Timeline stillTl;
            stillTl.video.resize(1);
            stillTl.video[0].clips << clip(10, 0, 30, "/x/photo.png") << clip(11, 50, 40, "/x/b.mp4");
            const auto stillIssues = ExportCheck::timeline(stillTl, 0, 90, f);
            const auto stillFix = ExportCheck::planFix(stillIssues, stillTl, 0, 90, isStill);
            if (CHECK_EQ(stillFix.gaps.size(), 1)) {
                CHECK(stillFix.gaps[0].extend);
                CHECK_EQ(stillFix.gaps[0].clip, 10);
                CHECK_EQ(stillFix.gaps[0].to, 50);
            }
            ExportCheck::apply(stillFix, stillTl);
            CHECK_EQ(stillTl.video[0].clips[0].end(), 50);
            CHECK_EQ(stillTl.video[0].clips[1].start, 50);

            // Still image linked to audio falls back to ripple (never extends linked audio)
            Timeline linkedStill;
            linkedStill.video.resize(1);
            linkedStill.audio.resize(1);
            Clip sv = clip(10, 0, 30, "/x/photo.png");
            sv.linkId = 1;
            Clip sa = clip(12, 0, 30, "/x/voice.wav");
            sa.linkId = 1;
            linkedStill.video[0].clips << sv << clip(11, 50, 40, "/x/b.mp4");
            linkedStill.audio[0].clips << sa;
            const auto linkedFix = ExportCheck::planFix(ExportCheck::timeline(linkedStill, 0, 90, f), linkedStill, 0, 90, isStill);
            CHECK(linkedFix.gaps.size() == 1 && !linkedFix.gaps[0].extend);
        }

        // 2. Gap ripple: later clips + linked audio + subtitles + markers move left; marker inside empty gap lands on
        //    cut point
        {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            tl.subtitles.resize(1);
            Clip v1 = clip(1, 0, 50, "/x/a.mp4");
            v1.linkId = 1;
            Clip v2 = clip(2, 70, 30, "/x/b.mp4");
            v2.linkId = 2;
            Clip a1 = clip(3, 0, 50, "/x/a.mp4");
            a1.linkId = 1;
            Clip a2 = clip(4, 70, 30, "/x/b.mp4");
            a2.linkId = 2;
            tl.video[0].clips << v1 << v2;
            tl.audio[0].clips << a1 << a2;
            tl.subtitles[0].cues << SubtitleCue{20, 80, 95, "Later"};
            tl.markers << 55 << 90;
            tl.markerNames.insert(90, "Part 2");
            const auto issues = ExportCheck::timeline(tl, 0, 100, f);
            const auto fix = ExportCheck::planFix(issues, tl, 0, 100);
            if (CHECK_EQ(fix.gaps.size(), 1)) {
                CHECK(!fix.gaps[0].extend);
                CHECK_EQ(fix.gaps[0].from, 50);
                CHECK_EQ(fix.gaps[0].to, 70);
            }
            ExportCheck::apply(fix, tl);
            CHECK_EQ(tl.video[0].clips[1].start, 50);
            CHECK_EQ(tl.audio[0].clips[1].start, 50);
            CHECK_EQ(tl.subtitles[0].cues[0].start, 60);
            CHECK_EQ(tl.subtitles[0].cues[0].end, 75);
            CHECK_EQ(tl.markers, QVector<int>({50, 70}));
            CHECK_EQ(tl.markerNames.value(70), QString("Part 2"));
            CHECK(!checks(ExportCheck::timeline(tl, 0, 80, f)).contains("black"));
        }

        // 3. Locked tracks refused (like closeLeadGap): V1 locked (even for a still), A1 locked,
        //    subtitle track locked, and disabled clip inside gap
        {
            const ExportCheck::IsStill isStill = [](const QString& p) { return p.endsWith(".png"); };
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            tl.subtitles.resize(1);
            Clip v1 = clip(1, 0, 50, "/x/a.mp4");
            v1.linkId = 1;
            Clip v2 = clip(2, 70, 30, "/x/b.mp4");
            v2.linkId = 2;
            Clip a1 = clip(3, 0, 50, "/x/a.mp4");
            a1.linkId = 1;
            Clip a2 = clip(4, 70, 30, "/x/b.mp4");
            a2.linkId = 2;
            tl.video[0].clips << v1 << v2;
            tl.audio[0].clips << a1 << a2;
            tl.subtitles[0].cues << SubtitleCue{20, 80, 120, "Past end"};
            const auto issues = ExportCheck::timeline(tl, 0, 100, f);
            // V1 locked -> no gap fix
            tl.video[0].locked = true;
            CHECK(ExportCheck::planFix(issues, tl, 0, 100, isStill).gaps.isEmpty());
            tl.video[0].locked = false;
            // Locked V1 also blocks still extend
            Timeline lockedStill;
            lockedStill.video.resize(1);
            lockedStill.video[0].locked = true;
            lockedStill.video[0].clips << clip(10, 0, 30, "/x/photo.png") << clip(11, 50, 40, "/x/b.mp4");
            CHECK(ExportCheck::planFix(ExportCheck::timeline(lockedStill, 0, 90, f), lockedStill, 0, 90, isStill).gaps.isEmpty());
            // A1 locked -> no ripple
            tl.audio[0].locked = true;
            CHECK(ExportCheck::planFix(issues, tl, 0, 100, isStill).gaps.isEmpty());
            tl.audio[0].locked = false;
            // Locked subtitle track -> no ripple gap fix AND no subtitle fix
            tl.subtitles[0].locked = true;
            const auto lockedSubFix = ExportCheck::planFix(issues, tl, 0, 100, isStill);
            CHECK(lockedSubFix.gaps.isEmpty());
            CHECK(lockedSubFix.subtitles.isEmpty());
            // Disabled clip inside the gap -> not a gap to extend or ripple
            Timeline dis;
            dis.video.resize(1);
            Clip off = clip(3, 50, 10, "/x/off.mp4");
            off.enabled = false;
            dis.video[0].clips << clip(1, 0, 50, "/x/photo.png") << off << clip(2, 60, 40, "/x/b.mp4");
            CHECK(ExportCheck::planFix(ExportCheck::timeline(dis, 0, 100, f), dis, 0, 100, isStill).gaps.isEmpty());
        }

        // 4. Subtitles past end: cue running past timeline end is shortened, cue starting at/after timeline end is
        //    detected & removed; sub-range check with a cue CROSSING `to` warns but offers NO subtitle fix (never cuts
        //    the project's cue!); word caption cropped cleanly or removed when all words fall past end
        {
            Timeline tl;
            tl.video.resize(1);
            tl.video[0].clips << clip(1, 0, 200);
            tl.subtitles.resize(1);
            tl.subtitles[0].cues << SubtitleCue{10, 10, 80, "Fine"}
                                 << SubtitleCue{14, 130, 165, "Crosses sub-range to"}
                                 << SubtitleCue{11, 170, 230, "Overlaps end"}
                                 << SubtitleCue{12, 200, 240, "At end"}
                                 << SubtitleCue{13, 250, 290, "After end"};
            // Sub-range [0, 150) where cue 14 crosses 150: timeline() warns subtitle_end (cut off in this export),
            // but planFix() MUST NOT offer to shorten cue 14 (it belongs to the rest of the timeline!)
            const auto subRangeIssues = ExportCheck::timeline(tl, 0, 150, f);
            CHECK(checks(subRangeIssues).contains("subtitle_end"));
            CHECK(ExportCheck::planFix(subRangeIssues, tl, 0, 150).subtitles.isEmpty());

            const auto issues = ExportCheck::timeline(tl, 0, 200, f);
            CHECK_EQ(int(std::count_if(issues.begin(), issues.end(),
                                       [](const ExportCheck::Issue& i) { return i.check == "subtitle_end"; })), 3);
            const auto fix = ExportCheck::planFix(issues, tl, 0, 200);
            if (CHECK_EQ(fix.subtitles.size(), 3)) {
                CHECK(!fix.subtitles[0].remove && fix.subtitles[0].cueId == 11 && fix.subtitles[0].newEnd == 200);
                CHECK(fix.subtitles[1].remove && fix.subtitles[1].cueId == 12);
                CHECK(fix.subtitles[2].remove && fix.subtitles[2].cueId == 13);
            }
            ExportCheck::apply(fix, tl);
            if (CHECK_EQ(tl.subtitles[0].cues.size(), 3)) {
                CHECK_EQ(tl.subtitles[0].cues[0].id, 10);
                CHECK_EQ(tl.subtitles[0].cues[1].id, 14);
                CHECK_EQ(tl.subtitles[0].cues[1].end, 165); // untouched
                CHECK_EQ(tl.subtitles[0].cues[2].id, 11);
                CHECK_EQ(tl.subtitles[0].cues[2].end, 200);
            }
            CHECK(!checks(ExportCheck::timeline(tl, 0, 200, f)).contains("subtitle_end"));

            // Word captions: one keeps early words when cropped, one whose only word starts past `to` is removed
            Timeline caps;
            caps.video.resize(1);
            caps.video[0].clips << clip(1, 0, 200);
            caps.subtitles.resize(1);
            caps.subtitles[0].captions.mode = CaptionMode::Karaoke;
            caps.subtitles[0].cues << SubtitleCue{30, 170, 220, "hi bye", {CueWord{0, 15}, CueWord{35, 50}}}
                                   << SubtitleCue{31, 195, 230, "late", {CueWord{10, 30}}};
            const auto capIssues = ExportCheck::timeline(caps, 0, 200, f);
            const auto capFix = ExportCheck::planFix(capIssues, caps, 0, 200);
            if (CHECK_EQ(capFix.subtitles.size(), 2)) {
                CHECK(!capFix.subtitles[0].remove && capFix.subtitles[0].newEnd == 200);
                CHECK(capFix.subtitles[1].remove && capFix.subtitles[1].cueId == 31);
            }
            ExportCheck::apply(capFix, caps);
            if (CHECK_EQ(caps.subtitles[0].cues.size(), 1)) {
                CHECK_EQ(caps.subtitles[0].cues[0].text, QString("hi"));
                CHECK_EQ(caps.subtitles[0].cues[0].end, 200);
            }
        }

        // 5. Music lowered: computed dB from mix() (only the music track playing in the flagged stretch, NOT a second
        //    quiet music track elsewhere) and fallback -6 dB when no number
        {
            Timeline tl;
            tl.audio.resize(3);
            tl.audio[0].clips << clip(1, 0, 500, "/x/game.mp4");
            tl.audio[1].name = "Musik";
            tl.audio[1].clips << clip(2, 0, 250, "/x/song1.mp3"); // plays 0..10 s (loud)
            tl.audio[2].name = "Musik 2";
            tl.audio[2].clips << clip(3, 250, 250, "/x/song2.mp3"); // plays 10..20 s (quiet/background)
            const size_t blocks = 197;
            std::vector<double> music1(blocks, 0.0), music2(blocks, 0.0), loud(blocks);
            for (size_t k = 0; k < blocks; ++k) {
                loud[k] = power(k % 5 == 0 ? -16 : -30);
                if (k < 98) music1[k] = power(-10);
                else music2[k] = power(-32);
            }
            const auto issues = ExportCheck::mix(tl, {{0, false, loud}, {1, true, music1}, {2, true, music2}}, 0, f);
            CHECK_EQ(checks(issues), QStringList({"music_loud"}));
            CHECK(issues[0].dropDb == 20.0);
            CHECK_EQ(issues[0].tracks, QVector<int>({1})); // ONLY A2, NOT A3!
            CHECK(!issues[0].message.contains("A3"));
            const auto fix = ExportCheck::planFix(issues, tl, 0, 500);
            if (CHECK_EQ(fix.music.size(), 1)) {
                CHECK_EQ(fix.music[0].track, 1);
                CHECK(std::abs(fix.music[0].volumeDb + 20.0) < 1e-9);
                CHECK(std::abs(fix.music[0].change + 20.0) < 1e-9);
            }
            ExportCheck::apply(fix, tl);
            CHECK(std::abs(tl.audio[1].volumeDb + 20.0) < 1e-9);
            CHECK(std::abs(tl.audio[2].volumeDb) < 1e-9); // A3 untouched!
            CHECK(tl.audio[1].volumeAuto.isEmpty()); // plain fader change, no ducking automation

            // Fallback -6 dB when an issue carries no computed dropDb
            tl.audio[1].volumeDb = -2.0;
            tl.audio.resize(2);
            const QVector<ExportCheck::Issue> noNum{{ExportCheck::Severity::Warning, "under_music", "music loud"}};
            const auto fb = ExportCheck::planFix(noNum, tl, 0, 250);
            if (CHECK_EQ(fb.music.size(), 1)) {
                CHECK_EQ(fb.music[0].track, 1);
                CHECK(std::abs(fb.music[0].change + 6.0) < 1e-9);
                CHECK(std::abs(fb.music[0].volumeDb + 8.0) < 1e-9);
            }
        }

        // 6. Combined undo step via Project::edit: gap ripple + subtitle trim & remove + music + master sound
        {
            Project proj;
            ProjectData d;
            TimelineOps::ensureTracks(d.timeline, TrackKind::Video, 1);
            TimelineOps::ensureTracks(d.timeline, TrackKind::Audio, 2);
            d.timeline.subtitles.resize(1);
            Clip v1 = clip(1, 0, 50, "/x/a.mp4");
            v1.linkId = 1;
            Clip v2 = clip(2, 70, 130, "/x/b.mp4");
            v2.linkId = 2;
            Clip a1 = clip(3, 0, 50, "/x/a.mp4");
            a1.linkId = 1;
            Clip a2 = clip(4, 70, 130, "/x/b.mp4");
            a2.linkId = 2;
            d.timeline.video[0].clips << v1 << v2;
            d.timeline.audio[0].clips << a1 << a2;
            d.timeline.audio[1].name = "Musik";
            d.timeline.audio[1].clips << clip(5, 70, 130, "/x/song.mp3");
            d.timeline.subtitles[0].cues << SubtitleCue{10, 170, 230, "Trim me"}
                                         << SubtitleCue{11, 210, 250, "Drop me"};
            d.lastClipId = 11;
            proj.load(d);
            const Timeline before = proj.timeline();
            QVector<ExportCheck::Issue> all = ExportCheck::timeline(before, 0, 200, f);
            all += ExportCheck::sound(std::vector<float>(200, lin(-12)), 0, -20.0, -0.5, f);
            all << ExportCheck::Issue{ExportCheck::Severity::Warning, "music_loud", "music", 60, 200, 0, {}, -1, {1}, 8.0};
            const ExportCheck::Fix fix = ExportCheck::planFix(all, before, 0, 200, {}, -20.0);
            CHECK(fix.gaps.size() == 1 && !fix.gaps[0].extend);
            CHECK_EQ(fix.subtitles.size(), 2);
            CHECK(fix.music.size() == 1 && fix.music[0].track == 1);
            CHECK(fix.sound.limiter && fix.sound.level);
            const int stepsBefore = proj.undoStack()->count();
            proj.edit("Check fix all", [&](Timeline& tl) { ExportCheck::apply(fix, tl); });
            CHECK_EQ(proj.undoStack()->count(), stepsBefore + 1);
            const Timeline& after = proj.timeline();
            CHECK_EQ(after.video[0].clips[1].start, 50); // rippled left by 20
            CHECK_EQ(after.audio[1].clips[0].start, 50);
            CHECK_EQ(after.subtitles[0].cues.size(), 1);
            CHECK_EQ(after.subtitles[0].cues[0].start, 150); // trimmed to 200, then rippled -20 -> [150, 180)
            CHECK_EQ(after.subtitles[0].cues[0].end, 180);
            CHECK(std::abs(after.audio[1].volumeDb + 8.0) < 1e-9);
            CHECK(after.masterLimiter && std::abs(after.masterVolumeDb - 6.0) < 1e-9);
            proj.undoStack()->undo();
            CHECK(proj.timeline() == before);
        }
    }

    // --- The command on a project and on its render
    if (!Check::haveFfmpeg()) return Check::result();
    Check::initEngine();
    QTemporaryDir dir;
    qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8()); // backups of the test project
    const QString media = Check::makeMedia(dir.filePath("a.mp4"),
                                           {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=4", "-f", "lavfi", "-i",
                                            "sine=f=440:d=4", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                                            "-shortest"});
    if (!CHECK(!media.isEmpty())) return Check::result();
    const QString project = dir.filePath("p.schneidi"), out = dir.filePath("out.mp4");
    const auto run = [](const QString& name, const QJsonObject& raw) {
        const Cli::Command* cmd = Cli::find(name);
        Cli::Context ctx;
        try {
            return cmd->run(Cli::normalize(*cmd, raw), ctx);
        } catch (const Cli::Error& e) {
            std::printf("%s: %s %s\n", qPrintable(name), qPrintable(e.code), qPrintable(e.message));
            return QJsonObject{{"failed", e.code}};
        }
    };
    run("new", {{"project", project}, {"width", 320}, {"height", 180}, {"media", QJsonArray{media}}});
    run("edit", {{"project", project},
                 // The later clip first: a place 1-2 frames after a clip's end closes that gap (edit, 03-#2), the
                 // forgotten frame here is on purpose
                 {"ops", QString(R"([{"op":"place","media":"%1","at":"4.04s"},{"op":"place","media":"%1","at":0},
                                    {"op":"subtitles","cues":[{"from":"1s","to":"1.2s","text":"Hi"}]}])")
                             .arg(media)}});
    QJsonObject r = run("check", {{"source", project}});
    // Warnings sorted by time, then the info: the second clip is 4 s without a change (16:9: one info)
    // The forgotten frame between the clips drops the sound for its 40 ms too (audio_hole, the tone goes on around it)
    CHECK_EQ(checksOf(r), QStringList({"loudness", "subtitle_short", "black", "audio_hole", "pace_slow"}));
    CHECK_EQ(r["errors"].toInt(), 0);
    CHECK_EQ(r["warnings"].toInt(), 4);
    const QJsonArray issues = r["issues"].toArray();
    if (CHECK_EQ(issues.size(), 5)) {
        CHECK_EQ(issues[2]["from"].toInt(), 100);
        CHECK_EQ(issues[2]["to"].toInt(), 101);
        CHECK(issues[2]["from_tc"].isString());
        CHECK_EQ(issues[3]["from"].toInt(), 100);
        CHECK_EQ(issues[3]["to"].toInt(), 101);
    }
    const double lufs = r["sound"].toObject()["integrated_lufs"].toDouble();
    CHECK(lufs < -16);
    // Quick checks only, other target, a range without the gap
    r = run("check", {{"source", project}, {"sound", false}, {"to", 99}});
    CHECK_EQ(checksOf(r), QStringList({"subtitle_short"}));
    CHECK(!r.contains("sound"));
    r = run("check", {{"source", project}, {"target_lufs", lufs}, {"from", "2s"}, {"to", "3.9s"}});
    CHECK(checksOf(r).isEmpty());
    CHECK(!r.contains("fix"));
    // Too quiet + 1-frame gap at 100..101 (no spare frames -> ripple): `fix` has ops for BOTH; applied in one edit,
    // loudness meets the target AND the gap + audio hole disappear
    {
        const QString copy = dir.filePath("fix.schneidi");
        QFile::copy(project, copy);
        r = run("check", {{"source", copy}});
        const QJsonObject fix = r["fix"].toObject();
        const QJsonArray ops = fix["ops"].toArray();
        // Gap ripple first (gap:true matches App closeGapRipple), then loudness measured after the limiter
        if (CHECK_EQ(ops.size(), 2)) {
            const QJsonObject gap = ops[0].toObject();
            CHECK_EQ(gap["op"].toString(), QString("delete_range"));
            CHECK_EQ(gap["from"].toInt(), 100);
            CHECK_EQ(gap["to"].toInt(), 101);
            CHECK(gap["gap"].toBool());
            const QJsonObject mixer = ops[1].toObject();
            CHECK_EQ(mixer["op"].toString(), QString("mixer"));
            CHECK_EQ(mixer["track"].toString(), QString("master"));
            CHECK(mixer["target_lufs"].toDouble() == -14 && mixer["limiter"].toBool() && !mixer.contains("volume_db"));
        }
        CHECK(fix["what"].toString().contains("close gap"));
        CHECK(fix["what"].toString().contains("master to -14.0 LUFS"));
        CHECK_EQ(r["sound"].toObject()["target_by"].toString(), QString("default"));
        // With a timeline named, the ops start by choosing it
        const QJsonObject info = run("info", {{"project", copy}});
        const QString name = info["timelines"].toArray().at(0).toObject()["name"].toString();
        const QJsonObject named = run("check", {{"source", copy}, {"timeline", name}})["fix"].toObject();
        const QJsonArray namedOps = named["ops"].toArray();
        if (CHECK_EQ(namedOps.size(), 3)) CHECK_EQ(namedOps[0].toObject()["op"].toString(), QString("timeline"));
        run("edit", {{"project", copy}, {"ops", QString::fromUtf8(QJsonDocument(ops).toJson())}});
        r = run("check", {{"source", copy}});
        CHECK(!checksOf(r).contains("loudness"));
        CHECK(!checksOf(r).contains("black"));
        CHECK(!checksOf(r).contains("audio_hole"));
        CHECK(!r.contains("fix"));
        CHECK(std::abs(r["sound"].toObject()["integrated_lufs"].toDouble() + 14) <= 0.3);
        // A conversation (voice tracks by name) is judged against the spoken-word norm -16; `for` podcast says so too
        run("edit", {{"project", copy}, {"ops", R"([{"op":"track","track":"A1","name":"Mikrofon"}])"}});
        r = run("check", {{"source", copy}, {"sound", true}});
        CHECK_EQ(r["sound"].toObject()["target_lufs"].toDouble(), -16.0);
        CHECK_EQ(r["sound"].toObject()["target_by"].toString(), QString("spoken word"));
        r = run("check", {{"source", copy}, {"for", "broadcast"}});
        CHECK_EQ(r["sound"].toObject()["target_lufs"].toDouble(), -23.0);
        CHECK(checksOf(r).contains("loudness"));
        CHECK(run("check", {{"source", copy}, {"for", "radio"}}).contains("failed"));
    }

    // CLI fix JSON for all new timeline findings: still extend (trim), video gap ripple (delete_range gap:true with
    // marker inside the empty gap landing on the cut point, matching App closeGapRipple), subtitles (trimmed + removed,
    // plus sub-range check NOT offering subtitle fix), and music lowered + master loudness, applied in one `edit`
    {
        const QString cliFix = dir.filePath("clifix.schneidi");
        const QString speech = Check::makeMedia(
            dir.filePath("speech.mp4"),
            {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=6", "-f", "lavfi", "-i",
             "aevalsrc='0.4*sin(2*PI*700*t)*lt(mod(t\\,1)\\,0.08)+0.004*sin(2*PI*200*t)':d=6:s=48000", "-c:v", "libx264",
             "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
        const QString bgm = Check::makeMedia(dir.filePath("bgm.wav"), {"-f", "lavfi", "-i", "sine=frequency=300:duration=6"});
        const QString photo = dir.filePath("card.png");
        QImage card(320, 180, QImage::Format_RGB32);
        card.fill(Qt::darkBlue);
        card.save(photo);
        if (CHECK(!speech.isEmpty() && !bgm.isEmpty())) {
            run("new", {{"project", cliFix}, {"width", 320}, {"height", 180}, {"fps", 25},
                        {"media", QJsonArray{speech, bgm, photo}}});
            // Still at 0..1 s -> gap 1..1.6 s (still extends to 1.6 s); speech clip at 1.6..7.6 s; music on A2 louder
            // than A1 (-25 dB); subtitle 1 crosses 5 s (for sub-range test), subtitle 2 runs past 7.6 s, subtitle 3
            // starts after 7.6 s
            run("edit", {{"project", cliFix},
                         {"ops", QString(R"([{"op":"place","media":"%3","at":0,"duration":"1s"},
                                            {"op":"place","media":"%1","at":"1.6s","in":0,"out":"6s"},
                                            {"op":"place","media":"%2","at":"1.6s","track":"A2"},
                                            {"op":"track","track":"A2","name":"Musik"},
                                            {"op":"mixer","track":"A1","volume_db":-25},
                                            {"op":"subtitles","cues":[{"from":"4.2s","to":"5.5s","text":"Mid"},
                                                                      {"from":"6.0s","to":"8.2s","text":"Long"},
                                                                      {"from":"8.5s","to":"9.5s","text":"Past"}]}])")
                                     .arg(speech, bgm, photo)}});
            // Sub-range check to 5s: "Mid" crosses 5s -> subtitle_end warning, but NO subtitle op in fix!
            {
                const QJsonObject sub = run("check", {{"source", cliFix}, {"sound", false}, {"to", "5s"}});
                CHECK(checksOf(sub).contains("subtitle_end"));
                for (const QJsonValue& op : sub["fix"].toObject()["ops"].toArray()) {
                    CHECK(op["op"].toString() != "subtitle");
                    CHECK(op["op"].toString() != "delete");
                }
            }
            r = run("check", {{"source", cliFix}});
            const QStringList found = checksOf(r);
            CHECK(found.contains("black"));
            CHECK(found.contains("subtitle_end"));
            CHECK(found.contains("under_music"));
            const QJsonObject fix = r["fix"].toObject();
            CHECK(!fix.isEmpty());
            const QString what = fix["what"].toString();
            CHECK(what.contains("extend still clip"));
            CHECK(what.contains("shorten 1 subtitle"));
            CHECK(what.contains("remove 1 subtitle"));
            CHECK(what.contains("lower music A2"));
            QStringList opNames;
            for (const QJsonValue& v : fix["ops"].toArray()) opNames << v["op"].toString();
            CHECK(opNames.contains("trim"));
            CHECK(opNames.contains("subtitle"));
            CHECK(opNames.contains("delete"));
            CHECK(opNames.contains("mixer"));
            QStringList fixesList;
            for (const QJsonValue& v : fix["fixes"].toArray()) fixesList << v.toString();
            CHECK(fixesList.contains("black") && fixesList.contains("subtitle_end") && fixesList.contains("under_music"));
            // Apply all ops in one edit, then re-check: gap, subtitles past end, and music balance are all gone
            const QJsonObject applied =
                run("edit", {{"project", cliFix}, {"ops", QString::fromUtf8(QJsonDocument(fix["ops"].toArray()).toJson())}});
            CHECK(!applied.contains("failed"));
            r = run("check", {{"source", cliFix}});
            const QStringList afterChecks = checksOf(r);
            CHECK(!afterChecks.contains("black"));
            CHECK(!afterChecks.contains("subtitle_end"));
            CHECK(!afterChecks.contains("under_music"));
            CHECK(!afterChecks.contains("music_loud"));

            // CLI gap ripple parity with App closeGapRipple: marker inside an empty gap moves to the cut point (not
            // deleted), and marker after the gap shifts left by the gap length
            const QString gapProj = dir.filePath("cligap.schneidi");
            run("new", {{"project", gapProj}, {"width", 320}, {"height", 180}, {"fps", 25}, {"media", QJsonArray{media}}});
            run("edit", {{"project", gapProj},
                         {"ops", QString(R"([{"op":"place","media":"%1","at":"4.6s"},
                                            {"op":"place","media":"%1","at":0},
                                            {"op":"marker","at":105},
                                            {"op":"marker","at":130,"name":"After"}])")
                                     .arg(media)}});
            const QJsonObject gapCheck = run("check", {{"source", gapProj}, {"sound", false}});
            const QJsonArray gapOps = gapCheck["fix"].toObject()["ops"].toArray();
            if (CHECK_EQ(gapOps.size(), 1)) {
                CHECK_EQ(gapOps[0].toObject()["op"].toString(), QString("delete_range"));
                CHECK(gapOps[0].toObject()["gap"].toBool());
            }
            CHECK(!run("edit", {{"project", gapProj}, {"ops", QString::fromUtf8(QJsonDocument(gapOps).toJson())}})
                       .contains("failed"));
            ProjectData loaded;
            if (CHECK(ProjectFile::load(gapProj, &loaded, nullptr))) {
                CHECK_EQ(loaded.timeline.markers, QVector<int>({100, 115})); // 105 -> cut 100, 130 -> 115
                CHECK_EQ(loaded.timeline.markerNames.value(115), QString("After"));
            }
        }
    }

    // The brand kit's outro without sound (a logo sting, 09): its silence at the end is intended; the same file
    // without being the outro is a forgotten tail. A logo image scaled into a corner is no recording with bars.
    {
        const QString outro = Check::makeMedia(dir.filePath("outro.mp4"),
                                               {"-f", "lavfi", "-i", "color=c=yellow:s=320x180:r=25:d=3", "-f", "lavfi",
                                                "-i", "anullsrc=r=48000:cl=stereo:d=3", "-c:v", "libx264", "-pix_fmt",
                                                "yuv420p", "-c:a", "aac", "-shortest"});
        const QString logo = dir.filePath("logo.png");
        QImage img(320, 320, QImage::Format_RGB32);
        img.fill(Qt::black);
        for (int y = 100; y < 220; ++y)
            for (int x = 0; x < 320; ++x) img.setPixel(x, y, qRgb(255, 200, 0));
        img.save(logo);
        const QString branded = dir.filePath("branded.schneidi");
        run("new", {{"project", branded}, {"width", 320}, {"height", 180}, {"media", QJsonArray{media, outro, logo}}});
        run("edit", {{"project", branded},
                     {"ops", QString(R"([{"op":"place","media":"%1","at":0},{"op":"place","media":"%2","at":"4s"},
                                        {"op":"place","media":"%3","at":0,"track":"V2","duration":"4s"}])")
                                 .arg(media, outro, logo)}});
        QFile pf(branded);
        pf.open(QIODevice::ReadOnly);
        const QJsonObject saved = QJsonDocument::fromJson(pf.readAll()).object();
        pf.close();
        const int logoClip = saved["timeline"]["video"].toArray().at(1)["clips"].toArray().at(0)["id"].toInt();
        CHECK(logoClip > 0);
        run("edit", {{"project", branded},
                     {"ops", QString(R"([{"op":"transform","clips":[%1],"zoom":0.2,"x":100,"y":50}])").arg(logoClip)}});
        r = run("check", {{"source", branded}});
        CHECK(checksOf(r).contains("silence_end"));
        CHECK(!checksOf(r).contains("black_bars"));
        run("brand", {{"project", branded}, {"action", "set"}, {"global", false}, {"outro", outro}});
        r = run("check", {{"source", branded}});
        CHECK(!checksOf(r).contains("silence_end"));
    }

    // A clip far out on the timeline (frame 2^30, over a year at 25 fps; a broken or hand-written file): the sound is
    // mixed only where clips play and measured at most ExportCheck::kMaxSoundHours, said so - not a year of silence
    // mixed (endless) with its frame peaks kept (gigabytes)
    {
        const QString far = dir.filePath("far.schneidi");
        ProjectData data;
        if (CHECK(ProjectFile::load(project, &data, nullptr)) && CHECK(!data.timeline.video.isEmpty())) {
            Clip moved = data.timeline.video[0].clips.last();
            moved.id = 999;
            moved.start = 1 << 30;
            moved.linkId = 0;
            data.timeline.video[0].clips << moved;
            CHECK(ProjectFile::save(data, far, nullptr));
            QElapsedTimer t;
            t.start();
            r = run("check", {{"source", far}});
            std::printf("  clip at frame 2^30: check took %lld ms\n", t.elapsed());
            CHECK(t.elapsed() < 60000);
            CHECK(checksOf(r).contains("sound_check_limited"));
            CHECK(checksOf(r).contains("loudness")); // the sound that is there was measured
            CHECK(std::abs(r["sound"].toObject()["integrated_lufs"].toDouble() - lufs) < 0.5);
        }
        const int day = int(ExportCheck::kMaxSoundHours * 3600 * f.rate.fps());
        QVector<ExportCheck::Issue> limited;
        CHECK_EQ(ExportCheck::soundEnd(10, 10 + day, f, &limited), 10 + day);
        CHECK(limited.isEmpty());
        CHECK_EQ(ExportCheck::soundEnd(10, 1 << 30, f, &limited), 10 + day);
        if (CHECK_EQ(checks(limited), QStringList({"sound_check_limited"}))) CHECK_EQ(limited[0].from, 10 + day);
    }

    // The rendered file: the sound checks again; the gap of one frame is too short for the picture check of a file
    run("render", {{"project", project}, {"out", out}});
    r = run("check", {{"source", out}});
    CHECK_EQ(checksOf(r), QStringList({"loudness"}));
    CHECK_EQ(r["frames"].toInt(), 201);
    // A file with a long black stretch and no sound
    const QString black = Check::makeMedia(dir.filePath("black.mp4"),
                                           {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=2", "-f", "lavfi", "-i",
                                            "color=c=black:s=320x180:r=25:d=2", "-filter_complex", "[0][1]concat=n=2",
                                            "-c:v", "libx264", "-pix_fmt", "yuv420p"});
    r = run("check", {{"source", black}});
    CHECK_EQ(checksOf(r), QStringList({"no_audio", "black_file"}));
    // A slowly moving gradient (a podcast background, 04): less than the limit from picture to picture, but it drifts
    // away from where it was - not frozen; a picture that really stands still for 4 s is
    const QString drift = Check::makeMedia(dir.filePath("drift.mp4"),
                                           {"-f", "lavfi", "-i", "nullsrc=s=320x180:r=25:d=6", "-vf",
                                            "geq=lum='(X+N*0.2)*255/W':cb=128:cr=128,format=yuv420p", "-c:v",
                                            "libx264", "-qp", "0", "-pix_fmt", "yuv420p"});
    CHECK_EQ(checksOf(run("check", {{"source", drift}})), QStringList({"no_audio"}));
    const QString frozen = Check::makeMedia(dir.filePath("frozen.mp4"),
                                            {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=1", "-f", "lavfi", "-i",
                                             "color=c=gray:s=320x180:r=25:d=4", "-filter_complex", "[0][1]concat=n=2",
                                             "-c:v", "libx264", "-pix_fmt", "yuv420p"});
    CHECK_EQ(checksOf(run("check", {{"source", frozen}})), QStringList({"no_audio", "frozen"}));
    // A still image: said so, not "no picture (sound only)" and "no sound"
    const QString still = Check::makeMedia(dir.filePath("still.png"),
                                           {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=1", "-frames:v", "1"});
    CHECK_EQ(checksOf(run("check", {{"source", still}})), QStringList({"still_image"}));
    if (const QJsonArray list = r["issues"].toArray(); list.size() == 2) {
        CHECK(std::abs(list[1]["from"].toInt() - 50) <= 1);
        CHECK(std::abs(list[1]["to"].toInt() - 100) <= 1);
    }

    // --- Stutter of real files: 30 fps with frames 45-59 dropped (a jump of 16 frame durations at 44/30 s), as MP4
    // with B-frames and as MKV without; tone bursts at 0.6 s and 3.4 s for `highlights`
    const QStringList gapArgs{"-f", "lavfi", "-i", "testsrc2=s=160x90:r=30:d=5", "-f", "lavfi", "-i",
                              "aevalsrc='if(between(t,0.6,0.8)+between(t,3.4,3.6),0.5*sin(2*PI*440*t),0)':d=5:s=48000",
                              "-vf", "select='not(between(n,45,59))'", "-fps_mode", "vfr", "-pix_fmt", "yuv420p",
                              "-c:a", "aac"};
    const QString gapMp4 = Check::makeMedia(dir.filePath("gap.mp4"), gapArgs + QStringList{"-c:v", "libx264"});
    const QString gapMkv = Check::makeMedia(dir.filePath("gap.mkv"), gapArgs + QStringList{"-c:v", "libx264", "-bf", "0"});
    if (!CHECK(!gapMp4.isEmpty() && !gapMkv.isEmpty())) return Check::result();
    for (const QString& file : {gapMp4, gapMkv}) {
        const auto s = FrameGaps::scan(file);
        if (!CHECK(s.has_value())) continue;
        CHECK(std::abs(s->frameDuration - 1 / 30.0) < 1e-3);
        CHECK_EQ(s->frames, 135);
        if (CHECK_EQ(s->jumps.size(), 1)) {
            CHECK(std::abs(s->jumps[0].at - 44 / 30.0) < 2e-3);
            CHECK(std::abs(s->jumps[0].length - 16 / 30.0) < 2e-3);
            CHECK_EQ(s->jumps[0].missing, 15);
        }
        // From the disk cache the same
        FrameGaps::clearMemoryCache();
        CHECK(FrameGaps::scan(file) == s);
    }
    CHECK(FrameGaps::scan(media)->jumps.isEmpty()); // constant frame rate
    CHECK(!FrameGaps::scan(dir.filePath("black.mp4") + ".missing").has_value());
    // A file that could not be read once is not cached as "no video": readable again (same size and time), it is read
    {
        const QString flaky = dir.filePath("flaky.mp4");
        QFile real(gapMp4);
        QFile f(flaky);
        if (CHECK(real.open(QIODevice::ReadOnly) && f.open(QIODevice::WriteOnly))) {
            const QByteArray bytes = real.readAll();
            f.write(QByteArray(bytes.size(), 'x'));
            f.close();
            const QDateTime when = QFileInfo(gapMp4).lastModified();
            CHECK(f.open(QIODevice::ReadWrite) && f.setFileTime(when, QFileDevice::FileModificationTime));
            f.close();
            CHECK(!FrameGaps::scan(flaky).has_value());
            FrameGaps::clearMemoryCache();
            CHECK(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size());
            f.close();
            CHECK(f.open(QIODevice::ReadWrite) && f.setFileTime(when, QFileDevice::FileModificationTime));
            f.close();
            const auto s = FrameGaps::scan(flaky);
            CHECK(s.has_value() && s->frames == 135);
        }
    }

    // probe gaps: the dropped frames as a range of the file's frames, and as one stretch
    r = run("probe", {{"file", gapMp4}, {"gaps", true}});
    const QJsonObject gaps = r["gaps"].toObject();
    CHECK_EQ(gaps["jump_count"].toInt(), 1);
    CHECK_EQ(gaps["missing_frames"].toInt(), 15);
    if (CHECK_EQ(gaps["jumps"].toArray().size(), 1)) {
        CHECK_EQ(gaps["jumps"][0]["from"].toInt(), 45);
        CHECK_EQ(gaps["jumps"][0]["to"].toInt(), 60);
    }
    CHECK_EQ(gaps["stutter"].toArray().size(), 1);
    CHECK(!run("probe", {{"file", gapMp4}}).contains("gaps"));
    CHECK_EQ(run("probe", {{"file", media}, {"gaps", true}})["gaps"].toObject()["jump_count"].toInt(), 0);

    // highlights: the candidates over the jump carry it and their clean parts, keep_clean leaves the lag out
    r = run("highlights", {{"file", gapMp4}});
    int withStutter = 0;
    for (const QJsonValue& v : r["candidates"].toArray()) {
        if (!v.toObject().contains("stutter")) continue;
        ++withStutter;
        CHECK_EQ(v["stutter"][0]["missing_frames"].toInt(), 15);
        for (const QJsonValue& piece : v["clean"].toArray())
            CHECK(piece["to"].toInt() <= 45 || piece["from"].toInt() >= 60);
    }
    CHECK(withStutter >= 1);
    if (CHECK(r.contains("keep_clean")))
        for (const QJsonValue& piece : r["keep_clean"].toArray())
            CHECK(piece[1].toInt() <= 45 || piece[0].toInt() >= 60);

    // check: a clip over the jump warns with the clip and the frames that stand still, one beside it not
    const QString stutterProject = dir.filePath("stutter.schneidi");
    run("new", {{"project", stutterProject}, {"width", 160}, {"height", 90}, {"fps", 30}});
    run("edit", {{"project", stutterProject},
                 {"ops", QString(R"([{"op":"place","media":"%1","at":0,"in":0,"out":"2.5s"},
                                    {"op":"place","media":"%1","at":"2.5s","in":"2.5s","out":"4.4s"}])")
                             .arg(gapMp4)}});
    r = run("check", {{"source", stutterProject}, {"sound", false}});
    CHECK_EQ(checksOf(r), QStringList({"stutter"}));
    if (const QJsonArray list = r["issues"].toArray(); CHECK_EQ(list.size(), 1)) {
        CHECK(list[0]["clip"].toInt() > 0);
        CHECK(std::abs(list[0]["from"].toInt() - 45) <= 1);
        CHECK(std::abs(list[0]["to"].toInt() - 60) <= 1);
    }

    // --- A vertical short against a normal 16:9 video. Game sound: shots every second over quiet steps; music: a
    // tone without pauses from a sound file
    const QString game = Check::makeMedia(
        dir.filePath("game.mp4"),
        {"-f", "lavfi", "-i", "color=c=gray:s=270x480:r=25:d=6", "-f", "lavfi", "-i",
         "aevalsrc='0.4*sin(2*PI*700*t)*lt(mod(t\\,1)\\,0.08)+0.004*sin(2*PI*200*t)':d=6:s=48000", "-c:v", "libx264",
         "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
    const QString moving = Check::makeMedia(
        dir.filePath("moving.mp4"),
        {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=6,scroll=h=0.01", "-f", "lavfi", "-i",
         "aevalsrc='0.4*sin(2*PI*700*t)*lt(mod(t\\,1)\\,0.08)+0.004*sin(2*PI*200*t)':d=6:s=48000", "-c:v", "libx264",
         "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"});
    const QString song = Check::makeMedia(dir.filePath("song.wav"), {"-f", "lavfi", "-i", "sine=frequency=300:duration=6"});
    if (!CHECK(!game.isEmpty() && !moving.isEmpty() && !song.isEmpty())) return Check::result();
    const QString vertical = dir.filePath("vertical.schneidi"), wide = dir.filePath("wide.schneidi");
    run("new", {{"project", vertical}, {"width", 270}, {"height", 480}, {"fps", 25}});
    run("edit", {{"project", vertical},
                 {"ops", QString(R"([{"op":"place","media":"%1","at":0},
                                    {"op":"place","media":"%2","at":0,"track":"A2"},
                                    {"op":"mixer","track":"A1","volume_db":-30},
                                    {"op":"title","text":"x16","at":"2s","duration":"1s","size":30,"y":-190}])")
                             .arg(game, song)}});
    r = run("check", {{"source", vertical}});
    const QStringList found = checksOf(r);
    CHECK(found.contains("under_music"));
    CHECK(found.contains("safe_area"));
    CHECK(found.contains("slow_hook"));
    for (const QJsonValue& v : r["issues"].toArray()) {
        if (v["check"].toString() == "under_music") {
            CHECK(v["message"].toString().contains("A1"));
            CHECK(v["from"].toInt() <= 5);
            CHECK(v["to"].toInt() >= 140);
        } else if (v["check"].toString() == "safe_area") {
            CHECK_EQ(v["from"].toInt(), 50);
            CHECK(v["clip"].toInt() > 0);
        } else if (v["check"].toString() == "slow_hook") {
            CHECK_EQ(v["severity"].toString(), QString("info"));
        }
    }
    // Game sound raised, title a third up, starting with motion: none of the three
    run("edit", {{"project", vertical},
                 {"ops", QString(R"([{"op":"mixer","track":"A1","volume_db":0},
                                    {"op":"mixer","track":"A2","volume_db":-6},
                                    {"op":"place","media":"%1","at":0,"track":"V1","in":0,"out":"1.5s"}])")
                             .arg(moving)}});
    const QJsonObject titles = run("info", {{"project", vertical}});
    for (const QJsonValue& t : titles["timeline"]["tracks"].toArray())
        for (const QJsonValue& c : t["clips"].toArray())
            if (c["kind"].toString() == "title")
                run("edit", {{"project", vertical},
                             {"ops", QString(R"([{"op":"title","clip":%1,"y":60}])").arg(c["id"].toInt())}});
    for (const QString& c : checksOf(run("check", {{"source", vertical}})))
        CHECK(c != "under_music" && c != "safe_area" && c != "slow_hook");

    // The same material in a normal 16:9 project, the title as a lower third: no new findings
    run("new", {{"project", wide}, {"width", 320}, {"height", 180}, {"fps", 25}});
    run("edit", {{"project", wide},
                 {"ops", QString(R"([{"op":"place","media":"%1","at":0},
                                    {"op":"place","media":"%2","at":0,"track":"A2"},
                                    {"op":"mixer","track":"A2","volume_db":-6},
                                    {"op":"title","text":"Name","at":"1s","duration":"2s","size":20,"y":-70}])")
                             .arg(moving, song)}});
    for (const QString& c : checksOf(run("check", {{"source", wide}})))
        CHECK(c != "under_music" && c != "safe_area" && c != "subtitle_safe_area" && c != "slow_hook" && c != "stutter");

    // A 9:16 timeline of its own in that 16:9 project: `check` looks at it as a vertical video (what the apps
    // cover), the 16:9 edit next to it stays without those findings
    run("edit", {{"project", wide},
                 {"ops", QString(R"([{"op":"new_timeline","name":"Short","width":270,"height":480},
                                    {"op":"place","media":"%1","at":0},
                                    {"op":"title","text":"x16","at":"2s","duration":"1s","size":30,"y":-190}])")
                             .arg(game)}});
    CHECK(checksOf(run("check", {{"source", wide}, {"timeline", "Short"}, {"sound", false}})).contains("safe_area"));
    for (const QString& c : checksOf(run("check", {{"source", wide}, {"timeline", "Timeline 1"}, {"sound", false}})))
        CHECK(c != "safe_area");

    // --- CLI `check` finding `bars`: ready-to-run fix (reframe) and alternative (transform fit:'blur')
    {
        const QString barsProj = dir.filePath("bars.schneidi");
        const QString barsAlt = dir.filePath("bars_alt.schneidi");
        run("new", {{"project", barsProj}, {"width", 270}, {"height", 480}, {"fps", 25}, {"media", QJsonArray{moving}}});
        run("edit", {{"project", barsProj},
                     {"ops", QString(R"([{"op":"place","media":"%1","at":0,"in":0,"out":"2s"},
                                        {"op":"place","media":"%1","at":"2s","in":"2s","out":"4s"}])")
                                 .arg(moving)}});
        QFile::copy(barsProj, barsAlt);
        const QJsonObject checkRes = run("check", {{"source", barsProj}, {"sound", false}});
        QJsonObject barsIssue;
        for (const QJsonValue& v : checkRes["issues"].toArray())
            if (v["check"].toString() == "bars") barsIssue = v.toObject();
        if (CHECK(!barsIssue.isEmpty())) {
            CHECK_EQ(barsIssue["severity"].toString(), QString("warning"));
            CHECK(barsIssue["message"].toString().contains("moving.mp4"));
            CHECK(barsIssue["message"].toString().contains("16:9"));
            CHECK(barsIssue["message"].toString().contains("9:16"));
            const QJsonObject fixOp = barsIssue["fix"].toObject();
            const QJsonObject altOp = barsIssue["alternative"].toObject();
            CHECK_EQ(fixOp["op"].toString(), QString("reframe"));
            CHECK_EQ(fixOp["clips"].toArray().size(), 2);
            CHECK_EQ(altOp["op"].toString(), QString("transform"));
            CHECK_EQ(altOp["fit"].toString(), QString("blur"));
            CHECK_EQ(altOp["clips"].toArray(), fixOp["clips"].toArray());
            // Applying fix (reframe) resolves `bars`
            CHECK(!run("edit", {{"project", barsProj}, {"ops", QString::fromUtf8(QJsonDocument(QJsonArray{fixOp}).toJson())}})
                       .contains("failed"));
            CHECK(!checksOf(run("check", {{"source", barsProj}, {"sound", false}})).contains("bars"));
            // Applying alternative (transform fit:'blur') also resolves `bars`
            CHECK(!run("edit", {{"project", barsAlt}, {"ops", QString::fromUtf8(QJsonDocument(QJsonArray{altOp}).toJson())}})
                       .contains("failed"));
            CHECK(!checksOf(run("check", {{"source", barsAlt}, {"sound", false}})).contains("bars"));
        }

        // ---- Impact hints on real files: a small figure that moves to and fro, with one burst at 2.4-2.8 s
        const QString mover = Check::makeMedia(
            dir.filePath("mover.mp4"),
            {"-f", "lavfi", "-i", "color=c=0x404040:s=270x480:r=25:d=5", "-f", "lavfi", "-i",
             "testsrc2=s=80x140:r=25:d=5", "-f", "lavfi", "-i", "testsrc2=s=200x200:r=25:d=5", "-filter_complex",
             "[0][1]overlay=x='95+12*sin(9*t)':y=170[a];[a][2]overlay=x='35+30*sin(40*t)':y=60:"
             "enable='between(t,2.4,2.8)'",
             "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        const QString still = Check::makeMedia(dir.filePath("still.mp4"), {"-f", "lavfi", "-i",
                                                                          "color=c=gray:s=270x480:r=25:d=2", "-c:v",
                                                                          "libx264", "-pix_fmt", "yuv420p"});

        // MotionScan: where and when it moves
        const auto scan = MotionScan::scan(mover, 0, 5);
        if (CHECK(scan.has_value())) {
            CHECK_EQ(scan->source, QSize(270, 480));
            const QRectF box = scan->figure(0, 2);
            // the figure is at x 83..187, y 170..310 of 270x480
            CHECK(std::abs(box.left() - 83.0 / 270) < 0.08 && std::abs(box.right() - 187.0 / 270) < 0.08);
            CHECK(std::abs(box.top() - 170.0 / 480) < 0.06 && std::abs(box.bottom() - 310.0 / 480) < 0.06);
            const int peak = int(std::max_element(scan->moving.begin(), scan->moving.end()) - scan->moving.begin());
            const double at = scan->from + peak * scan->step;
            CHECK(at >= 2.35 && at <= 2.95);
            const auto again = MotionScan::scan(mover, 0, 5); // from the cache
            CHECK(again && again->figure(0, 2) == box && again->moving.size() == scan->moving.size());
        }
        // A rotated phone video: the box is in displayed coordinates (turned like the pictures). The figure is off
        // the middle, so a box left unturned or turned the wrong way is caught
        const QString corner = Check::makeMedia(
            dir.filePath("corner.mp4"), {"-f", "lavfi", "-i", "color=c=0x404040:s=270x480:r=25:d=2", "-f", "lavfi", "-i",
                                         "testsrc2=s=80x100:r=25:d=2", "-filter_complex",
                                         "overlay=x='30+12*sin(9*t)':y=40", "-c:v", "libx264", "-pix_fmt", "yuv420p"});
        // the figure is at x 18..122, y 40..140 of 270x480. -display_rotation counts counter-clockwise: 90 takes
        // (x, y) to (y, 270 - x), 270 to (480 - y, x)
        for (const auto& [turn, want] : {std::pair{90, QRectF(40.0 / 480, 148.0 / 270, 100.0 / 480, 104.0 / 270)},
                                         std::pair{270, QRectF(340.0 / 480, 18.0 / 270, 100.0 / 480, 104.0 / 270)}}) {
            const QString turnedFile =
                Check::makeMedia(dir.filePath(QString("corner%1.mp4").arg(turn)),
                                 {"-display_rotation:v:0", QString::number(turn), "-i", corner, "-c", "copy"});
            const auto t = MotionScan::scan(turnedFile, 0, 2);
            if (!CHECK(t.has_value())) continue;
            CHECK_EQ(t->source, QSize(480, 270));
            const QRectF box = t->figure(0, 2);
            CHECK(std::abs(box.left() - want.left()) < 0.06 && std::abs(box.right() - want.right()) < 0.06);
            CHECK(std::abs(box.top() - want.top()) < 0.08 && std::abs(box.bottom() - want.bottom()) < 0.08);
        }
        // A canceled check does not wait for the movement scan it started: no file is looked at to its end
        {
            const auto scanned = [] {
                return QDir(AppPaths::writable(QStandardPaths::CacheLocation) + "/motion").entryList(QDir::Files).size();
            };
            const QString project = dir.filePath("canceled.schneidi");
            QFile::remove(project);
            QJsonArray files;
            for (int i = 0; i < 3; ++i) { // new files: nothing of them in the cache
                const QString file = dir.filePath(QString("canceled%1.mp4").arg(i));
                if (CHECK(QFile::copy(mover, file))) files << file;
            }
            run("new", {{"project", project}, {"width", 270}, {"height", 480}, {"fps", 25}, {"media", files}});
            QJsonArray places;
            for (int i = 0; i < files.size(); ++i) places << QJsonObject{{"op", "place"}, {"media", files[i]}, {"at", i * 125}};
            CHECK(!run("edit", {{"project", project}, {"ops", QString::fromUtf8(QJsonDocument(places).toJson())}}).contains("failed"));
            const auto before = scanned();
            const std::atomic<bool> stop{true};
            QString code;
            try {
                const Cli::detail::CancelScope scope(&stop);
                Cli::Context ctx;
                const Cli::Command* cmd = Cli::find("check");
                cmd->run(Cli::normalize(*cmd, {{"source", project}, {"sound", false}}), ctx);
            } catch (const Cli::Error& e) {
                code = e.code;
            }
            CHECK_EQ(code, QString("CANCELED"));
            CHECK_EQ(scanned(), before);
            run("check", {{"source", project}, {"sound", false}}); // not canceled: looked at
            CHECK_EQ(scanned(), before + files.size());
        }
        const auto none = MotionScan::scan(still, 0, 2);
        CHECK(none && none->figure(0, 2).isEmpty());
        CHECK(!MotionScan::scan(mover, 0, MotionScan::kMaxSeconds + 1));
        CHECK(!MotionScan::scan(dir.filePath("missing.mp4"), 0, 2));

        // `check` hands the hints out, apart from the findings; hints:false leaves them out
        const QString hinted = dir.filePath("hinted.schneidi");
        run("new", {{"project", hinted}, {"width", 270}, {"height", 480}, {"fps", 25}, {"media", QJsonArray{mover}}});
        QStringList places;
        for (int i = 0; i < 5; ++i)
            places << QString(R"({"op":"place","media":"%1","at":"%2s","in":"%2s","out":"%3s"})").arg(mover).arg(i).arg(i + 1);
        CHECK(!run("edit", {{"project", hinted}, {"ops", "[" + places.join(',') + "]"}}).contains("failed"));
        const QJsonObject res = run("check", {{"source", hinted}});
        QStringList named;
        QJsonArray ops;
        for (const QJsonValue& v : res["hints"].toArray()) {
            named << v["check"].toString();
            CHECK_EQ(v["severity"].toString(), QString("info"));
            for (const QJsonValue& op : v["ops"].toArray()) ops << op;
        }
        CHECK(named.contains("framing_same"));
        CHECK(named.contains("action_silent"));
        CHECK(!checksOf(res).contains("framing_same"));
        CHECK(!run("check", {{"source", hinted}, {"hints", false}}).contains("hints"));
        CHECK_EQ(ops.size(), 2);
        CHECK(!run("edit", {{"project", hinted}, {"ops", QString::fromUtf8(QJsonDocument(ops).toJson())}}).contains("failed"));
    }

    return Check::result();
}
