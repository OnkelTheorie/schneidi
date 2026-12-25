// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Export writer: the pictures come from Picture::Renderer, rendered by worker threads of the writer (several frames
// at once, at most a few frames ahead of the encoder) and converted to the encoder's YUV right there
// (OutputColor::fromRgba, into a pooled AVFrame: no further copy). The sound comes from Audio::Mixer in frame order
// (the samples of each output frame on an exact grid). One thread fetches finished frames in order (picture and
// sound), another encodes (libavcodec) and muxes (libavformat). Writes video files, GIF intermediates, image
// sequences (muxer "image2"), audio only, VAAPI (upload to the card) and QSV. Option names are AVOptions, also with
// the "v"/"a" prefix like "vprofile" (the export formats' names). A different output frame rate shows timeline frame
// from + round(k * timelineFps / outputFps) at output frame k; a repeated timeline frame is rendered once.
//
// Smart render (Settings::copy, engine/SmartRender): where the output shows a file as it is, whole GOPs (key frame
// to key frame) of the file are copied instead of encoded, if the file fits (same codec H.264/H.265 as the encoder,
// size, frame rate, 4:2:0 format, color, progressive). The stretch from a cut to the next key frame and everything
// with effects is encoded, piece by piece, each piece starting with a key frame (closed, no B-frames). All pictures go
// into one stream: parameter sets in-band before every key frame (Annex B, the muxer packs them), decode times
// = packet number - kDelay, so copied GOPs with B-frames (reordered up to kDelay frames) fit. The sound comes from the
// mixer (always encoded). Problems with one GOP only mean encoding it; problems with the whole stream
// end the export with smartFailed() (the Exporter renders again without).

#include "engine/ExportHints.h"
#include "core/Chapters.h"
#include "core/ColorSpace.h"
#include "core/ProjectFormat.h"
#include "core/Subtitles.h"
#include "engine/SmartRender.h"

#include <QByteArray>
#include <QPair>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>
#include <memory>
#include <vector>

namespace Picture {
class Renderer;
}
namespace Audio {
class Mixer;
}

