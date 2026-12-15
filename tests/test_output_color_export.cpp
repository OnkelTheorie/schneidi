// SPDX-License-Identifier: AGPL-3.0-only
// Export output color space (0.29 color management, step C4):
// - Full export of a short SDR Rec.709 clip to Auto, Rec.2020 (8-bit and 10-bit), HLG (10-bit), PQ (10-bit)
//   read back by our Video::Reader (primaries, transfer, matrix tags; no invented mastering/CLL metadata for PQ)
// - Auto input decode (HdrTone) of the exported HLG and PQ files matches the HdrTone-curved SDR original closely
//   (measured difference printed and checked)
// - Refusal messages: HLG/PQ with 8-bit format refused before rendering; HDR pass-through wins (conflicting
//   outputColor refused, matching transfer succeeds as pass-through with source metadata)
// - Auto export bit-identical to default ExportSettings; SmartRender disabled for non-Auto output
// - Preset and RenderSettings JSON round trip, DeliverPanel UI (combo items, 8-bit HDR disabled + tooltip,
//   hidden for audio/GIF/image sequence, preset save/reload)
// - CLI `render` output_color (auto|rec2020|hlg|pq) and refusals

#include "check.h"

#include "cli/Commands.h"
#include "core/ColorSpace.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/RenderJob.h"
#include "engine/ColorTransform.h"
#include "engine/Exporter.h"
#include "engine/ExternalEncoder.h"
#include "engine/HdrTone.h"
#include "engine/RenderQueue.h"
#include "engine/video/Convert.h"
#include "engine/video/Reader.h"
#include "ui/DeliverPanel.h"
#include "ui/RenderQueuePanel.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

const ProjectFormat kFmt{320, 180, {25, 1}};
constexpr int kFrames = 15;

// 6 vertical color bars across 320x180 (white, mid-grey, red, green, blue, warm orange)
struct Patch {
    const char* name;
    int r, g, b;
};
constexpr std::array<Patch, 6> kPatches = {{
    {"white", 255, 255, 255},
    {"grey", 128, 128, 128},
    {"red", 220, 40, 40},
    {"green", 40, 200, 40},
    {"blue", 40, 60, 220},
    {"orange", 210, 150, 90},
}};

QImage makeChartImage()
{
    QImage img(kFmt.width, kFmt.height, QImage::Format_RGBA8888);
    const int n = int(kPatches.size());
    for (int y = 0; y < img.height(); ++y) {
        uint8_t* row = img.scanLine(y);
        for (int x = 0; x < img.width(); ++x) {
            const int idx = std::min(n - 1, x * n / img.width());
            const Patch& p = kPatches[size_t(idx)];
            row[4 * x + 0] = uint8_t(p.r);
            row[4 * x + 1] = uint8_t(p.g);
            row[4 * x + 2] = uint8_t(p.b);
            row[4 * x + 3] = 255;
        }
    }
    return img;
}

Clip makeClip(int id, const QString& path, int length = kFrames)
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = 0;
    c.in = 0;
    c.out = length - 1;
    return c;
}

QString ffprobe(const QString& path, const QString& entries)
{
    QProcess p;
    p.start("ffprobe", {"-v", "error", "-select_streams", "v:0", "-show_entries", entries, "-of", "default=nw=1", path});
    p.waitForFinished(30000);
    return QString::fromUtf8(p.readAllStandardOutput());
}

bool runExport(const Timeline& tl, const ExportSettings& s, QString* errorOut = nullptr, int* copiedPct = nullptr)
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
    QString err;
    if (!ex.start(tl, s, &err)) {
        if (errorOut) *errorOut = err;
        return false;
    }
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    loop.exec();
    if (errorOut && !ok) *errorOut = message;
    if (copiedPct) *copiedPct = ex.copiedPercent();
    return ok;
}

// Sample the center pixel of each of the 6 vertical bars in an RGBA8 buffer
std::array<std::array<int, 3>, 6> samplePatches(const std::vector<uint8_t>& rgba, int w, int h)
{
    std::array<std::array<int, 3>, 6> out{};
    const int cy = h / 2;
    const int n = int(kPatches.size());
    for (int i = 0; i < n; ++i) {
        const int cx = (i * w + (i + 1) * w) / (2 * n);
        const uint8_t* p = rgba.data() + (size_t(cy) * w + cx) * 4;
        out[size_t(i)] = {p[0], p[1], p[2]};
    }
    return out;
}

