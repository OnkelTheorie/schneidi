// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: looking at the sound of the material (silence, peaks, loudness, transcribe)
#include "cli/AnalysisDetail.h"

#include "core/Captions.h"
#include "core/ChannelLayout.h"
#include "core/Loudness.h"
#include "core/Subtitles.h"
#include "core/TimelineOps.h"
#include "core/Transcript.h"
#include "core/Vocabulary.h"
#include "engine/AnalysisCache.h"
#include "engine/AudioAnalysis.h"
#include "engine/AudioEvents.h"
#include "engine/Extensions.h"
#include "engine/Transcriber.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <tuple>
#include <vector>

namespace Cli::detail {

namespace {

// Raise when the per-frame peaks of the same file come out differently (old cache entries are then ignored)
constexpr int kPeaksVersion = 1;

// The loudest sample of every frame of [from, to) (to < 0 = whole file) of the file's audio stream `stream`, counted
// in the frame rate of `f`: from the analysis cache when the whole file is cached (silence, peaks, highlights and the
// moments of a second recipe read it once), otherwise only [from, to) is decoded. nullopt = no sound could be decoded;
// CANCELED when the thread's flag is set.
std::optional<std::vector<float>> filePeaks(const MediaSource& m, int stream, const std::function<void(double)>& progress,
                                            int from = 0, int to = -1)
{
    const ProjectFormat& f = m.format;
    if (to < 0) to = m.info.length;
    const bool whole = from == 0 && to == m.info.length;
    const QJsonObject options{{"rate", QString("%1/%2").arg(f.rate.num).arg(f.rate.den)}, {"stream", stream},
                              {"frames", m.info.length}};
    const AnalysisCache::Key key = AnalysisCache::key("frame-peaks", m.info.path, options, kPeaksVersion);
    if (const auto hit = AnalysisCache::get(key)) {
        std::vector<float> out = AnalysisCache::unpackFloats((*hit)["peaks"]);
        if (!out.empty()) {
            if (whole) {
                if (progress) progress(1.0);
                return out;
            }
            if (from < int(out.size())) {
                if (progress) progress(1.0);
                const int end = std::min(to, int(out.size()));
                return std::vector<float>(out.begin() + from, out.begin() + end);
            }
        }
    }
    Clip c;
    c.mediaPath = m.info.path;
    c.in = from;
    c.out = to - 1;
    c.audioStream = stream;
    const auto peaks = AudioAnalysis::clipFramePeaks(f, c, goOn(progress));
    failIfCanceled();
    if (whole && peaks && !peaks->empty())
        AnalysisCache::put(key, {{"peaks", AnalysisCache::pack(*peaks)}});
    return peaks;
}

} // namespace

LoudPeaks loudPeaks(const MediaSource& m, const QJsonObject& a, const std::function<void(double)>& progress,
                    int from, int to)
{
    if (!m.info.hasAudio) fail("NO_AUDIO", "file has no audio: " + m.info.path);
    const ProjectFormat& f = m.format;
    const auto peaks = filePeaks(m, audioStreamArg(m.info, a), progress, from, to);
    if (!peaks || peaks->empty()) fail("NO_AUDIO", "could not decode the audio of " + m.info.path);
    std::vector<double> db(peaks->size());
    for (size_t i = 0; i < db.size(); ++i) db[i] = 20 * std::log10(std::max(1e-6f, (*peaks)[i]));
    LoudPeaks out;
    out.db = db;
    // Default threshold: well above the range's typical level (median), so it adapts to quiet recordings
    std::vector<double> sorted = db;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    out.medianDb = sorted[sorted.size() / 2];
    out.thresholdDb = a.contains("threshold_db") ? a["threshold_db"].toDouble() : std::min(-1.0, out.medianDb + 12);
    const int minGap = a.contains("min") ? parseTime(a["min"], f, "min") : int(std::lround(0.5 * f.rate.fps()));
    QVector<Peak>& hits = out.peaks;
    for (int i = 0; i < int(db.size()); ++i) {
        if (db[i] < out.thresholdDb) continue;
        const int frame = from + i;
        if (!hits.isEmpty() && frame - hits.last().frame < minGap) {
            if (db[i] > hits.last().db) hits.last() = {frame, db[i]}; // the loudest frame of a burst counts
            continue;
        }
        hits << Peak{frame, db[i]};
    }
    return out;
}

QVector<PeakGroup> groupPeaks(const QVector<Peak>& peaks, int gap)
{
    QVector<PeakGroup> out;
    for (int i = 0; i < peaks.size();) {
        int j = i;
        double loudest = peaks[i].db;
        while (j + 1 < peaks.size() && peaks[j + 1].frame - peaks[j].frame < gap) loudest = std::max(loudest, peaks[++j].db);
        out << PeakGroup{peaks[i].frame, peaks[j].frame + 1, j - i + 1, loudest};
        i = j + 1;
    }
    return out;
}

namespace {
// Pauses in per-frame peaks: quiet runs of at least minLen frames; the pad of sound stays on both sides (not at
// the start/end). Ranges are shifted by `offset`.
QJsonObject silenceJson(const std::vector<float>& peaks, int offset, double thresholdDb, int minLen, int pad,
                        const ProjectFormat& f)
{
    const float limit = float(std::pow(10.0, thresholdDb / 20.0));
    const int n = int(peaks.size());
    QJsonArray silence, sound;
    int keepFrom = 0, silent = 0;
    for (int i = 0; i <= n; ++i) {
        if (i < n && peaks[i] < limit) {
            ++silent;
            continue;
        }
        if (silent >= minLen) {
            const int from = i - silent, to = i;
            const int cutFrom = from == 0 ? 0 : std::min(to, from + pad);
            const int cutTo = to == n ? n : std::max(cutFrom, to - pad);
            if (cutTo > cutFrom) {
                silence << range(offset + cutFrom, offset + cutTo, f);
                if (cutFrom > keepFrom) sound << range(offset + keepFrom, offset + cutFrom, f);
                keepFrom = cutTo;
            }
        }
        silent = 0;
    }
    if (keepFrom < n) sound << range(offset + keepFrom, offset + n, f);
    int kept = 0;
    for (const QJsonValue& r : sound) kept += r["to"].toInt() - r["from"].toInt();
    return {{"frames", n}, {"fps", formatJson(f)["fps"]}, {"threshold_db", thresholdDb}, {"silence", silence},
            {"sound", sound}, {"kept_frames", kept}, {"kept_s", seconds(kept, f)}, {"removed_s", seconds(n - kept, f)}};
}

// Loud moments of one file: local maxima of the per-frame peak above the threshold, at least `min` apart
QJsonObject peaksOne(const QJsonObject& a, Context& ctx)
{
    const MediaSource m = openMedia(a);
    const ProjectFormat& f = m.format;
    const auto [rangeFrom, rangeTo] = analysisRange(a, m.info.length, f, "file");
    const bool ranged = a.contains("from") || a.contains("to");
    LoudPeaks lp = loudPeaks(m, a, [&ctx](double p) {
        if (ctx.progress) ctx.progress(p);
    }, rangeFrom, rangeTo);
    QVector<Peak>& hits = lp.peaks;
    if (a.contains("top")) {
        const int top = std::max(1, a["top"].toInt());
        std::sort(hits.begin(), hits.end(), [](const Peak& x, const Peak& y) { return x.db > y.db; });
        if (hits.size() > top) hits.resize(top);
        std::sort(hits.begin(), hits.end(), [](const Peak& x, const Peak& y) { return x.frame < y.frame; });
    }
    QJsonArray list;
    for (const Peak& h : hits)
        list << QJsonObject{{"frame", h.frame}, {"s", seconds(h.frame, f)}, {"tc", tc(h.frame, f)},
                            {"peak_db", std::round(h.db * 10) / 10}};
    QJsonObject out{{"file", m.info.path}, {"frames", m.info.length}, {"fps", formatJson(f)["fps"]},
                    {"median_db", std::round(lp.medianDb * 10) / 10}, {"threshold_db", std::round(lp.thresholdDb * 10) / 10},
                    {"peaks", list}};
    if (ranged) out["range"] = range(rangeFrom, rangeTo, f);
    if (a.contains("group")) {
        const int gap = parseTime(a["group"], f, "group");
        if (gap <= 0) fail("BAD_ARGUMENT", "'group' must be > 0");
        QJsonArray groups;
        for (const PeakGroup& pg : groupPeaks(hits, gap)) {
            QJsonObject g = range(pg.from, pg.to, f);
            g["hits"] = pg.hits;
            g["peak_db"] = std::round(pg.peakDb * 10) / 10;
            g["per_s"] = std::round(pg.hits / std::max(1.0, seconds(pg.to - pg.from, f)) * 10) / 10;
            groups << g;
        }
        out["groups"] = groups;
    }
    if (a.contains("events")) {
        const QString way = a["events"].toString().trimmed().toLower();
        if (way != "false" && way != "no" && way != "0") {
            AudioEvents::Options o;
            if (way == "heuristic") o.engine = AudioEvents::Engine::Heuristic;
            else if (way == "yamnet") o.engine = AudioEvents::Engine::Yamnet;
            else if (way != "true" && way != "auto" && way != "yes" && way != "1" && !way.isEmpty())
                fail("BAD_ARGUMENT", "'events' is true, auto, heuristic or yamnet");
            for (const QString& k : a["event_kinds"].toString().split(',', Qt::SkipEmptyParts)) {
                const QString kind = k.trimmed().toLower();
                if (!AudioEvents::kinds().contains(kind))
                    fail("BAD_ARGUMENT", "unknown event kind '" + kind + "' (kinds: " + AudioEvents::kinds().join(", ") + ")");
                o.only << kind;
            }
            if (a.contains("min_conf")) o.minConf = a["min_conf"].toDouble();
            o.progress = goOn();
            const AudioEvents::Result r = AudioEvents::analyzeFile(m.info.path, audioStreamArg(m.info, a), o);
            failIfCanceled();
            if (!r.error.isEmpty()) {
                if (o.engine == AudioEvents::Engine::Yamnet && !AudioEvents::yamnetAvailable())
                    fail("NOT_INSTALLED", r.error + " - or use events:'heuristic'");
                fail("DECODE_FAILED", r.error);
            }
            const QJsonArray rawEvents = AudioEvents::toJson(r.events);
            QJsonArray events;
            const double fps = f.rate.fps();
            for (const QJsonValue& v : rawEvents) {
                QJsonObject e = v.toObject();
                const int eFrom = int(std::lround(e["from_s"].toDouble() * fps));
                const int eTo = std::max(eFrom + 1, int(std::lround(e["to_s"].toDouble() * fps)));
                if (ranged && (eTo <= rangeFrom || eFrom >= rangeTo)) continue;
                e["from"] = eFrom;
                e["to"] = eTo;
                events << e;
            }
            out["events"] = events;
            out["events_by"] = r.by;
        }
    }
    return out;
}
} // namespace

// Extra read-only keys added beside from/to by peaks groups[] (hits, peak_db, per_s) and events[] (kind, conf, by;
// AudioEvents::toJson); referenced by keep/delete_range pass-back allow-lists
const QStringList kPeaksRangeExtraKeys{"hits", "peak_db", "per_s", "kind", "conf", "by"};

// Extra read-only keys added beside from/to/kRangeExtraKeys by transcribe segments[] (text) and found[] (text, score)
const QStringList kTranscribeRangeExtraKeys{"text", "score"};

QJsonObject transcribeSegmentJson(const SubtitleCue& c, int limit, const ProjectFormat& f)
{
    QJsonObject o = range(c.start, std::min(c.end, limit), f);
    o["text"] = c.text;
    return o;
}

QJsonObject transcribeWordJson(const TranscriptWord& w, int offset, const ProjectFormat& f)
{
    const auto fr = [&](qint64 ms) { return offset + int(std::lround(ms / 1000.0 * f.rate.fps())); };
    const int from = fr(w.from);
    return {{"from", from}, {"to", std::max(from + 1, fr(Transcript::spokenEnd(w)))}, {"text", w.text}};
}

QJsonObject transcribeApplyCueJson(const SubtitleCue& c, int limit)
{
    QJsonObject o{{"from", c.start}, {"to", std::min(c.end, limit)}, {"text", c.text}};
    if (!c.words.isEmpty()) { // readable: when each word is spoken (timeline frames)
        QJsonArray times;
        for (const CueWord& w : c.words) times << QJsonArray{c.start + w.from, c.start + w.to};
        o["words"] = times;
    }
    return o;
}

QJsonObject cmdSilence(const QJsonObject& a, Context& ctx)
{
    const auto report = [&ctx](double p) {
        if (ctx.progress) ctx.progress(p);
    };
    const auto settings = [&a](const ProjectFormat& f) {
        const double thresholdDb = a.contains("threshold_db") ? a["threshold_db"].toDouble() : -35.0;
        const int minLen = a.contains("min") ? parseTime(a["min"], f, "min") : int(std::lround(0.5 * f.rate.fps()));
        const int pad = a.contains("pad") ? parseTime(a["pad"], f, "pad") : int(std::lround(0.1 * f.rate.fps()));
        return std::tuple{thresholdDb, minLen, pad};
    };
    const QString file = a["file"].toString();
    if (isProjectFile(file)) {
        // The timeline's sound as exported (optionally some tracks); ranges in timeline frames (for delete_range, not keep)
        Session s(file);
        s.selectTimeline(a["timeline"]);
        const ProjectFormat& f = s.format();
        Timeline tl = s.project.renderTimeline();
        const int end = TimelineOps::endFrame(tl);
        if (end <= 0) s.failEmpty();
        const int from = a.contains("from") ? parseTime(a["from"], f, "from") : 0;
        const int to = a.contains("to") ? std::min(end, parseTime(a["to"], f, "to")) : end;
        if (to <= from) fail("BAD_ARGUMENT", "'to' must be after 'from'");
        const QVector<int> only = audioTracksOf(s.project, tl, a["tracks"]);
        if (!only.isEmpty())
            for (int i = 0; i < tl.audio.size(); ++i) {
                tl.audio[i].muted = !only.contains(i);
                tl.audio[i].solo = false;
            }
        const auto peaks = AudioAnalysis::timelineFramePeaks(f, tl, from, to, goOn(report));
        failIfCanceled();
        if (!peaks) fail("DECODE_FAILED", "could not mix the sound");
        const auto [thresholdDb, minLen, pad] = settings(f);
        QJsonObject o{{"project", s.path.isEmpty() ? absolute(file) : s.path}, {"range", range(from, to, f)}};
        const QJsonObject r = silenceJson(*peaks, from, thresholdDb, minLen, pad, f);
        for (auto it = r.begin(); it != r.end(); ++it) o[it.key()] = it.value();
        return o;
    }
    const MediaSource m = openMedia(a);
    if (!m.info.hasAudio) fail("NO_AUDIO", "file has no audio: " + m.info.path);
    const ProjectFormat& f = m.format;
    // The first stream that plays, as peaks/beats/overview take it (stream 0 may be empty or of a codec this build lacks)
    const auto peaks = filePeaks(m, audioStreamArg(m.info, a), report);
    if (!peaks || peaks->empty()) fail("NO_AUDIO", "could not decode the audio of " + m.info.path);
    const auto [thresholdDb, minLen, pad] = settings(f);
    QJsonObject o{{"file", m.info.path}};
    const QJsonObject r = silenceJson(*peaks, 0, thresholdDb, minLen, pad, f);
    for (auto it = r.begin(); it != r.end(); ++it) o[it.key()] = it.value();
    return o;
}

QJsonObject cmdPeaks(const QJsonObject& a, Context& ctx) { return perFile(a, ctx, peaksOne); }

namespace {

double db1(double v) { return v <= LoudnessMeter::kSilence ? -200.0 : std::round(v * 10) / 10; }

QJsonObject loudnessJson(const AudioAnalysis::Loudness& l)
{
    return {{"integrated_lufs", db1(l.integrated)}, {"range_lu", db1(l.range)},
            {"true_peak_db", db1(l.truePeakDb)}, {"sample_peak_db", db1(l.peakDb)},
            {"max_momentary_lufs", db1(l.maxMomentary)}, {"max_short_term_lufs", db1(l.maxShortTerm)}};
}
} // namespace

int measuredChannels(const QJsonObject& a, int project, QString* note)
{
    const QString c = a["channels"].toVariant().toString().trimmed().toLower(); // "5.1" or 6
    int n = c.isEmpty() || c == "project" ? 0 : ChannelLayout::parse(c);
    if (n == 0 && !c.isEmpty() && c != "project") fail("BAD_ARGUMENT", "channels must be stereo, 5.1, 7.1 or project");
    if (n == ChannelLayout::valid(project)) n = 0;
    if (note && n == 0 && ChannelLayout::surround(project))
        *note = QString("measured over all channels of the %1 mix; a stereo export (MP3, render --channels stereo) "
                        "writes its downmix, limited after downmixing: measure that with channels:'stereo'")
                    .arg(ChannelLayout::name(project));
    return n;
}

QJsonObject cmdLoudness(const QJsonObject& a, Context& ctx)
{
    const QString src = a["source"].toString();
    const auto progress = goOn([&ctx](double p) {
        if (ctx.progress) ctx.progress(p);
    });
    QJsonObject result{{"source", absolute(src)}};
    if (!isProjectFile(src)) {
        QJsonObject ma{{"file", src}};
        const MediaSource m = openMedia(ma);
        if (!m.info.hasAudio) fail("NO_AUDIO", "the file has no sound");
        Clip c;
        c.mediaPath = m.info.path;
        c.out = m.info.length - 1;
        c.audioStream = audioStreamArg(m.info, a);
        const auto l = AudioAnalysis::clipLoudness(m.format, c, progress);
        failIfCanceled();
        if (!l) fail("DECODE_FAILED", "could not read the sound");
        result["loudness"] = loudnessJson(*l);
        return result;
    }
    Session s(src);
    s.selectTimeline(a["timeline"]);
    const ProjectFormat& f = s.format();
    const QJsonArray clips = a["clips"].toArray();
    if (!clips.isEmpty()) {
        // Every clip on its own (its sound without volume/fades, what 'normalize' measures)
        QJsonArray list;
        for (int i = 0; i < clips.size(); ++i) {
            const Clip* c = TimelineOps::findClip(s.project.timeline(), clips[i].toVariant().toInt());
            if (!c)
                fail("NOT_FOUND", "no clip with id " + clips[i].toVariant().toString() + " ("
                                      + clipIdsHint(s.project.timeline()) + ")");
            QJsonObject o{{"clip", c->id}};
            if (const auto l = AudioAnalysis::clipLoudness(f, *c, goOn())) o["loudness"] = loudnessJson(*l);
            else o["no_sound"] = true;
            failIfCanceled();
            list << o;
            progress(double(i + 1) / clips.size());
        }
        result["clips"] = list;
        return result;
    }
    // The mix as exported, optionally only some audio tracks
    Timeline tl = s.project.renderTimeline();
    const int end = TimelineOps::endFrame(tl);
    if (end <= 0) s.failEmpty();
    const int from = a.contains("from") ? parseTime(a["from"], f, "from") : 0;
    const int to = a.contains("to") ? std::min(end, parseTime(a["to"], f, "to")) : end;
    if (to <= from) fail("BAD_ARGUMENT", "'to' must be after 'from'");
    const QVector<int> only = audioTracksOf(s.project, tl, a["tracks"]);
    if (!only.isEmpty())
        for (int i = 0; i < tl.audio.size(); ++i) {
            tl.audio[i].muted = !only.contains(i);
            tl.audio[i].solo = false;
        }
    QString note;
    const int channels = measuredChannels(a, f.audioChannels, &note);
    const auto l = AudioAnalysis::timelineLoudness(f, tl, from, to, progress, nullptr, channels);
    failIfCanceled();
    if (!l) fail("DECODE_FAILED", "could not mix the sound");
    result["range"] = range(from, to, f);
    result["loudness"] = loudnessJson(*l);
    result["channels"] = ChannelLayout::name(channels > 0 ? channels : f.audioChannels);
    if (!note.isEmpty()) result["note"] = note;
    return result;
}

QJsonObject cmdTranscribe(const QJsonObject& a, Context& ctx)
{
    const QString src = a["source"].toString();
    TranscribeRequest req;
    req.language = a.contains("language") ? a["language"].toString().trimmed().toLower() : "auto";
    // "detect", "automatic", "" mean auto (a local model sent "detect": whisper printed its usage and wrote nothing,
    // 30.11.); anything else must look like a language code (en, de, pt-BR's pt …) - whisper takes no other word
    if (QStringList{"", "detect", "automatic", "auto-detect", "autodetect"}.contains(req.language)) req.language = "auto";
    if (req.language != QLatin1String("auto")
        && !QRegularExpression("^[a-z]{2,3}$").match(req.language.section('-', 0, 0).section('_', 0, 0)).hasMatch())
        fail("BAD_ARGUMENT", QString("language is a language code like en or de, or \"auto\" (not '%1')")
                                 .arg(a["language"].toString()));
    req.language = req.language.section('-', 0, 0).section('_', 0, 0);
    QString model = a["model"].toString();
    // A model file (not the name of an installed model like "small") is a path like any other (a server's work folder:
    // checked before looking whether it exists, so an answer never tells about files outside it)
    if (model.contains('/') || model.contains('\\') || QFileInfo(model).suffix().compare("bin", Qt::CaseInsensitive) == 0)
        model = absolute(model);
    // A quality level instead of a model: accurate = large-v3, fast = turbo, very_fast = Parakeet (25 European
    // languages; another one goes to the best whisper model)
    if (a.contains("quality")) {
        if (a.contains("model")) fail("BAD_ARGUMENT", "give either 'quality' or 'model', not both");
        const QString id = Extensions::qualityModel(a["quality"].toString());
        if (id.isEmpty())
            fail("BAD_ARGUMENT", QString("quality must be accurate, fast or very_fast (not '%1')").arg(a["quality"].toString()));
        const Extensions::Item* item = Extensions::find(id);
        if (!item) // Parakeet only where the whisper package with parakeet-cli is offered (Linux/Windows x64)
            fail("NOT_INSTALLED", QString("quality '%1' is not offered on this system").arg(a["quality"].toString()));
        if (!Extensions::isInstalled(*item))
            fail("NOT_INSTALLED", QString("the model of quality '%1' is not installed (see `extensions`, e.g. --install %2)")
                                      .arg(a["quality"].toString(), id == "parakeet" ? "parakeet" : "whisper," + id.section('-', 2)));
        model = id;
    }
    // Nothing chosen and no whisper model, but Parakeet is there (`extensions` calls that ready): Parakeet
    if (model.isEmpty() && Extensions::whisperModelPath().isEmpty() && !Extensions::parakeetModel().isEmpty()
        && !Extensions::parakeetProgram().isEmpty())
        model = "parakeet";
    const bool parakeet = model.compare("parakeet", Qt::CaseInsensitive) == 0 || Transcriber::isParakeet(model);
    if (parakeet) {
        req.model = model.compare("parakeet", Qt::CaseInsensitive) == 0 ? Extensions::parakeetModel()
                                                                          : QFileInfo(model).isFile() ? model : QString();
        req.whisperModel = Extensions::appWhisperModel(QString());
        if (req.model.isEmpty())
            fail("NOT_INSTALLED", "Parakeet is not installed (see `extensions`, e.g. --install parakeet)");
        if (Extensions::parakeetProgram().isEmpty())
            fail("NOT_INSTALLED", "parakeet-cli is not installed: it comes with whisper (see `extensions`, e.g. --install whisper)");
    } else {
        req.model = Extensions::whisperModelPath(model);
        if (req.model.isEmpty())
            fail("NOT_INSTALLED", a.contains("model") ? "whisper model not installed: " + a["model"].toString()
                                                      : "no whisper model installed (see `extensions`, e.g. --install whisper,small)");
        if (Extensions::whisperProgram().isEmpty())
            fail("NOT_INSTALLED", "whisper is not installed (see `extensions`, e.g. --install whisper,small)");
    }
    req.threads = a["threads"].toInt();
    req.music = a["music"].toBool();
    req.verbatim = a["verbatim"].toBool();
    // The word list: the settings' (File > Settings) and this call's
    {
        QJsonValue v = a["vocabulary"];
        if (v.isString() && v.toString().trimmed().startsWith('['))
            v = QJsonDocument::fromJson(v.toString().toUtf8()).array();
        QStringList given;
        if (v.isArray())
            for (const QJsonValue& w : v.toArray()) given << w.toString();
        else if (v.isString()) given << v.toString();
        req.vocabulary = Vocabulary::combine(Vocabulary::stored(), Vocabulary::parse(given.join('\n')));
    }
    // A chosen language is checked against whisper's own detection afterwards (a wrong one gives made-up words)
    req.checkLanguage = req.language != QLatin1String("auto") && !req.music;
    ProjectFormat f;
    int offset = 0, length = 0;
    QJsonArray notes;
    QJsonObject picked; // which sound was heard (stream or tracks), for the answer
    QString silentMix;  // project: its whole mix is silent, and why (silentMixNote)
    if (isProjectFile(src)) {
        // The timeline's sound as it is mixed for the export; times are timeline frames
        Session s(src);
        s.selectTimeline(a["timeline"]);
        f = s.format();
        req.timeline = s.project.renderTimeline();
        req.format = f;
        silentMix = silentMixNote(s.project.timeline());
        const int end = TimelineOps::endFrame(req.timeline);
        if (end <= 0) s.failEmpty();
        req.from = a.contains("from") ? parseTime(a["from"], f, "from") : 0;
        req.to = a.contains("to") ? std::min(end, parseTime(a["to"], f, "to")) : end;
        if (req.to <= req.from) fail("BAD_ARGUMENT", "'to' must be after 'from'");
        const QString tracks = a["tracks"].toString().trimmed();
        if (tracks.compare("all", Qt::CaseInsensitive) == 0) {
            // as heard
        } else if (!tracks.isEmpty()) {
            req.audioTracks = audioTracksOf(s.project, req.timeline, a["tracks"]);
        } else {
            // Not chosen: the voice tracks ("Mikrofon") when there is more to hear (game, music: lyrics in the captions)
            req.audioTracks = Transcript::voiceTracks(req.timeline, [&s](const Clip& c) {
                const MediaInfo* m = c.mediaPath.isEmpty() ? nullptr : s.project.mediaInfo(c.mediaPath);
                return m && m->audioStreamCount() > 1 ? m->audioStreamName(c.audioStream) : QString();
            });
            if (!req.audioTracks.isEmpty()) {
                QStringList names;
                for (int i : req.audioTracks) names << trackLabel(s.project, req.timeline, i);
                notes << QString("heard only the voice track(s) %1 (music and game sound left out); tracks:\"all\" "
                                 "for everything audible, or name the tracks")
                             .arg(names.join(", "));
            }
        }
        if (!req.audioTracks.isEmpty()) {
            QJsonArray list;
            for (int i : req.audioTracks) list << trackLabel(s.project, req.timeline, i);
            picked["tracks"] = list;
        }
        offset = req.from;
        length = req.to - req.from;
    } else {
        QJsonObject ma{{"file", src}};
        if (a.contains("project")) ma["project"] = a["project"];
        const MediaSource m = openMedia(ma);
        if (!m.info.hasAudio) fail("NO_AUDIO", "file has no audio: " + m.info.path);
        f = m.format;
        req.media = m.info.path;
        const QString spec = a["audio_stream"].toString().trimmed();
        const bool automatic = spec.isEmpty() || spec.compare("auto", Qt::CaseInsensitive) == 0;
        req.audioStreams = automatic ? Transcript::defaultStreams(m.info) : audioStreamsOf(m.info, spec);
        req.audioStream = req.audioStreams.first();
        QStringList names;
        for (int i : req.audioStreams) names << m.info.audioStreamName(i);
        if (m.info.audioStreamCount() > 1) {
            QJsonArray list;
            for (int i : req.audioStreams) list << i;
            picked["audio_stream"] = list.size() == 1 ? list.first() : QJsonValue(list);
            picked["audio_stream_name"] = names.join(", ");
            if (automatic) {
                QStringList all;
                for (int i = 0; i < m.info.audioStreamCount(); ++i) all << QString("%1 = %2").arg(i).arg(m.info.audioStreamName(i));
                notes << QString("%1 of %2 audio streams heard: %3 (%4); audio_stream chooses others by number or name")
                             .arg(req.audioStreams.size())
                             .arg(m.info.audioStreamCount())
                             .arg(names.join(", "), all.join(", "));
            }
        }
        length = m.info.length;
        // A part of the file: its words count from its start, the answer in the file's own time
        if (a.contains("from") || a.contains("to")) {
            const int from = a.contains("from") ? std::max(0, parseTime(a["from"], f, "from")) : 0;
            const int to = a.contains("to") ? std::min(length, parseTime(a["to"], f, "to")) : length;
            if (to <= from) fail("BAD_ARGUMENT", "'to' must be after 'from' (and 'from' inside the file)");
            req.mediaFromMs = qint64(std::llround(from * 1000.0 / f.rate.fps()));
            req.mediaToMs = to < length ? qint64(std::llround(to * 1000.0 / f.rate.fps())) : -1;
            offset = from;
            length = to - from;
        }
    }

    // Cue length: chosen, else max_chars keeps the size it gives (normal), else auto (short cues for a vertical picture)
    Subtitles::CueLength chosen = a.contains("max_chars") ? Subtitles::CueLength::Normal : Subtitles::CueLength::Auto;
    if (a.contains("length") && !Subtitles::parseCueLength(a["length"].toString(), &chosen))
        fail("BAD_ARGUMENT", QString("length must be auto, normal, short or very_short (not '%1')").arg(a["length"].toString()));

    Transcriber t;
    QEventLoop loop;
    bool ok = false;
    QString message;
    QObject::connect(&t, &Transcriber::progress, &loop, [&ctx](double p) {
        if (ctx.progress) ctx.progress(p);
    });
    QObject::connect(&t, &Transcriber::finished, &loop, [&](bool success, const QString& msg) {
        ok = success;
        message = msg;
        loop.quit();
    });
    QString error;
    failIfCanceled();
    if (!t.start(req, &error)) fail("TRANSCRIBE_FAILED", error);
    // Canceled from outside (a background job of the app): looked at while the loop runs, whisper is stopped
    QTimer poll;
    if (const std::atomic<bool>* stop = cancelFlag()) {
        QObject::connect(&poll, &QTimer::timeout, &loop, [&t, stop] {
            if (stop->load() && t.isRunning()) t.cancel();
        });
        poll.start(50);
    }
    loop.exec();
    poll.stop();
    failIfCanceled();
    if (!ok) fail("TRANSCRIBE_FAILED", message);

    Transcript::Result r = t.result();
    // A project: its cuts between clips; the words belong to their clip, no cue spans a cut (the next clip's line
    // showed at the end of the clip before)
    QVector<qint64> cuts;
    if (isProjectFile(src)) {
        cuts = Transcript::cutsMs(Transcript::cutFrames(req.timeline, req.from, req.to, req.audioTracks), req.from,
                                  f.rate.fps());
        Transcript::fitToCuts(r.words, cuts);
    }
    const int maxChars = a.contains("max_chars") ? std::clamp(a["max_chars"].toInt(), 10, 200) : 42;
    QVector<SubtitleCue> cues = Transcript::toCues(r.words, f.rate.fps(), maxChars, 700, offset, cuts);
    // Not for music: its "loud" is measured against the file, a quieter intro of a song counts as silence (the first
    // shouted line was dropped while its words were there)
    if (!req.music) {
        Transcript::startAtSound(cues, r.levels, f.rate.fps(), offset);
        Transcript::endAtSound(cues, r.levels, f.rate.fps(), offset);
    }
    // Readable subtitles: the words regrouped into 1-2 line cues, or short ones (word times kept, edit op 'subtitles'
    // takes them)
    const Subtitles::CueLength cueLength = Subtitles::resolve(chosen, f.size());
    const bool shortCues = cueLength == Subtitles::CueLength::Short || cueLength == Subtitles::CueLength::VeryShort;
    const bool readable = (a["readable"].toBool() || shortCues) && !a.contains("captions");
    if (readable)
        cues = Transcript::readableCues(r.words, r.levels, f.rate.fps(), offset, req.music, Subtitles::rulesFor(cueLength),
                                        cuts);
    if (shortCues && chosen == Subtitles::CueLength::Auto && !a.contains("captions"))
        notes << QString("short cues (one line, a few words) for the vertical picture; length:\"normal\" for 1-2 lines");
    QJsonArray segments;
    for (const SubtitleCue& c : cues) segments << transcribeSegmentJson(c, offset + length, f);
    QJsonObject out{{"source", absolute(src)}, {"language", r.language}, {"fps", formatJson(f)["fps"]},
                    {"model", QFileInfo(t.usedModel()).fileName()}, {"segments", segments}};
    if (!a.contains("captions")) out["length"] = Subtitles::cueLengthKey(cueLength);
    for (auto it = picked.begin(); it != picked.end(); ++it) out[it.key()] = it.value();
    if (!t.promptNote().isEmpty()) notes << t.promptNote();
    if (!t.engineNote().isEmpty())
        notes << (t.usedModel() != req.model
                      ? QString("Parakeet does not know the language '%1': whisper (%2) wrote it")
                            .arg(r.language, QFileInfo(t.usedModel()).fileName())
                      : QString("Parakeet does not know the language '%1' and no whisper model is installed: the text "
                                "may be poor (quality fast or accurate)")
                            .arg(r.language.isEmpty() ? req.language : r.language));
    if (const QString heard = t.detectedLanguage(); !heard.isEmpty() && heard != r.language) {
        out["detected_language"] = heard;
        if (!t.otherLanguage().isEmpty())
            notes << QString("whisper hears '%1' (%2 %), not the chosen '%3': check the language or use language:\"auto\"")
                         .arg(heard)
                         .arg(int(std::lround(t.detectedProbability() * 100)))
                         .arg(r.language);
    }
    if (Transcript::isSilent(r.levels)) {
        // Nothing to hear: music mode would only make up words (it wrote "Untertitelung des ZDF, 2020")
        notes << (silentMix.isEmpty() ? QString("the audio is silent (muted track or a silent stream?): nothing to "
                                                "transcribe; check what plays with `loudness`")
                                      : "the audio is silent - " + silentMix);
    } else if (segments.isEmpty() && !req.music) {
        notes << "no speech found; singing or shouts in music: try again with music:true";
    }
    if (r.dropped > 0 && !Transcript::isSilent(r.levels))
        notes << QString("%1 word(s) of whisper's well-known made-up lines (\"Untertitelung des ZDF\", \"Thanks for "
                         "watching\" in silence) or of a piece it wrote twice left out")
                     .arg(r.dropped);
    if (!notes.isEmpty()) out["notes"] = notes;
    if (a.contains("find")) {
        // Where a sentence was said (also heard a bit wrong): its times, best first
        QStringList texts;
        for (const Transcript::Word& w : r.words) texts << w.text;
        const auto fr = [&](qint64 ms) { return offset + int(std::lround(ms / 1000.0 * f.rate.fps())); };
        QJsonArray found;
        for (const Captions::PhraseHit& h : Captions::findPhrase(texts, a["find"].toString())) {
            QStringList said;
            for (int i = h.first; i <= h.last; ++i) said << r.words[i].text;
            const int from = fr(r.words[h.first].from), to = std::max(from + 1, fr(Transcript::spokenEnd(r.words[h.last])));
            found << QJsonObject{{"from", from}, {"to", to}, {"from_s", std::round(from / f.rate.fps() * 100) / 100},
                                 {"text", said.join(' ')}, {"score", std::round(h.score * 100) / 100}};
        }
        out["found"] = found;
        if (found.isEmpty())
            notes << QString("find: '%1' was not said here (nor anything close to it)").arg(a["find"].toString()),
                out["notes"] = notes;
    }
    if (a["words"].toBool()) {
        // Word times for cutting: `to` is where the word is spoken to (pauses after it are left out)
        QJsonArray words;
        for (const Transcript::Word& w : r.words) words << transcribeWordJson(w, offset, f);
        out["words"] = words;
    }
    if (a["apply"].toBool()) {
        // Straight onto the timeline as a new subtitle track (live in the app: one undo step there)
        if (!isProjectFile(src)) fail("BAD_ARGUMENT", "apply needs a project as source (\"@app\" or a .schneidi file)");
        QJsonArray list;
        for (const SubtitleCue& c : cues) list << transcribeApplyCueJson(c, offset + length);
        QJsonObject op{{"op", "subtitles"}, {"cues", list}};
        if (a.contains("captions")) {
            // Word captions (edit op 'captions') from the word times instead of plain lines
            QJsonArray words;
            for (const Transcript::Word& w : r.words) {
                const QJsonObject wj = transcribeWordJson(w, offset, f);
                if (wj["from"].toInt() < offset + length) words << wj;
            }
            op = QJsonObject{{"op", "captions"}, {"style", a["captions"]}, {"words", words}};
            for (const char* key : {"max_words", "beats", "bpm", "first_beat"})
                if (a.contains(key)) op[key] = a[key];
        }
        if (a.contains("name")) op["name"] = a["name"];
        QJsonObject edit{{"project", src}, {"ops", QJsonArray{op}}};
        if (a.contains("timeline")) edit["timeline"] = a["timeline"];
        if (list.isEmpty()) fail("NO_SPEECH", "no speech found, nothing to apply");
        const QJsonObject done = execute(*find("edit"), edit, ctx);
        const QJsonArray tracks = done["timeline"]["subtitles"].toArray();
        QJsonObject applied{{"cues", list.size()}, {"saved", done["saved"].toBool()}};
        if (!tracks.isEmpty()) applied["track"] = tracks.last()["track"]; // the new one comes last
        if (done["live"].toBool()) applied["live"] = true;
        out["applied"] = applied;
    }
    if (a.contains("srt")) {
        const QString path = absolute(a["srt"].toString());
        QFile file(path);
        QVector<SubtitleCue> shifted = cues;
        if (!file.open(QIODevice::WriteOnly) || file.write(Subtitles::toSrt(shifted, f.rate.fps(), offset)) < 0)
            fail("WRITE_FAILED", "cannot write " + path);
        out["srt"] = path;
    }
    return out;
}

} // namespace Cli::detail
