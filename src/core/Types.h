// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

// Pure data model of the timeline - without Qt widgets,
// so that engine and UI stay interchangeable independently of it.

#include "core/ColorSpace.h"
#include "core/I18n.h"

#include <QColor>
#include <QHash>
#include <QFileInfo>
#include <QMap>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QVector>

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <memory>
#include <optional>

enum class TrackKind { Video, Audio };
// Which parts of a file a placement takes (Editor::addMediaAt, placeSourceRange): both, the picture or the sound only
enum class PlaceParts { Both, Picture, Sound };

// Effect on a clip (Open FX like DaVinci); each kind at most once per clip, order = render order
struct EffectInstance {
    QString effectId;   // key in the EffectRegistry, e.g. "chromakey"
    QVariantMap params; // parameter values (missing ones = default from the registry)
    bool enabled = true;
    bool operator==(const EffectInstance&) const = default;
};

constexpr double kMinVolumeDb = -60.0; // very bottom = -inf (muted)
constexpr double kMaxVolumeDb = 12.0;
// Ceiling of the master limiter (dBTP): a little under the -1 dBTP that `check` and the platforms ask for, so a
// limited render still passes after the AAC encoder's small overshoot
constexpr double kDefaultLimiterDb = -1.2;

// A level for the UI: "+1,5 dB", "0,0 dB", "−19,1 dB", "−∞ dB" - the UI language's decimal separator and a real
// minus, like the meters' readings (not for machine output: CLI/JSON write plain numbers)
inline QString formatVolumeDb(double db)
{
    if (db <= kMinVolumeDb) return QString(QChar(0x2212)) + QStringLiteral("∞ dB");
    if (std::abs(db) < 0.05) db = 0; // never "-0,0"
    const QString v = QString::number(db, 'f', 1).replace('.', I18n::decimalPoint()).replace('-', QChar(0x2212));
    return QString("%1%2 dB").arg(db > 0.05 ? "+" : "", v);
}

// What fills the frame around the fitted picture (bars of another shape, room left by zoom < 1, moves or rotation):
// nothing (tracks below show through) or a scaled-up, blurred copy of the same picture (a 16:9 clip in a 9:16
// timeline without a second track). Part of the Transform section (its switch turns it off too).
enum class FitFill { None, Blur };
// id = key in the project file and in the CLI (op 'transform' fit)
struct FitFillInfo { FitFill fill; const char* id; const char* name; };
inline constexpr FitFillInfo kFitFills[] = {
    {FitFill::None, "none", N_("Transparent")},
    {FitFill::Blur, "blur", N_("Unscharfes Bild")},
};

// Transform/Crop/Composite of the Inspector; pixel values are pixels of the project format (timeline)
struct ClipTransform {
    double zoomX = 1.0, zoomY = 1.0; // 1 = the picture fitted into the frame, keeping its shape
    double posX = 0, posY = 0;  // pixels, Y positive upward (like DaVinci)
    double rotation = 0;        // degrees, positive = counterclockwise
    // Tilt in depth around the clip's center after position (the point rotation turns around), degrees -89..89:
    // tiltX about the horizontal axis (positive = the top goes away), tiltY about the vertical one (positive = the
    // right side goes away), seen by a camera with vertical field of view fov (degrees, 5..120)
    double tiltX = 0, tiltY = 0;
    double fov = 40;
    // Timeline pixels on the picture as it fits into the frame at zoom 1, cut off its own edges (not the frame's):
    // a 1920x1080 clip in a 1080x1920 timeline is 1080x607.5 there, so 1 = 1920/1080 source pixels. Applied before
    // zoom/position/rotation (a zoomed clip shows its crop zoomed too); the cut area is transparent. Project format 3;
    // older files are converted while loading (ProjectFile convertCrop).
    double cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
    double opacity = 100;       // percent
    // Sections can be switched off individually (red dot in the Inspector); values are kept
    bool transformOn = true, cropOn = true, compositeOn = true;
    // Around the fitted picture (FitFill): blur strength 0..100 like the blur effect (100 = 1/20 of the frame height)
    // and how much darker than the clip the background is (percent). Opacity and fades apply to the whole result.
    // 70: at 40 edges and bright spots of the picture still showed (the blur effect at 40 on a copy zoomed to fill the
    // frame, the usual two-track build, is about three times as soft)
    FitFill fill = FitFill::None;
    double fillBlur = 70;
    double fillDim = 20;

    bool hasBlurFill() const { return transformOn && fill == FitFill::Blur; }
    bool hasTilt() const { return transformOn && (tiltX != 0 || tiltY != 0); }
    bool hasTransform() const
    {
        return transformOn && (zoomX != 1.0 || zoomY != 1.0 || posX != 0 || posY != 0 || rotation != 0 || hasTilt()
                               || hasBlurFill());
    }
    bool hasCrop() const
    {
        return cropOn && (cropLeft != 0 || cropRight != 0 || cropTop != 0 || cropBottom != 0);
    }
    bool hasOpacity() const { return compositeOn && opacity != 100; }
    bool isIdentity() const { return !hasTransform() && !hasCrop() && !hasOpacity(); }
    bool operator==(const ClipTransform&) const = default;
};

// Speed curve of a motion over its length (transitions, counters): Linear = constant, In = starts slowly,
// Out = arrives slowly, InOut = both (core/Generators.h ease())
enum class MotionEase { Linear, In, Out, InOut };
struct MotionEaseInfo { MotionEase ease; const char* id; const char* name; };
inline constexpr MotionEaseInfo kMotionEases[] = {
    {MotionEase::Linear, "linear", N_("Linear")},
    {MotionEase::In, "in", N_("Ease In")},
    {MotionEase::Out, "out", N_("Ease Out")},
    {MotionEase::InOut, "in_out", N_("Ease In and Out")},
};
inline const MotionEaseInfo& motionEaseInfo(MotionEase e)
{
    for (const auto& i : kMotionEases)
        if (i.ease == e) return i;
    return kMotionEases[0];
}

// What a title clip draws: its text, a number counting from one value to another over the clip (animated counter,
// "0 -> 1000 kills"), a progress bar along an edge of the picture (how much of the video is left, typical for shorts)
// a shape (0.22: circle, rectangle, arrow, star … with fill, stroke and shadow; core/Shapes.h) or a drawing (0.22:
// strokes painted in the viewer; core/Drawing.h)
enum class TitleKind { Text, Counter, Progress, Shape, Drawing, Code };
struct TitleKindInfo { TitleKind kind; const char* id; const char* name; };
inline constexpr TitleKindInfo kTitleKinds[] = {
    {TitleKind::Text, "text", N_("Text")},
    {TitleKind::Counter, "counter", N_("Zähler")},
    {TitleKind::Progress, "progress", N_("Fortschrittsbalken")},
    {TitleKind::Shape, "shape", N_("Form")},
    {TitleKind::Drawing, "drawing", N_("Zeichnung")},
    {TitleKind::Code, "code", N_("Code-Clip")},
};
// The outline a shape title draws (core/Shapes.h makes the points): ellipse in its box (a circle when square),
// rectangle with rounded corners, triangle pointing up, arrow pointing right (shaft and head), line (stroked only),
// star with `points` tips, regular polygon with `points` corners
enum class ShapeKind { Ellipse, Rect, Triangle, Arrow, Line, Star, Polygon };
struct ShapeKindInfo { ShapeKind kind; const char* id; const char* name; };
inline constexpr ShapeKindInfo kShapeKinds[] = {
    {ShapeKind::Ellipse, "ellipse", N_("Ellipse")},   {ShapeKind::Rect, "rect", N_("Rechteck")},
    {ShapeKind::Triangle, "triangle", N_("Dreieck")}, {ShapeKind::Arrow, "arrow", N_("Pfeil")},
    {ShapeKind::Line, "line", N_("Linie")},           {ShapeKind::Star, "star", N_("Stern")},
    {ShapeKind::Polygon, "polygon", N_("Vieleck")},
};
// What fills a shape: its colour, nothing (stroke only), or the picture below it blurred / as a mosaic (it hides a
// face, a number plate, a name - like an adjustment clip limited to the shape)
enum class ShapeFill { Color, None, Blur, Pixelate };
struct ShapeFillInfo { ShapeFill fill; const char* id; const char* name; };
inline constexpr ShapeFillInfo kShapeFills[] = {
    {ShapeFill::Color, "color", N_("Farbe")},
    {ShapeFill::None, "none", N_("Keine")},
    {ShapeFill::Blur, "blur", N_("Unschärfe")},
    {ShapeFill::Pixelate, "pixelate", N_("Verpixeln")},
};
// A shape title's own values (TitleStyle::kind == Shape). The rest comes from the title: fill colour = `color`, stroke
// = outline (on, colour, width; drawn on the outline, half inside), shadow = look.shadow*, centre = posX/posY, opacity =
// the clip's. Lengths in pixels of the project format. Keyframes: AnimParam::ShapeWidth/Height/Rotation/Reveal.
struct ShapeStyle {
    ShapeKind kind = ShapeKind::Ellipse;
    double width = 300, height = 300; // the box; a line: length x thickness; an arrow: length x head width
    double rotation = 0;   // degrees clockwise
    double corner = 0;     // rectangle: corner radius (pixels)
    int points = 5;        // star tips / polygon corners (3..32)
    double inner = 0.45;   // star: inner radius / outer radius
    ShapeFill fill = ShapeFill::Color;
    double amount = 50;    // blur: strength 0..100 like the blur effect (100 = 1/20 of the frame height);
                           // pixelate: block size 0..100 (100 = 1/10 of the frame height)
    double feather = 0;    // soft edge of the fill (pixels)
    double spotlight = 0;  // 0..100: the picture outside the shape is darkened by so much percent
    double reveal = 100;   // stroke drawn from its start up to this percent of its length (the stroke draws itself)
    // Follows a tracker node of another clip's compositing graph (core/CompTrack.h follow rule; 0 = none): the shape
    // moves with it from where it was drawn at the analysis' start
    int followClip = 0, followNode = 0;
    bool readsBelow() const { return fill == ShapeFill::Blur || fill == ShapeFill::Pixelate || spotlight > 0; }
    bool operator==(const ShapeStyle&) const = default;
};
// One stroke of a drawing title (0.22, TitleKind::Drawing; core/Drawing.h): a polyline in 0..1 of the project frame
// (x of its width, y of its height, y down: sharp in any resolution, small in the file), drawn with round ends.
// pressure: per point 0..1 (a pen; empty = all 1), the width there is width * pressure. width: fraction of the frame
// height (0.01 = 10.8 px at 1080). A single point is a dot.
struct DrawStroke {
    QVector<QPointF> points;
    QVector<float> pressure;
    QColor color = Qt::white;
    double width = 0.008;
    double opacity = 1; // 0..1
    bool operator==(const DrawStroke&) const = default;
};
// A drawing title's own values (TitleStyle::kind == Drawing): its strokes in drawing order. Moved by the title position
// (posX/posY, pixels, y up like a title), scaled/turned by the clip's transform like any title; follows a tracker with
// the shape's follow fields (shape.followClip/followNode). reveal > 0: the strokes draw themselves one after another
// from the clip's start over that many seconds (each takes the share of the time its length has).
struct DrawingStyle {
    QVector<DrawStroke> strokes;
    double reveal = 0; // seconds; 0 = all drawn at once
    bool operator==(const DrawingStyle&) const = default;
};