class ExportWriter {
public:
    using Options = QVector<QPair<QByteArray, QByteArray>>;
    struct Settings {
        QString path;
        QString videoCodec;    // FFmpeg encoder
        QString pixFmt;        // pixel format of the encoder (FFmpeg name)
        Options videoOptions;  // AVOptions of the encoder ("crf", "vprofile" …)
        QString audioCodec;    // empty = no sound
        QString sampleFormat;  // sample format of the audio encoder (FFmpeg name)
        int audioBitrateK = 0; // 0 = codec default
        int audioRate = 48000, audioChannels = 2;
        // HDR passed through (Exporter: HDR sources shown as they are, a 10-bit format) or converted output color:
        // transfer tag (AVColorTransferCharacteristic: 16 PQ, 18 HLG; 0 = the colour standard's), optional Rec.709 ->
        // Rec.2020/HLG/PQ conversion in OutputColor, and source mastering display / content light metadata (empty = none)
        OutputColorSpace outputColor = OutputColorSpace::Auto;
        int colorTransfer = 0;
        QByteArray masteringDisplay, contentLight;
        // Separate audio tracks (Audio::Mixer::Options::tapTracks): the stream titles - the mix's, then one per stem
        QString mixName;
        QStringList stemNames;
        bool fastStart = false; // MP4/MOV: index at the front ("movflags=+faststart")
        int threads = 0;        // encoder threads; 0 = FFmpeg decides
        int length = 0; // frames to write
        // Smart render: output frames that show a file as it is (sorted, engine/SmartRender). Empty = encode everything.
        QVector<SmartRender::Span> copy;
        int maxBitrateK = 0; // smart render: a GOP above the export's bit rate cap (kbit/s) is encoded; 0 = no cap
        // Muxer by name (image sequences: "image2"); empty = from the file name
        QString muxer;
        QString hwDevice; // VAAPI encoder: the render device (/dev/dri/renderD128)
        bool tenBit = false; // VAAPI encoder: 10-bit pictures (P010 uploaded, Main10)
        // Text streams (times from the file start): MP4/MOV mov_text, MKV SubRip, WebM WebVTT; other containers
        // get none
        QVector<Subtitles::TextTrack> subtitles;
        // Chapters (times from the file start): MP4/MOV/M4A as Nero chapters plus a QuickTime chapter track, MKV/WebM
        // as Matroska chapters (what FFmpeg's muxers write); other containers get none
        QVector<Chapters::Chapter> chapters;
        // x264/x265 of the extension: its ffmpeg program encodes the video (engine/ExternalEncoder; no smart render)
        QString externalProgram;
        // Own H.264 encoder (videoCodec kOwnH264): output frames that start with a key frame (hard cuts of the
        // timeline; sorted). The encoder also finds scene changes itself.
        QVector<int> keyframes;
        // Own H.264 encoder: what the timeline knows about the pictures (Exporter::encodeHints, engine/ExportHints.h),
        // sorted, not overlapping. Empty = no hints. Option "hints" = 0 switches them off.
        QVector<ExportHintSpan> hints;
    };
    // schneidi's own H.264 encoder (engine/encoder/h264, experimental): not an FFmpeg encoder, written by the writer
    // itself (Annex B packets into the muxer, parameter sets as the stream's extradata). 8-bit 4:2:0 only, with
    // B-frames (adaptive runs, the encoder's default count). Options: "qp" (fixed quantizer), "bitrate" (kbit/s cap: a
    // first pass analyses every picture and predicts the size at "qp"; below the cap the QP stays, else the second pass
    // aims at the cap), "lookahead" (pictures, low memory), "bframes" (most B pictures in a run, 0 = none),
    // "speed" (1 = the encoder's fast stage: fewer searches in B pictures for a slightly larger file; 0 = default),
    // "hints" (0 = the encoder does not get what the timeline knows, Settings::hints; default 1)
    static constexpr const char* kOwnH264 = "s264";
    // ("h264_own": its name up to 0.23, still in saved render settings)
    static bool isOwnH264(const QString& codec)
    {
        return codec == QLatin1String(kOwnH264) || codec == QLatin1String("h264_own");
    }
    // The own encoder's fixed QP for an x264-like CRF (the export's quality levels)
    static int ownH264Qp(int crf);
    // Why the own encoder cannot write pictures of this size at this frame rate (empty = it can): smaller than
    // kOwnMinSide on a side, or above the highest H.264 level (6.2: more than 8K, 8K over 120 fps). The writer refuses
    // those itself; a bit rate cap above 6.2's is refused once the first pass has decided on two passes.
    static constexpr int kOwnMinSide = 32;
    static QString ownSizeProblem(QSize size, double fps);
    // Picture engine and audio mixer
    struct Own {
        std::shared_ptr<Picture::Renderer> renderer; // nullptr = audio only
        // nullptr = no sound; tapped tracks (Mixer::tapCount() > 0) write one extra sound stream each after the mix
        std::shared_ptr<Audio::Mixer> mixer;
        QSize size;              // output size (even)
        FrameRate rate;          // output frame rate
        FrameRate timelineRate;  // frame rate of the timeline (differs: frame rate conversion)
        int colorspace = 709;    // matrix and tags of the file
        int64_t from = 0;        // timeline frame of output frame 0
        int audioBits = 0;       // integer sample formats: rounded to this many bits (0 = the full format)
        int parallel = 1;        // frames rendered at once
        // Smart render: what the files are, as far as the caller knows it already; nullptr = the writer finds out
        std::shared_ptr<Video::SourceFactsCache> facts;
    };
    // Can the writer write this? videoCodec empty = audio only, pixFmt "vaapi" = upload to the card. why: what does not
    // fit, for the user ("the .webm container cannot hold libx264 video"). libx264/libx265 count also when only the
    // extension has them (the caller decides that, HardwareEncoders::externalProgram).
    static bool supportsOwn(const QString& path, const QString& muxer, const QString& videoCodec, const QString& pixFmt,
                            const QString& audioCodec, const QString& sampleFormat, QString* why = nullptr);
    // Does the container of `path` (by its extension, or `muxer`) take these encoders' streams? Empty = none of that kind
    static bool containerTakes(const QString& path, const QString& muxer, const QString& videoCodec,
                               const QString& audioCodec, QString* why = nullptr);
    // As containerTakes, but only where FFmpeg knows it: the muxer lists the codec, or it is its default codec (a
    // muxer that does not say - ogg, flac - counts as no). For suggesting and accepting file extensions.
    // soundOnly: and the container is one for sound (no video by default: .aac yes, .mp4 no)
    static bool containerSurelyTakes(const QString& path, const QString& videoCodec, const QString& audioCodec,
                                     bool soundOnly = false);
    // Does the audio encoder write `channels` (1, 2, 6, 8) with the mix's channel mapping (core/ChannelLayout.h:
    // FFmpeg's "5.1" with the back pair - or "5.1(side)", AC-3's name of the same surround pair - and "7.1")? An
    // encoder that only has another layout of that many channels (ALAC's 7.1 is "7.1(wide)": front-centre pair in
    // place of the side pair) does not count. Encoders without a layout list (PCM, FLAC) take any count.
    static bool writesChannels(const QString& audioCodec, int channels);

    // Smart render (s.copy): the mixer delivers the sound of every output frame
    ExportWriter(const Settings& s, Own own);
    ~ExportWriter(); // cancels when still running
    void start();
    // Stops the threads and the render workers and waits; the file stays as it is (the caller removes it)
    void cancel();

    enum class State { Running, Done, Failed };
    State state() const;
    // The video encoder could not be opened or failed while encoding (hardware encoder: render again with software)
    bool encoderFailed() const;
    // The own encoder's speed stage it was configured with (option "speed"); -1 = not the own encoder
    int ownSpeed() const;
    QString error() const;
    int framesWritten() const;
    // Share of the work done, 0..1: framesWritten() / length, with the own encoder's two passes the first pass
    // (rendering and analysing only) counts as a small part
    double progress() const;
    int framesCopied() const; // smart render: of framesWritten()
    // Smart render failed as a whole (e.g. the muxer refused the stream): render again without
    bool smartFailed() const;
    // Tests only: no memory for the sound encoder's frames (true until switched off again)
    static void failSoundBufferForTests(bool on);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
