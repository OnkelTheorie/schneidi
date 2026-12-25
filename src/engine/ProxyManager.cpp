// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/ProxyManager.h"
#include "engine/HdrTone.h"
#include "core/AppPaths.h"
#include "engine/Bundle.h"

#include "core/I18n.h"
#include "engine/Background.h"
#include "engine/NetworkDrive.h"
#include "engine/ReadPace.h"
#include "engine/HardwareEncoders.h"
#include "engine/MediaProbe.h"
#include "engine/OpenMedia.h"
#include "engine/ProxyCleanup.h"
#include "engine/video/Reader.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRandomGenerator>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <mutex>
#include <optional>
#include <vector>

namespace {

constexpr const char* kSettingKey = "playback/useProxy";
constexpr const char* kImportKey = "proxy/onImport";
constexpr const char* kQualityKey = "proxy/quality";
constexpr const char* kEncoderKey = "proxy/encoder";
// quality() is asked for every proxy lookup (preview, thumbnails): read the setting once. -1 = not read yet
std::atomic<int> g_quality{-1};

// What ffmpeg needs to know about the source; read with the own decoder (engine/video/Reader), which interprets the
// file the way the preview does (same frame rate, same color matrix)
struct SourceInfo {
    bool ok = false;
    bool hasVideo = false;
    int rateNum = 0, rateDen = 0;
    int colorspace = 709; // 601/709/240/2020/2021
    HdrTone::Tone tone;   // HDR transfer: the proxy keeps the signal and says so (the preview maps it like the original's)
    bool fullRange = false;
    bool alpha = false; // transparent pixels (VP8/VP9 with alpha, ProRes 4444, PNG/QuickTime RLE in MOV)
    QString decoder;    // the reader's (libvpx-vp9 for VP9 with alpha)
    double seconds = 0;
    int width = 0, height = 0; // the picture's pixels
    bool interlaced = false;
    QString parity = QStringLiteral("auto"); // interlaced: the field shown first ("tff", "bff"; "auto": not known)
};

struct ProxyJob {
    QString error;
    QStringList args;         // ffmpeg arguments (hardware when chosen and available, else software)
    QString hardwareCodec;    // non-empty when `args` use a hardware encoder
    QStringList softwareArgs; // fallback software ffmpeg arguments when `hardwareCodec` is non-empty
    double durationUs = 0;
    bool network = false; // the original lies on a network drive
};

// Hardware H.264 codec actually used for `spec`, empty = software (alpha stays VP9)
QString effectiveHardwareCodec(const ProxyManager::ProxySpec& spec)
{
    if (spec.alpha || spec.encoderMode == ProxyManager::Encoder::Software || spec.hardwareBroken) return {};
    if (spec.hardwareCodec == "h264_vaapi" && spec.vaapiDevice.isEmpty()) return {};
    if (spec.hardwareCodec == "h264_nvenc" || spec.hardwareCodec == "h264_qsv"
        || spec.hardwareCodec == "h264_vaapi" || spec.hardwareCodec == "h264_amf")
        return spec.hardwareCodec;
    return {};
}

// Whether a decoded picture really has see-through pixels. Alpha formats are also written fully opaque (ProRes 4444
// from many editors, screen recordings in bgra, palette video): those keep the fast H.264 proxy (VP9 with alpha
// encodes ~2.5x and decodes ~3x slower). Every 8th row is enough for a picture with transparent parts.
bool seeThrough(const AVFrame* f)
{
    const AVPixFmtDescriptor* d = f ? av_pix_fmt_desc_get(AVPixelFormat(f->format)) : nullptr;
    if (!d || !(d->flags & AV_PIX_FMT_FLAG_ALPHA) || f->width <= 0 || f->height <= 0) return false;
    if (d->flags & AV_PIX_FMT_FLAG_PAL) { // palette entries are ARGB words: any used one below 255
        const auto* pal = reinterpret_cast<const uint32_t*>(f->data[1]);
        for (int y = 0; y < f->height; y += 8)
            for (int x = 0; x < f->width; ++x)
                if ((pal[f->data[0][size_t(y) * f->linesize[0] + x]] >> 24) != 0xff) return true;
        return false;
    }
    const int c = d->nb_components - 1; // the alpha component comes last (yuva, rgba/argb/bgra, gbrap, ya)
    const uint32_t opaque = (1u << d->comp[c].depth) - 1;
    std::vector<uint32_t> row(size_t(f->width));
    for (int y = 0; y < f->height; y += 8) {
        av_read_image_line2(row.data(), const_cast<const uint8_t**>(f->data), f->linesize, d, 0, y, c, f->width, 0, 4);
        for (uint32_t a : row)
            if (a < opaque) return true;
    }
    return false;
}

SourceInfo probeSource(const QString& path)
{
    SourceInfo s;
    // Still pictures need no proxy (and files without a moving picture)
    const std::optional<MediaInfo> media = MediaProbe::read(path, FrameRate{25, 1});
    if (media && (media->isImage || !media->hasVideo)) return s;
    Video::Reader::Options options;
    options.hardware = false; // only the stream's description is read
    options.deinterlace = false; // the first picture as decoded: is it interlaced?
    const std::unique_ptr<Video::Reader> reader = Video::Reader::open(path, options);
    if (!reader) return s;
    const Video::Info& in = reader->info();
    s.ok = true;
    s.hasVideo = true;
    // The highest frame rate with variable frame rate (r_frame_rate as the preview counts it): CFR only duplicates
    s.rateNum = in.frameRate.num;
    s.rateDen = in.frameRate.den;
    s.width = in.width;
    s.height = in.height;
    s.colorspace = in.colorspace; // a guess by picture size already when the file states none
    s.fullRange = in.fullRange;
    s.tone = in.tone;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(in.format);
    // Alpha only when the first picture shows it (an alpha format alone says little, see seeThrough)
    if (desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA)) {
        const std::shared_ptr<const Video::Picture> first = reader->picture(0);
        s.alpha = first && seeThrough(first->frame);
    }
    // Interlaced: from the stream's field order, else (not stated) from the first picture
    if (in.fieldOrder != AV_FIELD_UNKNOWN) {
        s.interlaced = in.fieldOrder != AV_FIELD_PROGRESSIVE;
    } else if (const std::shared_ptr<const Video::Picture> first = reader->picture(0)) {
        s.interlaced = !first->progressive;
    }
    // The field shown first: as the decoder flags the first picture, else as the stream states it (see
    // Video::topFieldShownFirst; the reader's pictures carry the same answer)
    if (s.interlaced) {
        const std::shared_ptr<const Video::Picture> first = reader->picture(0);
        const std::optional<bool> top = Video::topFieldShownFirst(first ? first->frame : nullptr, in.fieldOrder);
        s.parity = top ? (*top ? "tff" : "bff") : "auto";
    }
    s.decoder = in.codec;
    if (media) s.seconds = media->length / 25.0;
    else if (in.duration > 0) s.seconds = double(in.duration) / 1e6; // AV_TIME_BASE units
    return s;
}

