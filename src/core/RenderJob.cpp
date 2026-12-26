// SPDX-License-Identifier: AGPL-3.0-only
#include "core/RenderJob.h"

#include "core/AppPaths.h"
#include "core/I18n.h"
#include "core/ProjectFormat.h"
#include "core/SourceBitrate.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocale>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

const QVector<RenderFormatInfo>& renderFormats()
{
    using K = RenderKind;
    // Order = order on the Deliver page (separator between the groups); unknown ids fall back to the first one
    static const QVector<RenderFormatInfo> formats{
        // Delivery: small files with a quality choice
        {"h264", "H.264 (MP4)", "mp4", "libx264", "aac", "yuv420p", K::Video, {18, 22, 28}, true, true, ""},
        {"h265", "H.265 (MP4)", "mp4", "libx265", "aac", "yuv420p", K::Video, {18, 22, 28}, true, true, ""},
        // SVT-AV1: CRF 0-63, preset 8 = about as fast as x264 "medium" at a clearly smaller file
        {"av1", "AV1 (MP4)", "mp4", "libsvtav1", "aac", "yuv420p", K::Video, {28, 35, 42}, false, false, "preset=8"},
        // 10 bit (Main10): smooth gradients (sky, fades) without banding, from 10-bit sources more of their precision;
        // H.265 also on the graphics card (NVENC/Quick Sync P010, VAAPI P010 upload)
        {"h265-10", N_("H.265 10 Bit (MP4)"), "mp4", "libx265", "aac", "yuv420p10le", K::Video, {18, 22, 28}, true, true, ""},
        {"av1-10", N_("AV1 10 Bit (MP4)"), "mp4", "libsvtav1", "aac", "yuv420p10le", K::Video, {28, 35, 42}, false, false,
         "preset=8"},
        // VP9 constant quality needs bit rate 0; "good" + cpu-used 4 + row-mt: reasonable speed
        {"vp9", "VP9 (WebM)", "webm", "libvpx-vp9", "libopus", "yuv420p", K::Video, {24, 31, 37}, false, false,
         "vb=0 deadline=good cpu-used=4 row-mt=1"},
        // s264, schneidi's own H.264 encoder, experimental (engine/encoder/h264): never a default, in no preset, never
        // a fallback. Quality levels as x264's CRF (ExportWriter::ownH264Qp makes a QP of them), "web" = the cap as a
        // bit rate target. Id "h264_own" up to 0.23 (renderFormat maps it)
        {"s264", N_("s264 (experimentell)"), "mp4", "s264", "aac", "yuv420p", K::Video,
         {18, 22, 28}, true, false, ""},
        // Mastering / exchange with other editors: fixed (high) quality, uncompressed sound
        {"prores", "ProRes 422 HQ (MOV)", "mov", "prores_ks", "pcm_s24le", "yuv422p10le", K::Video, {}, false, false, "vprofile=3"},
        {"prores422", "ProRes 422 (MOV)", "mov", "prores_ks", "pcm_s24le", "yuv422p10le", K::Video, {}, false, false, "vprofile=2"},
        {"proreslt", "ProRes 422 LT (MOV)", "mov", "prores_ks", "pcm_s24le", "yuv422p10le", K::Video, {}, false, false, "vprofile=1"},
        {"proresproxy", "ProRes 422 Proxy (MOV)", "mov", "prores_ks", "pcm_s24le", "yuv422p10le", K::Video, {}, false, false,
         "vprofile=0"},
        {"prores4444", "ProRes 4444 (MOV)", "mov", "prores_ks", "pcm_s24le", "yuv444p10le", K::Video, {}, false, false, "vprofile=4"},
        {"dnxhr-sq", "DNxHR SQ (MOV)", "mov", "dnxhd", "pcm_s24le", "yuv422p", K::Video, {}, false, false, "vprofile=dnxhr_sq"},
        {"dnxhr-hq", "DNxHR HQ (MOV)", "mov", "dnxhd", "pcm_s24le", "yuv422p", K::Video, {}, false, false, "vprofile=dnxhr_hq"},
        {"dnxhr-hqx", N_("DNxHR HQX 10 Bit (MOV)"), "mov", "dnxhd", "pcm_s24le", "yuv422p10le", K::Video, {}, false, false,
         "vprofile=dnxhr_hqx"},
        // No sound: GIF (lossless intermediate in RGB, then palette per ffmpeg), image sequences
        {"gif", N_("Animiertes GIF"), "gif", "png", "", "rgb24", K::Gif, {}, false, false, ""},
        {"png", N_("Einzelbilder – PNG"), "png", "png", "", "rgb24", K::ImageSequence, {}, false, false, ""},
        {"tiff", N_("Einzelbilder – TIFF"), "tif", "tiff", "", "rgb24", K::ImageSequence, {}, false, false, ""},
        {"jpeg", N_("Einzelbilder – JPEG"), "jpg", "mjpeg", "", "yuvj444p", K::ImageSequence, {}, false, false, "qscale=2"},
        {"aac", N_("Nur Audio – AAC (M4A)"), "m4a", "", "aac", "", K::Audio, {}, false, false, ""},
        {"mp3", N_("Nur Audio – MP3"), "mp3", "", "libmp3lame", "", K::Audio, {}, false, false, ""},
        {"opus", N_("Nur Audio – Opus"), "opus", "", "libopus", "", K::Audio, {}, false, false, ""},
        {"wav", N_("Nur Audio – WAV"), "wav", "", "pcm_s24le", "", K::Audio, {}, false, false, ""},
        {"aiff", N_("Nur Audio – AIFF (Apple)"), "aiff", "", "pcm_s24be", "", K::Audio, {}, false, false, ""},
        {"flac", N_("Nur Audio – FLAC"), "flac", "", "flac", "", K::Audio, {}, false, false, ""},
        {"alac", N_("Nur Audio – Apple Lossless (M4A)"), "m4a", "", "alac", "", K::Audio, {}, false, false, ""},
    };
    return formats;
}