// A code clip (0.30, TitleKind::Code; engine/picture/CodeScene.h): a small script draws the picture of every moment,
// `draw(ctx, t, w, h, input)` with Canvas-2D commands. Runs only when trusted (core/CodeTrust.h).
// What is heard under a code clip, for its script (input.words, input.beats): frames of the script's own time, 0 = its
// t 0. Never saved: worked out from the timeline as it is (core/CodeTiming.h)
struct CodeTimes {
    struct Word {
        int from = 0, to = 0; // spoken [from, to)
        QString text;
    };
    struct Beat {
        int at = 0;
        bool strong = false; // the first beat of a bar
    };
    QVector<Word> words;
    QVector<Beat> beats;
    QByteArray key; // over both: the same times have the same
};
// Two are the same when the times are, not the object
struct CodeTimesRef {
    std::shared_ptr<const CodeTimes> data;
    QByteArray key() const { return data ? data->key : QByteArray(); }
    bool operator==(const CodeTimesRef& o) const { return data == o.data || key() == o.key(); }
};
struct CodeStyle {
    QString source;                 // JavaScript
    QMap<QString, QVariant> values; // of the parameters the script declares (missing = its default)
    QMap<QString, QString> images;  // name in the script (drawImage) -> picture file of the project
    int seed = 1;                   // of random() and noise()
    CodeTimesRef times;             // for rendering only (Project::renderTimeline): never saved, empty in the project
    bool operator==(const CodeStyle&) const = default;
};
// How a counter writes its number: thousands separator and decimal point. Stored with the title (default: the UI
// language's way when it is made), so a project renders the same on every machine whatever its language.
enum class NumberStyle { CommaPoint, PointComma, SpaceComma }; // 1,234.5 | 1.234,5 | 1 234,5 (no-break space)
struct NumberStyleInfo { NumberStyle style; const char* id; char16_t group, point; };
inline constexpr NumberStyleInfo kNumberStyles[] = {
    {NumberStyle::CommaPoint, "comma_point", u',', u'.'},
    {NumberStyle::PointComma, "point_comma", u'.', u','},
    {NumberStyle::SpaceComma, "space_comma", u'\u00a0', u','},
};
inline const NumberStyleInfo& numberStyleInfo(NumberStyle n)
{
    for (const auto& i : kNumberStyles)
        if (i.style == n) return i;
    return kNumberStyles[0];
}
// Progress bar: filled from the timeline's start to its end wherever the clip sits, or over the clip's own length
enum class ProgressSpan { Timeline, Clip };

// How a title's letters are filled (0.19): one colour, a linear gradient or a picture from the media pool
enum class TitleFill { Solid, Gradient, Texture };
struct TitleFillInfo { TitleFill fill; const char* id; const char* name; };
inline constexpr TitleFillInfo kTitleFills[] = {
    {TitleFill::Solid, "solid", N_("Einfarbig")},
    {TitleFill::Gradient, "gradient", N_("Verlauf")},
    {TitleFill::Texture, "texture", N_("Textur")},
};
// How a title comes in and goes out (0.19): over its first / last `enterLen` / `exitLen` seconds. Pop = a short
// scale-up past the size and back (60 % -> 108 % -> 100 %), SlideUp = rising into place while fading in (leaving:
// rising on while fading out); the exit is the entry backwards. Project files hold it only when set (older versions
// show the title still). Type (typewriter): the characters appear one by one (whole graphemes, the layout stays that
// of the full text), optionally with a blinking cursor after the last one; leaving: deleted backwards. Over the
// animation's length, or at typeSpeed characters per second when set. Only plain and 3D text types; a counter, a
// scrolling text, a shape, a drawing or a progress bar fades instead.
enum class TitleAnim { None, Fade, Pop, SlideUp, Type };
struct TitleAnimInfo { TitleAnim anim; const char* id; const char* name; };
inline constexpr TitleAnimInfo kTitleAnims[] = {
    {TitleAnim::None, "none", N_("Keine")},
    {TitleAnim::Fade, "fade", N_("Weich blenden")},
    {TitleAnim::Pop, "pop", N_("Aufploppen")},
    {TitleAnim::SlideUp, "slide_up", N_("Hochgleiten")},
    {TitleAnim::Type, "type", N_("Schreibmaschine")},
};
// A text title that moves through the picture over its whole clip (0.27, core/ScrollTitle.h): Roll = credits rising
// from below the frame up and out (a line with a tab or " - " becomes two columns: role right-aligned, name
// left-aligned), Crawl = one line running right to left along the bottom. The clip's length sets the speed: the text
// passes exactly once. Project files hold it only when set (older versions show the text still).
enum class TitleScroll { None, Roll, Crawl };
struct TitleScrollInfo { TitleScroll scroll; const char* id; const char* name; };
inline constexpr TitleScrollInfo kTitleScrolls[] = {
    {TitleScroll::None, "none", N_("Keine")},
    {TitleScroll::Roll, "roll", N_("Rolltitel")},
    {TitleScroll::Crawl, "crawl", N_("Laufschrift")},
};
// One colour of a gradient at its place along it (0..1)
struct ColorStop {
    double at = 0;
    QColor color;
    bool operator==(const ColorStop&) const = default;
};

// Look of a title beyond colour/outline/box (0.19): fill, 2.5D edge, drop shadow, glow. All off by default; a project
// file holds a group only when it differs from the default, so older versions open the title as before (plain fill).
// Lengths in pixels of the project format, angles in degrees clockwise (0 = right, 90 = down).
struct TitleLook {
    TitleFill fill = TitleFill::Solid;
    QVector<ColorStop> stops;  // gradient: 2..4 stops (fewer: from the title colour to a darker one)
    double gradAngle = 90;     // direction the gradient runs (90 = top to bottom)
    QString texture;           // picture file (media pool) the letters show
    double texScale = 1;       // 1 = the picture as wide as the text block
    double texX = 0, texY = 0; // offset of the picture (pixels)
    bool edgeOn = false;       // extrusion: stacked darker copies of the letters
    double edgeDepth = 12;
    double edgeAngle = 45;     // direction the edge goes from the letters (45 = down right)
    QColor edgeColor{60, 60, 60};
    bool edgeLight = true;     // light from the top: the edge brighter at the top, darker at the bottom
    bool shadowOn = false;
    double shadowX = 6, shadowY = 6; // offset (y down)
    double shadowSoft = 6;     // blur radius
    QColor shadowColor = Qt::black;
    double shadowOpacity = 0.6;
    bool glowOn = false;
    double glowRadius = 16;
    QColor glowColor = Qt::white;
    double glowStrength = 0.5; // 0..1 (mild by default)
    // Real 3D letters (engine/text3d): the outlines extruded with a bevel, turned in space, lit by one light. They
    // replace the flat letters (outline, fill, edge, shadow and glow are not drawn; the box stays). Older versions
    // draw the title flat. Rotations in degrees (x: top away, y: right side away, z: clockwise)
    bool solidOn = false;
    double solidDepth = 30, solidBevel = 2; // pixels
    double solidRotX = 15, solidRotY = -25, solidRotZ = 0;
    double solidFov = 35, solidDistance = 1; // camera: field of view (degrees), distance (1 = the 2D size)
    double solidLightAngle = -90, solidLightHeight = 45; // light from (-90 = the top), its height (degrees)
    QColor solidSide{140, 140, 140}; // walls and bevel
    double solidShine = 0.3, solidMetal = 0;

