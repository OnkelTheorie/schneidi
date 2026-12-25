// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Audio analysis for "Normalize audio levels" (like DaVinci Normalize Audio Levels):
// peak level (Sample Peak Program) or loudness per ITU-R BS.1770-4 (LUFS), plus frame peaks for silence detection
// and ducking. The sound comes from the own audio engine (Audio::Mixer, the same mix as the export).

#include "core/Ducking.h"
#include "core/FinishedSound.h"
#include "core/ProjectFormat.h"
#include "core/Types.h"

#include <QHash>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace AudioAnalysis {

// Peak level (sample peak, dBFS) of the clip audio between In and Out, as the timeline reads it
// (speed/reverse included), but without clip volume, fades, track and master faders.
// Silence = -200. nullopt = no audio (title, still, file missing) or canceled.
// progress(0..1) is called regularly; false cancels. Blocks (caller shows progress).
std::optional<double> clipPeakDb(const ProjectFormat& format, const Clip& clip,
                                 const std::function<bool(double)>& progress = {});

struct Loudness {
    double integrated = -200; // LUFS (silence = -200)
    double range = 0;         // Loudness Range (LU)
    double peakDb = -200;     // Sample Peak (dBFS)
    double truePeakDb = -200;   // True Peak (dBTP, 4x oversampled like BS.1770-4)
    double maxMomentary = -200; // loudest 400 ms (LUFS)
    double maxShortTerm = -200; // loudest 3 s (LUFS)
    std::vector<double> blocks; // 400 ms blocks (LoudnessMeter::integratedOf over several clips)
};
// Loudness (ITU-R BS.1770-4, integrated with gates) of the clip audio, same rules as clipPeakDb
std::optional<Loudness> clipLoudness(const ProjectFormat& format, const Clip& clip,
                                     const std::function<bool(double)>& progress = {});

// Loudness and true peak of a media file's audio stream as it is, over all its channels: the check of a finished
// render (a lossy encoder goes over the peaks of the mix it was given). nullopt = no such stream, unreadable or canceled.
std::optional<Loudness> fileLoudness(const QString& path, int stream = 0, const std::function<bool(double)>& progress = {});

// The sound of a finished export: fileLoudness of its (first) stream and, when that is too loud, the mix it was rendered
// from ([from, to) of `timeline`) for the limiter ceiling that solves it. writtenChannels and mediaLengths
// (ExportSettings::mediaLengths) as the exporter had them. A source missing by now: no mixMeasured, no ceiling.
// nullopt = no sound, unreadable, read errors or canceled.
std::optional<FinishedSound> finishedSound(const QString& path, const ProjectFormat& format, const Timeline& timeline,
                                           int from, int to, int writtenChannels,
                                           const std::function<bool(double)>& progress = {},
                                           const QHash<QString, int>& mediaLengths = {});

// "Normalize audio levels": the level of every clip in `ids` (sample peak dBFS, or with loudness the integrated
// LUFS), without its volume; with loudness also the true peaks and the loudness of all clips together (the reference
// for "relative"). Clips without sound are missing. nullopt = canceled (progress over all clips returned false).
// App dialog and CLI op both measure with this.
struct ClipLevels {
    QHash<int, double> levels;     // clip id -> dBFS or LUFS
    QHash<int, double> truePeaks;  // loudness only: clip id -> dBTP
    std::optional<double> shared;  // loudness only: all clips as one
};
std::optional<ClipLevels> measureClips(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& ids,
                                       bool loudness, const std::function<bool(double)>& progress = {});

// Loudness of the timeline mix [from, to) as it is exported (clip/track/master levels, mute/solo, limiter); a 5.1/7.1
// mix over all its channels (BS.1770 weights: surrounds +1.5 dB, LFE not counted), true peak over all channels.
// framePeaks: also the sample peak of every frame like timelineFramePeaks, in the same pass (the check before export)
// channels: 0 = the mix's own; 2 = the stereo downmix as an export in stereo writes it (limiter after the downmix)
std::optional<Loudness> timelineLoudness(const ProjectFormat& format, const Timeline& timeline, int from, int to,
                                         const std::function<bool(double)>& progress = {},
                                         std::vector<float>* framePeaks = nullptr, int channels = 0);

