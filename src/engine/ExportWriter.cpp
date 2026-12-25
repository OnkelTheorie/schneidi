// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/ExportWriter.h"
#include "core/I18n.h"

#include "engine/ExternalEncoder.h"
#include "engine/OpenMedia.h"
#include "engine/OutputColor.h"
#include "engine/audio/Mixer.h"
#include "engine/encoder/h264/DevEnv.h"
#include "engine/encoder/h264/H264Encoder.h"
#include "engine/picture/Renderer.h"
#include "engine/video/Reader.h"
#include "engine/video/SourceFacts.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <cmath>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace {

// Does the highest H.264 level (6.2, Table A-1) take this configuration? levelIdcFor (engine/encoder/h264) throws
// when no level fits (above 8K, 8K over 120 fps): checked here first, for a message that names the way out
bool ownLevelFits(const schneidi::h264::EncoderConfig& c)
{
    constexpr int64_t kMaxMbps = 16711680, kMaxFs = 139264, kMaxDpbMbs = 696320, kMaxBr = 800000;
    const int64_t mbW = (c.width + 15) / 16, mbH = (c.height + 15) / 16, fs = mbW * mbH;
    const double fps = c.fps > 0 ? c.fps : 60.0;
    const int64_t side = int64_t(std::sqrt(double(kMaxFs) * 8.0)); // A.3.1: width and height in macroblocks
    if (double(fs) * fps > double(kMaxMbps) * 1.0001 || fs > kMaxFs || mbW > side || mbH > side) return false;
    if (fs * std::max(1, c.refs) > kMaxDpbMbs) return false;
    const bool high = c.cabac && c.transform8x8 && c.mode != schneidi::h264::IntraMode::Pcm;
    return c.bitrateKbps <= 0 || c.bitrateKbps * 1.5 * 1000.0 <= double(kMaxBr) * (high ? 1250.0 : 1000.0);
}

QString ownLevelProblem(const schneidi::h264::EncoderConfig& c)
{
    if (ownLevelFits(c)) return {};
    return QStringLiteral("s264 cannot write %1x%2 at %3 fps%4: above the highest H.264 level (6.2: "
                          "up to 8K at 120 fps); use H.264 or H.265")
        .arg(c.width)
        .arg(c.height)
        .arg(c.fps, 0, 'g', 4)
        .arg(c.bitrateKbps > 0 ? QStringLiteral(" and %1 kbit/s").arg(c.bitrateKbps) : QString());
}


// Sample formats the writer delivers: interleaved, the encode thread splits planar formats
bool soundFormat(AVSampleFormat f)
{
    switch (av_get_packed_sample_fmt(f)) {
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_U8: return true;
    default: return false;
    }
}

// Color tags of the file from its color standard (colorspace numbers 601 family, 240, 709, 2020)
AVColorTransferCharacteristic transferOf(int colorspace)
{
    switch (colorspace) {
    case 709: return AVCOL_TRC_BT709;
    case 470: return AVCOL_TRC_GAMMA28;
    case 240: return AVCOL_TRC_SMPTE240M;
    case 0: return AVCOL_TRC_IEC61966_2_1;
    case 601:
    case 170: return AVCOL_TRC_SMPTE170M;
    case 2020: return AVCOL_TRC_BT2020_10;
    default: return AVCOL_TRC_UNSPECIFIED;
    }
}

AVColorPrimaries primariesOf(int colorspace, int height)
{
    switch (colorspace) {
    case 0:
    case 709: return AVCOL_PRI_BT709;
    case 470: return AVCOL_PRI_BT470M;
    case 240: return AVCOL_PRI_SMPTE240M;
    case 601: return height == 576 ? AVCOL_PRI_BT470BG : AVCOL_PRI_SMPTE170M;
    case 170: return AVCOL_PRI_SMPTE170M;
    case 2020: return AVCOL_PRI_BT2020;
    default: return AVCOL_PRI_UNSPECIFIED;
    }
}

AVColorSpace matrixOf(int colorspace, int height)
{
    switch (colorspace) {
    case 170: return AVCOL_SPC_SMPTE170M;
    case 240: return AVCOL_SPC_SMPTE240M;
    case 470: return AVCOL_SPC_BT470BG;
    case 601: return (576 % height) ? AVCOL_SPC_SMPTE170M : AVCOL_SPC_BT470BG;
    case 709: return AVCOL_SPC_BT709;
    case 2020: return AVCOL_SPC_BT2020_NCL;
    case 2021: return AVCOL_SPC_BT2020_CL;
    default: return AVCOL_SPC_UNSPECIFIED;
    }
}

// An option by name: AVOption of the context or its codec (children first); "vb"/"ab" style names also without their
// prefix (the names of the export formats, from the time MLT's consumer read them). Unknown names are left out.
void applyOption(void* ctx, const QByteArray& key, const QByteArray& value, int flags)
{
    // "qscale" / "q" (a fixed quantiser, the JPEG sequence's quality) is an option of the ffmpeg program, not of the
    // library: there it is this flag and the quality as a lambda. Left out, mjpeg runs a rate control at 200 kbit/s.
    if ((flags & AV_OPT_FLAG_VIDEO_PARAM) && (key == "qscale" || key == "q")) {
        bool ok = false;
        const double q = value.toDouble(&ok);
        if (ok && q > 0) {
            auto* codec = static_cast<AVCodecContext*>(ctx);
            codec->flags |= AV_CODEC_FLAG_QSCALE;
            codec->global_quality = int(std::lround(FF_QP2LAMBDA * q));
        } else {
            qWarning("Export: option %s=%s not accepted", key.constData(), value.constData());
        }
        return;
    }
    const char* name = key.constData();
    const AVOption* o = av_opt_find(ctx, name, nullptr, flags, AV_OPT_SEARCH_CHILDREN);
    if (!o && ((name[0] == 'v' && (flags & AV_OPT_FLAG_VIDEO_PARAM)) || (name[0] == 'a' && (flags & AV_OPT_FLAG_AUDIO_PARAM))))
        o = av_opt_find(ctx, ++name, nullptr, flags, AV_OPT_SEARCH_CHILDREN);
    if (o && av_opt_set(ctx, name, value.constData(), AV_OPT_SEARCH_CHILDREN) < 0)
        qWarning("Export: option %s=%s not accepted", key.constData(), value.constData());
}

QString avError(int code)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buf, sizeof buf);
    return QString::fromUtf8(buf);
}

bool isMainMuxer(const AVOutputFormat* f)
{
    if (!f) return false;
    for (const char* name : {"mp4", "mov", "matroska", "webm"})
        if (std::strcmp(f->name, name) == 0) return true;
    return false;
}

// Smart render: decode time = packet number - kDelay (frames). Copied GOPs may show a picture up to kDelay packets
// after it was decoded (B-frames; x264/NVENC reorder 1-2, x265 up to 3)
constexpr int kDelay = 4;
constexpr size_t kMaxGopBytes = size_t(512) << 20; // longer GOPs are encoded instead of held in memory

// Does this Annex B packet hold an IDR picture (H.264 type 5, H.265 IDR_W_RADL/IDR_N_LP)? Only those start a GOP
// that decodes on its own: H.264 I-frames without IDR and H.265 CRA may be followed by pictures referring back.
bool hasIdr(const AVPacket* p, AVCodecID codec)
{
    const uint8_t* b = p->data;
    const int n = p->size;
    for (int i = 0; i + 3 < n; ++i) {
        if (b[i] != 0 || b[i + 1] != 0 || b[i + 2] != 1) continue;
        const uint8_t h = b[i + 3];
        if (codec == AV_CODEC_ID_H264 ? (h & 0x1f) == 5 : (((h >> 1) & 0x3f) == 19 || ((h >> 1) & 0x3f) == 20))
            return true;
        i += 2;
    }
    return false;
}

// Software format of the stream an encoder writes for this input format (NVENC takes nv12/p010)
AVPixelFormat streamFormat(AVPixelFormat f)
{
    switch (f) {
    case AV_PIX_FMT_NV12: return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_P010LE: return AV_PIX_FMT_YUV420P10LE;
    default: return f;
    }
}

// Codec id and kind of an encoder by name: libx264/libx265 also when this FFmpeg lacks them (the extension's program
// encodes then, ExternalEncoder)
bool encoderKind(const QString& name, AVCodecID* id, AVMediaType* type)
{
    if (ExportWriter::isOwnH264(name)) {
        *id = AV_CODEC_ID_H264;
        *type = AVMEDIA_TYPE_VIDEO;
        return true;
    }
    if (const AVCodec* c = avcodec_find_encoder_by_name(name.toUtf8().constData())) {
        *id = c->id;
        *type = c->type;
        return true;
    }
    if (name == QLatin1String("libx264") || name == QLatin1String("libx265")) {
        *id = name == QLatin1String("libx264") ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
        *type = AVMEDIA_TYPE_VIDEO;
        return true;
    }
    return false;
}

void freePackets(std::vector<AVPacket*>& packets)
{
    for (AVPacket*& p : packets) av_packet_free(&p);
    packets.clear();
}

std::atomic<bool> g_failSoundBuffer{false}; // ExportWriter::failSoundBufferForTests

// The layout the encoder gets for a mix of `channels` (the mix's order, core/ChannelLayout.h: FFmpeg's "5.1" with the
// back pair, "7.1"): that one, or for 5.1 the encoder's "5.1(side)" (AC-3 names the same surround pair so: the samples
// stay in place, only the label differs). Never a layout with another mapping (ALAC's "7.1(wide)" would turn the side
// surrounds into a front-centre pair). Mono/stereo: else any of that count. false = the encoder lists layouts and has
// none of these (out gets the wanted one anyway); true for encoders without a list (PCM, FLAC: any count).
bool encoderLayout(const AVCodec* codec, int channels, AVChannelLayout* out)
{
    AVChannelLayout want{};
    if (channels == 6) av_channel_layout_from_mask(&want, AV_CH_LAYOUT_5POINT1_BACK);
    else if (channels == 8) av_channel_layout_from_mask(&want, AV_CH_LAYOUT_7POINT1);
    else av_channel_layout_default(&want, channels);
    AVChannelLayout side{};
    av_channel_layout_from_mask(&side, AV_CH_LAYOUT_5POINT1);
    const AVChannelLayout* layouts = nullptr;
    int count = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* list = nullptr;
    if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_CHANNEL_LAYOUT, 0, &list, &count) < 0) count = 0;
    layouts = static_cast<const AVChannelLayout*>(list);
#else
    layouts = codec->ch_layouts;
    while (layouts && layouts[count].nb_channels) ++count;
#endif
    const AVChannelLayout* pick = nullptr;
    for (int i = 0; i < count && !pick; ++i)
        if (av_channel_layout_compare(&layouts[i], &want) == 0) pick = &layouts[i];
    for (int i = 0; channels == 6 && i < count && !pick; ++i)
        if (av_channel_layout_compare(&layouts[i], &side) == 0) pick = &layouts[i];
    for (int i = 0; channels <= 2 && i < count && !pick; ++i)
        if (layouts[i].nb_channels == channels) pick = &layouts[i];
    av_channel_layout_copy(out, pick ? pick : &want);
    av_channel_layout_uninit(&want);
    av_channel_layout_uninit(&side);
    return pick || !layouts || count == 0;
}

} // namespace

bool ExportWriter::writesChannels(const QString& audioCodec, int channels)
{
    const AVCodec* codec = avcodec_find_encoder_by_name(audioCodec.toUtf8().constData());
    if (!codec) return false;
    AVChannelLayout l{};
    const bool ok = encoderLayout(codec, channels, &l);
    av_channel_layout_uninit(&l);
    return ok;
}

bool ExportWriter::containerTakes(const QString& path, const QString& muxer, const QString& videoCodec,
                                  const QString& audioCodec, QString* why)
{
    const auto no = [why](const QString& text) {
        if (why) *why = text;
        return false;
    };
    const AVOutputFormat* f = muxer.isEmpty() ? av_guess_format(nullptr, path.toUtf8().constData(), nullptr)
                                              : av_guess_format(muxer.toUtf8().constData(), nullptr, nullptr);
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (!f) return no(suffix.isEmpty() ? QString("no file extension to choose the container by")
                                       : QString("no container for .%1 files").arg(suffix));
    const QString container = muxer.isEmpty() ? "." + suffix : muxer;
    for (const QString& name : {videoCodec, audioCodec}) {
        if (name.isEmpty()) continue;
        AVCodecID id = AV_CODEC_ID_NONE;
        AVMediaType type = AVMEDIA_TYPE_UNKNOWN;
        if (!encoderKind(name, &id, &type)) return no("no encoder " + name);
        // 0 = the muxer knows its codecs and this is none of them (negative: it does not say, try it)
        if (avformat_query_codec(f, id, FF_COMPLIANCE_NORMAL) == 0)
            return no(QString("the %1 container cannot hold %2 %3").arg(container, name,
                                                                         type == AVMEDIA_TYPE_VIDEO ? "video" : "sound"));
    }
    return true;
}

bool ExportWriter::containerSurelyTakes(const QString& path, const QString& videoCodec, const QString& audioCodec,
                                        bool soundOnly)
{
    const AVOutputFormat* f = av_guess_format(nullptr, path.toUtf8().constData(), nullptr);
    if (!f || (soundOnly && f->video_codec != AV_CODEC_ID_NONE)) return false;
    for (const QString& name : {videoCodec, audioCodec}) {
        if (name.isEmpty()) continue;
        AVCodecID id = AV_CODEC_ID_NONE;
        AVMediaType type = AVMEDIA_TYPE_UNKNOWN;
        if (!encoderKind(name, &id, &type)) return false;
        const AVCodecID fallback = type == AVMEDIA_TYPE_VIDEO ? f->video_codec : f->audio_codec;
        if (avformat_query_codec(f, id, FF_COMPLIANCE_NORMAL) != 1 && fallback != id) return false;
    }
    return true;
}

bool ExportWriter::supportsOwn(const QString& path, const QString& muxer, const QString& videoCodec, const QString& pixFmt,
                               const QString& audioCodec, const QString& sampleFormat, QString* why)
{
    const auto no = [why](const QString& text) {
        if (why) *why = text;
        return false;
    };
    if (!containerTakes(path, muxer, videoCodec, audioCodec, why)) return false;
    if (!videoCodec.isEmpty()) {
        AVCodecID id = AV_CODEC_ID_NONE;
        AVMediaType type = AVMEDIA_TYPE_UNKNOWN;
        if (!encoderKind(videoCodec, &id, &type) || type != AVMEDIA_TYPE_VIDEO) return no(videoCodec + " is no video encoder");
        const AVPixelFormat pf = av_get_pix_fmt(pixFmt.toUtf8().constData());
        if (pf == AV_PIX_FMT_NONE) return no("unknown pixel format " + pixFmt);
        // The own encoder takes 8-bit 4:2:0 only: no 10 bit (HDR), no 4:2:2/4:4:4, no alpha, no full range
        if (isOwnH264(videoCodec) && pf != AV_PIX_FMT_YUV420P)
            return no("s264 writes only 8-bit 4:2:0 (yuv420p), not " + pixFmt);
        // Converted by OutputColor, uploaded (VAAPI) or by swscale from RGBA
        OutputColor::Target t;
        if (pf != AV_PIX_FMT_VAAPI && !OutputColor::targetOf(pf, t) && !sws_isSupportedOutput(pf))
            return no("pixel format " + pixFmt + " cannot be written");
    } else if (audioCodec.isEmpty()) {
        return no("neither picture nor sound to write");
    }
    if (audioCodec.isEmpty()) return true;
    const AVCodec* audio = avcodec_find_encoder_by_name(audioCodec.toUtf8().constData());
    if (!audio || audio->type != AVMEDIA_TYPE_AUDIO) return no(audioCodec + " is no audio encoder");
    if (!soundFormat(av_get_sample_fmt(sampleFormat.toUtf8().constData())))
        return no("sample format " + sampleFormat + " cannot be written");
    return true;
}

