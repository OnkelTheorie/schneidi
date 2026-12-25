// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/video/Thumbnails.h"
#include "engine/ColorTransform.h"
#include "engine/HdrTone.h"
#include "engine/OpenMedia.h"
#include "engine/video/Reader.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <QScopeGuard>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace Video {

namespace {

// One open video stream with a software decoder, and the scaler for its pictures
struct Source {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVStream* st = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
    SwsContext* sws = nullptr;
    int swsW = 0, swsH = 0, swsOutW = 0, swsOutH = 0, swsFormat = -1;
    int turns = 0;       // quarter turns clockwise to show it upright
    double sar = 1.0;    // pixel aspect of the stored picture
    double startSeconds = 0; // container start time (the ffmpeg command line counts from it)
    int threadType = FF_THREAD_FRAME | FF_THREAD_SLICE;
    QSize lowresBox; // set: the decoder may give a smaller picture (lowres, MJPEG and the like) still covering it

    ~Source()
    {
        sws_freeContext(sws);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
    }

    bool open(const QString& path, int threads, bool keysOnly) { return openInput(path) && openVideo(threads, keysOnly); }

    // The container alone (its header: the duration where it tells it)
    bool openInput(const QString& path)
    {
        const QByteArray file = path.toUtf8();
        return OpenMedia::input(&fmt, file.constData()) >= 0;
    }

    // Seconds from the container (0: unknown)
    double duration() const
    {
        return fmt && fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0 ? double(fmt->duration) / AV_TIME_BASE : 0;
    }

