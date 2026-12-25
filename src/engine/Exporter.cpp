// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/OutputColor.h"
#include "engine/Exporter.h"

#include "core/ChannelLayout.h"
#include "core/Chapters.h"
#include "core/CodeTrust.h"
#include "core/EffectRegistry.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "core/ProjectFile.h"
#include "core/ProjectRefs.h"
#include "core/RenderJob.h"
#include "core/SourceBitrate.h"
#include "core/Subtitles.h"
#include "core/SystemMemory.h"
#include "core/TimelineOps.h"
#include "engine/Background.h"
#include "engine/Bundle.h"
#include "engine/ClipFormat.h"
#include "engine/ColorGrade.h"
#include "engine/ExportWriter.h"
#include "engine/HardwareEncoders.h"
#include "engine/MemoryRelease.h"
#include "engine/OpenMedia.h"
#include "engine/MediaProbe.h"
#include "engine/Parallel.h"
#include "engine/SmartRender.h"
#include "engine/Stabilizer.h"
#include "engine/audio/Mixer.h"
#include "engine/encoder/h264/DevEnv.h"
#include "engine/picture/CodeScene.h"
#include "engine/picture/Renderer.h"
#include "engine/picture/gpu/Gpu.h"
#include "engine/video/Reader.h"
#include "engine/video/SourceFacts.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QRegularExpression>
#include <QSet>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>

extern "C" {
#include <libavutil/pixdesc.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mastering_display_metadata.h>
}

namespace {

// The mastering display and content light metadata of a file's video stream: the container's (MP4 mdcv/clli,
// Matroska colour elements), else the first decoded picture's (HEVC/AV1 SEI/OBU metadata, how phones store them)
void readHdrMetadata(const QString& path, QByteArray* mastering, QByteArray* light)
{
    if (path.isEmpty()) return;
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.toUtf8().constData(), nullptr, nullptr) < 0) return;
    if (avformat_find_stream_info(fmt, nullptr) >= 0) {
        const int index = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (index >= 0) {
            const AVCodecParameters* par = fmt->streams[index]->codecpar;
            const auto copy = [&](AVPacketSideDataType type, QByteArray* out, size_t size) {
                const AVPacketSideData* sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, type);
                if (sd && sd->size == size) *out = QByteArray(reinterpret_cast<const char*>(sd->data), qsizetype(size));
            };
            copy(AV_PKT_DATA_MASTERING_DISPLAY_METADATA, mastering, sizeof(AVMasteringDisplayMetadata));
            copy(AV_PKT_DATA_CONTENT_LIGHT_LEVEL, light, sizeof(AVContentLightMetadata));
            const AVCodec* codec = avcodec_find_decoder(par->codec_id);
            AVCodecContext* dec = codec && (mastering->isEmpty() || light->isEmpty()) ? avcodec_alloc_context3(codec) : nullptr;
            if (dec) dec->thread_count = 1; // one picture: no decoder threads
            AVPacket* pkt = dec ? av_packet_alloc() : nullptr;
            AVFrame* frame = dec ? av_frame_alloc() : nullptr;
            if (dec && pkt && frame && avcodec_parameters_to_context(dec, par) >= 0 && avcodec_open2(dec, codec, nullptr) >= 0) {
                bool got = false;
                for (int packets = 0; !got && packets < 200 && av_read_frame(fmt, pkt) >= 0; ++packets) {
                    if (pkt->stream_index == index && avcodec_send_packet(dec, pkt) >= 0)
                        got = avcodec_receive_frame(dec, frame) >= 0;
                    av_packet_unref(pkt);
                }
                if (!got && avcodec_send_packet(dec, nullptr) >= 0) got = avcodec_receive_frame(dec, frame) >= 0;
                if (got) {
                    const auto take = [&](AVFrameSideDataType type, QByteArray* out, size_t size) {
                        const AVFrameSideData* sd = av_frame_get_side_data(frame, type);
                        if (sd && sd->size == size && out->isEmpty()) // (the container's stays)
                            *out = QByteArray(reinterpret_cast<const char*>(sd->data), qsizetype(size));
                    };
                    take(AV_FRAME_DATA_MASTERING_DISPLAY_METADATA, mastering, sizeof(AVMasteringDisplayMetadata));
                    take(AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, light, sizeof(AVContentLightMetadata));
                }
            }
            av_frame_free(&frame);
            av_packet_free(&pkt);
            avcodec_free_context(&dec);
        }
    }
    avformat_close_input(&fmt);
}

// More than 8 bits per component (yuv420p10le: H.265/AV1 10 bit, ProRes, DNxHR HQX)
bool tenBitFormat(const QString& pixFmt)
{
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(av_get_pix_fmt(pixFmt.toUtf8().constData()));
    return d && d->comp[0].depth > 8;
}

constexpr int kFilesAtOnce = 6; // files whose headers are read at once

// A file as the memory estimate of a render counts it (Exporter::decodedSourceBytes)
struct SourceSize {
    QSize size;           // empty: no video decoder (sound, stills)
    bool software = true; // decodes in software: pictures per decoder thread too
};

// From the container's stream description only: no decoder opened, nothing decoded, no graphics card device
SourceSize sourceSize(const QString& path)
{
    SourceSize src;
    AVFormatContext* fmt = nullptr;
    if (MediaProbe::isAudioFile(path) || OpenMedia::input(&fmt, path.toUtf8().constData()) < 0) return src;
    const char* demuxer = fmt->iformat ? fmt->iformat->name : "";
    const bool picture = std::strstr(demuxer, "image2") || std::strstr(demuxer, "_pipe");
    const int v = picture ? -1 : av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    // MPEG-TS/M2TS (a camera's or recorder's .ts/.m2ts) name no picture size before their stream analysis:
    // a short one then (the first 1 MB, half a second), else counted as 1080p - never as nothing
    if (v >= 0 && fmt->streams[v]->codecpar->width <= 0
        && !(fmt->streams[v]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        fmt->probesize = 1 << 20;
        fmt->max_analyze_duration = AV_TIME_BASE / 2;
        avformat_find_stream_info(fmt, nullptr);
    }
    if (v >= 0) {
        const AVCodecParameters* par = fmt->streams[v]->codecpar;
        const bool cover = fmt->streams[v]->disposition & AV_DISPOSITION_ATTACHED_PIC;
        if (!cover) {
            const bool known = par->width > 0 && par->height > 0;
            src.size = known ? QSize(par->width, par->height) : QSize(1920, 1080);
            src.software = !known || !Video::likelyHardware(par);
        }
    }
    avformat_close_input(&fmt);
    return src;
}

// The threads of a render that leaves them to schneidi (Exporter::automaticThreads), with the sizes of the files [from,
// to) shows: opens them, several at once (not in the GUI thread; a slow disk or share takes its time per file)
Exporter::ThreadChoice sourceThreads(const Timeline& tl, int from, int to, QSize output, qint64 available,
                                     const std::atomic<bool>& cancel)
{
    QStringList files;
    Exporter::decodedSourceBytes(tl, from, to, [&files](const QString& path) {
        if (!files.contains(path)) files << path;
        return QSize();
    });
    std::vector<SourceSize> sizes(size_t(files.size()));
    Parallel::forEach(int(files.size()), std::min(kFilesAtOnce, Exporter::availableThreads()), &cancel,
                      [&](int i) { sizes[size_t(i)] = sourceSize(files.at(i)); });
    QHash<QString, SourceSize> known;
    for (int i = 0; i < files.size(); ++i) known.insert(files.at(i), sizes[size_t(i)]);
    const qint64 sources =
        Exporter::decodedSourceBytes(tl, from, to, [&](const QString& path) { return known.value(path).size; });
    const qint64 perThread = Exporter::sourceBytesPerThread(tl, from, to, [&](const QString& path) {
        const SourceSize src = known.value(path);
        return src.software ? src.size : QSize();
    });
    return Exporter::automaticThreads(Exporter::availableThreads(), output, available, sources, perThread);
}

std::atomic<int> g_running{0}; // running exports (m_timer runs exactly then)

// Memory model of automaticThreads (see there). Measured on a 1080x1920 short (x264 medium, peak RSS for 1, 2, 4,
// 8 threads): about 65 MB more per thread = 8 RGBA frames of the output size (the frame it renders and its compositing
// buffers, the writer's queue, decoder and encoder frame threads)
constexpr qint64 kMB = 1024 * 1024;
constexpr qint64 kFramesPerThread = 8;
// Left for the program itself, the encoder and the rest of the machine: at least this, or an eighth of what is
// available (the source decoders are counted on their own, decodedSourceBytes)
constexpr qint64 kReserveBytes = 32 * kMB;
// Decoded pictures a video decoder holds (YUV 4:2:0, 1.5 bytes per pixel): the reader's window ahead and behind and
// the decoder's own reference and thread frames. Measured: a second 1080p60 decoder (picture-in-picture of the same
// recording 30 frames apart) added 70 MB = 22 pictures
constexpr qint64 kPicturesPerDecoder = 20;
// ... and per decoder thread of a software decoder (frame threads: each decodes a picture of its own and keeps its
// references). Measured: two 8K H.264 sources rendered to 1080p, 6 -> 10 threads +1.2 GB = 150 MB per thread and
// decoder = 3 pictures. A hardware decoder runs with one thread.
constexpr qint64 kPicturesPerDecoderThread = 3;
// x264's lookahead (shortLookahead): frames at preset medium and bytes per pixel and frame it keeps (measured: ~6 MB
// per 1080x1920 frame; 8K with 40 frames and 2 threads went over 5 GB)
constexpr qint64 kLookaheadFrames = 40;
constexpr qint64 kLookaheadBytesPerPixel = 3;

// The subtitle tracks with entries in the range [from, to) as SRT files (Subtitles::srtFiles: the visible one into path,
// the others next to it), times from the start of the range. Not committed yet: an existing file of a name is replaced
// only when the export worked (false = error set)
bool writeSubtitleFiles(const Timeline& tl, double fps, int from, int to, const QString& path,
                        std::vector<std::unique_ptr<QSaveFile>>& files, QString* error)
{
    const QVector<Subtitles::SrtFile> list = Subtitles::srtFiles(tl, path);
    if (list.isEmpty()) {
        if (error) *error = T("Die Timeline enthält keine Untertitel.");
        return false;
    }
    for (const Subtitles::SrtFile& srt : list) {
        auto f = std::make_unique<QSaveFile>(srt.path);
        if (!f->open(QIODevice::WriteOnly) || f->write(Subtitles::toFile(srt.path, Subtitles::cuesOf(tl, srt), fps, from, to)) < 0) {
            if (error) *error = T("Untertiteldatei kann nicht geschrieben werden: %1").arg(srt.path);
            return false;
        }
        files.push_back(std::move(f));
    }
    return true;
}

// Temporary name next to a target file, with its extension (the muxer is picked by it): "clip.1a2b3c4d.part.mp4"
// (watch folders take it for a file still being written, core/WatchFolders)
QString partPath(const QString& target, const QString& id)
{
    const QFileInfo fi(target);
    const QString suffix = fi.suffix().isEmpty() ? QString() : "." + fi.suffix();
    return fi.dir().filePath(QString("%1.%2.part%3").arg(fi.completeBaseName(), id, suffix));
}

// Temporary files of renders to `target` that were killed (crash, SIGKILL, power off) stay behind: removed once
// nothing has written them for an hour (a running render writes its part file all the time; another render to the
// same name keeps its own). The same for the x264/x265 extension's intermediates of every render into this folder
// (ExternalEncoder::intermediatePath of a part file: ".<part file>.schneidi-video.nut", hidden, up to several GB; its
// program writes it all the time while encoding).
void removeStaleParts(const QString& target)
{
    const QFileInfo fi(target);
    const QString suffix = fi.suffix().isEmpty() ? QString() : "." + fi.suffix();
    const QRegularExpression part("^" + QRegularExpression::escape(fi.completeBaseName()) + "\\.[0-9a-f]{8}\\.part"
                                  + QRegularExpression::escape(suffix) + "$");
    static const QRegularExpression intermediate("^\\..+\\.[0-9a-f]{8}\\.part(\\.[^.]+)?\\.schneidi-video\\.nut$");
    const QDateTime old = QDateTime::currentDateTime().addSecs(-3600);
    for (const QFileInfo& f : fi.dir().entryInfoList(QDir::Files | QDir::Hidden))
        if ((part.match(f.fileName()).hasMatch() || intermediate.match(f.fileName()).hasMatch()) && f.lastModified() < old)
            QFile::remove(f.absoluteFilePath());
}

// Rename from onto to, replacing an existing file. QFile::rename refuses an existing target: the old file is moved
// aside first and put back when the rename fails, so it is never lost.
bool replaceFile(const QString& from, const QString& to)
{
    if (!QFileInfo::exists(to)) return QFile::rename(from, to);
    const QString aside = partPath(to, QUuid::createUuid().toString(QUuid::Id128).left(8) + "-old");
    if (!QFile::rename(to, aside)) return false;
    if (!QFile::rename(from, to)) {
        QFile::rename(aside, to);
        return false;
    }
    QFile::remove(aside);
    return true;
}

// Channels the audio encoder writes for a mix of `want` channels: want when it has a layout of that many with the
// mix's channel mapping (or takes any count), else stereo (MP3; ALAC has no 7.1 with side surrounds). 0 = the encoder
// is missing.
int encoderChannels(const QString& codecName, int want)
{
    if (!avcodec_find_encoder_by_name(codecName.toUtf8().constData())) return 0;
    return ExportWriter::writesChannels(codecName, want) ? want : 2;
}

// The sample format the audio encoder gets: the wanted one if the codec takes it, otherwise the codec's first; empty =
// unknown codec
QString encoderSampleFormat(const QString& codecName, const QString& wanted)
{
    const AVCodec* codec = avcodec_find_encoder_by_name(codecName.toUtf8().constData());
    if (!codec) return {};
    const AVSampleFormat* formats = nullptr;
    int count = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* list = nullptr;
    if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &list, &count) < 0) count = 0;
    formats = static_cast<const AVSampleFormat*>(list);
