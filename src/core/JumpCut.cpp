// SPDX-License-Identifier: AGPL-3.0-only
#include "core/JumpCut.h"

#include "core/Keyframes.h"
#include "core/Retime.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace JumpCut {

QVector<Jump> find(const Track& track, int minSkip)
{
    QVector<Jump> out;
    const auto plain = [](const Clip& c) {
        return c.kind == ClipKind::Media && c.enabled && !c.mediaPath.isEmpty() && !c.isRetimed();
    };
    for (int i = 0; i + 1 < track.clips.size(); ++i) {
        const Clip& a = track.clips[i];
        const Clip& b = track.clips[i + 1];
        if (a.end() != b.start || !plain(a) || !plain(b) || a.mediaPath != b.mediaPath || a.audioStream != b.audioStream)
            continue;
        const int skipped = b.in - (a.out + 1);
        if (skipped == 0 || std::abs(skipped) < std::max(1, minSkip)) continue;
        out << Jump{a.id, b.id, b.start, skipped};
    }
    return out;
}

QVector<Back> backs(const Track& track, double minBack, int teaserEnd,
                    const std::function<int(const QString&)>& fileLength)
{
    // What each clip plays of its file: [from, to) in source frames
    struct Range {
        bool ok = false;
        double from = 0, to = 0;
        double span() const { return to - from; }
    };
    const QVector<Clip>& clips = track.clips;
    QVector<Range> played;
    for (const Clip& c : clips) {
        Range r;
        r.ok = c.kind == ClipKind::Media && c.enabled && !c.mediaPath.isEmpty() && !c.reverse && !c.freeze
               && c.keepRegion.isEmpty() && c.length() > 0 && fileLength(c.mediaPath) >= 0;
        if (r.ok) {
            const RetimeMap map(c, 0);
            r.from = map.sourceAt(c.in);
            r.to = map.sourceAt(c.out + 1);
        }
        played << r;
    }
    constexpr double kSame = 1.5; // source frames: a speed rounds the edges
    const auto touching = [&](int i) { // clip i and the one after it, both from one file
        return i >= 0 && i + 1 < clips.size() && played[i].ok && played[i + 1].ok && clips[i].end() == clips[i + 1].start
               && clips[i].mediaPath == clips[i + 1].mediaPath;
    };
    const auto sameStart = [&](int i) { return touching(i) && std::abs(played[i].from - played[i + 1].from) <= kSame; };

    // A loop's cut: from the same start in the same framing, after the same range or a file played to its end
    const auto loopCut = [&](int i) {
        if (!sameStart(i) || !sameFraming(clips[i], clips[i + 1], false)) return false;
        const int length = fileLength(clips[i].mediaPath);
        return std::abs(played[i].to - played[i + 1].to) <= kSame || (length > 0 && played[i].to >= length - kSame);
    };
    // The last play of a loop may be cut short
    const auto loopEnd = [&](int i) {
        return loopCut(i - 1) && sameStart(i) && sameFraming(clips[i], clips[i + 1], false)
               && played[i + 1].to < played[i].to;
    };

    QVector<Back> out;
    for (int i = 0; i + 1 < clips.size(); ++i) {
        if (!touching(i)) continue;
        const Clip &a = clips[i], &b = clips[i + 1];
        const Range &ra = played[i], &rb = played[i + 1];
        const double back = ra.to - rb.from;
        if (back < minBack || std::min(a.length(), b.length()) < minBack) continue;
        const double va = ra.span() / a.length(), vb = rb.span() / b.length();
        if (std::min(va, vb) < 0.7 * std::max(va, vb) - 0.01) continue; // storyboard slows down to 0.7x by itself
        if ((loopCut(i) && (loopCut(i - 1) || loopCut(i + 1) || loopEnd(i + 1))) || loopEnd(i)) continue;
        if (a.end() <= teaserEnd && rb.from < ra.from - kSame) {
            bool again = false;
            for (int k = i + 1; k < clips.size() && !again; ++k)
                again = played[k].ok && clips[k].mediaPath == a.mediaPath && played[k].from <= ra.from + kSame
                        && played[k].to >= ra.to - kSame;
            if (again) continue;
        }
        Back r{a.id, b.id, b.start, back};
        r.next = ra.to;
        r.need = rb.span();
        const double from = std::max(ra.from, rb.from), to = std::min(ra.to, rb.to);
        if (to - from >= minBack) {
            const RetimeMap map(b, 0);
            r.twice = to - from;
            r.from = b.start + std::clamp(int(std::lround(map.materialAt(from))) - b.in, 0, b.length() - 1);
            r.to = b.start + std::clamp(int(std::lround(map.materialAt(to))) - b.in, r.from - b.start + 1, b.length());
            r.loop = loopCut(i);
        }
        out << r;
    }
    return out;
}

bool sameFraming(const Clip& a, const Clip& b, bool atCut)
{
    // A transform that is off shows the picture as it is (its kept values do not count)
    const auto at = [](const Clip& c, AnimParam p, bool end) {
        if (!c.transform.transformOn) return p == AnimParam::ZoomX || p == AnimParam::ZoomY ? 1.0 : 0.0;
        return Keys::valueAt(c, p, end ? c.length() - 1 : 0);
    };
    for (AnimParam p : {AnimParam::ZoomX, AnimParam::ZoomY, AnimParam::PosX, AnimParam::PosY, AnimParam::Rotation,
                        AnimParam::TiltX, AnimParam::TiltY})
        if (std::abs(at(a, p, atCut) - at(b, p, false)) > 1e-3) return false;
    return true;
}

} // namespace JumpCut
