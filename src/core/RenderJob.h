// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Deliver page like DaVinci: render settings, presets (built-in + own) and render queue.
// Data + JSON only; rendering happens in engine/RenderQueue (via the Exporter).

#include "core/ColorSpace.h"
#include "core/FinishedSound.h"
#include "core/ProjectFormat.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <optional>

struct Timeline;

// What a format writes: a video file, audio only, an animated GIF (rendered losslessly first, then converted with
// ffmpeg's palette filters) or an image sequence (one file per frame in its own folder)
enum class RenderKind { Video, Audio, Gif, ImageSequence };

// Output format = container + codecs (like DaVinci's format/codec pairs, slimmed down)
struct RenderFormatInfo {
    const char* id;         // stored in project/presets
    const char* label;      // display (N_ marks where translated)
    const char* extension;  // file extension
    const char* videoCodec; // "" = audio only
    const char* audioCodec; // "" = no sound; PCM: bit depth comes from RenderSettings::audioBits (ending le/be stays)
    const char* pixFmt;     // pixel format of the video
    RenderKind kind;
    int crf[3];             // CRF of the quality levels high/medium/small; 0 = fixed quality (ProRes, DNxHR, images)
    bool webQuality;        // quality "web" (bit rate cap) available (H.264/H.265)
    bool hardware;          // hardware encoders of the graphics card selectable (H.264/H.265)
    const char* options;    // further encoder settings (AVOptions), "key=value key=value"

    bool hasQuality() const { return crf[0] > 0; }
    bool isTenBit() const { return QLatin1String(pixFmt).contains(QLatin1String("10")); }
};
const QVector<RenderFormatInfo>& renderFormats();

// Video encoder for H.264/H.265: software (libx264/libx265) or a hardware encoder of the graphics card.
// Auto = the first hardware encoder that works on this computer, else software (engine/HardwareEncoders).
enum class VideoEncoder { Auto = 0, Software, Nvenc, Vaapi, Qsv };
QString videoEncoderId(VideoEncoder e); // "auto", "software", "nvenc", "vaapi", "qsv" (JSON, CLI)
VideoEncoder videoEncoderFromId(const QString& id, VideoEncoder fallback, bool* ok = nullptr);
QString videoEncoderLabel(VideoEncoder e); // display name (translated)
const RenderFormatInfo& renderFormat(const QString& id); // unknown -> H.264
QString canonicalFormatId(const QString& id); // old ids of renamed formats -> today's ("h264_own" -> "s264")

