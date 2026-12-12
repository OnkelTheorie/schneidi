// SPDX-License-Identifier: AGPL-3.0-only
// HDR -> SDR (engine/HdrTone): known values (black, HDR reference white of HLG and PQ alike, peak), a grey ramp that
// only rises, BT.2020 colours inside BT.709 with their hue, the per-pixel tables against the exact function, detection
// by the reader and the conversion of real 10-bit HLG/PQ files (and the same file untagged: unchanged), Clip::hdrToSdr
// in the project file. The card's shader (layer.frag hdrToSdr) against the CPU: test_picture_gpu.
#include "check.h"

#include "core/Editor.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "core/Types.h"
#include "engine/HdrScan.h"
#include "engine/HdrTone.h"
#include "engine/MediaProbe.h"
#include "ui/Inspector.h"
#include "engine/picture/Renderer.h"
#include "engine/video/Convert.h"
#include "engine/video/Reader.h"

extern "C" {
#include <libavutil/frame.h>
}

#include <QApplication>
#include <QComboBox>
#include <QEventLoop>
#include <QFileInfo>
#include <QTimer>
#include <QTemporaryDir>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <vector>

namespace {

using HdrTone::Tone;
using HdrTone::Transfer;

std::array<float, 3> sdr(const Tone& t, float r, float g, float b)
{
    const float in[3] = {r, g, b};
    std::array<float, 3> out{};
    HdrTone::toSdr(t, in, out.data());
    return out;
}

void testDetection()
{
    CHECK(HdrTone::ofColorTrc(18) == Transfer::Hlg); // AVCOL_TRC_ARIB_STD_B67
    CHECK(HdrTone::ofColorTrc(16) == Transfer::Pq);  // AVCOL_TRC_SMPTE2084
    CHECK(HdrTone::ofColorTrc(1) == Transfer::None); // BT.709
    CHECK(HdrTone::ofColorTrc(2) == Transfer::None); // unspecified
    CHECK(QByteArray(HdrTone::name(Transfer::Hlg)) == "HLG");
    CHECK(QByteArray(HdrTone::name(Transfer::None)).isEmpty());
}

void testKnownValues()
{
    const Tone hlg{Transfer::Hlg, true}, pq{Transfer::Pq, true};
    for (const Tone& t : {hlg, pq}) {
        const auto black = sdr(t, 0, 0, 0);
        CHECK(black[0] < 1e-4f && black[1] < 1e-4f && black[2] < 1e-4f);
        const auto peak = sdr(t, 1, 1, 1);
        CHECK(peak[0] > 0.995f && peak[1] > 0.995f);
    }
    // HDR reference white (BT.2408): HLG 75 %, PQ 203 nits (code 0.5806) - the same SDR grey, ~80 % (room above it)
    const auto wh = sdr(hlg, 0.75f, 0.75f, 0.75f), wp = sdr(pq, 0.5806f, 0.5806f, 0.5806f);
    CHECK(wh[1] > 0.76f && wh[1] < 0.84f);
    // HLG shadows and mid-tones about as the signal shown as it is (HLG is made to look right so on SDR)
    for (float v : {0.1f, 0.2f, 0.38f, 0.5f}) CHECK(std::abs(sdr(hlg, v, v, v)[1] - v) < 0.05f); // a little darker
    CHECK(std::abs(wh[1] - wp[1]) < 0.01f);
    // Grey stays grey
    CHECK(std::abs(wh[0] - wh[1]) < 1e-4f && std::abs(wh[2] - wh[1]) < 1e-4f);
    // Off: the signal as it is
    const auto off = sdr(Tone{}, 0.3f, 0.5f, 0.7f);
    CHECK(off[0] == 0.3f && off[1] == 0.5f && off[2] == 0.7f);
}

void testRampRises()
{
    for (const Tone& t : {Tone{Transfer::Hlg, true}, Tone{Transfer::Pq, true}, Tone{Transfer::Hlg, false}}) {
        float last = -1;
        int falls = 0;
        for (int i = 0; i <= 1023; ++i) {
            const float v = i / 1023.0f;
            const float o = sdr(t, v, v, v)[1];
            if (o < last - 1e-6f) ++falls;
            last = o;
        }
        CHECK_EQ(falls, 0);
    }
}

void testGamut()
{
    const Tone t{Transfer::Hlg, true};
    // Pure BT.2020 primaries land inside 0..1 and keep their hue (their channel the largest)
    for (int c = 0; c < 3; ++c) {
        float in[3] = {0, 0, 0};
        in[c] = 0.8f;
        float out[3];
        HdrTone::toSdr(t, in, out);
        for (float v : out) CHECK(v >= 0 && v <= 1);
        CHECK(out[c] >= out[(c + 1) % 3] && out[c] >= out[(c + 2) % 3]);
        CHECK(out[c] > 0.3f);
    }
}

// The tables (16-bit input) against the exact function: at most one 8-bit step apart
void testTables()
{
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> d(0, 65535);
    for (const Tone& t : {Tone{Transfer::Hlg, true}, Tone{Transfer::Pq, true}}) {
        const int n = 4096;
        std::vector<uint16_t> in(size_t(n) * 4);
        for (int i = 0; i < n; ++i) {
            for (int c = 0; c < 3; ++c) in[size_t(i) * 4 + c] = uint16_t(i < 256 ? i * 257 : d(rng)); // greys first
            if (i < 256) in[size_t(i) * 4 + 1] = in[size_t(i) * 4 + 2] = in[size_t(i) * 4];
            in[size_t(i) * 4 + 3] = 65535;
        }
        std::vector<uint8_t> out(size_t(n) * 4);
        HdrTone::toSdrRgba64(t, in.data(), n * 8, out.data(), n * 4, n, 1);
        int worst = 0;
        for (int i = 0; i < n; ++i) {
            const auto e = sdr(t, in[size_t(i) * 4] / 65535.0f, in[size_t(i) * 4 + 1] / 65535.0f, in[size_t(i) * 4 + 2] / 65535.0f);
            for (int c = 0; c < 3; ++c)
                worst = std::max(worst, std::abs(int(out[size_t(i) * 4 + c]) - int(std::lround(e[c] * 255))));
            CHECK_EQ(int(out[size_t(i) * 4 + 3]), 255);
        }
        std::printf("tables vs exact (%s): %d\n", HdrTone::name(t.transfer), worst);
        CHECK(worst <= 1);
    }
}

void testRenderer(const QString& hlg);
void testScan(const QString& dir, const QString& hlg, const QString& plain);

// A flat colour as a 10-bit file with the given transfer tags; the converted centre pixel
std::array<int, 3> convertedCentre(const QString& path)
{
    const auto r = Video::Reader::open(path);
    if (!CHECK(r)) return {-1, -1, -1};
    const auto pic = r->picture(0);
    if (!CHECK(pic && pic->frame)) return {-1, -1, -1};
    const int w = pic->frame->width, h = pic->frame->height;
    std::vector<uint8_t> out(size_t(w) * h * 4);
    if (!CHECK(Video::toRgba(*pic, r->info(), out.data(), w, h, false))) return {-1, -1, -1};
    const uint8_t* p = out.data() + (size_t(h / 2) * w + w / 2) * 4;
    // scaled preview conversion too: same picture
    std::vector<uint8_t> small(size_t(w / 2) * (h / 2) * 4);
    CHECK(Video::toRgba(*pic, r->info(), small.data(), w / 2, h / 2, true));
    const uint8_t* q = small.data() + (size_t(h / 4) * (w / 2) + w / 4) * 4;
    for (int c = 0; c < 3; ++c) CHECK(std::abs(int(p[c]) - int(q[c])) <= 2);
    return {p[0], p[1], p[2]};
}

void testFiles(const QString& dir)
{
    // Tags set by setparams (output options alone do not reach FFV1 in Matroska)
    const auto make = [&](const QString& name, const QString& color, const QString& trc) {
        return Check::makeMedia(dir + "/" + name,
                                QStringList{"-f", "lavfi", "-i", "color=c=" + color + ":size=128x72:rate=25:duration=0.2",
                                            "-vf", "setparams=color_trc=" + trc
                                                       + ":color_primaries=bt2020:colorspace=bt2020nc,format=yuv420p10le",
                                            "-c:v", "ffv1"});
    };
    const QString hlgTags = "arib-std-b67", pqTags = "smpte2084", sdrTags = "bt2020-10";
    // 0xbf = 75 %: HLG reference white
    const QString hlg = make("hlg.mkv", "0xbfbfbf", hlgTags), plain = make("plain.mkv", "0xbfbfbf", sdrTags);
    const QString pq = make("pq.mkv", "0x949494", pqTags); // 0x94 = 58 %: PQ 203 nits
    const QString red = make("hlg-red.mkv", "0xc00000", hlgTags);
    if (!CHECK(!hlg.isEmpty() && !plain.isEmpty() && !pq.isEmpty() && !red.isEmpty())) return;
    testRenderer(hlg);
    testScan(dir, hlg, plain);
    {
        const auto r = Video::Reader::open(hlg);
        if (CHECK(r)) {
            CHECK(r->info().tone.transfer == Transfer::Hlg);
            CHECK(r->info().tone.bt2020);
        }
        const auto p = Video::Reader::open(plain);
        if (CHECK(p)) CHECK(!p->info().tone.active());
        const auto q = Video::Reader::open(pq);
        if (CHECK(q)) CHECK(q->info().tone.transfer == Transfer::Pq);
    }
    const auto h = convertedCentre(hlg), s = convertedCentre(plain), q = convertedCentre(pq), rd = convertedCentre(red);
    std::printf("HLG 75%%: %d %d %d, untagged: %d %d %d, PQ 203: %d %d %d, HLG red: %d %d %d\n", h[0], h[1], h[2], s[0],
                s[1], s[2], q[0], q[1], q[2], rd[0], rd[1], rd[2]);
    CHECK(std::abs(s[1] - 191) <= 2);        // SDR: the signal as it is
    CHECK(h[1] > 195 && h[1] < 215);         // reference white: ~80 %, room above it
    CHECK(std::abs(h[1] - q[1]) <= 4);       // HLG and PQ reference white alike
    CHECK(std::abs(h[0] - h[2]) <= 2);       // grey stays grey
    CHECK(rd[0] > rd[1] + 100 && rd[0] > rd[2] + 100); // red stays red
    // Cleared tone (Clip::hdrToSdr off): the signal as it is
    const auto r = Video::Reader::open(hlg);
    if (CHECK(r)) {
        Video::Info info = r->info();
        info.tone = {};
        const auto pic = r->picture(0);
        std::vector<uint8_t> out(size_t(128) * 72 * 4);
        if (CHECK(pic && Video::toRgba(*pic, info, out.data(), 128, 72, false)))
            CHECK(std::abs(int(out[(36 * 128 + 64) * 4 + 1]) - 191) <= 2);
    }
}

void testProjectFile()
{
    ProjectData d;
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Media;
    c.mediaPath = "/fixtures/media/a.mov";
    c.out = 25;
    Clip off = c;
    off.id = 2;
    off.start = 30;
    off.inputColorSpace = InputColorSpace::Unchanged;
    d.timeline.video.resize(1);
    d.timeline.video[0].clips << c << off;
    CHECK(c.inputColorSpace == InputColorSpace::Auto);
    const QByteArray json = ProjectFile::toJson(d, "/fixtures/p.schneidi");
    CHECK(!ProjectFile::clipJson(c).contains("hdrToSdr"));        // default not written
    CHECK(!ProjectFile::clipJson(c).contains("inputColorSpace")); // default not written
    CHECK(ProjectFile::clipJson(off).value("hdrToSdr") == false);
    CHECK(ProjectFile::clipJson(off).value("inputColorSpace") == QStringLiteral("unchanged"));
    ProjectData back;
    QString error;
    if (CHECK(ProjectFile::fromJson(json, "/fixtures/p.schneidi", &back, &error)) && CHECK(back.timeline.video.size() == 1)
        && CHECK(back.timeline.video[0].clips.size() == 2)) {
        CHECK(back.timeline.video[0].clips[0].inputColorSpace == InputColorSpace::Auto);
        CHECK(back.timeline.video[0].clips[1].inputColorSpace == InputColorSpace::Unchanged);
    }
}

// Editor::setHdrToSdr: one undo step, only video clips, nothing when unchanged
void testEditorUndo()
{
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    p.edit("setup", [](Timeline& tl) {
        tl.video.resize(1);
        tl.audio.resize(1);
        Clip v;
        v.id = 1;
        v.mediaPath = "/fixtures/media/a.mov";
        v.out = 24;
        tl.video[0].clips << v;
        Clip a = v;
        a.id = 2;
        tl.audio[0].clips << a;
    });
    const int before = p.undoStack()->index();
    CHECK_EQ(ed.setHdrToSdr({1, 2}, false), 1); // the audio clip has no picture
    CHECK_EQ(p.undoStack()->index(), before + 1);
    CHECK(p.timeline().video[0].clips[0].inputColorSpace == InputColorSpace::Unchanged);
    CHECK(p.timeline().audio[0].clips[0].inputColorSpace == InputColorSpace::Auto);
    CHECK_EQ(ed.setHdrToSdr({1}, false), 0); // already
    CHECK_EQ(p.undoStack()->index(), before + 1);
    p.undoStack()->undo();
    CHECK(p.timeline().video[0].clips[0].inputColorSpace == InputColorSpace::Auto);
    // Never on a locked track (the CLI passes every clip of the timeline)
    p.edit("lock", [](Timeline& tl) { tl.video[0].locked = true; });
    CHECK_EQ(ed.setHdrToSdr({1}, false), 0);
    CHECK(p.timeline().video[0].clips[0].inputColorSpace == InputColorSpace::Auto);
}

// The picture engine (CPU) with a clip's HDR -> SDR on and off: on = the mapped grey, off = the signal as it is
void testRenderer(const QString& hlg)
{
    const auto centre = [&](bool on) {
        Timeline tl;
        tl.video.resize(1);
        Clip c;
        c.id = 1;
        c.mediaPath = hlg;
        c.out = 4;
        c.inputColorSpace = on ? InputColorSpace::Auto : InputColorSpace::Unchanged;
        tl.video[0].clips << c;
        Picture::Options o;
        o.format = ProjectFormat{128, 72, {25, 1}};
        Picture::Renderer r(tl, o);
        const Picture::Frame f = r.render(1);
        if (!CHECK(!f.isNull())) return -1;
        return int(f.bits()[(size_t(36) * f.width() + 64) * 4 + 1]);
    };
    const int on = centre(true), off = centre(false);
    std::printf("renderer HLG 75%%: on %d, off %d\n", on, off);
    CHECK(on > 195 && on < 215);
    CHECK(std::abs(off - 191) <= 2);
}

// MediaProbe::hdrTransfer: header, or a small stream analysis for a transfer only in the bitstream (H.265 in MPEG-TS);
// hdrTransferCached opens nothing (unknown before). HdrScan: a project whose media say nothing (from before 0.24) gets
// MediaInfo::hdr in the background, without an undo step; the Inspector's box never shows checked and greyed out
void testScan(const QString& dir, const QString& hlg, const QString& plain)
{
    const QString ts = Check::makeMedia(dir + "/bitstream.ts",
                                        {"-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=0.4", "-pix_fmt",
                                         "yuv420p10le", "-c:v", "libx265", "-x265-params",
                                         "colorprim=bt2020:transfer=arib-std-b67:colormatrix=bt2020nc:log-level=error"});
    if (!ts.isEmpty()) {
        CHECK(!MediaProbe::hdrTransferCached(ts).has_value());
        CHECK(MediaProbe::hdrTransfer(ts) == Transfer::Hlg);
        CHECK(MediaProbe::hdrTransferCached(ts) == Transfer::Hlg);
    }
    Project p;
    Selection sel;
    Editor ed(&p, &sel);
    for (const QString& f : {hlg, plain}) p.addMedia({f, QFileInfo(f).fileName(), 5, true, false, false});
    p.edit("setup", [&](Timeline& tl) {
        Clip v;
        v.id = p.newClipId();
        v.mediaPath = hlg;
        v.out = 4;
        tl.video[0].clips << v;
        Clip w = v;
        w.id = p.newClipId();
        w.mediaPath = plain;
        w.start = 5;
        tl.video[0].clips << w;
    });
    const int undo = p.undoStack()->index();
    CHECK(p.mediaInfo(hlg)->hdr.isEmpty()); // as an old project knows it
    // The Inspector before the scan: InputColorSpace combo shows Auto on both media clips
    Inspector insp(&ed);
    insp.resize(380, 1250);
    insp.show();
    auto box = [&](int clip) -> QComboBox* {
        sel.set({clip});
        QCoreApplication::processEvents();
        return insp.findChild<QComboBox*>("InputColorSpace");
    };
    const int hlgClip = p.timeline().video[0].clips[0].id, plainClip = p.timeline().video[0].clips[1].id;
    for (int id : {hlgClip, plainClip})
        if (QComboBox* b = box(id); CHECK(b)) {
            CHECK(b->isEnabled());
            CHECK_EQ(b->currentData().toInt(), int(InputColorSpace::Auto));
        }
    HdrScan scan(&p, nullptr);
    QEventLoop loop;
    QObject::connect(&scan, &HdrScan::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    scan.scan();
    if (scan.busy()) loop.exec();
    CHECK_EQ(p.mediaInfo(hlg)->hdr, QString("HLG"));
    CHECK(p.mediaInfo(plain)->hdr.isEmpty());
    CHECK_EQ(p.undoStack()->index(), undo); // not an edit
    CHECK(!p.setMediaHdr(hlg, "HLG"));      // the same: nothing
    if (QComboBox* b = box(hlgClip); CHECK(b)) {
        CHECK(b->isEnabled());
        CHECK_EQ(b->currentData().toInt(), int(InputColorSpace::Auto));
        CHECK(b->itemText(0).contains("HLG"));
    }
    if (QComboBox* b = box(plainClip); CHECK(b)) {
        CHECK(b->isEnabled());
        CHECK(!b->itemText(0).contains("HLG"));
    }
    // Unchanged on an SDR clip (set by the CLI): reflected in the combo and switchable back
    ed.setHdrToSdr({plainClip}, false);
    if (QComboBox* b = box(plainClip); CHECK(b)) {
        CHECK(b->isEnabled());
        CHECK_EQ(b->currentData().toInt(), int(InputColorSpace::Unchanged));
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("hdr_tone");
    testDetection();
    testKnownValues();
    testRampRises();
    testGamut();
    testTables();
    testProjectFile();
    testEditorUndo();
    if (Check::haveFfmpeg()) {
        QTemporaryDir dir;
        Check::initEngine();
        testFiles(dir.path());
    }
    return Check::result();
}