QString canonicalFormatId(const QString& id)
{
    return id == QLatin1String("h264_own") ? QStringLiteral("s264") : id; // (s264's id up to 0.23)
}

const RenderFormatInfo& renderFormat(const QString& id)
{
    const auto& f = renderFormats();
    const QString canonical = canonicalFormatId(id);
    for (const RenderFormatInfo& i : f)
        if (canonical == QLatin1String(i.id)) return i;
    return f.first();
}

QString videoEncoderId(VideoEncoder e)
{
    switch (e) {
    case VideoEncoder::Auto: return "auto";
    case VideoEncoder::Software: return "software";
    case VideoEncoder::Nvenc: return "nvenc";
    case VideoEncoder::Vaapi: return "vaapi";
    case VideoEncoder::Qsv: return "qsv";
    }
    return "auto";
}

VideoEncoder videoEncoderFromId(const QString& id, VideoEncoder fallback, bool* ok)
{
    for (VideoEncoder e : {VideoEncoder::Auto, VideoEncoder::Software, VideoEncoder::Nvenc, VideoEncoder::Vaapi, VideoEncoder::Qsv})
        if (id.compare(videoEncoderId(e), Qt::CaseInsensitive) == 0) {
            if (ok) *ok = true;
            return e;
        }
    if (ok) *ok = false;
    return fallback;
}

QString videoEncoderLabel(VideoEncoder e)
{
    switch (e) {
    case VideoEncoder::Auto: return T("Automatisch");
    case VideoEncoder::Software: return T("Prozessor (Software)");
    case VideoEncoder::Nvenc: return "NVIDIA (NVENC)";
    case VideoEncoder::Vaapi: return "AMD/Intel (VAAPI)";
    case VideoEncoder::Qsv: return "Intel Quick Sync";
    }
    return {};
}

bool RenderSettings::audioOnly() const { return !*renderFormat(format).videoCodec; }

bool RenderSettings::canOutputColor() const { return kind() == RenderKind::Video; }

bool RenderSettings::hasAudio() const { return *renderFormat(format).audioCodec; }

RenderKind RenderSettings::kind() const { return renderFormat(format).kind; }

bool RenderSettings::hasEncoderChoice() const { return renderFormat(format).hardware; }

bool RenderSettings::hasAudioBitrate() const
{
    const QString c = audioCodec(); // AC-3: fixed (ac3BitrateK)
    return c == QLatin1String("aac") || c == QLatin1String("libmp3lame") || c == QLatin1String("libopus");
}

QStringList RenderSettings::audioFormatChoices() const
{
    const RenderFormatInfo& f = renderFormat(format);
    if (f.kind == RenderKind::Video && QLatin1String(f.extension) == QLatin1String("mp4")) return {QStringLiteral("ac3")};
    return {};
}

QVector<int> RenderSettings::audioBitChoices() const
{
    // 64 bit does not exist: the mixer works in 32-bit float
    const QLatin1String c(renderFormat(format).audioCodec);
    if (c.startsWith(QLatin1String("pcm_"))) return {16, 24, 32};
    if (c == QLatin1String("alac") || c == QLatin1String("flac")) return {16, 24};
    return {};
}

static int validBits(const RenderSettings& s)
{
    const QVector<int> choices = s.audioBitChoices();
    if (choices.contains(s.audioBits)) return s.audioBits;
    return choices.contains(24) ? 24 : 0;
}