// ffmpeg names for the color matrix (colorspace numbers 601/709/…) (the proxy gets the matrix of the original as tag,
// otherwise a 540p image without tag is taken for BT.601 and the colors shift)
const char* ffColorspace(int cs)
{
    switch (cs) {
    case 601: return "smpte170m";
    case 240: return "smpte240m";
    case 2020: return "bt2020nc";
    default: return "bt709";
    }
}

// Filters an ffmpeg program lists (`ffmpeg -filters`), cached per file and modification time. Only a listing that
// worked is kept: a failed or timed-out one (a virus scanner holding the program, a slow first start) is tried again
// next time instead of leaving the program without deinterlacing for the process's life.
QStringList listFilters(const QString& program)
{
    static std::mutex mutex;
    static QHash<QString, QStringList> cache;
    const QFileInfo info(program);
    const QString key = info.absoluteFilePath() + '|' + QString::number(info.lastModified().toMSecsSinceEpoch());
    {
        std::lock_guard lock(mutex);
        if (auto it = cache.constFind(key); it != cache.cend()) return *it;
    }
    QProcess p;
    p.start(program, {"-hide_banner", "-nostdin", "-filters"});
    QStringList list;
    if (p.waitForStarted(10000) && p.waitForFinished(20000) && p.exitStatus() == QProcess::NormalExit
        && p.exitCode() == 0) {
        // " TSC bwdif             V->V       Deinterlace the input image." (FFmpeg <= 8: three flag columns),
        // " TS bwdif              V->V       ..." (FFmpeg 9: two). Recognised by the "in->out" column, not the flags.
        for (const QByteArray& line : p.readAllStandardOutput().split('\n')) {
            const QList<QByteArray> words = line.simplified().split(' ');
            if (words.size() >= 3 && words[2].contains("->")) list << QString::fromUtf8(words[1]);
        }
    } else {
        if (p.state() != QProcess::NotRunning) {
            p.kill(); // our own process
            p.waitForFinished(2000);
        }
        return list;
    }
    std::lock_guard lock(mutex);
    cache.insert(key, list);
    return list;
}

// The deinterlacer the ffmpeg program has: bwdif (sharper, fewer jaggies on edges), else yadif; empty = none.
// One picture per frame (the proxy keeps the original's frame rate and frame count)
QString deinterlaceFilter(const QString& program, const QString& parity)
{
    if (!QFileInfo(program).isAbsolute()) return {};
    const QStringList filters = listFilters(program);
    const QString options = QString("=mode=send_frame:parity=%1:deint=all").arg(parity);
    if (filters.contains("bwdif")) return "bwdif" + options;
    if (filters.contains("yadif")) return "yadif" + options;
    return {};
}

// Runs in a helper thread (opening + decoding the first frame can take a while at 4K): assemble the ffmpeg call
ProxyJob prepareJob(const QString& original, const QString& part, int maxSize)
{
    ProxyJob job;
    job.network = NetworkDrive::holds(original);
    const SourceInfo info = probeSource(original);
    if (!info.ok || !info.hasVideo) {
        job.error = T("Für diese Datei lässt sich kein Proxy erzeugen (kein Video).");
        return job;
    }
    // A source with alpha keeps it: H.264 has none (the proxy played opaque, covering the tracks below). VP9 with
    // alpha in WebM, which the reader decodes with libvpx - written under the usual <hash>.mp4 name (cleanup, lookup;
    // the reader goes by the content, not the name).
    if (info.alpha && !avcodec_find_encoder_by_name("libvpx-vp9")) {
        job.error = T("Für Video mit Transparenz lässt sich kein Proxy erzeugen (VP9-Encoder fehlt).");
        return job;
    }
    job.durationUs = info.seconds * 1e6;

    ProxyManager::ProxySpec spec;
    spec.original = original;
    spec.output = part;
    spec.maxSize = maxSize;
    spec.width = info.width;
    spec.height = info.height;
    spec.rateNum = info.rateNum;
    spec.rateDen = info.rateDen;
    spec.colorspace = info.colorspace;
    spec.tone = info.tone;
    spec.fullRange = info.fullRange;
    spec.alpha = info.alpha;
    spec.decoder = info.decoder;
    if (info.interlaced) {
        spec.deinterlaceFilter = deinterlaceFilter(Bundle::tool("ffmpeg"), info.parity);
        if (spec.deinterlaceFilter.isEmpty())
            qWarning("Proxy of interlaced %s without deinterlacing: ffmpeg has neither bwdif nor yadif",
                     qPrintable(original));
    }
    if (const std::optional<double> zero = Video::zeroOffset(original)) spec.zeroOffset = *zero;
    if (Background::chosenThreads() > 0) spec.threads = Background::threads(1);
    spec.encoderMode = ProxyManager::encoder();
    if (!info.alpha && spec.encoderMode == ProxyManager::Encoder::Auto) {
        spec.hardwareCodec = HardwareEncoders::proxyHardwareEncoder();
        if (spec.hardwareCodec == "h264_vaapi") spec.vaapiDevice = HardwareEncoders::vaapiDevice();
        spec.hardwareDecoder = HardwareEncoders::proxyHardwareDecoder(spec.hardwareCodec);
        spec.hardwareDecodeDevice = HardwareEncoders::proxyHardwareDecodeDevice(spec.hardwareDecoder);
    }

    job.args = ProxyManager::buildArguments(spec);
    job.hardwareCodec = effectiveHardwareCodec(spec);
    if (!job.hardwareCodec.isEmpty()) {
        ProxyManager::ProxySpec swSpec = spec;
        swSpec.encoderMode = ProxyManager::Encoder::Software;
        job.softwareArgs = ProxyManager::buildArguments(swSpec);
    }
    return job;
}

} // namespace

