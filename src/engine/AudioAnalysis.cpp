// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/AudioAnalysis.h"

#include "core/Loudness.h"
#include "core/TimelineOps.h"
#include "engine/AudioEvents.h"
#include "engine/ClipFormat.h"
#include "engine/MeasureMemo.h"
#include "engine/audio/Mixer.h"
#include "engine/audio/Reader.h"

#include <QFileInfo>

#include <algorithm>
#include <cmath>
#include <memory>

namespace AudioAnalysis {

namespace {

constexpr int kRate = 48000;

using Progress = std::function<bool(double)>;
// Planar float audio of one timeline frame; pcm == nullptr = silence (mixed: nothing plays there) or a clip frame
// that could not be decoded
using Sink = std::function<void(const float* pcm, int samples, int channels, int freq)>;

// Frames of [from, to) that need mixing: where the mixer has sound plus a tail of kTailSeconds after each stretch
// (EQ/compressor/limiter tails, and the meters' 3 s window runs out on real silence), merged
constexpr double kTailSeconds = 4.0;
std::vector<std::pair<int, int>> soundFrames(const Audio::Mixer& mixer, int from, int to)
{
    std::vector<std::pair<int, int>> out;
    const int64_t tail = int64_t(kTailSeconds * mixer.rate());
    for (const auto& [s, e] : mixer.soundSpans()) {
        const int a = int(std::clamp<int64_t>(mixer.frameAt(s) - 1, from, to));
        const int b = int(std::clamp<int64_t>(mixer.frameAt(e + tail) + 1, from, to));
        if (b <= a) continue;
        if (!out.empty() && a <= out.back().second) out.back().second = std::max(out.back().second, b);
        else out.emplace_back(a, b);
    }
    // Skipped silence a whole number of the loudness meter's 100 ms chunks where the frames allow it: its blocks keep
    // their phase, so the measurement is the same as with the silence mixed
    const int64_t chunk = mixer.rate() / 10;
    int prevEnd = from;
    for (auto& [a, b] : out) {
        for (int k = a; k > prevEnd && k > a - 100; --k)
            if ((mixer.frameStart(k) - mixer.frameStart(prevEnd)) % chunk == 0) {
                a = k;
                break;
            }
        prevEnd = b;
    }
    return out;
}

// Own engine: the mixer's frames [from, to) one by one into sink (Mixer::outputChannels). false = canceled.
// skipSilence: frames without any sound (see soundFrames) are not mixed but go to sink as pcm == nullptr - a clip
// far out on the timeline must not make an analysis mix months of silence.
bool renderFrames(Audio::Mixer& mixer, int from, int to, const Progress& progress, const Sink& sink,
                  bool skipSilence = false)
{
    const int ch = mixer.outputChannels();
    std::vector<float> buf;
    float* out[Audio::Mixer::kMaxChannels];
    const std::vector<std::pair<int, int>> parts =
        skipSilence ? soundFrames(mixer, from, to) : std::vector<std::pair<int, int>>{{from, to}};
    size_t part = 0;
    for (int f = from; f < to; ++f) {
        if ((f - from) % 25 == 0) {
            if (progress && !progress(double(f - from) / (to - from))) return false;
            if (MeasureMemo::canceled()) return false; // also for callers without a progress
        }
        while (part < parts.size() && parts[part].second <= f) ++part;
        const int64_t a = mixer.frameStart(f);
        const int n = int(mixer.frameStart(f + 1) - a);
        if (part == parts.size() || f < parts[part].first) {
            sink(nullptr, n, ch, mixer.rate()); // silence
            continue;
        }
        buf.resize(size_t(n) * ch);
        for (int c = 0; c < ch; ++c) out[c] = buf.data() + size_t(c) * size_t(n);
        mixer.render(a, n, out);
        sink(buf.data(), n, ch, mixer.rate());
    }
    if (progress) progress(1.0);
    return true;
}

// Own engine: the clip's sound alone as the timeline reads it (stream, speed, reverse, ramps), without volume, pan,
// fades, transitions, effects and faders, and without the declick ramps at its edges. Frame 0 = first clip frame.
bool decodeOwn(const ProjectFormat& format, const Clip& clip, const Progress& progress, const Sink& sink)
{
    if (clip.isTitle() || clip.freeze || clip.isNested() || !QFileInfo::exists(clip.mediaPath)) return false;
    const auto reader = Audio::Reader::open(clip.mediaPath, clip.audioStream,
                                            Audio::Reader::Options{kRate, Audio::Mixer::kChannels});
    if (!reader) return false; // no such stream
    const int fileFrames = int(std::ceil(double(reader->info().end) * format.rate.fps() / kRate));
    Clip c = clip;
    c.start = 0;
    c.subframe = 0;
    c.volumeDb = 0;
    c.pan = 0;
    c.keys.remove(AnimParam::Volume);
    c.keys.remove(AnimParam::Pan);
    c.fadeIn = c.fadeOut = 0;
    c.transIn = c.transOut = 0;
    c.effects.clear();
    c.enabled = true;
    // Up to the end of the material
    if (const int len = c.retimedLength(fileFrames); len > 0) c.out = std::min(c.out, len - 1);
    if (c.out < c.in) return false;
    Timeline tl;
    tl.audio.resize(1);
    tl.audio[0].clips << c;
    tl.masterLimiter = false;
    Audio::Mixer::Options o;
    o.rate = kRate;
    o.declick = false;
    o.fileLength = [fileFrames](const QString&) { return fileFrames; };
    Audio::Mixer mixer(tl, format.rate, o);
    return renderFrames(mixer, 0, c.length(), progress, sink) && mixer.stats().missing == 0;
}

bool decode(const ProjectFormat& format, const Clip& clip, const Progress& progress, const Sink& sink)
{
    return decodeOwn(format, clip, progress, sink);
}

// The mix of timeline frames [from, to) as it is exported, frame by frame. false = could not mix or canceled.
// Frames without sound reach sink as pcm == nullptr (renderFrames skipSilence). channels: 0 = the mix's own (all
// channels of a 5.1/7.1 mix: loudness, peaks), 2 = stereo (a surround mix downmixed and limited like the export
// writes it).
bool mix(const ProjectFormat& format, const Timeline& timeline, int from, int to, const Progress& progress,
         const Sink& sink, int channels = 0)
{
    Audio::Mixer::Options o;
    o.rate = kRate;
    o.outputChannels = channels;
    o.limitOutput = true;
    Audio::Mixer mixer(timeline, format.rate, o);
    return renderFrames(mixer, from, to, progress, sink, true);
}

float framePeak(const float* pcm, int samples, int channels)
{
    float peak = 0.f;
    if (pcm)
        for (int i = 0, n = samples * channels; i < n; ++i) peak = std::max(peak, std::abs(pcm[i]));
    return peak;
}

// Names of measurements for MeasureMemo: the kind and every number that decides the value
QByteArray memoName(const char* kind, const ProjectFormat& f, int from = 0, int to = 0, int channels = 0)
{
    return QByteArray(kind) + ' ' + QByteArray::number(f.rate.num) + '/' + QByteArray::number(f.rate.den) + ' '
           + QByteArray::number(f.audioChannels) + ' ' + QByteArray::number(from) + '-' + QByteArray::number(to) + ' '
           + QByteArray::number(channels);
}

// A clip on its own as MeasureMemo's timeline
Timeline memoClip(const Clip& clip)
{
    Timeline tl;
    tl.audio.resize(1);
    tl.audio[0].clips << clip;
    return tl;
}

double toDb(float peak) { return peak > 1e-10f ? 20.0 * std::log10(double(peak)) : -200.0; }

// Loudness of planar float audio blocks (meters fed by measure())
struct Measure {
    LoudnessMeter meter;
    TruePeakMeter truePeak;
    float peak = 0.f;
    double maxMomentary = LoudnessMeter::kSilence, maxShortTerm = LoudnessMeter::kSilence;
    void add(const float* pcm, int samples, int channels, int freq)
    {
        if (!pcm) return;
        meter.addPlanar(pcm, samples, channels, freq);
        truePeak.addPlanar(pcm, samples, channels, freq);
        peak = std::max(peak, framePeak(pcm, samples, channels));
        maxMomentary = std::max(maxMomentary, meter.momentary());
        maxShortTerm = std::max(maxShortTerm, meter.shortTerm());
    }
    Loudness result() const
    {
        Loudness l;
        l.integrated = meter.integrated();
        l.range = meter.range();
        l.peakDb = toDb(peak);
        l.truePeakDb = truePeak.maxDb();
        l.maxMomentary = maxMomentary;
        l.maxShortTerm = maxShortTerm;
        l.blocks = meter.blocks();
        return l;
    }
};

} // namespace

std::optional<double> clipPeakDb(const ProjectFormat& format, const Clip& clip,
                                 const std::function<bool(double)>& progress)
{
    return MeasureMemo::of(memoName("clip peak", format), memoClip(clip), [&]() -> std::optional<double> {
        float peak = 0.f;
        const bool ok = decode(format, clip, progress, [&](const float* pcm, int samples, int channels, int) {
            peak = std::max(peak, framePeak(pcm, samples, channels));
        });
        if (!ok) return std::nullopt;
        return toDb(peak);
    });
}

std::optional<ClipLevels> measureClips(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& ids,
                                       bool loudness, const std::function<bool(double)>& progress)
{
    ClipLevels out;
    std::vector<double> blocks; // 400 ms blocks of all clips -> their loudness together
    for (int i = 0; i < ids.size(); ++i) {
        const Clip* c = TimelineOps::findClip(timeline, ids[i]);
        if (!c) continue;
        bool go = true;
        const auto step = [&](double f) {
            if (progress && !progress((i + f) / ids.size())) go = false;
            return go;
        };
        if (loudness) {
            if (const auto l = clipLoudness(format, *c, step)) {
                out.levels[c->id] = l->integrated;
                out.truePeaks[c->id] = l->truePeakDb;
                blocks.insert(blocks.end(), l->blocks.begin(), l->blocks.end());
            }
        } else if (const auto peak = clipPeakDb(format, *c, step)) {
            out.levels[c->id] = *peak;
        }
        if (!go) return std::nullopt;
    }
    if (loudness) out.shared = LoudnessMeter::integratedOf(blocks);
    return out;
}

std::optional<Loudness> clipLoudness(const ProjectFormat& format, const Clip& clip,
                                     const std::function<bool(double)>& progress)
{
    return MeasureMemo::of(memoName("clip loudness", format), memoClip(clip), [&]() -> std::optional<Loudness> {
        Measure m;
        const bool ok = decode(format, clip, progress, [&](const float* pcm, int samples, int channels, int freq) {
            m.add(pcm, samples, channels, freq);
        });
        if (!ok) return std::nullopt;
        return m.result();
    });
}

std::optional<Loudness> fileLoudness(const QString& path, int stream, const std::function<bool(double)>& progress)
{
    const auto reader = Audio::Reader::open(path, stream, Audio::Reader::Options{kRate, 0});
    if (!reader) return std::nullopt;
    const int ch = reader->channels();
    const int64_t start = reader->info().start, end = reader->info().end;
    if (ch < 1 || end <= start) return std::nullopt;
    constexpr int kBlock = kRate / 10; // the loudness meter's 100 ms chunks
    std::vector<float> buf(size_t(kBlock) * size_t(ch));
    std::vector<float*> out(static_cast<size_t>(ch));
    Measure m;
    for (int64_t pos = start; pos < end; pos += kBlock) {
        if (progress && (pos - start) % (10 * kBlock) == 0 && !progress(double(pos - start) / double(end - start)))
            return std::nullopt;
        const int n = int(std::min<int64_t>(kBlock, end - pos));
        for (int c = 0; c < ch; ++c) out[size_t(c)] = buf.data() + size_t(c) * size_t(n);
        if (!reader->read(pos, n, out.data())) return std::nullopt;
        m.add(buf.data(), n, ch, kRate);
    }
    // Silence where the file could not be read or decoded: no value rather than one of a part of it
    if (reader->stats().readErrors > 0 || reader->stats().decodeErrors > 0) return std::nullopt;
    // The peaks between the last samples: the meter's filter runs out (the loudness counts the file alone)
    m.truePeak.add(TruePeakMeter::kTaps - 1, ch, kRate, [](int, int) { return 0.f; });
    return m.result();
}

std::optional<FinishedSound> finishedSound(const QString& path, const ProjectFormat& format, const Timeline& timeline,
                                           int from, int to, int writtenChannels,
                                           const std::function<bool(double)>& progress,
                                           const QHash<QString, int>& mediaLengths)
{
    const auto file = fileLoudness(path, 0, progress);
    if (!file) return std::nullopt;
    FinishedSound s;
    s.truePeakDb = file->truePeakDb;
    s.integratedLufs = file->integrated;
    if (!s.tooLoud()) return s;
    // The mix as the Exporter makes it: the project's media lengths, mono as the mean of the limited stereo mix
    Audio::Mixer::Options o;
    o.rate = kRate;
    o.outputChannels = writtenChannels > 0 ? std::max(2, writtenChannels) : 0;
    o.limitOutput = true;
    o.fileLength = [mediaLengths](const QString& p) { return mediaLengths.value(p); };
    Audio::Mixer mixer(timeline, format.rate, o);
    Measure m;
    std::vector<float> mono;
    const bool whole = renderFrames(mixer, from, to, progress, [&](const float* pcm, int samples, int channels, int freq) {
        if (pcm && writtenChannels == 1) {
            mono.resize(size_t(samples));
            for (int i = 0; i < samples; ++i) mono[size_t(i)] = (pcm[i] + pcm[samples + i]) / 2;
            m.add(mono.data(), samples, 1, freq);
        } else {
            m.add(pcm, samples, channels, freq);
        }
    }, true);
    // A source that is gone by now plays as silence: no ceiling from a mix that was not rendered
    if (!whole || mixer.stats().missing > 0) return s;
    s.mixMeasured = true;
    s.mixPeakDb = m.result().truePeakDb;
    s.ceilingDb = s.neededCeilingDb();
    return s;
}

std::optional<Loudness> timelineLoudness(const ProjectFormat& format, const Timeline& timeline, int from, int to,
                                         const std::function<bool(double)>& progress, std::vector<float>* framePeaks,
                                         int channels)
{
    return MixMeter(format).measure(timeline, from, to, progress, framePeaks, channels);
}

MixMeter::MixMeter(const ProjectFormat& format) : m_format(format) {}

MixMeter::~MixMeter() = default;

std::optional<Loudness> MixMeter::measure(const Timeline& timeline, int from, int to,
                                          const std::function<bool(double)>& progress, std::vector<float>* framePeaks,
                                          int channels)
{
    if (to <= from) return std::nullopt;
    using Result = std::pair<std::optional<Loudness>, std::vector<float>>;
    const QByteArray name = memoName(framePeaks ? "mix loudness, peaks" : "mix loudness", m_format, from, to, channels);
    Result r = MeasureMemo::of(name, timeline, [&]() -> Result {
        Measure m;
        std::vector<float> peaks;
        if (framePeaks) peaks.reserve(size_t(to - from));
        const Sink sink = [&](const float* pcm, int samples, int channels, int freq) {
            m.add(pcm, samples, channels, freq);
            if (framePeaks) peaks.push_back(framePeak(pcm, samples, channels));
        };
        if (!mix(m_format, timeline, from, to, progress, sink, channels)) return {std::nullopt, std::move(peaks)};
        return {m.result(), std::move(peaks)};
    });
    if (framePeaks) *framePeaks = std::move(r.second);
    return r.first;
}

std::optional<std::vector<float>> clipFramePeaks(const ProjectFormat& format, const Clip& clip,
                                                 const std::function<bool(double)>& progress)
{
    using Peaks = std::optional<std::vector<float>>;
    return MeasureMemo::of(memoName("clip peaks", format), memoClip(clip), [&]() -> Peaks {
        std::vector<float> peaks;
        const bool ok = decode(format, clip, progress, [&](const float* pcm, int samples, int channels, int) {
            peaks.push_back(framePeak(pcm, samples, channels));
        });
        if (!ok) return std::nullopt;
        return peaks;
    });
}

std::optional<std::vector<float>> timelineFramePeaks(const ProjectFormat& format, const Timeline& timeline, int from,
                                                     int to, const std::function<bool(double)>& progress)
{
    if (to <= from) return std::nullopt;
    using Peaks = std::optional<std::vector<float>>;
    return MeasureMemo::of(memoName("mix peaks", format, from, to), timeline, [&]() -> Peaks {
        std::vector<float> peaks;
        peaks.reserve(size_t(to - from));
        const bool ok = mix(format, timeline, from, to, progress, [&](const float* pcm, int samples, int channels, int) {
            peaks.push_back(framePeak(pcm, samples, channels));
        });
        if (!ok) return std::nullopt;
        return peaks;
    });
}

std::vector<std::vector<double>> loudnessBlocks(const ProjectFormat& format, const Timeline& timeline,
                                                const std::vector<std::pair<int, int>>& ranges,
                                                const std::function<bool(double)>& progress)
{
    std::vector<std::vector<double>> out;
    if (ranges.empty()) return out;
    QByteArray name = memoName("blocks", format);
    for (const auto& [from, to] : ranges) name += ' ' + QByteArray::number(from) + '-' + QByteArray::number(to);
    return MeasureMemo::of(name, timeline, [&] {
        std::vector<LoudnessMeter> meters(ranges.size());
        int frame = ranges.front().first;
        size_t r = 0;
        timelineSound(format, timeline, ranges.front().first, ranges.back().second,
                      [&](const float* pcm, int samples, int channels, int rate) {
                          while (r < ranges.size() && frame >= ranges[r].second) ++r;
                          if (r < ranges.size() && frame >= ranges[r].first && pcm)
                              meters[r].addPlanar(pcm, samples, channels, rate);
                          ++frame;
                      },
                      progress, 0); // loudness over every channel of a 5.1/7.1 mix
        out.reserve(meters.size());
        for (const LoudnessMeter& m : meters) out.push_back(m.blocks());
        return out;
    });
}

bool clipSound(const ProjectFormat& format, const Clip& clip, const SoundSink& sink,
               const std::function<bool(double)>& progress)
{
    return decode(format, clip, progress, sink);
}

bool timelineSound(const ProjectFormat& format, const Timeline& timeline, int from, int to, const SoundSink& sink,
                   const std::function<bool(double)>& progress, int channels)
{
    // Skipped silence is real silence here (nullptr means "could not be decoded" to these sinks)
    std::vector<float> zeros;
    const Sink silent = [&](const float* pcm, int samples, int channels, int rate) {
        if (!pcm) {
            zeros.resize(size_t(samples) * size_t(channels), 0.f);
            pcm = zeros.data();
        }
        sink(pcm, samples, channels, rate);
    };
    return to > from && mix(format, timeline, from, to, progress, silent, channels);
}

namespace {
// The timeline with only `tracks` audible (solo ignored); false = none of them has clips
bool onlyTracks(Timeline& tl, const QVector<int>& tracks)
{
    bool any = false;
    for (int i = 0; i < tl.audio.size(); ++i) {
        tl.audio[i].muted = !tracks.contains(i);
        tl.audio[i].solo = false;
        any = any || (!tl.audio[i].muted && !tl.audio[i].clips.isEmpty());
    }
    return any;
}
} // namespace

std::optional<std::vector<float>> tracksFramePeaks(const ProjectFormat& format, const Timeline& timeline,
                                                   const QVector<int>& tracks, const std::function<bool(double)>& progress)
{
    Timeline tl = timeline;
    const int end = TimelineOps::endFrame(tl);
    if (!onlyTracks(tl, tracks) || end <= 0) return std::vector<float>{};
    return timelineFramePeaks(format, tl, 0, end, progress);
}

std::optional<Loudness> tracksLoudness(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& tracks,
                                       int from, int to, const std::function<bool(double)>& progress)
{
    Timeline tl = timeline;
    if (!onlyTracks(tl, tracks) || to <= from) return Loudness{};
    return timelineLoudness(format, tl, from, to, progress);
}

std::optional<Ducking::Ranges> soundRanges(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& under,
                                           const Ducking::Params& params, const std::function<bool(double)>& progress)
{
    const auto peaks = tracksFramePeaks(format, timeline, under, progress);
    if (!peaks) return std::nullopt;
    return Ducking::soundRanges(*peaks, 0, params);
}

std::optional<std::vector<double>> fileBlockLevels(const QString& path, int stream, double from, double to,
                                                   double blockSeconds, std::vector<bool>* speech, double speechMargin,
                                                   const QVector<int>& pick)
{
    Audio::Reader::Options ro{kRate, 0};
    ro.pick.assign(pick.begin(), pick.end());
    const auto reader = Audio::Reader::open(path, stream, ro);
    if (!reader) return std::nullopt;
    const int ch = std::max(1, reader->channels());
    const int block = std::max(1, int(std::lround(blockSeconds * kRate)));
    const int64_t start = int64_t(std::llround(std::max(0.0, from) * kRate));
    const int64_t end = int64_t(std::llround(std::max(from, to) * kRate));
    std::vector<float> buf(size_t(block) * ch);
    std::vector<float*> out(ch);
    for (int c = 0; c < ch; ++c) out[c] = buf.data() + size_t(c) * block;
    std::vector<double> levels;
    // The voice detection in the same pass: mono, 48 -> 16 kHz by the mean of 3 samples (a gentle low-pass, enough
    // for its pitch and loudness features); only its small features are kept, not the sound
    static_assert(kRate % AudioEvents::kRate == 0);
    constexpr int kDown = kRate / AudioEvents::kRate;
    std::unique_ptr<AudioEvents::Listener> listener = speech ? std::make_unique<AudioEvents::Listener>() : nullptr;
    std::vector<float> mono;
    double acc = 0;
    int accN = 0;
    for (int64_t pos = start; pos + block <= end; pos += block) {
        reader->read(pos, block, out.data());
        double sum = 0;
        for (float v : buf) sum += double(v) * v;
        const double ms = sum / (double(block) * ch);
        levels.push_back(ms > 1e-20 ? 10 * std::log10(ms) : -200.0);
        if (!listener) continue;
        mono.clear();
        for (int i = 0; i < block; ++i) {
            double m = 0;
            for (int c = 0; c < ch; ++c) m += out[c][i];
            acc += m / ch;
            if (++accN == kDown) {
                mono.push_back(float(acc / kDown));
                acc = 0;
                accN = 0;
            }
        }
        listener->add(mono.data(), int(mono.size()));
    }
    if (listener) {
        speech->assign(levels.size(), false);
        for (const AudioEvents::Event& ev : listener->finish()) {
            if (ev.kind != "speech") continue;
            const int a = std::max(0, int(std::floor((ev.from - speechMargin) / blockSeconds)));
            const int b = std::min(int(levels.size()), int(std::ceil((ev.to + speechMargin) / blockSeconds)));
            for (int i = a; i < b; ++i) (*speech)[size_t(i)] = true;
        }
    }
    return levels;
}

} // namespace AudioAnalysis