QString RenderSettings::audioCodec() const
{
    const QString c = renderFormat(format).audioCodec;
    if (!audioFormat.isEmpty() && audioFormatChoices().contains(audioFormat)) return audioFormat;
    if (!c.startsWith("pcm_")) return c;
    const QString endian = c.right(2); // le/be
    switch (validBits(*this)) {
    case 16: return "pcm_s16" + endian;
    case 32: return "pcm_f32" + endian;
    default: return "pcm_s24" + endian;
    }
}

QString RenderSettings::audioSampleFormat() const
{
    const QLatin1String c(renderFormat(format).audioCodec);
    if (c == QLatin1String("alac")) return validBits(*this) == 16 ? "s16p" : "s32p"; // s32p = 24 bit
    if (c == QLatin1String("flac")) return validBits(*this) == 16 ? "s16" : "s32";   // s32 = 24 bit
    return {};
}

FrameRate RenderSettings::outputRate(FrameRate timeline) const
{
    if (audioOnly()) return timeline;
    // GIF counts in 1/100 s, and browsers show a picture of less than 2/100 s for 10/100 s: faster played in slow motion
    if (kind() == RenderKind::Gif) {
        RenderSettings any = *this;
        any.format = "h264";
        const FrameRate rate = any.outputRate(timeline);
        return rate.fps() > 50 ? FrameRate{50, 1} : rate;
    }
    if (rateNum <= 0 || rateDen <= 0) {
        if (maxFps <= 0 || timeline.fps() <= maxFps + 0.01) return timeline;
        const int divide = int(std::ceil(timeline.fps() / maxFps - 0.01));
        return {timeline.num, timeline.den * divide};
    }
    return {rateNum, rateDen};
}

QString imageSequenceDir(const QString& path)
{
    const QFileInfo fi(path);
    return fi.dir().filePath(fi.completeBaseName());
}

QString imageSequencePattern(const QString& path)
{
    const QFileInfo fi(path);
    return QDir(imageSequenceDir(path)).filePath(fi.completeBaseName() + "_%05d." + fi.suffix());
}

QString firstOutputFile(const QString& path, const RenderSettings& s)
{
    if (s.kind() != RenderKind::ImageSequence) return path;
    return imageSequencePattern(path).replace("%05d", "00001");
}

FrameRate nearestExportRate(double fps)
{
    FrameRate best = nearestFrameRate(fps);
    for (const FrameRate& r : kExportOnlyRates)
        if (std::abs(r.fps() - fps) < std::abs(best.fps() - fps)) best = r;
    return best;
}

QSize sizeForShortSide(QSize timeline, int shortSide)
{
    const int w = timeline.width(), h = timeline.height();
    if (w <= 0 || h <= 0) return {};
    // Even short side first, the long side from it: 181 gives the same picture as 180, not a wider one
    const int even = std::max(2, shortSide & ~1);
    if (w >= h) return {std::max(2, int(std::lround(double(even) * w / h)) & ~1), even};
    return {even, std::max(2, int(std::lround(double(even) * h / w)) & ~1)};
}

QSize RenderSettings::outputSize(QSize timeline) const
{
    if (audioOnly()) return {};
    if (size.isValid() && !size.isEmpty()) return {size.width() & ~1, size.height() & ~1};
    if (shortSide > 0) return sizeForShortSide(timeline, shortSide);
    return {timeline.width() & ~1, timeline.height() & ~1};
}

int RenderSettings::crf() const
{
    // Web = high quality with a bit rate cap; like source = a bit rate target, "High" where it is unknown
    return renderFormat(format).crf[quality >= kQualityWeb ? 0 : std::clamp(quality, 0, 2)];
}

int RenderSettings::maxBitrateK(QSize output, FrameRate rate) const
{
    if (quality != kQualityWeb || !renderFormat(format).webQuality || audioOnly() || output.isEmpty() || rate.num <= 0
        || rate.den <= 0)
        return 0;
    // YouTube (SDR): 1080p30 8 Mbit/s, 1080p60 12, 4K30 35-45, 4K60 53-68 -> bits per pixel, high frame rates
    // need fewer per frame
    const double fps = rate.fps();
    const double bitsPerPixel = fps > 31 ? 0.125 : 0.165;
    return int(std::lround(double(output.width()) * output.height() * fps * bitsPerPixel / 1000.0));
}

QString RenderSettings::qualityLabel() const
{
    static const char* names[] = {N_("Hoch"), N_("Mittel"), N_("Klein"), N_("Web (begrenzte Bitrate)"), N_("Wie Quelle")};
    return T(names[std::clamp(quality, 0, kQualitySource)]);
}