    bool styledFill() const { return fill == TitleFill::Gradient || (fill == TitleFill::Texture && !texture.isEmpty()); }
    bool behind() const { return (edgeOn && edgeDepth > 0) || shadowOn || (glowOn && glowStrength > 0); }
    bool active() const { return styledFill() || behind(); }
    // The gradient's stops as drawn: sorted, 2..4, from the title colour when fewer are set
    QVector<ColorStop> gradientStops(const QColor& base) const
    {
        QVector<ColorStop> s = stops.mid(0, 4);
        if (s.size() < 2) {
            const QColor from = s.isEmpty() ? base : s[0].color;
            s = {{0, from}, {1, from.darker(170)}};
        }
        std::stable_sort(s.begin(), s.end(), [](const ColorStop& a, const ColorStop& b) { return a.at < b.at; });
        return s;
    }
    bool operator==(const TitleLook&) const = default;
};

// Title (text generator as in DaVinci): values in pixels of the project format
struct TitleStyle {
    QString text = QStringLiteral("Titel");
    QString font = QStringLiteral("Sans");
    double size = 80;          // font size (pixels)
    QColor color = Qt::white;
    bool bold = false, italic = false;
    int align = 1;             // 0 = left, 1 = center, 2 = right (lines within the text block)
    double posX = 0, posY = 0; // center of the text block from picture center, Y positive upward (like Transform)
    bool outlineOn = false;    // outline
    QColor outlineColor = Qt::black;
    double outlineWidth = 4;
    bool boxOn = false;        // background box behind the text
    QColor boxColor{0, 0, 0, 160};
    double boxPad = 20;
    // What the clip draws (Text: the fields above). Counter: the number in the text's font/colour/outline/box, from
    // countFrom to countTo over the clip with `decimals` places, separators as `numbers` says.
    // Progress: a bar `barThickness` high at the top or bottom edge (barMargin from it), filled in `color`; the box
    // switch/colour is the track behind it.
    TitleKind kind = TitleKind::Text;
    double countFrom = 0, countTo = 100;
    int decimals = 0;               // 0..6
    QString prefix, suffix;         // around the number ("$", " kills", "%")
    bool grouping = true;           // thousands separator
    NumberStyle numbers = NumberStyle::CommaPoint; // separators (Editor::addTitle: the UI language's)
    MotionEase countEase = MotionEase::Out;
    ProgressSpan span = ProgressSpan::Timeline;
    bool barTop = true;             // top edge (phone apps cover the bottom of a vertical video)
    double barThickness = 12;       // pixels
    double barMargin = 0;           // distance from the edge (pixels)
    bool barRound = true;           // rounded ends
    // Brand kit references (core/BrandKit.h, 0.18): 0 = the fixed value above, n = brand colour / font n. The value
    // stays stored next to the reference (rendering never reads the kit); Editor::applyBrand copies the kit's in.
    int colorRef = 0, outlineRef = 0, boxRef = 0, fontRef = 0;
    TitleLook look; // fill, edge, shadow, glow (0.19; text and counter titles)
    TitleAnim enter = TitleAnim::None, exit = TitleAnim::None; // entry / exit animation (seconds below)
    double enterLen = 0.2, exitLen = 0.2;
    // Typewriter (TitleAnim::Type): characters per second (0 = spread over enterLen / exitLen) and the blinking cursor
    double typeSpeed = 0;
    bool typeCursor = true;
    // Scrolling text (0.27, kind Text only; not with 3D letters): roll or crawl over the clip; scrollHold = a roll's
    // last block (the lines after the last empty one) stops in the middle and stays for the clip's last frames
    TitleScroll scroll = TitleScroll::None;
    bool scrollHold = false;
    ShapeStyle shape; // kind Shape only (0.22); a drawing uses its followClip/followNode
    DrawingStyle drawing; // kind Drawing only (0.22)
    CodeStyle code;       // kind Code only (0.30)
    bool hasBrandRef() const { return colorRef || outlineRef || boxRef || fontRef; }

    bool isCounter() const { return kind == TitleKind::Counter; }
    bool isProgress() const { return kind == TitleKind::Progress; }
    bool isShape() const { return kind == TitleKind::Shape; }
    bool isDrawing() const { return kind == TitleKind::Drawing; }
    bool isCode() const { return kind == TitleKind::Code; }
    // The text scrolls (a set scroll on a counter, a progress bar, a shape or 3D letters does nothing)
    bool scrolls() const { return scroll != TitleScroll::None && kind == TitleKind::Text && !look.solidOn; }
    bool operator==(const TitleStyle&) const = default;

    // Font for drawing: "Sans" (default, also stored that way in projects) does not exist on Windows
    QString fontFamily() const
    {
#ifdef Q_OS_WIN
        if (font.isEmpty() || font == QLatin1String("Sans")) return QStringLiteral("Segoe UI");
#endif
        return font;
    }

    QString firstLine() const
    {
        if (isProgress()) return T("Fortschrittsbalken");
        if (isDrawing()) return T("Zeichnung");
        if (isCode()) { // named by a comment in the script's first line
            const QString first = code.source.section('\n', 0, 0).trimmed();
            const QString name = first.startsWith(QLatin1String("//")) ? first.mid(2).trimmed().left(60) : QString();
            return name.isEmpty() ? T("Code-Clip") : name;
        }
        if (isShape())
            for (const auto& k : kShapeKinds)
                if (k.kind == shape.kind) return T(k.name);
        if (isCounter()) {
            const auto num = [](double v) { return QString::number(v, 'g', 12).replace('.', I18n::decimalPoint()); };
            return QString("%1%2 → %3%4").arg(prefix, num(countFrom), num(countTo), suffix).trimmed();
        }
        const QString line = text.section('\n', 0, 0).trimmed();
        return line.isEmpty() ? QStringLiteral("Text") : line;
    }
};

// Transition style (video only; audio is always a crossfade) and position relative to the cut as in the DaVinci Inspector
// Luma = gradient wipe with grayscale image (bundled or from the effects folder, TransitionStyle::luma)
// Push = the new shot pushes the old one out in the direction (both move); Whip = a fast push with motion blur along
// the direction (whip pan)
// Impact, zoom, spin, glitch = hits for cuts on a beat (isHit): the picture changes exactly on the cut, the old shot is
// seen before it and the new one after it, so neither needs material beyond the cut. The alignment says how much of
// the movement lies before and after the cut.
enum class TransitionType {
    CrossDissolve, DipToColor, WipeRight, WipeLeft, WipeDown, WipeUp, Luma,
    PushRight, PushLeft, PushDown, PushUp, WhipRight, WhipLeft, WhipDown, WhipUp,
    Impact, ZoomIn, ZoomOut, SpinRight, SpinLeft, Glitch
};
enum class TransitionAlign { Center, Start, End }; // Center on Edit / Start on Edit / End on Edit
// Audio transition like DaVinci: level curve of both sides (in the middle -3 / -6 / -9 dB per side)
enum class AudioCurve { Plus3dB, Zero, Minus3dB };
struct TransitionStyle {
    TransitionType type = TransitionType::CrossDissolve;
    TransitionAlign align = TransitionAlign::Center;
    QColor color = Qt::black;       // Dip to color: color in between ("Dip to Color Dissolve")
    double softness = 0;            // wipe/gradient wipe: softness of the edge (0..100 %)
    double border = 0;              // wipe: border width (pixels in the project format, 0 = no border)
    QColor borderColor = Qt::white; // wipe: border color
    AudioCurve audio = AudioCurve::Plus3dB; // audio tracks only
    QString luma;                   // gradient wipe: image (file or bundled ":/lumas/<id>")
    bool invert = false;            // gradient wipe: bright areas first
    MotionEase ease = MotionEase::Linear; // wipe/push/whip/zoom/spin: speed over the transition
    double blur = 50;               // whip/zoom/spin: motion blur strength (0..100)

