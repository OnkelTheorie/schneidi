// SPDX-License-Identifier: AGPL-3.0-only
#include "core/ScrollTitle.h"

#include "core/ProjectFormat.h"

#include <QStringList>

#include <algorithm>
#include <cmath>

namespace ScrollTitle {

Line splitLine(const QString& line)
{
    Line l;
    l.text = line;
    int at = line.indexOf('\t');
    int width = 1;
    if (at < 0)
        for (const QString& dash : {QStringLiteral(" - "), QStringLiteral(" – "), QStringLiteral(" — ")}) {
            const int i = line.indexOf(dash);
            if (i >= 0 && (at < 0 || i < at)) at = i, width = int(dash.size());
        }
    if (at < 0) return l;
    l.columns = true;
    l.left = line.left(at).trimmed();
    l.right = line.mid(at + width).trimmed();
    return l;
}

QVector<Line> rollLines(const QString& text)
{
    QVector<Line> out;
    for (const QString& line : text.split('\n')) out << splitLine(line);
    return out;
}

QString crawlText(const QString& text)
{
    QStringList parts;
    for (const QString& line : text.split('\n'))
        if (const QString t = QString(line).replace('\t', ' ').trimmed(); !t.isEmpty()) parts << t;
    return parts.join(QStringLiteral("   •   "));
}

int lastBlockStart(const QVector<Line>& lines)
{
    int last = int(lines.size()) - 1;
    while (last >= 0 && lines[last].blank()) --last; // trailing empty lines belong to no block
    for (int i = last; i >= 0; --i)
        if (lines[i].blank()) return i + 1;
    return 0;
}

int holdFrames(int length, double fps)
{
    if (length < 4) return 0;
    return std::min(int(std::lround(2 * std::max(1.0, fps))), (length - 1) / 3);
}

double speed(int length, double extent, double frame)
{
    return length > 1 ? (frame + extent) / (length - 1) : 0.0;
}

double position(TitleScroll scroll, bool hold, double t, int length, double fps, double extent, double frame, double stopAt)
{
    if (scroll == TitleScroll::None || length <= 1) return frame;
    const double last = length - 1;
    t = std::clamp(t, 0.0, last);
    if (scroll == TitleScroll::Roll && hold) {
        const double end = last - holdFrames(length, fps);
        if (end <= 0) return stopAt;
        return frame + (stopAt - frame) * std::min(1.0, t / end);
    }
    return frame - (frame + extent) * (t / last);
}

void makeCredits(TitleStyle& t, const ProjectFormat& f)
{
    t.kind = TitleKind::Text;
    t.scroll = TitleScroll::Roll;
    t.scrollHold = false;
    t.size = std::max(12.0, std::round(std::min(f.width, f.height) / 22.0)); // 49 at 1080
    t.align = 1;
    t.posX = t.posY = 0;
    // The whole example as one text: its words are roles here ("Schnitt" = film editing, "Regie" = directing), not the
    // UI's "Schnitt" (split) or "Regie" (the Direct page) - single words would take those translations
    t.text = T("Abspann\n\nRegie\t%1\nKamera\t%1\nSchnitt\t%1\nMusik\t%1\n\nDanke fürs Zuschauen").arg(T("Name"));
}

} // namespace ScrollTitle
