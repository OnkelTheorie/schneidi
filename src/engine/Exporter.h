// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "engine/ExportHints.h"
#include "engine/HdrTone.h"
#include "core/Chapters.h"
#include "core/ProjectFormat.h"
#include "core/Subtitles.h"
#include "core/Types.h"
#include "engine/SmartRender.h"
#include "engine/picture/Renderer.h"

#include <QByteArray>
#include <QHash>
#include <QPair>
#include <QVector>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace Audio {
class Mixer;
}
namespace Video {
class SourceFactsCache;
}
class ExportWriter;
class QSaveFile;
class QThread;

struct ExportSettings {
    QString path;
    ProjectFormat format; // project settings (frame rate, reference size for pixel values in the edit)
    QSize size;           // output size; empty = timeline resolution
    QString videoCodec = "libx264"; // empty = audio only (no video stream)
    // videoCodec is a hardware encoder (h264_nvenc …): software codec to use when it does not work (empty = none).
    // A hardware encoder that cannot be opened (or fails while encoding) falls back to it by itself.
    QString softwareCodec;
    QString encoderNote; // note from choosing the encoder (e.g. not available here), reported with the result
    QString audioCodec = "aac"; // empty = no sound (GIF, image sequence)
    QString pixFmt = "yuv420p";
    // File: path is the file. Gif: renders a lossless intermediate (videoCodec/pixFmt, e.g. PNG in MOV) into the temp
    // folder, then ffmpeg turns it into path with its own palette. ImageSequence: path "…/name.png" writes
    // "…/name/name_00001.png" … (imageSequencePattern in core/RenderJob.h)
    enum class Output { File, Gif, ImageSequence };
    Output output = Output::File;
    QStringList codecOptions; // further encoder options "key=value" (ProRes/DNxHR profile, VP9 speed …)
    int crf = 20;             // quality: smaller = better
    int maxBitrateK = 0;      // video bit rate cap (kbit/s), 0 = none
    // Quality "like source" (RenderSettings::kQualitySource): start() aims the video at the bit rate of the media the
    // range shows (core/SourceBitrate, targetBitrateK()); unknown = crf ("High") and a note saying so
    bool sourceQuality = false;
    // A video bit rate to aim at (kbit/s) for a file size (core/TargetSize: `render` max_mb, Deliver's size limit): an
    // average rate per encoder instead of a constant quality, before sourceQuality and maxBitrateK; 0 = none
    int targetBitrateK = 0;
    QString preset = "medium"; // speed vs. file size
    int audioBitrateK = 192;
    QString audioSampleFormat; // empty = codec default (Apple Lossless: s16p/s32p for 16/24 bit)
    // 0 = 48 kHz and the mix's channels (Timeline::audioChannels: stereo, 5.1, 7.1; speech to text wants 16 kHz mono).
    // More channels than the encoder writes (MP3 and 5.1): the stereo downmix, said in note().
    int audioRate = 0, audioChannels = 0;
    FrameRate rate{0, 1};      // frame rate of the file; num 0 = like the timeline (format.rate)
    bool burnSubtitles = false; // burn the visible subtitle track into the image
    // Additionally write the visible subtitle track as SRT here, the other tracks with entries next to it
    // (Subtitles::srtFiles); empty = not
    QString subtitlePath;
    // Every subtitle track with entries as a text stream in the file (plain text; ExportWriter picks the codec by the
    // container: mov_text, SubRip or WebVTT; none in other containers)
    bool embedSubtitles = false;
    // Chapters from the timeline's named markers (core/Chapters.h) as the file's chapter metadata (MP4/MOV/MKV/WebM;
    // other containers get none), shifted to the range; chaptersPath: also YouTube's text list there (written with
    // the file, like the SRT). chapters() tells what was written.
    bool chapters = false;
    QString chaptersPath;
    // Separate audio tracks: after the mix (the default stream, what players play) every audio track with clips as a
    // stream of its own, named like the track, with its fader, pan, EQ, compressor and clip effects but without the
    // master fader and limiter - to mix again later without rendering again. Its mute and solo do not count there.
    // Only in containers that hold several sound streams (takesSeparateAudio) and with at least two such tracks.
    bool separateAudioTracks = false;
    // HDR passed through (hdrPassThrough: every file picture of the range is an HDR source shown as it is, "HDR als
    // SDR" off): with a 10-bit format the file is tagged BT.2020 + PQ/HLG and gets the mastering display and content
    // light metadata of hdrSource (one of those files); an 8-bit format stays tagged SDR and the note says so.
    // Titles and graphics on top are written as they are drawn (SDR white = the HDR signal's peak).
    HdrTone::Transfer hdr = HdrTone::Transfer::None;
    QString hdrSource;
    // Output color space (core/ColorSpace.h, 0.29 C4): Auto keeps today's behaviour (Rec.709 SDR, or HDR pass-through
    // via `hdr`); Rec2020 (SDR BT.1886, 8 or 10 bit), Hlg and Pq (BT.2100, 10-bit format required) convert the Rec.709
    // picture into BT.2020 primaries + matrix and tag stream/container/encoder accordingly.
    OutputColorSpace outputColor = OutputColorSpace::Auto;
    int from = 0, to = -1; // range (frames, inclusive); to < 0 = until the end of the timeline
    int threads = 0;       // threads (logical processors) for rendering (images in parallel, decoder, encoder); 0 = all
    // Length of each media file in frames of the project rate (Project::media()), for the audio mixer: reversed
    // clips and transition handles mirror/stop at the length the project knows. Missing = taken from the file.
    QHash<QString, int> mediaLengths;
    // Smart render (engine/SmartRender): copy what shows a file unchanged instead of encoding it (H.264/H.265,
    // timeline size and frame rate). Falls back to encoding by itself.
    bool smartRender = false;
    // Name part of the temporary files (8 hex digits: "<name>.<id>.part.<ext>", the GIF intermediate gifIntermediate());
    // empty = a random one. `serve` gives its own to remove exactly this render's files after killing its worker.
    QString partId;
    // false: the finished file never replaces one that appeared under its name while rendering (another render to the
    // same path that finished first): the export fails instead (targetTaken()). true = replace it (overwrite).
    bool replace = true;
    // Drawn onto every frame after compositing (Picture::Options::overlay): the marks of a review render
    // (engine/picture/ReviewOverlay). Empty for every normal export. Turns smart render off.
    std::function<void(uint8_t* rgba, int width, int height, int64_t frame)> overlay;
};