#else
    formats = codec->sample_fmts;
    while (formats && formats[count] != AV_SAMPLE_FMT_NONE) ++count;
#endif
    const AVSampleFormat want = wanted.isEmpty() ? AV_SAMPLE_FMT_S16 : av_get_sample_fmt(wanted.toUtf8().constData());
    for (int i = 0; i < count; ++i)
        if (formats[i] == want) return QString::fromLatin1(av_get_sample_fmt_name(want));
    for (int i = 0; i < count; ++i)
        switch (formats[i]) {
        case AV_SAMPLE_FMT_U8: case AV_SAMPLE_FMT_S16: case AV_SAMPLE_FMT_S32: case AV_SAMPLE_FMT_FLT:
        case AV_SAMPLE_FMT_U8P: case AV_SAMPLE_FMT_S16P: case AV_SAMPLE_FMT_S32P: case AV_SAMPLE_FMT_FLTP:
            return QString::fromLatin1(av_get_sample_fmt_name(formats[i]));
        default: break;
        }
    return {};
}

// Bits the file keeps of an integer sample format (the writer rounds to them); 0 = float or the full format
int fileBits(const QString& codec, const QString& sampleFormat)
{
    if (codec.startsWith("pcm_s16") || sampleFormat.startsWith("s16")) return 16;
    if (codec.startsWith("pcm_s24")) return 24;
    if (codec == "alac" || codec == "flac") return sampleFormat.startsWith("s32") ? 24 : 16; // s32 = 24 bit there
    if (sampleFormat.startsWith("s32")) return 32;
    if (sampleFormat.startsWith("u8")) return 8;
    return 0;
}

} // namespace

bool Exporter::sameFile(const QString& a, const QString& b)
{
    const QString ca = QFileInfo(a).canonicalFilePath(), cb = QFileInfo(b).canonicalFilePath();
    if (ca.isEmpty() || cb.isEmpty()) return false; // one is missing -> cannot be the same
#ifdef Q_OS_WIN
    return ca.compare(cb, Qt::CaseInsensitive) == 0;
#else
    return ca == cb;
#endif
}

namespace {

bool timelineReads(const Timeline& tl, const QString& path)
{
    // The picture can also read a comp Media node, a title texture, a LUT or a wipe image. Keep the same list as
    // saving/packaging projects; checking only Clip::mediaPath would allow the export to replace those sources.
    ProjectData data;
    data.timeline = tl;
    bool found = false;
    ProjectRefs::forEach(data, [&](QString& source, ProjectRefs::Kind) {
        if (!found && Exporter::sameFile(source, path)) found = true;
    });
    return found;
}

// Every older frame the sequence commit may replace, including numbers beyond the new sequence's end.
QStringList imageSequenceFrames(const QString& path)
{
    const QFileInfo target(path);
    const QDir dir(imageSequenceDir(path));
    const QRegularExpression frame(QString("^%1_\\d{5,}\\.%2$")
                                       .arg(QRegularExpression::escape(target.completeBaseName()),
                                            QRegularExpression::escape(target.suffix())));
    QStringList files;
    for (const QString& name : dir.entryList(QDir::Files))
        if (frame.match(name).hasMatch()) files << dir.filePath(name);
    return files;
}

} // namespace

bool Exporter::readsFile(const Timeline& tl, const QString& path)
{
    if (timelineReads(tl, path)) return true;
    if (tl.nested)
        for (const Timeline& n : *tl.nested)
            if (timelineReads(n, path)) return true;
    return false;
}

QString Exporter::overwrittenSource(const Timeline& tl, const QString& path, const QString& subtitlePath)
{
    QStringList targets{path};
    if (!subtitlePath.isEmpty())
        for (const Subtitles::SrtFile& srt : Subtitles::srtFiles(tl, subtitlePath)) targets << srt.path;
    for (const QString& target : std::as_const(targets))
        if (!target.isEmpty() && readsFile(tl, target)) return target;
    return {};
}

QStringList Exporter::missingSources(const Timeline& tl, int from, int to)
{
    QStringList out;
    QSet<int> visited;
    const std::function<void(const Timeline&, bool)> scan = [&](const Timeline& t, bool top) {
        for (const auto* tracks : {&t.video, &t.audio})
            for (const Track& track : *tracks)
                for (const Clip& c : track.clips) {
                    if (!c.enabled || (top && to > from && (c.end() <= from || c.start >= to))) continue;
                    if (c.kind == ClipKind::Media) {
                        if (!c.mediaPath.isEmpty() && !out.contains(c.mediaPath) && !QFileInfo::exists(c.mediaPath))
                            out << c.mediaPath;
                    } else if ((c.kind == ClipKind::Compound || c.kind == ClipKind::Multicam) && tl.nested
                               && !visited.contains(c.sequenceId)) {
                        // The sequence the clip shows (each once; the whole sequence, not only the part used)
                        visited.insert(c.sequenceId);
                        if (const auto it = tl.nested->constFind(c.sequenceId); it != tl.nested->constEnd()) scan(*it, false);
                    }
                }
    };
    scan(tl, true);
    return out;
}

bool Exporter::takesSeparateAudio(const QString& path)
{
    return RenderSettings::takesSeparateAudio(QFileInfo(path).suffix());
}

HdrTone::Transfer Exporter::hdrPassThrough(const Timeline& tl, int from, int to,
                                           const std::function<QString(const QString& path)>& hdrOf, QString* source)
{
    HdrTone::Transfer found = HdrTone::Transfer::None;
    bool mixed = false;
    QSet<int> visited;
    // Compound and multicam clips: the pictures of the sequence they show (each once, the whole of it)
    const std::function<void(const Timeline&, bool)> scan = [&](const Timeline& t, bool top) {
        for (const Track& track : t.video) {
            if (track.hidden || mixed) continue;
            for (const Clip& c : track.clips) {
                if (!c.enabled || (top && (c.start >= to || c.end() <= from))) continue;
                if (c.kind == ClipKind::Compound || c.kind == ClipKind::Multicam) {
                    if (tl.nested && !visited.contains(c.sequenceId)) {
                        visited.insert(c.sequenceId);
                        if (const auto it = tl.nested->constFind(c.sequenceId); it != tl.nested->constEnd()) scan(*it, false);
                    }
                    continue;
                }
                if (c.kind != ClipKind::Media || c.mediaPath.isEmpty()) continue; // (titles: drawn as they are)
                const QString hdr = hdrOf(c.mediaPath);
                const HdrTone::Transfer tr = hdr == QLatin1String("PQ")    ? HdrTone::Transfer::Pq
                                             : hdr == QLatin1String("HLG") ? HdrTone::Transfer::Hlg
                                                                           : HdrTone::Transfer::None;
                if (tr == HdrTone::Transfer::None || c.inputColorSpace != InputColorSpace::Unchanged
                    || (found != HdrTone::Transfer::None && tr != found)) {
                    mixed = true;
                    return;
                }
                if (found == HdrTone::Transfer::None && source) *source = c.mediaPath;
                found = tr;
            }
        }
    };
    scan(tl, true);
    return mixed ? HdrTone::Transfer::None : found;
}

