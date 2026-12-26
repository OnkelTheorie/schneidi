// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <algorithm>
#include <cmath>

// The sound of a finished export as measured on the written file (AudioAnalysis::finishedSound): lossy encoders go over
// the peaks of the mix they were given. The CLI's `render` answer and the app's render queue judge with this.
struct FinishedSound {
    // Above it players and the platforms' own encoders may clip (dBTP)
    static constexpr double kMaxTruePeakDb = -1.0;

    double truePeakDb = -200;     // dBTP over all channels
    double integratedLufs = -200; // -200 = silence, or shorter than one 400 ms block
    // Only when tooLoud(): the same range before encoding, and the master limiter's ceiling that solves it. Not
    // measured (a source is gone by now): both mean nothing, there is no recommendation
    bool mixMeasured = false;
    double mixPeakDb = 0;
    double ceilingDb = 0;

    static double shown(double db) { return std::round(db * 10) / 10; }
    // Judged as shown (0.1 dB), like `check`: "-1.0 is over -1.0" is no finding
    bool tooLoud() const { return shown(truePeakDb) > kMaxTruePeakDb; }
    // What the encoder added to the mix's peak
    double addedDb() const { return std::max(0.0, truePeakDb - mixPeakDb); }
    // The ceiling under the limit by what the encoder added, and a little more: that is not the same every time, and
    // the more it added, the less exactly it does so again (FFmpeg 9.1's AAC: 0.6 dB more on the limited mix).
    // It counts from the mix's real peak: a ceiling above that would change nothing
    double neededCeilingDb() const
    {
        return std::max(-20.0, std::floor((kMaxTruePeakDb - addedDb() * 1.15 - 0.3) * 10) / 10);
    }
};
