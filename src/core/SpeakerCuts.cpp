// SPDX-License-Identifier: AGPL-3.0-only
#include "core/SpeakerCuts.h"

#include <algorithm>
#include <cmath>

namespace SpeakerCuts {

namespace {

constexpr int kHold = -2;          // nobody speaks: the shot before stays
constexpr double kSilentDb = -60;
constexpr double kMinFloorDb = -70; // the quietest room floor taken (see decide)  // below this a microphone is silent whatever its floor
constexpr double kBlockS = 0.1;    // levels are judged in blocks of this length
constexpr double kSmoothS = 0.5;   // ... averaged over this long (a word's gaps do not switch)

double toDb(float v) { return v > 1e-6f ? 20.0 * std::log10(double(v)) : -120.0; }

} // namespace

QVector<Cut> decide(const std::vector<std::vector<float>>& levels, const Params& p)
{
    const int angles = int(levels.size());
    size_t frames = 0;
    for (const auto& l : levels) frames = std::max(frames, l.size());
    if (angles == 0 || frames == 0) return {};
    const double fps = p.fps > 0 ? p.fps : 25;
    const int block = std::max(1, int(std::lround(kBlockS * fps)));
    const int blocks = int((frames + block - 1) / block);

    // Per angle and block: the peak in dB, smoothed over kSmoothS; the room noise floor = a low percentile
    std::vector<std::vector<double>> smooth(angles), raw(angles);
    std::vector<double> floorDb(angles, kSilentDb);
    const int half = std::max(0, int(std::lround(kSmoothS / kBlockS)) / 2);
    for (int a = 0; a < angles; ++a) {
        const auto& l = levels[a];
        if (l.empty()) continue;
        raw[a].assign(blocks, -120.0);
        for (int b = 0; b < blocks; ++b) {
            float peak = 0;
            for (size_t f = size_t(b) * block; f < std::min(l.size(), size_t(b + 1) * block); ++f) peak = std::max(peak, l[f]);
            raw[a][b] = toDb(peak);
        }
        smooth[a].assign(blocks, -120.0);
        for (int b = 0; b < blocks; ++b) {
            double sum = 0;
            int n = 0;
            for (int x = std::max(0, b - half); x <= std::min(blocks - 1, b + half); ++x, ++n) sum += raw[a][x];
            smooth[a][b] = sum / std::max(1, n);
        }
        // Without the digital silence before the recording starts and after it stops (padded to the sequence): it
        // would pull the floor far below the room. Silence between turns stays (a noise gate's zeros are its room)
        int first = 0, last = blocks - 1;
        while (first <= last && raw[a][first] <= -100) ++first;
        while (last >= first && raw[a][last] <= -100) --last;
        if (first > last) continue;
        std::vector<double> sorted(raw[a].begin() + first, raw[a].begin() + last + 1);
        std::sort(sorted.begin(), sorted.end());
        // A low percentile: the room between words and turns. 5 %, not more: one person who talks 90 % of the time
        // would otherwise set the floor to their own voice and never count as speaking
        // Never below a real room (-70 dB): a gate's zeros or a gap between an angle's files would otherwise put
        // this microphone 50 dB "above its floor" on mere bleed and steal the shots
        floorDb[a] = std::max(kMinFloorDb, sorted[size_t(sorted.size() * 0.05)]);
    }

    // Who speaks per block: above the own floor; the strongest (against its floor), several close together = wide
    std::vector<int> who(blocks, kHold);
    for (int b = 0; b < blocks; ++b) {
        int best = -1;
        double bestAbove = 0, secondAbove = -1e9;
        for (int a = 0; a < angles; ++a) {
            if (smooth[a].empty()) continue;
            const double level = smooth[a][b];
            const double above = level - floorDb[a];
            if (level < kSilentDb || above < p.aboveFloorDb) continue;
            if (best < 0 || above > bestAbove) {
                secondAbove = best < 0 ? secondAbove : bestAbove;
                best = a;
                bestAbove = above;
            } else {
                secondAbove = std::max(secondAbove, above);
            }
        }
        if (best < 0) continue;
        who[b] = bestAbove - secondAbove < p.marginDb && p.wide >= 0 ? p.wide : best;
    }

    // Runs of the same speaker; holds join the run before (the start: the first speaker, or the wide shot)
    struct Run {
        int from, angle; // block
    };
    std::vector<Run> runs;
    if (std::all_of(who.begin(), who.end(), [](int w) { return w == kHold; })) return {}; // nobody speaks (wide or not)
    int start = p.wide;
    if (start < 0)
        for (int w : who)
            if (w != kHold) {
                start = w;
                break;
            }
    runs.push_back({0, start});
    for (int b = 0; b < blocks; ++b)
        if (who[b] != kHold && who[b] != runs.back().angle) runs.push_back({b, who[b]});

    // Shots shorter than minShot join the one before (the first: the one after); repeated until none is left
    // In real blocks (at 24 fps a block is 2 frames = 0.083 s, not 0.1 s), so min_shot holds at every rate
    const int minBlocks = std::max(1, int(std::ceil(p.minShotS * fps / block - 1e-9)));
    for (bool changed = true; changed && runs.size() > 1;) {
        changed = false;
        for (size_t i = 0; i < runs.size(); ++i) {
            const int end = i + 1 < runs.size() ? runs[i + 1].from : blocks;
            if (end - runs[i].from >= minBlocks) continue;
            if (i == 0) runs[1].from = 0;
            runs.erase(runs.begin() + qsizetype(i));
            changed = true;
            break;
        }
        // Neighbours with the same angle after a removal are one shot
        for (size_t i = 1; i < runs.size();)
            if (runs[i].angle == runs[i - 1].angle) runs.erase(runs.begin() + qsizetype(i));
            else ++i;
    }

    // Blocks to frames, each cut a little before the voice (never before the cut before it)
    const int lead = int(std::lround(p.leadS * fps));
    QVector<Cut> cuts;
    for (const Run& r : runs) {
        int f = r.from == 0 ? 0 : std::max(0, r.from * block - lead);
        if (!cuts.isEmpty()) f = std::max(f, cuts.last().frame + 1);
        cuts << Cut{f, r.angle};
    }
    return cuts;
}

} // namespace SpeakerCuts