    bool isWipe() const { return type >= TransitionType::WipeRight && type <= TransitionType::WipeUp; }
    bool isPush() const { return type >= TransitionType::PushRight && type <= TransitionType::PushUp; }
    bool isWhip() const { return type >= TransitionType::WhipRight && type <= TransitionType::WhipUp; }
    bool isSlide() const { return isPush() || isWhip(); } // both pictures move
    // Direction of a wipe/push/whip: 0 right, 1 left, 2 down, 3 up (-1 = none)
    int direction() const
    {
        if (isWipe()) return int(type) - int(TransitionType::WipeRight);
        if (isPush()) return int(type) - int(TransitionType::PushRight);
        if (isWhip()) return int(type) - int(TransitionType::WhipRight);
        return -1;
    }
    bool isLuma() const { return type == TransitionType::Luma; }
    bool isZoom() const { return type == TransitionType::ZoomIn || type == TransitionType::ZoomOut; }
    bool isSpin() const { return type == TransitionType::SpinRight || type == TransitionType::SpinLeft; }
    bool isHit() const { return type >= TransitionType::Impact && type <= TransitionType::Glitch; }
    bool hasEase() const { return isWipe() || isLuma() || isSlide() || isZoom() || isSpin(); }
    bool hasBlur() const { return isWhip() || isZoom() || isSpin(); }
    // Picks a type: a fast move (whip, zoom, spin) is eased in and out unless an ease was set
    void choose(TransitionType t)
    {
        const bool changed = t != type;
        type = t;
        if (changed && hasBlur() && ease == MotionEase::Linear) ease = MotionEase::InOut;
    }
    bool operator==(const TransitionStyle&) const = default;
};
// Order = display in menus/Inspector; id = key in the project file
struct TransitionTypeInfo { TransitionType type; const char* id; const char* name; };
inline constexpr TransitionTypeInfo kTransitionTypes[] = {
    {TransitionType::CrossDissolve, "cross_dissolve", N_("Überblendung")},
    {TransitionType::DipToColor, "dip_color", N_("Abblende über Farbe")},
    {TransitionType::WipeRight, "wipe_right", N_("Wischblende nach rechts")},
    {TransitionType::WipeLeft, "wipe_left", N_("Wischblende nach links")},
    {TransitionType::WipeDown, "wipe_down", N_("Wischblende nach unten")},
    {TransitionType::WipeUp, "wipe_up", N_("Wischblende nach oben")},
    {TransitionType::Luma, "luma", N_("Verlaufsblende")},
    {TransitionType::PushRight, "push_right", N_("Schieben nach rechts")},
    {TransitionType::PushLeft, "push_left", N_("Schieben nach links")},
    {TransitionType::PushDown, "push_down", N_("Schieben nach unten")},
    {TransitionType::PushUp, "push_up", N_("Schieben nach oben")},
    {TransitionType::WhipRight, "whip_right", N_("Reißschwenk nach rechts")},
    {TransitionType::WhipLeft, "whip_left", N_("Reißschwenk nach links")},
    {TransitionType::WhipDown, "whip_down", N_("Reißschwenk nach unten")},
    {TransitionType::WhipUp, "whip_up", N_("Reißschwenk nach oben")},
    {TransitionType::Impact, "impact", N_("Negativ-Einschlag")},
    {TransitionType::ZoomIn, "zoom_in", N_("Zoom hinein")},
    {TransitionType::ZoomOut, "zoom_out", N_("Zoom heraus")},
    {TransitionType::SpinRight, "spin_right", N_("Wirbel nach rechts")},
    {TransitionType::SpinLeft, "spin_left", N_("Wirbel nach links")},
    {TransitionType::Glitch, "glitch", N_("Glitch")},
};
// Audio transition styles (names as in the DaVinci Inspector, English in the German DaVinci too)
struct AudioCurveInfo { AudioCurve curve; const char* id; const char* name; };
inline constexpr AudioCurveInfo kAudioCurves[] = {
    {AudioCurve::Plus3dB, "plus3", N_("Überblendung +3 dB")},
    {AudioCurve::Zero, "zero", N_("Überblendung 0 dB")},
    {AudioCurve::Minus3dB, "minus3", N_("Überblendung -3 dB")},
};
inline const AudioCurveInfo& audioCurveInfo(AudioCurve c)
{
    for (const auto& i : kAudioCurves)
        if (i.curve == c) return i;
    return kAudioCurves[0];
}

inline const TransitionTypeInfo& transitionTypeInfo(TransitionType t)
{
    for (const auto& i : kTransitionTypes)
        if (i.type == t) return i;
    return kTransitionTypes[0];
}

// Compound: clip whose content is its own timeline (sequence) - compound clip or nested timeline
// as in DaVinci; in/out count in frames of that timeline.
// Multicam: segment of a multicam clip (sequence with Sequence::multicam), shows the angle Clip::angle of it;
// in/out count in frames of the multicam sequence (core/Multicam.h)
// Adjustment ("Einstellungsebene"): a clip on a video track without a picture of its own; its effects, transform,
// opacity and fades work on the picture of every video track below it during its range (adjustment layer)
enum class ClipKind { Media, Title, Compound, Multicam, Adjustment };

// Keyframes as in DaVinci: one list per clip and animatable parameter. Without keyframes the static value applies
// (Clip::transform, Clip::title, Clip::volumeDb ...). Functions for it in core/Keyframes.h.
enum class AnimParam {
    ZoomX, ZoomY, PosX, PosY, Rotation,               // Transform
    TiltX, TiltY, Fov,                                // Transform: tilt in depth (values are saved by name, not number)
    CropLeft, CropRight, CropTop, CropBottom,         // Crop
    Opacity,                                          // Composite
    TitleSize, TitlePosX, TitlePosY, TitleColor,      // title (color as ARGB number)
    Volume, Pan,                                      // Audio
    FxBrightness, FxContrast, FxSaturation, FxTemp, FxTint, // Effect color correction (values in EffectInstance::params)
    FxBlur,                                           // effect Gaussian blur
    // Color page (effect "grade", DaVinci Primaries): wheels Lift/Gamma/Gain/Offset each Master (Y) + R/G/B,
    // plus contrast, pivot, saturation, temperature, tint, exposure
    GradeLiftY, GradeLiftR, GradeLiftG, GradeLiftB,
    GradeGammaY, GradeGammaR, GradeGammaG, GradeGammaB,
    GradeGainY, GradeGainR, GradeGainG, GradeGainB,
    GradeOffsetY, GradeOffsetR, GradeOffsetG, GradeOffsetB,
    GradeContrast, GradePivot, GradeSaturation, GradeTemp, GradeTint, GradeExposure,
    ShapeWidth, ShapeHeight, ShapeRotation, ShapeReveal, // shape title (0.22, TitleStyle::shape)
    TitleOutlineWidth, TitleOutlineColor,                // title/shape outline (color as ARGB number)
    TitleBoxPad, TitleBoxColor,                          // title background box (color as ARGB number)
    FillBlur, FillDim,                                   // Transform: blurred background fill (FitFill::Blur)
    Count
};
// Interpolation at a keyframe (right-click on the diamond as in DaVinci):
// Ease In = arrive slowly, Ease Out = start slowly, Bezier = free with handles (curve editor)
enum class KeyEase { Linear, EaseIn, EaseOut, EaseInOut, Bezier };
// Names in the ease menus (Inspector diamond, timeline keyframes, curve editor)
struct KeyEaseInfo { KeyEase ease; const char* name; };
inline constexpr KeyEaseInfo kKeyEases[] = {
    {KeyEase::Linear, N_("Linear")}, {KeyEase::EaseIn, N_("Ease In")}, {KeyEase::EaseOut, N_("Ease Out")},
    {KeyEase::EaseInOut, N_("Ease In and Out")}, {KeyEase::Bezier, N_("Bézier")}};
struct Keyframe {
    int frame = 0;      // source frame (like Clip::in) -> trimming at the start leaves the keyframes at the source
    double value = 0;
    KeyEase ease = KeyEase::Linear;
    // Bezier only: handles relative to the keyframe (frames, value); in: dt <= 0, out: dt >= 0.
    // Shortened to the neighboring section when computing (slope stays), see core/Keyframes.cpp.
    double inDt = 0, inDv = 0, outDt = 0, outDv = 0;
    // Written by an accent (core/Accents) and not changed by hand since: Keys::setKey, setEase, move and the curve editor
    // clear it, everything that carries the keyframe along (copy, split, trim, speed) keeps it. Also on the user's own
    // keyframe under a hit, whose value the accent raised. base = the value without the accent (converted along with
    // `value`); unset = not known. For Keys::baseValue.
    bool accent = false;
    std::optional<double> base;
    void setByHand() { accent = false; base.reset(); }
    bool operator==(const Keyframe&) const = default;
};
using KeyTrack = QVector<Keyframe>; // sorted by frame, each frame at most once

// Curve keyframe of the Color page (core/GradeCurves): stores the whole curve (formatted x,y points) at a source frame.
// Between keyframes the curve outputs are blended with the same easing as numeric keyframes (Bezier treated as linear).
struct CurveKeyframe {
    int frame = 0; // source frame (like Clip::in)
    QString value; // formatted points (GradeCurves::format), empty = neutral/straight
    KeyEase ease = KeyEase::Linear;
    bool operator==(const CurveKeyframe&) const = default;
};
using CurveKeyTrack = QVector<CurveKeyframe>; // sorted by frame, each frame at most once

// Speed ramp like DaVinci "Retime Controls": a speed point splits the clip, from it on its own speed applies.
// The position counts in file frames of the source in playback direction (reversed: 0 = file end) -> trimming/splitting
// leaves the points at their source position. Conversion material <-> source: RetimeMap (core/Retime.h).
struct SpeedPoint {
    double source = 0;  // source position (> 0)
    double speed = 1.0; // speed from here to the next point (> 0)
    int smooth = 0;     // soft transition: length in frames, centered around the point (0 = hard change)
    bool operator==(const SpeedPoint&) const = default;
};

// In-between pictures where a clip plays slower than its source (engine/picture/Interpolate.h): repeat the source
// frame, blend the two neighbouring frames, or compute the motion between them (optical flow)
enum class FrameInterp { Repeat, Blend, Flow };
struct FrameInterpInfo { FrameInterp mode; const char* id; const char* name; };
inline constexpr FrameInterpInfo kFrameInterps[] = {{FrameInterp::Repeat, "repeat", N_("Bildwiederholung")},
                                                    {FrameInterp::Blend, "blend", N_("Bilder überblenden")},
                                                    {FrameInterp::Flow, "flow", N_("Bewegung berechnen")}};
inline const char* frameInterpId(FrameInterp m)
{
    for (const auto& i : kFrameInterps)
        if (i.mode == m) return i.id;
    return "repeat";
}
// false: unknown id (mode unchanged)
inline bool frameInterpFromId(const QString& id, FrameInterp* m)
{
    for (const auto& i : kFrameInterps)
        if (id == QLatin1String(i.id)) {
            *m = i.mode;
            return true;
        }
    return false;
}