struct RenderSettings {
    QString format = "h264";
    int shortSide = 0; // resolution: 0 = timeline, otherwise shorter picture edge in the timeline's aspect ratio
    QSize size;        // fixed output size (e.g. portrait 1080 x 1920); takes precedence over shortSide
    // 0 = high, 1 = medium, 2 = small, 3 = web: high with a bit rate cap for upload sites (like DaVinci's
    // "Restrict to"); only H.264/H.265. 4 = like source: the video bit rate of the media used (core/SourceBitrate),
    // every format with a quality choice; saved as "quality" 0 + "qualitySource" (older versions read "High")
    static constexpr int kQualityWeb = 3;
    static constexpr int kQualitySource = 4;
    int quality = 0;
    int audioBitrateK = 320; // AAC/MP3 only
    int audioBits = 24;      // bit depth for PCM (16, 24, 32 = float) and Apple Lossless (16, 24)
    // Channels of the file: 0 = the project's mix (stereo, 5.1, 7.1), 2 = stereo (a surround mix downmixed), 6 = 5.1,
    // 8 = 7.1 (a stereo mix in the front pair). An encoder without that many writes 7.1 as 5.1 (AC-3, ALAC) or stereo (MP3).
    int audioChannels = 0;
    // Sound codec of an MP4 video instead of the format's AAC (0.23): "" = the format's own, "ac3" = AC-3 (Dolby
    // Digital: up to 5.1, plays on every TV, AV receiver and Blu-ray/DVD tool; a 7.1 mix is written as 5.1). Only
    // offered where the FFmpeg has the encoder (the Deliver page and the CLI ask HardwareEncoders::builtIn("ac3")).
    QString audioFormat;
    int rateNum = 0, rateDen = 1; // frame rate of the output, 0 = like the timeline
    // With rateNum 0: highest frame rate; a faster timeline renders at its rate divided by the smallest whole number
    // that gets there (120 -> 60, 100 -> 50, 144 -> 48), so every output frame is a timeline frame. 0 = no limit
    int maxFps = 0;
    // Export subtitles (visible subtitle track): none, burn into the picture, as an SRT or WebVTT file alongside
    enum Subtitles { NoSubtitles = 0, BurnSubtitles = 1, SrtFile = 2, VttFile = 3 };
    int subtitles = NoSubtitles;
    // Every subtitle track with entries also as a text stream in the file (MP4/MOV mov_text, MKV SRT, WebM WebVTT)
    bool embedSubtitles = false;
    bool canEmbedSubtitles() const; // a video file (not audio only, GIF, images)
    // Chapters from the timeline's named markers (core/Chapters.h): in the file (MP4/MOV/MKV/WebM chapter metadata,
    // canChapters) - on by default, which only does something when the timeline has named markers - and, with
    // chaptersFile, as YouTube's text list "<name>.chapters.txt" next to the file. Saved as "chapters": false /
    // "chaptersFile": true (absent = default)
    bool chapters = true;
    bool chaptersFile = false;
    // An MP4/MOV/MKV/WebM video (or M4A/MKA sound): the containers with chapters; path = the output file (its
    // extension decides the container), empty = the format's own extension
    bool canChapters(const QString& path = {}) const;
    // Separate audio tracks (ExportSettings::separateAudioTracks): after the mix every audio track with clips as a
    // stream of its own, to mix again later. Off by default; saved as "separateAudio": true. Only containers with
    // several sound streams (takesSeparateAudio: MP4/MOV/MKV/MKA/WebM/MXF/NUT; path as in canChapters)
    bool separateAudio = false;
    // Keep an empty start (TimelineOps::leadGap: nothing before the first clip or subtitle, black in the video) in an
    // export of the whole timeline. Off by default: the export starts at the first clip (picture, sound, subtitles,
    // chapters shifted along; RenderQueue::skippedStart). An In/Out range is always exported as it is. About the
    // timeline, not the format: presets never carry it. Saved as "keepEmptyStart": true (absent = left out)
    bool keepEmptyStart = false;
    bool canSeparateAudio(const QString& path = {}) const;
    static bool takesSeparateAudio(const QString& extension);
    // New settings default to Auto; saved settings without "encoder" (older versions) stay Software (fromJson)
    VideoEncoder encoder = VideoEncoder::Auto;
    // Smart render (H.264/H.265): copy unchanged stretches of the source instead of encoding them (engine/SmartRender)
    bool smartRender = true;
    // File size limit in MB (1,000,000 bytes), 0 = none: the video at the bit rate that fills it (core/TargetSize, a
    // smaller picture when that rate is too low for the size), quality and smart render do not apply. Formats with a
    // quality choice only (hasMaxMb)
    double maxMb = 0;
    bool hasMaxMb() const; // maxMb set and the format takes it

    // Output color space for video files (core/ColorSpace.h): Auto (Rec.709 / HDR pass-through), Rec2020, Hlg, Pq
    OutputColorSpace outputColor = OutputColorSpace::Auto;
    bool canOutputColor() const; // video files only (hidden for audio-only, GIF, image sequences)

