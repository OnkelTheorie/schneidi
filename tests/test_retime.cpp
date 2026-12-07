// SPDX-License-Identifier: AGPL-3.0-only
// Test speed ramps (DaVinci Retime Controls): RetimeMap (hard, soft, reversed, inversion), Keys::rescaleHandles /
// onePerFrame / shiftWithIn, editor edits with ripple/partners/keyframes/undo, project file, rendered frames and sound
// (which source picture is shown).
#include "render_check.h"
#include "timeline_guard.h"

#include "core/Editor.h"
#include "core/GradeWindows.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Retime.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/ClipFormat.h"
#include "engine/audio/Mixer.h"

#include <QApplication>
#include <QImage>
#include <QTemporaryDir>
#include <QUndoStack>
#include <clocale>
#include <cmath>
#include <cstring>
#include <utility>

namespace {

bool close(double a, double b, double eps = 1e-6) { return std::abs(a - b) < eps; }

MediaInfo media(const QString& path, int length, bool video = true, bool audio = true)
{
    MediaInfo m;
    m.path = path;
    m.name = QFileInfo(path).fileName();
    m.length = length;
    m.hasVideo = video;
    m.hasAudio = audio;
    return m;
}

const Clip* clipOn(const Timeline& tl, TrackKind kind, int track, int index)
{
    const auto& tracks = tl.tracks(kind);
    if (track >= tracks.size() || index >= tracks[track].clips.size()) return nullptr;
    return &tracks[track].clips[index];
}

void testMap()
{
    Clip c;
    c.speed = 0.5;
    {
        const RetimeMap m(c, 100);
        CHECK(close(m.sourceAt(10), 5));
        CHECK(close(m.materialAt(5), 10));
        CHECK_EQ(m.length(), 200);
        CHECK_EQ(c.retimedLength(100), 200);
    }
    // hard speed point: normal up to source 50, twice as fast afterwards
    c.speed = 1.0;
    c.ramp = {SpeedPoint{50, 2.0, 0}};
    {
        const RetimeMap m(c, 100);
        CHECK(close(m.sourceAt(40), 40));
        CHECK(close(m.sourceAt(60), 70));
        CHECK(close(m.speedAt(60), 2.0));
        CHECK_EQ(m.length(), 75);
        CHECK_EQ(c.retimedLength(100), 75);
        CHECK_EQ(m.pointMaterial().size(), 1);
        CHECK(close(m.pointMaterial()[0], 50));
    }
    // soft transition over 10 frames: same outside, continuous and invertible inside
    c.ramp[0].smooth = 10;
    {
        const RetimeMap m(c, 100);
        CHECK(close(m.sourceAt(45), 45));
        CHECK(close(m.sourceAt(55), 60));
        CHECK(close(m.sourceAt(70), 90));
        CHECK(close(m.sourceAt(50), 51.25)); // 45 + 5 + (2 − 1) · 25 / 20
        CHECK(close(m.speedAt(50), 1.5));
        for (double x : {0.0, 44.5, 46.0, 50.0, 53.3, 55.0, 70.0})
            CHECK(close(m.materialAt(m.sourceAt(x)), x, 1e-6));
        CHECK_EQ(m.length(), 75);
    }
    // too long a transition is limited to the neighboring sections (no overlap)
    c.ramp = {SpeedPoint{20, 2.0, 100}, SpeedPoint{40, 1.0, 100}};
    {
        const RetimeMap m(c, 100);
        double prev = -1;
        for (int x = 0; x < m.length(); ++x) {
            const double s = m.sourceAt(x);
            CHECK(s > prev);
            prev = s;
        }
        CHECK(close(m.sourceAt(90), 100 - (m.length() - 90) * 1.0, 1.0));
    }
    // reversed: file frame mirrored
    c.ramp = {SpeedPoint{50, 2.0, 0}};
    c.reverse = true;
    {
        const RetimeMap m(c, 100);
        CHECK(close(m.fileFrameAt(0), 99));
        CHECK(close(m.fileFrameAt(60), 99 - 70));
        CHECK(close(m.materialAtFile(29), 60));
    }
    // Tidy up: sorted, outside/too close discarded, speed limited
    QVector<SpeedPoint> r{{80, 3, 0}, {10, 0, -5}, {10.5, 2, 0}, {150, 2, 0}, {-3, 2, 0}};
    Retime::normalize(r, 100);
    CHECK_EQ(r.size(), 2);
    CHECK(close(r[0].source, 10) && close(r[0].speed, 1.0) && r[0].smooth == 0);
    CHECK(close(r[1].source, 80) && close(r[1].speed, 3));

}

void testEditor()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();
    p.addMedia(media("/x/a.mp4", 100));
    p.addMedia(media("/x/b.mp4", 100));
    ed.addMediaAt({"/x/a.mp4"}, 0);
    ed.addMediaAt({"/x/b.mp4"}, 100);
    CHECK_EQ(Check::dump(p.timeline()), QString("V1: a[0-100|0-99] b[100-200|0-99]  V2:  A1: a[0-100|0-99] b[100-200|0-99]  A2:"));
    const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
    CHECK(ed.canRetime(v));
    // Keyframe at source position 80
    ed.modifyClips({v}, "key", [](Clip& c) { c.keys[AnimParam::Opacity] = {Keyframe{80, 0.5}}; });