// Renders the timeline into a file (engine/ExportWriter with its own renderer and mixer, so that preview and export
// do not get in each other's way).
class Exporter : public QObject {
    Q_OBJECT
public:
    explicit Exporter(QObject* parent = nullptr);
    ~Exporter() override;

    bool isRunning() const
    {
        return m_build != nullptr || m_writer != nullptr || m_analysis != nullptr || m_gif != nullptr;
    }
    // Is any export running right now? (render cache pauses meanwhile)
    static bool anyRunning();
    // Separate audio tracks (ExportSettings::separateAudioTracks): does the file's container hold several sound
    // streams (MP4, MOV, MKV/MKA, WebM, MXF, NUT)? And the audio tracks that get a stream (those with clips; fewer
    // than two = none, the mix is that track)
    static bool takesSeparateAudio(const QString& path);
    // HDR to pass through: the transfer every media clip on the visible video tracks in [from, to) shows as it is
    // (an HDR file - hdrOf names its transfer, "HLG"/"PQ", empty = SDR - with Clip::hdrToSdr off), all the same one;
    // None when a clip is SDR, mapped to SDR, or the transfers differ. source: the first of those files
    static HdrTone::Transfer hdrPassThrough(const Timeline& tl, int from, int to,
                                            const std::function<QString(const QString& path)>& hdrOf,
                                            QString* source = nullptr);
    static QVector<int> separateAudioTracks(const Timeline& tl);
    // Threads for rendering (Deliver page, applies per machine, QSettings "render/cores" – key stays for old settings): 0 = all
    static int savedThreads();
    static void setSavedThreads(int threads);
    static int availableThreads(); // logical processors (QThread::idealThreadCount) (at least 1)
    // Threads of a render that leaves the choice to schneidi (ExportSettings::threads 0): every processor, but fewer
    // when the RAM available now (SystemMemory) would not hold the frames they keep in flight at this output size -
    // a board with little RAM swaps with all of them and gets slower (Pi Zero 2 W, 415 MB, 1080x1920: 4 threads
    // 797 s, 2 threads 383 s). availableBytes 0 = unknown = no limit. lowMemory: the memory set the number.
    struct ThreadChoice {
        int threads = 1;
        bool lowMemory = false;
    };
    // sourceBytes: what the source decoders hold (decodedSourceBytes), taken off the RAM before the threads;
    // sourcePerThread: what they hold more per thread (sourceBytesPerThread: software decoders' frame threads)
    static ThreadChoice automaticThreads(int processors, QSize output, qint64 availableBytes, qint64 sourceBytes = 0,
                                         qint64 sourcePerThread = 0);
    // x264/x265 look fewer frames ahead (lowMemoryOptions) also when the threads were asked for, if the lookahead
    // alone would take more than a third of the RAM available: about 3 bytes per pixel and frame at 40 frames (8K:
    // 4 GB, a render with 2 threads asked for was killed in a 5 GB cap). A number of threads asked for stays.
    static bool shortLookahead(QSize output, qint64 availableBytes);
    // Do automatic threads lowered for the RAM shorten the lookahead too? Only when they were lowered a lot: fewer than
    // half the processors, or 2 or fewer (a small board: Pi Zero 2 W 2 of 4). A small cut (4K with 4 GB free: 11 of
    // 12) keeps the preset's lookahead - a shorter one costs quality, which nobody asked for there.
    static bool lowMemoryLookahead(int processors, const ThreadChoice& automatic);
    // Encoder options of a render whose threads were lowered a lot for the RAM (lowMemoryLookahead): shorter
    // lookahead of x264/x265 and the own H.264 encoder (a format's own options still win: they are applied after)
    static QVector<QPair<QByteArray, QByteArray>> lowMemoryOptions(const QString& codec);
    // x264 gives its lookahead one thread per six encoder threads at the presets fast to slow: with 6 to 11 a single
    // one, which has to weigh the B pictures of every frame while all the others wait for it. Two there (hardly a gain
    // below 6; from 12 on x264 takes two itself, the faster presets more). Applied before a format's own options
    static QVector<QPair<QByteArray, QByteArray>> lookaheadOptions(const QString& codec, const QString& preset, int threads);
    // The most memory the video decoders of the range [from, to) hold at one frame: every clip showing then with a
    // decoder of its own (another file, or the same file at another position: picture-in-picture, a transition;
    // the same file at the same position on another track - a kill-feed layer - shares one) keeps about 20 decoded
    // pictures of its file's size. sizeOf: a file's picture size (empty = no video decoder: stills, titles)
    static qint64 decodedSourceBytes(const Timeline& tl, int from, int to,
                                     const std::function<QSize(const QString&)>& sizeOf);
    // The same per decoder thread: a software decoder (frame threads; the export gives every decoder as many threads
    // as it renders with) keeps about 3 more pictures per thread, a hardware decoder none (one thread).
    // softwareSizeOf: the picture size of a file decoded in software (empty = hardware, or no video decoder)
    static qint64 sourceBytesPerThread(const Timeline& tl, int from, int to,
                                       const std::function<QSize(const QString&)>& softwareSizeOf);
    // How many images are rendered at once: threads (0 = all), but 1 if a frame needs the one before (stabilizing
    // with border "keep")
    static int parallelFrames(const Timeline& tl, int threads);
    // Output frames where the picture cuts hard (the main video track's clip starts without a transition from another
    // source), sorted, at least kOwnMinKeyDistance apart: key frames of the own H.264 encoder
    static constexpr int kOwnMinKeyDistance = 6; // as the encoder's scene detection
    static QVector<int> cutFrames(const Timeline& tl, int from, int length, FrameRate timelineRate, FrameRate outputRate);
    // What the timeline knows about the pictures of [from, from + length) that an encoder cannot (the own H.264
    // encoder's hints, ExportWriter::Settings::hints), as spans of output frames:
    // - still: no visible clip there shows moving pictures (only stills, freeze frames, titles, or nothing), so a
    //   picture probably repeats the one before. A guess on purpose (an animated title, an effect that moves): the
    //   encoder compares the pictures before it relies on it.
    // - background: the parts of the frame that only show the blurred fill (FitFill::Blur) around the fitted
    //   picture, when every visible media clip there has that fill and the same place (16:9 footage in a 9:16
    //   short); `format` = the timeline's size, `out` the output's. A place that is animated (a zoom punch, a
    //   shake) is followed frame by frame; none while the picture is rotated or tilted. Titles and overlays on top
    //   are the encoder's to notice (it leaves macroblocks with texture alone).
    static QVector<ExportHintSpan> encodeHints(const Timeline& tl, int from, int length, QSize format, QSize out,
                                                                 FrameRate timelineRate, FrameRate outputRate);
    // Does the timeline (also nested sequences) read this file? Then the export must not overwrite it
    // (source and output destroyed) – refuse like DaVinci instead of asking.
    static bool readsFile(const Timeline& tl, const QString& path);
    // The first file an export would write that the timeline reads (empty: none): `path` and, with a subtitle path,
    // every subtitle file of Subtitles::srtFiles. Shared by the export and the CLI's subtitle-only render.
    static QString overwrittenSource(const Timeline& tl, const QString& path, const QString& subtitlePath = {});
    // Source files of switched-on media clips (also in the nested sequences they show) that do not exist (moved,
    // deleted, other computer), each once in timeline order: they would render as black picture and silence.
    // from/to (exclusive): only clips of the top timeline in that range (to <= from: all)
    static QStringList missingSources(const Timeline& tl, int from = 0, int to = 0);
    // Do both paths point to the same existing file? (Windows: case does not matter)
    static bool sameFile(const QString& a, const QString& b);
    // The lossless intermediate of a GIF export with this part id (ExportSettings::partId), in the temp folder
    static QString gifIntermediate(const QString& partId);
    bool start(const Timeline& tl, const ExportSettings& settings, QString* error);
    void cancel();
    // After finished(): FFmpeg video codec that wrote the file (empty for audio only, "copy" when smart render copied
    // every frame) and a note for the user
    // (e.g. the hardware encoder did not work and software was used; empty = nothing to say)
    QString usedCodec() const { return m_usedCodec; }
    // s264's speed stage the finished render used (-1 = another encoder)
    int ownSpeed() const { return m_ownSpeed; }
    QString note() const { return m_note; }
    // After finished(): code clips whose script failed in this export, one line each (the file shows the error's panel
    // there; the CLI names them in code_errors); empty = none
    QString codeNote() const { return m_codeNote; }
    // The chapters of the last start() (ExportSettings::chapters/chaptersPath; empty = none: no named marker in the
    // range, or not asked for)
    const QVector<Chapters::Chapter>& chapters() const { return m_chapters; }
    // After start(): channels of the file's sound (1, 2, 6, 8)
    int audioChannels() const { return m_settings.audioChannels; }
    // Quality "like source": the video bit rate aimed at (kbit/s) of the last start(), 0 = none (unknown: crf)
    int targetBitrateK() const { return m_targetBitrateK; }
    // After start(): effects the render leaves out because this version does not have them (frei0r/LADSPA plugins of
    // older projects, ids of newer versions); only those of what is written (picture, sound)
    const QVector<Picture::SkippedEffect>& skippedEffects() const { return m_skipped; }
    // After started(): processor threads the render uses (also caps the frames rendered at once)
    int threads() const { return m_threads; }
    // After started(): threads() is lower than the processors because of the RAM available (automaticThreads); x264
    // then also looks fewer frames ahead
    bool threadsLowMemory() const { return m_threadsLowMemory; }
    // After finished(): share of the frames copied by smart render (0 = everything encoded)
    int copiedPercent() const { return m_copiedPercent; }
    // Frames handed to the encoder so far (0 before started())
    int framesWritten() const;

signals:
    void progress(int percent);
    // After start(): the graph is built (files opened, analyses done) and frames are being rendered. Until then the
    // export is being prepared in the background.
    void started();
    void finished(bool ok, const QString& message);

private:
    // Peak over the range of `pictures` decoded pictures per decoder of its file's size (decodedSourceBytes)
    static qint64 peakDecoderBytes(const Timeline& tl, int from, int to,
                                   const std::function<QSize(const QString&)>& sizeOf, qint64 pictures);
    void poll();
    void cleanup();
    // After the build thread: start the writer; false = failed (error set)
    bool launch(QString* error);
    bool startWriter(const QString& codec, QString* error);
    void pollWriter();
    // Encoder options (AVOptions)
    QVector<QPair<QByteArray, QByteArray>> encoderOptions(const QString& codec) const;
    // Sample format of the audio encoder
    QString audioSampleFormat() const;
    int audioBitrateK() const; // 0 = none for this codec (PCM, lossless)
    // Hardware encoder failed: render again with ExportSettings::softwareCodec; false = no fallback possible
    bool fallBackToSoftware(QString* error);
    QString fallbackCodec(const QString& failed) const; // encoder to render with when `failed` fails; empty = none
    // Has the encoder written anything yet? (image sequences: the first frame)
    bool wroteOutput() const;
    // The export worked: move what was written under a temporary name (m_part) to the target the user asked for
    // (replacing an older file only now) and commit the SRT, then report it. Fails like fail() when that goes wrong.
    void succeed();
    bool commitOutput(QString* error);
    // The export failed or was canceled: stop everything, remove only what this export created (never an older file
    // of the target's name) and report it
    void fail(const QString& message);
    void discardOutput();
    // GIF: intermediate rendered -> ffmpeg palettegen/paletteuse into the target (m_gif)
    void convertToGif();
    void finishGif(bool ok, const QString& log);

