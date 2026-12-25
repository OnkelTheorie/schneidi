// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: check before export (core/ExportCheck.h) – a project timeline before rendering, or a rendered file
// before handing it over
#include "cli/AnalysisDetail.h"

#include "core/Automation.h"
#include "core/BrandKit.h"
#include "core/ChannelLayout.h"
#include "core/CodeTrust.h"
#include "engine/picture/CodeScene.h"
#include "core/CompGraph.h"
#include "core/EffectRegistry.h"
#include "core/ExportCheck.h"
#include "core/I18n.h"
#include "core/RenderJob.h"
#include "core/SfxSynth.h"
#include "core/TimelineOps.h"
#include "core/TimelineStory.h"
#include "core/TranscriptCut.h"
#include "engine/AudioAnalysis.h"
#include "engine/Bundle.h"
#include "engine/CheckMeasure.h"
#include "engine/HardwareEncoders.h"
#include "engine/MediaIndex.h"
#include "engine/MotionScan.h"
#include "engine/ReframeAnalysis.h"
#include "engine/picture/CustomEffects.h"
#include "engine/Snapshot.h"
#include "engine/video/Scan.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <cmath>
#include <mutex>
#include <thread>

namespace Cli::detail {

namespace {

double round1(double v) { return std::round(v * 10) / 10; }
constexpr int kMaxLoudnessRange = 15; // LU
QString num1(double v) { return QString::number(v, 'f', 1).replace('.', I18n::decimalPoint()); }

// Sound raised a lot (clip volume + track fader + compressor make-up + the track's volume curve, duel 17.11.: +21 dB on
// a phone recording): its noise comes up with it. A warning per track with a suggestion, not an error - a quiet
// recording may need it. Only recorded sound: the master fader is left out (check's own loudness fix raises it, which
// would then warn on every track), and so are music tracks, the SFX track, built-in sounds and spoken text (TTS)
constexpr double kBoostWarnDb = 15.0;

bool generatedSound(const QString& path)
{
    if (SfxSynth::parseCachedFile(path) || SfxSynth::recordedOfFile(path)) return true;
    const QFileInfo fi(path); // a `speak` file: "speech-….wav" in "<project>-tts" or the app's "tts" folder
    const QString dir = fi.dir().dirName();
    return fi.fileName().startsWith("speech-") && (dir.endsWith("-tts") || dir == "tts");
}

QVector<ExportCheck::Issue> boostIssues(const Timeline& tl, int from, int to,
                                        const std::function<bool(const QString&)>& hasPicture)
{
    QVector<ExportCheck::Issue> out;
    bool solo = false;
    for (const Track& t : tl.audio) solo = solo || t.solo;
    for (int k = 0; k < tl.audio.size(); ++k) {
        const Track& t = tl.audio[k];
        if (t.muted || (solo && !t.solo) || t.name == kSfxTrackName) continue;
        if (ExportCheck::soundRole(tl, k, hasPicture) == ExportCheck::SoundRole::Music) continue;
        const double around = t.volumeDb + (t.dynamics.on ? t.dynamics.makeupDb : 0.0);
        ExportCheck::Issue issue{ExportCheck::Severity::Warning, "audio_boost", {}};
        double most = 0;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.kind != ClipKind::Media || c.end() <= from || c.start >= to) continue;
            if (generatedSound(c.mediaPath)) continue;
            // The clip's loudest volume (a keyframed one: its largest key) and the curve's highest point over the clip
            double clipDb = c.volumeDb;
            for (const Keyframe& key : c.keys.value(AnimParam::Volume)) clipDb = std::max(clipDb, key.value);
            if (clipDb <= kMinVolumeDb) continue;
            double curve = 0;
            if (!t.volumeAuto.isEmpty()) {
                curve = Automation::valueAt(t.volumeAuto, c.start);
                curve = std::max(curve, Automation::valueAt(t.volumeAuto, c.end() - 1));
                for (const AutoPoint& p : t.volumeAuto)
                    if (p.frame >= c.start && p.frame < c.end()) curve = std::max(curve, p.db);
            }
            const double gain = clipDb + around + curve;
            if (gain < kBoostWarnDb) continue;
            if (issue.clips.isEmpty()) issue.clip = c.id, issue.from = std::max(from, c.start), issue.to = 0;
            issue.clips << c.id;
            issue.from = std::min(issue.from, std::max(from, c.start));
            issue.to = std::max(issue.to, std::min(to, c.end()));
            most = std::max(most, gain);
        }
        if (issue.clips.isEmpty()) continue;
        issue.message = T("Ton auf A%1 um +%2 dB angehoben: das Rauschen der Aufnahme kommt mit hoch (Handy) – "
                          "Rauschen entfernen (clean_voice) oder weniger anheben")
                            .arg(k + 1)
                            .arg(num1(most));
        out << issue;
    }
    return out;
}

// Loudness targets of deliveries that are no short (`for`): spoken word (podcast norm, AES TD1008 / Apple, Spotify:
// -16, loud enough for YouTube too), YouTube and the web (-14), broadcast (EBU R128: -23, true peak -1)
struct Delivery {
    const char* id;
    const char* name;
    double targetLufs;
};
constexpr Delivery kDeliveries[] = {{"podcast", "Podcast", -16}, {"youtube", "YouTube", -14}, {"web", "Web", -14},
                                    {"broadcast", "Broadcast (EBU R128)", -23}};

ExportCheck::Options options(const QJsonObject& a)
{
    ExportCheck::Options o;
    // "for", not "platform": QGuiApplication takes --platform from the command line
    if (a.contains("for")) {
        const QString want = a["for"].toString().trimmed().toLower();
        const auto delivery = std::find_if(std::begin(kDeliveries), std::end(kDeliveries),
                                           [&want](const Delivery& d) { return want == QLatin1String(d.id); });
        if (delivery != std::end(kDeliveries)) {
            o.targetLufs = delivery->targetLufs;
        } else if (const ShortPlatform* p = shortPlatform(want)) {
            o.maxLengthS = p->maxSeconds;
            o.platform = QString::fromLatin1(p->name);
            o.targetLufs = p->targetLufs;
            o.maxTruePeakDb = p->maxTruePeakDb;
        } else {
            QStringList ids;
            for (const ShortPlatform& sp : shortPlatforms()) ids << sp.alias;
            for (const Delivery& d : kDeliveries) ids << d.id;
            fail("BAD_ARGUMENT", "for must be " + ids.join(", ") + " (the platform)");
        }
    }
    if (a.contains("target_lufs")) o.targetLufs = a["target_lufs"].toDouble();
    if (a.contains("max_still_s")) {
        o.maxStillS = a["max_still_s"].toDouble();
        if (!(o.maxStillS >= 0.5 && o.maxStillS <= 600)) fail("BAD_ARGUMENT", "max_still_s must be between 0.5 and 600");
    }
    return o;
}

// Sound of a project range or a file: peaks per frame + loudness, measured with the same engine as `loudness`
struct Measured {
    std::vector<float> peaks;
    AudioAnalysis::Loudness loudness;
};

QJsonObject measuredJson(const Measured& m)
{
    if (m.loudness.integrated <= -200) return {{"sound", false}};
    return {{"integrated_lufs", round1(m.loudness.integrated)}, {"true_peak_db", round1(m.loudness.truePeakDb)},
            {"range_lu", round1(m.loudness.range)}};
}