    // Add point: length stays, partner (audio) gets the same point
    const int steps = undo->count();
    ed.addSpeedPoint(v, 50);
    CHECK_EQ(undo->count(), steps + 1);
    const Clip* cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    const Clip* ca = clipOn(p.timeline(), TrackKind::Audio, 0, 0);
    CHECK(cv->ramp.size() == 1 && close(cv->ramp[0].source, 50) && close(cv->ramp[0].speed, 1.0));
    CHECK(ca->ramp == cv->ramp);
    CHECK_EQ(cv->length(), 100);
    ed.addSpeedPoint(v, 50); // same point: nothing
    CHECK_EQ(undo->count(), steps + 1);

    // Double the speed of the second section: clip 75 long, b moves up, keyframe stays at its source position
    ed.setSegmentSpeed(v, 1, 2.0);
    CHECK_EQ(Check::dump(p.timeline()), QString("V1: a[0-75|0-74] b[75-175|0-99]  V2:  A1: a[0-75|0-74] b[75-175|0-99]  A2:"));
    cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK_EQ(cv->keys.value(AnimParam::Opacity).value(0).frame, 65); // 50 + 30 / 2

    // Point 10 frames to the right: before it speed 1 continues -> source 60, length 60 + 40 / 2 = 80
    ed.moveSpeedPoint(v, 0, 10);
    cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK(close(cv->ramp[0].source, 60));
    CHECK_EQ(cv->length(), 80);
    CHECK_EQ(clipOn(p.timeline(), TrackKind::Video, 0, 1)->start, 80);

    // Soft transition does not change the length (centered around the point)
    ed.setSpeedPointSmooth(v, 0, 12);
    cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK_EQ(cv->ramp[0].smooth, 12);
    CHECK_EQ(cv->length(), 80);

    // Trimming: material reaches up to the file end (length of the ramp)
    CHECK_EQ(cv->retimedLength(100), 80);

    // Remove: normal length again
    ed.removeSpeedPoint(v, 0);
    cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK(cv->ramp.isEmpty());
    CHECK_EQ(cv->length(), 100);

    // Undo chain back to before the point
    while (undo->index() > steps) undo->undo();
    CHECK_EQ(Check::dump(p.timeline()), QString("V1: a[0-100|0-99] b[100-200|0-99]  V2:  A1: a[0-100|0-99] b[100-200|0-99]  A2:"));
    CHECK(clipOn(p.timeline(), TrackKind::Video, 0, 0)->ramp.isEmpty());
    undo->redo();
    undo->redo();
    CHECK_EQ(clipOn(p.timeline(), TrackKind::Video, 0, 0)->length(), 75);

    // Constant speed (Change Clip Speed) replaces the ramp; length from the source span
    ed.setClipSpeed({v}, Editor::Retime{1.0, false, false, true}, true);
    cv = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK(cv->ramp.isEmpty());
    CHECK_EQ(cv->length(), 100);

    // Freeze frame/title: no ramp
    ed.setClipSpeed({v}, Editor::Retime{1.0, false, true, true}, true);
    CHECK(!ed.canRetime(v));
}

void testProjectFile()
{
    Project p;
    TimelineGuard guard_p{p};
    p.addMedia(media("/x/a.mp4", 100));
    Selection sel;
    Editor ed(&p, &sel);
    ed.addMediaAt({"/x/a.mp4"}, 0);
    const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
    ed.addSpeedPoint(v, 30);
    ed.setSegmentSpeed(v, 1, 0.5);
    ed.setSpeedPointSmooth(v, 0, 8);
    const ProjectData d = p.data();
    const QByteArray json = ProjectFile::toJson(d, "/x/p.schneidi");
    ProjectData back;
    QString err;
    CHECK(ProjectFile::fromJson(json, "/x/p.schneidi", &back, &err));
    CHECK_EQ(ProjectFile::toJson(back, "/x/p.schneidi"), json);
    const Clip* c = clipOn(back.timeline, TrackKind::Video, 0, 0);
    CHECK(c && c->ramp.size() == 1 && c->ramp[0].smooth == 8 && close(c->ramp[0].speed, 0.5));
}

// ---- Rendering: brightness encodes the source frame number ----

int frameAt(const Timeline& tl, const ProjectFormat& fmt, int pos)
{
    const QImage img = Check::renderFrame(tl, fmt, pos);
    if (img.isNull()) return -1;
    const int g = qGreen(img.pixel(img.width() / 2, img.height() / 2));
    return int(std::lround(g / 2.0)); // source: gray = 2 * frame
}