bool RenderSettings::sourceQuality() const
{
    return quality == kQualitySource && renderFormat(format).hasQuality() && !audioOnly() && !hasMaxMb();
}

bool RenderSettings::hasMaxMb() const
{
    const RenderFormatInfo& f = renderFormat(format);
    return maxMb > 0 && f.kind == RenderKind::Video && f.hasQuality();
}

QString RenderSettings::sizeLimitLabel() const
{
    return hasMaxMb() ? T("max. %1 MB").arg(QLocale().toString(maxMb, 'g', 4)) : QString();
}

QString RenderSettings::summary(QSize output, int sourceBitrateK, bool withLimit) const
{
    const RenderFormatInfo& f = renderFormat(format);
    QStringList parts{T(f.label)};
    if (!audioOnly()) parts << resolutionLabel(output.width(), output.height());
    if (canOutputColor() && outputColor != OutputColorSpace::Auto) parts << ColorSpace::label(outputColor);
    if (hasMaxMb()) {
        if (withLimit) parts << sizeLimitLabel();
    } else if (sourceQuality())
        parts << (sourceBitrateK > 0 ? qualityLabel() + ' ' + SourceBitrate::label(sourceBitrateK) : qualityLabel());
    else if (f.hasQuality()) parts << (quality == kQualityWeb && !f.webQuality ? T("Hoch") : qualityLabel());
    if (hasEncoderChoice() && encoder != VideoEncoder::Auto && encoder != VideoEncoder::Software)
        parts << videoEncoderLabel(encoder);
    if (!audioOnly() && rateNum > 0) parts << QString("%1 fps").arg(FrameRate{rateNum, rateDen}.label());
    if (audioCodec() == QLatin1String("ac3")) parts << QStringLiteral("AC-3");
    else if (QLatin1String(f.audioCodec) == QLatin1String("aac")) parts << "AAC " + T("%1 kbit/s").arg(audioBitrateK);
    else if (QLatin1String(f.audioCodec) == QLatin1String("libopus") && !audioOnly())
        parts << "Opus " + T("%1 kbit/s").arg(audioBitrateK);
    else if (hasAudioBitrate()) parts << T("%1 kbit/s").arg(audioBitrateK);
    if (const int bits = validBits(*this)) parts << (bits == 32 ? T("32 Bit Float") : T("%1 Bit").arg(bits));
    if (subtitles == BurnSubtitles && !audioOnly()) parts << T("Untertitel eingebrannt");
    if (subtitles == SrtFile) parts << T("Untertitel als SRT");
    if (subtitles == VttFile) parts << T("Untertitel als WebVTT");
    if (embedSubtitles && canEmbedSubtitles()) parts << T("Untertitelspur in der Datei");
    if (chaptersFile) parts << T("Kapitel als Text");
    if (separateAudio && canSeparateAudio()) parts << T("Tonspuren getrennt");
    return parts.join(QStringLiteral(" · "));
}

QJsonObject RenderSettings::toJson() const
{
    // "Like source" is unknown to versions before 0.22, which clamp "quality" to 0-3: they read "High" (0), not "Web"
    QJsonObject o{{"format", format}, {"quality", quality == kQualitySource ? 0 : quality}, {"audioBitrate", audioBitrateK}};
    if (quality == kQualitySource) o["qualitySource"] = true;
    if (shortSide > 0) o["shortSide"] = shortSide;
    if (audioBits != 24) o["audioBits"] = audioBits;
    if (audioChannels > 0) o["audioChannels"] = audioChannels;
    if (!audioFormat.isEmpty()) o["audioFormat"] = audioFormat;
    if (rateNum > 0) o["rate"] = QString("%1/%2").arg(rateNum).arg(rateDen);
    if (maxFps > 0) o["maxFps"] = maxFps;
    if (subtitles == BurnSubtitles) o["subtitles"] = "burn";
    if (subtitles == SrtFile) o["subtitles"] = "srt";
    if (subtitles == VttFile) o["subtitles"] = "vtt";
    if (embedSubtitles) o["embedSubtitles"] = true;
    if (!chapters) o["chapters"] = false;
    if (chaptersFile) o["chaptersFile"] = true;
    if (separateAudio) o["separateAudio"] = true;
    if (keepEmptyStart) o["keepEmptyStart"] = true;
    o["encoder"] = videoEncoderId(encoder);
    if (!smartRender) o["smartRender"] = false;
    if (outputColor != OutputColorSpace::Auto) o["outputColor"] = QString::fromLatin1(ColorSpace::id(outputColor));
    if (maxMb > 0) o["maxMb"] = maxMb;
    if (size.isValid() && !size.isEmpty()) {
        o["width"] = size.width();
        o["height"] = size.height();
    }
    return o;
}

