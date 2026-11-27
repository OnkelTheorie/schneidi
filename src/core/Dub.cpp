// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Dub.h"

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

QString defaultTrackName(const QString& subtitleTrackName)
{
    const QString name = subtitleTrackName.simplified();
    return name.isEmpty() ? T("Nachsprechen") : T("Nachsprechen (%1)").arg(name);
}

QString summaryNote(const Plan& plan)
{
    const int total = int(plan.lines.size());
    if (plan.tooLongCount <= 0)
        return QStringLiteral("%1 lines, %2 sped up, 0 too long").arg(total).arg(plan.spedUpCount);
    QStringList nums;
    nums.reserve(plan.tooLongCues.size());
    for (int n : plan.tooLongCues) nums << QString::number(n);
    return QStringLiteral("%1 lines, %2 sped up, %3 too long (cue numbers %4)")
        .arg(total)
        .arg(plan.spedUpCount)
        .arg(plan.tooLongCount)
        .arg(nums.join(QStringLiteral(", ")));
}

QString statusSummary(const Plan& plan)
{
    const int total = int(plan.lines.size());
    if (plan.tooLongCount <= 0)
        return T("Nachsprechen: %1 Zeilen, %2 beschleunigt, 0 zu lang").arg(total).arg(plan.spedUpCount);
    QStringList nums;
    nums.reserve(plan.tooLongCues.size());
    for (int n : plan.tooLongCues) nums << QString::number(n);
    return T("Nachsprechen: %1 Zeilen, %2 beschleunigt, %3 zu lang (Untertitel %4)")
        .arg(total)
        .arg(plan.spedUpCount)
        .arg(plan.tooLongCount)
        .arg(nums.join(QStringLiteral(", ")));
}

} // namespace Dub