// Black and frozen picture in a rendered file, in-process on a small copy (engine/video/Scan) with the rules of
// ffmpeg's blackdetect (d=1, pix_th=0.10: 98 % of the pixels at most 10 % above black, for 1 s) and freezedetect
// (n=-60dB, d=3: all planes together differ from the run's first picture by at most 0.1 % on average, for 3 s)
QVector<ExportCheck::Issue> pictureOfFileOwn(const MediaSource& m, Context& ctx, double progressFrom, double progressTo)
{
    const ProjectFormat& f = m.format;
    struct Sample {
        double seconds;
        bool black, still;
    };
    std::vector<Sample> samples;
    std::mutex mutex;
    // Still = like the reference picture, the first of the run (ffmpeg's freezedetect), not like the one before: a
    // slow gradient or pan changes less than the limit from picture to picture but drifts away (04: "frozen" x7 on a
    // moving background). Each thread keeps its reference; a new time range (previous is not the picture it saw
    // last) starts from `previous`.
    struct Reference {
        uint64_t scan = 0;
        double last = -1;
        int w = 0, h = 0;
        std::vector<uint8_t> planes[3];
    };
    static std::atomic<uint64_t> scans{0};
    const uint64_t scanId = ++scans;
    thread_local Reference ref;
    const auto keep = [](Reference& r, const Video::Scan::Frame& fr) {
        r.w = fr.width, r.h = fr.height;
        for (int p = 0; p < 3; ++p) {
            const int w = p ? (fr.width + 1) / 2 : fr.width, h = p ? (fr.height + 1) / 2 : fr.height;
            r.planes[p].resize(size_t(w) * h);
            for (int y = 0; y < h; ++y)
                std::memcpy(r.planes[p].data() + size_t(y) * w, fr.data[p] + size_t(y) * size_t(fr.linesize[p]), size_t(w));
        }
    };
    Video::Scan::Options o;
    o.width = 320;
    o.height = -2;
    o.format = AV_PIX_FMT_YUV420P;
    const Video::Scan::Result r = Video::Scan::run(
        m.info.path, o,
        [&](const Video::Scan::Frame& fr, const Video::Scan::Frame* previous) {
            const int limit = fr.fullRange ? int(0.10 * 255) : int(16 + 0.10 * (235 - 16));
            int64_t dark = 0;
            for (int y = 0; y < fr.height; ++y) {
                const uint8_t* row = fr.data[0] + size_t(y) * size_t(fr.linesize[0]);
                for (int x = 0; x < fr.width; ++x) dark += row[x] <= limit;
            }
            const bool black = dark >= 0.98 * fr.width * fr.height;
            if (previous && (ref.scan != scanId || std::abs(ref.last - previous->seconds) > 1e-9 || ref.w != fr.width
                             || ref.h != fr.height)) {
                ref.scan = scanId;
                keep(ref, *previous);
            }
            // ffmpeg's measure: the difference of all planes together per pixel, in 1/256 (not each plane on its
            // own: against the run's first picture the chroma of a re-encoded still drifts more than its luma, a
            // still of 3.5 s was found 6 pictures late)
            bool still = previous != nullptr;
            if (still) {
                uint64_t sad = 0, count = 0;
                for (int p = 0; p < 3; ++p) {
                    const int w = p ? (fr.width + 1) / 2 : fr.width, h = p ? (fr.height + 1) / 2 : fr.height;
                    for (int y = 0; y < h; ++y) {
                        const uint8_t* a = fr.data[p] + size_t(y) * size_t(fr.linesize[p]);
                        const uint8_t* b = ref.planes[p].data() + size_t(y) * w;
                        for (int x = 0; x < w; ++x) sad += uint64_t(std::abs(int(a[x]) - int(b[x])));
                    }
                    count += uint64_t(w) * uint64_t(h);
                }
                still = double(sad) / (double(count) * 256.0) <= 0.001; // -60 dB
            }
            if (!still) {
                ref.scan = scanId;
                keep(ref, fr);
            }
            ref.last = fr.seconds;
            std::lock_guard lock(mutex);
            samples.push_back({fr.seconds, black, still});
        },
        goOn([&](double p) {
            if (ctx.progress) ctx.progress(progressFrom + (progressTo - progressFrom) * p);
        }));
    failIfCanceled();
    if (!r.ok) fail("DECODE_FAILED", "could not read the video of " + m.info.path + ": " + r.error);
    std::sort(samples.begin(), samples.end(), [](const Sample& a, const Sample& b) { return a.seconds < b.seconds; });

    QVector<ExportCheck::Issue> out;
    const auto frame = [&f](double s) { return int(std::lround(s * f.rate.fps())); };
    const double end = m.info.length / f.rate.fps();
    double blackFrom = -1, stillFrom = -1;
    const auto black = [&](double a, double b) {
        if (b - a < 1.0) return;
        const int a0 = frame(a), b0 = std::min(m.info.length, frame(b));
        out << ExportCheck::Issue{ExportCheck::Severity::Warning, "black_file",
                                  T("%1 s schwarzes Bild").arg(num1(seconds(b0 - a0, f))), a0, b0};
    };
    QVector<ExportCheck::Issue> frozenList;
    const auto frozen = [&](double a, double b, bool toEnd) {
        if (b - a < 3.0) return;
        const int a0 = frame(a), b0 = toEnd ? m.info.length : frame(b);
        frozenList << ExportCheck::Issue{ExportCheck::Severity::Info, "frozen",
                                         T("%1 s Standbild (nichts bewegt sich)").arg(num1(seconds(b0 - a0, f))), a0, b0};
    };
    for (size_t i = 0; i < samples.size(); ++i) {
        const Sample& s = samples[i];
        if (s.black && blackFrom < 0) blackFrom = s.seconds;
        if (!s.black && blackFrom >= 0) {
            black(blackFrom, s.seconds);
            blackFrom = -1;
        }
        // A still run starts at the picture the next ones equal
        if (s.still && stillFrom < 0) stillFrom = i > 0 ? samples[i - 1].seconds : s.seconds;
        if (!s.still && stillFrom >= 0) {
            frozen(stillFrom, s.seconds, false);
            stillFrom = -1;
        }
    }
    if (blackFrom >= 0) black(blackFrom, end);
    if (stillFrom >= 0) frozen(stillFrom, end, true);
    // ffmpeg's log order: the black ones as they end, the frozen ones after (both in time order)
    return out + frozenList;
}

// The same with ffmpeg's blackdetect/freezedetect (SCHNEIDI_ANALYSIS=ffmpeg, comparison)
QVector<ExportCheck::Issue> pictureOfFile(const MediaSource& m, Context& ctx, double progressFrom, double progressTo)
{
    if (!ffmpegAnalysis()) return pictureOfFileOwn(m, ctx, progressFrom, progressTo);
    QVector<ExportCheck::Issue> out;
    const ProjectFormat& f = m.format;
    QProcess ff;
    ff.setProgram(Bundle::tool("ffmpeg"));
    ff.setArguments({"-hide_banner", "-nostdin", "-nostats", "-loglevel", "info", "-i", m.info.path, "-map", "0:v:0",
                     "-an", "-sn", "-vf",
                     "setpts=PTS-STARTPTS,scale=320:-2,blackdetect=d=1:pix_th=0.10,freezedetect=n=-60dB:d=3",
                     "-f", "null", "-", "-progress", "pipe:1"});
    ff.start();
    if (!ff.waitForStarted()) fail("TOOL_MISSING", "ffmpeg not found (needed to check the picture)");
    const double total = m.info.length / f.rate.fps();
    QByteArray log;
    while (ff.state() != QProcess::NotRunning) {
        ff.waitForReadyRead(200);
        log += ff.readAllStandardError();
        for (const QByteArray& line : ff.readAllStandardOutput().split('\n'))
            if (line.startsWith("out_time_us=") && ctx.progress && total > 0)
                ctx.progress(progressFrom + (progressTo - progressFrom) * std::clamp(line.mid(12).toDouble() / 1e6 / total, 0.0, 1.0));
    }
    log += ff.readAllStandardError();
    if (ff.exitStatus() != QProcess::NormalExit || ff.exitCode() != 0)
        fail("DECODE_FAILED", "ffmpeg could not read the video: " + QString::fromUtf8(log.right(400)).trimmed());

    const auto frame = [&f](double s) { return int(std::lround(s * f.rate.fps())); };
    static const QRegularExpression blackRe("black_start:([0-9.]+) black_end:([0-9.]+)"),
        freezeStartRe("freeze_start: ([0-9.]+)"), freezeEndRe("freeze_end: ([0-9.]+)");
    int freezeStart = -1;
    const auto frozen = [&](int a, int b) {
        out << ExportCheck::Issue{ExportCheck::Severity::Info, "frozen",
                                  T("%1 s Standbild (nichts bewegt sich)").arg(num1(seconds(b - a, f))), a, b};
    };
    for (const QString& line : QString::fromUtf8(log).split('\n')) {
        if (const auto b = blackRe.match(line); b.hasMatch()) {
            const int a0 = frame(b.captured(1).toDouble()), b0 = std::min(m.info.length, frame(b.captured(2).toDouble()));
            out << ExportCheck::Issue{ExportCheck::Severity::Warning, "black_file",
                                      T("%1 s schwarzes Bild").arg(num1(seconds(b0 - a0, f))), a0, b0};
        } else if (const auto s = freezeStartRe.match(line); s.hasMatch()) {
            freezeStart = frame(s.captured(1).toDouble());
        } else if (const auto e = freezeEndRe.match(line); e.hasMatch() && freezeStart >= 0) {
            frozen(freezeStart, frame(e.captured(1).toDouble()));
            freezeStart = -1;
        }
    }
    if (freezeStart >= 0) frozen(freezeStart, m.info.length); // still frozen at the end
    return out;
}

