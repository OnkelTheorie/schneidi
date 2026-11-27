// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Slideshow from photos (0.27, Media Pool "Als Diashow einfügen…", op 'slideshow'): pictures one after another on a
// track, each `each` long, cross dissolves between them, a slow motion on each (zoom in, or zoom and pan alternating:
// the "Ken Burns" look) written as ordinary transform keyframes at the first and last frame the picture is seen,
// dissolves included, so it never stands still (the user edits them in the Inspector), the picture filling the frame or fitted with a blurred copy around it. Editor::addSlideshow
// places them as one undo step; the functions here are the parts without a project (order, capture time, motion).

#include "core/I18n.h"

#include <QDateTime>
#include <QHash>
#include <QSizeF>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

namespace Slideshow {

enum class Motion { None, ZoomIn, KenBurns };
// Auto: fill when the picture's shape is near the frame's (cropping at most a quarter of it), else fitted with a blurred
// background (a portrait photo in a 16:9 timeline keeps its heads and feet)
enum class Fit { Auto, Fill, Blur };
enum class Order { Name, Time, Given };

struct MotionInfo { Motion motion; const char* id; const char* name; };
inline constexpr MotionInfo kMotions[] = {
    {Motion::None, "none", N_("Keine")},
    {Motion::ZoomIn, "zoom", N_("Langsam hineinzoomen")},
    {Motion::KenBurns, "ken_burns", N_("Zoomen und schwenken (Ken Burns)")},
};
struct FitInfo { Fit fit; const char* id; const char* name; };
inline constexpr FitInfo kFits[] = {
    {Fit::Auto, "auto", N_("Automatisch")},
    {Fit::Fill, "fill", N_("Bild füllen")},
    {Fit::Blur, "blur", N_("Einpassen mit unscharfem Hintergrund")},
};
struct OrderInfo { Order order; const char* id; const char* name; };
inline constexpr OrderInfo kOrders[] = {
    {Order::Name, "name", N_("Nach Name")},
    {Order::Time, "time", N_("Nach Aufnahmezeit")},
    {Order::Given, "given", N_("Wie ausgewählt")},
};

struct Options {
    double eachSeconds = 4.0;       // how long each picture stays (the dissolves are centred on the cuts)
    double transitionSeconds = 0.5; // 0 = hard cuts
    Motion motion = Motion::KenBurns;
    Fit fit = Fit::Auto;
    Order order = Order::Name;
};

// The picture files of a folder (not its subfolders), by name; hidden files left out
QStringList imagesIn(const QString& folder);
bool isImageFile(const QString& path);

// When the picture was taken: EXIF DateTimeOriginal (else DateTime) of a JPEG or TIFF, read by hand (no library
// needed: a few hundred bytes of the file's start), else the file's modification time
QDateTime captureTime(const QString& path);
// The files in the asked order (Given: as they are). Name: natural ("img2" before "img10"), any case. Time reads
// every file's capture time here (captureTimes): for many pictures in a program with a window, read them in a worker
// with captureTimes and sort with orderedByTime
QStringList ordered(const QStringList& files, Order order);
// The capture time of each file (captureTime); progress(done, total) after each file, false = stop (nullopt)
std::optional<QHash<QString, QDateTime>> captureTimes(const QStringList& files,
                                                      const std::function<bool(int done, int total)>& progress = {});
// The files by these times (oldest first; equal or unknown ones by name)
QStringList orderedByTime(const QStringList& files, const QHash<QString, QDateTime>& times);

// The transform of one picture at the start and end of its clip (ClipTransform zoom and position in timeline pixels,
// Y up). picture = its size when fitted into the frame (zoom 1, MediaAspect::fit), frame = the timeline size. fill: zoomed to cover the
// frame and never panned past its edge; else (blurred background) a gentle move over the fitted picture. index
// alternates the direction (Ken Burns: zoom in to the right, then zoom out to the left …, up/down for tall pictures)
struct Move {
    double zoom0 = 1, zoom1 = 1;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool moves() const { return zoom0 != zoom1 || x0 != x1 || y0 != y1; }
};
Move moveFor(Motion motion, bool fill, const QSizeF& picture, const QSizeF& frame, int index);

// Zoom that makes a fitted picture cover the frame (>= 1)
double coverZoom(const QSizeF& picture, const QSizeF& frame);
// Fit::Auto decided: fill when covering the frame crops at most a quarter of the picture
bool fills(Fit fit, double aspect, const QSizeF& frame);

} // namespace Slideshow