// The mix of `tl` frame by frame: left channel of frames [0, frames)
std::vector<std::vector<float>> soundFrames(const Timeline& tl, int frames)
{
    Audio::Mixer mixer(tl, FrameRate{25, 1});
    std::vector<std::vector<float>> out;
    for (int f = 0; f < frames; ++f) {
        const int64_t a = mixer.frameStart(f), b = mixer.frameStart(f + 1);
        std::vector<float> l(static_cast<size_t>(b - a)), r(static_cast<size_t>(b - a));
        float* planes[] = {l.data(), r.data()};
        mixer.render(a, int(b - a), planes);
        out.push_back(std::move(l));
    }
    return out;
}

// A clip alone on an audio track from frame 0
Timeline soundOf(const Clip& c)
{
    Timeline tl;
    tl.masterLimiter = false;
    tl.audio.resize(1);
    Clip at = c;
    at.start = 0;
    tl.audio[0].clips << at;
    return tl;
}

// Reversed at 100 %: audio stays in sync with the picture (beep in file frame 100 of 200 -> material frame ~98.5),
// also with "keep pitch" (Rubberband would only contribute its delay of ~3 frames)
void testReverseAudioSync(const QString& dir)
{
    const QString file = Check::makeMedia(dir + "/beep.mov",
                                          {"-f", "lavfi", "-i", "aevalsrc='if(between(t,4,4.04),sin(2*PI*1000*t),0)':s=48000:d=8",
                                           "-c:a", "pcm_s16le"});
    if (!CHECK(!file.isEmpty())) return;
    auto loudest = [&](const Clip& c) {
        const auto frames = soundFrames(soundOf(c), c.out + 1);
        int best = -1;
        double bestPeak = 0;
        for (int pos = 0; pos < int(frames.size()); ++pos)
            for (const float v : frames[size_t(pos)])
                if (std::abs(v) > bestPeak) {
                    bestPeak = std::abs(v);
                    best = pos;
                }
        return best;
    };
    Clip c;
    c.id = 1;
    c.mediaPath = file;
    c.reverse = true;
    c.out = 199;
    for (bool pitch : {false, true}) {
        c.keepPitch = pitch;
        c.ramp.clear();
        const int got = loudest(c);
        CHECK(std::abs(got - 98.5) <= 1.5);
        // Speed ramp reversed: beep in the section at 100 %
        c.ramp = {SpeedPoint{150, 2.0, 0}};
        c.out = RetimeMap(c, 200).length() - 1;
        const int gotRamp = loudest(c);
        CHECK(std::abs(gotRamp - 98.5) <= 1.5);
        c.out = 199;
    }
}

// "Keep pitch" (the time stretcher) delays the audio; the mixer compensates its delay. Click in the timeline: with
// pitch at most ~1/2 frame off from without.
void testPitchAudioSync(const QString& dir)
{
    const QString file = Check::makeMedia(dir + "/click.wav",
                                          {"-f", "lavfi", "-i", "aevalsrc='if(between(t,4,4.002),0.9,0)':s=48000:d=12"});
    if (!CHECK(!file.isEmpty())) return;
    // first click sample in the timeline output
    auto clickAt = [&](const Clip& c) -> long {
        Timeline tl = emptyTimeline();
        tl.audio[0].clips << c;
        long at = 0;
        for (const std::vector<float>& f : soundFrames(tl, c.end())) {
            for (size_t i = 0; i < f.size(); ++i)
                if (std::abs(f[i]) > 0.2f) return at + long(i);
            at += long(f.size());
        }
        return -1;
    };
    Clip c;
    c.id = 1;
    c.mediaPath = file;
    for (double speed : {0.5, 1.5, 2.0, 3.0}) {
        c.speed = speed;
        c.out = int(200 / speed) - 1; // file longer than the clip: room for the pre-roll
        c.keepPitch = false;
        const long plain = clickAt(c);
        c.keepPitch = true;
        const long pitched = clickAt(c);
        CHECK(plain > 0 && std::abs(pitched - plain) <= 1100); // ~1/2 frame at 25 fps
    }
    // up to the file end (pre-roll reads beyond the end) and reversed (timewarp computes from the end)
    for (bool reverse : {false, true}) {
        c.speed = 2.0;
        c.reverse = reverse;
        c.out = 300 / 2 - 1;
        c.keepPitch = false;
        const long plain = clickAt(c);
        c.keepPitch = true;
        const long pitched = clickAt(c);
        CHECK(plain > 0 && std::abs(pitched - plain) <= 1100);
    }
    c.reverse = false;
    // Speed ramp: click in the section at 150 % (fixed, with pitch)
    c.speed = 1.0;
    c.ramp = {SpeedPoint{50, 1.5, 0}};
    c.out = RetimeMap(c, 200).length() - 1;
    c.keepPitch = false;
    const long plain = clickAt(c);
    c.keepPitch = true;
    const long pitched = clickAt(c);
    CHECK(plain > 0 && std::abs(pitched - plain) <= 1100);
}