RenderSettings RenderSettings::fromJson(const QJsonObject& o)
{
    RenderSettings s;
    s.format = renderFormat(o.value("format").toString()).id;
    s.quality = o.value("qualitySource").toBool() ? kQualitySource : std::clamp(o.value("quality").toInt(0), 0, kQualityWeb);
    s.audioBitrateK = std::clamp(o.value("audioBitrate").toInt(320), 32, 512);
    // Sizes and rates from a file (a project's render queue, the user's presets; written by hand or by an AI) stay
    // within the project format's limits: 100000 x 100000 allocated 40 GB per picture layer at the first frame
    s.shortSide = std::clamp(o.value("shortSide").toInt(), 0, kMaxFrameSize);
    s.audioBits = o.value("audioBits").toInt(24);
    if (const int ch = o.value("audioChannels").toInt(); ch == 2 || ch == 6 || ch == 8) s.audioChannels = ch;
    if (o.value("audioFormat").toString() == QLatin1String("ac3")) s.audioFormat = QStringLiteral("ac3");
    const QStringList rate = o.value("rate").toString().split('/');
    if (const FrameRate r{rate.value(0).toInt(), rate.value(1).toInt()};
        rate.size() == 2 && r.num > 0 && r.den > 0 && r.fps() >= 1 && r.fps() <= 1000) {
        s.rateNum = rate[0].toInt();
        s.rateDen = rate[1].toInt();
    }
    s.maxFps = std::clamp(o.value("maxFps").toInt(), 0, 1000);
    const int w = o.value("width").toInt(), h = o.value("height").toInt();
    if (w > 0 && h > 0)
        s.size = QSize(std::clamp(w, kMinFrameSize, kMaxFrameSize), std::clamp(h, kMinFrameSize, kMaxFrameSize));
    const QString sub = o.value("subtitles").toString();
    s.subtitles = sub == "burn" ? BurnSubtitles : sub == "srt" ? SrtFile : sub == "vtt" ? VttFile : NoSubtitles;
    s.embedSubtitles = o.value("embedSubtitles").toBool();
    s.chapters = o.value("chapters").toBool(true);
    s.chaptersFile = o.value("chaptersFile").toBool();
    s.separateAudio = o.value("separateAudio").toBool();
    s.keepEmptyStart = o.value("keepEmptyStart").toBool();
    // Older files know only the software encoder: keep it, so nothing changes for them
    s.encoder = videoEncoderFromId(o.value("encoder").toString(), VideoEncoder::Software);
    s.smartRender = o.value("smartRender").toBool(true);
    if (const auto oc = ColorSpace::outputFromId(o.value("outputColor").toString())) s.outputColor = *oc;
    if (const double mb = o.value("maxMb").toDouble(); mb > 0 && mb <= 1e6) s.maxMb = mb;
    return s;
}

bool RenderSettings::canEmbedSubtitles() const
{
    return kind() == RenderKind::Video; // the container decides the codec (an AVI gets none, see ExportWriter)
}

QString chaptersFilePath(const QString& path)
{
    const QFileInfo fi(path);
    return fi.dir().filePath(fi.completeBaseName() + QStringLiteral(".chapters.txt"));
}

bool RenderSettings::canChapters(const QString& path) const
{
    const RenderFormatInfo& f = renderFormat(format);
    if (f.kind != RenderKind::Video && f.kind != RenderKind::Audio) return false;
    static const QStringList withChapters{"mp4", "m4v", "mov", "mkv", "webm", "m4a", "mka"};
    const QString ext = path.isEmpty() ? QString(f.extension) : QFileInfo(path).suffix().toLower();
    return withChapters.contains(ext);
}

bool RenderSettings::takesSeparateAudio(const QString& extension)
{
    static const QStringList several{"mp4", "m4v", "mov", "mkv", "mka", "webm", "mxf", "nut"};
    return several.contains(extension.toLower());
}

bool RenderSettings::canSeparateAudio(const QString& path) const
{
    const RenderFormatInfo& f = renderFormat(format);
    if (!hasAudio() || (f.kind != RenderKind::Video && f.kind != RenderKind::Audio)) return false;
    return takesSeparateAudio(path.isEmpty() ? QString(f.extension) : QFileInfo(path).suffix());
}