    // After openInput: the stream analysis, the video stream and its decoder
    bool openVideo(int threads, bool keysOnly)
    {
        if (avformat_find_stream_info(fmt, nullptr) < 0) return false;
        // First video stream with a decoder that is no cover picture (as the preview's reader picks it)
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream* s = fmt->streams[i];
            if (!st && s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC)
                && avcodec_find_decoder(s->codecpar->codec_id))
                st = s;
            else
                s->discard = AVDISCARD_ALL; // the demuxer skips the other streams' packets
        }
        if (!st || st->codecpar->width <= 0 || st->codecpar->height <= 0) return false;
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        dec = avcodec_alloc_context3(codec);
        if (!dec || avcodec_parameters_to_context(dec, st->codecpar) < 0) return false;
        dec->pkt_timebase = st->time_base;
        dec->thread_count = threads;
        dec->thread_type = threadType;
        if (codec->max_lowres > 0 && !lowresBox.isEmpty()) {
            int lowres = 0;
            while (lowres < codec->max_lowres && (dec->width >> (lowres + 1)) >= lowresBox.width()
                   && (dec->height >> (lowres + 1)) >= lowresBox.height())
                ++lowres;
            dec->lowres = lowres;
        }
        if (keysOnly) {
            dec->skip_frame = AVDISCARD_NONKEY;
            // A few pixels per block in the end: the deblocking filter changes nothing visible (mean 0.3 of 255 on game
            // recordings), but costs ~10 % of the time
            dec->skip_loop_filter = AVDISCARD_ALL;
            dec->flags2 |= AV_CODEC_FLAG2_FAST;
        }
        if (avcodec_open2(dec, codec, nullptr) < 0) return false;
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        AVRational r = st->sample_aspect_ratio;
        if (r.num <= 0 || r.den <= 0) r = st->codecpar->sample_aspect_ratio;
        if (r.num > 0 && r.den > 0) sar = av_q2d(r);
        // Quarter turns only, as the preview's reader (other angles stay as stored)
        const double theta = streamRotation(st);
        for (int q = 1; q < 4; ++q)
            if (std::abs(theta - 90.0 * q) < 1.0) turns = q;
        if (fmt->start_time != AV_NOPTS_VALUE) startSeconds = double(fmt->start_time) / AV_TIME_BASE;
        return true;
    }

    // NaN without any time stamp (raw streams like .h264)
    double seconds(const AVFrame* f) const
    {
        int64_t ts = f->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) ts = f->pts;
        if (ts == AV_NOPTS_VALUE) return std::nan("");
        return double(ts) * av_q2d(st->time_base) - startSeconds;
    }

    // The decoded frame upright in square pixels, fitted into `box`; pad: centered on black at exactly `box`
    QImage picture(const AVFrame* f, const QSize& box, bool pad, InputColorSpace space = InputColorSpace::Auto)
    {
        if (f->width <= 0 || f->height <= 0 || box.isEmpty()) return {};
        const bool sideways = turns % 2 != 0;
        QSizeF shown(f->width * sar, f->height);
        if (sideways) shown.transpose();
        QSize fit = shown.scaled(QSizeF(box), Qt::KeepAspectRatio).toSize().boundedTo(box).expandedTo({1, 1});
        if (sideways) fit.transpose();
        if (!sws || swsW != f->width || swsH != f->height || swsFormat != f->format || swsOutW != fit.width()
            || swsOutH != fit.height()) {
            sws_freeContext(sws);
            // Bicubic as the ffmpeg command line did (bilinear looked a little softer, at no gain in speed)
            sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), fit.width(), fit.height(), AV_PIX_FMT_RGB32,
                                 SWS_BICUBIC, nullptr, nullptr, nullptr);
            if (!sws) return {};
            swsW = f->width;
            swsH = f->height;
            swsFormat = f->format;
            swsOutW = fit.width();
            swsOutH = fit.height();
            // Colors of the stream; without a statement the size decides (HD: BT.709), as the preview reads it
            int space = SWS_CS_ITU601;
            switch (f->colorspace) {
            case AVCOL_SPC_BT709: space = SWS_CS_ITU709; break;
            case AVCOL_SPC_BT2020_NCL:
            case AVCOL_SPC_BT2020_CL: space = SWS_CS_BT2020; break;
            case AVCOL_SPC_SMPTE240M: space = SWS_CS_SMPTE240M; break;
            case AVCOL_SPC_BT470BG:
            case AVCOL_SPC_SMPTE170M: break;
            // the stream's own size, not the frame's: a lowres decode (MPEG-2, MJPEG) shrinks it below the HD line
            default: space = int64_t(st->codecpar->width) * st->codecpar->height > 750000 ? SWS_CS_ITU709 : SWS_CS_ITU601; break;
            }
            // High-bit RGB may go through YUV inside swscale: both sides must use its default
            // matrix, as Video::toRgba does, or HD thumbnails get a colour cast.
            const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(AVPixelFormat(f->format));
            if (desc && (desc->flags & AV_PIX_FMT_FLAG_RGB)) space = SWS_CS_DEFAULT;
            const bool full = f->color_range == AVCOL_RANGE_JPEG;
            int* inv = nullptr;
            int* table = nullptr;
            int srcRange = 0, dstRange = 0, brightness = 0, contrast = 0, saturation = 0;
            if (sws_getColorspaceDetails(sws, &inv, &srcRange, &table, &dstRange, &brightness, &contrast, &saturation) >= 0)
                sws_setColorspaceDetails(sws, sws_getCoefficients(space), full ? 1 : 0, table, 1, brightness, contrast,
                                         saturation);
        }
        QImage img(fit, QImage::Format_RGB32); // AV_PIX_FMT_RGB32 = native 0xAARRGGBB, like QImage
        uint8_t* dst[4] = {img.bits(), nullptr, nullptr, nullptr};
        int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
        sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
        // Input color space (Auto = HdrTone for HDR phone video) as the preview shows it
        ColorTransform::toRec709Rgba8(space, img.bits(), img.width(), img.height(), 1, true, int(img.bytesPerLine()),
                                      HdrTone::ofFrame(f->color_trc, f->color_primaries, f->colorspace));
        if (turns) img = img.transformed(QTransform().rotate(90.0 * turns)); // y down: clockwise
        if (!pad || img.size() == box) return img;
        QImage out(box, QImage::Format_RGB32);
        out.fill(Qt::black);
        const int x = (box.width() - img.width()) / 2, y = (box.height() - img.height()) / 2;
        for (int row = 0; row < img.height(); ++row)
            std::memcpy(out.scanLine(y + row) + 4 * x, img.constScanLine(row), size_t(img.width()) * 4);
        return out;
    }
};