int testRender(const QString& dir)
{
    // Frame n has the gray value 2n (full range, lossless)
    const QString file = Check::makeMedia(dir + "/ramp.mkv",
                                          {"-f", "lavfi", "-i", "nullsrc=size=64x64:rate=25:duration=4,format=gray,geq=lum='2*N'",
                                           "-f", "lavfi", "-i", "sine=frequency=440:duration=4",
                                           "-c:v", "ffv1", "-pix_fmt", "rgb24", "-c:a", "pcm_s16le", "-shortest"});
    if (!CHECK(!file.isEmpty())) return 1;
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    const ProjectFormat fmt{64, 64, {25, 1}};

    Project p;
    TimelineGuard guard_p{p};
    p.load([&] {
        ProjectData d;
        d.format = fmt;
        d.timeline = emptyTimeline();
        return d;
    }());
    Selection sel;
    Editor ed(&p, &sel);
    p.addMedia(media(file, 100));
    ed.addMediaAt({file}, 0);
    const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
    CHECK_EQ(frameAt(p.renderTimeline(), fmt, 30), 30);
    ed.addSpeedPoint(v, 20);
    ed.setSegmentSpeed(v, 1, 2.0);
    CHECK_EQ(frameAt(p.renderTimeline(), fmt, 10), 10);
    CHECK_EQ(frameAt(p.renderTimeline(), fmt, 30), 40); // 20 + 10 · 2
    CHECK_EQ(frameAt(p.renderTimeline(), fmt, 45), 70);
    // trimmed at the start: material keeps counting from the source
    const int id = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
    ed.trimClip(id, TimelineOps::Edge::Start, 25);
    const Clip* c = clipOn(p.timeline(), TrackKind::Video, 0, 0);
    CHECK_EQ(c->in, 25);
    CHECK_EQ(frameAt(p.renderTimeline(), fmt, c->start), 30);
    // reversed with ramp
    Timeline tl = p.renderTimeline();
    Clip& r = tl.video[0].clips[0];
    r.in = 0;
    r.out = 59;
    r.start = 0;
    r.reverse = true;
    CHECK_EQ(frameAt(tl, fmt, 0), 99);
    CHECK_EQ(frameAt(tl, fmt, 30), 99 - 40);

    // Split a freeze frame/trim at the start: both parts keep showing the same picture
    {
        Project q;
        TimelineGuard guard_q{q};
        q.load([&] {
            ProjectData d;
            d.format = fmt;
            d.timeline = emptyTimeline();
            return d;
        }());
        Selection qs;
        Editor qe(&q, &qs);
        q.addMedia(media(file, 100));
        qe.addMediaAt({file}, 0);
        const int still = clipOn(q.timeline(), TrackKind::Video, 0, 0)->id;
        qe.trimClip(still, TimelineOps::Edge::Start, 20); // clip starts at source 20
        qe.setClipSpeed({still}, Editor::Retime{1.0, false, true, true}, false);
        const Clip* s0 = clipOn(q.timeline(), TrackKind::Video, 0, 0);
        if (CHECK(s0 && s0->freeze)) {
            const int start = s0->start;
            CHECK_EQ(frameAt(q.renderTimeline(), fmt, start + 5), 20);
            qs.set({s0->id});
            qe.splitAtPlayhead(start + 30);
            CHECK_EQ(frameAt(q.renderTimeline(), fmt, start + 10), 20);
            CHECK_EQ(frameAt(q.renderTimeline(), fmt, start + 40), 20);
            const Clip* right = clipOn(q.timeline(), TrackKind::Video, 0, 1);
            if (CHECK(right)) {
                qe.trimClip(right->id, TimelineOps::Edge::Start, 10);
                CHECK_EQ(frameAt(q.renderTimeline(), fmt, clipOn(q.timeline(), TrackKind::Video, 0, 1)->start + 2), 20);
            }
        }
    }

    // Audio: in the fast section not silent (sine from the file); played through: the 100 % section without a gap,
    // in the 200 % section only a short settling (keep pitch)
    auto silentFrames = [&](const Clip& clip) {
        int silent = 0;
        for (const std::vector<float>& f : soundFrames(soundOf(clip), clip.length())) {
            float peak = 0;
            for (const float v : f) peak = std::max(peak, std::abs(v));
            if (peak < 0.04f) ++silent; // ffmpeg sine: ~0.09
        }
        return silent;
    };
    Clip a = *clipOn(p.timeline(), TrackKind::Audio, 0, 0);
    CHECK(silentFrames(a) <= 2);
    // soft transition: steps without pitch correction -> no gaps
    ed.setSpeedPointSmooth(v, 0, 12);
    a = *clipOn(p.timeline(), TrackKind::Audio, 0, 0);
    CHECK(silentFrames(a) <= 2);
    return 0;
}