QStringList ProxyManager::buildArguments(const ProxySpec& spec)
{
    const QString hw = effectiveHardwareCodec(spec);
    const bool vaapi = hw == "h264_vaapi";

    // Longer edge at most maxSize (quality Small: 1080p -> 540p, 4K -> quarter), never enlarge; anamorphic pixels
    // (sar) are made square. Even dimensions for yuv420p/nv12.
    const QString k = QString::number(spec.maxSize);
    const QString f = QString("min(1,%1/max(iw*sar,ih))").arg(k);
    // Fix the color matrix as the decoder assumes it for the original (also for files without tag), so that ffmpeg does not
    // "correct" it and the proxy looks exactly like the original in the preview
    const char* cs = ffColorspace(spec.colorspace);
    const QString matrix = spec.colorspace == 2020 ? "bt2020" : cs;
    QString scale = QString("scale=w='trunc(%1*iw*sar/2)*2':h='trunc(%1*ih/2)*2'"
                            ":in_color_matrix=%2:out_color_matrix=%2:in_range=%3:out_range=tv,setsar=1")
                        .arg(f, matrix, spec.fullRange ? "pc" : "tv");
    // Interlaced (DV, broadcast, camcorders): the two fields deinterlaced before scaling - scaled as one picture the
    // fields of two moments blend into combs and ghosts in the proxy (the original's preview draws field by field)
    if (!spec.deinterlaceFilter.isEmpty()) scale.prepend(spec.deinterlaceFilter + ',');
    // Frame 0 of the proxy = frame 0 of the original. The decoder counts from the first video key frame;
    // FFmpeg (without -copyts) shifts by the container start, the earliest of all streams. A recording whose sound
    // starts before the picture (OBS, phones, games: ~1 frame) would put the first picture at +1 frame, and the
    // constant frame rate fills the gap with a doubled first picture: proxy frame k = original frame k-1, cuts
    // one frame off in the preview. Move the picture so the counted start lands on 0.
    if (std::abs(spec.zeroOffset) > 1e-4)
        scale.prepend(QString("setpts=PTS-(%1)/TB,").arg(QString::number(spec.zeroOffset, 'f', 6)));
    // VAAPI: keep the entire CPU filter chain (setpts, deinterlace, scale, setsar) intact, then convert to NV12 and
    // upload to the VAAPI device right before encoding
    if (vaapi) scale.append(QStringLiteral(",format=nv12,hwupload"));

    // HDR: the primaries the tone mapping assumes (Reader: BT.2020 unless stated otherwise), not the matrix's
    const char* primaries = spec.tone.active() ? (spec.tone.bt2020 ? "bt2020" : "bt709")
                            : spec.colorspace == 601  ? "smpte170m"
                            : spec.colorspace == 2020 ? "bt2020"
                                                      : "bt709";
    const char* trc = spec.tone.transfer == HdrTone::Transfer::Hlg  ? "arib-std-b67"
                      : spec.tone.transfer == HdrTone::Transfer::Pq ? "smpte2084"
                      : spec.colorspace == 601                       ? "smpte170m"
                                                                     : "bt709";

    QStringList args{"-hide_banner", "-nostdin", "-y"};
    if (vaapi) args << "-vaapi_device" << spec.vaapiDevice;
    // Decoding on the card that encodes (0.28.1: a 1080p H.264 film took ~5.7 cores to decode on the CPU, ~2 this
    // way, 1.5x faster). No -hwaccel_output_format: the pictures come back to memory, so the filters below and the
    // colors are the same (frames bit-identical to CPU decoding, tested). A format the card cannot decode falls back
    // to the CPU inside ffmpeg; a card that fails to open ends the run and the software retry decodes on the CPU.
    // Interlaced sources stay on the CPU (field order into the deinterlacer as before).
    if (!hw.isEmpty() && !spec.hardwareDecoder.isEmpty() && spec.deinterlaceFilter.isEmpty()) {
        args << "-hwaccel" << spec.hardwareDecoder;
        if (!spec.hardwareDecodeDevice.isEmpty()) args << "-hwaccel_device" << spec.hardwareDecodeDevice;
    }
    if (spec.threads > 0) args << "-threads" << QString::number(spec.threads);
    // VP8/VP9 alpha: ffmpeg's own decoders drop it, libvpx reads it (as the reader does)
    if (spec.alpha && spec.decoder.startsWith("libvpx")) args << "-c:v" << spec.decoder;
    args << "-i" << spec.original
         << "-map" << "0:v:0" << "-map" << "0:a:0?" << "-sn" << "-dn" << "-map_metadata" << "-1"
         << "-vf" << scale
         // short GOP without B-frames: jumping/scrubbing in the preview stays fast
         << "-g" << "10" << "-bf" << "0";
    if (!vaapi) {
        const QString pixFmt = spec.alpha ? QStringLiteral("yuva420p")
                                          : hw.isEmpty() ? QStringLiteral("yuv420p")
                                                         : HardwareEncoders::pixelFormat(hw);
        args << "-pix_fmt" << pixFmt;
    }
    args << "-colorspace" << cs << "-color_primaries" << primaries << "-color_trc" << trc << "-color_range" << "tv";

    // Hardware H.264 encoder when chosen and working, else x264 (or OpenH264 in the GPL-free build);
    // with alpha always VP9 (fast settings, no hidden alt-ref frames: alpha needs them off)
    if (spec.alpha)
        args << "-c:v" << "libvpx-vp9" << "-deadline" << "realtime" << "-cpu-used" << "8" << "-row-mt" << "1"
             << "-b:v" << "0" << "-crf" << "30" << "-auto-alt-ref" << "0";
    else {
        // The proxy's size (without the sar correction, close enough for the bit rate)
        const double ratio = std::min(1.0, double(spec.maxSize) / std::max({spec.width, spec.height, 1}));
        args << HardwareEncoders::proxyVideoArguments(QSize(int(spec.width * ratio), int(spec.height * ratio)),
                                                      spec.maxSize >= ProxyManager::kFullSize, hw);
    }
    // Constant frame rate equal to the source (phone clips with variable frame rate -> CFR)
    if (spec.rateNum > 0 && spec.rateDen > 0)
        args << "-r" << QString("%1/%2").arg(spec.rateNum).arg(spec.rateDen);
    // Threads chosen in the settings: decoding (before -i), filters and encoding; otherwise ffmpeg's own choice
    if (spec.threads > 0) {
        const QString n = QString::number(spec.threads);
        args << "-threads" << n << "-filter_threads" << n;
    }
    args << "-fps_mode" << "cfr";
    if (!spec.alpha)
        args << "-c:a" << "aac" << "-aac_tns" << "0" << "-aac_pns" << "0" << "-aac_coder" << "twoloop" // (they click: see ExportWriter)
             << "-b:a" << "192k" << "-movflags" << "+faststart" << "-f" << "mp4";
    else if (avcodec_find_encoder_by_name("libopus"))
        args << "-c:a" << "libopus" << "-b:a" << "160k" << "-f" << "webm";
    else
        args << "-c:a" << "libvorbis" << "-f" << "webm";
    args << "-progress" << "pipe:1" << "-nostats" << spec.output;
    return args;
}