// keyPackets: only the packets marked as key frames reach the decoder (it is set to skip all other frames anyway, but
// would still parse them)
int keyFramePass(const QString& path, const KeyFrameOptions& options, bool keyPackets, bool& sawKeys,
                 const std::function<bool(double, const QImage&)>& onPicture)
{
    Source src;
    if (!src.open(path, options.threads, true)) return -1;
    if (options.from > 0) { // goes on where an earlier pass stopped (from the start if the file cannot seek)
        const int64_t target = int64_t(std::floor((options.from + src.startSeconds) / av_q2d(src.st->time_base)));
        av_seek_frame(src.fmt, src.st->index, target, AVSEEK_FLAG_BACKWARD);
    }
    int count = 0;
    int r = 0; // the last av_read_frame
    bool stop = false;
    auto drain = [&] {
        while (!stop && avcodec_receive_frame(src.dec, src.frame) >= 0) {
            const QImage img = src.picture(src.frame, options.box, true, options.inputColorSpace);
            double t = src.seconds(src.frame);
            if (std::isnan(t)) t = 0;
            av_frame_unref(src.frame);
            if (img.isNull()) continue;
            ++count;
            if (!onPicture(t, img)) stop = true;
        }
    };
    while (!stop && (r = av_read_frame(src.fmt, src.pkt)) >= 0) {
        const bool key = src.pkt->flags & AV_PKT_FLAG_KEY;
        if (src.pkt->stream_index == src.st->index && (key || !keyPackets)) {
            sawKeys = sawKeys || key;
            // EAGAIN: take pictures out first, then the packet fits
            while (avcodec_send_packet(src.dec, src.pkt) == AVERROR(EAGAIN) && !stop) drain();
            drain();
        }
        av_packet_unref(src.pkt);
    }
    if (!stop) {
        avcodec_send_packet(src.dec, nullptr);
        drain();
    }
    // Some demuxers report a failed read as the end of the file: the I/O keeps its error. Junk at the end stays junk.
    if (options.complete)
        *options.complete = !stop && (r == AVERROR_EOF || r == AVERROR_INVALIDDATA) && !(src.fmt->pb && src.fmt->pb->error < 0);
    return count;
}

} // namespace

int keyFrames(const QString& path, const KeyFrameOptions& options, const std::function<bool(double, const QImage&)>& onPicture)
{
    bool sawKeys = false;
    const int count = keyFramePass(path, options, true, sawKeys, onPicture);
    // A container that marks no packet as a key frame: all packets to the decoder, which still skips the other frames
    if (count == 0 && !sawKeys) return keyFramePass(path, options, false, sawKeys, onPicture);
    return count;
}