struct ExportWriter::Impl {
    Settings s;
    int width = 0, height = 0, colorspace = 709;
    AVRational rate{25, 1}, aspect{1, 1};
    double fps = 25;
    AVPixelFormat pixFmt = AV_PIX_FMT_NONE;
    AVSampleFormat sampleFmt = AV_SAMPLE_FMT_NONE;
    bool sound = false; // a sound stream in a format soundOwn() writes
    int sampleBytes = 0;

    // Smart render
    bool smart = false;
    bool sampleEntries = false; // smart render: each piece's parameter sets as a sample entry (newSampleEntry)
    int soundNext = 0; // fetch thread: output frame whose sound comes next
    AVCodecID codecId = AV_CODEC_ID_NONE;
    std::atomic<int> copied{0};
    std::atomic<bool> smartBroke{false};

    // fetch thread -> encode thread
    struct Item {
        AVFrame* picture = nullptr;
        // Per sound stream (the mix, then Own::stems): interleaved, encoder sample type
        std::vector<std::vector<uint8_t>> pcm;
        bool end = false;
        // Smart render: first picture of an encoded piece (new encoder, starts with a key frame)
        bool restart = false;
        // Smart render: a copied GOP (Annex B, pts in output frames, decode order) and its stream
        std::vector<AVPacket*> packets;
        std::shared_ptr<const AVCodecParameters> params;
        int frames = 1;
    };
    static void freeItem(Item& i)
    {
        av_frame_free(&i.picture);
        freePackets(i.packets);
    }
    std::mutex mutex;
    std::condition_variable cond;
    std::deque<Item> queue;
    size_t queueMax = 4;

    std::thread fetcher, encoder;
    std::atomic<bool> stop{false};
    std::atomic<int> written{0};
    std::atomic<State> state{State::Running};
    std::atomic<bool> encoderBroke{false};
    mutable std::mutex errorMutex;
    QString error;
    bool started = false;

    // encode thread only
    AVFormatContext* oc = nullptr;
    AVCodecContext* venc = nullptr;
    AVStream* vst = nullptr;
    // The sound streams: the mix first, then one per tapped stem (Audio::Mixer::tapCount), all with the same encoder settings
    struct SoundOut {
        AVCodecContext* enc = nullptr;
        AVStream* st = nullptr;
        std::vector<uint8_t> fifo; // sound waiting for a full encoder frame (interleaved)
        int64_t pts = 0;
        int frameSize = 1024;
    };
    std::vector<SoundOut> sounds;
    std::vector<std::pair<AVStream*, AVCodecContext*>> textStreams; // Settings::subtitles, in their order
    AVPacket* packet = nullptr;
    bool headerWritten = false;
    // x264/x265 of the extension (s.externalProgram): the program encodes into `externalFile`; the sound waits in
    // `heldSound` (encoded packets, small; stream_index = the index in `sounds`) until the stream's parameters are
    // known and the header is written
    std::unique_ptr<ExternalEncoder> external;
    QString externalFile;
    std::vector<AVPacket*> heldSound;
    // Own H.264 encoder (Settings::videoCodec kOwnH264)
    bool own = false;
    int ownQp = 23, ownBitrateK = 0, ownLookahead = -1; // lookahead -1 = the encoder's default
    // Option "crf": constant quality (EncoderConfig::crf) instead of the fixed ownQp; 0 = fixed QP. Since 22.11.2026: a
    // fixed QP gives every part of an edit the same QP, so a still or a calm stretch next to game footage got 2-4 dB
    // less than x264's CRF gives it for a few bits (talk +14.6 % BD-rate VMAF against x264 -> +3.5 %, highlight
    // +14.4 -> +0.8 %, short -3.9 % against the fixed QP).
    int ownCrf = 0;
    // Memory for the first pass's kept per-macroblock analysis (option "analysis_mb"; pictures beyond it are analysed
    // again by the encoder). The Exporter scales it to the free RAM, 0 in low-memory renders
    int ownAnalysisMb = 256;
    // B pictures per run (option "bframes"; the encoder's default). With B pictures the access units come out in coding
    // order: writeOwn takes pts from the encoder's display index, dts from the access unit count (see there)
    int ownBframes = schneidi::h264::EncoderConfig{}.bframes;
    int ownSpeed = 0; // option "speed": the encoder's speed stage (EncoderConfig::speed; 0 = its default)
    // Bit rate cap ("bitrate" with "crf" or "qp"): that quality level when the first pass predicts the clip below the
    // cap with it (ownFirstPass, before the first picture is handed over), else two passes towards the cap
    bool ownFixedQp = false;
    std::vector<char> ownKey; // per output frame: a cut, start a key frame (Settings::keyframes)
    // Two passes (bitrate): the fetch thread's first pass, done before it hands over the first picture
    std::shared_ptr<const schneidi::h264::FirstPassStats> ownStats;
    std::atomic<int> analysed{0}; // pictures of the first pass
    std::unique_ptr<schneidi::h264::Encoder> ownEnc; // encode thread
    int64_t ownPackets = 0;
    int ownThreads() const { return s.threads > 0 ? s.threads : std::max(1, int(std::thread::hardware_concurrency())); }
    bool ownKeyAt(int64_t i) const { return i >= 0 && i < int64_t(ownKey.size()) && ownKey[size_t(i)]; }
    // The timeline's hints for output frame i (Settings::hints) as the encoder takes them; false = none
    bool ownHints = true; // option "hints"
    size_t ownHintSpan = 0; // the span the last picture was in (pictures come in order)
    bool ownHintAt(int64_t i, schneidi::h264::EncodeHints& h)
    {
        h = {};
        if (!ownHints || s.hints.isEmpty()) return false;
        const size_t n = size_t(s.hints.size());
        if (ownHintSpan >= n || s.hints[qsizetype(ownHintSpan)].from > i) ownHintSpan = 0;
        while (ownHintSpan < n && s.hints[qsizetype(ownHintSpan)].to <= i) ++ownHintSpan;
        if (ownHintSpan >= n) return false;
        const ExportHintSpan& span = s.hints[qsizetype(ownHintSpan)];
        if (i < span.from) return false;
        h.repeat = span.still;
        for (const QRect& r : span.background) h.background.push_back({r.x(), r.y(), r.width(), r.height()});
        return !h.empty();
    }
    // SCHNEIDI_S264_DUMP=<path prefix> (development): the pictures the own encoder gets as raw yuv420p in
    // <prefix>.yuv and their cuts and hints in <prefix>.hints (h264-proto --hints), to measure the encoder on what
    // the export really gives it
    QFile ownDumpYuv, ownDumpHints;
    void ownDump(const AVFrame* f, bool key, const schneidi::h264::EncodeHints* h)
    {
        if (!ownDumpYuv.isOpen()) return;
        for (int p = 0; p < 3; ++p) {
            const int w = p ? width / 2 : width, rows = p ? height / 2 : height;
            for (int y = 0; y < rows; ++y)
                ownDumpYuv.write(reinterpret_cast<const char*>(f->data[p]) + qsizetype(y) * f->linesize[p], w);
        }
        if (!key && !h) return;
        QByteArray line = QByteArray::number(qlonglong(f->pts));
        if (key) line += " key";
        if (h && h->repeat) line += " repeat";
        if (h)
            for (const auto& r : h->background)
                line += " bg " + QByteArray::number(r.x) + ' ' + QByteArray::number(r.y) + ' ' + QByteArray::number(r.w) + ' '
                        + QByteArray::number(r.h);
        ownDumpHints.write(line + '\n');
    }
    static schneidi::h264::Picture ownPicture(const AVFrame* f)
    {
        schneidi::h264::Picture p;
        p.y = f->data[0];
        p.u = f->data[1];
        p.v = f->data[2];
        p.strideY = f->linesize[0];
        p.strideC = f->linesize[1];
        return p;
    }

    // Smart render
    std::vector<uint8_t> pieceHeader; // parameter sets of the piece encoder (Annex B)
    bool pieceStart = false;          // the next encoded packet is the piece's first: parameter sets before it
    int piecesOpened = 0;             // x265 prints its whole configuration per encoder: only for the first piece
    bool pieceFed = false;            // the piece encoder has pictures
    int64_t videoPackets = 0;

    // ---- Pictures and sound ----
    Own o;
    AVPixelFormat inputFmt = AV_PIX_FMT_NONE; // what the workers write (VAAPI: NV12, uploaded by the encode thread)
    OutputColor::Target target;               // inputFmt as OutputColor layout (planes filled per frame)
    bool direct = false;                      // OutputColor converts (else swscale)
    AVBufferPool* framePool = nullptr;        // buffers of converted pictures (one per picture, all planes)
    int frameBytes = 0;
    AVBufferRef* hwDevice = nullptr;          // VAAPI
    AVBufferRef* hwFrames = nullptr;
    std::vector<std::vector<float>> mixPlanes; // fetch thread: the mix of one output frame (Mixer::outputChannels)

    // Timeline frame shown at output frame i (frame rate conversion): the one showing at that time, floor(i * fps_tl /
    // fps_out). Rounding to the nearest even (lrint, as RateConverter did) repeated and dropped frames unevenly (30 ->
    // 60: 2,1,3,1,3 times) and could land one past the range: the last frame black, or the one after Out.
    int64_t timelineFrame(int64_t i) const
    {
        if (o.rate == o.timelineRate) return o.from + i;
        return o.from + int64_t(std::floor(double(i) * o.timelineRate.fps() / o.rate.fps() + 1e-9));
    }

    // Worker threads render output frames [a, b) and hand them over in order; at most `window` frames ahead of the
    // one taken last (memory: frames in flight stay bounded)
    struct Pump {
        Impl* d = nullptr;
        std::vector<std::thread> threads;
        std::mutex mutex;
        std::condition_variable work, ready;
        int first = 0, next = 0, end = 0, taken = 0, window = 4;
        uint64_t generation = 0;
        bool quit = false;
        struct Done {
            AVFrame* picture = nullptr;
            bool repeat = false; // same timeline frame as the one before: the fetcher reuses that picture
        };
        std::map<int, Done> done;
        AVFrame* last = nullptr; // fetcher: the picture taken last (for repeats)