QStringList ProxyManager::withoutHardwareDecode(const QStringList& args)
{
    QStringList out;
    const qsizetype input = args.indexOf("-i");
    for (qsizetype i = 0; i < args.size(); ++i) {
        if (i < input && (args[i] == "-hwaccel" || args[i] == "-hwaccel_device") && i + 1 < args.size()) {
            ++i; // its value
            continue;
        }
        out << args[i];
    }
    return out;
}

QStringList ProxyManager::proxyArguments(const QString& original, int maxSize)
{
    return prepareJob(original, QStringLiteral("-"), maxSize).args;
}

QStringList ProxyManager::programFilters(const QString& program) { return listFilters(program); }

ProxyManager::ProxyManager(QObject* parent) : QObject(parent)
{
    m_enabled = QSettings().value(kSettingKey, true).toBool();
    m_changedTimer = new QTimer(this);
    m_changedTimer->setSingleShot(true);
    m_changedTimer->setInterval(FileStamp::kSettleMs);
    connect(m_changedTimer, &QTimer::timeout, this, &ProxyManager::lookAtChanged);
    m_paceTimer = new QTimer(this);
    m_paceTimer->setInterval(50);
    connect(m_paceTimer, &QTimer::timeout, this, &ProxyManager::pace);
}

ProxyManager::~ProxyManager()
{
    m_queue.clear();
    stopCurrent();
    // Probes of canceled jobs may also still be running (not only m_probeThread)
    for (QThread* t : findChildren<QThread*>(Qt::FindDirectChildrenOnly)) {
        t->disconnect(this);
        t->wait();
    }
}

QString ProxyManager::cacheDir()
{
    return AppPaths::writable(QStandardPaths::CacheLocation) + "/proxies";
}

QString ProxyManager::decodeSource(const QString& original)
{
    const QString proxy = proxyPath(original);
    return QFileInfo::exists(proxy) ? proxy : original;
}

QString ProxyManager::proxyPath(const QString& original)
{
    return proxyPath(original, maxSize());
}

QStringList ProxyManager::withProxy(const QStringList& originals, int maxSize)
{
    QStringList out;
    for (const QString& p : originals)
        if (!p.isEmpty() && !out.contains(p) && QFileInfo::exists(p) && QFileInfo::exists(proxyPath(p, maxSize))) out << p;
    return out;
}

ProxyManager::Quality ProxyManager::quality()
{
    int q = g_quality.load(std::memory_order_relaxed);
    if (q < 0) {
        const QString v = QSettings().value(kQualityKey).toString();
        q = int(v == "full" ? Quality::Full : v == "large" ? Quality::Large : v == "medium" ? Quality::Medium : Quality::Small);
        g_quality.store(q, std::memory_order_relaxed);
    }
    return Quality(q);
}

void ProxyManager::reloadQuality()
{
    QSettings settings;
    settings.sync(); // picks up what another process wrote
    g_quality.store(-1, std::memory_order_relaxed);
}

int ProxyManager::maxSizeOf(Quality q)
{
    switch (q) {
    case Quality::Medium: return 1280;
    case Quality::Large: return 1920;
    case Quality::Full: return kFullSize;
    case Quality::Small: break;
    }
    return kMaxSize;
}

