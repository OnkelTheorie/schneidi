// SPDX-License-Identifier: AGPL-3.0-only
// Test Audio: normalizing (editor logic and peak level measurement), master limiter and level meter in the render,
// limiter settings in the project file. Test media are created with ffmpeg.
#include "check.h"

#include "core/Editor.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/ClipFormat.h"
#include "engine/audio/Mixer.h"

#include <QApplication>
#include <QTemporaryDir>
#include <QUndoStack>
#include <clocale>
#include <climits>
#include <cmath>

namespace {

Clip mk(int id, const QString& path, int start, int in, int out, int link = 0)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = in;
    c.out = out;
    c.linkId = link;
    return c;
}

bool near(double a, double b, double tol) { return std::abs(a - b) <= tol; }

// Both channels of the mix of frames [from, to] as the export renders it
std::pair<std::vector<float>, std::vector<float>> mix(const Timeline& tl, int from, int to)
{
    Audio::Mixer mixer(tl, ProjectFormat{}.rate);
    const int64_t a = mixer.frameStart(from), b = mixer.frameStart(to + 1);
    std::vector<float> l(static_cast<size_t>(b - a)), r(static_cast<size_t>(b - a));
    float* planes[] = {l.data(), r.data()};
    mixer.render(a, int(b - a), planes);
    return {l, r};
}

// Peak level (dBFS) of the mixed audio of the timeline over frames [from, to]
double renderPeak(const Timeline& tl, int from, int to)
{
    const auto [l, r] = mix(tl, from, to);
    float peak = 0.f;
    for (const auto* ch : {&l, &r})
        for (const float v : *ch) peak = std::max(peak, std::abs(v));
    return peak > 1e-10f ? 20 * std::log10(peak) : -200;
}