        void startThreads(int count)
        {
            for (int t = 0; t < count; ++t) threads.emplace_back([this] { loop(); });
        }
        void stopThreads()
        {
            {
                std::lock_guard lock(mutex);
                quit = true;
            }
            work.notify_all();
            ready.notify_all();
            for (std::thread& t : threads)
                if (t.joinable()) t.join();
            threads.clear();
            clear();
            av_frame_free(&last);
        }
        void clear()
        {
            for (auto& [i, f] : done) av_frame_free(&f.picture);
            done.clear();
        }
        // Renders [a, b) from now on (what was left of an earlier range is dropped)
        void run(int a, int b)
        {
            {
                std::lock_guard lock(mutex);
                clear();
                first = next = taken = a;
                end = b;
                ++generation;
            }
            work.notify_all();
        }
        // The range goes on to b: the frames in flight stay, the workers never run dry
        void extend(int b)
        {
            {
                std::lock_guard lock(mutex);
                end = std::max(end, b);
            }
            work.notify_all();
        }
        void loop()
        {
            for (;;) {
                int i = 0;
                uint64_t gen = 0;
                {
                    std::unique_lock lock(mutex);
                    work.wait(lock, [this] { return quit || d->stop || (next < end && next < taken + window); });
                    if (quit || d->stop) return;
                    i = next++;
                    gen = generation;
                }
                Done result;
                if (i > first && d->timelineFrame(i) == d->timelineFrame(i - 1)) result.repeat = true;
                else result.picture = d->makePicture(i);
                {
                    std::lock_guard lock(mutex);
                    if (gen == generation) {
                        done[i] = result;
                        result.picture = nullptr;
                    }
                }
                av_frame_free(&result.picture);
                ready.notify_all();
            }
        }
        // Output frame i's picture (caller owns it); nullptr = stopped or rendering failed
        AVFrame* take(int i)
        {
            Done got;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [&] { return quit || d->stop || done.count(i); });
                if (quit || d->stop) return nullptr;
                got = done[i];
                done.erase(i);
                taken = i + 1;
            }
            work.notify_all();
            if (got.repeat) {
                if (!last) return nullptr;
                got.picture = av_frame_clone(last); // shares the buffer: no copy
                if (got.picture) got.picture->pts = i;
            } else if (!got.picture) {
                return nullptr;
            }
            av_frame_free(&last);
            last = av_frame_clone(got.picture);
            return got.picture;
        }
        // After `stop` was set. Through the mutex: a thread that has just looked at `stop` and is about to wait would
        // miss the call, and nobody calls again once the workers are gone
        void wake()
        {
            { std::lock_guard lock(mutex); }
            work.notify_all();
            ready.notify_all();
        }
    };
    std::unique_ptr<Pump> pump;

    // Worker thread: output frame i rendered and converted into a pooled AVFrame (pts = i); nullptr = failed
    AVFrame* makePicture(int i)
    {
        AVFrame* f = av_frame_alloc();
        if (!f) return nullptr;
        f->format = inputFmt;
        f->width = width;
        f->height = height;
        f->buf[0] = av_buffer_pool_get(framePool);
        if (!f->buf[0]) {
            av_frame_free(&f);
            return nullptr;
        }
        av_image_fill_arrays(f->data, f->linesize, f->buf[0]->data, inputFmt, width, height, 32);
        OutputColor::Target t = target;
        for (int p = 0; p < 4; ++p) {
            t.planes[p] = f->data[p];
            t.strides[p] = f->linesize[p];
        }
        // GPU path: the card writes the encoder's planes itself where it can (8-bit 4:2:0 / NV12)
        Picture::RenderHints hints;
        if (direct) hints.yuv = &t;
        hints.cancel = &stop; // a cancel waits for the workers: decoding and a slow code clip stop (take() gives nothing then)
        const Picture::Frame frame = o.renderer->render(timelineFrame(i), hints);
        if (frame.isNull() || frame.width() != width || frame.height() != height) {
            av_frame_free(&f);
            return nullptr;
        }
        if (frame.yuvWritten()) {
            // done
        } else if (direct) {
            if (frame.bits16()) OutputColor::fromRgba16(frame.bits16(), width, height, frame.stride(), t);
            else OutputColor::fromRgba(frame.bits(), width, height, frame.stride(), t);
        } else {
            // Rare formats: swscale, one context per worker thread
            thread_local SwsContext* sws = nullptr;
            sws = sws_getCachedContext(sws, width, height, AV_PIX_FMT_RGBA, width, height, inputFmt, SWS_BICUBIC, nullptr,
                                       nullptr, nullptr);
            if (!sws) {
                av_frame_free(&f);
                return nullptr;
            }
            const int cs = colorspace == 601 ? SWS_CS_ITU601 : colorspace == 2020 ? SWS_CS_BT2020 : SWS_CS_ITU709;
            const int* table = sws_getCoefficients(cs);
            sws_setColorspaceDetails(sws, table, 1, table, 0, 0, 1 << 16, 1 << 16);
            const uint8_t* src[4] = {frame.bits(), nullptr, nullptr, nullptr};
            const int srcStride[4] = {frame.stride(), 0, 0, 0};
            sws_scale(sws, src, srcStride, 0, height, f->data, f->linesize);
        }
        if (target.space != OutputColorSpace::Auto || s.colorTransfer > 0) {
            f->colorspace = matrixOf(colorspace, height);
            f->color_trc = transfer();
            f->color_primaries = primariesOf(colorspace, height);
            f->color_range = target.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        }
        f->pts = i;
        return f;
    }

    // Pack planar float samples into interleaved encoder sample bytes, appending to pcm
    void packPcm(const float* const* planes, int mixed, int count, std::vector<uint8_t>& pcm) const
    {
        const float* mixL = planes[0];
        const float* mixR = planes[std::min(1, mixed - 1)];
        const int channels = s.audioChannels;
        const size_t at = pcm.size();
        pcm.resize(at + size_t(count) * channels * sampleBytes);
        uint8_t* out = pcm.data() + at;
        const AVSampleFormat packed = av_get_packed_sample_fmt(sampleFmt);
        const int bits = packed == AV_SAMPLE_FMT_S16 ? 16 : std::clamp(o.audioBits > 0 ? o.audioBits : 32, 8, 32);
        for (int k = 0; k < count; ++k)
            for (int c = 0; c < channels; ++c, out += sampleBytes) {
                const double v = channels == 1 ? 0.5 * (double(mixL[k]) + double(mixR[k]))
                                 : c == 0      ? mixL[k]
                                 : c == 1      ? mixR[k]
                                 : c < mixed   ? planes[c][k]
                                               : 0.0;
                switch (packed) {
                case AV_SAMPLE_FMT_S16: {
                    const auto q = int16_t(std::clamp(std::nearbyint(v * 32768.0), -32768.0, 32767.0));
                    std::memcpy(out, &q, 2);
                    break;
                }
                case AV_SAMPLE_FMT_S32: { // rounded to the file's bits, placed in the top bits
                    const double scale = std::ldexp(1.0, bits - 1);
                    const auto q = int64_t(std::clamp(std::nearbyint(v * scale), -scale, scale - 1));
                    const auto w = int32_t(q * (int64_t(1) << (32 - bits)));
                    std::memcpy(out, &w, 4);
                    break;
                }
                case AV_SAMPLE_FMT_U8: *out = uint8_t(std::clamp(std::nearbyint(v * 128.0 + 128.0), 0.0, 255.0)); break;
                default: { // float
                    const float fv = float(v);
                    std::memcpy(out, &fv, 4);
                    break;
                }
                }
            }
    }

    // Fetch thread: the sound of output frame i appended to pcm, one entry per stream: the mix, then each tapped stem
    void soundOwn(int i, std::vector<std::vector<uint8_t>>& pcm)
    {
        Audio::Mixer& mixer = *o.mixer;
        const int taps = mixer.tapCount();
        pcm.resize(1 + size_t(taps));
        int64_t a = 0, b = 0;
        if (o.rate == o.timelineRate) {
            a = mixer.frameStart(o.from + i);
            b = mixer.frameStart(o.from + i + 1);
        } else { // the mixer's rounding on the output's frame grid
            const int64_t base = mixer.frameStart(o.from);
            auto start = [&](int64_t k) {
                const int64_t v = k * int64_t(mixer.rate()) * o.rate.den;
                const int64_t num = 2 * v + o.rate.num, den = 2 * int64_t(o.rate.num);
                return base + (num >= 0 ? num / den : -((-num + den - 1) / den));
            };
            a = start(i);
            b = start(i + 1);
        }
        const int count = int(std::max<int64_t>(0, b - a));
        if (count <= 0) return;
        const int mixed = mixer.outputChannels();
        mixPlanes.resize(size_t(mixed));
        float* planes[Audio::Mixer::kMaxChannels];
        for (int c = 0; c < mixed; ++c) {
            mixPlanes[size_t(c)].resize(size_t(count));
            planes[c] = mixPlanes[size_t(c)].data();
        }
        mixer.render(a, count, planes);
        packPcm(planes, mixed, count, pcm[0]);
        for (int k = 0; k < taps; ++k) {
            mixer.pullTap(k, count, planes);
            packPcm(planes, mixed, count, pcm[size_t(k) + 1]);
        }
    }

    // Fetch thread: output frames [a, b) in order (picture and sound); restart marks a's picture as the
    // first of an encoded piece (smart render)
    bool fetchOwn(int a, int b, bool restart)
    {
        if (b <= a || stop) return !stop;
        if (pump) pump->run(a, b);
        for (int i = a; i < b && !stop; ++i) {
            Item item;
            if (pump) {
                item.picture = pump->take(i);
                if (!item.picture) {
                    if (!stop) fail(noFrame(i));
                    return false;
                }
                item.restart = restart && i == a;
            }
            if (o.mixer && sound) soundOwn(i, item.pcm);
            if (!push(std::move(item))) return false;
        }
        return !stop;
    }

    // Why output frame i has no picture: a source file lost while exporting is named (the user can bring it back)
    QString noFrame(int i) const
    {
        const QString lost = o.renderer ? o.renderer->lostSource() : QString();
        if (!lost.isEmpty())
            return T("Quelldatei nicht mehr lesbar: %1 (Bild %2)").arg(QDir::toNativeSeparators(lost)).arg(i);
        return QStringLiteral("no frame %1 from the timeline").arg(i);
    }

    // Flags such as smartBroke are set before calling it: Exporter::pollWriter reads them once it sees Failed
    void fail(const QString& message, bool encoderProblem = false)
    {
        {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (error.isEmpty()) error = message;
        }
        if (encoderProblem) encoderBroke = true;
        state = State::Failed;
        stop = true;
        wakeQueue();
        if (pump) pump->wake();
    }

    // After `stop` was set (never with the mutex held), as Pump::wake
    void wakeQueue()
    {
        { std::lock_guard<std::mutex> lock(mutex); }
        cond.notify_all();
    }

    bool push(Item item)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cond.wait(lock, [this] { return stop || queue.size() < queueMax; });
        if (stop) {
            freeItem(item);
            return false;
        }
        queue.push_back(std::move(item));
        cond.notify_all();
        return true;
    }

    struct FrameFree {
        void operator()(AVFrame* f) const { av_frame_free(&f); }
    };
    using FramePtr = std::unique_ptr<AVFrame, FrameFree>;

    // Own encoder, bit rate cap: every picture rendered once more for the encoder's first pass (its cheap lookahead
    // analysis of the whole clip, nothing encoded). With it the clip's size at the quality level (its constant quality,
    // or the fixed QP without "crf") is predicted (probeOwnBits); below the cap that level is kept (like x264's CRF
    // under a VBV cap: easy pictures do not fill the cap; the encoder's VBV holds the cap where the prediction was
    // wrong, startOwn), above it the encoder's two-pass rate control aims at the cap.
    bool ownFirstPass()
    {
        // kOwnProbeRuns probe runs of kOwnProbeRun pictures spread evenly over the clip (the whole clip when it is
        // shorter), each coded as the export codes it (B pictures, macroblock tree, cuts, hints) while the first pass
        // goes by: no picture is kept for them
        std::vector<std::pair<int, int>> runs; // first picture, count
        for (int r = 0; r < kOwnProbeRuns; ++r) {
            int a = std::max(0, int(int64_t(s.length) * (2 * r + 1) / (2 * kOwnProbeRuns)) - kOwnProbeRun / 2);
            if (!runs.empty()) a = std::max(a, runs.back().first + runs.back().second);
            const int n = std::min(kOwnProbeRun, s.length - a);
            if (n >= 2) runs.push_back({a, n});
        }
        std::vector<OwnProbe> probes;
        std::unique_ptr<schneidi::h264::Encoder> probe;
        try {
            // (batches side by side, same numbers; with B pictures also the probe the adaptive placement plans with)
            schneidi::h264::FirstPass pass(width, height, ownThreads(), ownBframes, size_t(ownAnalysisMb) << 20,
                                           ownConfig().softCutKeys);
            pump->run(0, s.length);
            for (int i = 0; i < s.length && !stop; ++i) {
                FramePtr f(pump->take(i));
                if (!f) {
                    if (!stop) fail(noFrame(i));
                    return false;
                }
                pass.add(ownPicture(f.get()), ownKeyAt(i));
                for (const auto& [a, n] : runs) {
                    if (i < a || i >= a + n) continue;
                    if (i == a) {
                        probe = std::make_unique<schneidi::h264::Encoder>(ownProbeConfig());
                        probes.push_back({a, {}, {}});
                    }
                    schneidi::h264::EncodeHints hints;
                    const bool hinted = ownHintAt(i, hints);
                    probeOwnTake(probes.back(), probe->encode(ownPicture(f.get()), ownKeyAt(i), hinted ? &hints : nullptr), *probe);
                    if (i == a + n - 1) {
                        for (std::vector<uint8_t> au; !(au = probe->flush()).empty();) probeOwnTake(probes.back(), au, *probe);
                        probe.reset();
                    }
                }
                ++analysed;
            }
            probe.reset();
            if (stop) return false;
            ownStats = pass.stats();
            const double bits = probeOwnBits(*ownStats, probes);
            const double cap = ownBitrateK * 1000.0 * s.length / std::max(1.0, fps);
            // Margin for the prediction's error (within 5 % on a game highlight, a short and a talk, 22.11.2026)
            ownFixedQp = bits > 0 && bits < kOwnFixedShare * cap;
            if (ownFixedQp) ownStats.reset(); // (only the two passes towards the cap use it: not kept for the export)
            qInfo("Export: own H.264, %s %d predicts %.0f kbit/s for the cap %d kbit/s: %s", ownCrf > 0 ? "CRF" : "QP",
                  ownCrf > 0 ? ownCrf : ownQp, bits / 1000.0 * std::max(1.0, fps) / std::max(1, s.length), ownBitrateK,
                  ownFixedQp ? (ownCrf > 0 ? "constant quality" : "fixed QP") : "two passes towards the cap");
        } catch (const std::exception& e) {
            fail(QStringLiteral("s264, first pass: %1").arg(e.what()), true);
            return false;
        }
        return !stop;
    }
    static constexpr double kOwnFixedShare = 0.8;
    static constexpr double kOwnCapEndFill = 0.5, kOwnCapEndRaise = 6.0; // (startOwn, quality level under a cap)
    static constexpr int kOwnGop = 250; // key picture at least every 250 pictures (ownConfig, probeOwnBits)
    // 5 x 20 pictures: within 5 % on the three projects of 22.11.2026 (3 x 30: talk -33 %, its runs on still
    // pictures; 9 x 10: up to -28 %): about 10 % of the pictures coded once more, 2-3 s of a 1080p60 render of 15 s
    // on 5 threads
    static constexpr int kOwnProbeRuns = 5, kOwnProbeRun = 20;

    // The encoder's settings as the export codes (two passes: without the bit rate, startOwn adds it)
    schneidi::h264::EncoderConfig ownConfig() const
    {
        schneidi::h264::EncoderConfig c;
        c.width = width;
        c.height = height;
        c.qp = ownQp;
        // Key frame at least every 250 pictures (x264's default), cuts and scene changes in between
        c.gop = kOwnGop;
        // The cuts (ownKey) are key frames where the picture changes there; a still taken from the clip after it, or
        // the same view from another file, continues as a P picture (the first pass knows the same)
        // (they need the lookahead's scene test: without one every cut stays a key frame)
        if (ownLookahead >= 0) c.lookahead = ownLookahead;
        c.softCutKeys = c.lookahead > 0;
        c.threads = ownThreads();
        c.fps = fps;
        c.bframes = ownBframes;
        c.speed = ownSpeed;
        if (ownCrf > 0) c.crf = ownCrf; // (ignored where startOwn adds a bit rate)
        return c;
    }

    // A probe run's encoder: the export's settings with half the threads and no frame threads, as it runs next to
    // the first pass's workers (neither changes a bit of the stream)
    schneidi::h264::EncoderConfig ownProbeConfig() const
    {
        schneidi::h264::EncoderConfig c = ownConfig();
        c.threads = std::max(1, c.threads / 2);
        c.frameThreads = false;
        return c;
    }

    // A probe run of ownFirstPass coded at ownQp: per picture of the run (display order) its bits and type
    struct OwnProbe {
        int at = 0;
        std::vector<double> bits;
        std::vector<char> type;
    };
    static void probeOwnTake(OwnProbe& p, const std::vector<uint8_t>& au, const schneidi::h264::Encoder& enc)
    {
        if (au.empty()) return;
        const size_t d = size_t(std::max(0, enc.lastDisplayIndex()));
        if (p.bits.size() <= d) {
            p.bits.resize(d + 1, 0);
            p.type.resize(d + 1, 'P');
        }
        p.bits[d] = double(au.size()) * 8;
        p.type[d] = enc.lastType();
    }

    // Bits of the whole clip as the export codes it (ownQp, or constant quality): the probe runs' bits per first-pass
    // need (firstPassNeed: the costs over the quantiser step above a dead zone - bits per plain cost sum differ 3-4x
    // between calm and moving pictures, and a P picture right after a key picture costs half of one further on) for I
    // pictures and for the others, times the clip's needs (key pictures placed as the encoder places them). Under
    // constant quality each picture's need is taken at the QP that mode gives it (crfFirstPassQps): a probe run is
    // coded by an encoder of its own, which measures complexity against the run's own mean, while the export measures
    // it against the whole clip's - a run of game footage comes out finer, a run of still pictures coarser than in the
    // export. 0 = no usable run.
    double probeOwnBits(const schneidi::h264::FirstPassStats& st, const std::vector<OwnProbe>& probes) const
    {
        const int mbs = ((width + 15) / 16) * ((height + 15) / 16);
        const schneidi::h264::EncoderConfig cfg = ownConfig();
        const bool crf = cfg.crf >= 0;
        const std::vector<double> clipQp = crf ? schneidi::h264::crfFirstPassQps(st, cfg, 0, st.size()) : std::vector<double>{};
        auto need = [&](size_t i, bool key, const std::vector<double>& qps, size_t first) {
            const double qp = crf && i - first < qps.size() ? qps[i - first] : ownQp;
            return schneidi::h264::firstPassNeed(st, i, key, key ? qp - 3 : qp, mbs);
        };
        double needI = 0, needP = 0;
        int since = 0;
        for (size_t i = 0; i < st.size(); ++i, ++since) {
            const bool key = i == 0 || since >= kOwnGop || st.forceKeyframe[i] || (st.sceneChange[i] && since >= 6);
            if (key) since = 0;
            (key ? needI : needP) += need(i, key, clipQp, 0);
        }
        double bitsI = 0, probeI = 0, bitsP = 0, probeP = 0;
        for (const OwnProbe& p : probes) {
            const std::vector<double> runQp =
                crf ? schneidi::h264::crfFirstPassQps(st, cfg, size_t(p.at), size_t(p.at) + p.bits.size()) : std::vector<double>{};
            for (size_t d = 0; d < p.bits.size(); ++d) {
                const size_t i = size_t(p.at) + d;
                if (i >= st.size()) break;
                const bool key = p.type[d] == 'I';
                (key ? bitsI : bitsP) += p.bits[d];
                (key ? probeI : probeP) += need(i, key, runQp, size_t(p.at));
            }
        }
        if (probeI <= 0 || probeP <= 0) return 0;
        static const bool kTrace = schneidi::h264::devEnv("SCHNEIDI_OWN_PROBE_TRACE") != nullptr; // (with SCHNEIDI_S264_DEV=1)
        if (kTrace)
            qInfo("Export: own H.264 probes: I %.0f bits / %.0f need, P %.0f / %.0f; clip need I %.0f, P %.0f", bitsI,
                  probeI, bitsP, probeP, needI, needP);
        return bitsI / probeI * needI + bitsP / probeP * needP;
    }

    void fetch()
    {
        if (smart) fetchSmart();
        else if (own && ownBitrateK > 0 && pump && !ownFirstPass()) {} // failed or canceled: only the end below
        else fetchOwn(0, s.length, false);
        Item end;
        end.end = true;
        push(std::move(end));
    }

    // ---- Smart render, fetch thread ----

    // A file whose pictures may be copied: its own demuxer, packets as Annex B with parameter sets before key frames
    struct Source {
        AVFormatContext* fmt = nullptr;
        AVBSFContext* bsf = nullptr;
        AVPacket* pkt = nullptr;
        int index = -1;
        double fps = 0;
        int64_t firstPts = AV_NOPTS_VALUE;
        std::shared_ptr<AVCodecParameters> params; // the stream after the bit stream filter
        Video::FileGeneration generation; // the file opened here
        std::deque<AVPacket*> ready;
        bool eof = false;
        ~Source()
        {
            for (AVPacket*& p : ready) av_packet_free(&p);
            av_packet_free(&pkt);
            av_bsf_free(&bsf);
            avformat_close_input(&fmt);
        }
        // Stream frame position like engine/video/Reader: from the first key frame, rounded
        int64_t position(const AVPacket* p) const
        {
            const int64_t pts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
            return Video::framePosition(pts, firstPts, fmt->start_time, fmt->streams[index]->time_base, fps);
        }
        // Next packet of the stream (caller frees it), nullptr at the end or on a read error
        AVPacket* next()
        {
            for (;;) {
                if (!ready.empty()) {
                    AVPacket* p = ready.front();
                    ready.pop_front();
                    return p;
                }
                if (eof) return nullptr;
                const int r = av_read_frame(fmt, pkt);
                if (r < 0) {
                    eof = true;
                    av_bsf_send_packet(bsf, nullptr);
                } else if (pkt->stream_index != index) {
                    av_packet_unref(pkt);
                    continue;
                } else if (av_bsf_send_packet(bsf, pkt) < 0) { // takes the packet
                    av_packet_unref(pkt);
                    eof = true;
                    return nullptr;
                }
                for (;;) {
                    AVPacket* out = av_packet_alloc();
                    if (!out || av_bsf_receive_packet(bsf, out) < 0) {
                        av_packet_free(&out);
                        break;
                    }
                    if (out->pts == AV_NOPTS_VALUE && out->dts == AV_NOPTS_VALUE) av_packet_free(&out);
                    else ready.push_back(out);
                }
            }
        }
        // Read on from the key frame at or before stream position `position`
        void seek(int64_t position)
        {
            for (AVPacket*& p : ready) av_packet_free(&p);
            ready.clear();
            eof = false;
            const int64_t ts = Video::frameTimestamp(position, firstPts, fmt->start_time, fmt->streams[index]->time_base, fps);
            av_seek_frame(fmt, index, std::max<int64_t>(ts, 0), AVSEEK_FLAG_BACKWARD);
            av_bsf_flush(bsf);
        }
    };
    std::map<QString, std::unique_ptr<Source>> sources; // nullptr = does not fit, encode
    struct Opened {
        std::unique_ptr<Source> source; // nullptr = does not fit
        QString why;                    // ... for the log
    };

    // Opens the files of the spans ahead of the fetch thread (20-60 ms each), a few at once and at most kWindow files
    // before it needs them
    struct Ahead {
        static constexpr int kThreads = 4, kWindow = 6;
        std::vector<QString> files; // each once, as the spans come
        std::vector<std::thread> threads;
        std::mutex mutex;
        std::condition_variable changed;
        std::map<QString, Opened> done;
        size_t next = 0, wanted = 0; // index of the file opened next, asked for last
        bool quit = false;

        ~Ahead()
        {
            {
                std::lock_guard lock(mutex);
                quit = true;
            }
            changed.notify_all();
            for (std::thread& t : threads) t.join();
        }
        void loop(Impl* d)
        {
            std::unique_lock lock(mutex);
            for (;;) {
                changed.wait(lock, [this] { return quit || next >= files.size() || next <= wanted + kWindow; });
                if (quit || d->stop || next >= files.size()) {
                    changed.notify_all(); // (take() waits for a file nobody begins any more)
                    return;
                }
                const QString path = files[next++];
                lock.unlock();
                Opened o = d->openSource(path);
                lock.lock();
                done[path] = std::move(o);
                changed.notify_all();
            }
        }
        // The file at index i (each is taken once), waiting for it; nullopt = stopped before it was begun
        std::optional<Opened> take(size_t i, const std::atomic<bool>& stop)
        {
            std::unique_lock lock(mutex);
            wanted = std::max(wanted, i);
            changed.notify_all();
            changed.wait(lock, [&] { return done.contains(files[i]) || (stop && i >= next); });
            const auto it = done.find(files[i]);
            if (it == done.end()) return std::nullopt;
            Opened o = std::move(it->second);
            done.erase(it);
            return o;
        }
    };
    std::unique_ptr<Ahead> ahead;

    void openAhead()
    {
        std::vector<QString> files;
        for (const SmartRender::Span& span : s.copy)
            if (std::find(files.begin(), files.end(), span.file) == files.end()) files.push_back(span.file);
        const int threads = std::min({Ahead::kThreads, int(files.size()) - 1, ownThreads()});
        if (threads < 1) return;
        ahead = std::make_unique<Ahead>();
        ahead->files = std::move(files);
        for (int t = 0; t < threads; ++t) {
            try {
                ahead->threads.emplace_back([this, a = ahead.get()] { a->loop(this); });
            } catch (const std::system_error&) { // no more threads: fewer, or the fetch thread opens them itself
                break;
            }
        }
        if (ahead->threads.empty()) ahead.reset();
    }

    Source* sourceFor(const QString& path)
    {
        auto it = sources.find(path);
        if (it != sources.end()) return it->second.get();
        std::optional<Opened> opened;
        if (ahead) {
            const auto at = std::find(ahead->files.begin(), ahead->files.end(), path);
            if (at != ahead->files.end()) opened = ahead->take(size_t(at - ahead->files.begin()), stop);
        }
        if (stop) return nullptr;
        if (!opened) opened = openSource(path);
        if (!opened->source)
            qInfo("Export: smart render encodes %s (%s)", qPrintable(QFileInfo(path).fileName()), qPrintable(opened->why));
        Source* result = opened->source.get();
        sources.emplace(path, std::move(opened->source));
        return result;
    }

    // Any thread (reads only what is set before the threads start)
    Opened openSource(const QString& path) const
    {
        // What the render path makes of the file (frame rate guess, color, rotation): the copy must show
        // the same pictures
        const std::shared_ptr<const Video::SourceFacts> facts = o.facts->of(path);
        if (!facts->ok) return {nullptr, facts->error};
        const Video::Info& info = facts->info;
        const auto codec = AVCodecID(facts->codecId);
        auto fields = AVFieldOrder(info.fieldOrder);
        // Not stated by the stream: the decoder's flag on the first picture. Interlaced pictures are deinterlaced
        // everywhere else (Video::Reader::Options::deinterlace): copied packets would put the woven fields back
        if (fields == AV_FIELD_UNKNOWN && codec == codecId) {
            Video::Reader::Options ro;
            ro.threads = 1;
            ro.hardware = false;
            ro.deinterlace = false; // the pictures as the packets hold them
            QString error;
            const auto reader = Video::Reader::open(path, ro, &error);
            if (!reader) return {nullptr, error};
            if (const auto first = reader->picture(0); first && !first->progressive) fields = AV_FIELD_TT;
        }
        auto why = [&]() -> const char* {
            if (codec != codecId) return "other codec";
            if (info.width != width || info.height != height) return "other size";
            if (av_cmp_q(info.sar, aspect) != 0) return "other pixel aspect";
            if (av_cmp_q(info.frameRate, rate) != 0) return "other frame rate";
            if (info.format != streamFormat(pixFmt)) return "other pixel format";
            if (info.fullRange || info.colorspace != colorspace) return "other color";
            // HLG/PQ (even with a BT.709 matrix): mapped to SDR, never its packets as they are
            if (info.tone.active()) return "HDR";
            if (info.rotation != 0) return "rotated";
            if (fields != AV_FIELD_PROGRESSIVE && fields != AV_FIELD_UNKNOWN) return "interlaced";
            return nullptr;
        };
        if (const char* reason = why()) return {nullptr, QString::fromLatin1(reason)};
        auto src = std::make_unique<Source>();
        const QByteArray file = path.toUtf8();
        const auto cannot = [](const char* what) { return Opened{nullptr, QString::fromLatin1(what)}; };
        if (OpenMedia::input(&src->fmt, file.constData()) < 0
            || avformat_find_stream_info(src->fmt, nullptr) < 0 || info.index >= int(src->fmt->nb_streams))
            return cannot("cannot be opened");
        // Written anew since the look at it: all of the above is about another file. Asked after the opening, so the
        // file held open here is the one looked at
        if (Video::FileGeneration::of(path) != facts->generation) return cannot("file changed meanwhile");
        src->generation = facts->generation;
        src->index = info.index;
        AVStream* st = src->fmt->streams[info.index];
        src->fps = av_q2d(info.frameRate);
        src->pkt = av_packet_alloc();
        const AVBitStreamFilter* filter = av_bsf_get_by_name(codec == AV_CODEC_ID_H264 ? "h264_mp4toannexb" : "hevc_mp4toannexb");
        if (!src->pkt || !filter || av_bsf_alloc(filter, &src->bsf) < 0) return cannot("no bitstream filter");
        avcodec_parameters_copy(src->bsf->par_in, st->codecpar);
        src->bsf->time_base_in = st->time_base;
        if (av_bsf_init(src->bsf) < 0) return cannot("bitstream filter failed");
        src->params = std::shared_ptr<AVCodecParameters>(avcodec_parameters_alloc(),
                                                          [](AVCodecParameters* p) { avcodec_parameters_free(&p); });
        if (!src->params || avcodec_parameters_copy(src->params.get(), src->bsf->par_out) < 0) return cannot("out of memory");
        src->params->codec_tag = 0;
        // As the Reader: frame 0 is the first key frame
        for (int n = 0; n < 500 && src->firstPts == AV_NOPTS_VALUE; ++n) {
            if (av_read_frame(src->fmt, src->pkt) < 0) break;
            if (src->pkt->stream_index == src->index && (src->pkt->flags & AV_PKT_FLAG_KEY))
                src->firstPts = src->pkt->dts != AV_NOPTS_VALUE && src->pkt->dts < 0
                                    ? 0
                                    : (src->pkt->pts != AV_NOPTS_VALUE ? src->pkt->pts : src->pkt->dts);
            av_packet_unref(src->pkt);
        }
        av_seek_frame(src->fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
        return {std::move(src), {}};
    }

    // Sound of output frame i (frames come in order) appended to pcm
    bool nextSound(int i, std::vector<std::vector<uint8_t>>& pcm)
    {
        if (i != soundNext) {
            fail(QStringLiteral("sound of frame %1 asked, %2 is next").arg(i).arg(soundNext));
            return false;
        }
        if (o.mixer && sound) soundOwn(i, pcm);
        ++soundNext;
        return true;
    }

    // Output frames from pos up to b are encoded: they go on the piece begun last or, after a copied GOP, begin a new
    // one (a new encoder). Handed over but for the last `keep` of them: the workers render those while the caller
    // looks at the next file, and a call with a later b goes on without them ever waiting for work.
    bool pieceOpen = false, pieceBegins = false; // ... and none of its pictures handed over yet
    bool encodeTo(int& pos, int b, int keep = 0)
    {
        if (b <= pos || stop) return !stop;
        // The pictures from the pump, the sound in order (nextSound)
        if (pieceOpen) {
            pump->extend(b);
        } else {
            pump->run(pos, b);
            pieceOpen = pieceBegins = true;
        }
        for (; pos < b - keep && !stop; ++pos) {
            Item item;
            item.picture = pump->take(pos);
            if (!item.picture) {
                if (!stop) fail(noFrame(pos));
                return false;
            }
            item.restart = std::exchange(pieceBegins, false);
            if (!nextSound(pos, item.pcm) || !push(std::move(item))) return false;
        }
        return !stop;
    }

    // One GOP from the IDR packet `first` up to the next IDR (returned in `next`, nullptr at the end of the file)
    struct Gop {
        std::vector<AVPacket*> packets;
        int64_t start = 0; // stream position of the IDR picture
        int count = 0;
        bool whole = false; // contiguous positions start … start + count - 1, decodable with kDelay
        const char* why = nullptr; // not whole: the reason, for the log
        ~Gop() { freePackets(packets); }
    };

    void readGop(Source& src, AVPacket* first, Gop& g, AVPacket*& next, int64_t limit)
    {
        g.packets.push_back(first);
        g.start = src.position(first);
        size_t bytes = size_t(first->size);
        next = nullptr;
        for (;;) {
            AVPacket* p = src.next();
            if (!p) break;
            if (hasIdr(p, codecId)) {
                next = p;
                break;
            }
            bytes += size_t(p->size);
            g.packets.push_back(p);
            // Way past the span or too large to hold: not copied anyway
            if (bytes > kMaxGopBytes || src.position(p) > limit + 1000) {
                g.why = bytes > kMaxGopBytes ? "GOP too large" : "GOP too long";
                return;
            }
        }
        std::vector<int64_t> pos;
        pos.reserve(g.packets.size());
        for (size_t j = 0; j < g.packets.size(); ++j) {
            const int64_t q = src.position(g.packets[j]) - g.start;
            if (int64_t(j) - q > kDelay) { // shown later than the decode times allow
                g.why = "pictures reordered too far";
                return;
            }
            pos.push_back(q);
        }
        std::sort(pos.begin(), pos.end());
        for (size_t j = 0; j < pos.size(); ++j)
            if (pos[j] != int64_t(j)) { // gap, double or earlier picture (open GOP, frame rate changes)
                g.why = "pictures missing or doubled (open GOP or variable frame rate)";
                return;
            }
        g.count = int(pos.size());
        // Next GOP right behind (a gap in between: the Reader holds this GOP's last picture there, a copy has none)
        g.whole = !next || src.position(next) == g.start + g.count;
        if (!g.whole) g.why = "gap before the next key frame";
    }

    // Copy what fits of span. `pos` = first output frame not written yet. What comes before a copied GOP is one piece
    // (clips before it, refused GOPs): a piece is a new encoder and new work for the picture workers, one per clip cost
    // a third of an export's time. What does not fit stays behind pos, for the next span, copied GOP or the end.
    bool copySpan(const SmartRender::Span& span, int& pos)
    {
        // Up to this span nothing is copied any more: encoded now, not only once a later GOP turned out to fit (a cut
        // of 30 recordings without one looked at all of them before its first picture)
        if (!encodeTo(pos, span.from, pump->window)) return false;
        Source* src = sourceFor(span.file);
        if (!src) return !stop;
        const int64_t s0 = span.sourceFrame, s1 = s0 + (span.to - span.from);
        src->seek(s0);
        AVPacket* p = nullptr;
        while ((p = src->next())) { // first IDR at or after s0
            const int64_t at = src->position(p);
            if (at >= s1) break;
            if (at >= s0 && hasIdr(p, codecId)) break;
            av_packet_free(&p);
        }
        if (!p || src->position(p) >= s1) {
            av_packet_free(&p);
            qInfo("Export: smart render encodes %s at %d..%d (no IDR key frame there)", qPrintable(QFileInfo(span.file).fileName()),
                  span.from, span.to);
            return true;
        }
        int out = span.from + int(src->position(p) - s0);
        while (p && !stop) {
            auto g = std::make_unique<Gop>();
            AVPacket* next = nullptr;
            readGop(*src, p, *g, next, s1);
            p = next;
            // Written over in place while it is open: these packets may be another video's. Asked after they are read
            // (a file replaced by a new one of its name does not matter here, but is not told apart: encoded too; one
            // that is only gone stays readable here, and nobody else could open it)
            const auto now = Video::FileGeneration::of(span.file);
            if (g->whole && now.size >= 0 && now != src->generation) {
                g->whole = false;
                g->why = "file changed meanwhile";
            }
            if (g->whole && s.maxBitrateK > 0) { // "Web" quality: a copy must stay below the cap like the encoder
                int64_t bytes = 0;
                for (const AVPacket* q : g->packets) bytes += q->size;
                if (double(bytes) * 8 / 1000 * fps / g->count > s.maxBitrateK) {
                    g->whole = false;
                    g->why = "above the bit rate cap";
                }
            }
            if (!g->whole || g->start + g->count > s1) { // ends behind the span: encode from its start
                if (g->why)
                    qInfo("Export: smart render encodes %s from %d (%s)", qPrintable(QFileInfo(span.file).fileName()), out, g->why);
                break;
            }
            if (!encodeTo(pos, out)) {
                av_packet_free(&p);
                return false;
            }
            Item item;
            item.frames = g->count;
            item.params = src->params;
            const int64_t shift = int64_t(out) - g->start;
            for (AVPacket* q : g->packets) {
                q->pts = src->position(q) + shift;
                q->dts = AV_NOPTS_VALUE;
                q->duration = 1;
            }
            item.packets = std::move(g->packets);
            pieceOpen = false;
            for (int i = 0; i < item.frames; ++i)
                if (!nextSound(out + i, item.pcm)) {
                    freeItem(item);
                    av_packet_free(&p);
                    return false;
                }
            out += item.frames;
            pos = out;
            copied += item.frames;
            if (!push(std::move(item))) {
                av_packet_free(&p);
                return false;
            }
            if (!p || src->position(p) >= s1) break;
        }
        av_packet_free(&p);
        return !stop;
    }

    void fetchSmart()
    {
        int pos = 0;
        bool ok = true;
        openAhead();
        for (const SmartRender::Span& span : s.copy) {
            if (!ok || stop) break;
            const int from = std::max(span.from, pos), to = std::min(span.to, s.length);
            if (from >= to) continue;
            ok = copySpan({from, to, span.file, span.sourceFrame + (from - span.from)}, pos);
        }
        ahead.reset();
        if (ok) encodeTo(pos, s.length);
        sources.clear();
    }

    bool open()
    {
        const QByteArray path = s.path.toUtf8();
        const QByteArray muxer = s.muxer.toUtf8();
        int r = avformat_alloc_output_context2(&oc, nullptr, muxer.isEmpty() ? nullptr : muxer.constData(), path.constData());
        if (r < 0 || !oc) {
            fail(QStringLiteral("no muxer for %1: %2").arg(s.path, avError(r)));
            return false;
        }
        packet = av_packet_alloc();
        if (!packet) {
            fail(QStringLiteral("out of memory"));
            return false;
        }
        // Video (smart render: one encoder per piece, the stream gets the first item's parameters)
        if (!s.videoCodec.isEmpty()) {
            // The own encoder takes 8-bit 4:2:0 only (supportsOwn refuses the rest before, this is the last guard)
            if (isOwnH264(s.videoCodec) && pixFmt != AV_PIX_FMT_YUV420P) {
                fail(QStringLiteral("s264 writes only 8-bit 4:2:0 (yuv420p), not %1").arg(s.pixFmt));
                return false;
            }
            // ... and not tiny pictures or ones above the highest level (before the first pass, not after it)
            if (isOwnH264(s.videoCodec)) {
                if (const QString problem = ownSizeProblem(QSize(width, height), fps); !problem.isEmpty()) {
                    fail(problem);
                    return false;
                }
            }
            if (pixFmt == AV_PIX_FMT_VAAPI && !openHardware()) return false;
            vst = avformat_new_stream(oc, nullptr);
            if (!vst) {
                fail(QStringLiteral("out of memory"));
                return false;
            }
            vst->time_base = av_inv_q(rate);
            vst->avg_frame_rate = rate;
            vst->sample_aspect_ratio = aspect;
            if (!s.externalProgram.isEmpty()) {
                if (!startExternal()) return false;
            } else if (!smart && !own) { // (the own encoder starts with the first picture: startOwn)
                if (!(venc = newVideoEncoder())) return false;
                avcodec_parameters_from_context(vst->codecpar, venc);
            }
        }
        // Sound: the mix, then the stems (named like their tracks; players play the mix, the default stream)
        if (!s.audioCodec.isEmpty()) {
            const AVCodec* acodec = avcodec_find_encoder_by_name(s.audioCodec.toUtf8().constData());
            sounds.resize(1 + size_t(o.mixer ? o.mixer->tapCount() : 0));
            for (size_t k = 0; k < sounds.size(); ++k) {
                SoundOut& a = sounds[k];
                a.st = acodec ? avformat_new_stream(oc, acodec) : nullptr;
                a.enc = acodec ? avcodec_alloc_context3(acodec) : nullptr;
                if (!a.st || !a.enc) {
                    fail(QStringLiteral("audio encoder %1 not available").arg(s.audioCodec));
                    return false;
                }
                a.enc->sample_fmt = sampleFmt;
                a.enc->sample_rate = s.audioRate;
                setEncoderLayout(a.enc, acodec, s.audioChannels);
                a.enc->time_base = AVRational{1, s.audioRate};
                a.st->time_base = a.enc->time_base;
                if (s.audioBitrateK > 0) a.enc->bit_rate = int64_t(s.audioBitrateK) * 1000;
                if (oc->oformat->flags & AVFMT_GLOBALHEADER) a.enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
                // FFmpeg's AAC encoder: its noise shaping (TNS) and noise substitution (PNS) put clicks into loud voices
                // over game sound (up to 0.5 of full scale, 32 of them in a minute at 192 kbit/s). Without them none, and
                // the sound is closer to the mix at every bit rate (128 to 320 kbit/s measured)
                if (std::strcmp(acodec->name, "aac") == 0) {
                    for (const char* tool : {"aac_tns", "aac_pns"}) av_opt_set_int(a.enc->priv_data, tool, 0, 0);
                    // FFmpeg 9.1 made "nmr" the default: four times the error on sudden sounds (Arch, test_export_audio)
                    if (const int e = av_opt_set(a.enc->priv_data, "aac_coder", "twoloop", 0); e < 0)
                        qWarning("Export: this FFmpeg refuses AAC's two loop coder (%s); its default is used", qPrintable(avError(e)));
                }
                if ((r = avcodec_open2(a.enc, acodec, nullptr)) < 0) {
                    fail(QStringLiteral("audio encoder %1 cannot be opened: %2").arg(s.audioCodec, avError(r)));
                    return false;
                }
                avcodec_parameters_from_context(a.st->codecpar, a.enc);
                a.frameSize = a.enc->frame_size > 0 ? a.enc->frame_size : 1024; // PCM takes any size
                if (sounds.size() > 1) {
                    const QString title = k == 0 ? s.mixName : s.stemNames.value(int(k) - 1);
                    if (!title.isEmpty()) { // Matroska/WebM read "title", MP4/MOV the track's handler name
                        av_dict_set(&a.st->metadata, "title", title.toUtf8().constData(), 0);
                        av_dict_set(&a.st->metadata, "handler_name", title.toUtf8().constData(), 0);
                    }
                    a.st->disposition = k == 0 ? AV_DISPOSITION_DEFAULT : 0;
                }
            }
        }
        if (!openTextStreams()) return false;
        return smart || external || own || writeHeader();
    }

    // Own encoder, at the first picture (the first pass is done by then): the encoder, the stream's parameters from
    // its parameter sets (MP4/MOV make an avcC of them, Matroska its CodecPrivate) and the header
    bool startOwn()
    {
        schneidi::h264::EncoderConfig c = ownConfig();
        if (ownBitrateK > 0 && !ownFixedQp) {
            c.bitrateKbps = ownBitrateK;
            c.firstPass = ownStats;
        } else if (ownBitrateK > 0) {
            // The quality level (constant quality or fixed QP) under the cap: the VBV holds it where the prediction was
            // too low (a buffer of two seconds, as x264 gets it under a cap; Exporter::encoderOptions). At the end the
            // buffer is still half full (the file at most 0.8 s of the cap's rate above it, 0.9 full at the start), and
            // that demand alone raises the QP by at most 6: a too low prediction with the hardest part last would
            // otherwise code the last lookahead at QP 51
            c.vbvMaxrateKbps = ownBitrateK;
            c.vbvBufsizeKbits = 2 * ownBitrateK;
            c.vbvEndFill = kOwnCapEndFill;
            c.vbvEndRaiseMax = kOwnCapEndRaise;
        }
        // The colour tags exactly as an FFmpeg encoder gets them (newVideoEncoder): the VUI of the SPS and the stream's
        // parameters below say the same (AVColor* values are the H.273 codes the VUI carries)
        const AVColorSpace matrix = matrixOf(colorspace, height);
        const AVColorTransferCharacteristic trc = transfer();
        const AVColorPrimaries primaries = primariesOf(colorspace, height);
        c.colourPrimaries = int(primaries);
        c.transferCharacteristics = int(trc);
        c.matrixCoefficients = int(matrix);
        c.fullRange = target.fullRange;
        // The bit rate is known now (two passes): the level must take it too
        if (const QString problem = ownLevelProblem(c); !problem.isEmpty()) {
            fail(problem);
            return false;
        }
        std::vector<uint8_t> header;
        try {
            ownEnc = std::make_unique<schneidi::h264::Encoder>(c);
            header = ownEnc->headers();
        } catch (const std::exception& e) {
            fail(QStringLiteral("s264 cannot be opened: %1").arg(e.what()), true);
            return false;
        }
        AVCodecParameters* par = vst->codecpar;
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = AV_CODEC_ID_H264;
        par->codec_tag = 0;
        par->width = width;
        par->height = height;
        par->format = AV_PIX_FMT_YUV420P;
        par->color_space = matrix;
        par->color_trc = trc;
        par->color_primaries = primaries;
        par->color_range = c.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        par->field_order = AV_FIELD_PROGRESSIVE;
        par->sample_aspect_ratio = aspect;
        // Pictures shown after a later-decoded one (the dts shift writeOwn uses: B pictures 1, B pyramid 2; 0 =
        // decode order = picture order). MP4/MOV get their ctts and edit list from pts != dts, Matroska its BlockGroups
        par->video_delay = ownEnc->reorderDelay();
        // Level as the encoder writes it into the SPS; the profile from the SPS (after its start code and NAL header)
        par->level = schneidi::h264::levelIdcFor(c);
        for (size_t i = 0; i + 4 < header.size(); ++i)
            if (header[i] == 0 && header[i + 1] == 0 && header[i + 2] == 1 && (header[i + 3] & 0x1f) == 7) {
                par->profile = header[i + 4];
                break;
            }
        av_freep(&par->extradata);
        par->extradata = static_cast<uint8_t*>(av_mallocz(header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata) {
            fail(QStringLiteral("out of memory"));
            return false;
        }
        std::memcpy(par->extradata, header.data(), header.size());
        par->extradata_size = int(header.size());
        return writeHeader();
    }

    // Own encoder: one access unit (Annex B, one picture) into the muxer, in coding order. pts = the picture's place in
    // display order (lastDisplayIndex), dts = the access unit's number minus the encoder's reorder delay (B pictures:
    // the reference picture after a run is decoded one frame time before the first B picture of the run is shown, with
    // the B pyramid two, as the middle B reference comes before its outer B pictures; without B pictures pts = dts =
    // the number). The first dts is -reorderDelay() with B pictures: MP4 writes negative composition offsets
    // (+negative_cts_offsets, writeHeader), MOV an edit list, Matroska shifts every stream by the same amount
    // (avoid_negative_ts), so sound and picture stay together.
    bool writeOwn(const std::vector<uint8_t>& au)
    {
        if (av_new_packet(packet, int(au.size())) < 0) {
            fail(QStringLiteral("out of memory"));
            return false;
        }
        std::memcpy(packet->data, au.data(), au.size());
        packet->pts = ownEnc->lastDisplayIndex();
        packet->dts = ownPackets++ - ownEnc->reorderDelay();
        if (packet->pts < packet->dts) {
            fail(QStringLiteral("s264: picture %1 shown before it is decoded").arg(packet->pts));
            return false;
        }
        packet->duration = 1;
        if (hasIdr(packet, AV_CODEC_ID_H264)) packet->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(packet, av_inv_q(rate), vst->time_base);
        packet->stream_index = vst->index;
        const int w = av_interleaved_write_frame(oc, packet);
        if (w < 0) {
            fail(QStringLiteral("writing failed: %1").arg(avError(w)));
            return false;
        }
        return true;
    }

    // Own encoder: picture in (its output frame number = pts), the access unit that is ready out
    bool encodeOwn(const AVFrame* f)
    {
        std::vector<uint8_t> au;
        try {
            schneidi::h264::EncodeHints hints;
            const bool hinted = ownHintAt(f->pts, hints);
            ownDump(f, ownKeyAt(f->pts), hinted ? &hints : nullptr);
            au = ownEnc->encode(ownPicture(f), ownKeyAt(f->pts), hinted ? &hints : nullptr);
        } catch (const std::exception& e) {
            fail(QStringLiteral("s264: %1").arg(e.what()), true);
            return false;
        }
        return au.empty() || writeOwn(au);
    }

    // Own encoder after the last picture: the pictures still in its lookahead
    bool flushOwn()
    {
        while (!stop) {
            std::vector<uint8_t> au;
            try {
                au = ownEnc->flush();
            } catch (const std::exception& e) {
                fail(QStringLiteral("s264: %1").arg(e.what()), true);
                return false;
            }
            if (au.empty()) return true;
            if (!writeOwn(au)) return false;
        }
        return false;
    }

    // x264/x265 of the extension: start its program (an encoder problem when it does not start: the export falls back
    // to the free encoder)
    bool startExternal()
    {
        ExternalEncoder::Params p;
        p.program = s.externalProgram;
        p.codec = s.videoCodec;
        p.width = width;
        p.height = height;
        p.rate = rate;
        p.aspect = aspect;
        p.pixFmt = pixFmt;
        p.matrix = matrixOf(colorspace, height);
        p.transfer = transfer();
        p.primaries = primariesOf(colorspace, height);
        p.x265Hdr = x265HdrParams(); // (x265 writes the HDR10 SEI from these, not from the stream tags)
        p.range = target.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        p.options = s.videoOptions;
        p.threads = s.threads;
        p.output = externalFile = ExternalEncoder::intermediatePath(s.path);
        external = std::make_unique<ExternalEncoder>(p);
        QString why;
        if (!external->start(&why)) {
            fail(why, true);
            return false;
        }
        return true;
    }

    // x264/x265 of the extension, all pictures written: wait for the program, then its stream and the held sound into
    // the file (in time order), then the trailer is the caller's
    bool finishExternal()
    {
        QString why;
        if (!external->finish(stop, &why)) {
            if (!stop) fail(why, true);
            return false;
        }
        AVFormatContext* in = nullptr;
        const QByteArray file = externalFile.toUtf8();
        int r = avformat_open_input(&in, file.constData(), nullptr, nullptr);
        if (r >= 0) r = avformat_find_stream_info(in, nullptr);
        const int index = r >= 0 ? av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) : -1;
        if (index < 0) {
            avformat_close_input(&in);
            fail(QStringLiteral("cannot read the video of the x264/x265 extension: %1").arg(avError(r < 0 ? r : index)), true);
            return false;
        }
        const AVStream* src = in->streams[index];
        avcodec_parameters_copy(vst->codecpar, src->codecpar);
        vst->codecpar->codec_tag = 0;
        vst->codecpar->sample_aspect_ratio = aspect;
        if (!writeHeader()) {
            avformat_close_input(&in);
            return false;
        }
        size_t sound = 0;
        const auto soundUntil = [&](const AVPacket* video) { // held sound up to this video packet's time
            while (sound < heldSound.size()) {
                AVPacket* a = heldSound[sound];
                const SoundOut& out = sounds[size_t(a->stream_index)];
                if (video && av_compare_ts(a->dts, out.enc->time_base, video->dts, vst->time_base) > 0) break;
                ++sound;
                av_packet_rescale_ts(a, out.enc->time_base, out.st->time_base); // the muxer may have changed the stream's
                a->stream_index = out.st->index;
                if (av_interleaved_write_frame(oc, a) < 0) return false;
            }
            return true;
        };
        bool ok = true;
        // NUT stores no decode time for the first packets of a stream with B-frames (the decoder delay): they get
        // one frame each before the first packet that has one (decode order = one picture per packet)
        const int64_t frame = std::max<int64_t>(1, av_rescale_q(1, av_inv_q(rate), vst->time_base));
        std::vector<AVPacket*> undated;
        // The program's muxer moves the stream so no decode time is negative (x264 with B-frames: the first picture at
        // +2 frames): the first packet (the first picture, a key frame) goes back to 0, in sync with the sound
        int64_t shift = AV_NOPTS_VALUE;
        const auto put = [&](AVPacket* p) {
            if (!soundUntil(p) || av_interleaved_write_frame(oc, p) < 0) return false;
            return true;
        };
        const auto flushUndated = [&](int64_t nextDts) {
            bool good = true;
            for (size_t i = 0; i < undated.size(); ++i) {
                AVPacket* p = undated[i];
                p->dts = nextDts == AV_NOPTS_VALUE ? p->pts : nextDts - int64_t(undated.size() - i) * frame;
                if (good) good = put(p);
            }
            freePackets(undated);
            return good;
        };
        while (ok && !stop && av_read_frame(in, packet) >= 0) {
            if (packet->stream_index != index) {
                av_packet_unref(packet);
                continue;
            }
            av_packet_rescale_ts(packet, src->time_base, vst->time_base);
            packet->stream_index = vst->index;
            packet->pos = -1;
            if (shift == AV_NOPTS_VALUE) shift = packet->pts == AV_NOPTS_VALUE ? 0 : packet->pts;
            if (packet->pts != AV_NOPTS_VALUE) packet->pts -= shift;
            if (packet->dts != AV_NOPTS_VALUE) packet->dts -= shift;
            if (packet->dts == AV_NOPTS_VALUE) {
                undated.push_back(av_packet_clone(packet));
                av_packet_unref(packet);
                continue;
            }
            if (!undated.empty()) ok = flushUndated(packet->dts);
            if (ok) ok = put(packet);
            av_packet_unref(packet);
        }
        if (ok && !undated.empty()) ok = flushUndated(AV_NOPTS_VALUE);
        freePackets(undated);
        if (ok) ok = soundUntil(nullptr);
        avformat_close_input(&in);
        if (!ok && !stop) fail(QStringLiteral("writing failed"));
        return ok && !stop;
    }

    // Subtitle text streams: the codec the container takes for plain text (none: left out, the export goes on)
    bool openTextStreams()
    {
        if (s.subtitles.isEmpty()) return true;
        const char* name = oc->oformat->name;
        AVCodecID id = AV_CODEC_ID_NONE;
        if (std::strcmp(name, "mp4") == 0 || std::strcmp(name, "mov") == 0 || std::strcmp(name, "ipod") == 0)
            id = AV_CODEC_ID_MOV_TEXT;
        else if (std::strcmp(name, "webm") == 0) id = AV_CODEC_ID_WEBVTT;
        else if (std::strcmp(name, "matroska") == 0) id = AV_CODEC_ID_SUBRIP;
        const AVCodec* codec = id != AV_CODEC_ID_NONE ? avcodec_find_encoder(id) : nullptr;
        if (!codec) {
            qInfo("Export: %s takes no subtitle stream, left out", name);
            return true;
        }
        // The text encoders read styles from an ASS header; one plain default style (ASS v4+ format)
        static const char kAssHeader[] =
            "[Script Info]\r\nScriptType: v4.00+\r\nPlayResX: 384\r\nPlayResY: 288\r\n\r\n"
            "[V4+ Styles]\r\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
            "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\r\n"
            "Style: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,0\r\n\r\n"
            "[Events]\r\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";
        for (const Subtitles::TextTrack& t : s.subtitles) {
            AVCodecContext* enc = avcodec_alloc_context3(codec);
            AVStream* st = enc ? avformat_new_stream(oc, nullptr) : nullptr;
            if (!st) {
                avcodec_free_context(&enc);
                fail(QStringLiteral("out of memory"));
                return false;
            }
            enc->time_base = AVRational{1, 1000};
            enc->subtitle_header = static_cast<uint8_t*>(av_mallocz(sizeof(kAssHeader)));
            std::memcpy(enc->subtitle_header, kAssHeader, sizeof(kAssHeader));
            enc->subtitle_header_size = int(sizeof(kAssHeader) - 1);
            textStreams.emplace_back(st, enc);
            if (const int r = avcodec_open2(enc, codec, nullptr); r < 0) {
                fail(QStringLiteral("subtitle encoder %1 cannot be opened: %2").arg(codec->name, avError(r)));
                return false;
            }
            avcodec_parameters_from_context(st->codecpar, enc);
            st->time_base = enc->time_base;
            if (!t.name.isEmpty()) { // MP4/MOV keep the name as the handler name
                av_dict_set(&st->metadata, "title", t.name.toUtf8().constData(), 0);
                av_dict_set(&st->metadata, "handler_name", t.name.toUtf8().constData(), 0);
            }
            st->disposition = t.main ? AV_DISPOSITION_DEFAULT : 0;
        }
        // Subtitles are sparse: after the last one the muxer would hold the other streams back up to 10 s
        oc->max_interleave_delta = 1000000;
        return true;
    }

    // All subtitle packets right after the header: the muxer interleaves them by time with the pictures and sound.
    // The packets are written here, not by the text encoders: those read the text as an ASS event, so a user's "\N",
    // "\h" or "{\i1}" became a line break or a tag instead of showing as typed (there is no ASS escape for them).
    // The encoders stay for the stream parameters (mov_text's sample description).
    bool writeTextStreams()
    {
        for (size_t i = 0; i < textStreams.size(); ++i) {
            auto [st, enc] = textStreams[i];
            const AVCodecID id = enc->codec_id;
            for (const Subtitles::TextCue& c : s.subtitles[int(i)].cues) {
                QString text = c.text;
                // SubRip line breaks as CRLF (what FFmpeg's SRT encoder wrote), WebVTT and 3GPP text keep '\n'
                if (id == AV_CODEC_ID_SUBRIP) text.replace('\n', QLatin1String("\r\n"));
                // WebVTT: '<' and '&' start tags/entities, "-->" a timing line (as Subtitles::toVtt): FFmpeg's decoder
                // and browsers dropped the text from a typed '<' on
                if (id == AV_CODEC_ID_WEBVTT)
                    text.replace('&', QLatin1String("&amp;")).replace('<', QLatin1String("&lt;")).replace("-->", QLatin1String("--&gt;"));
                QByteArray payload = text.toUtf8();
                if (payload.isEmpty()) continue;
                if (id == AV_CODEC_ID_MOV_TEXT) { // 3GPP timed text sample: 16-bit big-endian byte length, then UTF-8
                    // Cut on a character: half a UTF-8 sequence made decoders drop the whole cue
                    int cut = std::min(int(payload.size()), 0xffff);
                    if (cut < payload.size())
                        while (cut > 0 && (uchar(payload[cut]) & 0xc0) == 0x80) --cut;
                    payload.truncate(cut);
                    const int len = int(payload.size());
                    payload.prepend(char(len & 0xff)).prepend(char(len >> 8));
                }
                const int n = int(payload.size());
                AVPacket* p = av_packet_alloc();
                if (!p || av_new_packet(p, n) < 0) {
                    av_packet_free(&p);
                    fail(QStringLiteral("out of memory"));
                    return false;
                }
                std::memcpy(p->data, payload.constData(), size_t(n));
                p->pts = p->dts = c.fromMs;
                p->duration = c.toMs - c.fromMs;
                p->stream_index = st->index;
                av_packet_rescale_ts(p, AVRational{1, 1000}, st->time_base);
                const int r = av_interleaved_write_frame(oc, p);
                av_packet_free(&p);
                if (r < 0) {
                    fail(QStringLiteral("cannot write a subtitle: %1").arg(avError(r)));
                    return false;
                }
            }
        }
        return true;
    }

    // Channel layout of the audio encoder: the mix's order (encoderLayout); the exporter has already downmixed what
    // the encoder cannot write with that mapping
    static void setEncoderLayout(AVCodecContext* enc, const AVCodec* codec, int channels)
    {
        av_channel_layout_uninit(&enc->ch_layout);
        encoderLayout(codec, channels, &enc->ch_layout);
    }

    // Chapters into the container before its header (libavformat has no public call to add one: the array is filled
    // here, avformat_free_context frees it). MP4/MOV/M4A: Nero 'chpl' and a QuickTime chapter track; MKV/WebM:
    // Matroska chapters. Other containers: none (Settings::chapters says which take them)
    bool addChapters()
    {
        if (s.chapters.isEmpty() || oc->nb_chapters > 0) return true;
        const char* name = oc->oformat->name;
        const bool takes = std::strcmp(name, "mp4") == 0 || std::strcmp(name, "mov") == 0 || std::strcmp(name, "ipod") == 0
                           || std::strcmp(name, "matroska") == 0 || std::strcmp(name, "webm") == 0;
        if (!takes) {
            qInfo("Export: %s takes no chapters, left out", name);
            return true;
        }
        auto** list = static_cast<AVChapter**>(av_calloc(size_t(s.chapters.size()), sizeof(AVChapter*)));
        if (!list) {
            fail(QStringLiteral("out of memory"));
            return false;
        }
        oc->chapters = list;
        for (int i = 0; i < s.chapters.size(); ++i) {
            const Chapters::Chapter& c = s.chapters[i];
            auto* ch = static_cast<AVChapter*>(av_mallocz(sizeof(AVChapter)));
            if (!ch) {
                fail(QStringLiteral("out of memory"));
                return false;
            }
            ch->id = i + 1;
            ch->time_base = AVRational{1, 1000};
            ch->start = c.startMs;
            ch->end = std::max(c.endMs, c.startMs + 1);
            av_dict_set(&ch->metadata, "title", c.title.toUtf8().constData(), 0);
            oc->chapters[oc->nb_chapters++] = ch;
        }
        return true;
    }

    // The transfer tag: the colour standard's, or the HDR one the settings name (PQ/HLG passed through)
    AVColorTransferCharacteristic transfer() const
    {
        return s.colorTransfer > 0 ? AVColorTransferCharacteristic(s.colorTransfer) : transferOf(colorspace);
    }

    // The same for x265 of the extension: its "master-display" / "max-cll" parameters (empty = none)
    QString x265HdrParams() const
    {
        QStringList parts;
        for (const auto& [type, data] : hdrFrameData()) {
            if (type == AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) {
                AVMasteringDisplayMetadata m;
                std::memcpy(&m, data.constData(), sizeof(m));
                if (!m.has_primaries || !m.has_luminance) continue;
                // Chromaticity in 0.00002, luminance in 0.0001 cd/m² (x265's units); G, B, R as HEVC orders them
                const auto c = [](AVRational v) { return QString::number(std::llround(av_q2d(v) * 50000)); };
                const auto l = [](AVRational v) { return QString::number(std::llround(av_q2d(v) * 10000)); };
                parts << QString("master-display=G(%1,%2)B(%3,%4)R(%5,%6)WP(%7,%8)L(%9,%10)")
                             .arg(c(m.display_primaries[1][0]), c(m.display_primaries[1][1]), c(m.display_primaries[2][0]),
                                  c(m.display_primaries[2][1]), c(m.display_primaries[0][0]), c(m.display_primaries[0][1]),
                                  c(m.white_point[0]), c(m.white_point[1]), l(m.max_luminance))
                             .arg(l(m.min_luminance));
            } else {
                AVContentLightMetadata m;
                std::memcpy(&m, data.constData(), sizeof(m));
                parts << QString("max-cll=%1,%2").arg(m.MaxCLL).arg(m.MaxFALL);
            }
        }
        return parts.join(':');
    }

    // HDR metadata of the settings as frame side data types (mastering display, content light)
    std::vector<std::pair<AVFrameSideDataType, QByteArray>> hdrFrameData() const
    {
        std::vector<std::pair<AVFrameSideDataType, QByteArray>> out;
        if (s.colorTransfer <= 0) return out;
        if (s.masteringDisplay.size() == int(sizeof(AVMasteringDisplayMetadata)))
            out.push_back({AV_FRAME_DATA_MASTERING_DISPLAY_METADATA, s.masteringDisplay});
        if (s.contentLight.size() == int(sizeof(AVContentLightMetadata)))
            out.push_back({AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, s.contentLight});
        return out;
    }

    // The same as the video stream's coded side data (MP4/MOV mdcv/clli boxes, Matroska colour metadata)
    void addHdrStreamData()
    {
        if (!vst) return;
        AVCodecParameters* par = vst->codecpar;
        for (const auto& [type, data] : hdrFrameData()) {
            const AVPacketSideDataType ptype = type == AV_FRAME_DATA_MASTERING_DISPLAY_METADATA
                                                   ? AV_PKT_DATA_MASTERING_DISPLAY_METADATA
                                                   : AV_PKT_DATA_CONTENT_LIGHT_LEVEL;
            if (av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, ptype)) continue;
            void* copy = av_memdup(data.constData(), size_t(data.size()));
            if (copy && !av_packet_side_data_add(&par->coded_side_data, &par->nb_coded_side_data, ptype, copy,
                                                 size_t(data.size()), 0))
                av_free(copy);
        }
        if (s.colorTransfer > 0) par->color_trc = AVColorTransferCharacteristic(s.colorTransfer);
        if (s.outputColor != OutputColorSpace::Auto || s.colorTransfer > 0) {
            if (par->color_primaries == AVCOL_PRI_UNSPECIFIED) par->color_primaries = primariesOf(colorspace, height);
            if (par->color_space == AVCOL_SPC_UNSPECIFIED) par->color_space = matrixOf(colorspace, height);
            if (par->color_trc == AVCOL_TRC_UNSPECIFIED) par->color_trc = transfer();
        }
    }

    bool writeHeader()
    {
        addHdrStreamData();
        const QByteArray path = s.path.toUtf8();
        int r = 0;
        if (!(oc->oformat->flags & AVFMT_NOFILE) && (r = avio_open(&oc->pb, path.constData(), AVIO_FLAG_WRITE)) < 0) {
            fail(QStringLiteral("cannot write %1: %2").arg(s.path, avError(r)));
            return false;
        }
        AVDictionary* options = nullptr;
        if (s.fastStart) av_dict_set(&options, "movflags", "+faststart", 0);
        // MP4: B-frames and smart render's decode delay as negative composition offsets (ctts version 1) instead of an
        // edit list. Media Foundation (Windows Media Player) ignores edit lists: the picture came 2-4 frames after the
        // sound there (smart render at 30 fps: 112 ms late); FFmpeg-based players were in sync either way.
        if (std::strcmp(oc->oformat->name, "mp4") == 0)
            av_dict_set(&options, "movflags", "+negative_cts_offsets", AV_DICT_APPEND);
        // HEVC in MP4/MOV as 'hvc1' instead of FFmpeg's default 'hev1': Apple players (QuickTime, Safari, iPhone) play
        // no 'hev1'. Smart render: in-band parameter sets per piece (FFmpeg 7 keeps them) and a sample entry per
        // distinct set (FFmpeg 8+ drops them from 'hvc1' samples, newSampleEntry).
        const bool mov = std::strcmp(oc->oformat->name, "mp4") == 0 || std::strcmp(oc->oformat->name, "mov") == 0;
        if (mov && vst && vst->codecpar->codec_id == AV_CODEC_ID_HEVC) {
            vst->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
            sampleEntries = smart;
        }
        if (!addChapters()) {
            av_dict_free(&options);
            return false;
        }
        r = avformat_write_header(oc, &options);
        av_dict_free(&options);
        if (r < 0) {
            smartBroke = smart;
            fail(QStringLiteral("cannot write the header of %1: %2").arg(s.path, avError(r)));
            return false;
        }
        headerWritten = true;
        return writeTextStreams();
    }

    // The video encoder as the settings want it. Smart render: no B-frames (decode order = picture order, see
    // kDelay), parameter sets kept aside (pieceHeader) and put in-band before each piece's first picture.
    AVCodecContext* newVideoEncoder()
    {
        const AVCodec* vcodec = avcodec_find_encoder_by_name(s.videoCodec.toUtf8().constData());
        AVCodecContext* c = vcodec ? avcodec_alloc_context3(vcodec) : nullptr;
        if (!c) {
            fail(QStringLiteral("video encoder %1 not available").arg(s.videoCodec), true);
            return nullptr;
        }
        AVCodecContext* venc = c;
        int r = 0;
        venc->thread_count = std::max(0, s.threads);
        venc->width = width;
        venc->height = height;
        venc->time_base = av_inv_q(rate);
        venc->framerate = rate;
        venc->pix_fmt = pixFmt;
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(hwFrames ? inputFmt : pixFmt);
        if (!desc || !(desc->flags & AV_PIX_FMT_FLAG_RGB)) {
            venc->colorspace = matrixOf(colorspace, height);
            venc->color_trc = transfer();
            // HDR (passed through): the mastering display and content light of the source, for the encoder's SEI
            // (libx265 reads them here); the container gets them in writeHeader
            for (const auto& [type, data] : hdrFrameData())
                if (AVFrameSideData* sd = av_frame_side_data_new(&venc->decoded_side_data, &venc->nb_decoded_side_data,
                                                                 type, size_t(data.size()), 0))
                    std::memcpy(sd->data, data.constData(), size_t(data.size()));
            venc->color_primaries = primariesOf(colorspace, height);
            // Limited range (JPEG formats: full)
            venc->color_range = target.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        }
        if (hwFrames) venc->hw_frames_ctx = av_buffer_ref(hwFrames);
        venc->sample_aspect_ratio = aspect;
        venc->field_order = AV_FIELD_PROGRESSIVE;
        if (smart || (oc->oformat->flags & AVFMT_GLOBALHEADER)) venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        for (const auto& [key, value] : s.videoOptions)
            applyOption(venc, key, value, AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM);
        if (smart) venc->max_b_frames = 0;
        if (smart && piecesOpened++ > 0 && std::strcmp(vcodec->name, "libx265") == 0) {
            uint8_t* params = nullptr;
            av_opt_get(venc->priv_data, "x265-params", 0, &params);
            const QByteArray given(params ? reinterpret_cast<const char*>(params) : "");
            av_free(params);
            av_opt_set(venc->priv_data, "x265-params", (given.isEmpty() ? given : given + ':') + "log-level=warning", 0);
        }
        if (!venc->rc_initial_buffer_occupancy) venc->rc_initial_buffer_occupancy = venc->rc_buffer_size * 3 / 4;
        if ((r = avcodec_open2(venc, vcodec, nullptr)) < 0) {
            fail(QStringLiteral("video encoder %1 cannot be opened: %2").arg(s.videoCodec, avError(r)), true);
            avcodec_free_context(&c);
            return nullptr;
        }
        if (smart) {
            pieceHeader.assign(venc->extradata, venc->extradata + venc->extradata_size);
            if (pieceHeader.size() < 4 || (pieceHeader[0] != 0 || pieceHeader[1] != 0)) { // not Annex B
                smartBroke = true;
                fail(QStringLiteral("encoder %1 delivers no Annex B parameter sets").arg(s.videoCodec));
                avcodec_free_context(&c);
                return nullptr;
            }
            pieceStart = true;
        }
        return c;
    }

    // Packets the encoder has ready -> muxer; false = failed
    int soundIndex(const AVCodecContext* c) const
    {
        for (size_t k = 0; k < sounds.size(); ++k)
            if (sounds[k].enc == c) return int(k);
        return 0;
    }

    bool drain(AVCodecContext* c, AVStream* st, bool video)
    {
        for (;;) {
            const int r = avcodec_receive_packet(c, packet);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
            if (r < 0) {
                fail(QStringLiteral("encoding failed: %1").arg(avError(r)), video);
                return false;
            }
            if (video && smart) {
                if (!writeVideo(packet, std::exchange(pieceStart, false))) return false;
                continue;
            }
            if (!headerWritten && external) { // the video's parameters come at the end (times stay the encoder's)
                AVPacket* held = av_packet_clone(packet);
                av_packet_unref(packet);
                if (!held) {
                    fail(QStringLiteral("out of memory"));
                    return false;
                }
                held->stream_index = soundIndex(c);
                heldSound.push_back(held);
                continue;
            }
            av_packet_rescale_ts(packet, c->time_base, st->time_base);
            packet->stream_index = st->index;
            const int w = av_interleaved_write_frame(oc, packet); // takes the packet's data
            if (w < 0) {
                fail(QStringLiteral("writing failed: %1").arg(avError(w)));
                return false;
            }
        }
    }

    // Smart render: one picture into the single stream. pts in output frames; decode time = packet number - kDelay.
    // withHeader: the piece encoder's parameter sets in front (its first, key frame packet)
    bool writeVideo(AVPacket* p, bool withHeader)
    {
        if (withHeader) {
            const int extra = int(pieceHeader.size()), size = p->size;
            if (av_grow_packet(p, extra) < 0) {
                fail(QStringLiteral("out of memory"));
                return false;
            }
            std::memmove(p->data + extra, p->data, size_t(size));
            std::memcpy(p->data, pieceHeader.data(), size_t(extra));
            if (!newSampleEntry(p, pieceHeader.data(), extra)) return false;
        }
        p->dts = videoPackets - kDelay;
        if (p->pts == AV_NOPTS_VALUE || p->dts > p->pts) {
            smartBroke = true;
            fail(QStringLiteral("picture %1 shown before it is decoded").arg(videoPackets));
            return false;
        }
        p->duration = 1;
        ++videoPackets;
        av_packet_rescale_ts(p, av_inv_q(rate), vst->time_base);
        p->stream_index = vst->index;
        const int w = av_interleaved_write_frame(oc, p);
        if (w < 0) {
            smartBroke = true;
            fail(QStringLiteral("writing failed: %1").arg(avError(w)));
            return false;
        }
        return true;
    }

    // Smart render, HEVC in MP4/MOV ('hvc1'): the parameter sets of the piece that starts with packet p as a sample
    // entry of its own. FFmpeg 8+ keeps 'hvc1' to the spec there and drops parameter sets from the samples, the
    // decoder then took every piece with the stream's first ones: copied GOPs came out in decode order (the encoded
    // piece's sps_max_num_reorder_pics 0) and with wrong pictures. The muxer starts a new sample description for each
    // distinct set (an equal one is reused), the demuxer hands it to the decoder on the switch. FFmpeg 7 ignores the
    // side data and keeps the in-band parameter sets (as before).
    bool newSampleEntry(AVPacket* p, const uint8_t* params, int size)
    {
        if (!sampleEntries || size <= 0) return true;
        uint8_t* side = av_packet_new_side_data(p, AV_PKT_DATA_NEW_EXTRADATA, size_t(size));
        if (!side) {
            smartBroke = true;
            fail(QStringLiteral("out of memory"));
            return false;
        }
        std::memcpy(side, params, size_t(size));
        return true;
    }

    // Smart render: the encoded piece is complete (all its packets written)
    bool finishPiece()
    {
        if (!venc) return true;
        bool ok = avcodec_send_frame(venc, nullptr) < 0 || drain(venc, vst, true);
        avcodec_free_context(&venc);
        return ok;
    }

    // Smart render: the stream takes the parameters of its first item (copied GOP or encoded piece)
    bool startStream(const Item& item)
    {
        if (item.params) {
            avcodec_parameters_copy(vst->codecpar, item.params.get());
        } else {
            if (!(venc = newVideoEncoder())) return false;
            avcodec_parameters_from_context(vst->codecpar, venc);
        }
        vst->codecpar->codec_tag = 0;
        vst->codecpar->video_delay = kDelay;
        return writeHeader();
    }

    // One encoder frame of sound from the start of the fifo (fewer samples only at the very end)
    bool encodeSound(SoundOut& a, int samples)
    {
        AVFrame* f = av_frame_alloc();
        if (!f) {
            fail(QStringLiteral("out of memory"));
            return false;
        }
        f->format = a.enc->sample_fmt;
        f->nb_samples = samples;
        f->sample_rate = a.enc->sample_rate;
        av_channel_layout_copy(&f->ch_layout, &a.enc->ch_layout);
        if (g_failSoundBuffer || av_frame_get_buffer(f, 0) < 0) {
            av_frame_free(&f);
            fail(QStringLiteral("out of memory"));
            return false;
        }
        const int channels = s.audioChannels;
        const int available = int(a.fifo.size() / (size_t(channels) * sampleBytes));
        const int take = std::min(samples, available);
        if (av_sample_fmt_is_planar(a.enc->sample_fmt)) {
            for (int ch = 0; ch < channels; ++ch) {
                uint8_t* out = f->extended_data[ch];
                const uint8_t* in = a.fifo.data() + size_t(ch) * sampleBytes;
                for (int i = 0; i < take; ++i, out += sampleBytes, in += size_t(channels) * sampleBytes)
                    std::memcpy(out, in, sampleBytes);
                std::memset(out, 0, size_t(samples - take) * sampleBytes);
            }
        } else {
            std::memcpy(f->data[0], a.fifo.data(), size_t(take) * channels * sampleBytes);
            std::memset(f->data[0] + size_t(take) * channels * sampleBytes, 0, size_t(samples - take) * channels * sampleBytes);
        }
        a.fifo.erase(a.fifo.begin(), a.fifo.begin() + ptrdiff_t(size_t(take) * channels * sampleBytes));
        f->pts = a.pts;
        a.pts += samples;
        const int r = avcodec_send_frame(a.enc, f);
        av_frame_free(&f);
        if (r < 0) {
            fail(QStringLiteral("audio encoding failed: %1").arg(avError(r)));
            return false;
        }
        return drain(a.enc, a.st, false);
    }

    bool flushSound(SoundOut& a)
    {
        const size_t frameBytes = size_t(a.frameSize) * s.audioChannels * sampleBytes;
        while (a.fifo.size() >= frameBytes)
            if (!encodeSound(a, a.frameSize)) return false;
        if (!a.fifo.empty()) {
            const int rest = int(a.fifo.size() / (size_t(s.audioChannels) * sampleBytes));
            // Codecs with a fixed frame size get the last frame filled with silence
            const bool small = a.enc->codec->capabilities & (AV_CODEC_CAP_SMALL_LAST_FRAME | AV_CODEC_CAP_VARIABLE_FRAME_SIZE);
            if (!encodeSound(a, small || a.enc->frame_size <= 0 ? rest : a.frameSize)) return false;
        }
        if (avcodec_send_frame(a.enc, nullptr) < 0) return true;
        return drain(a.enc, a.st, false);
    }

    void encode()
    {
        encodeAll();
        // Every way out but the end and a cancel says why (fail): one that does not would leave the export waiting
        // for this thread forever (the fetch thread blocked on the full queue, state() Running)
        if (state == State::Running && !stop) fail(QStringLiteral("encoding stopped"));
        // The program and its file belong to this thread's run
        external.reset();
        if (!externalFile.isEmpty()) QFile::remove(externalFile);
        ownEnc.reset();
        freePackets(heldSound);
    }

    void encodeAll()
    {
        if (!open()) {
            discardQueue();
            return;
        }
        for (;;) {
            Item item;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cond.wait(lock, [this] { return stop || !queue.empty(); });
                if (stop) break;
                item = std::move(queue.front());
                queue.pop_front();
                cond.notify_all();
            }
            if (smart && !headerWritten && !item.end && !startStream(item)) {
                freeItem(item);
                break;
            }
            if (own && !headerWritten && !item.end && !startOwn()) {
                freeItem(item);
                break;
            }
            if (item.end) {
                if (smart && !finishPiece()) break;
                if (!headerWritten && !external) {
                    fail(QStringLiteral("nothing to write"));
                    break;
                }
                bool flushed = true;
                for (SoundOut& a : sounds) flushed = flushed && flushSound(a);
                if (!flushed) break;
                if (external && !finishExternal()) break;
                if (ownEnc && !flushOwn()) break;
                if (venc && avcodec_send_frame(venc, nullptr) >= 0 && !drain(venc, vst, true)) break;
                const int r = av_write_trailer(oc);
                if (r < 0) {
                    fail(QStringLiteral("cannot finish %1: %2").arg(s.path, avError(r)));
                    break;
                }
                if (avio_closep(&oc->pb) < 0) {
                    fail(QStringLiteral("cannot finish %1").arg(s.path));
                    break;
                }
                state = State::Done;
                return;
            }
            if (!sounds.empty()) {
                bool ok = true;
                for (size_t k = 0; k < sounds.size() && k < item.pcm.size() && ok; ++k) {
                    SoundOut& a = sounds[k];
                    a.fifo.insert(a.fifo.end(), item.pcm[k].begin(), item.pcm[k].end());
                    const size_t frameBytes = size_t(a.frameSize) * s.audioChannels * sampleBytes;
                    while (ok && a.fifo.size() >= frameBytes) ok = encodeSound(a, a.frameSize);
                }
                if (!ok) {
                    freeItem(item);
                    break;
                }
            }
            if (!item.packets.empty()) { // copied GOP
                pieceFed = false;
                bool ok = finishPiece();
                if (ok && item.params)
                    ok = newSampleEntry(item.packets.front(), item.params->extradata, item.params->extradata_size);
                for (AVPacket* q : item.packets)
                    if (ok) ok = writeVideo(q, false);
                freeItem(item);
                if (!ok) break;
                written += item.frames;
                continue;
            }
            if (smart && item.restart && pieceFed) {
                pieceFed = false;
                if (!finishPiece()) {
                    freeItem(item);
                    break;
                }
            }
            if (smart && !venc) {
                if (!(venc = newVideoEncoder())) {
                    freeItem(item);
                    break;
                }
            }
            if (own) {
                const bool ok = !item.picture || encodeOwn(item.picture);
                freeItem(item);
                if (!ok) break;
                ++written;
                continue;
            }
            if (external) {
                QString why;
                const bool ok = !item.picture || external->write(item.picture, stop, &why);
                freeItem(item);
                if (!ok) {
                    if (!stop) fail(why, true);
                    break;
                }
                ++written;
                continue;
            }
            if (!venc) { // audio only
                freeItem(item);
                ++written;
                continue;
            }
            pieceFed = true;
            if (hwFrames && item.picture && !upload(item.picture)) {
                freeItem(item);
                fail(QStringLiteral("cannot upload the picture to the card"), true);
                break;
            }
            // HDR metadata on each picture too: hardware encoders (NVENC, VAAPI) read it there, not from the context
            for (const auto& [type, data] : hdrFrameData())
                if (!av_frame_get_side_data(item.picture, type))
                    if (AVFrameSideData* sd = av_frame_new_side_data(item.picture, type, size_t(data.size())))
                        std::memcpy(sd->data, data.constData(), size_t(data.size()));
            const int r = avcodec_send_frame(venc, item.picture);
            av_frame_free(&item.picture);
            if (r < 0) {
                fail(QStringLiteral("video encoding failed: %1").arg(avError(r)), true);
                break;
            }
            if (!drain(venc, vst, true)) break;
            ++written;
        }
        discardQueue();
    }

    // VAAPI: the converted NV12 picture onto the card (replaces *picture)
    bool upload(AVFrame*& picture)
    {
        AVFrame* hw = av_frame_alloc();
        if (!hw || av_hwframe_get_buffer(hwFrames, hw, 0) < 0 || av_hwframe_transfer_data(hw, picture, 0) < 0) {
            av_frame_free(&hw);
            return false;
        }
        av_frame_copy_props(hw, picture);
        av_frame_free(&picture);
        picture = hw;
        return true;
    }

    // VAAPI device and frame pool for the encoder; false = not available (fail() called, encoder problem)
    bool openHardware()
    {
        const QByteArray device = s.hwDevice.toUtf8();
        if (av_hwdevice_ctx_create(&hwDevice, AV_HWDEVICE_TYPE_VAAPI, device.isEmpty() ? nullptr : device.constData(), nullptr, 0) < 0) {
            fail(QStringLiteral("VAAPI device %1 cannot be opened").arg(s.hwDevice), true);
            return false;
        }
        hwFrames = av_hwframe_ctx_alloc(hwDevice);
        if (!hwFrames) {
            fail(QStringLiteral("out of memory"), true);
            return false;
        }
        auto* fc = reinterpret_cast<AVHWFramesContext*>(hwFrames->data);
        fc->format = AV_PIX_FMT_VAAPI;
        fc->sw_format = inputFmt; // NV12, or P010 for 10 bit
        fc->width = width;
        fc->height = height;
        fc->initial_pool_size = 20;
        if (av_hwframe_ctx_init(hwFrames) < 0) {
            av_buffer_unref(&hwFrames);
            fail(QStringLiteral("VAAPI frames cannot be set up"), true);
            return false;
        }
        return true;
    }

    void discardQueue()
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (Item& i : queue) freeItem(i);
        queue.clear();
        cond.notify_all();
    }

    void closeEncoders()
    {
        avcodec_free_context(&venc); // frees pictures still held by the encoder
        for (SoundOut& a : sounds) avcodec_free_context(&a.enc);
        sounds.clear();
        for (auto& [st, enc] : textStreams) avcodec_free_context(&enc);
        textStreams.clear();
        av_buffer_unref(&hwFrames);
        av_buffer_unref(&hwDevice);
        av_buffer_pool_uninit(&framePool); // freed once the last picture is back
        if (oc) {
            if (oc->pb) avio_closep(&oc->pb);
            avformat_free_context(oc);
            oc = nullptr;
        }
        av_packet_free(&packet);
    }
};