QString ProxyManager::qualityLabel(Quality q)
{
    switch (q) {
    case Quality::Medium: return "720p";
    case Quality::Large: return "1080p";
    case Quality::Full: return T("volle Auflösung");
    case Quality::Small: break;
    }
    return "540p";
}

void ProxyManager::setQuality(Quality q)
{
    if (q == quality()) return;
    QSettings().setValue(kQualityKey, q == Quality::Full     ? "full"
                                      : q == Quality::Large  ? "large"
                                      : q == Quality::Medium ? "medium"
                                                             : "small");
    g_quality.store(int(q), std::memory_order_relaxed);
    // The proxy being made has the old size: start it again first (the waiting ones are made at the new size)
    if (!m_current.isEmpty()) {
        const QString was = m_current;
        stopCurrent();
        m_queue.prepend(was);
        startNext();
    }
    emit qualityChanged();
}

namespace {

QString proxyPathOf(const QString& original, int maxSize, bool hdr)
{
    const QFileInfo fi(original);
    const QString id = QString("%1|%2|%3|%4|v2%5")
                           .arg(fi.absoluteFilePath())
                           .arg(fi.size())
                           .arg(fi.lastModified().toMSecsSinceEpoch())
                           .arg(maxSize)
                           .arg(hdr ? QStringLiteral("-hdr1") : QString());
    const QString hash = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex();
    return ProxyManager::cacheDir() + "/" + hash + ".mp4";
}

FileStamp::Stamp stampOf(const QString& path) // the disk's now, whether it has settled or not
{
    const QFileInfo fi(path);
    if (!fi.exists()) return {};
    return {fi.size(), fi.lastModified().toMSecsSinceEpoch()};
}

} // namespace

QString ProxyManager::proxyPath(const QString& original, int maxSize)
{
    // Key as with the waveform cache: changed originals automatically get a new proxy. The trailing version is
    // raised when proxies made before are wrong: 2 = frame 0 at the first video key frame (older proxies of files
    // whose picture starts after the sound were one frame early). HDR sources (HLG/PQ) have their own, v2-hdr1: their
    // proxies before 0.24 were tagged BT.709 (the preview showed the signal unmapped); SDR proxies stay valid. Only the
    // cached answer here (no file opened on the GUI thread): engine/HdrScan finds it in the background and then says
    // hdrFound(), the proxy is looked up again.
    return proxyPathOf(original, maxSize,
                       MediaProbe::hdrTransferCached(original).value_or(HdrTone::Transfer::None) != HdrTone::Transfer::None);
}

QStringList ProxyManager::proxyPathsAnyTone(const QString& original)
{
    return {proxyPathOf(original, maxSize(), false), proxyPathOf(original, maxSize(), true)};
}

bool ProxyManager::hasProxy(const QString& original) const
{
    return !original.isEmpty() && !m_removing.contains(original) && QFileInfo::exists(original)
        && QFileInfo::exists(proxyPath(original));
}

QString ProxyManager::resolve(const QString& original) const
{
    if (!m_enabled || !hasProxy(original)) return original;
    return proxyPath(original);
}

void ProxyManager::setEnabled(bool on)
{
    if (on == m_enabled) return;
    m_enabled = on;
    QSettings().setValue(kSettingKey, on);
    emit enabledChanged(on);
}

bool ProxyManager::isPending(const QString& original) const
{
    return original == m_current || m_queue.contains(original) || m_changed.contains(original);
}

QStringList ProxyManager::queued() const
{
    QStringList changed = m_changed.keys();
    changed.sort(); // (a hash has no order of its own)
    return m_queue + changed;
}

int ProxyManager::progressOf(const QString& original) const
{
    if (original == m_current) return m_progress;
    return isPending(original) ? 0 : -1;
}

void ProxyManager::generate(const QStringList& originals)
{
    for (const QString& p : originals)
        if (!isPending(p) && !hasProxy(p) && QFileInfo::exists(p)) m_queue << p;
    emit queueChanged();
    for (const QString& p : originals) emit progress(p, progressOf(p));
    if (m_current.isEmpty()) startNext();
}

QStringList ProxyManager::missing(const QStringList& originals) const
{
    QStringList out;
    for (const QString& p : originals)
        if (!isPending(p) && !hasProxy(p) && QFileInfo::exists(p) && !out.contains(p)) out << p;
    return out;
}

ProxyManager::Encoder ProxyManager::encoder()
{
    const QString v = QSettings().value(kEncoderKey).toString();
    return v == "software" ? Encoder::Software : Encoder::Auto;
}

void ProxyManager::setEncoder(Encoder e)
{
    QSettings().setValue(kEncoderKey, e == Encoder::Software ? "software" : "auto");
}

ProxyManager::ImportRule ProxyManager::importRule()
{
    const QString v = QSettings().value(kImportKey).toString();
    return v == "always" ? ImportRule::Always : v == "heavy" ? ImportRule::Heavy : ImportRule::Never;
}

void ProxyManager::setImportRule(ImportRule rule)
{
    QSettings().setValue(kImportKey, rule == ImportRule::Always ? "always" : rule == ImportRule::Heavy ? "heavy" : "never");
}

bool ProxyManager::heavyVideo(int width, int height, const QString& codec, int bitDepth)
{
    if (std::max(width, height) >= 3840) return true;
    const QString c = codec.toLower(); // decoder names: hevc, hevc_cuvid, av1, libdav1d, libaom-av1 …
    if (c.contains("hevc") || c.contains("265") || c.contains("av1")) return true;
    return bitDepth > 8;
}