int keyFramesAt(const QString& path, const std::function<std::vector<double>(double duration)>& spots,
                const KeyFrameOptions& options, const std::function<bool(double, const QImage&)>& onPicture)
{
    Source src;
    // One picture at a time: frame threads would only add their start-up; slices still decode in parallel
    src.threadType = FF_THREAD_SLICE;
    if (!src.openInput(path)) return -1;
    std::vector<double> at;
    const bool known = src.duration() > 0; // from the header: a short file is not analysed at all
    if (known) {
        at = spots(src.duration());
        if (at.empty()) return 0;
    }
    if (!src.openVideo(options.threads, true)) return -1;
    if (!known) {
        at = spots(src.duration());
        if (at.empty()) return 0;
    }
    // Only the one key packet reaches the decoder: nothing to skip, both fields of a field-coded key frame decode
    src.dec->skip_frame = AVDISCARD_DEFAULT;
    const double tb = av_q2d(src.st->time_base);
    int64_t last = AV_NOPTS_VALUE;
    int count = 0;
    bool stop = false;
    for (const double spot : at) {
        const int64_t target = int64_t(std::floor((std::max(0.0, spot) + src.startSeconds) / tb));
        if (av_seek_frame(src.fmt, src.st->index, target, AVSEEK_FLAG_BACKWARD) < 0) continue;
        // The first key packet from where the seek landed (packets only)
        bool found = false;
        for (int n = 0; n < 1000 && !found && av_read_frame(src.fmt, src.pkt) >= 0; ++n) {
            found = src.pkt->stream_index == src.st->index && (src.pkt->flags & AV_PKT_FLAG_KEY);
            if (!found) av_packet_unref(src.pkt);
        }
        if (!found) continue;
        const int64_t ts = src.pkt->pts != AV_NOPTS_VALUE ? src.pkt->pts : src.pkt->dts;
        if (ts != AV_NOPTS_VALUE && ts == last) { // the same key frame as the spot before
            av_packet_unref(src.pkt);
            continue;
        }
        last = ts;
        QImage img;
        double t = std::nan("");
        if (avcodec_send_packet(src.dec, src.pkt) >= 0) {
            avcodec_send_packet(src.dec, nullptr); // the picture out now
            if (avcodec_receive_frame(src.dec, src.frame) >= 0) {
                img = src.picture(src.frame, options.box, true, options.inputColorSpace);
                t = src.seconds(src.frame);
                av_frame_unref(src.frame);
            }
        }
        av_packet_unref(src.pkt);
        avcodec_flush_buffers(src.dec); // ready for the next packet
        if (img.isNull()) continue;
        if (std::isnan(t)) t = ts != AV_NOPTS_VALUE ? double(ts) * tb - src.startSeconds : 0;
        ++count;
        if (!onPicture(t, img)) {
            stop = true;
            break;
        }
    }
    if (options.complete) *options.complete = !stop && !(src.fmt->pb && src.fmt->pb->error < 0);
    return count;
}

namespace {

QImage stillOnce(const QString& path, double seconds, const QSize& box, bool* opened, InputColorSpace space)
{
    Source src;
    *opened = src.open(path, 2, false);
    if (!*opened) return {};
    if (src.fmt->duration != AV_NOPTS_VALUE && double(src.fmt->duration) / AV_TIME_BASE <= seconds) seconds = 0;
    const double tb = av_q2d(src.st->time_base);
    if (seconds > 0) {
        const int64_t target = int64_t(std::floor((seconds + src.startSeconds) / tb));
        if (av_seek_frame(src.fmt, src.st->index, target, AVSEEK_FLAG_BACKWARD) >= 0) avcodec_flush_buffers(src.dec);
    }
    QImage first;
    bool done = false;
    auto drain = [&] {
        while (!done && avcodec_receive_frame(src.dec, src.frame) >= 0) {
            // without a time stamp the first picture (it never got "there": the whole file was decoded)
            const double t = src.seconds(src.frame);
            const bool there = std::isnan(t) || t >= seconds - 1e-6;
            if (there || first.isNull()) {
                const QImage img = src.picture(src.frame, box, false, space);
                if (there && !img.isNull()) {
                    first = img;
                    done = true;
                } else if (first.isNull()) {
                    first = img; // shown if nothing comes at or after `seconds`
                }
            }
            av_frame_unref(src.frame);
        }
    };
    while (!done && av_read_frame(src.fmt, src.pkt) >= 0) {
        if (src.pkt->stream_index == src.st->index) {
            while (avcodec_send_packet(src.dec, src.pkt) == AVERROR(EAGAIN) && !done) drain();
            drain();
        }
        av_packet_unref(src.pkt);
    }
    if (!done) {
        avcodec_send_packet(src.dec, nullptr);
        drain();
    }
    return first;
}

} // namespace

QImage stillAt(const QString& path, double seconds, const QSize& box, InputColorSpace space)
{
    bool opened = false;
    const QImage img = stillOnce(path, seconds, box, &opened, space);
    // Nothing after the seek (a raw stream without time stamps such as .h264: it lands anywhere): the first picture
    if (img.isNull() && opened && seconds > 0) return stillOnce(path, 0, box, &opened, space);
    return img;
}