ExportWriter::ExportWriter(const Settings& s, Own own) : d(std::make_unique<Impl>())
{
    d->s = s;
    d->width = own.size.width();
    d->height = own.size.height();
    d->colorspace = own.colorspace;
    // JPEG (JFIF) has no place for the matrix and every reader takes BT.601: written as 709 the colours shifted
    if (s.videoCodec == QLatin1String("mjpeg")) d->colorspace = 601;
    d->rate = AVRational{own.rate.num, std::max(1, own.rate.den)};
    d->fps = std::max(1.0, own.rate.fps());
    d->aspect = AVRational{1, 1};
    if (s.videoCodec.isEmpty()) own.renderer.reset();
    if (s.audioCodec.isEmpty()) own.mixer.reset();
    d->o = std::move(own);
    if (!s.videoCodec.isEmpty()) {
        d->pixFmt = av_get_pix_fmt(s.pixFmt.toUtf8().constData());
        d->inputFmt = d->pixFmt != AV_PIX_FMT_VAAPI ? d->pixFmt : s.tenBit ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
        d->target.colorspace = d->colorspace;
        d->direct = OutputColor::targetOf(d->inputFmt, d->target);
        d->target.colorspace = d->colorspace; // targetOf only sets the layout
        d->target.space = s.outputColor;
        d->frameBytes = av_image_get_buffer_size(d->inputFmt, d->width, d->height, 32);
        if (d->frameBytes > 0) d->framePool = av_buffer_pool_init(size_t(d->frameBytes), nullptr);
    }
    if (!s.audioCodec.isEmpty()) {
        d->sampleFmt = av_get_sample_fmt(s.sampleFormat.toUtf8().constData());
        d->sound = soundFormat(d->sampleFmt);
        d->sampleBytes = av_get_bytes_per_sample(d->sampleFmt);
    }
    if (!d->o.facts) d->o.facts = std::make_shared<Video::SourceFactsCache>();
    const int parallel = std::max(1, d->o.parallel);
    d->queueMax = size_t(std::clamp(parallel, 2, 8));
    if (AVMediaType type; !encoderKind(s.videoCodec, &d->codecId, &type)) d->codecId = AV_CODEC_ID_NONE;
    d->own = isOwnH264(s.videoCodec) && d->o.renderer;
    if (d->own) {
        for (const auto& [key, value] : s.videoOptions) {
            if (key == "qp") d->ownQp = std::clamp(value.toInt(), 10, 51);
            if (key == "crf") d->ownCrf = std::clamp(value.toInt(), 0, 51);
            if (key == "bitrate") d->ownBitrateK = std::max(0, value.toInt());
            if (key == "lookahead") d->ownLookahead = std::clamp(value.toInt(), 0, 250);
            if (key == "bframes") d->ownBframes = std::clamp(value.toInt(), 0, 8);
            if (key == "analysis_mb") d->ownAnalysisMb = std::clamp(value.toInt(), 0, 1024);
            if (key == "speed") d->ownSpeed = std::clamp(value.toInt(), 0, 1);
            if (key == "hints") d->ownHints = value.toInt() != 0;
        }
        // (development: SCHNEIDI_S264_HINTS=0 = option "hints=0", to compare a render with and without)
        if (qEnvironmentVariable("SCHNEIDI_S264_HINTS") == QLatin1String("0")) d->ownHints = false;
        if (const QString dump = qEnvironmentVariable("SCHNEIDI_S264_DUMP"); !dump.isEmpty()) {
            d->ownDumpYuv.setFileName(dump + QStringLiteral(".yuv"));
            d->ownDumpHints.setFileName(dump + QStringLiteral(".hints"));
            if (!d->ownDumpYuv.open(QIODevice::WriteOnly) || !d->ownDumpHints.open(QIODevice::WriteOnly)) {
                qWarning("Export: SCHNEIDI_S264_DUMP cannot write %s", qPrintable(dump));
                d->ownDumpYuv.close();
            }
        }
        d->ownKey.assign(size_t(std::max(0, s.length)), 0);
        for (int k : s.keyframes)
            if (k > 0 && k < s.length) d->ownKey[size_t(k)] = 1;
    }
    d->smart = !s.copy.isEmpty() && d->o.renderer && d->o.rate == d->o.timelineRate && s.externalProgram.isEmpty() && !d->own
               && s.outputColor == OutputColorSpace::Auto
               && (d->codecId == AV_CODEC_ID_H264 || d->codecId == AV_CODEC_ID_HEVC)
               && (streamFormat(d->pixFmt) == AV_PIX_FMT_YUV420P || streamFormat(d->pixFmt) == AV_PIX_FMT_YUV420P10LE);
    if (d->o.renderer) {
        d->pump = std::make_unique<Impl::Pump>();
        d->pump->d = d.get();
        // A couple of frames more than the workers: one waits for the encoder while the others render
        d->pump->window = parallel + 2;
    }
}