bool ProxyManager::wantedOnImport(ImportRule rule, const QString& path)
{
    if (rule == ImportRule::Never) return false;
    const std::optional<MediaInfo> media = MediaProbe::read(path, FrameRate{25, 1});
    if (!media || media->isImage || !media->hasVideo) return false;
    if (rule == ImportRule::Always) return true;
    Video::Reader::Options options;
    options.hardware = false; // only the stream's description is read
    const std::unique_ptr<Video::Reader> reader = Video::Reader::open(path, options);
    if (!reader) return false;
    const Video::Info& in = reader->info();
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(in.format);
    return heavyVideo(in.width, in.height, in.codec, desc ? desc->comp[0].depth : 8);
}

void ProxyManager::importedFiles(const QStringList& paths, std::function<bool(const QString&)> stillThere)
{
    const ImportRule rule = importRule();
    if (rule == ImportRule::Never || paths.isEmpty()) return;
    auto wanted = std::make_shared<QStringList>();
    QThread* thread = QThread::create([rule, paths, wanted] {
        Background::lowerThisThread(Background::Level::Low);
        for (const QString& p : paths)
            if (wantedOnImport(rule, p)) *wanted << p;
    });
    thread->setParent(this); // the destructor waits for it
    connect(thread, &QThread::finished, this, [this, thread, wanted, stillThere, run = m_importRun] {
        thread->deleteLater();
        if (run != m_importRun) return; // canceled or another project meanwhile
        if (stillThere) wanted->removeIf([&](const QString& p) { return !stillThere(p); });
        if (!wanted->isEmpty()) generate(*wanted);
    });
    thread->start();
}

void ProxyManager::remove(const QStringList& originals)
{
    cancel(originals);
    for (const QString& p : originals) {
        const QString proxy = proxyPath(p);
        const QString note = ProxyCleanup::notePath(proxy);
        if (QFile::remove(proxy)) {
            QFile::remove(note);
            emit proxyChanged(p);
            continue;
        }
        if (m_removing.contains(p)) continue; // its retry is already waiting
        const QFileInfo locked(proxy);
        if (!locked.exists()) {
            QFile::remove(note);
            continue;
        }
        // On Windows a decoder may still be opening or drawing the first frame. Release idle
        // readers now, then give in-flight frames time to finish without blocking the UI.
        const auto modified = locked.lastModified();
        const auto size = locked.size();
        const auto created = locked.birthTime();
        // Until then the proxy counts as gone: the timeline is resolved to the original right away, so playback does
        // not open the proxy again inside the window (and lock it once more)
        m_removing.insert(p);
        emit proxyChanged(p);
        emit releaseProxyFile(proxy);
        QTimer::singleShot(300, this, [this, p, proxy, note, modified, size, created] {
            m_removing.remove(p);
            const QFileInfo current(proxy);
            if (!current.exists() || current.birthTime() != created || current.lastModified() != modified
                || current.size() != size) {
                emit proxyChanged(p); // gone meanwhile, or a new proxy was made: resolve again
                return;
            }
            emit releaseProxyFile(proxy);
            QFile file(proxy);
            if (!file.remove() && file.exists()) {
                emit failed(p, file.errorString());
                emit proxyChanged(p); // still there: used again
                return;
            }
            QFile::remove(note);
            emit proxyChanged(p);
        });
    }
}

void ProxyManager::cancel(const QStringList& originals)
{
    bool changed = false;
    for (const QString& p : originals) {
        if (m_queue.removeAll(p) + qsizetype(m_changed.remove(p)) > 0) {
            changed = true;
            emit proxyChanged(p);
        }
    }
    if (originals.contains(m_current)) {
        const QString was = m_current;
        stopCurrent();
        emit proxyChanged(was);
        changed = true;
        startNext();
    }
    if (changed) emit queueChanged();
}

void ProxyManager::cancelAll()
{
    ++m_importRun; // files of an import still being read are not queued afterwards
    QStringList all = m_queue + m_changed.keys();
    if (!m_current.isEmpty()) all << m_current;
    cancel(all);
}

void ProxyManager::setPlaybackActive(bool playing)
{
    if (playing == m_playbackActive) return;
    m_playbackActive = playing;
    if (playing) {
        if (m_process && m_process->state() == QProcess::Running && !m_suspended) {
            m_suspended = true;
            applyStop();
            emit queueChanged();
        }
        return;
    }
    if (m_process && m_suspended) {
        m_suspended = false;
        applyStop();
        emit queueChanged();
    } else if (m_pendingLaunch) {
        PendingLaunch pending = std::move(*m_pendingLaunch);
        m_pendingLaunch.reset();
        launch(pending.original, pending.args, pending.hardwareCodec, pending.softwareArgs, pending.durationUs, {});
        emit queueChanged();
    }
}

void ProxyManager::applyStop()
{
    const bool stop = m_process && (m_suspended || m_paced);
    if (stop == m_stopped) return;
    m_stopped = stop;
    if (!m_process) return;
    if (stop) Background::suspendProcess(*m_process);
    else Background::resumeProcess(*m_process);
}

void ProxyManager::pace()
{
    if (!m_process || m_process->state() != QProcess::Running) return;
    if (m_paced) {
        if (m_paceClock.elapsed() < m_paceUntil && m_paceChanges == ReadPace::changes()) return;
        m_paced = false; // paid, or the limit was changed meanwhile
        applyStop();
    }
    if (!ReadPace::covers(m_currentNetwork)) {
        m_pacedBytes = -1; // a limit set later counts from then on
        return;
    }
    const qint64 bytes = Background::bytesReadBy(*m_process);
    const qint64 before = std::exchange(m_pacedBytes, bytes);
    if (bytes < 0 || before < 0 || bytes <= before) return;
    m_paceChanges = ReadPace::changes();
    const qint64 wait = ReadPace::charge(bytes - before, m_currentNetwork);
    if (wait <= 0) return;
    m_paceClock.start();
    m_paceUntil = wait;
    m_paced = true;
    applyStop();
}