QJsonObject issueJson(const ExportCheck::Issue& i, const ProjectFormat& f)
{
    QJsonObject o{{"severity", ExportCheck::severityId(i.severity)}, {"check", i.check}, {"message", i.message}};
    if (i.from >= 0) {
        const QJsonObject r = range(i.from, i.to, f);
        for (auto it = r.begin(); it != r.end(); ++it) o[it.key()] = it.value();
    }
    if (i.clip) o["clip"] = i.clip;
    if (i.at >= 0) {
        o["at"] = i.at;
        o["at_s"] = seconds(i.at, f);
    }
    if (!i.clips.isEmpty()) {
        QJsonArray clips;
        for (int id : i.clips) clips << id;
        o["clips"] = clips;
    }
    if (i.check == QLatin1String("bars") && (i.clip > 0 || !i.clips.isEmpty())) {
        QJsonArray ids;
        if (!i.clips.isEmpty())
            for (int id : i.clips) ids << id;
        else
            ids << i.clip;
        o["fix"] = QJsonObject{{"op", "reframe"}, {"clips", ids}};
        o["alternative"] = QJsonObject{{"op", "transform"}, {"clips", ids}, {"fit", "blur"}};
    }
    return o;
}

// The Deliver page's Fix button as ops for `edit`: the model applies them instead of judging the numbers itself
// (a small one called a true peak of -0.1 dBTP "ok for H.264"). Empty when nothing can be fixed safely. The master
// level goes to the target by measuring (mixer target_lufs, loudnessOps), not by the plain difference: the limiter
// takes part of a raise on peaky sound, and any music fader reduction runs before it so it measures the new balance.
QJsonObject fixJson(const ExportCheck::Fix& fix, const QVector<ExportCheck::Issue>& issues, const ProjectFormat& f,
                    const QJsonValue& timeline, double targetLufs)
{
    if (!fix.any()) return {};
    QStringList what;
    QJsonArray ops;
    if (!timeline.isUndefined() && !timeline.isNull()) ops << QJsonObject{{"op", "timeline"}, {"timeline", timeline}};

    // 1. Subtitles first (before any gap ripple shifts frame positions)
    QJsonArray removeIds;
    QVector<const ExportCheck::SubtitleFix*> emittedSubs;
    int trimmedSubs = 0;
    for (const ExportCheck::SubtitleFix& sf : fix.subtitles) {
        if (sf.cueId <= 0) continue; // CLI ops identify cues by id
        emittedSubs << &sf;
        if (sf.remove) {
            removeIds << sf.cueId;
        } else {
            ops << QJsonObject{{"op", "subtitle"}, {"id", sf.cueId}, {"to", sf.newEnd}};
            ++trimmedSubs;
        }
    }
    if (!removeIds.isEmpty()) ops << QJsonObject{{"op", "delete"}, {"clips", removeIds}};

    // 2. Gaps: `what` in timeline order, `ops` from right to left so earlier gap frames stay valid
    for (const ExportCheck::GapFix& g : fix.gaps) {
        what << (g.extend ? QString("extend still clip %1 to %2").arg(g.clip).arg(tc(g.to, f))
                          : QString("close gap at %1 (ripple)").arg(tc(g.from, f)));
    }
    for (auto it = fix.gaps.crbegin(); it != fix.gaps.crend(); ++it) {
        if (it->extend) ops << QJsonObject{{"op", "trim"}, {"clip", it->clip}, {"edge", "end"}, {"by", it->to - it->from}};
        else ops << QJsonObject{{"op", "delete_range"}, {"from", it->from}, {"to", it->to}, {"gap", true}};
    }
    if (trimmedSubs > 0)
        what << (trimmedSubs == 1 ? QStringLiteral("shorten 1 subtitle to the end")
                                  : QString("shorten %1 subtitles to the end").arg(trimmedSubs));
    if (!removeIds.isEmpty())
        what << (removeIds.size() == 1 ? QStringLiteral("remove 1 subtitle past the end")
                                       : QString("remove %1 subtitles past the end").arg(removeIds.size()));

    // 3. Music track faders (before master target_lufs so loudness is measured with the new balance)
    for (const ExportCheck::MusicFix& m : fix.music) {
        const QString tr = trackShortName({TrackKind::Audio, m.track});
        const QString db = std::abs(m.change - std::round(m.change)) < 0.05 ? QString::number(m.change, 'f', 0)
                                                                            : QString::number(m.change, 'f', 1);
        what << QString("lower music %1 by %2 dB (to %3 dB)").arg(tr, db, QString::number(m.volumeDb, 'f', 1));
        ops << QJsonObject{{"op", "mixer"}, {"track", tr}, {"volume_db", m.volumeDb}};
    }

    // 4. Master limiter and loudness target
    if (fix.sound.limiter) what << QString("master limiter on at %1 dBTP").arg(fix.sound.ceiling, 0, 'f', 1);
    if (fix.sound.level) {
        what << QString("master to %1 LUFS (about %2%3 dB, measured after the limiter)")
                    .arg(targetLufs, 0, 'f', 1)
                    .arg(fix.sound.change > 0 ? "+" : "")
                    .arg(fix.sound.change, 0, 'f', 1);
        for (const QJsonValue& op : loudnessOps(QJsonValue(), targetLufs, fix.sound.limiter, fix.sound.ceiling))
            ops << op;
    } else if (fix.sound.limiter) {
        ops << QJsonObject{{"op", "mixer"}, {"track", "master"}, {"limiter", true}, {"limiter_db", fix.sound.ceiling}};
    }

    const int baseOps = (!timeline.isUndefined() && !timeline.isNull()) ? 1 : 0;
    if (ops.size() <= baseOps || what.isEmpty()) return {};

    // Which issue check ids the emitted ops really resolve completely (for `short` and callers)
    QJsonArray solved;
    const auto hasCheck = [&issues](const char* id) {
        return std::any_of(issues.begin(), issues.end(), [id](const ExportCheck::Issue& i) { return i.check == id; });
    };
    if (!fix.gaps.isEmpty()) {
        const bool allFixed = std::all_of(issues.begin(), issues.end(), [&fix](const ExportCheck::Issue& i) {
            if (i.check != QLatin1String("black")) return true;
            return std::any_of(fix.gaps.begin(), fix.gaps.end(),
                               [&i](const ExportCheck::GapFix& g) { return g.from == i.from && g.to == i.to; });
        });
        if (allFixed) solved << QStringLiteral("black");
    }
    if (!emittedSubs.isEmpty()) {
        const bool allFixed = std::all_of(issues.begin(), issues.end(), [&emittedSubs](const ExportCheck::Issue& i) {
            if (i.check != QLatin1String("subtitle_end")) return true;
            return std::any_of(emittedSubs.begin(), emittedSubs.end(), [&i](const ExportCheck::SubtitleFix* s) {
                return i.clip > 0 ? s->cueId == i.clip : (s->from == i.from && s->to == i.to);
            });
        });
        if (allFixed) solved << QStringLiteral("subtitle_end");
    }
    const auto musicSolved = [&](const char* checkId) {
        bool any = false;
        for (const ExportCheck::Issue& i : issues) {
            if (i.check != QLatin1String(checkId)) continue;
            any = true;
            if (i.tracks.isEmpty()) return false;
            const double want = i.dropDb > 0 ? i.dropDb : ExportCheck::kDefaultMusicDropDb;
            for (int tr : i.tracks) {
                const auto it = std::find_if(fix.music.begin(), fix.music.end(),
                                             [tr](const ExportCheck::MusicFix& m) { return m.track == tr; });
                if (it == fix.music.end() || -it->change + 0.1 < want) return false;
            }
        }
        return any;
    };
    if (musicSolved("under_music")) solved << QStringLiteral("under_music");
    if (musicSolved("music_loud")) solved << QStringLiteral("music_loud");
    if (fix.sound.limiter) {
        if (hasCheck("clipping")) solved << QStringLiteral("clipping");
        if (hasCheck("true_peak")) solved << QStringLiteral("true_peak");
    }
    if (fix.sound.level && hasCheck("loudness")) solved << QStringLiteral("loudness");

    QJsonObject out{{"what", what.join(", ")},
                    {"ops", ops},
                    {"how", "apply with `edit` (one undo step), then `check` again"}};
    if (!solved.isEmpty()) out["fixes"] = solved;
    return out;
}

