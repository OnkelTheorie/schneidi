// SPDX-License-Identifier: AGPL-3.0-only
// HDR passed through (Exporter::hdrPassThrough, ExportWriter colour tags + metadata): an HDR file shown as it is
// ("HDR als SDR" off) exported in a 10-bit format keeps its PQ/HLG tags, BT.2020 and the mastering display / content
// light metadata of the source; mapped to SDR, mixed with SDR material or in an 8-bit format it is tagged SDR.

#include "check.h"

#include "core/Project.h"
#include "core/RenderJob.h"
#include "engine/Exporter.h"
#include "engine/ExternalEncoder.h"
#include "engine/RenderQueue.h"

#include <QApplication>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>

namespace {

const ProjectFormat kFmt{640, 360, {25, 1}};

Clip clip(int id, const QString& path, int start, int length)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = 0;
    c.out = length - 1;
    return c;
}

QString probe(const QString& path, const QString& entries)
{
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-select_streams", "v:0", "-show_entries", entries, "-of", "default=nw=1", path});
    p.waitForFinished(30000);
    return QString::fromUtf8(p.readAllStandardOutput());
}

bool run(const Timeline& tl, const ExportSettings& s, QString* note = nullptr)
{
    Exporter ex;
    QEventLoop loop;
    bool ok = false;
    QString message;
    QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString& msg) {
        ok = success;
        message = msg;
        loop.quit();
    });
    QString error;
    if (!CHECK(ex.start(tl, s, &error))) {
        std::printf("       %s\n", qPrintable(error));
        return false;
    }
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    loop.exec();
    if (note) *note = ex.note();
    if (!ok) std::printf("       %s: %s\n", qPrintable(s.path), qPrintable(message));
    return CHECK(ok);
}