    bool audioOnly() const;
    bool hasAudio() const;          // GIF and image sequences have no sound
    RenderKind kind() const;
    bool hasEncoderChoice() const; // H.264/H.265: software or hardware encoder
    bool hasAudioBitrate() const;   // AAC/MP3
    QVector<int> audioBitChoices() const; // selectable bit depths (empty = not adjustable)
    // audioFormat values this format takes besides "" (its own): {"ac3"} for the MP4 video formats, else empty
    QStringList audioFormatChoices() const;
    static int ac3BitrateK(int channels) { return channels > 2 ? 640 : 320; } // fixed: AC-3's best (Blu-ray: 640)
    QString audioCodec() const;     // FFmpeg codec with the chosen bit depth, e.g. pcm_f32le
    QString audioSampleFormat() const; // Apple Lossless: s16p/s32p, FLAC: s16/s32, otherwise empty
    FrameRate outputRate(FrameRate timeline) const;
    QSize outputSize(QSize timeline) const; // even dimensions
    int crf() const;
    // Bit rate cap in kbit/s for the output (0 = none): quality "web", about 1.3x YouTube's recommendation
    int maxBitrateK(QSize output, FrameRate rate) const;
    QString qualityLabel() const;
    // Quality "like source" and a format that has a quality choice (others ignore it: fixed quality)
    bool sourceQuality() const;
    // Short description for the queue, e.g. "H.264 (MP4) · 1920 × 1080 · High"; sourceBitrateK: the target of quality
    // "like source" when known ("Like source ≈ 30 Mbit/s")
    // withLimit false: without the size limit (sizeLimitLabel, shown on its own)
    QString summary(QSize output, int sourceBitrateK = 0, bool withLimit = true) const;
    // "max. 9 MB" with a size limit, else empty
    QString sizeLimitLabel() const;

    QJsonObject toJson() const;
    static RenderSettings fromJson(const QJsonObject& o);
    bool operator==(const RenderSettings& o) const;
    bool operator!=(const RenderSettings& o) const { return !(*this == o); }
};

// Image sequences: frames go into a folder named like the file, "<folder>/<name>/<name>_00001.png"
// (path = "<folder>/<name>.png" as for every other format; numbering starts at 1 like ffmpeg)
QString imageSequenceDir(const QString& path);
QString imageSequencePattern(const QString& path); // "…/name/name_%05d.png" for the avformat consumer
QString firstOutputFile(const QString& path, const RenderSettings& s);
// YouTube's chapter list next to an exported file (RenderSettings::chaptersFile): "<folder>/<name>.chapters.txt"
QString chaptersFilePath(const QString& path); // the file itself, for sequences the first frame

// Frame rates offered for export only (GIF, smaller files) in addition to kFrameRates
inline constexpr FrameRate kExportOnlyRates[] = {{10, 1}, {12, 1}, {15, 1}};
FrameRate nearestExportRate(double fps);

// Output size with the timeline's aspect ratio and a given shorter edge (even dimensions)
QSize sizeForShortSide(QSize timeline, int shortSide);

struct RenderPreset {
    QString name;
    RenderSettings settings;
    bool builtin = false;
    QString id;   // built-in ones: stable ASCII id for the CLI ("youtube-1080p", "tiktok"); empty for own presets
    QString hint; // built-in ones: what it is for, shown as tooltip (UI language)
};

// Short-video platforms (YouTube Shorts, Instagram Reels, TikTok): their upload recommendations as render presets
// (preset id = platform id) and what `check` knows of them. As of 2026: 1080 x 1920, H.264 + AAC 48 kHz, up to
// 60 fps, about -14 LUFS (all three turn louder uploads down), true peak at most -1 dBTP.
struct ShortPlatform {
    const char* id;      // "youtube-shorts", "instagram-reels", "tiktok"
    const char* name;    // "YouTube Shorts" (a product name, not translated)
    const char* alias;   // short form for the CLI: "shorts", "reels", "tiktok"
    double maxSeconds;   // longest video the platform takes as a short
    double targetLufs = -14;
    double maxTruePeakDb = -1;
};
const QVector<ShortPlatform>& shortPlatforms();
// By id, alias or name (case, spaces and dashes do not matter); nullptr = none
const ShortPlatform* shortPlatform(const QString& idOrName);