// The one picture mapping (RetimeMap::pictureFrame) and its inverse: by the sound's time, no frame before the cut
void testPictureFrame()
{
    Clip c;
    c.speed = 0.5;
    {
        const RetimeMap m(c, 50);
        // material frame m starts at file time m / 2: frames 6 and 7 both show file frame 3
        CHECK_EQ(m.pictureFrame(6), 3);
        CHECK_EQ(m.pictureFrame(7), 3);
        CHECK_EQ(m.pictureFrame(8), 4);
        CHECK_EQ(m.pictureFrame(500), 49); // clamped to the file
        // first material frame showing file frame 3, and it really shows 3 (rounding gave 2 at times: a flash)
        CHECK_EQ(m.materialForPicture(3), 6);
        for (int f = 0; f < 50; ++f) CHECK_EQ(m.pictureFrame(m.materialForPicture(f)), f);
    }
    c.reverse = true;
    {
        const RetimeMap m(c, 50);
        CHECK_EQ(m.pictureFrame(0), 49);
        CHECK_EQ(m.pictureFrame(7), 46); // file time 50 - 3.5 = 46.5
        for (int f = 0; f < 50; ++f) CHECK_EQ(m.pictureFrame(m.materialForPicture(f)), f);
    }
    c.reverse = false;
    c.speed = 2.0;
    {
        const RetimeMap m(c, 50);
        CHECK_EQ(m.pictureFrame(7), 14);
        CHECK_EQ(m.materialForPicture(15), 8); // skipped: the next frame shows 16
    }
    // speeds that are not exact in binary: still no frame before
    for (double speed : {0.3, 0.7, 1.0 / 3, 0.9}) {
        c.speed = speed;
        const RetimeMap m(c, 300);
        for (int f = 0; f < 300; ++f) CHECK_EQ(m.pictureFrame(m.materialForPicture(f)), f);
        CHECK_EQ(RetimeMap::materialForPicture(120, speed), m.materialForPicture(120));
    }
    // freeze frame: the still frame through the same mapping
    c.speed = 0.5;
    c.freeze = true;
    c.freezeFrame = 7;
    CHECK_EQ(RetimeMap(c, 50).pictureFrame(c.stillFrame()), 3);
}

// Changing a clip's speed keeps the picture at its start (it could show the frame before: a flash at the cut)
void testSpeedChangeKeepsFirstPicture()
{
    for (double speed : {0.5, 0.3, 0.7, 0.25, 0.95, 2.0, 3.0}) {
      for (bool reverse : {false, true}) {
        Project p;
        TimelineGuard guard_p{p};
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia(media("/x/a.mp4", 300));
        ed.addMediaAt({"/x/a.mp4"}, 0);
        const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
        ed.trimClip(v, TimelineOps::Edge::Start, 37); // starts at file frame 37
        ed.trimClip(v, TimelineOps::Edge::End, -20);  // ends at 279
        const Clip* before = clipOn(p.timeline(), TrackKind::Video, 0, 0);
        CHECK_EQ(before->in, 37);
        CHECK_EQ(before->out, 279);
        Editor::Retime r;
        r.speed = speed;
        r.reverse = reverse;
        ed.setClipSpeed({v}, r, true);
        const Clip* c = TimelineOps::findClip(p.timeline(), v);
        if (!CHECK(c)) continue;
        // faster than 1: a frame may be skipped, then the next shown one (never one outside the old range)
        const RetimeMap map(*c, 300);
        const int first = map.pictureFrame(c->in), last = map.pictureFrame(c->out);
        const int from = reverse ? 279 : 37, to = reverse ? 37 : 279;
        if (speed <= 1) CHECK_EQ(first, from);
        CHECK(reverse ? first <= from && first > from - speed : first >= from && first < from + speed);
        CHECK(reverse ? last >= to && last < to + speed : last <= to && last > to - speed);
      }
    }
}

// Review 2026-11-25 (F5): a speed change that keeps "freeze" on keeps the frozen picture - after a head trim or a blade
// `in` is no longer the frozen frame (stillFrame keeps it), the change must not re-pin it to `in`
void testFreezeKeepsPicture()
{
    for (const auto& [speed, reverse] : {std::pair{1.0, false}, std::pair{0.5, false}, std::pair{0.25, false}, std::pair{1.0, true}}) {
        Project p;
        TimelineGuard guard_p{p};
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia(media("/x/a.mp4", 300));
        ed.addMediaAt({"/x/a.mp4"}, 0);
        const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
        ed.trimClip(v, TimelineOps::Edge::Start, 37);
        ed.setClipSpeed({v}, Editor::Retime{1.0, false, true, true}, true); // freeze at file frame 37
        const auto still = [&] {
            const Clip* c = TimelineOps::findClip(p.timeline(), v);
            return c ? RetimeMap(*c, 300).pictureFrame(c->stillFrame()) : -1;
        };
        CHECK_EQ(still(), 37);
        ed.trimClip(v, TimelineOps::Edge::Start, 20); // in 57, the picture stays
        CHECK_EQ(TimelineOps::findClip(p.timeline(), v)->in, 57);
        CHECK_EQ(still(), 37);
        const int len = TimelineOps::findClip(p.timeline(), v)->length();
        ed.setClipSpeed({v}, Editor::Retime{speed, reverse, true, true}, true);
        CHECK_EQ(still(), 37);
        CHECK_EQ(TimelineOps::findClip(p.timeline(), v)->length(), len);
    }
}