// Spoken word: every heard audio track with clips carries a voice by its name (Stimme, Mikrofon, Discord …) or is
// music, at least one is a voice (the podcast start template, a talk edit, a Discord call)
bool spokenWord(const Timeline& tl)
{
    bool voice = false;
    const bool solo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& t) { return t.solo; });
    static const char* const voiceWords[] = {"voice", "stimme", "sprache", "speech", "mic", "mikro", "discord",
                                             "teamspeak", "podcast", "interview", "talk", "narrat", "kommentar",
                                             "comment", "host", "gast", "guest", "sprecher", "speaker", "voix", "voz",
                                             "głos", "голос"};
    for (int i = 0; i < tl.audio.size(); ++i) {
        const Track& t = tl.audio[i];
        if (t.muted || (solo && !t.solo) || t.name == kSfxTrackName) continue;
        if (std::none_of(t.clips.begin(), t.clips.end(), [](const Clip& c) { return c.enabled; })) continue;
        if (ExportCheck::soundRole(tl, i, [](const QString&) { return false; }) == ExportCheck::SoundRole::Music) continue;
        const QString n = t.name.toLower();
        if (std::none_of(std::begin(voiceWords), std::end(voiceWords),
                         [&n](const char* w) { return n.contains(QString::fromUtf8(w)); }))
            return false;
        voice = true;
    }
    return voice;
}

constexpr int kMaxListed = 50;   // still stretches in the answer
constexpr int kMaxSuggested = 60; // break points in `suggest`

QJsonValue round2(double v) { return std::round(v * 100) / 100; }

// Pace of the range: changes per second, the longest stretch without one, the curve, per story section
QJsonObject paceJson(const ExportCheck::Pace& p, const ProjectFormat& f)
{
    QJsonObject kinds;
    for (const ExportCheck::Change& c : p.changes) {
        const QString k = QString::fromLatin1(ExportCheck::changeKindId(c.kind));
        kinds[k] = kinds[k].toInt() + 1;
    }
    // At most kMaxListed still stretches listed (a long static podcast has hundreds), still_count says how many
    QJsonArray still, curve, sections;
    for (const ExportCheck::Stretch& s : p.still)
        if (still.size() < kMaxListed) still << range(s.from, s.to, f);
    for (double v : p.curve) curve << v;
    for (const ExportCheck::SectionPace& sp : p.sections) {
        QJsonObject o{{"kind", TimelineStory::kindName(sp.section.kind)},
                      {"from_s", seconds(sp.section.from, f)},
                      {"to_s", seconds(sp.section.to, f)},
                      {"changes_per_s", round2(sp.changesPerS)},
                      {"longest_s", seconds(sp.longest.length(), f)},
                      {"longest_at_s", seconds(sp.longest.from, f)}};
        if (!sp.section.name.isEmpty()) o["name"] = sp.section.name;
        sections << o;
    }
    QJsonObject o{{"changes", int(p.changes.size())},
                  {"kinds", kinds},
                  {"changes_per_s", round2(p.changesPerS)},
                  {"longest_s", seconds(p.longest.length(), f)},
                  {"at", p.longest.from},
                  {"at_s", seconds(p.longest.from, f)},
                  {"at_tc", tc(p.longest.from, f)},
                  {"still", still},
                  {"still_count", int(p.still.size())},
                  {"curve_step_s", p.curveStepS},
                  {"curve", curve}};
    if (!sections.isEmpty()) o["sections"] = sections;
    return o;
}

// Ways to break the still stretches, as ops for `edit` with a reason each: a mild punch-in (accent) where a picture
// is, and as an alternative the words spoken there as a text. Creative suggestions, never applied by `check` or
// `short` itself (unlike `fix`). Empty when nothing is too still.
QJsonObject suggestJson(const ExportCheck::Pace& p, const Timeline& tl, const QVector<TranscriptCut::Word>& words,
                        const ProjectFormat& f, const ExportCheck::Options& o, const QJsonValue& timeline)
{
    QJsonArray ops, texts;
    int points = 0;
    bool limited = false;
    for (const ExportCheck::Stretch& s : p.still) {
        QVector<int> at = ExportCheck::breakPoints(tl, s, f, o);
        if (points + at.size() > kMaxSuggested) {
            at.resize(std::max(0, kMaxSuggested - points));
            limited = true;
        }
        if (at.isEmpty()) continue;
        const QString why = QString("pace_slow: %1 s without a cut, zoom or text from %2")
                                .arg(seconds(s.length(), f))
                                .arg(tc(s.from, f));
        QJsonArray times;
        for (int x : at) times << x;
        ops << QJsonObject{{"op", "accent"}, {"at", times}, {"preset", "punch"}, {"strength", 0.5},
                           {"why", why + " - a mild punch-in"}};
        points += at.size();
        const int span = int(std::lround(1.5 * f.rate.fps()));
        for (int x : at) {
            QStringList said;
            for (const TranscriptCut::Word& w : words)
                if (w.from >= x && w.from < x + span && said.size() < 5) said << w.text.trimmed();
            if (said.isEmpty()) continue;
            texts << QJsonObject{{"op", "title"}, {"text", said.join(' ')}, {"at", x}, {"duration", span},
                                 {"why", why + " - the words spoken there as a text"}};
        }
    }
    if (ops.isEmpty()) return {};
    const bool named = !timeline.isUndefined() && !timeline.isNull();
    if (named) ops.prepend(QJsonObject{{"op", "timeline"}, {"timeline", timeline}});
    QJsonObject out{{"what", QString("mild punch-in (accent punch, strength 0.5) at %1 points in %2 still stretches")
                                 .arg(points)
                                 .arg(ops.size() - (named ? 1 : 0))},
                    {"ops", ops},
                    {"how", "a creative suggestion, not applied by `check` or `short`: apply with `edit` (one undo "
                            "step) if it suits the video - or cut, zoom or add text yourself - then `check` again"}};
    if (limited)
        out["limited"] = QString("only the first %1 points: the video is still for long stretches - more cuts, "
                                 "b-roll or a calmer pace on purpose?")
                             .arg(kMaxSuggested);
    if (!texts.isEmpty()) {
        if (named) texts.prepend(QJsonObject{{"op", "timeline"}, {"timeline", timeline}});
        out["text_ops"] = texts;
    }
    return out;
}