namespace RenderPresets {
QVector<RenderPreset> builtins();
// Own presets: JSON in QStandardPaths::AppConfigLocation ("render-presets.json")
QString userFile();
QVector<RenderPreset> loadUser();
bool saveUser(const QVector<RenderPreset>& presets);
QVector<RenderPreset> all(); // built-in, then own
// By name or id (case, spaces, dashes and other punctuation do not matter: "tiktok", "YouTube Shorts",
// "phone-vertical"); also a platform's alias ("shorts"). nullopt = none
std::optional<RenderPreset> find(const QString& nameOrId);
} // namespace RenderPresets

enum class RenderStatus { Queued, Rendering, Done, Failed, Canceled };

// A job of the render queue (as in DaVinci: settings and range are captured when adding,
// the timeline is rendered as it is at render time)
struct RenderJob {
    int id = 0;
    QString path;   // target file (absolute)
    QString preset; // name of the preset when adding (display), empty = own settings
    RenderSettings settings;
    QSize size;          // output size (empty for audio only)
    bool inOut = false;  // In/Out range instead of whole timeline
    int from = 0, to = -1; // range (frames, inclusive), to < 0 = until the end
    int sequence = 0;    // timeline (sequence id) when adding, 0 = the currently opened one (old files)
    // Review render (Deliver › "Prüf-Render", like `render review:"video"`): a small fast video with the marks of the
    // edit burned in (beats, cuts, hits, sections; engine/picture/ReviewOverlay). Never set for a normal export.
    bool review = false;
    RenderStatus status = RenderStatus::Queued;
    QString message;     // error text or note (e.g. hardware encoder fell back to software)
    QString encoderUsed; // FFmpeg video codec of the last render, e.g. "h264_nvenc" (empty = not rendered yet)
    // Quality "like source": the video bit rate (kbit/s) aimed at, from adding the job, then of the last render
    // (0 = unknown / other quality)
    int sourceBitrateK = 0;
    qint64 renderMs = 0; // duration of the last render
    // Of this session only, not in the project file (the file may have changed since) and not part of ==: the finished
    // file's sound, measured after the render, and the token of the measurement still running for this very job
    // (0 = none; ids come back after a job was deleted, tokens do not). See Project::noteRenderSound.
    std::optional<FinishedSound> sound;
    int soundCheck = 0;
    // With `sound`: the timeline as it was rendered and its sequence id (the job's own may be 0), for the limiter advice
    std::shared_ptr<const Timeline> soundMix;
    int soundSequence = 0;

    bool operator==(const RenderJob& o) const;
};

namespace RenderQueueJson {
QJsonArray toJson(const QVector<RenderJob>& jobs);
// "rendering" (program quit during rendering) becomes "waiting" again
QVector<RenderJob> fromJson(const QJsonArray& arr);
} // namespace RenderQueueJson

QString renderStatusText(const RenderJob& job); // "Wartet", "Fertig (0:12)", "Fehler: ..."

// Order of the queue (dragging jobs in the queue): the jobs `ids` move in front of the job `beforeId` (0 = to the end),
// in the order they have in the queue. `fixedId` (the job being rendered) never moves; a target among the moved jobs
// means the next job after it that stays. The queue renders waiting jobs from top to bottom (engine/RenderQueue).
QVector<RenderJob> moveRenderJobs(const QVector<RenderJob>& jobs, const QVector<int>& ids, int beforeId, int fixedId = 0);

// File name (without extension) for an export of the timeline `name`, valid on Windows, macOS and Linux and readable:
// ": " becomes " - " (other colons, / and \ a "-"), " an "'", < > | ? * a "_"; control characters are spaces, runs of
// spaces one; no dot, space, "_" or "-" at either end (nothing hidden, no "Teil 2_"), no reserved Windows device name
// (CON, NUL, COM1 … get a "_"), at most 200 characters. Empty -> "Export".
QString renderFileBaseName(const QString& name);