QVector<int> Exporter::separateAudioTracks(const Timeline& tl)
{
    QVector<int> out;
    for (int i = 0; i < tl.audio.size(); ++i)
        if (!tl.audio[i].clips.isEmpty()) out << i;
    return out.size() >= 2 ? out : QVector<int>{};
}

bool Exporter::anyRunning()
{
    return g_running > 0;
}

int Exporter::savedThreads()
{
    return std::max(0, QSettings().value("render/cores", 0).toInt());
}

void Exporter::setSavedThreads(int threads)
{
    QSettings().setValue("render/cores", std::max(0, threads));
}

int Exporter::availableThreads()
{
    return std::max(1, QThread::idealThreadCount());
}

Exporter::ThreadChoice Exporter::automaticThreads(int processors, QSize output, qint64 availableBytes,
                                                  qint64 sourceBytes, qint64 sourcePerThread)
{
    processors = std::max(1, processors);
    if (availableBytes <= 0 || output.isEmpty()) return {processors, false};
    const qint64 perThread =
        qint64(output.width()) * output.height() * 4 * kFramesPerThread + std::max<qint64>(0, sourcePerThread);
    const qint64 budget = availableBytes - std::max(kReserveBytes, availableBytes / 8) - std::max<qint64>(0, sourceBytes);
    const int fit = int(std::clamp<qint64>(budget / std::max<qint64>(1, perThread), 1, processors));
    return {fit, fit < processors};
}

bool Exporter::shortLookahead(QSize output, qint64 availableBytes)
{
    if (availableBytes <= 0 || output.isEmpty()) return false;
    const qint64 lookahead = qint64(output.width()) * output.height() * kLookaheadBytesPerPixel * kLookaheadFrames;
    return lookahead > availableBytes / 3;
}

bool Exporter::lowMemoryLookahead(int processors, const ThreadChoice& automatic)
{
    return automatic.lowMemory && (automatic.threads * 2 < processors || automatic.threads <= 2);
}

qint64 Exporter::decodedSourceBytes(const Timeline& tl, int from, int to,
                                   const std::function<QSize(const QString&)>& sizeOf)
{
    return peakDecoderBytes(tl, from, to, sizeOf, kPicturesPerDecoder);
}

qint64 Exporter::sourceBytesPerThread(const Timeline& tl, int from, int to,
                                     const std::function<QSize(const QString&)>& softwareSizeOf)
{
    return peakDecoderBytes(tl, from, to, softwareSizeOf, kPicturesPerDecoderThread);
}

qint64 Exporter::peakDecoderBytes(const Timeline& tl, int from, int to,
                                 const std::function<QSize(const QString&)>& sizeOf, qint64 pictures)
{
    // One decoder per file and position (source frame - timeline frame), as the renderer shares them
    // (Picture::Renderer's lanes); compound clips' contents are not looked into
    struct Use {
        int start, end;
        QString key;
        qint64 bytes;
    };
    QHash<QString, QSize> sizes;
    std::vector<Use> uses;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.mediaPath.isEmpty() || c.isNested() || c.isTitle()) continue;
            const int a = std::max(c.start, from), b = std::min(c.end(), to);
            if (a >= b) continue;
            auto it = sizes.find(c.mediaPath);
            if (it == sizes.end()) it = sizes.insert(c.mediaPath, sizeOf(c.mediaPath));
            if (it->isEmpty()) continue;
            const qint64 bytes = qint64(it->width()) * it->height() * 3 / 2 * pictures;
            uses.push_back({a, b, c.mediaPath + '|' + QString::number(c.in - c.start), bytes});
        }
        // A dissolve shows both sides over its whole span, each from a decoder of its own - also the same file
        // going on across the cut (Picture::Renderer gives the right side a second decoder then). Handles taken as
        // long enough: the span may come out a little longer than rendered, never shorter
        const QVector<TimelineOps::TransitionSpan> spans =
            TimelineOps::transitions(t, [](const Clip&) { return std::numeric_limits<int>::max() / 4; });
        for (const TimelineOps::TransitionSpan& sp : spans) {
            if (!sp.isDissolve()) continue;
            const int a = std::max(sp.start, from), b = std::min(sp.end, to);
            if (a >= b) continue;
            QString leftKey;
            for (const int id : {sp.leftId, sp.rightId})
                for (const Clip& c : t.clips) {
                    if (c.id != id || !c.enabled || c.mediaPath.isEmpty() || c.isNested() || c.isTitle()) continue;
                    const QSize size = sizes.value(c.mediaPath, sizeOf(c.mediaPath));
                    if (size.isEmpty()) continue;
                    QString key = c.mediaPath + '|' + QString::number(c.in - c.start);
                    if (id == sp.leftId) leftKey = key;
                    else if (key == leftKey) key += 'x';
                    uses.push_back({a, b, key, qint64(size.width()) * size.height() * 3 / 2 * pictures});
                }
        }
    }
    // The frames where something starts are where the sum can grow
    qint64 peak = 0;
    for (const Use& at : uses) {
        QSet<QString> open;
        qint64 sum = 0;
        for (const Use& u : uses)
            if (u.start <= at.start && at.start < u.end && !open.contains(u.key)) {
                open.insert(u.key);
                sum += u.bytes;
            }
        peak = std::max(peak, sum);
    }
    return peak;
}

int Exporter::parallelFrames(const Timeline& tl, int threads)
{
    if (Stabilizer::needsFrameOrder(tl)) return 1; // border "keep": each frame takes over parts of the one before
    return threads > 0 ? threads : availableThreads();
}

Exporter::Exporter(QObject* parent) : QObject(parent)
{
    m_timer.setInterval(200);
    connect(&m_timer, &QTimer::timeout, this, &Exporter::poll);
}

QString Exporter::gifIntermediate(const QString& partId)
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)).filePath(QString("schneidi-gif-%1.mov").arg(partId));
}

Exporter::~Exporter()
{
    if (m_build) stopBuild();
    cancel();
    discardOutput(); // e.g. stopped while building the graph
}