ExportWriter::~ExportWriter()
{
    cancel();
    d->closeEncoders();
}

void ExportWriter::start()
{
    if (d->started) return;
    d->started = true;
    if (d->o.renderer && (!d->framePool || d->frameBytes <= 0)) {
        d->fail(QStringLiteral("pixel format %1 cannot be written").arg(d->s.pixFmt));
        return;
    }
    if (d->pump) d->pump->startThreads(std::max(1, d->o.parallel));
    d->encoder = std::thread([this] { d->encode(); });
    d->fetcher = std::thread([this] { d->fetch(); });
}

void ExportWriter::cancel()
{
    if (d->state == State::Running) d->stop = true;
    d->wakeQueue();
    if (d->pump) d->pump->wake();
    // The fetch thread may wait for the frame being rendered: the workers still run and deliver it
    if (d->fetcher.joinable()) d->fetcher.join();
    if (d->pump) d->pump->stopThreads();
    d->stop = true;
    d->wakeQueue();
    if (d->encoder.joinable()) d->encoder.join();
    d->discardQueue();
}

ExportWriter::State ExportWriter::state() const
{
    return d->state;
}

bool ExportWriter::encoderFailed() const
{
    return d->encoderBroke;
}

int ExportWriter::ownSpeed() const { return d->own ? d->ownSpeed : -1; }