// A project with the clips of `tl`, the files' HDR transfer as the Media Pool knows it
ExportSettings settingsFor(Project& p, const Timeline& tl, const QHash<QString, QString>& hdr, const QString& out,
                           const QString& format)
{
    QVector<MediaInfo> media;
    for (auto it = hdr.cbegin(); it != hdr.cend(); ++it) {
        MediaInfo m{it.key(), QFileInfo(it.key()).fileName(), 50, true, false, false};
        m.hdr = it.value();
        media << m;
    }
    p.load(ProjectData{kFmt, 0, media, {}, tl, 10, 0});
    RenderJob j;
    j.id = 1;
    j.path = out;
    j.settings.format = format;
    j.settings.encoder = VideoEncoder::Software;
    return RenderQueue::exportSettings(j, p);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("export_hdr");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    Check::initEngine();

    // PQ with HDR10 metadata in the bitstream (as phones store it), HLG without, an SDR clip
    const QString pq = Check::makeMedia(
        tmp.filePath("pq.mp4"),
        {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=2", "-pix_fmt", "yuv420p10le", "-c:v", "libx265",
         "-x265-params",
         "log-level=error:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:"
         "master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1):max-cll=1000,400",
         "-color_primaries", "bt2020", "-color_trc", "smpte2084", "-colorspace", "bt2020nc"});
    const QString hlg = Check::makeMedia(
        tmp.filePath("hlg.mp4"),
        {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=2", "-pix_fmt", "yuv420p10le", "-c:v", "libx265",
         "-x265-params", "log-level=error:colorprim=bt2020:transfer=arib-std-b67:colormatrix=bt2020nc",
         "-color_primaries", "bt2020", "-color_trc", "arib-std-b67", "-colorspace", "bt2020nc"});
    const QString sdr = Check::makeMedia(tmp.filePath("sdr.mp4"),
                                         {"-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=2", "-c:v",
                                          "libx264", "-pix_fmt", "yuv420p"});
    if (!CHECK(!pq.isEmpty() && !hlg.isEmpty() && !sdr.isEmpty())) return Check::result();

    // Which clips pass HDR through
    const auto hdrOf = [&](const QString& path) { return path == pq ? QString("PQ") : path == hlg ? QString("HLG") : QString(); };
    Timeline tl;
    tl.video.resize(2);
    tl.video[0].clips << clip(1, pq, 0, 50);
    tl.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;
    CHECK(Exporter::hdrPassThrough(tl, 0, 50, hdrOf) == HdrTone::Transfer::Pq);
    tl.video[0].clips[0].inputColorSpace = InputColorSpace::Auto; // mapped to SDR (the default)
    CHECK(Exporter::hdrPassThrough(tl, 0, 50, hdrOf) == HdrTone::Transfer::None);
    tl.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;
    Timeline mixed = tl;
    mixed.video[1].clips << clip(2, sdr, 10, 20); // SDR picture on top
    CHECK(Exporter::hdrPassThrough(mixed, 0, 50, hdrOf) == HdrTone::Transfer::None);
    CHECK(Exporter::hdrPassThrough(mixed, 30, 50, hdrOf) == HdrTone::Transfer::Pq); // (outside the range)
    mixed.video[1].hidden = true;
    CHECK(Exporter::hdrPassThrough(mixed, 0, 50, hdrOf) == HdrTone::Transfer::Pq);
    Timeline both = tl;
    both.video[0].clips << clip(3, hlg, 50, 50);
    both.video[0].clips[1].inputColorSpace = InputColorSpace::Unchanged;
    CHECK(Exporter::hdrPassThrough(both, 0, 100, hdrOf) == HdrTone::Transfer::None); // PQ and HLG

    // Compound clips: their sequence's pictures count (an SDR file inside: not passed through)
    {
        Timeline inner;
        inner.video.resize(1);
        inner.video[0].clips << clip(5, pq, 0, 50);
        inner.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;
        Timeline outer;
        outer.video.resize(1);
        Clip comp = clip(6, QString(), 0, 50);
        comp.kind = ClipKind::Compound;
        comp.sequenceId = 9;
        outer.video[0].clips << comp;
        auto nested = std::make_shared<NestedTimelines>();
        nested->insert(9, inner);
        outer.nested = nested;
        CHECK(Exporter::hdrPassThrough(outer, 0, 50, hdrOf) == HdrTone::Transfer::Pq);
        inner.video[0].clips << clip(7, sdr, 50, 20);
        nested = std::make_shared<NestedTimelines>();
        nested->insert(9, inner);
        outer.nested = nested;
        CHECK(Exporter::hdrPassThrough(outer, 0, 50, hdrOf) == HdrTone::Transfer::None);
    }
    // x265 of the extension: the HDR10 parameters join its x265-params
    {
        ExternalEncoder::Params ep;
        ep.program = "ffmpeg";
        ep.codec = "libx265";
        ep.width = 640;
        ep.height = 360;
        ep.output = "/x/o.nut";
        ep.x265Hdr = "master-display=G(1,2)B(3,4)R(5,6)WP(7,8)L(9,10):max-cll=1000,400";
        const QString args = ExternalEncoder::arguments(ep).join(' ');
        CHECK(args.contains("log-level=error:master-display=G(1,2)") && args.contains("max-cll=1000,400"));
        ep.options = {{"x265-params", "rc-lookahead=10"}};
        CHECK(ExternalEncoder::arguments(ep).join(' ').contains("rc-lookahead=10:log-level=error:master-display="));
    }

    // PQ in H.265 10 bit: tagged PQ/BT.2020 with the source's mastering display and content light
    Project p;
    ExportSettings s = settingsFor(p, tl, {{pq, "PQ"}}, tmp.filePath("out-pq.mp4"), "h265-10");
    CHECK(s.hdr == HdrTone::Transfer::Pq && s.hdrSource == pq);
    if (run(tl, s)) {
        const QString tags = probe(s.path, "stream=color_transfer,color_primaries,color_space:stream_side_data");
        std::printf("  PQ: %s\n", qPrintable(QString(tags).replace('\n', ' ')));
        CHECK(tags.contains("color_transfer=smpte2084"));
        CHECK(tags.contains("color_primaries=bt2020"));
        CHECK(tags.contains("color_space=bt2020nc"));
        CHECK(tags.contains("Mastering display metadata"));
        CHECK(tags.contains("max_content=1000") && tags.contains("max_average=400"));
    }
    // A project that never scanned its files (the CLI's): the file itself says PQ
    Project pc;
    CHECK(settingsFor(pc, tl, {{pq, ""}}, tmp.filePath("x.mp4"), "h265-10").hdr == HdrTone::Transfer::Pq);
    // HLG in ProRes (MOV): tagged HLG
    Project p2;
    Timeline hl;
    hl.video.resize(1);
    hl.video[0].clips << clip(1, hlg, 0, 50);
    hl.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;
    s = settingsFor(p2, hl, {{hlg, "HLG"}}, tmp.filePath("out-hlg.mov"), "proresproxy");
    if (run(hl, s)) {
        const QString tags = probe(s.path, "stream=color_transfer,color_primaries");
        CHECK(tags.contains("color_transfer=arib-std-b67") && tags.contains("color_primaries=bt2020"));
    }
    // 8-bit H.264: SDR tags, the note says to take a 10-bit format
    Project p3;
    s = settingsFor(p3, tl, {{pq, "PQ"}}, tmp.filePath("out-8bit.mp4"), "h264");
    QString note;
    if (run(tl, s, &note)) {
        CHECK(!probe(s.path, "stream=color_transfer").contains("smpte2084"));
        CHECK(note.contains("10-Bit"));
    }
    // Mapped to SDR: an SDR file
    Project p4;
    Timeline mapped = tl;
    mapped.video[0].clips[0].inputColorSpace = InputColorSpace::Auto;
    s = settingsFor(p4, mapped, {{pq, "PQ"}}, tmp.filePath("out-sdr.mp4"), "h265-10");
    CHECK(s.hdr == HdrTone::Transfer::None);
    if (run(mapped, s)) CHECK(!probe(s.path, "stream=color_transfer").contains("smpte2084"));
    return Check::result();
}