bool Exporter::start(const Timeline& tl, const ExportSettings& s, QString* error)
{
    if (isRunning()) return false;
    ColorGrade::revalidateLuts(); // a LUT file changed just before: the export uses it as it is now
    const int end = TimelineOps::endFrame(tl);
    m_from = std::clamp(s.from, 0, std::max(0, end - 1));
    const int to = s.to < 0 ? end - 1 : std::min(s.to, end - 1);
    m_length = to - m_from + 1;
    // (a range that starts behind the end holds nothing; one that only ends behind it is cut to the timeline)
    if (end <= 0 || m_length <= 0 || s.from >= end) {
        if (error) *error = end <= 0 ? T("Die Timeline ist leer.") : T("Der In/Out-Bereich enthält nichts.");
        return false;
    }
    QString target = overwrittenSource(tl, s.path, s.subtitlePath);
    if (target.isEmpty() && !s.chaptersPath.isEmpty() && readsFile(tl, s.chaptersPath)) target = s.chaptersPath;
    if (target.isEmpty() && s.output == ExportSettings::Output::ImageSequence)
        for (const QString& frame : imageSequenceFrames(s.path))
            if (readsFile(tl, frame)) {
                target = frame;
                break;
            }
    if (!target.isEmpty()) {
        if (error) *error = T("%1 wird in der Timeline verwendet und kann nicht überschrieben werden.")
                                .arg(QFileInfo(target).fileName());
        return false;
    }
    // Output color space validation (before stabilization analyses or writing any files):
    // - Pass-through wins: if the timeline passes HDR through, a conflicting explicit outputColor is refused;
    //   the matching HDR transfer is handled as pass-through below.
    // - HLG and PQ require a 10-bit pixel format (Rec.2020 SDR allows 8 or 10 bit).
    if (!s.videoCodec.isEmpty() && s.output == ExportSettings::Output::File && s.outputColor != OutputColorSpace::Auto) {
        if (s.hdr != HdrTone::Transfer::None) {
            const bool sameTransfer = (s.hdr == HdrTone::Transfer::Pq && s.outputColor == OutputColorSpace::Pq)
                                      || (s.hdr == HdrTone::Transfer::Hlg && s.outputColor == OutputColorSpace::Hlg);
            if (!sameTransfer) {
                if (error)
                    *error = T("Die Timeline reicht %1-HDR unverändert durch – Ausgabe als %2 passt nicht dazu "
                               "(„Automatisch“ wählen oder den Clip-Farbraum umstellen).")
                                 .arg(QString::fromLatin1(HdrTone::name(s.hdr)), ColorSpace::label(s.outputColor));
                return false;
            }
        }
        if (ColorSpace::isHdr(s.outputColor) && !tenBitFormat(s.pixFmt)) {
            if (error)
                *error = T("%1 braucht ein 10-Bit-Format (H.265 10 Bit, AV1 10 Bit, ProRes, DNxHR HQX).")
                             .arg(ColorSpace::label(s.outputColor));
            return false;
        }
        // Pixel formats that only swscale writes are not converted: never tag a picture as something it is not
        OutputColor::Target layout;
        if (!OutputColor::targetOf(av_get_pix_fmt(s.pixFmt.toUtf8().constData()), layout)) {
            if (error) *error = T("%1 geht mit diesem Pixelformat nicht.").arg(ColorSpace::label(s.outputColor));
            return false;
        }
    }
    // Stabilization needs its analysis pass: run what is missing first, never export unstabilized silently
    if (!std::exchange(m_analysisDone, false) && runAnalyses(tl, s)) return true;

    // Output size: the one asked for or the timeline's, always even (4:2:0 encoders cannot open odd sizes, and a
    // project format from an import or a project file may be odd). Different from the timeline: scale pixel values
    // (position, titles …) along
    ProjectFormat out = s.format;
    const QSize size = s.size.isEmpty() ? s.format.size() : s.size;
    out.width = size.width() & ~1;
    out.height = size.height() & ~1;
    Timeline scaled = tl;
    if (out.size() != s.format.size()) scaleTimeline(scaled, s.format.size(), out.size());
    // Audio only: video tracks carry no sound, so skip decoding their images
    if (s.videoCodec.isEmpty()) scaled.video.clear();
    // An encoder this FFmpeg does not have (the GPL-free build has no x264/x265 and offers what it has instead):
    // say so instead of failing without a reason
    if (!s.videoCodec.isEmpty() && !avcodec_find_encoder_by_name(s.videoCodec.toUtf8().constData())
        && HardwareEncoders::externalProgram(s.videoCodec).isEmpty() && !ExportWriter::isOwnH264(s.videoCodec)) {
        if (error) *error = T("Video-Encoder %1 ist in diesem Build nicht verfügbar.").arg(s.videoCodec);
        return false;
    }
    // The mixer gets the timeline as it is (it handles mute/solo itself), the renderer no sound
    const bool sound = !s.audioCodec.isEmpty();
    QString sampleFormat;
    if (sound) {
        sampleFormat = encoderSampleFormat(s.audioCodec, s.audioSampleFormat);
        if (sampleFormat.isEmpty()) {
            if (error) *error = T("Audio-Encoder %1 nicht verfügbar.").arg(s.audioCodec);
            return false;
        }
    }
    scaled.audio.clear(); // the picture only
    scaled.masterVolumeDb = 0;
    scaled.masterLimiter = false;
    // Hidden video tracks add nothing to the file: leave their clips out, so their media is neither opened nor
    // decoded while rendering. The length stays (end is computed above)
    for (Track& t : scaled.video)
        if (t.hidden) t.clips.clear();
    // Custom code untrusted now stays unrun for the whole file, even when the user trusts it meanwhile (the list of
    // skipped effects below says so)
    CodeTrust::freeze(scaled);

    QDir().mkpath(QFileInfo(s.path).absolutePath());
    std::vector<std::unique_ptr<QSaveFile>> subtitles;
    if (!s.subtitlePath.isEmpty()
        && !writeSubtitleFiles(tl, s.format.rate.fps(), m_from, m_from + m_length, s.subtitlePath, subtitles, error))
        return false;
    // Chapters of the named markers in the range; the text list is written with the file (committed like the SRTs)
    m_chapters.clear();
    if ((s.chapters && s.output == ExportSettings::Output::File) || !s.chaptersPath.isEmpty())
        m_chapters = Chapters::forRange(tl, m_from, m_from + m_length, s.format.rate.fps());
    QString chaptersNote; // (into the note below)
    if (!s.chaptersPath.isEmpty() && m_chapters.isEmpty()) {
        // No named marker in the range as rendered (e.g. only behind the timeline end): the video still goes, without
        // an empty list
        chaptersNote = T("Keine Kapitelliste: im Bereich liegt kein benannter Marker.");
    } else if (!s.chaptersPath.isEmpty()) {
        auto f = std::make_unique<QSaveFile>(s.chaptersPath);
        if (!f->open(QIODevice::WriteOnly) || f->write(Chapters::youtubeText(m_chapters).toUtf8() + '\n') < 0) {
            if (error) *error = T("Kapiteldatei kann nicht geschrieben werden: %1").arg(s.chaptersPath);
            return false;
        }
        subtitles.push_back(std::move(f));
    }
    // Different frame rate: the writer picks the timeline frame of every output frame
    const FrameRate rate = s.rate.num > 0 && s.rate.den > 0 ? s.rate : s.format.rate;
    const bool convertRate = rate != s.format.rate && !s.videoCodec.isEmpty();
    const qint64 available = s.videoCodec.isEmpty() ? 0 : SystemMemory::read().available;
    m_settings = s;
    m_convertRate = convertRate;
    m_sampleFormat = sampleFormat;
    m_availableBytes = available;
    // (chosen in the build thread, for the sources' sizes: sourceThreads)
    m_threads = s.threads > 0 ? s.threads : availableThreads();
    m_threadsLowMemory = m_shortLookahead = false;
    m_target = s.path;
    m_subtitles = std::move(subtitles);
    m_textTracks.clear();
    if (s.embedSubtitles && s.output == ExportSettings::Output::File && !s.videoCodec.isEmpty())
        m_textTracks = Subtitles::textTracks(tl, s.format.rate.fps(), m_from, m_from + m_length);
    // Written under a temporary name next to the target, renamed onto it at the end (see m_part)
    static const QRegularExpression ownId("^[0-9a-f]{8}$");
    const QString partId = ownId.match(s.partId).hasMatch() ? s.partId : QUuid::createUuid().toString(QUuid::Id128).left(8);
    switch (s.output) {
    case ExportSettings::Output::File: m_path = m_part = partPath(s.path, partId); break;
    case ExportSettings::Output::ImageSequence:
        m_part = imageSequenceDir(s.path) + "." + partId + ".part";
        QDir().mkpath(m_part);
        m_path = QDir(m_part).filePath(QFileInfo(imageSequencePattern(s.path)).fileName());
        break;
    case ExportSettings::Output::Gif:
        m_path = gifIntermediate(partId);
        m_part = partPath(s.path, partId);
        break;
    }
    m_note = s.encoderNote;
    if (!chaptersNote.isEmpty()) m_note = m_note.isEmpty() ? chaptersNote : m_note + ' ' + chaptersNote;
    // Channels of the file: asked for, else the mix's format (the project's: stereo, 5.1, 7.1). An encoder without
    // that many gets the 5.1 downmix of a 7.1 mix if it has 5.1 (AC-3, ALAC), else the stereo one (MP3); the note
    // says so.
    int audioChannels = s.audioChannels > 0 ? s.audioChannels : ChannelLayout::valid(tl.audioChannels);
    if (sound && audioChannels > 2) {
        const int can = encoderChannels(s.audioCodec, audioChannels);
        if (can != audioChannels && audioChannels == 8 && encoderChannels(s.audioCodec, 6) == 6) {
            // AC-3 (and ALAC: its only 7.1 is "7.1(wide)"): 5.1 keeps the surrounds – the 7.1 mix with its side and
            // back pairs folded into them (ChannelLayout::conversion)
            const QString why = T("%1 schreibt kein %2, der Ton ist auf 5.1 heruntergemischt.")
                                    .arg(s.audioCodec, ChannelLayout::name(audioChannels));
            m_note = m_note.isEmpty() ? why : m_note + ' ' + why;
            audioChannels = 6;
        } else if (can != audioChannels) {
            const QString why = T("%1 schreibt kein %2, der Ton ist auf Stereo heruntergemischt.")
                                    .arg(s.audioCodec, ChannelLayout::name(audioChannels));
            m_note = m_note.isEmpty() ? why : m_note + ' ' + why;
            audioChannels = 2;
        }
    }
    m_settings.audioChannels = audioChannels;
    // HDR passed through (wins over matching outputColor) or explicit output color space conversion
    m_hdrTransfer = 0;
    m_outputColor = OutputColorSpace::Auto;
    m_masteringDisplay.clear();
    m_contentLight.clear();
    if (!s.videoCodec.isEmpty() && s.output == ExportSettings::Output::File) {
        if (s.hdr != HdrTone::Transfer::None) {
            if (tenBitFormat(s.pixFmt)) {
                m_hdrTransfer = s.hdr == HdrTone::Transfer::Pq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
                readHdrMetadata(s.hdrSource, &m_masteringDisplay, &m_contentLight);
                qInfo("Export: HDR %s passed through%s", HdrTone::name(s.hdr),
                      m_masteringDisplay.isEmpty() ? "" : " with mastering display metadata");
            } else {
                const QString why = T("HDR-Clips: für ein HDR-Video ein 10-Bit-Format wählen (H.265 10 Bit, AV1 10 Bit, "
                                      "ProRes) – so ist es als SDR gekennzeichnet.");
                m_note = m_note.isEmpty() ? why : m_note + ' ' + why;
            }
        } else if (s.outputColor != OutputColorSpace::Auto) {
            m_outputColor = s.outputColor;
            if (s.outputColor == OutputColorSpace::Pq) m_hdrTransfer = AVCOL_TRC_SMPTE2084;
            else if (s.outputColor == OutputColorSpace::Hlg) m_hdrTransfer = AVCOL_TRC_ARIB_STD_B67;
            // PQ without source metadata: no mastering display or content light level is invented
            qInfo("Export: output color space %s", ColorSpace::id(m_outputColor));
        }
    }
    // Quality "like source": the bit rate of the media shown, at the output's size and frame rate
    m_targetBitrateK = 0;
    if (s.sourceQuality && !s.videoCodec.isEmpty() && s.output == ExportSettings::Output::File) {
        const SourceBitrate::Result r = SourceBitrate::target(tl, m_from, m_from + m_length - 1, out.size(), rate,
                                                              [](const QString& path) { return MediaProbe::videoRate(path); });
        m_targetBitrateK = r.targetK;
        if (r.targetK > 0) {
            qInfo("Export: quality like source, %d kbit/s (%d files, %d frames)", r.targetK, r.files, r.frames);
        } else {
            qInfo("Export: quality like source, no source bit rate known: quality High");
            const QString why = T("Bitrate der Quelle unbekannt, mit Qualität „Hoch“ gerendert.");
            m_note = m_note.isEmpty() ? why : m_note + ' ' + why;
        }
    }
    // A file size: its bit rate (smart render is off for it, RenderQueue::exportSettings)
    if (s.targetBitrateK > 0 && !s.videoCodec.isEmpty() && s.output == ExportSettings::Output::File) {
        m_targetBitrateK = s.targetBitrateK;
        qInfo("Export: file size target, video %d kbit/s", m_targetBitrateK);
    }
    // (development, for measuring encoders through the real export: SCHNEIDI_EXPORT_CRF=<n> = that CRF instead of the
    // quality level's - s264 makes its QP of it as of a level -, SCHNEIDI_EXPORT_BITRATE=<kbit/s> = a bit rate target
    // as quality "like source" gives one: s264 two passes, other software encoders their average bit rate; only with
    // SCHNEIDI_S264_DEV=1 as well, so a stray variable cannot change a user's export)
    if (!s.videoCodec.isEmpty() && s.output == ExportSettings::Output::File) {
        if (const char* e = schneidi::h264::devEnv("SCHNEIDI_EXPORT_CRF"); e && std::atoi(e) > 0) m_settings.crf = std::atoi(e);
        if (const char* e = schneidi::h264::devEnv("SCHNEIDI_EXPORT_BITRATE"); e && std::atoi(e) > 0) m_targetBitrateK = std::atoi(e);
    }
    m_usedCodec.clear();
    m_ownSpeed = -1;
    m_copiedPercent = 0;
    // Effects this engine does not have (frei0r/LADSPA plugins, ids of newer versions) stay in the project but are
    // skipped: said in the log and to the caller (skippedEffects())
    m_skipped.clear();
    // Scripts that failed are said at the end (codeNote); errors of an earlier export are forgotten
    m_codeNote.clear();
    m_codeClips.clear();
    const auto noteCode = [&](const Timeline& t, bool inner) {
        for (int i = 0; i < t.video.size(); ++i)
            for (const Clip& c : t.video[i].clips)
                if (c.isTitle() && c.title.isCode() && !m_codeClips.contains(c.id)) {
                    const QString name = trackDisplayName(t.video[i], {TrackKind::Video, i});
                    m_codeClips[c.id] = inner ? name : name + QStringLiteral(", ") + Chapters::clock(qint64(std::max(0, c.start - m_from) * 1000.0 / s.format.rate.fps()), false);
                    Picture::CodeScene::forgetFileError(c.id);
                }
    };
    if (!s.videoCodec.isEmpty()) {
        noteCode(tl, false);
        if (tl.nested)
            for (const Timeline& t : *tl.nested) noteCode(t, true);
    }
    for (const Picture::SkippedEffect& e : Picture::skippedEffects(tl)) {
        if (e.video ? s.videoCodec.isEmpty() : s.audioCodec.isEmpty()) continue; // no picture/sound written anyway
        m_skipped << e;
        qWarning("Export: effect %s of clip %d is %s and is skipped", qPrintable(e.effect), e.clip,
                 e.reason == QLatin1String("untrusted") ? "custom code nobody trusted here" : "not available here");
    }
    if (QString why; !writable(s, sampleFormat, &why)) {
        if (error) *error = T("Export konnte nicht gestartet werden.") + " (" + why + ")";
        discardOutput();
        return false;
    }
    m_outSize = out.size();
    m_outRate = rate;
    // Smart render: only where the timeline is written as it is (size, frame rate)
    m_copy.clear();
    const bool sameSize = out.size() == s.format.size();
    // (not with x264/x265 of the extension: its program encodes the whole video in one go)
    if (s.smartRender && !s.overlay && s.outputColor == OutputColorSpace::Auto && SmartRender::enabled()
        && s.output == ExportSettings::Output::File && !s.videoCodec.isEmpty()
        && !convertRate && sameSize && HardwareEncoders::externalProgram(s.videoCodec).isEmpty()
        && !ExportWriter::isOwnH264(s.videoCodec)) // (the own encoder has no pieces to put between copies)
        m_copy = SmartRender::spans(tl, m_from, m_length, s.burnSubtitles);
    const bool smart = !m_copy.isEmpty();
    m_keyframes = ExportWriter::isOwnH264(s.videoCodec) ? cutFrames(tl, m_from, m_length, s.format.rate, rate) : QVector<int>();
    m_hints.clear();
    if (ExportWriter::isOwnH264(s.videoCodec))
        m_hints = encodeHints(tl, m_from, m_length, s.format.size(), out.size(), s.format.rate, rate);

    // Renderer and mixer are made in a thread (smart render looks at the files to copy), so the window stays
    // responsive. launch() continues in this thread. Sources open with their first frame.
    auto graph = std::make_shared<Graph>();
    // The GPU's surface on this thread (the renderer is made in the build thread), also while the app still defers it
    Picture::Gpu::Service::prepare(true);
    const int from = m_from, length = m_length;
    m_buildCancel = std::make_shared<std::atomic<bool>>(false);
    std::optional<Timeline> mixed;
    if (sound) mixed = tl;
    // Separate audio tracks: tap each audio track with clips on the main mixer (post-track chain, pre-master, ignoring
    // mute/solo) so each source is decoded and processed once
    std::vector<int> tapTracks;
    m_stemNames.clear();
    if (sound && s.separateAudioTracks) {
        const QVector<int> tracks = separateAudioTracks(tl);
        if (!takesSeparateAudio(s.path) || s.output != ExportSettings::Output::File) {
            const QString why = T("Tonspuren getrennt: geht nur in MP4, MOV, MKV und WebM – nur die Mischung geschrieben.");
            m_note = m_note.isEmpty() ? why : m_note + ' ' + why;
        } else if (tracks.size() >= 2) {
            tapTracks.assign(tracks.begin(), tracks.end());
            for (int i : tracks) m_stemNames << trackDisplayName(tl.audio[i], {TrackKind::Audio, i});
        }
    }
    // A cancel (stopBuild) waits for this thread: it stops between its steps and between the files it opens. What it
    // made then is never used (its finished() is stale).
    m_build = QThread::create([graph, cancel = m_buildCancel, scaled = std::move(scaled), mixed = std::move(mixed),
                               tapTracks = std::move(tapTracks), out, s,
                               from, length, rate, convertRate, smart, audioChannels, available, copy = m_copy] {
        Graph& g = *graph;
        {
            g.threads = {s.threads > 0 ? s.threads : availableThreads(), false};
            if (s.threads <= 0 && available > 0)
                g.threads = sourceThreads(scaled, from, from + length, out.size(), available, *cancel);
            if (*cancel) return;
            const int threads = g.threads.threads;
            g.frames = parallelFrames(scaled, threads); // effects on left-out tracks do not count
            g.facts = std::make_shared<Video::SourceFactsCache>();
            if (smart) g.copy = SmartRender::withinCap(copy, s.maxBitrateK, std::min(kFilesAtOnce, threads), cancel.get());
            if (!g.copy.isEmpty())
                if (const int cs = SmartRender::colorspace(g.copy, s.videoCodec, out.size(), *g.facts, threads,
                                                           cancel.get());
                    cs > 0)
                    g.colorspace = cs;
            if (*cancel) return;
            if (!s.videoCodec.isEmpty()) {
                Picture::Options po;
                po.format = out;
                po.timelineSize = s.format.size();
                po.mode = Picture::Mode::Export;
                po.file = true;
                po.rangeStart = from;
                po.rangeEnd = from + length - 1;
                po.subtitles = s.burnSubtitles;
                po.decoderThreads = threads;
                po.parallelFrames = g.frames;
                po.facts = g.facts;
                po.overlay = s.overlay;
                g.renderer = std::make_shared<Picture::Renderer>(scaled, po);
            }
            if (*cancel) return;
            if (mixed) {
                Audio::Mixer::Options o;
                o.fileLength = [lengths = s.mediaLengths](const QString& path) { return lengths.value(path); };
                o.rate = s.audioRate > 0 ? s.audioRate : 48000;
                o.outputChannels = std::max(2, audioChannels); // mono: the writer takes the mean of the stereo mix
                o.limitOutput = true; // a downmix stays under the limiter's ceiling
                o.tapTracks = tapTracks;
                g.mixer = std::make_shared<Audio::Mixer>(*mixed, s.format.rate, o);
            }
            g.length = convertRate ? std::max(1, int(std::lround(length * rate.fps() / s.format.rate.fps()))) : length;
        }
    });
    const quint64 run = ++m_threadRun;
    connect(m_build, &QThread::finished, this, [this, graph, run] {
        if (run != m_threadRun) return; // canceled as it ended: m_build is gone (stopBuild), maybe another one runs
        m_build->wait();
        delete m_build;
        m_build = nullptr;
        --g_running;
        if (!graph->error.isEmpty()) {
            fail(graph->error);
            return;
        }
        m_threads = graph->threads.threads;
        m_threadsLowMemory = m_settings.threads <= 0 && graph->threads.lowMemory;
        m_shortLookahead = (m_settings.threads <= 0 && lowMemoryLookahead(availableThreads(), graph->threads))
                           || shortLookahead(m_outSize, m_availableBytes);
        m_frames = graph->frames;
        m_facts = std::move(graph->facts);
        m_renderer = std::move(graph->renderer);
        m_mixer = std::move(graph->mixer);
        m_colorspace = (m_hdrTransfer || m_outputColor != OutputColorSpace::Auto) ? 2020 : graph->colorspace; // (BT.2020 primaries + matrix)
        m_length = graph->length;
        m_copy = std::move(graph->copy);
        QString error;
        if (!launch(&error)) {
            fail(error);
            return;
        }
        emit started();
    });
    ++g_running; // the render cache waits already
    m_build->start();
    emit progress(0);
    return true;
}