// Impact hints (core/ExportCheck.h): at most this many seconds of material are looked at for movement
constexpr double kMaxScanned = 300;
constexpr double kShortSound = 5.0;   // s: an audio clip no longer than this counts as a sound effect
constexpr double kFigureWindow = 1.5; // s of movement that show where the figure is
constexpr float kHeardPeak = 0.01f;   // -40 dBFS

// The movement of each shot's source range, for impactHints. Measured in the background while check does the rest
// (decoding and mixing are its long waits), several files at once. It ends early with the check: canceled, or failed
// before it asked for the result (the future waits for its thread)
struct Movement {
    struct Stop {
        std::shared_ptr<std::atomic<bool>> flag = std::make_shared<std::atomic<bool>>(false);
        Stop() = default;
        Stop(Stop&&) = default; // (the moved-from one has no flag)
        ~Stop() { if (flag) *flag = true; }
    };
    QVector<Clip> shots;
    QVector<std::optional<ReframeAnalysis::Need>> seen; // what each clip itself shows
    std::future<QVector<std::optional<MotionScan::Result>>> scans;
    Stop stop; // after scans: goes first
};

Movement measureMovement(Session& s, const Timeline& tl, int from, int to, const ProjectFormat& f)
{
    Movement out;
    out.shots = ExportCheck::mainShots(tl, from, to);
    const QVector<Clip>& shots = out.shots;
    QVector<std::optional<ReframeAnalysis::Need>>& seen = out.seen;
    QVector<std::optional<ReframeAnalysis::Need>> needs;
    const double fps = f.rate.fps();
    double budget = kMaxScanned;
    for (const Clip& c : shots) {
        const MediaInfo* m = s.project.mediaInfo(c.mediaPath);
        std::optional<ReframeAnalysis::Need> n;
        if (m && m->hasVideo && !m->isImage && !c.freeze) n = ReframeAnalysis::need(c, f.rate, m->length);
        seen << n;
        // A short file is looked at as a whole (a figure that holds still in the clip moves before or after it), once
        // for all its clips
        if (n && m->length / fps <= MotionScan::kMaxSeconds) n->from = 0, n->to = m->length / fps;
        if (n && n->to - n->from > MotionScan::kMaxSeconds) n.reset();
        const bool again = n && std::any_of(needs.begin(), needs.end(), [&n](const auto& o) {
                               return o && o->file == n->file && o->from == n->from && o->to == n->to;
                           });
        if (n && !again && (budget -= n->to - n->from) < 0) n.reset();
        needs << n;
    }
    out.scans = std::async(std::launch::async, [needs, stop = out.stop.flag] {
        QVector<std::optional<MotionScan::Result>> scans(needs.size());
        std::atomic<int> next{0};
        // The first clip of each range measures it; the others take it from the cache afterwards
        QVector<int> first;
        for (int i = 0; i < needs.size(); ++i) {
            const auto same = [&](int k) {
                return needs[k]->file == needs[i]->file && needs[k]->from == needs[i]->from && needs[k]->to == needs[i]->to;
            };
            if (needs[i] && std::none_of(first.begin(), first.end(), same)) first << i;
        }
        const auto work = [&] {
            for (int k; (k = next++) < first.size() && !*stop;)
                scans[first[k]] = MotionScan::scan(needs[first[k]]->file, needs[first[k]]->from, needs[first[k]]->to, stop.get());
        };
        std::vector<std::thread> pool;
        for (int k = 1; k < std::min(8, int(std::thread::hardware_concurrency())); ++k) pool.emplace_back(work);
        work();
        for (std::thread& t : pool) t.join();
        for (int i = 0; i < needs.size(); ++i)
            for (int k : first)
                if (k != i && needs[i] && needs[k]->file == needs[i]->file && needs[k]->from == needs[i]->from
                    && needs[k]->to == needs[i]->to)
                    scans[i] = scans[k];
        return scans;
    });
    return out;
}

// The answer's `hints`: every shot framed the same, strong moments without a sound, too much text. Ideas with ready
// ops, never findings and never part of `fix`. withSound false: no sound is measured, so no hint about sounds.
QJsonArray impactHints(Session& s, const Timeline& tl, int from, int to, const ProjectFormat& f, bool withSound,
                       Movement movement)
{
    const double fps = f.rate.fps();
    const QVector<Clip>& shots = movement.shots;
    const auto& seen = movement.seen;
    while (movement.scans.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) failIfCanceled();
    const QVector<std::optional<MotionScan::Result>> scans = movement.scans.get();

    // The recordings' own sound (with its peaks) and the sound effects
    const bool solo = std::any_of(tl.audio.begin(), tl.audio.end(), [](const Track& t) { return t.solo; });
    QVector<int> effects;
    QVector<std::pair<Clip, std::vector<float>>> recorded;
    for (const Track& t : tl.audio) {
        if (t.muted || (solo && !t.solo)) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled || c.end() <= from || c.start >= to || c.volumeDb <= kMinVolumeDb) continue;
            const MediaInfo* m = s.project.mediaInfo(c.mediaPath);
            const bool own = m && m->hasVideo && !generatedSound(c.mediaPath) && t.name != kSfxTrackName;
            if (!own) {
                if (t.name == kSfxTrackName || generatedSound(c.mediaPath) || c.length() <= kShortSound * fps)
                    effects << c.start;
            } else {
                const auto peaks = AudioAnalysis::clipFramePeaks(f, c, goOn());
                failIfCanceled(); // (stopped halfway it has none, or only the first part)
                if (peaks) recorded << std::pair{c, *peaks};
            }
        }
    }
    const auto heard = [&recorded](int frame, const QString& file) {
        for (const auto& [c, peaks] : recorded) {
            const int k = frame - c.start;
            if ((file.isEmpty() || c.mediaPath == file) && k >= 0 && k < int(peaks.size()) && peaks[size_t(k)] > kHeardPeak)
                return true;
        }
        return false;
    };
    int audible = 0;
    for (int fr = from; fr < to && !recorded.isEmpty(); ++fr) audible += heard(fr, {});
    const double audibleShare = double(audible) / std::max(1, to - from);
    // People talking or a recording that is heard speaks for itself: what moves there (a mouth) is no figure to frame
    const bool speaks = spokenWord(tl) || audibleShare > ExportCheck::kAudibleShare;

    QVector<ExportCheck::Hint> hints;
    QVector<ExportCheck::HintShot> looks;
    for (int i = 0; i < shots.size(); ++i) {
        ExportCheck::HintShot look{shots[i], {}, {}};
        if (scans[i] && seen[i]) {
            // Where it moves while the clip plays (at least kFigureWindow), else anywhere nearby
            const double middle = (seen[i]->from + seen[i]->to) / 2;
            const double half = std::max(seen[i]->to - seen[i]->from, kFigureWindow) / 2;
            look.figure = scans[i]->figure(middle - half, middle + half);
            look.source = scans[i]->source;
        }
        looks << look;
    }
    if (!speaks)
        if (const auto h = ExportCheck::framingSame(looks, f)) hints << *h;

    if (withSound && !speaks) {
        QVector<ExportCheck::HintMoment> moments;
        for (int i = 0; i < shots.size(); ++i) {
            const Clip& c = shots[i];
            if (!scans[i] || c.isRetimed()) continue; // a retimed clip's moments are not mapped
            const MotionScan::Result& r = *scans[i];
            const auto timelineFrame = [&](double sourceSeconds) {
                return c.start + int(std::lround(sourceSeconds * fps)) - c.in;
            };
            const auto onScreen = [&](int frame) {
                return frame >= std::max(from, c.start) && frame < std::min(to, c.end());
            };
            // The strongest moment of what is shown (mean of 3 pairs)
            double best = 0;
            int at = -1;
            for (int k = 0; k < r.moving.size(); ++k) {
                const int frame = timelineFrame(r.from + k * r.step);
                if (!onScreen(frame)) continue;
                double sum = 0;
                int n = 0;
                for (int j = std::max(0, k - 1); j <= std::min(int(r.moving.size()) - 1, k + 1); ++j)
                    sum += r.moving[j], ++n;
                if (sum / n > best) best = sum / n, at = frame;
            }
            bool known = false;
            if (const auto entry = MediaIndex::cached(c.mediaPath))
                for (const MediaIndex::Shot& shot : entry->shots)
                    if (shot.actionS && onScreen(timelineFrame(*shot.actionS)))
                        at = timelineFrame(*shot.actionS), known = true;
            if (at < 0) continue;
            // What is usual in the recording (a cut onto a hit shows little else)
            std::vector<float> all(r.moving.begin(), r.moving.end());
            std::nth_element(all.begin(), all.begin() + std::ptrdiff_t(all.size() / 2), all.end());
            const double typical = all[all.size() / 2];
            const double there = double(at - c.start + c.in) / fps;
            const QRectF box = r.figure(there - MotionScan::kBin / 2, there + MotionScan::kBin / 2);
            moments << ExportCheck::HintMoment{at,    best, typical, known, heard(at, c.mediaPath),
                                               box.width() * box.height()};
        }
        if (const auto h = ExportCheck::actionSilent(moments, effects, audibleShare, f))
            hints << *h;
    }

    if (const auto h = ExportCheck::textMuch(tl, from, to, f)) hints << *h;

    QJsonArray out;
    for (const ExportCheck::Hint& h : hints) {
        QJsonObject o{{"check", h.check}, {"severity", "info"}, {"message", h.message}};
        if (!h.ops.isEmpty()) {
            QJsonArray ops;
            for (const QJsonObject& op : h.ops) ops << op;
            o["ops"] = ops;
        }
        out << o;
    }
    return out;
}