// Placeholder of a template (0.18, core/TemplateFill.h): a clip, title text, song or logo of a template that
// `template fill` (or a drag from the Media Pool) replaces. Times in frames of the project frame rate.
enum class SlotKind { Clip, Text, Music, Logo };
enum class SlotFit { Trim, Speed, Freeze, Loop };   // how a too short clip fills the slot (too long = trimmed)
enum class SlotLength { Fixed, Flexible };         // Flexible: the slot takes the value's length within [minLen,maxLen], later clips ripple
struct ClipSlot {
    QString id;          // stable key used by `template fill` values ("hook_text", "clip1"); empty = no placeholder
    QString label;       // shown name (user text, not translated)
    SlotKind kind = SlotKind::Clip;
    SlotLength length = SlotLength::Fixed; int minLen = 0, maxLen = 0;   // frames, 0 = no limit
    SlotFit fit = SlotFit::Trim; bool reframe = true;                   // Clip
    int maxChars = 0; bool shrink = true;                               // Text (title clip: its text)
    bool fitMusic = true; bool snapCuts = false;                        // Music
    QString hint;        // free text for humans/AI: "best kill", "product front view"
    int nominalLen = 0;  // frames, set by the fill (not by the user): a Fixed slot's own length while a shorter value
                         // leaves its clips shorter (a gap after them); 0 = the length of its clips
    double ownSpeed = 0; // set by the fill (not by the user): the slot's own constant speed while a SlotFit::Speed fill
                         // left its clips slowed down (the next value starts from it); 0 = the speed of its clips
    bool isSet() const { return !id.isEmpty(); }
    bool operator==(const ClipSlot&) const = default;
};
// ids = keys in the project file and the CLI
inline constexpr const char* kSlotKindIds[] = {"clip", "text", "music", "logo"};
inline constexpr const char* kSlotFitIds[] = {"trim", "speed", "freeze", "loop"};
inline constexpr const char* kSlotLengthIds[] = {"fixed", "flexible"};
// false: unknown id (value unchanged)
template <typename E, size_t N>
bool slotEnumFromId(const char* const (&ids)[N], const QString& id, E* value)
{
    for (size_t i = 0; i < N; ++i)
        if (id == QLatin1String(ids[i])) {
            *value = E(i);
            return true;
        }
    return false;
}

// Project::edit detects edits without change via operator== (snapshot comparison). The comparisons are
// `= default` and capture new fields automatically; only Timeline compares by hand (without `nested`).
struct Clip {
    int id = 0;
    ClipKind kind = ClipKind::Media;
    QString mediaPath; // empty for titles and adjustment clips (no media reference)
    TitleStyle title;  // only for kind == Title
    int sequenceId = 0; // only for kind == Compound/Multicam: sequence (Project::sequence) whose content the clip shows
    int angle = 0;      // only for kind == Multicam: index in Sequence::angles (video part: picture, audio part: sound)
    int start = 0;  // position in the timeline (frames)
    int in = 0;     // first frame in the source material
    int out = 0;    // last frame in the source material (inclusive)
    int linkId = 0; // 0 = free; same linkId = linked video+audio
    // 0 = in no group; same groupId = one group of clips (any tracks, Ctrl+G): a click selects them all, they move,
    // delete, copy and switch on/off together; a trim stays on the clip dragged (TimelineOps::groupOf)
    int groupId = 0;
    // Audio only: fine position after `start` in 1/100 frame (0..99, like sub-frame in DaVinci Fairlight). Cuts and
    // edges stay on whole frames, only the audio (and its display) shifts right by the fraction.
    int subframe = 0;
    double volumeDb = 0.0; // clip volume (audio only); <= kMinVolumeDb = muted
    double pan = 0.0;      // audio only: -100 = left, 0 = center, +100 = right
    int audioStream = 0;   // audio only: which audio stream of the file (0 = first, see MediaInfo::audioStreams)
    bool enabled = true;   // disabled (key D) = invisible/muted, but stays in place
    ClipTransform transform; // video only
    QVector<EffectInstance> effects;
    // Transition at start/end (frames, 0 = none). If the neighbor is directly adjacent and has one at the
    // opposite edge too: Cross Dissolve centered on the cut (needs handles),
    // otherwise fade in/out from black or silence. Effective length: TimelineOps::transitions().
    int transIn = 0, transOut = 0;
    // A fade out/in that moved to its neighbor when closing a gap stays standalone (like DaVinci:
    // two transitions at the cut instead of a dissolve). Only set while both edges are adjacent and have a transition
    // (TimelineOps::keepFadesApart), otherwise false. See TimelineOps::isDissolve.
    bool transInAlone = false, transOutAlone = false;
    // Style/alignment for it; for a dissolve both edges (transOut left, transIn right) carry the same value
    TransitionStyle transInStyle, transOutStyle;
    // Fade handles at the top of the clip (frames, like DaVinci): video fades via transparency to the track below,
    // audio via volume. Independent of transitions; limited to the clip length when rendering.
    int fadeIn = 0, fadeOut = 0;
    // Keyframes per parameter (empty = static value), see core/Keyframes.h
    QMap<AnimParam, KeyTrack> keys;
    // Keyframes of the Color page curves (keyed by GradeCurves::key(k), e.g. "curveY"; empty = static curve)
    QMap<QString, CurveKeyTrack> curveKeys;
    // Speed like DaVinci "Change Clip Speed" (Ctrl+R). in/out/keyframes count in frames of the converted
    // material: at 50 % the source is twice as long, reversed frame 0 starts at the file end.
    double speed = 1.0;     // 1.0 = 100 %, always > 0
    bool reverse = false;   // play backwards
    bool freeze = false;    // freeze frame: every frame shows stillFrame() (audio muted), can be stretched to any length
    // Freeze frame: frame shown (converted material like `in`), fixed when switched on so that splitting/trimming
    // (shifts `in`) does not change the picture. -1 = `in` (older project files)
    int freezeFrame = -1;
    int stillFrame() const { return freezeFrame >= 0 ? freezeFrame : in; }
    bool keepPitch = true;  // keep pitch (pitch correction)
    // Slower than the source: what fills the time between two source frames (picture only)
    FrameInterp interpolate = FrameInterp::Repeat;
    // Speed ramp: further sections (sorted by source); `speed` applies up to the first point. Empty = constant.
    QVector<SpeedPoint> ramp;
    // Render cache clip output (DaVinci "Render Cache Clip Output"): preview plays a pre-rendered file
    // with all effects, see engine/RenderCache.h
    bool renderCache = false;
    // Crop still measured the format-2 way (on the frame, ProjectFile convertCrop): the project was opened while the
    // file was offline, so the picture's shape was unknown. Converted as soon as the file can be read (opening the
    // project, relinking it).
    bool cropOnFrame = false;
    // Width / height the picture is shown at instead of the file's (0 = the file's): a 4:3 game image stretched to
    // 16:9 by the recorder gets its true shape back with 4/3. Video and still clips only.
    double pictureAspect = 0;
    // Input color space of the clip's picture (core/ColorSpace.h, 0.29): Auto matches 0.28 (YUV matrix only for SDR,
    // HdrTone for tagged HLG/PQ); Unchanged = legacy hdrToSdr off (no transfer or primaries conversion); explicit
    // spaces convert from that source transfer and primaries into the Rec.709 working space.
    InputColorSpace inputColorSpace = InputColorSpace::Auto;
    // A part of the picture kept readable above a reframed copy of the same clip (core/Reframe.h keepCopy): what it
    // keeps ("killfeed", "custom"); empty = an ordinary clip. Not reframed itself; reframing its clip again with
    // keep settings replaces it.
    QString keepRegion;
    // Placeholder of a template (0.18, core/TemplateFill.h); not set = an ordinary clip
    ClipSlot slot;
    // Audio only: the channels of the audio stream the clip plays (0-based, one = mono in the middle, two = left and
    // right), e.g. {2, 3} for a wireless microphone on channels 3/4 of a camera file. Empty = all channels as the
    // stream has them (0.23, channel routing).
    QVector<int> sourceChannels;

    bool isRetimed() const { return speed != 1.0 || reverse || freeze || !ramp.isEmpty(); }
    bool hasRamp() const { return !ramp.isEmpty() && !freeze; }
    // Length of the converted material from the file length (<= 0 = unlimited), see core/Retime.cpp
    int retimedLength(int fileLength) const;

    int length() const { return out - in + 1; }
    int end() const { return start + length(); } // exclusive
    double pos() const { return start + subframe / 100.0; } // with fine position (drawing)
    double endPos() const { return end() + subframe / 100.0; }
    bool operator==(const Clip&) const = default;
    // Title: every frame identical, trimmable to any length (in may also become negative)
    bool isTitle() const { return kind == ClipKind::Title; }
    bool isCompound() const { return kind == ClipKind::Compound; }
    bool isMulticam() const { return kind == ClipKind::Multicam; }
    bool isNested() const { return isCompound() || isMulticam(); } // content comes from a sequence
    // Adjustment clip: no picture of its own, works on the tracks below it (ClipKind::Adjustment)
    bool isAdjustment() const { return kind == ClipKind::Adjustment; }
    // Made by schneidi, not from a file: every frame comes from settings, trimmable to any length (in may be negative)
    bool isGenerated() const { return isTitle() || isAdjustment(); }
    // Name in timeline/Inspector: file name or first text line; compound clips carry the name of their sequence,
    // multicam segments the name of their angle (Project::clipName returns it, only a placeholder here)
    QString displayName() const
    {
        if (isCompound()) return T("Verbundclip");
        if (isMulticam()) return T("Multicam-Clip");
        if (isAdjustment()) return T("Einstellungsebene");
        return isTitle() ? title.firstLine() : QFileInfo(mediaPath).fileName();
    }
};