int Exporter::framesWritten() const
{
    return m_writer ? m_writer->framesWritten() : 0;
}

bool Exporter::launch(QString* error)
{
    const ExportSettings& s = m_settings;
    // The writer opens the encoder itself and reports when it cannot (fallback in pollWriter). A hardware encoder that
    // already failed in this session (could not be opened): software right away
    if (HardwareEncoders::isHardwareCodec(s.videoCodec) && HardwareEncoders::cachedResult(s.videoCodec, outputSize(), tenBitFormat(s.pixFmt)) < 0) {
        if (!fallBackToSoftware(error)) return false;
        ++g_running;
        m_timer.start();
        return true;
    }
    if (!startWriter(s.videoCodec, error)) return false;
    ++g_running;
    m_timer.start();
    return true;
}

QVector<int> Exporter::cutFrames(const Timeline& tl, int from, int length, FrameRate timelineRate, FrameRate outputRate)
{
    // The lowest visible video track with pictures inside the range is the edit's main picture: its hard cuts (no
    // transition at the clip's start) to another source are where the picture changes as a whole. Titles and overlays
    // above change only a part. Not forced:
    // - a cut within the same file right after the clip before it (a split, a talking head's jump cut, the same
    //   recording a bit later): the picture hardly changes there, a key frame would only cost bits; a real change
    //   is still found by the encoder's scene detection
    // - a cut closer than kOwnMinKeyDistance output frames to the last forced key frame (or the first picture): a
    //   montage of 2-3 frame clips must not become a row of key frames
    QVector<int> cuts;
    const int end = from + length;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        QVector<const Clip*> clips;
        for (const Clip& c : t.clips)
            if (c.enabled && c.kind != ClipKind::Title && c.start < end && c.end() > from) clips << &c;
        if (clips.isEmpty()) continue;
        std::sort(clips.begin(), clips.end(), [](const Clip* a, const Clip* b) { return a->start < b->start; });
        int lastKey = 0;
        for (qsizetype i = 0; i < clips.size(); ++i) {
            const Clip& c = *clips[i];
            if (c.transIn > 0 || c.start <= from) continue;
            const Clip* before = i > 0 ? clips[i - 1] : nullptr;
            if (before && before->end() == c.start && !c.mediaPath.isEmpty() && before->mediaPath == c.mediaPath
                && before->kind == c.kind)
                continue;
            // First output frame showing the clip: output frame k shows timeline frame from + floor(k * tl / out)
            const int64_t a = int64_t(c.start - from) * outputRate.num * timelineRate.den;
            const int64_t b = int64_t(outputRate.den) * timelineRate.num;
            const int k = int(b > 0 ? (a + b - 1) / b : 0);
            if (k - lastKey < kOwnMinKeyDistance) continue;
            cuts << k;
            lastKey = k;
        }
        break;
    }
    return cuts;
}

