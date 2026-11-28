// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Dub.h"

#include <climits>

#include "core/I18n.h"

#include <QStringList>

#include <algorithm>
#include <cmath>

namespace Dub {

int msToFrames(qint64 ms, double fps)
{
    if (ms <= 0) return 0;
    const double rate = fps > 0.0 ? fps : 25.0;
    return std::max(1, int(std::lround(double(ms) * rate / 1000.0)));
}

Plan plan(const QVector<LineInput>& inputs, double fps, double maxSpeed)
{
    Plan out;
    if (inputs.isEmpty()) return out;
    const double rate = fps > 0.0 ? fps : 25.0;
    const double cap = std::clamp(maxSpeed, kMinMaxSpeed, kMaxMaxSpeed);
    const int tailFrames = int(std::lround(kLastCueTailSeconds * rate));
    out.lines.reserve(inputs.size());
    out.trimFrames = int(std::lround(kTrimSeconds * rate));

    for (int i = 0; i < inputs.size(); ++i) {
        const LineInput& in = inputs[i];
        LineDecision d;
        d.cueNumber = in.cueNumber > 0 ? in.cueNumber : i + 1;
        d.start = in.start;
        d.end = in.end;
        d.naturalFrames = std::max(0, in.naturalFrames);
        const int cueLength = std::max(0, in.end - in.start);
        d.room = (i + 1 < inputs.size()) ? std::max(0, inputs[i + 1].start - in.start) : cueLength + tailFrames;

        if (d.naturalFrames <= 0) {
            d.speed = 1.0;
            d.runsIntoPause = false;
            d.spedUp = false;
            d.tooLong = false;
        } else if (d.naturalFrames <= d.room) {
            d.speed = 1.0;
            d.spedUp = false;
            d.tooLong = false;
            d.runsIntoPause = d.naturalFrames > cueLength;
        } else {
            const double required = d.room > 0 ? double(d.naturalFrames) / double(d.room) : cap + 1.0;
            if (required > cap + 1e-9) {
                d.speed = cap;
                d.tooLong = true;
            } else {
                // Round up to 2 decimal places so the re-spoken line stays inside its room and produces clean cache keys
                const double rounded = std::ceil(required * 100.0 - 1e-9) / 100.0;
                d.speed = std::clamp(rounded, 1.0, cap);
                d.tooLong = false;
            }
            d.spedUp = d.speed > 1.0 + 1e-6;
            d.runsIntoPause = double(d.naturalFrames) / d.speed > double(cueLength) + 1e-6;
        }

        if (d.spedUp) ++out.spedUpCount;
        if (d.tooLong) {
            ++out.tooLongCount;
            out.tooLongCues << d.cueNumber;
        }
        out.lines << d;
    }
    return out;
}

Lanes lanes(const Plan& plan, const QVector<int>& spokenFrames)
{
    Lanes result;
    const int n = int(plan.lines.size());
    result.lines.reserve(n);
    int laneLast[2] = {-1, -1};
    int laneEnd[2] = {0, 0};
    const auto startOf = [&](int i) { return std::max(0, plan.lines[i].start); };
    // Ends the lane's last line one frame before `at`
    const auto trimTo = [&](int lane, int at) {
        const int prev = laneLast[lane];
        result.lines[prev].out = std::max(0, std::min(result.lines[prev].out, at - startOf(prev) - 1));
        laneEnd[lane] = std::min(laneEnd[lane], at);
    };

    for (int i = 0; i < n; ++i) {
        const int start = startOf(i);
        const int length = (i < spokenFrames.size() && spokenFrames[i] > 0) ? spokenFrames[i] : 1;
        // A line the plan let fit (not too long) that runs on a little anyway: Piper keeps the pause between
        // sentences at every speed and lengths round, so a few frames (mostly silence) - trimmed, never a second
        // track for them. More than trimFrames would cut words: it keeps its length and the next goes over
        for (int lane = 0; lane < 2; ++lane)
            if (laneLast[lane] >= 0 && start < laneEnd[lane] && !plan.lines[laneLast[lane]].tooLong
                && laneEnd[lane] - start <= plan.trimFrames)
                trimTo(lane, start);
        const bool busy0 = laneLast[0] >= 0 && start < laneEnd[0];
        const bool busy1 = laneLast[1] >= 0 && start < laneEnd[1];

        int lane = busy0 ? 1 : 0;
        if (busy0 && busy1) {
            // Both still speaking: cut the one that loses less (that ends sooner) and take its lane
            lane = laneEnd[0] <= laneEnd[1] ? 0 : 1;
            result.lines[laneLast[lane]].cut = true;
            ++result.cutCount;
            trimTo(lane, start);
        }

        if (lane == 1) ++result.secondTrackCount;
        result.lines << LinePlacement{lane, length - 1, false};
        laneLast[lane] = i;
        laneEnd[lane] = int(std::min<qint64>(qint64(start) + length, INT_MAX));
    }
    return result;
}

QVector<int> appendProbeTracks(Timeline& tl, const ClipLanes& built)
{
    QVector<int> added;
    for (const QVector<Clip>& lane : built.clips) {
        if (lane.isEmpty()) continue;
        Track voice;
        voice.kind = TrackKind::Audio;
        voice.clips = lane;
        added << int(tl.audio.size());
        tl.audio << std::move(voice);
    }
    return added;
}

ClipLanes buildClips(const Plan& plan, const QVector<SpokenFile>& files)
{
    ClipLanes out;
    const int n = int(std::min(plan.lines.size(), files.size()));
    if (n <= 0) return out;

    QVector<int> spokenFrames;
    spokenFrames.reserve(n);
    for (int i = 0; i < n; ++i) spokenFrames << files[i].length;
    out.placement = lanes(plan, spokenFrames);

    bool hasSecondLane = false;
    for (int i = 0; i < n; ++i)
        if (out.placement.lines[i].lane == 1) {
            hasSecondLane = true;
            break;
        }
    out.clips.resize(hasSecondLane ? 2 : 1);
    for (int i = 0; i < n; ++i) {
        const LinePlacement& lp = out.placement.lines[i];
        Clip c;
        c.kind = ClipKind::Media;
        c.mediaPath = files[i].mediaPath;
        c.start = std::max(0, plan.lines[i].start);
        c.in = 0;
        c.out = lp.out;
        c.audioStream = 0;
        out.clips[lp.lane] << std::move(c);
    }
    return out;
}

QString defaultTrackName(const QString& subtitleTrackName)
{
    const QString name = subtitleTrackName.simplified();
    return name.isEmpty() ? T("Nachsprechen") : T("Nachsprechen (%1)").arg(name);
}

QString summaryNote(const Plan& plan, const Lanes& placement)
{
    const int total = int(plan.lines.size());
    QString note;
    if (plan.tooLongCount <= 0) {
        note = QStringLiteral("%1 lines, %2 sped up, 0 too long").arg(total).arg(plan.spedUpCount);
    } else {
        QStringList nums;
        nums.reserve(plan.tooLongCues.size());
        for (int n : plan.tooLongCues) nums << QString::number(n);
        note = QStringLiteral("%1 lines, %2 sped up, %3 too long (cue numbers %4)")
                   .arg(total)
                   .arg(plan.spedUpCount)
                   .arg(plan.tooLongCount)
                   .arg(nums.join(QStringLiteral(", ")));
    }
    if (placement.secondTrackCount > 0)
        note += QStringLiteral(", %1 on a second track").arg(placement.secondTrackCount);
    if (placement.cutCount > 0)
        note += QStringLiteral(", %1 cut").arg(placement.cutCount);
    return note;
}

QString statusSummary(const Plan& plan, const Lanes& placement)
{
    const int total = int(plan.lines.size());
    QString note;
    if (plan.tooLongCount <= 0) {
        note = T("Nachsprechen: %1 Zeilen, %2 beschleunigt, 0 zu lang").arg(total).arg(plan.spedUpCount);
    } else {
        QStringList nums;
        nums.reserve(plan.tooLongCues.size());
        for (int n : plan.tooLongCues) nums << QString::number(n);
        note = T("Nachsprechen: %1 Zeilen, %2 beschleunigt, %3 zu lang (Untertitel %4)")
                   .arg(total)
                   .arg(plan.spedUpCount)
                   .arg(plan.tooLongCount)
                   .arg(nums.join(QStringLiteral(", ")));
    }
    if (placement.secondTrackCount > 0)
        note += QStringLiteral(", ") + T("%1 auf zweiter Spur").arg(placement.secondTrackCount);
    if (placement.cutCount > 0)
        note += QStringLiteral(", ") + T("%1 gekürzt").arg(placement.cutCount);
    return note;
}

} // namespace Dub