QImage thumbnailAt(const QString& path, double seconds, const QSize& box, InputColorSpace space)
{
    QImage img;
    double at = 0; // time of the picture found
    {
        Source src;
        // One picture: frame threads would only add their start-up; slices/tiles/wavefronts still decode in parallel
        src.threadType = FF_THREAD_SLICE;
        // At least twice the box (turned pictures fill it the other way round): a quarter size of a field-coded MPEG-2
        // picture lost too much
        src.lowresBox = box.expandedTo(box.transposed()) * 2;
        if (!src.open(path, 2, true)) return {};
        // Only the one key packet reaches the decoder: nothing to skip, and both fields of a field-coded key frame in
        // that packet decode (skipping non-key frames would drop a P second field)
        src.dec->skip_frame = AVDISCARD_DEFAULT;
        if (src.fmt->duration != AV_NOPTS_VALUE && double(src.fmt->duration) / AV_TIME_BASE <= seconds) seconds = 0;
        const double tb = av_q2d(src.st->time_base);
        // The first key packet at or after `seconds` within 5 s of stream (or 64 MB: a stream without key frame marks)
        // from where the demuxer is; a key packet before `seconds` stands in. Packets only, nothing decoded
        AVPacket* key = av_packet_alloc();
        const auto freeKey = qScopeGuard([&] { av_packet_free(&key); });
        bool found = false;
        const auto scan = [&] {
            int64_t first = AV_NOPTS_VALUE, bytes = 0;
            while (av_read_frame(src.fmt, src.pkt) >= 0) {
                if (src.pkt->stream_index != src.st->index) {
                    av_packet_unref(src.pkt);
                    continue;
                }
                bytes += src.pkt->size;
                const int64_t ts = src.pkt->pts != AV_NOPTS_VALUE ? src.pkt->pts : src.pkt->dts;
                if (first == AV_NOPTS_VALUE) first = ts;
                const bool there = ts == AV_NOPTS_VALUE || double(ts) * tb - src.startSeconds >= seconds - 1e-3;
                if (src.pkt->flags & AV_PKT_FLAG_KEY) {
                    av_packet_unref(key);
                    av_packet_move_ref(key, src.pkt);
                    found = true;
                    if (there) return true;
                } else {
                    av_packet_unref(src.pkt);
                }
                if (bytes > (64 << 20) || (ts != AV_NOPTS_VALUE && first != AV_NOPTS_VALUE && double(ts - first) * tb > 5.0))
                    break;
            }
            return false;
        };
        bool there = false;
        if (seconds > 0) {
            // The key frame at or after `seconds`: the one before is often the very first picture (black in a fade-in,
            // a recorder's first frame). First from the key frame before it on (the next one if it is near: exact also
            // where a forward seek overshoots, MPEG-TS), else a seek to the next one (a long group, by the index)
            const int64_t target = int64_t(std::floor((seconds + src.startSeconds) / tb));
            av_seek_frame(src.fmt, src.st->index, target, AVSEEK_FLAG_BACKWARD); // fails on raw streams: the start
            there = scan();
            if (!there && avformat_seek_file(src.fmt, src.st->index, target, target, INT64_MAX, 0) >= 0) {
                AVPacket* before = av_packet_clone(key);
                const bool had = found;
                found = false;
                there = scan() && found;
                if (!there && had) { // nothing after it after all: the one before
                    av_packet_unref(key);
                    if (before) av_packet_move_ref(key, before);
                    found = true;
                }
                av_packet_free(&before);
            }
        } else {
            there = scan();
        }
        if (found && avcodec_send_packet(src.dec, key) >= 0) {
            avcodec_send_packet(src.dec, nullptr); // the picture out now, without waiting for the ones after it
            if (avcodec_receive_frame(src.dec, src.frame) >= 0) {
                img = src.picture(src.frame, box, false, space);
                at = src.seconds(src.frame);
                av_frame_unref(src.frame);
            }
        }
    }
    // A dark key frame before `seconds` (the black start of a fade-in, no key frame after it): the exact picture there
    if (!img.isNull() && seconds > 0 && !std::isnan(at) && at < seconds - 1e-3) {
        double sum = 0;
        for (int y = 0; y < img.height(); ++y) {
            const QRgb* p = reinterpret_cast<const QRgb*>(img.constScanLine(y));
            for (int x = 0; x < img.width(); ++x) sum += qGray(p[x]);
        }
        if (sum < 24.0 * img.width() * img.height()) img = {};
    }
    // No key frame that decodes alone (a stream without key frame marks, intra refresh): the exact way
    return img.isNull() ? stillAt(path, seconds, box, space) : img;
}

