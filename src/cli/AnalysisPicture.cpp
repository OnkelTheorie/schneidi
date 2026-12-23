// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: reading the picture of a video for the analyses, in-process (engine/video/Scan) or, for comparison,
// with an ffmpeg process as before 0.15 (SCHNEIDI_ANALYSIS=ffmpeg)
#include "cli/AnalysisDetail.h"

#include "engine/AnalysisCache.h"
#include "engine/Bundle.h"
#include "engine/video/Scan.h"

#include <QJsonArray>
#include <QProcess>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace Cli::detail {

namespace {

constexpr double kNoScore = -1;

// The mean absolute difference of two pictures' brightness (0..255): ffmpeg's scene score looks at the luma plane only
double meanDifference(const Video::Scan::Frame& a, const Video::Scan::Frame& b)
{
    uint64_t sad = 0;
    for (int y = 0; y < a.height; ++y) {
        const uint8_t* x = a.data[0] + size_t(y) * size_t(a.linesize[0]);
        const uint8_t* z = b.data[0] + size_t(y) * size_t(b.linesize[0]);
        uint32_t row = 0;
        for (int i = 0; i < a.width; ++i) row += uint32_t(std::abs(int(x[i]) - int(z[i])));
        sad += row;
    }
    return a.width > 0 && a.height > 0 ? double(sad) / (double(a.width) * a.height) : 0.0;
}

double meanLuma(const Video::Scan::Frame& f)
{
    uint64_t sum = 0;
    for (int y = 0; y < f.height; ++y) {
        const uint8_t* row = f.data[0] + size_t(y) * size_t(f.linesize[0]);
        uint32_t s = 0;
        for (int x = 0; x < f.width; ++x) s += row[x];
        sum += s;
    }
    return f.width > 0 && f.height > 0 ? double(sum) / (double(f.width) * f.height) : 0.0;
}

std::vector<PictureScore> scoresFfmpeg(const MediaSource& m, int width, const std::function<void(double)>& progress)
{
    QProcess ff;
    ff.setProgram(Bundle::tool("ffmpeg"));
    ff.setArguments({"-hide_banner", "-nostdin", "-nostats", "-loglevel", "info", "-i", m.info.path, "-map", "0:v:0",
                     "-an", "-sn", "-vf",
                     QString("setpts=PTS-STARTPTS,scale=%1:-2,signalstats,metadata=mode=print:key=lavfi.signalstats.YAVG,"
                             "select='gte(scene\\,0)',metadata=mode=print:key=lavfi.scene_score")
                         .arg(width),
                     "-f", "null", "-", "-progress", "pipe:1"});
    ff.start();
    if (!ff.waitForStarted()) fail("TOOL_MISSING", "ffmpeg not found (needed to look at the picture)");
    const double fps = m.format.rate.fps(), total = m.info.length / fps;
    static const QRegularExpression timeRe("pts_time:([0-9.]+)"), lumaRe("signalstats\\.YAVG=([0-9.]+)"),
        scoreRe("scene_score=([0-9.]+)");
    std::vector<PictureScore> out;
    QByteArray pending;
    const auto parse = [&](const QByteArray& chunk) {
        pending += chunk;
        const qsizetype end = pending.lastIndexOf('\n');
        if (end < 0) return;
        for (const QByteArray& raw : pending.left(end).split('\n')) {
            const QString line = QString::fromUtf8(raw);
            if (const auto t = timeRe.match(line); t.hasMatch()) {
                // Both metadata filters print the frame's time: one entry per frame
                const double at = t.captured(1).toDouble();
                if (out.empty() || out.back().seconds != at) out.push_back({at, 0.0, -1.0});
            }
            else if (const auto l = lumaRe.match(line); l.hasMatch() && !out.empty())
                out.back().luma = l.captured(1).toDouble();
            else if (const auto s = scoreRe.match(line); s.hasMatch() && !out.empty())
                out.back().score = s.captured(1).toDouble();
        }
        pending.remove(0, end + 1);
    };
    const std::atomic<bool>* stop = cancelFlag();
    while (ff.state() != QProcess::NotRunning) {
        if (stop && stop->load()) {
            ff.kill();
            ff.waitForFinished(5000);
            fail("CANCELED", "canceled");
        }
        ff.waitForReadyRead(200);
        parse(ff.readAllStandardError());
        for (const QByteArray& line : ff.readAllStandardOutput().split('\n'))
            if (line.startsWith("out_time_us=") && progress && total > 0)
                progress(std::clamp(line.mid(12).toDouble() / 1e6 / total, 0.0, 1.0));
    }
    parse(ff.readAllStandardError() + '\n');
    if (ff.exitStatus() != QProcess::NormalExit || ff.exitCode() != 0)
        fail("DECODE_FAILED", "ffmpeg could not read the video of " + m.info.path);
    return out;
}

} // namespace