// Review 2026-11-25 (F6): the speed dialog closed with OK (the same speed, only "keep pitch" changed) changes nothing
// else: a slow-motion clip whose in is not the first of the material frames showing its first picture kept growing
// at the head and rippled the timeline
void testSameSpeedIsNoChange()
{
    for (double speed : {0.5, 0.1, 0.3}) {
        Project p;
        TimelineGuard guard_p{p};
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia(media("/x/a.mp4", 100));
        p.addMedia(media("/x/b.mp4", 100));
        ed.addMediaAt({"/x/a.mp4"}, 0);
        const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
        ed.setClipSpeed({v}, Editor::Retime{speed, false, false, true}, true);
        ed.trimClip(v, TimelineOps::Edge::Start, 21); // in 21: not the first frame of its picture
        ed.addMediaAt({"/x/b.mp4"}, TimelineOps::findClip(p.timeline(), v)->end());
        const QString before = Check::dump(p.timeline());
        ed.setClipSpeed({v}, Editor::Retime{speed, false, false, false}, true);
        CHECK_EQ(Check::dump(p.timeline()), before);
        const Clip* c = TimelineOps::findClip(p.timeline(), v);
        if (CHECK(c)) CHECK(!c->keepPitch);
    }
}

// Review 2026-11-25 (F7): speeding a clip up takes no content out - the markers and notes over its old tail land on
// its new end (as on closing a gap), they are not deleted
void testSpeedUpKeepsNotes()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    p.addMedia(media("/x/a.mp4", 600));
    ed.addMediaAt({"/x/a.mp4"}, 0);
    const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
    p.edit("notes", [](Timeline& tl) {
        tl.markers = {100, 400, 700};
        tl.notes = {TimelineNote{1, 400, "Musik hier zu laut"}, TimelineNote{2, 500, "cut"}};
    });
    ed.setClipSpeed({v}, Editor::Retime{2.0, false, false, true}, true);
    CHECK_EQ(clipOn(p.timeline(), TrackKind::Video, 0, 0)->length(), 300);
    CHECK_EQ(p.timeline().markers, (QVector<int>{100, 300, 400}));
    if (CHECK_EQ(p.timeline().notes.size(), 2)) {
        CHECK_EQ(p.timeline().notes[0].at, 300);
        CHECK_EQ(p.timeline().notes[1].at, 300);
    }
    // A speed ramp the same way
    p.undoStack()->undo();
    ed.addSpeedPoint(v, 100);
    ed.setSegmentSpeed(v, 1, 5.0); // 500 frames after the point: 100 -> length 200
    CHECK_EQ(clipOn(p.timeline(), TrackKind::Video, 0, 0)->length(), 200);
    CHECK_EQ(p.timeline().notes.size(), 2);
}