int fixedPictures(const QString& path, const std::vector<double>& at, int minKeys, int maxDecode,
                  const std::function<bool(const AVFrame*, int turns)>& onFrame)
{
    auto src = std::make_unique<Source>();
    if (!src->open(path, 0, false)) return -1;
    AVFrame* last = av_frame_alloc(); // the picture a decodeTo() got to
    std::vector<AVPacket*> keyPackets; // pass 1's key frame packets, one per different key frame
    const auto cleanup = qScopeGuard([&] {
        av_frame_free(&last);
        for (AVPacket*& k : keyPackets) av_packet_free(&k);
    });
    const double tb = av_q2d(src->st->time_base);
    const double duration =
        src->fmt->duration != AV_NOPTS_VALUE && src->fmt->duration > 0 ? double(src->fmt->duration) / AV_TIME_BASE : 0;
    const AVRational rate = av_guess_frame_rate(src->fmt, src->st, nullptr);
    const double fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0;
    bool eof = false;
    bool held = false; // src->pkt was read but the decoder had no room for it yet: sent first on the next decodeTo()
    const auto reset = [&] {
        if (held) av_packet_unref(src->pkt);
        held = false;
        eof = false;
        av_frame_unref(last);
    };
    // Decodes on from where the demuxer and the decoder are, until a picture at `seconds` or later (or `limit`
    // pictures, or 4 x limit packets read (at least 256: a decoder that gives nothing), or the end of the stream); false
    // if no picture came at all. The picture stays in `last`.
    const auto decodeTo = [&](double seconds, int limit) {
        int n = 0, packets = 0;
        const int maxPackets = std::max(256, 4 * limit);
        const auto take = [&] {
            while (avcodec_receive_frame(src->dec, src->frame) >= 0) {
                av_frame_unref(last);
                av_frame_move_ref(last, src->frame);
                ++n;
                const double t = src->seconds(last);
                if (std::isnan(t) || t >= seconds - 1e-6 || n >= limit) return true;
            }
            return false;
        };
        if (take()) return true;
        while (!eof && packets < maxPackets) {
            if (!held) {
                if (av_read_frame(src->fmt, src->pkt) < 0) {
                    eof = true;
                    avcodec_send_packet(src->dec, nullptr);
                    break;
                }
                if (src->pkt->stream_index != src->st->index) {
                    av_packet_unref(src->pkt);
                    continue;
                }
                ++packets;
            }
            held = false;
            if (avcodec_send_packet(src->dec, src->pkt) == AVERROR(EAGAIN)) {
                held = true; // no room: pictures out first, the packet goes in on the next round
                if (take()) return true;
                continue;
            }
            av_packet_unref(src->pkt);
            if (take()) return true;
        }
        take();
        return n > 0 || last->data[0] != nullptr;
    };
    // From the start of the file again (a new demuxer and decoder)
    const auto restart = [&]() {
        reset();
        src = std::make_unique<Source>();
        return src->open(path, 0, false);
    };
    // The first picture only: a single picture, a file without a duration, or nothing came at the spots
    const auto first = [&]() -> int {
        if (!restart()) return -1;
        if (!decodeTo(-1e300, 1)) return 0;
        onFrame(last, src->turns);
        return 1;
    };
    if (at.empty() || duration <= 0 || src->st->nb_frames == 1 || (fps > 0 && duration * fps < 1.5)) return first();

    const auto target = [&](double fraction) {
        return int64_t(std::floor((std::clamp(fraction, 0.0, 1.0) * duration + src->startSeconds) / tb));
    };
    // Seek back from `ts`: the time stamp of the key frame packet it lands on (kept in src->pkt), AV_NOPTS_VALUE if
    // none follows within 1000 packets (a stream whose key frames are further apart than that, an MPEG-TS seeking by
    // bytes into its only group)
    const auto keyAt = [&](int64_t ts) -> int64_t {
        reset();
        if (av_seek_frame(src->fmt, src->st->index, ts, AVSEEK_FLAG_BACKWARD) < 0) return AV_NOPTS_VALUE;
        for (int n = 0; n < 1000 && av_read_frame(src->fmt, src->pkt) >= 0; ++n) {
            if (src->pkt->stream_index == src->st->index && (src->pkt->flags & AV_PKT_FLAG_KEY)) {
                const int64_t key = src->pkt->pts != AV_NOPTS_VALUE ? src->pkt->pts : src->pkt->dts;
                if (key != AV_NOPTS_VALUE) return key;
            }
            av_packet_unref(src->pkt);
        }
        return AV_NOPTS_VALUE;
    };
    // Which key frame answers each spot (packets only, nothing decoded); each different one's packet is kept. Not
    // sought again later: a seek to a key frame's own time stamp may land elsewhere (MPEG-TS with B-frames: the next
    // group)
    std::vector<int64_t> keys, unique;
    for (const double f : at) {
        const int64_t key = keyAt(target(f));
        keys.push_back(key);
        if (key != AV_NOPTS_VALUE && std::find(unique.begin(), unique.end(), key) == unique.end()) {
            unique.push_back(key);
            keyPackets.push_back(av_packet_clone(src->pkt));
        }
        av_packet_unref(src->pkt);
    }
    int count = 0;
    if (int(unique.size()) >= std::max(1, minKeys)) {
        // One packet per key frame: decoded alone, then the decoder is emptied for the next one
        for (AVPacket* k : keyPackets) {
            if (!k) continue;
            avcodec_send_packet(src->dec, k);
            avcodec_send_packet(src->dec, nullptr);
            const bool got = avcodec_receive_frame(src->dec, src->frame) >= 0;
            avcodec_flush_buffers(src->dec);
            if (!got) continue;
            ++count;
            const bool more = onFrame(src->frame, src->turns);
            av_frame_unref(src->frame);
            if (!more) return count;
        }
    } else {
        // Exact pictures: from the key frame before each spot, or on from the last spot within the same key frame's
        // group; a spot without a key frame found before it (a single group in a file that seeks by bytes) is decoded
        // from the start of the file. Pictures no other one refers to are skipped (B-frames: a spot gets the next
        // picture that is decoded), and so is the deblocking filter (a few pixels per block, nothing an analysis of
        // small pictures sees): about half the time
        const auto fast = [&] {
            src->dec->skip_frame = AVDISCARD_NONREF;
            src->dec->skip_loop_filter = AVDISCARD_ALL;
        };
        fast();
        constexpr int64_t kStart = INT64_MIN; // the group decoded from the start of the file
        // No group yet: its own state (kStart and AV_NOPTS_VALUE are the same number, INT64_MIN - a first spot without a
        // key frame took the decoder where the key frame search had left the file, often at its end)
        bool started = false;
        int64_t group = AV_NOPTS_VALUE, given = AV_NOPTS_VALUE;
        double reached = 0;
        for (size_t i = 0; i < at.size(); ++i) {
            const double seconds = std::clamp(at[i], 0.0, 1.0) * duration;
            const int64_t want = keys[i] == AV_NOPTS_VALUE ? kStart : keys[i];
            if (!started || want != group || reached > seconds || eof) {
                if (want == kStart) {
                    if (!restart()) return count;
                    fast();
                } else {
                    reset();
                    if (av_seek_frame(src->fmt, src->st->index, target(at[i]), AVSEEK_FLAG_BACKWARD) < 0) continue;
                    avcodec_flush_buffers(src->dec);
                }
                group = want;
                started = true;
            }
            if (!decodeTo(seconds, std::max(1, maxDecode))) continue;
            reached = src->seconds(last);
            if (std::isnan(reached)) reached = seconds;
            const int64_t ts = last->best_effort_timestamp != AV_NOPTS_VALUE ? last->best_effort_timestamp : last->pts;
            if (ts != AV_NOPTS_VALUE && ts == given) continue; // the same picture again (past the end)
            given = ts;
            ++count;
            if (!onFrame(last, src->turns)) return count;
        }
    }
    return count > 0 ? count : first();
}

} // namespace Video