bool ffmpegAnalysis()
{
    return qEnvironmentVariable("SCHNEIDI_ANALYSIS") == QLatin1String("ffmpeg");
}

namespace {

// Raise when the scores of the same file come out differently (old cache entries are then ignored)
constexpr int kScoresVersion = 1;

std::vector<PictureScore> within(std::vector<PictureScore> v, double from, double to)
{
    std::erase_if(v, [&](const PictureScore& p) { return (from > 0 && p.seconds < from) || p.seconds >= to; });
    return v;
}

std::vector<PictureScore> measureScores(const MediaSource& m, int width, const std::function<void(double)>& progress,
                                        double from, double to, double lead = 0.5)
{
    const std::atomic<bool>* stop = cancelFlag(); // stops with the review render too (the callbacks may run elsewhere)
    if (ffmpegAnalysis()) return within(scoresFfmpeg(m, width, progress), from, to); // the comparison: always all of it
    Video::Scan::Options o;
    // A score needs the two pictures before (its difference and the one before that): the scan starts a little earlier
    // and hands the first picture there its previous one
    o.from = from > 0 ? std::max(0.0, from - lead) : 0;
    o.to = to;
    o.width = width;
    o.height = -2;
    o.format = AV_PIX_FMT_YUV420P;
    std::mutex mutex;
    std::vector<PictureScore> out; // score = the mean difference to the picture before here
    const Video::Scan::Result r = Video::Scan::run(
        m.info.path, o,
        [&](const Video::Scan::Frame& f, const Video::Scan::Frame* previous) {
            const PictureScore s{f.seconds, previous ? meanDifference(f, *previous) : kNoScore, meanLuma(f)};
            std::lock_guard lock(mutex);
            out.push_back(s);
        },
        [&](double p) {
            if (progress) progress(p);
            return !(stop && stop->load());
        });
    if (stop && stop->load()) fail("CANCELED", "canceled");
    if (!r.ok) fail("DECODE_FAILED", "could not read the video of " + m.info.path + ": " + r.error);
    std::sort(out.begin(), out.end(), [](const PictureScore& a, const PictureScore& b) { return a.seconds < b.seconds; });
    // No picture between the scan's start and `from` (one that stood still for longer): start earlier
    if (o.from > 0 && !out.empty() && out.back().seconds >= from
        && (out.front().seconds >= from || out.front().score == kNoScore))
        return measureScores(m, width, progress, from, to, lead * 8);
    // Scene score as ffmpeg's select filter defines it: the smaller of the difference to the picture before and its
    // change against the difference before (a pan changes every picture alike: not a cut), in 0..1
    double before = 0;
    for (PictureScore& s : out) {
        if (s.score == kNoScore) {
            s.score = 0;
            continue;
        }
        const double mad = s.score;
        s.score = std::clamp(std::min(mad, std::abs(mad - before)) / 100.0, 0.0, 1.0);
        before = mad;
    }
    return within(std::move(out), from, to);
}

} // namespace

std::vector<PictureScore> pictureScores(const MediaSource& m, int width, const std::function<void(double)>& progress,
                                        double from, double to)
{
    // Per file in the analysis cache: `scenes` with other thresholds, highlights and the moments of a second recipe
    // read the same scores (the way of reading is part of the key: ffmpeg's are the comparison)
    QJsonObject options{{"width", width}, {"way", ffmpegAnalysis() ? "ffmpeg" : "own"}};
    AnalysisCache::Key key = AnalysisCache::key("picture-scores", m.info.path, options, kScoresVersion);
    auto hit = AnalysisCache::get(key);
    const bool part = from > 0 || !std::isinf(to);
    if (part && !hit) { // the whole file is not known: a part has an entry of its own
        options["from"] = from;
        if (!std::isinf(to)) options["to"] = to;
        key = AnalysisCache::key("picture-scores", m.info.path, options, kScoresVersion);
        hit = AnalysisCache::get(key);
    }
    if (hit) {
        // seconds, score, luma of each picture in a row
        const std::vector<double> v = AnalysisCache::unpackDoubles((*hit)["scores"]);
        if (v.size() % 3 == 0 && (*hit)["count"].toInteger(-1) == qint64(v.size() / 3)) {
            std::vector<PictureScore> out(v.size() / 3);
            for (size_t i = 0; i < out.size(); ++i) out[i] = {v[3 * i], v[3 * i + 1], v[3 * i + 2]};
            if (progress) progress(1.0);
            return within(std::move(out), from, to);
        }
    }
    std::vector<PictureScore> out = measureScores(m, width, progress, from, to);
    std::vector<double> v;
    v.reserve(out.size() * 3);
    for (const PictureScore& p : out) v.insert(v.end(), {p.seconds, p.score, p.luma});
    AnalysisCache::put(key, {{"count", qint64(out.size())}, {"scores", AnalysisCache::pack(v)}});
    return out;
}