// Track colors as in the DaVinci menu "Change Track Color" (id = key in the project file)
struct TrackColorInfo { const char* id; const char* name; QRgb rgb; };
inline constexpr TrackColorInfo kTrackColors[] = {
    {"orange", N_("Orange"), 0xffeb6e01},   {"apricot", N_("Aprikose"), 0xffffa833},
    {"yellow", N_("Gelb"), 0xffe2a902},     {"lime", N_("Limette"), 0xff9fc613},
    {"olive", N_("Oliv"), 0xff5f9a1f},      {"green", N_("Grün"), 0xff448f65},
    {"teal", N_("Petrol"), 0xff00989a},     {"navy", N_("Marineblau"), 0xff15628e},
    {"blue", N_("Blau"), 0xff4a83c8},       {"purple", N_("Lila"), 0xff9a71c7},
    {"violet", N_("Violett"), 0xffd0569e},  {"pink", N_("Rosa"), 0xffe9a0c3},
    {"tan", N_("Hellbraun"), 0xffb9af97},   {"beige", N_("Beige"), 0xffc4a06a},
    {"brown", N_("Braun"), 0xff996633},     {"chocolate", N_("Schokolade"), 0xff8c5a3f},
};
inline const TrackColorInfo* trackColorInfo(const QString& id)
{
    for (const auto& i : kTrackColors)
        if (id == QLatin1String(i.id)) return &i;
    return nullptr;
}

// EQ per audio track like Fairlight: 6 bands (high pass, low shelf, 2 bells, high shelf, low pass), the kind is fixed
// per band. Default flat: filters off, the other bands at 0 dB (DSP and response in core/Equalizer.h)
struct EqBand {
    enum class Kind { HighPass, LowShelf, Bell, HighShelf, LowPass };
    Kind kind = Kind::Bell;
    bool on = true;
    double freq = 1000; // Hz: corner (filters, shelves) or center (bell)
    double gainDb = 0;  // shelves and bells only
    double q = 1.0;
    bool operator==(const EqBand&) const = default;
};
struct TrackEq {
    bool on = false;
    std::array<EqBand, 6> bands{{
        {EqBand::Kind::HighPass, false, 30, 0, 0.707},
        {EqBand::Kind::LowShelf, true, 100, 0, 0.707},
        {EqBand::Kind::Bell, true, 500, 0, 1.0},
        {EqBand::Kind::Bell, true, 2000, 0, 1.0},
        {EqBand::Kind::HighShelf, true, 8000, 0, 0.707},
        {EqBand::Kind::LowPass, false, 18000, 0, 0.707},
    }};
    bool operator==(const TrackEq&) const = default;
};

// Compressor per audio track (Fairlight "Dynamics"): stereo-linked, after the EQ and before the fader
// (DSP in core/Dynamics.h)
struct TrackDynamics {
    bool on = false;
    double thresholdDb = -20;
    double ratio = 4;
    double attackMs = 10;
    double releaseMs = 150;
    double kneeDb = 6;
    double makeupDb = 0;
    bool operator==(const TrackDynamics&) const = default;
};

// Which track it is while the program runs: every new Track gets its own, copies keep it (undo snapshots, edits of the
// timeline), so a window bound to a track can follow it when tracks are added, removed or reordered (also equal empty
// ones). Not saved, and never part of ==: two tracks with the same content are equal.
struct TrackUid {
    quint64 value = next();
    bool operator==(const TrackUid&) const { return true; }
    static quint64 next()
    {
        static std::atomic<quint64> last{0};
        return ++last;
    }
};

// Track automation (0.23, core/Automation.h): a point of a curve over timeline frames (not clip frames: it stays at its
// place in the timeline when a clip moves; ripple edits move it with the time around it). Linear between points, the
// first/last value holds before/after them.
struct AutoPoint {
    int frame = 0;  // timeline frame
    double db = 0;  // volume: dB on top of the track fader (0 = the fader's level); pan: on top of the pan knob
    bool operator==(const AutoPoint&) const = default;
};
using AutoCurve = QVector<AutoPoint>; // sorted by frame, each frame at most once; empty = no automation
// Which automation curve of a track (Track::volumeAuto / Track::panAuto)
enum class AutoTarget { Volume, Pan };
// Live automation write mode on the Studio page (core/Automation.h, core/AutomationWriter.h):
// Off = read/trim, Touch = glides back on release, Latch = holds last value until playback stops or jumps
enum class AutoWriteMode { Off, Touch, Latch };

struct Track {
    TrackKind kind = TrackKind::Video;
    QString name;  // assigned by the user (double-click in the track header); empty = default "Video 1"/"Audio 1"
    QString color; // track color (id from kTrackColors); empty = default (video blue, audio green)
    bool locked = false; // locked (lock in the track header): clips on it cannot be selected/changed
    QVector<Clip> clips; // always sorted by start, without overlap
    bool muted = false;
    bool hidden = false;
    // Mixer (audio only): track fader, pan (-100..+100), solo
    double volumeDb = 0.0;
    double pan = 0.0;
    bool solo = false;
    // Audio only: EQ -> compressor -> fader/pan
    TrackEq eq;
    TrackDynamics dynamics;
    // Audio only, surround panner (mix in 5.1/7.1, ChannelLayout::surroundPan; a stereo mix ignores it): front (0)
    // to surround (100), share of the front pair in the centre speaker (0..100), send to the LFE (dB, <= -60 = off)
    double panDepth = 0.0;
    double panCenter = 0.0;
    double lfeDb = kMinVolumeDb;
    bool hasSurroundPan() const { return panDepth != 0.0 || panCenter != 0.0 || lfeDb > kMinVolumeDb; }
    // Audio only, volume automation (Studio pen in track mode, CLI op track_volume): what is heard is the fader plus
    // this curve (dB). The fader trims the whole curve; empty = the fader alone (the mix is what it always was).
    AutoCurve volumeAuto;
    // Audio only, pan automation (0.23, Studio Points/pen in track mode with "Pan", write mode, CLI op track_pan): what
    // is heard is the pan knob plus this curve (-100..+100 after adding), the same model as the volume. In 5.1/7.1 it
    // moves the surround panner's left-right position; depth, centre and LFE stay as set.
    AutoCurve panAuto;
    AutoCurve& automation(AutoTarget t) { return t == AutoTarget::Pan ? panAuto : volumeAuto; }
    const AutoCurve& automation(AutoTarget t) const { return t == AutoTarget::Pan ? panAuto : volumeAuto; }
    TrackUid uid; // (last: aggregate initialisation Track{kind} stays as it is)
    bool operator==(const Track&) const = default;
};

// Subtitles like DaVinci: own subtitle tracks (ST1, ST2 ...) above the video tracks. One entry = text from
// start to end (exclusive, timeline frames); font/color/position apply to the whole track (DaVinci "Track Style").
struct CueWord {
    int from = 0, to = 0; // frames from the cue's start, [from, to)
    bool stress = false;  // emphasized word in captions (accent colour + slightly bigger)
    bool operator==(const CueWord&) const = default;
};
// Optional per-cue style override: only fields explicitly changed on the cue are set;
// unset fields follow SubtitleTrack::style (so changing the track style still updates normal cues).
struct SubtitleStyleOverride {
    std::optional<QString> font;
    std::optional<double> size;
    std::optional<QColor> color;
    std::optional<bool> bold;
    std::optional<bool> italic;
    std::optional<int> align;
    std::optional<double> posX;
    std::optional<double> posY;
    std::optional<bool> outlineOn;
    std::optional<QColor> outlineColor;
    std::optional<double> outlineWidth;
    std::optional<bool> boxOn;
    std::optional<QColor> boxColor;
    std::optional<double> boxPad;

    bool isEmpty() const
    {
        return !font && !size && !color && !bold && !italic && !align && !posX && !posY
            && !outlineOn && !outlineColor && !outlineWidth && !boxOn && !boxColor && !boxPad;
    }
    // Fields equal to the track's value are no override (set back by the user): the cue follows the track again
    void dropSameAs(const TitleStyle& t)
    {
        const auto drop = [](auto& field, const auto& value) {
            if (field && *field == value) field.reset();
        };
        drop(font, t.font);
        drop(size, t.size);
        drop(color, t.color);
        drop(bold, t.bold);
        drop(italic, t.italic);
        drop(align, t.align);
        drop(posX, t.posX);
        drop(posY, t.posY);
        drop(outlineOn, t.outlineOn);
        drop(outlineColor, t.outlineColor);
        drop(outlineWidth, t.outlineWidth);
        drop(boxOn, t.boxOn);
        drop(boxColor, t.boxColor);
        drop(boxPad, t.boxPad);
    }
    TitleStyle applyTo(const TitleStyle& trackStyle) const
    {
        TitleStyle s = trackStyle;
        if (font) s.font = *font;
        if (size) s.size = *size;
        if (color) s.color = *color;
        if (bold) s.bold = *bold;
        if (italic) s.italic = *italic;
        if (align) s.align = *align;
        if (posX) s.posX = *posX;
        if (posY) s.posY = *posY;
        if (outlineOn) s.outlineOn = *outlineOn;
        if (outlineColor) s.outlineColor = *outlineColor;
        if (outlineWidth) s.outlineWidth = *outlineWidth;
        if (boxOn) s.boxOn = *boxOn;
        if (boxColor) s.boxColor = *boxColor;
        if (boxPad) s.boxPad = *boxPad;
        return s;
    }
    bool operator==(const SubtitleStyleOverride&) const = default;
};
struct SubtitleCue {
    int id = 0; // from the same counter as clip IDs (so the selection can tell clips and subtitles apart)
    int start = 0;
    int end = 0; // exclusive
    QString text;
    // Word captions: when each word of `text` is spoken (Captions::words splits it at white space; frames from
    // `start`). Empty or not one per word (text edited) = the words share the cue's time by their length.
    QVector<CueWord> words;
    // Optional per-cue style override (nullopt = follow track style)
    std::optional<SubtitleStyleOverride> style;
    int length() const { return end - start; }
    bool hasStyle() const { return style && !style->isEmpty(); }
    TitleStyle effectiveStyle(const TitleStyle& trackStyle) const
    {
        return style ? style->applyTo(trackStyle) : trackStyle;
    }
    bool operator==(const SubtitleCue&) const = default;
};