QVector<ExportHintSpan> Exporter::encodeHints(const Timeline& tl, int from, int length, QSize format, QSize out,
                                                                 FrameRate timelineRate, FrameRate outputRate)
{
    QVector<ExportHintSpan> spans;
    if (length <= 0 || format.isEmpty() || out.isEmpty()) return spans;
    const int end = from + length;
    // Between two clip edges the same clips show
    QVector<int> edges{from, end};
    QVector<const Clip*> clips;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.start >= end || c.end() <= from) continue;
            clips << &c;
            edges << std::clamp(c.start, from, end) << std::clamp(c.end(), from, end);
        }
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    // First output frame showing timeline frame f or a later one (output frame k shows from + floor(k * tl / out))
    auto outputFrame = [&](int f) {
        const int64_t a = int64_t(f - from) * outputRate.num * timelineRate.den;
        const int64_t b = int64_t(outputRate.den) * timelineRate.num;
        return int(b > 0 ? (a + b - 1) / b : 0);
    };
    static const QSet<QString> kStills{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("webp"), QStringLiteral("bmp"),
                                       QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("svg"), QStringLiteral("heic"), QStringLiteral("avif"), QStringLiteral("dng")};
    const double sx = double(out.width()) / format.width(), sy = double(out.height()) / format.height();
    static constexpr AnimParam kPlace[] = {AnimParam::ZoomX, AnimParam::ZoomY, AnimParam::PosX, AnimParam::PosY,
                                           AnimParam::Rotation, AnimParam::TiltX, AnimParam::TiltY, AnimParam::CropLeft,
                                           AnimParam::CropRight, AnimParam::CropTop, AnimParam::CropBottom};
    // What shows at timeline frame f, as the span of output frames [first, last)
    auto spanAt = [&](int f, int first, int last) {
        ExportHintSpan span;
        span.from = first;
        span.to = last;
        span.still = true;
        bool fills = true;  // every media clip showing has the blurred fill at the same place
        QRectF sharp;       // that place: the fitted picture (project pixels)
        for (const Clip* c : clips) {
            if (c->start > f || c->end() <= f) continue;
            if (c->isTitle()) continue;
            const bool image = c->kind == ClipKind::Media && kStills.contains(QFileInfo(c->mediaPath).suffix().toLower());
            if (!(c->kind == ClipKind::Media && (c->freeze || image))) span.still = false;
            const ClipTransform& t = c->transform;
            const int at = f - c->start;
            auto val = [&](AnimParam p) { return Keys::valueAt(*c, p, at); };
            if (c->kind != ClipKind::Media || !t.hasBlurFill() || val(AnimParam::Rotation) != 0 || val(AnimParam::TiltX) != 0
                || val(AnimParam::TiltY) != 0) {
                fills = false;
                continue;
            }
            // As the picture engine places it (Renderer: the fitted picture, cropped, zoomed about its centre, moved; Y up)
            const QSizeF frame(format);
            const QSizeF fit = MediaAspect::fit(MediaAspect::ofClip(*c), frame);
            const double zx = val(AnimParam::ZoomX), zy = val(AnimParam::ZoomY);
            const double w = fit.width() * zx, h = fit.height() * zy;
            QRectF r((frame.width() - w) / 2 + val(AnimParam::PosX), (frame.height() - h) / 2 - val(AnimParam::PosY), w, h);
            if (t.cropOn)
                r.adjust(val(AnimParam::CropLeft) * zx, val(AnimParam::CropTop) * zy, -val(AnimParam::CropRight) * zx,
                         -val(AnimParam::CropBottom) * zy);
            if (sharp.isNull()) sharp = r;
            else if (std::abs(sharp.left() - r.left()) > 0.5 || std::abs(sharp.top() - r.top()) > 0.5
                     || std::abs(sharp.width() - r.width()) > 0.5 || std::abs(sharp.height() - r.height()) > 0.5)
                fills = false;
        }
        if (fills && !sharp.isNull()) {
            // A pixel of margin: the picture's edge is resampled
            const int l = std::clamp(int(std::floor(sharp.left() * sx)) - 1, 0, out.width());
            const int r = std::clamp(int(std::ceil(sharp.right() * sx)) + 1, 0, out.width());
            const int top = std::clamp(int(std::floor(sharp.top() * sy)) - 1, 0, out.height());
            const int bottom = std::clamp(int(std::ceil(sharp.bottom() * sy)) + 1, 0, out.height());
            if (top > 0) span.background << QRect(0, 0, out.width(), top);
            if (bottom < out.height()) span.background << QRect(0, bottom, out.width(), out.height() - bottom);
            if (l > 0 && bottom > top) span.background << QRect(0, top, l, bottom - top);
            if (r < out.width() && bottom > top) span.background << QRect(r, top, out.width() - r, bottom - top);
        }
        if (span.to <= span.from || (!span.still && span.background.isEmpty())) return;
        // Joins the span before when it says the same
        if (!spans.isEmpty() && spans.last().to == span.from && spans.last().still == span.still
            && spans.last().background == span.background)
            spans.last().to = span.to;
        else
            spans << span;
    };
    for (qsizetype i = 0; i + 1 < edges.size(); ++i) {
        const int a = edges[i], b = edges[i + 1];
        // Where a clip's place is animated (a zoom punch, a shake) the picture's rectangle is taken frame by frame
        bool animated = false;
        for (const Clip* c : clips)
            if (c->start < b && c->end() > a && !c->isTitle())
                for (AnimParam p : kPlace) animated = animated || Keys::animated(*c, p);
        if (!animated) {
            spanAt(a, outputFrame(a), outputFrame(b));
            continue;
        }
        for (int f = a; f < b; ++f) spanAt(f, outputFrame(f), outputFrame(f + 1));
    }
    return spans;
}

QString Exporter::fallbackCodec(const QString& failed) const
{
    // A hardware encoder: the software one chosen with it; x264/x265 of the extension (a separate program): the free one
    if (HardwareEncoders::isHardwareCodec(failed)) return m_settings.softwareCodec;
    if (!HardwareEncoders::externalProgram(failed).isEmpty()) return HardwareEncoders::freeReplacement(failed);
    return {};
}

bool Exporter::fallBackToSoftware(QString* error)
{
    const QString failed = m_usedCodec.isEmpty() ? m_settings.videoCodec : m_usedCodec;
    const QString next = fallbackCodec(failed);
    if (next.isEmpty() || next == failed) {
        if (error) *error = T("Hardware-Encoder %1 funktioniert nicht.").arg(failed);
        return false;
    }
    qWarning("Export: encoder %s failed, rendering with %s", qPrintable(failed), qPrintable(next));
    m_note = HardwareEncoders::isHardwareCodec(failed)
                 ? T("Hardware-Encoder %1 funktioniert nicht, mit Software gerendert.")
                       .arg(videoEncoderLabel(HardwareEncoders::encoderOfCodec(failed)))
                 : T("Die Erweiterung x264/x265 funktioniert nicht, mit %1 gerendert.").arg(next);
    return startWriter(next, error);
}

QVector<QPair<QByteArray, QByteArray>> Exporter::lowMemoryOptions(const QString& codec)
{
    // x264's lookahead holds about 6 MB per frame at 1080x1920, 40 frames at preset medium = more than a 415 MB
    // board has free: 10 like preset veryfast. (sync-lookahead 0 would save 37 MB more at 2 threads, but runs the
    // lookahead in the encoder's thread: on the Pi Zero 2 W the CS2 short rendered at half the speed.) x265:
    // lookahead 10 too (20-25 at its presets)
    if (codec == "libx264") return {{QByteArrayLiteral("rc-lookahead"), QByteArrayLiteral("10")}};
    if (codec == "libx265") return {{QByteArrayLiteral("x265-params"), QByteArrayLiteral("rc-lookahead=10")}};
    // s264 keeps whole pictures in its lookahead (40 by default): 10 as well. It raises the lookahead to 2 * bframes + 4,
    // so at most 3 B pictures per run (the default 8 would make it 20 again); its first pass keeps no per-macroblock
    // analysis (the encoder analyses those pictures again instead)
    if (ExportWriter::isOwnH264(codec))
        return {{QByteArrayLiteral("lookahead"), QByteArrayLiteral("10")},
                {QByteArrayLiteral("bframes"), QByteArrayLiteral("3")},
                {QByteArrayLiteral("analysis_mb"), QByteArrayLiteral("0")}};
    return {};
}

QVector<QPair<QByteArray, QByteArray>> Exporter::lookaheadOptions(const QString& codec, const QString& preset, int threads)
{
    // Measured (1080p60, 15 Mbit/s cap, one thread per core): 6 threads -13 %, 8 -14 %, 10 -16 % time, same CPU time
    const bool one = preset == "fast" || preset == "medium" || preset == "slow";
    if (codec != "libx264" || !one || threads < 6 || threads >= 12) return {};
    return {{QByteArrayLiteral("x264-params"), QByteArrayLiteral("lookahead-threads=2")}};
}

