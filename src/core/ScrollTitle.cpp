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

QStringList wrapText(const QString& text, const std::function<double(const QString&)>& width, double room)
{
    if (text.isEmpty() || width(text) <= room) return {text};
    // The pieces it may break after: words (at spaces) and, for a word wider than the room, its hyphens
    QStringList pieces;
    for (const QString& word : text.split(' ', Qt::SkipEmptyParts)) {
        if (width(word) <= room || !word.contains('-')) {
            pieces << word;
            continue;
        }
        int from = 0;
        for (int i = word.indexOf('-'); i >= 0; i = word.indexOf('-', i + 1)) {
            if (i + 1 >= word.size()) break;
            pieces << word.mid(from, i + 1 - from) + QChar(0x200B); // (zero-width: "glued" to the next piece)
            from = i + 1;
        }
        pieces << word.mid(from);
    }
    QStringList out;
    QString cur;
    for (const QString& piece : pieces) {
        const bool glued = cur.endsWith(QChar(0x200B));
        const QString base = glued ? cur.chopped(1) : cur;
        const QString next = cur.isEmpty() ? piece : glued ? base + piece : base + ' ' + piece;
        if (cur.isEmpty() || width(QString(next).remove(QChar(0x200B))) <= room) {
            cur = next;
            continue;
        }
        out << QString(cur).remove(QChar(0x200B));
        cur = piece; // (a single piece wider than the room stays whole: nothing to break it at)
    }
    if (!cur.isEmpty()) out << QString(cur).remove(QChar(0x200B));
    return out;
}

QVector<Line> wrapLines(const QVector<Line>& lines, const std::function<double(const QString&)>& width, double leftRoom,
                        double rightRoom, double fullRoom)
{
    QVector<Line> out;
    for (const Line& line : lines) {
        if (line.blank()) {
            out << line;
            continue;
        }
        if (!line.columns) {
            for (const QString& part : wrapText(line.text, width, fullRoom)) {
                Line l;
                l.text = part;
                out << l;
            }
            continue;
        }
        const QStringList left = wrapText(line.left, width, leftRoom), right = wrapText(line.right, width, rightRoom);
        for (int i = 0; i < std::max(left.size(), right.size()); ++i) {
            Line l;
            l.columns = true;
            l.left = i < left.size() ? left[i] : QString();
            l.right = i < right.size() ? right[i] : QString();
            l.text = l.left + '\t' + l.right;
            out << l;
        }
    }
    return out;
}

Rooms rooms(double frameWidth, double centreX, double gap, double em)
{
    const double margin = frameWidth * 0.05, least = 6 * em;
    return {std::max(least, centreX - gap / 2 - margin), std::max(least, frameWidth - margin - centreX - gap / 2),
            std::max(least, frameWidth - 2 * margin)};
}

bool tooWide(const QVector<Line>& wrapped, const std::function<double(const QString&)>& width, const Rooms& r)
{
    for (const Line& l : wrapped) {
        if (l.blank()) continue;
        if (l.columns ? width(l.left) > r.left || width(l.right) > r.right : width(l.text) > r.full) return true;
    }
    return false;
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

double linesPerSecond(bool hold, int length, double fps, double extent, double frame, double stopAt, double lineSpacing)
{
    if (length <= 1 || lineSpacing <= 0 || fps <= 0) return 0;
    const double moving = hold ? length - 1 - holdFrames(length, fps) : length - 1;
    const double distance = hold ? frame - stopAt : frame + extent;
    if (moving <= 0) return distance > 0 ? 1e9 : 0;
    return distance / lineSpacing / (moving / fps);
}

int lengthFor(bool hold, double fps, double extent, double frame, double stopAt, double lineSpacing, double rate)
{
    if (lineSpacing <= 0 || fps <= 0 || rate <= 0) return 0;
    const double distance = hold ? frame - stopAt : frame + extent;
    const double moving = std::max(1.0, distance / lineSpacing / rate * fps);
    return int(std::ceil(moving)) + 1 + (hold ? int(std::lround(2 * fps)) : 0);
}

void newScrollLook(TitleStyle& t, const ProjectFormat& f)
{
    t.outlineOn = true;
    t.outlineColor = Qt::black;
    t.outlineRef = 0;
    t.outlineWidth = std::max(1.0, std::round(3.5 * f.height / 1080.0 * 2) / 2); // 3.5 at 1080, 2.5 at 720, 7 at 2160
}

void makeCredits(TitleStyle& t, const ProjectFormat& f)
{
    t.kind = TitleKind::Text;
    t.scroll = TitleScroll::Roll;
    t.scrollHold = false;
    t.size = std::max(12.0, std::round(std::min(f.width, f.height) / 22.0)); // 49 at 1080
    t.align = 1;
    t.posX = t.posY = 0;
    newScrollLook(t, f);
    // The whole example as one text: its words are roles here ("Schnitt" = film editing, "Regie" = directing), not the
    // UI's "Schnitt" (split) or "Regie" (the Direct page) - single words would take those translations
    t.text = T("Abspann\n\nRegie\t%1\nKamera\t%1\nSchnitt\t%1\nMusik\t%1\n\nDanke fürs Zuschauen").arg(T("Name"));
}

} // namespace ScrollTitle