// How a subtitle track shows its text (core/Captions.h): Lines = the whole text (classic subtitles); Karaoke = the
// whole cue with the word being spoken in the highlight colour; Word = one word at a time that pops in (short
// shorts/reels style). Word styles are drawn into the picture only; the text track of an export is plain text.
enum class CaptionMode { Lines, Karaoke, Word };
struct CaptionModeInfo { CaptionMode mode; const char* id; const char* name; };
inline constexpr CaptionModeInfo kCaptionModes[] = {
    {CaptionMode::Lines, "lines", N_("Zeilen")},
    {CaptionMode::Karaoke, "karaoke", N_("Karaoke (Wort hervorheben)")},
    {CaptionMode::Word, "word", N_("Wort für Wort")},
};
struct CaptionStyle {
    CaptionMode mode = CaptionMode::Lines;
    QColor highlight{255, 214, 0}; // karaoke: colour of the word being spoken
    double highlightScale = 1.15;  // karaoke: size of the word being spoken (1 = like the others)
    int maxWordsPerLine = 0;       // line break after so many words (0 = only by width)
    int popMs = 120;               // word: length of the pop-in (grows and fades in; 0 = none)
    bool uppercase = false;
    bool shadow = false;           // word styles: soft drop shadow under the text
    bool operator==(const CaptionStyle&) const = default;
};

// Style of a subtitle track: like a title, but posY = distance of the text's bottom edge from the bottom of the picture
// (pixels in the project format), lines wrap at 90 % of the picture width. Default for 1080 pixel picture height,
// new tracks convert it to the project format (subtitleDefaultStyle in core/Subtitles.h).
inline TitleStyle subtitleBaseStyle()
{
    TitleStyle s;
    s.text.clear();
    s.size = 48;
    s.posY = 60;
    s.outlineWidth = 3; // outline off: quickly looks too thick in the shrunken preview
    s.boxOn = true;     // readable on any picture: semi-transparent box
    s.boxColor = QColor(0, 0, 0, 170);
    s.boxPad = 10;
    return s;
}

// An identity for one session (not saved) that equality ignores: copies of a timeline (undo snapshots) keep it
struct RuntimeId {
    int value = 0;
    bool operator==(const RuntimeId&) const { return true; }
};

struct SubtitleTrack {
    RuntimeId uid;         // Project::stampTrackIds: the same track over undo/redo, renames, empty tracks
    QString name;          // empty = default "Untertitel 1"
    bool enabled = true;   // visible in the viewer/when burning in; like DaVinci only one track at a time
    bool locked = false;
    TitleStyle style = subtitleBaseStyle();
    CaptionStyle captions;     // word-by-word display (default: plain lines)
    QVector<SubtitleCue> cues; // sorted by start, without overlap
    // Caption tracks made together, one speaker each (Editor::addCaptionTracks): the same number > 0; their SRT is one
    // file. 0 = a track of its own (also every track of a project from before 25.11.)
    int captionGroup = 0;
    bool operator==(const SubtitleTrack&) const = default;
};

struct TrackRef {
    TrackKind kind = TrackKind::Video;
    int index = 0; // V1 = Video/0, A1 = Audio/0
    bool operator==(const TrackRef&) const = default;
};

// Abbreviation as in the DaVinci track header ("V1", "A2") and displayed track name (own or "Video 1"/"Audio 1")
inline QString trackShortName(TrackRef r)
{
    return QString("%1%2").arg(r.kind == TrackKind::Video ? "V" : "A").arg(r.index + 1);
}
inline QString subtitleTrackDisplayName(const SubtitleTrack& t, int index)
{
    return t.name.isEmpty() ? T("Untertitel %1").arg(index + 1) : t.name;
}
inline QString trackDisplayName(const Track& t, TrackRef r)
{
    if (!t.name.isEmpty()) return t.name;
    return (r.kind == TrackKind::Video ? T("Video %1") : T("Audio %1")).arg(r.index + 1);
}

// Angle (camera) of a multicam clip: its picture lies on one video track of the multicam sequence, its sound on
// one audio track per audio stream of the recording (track indices in Sequence::timeline)
struct MulticamAngle {
    QString name;
    int videoTrack = -1;     // -1 = sound only (e.g. the caster)
    QVector<int> audioTracks;
    bool operator==(const MulticamAngle&) const = default;
};

// Story structure of a timeline (0.17): a section of the edit with its role in the story. Times in timeline frames,
// half-open [from, to). Only structure here; ops and checks on it come from the story package (core/TimelineStory.h)
enum class StoryKind { Hook, Build, Question, Turn, Resolution, Cta, Free };
struct StorySection {
    StoryKind kind = StoryKind::Free;
    QString name;
    int from = 0;
    int to = 0;
    bool operator==(const StorySection&) const = default;
};

// A note (comment) at a moment of the timeline, e.g. "music too loud here" - by the user or the AI
struct TimelineNote {
    int id = 0;
    int at = 0; // timeline frame
    QString text;
    bool done = false;
    bool operator==(const TimelineNote&) const = default;
};

struct Timeline;
// Content of the sequences (id -> timeline) for nested clips when rendering
using NestedTimelines = QHash<int, Timeline>;

struct Timeline {
    QVector<Track> video; // [0] = V1 (lowest track)
    QVector<Track> audio; // [0] = A1
    QVector<SubtitleTrack> subtitles; // [0] = ST1 (lowest subtitle track, directly above the video tracks)
    QVector<int> markers; // timeline markers (frames, sorted)
    // Names of markers (frame -> name; only markers with a name are in it). A named marker becomes a chapter of the
    // exported file (core/Chapters.h). Every edit that moves markers moves their names (TimelineOps::moveMarkers);
    // a name whose frame has no marker is ignored (and not saved).
    QMap<int, QString> markerNames;
    int markIn = -1;      // in/out point (I/O), -1 = not set; out is the last frame in the range
    int markOut = -1;
    double masterVolumeDb = 0.0; // master fader in the mixer
    // Limiter on the master (mixer button "LIM"): keeps peaks below the ceiling, preview and export the same.
    // Off by default like DaVinci (bus dynamics are off there; otherwise it hides the overload warning).
    bool masterLimiter = false;
    double masterLimiterDb = kDefaultLimiterDb;
    QVector<StorySection> sections; // story structure (sorted by from), optional
    QVector<TimelineNote> notes;    // notes at moments (sorted by at), optional
    // Names of clip groups (Clip::groupId -> name), optional; a group without a name has no entry
    QMap<int, QString> groupNames;
    // For rendering only (Project::renderTimeline): content of all sequences that compound clips refer to.
    // Never saved and not part of undo; the truth is the sequences in the Project.
    std::shared_ptr<const NestedTimelines> nested;
    // For rendering only, in the entries of `nested`: angles of a multicam sequence (copy of Sequence::angles)
    QVector<MulticamAngle> angles;
    // For rendering only, in the entries of `nested`: the sequence's resolution (Project::sequenceFormat). A nested
    // sequence of another size than the timeline it lies in is rendered at its own size and fitted in like a clip.
    QSize frameSize;
    // For rendering only, in the entries of `nested`: the resolution before scaleTimeline made it smaller or larger for
    // an export of another size (empty = not scaled). A code clip's script keeps these pixels
    QSize unscaledSize;
    // For editing only: the project's frame rate, set by Project::edit/editSequences before an edit runs, so that
    // values in seconds from a clip's start (comp text from/until, Comp::followHead) follow a cut or head trim.
    // 0 = unknown (a timeline edited outside a Project): those values stay. Never saved, not part of undo.
    double frameRate = 0;
    // For rendering only (Project::renderTimeline): channels of the mix (ProjectFormat::audioChannels, 2/6/8);
    // Audio::Mixer mixes in this format. Never saved, not part of undo.
    int audioChannels = 2;

    QVector<Track>& tracks(TrackKind k) { return k == TrackKind::Video ? video : audio; }
    const QVector<Track>& tracks(TrackKind k) const { return k == TrackKind::Video ? video : audio; }
    Track& track(TrackRef r) { return tracks(r.kind)[r.index]; }
    const Track& track(TrackRef r) const { return tracks(r.kind)[r.index]; }
    // Same cut (without `nested`/`angles`/`frameSize`/`unscaledSize`/`frameRate`/`audioChannels`, which only serve rendering and editing).
    // By hand: enter new fields here, otherwise changes to them do not end up in undo
    bool operator==(const Timeline& o) const
    {
        return video == o.video && audio == o.audio && subtitles == o.subtitles && markers == o.markers
               && markerNames == o.markerNames && markIn == o.markIn && markOut == o.markOut && masterVolumeDb == o.masterVolumeDb
               && masterLimiter == o.masterLimiter && masterLimiterDb == o.masterLimiterDb
               && sections == o.sections && notes == o.notes && groupNames == o.groupNames;
    }
};