QString readText(const QString& path)
{
    QFile file(path);
    if (!file.exists()) fail("NOT_FOUND", "retention file not found: " + path);
    if (!file.open(QIODevice::ReadOnly)) fail("BAD_ARGUMENT", "cannot read the retention file: " + path);
    if (file.size() > 8 * 1024 * 1024) fail("BAD_ARGUMENT", "the retention file is larger than 8 MB");
    return QString::fromUtf8(file.readAll());
}

} // namespace

QJsonArray loudnessOps(const QJsonValue& timeline, double targetLufs, bool limiterOn, double ceiling)
{
    QJsonArray ops;
    if (!timeline.isUndefined() && !timeline.isNull()) ops << QJsonObject{{"op", "timeline"}, {"timeline", timeline}};
    QJsonObject mixer{{"op", "mixer"}, {"track", "master"}, {"target_lufs", std::round(targetLufs * 10) / 10}};
    if (limiterOn) {
        mixer["limiter"] = true;
        mixer["limiter_db"] = ceiling;
    }
    ops << mixer;
    return ops;
}

QJsonObject cmdCheck(const QJsonObject& a, Context& ctx)
{
    const QString src = a["source"].toString();
    ExportCheck::Options opt = options(a);
    QString targetBy = a.contains("target_lufs") ? "target_lufs" : a.contains("for") ? "for" : "default";
    const bool withSound = !a.contains("sound") || a["sound"].toBool();
    const auto progress = [&ctx](double from, double to) {
        return goOn([&ctx, from, to](double p) {
            if (ctx.progress) ctx.progress(from + (to - from) * p);
        });
    };
    QVector<ExportCheck::Issue> issues;
    // Loudness range: quiet and loud parts far apart (a whisper next to a 21-dB riser, t8 ad 17.11.: LRA 20.9) - on a
    // phone the quiet parts get lost or the loud ones blast. Music and film may have more; a short or ad seldom does
    const auto wideRange = [&issues](double lra) {
        if (lra > kMaxLoudnessRange)
            issues << ExportCheck::Issue{ExportCheck::Severity::Warning, "loudness_range",
                                         T("Lautheitsbereich %1 LU (über %2): leise und laute Stellen liegen weit "
                                           "auseinander – Kompressor oder Pegel der lauten Stellen senken")
                                             .arg(num1(lra))
                                             .arg(kMaxLoudnessRange)};
    };
    Measured measured;
    QString soundNote;     // project in 5.1/7.1 measured as it is: how to measure a stereo export
    int soundChannels = 0; // project: the channel format measured
    QJsonObject result{{"source", absolute(src)}};
    QJsonObject fix, suggest;
    QVector<ExportCheck::Change> changes; // pace changes of a project's range (for the retention drops)
    double length = 0;                    // seconds checked
    int retentionFrom = 0;
    ProjectFormat f;

    if (isProjectFile(src)) {
        Session s(src);
        s.selectTimeline(a["timeline"]);
        f = s.format();
        const Timeline& tl = s.project.timeline();
        const int end = TimelineOps::endFrame(tl);
        if (end <= 0) s.failEmpty();
        // A conversation (podcast template, talk edit, a call) is measured against the spoken-word norm, not -14
        if (targetBy == QLatin1String("default") && spokenWord(tl)) {
            opt.targetLufs = kDeliveries[0].targetLufs;
            targetBy = "spoken word";
        }
        // Like render: without a range the export starts at the first clip (the empty start is left out), unless
        // it is kept - then its black frames are a warning as before
        const int lead = TimelineOps::leadGap(tl, true);
        const bool ranged = a.contains("from") || a.contains("to") || a["keep_empty_start"].toBool();
        const int skipped = ranged || lead >= end ? 0 : lead;
        const int from = a.contains("from") ? parseTime(a["from"], f, "from") : skipped;
        const int to = a.contains("to") ? std::min(end, parseTime(a["to"], f, "to")) : end;
        if (to <= from) fail("BAD_ARGUMENT", "'to' must be after 'from'");
        result["range"] = range(from, to, f);
        std::optional<Movement> movement;
        if (!a.contains("hints") || a["hints"].toBool()) movement.emplace(measureMovement(s, tl, from, to, f));
        if (skipped > 0) {
            result["skipped_start_s"] = std::round(skipped / f.rate.fps() * 1000) / 1000;
            opt.rangeIsVideo = true; // the video starts at `from`: its opening is checked there
        }
        issues += ExportCheck::timeline(tl, from, to, f, opt);
        // Sound only on muted tracks or in disabled clips: measured it is just "no sound", this says why
        if (const QString silent = silentMixNote(tl); !silent.isEmpty())
            issues << ExportCheck::Issue{ExportCheck::Severity::Warning, "mix_silent", silent};
        if (withSound)
            issues += boostIssues(tl, from, to, [&s](const QString& p) {
                const MediaInfo* m = s.project.mediaInfo(p);
                return m && m->hasVideo && !m->isImage;
            });
        issues += ExportCheck::layout(tl, from, to, f, opt);
        if (!a.contains("chapters") || a["chapters"].toBool()) issues += ExportCheck::chapters(tl, from, to, f);
        // The timeline as exported (render timeline: compound clips, limiter, mute/solo)
        const Timeline render = s.project.renderTimeline();
        const auto media = [&s](const QString& path) { return s.project.mediaInfo(path); };
        const double scanned = withSound ? 0.1 : 0.8;
        if (const auto st = CheckMeasure::stutter(
                f, tl, from, to, [&](const QString& p) { return media(p) ? media(p)->length : 0; }, progress(0, scanned)))
            issues += *st;
        failIfCanceled();
        issues += CheckMeasure::hook(f, render, from, to, opt);
        issues += CheckMeasure::bars(f, tl, from, to);
        // Custom effects this machine cannot draw (shader without a graphics card or qsb, filter chain without
        // libavfilter): rendered without them
        for (const Track& t : tl.video)
            for (const Clip& c : t.clips) {
                if (t.hidden || !c.enabled || c.end() <= from || c.start >= to) continue;
                for (const EffectInstance& e : c.effects) {
                    QString why;
                    if (!e.enabled || !Picture::Custom::isCustom(e.effectId) || Picture::Custom::canRender(e.effectId, &why))
                        continue;
                    issues << ExportCheck::Issue{ExportCheck::Severity::Warning, "custom_effect_skipped",
                                                 T("Effekt „%1“ wird hier übersprungen: %2").arg(e.effectId, why),
                                                 std::max(from, c.start), std::min(to, c.end()), c.id};
                }
            }
        // Code clips whose script fails somewhere in the clip (trusted ones; edit refuses such a script, but values,
        // pictures, the format or the words and beats under it may have changed since)
        for (const Track& t : render.video)
            for (const Clip& c : t.clips) {
                if (t.hidden || !c.enabled || c.end() <= from || c.start >= to || !c.isTitle() || !c.title.isCode()) continue;
                if (!Picture::CodeScene::available() || !CodeTrust::isScriptTrusted(c.title.code.source)) continue;
                const QString error = codeClipError(c, f);
                if (error.isEmpty()) continue;
                issues << ExportCheck::Issue{ExportCheck::Severity::Error, "code_error",
                                             T("Code-Clip „%1“ zeigt statt seines Bildes einen Hinweis: %2").arg(c.displayName(), error),
                                             std::max(from, c.start), std::min(to, c.end()), c.id};
            }
        // Custom code the user did not confirm (a project or recipe from someone else, core/CodeTrust.h): kept but not
        // run until trusted (render/edit/open with trust_custom_code:true, or "Ausführen" in the app). Only what the render uses: enabled clips on shown tracks of the open timeline and the sequences its
        // compound/multicam clips show (not hidden tracks or sequences nothing uses)
        {
            const ProjectData data = s.project.data();
            QVector<std::pair<CodeTrust::Item, const Clip*>> found; // the item and the open timeline's clip showing it
            QSet<int> seen{s.project.currentSequence()};
            std::function<void(const Timeline&, const Clip*)> scan = [&](const Timeline& t, const Clip* top) {
                for (const Track& tr : t.video) {
                    if (tr.hidden) continue;
                    for (const Clip& c : tr.clips) {
                        if (!c.enabled) continue;
                        const Clip* shown = top ? top : &c;
                        if (shown->end() <= from || shown->start >= to) continue;
                        for (CodeTrust::Item it : CodeTrust::itemsOf(c))
                            if (!CodeTrust::isTrusted(it)) {
                                it.clip = c.id;
                                found << std::pair{it, shown};
                            }
                        if (c.isNested() && !seen.contains(c.sequenceId)) {
                            seen << c.sequenceId;
                            for (const Sequence& q : data.sequences)
                                if (q.id == c.sequenceId) scan(q.timeline, shown);
                        }
                    }
                }
            };
            scan(tl, nullptr);
            for (const auto& [it, c] : found) {
                const QString what = it.node ? QStringLiteral("comp:%1 (node %2)").arg(it.effect).arg(it.node) : it.effect;
                QString first = it.code.trimmed().section(QLatin1Char('\n'), 0, 0).left(60);
                issues << ExportCheck::Issue{ExportCheck::Severity::Warning, "custom_code_untrusted",
                                             T("Eigener Code in „%1“ läuft erst, wenn du ihm vertraust (nicht von dir "
                                               "geschrieben): „%2“ – trust_custom_code:true oder „Ausführen“ in der App")
                                                 .arg(what, first),
                                             c ? std::max(from, c->start) : -1, c ? std::min(to, c->end()) : -1, it.clip};
            }
        }
        // Keys of compositing graphs: the matte at the middle of the clip, small (one frame per key node, at most 8)
        int keys = 0;
        for (const Track& t : tl.video)
            for (const Clip& c : t.clips) {
                CompGraph g;
                const EffectInstance* e = EffectRegistry::instance(c, ::Comp::kEffectId);
                if (t.hidden || !c.enabled || c.end() <= from || c.start >= to || !e || !::Comp::graphOf(*e, &g)) continue;
                const QVector<int> used = g.evalOrder();
                for (const CompNode& n : g.nodes) {
                    if (n.type != QLatin1String("key") || !used.contains(n.id) || ++keys > 8) continue;
                    int start = 0, stop = 0;
                    const Timeline only = compNodeTimeline(s, {{"clip", c.id}, {"node", n.id}, {"view", "matte"}}, &start, &stop);
                    const int mid = std::clamp((std::max(from, start) + std::min(to, stop)) / 2, start, stop - 1);
                    const QImage m = Snapshot::Source::timeline(f, only)->frame(mid, 320).convertToFormat(QImage::Format_Grayscale8);
                    if (m.isNull()) continue;
                    std::vector<uint8_t> alpha(size_t(m.width()) * m.height());
                    for (int y = 0; y < m.height(); ++y)
                        std::memcpy(alpha.data() + size_t(y) * m.width(), m.constScanLine(y), size_t(m.width()));
                    if (auto i = ExportCheck::keyEdges(alpha.data(), m.width(), m.height(), c.id, std::max(from, c.start),
                                                       std::min(to, c.end())))
                        issues << *i;
                }
            }
        // H.264 export without a graphics card encoder and without x264: the free encoder needs twice the bit rate
        if (HardwareEncoders::needsBetterEncoder("h264"))
            issues << ExportCheck::Issue{ExportCheck::Severity::Info, "encoder_quality",
                                         HardwareEncoders::betterQualityHint(HardwareEncoders::softwareCodec("h264"))};
        if (withSound) {
            std::vector<float> peaks;
            const int soundTo = ExportCheck::soundEnd(from, to, f, &issues);
            const int channels = measuredChannels(a, f.audioChannels, &soundNote);
            soundChannels = channels > 0 ? channels : f.audioChannels;
            const auto loud = AudioAnalysis::timelineLoudness(f, render, from, soundTo, progress(scanned, 0.55), &peaks, channels);
            failIfCanceled(); // (not as a file that cannot be read)
            if (!loud) fail("DECODE_FAILED", "could not mix the sound");
            measured = {peaks, *loud};
            wideRange(loud->range);
            QVector<ExportCheck::Issue> heard =
                ExportCheck::sound(measured.peaks, from, loud->integrated, loud->truePeakDb, f, opt, render.masterLimiter);
            ExportCheck::downgradeMusicStops(heard, render, f, s.project.media());
            // Silence in the brand kit's intro or outro (a logo sting without sound) is intended, not a forgotten
            // tail (09: "3 s of silence at the end" on every video of a series)
            const BrandKit kit = Brand::effective(s.project.data());
            const auto same = [](const QString& a, const QString& b) {
                return !a.isEmpty() && !b.isEmpty()
                       && QFileInfo(a).absoluteFilePath() == QFileInfo(b).absoluteFilePath();
            };
            const auto branded = [&](const ExportCheck::Issue& i) {
                if (i.from < 0 || i.to <= i.from) return false;
                int covered = 0;
                for (int fr = i.from; fr < i.to; ++fr) {
                    bool in = false;
                    for (const Track& t : tl.video)
                        for (const Clip& c : t.clips)
                            in = in || (!t.hidden && c.enabled && c.start <= fr && fr < c.end()
                                        && (same(c.mediaPath, kit.intro) || same(c.mediaPath, kit.outro)));
                    covered += in;
                }
                return covered >= 0.8 * (i.to - i.from);
            };
            heard.erase(std::remove_if(heard.begin(), heard.end(), [&](const ExportCheck::Issue& i) {
                            return (i.check == "silence_end" || i.check == "silence_start" || i.check == "silence")
                                   && branded(i);
                        }),
                        heard.end());
            issues += heard;
            issues += ExportCheck::audioHoles(render, measured.peaks, from, f, s.project.media());
            const auto picture = [&](const QString& p) { return media(p) && media(p)->hasVideo && !media(p)->isImage; };
            if (const auto balance = CheckMeasure::mix(f, render, from, soundTo, picture, opt, progress(0.55, 1)))
                issues += *balance;
            failIfCanceled(); // stopped, it has no findings: not the same as none
        }
        const ExportCheck::IsStill isStill = [&s](const QString& path) {
            const MediaInfo* m = s.project.mediaInfo(path);
            return m && m->isImage;
        };
        const double integratedLufs = withSound ? measured.loudness.integrated : -200;
        fix = fixJson(ExportCheck::planFix(issues, tl, from, to, isStill, integratedLufs, opt), issues, f,
                      a["timeline"], opt.targetLufs);
        // Pace and story: from the timeline, the measured peaks and the transcripts (no decoding of their own)
        const ExportCheck::Pace pace = ExportCheck::pace(tl, from, to, f, opt);
        issues += ExportCheck::paceIssues(pace, from, to, f, opt);
        issues += ExportCheck::jumpCuts(tl, from, to, f, s.project.media(), MediaIndex::shotStartsIn);
        failIfCanceled(); // (looked up the shots of every cut)
        changes = pace.changes;
        const QVector<TranscriptCut::Word> words = TranscriptCut::timelineWords(tl, s.project.media(), f.rate.fps());
        QVector<int> spoken;
        for (const TranscriptCut::Word& w : words) spoken << w.from;
        QString strongBy;
        const QVector<int> strong =
            ExportCheck::strongMoments(tl, from, to, f, withSound ? &measured.peaks : nullptr, spoken, &strongBy);
        issues += ExportCheck::story(tl, from, to, f, strong, withSound || !words.isEmpty(), spoken, opt);
        result["pace"] = paceJson(pace, f);
        QJsonObject story{{"sections", int(tl.sections.size())}};
        if (!strong.isEmpty()) {
            story["first_strong_s"] = seconds(strong.first() - from, f);
            story["first_strong_by"] = strongBy;
        }
        // Where the sound starts: sound from the first frame on is no strong moment, only a hit after quiet is
        for (size_t i = 0; withSound && i < measured.peaks.size(); ++i)
            if (measured.peaks[i] >= 0.0178f) { // -35 dBFS, as `silence`
                story["sound_from_s"] = seconds(int(i), f);
                break;
            }
        if (tl.sections.isEmpty())
            story["note"] = "no story sections: only the strong moments are checked (story_hook_late, in vertical "
                            "videos and with 'for'); sections "
                            "(hook, build, question, turn, resolution, cta) add story_no_hook, story_open_question, "
                            "story_resolution_late, story_no_cta, story_gap";
        result["story"] = story;
        suggest = suggestJson(pace, tl, words, f, opt, a["timeline"]);
        if (movement) {
            const QJsonArray hints = impactHints(s, tl, from, to, f, withSound, std::move(*movement));
            if (!hints.isEmpty()) result["hints"] = hints;
        }
        length = seconds(to - from, f);
        retentionFrom = from;
    } else {
        const MediaSource m = openMedia(QJsonObject{{"file", src}});
        f = m.format;
        result["frames"] = m.info.length;
        length = m.info.length / f.rate.fps();
        issues += ExportCheck::length(0, m.info.length, f, opt);
        if (m.info.isImage) {
            // A still has neither motion nor sound to check: say what it is instead of "no picture" and "no sound"
            issues << ExportCheck::Issue{ExportCheck::Severity::Info, "still_image",
                                         T("Die Datei ist ein Standbild: kein Ton, nichts zu prüfen")};
        } else if (m.info.hasVideo) {
            issues += pictureOfFile(m, ctx, 0, withSound && m.info.hasAudio ? 0.5 : 1);
        } else {
            issues << ExportCheck::Issue{ExportCheck::Severity::Info, "no_video", T("Die Datei hat kein Bild (nur Ton)")};
        }
        if (!m.info.hasAudio) {
            if (!m.info.isImage)
                issues << ExportCheck::Issue{ExportCheck::Severity::Warning, "no_audio", T("Die Datei hat keinen Ton")};
        } else if (withSound) {
            Clip c;
            c.mediaPath = m.info.path;
            c.out = m.info.length - 1;
            // The first stream that plays (stream 0 may be empty or of a codec this build lacks); none: stream 0, the
            // decode error below says so
            try {
                c.audioStream = audioStreamArg(m.info, a);
            } catch (const Error&) {
            }
            const double start = m.info.hasVideo ? 0.5 : 0;
            const auto peaks = AudioAnalysis::clipFramePeaks(f, c, progress(start, start + (1 - start) / 2));
            const auto loud = AudioAnalysis::clipLoudness(f, c, progress(start + (1 - start) / 2, 1));
            failIfCanceled();
            if (!peaks || !loud) fail("DECODE_FAILED", "could not read the sound of " + m.info.path);
            measured = {*peaks, *loud};
            wideRange(loud->range);
            issues += ExportCheck::sound(measured.peaks, 0, loud->integrated, loud->truePeakDb, f, opt);
        }
    }

    // Retention curve of the published video: where viewers leave, with the change before it
    if (a.contains("retention")) {
        QString error;
        const QVector<ExportCheck::RetentionPoint> curve =
            ExportCheck::retentionFromCsv(readText(absolute(a["retention"].toString())), length, &error);
        if (curve.isEmpty()) fail("BAD_ARGUMENT", "retention: " + error);
        const QVector<ExportCheck::Issue> drops = ExportCheck::retention(curve, changes, retentionFrom, f);
        issues += drops;
        result["retention"] = QJsonObject{{"points", int(curve.size())},
                                          {"start_pct", round2(curve.first().percent)},
                                          {"end_pct", round2(curve.last().percent)},
                                          {"end_s", round2(curve.last().seconds)},
                                          {"drops", int(drops.size())}};
    }

    // Errors first, then by time
    std::stable_sort(issues.begin(), issues.end(), [](const ExportCheck::Issue& x, const ExportCheck::Issue& y) {
        if (x.severity != y.severity) return int(x.severity) < int(y.severity);
        return x.from < y.from;
    });
    QJsonArray list;
    for (const ExportCheck::Issue& i : issues) list << issueJson(i, f);
    result["issues"] = list;
    result["errors"] = ExportCheck::errors(issues);
    result["warnings"] = ExportCheck::warnings(issues);
    if (withSound) {
        QJsonObject m = measuredJson(measured);
        m["target_lufs"] = opt.targetLufs;
        m["target_by"] = targetBy; // target_lufs, for, spoken word (a conversation: -16), default (-14)
        if (soundChannels > 0) m["channels"] = ChannelLayout::name(soundChannels);
        if (!soundNote.isEmpty()) m["note"] = soundNote;
        result["sound"] = m;
    }
    if (!fix.isEmpty()) result["fix"] = fix;
    if (!suggest.isEmpty()) result["suggest"] = suggest;
    failIfCanceled(); // whatever it was in when that came: a stopped check never answers as a complete one
    return result;
}

} // namespace Cli::detail