QString ExportWriter::error() const
{
    std::lock_guard<std::mutex> lock(d->errorMutex);
    return d->error;
}

QString ExportWriter::ownSizeProblem(QSize size, double fps)
{
    if (size.width() < kOwnMinSide || size.height() < kOwnMinSide)
        return QStringLiteral("s264 needs at least %1x%1 pixels, not %2x%3")
            .arg(kOwnMinSide)
            .arg(size.width())
            .arg(size.height());
    schneidi::h264::EncoderConfig c; // the export's defaults: no bit rate (that one is checked when it is known)
    c.width = size.width();
    c.height = size.height();
    c.fps = fps;
    return ownLevelProblem(c);
}

int ExportWriter::ownH264Qp(int crf)
{
    // Matched by file size on 1080p60 game footage (x264 medium, CRF 18/22/28 against fixed QPs): equal sizes at
    // about CRF + 9, our PSNR then higher (x264 spends bits on psy tuning); one step finer for the lack of psy
    // tuning. High/medium/small = QP 26/30/36. Since 22.11.2026 the export encodes at the level's CRF (option "crf");
    // this QP is what the prediction against a cap codes its probes at (and the "qp" option of a direct caller)
    return std::clamp(crf + 8, 10, 51);
}

int ExportWriter::framesWritten() const
{
    return d->written;
}

double ExportWriter::progress() const
{
    const double length = std::max(1, d->s.length);
    const double done = d->written / length;
    if (!d->own || d->ownBitrateK <= 0) return done;
    // First pass: render + analyse (~20 ms per 1080p picture), a small part next to encoding
    constexpr double kFirst = 0.15;
    return kFirst * (d->analysed / length) + (1 - kFirst) * done;
}

int ExportWriter::framesCopied() const
{
    return d->copied;
}

bool ExportWriter::smartFailed() const
{
    return d->smartBroke;
}

void ExportWriter::failSoundBufferForTests(bool on)
{
    g_failSoundBuffer = on;
}