// The same for measuring one timeline several times (fader changes): the own engine opens a file in about a
// millisecond and mixes each measurement afresh.
class MixMeter {
public:
    explicit MixMeter(const ProjectFormat& format);
    ~MixMeter();
    std::optional<Loudness> measure(const Timeline& timeline, int from, int to,
                                    const std::function<bool(double)>& progress = {},
                                    std::vector<float>* framePeaks = nullptr, int channels = 0);

private:
    ProjectFormat m_format;
};

// Sample peak (linear, all channels) of every timeline frame of the clip, same rules as clipPeakDb
// (silence detection in schneidi-cli). Index 0 = first frame of the clip.
std::optional<std::vector<float>> clipFramePeaks(const ProjectFormat& format, const Clip& clip,
                                                 const std::function<bool(double)>& progress = {});

// Sample peak (linear) of every frame of the timeline mix [from, to) as it is exported. Index 0 = frame `from`.
std::optional<std::vector<float>> timelineFramePeaks(const ProjectFormat& format, const Timeline& timeline, int from,
                                                     int to, const std::function<bool(double)>& progress = {});

// The 400 ms loudness blocks (LoudnessMeter::integratedOf over several ranges) of the mix in each of `ranges` (sorted,
// not overlapping), loudness only: a true peak costs as much again. One pass over [first start, last end); what lies
// between the ranges is mixed too, so callers give ranges close together or call it per range.
std::vector<std::vector<double>> loudnessBlocks(const ProjectFormat& format, const Timeline& timeline,
                                                const std::vector<std::pair<int, int>>& ranges,
                                                const std::function<bool(double)>& progress = {});

// The sound itself, timeline frame by timeline frame, as planar float (48 kHz, stereo): of the clip as
// clipFramePeaks reads it, or of the timeline mix [from, to) as timelineFramePeaks (schneidi-cli `beats`).
// pcm == nullptr = a frame that could not be decoded (keeps counting sinks in step). false = no audio,
// could not mix or canceled.
using SoundSink = std::function<void(const float* pcm, int samples, int channels, int rate)>;
bool clipSound(const ProjectFormat& format, const Clip& clip, const SoundSink& sink,
               const std::function<bool(double)>& progress = {});
// channels: 2 = stereo (a 5.1/7.1 mix as its downmix: beats, waveforms), 0 = every channel of the mix (loudness).
bool timelineSound(const ProjectFormat& format, const Timeline& timeline, int from, int to, const SoundSink& sink,
                   const std::function<bool(double)>& progress = {}, int channels = 2);

// Ducking: where the audio tracks `under` (indices; the others are muted, solo ignored) have sound in the timeline
// mix (render timeline, see Project::renderTimeline). nullopt = could not mix or canceled; no tracks / empty = no range.
std::optional<Ducking::Ranges> soundRanges(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& under,
                                           const Ducking::Params& params,
                                           const std::function<bool(double)>& progress = {});
// Sample peak (linear) of every frame [0, end) of the mix of only the audio tracks `tracks` (others muted, solo ignored);
// empty = none of them has clips. nullopt = could not mix or canceled.
std::optional<std::vector<float>> tracksFramePeaks(const ProjectFormat& format, const Timeline& timeline,
                                                   const QVector<int>& tracks,
                                                   const std::function<bool(double)>& progress = {});
// Loudness of the mix [from, to) of only the audio tracks `tracks` as exported (a Loudness of silence, -200 LUFS,
// when none of them has clips). The music bed's level under the program sound.
std::optional<Loudness> tracksLoudness(const ProjectFormat& format, const Timeline& timeline, const QVector<int>& tracks,
                                       int from, int to, const std::function<bool(double)>& progress = {});

// RMS level (dBFS, power over all channels; silence -200) of each block of `blockSeconds` of a file's audio stream
// from `from` to `to` seconds (file time as Audio::Reader counts it: 0 = the picture's first frame). Room tone looks
// for the quiet of a take with it. nullopt = no such stream. speech: also the blocks with words in them (the
// heuristic voice detection of engine/AudioEvents in the same pass, `speechMargin` seconds around each), one per level.
// pick: only these channels of the stream, as a routed clip plays them (Clip::sourceChannels; empty = all).
std::optional<std::vector<double>> fileBlockLevels(const QString& path, int stream, double from, double to,
                                                   double blockSeconds, std::vector<bool>* speech = nullptr,
                                                   double speechMargin = 0, const QVector<int>& pick = {});

} // namespace AudioAnalysis