bool RenderSettings::operator==(const RenderSettings& o) const
{
    const auto normSize = [](QSize s) { return s.isValid() && !s.isEmpty() ? s : QSize(); };
    return format == o.format && shortSide == o.shortSide && normSize(size) == normSize(o.size)
           && quality == o.quality && audioBitrateK == o.audioBitrateK && subtitles == o.subtitles
           && embedSubtitles == o.embedSubtitles && chapters == o.chapters && chaptersFile == o.chaptersFile
           && separateAudio == o.separateAudio && keepEmptyStart == o.keepEmptyStart
           && audioBits == o.audioBits && audioChannels == o.audioChannels && audioFormat == o.audioFormat
           && encoder == o.encoder && smartRender == o.smartRender && outputColor == o.outputColor
           && maxMb == o.maxMb && maxFps == o.maxFps && rateNum == o.rateNum
           && (rateNum <= 0 || rateDen == o.rateDen);
}

// --- Presets

const QVector<ShortPlatform>& shortPlatforms()
{
    // Longest upload that still counts as a short: YouTube Shorts 3 min (since October 2024), Instagram Reels 3 min
    // (since January 2025), TikTok 10 min in the app (longer only as a regular upload)
    static const QVector<ShortPlatform> list{
        {"youtube-shorts", "YouTube Shorts", "shorts", 180},
        {"instagram-reels", "Instagram Reels", "reels", 180},
        {"tiktok", "TikTok", "tiktok", 600},
    };
    return list;
}

const ShortPlatform* shortPlatform(const QString& idOrName)
{
    QString key;
    for (const QChar c : idOrName)
        if (c.isLetterOrNumber()) key += c.toLower();
    for (const ShortPlatform& p : shortPlatforms())
        for (const char* s : {p.id, p.name, p.alias}) {
            QString k;
            for (const QChar c : QString::fromLatin1(s))
                if (c.isLetterOrNumber()) k += c.toLower();
            if (k == key) return &p;
        }
    return nullptr;
}

namespace RenderPresets {

QVector<RenderPreset> builtins()
{
    auto make = [](const QString& id, const QString& name, const QString& format, int shortSide, int quality,
                   QSize size = {}) {
        RenderPreset p;
        p.id = id;
        p.name = name;
        p.builtin = true;
        p.settings.format = format;
        p.settings.shortSide = shortSide;
        p.settings.quality = quality;
        p.settings.size = size;
        return p;
    };
    // GIF: small and at 15 fps, otherwise the file gets huge
    RenderPreset gif = make("gif", T("Animiertes GIF (480p, 15 fps)"), "gif", 480, 0);
    gif.settings.rateNum = 15;
    gif.settings.rateDen = 1;
    QVector<RenderPreset> list{
        make("youtube-1080p", "YouTube 1080p", "h264", 1080, RenderSettings::kQualityWeb),
        make("youtube-4k", "YouTube 4K", "h264", 2160, RenderSettings::kQualityWeb),
        make("phone", T("Handy / Hochformat 9:16"), "h264", 0, RenderSettings::kQualityWeb, QSize(1080, 1920)),
    };
    // Shorts, Reels, TikTok: 1080 x 1920 H.264 (web quality: about 10 Mbit/s at 30 fps, 15 at 60), AAC 48 kHz
    // 320 kbit/s, the timeline's frame rate up to 60 (they play no more)
    for (const ShortPlatform& sp : shortPlatforms()) {
        RenderPreset p = make(sp.id, sp.name, "h264", 0, RenderSettings::kQualityWeb, QSize(1080, 1920));
        p.settings.maxFps = 60;
        p.hint = T("1080 × 1920, H.264, bis 60 fps, AAC 48 kHz; bis %1 min lang, Lautheit etwa %2 LUFS (vorher prüfen)")
                     .arg(int(sp.maxSeconds / 60))
                     .arg(int(sp.targetLufs));
        list << p;
    }
    list << make("small", T("Klein (zum Verschicken)"), "h264", 720, 2)
         << make("h265", T("H.265 (kleine Datei, hohe Qualität)"), "h265", 0, 0)
         << make("av1", T("AV1 (sehr kleine Datei)"), "av1", 0, 0)
         << make("prores", T("Hohe Qualität / Archiv (ProRes 422 HQ)"), "prores", 0, 0)
         << make("dnxhr", T("Schnitt-Austausch (DNxHR HQ)"), "dnxhr-hq", 0, 0) << gif
         << make("wav", T("Nur Audio (WAV)"), "wav", 0, 0)
         << make("flac", T("Nur Audio (FLAC, verlustfrei)"), "flac", 0, 0)
         << make("aac", T("Nur Audio (AAC)"), "aac", 0, 0) << make("mp3", T("Nur Audio (MP3)"), "mp3", 0, 0);
    return list;
}

QString userFile()
{
    return QDir(AppPaths::writable(QStandardPaths::AppConfigLocation)).filePath("render-presets.json");
}

QVector<RenderPreset> loadUser()
{
    QFile f(userFile());
    if (!f.open(QIODevice::ReadOnly)) return {};
    QVector<RenderPreset> list;
    for (const QJsonValue& v : QJsonDocument::fromJson(f.readAll()).object().value("presets").toArray()) {
        const QJsonObject o = v.toObject();
        RenderPreset p;
        p.name = o.value("name").toString().trimmed();
        if (p.name.isEmpty()) continue;
        p.settings = RenderSettings::fromJson(o.value("settings").toObject());
        list << p;
    }
    return list;
}

bool saveUser(const QVector<RenderPreset>& presets)
{
    QJsonArray arr;
    for (const RenderPreset& p : presets)
        if (!p.builtin) arr << QJsonObject{{"name", p.name}, {"settings", p.settings.toJson()}};
    QDir().mkpath(QFileInfo(userFile()).absolutePath());
    QSaveFile f(userFile());
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(QJsonDocument(QJsonObject{{"presets", arr}}).toJson(QJsonDocument::Indented));
    return f.commit();
}

QVector<RenderPreset> all()
{
    return builtins() + loadUser();
}

namespace {
// "YouTube Shorts" -> "youtubeshorts", "Phone / Vertical 9:16" -> "phonevertical916"
QString squeezed(const QString& s)
{
    QString out;
    for (const QChar c : s)
        if (c.isLetterOrNumber()) out += c.toLower();
    return out;
}
} // namespace

std::optional<RenderPreset> find(const QString& nameOrId)
{
    const QString key = squeezed(nameOrId);
    if (key.isEmpty()) return std::nullopt;
    const ShortPlatform* platform = shortPlatform(nameOrId);
    for (const RenderPreset& p : all())
        if (squeezed(p.name) == key || (!p.id.isEmpty() && squeezed(p.id) == key)
            || (platform && p.id == QLatin1String(platform->id)))
            return p;
    return std::nullopt;
}

} // namespace RenderPresets