    // Can the writer write this export? (output kind, encoders, formats)
    bool writable(const ExportSettings& s, const QString& sampleFormat, QString* why) const;
    QSize outputSize() const; // of the file
    double outputFps() const;

    // Stabilization: missing analyses (engine/Stabilizer) run first in a thread, then start() again for real.
    // false = nothing to analyze
    bool runAnalyses(const Timeline& tl, const ExportSettings& s);

    QThread* m_analysis = nullptr;
    std::shared_ptr<std::atomic<bool>> m_analysisCancel;
    bool m_analysisDone = false; // start() after the analyses: do not look again
    Timeline m_pendingTimeline;
    ExportSettings m_pendingSettings;

    // Renderer and mixer of the export, made in m_build (start), then moved into the members below
    struct Graph {
        std::shared_ptr<Picture::Renderer> renderer;
        std::shared_ptr<Audio::Mixer> mixer;
        int colorspace = 709;
        QVector<SmartRender::Span> copy; // of m_copy what is worth a look (SmartRender::withinCap)
        int length = 0;
        ThreadChoice threads; // for the RAM and the sources (ExportSettings::threads 0), else as asked for
        int frames = 1;       // rendered at once
        std::shared_ptr<Video::SourceFactsCache> facts; // the files looked at so far, for renderer and writer
        QString error;
    };
    QThread* m_build = nullptr;
    std::shared_ptr<std::atomic<bool>> m_buildCancel;
    void stopBuild(); // cancel and wait for m_build
    // Counts the build and analysis threads started and stopped. Stopping one right as it ends leaves its finished()
    // queued (disconnecting does not take back what is queued already): that one is stale and must do nothing.
    quint64 m_threadRun = 0;