// Direct tests for Keys::rescaleHandles, Keys::onePerFrame, Keys::shiftWithIn (and 200%/400% speed on Bezier keys)
void testKeyframeHelpers()
{
    // --- Keys::rescaleHandles: uniform 200% (halved distances), non-uniform ramp, non-Bezier untouched, reversed swap
    {
        auto bez = [](int f, double v, double inDt, double inDv, double outDt, double outDv) {
            Keyframe k;
            k.frame = f;
            k.value = v;
            k.ease = KeyEase::Bezier;
            k.inDt = inDt;
            k.inDv = inDv;
            k.outDt = outDt;
            k.outDv = outDv;
            return k;
        };
        const KeyTrack before{
            bez(0, 0, -6, -2, 12, 4),
            bez(40, 100, -10, 5, 18, -3),
            bez(100, 20, -14, 1, 8, -1),
        };
        // Uniform 200% speed: frame gaps halved -> inDt/outDt * 0.5, inDv/outDv unchanged
        KeyTrack halved = before;
        halved[0].frame = 0;
        halved[1].frame = 20;
        halved[2].frame = 50;
        Keys::rescaleHandles(before, halved);
        for (int i = 0; i < 3; ++i) {
            CHECK(close(halved[i].inDt, before[i].inDt * 0.5));
            CHECK(close(halved[i].outDt, before[i].outDt * 0.5));
            CHECK(close(halved[i].inDv, before[i].inDv));
            CHECK(close(halved[i].outDv, before[i].outDv));
        }

        // Non-uniform ramp: first segment doubled (40 -> 80), second halved (60 -> 30)
        KeyTrack ramped = before;
        ramped[0].frame = 0;
        ramped[1].frame = 80;
        ramped[2].frame = 110;
        Keys::rescaleHandles(before, ramped);
        CHECK(close(ramped[0].inDt, before[0].inDt * 2.0));
        CHECK(close(ramped[0].outDt, before[0].outDt * 2.0));
        CHECK(close(ramped[1].inDt, before[1].inDt * 2.0));
        CHECK(close(ramped[1].outDt, before[1].outDt * 0.5));
        CHECK(close(ramped[2].inDt, before[2].inDt * 0.5));
        CHECK(close(ramped[2].outDt, before[2].outDt * 0.5));

        // Reversed clip (before sorting): frames mirrored -> in/out handles swap and dt negates
        KeyTrack rev = before;
        rev[0].frame = 100;
        rev[1].frame = 60;
        rev[2].frame = 0;
        Keys::rescaleHandles(before, rev);
        for (int i = 0; i < 3; ++i) {
            CHECK(close(rev[i].inDt, -before[i].outDt));
            CHECK(close(rev[i].inDv, before[i].outDv));
            CHECK(close(rev[i].outDt, -before[i].inDt));
            CHECK(close(rev[i].outDv, before[i].inDv));
        }

        // Non-Bezier key is skipped; single-key track keeps handles unchanged
        KeyTrack lin = before;
        lin[1].ease = KeyEase::Linear;
        lin[1].frame = 20;
        lin[2].frame = 50;
        Keys::rescaleHandles(before, lin);
        CHECK(close(lin[1].inDt, before[1].inDt));
        CHECK(close(lin[1].outDt, before[1].outDt));

        KeyTrack single{before[0]};
        Keys::rescaleHandles({before[0]}, single);
        CHECK(close(single[0].inDt, before[0].inDt));
        CHECK(close(single[0].outDt, before[0].outDt));
    }

    // --- Keys::onePerFrame: exact collisions collapsed, close keys nudged to free neighbour, order sorted
    {
        auto kf = [](int f, double v) {
            Keyframe k;
            k.frame = f;
            k.value = v;
            return k;
        };
        // Two keys at the exact same frame (no distinct exact side) -> collapses to one (first wins)
        const KeyTrack same = Keys::onePerFrame({kf(10, 1), kf(10, 2)}, {10.0, 10.0});
        if (CHECK_EQ(same.size(), 1)) {
            CHECK_EQ(same[0].frame, 10);
            CHECK(close(same[0].value, 1));
        }
        // Two keys rounded to frame 10 (exact 9.6 and 10.1): closest (10.1) keeps 10, 9.6 moves to free 9
        const KeyTrack nudged = Keys::onePerFrame({kf(10, 1), kf(10, 2)}, {9.6, 10.1});
        if (CHECK_EQ(nudged.size(), 2)) {
            CHECK_EQ(nudged[0].frame, 9);
            CHECK(close(nudged[0].value, 1));
            CHECK_EQ(nudged[1].frame, 10);
            CHECK(close(nudged[1].value, 2));
        }
        // Neighbour frame 9 already taken: extra keys on the left side of 10 are dropped, strictly one per frame
        const KeyTrack blocked = Keys::onePerFrame({kf(9, 0), kf(10, 1), kf(10, 2), kf(10, 3)}, {9.0, 9.55, 9.8, 10.05});
        if (CHECK_EQ(blocked.size(), 2)) {
            CHECK_EQ(blocked[0].frame, 9);
            CHECK(close(blocked[0].value, 0));
            CHECK_EQ(blocked[1].frame, 10);
            CHECK(close(blocked[1].value, 3));
        }
        // Unsorted input (e.g. reversed) comes out sorted with unique frames
        const KeyTrack sorted = Keys::onePerFrame({kf(50, 3), kf(10, 1), kf(30, 2)}, {50.0, 10.0, 30.0});
        if (CHECK_EQ(sorted.size(), 3)) {
            CHECK_EQ(sorted[0].frame, 10);
            CHECK_EQ(sorted[1].frame, 30);
            CHECK_EQ(sorted[2].frame, 50);
        }
    }

    // --- Keys::shiftWithIn: shifts clip-bound animations (preserving handles), leaves content-tracking window pos alone
    {
        Clip c;
        c.id = 1;
        c.mediaPath = "/x/a.mp4";
        c.in = 20;
        c.out = 119;
        Keys::setKey(c, AnimParam::Opacity, 10, 25); // source frame 30
        Keys::setKey(c, AnimParam::Opacity, 50, 90); // source frame 70
        Keys::setEase(c, {10, 50}, KeyEase::Bezier);
        Keys::setHandle(c.keys[AnimParam::Opacity], 0, true, 12, 8, true);
        const AnimParam wx = GradeWindows::param(1, "x");
        const AnimParam wAmount = GradeWindows::param(1, "amount");
        CHECK(GradeWindows::followsContent(wx));
        CHECK(!GradeWindows::followsContent(wAmount));
        Keys::setKey(c, wx, 20, 0.4);      // source frame 40
        Keys::setKey(c, wAmount, 20, 0.8); // source frame 40
        const double outDtBefore = c.keys[AnimParam::Opacity][0].outDt;
        const double outDvBefore = c.keys[AnimParam::Opacity][0].outDv;

        Keys::shiftWithIn(c, 0); // no-op
        CHECK_EQ(c.keys[AnimParam::Opacity][0].frame, 30);
        CHECK_EQ(c.keys[wx][0].frame, 40);

        Keys::shiftWithIn(c, 15);
        CHECK_EQ(c.keys[AnimParam::Opacity][0].frame, 45);
        CHECK_EQ(c.keys[AnimParam::Opacity][1].frame, 85);
        CHECK(close(c.keys[AnimParam::Opacity][0].outDt, outDtBefore));
        CHECK(close(c.keys[AnimParam::Opacity][0].outDv, outDvBefore));
        CHECK_EQ(c.keys[wAmount][0].frame, 55);
        CHECK_EQ(c.keys[wx][0].frame, 40); // followsContent -> stays on source frame 40

        Keys::shiftWithIn(c, -10);
        CHECK_EQ(c.keys[AnimParam::Opacity][0].frame, 35);
        CHECK_EQ(c.keys[AnimParam::Opacity][1].frame, 75);
        CHECK_EQ(c.keys[wAmount][0].frame, 45);
        CHECK_EQ(c.keys[wx][0].frame, 40);
    }

    // --- End-to-end 200% speed via Editor: Bezier handles scaled, order kept, close keys stay unique per frame
    {
        Project p;
        TimelineGuard guard_p{p};
        Selection sel;
        Editor ed(&p, &sel);
        p.addMedia(media("/x/a.mp4", 100, true, false));
        ed.addMediaAt({"/x/a.mp4"}, 0);
        const int v = clipOn(p.timeline(), TrackKind::Video, 0, 0)->id;
        p.edit("keys", [&](Timeline& tl) {
            Clip& c = tl.video[0].clips[0];
            Keys::setKey(c, AnimParam::PosX, 0, 0);
            Keys::setKey(c, AnimParam::PosX, 40, 100);
            Keys::setKey(c, AnimParam::PosX, 80, 20);
            Keys::setEase(c, {0, 40, 80}, KeyEase::Bezier);
            Keys::setHandle(c.keys[AnimParam::PosX], 0, true, 20, 10, true);
            // Adjacent keys that collide at 400% speed
            Keys::setKey(c, AnimParam::Opacity, 20, 0);
            Keys::setKey(c, AnimParam::Opacity, 21, 50);
            Keys::setKey(c, AnimParam::Opacity, 22, 100);
            Keys::setKey(c, AnimParam::Opacity, 23, 80);
        });
        const Clip orig = *clipOn(p.timeline(), TrackKind::Video, 0, 0);
        ed.setClipSpeed({v}, Editor::Retime{2.0, false, false, true}, true);
        const Clip* fast = clipOn(p.timeline(), TrackKind::Video, 0, 0);
        if (CHECK(fast)) {
            CHECK_EQ(fast->length(), 50);
            const KeyTrack& px = fast->keys.value(AnimParam::PosX);
            if (CHECK_EQ(px.size(), 3)) {
                CHECK(px[0].frame == 0 && px[1].frame == 20 && px[2].frame == 40);
                CHECK(close(px[0].outDt, orig.keys[AnimParam::PosX][0].outDt * 0.5));
                CHECK(close(px[0].outDv, orig.keys[AnimParam::PosX][0].outDv));
            }
            for (int t = 0; t <= 40; t += 4)
                CHECK(close(Keys::valueAt(*fast, AnimParam::PosX, t), Keys::valueAt(orig, AnimParam::PosX, 2.0 * t), 1e-5));
        }
        p.undoStack()->undo();
        ed.setClipSpeed({v}, Editor::Retime{4.0, false, false, true}, true);
        const Clip* faster = clipOn(p.timeline(), TrackKind::Video, 0, 0);
        if (CHECK(faster)) {
            const KeyTrack& op = faster->keys.value(AnimParam::Opacity);
            CHECK(!op.isEmpty() && op.size() <= 4);
            for (int i = 1; i < op.size(); ++i) CHECK(op[i].frame > op[i - 1].frame);
        }
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("retime");
    testMap();
    testPictureFrame();
    testSpeedChangeKeepsFirstPicture();
    testEditor();
    testFreezeKeepsPicture();
    testSameSpeedIsNoChange();
    testSpeedUpKeepsNotes();
    testKeyframeHelpers();
    testProjectFile();
    if (!Check::haveFfmpeg()) {
        Check::result();
        return Check::skip("ffmpeg nicht gefunden (Render-Teil)");
    }
    QTemporaryDir tmp;
    if (CHECK(tmp.isValid()))
        if (const int r = testRender(tmp.path()); r == Check::kSkip) {
            Check::result();
            return r;
        }
    if (tmp.isValid()) testReverseAudioSync(tmp.path());
    if (tmp.isValid()) testPitchAudioSync(tmp.path());
    return Check::result();
}