// --- Queue

bool RenderJob::operator==(const RenderJob& o) const
{
    return id == o.id && path == o.path && preset == o.preset && settings == o.settings && size == o.size
           && inOut == o.inOut && sequence == o.sequence && review == o.review && from == o.from && to == o.to && status == o.status && message == o.message
           && renderMs == o.renderMs && encoderUsed == o.encoderUsed && sourceBitrateK == o.sourceBitrateK;
}

namespace {
const char* kStatusIds[] = {"queued", "rendering", "done", "failed", "canceled"};
}

namespace RenderQueueJson {

QJsonArray toJson(const QVector<RenderJob>& jobs)
{
    QJsonArray arr;
    for (const RenderJob& j : jobs) {
        QJsonObject o{{"id", j.id}, {"path", j.path}, {"settings", j.settings.toJson()},
                      {"status", kStatusIds[int(j.status)]}};
        if (!j.preset.isEmpty()) o["preset"] = j.preset;
        if (j.size.isValid() && !j.size.isEmpty()) {
            o["width"] = j.size.width();
            o["height"] = j.size.height();
        }
        if (j.sequence) o["sequence"] = j.sequence;
        if (j.review) o["review"] = true; // older versions render it as a normal export (no harm)
        if (j.inOut) {
            o["inOut"] = true;
            o["from"] = j.from;
            o["to"] = j.to;
        }
        if (!j.message.isEmpty()) o["message"] = j.message;
        if (j.renderMs > 0) o["renderMs"] = double(j.renderMs);
        if (!j.encoderUsed.isEmpty()) o["encoderUsed"] = j.encoderUsed;
        if (j.sourceBitrateK > 0) o["sourceBitrateK"] = j.sourceBitrateK;
        arr << o;
    }
    return arr;
}

QVector<RenderJob> fromJson(const QJsonArray& arr)
{
    QVector<RenderJob> jobs;
    for (const QJsonValue& v : arr) {
        const QJsonObject o = v.toObject();
        RenderJob j;
        j.id = std::clamp(o.value("id").toInt(), 0, 1 << 30); // edited by hand: the next id (+ 1) must still fit
        j.path = o.value("path").toString();
        if (j.path.isEmpty()) continue;
        if (j.id <= 0 || std::any_of(jobs.cbegin(), jobs.cend(), [&](const RenderJob& x) { return x.id == j.id; })) {
            int maxId = 0;
            for (const RenderJob& x : jobs) maxId = std::max(maxId, x.id);
            j.id = maxId + 1;
        }
        j.preset = o.value("preset").toString();
        j.settings = RenderSettings::fromJson(o.value("settings").toObject());
        const int w = o.value("width").toInt(), h = o.value("height").toInt();
        if (w > 0 && h > 0 && !j.settings.audioOnly()) // within the limits, as the settings' size
            j.size = QSize(std::clamp(w, kMinFrameSize, kMaxFrameSize), std::clamp(h, kMinFrameSize, kMaxFrameSize));
        j.sequence = std::max(0, o.value("sequence").toInt());
        j.review = o.value("review").toBool();
        j.inOut = o.value("inOut").toBool();
        if (j.inOut) {
            j.from = std::max(0, o.value("from").toInt());
            j.to = o.value("to").toInt(-1);
        }
        const QString st = o.value("status").toString();
        for (int i = 0; i < 5; ++i)
            if (st == QLatin1String(kStatusIds[i])) j.status = RenderStatus(i);
        if (j.status == RenderStatus::Rendering) j.status = RenderStatus::Queued;
        j.message = o.value("message").toString();
        j.renderMs = qint64(std::clamp(o.value("renderMs").toDouble(), 0.0, 1e15)); // beyond qint64 would be undefined
        j.encoderUsed = o.value("encoderUsed").toString();
        j.sourceBitrateK = std::clamp(o.value("sourceBitrateK").toInt(), 0, 10000000);
        jobs << j;
    }
    return jobs;
}

} // namespace RenderQueueJson

