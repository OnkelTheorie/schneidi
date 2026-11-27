// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Scrolling titles (0.27, TitleStyle::scroll): credits rolling up through the picture and a crawl running along the
// bottom. Pure data functions: how the text splits into lines and columns, where it is at a clip frame, the built-in
// "Abspann" (credits). The picture engine (engine/picture/Renderer drawScroll) lays the lines out once in tiles and
// moves them by these positions (sub-pixel, no new layout per frame).

#include "core/Types.h"

#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

struct ProjectFormat;

namespace ScrollTitle {

// One line of a roll: plain text, or two columns (a tab or the first " - " / " – " / " — " splits it: the role
// right-aligned before the middle, the name left-aligned after it). An empty line keeps its height (gaps between blocks)
struct Line {
    QString text;        // the whole line (plain lines)
    QString left, right; // columns
    bool columns = false;
    bool blank() const { return columns ? left.trimmed().isEmpty() && right.trimmed().isEmpty() : text.trimmed().isEmpty(); }
    bool operator==(const Line&) const = default;
};
Line splitLine(const QString& line);
// The lines a roll shows (its text split at \n, each by splitLine)
QVector<Line> rollLines(const QString& text);
// A text wider than `room` (width: its width in px) as lines that fit: broken at spaces, a word that alone is too wide
// after its hyphens; a piece with nothing to break at stays whole (wider). One fitting text: itself
QStringList wrapText(const QString& text, const std::function<double(const QString&)>& width, double room);
// A roll's lines wrapped to the picture: a role wider than leftRoom, a name wider than rightRoom, a plain line wider
// than fullRoom continues on the next lines (columns: in its column, the other one empty there). Blank lines stay
QVector<Line> wrapLines(const QVector<Line>& lines, const std::function<double(const QString&)>& width, double leftRoom,
                        double rightRoom, double fullRoom);
// The room wrapLines gives (frame px): a role left of the middle, a name right of it, a plain line; a 5 % margin each
// side, at least six em wide (even with the title far to one side). centreX: the roll's middle, gap: between columns
struct Rooms {
    double left = 0, right = 0, full = 0;
};
Rooms rooms(double frameWidth, double centreX, double gap, double em);
// Is a line of wrapLines' result still wider than its room (a word with nothing to break at)? The Inspector says so
bool tooWide(const QVector<Line>& wrapped, const std::function<double(const QString&)>& width, const Rooms& r);
// The one line a crawl shows: the text's lines without the empty ones, joined by a wide dot ("A   •   B")
QString crawlText(const QString& text);
// The first line of a roll's last block: the lines after its last empty line (that has text after it); 0 = one block
int lastBlockStart(const QVector<Line>& lines);

// Frames a held roll's last block stays in the middle: 2 s, at most a third of the clip
int holdFrames(int length, double fps);

// Where the text is at clip frame t (fractional; held inside the clip) of a clip `length` frames long, along the
// scroll axis in pixels of the picture: Roll = the top of the text block from the top of the frame, from `frame`
// (first frame: just below the picture) to -extent (last frame: just above it, out); Crawl = the left edge of the line
// from the left edge of the frame, from `frame` (just right of the picture) to -extent. Constant speed: the text passes
// exactly once, a longer clip moves it slower. hold (roll): from `frame` to stopAt (the block's top when its last block
// is in the middle) by frame length - 1 - holdFrames, standing there after
double position(TitleScroll scroll, bool hold, double t, int length, double fps, double extent, double frame, double stopAt);
// Pixels the text moves per frame (unheld; 0 for a clip of one frame)
double speed(int length, double extent, double frame);

// The look a NEW roll or crawl starts with: a thin black outline (3.5 px at 1080p, scaled with the picture's height),
// so white letters read over a bright or busy picture. Only for newly made ones (the credits, op title creating one
// with a scroll): an existing title switched to a roll and projects keep what they have
void newScrollLook(TitleStyle& t, const ProjectFormat& f);
// Reading speed of a roll: lines of text (lineSpacing apart) passing per second as it moves - the picture plus the
// block over the clip, held: from below the picture to its stop over the moving part only (as position() moves it)
double linesPerSecond(bool hold, int length, double fps, double extent, double frame, double stopAt, double lineSpacing);
// The clip length (frames) at which it moves `rate` lines per second (held: plus the 2 s it stands)
int lengthFor(bool hold, double fps, double extent, double frame, double stopAt, double lineSpacing, double rate);
// Faster than this is hard to read (credits are usually rolled at about 2-3 lines per second); the Inspector then
// suggests the length for kComfortLinesPerSecond
constexpr double kMaxLinesPerSecond = 3.0;
constexpr double kComfortLinesPerSecond = 2.5;

// The built-in credits ("Abspann" in the Effects Library, Titles): a rolling title with example roles and names in
// two columns, a size for the format; the length it is placed with
void makeCredits(TitleStyle& t, const ProjectFormat& f);
constexpr int kCreditsSeconds = 15;

} // namespace ScrollTitle
