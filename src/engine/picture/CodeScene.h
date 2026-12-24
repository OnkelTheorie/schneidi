// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Code clips (0.30, core TitleKind::Code): a script draws the picture of a moment, `draw(ctx, t, w, h, input)` with
// Canvas-2D commands (CodeCanvas.h), run by Qt's JavaScript engine (Qt6Qml, optional: available()).
// - The picture depends only on the time: the script starts afresh for every picture (nothing kept from the one before),
//   random() and noise() come from the clip's seed, there is no Date. Seeking, playing and exporting give the same.
// - It hears nothing itself: input.words and input.beats are CodeStyle::times, worked out by core/CodeTiming.h.
// - One engine per thread; any number of threads may draw at once.
// - The script reaches no file and no network. A picture taking longer than the time limit is stopped; a script that
//   was stopped kStrikes times is not run again until check() or retry(). An export waits longer (Moment::file). Lists and texts have a size limit, so that no
//   single call blocks; the memory of a script is NOT limited (many texts, many lists): trust is what protects.
// - Never decides about trust itself except in paint() (core/CodeTrust.h): callers of draw()/check() ask first.

#include "core/ProjectFormat.h"
#include "core/Types.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QPoint>
#include <QSize>
#include <QVariant>
#include <QVector>

#include <atomic>
#include <cstdint>

class QPainter;

namespace Picture::CodeScene {

constexpr int kStrikes = 2;
constexpr int kFilePatience = 15; // 30 s for a picture of an export

// False in a build without Qt6Qml; why() says so for people
bool available();
QString why();

// What is drawn: t in seconds, size = the project's pixels (what the script gets as w and h)
struct Moment {
    double t = 0;
    double duration = 0; // seconds at which the clip ends (input.duration)
    double fps = 25;
    QSizeF size;
    int clip = 0; // its id: errors are kept per clip
    // The picture goes into a file: a slow one is waited for (kFilePatience times the limit; workers and the encoder
    // share the processor), and its errors are kept apart from the preview's. cancel (may be null, only looked at for a
    // file): set = the script is stopped soon, without an error to its name
    bool file = false;
    const std::atomic<bool>* cancel = nullptr;
};
struct Outcome {
    bool ok = true;
    bool timeout = false;
    bool canceled = false; // Moment::cancel: not the script's fault
    QString error; // one line, without the line number
    int line = 0;  // 0 = not known
    QString text() const; // "line 12: ReferenceError: …"
};
using Images = QHash<QString, QImage>; // by the names of CodeStyle::images
// The clip's pictures for trying a script (the renderer has its own sources). Regular files only: a pipe would block
// before any time limit. standIn = a missing or unreadable one is a plain area, else only one Qt cannot read
Images readImages(const CodeStyle& code, bool standIn);
// CSS colors: names, #rgb, #rgba, #rrggbb, #rrggbbaa, rgb(), rgba(), hsl(), hsla(), transparent
bool parseColor(const QString& text, QColor* out);

// Draws one moment; `painter` maps project pixels to its device already
Outcome draw(QPainter& painter, const CodeStyle& code, const Moment& at, const Images& images);

// A parameter the script declares: const params = {title: "Hello", count: {type: "number", default: 3, min: 1, max: 9}}
struct Param {
    QString name;
    QString type;  // number, text, color, bool
    QString label; // for people, may be empty
    QVariant value; // the default
    double min = 0, max = 0; // number: max <= min = no limits
};
// The declared parameters (empty when the script fails: outcome says why)
QVector<Param> params(const QString& source, Outcome* outcome = nullptr);

// Tries a script at small pictures over the whole clip
struct Report {
    Outcome outcome;
    double at = 0;                      // seconds of the picture that failed
    QVector<Param> params;
    double msPerFrame = 0;              // at the project's size (a small picture's when the time was up before one)
    double tried = 0;                   // seconds of the clip looked at: less than its length when that took too long
    bool empty = false;                 // no picture has anything on it
    QVector<QPair<double, double>> still; // seconds from/to in which nothing changes for longer than a second
};
// On the app's own thread budgetMs keeps the window from standing still: once it is spent no further picture is begun (one
// that is running has its time limit), Report::tried says how far it came. 0 = the whole clip
constexpr int kAppBudget = 1000;
Report check(const CodeStyle& code, const ProjectFormat& format, double from, double duration, const Images& images, int budgetMs = 0);

// The renderer's way: draws (or the placeholder with the reason) onto rgba (straight alpha, w x h) whose pixel (0, 0)
// is output pixel `origin` of a picture `output` large
void paint(uint8_t* rgba, int w, int h, QPoint origin, QSize output, const CodeStyle& code, const Moment& at,
           const Images& images, double opacity = 1, double scale = 1, double rise = 0);

// The last error paint() met in this run with this clip as it is now (script, values, seed, files; ok = none)
Outcome lastError(int clip, const CodeStyle& code);
void retry(int clip); // forget the error: it runs again
// The same for pictures of a file (Moment::file) alone: whatever the clip looked like; forgotten when an export starts
Outcome lastFileError(int clip);
void forgetFileError(int clip);

// Milliseconds a picture of the preview may take (default 2000). Tests set it lower
void setTimeLimit(int ms);
int timeLimit();

} // namespace Picture::CodeScene