QVector<QPair<QByteArray, QByteArray>> Exporter::encoderOptions(const QString& codec) const
{
    const ExportSettings& s = m_settings;
    QVector<QPair<QByteArray, QByteArray>> o;
    if (s.videoCodec.isEmpty()) return o;
    const int target = m_targetBitrateK; // quality "like source": a bit rate instead of a constant quality
    if (ExportWriter::isOwnH264(codec)) {
        // Own encoder: constant quality at the level's CRF (s264's scale is x264's), "qp" the fixed QP of the same level
        // for the prediction against a cap; "Web" adds the cap as "bitrate" (the writer keeps the constant quality when
        // the clip stays below the cap at that QP, else it encodes in two passes towards the cap, see ExportWriter).
        // "Like source": the source's rate as that cap - two passes towards it, or "High" when that stays below it
        const int crf = s.crf > 0 ? s.crf : 20;
        o.append({"crf", QByteArray::number(crf)});
        o.append({"qp", QByteArray::number(ExportWriter::ownH264Qp(crf))});
        // Memory for the first pass's kept analysis (two passes towards a cap): an eighth of the free RAM, at most
        // 1 GB (1080p: ~100 KB per picture); lowMemoryOptions below sets 0
        if (m_availableBytes > 0)
            o.append({"analysis_mb", QByteArray::number(std::clamp<qint64>(m_availableBytes / 8 / (1024 * 1024), 0, 1024))});
        if (target > 0) o.append({"bitrate", QByteArray::number(target)});
        else if (s.maxBitrateK > 0) o.append({"bitrate", QByteArray::number(s.maxBitrateK)});
        if (m_shortLookahead) o += lowMemoryOptions(codec); // (8K, low memory)
    } else if (target > 0) {
        // Average bit rate with some room for hard scenes (VBV: 1.5x peak, 2x buffer); one pass
        const QVector<QPair<QString, QString>> rate = HardwareEncoders::isHardwareCodec(codec)
                                                          ? HardwareEncoders::bitrateOptions(codec, target)
                                                          : HardwareEncoders::softwareBitrateOptions(codec, target);
        for (const auto& [key, value] : rate) o.append({key.toUtf8(), value.toUtf8()});
        if (codec == "libx264" || codec == "libx265") o.append({"preset", s.preset.toUtf8()});
        o += lookaheadOptions(codec, s.preset, m_threads);
        if (m_shortLookahead) o += lowMemoryOptions(codec);
    } else if (HardwareEncoders::isHardwareCodec(codec)) {
        for (const auto& [key, value] : HardwareEncoders::codecOptions(codec, s.crf)) o.append({key.toUtf8(), value.toUtf8()});
    } else {
        const auto own = HardwareEncoders::softwareOptions(codec, s.crf, outputSize(), outputFps());
        if (!own.isEmpty()) { // OpenH264, kvazaar: no crf of their own
            for (const auto& [key, value] : own) o.append({key.toUtf8(), value.toUtf8()});
        } else if (s.crf > 0) {
            o.append({"crf", QByteArray::number(s.crf)}); // H.264/H.265/AV1/VP9; fixed-quality formats have 0
        }
        if (codec == "libx264" || codec == "libx265") o.append({"preset", s.preset.toUtf8()});
        o += lookaheadOptions(codec, s.preset, m_threads);
        // Threads lowered a lot for the RAM (lowMemoryLookahead), or the lookahead alone would not fit
        // (shortLookahead, also with threads asked for: 8K, 40 frames = 4 GB): shorter lookahead
        if (m_shortLookahead) o += lowMemoryOptions(codec);
    }
    if (s.maxBitrateK > 0 && target <= 0 && !ExportWriter::isOwnH264(codec)) { // quality target as before, but capped (VBV)
        o.append({"maxrate", QByteArray::number(s.maxBitrateK) + "k"});
        o.append({"bufsize", QByteArray::number(s.maxBitrateK * 2) + "k"});
    }
    for (const QString& option : s.codecOptions) { // "key=value" from the format (profile, speed …)
        const qsizetype eq = option.indexOf('=');
        // (VP9's "vb=0" is its constant quality mode: not with a bit rate target)
        if (eq > 0 && target > 0 && (option.left(eq) == "vb" || option.left(eq) == "b")) continue;
        if (eq > 0) o.append({option.left(eq).toUtf8(), option.mid(eq + 1).toUtf8()});
    }
    return o;
}

QString Exporter::audioSampleFormat() const
{
    return m_sampleFormat;
}

int Exporter::audioBitrateK() const
{
    const QString& c = m_settings.audioCodec;
    if (c.isEmpty() || c.startsWith("pcm_") || c == "alac" || c == "flac") return 0;
    if (c == "ac3") return RenderSettings::ac3BitrateK(m_settings.audioChannels);
    return c == "libmp3lame" ? std::min(m_settings.audioBitrateK, 320) : m_settings.audioBitrateK;
}

bool Exporter::startWriter(const QString& codec, QString* error)
{
    const ExportSettings& s = m_settings;
    m_writer.reset(); // again (fallback): the old one has stopped
    ExportWriter::Settings w;
    w.path = m_path;
    w.videoCodec = s.videoCodec.isEmpty() ? QString() : codec;
    w.tenBit = tenBitFormat(s.pixFmt);
    w.pixFmt = HardwareEncoders::isHardwareCodec(codec) ? HardwareEncoders::pixelFormat(codec, w.tenBit) : s.pixFmt;
    w.videoOptions = encoderOptions(codec);
    w.audioCodec = s.audioCodec;
    if (!s.audioCodec.isEmpty()) {
        w.sampleFormat = audioSampleFormat();
        w.audioBitrateK = audioBitrateK();
        if (s.audioRate > 0) w.audioRate = s.audioRate;
        if (s.audioChannels > 0) w.audioChannels = s.audioChannels;
    }
    const QString ext = QFileInfo(m_path).suffix().toLower();
    w.fastStart = ext == "mp4" || ext == "mov" || ext == "m4a";
    w.threads = m_threads;
    w.length = m_length;
    w.copy = m_copy;
    w.maxBitrateK = s.maxBitrateK;
    w.keyframes = m_keyframes;
    w.hints = m_hints;
    w.subtitles = m_textTracks;
    if (m_settings.chapters && s.output == ExportSettings::Output::File) w.chapters = m_chapters;
    if (!s.videoCodec.isEmpty()) w.externalProgram = HardwareEncoders::externalProgram(codec);
    m_usedCodec = s.videoCodec.isEmpty() ? QString() : codec;
    {
        if (s.output == ExportSettings::Output::ImageSequence) w.muxer = "image2";
        if (codec.endsWith("_vaapi")) w.hwDevice = HardwareEncoders::vaapiDevice();
        ExportWriter::Own o;
        o.renderer = m_renderer;
        o.facts = m_facts;
        o.mixer = m_mixer;
        if (m_mixer && m_mixer->tapCount() > 0) {
            w.mixName = T("Mischung");
            w.stemNames = m_stemNames;
        }
        o.size = m_outSize;
        o.rate = m_outRate;
        o.timelineRate = s.format.rate;
        o.colorspace = m_colorspace;
        w.outputColor = m_outputColor;
        w.colorTransfer = m_hdrTransfer;
        w.masteringDisplay = m_masteringDisplay;
        w.contentLight = m_contentLight;
        o.from = m_from;
        o.audioBits = fileBits(s.audioCodec, w.sampleFormat);
        o.parallel = m_frames;
        qInfo("Export: %s%s, %d threads, %d frames at once%s",
              s.videoCodec.isEmpty() ? "audio only" : qPrintable(codec),
              w.externalProgram.isEmpty() ? "" : " (x264/x265 extension)", m_threads, m_frames,
              m_convertRate ? ", frame rate converted" : "");
        m_writer = std::make_unique<ExportWriter>(w, std::move(o));
    }
    m_writer->start();
    if (m_writer->state() == ExportWriter::State::Failed) {
        qWarning("Export: %s", qPrintable(m_writer->error()));
        // A hardware encoder that cannot be opened may fail this early (a fast machine) or later (pollWriter):
        // the same fallback to software both times
        if (!fallbackCodec(codec).isEmpty() && m_writer->encoderFailed()) {
            m_writer.reset();
            if (HardwareEncoders::isHardwareCodec(codec)) // not again (at this bit depth: 8-bit may still work)
                HardwareEncoders::remember(codec, outputSize(), false, tenBitFormat(m_settings.pixFmt));
            QFile::remove(m_path);
            return fallBackToSoftware(error);
        }
        if (error) *error = T("Export konnte nicht gestartet werden.") + " (" + m_writer->error() + ")";
        m_writer.reset();
        return false;
    }
    return true;
}

void Exporter::pollWriter()
{
    switch (m_writer->state()) {
    case ExportWriter::State::Running: {
        // GIF: the conversion afterwards gets the last tenth
        const int scale = m_settings.output == ExportSettings::Output::Gif ? 90 : 100;
        emit progress(std::clamp(int(m_writer->progress() * scale), 0, scale - 1));
        return;
    }
    case ExportWriter::State::Failed: {
        const QString message = m_writer->error();
        qWarning("Export: %s", qPrintable(message));
        if (m_writer->smartFailed()) {
            QString error;
            if (smartFallback(&error)) return;
            fail(error);
            return;
        }
        // Hardware encoder (or the x264/x265 extension) could not be opened or failed while encoding: render again with
        // software
        if (!fallbackCodec(m_usedCodec).isEmpty() && m_writer->encoderFailed()) {
            m_writer.reset();
            if (HardwareEncoders::isHardwareCodec(m_usedCodec))
                HardwareEncoders::remember(m_usedCodec, outputSize(), false, tenBitFormat(m_settings.pixFmt)); // not again this session
            QFile::remove(m_path);
            QString error;
            if (fallBackToSoftware(&error)) return;
            fail(error);
            return;
        }
        fail(T("Export fehlgeschlagen: %1").arg(m_target) + " (" + message + ")");
        return;
    }
    case ExportWriter::State::Done: {
        m_ownSpeed = m_writer->ownSpeed();
        for (auto it = m_codeClips.cbegin(); it != m_codeClips.cend(); ++it)
            if (const Picture::CodeScene::Outcome o = Picture::CodeScene::lastFileError(it.key()); !o.ok) {
                const QString line = QStringLiteral("%1 (%2): %3").arg(T("Fehler im Code"), it.value(), o.text());
                qWarning("Export: code clip %d: %s", it.key(), qPrintable(o.text()));
                m_codeNote += (m_codeNote.isEmpty() ? QString() : QStringLiteral("\n")) + line;
            }
        if (const int copied = m_writer->framesCopied(); copied > 0) {
            m_copiedPercent = std::clamp(int(std::lround(copied * 100.0 / std::max(1, m_length))), 1, 100);
            qInfo("Export: smart render copied %d of %d frames", copied, m_length);
            const QString smart = T("Smart Render: %1 % kopiert, %2 % kodiert").arg(m_copiedPercent).arg(100 - m_copiedPercent);
            m_note = m_note.isEmpty() ? smart : m_note + " · " + smart;
            if (copied >= m_length) m_usedCodec = "copy"; // the encoder wrote no frame
        }
        if (!wroteOutput()) {
            fail(T("Export fehlgeschlagen: %1").arg(m_target));
            return;
        }
        cleanup();
        if (m_settings.output == ExportSettings::Output::Gif) {
            convertToGif();
            return;
        }
        succeed();
        return;
    }
    }
}

bool Exporter::smartFallback(QString* error)
{
    qWarning("Export: smart render failed, encoding everything");
    m_writer.reset();
    QFile::remove(m_path);
    m_copy.clear();
    return startWriter(m_usedCodec, error); // the writer takes the sound from the mixer either way
}

void Exporter::poll()
{
    if (m_writer) pollWriter();
}

bool Exporter::wroteOutput() const
{
    if (m_settings.output == ExportSettings::Output::ImageSequence)
        return QFileInfo(QString(m_path).replace("%05d", "00001")).size() > 0;
    return QFileInfo(m_path).size() > 0;
}