QString renderStatusText(const RenderJob& job)
{
    switch (job.status) {
    case RenderStatus::Queued: return T("Wartet");
    case RenderStatus::Rendering: return T("Rendert…");
    case RenderStatus::Done: {
        const qint64 s = (job.renderMs + 500) / 1000;
        return T("Fertig (%1)").arg(QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0')));
    }
    case RenderStatus::Failed: return job.message.isEmpty() ? T("Fehler") : T("Fehler: %1").arg(job.message);
    case RenderStatus::Canceled: return T("Abgebrochen");
    }
    return {};
}

QVector<RenderJob> moveRenderJobs(const QVector<RenderJob>& jobs, const QVector<int>& ids, int beforeId, int fixedId)
{
    QVector<RenderJob> moved, rest;
    int target = -1;         // index in rest to insert at (-1 = the end)
    bool reached = false;    // the drop target has been passed (a moved target: the next job that stays)
    for (const RenderJob& j : jobs) {
        if (j.id == beforeId) reached = true;
        if (ids.contains(j.id) && j.id != fixedId) {
            moved << j;
            continue;
        }
        if (reached && target < 0) target = int(rest.size());
        rest << j;
    }
    if (moved.isEmpty()) return jobs;
    if (target < 0) target = int(rest.size());
    for (int i = 0; i < moved.size(); ++i) rest.insert(target + i, moved[i]);
    return rest;
}

QString renderFileBaseName(const QString& name)
{
    // Readable replacements where one exists: "Mein Video: Teil 2" -> "Mein Video - Teil 2", "9:16" -> "9-16",
    // "Teil 1/2" -> "Teil 1-2"
    QString s;
    for (qsizetype i = 0; i < name.size(); ++i) {
        const QChar c = name[i];
        if (c.unicode() < 0x20) s += ' '; // tab, line break
        else if (c == ':') s += i + 1 < name.size() && name[i + 1].isSpace() ? QStringLiteral(" -") : QStringLiteral("-");
        else if (c == '/' || c == '\\') s += '-';
        else if (c == '"') s += '\'';
        else if (QStringLiteral("<>|?*").contains(c)) s += '_';
        else s += c;
    }
    s = s.simplified();
    if (s.size() > 200) s = s.left(200);
    // Nothing that reads as junk at the ends ("Teil 2?" -> "Teil 2", not "Teil 2_"); Windows drops a dot or space at the
    // end (another name than shown), a leading dot hides the file on Linux and macOS
    static const QString junk = QStringLiteral(". _-");
    while (!s.isEmpty() && junk.contains(s.back())) s.chop(1);
    while (!s.isEmpty() && junk.contains(s.front())) s.remove(0, 1);
    if (s.isEmpty()) return QStringLiteral("Export");
    // Windows device names are no files there, also with an extension ("NUL.mp4")
    const QString stem = s.section('.', 0, 0);
    const QString upper = stem.trimmed().toUpper();
    const bool device = QStringList{"CON", "PRN", "AUX", "NUL"}.contains(upper)
                        || (upper.size() == 4 && (upper.startsWith("COM") || upper.startsWith("LPT")) && upper[3] >= '1'
                            && upper[3] <= '9');
    if (device) s.insert(stem.size(), '_');
    return s;
}