bool ProxyManager::isPaused() const
{
    return m_suspended || m_pendingLaunch.has_value();
}

void ProxyManager::stopCurrent()
{
    ++m_job; // a running probe expires
    m_pendingLaunch.reset();
    if (m_process) {
        m_process->disconnect(this);
        // Resume before killing so no platform or future clean-exit path can stall on a suspended child
        m_suspended = m_paced = false;
        applyStop();
        m_process->kill();
        m_process->waitForFinished(3000);
        m_process->deleteLater();
        m_process = nullptr;
    }
    m_suspended = m_paced = m_stopped = false;
    m_paceTimer->stop();
    if (!m_currentPart.isEmpty()) QFile::remove(m_currentPart); // half-finished file gone
    m_current.clear();
    m_currentPart.clear();
    m_currentHardwareCodec.clear();
    m_failedHardwareCodec.clear();
    m_failedHardwareDecode = false;
    m_currentArgs.clear();
    m_currentSoftwareArgs.clear();
    m_progress = 0;
}

void ProxyManager::lookAtChanged()
{
    QStringList again;
    for (const QString& p : m_changed.keys()) {
        const FileStamp::Stamp stamp = stampOf(p);
        if (stamp == m_changed.value(p) || stamp.size < 0) again << p;
        else m_changed.insert(p, stamp);
    }
    for (const QString& p : std::as_const(again)) m_changed.remove(p);
    if (!m_changed.isEmpty()) m_changedTimer->start();
    if (again.isEmpty()) return;
    generate(again);
    for (const QString& p : std::as_const(again)) emit proxyChanged(p); // (gone, or already there: no longer waiting)
}

void ProxyManager::startNext()
{
    if (!m_current.isEmpty()) return;
    if (m_queue.isEmpty()) {
        emit queueChanged();
        return;
    }
    // Already there at the current size (the quality was switched back meanwhile): nothing to make
    while (!m_queue.isEmpty() && hasProxy(m_queue.first())) {
        const QString done = m_queue.takeFirst();
        emit progress(done, -1);
        emit proxyChanged(done);
    }
    if (m_queue.isEmpty()) {
        emit queueChanged();
        return;
    }
    const QString original = m_queue.takeFirst();
    m_current = original;
    m_currentSource = stampOf(original);
    // A name of its own: another schneidi on the same cache (a second window, the app and a CLI) making the proxy of
    // the same file at once writes its own part file - two ffmpegs in one file would give a broken proxy
    m_currentSize = maxSize();
    m_currentPart = QString("%1.%2.part.mp4")
                        .arg(proxyPath(original, m_currentSize).chopped(4))
                        .arg(QRandomGenerator::global()->generate(), 8, 16, QChar('0'));
    m_progress = 0;
    m_errorTail.clear();
    emit queueChanged();
    emit progress(original, 0);

    // Probe the source in a helper thread, then start ffmpeg in the UI thread (cancel in between: job expires)
    const int job = ++m_job;
    auto result = std::make_shared<ProxyJob>();
    m_probeThread = QThread::create([result, original, part = m_currentPart, size = m_currentSize] {
        *result = prepareJob(original, part, size);
    });
    m_probeThread->setParent(this); // destructor waits for all still running ones
    connect(m_probeThread, &QThread::finished, this, [this, result, original, job, thread = m_probeThread] {
        thread->deleteLater();
        if (m_probeThread == thread) m_probeThread = nullptr;
        if (job != m_job) return;
        m_currentNetwork = result->network;
        launch(original, result->args, result->hardwareCodec, result->softwareArgs, result->durationUs, result->error);
    });
    m_probeThread->start();
}

void ProxyManager::launch(const QString& original, const QStringList& args, const QString& hardwareCodec,
                          const QStringList& softwareArgs, double durationUs, const QString& error)
{
    QString ffmpeg = Bundle::tool("ffmpeg");
    if (!QFileInfo(ffmpeg).isAbsolute()) ffmpeg.clear(); // neither bundled nor in PATH
    if (!error.isEmpty() || ffmpeg.isEmpty()) {
        m_current.clear();
        m_currentPart.clear();
        m_currentHardwareCodec.clear();
        m_failedHardwareCodec.clear();
        m_failedHardwareDecode = false;
        m_currentSoftwareArgs.clear();
        emit failed(original, !error.isEmpty() ? error : T("ffmpeg wurde nicht gefunden. Bitte ffmpeg installieren."));
        if (ffmpeg.isEmpty()) m_queue.clear();
        emit progress(original, -1);
        emit proxyChanged(original);
        startNext();
        return;
    }
    // Playback started while probing (or right as a hardware attempt failed): hold the launch until playback ends so
    // ffmpeg never starts competing for disk/network I/O or GPU init while the preview plays
    if (m_playbackActive) {
        m_pendingLaunch = PendingLaunch{original, args, hardwareCodec, softwareArgs, durationUs};
        emit queueChanged();
        return;
    }
    QDir().mkpath(cacheDir());
    m_currentArgs = args;
    m_currentHardwareCodec = hardwareCodec;
    m_currentSoftwareArgs = softwareArgs;
    m_durationUs = durationUs;
    m_process = new QProcess(this);
    m_paced = m_stopped = false;
    m_pacedBytes = 0; // from its first byte
    m_paceTimer->start();
    connect(m_process, &QProcess::started, this, [this] {
        if (m_playbackActive && m_process && !m_suspended) {
            m_suspended = true;
            applyStop();
            emit queueChanged();
        }
    });
    connect(m_process, &QProcess::readyReadStandardOutput, this, &ProxyManager::onOutput);
    connect(m_process, &QProcess::readyReadStandardError, this, [this] {
        m_errorTail = (m_errorTail + QString::fromUtf8(m_process->readAllStandardError())).right(600);
    });
    connect(m_process, &QProcess::finished, this,
            [this](int code, QProcess::ExitStatus st) { onFinished(code, st == QProcess::CrashExit); });
    // If ffmpeg does not start at all (broken, blocked), no finished() arrives -> otherwise the queue would hang forever
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || !m_process) return;
        m_errorTail = m_process->errorString();
        onFinished(-1, true);
    });
    Background::lowerProcess(*m_process); // playback takes precedence
    m_process->start(ffmpeg, args);
}