// First sample (from frame 0) above 0.2 in the mixed audio, -1 = none
long firstClick(const Timeline& tl, int frames)
{
    const auto [l, r] = mix(tl, 0, frames - 1);
    for (size_t i = 0; i < l.size(); ++i)
        if (std::abs(l[i]) > 0.2f) return long(i);
    return -1;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("audio");

    // --- Normalizing: editor logic (measured peaks are given)
    {
        Project p;
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia({"/x/a.mp4", "a.mp4", 1000, true, true, false});
        p.addMedia({"/x/m.wav", "m.wav", 1000, false, true, false});
        p.edit("setup", [](Timeline& tl) {
            TimelineOps::ensureTracks(tl, TrackKind::Audio, 3);
            tl.video[0].clips = {mk(1, "/x/a.mp4", 0, 0, 99, 1)};
            tl.audio[0].clips = {mk(11, "/x/a.mp4", 0, 0, 99, 1), mk(12, "/x/m.wav", 100, 0, 99)};
            tl.audio[1].clips = {mk(21, "/x/m.wav", 0, 0, 99)};
            tl.audio[2].clips = {mk(31, "/x/m.wav", 0, 0, 99)};
            tl.audio[2].locked = true;
        });
        auto vol = [&](int id) { return TimelineOps::findClip(p.timeline(), id)->volumeDb; };

        // Selection: video clip brings its audio along, locked track does not
        sel.set({1, 12, 31});
        CHECK_EQ(ed.selectedAudioClips(), (QVector<int>{11, 12}));

        // Independent: each clip to -9 dBFS
        const int before = p.undoStack()->index();
        ed.normalizeAudio({{11, -3.0}, {12, -20.0}, {21, -200.0}, {31, -6.0}, {1, -1.0}}, -9.0, false);
        CHECK_EQ(p.undoStack()->index(), before + 1);
        CHECK(near(vol(11), -6.0, 1e-9) && near(vol(12), 11.0, 1e-9));
        CHECK(vol(21) == 0.0 && vol(31) == 0.0); // silent/locked ones stay
        CHECK(TimelineOps::findClip(p.timeline(), 1)->volumeDb == 0.0); // video is not touched
        p.undoStack()->undo();
        CHECK(vol(11) == 0.0 && vol(12) == 0.0);

        // Relative: all by the same amount, the loudest hits the target
        ed.normalizeAudio({{11, -3.0}, {12, -20.0}}, -9.0, true);
        CHECK(near(vol(11), -6.0, 1e-9) && near(vol(12), -6.0, 1e-9));
        // Limit to +12 dB
        ed.normalizeAudio({{12, -40.0}}, -1.0, false);
        CHECK_EQ(vol(12), kMaxVolumeDb);

        // Volume keyframes: curve shifted, highest point = new value
        ed.modifyClips({21}, "k", [](Clip& c) {
            Keys::setKey(c, AnimParam::Volume, 0, -30);
            Keys::setKey(c, AnimParam::Volume, 50, -10);
        });
        ed.normalizeAudio({{21, -2.0}}, -6.0, false);
        const Clip* k = TimelineOps::findClip(p.timeline(), 21);
        CHECK(near(Keys::valueAt(*k, AnimParam::Volume, 0), -24.0, 1e-9)
              && near(Keys::valueAt(*k, AnimParam::Volume, 50), -4.0, 1e-9));

        // Nothing to do: no undo step
        const int n = p.undoStack()->index();
        ed.normalizeAudio({{21, -200.0}, {31, -3.0}}, -9.0, false);
        ed.normalizeAudio({}, -9.0, true);
        CHECK_EQ(p.undoStack()->index(), n);
    }

    // --- Limiter settings in the project file
    {
        ProjectData d;
        TimelineOps::ensureTracks(d.timeline, TrackKind::Audio, 1);
        d.timeline.masterLimiter = true;
        d.timeline.masterLimiterDb = -0.3;
        ProjectData back;
        QString err;
        CHECK(ProjectFile::fromJson(ProjectFile::toJson(d, "/x/p.schneidi"), "/x/p.schneidi", &back, &err));
        CHECK(back.timeline.masterLimiter && near(back.timeline.masterLimiterDb, -0.3, 1e-9));
        // old file: off, -1 dBFS
        CHECK(ProjectFile::fromJson(R"({"app":"schneidi","version":1,"media":[],"timeline":{"video":[],"audio":[]}})",
                                    "/x/p.schneidi", &back, &err));
        CHECK(!back.timeline.masterLimiter && back.timeline.masterLimiterDb == kDefaultLimiterDb);
    }

    // --- Fine position (sub-frame): moving in 1/100 frame, carry-over, project file
    {
        Clip c = mk(1, "/x/m.wav", 10, 0, 49);
        TimelineOps::shiftFine(c, 150);
        CHECK(c.start == 11 && c.subframe == 50);
        TimelineOps::shiftFine(c, -60);
        CHECK(c.start == 10 && c.subframe == 90);
        TimelineOps::shiftFine(c, -5000); // not before 0
        CHECK(c.start == 0 && c.subframe == 0);
        c.start = 30000000; // start * 100 exceeds a signed 32-bit integer
        TimelineOps::shiftFine(c, 1);
        CHECK(c.start == 30000000 && c.subframe == 1);
        TimelineOps::shiftFine(c, -2);
        CHECK(c.start == 29999999 && c.subframe == 99);
        c.start = INT_MAX;
        c.subframe = 99;
        TimelineOps::shiftFine(c, 1);
        CHECK(c.start == INT_MAX && c.subframe == 99);

        Project p;
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia({"/x/m.wav", "m.wav", 1000, false, true, false});
        p.edit("setup", [](Timeline& tl) {
            TimelineOps::ensureTracks(tl, TrackKind::Audio, 1);
            tl.audio[0].clips = {mk(1, "/x/m.wav", 10, 0, 49)};
        });
        ed.moveClipsFine({1}, 230, TrackKind::Audio, 0);
        const Clip* moved = TimelineOps::findClip(p.timeline(), 1);
        CHECK(moved && moved->start == 12 && moved->subframe == 30);
        ed.moveClipsFine({1}, 100, TrackKind::Audio, 0); // whole frames: fine position stays
        moved = TimelineOps::findClip(p.timeline(), 1);
        CHECK(moved && moved->start == 13 && moved->subframe == 30);
        p.undoStack()->undo();
        p.undoStack()->undo();
        moved = TimelineOps::findClip(p.timeline(), 1);
        CHECK(moved && moved->start == 10 && moved->subframe == 0);

        // Two clips of different subframes moved together: each lands exactly half a frame later
        // (one shared whole-frame delta put one of them a frame off)
        p.edit("two", [](Timeline& tl) {
            TimelineOps::ensureTracks(tl, TrackKind::Audio, 2);
            Clip b = mk(2, "/x/m.wav", 20, 0, 49);
            b.subframe = 60;
            tl.audio[1].clips = {b};
        });
        ed.moveClipsFine({1, 2}, 50, TrackKind::Audio, 0);
        const Clip* a = TimelineOps::findClip(p.timeline(), 1);
        const Clip* b = TimelineOps::findClip(p.timeline(), 2);
        CHECK(a && a->start == 10 && a->subframe == 50);
        CHECK(b && b->start == 21 && b->subframe == 10);
        ed.moveClipsFine({2, 1}, 50, TrackKind::Audio, 0);
        a = TimelineOps::findClip(p.timeline(), 1);
        b = TimelineOps::findClip(p.timeline(), 2);
        CHECK(a && a->start == 11 && a->subframe == 0);
        CHECK(b && b->start == 21 && b->subframe == 60);

        p.edit("long timeline", [](Timeline& tl) {
            tl.audio[0].clips = {mk(1, "/x/m.wav", 30000000, 0, 49)};
            tl.audio[1].clips.clear();
        });
        ed.moveClipsFine({1}, 1, TrackKind::Audio, 0);
        moved = TimelineOps::findClip(p.timeline(), 1);
        CHECK(moved && moved->start == 30000000 && moved->subframe == 1);
        ed.moveClipsFine({1}, -2, TrackKind::Audio, 0);
        moved = TimelineOps::findClip(p.timeline(), 1);
        CHECK(moved && moved->start == 29999999 && moved->subframe == 99);

        ProjectData d;
        TimelineOps::ensureTracks(d.timeline, TrackKind::Audio, 1);
        Clip f = mk(1, "/x/m.wav", 10, 0, 49);
        f.subframe = 37;
        d.timeline.audio[0].clips << f;
        ProjectData back;
        QString err;
        CHECK(ProjectFile::fromJson(ProjectFile::toJson(d, "/x/p.schneidi"), "/x/p.schneidi", &back, &err));
        CHECK(back.timeline.audio.size() == 1 && back.timeline.audio[0].clips.size() == 1
              && back.timeline.audio[0].clips[0].subframe == 37);
    }

    // --- With real media (ffmpeg)
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    // 4 s stereo sine: 0-2 s amplitude 0.1 (-20 dBFS), 2-4 s 0.5 (-6.02 dBFS)
    const QString tone = Check::makeMedia(tmp.filePath("ton.wav"),
                                          {"-f", "lavfi", "-i",
                                           "aevalsrc=if(lt(t\\,2)\\,0.1\\,0.5)*sin(2*PI*440*t)|if(lt(t\\,2)\\,0.1\\,0.5)*sin(2*PI*440*t):s=48000:d=4",
                                           "-c:a", "pcm_f32le"});
    if (!CHECK(!tone.isEmpty())) return Check::result();
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    const ProjectFormat fmt; // 25 fps

    const double loud = 20 * std::log10(0.5), quiet = -20.0;
    auto peak = AudioAnalysis::clipPeakDb(fmt, mk(1, tone, 0, 0, 99));
    CHECK(peak && near(*peak, loud, 0.1));
    peak = AudioAnalysis::clipPeakDb(fmt, mk(1, tone, 0, 0, 45)); // only the quiet part (in/out counts)
    CHECK(peak && near(*peak, quiet, 0.1));
    Clip fast = mk(1, tone, 0, 0, 49); // double speed: clip frames 0-49 = whole file
    fast.speed = 2.0;
    peak = AudioAnalysis::clipPeakDb(fmt, fast);
    // Keeping pitch (default) converts and overshoots slightly (~0.4 dB) - that is how it sounds in the timeline too
    if (!CHECK(peak && near(*peak, loud, 0.6))) std::printf("       2x: %.2f\n", peak ? *peak : -999.0);
    Clip frozen = mk(1, tone, 0, 0, 49);
    frozen.freeze = true;
    CHECK(!AudioAnalysis::clipPeakDb(fmt, frozen));
    CHECK(!AudioAnalysis::clipPeakDb(fmt, mk(1, tmp.filePath("fehlt.wav"), 0, 0, 49)));
    int calls = 0; // cancel
    CHECK(!AudioAnalysis::clipPeakDb(fmt, mk(1, tone, 0, 0, 99), [&](double) { return ++calls < 2; }));

    // Render: clip +12 dB on the loud part = about +6 dBFS (not clipped at 0), the limiter holds the ceiling
    {
        {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            Clip c = mk(1, tone, 0, 50, 99);
            c.volumeDb = 12;
            tl.audio[0].clips << c;
            const double open = renderPeak(tl, 10, 40);
            CHECK(near(open, loud + 12, 0.3));
            tl.masterLimiter = true;
            tl.masterLimiterDb = -1.0;
            const double limited = renderPeak(tl, 10, 40);
            if (!CHECK(limited <= -0.9 && limited > -3.0)) std::printf("       Limiter: %.2f dBFS\n", limited);
            // Quiet audio stays unchanged (limiter does not raise)
            tl.audio[0].clips[0].volumeDb = -10;
            CHECK(near(renderPeak(tl, 10, 40), loud - 10, 0.3));
        }
    }

    // Fine position (sub-frame): audio later by 1/100 frames, also across section boundaries (fade in)
    {
        // Click 4 ms before 0.2 s (frame 5): with 0.5 frames (20 ms) delay it lands behind the boundary
        const QString click = Check::makeMedia(tmp.filePath("klick.wav"),
                                               {"-f", "lavfi", "-i",
                                                "aevalsrc=if(between(t\\,0.196\\,0.1965)\\,0.8\\,0)|if(between(t\\,0.196\\,0.1965)\\,0.8\\,0):s=48000:d=2",
                                                "-c:a", "pcm_f32le"});
        if (CHECK(!click.isEmpty())) {
            Timeline tl;
            tl.video.resize(1);
            tl.audio.resize(1);
            tl.audio[0].clips << mk(1, click, 10, 0, 40);
            const long base = firstClick(tl, 30);
            if (!CHECK(base > 0 && std::abs(base - (10 * 1920 + 9408)) < 48)) std::printf("       Klick: %ld\n", base);
            tl.audio[0].clips[0].subframe = 50;
            const long half = firstClick(tl, 30);
            if (!CHECK(half - base == 960)) std::printf("       Sub-Frame 50: %ld (ohne %ld)\n", half, base);
            tl.audio[0].clips[0].transIn = 5; // section fade in [10, 15), click falls behind it
            const long faded = firstClick(tl, 30);
            if (!CHECK(faded - base == 960)) std::printf("       mit Einblenden: %ld (ohne %ld)\n", faded, base);
        }
    }
    return Check::result();
}
