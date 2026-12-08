// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Hardware video encoders for Deliver (NVIDIA NVENC, VAAPI on Linux, Intel Quick Sync).
// `ffmpeg -encoders` lists them even without a matching graphics card -> every encoder is tested with a real tiny encode (ffmpeg, same options as the export)
// before it is offered or used. Results are cached for the session.

#include "core/RenderJob.h"

#include <QObject>
#include <QPair>
#include <QSize>
#include <QStringList>
#include <QVector>

namespace HardwareEncoders {

// FFmpeg codec of an encoder for a render format ("h264"/"h265"), e.g. h264_nvenc; empty = not for this format.
// Software gives the software codec (softwareCodec).
QString codecName(VideoEncoder e, const QString& format);
// Software video encoder of a render format: the format's own (libx264, libx265, libsvtav1 …) when this FFmpeg has
// it or (x264/x265) the extension's ffmpeg program does (externalProgram), else a free replacement (the GPL-free
// build has no x264/x265): OpenH264 for H.264, kvazaar for H.265, libaom for AV1. Empty = none (and for audio-only
// formats). Order for H.264/H.265 overall (resolve): hardware encoder > x264/x265 > free replacement.
QString softwareCodec(const QString& format);
// The encoder is built into this FFmpeg. SCHNEIDI_IGNORE_BUILTIN="libx264,libx265" pretends it is not (tests, trying
// the extension path with a distribution FFmpeg that has x264).
bool builtIn(const QString& codec);
// Encoders an ffmpeg program lists (`ffmpeg -encoders`), cached per file and modification time once listing worked
QStringList programEncoders(const QString& program);
// x264/x265 through the extension (engine/Extensions, engine/ExternalEncoder): the extension's ffmpeg program when
// `codec` is libx264/libx265, not built in, and that program lists it (asked once per program file). Empty = no.
QString externalProgram(const QString& codec);
// GPL-free replacement of an x264/x265/SVT-AV1 codec that this FFmpeg has (libx264 -> libopenh264); empty = none
QString freeReplacement(const QString& codec);
bool isFreeReplacement(const QString& codec); // libopenh264, libkvazaar
// When `codec` is the free replacement for H.264/H.265: what that means and how to get x264/x265 (the CLI command,
// for people and AI). Empty for every other codec.
QString betterQualityHint(const QString& codec);
// The format's export would run with the free replacement here: no hardware encoder works and x264/x265 are neither
// built in nor installed. Blocks for the hardware probe.
bool needsBetterEncoder(const QString& format);
// The format can be rendered with this FFmpeg: its audio encoder exists, and a software video encoder or (H.264/H.265)
// a hardware one. Does not wait for the hardware probe: until it has run, only software counts.
bool formatAvailable(const QString& format);
// Encoder options of a software codec for a quality (crf as for x264: 18/22/28) where the codec has no "crf" of its
// own (OpenH264, kvazaar); empty for the others (they take crf)
QVector<QPair<QString, QString>> softwareOptions(const QString& codec, int crf, QSize size, double fps);
// ffmpeg arguments for the video encoder of proxy files (short GOP, no B-frames, fast to decode): a hardware H.264
// encoder when `hardwareCodec` is given (h264_nvenc, h264_qsv, h264_vaapi, h264_amf), else x264 or OpenH264 in the
// GPL-free build. size = the proxy's picture (OpenH264's bit rate grows with it), full = the original's size (proxy
// quality "full resolution": a bit more quality, the point is the lighter codec)
QStringList proxyVideoArguments(QSize size = QSize(960, 540), bool full = false, const QString& hardwareCodec = {});
// First working hardware H.264 encoder for proxies (NVENC, Quick Sync, AMF on Windows, VAAPI on Linux), skipping any
// encoder that failed a real proxy encode in this session. Reuses the session hardware probe; empty = use software.
QString proxyHardwareEncoder();
// ffmpeg's -hwaccel to decode the source with while `encoder` (a hardware H.264 encoder) makes the proxy: the card that
// encodes also decodes (Linux: cuda for NVENC, else vaapi; Windows: d3d11va; macOS: videotoolbox). Empty = CPU: a
// software encoder, hardware decoding off (Playback setting, SCHNEIDI_HWDEC=off, the CPU path). SCHNEIDI_HWDEC=<name>
// picks one by hand, as for the preview (a name ffmpeg does not know is ignored like there). Pictures come back to
// memory, so the CPU filters and colors stay the same. Empty for the rest of the session once a hardware-decoded proxy
// failed and the same encoder with CPU decoding worked (markProxyHardwareDecodeBroken).
QString proxyHardwareDecoder(const QString& encoder);
// -hwaccel_device for that decoder: VAAPI's render node, D3D11VA's adapter (the one the preview decodes on), else empty
QString proxyHardwareDecodeDevice(const QString& decoder);
void markProxyHardwareDecodeBroken();
bool isProxyHardwareDecodeBroken();
// Remember for this session that a hardware encoder failed while encoding a proxy (so subsequent proxies skip it)
void markProxyHardwareBroken(const QString& codec);
bool isProxyHardwareBroken(const QString& codec);
bool isHardwareCodec(const QString& codec);
VideoEncoder encoderOfCodec(const QString& codec); // Software for anything that is not a hardware codec

// VAAPI render device (Linux: first /dev/dri/renderD*; other systems: none -> no VAAPI)
QString vaapiDevice();

// Encoder options for a hardware codec (passed to the export writer and to the ffmpeg test the same way).
// crf = quality of the software encoder (18/22/28): mapped to the encoder's own constant quality scale.
QVector<QPair<QString, QString>> codecOptions(const QString& codec, int crf);
// The same for a video bit rate target (export quality "like source", kbit/s): variable bit rate around it with a peak
// of 1.5x and a buffer of 2x (NVENC VBR, VAAPI VBR, Quick Sync VBR)
QVector<QPair<QString, QString>> bitrateOptions(const QString& codec, int kbit);
// A software codec's options for a bit rate target: x264/x265/VP9 average bit rate with the same peak and buffer,
// SVT-AV1 its VBR, OpenH264/kvazaar their bit rate modes
QVector<QPair<QString, QString>> softwareBitrateOptions(const QString& codec, int kbit);
// Pixel format given to the writer ("vaapi" = upload to the VAAPI device)
// tenBit: 10-bit picture (format "h265-10"): P010 (Main10)
QString pixelFormat(const QString& codec, bool tenBit = false);
// ffmpeg arguments for a test encode of a few frames of this size (black picture, output discarded); tenBit: P010
// (Main10: cards without it, e.g. NVIDIA Maxwell, Intel before Kaby Lake, AMD Polaris, fail only this test)
QStringList testArguments(const QString& codec, QSize size, int crf, bool tenBit = false);

// Session cache of test results per codec, size and bit depth (thread-safe); 0 = unknown, 1 = works, -1 = fails.
// 8 and 10 bit are separate: a card without Main10 keeps its 8-bit H.265 encoder.
int cachedResult(const QString& codec, QSize size, bool tenBit = false);
void remember(const QString& codec, QSize size, bool works, bool tenBit = false);
// Test encode (blocking, a fraction of a second; uses the cache)
bool test(const QString& codec, QSize size, int crf = 22, bool tenBit = false);
// The format has a 10-bit picture (h265-10, av1-10)
bool tenBitFormat(const QString& format);

// Which hardware encoders work for a format, in order of preference (NVENC, Quick Sync, VAAPI).
// Blocks until the probe has run (starts it in this thread if it has not started yet).
QVector<VideoEncoder> available(const QString& format);
bool probed();          // probe finished (available() would not block)
void probeInBackground(); // start the probe on a worker thread (no-op when started already)

// Notifies (in the GUI thread) when the background probe has finished
class Notifier : public QObject {
    Q_OBJECT
signals:
    void probed();
};
Notifier* notifier();

// Concrete encoder for a render: wanted = the job's choice. Auto -> first available hardware encoder, else software;
// a hardware encoder that does not work here -> software with a note. Blocks for the probe when needed (Auto or
// a hardware choice).
struct Choice {
    QString codec;    // FFmpeg video codec to use
    // software codec when codec is a hardware one (export falls back to it), the free replacement when codec is
    // x264/x265 of the extension (a separate program that might fail), else empty
    QString fallback;
    QString note;     // shown to the user (e.g. "NVENC not available, rendered with software"), may be empty
};
Choice resolve(VideoEncoder wanted, const QString& format);

// User hint for a failed hardware encoder test from FFmpeg's output, empty when there is nothing the user can do.
// Today: NVENC refused because the NVIDIA driver is older than FFmpeg's NVENC API ("Required: 13.0 Found: 12.2",
// "minimum required Nvidia driver for nvenc is 570.0") -> "NVIDIA driver too old for NVENC … please update".
QString driverHint(const QString& ffmpegOutput);
// Why the probe found an encoder not working (driverHint() of its failed test), empty when unknown or it works
QString unavailableReason(VideoEncoder e);

// For tests: forget all results (the next available() probes again)
void resetForTests();
// For tests: the probe is done and exactly these hardware codecs work (h264_nvenc …)
// ("hevc_nvenc:10" = its 10-bit test works)
void fakeProbeForTests(const QStringList& working, const QString& nvencReason = {});

} // namespace HardwareEncoders