    QVector<int> m_keyframes;          // own H.264 encoder: cuts (cutFrames)
    QVector<ExportHintSpan> m_hints; // own H.264 encoder: encodeHints
    QVector<SmartRender::Span> m_copy; // smart render: what may be copied (empty = encode everything)
    int m_copiedPercent = 0;
    int m_ownSpeed = -1;
    // Smart render failed as a whole: render again encoding everything
    bool smartFallback(QString* error);
    std::unique_ptr<ExportWriter> m_writer;
    std::unique_ptr<QProcess> m_gif;   // GIF: ffmpeg converts the intermediate m_path into m_target
    QString m_target;                  // file the user asked for (differs from m_path for GIF/image sequences)
    // What this export creates under a temporary name next to the target, renamed onto it only at success (a failed or
    // canceled export keeps an older file of that name): File = m_path, GIF = the converted file, image sequence = the
    // folder m_path writes into
    QString m_part;
    // SRT files next to the file (ExportSettings::subtitlePath and one per further track), committed at success
    std::vector<std::unique_ptr<QSaveFile>> m_subtitles;
    QVector<Subtitles::TextTrack> m_textTracks; // embedded subtitle streams (ExportSettings::embedSubtitles)
    QVector<Chapters::Chapter> m_chapters;      // ExportSettings::chapters (times from the file start)
    ExportSettings m_settings;
    bool m_convertRate = false;
    std::shared_ptr<Picture::Renderer> m_renderer;
    std::shared_ptr<Video::SourceFactsCache> m_facts; // what the render knows of its files (also smart render's writer)
    std::shared_ptr<Audio::Mixer> m_mixer;
    QStringList m_stemNames; // separate audio tracks tapped on m_mixer
    // HDR passed through (ExportSettings::hdr with a 10-bit format) or converted output color space (Hlg/Pq):
    // transfer tag (AVColorTransfer…, 0 = colour standard's), active OutputColor conversion, and source metadata
    int m_hdrTransfer = 0;
    OutputColorSpace m_outputColor = OutputColorSpace::Auto;
    QByteArray m_masteringDisplay, m_contentLight;
    QSize m_outSize;
    FrameRate m_outRate;
    int m_colorspace = 709;
    QString m_sampleFormat;   // FFmpeg sample format of the audio encoder
    int m_threads = 0, m_frames = 1;
    bool m_threadsLowMemory = false;
    bool m_shortLookahead = false; // lowMemoryOptions (shortLookahead or lowMemoryLookahead)
    qint64 m_availableBytes = 0; // free RAM when the export started (0 = unknown): s264's first pass budget
    int m_targetBitrateK = 0;      // quality "like source" (ExportSettings::sourceQuality), 0 = crf
    QString m_usedCodec, m_note, m_codeNote;
    QMap<int, QString> m_codeClips; // of the last start(): id -> where it is, for codeNote()
    QVector<Picture::SkippedEffect> m_skipped;
    QTimer m_timer;
    int m_length = 0;
    int m_from = 0;
    QString m_path;
};
