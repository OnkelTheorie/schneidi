// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: `overview` – a first look at material in one call. Per stretch of time: how loud and how often
// silent, how much moves, how many cuts and how bright (media file), or which clips play there (project). Cheap in
// tokens: an AI (also a small local model) reads a few lines and then picks the detailed analysis it needs.
#include "cli/AnalysisDetail.h"

#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"

#include <QJsonArray>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Cli::detail {

namespace {

constexpr double kSilentDb = -45; // per-frame peak below = silent
constexpr double kCut = 0.3;      // scene score above = a cut (like `scenes`)

// Window length: given, or about 20 windows on a round number of seconds
int windowFrames(const QJsonObject& a, int length, const ProjectFormat& f)
{
    if (a.contains("window")) {
        const int w = parseTime(a["window"], f, "window");
        if (w <= 0) fail("BAD_ARGUMENT", "'window' must be > 0");
        return w;
    }
    const double seconds = length / f.rate.fps() / 20;
    double pick = 1;
    for (double s : {1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0})
        if (s <= seconds) pick = s;
    return std::max(1, int(std::lround(pick * f.rate.fps())));
}

QString minutes(double s)
{
    const int t = int(std::floor(s));
    return QString("%1:%2").arg(t / 60).arg(t % 60, 2, 10, QChar('0'));
}

double db(float v) { return 20 * std::log10(std::max(1e-6f, v)); }

// End of the window starting at `from`; a rest shorter than half a window joins the last one
int windowEnd(int from, int w, int end) { return end - (from + w) < w / 2 ? end : from + w; }

// Requested [from, to) clamped to [0, length), matching `beats`/`silence`/`loudness`
QPair<int, int> overviewRange(const QJsonObject& a, int length, const ProjectFormat& f, const char* what)
{
    const int from = a.contains("from") ? parseTime(a["from"], f, "from") : 0;
    const int to = a.contains("to") ? std::min(length, parseTime(a["to"], f, "to")) : length;
    if (to <= from)
        fail("BAD_ARGUMENT", QString("'to' must be after 'from' (and 'from' before the end of the %1)").arg(what));
    return {from, to};
}

// Sound of one window: median and loudest per-frame peak, share of silent frames
struct Sound {
    double medianDb = -120, peakDb = -120;
    int silentPercent = 100;
};
Sound soundOf(const std::vector<float>& peaks, int from, int to)
{
    Sound s;
    from = std::clamp(from, 0, int(peaks.size()));
    to = std::clamp(to, from, int(peaks.size()));
    if (to <= from) return s;
    std::vector<double> d;
    int silent = 0;
    for (int i = from; i < to; ++i) {
        d.push_back(db(peaks[size_t(i)]));
        silent += d.back() < kSilentDb;
    }
    std::vector<double> sorted = d;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    s.medianDb = std::round(sorted[sorted.size() / 2]);
    s.peakDb = std::round(*std::max_element(d.begin(), d.end()));
    s.silentPercent = int(std::lround(100.0 * silent / (to - from)));
    return s;
}

QString soundText(const Sound& s)
{
    if (s.silentPercent >= 95) return "silent";
    QString t = QString("sound %1 dB (peak %2)").arg(s.medianDb).arg(s.peakDb);
    if (s.silentPercent >= 5) t += QString(", %1 % silent").arg(s.silentPercent);
    return t;
}

// Per frame of a video file: scene score (difference to the frame before, 0..1) and brightness (0..255); only the
// frames [from, to) are read
struct Picture {
    std::vector<double> score, luma;
};
Picture pictureOf(const MediaSource& m, int from, int to, Context& ctx, double progressFrom, double progressTo)
{
    Picture out;
    out.score.assign(size_t(m.info.length), 0);
    out.luma.assign(size_t(m.info.length), -1);
    const double fps = m.format.rate.fps();
    const auto report = [&](double p) {
        if (ctx.progress) ctx.progress(progressFrom + (progressTo - progressFrom) * p);
    };
    // The pictures that round to a frame of the range, one frame more on each side for the rounding; the last frame
    // takes all pictures after it
    const double fromS = from > 0 ? (from - 1) / fps : 0;
    const double toS = to < m.info.length ? (to + 1) / fps : std::numeric_limits<double>::infinity();
    for (const PictureScore& p : pictureScores(m, 160, report, fromS, toS)) {
        const int frame = std::clamp(int(std::lround(p.seconds * fps)), 0, std::max(0, m.info.length - 1));
        if (frame >= m.info.length) continue;
        out.luma[size_t(frame)] = p.luma;
        out.score[size_t(frame)] = p.score;
    }
    return out;
}

QJsonObject overviewFile(const QJsonObject& a, Context& ctx)
{
    const MediaSource m = openMedia(a);
    const ProjectFormat& f = m.format;
    const int length = m.info.length;
    const auto [rangeFrom, rangeTo] = overviewRange(a, length, f, "file");
    const int w = windowFrames(a, rangeTo - rangeFrom, f);
    const bool picture = m.info.hasVideo && !m.info.isImage;
    std::vector<float> peaks;
    if (m.info.hasAudio) {
        Clip c;
        c.mediaPath = m.info.path;
        c.in = rangeFrom;
        c.out = rangeTo - 1;
        c.audioStream = audioStreamArg(m.info, a);
        const double end = picture ? 0.3 : 1;
        if (const auto p = AudioAnalysis::clipFramePeaks(f, c, goOn([&ctx, end](double p) {
                if (ctx.progress) ctx.progress(p * end);
            })))
            peaks = *p;
        failIfCanceled();
    }
    const Picture pic = picture ? pictureOf(m, rangeFrom, rangeTo, ctx, m.info.hasAudio ? 0.3 : 0, 1) : Picture{};
    const int minGap = std::max(1, int(std::lround(0.5 * f.rate.fps())));

    QJsonArray windows;
    QStringList lines;
    int lastCut = rangeFrom - minGap;
    for (int from = rangeFrom, to = rangeFrom; from < rangeTo; from = to) {
        to = windowEnd(from, w, rangeTo);
        QJsonObject o = range(from, to, f);
        QStringList text{QString("%1-%2").arg(minutes(from / f.rate.fps()), minutes(to / f.rate.fps()))};
        if (m.info.hasAudio) {
            const Sound s = soundOf(peaks, from - rangeFrom, to - rangeFrom);
            o["sound_db"] = s.medianDb;
            o["peak_db"] = s.peakDb;
            o["silent_percent"] = s.silentPercent;
            text << soundText(s);
        }
        if (picture) {
            int cuts = 0, n = 0;
            double motion = 0, luma = 0;
            int lumaN = 0;
            for (int i = from; i < to; ++i) {
                const double sc = pic.score[size_t(i)];
                if (sc > kCut && i > 0) {
                    if (i - lastCut >= minGap) ++cuts;
                    lastCut = i;
                } else if (i > 0) {
                    motion += sc;
                    ++n;
                }
                if (pic.luma[size_t(i)] >= 0) {
                    luma += pic.luma[size_t(i)];
                    ++lumaN;
                }
            }
            // Average change between neighbouring frames without the cuts, as 0..100 (still picture 0, a fast
            // game or a shaky handheld 10-30)
            const int moving = n ? int(std::lround(motion / n * 1000)) : 0;
            const int bright = lumaN ? int(std::lround(luma / lumaN / 2.55)) : 0;
            o["motion"] = std::min(100, moving);
            o["cuts"] = cuts;
            o["brightness"] = bright;
            text << QString("motion %1").arg(std::min(100, moving));
            if (cuts) text << (cuts == 1 ? QString("1 cut") : QString("%1 cuts").arg(cuts));
            text << (bright < 8 ? QString("black") : QString("brightness %1 %").arg(bright));
        }
        windows << o;
        lines << text.join("  ");
    }
    // The text says it all for reading; the same as numbers only when asked (it doubled the answer)
    QJsonObject out{{"file", m.info.path}, {"seconds", seconds(length, f)}, {"window_s", seconds(w, f)},
                    {"text", lines.join('\n')}};
    if (a.contains("from") || a.contains("to")) out["range"] = range(rangeFrom, rangeTo, f);
    if (a["numbers"].toBool()) out["windows"] = windows;
    return out;
}

QJsonObject overviewProject(const QJsonObject& a, Context& ctx)
{
    const QString src = a["file"].toString();
    Session s(src);
    s.selectTimeline(a["timeline"]);
    const ProjectFormat& f = s.format();
    const Timeline& tl = s.project.timeline();
    const int length = TimelineOps::endFrame(tl);
    if (length <= 0) s.failEmpty();
    const auto [rangeFrom, rangeTo] = overviewRange(a, length, f, "timeline");
    const int w = windowFrames(a, rangeTo - rangeFrom, f);
    const auto peaks =
        AudioAnalysis::timelineFramePeaks(f, s.project.renderTimeline(), rangeFrom, rangeTo, goOn([&ctx](double p) {
            if (ctx.progress) ctx.progress(p);
        }));
    failIfCanceled();
    QJsonArray windows;
    QStringList lines;
    for (int from = rangeFrom, to = rangeFrom; from < rangeTo; from = to) {
        to = windowEnd(from, w, rangeTo);
        QJsonObject o = range(from, to, f);
        QStringList text{QString("%1-%2").arg(minutes(from / f.rate.fps()), minutes(to / f.rate.fps()))};
        // What is seen: clips of the visible video tracks there, top track first (titles by their text)
        QStringList seen;
        QJsonArray clips;
        for (int t = tl.video.size() - 1; t >= 0; --t) {
            if (tl.video[t].hidden) continue;
            for (const Clip& c : tl.video[t].clips)
                if (c.enabled && c.end() > from && c.start < to) {
                    clips << c.id;
                    const QString name = c.displayName();
                    if (!seen.contains(name) && seen.size() < 4) seen << name;
                }
        }
        o["clips"] = clips;
        text << (seen.isEmpty() ? QString("no picture") : seen.join(", "));
        if (peaks) {
            const Sound snd = soundOf(*peaks, from - rangeFrom, to - rangeFrom);
            o["sound_db"] = snd.medianDb;
            o["peak_db"] = snd.peakDb;
            o["silent_percent"] = snd.silentPercent;
            text << soundText(snd);
        }
        windows << o;
        lines << text.join("  ");
    }
    QJsonObject out{{"project", s.path.isEmpty() ? absolute(src) : s.path}, {"seconds", seconds(length, f)},
                    {"window_s", seconds(w, f)}, {"text", lines.join('\n')}};
    if (a.contains("from") || a.contains("to")) out["range"] = range(rangeFrom, rangeTo, f);
    if (a["numbers"].toBool()) out["windows"] = windows;
    return out;
}

} // namespace

QJsonObject cmdOverview(const QJsonObject& a, Context& ctx)
{
    if (isProjectFile(a["file"].toString())) return overviewProject(a, ctx);
    return perFile(a, ctx, overviewFile, 2);
}

} // namespace Cli::detail