namespace {
thread_local const std::atomic<bool>* t_cancel = nullptr;
}

const std::atomic<bool>* cancelFlag() { return t_cancel; }
bool canceled() { return t_cancel && t_cancel->load(); }
CancelScope::CancelScope(const std::atomic<bool>* flag) : m_old(t_cancel) { t_cancel = flag; }
CancelScope::~CancelScope() { t_cancel = m_old; }

std::function<bool(double)> goOn(std::function<void(double)> report)
{
    return [report = std::move(report), stop = cancelFlag()](double p) {
        if (report) report(p);
        return !(stop && stop->load());
    };
}

void failIfCanceled()
{
    if (canceled()) fail("CANCELED", "canceled");
}

void pictureSamples(const MediaSource& m, const QRectF& crop, QSize size, int rate, const QString& ffmpegFilter,
                    const std::function<void(int, const uchar*)>& each, const std::function<void(double)>& progress,
                    bool everyPicture)
{
    const std::atomic<bool>* stop = cancelFlag(); // read here: the callbacks may run on decoding threads
    const ProjectFormat& f = m.format;
    const double total = m.info.length / f.rate.fps() * rate;
    const qsizetype frameBytes = qsizetype(size.width()) * size.height() * 3;
    if (ffmpegAnalysis()) {
        QProcess ff;
        ff.setProgram(Bundle::tool("ffmpeg"));
        ff.setArguments({"-hide_banner", "-nostdin", "-nostats", "-loglevel", "error", "-i", m.info.path, "-map", "0:v:0",
                         "-an", "-sn", "-vf", QString("setpts=PTS-STARTPTS,fps=%1,%2,format=rgb24").arg(rate).arg(ffmpegFilter),
                         "-f", "rawvideo", "-"});
        ff.start();
        if (!ff.waitForStarted()) fail("TOOL_MISSING", "ffmpeg not found (needed for region events)");
        QByteArray raw;
        int sample = 0;
        const auto consume = [&] {
            qsizetype at = 0;
            for (; raw.size() - at >= frameBytes; at += frameBytes)
                each(sample++, reinterpret_cast<const uchar*>(raw.constData()) + at);
            raw.remove(0, at);
        };
        while (ff.state() != QProcess::NotRunning) {
            if (stop && stop->load()) {
                ff.kill();
                ff.waitForFinished(5000);
                fail("CANCELED", "canceled");
            }
            ff.waitForReadyRead(200);
            raw += ff.readAllStandardOutput();
            consume();
            if (progress && total > 0) progress(std::clamp(sample / total, 0.0, 1.0));
        }
        raw += ff.readAllStandardOutput();
        consume();
        if (ff.exitStatus() != QProcess::NormalExit || ff.exitCode() != 0)
            fail("DECODE_FAILED",
                 "ffmpeg could not read the video: " + QString::fromUtf8(ff.readAllStandardError().right(400)).trimmed());
        return;
    }
    Video::Scan::Options o;
    o.width = size.width();
    o.height = size.height();
    o.crop = crop;
    o.format = AV_PIX_FMT_RGB24;
    o.rate = rate;
    // Samples a fraction of a frame earlier than with every picture decoded: same events, at most a frame or two
    // apart (SCHNEIDI_ANALYSIS=full decodes all and matches the ffmpeg way exactly)
    o.skipNonReference = !everyPicture && qEnvironmentVariable("SCHNEIDI_ANALYSIS") != QLatin1String("full");
    const Video::Scan::Result r = Video::Scan::run(
        m.info.path, o,
        [&](const Video::Scan::Frame& fr, const Video::Scan::Frame*) {
            const int row = fr.width * 3;
            if (fr.linesize[0] == row) {
                each(int(fr.sample), fr.data[0]);
                return;
            }
            std::vector<uchar> packed(static_cast<size_t>(frameBytes));
            for (int y = 0; y < fr.height; ++y)
                std::memcpy(packed.data() + size_t(y) * size_t(row), fr.data[0] + size_t(y) * size_t(fr.linesize[0]),
                            size_t(row));
            each(int(fr.sample), packed.data());
        },
        [&](double p) {
            if (progress) progress(p);
            return !(stop && stop->load());
        });
    if (stop && stop->load()) fail("CANCELED", "canceled");
    if (!r.ok) fail("DECODE_FAILED", "could not read the video of " + m.info.path + ": " + r.error);
}

} // namespace Cli::detail