void ProxyManager::onOutput()
{
    // -progress delivers lines "key=value", among others out_time_us (microseconds done)
    while (m_process && m_process->canReadLine()) {
        const QByteArray line = m_process->readLine().trimmed();
        if (!line.startsWith("out_time_us=") || m_durationUs <= 0) continue;
        const double us = line.mid(12).toDouble();
        const int pct = std::clamp(int(us * 100 / m_durationUs), 0, 99);
        if (pct != m_progress) {
            m_progress = pct;
            emit progress(m_current, pct);
            emit queueChanged();
        }
    }
}

void ProxyManager::onFinished(int exitCode, bool crashed)
{
    const QString original = m_current;
    const QString part = m_currentPart;
    const QString tail = m_errorTail.trimmed();
    const QString hwCodec = m_currentHardwareCodec;
    const QStringList swArgs = m_currentSoftwareArgs;
    m_suspended = m_paced = m_stopped = false;
    m_paceTimer->stop();
    m_pendingLaunch.reset();
    if (m_process) {
        m_process->disconnect(this);
        m_process->deleteLater();
        m_process = nullptr;
    }

    const FileStamp::Stamp source = stampOf(original);
    if (source.size >= 0 && !(source == m_currentSource)) {
        stopCurrent(); // throws the part file away
        m_changed.insert(original, source);
        m_changedTimer->start();
        emit progress(original, 0);
        startNext();
        return;
    }
    const QString target = proxyPath(original, m_currentSize); // the size it was made at
    if (!crashed && exitCode == 0 && source.size >= 0 && QFileInfo(part).size() > 0) {
        m_current.clear();
        m_currentPart.clear();
        m_currentHardwareCodec.clear();
        m_currentSoftwareArgs.clear();
        m_progress = 0;
        QFile::remove(target);
        QFile::rename(part, target); // only now visible -> never half-finished proxies in the preview
        ProxyCleanup::writeNote(target, original, m_currentSize); // which file it is for (cleaning up tells why it goes)
        // The same encoder decoding on the CPU worked after a hardware-decoded run failed: the card's decoding was at
        // fault (a driver, a device that does not open) - CPU decoding for this session, the encoder stays
        if (m_failedHardwareDecode) {
            qWarning("Proxy hardware decoding off for this session (CPU decoding worked)");
            HardwareEncoders::markProxyHardwareDecodeBroken();
        }
        m_failedHardwareDecode = false;
        // A software retry after a failed hardware run worked: so the hardware encoder was at fault (not the file,
        // not the disk) - off for this session
        if (!m_failedHardwareCodec.isEmpty()) {
            qWarning("Proxy hardware encoder %s off for this session (software retry worked)",
                     qPrintable(m_failedHardwareCodec));
            HardwareEncoders::markProxyHardwareBroken(m_failedHardwareCodec);
        }
        m_failedHardwareCodec.clear();
    } else if (const QStringList cpuDecode = withoutHardwareDecode(m_currentArgs); cpuDecode != m_currentArgs) {
        // Decoding on the card failed (a format it cannot decode falls back inside ffmpeg; this is a device that
        // does not open, a driver failing): first the same encoder with CPU decoding, so the hardware encoder is not
        // blamed for it; the software retry stays as the next step
        QFile::remove(part);
        qWarning("Proxy hardware decoding failed (%s, Code %d), retrying with CPU decoding: %s", qPrintable(original),
                 exitCode, qPrintable(tail));
        m_failedHardwareDecode = true;
        m_progress = 0;
        m_errorTail.clear();
        launch(original, cpuDecode, hwCodec, swArgs, m_durationUs, {});
        return;
    } else if (!hwCodec.isEmpty() && !swArgs.isEmpty()) {
        // Hardware encode failed: retry this same proxy once with software. Blamed on the hardware encoder (off for
        // the session) only when that retry works - a damaged source or a full disk fails both ways
        QFile::remove(part);
        qWarning("Proxy hardware encoder %s failed (%s, Code %d), retrying with software: %s",
                 qPrintable(hwCodec), qPrintable(original), exitCode, qPrintable(tail));
        m_failedHardwareCodec = hwCodec;
        m_failedHardwareDecode = false; // the encoder fails with CPU decoding too: not the decoding's fault
        m_currentHardwareCodec.clear();
        m_currentSoftwareArgs.clear();
        m_progress = 0;
        m_errorTail.clear();
        launch(original, swArgs, {}, {}, m_durationUs, {});
        return;
    } else {
        m_current.clear();
        m_currentPart.clear();
        m_currentHardwareCodec.clear();
        m_currentSoftwareArgs.clear();
        m_progress = 0;
        m_failedHardwareCodec.clear(); // failed with software too: not the hardware encoder's fault
        m_failedHardwareDecode = false;
        QFile::remove(part);
        qWarning("Proxy fehlgeschlagen (%s, Code %d): %s", qPrintable(original), exitCode, qPrintable(tail));
        emit failed(original, T("Proxy konnte nicht erzeugt werden:\n%1").arg(tail.section('\n', -3)));
    }
    emit progress(original, -1);
    emit proxyChanged(original);
    startNext();
}