// Sequence: own timeline in the project (visible in the Media Pool) or content of a compound clip.
// All share the project's frame rate, media and clip ids; the resolution is the project's unless the sequence has its
// own (a 9:16 short next to the 16:9 edit) - Project::sequenceFormat() says which applies.
struct Sequence {
    int id = 0;
    QString name;
    bool compound = false; // compound clip (not in the timeline selection, unless currently opened)
    int bin = 0;           // bin in the Media Pool (0 = Master)
    Timeline timeline;
    // Multicam clip (also compound): one angle per recording, placed in sync on its own tracks (core/Multicam.h)
    bool multicam = false;
    QVector<MulticamAngle> angles;
    // Own resolution (pixel values in `timeline` refer to it); 0 x 0 = the project's
    int width = 0, height = 0;
    bool hasOwnSize() const { return width > 0 && height > 0; }
};

// An audio stream of a file (OBS writes e.g. desktop audio and microphone separately into one file)
struct AudioStreamInfo {
    int channels = 2;
    QString title; // stream title from the file (empty = none)
    // Can schneidi play it? A stream without a decoder here, without values (an empty MPEG-TS sound PID) or in a sample
    // format the sound path does not play keeps its place (streams count by their place in the file) but is never
    // placed, transcribed or analysed. Older project files: true.
    bool playable = true;
    bool operator==(const AudioStreamInfo&) const = default;
};

// Speech-to-text of one audio stream of a media file (whisper, Transcript panel): words with times in ms of the
// source file, so the transcript follows the clips through every edit (core/TranscriptCut)
struct TranscriptWord {
    qint64 from = 0, to = 0; // ms; `to` reaches up to the next word (whisper counts pauses to the word before)
    QString text;            // without leading space, punctuation attached ("Americans,")
    bool operator==(const TranscriptWord&) const = default;
};
struct MediaTranscript {
    int audioStream = 0;
    QString language; // "de", "en", …
    QVector<TranscriptWord> words;
    bool operator==(const MediaTranscript&) const = default;
};

// The beat grid of one audio stream of a media file, as `beats` found it (core/Beats.h): beat k lies at
// phase + k * period seconds of the file, every fourth one from `downbeat` on starts a bar. A song that jumps or
// changes its tempo has `sections` (at least two; the fields before are the first one's, count is that of all)
struct BeatSection {
    int first = 0; // its first beat, at `phase`; beat k of it lies at phase + (k - first) * period
    double period = 0, phase = 0;
    int downbeat = 0; // a bar one of it (counted from the song's first beat)
    bool operator==(const BeatSection&) const = default;
};
struct MediaBeats {
    int audioStream = 0;
    double period = 0, phase = 0;
    int count = 0;
    int downbeat = 0;
    QVector<BeatSection> sections = {};
    // The file it was found in (core/MediaMark.h): a song replaced under its name has another one, and the grid goes.
    // Empty = not known (an older project): it stays
    QString file = {};
    bool operator==(const MediaBeats&) const = default;
};

struct MediaInfo {
    QString path;
    QString name;
    int length = 0; // frames in the project frame rate
    bool hasVideo = false;
    bool hasAudio = false;
    bool isImage = false;
    // Source in/out (I/O in the source viewer, remembered per clip in the Media Pool like DaVinci), -1 = not set;
    // frames in the source material, out is the last frame in the range
    int markIn = -1;
    int markOut = -1;
    // Media Pool organization (like DaVinci): bin (0 = Master), clip color (id from kTrackColors, empty = none;
    // also applies to the clips in the timeline) and flags (ids from kFlagColors, several possible)
    int bin = 0;
    QString clipColor;
    QStringList flags;
    // Audio streams in file order (at the end because of aggregate initialization; empty for older project files: then 1 stream if hasAudio)
    QVector<AudioStreamInfo> audioStreams;
    int audioStreamCount() const { return hasAudio ? std::max<int>(1, audioStreams.size()) : 0; }
    // Can this stream be played (see AudioStreamInfo::playable)? Streams the list does not name: yes, if the file has sound
    bool audioStreamPlayable(int stream) const
    {
        if (stream < 0 || stream >= audioStreamCount()) return false;
        return stream >= audioStreams.size() || audioStreams[stream].playable;
    }
    // Display name of a stream: title from the file, otherwise "Track N"
    QString audioStreamName(int stream) const
    {
        const QString t = stream >= 0 && stream < audioStreams.size() ? audioStreams[stream].title : QString();
        return t.isEmpty() ? T("Spur %1").arg(qint64(stream) + 1) : t; // a project file may say any stream
    }
    // Track label for a stream placed on its own audio track: the file's stream title, but only for multi-stream
    // files with a real title (otherwise empty = the track keeps its default "Audio N")
    QString audioStreamTrackLabel(int stream) const
    {
        if (audioStreamCount() < 2 || stream < 0 || stream >= audioStreams.size()) return {};
        return audioStreams[stream].title.trimmed();
    }
    QVector<MediaTranscript> transcripts; // at most one per audio stream
    const MediaTranscript* transcript(int stream) const
    {
        for (const MediaTranscript& t : transcripts)
            if (t.audioStream == stream) return &t;
        return nullptr;
    }
    // Source markers (M in the source viewer; multicam sync by marker): source frames, sorted, not in undo
    QVector<int> markers;
    // Shape new clips of this file show their picture at (Clip::pictureAspect; 0 = the file's): a recording of a 4:3
    // game stretched to 16:9, marked in the Media Pool or by its watch folder. Media Pool tiles show it too.
    double pictureAspect = 0;
    // HDR transfer of the picture ("HLG", "PQ"; empty = SDR): its clips are mapped to SDR (Clip::hdrToSdr), the Media
    // Pool and the Inspector say so. Filled by MediaProbe
    QString hdr;
    // Size of the file in bytes when it was last seen (import, saving; "size" in the project file; 0 = not known):
    // finding a moved file tells it from another file of the same name (core/Relink.h)
    qint64 fileSize = 0;
    // Beat grids, at most one per audio stream: kept in the project (a few numbers), so that what follows the beats
    // (code clips) needs neither the analysis nor its cache
    QVector<MediaBeats> beats;
    const MediaBeats* beatsOf(int stream) const
    {
        for (const MediaBeats& b : beats)
            if (b.audioStream == stream) return &b;
        return nullptr;
    }
};

// After a clip got another file or audio stream: channel routing (Clip::sourceChannels) the clip's stream of m lacks
// is dropped, like StreamPresets placing a rule for a file with fewer channels (none left = all channels again). A
// stream the media info does not describe (channels unknown) keeps the routing.
inline void fitSourceChannels(Clip& c, const MediaInfo& m)
{
    if (c.sourceChannels.isEmpty() || c.audioStream < 0 || c.audioStream >= m.audioStreams.size()) return;
    const int have = m.audioStreams[c.audioStream].channels;
    c.sourceChannels.removeIf([have](int ch) { return ch < 0 || ch >= have; });
}

// Bin (folder) in the Media Pool; Master (id 0) is not in the list, parent 0 = directly under Master
struct MediaBin {
    int id = 0;
    int parent = 0;
    QString name;
    bool operator==(const MediaBin&) const = default;
};

// Flag colors like DaVinci (Media Pool/Timeline right-click -> Flags)
struct FlagColorInfo { const char* id; const char* name; QRgb rgb; };
inline constexpr FlagColorInfo kFlagColors[] = {
    {"blue", N_("Blau"), 0xff3f8fe8},        {"cyan", N_("Cyan"), 0xff2cc6d9},
    {"green", N_("Grün"), 0xff4fb04a},       {"yellow", N_("Gelb"), 0xffe8c42a},
    {"red", N_("Rot"), 0xffe23b3b},          {"pink", N_("Pink"), 0xffe86fb2},
    {"purple", N_("Lila"), 0xff8e5bd0},      {"fuchsia", N_("Fuchsia"), 0xffc23ab4},
    {"rose", N_("Rosé"), 0xffe89a9a},        {"lavender", N_("Lavendel"), 0xffa99be0},
    {"sky", N_("Himmelblau"), 0xff8cc8f0},   {"mint", N_("Minze"), 0xff8ee0b0},
    {"lemon", N_("Zitrone"), 0xffe8e87a},    {"sand", N_("Sand"), 0xffc8a878},
    {"cocoa", N_("Kakao"), 0xff8a6448},      {"cream", N_("Creme"), 0xfff0e6c8},
};
inline const FlagColorInfo* flagColorInfo(const QString& id)
{
    for (const auto& i : kFlagColors)
        if (id == QLatin1String(i.id)) return &i;
    return nullptr;
}

// What a template (core/TemplateLibrary.h) says about itself, in its project file (0.18, optional)
struct TemplateInfo {
    QString name;
    QString description;
    QStringList tags;
    QString aspect; // hint for browsers: "9:16", "16:9", "1:1" (empty = from the project format)
    bool operator==(const TemplateInfo&) const = default;
};