void Exporter::convertToGif()
{
    // One palette for the whole clip from the changing parts (stats_mode=diff: moving things get the colors),
    // error diffusion only where pixels change (diff_mode=rectangle: smaller file, no flicker in still areas)
    m_gif = std::make_unique<QProcess>();
    m_gif->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_gif.get(), &QProcess::readyReadStandardOutput, this, [this] {
        // -progress pipe:1 reports "frame=N" lines
        for (const QByteArray& line : m_gif->readAllStandardOutput().split('\n'))
            if (line.startsWith("frame="))
                emit progress(std::clamp(90 + line.mid(6).trimmed().toInt() * 10 / std::max(1, m_length), 90, 99));
    });
    connect(m_gif.get(), &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        finishGif(status == QProcess::NormalExit && code == 0, QString::fromUtf8(m_gif->readAllStandardError()).trimmed());
    });
    connect(m_gif.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) finishGif(false, T("ffmpeg nicht gefunden."));
    });
    ++g_running; // the render cache keeps waiting
    Background::endWithProgram(*m_gif);
    m_gif->start(Bundle::tool("ffmpeg"),
                 {"-hide_banner", "-nostdin", "-nostats", "-loglevel", "error", "-progress", "pipe:1", "-i", m_path, "-vf",
                  "split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither=sierra2_4a:diff_mode=rectangle",
                  "-loop", "0", "-f", "gif", "-y", m_part});
    emit progress(90);
}

void Exporter::finishGif(bool ok, const QString& log)
{
    if (!m_gif) return;
    m_gif->disconnect(this);
    m_gif.release()->deleteLater(); // inside one of its signals
    --g_running;
    if (!ok) {
        if (!log.isEmpty()) qWarning("Export: GIF conversion failed: %s", qPrintable(log));
        fail(T("Export fehlgeschlagen: %1").arg(m_target)
             + (log.isEmpty() ? QString() : " (GIF conversion: " + log.section('\n', -1).trimmed() + ")"));
        return;
    }
    m_usedCodec = "gif"; // what wrote the file (not the intermediate)
    succeed();
}

bool Exporter::writable(const ExportSettings& s, const QString& sampleFormat, QString* why) const
{
    const QString pixFmt = s.videoCodec.isEmpty() ? QString()
                           : HardwareEncoders::isHardwareCodec(s.videoCodec)
                               ? HardwareEncoders::pixelFormat(s.videoCodec, tenBitFormat(s.pixFmt))
                                                                             : s.pixFmt;
    return ExportWriter::supportsOwn(m_path, s.output == ExportSettings::Output::ImageSequence ? "image2" : QString(),
                                     s.videoCodec, pixFmt, s.audioCodec, sampleFormat, why);
}

QSize Exporter::outputSize() const
{
    return m_outSize;
}

double Exporter::outputFps() const
{
    return m_outRate.fps();
}

bool Exporter::runAnalyses(const Timeline& tl, const ExportSettings& s)
{
    if (s.videoCodec.isEmpty()) return false;   // audio only (also transcribe/loudness): no picture to stabilize
    const QVector<Stabilizer::Request> todo = Stabilizer::missing(tl, s.format);
    if (todo.isEmpty()) return false;
    qInfo("Export: stabilization analysis of %lld clip(s) first", qlonglong(todo.size()));
    m_pendingTimeline = tl;
    m_pendingSettings = s;
    m_analysisCancel = std::make_shared<std::atomic<bool>>(false);
    auto cancel = m_analysisCancel;
    auto ok = std::make_shared<bool>(true);
    auto error = std::make_shared<QString>();
    m_analysis = QThread::create([todo, cancel, ok, error] {
        for (const Stabilizer::Request& r : todo) {
            if (Stabilizer::find(r).valid()) continue; // the preview finished it meanwhile
            if (!(*ok = Stabilizer::analyze(r, error.get(), cancel.get()))) return;
        }
    });
    const quint64 run = ++m_threadRun;
    connect(m_analysis, &QThread::finished, this, [this, ok, error, run] {
        if (run != m_threadRun) return; // canceled as it ended: m_analysis is gone (cancel)
        m_analysis->wait();
        delete m_analysis;
        m_analysis = nullptr;
        --g_running;
        if (!*ok) {
            emit finished(false, T("Stabilisieren fehlgeschlagen: %1").arg(*error));
            return;
        }
        m_analysisDone = true;
        const Timeline tl = std::exchange(m_pendingTimeline, Timeline{});
        QString startError;
        if (!start(tl, m_pendingSettings, &startError)) emit finished(false, startError);
    });
    ++g_running; // the render cache waits as during the export itself
    m_analysis->start();
    emit progress(0);
    return true;
}

void Exporter::stopBuild()
{
    // Not left running detached: it would still work while the program ends
    *m_buildCancel = true;
    ++m_threadRun; // its finished() may be queued already
    m_build->disconnect(this);
    m_build->wait();
    delete m_build;
    m_build = nullptr;
    --g_running;
}

void Exporter::cancel()
{
    if (m_build) { // still building the graph
        stopBuild();
        fail(T("Export abgebrochen."));
        return;
    }
    if (m_analysis) { // still analyzing for stabilization
        *m_analysisCancel = true;
        ++m_threadRun; // its finished() may be queued already
        m_analysis->disconnect(this);
        m_analysis->wait();
        delete m_analysis;
        m_analysis = nullptr;
        --g_running;
        m_pendingTimeline = {};
        emit finished(false, T("Export abgebrochen."));
        return;
    }
    if (m_gif) { // GIF conversion: only our own ffmpeg process
        m_gif->disconnect(this);
        m_gif->kill();
        m_gif->waitForFinished(2000);
        m_gif.reset();
        --g_running;
        fail(T("Export abgebrochen."));
        return;
    }
    if (!isRunning()) return;
    fail(T("Export abgebrochen.")); // the half-finished file goes, an older one of the target's name stays
}

void Exporter::succeed()
{
    QString error;
    if (!commitOutput(&error)) {
        fail(error);
        return;
    }
    emit progress(100);
    emit finished(true, T("Export fertig: %1").arg(m_target));
}

bool Exporter::commitOutput(QString* error)
{
    bool ok = true;
    if (m_settings.output == ExportSettings::Output::ImageSequence) {
        // Keep unrelated files in this folder. Stage the old frames before moving the new ones, so a failed move
        // can put the old sequence back. Other schneidi exports to this sequence must not commit at the same time.
        const QDir dir(imageSequenceDir(m_target));
        QLockFile lock(dir.path() + ".schneidi-lock");
        lock.setStaleLockTime(0); // a very long sequence can take more than the default 30 s to commit
        if (!lock.tryLock(0)) {
            if (error) *error = T("Export fehlgeschlagen: Ein anderer Export schreibt gerade %1.").arg(m_target);
            return false;
        }
        const QStringList older = imageSequenceFrames(m_target);
        if (!m_settings.replace && !older.isEmpty()) {
            if (error) *error = T("Export fehlgeschlagen: %1 gibt es inzwischen (ein anderes Rendern?)").arg(older.first());
            return false;
        }
        if (!QDir().mkpath(dir.path())) {
            if (error) *error = T("Export fehlgeschlagen: %1").arg(m_target);
            return false;
        }
        const QDir part(m_part);
        const QStringList names = part.entryList(QDir::Files);
        // A directory bearing a frame's name cannot be replaced. Refuse before touching any older frame.
        for (const QString& name : names)
            if (QFileInfo(dir.filePath(name)).isDir()) {
                if (error) *error = T("Export fehlgeschlagen: %1 ist ein Ordner.").arg(dir.filePath(name));
                return false;
            }
        QTemporaryDir saved(QFileInfo(m_part).dir().filePath(".schneidi-sequence-XXXXXX"));
        if (!saved.isValid()) {
            if (error) *error = T("Export fehlgeschlagen: %1").arg(saved.errorString());
            return false;
        }
        QStringList movedOld, installed;
        const auto restore = [&] {
            bool restored = true;
            for (const QString& name : installed)
                if (!QFile::rename(dir.filePath(name), part.filePath(name))) restored = false;
            for (const QString& name : movedOld)
                if (!QFile::rename(saved.filePath(name), dir.filePath(name))) restored = false;
            // A disk or an outside process may also prevent rollback. Never delete the only remaining old copy.
            if (!restored) saved.setAutoRemove(false);
            if (error) {
                *error = T("Export fehlgeschlagen: %1").arg(m_target);
                if (!restored) *error += T(" Die bisherigen Bilder bleiben zur Wiederherstellung in %1.").arg(saved.path());
            }
            return false;
        };
        for (const QString& old : older) {
            const QString name = QFileInfo(old).fileName();
            if (!QFile::rename(old, saved.filePath(name))) return restore();
            movedOld << name;
        }
        for (const QString& name : names) {
            // rename refuses an existing file even when one appeared after the checks above.
            if (!QFile::rename(part.filePath(name), dir.filePath(name))) return restore();
            installed << name;
        }
    } else if (!m_settings.replace) {
        // Without replacing: QFile::rename never overwrites (atomic on Linux and Windows), so a file another
        // render finished under this name meanwhile stays as it is
        ok = QFile::rename(m_part, m_target);
        if (!ok && QFileInfo::exists(m_target)) {
            if (error) *error = T("Export fehlgeschlagen: %1 gibt es inzwischen (ein anderes Rendern?)").arg(m_target);
            return false;
        }
    } else {
        ok = replaceFile(m_part, m_target);
    }
    if (!ok) {
        if (error) *error = T("Export fehlgeschlagen: %1").arg(m_target);
        return false;
    }
    for (const auto& srt : m_subtitles)
        if (!srt->commit()) {
            if (error) *error = T("Untertiteldatei kann nicht geschrieben werden: %1").arg(srt->fileName());
            return false;
        }
    m_subtitles.clear();
    discardOutput(); // only the intermediates are left (GIF, the empty folder of an image sequence)
    if (m_settings.output != ExportSettings::Output::ImageSequence) removeStaleParts(m_target);
    return true;
}

void Exporter::fail(const QString& message)
{
    cleanup();
    discardOutput();
    emit finished(false, message);
}

void Exporter::discardOutput()
{
    m_subtitles.clear(); // not committed: their temporary files go, existing SRTs stay
    if (!m_part.isEmpty()) {
        if (m_settings.output == ExportSettings::Output::ImageSequence) QDir(m_part).removeRecursively();
        else QFile::remove(m_part);
    }
    if (m_settings.output == ExportSettings::Output::Gif && !m_path.isEmpty()) QFile::remove(m_path); // intermediate
    m_part.clear();
    m_path.clear();
}

void Exporter::cleanup()
{
    if (m_timer.isActive()) --g_running;
    m_timer.stop();
    m_writer.reset(); // stops its threads and render workers, releases every frame before the renderer goes
    m_copy.clear();
    m_renderer.reset();
    m_facts.reset();
    m_mixer.reset();
    Picture::releasePools();
    MemoryRelease::requestRelease(); // the app gives the heap back once nothing renders any more
}
