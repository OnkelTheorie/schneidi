// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Conversation.h"

#include <algorithm>
#include <cmath>

namespace Conversation {

std::vector<int> whoFromLevels(const QVector<std::vector<float>>& peaks, const QVector<double>& thresholdsDb, int length)
{
    std::vector<int> who(size_t(std::max(0, length)), -1);
    std::vector<float> limit;
    for (int k = 0; k < peaks.size(); ++k) limit.push_back(float(std::pow(10.0, thresholdsDb.value(k, -35.0) / 20.0)));
    for (size_t f = 0; f < who.size(); ++f) {
        double best = 1.0; // the level over the threshold as a ratio: above it only
        for (int k = 0; k < peaks.size(); ++k) {
            if (f >= peaks[k].size() || limit[size_t(k)] <= 0.f) continue;
            const double over = double(peaks[k][f]) / double(limit[size_t(k)]);
            if (over > best) {
                best = over;
                who[f] = k;
            }
        }
    }
    return who;
}

std::vector<int> whoFromLabels(const QVector<Label>& labels, int length)
{
    std::vector<int> who(size_t(std::max(0, length)), -1);
    for (const Label& l : labels)
        for (int f = std::max(0, l.from); f < std::min(l.to, length); ++f) who[size_t(f)] = l.speaker;
    return who;
}

int dominant(const std::vector<int>& who, int from, int to)
{
    from = std::max(0, from);
    to = std::min(int(who.size()), to);
    QVector<int> count;
    for (int f = from; f < to; ++f) {
        const int s = who[size_t(f)];
        if (s < 0) continue;
        if (s >= count.size()) count.resize(s + 1, 0);
        ++count[s];
    }
    int best = -1;
    for (int s = 0; s < count.size(); ++s)
        if (count[s] > 0 && (best < 0 || count[s] > count[best])) best = s;
    return best;
}

QVector<Turn> turns(const std::vector<int>& who, int minTurn)
{
    const int length = int(who.size());
    // Runs of one speaker; nobody's frames belong to the run before them
    QVector<Turn> runs;
    for (int f = 0; f < length; ++f) {
        const int s = who[size_t(f)];
        if (s < 0) continue;
        if (runs.isEmpty() || runs.last().speaker != s) {
            if (!runs.isEmpty()) runs.last().to = f;
            runs << Turn{f, length, s};
        }
    }
    if (runs.isEmpty()) return {};
    runs.last().to = length;
    // A short run joins the turn before; neighbours of one speaker become one turn
    QVector<Turn> out;
    for (const Turn& r : runs) {
        if (!out.isEmpty() && (r.to - r.from < minTurn || out.last().speaker == r.speaker)) {
            out.last().to = r.to;
            continue;
        }
        out << r;
    }
    // The first one short (nothing before it to join): it belongs to the turn after it
    if (out.size() > 1 && out[0].to - out[0].from < minTurn) {
        out[1].from = out[0].from;
        out.removeFirst();
    }
    for (Turn& t : out)
        for (int f = t.from; f < t.to; ++f) t.speech += who[size_t(f)] == t.speaker;
    return out;
}

QVector<Share> shares(const std::vector<int>& who, const QVector<Turn>& turns, int speakers)
{
    QVector<Share> out(std::max(0, speakers));
    int total = 0;
    for (int s : who)
        if (s >= 0 && s < out.size()) {
            ++out[s].frames;
            ++total;
        }
    for (Share& x : out) x.share = total > 0 ? double(x.frames) / total : 0;
    for (const Turn& t : turns)
        if (t.speaker >= 0 && t.speaker < out.size()) {
            ++out[t.speaker].turns;
            out[t.speaker].longest = std::max(out[t.speaker].longest, t.speech);
        }
    return out;
}

QVector<Cutaway> cutaways(const QVector<Turn>& turns, const QVector<bool>& canShow, const CutawayParams& p,
                          const QVector<QPair<int, int>>& quiet)
{
    QVector<Cutaway> out;
    if (p.every <= 0 || p.length <= 0) return out;
    const auto shown = [&](int s) { return s >= 0 && s < canShow.size() && canShow[s]; };
    // The quiet range [from, to) touching a frame / overlapping a span (none: {-1, -1})
    const auto quietAt = [&](int f) {
        for (const auto& q : quiet)
            if (q.first <= f && f < q.second) return q;
        return QPair<int, int>{-1, -1};
    };
    const auto overlapping = [&](int from, int to) {
        for (const auto& q : quiet)
            if (q.first < to && from < q.second) return q;
        return QPair<int, int>{-1, -1};
    };
    for (int i = 0; i < turns.size(); ++i) {
        const Turn& t = turns[i];
        // Its speech: the turn without quiet at its ends, and without the quiet inside it
        int a = t.from, b = t.to;
        for (QPair<int, int> q = quietAt(a); q.first >= 0 && a < b; q = quietAt(a)) a = q.second;
        for (QPair<int, int> q = quietAt(b - 1); q.first >= 0 && a < b; q = quietAt(b - 1)) b = q.first;
        int speech = b - a;
        for (const auto& q : quiet) speech -= std::max(0, std::min(b, q.second) - std::max(a, q.first));
        if (speech <= p.every) continue;
        int listener = -1;
        if (i > 0 && turns[i - 1].speaker != t.speaker && shown(turns[i - 1].speaker)) listener = turns[i - 1].speaker;
        else if (i + 1 < turns.size() && turns[i + 1].speaker != t.speaker && shown(turns[i + 1].speaker))
            listener = turns[i + 1].speaker;
        else
            for (int s = 0; s < canShow.size() && listener < 0; ++s)
                if (s != t.speaker && shown(s)) listener = s;
        if (listener < 0) continue;
        const int lo = a + p.edge, hi = b - p.edge - p.length; // where one may start
        if (hi < lo) continue;
        const int n = speech / p.every;
        int lastEnd = -1;
        for (int k = 1; k <= n; ++k) {
            const int centre = a + int(std::lround(double(b - a) * k / (n + 1)));
            int from = std::clamp(centre - p.length / 2, lo, hi);
            // Not in a pause: right after it (once), else none here
            if (const QPair<int, int> q = overlapping(from, from + p.length); q.first >= 0) {
                from = q.second;
                if (from > hi || overlapping(from, from + p.length).first >= 0) continue;
            }
            if (lastEnd >= 0 && from < lastEnd + p.edge) continue; // never one right after the other
            out << Cutaway{from, from + p.length, t.speaker, listener};
            lastEnd = from + p.length;
        }
    }
    return out;
}

QVector<Shot> shots(const QVector<Turn>& turns, const QVector<bool>& canShow, int lead, int start)
{
    QVector<Shot> out;
    for (const Turn& t : turns) {
        if (t.speaker < 0 || t.speaker >= canShow.size() || !canShow[t.speaker]) continue;
        if (!out.isEmpty() && out.last().speaker == t.speaker) continue;
        const int f = out.isEmpty() ? start : std::max(t.from - lead, out.last().frame + 1);
        out << Shot{f, t.speaker};
    }
    return out;
}

int afterCut(int frame, const QVector<QPair<int, int>>& removed)
{
    QVector<QPair<int, int>> r = removed;
    std::sort(r.begin(), r.end());
    QVector<QPair<int, int>> merged;
    for (const auto& x : r) {
        if (x.second <= x.first) continue;
        if (!merged.isEmpty() && x.first <= merged.last().second) merged.last().second = std::max(merged.last().second, x.second);
        else merged << x;
    }
    int gone = 0;
    for (const auto& x : merged) {
        if (x.second <= frame) gone += x.second - x.first;
        else if (x.first < frame) return x.first - gone;
        else break;
    }
    return frame - gone;
}

} // namespace Conversation