// Expected 8-bit SDR RGB after HdrTone's curve (gain 0.6 + shoulder) applied to linear BT.709 of an SDR pixel
std::array<int, 3> afterHdrToneCurve(const std::array<int, 3>& sdr)
{
    double rgb[3] = {
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, sdr[0] / 255.0),
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, sdr[1] / 255.0),
        ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, sdr[2] / 255.0),
    };
    HdrTone::toneMapRec709(rgb);
    std::array<int, 3> out{};
    for (int c = 0; c < 3; ++c)
        out[size_t(c)] = int(std::lround(ColorTransform::encodeTransfer(ColorTransform::Transfer::Bt1886, rgb[c]) * 255.0));
    return out;
}

QJsonObject runCli(const QString& name, const QJsonObject& raw, QString* errCode = nullptr, QString* errMsg = nullptr)
{
    const Cli::Command* cmd = Cli::find(name);
    if (!cmd) return {};
    Cli::Context ctx;
    try {
        return cmd->run(Cli::normalize(*cmd, raw), ctx);
    } catch (const Cli::Error& e) {
        if (errCode) *errCode = e.code;
        if (errMsg) *errMsg = e.message;
        return {};
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("output_color_export");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg nicht gefunden");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    Check::initEngine();
    QFile::remove(RenderPresets::userFile());

    // Build a clean SDR BT.709 H.264 clip from our synthetic color-bar chart
    const QString chartPng = tmp.filePath("chart.png");
    CHECK(makeChartImage().save(chartPng));
    const QString sdrClip = Check::makeMedia(
        tmp.filePath("sdr.mp4"),
        {"-loop", "1", "-i", chartPng, "-t", "0.6", "-r", "25", "-vf", "scale=out_color_matrix=bt709", "-c:v",
         "libx264", "-crf", "10", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709",
         "-color_trc", "bt709"});
    // And a PQ HDR10 clip with mastering display + CLL metadata for pass-through tests
    const QString pqClip = Check::makeMedia(
        tmp.filePath("pq.mp4"),
        {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=0.6", "-pix_fmt", "yuv420p10le", "-c:v", "libx265",
         "-x265-params",
         "log-level=error:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:"
         "master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1):max-cll=1000,400",
         "-color_primaries", "bt2020", "-color_trc", "smpte2084", "-colorspace", "bt2020nc"});
    if (!CHECK(!sdrClip.isEmpty() && !pqClip.isEmpty())) return Check::result();

    // Read the actual decoded SDR clip patches as the baseline (after source H.264 encoding)
    std::array<std::array<int, 3>, 6> sdrBaseline{};
    {
        const auto reader = Video::Reader::open(sdrClip);
        if (CHECK(reader != nullptr)) {
            const auto pic = reader->picture(5);
            if (CHECK(pic && pic->frame)) {
                std::vector<uint8_t> rgba(size_t(kFmt.width) * kFmt.height * 4);
                CHECK(Video::toRgba(*pic, reader->info(), rgba.data(), kFmt.width, kFmt.height, false));
                sdrBaseline = samplePatches(rgba, kFmt.width, kFmt.height);
            }
        }
    }

    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << makeClip(1, sdrClip);

    // 1. Auto export: default behaviour, bit-identical to explicit OutputColorSpace::Auto
    {
        ExportSettings sDefault;
        sDefault.path = tmp.filePath("auto_default.mp4");
        sDefault.format = kFmt;
        sDefault.videoCodec = "libx264";
        sDefault.pixFmt = "yuv420p";
        sDefault.audioCodec.clear();
        sDefault.crf = 18;
        sDefault.threads = 1;
        sDefault.smartRender = false;
        ExportSettings sAuto = sDefault;
        sAuto.path = tmp.filePath("auto_explicit.mp4");
        sAuto.outputColor = OutputColorSpace::Auto;
        QString err1, err2;
        CHECK(runExport(tl, sDefault, &err1));
        CHECK(runExport(tl, sAuto, &err2));
        QFile f1(sDefault.path), f2(sAuto.path);
        if (CHECK(f1.open(QIODevice::ReadOnly) && f2.open(QIODevice::ReadOnly))) {
            const QByteArray b1 = f1.readAll(), b2 = f2.readAll();
            CHECK(!b1.isEmpty());
            CHECK_EQ(b1, b2); // Auto bit-identical to default
        }
        const auto reader = Video::Reader::open(sAuto.path);
        if (CHECK(reader != nullptr)) {
            CHECK_EQ(reader->info().colorspace, 709);
            CHECK_EQ(reader->info().colorPrimaries, 709);
            CHECK_EQ(reader->info().colorTrc, int(AVCOL_TRC_BT709));
            CHECK(!reader->info().tone.active());
        }
    }

    // 2. Rec.2020 SDR (8-bit allowed; SmartRender must stay off) and Rec.2020 SDR (10-bit)
    for (const bool tenBit : {false, true}) {
        ExportSettings s;
        s.path = tmp.filePath(tenBit ? "out_rec2020_10.mp4" : "out_rec2020_8.mp4");
        s.format = kFmt;
        s.videoCodec = tenBit ? "libx265" : "libx264";
        s.pixFmt = tenBit ? "yuv420p10le" : "yuv420p";
        s.audioCodec.clear();
        s.crf = 14;
        s.smartRender = true; // must be disabled for non-Auto
        s.outputColor = OutputColorSpace::Rec2020;
        QString err;
        int copied = -1;
        if (!CHECK(runExport(tl, s, &err, &copied))) {
            std::printf("       rec2020 (%s) failed: %s\n", tenBit ? "10-bit" : "8-bit", qPrintable(err));
            continue;
        }
        CHECK_EQ(copied, 0);
        const auto reader = Video::Reader::open(s.path);
        if (CHECK(reader != nullptr)) {
            const Video::Info& info = reader->info();
            CHECK_EQ(info.colorspace, 2020);
            CHECK_EQ(info.colorPrimaries, 2020);
            CHECK_EQ(info.colorTrc, int(AVCOL_TRC_BT2020_10));
            CHECK(!info.tone.active());
            // Explicit Rec.2020 SDR input decode recovers the SDR original closely
            const auto pic = reader->picture(5);
            if (CHECK(pic && pic->frame)) {
                Video::Info recInfo = info;
                recInfo.inputColorSpace = InputColorSpace::Rec2020Sdr;
                std::vector<uint8_t> rgba(size_t(kFmt.width) * kFmt.height * 4);
                CHECK(Video::toRgba(*pic, recInfo, rgba.data(), kFmt.width, kFmt.height, false));
                const auto got = samplePatches(rgba, kFmt.width, kFmt.height);
                int maxDiff = 0;
                for (size_t i = 0; i < kPatches.size(); ++i)
                    for (int c = 0; c < 3; ++c)
                        maxDiff = std::max(maxDiff, std::abs(got[i][size_t(c)] - sdrBaseline[i][size_t(c)]));
                std::printf("       Rec.2020 (%s) round-trip max diff: %d / 255\n", tenBit ? "10-bit" : "8-bit",
                            maxDiff);
                // 8 bit is too coarse for this way back: a dark Rec.709 channel of a saturated color is a small difference
                // of large Rec.2020 values (ideal maths + rounding alone: green 40,200,41 -> 29,200,40). So 8 bit is
                // compared in the space the file stores, where a rounding step stays a step.
                if (!tenBit) {
                    const auto m = ColorTransform::fromRec709Matrix(ColorTransform::Primaries::Rec2020);
                    const auto stored = [&m](const std::array<int, 3>& rgb) {
                        std::array<double, 3> out{};
                        for (size_t r = 0; r < 3; ++r) {
                            double l = 0;
                            for (size_t c = 0; c < 3; ++c)
                                l += m[r][c] * ColorTransform::decodeTransfer(ColorTransform::Transfer::Bt1886, rgb[c] / 255.0);
                            out[r] = 255.0 * ColorTransform::encodeTransfer(ColorTransform::Transfer::Bt1886, l);
                        }
                        return out;
                    };
                    double storedDiff = 0;
                    for (size_t i = 0; i < kPatches.size(); ++i) {
                        const auto a = stored(got[i]), b = stored(sdrBaseline[i]);
                        for (size_t c = 0; c < 3; ++c) storedDiff = std::max(storedDiff, std::abs(a[c] - b[c]));
                    }
                    std::printf("       as stored (Rec.2020): %.1f / 255\n", storedDiff);
                    CHECK(storedDiff <= 3);
                    continue;
                }
                CHECK(maxDiff <= 4);
            }
        }
    }

    // 3. HLG and PQ (10-bit H.265): tags by our Reader, no invented PQ metadata, Auto input decode matches HdrTone curve
    for (OutputColorSpace sp : {OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
        const bool isPq = sp == OutputColorSpace::Pq;
        ExportSettings s;
        s.path = tmp.filePath(isPq ? "out_pq.mp4" : "out_hlg.mp4");
        s.format = kFmt;
        s.videoCodec = "libx265";
        s.pixFmt = "yuv420p10le";
        s.audioCodec.clear();
        s.crf = 12;
        s.outputColor = sp;
        QString err;
        if (!CHECK(runExport(tl, s, &err))) {
            std::printf("       %s export failed: %s\n", ColorSpace::id(sp), qPrintable(err));
            continue;
        }
        const auto reader = Video::Reader::open(s.path);
        if (CHECK(reader != nullptr)) {
            const Video::Info& info = reader->info();
            CHECK_EQ(info.colorspace, 2020);
            CHECK_EQ(info.colorPrimaries, 2020);
            CHECK_EQ(info.colorTrc, int(isPq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67));
            CHECK(info.tone.transfer == (isPq ? HdrTone::Transfer::Pq : HdrTone::Transfer::Hlg));
            CHECK(info.tone.bt2020);
            if (isPq) {
                const QString sd = ffprobe(s.path, "stream_side_data");
                CHECK(!sd.contains("Mastering display metadata"));
                CHECK(!sd.contains("Content light level"));
            }
            const auto pic = reader->picture(5);
            if (CHECK(pic && pic->frame)) {
                // Check raw 10-bit white anchor on the white bar center
                const int wx = kFmt.width / (2 * int(kPatches.size()));
                const int wy = kFmt.height / 2;
                const auto* yRow =
                    reinterpret_cast<const uint16_t*>(pic->frame->data[0] + size_t(wy) * pic->frame->linesize[0]);
                const int whiteY = yRow[wx];
                const int expectWhiteY = isPq ? 573 : 721;
                if (!CHECK(std::abs(whiteY - expectWhiteY) <= 4))
                    std::printf("       %s white 10-bit Y=%d (want ~%d)\n", ColorSpace::id(sp), whiteY, expectWhiteY);

                // Auto input decode (HdrTone) matches HdrTone-curved SDR original closely
                std::vector<uint8_t> rgba(size_t(kFmt.width) * kFmt.height * 4);
                CHECK(Video::toRgba(*pic, info, rgba.data(), kFmt.width, kFmt.height, false));
                const auto got = samplePatches(rgba, kFmt.width, kFmt.height);
                int maxDiff = 0;
                double sumDiff = 0;
                for (size_t i = 0; i < kPatches.size(); ++i) {
                    const auto want = afterHdrToneCurve(sdrBaseline[i]);
                    for (int c = 0; c < 3; ++c) {
                        const int d = std::abs(got[i][size_t(c)] - want[size_t(c)]);
                        maxDiff = std::max(maxDiff, d);
                        sumDiff += d;
                    }
                }
                const double meanDiff = sumDiff / (kPatches.size() * 3);
                std::printf("       %s Auto decode vs HdrTone(SDR): mean=%.2f, max=%d / 255 (white 10-bit Y=%d)\n",
                            ColorSpace::id(sp), meanDiff, maxDiff, whiteY);
                CHECK(maxDiff <= 4);
            }
        }
    }

    // 4. Refusal messages: HLG/PQ on 8-bit format; HDR pass-through conflicts vs matching transfer
    {
        for (OutputColorSpace sp : {OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
            ExportSettings s;
            s.path = tmp.filePath("refuse_8bit.mp4");
            s.format = kFmt;
            s.videoCodec = "libx264";
            s.pixFmt = "yuv420p";
            s.audioCodec.clear();
            s.outputColor = sp;
            QString err;
            CHECK(!runExport(tl, s, &err));
            CHECK(err.contains("10-Bit"));
            CHECK(!QFileInfo::exists(s.path));
        }

        // A pixel format only swscale writes: refused, or the file would be tagged BT.2020 with unconverted pixels
        {
            ExportSettings s;
            s.path = tmp.filePath("refuse_440.mkv");
            s.format = kFmt;
            s.videoCodec = "ffv1";
            s.pixFmt = "yuv440p";
            s.audioCodec.clear();
            s.outputColor = OutputColorSpace::Rec2020;
            QString err;
            CHECK(!runExport(tl, s, &err));
            CHECK(err.contains("Pixelformat"));
            CHECK(!QFileInfo::exists(s.path));
        }

        // HDR pass-through timeline (PQ clip with InputColorSpace::Unchanged)
        Timeline hdrTl;
        hdrTl.video.resize(1);
        hdrTl.video[0].clips << makeClip(1, pqClip);
        hdrTl.video[0].clips[0].inputColorSpace = InputColorSpace::Unchanged;

        ExportSettings base;
        base.format = kFmt;
        base.videoCodec = "libx265";
        base.pixFmt = "yuv420p10le";
        base.audioCodec.clear();
        base.hdr = HdrTone::Transfer::Pq;
        base.hdrSource = pqClip;

        // Conflicting outputColor (HLG and Rec2020) must be refused before rendering
        for (OutputColorSpace bad : {OutputColorSpace::Hlg, OutputColorSpace::Rec2020}) {
            ExportSettings s = base;
            s.path = tmp.filePath("refuse_pt.mp4");
            s.outputColor = bad;
            QString err;
            CHECK(!runExport(hdrTl, s, &err));
            CHECK(err.contains("PQ") && err.contains(ColorSpace::label(bad)));
            CHECK(!QFileInfo::exists(s.path));
        }
        // Matching transfer with 8-bit format refused
        {
            ExportSettings s = base;
            s.path = tmp.filePath("refuse_pt_8bit.mp4");
            s.videoCodec = "libx264";
            s.pixFmt = "yuv420p";
            s.outputColor = OutputColorSpace::Pq;
            QString err;
            CHECK(!runExport(hdrTl, s, &err));
            CHECK(err.contains("10-Bit"));
        }
        // Matching transfer with 10-bit format succeeds as pass-through and preserves source metadata
        {
            ExportSettings s = base;
            s.path = tmp.filePath("ok_pt_pq.mp4");
            s.outputColor = OutputColorSpace::Pq;
            QString err;
            if (CHECK(runExport(hdrTl, s, &err))) {
                const QString tags = ffprobe(s.path, "stream=color_transfer,color_primaries,color_space:stream_side_data");
                CHECK(tags.contains("color_transfer=smpte2084"));
                CHECK(tags.contains("color_primaries=bt2020"));
                CHECK(tags.contains("Mastering display metadata"));
                CHECK(tags.contains("max_content=1000") && tags.contains("max_average=400"));
            }
        }
        // ExternalEncoder (x265 extension): carries BT.2020 + PQ/HLG/BT2020-10 tags without inventing master-display/max-cll
        for (AVColorTransferCharacteristic trc : {AVCOL_TRC_BT2020_10, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_SMPTE2084}) {
            ExternalEncoder::Params ep;
            ep.program = "ffmpeg";
            ep.codec = "libx265";
            ep.width = 320;
            ep.height = 180;
            ep.pixFmt = AV_PIX_FMT_YUV420P10LE;
            ep.matrix = AVCOL_SPC_BT2020_NCL;
            ep.primaries = AVCOL_PRI_BT2020;
            ep.transfer = trc;
            ep.range = AVCOL_RANGE_MPEG;
            ep.output = "/x/o.nut";
            const QString args = ExternalEncoder::arguments(ep).join(' ');
            const QString trcName = QString::fromLatin1(av_color_transfer_name(trc));
            CHECK(args.contains("-color_primaries:v bt2020"));
            CHECK(args.contains("-colorspace:v bt2020nc"));
            CHECK(args.contains("-color_trc:v " + trcName));
            CHECK(!args.contains("master-display") && !args.contains("max-cll"));
        }
    }

    // 5. RenderSettings JSON & DeliverPanel UI + preset round trip
    {
        for (OutputColorSpace sp :
             {OutputColorSpace::Auto, OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
            RenderSettings rs;
            rs.format = ColorSpace::isHdr(sp) ? "h265-10" : "h264";
            rs.outputColor = sp;
            const QJsonObject j = rs.toJson();
            CHECK_EQ(j.contains("outputColor"), sp != OutputColorSpace::Auto);
            CHECK(RenderSettings::fromJson(j) == rs);
        }

        Project proj;
        proj.load(ProjectData{kFmt, 0, {}, {}, tl, 10, 0});
        DeliverPanel panel(&proj);
        auto* fmt = panel.findChild<QComboBox*>("renderFormat");
        auto* color = panel.findChild<QComboBox*>("renderOutputColor");
        auto* smart = panel.findChild<QCheckBox*>("renderSmart");
        if (CHECK(fmt && color && smart)) {
            CHECK_EQ(color->count(), 4);
            CHECK_EQ(color->itemText(0), T("Automatisch (Rec.709)"));
            CHECK_EQ(color->itemText(1), QString("Rec.2020"));
            CHECK_EQ(color->itemText(2), QString("HDR – HLG"));
            CHECK_EQ(color->itemText(3), QString("HDR – PQ"));

            // 8-bit format (h264): combo visible, HDR entries disabled with tooltip
            fmt->setCurrentIndex(fmt->findData(QString("h264")));
            CHECK(color->isVisibleTo(&panel));
            auto* model = qobject_cast<QStandardItemModel*>(color->model());
            if (CHECK(model != nullptr)) {
                CHECK(model->item(0)->isEnabled());
                CHECK(model->item(1)->isEnabled());
                CHECK(!model->item(2)->isEnabled() && !model->item(2)->toolTip().isEmpty());
                CHECK(!model->item(3)->isEnabled() && !model->item(3)->toolTip().isEmpty());
            }
            // Rec.2020 on 8-bit disables smart render
            color->setCurrentIndex(color->findData(int(OutputColorSpace::Rec2020)));
            CHECK(panel.settings().outputColor == OutputColorSpace::Rec2020);
            CHECK(!smart->isEnabled() && !smart->isChecked());

            // 10-bit format (h265-10): HDR entries enabled
            fmt->setCurrentIndex(fmt->findData(QString("h265-10")));
            if (CHECK(model != nullptr)) {
                CHECK(model->item(2)->isEnabled());
                CHECK(model->item(3)->isEnabled());
            }
            color->setCurrentIndex(color->findData(int(OutputColorSpace::Pq)));
            CHECK(panel.settings().outputColor == OutputColorSpace::Pq);

            // Save user preset with PQ and reload in a fresh DeliverPanel
            CHECK(panel.savePreset("HDR PQ Test"));
            {
                DeliverPanel other(&proj);
                const int idx = int(other.presets().size()) - 1;
                CHECK(idx >= 0 && other.presets()[idx].name == "HDR PQ Test");
                other.selectPreset(idx);
                CHECK_EQ(other.settings().format, QString("h265-10"));
                CHECK(other.settings().outputColor == OutputColorSpace::Pq);
            }
            CHECK(panel.deletePreset(int(panel.presets().size()) - 1));

            // A review render is always Rec.709 (RenderQueue::makeReview): its job must not say PQ in the queue
            auto* review = panel.findChild<QCheckBox*>("renderReview");
            if (CHECK(review != nullptr)) {
                review->setChecked(true);
                CHECK(panel.addToQueue(false));
                const RenderJob job = proj.renderQueue().last();
                CHECK(job.review);
                CHECK(job.settings.outputColor == OutputColorSpace::Auto);
                review->setChecked(false);
                CHECK(panel.settings().outputColor == OutputColorSpace::Pq); // the choice itself stays
            }

            // Switching from 10-bit PQ to 8-bit resets output color back to Auto
            fmt->setCurrentIndex(fmt->findData(QString("h264")));
            CHECK(panel.settings().outputColor == OutputColorSpace::Auto);

            // Hidden for audio-only, GIF, and image sequences
            for (const char* nonVideo : {"wav", "gif", "png"}) {
                fmt->setCurrentIndex(fmt->findData(QString::fromLatin1(nonVideo)));
                CHECK(!color->isVisibleTo(&panel));
                CHECK(panel.settings().outputColor == OutputColorSpace::Auto);
            }
        }
    }

    // 6. CLI `render` output_color (valid + refusals)
    {
        const QString projPath = tmp.filePath("cli.schneidi");
        Project proj;
        proj.load(ProjectData{kFmt, 0, {{sdrClip, "sdr.mp4", kFrames, true, false, false}}, {}, tl, 10, 0});
        QString saveError;
        CHECK(ProjectFile::save(proj.data(), projPath, &saveError));

        // Valid PQ render via CLI
        QString code, msg;
        const QString cliPq = tmp.filePath("cli_pq.mp4");
        const QJsonObject rPq = runCli("render",
                                       {{"project", projPath},
                                        {"out", cliPq},
                                        {"format", "h265-10"},
                                        {"encoder", "software"},
                                        {"output_color", "pq"},
                                        {"overwrite", true}},
                                       &code, &msg);
        if (!CHECK(code.isEmpty() && QFileInfo::exists(cliPq)))
            std::printf("       CLI PQ failed: %s %s\n", qPrintable(code), qPrintable(msg));
        CHECK_EQ(rPq["output_color"].toString(), QString("pq"));
        const auto reader = Video::Reader::open(cliPq);
        if (CHECK(reader != nullptr)) {
            CHECK_EQ(reader->info().colorTrc, int(AVCOL_TRC_SMPTE2084));
            CHECK_EQ(reader->info().colorPrimaries, 2020);
        }

        // Valid Rec.2020 8-bit render via CLI
        code.clear();
        const QString cli2020 = tmp.filePath("cli_2020.mp4");
        const QJsonObject r2020 = runCli("render",
                                         {{"project", projPath},
                                          {"out", cli2020},
                                          {"format", "h264"},
                                          {"encoder", "software"},
                                          {"output_color", "rec2020"},
                                          {"overwrite", true}},
                                         &code, &msg);
        CHECK(code.isEmpty() && QFileInfo::exists(cli2020));
        CHECK_EQ(r2020["output_color"].toString(), QString("rec2020"));

        // Refusals: 8-bit PQ, audio-only, GIF, invalid value
        code.clear();
        runCli("render", {{"project", projPath}, {"out", tmp.filePath("bad1.mp4")}, {"format", "h264"}, {"output_color", "pq"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));
        code.clear();
        runCli("render", {{"project", projPath}, {"out", tmp.filePath("bad2.wav")}, {"format", "wav"}, {"output_color", "rec2020"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));
        code.clear();
        runCli("render", {{"project", projPath}, {"out", tmp.filePath("bad3.gif")}, {"format", "gif"}, {"output_color", "rec2020"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));
        code.clear();
        runCli("render", {{"project", projPath}, {"out", tmp.filePath("bad4.mp4")}, {"format", "h264"}, {"output_color", "bogus"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));
        // A review video is always Rec.709: asking for another color space is refused, not ignored
        code.clear();
        runCli("render",
               {{"project", projPath}, {"out", tmp.filePath("bad5.mp4")}, {"format", "h265-10"}, {"review", "video"}, {"output_color", "pq"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));

        code.clear(); // (Rec.2020 passes the 10-bit rule: refused for the review alone)
        runCli("render",
               {{"project", projPath}, {"out", tmp.filePath("bad6.mp4")}, {"format", "h264"}, {"review", "video"}, {"output_color", "rec2020"}},
               &code, &msg);
        CHECK_EQ(code, QString("BAD_ARGUMENT"));

        // A preset with PQ, then an 8-bit format: the color space goes back to Auto (like the Deliver page), with a note
        RenderPreset hdr;
        hdr.name = "HDR PQ CLI";
        hdr.settings.format = "h265-10";
        hdr.settings.outputColor = OutputColorSpace::Pq;
        RenderPresets::saveUser({hdr});
        for (const bool asReview : {false, true}) {
            code.clear();
            msg.clear();
            const QString file = tmp.filePath(asReview ? "preset_review.mp4" : "preset_8bit.mp4");
            QJsonObject args{{"project", projPath}, {"out", file}, {"preset", hdr.name}, {"encoder", "software"}};
            if (asReview) args["review"] = "video";
            else args["format"] = "h264";
            const QJsonObject r = runCli("render", args, &code, &msg);
            if (!CHECK(code.isEmpty())) std::printf("       preset: %s %s\n", qPrintable(code), qPrintable(msg));
            CHECK(!r.contains("output_color"));
            CHECK(QJsonDocument(r).toJson().contains("output_color")); // named in the notes
            const auto sdr = Video::Reader::open(file);
            if (CHECK(sdr != nullptr)) CHECK(sdr->info().colorTrc != int(AVCOL_TRC_SMPTE2084));
        }
    }

    return Check::result();
}
